
add_executable (steam-ipc-server
    "steam-ipc-server.cpp"
    "steam-ipc-server.h"
    "dll_resolver.cpp"
    "dll_resolver.h"
    "fake_renderer.cpp"
    "fake_renderer.h"
    "gdi_render.cpp"
    "gdi_render.h"
    "ipc_streams.cpp"
    "ipc_streams.h"
)

add_executable (steam-ipc-server-paintreader "steam-ipc-server-paintreader.cpp")
# Старый passive paint-reader подход — сохранён как отдельный target для
# справки. Чтобы собрать его, добавь в активные targets вручную.
# add_executable (steam-ipc-server-paintreader "steam-ipc-server-paintreader.cpp" "steam-ipc-server.h")
# target_link_libraries(steam-ipc-server-paintreader PRIVATE ${STEAMWORKS_LIBRARY})

if (CMAKE_VERSION VERSION_GREATER 3.12)
  set_property(TARGET steam-ipc-server PROPERTY CXX_STANDARD 20)
  set_property(TARGET steam-ipc-server-paintreader PROPERTY CXX_STANDARD 20)
endif()

target_link_libraries(steam-ipc-server PRIVATE ${STEAMWORKS_LIBRARY})
target_link_libraries(steam-ipc-server-paintreader PRIVATE ${STEAMWORKS_LIBRARY})

add_custom_command(TARGET ${PROJECT_NAME} POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        # Откуда брать DLL (проверьте путь!)
        "${STEAMWORKS_ROOT}/redistributable_bin/steam_api.dll"
        # Куда копировать (рядом с собранным .exe)
        $<TARGET_FILE_DIR:${PROJECT_NAME}>
)