cmake_minimum_required(VERSION 3.20)
project(orbis_emu LANGUAGES CXX)

# Sans type de build, GCC/MinGW compile en -O0 (aucune optimisation) : l'emulateur
# etait plusieurs fois plus lent. Par defaut : optimise + symboles (pour le profileur).
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE RelWithDebInfo CACHE STRING "Type de build" FORCE)
endif()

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

# Modules HLE : un fichier par librairie PS4 (libkernel = kernel_*, Sce* = sce_*)
file(GLOB ORBIS_HLE_SOURCES CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/src/kernel/hle/*.cpp)

add_executable(orbis_emu
    src/main.cpp
    src/kernel/memory.cpp
    src/kernel/display.cpp
    src/kernel/d3d11_backend.cpp
    src/kernel/opengl_backend.cpp
    src/kernel/gnm.cpp
    src/kernel/gcn_vm.cpp
    src/kernel/gcn_shader_compiler.cpp
    src/kernel/gcn_ps_translator.cpp
    src/kernel/videodec.cpp
    src/kernel/syscalls.cpp
    src/kernel/profiler.cpp
    ${ORBIS_HLE_SOURCES}
    src/loader/loader.cpp
)

target_include_directories(orbis_emu PRIVATE src)

if(WIN32)
    target_link_libraries(orbis_emu PRIVATE user32 gdi32 winmm d3d11 dxgi d3dcompiler opengl32 mfplat mfuuid ole32)
elseif(UNIX)
    target_link_libraries(orbis_emu PRIVATE pthread dl)
endif()
