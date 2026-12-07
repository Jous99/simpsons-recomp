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

add_subdirectory(recompiler)

if(SIMPSONS_GENERATED_DIR)
    file(GLOB generated_sources CONFIGURE_DEPENDS "${SIMPSONS_GENERATED_DIR}/*.cpp")
    add_library(ppu_generated STATIC ${generated_sources})
    target_include_directories(ppu_generated PRIVATE "${SIMPSONS_GENERATED_DIR}")
    target_link_libraries(ppu_generated PUBLIC ppu_runtime_headers)
    # Every guest instruction becomes a block and many labels are never used.
    target_compile_options(ppu_generated PRIVATE -Wno-unused-label -Wno-unused-variable -fbracket-depth=1024)
endif()
