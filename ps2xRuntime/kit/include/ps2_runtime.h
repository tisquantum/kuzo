#pragma once

// The runtime as the game library sees it: the same names the recompiler
// writes, each a call into the program (runtime/ps2_game_library.h).

#include <cstdint>
#include <cstring>

#include "ps2_call_list.h"
#include "runtime/ps2_address.h"
#include "runtime/ps2_game_library.h"
#include "runtime/r5900_context.h"

extern Ps2GameHost g_host;

class PS2Runtime
{
public:
    enum class GuestBranchKind
    {
        DirectJump,
        DirectCall,
        IndirectJump,
        IndirectCall,
        Return,
    };

    bool dispatchGuestBranch(uint8_t *m, R5900Context *c, uint32_t target, uint32_t source, uint32_t fallthrough, GuestBranchKind kind, const char *name)
    {
        return g_host.dispatchGuestBranch(this, m, c, target, source, fallthrough, static_cast<int>(kind), name);
    }
    bool eeCheckpointDue(uint32_t cycles = 32u) { return g_host.eeCheckpointDue(this, cycles); }
    void SignalException(R5900Context *c, PS2Exception exception) { g_host.signalException(this, c, exception); }
    void executeVU0Microprogram(uint8_t *m, R5900Context *c, uint32_t address, uint32_t maxCycles = 4096) { g_host.executeVU0Microprogram(this, m, c, address, maxCycles); }
    void vu0StartMicroProgram(uint8_t *m, R5900Context *c, uint32_t address) { g_host.vu0StartMicroProgram(this, m, c, address); }
    void handleSyscall(uint8_t *m, R5900Context *c, uint32_t encodedId = 0u) { g_host.handleSyscall(this, m, c, encodedId); }
    void handleBreak(uint8_t *m, R5900Context *c) { g_host.handleBreak(this, m, c); }
    void handleTrap(uint8_t *m, R5900Context *c) { g_host.handleTrap(this, m, c); }
    void handleTLBR(uint8_t *m, R5900Context *c) { g_host.handleTLBR(this, m, c); }
    void handleTLBWI(uint8_t *m, R5900Context *c) { g_host.handleTLBWI(this, m, c); }
    void handleTLBWR(uint8_t *m, R5900Context *c) { g_host.handleTLBWR(this, m, c); }
    void handleTLBP(uint8_t *m, R5900Context *c) { g_host.handleTLBP(this, m, c); }
    void clearLLBit(R5900Context *c) { g_host.clearLLBit(this, c); }

    uint8_t Load8(uint8_t *m, R5900Context *c, uint32_t a) { return g_host.load8(this, m, c, a); }
    uint16_t Load16(uint8_t *m, R5900Context *c, uint32_t a) { return g_host.load16(this, m, c, a); }
    uint32_t Load32(uint8_t *m, R5900Context *c, uint32_t a) { return g_host.load32(this, m, c, a); }
    uint64_t Load64(uint8_t *m, R5900Context *c, uint32_t a) { return g_host.load64(this, m, c, a); }
    __m128i Load128(uint8_t *m, R5900Context *c, uint32_t a) { return g_host.load128(this, m, c, a); }
    void Store8(uint8_t *m, R5900Context *c, uint32_t a, uint8_t v) { g_host.store8(this, m, c, a, v); }
    void Store16(uint8_t *m, R5900Context *c, uint32_t a, uint16_t v) { g_host.store16(this, m, c, a, v); }
    void Store32(uint8_t *m, R5900Context *c, uint32_t a, uint32_t v) { g_host.store32(this, m, c, a, v); }
    void Store64(uint8_t *m, R5900Context *c, uint32_t a, uint64_t v) { g_host.store64(this, m, c, a, v); }
    void Store128(uint8_t *m, R5900Context *c, uint32_t a, __m128i v) { g_host.store128(this, m, c, a, &v); }

    static constexpr bool isSpecialAddress(uint32_t address) { return Ps2IsSpecialAddress(address); }
};

#define ps2TraceGuestWrite(...) ((void)0)

// Called by the generated code like functions; filled in when the library is loaded.
#define PS2_KIT_DECLARE(name) extern Ps2GuestFunction name;
namespace ps2_syscalls
{
    PS2_SYSCALL_LIST(PS2_KIT_DECLARE)
}
namespace ps2_stubs
{
    PS2_STUB_LIST(PS2_KIT_DECLARE)
}
#undef PS2_KIT_DECLARE
