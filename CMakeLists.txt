cmake_minimum_required(VERSION 3.28)
if(CMAKE_HOST_WIN32)
  set(CMAKE_CXX_LINK_EXECUTABLE
    "<CMAKE_CXX_COMPILER> <FLAGS> <CMAKE_CXX_LINK_FLAGS> <LINK_FLAGS> <OBJECTS> -o <TARGET> <LINK_LIBRARIES>")
endif()
project(WinClipboardX LANGUAGES CXX)

option(WINCLIPBOARDX_ENABLE_TESTS "Build WinClipboardX unit tests" ON)
option(WINCLIPBOARDX_GROUP_RELEASE_SOURCES "Batch small, stable sources in the release preset" OFF)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(WIN32)
  set(WINCLIPBOARDX_CMD_WRAPPER_SOURCE "${CMAKE_CURRENT_SOURCE_DIR}/tools/cmd_no_autorun.cpp")
  set(WINCLIPBOARDX_CMD_WRAPPER_DIR "${CMAKE_CURRENT_SOURCE_DIR}/out/tools")
  set(WINCLIPBOARDX_CMD_WRAPPER_EXE "${WINCLIPBOARDX_CMD_WRAPPER_DIR}/cmd_no_autorun.exe")

  if(EXISTS "${WINCLIPBOARDX_CMD_WRAPPER_SOURCE}")
    file(MAKE_DIRECTORY "${WINCLIPBOARDX_CMD_WRAPPER_DIR}")
    if(NOT EXISTS "${WINCLIPBOARDX_CMD_WRAPPER_EXE}" OR
       "${WINCLIPBOARDX_CMD_WRAPPER_SOURCE}" IS_NEWER_THAN "${WINCLIPBOARDX_CMD_WRAPPER_EXE}")
      execute_process(
        COMMAND "${CMAKE_CXX_COMPILER}" -std=c++17 "${WINCLIPBOARDX_CMD_WRAPPER_SOURCE}" -o "${WINCLIPBOARDX_CMD_WRAPPER_EXE}"
        RESULT_VARIABLE WINCLIPBOARDX_CMD_WRAPPER_RESULT
        OUTPUT_VARIABLE WINCLIPBOARDX_CMD_WRAPPER_STDOUT
        ERROR_VARIABLE WINCLIPBOARDX_CMD_WRAPPER_STDERR
      )
      if(NOT WINCLIPBOARDX_CMD_WRAPPER_RESULT EQUAL 0)
        message(FATAL_ERROR
          "Failed to compile cmd_no_autorun.exe (${WINCLIPBOARDX_CMD_WRAPPER_RESULT})\n"
          "stdout:\n${WINCLIPBOARDX_CMD_WRAPPER_STDOUT}\n"
          "stderr:\n${WINCLIPBOARDX_CMD_WRAPPER_STDERR}")
      endif()
    endif()

    set(ENV{COMSPEC} "${WINCLIPBOARDX_CMD_WRAPPER_EXE}")
  endif()
endif()

include(FetchContent)

FetchContent_Declare(
  nlohmann_json
  URL https://github.com/nlohmann/json/archive/refs/tags/v3.11.3.tar.gz
)

FetchContent_MakeAvailable(nlohmann_json)
if(WINCLIPBOARDX_ENABLE_TESTS)
  FetchContent_Declare(doctest URL https://github.com/doctest/doctest/archive/refs/tags/v2.4.12.tar.gz)
  FetchContent_MakeAvailable(doctest)
endif()

if(WINCLIPBOARDX_BUILD_METER)
  list(PREPEND CMAKE_CXX_COMPILER_LAUNCHER "${WINCLIPBOARDX_BUILD_METER}" compile)
  list(PREPEND CMAKE_CXX_LINKER_LAUNCHER "${WINCLIPBOARDX_BUILD_METER}" link)
  # RC has no documented compiler launcher in this CMake version; preserve the toolchain's rule.
  if(WIN32)
    enable_language(RC)
    list(TRANSFORM CMAKE_RC_COMPILE_OBJECT PREPEND "\"${WINCLIPBOARDX_BUILD_METER}\" resource ")
  endif()
endif()

file(GLOB_RECURSE WINCLIPBOARDX_ALL_SOURCES CONFIGURE_DEPENDS
  "${CMAKE_CURRENT_SOURCE_DIR}/src/*.cpp"
)

set(WINCLIPBOARDX_CORE_SOURCES ${WINCLIPBOARDX_ALL_SOURCES})
list(REMOVE_ITEM WINCLIPBOARDX_CORE_SOURCES "${CMAKE_CURRENT_SOURCE_DIR}/src/main.cpp")

set(WINCLIPBOARDX_PLATFORM_LIBS
  nlohmann_json::nlohmann_json
  shell32
  ole32
  advapi32
  bcrypt
  gdiplus
  comctl32
)

add_library(winclipboardx_core OBJECT ${WINCLIPBOARDX_CORE_SOURCES})
target_include_directories(winclipboardx_core PUBLIC src)
target_link_libraries(winclipboardx_core PUBLIC ${WINCLIPBOARDX_PLATFORM_LIBS})
target_compile_definitions(winclipboardx_core PUBLIC UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)

# Product frames use exactly the same codec version as the original 0.4.0 build.
set(ZSTD_BUILD_STATIC ON CACHE BOOL "" FORCE)
foreach(opt ZSTD_BUILD_SHARED ZSTD_BUILD_PROGRAMS ZSTD_BUILD_TESTS ZSTD_BUILD_CONTRIB ZSTD_MULTITHREAD_SUPPORT ZSTD_LEGACY_SUPPORT)
  set(${opt} OFF CACHE BOOL "" FORCE)
endforeach()
FetchContent_Declare(wcx_zstd
  URL https://github.com/facebook/zstd/releases/download/v1.5.6/zstd-1.5.6.tar.gz
  URL_HASH SHA256=8c29e06cf42aacc1eafc4077ae2ec6c6fcb96a626157e0593d5e82a34fd403c1
  SOURCE_SUBDIR build/cmake EXCLUDE_FROM_ALL)
FetchContent_MakeAvailable(wcx_zstd)
target_link_libraries(winclipboardx_core PUBLIC libzstd_static)
# Keep frequently edited project headers out of the PCH so they invalidate only their consumers.
set(WINCLIPBOARDX_PCH <windows.h> <algorithm> <chrono> <filesystem> <functional> <memory> <optional> <string> <vector>)
if(WINCLIPBOARDX_GROUP_RELEASE_SOURCES AND CMAKE_BUILD_TYPE STREQUAL "Release")
  # Keep the long-running UI, JSON and database compiles independent and ready immediately.
  set_target_properties(winclipboardx_core PROPERTIES UNITY_BUILD ON UNITY_BUILD_MODE GROUP)
  set_source_files_properties(src/app/AppPaths.cpp src/app/BackgroundPageLoader.cpp src/app/ClipboardController.cpp
    src/app/DataDirectoryMigration.cpp PROPERTIES UNITY_GROUP paths)
  set_source_files_properties(src/core/ContentFingerprint.cpp src/core/DedupPolicy.cpp src/core/PopupState.cpp
    src/core/SearchNormalizer.cpp PROPERTIES UNITY_GROUP text)
  set_source_files_properties(src/platform/ClipboardWatcher.cpp src/platform/HotkeyManager.cpp src/platform/SingleInstance.cpp
    src/platform/TrayIcon.cpp src/platform/WinVPolicy.cpp PROPERTIES UNITY_GROUP platform)
  set_source_files_properties(src/storage/DataMaintenance.cpp src/storage/StorageWorker.cpp src/storage/TextDedupMaintenance.cpp
    src/storage/ThumbnailWorker.cpp PROPERTIES UNITY_GROUP maintenance)
  set_source_files_properties(src/ui/FavoriteEditDialog.cpp src/ui/ListViewAdapter.cpp src/ui/UiLanguage.cpp PROPERTIES UNITY_GROUP controls)
  target_compile_options(winclipboardx_core PRIVATE $<$<CXX_COMPILER_ID:GNU>:-pipe>)
else()
  target_precompile_headers(winclipboardx_core PRIVATE ${WINCLIPBOARDX_PCH})
endif()

add_executable(WinClipboardX WIN32 src/main.cpp)
target_link_libraries(WinClipboardX PRIVATE winclipboardx_core)
if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
  # Include the MinGW runtime so the installed executable works without the toolchain on PATH.
  target_link_options(WinClipboardX PRIVATE -municode -static)
endif()
if(WIN32 AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/resources/app.rc")
  set_property(SOURCE resources/app.rc APPEND PROPERTY OBJECT_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/resources/app.ico"
    "${CMAKE_CURRENT_SOURCE_DIR}/LICENSE" "${CMAKE_CURRENT_SOURCE_DIR}/resources/licenses/nlohmann-json-LICENSE.txt"
    "${CMAKE_CURRENT_SOURCE_DIR}/resources/licenses/zstd-LICENSE.txt" "${CMAKE_CURRENT_SOURCE_DIR}/resources/UPGRADE.txt")
  target_sources(WinClipboardX PRIVATE resources/app.rc)
  target_include_directories(WinClipboardX PRIVATE resources)
endif()

# The build tree is disposable.  The only executable intended for daily use
# is installed by the release preset into out/release/.
install(TARGETS WinClipboardX RUNTIME DESTINATION . COMPONENT Runtime)

# Explicit operator tool only. Never installed into the portable or daily release.
add_executable(upgrade_current_store EXCLUDE_FROM_ALL tools/upgrade_current_store.cpp)
target_link_libraries(upgrade_current_store PRIVATE winclipboardx_core)
if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
  target_link_options(upgrade_current_store PRIVATE -municode -static)
endif()

add_executable(compact_text_history EXCLUDE_FROM_ALL tools/compact_text_history.cpp)
target_link_libraries(compact_text_history PRIVATE winclipboardx_core)
if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
  target_link_options(compact_text_history PRIVATE -municode)
endif()

add_executable(space_read_probe EXCLUDE_FROM_ALL tools/space_read_probe.cpp)
target_link_libraries(space_read_probe PRIVATE winclipboardx_core)
if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
  target_link_options(space_read_probe PRIVATE -static)
endif()

# Fixed-reference experiment only. Product targets do not acquire a zlib dependency.
add_library(space_native_probe SHARED EXCLUDE_FROM_ALL tools/space_native_probe.cpp tools/space_native_present.cpp
  tools/space_native_no_images.cpp src/ui/PreviewWindow.cpp src/ui/UiLanguage.cpp)
set_target_properties(space_native_probe PROPERTIES PREFIX "")
target_include_directories(space_native_probe PRIVATE src)
target_compile_definitions(space_native_probe PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_link_libraries(space_native_probe PRIVATE nlohmann_json::nlohmann_json user32 gdi32 comctl32 advapi32 ole32 z)
if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
  target_link_options(space_native_probe PRIVATE -static)
  get_filename_component(p37_toolchain_bin "${CMAKE_CXX_COMPILER}" DIRECTORY)
  if(EXISTS "${p37_toolchain_bin}/zlib1__.dll")
    add_custom_command(TARGET space_native_probe POST_BUILD COMMAND ${CMAKE_COMMAND} -E copy_if_different
      "${p37_toolchain_bin}/zlib1__.dll" "$<TARGET_FILE_DIR:space_native_probe>/zlib1__.dll" VERBATIM)
  endif()
  # Research DLL only; the product embeds zstd statically.
  add_custom_command(TARGET space_native_probe POST_BUILD COMMAND ${CMAKE_COMMAND} -E copy_if_different
    "${p37_toolchain_bin}/libzstd.dll" "$<TARGET_FILE_DIR:space_native_probe>/libzstd.dll" VERBATIM)
endif()

add_executable(performance_probe EXCLUDE_FROM_ALL tools/performance_probe.cpp)
target_link_libraries(performance_probe PRIVATE winclipboardx_core psapi)
if(WIN32)
  target_sources(performance_probe PRIVATE resources/app.rc)
  target_include_directories(performance_probe PRIVATE resources)
endif()
if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
  target_link_options(performance_probe PRIVATE -municode -static)
endif()

if(WINCLIPBOARDX_ENABLE_TESTS)
  enable_testing()

  file(GLOB WINCLIPBOARDX_TEST_SOURCES CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/tests/*.cpp"
  )

  add_library(winclipboardx_live_check OBJECT tests/live/check.cpp)
  target_link_libraries(winclipboardx_live_check PRIVATE winclipboardx_core)
  add_executable(winclipboardx_live tests/live/main.cpp)
  target_link_libraries(winclipboardx_live PRIVATE winclipboardx_live_check winclipboardx_core)

  add_executable(winclipboardx_tests EXCLUDE_FROM_ALL ${WINCLIPBOARDX_TEST_SOURCES})
  target_link_libraries(winclipboardx_tests PRIVATE winclipboardx_live_check winclipboardx_core doctest::doctest)
  target_precompile_headers(winclipboardx_tests PRIVATE ${WINCLIPBOARDX_PCH} <doctest/doctest.h>)
  # This translation unit defines DOCTEST_CONFIG_IMPLEMENT before including doctest.
  set_source_files_properties(tests/test_main.cpp PROPERTIES SKIP_PRECOMPILE_HEADERS ON)
  if(WIN32)
    target_sources(winclipboardx_tests PRIVATE resources/app.rc)
    target_include_directories(winclipboardx_tests PRIVATE resources)
  endif()

  add_test(NAME winclipboardx_tests_live_readonly COMMAND winclipboardx_live)
  set_tests_properties(winclipboardx_tests_live_readonly PROPERTIES FAIL_REGULAR_EXPRESSION "\\[fixtures\\]|\\[doctest\\]")
else()
  # Optional release acceptance uses the same core objects as the shipped EXE, without shipping its test runner.
  add_executable(winclipboardx_live EXCLUDE_FROM_ALL tests/live/main.cpp tests/live/check.cpp)
  target_link_libraries(winclipboardx_live PRIVATE winclipboardx_core)
endif()
