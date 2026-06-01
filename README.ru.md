# steam_overlay

Готовый к встраиванию Steam-оверлей (FPS-счётчик, уведомления, Shift+Tab,
скриншоты, чат) для любого **Win32 / x86-32** приложения — включая игры
без Direct3D и OpenGL, в которых нет собственной интеграции со Steam.

🇬🇧 [README in English](README.md)

## Что это

Все туториалы по Steam-оверлею исходят из того, что у вашей игры есть D3D
или GL: вы даёте Steam указатель на swap chain, он рисует поверх. Эта
библиотека — для остальных. Чистый GDI, RPG Maker, кастомные 2D-движки —
всё что владеет обычным пиксельным буфером и копирует его в окно через
`BitBlt`.

Никаких хуков чужого процесса. Никакой подгрузки DLL в чужой процесс.
Только IPC с `GameOverlayRenderer.dll` (которую Steam и так подгружает в
любой процесс, инициализировавший Steamworks) по её собственному
протоколу через shared memory, плюс рендерер-заглушка на нашей стороне,
который превращает каждую команду рисования в копирование пикселей в ваш
буфер.

## Как это работает

`GameOverlayRenderer.dll` выдаёт поток команд рисования (загрузить
текстуру, нарисовать прямоугольник, задать область отсечения…). Обычно его
потребляет один из штатных рендереров под конкретный API
(`COverlayGLRenderer`, `CDirectDrawRenderer<>` и т.д.). Мы регистрируем
свой (`GDIFakeRenderer`), удовлетворяющий тому же vtable-контракту, и
переводим все команды в программное рисование в ваш буфер.

Файлы:

| Файл | Назначение |
|---|---|
| `SteamOverlay.*` | Публичный API: init / per-frame / shutdown. |
| `SteamLoader.*` | Динамическая загрузка `steam_api.dll`. Steam — **опциональная** runtime-зависимость: если DLL нет, `SteamOverlay_Init` просто вернёт `false`, без падений. |
| `DllResolver.*` | Резолвит все нужные RVA и глобалы внутри `GameOverlayRenderer.dll` по **байтовым сигнатурам** в рантайме — переживает обновления Steam. |
| `FakeRenderer.*` | Vtable нашего `GDIFakeRenderer`'а: `ScreenSize`, `GetOutputBounds`, `DrawRect`, `LoadTexture`, захват скриншота и т.д. |
| `GdiRender.*` | Программное рисование. Прямая альфа, модуляция цветом. |
| `IpcStreams.*` | Обёртки вокруг `CSharedMemStream` (paint / input / screenshot streams). |
| `Logger.*` | Логирование (совместимое с `rm_modloader::Logger`). |

Заметки по реверс-инжинирингу — в [`REVERSE_NOTES.md`](REVERSE_NOTES.md),
[`OVERLAY_PROTOCOL.md`](OVERLAY_PROTOCOL.md) и
[`PIDSTREAM_HANDSHAKE.md`](PIDSTREAM_HANDSHAKE.md).

## Сборка

Windows + MSVC, только 32-битная.

```cmd
:: из «x86 Native Tools»-терминала Visual Studio
cmake -B out -A Win32
cmake --build out --config Release
```

Steamworks SDK подтягивается автоматически через `FetchContent` из
[julianxhokaxhiu/SteamworksSDKCI](https://github.com/julianxhokaxhiu/SteamworksSDKCI).
Если хочется использовать локальный клон — положите его в `./SteamworksSDKCI/`.

В рантайме нужны запущенный Steam и доступная `steam_api.dll` (демка сама
копирует её рядом с exe).

## Использование

Весь публичный API — три функции:

```cpp
#include "SteamOverlay.hpp"

// один раз после CreateWindow + ShowWindow.
// appid опционален — передайте 0, если приложение определяет его как-то иначе
// (steam_appid.txt, переменные окружения, лаунчер).
SteamOverlay_Init(hwnd, /*appid*/ 480);

// каждый кадр, ПОСЛЕ того как отрисовали свою сцену в буфер.
// pixels — BGRA8. bottom_up=true если у вас в DIB biHeight положительный
// (нулевая строка = низ кадра).
SteamOverlay_RenderFrame(pixels, width, height, /*bottom_up*/ false);

// при выходе
SteamOverlay_Shutdown();
```

Минимальная Win32-демка (~180 строк) — [`steam-ipc-server/steam-ipc-server.cpp`](steam-ipc-server/steam-ipc-server.cpp).

Shift+Tab открывает оверлей, F12 делает скриншот. Приглашения друзей,
уведомления, FPS — всё от самого Steam, библиотека лишь даёт ему
поверхность для рисования.

## Ограничения

- **Только x86 / 32-bit Windows.** Vtable рендерера-заглушки использует
  `__thiscall`-thunk'и, не портированные на x64.
- **Программное рисование.** Каждая команда — это CPU memcpy/blend в ваш
  буфер. Норм для оверлея поверх 2D-игры; для GPU-игры используйте
  официальную D3D/GL-интеграцию.
- **Reverse-engineered.** Сигнатуры рассчитаны на `GameOverlayRenderer.dll`
  билд `2026-05-28` и несколько более старых билдов. Очередное обновление
  Steam может сломать какую-то из них — все они откомментированы и легко
  обновляются.
- **Нет UI трансляции / Game Recording.** «Пригласить на трансляцию»
  гейтится на бэкенде Valve по AppID — пункт не появится, каким бы
  идеальным ни был оверлей, пока ваш AppID не зарегистрирован как
  поддерживающий трансляцию.

## Дисклеймер

Библиотека использует reverse-engineered IPC-контракт с
`GameOverlayRenderer.dll`. Никакого отношения к Valve не имеет, ими не
поддерживается. Не модифицирует бинарники Steam, не подгружается в чужие
процессы, не обходит DRM. Реверс делался строго ради совместимости.

Используйте на свой страх — обновление Steam может сломать всё в любой
момент.

## Лицензия

[MIT](LICENSE).
