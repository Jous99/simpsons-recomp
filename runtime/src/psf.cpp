#include "psf.h"

#include <algorithm>
#include <cstring>
#include <fstream>
#include <iterator>

namespace psf {

namespace {

uint16_t le16(const uint8_t* p) { return static_cast<uint16_t>(p[0] | p[1] << 8); }
uint32_t le32(const uint8_t* p) { return p[0] | p[1] << 8 | p[2] << 16 | static_cast<uint32_t>(p[3]) << 24; }

void put16(std::vector<uint8_t>& out, uint16_t v) {
    out.push_back(static_cast<uint8_t>(v));
    out.push_back(static_cast<uint8_t>(v >> 8));
}

void put32(std::vector<uint8_t>& out, uint32_t v) {
    for (int i = 0; i < 4; i++) out.push_back(static_cast<uint8_t>(v >> (8 * i)));
}

}  // namespace

Registry load(const std::filesystem::path& path) {
    std::ifstream f(path, std::ios::binary);
    if (!f) return {};
    std::vector<uint8_t> d((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    if (d.size() < 20 || std::memcmp(d.data(), "\0PSF", 4) != 0) return {};
    uint32_t keys = le32(&d[8]), data = le32(&d[12]), count = le32(&d[16]);
    if (20 + 16ull * count > d.size() || keys > d.size() || data > d.size()) return {};
    Registry r;
    for (uint32_t i = 0; i < count; i++) {
        const uint8_t* e = &d[20 + 16 * i];
        uint32_t key_at = keys + le16(e), len = le32(e + 4), max = le32(e + 8), at = data + le32(e + 12);
        if (key_at >= d.size() || at + std::max(len, max) > d.size() + 0ull) continue;
        std::string key(reinterpret_cast<const char*>(&d[key_at]), strnlen(reinterpret_cast<const char*>(&d[key_at]), d.size() - key_at));
        Value v;
        v.kind = static_cast<Value::Kind>(le16(e + 2));
        v.max_size = max;
        if (v.kind == Value::kInteger) {
            v.integer = le32(&d[at]);
        } else {
            const char* s = reinterpret_cast<const char*>(&d[at]);
            v.text = v.kind == Value::kString ? std::string(s, strnlen(s, len)) : std::string(s, len);
            v.raw.assign(s, std::max(len, max));
            v.raw_length = len;
        }
        r[key] = std::move(v);
    }
    return r;
}

std::vector<uint8_t> save(const Registry& registry) {
    // Key table, then data table, both 4-byte aligned.
    std::vector<uint8_t> key_table, data_table, index;
    for (const auto& [key, v] : registry) {
        uint32_t len, max;
        const bool keep_raw = v.kind != Value::kInteger && !v.raw.empty() && v.raw.size() % 4 == 0 &&
                              v.raw.size() >= v.max_size && v.raw_length <= v.raw.size() &&
                              v.text == (v.kind == Value::kString
                                             ? std::string(v.raw.data(), strnlen(v.raw.data(), v.raw_length))
                                             : v.raw.substr(0, v.raw_length));
        if (keep_raw) {
            len = v.raw_length;
            max = static_cast<uint32_t>(v.raw.size());
        } else if (v.kind == Value::kInteger) {
            len = max = 4;
        } else {
            len = static_cast<uint32_t>(v.text.size()) + (v.kind == Value::kString ? 1 : 0);
            max = std::max(v.max_size, len);
            max = (max + 3) & ~3u;
            len = std::min(len, max);
        }
        put16(index, static_cast<uint16_t>(key_table.size()));
        put16(index, v.kind);
        put32(index, len);
        put32(index, max);
        put32(index, static_cast<uint32_t>(data_table.size()));
        key_table.insert(key_table.end(), key.begin(), key.end());
        key_table.push_back(0);
        size_t at = data_table.size();
        data_table.resize(at + max, 0);
        if (keep_raw) {
            std::memcpy(&data_table[at], v.raw.data(), max);
        } else if (v.kind == Value::kInteger) {
            for (int i = 0; i < 4; i++) data_table[at + i] = static_cast<uint8_t>(v.integer >> (8 * i));
        } else {
            std::memcpy(&data_table[at], v.text.data(), std::min<size_t>(v.text.size(), max));
        }
    }
    key_table.resize((key_table.size() + 3) & ~size_t{3}, 0);
    std::vector<uint8_t> out = {0, 'P', 'S', 'F'};
    put32(out, 0x101);
    uint32_t key_start = static_cast<uint32_t>(20 + index.size());
    put32(out, key_start);
    put32(out, key_start + static_cast<uint32_t>(key_table.size()));
    put32(out, static_cast<uint32_t>(registry.size()));
    out.insert(out.end(), index.begin(), index.end());
    out.insert(out.end(), key_table.begin(), key_table.end());
    out.insert(out.end(), data_table.begin(), data_table.end());
    return out;
}

std::string get_string(const Registry& r, const std::string& key) {
    auto it = r.find(key);
    return it == r.end() || it->second.kind == Value::kInteger ? std::string() : it->second.text;
}

uint32_t get_integer(const Registry& r, const std::string& key, uint32_t fallback) {
    auto it = r.find(key);
    return it == r.end() || it->second.kind != Value::kInteger ? fallback : it->second.integer;
}

}  // namespace psf
