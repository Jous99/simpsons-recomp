// Loads the decrypted EBOOT.elf into guest memory: PT_LOAD segments, TLS image and process parameters.
#include <cstring>
#include <fstream>
#include <iterator>
#include <vector>

#include "runtime.h"

namespace rt {

Program g_program;

namespace {

constexpr uint32_t PT_LOAD = 1;
constexpr uint32_t PT_TLS = 7;
constexpr uint32_t PT_PROC_PARAM = 0x60000001;

uint16_t be16(const uint8_t* p) { return uint16_t(p[0] << 8 | p[1]); }
uint32_t be32(const uint8_t* p) { return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3]; }
uint64_t be64(const uint8_t* p) { return uint64_t(be32(p)) << 32 | be32(p + 4); }

// sys_process_param stores the primary stack size either in bytes or as a SYS_PROCESS_PRIMARY_STACK_SIZE code.
uint32_t stack_size(uint32_t v) {
    switch (v) {
    case 0x10: return 32 << 10;
    case 0x20: return 64 << 10;
    case 0x30: return 96 << 10;
    case 0x40: return 128 << 10;
    case 0x50: return 256 << 10;
    case 0x60: return 512 << 10;
    case 0x70: return 1 << 20;
    default: return v;
    }
}

}  // namespace

Program load_program(const std::filesystem::path& path) {
    std::ifstream f(path, std::ios::binary);
    if (!f) fatal("cannot open %s", path.string().c_str());
    std::vector<uint8_t> data{std::istreambuf_iterator<char>(f), {}};
    const uint8_t* d = data.data();
    if (data.size() < 64 || std::memcmp(d, "\x7f" "ELF", 4) != 0)
        fatal("%s is not a decrypted ELF (a signed SELF must be decrypted first)", path.string().c_str());

    Program p;
    p.entry_opd = static_cast<uint32_t>(be64(d + 24));
    uint64_t phoff = be64(d + 32);
    uint16_t phentsize = be16(d + 54), phnum = be16(d + 56);

    for (unsigned i = 0; i < phnum; i++) {
        const uint8_t* ph = d + phoff + uint64_t(i) * phentsize;
        uint32_t type = be32(ph);
        uint64_t offset = be64(ph + 8), vaddr = be64(ph + 16), filesz = be64(ph + 32), memsz = be64(ph + 40);
        if (offset + filesz > data.size()) fatal("segment %u is outside the file", i);
        if (type == PT_LOAD && memsz) {
            commit(static_cast<uint32_t>(vaddr), static_cast<uint32_t>(memsz));
            std::memcpy(ppu::host(vaddr), d + offset, filesz);
            log("segment %u: 0x%08llx-0x%08llx (%llu bytes from the file)", i, vaddr, vaddr + memsz, filesz);
        } else if (type == PT_TLS) {
            p.tls_image = static_cast<uint32_t>(vaddr);
            p.tls_filesz = static_cast<uint32_t>(filesz);
            p.tls_memsz = static_cast<uint32_t>(memsz);
        } else if (type == PT_PROC_PARAM && filesz >= 28) {
            const uint8_t* pp = d + offset;
            p.sdk_version = be32(pp + 12);
            p.primary_priority = static_cast<int32_t>(be32(pp + 16));
            p.primary_stack_size = stack_size(be32(pp + 20));
            p.malloc_page_size = be32(pp + 24);
        }
    }
    log("entry descriptor 0x%08x, TLS image 0x%08x (%u/%u bytes), primary stack %u KB, SDK 0x%x", p.entry_opd,
        p.tls_image, p.tls_filesz, p.tls_memsz, p.primary_stack_size >> 10, p.sdk_version);
    return p;
}

}  // namespace rt
