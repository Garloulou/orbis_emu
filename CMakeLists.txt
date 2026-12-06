cmake_minimum_required(VERSION 3.16)
project(orbis_emu LANGUAGES CXX)

# =========================================================================
# Compilation : Windows x64, GCC (MinGW-w64) ou Clang (MinGW-w64 / clang-cl).
# Le code HLE utilise __attribute__((sysv_abi)) (convention d'appel PS4), que
# MSVC (cl.exe) ne sait pas generer : il faut GCC ou Clang.
# Le plus simple : MSYS2 + build.ps1 (voir README / docs/BUILD.md).
# =========================================================================

if(NOT WIN32)
    message(FATAL_ERROR "orbis_emu ne se compile que pour Windows x64 (Direct3D 11, VEH Win32).")
endif()
if(NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
    message(FATAL_ERROR "Compilateur 32 bits detecte : il faut un compilateur x86_64 "
                        "(MSYS2 : terminal 'MINGW64' ou 'UCRT64', paquet mingw-w64-x86_64-gcc / -ucrt-x86_64-gcc).")
endif()

if(CMAKE_CXX_COMPILER_ID STREQUAL "MSVC")
    message(FATAL_ERROR
        "MSVC (cl.exe) n'est pas supporte : il ne gere pas __attribute__((sysv_abi)).\n"
        "Utilisez GCC ou Clang de MSYS2 (recommande : lancez build.ps1), ou clang-cl de Visual Studio :\n"
        "  cmake -B build -G Ninja -DCMAKE_CXX_COMPILER=clang-cl")
endif()
if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU" AND CMAKE_CXX_COMPILER_VERSION VERSION_LESS 11)
    message(FATAL_ERROR "GCC ${CMAKE_CXX_COMPILER_VERSION} trop ancien : GCC 11 minimum (C++20). "
                        "Mettez MSYS2 a jour : pacman -Syu")
endif()
if(CMAKE_CXX_COMPILER_ID MATCHES "Clang" AND CMAKE_CXX_COMPILER_VERSION VERSION_LESS 13)
    message(FATAL_ERROR "Clang ${CMAKE_CXX_COMPILER_VERSION} trop ancien : Clang 13 minimum (C++20).")
endif()

# Sans type de build, GCC/MinGW compile en -O0 (aucune optimisation) : l'emulateur
# etait plusieurs fois plus lent. Par defaut : optimise + symboles (pour le profileur).
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE RelWithDebInfo CACHE STRING "Type de build" FORCE)
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Executable autonome : runtime GCC/libstdc++/winpthread lie en statique, pour qu'il
# se lance sur un autre PC sans les DLL de MSYS2 (libstdc++-6.dll, libwinpthread-1.dll...).
option(ORBIS_STATIC_RUNTIME "Lier le runtime C++ en statique (MinGW)" ON)
option(ORBIS_STRIP_TRACE_LOGS "Compiler sans LOG_TRACE / LOG_DEBUG" OFF)
option(ORBIS_BUILD_TESTS "Compiler les tests unitaires GPU" ON)
if(ORBIS_STRIP_TRACE_LOGS)
    add_compile_definitions(ORBIS_STRIP_TRACE_LOGS=1)
endif()

if(CMAKE_CXX_COMPILER_FRONTEND_VARIANT STREQUAL "MSVC")
    # clang-cl (interface MSVC)
    add_compile_options(/W3 /EHsc- -Wno-unused-parameter -Wno-unused-variable)
    add_compile_definitions(_CRT_SECURE_NO_WARNINGS NOMINMAX)
else()
    add_compile_options(-Wall -Wextra)
    if(MINGW)
        # GCC 15/16 + MinGW (regression SEH) : les fonctions sysv_abi omettent .seh_proc mais
        # emettent .seh_handlerdata / crashent choose_baseaddr. Le code n'utilise pas d'exceptions C++.
        add_compile_options(-fno-exceptions -fno-asynchronous-unwind-tables)
    endif()
    if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
        # Bruit sans consequence avec Clang
        add_compile_options(-Wno-unused-private-field -Wno-missing-field-initializers)
    endif()
endif()

# Modules HLE : un fichier par librairie PS4 et par fonction
# (src/hle/libkernel/*.cpp + src/hle/libs/<domaine>/*.cpp)
file(GLOB_RECURSE ORBIS_HLE_SOURCES CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/src/hle/*.cpp)

add_executable(orbis_emu
    src/main.cpp

    # Infrastructure commune
    src/common/log.cpp
    src/common/names.cpp
    src/common/session_info.cpp
    src/common/emu_config.cpp
    src/common/profiler.cpp
    src/common/discord_rpc.cpp

    # Chargeur ELF / SELF / SPRX
    src/loader/loader.cpp

    # Noyau bas niveau (memoire invitee & dispatch syscalls/HLE)
    src/core/memory.cpp
    src/core/syscalls.cpp

    # GPU, GNM, traducteur GCN & backend de rendu D3D12
    src/gpu/display.cpp
    src/gpu/gnm.cpp
    src/gpu/backends/d3d12_backend.cpp
    src/gpu/gcn/gcn_vm.cpp
    src/gpu/gcn/gcn_shader_compiler.cpp
    src/gpu/gcn/gcn_ps_translator.cpp
    src/gpu/gcn/gcn_vs_translator.cpp
    src/gpu/gcn/gcn_cs_translator.cpp

    # Decodage video
    src/video/videodec.cpp

    # Librairies HLE PS4 (libkernel & Sce*)
    ${ORBIS_HLE_SOURCES}
)

target_include_directories(orbis_emu PRIVATE src)

target_link_libraries(orbis_emu PRIVATE
    user32 gdi32 winmm winhttp ws2_32 d3d12 dxgi d3dcompiler mfplat mfuuid mfreadwrite ole32 windowscodecs shlwapi bcrypt dbghelp z)

if(MINGW AND ORBIS_STATIC_RUNTIME)
    target_link_options(orbis_emu PRIVATE -static -static-libgcc -static-libstdc++)
endif()

if(ORBIS_BUILD_TESTS)
    add_executable(orbis_gpu_tests
        tests/gpu_pipeline_tests.cpp
        src/common/log.cpp
        src/common/emu_config.cpp
        src/gpu/gcn/gcn_vm.cpp
        src/gpu/gcn/gcn_ps_translator.cpp
        src/gpu/gcn/gcn_vs_translator.cpp
        src/gpu/gcn/gcn_cs_translator.cpp
    )
    target_include_directories(orbis_gpu_tests PRIVATE src)
    target_link_libraries(orbis_gpu_tests PRIVATE d3dcompiler bcrypt)
    if(MINGW AND ORBIS_STATIC_RUNTIME)
        target_link_options(orbis_gpu_tests PRIVATE -static -static-libgcc -static-libstdc++)
    endif()
endif()

message(STATUS "orbis_emu : ${CMAKE_CXX_COMPILER_ID} ${CMAKE_CXX_COMPILER_VERSION}, "
               "build ${CMAKE_BUILD_TYPE}, runtime statique = ${ORBIS_STATIC_RUNTIME}")
