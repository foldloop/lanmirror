# LanMirror Windows Client

Native C++17 Windows client for LanMirror (`SPEC.md` protocol v1). Single static executable built with `mingw-w64`, using Win32, Winsock2, Media Foundation (`CLSID_CMSH264DecoderMFT`), and Direct3D 11 (`R8_UNORM` + `R8G8_UNORM` NV12 shader rendering). No FFmpeg, SDL, or Electron dependencies.

## Directory Layout

- `src/protocol.h` — Frame header codec (16-byte big-endian), message types (`HELLO`, `VIDEO_*`, `AUDIO_FRAME`, `CONTROL`, etc.), lightweight JSON escaping/parsing, `ComPtr` RAII wrapper, UTF-8/UTF-16 helpers
- `src/net.h`, `src/net.cpp` — Winsock2 TCP client (`27183`, `TCP_NODELAY`), reader/writer threads, token/code handshake (`HELLO` / `HELLO_OK` / `ERROR`), `AUDIO_FRAME` dispatch, `PING`/`PONG` RTT, 4 MiB payload limit
- `src/audio.h`, `src/audio.cpp` — WASAPI shared-mode low-latency PCM audio renderer (48 kHz stereo s16le, 40 ms buffer, >100 ms backlog drop)
- `src/mdns.h`, `src/mdns.cpp` — Windows DNS-SD (`DnsServiceBrowse` / `DnsServiceResolve` for `_lanmirror._tcp.local`) LAN device discovery
- `src/decoder.h`, `src/decoder.cpp` — Annex B SPS RBSP parser and Media Foundation H.264 MFT decoder (`MF_LOW_LATENCY`, `MFVideoFormat_NV12`, stream-change handling, latest-frame drain, throttled `REQUEST_KEYFRAME`)
- `src/renderer.h`, `src/renderer.cpp` — D3D11 device/swapchain, dynamic NV12 dual textures (`R8_UNORM` + `R8G8_UNORM`), runtime `D3DCompile` BT.601 limited-range pixel shader, letterbox viewport, vsync `Present(1, 0)`
- `src/keymap.h` — Game-mode key/joystick/mouse-sensitivity config (`lanmirror-keys.ini`), virtual key parser/formatter
- `src/updater.h` — Startup WinHTTP GitHub release version check (`0.3.0`)
- `src/main.cpp` — Win32 connect UI (`lanmirror.ini` IP/token persistence, mDNS device list, auto-connect & 1/2/4s reconnect backoff), CLI direct connect, video window, keyboard/mouse/clipboard input, one-key game mode & pointer lock, 1 Hz title-bar stats & audio status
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

1. Start streaming on the Android app; it will appear in the **Discovered LAN Devices** list via DNS-SD (`_lanmirror._tcp.local`), or note its IP address and 6-digit pairing code.
2. Run `lanmirror.exe`, click a discovered device (or enter the IP) and pairing code, and click **Connect** (or press **Enter**).
3. After pairing succeeds, the IP and `token` are saved to `lanmirror.ini` in the same directory as `lanmirror.exe`. Subsequent launches and connections auto-authenticate with the saved token (leaving the pairing code blank), falling back to code entry if the token is rejected. Unexpected disconnects auto-reconnect with 1s / 2s / 4s backoff.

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
| `F8` | In game mode: toggle pointer lock independently (`[视角锁定]`, hide & clip cursor, center-warp aim slide on id `0`, left-click center fire) |
| `F9` | Toggle one-key game mode (auto-enters fullscreen + pointer lock; WASD virtual joystick, mouse aim, default example keys `Space/J/K/L/U/I` — press `F10` to customize; exiting restores window & unlocks pointer) |
| `F10` | Toggle visual key-mapping editor (click to bind/rebind, drag to move, right-click to delete, wheel to resize joystick, `Ctrl+Wheel` for mouse sensitivity; auto-saves `lanmirror-keys.ini`) |
| `F11` | Toggle fullscreen |
| `Esc` | Cancel pending bind / exit key editor / exit game mode (with fullscreen & pointer lock) / exit fullscreen |

## Known Limitations

- **Runtime requirement**: Targets Windows 10/11 (or Windows 8/7 with Media Foundation H.264 decoder and `d3dcompiler_47.dll` / `d3dcompiler_43.dll` installed). Windows N editions require the Media Feature Pack for `CMSH264DecoderMFT`. DNS-SD mDNS discovery requires Windows 10 1903+ (`dnsapi.dll` `DnsServiceBrowse`).
- **Audio playback**: Uses WASAPI shared mode (`48000 Hz` stereo PCM s16le). Apps on Android that disallow `AudioPlaybackCapture` produce silence (`音频: 静默`).
- **Text input**: Printable characters are buffered in the title bar preview and committed to the phone when **Enter** is pressed (per protocol v1).
