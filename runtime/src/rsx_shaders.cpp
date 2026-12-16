// RSX program decompilers. See rsx_shaders.h.
//
// Both follow RPCS3's VertexProgramDecompiler and FragmentProgramDecompiler (GPL-2.0): each instruction becomes
// one GLSL statement "dst.mask = expression.mask", with the condition codes, swizzles, modifiers and
// precision clamps of the microcode. Not done yet: vertex program branches and subroutines, the fp16/fp32
// register aliasing of fragment programs (h registers are kept apart from r registers) and texture
// coordinate control.
#include "rsx_shaders.h"

#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <map>
#include <set>
#include <sstream>

namespace rsx {

const char* const kDrawStateGlsl =
    "layout(std140, set = 0, binding = 1) uniform DrawState {\n"
    "\tvec4 viewport_scale;   // xyz: SET_VIEWPORT_SCALE\n"
    "\tvec4 viewport_offset;  // xyz: SET_VIEWPORT_OFFSET\n"
    "\tvec4 surface_half;     // xy: half the surface clip size\n"
    "\tvec4 alpha_test;       // x: enabled, y: function - 0x200, z: reference (0..1)\n"
    "\tvec4 point_state;      // x: SET_POINT_SIZE, y: 1 when drawing points, z: point sprite texcoord mask\n"
    "};\n";

namespace {

uint32_t bits(uint32_t v, int lo, int n) { return (v >> lo) & ((1u << n) - 1); }

const char kXyzw[] = "xyzw";

std::string swizzle(uint32_t x, uint32_t y, uint32_t z, uint32_t w) {
    std::string s = ".";
    s += kXyzw[x];
    s += kXyzw[y];
    s += kXyzw[z];
    s += kXyzw[w];
    return s == ".xyzw" ? "" : s;
}

const char kHelpersGlsl[] =
    "#define _select mix\n"
    "#define _saturate(x) clamp(x, 0., 1.)\n"
    "vec4 precision_clamp(vec4 x, float lo, float hi) { return clamp(mix(x, vec4(0.), isnan(x)), lo, hi); }\n"
    "vec4 clamp16(vec4 v) { return vec4(unpackHalf2x16(packHalf2x16(v.xy)), unpackHalf2x16(packHalf2x16(v.zw))); }\n"
    "vec4 lit_legacy(vec4 v) {\n"
    "\tfloat x = max(v.x, 0.), y = max(v.y, 0.);\n"
    "\treturn vec4(1., x, x > 0. ? exp2(v.w * log2(max(y, 1e-10))) : 0., 1.);\n"
    "}\n"
    "vec4 _builtin_divsq(vec4 a, float b) { return mix(a, a / sqrt(abs(b)), greaterThan(abs(a), vec4(0.))); }\n"
    "#define _builtin_rcp(x) (1. / (x))\n"
    "#define _builtin_rsq(x) (1. / sqrt(abs(x)))\n"
    "#define _builtin_normalize(x) (length(x) > 0. ? normalize(x) : (x))\n"
    // A D24S8 depth buffer read with an 8-bit RGBA format: the 24 depth bits as bytes, in the order RPCS3 uses
    // (convert_z24x8_to_rgba8; stencil left at 0).
    "vec4 z24_to_rgba8(float d) {\n"
    "\tuint v = uint(round(d * 16777215.));\n"
    "\treturn vec4(float((v >> 8) & 255u), float(v & 255u), 0., float(v >> 16)) / 255.;\n"
    "}\n";

const char* const kVaryings[] = {"diff_color", "spec_color", "fog_c", "tc0", "tc1", "tc2", "tc3",
                                 "tc4",        "tc5",        "tc6",   "tc7", "tc8", "tc9"};

// --- Vertex programs -----------------------------------------------------------------------------------------

class VertexDecompiler {
public:
    explicit VertexDecompiler(VertexShader& out) : out_(out) {}

    void run(const uint32_t* vp, uint32_t start) {
        for (uint32_t i = start; i < 512; i++) {
            d0 = vp[i * 4];
            d1 = vp[i * 4 + 1];
            d2 = vp[i * 4 + 2];
            d3 = vp[i * 4 + 3];
            src_[0] = bits(d2, 23, 9) | (bits(d1, 0, 8) << 9);
            src_[1] = bits(d2, 6, 17);
            src_[2] = bits(d3, 21, 11) | (bits(d2, 0, 6) << 11);
            out_.instructions++;
            instruction(i);
            if (d3 & 1) break;
        }
        finish();
    }

private:
    VertexShader& out_;
    uint32_t d0 = 0, d1 = 0, d2 = 0, d3 = 0, src_[3] = {};
    std::ostringstream body_;
    std::set<std::string> temps_;  // "r3", "a0", "cc1"
    std::set<uint32_t> outputs_;

    uint32_t cond() const { return bits(d0, 10, 3); }
    bool cond_test() const { return bits(d0, 13, 1); }
    uint32_t vec_opcode() const { return bits(d1, 22, 5); }
    uint32_t sca_opcode() const { return bits(d1, 27, 5); }
    uint32_t dst() const { return bits(d3, 2, 5); }

    void problem(const std::string& what) {
        if (out_.problems.size() < 16) out_.problems.push_back(what);
    }

    std::string mask(bool sca) const {
        std::string m = ".";
        int base = sca ? 17 : 13;  // w z y x
        if (bits(d3, base + 3, 1)) m += 'x';
        if (bits(d3, base + 2, 1)) m += 'y';
        if (bits(d3, base + 1, 1)) m += 'z';
        if (bits(d3, base, 1)) m += 'w';
        return m == "." || m == ".xyzw" ? "" : m;
    }

    std::string temp(const std::string& name) {
        temps_.insert(name);
        return name;
    }
    std::string cond_reg() { return temp("cc" + std::to_string(bits(d0, 25, 1))); }
    std::string addr_reg() { return temp("a" + std::to_string(bits(d0, 24, 1))) + "." + kXyzw[bits(d0, 0, 2)]; }

    std::string src(int n) {
        static const char* const inputs[] = {"in_pos", "in_weight", "in_normal", "in_diff_color", "in_spec_color",
                                             "in_fog", "in_point_size", "in_7", "in_tc0", "in_tc1", "in_tc2",
                                             "in_tc3", "in_tc4", "in_tc5", "in_tc6", "in_tc7"};
        uint32_t s = src_[n];
        std::string r;
        switch (bits(s, 0, 2)) {
        case 1: r = temp("r" + std::to_string(bits(s, 2, 6))); break;
        case 2: {
            uint32_t in = bits(d1, 8, 4);
            out_.inputs |= 1u << in;
            r = inputs[in];
            break;
        }
        case 3: {
            uint32_t c = bits(d1, 12, 10);
            // Out of range reads 0, as NVIDIA happens to give: the Thor's Adreno read garbage there (NaN positions).
            if (bits(d3, 1, 1)) r = "vc_at(" + std::to_string(c) + " + " + addr_reg() + ")";
            else r = "vc[" + std::to_string(c) + "]";
            break;
        }
        default: problem("bad source register type"); r = "vec4(0.)"; break;
        }
        r += swizzle(bits(s, 14, 2), bits(s, 12, 2), bits(s, 10, 2), bits(s, 8, 2));
        if (bits(d0, 21 + n, 1)) r = "abs(" + r + ")";
        if (bits(s, 16, 1)) r = "-" + r;
        return r;
    }

    // "$0", "$1", "$2" and "$s" (= source 2) in `code` become the sources.
    std::string format(std::string code) {
        static const char* const keys[] = {"$0", "$1", "$2", "$s"};
        for (int k = 0; k < 4; k++) {
            for (size_t at; (at = code.find(keys[k])) != std::string::npos;) code.replace(at, 2, src(k == 3 ? 2 : k));
        }
        return code;
    }

    std::string raw_cond() {
        static const char* const compare[] = {"lessThan", "lessThan", "equal", "lessThanEqual",
                                              "greaterThan", "notEqual", "greaterThanEqual", "lessThan"};
        std::string sw = swizzle(bits(d0, 8, 2), bits(d0, 6, 2), bits(d0, 4, 2), bits(d0, 2, 2));
        return std::string(compare[cond()]) + "(" + cond_reg() + sw + ", vec4(0.)" + sw + ")";
    }

    std::string dest(bool sca) {
        std::string m = mask(sca);
        bool address = !sca && vec_opcode() == 0x0D;  // ARL
        uint32_t tmp = sca ? bits(d3, 7, 6) : bits(d0, 15, 6);
        bool result = sca ? !bits(d0, 30, 1) : bits(d0, 30, 1);
        std::string r;
        if (result && dst() != 0x1F) {
            if (dst() > 15) problem("output register out of range");
            outputs_.insert(dst());
            r = "dst_reg" + std::to_string(dst()) + m;
        }
        if (tmp != 0x3F) {
            if (!r.empty()) r += " = ";
            r += temp((address ? "a" : "r") + std::to_string(tmp)) + m;
        } else if (!result) {
            r = cond_reg() + m;
        }
        return r;
    }

    void set_dst(bool sca, std::string value) {
        if (cond() == 0) return;  // never
        if (sca) value = "vec4(" + value + ")";
        if (vec_opcode() == 0x0D && !sca) value = "ivec4(" + value + ")";
        std::string m = mask(sca);
        value = format(value) + m;
        if (bits(d0, 26, 1)) value = "clamp(" + value + ", 0., 1.)";
        std::string lhs;
        uint32_t tmp = sca ? bits(d3, 7, 6) : bits(d0, 15, 6);
        if (dst() != 0x1F || tmp != 0x3F) lhs = dest(sca);
        else if (bits(d0, 14, 1) || bits(d0, 29, 1)) lhs = cond_reg() + m;
        else { problem("instruction without destination"); return; }

        if (!cond_test() || cond() == 7) {
            body_ << "\t" << lhs << " = " << value << ";\n";
            return;
        }
        // Conditional write: lanes whose condition holds take the new value.
        std::string c = raw_cond() + (m.empty() ? "" : m);
        // A double assignment ("dst_reg1.x = r0.x") cannot be a mix target: split it.
        size_t eq = lhs.find(" = ");
        if (eq != std::string::npos) {
            std::string a = lhs.substr(0, eq), b = lhs.substr(eq + 3);
            body_ << "\t" << b << " = _select(" << b << ", " << value << ", " << c << ");\n";
            body_ << "\t" << a << " = " << b << ";\n";
            return;
        }
        body_ << "\t" << lhs << " = _select(" << lhs << ", " << value << ", " << c << ");\n";
    }

    void instruction(uint32_t index) {
        for (int n = 0; n < 3; n++) {
            if (!bits(src_[n], 0, 2)) {
                body_ << "\t// instruction " << index << ": bad source, program ends\n";
                problem("bad source register type");
                return;
            }
        }
        auto cmp = [](const char* f) { return std::string("vec4(") + f + "($0, $1))"; };
        switch (vec_opcode()) {
        case 0x00: break;
        case 0x01: set_dst(false, "$0"); break;
        case 0x02: set_dst(false, "($0 * $1)"); break;
        case 0x03: set_dst(false, "($0 + $2)"); break;
        case 0x04: set_dst(false, "fma($0, $1, $2)"); break;
        case 0x05: set_dst(false, "vec4(dot($0.xyz, $1.xyz))"); break;
        case 0x06: set_dst(false, "vec4(dot(vec4($0.xyz, 1.0), $1))"); break;
        case 0x07: set_dst(false, "vec4(dot($0, $1))"); break;
        case 0x08: set_dst(false, "vec4(1.0, $0.y * $1.y, $0.z, $1.w)"); break;
        case 0x09: set_dst(false, "min($0, $1)"); break;
        case 0x0A: set_dst(false, "max($0, $1)"); break;
        case 0x0B: set_dst(false, cmp("lessThan")); break;
        case 0x0C: set_dst(false, cmp("greaterThanEqual")); break;
        case 0x0D: set_dst(false, "floor($0)"); break;  // ARL: written to an address register
        case 0x0E: set_dst(false, "fract($0)"); break;
        case 0x0F: set_dst(false, "floor($0)"); break;
        case 0x10: set_dst(false, cmp("equal")); break;
        case 0x11: set_dst(false, "vec4(0.)"); break;
        case 0x12: set_dst(false, cmp("greaterThan")); break;
        case 0x13: set_dst(false, cmp("lessThanEqual")); break;
        case 0x14: set_dst(false, cmp("notEqual")); break;
        case 0x15: set_dst(false, "vec4(1.)"); break;
        case 0x16: set_dst(false, "sign($0)"); break;
        default:
            body_ << "\t// unsupported vector opcode 0x" << std::hex << vec_opcode() << std::dec << "\n";
            problem("vector opcode " + std::to_string(vec_opcode()));
            break;
        }
        switch (sca_opcode()) {
        case 0x00: break;
        case 0x01: set_dst(true, "$s"); break;
        case 0x02: set_dst(true, "(1.0 / $s)"); break;
        case 0x03: set_dst(true, "clamp(1.0 / $s, 5.42101e-20, 1.884467e19)"); break;
        case 0x04: set_dst(true, "(1. / sqrt(max($s.x, 1e-10))).xxxx"); break;
        case 0x05: set_dst(true, "exp($s)"); break;
        case 0x06: set_dst(true, "log($s)"); break;
        case 0x07: set_dst(true, "lit_legacy($s)"); break;
        case 0x0D: set_dst(true, "log2(max($s, 1e-10))"); break;
        case 0x0E: set_dst(true, "exp2($s)"); break;
        case 0x0F: set_dst(true, "sin($s)"); break;
        case 0x10: set_dst(true, "cos($s)"); break;
        default:
            body_ << "\t// unsupported scalar opcode 0x" << std::hex << sca_opcode() << std::dec << "\n";
            problem("scalar opcode " + std::to_string(sca_opcode()) + " (branches are not done yet)");
            break;
        }
    }

    void finish() {
        std::ostringstream s;
        s << "#version 450\n\n";
        static const char* const inputs[] = {"in_pos", "in_weight", "in_normal", "in_diff_color", "in_spec_color",
                                             "in_fog", "in_point_size", "in_7", "in_tc0", "in_tc1", "in_tc2",
                                             "in_tc3", "in_tc4", "in_tc5", "in_tc6", "in_tc7"};
        for (uint32_t i = 0; i < 16; i++)
            if (out_.inputs & (1u << i)) s << "layout(location = " << i << ") in vec4 " << inputs[i] << ";\n";
        s << "layout(std140, set = 0, binding = 0) uniform VertexConstants { vec4 vc[468]; };\n";
        s << "vec4 vc_at(int i) { return uint(i) < 468u ? vc[i] : vec4(0.); }\n";
        s << kDrawStateGlsl;
        if (const char* dbg = std::getenv("SIMPSONS_VK_DEBUG"); dbg && std::strstr(dbg, "nanmark"))
            s << "layout(std430, set = 0, binding = 19) buffer NanCounter { uint nan_count[4]; };\n";
        // The game draws the same geometry in several passes with a depth test of EQUAL or LEQUAL. Different vertex
        // programs must give bit-identical positions for that, which only invariant promises: the Thor's compiler
        // fused multiply-adds differently per shader, so later passes lost the depth test in stripes.
        s << "invariant gl_Position;\n";
        for (int i = 0; i < 13; i++) s << "layout(location = " << i << ") out vec4 " << kVaryings[i] << ";\n";
        s << "\n" << kHelpersGlsl << "\n";
        for (int i = 0; i < 16; i++) s << "vec4 dst_reg" << i << " = vec4(0., 0., 0., 1.);\n";
        for (const auto& t : temps_) s << (t[0] == 'a' ? "ivec4 " : "vec4 ") << t << (t[0] == 'a' ? " = ivec4(0);\n" : " = vec4(0.);\n");
        s << "\nvoid program() {\n" << body_.str() << "}\n\n";
        s << "void main() {\n"
             "\tprogram();\n"
             "\t// Window coordinates (viewport scale and offset), then Vulkan clip space for the surface.\n"
             "\tvec4 p = dst_reg0;\n";
        // SIMPSONS_VK_DEBUG=nanmark: a vertex whose position is NaN or infinite is moved on screen, so the triangles
        // a GPU drops (NVIDIA) or draws anyway show up.
        if (const char* dbg = std::getenv("SIMPSONS_VK_DEBUG"); dbg && std::strstr(dbg, "nanmark"))
            s << "\tif (any(isnan(p)) || any(isinf(p))) { atomicAdd(nan_count[0], 1u); if (any(isnan(p))) atomicAdd(nan_count[1], 1u); " << (out_.inputs & 1 ? "if (any(isnan(in_pos)) || any(isinf(in_pos))) atomicAdd(nan_count[2], 1u); " : "")
              << "p = vec4(0., 0., 0.5, 1.); }\n";
        s <<
             "\tvec3 window = p.xyz * viewport_scale.xyz + p.w * viewport_offset.xyz;\n"
             "\tgl_Position = vec4((window.xy - p.w * surface_half.xy) / surface_half.xy, window.z, p.w);\n"
             "\tdiff_color = dst_reg1;\n"
             "\tspec_color = dst_reg2;\n"
             "\tfog_c = dst_reg5.xxxx;\n";
        for (int i = 0; i < 9; i++) s << "\ttc" << i << " = dst_reg" << 7 + i << ";\n";
        s << "\ttc9 = dst_reg6;\n";
        // Without a written size a point's size is undefined: the Thor's GPU drew them huge (the stripes and black
        // blocks when something breaks). The program's point size output wins over SET_POINT_SIZE.
        s << "\tgl_PointSize = max(" << (outputs_.count(6) ? "dst_reg6.x" : "point_state.x") << ", 1.);\n}\n";
        out_.glsl = s.str();
    }
};

// --- Fragment programs ---------------------------------------------------------------------------------------

uint32_t fp_word(const uint8_t* p) {
    uint32_t v;
    std::memcpy(&v, p, 4);
    v = __builtin_bswap32(v);
    return (v << 16) | (v >> 16);
}

bool any_constant(const uint8_t* p) {
    for (int i = 1; i < 4; i++)
        if ((fp_word(p + 4 * i) & 3) == 2) return true;
    return false;
}

class FragmentDecompiler {
public:
    FragmentDecompiler(FragmentShader& out, uint32_t control, uint32_t dims, uint32_t shadow, uint32_t depth_rgba)
        : out_(out), control_(control), dims_(dims), shadow_(shadow), depth_rgba_(depth_rgba) {}

    void run(const uint8_t* ucode) {
        ucode_ = ucode;
        uint32_t at = 0;
        int forced_end = 0;
        for (;;) {
            for (size_t k = 0; k < ends_.size();) {
                if (ends_[k] == at) {
                    ends_.erase(ends_.begin() + static_cast<ptrdiff_t>(k));
                    level_--;
                    line("}");
                    if (loops_ > 0 && loop_ends_.count(at)) { loops_--; loop_ends_.erase(at); }
                } else {
                    k++;
                }
            }
            for (size_t k = 0; k < elses_.size();) {
                if (elses_[k] == at) {
                    elses_.erase(elses_.begin() + static_cast<ptrdiff_t>(k));
                    level_--;
                    line("}");
                    line("else");
                    line("{");
                    level_++;
                } else {
                    k++;
                }
            }
            dst = fp_word(ucode + at);
            src0 = fp_word(ucode + at + 4);
            src1 = fp_word(ucode + at + 8);
            src2 = fp_word(ucode + at + 12);
            at_ = at;
            uint32_t size = any_constant(ucode + at) ? 32 : 16;
            instruction();
            at += size;
            if (dst & 1) break;
            if (at >= 0x10000 || ++forced_end > 4096) { problem("no end"); break; }
        }
        out_.size = at;
        while (level_ > 1) {
            level_--;
            line("}");
        }
        finish();
    }

private:
    FragmentShader& out_;
    uint32_t control_, dims_, shadow_, depth_rgba_;
    const uint8_t* ucode_ = nullptr;
    uint32_t at_ = 0;
    uint32_t dst = 0, src0 = 0, src1 = 0, src2 = 0;
    std::ostringstream body_;
    int level_ = 1, loops_ = 0;
    std::vector<uint32_t> ends_, elses_;
    std::set<uint32_t> loop_ends_;
    std::set<std::string> temps_;
    std::set<std::string> inputs_;
    std::map<uint32_t, int> constants_;  // byte offset -> fc index
    bool uses_wpos_ = false;

    uint32_t opcode() const { return bits(dst, 24, 6) | (bits(src1, 31, 1) << 6); }
    bool exec_lt() const { return bits(src0, 18, 1); }
    bool exec_eq() const { return bits(src0, 19, 1); }
    bool exec_gr() const { return bits(src0, 20, 1); }
    bool always() const { return exec_lt() && exec_eq() && exec_gr(); }
    bool never() const { return !exec_lt() && !exec_eq() && !exec_gr(); }

    void problem(const std::string& what) {
        if (out_.problems.size() < 16) out_.problems.push_back(what);
    }

    void line(const std::string& code) {
        for (int i = 0; i < level_; i++) body_ << '\t';
        body_ << code << "\n";
    }

    std::string temp(const std::string& name) {
        temps_.insert(name);
        return name;
    }

    std::string mask() const {
        std::string m = ".";
        if (bits(dst, 9, 1)) m += 'x';
        if (bits(dst, 10, 1)) m += 'y';
        if (bits(dst, 11, 1)) m += 'z';
        if (bits(dst, 12, 1)) m += 'w';
        return m == "." || m == ".xyzw" ? "" : m;
    }

    std::string clamp_value(const std::string& code, uint32_t precision) {
        switch (precision) {
        case 1: return "clamp16(" + code + ")";
        case 2: return "precision_clamp(" + code + ", -2., 2.)";
        case 3: return "precision_clamp(" + code + ", -1., 1.)";
        case 4: return "precision_clamp(" + code + ", 0., 1.)";
        default: return code;
        }
    }

    std::string constant() {
        uint32_t offset = at_ + 16;
        auto it = constants_.find(offset);
        int index;
        if (it != constants_.end()) {
            index = it->second;
        } else {
            index = static_cast<int>(constants_.size());
            constants_[offset] = index;
            out_.constants.push_back(offset);
        }
        return "fc[" + std::to_string(index) + "]";
    }

    std::string input() {
        static const char* const names[] = {"wpos", "diff_color", "spec_color", "fog_c", "tc0", "tc1", "tc2",
                                            "tc3", "tc4", "tc5", "tc6", "tc7", "tc8", "tc9", "ssa"};
        uint32_t id = bits(src2, 30, 1) ? bits(src2, 19, 11) + 4 : bits(dst, 13, 4);
        if (id >= 15) {
            problem("bad input register");
            return "vec4(0.)";
        }
        if (bits(src2, 30, 1)) problem("indexed input");
        std::string name = names[id];
        if (id == 0) {
            uses_wpos_ = true;
            return "gl_FragCoord";
        }
        if (id == 14) return "vec4(gl_FrontFacing ? 1. : -1.)";
        inputs_.insert(name);
        if (id == 1 || id == 2) return "_saturate(" + name + ")";
        if (id >= 4 && bits(src2, 31, 1)) return "(" + name + " * gl_FragCoord.w)";
        return name;
    }

    // Source n (0..2) with its swizzle and modifiers.
    std::string src(int n) {
        uint32_t s = n == 0 ? src0 : n == 1 ? src1 : src2;
        uint32_t precision = bits(src1, 19 + 3 * n, 3);
        std::string r;
        switch (bits(s, 0, 2)) {
        case 0:
            if (bits(s, 8, 1)) {
                if (precision == 1) precision = 0;
                r = temp("h" + std::to_string(bits(s, 2, 6)));
            } else {
                r = temp("r" + std::to_string(bits(s, 2, 6)));
            }
            break;
        case 1: {
            uint32_t id = bits(dst, 13, 4);
            r = input();
            if (id == 1 || id == 2 || id >= 14) precision = 0;
            break;
        }
        case 2: r = constant(); break;
        default:
            problem("source register type 3");
            r = "vec4(0.)";
            precision = 0;
            break;
        }
        r += swizzle(bits(s, 9, 2), bits(s, 11, 2), bits(s, 13, 2), bits(s, 15, 2));
        bool abs = n == 0 ? bits(src0, 29, 1) : bits(s, 18, 1);
        if (abs) r = "abs(" + r + ")";
        if (precision) r = clamp_value(r, precision);
        if (bits(s, 17, 1)) r = "-" + r;
        return r;
    }

    std::string format(std::string code) {
        static const char* const keys[] = {"$0", "$1", "$2"};
        for (int k = 0; k < 3; k++)
            for (size_t at; (at = code.find(keys[k])) != std::string::npos;) code.replace(at, 2, src(k));
        for (size_t at; (at = code.find("$t")) != std::string::npos;) code.replace(at, 2, texture_name());
        return code;
    }

    std::string texture_name() { return "tex" + std::to_string(bits(dst, 17, 4)); }

    std::string cond_reg() { return temp("cc" + std::to_string(bits(src0, 31, 1))); }

    std::string raw_cond() {
        std::string sw = swizzle(bits(src0, 21, 2), bits(src0, 23, 2), bits(src0, 25, 2), bits(src0, 27, 2));
        const char* f;
        if (exec_gr() && exec_eq()) f = "greaterThanEqual";
        else if (exec_lt() && exec_eq()) f = "lessThanEqual";
        else if (exec_gr() && exec_lt()) f = "notEqual";
        else if (exec_gr()) f = "greaterThan";
        else if (exec_lt()) f = "lessThan";
        else f = "equal";
        return std::string(f) + "(" + cond_reg() + sw + ", vec4(0.))";
    }

    std::string cond() {
        if (always()) return "true";
        if (never()) return "false";
        return "any(" + raw_cond() + ")";
    }

    void set_dst(std::string code) {
        if (never()) return;
        static const char* const scale_ops[] = {"", " * 2.", " * 4.", " * 8.", "", " / 2.", " / 4.", " / 8."};
        uint32_t scale = bits(src1, 28, 3);
        if (scale) code = "(" + code + scale_ops[scale] + ")";
        uint32_t prec = bits(dst, 22, 2), op = bits(dst, 24, 6);
        bool fp16 = bits(dst, 7, 1), no_dest = bits(dst, 30, 1);
        if (!no_dest) {
            if (bits(dst, 31, 1)) {
                code = clamp_value(code, 4);
            } else if (prec) {
                bool exempt = op == 0x39 || op == 0x09 || op == 0x08 || op == 0x22 || op == 0x23 || op == 0x36 ||
                              op == 0x10 || op == 0x1E || op == 0x3C || op == 0x1D;
                if (op == 0x01 && fp16 && bits(src0, 8, 1) && bits(src0, 0, 2) == 0) exempt = true;
                if (prec == 1 && !fp16) exempt = true;
                if (!exempt) code = clamp_value(code, prec);
            }
        }
        std::string m = mask();
        code = format(code) + m;
        std::string cc = "cc" + std::to_string(bits(src0, 30, 1));
        if (no_dest) {
            if (bits(dst, 8, 1)) {
                temp(cc);
                if (always()) line(cc + m + " = " + code + ";");
                else line("if (" + cond() + ") " + cc + m + " = " + code + ";");
            }
            return;
        }
        std::string reg = temp((fp16 ? "h" : "r") + std::to_string(bits(dst, 1, 6))) + m;
        if (always()) {
            line(reg + " = " + code + ";");
        } else {
            std::string c = raw_cond() + m;
            line(reg + " = _select(" + reg + ", " + code + ", " + c + ");");
        }
        if (bits(dst, 8, 1)) {
            temp(cc);
            line(cc + m + " = " + reg + ";");
        }
    }

    void flow(const std::string& code) {
        if (always()) line(code + ";");
        else if (never()) line("// " + code + ";");
        else line("if (any(" + raw_cond() + ")) " + code + ";");
    }

    void texture(const char* func) {
        uint32_t unit = bits(dst, 17, 4);
        out_.textures |= 1u << unit;
        uint32_t dim = (dims_ >> (2 * unit)) & 3;
        std::string coord = dim == 0 ? "$0.xy" : dim == 3 ? "$0.x" : "$0.xyz";
        std::string call;
        if (!std::strcmp(func, "tex")) call = "texture($t, " + coord + ")";
        else if (!std::strcmp(func, "txp")) call = dim == 0 ? "textureProj($t, $0.xyzw)" : "texture($t, " + coord + " / $0.w)";
        else if (!std::strcmp(func, "txl")) call = "textureLod($t, " + coord + ", $1.x)";
        else if (!std::strcmp(func, "txb")) call = "texture($t, " + coord + ", $1.x)";
        else call = "textureGrad($t, " + coord + ", $1" + coord.substr(2) + ", $2" + coord.substr(2) + ")";
        // Depth compare: the reference is the coordinate's z (divided by w for TXP), as on the RSX.
        if (dim == 0 && (shadow_ >> unit & 1))
            call = !std::strcmp(func, "txp") ? "vec4(texture($t, vec3($0.xy / $0.w, $0.z / $0.w)))"
                                             : "vec4(texture($t, vec3($0.xy, $0.z)))";
        else if (depth_rgba_ >> unit & 1) call = "z24_to_rgba8(" + call + ".x)";
        if (bits(dst, 21, 1)) call = "(" + call + " * 2. - 1.)";
        set_dst(call);
    }

    void instruction() {
        uint32_t op = opcode();
        switch (op) {
        case 0x00: return;
        case 0x12: flow("discard"); return;
        // Flow control
        case 0x40: if (loops_) flow("break"); else problem("BRK outside a loop"); return;
        case 0x41: problem("CAL"); return;
        case 0x3D: case 0x3E: return;  // FENCT, FENCB: scheduling hints
        case 0x42: {  // IFE
            line("if (" + cond() + ")");
            uint32_t else_at = bits(src1, 0, 31) << 2, end_at = src2 << 2;
            if (else_at != end_at) elses_.push_back(else_at);
            ends_.push_back(end_at);
            line("{");
            level_++;
            return;
        }
        case 0x43:    // LOOP
        case 0x44: {  // REP
            uint32_t end_c = bits(src1, 2, 8), init = bits(src1, 10, 8), inc = bits(src1, 19, 8);
            if (never()) return;
            char buf[160];
            std::snprintf(buf, sizeof(buf), "for (int i%d = %u; i%d < %u; i%d += %u)", loops_, init, loops_, end_c,
                          loops_, inc ? inc : 1);
            line(always() ? std::string(buf) : "if (" + cond() + ") " + buf);
            loops_++;
            uint32_t end_at = src2 << 2;
            ends_.push_back(end_at);
            loop_ends_.insert(end_at);
            line("{");
            level_++;
            return;
        }
        case 0x45: flow("return"); return;
        // Texture unit
        case 0x15: set_dst("dFdx($0)"); return;
        case 0x16: set_dst("dFdy($0)"); return;
        case 0x39: set_dst("_builtin_normalize($0.xyz).xyzz"); return;
        case 0x2B: set_dst("($0.xyxy + $1.xxxx * $2.xzxz + $1.yyyy * $2.ywyw)"); return;
        case 0x17: texture("tex"); return;
        case 0x18: texture("txp"); return;
        case 0x19: texture("txd"); return;
        case 0x2F: texture("txl"); return;
        case 0x31: texture("txb"); return;
        case 0x25: set_dst("unpackHalf2x16(floatBitsToUint($0.x)).xyxy"); return;
        case 0x14: set_dst("unpackSnorm4x8(floatBitsToUint($0.x))"); return;
        case 0x2A: set_dst("unpackUnorm2x16(floatBitsToUint($0.x)).xyxy"); return;
        case 0x28: set_dst("unpackUnorm4x8(floatBitsToUint($0.x))"); return;
        case 0x2D: set_dst("pow(unpackUnorm4x8(floatBitsToUint($0.x)), vec4(2.2))"); return;
        // Arithmetic
        case 0x03: set_dst("($0 + $1)"); return;
        case 0x3A: set_dst("($0 / $1.x)"); return;
        case 0x3B: set_dst("_builtin_divsq($0, $1.x)"); return;
        case 0x38: set_dst("vec4(dot($0.xy, $1.xy))"); return;
        case 0x05: set_dst("vec4(dot($0.xyz, $1.xyz))"); return;
        case 0x06: set_dst("vec4(dot($0, $1))"); return;
        case 0x2E: set_dst("vec4($0.x * $1.x + $0.y * $1.y + $2.z)"); return;
        case 0x04: set_dst("fma($0, $1, $2)"); return;
        case 0x09: set_dst("max($0, $1)"); return;
        case 0x08: set_dst("min($0, $1)"); return;
        case 0x01: set_dst("$0"); return;
        case 0x02: set_dst("($0 * $1)"); return;
        case 0x1A: set_dst("_builtin_rcp($0.x).xxxx"); return;
        case 0x1B: set_dst("_builtin_rsq($0.x).xxxx"); return;
        case 0x0F: set_dst("vec4(equal($0, $1))"); return;
        case 0x21: set_dst("vec4(0.)"); return;
        case 0x0B: set_dst("vec4(greaterThanEqual($0, $1))"); return;
        case 0x0D: set_dst("vec4(greaterThan($0, $1))"); return;
        case 0x0C: set_dst("vec4(lessThanEqual($0, $1))"); return;
        case 0x0A: set_dst("vec4(lessThan($0, $1))"); return;
        case 0x0E: set_dst("vec4(notEqual($0, $1))"); return;
        case 0x20: set_dst("vec4(1.)"); return;
        case 0x22: set_dst("cos($0.xxxx)"); return;
        case 0x07: set_dst("vec4(1.0, $0.y * $1.y, $0.z, $1.w)"); return;
        case 0x36: set_dst("($0 - 2.0 * dot($0, $1) * $1)"); return;
        case 0x1C: set_dst("exp2($0.xxxx)"); return;
        case 0x11: set_dst("floor($0)"); return;
        case 0x10: set_dst("fract($0)"); return;
        case 0x1E: set_dst("lit_legacy($0)"); return;
        case 0x3C: set_dst("vec4(1.0, $0.y, ($0.y > 0. ? exp2($0.w) : 0.0), 1.0)"); return;
        case 0x1F: set_dst("($2 * (1. - $0) + $1 * $0)"); return;
        case 0x1D: set_dst("log2($0.x).xxxx"); return;
        case 0x24: set_dst("vec4(uintBitsToFloat(packHalf2x16($0.xy)))"); return;
        case 0x13: set_dst("vec4(uintBitsToFloat(packSnorm4x8($0)))"); return;
        case 0x29: set_dst("vec4(uintBitsToFloat(packUnorm2x16($0.xy)))"); return;
        case 0x27: set_dst("vec4(uintBitsToFloat(packUnorm4x8($0)))"); return;
        case 0x2C: set_dst("vec4(uintBitsToFloat(packUnorm4x8(pow($0, vec4(1. / 2.2)))))"); return;
        case 0x23: set_dst("sin($0.xxxx)"); return;
        case 0x26: set_dst("pow($0.xxxx, $1.xxxx)"); return;
        default: {
            char buf[64];
            std::snprintf(buf, sizeof(buf), "opcode 0x%x", op);
            line(std::string("// unsupported ") + buf);
            problem(buf);
            return;
        }
        }
    }

    void finish() {
        bool fp16_out = !(control_ & 0x40);
        bool depth_export = (control_ & 0xE) != 0;
        static const char* const names32[] = {"r0", "r2", "r3", "r4"};
        static const char* const names16[] = {"h0", "h4", "h6", "h8"};
        for (int i = 0; i < 4; i++) temp(fp16_out ? names16[i] : names32[i]);
        if (depth_export) temp("r1");

        std::ostringstream s;
        s << "#version 450\n\n";
        // Texture coordinates go through a global, so point sprites can replace them with gl_PointCoord.
        for (int i = 0; i < 13; i++) {
            if (!inputs_.count(kVaryings[i])) continue;
            if (i >= 3) s << "layout(location = " << i << ") in vec4 in_" << kVaryings[i] << ";\nvec4 " << kVaryings[i] << ";\n";
            else s << "layout(location = " << i << ") in vec4 " << kVaryings[i] << ";\n";
        }
        s << kDrawStateGlsl;
        s << "layout(std140, set = 0, binding = 2) uniform FragmentConstants { vec4 fc["
          << (constants_.empty() ? 1 : constants_.size()) << "]; };\n";
        for (uint32_t i = 0; i < 16; i++) {
            if (!(out_.textures & (1u << i))) continue;
            uint32_t dim = (dims_ >> (2 * i)) & 3;
            const char* type = dim == 0 && (shadow_ >> i & 1) ? "sampler2DShadow" : dim == 0 ? "sampler2D" : dim == 1 ? "samplerCube" : dim == 2 ? "sampler3D" : "sampler1D";
            s << "layout(set = 0, binding = " << 3 + i << ") uniform " << type << " tex" << i << ";\n";
        }
        for (int i = 0; i < 4; i++) s << "layout(location = " << i << ") out vec4 ocol" << i << ";\n";
        s << "\n" << kHelpersGlsl << "\n";
        for (const auto& t : temps_) s << "vec4 " << t << " = vec4(0.);\n";
        s << "\nvoid program() {\n" << body_.str() << "}\n\n";
        s << "void main() {\n";
        for (int i = 3; i < 13; i++) {
            if (!inputs_.count(kVaryings[i])) continue;
            s << "\t" << kVaryings[i] << " = point_state.y != 0. && (int(point_state.z) & " << (1 << (i - 3))
              << ") != 0 ? vec4(gl_PointCoord, 0., 1.) : in_" << kVaryings[i] << ";\n";
        }
        s << "\tprogram();\n";
        const char* const* names = fp16_out ? names16 : names32;
        s << "\tif (alpha_test.x != 0.) {\n"
             "\t\tfloat a = " << names[0] << ".a, ref = alpha_test.z;\n"
             "\t\tbool pass;\n"
             "\t\tswitch (int(alpha_test.y)) {\n"
             "\t\tcase 0: pass = false; break;\n"
             "\t\tcase 1: pass = a < ref; break;\n"
             "\t\tcase 2: pass = a == ref; break;\n"
             "\t\tcase 3: pass = a <= ref; break;\n"
             "\t\tcase 4: pass = a > ref; break;\n"
             "\t\tcase 5: pass = a != ref; break;\n"
             "\t\tcase 6: pass = a >= ref; break;\n"
             "\t\tdefault: pass = true; break;\n"
             "\t\t}\n"
             "\t\tif (!pass) discard;\n"
             "\t}\n";
        for (int i = 0; i < 4; i++) s << "\tocol" << i << " = " << names[i] << ";\n";
        if (depth_export) s << "\tgl_FragDepth = r1.z;\n";
        s << "}\n";
        out_.glsl = s.str();
    }
};

}  // namespace

VertexShader decompile_vertex_program(const uint32_t* vp, uint32_t start) {
    VertexShader out;
    VertexDecompiler(out).run(vp, start & 511);
    return out;
}

FragmentShader decompile_fragment_program(const uint8_t* ucode, uint32_t control, uint32_t texture_dims, uint32_t shadow,
                                         uint32_t depth_rgba) {
    FragmentShader out;
    FragmentDecompiler(out, control, texture_dims, shadow, depth_rgba).run(ucode);
    return out;
}

uint32_t fragment_program_size(const uint8_t* ucode) {
    uint32_t at = 0;
    for (;;) {
        bool end = fp_word(ucode + at) & 1;
        at += any_constant(ucode + at) ? 32 : 16;
        if (end || at >= 0x10000) return at;
    }
}

uint64_t fragment_program_hash(const uint8_t* ucode) {
    uint64_t h = 0xcbf29ce484222325ull;
    uint32_t at = 0;
    for (;;) {
        for (int i = 0; i < 16; i++) h = (h ^ ucode[at + i]) * 0x100000001b3ull;
        bool end = fp_word(ucode + at) & 1;
        at += any_constant(ucode + at) ? 32 : 16;
        if (end || at >= 0x10000) return h;
    }
}

}  // namespace rsx
