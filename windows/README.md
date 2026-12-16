# LanMirror Windows Client

Native C++17 Windows client for LanMirror (`SPEC.md` protocol v1). Single static executable built with `mingw-w64`, using Win32, Winsock2, Media Foundation (`CLSID_CMSH264DecoderMFT`), and Direct3D 11 (`R8_UNORM` + `R8G8_UNORM` NV12 shader rendering). No FFmpeg, SDL, or Electron dependencies.

## Directory Layout

- `src/protocol.h` — Frame header codec (16-byte big-endian), message types, lightweight JSON escaping/parsing, `ComPtr` RAII wrapper, UTF-8/UTF-16 helpers
- `src/net.h`, `src/net.cpp` — Winsock2 TCP client (`27183`, `TCP_NODELAY`), reader/writer threads, handshake (`HELLO` / `HELLO_OK` / `ERROR`), `PING`/`PONG` RTT, 4 MiB payload limit
- `src/decoder.h`, `src/decoder.cpp` — Annex B SPS RBSP parser and Media Foundation H.264 MFT decoder (`MF_LOW_LATENCY`, `MFVideoFormat_NV12`, stream-change handling, latest-frame drain, throttled `REQUEST_KEYFRAME`)
- `src/renderer.h`, `src/renderer.cpp` — D3D11 device/swapchain, dynamic NV12 dual textures (`R8_UNORM` + `R8G8_UNORM`), runtime `D3DCompile` BT.601 limited-range pixel shader, letterbox viewport, vsync `Present(1, 0)`
- `src/main.cpp` — Win32 connect UI (`lanmirror.ini` persistence), CLI direct connect, video window, keyboard/mouse/clipboard input, 1 Hz title-bar stats
- `build-windows.sh` — Cross-compilation script outputting `../dist/lanmirror.exe`

## Build

Requires `x86_64-w64-mingw32-g++` (on Debian/Ubuntu: `sudo apt install g++-mingw-w64-x86-64`).

```bash
./windows/build-windows.sh
```

Output: `dist/lanmirror.exe`

### mingw-w64 & Shader Compilation Notes

- **Shaders**: Compiled at runtime from embedded HLSL (`vs_4_0` / `ps_4_0`) by dynamically loading `d3dcompiler_47.dll` (fallback `d3dcompiler_43.dll`) via `LoadLibraryW` + `GetProcAddress("D3DCompile")`. This avoids precompiled bytecode blobs and avoids import-library name differences (`-ld3dcompiler` vs `-ld3dcompiler_47`) across mingw-w64 toolchains.
- **Media Foundation GUIDs**: `CLSID_CMSH264DecoderMFT` and `MF_LOW_LATENCY` are defined directly in `src/decoder.cpp` so linking succeeds with `-lmfuuid -luuid` without requiring `-lwmcodecdspuuid` or `INITGUID`.

## Usage

### GUI Launch

1. Start streaming on the Android app and note the IP address and 6-digit pairing code.
2. Run `lanmirror.exe`, enter the IP and pairing code, and click **Connect** (or press **Enter**).
3. The last used IP is saved to `lanmirror.ini` in the same directory as `lanmirror.exe`.

### Command-Line Direct Connect

```powershell
lanmirror.exe <phone-ip> <pairing-code>
```

## Controls & Shortcuts

| Input / Shortcut | Action |
|---|---|
| Left Click / Drag | `stroke_start` / `stroke_move` (60/s throttled) / `stroke_end` (normalized; black bars ignored) |
| Mouse Wheel | Vertical `swipe` at cursor (`0.25` screen height, `200ms`; wheel up = content-up swipe) |
| Right Click | `global back` |
| Middle Click | `global home` |
| Typing + Enter | Accumulate characters locally; **Enter** sends accumulated `text` (or `key enter` if empty) |
| Backspace | Deletes last buffered character if non-empty; otherwise sends `key backspace` |
| `Ctrl + V` | Sends Windows clipboard Unicode text as `text` |
| `Ctrl + 1` / `2` / `3` | Switch quality profile: `eco` / `balanced` / `smooth` |
| `Ctrl + B` | `global back` |
| `Ctrl + H` | `global home` |
| `Ctrl + R` | `global recents` |
| `F11` | Toggle fullscreen |
| `Esc` | Exit fullscreen |

## Known Limitations

- **Runtime requirement**: Targets Windows 10/11 (or Windows 8/7 with Media Foundation H.264 decoder and `d3dcompiler_47.dll` / `d3dcompiler_43.dll` installed). Windows N editions require the Media Feature Pack for `CMSH264DecoderMFT`.
- **Single-touch only**: Multi-touch gestures (pinch-to-zoom) are not supported per MVP spec.
- **Text input**: Printable characters are buffered in the title bar preview and committed to the phone when **Enter** is pressed (per protocol v1).
- **Audio / Discovery**: No audio forwarding or mDNS discovery (MVP non-goals).
