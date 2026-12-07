#include "translate.hpp"

#include <format>
#include <optional>
#include <vector>

namespace recomp {

uint64_t rotate_mask(unsigned mb, unsigned me) {
    uint64_t from = ~uint64_t{0} >> mb;
    uint64_t to = ~uint64_t{0} << (63 - me);
    return mb <= me ? (from & to) : (from | to);
}

std::string function_name(uint32_t addr) { return std::format("sub_{:08X}", addr); }

namespace {

// --- Instruction fields --------------------------------------------------------------------------

struct Insn {
    uint32_t raw;
    unsigned opcd() const { return raw >> 26; }
    unsigned rd() const { return (raw >> 21) & 31; }  // also rs, bo, bf<<2|l, to
    unsigned ra() const { return (raw >> 16) & 31; }  // also bi
    unsigned rb() const { return (raw >> 11) & 31; }  // also sh
    unsigned mb() const { return (raw >> 6) & 31; }
    unsigned me() const { return (raw >> 1) & 31; }
    bool rc() const { return raw & 1; }
    bool oe() const { return (raw >> 10) & 1; }
    int32_t simm() const { return int16_t(raw & 0xffff); }
    uint32_t uimm() const { return raw & 0xffff; }
    int32_t ds() const { return int16_t(raw & 0xfffc); }
    unsigned xo10() const { return (raw >> 1) & 0x3ff; }
    unsigned xo9() const { return (raw >> 1) & 0x1ff; }
    unsigned crf_d() const { return (raw >> 23) & 7; }
    unsigned crf_s() const { return (raw >> 18) & 7; }
    bool l() const { return (raw >> 21) & 1; }
    unsigned sh64() const { return ((raw >> 11) & 31) | (((raw >> 1) & 1) << 5); }
    unsigned mbe64() const { return ((raw >> 6) & 31) | (((raw >> 5) & 1) << 5); }
    unsigned spr() const { return ((raw >> 16) & 31) | (((raw >> 11) & 31) << 5); }
};

std::string R(unsigned n) { return std::format("ctx.r[{}]", n); }
std::string RA0(unsigned n) { return n ? R(n) : "0ULL"; }
std::string F(unsigned n) { return std::format("ctx.f[{}]", n); }
std::string hex(uint64_t v) { return std::format("0x{:X}ULL", v); }
std::string sim(int64_t v) { return std::format("{}LL", v); }

class Translator {
public:
    Translator(const Program& p, const Function& fn, Stats& stats) : p_(p), fn_(fn), stats_(stats) {}

    void collect_labels() {
        for (uint32_t a = fn_.start; a < fn_.end; a += 4) {
            if (data_.count(a)) continue;
            Insn i{fetch(a)};
            std::optional<uint32_t> target;
            if (i.opcd() == 18 && !(i.raw & 1)) target = branch_target(i, a);
            if (i.opcd() == 16 && !(i.raw & 1)) target = branch_target(i, a);
            if (target && local(*target)) labels_.insert(*target);
            if (i.raw == kBctr) find_jump_table(a);
        }
    }

    // The compiler places switch tables right after the bctr that uses them: one signed 32-bit offset per
    // case, relative to the start of the table (cases before the table have negative offsets). Read entries
    // while they point inside this function on an instruction boundary, then accept the table only if no
    // target lands inside the table itself.
    void find_jump_table(uint32_t bctr) {
        uint32_t base = bctr + 4;
        std::vector<uint32_t> targets;
        for (uint32_t a = base; a < fn_.end; a += 4) {
            int32_t offset = int32_t(fetch(a));
            uint32_t target = base + uint32_t(offset);
            if (offset == 0 || (offset & 3) || !local(target)) break;
            targets.push_back(target);
        }
        if (targets.empty()) return;
        uint32_t table_end = base + uint32_t(targets.size()) * 4;
        for (uint32_t t : targets) {
            if (t >= base && t < table_end) return;
        }
        for (uint32_t a = base; a < table_end; a += 4) data_.insert(a);
        for (uint32_t t : targets) labels_.insert(t);
        tables_[bctr] = std::move(targets);
    }

    void emit(std::string& out) {
        out += std::format("void {}(ppu::Context& ctx) {{\n", function_name(fn_.start));
        for (uint32_t a = fn_.start; a < fn_.end; a += 4) {
            if (labels_.count(a)) out += std::format("loc_{:08X}:\n", a);
            uint32_t raw = fetch(a);
            if (data_.count(a)) {
                stats_.table_words++;
                out += std::format("    /* {:08X} {:08X} jump table */\n", a, raw);
                continue;
            }
            if (raw == 0) {
                // Zero words are alignment padding between functions, not code.
                stats_.padding++;
                out += std::format("    /* {:08X} padding */ ppu::unimplemented(ctx, 0x{:X}, 0);\n", a, a);
                continue;
            }
            stats_.instructions++;
            std::string body = translate(Insn{raw}, a);
            if (body.empty()) {
                body = std::format("ppu::unimplemented(ctx, 0x{:X}, 0x{:08X});", a, raw);
                stats_.missing[kind(Insn{raw})]++;
            } else {
                stats_.translated++;
            }
            out += std::format("    /* {:08X} {:08X} */ {{ {} }}\n", a, raw, body);
        }
        // Falling off the end continues in the next function.
        if (p_.starts.count(fn_.end)) {
            out += std::format("    {}(ctx);\n", function_name(fn_.end));
        } else {
            out += std::format("    ppu::unresolved_branch(ctx, 0x{:X}, 0x{:X});\n", fn_.end - 4, fn_.end);
        }
        out += "}\n\n";
    }

private:
    uint32_t fetch(uint32_t a) const { return p_.elf->read32(a).value_or(0); }
    bool local(uint32_t a) const { return a >= fn_.start && a < fn_.end; }

    static uint32_t branch_target(Insn i, uint32_t addr) {
        int64_t disp;
        if (i.opcd() == 18) disp = int32_t(i.raw << 6) >> 6 & ~3;
        else disp = i.ds();
        bool absolute = (i.raw >> 1) & 1;
        return uint32_t(absolute ? disp : addr + disp);
    }

    // Kind of an instruction for the report of what is missing.
    static std::string kind(Insn i) {
        auto named = [](const std::map<unsigned, const char*>& names, unsigned xo, std::string fallback) {
            auto it = names.find(xo);
            return it != names.end() ? std::string(it->second) : fallback;
        };
        static const std::map<unsigned, const char*> fpu_a = {
            {18, "fdiv"}, {20, "fsub"}, {21, "fadd"}, {22, "fsqrt"}, {23, "fsel"}, {24, "fres"}, {25, "fmul"},
            {26, "frsqrte"}, {28, "fmsub"}, {29, "fmadd"}, {30, "fnmsub"}, {31, "fnmadd"}};
        static const std::map<unsigned, const char*> fpu_x = {
            {0, "fcmpu"}, {12, "frsp"}, {14, "fctiw"}, {15, "fctiwz"}, {32, "fcmpo"}, {38, "mtfsb1"}, {40, "fneg"},
            {64, "mcrfs"}, {70, "mtfsb0"}, {72, "fmr"}, {134, "mtfsfi"}, {136, "fnabs"}, {264, "fabs"},
            {583, "mffs"}, {711, "mtfsf"}, {814, "fctid"}, {815, "fctidz"}, {846, "fcfid"}};
        static const std::map<unsigned, const char*> vmx_mem = {
            {6, "lvsl"}, {7, "lvebx"}, {38, "lvsr"}, {39, "lvehx"}, {71, "lvewx"}, {103, "lvx"}, {135, "stvebx"},
            {167, "stvehx"}, {199, "stvewx"}, {231, "stvx"}, {359, "lvxl"}, {487, "stvxl"}, {519, "lvlx"},
            {551, "lvrx"}, {647, "stvlx"}, {679, "stvrx"}};
        static const std::map<unsigned, const char*> vmx_va = {
            {32, "vmhaddshs"}, {33, "vmhraddshs"}, {34, "vmladduhm"}, {36, "vmsumubm"}, {37, "vmsummbm"},
            {38, "vmsumuhm"}, {39, "vmsumuhs"}, {40, "vmsumshm"}, {41, "vmsumshs"}, {42, "vsel"}, {43, "vperm"},
            {44, "vsldoi"}, {46, "vmaddfp"}, {47, "vnmsubfp"}};
        static const std::map<unsigned, const char*> vmx = {
            {0, "vaddubm"}, {10, "vaddfp"}, {12, "vmrghb"}, {64, "vadduhm"}, {74, "vsubfp"}, {76, "vmrghh"},
            {128, "vadduwm"}, {134, "vcmpequw"}, {140, "vmrghw"}, {198, "vcmpeqfp"}, {266, "vrefp"},
            {268, "vmrglb"}, {330, "vrsqrtefp"}, {332, "vmrglh"}, {388, "vslw"}, {394, "vexptefp"},
            {396, "vmrglw"}, {454, "vcmpgefp"}, {458, "vlogefp"}, {522, "vrfin"}, {524, "vspltb"},
            {588, "vsplth"}, {644, "vsrw"}, {652, "vspltw"}, {710, "vcmpgtfp"}, {778, "vcfux"},
            {780, "vspltisb"}, {842, "vcfsx"}, {844, "vspltish"}, {900, "vsraw"}, {906, "vctuxs"},
            {908, "vspltisw"}, {966, "vcmpbfp"}, {970, "vctsxs"}, {1028, "vand"}, {1034, "vmaxfp"},
            {1092, "vandc"}, {1098, "vminfp"}, {1156, "vor"}, {1220, "vxor"}, {1284, "vnor"}};
        switch (i.opcd()) {
        case 4: {
            unsigned va = i.raw & 0x3f;
            if (va >= 32) return "VMX " + named(vmx_va, va, std::format("op4 va={}", va));
            unsigned xo = i.raw & 0x7ff;
            if (xo & 0x400 && named(vmx, xo & 0x3ff, "") .starts_with("vcmp")) xo &= 0x3ff;  // record forms
            return "VMX " + named(vmx, xo, std::format("op4 xo={}", xo));
        }
        case 19: return std::format("op19 xo={}", i.xo10());
        case 31:
            if (vmx_mem.count(i.xo10())) return "VMX " + named(vmx_mem, i.xo10(), "");
            return std::format("op31 xo={}", i.xo10());
        case 30: return std::format("op30 xo={}", (i.raw >> 1) & 0xf);
        case 58: case 62: return std::format("op{} xo={}", i.opcd(), i.raw & 3);
        case 59: return "FPU " + named(fpu_a, (i.raw >> 1) & 0x1f, std::format("op59 xo={}", (i.raw >> 1) & 0x1f)) + "s";
        case 63:
            if (fpu_a.count((i.raw >> 1) & 0x1f)) return "FPU " + named(fpu_a, (i.raw >> 1) & 0x1f, "");
            return "FPU " + named(fpu_x, i.xo10(), std::format("op63 xo={}", i.xo10()));
        default: return std::format("op{}", i.opcd());
        }
    }

    // Code to reach `target`: a jump inside this function, a call or a tail call of another function.
    std::string go(uint32_t target, uint32_t addr, bool link) {
        if (link) {
            std::string set_lr = std::format("ctx.lr = 0x{:X};", addr + 4);
            if (target == addr + 4) return set_lr;  // "bl next; mflr": reads its own address
            if (p_.starts.count(target)) return std::format("{} {}(ctx);", set_lr, function_name(target));
            stats_.unresolved_branches++;
            return std::format("ppu::unresolved_branch(ctx, 0x{:X}, 0x{:X});", addr, target);
        }
        if (local(target)) return std::format("goto loc_{:08X};", target);
        if (p_.starts.count(target)) return std::format("{}(ctx); return;", function_name(target));
        stats_.unresolved_branches++;
        return std::format("ppu::unresolved_branch(ctx, 0x{:X}, 0x{:X});", addr, target);
    }

    // Condition of a bc/bclr/bcctr. `pre` gets the CTR decrement.
    static std::string condition(Insn i, std::string& pre) {
        unsigned bo = i.rd(), bi = i.ra();
        std::string cond;
        if (!(bo & 4)) {
            pre = "ctx.ctr--; ";
            cond = (bo & 2) ? "ctx.ctr == 0" : "ctx.ctr != 0";
        }
        if (!(bo & 16)) {
            std::string c = std::format("{}ctx.cr[{}]", (bo & 8) ? "" : "!", bi);
            cond = cond.empty() ? c : cond + " && " + c;
        }
        return cond;
    }

    static std::string guarded(const std::string& pre, const std::string& cond, const std::string& body) {
        if (cond.empty()) return pre + body;
        return std::format("{}if ({}) {{ {} }}", pre, cond, body);
    }

    static std::string record(Insn i, unsigned reg) {
        return i.rc() ? std::format(" ppu::set_cr0(ctx, {});", R(reg)) : "";
    }

    std::string trap(Insn i, uint32_t addr, const std::string& a, const std::string& b, bool is64) {
        unsigned to = i.rd();
        std::string st = is64 ? "int64_t" : "int32_t", ut = is64 ? "uint64_t" : "uint32_t";
        std::string sa = std::format("({}){}", st, a), sb = std::format("({}){}", st, b);
        std::string ua = std::format("({}){}", ut, a), ub = std::format("({}){}", ut, b);
        std::string cond;
        auto add = [&](const std::string& c) { cond += (cond.empty() ? "" : " || ") + c; };
        if (to & 16) add(sa + " < " + sb);
        if (to & 8) add(sa + " > " + sb);
        if (to & 4) add(sa + " == " + sb);
        if (to & 2) add(ua + " < " + ub);
        if (to & 1) add(ua + " > " + ub);
        if (cond.empty()) return "/* trap never */";
        if (to == 31) return std::format("ppu::trap(ctx, 0x{:X});", addr);
        return std::format("if ({}) ppu::trap(ctx, 0x{:X});", cond, addr);
    }

    // D-form and X-form loads and stores. `update` writes the address back to ra.
    static std::string load(const std::string& fn, const std::string& dst_cast, unsigned rd, unsigned ra,
                            const std::string& ea, bool update, bool fp = false) {
        std::string dst = fp ? F(rd) : R(rd);
        std::string s = std::format("uint64_t ea = {}; {} = {}ppu::{}(ea);", ea, dst, dst_cast, fn);
        if (update) s += std::format(" {} = ea;", R(ra));
        return s;
    }

    static std::string store(const std::string& fn, const std::string& value, unsigned ra, const std::string& ea,
                             bool update) {
        std::string s = std::format("uint64_t ea = {}; ppu::{}(ea, {});", ea, fn, value);
        if (update) s += std::format(" {} = ea;", R(ra));
        return s;
    }

    std::string translate(Insn i, uint32_t addr);
    std::string translate_op19(Insn i, uint32_t addr);
    std::string translate_op31(Insn i, uint32_t addr);
    std::string translate_vmx(Insn i);
    std::string translate_vmx_memory(Insn i);
    std::string translate_fpu(Insn i);

    const Program& p_;
    const Function& fn_;
    Stats& stats_;
    static constexpr uint32_t kBctr = 0x4E800420;

    std::set<uint32_t> labels_;
    std::set<uint32_t> data_;                              // jump table words inside the function
    std::map<uint32_t, std::vector<uint32_t>> tables_;     // bctr address -> case targets
};

std::string Translator::translate(Insn i, uint32_t addr) {
    unsigned rd = i.rd(), ra = i.ra(), rb = i.rb();
    std::string d_ea = std::format("{} + {}", RA0(ra), sim(i.simm()));
    std::string du_ea = std::format("{} + {}", R(ra), sim(i.simm()));
    std::string ds_ea = std::format("{} + {}", RA0(ra), sim(i.ds()));
    std::string dsu_ea = std::format("{} + {}", R(ra), sim(i.ds()));

    switch (i.opcd()) {
    case 2: return trap(i, addr, R(ra), sim(i.simm()), true);   // tdi
    case 3: return trap(i, addr, R(ra), sim(i.simm()), false);  // twi
    case 7: return std::format("{} = (uint64_t)((int64_t){} * {});", R(rd), R(ra), sim(i.simm()));  // mulli
    case 8:  // subfic
        return std::format("{} = ppu::add_carry(~{}, (uint64_t){}, 1, ctx.xer_ca);", R(rd), R(ra), sim(i.simm()));
    case 10:  // cmpli
        return i.l() ? std::format("ppu::set_cr_unsigned(ctx, {}, {}, {});", i.crf_d(), R(ra), hex(i.uimm()))
                     : std::format("ppu::set_cr_unsigned(ctx, {}, (uint32_t){}, {});", i.crf_d(), R(ra), hex(i.uimm()));
    case 11:  // cmpi
        return i.l() ? std::format("ppu::set_cr_signed(ctx, {}, (int64_t){}, {});", i.crf_d(), R(ra), sim(i.simm()))
                     : std::format("ppu::set_cr_signed(ctx, {}, (int32_t){}, {});", i.crf_d(), R(ra), sim(i.simm()));
    case 12:  // addic
    case 13:  // addic.
        return std::format("{} = ppu::add_carry({}, (uint64_t){}, 0, ctx.xer_ca);{}", R(rd), R(ra), sim(i.simm()),
                           i.opcd() == 13 ? std::format(" ppu::set_cr0(ctx, {});", R(rd)) : "");
    case 14: return std::format("{} = {} + {};", R(rd), RA0(ra), sim(i.simm()));                  // addi
    case 15: return std::format("{} = {} + {};", R(rd), RA0(ra), sim(int64_t(i.simm()) * 65536));  // addis
    case 16: {  // bc
        std::string pre, cond = condition(i, pre);
        return guarded(pre, cond, go(branch_target(i, addr), addr, i.raw & 1));
    }
    case 17: return (i.raw & 2) ? "ppu::syscall(ctx);" : "";  // sc
    case 18: return go(branch_target(i, addr), addr, i.raw & 1);  // b
    case 19: return translate_op19(i, addr);
    case 20: {  // rlwimi
        uint64_t m = rotate_mask(i.mb() + 32, i.me() + 32);
        return std::format("{0} = (ppu::dup32(ppu::rotl32((uint32_t){1}, {2})) & {3}) | ({0} & {4});{5}", R(ra),
                           R(rd), rb, hex(m), hex(~m), record(i, ra));
    }
    case 21:  // rlwinm
        return std::format("{} = ppu::dup32(ppu::rotl32((uint32_t){}, {})) & {};{}", R(ra), R(rd), rb,
                           hex(rotate_mask(i.mb() + 32, i.me() + 32)), record(i, ra));
    case 23:  // rlwnm
        return std::format("{} = ppu::dup32(ppu::rotl32((uint32_t){}, (unsigned){} & 31)) & {};{}", R(ra), R(rd),
                           R(rb), hex(rotate_mask(i.mb() + 32, i.me() + 32)), record(i, ra));
    case 24: return std::format("{} = {} | {};", R(ra), R(rd), hex(i.uimm()));         // ori
    case 25: return std::format("{} = {} | {};", R(ra), R(rd), hex(i.uimm() << 16));   // oris
    case 26: return std::format("{} = {} ^ {};", R(ra), R(rd), hex(i.uimm()));         // xori
    case 27: return std::format("{} = {} ^ {};", R(ra), R(rd), hex(i.uimm() << 16));   // xoris
    case 28: return std::format("{} = {} & {}; ppu::set_cr0(ctx, {});", R(ra), R(rd), hex(i.uimm()), R(ra));
    case 29: return std::format("{} = {} & {}; ppu::set_cr0(ctx, {});", R(ra), R(rd), hex(i.uimm() << 16), R(ra));
    case 30: {
        unsigned sh = i.sh64(), mbe = i.mbe64();
        std::string rot = std::format("ppu::rotl64({}, {})", R(rd), sh);
        switch ((i.raw >> 2) & 7) {
        case 0: return std::format("{} = {} & {};{}", R(ra), rot, hex(rotate_mask(mbe, 63)), record(i, ra));
        case 1: return std::format("{} = {} & {};{}", R(ra), rot, hex(rotate_mask(0, mbe)), record(i, ra));
        case 2: return std::format("{} = {} & {};{}", R(ra), rot, hex(rotate_mask(mbe, 63 - sh)), record(i, ra));
        case 3: {
            uint64_t m = rotate_mask(mbe, 63 - sh);
            return std::format("{0} = ({1} & {2}) | ({0} & {3});{4}", R(ra), rot, hex(m), hex(~m), record(i, ra));
        }
        case 4: {
            std::string rotr = std::format("ppu::rotl64({}, (unsigned){} & 63)", R(rd), R(rb));
            if (((i.raw >> 1) & 0xf) == 8)
                return std::format("{} = {} & {};{}", R(ra), rotr, hex(rotate_mask(mbe, 63)), record(i, ra));
            if (((i.raw >> 1) & 0xf) == 9)
                return std::format("{} = {} & {};{}", R(ra), rotr, hex(rotate_mask(0, mbe)), record(i, ra));
            return "";
        }
        }
        return "";
    }
    case 4: return translate_vmx(i);
    case 59: case 63: return translate_fpu(i);
    case 31: return translate_op31(i, addr);
    case 32: return load("read32", "", rd, ra, d_ea, false);
    case 33: return load("read32", "", rd, ra, du_ea, true);
    case 34: return load("read8", "", rd, ra, d_ea, false);
    case 35: return load("read8", "", rd, ra, du_ea, true);
    case 36: return store("write32", std::format("(uint32_t){}", R(rd)), ra, d_ea, false);
    case 37: return store("write32", std::format("(uint32_t){}", R(rd)), ra, du_ea, true);
    case 38: return store("write8", std::format("(uint8_t){}", R(rd)), ra, d_ea, false);
    case 39: return store("write8", std::format("(uint8_t){}", R(rd)), ra, du_ea, true);
    case 40: return load("read16", "", rd, ra, d_ea, false);
    case 41: return load("read16", "", rd, ra, du_ea, true);
    case 42: return load("read16", "(uint64_t)(int64_t)(int16_t)", rd, ra, d_ea, false);
    case 43: return load("read16", "(uint64_t)(int64_t)(int16_t)", rd, ra, du_ea, true);
    case 44: return store("write16", std::format("(uint16_t){}", R(rd)), ra, d_ea, false);
    case 45: return store("write16", std::format("(uint16_t){}", R(rd)), ra, du_ea, true);
    case 46:  // lmw
        return std::format("uint64_t ea = {}; for (unsigned n = {}; n < 32; n++, ea += 4) ctx.r[n] = ppu::read32(ea);",
                           d_ea, rd);
    case 47:  // stmw
        return std::format(
            "uint64_t ea = {}; for (unsigned n = {}; n < 32; n++, ea += 4) ppu::write32(ea, (uint32_t)ctx.r[n]);", d_ea,
            rd);
    case 48: return load("read_f32", "", rd, ra, d_ea, false, true);
    case 49: return load("read_f32", "", rd, ra, du_ea, true, true);
    case 50: return load("read_f64", "", rd, ra, d_ea, false, true);
    case 51: return load("read_f64", "", rd, ra, du_ea, true, true);
    case 52: return store("write_f32", F(rd), ra, d_ea, false);
    case 53: return store("write_f32", F(rd), ra, du_ea, true);
    case 54: return store("write_f64", F(rd), ra, d_ea, false);
    case 55: return store("write_f64", F(rd), ra, du_ea, true);
    case 58:
        switch (i.raw & 3) {
        case 0: return load("read64", "", rd, ra, ds_ea, false);                                // ld
        case 1: return load("read64", "", rd, ra, dsu_ea, true);                                // ldu
        case 2: return load("read32", "(uint64_t)(int64_t)(int32_t)", rd, ra, ds_ea, false);    // lwa
        }
        return "";
    case 62:
        switch (i.raw & 3) {
        case 0: return store("write64", R(rd), ra, ds_ea, false);  // std
        case 1: return store("write64", R(rd), ra, dsu_ea, true);  // stdu
        }
        return "";
    }
    return "";
}

std::string Translator::translate_op19(Insn i, uint32_t addr) {
    unsigned bt = i.rd(), ba = i.ra(), bb = i.rb();
    auto cr = [](unsigned n) { return std::format("ctx.cr[{}]", n); };
    switch (i.xo10()) {
    case 0:  // mcrf
        return std::format("for (int n = 0; n < 4; n++) ctx.cr[{} + n] = ctx.cr[{} + n];", i.crf_d() * 4,
                           i.crf_s() * 4);
    case 16: {  // bclr
        std::string pre, cond = condition(i, pre);
        std::string body = (i.raw & 1)
            ? std::format("uint64_t t = ctx.lr; ctx.lr = 0x{:X}; ppu::call_indirect(ctx, t);", addr + 4)
            : "return;";
        return guarded(pre, cond, body);
    }
    case 528: {  // bcctr
        std::string pre, cond = condition(i, pre);
        std::string body;
        if (i.raw & 1) {
            body = std::format("ctx.lr = 0x{:X}; ppu::call_indirect(ctx, ctx.ctr);", addr + 4);
        } else if (auto table = tables_.find(addr); table != tables_.end()) {
            stats_.jump_tables++;
            std::set<uint32_t> unique(table->second.begin(), table->second.end());
            body = "switch ((uint32_t)ctx.ctr) {";
            for (uint32_t t : unique) body += std::format(" case 0x{:X}: goto loc_{:08X};", t, t);
            body += " } ppu::call_indirect(ctx, ctx.ctr); return;";
        } else {
            stats_.indirect_jumps++;
            body = "ppu::call_indirect(ctx, ctx.ctr); return;";
        }
        return guarded(pre, cond, body);
    }
    case 150: return "ppu::sync();";  // isync
    case 33: return std::format("{} = !({} | {});", cr(bt), cr(ba), cr(bb));    // crnor
    case 129: return std::format("{} = {} & !{};", cr(bt), cr(ba), cr(bb));     // crandc
    case 193: return std::format("{} = {} ^ {};", cr(bt), cr(ba), cr(bb));      // crxor
    case 225: return std::format("{} = !({} & {});", cr(bt), cr(ba), cr(bb));   // crnand
    case 257: return std::format("{} = {} & {};", cr(bt), cr(ba), cr(bb));      // crand
    case 289: return std::format("{} = !({} ^ {});", cr(bt), cr(ba), cr(bb));   // creqv
    case 417: return std::format("{} = {} | !{};", cr(bt), cr(ba), cr(bb));     // crorc
    case 449: return std::format("{} = {} | {};", cr(bt), cr(ba), cr(bb));      // cror
    }
    return "";
}

std::string Translator::translate_op31(Insn i, uint32_t addr) {
    unsigned rd = i.rd(), ra = i.ra(), rb = i.rb();
    std::string x_ea = std::format("{} + {}", RA0(ra), R(rb));
    std::string xu_ea = std::format("{} + {}", R(ra), R(rb));

    if (std::string vmx = translate_vmx_memory(i); !vmx.empty()) return vmx;

    // sradi (XS-form, 9-bit extended opcode).
    if (((i.raw >> 2) & 0x1ff) == 413) {
        return std::format("{} = ppu::srad(ctx, {}, {});{}", R(ra), R(rd), i.sh64(), record(i, ra));
    }

    // XO-form arithmetic. The overflow-recording forms (OE = 1) are rare and left for later.
    auto arith = [&](const std::string& expr) -> std::string {
        if (i.oe()) return "";
        return std::format("{} = {};{}", R(rd), expr, record(i, rd));
    };
    switch (i.xo9()) {
    case 266: return arith(std::format("{} + {}", R(ra), R(rb)));                                     // add
    case 10: return arith(std::format("ppu::add_carry({}, {}, 0, ctx.xer_ca)", R(ra), R(rb)));         // addc
    case 138: return arith(std::format("ppu::add_carry({}, {}, ctx.xer_ca, ctx.xer_ca)", R(ra), R(rb)));  // adde
    case 202: return arith(std::format("ppu::add_carry({}, 0, ctx.xer_ca, ctx.xer_ca)", R(ra)));          // addze
    case 234: return arith(std::format("ppu::add_carry({}, ~0ULL, ctx.xer_ca, ctx.xer_ca)", R(ra)));      // addme
    case 40: return arith(std::format("{} - {}", R(rb), R(ra)));                                       // subf
    case 8: return arith(std::format("ppu::add_carry(~{}, {}, 1, ctx.xer_ca)", R(ra), R(rb)));         // subfc
    case 136: return arith(std::format("ppu::add_carry(~{}, {}, ctx.xer_ca, ctx.xer_ca)", R(ra), R(rb)));  // subfe
    case 200: return arith(std::format("ppu::add_carry(~{}, 0, ctx.xer_ca, ctx.xer_ca)", R(ra)));          // subfze
    case 232: return arith(std::format("ppu::add_carry(~{}, ~0ULL, ctx.xer_ca, ctx.xer_ca)", R(ra)));      // subfme
    case 104: return arith(std::format("0 - {}", R(ra)));                                              // neg
    case 235: return arith(std::format("(uint64_t)((int64_t)(int32_t){} * (int32_t){})", R(ra), R(rb)));  // mullw
    case 233: return arith(std::format("{} * {}", R(ra), R(rb)));                                      // mulld
    case 75: return arith(std::format("(uint64_t)(((int64_t)(int32_t){} * (int32_t){}) >> 32)", R(ra), R(rb)));  // mulhw
    case 11: return arith(std::format("((uint64_t)(uint32_t){} * (uint32_t){}) >> 32", R(ra), R(rb)));  // mulhwu
    case 73: return arith(std::format("ppu::mulh64((int64_t){}, (int64_t){})", R(ra), R(rb)));         // mulhd
    case 9: return arith(std::format("ppu::mulhu64({}, {})", R(ra), R(rb)));                           // mulhdu
    case 491: return arith(std::format("ppu::divw({}, {})", R(ra), R(rb)));                            // divw
    case 459: return arith(std::format("ppu::divwu({}, {})", R(ra), R(rb)));                           // divwu
    case 489: return arith(std::format("ppu::divd({}, {})", R(ra), R(rb)));                            // divd
    case 457: return arith(std::format("ppu::divdu({}, {})", R(ra), R(rb)));                           // divdu
    }

    auto logic = [&](const std::string& expr) { return std::format("{} = {};{}", R(ra), expr, record(i, ra)); };
    switch (i.xo10()) {
    case 0:  // cmp
        return i.l() ? std::format("ppu::set_cr_signed(ctx, {}, (int64_t){}, (int64_t){});", i.crf_d(), R(ra), R(rb))
                     : std::format("ppu::set_cr_signed(ctx, {}, (int32_t){}, (int32_t){});", i.crf_d(), R(ra), R(rb));
    case 32:  // cmpl
        return i.l() ? std::format("ppu::set_cr_unsigned(ctx, {}, {}, {});", i.crf_d(), R(ra), R(rb))
                     : std::format("ppu::set_cr_unsigned(ctx, {}, (uint32_t){}, (uint32_t){});", i.crf_d(), R(ra), R(rb));
    case 4: return trap(i, addr, R(ra), R(rb), false);   // tw
    case 68: return trap(i, addr, R(ra), R(rb), true);   // td
    case 19: return std::format("{} = ppu::get_cr(ctx);", R(rd));  // mfcr / mfocrf
    case 144: return std::format("ppu::set_cr_fields(ctx, (uint32_t){}, {});", R(rd), (i.raw >> 12) & 0xff);  // mtcrf
    case 28: return logic(std::format("{} & {}", R(rd), R(rb)));      // and
    case 60: return logic(std::format("{} & ~{}", R(rd), R(rb)));     // andc
    case 444: return logic(std::format("{} | {}", R(rd), R(rb)));     // or
    case 412: return logic(std::format("{} | ~{}", R(rd), R(rb)));    // orc
    case 316: return logic(std::format("{} ^ {}", R(rd), R(rb)));     // xor
    case 476: return logic(std::format("~({} & {})", R(rd), R(rb)));  // nand
    case 124: return logic(std::format("~({} | {})", R(rd), R(rb)));  // nor
    case 284: return logic(std::format("~({} ^ {})", R(rd), R(rb)));  // eqv
    case 954: return logic(std::format("(uint64_t)(int64_t)(int8_t){}", R(rd)));    // extsb
    case 922: return logic(std::format("(uint64_t)(int64_t)(int16_t){}", R(rd)));   // extsh
    case 986: return logic(std::format("(uint64_t)(int64_t)(int32_t){}", R(rd)));   // extsw
    case 26: return logic(std::format("ppu::cntlz32((uint32_t){})", R(rd)));        // cntlzw
    case 58: return logic(std::format("ppu::cntlz64({})", R(rd)));                  // cntlzd
    case 24:  // slw
        return logic(std::format("({1} & 0x20) ? 0 : (uint64_t)(uint32_t)((uint32_t){0} << ({1} & 31))", R(rd), R(rb)));
    case 536:  // srw
        return logic(std::format("({1} & 0x20) ? 0 : (uint64_t)((uint32_t){0} >> ({1} & 31))", R(rd), R(rb)));
    case 27: return logic(std::format("({1} & 0x40) ? 0 : {0} << ({1} & 63)", R(rd), R(rb)));  // sld
    case 539: return logic(std::format("({1} & 0x40) ? 0 : {0} >> ({1} & 63)", R(rd), R(rb)));  // srd
    case 792: return logic(std::format("ppu::sraw(ctx, {}, (unsigned){} & 0x3f)", R(rd), R(rb)));  // sraw
    case 824: return logic(std::format("ppu::sraw(ctx, {}, {})", R(rd), rb));                      // srawi
    case 794: return logic(std::format("ppu::srad(ctx, {}, (unsigned){} & 0x7f)", R(rd), R(rb)));  // srad
    case 339:  // mfspr
        switch (i.spr()) {
        case 1: return std::format("{} = ppu::get_xer(ctx);", R(rd));
        case 8: return std::format("{} = ctx.lr;", R(rd));
        case 9: return std::format("{} = ctx.ctr;", R(rd));
        case 256: return std::format("{} = ctx.vrsave;", R(rd));
        case 268: return std::format("{} = ppu::timebase();", R(rd));
        case 269: return std::format("{} = ppu::timebase() >> 32;", R(rd));
        }
        return "";
    case 371:  // mftb
        if (i.spr() == 268) return std::format("{} = ppu::timebase();", R(rd));
        if (i.spr() == 269) return std::format("{} = ppu::timebase() >> 32;", R(rd));
        return "";
    case 467:  // mtspr
        switch (i.spr()) {
        case 1: return std::format("ppu::set_xer(ctx, {});", R(rd));
        case 8: return std::format("ctx.lr = {};", R(rd));
        case 9: return std::format("ctx.ctr = {};", R(rd));
        case 256: return std::format("ctx.vrsave = (uint32_t){};", R(rd));
        }
        return "";
    // Loads and stores, indexed.
    case 21: return load("read64", "", rd, ra, x_ea, false);                               // ldx
    case 53: return load("read64", "", rd, ra, xu_ea, true);                               // ldux
    case 23: return load("read32", "", rd, ra, x_ea, false);                               // lwzx
    case 55: return load("read32", "", rd, ra, xu_ea, true);                               // lwzux
    case 87: return load("read8", "", rd, ra, x_ea, false);                                // lbzx
    case 119: return load("read8", "", rd, ra, xu_ea, true);                               // lbzux
    case 279: return load("read16", "", rd, ra, x_ea, false);                              // lhzx
    case 311: return load("read16", "", rd, ra, xu_ea, true);                              // lhzux
    case 343: return load("read16", "(uint64_t)(int64_t)(int16_t)", rd, ra, x_ea, false);  // lhax
    case 375: return load("read16", "(uint64_t)(int64_t)(int16_t)", rd, ra, xu_ea, true);  // lhaux
    case 341: return load("read32", "(uint64_t)(int64_t)(int32_t)", rd, ra, x_ea, false);  // lwax
    case 373: return load("read32", "(uint64_t)(int64_t)(int32_t)", rd, ra, xu_ea, true);  // lwaux
    case 534: return load("read32", "(uint64_t)__builtin_bswap32", rd, ra, x_ea, false);   // lwbrx
    case 790: return load("read16", "(uint64_t)__builtin_bswap16", rd, ra, x_ea, false);   // lhbrx
    case 149: return store("write64", R(rd), ra, x_ea, false);                             // stdx
    case 181: return store("write64", R(rd), ra, xu_ea, true);                             // stdux
    case 151: return store("write32", std::format("(uint32_t){}", R(rd)), ra, x_ea, false);   // stwx
    case 183: return store("write32", std::format("(uint32_t){}", R(rd)), ra, xu_ea, true);   // stwux
    case 215: return store("write8", std::format("(uint8_t){}", R(rd)), ra, x_ea, false);     // stbx
    case 247: return store("write8", std::format("(uint8_t){}", R(rd)), ra, xu_ea, true);     // stbux
    case 407: return store("write16", std::format("(uint16_t){}", R(rd)), ra, x_ea, false);   // sthx
    case 439: return store("write16", std::format("(uint16_t){}", R(rd)), ra, xu_ea, true);   // sthux
    case 662: return store("write32", std::format("__builtin_bswap32((uint32_t){})", R(rd)), ra, x_ea, false);  // stwbrx
    case 918: return store("write16", std::format("__builtin_bswap16((uint16_t){})", R(rd)), ra, x_ea, false);  // sthbrx
    case 535: return load("read_f32", "", rd, ra, x_ea, false, true);    // lfsx
    case 567: return load("read_f32", "", rd, ra, xu_ea, true, true);    // lfsux
    case 599: return load("read_f64", "", rd, ra, x_ea, false, true);    // lfdx
    case 631: return load("read_f64", "", rd, ra, xu_ea, true, true);    // lfdux
    case 663: return store("write_f32", F(rd), ra, x_ea, false);         // stfsx
    case 695: return store("write_f32", F(rd), ra, xu_ea, true);         // stfsux
    case 727: return store("write_f64", F(rd), ra, x_ea, false);         // stfdx
    case 759: return store("write_f64", F(rd), ra, xu_ea, true);         // stfdux
    case 983:  // stfiwx
        return store("write32", std::format("(uint32_t)std::bit_cast<uint64_t>({})", F(rd)), ra, x_ea, false);
    case 20: return std::format("{} = ppu::lwarx(ctx, {});", R(rd), x_ea);       // lwarx
    case 84: return std::format("{} = ppu::ldarx(ctx, {});", R(rd), x_ea);       // ldarx
    case 150: return std::format("ppu::stwcx(ctx, {}, {});", x_ea, R(rd));       // stwcx.
    case 214: return std::format("ppu::stdcx(ctx, {}, {});", x_ea, R(rd));       // stdcx.
    case 598: return "ppu::sync();";                                             // sync / lwsync
    case 854: return "ppu::sync();";                                             // eieio
    case 54: case 86: case 246: case 278: case 982: return "/* cache hint */";  // dcbst dcbf dcbtst dcbt icbi
    case 1014: return std::format("ppu::dcbz({});", x_ea);                       // dcbz
    }
    return "";
}

std::string V(unsigned n) { return std::format("ctx.v[{}]", n); }

// VMX loads and stores (opcode 31, X-form). The address is (ra|0) + rb.
std::string Translator::translate_vmx_memory(Insn i) {
    unsigned vd = i.rd();
    std::string ea = std::format("{} + {}", RA0(i.ra()), R(i.rb()));
    auto load = [&](const char* fn) { return std::format("{} = ppu::{}({});", V(vd), fn, ea); };
    auto store = [&](const char* fn) { return std::format("ppu::{}({}, {});", fn, ea, V(vd)); };
    switch (i.xo10()) {
    case 6: return load("lvsl");
    case 38: return load("lvsr");
    case 7: case 39: case 71: return load("lve");  // lvebx lvehx lvewx
    case 103: case 359: return load("lvx");        // lvx lvxl
    case 231: case 487: return store("stvx");      // stvx stvxl
    case 135: return store("stvebx");
    case 167: return store("stvehx");
    case 199: return store("stvewx");
    case 519: case 775: return load("lvlx");       // lvlx lvlxl
    case 551: case 807: return load("lvrx");       // lvrx lvrxl
    case 647: case 903: return store("stvlx");     // stvlx stvlxl
    case 679: case 935: return store("stvrx");     // stvrx stvrxl
    }
    return "";
}

// VMX arithmetic, logic and permutes (opcode 4).
std::string Translator::translate_vmx(Insn i) {
    unsigned vd = i.rd(), va = i.ra(), vb = i.rb(), vc = i.mb();

    // VA-form: four operands, 6-bit extended opcode 32-47.
    if ((i.raw & 0x3f) >= 32) {
        switch (i.raw & 0x3f) {
        case 42: return std::format("{} = ppu::vsel({}, {}, {});", V(vd), V(va), V(vb), V(vc));
        case 43: return std::format("{} = ppu::vperm({}, {}, {});", V(vd), V(va), V(vb), V(vc));
        case 44: return std::format("{} = ppu::vsldoi({}, {}, {});", V(vd), V(va), V(vb), (i.raw >> 6) & 15);
        case 46: return std::format("{} = ppu::vmaddfp({}, {}, {});", V(vd), V(va), V(vb), V(vc));
        case 47: return std::format("{} = ppu::vnmsubfp({}, {}, {});", V(vd), V(va), V(vb), V(vc));
        }
        return "";
    }

    // VC-form compares: 10-bit extended opcode, record bit at 0x400.
    if ((i.raw & 0x3f) == 6) {
        static const std::map<unsigned, const char*> compares = {
            {6, "vcmpequb"}, {70, "vcmpequh"}, {134, "vcmpequw"}, {198, "vcmpeqfp"}, {454, "vcmpgefp"},
            {518, "vcmpgtub"}, {582, "vcmpgtuh"}, {646, "vcmpgtuw"}, {710, "vcmpgtfp"}, {774, "vcmpgtsb"},
            {838, "vcmpgtsh"}, {902, "vcmpgtsw"}, {966, "vcmpbfp"}};
        auto it = compares.find(i.raw & 0x3ff);
        if (it == compares.end()) return "";
        std::string s = std::format("{} = ppu::{}({}, {});", V(vd), it->second, V(va), V(vb));
        if (i.raw & 0x400) s += std::format(" ppu::{}(ctx, {});", (i.raw & 0x3ff) == 966 ? "vcmpbfp_record" : "vcmp_record", V(vd));
        return s;
    }

    // VX-form: 11-bit extended opcode.
    static const std::map<unsigned, const char*> binary = {
        {0, "vaddubm"}, {64, "vadduhm"}, {128, "vadduwm"}, {1024, "vsububm"}, {1088, "vsubuhm"}, {1152, "vsubuwm"},
        {10, "vaddfp"}, {74, "vsubfp"}, {1034, "vmaxfp"}, {1098, "vminfp"}, {1028, "vand"}, {1092, "vandc"},
        {1156, "vor"}, {1220, "vxor"}, {1284, "vnor"}, {260, "vslb"}, {324, "vslh"}, {388, "vslw"}, {516, "vsrb"},
        {580, "vsrh"}, {644, "vsrw"}, {772, "vsrab"}, {836, "vsrah"}, {900, "vsraw"}, {132, "vrlw"}, {452, "vsl"},
        {708, "vsr"}, {1036, "vslo"}, {1100, "vsro"}, {14, "vpkuhum"}, {78, "vpkuwum"}, {386, "vmaxsw"},
        {898, "vminsw"}, {130, "vmaxuw"}, {642, "vminuw"}};
    static const std::map<unsigned, const char*> binary_ctx = {{896, "vaddsws"}, {1920, "vsubsws"}, {1928, "vsumsws"}};
    static const std::map<unsigned, const char*> unary = {
        {266, "vrefp"}, {330, "vrsqrtefp"}, {394, "vexptefp"}, {458, "vlogefp"},
        {522, "vrfin"}, {586, "vrfiz"}, {650, "vrfip"}, {714, "vrfim"}};
    unsigned xo = i.raw & 0x7ff;
    if (auto it = binary.find(xo); it != binary.end())
        return std::format("{} = ppu::{}({}, {});", V(vd), it->second, V(va), V(vb));
    if (auto it = binary_ctx.find(xo); it != binary_ctx.end())
        return std::format("{} = ppu::{}(ctx, {}, {});", V(vd), it->second, V(va), V(vb));
    if (auto it = unary.find(xo); it != unary.end())
        return std::format("{} = ppu::{}({});", V(vd), it->second, V(vb));
    int simm5 = int32_t(va << 27) >> 27;
    switch (xo) {
    case 778: return std::format("{} = ppu::vcfux({}, {});", V(vd), V(vb), va);
    case 842: return std::format("{} = ppu::vcfsx({}, {});", V(vd), V(vb), va);
    case 906: return std::format("{} = ppu::vctuxs(ctx, {}, {});", V(vd), V(vb), va);
    case 970: return std::format("{} = ppu::vctsxs(ctx, {}, {});", V(vd), V(vb), va);
    case 524: return std::format("{} = ppu::vspltb({}, {});", V(vd), V(vb), va);
    case 588: return std::format("{} = ppu::vsplth({}, {});", V(vd), V(vb), va);
    case 652: return std::format("{} = ppu::vspltw({}, {});", V(vd), V(vb), va);
    case 780: return std::format("{} = ppu::vspltisb({});", V(vd), simm5);
    case 844: return std::format("{} = ppu::vspltish({});", V(vd), simm5);
    case 908: return std::format("{} = ppu::vspltisw({});", V(vd), simm5);
    case 12: return std::format("{} = ppu::vmrg({}, {}, 1, false);", V(vd), V(va), V(vb));   // vmrghb
    case 76: return std::format("{} = ppu::vmrg({}, {}, 2, false);", V(vd), V(va), V(vb));   // vmrghh
    case 140: return std::format("{} = ppu::vmrg({}, {}, 4, false);", V(vd), V(va), V(vb));  // vmrghw
    case 268: return std::format("{} = ppu::vmrg({}, {}, 1, true);", V(vd), V(va), V(vb));   // vmrglb
    case 332: return std::format("{} = ppu::vmrg({}, {}, 2, true);", V(vd), V(va), V(vb));   // vmrglh
    case 396: return std::format("{} = ppu::vmrg({}, {}, 4, true);", V(vd), V(va), V(vb));   // vmrglw
    case 526: return std::format("{} = ppu::vupksb({}, false);", V(vd), V(vb));  // vupkhsb
    case 654: return std::format("{} = ppu::vupksb({}, true);", V(vd), V(vb));   // vupklsb
    case 590: return std::format("{} = ppu::vupksh({}, false);", V(vd), V(vb));  // vupkhsh
    case 718: return std::format("{} = ppu::vupksh({}, true);", V(vd), V(vb));   // vupklsh
    case 1540: return std::format("{} = ppu::mfvscr(ctx);", V(vd));
    case 1604: return std::format("ppu::mtvscr(ctx, {});", V(vb));
    }
    return "";
}

// FPU (opcode 59: single precision, opcode 63: double precision and control).
std::string Translator::translate_fpu(Insn i) {
    unsigned d = i.rd(), a = i.ra(), b = i.rb(), c = i.mb();
    bool single = i.opcd() == 59;
    std::string rec = i.rc() ? " ppu::fp_record(ctx);" : "";
    auto arith = [&](const std::string& expr) {
        return std::format("{} = {};{}", F(d), single ? "ppu::to_single(" + expr + ")" : expr, rec);
    };

    // A-form arithmetic: 5-bit extended opcode.
    switch ((i.raw >> 1) & 31) {
    case 18: return arith(std::format("{} / {}", F(a), F(b)));                          // fdiv(s)
    case 20: return arith(std::format("{} - {}", F(a), F(b)));                          // fsub(s)
    case 21: return arith(std::format("{} + {}", F(a), F(b)));                          // fadd(s)
    case 22: return arith(std::format("std::sqrt({})", F(b)));                          // fsqrt(s)
    case 25: return arith(std::format("{} * {}", F(a), F(c)));                          // fmul(s)
    case 28: return arith(std::format("std::fma({}, {}, -{})", F(a), F(c), F(b)));      // fmsub(s)
    case 29: return arith(std::format("std::fma({}, {}, {})", F(a), F(c), F(b)));       // fmadd(s)
    case 30: return arith(std::format("-std::fma({}, {}, -{})", F(a), F(c), F(b)));     // fnmsub(s)
    case 31: return arith(std::format("-std::fma({}, {}, {})", F(a), F(c), F(b)));      // fnmadd(s)
    case 24: return single ? arith(std::format("1.0 / {}", F(b))) : "";                 // fres
    case 26: return arith(std::format("1.0 / std::sqrt({})", F(b)));                    // frsqrte
    case 23:                                                                            // fsel
        return single ? "" : std::format("{} = ppu::fsel({}, {}, {});{}", F(d), F(a), F(b), F(c), rec);
    }
    if (single) return "";

    // X-form: 10-bit extended opcode.
    auto move = [&](const std::string& expr) { return std::format("{} = {};{}", F(d), expr, rec); };
    switch (i.xo10()) {
    case 0: case 32: return std::format("ppu::fcmp(ctx, {}, {}, {});", i.crf_d(), F(a), F(b));  // fcmpu fcmpo
    case 12: return move(std::format("ppu::to_single({})", F(b)));        // frsp
    case 14: return move(std::format("ppu::fctiw({}, false)", F(b)));     // fctiw
    case 15: return move(std::format("ppu::fctiw({}, true)", F(b)));      // fctiwz
    case 814: return move(std::format("ppu::fctid({}, false)", F(b)));    // fctid
    case 815: return move(std::format("ppu::fctid({}, true)", F(b)));     // fctidz
    case 846: return move(std::format("ppu::fcfid({})", F(b)));           // fcfid
    case 40: return move(std::format("-{}", F(b)));                       // fneg
    case 72: return move(F(b));                                           // fmr
    case 136: return move(std::format("-std::fabs({})", F(b)));           // fnabs
    case 264: return move(std::format("std::fabs({})", F(b)));            // fabs
    case 583: return move("ppu::mffs(ctx)");                              // mffs
    case 711: return std::format("ppu::mtfsf(ctx, {}, {});{}", (i.raw >> 17) & 0xff, F(b), rec);      // mtfsf
    case 134: return std::format("ppu::mtfsfi(ctx, {}, {});{}", i.crf_d(), (i.raw >> 12) & 0xf, rec);  // mtfsfi
    case 38: return std::format("ppu::mtfsb(ctx, {}, true);{}", d, rec);   // mtfsb1
    case 70: return std::format("ppu::mtfsb(ctx, {}, false);{}", d, rec);  // mtfsb0
    case 64: return std::format("ppu::mcrfs(ctx, {}, {});", i.crf_d(), i.crf_s());  // mcrfs
    }
    return "";
}

}  // namespace

void translate_function(const Program& program, const Function& fn, std::string& out, Stats& stats) {
    auto stub = program.stubs.find(fn.start);
    if (stub != program.stubs.end()) {
        // Import trampoline: call the native implementation of the system function directly.
        out += std::format("void {}(ppu::Context& ctx) {{ ppu::hle_call(ctx, 0x{:08X}); }}\n\n",
                           function_name(fn.start), stub->second);
        return;
    }
    Translator t(program, fn, stats);
    t.collect_labels();
    t.emit(out);
}

}  // namespace recomp
