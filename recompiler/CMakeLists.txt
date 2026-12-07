add_executable(ppu-recomp
    src/main.cpp
    src/elf.cpp
    src/translate.cpp
)
target_compile_options(ppu-recomp PRIVATE -Wall -Wextra)

add_executable(recomp_tests
    tests/tests.cpp
    src/translate.cpp
    src/elf.cpp
)
target_include_directories(recomp_tests PRIVATE src)
target_link_libraries(recomp_tests PRIVATE ppu_runtime_headers)
add_test(NAME recomp_tests COMMAND recomp_tests)
