#include "elf.hpp"

#include <stdexcept>

namespace recomp {

namespace {

constexpr uint32_t PT_LOAD = 1;
constexpr uint32_t PT_PROC_PRX = 0x60000002;
constexpr uint32_t PROC_PRX_MAGIC = 0x1B434CEC;
constexpr uint16_t EM_PPC64 = 21;

uint16_t be16(const uint8_t* p) { return uint16_t(p[0] << 8 | p[1]); }
uint32_t be32(const uint8_t* p) { return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3]; }
uint64_t be64(const uint8_t* p) { return uint64_t(be32(p)) << 32 | be32(p + 4); }

}  // namespace

Elf::Elf(std::vector<uint8_t> data) : data_(std::move(data)) {
    const uint8_t* d = data_.data();
    if (data_.size() < 64) throw std::runtime_error("file too small");
    if (d[0] == 'S' && d[1] == 'C' && d[2] == 'E' && d[3] == 0)
        throw std::runtime_error("signed SELF container: the recompiler needs the decrypted ELF");
    if (d[0] != 0x7f || d[1] != 'E' || d[2] != 'L' || d[3] != 'F') throw std::runtime_error("not an ELF file");
    if (d[4] != 2 || d[5] != 2) throw std::runtime_error("not a 64-bit big-endian ELF");
    if (be16(d + 18) != EM_PPC64) throw std::runtime_error("not a PPC64 executable");

    entry_ = be64(d + 24);
    uint64_t phoff = be64(d + 32), shoff = be64(d + 40);
    uint16_t phentsize = be16(d + 54), phnum = be16(d + 56);
    uint16_t shentsize = be16(d + 58), shnum = be16(d + 60);

    for (unsigned i = 0; i < phnum; i++) {
        uint64_t off = phoff + uint64_t(i) * phentsize;
        if (off + 56 > data_.size()) throw std::runtime_error("program header outside the file");
        const uint8_t* p = d + off;
        segments_.push_back({be32(p), be32(p + 4), be64(p + 8), be64(p + 16), be64(p + 32), be64(p + 40)});
    }
    for (unsigned i = 1; shoff && i < shnum; i++) {
        uint64_t off = shoff + uint64_t(i) * shentsize;
        if (off + 64 > data_.size()) break;
        const uint8_t* s = d + off;
        sections_.push_back({be32(s + 4), be64(s + 8), be64(s + 16), be64(s + 24), be64(s + 32)});
    }
    load_imports();
}

std::optional<uint64_t> Elf::offset_of(uint64_t vaddr, uint64_t size) const {
    for (const Segment& s : segments_) {
        if (s.type == PT_LOAD && vaddr >= s.vaddr && vaddr + size <= s.vaddr + s.filesz) {
            return s.offset + (vaddr - s.vaddr);
        }
    }
    return std::nullopt;
}

std::optional<uint32_t> Elf::read32(uint64_t vaddr) const {
    auto off = offset_of(vaddr, 4);
    if (!off) return std::nullopt;
    return be32(data_.data() + *off);
}

std::string Elf::read_cstr(uint64_t vaddr) const {
    auto off = offset_of(vaddr, 1);
    if (!off) return {};
    std::string out;
    for (uint64_t i = *off; i < data_.size() && data_[i]; i++) out.push_back(char(data_[i]));
    return out;
}

void Elf::load_imports() {
    for (const Segment& s : segments_) {
        if (s.type != PT_PROC_PRX || s.filesz < 32) continue;
        const uint8_t* p = data_.data() + s.offset;
        if (be32(p + 4) != PROC_PRX_MAGIC) throw std::runtime_error("PT_PROC_PRX has a bad magic");
        uint32_t start = be32(p + 24), end = be32(p + 28);
        for (uint32_t addr = start; addr < end;) {
            auto off = offset_of(addr, 0x2C);
            if (!off) throw std::runtime_error("import table outside the file");
            const uint8_t* e = data_.data() + *off;
            uint8_t size = e[0];
            if (size == 0) throw std::runtime_error("import table entry of size 0");
            uint16_t num_func = be16(e + 6);
            std::string name = read_cstr(be32(e + 16));
            uint32_t nids = be32(e + 20), stubs = be32(e + 24);
            for (uint32_t i = 0; i < num_func; i++) {
                auto nid = read32(nids + 4 * i);
                auto stub = read32(stubs + 4 * i);
                if (!nid || !stub) throw std::runtime_error("import NID or stub table outside the file");
                imports_.push_back({name, *nid, *stub});
            }
            addr += size;
        }
    }
}

}  // namespace recomp
