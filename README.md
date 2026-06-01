# steam_overlay

Drop-in Steam overlay (FPS counter, notifications, Shift+Tab UI, screenshots,
chat) for any **Win32 / x86-32** application — including games that don't use
Direct3D or OpenGL and have no Steam integration of their own.

🇷🇺 [README на русском](README.ru.md)

## What it does

Most Steam overlay tutorials assume your game uses D3D or GL: you hand Steam
a swap-chain pointer, it draws on top. This library is for the rest — pure
GDI games, RPG Maker engines, custom 2D renderers, anything that owns a
plain pixel buffer it `BitBlt`s into a window.

No hooks into the target process. No DLL injection. Just IPC into Steam's
`GameOverlayRenderer.dll` (which Steam already injects into any Steamworks-
initialized process) over its own shared-memory protocol, with a fake
software renderer that paints the overlay UI into a buffer you provide.

## How it works

`GameOverlayRenderer.dll` exposes a paint-command stream (texture upload,
draw-rect, set-scissor, …) that's normally consumed by a per-graphics-API
renderer (`COverlayGLRenderer`, `CDirectDrawRenderer<>`, etc.). We register
a custom renderer (`GDIFakeRenderer`) that satisfies the same vtable contract
and turns every paint command into a software blit into the caller's buffer.

Internal pieces:

| File | Responsibility |
|---|---|
| `SteamOverlay.*` | Public API. Init / per-frame / shutdown. |
| `SteamLoader.*` | Dynamic load of `steam_api.dll`. Steam is an **optional** runtime dependency — `SteamOverlay_Init` returns `false` cleanly if the DLL is missing. |
| `DllResolver.*` | Resolves all needed RVAs and globals inside `GameOverlayRenderer.dll` from **byte signatures** at runtime, so the library survives Steam updates. |
| `FakeRenderer.*` | The `GDIFakeRenderer` vtable: `ScreenSize`, `GetOutputBounds`, `DrawRect`, `LoadTexture`, screenshot capture, etc. |
| `GdiRender.*` | Software blitter — straight-alpha texture × color modulate. |
| `IpcStreams.*` | Thin wrappers around Steam's `CSharedMemStream` (paint / input / screenshot streams). |
| `Logger.*` | Logging facade (compatible with `rm_modloader::Logger`). |

Reverse-engineering notes live in [`REVERSE_NOTES.md`](REVERSE_NOTES.md),
[`OVERLAY_PROTOCOL.md`](OVERLAY_PROTOCOL.md), and [`PIDSTREAM_HANDSHAKE.md`](PIDSTREAM_HANDSHAKE.md).

## Build

Windows + MSVC, 32-bit only.

```cmd
:: from a Visual Studio "x86 Native Tools" prompt
cmake -B out -A Win32
cmake --build out --config Release
```

The Steamworks SDK is fetched automatically via `FetchContent`
([julianxhokaxhiu/SteamworksSDKCI](https://github.com/julianxhokaxhiu/SteamworksSDKCI)).
To use a local clone instead, drop it at `./SteamworksSDKCI/`.

You also need Steam running and the `steam_api.dll` reachable at runtime
(the demo copies it next to the exe automatically).

## Usage

The whole public surface is three functions:

```cpp
#include "SteamOverlay.hpp"

// once after CreateWindow + ShowWindow.
// appid is optional — pass 0 if your app determines it some other way
// (steam_appid.txt, env vars, launcher context).
SteamOverlay_Init(hwnd, /*appid*/ 480);

// per frame, AFTER you've drawn your scene into the buffer.
// pixels is BGRA8. bottom_up=true if biHeight in your DIB is positive
// (row 0 = bottom of the image).
SteamOverlay_RenderFrame(pixels, width, height, /*bottom_up*/ false);

// on exit
SteamOverlay_Shutdown();
```

See [`steam-ipc-server/steam-ipc-server.cpp`](steam-ipc-server/steam-ipc-server.cpp)
for a minimal Win32 demo (~180 LoC).

Shift+Tab opens the overlay, F12 saves a screenshot. Friend invites,
notifications, FPS counter — all from Steam itself, the library just gives
it a surface to draw on.

## Limitations

- **x86 / 32-bit Windows only.** The fake-renderer vtable uses `__thiscall`
  thunks that aren't ported to x64.
- **Software blit.** Every paint command is a CPU memcpy/blend into your
  buffer. Fine for overlay-on-2D-game workloads; not what you want over a
  GPU game (use the official Steamworks D3D/GL integration there).
- **Reverse-engineered.** Signature scans target `GameOverlayRenderer.dll`
  build `2026-05-28` and known older builds. A future Steam update may
  break one of the signatures — they're commented and easy to refresh.
- **No broadcasting / Game Recording UI.** "Invite to broadcast" is gated by
  Valve's backend per AppID — it won't appear regardless of how perfect the
  overlay is, unless your AppID is registered as broadcast-capable.

## Disclaimer

This library uses a reverse-engineered IPC contract with
`GameOverlayRenderer.dll`. It's not affiliated with, endorsed by, or
supported by Valve. It does not modify Steam binaries, inject into other
processes, or bypass any DRM. RE was done strictly for interoperability.

Use at your own risk; Steam updates may break it at any time.

## License

[MIT](LICENSE).
