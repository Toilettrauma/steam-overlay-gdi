#include "dll_resolver.h"

#include <iostream>

RendererOffsets g_off;

extern "C" uintptr_t g_addr_M_present_update = 0;

extern "C" void __declspec(naked) Call_M_present_update(GDIFakeRenderer* /*this*/) {
	__asm {
		mov  ecx, [esp + 4]                      // [esp+0]=ret, [esp+4]=arg0
		call dword ptr [g_addr_M_present_update] // M_present_update — ret 0 внутри
		ret                                      // __cdecl: caller cleans 1 arg
	}
}

bool ResolveRenderer(ResolvedRenderer& r) {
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

void PatchOverlayEnabled(BYTE* p) {
	DWORD old = 0;
	if (VirtualProtect(p, 1, PAGE_READWRITE, &old)) {
		BYTE before = *p;
		*p = 1;
		VirtualProtect(p, 1, old, &old);
		std::cout << "Patched g_IsOverlayEnabled: " << (int)before << " -> 1" << std::endl;
	}
}
