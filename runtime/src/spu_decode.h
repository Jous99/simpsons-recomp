// The SPU instruction decoder, shared by the interpreter, the run-time code analysis and spu-recomp. The decoder
// is RPCS3's: the top 11 bits of an instruction index a 2048-entry table; an instruction with a shorter opcode
// fills 2^magn consecutive entries.
#pragma once

#include <cstdint>

// X(magn, opcode, NAME) for every instruction; NAME is its handler in spu_ops.h.
#define SPU_DECODE(X) \
    X(0, 0x0, STOP) \
    X(0, 0x1, NOP) \
    X(0, 0x2, NOP) \
    X(0, 0x3, NOP) \
    X(0, 0xc, MFSPR) \
    X(0, 0xd, RDCH) \
    X(0, 0xf, RCHCNT) \
    X(0, 0x40, SF) \
    X(0, 0x41, OR) \
    X(0, 0x42, BG) \
    X(0, 0x48, SFH) \
    X(0, 0x49, NOR) \
    X(0, 0x53, ABSDB) \
    X(0, 0x58, ROT) \
    X(0, 0x59, ROTM) \
    X(0, 0x5a, ROTMA) \
    X(0, 0x5b, SHL) \
    X(0, 0x5c, ROTH) \
    X(0, 0x5d, ROTHM) \
    X(0, 0x5e, ROTMAH) \
    X(0, 0x5f, SHLH) \
    X(0, 0x78, ROTI) \
    X(0, 0x79, ROTMI) \
    X(0, 0x7a, ROTMAI) \
    X(0, 0x7b, SHLI) \
    X(0, 0x7c, ROTHI) \
    X(0, 0x7d, ROTHMI) \
    X(0, 0x7e, ROTMAHI) \
    X(0, 0x7f, SHLHI) \
    X(0, 0xc0, A) \
    X(0, 0xc1, AND) \
    X(0, 0xc2, CG) \
    X(0, 0xc8, AH) \
    X(0, 0xc9, NAND) \
    X(0, 0xd3, AVGB) \
    X(0, 0x10c, NOP)  /* MTSPR */ \
    X(0, 0x10d, WRCH) \
    X(0, 0x128, BIZ) \
    X(0, 0x129, BINZ) \
    X(0, 0x12a, BIHZ) \
    X(0, 0x12b, BIHNZ) \
    X(0, 0x140, STOPD) \
    X(0, 0x144, STQX) \
    X(0, 0x1a8, BI) \
    X(0, 0x1a9, BISL) \
    X(0, 0x1aa, IRET) \
    X(0, 0x1ab, BISLED) \
    X(0, 0x1ac, NOP)  /* HBR */ \
    X(0, 0x1b0, GB) \
    X(0, 0x1b1, GBH) \
    X(0, 0x1b2, GBB) \
    X(0, 0x1b4, FSM) \
    X(0, 0x1b5, FSMH) \
    X(0, 0x1b6, FSMB) \
    X(0, 0x1b8, FREST) \
    X(0, 0x1b9, FRSQEST) \
    X(0, 0x1c4, LQX) \
    X(0, 0x1cc, ROTQBYBI) \
    X(0, 0x1cd, ROTQMBYBI) \
    X(0, 0x1cf, SHLQBYBI) \
    X(0, 0x1d4, CBX) \
    X(0, 0x1d5, CHX) \
    X(0, 0x1d6, CWX) \
    X(0, 0x1d7, CDX) \
    X(0, 0x1d8, ROTQBI) \
    X(0, 0x1d9, ROTQMBI) \
    X(0, 0x1db, SHLQBI) \
    X(0, 0x1dc, ROTQBY) \
    X(0, 0x1dd, ROTQMBY) \
    X(0, 0x1df, SHLQBY) \
    X(0, 0x1f0, ORX) \
    X(0, 0x1f4, CBD) \
    X(0, 0x1f5, CHD) \
    X(0, 0x1f6, CWD) \
    X(0, 0x1f7, CDD) \
    X(0, 0x1f8, ROTQBII) \
    X(0, 0x1f9, ROTQMBII) \
    X(0, 0x1fb, SHLQBII) \
    X(0, 0x1fc, ROTQBYI) \
    X(0, 0x1fd, ROTQMBYI) \
    X(0, 0x1ff, SHLQBYI) \
    X(0, 0x201, NOP) \
    X(0, 0x240, CGT) \
    X(0, 0x241, XOR) \
    X(0, 0x248, CGTH) \
    X(0, 0x249, EQV) \
    X(0, 0x250, CGTB) \
    X(0, 0x253, SUMB) \
    X(0, 0x258, HGT) \
    X(0, 0x2a5, CLZ) \
    X(0, 0x2a6, XSWD) \
    X(0, 0x2ae, XSHW) \
    X(0, 0x2b4, CNTB) \
    X(0, 0x2b6, XSBH) \
    X(0, 0x2c0, CLGT) \
    X(0, 0x2c1, ANDC) \
    X(0, 0x2c2, FCGT) \
    X(0, 0x2c3, DFCGT) \
    X(0, 0x2c4, FA) \
    X(0, 0x2c5, FS) \
    X(0, 0x2c6, FM) \
    X(0, 0x2c8, CLGTH) \
    X(0, 0x2c9, ORC) \
    X(0, 0x2ca, FCMGT) \
    X(0, 0x2cb, DFCMGT) \
    X(0, 0x2cc, DFA) \
    X(0, 0x2cd, DFS) \
    X(0, 0x2ce, DFM) \
    X(0, 0x2d0, CLGTB) \
    X(0, 0x2d8, HLGT) \
    X(0, 0x35c, DFMA) \
    X(0, 0x35d, DFMS) \
    X(0, 0x35e, DFNMS) \
    X(0, 0x35f, DFNMA) \
    X(0, 0x3c0, CEQ) \
    X(0, 0x3ce, MPYHHU) \
    X(0, 0x340, ADDX) \
    X(0, 0x341, SFX) \
    X(0, 0x342, CGX) \
    X(0, 0x343, BGX) \
    X(0, 0x346, MPYHHA) \
    X(0, 0x34e, MPYHHAU) \
    X(0, 0x398, FSCRRD) \
    X(0, 0x3b8, FESD) \
    X(0, 0x3b9, FRDS) \
    X(0, 0x3ba, FSCRWR) \
    X(0, 0x3bf, DFTSV) \
    X(0, 0x3c2, FCEQ) \
    X(0, 0x3c3, DFCEQ) \
    X(0, 0x3c4, MPY) \
    X(0, 0x3c5, MPYH) \
    X(0, 0x3c6, MPYHH) \
    X(0, 0x3c7, MPYS) \
    X(0, 0x3c8, CEQH) \
    X(0, 0x3ca, FCMEQ) \
    X(0, 0x3cb, DFCMEQ) \
    X(0, 0x3cc, MPYU) \
    X(0, 0x3d0, CEQB) \
    X(0, 0x3d4, FI) \
    X(0, 0x3d8, HEQ) \
    X(1, 0x1d8, CFLTS) \
    X(1, 0x1d9, CFLTU) \
    X(1, 0x1da, CSFLT) \
    X(1, 0x1db, CUFLT) \
    X(2, 0x40, BRZ) \
    X(2, 0x41, STQA) \
    X(2, 0x42, BRNZ) \
    X(2, 0x44, BRHZ) \
    X(2, 0x46, BRHNZ) \
    X(2, 0x47, STQR) \
    X(2, 0x60, BRA) \
    X(2, 0x61, LQA) \
    X(2, 0x62, BRASL) \
    X(2, 0x64, BR) \
    X(2, 0x65, FSMBI) \
    X(2, 0x66, BRSL) \
    X(2, 0x67, LQR) \
    X(2, 0x81, IL) \
    X(2, 0x82, ILHU) \
    X(2, 0x83, ILH) \
    X(2, 0xc1, IOHL) \
    X(3, 0x4, ORI) \
    X(3, 0x5, ORHI) \
    X(3, 0x6, ORBI) \
    X(3, 0xc, SFI) \
    X(3, 0xd, SFHI) \
    X(3, 0x14, ANDI) \
    X(3, 0x15, ANDHI) \
    X(3, 0x16, ANDBI) \
    X(3, 0x1c, AI) \
    X(3, 0x1d, AHI) \
    X(3, 0x24, STQD) \
    X(3, 0x34, LQD) \
    X(3, 0x44, XORI) \
    X(3, 0x45, XORHI) \
    X(3, 0x46, XORBI) \
    X(3, 0x4c, CGTI) \
    X(3, 0x4d, CGTHI) \
    X(3, 0x4e, CGTBI) \
    X(3, 0x4f, HGTI) \
    X(3, 0x5c, CLGTI) \
    X(3, 0x5d, CLGTHI) \
    X(3, 0x5e, CLGTBI) \
    X(3, 0x5f, HLGTI) \
    X(3, 0x74, MPYI) \
    X(3, 0x75, MPYUI) \
    X(3, 0x7c, CEQI) \
    X(3, 0x7d, CEQHI) \
    X(3, 0x7e, CEQBI) \
    X(3, 0x7f, HEQI) \
    X(4, 0x8, NOP)  /* HBRA */ \
    X(4, 0x9, NOP)  /* HBRR */ \
    X(4, 0x21, ILA) \
    X(7, 0x8, SELB) \
    X(7, 0xb, SHUFB) \
    X(7, 0xc, MPYA) \
    X(7, 0xd, FNMS) \
    X(7, 0xe, FMA) \
    X(7, 0xf, FMS)

// Every handler once, UNK (unknown instruction) first.
#define SPU_HANDLERS(X) \
    X(UNK) X(STOP) X(NOP) X(MFSPR) X(RDCH) X(RCHCNT) X(SF) X(OR) X(BG) X(SFH) X(NOR) X(ABSDB) X(ROT) X(ROTM) \
    X(ROTMA) X(SHL) X(ROTH) X(ROTHM) X(ROTMAH) X(SHLH) X(ROTI) X(ROTMI) X(ROTMAI) X(SHLI) X(ROTHI) X(ROTHMI) \
    X(ROTMAHI) X(SHLHI) X(A) X(AND) X(CG) X(AH) X(NAND) X(AVGB) X(WRCH) X(BIZ) X(BINZ) X(BIHZ) X(BIHNZ) \
    X(STOPD) X(STQX) X(BI) X(BISL) X(IRET) X(BISLED) X(GB) X(GBH) X(GBB) X(FSM) X(FSMH) X(FSMB) X(FREST) \
    X(FRSQEST) X(LQX) X(ROTQBYBI) X(ROTQMBYBI) X(SHLQBYBI) X(CBX) X(CHX) X(CWX) X(CDX) X(ROTQBI) X(ROTQMBI) \
    X(SHLQBI) X(ROTQBY) X(ROTQMBY) X(SHLQBY) X(ORX) X(CBD) X(CHD) X(CWD) X(CDD) X(ROTQBII) X(ROTQMBII) \
    X(SHLQBII) X(ROTQBYI) X(ROTQMBYI) X(SHLQBYI) X(CGT) X(XOR) X(CGTH) X(EQV) X(CGTB) X(SUMB) X(HGT) X(CLZ) \
    X(XSWD) X(XSHW) X(CNTB) X(XSBH) X(CLGT) X(ANDC) X(FCGT) X(DFCGT) X(FA) X(FS) X(FM) X(CLGTH) X(ORC) X(FCMGT) \
    X(DFCMGT) X(DFA) X(DFS) X(DFM) X(CLGTB) X(HLGT) X(DFMA) X(DFMS) X(DFNMS) X(DFNMA) X(CEQ) X(MPYHHU) X(ADDX) \
    X(SFX) X(CGX) X(BGX) X(MPYHHA) X(MPYHHAU) X(FSCRRD) X(FESD) X(FRDS) X(FSCRWR) X(DFTSV) X(FCEQ) X(DFCEQ) \
    X(MPY) X(MPYH) X(MPYHH) X(MPYS) X(CEQH) X(FCMEQ) X(DFCMEQ) X(MPYU) X(CEQB) X(FI) X(HEQ) X(CFLTS) X(CFLTU) \
    X(CSFLT) X(CUFLT) X(BRZ) X(STQA) X(BRNZ) X(BRHZ) X(BRHNZ) X(STQR) X(BRA) X(LQA) X(BRASL) X(BR) X(FSMBI) \
    X(BRSL) X(LQR) X(IL) X(ILHU) X(ILH) X(IOHL) X(ORI) X(ORHI) X(ORBI) X(SFI) X(SFHI) X(ANDI) X(ANDHI) X(ANDBI) \
    X(AI) X(AHI) X(STQD) X(LQD) X(XORI) X(XORHI) X(XORBI) X(CGTI) X(CGTHI) X(CGTBI) X(HGTI) X(CLGTI) X(CLGTHI) \
    X(CLGTBI) X(HLGTI) X(MPYI) X(MPYUI) X(CEQI) X(CEQHI) X(CEQBI) X(HEQI) X(ILA) X(SELB) X(SHUFB) X(MPYA) \
    X(FNMS) X(FMA) X(FMS)

namespace spu {

// Handler index of every 2048-entry slot (position in SPU_HANDLERS), and the handler names.
struct Decoder {
    uint8_t index[2048];
    const char* names[256];
    unsigned count = 0;
    Decoder() {
#define SPU_DECODER_NAME(name) names[count++] = #name;
        SPU_HANDLERS(SPU_DECODER_NAME)
#undef SPU_DECODER_NAME
        for (auto& i : index) i = 0;
#define SPU_DECODER_ENTRY(magn, value, name) fill(magn, value, #name);
        SPU_DECODE(SPU_DECODER_ENTRY)
#undef SPU_DECODER_ENTRY
    }
    void fill(unsigned magn, unsigned value, const char* name) {
        unsigned h = 0;
        while (h < count && !same(names[h], name)) h++;
        for (unsigned i = 0; i < (1u << magn); i++) index[value << magn | i] = static_cast<uint8_t>(h);
    }
    static bool same(const char* a, const char* b) {
        while (*a && *a == *b) a++, b++;
        return *a == *b;
    }
    unsigned handler(uint32_t op) const { return index[op >> 21]; }
    const char* name(uint32_t op) const { return names[index[op >> 21]]; }
};

inline const Decoder& decoder() {
    static const Decoder d;
    return d;
}

}  // namespace spu
