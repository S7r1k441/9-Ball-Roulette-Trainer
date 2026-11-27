cmake_minimum_required(VERSION 3.20)
project(PoolTrainer LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")  # static CRT, no redist needed in the game

if(NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
    message(FATAL_ERROR "Build x64 (use build.bat); a 32-bit game would need a Win32 build")
endif()

set(IMGUI_DIR   ${CMAKE_SOURCE_DIR}/external/imgui)
set(MINHOOK_DIR ${CMAKE_SOURCE_DIR}/external/minhook)

add_library(minhook STATIC
    ${MINHOOK_DIR}/src/buffer.c
    ${MINHOOK_DIR}/src/hook.c
    ${MINHOOK_DIR}/src/trampoline.c
    ${MINHOOK_DIR}/src/hde/hde64.c)
target_include_directories(minhook PUBLIC ${MINHOOK_DIR}/include)

add_library(imgui STATIC
    ${IMGUI_DIR}/imgui.cpp
    ${IMGUI_DIR}/imgui_draw.cpp
    ${IMGUI_DIR}/imgui_tables.cpp
    ${IMGUI_DIR}/imgui_widgets.cpp
    ${IMGUI_DIR}/backends/imgui_impl_win32.cpp
    ${IMGUI_DIR}/backends/imgui_impl_opengl3.cpp)
target_include_directories(imgui PUBLIC ${IMGUI_DIR} ${IMGUI_DIR}/backends)

add_library(pool_trainer SHARED
    src/autofind.cpp
    src/camera.cpp
    src/dllmain.cpp
    src/gl_hook.cpp
    src/godot.cpp
    src/log.cpp
    src/menu.cpp
    src/prediction.cpp
    src/profile.cpp
    src/scanner.cpp
    src/speedhack.cpp)
target_link_libraries(pool_trainer PRIVATE imgui minhook opengl32 winmm psapi shell32)
target_compile_definitions(pool_trainer PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)

add_executable(injector injector/injector.cpp)
target_compile_definitions(injector PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE)
