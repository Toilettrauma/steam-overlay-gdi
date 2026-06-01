cmake_minimum_required (VERSION 3.15)

if (CMAKE_TOOLCHAIN_FILE MATCHES "vcpkg.cmake")
	message(STATUS "Using vcpkg: ${CMAKE_TOOLCHAIN_FILE}")
	include(${CMAKE_TOOLCHAIN_FILE})
endif()

if (POLICY CMP0141)
  cmake_policy(SET CMP0141 NEW)
  set(CMAKE_MSVC_DEBUG_INFORMATION_FORMAT "$<IF:$<AND:$<C_COMPILER_ID:MSVC>,$<CXX_COMPILER_ID:MSVC>>,$<$<CONFIG:Debug,RelWithDebInfo>:EditAndContinue>,$<$<CONFIG:Debug,RelWithDebInfo>:ProgramDatabase>>")
endif()

project ("steam-ipc-server")

# Steamworks SDK: нужен ТОЛЬКО для (а) хедеров — но они уже зашиты в
# steam-ipc-server/Steam/, и (б) для demo-exe, который при старте требует
# steam_api.dll рядом. Если папка SteamworksSDKCI/ присутствует локально —
# используем её. Иначе тянем через FetchContent.
set(STEAMWORKS_ROOT "${CMAKE_CURRENT_LIST_DIR}/SteamworksSDKCI/steamworks_sdk")
if (NOT EXISTS "${STEAMWORKS_ROOT}/redistributable_bin/steam_api.dll")
    include(FetchContent)
    FetchContent_Declare(
        steamworks_sdk
        GIT_REPOSITORY https://github.com/julianxhokaxhiu/SteamworksSDKCI.git
        GIT_TAG        master
    )
    FetchContent_MakeAvailable(steamworks_sdk)
    set(STEAMWORKS_ROOT "${steamworks_sdk_SOURCE_DIR}/steamworks_sdk")
endif()

add_subdirectory ("steam-ipc-server")
