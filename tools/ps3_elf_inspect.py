#!/usr/bin/env python3
"""Inspector for PS3 PPU executables (EBOOT.ELF / .prx already decrypted and readable on disk).

Lists the header, segments, sections, process parameters, imported libraries and functions (by NID),
exported libraries, and the SPU programs embedded in the file. It decrypts nothing: if the file is still a
signed SELF container, it says so and exits.

Usage:
    python tools/ps3_elf_inspect.py EBOOT.ELF [--json] [--symbols] [--names names.txt]
    python tools/ps3_elf_inspect.py --nid cellGcmInitBody
"""
from __future__ import annotations

import argparse
import hashlib
import json
import struct
import sys
from dataclasses import asdict, dataclass, field

# --- Constants ------------------------------------------------------------------------------

ELF_MAGIC = b"\x7fELF"
SELF_MAGIC = b"SCE\x00"

EM_PPC64 = 21
EM_SPU = 23

E_TYPES = {
    0x0002: "ET_EXEC",
    0x0003: "ET_DYN",
    0xFFA4: "ET_SCE_PPURELEXEC",
    0xFFA5: "ET_SCE_PPURELPRX",
}

PT_LOAD = 1
PT_TLS = 7
PT_PROC_PARAM = 0x60000001
PT_PROC_PRX = 0x60000002
P_TYPES = {
    0: "PT_NULL",
    1: "PT_LOAD",
    2: "PT_DYNAMIC",
    3: "PT_INTERP",
    4: "PT_NOTE",
    6: "PT_PHDR",
    7: "PT_TLS",
    PT_PROC_PARAM: "PT_PROC_PARAM",
    PT_PROC_PRX: "PT_PROC_PRX",
    0x700000A4: "PT_SCE_PPURELA",
    0x700000A8: "PT_SCE_SEGSYM",
}

PROC_PARAM_MAGIC = 0x13BCC5F6
PROC_PRX_MAGIC = 0x1B434CEC

# sys_process_param stores the primary stack size either in bytes or as one of these codes
# (SYS_PROCESS_PRIMARY_STACK_SIZE_*).
STACK_SIZE_CODES = {0x10: 32 << 10, 0x20: 64 << 10, 0x30: 96 << 10, 0x40: 128 << 10, 0x50: 256 << 10,
                    0x60: 512 << 10, 0x70: 1 << 20}

# Suffix appended to a name before hashing it into a 32-bit NID (function or variable ID).
NID_SUFFIX = bytes.fromhex("6759659904250490566427499489741A")


def nid(name: str) -> int:
    """32-bit PS3 NID of a function or variable name."""
    return struct.unpack("<I", hashlib.sha1(name.encode() + NID_SUFFIX).digest()[:4])[0]


class InspectError(Exception):
    pass


# --- Data model -----------------------------------------------------------------------------


@dataclass
class Segment:
    index: int
    type: str
    flags: str
    offset: int
    vaddr: int
    filesz: int
    memsz: int


@dataclass
class Section:
    name: str
    type: int
    addr: int
    offset: int
    size: int


@dataclass
class Library:
    name: str
    version: int
    attributes: int
    functions: list[int] = field(default_factory=list)
    variables: list[int] = field(default_factory=list)
    function_stubs: list[int] = field(default_factory=list)


@dataclass
class SpuImage:
    offset: int
    size: int
    entry: int
    segments: int


@dataclass
class Report:
    path: str
    sha256: str
    size: int
    type: str
    entry: int
    segments: list[Segment] = field(default_factory=list)
    sections: list[Section] = field(default_factory=list)
    proc_param: dict | None = None
    opd_entries: int | None = None
    imports: list[Library] = field(default_factory=list)
    exports: list[Library] = field(default_factory=list)
    spu_images: list[SpuImage] = field(default_factory=list)


# --- Parsing --------------------------------------------------------------------------------


class Ps3Elf:
    def __init__(self, data: bytes):
        self.data = data
        if data[:4] == SELF_MAGIC:
            raise InspectError("signed SELF container: this tool needs the decrypted ELF")
        if data[:4] != ELF_MAGIC:
            raise InspectError("not an ELF file")
        if data[4] != 2 or data[5] != 2:
            raise InspectError("not a 64-bit big-endian ELF (expected a PS3 PPU executable)")
        (
            self.e_type,
            self.e_machine,
            _version,
            self.e_entry,
            self.e_phoff,
            self.e_shoff,
            _flags,
            _ehsize,
            self.e_phentsize,
            self.e_phnum,
            self.e_shentsize,
            self.e_shnum,
            self.e_shstrndx,
        ) = struct.unpack_from(">HHIQQQIHHHHHH", data, 16)
        if self.e_machine != EM_PPC64:
            raise InspectError(f"e_machine is {self.e_machine}, expected {EM_PPC64} (PPC64)")
        self.phdrs = [
            struct.unpack_from(">IIQQQQQQ", data, self.e_phoff + i * self.e_phentsize)
            for i in range(self.e_phnum)
        ]

    # Virtual address -> file offset, through the PT_LOAD segments.
    def offset_of(self, vaddr: int) -> int | None:
        for p_type, _flags, p_offset, p_vaddr, _paddr, p_filesz, _memsz, _align in self.phdrs:
            if p_type == PT_LOAD and p_vaddr <= vaddr < p_vaddr + p_filesz:
                return p_offset + (vaddr - p_vaddr)
        return None

    def u32_at(self, vaddr: int) -> int:
        off = self.offset_of(vaddr)
        if off is None or off + 4 > len(self.data):
            raise InspectError(f"address {vaddr:#x} is outside the file")
        return struct.unpack_from(">I", self.data, off)[0]

    def cstr_at(self, vaddr: int) -> str:
        off = self.offset_of(vaddr)
        if off is None:
            raise InspectError(f"address {vaddr:#x} is outside the file")
        end = self.data.find(b"\0", off)
        return self.data[off : end if end >= 0 else len(self.data)].decode("ascii", "replace")

    def segments(self) -> list[Segment]:
        out = []
        for i, (p_type, p_flags, p_offset, p_vaddr, _paddr, p_filesz, p_memsz, _align) in enumerate(
            self.phdrs
        ):
            flags = "".join(c if p_flags & bit else "-" for c, bit in (("r", 4), ("w", 2), ("x", 1)))
            out.append(
                Segment(i, P_TYPES.get(p_type, f"{p_type:#x}"), flags, p_offset, p_vaddr, p_filesz, p_memsz)
            )
        return out

    def sections(self) -> list[Section]:
        if not self.e_shoff or not self.e_shnum:
            return []
        raw = [
            struct.unpack_from(">IIQQQQIIQQ", self.data, self.e_shoff + i * self.e_shentsize)
            for i in range(self.e_shnum)
        ]
        strtab_off = raw[self.e_shstrndx][4] if self.e_shstrndx < len(raw) else 0

        def name(off: int) -> str:
            start = strtab_off + off
            end = self.data.find(b"\0", start)
            return self.data[start:end].decode("ascii", "replace")

        return [Section(name(sh[0]), sh[1], sh[3], sh[4], sh[5]) for sh in raw[1:]]

    def segment_data(self, p_type: int) -> bytes | None:
        for t, _flags, p_offset, _vaddr, _paddr, p_filesz, _memsz, _align in self.phdrs:
            if t == p_type:
                return self.data[p_offset : p_offset + p_filesz]
        return None

    def proc_param(self) -> dict | None:
        raw = self.segment_data(PT_PROC_PARAM)
        if not raw or len(raw) < 32:
            return None
        size, magic, version, sdk, prio, stack, page = struct.unpack_from(">IIIIiII", raw)
        if magic != PROC_PARAM_MAGIC:
            return {"error": f"bad magic {magic:#x}"}
        return {
            "size": size,
            "version": version,
            "sdk_version": f"{sdk:#x}",
            "primary_priority": prio,
            "primary_stack_size": STACK_SIZE_CODES.get(stack, stack),
            "malloc_page_size": page,
        }

    def _libraries(self, start: int, end: int, imports: bool) -> list[Library]:
        libs = []
        addr = start
        while addr < end:
            off = self.offset_of(addr)
            if off is None:
                raise InspectError(f"library table entry at {addr:#x} is outside the file")
            size = self.data[off]
            if size == 0:
                raise InspectError(f"library table entry at {addr:#x} has size 0")
            version, attributes, num_func, num_var, _num_tls = struct.unpack_from(">HHHHH", self.data, off + 2)
            name_ptr, nids_ptr, addrs_ptr = struct.unpack_from(">III", self.data, off + 16)
            lib = Library(self.cstr_at(name_ptr) if name_ptr else "", version, attributes)
            lib.functions = [self.u32_at(nids_ptr + 4 * i) for i in range(num_func)]
            if imports:
                lib.function_stubs = [self.u32_at(addrs_ptr + 4 * i) for i in range(num_func)]
                vnids_ptr = struct.unpack_from(">I", self.data, off + 28)[0]
                lib.variables = [self.u32_at(vnids_ptr + 4 * i) for i in range(num_var)]
            else:
                lib.variables = [self.u32_at(nids_ptr + 4 * (num_func + i)) for i in range(num_var)]
            libs.append(lib)
            addr += size
        return libs

    def libraries(self) -> tuple[list[Library], list[Library]]:
        raw = self.segment_data(PT_PROC_PRX)
        if not raw or len(raw) < 32:
            return [], []
        _size, magic, _version, _unk, ent_start, ent_end, stub_start, stub_end = struct.unpack_from(
            ">IIIIIIII", raw
        )
        if magic != PROC_PRX_MAGIC:
            raise InspectError(f"PT_PROC_PRX has bad magic {magic:#x}")
        return self._libraries(stub_start, stub_end, True), self._libraries(ent_start, ent_end, False)


def find_spu_images(data: bytes) -> list[SpuImage]:
    """Embedded SPU programs: 32-bit big-endian ELF images with e_machine EM_SPU."""
    out = []
    pos = data.find(b"\x7fELF\x01\x02\x01")
    while pos >= 0:
        if pos + 52 <= len(data):
            e_machine, = struct.unpack_from(">H", data, pos + 18)
            if e_machine == EM_SPU:
                entry, phoff, shoff = struct.unpack_from(">III", data, pos + 24)
                phentsize, phnum, shentsize, shnum = struct.unpack_from(">HHHH", data, pos + 42)
                size = shoff + shnum * shentsize if shoff else 0
                for i in range(phnum):
                    p = pos + phoff + i * phentsize
                    if p + 32 > len(data):
                        break
                    _t, p_offset, _va, _pa, p_filesz = struct.unpack_from(">IIIII", data, p)
                    size = max(size, p_offset + p_filesz)
                out.append(SpuImage(pos, size, entry, phnum))
        pos = data.find(b"\x7fELF\x01\x02\x01", pos + 1)
    return out


def inspect(path: str, data: bytes) -> Report:
    elf = Ps3Elf(data)
    sections = elf.sections()
    # Decrypted SELFs keep the section headers but not their name table, so when there is no section
    # called .opd, take the section that holds the entry point: e_entry always points to a descriptor.
    opd = next((s for s in sections if s.name == ".opd"), None) or next(
        (s for s in sections if s.addr <= elf.e_entry < s.addr + s.size), None
    )
    imports, exports = elf.libraries()
    return Report(
        path=path,
        sha256=hashlib.sha256(data).hexdigest(),
        size=len(data),
        type=E_TYPES.get(elf.e_type, f"{elf.e_type:#x}"),
        entry=elf.e_entry,
        segments=elf.segments(),
        sections=sections,
        proc_param=elf.proc_param(),
        # PS3 function descriptors are 8 bytes: 32-bit code address + 32-bit TOC.
        opd_entries=opd.size // 8 if opd else None,
        imports=imports,
        exports=exports,
        spu_images=find_spu_images(data),
    )


# --- Output ---------------------------------------------------------------------------------


def load_names(path: str) -> dict[int, str]:
    names = {}
    with open(path, encoding="utf-8") as f:
        for line in f:
            line = line.strip()
            if line and not line.startswith("#"):
                names[nid(line)] = line
    return names


def print_report(r: Report, symbols: bool, names: dict[int, str]) -> None:
    print(f"File:    {r.path}")
    print(f"SHA-256: {r.sha256}")
    print(f"Size:    {r.size} bytes")
    print(f"Type:    {r.type}, entry descriptor {r.entry:#x}")
    if r.proc_param:
        print(f"Process: {r.proc_param}")
    print("\nSegments:")
    for s in r.segments:
        print(f"  [{s.index:2}] {s.type:<16} {s.flags} off={s.offset:#010x} vaddr={s.vaddr:#010x} "
              f"filesz={s.filesz:#x} memsz={s.memsz:#x}")
    if r.sections:
        print(f"\nSections: {len(r.sections)}")
        for s in r.sections:
            print(f"  {s.name or '(no name)':<24} addr={s.addr:#010x} size={s.size:#x}")
    if r.opd_entries is not None:
        print(f"\nFunction descriptors (.opd): {r.opd_entries}")
    total = sum(len(lib.functions) for lib in r.imports)
    print(f"\nImported libraries: {len(r.imports)}, functions: {total}")
    for lib in sorted(r.imports, key=lambda l: l.name):
        print(f"  {lib.name:<24} {len(lib.functions):4} functions {len(lib.variables):3} variables")
        if symbols:
            for fn in lib.functions:
                print(f"      {fn:#010x} {names.get(fn, '')}")
    if r.exports:
        print(f"\nExported libraries: {len(r.exports)}")
        for lib in r.exports:
            print(f"  {lib.name or '(module)':<24} {len(lib.functions):4} functions {len(lib.variables):3} variables")
    print(f"\nEmbedded SPU programs: {len(r.spu_images)}")
    for spu in r.spu_images:
        print(f"  off={spu.offset:#010x} size={spu.size:#x} entry={spu.entry:#x} segments={spu.segments}")


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("file", nargs="?", help="decrypted PPU ELF (EBOOT.ELF or .prx)")
    ap.add_argument("--json", action="store_true", help="print the report as JSON")
    ap.add_argument("--symbols", action="store_true", help="list every imported function NID")
    ap.add_argument("--names", help="text file with one function name per line, used to name NIDs")
    ap.add_argument("--nid", metavar="NAME", help="print the NID of NAME and exit")
    args = ap.parse_args(argv)

    if args.nid:
        print(f"{nid(args.nid):#010x}")
        return 0
    if not args.file:
        ap.error("a file is required")
    try:
        with open(args.file, "rb") as f:
            data = f.read()
        report = inspect(args.file, data)
    except (OSError, InspectError, struct.error) as e:
        print(f"error: {e}", file=sys.stderr)
        return 1
    if args.json:
        print(json.dumps(asdict(report), indent=2))
    else:
        print_report(report, args.symbols, load_names(args.names) if args.names else {})
    return 0


if __name__ == "__main__":
    sys.exit(main())
