# Steam Overlay — reverse engineering notes

Сводка реверса двух DLL'ок Steam-overlay'я:
- **`GameOverlayRenderer.dll`** (32-bit, инжектится в игру) — reader paint stream'а, **рендерящая сторона**.
- **`gameoverlayui.dll`** (64-bit, в `gameoverlayui64.exe`) — writer paint stream'а, **UI-сторона** (vgui + CEF).

См. также: [`OVERLAY_PROTOCOL.md`](OVERLAY_PROTOCOL.md) (старый handbook 32-bit reader'а), [`PIDSTREAM_HANDSHAKE.md`](PIDSTREAM_HANDSHAKE.md) (singleton spawn-канал).

---

## 1. Архитектура (полная)

```
                ┌─────────────────────────────────────────────┐
                │  steam.exe                                  │
                │  ├─ CSteamEngine::CheckForOverlayInstances  │
                │  │   читает GameOverlayRender_PIDStream     │
                │  │   → CreateProcess(gameoverlayui64.exe)   │
                │  └─ steamwebhelper.exe (CEF host)           │
                └────────────┬────────────────────────────────┘
                             │ SteamPipe (named pipe RPC)
                             │   CMsgBrowser{Create,Ready,...}
                             ▼
   ┌──────────────────────────────────────────────────────────┐
   │  gameoverlayui64.exe (тонкий loader → gameoverlayui.dll) │
   │  ├─ WinAppMain → sub_1800B5EF0 (real main)               │
   │  │   ├─ Init: ClientAPI_Init → BasePanel ctor            │
   │  │   │   ├─ AddPage("MainMenu"/"QuickAccess"/...)        │
   │  │   │   └─ register CCallbacks (GameOverlayActivate-,   │
   │  │   │       OverlayState-, OverlaySettings-)            │
   │  │   ├─ IPC connect: PaintCmdStream/InputEventStream     │
   │  │   └─ Tick loop: BasePanel.RunFrame → vgui paint       │
   │  └─ writer-side: sub_1800B8220 пишет в PaintCmdStream    │
   └──────────────────────────┬───────────────────────────────┘
                              │ shared memory ring buffers
                              │   PaintCmdStream_<PID> (16 МБ)
                              │   InputEventStream_<PID> (1 МБ)
                              ▼
   ┌──────────────────────────────────────────────────────────┐
   │  Игра (наш steam-ipc-server.exe)                         │
   │  └─ GameOverlayRenderer.dll (loaded by SteamAPI_Init)    │
   │      └─ M_ProcessPaintStream (sub_100A02F0):             │
   │          while (Read(opcode)):                           │
   │              switch(opcode):                             │
   │                  case 0  → device_ctx.vtable[?].setup    │
   │                  case 1  → device_ctx.vtable[4].LoadTex  │
   │                  case 3  → device_ctx.vtable[?].DrawRect │
   │                  case 4  → forward + EXIT loop ⭐         │
   │                  case 11 → device_ctx.vtable[12].DelTex  │
   └──────────────────────────────────────────────────────────┘
```

---

## 2. Обновлённая opcode-таблица paint stream

В **этой версии Steam** `0x21` (старый EndFrame) **не пишется gameoverlayui'шным writer'ом** — поиск immediate `33` в коде DLL даёт 0 совпадений. Вместо этого **`0x04`** замыкает каждый кадр.

`gameoverlayui.dll!sub_1800B8220` (writer) пишет за один кадр:

| Шаг | opcode | размер | условие | смысл |
|-----|--------|--------|---------|-------|
| 1 | **`0x00`** | 12 байт | всегда | BeginFrame + uint64 frame_counter |
| 2 | `0x0D` | 4 | `[r14+258h]` | screenshot trigger |
| 3 | `0x1F` или `0x20` | 4 | `[r14+259h]` | OverlayScale Off/On |
| 4 | `0x18` | 4 | timestamp условие | FPS/timestamp |
| 5 | (forward screenshot data) | N | если есть | ScreenshotStream → PaintStream |
| 6 | **`0x04`** | 4 | всегда | **EndFrame** ⭐ |

Между BeginFrame и EndFrame могут быть UI-команды (LoadTexture/DrawTexturedRect/...) **только когда CEF browser активен**. В нашем сетапе их нет → лишь heartbeat: BeginFrame + (optional 0x05/0x07/0x09) + EndFrame.

Reader-side dispatcher выходит из loop'а по проверке **`if (var_28 == 4) → exit`** в loop-tail (`def_100A135E` @ `0x100A14DC`), независимо от того что делает case 4 в jump-table.

---

## 3. Полная opcode-таблица InputStream

Реверс `gameoverlayui.dll!sub_1800D1470` (= `ProcessInputEvents`, 4368 байт) — switch по 29 кейсам.

Один ввод = `[uint32 opcode][optional fixed payload]`:

| op | payload | действие в gameoverlayui |
|----|---------|--------------------------|
| **0** | 0 | **«Overlay Enable Received»** → BasePanel→Activator(`sub_1800ABAB0`/`sub_1800ABAC0`) ⭐ |
| **1** | 0 | «Overlay Disable» → BasePanel→Deactivate |
| 2 | 32 | surface vtable |
| 3 | 4 | `ivgui.vtable[0x538].vtable[0x48](u32)` |
| 4, 5 | — | no-op |
| 6 | 8 | resize (2 ints) |
| 7 | 16 | BasePanel.sub_1800AD440(u64) |
| 8 | 4 | panel singleton vtable[0] |
| 9 | 4 | ivgui.vtable[0x58] |
| 10 | 0 | ivgui.vtable[0x60] |
| **11** | **608** | IInputInternal.vtable[8] (полное input event) |
| **12** | **13672** | IInputInternal.vtable[0x1D8] (frame snapshot) |
| 13 | 0 | BasePanel.sub_1800ACF20 |
| 14 | 256 | IInputInternal.vtable[0x10] |
| 18 | 8 | sub_180191F00.vtable[0x80] |
| 19 | 0 | ivgui.vtable[0x50] |
| 21 | 8 | ivgui.vtable[0x98] |
| 22 | 20 | ivgui.vtable[0xA0] (mouse?) |
| 27 | 8 | ivgui.vtable[0x40] |

**Sender-side контракт «открой overlay» (= то что шлёт `M_check_overlay_toggle` в 32-bit DLL при Shift+Tab):**

```cpp
uint32_t op = 0;          // 0 = open, 1 = close
RingWrite(g_InputStream, &op, 4);
SetEvent(InputEventStream_written-IPCWrapper);  // RingWrite сам сигналит
```

---

## 4. Активация overlay — handler chain

В `gameoverlayui.dll` все три точки активации сходятся в **`sub_1800ABAC0`** (Activator, offset `0xBAC0`):

```cpp
sub_1800ABAC0(panel, mode=1, r8=1):
    1. IClientVR.vtable[0x50](this) → если true → return  (VR overlay gate)
    2. webframe.SetActive(mode==1)
    3. if [panel+0x1D0] != 0 → return  (уже активен)
    4. IClient.vtable[0x1A0](byte[+240], 1, &m_GameID)  — notify
    5. fadeStartTime = MSTime + 250ms → [panel+0x238]
    6. ★ [panel+0x1D0] = mode  ← STATE FIELD SET
    7. surface.Activate(true)
    8. SteamUser.vtable[0x170](1, 10) → [panel+0x1D4]  (voice)
    9. sub_1800AFAE0().vtable[0x600](pid, appID, state!=0, 0)
    10. KeyValues "OverlayShown" → panel.PostMessage
    11. webframe.Show()
```

Три точки вызова Activator'а:
1. **InputStream opcode=0** → `ProcessInputEvents` case 0 → `sub_1800AB8A0().sub_1800ABAB0(dl=1)` → Activator. Не фильтрует. ⭐
2. **Steam callback `GameOverlayActivateRequested_t`** (id=`0xF6951` internal) → `sub_1800AC0D0` handler.
3. **Steam callback `OverlayState_t`** (id=`0xF90C7` internal) → `sub_1800AC9B0` handler. **Фильтрует по `m_GameID`**.

Internal callback IDs (НЕ публичные SteamAPI 367/k_iSteamFriendsCallbacks):
- `GameOverlayActivateRequested_t = 0xF6951`
- `OverlayState_t = 0xF90C7`
- `OverlaySettingsChanged_t = 0xF90C8`
- `OnConfigUpdated = 0xFDE8B`

Регистрация callback'ов через `sub_1800AE430(cb, id)` → std::map в callback dispatcher (`sub_1800AE850`). Без фильтра по PID/gameID — **filtering на стороне sender'а** (steam.exe).

---

## 5. CSharedMemStream — внутренности

Класс из 32-bit DLL: размер `0x13C` байт, vtable `g_CSharedMemStream_vtable @ 0x100FD678` с **7 методами**:

| idx | 32-bit byte | 64-bit byte | имя | что делает |
|-----|-------------|-------------|-----|------------|
| 0 | `+0x00` | `+0x00` | `dtor` | деструктор |
| 1 | `+0x04` | `+0x08` | **`GetLocalPending`** | `[+0x138] - [+0x134] + shared_hdr.bytes_avail` ⚠ |
| 2 | `+0x08` | `+0x10` | `GetSpaceAvail` | `m_size - shared_hdr.bytes_avail` |
| 3 | `+0x0C` | `+0x18` | **`Put(src, size)`** | producer-side write |
| 4 | `+0x10` | `+0x20` | **`Read(dst, size)`** | consumer-side read |
| 5 | `+0x14` | `+0x28` | `LockedDiscard(N)` | acquire mutex + reset shared header + reset local counters (N=0 unconditional, N=expected size with check) |
| 6 | `+0x18` | `+0x30` | `WaitForData(timeout, ?)` | loop: GetLocalPending → if 0 wait on _written event |

### Layout (0x13C bytes)

```
+0x000  vtable (= g_CSharedMemStream_vtable)
+0x004  m_szName[0x100]
+0x104  m_pMutex      (kernel mutex wrapper class)
+0x108  m_hFileMapping (HANDLE)
+0x10C  m_hWrittenEvent (kernel event wrapper)
+0x110  m_hAvailEvent
+0x114  m_size        (capacity)
+0x118  m_size_dup    (?)
+0x11C  m_msTimeout
+0x120  m_pSharedData (= m_pSharedBase + 0x10) cached
+0x124  m_pSharedBase (MapViewOfFile result)
+0x128  m_bInitialized
+0x129  m_bMemLocked  (Put-Lock state)
+0x12A  m_bIsCreator
+0x12B  m_bClearOnFetch
+0x12C  m_bDestroyed
+0x130  m_pLocalBuffer (malloc'd, NOT shared) — staging cache
+0x134  m_localReadOffset
+0x138  m_localWriteOffset
+0x13C  end
```

### SharedHeader (16 bytes at `m_pSharedBase[0..0x10]`)

```c
struct SharedHeader {
    volatile uint32_t read_pos;     // +0x00 — consumer cursor
    volatile uint32_t write_pos;    // +0x04 — producer cursor
    uint32_t          buffer_size;  // +0x08 — capacity
    volatile LONG     bytes_avail;  // +0x0C — atomic counter
};
// Data: m_pSharedBase[0x10 .. 0x10+capacity]
```

### Named objects per stream (suffix `-IPCWrapper`)

```
<base>_mem-IPCWrapper      = file mapping
<base>_mutex-IPCWrapper    = mutex
<base>_written-IPCWrapper  = producer→consumer event
<base>_avail-IPCWrapper    = consumer→producer event
```

### Поведение Put (нормальный режим, `m_bMemLocked == 0`)

```
1. Lock mutex (timeout)
2. wait until shared.bytes_avail + size <= capacity (= space available)
3. memcpy → shared_data + shared.write_pos  (с wrap-around)
4. shared.write_pos += size  (with wrap)
5. shared.bytes_avail += size  (atomic add)
6. SetEvent(_written)
7. Unlock mutex
```

`[+0x134]/[+0x138]` **не трогает** в нормальном Put. Они для locked-mode batched writes (`CSharedMemStreamLockedMemory` class).

### Поведение `LockedDiscard` (vtable[5])

```
1. mutex.Wait(INFINITE)
2. if N != 0: verify shared.bytes_avail - localRead + localWrite == N, else fail
3. Reset:
   shared.read_pos = 0
   shared.write_pos = 0
   shared.bytes_avail = 0
   m_localReadOffset = 0
   m_localWriteOffset = 0
4. SetEvent(_avail)
5. Unlock mutex
```

Это и есть **«Clear»** — полный сброс состояния канала. Вызывается из `BRunFrame` warning-пути.

---

## 6. M_ProcessPaintStream (`sub_100A02F0`) — двухуровневый dispatcher

```c
M_ProcessPaintStream(this=device_context, paint_stream):
    while (paint_stream.Read(&opcode, 4) == 4):
        if device_context->byte[+0x72] == 0:
            // First switch (jpt_100A0386, byte-LUT через byte_100A17D8)
            // cases {1, 3, 11, 12, 17, 29}: frame-start setup
            //   device_context->byte[+0x72] = 1
            //   device_context->vtable[1]()        // ← idx 1 (4 bytes offset / 8 in 64bit)
            //   device_context->vtable[9]()        // ← idx 9 (0x24/4 = idx 9)
        
        // Second switch (jpt_100A03AD, raw opcode):
        switch (opcode):
            case 0:  /* BeginFrame */
                Read(&counter, 8);
                device_context->frame_counter = counter;
                if !var_E:
                    secondary_stream.Put(&opcode, 4);
                    secondary_stream.Put(&counter, 8);
                break;
            case 1:  /* LoadTexture */ ... see §7
            case 3:  /* DrawTexturedRect */ ... see §7
            case 4:  /* EndFrame relay */
                if !var_E:
                    secondary_stream.Put(&opcode_value, 4);  // [device_context+0x6C]
                break;
            case 7:  /* SetCursor */ ... 2 bytes payload
            case 8:  /* ShowCursor */ ... 1 byte
            case 9:  /* SetHotKey */ ... 49 bytes
            case 10: /* EnableClearOnEveryFrame */
                device_context->byte[+0x73] = 1;
                Log("Enabling clearing on every frame");
                break;
            case 11: /* DeleteTexture */ ... see §7
            case 12: /* ScreenshotComplete */ ... see §7
            ...
        
        // Default loop tail (def_100A135E @ 0x100A14DC):
        if (opcode == 4):
            return  // ⭐ EXIT dispatcher loop
        // else: loop back to read next opcode
```

---

## 7. device_context::vtable — методы что должна реализовать рендерящая сторона

В 32-bit DLL это `[device_context]` → vtable. Indexes (each 4 bytes in 32-bit, 8 in 64-bit):

| 32-bit byte | 64-bit byte | idx | вызывается из | назначение |
|-------------|-------------|-----|---------------|------------|
| `[+0x04]` | `[+0x08]` | 1 | frame-start setup (cases 1,3,11,12,17,29) | begin-frame (vtable[4] in 32-bit) |
| `[+0x10]` | `[+0x20]` | 4 | case 0 BeginFrame post-call (`call [eax+24h]` after frame setup) | wait — that was vtable[9] |

Hmm, я ошибся. Пересчитаю index'ы:

- 32-bit `[eax+0x10]` = byte 0x10 = idx 4
- 32-bit `[eax+0x24]` = byte 0x24 = idx 9
- 32-bit `[eax+0x30]` = byte 0x30 = idx 12
- 32-bit `[eax+0x34]` = byte 0x34 = idx 13

### Полная карта вызовов device_context.vtable:

| 32-bit byte | idx | вызов | контекст |
|-------------|-----|-------|----------|
| `[eax+4]` | 1 | `device_context->vtable[1]()` | frame-start setup (cases 1,3,11,12,17,29) |
| `[eax+0x10]` | **4** | `device_context->vtable[4](textureID, isPartial, x, ?, w, h, size, pixelBuf, format, stride, &outOwns)` | **case 1 LoadTexture** ⭐ |
| `[eax+0x18]` | 6 | `device_context->vtable[6](color_start, color_end, ...)` | **case 17 SharedTex** (DrawAndUpdateSharedTex) |
| `[eax+0x20]` | 8 | `device_context->vtable[8](...lots of args)` | case 17 alt path |
| `[eax+0x24]` | **9** | `device_context->vtable[9]()` | post-frame-setup (cases 1,3,11,12,17,29) |
| `[eax+0x30]` | **12** | `device_context->vtable[12](textureID)` | **case 11 DeleteTexture** |
| `[eax+0x34]` | **13** | `device_context->vtable[13]()` | **case 12 (op 0x0C)**, after that sends ack 0x0A to InputStream |
| `[eax+0x0C]` | 3 | `device_context->vtable[3](...)` | **case 3 DrawTexturedRect** ⭐ — 13 args incl floats |

### Поля device_context, которые dispatcher читает/пишет

| 32-bit offset | поле | смысл |
|---------------|------|-------|
| `[+0x00]` | vtable | наш vtable |
| `[+0x08]/[+0x0C]` | frame_counter | uint64, set от BeginFrame payload |
| `[+0x6C]` | secondary_stream (CSharedMemStream*) | замена-channel для replay |
| `[+0x72]` | bool | first-frame flag (set 1 в frame-start) |
| `[+0x73]` | bool | enable_clear_on_every_frame |
| `[+0x90]` | sub-object | используется в case 17 (SharedTex) |
| `[+0x98]` | sub-object | SharedTex storage |
| `[+0xAC]` | float | frametime (set от case 33 op 0x21 — у нас не приходит) |

---

## 8. Почему наш paint-stream-reader дошёл до dead-end'а

В нашем процессе нет Present-хука → `M_ProcessPaintStream` сам не вызывается DLL'кой. Мы делаем passive consumer (читаем shared memory в обход dispatcher'а). Это работает для дампа опкодов, но:

1. **Producer (gameoverlayui) пишет только heartbeat** — `BeginFrame + EndFrame`, без UI-команд. Причина: **в webframe нет CEF browser'ов**, потому что **steamwebhelper не подключён к нашему PID** через SteamPipe.
2. **Warning'и `Game claims to have rendered, but render stream is not empty`** идут постоянно. Источник: `BRunFrame` (sub_1800B7810) проверяет `vtable[1] = GetLocalPending`. Нам не очевидно как именно эта функция работает в 64-bit с layout'ом 0x160 (в 32-bit она была 0x13C). Мутекс уменьшил clear-cycle, но warning'и остались.
3. Активация (`InputStream opcode=0`) **доходит** до `Activator(sub_1800ABAC0)` и должна ставить `[panel+0x1D0]=1`. Но без CEF webframe всё равно ничего не рендерит.

**Главный блокер**: steamwebhelper-side handshake (CEF browser create через SteamPipe) — это steam.exe должен инициировать, и у него фильтр по «настоящая ли игра запустилась через library/shortcut». Наш PID он не обрабатывает.

---

## 9. Следующий план — реализуем «свой» device_context

Вместо passive paint-reader'а — **сами вызываем `M_ProcessPaintStream`** из нашего event loop, передавая ему **наш фейковый device_context** с vtable'ом, реализующим методы через GDI:

```cpp
// Наш device_context с vtable'ом, который dispatcher будет дёргать
struct GDIRenderDevice {
    void** vtable;          // +0x00 — указывает на g_OurVtable
    char   _gap1[8];        // +0x08-0x0F
    uint32_t frame_lo, frame_hi; // +0x08, +0x0C — counter set by case 0 (нет, +8/+C это уже после vtable+gap)
    char   _gap2[0x60-0x10]; // ... до +0x6C
    void*  secondary_stream; // +0x6C — = nullptr (no recording)
    char   _gap3[0x72-0x70];
    uint8_t flag_72;        // +0x72
    uint8_t flag_73;        // +0x73 (enableClearEveryFrame)
    char   _gap4[0xAC-0x74];
    float  frametime;       // +0xAC
    char   _gap5[0x100-0xB0];
};

// vtable со слотами для всех вызываемых dispatcher'ом методов
struct GDIRenderVtable {
    void* dtor;             // [0x00]
    void  (*v1_BeginFrameStart)(GDIRenderDevice*);               // [0x04]
    void* v2;
    void  (*v3_DrawTexturedRect)(GDIRenderDevice*, /*13 args*/); // [0x0C]
    void  (*v4_LoadTexture)(GDIRenderDevice*, uint32_t, int, int, int, int, int, uint32_t, const void*, int, int, bool*); // [0x10]
    void* v5;
    void  (*v6_DrawSharedTex)(GDIRenderDevice*, /*args*/);       // [0x18]
    void* v7;
    void  (*v8_DrawSharedTexAlt)(GDIRenderDevice*, /*args*/);    // [0x20]
    void  (*v9_PostFrameSetup)(GDIRenderDevice*);                // [0x24]
    void* v10;
    void* v11;
    void  (*v12_DeleteTexture)(GDIRenderDevice*, uint32_t);      // [0x30]
    void  (*v13_ScreenshotComplete)(GDIRenderDevice*);           // [0x34]
};
```

В main loop:
```cpp
GDIRenderDevice dev{};
dev.vtable = (void**)&g_OurVtable;
// ... 

while (running) {
    // Вместо парсинга самого — даём dispatcher'у работать.
    // Ему нужны: this=&dev, arg=paint_stream_pointer.
    auto M_ProcessPaintStream = (void(__thiscall*)(GDIRenderDevice*, CSharedMemStream*))
        ((BYTE*)hRenderer + 0xA02F0);
    auto g_SharedPaintStream = *(CSharedMemStream**)((BYTE*)hRenderer + 0x13495C);
    
    M_ProcessPaintStream(&dev, g_SharedPaintStream);
    
    // dispatcher уже дёрнул vtable[4]/vtable[3]/vtable[12] для нас,
    // мы реализовали через GDI BitBlt
}
```

**Преимущества**:
- Не дублируем парсер опкодов, не следим за размерами payload'ов.
- DLL сама правильно сигналит RenderCompleted (внутри dispatcher'а или в Present-хук'ах — нужно проверить).
- При обновлении Steam-клиента опкоды могут поменяться — dispatcher всё равно работает.

**Риски**:
- DLL может ожидать вызов из строго определённого треда (Present thread), а у нас GDI message loop.
- vtable нужно реализовать аккуратно — wrong calling convention/arg count → crash.
- Need to check что `g_SharedPaintStream` глобал правильно инициализирован (он должен быть после DllMain, но без активного Present-хука может быть NULL).

См. файл `steam-ipc-server.cpp` (новый) для имплементации.
Старый passive-reader сохранён как `steam-ipc-server-paintreader.cpp`.
