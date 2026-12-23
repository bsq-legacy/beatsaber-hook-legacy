// Standalone Android ARM64 test, no game or mod loader required.
// aarch64-linux-android24-clang++ -O2 -std=c++20 tests/arm64-relocation.cpp \
//     shared/inline-hook/And64InlineHook.cpp -static-libstdc++ -llog -o relocation-test
#include "../shared/inline-hook/And64InlineHook.hpp"
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <sys/mman.h>

#define CHECK(expr) do { if (!(expr)) { std::printf("FAIL line %d: %s\n", __LINE__, #expr); return 1; } } while (0)

using Function = uint32_t (*)();
static Function firstOrig, secondOrig;
static uint32_t first() { return firstOrig() * 2; }
static uint32_t second() { return secondOrig() + 3; }

int main() {
    constexpr uint32_t nop = 0xd503201f;
    constexpr uint32_t ret = 0xd65f03c0;
    constexpr size_t size = 5 * 1024 * 1024;
    auto* memory = static_cast<uint32_t*>(mmap(nullptr, size, PROT_READ | PROT_WRITE | PROT_EXEC,
                                                MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    CHECK(memory != MAP_FAILED);
    auto* pc = memory + 0x40000;
    auto* far = memory + 0x100000;
    // The hook flushes what it writes; code written by this test needs the same.
    auto flush = [](uint32_t* code) {
        __builtin___clear_cache(reinterpret_cast<char*>(code), reinterpret_cast<char*>(code + 8));
    };
    auto install = [](uint32_t* target, void* replacement, uint32_t* backup) {
        return A64HookFunctionV(target, replacement, backup, 256) == backup;
    };

    // A previously installed hook embeds a 64-bit address after LDR X17 / BR X17.
    // Its low word may look like a backwards (or forwards) Q-register load.
    constexpr uintptr_t addresses[] = {0x719cc33c00, 0x719c96028c, 0x719c7fffe0};
    for (int pad = 0; pad <= 1; ++pad) {
        auto* target = pc + pad;
        for (auto address : addresses) {
            target[0] = nop;
            target[pad] = 0x58000051;
            target[pad + 1] = 0xd61f0220;
            std::memcpy(target + pad + 2, &address, sizeof(address));
            for (int offset = 0; offset <= 1; ++offset) {
                auto* saved = far + offset;
                CHECK(install(target, reinterpret_cast<void*>(first), saved));
                CHECK(saved[offset] == 0x58000051 && saved[offset + 1] == 0xd61f0220);
                CHECK(std::memcmp(saved + offset + 2, &address, sizeof(address)) == 0);
                CHECK(install(saved, reinterpret_cast<void*>(second), target));
            }
        }

        // Execute both hooks and the relocated original, with and without entry padding.
        target[0] = 0x528000e0; // mov w0, #7
        for (int i = 1; i < 5; ++i) target[i] = nop;
        target[5] = ret;
        flush(target);
        auto* previous = far + 128;
        CHECK(install(target, reinterpret_cast<void*>(first), previous));
        firstOrig = reinterpret_cast<Function>(previous);
        CHECK(install(target, reinterpret_cast<void*>(second), far));
        secondOrig = reinterpret_cast<Function>(far);
        CHECK(reinterpret_cast<Function>(target)() == 17);
    }

    // The same words really are instructions in an ordinary prologue.
    struct Literal { uint32_t word; int displacement; int bytes; };
    constexpr Literal literals[] = {
        {0x9cc33c00, -0x79880, 16}, {0x9c96028c, -0xd3fb0, 16},
        {0x9c800000, -0x100000, 16}, {0x9c7fffe0, 0xffffc, 16},
        {0x18ffffc0, -8, 4}, {0x58ffffc0, -8, 8}, {0x98ffffc0, -8, 4},
        {0x1cffffc0, -8, 4}, {0x5cffffc0, -8, 8}
    };
    for (auto test : literals) {
        auto* data = pc + test.displacement / 4;
        std::memset(data, 0x5a, test.bytes);
        pc[0] = test.word;
        pc[1] = ret;
        pc[2] = pc[3] = nop;
        auto* saved = far + 2; // saved + 2 is 16-byte aligned
        CHECK(install(pc, reinterpret_cast<void*>(first), saved));
        CHECK(saved[0] == ((test.word & 0xff00001f) | 0x40));
        CHECK(saved[1] == 0x14000001u + test.bytes / 4);
        CHECK(std::memcmp(saved + 2, data, test.bytes) == 0);
    }

    // INSTALL_HOOK_ORIG hooks another mod's trampoline. ADRP was relocated there as
    // LDR X0, #8 / B #12 / 64-bit address, and that address must stay data as well.
    {
        constexpr uint32_t page_low = 0x9c800000; // also LDR Q0, #-0x100000
        const auto pc_low = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(pc)) & ~0xfffu;
        const uint32_t pages = (page_low - pc_low) >> 12;
        pc[0] = 0x90000000 | ((pages & 3) << 29) | (((pages >> 2) & 0x3ffff) << 5)
              | ((pages & 0x80000) << 4); // adrp x0, page
        pc[1] = 0xd34cfc00; // lsr x0, x0, #12
        pc[2] = ret;
        pc[3] = pc[4] = nop;
        flush(pc);
        const uint32_t expected = reinterpret_cast<Function>(pc)();
        auto* firstSaved = memory + 0x100; // nothing is mapped 1 MiB below this
        auto* secondSaved = memory + 0x200;
        CHECK(install(pc, reinterpret_cast<void*>(first), firstSaved));
        firstOrig = reinterpret_cast<Function>(firstSaved);
        CHECK(firstSaved[2] == page_low);
        CHECK(install(firstSaved, reinterpret_cast<void*>(second), secondSaved));
        secondOrig = reinterpret_cast<Function>(secondSaved);
        CHECK(secondSaved[2] == page_low);
        CHECK(reinterpret_cast<Function>(pc)() == (expected + 3) * 2);
    }

    // Words after an unconditional branch are relocated only if a branch reaches them.
    pc[0] = 0x34000060; // cbz w0, pc + 12
    pc[1] = ret;
    pc[2] = 0x9c800000; // literal data
    pc[3] = 0x10000040; // adr x0, pc + 20
    pc[4] = ret;
    flush(pc);
    CHECK(install(pc, reinterpret_cast<void*>(first), memory + 0x300));
    CHECK(memory[0x300 + 2] == 0x9c800000);
    CHECK(reinterpret_cast<uintptr_t (*)(int)>(memory + 0x300)(0) == reinterpret_cast<uintptr_t>(pc + 5));
    CHECK(reinterpret_cast<uintptr_t (*)(int)>(memory + 0x300)(7) == 7);

    // A BL relocated out of range becomes LDR X17 / ADR X30 / BR X17. Hooking that
    // trampoline can split it, and the jump back must then preserve X17.
    auto* distant = static_cast<uint32_t*>(mmap(reinterpret_cast<char*>(memory) + 0x40000000, 4096,
        PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    CHECK(distant != MAP_FAILED);
    const auto distance = reinterpret_cast<intptr_t>(distant) - reinterpret_cast<intptr_t>(pc);
    CHECK(distance > 0x10000000 || distance < -0x10000000);
    {
        pc[0] = 0xa9bf7bfd; // stp x29, x30, [sp, #-16]!
        pc[1] = pc[2] = nop;
        pc[3] = 0x94000005; // bl pc + 32
        pc[4] = 0xa8c17bfd; // ldp x29, x30, [sp], #16
        pc[5] = ret;
        pc[6] = pc[7] = nop;
        pc[8] = 0x528000e0; // mov w0, #7
        pc[9] = ret;
        flush(pc);
        flush(pc + 8);
        CHECK(install(pc, reinterpret_cast<void*>(first), distant));
        CHECK(distant[3] == 0x58000071); // ldr x17, #12
        firstOrig = reinterpret_cast<Function>(distant);
        CHECK(install(distant, reinterpret_cast<void*>(second), far)); // jumps back out of range
        secondOrig = reinterpret_cast<Function>(far);
        CHECK(reinterpret_cast<Function>(pc)() == (7 + 3) * 2);

        // 6.4.4 and older relocate an existing hook as LDR X17 / B / address / BR X17,
        // where the B needs the same care.
        const auto callee = reinterpret_cast<uintptr_t>(pc + 8);
        distant[0] = 0x58000051; // ldr x17, #8
        distant[1] = 0x14000003; // b #12
        std::memcpy(distant + 2, &callee, sizeof(callee));
        distant[4] = 0xd61f0220; // br x17
        flush(distant);
        CHECK(install(distant, reinterpret_cast<void*>(second), far));
        CHECK(reinterpret_cast<Function>(distant)() == 7 + 3);
    }

    // Backward references, from a trampoline that still reaches them and from one that does not.
    for (auto* saved : {pc + 0x40, distant + 0x100}) {
        auto imm19 = [](int words) { return (static_cast<uint32_t>(words) & 0x7ffff) << 5; };
        auto* before = pc - 0x40;
        before[0] = 0x528000e0; // mov w0, #7
        before[1] = ret;
        before[2] = 0x89abcdef;
        before[3] = 0x01234567;
        flush(before);
        auto run = [&](uint32_t ins, uint64_t argument) {
            pc[0] = 0xf100001f; // cmp x0, #0
            pc[1] = ins;
            pc[2] = ret;
            pc[3] = nop;
            flush(pc);
            if (!install(pc, reinterpret_cast<void*>(first), saved)) return ~uint64_t{0};
            return reinterpret_cast<uint64_t (*)(uint64_t)>(saved)(argument);
        };

        CHECK(run(0x54000000 | imm19(-0x41), 0) == 7); // b.eq
        CHECK(run(0x54000000 | imm19(-0x41), 2) == 2);
        CHECK(run(0xb4000000 | imm19(-0x41), 0) == 7); // cbz x0
        CHECK(run(0xb4000000 | imm19(-0x41), 2) == 2);
        CHECK(run(0x36000000 | (imm19(-0x41) & 0x7ffe0), 2) == 7); // tbz w0, #0
        CHECK(run(0x36000000 | (imm19(-0x41) & 0x7ffe0), 1) == 1);
        CHECK(run(0x18000000 | imm19(-0x3f), 0) == 0x89abcdef); // ldr w0
        CHECK(run(0x58000000 | imm19(-0x3f), 0) == 0x0123456789abcdef); // ldr x0
        CHECK(run(0x98000000 | imm19(-0x3f), 0) == 0xffffffff89abcdef); // ldrsw x0
        for (uint32_t low = 0; low < 4; ++low) // adr x0, before + low
            CHECK(run(0x10000000 | low << 29 | imm19(-0x41), 0) == reinterpret_cast<uintptr_t>(before) + low);
    }

    // A function starting on a page boundary must not need the following page.
    constexpr size_t page = 4096 / sizeof(uint32_t);
    auto* last = memory + size / sizeof(uint32_t) - 2 * page;
    CHECK(munmap(last + page, 4096) == 0);
    last[0] = 0x528000e0; // mov w0, #7
    last[1] = last[2] = last[3] = nop;
    last[4] = ret;
    flush(last);
    CHECK(install(last, reinterpret_cast<void*>(first), far));
    firstOrig = reinterpret_cast<Function>(far);
    CHECK(reinterpret_cast<Function>(last)() == 14);

    std::puts("ARM64 relocation passed");
    return 0;
}
