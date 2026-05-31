// Public API библиотеки.
//
// Подцепляем Steam overlay (FPS counter, notifications, Shift+Tab UI,
// screenshots) к существующему Win32-окну и его back-buffer'у. Никаких
// хуков на чужие функции, никакого injection — чистый IPC контракт с
// gameoverlayui64.exe через GameOverlayRenderer.dll.
//
// Платформа: Win32 / x86-32. Сборка как DLL/SO для других архитектур
// потребует перенесения naked __thiscall thunk'ов.

#pragma once

#include <cstdint>
#include <Windows.h>

#ifdef __cplusplus
extern "C" {
#endif

// Инициализация. Делать ОДИН РАЗ после CreateWindow + ShowWindow.
//
//   appid: Steam AppID к которой подключаемся (480 = Spacewar для тестов).
//   hwnd:  ваше окно. Должно быть видимым (overlay использует его HWND для
//          cursor mapping и raw input). Raw input регистрируется на это
//          окно — caller НЕ должен сам RegisterRawInputDevices.
//
// Возвращает false если: Steam не запущен, SteamAPI_Init упал, или
// GameOverlayRenderer.dll не загружен (Steam отключил overlay в настройках).
bool SteamOverlay_Init(uint32_t appid, HWND hwnd);

// Per-frame: блендит overlay UI поверх ваших пикселей.
//
//   pixels: BGRA8 top-down DIB-style buffer с уже отрендеренной сценой
//           игры. Overlay рисуется ПОВЕРХ (alpha-blend).
//   width, height: размеры буфера = текущий client area HWND'а.
//
// До вызова: ваш back-buffer содержит сцену игры.
// После вызова: ваш back-buffer = сцена + overlay (если есть что показать).
//
// Caller остаётся ответственным за Present (BitBlt в окно или эквивалент).
//
// Заодно внутри: SteamAPI_RunCallbacks(), heartbeat в secondary stream,
// screenshot capture если F12 был нажат в прошлом кадре.
void SteamOverlay_RenderFrame(uint32_t* pixels, int width, int height);

// Cleanup. SteamAPI_Shutdown + освобождение наших ресурсов.
void SteamOverlay_Shutdown();

#ifdef __cplusplus
}
#endif
