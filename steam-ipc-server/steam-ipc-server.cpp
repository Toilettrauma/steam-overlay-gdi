// steam-ipc-server — демо-приложение для библиотеки steam_overlay.
//
// Создаёт минимальное Win32-окно, аллоцирует свой back-buffer DIB,
// каждый кадр зовёт SteamOverlay_RenderFrame чтобы наложить overlay,
// затем BitBlt'ит результат в окно. Сам по себе ничего не рисует
// (back-buffer cleared to gray) — поэтому overlay UI и есть всё что
// видно.
//
// Для интеграции с реальной игрой нужно только:
//   1. SteamOverlay_Init(appid, your_hwnd)
//   2. После каждого кадра отрендеренной сцены: SteamOverlay_RenderFrame(...)
//   3. SteamOverlay_Shutdown() в конце.

#include "steam_overlay.h"
#include "steam-ipc-server.h"  // extern HWND g_hwnd

#define WIN32_MEAN_AND_LEAN
#include <Windows.h>

#include <cstdint>
#include <cstring>
#include <iostream>

// Простейший back-buffer: DIB section с прямым доступом к BGRA пикселям.
struct DibBackBuffer {
	HBITMAP   hbm     = nullptr;
	uint32_t* pixels  = nullptr;
	int       width   = 0;
	int       height  = 0;
};

static DibBackBuffer g_bb;

static void BB_Destroy(DibBackBuffer& bb) {
	if (bb.hbm) DeleteObject(bb.hbm);
	bb = {};
}

static void BB_Allocate(DibBackBuffer& bb, int w, int h) {
	BITMAPINFO bmi{};
	bmi.bmiHeader.biSize        = sizeof(bmi.bmiHeader);
	bmi.bmiHeader.biWidth       = w;
	bmi.bmiHeader.biHeight      = -h;  // top-down
	bmi.bmiHeader.biPlanes      = 1;
	bmi.bmiHeader.biBitCount    = 32;
	bmi.bmiHeader.biCompression = BI_RGB;
	void* px = nullptr;
	bb.hbm    = CreateDIBSection(nullptr, &bmi, DIB_RGB_COLORS, &px, nullptr, 0);
	bb.pixels = (uint32_t*)px;
	bb.width  = bb.hbm ? w : 0;
	bb.height = bb.hbm ? h : 0;
}

static void BB_EnsureSize(HWND hwnd, DibBackBuffer& bb) {
	RECT rc;
	GetClientRect(hwnd, &rc);
	const int w = rc.right  > 0 ? rc.right  : 1;
	const int h = rc.bottom > 0 ? rc.bottom : 1;
	if (bb.width == w && bb.height == h && bb.hbm) return;
	BB_Destroy(bb);
	BB_Allocate(bb, w, h);
}

static void BB_ClearToColor(DibBackBuffer& bb, uint32_t argb) {
	if (!bb.pixels) return;
	const int n = bb.width * bb.height;
	for (int i = 0; i < n; ++i) bb.pixels[i] = argb;
}

static void BB_BlitToWindow(HWND hwnd, const DibBackBuffer& bb) {
	if (!bb.hbm) return;
	HDC win = GetDC(hwnd);
	HDC mem = CreateCompatibleDC(win);
	HGDIOBJ prev = SelectObject(mem, bb.hbm);
	BitBlt(win, 0, 0, bb.width, bb.height, mem, 0, 0, SRCCOPY);
	SelectObject(mem, prev);
	DeleteDC(mem);
	ReleaseDC(hwnd, win);
}

HWND g_demo_hwnd = nullptr;

static LRESULT CALLBACK WndProc(HWND hWnd, UINT msg, WPARAM w, LPARAM l) {
	switch (msg) {
	case WM_DESTROY: PostQuitMessage(0); return 0;
	case WM_ERASEBKGND: return 1;
	case WM_SIZE:
		BB_EnsureSize(hWnd, g_bb);
		return 0;
	case WM_PAINT: {
		PAINTSTRUCT ps;
		HDC hdc = BeginPaint(hWnd, &ps);
		if (g_bb.hbm) {
			HDC mem = CreateCompatibleDC(hdc);
			HGDIOBJ prev = SelectObject(mem, g_bb.hbm);
			BitBlt(hdc, 0, 0, g_bb.width, g_bb.height, mem, 0, 0, SRCCOPY);
			SelectObject(mem, prev);
			DeleteDC(mem);
		}
		EndPaint(hWnd, &ps);
		return 0;
	}
	default: return DefWindowProc(hWnd, msg, w, l);
	}
}

static HWND CreateDemoWindow() {
	WNDCLASSEX wc{};
	wc.cbSize = sizeof(wc);
	wc.lpfnWndProc = WndProc;
	wc.hInstance = GetModuleHandle(nullptr);
	wc.lpszClassName = TEXT("SteamOverlayDemo");
	RegisterClassEx(&wc);

	HWND hwnd = CreateWindowEx(0, TEXT("SteamOverlayDemo"),
	                            TEXT("Steam Overlay Demo"),
	                            WS_OVERLAPPEDWINDOW,
	                            CW_USEDEFAULT, CW_USEDEFAULT, 800, 600,
	                            nullptr, nullptr, wc.hInstance, nullptr);
	ShowWindow(hwnd, SW_SHOW);
	UpdateWindow(hwnd);
	return hwnd;
}

int main() {
	SetConsoleOutputCP(CP_UTF8);

	HWND hwnd = CreateDemoWindow();
	BB_EnsureSize(hwnd, g_bb);

	if (!SteamOverlay_Init(/*appid*/ 480, hwnd)) {
		std::cout << "SteamOverlay_Init failed" << std::endl;
		return 1;
	}

	MSG msg{};
	while (true) {
		while (PeekMessage(&msg, nullptr, 0, 0, PM_REMOVE)) {
			if (msg.message == WM_QUIT) goto done;
			TranslateMessage(&msg);
			DispatchMessage(&msg);
		}

		BB_EnsureSize(hwnd, g_bb);

		// "Сцена игры" у нас отсутствует — просто заливаем фоном тёмно-серым,
		// чтобы было где Steam'у overlay блендить.
		BB_ClearToColor(g_bb, 0xFF202020);

		SteamOverlay_RenderFrame(g_bb.pixels, g_bb.width, g_bb.height);

		BB_BlitToWindow(hwnd, g_bb);

		Sleep(16);
	}
done:
	SteamOverlay_Shutdown();
	BB_Destroy(g_bb);
	return 0;
}
