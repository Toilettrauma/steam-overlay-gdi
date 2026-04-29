// steam-ipc-server.cpp: скелет читалки Steam-overlay IPC (paint stream),
// дамп распарсенных команд в консоль.

#include "steam-ipc-server.h"
#include "Steam/steam_api.h"

#define WIN32_MEAN_AND_LEAN
#include <Windows.h>

#include <cstdint>
#include <format>
#include <intrin.h>
#include <string>

// =====================================================================
// Layout shared memory (CSharedMemStream), реверснут из GameOverlayRenderer.dll:
//   [+0x00] read_pos     — consumer cursor (мы)
//   [+0x04] write_pos    — producer cursor (gameoverlayui64)
//   [+0x08] buffer_size  — capacity, проставляется создателем
//   [+0x0C] bytes_avail  — atomic счётчик доступных для чтения байт
//   [+0x10..]            — сам кольцевой буфер (capacity байт)
// Размер mapping = 0x10 + buffer_size.
// =====================================================================
#pragma pack(push, 4)
struct SharedHeader {
	volatile uint32_t read_pos;
	volatile uint32_t write_pos;
	uint32_t          buffer_size;
	volatile LONG     bytes_avail;
};
#pragma pack(pop)

// Опкоды paint stream'а. ВНИМАНИЕ: набор и нумерация смещены по сравнению
// со старой 32-битной GameOverlayRenderer.dll. В этой 64-битной версии
// gameoverlayui.dll!sub_1800B8220 (writer, vprof scope
// "InitializingRenderStream → SerializeAllTextures → FinalizingRenderStream")
// эмитит каждый кадр в таком порядке:
//   1. opcode=0x00 + uint64 frame_counter   (12 bytes)
//   2. opcode=0x0D                          (4 bytes) — если screenshot флаг
//   3. opcode=0x1F / 0x20                   (4 bytes) — overlay scale
//   4. opcode=0x18                          (4 bytes) — fps/timestamp флаг
//   5. forward screenshot data
//   6. opcode=0x04                          (4 bytes) ← ★ EndFrame ★
// Старого 0x21 EndFrame в коде DLL нет ВООБЩЕ (immediate=33 не встречается).
enum PaintOp : uint32_t {
	k_EBeginFrame                = 0x00,  // + uint64 frame_counter
	k_ELoadTexture               = 0x01,
	k_EDrawTexturedRect          = 0x03,
	k_EEndFrame                  = 0x04,  // payload=0, конец кадра в новой версии
	k_ESetCursor                 = 0x07,
	k_EShowCursor                = 0x08,
	k_ESetHotKey                 = 0x09,
	k_EEnableClearOnEveryFrame   = 0x0A,
	k_EDeleteTexture             = 0x0B,
	k_EIMECommand                = 0x0E,
	k_ECreateCustomCursor        = 0x0F,
	k_EDeleteCursor              = 0x10,
	k_EDrawAndUpdateSharedTex    = 0x11,
	k_ECursorOn                  = 0x12,
	k_ECursorOff                 = 0x13,
	k_EMovieHotKey               = 0x16,
	k_ESendTextToGame            = 0x17,
	k_EFlag18Set                 = 0x18,
	k_EFlag19Set                 = 0x19,
	k_EFlag1ASet                 = 0x1A,
	k_EFlag1BSet                 = 0x1B,
	k_EFlag1CSet                 = 0x1C,
	k_EDrawChromePaintBuffer     = 0x1D,
	k_EDeleteChromePaintBuffer   = 0x1E,
	k_EOverlayScaleOff           = 0x1F,
	k_EOverlayScaleOn            = 0x20,
};

#pragma pack(push, 1)
struct LoadTextureHeader {
	uint32_t textureID;
	uint32_t version_or_tag;
	uint32_t bool_full_update;
	uint32_t pixelDataSize;
	uint32_t width;
	uint32_t height;
	uint32_t x;
	uint32_t y;
};

struct DrawTexturedRect {
	int32_t  x0, y0, x1, y1;
	float    u0, v0, u1, v1;
	float    unknown_uk4;
	uint32_t color_start;
	uint32_t color_end;
	uint32_t gradient_direction;
	uint32_t textureID;
};
#pragma pack(pop)

// =====================================================================
// IPC stream — пара (mapping + sync events), плюс кэш указателей.
// =====================================================================
struct IPCStream {
	HANDLE        hMap     = nullptr;
	BYTE*         base     = nullptr;   // начало mapped памяти
	SharedHeader* header   = nullptr;   // = base
	BYTE*         data     = nullptr;   // = base + 0x10
	uint32_t      capacity = 0;

	HANDLE hWritten = nullptr;          // producer сигналит «положил»
	HANDLE hAvail   = nullptr;          // consumer сигналит «прочитал»
	HANDLE hMutex   = nullptr;          // взаимоисключение к буферу
};

static bool OpenIPCStreamForRead(IPCStream& s, const std::string& base_name) {
	std::string memName     = base_name + "_mem-IPCWrapper";
	std::string writtenName = base_name + "_written-IPCWrapper";
	std::string availName   = base_name + "_avail-IPCWrapper";
	std::string mutexName   = base_name + "_mutex-IPCWrapper";

	s.hMap = OpenFileMappingA(FILE_MAP_ALL_ACCESS, FALSE, memName.c_str());
	if (!s.hMap) {
		std::cout << "OpenFileMapping(" << memName << ") failed: " << GetLastError() << std::endl;
		return false;
	}
	s.base = (BYTE*)MapViewOfFile(s.hMap, FILE_MAP_ALL_ACCESS, 0, 0, 0);
	if (!s.base) {
		std::cout << "MapViewOfFile failed: " << GetLastError() << std::endl;
		return false;
	}
	s.header   = reinterpret_cast<SharedHeader*>(s.base);
	s.data     = s.base + 0x10;
	s.capacity = s.header->buffer_size;

	s.hWritten = OpenEventA(SYNCHRONIZE | EVENT_MODIFY_STATE, FALSE, writtenName.c_str());
	s.hAvail   = OpenEventA(SYNCHRONIZE | EVENT_MODIFY_STATE, FALSE, availName.c_str());
	// MUTEX_MODIFY_STATE нужен чтобы вызвать ReleaseMutex (без него
	// получим ERROR_NOT_OWNER при ReleaseMutex, даже если acquire прошёл).
	s.hMutex   = OpenMutexA(SYNCHRONIZE | MUTEX_MODIFY_STATE, FALSE, mutexName.c_str());

	if (!s.hWritten || !s.hAvail) {
		std::cout << "OpenEvent failed for " << base_name
		          << " written=" << s.hWritten << " avail=" << s.hAvail
		          << " err=" << GetLastError() << std::endl;
		return false;
	}

	std::cout << "Opened stream " << base_name
	          << " capacity=" << s.capacity << " (0x" << std::hex << s.capacity << std::dec << ")"
	          << " base=" << (void*)s.base << std::endl;
	return true;
}

// =====================================================================
// Ring read: копирует n байт из data[read_pos..] в dst, продвигает курсор,
// атомарно уменьшает bytes_avail. Мы — единственный consumer, поэтому
// read_pos обновляем без atomics (write_pos и bytes_avail трогает producer).
// Возвращает false если данных не хватает.
// =====================================================================
static bool RingRead(IPCStream& s, void* dst, uint32_t n) {
	if ((uint32_t)s.header->bytes_avail < n) return false;

	uint32_t cap   = s.capacity;
	uint32_t pos   = s.header->read_pos;
	uint32_t first = (pos + n <= cap) ? n : (cap - pos);

	memcpy(dst, s.data + pos, first);
	if (first < n) {
		memcpy((BYTE*)dst + first, s.data, n - first);
	}

	s.header->read_pos = (pos + n) % cap;
	_InterlockedExchangeAdd(&s.header->bytes_avail, -(LONG)n);
	return true;
}

// Skip n байт без копирования (для опкодов с неизвестным payload — чтобы
// не зависнуть, попытаемся хотя бы proceed; если payload реально длиннее,
// диспетчер DLL писал бы лог "Corrupt render stream:..." — пока такие
// опкоды дампим как "?? size=0" и надеемся что они либо не приходят, либо
// размер 0).
static bool RingSkip(IPCStream& s, uint32_t n) {
	if ((uint32_t)s.header->bytes_avail < n) return false;
	uint32_t cap = s.capacity;
	s.header->read_pos = (s.header->read_pos + n) % cap;
	_InterlockedExchangeAdd(&s.header->bytes_avail, -(LONG)n);
	return true;
}

// =====================================================================
// Ring write — для отправки ack'ов в InputStream. Симметрично Read:
// атомарно увеличиваем bytes_avail, продвигаем write_pos.
// =====================================================================
static bool RingWrite(IPCStream& s, const void* src, uint32_t n) {
	uint32_t cap = s.capacity;
	if ((uint32_t)s.header->bytes_avail + n > cap) return false; // overflow

	uint32_t pos   = s.header->write_pos;
	uint32_t first = (pos + n <= cap) ? n : (cap - pos);

	memcpy(s.data + pos, src, first);
	if (first < n) {
		memcpy(s.data, (const BYTE*)src + first, n - first);
	}
	s.header->write_pos = (pos + n) % cap;
	_InterlockedExchangeAdd(&s.header->bytes_avail, (LONG)n);

	if (s.hWritten) SetEvent(s.hWritten);
	return true;
}

static void SendAckLoadTexture(IPCStream& input, uint32_t textureID, uint32_t versionTag) {
	uint32_t pkt[3] = { 6, textureID, versionTag };
	RingWrite(input, pkt, sizeof(pkt));
}
static void SendAckDeleteTexture(IPCStream& input, uint32_t textureID) {
	uint32_t pkt[2] = { 9, textureID };
	RingWrite(input, pkt, sizeof(pkt));
}

// =====================================================================
// InputStream opcode-0 / opcode-1: попросить gameoverlayui открыть/закрыть
// overlay тем же путём, по которому это делает GameOverlayRenderer.dll
// при нажатии Shift+Tab. Реверс gameoverlayui.dll!sub_1800D1470
// (= ProcessInputEvents): switch(opcode), case 0 → Log "Overlay Enable
// Received" → BasePanel→Activator(show); case 1 → Disable. Это публичный
// контракт InputStream — мы законный writer (с точки зрения IPC мы и
// есть «игра»), никаких patches/injection в чужие процессы.
// Формат сообщения: один uint32 opcode без payload.
// =====================================================================
static bool OpenOverlay(IPCStream& input) {
	uint32_t op = 0; // Overlay Enable
	return RingWrite(input, &op, sizeof(op));
}
static bool CloseOverlay(IPCStream& input) {
	uint32_t op = 1; // Overlay Disable
	return RingWrite(input, &op, sizeof(op));
}

// =====================================================================
// PIDStream record (37 байт) — singleton-канал GameOverlayRender_PIDStream.
// Layout уточнён реверсом ОБЕИХ сторон:
// - reader: CSteamEngine::CheckForOverlayInstancesNeedToLaunch (steamclient.dll, sub_38808AC0)
// - writer: M_present_update (GameOverlayRenderer.dll, sub_100A18C0 @ 0x100A1A74)
// В writer'е DLL берёт значения из render-device (vtable +0x48 / +0x54 / +0x1C):
//   [+0x00] pid              = GetCurrentProcessId()
//   [+0x04] gameID           = CGameID (low 24 bit = appID, byte+3 = type)
//   [+0x0C] overlayGameID    = qword_10134DD0
//   [+0x14] type             = byte_101492D4 ? 4 : 1   (1 = regular overlay)
//   [+0x18] device_handle    = device->vtable[+0x48]()  — видимо HWND/swapchain
//   [+0x1C] device_dims      = device->vtable[+0x54]()  — qword (видимо w|h)
//   [+0x24] device_byteflag  = device->vtable[+0x1C]()  — byte (видимо fullscreen)
// Размер = 37 байт.
// =====================================================================
#pragma pack(push, 1)
struct PIDStreamRecord {
	uint32_t pid;
	uint64_t gameID;
	uint64_t overlayGameID;
	uint32_t type;
	uint32_t device_handle;     // обычно HWND
	uint64_t device_dims;       // (height << 32) | width — гипотеза
	uint8_t  device_byteflag;   // fullscreen / dpi flag
};
#pragma pack(pop)
static_assert(sizeof(PIDStreamRecord) == 37, "PIDStream record must be exactly 37 bytes");

// Пишем в PIDStream запись type=1 (regular overlay UI). Эмулируем поведение
// M_present_update после первого Present — DLL пишет тот же тип записи, но
// с реальными значениями от render-device. Мы подставляем эквиваленты:
//   device_handle → HWND нашего GDI-окна
//   device_dims   → (height << 32) | width окна
//   device_byteflag → 0 (windowed)
static bool RequestOverlaySpawn(IPCStream& pidStream, DWORD pid, uint32_t appid,
                                HWND hwnd) {
	PIDStreamRecord rec{};
	rec.pid           = pid;
	rec.gameID        = (uint64_t)appid;     // CGameID: type=0 (Game), modID=0
	rec.overlayGameID = rec.gameID;
	rec.type          = 1;                    // regular overlay (1) vs gamepad UI (4)

	rec.device_handle = (uint32_t)(uintptr_t)hwnd;

	RECT rc{};
	if (hwnd && GetClientRect(hwnd, &rc)) {
		uint64_t w = (uint64_t)(rc.right - rc.left);
		uint64_t h = (uint64_t)(rc.bottom - rc.top);
		rec.device_dims = (h << 32) | w;
	} else {
		rec.device_dims = ((uint64_t)600 << 32) | 800;
	}
	rec.device_byteflag = 0;                  // windowed

	if (!RingWrite(pidStream, &rec, sizeof(rec))) {
		std::cout << "RequestOverlaySpawn: RingWrite failed (PIDStream full?)" << std::endl;
		return false;
	}
	std::cout << "RequestOverlaySpawn: wrote type=1 record"
	          << " pid=" << pid
	          << " appid=" << appid
	          << " hwnd=0x" << std::hex << (uint32_t)(uintptr_t)hwnd << std::dec
	          << " dims=" << (uint32_t)(rec.device_dims & 0xFFFFFFFF)
	          << "x" << (uint32_t)(rec.device_dims >> 32)
	          << std::endl;
	return true;
}

// =====================================================================
// Парсер кадра. Читаем команды до k_EEndFrame или пока хватает байт.
// Дамп — в консоль через printf для удобного hex-форматирования.
// =====================================================================
static const char* OpName(uint32_t op) {
	switch (op) {
	case k_EBeginFrame:              return "BeginFrame";
	case k_ELoadTexture:             return "LoadTexture";
	case 0x02:                       return "(unused/default)";
	case k_EDrawTexturedRect:        return "DrawTexturedRect";
	case k_EEndFrame:                return "EndFrame";
	case 0x05:                       return "Op05?";
	case 0x06:                       return "Op06?";
	case k_ESetCursor:               return "SetCursor";
	case k_EShowCursor:              return "ShowCursor";
	case k_ESetHotKey:               return "SetHotKey";
	case k_EEnableClearOnEveryFrame: return "EnableClearOnEveryFrame";
	case k_EDeleteTexture:           return "DeleteTexture";
	case 0x0C:                       return "Op0C?";
	case 0x0D:                       return "Op0D(screenshot?)";
	case k_EIMECommand:              return "IMECommand";
	case k_ECreateCustomCursor:      return "CreateCustomCursor";
	case k_EDeleteCursor:            return "DeleteCursor";
	case k_EDrawAndUpdateSharedTex:  return "DrawAndUpdateSharedTexture";
	case k_ECursorOn:                return "CursorOn";
	case k_ECursorOff:               return "CursorOff";
	case 0x14:                       return "Op14?";
	case 0x15:                       return "Op15?";
	case 0x21:                       return "Op21(legacy EndFrame?)";
	case k_EMovieHotKey:             return "MovieHotKey";
	case k_ESendTextToGame:          return "SendTextToGame";
	case k_EFlag18Set:               return "Flag18Set";
	case k_EFlag19Set:               return "Flag19Set";
	case k_EFlag1ASet:               return "Flag1AClear";
	case k_EFlag1BSet:               return "Flag1BSet";
	case k_EFlag1CSet:               return "Flag1CClear";
	case k_EDrawChromePaintBuffer:   return "DrawChromePaintBufferRect";
	case k_EDeleteChromePaintBuffer: return "DeleteChromePaintBuffer";
	case k_EOverlayScaleOn:          return "OverlayScaleOn";
	case k_EOverlayScaleOff:         return "OverlayScaleOff";
	default:                         return "UNKNOWN";
	}
}

// Возвращает true если поймали EndFrame (значит кадр прочитан до конца).
static bool ParseFrame(IPCStream& paint, IPCStream* input /*nullable*/) {
	int cmdCount = 0;
	bool got_end = false;

	while ((uint32_t)paint.header->bytes_avail >= 4) {
		uint32_t op = 0;
		if (!RingRead(paint, &op, 4)) break;
		++cmdCount;

		printf("  [%02d] op=0x%02X %-28s", cmdCount, op, OpName(op));

		switch (op) {
		case k_EBeginFrame: {
			// 8 байт payload = uint64 frame_counter, инкрементируется
			// gameoverlayui перед каждой записью кадра в sub_1800B8220.
			uint64_t frame_counter = 0;
			if (!RingRead(paint, &frame_counter, 8)) { printf("  <ran out>\n"); return got_end; }
			printf("  frame=%llu\n", (unsigned long long)frame_counter);
			break;
		}

		case k_ELoadTexture: {
			LoadTextureHeader h{};
			if (!RingRead(paint, &h, sizeof(h))) { printf("  <ran out>\n"); return got_end; }
			printf("  id=%u ver=%u full=%u size=%u %ux%u @(%u,%u)\n",
			       h.textureID, h.version_or_tag, h.bool_full_update,
			       h.pixelDataSize, h.width, h.height, h.x, h.y);
			// дропаем пиксели (для скелета) — в реальной реализации сюда нужно
			// читать в DIB-секцию.
			if (h.pixelDataSize) {
				if (!RingSkip(paint, h.pixelDataSize)) {
					printf("       <pixel data didn't fit, %u bytes lost>\n", h.pixelDataSize);
					return got_end;
				}
				printf("       (skipped %u bytes of pixel data)\n", h.pixelDataSize);
			}
			if (input) SendAckLoadTexture(*input, h.textureID, h.version_or_tag);
			break;
		}

		case k_EDrawTexturedRect: {
			DrawTexturedRect r{};
			if (!RingRead(paint, &r, sizeof(r))) { printf("  <ran out>\n"); return got_end; }
			printf("  tex=%u rect=(%d,%d)-(%d,%d) uv=(%.3f,%.3f)-(%.3f,%.3f) "
			       "color=%08X..%08X grad=%u\n",
			       r.textureID, r.x0, r.y0, r.x1, r.y1,
			       r.u0, r.v0, r.u1, r.v1,
			       r.color_start, r.color_end, r.gradient_direction);
			break;
		}

		case k_EDeleteTexture: {
			uint32_t texID = 0;
			if (!RingRead(paint, &texID, 4)) { printf("  <ran out>\n"); return got_end; }
			printf("  id=%u\n", texID);
			if (input) SendAckDeleteTexture(*input, texID);
			break;
		}

		case k_EEndFrame: {
			// 0x04 в новой версии = EndFrame, БЕЗ payload (не 4 байта frametime
			// как в старой 32-битной DLL). Просто маркер «кадр закончился».
			printf("  [bytes_left=%u]\n", (uint32_t)paint.header->bytes_avail);
			got_end = true;
			return true;
		}

		// payload-less тогглы / op'ы без чтения payload
		case k_ECursorOn:
		case k_ECursorOff:
		case k_EFlag18Set:
		case k_EFlag19Set:
		case k_EFlag1ASet:
		case k_EFlag1BSet:
		case k_EFlag1CSet:
		case k_EOverlayScaleOn:
		case k_EOverlayScaleOff:
		case k_EEnableClearOnEveryFrame:
			printf("\n");
			break;

		// 0x0C: payload 0; шлёт ack op=0x0A в InputStream
		case 0x0C: {
			printf("\n");
			if (input) {
				uint32_t ack = 0x0A;
				RingWrite(*input, &ack, 4);
			}
			break;
		}

		// 0x0D: payload 0; screenshot trigger (DLL только пишет в лог)
		case 0x0D:
			printf("\n");
			break;

		// 0x05/0x06/0x14/0x15: все payload=0; служебные relay-опкоды
		// (gameoverlayui часто шлёт их). Реверс reader'а подтвердил —
		// handler'ы вызывают внутренние функции DLL без Read из stream'а.
		case 0x05:
		case 0x06:
		case 0x14:
		case 0x15:
			printf("\n");
			break;

		case k_ESetCursor: {  // 0x07: 2 байта
			uint16_t cur = 0;
			if (!RingRead(paint, &cur, 2)) { printf("  <ran out>\n"); return got_end; }
			printf("  cursor=0x%04X\n", cur);
			break;
		}

		case k_EShowCursor: {  // 0x08: 1 байт
			uint8_t show = 0;
			if (!RingRead(paint, &show, 1)) { printf("  <ran out>\n"); return got_end; }
			printf("  show=%u\n", show);
			break;
		}

		case k_ESetHotKey: {  // 0x09: 49 байт fixed payload
			uint8_t buf[49] = {};
			if (!RingRead(paint, buf, sizeof(buf))) { printf("  <ran out>\n"); return got_end; }
			printf("  hotkey blob (49 bytes), first dword=0x%08X\n", *(uint32_t*)buf);
			break;
		}

		case k_EIMECommand: {  // 0x0E: 542 байта fixed payload
			static uint8_t buf[542];
			if (!RingRead(paint, buf, sizeof(buf))) { printf("  <ran out>\n"); return got_end; }
			printf("  IME blob (542 bytes)\n");
			break;
		}

		default: {
			// Неизвестный опкод — мы НЕ можем безопасно прочитать payload, не зная
			// его размер. Любое чтение «вслепую» сломает синхру для следующих
			// кадров. Дропаем весь оставшийся буфер до write_pos — gameoverlayui
			// начнёт следующий пакет с opcode-границы, и мы синхронизируемся.
			uint32_t avail = (uint32_t)paint.header->bytes_avail;
			printf("  <UNKNOWN, dropping %u remaining bytes to resync>\n", avail);
			paint.header->read_pos = paint.header->write_pos;
			_InterlockedExchangeAdd(&paint.header->bytes_avail, -(LONG)avail);
			return got_end;
		}
		}
	}

	return got_end;
}

// =====================================================================
// Env-блок для gameoverlayui64.exe — копия нашего окружения МИНУС переменные
// которые помечают процесс как Steam-игру. Если их оставить, Steam-клиент
// инжектит GameOverlayRenderer.dll прямо в gameoverlayui (и steam.exe
// потом «следит» за ним как за игрой).
// =====================================================================
static std::string BuildSteamlessEnvBlock() {
	static const char* kBlacklist[] = {
		"SteamAppId",
		"SteamGameId",
		"SteamOverlayGameId",
		"SteamClientLaunch",
		"SteamLaunchedAppID",
	};
	auto strieq = [](const char* a, const char* b, size_t n) {
		for (size_t i = 0; i < n; ++i)
			if (tolower((unsigned char)a[i]) != tolower((unsigned char)b[i])) return false;
		return true;
	};
	std::string out;
	LPCH env = GetEnvironmentStringsA();
	for (LPCH p = env; *p; ) {
		size_t len = strlen(p);
		const char* eq = strchr(p, '=');
		bool drop = false;
		if (eq && eq != p) {
			size_t klen = eq - p;
			for (auto* bad : kBlacklist) {
				if (strlen(bad) == klen && strieq(p, bad, klen)) { drop = true; break; }
			}
		}
		if (!drop) {
			out.append(p, len);
			out.push_back('\0');
		}
		p += len + 1;
	}
	out.push_back('\0');
	FreeEnvironmentStringsA(env);
	return out;
}

HWND game_window = nullptr;

LRESULT CALLBACK wnd_proc(HWND hWnd, UINT message, WPARAM wParam, LPARAM lParam) {
	switch (message) {
	case WM_DESTROY:
		PostQuitMessage(0);
		break;
	default:
		return DefWindowProc(hWnd, message, wParam, lParam);
	}
	return 0;
}

void create_game_window() {
	WNDCLASSEX wc = {};
	wc.cbSize = sizeof(WNDCLASSEX);
	wc.lpfnWndProc = wnd_proc;
	wc.hInstance = GetModuleHandle(NULL);
	wc.lpszClassName = TEXT("SteamIPCGameWindow");

	RegisterClassEx(&wc);

	game_window = CreateWindowEx(
		0,
		TEXT("SteamIPCGameWindow"),
		TEXT("Steam IPC Server"),
		WS_OVERLAPPEDWINDOW,
		CW_USEDEFAULT, CW_USEDEFAULT,
		800, 600,
		NULL, NULL,
		wc.hInstance,
		NULL
	);

	ShowWindow(game_window, SW_SHOW);
	UpdateWindow(game_window);
}

int main() {
	//std::locale::global(std::locale("UTF8"));
	//setlocale(LC_ALL, "ru");
	//std::cout.imbue(std::locale("UTF-8.ru"));
	SetConsoleOutputCP(CP_UTF8);
	SetConsoleCP(CP_UTF8);

	SetEnvironmentVariable("SteamAppId", "480");
	SetEnvironmentVariable("SteamGameId", "480");
	SetEnvironmentVariable("SteamOverlayGameId", "480");

	if (SteamAPI_RestartAppIfNecessary(480)) {
		std::cout << "Please restart this application from Steam!" << std::endl;
		system("pause");
		return 1;
	}

	if (!SteamAPI_Init()) {
		std::cout << "SteamAPI_Init() failed! Make sure Steam is running." << std::endl;
		system("pause");
		return 1;
	}

	HMODULE game_overlay_handle = GetModuleHandle(TEXT("GameOverlayRenderer.dll"));
	auto is_overlay_enabled = reinterpret_cast<bool(*)()>(GetProcAddress(game_overlay_handle, "IsOverlayEnabled"));
	std::cout << "IsOverlayEnabled() = " << (is_overlay_enabled ? is_overlay_enabled() : false)
	          << "  (expected false in GDI host — see OVERLAY_PROTOCOL.md §1)" << std::endl;

	// Патчим g_IsOverlayEnabled = 1. В обычной D3D-игре этот байт ставится
	// внутри Present-хука (sub_100A18C0 @ 0x100A28D7) после первого успешного
	// рендера кадра. У нас Present-хука нет, поэтому ставим вручную.
	// Адрес из IDA: 0x10134974, image base 0x10000000 → offset 0x134974.
	if (game_overlay_handle) {
		BYTE* g_IsOverlayEnabled = (BYTE*)game_overlay_handle + 0x134974;
		DWORD oldProtect = 0;
		if (VirtualProtect(g_IsOverlayEnabled, 1, PAGE_READWRITE, &oldProtect)) {
			BYTE before = *g_IsOverlayEnabled;
			*g_IsOverlayEnabled = 1;
			VirtualProtect(g_IsOverlayEnabled, 1, oldProtect, &oldProtect);
			std::cout << "Patched g_IsOverlayEnabled: " << (int)before << " -> 1"
			          << "  IsOverlayEnabled() now = "
			          << (is_overlay_enabled ? is_overlay_enabled() : false) << std::endl;
		} else {
			std::cout << "VirtualProtect on g_IsOverlayEnabled failed: " << GetLastError() << std::endl;
		}
	}

	std::cout << "Steam initialized. PersonaName: " << SteamFriends()->GetPersonaName() << std::endl;

	create_game_window();

	const DWORD pid = GetCurrentProcessId();
	const DWORD steamPid = 19112; // TODO: реально найти через GetSteamPID
	constexpr std::string_view overlay_exe = R"(C:\Program Files (x86)\Steam\gameoverlayui64.exe)";

	std::string overlay_cmd = std::format(R"("{}" -pid {} -steampid {} -manuallyclearframes 0 -gameid 480)",
	                                      overlay_exe, pid, steamPid);

	// Event SteamOverlayRunning_<gameID> — DLL его создаёт в DllMain, но никогда
	// не сигналит и не читает. По всем признакам gameoverlayui64.exe ждёт его
	// сигнала, чтобы перейти из idle-режима в полноценный UI-рендер. Обычно
	// этот event сигналит steam.exe при активации overlay; в нашем случае
	// (без полноценной активации со стороны Steam-клиента) сигналим вручную.
	auto open_event_try_mod = [](const std::string& base) -> HANDLE {
		HANDLE h = OpenEventA(EVENT_MODIFY_STATE | SYNCHRONIZE, FALSE,
		                      (base + "-IPCWrapper").c_str());
		if (h) return h;
		return OpenEventA(EVENT_MODIFY_STATE | SYNCHRONIZE, FALSE, base.c_str());
	};
	uint32_t appid_for_event = 480;
	{
		char env_app[16] = {};
		if (GetEnvironmentVariableA("SteamGameId", env_app, sizeof(env_app)) > 0) {
			appid_for_event = (uint32_t)atoi(env_app);
		}
	}

	IPCStream paint{};
	if (!OpenIPCStreamForRead(paint, std::format("GameOverlayRender_PaintCmdStream_{}", pid))) {
		std::cout << "Cannot open paint stream — overlay not initialized?" << std::endl;
		return 1;
	}

	IPCStream input{};
	bool input_ok = OpenIPCStreamForRead(input, std::format("GameOverlay_InputEventStream_{}", pid));
	if (!input_ok) {
		std::cout << "WARN: input stream not opened — ack'и для LoadTexture/DeleteTexture "
		             "не поедут, gameoverlayui может зависнуть после ~16 текстур." << std::endl;
	}

	// Открываем singleton PIDStream и пишем туда type=3 запись —
	// эмулируем то, что делает steam.exe при запуске игры из библиотеки.
	// Без этой записи CSteamEngine::CheckForOverlayInstancesNeedToLaunch
	// в steam.exe не активирует overlay для нашего PID.
	IPCStream pidStream{};
	if (OpenIPCStreamForRead(pidStream, "GameOverlayRender_PIDStream")) {
		// AppID должен совпадать с тем, что выставлен в SteamGameId/steam_appid.txt.
		// Берём из env, чтобы не дублировать константу:
		char env_app[16] = {};
		uint32_t appid = 480;
		if (GetEnvironmentVariableA("SteamGameId", env_app, sizeof(env_app)) > 0) {
			appid = (uint32_t)atoi(env_app);
		}
		RequestOverlaySpawn(pidStream, pid, appid, game_window);
	} else {
		std::cout << "WARN: cannot open GameOverlayRender_PIDStream — "
		             "DLL ещё не создала singleton? Spawn-trigger не отправлен." << std::endl;
	}

	HANDLE hOverlayRunning = open_event_try_mod(
		std::format("SteamOverlayRunning_{}", appid_for_event));
	if (hOverlayRunning) {
		SetEvent(hOverlayRunning);
		std::cout << "Signaled SteamOverlayRunning_" << appid_for_event
			<< " — gameoverlayui should switch to active UI mode" << std::endl;
	}
	else {
		std::cout << "WARN: cannot open SteamOverlayRunning_" << appid_for_event
			<< " event (err=" << GetLastError() << ")" << std::endl;
	}

	std::string env_block = BuildSteamlessEnvBlock();

	//STARTUPINFO overlay_si = {};
	//PROCESS_INFORMATION overlay_pi = {};
	//if (!CreateProcessA(const_cast<char*>(overlay_exe.data()), overlay_cmd.data(),
	//                    NULL, NULL, FALSE,
	//                    CREATE_NO_WINDOW | CREATE_SUSPENDED,
	//                    env_block.data(), NULL,
	//                    &overlay_si, &overlay_pi)) {
	//	std::cout << "CreateProcess(gameoverlayui) failed: " << GetLastError() << std::endl;
	//	return 1;
	//}
	//ResumeThread(overlay_pi.hThread);
	//std::cout << "Spawned gameoverlayui.exe pid=" << overlay_pi.dwProcessId << std::endl;
	//
	//// Через 500мс убедиться что UI-процесс не помер сразу — обычный признак того,
	//// что shared memory ещё не создана (DLL не загружена в наш процесс) или Steam
	//// неожиданно решил инжектить.
	//if (WaitForSingleObject(overlay_pi.hProcess, 500) == WAIT_OBJECT_0) {
	//	DWORD code = 0;
	//	GetExitCodeProcess(overlay_pi.hProcess, &code);
	//	std::cout << "gameoverlayui64 exited early, code=" << code << std::endl;
	//	return 1;
	//}

	// Открываем три named event'а, которые DLL обычно сигналит из Present-хука
	// каждый кадр. Steam.exe их мониторит, и если давно не было сигналов,
	// считает overlay broken → redirect ActivateGameOverlay в main UI.
	// В GDI-сценарии Present-хук не вызывается, поэтому мы должны сами
	// эмулировать «я отрисовал кадр» с частотой ~60Гц.
	auto open_event_try = [](const std::string& base) -> HANDLE {
		HANDLE h = OpenEventA(EVENT_MODIFY_STATE, FALSE, (base + "-IPCWrapper").c_str());
		if (h) return h;
		return OpenEventA(EVENT_MODIFY_STATE, FALSE, base.c_str());
	};
	HANDLE evRenderCompleted = open_event_try(
		std::format("GameOverlay_InGameRenderingCompleted_{}", pid));
	HANDLE evVguiPainted     = open_event_try(
		std::format("GameOverlay_VGUIPaintingCompleted_{}", pid));
	HANDLE evSerializedWork  = open_event_try(
		std::format("GameOverlay_SerializedWorkQueued_{}", pid));
	std::cout << "Render-heartbeat events: "
	          << "InGameRenderingCompleted=" << evRenderCompleted
	          << " VGUIPainting=" << evVguiPainted
	          << " SerializedWork=" << evSerializedWork
	          << std::endl;

	MSG msg{};
	bool requested_overlay = false;
	uint64_t frameNo = 0;

	while (true) {
		while (PeekMessage(&msg, NULL, 0, 0, PM_REMOVE)) {
			TranslateMessage(&msg);
			DispatchMessage(&msg);
		}

		DWORD waitResult = WaitForSingleObject(paint.hWritten, 1000);

		if (waitResult == WAIT_OBJECT_0) {
			// КРИТИЧНО: держим mutex весь цикл «прочитал-сигналю». Иначе
			// gameoverlayui's BRunFrame (sub_1800B7810) может clear'нуть
			// буфер прямо во время нашего парсинга — он это делает в
			// warning-пути ('Game claims to have rendered, but render
			// stream is not empty' → CLEAR(0)). Без mutex'а получаем
			// порочный круг: warning → clear → потеряли данные → не
			// смогли досинхронизировать → следующий warning.
			DWORD mwait = paint.hMutex
				? WaitForSingleObject(paint.hMutex, 100)
				: WAIT_FAILED;
			bool got_mutex = (mwait == WAIT_OBJECT_0 || mwait == WAIT_ABANDONED);

			++frameNo;
			uint32_t avail = (uint32_t)paint.header->bytes_avail;
			printf("\n=== FRAME #%llu  bytes_avail=%u  rd=%u wr=%u cap=%u %s===\n",
			       (unsigned long long)frameNo, avail,
			       (uint32_t)paint.header->read_pos,
			       (uint32_t)paint.header->write_pos,
			       paint.capacity,
			       got_mutex ? "" : "[NO MUTEX] ");

			// Одно `_written` wake-up = один кадр от gameoverlayui.
			// 0x04 = EndFrame в новой версии (см. enum). Парсим до пустого
			// буфера, считая успехом «дочитал всё».
			bool drained_clean = true;
			while ((uint32_t)paint.header->bytes_avail >= 4) {
				if (!ParseFrame(paint, input_ok ? &input : nullptr)) {
					// <ran out> на payload — недосинхрон. Не сигналим
					// completion: gameoverlayui дошлёт остаток в next
					// _written, и мы попробуем снова.
					drained_clean = false;
					break;
				}
			}

			SetEvent(paint.hAvail); // «прочитал, можно писать дальше»

			// Сигналим completion ровно по разу за wake-up если кадр
			// дочитали без остатка. Семантика: «игра отрендерила всё
			// что ты прислал». Если кадр был неполный — ждём дополнения.
			// Сигнал — ВНУТРИ mutex'а: gameoverlayui проверит GetSize
			// прямо после нашего сигнала, нам важно чтобы между нашим
			// бытами_avail==0 и его GetSize никто не смог записать.
			if (drained_clean && (uint32_t)paint.header->bytes_avail == 0) {
				if (evRenderCompleted) SetEvent(evRenderCompleted);
				if (evVguiPainted)     SetEvent(evVguiPainted);
			}

			if (got_mutex) ReleaseMutex(paint.hMutex);

			// На первом сигнале — попросить gameoverlayui открыть overlay
			// через InputStream opcode=0. Это та же команда, которую шлёт
			// GameOverlayRenderer.dll при Shift+Tab внутри обычной игры:
			// gameoverlayui.dll!ProcessInputEvents (sub_1800D1470) кейс 0
			// → BasePanel→Activator(sub_1800ABAC0). Никаких injection и
			// никаких вызовов в SteamFriends().ActivateOverlay (та тащит
			// фокус в Steam-клиент через RPC к steam.exe и не активирует
			// наш локальный gameoverlayui).
			if (!requested_overlay && input_ok) {
				if (OpenOverlay(input)) {
					std::cout << "Sent InputStream opcode=0 (Overlay Enable) — "
					             "gameoverlayui should activate UI mode" << std::endl;
				} else {
					std::cout << "OpenOverlay: RingWrite failed (input full?)" << std::endl;
				}

				//SteamFriends()->ActivateGameOverlay("friends");
				requested_overlay = true;
			}
		} else if (waitResult == WAIT_TIMEOUT) {
			// тихо — таймаут ожидался, мы просто продолжаем сигналить heartbeat
		} else {
			std::cout << "Wait failed: " << GetLastError() << std::endl;
			break;
		}

		SteamAPI_RunCallbacks();
	}
}
