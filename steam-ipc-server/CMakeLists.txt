# Library: steam_overlay
# Реализация overlay-attachment'а к произвольному Win32-окну. Все internal
# модули (dll_resolver, fake_renderer, gdi_render, ipc_streams) скрыты —
# наружу торчит только steam_overlay.h.
#
# steam_api.dll загружается динамически (steam_loader.cpp) — host-app не
# обязан иметь steam_api.lib линкованным, и steam_api.dll может вообще
# отсутствовать (тогда SteamOverlay_Init вернёт false, но процесс не
# упадёт). Steam SDK headers нужны только для определения интерфейсов
# (ISteamFriends, ISteamScreenshots) — это include-only зависимость.
add_library(steam_overlay STATIC
    "steam_overlay.h"
    "steam_overlay.cpp"
    "steam-ipc-server.h"

    "dll_resolver.cpp"
    "dll_resolver.h"
    "fake_renderer.cpp"
    "fake_renderer.h"
    "gdi_render.cpp"
    "gdi_render.h"
    "ipc_streams.cpp"
    "ipc_streams.h"
    "steam_loader.cpp"
    "steam_loader.h"
)
set_property(TARGET steam_overlay PROPERTY CXX_STANDARD 20)
target_include_directories(steam_overlay PUBLIC "${CMAKE_CURRENT_LIST_DIR}")

# Demo: steam-ipc-server.exe — минимальное Win32-окно + main loop,
# использующий public API библиотеки.
add_executable(steam-ipc-server "steam-ipc-server.cpp")
set_property(TARGET steam-ipc-server PROPERTY CXX_STANDARD 20)
target_link_libraries(steam-ipc-server PRIVATE steam_overlay)

# Старый passive paint-reader — оставлен как отдельный target для справки.
add_executable(steam-ipc-server-paintreader "steam-ipc-server-paintreader.cpp")
set_property(TARGET steam-ipc-server-paintreader PROPERTY CXX_STANDARD 20)
target_link_libraries(steam-ipc-server-paintreader PRIVATE ${STEAMWORKS_LIBRARY})

# Копируем steam_api.dll рядом с собранным демо-exe чтобы оно стартовало.
add_custom_command(TARGET steam-ipc-server POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${STEAMWORKS_ROOT}/redistributable_bin/steam_api.dll"
        $<TARGET_FILE_DIR:steam-ipc-server>
)
