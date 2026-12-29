#pragma once

// What the program hands to the game library: the code recompiled from the
// player's own disc and compiled on their PC (ps2_game_build.cpp). Included by
// both sides, so it uses nothing from the C++ library.

#include <cstdint>

#include "runtime/r5900_context.h"

class PS2Runtime;
using Ps2GuestFunction = void (*)(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);

struct Ps2GameHost
{
    uint32_t hostSize;    // sizeof(Ps2GameHost)
    uint32_t contextSize; // sizeof(R5900Context)
    uint32_t syscallCount, stubCount;
    const Ps2GuestFunction *syscalls; // in the order of PS2_SYSCALL_LIST
    const Ps2GuestFunction *stubs;    // in the order of PS2_STUB_LIST

    bool (*dispatchGuestBranch)(PS2Runtime *, uint8_t *, R5900Context *, uint32_t target, uint32_t source, uint32_t fallthrough, int kind, const char *name);
    bool (*eeCheckpointDue)(PS2Runtime *, uint32_t cycles);
    void (*signalException)(PS2Runtime *, R5900Context *, int exception);
    void (*executeVU0Microprogram)(PS2Runtime *, uint8_t *, R5900Context *, uint32_t address, uint32_t maxCycles);
    void (*vu0StartMicroProgram)(PS2Runtime *, uint8_t *, R5900Context *, uint32_t address);
    void (*handleSyscall)(PS2Runtime *, uint8_t *, R5900Context *, uint32_t encodedId);
    void (*handleBreak)(PS2Runtime *, uint8_t *, R5900Context *);
    void (*handleTrap)(PS2Runtime *, uint8_t *, R5900Context *);
    void (*handleTLBR)(PS2Runtime *, uint8_t *, R5900Context *);
    void (*handleTLBWI)(PS2Runtime *, uint8_t *, R5900Context *);
    void (*handleTLBWR)(PS2Runtime *, uint8_t *, R5900Context *);
    void (*handleTLBP)(PS2Runtime *, uint8_t *, R5900Context *);
    void (*clearLLBit)(PS2Runtime *, R5900Context *);

    uint8_t (*load8)(PS2Runtime *, uint8_t *, R5900Context *, uint32_t);
    uint16_t (*load16)(PS2Runtime *, uint8_t *, R5900Context *, uint32_t);
    uint32_t (*load32)(PS2Runtime *, uint8_t *, R5900Context *, uint32_t);
    uint64_t (*load64)(PS2Runtime *, uint8_t *, R5900Context *, uint32_t);
    __m128i (*load128)(PS2Runtime *, uint8_t *, R5900Context *, uint32_t);
    void (*store8)(PS2Runtime *, uint8_t *, R5900Context *, uint32_t, uint8_t);
    void (*store16)(PS2Runtime *, uint8_t *, R5900Context *, uint32_t, uint16_t);
    void (*store32)(PS2Runtime *, uint8_t *, R5900Context *, uint32_t, uint32_t);
    void (*store64)(PS2Runtime *, uint8_t *, R5900Context *, uint32_t, uint64_t);
    void (*store128)(PS2Runtime *, uint8_t *, R5900Context *, uint32_t, const __m128i *);

    void (*vu0MacroFlags)(R5900Context *, const __m128 *, uint32_t dest);
};

struct Ps2GameEntry
{
    uint32_t address;
    Ps2GuestFunction function;
};

// The library's one export. Null when it was made for another program.
using Ps2GameLibraryEntries = const Ps2GameEntry *(*)(const Ps2GameHost *host, uint32_t *count);
#define PS2_GAME_LIBRARY_EXPORT "kuzoGameEntries"
