
add_executable (steam-ipc-server "steam-ipc-server.cpp" "steam-ipc-server.h")

if (CMAKE_VERSION VERSION_GREATER 3.12)
  set_property(TARGET steam-ipc-server PROPERTY CXX_STANDARD 20)
endif()

target_link_libraries(steam-ipc-server PRIVATE ${STEAMWORKS_LIBRARY})

add_custom_command(TARGET ${PROJECT_NAME} POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        # Откуда брать DLL (проверьте путь!)
        "${STEAMWORKS_ROOT}/redistributable_bin/steam_api.dll"
        # Куда копировать (рядом с собранным .exe)
        $<TARGET_FILE_DIR:${PROJECT_NAME}>
)