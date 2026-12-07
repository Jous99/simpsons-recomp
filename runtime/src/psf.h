// PARAM.SFO (PSF) files: the key/value tables the PS3 keeps with save data and games.
//
// Layout (little-endian): header {magic "\0PSF", u32 version 0x101, u32 key table offset, u32 data table offset,
// u32 entry count}, then one 16-byte index entry per key {u16 key offset, u16 format, u32 length, u32 maximum
// length, u32 data offset}, the key table (NUL-terminated names, sorted) and the data table.
#pragma once

#include <cstdint>
#include <filesystem>
#include <map>
#include <string>
#include <vector>

namespace psf {

struct Value {
    enum Kind : uint16_t { kArray = 0x0004, kString = 0x0204, kInteger = 0x0404 };
    Kind kind = kString;
    std::string text;      // strings and arrays (arrays are raw bytes)
    uint32_t integer = 0;
    uint32_t max_size = 0; // reserved size in the data table, for strings and arrays
    // As read from a file: the whole reserved area and the stored length. Written back unchanged while `text`
    // still matches, so files from other tools keep whatever they hold past the end of the value.
    std::string raw;
    uint32_t raw_length = 0;

    static Value string(uint32_t max, std::string s) { return {kString, std::move(s), 0, max, {}, 0}; }
    static Value array(uint32_t max, std::string bytes) { return {kArray, std::move(bytes), 0, max, {}, 0}; }
    static Value number(uint32_t v) { return {kInteger, {}, v, 4, {}, 0}; }
};

using Registry = std::map<std::string, Value>;

// An empty registry when the file is missing or not a PSF file.
Registry load(const std::filesystem::path& path);
std::vector<uint8_t> save(const Registry& registry);

std::string get_string(const Registry& r, const std::string& key);
uint32_t get_integer(const Registry& r, const std::string& key, uint32_t fallback = 0);

}  // namespace psf
