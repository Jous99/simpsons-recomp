// Loader for decrypted PS3 PPU executables (ELF64, big-endian, EM_PPC64).
#pragma once

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace recomp {

struct Segment {
    uint32_t type;
    uint32_t flags;
    uint64_t offset;
    uint64_t vaddr;
    uint64_t filesz;
    uint64_t memsz;
};

struct Section {
    uint32_t type;
    uint64_t flags;
    uint64_t addr;
    uint64_t offset;
    uint64_t size;
    bool executable() const { return flags & 4; }  // SHF_EXECINSTR
};

struct Import {
    std::string library;
    uint32_t nid;
    uint32_t stub;  // address of the trampoline in the game's code that calls this function
};

class Elf {
public:
    explicit Elf(std::vector<uint8_t> data);

    std::optional<uint32_t> read32(uint64_t vaddr) const;
    std::string read_cstr(uint64_t vaddr) const;

    uint64_t entry_descriptor() const { return entry_; }
    const std::vector<Segment>& segments() const { return segments_; }
    const std::vector<Section>& sections() const { return sections_; }
    const std::vector<Import>& imports() const { return imports_; }

private:
    std::optional<uint64_t> offset_of(uint64_t vaddr, uint64_t size) const;
    void load_imports();

    std::vector<uint8_t> data_;
    uint64_t entry_ = 0;
    std::vector<Segment> segments_;
    std::vector<Section> sections_;
    std::vector<Import> imports_;
};

}  // namespace recomp
