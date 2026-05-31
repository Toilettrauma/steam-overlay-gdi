#include "IpcStreams.hpp"

#include <cstdint>
#include <cstring>
#include <format>
#include <iostream>
#include <string>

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
