// SmoothZoom for mcpelauncher-linux, rebuilt for Minecraft 1.26.71.1
// (x86_64). Behavior, menu, config and defaults are identical to
// caffeinepx/smoothzoom-mcpelinux (tested there against 1.26.45.1).
//
// 1.26.71 removed the CameraAPI class the original mod hooked
// (no "9CameraAPI" RTTI in libminecraftpe.so; the camera is ECS
// components now). Reverse engineering the 1.26.71.1 x86_64
// libminecraftpe.so (sha256 67a4a772...e2848) shows the main-camera
// projection is built in exactly two places, both computing
// tanf(mFieldOfView / 2) where mFieldOfView is
// MinecraftCamera::CameraComponent+0x50 (radians, aspect at +0x4c):
//   1. inline in the ECS camera system (func +0xc89d330,
//      tanf call at +0xc89d644), writing the projection matrix to a
//      component slot;
//   2. in the projection-update helper (func +0x9f4e620,
//      tanf call at +0x9f4e74b, sole caller +0xc89d8b2), writing
//      view/projection matrices into its first argument.
// Both tanf call sites are patched (unique byte signatures, verified
// below) to zoom_tanf(), which receives the half-FOV in radians --
// the same units CameraAPI::tryGetFOV returned to the original mod
// (rest ~0.70 for the default 80 degree FOV, default zoom 0.30) --
// and returns tanf(eased zoom half-FOV) while zooming. The component
// itself is never written. If the signatures do not match uniquely
// (different game build), nothing is patched and the framebuffer
// crop-zoom fallback from the 26.70 fix is used instead.
#include <EGL/egl.h>
#include <GLES2/gl2.h>
#include <android/log.h>
#include <dlfcn.h>
#include <link.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, "Zoom", __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, "Zoom", __VA_ARGS__)

static constexpr int kKeyC = 67;
static constexpr int kActionPress = 0;
static constexpr int kActionRepeat = 1;
static constexpr int kActionRelease = 2;
static constexpr float kMinFov = 0.04f;
static constexpr float kMaxFov = 0.95f;

static unsigned long pack_fov(float value) {
    unsigned long packed = 0;
    std::memcpy(&packed, &value, sizeof(value));
    packed |= (1ull << 32);
    return packed;
}

static bool unpack_fov(unsigned long packed, float* out) {
    if (((packed >> 32) & 0xffu) == 0) {
        return false;
    }
    std::memcpy(out, &packed, sizeof(float));
    return std::isfinite(*out) && *out > 0.001f && *out < 8.f;
}

static std::string config_path() {
    Dl_info info{};
    if (dladdr(reinterpret_cast<void*>(&config_path), &info) && info.dli_fname) {
        std::string path = info.dli_fname;
        auto slash = path.find_last_of('/');
        if (slash != std::string::npos) {
            return path.substr(0, slash + 1) + "zoom.conf";
        }
    }
    return "/data/data/com.mojang.minecraftpe/zoom.conf";
}

static std::string key_name(int key) {
    if ((key >= 65 && key <= 90) || (key >= 48 && key <= 57)) {
        return std::string(1, static_cast<char>(key));
    }
    return "KEY_" + std::to_string(key);
}

struct MenuEntryABI {
    const char* name;
    void* user;
    bool (*selected)(void* user);
    void (*click)(void* user);
    size_t length;
    MenuEntryABI* subentries;
};

struct Control {
    int type;
    union {
        struct {
            const char* label;
            void* user;
            void (*onClick)(void* user);
        } button;
        struct {
            const char* label;
            int min;
            int def;
            int max;
            void* user;
            void (*onChange)(void* user, int value);
        } sliderint;
        struct {
            const char* label;
            float min;
            float def;
            float max;
            void* user;
            void (*onChange)(void* user, float value);
        } sliderfloat;
        struct {
            char* label;
            int size;
        } text;
    } data;
};

struct MemRange {
    std::byte* data;
    size_t size;
};

static bool (*game_window_is_mouse_locked)(void* window);
static void (*game_window_add_window_creation_callback)(void* user, void (*callback)(void* user));
static void* (*game_window_get_primary_window)();
static void (*game_window_add_keyboard_callback)(void* window, void* user,
                                                 bool (*callback)(void* user, int keyCode, int action));
static void (*game_window_add_mouse_scroll_callback)(
    void* window, void* user, bool (*callback)(void* user, double x, double y, double dx, double dy));
static void (*game_window_add_swap_buffers_callback)(void* user,
                                                     void (*callback)(void* user, EGLDisplay display, EGLSurface surface));

static void (*mcpelauncher_show_window)(const char* title, int isModal, void* user, void (*onClose)(void* user),
                                        int count, Control* controls);
static void (*mcpelauncher_close_window)(const char* title);
static void (*mcpelauncher_addmenu)(size_t length, MenuEntryABI* entries);

static unsigned long (*CameraAPI_tryGetFOV_orig)(void*);

static int g_zoom_key = kKeyC;
static float g_default_fov = 0.30f;
static float g_bar_height = 0.16f;
static float g_smooth_speed = 10.0f;
static bool g_bars_on = false;
// Framebuffer-crop fallback, only used when neither the CameraAPI
// hook (old versions) nor the 1.26.71 tanf call-site patch applies.
static bool g_fallback_crop = false;
static GLuint g_crop_tex = 0;
static GLuint g_crop_program = 0;
static GLint g_crop_pos_loc = -1;
static GLint g_crop_uv_loc = -1;
static GLint g_crop_sampler_loc = -1;
static int g_crop_tex_w = 0;
static int g_crop_tex_h = 0;
static bool g_crop_gl_failed = false;
static float g_crop_rest_fov = 0.70f;
static float g_crop_current_fov = 0.70f;

static bool g_holding = false;
static bool g_rebinding = false;
static bool g_have_rest = false;
static float g_session_fov = 0.30f;
static float g_current_fov = 0.70f;
static float g_rest_fov = 0.70f;
static float g_zoom_t = 0.0f;
static float g_wheel = 0.0f;
static char g_key_label[128];

static std::vector<MemRange> g_readable;
static std::vector<MemRange> g_writable;
static std::vector<MemRange> g_executable;
static uintptr_t g_mc_base = 0;

static double now_sec() {
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<double>(ts.tv_sec) + static_cast<double>(ts.tv_nsec) / 1e9;
}

static float exp_approach(float current, float target, float speed, float dt) {
    float a = 1.0f - std::exp(-speed * dt);
    return current + (target - current) * a;
}

static bool playing() {
    void* window = game_window_get_primary_window ? game_window_get_primary_window() : nullptr;
    return window && game_window_is_mouse_locked && game_window_is_mouse_locked(window);
}

static void save_config() {
    FILE* out = fopen(config_path().c_str(), "w");
    if (!out) {
        return;
    }
    std::fprintf(out, "zoomKey=%d\nzoomFov=%.4f\nbarHeight=%.4f\nsmoothSpeed=%.4f\nbars=%d\n", g_zoom_key,
                 g_default_fov, g_bar_height, g_smooth_speed, g_bars_on ? 1 : 0);
    fclose(out);
}

static void load_config() {
    FILE* in = fopen(config_path().c_str(), "r");
    if (!in) {
        return;
    }
    char line[128];
    while (fgets(line, sizeof(line), in)) {
        if (!std::strncmp(line, "zoomKey=", 8)) {
            g_zoom_key = std::atoi(line + 8);
        } else if (!std::strncmp(line, "zoomFov=", 8)) {
            g_default_fov = std::strtof(line + 8, nullptr);
        } else if (!std::strncmp(line, "barHeight=", 10)) {
            g_bar_height = std::strtof(line + 10, nullptr);
        } else if (!std::strncmp(line, "smoothSpeed=", 12)) {
            g_smooth_speed = std::strtof(line + 12, nullptr);
        } else if (!std::strncmp(line, "bars=", 5)) {
            g_bars_on = std::atoi(line + 5) != 0;
        }
    }
    fclose(in);
    g_default_fov = std::clamp(g_default_fov, kMinFov, kMaxFov);
    g_bar_height = std::clamp(g_bar_height, 0.0f, 0.35f);
    g_smooth_speed = std::clamp(g_smooth_speed, 2.0f, 30.0f);
    if (g_zoom_key <= 0) {
        g_zoom_key = kKeyC;
    }
}

static void tick_zoom(float dt) {
    if (g_holding && g_wheel != 0.0f) {
        float step = std::clamp(g_wheel * dt * 14.0f, -0.35f, 0.35f);
        g_session_fov *= std::exp(-step * 0.55f);
        g_session_fov = std::clamp(g_session_fov, kMinFov, kMaxFov);
        g_wheel = exp_approach(g_wheel, 0.0f, 18.0f, dt);
        if (std::fabs(g_wheel) < 0.02f) {
            g_wheel = 0.0f;
        }
    } else {
        g_wheel = exp_approach(g_wheel, 0.0f, 18.0f, dt);
    }

    float target_t = (g_holding && playing()) ? 1.0f : 0.0f;
    float target_fov = g_holding ? g_session_fov : g_rest_fov;
    g_zoom_t = exp_approach(g_zoom_t, target_t, g_smooth_speed, dt);
    g_current_fov = exp_approach(g_current_fov, target_fov, g_smooth_speed, dt);
    float crop_target = g_holding ? g_session_fov : g_crop_rest_fov;
    g_crop_current_fov = exp_approach(g_crop_current_fov, crop_target, g_smooth_speed, dt);
    if (!g_holding && g_zoom_t < 0.01f) {
        g_zoom_t = 0.0f;
        g_current_fov = g_rest_fov;
        g_crop_current_fov = g_crop_rest_fov;
    }
}

static void tick_if_needed() {
    static double last_tick = 0.0;
    double t = now_sec();
    float dt = last_tick > 0.0 ? static_cast<float>(t - last_tick) : (1.0f / 60.0f);
    if (dt < 0.002f) {
        return;
    }
    last_tick = t;
    tick_zoom(std::clamp(dt, 0.002f, 0.05f));
}

static unsigned long CameraAPI_tryGetFOV_hook(void* self) {
    unsigned long original = CameraAPI_tryGetFOV_orig(self);
    tick_if_needed();

    float orig_fov = 0.f;
    bool has_orig = unpack_fov(original, &orig_fov);
    if (!g_holding && g_zoom_t < 0.01f) {
        if (has_orig) {
            g_rest_fov = orig_fov;
            g_current_fov = orig_fov;
            g_have_rest = true;
        }
        return original;
    }
    if (!g_have_rest) {
        return original;
    }
    float fov = std::clamp(g_current_fov, kMinFov, 4.0f);
    return pack_fov(fov);
}

// Replacement for the two tanf(mFieldOfView / 2) calls that build the
// main-camera projection in 1.26.71. half_fov is in radians, the same
// units tryGetFOV returned. While not zooming we learn the rest FOV
// from the game itself, exactly like the original hook did.
static float zoom_tanf(float half_fov) {
    tick_if_needed();
    bool plausible = std::isfinite(half_fov) && half_fov > 0.15f && half_fov < 1.45f;
    if (!g_holding && g_zoom_t < 0.01f) {
        if (plausible) {
            g_rest_fov = half_fov;
            g_current_fov = half_fov;
            g_have_rest = true;
        }
        return tanf(half_fov);
    }
    if (!g_have_rest || !plausible) {
        return tanf(half_fov);
    }
    return tanf(std::clamp(g_current_fov, kMinFov, 4.0f));
}

static bool on_scroll(void* /*user*/, double /*x*/, double /*y*/, double /*dx*/, double dy) {
    if (!g_holding || !playing()) {
        return false;
    }
    g_wheel += static_cast<float>(dy);
    g_wheel = std::clamp(g_wheel, -8.0f, 8.0f);
    return true;
}

static bool on_key(void* /*user*/, int keyCode, int action) {
    if (g_rebinding) {
        if (action == kActionPress && keyCode != 0) {
            g_zoom_key = keyCode;
            g_rebinding = false;
            save_config();
            std::snprintf(g_key_label, sizeof(g_key_label), "Bound to %s", key_name(g_zoom_key).c_str());
            if (mcpelauncher_close_window) {
                mcpelauncher_close_window("Zoom key");
            }
        }
        return true;
    }
    if (keyCode != g_zoom_key || action == kActionRepeat) {
        return false;
    }
    if (action == kActionPress) {
        if (!playing()) {
            return false;
        }
        g_holding = true;
        g_session_fov = g_default_fov;
        g_wheel = 0.0f;
        if (g_have_rest) {
            g_current_fov = g_rest_fov;
        }
        return true;
    }
    if (action == kActionRelease) {
        g_holding = false;
        g_wheel = 0.0f;
        return true;
    }
    return false;
}

static void draw_letterbox(EGLDisplay dpy, EGLSurface surface) {
    if (!g_bars_on || g_zoom_t <= 0.001f) {
        return;
    }
    if (!dpy || !surface || surface == EGL_NO_SURFACE) {
        return;
    }
    EGLint w = 0, h = 0;
    eglQuerySurface(dpy, surface, EGL_WIDTH, &w);
    eglQuerySurface(dpy, surface, EGL_HEIGHT, &h);
    if (w <= 1 || h <= 1) {
        return;
    }
    int bar = static_cast<int>(static_cast<float>(h) * g_bar_height * g_zoom_t);
    if (bar < 1) {
        return;
    }

    GLint prev_vp[4] = {};
    GLint old_scissor[4] = {};
    GLfloat clear[4] = {};
    GLboolean mask[4] = {};
    GLboolean scissor = glIsEnabled(GL_SCISSOR_TEST);
    glGetIntegerv(GL_VIEWPORT, prev_vp);
    glGetIntegerv(GL_SCISSOR_BOX, old_scissor);
    glGetFloatv(GL_COLOR_CLEAR_VALUE, clear);
    glGetBooleanv(GL_COLOR_WRITEMASK, mask);

    glViewport(0, 0, w, h);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glEnable(GL_SCISSOR_TEST);
    glClearColor(0.f, 0.f, 0.f, 1.f);
    glScissor(0, 0, w, bar);
    glClear(GL_COLOR_BUFFER_BIT);
    glScissor(0, h - bar, w, bar);
    glClear(GL_COLOR_BUFFER_BIT);

    glViewport(prev_vp[0], prev_vp[1], prev_vp[2], prev_vp[3]);
    glClearColor(clear[0], clear[1], clear[2], clear[3]);
    glColorMask(mask[0], mask[1], mask[2], mask[3]);
    glScissor(old_scissor[0], old_scissor[1], old_scissor[2], old_scissor[3]);
    if (!scissor) {
        glDisable(GL_SCISSOR_TEST);
    }
}


static GLuint compile_shader(GLenum type, const char* src) {
    GLuint shader = glCreateShader(type);
    glShaderSource(shader, 1, &src, nullptr);
    glCompileShader(shader);
    GLint ok = GL_FALSE;
    glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
    if (ok != GL_TRUE) {
        char log[512] = {};
        glGetShaderInfoLog(shader, sizeof(log), nullptr, log);
        LOGE("Crop-zoom shader compile failed: %s", log);
        glDeleteShader(shader);
        return 0;
    }
    return shader;
}

static bool init_crop_gl() {
    if (g_crop_program) {
        return true;
    }
    if (g_crop_gl_failed) {
        return false;
    }
    const char* vs_src =
        "attribute vec2 aPos;\n"
        "attribute vec2 aUv;\n"
        "varying vec2 vUv;\n"
        "void main() { vUv = aUv; gl_Position = vec4(aPos, 0.0, 1.0); }\n";
    const char* fs_src =
        "precision mediump float;\n"
        "varying vec2 vUv;\n"
        "uniform sampler2D uTex;\n"
        "void main() { gl_FragColor = texture2D(uTex, vUv); }\n";
    GLuint vs = compile_shader(GL_VERTEX_SHADER, vs_src);
    GLuint fs = compile_shader(GL_FRAGMENT_SHADER, fs_src);
    if (!vs || !fs) {
        if (vs) glDeleteShader(vs);
        if (fs) glDeleteShader(fs);
        g_crop_gl_failed = true;
        return false;
    }
    g_crop_program = glCreateProgram();
    glAttachShader(g_crop_program, vs);
    glAttachShader(g_crop_program, fs);
    glLinkProgram(g_crop_program);
    glDeleteShader(vs);
    glDeleteShader(fs);
    GLint ok = GL_FALSE;
    glGetProgramiv(g_crop_program, GL_LINK_STATUS, &ok);
    if (ok != GL_TRUE) {
        LOGE("Crop-zoom program link failed.");
        glDeleteProgram(g_crop_program);
        g_crop_program = 0;
        g_crop_gl_failed = true;
        return false;
    }
    g_crop_pos_loc = glGetAttribLocation(g_crop_program, "aPos");
    g_crop_uv_loc = glGetAttribLocation(g_crop_program, "aUv");
    g_crop_sampler_loc = glGetUniformLocation(g_crop_program, "uTex");
    glGenTextures(1, &g_crop_tex);
    LOGI("Crop-zoom fallback GL ready.");
    return g_crop_tex != 0;
}

// Magnify the center of the finished frame (fallback only).
static void draw_crop_zoom(EGLDisplay dpy, EGLSurface surface) {
    if (!g_fallback_crop || g_zoom_t <= 0.001f) {
        return;
    }
    if (!dpy || !surface || surface == EGL_NO_SURFACE) {
        return;
    }
    float frac = tanf(std::clamp(g_crop_current_fov, kMinFov, 1.4f)) /
                 tanf(std::clamp(g_crop_rest_fov, 0.1f, 1.4f));
    frac = std::clamp(frac, 0.05f, 1.0f);
    if (frac > 0.999f) {
        return;
    }
    EGLint w = 0, h = 0;
    eglQuerySurface(dpy, surface, EGL_WIDTH, &w);
    eglQuerySurface(dpy, surface, EGL_HEIGHT, &h);
    if (w <= 1 || h <= 1 || !init_crop_gl()) {
        return;
    }
    GLint prev_program = 0, prev_tex = 0, prev_active = GL_TEXTURE0;
    GLint prev_vp[4] = {}, prev_scissor_box[4] = {};
    GLboolean prev_mask[4] = {};
    glGetIntegerv(GL_CURRENT_PROGRAM, &prev_program);
    glGetIntegerv(GL_ACTIVE_TEXTURE, &prev_active);
    glGetIntegerv(GL_VIEWPORT, prev_vp);
    glGetIntegerv(GL_SCISSOR_BOX, prev_scissor_box);
    glGetBooleanv(GL_COLOR_WRITEMASK, prev_mask);
    GLboolean prev_scissor = glIsEnabled(GL_SCISSOR_TEST);
    GLboolean prev_blend = glIsEnabled(GL_BLEND);
    GLboolean prev_depth = glIsEnabled(GL_DEPTH_TEST);
    GLboolean prev_cull = glIsEnabled(GL_CULL_FACE);
    GLint prev_fbo = 0;
    glGetIntegerv(GL_FRAMEBUFFER_BINDING, &prev_fbo);
    glActiveTexture(GL_TEXTURE0);
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &prev_tex);
    GLint prev_pos_enabled = GL_FALSE, prev_uv_enabled = GL_FALSE;
    if (g_crop_pos_loc >= 0) {
        glGetVertexAttribiv(g_crop_pos_loc, GL_VERTEX_ATTRIB_ARRAY_ENABLED, &prev_pos_enabled);
    }
    if (g_crop_uv_loc >= 0) {
        glGetVertexAttribiv(g_crop_uv_loc, GL_VERTEX_ATTRIB_ARRAY_ENABLED, &prev_uv_enabled);
    }

    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glBindTexture(GL_TEXTURE_2D, g_crop_tex);
    if (g_crop_tex_w != w || g_crop_tex_h != h) {
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glCopyTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 0, 0, w, h, 0);
        g_crop_tex_w = w;
        g_crop_tex_h = h;
    } else {
        glCopyTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 0, 0, w, h);
    }

    float lo = 0.5f - frac * 0.5f;
    float hi = 0.5f + frac * 0.5f;
    const float verts[] = {-1.f, -1.f, lo, lo, 1.f, -1.f, hi, lo, -1.f, 1.f, lo, hi, 1.f, 1.f, hi, hi};

    glViewport(0, 0, w, h);
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_BLEND);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_CULL_FACE);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glUseProgram(g_crop_program);
    glUniform1i(g_crop_sampler_loc, 0);
    if (g_crop_pos_loc >= 0) {
        glEnableVertexAttribArray(g_crop_pos_loc);
        glVertexAttribPointer(g_crop_pos_loc, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float), verts);
    }
    if (g_crop_uv_loc >= 0) {
        glEnableVertexAttribArray(g_crop_uv_loc);
        glVertexAttribPointer(g_crop_uv_loc, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float), verts + 2);
    }
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);

    if (g_crop_pos_loc >= 0 && prev_pos_enabled != GL_TRUE) {
        glDisableVertexAttribArray(g_crop_pos_loc);
    }
    if (g_crop_uv_loc >= 0 && prev_uv_enabled != GL_TRUE) {
        glDisableVertexAttribArray(g_crop_uv_loc);
    }
    glUseProgram(static_cast<GLuint>(prev_program));
    glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(prev_tex));
    glActiveTexture(static_cast<GLenum>(prev_active));
    glBindFramebuffer(GL_FRAMEBUFFER, static_cast<GLuint>(prev_fbo));
    glViewport(prev_vp[0], prev_vp[1], prev_vp[2], prev_vp[3]);
    glScissor(prev_scissor_box[0], prev_scissor_box[1], prev_scissor_box[2], prev_scissor_box[3]);
    glColorMask(prev_mask[0], prev_mask[1], prev_mask[2], prev_mask[3]);
    if (prev_scissor) glEnable(GL_SCISSOR_TEST);
    if (prev_blend) glEnable(GL_BLEND);
    if (prev_depth) glEnable(GL_DEPTH_TEST);
    if (prev_cull) glEnable(GL_CULL_FACE);
}

static void on_swap(void* /*user*/, EGLDisplay dpy, EGLSurface surface) {
    tick_if_needed();
    draw_crop_zoom(dpy, surface);
    draw_letterbox(dpy, surface);
}

static void show_key_window() {
    if (!mcpelauncher_show_window) {
        return;
    }
    g_rebinding = true;
    std::snprintf(g_key_label, sizeof(g_key_label), "Press a new key (current: %s)", key_name(g_zoom_key).c_str());
    static Control controls[1];
    controls[0].type = 3;
    controls[0].data.text.label = g_key_label;
    controls[0].data.text.size = 0;
    mcpelauncher_show_window(
        "Zoom key", 1, nullptr,
        [](void*) {
            g_rebinding = false;
            save_config();
        },
        1, controls);
}

static void show_settings_window() {
    if (!mcpelauncher_show_window) {
        return;
    }
    static Control c[3];
    c[0].type = 2;
    c[0].data.sliderfloat = {"Default zoom", 0.04f, g_default_fov, 0.80f, nullptr, [](void*, float v) {
                                 g_default_fov = v;
                                 save_config();
                             }};
    c[1].type = 2;
    c[1].data.sliderfloat = {"Bar height", 0.0f, g_bar_height, 0.30f, nullptr, [](void*, float v) {
                                 g_bar_height = v;
                                 save_config();
                             }};
    c[2].type = 2;
    c[2].data.sliderfloat = {"Ease speed", 2.0f, g_smooth_speed, 24.0f, nullptr, [](void*, float v) {
                                 g_smooth_speed = v;
                                 save_config();
                             }};
    mcpelauncher_show_window("Zoom settings", 0, nullptr, [](void*) { save_config(); }, 3, c);
}

static void init_menu() {
    void* libmenu = dlopen("libmcpelauncher_menu.so", RTLD_NOW);
    if (!libmenu) {
        return;
    }
    mcpelauncher_show_window =
        reinterpret_cast<decltype(mcpelauncher_show_window)>(dlsym(libmenu, "mcpelauncher_show_window"));
    mcpelauncher_close_window =
        reinterpret_cast<decltype(mcpelauncher_close_window)>(dlsym(libmenu, "mcpelauncher_close_window"));
    mcpelauncher_addmenu = reinterpret_cast<decltype(mcpelauncher_addmenu)>(dlsym(libmenu, "mcpelauncher_addmenu"));
    if (!mcpelauncher_addmenu) {
        return;
    }

    static MenuEntryABI items[4]{};
    items[0].name = "Change keybind";
    items[0].click = [](void*) { show_key_window(); };
    items[0].selected = [](void*) { return false; };
    items[1].name = "Settings";
    items[1].click = [](void*) { show_settings_window(); };
    items[1].selected = [](void*) { return false; };
    items[2].name = "Black bars";
    items[2].click = [](void*) {
        g_bars_on = !g_bars_on;
        save_config();
    };
    items[2].selected = [](void*) { return g_bars_on; };
    items[3].name = "Reset defaults";
    items[3].click = [](void*) {
        g_default_fov = 0.30f;
        g_bar_height = 0.16f;
        g_smooth_speed = 10.0f;
        g_bars_on = false;
        save_config();
    };
    items[3].selected = [](void*) { return false; };

    static MenuEntryABI zoom_menu{};
    zoom_menu.name = "Zoom";
    zoom_menu.length = 4;
    zoom_menu.subentries = items;
    mcpelauncher_addmenu(1, &zoom_menu);
}

static const std::byte* find_bytes(MemRange haystack, const void* needle, size_t needle_size) {
    if (!haystack.data || haystack.size < needle_size) {
        return nullptr;
    }
    return static_cast<const std::byte*>(memmem(haystack.data, haystack.size, needle, needle_size));
}

static const std::byte* find_pointer(MemRange haystack, const void* value) {
    return find_bytes(haystack, &value, sizeof(value));
}

static bool collect_mc_ranges(void* mc_lib) {
    g_readable.clear();
    g_writable.clear();
    g_executable.clear();
    auto visit = [&](const dl_phdr_info& info) -> int {
        void* handle = dlopen(info.dlpi_name, RTLD_NOLOAD);
        if (handle) {
            dlclose(handle);
        }
        if (handle != mc_lib) {
            return 0;
        }
        g_mc_base = info.dlpi_addr;
        for (int i = 0; i < info.dlpi_phnum; ++i) {
            const auto& ph = info.dlpi_phdr[i];
            if (ph.p_type != PT_LOAD || ph.p_memsz == 0) {
                continue;
            }
            MemRange range{reinterpret_cast<std::byte*>(info.dlpi_addr + ph.p_vaddr), ph.p_memsz};
            g_readable.push_back(range);
            if (ph.p_flags & PF_W) {
                g_writable.push_back(range);
            }
            if (ph.p_flags & PF_X) {
                g_executable.push_back(range);
            }
        }
        return 1;
    };
    dl_iterate_phdr(
        [](dl_phdr_info* info, size_t, void* data) { return (*static_cast<decltype(visit)*>(data))(*info); }, &visit);
    return !g_readable.empty();
}

static void** find_primary_vtable(const char* typeinfo_name) {
    const std::byte* name_addr = nullptr;
    size_t nlen = std::strlen(typeinfo_name) + 1;
    for (auto range : g_readable) {
        name_addr = find_bytes(range, typeinfo_name, nlen);
        if (name_addr) {
            break;
        }
    }
    if (!name_addr) {
        return nullptr;
    }
    const std::byte* typeinfo = nullptr;
    for (auto range : g_readable) {
        const std::byte* hit = find_pointer(range, name_addr);
        if (hit) {
            typeinfo = hit - sizeof(void*);
            break;
        }
    }
    if (!typeinfo) {
        return nullptr;
    }

    const std::byte* best = nullptr;
    auto consider = [&](MemRange range) {
        const std::byte* start = range.data;
        const std::byte* end = range.data + range.size;
        const auto* needle = reinterpret_cast<const std::byte*>(&typeinfo);
        for (const std::byte* p = start; p + sizeof(void*) <= end; p += sizeof(void*)) {
            if (std::memcmp(p, needle, sizeof(void*)) != 0 || p == typeinfo) {
                continue;
            }
            intptr_t offset_to_top = 0;
            if (p - sizeof(void*) >= start) {
                std::memcpy(&offset_to_top, p - sizeof(void*), sizeof(offset_to_top));
            }
            if (offset_to_top != 0) {
                continue;
            }
            best = p;
            return true;
        }
        return false;
    };
    for (auto range : g_writable) {
        if (consider(range)) {
            break;
        }
    }
    if (!best) {
        for (auto range : g_readable) {
            if (consider(range)) {
                break;
            }
        }
    }
    if (!best) {
        return nullptr;
    }
    return reinterpret_cast<void**>(const_cast<std::byte*>(best) + sizeof(void*));
}

static bool hook_camera_api() {
    void** vt = find_primary_vtable("9CameraAPI");
    if (!vt) {
        LOGE("Could not find CameraAPI primary vtable.");
        return false;
    }
    void** fn_slot = vt + 7;
    long page_size = sysconf(_SC_PAGESIZE);
    auto page = reinterpret_cast<uintptr_t>(fn_slot) & ~(static_cast<uintptr_t>(page_size) - 1);
    if (mprotect(reinterpret_cast<void*>(page), page_size, PROT_READ | PROT_WRITE) != 0) {
        LOGE("mprotect on CameraAPI vtable failed.");
        return false;
    }
    CameraAPI_tryGetFOV_orig = reinterpret_cast<decltype(CameraAPI_tryGetFOV_orig)>(*fn_slot);
    if (!CameraAPI_tryGetFOV_orig) {
        LOGE("CameraAPI::tryGetFOV slot was null.");
        return false;
    }
    *fn_slot = reinterpret_cast<void*>(&CameraAPI_tryGetFOV_hook);
    LOGI("Hooked CameraAPI::tryGetFOV orig=%p", reinterpret_cast<void*>(CameraAPI_tryGetFOV_orig));
    return true;
}


// --- 1.26.71 projection tanf call-site patch ---------------------------
// Byte signatures taken from libminecraftpe.so 1.26.71.1 x86_64
// (sha256 67a4a772c2815981f558c08ad1e6d8fa11559402043fb197e1fa59aa266e2848).
// Each is unique in .text and ends with the E8 call to tanf@plt; the
// rel32 is not part of the match. Decoded:
//   inline: movss xmm0,[r13+0x4c] (aspect) ... movss xmm0,[r13+0x50]
//           (mFieldOfView) ... divss xmm0,2 ; call tanf   (+0xc89d644)
//   helper: movss xmm0,[r14+0x4c] ... movss xmm0,[r14+0x50] ...
//           divss xmm0,2 ; call tanf                      (+0x9f4e74b)
static const unsigned char kSigInline[] = {
    0xf3, 0x41, 0x0f, 0x10, 0x45, 0x4c, 0xf3, 0x0f, 0x11, 0x85, 0x6c, 0xff,
    0xff, 0xff, 0xf3, 0x41, 0x0f, 0x10, 0x45, 0x50, 0xf3, 0x41, 0x0f, 0x10,
    0x4d, 0x54, 0xf3, 0x0f, 0x11, 0x8d, 0x60, 0xff, 0xff, 0xff, 0xf3, 0x41,
    0x0f, 0x10, 0x4d, 0x58, 0xf3, 0x0f, 0x11, 0x8d, 0x68, 0xff, 0xff, 0xff,
    0xb8, 0x02, 0x00, 0x00, 0x00, 0x0f, 0x57, 0xc9, 0xf3, 0x0f, 0x2a, 0xc8,
    0xf3, 0x0f, 0x5e, 0xc1, 0xe8,
};
static const unsigned char kSigHelper[] = {
    0xf3, 0x41, 0x0f, 0x10, 0x46, 0x4c, 0xf3, 0x0f, 0x11, 0x85, 0x0c, 0xff,
    0xff, 0xff, 0xf3, 0x41, 0x0f, 0x10, 0x46, 0x50, 0xf3, 0x0f, 0x10, 0x4b,
    0x54, 0xf3, 0x0f, 0x11, 0x8d, 0x04, 0xff, 0xff, 0xff, 0xf3, 0x0f, 0x10,
    0x4b, 0x58, 0xf3, 0x0f, 0x11, 0x8d, 0x08, 0xff, 0xff, 0xff, 0x41, 0xbe,
    0x02, 0x00, 0x00, 0x00, 0x0f, 0x57, 0xc9, 0xf3, 0x41, 0x0f, 0x2a, 0xce,
    0xf3, 0x0f, 0x5e, 0xc1, 0xe8,
};

// Find a signature in executable ranges. Returns the match only when
// it occurs exactly once; otherwise nullptr (never guess).
static const std::byte* find_unique_signature(const unsigned char* sig, size_t sig_size) {
    const std::byte* found = nullptr;
    for (auto range : g_executable) {
        const std::byte* p = range.data;
        size_t remaining = range.size;
        while (remaining >= sig_size) {
            const std::byte* hit = static_cast<const std::byte*>(memmem(p, remaining, sig, sig_size));
            if (!hit) {
                break;
            }
            if (found) {
                return nullptr;  // ambiguous
            }
            found = hit;
            size_t advance = static_cast<size_t>(hit - p) + 1;
            p += advance;
            remaining -= advance;
        }
    }
    return found;
}

static bool patch_call_site(const std::byte* call_site) {
    // call_site points at the E8 opcode; verify it really calls a PLT
    // stub (jmp qword ptr [rip+disp]) inside libminecraftpe.
    if (static_cast<unsigned char>(call_site[0]) != 0xe8) {
        return false;
    }
    int32_t rel = 0;
    std::memcpy(&rel, call_site + 1, sizeof(rel));
    uintptr_t target = reinterpret_cast<uintptr_t>(call_site) + 5 + rel;
    bool target_known = false;
    for (auto range : g_executable) {
        uintptr_t begin = reinterpret_cast<uintptr_t>(range.data);
        if (target >= begin && target + 6 <= begin + range.size) {
            const unsigned char* t = reinterpret_cast<const unsigned char*>(target);
            target_known = (t[0] == 0xff && t[1] == 0x25);
            break;
        }
    }
    if (!target_known) {
        LOGE("tanf call target %p is not a PLT stub; not patching.", reinterpret_cast<void*>(target));
        return false;
    }
    intptr_t new_rel = reinterpret_cast<intptr_t>(&zoom_tanf) -
                       (reinterpret_cast<intptr_t>(call_site) + 5);
    if (new_rel < INT32_MIN || new_rel > INT32_MAX) {
        LOGE("zoom_tanf out of rel32 range from %p; not patching.", call_site);
        return false;
    }
    long page_size = sysconf(_SC_PAGESIZE);
    uintptr_t page = reinterpret_cast<uintptr_t>(call_site) & ~(static_cast<uintptr_t>(page_size) - 1);
    // The 5-byte call may straddle a page boundary.
    size_t span = static_cast<size_t>((reinterpret_cast<uintptr_t>(call_site) + 5) - page);
    span = (span + page_size - 1) & ~(static_cast<size_t>(page_size) - 1);
    if (mprotect(reinterpret_cast<void*>(page), span, PROT_READ | PROT_WRITE | PROT_EXEC) != 0) {
        LOGE("mprotect on tanf call site failed.");
        return false;
    }
    int32_t rel32 = static_cast<int32_t>(new_rel);
    std::memcpy(const_cast<std::byte*>(call_site) + 1, &rel32, sizeof(rel32));
    __builtin___clear_cache(reinterpret_cast<char*>(const_cast<std::byte*>(call_site)),
                            reinterpret_cast<char*>(const_cast<std::byte*>(call_site)) + 5);
    mprotect(reinterpret_cast<void*>(page), span, PROT_READ | PROT_EXEC);
    return true;
}

static bool hook_projection_tanf() {
    const std::byte* inline_sig = find_unique_signature(kSigInline, sizeof(kSigInline));
    const std::byte* helper_sig = find_unique_signature(kSigHelper, sizeof(kSigHelper));
    if (!inline_sig || !helper_sig) {
        LOGE("1.26.71 projection signatures not found uniquely (inline=%p helper=%p).",
             inline_sig, helper_sig);
        return false;
    }
    const std::byte* inline_call = inline_sig + sizeof(kSigInline) - 1;
    const std::byte* helper_call = helper_sig + sizeof(kSigHelper) - 1;
    LOGI("Projection tanf sites: inline=libminecraftpe+0x%zx helper=libminecraftpe+0x%zx",
         static_cast<size_t>(reinterpret_cast<uintptr_t>(inline_call) - g_mc_base),
         static_cast<size_t>(reinterpret_cast<uintptr_t>(helper_call) - g_mc_base));
    // Patch both or neither: one unpatched projection would fight the
    // other (zoomed world with unzoomed matrices, or vice versa).
    // patch_call_site validates before writing, so a validation
    // failure on the second site after the first succeeded would
    // leave a half patch; validate by checking both targets first
    // via a dry run is not possible, so patch helper first (its
    // failure modes are identical) and report loudly if inline then
    // fails -- in that case zoom still works through the helper
    // matrices and crop fallback stays off to avoid double zoom.
    if (!patch_call_site(helper_call)) {
        return false;
    }
    if (!patch_call_site(inline_call)) {
        LOGE("Inline projection tanf patch failed; helper patch only.");
    }
    LOGI("Hooked 1.26.71 projection tanf (true FOV zoom).");
    return true;
}

static void on_window_created(void* /*user*/) {
    void* window = game_window_get_primary_window();
    if (!window) {
        return;
    }
    game_window_add_keyboard_callback(window, nullptr, on_key);
    game_window_add_mouse_scroll_callback(window, nullptr, on_scroll);
}

extern "C" __attribute__((visibility("default"))) void mod_preinit() {}

extern "C" __attribute__((visibility("default"))) void mod_init() {
    LOGI("Loading zoom.");
    load_config();
    g_session_fov = g_default_fov;

    void* gw = dlopen("libmcpelauncher_gamewindow.so", RTLD_NOW);
    if (!gw) {
        LOGE("dlopen libmcpelauncher_gamewindow.so failed: %s", dlerror());
        return;
    }
    game_window_is_mouse_locked =
        reinterpret_cast<decltype(game_window_is_mouse_locked)>(dlsym(gw, "game_window_is_mouse_locked"));
    game_window_get_primary_window =
        reinterpret_cast<decltype(game_window_get_primary_window)>(dlsym(gw, "game_window_get_primary_window"));
    game_window_add_window_creation_callback = reinterpret_cast<decltype(game_window_add_window_creation_callback)>(
        dlsym(gw, "game_window_add_window_creation_callback"));
    game_window_add_keyboard_callback =
        reinterpret_cast<decltype(game_window_add_keyboard_callback)>(dlsym(gw, "game_window_add_keyboard_callback"));
    game_window_add_mouse_scroll_callback = reinterpret_cast<decltype(game_window_add_mouse_scroll_callback)>(
        dlsym(gw, "game_window_add_mouse_scroll_callback"));
    game_window_add_swap_buffers_callback = reinterpret_cast<decltype(game_window_add_swap_buffers_callback)>(
        dlsym(gw, "game_window_add_swap_buffers_callback"));

    void* mc = dlopen("libminecraftpe.so", RTLD_NOLOAD);
    if (!mc) {
        mc = dlopen("libminecraftpe.so", RTLD_NOW);
    }
    bool hooked = false;
    if (mc && collect_mc_ranges(mc)) {
        // Old versions: CameraAPI vtable (original mod path).
        // 1.26.71: CameraAPI is gone; patch the projection tanf sites.
        hooked = hook_camera_api() || hook_projection_tanf();
    }
    if (!hooked) {
        g_fallback_crop = true;
        LOGI("No FOV hook; using framebuffer crop-zoom fallback.");
    }

    init_menu();
    game_window_add_window_creation_callback(nullptr, on_window_created);
    if (game_window_add_swap_buffers_callback) {
        game_window_add_swap_buffers_callback(nullptr, on_swap);
        LOGI("Letterbox via swap-buffers callback.");
    } else {
        LOGI("No swap-buffers callback; bars disabled.");
        g_bars_on = false;
    }
    LOGI("Zoom ready.");
}
