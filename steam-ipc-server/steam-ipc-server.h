// Internal shared header — общий g_hwnd.
//
// Определён в steam_overlay.cpp (public API impl). Читается из:
//   - fake_renderer.cpp: Handler_ScreenSize / GetOutputBounds / GetHWND
//
// Не часть public API. Демо steam-ipc-server.cpp хранит свой HWND отдельно
// и передаёт его через SteamOverlay_Init.

#pragma once

#include <Windows.h>

extern HWND g_hwnd;
