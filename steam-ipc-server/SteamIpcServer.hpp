// Internal shared header — общий g_hwnd.
//
// Определён в SteamOverlay.cpp (public API impl). Читается из:
//   - FakeRenderer.cpp: Handler_ScreenSize / GetOutputBounds / GetHWND
//
// Не часть public API. Демо steam-ipc-server.cpp хранит свой HWND отдельно
// и передаёт его через SteamOverlay_Init.

#pragma once

#include <Windows.h>

extern HWND g_hwnd;
