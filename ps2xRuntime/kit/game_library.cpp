// The fixed part of the game library (see runtime/ps2_game_library.h). It is
// linked without a C or C++ library, so what the compiler calls by itself is here.
#include "kuzo_game.h"

extern const Ps2GameEntry g_kuzoEntries[]; // written with the game's code
extern const uint32_t g_kuzoEntryCount;

Ps2GameHost g_host;

#define PS2_KIT_DEFINE(name) Ps2GuestFunction name;
namespace ps2_syscalls
{
    PS2_SYSCALL_LIST(PS2_KIT_DEFINE)
}
namespace ps2_stubs
{
    PS2_STUB_LIST(PS2_KIT_DEFINE)
}
#undef PS2_KIT_DEFINE

// Declared by the generated code where it needs it.
void ps2xVu0MacroFlags(R5900Context *ctx, __m128 result, uint32_t dest)
{
    g_host.vu0MacroFlags(ctx, &result, dest);
}

extern "C"
{
#if defined(_WIN32)
    int _fltused = 0;
#define PS2_KIT_EXPORT __declspec(dllexport)
#else
#define PS2_KIT_EXPORT __attribute__((visibility("default")))
#endif

    PS2_KIT_EXPORT const Ps2GameEntry *kuzoGameEntries(const Ps2GameHost *host, uint32_t *count)
    {
#define PS2_KIT_COUNT(name) +1u
        constexpr uint32_t syscallCount = 0u PS2_SYSCALL_LIST(PS2_KIT_COUNT);
        constexpr uint32_t stubCount = 0u PS2_STUB_LIST(PS2_KIT_COUNT);
#undef PS2_KIT_COUNT
        if (host->hostSize != sizeof(Ps2GameHost) || host->contextSize != sizeof(R5900Context) ||
            host->syscallCount != syscallCount || host->stubCount != stubCount)
            return nullptr;
        g_host = *host;
        const Ps2GuestFunction *next = host->syscalls;
#define PS2_KIT_SET(name) ps2_syscalls::name = *next++;
        PS2_SYSCALL_LIST(PS2_KIT_SET)
#undef PS2_KIT_SET
        next = host->stubs;
#define PS2_KIT_SET(name) ps2_stubs::name = *next++;
        PS2_STUB_LIST(PS2_KIT_SET)
#undef PS2_KIT_SET
        *count = g_kuzoEntryCount;
        return g_kuzoEntries;
    }

    void *memcpy(void *to, const void *from, size_t size)
    {
        unsigned char *d = static_cast<unsigned char *>(to);
        const unsigned char *s = static_cast<const unsigned char *>(from);
        __asm__ volatile("rep movsb" : "+D"(d), "+S"(s), "+c"(size) : : "memory");
        return to;
    }

    void *memset(void *to, int value, size_t size)
    {
        void *d = to;
        __asm__ volatile("rep stosb" : "+D"(d), "+c"(size) : "a"(value) : "memory");
        return to;
    }
}

#if defined(_WIN32)
// Touches each page of a large stack frame in order. The size is in rax; no
// register may change.
__asm__(".globl __chkstk\n"
        "__chkstk:\n"
        "  pushq %rcx\n"
        "  pushq %rax\n"
        "  leaq 24(%rsp), %rcx\n"
        "1:\n"
        "  cmpq $4096, %rax\n"
        "  jb 2f\n"
        "  subq $4096, %rcx\n"
        "  orb $0, (%rcx)\n"
        "  subq $4096, %rax\n"
        "  jmp 1b\n"
        "2:\n"
        "  subq %rax, %rcx\n"
        "  orb $0, (%rcx)\n"
        "  popq %rax\n"
        "  popq %rcx\n"
        "  ret\n");
#endif
