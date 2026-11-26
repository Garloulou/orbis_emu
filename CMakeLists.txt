cmake_minimum_required(VERSION 3.20)
project(orbis_emu LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(MSVC)
    add_compile_options(/W4 /permissive-)
else()
    add_compile_options(-Wall -Wextra -pedantic)
    if(MINGW)
        # GCC 16 + MinGW SEH regression: sysv_abi functions omit .seh_proc but still emit .seh_handlerdata
        add_compile_options(-fno-exceptions)
    endif()
endif()

add_executable(orbis_emu
    src/main.cpp
    src/kernel/memory.cpp
    src/kernel/display.cpp
    src/kernel/d3d11_backend.cpp
    src/kernel/gnm.cpp
    src/kernel/gcn_vm.cpp
    src/kernel/videodec.cpp
    src/kernel/syscalls.cpp
    src/kernel/syscalls_sce.cpp
    src/loader/loader.cpp
)

target_include_directories(orbis_emu PRIVATE src)

if(WIN32)
    target_link_libraries(orbis_emu PRIVATE user32 gdi32 winmm d3d11 dxgi d3dcompiler mfplat mfuuid ole32)
elseif(UNIX)
    target_link_libraries(orbis_emu PRIVATE pthread dl)
endif()
