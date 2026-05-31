#include "SteamLoader.hpp"

#include "Steam/steam_api.h"  // ISteamFriends, ISteamScreenshots, version macros

#include <iostream>

bool LoadSteamApi(SteamFns& fns) {
	if (fns.module) return true;

	fns.module = LoadLibraryA("steam_api.dll");
	if (!fns.module) {
		std::cout << "[steam_overlay] steam_api.dll not found (GetLastError="
		          << GetLastError() << ")" << std::endl;
		return false;
	}

	bool ok = true;
	auto get = [&](const char* name) -> FARPROC {
		FARPROC p = GetProcAddress(fns.module, name);
		if (!p) {
			std::cout << "[steam_overlay] steam_api.dll missing export: " << name << std::endl;
			ok = false;
		}
		return p;
	};

	fns.InitFlat                  = reinterpret_cast<SteamFns::PFN_InitFlat>             (get("SteamAPI_InitFlat"));
	fns.RestartAppIfNecessary     = reinterpret_cast<SteamFns::PFN_RestartAppIfNecessary>(get("SteamAPI_RestartAppIfNecessary"));
	fns.Shutdown                  = reinterpret_cast<SteamFns::PFN_Shutdown>             (get("SteamAPI_Shutdown"));
	fns.RunCallbacks              = reinterpret_cast<SteamFns::PFN_RunCallbacks>         (get("SteamAPI_RunCallbacks"));
	fns.GetHSteamUser             = reinterpret_cast<SteamFns::PFN_GetHSteamUser>        (get("SteamAPI_GetHSteamUser"));
	fns.FindOrCreateUserInterface = reinterpret_cast<SteamFns::PFN_FindOrCreate>         (get("SteamInternal_FindOrCreateUserInterface"));

	if (!ok) {
		UnloadSteamApi(fns);
		return false;
	}
	return true;
}

void UnloadSteamApi(SteamFns& fns) {
	if (fns.module) FreeLibrary(fns.module);
	fns = {};
}

ISteamFriends* GetSteamFriends(const SteamFns& fns) {
	if (!fns.FindOrCreateUserInterface || !fns.GetHSteamUser) return nullptr;
	return static_cast<ISteamFriends*>(
		fns.FindOrCreateUserInterface(fns.GetHSteamUser(), STEAMFRIENDS_INTERFACE_VERSION));
}

ISteamScreenshots* GetSteamScreenshots(const SteamFns& fns) {
	if (!fns.FindOrCreateUserInterface || !fns.GetHSteamUser) return nullptr;
	return static_cast<ISteamScreenshots*>(
		fns.FindOrCreateUserInterface(fns.GetHSteamUser(), STEAMSCREENSHOTS_INTERFACE_VERSION));
}
