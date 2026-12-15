cmake_minimum_required(VERSION 3.24)
project(simpsons-recomp LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# Directory with the output of ppu-recomp. When set, the generated code is compiled into the
# ppu_generated library. It is derived from the game: keep it outside git (generated/ is ignored).
set(SIMPSONS_GENERATED_DIR "" CACHE PATH "Output directory of ppu-recomp")

enable_testing()

add_library(ppu_runtime_headers INTERFACE)
target_include_directories(ppu_runtime_headers INTERFACE runtime/include)

if(ANDROID)
    # Android (scripts\android.ps1): only the game, as libsimpsons.so for a NativeActivity. The host tools come
    # from the Windows build: spu-recomp runs on the PC, and shaderc is built for arm64 from the NDK's sources.
    enable_language(C)
    set(SIMPSONS_HOST_SPU_RECOMP "" CACHE FILEPATH "spu-recomp built for the PC (build\\Release\\spu-recomp.exe)")
    set(SIMPSONS_ANDROID_SHADERC_LIBS "" CACHE STRING "shaderc static libraries for arm64, in link order")
    set(SIMPSONS_ANDROID_SHADERC_INCLUDE "" CACHE PATH "shaderc headers (the NDK's sources/third_party/shaderc/libshaderc/include)")
else()
add_subdirectory(recompiler)

# Runtime pieces that can be tested without the game.
add_executable(runtime_tests
    runtime/tests/runtime_tests.cpp
    runtime/tests/spu_tests.cpp
    runtime/src/psf.cpp
    runtime/src/spu_thread.cpp
    runtime/src/spu_interpreter.cpp
    runtime/src/spu_analysis.cpp
    runtime/src/spu_recompiled.cpp
)
target_include_directories(runtime_tests PRIVATE runtime/src)

# The SPU code (interpreter, compiled units, their tests) uses SSE4.1 byte shuffles on x86-64: x86-64-v2, which
# every x86-64 CPU of the last 15 years has. simpsons.exe is always built on the machine that runs it.
if(CMAKE_SYSTEM_PROCESSOR MATCHES "AMD64|x86_64")
    set(SIMPSONS_SPU_ARCH_FLAGS -march=x86-64-v2)
endif()
set_source_files_properties(runtime/src/spu_interpreter.cpp runtime/tests/spu_tests.cpp
    PROPERTIES COMPILE_OPTIONS "${SIMPSONS_SPU_ARCH_FLAGS}")
target_link_libraries(runtime_tests PRIVATE ppu_runtime_headers)
target_compile_options(runtime_tests PRIVATE -Wall -Wextra -Wno-unused-parameter)
target_compile_definitions(runtime_tests PRIVATE _CRT_SECURE_NO_WARNINGS NOMINMAX WIN32_LEAN_AND_MEAN)
add_test(NAME runtime_tests COMMAND runtime_tests)

# The renderer needs the Vulkan SDK (headers, loader, shaderc). VULKAN_SDK is set by the SDK installer.
find_package(Vulkan REQUIRED COMPONENTS shaderc_combined)

# Decompiles RSX programs saved by simpsons --rsx-survey and compiles them to SPIR-V.
add_executable(rsx_shader_tool tools/rsx/rsx_shader_tool.cpp runtime/src/rsx_shaders.cpp)
target_include_directories(rsx_shader_tool PRIVATE runtime/src)
target_link_libraries(rsx_shader_tool PRIVATE Vulkan::shaderc_combined)
target_compile_options(rsx_shader_tool PRIVATE -Wall -Wextra -Wno-unused-parameter)
target_compile_definitions(rsx_shader_tool PRIVATE _CRT_SECURE_NO_WARNINGS NOMINMAX)
endif()

if(SIMPSONS_GENERATED_DIR)
    file(GLOB generated_sources CONFIGURE_DEPENDS "${SIMPSONS_GENERATED_DIR}/*.cpp")
    add_library(ppu_generated STATIC ${generated_sources})
    target_include_directories(ppu_generated PRIVATE "${SIMPSONS_GENERATED_DIR}")
    target_link_libraries(ppu_generated PUBLIC ppu_runtime_headers)
    # Every guest instruction becomes a block and many labels are never used.
    target_compile_options(ppu_generated PRIVATE -Wno-unused-label -Wno-unused-variable -fbracket-depth=1024)
    # Line tables only: a host address maps to a line of the generated code, and each line is one guest
    # instruction, so fault reports can name the guest instruction.
    if(NOT ANDROID)
        target_compile_options(ppu_generated PRIVATE -gline-tables-only -gcodeview)
    endif()

    # The runtime and the game: simpsons.exe <game folder>, or libsimpsons.so on Android.
    set(simpsons_sources
        runtime/src/main.cpp
        runtime/src/memory.cpp
        runtime/src/loader.cpp
        runtime/src/thread.cpp
        runtime/src/profiler.cpp
        runtime/src/lv2.cpp
        runtime/src/hle.cpp
        runtime/src/hle_sys_prx_for_user.cpp
        runtime/src/hle_cell_fs.cpp
        runtime/src/hle_misc.cpp
        runtime/src/hle_cell_gcm.cpp
        runtime/src/rsx.cpp
        runtime/src/window.cpp
        runtime/src/rsx_shaders.cpp
        runtime/src/vk_renderer.cpp
        runtime/src/hle_cell_audio.cpp
        runtime/src/hle_cell_pad.cpp
        runtime/src/hle_cell_game.cpp
        runtime/src/hle_cell_save_data.cpp
        runtime/src/psf.cpp
        runtime/src/lv2_spu.cpp
        runtime/src/spu_thread.cpp
        runtime/src/spu_interpreter.cpp
        runtime/src/spu_analysis.cpp
        runtime/src/spu_recompiled.cpp
    )
    if(ANDROID)
        set(glue "${ANDROID_NDK}/sources/android/native_app_glue")
        add_library(simpsons SHARED ${simpsons_sources} runtime/src/android_main.cpp "${glue}/android_native_app_glue.c")
        target_include_directories(simpsons PRIVATE "${glue}" "${SIMPSONS_ANDROID_SHADERC_INCLUDE}")
        # The glue's entry point is only called by the system: keep it.
        target_link_options(simpsons PRIVATE "-u" "ANativeActivity_onCreate")
    else()
        add_executable(simpsons ${simpsons_sources})
    endif()
    target_compile_options(simpsons PRIVATE -Wall -Wextra -Wno-unused-parameter)
    # Vulkan structs are filled as {sType} with the rest zeroed on purpose.
    set_source_files_properties(runtime/src/vk_renderer.cpp PROPERTIES COMPILE_OPTIONS -Wno-missing-field-initializers)
    target_compile_definitions(simpsons PRIVATE _CRT_SECURE_NO_WARNINGS NOMINMAX WIN32_LEAN_AND_MEAN)
    # SPU code recorded by the runtime (data/spu_cache/records.bin), turned into C++ by spu-recomp at build time
    # in the build directory and compiled into the game. Derived from the game: never committed.
    set(SIMPSONS_SPU_RECORDS "${CMAKE_SOURCE_DIR}/data/spu_cache/records.bin" CACHE FILEPATH
        "SPU code recorded by the runtime, compiled into the game (empty: none)")
    if(SIMPSONS_SPU_RECORDS)
        if(NOT EXISTS "${SIMPSONS_SPU_RECORDS}")
            file(WRITE "${SIMPSONS_SPU_RECORDS}" "")
        endif()
        set(spu_units_dir "${CMAKE_BINARY_DIR}/spu_units")
        set(spu_units_sources "${spu_units_dir}/spu_units.cpp")
        foreach(i RANGE 0 15)
            if(i LESS 10)
                set(n "0${i}")
            else()
                set(n "${i}")
            endif()
            list(APPEND spu_units_sources "${spu_units_dir}/spu_part_${n}.cpp")
        endforeach()
        if(ANDROID)
            set(spu_recomp "${SIMPSONS_HOST_SPU_RECOMP}")
        else()
            set(spu_recomp spu-recomp)
        endif()
        add_custom_command(
            OUTPUT "${spu_units_dir}/stamp"
            BYPRODUCTS ${spu_units_sources}
            COMMAND "${spu_recomp}" "${SIMPSONS_SPU_RECORDS}" "${spu_units_dir}"
            COMMAND "${CMAKE_COMMAND}" -E touch "${spu_units_dir}/stamp"
            DEPENDS ${spu_recomp} "${SIMPSONS_SPU_RECORDS}"
            COMMENT "Compiling recorded SPU code to C++"
            VERBATIM)
        add_custom_target(spu_units_gen DEPENDS "${spu_units_dir}/stamp")
        add_library(spu_generated STATIC ${spu_units_sources})
        add_dependencies(spu_generated spu_units_gen)
        target_include_directories(spu_generated PRIVATE runtime/src)
        target_link_libraries(spu_generated PUBLIC ppu_runtime_headers)
        target_compile_options(spu_generated PRIVATE -g0 -Wno-unused-label ${SIMPSONS_SPU_ARCH_FLAGS})
        target_compile_definitions(spu_generated PRIVATE _CRT_SECURE_NO_WARNINGS NOMINMAX WIN32_LEAN_AND_MEAN)
        target_compile_definitions(simpsons PRIVATE SIMPSONS_SPU_UNITS)
        target_link_libraries(simpsons PRIVATE spu_generated)
    endif()
    if(ANDROID)
        target_link_libraries(simpsons PRIVATE ppu_generated android log vulkan aaudio
                              "-Wl,--start-group" ${SIMPSONS_ANDROID_SHADERC_LIBS} "-Wl,--end-group")
    else()
        target_link_libraries(simpsons PRIVATE ppu_generated dbghelp winmm ole32 xinput user32 gdi32 Vulkan::Vulkan Vulkan::shaderc_combined)
        # A PDB, so that fault reports name the guest functions (sub_XXXXXXXX) on the host call stack.
        target_link_options(simpsons PRIVATE "LINKER:/DEBUG")
    endif()
endif()
