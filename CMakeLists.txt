cmake_minimum_required (VERSION 3.15)

if (CMAKE_TOOLCHAIN_FILE MATCHES "vcpkg.cmake")
	message(STATUS "Using vcpkg: ${CMAKE_TOOLCHAIN_FILE}")
	include(${CMAKE_TOOLCHAIN_FILE})
endif()

if (POLICY CMP0141)
  cmake_policy(SET CMP0141 NEW)
  set(CMAKE_MSVC_DEBUG_INFORMATION_FORMAT "$<IF:$<AND:$<C_COMPILER_ID:MSVC>,$<CXX_COMPILER_ID:MSVC>>,$<$<CONFIG:Debug,RelWithDebInfo>:EditAndContinue>,$<$<CONFIG:Debug,RelWithDebInfo>:ProgramDatabase>>")
endif()

#include(FetchContent)

#FetchContent_Declare(
#    steamworks_sdk
#    GIT_REPOSITORY https://github.com/julianxhokaxhiu/SteamworksSDKCI.git
#    GIT_TAG master
#    SOURCE_DIR ${CMAKE_BINARY_DIR}/_deps/steamworks_sdk-src/SteamworksSDK
#)

## Скачиваем файлы, но НЕ вызываем add_subdirectory
#FetchContent_GetProperties(steamworks_sdk)
#if(NOT steamworks_sdk_POPULATED)
#    FetchContent_Populate(steamworks_sdk)
#endif()

project ("steam-ipc-server")

set(STEAMWORKS_ROOT "${CMAKE_CURRENT_LIST_DIR}/SteamworksSDKCI/steamworks_sdk")
set(STEAMWORKS_LIBRARY "${STEAMWORKS_ROOT}/redistributable_bin/steam_api.lib")

add_subdirectory ("steam-ipc-server")
