#include <chrono>
#include "ps2_vu1_native.h"

#include "ps2_vu1_detail.h"

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <immintrin.h>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <atomic>
#include <functional>
#include <initializer_list>
#include <unordered_map>
#include <vector>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#define VU_NATIVE_ABI
#define PS2X_VU_NATIVE 1
#elif defined(__linux__) && defined(__x86_64__)
#include <sys/mman.h>
// The generated code takes its arguments and keeps registers as Windows does.
#define VU_NATIVE_ABI __attribute__((ms_abi))
#define PS2X_VU_NATIVE 1
#endif


// Generated-code range, so the sampling profiler can bucket JIT samples.
uintptr_t g_vuJitArenaBegin = 0u;
uintptr_t g_vuJitArenaEnd = 0u;

namespace
{
    static_assert(sizeof(VuTailWrite) == 32u, "tail slots are addressed as 32-byte records");

    constexpr uint32_t kMaxBlock = 48u;
    constexpr uint32_t kMaxFuse = 32u;

    // Lowest set lane bit. Lane 0x8 is X, 0x1 is W.
    constexpr uint32_t componentOfLane(uint32_t lanes)
    {
        return 3u - static_cast<uint32_t>(std::countr_zero(lanes));
    }

    enum class Alu : uint8_t
    {
        Nop,
        Add,
        Sub,
        Mul,
        Madd,
        Msub,
        Max,
        Mini,
        Abs,
        ItoF,
        FtoI,
        Move,
        Mr32
    };

    enum class Rhs : uint8_t
    {
        None,
        Broadcast,
        Vector,
        Q,
        I,
        Cross // OPMULA/OPMSUB: fs.yzx * ft.zxy
    };

    enum class LowerKind : uint8_t
    {
        Nop,
        Lq,
        Sq,
        Lqi,
        Lqd,
        Sqi,
        Sqd,
        Mtir,
        Mfir,
        Ilw,
        Isw,
        Iaddiu,
        Isubiu,
        Iadd,
        Isub,
        Iaddi,
        Iand,
        Ior,
        Move,
        Mr32,
        Fseq,
        Fsand,
        Fsor,
        Fmeq,
        Fmand,
        Fmor,
        Fceq,
        Fcand,
        Fcor,
        Fcget,
        Div,
        Sqrt,
        Rsqrt,
        Branch,
        Xgkick,
        Xtop,
        Xitop,
        Waitq
    };

    bool isFlagReader(LowerKind kind)
    {
        return kind == LowerKind::Fseq || kind == LowerKind::Fsand || kind == LowerKind::Fsor ||
               kind == LowerKind::Fmeq || kind == LowerKind::Fmand || kind == LowerKind::Fmor;
    }

    bool isClipReader(LowerKind kind)
    {
        return kind == LowerKind::Fceq || kind == LowerKind::Fcand || kind == LowerKind::Fcor ||
               kind == LowerKind::Fcget;
    }

    bool readsStatus(LowerKind kind)
    {
        return kind == LowerKind::Fseq || kind == LowerKind::Fsand || kind == LowerKind::Fsor;
    }

    struct UpperInfo
    {
        bool ok = false;
        bool nop = false;
        Alu alu = Alu::Nop;
        Rhs rhs = Rhs::None;
        uint8_t bc = 0u;
        uint8_t dest = 0u;
        uint8_t fs = 0u;
        uint8_t ft = 0u;
        uint8_t fd = 0u;
        bool writesAcc = false;
        bool writesVf = false;
        bool clip = false;
        uint8_t vfReg = 0u;
        uint8_t scale = 0u; // ITOF/FTOI: 0,4,12,15
        uint8_t fsf = 0u;   // MTIR component, reused on upper for nothing
    };

    // ADD/SUB/MUL/MADD/MSUB families update MAC/status even when the result
    // goes to VF0. MAX/MINI/ABS/ITOF/FTOI do not.
    bool setsFlags(const UpperInfo &upper)
    {
        if (upper.nop || upper.dest == 0u)
            return false;
        return upper.alu == Alu::Add || upper.alu == Alu::Sub || upper.alu == Alu::Mul ||
               upper.alu == Alu::Madd || upper.alu == Alu::Msub;
    }

    struct Inst
    {
        UpperInfo upper{};
        LowerKind lower = LowerKind::Nop;
        uint32_t lowerBits = 0u;
        bool loi = false;
        uint8_t lqReg = 0u;
        uint8_t lqLanes = 0u;
        uint8_t lqVi = 0u;
        int16_t lqImm = 0;
        uint8_t viDest = 0u;
        uint8_t viA = 0u;
        uint8_t viB = 0u;
        int32_t viImm = 0;
        // Branch: opcode (bits 31:25), static target, link value for BAL/JALR,
        // and the VI whose pre-write value the branch must read (0 = none).
        uint8_t branchOp = 0u;
        uint8_t branchOldVi = 0u;
        uint32_t branchTarget = 0u;
        uint32_t branchLink = 0u;
        // An empty issue cycle where the VU stalls on an operand still in
        // flight. Block indices count cycles, so commits still land on time.
        bool bubble = false;
    };

    bool isConditionalBranch(uint8_t op)
    {
        return op == 0x28u || op == 0x29u || (op >= 0x2Cu && op <= 0x2Fu);
    }

    // VI registers a branch compares or jumps through.
    uint16_t branchReadMask(const Inst &inst)
    {
        uint16_t mask = 0u;
        if (inst.lower != LowerKind::Branch)
            return 0u;
        if (inst.branchOp == 0x28u || inst.branchOp == 0x29u)
            mask = static_cast<uint16_t>((1u << inst.viA) | (1u << inst.viB));
        else if (isConditionalBranch(inst.branchOp) || inst.branchOp == 0x24u || inst.branchOp == 0x25u)
            mask = static_cast<uint16_t>(1u << inst.viA);
        return static_cast<uint16_t>(mask & 0xFFFEu);
    }

    // The VI an instruction writes with the "next branch sees the old value"
    // rule (interpreter: delaysNextBranchRead), or 0.
    uint8_t delayedViWrite(const Inst &inst)
    {
        switch (inst.lower)
        {
        case LowerKind::Iadd:
        case LowerKind::Isub:
        case LowerKind::Iaddi:
        case LowerKind::Iand:
        case LowerKind::Ior:
        case LowerKind::Iaddiu:
        case LowerKind::Isubiu:
        case LowerKind::Mtir:
            return inst.viDest;
        case LowerKind::Lqi:
        case LowerKind::Sqi:
        case LowerKind::Lqd:
        case LowerKind::Sqd:
            return inst.lqVi;
        default:
            return 0u;
        }
    }

    struct PendingVf
    {
        int index = 0;
        uint8_t reg = 0u;
        uint8_t lanes = 0u;
    };

    bool lanesOverlap(uint8_t regA, uint8_t lanesA, uint8_t regB, uint8_t lanesB)
    {
        return regA != 0u && regB == regA && (lanesA & lanesB) != 0u;
    }

    uint8_t broadcastLane(uint8_t bc)
    {
        return static_cast<uint8_t>(0x8u >> (bc & 3u));
    }

    UpperInfo classifyUpper(uint32_t upper)
    {
        UpperInfo info;
        info.dest = DEST(upper);
        info.fs = FS(upper);
        info.ft = FT(upper);
        info.fd = FD(upper);
        const uint8_t op = static_cast<uint8_t>(upper & 0x3Fu);

        const auto finishVf = [&](Alu alu, Rhs rhs, uint8_t bc, bool acc)
        {
            info.ok = true;
            info.alu = alu;
            info.rhs = rhs;
            info.bc = bc;
            info.writesAcc = acc && info.dest != 0u;
            info.nop = info.dest == 0u;
            if (!acc && info.dest != 0u && info.fd != 0u)
            {
                info.writesVf = true;
                info.vfReg = info.fd;
            }
        };

        if (op <= 0x2Fu)
        {
            if (op == 0x2Eu)
            {
                // OPMSUB. The interpreter's w result is defined as 0; games
                // only use xyz.
                if ((info.dest & 0x1u) != 0u)
                    return {};
                finishVf(Alu::Msub, Rhs::Cross, 0u, false);
                return info;
            }
            const uint8_t bc = static_cast<uint8_t>(op & 3u);
            if (op <= 0x03u)
                finishVf(Alu::Add, Rhs::Broadcast, bc, false);
            else if (op <= 0x07u)
                finishVf(Alu::Sub, Rhs::Broadcast, bc, false);
            else if (op <= 0x0Bu)
                finishVf(Alu::Madd, Rhs::Broadcast, bc, false);
            else if (op <= 0x0Fu)
                finishVf(Alu::Msub, Rhs::Broadcast, bc, false);
            else if (op <= 0x13u)
                finishVf(Alu::Max, Rhs::Broadcast, bc, false);
            else if (op <= 0x17u)
                finishVf(Alu::Mini, Rhs::Broadcast, bc, false);
            else if (op <= 0x1Bu)
                finishVf(Alu::Mul, Rhs::Broadcast, bc, false);
            else if (op == 0x1Cu)
                finishVf(Alu::Mul, Rhs::Q, 0u, false);
            else if (op == 0x1Du)
                finishVf(Alu::Max, Rhs::I, 0u, false);
            else if (op == 0x1Eu)
                finishVf(Alu::Mul, Rhs::I, 0u, false);
            else if (op == 0x1Fu)
                finishVf(Alu::Mini, Rhs::I, 0u, false);
            else if (op == 0x20u)
                finishVf(Alu::Add, Rhs::Q, 0u, false);
            else if (op == 0x21u)
                finishVf(Alu::Madd, Rhs::Q, 0u, false);
            else if (op == 0x22u)
                finishVf(Alu::Add, Rhs::I, 0u, false);
            else if (op == 0x23u)
                finishVf(Alu::Madd, Rhs::I, 0u, false);
            else if (op == 0x24u)
                finishVf(Alu::Sub, Rhs::Q, 0u, false);
            else if (op == 0x25u)
                finishVf(Alu::Msub, Rhs::Q, 0u, false);
            else if (op == 0x26u)
                finishVf(Alu::Sub, Rhs::I, 0u, false);
            else if (op == 0x27u)
                finishVf(Alu::Msub, Rhs::I, 0u, false);
            else if (op == 0x28u)
                finishVf(Alu::Add, Rhs::Vector, 0u, false);
            else if (op == 0x29u)
                finishVf(Alu::Madd, Rhs::Vector, 0u, false);
            else if (op == 0x2Au)
                finishVf(Alu::Mul, Rhs::Vector, 0u, false);
            else if (op == 0x2Bu)
                finishVf(Alu::Max, Rhs::Vector, 0u, false);
            else if (op == 0x2Cu)
                finishVf(Alu::Sub, Rhs::Vector, 0u, false);
            else if (op == 0x2Du)
                finishVf(Alu::Msub, Rhs::Vector, 0u, false);
            else if (op == 0x2Fu)
                finishVf(Alu::Mini, Rhs::Vector, 0u, false);
            return info;
        }

        if (op < 0x3Cu)
            return {};

        const uint8_t special = static_cast<uint8_t>((upper & 3u) | ((upper >> 4) & 0x7Cu));
        if (special == 0x2Fu || special == 0x30u)
        {
            info.ok = true;
            info.nop = true;
            return info;
        }
        if (special == 0x1Fu)
        {
            info.ok = true;
            info.clip = true;
            info.nop = true;
            return info;
        }
        if (special == 0x1Du)
        {
            info.ok = true;
            info.alu = Alu::Abs;
            info.dest = DEST(upper);
            info.nop = info.dest == 0u || info.ft == 0u;
            info.writesVf = !info.nop;
            info.vfReg = info.ft;
            return info;
        }
        if (special >= 0x10u && special <= 0x17u)
        {
            static constexpr uint8_t scales[8] = {0u, 4u, 12u, 15u, 0u, 4u, 12u, 15u};
            info.ok = true;
            info.alu = special <= 0x13u ? Alu::ItoF : Alu::FtoI;
            info.scale = scales[special - 0x10u];
            info.dest = DEST(upper);
            info.nop = info.dest == 0u || info.ft == 0u;
            info.writesVf = !info.nop;
            info.vfReg = info.ft;
            return info;
        }

        const uint8_t bc = static_cast<uint8_t>(special & 3u);
        const auto finishAcc = [&](Alu alu, Rhs rhs, uint8_t broadcast)
        {
            info.ok = true;
            info.alu = alu;
            info.rhs = rhs;
            info.bc = broadcast;
            info.writesAcc = info.dest != 0u;
            info.nop = info.dest == 0u;
        };
        if (special <= 0x03u)
            finishAcc(Alu::Add, Rhs::Broadcast, bc);
        else if (special <= 0x07u)
            finishAcc(Alu::Sub, Rhs::Broadcast, bc);
        else if (special <= 0x0Bu)
            finishAcc(Alu::Madd, Rhs::Broadcast, bc);
        else if (special <= 0x0Fu)
            finishAcc(Alu::Msub, Rhs::Broadcast, bc);
        else if (special >= 0x18u && special <= 0x1Bu)
            finishAcc(Alu::Mul, Rhs::Broadcast, bc);
        else if (special == 0x1Cu)
            finishAcc(Alu::Mul, Rhs::Q, 0u);
        else if (special == 0x1Eu)
            finishAcc(Alu::Mul, Rhs::I, 0u);
        else if (special == 0x20u)
            finishAcc(Alu::Add, Rhs::Q, 0u);
        else if (special == 0x21u)
            finishAcc(Alu::Madd, Rhs::Q, 0u);
        else if (special == 0x22u)
            finishAcc(Alu::Add, Rhs::I, 0u);
        else if (special == 0x23u)
            finishAcc(Alu::Madd, Rhs::I, 0u);
        else if (special == 0x24u)
            finishAcc(Alu::Sub, Rhs::Q, 0u);
        else if (special == 0x25u)
            finishAcc(Alu::Msub, Rhs::Q, 0u);
        else if (special == 0x26u)
            finishAcc(Alu::Sub, Rhs::I, 0u);
        else if (special == 0x27u)
            finishAcc(Alu::Msub, Rhs::I, 0u);
        else if (special == 0x28u)
            finishAcc(Alu::Add, Rhs::Vector, 0u);
        else if (special == 0x29u)
            finishAcc(Alu::Madd, Rhs::Vector, 0u);
        else if (special == 0x2Au)
            finishAcc(Alu::Mul, Rhs::Vector, 0u);
        else if (special == 0x2Cu)
            finishAcc(Alu::Sub, Rhs::Vector, 0u);
        else if (special == 0x2Du)
            finishAcc(Alu::Msub, Rhs::Vector, 0u);
        else if (special == 0x2Eu && (info.dest & 0x1u) == 0u)
            finishAcc(Alu::Mul, Rhs::Cross, 0u); // OPMULA
        else
            return {};
        return info;
    }

    bool classifyLower(uint32_t lower, bool iBit, Inst &inst, uint32_t pc, uint32_t pcMask)
    {
        inst.lowerBits = lower;
        inst.loi = iBit;
        if (iBit || lower == 0u || lower == 0x8000033Cu)
        {
            inst.lower = LowerKind::Nop;
            return true;
        }

        const uint8_t opHi = static_cast<uint8_t>((lower >> 25) & 0x7Fu);
        if (opHi == 0x00u)
        {
            inst.lower = LowerKind::Lq;
            inst.lqReg = FT(lower);
            inst.lqLanes = DEST(lower);
            inst.lqVi = VIS(lower);
            inst.lqImm = IMM11(lower);
            return true;
        }
        if (opHi == 0x01u)
        {
            // SQ: VF[fs] -> mem[VI[it] + imm]. Written immediately (1-cycle
            // store latency is absorbed by the next interpreted instruction).
            inst.lower = LowerKind::Sq;
            inst.lqReg = FS(lower);
            inst.lqLanes = DEST(lower);
            inst.lqVi = VIT(lower);
            inst.lqImm = IMM11(lower);
            return true;
        }
        if (opHi == 0x04u)
        {
            inst.lower = LowerKind::Ilw;
            inst.viDest = VIT(lower);
            inst.lqVi = VIS(lower);
            inst.lqImm = IMM11(lower);
            inst.lqLanes = DEST(lower);
            return true;
        }
        if (opHi == 0x05u)
        {
            inst.lower = LowerKind::Isw;
            inst.viA = VIT(lower);
            inst.lqVi = VIS(lower);
            inst.lqImm = IMM11(lower);
            inst.lqLanes = DEST(lower);
            return true;
        }
        if (opHi == 0x10u || opHi == 0x12u || opHi == 0x13u)
        {
            inst.lower = opHi == 0x10u ? LowerKind::Fceq : (opHi == 0x12u ? LowerKind::Fcand : LowerKind::Fcor);
            inst.viDest = 1u;
            inst.viImm = static_cast<int32_t>(lower & 0xFFFFFFu);
            return true;
        }
        if (opHi == 0x1Cu)
        {
            inst.lower = LowerKind::Fcget;
            inst.viDest = VIT(lower);
            return true;
        }
        if (opHi == 0x14u || opHi == 0x16u || opHi == 0x17u)
        {
            inst.lower = opHi == 0x14u ? LowerKind::Fseq : (opHi == 0x16u ? LowerKind::Fsand : LowerKind::Fsor);
            inst.viDest = VIT(lower);
            inst.viImm = static_cast<int32_t>((((lower >> 21) & 0x1u) << 11) | (lower & 0x7FFu));
            return true;
        }
        if (opHi == 0x18u || opHi == 0x1Au || opHi == 0x1Bu)
        {
            inst.lower = opHi == 0x18u ? LowerKind::Fmeq : (opHi == 0x1Au ? LowerKind::Fmand : LowerKind::Fmor);
            inst.viDest = VIT(lower);
            inst.viA = VIS(lower);
            return true;
        }
        if (opHi == 0x20u || opHi == 0x21u || opHi == 0x24u || opHi == 0x25u || isConditionalBranch(opHi))
        {
            inst.lower = LowerKind::Branch;
            inst.branchOp = opHi;
            inst.viA = VIS(lower);
            inst.viB = VIT(lower);
            inst.branchTarget = (pc + 8u + static_cast<uint32_t>(static_cast<int32_t>(IMM11(lower)) * 8)) & pcMask;
            inst.branchLink = (pc + 16u) / 8u;
            return true;
        }
        if (opHi == 0x08u || opHi == 0x09u)
        {
            inst.lower = opHi == 0x08u ? LowerKind::Iaddiu : LowerKind::Isubiu;
            inst.viDest = VIT(lower);
            inst.viA = VIS(lower);
            const int wide = static_cast<int>(static_cast<int16_t>(lower & 0x7FFu)) | static_cast<int>((lower >> 10) & 0x7800u);
            inst.viImm = static_cast<int16_t>(wide);
            return true;
        }
        if (opHi != 0x40u)
            return false;

        const uint8_t funct = static_cast<uint8_t>(lower & 0x3Fu);
        if (funct >= 0x3Cu)
        {
            const uint8_t special = static_cast<uint8_t>((lower & 3u) | ((lower >> 4) & 0x7Cu));
            switch (special)
            {
            case 0x30u: // MOVE
                inst.lower = LowerKind::Move;
                inst.lqReg = FT(lower);
                inst.viA = FS(lower);
                inst.lqLanes = DEST(lower);
                return true;
            case 0x31u: // MR32
                inst.lower = LowerKind::Mr32;
                inst.lqReg = FT(lower);
                inst.viA = FS(lower);
                inst.lqLanes = DEST(lower);
                return true;
            case 0x35u: // SQI. Address is (uint16)viT; viT++ even if dest is empty.
                inst.lower = LowerKind::Sqi;
                inst.lqReg = FS(lower);
                inst.lqLanes = DEST(lower);
                inst.lqVi = VIT(lower);
                return true;
            case 0x3Eu: // ILWR: ILW with no offset
                inst.lower = LowerKind::Ilw;
                inst.viDest = VIT(lower);
                inst.lqVi = VIS(lower);
                inst.lqImm = 0;
                inst.lqLanes = DEST(lower);
                return true;
            case 0x3Fu: // ISWR: ISW with no offset
                inst.lower = LowerKind::Isw;
                inst.viA = VIT(lower);
                inst.lqVi = VIS(lower);
                inst.lqImm = 0;
                inst.lqLanes = DEST(lower);
                return true;
            case 0x38u: // DIV: Q = fs[fsf] / ft[ftf], visible 7 cycles later
                inst.lower = LowerKind::Div;
                inst.lqReg = FS(lower);
                inst.viA = FT(lower);
                inst.viImm = static_cast<int32_t>(((lower >> 21) & 3u) | (((lower >> 23) & 3u) << 2));
                return true;
            case 0x39u: // SQRT: Q = sqrt(|ft[ftf]|), visible 7 cycles later
                inst.lower = LowerKind::Sqrt;
                inst.viA = FT(lower);
                inst.viImm = static_cast<int32_t>((lower >> 23) & 3u);
                return true;
            case 0x3Au: // RSQRT: Q = fs[fsf] / sqrt(|ft[ftf]|), visible 13 cycles later
                inst.lower = LowerKind::Rsqrt;
                inst.lqReg = FS(lower);
                inst.viA = FT(lower);
                inst.viImm = static_cast<int32_t>(((lower >> 21) & 3u) | (((lower >> 23) & 3u) << 2));
                return true;
            case 0x3Cu: // MTIR
                inst.lower = LowerKind::Mtir;
                inst.lqReg = FS(lower);
                inst.viDest = VIT(lower);
                inst.viImm = static_cast<int32_t>((lower >> 21) & 3u);
                return true;
            case 0x34u: // LQI. Address is (uint16)viS; viS++ even if dest is empty.
                inst.lower = LowerKind::Lqi;
                inst.lqReg = FT(lower);
                inst.lqLanes = DEST(lower);
                inst.lqVi = VIS(lower);
                return true;
            case 0x36u: // LQD. Pre-decrement; the next branch still sees the old VI.
                inst.lower = LowerKind::Lqd;
                inst.lqReg = FT(lower);
                inst.lqLanes = DEST(lower);
                inst.lqVi = VIS(lower);
                return true;
            case 0x37u: // SQD
                inst.lower = LowerKind::Sqd;
                inst.lqReg = FS(lower);
                inst.lqLanes = DEST(lower);
                inst.lqVi = VIT(lower);
                return true;
            case 0x3Bu: // WAITQ. Q is already visible, or the chain waited for it.
                inst.lower = LowerKind::Waitq;
                return true;
            case 0x3Du: // MFIR
                inst.lower = LowerKind::Mfir;
                inst.lqReg = FT(lower);
                inst.viA = VIS(lower);
                inst.lqLanes = DEST(lower);
                return true;
            case 0x68u: // XTOP
                inst.lower = LowerKind::Xtop;
                inst.viDest = VIT(lower);
                return true;
            case 0x69u: // XITOP
                inst.lower = LowerKind::Xitop;
                inst.viDest = VIT(lower);
                return true;
            case 0x6Cu: // XGKICK
                inst.lower = LowerKind::Xgkick;
                inst.lqVi = VIS(lower);
                return true;
            default:
                return false;
            }
        }

        inst.viDest = VID(lower);
        inst.viA = VIS(lower);
        inst.viB = VIT(lower);
        switch (funct)
        {
        case 0x30u:
            inst.lower = LowerKind::Iadd;
            return true;
        case 0x31u:
            inst.lower = LowerKind::Isub;
            return true;
        case 0x32u:
            inst.lower = LowerKind::Iaddi;
            inst.viDest = VIT(lower);
            inst.viImm = static_cast<int16_t>(static_cast<int32_t>((lower >> 6) & 0x1Fu) << 27 >> 27);
            return true;
        case 0x34u:
            inst.lower = LowerKind::Iand;
            return true;
        case 0x35u:
            inst.lower = LowerKind::Ior;
            return true;
        default:
            return false;
        }
    }

    // Cycles before `index` may read these lanes: a result is visible 4 cycles
    // after its issue (the interpreter's kFmacLatency).
    uint32_t vfStall(uint8_t reg, uint8_t lanes, int index, const PendingVf *pending, int pendingCount)
    {
        if (reg == 0u || lanes == 0u)
            return 0u;
        uint32_t stall = 0u;
        for (int i = 0; i < pendingCount; ++i)
        {
            const PendingVf &write = pending[i];
            if (index - write.index < 4 && lanesOverlap(reg, lanes, write.reg, write.lanes))
                stall = std::max(stall, static_cast<uint32_t>(write.index + 4 - index));
        }
        return stall;
    }

    // Same reads as readsEarly.
    uint32_t upperStall(const UpperInfo &upper, int index, const PendingVf *pending, int pendingCount)
    {
        const auto at = [&](uint8_t reg, uint8_t lanes) { return vfStall(reg, lanes, index, pending, pendingCount); };
        if (upper.clip)
            return std::max(at(upper.fs, 0xEu), at(upper.ft, 0x1u));
        if (upper.nop || upper.alu == Alu::Nop)
            return 0u;
        uint32_t stall = at(upper.fs, upper.rhs == Rhs::Cross ? 0xEu : upper.dest);
        if (upper.rhs == Rhs::Broadcast)
            stall = std::max(stall, at(upper.ft, broadcastLane(upper.bc)));
        else if (upper.rhs == Rhs::Vector)
            stall = std::max(stall, at(upper.ft, upper.dest));
        else if (upper.rhs == Rhs::Cross)
            stall = std::max(stall, at(upper.ft, 0xEu));
        return stall;
    }

    bool readsEarly(const UpperInfo &upper, int index, const PendingVf *pending, int pendingCount)
    {
        const auto hit = [&](uint8_t reg, uint8_t lanes)
        {
            if (reg == 0u || lanes == 0u)
                return false;
            for (int i = 0; i < pendingCount; ++i)
            {
                const PendingVf &write = pending[i];
                if (index - write.index < 4 && lanesOverlap(reg, lanes, write.reg, write.lanes))
                    return true;
            }
            return false;
        };
        if (upper.clip)
            return hit(upper.fs, 0xEu) || hit(upper.ft, 0x1u);
        if (upper.nop || upper.alu == Alu::Nop)
            return false;
        if (hit(upper.fs, upper.dest))
            return true;
        if (upper.rhs == Rhs::Broadcast && hit(upper.ft, broadcastLane(upper.bc)))
            return true;
        if (upper.rhs == Rhs::Vector && hit(upper.ft, upper.dest))
            return true;
        if (upper.rhs == Rhs::Cross && (hit(upper.fs, 0xEu) || hit(upper.ft, 0xEu)))
            return true;
        return false;
    }

    class Assembler
    {
    public:
        void u8(uint8_t value) { m_code.push_back(value); }
        void u32(uint32_t value)
        {
            m_code.push_back(static_cast<uint8_t>(value));
            m_code.push_back(static_cast<uint8_t>(value >> 8));
            m_code.push_back(static_cast<uint8_t>(value >> 16));
            m_code.push_back(static_cast<uint8_t>(value >> 24));
        }

        // MXCSR (flush-to-zero, denormals-are-zero, round toward zero) is set
        // once for the whole native run. Doing it here serialized every block.
        void prologue() {}

        void epilogue()
        {
            u8(0xC3);
        }

        void movupsLoad(uint8_t xmm, uint32_t disp)
        {
            u8(0x0F);
            u8(0x10);
            u8(static_cast<uint8_t>(0x81u + (xmm << 3)));
            u32(disp);
        }

        void movupsStore(uint8_t xmm, uint32_t disp)
        {
            u8(0x0F);
            u8(0x11);
            u8(static_cast<uint8_t>(0x81u + (xmm << 3)));
            u32(disp);
        }

        void ps(uint8_t opcode, uint8_t dst, uint8_t src)
        {
            u8(0x0F);
            u8(opcode);
            u8(static_cast<uint8_t>(0xC0u | (dst << 3) | src));
        }

        void shufps(uint8_t dst, uint8_t src, uint8_t imm)
        {
            u8(0x0F);
            u8(0xC6);
            u8(static_cast<uint8_t>(0xC0u | (dst << 3) | src));
            u8(imm);
        }

        void blendps(uint8_t dst, uint8_t src, uint8_t imm)
        {
            u8(0x66);
            u8(0x0F);
            u8(0x3A);
            u8(0x0C);
            u8(static_cast<uint8_t>(0xC0u | (dst << 3) | src));
            u8(imm);
        }

        void movssLoad(uint8_t xmm, uint32_t disp)
        {
            u8(0xF3);
            u8(0x0F);
            u8(0x10);
            u8(static_cast<uint8_t>(0x81u + (xmm << 3)));
            u32(disp);
        }

        void storeMasked(uint8_t xmm, uint32_t disp, uint8_t lanes)
        {
            if (lanes == 0xFu)
            {
                movupsStore(xmm, disp);
                return;
            }
            movupsLoad(5u, disp);
            blendps(5u, xmm, blendMask(lanes));
            movupsStore(5u, disp);
        }

        void storeTail(uint8_t xmm, uint32_t slot)
        {
            u8(0x4C);
            u8(0x8B);
            u8(0x82);
            u32(static_cast<uint32_t>(offsetof(VuNativeIo, tails)));
            u8(0x41);
            u8(0x0F);
            u8(0x11);
            u8(static_cast<uint8_t>(0x80u + (xmm << 3)));
            u32(slot * static_cast<uint32_t>(sizeof(VuTailWrite)));
        }

        void movEaxFromVi(uint8_t reg)
        {
            u8(0x8B);
            u8(0x81);
            u32(static_cast<uint32_t>(offsetof(VU1State, vi) + reg * sizeof(int32_t)));
        }

        void movViFromEax(uint8_t reg)
        {
            u8(0x89);
            u8(0x81);
            u32(static_cast<uint32_t>(offsetof(VU1State, vi) + reg * sizeof(int32_t)));
        }

        void movR9dFromVi(uint8_t reg)
        {
            u8(0x44);
            u8(0x8B);
            u8(0x89);
            u32(static_cast<uint32_t>(offsetof(VU1State, vi) + reg * sizeof(int32_t)));
        }

        void saveEaxAsOldVi()
        {
            u8(0x89);
            u8(0x82);
            u32(static_cast<uint32_t>(offsetof(VuNativeIo, savedVi)));
        }

        void addEaxImm(int32_t imm)
        {
            u8(0x05);
            u32(static_cast<uint32_t>(imm));
        }

        void aluEaxR9(uint8_t opcode)
        {
            u8(0x44);
            u8(opcode);
            u8(0xC8);
        }

        void movsxEaxAx()
        {
            u8(0x0F);
            u8(0xBF);
            u8(0xC0);
        }

        void storeImm32(uint32_t disp, uint32_t imm)
        {
            u8(0xC7);
            u8(0x81);
            u32(disp);
            u32(imm);
        }

        size_t size() const { return m_code.size(); }
        const uint8_t *data() const { return m_code.data(); }

        size_t jaRel8()
        {
            u8(0x77);
            const size_t patch = m_code.size();
            u8(0x00);
            return patch;
        }

        void patchRel8(size_t patch)
        {
            const int distance = static_cast<int>(m_code.size() - (patch + 1u));
            m_code[patch] = static_cast<uint8_t>(distance);
        }

        // Jcc rel32: `cc` is the second opcode byte (0x85 = jne).
        size_t jccRel32(uint8_t cc)
        {
            u8(0x0F);
            u8(cc);
            const size_t patch = m_code.size();
            u32(0u);
            return patch;
        }

        void patchRel32(size_t patch)
        {
            const int32_t distance = static_cast<int32_t>(m_code.size() - (patch + 4u));
            std::memcpy(&m_code[patch], &distance, sizeof(distance));
        }

        size_t jccRel8(uint8_t opcode)
        {
            u8(opcode);
            const size_t patch = m_code.size();
            u8(0x00);
            return patch;
        }

    private:
        static uint8_t blendMask(uint8_t dest)
        {
            return static_cast<uint8_t>(((dest & 0x8u) ? 0x1u : 0u) |
                                        ((dest & 0x4u) ? 0x2u : 0u) |
                                        ((dest & 0x2u) ? 0x4u : 0u) |
                                        ((dest & 0x1u) ? 0x8u : 0u));
        }

        std::vector<uint8_t> m_code;
    };

    void emitRhs(Assembler &as, const UpperInfo &upper, uint8_t xmm)
    {
        if (upper.rhs == Rhs::Q || upper.rhs == Rhs::I)
        {
            const uint32_t disp = upper.rhs == Rhs::Q
                                      ? static_cast<uint32_t>(offsetof(VU1State, q))
                                      : static_cast<uint32_t>(offsetof(VU1State, i));
            as.movssLoad(xmm, disp);
            as.shufps(xmm, xmm, 0u);
            return;
        }
        as.movupsLoad(xmm, upper.ft * 16u);
        if (upper.rhs == Rhs::Cross)
            as.shufps(xmm, xmm, 0xD2u); // zxyw
        if (upper.rhs == Rhs::Broadcast)
        {
            static constexpr uint8_t shuffle[4] = {0x00u, 0x55u, 0xAAu, 0xFFu};
            as.shufps(xmm, xmm, shuffle[upper.bc & 3u]);
        }
    }

    // From the result in xmm`src`: eax = MAC (Z | S<<4 | O<<12, x in bit 3 of
    // each nibble, masked to dest), r11d = status Z(1) S(2) O(8). Clobbers
    // xmm3, xmm4, r8, r9. Results are already flushed to zero by MXCSR, so an
    // underflow shows as Z without U.
    void emitLaneFlags(Assembler &as, uint8_t src, uint8_t dest)
    {
        const uint8_t bytes[] = {
            0x0F, 0x28, static_cast<uint8_t>(0xE0u | src), // movaps xmm4, src
            0x0F, 0xC6, 0xE4, 0x1B,                        // shufps xmm4, xmm4, wzyx
            0x44, 0x0F, 0x50, 0xC4,                        // movmskps r8d, xmm4  (S)
            0x0F, 0x57, 0xDB,                              // xorps xmm3, xmm3
            0x0F, 0xC2, 0xDC, 0x00,                        // cmpeqps xmm3, xmm4
            0x44, 0x0F, 0x50, 0xCB,                        // movmskps r9d, xmm3  (Z)
            // O: |result| >= max float. Rounding toward zero turns an overflow
            // into +-max rather than infinity, so an all-ones exponent alone
            // missed it (the interpreter's exact FMAC sets O there).
            0xB8, 0xFF, 0xFF, 0xFF, 0x7F,                  // mov eax, 0x7FFFFFFF
            0x66, 0x0F, 0x6E, 0xD8,                        // movd xmm3, eax
            0x66, 0x0F, 0x70, 0xDB, 0x00,                  // pshufd xmm3, xmm3, 0
            0x0F, 0x54, 0xE3,                              // andps xmm4, xmm3   (magnitude)
            0xB8, 0xFE, 0xFF, 0x7F, 0x7F,                  // mov eax, 0x7F7FFFFE
            0x66, 0x0F, 0x6E, 0xD8,                        // movd xmm3, eax
            0x66, 0x0F, 0x70, 0xDB, 0x00,                  // pshufd xmm3, xmm3, 0
            0x66, 0x0F, 0x66, 0xE3,                        // pcmpgtd xmm4, xmm3
            0x0F, 0x50, 0xC4,                              // movmskps eax, xmm4  (O)
            0x41, 0x83, 0xE0, dest,                        // and r8d, dest
            0x41, 0x83, 0xE1, dest,                        // and r9d, dest
            0x83, 0xE0, dest,                              // and eax, dest
            0x45, 0x31, 0xDB,                              // xor r11d, r11d
            0x45, 0x85, 0xC9,                              // test r9d, r9d
            0x41, 0x0F, 0x95, 0xC3,                        // setnz r11b
            0x45, 0x85, 0xC0,                              // test r8d, r8d
            0x74, 0x04,                                    // jz +4
            0x41, 0x83, 0xCB, 0x02,                        // or r11d, 2
            0x85, 0xC0,                                    // test eax, eax
            0x74, 0x04,                                    // jz +4
            0x41, 0x83, 0xCB, 0x08,                        // or r11d, 8
            0x41, 0xC1, 0xE0, 0x04,                        // shl r8d, 4
            0xC1, 0xE0, 0x0C,                              // shl eax, 12
            0x44, 0x09, 0xC0,                              // or eax, r8d
            0x44, 0x09, 0xC8,                              // or eax, r9d
        };
        for (uint8_t b : bytes)
            as.u8(b);
    }

    void emitLoadFlagBase(Assembler &as)
    {
        as.u8(0x4C);
        as.u8(0x8B);
        as.u8(0x92);
        as.u32(static_cast<uint32_t>(offsetof(VuNativeIo, flags))); // r10 = io->flags
    }

    uint32_t flagSlotDisp(uint32_t slot, uint32_t field)
    {
        return slot * static_cast<uint32_t>(sizeof(VuFlagSlot)) + field;
    }

    // Product-sum ops: the product's Z/S/O go to sticky only.
    void emitProductSticky(Assembler &as, uint8_t dest, uint32_t slot)
    {
        emitLaneFlags(as, 0u, dest);
        emitLoadFlagBase(as);
        as.u8(0x45);
        as.u8(0x89);
        as.u8(0x9A);
        as.u32(flagSlotDisp(slot, offsetof(VuFlagSlot, sticky))); // mov [r10+sticky], r11d
    }

    void emitResultFlags(Assembler &as, uint8_t dest, uint32_t slot, bool productSum)
    {
        emitLaneFlags(as, 0u, dest);
        emitLoadFlagBase(as);
        as.u8(0x41);
        as.u8(0x89);
        as.u8(0x82);
        as.u32(flagSlotDisp(slot, offsetof(VuFlagSlot, mac))); // mov [r10+mac], eax
        as.u8(0x45);
        as.u8(0x89);
        as.u8(0x9A);
        as.u32(flagSlotDisp(slot, offsetof(VuFlagSlot, status))); // mov [r10+status], r11d
        if (!productSum)
        {
            as.u8(0x41);
            as.u8(0xC7);
            as.u8(0x82);
            as.u32(flagSlotDisp(slot, offsetof(VuFlagSlot, sticky)));
            as.u32(0u); // mov dword [r10+sticky], 0
        }
    }

    // The flags of the FMAC in `slot` become visible: same update as the
    // interpreter's FlagPipelineEntry commit.
    void emitFlagCommit(Assembler &as, uint32_t slot)
    {
        const uint32_t macDisp = static_cast<uint32_t>(offsetof(VU1State, mac));
        const uint32_t statusDisp = static_cast<uint32_t>(offsetof(VU1State, status));
        emitLoadFlagBase(as);
        as.u8(0x41);
        as.u8(0x8B);
        as.u8(0x82);
        as.u32(flagSlotDisp(slot, offsetof(VuFlagSlot, mac))); // mov eax, [r10+mac]
        as.u8(0x89);
        as.u8(0x81);
        as.u32(macDisp); // mov [rcx+mac], eax
        as.u8(0x45);
        as.u8(0x8B);
        as.u8(0x82);
        as.u32(flagSlotDisp(slot, offsetof(VuFlagSlot, status))); // mov r8d, [r10+status]
        as.u8(0x45);
        as.u8(0x8B);
        as.u8(0x8A);
        as.u32(flagSlotDisp(slot, offsetof(VuFlagSlot, sticky))); // mov r9d, [r10+sticky]
        const uint8_t tail[] = {
            0x45, 0x09, 0xC1,       // or r9d, r8d
            0x41, 0xC1, 0xE1, 0x06, // shl r9d, 6
        };
        for (uint8_t b : tail)
            as.u8(b);
        as.u8(0x8B);
        as.u8(0x81);
        as.u32(statusDisp); // mov eax, [rcx+status]
        as.u8(0x25);
        as.u32(0xFF0u); // and eax, 0xFF0
        const uint8_t merge[] = {
            0x44, 0x09, 0xC0, // or eax, r8d
            0x44, 0x09, 0xC8, // or eax, r9d
        };
        for (uint8_t b : merge)
            as.u8(b);
        as.u8(0x89);
        as.u8(0x81);
        as.u32(statusDisp); // mov [rcx+status], eax
    }

    void emitDiv(Assembler &as, const Inst &inst)
    {
        const uint32_t fsf = static_cast<uint32_t>(inst.viImm & 3);
        const uint32_t ftf = static_cast<uint32_t>((inst.viImm >> 2) & 3);
        as.u8(0xF3);
        as.u8(0x0F);
        as.u8(0x10);
        as.u8(0x81);
        as.u32(inst.lqReg * 16u + fsf * 4u); // movss xmm0, num
        as.u8(0xF3);
        as.u8(0x0F);
        as.u8(0x10);
        as.u8(0x89);
        as.u32(static_cast<uint32_t>(inst.viA) * 16u + ftf * 4u); // movss xmm1, den
        const uint8_t zeroTest[] = {0x0F, 0x57, 0xD2, 0x0F, 0x2E, 0xCA}; // xorps xmm2; ucomiss xmm1, xmm2
        for (uint8_t b : zeroTest)
            as.u8(b);
        const size_t toNormal = as.jccRel8(0x75u);
        // den == 0: Q = +-max, status I (0/0) or D.
        as.u8(0xB8);
        as.u32(0x20u); // mov eax, D
        const uint8_t numTest[] = {0x0F, 0x2E, 0xC2}; // ucomiss xmm0, xmm2
        for (uint8_t b : numTest)
            as.u8(b);
        const size_t notZero = as.jccRel8(0x75u);
        as.u8(0xB8);
        as.u32(0x10u); // mov eax, I
        as.patchRel8(notZero);
        const uint8_t signMax[] = {
            0x66, 0x41, 0x0F, 0x7E, 0xC0,             // movd r8d, xmm0
            0x66, 0x41, 0x0F, 0x7E, 0xC9,             // movd r9d, xmm1
            0x45, 0x31, 0xC8,                         // xor r8d, r9d
            0x41, 0x81, 0xE0, 0x00, 0x00, 0x00, 0x80, // and r8d, sign
            0x41, 0x81, 0xC8, 0xFF, 0xFF, 0x7F, 0x7F, // or r8d, max
            0x66, 0x41, 0x0F, 0x6E, 0xC0,             // movd xmm0, r8d
        };
        for (uint8_t b : signMax)
            as.u8(b);
        const size_t toDone = as.jccRel8(0xEBu);
        as.patchRel8(toNormal);
        const uint8_t divide[] = {
            0xF3, 0x0F, 0x5E, 0xC1,                   // divss xmm0, xmm1
            0x31, 0xC0,                               // xor eax, eax
            0x66, 0x41, 0x0F, 0x7E, 0xC0,             // movd r8d, xmm0
            0x45, 0x89, 0xC1,                         // mov r9d, r8d
            0x41, 0x81, 0xE1, 0x00, 0x00, 0x80, 0x7F, // and r9d, exponent
            0x41, 0x81, 0xF9, 0x00, 0x00, 0x80, 0x7F, // cmp r9d, exponent
        };
        for (uint8_t b : divide)
            as.u8(b);
        const size_t finite = as.jccRel8(0x75u);
        const uint8_t clampMax[] = {
            0x41, 0x81, 0xE0, 0x00, 0x00, 0x00, 0x80, // and r8d, sign
            0x41, 0x81, 0xC8, 0xFF, 0xFF, 0x7F, 0x7F, // or r8d, max
            0x66, 0x41, 0x0F, 0x6E, 0xC0,             // movd xmm0, r8d
        };
        for (uint8_t b : clampMax)
            as.u8(b);
        as.patchRel8(finite);
        as.patchRel8(toDone);
        as.u8(0xF3);
        as.u8(0x0F);
        as.u8(0x11);
        as.u8(0x82);
        as.u32(static_cast<uint32_t>(offsetof(VuNativeIo, divValue))); // movss [rdx+divValue], xmm0
        as.u8(0x89);
        as.u8(0x82);
        as.u32(static_cast<uint32_t>(offsetof(VuNativeIo, divStatus))); // mov [rdx+divStatus], eax
    }

    void emitStoreQ(Assembler &as)
    {
        as.u8(0xF3);
        as.u8(0x0F);
        as.u8(0x11);
        as.u8(0x82);
        as.u32(static_cast<uint32_t>(offsetof(VuNativeIo, divValue)));
        as.u8(0x89);
        as.u8(0x82);
        as.u32(static_cast<uint32_t>(offsetof(VuNativeIo, divStatus)));
    }

    // Q = sqrt(|ft[ftf]|). A negative input sets status I and the root is of the magnitude.
    void emitSqrt(Assembler &as, const Inst &inst)
    {
        const uint32_t ftf = static_cast<uint32_t>(inst.viImm & 3);
        as.u8(0xF3);
        as.u8(0x0F);
        as.u8(0x10);
        as.u8(0x81);
        as.u32(static_cast<uint32_t>(inst.viA) * 16u + ftf * 4u);
        // -0 compares equal to +0, so a sign-bit test would raise I on a negative zero.
        const uint8_t bits[] = {
            0x31, 0xC0,       // xor eax, eax
            0x0F, 0x57, 0xC9, // xorps xmm1, xmm1
            0x0F, 0x2E, 0xC1, // ucomiss xmm0, xmm1
        };
        for (uint8_t b : bits)
            as.u8(b);
        const size_t nonNeg = as.jccRel8(0x73u); // jae: not below zero
        as.u8(0xB8);
        as.u32(0x10u);
        as.patchRel8(nonNeg);
        const uint8_t root[] = {
            0x66, 0x41, 0x0F, 0x7E, 0xC0,             // movd r8d, xmm0
            0x41, 0x81, 0xE0, 0xFF, 0xFF, 0xFF, 0x7F, // and r8d, abs
            0x66, 0x41, 0x0F, 0x6E, 0xC0,             // movd xmm0, r8d
            0xF3, 0x0F, 0x51, 0xC0,                   // sqrtss xmm0, xmm0
        };
        for (uint8_t b : root)
            as.u8(b);
        emitStoreQ(as);
    }

    // Q = fs[fsf] / sqrt(|ft[ftf]|), 13 cycles. A negative radicand sets status I.
    void emitRsqrt(Assembler &as, const Inst &inst)
    {
        const uint32_t fsf = static_cast<uint32_t>(inst.viImm & 3);
        const uint32_t ftf = static_cast<uint32_t>((inst.viImm >> 2) & 3);
        as.u8(0xF3);
        as.u8(0x0F);
        as.u8(0x10);
        as.u8(0x81);
        as.u32(inst.lqReg * 16u + fsf * 4u);
        as.u8(0xF3);
        as.u8(0x0F);
        as.u8(0x10);
        as.u8(0x89);
        as.u32(static_cast<uint32_t>(inst.viA) * 16u + ftf * 4u);
        const uint8_t absRad[] = {
            0x31, 0xC0,       // xor eax, eax
            0x0F, 0x57, 0xD2, // xorps xmm2, xmm2
            0x0F, 0x2E, 0xCA, // ucomiss xmm1, xmm2
        };
        for (uint8_t b : absRad)
            as.u8(b);
        const size_t nonNeg = as.jccRel8(0x73u); // jae: -0 is not negative
        as.u8(0xB8);
        as.u32(0x10u);
        as.patchRel8(nonNeg);
        const uint8_t root[] = {
            0x66, 0x41, 0x0F, 0x7E, 0xC8,             // movd r8d, xmm1
            0x41, 0x81, 0xE0, 0xFF, 0xFF, 0xFF, 0x7F, // and r8d, abs
            0x66, 0x41, 0x0F, 0x6E, 0xC8,             // movd xmm1, r8d
            0xF3, 0x0F, 0x51, 0xC9,                   // sqrtss xmm1, xmm1
            0x0F, 0x2E, 0xCA,                         // ucomiss xmm1, xmm2 (already zero)
        };
        for (uint8_t b : root)
            as.u8(b);
        const size_t toDivide = as.jccRel8(0x75u);
        as.u8(0xB8);
        as.u32(0x20u);
        const uint8_t numTest[] = {0x0F, 0x2E, 0xC2};
        for (uint8_t b : numTest)
            as.u8(b);
        const size_t notZero = as.jccRel8(0x75u);
        as.u8(0xB8);
        as.u32(0x10u);
        as.patchRel8(notZero);
        const uint8_t signMax[] = {
            0x66, 0x41, 0x0F, 0x7E, 0xC0,             // movd r8d, xmm0
            0x66, 0x41, 0x0F, 0x7E, 0xC9,             // movd r9d, xmm1
            0x45, 0x31, 0xC8,                         // xor r8d, r9d
            0x41, 0x81, 0xE0, 0x00, 0x00, 0x00, 0x80, // and r8d, sign
            0x41, 0x81, 0xC8, 0xFF, 0xFF, 0x7F, 0x7F, // or r8d, max
            0x66, 0x41, 0x0F, 0x6E, 0xC0,             // movd xmm0, r8d
        };
        for (uint8_t b : signMax)
            as.u8(b);
        const size_t toDone = as.jccRel8(0xEBu);
        as.patchRel8(toDivide);
        const uint8_t divide[] = {
            0xF3, 0x0F, 0x5E, 0xC1,                   // divss xmm0, xmm1
            0x66, 0x41, 0x0F, 0x7E, 0xC0,             // movd r8d, xmm0
            0x45, 0x89, 0xC1,                         // mov r9d, r8d
            0x41, 0x81, 0xE1, 0x00, 0x00, 0x80, 0x7F, // and r9d, exponent
            0x41, 0x81, 0xF9, 0x00, 0x00, 0x80, 0x7F, // cmp r9d, exponent
        };
        for (uint8_t b : divide)
            as.u8(b);
        const size_t finite = as.jccRel8(0x75u);
        const uint8_t clampMax[] = {
            0x41, 0x81, 0xE0, 0x00, 0x00, 0x00, 0x80, // and r8d, sign
            0x41, 0x81, 0xC8, 0xFF, 0xFF, 0x7F, 0x7F, // or r8d, max
            0x66, 0x41, 0x0F, 0x6E, 0xC0,             // movd xmm0, r8d
        };
        for (uint8_t b : clampMax)
            as.u8(b);
        as.patchRel8(finite);
        as.patchRel8(toDone);
        emitStoreQ(as);
    }

    // FDIV result reaches Q and status D/I (same update as the interpreter).
    void emitDivCommit(Assembler &as)
    {
        as.u8(0xF3);
        as.u8(0x0F);
        as.u8(0x10);
        as.u8(0x82);
        as.u32(static_cast<uint32_t>(offsetof(VuNativeIo, divValue)));
        as.u8(0xF3);
        as.u8(0x0F);
        as.u8(0x11);
        as.u8(0x81);
        as.u32(static_cast<uint32_t>(offsetof(VU1State, q)));
        as.u8(0x44);
        as.u8(0x8B);
        as.u8(0x82);
        as.u32(static_cast<uint32_t>(offsetof(VuNativeIo, divStatus))); // r8d
        as.u8(0x8B);
        as.u8(0x81);
        as.u32(static_cast<uint32_t>(offsetof(VU1State, status)));
        as.u8(0x25);
        as.u32(0xFCFu);
        const uint8_t merge[] = {
            0x44, 0x09, 0xC0,       // or eax, r8d
            0x41, 0xC1, 0xE0, 0x06, // shl r8d, 6
            0x44, 0x09, 0xC0,       // or eax, r8d
        };
        for (uint8_t b : merge)
            as.u8(b);
        as.u8(0x89);
        as.u8(0x81);
        as.u32(static_cast<uint32_t>(offsetof(VU1State, status)));
    }

    // CLIP in `slot` becomes visible to FC* readers.
    void emitClipCommit(Assembler &as, uint32_t slot)
    {
        as.u8(0x4C);
        as.u8(0x8B);
        as.u8(0x8A);
        as.u32(static_cast<uint32_t>(offsetof(VuNativeIo, clips))); // r9 = io->clips
        as.u8(0x41);
        as.u8(0x8B);
        as.u8(0x81);
        as.u32(slot * static_cast<uint32_t>(sizeof(VuClipTail)) + static_cast<uint32_t>(offsetof(VuClipTail, working)));
        as.u8(0x89);
        as.u8(0x81);
        as.u32(static_cast<uint32_t>(offsetof(VU1State, clip)));
    }

    void emitClipReader(Assembler &as, LowerKind kind, uint8_t viDest, uint32_t imm24)
    {
        if (viDest == 0u)
            return;
        as.u8(0x8B);
        as.u8(0x81);
        as.u32(static_cast<uint32_t>(offsetof(VU1State, clip))); // eax = clip
        switch (kind)
        {
        case LowerKind::Fcand:
        {
            as.u8(0x25);
            as.u32(imm24);
            const uint8_t setnz[] = {0x0F, 0x95, 0xC0, 0x0F, 0xB6, 0xC0};
            for (uint8_t b : setnz)
                as.u8(b);
            break;
        }
        case LowerKind::Fceq:
        case LowerKind::Fcor:
        {
            if (kind == LowerKind::Fcor)
            {
                as.u8(0x0D);
                as.u32(imm24); // or eax, imm
            }
            as.u8(0x25);
            as.u32(0x00FFFFFFu);
            as.u8(0x3D);
            as.u32(kind == LowerKind::Fcor ? 0x00FFFFFFu : imm24);
            const uint8_t sete[] = {0x0F, 0x94, 0xC0, 0x0F, 0xB6, 0xC0};
            for (uint8_t b : sete)
                as.u8(b);
            break;
        }
        case LowerKind::Fcget:
            as.u8(0x25);
            as.u32(0x0FFFu);
            break;
        default:
            break;
        }
        as.movViFromEax(viDest);
    }

    void emitFlagReader(Assembler &as, LowerKind kind, uint8_t viDest, uint8_t viA, uint32_t imm12)
    {
        if (viDest == 0u)
            return;
        const bool status = readsStatus(kind);
        as.u8(0x8B);
        as.u8(0x81);
        as.u32(static_cast<uint32_t>(status ? offsetof(VU1State, status) : offsetof(VU1State, mac)));
        as.u8(0x25);
        as.u32(status ? 0xFFFu : 0xFFFFu); // and eax, mask
        if (!status)
        {
            as.movR9dFromVi(viA);
            const uint8_t mask[] = {0x41, 0x81, 0xE1, 0xFF, 0xFF, 0x00, 0x00}; // and r9d, 0xFFFF
            for (uint8_t b : mask)
                as.u8(b);
        }
        switch (kind)
        {
        case LowerKind::Fsand:
            as.u8(0x25);
            as.u32(imm12);
            break;
        case LowerKind::Fsor:
            as.u8(0x0D);
            as.u32(imm12);
            break;
        case LowerKind::Fseq:
            as.u8(0x3D);
            as.u32(imm12); // cmp eax, imm
            break;
        case LowerKind::Fmand:
            as.aluEaxR9(0x21u);
            break;
        case LowerKind::Fmor:
            as.aluEaxR9(0x09u);
            break;
        case LowerKind::Fmeq:
            as.aluEaxR9(0x39u); // cmp eax, r9d
            break;
        default:
            break;
        }
        if (kind == LowerKind::Fseq || kind == LowerKind::Fmeq)
        {
            const uint8_t sete[] = {0x0F, 0x94, 0xC0, 0x0F, 0xB6, 0xC0}; // sete al; movzx eax, al
            for (uint8_t b : sete)
                as.u8(b);
        }
        as.movViFromEax(viDest);
    }

    // PS2X_VU_EXACT_FLAGS=0 takes FMAC flags from the float result again.
    // Only VU0 code (EE collision reads its flags) pays for exact flags; on
    // VU1 they cost ~45% more native time for no visible difference.
    const bool g_exactFlags = []()
    {
        const char *value = std::getenv("PS2X_VU_EXACT_FLAGS");
        return !(value != nullptr && value[0] == '0');
    }();
    thread_local bool t_exactFlagsCode = false; // set per compile

    bool usesExactFlags(const UpperInfo &upper)
    {
        return t_exactFlagsCode && (upper.alu == Alu::Add || upper.alu == Alu::Sub || upper.alu == Alu::Mul ||
                                upper.alu == Alu::Madd || upper.alu == Alu::Msub);
    }

    // The interpreter takes an FMAC's flags from the exact result in double
    // (normalizeFmacExactResult): S from its sign, Z if it is zero, Z|U if it
    // is below the smallest float, O if above the largest. The float result
    // can differ: acc - round(a*b) cancels to 0 where the exact value is a
    // tiny normal. Same computation here, from xmm0 (fs) and xmm1 (rhs)
    // before the float math, written to the flag slot. xmm0/xmm1 are kept
    // (spilled to io->scratch); clobbers xmm2-5, eax, r8-r11.
    void emitExactFlags(Assembler &as, Alu alu, uint8_t dest, uint32_t slot)
    {
        const uint32_t s0 = static_cast<uint32_t>(offsetof(VuNativeIo, scratch));
        const uint32_t s1 = s0 + 16u;
        const uint32_t acc = static_cast<uint32_t>(offsetof(VU1State, acc));
        const auto bytes = [&](std::initializer_list<uint8_t> list)
        {
            for (uint8_t b : list)
                as.u8(b);
        };
        const auto disp = [&](uint32_t value) { as.u32(value); };

        bytes({0x0F, 0x11, 0x82}); disp(s0); // movups [rdx+s0], xmm0
        bytes({0x0F, 0x11, 0x8A}); disp(s1); // movups [rdx+s1], xmm1
        bytes({0x0F, 0xC6, 0xC0, 0x1B});     // shufps xmm0, xmm0, wzyx
        bytes({0x0F, 0xC6, 0xC9, 0x1B});     // shufps xmm1, xmm1, wzyx
        const bool sum = alu == Alu::Madd || alu == Alu::Msub;
        if (sum)
        {
            bytes({0x0F, 0x10, 0x91}); disp(acc); // movups xmm2, [rcx+acc]
            bytes({0x0F, 0xC6, 0xD2, 0x1B});      // shufps xmm2, xmm2, wzyx
        }
        // op in double: lanes (w,z) into xmm4, (y,x) into xmm2.
        // lo half
        bytes({0x0F, 0x5A, 0xD8});           // cvtps2pd xmm3, xmm0 (fs w,z)
        bytes({0x0F, 0x5A, 0xE1});           // cvtps2pd xmm4, xmm1 (rhs w,z)
        switch (alu)
        {
        case Alu::Add:
            bytes({0x66, 0x0F, 0x58, 0xE3}); // addpd xmm4, xmm3
            break;
        case Alu::Sub:
            bytes({0x66, 0x0F, 0x5C, 0xDC}); // subpd xmm3, xmm4
            bytes({0x66, 0x0F, 0x28, 0xE3}); // movapd xmm4, xmm3
            break;
        case Alu::Mul:
            bytes({0x66, 0x0F, 0x59, 0xE3}); // mulpd xmm4, xmm3
            break;
        default: // Madd / Msub
            bytes({0x66, 0x0F, 0x59, 0xDC}); // mulpd xmm3, xmm4
            bytes({0x0F, 0x5A, 0xE2});       // cvtps2pd xmm4, xmm2 (acc w,z)
            bytes({0x66, 0x0F, static_cast<uint8_t>(alu == Alu::Madd ? 0x58 : 0x5C), 0xE3}); // add/subpd xmm4, xmm3
            break;
        }
        // hi half
        bytes({0x0F, 0x12, 0xC0});           // movhlps xmm0, xmm0
        bytes({0x0F, 0x5A, 0xC0});           // cvtps2pd xmm0, xmm0 (fs y,x)
        bytes({0x0F, 0x12, 0xC9});           // movhlps xmm1, xmm1
        bytes({0x0F, 0x5A, 0xC9});           // cvtps2pd xmm1, xmm1 (rhs y,x)
        switch (alu)
        {
        case Alu::Add:
            bytes({0x66, 0x0F, 0x58, 0xC1}); // addpd xmm0, xmm1
            bytes({0x66, 0x0F, 0x28, 0xD0}); // movapd xmm2, xmm0
            break;
        case Alu::Sub:
            bytes({0x66, 0x0F, 0x5C, 0xC1}); // subpd xmm0, xmm1
            bytes({0x66, 0x0F, 0x28, 0xD0}); // movapd xmm2, xmm0
            break;
        case Alu::Mul:
            bytes({0x66, 0x0F, 0x59, 0xC1}); // mulpd xmm0, xmm1
            bytes({0x66, 0x0F, 0x28, 0xD0}); // movapd xmm2, xmm0
            break;
        default:
            bytes({0x66, 0x0F, 0x59, 0xC1}); // mulpd xmm0, xmm1
            bytes({0x0F, 0x12, 0xD2});       // movhlps xmm2, xmm2
            bytes({0x0F, 0x5A, 0xD2});       // cvtps2pd xmm2, xmm2 (acc y,x)
            bytes({0x66, 0x0F, static_cast<uint8_t>(alu == Alu::Madd ? 0x58 : 0x5C), 0xD0}); // add/subpd xmm2, xmm0
            break;
        }
        // Lane masks in VU order (bit 0 = w ... bit 3 = x): xmm4 gives bits
        // 0-1, xmm2 bits 2-3. `mask` leaves the result in eax.
        const auto mask = [&](uint8_t lo, uint8_t hi)
        {
            bytes({0x66, 0x0F, 0x50, static_cast<uint8_t>(0xC0 | lo)});       // movmskpd eax, xmm(lo)
            bytes({0x66, 0x44, 0x0F, 0x50, static_cast<uint8_t>(0xC0 | hi)}); // movmskpd r8d, xmm(hi)
            bytes({0x41, 0xC1, 0xE0, 0x02});                                   // shl r8d, 2
            bytes({0x44, 0x09, 0xC0});                                         // or eax, r8d
        };
        mask(4u, 2u);
        bytes({0x41, 0x89, 0xC1}); // mov r9d, eax   (S)
        bytes({0x48, 0xB8}); as.u32(0xFFFFFFFFu); as.u32(0x7FFFFFFFu); // mov rax, abs mask
        bytes({0x66, 0x48, 0x0F, 0x6E, 0xE8}); // movq xmm5, rax
        bytes({0x0F, 0x16, 0xED});             // movlhps xmm5, xmm5
        bytes({0x66, 0x0F, 0x54, 0xE5});       // andpd xmm4, xmm5
        bytes({0x66, 0x0F, 0x54, 0xD5});       // andpd xmm2, xmm5
        // xmm0/xmm3 = |lo|/|hi| compared with a constant in xmm5.
        const auto compare = [&](uint32_t constLo, uint32_t constHi, uint8_t predicate, bool constFirst)
        {
            bytes({0x48, 0xB8}); as.u32(constLo); as.u32(constHi); // mov rax, imm64
            bytes({0x66, 0x48, 0x0F, 0x6E, 0xE8});                // movq xmm5, rax
            bytes({0x0F, 0x16, 0xED});                            // movlhps xmm5, xmm5
            if (constFirst)
            {
                bytes({0x66, 0x0F, 0x28, 0xC5}); // movapd xmm0, xmm5
                bytes({0x66, 0x0F, 0xC2, 0xC4, predicate}); // cmppd xmm0, xmm4
                bytes({0x66, 0x0F, 0x28, 0xDD}); // movapd xmm3, xmm5
                bytes({0x66, 0x0F, 0xC2, 0xDA, predicate}); // cmppd xmm3, xmm2
            }
            else
            {
                bytes({0x66, 0x0F, 0x28, 0xC4}); // movapd xmm0, xmm4
                bytes({0x66, 0x0F, 0xC2, 0xC5, predicate}); // cmppd xmm0, xmm5
                bytes({0x66, 0x0F, 0x28, 0xDA}); // movapd xmm3, xmm2
                bytes({0x66, 0x0F, 0xC2, 0xDD, predicate}); // cmppd xmm3, xmm5
            }
            mask(0u, 3u);
        };
        // Z|U: |r| < FLT_MIN (zero included).
        compare(0x00000000u, 0x38100000u, 1u, false); // cmpltpd |r|, FLT_MIN
        bytes({0x41, 0x89, 0xC2}); // mov r10d, eax   (Z, underflow included)
        // exact zero
        compare(0x00000000u, 0x00000000u, 0u, false); // cmpeqpd |r|, 0
        bytes({0x41, 0x89, 0xC3}); // mov r11d, eax   (zero)
        // O: FLT_MAX < |r|
        compare(0xE0000000u, 0x47EFFFFFu, 1u, true);
        // eax = O, r9d = S, r10d = Z (with underflow), r11d = exact zero.
        bytes({0x41, 0xF7, 0xD3});       // not r11d
        bytes({0x45, 0x21, 0xD3});       // and r11d, r10d   (U = small and not zero)
        bytes({0x83, 0xE0, dest});       // and eax, dest
        bytes({0x41, 0x83, 0xE1, dest}); // and r9d, dest
        bytes({0x41, 0x83, 0xE2, dest}); // and r10d, dest
        bytes({0x41, 0x83, 0xE3, dest}); // and r11d, dest
        // MAC = Z | S<<4 | U<<8 | O<<12 in eax; status bits in r8d.
        bytes({0x45, 0x31, 0xC0});       // xor r8d, r8d
        const auto statusBit = [&](uint8_t reg, uint8_t bit)
        {
            // test reg, reg ; jz +4 ; or r8d, bit
            if (reg == 0u)
                bytes({0x85, 0xC0});
            else
                bytes({0x45, 0x85, static_cast<uint8_t>(0xC0 | ((reg - 8u) << 3) | (reg - 8u))});
            bytes({0x74, 0x04});
            bytes({0x41, 0x83, 0xC8, bit});
        };
        statusBit(10u, 0x1u); // Z
        statusBit(9u, 0x2u);  // S
        statusBit(11u, 0x4u); // U
        statusBit(0u, 0x8u);  // O
        bytes({0xC1, 0xE0, 0x0C});       // shl eax, 12
        bytes({0x41, 0xC1, 0xE3, 0x08}); // shl r11d, 8
        bytes({0x44, 0x09, 0xD8});       // or eax, r11d
        bytes({0x41, 0xC1, 0xE1, 0x04}); // shl r9d, 4
        bytes({0x44, 0x09, 0xC8});       // or eax, r9d
        bytes({0x44, 0x09, 0xD0});       // or eax, r10d
        emitLoadFlagBase(as);            // r10 = io->flags
        as.u8(0x41);
        as.u8(0x89);
        as.u8(0x82);
        as.u32(flagSlotDisp(slot, offsetof(VuFlagSlot, mac))); // mov [r10+mac], eax
        as.u8(0x45);
        as.u8(0x89);
        as.u8(0x82);
        as.u32(flagSlotDisp(slot, offsetof(VuFlagSlot, status))); // mov [r10+status], r8d
        if (!sum)
        {
            as.u8(0x41);
            as.u8(0xC7);
            as.u8(0x82);
            as.u32(flagSlotDisp(slot, offsetof(VuFlagSlot, sticky)));
            as.u32(0u); // mov dword [r10+sticky], 0
        }
        bytes({0x0F, 0x10, 0x82}); disp(s0); // movups xmm0, [rdx+s0]
        bytes({0x0F, 0x10, 0x8A}); disp(s1); // movups xmm1, [rdx+s1]
    }

    void emitUpperMath(Assembler &as, const UpperInfo &upper, int flagSlot = -1)
    {
        if (upper.alu == Alu::Abs)
        {
            as.movupsLoad(1u, upper.fs * 16u);
            as.u8(0xB8);
            as.u32(0x7FFFFFFFu);
            as.u8(0x66);
            as.u8(0x0F);
            as.u8(0x6E);
            as.u8(0xC0);
            as.u8(0x66);
            as.u8(0x0F);
            as.u8(0x70);
            as.u8(0xC0);
            as.u8(0x00);
            as.ps(0x54u, 0u, 1u);
            return;
        }

        as.movupsLoad(0u, upper.fs * 16u);
        if (upper.rhs == Rhs::Cross)
            as.shufps(0u, 0u, 0xC9u); // yzxw
        if (upper.rhs != Rhs::None)
            emitRhs(as, upper, 1u);
        if (flagSlot >= 0 && usesExactFlags(upper))
            emitExactFlags(as, upper.alu, upper.dest, static_cast<uint32_t>(flagSlot));

        switch (upper.alu)
        {
        case Alu::Add:
            as.ps(0x58u, 0u, 1u);
            break;
        case Alu::Sub:
            as.ps(0x5Cu, 0u, 1u);
            break;
        case Alu::Mul:
            as.ps(0x59u, 0u, 1u);
            break;
        case Alu::Max:
            as.ps(0x5Fu, 0u, 1u);
            break;
        case Alu::Mini:
            as.ps(0x5Du, 0u, 1u);
            break;
        case Alu::Madd:
            as.ps(0x59u, 0u, 1u);
            if (flagSlot >= 0)
                emitProductSticky(as, upper.dest, static_cast<uint32_t>(flagSlot));
            as.movupsLoad(2u, static_cast<uint32_t>(offsetof(VU1State, acc)));
            as.ps(0x58u, 0u, 2u);
            break;
        case Alu::Msub:
            as.ps(0x59u, 0u, 1u);
            if (flagSlot >= 0)
                emitProductSticky(as, upper.dest, static_cast<uint32_t>(flagSlot));
            as.movupsLoad(2u, static_cast<uint32_t>(offsetof(VU1State, acc)));
            as.ps(0x5Cu, 2u, 0u);
            as.u8(0x0F);
            as.u8(0x28);
            as.u8(0xC2);
            break;
        case Alu::ItoF:
        case Alu::FtoI:
        {
            as.movupsLoad(0u, upper.fs * 16u);
            float scale = 1.0f;
            if (upper.scale == 4u)
                scale = upper.alu == Alu::ItoF ? (1.0f / 16.0f) : 16.0f;
            else if (upper.scale == 12u)
                scale = upper.alu == Alu::ItoF ? (1.0f / 4096.0f) : 4096.0f;
            else if (upper.scale == 15u)
                scale = upper.alu == Alu::ItoF ? (1.0f / 32768.0f) : 32768.0f;
            if (upper.alu == Alu::ItoF)
            {
                as.u8(0x0F);
                as.u8(0x5Bu);
                as.u8(0xC0); // cvtdq2ps xmm0, xmm0
                if (upper.scale != 0u)
                {
                    uint32_t bits = 0u;
                    std::memcpy(&bits, &scale, sizeof(bits));
                    as.u8(0xB8);
                    as.u32(bits);
                    as.u8(0x66);
                    as.u8(0x0F);
                    as.u8(0x6E);
                    as.u8(0xC8);
                    as.shufps(1u, 1u, 0u);
                    as.ps(0x59u, 0u, 1u);
                }
            }
            else
            {
                if (upper.scale != 0u)
                {
                    uint32_t bits = 0u;
                    std::memcpy(&bits, &scale, sizeof(bits));
                    as.u8(0xB8);
                    as.u32(bits);
                    as.u8(0x66);
                    as.u8(0x0F);
                    as.u8(0x6E);
                    as.u8(0xC8);
                    as.shufps(1u, 1u, 0u);
                    as.ps(0x59u, 0u, 1u);
                }
                as.u8(0x0F);
                as.u8(0x28);
                as.u8(0xD0);
                as.u8(0xF3);
                as.u8(0x0F);
                as.u8(0x5Bu);
                as.u8(0xC0);
                const uint8_t saturatePos[] = {
                    0x66, 0x0F, 0x76, 0xC9, 0x66, 0x0F, 0x72, 0xF1, 0x1F,
                    0x66, 0x0F, 0x6F, 0xD8, 0x66, 0x0F, 0x76, 0xD9,
                    0x0F, 0x57, 0xC9, 0x0F, 0xC2, 0xD1, 0x06,
                    0x66, 0x0F, 0xDB, 0xDA,
                    0x66, 0x0F, 0x76, 0xC9, 0x66, 0x0F, 0x72, 0xD1, 0x01,
                    0x66, 0x0F, 0xDB, 0xCB, 0x66, 0x0F, 0xDF, 0xD8,
                    0x66, 0x0F, 0x6F, 0xC1, 0x66, 0x0F, 0xEB, 0xC3,
                };
                for (uint8_t b : saturatePos)
                    as.u8(b);
            }
            break;
        }
        case Alu::Nop:
        case Alu::Abs:
        case Alu::Move:
        case Alu::Mr32:
            break;
        }
    }

    // Index of the first instruction in a block that reads each register lane,
    // or kNever. Checked against results still in flight when the block starts.
    struct ReadProfile
    {
        static constexpr uint8_t kNever = 0xFFu;
        uint8_t vf[32][4];
        uint8_t vi[16];
        uint8_t acc[4];
        uint8_t q = kNever;
        uint8_t qRead = kNever;   // upper instructions reading Q (no interlock)
        uint8_t waitqAt = kNever; // WAITQ (waits for the divider)
        // First index where the block reads MAC/status or applies an FMAC's
        // flags to them; status reads also see FDIV's D/I bits.
        uint8_t flagEvent = kNever;
        uint8_t statusRead = kNever;
        uint8_t clipRead = kNever;
        bool div = false;
        uint8_t divAt = kNever;
        bool lq = false;
        uint8_t lqAt = kNever;
        bool stores = false;
        uint8_t storeAt = kNever;
        // VI read by a branch that opens the block: the interpreter may still
        // hold the old value for it (m_viBranchBackup).
        uint16_t branchFirstReads = 0u;
        // Leading instructions that neither write anything nor depend on
        // when they issue (upper NOP with a lower NOP or a non-linking
        // branch). A stall waited up front instead of after them is the same
        // to everything else, so a read just past them can still be stalled
        // up front: Kri's `IBNE; SQ vfN` with vfN one cycle short.
        uint8_t quietLead = 0u;

        ReadProfile()
        {
            std::memset(vf, kNever, sizeof(vf));
            std::memset(vi, kNever, sizeof(vi));
            std::memset(acc, kNever, sizeof(acc));
        }

        void readVf(uint8_t reg, uint8_t lanes, uint32_t index)
        {
            if (reg == 0u)
                return;
            for (uint32_t bits = lanes & 0xFu; bits != 0u; bits &= bits - 1u)
            {
                const uint32_t component = componentOfLane(bits);
                if (vf[reg][component] == kNever)
                    vf[reg][component] = static_cast<uint8_t>(index);
            }
        }

        void readVi(uint8_t reg, uint32_t index)
        {
            if (reg != 0u && reg < 16u && vi[reg] == kNever)
                vi[reg] = static_cast<uint8_t>(index);
        }

        void readAcc(uint8_t lanes, uint32_t index)
        {
            for (uint32_t bits = lanes & 0xFu; bits != 0u; bits &= bits - 1u)
            {
                const uint32_t component = componentOfLane(bits);
                if (acc[component] == kNever)
                    acc[component] = static_cast<uint8_t>(index);
            }
        }
    };

    bool isQuietInstruction(const Inst &inst)
    {
        if (inst.bubble)
            return true;
        if (!inst.upper.nop || inst.upper.clip || inst.loi)
            return false;
        switch (inst.lower)
        {
        case LowerKind::Nop:
            return true;
        case LowerKind::Move:
            return inst.lqReg == 0u;
        case LowerKind::Branch:
            return inst.branchOp != 0x21u && inst.branchOp != 0x25u && inst.branchOldVi == 0u;
        default:
            return false;
        }
    }

    ReadProfile buildReadProfile(const Inst *insts, uint32_t count)
    {
        ReadProfile profile;
        while (profile.quietLead < count && profile.quietLead < 8u && isQuietInstruction(insts[profile.quietLead]))
            ++profile.quietLead;
        for (uint32_t index = 0u; index < count; ++index)
        {
            const Inst &inst = insts[index];
            const UpperInfo &upper = inst.upper;
            if (upper.clip)
            {
                profile.readVf(upper.fs, 0xEu, index);
                profile.readVf(upper.ft, 0x1u, index);
            }
            else if (!upper.nop && upper.alu != Alu::Nop)
            {
                profile.readVf(upper.fs, upper.rhs == Rhs::Cross ? 0xEu : upper.dest, index);
                if (upper.rhs == Rhs::Cross)
                    profile.readVf(upper.ft, 0xEu, index);
                else if (upper.rhs == Rhs::Broadcast)
                    profile.readVf(upper.ft, broadcastLane(upper.bc), index);
                else if (upper.rhs == Rhs::Vector)
                    profile.readVf(upper.ft, upper.dest, index);
                else if (upper.rhs == Rhs::Q && profile.q == ReadProfile::kNever)
                    profile.q = static_cast<uint8_t>(index);
                if (upper.rhs == Rhs::Q && profile.qRead == ReadProfile::kNever)
                    profile.qRead = static_cast<uint8_t>(index);
                if (upper.alu == Alu::Madd || upper.alu == Alu::Msub)
                    profile.readAcc(upper.dest, index);
            }

            if (setsFlags(upper) && index + 4u <= count && profile.flagEvent == ReadProfile::kNever)
                profile.flagEvent = static_cast<uint8_t>(index + 4u);
            if (isClipReader(inst.lower) && profile.clipRead == ReadProfile::kNever)
                profile.clipRead = static_cast<uint8_t>(index);
            if (isFlagReader(inst.lower))
            {
                if (index < profile.flagEvent)
                    profile.flagEvent = static_cast<uint8_t>(index);
                if (readsStatus(inst.lower) && profile.statusRead == ReadProfile::kNever)
                    profile.statusRead = static_cast<uint8_t>(index);
            }

            switch (inst.lower)
            {
            case LowerKind::Lq:
            case LowerKind::Lqi:
            case LowerKind::Lqd:
            case LowerKind::Ilw:
                profile.lq = true;
                if (profile.lqAt == ReadProfile::kNever)
                    profile.lqAt = static_cast<uint8_t>(index);
                profile.readVi(inst.lqVi, index);
                break;
            case LowerKind::Xgkick:
                profile.readVi(inst.lqVi, index);
                break;
            case LowerKind::Waitq:
                if (profile.q == ReadProfile::kNever)
                    profile.q = static_cast<uint8_t>(index);
                if (profile.waitqAt == ReadProfile::kNever)
                    profile.waitqAt = static_cast<uint8_t>(index);
                break;
            case LowerKind::Xtop:
            case LowerKind::Xitop:
                break;
            case LowerKind::Sq:
            case LowerKind::Sqi:
            case LowerKind::Sqd:
                profile.stores = true;
                if (profile.storeAt == ReadProfile::kNever)
                    profile.storeAt = static_cast<uint8_t>(index);
                profile.readVi(inst.lqVi, index);
                profile.readVf(inst.lqReg, inst.lqLanes != 0u ? inst.lqLanes : 0xFu, index);
                break;
            case LowerKind::Isw:
                profile.stores = true;
                if (profile.storeAt == ReadProfile::kNever)
                    profile.storeAt = static_cast<uint8_t>(index);
                profile.readVi(inst.lqVi, index);
                profile.readVi(inst.viA, index);
                break;
            case LowerKind::Fmeq:
            case LowerKind::Fmand:
            case LowerKind::Fmor:
                profile.readVi(inst.viA, index);
                break;
            case LowerKind::Fseq:
            case LowerKind::Fsand:
            case LowerKind::Fsor:
            case LowerKind::Fceq:
            case LowerKind::Fcand:
            case LowerKind::Fcor:
            case LowerKind::Fcget:
                break;
            case LowerKind::Div:
            case LowerKind::Rsqrt:
                profile.div = true;
                if (profile.divAt == ReadProfile::kNever)
                    profile.divAt = static_cast<uint8_t>(index);
                profile.readVf(inst.lqReg, static_cast<uint8_t>(0x8u >> (inst.viImm & 3)), index);
                profile.readVf(inst.viA, static_cast<uint8_t>(0x8u >> ((inst.viImm >> 2) & 3)), index);
                break;
            case LowerKind::Sqrt:
                profile.div = true;
                if (profile.divAt == ReadProfile::kNever)
                    profile.divAt = static_cast<uint8_t>(index);
                profile.readVf(inst.viA, static_cast<uint8_t>(0x8u >> (inst.viImm & 3)), index);
                break;
            case LowerKind::Branch:
            {
                const uint16_t reads = branchReadMask(inst);
                for (uint32_t bits = reads; bits != 0u; bits &= bits - 1u)
                    profile.readVi(static_cast<uint8_t>(std::countr_zero(bits)), index);
                if (index == 0u)
                    profile.branchFirstReads = reads;
                break;
            }
            case LowerKind::Move:
            case LowerKind::Mr32:
                profile.readVf(static_cast<uint8_t>(inst.viA), inst.lqLanes != 0u ? inst.lqLanes : 0xFu, index);
                break;
            case LowerKind::Mtir:
                profile.readVf(inst.lqReg, static_cast<uint8_t>(0x8u >> (inst.viImm & 3)), index);
                break;
            case LowerKind::Mfir:
                profile.readVi(inst.viA, index);
                break;
            case LowerKind::Iadd:
            case LowerKind::Isub:
            case LowerKind::Iand:
            case LowerKind::Ior:
                profile.readVi(inst.viA, index);
                profile.readVi(inst.viB, index);
                break;
            case LowerKind::Iaddiu:
            case LowerKind::Isubiu:
            case LowerKind::Iaddi:
                profile.readVi(inst.viA, index);
                break;
            case LowerKind::Nop:
                break;
            }
        }
        return profile;
    }

    // What a block reads before it writes and what it writes, for speculative
    // VU1 (ps2_vu1_spec.h). Indices are issue cycles, as in ReadProfile.
    struct SpecBlock
    {
        vu1spec::RegSet liveIn;
        vu1spec::RegSet written;
        vu1spec::RegSet defined; // the block's own value is visible by its end
        uint16_t branchFirstReads = 0u;
        uint32_t qRem = 0u;    // cycles after the end until the block's Q lands
        uint32_t flagRem = 0u; // same for its MAC
        uint32_t clips = 0u;
        bool clipTouch = false;
        bool fmacFlags = false;
        bool div = false;
        bool statusRead = false;
        // WAITQ with no DIV of the block's own before it: an earlier block's
        // DIV has landed there. Only Q reads before it can see older Q.
        bool waitq = false;
        bool qReadBeforeWait = false;
        uint32_t qFirstRead = UINT32_MAX; // first Q read that is not the block's own
    };

    SpecBlock buildSpecBlock(const Inst *insts, uint32_t count)
    {
        using namespace vu1spec;
        SpecBlock block;
        RegSet own; // written earlier in the block (VF/VI/ACC/I), landed (Q/MAC)
        uint32_t viFirstWrite[16];
        for (uint32_t &at : viFirstWrite)
            at = UINT32_MAX;
        uint32_t qOwnFrom = UINT32_MAX;
        uint32_t macOwnFrom = UINT32_MAX;
        const auto read = [&](uint32_t slot)
        {
            if (!own.has(slot))
                block.liveIn.set(slot);
        };
        const auto readVf = [&](uint8_t reg, uint8_t lanes)
        {
            if (reg == 0u)
                return;
            for (uint32_t c = 0u; c < 4u; ++c)
            {
                if ((lanes & (0x8u >> c)) != 0u)
                    read(reg * 4u + c);
            }
        };
        const auto readVi = [&](uint8_t reg)
        {
            if (reg != 0u && reg < 16u)
                read(kVi + reg);
        };
        const auto readAcc = [&](uint8_t lanes)
        {
            for (uint32_t c = 0u; c < 4u; ++c)
            {
                if ((lanes & (0x8u >> c)) != 0u)
                    read(kAcc + c);
            }
        };
        for (uint32_t index = 0u; index < count; ++index)
        {
            const Inst &inst = insts[index];
            const UpperInfo &upper = inst.upper;
            if (index >= qOwnFrom)
                own.set(kQ);
            if (index >= macOwnFrom)
                own.set(kMac);

            // Reads: both slots of the pair read before either writes.
            if (upper.clip)
            {
                readVf(upper.fs, 0xEu);
                readVf(upper.ft, 0x1u);
                block.clipTouch = true;
            }
            else if (!upper.nop && upper.alu != Alu::Nop)
            {
                readVf(upper.fs, upper.rhs == Rhs::Cross ? 0xEu : upper.dest);
                if (upper.rhs == Rhs::Cross)
                    readVf(upper.ft, 0xEu);
                else if (upper.rhs == Rhs::Broadcast)
                    readVf(upper.ft, broadcastLane(upper.bc));
                else if (upper.rhs == Rhs::Vector)
                    readVf(upper.ft, upper.dest);
                else if (upper.rhs == Rhs::Q)
                {
                    read(kQ);
                    if (!own.has(kQ))
                    {
                        if (!block.waitq)
                            block.qReadBeforeWait = true;
                        block.qFirstRead = std::min(block.qFirstRead, index);
                    }
                }
                else if (upper.rhs == Rhs::I)
                    read(kI);
                if (upper.alu == Alu::Madd || upper.alu == Alu::Msub)
                    readAcc(upper.dest);
            }
            switch (inst.lower)
            {
            case LowerKind::Lq:
            case LowerKind::Lqi:
            case LowerKind::Lqd:
            case LowerKind::Ilw:
            case LowerKind::Xgkick:
                readVi(inst.lqVi);
                break;
            case LowerKind::Sq:
            case LowerKind::Sqi:
            case LowerKind::Sqd:
                readVi(inst.lqVi);
                readVf(inst.lqReg, inst.lqLanes != 0u ? inst.lqLanes : 0xFu);
                break;
            case LowerKind::Isw:
                readVi(inst.lqVi);
                readVi(inst.viA);
                break;
            case LowerKind::Fmeq:
            case LowerKind::Fmand:
            case LowerKind::Fmor:
                readVi(inst.viA);
                read(kMac);
                break;
            case LowerKind::Fseq:
            case LowerKind::Fsand:
            case LowerKind::Fsor:
                block.statusRead = true;
                break;
            case LowerKind::Fceq:
            case LowerKind::Fcand:
            case LowerKind::Fcor:
            case LowerKind::Fcget:
                block.clipTouch = true;
                break;
            case LowerKind::Div:
            case LowerKind::Rsqrt:
                readVf(inst.lqReg, static_cast<uint8_t>(0x8u >> (inst.viImm & 3)));
                readVf(inst.viA, static_cast<uint8_t>(0x8u >> ((inst.viImm >> 2) & 3)));
                break;
            case LowerKind::Sqrt:
                readVf(inst.viA, static_cast<uint8_t>(0x8u >> (inst.viImm & 3)));
                break;
            case LowerKind::Branch:
            {
                const uint16_t reads = branchReadMask(inst);
                for (uint32_t bits = reads; bits != 0u; bits &= bits - 1u)
                {
                    const uint32_t reg = static_cast<uint32_t>(std::countr_zero(bits));
                    // A write in the pair just before is not visible to the branch yet.
                    if (viFirstWrite[reg] == UINT32_MAX || viFirstWrite[reg] + 1u >= index)
                        block.liveIn.set(kVi + reg);
                }
                if (index == 0u)
                    block.branchFirstReads = reads;
                break;
            }
            case LowerKind::Move:
            case LowerKind::Mr32:
                readVf(static_cast<uint8_t>(inst.viA), 0xFu);
                break;
            case LowerKind::Mtir:
                readVf(inst.lqReg, static_cast<uint8_t>(0x8u >> (inst.viImm & 3)));
                break;
            case LowerKind::Mfir:
                readVi(inst.viA);
                break;
            case LowerKind::Iadd:
            case LowerKind::Isub:
            case LowerKind::Iand:
            case LowerKind::Ior:
                readVi(inst.viA);
                readVi(inst.viB);
                break;
            case LowerKind::Iaddiu:
            case LowerKind::Isubiu:
            case LowerKind::Iaddi:
                readVi(inst.viA);
                break;
            default:
                break;
            }

            // Writes.
            const auto write = [&](uint32_t slot)
            {
                block.written.set(slot);
                own.set(slot);
            };
            const auto writeVf = [&](uint8_t reg, uint8_t lanes)
            {
                if (reg == 0u)
                    return;
                for (uint32_t c = 0u; c < 4u; ++c)
                {
                    if ((lanes & (0x8u >> c)) != 0u)
                        write(reg * 4u + c);
                }
            };
            const auto writeVi = [&](uint8_t reg)
            {
                if (reg == 0u || reg >= 16u)
                    return;
                write(kVi + reg);
                viFirstWrite[reg] = std::min(viFirstWrite[reg], index);
            };
            if (upper.clip)
            {
                block.written.set(kClip);
                ++block.clips;
            }
            else if (!upper.nop && upper.alu != Alu::Nop)
            {
                if (upper.writesAcc)
                {
                    for (uint32_t c = 0u; c < 4u; ++c)
                    {
                        if ((upper.dest & (0x8u >> c)) != 0u)
                            write(kAcc + c);
                    }
                }
                if (upper.writesVf)
                    writeVf(upper.vfReg, upper.dest);
            }
            if (setsFlags(upper))
            {
                block.written.set(kMac);
                block.fmacFlags = true;
                macOwnFrom = std::min(macOwnFrom, index + 4u); // as emitFlagCommit
            }
            if (inst.loi)
                write(kI);
            switch (inst.lower)
            {
            case LowerKind::Lq:
            case LowerKind::Mfir:
            case LowerKind::Move:
            case LowerKind::Mr32:
                writeVf(inst.lqReg, inst.lqLanes);
                break;
            case LowerKind::Lqi:
            case LowerKind::Lqd:
                writeVf(inst.lqReg, inst.lqLanes);
                writeVi(inst.lqVi);
                break;
            case LowerKind::Sqi:
            case LowerKind::Sqd:
                writeVi(inst.lqVi);
                break;
            case LowerKind::Mtir:
            case LowerKind::Ilw:
            case LowerKind::Iaddiu:
            case LowerKind::Isubiu:
            case LowerKind::Iadd:
            case LowerKind::Isub:
            case LowerKind::Iaddi:
            case LowerKind::Iand:
            case LowerKind::Ior:
            case LowerKind::Fseq:
            case LowerKind::Fsand:
            case LowerKind::Fsor:
            case LowerKind::Fmeq:
            case LowerKind::Fmand:
            case LowerKind::Fmor:
            case LowerKind::Fceq:
            case LowerKind::Fcand:
            case LowerKind::Fcor:
            case LowerKind::Fcget:
            case LowerKind::Xtop:
            case LowerKind::Xitop:
                writeVi(inst.viDest);
                break;
            case LowerKind::Div:
            case LowerKind::Sqrt:
            case LowerKind::Rsqrt:
                block.written.set(kQ);
                block.div = true;
                qOwnFrom = std::min(qOwnFrom, index + (inst.lower == LowerKind::Rsqrt ? 13u : 7u)); // as emitDivCommit
                break;
            case LowerKind::Waitq:
                if (block.div)
                    qOwnFrom = std::min(qOwnFrom, index + 1u);
                else
                    block.waitq = true;
                break;
            case LowerKind::Branch:
                if (inst.branchOp == 0x21u || inst.branchOp == 0x25u)
                    writeVi(inst.viB);
                break;
            default:
                break;
            }
        }
        block.defined = own;
        block.defined.w[kQ >> 6] &= ~(1ull << (kQ & 63u));
        block.defined.w[kMac >> 6] &= ~(1ull << (kMac & 63u));
        if (block.div)
        {
            if (qOwnFrom <= count)
                block.defined.set(kQ);
            else
                block.qRem = qOwnFrom - count;
        }
        if (block.fmacFlags)
        {
            if (macOwnFrom <= count)
                block.defined.set(kMac);
            else
                block.flagRem = macOwnFrom - count;
        }
        return block;
    }

    bool conflictsWithPending(const ReadProfile &profile, const VuPendingState &pending)
    {
        if (pending.storePending && profile.lq)
            return true;
        for (uint32_t i = 0u; i < pending.count; ++i)
        {
            const VuPendingWrite &write = pending.writes[i];
            const auto early = [&](uint8_t first)
            { return first != ReadProfile::kNever && first < write.remaining; };
            switch (write.kind)
            {
            case VuPendingKind::Vf:
                for (uint32_t bits = write.lanes & 0xFu; bits != 0u; bits &= bits - 1u)
                {
                    if (early(profile.vf[write.reg & 31u][componentOfLane(bits)]))
                        return true;
                }
                break;
            case VuPendingKind::Vi:
                if (write.reg < 16u && early(profile.vi[write.reg]))
                    return true;
                break;
            case VuPendingKind::Acc:
                for (uint32_t bits = write.lanes & 0xFu; bits != 0u; bits &= bits - 1u)
                {
                    if (early(profile.acc[componentOfLane(bits)]))
                        return true;
                }
                break;
            case VuPendingKind::Q:
                // Due this cycle. The chain commits Q before the block runs.
                // A read at or after the result lands is not a race: the
                // instructions before it do not touch Q. DIV is the same
                // kind of read: it can issue on the cycle Q lands.
                if (write.remaining == 0u)
                    break;
                {
                    uint8_t first = profile.q;
                    if (profile.statusRead < first)
                        first = profile.statusRead;
                    if (profile.divAt < first)
                        first = profile.divAt;
                    if (early(first))
                        return true;
                }
                break;
            case VuPendingKind::Flags:
                if (early(profile.flagEvent))
                    return true;
                break;
            case VuPendingKind::Clip:
                if (early(profile.clipRead))
                    return true;
                break;
            }
        }
        return false;
    }

    // Flags, clip flags and Q have no interlock: an instruction that reads
    // them before an in-flight value lands sees the old value. Only a DIV,
    // SQRT or RSQRT issued while the divider is busy, and WAITQ, wait.
    bool isUnlocked(VuPendingKind kind)
    {
        return kind == VuPendingKind::Flags || kind == VuPendingKind::Clip || kind == VuPendingKind::Q;
    }

    // The first read of an unlocked pending value in the block (kNever if none).
    uint8_t unlockedRead(const ReadProfile &profile, VuPendingKind kind)
    {
        switch (kind)
        {
        case VuPendingKind::Flags:
            return profile.flagEvent;
        case VuPendingKind::Clip:
            return profile.clipRead;
        case VuPendingKind::Q:
            return std::min(profile.qRead, profile.statusRead);
        default:
            return ReadProfile::kNever;
        }
    }

    // The first instruction that waits for an in-flight Q (a divider op or WAITQ).
    uint8_t qWait(const ReadProfile &profile)
    {
        return std::min(profile.divAt, profile.waitqAt);
    }

    // Earliest cycle (after `stall`) at which an unlocked value the block
    // reads before it lands would land, or 0. The host keeps such a value
    // pending only if it lands after the block, so a longer block has to be
    // cut there.
    uint32_t unlockedLand(const ReadProfile &profile, const VuPendingState &pending, uint32_t stall)
    {
        uint32_t land = 0u;
        for (uint32_t i = 0u; i < pending.count; ++i)
        {
            const VuPendingWrite &write = pending.writes[i];
            if (!isUnlocked(write.kind))
                continue;
            const uint32_t left = write.remaining > stall ? write.remaining - stall : 0u;
            const uint8_t first = unlockedRead(profile, write.kind);
            if (first == ReadProfile::kNever || first >= left)
                continue;
            land = land == 0u ? left : std::min(land, left);
        }
        return land;
    }

    // Cycles to wait so the block's opening reads no longer race an in-flight
    // result, or UINT32_MAX. A later locked read that would still see the old
    // value cannot be fixed by waiting up front; the interpreter runs that.
    // Unlocked reads are fine as long as their value lands after the block.
    uint32_t stallForOpeningRead(const ReadProfile &profile, const VuPendingState &pending, uint32_t length)
    {
        constexpr uint32_t kBlocked = UINT32_MAX;
        if (pending.storePending && profile.lqAt == 0u)
            return kBlocked;

        // Calls fn(write, first) for each locked read of a pending write.
        const auto visit = [&](auto &&fn)
        {
            for (uint32_t i = 0u; i < pending.count; ++i)
            {
                const VuPendingWrite &write = pending.writes[i];
                const auto each = [&](uint8_t first)
                { return fn(write, first); };
                switch (write.kind)
                {
                case VuPendingKind::Vf:
                    for (uint32_t bits = write.lanes & 0xFu; bits != 0u; bits &= bits - 1u)
                    {
                        if (each(profile.vf[write.reg & 31u][componentOfLane(bits)]))
                            return true;
                    }
                    break;
                case VuPendingKind::Vi:
                    if (write.reg < 16u && each(profile.vi[write.reg]))
                        return true;
                    break;
                case VuPendingKind::Acc:
                    for (uint32_t bits = write.lanes & 0xFu; bits != 0u; bits &= bits - 1u)
                    {
                        if (each(profile.acc[componentOfLane(bits)]))
                            return true;
                    }
                    break;
                case VuPendingKind::Q:
                    if (each(qWait(profile)))
                        return true;
                    break;
                case VuPendingKind::Flags:
                case VuPendingKind::Clip:
                    break;
                }
            }
            return false;
        };

        uint32_t stall = 0u;
        const bool openingBlocked = visit([&](const VuPendingWrite &write, uint8_t first)
        {
            if (first == ReadProfile::kNever || first >= write.remaining)
                return false;
            if (first > profile.quietLead)
                return true;
            stall = std::max(stall, write.remaining - first);
            return false;
        });
        if (openingBlocked)
            return kBlocked;

        if (stall != 0u)
        {
            const bool stillEarly = visit([&](const VuPendingWrite &write, uint8_t first)
            {
                if (first == ReadProfile::kNever)
                    return false;
                const uint32_t left = write.remaining > stall ? write.remaining - stall : 0u;
                return first < left;
            });
            if (stillEarly)
                return kBlocked;
        }
        const uint32_t land = unlockedLand(profile, pending, stall);
        if (land != 0u && land < length)
            return kBlocked;
        return stall;
    }

    // First instruction in the block that would observe an in-flight result
    // too soon. kNever when nothing in the block races. `lockedOnly` leaves
    // out reads of flags, clip flags and Q, which need no wait.
    uint32_t earliestEarlyRead(const ReadProfile &profile, const VuPendingState &pending, bool lockedOnly = false)
    {
        uint32_t earliest = ReadProfile::kNever;
        if (pending.storePending && profile.lqAt != ReadProfile::kNever)
            earliest = profile.lqAt;
        const auto note = [&](uint8_t first, uint32_t remaining)
        {
            if (first == ReadProfile::kNever || first >= remaining)
                return;
            earliest = std::min(earliest, static_cast<uint32_t>(first));
        };
        for (uint32_t i = 0u; i < pending.count; ++i)
        {
            const VuPendingWrite &write = pending.writes[i];
            switch (write.kind)
            {
            case VuPendingKind::Vf:
                for (uint32_t bits = write.lanes & 0xFu; bits != 0u; bits &= bits - 1u)
                    note(profile.vf[write.reg & 31u][componentOfLane(bits)], write.remaining);
                break;
            case VuPendingKind::Vi:
                if (write.reg < 16u)
                    note(profile.vi[write.reg], write.remaining);
                break;
            case VuPendingKind::Acc:
                for (uint32_t bits = write.lanes & 0xFu; bits != 0u; bits &= bits - 1u)
                    note(profile.acc[componentOfLane(bits)], write.remaining);
                break;
            case VuPendingKind::Q:
                if (write.remaining == 0u)
                    break;
                note(lockedOnly ? qWait(profile) : std::min(qWait(profile), unlockedRead(profile, write.kind)), write.remaining);
                break;
            case VuPendingKind::Flags:
            case VuPendingKind::Clip:
                if (!lockedOnly)
                    note(unlockedRead(profile, write.kind), write.remaining);
                break;
            }
        }
        return earliest;
    }

    // Cycles to wait so instruction 0 is safe. A later race is ignored; the
    // caller runs only the prefix before that race. Unlocked reads need no wait.
    uint32_t openingStall(const ReadProfile &profile, const VuPendingState &pending)
    {
        if (pending.storePending && profile.lqAt == 0u)
            return UINT32_MAX;
        uint32_t stall = 0u;
        for (uint32_t i = 0u; i < pending.count; ++i)
        {
            const VuPendingWrite &write = pending.writes[i];
            const auto take = [&](uint8_t first)
            {
                if (first == 0u && first < write.remaining)
                    stall = std::max(stall, write.remaining);
            };
            switch (write.kind)
            {
            case VuPendingKind::Vf:
                for (uint32_t bits = write.lanes & 0xFu; bits != 0u; bits &= bits - 1u)
                    take(profile.vf[write.reg & 31u][componentOfLane(bits)]);
                break;
            case VuPendingKind::Vi:
                if (write.reg < 16u)
                    take(profile.vi[write.reg]);
                break;
            case VuPendingKind::Acc:
                for (uint32_t bits = write.lanes & 0xFu; bits != 0u; bits &= bits - 1u)
                    take(profile.acc[componentOfLane(bits)]);
                break;
            case VuPendingKind::Q:
                take(qWait(profile));
                break;
            case VuPendingKind::Flags:
            case VuPendingKind::Clip:
                break;
            }
        }
        return stall;
    }

    struct BlockMeta
    {
        uint32_t instructions = 0u; // issue cycles, stall bubbles included
        uint32_t pairs = 0u;        // instruction pairs, for the next PC
        uint32_t tailCount = 0u;
        VuTailWrite tails[8]{};
        bool delayVi = false;
        uint8_t delayViReg = 0u;
        uint32_t clipCount = 0u;
        VuClipTail clips[8]{};
        uint32_t flagTailCount = 0u;
        uint32_t flagTails[3]{};
        bool branch = false;
        uint8_t branchOp = 0u;
        uint32_t branchTarget = 0u;
        int divIndex = -1;
        uint32_t qLatency = 7u;
        int xgkickIndex = -1;
    };

    uint32_t upperRejectKey(uint32_t upper)
    {
        const uint32_t op = upper & 0x3Fu;
        if (op < 0x3Cu)
            return kVuRejectUpper | op;
        return kVuRejectUpper | 0x100u | (upper & 3u) | ((upper >> 4) & 0x7Cu);
    }

    uint32_t lowerRejectKey(uint32_t lower)
    {
        const uint32_t opHi = (lower >> 25) & 0x7Fu;
        if (opHi != 0x40u)
            return kVuRejectLower | opHi;
        const uint32_t low = lower & 0x3Fu;
        if (low >= 0x3Cu)
            return kVuRejectLower | 0x200u | (lower & 3u) | ((lower >> 4) & 0x7Cu);
        return kVuRejectLower | 0x100u | low;
    }

    bool buildBlock(const uint8_t *vuCode, uint32_t codeSize, uint32_t pc, uint32_t dataSize,
                    Inst *insts, uint32_t &count, uint32_t &reject, uint32_t limit)
    {
        count = 0u;
        reject = kVuRejectNone;
        uint32_t clipCount = 0u;
        PendingVf pending[kMaxBlock]{};
        int pendingCount = 0;
        uint32_t cursor = pc;
        bool branchOpen = false;
        bool divSeen = false;
        int divAt = -1;
        uint32_t seenQLatency = 7u;
        bool kicked = false;
        const auto stop = [&](uint32_t why)
        {
            if (count == 0u)
                reject = why;
        };
        while (count < limit && count < kMaxBlock && cursor + 8u <= codeSize)
        {
            uint32_t lower = 0u;
            uint32_t upper = 0u;
            std::memcpy(&lower, vuCode + cursor, 4u);
            std::memcpy(&upper, vuCode + cursor + 4u, 4u);
            if ((upper & 0x58000000u) != 0u)
            {
                stop(kVuRejectFlagBits);
                break;
            }

            Inst inst;
            inst.upper = classifyUpper(upper);
            if (!inst.upper.ok)
            {
                stop(upperRejectKey(upper));
                break;
            }
            if (!classifyLower(lower, (upper & 0x80000000u) != 0u, inst, cursor, codeSize - 1u))
            {
                stop(lowerRejectKey(lower));
                break;
            }
            if (inst.lower == LowerKind::Branch)
            {
                // The branch and its delay slot are always the last two.
                if (branchOpen || count + 2u > kMaxBlock || count + 2u > limit)
                    break;
                if (count != 0u)
                {
                    const uint8_t written = delayedViWrite(insts[count - 1u]);
                    if (written != 0u && (branchReadMask(inst) & (1u << written)) != 0u)
                    {
                        if (insts[count - 1u].lower == LowerKind::Mtir)
                            break;
                        inst.branchOldVi = written;
                    }
                }
            }
            const bool memOp = inst.lower == LowerKind::Lq || inst.lower == LowerKind::Sq ||
                               inst.lower == LowerKind::Lqi || inst.lower == LowerKind::Lqd ||
                               inst.lower == LowerKind::Sqi || inst.lower == LowerKind::Sqd ||
                               inst.lower == LowerKind::Ilw || inst.lower == LowerKind::Isw;
            if (memOp && dataSize < 16u)
                break;
            if (inst.lower == LowerKind::Xgkick && dataSize < 16u)
                break;
            // PATH1 samples VU memory a qword at a time. A store or a second
            // kick after XGKICK has to run in the interpreter, where that
            // timing is visible. A branch would drag its delay slot with it.
            const bool storeOp = inst.lower == LowerKind::Sq || inst.lower == LowerKind::Sqi ||
                                 inst.lower == LowerKind::Sqd || inst.lower == LowerKind::Isw;
            if (kicked && (storeOp || inst.lower == LowerKind::Branch || inst.lower == LowerKind::Xgkick))
                break;
            // A read of a result still in flight stalls until it lands. Insert
            // the stall as bubbles instead of ending the block there.
            uint32_t stall = upperStall(inst.upper, static_cast<int>(count), pending, pendingCount);
            const auto readStall = [&](uint8_t reg, uint8_t lanes)
            { stall = std::max(stall, vfStall(reg, lanes, static_cast<int>(count), pending, pendingCount)); };
            if (inst.lower == LowerKind::Sq || inst.lower == LowerKind::Sqi || inst.lower == LowerKind::Sqd)
                readStall(inst.lqReg, inst.lqLanes != 0u ? inst.lqLanes : 0xFu);
            if (inst.lower == LowerKind::Move || inst.lower == LowerKind::Mr32)
                readStall(static_cast<uint8_t>(inst.viA), inst.lqLanes != 0u ? inst.lqLanes : 0xFu);
            if (!divSeen && (inst.lower == LowerKind::Div || inst.lower == LowerKind::Sqrt || inst.lower == LowerKind::Rsqrt))
            {
                if (inst.lower != LowerKind::Sqrt)
                    readStall(inst.lqReg, static_cast<uint8_t>(0x8u >> (inst.viImm & 3)));
                readStall(inst.viA, static_cast<uint8_t>(0x8u >> ((inst.lower == LowerKind::Sqrt ? inst.viImm : inst.viImm >> 2) & 3)));
            }
            if (inst.lower == LowerKind::Waitq && divAt >= 0 && count < static_cast<uint32_t>(divAt) + seenQLatency)
                stall = std::max(stall, static_cast<uint32_t>(divAt) + seenQLatency - count);
            if (stall != 0u)
            {
                // A branch or delay slot keeps its pair position; the VI
                // delay rule depends on it.
                if (branchOpen || inst.lower == LowerKind::Branch || count + stall + 1u > std::min(limit, kMaxBlock))
                    break;
                for (uint32_t i = 0u; i < stall; ++i)
                {
                    Inst &bubble = insts[count++];
                    bubble = Inst{};
                    bubble.upper.ok = true;
                    bubble.upper.nop = true;
                    bubble.bubble = true;
                }
            }
            if (readsEarly(inst.upper, static_cast<int>(count), pending, pendingCount))
            {
                stop(kVuRejectHazard);
                break;
            }

            const auto pendingHit = [&](uint8_t reg, uint8_t lanes)
            {
                if (reg == 0u || lanes == 0u)
                    return false;
                for (int i = 0; i < pendingCount; ++i)
                {
                    if (static_cast<int>(count) - pending[i].index < 4 &&
                        lanesOverlap(reg, lanes, pending[i].reg, pending[i].lanes))
                        return true;
                }
                return inst.upper.writesVf && lanesOverlap(inst.upper.vfReg, inst.upper.dest, reg, lanes);
            };

            // SQ/SQI/SQD read a VF source; MOVE/MR32/MFIR write a VF dest.
            if (inst.lower == LowerKind::Sq || inst.lower == LowerKind::Sqi || inst.lower == LowerKind::Sqd)
            {
                if (pendingHit(inst.lqReg, inst.lqLanes != 0u ? inst.lqLanes : 0xFu))
                {
                    stop(kVuRejectHazard);
                    break;
                }
            }
            if (inst.lower == LowerKind::Lq || inst.lower == LowerKind::Lqi || inst.lower == LowerKind::Lqd ||
                inst.lower == LowerKind::Move || inst.lower == LowerKind::Mr32 || inst.lower == LowerKind::Mfir)
            {
                if (inst.lqReg != 0u && inst.lqLanes != 0u && pendingHit(inst.lqReg, inst.lqLanes))
                {
                    stop(kVuRejectLqHazard);
                    break;
                }
            }
            if (inst.lower == LowerKind::Move || inst.lower == LowerKind::Mr32)
            {
                if (pendingHit(static_cast<uint8_t>(inst.viA), inst.lqLanes != 0u ? inst.lqLanes : 0xFu))
                {
                    stop(kVuRejectHazard);
                    break;
                }
            }
            if (inst.lower == LowerKind::Div || inst.lower == LowerKind::Sqrt || inst.lower == LowerKind::Rsqrt)
            {
                const bool readsNum = inst.lower != LowerKind::Sqrt;
                if (divSeen ||
                    (readsNum && pendingHit(inst.lqReg, static_cast<uint8_t>(0x8u >> (inst.viImm & 3)))) ||
                    pendingHit(inst.viA, static_cast<uint8_t>(0x8u >> ((inst.lower == LowerKind::Sqrt ? inst.viImm : inst.viImm >> 2) & 3))))
                {
                    stop(kVuRejectHazard);
                    break;
                }
                divSeen = true;
                divAt = static_cast<int>(count);
                seenQLatency = inst.lower == LowerKind::Rsqrt ? 13u : 7u;
            }
            if (inst.lower == LowerKind::Xgkick)
                kicked = true;

            if (inst.upper.clip)
            {
                if (clipCount == 8u)
                    break;
                ++clipCount;
            }
            if (inst.upper.writesVf && pendingCount < static_cast<int>(kMaxBlock))
            {
                pending[pendingCount++] = PendingVf{static_cast<int>(count), inst.upper.vfReg, inst.upper.dest};
            }
            if ((inst.lower == LowerKind::Lq || inst.lower == LowerKind::Lqi || inst.lower == LowerKind::Lqd ||
                 inst.lower == LowerKind::Move || inst.lower == LowerKind::Mr32 || inst.lower == LowerKind::Mfir) &&
                inst.lqReg != 0u && inst.lqLanes != 0u && pendingCount < static_cast<int>(kMaxBlock))
            {
                pending[pendingCount++] = PendingVf{static_cast<int>(count), inst.lqReg, inst.lqLanes};
            }

            insts[count++] = inst;
            cursor += 8u;
            if (branchOpen)
            {
                branchOpen = false;
                break;
            }
            if (inst.lower == LowerKind::Branch)
                branchOpen = true;
        }
        // A branch whose delay slot could not be compiled stays interpreted.
        if (branchOpen)
            --count;
        // A lone LQI only produces a tail write and is slower than interpreting it.
        if (count == 1u && insts[0].lower == LowerKind::Lqi)
            count = 0u;
        return count != 0u;
    }

    void emitInteger(Assembler &as, const Inst &inst, bool saveOld)
    {
        if (inst.viDest == 0u)
            return;
        if (saveOld)
        {
            as.movEaxFromVi(inst.viDest);
            as.saveEaxAsOldVi();
        }
        as.movEaxFromVi(inst.viA);
        const bool sign16 = inst.lower != LowerKind::Iand && inst.lower != LowerKind::Ior;
        switch (inst.lower)
        {
        case LowerKind::Iaddiu:
            as.addEaxImm(inst.viImm);
            break;
        case LowerKind::Isubiu:
            as.addEaxImm(-inst.viImm);
            break;
        case LowerKind::Iadd:
            as.movR9dFromVi(inst.viB);
            as.aluEaxR9(0x01u);
            break;
        case LowerKind::Isub:
            as.movR9dFromVi(inst.viB);
            as.aluEaxR9(0x29u);
            break;
        case LowerKind::Iaddi:
            as.addEaxImm(inst.viImm);
            break;
        case LowerKind::Iand:
            as.movR9dFromVi(inst.viB);
            as.aluEaxR9(0x21u);
            break;
        case LowerKind::Ior:
            as.movR9dFromVi(inst.viB);
            as.aluEaxR9(0x09u);
            break;
        case LowerKind::Nop:
        case LowerKind::Lq:
        case LowerKind::Sq:
        case LowerKind::Lqi:
        case LowerKind::Lqd:
        case LowerKind::Sqi:
        case LowerKind::Sqd:
        case LowerKind::Mtir:
        case LowerKind::Mfir:
        case LowerKind::Ilw:
        case LowerKind::Isw:
        case LowerKind::Move:
        case LowerKind::Mr32:
        case LowerKind::Fseq:
        case LowerKind::Fsand:
        case LowerKind::Fsor:
        case LowerKind::Fmeq:
        case LowerKind::Fmand:
        case LowerKind::Fmor:
        case LowerKind::Fceq:
        case LowerKind::Fcand:
        case LowerKind::Fcor:
        case LowerKind::Fcget:
        case LowerKind::Div:
        case LowerKind::Sqrt:
        case LowerKind::Rsqrt:
        case LowerKind::Branch:
        case LowerKind::Xgkick:
        case LowerKind::Xtop:
        case LowerKind::Xitop:
        case LowerKind::Waitq:
            return;
        }
        if (sign16)
            as.movsxEaxAx();
        as.movViFromEax(inst.viDest);
    }

    // Leaves address bytes in eax, after masking to dataSize-1. Sets CF skip via ja.
    // On fallthrough, r10 = vuData. Returns patch site for ja (out of range).
    // uint16Index matches LQI/LQD/SQI/SQD which cast VI through uint16_t first.
    size_t emitMemAddr(Assembler &as, uint8_t vi, int32_t imm, bool preDec, bool uint16Index)
    {
        if (preDec && vi != 0u)
        {
            as.movEaxFromVi(vi);
            as.addEaxImm(-1);
            as.movsxEaxAx();
            as.movViFromEax(vi);
        }
        as.movEaxFromVi(vi);
        if (imm != 0)
            as.addEaxImm(imm);
        if (uint16Index)
        {
            as.u8(0x0F);
            as.u8(0xB7);
            as.u8(0xC0); // movzx eax, ax
        }
        as.u8(0xC1);
        as.u8(0xE0);
        as.u8(0x04); // shl eax, 4
        as.u8(0x44);
        as.u8(0x8B);
        as.u8(0x82);
        as.u32(static_cast<uint32_t>(offsetof(VuNativeIo, dataSize))); // r8d = dataSize
        as.u8(0x45);
        as.u8(0x8B);
        as.u8(0xC8); // r9d = r8d
        as.u8(0x41);
        as.u8(0xFF);
        as.u8(0xC9); // dec r9d
        as.u8(0x44);
        as.u8(0x21);
        as.u8(0xC8); // and eax, r9d
        as.u8(0x41);
        as.u8(0x83);
        as.u8(0xE8);
        as.u8(0x10); // sub r8d, 16
        as.u8(0x41);
        as.u8(0x3B);
        as.u8(0xC0); // cmp eax, r8d
        const size_t skip = as.jaRel8();
        as.u8(0x4C);
        as.u8(0x8B);
        as.u8(0x92);
        as.u32(static_cast<uint32_t>(offsetof(VuNativeIo, vuData))); // r10 = vuData
        return skip;
    }

    // Speculative VU1: marks memBits[qword] (low nibble written lanes, high
    // nibble lanes read before the program wrote them). eax holds the byte
    // address from emitMemAddr; r8/r9 are free there.
    void emitTrackMem(Assembler &as, uint8_t bits)
    {
        if (!vu1spec::t_trackingThread || bits == 0u)
            return;
        if ((bits & 0xFu) == 0u)
        {
            as.u8(0x4C);
            as.u8(0x8B);
            as.u8(0x8A);
            as.u32(static_cast<uint32_t>(offsetof(VuNativeIo, memBits))); // mov r9, [rdx+memBits]
            as.u8(0x44);
            as.u8(0x8B);
            as.u8(0xC0); // mov r8d, eax
            as.u8(0x41);
            as.u8(0xC1);
            as.u8(0xE8);
            as.u8(0x04); // shr r8d, 4
            as.u8(0x4D);
            as.u8(0x01);
            as.u8(0xC1); // add r9, r8
            as.u8(0x45);
            as.u8(0x0F);
            as.u8(0xB6);
            as.u8(0x01); // movzx r8d, byte [r9]
            as.u8(0x41);
            as.u8(0xF7);
            as.u8(0xD0); // not r8d
            as.u8(0x41);
            as.u8(0x83);
            as.u8(0xE0);
            as.u8(static_cast<uint8_t>(bits >> 4)); // and r8d, read lanes
            as.u8(0x41);
            as.u8(0xC1);
            as.u8(0xE0);
            as.u8(0x04); // shl r8d, 4
            as.u8(0x45);
            as.u8(0x08);
            as.u8(0x01); // or byte [r9], r8b
            return;
        }
        as.u8(0x4C);
        as.u8(0x8B);
        as.u8(0x8A);
        as.u32(static_cast<uint32_t>(offsetof(VuNativeIo, memBits))); // mov r9, [rdx+memBits]
        as.u8(0x44);
        as.u8(0x8B);
        as.u8(0xC0); // mov r8d, eax
        as.u8(0x41);
        as.u8(0xC1);
        as.u8(0xE8);
        as.u8(0x04); // shr r8d, 4
        as.u8(0x43);
        as.u8(0x80);
        as.u8(0x0C);
        as.u8(0x01);
        as.u8(bits); // or byte [r9+r8], bits
    }

    void emitViPostInc(Assembler &as, uint8_t vi)
    {
        if (vi == 0u)
            return;
        as.movEaxFromVi(vi);
        as.addEaxImm(1);
        as.movsxEaxAx();
        as.movViFromEax(vi);
    }

    void emitLq(Assembler &as, const Inst &inst, bool tail, uint32_t tailSlot, bool saveOldVi)
    {
        const bool preDec = inst.lower == LowerKind::Lqd;
        const bool postInc = inst.lower == LowerKind::Lqi;
        const bool uint16Index = inst.lower == LowerKind::Lqi || inst.lower == LowerKind::Lqd;
        const int32_t imm = (inst.lower == LowerKind::Lq) ? inst.lqImm : 0;
        const bool doLoad = inst.lqReg != 0u && inst.lqLanes != 0u;
        if (preDec && saveOldVi && inst.lqVi != 0u)
        {
            as.movEaxFromVi(inst.lqVi);
            as.saveEaxAsOldVi();
        }
        if (doLoad || preDec)
        {
            const size_t skip = emitMemAddr(as, inst.lqVi, imm, preDec, uint16Index);
            if (doLoad)
            {
                emitTrackMem(as, static_cast<uint8_t>(inst.lqLanes << 4));
                as.u8(0x41);
                as.u8(0x0F);
                as.u8(0x10);
                as.u8(0x04);
                as.u8(0x02); // movups xmm0, [r10+rax]
                if (tail)
                    as.storeTail(0u, tailSlot);
                else
                    as.storeMasked(0u, inst.lqReg * 16u, inst.lqLanes);
            }
            as.patchRel8(skip);
        }
        // LQI increments VI even when the destination mask is empty. A branch
        // in the next slot must still see the pre-increment value.
        if (postInc && inst.lqVi != 0u)
        {
            as.movEaxFromVi(inst.lqVi);
            if (saveOldVi)
                as.saveEaxAsOldVi();
            as.addEaxImm(1);
            as.movsxEaxAx();
            as.movViFromEax(inst.lqVi);
        }
    }

    void emitSq(Assembler &as, const Inst &inst, bool saveOldVi)
    {
        const bool preDec = inst.lower == LowerKind::Sqd;
        const bool postInc = inst.lower == LowerKind::Sqi;
        const bool uint16Index = inst.lower == LowerKind::Sqi || inst.lower == LowerKind::Sqd;
        const int32_t imm = (inst.lower == LowerKind::Sq) ? inst.lqImm : 0;
        const bool doStore = inst.lqLanes != 0u;
        if (preDec && saveOldVi && inst.lqVi != 0u)
        {
            as.movEaxFromVi(inst.lqVi);
            as.saveEaxAsOldVi();
        }
        if (doStore || preDec)
        {
            const size_t skip = emitMemAddr(as, inst.lqVi, imm, preDec, uint16Index);
            if (doStore)
            {
                emitTrackMem(as, inst.lqLanes);
                as.movupsLoad(0u, inst.lqReg * 16u);
                if (inst.lqLanes != 0xFu)
                {
                    as.u8(0x41);
                    as.u8(0x0F);
                    as.u8(0x10);
                    as.u8(0x0C);
                    as.u8(0x02); // movups xmm1, [r10+rax]
                    as.blendps(1u, 0u, static_cast<uint8_t>(
                                           ((inst.lqLanes & 0x8u) ? 0x1u : 0u) |
                                           ((inst.lqLanes & 0x4u) ? 0x2u : 0u) |
                                           ((inst.lqLanes & 0x2u) ? 0x4u : 0u) |
                                           ((inst.lqLanes & 0x1u) ? 0x8u : 0u)));
                    as.u8(0x41);
                    as.u8(0x0F);
                    as.u8(0x11);
                    as.u8(0x0C);
                    as.u8(0x02); // movups [r10+rax], xmm1
                }
                else
                {
                    as.u8(0x41);
                    as.u8(0x0F);
                    as.u8(0x11);
                    as.u8(0x04);
                    as.u8(0x02); // movups [r10+rax], xmm0
                }
            }
            as.patchRel8(skip);
        }
        if (postInc && inst.lqVi != 0u)
        {
            as.movEaxFromVi(inst.lqVi);
            if (saveOldVi)
                as.saveEaxAsOldVi();
            as.addEaxImm(1);
            as.movsxEaxAx();
            as.movViFromEax(inst.lqVi);
        }
    }

    void emitMoveLike(Assembler &as, const Inst &inst, bool mr32, bool tail, uint32_t tailSlot)
    {
        if (inst.lqReg == 0u || inst.lqLanes == 0u)
            return;
        as.movupsLoad(0u, static_cast<uint8_t>(inst.viA) * 16u);
        if (mr32)
            as.shufps(0u, 0u, 0x39u);
        if (tail)
            as.storeTail(0u, tailSlot);
        else
            as.storeMasked(0u, inst.lqReg * 16u, inst.lqLanes);
    }

    void emitMtir(Assembler &as, const Inst &inst, bool saveOld)
    {
        if (inst.viDest == 0u)
            return;
        if (saveOld)
        {
            as.movEaxFromVi(inst.viDest);
            as.saveEaxAsOldVi();
        }
        as.u8(0x8B);
        as.u8(0x81);
        as.u32(inst.lqReg * 16u + static_cast<uint32_t>(inst.viImm & 3) * 4u);
        as.u8(0x25);
        as.u32(0x0000FFFFu);
        as.movsxEaxAx();
        as.movViFromEax(inst.viDest);
    }

    void emitMfir(Assembler &as, const Inst &inst, bool tail, uint32_t tailSlot)
    {
        if (inst.lqReg == 0u || inst.lqLanes == 0u)
            return;
        as.movEaxFromVi(inst.viA);
        as.movsxEaxAx();
        as.u8(0x66);
        as.u8(0x0F);
        as.u8(0x6E);
        as.u8(0xC0); // movd xmm0, eax
        as.shufps(0u, 0u, 0u);
        if (tail)
            as.storeTail(0u, tailSlot);
        else
            as.storeMasked(0u, inst.lqReg * 16u, inst.lqLanes);
    }

    void emitXgkick(Assembler &as, const Inst &inst)
    {
        as.movEaxFromVi(inst.lqVi);
        as.u8(0x0F);
        as.u8(0xB7);
        as.u8(0xC0); // movzx eax, ax
        as.u8(0x89);
        as.u8(0x82);
        as.u32(static_cast<uint32_t>(offsetof(VuNativeIo, xgkickAddr)));
    }

    void emitXtop(Assembler &as, const Inst &inst, bool itop)
    {
        if (inst.viDest == 0u)
            return;
        as.u8(0x8B);
        as.u8(0x81);
        as.u32(static_cast<uint32_t>(itop ? offsetof(VU1State, itop) : offsetof(VU1State, top)));
        as.u8(0x25);
        as.u32(0x3FFu);
        as.movViFromEax(inst.viDest);
    }

    void emitIlw(Assembler &as, const Inst &inst)
    {
        if (inst.viDest == 0u)
            return;
        const size_t skip = emitMemAddr(as, inst.lqVi, inst.lqImm, false, false);
        uint32_t comp = 3u; // Ilw keeps int32+imm addressing like LQ
        if ((inst.lqLanes & 0x8u) != 0u)
            comp = 0u;
        else if ((inst.lqLanes & 0x4u) != 0u)
            comp = 1u;
        else if ((inst.lqLanes & 0x2u) != 0u)
            comp = 2u;
        emitTrackMem(as, static_cast<uint8_t>((0x8u >> comp) << 4));
        as.u8(0x41);
        as.u8(0x8B);
        as.u8(0x44);
        as.u8(0x02);
        as.u8(static_cast<uint8_t>(comp * 4u)); // mov eax, [r10+rax+comp*4]
        as.u8(0x25);
        as.u32(0x0000FFFFu);
        as.movsxEaxAx();
        as.movViFromEax(inst.viDest);
        as.patchRel8(skip);
    }

    void emitIsw(Assembler &as, const Inst &inst)
    {
        if (inst.lqLanes == 0u)
            return;
        const size_t skip = emitMemAddr(as, inst.lqVi, inst.lqImm, false, false); // ISW: int32+imm
        emitTrackMem(as, inst.lqLanes);
        // eax holds the address; the value goes through r9d.
        as.movR9dFromVi(inst.viA);
        const uint8_t mask[] = {0x41, 0x81, 0xE1, 0xFF, 0xFF, 0x00, 0x00}; // and r9d, 0xFFFF
        for (uint8_t b : mask)
            as.u8(b);
        for (uint32_t component = 0u; component < 4u; ++component)
        {
            if ((inst.lqLanes & (0x8u >> component)) == 0u)
                continue;
            as.u8(0x45);
            as.u8(0x89);
            as.u8(0x4C);
            as.u8(0x02);
            as.u8(static_cast<uint8_t>(component * 4u)); // mov [r10+rax+c*4], r9d
        }
        as.patchRel8(skip);
    }

    void emitClip(Assembler &as, uint8_t fs, uint8_t ft, uint32_t slot)
    {
        as.u8(0x45);
        as.u8(0x31);
        as.u8(0xD2);
        as.u8(0x8B);
        as.u8(0x81);
        as.u32(ft * 16u + 12u);
        as.u8(0x41);
        as.u8(0x89);
        as.u8(0xC0);
        as.u8(0x41);
        as.u8(0x81);
        as.u8(0xE0);
        as.u32(0x7F800000u);
        as.u8(0x45);
        as.u8(0x85);
        as.u8(0xC0);
        const size_t finite = as.jccRel8(0x75u);
        as.u8(0xB8);
        as.u32(0x007FFFFFu);
        const size_t denormDone = as.jccRel8(0xEBu);
        as.patchRel8(finite);
        as.u8(0x25);
        as.u32(0x7FFFFFFFu);
        as.patchRel8(denormDone);

        const auto exceeds = [&](uint32_t component, uint32_t signMask, uint8_t flag)
        {
            as.u8(0x44);
            as.u8(0x8B);
            as.u8(0x81);
            as.u32(fs * 16u + component * 4u);
            if (signMask != 0u)
            {
                as.u8(0x41);
                as.u8(0x81);
                as.u8(0xF0);
                as.u32(signMask);
            }
            as.u8(0x44);
            as.u8(0x3B);
            as.u8(0xC0);
            const size_t within = as.jccRel8(0x7Eu);
            as.u8(0x41);
            as.u8(0x83);
            as.u8(0xCA);
            as.u8(flag);
            as.patchRel8(within);
        };
        exceeds(0u, 0u, 0x01u);
        exceeds(0u, 0x80000000u, 0x02u);
        exceeds(1u, 0u, 0x04u);
        exceeds(1u, 0x80000000u, 0x08u);
        exceeds(2u, 0u, 0x10u);
        exceeds(2u, 0x80000000u, 0x20u);

        as.u8(0x44);
        as.u8(0x8B);
        as.u8(0x82);
        as.u32(static_cast<uint32_t>(offsetof(VuNativeIo, workingClip)));
        as.u8(0x41);
        as.u8(0xC1);
        as.u8(0xE0);
        as.u8(0x06);
        as.u8(0x45);
        as.u8(0x09);
        as.u8(0xD0);
        as.u8(0x41);
        as.u8(0x81);
        as.u8(0xE0);
        as.u32(0x00FFFFFFu);
        as.u8(0x44);
        as.u8(0x89);
        as.u8(0x82);
        as.u32(static_cast<uint32_t>(offsetof(VuNativeIo, workingClip)));
        as.u8(0x4C);
        as.u8(0x8B);
        as.u8(0x8A);
        as.u32(static_cast<uint32_t>(offsetof(VuNativeIo, clips)));
        as.u8(0x45);
        as.u8(0x89);
        as.u8(0x81);
        as.u32(slot * static_cast<uint32_t>(sizeof(VuClipTail)));
    }

    // eax (or r9d) = VI `reg` as int16, taking the pre-write value saved in
    // io->savedVi when the preceding instruction just wrote it.
    void emitBranchVi(Assembler &as, uint8_t reg, uint8_t oldVi, bool toR9)
    {
        if (reg == 0u)
        {
            if (toR9)
            {
                as.u8(0x45);
                as.u8(0x31);
                as.u8(0xC9); // xor r9d, r9d
            }
            else
            {
                as.u8(0x31);
                as.u8(0xC0); // xor eax, eax
            }
            return;
        }
        if (reg == oldVi)
        {
            if (toR9)
                as.u8(0x44);
            as.u8(0x8B);
            as.u8(toR9 ? 0x8Au : 0x82u);
            as.u32(static_cast<uint32_t>(offsetof(VuNativeIo, savedVi)));
        }
        else if (toR9)
        {
            as.movR9dFromVi(reg);
        }
        else
        {
            as.movEaxFromVi(reg);
        }
        if (toR9)
        {
            as.u8(0x45);
            as.u8(0x0F);
            as.u8(0xBF);
            as.u8(0xC9); // movsx r9d, r9w
        }
        else
        {
            as.movsxEaxAx();
        }
    }

    void emitBranch(Assembler &as, const Inst &inst)
    {
        const uint8_t op = inst.branchOp;
        if (isConditionalBranch(op))
        {
            emitBranchVi(as, inst.viA, inst.branchOldVi, false);
            uint8_t setcc = 0x94u;
            if (op == 0x28u || op == 0x29u)
            {
                emitBranchVi(as, inst.viB, inst.branchOldVi, true);
                as.aluEaxR9(0x39u); // cmp eax, r9d
                setcc = op == 0x28u ? 0x94u : 0x95u;
            }
            else
            {
                as.u8(0x85);
                as.u8(0xC0); // test eax, eax
                static constexpr uint8_t kSet[4] = {0x9Cu, 0x9Fu, 0x9Eu, 0x9Du}; // l, g, le, ge
                setcc = kSet[op - 0x2Cu];
            }
            const uint8_t tail[] = {0x0F, setcc, 0xC0, 0x0F, 0xB6, 0xC0}; // setcc al; movzx eax, al
            for (uint8_t b : tail)
                as.u8(b);
            as.u8(0x89);
            as.u8(0x82);
            as.u32(static_cast<uint32_t>(offsetof(VuNativeIo, branchTaken)));
            return;
        }
        if (op == 0x24u || op == 0x25u)
        {
            emitBranchVi(as, inst.viA, inst.branchOldVi, false);
            as.u8(0x89);
            as.u8(0x82);
            as.u32(static_cast<uint32_t>(offsetof(VuNativeIo, branchVi)));
        }
        if ((op == 0x21u || op == 0x25u) && inst.viB != 0u)
            as.storeImm32(static_cast<uint32_t>(offsetof(VU1State, vi) + inst.viB * sizeof(int32_t)), inst.branchLink);
    }

    // PS2X_VU_FLAG_DCE=0 computes every FMAC's MAC/status flags.
    const bool g_flagDce = []()
    {
        const char *value = std::getenv("PS2X_VU_FLAG_DCE");
        return !(value != nullptr && value[0] == '0');
    }();

    // True if any loaded VU1 code can observe the sticky status bits
    // (FSEQ, or FSAND/FSOR with a mask over bits 6-11). Without such a
    // reader, an FMAC's flags only matter until the next FMAC replaces them.
    bool codeReadsStickyStatus(const uint8_t *vuCode, uint32_t codeSize)
    {
        // VU0 (4 KB of code): the EE reads its status and MAC with CFC2.
        if (codeSize != 0x4000u)
            return true;
        for (uint32_t pc = 0u; pc + 8u <= codeSize; pc += 8u)
        {
            uint32_t lower = 0u;
            uint32_t upper = 0u;
            std::memcpy(&lower, vuCode + pc, 4u);
            std::memcpy(&upper, vuCode + pc + 4u, 4u);
            if ((upper & 0x80000000u) != 0u) // I bit: the lower word is a float
                continue;
            const uint32_t op = lower >> 25;
            const uint32_t mask = (lower & 0x7FFu) | (((lower >> 21) & 1u) << 11);
            if (op == 0x14u || ((op == 0x16u || op == 0x17u) && (mask & 0xFC0u) != 0u))
                return true;
        }
        return false;
    }

    // `flagDce`: an FMAC whose flags the next FMAC in the block replaces,
    // with no flag reader in between, skips computing and committing them.
    void emitBlockBody(Assembler &as, const Inst *insts, uint32_t count, BlockMeta &meta, bool flagDce = false)
    {
        bool flagsDead[kMaxBlock]{};
        if (flagDce)
        {
            const auto writesFlags = [&](uint32_t at)
            {
                const Inst &inst = insts[at];
                return !inst.bubble && !inst.upper.nop && inst.upper.alu != Alu::Nop && setsFlags(inst.upper);
            };
            for (uint32_t i = 0u; i < count; ++i)
            {
                if (!writesFlags(i))
                    continue;
                uint32_t next = i + 1u;
                while (next < count && !writesFlags(next))
                    ++next;
                if (next >= count || next + 4u >= count)
                    continue;
                bool read = false;
                for (uint32_t r = i + 1u; r <= next + 4u && !read; ++r)
                    read = isFlagReader(insts[r].lower);
                flagsDead[i] = !read;
            }
        }
        int clipSlot[kMaxBlock];
        for (int &slot : clipSlot)
            slot = -1;
        uint32_t pairs = 0u;
        for (uint32_t index = 0u; index < count; ++index)
        {
            const Inst &inst = insts[index];
            const bool last = index + 1u == count;
            // Save the old VI for the delay-rule read of a following branch.
            const bool saveForBranch = !last && insts[index + 1u].lower == LowerKind::Branch &&
                                       insts[index + 1u].branchOldVi != 0u;
            if (index >= 4u && setsFlags(insts[index - 4u].upper) && !flagsDead[index - 4u])
                emitFlagCommit(as, index - 4u);
            if (index >= 4u && clipSlot[index - 4u] >= 0)
                emitClipCommit(as, static_cast<uint32_t>(clipSlot[index - 4u]));
            if (meta.divIndex >= 0 && index == static_cast<uint32_t>(meta.divIndex) + meta.qLatency)
                emitDivCommit(as);
            if (inst.bubble)
                continue;
            ++pairs;
            if (inst.upper.clip && meta.clipCount < 8u)
            {
                clipSlot[index] = static_cast<int>(meta.clipCount);
                meta.clips[meta.clipCount].index = index;
                emitClip(as, inst.upper.fs, inst.upper.ft, meta.clipCount);
                ++meta.clipCount;
            }
            if (!inst.upper.nop && inst.upper.alu != Alu::Nop)
            {
                const bool flags = setsFlags(inst.upper) && !flagsDead[index];
                emitUpperMath(as, inst.upper, flags ? static_cast<int>(index) : -1);
                if (flags)
                {
                    if (!usesExactFlags(inst.upper))
                        emitResultFlags(as, inst.upper.dest, index,
                                        inst.upper.alu == Alu::Madd || inst.upper.alu == Alu::Msub);
                    if (index + 4u > count && meta.flagTailCount < 3u)
                        meta.flagTails[meta.flagTailCount++] = index;
                }

                if (inst.upper.writesAcc)
                {
                    as.storeMasked(0u, static_cast<uint32_t>(offsetof(VU1State, acc)), inst.upper.dest);
                }
                else if (inst.upper.writesVf)
                {
                    const bool tail = index + 4u > count;
                    if (tail)
                    {
                        if (meta.tailCount < 8u)
                        {
                            VuTailWrite &write = meta.tails[meta.tailCount];
                            write.reg = inst.upper.vfReg;
                            write.lanes = inst.upper.dest;
                            write.index = index;
                            as.storeTail(0u, meta.tailCount);
                            ++meta.tailCount;
                        }
                    }
                    else
                    {
                        as.storeMasked(0u, inst.upper.vfReg * 16u, inst.upper.dest);
                    }
                }
            }

            if (inst.loi)
            {
                as.storeImm32(static_cast<uint32_t>(offsetof(VU1State, i)), inst.lowerBits);
            }

            const auto emitVfTail = [&](auto &&emitFn)
            {
                const bool tail = index + 4u > count && inst.lqReg != 0u && inst.lqLanes != 0u;
                if (tail && meta.tailCount < 8u)
                {
                    VuTailWrite &write = meta.tails[meta.tailCount];
                    write.reg = inst.lqReg;
                    write.lanes = inst.lqLanes;
                    write.index = index;
                    emitFn(true, meta.tailCount);
                    ++meta.tailCount;
                }
                else
                {
                    emitFn(false, 0u);
                }
            };

            if (inst.lower == LowerKind::Lq || inst.lower == LowerKind::Lqi || inst.lower == LowerKind::Lqd)
            {
                const bool saveVi = (last || saveForBranch) &&
                                    (inst.lower == LowerKind::Lqi || inst.lower == LowerKind::Lqd) && inst.lqVi != 0u;
                emitVfTail([&](bool tail, uint32_t slot) { emitLq(as, inst, tail, slot, saveVi); });
                if (saveVi && last)
                {
                    meta.delayVi = true;
                    meta.delayViReg = inst.lqVi;
                }
            }
            else if (inst.lower == LowerKind::Sq || inst.lower == LowerKind::Sqi || inst.lower == LowerKind::Sqd)
            {
                const bool saveVi = (last || saveForBranch) &&
                                    (inst.lower == LowerKind::Sqi || inst.lower == LowerKind::Sqd) && inst.lqVi != 0u;
                emitSq(as, inst, saveVi);
                if (saveVi && last)
                {
                    meta.delayVi = true;
                    meta.delayViReg = inst.lqVi;
                }
            }
            else if (inst.lower == LowerKind::Move || inst.lower == LowerKind::Mr32)
            {
                emitVfTail([&](bool tail, uint32_t slot)
                           { emitMoveLike(as, inst, inst.lower == LowerKind::Mr32, tail, slot); });
            }
            else if (inst.lower == LowerKind::Mtir)
            {
                const bool save = last && inst.viDest != 0u;
                emitMtir(as, inst, save);
                if (save)
                {
                    meta.delayVi = true;
                    meta.delayViReg = inst.viDest;
                }
            }
            else if (inst.lower == LowerKind::Mfir)
            {
                emitVfTail([&](bool tail, uint32_t slot) { emitMfir(as, inst, tail, slot); });
            }
            else if (inst.lower == LowerKind::Xgkick)
            {
                emitXgkick(as, inst);
                meta.xgkickIndex = static_cast<int>(index);
            }
            else if (inst.lower == LowerKind::Xtop || inst.lower == LowerKind::Xitop)
            {
                emitXtop(as, inst, inst.lower == LowerKind::Xitop);
            }
            else if (inst.lower == LowerKind::Ilw)
            {
                emitIlw(as, inst);
            }
            else if (inst.lower == LowerKind::Isw)
            {
                emitIsw(as, inst);
            }
            else if (inst.lower == LowerKind::Div || inst.lower == LowerKind::Sqrt || inst.lower == LowerKind::Rsqrt)
            {
                if (inst.lower == LowerKind::Sqrt)
                    emitSqrt(as, inst);
                else if (inst.lower == LowerKind::Rsqrt)
                    emitRsqrt(as, inst);
                else
                    emitDiv(as, inst);
                meta.divIndex = static_cast<int>(index);
                meta.qLatency = inst.lower == LowerKind::Rsqrt ? 13u : 7u;
            }
            else if (isClipReader(inst.lower))
            {
                emitClipReader(as, inst.lower, inst.viDest, static_cast<uint32_t>(inst.viImm));
            }
            else if (isFlagReader(inst.lower))
            {
                emitFlagReader(as, inst.lower, inst.viDest, static_cast<uint8_t>(inst.viA),
                               static_cast<uint32_t>(inst.viImm));
            }
            else if (inst.lower == LowerKind::Branch)
            {
                emitBranch(as, inst);
                meta.branch = true;
                meta.branchOp = inst.branchOp;
                meta.branchTarget = inst.branchTarget;
            }
            else if (inst.lower != LowerKind::Nop)
            {
                const bool save = (last || saveForBranch) && inst.viDest != 0u;
                emitInteger(as, inst, save);
                if (save && last)
                {
                    meta.delayVi = true;
                    meta.delayViReg = inst.viDest;
                }
            }
        }
        // An FMAC four cycles before the end lands its flags on the first
        // cycle after the block: neither committed in the loop nor a tail.
        // They were dropped (Kri's VU0 collision read a stale MAC).
        if (count >= 4u)
        {
            const Inst &edge = insts[count - 4u];
            if (!edge.bubble && !edge.upper.nop && edge.upper.alu != Alu::Nop && setsFlags(edge.upper) &&
                !flagsDead[count - 4u])
                emitFlagCommit(as, count - 4u);
        }
        meta.instructions = count;
        meta.pairs = pairs;
    }

    void emitBlock(Assembler &as, const Inst *insts, uint32_t count, BlockMeta &meta, bool flagDce)
    {
        as.prologue();
        emitBlockBody(as, insts, count, meta, flagDce);
        as.epilogue();
    }

#if defined(PS2X_VU_NATIVE)
    // Bumped whenever a cache entry is compiled, revalidated or cleared, so a
    // fused chain only re-checks its blocks after something changed.
    uint64_t g_entryChanges = 0u;

    struct Entry
    {
        bool occupied = false;
        bool failed = false;
        uint64_t generation = 0u;
        uint64_t codeHash = 0u; // the block's own pairs, to survive unrelated MPG uploads
        const uint8_t *vuCode = nullptr;
        uint32_t pc = 0u;
        uint32_t codeSize = 0u;
        uint32_t dataSize = 0u;
        uint32_t instructions = 0u; // issue cycles, stall bubbles included
        uint32_t pairs = 0u;
        uint32_t tailCount = 0u;
        VuTailWrite tails[8]{};
        bool delayVi = false;
        uint8_t delayViReg = 0u;
        uint32_t clipCount = 0u;
        VuClipTail clips[8]{};
        uint32_t flagTailCount = 0u;
        uint32_t flagTails[3]{};
        bool branch = false;
        uint8_t branchOp = 0u;
        uint32_t branchTarget = 0u;
        int divIndex = -1;
        uint32_t qLatency = 7u;
        int xgkickIndex = -1;
        uint32_t reject = 0u;
        uint32_t cap = 0u;
        ReadProfile reads;
        using Fn = void(VU_NATIVE_ABI *)(VU1State *, VuNativeIo *);
        Fn fn = nullptr;
        // Successor already proven for this block's own tails. Idle and kick
        // are separate: a live PATH1 copy shortens the next block.
        struct FastEdge
        {
            Entry *next = nullptr;
            Fn fn = nullptr;
            uint64_t generation = 0u;
            uint32_t pc = 0u;
            uint32_t instructions = 0u;
            uint32_t stall = 0u;
            uint32_t slotNeed = 0u;
            bool valid = false;
        };
        FastEdge idleEdge{};
        // The other successor of a conditional branch: Kri's loops branch
        // both ways from one vertex to the next, and one edge kept being
        // overwritten.
        FastEdge altEdge{};
        FastEdge kickEdge{};
        // Superblock: this block and the blocks its idle edges led to, emitted
        // as one function with a side exit at each boundary. chain[0] is this.
        struct Fused
        {
            Fn fn = nullptr;
            uint32_t count = 0u;
            Entry *chain[kMaxFuse]{};
            Fn fns[kMaxFuse]{};
            uint32_t pre[kMaxFuse]{}; // cycles from this block's start to chain[k]'s
            // A tree: each node's parent, and its successor when its branch
            // was not taken / taken (the same node when it does not branch).
            int8_t parent[kMaxFuse]{};
            int8_t child[kMaxFuse][2]{};
            uint32_t need = 0u;       // cycles for the longest path
            uint32_t slotNeed = 0u;
            bool tried = false;
            uint64_t checkedChanges = UINT64_MAX; // g_entryChanges at the last full check
        };
        uint32_t heat = 0u;
        uint32_t fuseBuilds = 0u; // attempts so far; each doubles the heat the next one needs
        uint64_t lastUse = 0u;    // which way of a slot to rebuild into
        Fused fused{};
        SpecBlock spec{};
    };

    // Speculative VU1: folds a block that just ran into the program's track.
    // PS2X_VU_SPEC=<workers> (off by default). Checked before the
    // thread-local track on every block.
    const bool g_specOn = []()
    {
        const char *value = std::getenv("PS2X_VU_SPEC");
        return value != nullptr && std::atoi(value) > 0;
    }();

    void noteSpecBlockTracked(const Entry &entry);

    inline void noteSpecBlock(const Entry &entry)
    {
        if (g_specOn)
            noteSpecBlockTracked(entry);
    }

    void noteSpecBlockTracked(const Entry &entry)
    {
        vu1spec::Track *track = vu1spec::t_track;
        if (track == nullptr)
            return;
        using namespace vu1spec;
        const SpecBlock &block = entry.spec;
        for (uint32_t bits = block.branchFirstReads & track->lastViWrite; bits != 0u; bits &= bits - 1u)
            track->liveIn.set(kVi + static_cast<uint32_t>(std::countr_zero(bits)));
        vu1spec::RegSet liveIn = block.liveIn;
        // The program's DIV is in flight and this block waits for it.
        if (block.waitq && !block.qReadBeforeWait && track->written.has(kQ))
            liveIn.w[kQ >> 6] &= ~(1ull << (kQ & 63u));
        // Or it lands before the block's first read of Q.
        if (track->qRem != 0u && block.qFirstRead >= track->qRem)
            liveIn.w[kQ >> 6] &= ~(1ull << (kQ & 63u));
        track->readSet(liveIn, entry.pc);
        if (block.waitq && track->written.has(kQ))
        {
            track->defined.set(kQ);
            track->qRem = 0u;
        }
        if (block.clipTouch && track->clips < 8u)
            track->liveIn.set(kClip);
        track->clips += block.clips;
        track->statusExact |= block.statusRead;
        track->fmacFlags |= block.fmacFlags;
        track->divStatus |= block.div;
        for (uint32_t k = 0u; k < 3u; ++k)
            track->written.w[k] |= block.written.w[k];
        track->elapse(entry.instructions);
        for (uint32_t k = 0u; k < 3u; ++k)
            track->defined.w[k] |= block.defined.w[k];
        track->pend(track->qRem, kQ, block.qRem);
        track->pend(track->flagRem, kMac, block.flagRem);
        track->lastViWrite = entry.delayVi ? static_cast<uint16_t>(1u << entry.delayViReg) : uint16_t{0};
    }

    // One slot per instruction pair of each code memory (VU1 is 16 KiB, VU0
    // 4 KiB). A shared probed table thrashed once dozens of resident
    // microprograms each had their own block starts.
    constexpr uint32_t kSlotsPerTable = 0x4000u / 8u;
    // Kri uploads several microprograms to the same addresses within a frame.
    // One block per address rebuilt it (and lost its fused chain and proven
    // edges) at every switch, and the rebuilds filled the arena, which then
    // reset the whole cache. Each address keeps a few versions, told apart by
    // the hash of their code.
    constexpr uint32_t kWays = 4u;
    // Prefix blocks are also told apart by their length: one address is cut
    // before a store, before an LQ and to one instruction in turn. With one
    // entry per address those lengths evicted each other, and a fight in Kri
    // compiled 190,000 blocks a second.
    constexpr uint32_t kPrefixWays = 8u;

    template <uint32_t Ways>
    struct TableOf
    {
        const uint8_t *vuCode = nullptr;
        // Allocated at run time: as a member array the compiler evaluated its
        // initializer and ran out of memory.
        std::vector<Entry> entries = std::vector<Entry>(kSlotsPerTable * Ways);
    };
    using Table = TableOf<kWays>;
    using PrefixTable = TableOf<kPrefixWays>;

    struct Cache
    {
        Table tables[2]{};
        PrefixTable prefixes[2]{};
        uint8_t *arena = nullptr;
        size_t used = 0u;
        size_t size = 0u;
    };

    Cache &cache()
    {
        // One per thread: speculative VU1 runs programs on several threads,
        // and only their code carries memory marks.
        static thread_local Cache *storage = []()
        {
            Cache *created = new Cache();
            created->size = 32u << 20;
#if defined(_WIN32)
            created->arena = static_cast<uint8_t *>(VirtualAlloc(nullptr, created->size, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
#else
            void *const arena = mmap(nullptr, created->size, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
            created->arena = arena == MAP_FAILED ? nullptr : static_cast<uint8_t *>(arena);
#endif
            if (g_vuJitArenaBegin == 0u && created->arena != nullptr)
            {
                g_vuJitArenaBegin = reinterpret_cast<uintptr_t>(created->arena);
                g_vuJitArenaEnd = g_vuJitArenaBegin + created->size;
            }
            return created;
        }();
        return *storage;
    }

    // PS2X_VU_CACHE_STATS=1: what the block cache builds, every second.
    struct CacheStats
    {
        bool on = std::getenv("PS2X_VU_CACHE_STATS") != nullptr;
        uint64_t full = 0, evicted = 0, prefix = 0, prefixCap = 0, prefixCode = 0, failed = 0, resets = 0, bytes = 0;
        std::chrono::steady_clock::time_point last = std::chrono::steady_clock::now();
        void report()
        {
            const auto now = std::chrono::steady_clock::now();
            if (now - last < std::chrono::seconds(1))
                return;
            last = now;
            std::fprintf(stderr, "[vu1:builds] full %llu (evicting %llu) prefix %llu (other length %llu, other code %llu) failed %llu arena resets %llu, %llu KB\n",
                         static_cast<unsigned long long>(full), static_cast<unsigned long long>(evicted),
                         static_cast<unsigned long long>(prefix), static_cast<unsigned long long>(prefixCap),
                         static_cast<unsigned long long>(prefixCode), static_cast<unsigned long long>(failed),
                         static_cast<unsigned long long>(resets), static_cast<unsigned long long>(bytes >> 10));
            full = evicted = prefix = prefixCap = prefixCode = failed = resets = bytes = 0;
        }
    };
    thread_local CacheStats t_cacheStats;

    void resetCache(Cache &storage)
    {
        ++t_cacheStats.resets;
        ++g_entryChanges;
        storage.used = 0u;
        for (Table &table : storage.tables)
        {
            for (Entry &entry : table.entries)
                entry = {};
        }
        for (PrefixTable &table : storage.prefixes)
        {
            for (Entry &entry : table.entries)
                entry = {};
            table.vuCode = nullptr;
        }
    }

    uint64_t hashPairs(const uint8_t *vuCode, uint32_t codeSize, uint32_t pc, uint32_t pairs)
    {
        uint64_t hash = 0xCBF29CE484222325ull ^ pairs;
        for (uint32_t i = 0u; i < pairs; ++i)
        {
            uint64_t word = 0u;
            std::memcpy(&word, vuCode + (pc + i * 8u) % codeSize, 8u);
            hash = (hash ^ word) * 0x100000001B3ull;
            hash ^= hash >> 29;
        }
        return hash;
    }

    Entry *findEntry(Cache &storage, const uint8_t *vuCode, uint32_t pc)
    {
        Table *table = &storage.tables[0];
        if (table->vuCode != vuCode)
        {
            table = &storage.tables[1];
            if (table->vuCode != vuCode)
            {
                if (storage.tables[0].vuCode == nullptr)
                    table = &storage.tables[0];
                else if (storage.tables[1].vuCode != nullptr)
                {
                    ++g_entryChanges;
                    for (Entry &entry : table->entries)
                        entry = {};
                }
                table->vuCode = vuCode;
            }
        }
        return &table->entries[((pc >> 3) & (kSlotsPerTable - 1u)) * kWays];
    }

    // Shorter block at the same PC, compiled on demand so a chain can run the
    // instructions before a register it is still waiting on.
    Entry *findPrefix(Cache &storage, const uint8_t *vuCode, uint32_t pc)
    {
        findEntry(storage, vuCode, pc); // assigns the table of this code memory
        const uint32_t slot = (pc >> 3) & (kSlotsPerTable - 1u);
        const bool first = storage.tables[0].vuCode == vuCode;
        PrefixTable &table = first ? storage.prefixes[0] : storage.prefixes[1];
        if (table.vuCode != vuCode)
        {
            ++g_entryChanges;
            for (Entry &entry : table.entries)
                entry = {};
            table.vuCode = vuCode;
        }
        return &table.entries[slot * kPrefixWays];
    }

    Entry::Fn publish(Cache &storage, const Assembler &as)
    {
        if (storage.arena == nullptr || as.size() == 0u)
            return nullptr;
        const size_t bytes = as.size();
        size_t aligned = (storage.used + 15u) & ~size_t{15u};
        if (aligned + bytes > storage.size)
        {
            resetCache(storage);
            aligned = 0u;
        }
        uint8_t *dest = storage.arena + aligned;
        std::memcpy(dest, as.data(), bytes);
#if defined(_WIN32)
        FlushInstructionCache(GetCurrentProcess(), dest, bytes);
#endif
        storage.used = aligned + bytes;
        return reinterpret_cast<Entry::Fn>(dest);
    }

    bool enabled()
    {
        static const bool on = []()
        {
            const char *value = std::getenv("PS2X_VU_NATIVE");
            return !(value != nullptr && value[0] == '0');
        }();
        return on;
    }

    // PS2X_VU_NATIVE_STATS=1 also counts why a chain stopped.
    // Read once at startup: this is checked on every block link.
    const bool g_chainStats = []()
    {
        const char *value = std::getenv("PS2X_VU_NATIVE_STATS");
        return value && value[0] == '1';
    }();

    inline bool chainStatsEnabled()
    {
        return g_chainStats;
    }

    void noteChainStop(uint32_t reason)
    {
        if (!chainStatsEnabled())
            return;
        static uint64_t stops = 0u;
        static uint64_t links = 0u;
        static uint64_t reasons[12]{};
        if (reason == 0u)
        {
            ++links;
            return;
        }
        ++stops;
        if (reason < 12u)
            ++reasons[reason];
        if ((stops % 2000000u) != 0u)
            return;
        static const char *names[12] = {
            "link", "build", "budget", "slots", "xgkick-store", "delay-vi", "div",
            "stall", "late", "conflict", "entry", "ran"};
        std::fprintf(stderr, "[vu1:chain] stops=%llu links=%llu\n",
                     static_cast<unsigned long long>(stops),
                     static_cast<unsigned long long>(links));
        for (uint32_t i = 1u; i < 12u; ++i)
        {
            if (reasons[i] == 0u)
                continue;
            std::fprintf(stderr, "  %s = %.2f%%\n", names[i],
                         100.0 * static_cast<double>(reasons[i]) / static_cast<double>(stops));
        }
        std::fflush(stderr);
    }

    // PS2X_VU_NATIVE_STATS=1: block lookups that hit, revalidated a way by
    // its code hash, or compiled.
    void noteCacheEvent(uint32_t kind)
    {
        if (!g_chainStats)
            return;
        static thread_local uint64_t counts[3]{};
        ++counts[kind];
        const uint64_t total = counts[0] + counts[1] + counts[2];
        if ((total % 50000000u) == 0u)
            std::fprintf(stderr, "[vu1:cache] hits %llu revalidated %llu built %llu\n",
                         static_cast<unsigned long long>(counts[0]), static_cast<unsigned long long>(counts[1]),
                         static_cast<unsigned long long>(counts[2]));
    }

    // PS2X_VU_CHAIN=0 returns to the interpreter after every block.
    bool chainingEnabled()
    {
        static const bool on = []()
        {
            const char *value = std::getenv("PS2X_VU_CHAIN");
            return !(value != nullptr && value[0] == '0');
        }();
        return on;
    }

    // PS2X_VU_NATIVE_STATS=1: hottest block links and the shape of the blocks.
    void noteLink(const Entry *from, const Entry *to, bool fast)
    {
        if (!chainStatsEnabled() || from == nullptr || to == nullptr)
            return;
        struct Count
        {
            uint64_t fast = 0u;
            uint64_t slow = 0u;
            const Entry *to = nullptr;
        };
        // Per thread: VU0 (game thread) and VU1 both get here.
        static thread_local std::unordered_map<uint64_t, Count> counts;
        static thread_local uint64_t links = 0u;
        Count &count = counts[(static_cast<uint64_t>(from->pc) << 32) | to->pc];
        count.to = to;
        ++(fast ? count.fast : count.slow);
        if ((++links % 50000000u) != 0u)
            return;
        std::vector<std::pair<uint64_t, Count>> top(counts.begin(), counts.end());
        std::sort(top.begin(), top.end(), [](const auto &a, const auto &b)
                  { return a.second.fast + a.second.slow > b.second.fast + b.second.slow; });
        std::fprintf(stderr, "[vu1:links] %llu links, %zu edges\n", static_cast<unsigned long long>(links), top.size());
        for (size_t i = 0u; i < top.size() && i < 16u; ++i)
        {
            const Count &c = top[i].second;
            const Entry *e = c.to;
            std::fprintf(stderr, "  %04x->%04x %5.1f%% fast %5.1f%% | to: cyc %u pairs %u div %d clip %u tails %u flagTails %u delayVi %d kick %d branch %d\n",
                         static_cast<unsigned>(top[i].first >> 32), static_cast<unsigned>(top[i].first & 0xFFFFu),
                         100.0 * static_cast<double>(c.fast + c.slow) / static_cast<double>(links),
                         100.0 * static_cast<double>(c.fast) / static_cast<double>(c.fast + c.slow),
                         e->instructions, e->pairs, e->divIndex, e->clipCount, e->tailCount, e->flagTailCount,
                         e->delayVi ? 1 : 0, e->xgkickIndex, e->branch ? 1 : 0);
        }
        std::fflush(stderr);
    }

    // PS2X_VU_FUSE=0 links every block through the host again.
    const bool g_fuseEnabled = []()
    {
        const char *value = std::getenv("PS2X_VU_FUSE");
        return !(value != nullptr && value[0] == '0');
    }();

    void noteFused(uint32_t done, uint32_t count)
    {
        if (!g_chainStats)
            return;
        static thread_local uint64_t calls = 0u;
        static thread_local uint64_t full = 0u;
        static thread_local uint64_t blocks = 0u;
        ++calls;
        blocks += done + 1u;
        if (done + 1u == count)
            ++full;
        if ((calls % 20000000u) == 0u)
            std::fprintf(stderr, "[vu1:fused] %llu calls, %.2f blocks/call, %.1f%% ran to the end\n",
                         static_cast<unsigned long long>(calls),
                         static_cast<double>(blocks) / static_cast<double>(calls),
                         100.0 * static_cast<double>(full) / static_cast<double>(calls));
    }

    void noteFuseBuild()
    {
        if (!g_chainStats)
            return;
        static uint64_t builds = 0u;
        if ((++builds % 20000u) == 0u)
            std::fprintf(stderr, "[vu1:fused] %llu builds\n", static_cast<unsigned long long>(builds));
    }

    // Returns from the fused function, recording `done` as the last block run.
    void emitFusedExit(Assembler &as, uint32_t done)
    {
        as.u8(0xC7);
        as.u8(0x82);
        as.u32(static_cast<uint32_t>(offsetof(VuNativeIo, fusedDone)));
        as.u32(done); // mov dword [rdx+fusedDone], done
        as.u8(0xC3);
    }

    // What the host does between two linked blocks when the edge's stall and
    // the previous block's own results are all known: tails land, clips,
    // flags and a DIV that land within the next block are applied, VF0/VI0
    // are reset. Same order as spinPlainChain.
    void emitBoundaryRetire(Assembler &as, const Entry &prev)
    {
        if (prev.tailCount != 0u)
        {
            as.u8(0x4C);
            as.u8(0x8B);
            as.u8(0x82);
            as.u32(static_cast<uint32_t>(offsetof(VuNativeIo, tails))); // r8 = io->tails
            for (uint32_t i = 0u; i < prev.tailCount; ++i)
            {
                as.u8(0x41);
                as.u8(0x0F);
                as.u8(0x10);
                as.u8(0x80);
                as.u32(i * static_cast<uint32_t>(sizeof(VuTailWrite)) +
                       static_cast<uint32_t>(offsetof(VuTailWrite, value))); // movups xmm0, [r8+value]
                as.storeMasked(0u, prev.tails[i].reg * 16u, static_cast<uint8_t>(prev.tails[i].lanes));
            }
        }
        for (uint32_t i = 0u; i < prev.clipCount; ++i)
            emitClipCommit(as, i);
        for (uint32_t i = 0u; i < prev.flagTailCount; ++i)
            emitFlagCommit(as, prev.flagTails[i]);
        if (prev.divIndex >= 0 && static_cast<uint32_t>(prev.divIndex) + prev.qLatency >= prev.instructions)
            emitDivCommit(as);
        const uint32_t vf0 = static_cast<uint32_t>(offsetof(VU1State, vf));
        as.storeImm32(vf0, 0u);
        as.storeImm32(vf0 + 4u, 0u);
        as.storeImm32(vf0 + 8u, 0u);
        as.storeImm32(vf0 + 12u, 0x3F800000u);
        as.storeImm32(static_cast<uint32_t>(offsetof(VU1State, vi)), 0u);
    }

    // True if everything `prev` leaves in flight lands within `next` when
    // `stall` cycles separate them, so nothing has to be carried past it.
    bool landsWithin(const Entry &prev, const Entry &next, uint32_t stall)
    {
        const auto remaining = [&](uint32_t index)
        {
            const uint32_t rem = index + 4u > prev.instructions ? index + 4u - prev.instructions : 0u;
            return rem > stall ? rem - stall : 0u;
        };
        // The boundary lands these up front, so `next` must not read them
        // before they would land: there is no interlock to wait on.
        const auto readsBefore = [](uint8_t first, uint32_t rem)
        { return first != ReadProfile::kNever && first < rem; };
        for (uint32_t i = 0u; i < prev.clipCount; ++i)
        {
            const uint32_t rem = remaining(prev.clips[i].index);
            if (rem > next.instructions || readsBefore(next.reads.clipRead, rem))
                return false;
        }
        for (uint32_t i = 0u; i < prev.flagTailCount; ++i)
        {
            const uint32_t rem = remaining(prev.flagTails[i]);
            if (rem > next.instructions || readsBefore(next.reads.flagEvent, rem))
                return false;
        }
        if (prev.divIndex >= 0 && static_cast<uint32_t>(prev.divIndex) + prev.qLatency >= prev.instructions)
        {
            const uint32_t left = static_cast<uint32_t>(prev.divIndex) + prev.qLatency - prev.instructions;
            const uint32_t rem = left > stall ? left - stall : 0u;
            uint8_t firstQ = next.reads.q;
            if (next.reads.statusRead < firstQ)
                firstQ = next.reads.statusRead;
            if (next.reads.divAt < firstQ)
                firstQ = next.reads.divAt;
            if (rem > next.instructions || readsBefore(firstQ, rem))
                return false;
        }
        return true;
    }

    // Follows `head`'s proven idle edges and compiles the blocks they reach
    // into one function. Each boundary checks the branch went the way the
    // edge did; if not, the function returns with that block as the last one
    // run, exactly as if it had been called on its own.
    void buildFused(Cache &storage, Entry *head, uint32_t codeSize, uint32_t dataSize)
    {
        head->fused = {};
        head->heat = 0u;
        if (head->fuseBuilds < 16u)
            ++head->fuseBuilds;
        noteFuseBuild();
        // publish() resets the whole cache when the arena is full, which
        // would clear the entries this tree is being built from.
        if (storage.arena == nullptr || storage.used + (256u << 10) > storage.size)
            return;

        // Breadth first from `head` along each block's proven idle edges. A
        // conditional branch can have both of its successors in the tree.
        Entry *block[kMaxFuse]{};
        uint32_t pre[kMaxFuse]{};
        int8_t parent[kMaxFuse]{};
        int8_t child[kMaxFuse][2]{};
        bool twoWay[kMaxFuse]{};
        uint32_t slotNeed = 0u;
        uint32_t need = 0u;
        uint32_t count = 1u;
        block[0] = head;
        parent[0] = -1;
        child[0][0] = child[0][1] = -1;
        for (uint32_t n = 0u; n < count; ++n)
        {
            Entry *prev = block[n];
            slotNeed = std::max(slotNeed, prev->clipCount + prev->flagTailCount);
            need = std::max(need, pre[n] + prev->instructions);
            if (prev->branch && (prev->branchOp == 0x24u || prev->branchOp == 0x25u))
                continue;
            uint32_t fall = prev->pc + prev->pairs * 8u;
            if (fall >= codeSize)
                fall = 0u;
            const bool conditional = prev->branch && isConditionalBranch(prev->branchOp);
            twoWay[n] = conditional;
            for (const Entry::FastEdge *edge : {&prev->idleEdge, &prev->altEdge})
            {
                Entry *next = edge->next;
                if (count >= kMaxFuse)
                    break;
                if (!edge->valid || next == nullptr || !next->occupied || next->fn == nullptr || next->fn != edge->fn ||
                    next->pc != edge->pc || next->generation != head->generation || next->instructions != edge->instructions ||
                    next->xgkickIndex >= 0 || next->vuCode != head->vuCode)
                    continue;
                if (prev->delayVi && (next->reads.branchFirstReads & (1u << prev->delayViReg)) != 0u)
                    continue;
                if (!landsWithin(*prev, *next, edge->stall))
                    continue;
                const uint32_t at = pre[n] + prev->instructions + edge->stall;
                if (at + next->instructions > 16u * kMaxBlock)
                    continue;
                int slot = -1; // -1: taken either way
                if (!prev->branch)
                {
                    if (fall != next->pc)
                        continue;
                }
                else if (!conditional)
                {
                    if (prev->branchTarget != next->pc)
                        continue;
                }
                else
                {
                    const bool viaTaken = prev->branchTarget == next->pc;
                    const bool viaFall = fall == next->pc;
                    if (!viaTaken && !viaFall)
                        continue;
                    if (viaTaken != viaFall)
                        slot = viaTaken ? 1 : 0;
                }
                if (slot < 0 ? (child[n][0] >= 0 || child[n][1] >= 0) : child[n][slot] >= 0)
                    continue;
                const uint32_t index = count++;
                block[index] = next;
                pre[index] = at;
                parent[index] = static_cast<int8_t>(n);
                child[index][0] = child[index][1] = -1;
                if (slot < 0)
                {
                    child[n][0] = child[n][1] = static_cast<int8_t>(index);
                    twoWay[n] = false;
                }
                else
                    child[n][slot] = static_cast<int8_t>(index);
                slotNeed = std::max(slotNeed, edge->slotNeed);
                if (slot < 0)
                    break;
            }
        }
        if (count < 2u)
            return;
        // Past here a failure costs block rebuilds; do not try again.
        head->fused.tried = true;

        Assembler as;
        as.prologue();
        bool ok = true;
        const bool flagDce = g_flagDce && !codeReadsStickyStatus(head->vuCode, codeSize);
        t_exactFlagsCode = g_exactFlags && codeSize != 0x4000u;
        // Each node's body, then its successors: a branch both ways tests
        // branchTaken and jumps to the taken subtree. A missing successor
        // returns with that node as the last one run.
        const std::function<void(uint32_t)> emitNode = [&](uint32_t n)
        {
            const Entry &node = *block[n];
            Inst insts[kMaxBlock]{};
            uint32_t instCount = 0u;
            uint32_t reject = kVuRejectNone;
            if (!buildBlock(node.vuCode, codeSize, node.pc, dataSize, insts, instCount, reject, node.cap))
            {
                ok = false;
                return;
            }
            BlockMeta meta;
            emitBlockBody(as, insts, instCount, meta, flagDce);
            // The rebuilt block has to be the one the edges were proven on.
            if (meta.instructions != node.instructions || meta.pairs != node.pairs ||
                meta.tailCount != node.tailCount || meta.clipCount != node.clipCount ||
                meta.flagTailCount != node.flagTailCount || meta.divIndex != node.divIndex ||
                meta.delayVi != node.delayVi || meta.branch != node.branch || meta.xgkickIndex != node.xgkickIndex)
            {
                ok = false;
                return;
            }
            const int notTaken = child[n][0];
            const int taken = child[n][1];
            const auto follow = [&](int to)
            {
                if (to < 0)
                {
                    emitFusedExit(as, n);
                    return;
                }
                emitBoundaryRetire(as, node);
                emitNode(static_cast<uint32_t>(to));
            };
            if (!twoWay[n])
            {
                follow(notTaken);
                return;
            }
            as.u8(0x83);
            as.u8(0xBA);
            as.u32(static_cast<uint32_t>(offsetof(VuNativeIo, branchTaken)));
            as.u8(0x00); // cmp dword [rdx+branchTaken], 0
            const size_t toTaken = as.jccRel32(0x85u); // jne
            follow(notTaken);
            as.patchRel32(toTaken);
            follow(taken);
        };
        emitNode(0u);
        if (!ok)
            return;

        const size_t usedBefore = storage.used;
        Entry::Fn fn = publish(storage, as);
        if (fn == nullptr || storage.used < usedBefore)
            return;
        Entry::Fused &fused = head->fused;
        fused.fn = fn;
        fused.count = count;
        fused.slotNeed = slotNeed;
        fused.need = need;
        for (uint32_t k = 0u; k < count; ++k)
        {
            fused.chain[k] = block[k];
            fused.fns[k] = block[k]->fn;
            fused.pre[k] = pre[k];
            fused.parent[k] = parent[k];
            fused.child[k][0] = child[k][0];
            fused.child[k][1] = child[k][1];
        }
    }

    // The chain still runs the blocks it was compiled from, all validated for
    // the current code generation.
    bool fusedCurrent(Entry *head)
    {
        // Nothing was compiled and no code changed since the last check.
        if (head->fused.checkedChanges == g_entryChanges)
            return true;
        const Entry::Fused &fused = head->fused;
        for (uint32_t k = 0u; k < fused.count; ++k)
        {
            const Entry *block = fused.chain[k];
            if (!block->occupied || block->fn != fused.fns[k])
            {
                head->fused = {};
                head->heat = 0u;
                return false;
            }
            if (block->generation != head->generation)
                return false;
        }
        head->fused.checkedChanges = g_entryChanges;
        return true;
    }

    // PS2X_VU_FUSE_VERIFY=1: every fused call is also run block by block with
    // the host's link steps, from the same starting state, and compared.
    const bool g_fuseVerify = []()
    {
        const char *value = std::getenv("PS2X_VU_FUSE_VERIFY");
        return value && value[0] == '1';
    }();

    // The host's work between two linked blocks when nothing is carried past
    // the next one (see emitBoundaryRetire).
    void retireBoundary(VU1State &state, const Entry &prev, const VuNativeIo &io)
    {
        for (uint32_t i = 0u; i < prev.tailCount; ++i)
        {
            const VuTailWrite &write = io.tails[i];
            for (uint32_t bits = prev.tails[i].lanes & 0xFu; bits != 0u; bits &= bits - 1u)
                state.vf[prev.tails[i].reg][componentOfLane(bits)] = write.value[componentOfLane(bits)];
        }
        for (uint32_t i = 0u; i < prev.clipCount; ++i)
            state.clip = io.clips[i].working;
        for (uint32_t i = 0u; i < prev.flagTailCount; ++i)
        {
            const VuFlagSlot &flags = io.flags[prev.flagTails[i]];
            const uint32_t current = flags.status & 0xFu;
            state.mac = flags.mac;
            state.status = (state.status & 0xFF0u) | current | ((current | flags.sticky) << 6);
        }
        if (prev.divIndex >= 0 && static_cast<uint32_t>(prev.divIndex) + prev.qLatency >= prev.instructions)
        {
            state.q = io.divValue;
            const uint32_t currentDi = io.divStatus & 0x30u;
            state.status = (state.status & 0xFCFu) | currentDi | (currentDi << 6);
        }
        state.vf[0][0] = 0.0f;
        state.vf[0][1] = 0.0f;
        state.vf[0][2] = 0.0f;
        state.vf[0][3] = 1.0f;
        state.vi[0] = 0;
    }

    // Runs head's fused chain and leaves its results in state/io, after
    // checking them against the blocks run one at a time.
    void runFusedVerified(VU1State &state, VuNativeIo &io, Entry *head, uint32_t codeSize)
    {
        const Entry::Fused &fused = head->fused;
        const uint32_t dataSize = std::min<uint32_t>(io.dataSize, 0x4000u);
        // Per thread: VU0 (game thread) and VU1 (worker) verify at once.
        thread_local uint8_t dataBefore[0x4000];
        thread_local uint8_t dataRef[0x4000];
        std::memcpy(dataBefore, io.vuData, dataSize);
        const VU1State stateBefore = state;
        VuTailWrite tailsBefore[8];
        VuClipTail clipsBefore[8];
        VuFlagSlot flagsBefore[kMaxBlock];
        std::memcpy(tailsBefore, io.tails, sizeof(tailsBefore));
        std::memcpy(clipsBefore, io.clips, sizeof(clipsBefore));
        std::memcpy(flagsBefore, io.flags, sizeof(flagsBefore));
        const VuNativeIo ioBefore = io;

        // Reference: one block at a time down the tree.
        uint32_t done = 0u;
        fused.chain[0]->fn(&state, &io);
        for (;;)
        {
            const Entry &prev = *fused.chain[done];
            uint32_t pc = prev.pc + prev.pairs * 8u;
            if (pc >= codeSize)
                pc = 0u;
            const bool taken = prev.branch && (!isConditionalBranch(prev.branchOp) || io.branchTaken != 0u);
            if (taken)
                pc = prev.branchTarget;
            const int to = fused.child[done][taken && isConditionalBranch(prev.branchOp) ? 1 : 0];
            if (to < 0 || fused.chain[to]->pc != pc)
                break;
            retireBoundary(state, prev, io);
            fused.chain[to]->fn(&state, &io);
            done = static_cast<uint32_t>(to);
        }
        const VU1State stateRef = state;
        VuTailWrite tailsRef[8];
        VuClipTail clipsRef[8];
        VuFlagSlot flagsRef[kMaxBlock];
        std::memcpy(tailsRef, io.tails, sizeof(tailsRef));
        std::memcpy(clipsRef, io.clips, sizeof(clipsRef));
        std::memcpy(flagsRef, io.flags, sizeof(flagsRef));
        std::memcpy(dataRef, io.vuData, dataSize);
        const VuNativeIo ioRef = io;

        // The fused function from the same start.
        state = stateBefore;
        std::memcpy(io.vuData, dataBefore, dataSize);
        std::memcpy(io.tails, tailsBefore, sizeof(tailsBefore));
        std::memcpy(io.clips, clipsBefore, sizeof(clipsBefore));
        std::memcpy(io.flags, flagsBefore, sizeof(flagsBefore));
        io = ioBefore;
        io.fusedDone = 0u;
        fused.fn(&state, &io);

        static std::atomic<uint64_t> calls{0u};
        static std::atomic<uint64_t> bad{0u};
        ++calls;
        const Entry &last = *fused.chain[done];
        const char *what = nullptr;
        if (io.fusedDone != done)
            what = "exit";
        else if (std::memcmp(&state, &stateRef, sizeof(state)) != 0)
            what = "state";
        else if (std::memcmp(io.vuData, dataRef, dataSize) != 0)
            what = "data";
        else if (io.workingClip != ioRef.workingClip || io.branchTaken != ioRef.branchTaken ||
                 io.branchVi != ioRef.branchVi || io.xgkickAddr != ioRef.xgkickAddr ||
                 (last.delayVi && io.savedVi != ioRef.savedVi))
            what = "io";
        else if (last.divIndex >= 0 && std::memcmp(&io.divValue, &ioRef.divValue, sizeof(float)) != 0)
            what = "div";
        if (what == nullptr)
        {
            for (uint32_t i = 0u; i < last.tailCount && what == nullptr; ++i)
            {
                if (std::memcmp(io.tails[i].value, tailsRef[i].value, sizeof(tailsRef[i].value)) != 0)
                    what = "tails";
            }
            for (uint32_t i = 0u; i < last.clipCount && what == nullptr; ++i)
            {
                if (io.clips[i].working != clipsRef[i].working)
                    what = "clips";
            }
            for (uint32_t i = 0u; i < last.flagTailCount && what == nullptr; ++i)
            {
                const VuFlagSlot &a = io.flags[last.flagTails[i]];
                const VuFlagSlot &b = flagsRef[last.flagTails[i]];
                if (a.mac != b.mac || a.status != b.status || a.sticky != b.sticky)
                    what = "flags";
            }
        }
        if (what != nullptr && ++bad <= 40u)
        {
            std::fprintf(stderr, "[vu1:fuse-verify] MISMATCH %s head %04x blocks %u done %u/%u:",
                         what, head->pc, fused.count, io.fusedDone, done);
            for (uint32_t k = 0u; k < fused.count; ++k)
                std::fprintf(stderr, " %04x", fused.chain[k]->pc);
            std::fprintf(stderr, "\n");
            if (std::strcmp(what, "state") == 0)
            {
                const uint8_t *a = reinterpret_cast<const uint8_t *>(&state);
                const uint8_t *b = reinterpret_cast<const uint8_t *>(&stateRef);
                for (size_t i = 0u; i < sizeof(state); ++i)
                {
                    if (a[i] != b[i])
                    {
                        std::fprintf(stderr, "  first state byte %zu differs (vf ends at %zu, vi at %zu)\n", i,
                                     sizeof(state.vf), offsetof(VU1State, vi) + sizeof(state.vi));
                        break;
                    }
                }
            }
        }
        if ((calls % 2000000u) == 0u)
            std::fprintf(stderr, "[vu1:fuse-verify] %llu calls, %llu mismatches\n",
                         static_cast<unsigned long long>(calls), static_cast<unsigned long long>(bad));
    }

    // A proven fast edge: the carried state is exactly what the previous block
    // produced, so the stall the general path worked out for this edge still
    // holds. Retires tails, clips, flags and Q the same way the general path
    // does and calls the block. A kick or a PATH1 store returns false, so the
    // caller runs it the slow way.
    // The idle edge of `ran` that leads to `pc`, if either does.
    Entry::FastEdge *idleEdgeTo(Entry *ran, uint32_t pc)
    {
        if (ran->altEdge.valid && ran->altEdge.pc == pc)
            return &ran->altEdge;
        return &ran->idleEdge;
    }

    bool spinPlainChain(VU1State &state, VuNativeResult &result, VuFlagSlot *flagSlots, Entry *next, uint32_t stall,
                        bool xgkickActive, bool syncStore, uint32_t codeSize, uint32_t dataSize, uint8_t *vuData,
                        uint64_t cycle, uint64_t cycleLimit, uint32_t freeFlagSlots, uint32_t &total, uint32_t &lastStart,
                        uint32_t &lastLength, Entry *&ran, bool &chain)
    {
        if (xgkickActive || syncStore || next == nullptr || next->fn == nullptr || next->xgkickIndex >= 0 ||
            (result.delayVi && (next->reads.branchFirstReads & (1u << result.delayViReg)) != 0u))
            return false;

        bool linked = false;
        while (chain)
        {
            if (cycleLimit - cycle - total < static_cast<uint64_t>(stall) + next->instructions)
            {
                if (!linked)
                    return false;
                noteChainStop(2u);
                chain = false;
                break;
            }
            linked = true;
            if (g_chainStats)
                noteLink(ran, next, true);
            noteChainStop(0u);
            total += stall;

            for (uint32_t i = 0u; i < result.tailCount; ++i)
            {
                const VuTailWrite &write = result.tails[i];
                if (write.lanes == 0xFu)
                {
                    std::memcpy(state.vf[write.reg], write.value, sizeof(write.value));
                    continue;
                }
                for (uint32_t bits = write.lanes & 0xFu; bits != 0u; bits &= bits - 1u)
                    state.vf[write.reg][componentOfLane(bits)] = write.value[componentOfLane(bits)];
            }

            const auto remainingOf = [&](uint32_t index)
            {
                const uint32_t rem = (index & 0x80000000u) != 0u
                                         ? (index & 0x7fffffffu)
                                         : (index + 4u > lastLength ? index + 4u - lastLength : 0u);
                return rem > stall ? rem - stall : 0u;
            };

            VuClipTail keptClips[8]{};
            uint32_t keptClipRem[8]{};
            uint32_t keptClipCount = 0u;
            for (uint32_t i = 0u; i < result.clipCount; ++i)
            {
                const uint32_t rem = remainingOf(result.clips[i].index);
                if (rem >= next->instructions && rem != 0u) // lands at or after the block's end
                {
                    keptClips[keptClipCount] = result.clips[i];
                    keptClipRem[keptClipCount] = rem - next->instructions;
                    ++keptClipCount;
                    continue;
                }
                state.clip = result.clips[i].working;
            }

            VuFlagSlot keptFlags[3]{};
            uint32_t keptFlagRem[3]{};
            uint32_t keptFlagCount = 0u;
            for (uint32_t i = 0u; i < result.flagTailCount; ++i)
            {
                const VuFlagSlot &flags = result.flagTails[i];
                const uint32_t rem = remainingOf(flags.index);
                if (rem >= next->instructions && rem != 0u) // lands at or after the block's end
                {
                    keptFlags[keptFlagCount] = flags;
                    keptFlagRem[keptFlagCount] = rem - next->instructions;
                    ++keptFlagCount;
                    continue;
                }
                const uint32_t current = flags.status & 0xFu;
                state.mac = flags.mac;
                state.status = (state.status & 0xFF0u) | current | ((current | flags.sticky) << 6);
            }

            uint32_t divLeft = 0u;
            if (result.divPending)
            {
                divLeft = result.divRemaining > stall ? result.divRemaining - stall : 0u;
                // Lands during this block; the edge's stall already covers any read.
                if (divLeft < next->instructions || divLeft == 0u)
                {
                    state.q = result.divValue;
                    const uint32_t currentDi = result.divStatus & 0x30u;
                    state.status = (state.status & 0xFCFu) | currentDi | (currentDi << 6);
                    result.divPending = false;
                }
            }
            const bool keepDiv = result.divPending && divLeft >= next->instructions && divLeft != 0u;
            const float keptDivValue = result.divValue;
            const uint32_t keptDivStatus = result.divStatus;

            state.vf[0][0] = 0.0f;
            state.vf[0][1] = 0.0f;
            state.vf[0][2] = 0.0f;
            state.vf[0][3] = 1.0f;
            state.vi[0] = 0;

            for (uint32_t i = 0u; i < next->tailCount; ++i)
                result.tails[i] = next->tails[i];
            for (uint32_t i = 0u; i < next->clipCount; ++i)
                result.clips[i] = next->clips[i];
            VuNativeIo io;
            io.vuData = vuData;
            io.tails = result.tails;
            io.clips = result.clips;
            io.flags = flagSlots;
            io.dataSize = dataSize;
            io.workingClip = result.workingClip;
            Entry *const head = next;
            bool fusedRun = false;
            if (g_fuseEnabled && keptClipCount == 0u && keptFlagCount == 0u && !keepDiv)
            {
                if (head->fused.fn == nullptr && !head->fused.tried && ++head->heat >= (32u << head->fuseBuilds))
                    buildFused(cache(), head, codeSize, dataSize);
                fusedRun = head->fused.fn != nullptr && cycleLimit - cycle - total >= head->fused.need &&
                           freeFlagSlots >= head->fused.slotNeed && fusedCurrent(head);
            }
            if (fusedRun)
            {
                io.fusedDone = 0u;
                if (g_fuseVerify)
                    runFusedVerified(state, io, head, codeSize);
                else
                    head->fused.fn(&state, &io);
                const uint32_t done = io.fusedDone < head->fused.count ? io.fusedDone : 0u;
                noteFused(done, head->fused.count);
                if (g_specOn)
                {
                    // The blocks on the path to the last one, in order.
                    uint32_t path[kMaxFuse];
                    uint32_t depth = 0u;
                    for (int at = static_cast<int>(done); at >= 0 && depth < kMaxFuse; at = head->fused.parent[at])
                        path[depth++] = static_cast<uint32_t>(at);
                    while (depth != 0u)
                        noteSpecBlock(*head->fused.chain[path[--depth]]);
                }
                // From here on this is a link into the last block that ran:
                // its results, its tails and its branch decide what follows.
                next = head->fused.chain[done];
                total += head->fused.pre[done];
                state.pc = next->pc;
                for (uint32_t i = 0u; i < next->tailCount; ++i)
                {
                    result.tails[i].reg = next->tails[i].reg;
                    result.tails[i].lanes = next->tails[i].lanes;
                    result.tails[i].index = next->tails[i].index;
                }
                for (uint32_t i = 0u; i < next->clipCount; ++i)
                    result.clips[i].index = next->clips[i].index;
            }
            else
            {
                next->fn(&state, &io);
                noteSpecBlock(*next);
            }

            result.divPending = false;
            if (next->divIndex >= 0 && static_cast<uint32_t>(next->divIndex) + next->qLatency >= next->instructions)
            {
                result.divPending = true;
                result.divValue = io.divValue;
                result.divStatus = io.divStatus;
                result.divRemaining = static_cast<uint32_t>(next->divIndex) + next->qLatency - next->instructions;
            }
            else if (keepDiv)
            {
                result.divPending = true;
                result.divValue = keptDivValue;
                result.divStatus = keptDivStatus;
                result.divRemaining = divLeft - next->instructions;
            }
            result.flagTailCount = next->flagTailCount;
            for (uint32_t i = 0u; i < next->flagTailCount; ++i)
            {
                result.flagTails[i] = flagSlots[next->flagTails[i]];
                result.flagTails[i].index = next->flagTails[i];
            }
            for (uint32_t i = 0u; i < keptFlagCount && result.flagTailCount < 3u; ++i)
            {
                VuFlagSlot slot = keptFlags[i];
                slot.index = 0x80000000u | keptFlagRem[i];
                result.flagTails[result.flagTailCount++] = slot;
            }
            result.clipCount = next->clipCount;
            for (uint32_t i = 0u; i < keptClipCount && result.clipCount < 8u; ++i)
            {
                VuClipTail slot = keptClips[i];
                slot.index = 0x80000000u | keptClipRem[i];
                result.clips[result.clipCount++] = slot;
            }
            result.tailCount = next->tailCount;
            result.workingClip = io.workingClip;
            // The VI the block's last instruction wrote; only an opening
            // branch of the next block reads its old value.
            result.delayVi = next->delayVi;
            result.delayViReg = next->delayViReg;
            result.delayViOld = io.savedVi;

            uint32_t pc = state.pc + next->pairs * 8u;
            if (pc >= codeSize)
                pc = 0u;
            if (next->branch)
            {
                const uint8_t op = next->branchOp;
                if (op == 0x24u || op == 0x25u)
                    pc = (static_cast<uint32_t>(static_cast<uint16_t>(io.branchVi)) * 8u) & (codeSize - 1u);
                else if (!isConditionalBranch(op) || io.branchTaken != 0u)
                    pc = next->branchTarget;
            }
            state.pc = pc;

            lastStart = total;
            lastLength = next->instructions;
            total += next->instructions;
            ran = next;

            // Same test as the general path: only the block's own results in
            // flight, a DIV included when it is the block's own.
            const bool ownDiv = ran->divIndex >= 0 &&
                                static_cast<uint32_t>(ran->divIndex) + ran->qLatency >= ran->instructions;
            const bool standard = result.tailCount == ran->tailCount && result.clipCount == ran->clipCount &&
                                  result.flagTailCount == ran->flagTailCount && result.divPending == ownDiv &&
                                  (!ownDiv || result.divRemaining ==
                                                  static_cast<uint32_t>(ran->divIndex) + ran->qLatency - ran->instructions) &&
                                  result.delayVi == ran->delayVi;
            Entry::FastEdge *edge = idleEdgeTo(ran, state.pc);
            if (!edge->valid || !standard || state.pc != edge->pc || edge->next == nullptr || !edge->next->occupied ||
                edge->next->fn != edge->fn || edge->next->instructions != edge->instructions ||
                edge->next->generation != edge->generation || edge->next->pc != state.pc ||
                (ran->delayVi && (edge->next->reads.branchFirstReads & (1u << ran->delayViReg)) != 0u) ||
                edge->next->xgkickIndex >= 0 ||
                cycleLimit - cycle - total < static_cast<uint64_t>(edge->stall) + edge->instructions ||
                freeFlagSlots < edge->slotNeed)
                break;
            next = edge->next;
            stall = edge->stall;
        }
        return true;
    }

    // VU arithmetic flushes denormals and rounds toward zero. The generated
    // blocks used to set that on every entry and restore it on every return,
    // which serializes the pipe once per block. One set covers the whole run.
    // Host code that does its own float work (GIF, after an XGKICK) suspends it.
    struct VuMxcsr
    {
        unsigned int saved;
        bool active;

        VuMxcsr()
            : saved(_mm_getcsr()), active(true)
        {
            _mm_setcsr(saved | 0xE040u);
        }

        VuMxcsr(const VuMxcsr &) = delete;
        VuMxcsr &operator=(const VuMxcsr &) = delete;

        void suspend()
        {
            if (!active)
                return;
            _mm_setcsr(saved);
            active = false;
        }

        void resume()
        {
            if (active)
                return;
            _mm_setcsr(saved | 0xE040u);
            active = true;
        }

        ~VuMxcsr()
        {
            if (active)
                _mm_setcsr(saved);
        }
    };
#endif
}


VuNativeResult vu1RunNativeBlock(VU1State &state, const uint8_t *vuCode, uint32_t codeSize,
                                 uint8_t *vuData, uint32_t dataSize, uint64_t codeGeneration,
                                 uint64_t cycle, uint64_t cycleLimit, uint32_t workingClip,
                                 uint32_t freeFlagSlots, const VuPendingState &pending)
{
    VuNativeResult result;
#if !defined(PS2X_VU_NATIVE)
    (void)pending;
    (void)state;
    (void)vuCode;
    (void)codeSize;
    (void)vuData;
    (void)dataSize;
    (void)codeGeneration;
    (void)cycle;
    (void)cycleLimit;
    (void)workingClip;
    (void)freeFlagSlots;
    return result;
#else
    if (!enabled() || vuCode == nullptr || codeSize < 8u || (state.pc & 7u) != 0u)
        return result;
    if (cycle >= cycleLimit)
        return result;

    Cache &storage = cache();
    static thread_local uint64_t s_useClock = 0u;
    const auto resolve = [&](uint32_t pc, uint32_t limit) -> Entry *
    {
        const bool full = limit >= kMaxBlock;
        Entry *found = full ? findEntry(storage, vuCode, pc) : findPrefix(storage, vuCode, pc);
        const auto same = [&](const Entry &way)
        {
            return way.occupied && way.vuCode == vuCode && way.pc == pc && way.codeSize == codeSize &&
                   way.dataSize == dataSize && (full || way.cap == limit);
        };
        ++s_useClock;
        const uint64_t useClock = s_useClock;
        Entry *const ways = found;
        const uint32_t wayCount = full ? kWays : kPrefixWays;
        for (uint32_t w = 0u; w < wayCount; ++w)
        {
            if (same(ways[w]) && ways[w].generation == codeGeneration)
            {
                ways[w].lastUse = useClock;
                if (full)
                    noteCacheEvent(0u);
                return &ways[w];
            }
        }
        // A new code generation usually means another program was uploaded
        // elsewhere in VU memory: a way whose own pairs are the code here now
        // is still good.
        for (uint32_t w = 0u; w < wayCount; ++w)
        {
            Entry &way = ways[w];
            if (same(way) && way.fn != nullptr && way.codeHash == hashPairs(vuCode, codeSize, pc, way.pairs))
            {
                way.generation = codeGeneration;
                way.idleEdge = {};
                way.altEdge = {};
                way.kickEdge = {};
                way.lastUse = useClock;
                ++g_entryChanges;
                if (full)
                    noteCacheEvent(1u);
                return &way;
            }
        }
        // Rebuild into an empty way, else the least recently used one. Edges
        // and chains that pointed at the old block see a new fn.
        for (uint32_t w = 0u; w < wayCount; ++w)
        {
            if (!ways[w].occupied)
            {
                found = &ways[w];
                break;
            }
            if (ways[w].lastUse < found->lastUse)
                found = &ways[w];
        }
        if (full)
            noteCacheEvent(2u);

        if (t_cacheStats.on)
        {
            CacheStats &st = t_cacheStats;
            ++(full ? st.full : st.prefix);
            if (found->occupied && full)
                ++st.evicted;
            if (found->occupied && !full)
                ++(found->cap != limit ? st.prefixCap : st.prefixCode);
            st.report();
        }
        Inst insts[kMaxBlock]{};
        uint32_t count = 0u;
        Assembler as;
        BlockMeta meta;
        Entry::Fn fn = nullptr;
        uint32_t reject = kVuRejectNone;
        if (buildBlock(vuCode, codeSize, pc, dataSize, insts, count, reject, limit))
        {
            t_exactFlagsCode = g_exactFlags && codeSize != 0x4000u;
            emitBlock(as, insts, count, meta, g_flagDce && !codeReadsStickyStatus(vuCode, codeSize));
            fn = publish(storage, as);
        }
        t_cacheStats.failed += fn == nullptr ? 1u : 0u;
        t_cacheStats.bytes += as.size();

        ++g_entryChanges;
        *found = {};
        found->occupied = true;
        found->generation = codeGeneration;
        found->vuCode = vuCode;
        found->pc = pc;
        found->codeSize = codeSize;
        found->dataSize = dataSize;
        found->fn = fn;
        found->failed = fn == nullptr;
        found->reject = reject;
        found->cap = limit;
        if (fn != nullptr)
        {
            found->instructions = meta.instructions;
            found->pairs = meta.pairs;
            found->codeHash = hashPairs(vuCode, codeSize, pc, meta.pairs);
            found->tailCount = meta.tailCount;
            found->delayVi = meta.delayVi;
            found->delayViReg = meta.delayViReg;
            found->clipCount = meta.clipCount;
            for (uint32_t i = 0u; i < meta.tailCount; ++i)
                found->tails[i] = meta.tails[i];
            for (uint32_t i = 0u; i < meta.clipCount; ++i)
                found->clips[i] = meta.clips[i];
            found->divIndex = meta.divIndex;
            found->qLatency = meta.qLatency;
            found->xgkickIndex = meta.xgkickIndex;
            found->branch = meta.branch;
            found->branchOp = meta.branchOp;
            found->branchTarget = meta.branchTarget;
            found->flagTailCount = meta.flagTailCount;
            for (uint32_t i = 0u; i < meta.flagTailCount; ++i)
                found->flagTails[i] = meta.flagTails[i];
            found->reads = buildReadProfile(insts, count);
            found->spec = buildSpecBlock(insts, count);
        }
        found->lastUse = s_useClock;
        return found;
    };
    Entry *entry = resolve(state.pc, kMaxBlock);
    if (pending.xgkickActive && entry->xgkickIndex > 0)
    {
        Entry *prefix = resolve(state.pc, static_cast<uint32_t>(entry->xgkickIndex));
        if (prefix->fn == nullptr || prefix->instructions == 0u ||
            prefix->instructions > static_cast<uint32_t>(entry->xgkickIndex))
        {
            result.reject = kVuRejectPending;
            return result;
        }
        entry = prefix;
    }

    if (entry->failed || entry->fn == nullptr || entry->instructions == 0u)
    {
        result.reject = entry->reject;
        return result;
    }
    if (cycleLimit - cycle < entry->instructions)
    {
        result.reject = kVuRejectBudget;
        return result;
    }
    if (entry->clipCount + entry->flagTailCount > freeFlagSlots)
    {
        result.reject = kVuRejectClipSlots;
        return result;
    }
    if (pending.branchBackupReg != 0u && (entry->reads.branchFirstReads & (1u << pending.branchBackupReg)) != 0u)
    {
        result.reject = kVuRejectPending;
        return result;
    }
    if (pending.xgkickActive && entry->reads.stores)
    {
        if (entry->reads.storeAt == 0u)
        {
            // The store is this run's first cycle, so every copy the run earns
            // happens after it. Keep it to one instruction: a later store has
            // to wait until the copies between them have landed.
            if (pending.syncXgkick == nullptr)
            {
                result.reject = kVuRejectPending;
                return result;
            }
            Entry *one = resolve(state.pc, 1u);
            if (one->fn == nullptr || one->instructions != 1u || !one->reads.stores)
            {
                result.reject = kVuRejectPending;
                return result;
            }
            entry = one;
        }
        else
        {
            Entry *prefix = resolve(state.pc, entry->reads.storeAt);
            if (prefix->fn == nullptr || prefix->instructions == 0u || prefix->instructions > entry->reads.storeAt)
            {
                result.reject = kVuRejectPending;
                return result;
            }
            entry = prefix;
        }
    }
    if (pending.storePending && entry->reads.lqAt != ReadProfile::kNever)
    {
        if (entry->reads.lqAt == 0u)
        {
            result.reject = kVuRejectPending;
            return result;
        }
        Entry *prefix = resolve(state.pc, entry->reads.lqAt);
        if (prefix->fn == nullptr || prefix->instructions == 0u || prefix->instructions > entry->reads.lqAt)
        {
            result.reject = kVuRejectPending;
            return result;
        }
        entry = prefix;
    }
    if (pending.xgkickActive && pending.storePending)
    {
        result.reject = kVuRejectPending;
        return result;
    }
    if (pending.count != 0u || pending.storePending)
    {
        if (conflictsWithPending(entry->reads, pending))
        {
            result.reject = kVuRejectPending;
            return result;
        }
        if (pending.commit)
            pending.commit(pending.commitContext);
        if (pending.commitFlags)
            pending.commitFlags(pending.commitContext, entry->instructions);
    }

    // The block may chain into the next one only if nothing the interpreter
    // still holds can land after this point. PATH1 may be copying VU memory;
    // a later block that stores has to go back to the interpreter first.
    bool chain = chainingEnabled() && !pending.storePending;
    bool xgkickActive = pending.xgkickActive;
    for (uint32_t i = 0u; chain && i < pending.count; ++i)
    {
        const VuPendingWrite &write = pending.writes[i];
        // An in-flight DIV is landed by pending.commit before the block runs
        // (nothing reads it earlier, see conflictsWithPending), so it no
        // longer has to keep the chain short. Kri's per-vertex loops always
        // enter with the previous vertex's DIV in flight.
        if ((write.kind == VuPendingKind::Q && !pending.commit) ||
            ((write.kind == VuPendingKind::Flags || write.kind == VuPendingKind::Clip) && write.remaining > entry->instructions))
            chain = false;
    }

    VuFlagSlot flagSlots[kMaxBlock];
    bool kickedNow = false;
    const auto execute = [&](Entry *block, uint32_t clip)
    {
        for (uint32_t i = 0u; i < block->tailCount; ++i)
            result.tails[i] = block->tails[i];
        for (uint32_t i = 0u; i < block->clipCount; ++i)
            result.clips[i] = block->clips[i];
        VuNativeIo io;
        io.vuData = vuData;
        io.tails = result.tails;
        io.clips = result.clips;
        io.flags = flagSlots;
        io.dataSize = dataSize;
        io.workingClip = clip;
        block->fn(&state, &io);
        noteSpecBlock(*block);
        result.divPending = false;
        if (block->divIndex >= 0 && static_cast<uint32_t>(block->divIndex) + block->qLatency >= block->instructions)
        {
            result.divPending = true;
            result.divValue = io.divValue;
            result.divStatus = io.divStatus;
            result.divRemaining = static_cast<uint32_t>(block->divIndex) + block->qLatency - block->instructions;
        }
        result.flagTailCount = block->flagTailCount;
        for (uint32_t i = 0u; i < block->flagTailCount; ++i)
        {
            result.flagTails[i] = flagSlots[block->flagTails[i]];
            result.flagTails[i].index = block->flagTails[i];
        }

        uint32_t next = state.pc + block->pairs * 8u;
        if (next >= codeSize)
            next = 0u;
        if (block->branch)
        {
            const uint8_t op = block->branchOp;
            if (op == 0x24u || op == 0x25u)
                next = (static_cast<uint32_t>(static_cast<uint16_t>(io.branchVi)) * 8u) & (codeSize - 1u);
            else if (!isConditionalBranch(op) || io.branchTaken != 0u)
                next = block->branchTarget;
        }
        state.pc = next;
        result.tailCount = block->tailCount;
        result.delayVi = block->delayVi;
        result.delayViReg = block->delayViReg;
        result.delayViOld = io.savedVi;
        result.clipCount = block->clipCount;
        result.workingClip = io.workingClip;
        if (block->xgkickIndex >= 0)
        {
            result.xgkickAddr = io.xgkickAddr;
            result.xgkickIndex = static_cast<uint32_t>(block->xgkickIndex);
            kickedNow = true;
        }
    };

    if (xgkickActive && entry->xgkickIndex == 0)
    {
        result.reject = kVuRejectPending;
        return result;
    }
    VuMxcsr mxcsr;
    const auto sendKick = [&](uint32_t cycles)
    {
        if (!pending.kicked || pending.storePending)
            return false;
        mxcsr.suspend();
        const bool sent = pending.kicked(pending.kickContext, cycles, result.xgkickAddr, result.xgkickIndex);
        mxcsr.resume();
        return sent;
    };
    execute(entry, workingClip);
    if (kickedNow)
    {
        result.xgkick = true;
        xgkickActive = !sendKick(entry->instructions);
        kickedNow = false;
    }
    uint32_t total = entry->instructions;
    uint32_t lastStart = 0u;
    uint32_t lastLength = entry->instructions;
    Entry *ran = entry;

    while (chain)
    {
        Entry *next = nullptr;
        uint32_t stall = 0u;
        bool syncStore = false;
        // Carried clips, flags, and Q from earlier blocks change the wait.
        // A hit is only the tails this block itself produced. A Q still in
        // flight is fine when it is this block's own DIV, since its remaining
        // latency is then fixed by the block.
        const bool ownDiv = ran->divIndex >= 0 &&
                            static_cast<uint32_t>(ran->divIndex) + ran->qLatency >= ran->instructions;
        const bool standard = result.tailCount == ran->tailCount &&
                              result.clipCount == ran->clipCount &&
                              result.flagTailCount == ran->flagTailCount &&
                              result.divPending == ownDiv &&
                              (!ownDiv || result.divRemaining ==
                                              static_cast<uint32_t>(ran->divIndex) + ran->qLatency - ran->instructions) &&
                              result.delayVi == ran->delayVi;
        Entry::FastEdge *edge = xgkickActive ? &ran->kickEdge : idleEdgeTo(ran, state.pc);
        const bool fast = edge->valid && standard && state.pc == edge->pc &&
                          edge->next->occupied && edge->next->fn == edge->fn &&
                          edge->next->instructions == edge->instructions &&
                          edge->next->generation == edge->generation &&
                          edge->next->pc == state.pc &&
                          cycleLimit - cycle - total >= edge->stall + edge->instructions &&
                          freeFlagSlots >= edge->slotNeed;
        if (fast)
        {
            next = edge->next;
            stall = edge->stall;
        }
        else
        {
        next = resolve(state.pc, kMaxBlock);
        const auto stopChain = [&](uint32_t why)
        {
            noteChainStop(why);
            return true;
        };
        if (next->failed || next->fn == nullptr || next->instructions == 0u)
        {
            if (stopChain(1u))
                break;
        }
        // The previous block's results still in flight, as the interpreter
        // would have queued them. Q is included so a DIV can ride through
        // blocks that do not read it.
        VuPendingWrite tails[8u + 8u + 3u + 1u];
        uint32_t tailCount = 0u;
        bool late = false;
        for (uint32_t i = 0u; i < result.tailCount; ++i)
        {
            const VuTailWrite &write = result.tails[i];
            const uint32_t remaining = write.index + 4u - lastLength;
            if (remaining != 0u)
                tails[tailCount++] = {VuPendingKind::Vf, static_cast<uint8_t>(write.reg), static_cast<uint8_t>(write.lanes), remaining};
        }
        for (uint32_t i = 0u; i < result.clipCount; ++i)
        {
            const uint32_t index = result.clips[i].index;
            const uint32_t remaining = (index & 0x80000000u) != 0u
                                           ? (index & 0x7fffffffu)
                                           : (index + 4u > lastLength ? index + 4u - lastLength : 0u);
            if (remaining != 0u)
                tails[tailCount++] = {VuPendingKind::Clip, 0u, 0u, remaining};
        }
        for (uint32_t i = 0u; i < result.flagTailCount; ++i)
        {
            const uint32_t index = result.flagTails[i].index;
            const uint32_t remaining = (index & 0x80000000u) != 0u
                                           ? (index & 0x7fffffffu)
                                           : (index + 4u > lastLength ? index + 4u - lastLength : 0u);
            if (remaining != 0u)
                tails[tailCount++] = {VuPendingKind::Flags, 0u, 0u, remaining};
        }
        if (result.divPending && result.divRemaining != 0u)
            tails[tailCount++] = {VuPendingKind::Q, 0u, 0u, result.divRemaining};
        VuPendingState carried;
        carried.writes = tails;
        carried.count = tailCount;
        // The next packet starts with XGKICK while PATH1 is still copying the
        // last one. Waiting the copy out here is the same delay the interpreter
        // would insert, without rebuilding the pipeline around it.
        const int kickIndex = next->xgkickIndex;
        const bool kickStarts = xgkickActive && kickIndex == 0;
        if (xgkickActive && kickIndex > 0)
        {
            Entry *prefix = resolve(state.pc, static_cast<uint32_t>(kickIndex));
            if (prefix->fn != nullptr && prefix->instructions > 0u &&
                prefix->instructions <= static_cast<uint32_t>(kickIndex))
                next = prefix;
            else if (stopChain(4u))
                break;
        }
        // A read in the middle of the block cannot be stalled up front without
        // delaying the instructions before it. Run only the prefix; the read
        // then opens the following block.
        const uint32_t liveLength = next->instructions;
        const uint32_t hazardAt = earliestEarlyRead(next->reads, carried, true);
        if (hazardAt > 0u && hazardAt != ReadProfile::kNever && hazardAt < liveLength)
        {
            // resolve() for a second limit reuses this PC's one prefix slot.
            // A length check after that call has to use the length saved above,
            // because `next` and `prefix` are then the same entry.
            Entry *prefix = resolve(state.pc, hazardAt);
            if (prefix->fn != nullptr && prefix->instructions > 0u &&
                prefix->instructions <= hazardAt && prefix->instructions < liveLength)
                next = prefix;
            else if (prefix == next && prefix->fn == nullptr)
            {
                if (stopChain(1u))
                    break;
            }
        }
        // PATH1 is still copying. Instructions before a store stay here. The
        // store itself is one instruction, run only after copies for the
        // cycles before it have been drained.
        const uint32_t storeAt = next->reads.storeAt;
        const bool stores = next->reads.stores;
        if (xgkickActive && stores && storeAt != 0u &&
            storeAt != ReadProfile::kNever && storeAt < next->instructions)
        {
            Entry *prefix = resolve(state.pc, storeAt);
            if (prefix->fn != nullptr && prefix->instructions > 0u &&
                prefix->instructions <= storeAt)
                next = prefix;
        }
        if (xgkickActive && storeAt == 0u && pending.syncXgkick != nullptr)
        {
            Entry *one = resolve(state.pc, 1u);
            if (one->fn != nullptr && one->instructions == 1u && one->reads.stores)
            {
                next = one;
                syncStore = true;
            }
            // A single-instruction store could not be built. If the kick has
            // already finished reading VU memory, the block below can run.
            // Otherwise the stop after the stall check returns to the interpreter.
        }
        if (cycleLimit - cycle - total < next->instructions)
        {
            if (stopChain(2u))
                break;
        }
        if (next->clipCount + next->flagTailCount > freeFlagSlots)
        {
            if (stopChain(3u))
                break;
        }
        if (result.delayVi && (next->reads.branchFirstReads & (1u << result.delayViReg)) != 0u)
        {
            if (stopChain(5u))
                break;
        }
        stall = stallForOpeningRead(next->reads, carried, next->instructions);
        if (stall == UINT32_MAX)
        {
            uint32_t wait = openingStall(next->reads, carried);
            VuPendingWrite adjusted[8u + 8u + 3u + 1u];
            VuPendingState shifted;
            shifted.writes = adjusted;
            shifted.count = tailCount;
            const bool haveWait = wait != UINT32_MAX;
            if (haveWait)
            {
                for (uint32_t i = 0u; i < tailCount; ++i)
                {
                    adjusted[i] = tails[i];
                    adjusted[i].remaining = tails[i].remaining > wait ? tails[i].remaining - wait : 0u;
                }
            }
            // Cut at the first read that is still early and try again on that
            // shorter block. Waiting the whole block would also delay a store
            // or kick that sits in front of the read.
            for (uint32_t attempt = 0u; attempt < 8u && stall == UINT32_MAX && haveWait; ++attempt)
            {
                const uint32_t oldLength = next->instructions;
                uint32_t cut = earliestEarlyRead(next->reads, shifted, true);
                // An unlocked value read early has to land after the block:
                // cut there, so the prefix still reads the old value.
                const uint32_t land = unlockedLand(next->reads, shifted, 0u);
                if (land != 0u && land < oldLength && (cut == ReadProfile::kNever || land < cut))
                    cut = land;
                if (cut == ReadProfile::kNever || cut >= oldLength)
                {
                    stall = wait;
                    break;
                }
                if (cut == 0u)
                    break;
                // A second limit at this PC reuses one prefix slot. Keep the
                // block we already have if that shorter one cannot be built.
                const Entry saved = *next;
                Entry *prefix = resolve(state.pc, cut);
                const bool good = prefix->fn != nullptr && prefix->instructions > 0u &&
                                  prefix->instructions <= cut && prefix->instructions < oldLength;
                if (!good && prefix == next)
                    *next = saved;
                if (!good)
                    break;
                next = prefix;
                stall = stallForOpeningRead(next->reads, shifted, next->instructions);
                if (stall != UINT32_MAX)
                    stall += wait;
            }
            if (stall == UINT32_MAX)
            {
                if (stopChain(7u))
                    break;
            }
        }
        if (xgkickActive && (kickStarts || (next->reads.stores && !syncStore)))
        {
            // Credit only the cycles already executed. That drains VU reads
            // whose transfer time has passed and submits the GIF if the packet
            // is complete. The cycles PATH1 still needs are waited out here:
            // returning to the interpreter for each kick rebuilds the pipeline
            // state, and that rebuild is most of a character draw.
            const uint32_t kickAt = result.xgkick ? result.xgkickIndex : 0xFFFFFFFFu;
            bool copying = pending.syncXgkick == nullptr;
            uint32_t waited = 0u;
            if (!copying)
            {
                mxcsr.suspend();
                uint32_t left = pending.syncXgkick(pending.kickContext, total, result.xgkickAddr, kickAt);
                uint32_t unchanged = 0u;
                while (left != 0u)
                {
                    const uint64_t room = cycleLimit > cycle + total + waited ? cycleLimit - cycle - total - waited : 0u;
                    if (left > room)
                        break;
                    const uint32_t after = pending.syncXgkick(pending.kickContext, total + waited + left, result.xgkickAddr, kickAt);
                    waited += left;
                    // A newly parsed GIF tag can grow the remainder. The same
                    // remainder after paying it means the copy is not moving.
                    if (after == left)
                    {
                        if (++unchanged >= 4u)
                            break;
                    }
                    else
                        unchanged = 0u;
                    left = after;
                }
                copying = left != 0u;
                mxcsr.resume();
            }
            if (!copying)
            {
                stall += waited;
                xgkickActive = false;
            }
            else if (waited != 0u)
            {
                // The copy could not finish inside the budget. The cycles
                // already credited still happened.
                total += waited;
                if (result.divPending)
                {
                    if (result.divRemaining > waited)
                        result.divRemaining -= waited;
                    else
                    {
                        state.q = result.divValue;
                        const uint32_t currentDi = result.divStatus & 0x30u;
                        state.status = (state.status & 0xFCFu) | currentDi | (currentDi << 6);
                        result.divPending = false;
                    }
                }
                if (stopChain(4u))
                    break;
            }
            else if (stopChain(4u))
                break;
        }
        if (cycleLimit - cycle - total < stall + next->instructions)
        {
            if (stopChain(2u))
                break;
        }
        if (stall != 0u)
        {
            for (uint32_t i = 0u; i < tailCount; ++i)
                tails[i].remaining = tails[i].remaining > stall ? tails[i].remaining - stall : 0u;
        }
        const bool blindFlags = next->reads.flagEvent == ReadProfile::kNever;
        const bool blindClip = next->reads.clipRead == ReadProfile::kNever && next->clipCount == 0u;
        uint32_t carryFlags = 0u;
        uint32_t carryClips = 0u;
        for (uint32_t i = 0u; i < tailCount && !late; ++i)
        {
            const VuPendingWrite &write = tails[i];
            if (write.remaining <= next->instructions)
                continue;
            if (write.kind == VuPendingKind::Flags)
            {
                if (blindFlags)
                    ++carryFlags;
                else
                    late = true;
            }
            else if (write.kind == VuPendingKind::Clip)
            {
                if (blindClip)
                    ++carryClips;
                else
                    late = true;
            }
        }
        if (carryFlags + next->flagTailCount > 3u || carryClips + next->clipCount > 8u)
            late = true;
        if (carryFlags + carryClips + next->flagTailCount + next->clipCount > freeFlagSlots)
        {
            if (stopChain(3u))
                break;
        }
        if (late)
        {
            if (stopChain(8u))
                break;
        }
        if (conflictsWithPending(next->reads, carried))
        {
            if (stopChain(9u))
                break;
        }
        if (standard && !syncStore && next->fn != nullptr)
        {
            Entry::FastEdge *pick = &ran->kickEdge;
            if (!xgkickActive)
            {
                // Keep both successors: a new one pushes the old one to alt.
                pick = &ran->idleEdge;
                if (ran->idleEdge.valid && ran->idleEdge.pc != next->pc)
                {
                    if (ran->altEdge.valid && ran->altEdge.pc == next->pc)
                        pick = &ran->altEdge;
                    else
                        ran->altEdge = ran->idleEdge;
                }
            }
            Entry::FastEdge &slot = *pick;
            slot.next = next;
            slot.fn = next->fn;
            slot.generation = next->generation;
            slot.pc = next->pc;
            slot.instructions = next->instructions;
            slot.stall = stall;
            slot.slotNeed = carryFlags + carryClips + next->flagTailCount + next->clipCount;
            slot.valid = true;
        }
        }
        if (spinPlainChain(state, result, flagSlots, next, stall, xgkickActive, syncStore, codeSize, dataSize, vuData,
                           cycle, cycleLimit, freeFlagSlots, total, lastStart, lastLength, ran, chain))
            continue;
        if (chainStatsEnabled())
        {
            static uint64_t slow = 0u;
            static uint64_t why[6]{};
            ++slow;
            if (xgkickActive) ++why[0];
            if (syncStore) ++why[1];
            if (next && next->divIndex >= 0) ++why[2];
            if (result.divPending) ++why[3];
            if ((next && next->clipCount != 0u) || result.clipCount != 0u) ++why[4];
            if ((next && next->delayVi) || result.delayVi) ++why[5];
            if ((slow % 20000000u) == 0u)
                std::fprintf(stderr, "[vu1:slowlink] %llu kick %.1f%% store %.1f%% div %.1f%% divPending %.1f%% clip %.1f%% delayVi %.1f%%\n",
                             static_cast<unsigned long long>(slow), 100.0 * why[0] / slow, 100.0 * why[1] / slow,
                             100.0 * why[2] / slow, 100.0 * why[3] / slow, 100.0 * why[4] / slow, 100.0 * why[5] / slow);
        }
        if (g_chainStats)
            noteLink(ran, next, false);
        noteChainStop(0u);
        total += stall;

        for (uint32_t i = 0u; i < result.tailCount; ++i)
        {
            const VuTailWrite &write = result.tails[i];
            for (uint32_t bits = write.lanes & 0xFu; bits != 0u; bits &= bits - 1u)
            {
                const uint32_t component = componentOfLane(bits);
                state.vf[write.reg][component] = write.value[component];
            }
        }
        VuClipTail keptClips[8]{};
        uint32_t keptClipRem[8]{};
        uint32_t keptClipCount = 0u;
        for (uint32_t i = 0u; i < result.clipCount; ++i)
        {
            const uint32_t index = result.clips[i].index;
            uint32_t rem = (index & 0x80000000u) != 0u
                               ? (index & 0x7fffffffu)
                               : (index + 4u > lastLength ? index + 4u - lastLength : 0u);
            rem = rem > stall ? rem - stall : 0u;
            if (rem >= next->instructions && rem != 0u) // lands at or after the block's end
            {
                keptClips[keptClipCount] = result.clips[i];
                keptClipRem[keptClipCount] = rem - next->instructions;
                ++keptClipCount;
                continue;
            }
            state.clip = result.clips[i].working;
        }
        VuFlagSlot keptFlags[3]{};
        uint32_t keptFlagRem[3]{};
        uint32_t keptFlagCount = 0u;
        for (uint32_t i = 0u; i < result.flagTailCount; ++i)
        {
            const VuFlagSlot &flags = result.flagTails[i];
            const uint32_t index = flags.index;
            uint32_t rem = (index & 0x80000000u) != 0u
                               ? (index & 0x7fffffffu)
                               : (index + 4u > lastLength ? index + 4u - lastLength : 0u);
            rem = rem > stall ? rem - stall : 0u;
            if (rem >= next->instructions && rem != 0u) // lands at or after the block's end
            {
                keptFlags[keptFlagCount] = flags;
                keptFlagRem[keptFlagCount] = rem - next->instructions;
                ++keptFlagCount;
                continue;
            }
            const uint32_t current = flags.status & 0xFu;
            state.mac = flags.mac;
            state.status = (state.status & 0xFF0u) | current | ((current | flags.sticky) << 6);
        }
        uint32_t divLeft = 0u;
        if (result.divPending)
        {
            divLeft = result.divRemaining > stall ? result.divRemaining - stall : 0u;
            // Lands during this block. Nothing in the block reads Q before then,
            // or the stall above already waited the read out.
            if (divLeft < next->instructions || divLeft == 0u)
            {
                state.q = result.divValue;
                const uint32_t currentDi = result.divStatus & 0x30u;
                state.status = (state.status & 0xFCFu) | currentDi | (currentDi << 6);
                result.divPending = false;
            }
        }
        const float keptDivValue = result.divValue;
        const uint32_t keptDivStatus = result.divStatus;
        const bool keepDiv = result.divPending && divLeft >= next->instructions && divLeft != 0u;
        state.vf[0][0] = 0.0f;
        state.vf[0][1] = 0.0f;
        state.vf[0][2] = 0.0f;
        state.vf[0][3] = 1.0f;
        state.vi[0] = 0;

        if (syncStore)
        {
            const uint32_t kickAt = result.xgkick ? result.xgkickIndex : 0xFFFFFFFFu;
            mxcsr.suspend();
            const bool stillCopying = pending.syncXgkick(pending.kickContext, total, result.xgkickAddr, kickAt);
            mxcsr.resume();
            if (!stillCopying)
                xgkickActive = false;
        }
        execute(next, result.workingClip);
        if (kickedNow)
        {
            result.xgkick = true;
            result.xgkickIndex += total;
            xgkickActive = !sendKick(total + next->instructions);
            kickedNow = false;
        }
        for (uint32_t i = 0u; i < keptFlagCount && result.flagTailCount < 3u; ++i)
        {
            VuFlagSlot slot = keptFlags[i];
            slot.index = 0x80000000u | keptFlagRem[i];
            result.flagTails[result.flagTailCount++] = slot;
        }
        for (uint32_t i = 0u; i < keptClipCount && result.clipCount < 8u; ++i)
        {
            VuClipTail slot = keptClips[i];
            slot.index = 0x80000000u | keptClipRem[i];
            result.clips[result.clipCount++] = slot;
        }
        if (keepDiv && !result.divPending)
        {
            result.divPending = true;
            result.divValue = keptDivValue;
            result.divStatus = keptDivStatus;
            result.divRemaining = divLeft - next->instructions;
        }
        lastStart = total;
        lastLength = next->instructions;
        total += next->instructions;
        ran = next;
    }

    // Tail indices are relative to the start of the whole run.
    for (uint32_t i = 0u; i < result.tailCount; ++i)
        result.tails[i].index += lastStart;
    for (uint32_t i = 0u; i < result.clipCount; ++i)
    {
        if ((result.clips[i].index & 0x80000000u) != 0u)
            result.clips[i].index = (result.clips[i].index & 0x7fffffffu) + total - 4u;
        else
            result.clips[i].index += lastStart;
    }
    for (uint32_t i = 0u; i < result.flagTailCount; ++i)
    {
        if ((result.flagTails[i].index & 0x80000000u) != 0u)
            result.flagTails[i].index = (result.flagTails[i].index & 0x7fffffffu) + total - 4u;
        else
            result.flagTails[i].index += lastStart;
    }
    result.ran = true;
    result.instructions = total;
    return result;
#endif
}
