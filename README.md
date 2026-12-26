# Worms World Party Remastered — Native Android ARM64 Static Recompilation

A native **Android ARM64 (`arm64-v8a`)** static x86-to-C11 recompilation of **Worms World Party Remastered (GOG v1.1.34)**, lifting both `w2.exe` (53,205 functions) and `Landgen.exe` (369 functions) cleanly into portable C11 with zero x86 emulation or JIT overhead.

| Main Menu (1280×720 HD) | Live Match (1280×720 HD) |
|---|---|
| ![Main Menu](docs/screenshots/main_menu.png) | ![In Match](docs/screenshots/in_match.png) |

## Architecture Highlights

- **Dual-Binary Static x86-to-C11 Lifter (`tools/wwp_lift.py`)**: Statically lifts both `w2.exe` (`0` unhandled instructions, 303 vector ops) and `Landgen.exe` (`lg_` symbol prefix, `0` unhandled instructions) into C11 translation units.
- **In-Process `Landgen.exe` Map Generator (`runtime/wwp_landgen.c`)**: Intercepts `CreateProcessA("landgen.exe ...")` and executes the lifted `Landgen.exe` in an isolated 32 MB guest arena routed through the parent VFS — supporting `/preview`, `/generate`, `/thumbnail`, custom maps, and missions with zero `fork`/`exec` on Android.
- **Direct3D 9 + `Fade.fx` Shim (`runtime/wwp_d3d9.c`)**: Compact D3D9 COM implementation (`IDirect3D9`, `IDirect3DDevice9`, textures, surfaces, vertex buffers, `ID3DXEffect` for `data/Gfx/Fade.fx`) backed by GLES2 presentation at native 16:9 HD (`1280×720`).
- **Win32/MFC + GDI+ UI Layer (`runtime/win32_ui.c`, `runtime/win32_gdi.c`, `runtime/wwp_gdiplus.c`)**: Complete Win32 dialog/control engine, `MSIMG32.dll` (`TransparentBlt`/`AlphaBlend`), and all 25 imported `gdiplus.dll` flat C API calls backed by `stb_image`.
- **Audio, LeadTools 10, Networking, Galaxy & XInput**:
  - `DSOUND.dll` + `WINMM.dll` (`mmio*`) + miniaudio/Oboe audio mixing, with transparent lossless FLAC decoding for `.wav` assets $\ge 128\text{ KB}$.
  - LeadTools 10 (`LTKRN10N.dll` / `LTFIL10N.DLL`) codec shims.
  - `WSOCK32.dll` + `WS2_32.dll!WSAAccept` + `IPHLPAPI.DLL` for Wi-Fi / LAN TCP/IP multiplayer.
  - Offline/local-ready `Galaxy.dll` C++ vtable stub (`CreateInstance`, `GetInstance`, `ResetInstance`, `GetErrorManager`).
  - Native `XINPUT1_3.dll` (`XInputGetState`) bridge for Bluetooth/USB controllers.

## Android Touch-First UX

- **Virtual Analog Joystick & Vector Action HUD**: Bottom-left `RadialGamePad` analog stick + ergonomic bottom-right translucent action orbs (`FIRE` with live power-charge arc, `WEAPONS`, `JUMP`, `BACKFLIP`, `FUSE` 1s–5s), auto-hidden in menus and during loading screens.
- **1:1 Touch Camera & Targeting**: Drag to pan the battlefield 1:1 with zero runaway edge-scroll, double-tap to snap back to the active worm, and 1-tap world-space targeting for Homing Missile, Air Strike, Teleport, and Girder.
- **GPU-Magnified Weapon Panel & Esc Pause Menu**: Sharp-bilinear upscaled Weapon Panel with 1-tap instant selection, plus direct touch support for the in-match Esc Pause Menu and Hide Cursor toggle (default ON).
- **Auto-Fading Quick Menu Drawer**: Right-edge drawer for Display `FIT/FILL`, Mute, Touch Controls, Hide Cursor, Wi-Fi LAN IP tap-to-copy, Refocus Worm, Switch Worm, Grenade Fuse `1s–5s`, Pause/Esc, Quit to Menu, and Exit App.
- **Automatic Android IME**: Opens only when explicitly tapping an editable Win32 `EDIT` control.

## Building & Testing Locally

> **Note:** Retail game files are never committed to this repository. Supply your own legally owned copy of **Worms World Party Remastered (GOG v1.1.34)**.

```bash
# 1. Lift w2.exe and Landgen.exe
python3 tools/wwp_lift.py "/path/to/Worms World Party Remastered" -o generated

# 2. Verify SIMD instruction parity (requires unicorn)
python3 tests/compare_simd.py generated

# 3. Build headless host runner and run full CTest suite
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DWWP_ASSETS="/path/to/Worms World Party Remastered"
cmake --build build -j4
ctest --test-dir build --output-on-failure

# 4. Pack lossless Android assets (requires ffmpeg for lossless FLAC)
python3 tools/pack_android_assets.py "/path/to/Worms World Party Remastered" inputs/android_assets/wwp \
  --image-bin generated/exe/image.bin \
  --landgen-bin generated/landgen/image.bin
```
