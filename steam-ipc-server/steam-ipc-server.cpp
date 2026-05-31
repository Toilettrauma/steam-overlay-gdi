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
#include <unordered_map>

#pragma comment(lib, "Msimg32")  // AlphaBlend

// =====================================================================
// GDI texture cache. Steam грузит текстуры (LoadTexture) и потом рисует
// их сабrect'ами в DrawTexturedRect. Мы держим каждую текстуру как DIB
// section (CreateDIBSection — даёт нам HBITMAP с прямым доступом к
// пикселям через указатель). На DrawTexturedRect SelectObject в общий
// memDC + AlphaBlend в окно.
//
// Атлас может приходить кусками (partial updates через update_x/update_y).
// Реальная dim атласа Steam'у не передаётся прямо — у нас autosize:
// расширяем DIB до (update_x+w, update_y+h) когда видим update за
// пределами текущего размера.
// =====================================================================
struct GDITexture {
	int     width = 0;
	int     height = 0;
	HBITMAP hbm = nullptr;
	void*   dib_pixels = nullptr;  // top-down DIB, BGRA8 (32-bit BI_RGB)
};

static std::unordered_map<uint32_t, GDITexture> g_textures;
static HDC                                       g_mem_dc = nullptr;

// Back-buffer для всего кадра. Все DrawRect'ы blend'ятся в эту DIB
// software-методом с color modulation, потом BitBlt в окно одной
// операцией. Это дает корректный рендер где каждый glyph (= alpha-маска)
// тонируется color_start'ом и накладывается на накопленный результат.
static HDC       g_back_dc     = nullptr;
static HBITMAP   g_back_hbm    = nullptr;
static uint32_t* g_back_pixels = nullptr;
static int       g_back_w      = 0;
static int       g_back_h      = 0;
// Главный цикл клирит back-buffer каждый кадр. Steam не всегда шлёт
// DrawRect'ы в каждом нашем тике (FPS counter обновляется ~30Hz а
// мы работаем на 60Hz). Если в кадре ничего не нарисовали, не
// презентуем — окно сохраняет предыдущий кадр без мигания.
static bool      g_drew_this_frame = false;

extern HWND g_hwnd;

// Forward decls — определены ниже, после g_hwnd.
static void Tex_LoadOrUpdate(uint32_t id, uint32_t ux, uint32_t uy,
                             uint32_t w, uint32_t h, const void* src);
static void Tex_Delete(uint32_t id);
static void Tex_Dump(uint32_t id, const GDITexture& tex);
static void Tex_EnsureBackBuffer();
static void Tex_ClearBackBuffer(uint32_t argb);
static void Tex_PresentToWindow();
static void Tex_DrawRect(uint32_t textureID,
                         int dx, int dy, int dw, int dh,
                         float u0, float v0, float u1, float v1,
                         uint32_t color);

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
// Offsets для GameOverlayRenderer.dll сборки от 2026-05-09.
// Если Steam обновится — пересчитать через IDA. Якоря для поиска:
//   - M_present_update — единственный data_ref на "Forcing internal overlay disable"
//   - M_ProcessPaintStream — call'ится из M_present_update со вторым аргументом
//     dword_1013495C (g_SharedPaintStream)
//   - vtable размер concrete renderer'а = 28 слотов (был 27 до 2026-05).
//     Новый слот вставлен между нашими v21 и v22(int) — см. ниже.
struct RendererOffsets {
	uintptr_t M_ProcessPaintStream  = 0xA0330;
	uintptr_t M_present_update      = 0xA1900;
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

struct SharedTextureObject {
	SharedTextureObject* texture0 = this; // 0x0
	SharedTextureObject* texture4 = this; // 0x4
	SharedTextureObject* texture8 = this; // 0x8
	int16_t unknownC = 257; // 0xC
	int8_t pad[0x28 - 0x10]{};
};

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
	// Реверс case 3 в M_ProcessPaintStream (0x100a05c2):
	//   - Dispatcher читает 52 байта (13 dword) из paint_stream'а
	//   - Перетасовывает порядок при push'е в vtable[3]:
	//     packet[0..7] (rect+UV)         → args 0..7
	//     packet[12] (textureID)         → arg 8     ← последний dword пакета
	//     packet[9..11] (color/gradient) → args 9..11
	//     packet[8] (mystery float)      → arg 12    ← середина пакета
	virtual void v3_DrawTexturedRect(
		int32_t  x0, int32_t y0, int32_t x1, int32_t y1,    // 0..3
		float    u0, float v0, float u1, float v1,           // 4..7
		uint32_t textureID,                                   // 8
		uint32_t color_start, uint32_t color_end,             // 9..10
		uint32_t gradient,                                    // 11
		float    extra_float)                                 // 12 (назначение неясно)
	{
		const int dw = x1 - x0;
		const int dh = y1 - y0;
		if (dw <= 0 || dh <= 0) return;

		// Software pixel blend: текстура (часто white-on-alpha glyph)
		// модулируется color_start'ом и накладывается на back-buffer.
		// Каждый кадр back-buffer чистится в main loop'е.
		Tex_DrawRect(textureID, x0, y0, dw, dh, u0, v0, u1, v1, color_start);
	}

	// ----- Slot 4: LoadTexture. 11 dword args. -----
	// Реверс case 1 в M_ProcessPaintStream (0x100a0fa0):
	//   - Dispatcher читает 32 байта (8 dword) — header пакета
	//   - Затем malloc(pixelDataSize) + paint_stream->Read(buf, pixelDataSize)
	//   - Вызывает vt[4] с реорганизацией:
	//     packet[0]=textureID         → arg 0
	//     bool(packet[2] != 0)         → arg 1 (full vs partial update)
	//     packet[6], packet[7]         → args 2, 3 (update_x, update_y для partial)
	//     packet[4]=width, packet[5]=height → args 4, 5
	//     packet[3]=pixelDataSize       → arg 6
	//     malloc'd pixelBuf             → arg 7
	//     0x2 (константа в asm)         → arg 8 (format = R8G8B8A8 видимо)
	//     width*4 (вычислено)           → arg 9 (stride)
	//     &outOwns на стеке             → arg 10
	// Если выставить *outOwns=0, dispatcher сам free()'нёт pixelBuf.
	virtual void v4_LoadTexture(
		uint32_t textureID,           // 0
		uint32_t isPartialUpdate,     // 1 (bool)
		uint32_t update_x,            // 2
		uint32_t update_y,            // 3
		uint32_t width,               // 4
		uint32_t height,              // 5
		uint32_t pixelDataSize,       // 6 (= width*height*4)
		void*    pixelBuf,            // 7
		uint32_t format,              // 8 (всегда 2 в текущей версии)
		uint32_t stride,              // 9 (= width*4)
		uint8_t* outOwns)             // 10
	{
		Tex_LoadOrUpdate(textureID, update_x, update_y, width, height, pixelBuf);
		// outOwns=0 → dispatcher сам free()'нёт pixelBuf после возврата.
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

	// ----- (My reverse) Slot 11: Screen size -----
	virtual void v11_ScreenSize(int32_t* width, int32_t* height) {
		RECT clientRect;
		GetClientRect(g_hwnd, &clientRect);
		*width = clientRect.right - clientRect.left;
		*height = clientRect.bottom - clientRect.top;
	}

	// ----- Slot 12: DeleteTexture. 1 arg. -----
	virtual void v12_DeleteTexture(uint32_t textureID) {
		Tex_Delete(textureID);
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
	// Slot 22 — НОВЫЙ в build от 2026-05-09. В DLL = sub_100862E0 (impl с
	// stack-frame'ом + dword_1012443C global). До этого update'а слот 22 был
	// `ret 4` thunk — теперь thunk переехал на slot 23. Все наши overridden
	// слоты до 22 (0..13) на своих местах.
	virtual void v22() {}
	virtual void v23(int) {}    // в DLL = nullsub_2 (`ret 4`), бывш. slot 22
	virtual void v24() {}
	virtual void v25() {}

	// ------ Slot 26: GetOutputBounds (was slot 25 before 2026-05) -----
	virtual void v26_GetOutputBounds(int32_t* x, int32_t* y, int32_t* width, int32_t* height) {
		*x = 0;
		*y = 0;
		v11_ScreenSize(width, height);
	}

	// ----- Slot 27: GetClassName → const char*. 0 args. Was slot 26. -----
	virtual const char* v27_GetClassName() { return "GDIFakeRenderer"; }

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
	uint8_t  pad_10[0x38 - 0x10]{};
	DWORD    perfomance_counter = 0; // +0x38
	uint8_t  pad_3C[0x6C - 0x3C]{};
	void*    secondary_stream = nullptr; // +0x6C
	uint8_t  pad_70[0x72 - 0x70]{};
	uint8_t  flag_72 = 0;      // +0x72
	uint8_t  flag_73 = 0;      // +0x73
	uint8_t  pad_74[0x90 - 0x74]{};
	void* shared_tex_obj_90 = (void*)0x10000; // +0x90
	uint8_t  pad_94[0x98 - 0x94]{};
	// unsafe. Fixes nullptr crash at .text:100A084F
	// Buf now crashes at .text:100A06C0, (probably sub_100A35A0 breaks stack?)
	void*    shared_tex_obj_98 = new SharedTextureObject; // +0x98
	uint8_t  pad_9C[0xAC - 0x9C]{};
	float    frametime = 0.f;  // +0xAC
	uint8_t  pad_B0[0x200 - 0xB0]{};
};
#pragma pack(pop)

static_assert(offsetof(GDIFakeRenderer, frame_lo) == 0x08, "");
static_assert(offsetof(GDIFakeRenderer, perfomance_counter) == 0x38, "");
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
// InputStream: opcode 0 = enable overlay, opcode 1 = disable.
// Подтверждено логами gameoverlayui:
//   opcode 0 → "Overlay enable requested by game"
//   opcode 1 → "Overlay disable requested by game"
// (M_check_overlay_toggle в DLL'и пишет 0/1 в зависимости от текущего
// состояния — toggle, не явный set.)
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
	case WM_ERASEBKGND: return 1; // мы сами рисуем фон, не давать GDI клирить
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
		// opcode=0 = enable, opcode=1 = disable. Подтверждено эмпирически
		// (gameoverlayui логирует "Overlay enable/disable requested by game").
		if (w == VK_F1) { std::cout << "[F1] InputStream opcode=0 (enable)"  << std::endl; SendOverlayActivate(0); }
		if (w == VK_F2) { std::cout << "[F2] InputStream opcode=1 (disable)" << std::endl; SendOverlayActivate(1); }
		if (w == VK_F3) { std::cout << "[F3] InputStream opcode=2"           << std::endl; SendOverlayActivate(2); }
		if (w == VK_F4) { std::cout << "[F4] InputStream opcode=3"           << std::endl; SendOverlayActivate(3); }
		// Shift+Tab: дублируем то что Steam'овский хук должен делать сам.
		//if (w == VK_TAB && (GetAsyncKeyState(VK_SHIFT) & 0x8000)) {
		//	std::cout << "[Shift+Tab] InputStream opcode=1 (open overlay)" << std::endl;
		//	SendOverlayActivate(1);
		//}
		return 0;
	}
	default: return DefWindowProc(hWnd, msg, w, l);
	}
}

// =====================================================================
// GDI texture cache — реализации (forward-declared выше). g_hwnd теперь
// в области видимости.
// =====================================================================
static void Tex_EnsureMemDC() {
	if (g_mem_dc) return;
	HDC w = GetDC(g_hwnd);
	g_mem_dc = CreateCompatibleDC(w);
	ReleaseDC(g_hwnd, w);
}

static void Tex_LoadOrUpdate(uint32_t id, uint32_t ux, uint32_t uy,
                             uint32_t w, uint32_t h, const void* src)
{
	Tex_EnsureMemDC();
	auto& tex = g_textures[id];

	const int needed_w = (int)(ux + w);
	const int needed_h = (int)(uy + h);

	if (!tex.hbm || tex.width < needed_w || tex.height < needed_h) {
		// Allocate / расширить — Steam не передаёт total atlas size явно,
		// мы автоматически растим DIB до нужного.
		const int new_w = (tex.width  > needed_w) ? tex.width  : needed_w;
		const int new_h = (tex.height > needed_h) ? tex.height : needed_h;

		BITMAPINFO bmi{};
		bmi.bmiHeader.biSize        = sizeof(bmi.bmiHeader);
		bmi.bmiHeader.biWidth       = new_w;
		bmi.bmiHeader.biHeight      = -new_h;       // отрицательная = top-down DIB
		bmi.bmiHeader.biPlanes      = 1;
		bmi.bmiHeader.biBitCount    = 32;
		bmi.bmiHeader.biCompression = BI_RGB;

		void*   new_pixels = nullptr;
		HBITMAP new_hbm = CreateDIBSection(g_mem_dc, &bmi, DIB_RGB_COLORS,
		                                   &new_pixels, nullptr, 0);
		if (!new_hbm) return;

		// Копируем старые пиксели в новый (top-left aligned), если был.
		if (tex.hbm && tex.dib_pixels) {
			for (int row = 0; row < tex.height; ++row) {
				memcpy((uint8_t*)new_pixels + (size_t)row * new_w * 4,
				       (uint8_t*)tex.dib_pixels + (size_t)row * tex.width * 4,
				       (size_t)tex.width * 4);
			}
			DeleteObject(tex.hbm);
		}
		tex.hbm        = new_hbm;
		tex.dib_pixels = new_pixels;
		tex.width      = new_w;
		tex.height     = new_h;
	}

	// Скопировать sub-rect (w×h) из src в DIB по offset (ux, uy).
	for (uint32_t row = 0; row < h; ++row) {
		memcpy((uint8_t*)tex.dib_pixels + ((size_t)(uy + row) * tex.width + ux) * 4,
		       (const uint8_t*)src + (size_t)row * w * 4,
		       (size_t)w * 4);
	}

	Tex_Dump(id, tex);
}

// Dump текстуры в BMP — для дебага. Сохраняем текущее состояние DIB
// прямо в файл с заголовками BMP. Топ-down с отрицательным biHeight,
// современные viewer'ы (Paint, IrfanView) такое нормально показывают.
// Лимит на ~30 dump'ов чтобы не засрать диск.
static void Tex_Dump(uint32_t id, const GDITexture& tex) {
	static int g_dump_seq = 0;
	if (g_dump_seq >= 30) return;
	if (!tex.dib_pixels || tex.width == 0 || tex.height == 0) return;

	char filename[64];
	snprintf(filename, sizeof(filename), "tex_%u_%03d.bmp", id, g_dump_seq++);

	BITMAPFILEHEADER bfh{};
	bfh.bfType    = 0x4D42; // 'BM'
	bfh.bfOffBits = sizeof(BITMAPFILEHEADER) + sizeof(BITMAPINFOHEADER);
	bfh.bfSize    = bfh.bfOffBits + (DWORD)tex.width * tex.height * 4;

	BITMAPINFOHEADER bih{};
	bih.biSize        = sizeof(bih);
	bih.biWidth       = tex.width;
	bih.biHeight      = -tex.height; // top-down
	bih.biPlanes      = 1;
	bih.biBitCount    = 32;
	bih.biCompression = BI_RGB;
	bih.biSizeImage   = (DWORD)tex.width * tex.height * 4;

	FILE* f = fopen(filename, "wb");
	if (!f) return;
	fwrite(&bfh, sizeof(bfh), 1, f);
	fwrite(&bih, sizeof(bih), 1, f);
	fwrite(tex.dib_pixels, bih.biSizeImage, 1, f);
	fclose(f);

	printf("  [dump] %s (%dx%d, %u bytes)\n", filename, tex.width, tex.height,
		(unsigned)bih.biSizeImage);
}

static void Tex_Delete(uint32_t id) {
	auto it = g_textures.find(id);
	if (it == g_textures.end()) return;
	if (it->second.hbm) DeleteObject(it->second.hbm);
	g_textures.erase(it);
}

// =====================================================================
// Back-buffer + software pixel blend.
// Каждый кадр: clear → серия Tex_DrawRect (накапливают результат) →
// BitBlt в окно. Это даёт корректный «layered alpha» рендер с
// модуляцией glyph'а по color_start.
// =====================================================================
static void Tex_EnsureBackBuffer() {
	if (g_back_dc) return;
	if (!g_hwnd)   return;

	RECT rc;
	GetClientRect(g_hwnd, &rc);
	g_back_w = rc.right  > 0 ? rc.right  : 800;
	g_back_h = rc.bottom > 0 ? rc.bottom : 600;

	HDC win = GetDC(g_hwnd);
	g_back_dc = CreateCompatibleDC(win);

	BITMAPINFO bmi{};
	bmi.bmiHeader.biSize        = sizeof(bmi.bmiHeader);
	bmi.bmiHeader.biWidth       = g_back_w;
	bmi.bmiHeader.biHeight      = -g_back_h;       // top-down
	bmi.bmiHeader.biPlanes      = 1;
	bmi.bmiHeader.biBitCount    = 32;
	bmi.bmiHeader.biCompression = BI_RGB;

	void* px = nullptr;
	g_back_hbm    = CreateDIBSection(g_back_dc, &bmi, DIB_RGB_COLORS, &px, nullptr, 0);
	g_back_pixels = (uint32_t*)px;
	if (g_back_hbm) SelectObject(g_back_dc, g_back_hbm);

	ReleaseDC(g_hwnd, win);
}

static void Tex_ClearBackBuffer(uint32_t argb) {
	Tex_EnsureBackBuffer();
	if (!g_back_pixels) return;
	const int n = g_back_w * g_back_h;
	for (int i = 0; i < n; ++i) g_back_pixels[i] = argb;
}

static void Tex_PresentToWindow() {
	if (!g_back_dc) return;
	HDC win = GetDC(g_hwnd);
	BitBlt(win, 0, 0, g_back_w, g_back_h, g_back_dc, 0, 0, SRCCOPY);
	ReleaseDC(g_hwnd, win);
}

static void Tex_DrawRect(uint32_t textureID,
                         int dx, int dy, int dw, int dh,
                         float u0, float v0, float u1, float v1,
                         uint32_t color)
{
	Tex_EnsureBackBuffer();
	if (!g_back_pixels || dw <= 0 || dh <= 0) return;

	const int c_a = (color >> 24) & 0xFF;
	const int c_r = (color >> 16) & 0xFF;
	const int c_g = (color >>  8) & 0xFF;
	const int c_b = (color >>  0) & 0xFF;
	if (c_a == 0) return; // полностью прозрачный fill

	auto it = g_textures.find(textureID);
	const GDITexture* tex = (it == g_textures.end()) ? nullptr : &it->second;
	const uint32_t* tpx = (tex && tex->dib_pixels) ? (const uint32_t*)tex->dib_pixels : nullptr;
	const int       tw  = tex ? tex->width  : 0;
	const int       th  = tex ? tex->height : 0;

	// Clip to back buffer
	const int x0 = (dx > 0) ? dx : 0;
	const int y0 = (dy > 0) ? dy : 0;
	const int x1 = ((dx + dw) < g_back_w) ? (dx + dw) : g_back_w;
	const int y1 = ((dy + dh) < g_back_h) ? (dy + dh) : g_back_h;
	if (x0 >= x1 || y0 >= y1) return;

	g_drew_this_frame = true;

	const float u_per_dx = (u1 - u0) / (float)dw;
	const float v_per_dy = (v1 - v0) / (float)dh;

	for (int py = y0; py < y1; ++py) {
		const float v  = v0 + (py - dy + 0.5f) * v_per_dy;
		int   sy = (int)(v * th);
		if (tw && th) {
			if (sy < 0)        sy = 0;
			else if (sy >= th) sy = th - 1;
		}

		uint32_t* dst_row = g_back_pixels + (size_t)py * g_back_w;

		for (int px = x0; px < x1; ++px) {
			// Sample texture (white if no texture).
			int t_b = 255, t_g = 255, t_r = 255, t_a = 255;
			if (tpx && tw && th) {
				const float u = u0 + (px - dx + 0.5f) * u_per_dx;
				int sx = (int)(u * tw);
				if (sx < 0)       sx = 0;
				else if (sx >= tw) sx = tw - 1;
				const uint32_t tp = tpx[(size_t)sy * tw + sx];
				t_b = (tp >>  0) & 0xFF;
				t_g = (tp >>  8) & 0xFF;
				t_r = (tp >> 16) & 0xFF;
				t_a = (tp >> 24) & 0xFF;
			}

			// Modulate by color_start (per-channel multiply).
			const int m_a = (t_a * c_a + 127) / 255;
			if (m_a == 0) continue;
			const int m_r = (t_r * c_r + 127) / 255;
			const int m_g = (t_g * c_g + 127) / 255;
			const int m_b = (t_b * c_b + 127) / 255;

			// Straight-alpha blend onto dst.
			const uint32_t dp = dst_row[px];
			const int d_b = (dp >>  0) & 0xFF;
			const int d_g = (dp >>  8) & 0xFF;
			const int d_r = (dp >> 16) & 0xFF;

			const int inv_a = 255 - m_a;
			const int o_b = (m_b * m_a + d_b * inv_a + 127) / 255;
			const int o_g = (m_g * m_a + d_g * inv_a + 127) / 255;
			const int o_r = (m_r * m_a + d_r * inv_a + 127) / 255;

			dst_row[px] = 0xFF000000u | ((uint32_t)o_r << 16) | ((uint32_t)o_g << 8) | (uint32_t)o_b;
		}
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

	// Регистрация raw input devices (нужна для прохождения проверки в
	// M_present_update перед показом overlay) — ВРЕМЕННО ОТКЛЮЧЕНА:
	// с ней Steam идёт глубже в show-sequence, делает синхронные Win32
	// вызовы к нашему окну, а main-thread сидит в M_present_update и не
	// пампит сообщения → deadlock после vt13. Восстановим когда переедем
	// на multi-thread рендер либо сделаем своё secondary_stream решение.
	#if 0
	RAWINPUTDEVICE rid[2] = {};
	rid[0].usUsagePage = 0x01;  // Generic Desktop Controls
	rid[0].usUsage     = 0x06;  // Keyboard
	rid[0].hwndTarget  = g_hwnd;
	rid[1].usUsagePage = 0x01;
	rid[1].usUsage     = 0x02;  // Mouse
	rid[1].hwndTarget  = g_hwnd;
	RegisterRawInputDevices(rid, 2, sizeof(RAWINPUTDEVICE));
	#endif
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

	// Триггерим спавн gameoverlayui64.exe и активацию через InputStream.
	//WritePIDStreamSpawnRecord(480, g_hwnd);

	// Подождём пока gameoverlayui подключит IPC streams (= появится наш
	// InputEventStream mapping). ~500ms обычно хватает.
	Sleep(500);

	//SendOverlayActivate(1); // 0 = enable (gameoverlayui: "Overlay enable requested by game")

	// Готовим наш device_context. Конструктор класса сам ставит
	// vtable-ptr на +0x00, остальные поля инициализированы default'ом.
	GDIFakeRenderer dev;
	// flag_72 = 1 заставляет dispatcher пропустить весь first-switch (LUT
	// + frame-setup путь, который зовёт vtable[1]/[9]). Каждый opcode идёт
	// напрямую во second switch — меньше потенциальных vtable-вызовов.
	// Сам dispatcher этот флаг устанавливает в первом frame-setup'е, так
	// что наша инициализация просто эмулирует «уже было».
	dev.flag_72 = 1;
	// secondary_stream = paint_stream alias. М_present_update делает 6-сек
	// timeout проверку на secondary->GetLocalPending() — если истечёт без
	// pending байт, force-disable overlay. Решение в общем виде — создать
	// свой CSharedMemStream через M_MakeCSharedMemStream и держать в нём
	// байт 0x04 (EndFrame) перед каждым call. Пока — alias, force-disable
	// принимаем как known issue.
	dev.secondary_stream = *R.pp_g_SharedPaintStream;
	// TRY: g_SharedScreenshotStream работает в начале (нет force-disable),
	// но dispatcher пишет paint-команды в screenshot канал, gameoverlayui
	// ругается «Error reading screenshot stream» и наш процесс зависает в
	// блокирующем write в полный кольцевой буфер. Нельзя.

	// !! needs to be setted !!
	//dev.shared_tex_obj_98 = (void*)0x10000;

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

		// Чистим back-buffer тёмно-серым (видно где overlay рисует).
		Tex_ClearBackBuffer(0xFF202020);
		g_drew_this_frame = false;

		// Performance counter ([this+0x38]) Steam пишет сам в начале
		// M_present_update — нам это делать не надо. Старый offset 0x9C610
		// в новой DLL (2026-05) попадает в середину функции, что сразу убивало
		// main()'овский stack frame.

		//reinterpret_cast<char*>(GetModuleHandleA("GameOverlayRenderer.dll"))[0x124504] = 0;

		Call_M_present_update(&dev);

		// Презентуем только если в этом кадре что-то нарисовали — иначе
		// окно сохраняет содержимое предыдущего кадра (FPS counter
		// обновляется не каждый наш тик).
		if (g_drew_this_frame)
			Tex_PresentToWindow();

		Sleep(16); // ~60 fps
		SteamAPI_RunCallbacks();
	}
done:
	std::cout << "Exiting..." << std::endl;
	SteamAPI_Shutdown();
	return 0;
}
