#pragma once

// Included first by every unit of the game library.

#include "ps2_runtime.h"
#include "ps2_runtime_macros.h"

// The same accesses as the macros of ps2_runtime_macros.h, as functions: they
// are used some 400,000 times, and this compiles much faster.
#define PS2_KIT_ACCESS(bits, type)                                                                              \
    static inline type kitRead##bits(uint8_t *m, R5900Context *c, PS2Runtime *r, uint32_t a)                    \
    {                                                                                                           \
        return PS2Runtime::isSpecialAddress(a) ? r->Load##bits(m, c, a) : Ps2FastRead##bits(m, a);              \
    }                                                                                                           \
    static inline void kitWrite##bits(uint8_t *m, R5900Context *c, PS2Runtime *r, uint32_t a, type v)           \
    {                                                                                                           \
        if (PS2Runtime::isSpecialAddress(a))                                                                    \
            r->Store##bits(m, c, a, v);                                                                         \
        else                                                                                                    \
            Ps2FastWrite##bits(m, a, v);                                                                        \
    }
PS2_KIT_ACCESS(8, uint8_t)
PS2_KIT_ACCESS(16, uint16_t)
PS2_KIT_ACCESS(32, uint32_t)
PS2_KIT_ACCESS(64, uint64_t)
PS2_KIT_ACCESS(128, __m128i)
#undef PS2_KIT_ACCESS

#undef READ8
#undef READ16
#undef READ32
#undef READ64
#undef READ128
#undef WRITE8
#undef WRITE16
#undef WRITE32
#undef WRITE64
#undef WRITE128
#define READ8(addr) kitRead8(rdram, ctx, runtime, (uint32_t)(addr))
#define READ16(addr) kitRead16(rdram, ctx, runtime, (uint32_t)(addr))
#define READ32(addr) kitRead32(rdram, ctx, runtime, (uint32_t)(addr))
#define READ64(addr) kitRead64(rdram, ctx, runtime, (uint32_t)(addr))
#define READ128(addr) kitRead128(rdram, ctx, runtime, (uint32_t)(addr))
#define WRITE8(addr, val) kitWrite8(rdram, ctx, runtime, (uint32_t)(addr), (uint8_t)(val))
#define WRITE16(addr, val) kitWrite16(rdram, ctx, runtime, (uint32_t)(addr), (uint16_t)(val))
#define WRITE32(addr, val) kitWrite32(rdram, ctx, runtime, (uint32_t)(addr), (uint32_t)(val))
#define WRITE64(addr, val) kitWrite64(rdram, ctx, runtime, (uint32_t)(addr), (uint64_t)(val))
#define WRITE128(addr, val) kitWrite128(rdram, ctx, runtime, (uint32_t)(addr), (val))

#define KUZO_GAME_FUNCTION(name) extern "C" void name(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
