"""Tests for tools/ps3_elf_inspect.py using a synthetic PPU ELF built in memory (no game files)."""
import contextlib
import io
import os
import struct
import sys
import tempfile
import unittest

sys.path.insert(0, os.path.join(os.path.dirname(__file__), "..", "tools"))
import ps3_elf_inspect as pi  # noqa: E402

BASE = 0x10000  # the single PT_LOAD maps the whole file at this address


class Builder:
    def __init__(self, start: int):
        self.buf = bytearray(start)

    def put(self, data: bytes, align: int = 4) -> int:
        while len(self.buf) % align:
            self.buf.append(0)
        off = len(self.buf)
        self.buf += data
        return off

    def addr(self, off: int) -> int:
        return BASE + off


def spu_elf() -> bytes:
    payload = b"\x40\x80\x00\x03" * 4
    header = bytearray(52)
    header[:7] = b"\x7fELF\x01\x02\x01"
    struct.pack_into(">HHIIIIIHHHHHH", header, 16, 2, pi.EM_SPU, 1, 0x80, 52, 0, 0, 52, 32, 1, 40, 0, 0)
    phdr = struct.pack(">IIIIIIII", 1, 84, 0x80, 0x80, len(payload), len(payload), 5, 0x80)
    return bytes(header) + phdr + payload


def build_elf() -> bytes:
    b = Builder(0x200)
    name = b.put(b"cellGcmSys\0")
    fnids = [pi.nid("cellGcmInitBody"), pi.nid("cellGcmGetConfiguration")]
    nids = b.put(struct.pack(">II", *fnids))
    stubs = b.put(struct.pack(">II", 0x20000, 0x20020))
    vnids = b.put(struct.pack(">I", pi.nid("some_variable")))
    stub = b.put(
        struct.pack(">BBHHHHHBBHIIIIIII", 0x2C, 0, 1, 0x0009, 2, 1, 0, 0, 0, 0,
                    b.addr(name), b.addr(nids), b.addr(stubs), b.addr(vnids), 0, 0, 0)
    )
    ent_nids = b.put(struct.pack(">I", pi.nid("module_start")))
    ent = b.put(struct.pack(">BBHHHHHBBHIII", 0x1C, 0, 1, 0x8000, 1, 0, 0, 0, 0, 0, 0, b.addr(ent_nids), 0))
    proc_param = b.put(struct.pack(">IIIIiIIII", 0x24, pi.PROC_PARAM_MAGIC, 0x330, 0x400001, 1001, 0x100000,
                                   0x100000, 0, 0))
    prx_param = b.put(struct.pack(">IIIIIIIIHHI", 0x28, pi.PROC_PRX_MAGIC, 4, 0,
                                  b.addr(ent), b.addr(ent) + 0x1C, b.addr(stub), b.addr(stub) + 0x2C, 1, 0, 0))
    b.put(spu_elf(), 16)
    shstrtab = b.put(b"\0.opd\0.shstrtab\0")
    opd = b.put(b"\0" * 24, 8)
    shoff = b.put(b"\0" * 64 * 3, 8)

    data = b.buf
    total = len(data)
    data[:16] = b"\x7fELF\x02\x02\x01\x66" + b"\0" * 8
    struct.pack_into(">HHIQQQIHHHHHH", data, 16, 2, pi.EM_PPC64, 1, BASE + 0x200, 64, shoff, 0, 64, 56, 3, 64,
                     3, 2)
    phdrs = [
        (pi.PT_LOAD, 5, 0, BASE, BASE, total, total, 0x10000),
        (pi.PT_PROC_PARAM, 4, proc_param, b.addr(proc_param), 0, 0x24, 0x24, 4),
        (pi.PT_PROC_PRX, 4, prx_param, b.addr(prx_param), 0, 0x28, 0x28, 4),
    ]
    for i, ph in enumerate(phdrs):
        struct.pack_into(">IIQQQQQQ", data, 64 + i * 56, *ph)
    sections = [
        (0,) * 10,
        (1, 1, 6, BASE + opd, opd, 24, 0, 0, 8, 0),
        (6, 3, 0, 0, shstrtab, 16, 0, 0, 1, 0),
    ]
    for i, sh in enumerate(sections):
        struct.pack_into(">IIQQQQIIQQ", data, shoff + i * 64, *sh)
    return bytes(data)


class NidTest(unittest.TestCase):
    def test_known_nids(self):
        self.assertEqual(pi.nid("sys_process_exit"), 0xE6F2C1E7)
        self.assertEqual(pi.nid("sys_initialize_tls"), 0x744680A2)


class InspectTest(unittest.TestCase):
    def setUp(self):
        self.report = pi.inspect("synthetic", build_elf())

    def test_header(self):
        self.assertEqual(self.report.type, "ET_EXEC")
        self.assertEqual(self.report.entry, BASE + 0x200)
        self.assertEqual([s.type for s in self.report.segments], ["PT_LOAD", "PT_PROC_PARAM", "PT_PROC_PRX"])

    def test_proc_param(self):
        self.assertEqual(self.report.proc_param["sdk_version"], "0x400001")
        self.assertEqual(self.report.proc_param["primary_stack_size"], 0x100000)

    def test_imports(self):
        (lib,) = self.report.imports
        self.assertEqual(lib.name, "cellGcmSys")
        self.assertEqual(lib.functions, [pi.nid("cellGcmInitBody"), pi.nid("cellGcmGetConfiguration")])
        self.assertEqual(lib.function_stubs, [0x20000, 0x20020])
        self.assertEqual(lib.variables, [pi.nid("some_variable")])

    def test_exports(self):
        (lib,) = self.report.exports
        self.assertEqual(lib.name, "")
        self.assertEqual(lib.functions, [pi.nid("module_start")])

    def test_sections_and_opd(self):
        self.assertEqual([s.name for s in self.report.sections], [".opd", ".shstrtab"])
        self.assertEqual(self.report.opd_entries, 3)

    def test_stack_size_code(self):
        data = bytearray(build_elf())
        off = data.find(struct.pack(">I", pi.PROC_PARAM_MAGIC))
        struct.pack_into(">I", data, off + 16, 0x40)
        self.assertEqual(pi.inspect("x", bytes(data)).proc_param["primary_stack_size"], 128 << 10)

    def test_opd_without_section_names(self):
        data = bytearray(build_elf())
        start = data.find(b"\0.opd\0.shstrtab\0")
        data[start : start + 16] = b"\0" * 16
        # Point the entry descriptor into the .opd section, as on a real executable.
        report = pi.inspect("x", bytes(data))
        opd = report.sections[0]
        struct.pack_into(">Q", data, 24, opd.addr + 8)
        report = pi.inspect("x", bytes(data))
        self.assertEqual([s.name for s in report.sections], ["", ""])
        self.assertEqual(report.opd_entries, 3)

    def test_spu_images(self):
        (spu,) = self.report.spu_images
        self.assertEqual(spu.entry, 0x80)
        self.assertEqual(spu.size, 84 + 16)


class RejectTest(unittest.TestCase):
    def test_self_container(self):
        with self.assertRaisesRegex(pi.InspectError, "SELF"):
            pi.inspect("x", b"SCE\x00" + b"\0" * 60)

    def test_not_elf(self):
        with self.assertRaisesRegex(pi.InspectError, "not an ELF"):
            pi.inspect("x", b"\0" * 64)


class CliTest(unittest.TestCase):
    def run_cli(self, *args):
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            code = pi.main(list(args))
        return code, out.getvalue()

    def test_text_and_json(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = os.path.join(tmp, "eboot.elf")
            names = os.path.join(tmp, "names.txt")
            with open(path, "wb") as f:
                f.write(build_elf())
            with open(names, "w", encoding="utf-8") as f:
                f.write("cellGcmInitBody\n")
            code, text = self.run_cli(path, "--symbols", "--names", names)
            self.assertEqual(code, 0)
            self.assertIn("cellGcmSys", text)
            self.assertIn("cellGcmInitBody", text)
            self.assertIn("Embedded SPU programs: 1", text)
            code, text = self.run_cli(path, "--json")
            self.assertEqual(code, 0)
            self.assertIn('"name": "cellGcmSys"', text)

    def test_nid(self):
        code, text = self.run_cli("--nid", "sys_process_exit")
        self.assertEqual((code, text.strip()), (0, "0xe6f2c1e7"))


if __name__ == "__main__":
    unittest.main()
