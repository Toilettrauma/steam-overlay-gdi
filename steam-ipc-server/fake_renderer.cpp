#include "fake_renderer.h"

#include "gdi_render.h"
#include "steam-ipc-server.h"  // g_hwnd

#include <cstdio>
#include <cstring>

// ---------------------------------------------------------------
// Версионный layout. Build 2026-05-09 — see project_renderer_vtables.md
// в memory для деталей реверса.
// ---------------------------------------------------------------
const VtableLayout kLayout_2026_05 = {
	.total_slots             = 28,
	.slot_dtor               = 0,
	.slot_FrameStart         = 1,
	.slot_DrawTexturedRect   = 3,
	.slot_LoadTexture        = 4,
	.slot_SharedTexA         = 6,
	.slot_SharedTexB         = 8,
	.slot_PostFrame          = 9,
	.slot_ScreenSize         = 11,
	.slot_DeleteTexture      = 12,
	.slot_ScreenshotComplete = 13,
	.slot_RetFour            = 23,
	.slot_GetOutputBounds    = 26,
	.slot_GetClassName       = 27,
};

// ---------------------------------------------------------------
// Runtime vtable storage. Шарится между всеми GDIFakeRenderer instance'ами
// (которых у нас всё равно один). Запас на 64 слота на случай если в
// будущей версии DLL добавятся ещё.
// ---------------------------------------------------------------
static void* g_vtable_storage[64] = {};

// ---------------------------------------------------------------
// Handler functions. __fastcall(this, dummy_edx, ...args) даёт ABI-совместимое
// с __thiscall поведение для x86: ecx=this, edx ignored, args на стеке,
// callee cleans. Компилятор сам генерит правильный `ret N*4` по подсчёту
// stack-аргументов.
// ---------------------------------------------------------------

// Slot 0: scalar-deleting destructor. Принимает delete-flag (char) на стеке.
// Steam в нашем сценарии не удаляет renderer, но vtable[0] всё равно должен
// быть валидным `ret 4`. Используем DLL-thunk nullsub_2.
// (Поэтому Handler'а для dtor нет — слот указывает на DLL'евый thunk.)

extern "C" void __fastcall Handler_FrameStart(GDIFakeRenderer* /*ecx*/, void* /*edx*/) {
	static int n = 0;
	if (n++ < 5) printf("  [vt1 FrameStart]\n");
}

// Slot 3: DrawTexturedRect. 13 dword args.
// Реверс case 3 в M_ProcessPaintStream:
//   - Dispatcher читает 52 байта (13 dword) из paint_stream'а
//   - Перетасовывает порядок при push'е в vtable[3]:
//     packet[0..7] (rect+UV)         → args 0..7
//     packet[12] (textureID)         → arg 8     (последний dword пакета)
//     packet[9..11] (color/gradient) → args 9..11
//     packet[8] (mystery float)      → arg 12    (середина пакета)
extern "C" void __fastcall Handler_DrawTexturedRect(
	GDIFakeRenderer* /*ecx*/, void* /*edx*/,
	int32_t  x0, int32_t y0, int32_t x1, int32_t y1,    // 0..3
	float    u0, float v0, float u1, float v1,           // 4..7
	uint32_t textureID,                                   // 8
	uint32_t color_start, uint32_t /*color_end*/,         // 9..10
	uint32_t /*gradient*/,                                // 11
	float    /*extra_float*/)                             // 12
{
	const int dw = x1 - x0;
	const int dh = y1 - y0;
	if (dw <= 0 || dh <= 0) return;
	Tex_DrawRect(textureID, x0, y0, dw, dh, u0, v0, u1, v1, color_start);
}

// Slot 4: LoadTexture. 11 dword args.
// Реверс case 1 в M_ProcessPaintStream (см. fake_renderer.h историю)
extern "C" void __fastcall Handler_LoadTexture(
	GDIFakeRenderer* /*ecx*/, void* /*edx*/,
	uint32_t textureID,
	uint32_t /*isPartialUpdate*/,
	uint32_t update_x,
	uint32_t update_y,
	uint32_t width,
	uint32_t height,
	uint32_t /*pixelDataSize*/,
	void*    pixelBuf,
	uint32_t /*format*/,
	uint32_t /*stride*/,
	uint8_t* outOwns)
{
	Tex_LoadOrUpdate(textureID, update_x, update_y, width, height, pixelBuf);
	if (outOwns) *outOwns = 0;  // dispatcher сам free()'нёт pixelBuf
}

// Slots 6/8: SharedTex variants. Арность не реверсена — __debugbreak() чтобы
// сразу узнать когда Steam вдруг их позовёт. ret N*4 наугад мог бы порушить
// стек.
extern "C" void __fastcall Handler_SharedTexA_TRAP(GDIFakeRenderer*, void*) {
	printf("  [vt6 SharedTexA TRAP]\n");
	__debugbreak();
}
extern "C" void __fastcall Handler_SharedTexB_TRAP(GDIFakeRenderer*, void*) {
	printf("  [vt8 SharedTexB TRAP]\n");
	__debugbreak();
}

// Slot 9: post-frame setup. 0 args.
extern "C" void __fastcall Handler_PostFrame(GDIFakeRenderer* /*ecx*/, void* /*edx*/) {
	static int n = 0;
	if (n++ < 5) printf("  [vt9 PostFrame]\n");
}

// Slot 11: ScreenSize. Записывает в два outparam'а размер нашего окна.
// До добавления этого Steam писал в свой лог мусор типа
// width=1923127414, height=237184785.
extern "C" void __fastcall Handler_ScreenSize(
	GDIFakeRenderer* /*ecx*/, void* /*edx*/,
	int32_t* width, int32_t* height)
{
	RECT clientRect;
	GetClientRect(g_hwnd, &clientRect);
	*width = clientRect.right - clientRect.left;
	*height = clientRect.bottom - clientRect.top;
}

// Slot 12: DeleteTexture. 1 arg.
extern "C" void __fastcall Handler_DeleteTexture(
	GDIFakeRenderer* /*ecx*/, void* /*edx*/, uint32_t textureID)
{
	Tex_Delete(textureID);
}

// Slot 13: ScreenshotComplete. 0 args.
extern "C" void __fastcall Handler_ScreenshotComplete(
	GDIFakeRenderer* /*ecx*/, void* /*edx*/)
{
	printf("  [vt13 ScreenshotComplete]\n");
}

// Slot 26: GetOutputBounds. 4 outparam pointers (x, y, w, h).
extern "C" void __fastcall Handler_GetOutputBounds(
	GDIFakeRenderer* dev, void* /*edx*/,
	int32_t* x, int32_t* y, int32_t* width, int32_t* height)
{
	*x = 0;
	*y = 0;
	Handler_ScreenSize(dev, nullptr, width, height);
}

// Slot 27: GetClassName → const char*. 0 args. Возврат в eax.
extern "C" const char* __fastcall Handler_GetClassName(
	GDIFakeRenderer* /*ecx*/, void* /*edx*/)
{
	return "GDIFakeRenderer";
}

// ---------------------------------------------------------------
// InitFakeRenderer: собираем vtable + инициализируем структуру.
// ---------------------------------------------------------------
void InitGDIFakeRenderer(GDIFakeRenderer* dev, const VtableLayout& layout, HMODULE dll) {
	BYTE* base = reinterpret_cast<BYTE*>(dll);

	// DLL-thunk'и для слотов которые мы не override'им.
	//   nullsub_1 @ 0x10038240 = `retn 0`
	//   nullsub_2 @ 0x10034750 = `retn 4`
	// Эти thunk'и реальные concrete renderer'ы (D3D11, DDraw) тоже используют
	// для не-override'нутых virtual'ов.
	void* thunk_ret0 = base + 0x38240;
	void* thunk_ret4 = base + 0x34750;

	// Заливаем все слоты thunk_ret0 — безопасный default для arity=0 слотов.
	// Слоты-с-аргументами override'им явно ниже.
	for (int i = 0; i < layout.total_slots; ++i) {
		g_vtable_storage[i] = thunk_ret0;
	}

	// Override slots:
	g_vtable_storage[layout.slot_dtor]               = thunk_ret4;  // 1 arg
	g_vtable_storage[layout.slot_FrameStart]         = (void*)&Handler_FrameStart;
	g_vtable_storage[layout.slot_DrawTexturedRect]   = (void*)&Handler_DrawTexturedRect;
	g_vtable_storage[layout.slot_LoadTexture]        = (void*)&Handler_LoadTexture;
	g_vtable_storage[layout.slot_SharedTexA]         = (void*)&Handler_SharedTexA_TRAP;
	g_vtable_storage[layout.slot_SharedTexB]         = (void*)&Handler_SharedTexB_TRAP;
	g_vtable_storage[layout.slot_PostFrame]          = (void*)&Handler_PostFrame;
	g_vtable_storage[layout.slot_ScreenSize]         = (void*)&Handler_ScreenSize;
	g_vtable_storage[layout.slot_DeleteTexture]      = (void*)&Handler_DeleteTexture;
	g_vtable_storage[layout.slot_ScreenshotComplete] = (void*)&Handler_ScreenshotComplete;
	g_vtable_storage[layout.slot_RetFour]            = thunk_ret4;  // 1 arg
	g_vtable_storage[layout.slot_GetOutputBounds]    = (void*)&Handler_GetOutputBounds;
	g_vtable_storage[layout.slot_GetClassName]       = (void*)&Handler_GetClassName;

	// Привязываем vtable к struct'е.
	dev->vtable = g_vtable_storage;

	// SharedTextureObject для слота shared_tex_obj_98.
	// unsafe — fixes nullptr crash at .text:100A084F; но потом dispatcher
	// падает в .text:100A06C0 (probably sub_100A35A0 breaks stack).
	dev->shared_tex_obj_98 = new SharedTextureObject;
}
