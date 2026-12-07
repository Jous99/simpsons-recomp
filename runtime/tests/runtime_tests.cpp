// Tests for runtime pieces that do not need the game: PARAM.SFO files, and the SPU (spu_tests.cpp).
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <vector>

#include "psf.h"

namespace {

int failures = 0;

#define CHECK(expr)                                                                       \
    do {                                                                                  \
        if (!(expr)) {                                                                    \
            std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #expr); \
            failures++;                                                                   \
        }                                                                                 \
    } while (0)

std::filesystem::path write_temp(const std::vector<uint8_t>& data) {
    auto path = std::filesystem::temp_directory_path() / "simpsons_runtime_tests_PARAM.SFO";
    std::ofstream(path, std::ios::binary).write(reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(data.size()));
    return path;
}

void test_psf_round_trip() {
    psf::Registry r;
    r["TITLE"] = psf::Value::string(128, "The Simpsons Game");
    r["SAVEDATA_DIRECTORY"] = psf::Value::string(64, "BLES00142-SIMPSONS_SLOT1");
    r["ATTRIBUTE"] = psf::Value::number(0);
    r["PARENTAL_LEVEL"] = psf::Value::number(5);
    r["ACCOUNT_ID"] = psf::Value::array(16, "0000000000000000");
    r["*SAVE.DAT"] = psf::Value::number(1);
    std::vector<uint8_t> bytes = psf::save(r);

    // Header: magic, version 1.1, five-plus entries; keys sorted, so "*SAVE.DAT" comes first.
    CHECK(bytes.size() > 20 && std::memcmp(bytes.data(), "\0PSF", 4) == 0);
    CHECK(bytes[4] == 0x01 && bytes[5] == 0x01);
    CHECK(bytes[16] == 6);
    uint32_t key_table = bytes[8] | bytes[9] << 8;
    CHECK(std::memcmp(&bytes[key_table], "*SAVE.DAT", 10) == 0);
    // Index entry of TITLE (the last key): UTF-8 string, length with the NUL, reserved 128.
    const uint8_t* title = &bytes[20 + 16 * 5];
    CHECK(title[2] == 0x04 && title[3] == 0x02);
    CHECK(title[4] == 18 && title[8] == 128);

    psf::Registry back = psf::load(write_temp(bytes));
    CHECK(back.size() == 6);
    CHECK(psf::get_string(back, "TITLE") == "The Simpsons Game");
    CHECK(psf::get_string(back, "SAVEDATA_DIRECTORY") == "BLES00142-SIMPSONS_SLOT1");
    CHECK(psf::get_integer(back, "PARENTAL_LEVEL") == 5);
    CHECK(psf::get_integer(back, "*SAVE.DAT") == 1);
    CHECK(psf::get_string(back, "ACCOUNT_ID") == "0000000000000000");
    CHECK(back["TITLE"].max_size == 128);
    CHECK(psf::save(back) == bytes);  // what is read is written back unchanged
}

void test_psf_rejects_garbage() {
    CHECK(psf::load(write_temp({1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20})).empty());
    CHECK(psf::load("this file does not exist").empty());
}

}  // namespace

int run_spu_tests();

// Optional: real PARAM.SFO files (for example RPCS3 saves) given on the command line must be written back
// byte for byte.
void test_real_files(int argc, char** argv) {
    for (int i = 1; i < argc; i++) {
        std::ifstream in(argv[i], std::ios::binary);
        std::vector<uint8_t> original((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        psf::Registry r = psf::load(argv[i]);
        bool same = !r.empty() && psf::save(r) == original;
        if (!same) std::fprintf(stderr, "%s: not written back unchanged (%zu keys)\n", argv[i], r.size());
        CHECK(same);
    }
}

int main(int argc, char** argv) {
    test_psf_round_trip();
    test_psf_rejects_garbage();
    test_real_files(argc, argv);
    failures += run_spu_tests();
    if (failures) {
        std::fprintf(stderr, "%d check(s) failed\n", failures);
        return 1;
    }
    std::printf("runtime tests passed\n");
    return 0;
}
