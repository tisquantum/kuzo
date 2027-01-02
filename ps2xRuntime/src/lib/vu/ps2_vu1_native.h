#pragma once

#include "runtime/ps2_vu1.h"
#include "ps2_vu1_spec.h"

#include <cstdint>

// A VF write that is not architecturally visible yet. The interpreter queues
// it with the remaining FMAC latency so the next instructions still see the
// old register.
struct VuTailWrite
{
    float value[4]{};
    uint32_t reg = 0u;
    uint32_t lanes = 0u;
    uint32_t index = 0u;
    uint32_t pad = 0u;
};

struct VuClipTail
{
    uint32_t working = 0u;
    uint32_t index = 0u;
};

// MAC/status produced by one FMAC instruction, in the interpreter's
// FlagPipelineEntry form: status holds the current Z/S/U/O bits and sticky the
// product-sum conditions that only reach the sticky half.
struct VuFlagSlot
{
    uint32_t mac = 0u;
    uint32_t status = 0u;
    uint32_t sticky = 0u;
    uint32_t index = 0u;
};

struct VuNativeIo
{
    uint8_t *vuData = nullptr;
    VuTailWrite *tails = nullptr;
    VuClipTail *clips = nullptr;
    VuFlagSlot *flags = nullptr;
    uint32_t dataSize = 0u;
    uint32_t workingClip = 0u;
    int32_t savedVi = 0;
    uint32_t branchTaken = 0u; // conditional branch ending the block
    int32_t branchVi = 0;      // JR/JALR target register value
    float divValue = 0.0f;     // DIV result and its status D/I bits
    uint32_t divStatus = 0u;
    uint32_t xgkickAddr = 0u;  // XGKICK source, as a uint16 VI value
    uint32_t fusedDone = 0u;   // fused chain: index of the last block that ran
    alignas(16) float scratch[8]{}; // generated code spills xmm0/xmm1 here
    // Speculative VU1 memory marks (ps2_vu1_spec.h); only code compiled on a
    // tracking thread uses it.
    uint8_t *memBits = vu1spec::t_trackingThread ? vu1spec::memBits() : nullptr;
};

struct VuNativeResult
{
    bool ran = false;
    uint32_t instructions = 0u;
    uint32_t tailCount = 0u;
    VuTailWrite tails[8]{};
    bool delayVi = false;
    uint8_t delayViReg = 0u;
    int32_t delayViOld = 0;
    uint32_t clipCount = 0u;
    uint32_t workingClip = 0u;
    VuClipTail clips[8]{};
    // FMAC flags still in flight when the block ended (at most the last 3).
    uint32_t flagTailCount = 0u;
    VuFlagSlot flagTails[3]{};
    // DIV whose Q had not landed by the end of the block (0 = lands now).
    bool divPending = false;
    float divValue = 0.0f;
    uint32_t divStatus = 0u;
    uint32_t divRemaining = 0u;
    // XGKICK issued inside this run. Index is the cycle within `instructions`.
    bool xgkick = false;
    uint32_t xgkickAddr = 0u;
    uint32_t xgkickIndex = 0u;
    // Why no block ran, for PS2X_VU_NATIVE_STATS. See VuNativeReject.
    uint32_t reject = 0u;
};

enum VuNativeReject : uint32_t
{
    kVuRejectNone = 0u,
    kVuRejectBudget = 1u,
    kVuRejectClipSlots = 2u,
    kVuRejectHazard = 3u,
    kVuRejectFlagBits = 4u,
    kVuRejectLqHazard = 5u,
    kVuRejectPending = 6u,
    kVuRejectFlagReader = 7u,
    kVuRejectUpper = 0x10000u, // | upper opcode (special ops as 0x100 | special)
    kVuRejectLower = 0x20000u, // | lower opcode (0x40 ops as 0x100 | low 6 bits)
};

enum class VuPendingKind : uint8_t
{
    Vf,
    Vi,
    Acc,
    Q,
    Flags, // MAC/status/sticky update
    Clip
};

// A result still in the interpreter's pipelines when a block is considered.
// The block may only run if it reads none of these before `remaining` cycles.
struct VuPendingWrite
{
    VuPendingKind kind = VuPendingKind::Vf;
    uint8_t reg = 0u;
    uint8_t lanes = 0u;
    uint32_t remaining = 0u;
};

struct VuPendingState
{
    const VuPendingWrite *writes = nullptr;
    uint32_t count = 0u;
    bool storePending = false;
    // PATH1 is still reading VU memory. A store is safe only after copies for
    // the cycles before it have been drained.
    bool xgkickActive = false;
    // Credit `cycles` of this native run to PATH1 and copy qwords due so far.
    // kickAt is the cycle of an XGKICK issued in this run, or UINT32_MAX when
    // the kick was already active. Returns the cycles PATH1 still needs, or 0
    // when the copy has finished.
    uint32_t (*syncXgkick)(void *kickContext, uint32_t cycles, uint32_t kickAddr, uint32_t kickAt) = nullptr;
    // Right after a block with an XGKICK ran: sends the packet whole. True when
    // that is done, and PATH1 is idle again.
    bool (*kicked)(void *context, uint32_t cycles, uint32_t kickAddr, uint32_t kickAt) = nullptr;
    void *kickContext = nullptr;
    // VI whose old value the next branch must read (interpreter backup), or 0.
    uint8_t branchBackupReg = 0u;
    // Called once the block is known to run, before it reads any register, so
    // every in-flight VF/VI/ACC result is visible to it.
    void (*commit)(void *context) = nullptr;
    // Flags have no interlock, so only updates that would land within the
    // block (remaining <= within) may be applied early.
    void (*commitFlags)(void *context, uint32_t within) = nullptr;
    void *commitContext = nullptr;
};

// Compiles one straight-line VU block to x64 and runs it. FMAC ops produce
// MAC/status with the 4-cycle delay; Z/S/O are exact, U is never raised.
// PS2X_VU_NATIVE=0 disables it.
VuNativeResult vu1RunNativeBlock(VU1State &state, const uint8_t *vuCode, uint32_t codeSize,
                                 uint8_t *vuData, uint32_t dataSize, uint64_t codeGeneration,
                                 uint64_t cycle, uint64_t cycleLimit, uint32_t workingClip,
                                 uint32_t freeFlagSlots, const VuPendingState &pending);
