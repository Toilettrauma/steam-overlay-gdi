#include "IpcStreams.hpp"

#include <cstdint>
#include <cstring>
#include <format>
#include <iostream>
#include <string>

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
bool WritePIDStreamSpawnRecord(uint32_t appid, HWND hwnd) {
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

bool SendOverlayActivate(uint32_t op_open_or_close) {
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
