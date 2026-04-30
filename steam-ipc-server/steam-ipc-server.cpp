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

#define WIN32_MEAN_AND_LEAN
#include <Windows.h>

#include <cstdint>
#include <cstdio>
#include <format>
#include <iostream>
#include <string>

// =====================================================================
// Адреса в GameOverlayRenderer.dll. Image base 0x10000000.
// Якоря:
//   - sub_100A02F0 = M_ProcessPaintStream (paint dispatcher)
//   - sub_100A18C0 = M_present_update (per-frame entry, что зовётся
//                    из wglSwapBuffers/Present hooks с this = renderer)
//   - sub_10093840 = BOverlayNeedsPresent
//   - byte 0x10134974 = g_IsOverlayEnabled
//   - byte 0x10134975 = глобальный switch «оверлей включён»
//   - dword 0x1013495C = g_SharedPaintStream (CSharedMemStream*)
//   - dword 0x10134958 = g_SharedInputStream
//   - dword 0x10134D98 = g_SharedScreenshotStream
//   - dword 0x1014928C = "current overlay renderer" registry (writeable)
// При апдейте Steam адреса перепроверять — добавим resolver через сигнатуру
// если будет ломаться.
// =====================================================================
struct RendererOffsets {
	uintptr_t M_ProcessPaintStream  = 0xA02F0;
	uintptr_t M_present_update      = 0xA18C0;
	uintptr_t g_IsOverlayEnabled    = 0x134974;
	uintptr_t g_SharedPaintStream   = 0x13495C;
	uintptr_t g_SharedInputStream   = 0x134958;
	uintptr_t g_SharedScreenshotStream = 0x134D98;
};
static RendererOffsets g_off;

// =====================================================================
// CSharedMemStream — непрозрачный, передаём указателем dispatcher'у.
// =====================================================================
struct CSharedMemStream;

// =====================================================================
// GDIFakeRenderer — наш fake device_context (= "render device" в
// терминах dispatcher'а GameOverlayRenderer.dll). Обычный C++-класс с
// 27 virtual методами:
//
//   - MSVC сам кладёт vtable-ptr на [this+0x00] — там dispatcher и читает.
//   - Виртуальные методы по __thiscall (ecx=this, callee cleans), что
//     совпадает с тем, как DLL дёргает slot'ы. Никакого __fastcall с
//     dummy edx, никаких naked-функций.
//   - Арность считается из сигнатуры → компилятор сам генерит `ret N*4`.
//   - Пустой `virtual void slotN() {}` ⇒ `ret 0` (= DLL'евый nullsub_1
//     `0x10038240`). `virtual void slot22(int) {}` ⇒ `ret 4` (= nullsub_2
//     `0x10034750`). Идеальное совпадение с DLL-thunk pattern'ом.
//   - 27 слотов в declaration-order — точно как у concrete renderer'ов
//     в DLL (см. memory: project_renderer_vtables.md).
//
// Поля идут после vtable-ptr на свои фиксированные offset'ы, которые
// dispatcher читает напрямую: secondary_stream@+0x6C, flag_72@+0x72,
// frametime@+0xAC. Pad'ы на нужные оффсеты.
// =====================================================================

#pragma pack(push, 4)
class GDIFakeRenderer {
public:
	// ----- Slot 0: dtor. MSVC даёт ровно 1 vtable-слот: -----
	// scalar-deleting destructor, 1 arg = delete-flag, callee cleans →
	// получится `ret 4`, что совпадает с DDraw/D3D11 dtor pattern'ом.
	virtual ~GDIFakeRenderer() = default;

	// ----- Slot 1: frame-start setup. 0 args. -----
	virtual void v1_FrameStart() {
		static int n = 0;
		if (n++ < 5) printf("  [vt1 FrameStart]\n");
	}

	// ----- Slot 2: thunk (= ret 0). -----
	virtual void v2() {}

	// ----- Slot 3: DrawTexturedRect. 13 dword args. -----
	virtual void v3_DrawTexturedRect(
		int32_t  x0, int32_t y0, int32_t x1, int32_t y1,
		float    u0, float v0, float u1, float v1, float uk4,
		uint32_t color_start, uint32_t color_end, uint32_t gradient,
		uint32_t textureID)
	{
		printf("  [vt3 DrawRect] tex=%u rect=(%d,%d)-(%d,%d) col=%08X..%08X grad=%u\n",
			textureID, x0, y0, x1, y1, color_start, color_end, gradient);
	}

	// ----- Slot 4: LoadTexture. 11 dword args. -----
	// Если выставить *outOwns=0, dispatcher сам free()'нёт pixelBuf.
	virtual void v4_LoadTexture(
		uint32_t textureID, uint32_t arg1, uint32_t arg2, uint32_t arg3,
		uint32_t arg4_width, uint32_t pixelDataSize, void* pixelBuf,
		uint32_t format, uint32_t stride, uint32_t arg9,
		uint8_t* outOwns)
	{
		printf("  [vt4 LoadTexture] tex=%u w=%u sz=%u buf=%p fmt=%u stride=%u outOwns=%p\n",
			textureID, arg4_width, pixelDataSize, pixelBuf, format, stride, outOwns);
		if (outOwns) *outOwns = 0;
	}

	// ----- Slots 5..8: SharedTex variants. 5/7 — пустышки; 6/8 — арность
	// не реверсена, делаем __debugbreak() чтобы не порушить стек ret 0'ом.
	virtual void v5() {}
	virtual void v6_SharedTexA() { printf("  [vt6 SharedTexA TRAP]\n"); __debugbreak(); }
	virtual void v7() {}
	virtual void v8_SharedTexB() { printf("  [vt8 SharedTexB TRAP]\n"); __debugbreak(); }

	// ----- Slot 9: post-frame setup. 0 args. -----
	virtual void v9_PostFrame() {
		static int n = 0;
		if (n++ < 5) printf("  [vt9 PostFrame]\n");
	}

	virtual void v10() {}
	virtual void v11() {}

	// ----- Slot 12: DeleteTexture. 1 arg. -----
	virtual void v12_DeleteTexture(uint32_t textureID) {
		printf("  [vt12 DeleteTexture] tex=%u\n", textureID);
	}

	// ----- Slot 13: ScreenshotComplete. 0 args. -----
	virtual void v13_ScreenshotComplete() {
		printf("  [vt13 ScreenshotComplete]\n");
	}

	virtual void v14() {}
	virtual void v15() {}
	virtual void v16() {}
	virtual void v17() {}
	virtual void v18() {}
	virtual void v19() {}
	virtual void v20() {}
	virtual void v21() {}
	virtual void v22(int) {}    // в DLL = nullsub_2 (`ret 4`)
	virtual void v23() {}
	virtual void v24() {}
	virtual void v25() {}

	// ----- Slot 26: GetClassName → const char*. 0 args. -----
	virtual const char* v26_GetClassName() { return "GDIFakeRenderer"; }

	// =================================================================
	// Поля. Vtable-ptr на +0x00 (компилятор), наши поля начинаются
	// с +0x04. Dispatcher читает по фиксированным offset'ам:
	//   [+0x08]  frame_lo  (case 0 BeginFrame)
	//   [+0x0C]  frame_hi
	//   [+0x6C]  secondary_stream
	//   [+0x72]  flag_72   (set=1 в frame-setup)
	//   [+0x73]  flag_73   (enableClearOnEveryFrame, case 10)
	//   [+0x90]  shared_tex_obj_90 (case 17)
	//   [+0x98]  shared_tex_obj_98 (case 17)
	//   [+0xAC]  frametime (case 33 = op 0x21)
	// =================================================================
	uint32_t pad_04 = 0;
	uint32_t frame_lo = 0;     // +0x08
	uint32_t frame_hi = 0;     // +0x0C
	uint8_t  pad_10[0x6C - 0x10]{};
	void*    secondary_stream = nullptr; // +0x6C
	uint8_t  pad_70[0x72 - 0x70]{};
	uint8_t  flag_72 = 0;      // +0x72
	uint8_t  flag_73 = 0;      // +0x73
	uint8_t  pad_74[0x90 - 0x74]{};
	void*    shared_tex_obj_90 = nullptr; // +0x90
	uint8_t  pad_94[0x98 - 0x94]{};
	void*    shared_tex_obj_98 = nullptr; // +0x98
	uint8_t  pad_9C[0xAC - 0x9C]{};
	float    frametime = 0.f;  // +0xAC
	uint8_t  pad_B0[0x200 - 0xB0]{};
};
#pragma pack(pop)

static_assert(offsetof(GDIFakeRenderer, frame_lo) == 0x08, "");
static_assert(offsetof(GDIFakeRenderer, secondary_stream) == 0x6C, "");
static_assert(offsetof(GDIFakeRenderer, flag_72) == 0x72, "");
static_assert(offsetof(GDIFakeRenderer, flag_73) == 0x73, "");
static_assert(offsetof(GDIFakeRenderer, frametime) == 0xAC, "");

// =====================================================================
// Naked __cdecl thunk для вызова M_present_update (она __thiscall(this)).
// Зачем не звать `__fastcall(this, dummy_edx)` напрямую: MSVC Debug RTCC #0
// перепроверяет ESP после возврата и кричит false-positive из-за __fastcall
// vs __thiscall mismatch'а в типе указателя (хотя бинарно это совместимо).
// Naked __cdecl-обёртка выглядит для RTCC прозрачно.
// =====================================================================
extern "C" uintptr_t g_addr_M_present_update = 0;

extern "C" void __declspec(naked) Call_M_present_update(GDIFakeRenderer* /*this*/) {
	__asm {
		mov  ecx, [esp + 4]                      // [esp+0]=ret, [esp+4]=arg0
		call dword ptr [g_addr_M_present_update] // M_present_update — ret 0 внутри
		ret                                      // __cdecl: caller cleans 1 arg (нам не надо двигать esp)
	}
}

// =====================================================================
// Resolve адресов в загруженной GameOverlayRenderer.dll.
// =====================================================================
struct ResolvedRenderer {
	HMODULE base = nullptr;
	// dispatcher — 32-bit __thiscall (ecx=this, остальное на стеке).
	// Для C-указателя имитируем через __fastcall с dummy edx — компилятор
	// положит arg0 в ecx, arg1 в edx (мы передаём 0), arg2 на стек —
	// dispatcher читает ecx как this и со стека первый push как paint_stream.
	using PFN_Dispatcher = void(__fastcall*)(
		GDIFakeRenderer* /*ecx=this*/, void* /*edx_dummy*/,
		CSharedMemStream* /*stack arg0*/);
	PFN_Dispatcher M_ProcessPaintStream = nullptr;

	// M_present_update — `void __thiscall(this)`. Зовётся из всех Present-хуков
	// (wglSwapBuffers, IDXGISwapChain::Present и т.д.) с this = renderer.
	// Сама внутри: пишет PIDStream-heartbeat, регистрирует this в
	// dword_1014928C как "current renderer", вызывает M_ProcessPaintStream,
	// дёргает vtable[7]/[18]/[21] и frame-pacing через timeBeginPeriod/Sleep.
	using PFN_PresentUpdate = void(__fastcall*)(
		GDIFakeRenderer* /*ecx=this*/, void* /*edx_dummy*/);
	PFN_PresentUpdate M_present_update = nullptr;

	CSharedMemStream** pp_g_SharedPaintStream = nullptr;
	BYTE*  p_g_IsOverlayEnabled = nullptr;
};

static bool ResolveRenderer(ResolvedRenderer& r) {
	r.base = GetModuleHandleA("GameOverlayRenderer.dll");
	if (!r.base) {
		std::cout << "GameOverlayRenderer.dll not loaded — was SteamAPI_Init successful?" << std::endl;
		return false;
	}
	BYTE* base = reinterpret_cast<BYTE*>(r.base);
	r.M_ProcessPaintStream = reinterpret_cast<ResolvedRenderer::PFN_Dispatcher>(base + g_off.M_ProcessPaintStream);
	r.M_present_update = reinterpret_cast<ResolvedRenderer::PFN_PresentUpdate>(base + g_off.M_present_update);
	g_addr_M_present_update = reinterpret_cast<uintptr_t>(base + g_off.M_present_update);
	r.pp_g_SharedPaintStream = reinterpret_cast<CSharedMemStream**>(base + g_off.g_SharedPaintStream);
	r.p_g_IsOverlayEnabled = base + g_off.g_IsOverlayEnabled;

	std::cout << "GameOverlayRenderer.dll @ " << r.base << std::endl;
	std::cout << "  M_ProcessPaintStream @ " << (void*)r.M_ProcessPaintStream << std::endl;
	std::cout << "  M_present_update     @ " << (void*)r.M_present_update << std::endl;
	std::cout << "  &g_SharedPaintStream  @ " << (void*)r.pp_g_SharedPaintStream
	          << "  *= " << *r.pp_g_SharedPaintStream << std::endl;
	std::cout << "  g_IsOverlayEnabled    @ " << (void*)r.p_g_IsOverlayEnabled
	          << "  = " << (int)*r.p_g_IsOverlayEnabled << std::endl;
	return true;
}

// =====================================================================
// Патч g_IsOverlayEnabled в 1. В обычной D3D-игре это ставится Present-хуком
// после первого успешного render-кадра. У GDI-host'а Present-хука нет,
// поэтому ставим вручную.
// =====================================================================
static void PatchOverlayEnabled(BYTE* p) {
	DWORD old = 0;
	if (VirtualProtect(p, 1, PAGE_READWRITE, &old)) {
		BYTE before = *p;
		*p = 1;
		VirtualProtect(p, 1, old, &old);
		std::cout << "Patched g_IsOverlayEnabled: " << (int)before << " -> 1" << std::endl;
	}
}

// =====================================================================
// PIDStream type=1 запись для триггера спавна gameoverlayui.
// См. PIDSTREAM_HANDSHAKE.md в repo root.
// =====================================================================
#pragma pack(push, 1)
struct PIDStreamRecord {
	uint32_t pid;
	uint64_t gameID;
	uint64_t overlayGameID;
	uint32_t type;
	uint32_t device_handle;
	uint64_t device_dims;
	uint8_t  device_byteflag;
};
#pragma pack(pop)
static_assert(sizeof(PIDStreamRecord) == 37, "");

// Минимальный SharedHeader-aware writer для PIDStream (singleton-канал).
// Полную IPCStream структуру не делаем — только то что нужно для одной
// записи в начале.
static bool WritePIDStreamSpawnRecord(uint32_t appid, HWND hwnd) {
	HANDLE hMap = OpenFileMappingA(FILE_MAP_ALL_ACCESS, FALSE,
	                               "GameOverlayRender_PIDStream_mem-IPCWrapper");
	if (!hMap) {
		std::cout << "PIDStream mapping not found (err=" << GetLastError() << ")" << std::endl;
		return false;
	}
	BYTE* base = (BYTE*)MapViewOfFile(hMap, FILE_MAP_ALL_ACCESS, 0, 0, 0);
	if (!base) { CloseHandle(hMap); return false; }

	struct Hdr { volatile uint32_t rd, wr, cap; volatile LONG avail; };
	Hdr* h = (Hdr*)base;
	BYTE* data = base + 0x10;
	uint32_t cap = h->cap;

	PIDStreamRecord rec{};
	rec.pid = GetCurrentProcessId();
	rec.gameID = appid;
	rec.overlayGameID = appid;
	rec.type = 1;
	rec.device_handle = (uint32_t)(uintptr_t)hwnd;
	RECT rc{};
	if (hwnd && GetClientRect(hwnd, &rc)) {
		uint64_t w = (uint64_t)(rc.right - rc.left);
		uint64_t hh = (uint64_t)(rc.bottom - rc.top);
		rec.device_dims = (hh << 32) | w;
	} else {
		rec.device_dims = ((uint64_t)600 << 32) | 800;
	}

	uint32_t pos = h->wr;
	uint32_t first = (pos + 37 <= cap) ? 37 : (cap - pos);
	memcpy(data + pos, &rec, first);
	if (first < 37) memcpy(data, ((BYTE*)&rec) + first, 37 - first);
	h->wr = (pos + 37) % cap;
	_InterlockedExchangeAdd(&h->avail, 37);

	HANDLE hWritten = OpenEventA(EVENT_MODIFY_STATE, FALSE,
	                             "GameOverlayRender_PIDStream_written-IPCWrapper");
	if (hWritten) { SetEvent(hWritten); CloseHandle(hWritten); }

	UnmapViewOfFile(base);
	CloseHandle(hMap);
	std::cout << "PIDStream type=1 record written (pid=" << rec.pid << " appid=" << appid << ")" << std::endl;
	return true;
}

// =====================================================================
// InputStream opcode=0 / opcode=1 — попросить gameoverlayui открыть/
// закрыть overlay (то же что Shift+Tab из обычной игры).
// =====================================================================
static bool SendOverlayActivate(uint32_t op_open_or_close) {
	std::string base = std::format("GameOverlay_InputEventStream_{}", GetCurrentProcessId());
	HANDLE hMap = OpenFileMappingA(FILE_MAP_ALL_ACCESS, FALSE, (base + "_mem-IPCWrapper").c_str());
	if (!hMap) {
		std::cout << "InputStream mapping not found (err=" << GetLastError() << ")" << std::endl;
		return false;
	}
	BYTE* mem = (BYTE*)MapViewOfFile(hMap, FILE_MAP_ALL_ACCESS, 0, 0, 0);
	if (!mem) { CloseHandle(hMap); return false; }
	struct Hdr { volatile uint32_t rd, wr, cap; volatile LONG avail; };
	Hdr* h = (Hdr*)mem;
	BYTE* data = mem + 0x10;
	uint32_t pos = h->wr;
	memcpy(data + (pos % h->cap), &op_open_or_close, 4);
	h->wr = (pos + 4) % h->cap;
	_InterlockedExchangeAdd(&h->avail, 4);

	HANDLE hWritten = OpenEventA(EVENT_MODIFY_STATE, FALSE, (base + "_written-IPCWrapper").c_str());
	if (hWritten) { SetEvent(hWritten); CloseHandle(hWritten); }
	UnmapViewOfFile(mem);
	CloseHandle(hMap);

	std::cout << "InputStream opcode=" << op_open_or_close << " sent" << std::endl;
	return true;
}

// =====================================================================
// Минимальное Win32 окно — нужно как HWND для PIDStream и для GDI рендера.
// =====================================================================
static HWND g_hwnd = nullptr;

static LRESULT CALLBACK WndProc(HWND hWnd, UINT msg, WPARAM w, LPARAM l) {
	switch (msg) {
	case WM_DESTROY: PostQuitMessage(0); return 0;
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

	PatchOverlayEnabled(R.p_g_IsOverlayEnabled);

	CreateGameWindow();

	// Триггерим спавн gameoverlayui64.exe и активацию через InputStream.
	WritePIDStreamSpawnRecord(480, g_hwnd);

	// Подождём пока gameoverlayui подключит IPC streams (= появится наш
	// InputEventStream mapping). ~500ms обычно хватает.
	Sleep(500);

	SendOverlayActivate(0); // 0 = open

	// Готовим наш device_context. Конструктор класса сам ставит
	// vtable-ptr на +0x00, остальные поля инициализированы default'ом.
	GDIFakeRenderer dev;
	// flag_72 = 1 заставляет dispatcher пропустить весь first-switch (LUT
	// + frame-setup путь, который зовёт vtable[1]/[9]). Каждый opcode идёт
	// напрямую во second switch — меньше потенциальных vtable-вызовов.
	// Сам dispatcher этот флаг устанавливает в первом frame-setup'е, так
	// что наша инициализация просто эмулирует «уже было».
	dev.flag_72 = 1;
	// secondary_stream = paint_stream alias — заставляет prolog
	// M_ProcessPaintStream'а выставить var_E=1 (skip-forward) и пропустить
	// все forward'ы в secondary. Без этого dispatcher упадёт на
	// 0x100A032E с null deref `mov eax, [ecx]; call [eax+14h]`.
	// M_present_update внутри сама зовёт M_ProcessPaintStream — поэтому
	// нам надо выставить это поле до первого вызова present.
	dev.secondary_stream = *R.pp_g_SharedPaintStream;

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
		//   1. Пишет PIDStream-heartbeat (37 байт) — регистрирует нас в Steam
		//   2. Сохраняет this в dword_1014928C (current renderer registry) —
		//      возможно это разблокирует CEF / steamwebhelper handshake
		//   3. Зовёт M_ProcessPaintStream → дёргает наши vtable-методы как и раньше
		//   4. Дёргает vtable[7]/[18]/[21] (наши Noop_ret0)
		//   5. timeBeginPeriod + Sleep для frame-pacing
		// Через naked thunk Call_M_present_update — он явно `mov ecx, this; call`,
		// что MSVC RTCC видит как обычный __cdecl-вызов и не паникует на ABI mismatch.
		Call_M_present_update(&dev);

		Sleep(16); // ~60 fps
		SteamAPI_RunCallbacks();
	}
done:
	std::cout << "Exiting..." << std::endl;
	SteamAPI_Shutdown();
	return 0;
}
