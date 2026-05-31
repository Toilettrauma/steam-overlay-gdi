// Общие forward-declarations и shared globals.

#pragma once

#include <Windows.h>

// Окно нашего «процесса игры». Используется в gdi_render (back-buffer),
// fake_renderer (v11_ScreenSize), ipc_streams (PIDStream device_handle).
// Определено в steam-ipc-server.cpp (main TU).
extern HWND g_hwnd;
