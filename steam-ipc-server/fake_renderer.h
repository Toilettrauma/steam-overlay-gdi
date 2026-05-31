// GDIFakeRenderer — fake device_context (= "render device" в терминах
// dispatcher'а GameOverlayRenderer.dll). Обычный C++-класс с 28 virtual
// методами:
//
//   - MSVC сам кладёт vtable-ptr на [this+0x00] — там dispatcher и читает.
//   - Виртуальные методы по __thiscall (ecx=this, callee cleans), что
//     совпадает с тем, как DLL дёргает slot'ы. Никакого __fastcall с
//     dummy edx, никаких naked-функций.
//   - Арность считается из сигнатуры → компилятор сам генерит `ret N*4`.
//   - Пустой `virtual void slotN() {}` ⇒ `ret 0` (= DLL'евый nullsub_1
//     `0x10038240`). `virtual void slot23(int) {}` ⇒ `ret 4` (= nullsub_2
//     `0x10034750`).
//   - 28 слотов в declaration-order — точно как у concrete renderer'ов
//     в DLL после update 2026-05.
//
// Поля идут после vtable-ptr на свои фиксированные offset'ы, которые
// dispatcher читает напрямую: secondary_stream@+0x6C, flag_72@+0x72,
// frametime@+0xAC. Pad'ы выравнивают нужные оффсеты.

#pragma once

#include <cstdint>
#include <cstdio>
#include <cstddef>
#include <Windows.h>

#include "gdi_render.h"
#include "steam-ipc-server.h"  // g_hwnd для v11_ScreenSize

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
	// ----- Slot 0: dtor. MSVC даёт ровно 1 vtable-слот:
	// scalar-deleting destructor, 1 arg = delete-flag, callee cleans →
	// получится `ret 4`, что совпадает с DDraw/D3D11 dtor pattern'ом.
	virtual ~GDIFakeRenderer() = default;

	// ----- Slot 1: frame-start setup. 0 args.
	virtual void v1_FrameStart() {
		static int n = 0;
		if (n++ < 5) printf("  [vt1 FrameStart]\n");
	}

	// ----- Slot 2: thunk (= ret 0).
	virtual void v2() {}

	// ----- Slot 3: DrawTexturedRect. 13 dword args.
	// Реверс case 3 в M_ProcessPaintStream:
	//   - Dispatcher читает 52 байта (13 dword) из paint_stream'а
	//   - Перетасовывает порядок при push'е в vtable[3]:
	//     packet[0..7] (rect+UV)         → args 0..7
	//     packet[12] (textureID)         → arg 8     (последний dword пакета)
	//     packet[9..11] (color/gradient) → args 9..11
	//     packet[8] (mystery float)      → arg 12    (середина пакета)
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

		Tex_DrawRect(textureID, x0, y0, dw, dh, u0, v0, u1, v1, color_start);
	}

	// ----- Slot 4: LoadTexture. 11 dword args.
	// Реверс case 1 в M_ProcessPaintStream:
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
		// outOwns=0 → dispatcher сам free()'нёт pixelBuf после возврата.
		if (outOwns) *outOwns = 0;
	}

	// ----- Slots 5..8: SharedTex variants. 5/7 — пустышки; 6/8 — арность
	// не реверсена, делаем __debugbreak() чтобы не порушить стек ret 0'ом.
	virtual void v5() {}
	virtual void v6_SharedTexA() { printf("  [vt6 SharedTexA TRAP]\n"); __debugbreak(); }
	virtual void v7() {}
	virtual void v8_SharedTexB() { printf("  [vt8 SharedTexB TRAP]\n"); __debugbreak(); }

	// ----- Slot 9: post-frame setup. 0 args.
	virtual void v9_PostFrame() {
		static int n = 0;
		if (n++ < 5) printf("  [vt9 PostFrame]\n");
	}

	virtual void v10() {}

	// ----- Slot 11: ScreenSize. Записывает 2 outparam'а — реальные размеры
	// нашего окна. До добавления Steam писал в свой лог мусор типа
	// width=1923127414, height=237184785 — было нечем рисовать.
	virtual void v11_ScreenSize(int32_t* width, int32_t* height) {
		RECT clientRect;
		GetClientRect(g_hwnd, &clientRect);
		*width = clientRect.right - clientRect.left;
		*height = clientRect.bottom - clientRect.top;
	}

	// ----- Slot 12: DeleteTexture. 1 arg.
	virtual void v12_DeleteTexture(uint32_t textureID) {
		Tex_Delete(textureID);
	}

	// ----- Slot 13: ScreenshotComplete. 0 args.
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
	// `ret 4` thunk — теперь thunk переехал на slot 23.
	virtual void v22() {}
	virtual void v23(int) {}    // в DLL = nullsub_2 (`ret 4`), бывш. slot 22
	virtual void v24() {}
	virtual void v25() {}

	// ----- Slot 26: GetOutputBounds. Was slot 25 before 2026-05.
	virtual void v26_GetOutputBounds(int32_t* x, int32_t* y, int32_t* width, int32_t* height) {
		*x = 0;
		*y = 0;
		v11_ScreenSize(width, height);
	}

	// ----- Slot 27: GetClassName → const char*. 0 args. Was slot 26.
	virtual const char* v27_GetClassName() { return "GDIFakeRenderer"; }

	// =================================================================
	// Поля. Vtable-ptr на +0x00 (компилятор), наши поля начинаются
	// с +0x04. Dispatcher читает по фиксированным offset'ам:
	//   [+0x08]  frame_lo  (case 0 BeginFrame)
	//   [+0x0C]  frame_hi
	//   [+0x38]  perfomance_counter (Steam сам пишет в начале M_present_update)
	//   [+0x6C]  secondary_stream
	//   [+0x72]  flag_72   (set=1 в frame-setup)
	//   [+0x73]  flag_73   (enableClearOnEveryFrame, case 10)
	//   [+0x90]  shared_tex_obj_90 (case 17)
	//   [+0x98]  shared_tex_obj_98 (case 17)
	//   [+0xA4]  ?float (velocity?)
	//   [+0xA8]  frametime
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
