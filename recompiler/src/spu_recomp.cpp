// spu-recomp: turns the SPU code the runtime recorded (<data>/spu_cache/records.bin) into C++.
//
//   spu-recomp <records.bin> <output dir>
//
// Each record is the region of code reachable from one entry point (spu_analysis.h). Regions are grouped into
// units: a region whose instructions are all part of a larger region (same addresses, same words) becomes another
// entry of that region's unit, so the code of a function is compiled once with all the places it is entered from.
// Every unit becomes one C++ function that runs the instructions with the interpreter's handlers (spu_ops.h),
// with direct branches inside the unit turned into gotos. The runtime enters a unit only while the local store
// holds exactly its instructions (spu_recompiled.h).
//
// Output: spu_units.cpp (the table) and kParts files spu_part_NN.cpp with the functions. Files whose contents did
// not change are not written again, so the build recompiles only what changed.
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "spu_analysis.h"
#include "spu_decode.h"
#include "spu_recompiled.h"

namespace fs = std::filesystem;
using namespace spu;

namespace {

constexpr int kParts = 16;

struct Record {
    uint32_t entry;
    uint64_t hash;
    std::vector<std::pair<uint32_t, uint32_t>> code;  // (address, word), sorted
};

struct Unit {
    uint64_t hash;
    std::map<uint32_t, uint32_t> code;
    std::set<uint32_t> entries;
};

std::vector<Record> read_records(const fs::path& path) {
    std::vector<Record> out;
    std::ifstream f(path, std::ios::binary);
    if (!f) return out;
    std::unordered_set<uint64_t> seen;
    uint32_t bad = 0;
    for (;;) {
        uint32_t head[4];
        uint64_t hash;
        if (!f.read(reinterpret_cast<char*>(head), 16) || !f.read(reinterpret_cast<char*>(&hash), 8)) break;
        if (head[0] != kRecordMagic || head[2] > kMaxRegion) {
            std::fprintf(stderr, "spu-recomp: %s is damaged after %zu records\n", path.string().c_str(), out.size());
            break;
        }
        Record r{head[1], hash, {}};
        std::vector<uint32_t> body(size_t{head[2]} * 2);
        if (!f.read(reinterpret_cast<char*>(body.data()), static_cast<std::streamsize>(body.size() * 4))) break;
        uint64_t h = kHashStart;
        bool sorted = true;
        for (size_t i = 0; i < head[2]; i++) {
            r.code.emplace_back(body[2 * i], body[2 * i + 1]);
            h = hash_add(h, body[2 * i], body[2 * i + 1]);
            if (i && body[2 * i] <= body[2 * i - 2]) sorted = false;
        }
        if (h != hash || !sorted || r.code.empty()) { bad++; continue; }
        if (!seen.insert(hash ^ (uint64_t{r.entry} * 0x9e3779b97f4a7c15ull)).second) continue;
        out.push_back(std::move(r));
    }
    if (bad) std::fprintf(stderr, "spu-recomp: skipped %u records whose hash does not match\n", bad);
    return out;
}

std::vector<Unit> make_units(std::vector<Record>& records) {
    std::sort(records.begin(), records.end(), [](const Record& a, const Record& b) {
        if (a.code.size() != b.code.size()) return a.code.size() > b.code.size();
        if (a.entry != b.entry) return a.entry < b.entry;
        return a.hash < b.hash;
    });
    std::vector<Unit> units;
    std::unordered_map<uint64_t, std::vector<uint32_t>> at;  // (address, word) -> units with that instruction
    auto key = [](uint32_t a, uint32_t w) { return (uint64_t{a} << 32) | w; };
    for (const Record& r : records) {
        uint32_t entry_word = 0;
        for (auto& [a, w] : r.code)
            if (a == r.entry) entry_word = w;
        bool placed = false;
        auto it = at.find(key(r.entry, entry_word));
        if (it != at.end()) {
            for (uint32_t u : it->second) {
                const auto& code = units[u].code;
                bool inside = std::all_of(r.code.begin(), r.code.end(), [&](const auto& aw) {
                    auto c = code.find(aw.first);
                    return c != code.end() && c->second == aw.second;
                });
                if (inside) {
                    units[u].entries.insert(r.entry);
                    placed = true;
                    break;
                }
            }
        }
        if (placed) continue;
        Unit u{r.hash, {r.code.begin(), r.code.end()}, {r.entry}};
        uint32_t idx = static_cast<uint32_t>(units.size());
        for (auto& [a, w] : r.code) at[key(a, w)].push_back(idx);
        units.push_back(std::move(u));
    }
    return units;
}

bool is(const char* name, std::initializer_list<const char*> set) {
    for (const char* s : set)
        if (std::string_view(name) == s) return true;
    return false;
}

std::string hex(uint32_t v, int digits = 5) {
    char b[16];
    std::snprintf(b, sizeof b, "0x%0*x", digits, v);
    return b;
}

// The C++ function of one unit.
void emit_unit(std::ostream& o, const Unit& u, uint32_t idx) {
    const Decoder& d = decoder();
    std::set<uint32_t> labels(u.entries.begin(), u.entries.end());
    for (auto& [a, w] : u.code) {
        FlowInfo f = flow_of(w, a);
        if ((f.flow == Flow::kBranch || f.flow == Flow::kCondBranch || f.flow == Flow::kCall) && u.code.count(f.target))
            labels.insert(f.target);
    }
    auto may_stop = [](const char* n) {
        return is(n, {"RDCH", "WRCH", "HEQ", "HEQI", "HGT", "HGTI", "HLGT", "HLGTI"});
    };
    // Leaders: where a straight run of instructions starts, for the instruction count.
    std::set<uint32_t> leaders(labels);
    uint32_t prev = ~0u;
    for (auto& [a, w] : u.code) {
        if (prev == ~0u || prev + 4 != a || flow_of(u.code.at(prev), prev).flow != Flow::kNext) leaders.insert(a);
        prev = a;
    }
    std::map<uint32_t, uint32_t> run_length;
    {
        uint32_t lead = 0, n = 0;
        bool open = false;
        for (auto& [a, w] : u.code) {
            if (leaders.count(a)) {
                if (open) run_length[lead] = n;
                lead = a, n = 0, open = true;
            }
            n++;
        }
        if (open) run_length[lead] = n;
    }

    auto go = [&](uint32_t from, uint32_t target) {
        std::ostringstream s;
        if (u.code.count(target)) {
            s << "{ ";
            if (target <= from) s << "if (--t.slice == 0) { t.pc = " << hex(target) << "; return 1; } ";
            s << "goto L_" << std::hex << target << std::dec << "; }";
        } else {
            s << "{ t.pc = " << hex(target) << "; return 1; }";
        }
        return s.str();
    };

    o << "int spu_unit_" << idx << "(Thread& t) {\n";
    o << "dispatch:\n    if (--t.slice == 0) return 1;\n    switch (t.pc) {\n";
    for (uint32_t e : u.entries) o << "    case " << hex(e) << ": goto L_" << std::hex << e << std::dec << ";\n";
    o << "    default: return 1;\n    }\n";
    for (auto it = u.code.begin(); it != u.code.end(); ++it) {
        uint32_t a = it->first, w = it->second;
        const char* n = d.name(w);
        FlowInfo f = flow_of(w, a);
        uint32_t next = (a + 4) & 0x3fffc;
        std::string op = hex(w, 8) + "u";
        std::string call = std::string(n) + "(t, " + op + ")";
        if (labels.count(a)) o << "L_" << std::hex << a << std::dec << ":\n";
        if (auto rl = run_length.find(a); rl != run_length.end()) o << "    t.icount += " << rl->second << ";\n";
        o << "    ";
        bool falls = true;
        switch (f.flow) {
        case Flow::kNext:
            if (may_stop(n)) {
                o << "t.pc = " << hex(a) << "; { int r = " << call << "; if (r == 2) return 2; if (r == 1) goto dispatch; "
                  << "if (SPU_LEAVE()) { t.pc = " << hex(next) << "; return 1; } }";
            } else if (is(n, {"STQD", "STQX", "STQA", "STQR"})) {
                if (is(n, {"STQR"})) o << "t.pc = " << hex(a) << "; ";
                o << call << "; if (t.code_dirty) { t.pc = " << hex(next) << "; return 1; }";
            } else if (is(n, {"LQR"})) {
                o << "t.pc = " << hex(a) << "; " << call << ";";
            } else {
                o << call << ";";
            }
            break;
        case Flow::kBranch:
            o << go(a, f.target);
            falls = false;
            break;
        case Flow::kCondBranch:
            o << "t.pc = " << hex(a) << "; if (" << call << " == 1) " << go(a, f.target);
            break;
        case Flow::kCall:
            o << "t.pc = " << hex(a) << "; " << call << "; " << go(a, f.target);
            falls = false;
            break;
        case Flow::kIndirect:
            o << "t.pc = " << hex(a) << "; " << call << "; goto dispatch;";
            falls = false;
            break;
        case Flow::kIndirectCall:
            o << "t.pc = " << hex(a) << "; if (" << call << " == 1) goto dispatch;";
            break;
        case Flow::kStop:
            o << "t.pc = " << hex(a) << "; { int r = " << call << "; if (r == 2) return 2; if (r == 1) goto dispatch; "
              << "if (SPU_LEAVE()) { t.pc = " << hex(next) << "; return 1; } }";
            break;
        case Flow::kEnd:
            o << "t.pc = " << hex(a) << "; if (" << call << " == 2) return 2; goto dispatch;";
            falls = false;
            break;
        }
        o << "\n";
        auto nx = std::next(it);
        if (falls && (nx == u.code.end() || nx->first != next)) o << "    t.pc = " << hex(next) << "; return 1;\n";
    }
    o << "    return 1;\n}\n\n";
}

// Writes `text` to `path` unless the file already holds it.
bool write_if_changed(const fs::path& path, const std::string& text) {
    {
        std::ifstream f(path, std::ios::binary);
        if (f) {
            std::stringstream s;
            s << f.rdbuf();
            if (s.str() == text) return false;
        }
    }
    std::ofstream f(path, std::ios::binary);
    f << text;
    if (!f) {
        std::fprintf(stderr, "spu-recomp: cannot write %s\n", path.string().c_str());
        std::exit(1);
    }
    return true;
}

const char* kPrelude =
    "// Generated by spu-recomp from recorded SPU code: do not edit, do not commit.\n"
    "#include \"spu_ops.h\"\n\n"
    "#pragma clang diagnostic ignored \"-Wunused-label\"\n\n"
    "// Compiled code goes back to the dispatcher when the code it runs may have changed.\n"
    "#define SPU_LEAVE() (t.code_dirty || t.foreign_write.load(std::memory_order_relaxed))\n\n"
    "namespace spu {\nusing namespace ops;\n\n";

}  // namespace

int main(int argc, char** argv) {
    if (argc != 3) {
        std::fprintf(stderr, "usage: spu-recomp <records.bin> <output dir>\n");
        return 2;
    }
    fs::path out = argv[2];
    fs::create_directories(out);
    std::vector<Record> records = read_records(argv[1]);
    std::vector<Unit> units = make_units(records);

    std::vector<std::ostringstream> parts(kParts);
    for (auto& p : parts) p << kPrelude;
    uint64_t insns = 0, entries = 0;
    for (uint32_t i = 0; i < units.size(); i++) {
        emit_unit(parts[i % kParts], units[i], i);
        insns += units[i].code.size();
        entries += units[i].entries.size();
    }
    int changed = 0;
    for (int p = 0; p < kParts; p++) {
        parts[p] << "}  // namespace spu\n";
        char name[32];
        std::snprintf(name, sizeof name, "spu_part_%02d.cpp", p);
        changed += write_if_changed(out / name, parts[p].str());
    }

    std::ostringstream t;
    t << "// Generated by spu-recomp from recorded SPU code: do not edit, do not commit.\n"
         "#include \"spu_recompiled.h\"\n\nnamespace spu {\n\n";
    for (uint32_t i = 0; i < units.size(); i++) t << "int spu_unit_" << i << "(Thread& t);\n";
    t << "\nnamespace {\n";
    for (uint32_t i = 0; i < units.size(); i++) {
        const Unit& u = units[i];
        std::vector<std::pair<uint32_t, uint32_t>> runs;
        for (auto& [a, w] : u.code) {
            if (!runs.empty() && runs.back().first + 4 * runs.back().second == a) runs.back().second++;
            else runs.emplace_back(a, 1);
        }
        t << "const uint32_t runs" << i << "[] = {";
        for (auto& [a, n] : runs) t << hex(a) << "," << n << ",";
        t << "};\nconst uint32_t words" << i << "[] = {";
        int col = 0;
        for (auto& [a, w] : u.code) t << ((col++ % 8) ? "" : "\n") << hex(w, 8) << "u,";
        t << "};\nconst uint32_t entries" << i << "[] = {";
        for (uint32_t e : u.entries) t << hex(e) << ",";
        t << "};\n";
    }
    if (!units.empty()) {
        t << "\nconst CompiledUnit units[] = {\n";
        for (uint32_t i = 0; i < units.size(); i++) {
            char h[24];
            std::snprintf(h, sizeof h, "0x%016llxull", static_cast<unsigned long long>(units[i].hash));
            t << "    {spu_unit_" << i << ", " << h << ", runs" << i << ", sizeof runs" << i << " / 8, words" << i
              << ", entries" << i << ", sizeof entries" << i << " / 4},\n";
        }
        t << "};\n";
    }
    t << "}  // namespace\n\nconst CompiledTable g_compiled_units = {" << (units.empty() ? "nullptr" : "units") << ", "
      << units.size() << "};\n\n}  // namespace spu\n";
    changed += write_if_changed(out / "spu_units.cpp", t.str());

    std::printf("spu-recomp: %zu regions -> %zu units, %llu instructions, %llu entries; %d files changed\n",
                records.size(), units.size(), static_cast<unsigned long long>(insns),
                static_cast<unsigned long long>(entries), changed);
    return 0;
}
