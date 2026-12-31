# SmoothZoom for Minecraft 1.26.71 (mcpelauncher-linux / Trinity)

Rebuild of [caffeinepx/smoothzoom-mcpelinux](https://github.com/caffeinepx/smoothzoom-mcpelinux)
(same behavior, menu, `zoom.conf`, defaults) for **Minecraft 1.26.71.1 x86_64**.

Hold **C** to zoom (eased), scroll while holding to zoom further,
release to ease back. Each hold starts from the default zoom.
Launcher overlay **Mods → Zoom** rebinds the key and changes default
zoom / bar height / ease speed / black bars.

Default `zoom.conf`:

```ini
zoomFov=0.3000
barHeight=0.1600
smoothSpeed=10.0000
bars=0
```

## Install (Trinity Launcher Flatpak)

```bash
# delete old zoom mods first (v1-v9 etc.), keep only this one
cp libzoom-x86_64-1.26.71.so ~/.var/app/com.trench.trinity.launcher/data/mcpelauncher/mods/
```

Restart the game. Expected log:

```
[Zoom] Loading zoom.
[Zoom] Could not find CameraAPI primary vtable.
[Zoom] Projection tanf sites: inline=libminecraftpe+0xc89d644 helper=libminecraftpe+0x9f4e74b
[Zoom] Hooked 1.26.71 projection tanf (true FOV zoom).
[Zoom] Letterbox via swap-buffers callback.
[Zoom] Zoom ready.
```

If instead you see `No FOV hook; using framebuffer crop-zoom fallback.`,
the game build does not match the signatures below and zoom falls back
to magnifying the finished frame (HUD zooms too, less sharp).

## Why the original broke, and the new hook (RE notes)

- Original mod hooked `CameraAPI::tryGetFOV` via the `9CameraAPI` RTTI
  vtable. In 1.26.71 that class is gone (camera is ECS:
  `MinecraftCamera::CameraComponent`, `CameraAPIComponent`,
  `VanillaCameraAPIComponent`); no `9CameraAPI` string exists in
  `libminecraftpe.so`.
- Analyzed: `minecraft-1.26.71.1-x86_64.apk`
  sha256 `64558453727969a3ae6e3b2b95422fac5f80e8c7966e0820ebfb01b281c37b06`,
  `lib/x86_64/libminecraftpe.so` (414,404,392 bytes)
  sha256 `67a4a772c2815981f558c08ad1e6d8fa11559402043fb197e1fa59aa266e2848`.
  This is the same binary the earlier v2-v9 test logs came from
  (call sites match exactly).
- `CameraComponent`: aspect at `+0x4c`, `mFieldOfView` (radians,
  full FOV) at `+0x50`, near `+0x54`, far `+0x58`.
- The main-camera projection is built in exactly two places, both
  computing `tanf(mFieldOfView / 2)`:
  1. inline in the ECS camera system `+0xc89d330`, tanf call
     `+0xc89d644`, projection matrix written to a component slot;
  2. helper `+0x9f4e620` (sole caller `+0xc89d8b2`), tanf call
     `+0x9f4e74b`, view/projection matrices written to its 1st arg.
  (Earlier v2-v9 builds misidentified these: the scan picked the
  previous function `+0x9f4e580`, a destructor, and treated the whole
  ECS system as the projection function, then searched the heap for
  the component. None of that is needed.)
- Both call sites are found by unique 65-byte signatures (verified
  unique in `.text`, call target verified as the `tanf@plt` stub
  `+0x17e6c990`) and patched to `zoom_tanf()`. Its argument is the
  half-FOV in radians — the same units `tryGetFOV` returned
  (rest ≈ 0.70 at the default 80° FOV, default zoom 0.30) — so the
  original easing/scroll/config code is unchanged. The component is
  never written; rest FOV is learned from the game while not zooming.
- Frustum-culling tanf (`+0x835932c`) is deliberately not patched:
  culling stays at the wider rest FOV, which is safe.
- Old versions with CameraAPI still use the original vtable hook.
  If neither hook applies, framebuffer crop-zoom fallback is used.

## Build

Android NDK r30 + CMake, same as upstream:

```bash
export ANDROID_NDK_HOME=/path/to/android-ndk-r30
cmake -S . -B build \
  -DCMAKE_TOOLCHAIN_FILE="$ANDROID_NDK_HOME/build/cmake/android.toolchain.cmake" \
  -DANDROID_ABI=x86_64 -DANDROID_PLATFORM=android-24 \
  -DANDROID_STL=c++_shared -DCMAKE_BUILD_TYPE=Release
cmake --build build -j$(nproc)
```

## Status

Built clean with NDK r30, x86_64, exports `mod_init`/`mod_preinit`.
Signatures and call targets verified offline against the exact
1.26.71.1 binary above. Not yet tested in-game — send the `[Zoom]`
log lines if anything differs.

License: MIT (see LICENSE), based on caffeinepx/smoothzoom-mcpelinux.
