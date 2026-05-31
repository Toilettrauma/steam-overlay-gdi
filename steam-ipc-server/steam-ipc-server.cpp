// steam-ipc-server.cpp — попытка №2.
//
// Идея: вместо самостоятельного парсинга PaintCmdStream'а делаем «свой»
// device_context (= render device) с vtable'ом, реализующим LoadTexture /
// DrawTexturedRect / DeleteTexture через GDI. Затем вызываем настоящий
// dispatcher GameOverlayRenderer.dll!M_ProcessPaintStream(our_device,
// g_SharedPaintStream) — он сам прочитает опкоды из shared memory и
// дёрнет наши vtable-методы.
//
// Старый passive-reader в steam-ipc-server-paintreader.cpp.

#include "steam-ipc-server.h"
#include "Steam/steam_api.h"

#include "dll_resolver.h"
#include "fake_renderer.h"
#include "gdi_render.h"
#include "ipc_streams.h"

#define WIN32_MEAN_AND_LEAN
#include <Windows.h>

#include <cstdint>
#include <iostream>

#pragma comment(lib, "Msimg32")  // AlphaBlend

HWND g_hwnd = nullptr;

static LRESULT CALLBACK WndProc(HWND hWnd, UINT msg, WPARAM w, LPARAM l) {
	switch (msg) {
	case WM_DESTROY: PostQuitMessage(0); return 0;
	case WM_ERASEBKGND: return 1; // мы сами рисуем фон, не давать GDI клирить
	case WM_SIZE:
		// Уничтожаем back-buffer DIB — следующий main loop iteration пересоздаст
		// его в новом размере (через Tex_EnsureBackBuffer ← Tex_ClearBackBuffer).
		Tex_OnWindowResize();
		return 0;
	case WM_PAINT: {
		PAINTSTRUCT ps;
		HDC hdc = BeginPaint(hWnd, &ps);
		if (g_back_dc) {
			BitBlt(hdc, 0, 0, g_back_w, g_back_h, g_back_dc, 0, 0, SRCCOPY);
		}
		EndPaint(hWnd, &ps);
		return 0;
	}
	case WM_KEYDOWN: {
		// F1..F4 = ручной перебор InputStream опкодов.
		if (w == VK_F1) { std::cout << "[F1] InputStream opcode=0 (enable)"  << std::endl; SendOverlayActivate(0); }
		if (w == VK_F2) { std::cout << "[F2] InputStream opcode=1 (disable)" << std::endl; SendOverlayActivate(1); }
		if (w == VK_F3) { std::cout << "[F3] InputStream opcode=2"           << std::endl; SendOverlayActivate(2); }
		if (w == VK_F4) { std::cout << "[F4] InputStream opcode=3"           << std::endl; SendOverlayActivate(3); }
		return 0;
	}
	default: return DefWindowProc(hWnd, msg, w, l);
	}
}

static void CreateGameWindow() {
	WNDCLASSEX wc{};
	wc.cbSize = sizeof(wc);
	wc.lpfnWndProc = WndProc;
	wc.hInstance = GetModuleHandle(nullptr);
	wc.lpszClassName = TEXT("SteamIPCGameWindow");
	RegisterClassEx(&wc);

	g_hwnd = CreateWindowEx(0, TEXT("SteamIPCGameWindow"), TEXT("Steam IPC Server (vtable)"),
	                       WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT, 800, 600,
	                       nullptr, nullptr, wc.hInstance, nullptr);
	ShowWindow(g_hwnd, SW_SHOW);
	UpdateWindow(g_hwnd);

	// Регистрация raw input devices. Без этого Steam при попытке открыть
	// overlay'й логирует «Failed getting currently registered raw input
	// devices» и сразу force-disable'ит overlay через ~1 сек после Shift+Tab.
	//
	// Историческая проблема: раньше с этим был deadlock — Steam во время
	// show-sequence делает синхронные Win32-вызовы к нашему окну (GetWindowRect
	// и т.п.), а main thread сидит в M_present_update и не пампит сообщения.
	// После починки offset'ов и slot 5 crash'а — пробуем снова.
	RAWINPUTDEVICE rid[2] = {};
	rid[0].usUsagePage = 0x01;
	rid[0].usUsage     = 0x06;  // Keyboard
	rid[0].hwndTarget  = g_hwnd;
	rid[1].usUsagePage = 0x01;
	rid[1].usUsage     = 0x02;  // Mouse
	rid[1].hwndTarget  = g_hwnd;
	if (!RegisterRawInputDevices(rid, 2, sizeof(RAWINPUTDEVICE))) {
		std::cout << "RegisterRawInputDevices failed: " << GetLastError() << std::endl;
	}
}

int main() {
	SetConsoleOutputCP(CP_UTF8);

	SetEnvironmentVariableA("SteamAppId", "480");
	SetEnvironmentVariableA("SteamGameId", "480");
	SetEnvironmentVariableA("SteamOverlayGameId", "480");

	if (SteamAPI_RestartAppIfNecessary(480)) {
		std::cout << "Restart through Steam, please" << std::endl;
		return 1;
	}
	if (!SteamAPI_Init()) {
		std::cout << "SteamAPI_Init failed (Steam not running?)" << std::endl;
		return 1;
	}
	std::cout << "Steam initialized. PersonaName: " << SteamFriends()->GetPersonaName() << std::endl;

	ResolvedRenderer R;
	if (!ResolveRenderer(R)) return 1;

	//PatchOverlayEnabled(R.p_g_IsOverlayEnabled);

	CreateGameWindow();

	// Подождём пока gameoverlayui подключит IPC streams (= появится наш
	// InputEventStream mapping). ~500ms обычно хватает.
	Sleep(500);

	// Сообщаем gameoverlayui наш HWND через PIDStream. Steam.exe сам спаунит
	// процесс при SteamAPI_Init, но передаёт ему device_handle=0 (не знает
	// нашего окна). Без правильного HWND gameoverlayui не может делать
	// ScreenToClient для cursor → курсор отрабатывает по screen-абсолютным
	// координатам (overlay реагирует даже когда окно не в фокусе).
	WritePIDStreamSpawnRecord(480, g_hwnd);

	//SendOverlayActivate(1);

	// Готовим наш device_context. POD struct — InitFakeRenderer заполняет
	// vtable storage и привязывает к dev->vtable.
	GDIFakeRenderer dev;
	InitGDIFakeRenderer(&dev, kLayout_2026_05, R.base);
	// flag_72 = 1 заставляет dispatcher пропустить весь first-switch (LUT
	// + frame-setup путь, который зовёт vtable[1]/[9]). Каждый opcode идёт
	// напрямую во second switch — меньше потенциальных vtable-вызовов.
	dev.flag_72 = 1;
	// secondary_stream — свой CSharedMemStream создаваемый через DLL'евый
	// M_MakeCSharedMemStream. M_present_update проверяет secondary->GetLocalPending()
	// каждый кадр и, если истинно — обрабатывает stream через M_ProcessPaintStream.
	// Если возвращает 0 ДА ЕЩЁ И `byte_10124504 && !byte_10124505` (т.е. overlay-show
	// в процессе но renderer не ACK'ил) → force-disable. Чтобы это не сработало
	// при Shift+Tab, мы пишем в stream 1 байт (0x04 = EndFrame) перед каждым
	// present_update — dispatcher быстро его съест и выйдет без побочек.
	//
	// CSharedMemStream layout ~0x140 байт (см. M_MakeCSharedMemStream implementation).
	static char secondary_stream_buf[0x200] = {};
	Call_M_MakeCSharedMemStream(secondary_stream_buf,
	                            "GameOverlayRender_OurSecondaryHeartbeat",
	                            /*capacity*/ 0x400, /*ttl*/ 100,
	                            /*a5*/ 0, /*a6*/ 0);
	dev.secondary_stream = secondary_stream_buf;
	std::cout << "secondary_stream created (own CSharedMemStream): "
	          << (void*)dev.secondary_stream << std::endl;

	std::cout << "device_context @ " << &dev
	          << " vtable @ " << *reinterpret_cast<void**>(&dev) << std::endl;
	std::cout << "  secondary_stream = " << dev.secondary_stream
	          << " (alias to paint_stream)" << std::endl;

	MSG msg{};
	while (true) {
		while (PeekMessage(&msg, nullptr, 0, 0, PM_REMOVE)) {
			if (msg.message == WM_QUIT) goto done;
			TranslateMessage(&msg);
			DispatchMessage(&msg);
		}

		// Главный эксперимент: имитируем то что делает реальный Present-хук —
		// вызываем M_present_update(this) каждый кадр. Сама внутри:
		//   1. M_GetRunningTime → пишет в [this+0x38] (perfomance_counter)
		//   2. Сохраняет this в dword_1014928C (current renderer registry)
		//   3. Зовёт M_ProcessPaintStream → дёргает наши vtable-методы
		//   4. 6-сек watchdog → force-disable если secondary_stream молчит
		//   5. timeBeginPeriod + Sleep для frame-pacing

		Tex_ClearBackBuffer(0xFF202020);
		g_drew_this_frame = false;

		// Heartbeat в secondary_stream — держим GetLocalPending() > 0 чтобы
		// M_present_update не триггерил force-disable. 0x04 = EndFrame opcode,
		// dispatcher просто его скушает без побочных эффектов.
		const uint8_t heartbeat_byte = 0x04;
		Call_M_write_data(dev.secondary_stream, &heartbeat_byte, 1);

		Call_M_present_update(&dev);

		// Презентуем только если в этом кадре что-то нарисовали — иначе
		// окно сохраняет содержимое предыдущего кадра (FPS counter
		// обновляется не каждый наш тик).
		if (g_drew_this_frame)
			Tex_PresentToWindow();

		// Screenshot capture отложен сюда (после Present) — back-buffer
		// сейчас содержит готовый кадр. Slot 14 в M_present_update просто
		// взводит флаг g_screenshot_requested, реальный capture здесь.
		if (g_screenshot_requested) {
			TakeScreenshotNow();
			g_screenshot_requested = false;
		}

		Sleep(16); // ~60 fps
		SteamAPI_RunCallbacks();
	}
done:
	std::cout << "Exiting..." << std::endl;
	SteamAPI_Shutdown();
	return 0;
}
