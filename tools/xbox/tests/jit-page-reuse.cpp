// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later

// How 64-bit guest code is translated (jit_page_reuse, jit_copy_free, jit_forward,
// jit_frame_pointer, jit_scalars, jit_host_flags, jit_fold_offsets): the same random programs, on memory
// partly missing from the page table, must leave the same registers and memory with and without each
// of them. Then how long a loop takes.
// Runs the production UWP Dynarmic library. Build like jit-prewarm.cpp.

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <memory>
#include <vector>
#include "common/logging.h"
#include "dynarmic/interface/A64/a64.h"
#include "dynarmic/interface/code_memory.h"
#include "dynarmic/interface/exclusive_monitor.h"
#include "jit-random-code.h"

// Standalone harness links the production UWP Dynarmic library. Fail assertions
// hard; it does not need the frontend logging service or a kernel instance.
void AssertFatalImpl() { std::abort(); }
void AssertFailSoftImpl() { std::abort(); }
void AssertFailedAt(const char* what) { std::cerr << what << std::endl; std::abort(); }
void UnreachableAt(const char* what) { std::cerr << what << std::endl; std::abort(); }
namespace Common::Log {
void FmtLogMessageImpl(Class, Level, const char*, unsigned, const char*,
                       fmt::string_view, const fmt::format_args&) {}
}

namespace {

constexpr std::uint64_t CodeBase = 0x1000000;
constexpr std::uint64_t DataBase = 0x100000;
constexpr std::size_t Pages = 16;
constexpr std::uint32_t AddressBits = 32;
constexpr std::size_t Entries = std::size_t{1} << (AddressBits - 12);
constexpr std::uint32_t Svc = 0xd4000001;

struct Memory {
    alignas(4096) std::array<std::uint8_t, Pages * 4096> bytes{};
};

struct Callbacks final : Dynarmic::A64::UserCallbacks {
    Dynarmic::A64::Jit* jit{};
    std::vector<std::uint32_t> code;
    std::unique_ptr<Memory> memory = std::make_unique<Memory>();
    std::uint64_t calls{};

    std::uint8_t* At(std::uint64_t vaddr, std::size_t size) {
        if (vaddr < DataBase || vaddr - DataBase + size > memory->bytes.size()) {
            std::cerr << "access outside at " << std::hex << vaddr << std::endl;
            std::abort();
        }
        ++calls;
        return memory->bytes.data() + (vaddr - DataBase);
    }
    std::optional<std::uint32_t> MemoryReadCode(std::uint64_t addr) override {
        if (addr >= CodeBase && (addr - CodeBase) / 4 < code.size() && !(addr & 3)) {
            return code[(addr - CodeBase) / 4];
        }
        return std::nullopt;
    }
    std::uint64_t MemoryRead(std::uint64_t vaddr, std::size_t size) override {
        std::uint64_t value = 0;
        std::memcpy(&value, At(vaddr, size), size);
        return value;
    }
    Dynarmic::A64::Vector MemoryRead128(std::uint64_t vaddr) override {
        Dynarmic::A64::Vector value;
        std::memcpy(value.data(), At(vaddr, 16), 16);
        return value;
    }
    void MemoryWrite(std::uint64_t vaddr, std::uint64_t value, std::size_t size) override {
        std::memcpy(At(vaddr, size), &value, size);
    }
    void MemoryWrite128(std::uint64_t vaddr, Dynarmic::A64::Vector value) override {
        std::memcpy(At(vaddr, 16), value.data(), 16);
    }
    void CallSVC(std::uint32_t) override { jit->HaltExecution(Dynarmic::HaltReason::UserDefined1); }
    void ExceptionRaised(std::uint64_t pc, Dynarmic::A64::Exception) override {
        std::cerr << "exception at " << std::hex << pc << ": " << code[(pc - CodeBase) / 4] << std::endl;
        std::abort();
    }
    void AddTicks(std::uint64_t) override {}
    std::uint64_t GetTicksRemaining() override { return 1000000000; }
    std::uint64_t GetCNTPCT() override { return 0; }
};

struct Way {
    const char* name;
    std::uint32_t reuse{};
    bool stores{true}, copy{}, forward{}, frame{true}, scalars{}, acquire{}, flags{}, fold{};
};

struct Core {
    Callbacks cb;
    Dynarmic::ExclusiveMonitor monitor{1};
    std::vector<void*> table = std::vector<void*>(2 * Entries, nullptr);
    std::unique_ptr<Dynarmic::A64::Jit> jit;

    Core(const Way& way, const std::vector<std::uint32_t>& code) {
        cb.code = code;
        Dynarmic::A64::UserConfig config{};
        config.callbacks = &cb;
        config.global_monitor = &monitor;
        config.code_cache_size = 64 * 1024 * 1024;
        // Production settings (arm_dynarmic_64.cpp).
        config.page_table = table.data();
        config.page_table_address_space_bits = AddressBits;
        config.page_table_pointer_mask = 0;
        config.page_table_marked_bit = std::nullopt;
        config.page_table_read_offset = std::int32_t(Entries * sizeof(void*));
        config.silently_mirror_page_table = false;
        config.absolute_offset_page_table = true;
        config.detect_misaligned_access_via_page_table = 16 | 32 | 64 | 128;
        config.only_detect_misalignment_via_page_table_on_page_boundary = true;
        config.page_table_exclusive_access = true;
        config.enable_cycle_counting = false;
        config.unsafe_optimizations = true;
        config.optimizations |= Dynarmic::OptimizationFlag::Unsafe_UnfuseFMA;
        config.page_table_reuse_bytes = way.reuse;
        config.page_table_reuse_stores = way.stores;
        config.copy_to_free_register = way.copy;
        config.forward_narrow_writes = way.forward;
        config.frame_pointer = way.frame;
        config.scalars_in_vector_registers = way.scalars;
        config.plain_ordered_loads = way.acquire;
        config.branch_on_host_flags = way.flags;
        config.fold_access_offsets = way.fold;
        jit = std::make_unique<Dynarmic::A64::Jit>(config);
        cb.jit = jit.get();
    }

    void Map(std::uint32_t loads, std::uint32_t stores) {
        for (std::size_t page = 0; page < Pages; ++page) {
            void* const entry = cb.memory->bytes.data() - DataBase;
            const std::size_t at = (DataBase >> 12) + page;
            table[at] = stores >> page & 1 ? entry : nullptr;
            table[Entries + at] = loads >> page & 1 ? entry : nullptr;
        }
    }
};

struct Start {
    std::array<std::uint64_t, 31> regs{};
    std::array<Dynarmic::A64::Vector, 32> vectors{};
    std::uint32_t flags{};
    std::uint32_t loads{}, stores{};
};

bool Same(const Core& a, const Core& b) {
    if (a.jit->GetRegisters() != b.jit->GetRegisters() || a.jit->GetVectors() != b.jit->GetVectors() ||
        a.jit->GetPstate() != b.jit->GetPstate() || a.jit->GetPC() != b.jit->GetPC() ||
        a.jit->GetSP() != b.jit->GetSP()) {
        return false;
    }
    return a.cb.memory->bytes == b.cb.memory->bytes;
}

void Report(const Core& expected, const Core& got) {
    for (std::size_t i = 0; i < 31; ++i) {
        if (expected.jit->GetRegister(i) != got.jit->GetRegister(i)) {
            std::cerr << std::hex << "X" << std::dec << i << std::hex << " " << expected.jit->GetRegister(i)
                      << " " << got.jit->GetRegister(i) << "\n";
        }
    }
    for (std::size_t i = 0; i < 32; ++i) {
        const auto a = expected.jit->GetVector(i);
        const auto b = got.jit->GetVector(i);
        if (a != b) {
            std::cerr << "V" << std::dec << i << std::hex << " " << a[1] << ":" << a[0] << " " << b[1]
                      << ":" << b[0] << "\n";
        }
    }
    std::cerr << "flags " << expected.jit->GetPstate() << " " << got.jit->GetPstate() << "\n";
    for (std::size_t i = 0; i < expected.cb.memory->bytes.size(); ++i) {
        if (expected.cb.memory->bytes[i] != got.cb.memory->bytes[i]) {
            std::cerr << "first byte of memory at " << DataBase + i << std::endl;
            break;
        }
    }
}

constexpr std::array Ways{
    Way{.name = "as before"},
    Way{.name = "page entries reused by loads", .reuse = 256, .stores = false},
    Way{.name = "page entries reused", .reuse = 256},
    Way{.name = "page entries reused within 2048 bytes", .reuse = 2048},
    Way{.name = "copies in free registers", .copy = true},
    Way{.name = "narrow writes forwarded", .forward = true},
    Way{.name = "no frame pointer", .frame = false},
    Way{.name = "floats in vector registers", .scalars = true},
    Way{.name = "plain load-acquires", .acquire = true},
    Way{.name = "as before, all", .reuse = 256, .copy = true, .forward = true, .frame = false},
    Way{.name = "branches on the host's flags", .frame = false, .flags = true},
    Way{.name = "offsets in the accesses", .reuse = 256, .fold = true},
    Way{.name = "offsets in the accesses within 2048 bytes", .reuse = 2048, .fold = true},
    Way{.name = "0.4.5.91, stores apart", .reuse = 256, .stores = false, .copy = true, .forward = true, .frame = false, .scalars = true, .acquire = true},
    Way{.name = "0.4.5.91", .reuse = 256, .copy = true, .forward = true, .frame = false, .scalars = true, .acquire = true},
    Way{.name = "0.4.5.91 and flags", .reuse = 256, .copy = true, .forward = true, .frame = false, .scalars = true, .acquire = true, .flags = true},
    Way{.name = "all", .reuse = 256, .copy = true, .forward = true, .frame = false, .scalars = true, .acquire = true, .flags = true, .fold = true},
};

void Compare(std::size_t programs, std::size_t inline_budget) {
    Dynarmic::SetInlineAccessBudget(inline_budget);
    RandomCode random{0x6A61647978 + inline_budget};
    std::vector<std::uint32_t> code;
    std::vector<std::size_t> starts;
    for (std::size_t i = 0; i < programs; ++i) {
        starts.push_back(code.size());
        const auto program = random.Program(4 + random.Pick(90), i % 2 != 0);
        code.insert(code.end(), program.begin(), program.end());
        code.push_back(Svc);
    }
    std::vector<std::unique_ptr<Core>> cores;
    for (const Way& way : Ways) {
        cores.push_back(std::make_unique<Core>(way, code));
    }
    for (std::size_t i = 0; i < programs; ++i) {
        // Each program twice, from other registers: the second time it is already translated.
        for (int round = 0; round < 2; ++round) {
            Start start;
            for (std::size_t r = 0; r < start.regs.size(); ++r) {
                start.regs[r] = std::uint64_t{random.Pick(0x10000)} << 48 ^ std::uint64_t{random.Pick(0x1000000)} << 24 ^
                                random.Pick(0x1000000);
            }
            for (std::size_t r = 20; r < 24; ++r) {
                // Around the middle, often next to the end of a page.
                const std::uint64_t page = DataBase + (6 + random.Pick(4)) * 0x1000;
                start.regs[r] = random.Pick(2) ? page + random.Pick(0x1000) : page - 128 + random.Pick(256);
                if (random.Pick(2)) {
                    start.regs[r] &= ~std::uint64_t{15};
                }
            }
            start.regs[24] = random.Pick(64);
            for (auto& vector : start.vectors) {
                for (auto& half : vector) {
                    // Two ordinary floats, now and then anything.
                    half = random.Pick(8) == 0
                               ? std::uint64_t{random.Pick(0xFFFFFFFF)} << 32 | random.Pick(0xFFFFFFFF)
                               : std::uint64_t{0x3F000000 + random.Pick(0x1800000)} << 32 | (0xBF000000 + random.Pick(0x1800000));
                }
            }
            start.flags = random.Pick(16) << 28;
            const bool mapped = random.Pick(3) == 0;
            start.loads = mapped ? 0xFFFF : random.Pick(0x10000);
            start.stores = mapped ? 0xFFFF : random.Pick(0x10000);
            Memory memory;
            std::uint32_t noise = random.Pick(0xFFFFFFFF);
            for (auto& byte : memory.bytes) {
                noise = noise * 1664525 + 1013904223;
                byte = std::uint8_t(noise >> 24);
            }
            for (std::size_t w = 0; w < cores.size(); ++w) {
                Core& core = *cores[w];
                *core.cb.memory = memory;
                core.Map(start.loads, start.stores);
                core.jit->SetRegisters(start.regs);
                core.jit->SetVectors(start.vectors);
                core.jit->SetPstate(start.flags);
                core.jit->SetSP(DataBase + 0x8000);
                core.jit->SetPC(CodeBase + starts[i] * 4);
                core.jit->Run();
                if (w != 0 && !Same(*cores[0], core)) {
                    std::cerr << "FAIL " << Ways[w].name << ", program " << i << ", round " << round << ":";
                    for (std::size_t at = starts[i]; code[at] != Svc; ++at) {
                        std::cerr << std::hex << " " << code[at];
                    }
                    std::cerr << "\n";
                    Report(*cores[0], core);
                    std::exit(1);
                }
            }
        }
    }
    std::cout << "PASS " << programs << " programs, " << (inline_budget ? "inline" : "through thunks")
              << "; calls out of the code:";
    for (std::size_t w = 0; w < cores.size(); ++w) {
        std::cout << " " << cores[w]->cb.calls;
    }
    std::cout << std::endl;
}

// An object's update, as compilers leave it: fields read, moved on and written back, a frame on the
// stack and a table looked up.
const std::vector<std::uint32_t> Loop{
    0xa9bd7bfd, // stp x29, x30, [sp, #-48]!
    0xa90167f3, // stp x19, x25, [sp, #16]
    0xf9400281, // ldr x1, [x20]
    0xb9400a82, // ldr w2, [x20, #8]
    0x2d420680, // ldp s0, s1, [x20, #16]
    0xbd401a82, // ldr s2, [x20, #24]
    0xf9401683, // ldr x3, [x20, #40]
    0x1e200803, // fmul s3, s0, s0
    0x1e210824, // fmul s4, s1, s1
    0x1e242863, // fadd s3, s3, s4
    0x2d401aa5, // ldp s5, s6, [x21]
    0x1e252800, // fadd s0, s0, s5
    0x1e262821, // fadd s1, s1, s6
    0x2d060680, // stp s0, s1, [x20, #48]
    0xbd003a83, // str s3, [x20, #56]
    0x39410284, // ldrb w4, [x20, #64]
    0x11000484, // add w4, w4, #1
    0x12001884, // and w4, w4, #0x7f
    0x39010284, // strb w4, [x20, #64]
    0x3dc006a7, // ldr q7, [x21, #16]
    0x3dc00aa8, // ldr q8, [x21, #32]
    0x4e28d4e7, // fadd v7.4s, v7.4s, v8.4s
    0x3d800ea7, // str q7, [x21, #48]
    0x0b040042, // add w2, w2, w4
    0xb9000a82, // str w2, [x20, #8]
    0x8b224c26, // add x6, x1, w2, uxtw #3
    0x927d10c6, // and x6, x6, #0xf8
    0xf8666ac7, // ldr x7, [x22, x6]
    0xca0300e7, // eor x7, x7, x3
    0xf8266ac7, // str x7, [x22, x6]
    0x79408688, // ldrh w8, [x20, #66]
    0x7100411f, // cmp w8, #16
    0x1a82b108, // csel w8, w8, w2, lt
    0xb9004a88, // str w8, [x20, #72]
    0xa94167f3, // ldp x19, x25, [sp, #16]
    0xa8c37bfd, // ldp x29, x30, [sp], #48
    0xd100075a, // sub x26, x26, #1
    0xb5000000 | (std::uint32_t(-37) & 0x7FFFF) << 5 | 26, // cbnz x26, the first
    Svc,
};

// The kind of loop games spend most in: a few floats of an object read, one computed from the other,
// limited and written back.
std::vector<std::uint32_t> Floats() {
    enum : std::uint32_t { Mul = 0x1E200800, Add = 0x1E202800, Sub = 0x1E203800 };
    std::vector<std::uint32_t> code{
        0x2D400680, // ldp s0, s1, [x20]
        0x2D410E82, // ldp s2, s3, [x20, #8]
    };
    const auto op = [&](std::uint32_t what, std::uint32_t d, std::uint32_t n, std::uint32_t m) {
        code.push_back(what | m << 16 | n << 5 | d);
    };
    op(Mul, 4, 0, 1);
    op(Mul, 5, 2, 3);
    op(Add, 4, 4, 5);
    op(Sub, 6, 0, 2);
    op(Mul, 6, 6, 4);
    op(Add, 7, 1, 6);
    op(Mul, 7, 7, 5);
    op(Sub, 8, 4, 7);
    op(Mul, 9, 8, 8);
    op(Add, 9, 9, 6);
    code.push_back(0x1E2A2120);      // fcmp s9, s10
    code.push_back(0x1E2AAD2B);      // fcsel s11, s9, s10, ge
    op(Mul, 12, 11, 4);
    op(Add, 12, 12, 8);
    code.push_back(0x2D04268C);      // stp s12, s9, [x20, #32]
    code.push_back(0xD100075A);      // sub x26, x26, #1
    code.push_back(0xB5000000 | (std::uint32_t(-std::int32_t(code.size())) & 0x7FFFF) << 5 | 26); // cbnz x26
    code.push_back(Svc);
    return code;
}

// The inside of Age of Calamity's memcpy, kept within two pages.
const std::vector<std::uint32_t> Copy{
    0xa9400e82, // ldp x2, x3, [x20]
    0xa9411684, // ldp x4, x5, [x20, #0x10]
    0xa9000ea2, // stp x2, x3, [x21]
    0xa90116a4, // stp x4, x5, [x21, #0x10]
    0x91008294, // add x20, x20, #0x20
    0x910082b5, // add x21, x21, #0x20
    0x9273fa94, // and x20, x20, #0xffffffffffffefff
    0x9273fab5, // and x21, x21, #0xffffffffffffefff
    0xf100075a, // subs x26, x26, #0x1
    0x54fffee8, // b.hi 0x0
    Svc,
};

// A small function: its registers saved and brought back, fields compared, a pointer and a bit tested.
const std::vector<std::uint32_t> Calls{
    0xa9bc7bfd, // stp x29, x30, [sp, #-0x40]!
    0xa90167f3, // stp x19, x25, [sp, #0x10]
    0xa90273fb, // stp x27, x28, [sp, #0x20]
    0xf9001bf8, // str x24, [sp, #0x30]
    0x910003fd, // mov x29, sp
    0xb9401281, // ldr w1, [x20, #0x10]
    0xb9401682, // ldr w2, [x20, #0x14]
    0x6b02003f, // cmp w1, w2
    0x5400008b, // b.lt 0x5c
    0xb9401a83, // ldr w3, [x20, #0x18]
    0x11000463, // add w3, w3, #0x1
    0xb9001a83, // str w3, [x20, #0x18]
    0xf94006a4, // ldr x4, [x21, #0x8]
    0xb4000084, // cbz x4, 0x70
    0x79400c85, // ldrh w5, [x4, #0x6]
    0x11000ca5, // add w5, w5, #0x3
    0x79000c85, // strh w5, [x4, #0x6]
    0x39407686, // ldrb w6, [x20, #0x1d]
    0x36080086, // tbz w6, #0x1, 0x84
    0xb9402287, // ldr w7, [x20, #0x20]
    0x4a0100e7, // eor w7, w7, w1
    0xb9002287, // str w7, [x20, #0x20]
    0x110004c6, // add w6, w6, #0x1
    0x39007686, // strb w6, [x20, #0x1d]
    0xb9402688, // ldr w8, [x20, #0x24]
    0x71019109, // subs w9, w8, #0x64
    0x1a88a128, // csel w8, w9, w8, ge
    0x11001d08, // add w8, w8, #0x7
    0xb9002688, // str w8, [x20, #0x24]
    0x11000c21, // add w1, w1, #0x3
    0x12001c21, // and w1, w1, #0xff
    0xb9001281, // str w1, [x20, #0x10]
    0xf9401bf8, // ldr x24, [sp, #0x30]
    0xa94273fb, // ldp x27, x28, [sp, #0x20]
    0xa94167f3, // ldp x19, x25, [sp, #0x10]
    0xa8c47bfd, // ldp x29, x30, [sp], #0x40
    0xd100075a, // sub x26, x26, #0x1
    0xb5fffb7a, // cbnz x26, 0x2c
    Svc,
};

void Time(const char* name, const std::vector<std::uint32_t>& code) {
    Dynarmic::SetInlineAccessBudget(std::size_t{448} << 20);
    constexpr std::uint64_t Turns = 3000000;
    std::vector<std::unique_ptr<Core>> cores;
    for (const Way& way : Ways) {
        cores.push_back(std::make_unique<Core>(way, code));
        cores.back()->Map(0xFFFF, 0xFFFF);
    }
    std::array<double, Ways.size()> best;
    best.fill(1e9);
    for (int round = 0; round < 7; ++round) {
        for (std::size_t w = 0; w < cores.size(); ++w) {
            Core& core = *cores[w];
            core.cb.memory->bytes.fill(0);
            core.jit->SetRegisters({});
            core.jit->SetRegister(20, DataBase + 0x2100);
            core.jit->SetRegister(21, DataBase + 0x4200);
            core.jit->SetRegister(22, DataBase + 0x6300);
            core.jit->SetRegister(26, Turns);
            core.jit->SetSP(DataBase + 0x8800);
            core.jit->SetPC(CodeBase);
            const auto begin = std::chrono::steady_clock::now();
            while (core.jit->GetRegister(26) != 0) {
                core.jit->Run();
            }
            const std::chrono::duration<double, std::nano> took = std::chrono::steady_clock::now() - begin;
            best[w] = (std::min)(best[w], took.count() / double(Turns));
        }
    }
    for (std::size_t w = 0; w < cores.size(); ++w) {
        if (!Same(*cores[0], *cores[w])) {
            std::cerr << "FAIL " << name << ", " << Ways[w].name << "\n";
            Report(*cores[0], *cores[w]);
            std::exit(1);
        }
        std::cout << name << ", " << Ways[w].name << ": " << best[w] << " ns a turn, "
                  << 100.0 * best[w] / best[0] << " %\n";
    }
}

} // namespace

int main(int argc, char** argv) {
    const std::size_t programs = argc > 1 ? std::strtoull(argv[1], nullptr, 10) : 6000;
    Compare(programs, std::size_t{448} << 20);
    Compare(programs / 2, 0);
    Time("an object's update", Loop);
    Time("floats", Floats());
    Time("copy", Copy);
    Time("a small function", Calls);
    return 0;
}
