# `GameOverlayRender_PIDStream` — sender-side handbook

Отчёт о четвёртом IPC канале Steam-overlay — **singleton PID stream**, через
который процесс может попросить Steam.exe запустить `gameoverlayui64.exe` и
прицепить его к произвольному PID. В отличие от Paint/Input/Screenshot
streams (см. `OVERLAY_PROTOCOL.md` §2), этот канал **общий для всей Steam
сессии** (имя без `_{PID}` суффикса) и владеет им **сама Steam.exe**.

Всё что ниже — sender-side, т.е. что и как мы пишем в этот канал, чтобы
получить желаемое поведение со стороны Steam.exe. Reader-side
(CSteamEngine consumer) реверснут до уровня switch-таблицы, но в этом
документе деталями не размениваем — нам интересно только что писать.

---

## 1. Имена объектов

```
shared memory:  GameOverlayRender_PIDStream_mem-IPCWrapper
written event:  GameOverlayRender_PIDStream_written-IPCWrapper
avail event:    GameOverlayRender_PIDStream_avail-IPCWrapper
mutex:          GameOverlayRender_PIDStream_mutex-IPCWrapper
```

Размер ring buffer'а — `0x400` байт (создаётся `GameOverlayRenderer.dll` в
DllMain через `M_MakeCSharedMemStream("GameOverlayRender_PIDStream", 0x400,
100, 0, 0)`).

**Важно**: mapping создаёт сама `GameOverlayRenderer.dll`. Если она ещё не
загружена в наш процесс (= нет `SteamAPI_Init`), `OpenFileMappingA` упадёт
с `ERROR_FILE_NOT_FOUND`. Гарантия наличия — `SteamAPI_Init()` успешно
вернул `true` (он подтягивает оверлей-инжектор который грузит DLL и
создаёт mapping).

---

## 2. Транспорт

Стандартный `CSharedMemStream` ring buffer (тот же layout что Paint/Input,
см. `OVERLAY_PROTOCOL.md` §2 — header + ring data, atomic `bytes_avail`).
Единственное отличие — разделяется всеми процессами в Steam-сессии, а не
персональный для одного PID.

Отправка одного сообщения — **один `RingWrite` + неявный `SetEvent`**:

```cpp
RingWrite(pidStream, &record_37_bytes, 37);
// SetEvent(GameOverlayRender_PIDStream_written-IPCWrapper) уже вызван
// внутри RingWrite — Steam.exe consumer-thread разблокировался.
```

Steam.exe (внутри `CSteamEngine::CheckForOverlayInstancesNeedToLaunch`,
`steamclient.dll!sub_38808AC0`) спит на `_written-IPCWrapper`,
просыпается → читает 37 байт → диспатчит по полю type → действует.

**Не сигналить event без записи**: `SetEvent` без свежих байт в ring
buffer приведёт к тому что Steam.exe прочитает 0 байт и проигнорирует.
Сигналить надо в паре с `RingWrite` (что и так делает наш
`RingWrite`).

---

## 3. Структура записи (37 байт)

Ровно 37 байт `__pack(1)`:

| offset | размер | поле                | значение                                      |
|--------|--------|---------------------|-----------------------------------------------|
| `+0x00`| 4      | `pid`               | целевой PID процесса                          |
| `+0x04`| 8      | `gameID`            | CGameID (low 24 бит = appID, byte+3 = type)   |
| `+0x0C`| 8      | `overlayGameID`     | обычно равен `gameID`                         |
| `+0x14`| 4      | **`type`**          | селектор действия (см. §4)                    |
| `+0x18`| 4      | `device_handle`     | HWND / swapchain handle                       |
| `+0x1C`| 8      | `device_dims`       | `(height << 32) \| width`                     |
| `+0x24`| 1      | `device_byteflag`   | fullscreen / dpi флаг                         |

`CGameID` layout:
- bits  0..23 = appID (для Steam-игр — ID в Steam-каталоге, для модов —
  parent-appID)
- byte +3:
  - `0` = регулярная Steam-игра (типичный кейс)
  - `1` = non-Steam shortcut
  - `2` = mod (тогда mod ID хранится отдельно в overlayGameID)
- остальные биты — для type=2 хранят modID

Для type=1 (наш единственный полезный type) поля
`device_handle`/`device_dims`/`device_byteflag` берутся из render-device
обычной игры. У GDI-хоста render-device нет — подставляем эквиваленты:
HWND нашего окна, его client size, byteflag=0 (windowed).

---

## 4. `type` — что можно отправлять

Reader в Steam.exe — switch на `type`. **Отправляем только `type=1`**;
остальные типы либо пишет за нас сама `GameOverlayRenderer.dll`, либо они
deprecated/не для Windows.

| type | действие Steam.exe | sender? |
|------|--------------------|---------|
| **1** | fall-through к cmdline-сборке + `CreateProcess("gameoverlayui64.exe -pid X -steampid Y -gameid Z")`. Это **то что нам нужно** для регулярного overlay UI. | **мы** |
| 0 | handler "DLL loaded in process X" — учёт injection в `CSteamEngine.gameList`. Не запускает overlay. | DllMain `GameOverlayRenderer.dll` (мы — нет) |
| 2 | handler "process exited". Снимает учёт. | опционально на graceful shutdown |
| 3 | лог `"k_ESteamOverlayTenfootRenderSurface no longer supported!"` — Big Picture / Tenfoot deprecated. | не шлём |
| 4 | SteamConsole/Gamescope ветка для Linux/SteamOS. | не шлём на Windows |

В нормальной жизни нашего процесса достаточно **одного `type=1`** за всю
сессию, сразу после `SteamAPI_Init` и `RingWrite` в PIDStream. После
этого Steam запустит UI-процесс и дальше IPC идёт через персональные
каналы `PaintCmdStream_{PID}` / `InputEventStream_{PID}`.

---

## 5. Pre-conditions (Steam-сторона должна быть готова)

Без этих условий Steam.exe просто проигнорирует наш `type=1` (или прочитает,
но `CreateProcess` пропустит):

1. **Steam должен распознать процесс как игру.** Достигается одним из:
   - `SteamAPI_Init()` с правильным appid в env (`SteamAppId` /
     `SteamGameId` / `SteamOverlayGameId`),
   - либо `steam_appid.txt` рядом с exe,
   - либо запуск через Steam (steam:// URL / library button).

   Признак успеха — наш PID попал в `CSteamEngine.gameList` и
   `[CSteamEngine + 0x9C4] != 0`.

2. **Mapping существует.** Создаётся `GameOverlayRenderer.dll` в DllMain.
   Если `SteamAPI_Init` прошёл — DLL уже загружена.

3. **Глобальный config `EnableGameOverlay`.** Steam Settings → In-Game →
   "Enable the Steam Overlay while in-game".

4. **Per-app `<appID>\OverlayAppEnable ≠ 0`** (по умолчанию включено).

---

## 6. Sender-pattern (минимальный, рабочий)

```cpp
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

bool RequestOverlaySpawn(IPCStream& pidStream, uint32_t appid, HWND hwnd) {
    PIDStreamRecord rec{};
    rec.pid           = GetCurrentProcessId();
    rec.gameID        = appid;       // type=0 (Game), modID=0
    rec.overlayGameID = appid;
    rec.type          = 1;
    rec.device_handle = (uint32_t)(uintptr_t)hwnd;

    RECT rc{};
    GetClientRect(hwnd, &rc);
    uint64_t w = rc.right  - rc.left;
    uint64_t h = rc.bottom - rc.top;
    rec.device_dims     = (h << 32) | w;
    rec.device_byteflag = 0;          // windowed

    return RingWrite(pidStream, &rec, sizeof(rec));
    // RingWrite сам сигналит _written-IPCWrapper.
}
```

См. `steam-ipc-server/steam-ipc-server.cpp` (`RequestOverlaySpawn`,
строка ~239) для актуальной реализации.

---

## 7. Проверено 2026-04-29

С `appid=480` (Spacewar) Steam запустил `gameoverlayui64.exe -pid <наш>
-steampid 19112 -gameid 480` через ~50ms после `RingWrite`. Console host
запущенного процесса = `steam.exe`, parent = `steam.exe`. Дальше
`gameoverlayui` сам открывает `Steam_GameOverlayInjector_<PID>` mutex,
персональные `PaintCmdStream_<PID>` / `InputEventStream_<PID>` /
screenshot stream + 3 sync events.

Что **не** даёт PIDStream type=1 само по себе:
- Активацию overlay-режима (UI остаётся в idle, paint stream = только
  heartbeat). Для активации — `InputStream` opcode=0 (см. отдельный
  раздел в `OVERLAY_PROTOCOL.md` или `steam-ipc-server.cpp`
  `OpenOverlay`).
- Запуск `steamwebhelper.exe` с CEF для нашей игры. Тут отдельный
  механизм, исследование продолжается.
