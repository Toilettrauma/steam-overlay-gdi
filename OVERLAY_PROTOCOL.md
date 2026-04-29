# GameOverlayRenderer.dll — IPC protocol handbook

Reverse-engineered из 32-битной `GameOverlayRenderer.dll` через IDA Pro. Все адреса
указаны для конкретной открытой версии — при апдейте Steam перепроверять
(якоря: jump-table `jpt_100A03AD`, экспорт `IsOverlayEnabled`, имена строк
`"Corrupt render stream: k_E*"`).

---

## 1. Почему `IsOverlayEnabled()` всегда `false` в GDI-игре

`IsOverlayEnabled` (export, `0x100955F0`) — это просто:
```asm
mov al, g_IsOverlayEnabled   ; байт по 0x10134974
retn
```

Глобал `g_IsOverlayEnabled` устанавливается в `1` **ровно одним местом** —
внутри `sub_100A18C0` по адресу `0x100A28D7`, и только когда:

1. `g_SharedPaintStream != 0` (Steam уже создал shared memory под paint stream)
2. `sub_100A02F0(this, &g_SharedPaintStream)` вернула `true` (успешно прочитан
   **один** render-кадр)

Кто вызывает `sub_100A18C0` — это ~18 callers, все являются хуками
`Present`/`SwapBuffers`/`vkQueuePresentKHR` для D3D9/10/11/12/OpenGL/Vulkan
(включая явный `VulkanSteamOverlayPresent`). Внутри DLL `IsOverlayEnabled`
не используется никем — единственный xref на `0x100955F0` указывает на
`0x1011BCC8` (таблица экспортов).

**Следствие**: в GDI-игре нет ни одного хука Present → `sub_100A18C0` никогда
не вызывается → `g_IsOverlayEnabled` навсегда `0` → `IsOverlayEnabled()`
всегда возвращает `false`. Это архитектурно, не баг и не настройка.

**Что делать**: игнорировать этот экспорт. Если на флаге где-то завязана
проверка, его можно пропатчить — байт по `0x10134974` в `1`, либо тело
функции на `B0 01 C3` (`mov al, 1; retn`, 3 байта вместо `A0 74 49 13 10 C3`).

---

## 2. Архитектура IPC — три shared memory stream'а

Создаются в `_DllMain` (`0x10093E40..0x10093F0B`) через
`M_MakeCSharedMemStream(this, name, size, ?, 0, 0)`. Все имена форматируются
с PID игры. К именам, которые видит пользовательский код,
`gameoverlayui64.exe` добавляет суффикс `-IPCWrapper`.

| Stream      | глобал                              | имя shared memory                              | размер     | назначение |
|-------------|-------------------------------------|------------------------------------------------|------------|------------|
| Paint       | `g_SharedPaintStream` (`0x1013495C`)| `GameOverlayRender_PaintCmdStream_{PID}`       | **16 МБ**  | gameoverlayui → DLL: команды отрисовки |
| Input       | `g_SharedInputStream` (`0x10134958`)| `GameOverlayRender_InputCmdStream_{PID}` (по контексту) | **1 МБ** | DLL → gameoverlayui: ввод + ack'и |
| Screenshot  | `g_SharedScreenshotStream` (`0x10134D98`) | `GameOverlay_ScreenshotStream_{PID}`     | **1 МБ**   | скриншоты обратно |

`CSharedMemStream` — объект 0x13C байт (`operator new(0x13C)`). vtable:

| смещение | метод | контракт |
|----------|-------|----------|
| `+0x08` | `GetSize()` | возвращает количество данных в буфере |
| `+0x0C` | `Write(void* buf, size_t n)` | пишет n байт |
| `+0x10` | `Read(void* buf, size_t n)` | читает n байт, возвращает реально прочитанное |
| `+0x14` | `Clear(int flag)` | сбрасывает буфер |
| `+0x30` | (используется на DeleteTexture) | |

### Sync events (kernel objects)

- `GameOverlayRender_PaintCmdStream_{PID}_written-IPCWrapper` — gameoverlayui сигналит «кадр положен»; игра ждёт
- `GameOverlayRender_PaintCmdStream_{PID}_avail-IPCWrapper`   — игра сигналит «прочитал»; gameoverlayui ждёт
- `GameOverlayRender_PaintCmdStream_{PID}_mutex-IPCWrapper`   — взаимоисключение к буферу
- `SteamOverlayRunning_{AppID}-IPCWrapper`                    — глобальное «оверлей жив»
- `GameOverlay_InGameRenderingCompleted_{PID}`                — игра сигналит «кадр отрисован»

Аналогичные триплет (`written`/`avail`/`mutex`), вероятно, существует для
InputCmdStream (имена с суффиксом `_InputCmdStream_*`) — нужно подтвердить
при имплементации.

### Связанные функции

- `BOverlayNeedsPresent` (`0x10093840`) — чистит input stream если он
  переполнен (>256 байт), проверяет `byte_10134975` (главный switch
  «оверлей включён»).
- `M_check_overlay_toggle` (`0x10053150`) — обработчик hot-key (Shift+Tab) и
  ESC; пишет в InputStream 4 байта со значением `0`/`1`.
- `sub_100A18C0` — «render-overlay-in-Present»; хост-функция для обработки
  одного кадра, вызывается из всех Present-хуков.
- `sub_100A02F0` — «прочитать один кадр из paint stream», главный диспетчер
  опкодов (см. ниже).

---

## 3. Paint stream — формат кадра

Серия команд `[opcode:DWORD][payload:variable]`, начинается с `k_EBeginFrame`
и заканчивается `k_EEndFrame`. Если EndFrame не пришёл — лог
`"Left render loop without EndFrame!"`. Если после EndFrame в буфере
остались байты — лог `"Got EndFrame, but still have [%d] bytes remaining"`.

### Диспетчер опкодов

Функция: `sub_100A02F0`. Jump-table: `jpt_100A03AD` (`0x100A17F8`),
**34 кейса** (opcode 0x00..0x21).

| op   | имя                                  | размер payload   | примечания |
|------|--------------------------------------|------------------|------------|
| 0x00 | `k_EBeginFrame`                      | 8 байт           | 2 DWORD (вероятно width/height окна оверлея); сохраняются в `this[+8]/[+0xC]` |
| 0x01 | `k_ELoadTexture`                     | 32 + N байт      | см. структуру ниже; шлёт ack op=6 (12 байт) в InputStream |
| 0x02 | (default — `Unsupported`)            | —                | ловит неизвестные опкоды → лог |
| 0x03 | `k_EDrawTexturedRect`                | 52 байт          | см. структуру ниже |
| 0x04 | ?                                    | ?                | handler `0x100A0410` |
| 0x05 | ?                                    | ?                | handler `0x100A04D0` (работает с `unk_101244D8`) |
| 0x06 | ?                                    | ?                | handler `0x100A04DF` (работает с `unk_101244D8`) |
| 0x07 | `k_ESetCursor`                       | ?                | handler `0x100A10A7` |
| 0x08 | `k_EShowCursor`                      | ?                | handler `0x100A1213` |
| 0x09 | `k_ESetHotKey`                       | ?                | handler `0x100A127E` |
| 0x0A | enable-clear-on-every-frame          | ?                | handler `0x100A130D` (лог `"Enabling clearing on every frame"`) |
| 0x0B | `k_EDeleteTexture`                   | 4 байт           | см. структуру; шлёт ack op=9 (8 байт) в InputStream |
| 0x0C | ?                                    | ?                | короткий handler `0x100A0F7E` |
| 0x0D | ?                                    | ?                | handler `0x100A042D` (использует `dword_1012451C`) |
| 0x0E | `k_EIMECommand`                      | ?                | handler `0x100A1330` |
| 0x0F | `k_ECreateCustomCursor`              | ?                | handler `0x100A1103` (есть три ветки: custom1/2/3) |
| 0x10 | `k_EDeleteCursor`                    | ?                | handler `0x100A11C9` |
| 0x11 | `k_EDrawAndUpdateSharedTexture`      | 60 байт + per-tex SHM | handler `0x100A094A`; см. ниже |
| 0x12 | `byte_101245E4 = 1`                  | 0                | toggle bool (видимо show-cursor on) |
| 0x13 | `byte_101245E4 = 0`                  | 0                | toggle bool (видимо show-cursor off) |
| 0x14 | ?                                    | ?                | handler `0x100A04EE` |
| 0x15 | ?                                    | ?                | handler `0x100A04FD` |
| 0x16 | movie hot-key (recording toggle)     | ?                | handler `0x100A047F` (лог `"Detected Movie hot-key via %s"`) |
| 0x17 | `k_ESendTextToGame`                  | переменная       | handler `0x100A053C`; видимо `[len:DWORD][utf8 bytes]` |
| 0x18 | `byte_10134976 = 1`                  | 0                | |
| 0x19 | `byte_10124505 = 1`                  | 0                | |
| 0x1A | `byte_10124505 = 0`                  | 0                | |
| 0x1B | `byte_10124506 = 1`                  | 0                | |
| 0x1C | `byte_10124506 = 0`                  | 0                | |
| 0x1D | `k_EDrawChromePaintBufferRect`       | ?                | handler `0x100A0659` |
| 0x1E | `k_EDeleteChromePaintBuffer`         | ?                | handler `0x100A07FC` |
| 0x1F | `k_EOverlayForceDisplayScale on`     | ?                | handler `0x100A14A2` (push 1) |
| 0x20 | `k_EOverlayForceDisplayScale off`    | ?                | handler `0x100A1494` (push 0) |
| 0x21 | `k_EEndFrame`                        | 4 байт           | float — frame time, копируется в `this[+0xAC]` |

### Структура `k_ELoadTexture` (op=0x01)

```c
struct k_ELoadTexture_Header {  // 32 байта
    DWORD textureID;        // [+0x00]
    DWORD version_or_tag;   // [+0x04] — отправляется в InputStream ack
    DWORD bool_full_update; // [+0x08] — !=0 => full update, ==0 => partial
    DWORD pixelDataSize;    // [+0x0C] — число байт пикселей сразу после header
    DWORD width;            // [+0x10]
    DWORD height;           // [+0x14]
    DWORD x;                // [+0x18] — для partial update
    DWORD y;                // [+0x1C] — для partial update
};
// Сразу после header: pixelDataSize байт пикселей (RGBA/BGRA),
// pixelDataSize должен равняться width*height*4 — иначе DLL логирует
// "Texture size(%d) was != width(%u)*height(%u)*4, not loading"
```

После загрузки DLL шлёт ack в `g_SharedInputStream`:
```
[opcode=6:DWORD][textureID:DWORD][version_or_tag:DWORD] = 12 байт
```

### Структура `k_EDrawTexturedRect` (op=0x03)

```c
struct k_EDrawTexturedRect {  // 52 байта = 0x34
    int   x0, y0, x1, y1;             // [+0x00] координаты прямоугольника
    float u0, v0, u1, v1;             // [+0x10] UV
    float unknown_uk4;                // [+0x20]
    DWORD color_start;                // [+0x24] ARGB или RGBA
    DWORD color_end;                  // [+0x28]
    DWORD gradient_direction;         // [+0x2C]
    DWORD textureID;                  // [+0x30]
};
```

### Структура `k_EDeleteTexture` (op=0x0B)

```c
struct k_EDeleteTexture { DWORD textureID; };  // 4 байта
// Обязательный ack обратно: [opcode=9:DWORD][textureID:DWORD] = 8 байт в InputStream.
// Без этого ack'а gameoverlayui64 рано или поздно зависнет.
```

### `k_EDrawAndUpdateSharedTexture` (op=0x11)

Использует **отдельный per-texture shared memory** mapping:
- `GameOverlayRender_SharedTex_{PID}_{textureID}`
- `GameOverlayRender_SharedTexRead_{PID}_{textureID}`
- `GameOverlayRender_SharedTexWrite_{PID}_{textureID}`

Размер объекта-обёртки 0x13C — снова `CSharedMemStream`. Используется для
больших или часто-обновляемых текстур (Chrome paint buffers, видео).

### `k_EBeginFrame` / `k_EEndFrame`

`BeginFrame` (op=0x00): payload 8 байт, 2 DWORD (вероятно width/height
окна оверлея или frameId/time).

`EndFrame` (op=0x21): payload 4 байта, 1 float (frame time или scale).

---

## 4. Input stream — обратный канал

Производитель — мы (игра), консумер — gameoverlayui64. Тот же формат
`[opcode:DWORD][payload]`, но не все записи начинаются с opcode — некоторые
короткие сигналы в 4 байта это просто immediate value (например
`M_check_overlay_toggle` пишет `0` или `1` без отдельного opcode).

Подтверждённые опкоды и места записи внутри DLL:

| op (или value) | размер | источник                                     | назначение |
|----------------|--------|----------------------------------------------|------------|
| 0/1 (как value)| 4      | `M_check_overlay_toggle`                     | hot-key disable/enable overlay |
| 1 (как value)  | 4      | ESC handler в `M_check_overlay_toggle`       | request close overlay |
| **6**          | **12** | `sub_100A02F0` case 0x01 (LoadTexture)       | **ack k_ELoadTexture**: textureID + version |
| 8              | 8      | `sub_100A18C0 @ 0x100A2673`                  | ? frame-tick / size sync |
| **9**          | **8**  | `sub_100A02F0` case 0x0B (DeleteTexture)     | **ack k_EDeleteTexture**: textureID |
| 0x12           | 12     | `sub_100A18C0 @ 0x100A26CB`                  | ? cursor position (2 DWORD из `dword_10134D90/D94`) |
| 0x1E           | 6      | `sub_100A18C0 @ 0x100A1D8D`                  | ? Oculus/VR window flag |

Полный набор клавиатурных/мышиных опкодов сгруппирован в отдельных
функциях, каждая инкапсулирует один тип event'а (KeyDown/KeyUp,
MouseMove, MouseButton, MouseWheel, Focus, Resize). Реверсить по мере
необходимости:

- `sub_100A02A0`
- `sub_100A2ED0`
- `sub_100A2EF0`
- `sub_100A2F90`
- `sub_100A3020`
- `sub_100A3070`
- `sub_100A3230`

---

## 5. Реализационный план для GDI-игры

1. **Открыть paint stream**: `OpenFileMappingA` на
   `GameOverlayRender_PaintCmdStream_{PID}_mem-IPCWrapper`. Размер 16 МБ.
2. **Открыть события**: `OpenEvent` на `_written`, `_avail`, `_mutex`
   (с суффиксом `-IPCWrapper`). Плюс глобальное `SteamOverlayRunning_{AppID}`.
3. **Запустить рендер-процесс Steam'а**: `gameoverlayui64.exe -pid X
   -steampid Y -gameid Z` (как уже сделано в `steam-ipc-server.cpp`).
4. **Открыть input stream**: `OpenFileMappingA` на
   `GameOverlayRender_InputCmdStream_{PID}_mem-IPCWrapper` + соответствующие
   события (`_written`/`_avail`/`_mutex` для input).
5. **Цикл чтения paint stream**:
   - `WaitForSingleObject(written_event, ...)`
   - Войти в mutex
   - ReadFrame: `opcode → switch → парсить payload`
     - на `LoadTexture` (0x01) — создать DIB / закэшировать пиксели,
       **отправить ack op=6 в InputStream**
     - на `DrawTexturedRect` (0x03) — `AlphaBlend` соответствующего DIB
       в свой backbuffer
     - на `DeleteTexture` (0x0B) — освободить DIB,
       **отправить ack op=9 в InputStream**
     - на `BeginFrame` / `EndFrame` — управление кадровой границей
   - `SetEvent(avail_event)`
6. **Каждый кадр игры** → `BitBlt` свой backbuffer в окно (в `wnd_proc`,
   на `WM_PAINT` или после рендера игры).
7. **Ввод**: на `WM_MOUSEMOVE`/`WM_LBUTTONDOWN`/`WM_KEYDOWN`/etc. (когда
   оверлей активен по флагу `byte_10134975` или по событию `SteamOverlayRunning`)
   — формировать input команды и писать в InputStream.
8. **Игнорировать `IsOverlayEnabled()`** — он бесполезен в GDI-сценарии
   (см. п. 1).

---

## 6. Что осталось не доразобрано

- Точное имя shared memory для InputStream (видна была подготовка строки,
  но имя не извлечено в текущей сессии — почти наверняка
  `GameOverlayRender_InputCmdStream_{PID}` симметрично paint stream)
- Опкоды paint stream `0x04, 0x05, 0x06, 0x0C, 0x0D, 0x14, 0x15, 0x1D, 0x1E`
  — handler-функции просмотрены кратко, но имена/структуры не идентифицированы
- Полный набор input опкодов для конкретных событий ввода (KeyDown,
  MouseMove, MouseButton, MouseWheel, Focus) — нужно реверсить
  `sub_100A02A0..3230`
- Структура per-texture shared memory для `k_EDrawAndUpdateSharedTexture`
  (header текстуры в shared mem, sync через `_SharedTexRead_*`/`_SharedTexWrite_*`)
- Точная семантика байт-флагов: `byte_10134975` (главный enabled),
  `byte_10134976`, `byte_10124504`, `byte_10124505`, `byte_10124506`,
  `byte_101245E4`

---

## 7. Якорные функции и адреса (краткий справочник)

| символ                          | адрес        | роль |
|---------------------------------|--------------|------|
| `IsOverlayEnabled` (export)     | `0x100955F0` | возвращает `g_IsOverlayEnabled` |
| `g_IsOverlayEnabled`            | `0x10134974` | байт-флаг «отрендерил хотя бы один кадр» |
| `g_SharedPaintStream`           | `0x1013495C` | |
| `g_SharedInputStream`           | `0x10134958` | |
| `g_SharedScreenshotStream`      | `0x10134D98` | |
| `byte_10134975`                 | `0x10134975` | главный «оверлей включён» switch |
| `M_MakeCSharedMemStream`        | (см. xrefs)  | конструктор stream'а |
| `_DllMain@12` (init streams)    | `0x10093E40` | начало секции инициализации |
| `BOverlayNeedsPresent`          | `0x10093840` | проверка перед Present |
| `M_check_overlay_toggle`        | `0x10053150` | hot-key и ESC handler |
| `sub_100A02F0`                  | `0x100A02F0` | **frame reader** (диспетчер 34 опкодов) |
| `jpt_100A03AD` (jump-table)     | `0x100A17F8` | таблица handler'ов опкодов 0x00..0x21 |
| `sub_100A18C0`                  | `0x100A18C0` | render-overlay-in-Present (главный цикл) |
| `VulkanSteamOverlayPresent`     | (см. xrefs)  | один из callers `sub_100A18C0` |

---

*Документ основан на reverse-engineering сессии 2026-04-29.*
