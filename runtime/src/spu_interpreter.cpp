// SPU interpreter. The decoder is in spu_decode.h and the semantics of each instruction in spu_ops.h, which the
// code spu-recomp generates shares.
#include "runtime.h"
#include "spu.h"
#include "spu_decode.h"
#include "spu_ops.h"

namespace spu {

using namespace ops;

// Threaded dispatch: each handler is inlined at its own label and ends with its own indirect jump to the next
// instruction's label, which the host branch predictor learns per handler (a single shared call site mispredicts
// far more often). Labels as values are a GNU extension that Clang and GCC both support.
//
// With `kBlock`, it returns kBranch after the first taken branch (or a store into recompiled code), so that the
// dispatcher (spu_recompiled.cpp) can look for compiled code at the new address. Without it, it runs until the
// thread stops. Either way it returns kStop when the thread must end, and checks t.stop every 64K instructions.
template <bool kBlock>
int interpret(Thread& t) {
#define SPU_HANDLER_LABEL(name) &&L_##name,
    static void* const labels[] = {SPU_HANDLERS(SPU_HANDLER_LABEL)};
#undef SPU_HANDLER_LABEL
    const uint8_t* const index = decoder().index;
    uint32_t op;
#define SPU_DISPATCH()                                \
    do {                                              \
        if (++t.icount >= 0x10000) [[unlikely]] {     \
            t.executed += t.icount;                   \
            t.icount = 0;                             \
            if (t.stop) return kStop;                 \
        }                                             \
        op = t.ls32(t.pc);                            \
        goto* labels[index[op >> 21]];                \
    } while (0)
#define SPU_HANDLER_CASE(name)                                         \
    L_##name : {                                                       \
        int r = name(t, op);                                           \
        if (r == kNext) [[likely]] {                                   \
            t.pc = (t.pc + 4) & 0x3fffc;                               \
            if (kBlock && t.code_dirty) [[unlikely]] return kBranch;   \
        } else if (r == kStop) {                                       \
            return kStop;                                              \
        } else if (kBlock) {                                           \
            return kBranch;                                            \
        }                                                              \
        SPU_DISPATCH();                                                \
    }
    SPU_DISPATCH();
    SPU_HANDLERS(SPU_HANDLER_CASE)
#undef SPU_HANDLER_CASE
#undef SPU_DISPATCH
}

template int interpret<false>(Thread& t);
template int interpret<true>(Thread& t);

}  // namespace spu
