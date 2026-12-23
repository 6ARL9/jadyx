// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later

// Expected page table entry gate (jit_expect_offset): with page_table_expected_entry set, loads and
// stores do what they do without it, whichever entry the page has and whichever one is expected,
// and reach the memory callbacks the same number of times. Random programs of plain loads and
// stores against a model, inline and through the thunks, with one table and with a load table.
// Then it times a walk through a linked list, with and without it.
// Runs the production UWP Dynarmic library with the production page table settings: see
// run-jit-expect-offset.ps1.

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <numeric>
#include <optional>
#include <random>
#include <vector>
#include "common/logging.h"
#include "dynarmic/interface/A64/a64.h"
#include "dynarmic/interface/code_memory.h"
#include "dynarmic/interface/exclusive_monitor.h"

// Standalone harness links the production UWP Dynarmic library. Fail assertions
// hard; it does not need the frontend logging service or a kernel instance.
void AssertFatalImpl() { std::abort(); }
void AssertFailSoftImpl() { std::abort(); }
void AssertFailedAt(const char*) { std::abort(); }
void UnreachableAt(const char*) { std::abort(); }
namespace Common::Log {
void FmtLogMessageImpl(Class, Level, const char*, unsigned, const char*,
                       fmt::string_view, const fmt::format_args&) {}
}

#define CHECK(x)                                                                                   \
    do {                                                                                           \
        if (!(x)) {                                                                                \
            std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #x);                                \
            std::exit(1);                                                                          \
        }                                                                                          \
    } while (0)

namespace {

constexpr std::uint64_t PageSize = 4096;
constexpr std::uint64_t CodeBase = 0x1000;
constexpr std::uint32_t AddressBits = 32;
constexpr std::size_t Entries = std::size_t{1} << (AddressBits - 12);
constexpr std::uint64_t NoEntry = 1;

struct Free {
    void operator()(void* memory) const { std::free(memory); }
};
using Table = std::unique_ptr<std::uint64_t[], Free>;

Table MakeTable() {
    // Zeroed as it is touched.
    return Table{static_cast<std::uint64_t*>(std::calloc(2 * Entries, sizeof(std::uint64_t)))};
}

/// Guest memory in pieces, each with its own host memory.
struct Memory {
    struct Piece {
        std::uint64_t base;
        std::vector<std::uint8_t> bytes;
        std::uint8_t* host; ///< page aligned
    };
    std::vector<Piece> pieces;

    std::uint64_t Add(std::uint64_t base, std::uint64_t size) {
        auto& piece = pieces.emplace_back();
        piece.base = base;
        piece.bytes.resize(size + PageSize);
        const auto at = reinterpret_cast<std::uintptr_t>(piece.bytes.data());
        piece.host = piece.bytes.data() + ((PageSize - at % PageSize) % PageSize);
        return reinterpret_cast<std::uint64_t>(piece.host) - base; // its pages' entry
    }
    std::uint8_t& At(std::uint64_t vaddr) {
        for (auto& piece : pieces) {
            if (vaddr >= piece.base && vaddr - piece.base < piece.bytes.size() - PageSize) {
                return piece.host[vaddr - piece.base];
            }
        }
        std::printf("FAIL: guest address %llx\n", static_cast<unsigned long long>(vaddr));
        std::exit(1);
    }
};

struct Callbacks final : Dynarmic::A64::UserCallbacks {
    Dynarmic::A64::Jit* jit{};
    Memory* memory{};
    std::uint64_t reads{};
    std::uint64_t writes{};
    std::vector<std::uint32_t> code;

    std::optional<std::uint32_t> MemoryReadCode(std::uint64_t addr) override {
        if (addr >= CodeBase && addr - CodeBase < code.size() * 4 && !(addr & 3)) {
            return code[(addr - CodeBase) / 4];
        }
        return std::nullopt;
    }
    std::uint64_t Load(std::uint64_t vaddr, std::size_t size) {
        std::uint64_t value = 0;
        for (std::size_t i = 0; i < size; ++i) {
            value |= std::uint64_t{memory->At(vaddr + i)} << (8 * i);
        }
        return value;
    }
    std::uint64_t MemoryRead(std::uint64_t vaddr, std::size_t size) override {
        ++reads;
        return Load(vaddr, size);
    }
    Dynarmic::A64::Vector MemoryRead128(std::uint64_t vaddr) override {
        ++reads;
        return {Load(vaddr, 8), Load(vaddr + 8, 8)};
    }
    void MemoryWrite(std::uint64_t vaddr, std::uint64_t value, std::size_t size) override {
        ++writes;
        for (std::size_t i = 0; i < size; ++i) {
            memory->At(vaddr + i) = std::uint8_t(value >> (8 * i));
        }
    }
    void MemoryWrite128(std::uint64_t vaddr, Dynarmic::A64::Vector value) override {
        ++writes;
        for (std::size_t i = 0; i < 16; ++i) {
            memory->At(vaddr + i) = std::uint8_t(value[i / 8] >> (8 * (i % 8)));
        }
    }
    void CallSVC(std::uint32_t) override { jit->HaltExecution(Dynarmic::HaltReason::UserDefined1); }
    void ExceptionRaised(std::uint64_t, Dynarmic::A64::Exception) override { std::abort(); }
    void AddTicks(std::uint64_t) override {}
    std::uint64_t GetTicksRemaining() override { return 1000000; }
    std::uint64_t GetCNTPCT() override { return 0; }
};

Dynarmic::A64::UserConfig Config(Callbacks& callbacks, Dynarmic::ExclusiveMonitor& monitor,
                                 std::uint64_t* table, bool load_table,
                                 const std::uint64_t* expected) {
    Dynarmic::A64::UserConfig config{};
    config.callbacks = &callbacks;
    config.global_monitor = &monitor;
    config.code_cache_size = 32 * 1024 * 1024;
    // Production settings (arm_dynarmic_64.cpp).
    config.page_table = reinterpret_cast<void**>(table);
    config.page_table_address_space_bits = AddressBits;
    config.page_table_pointer_mask = 0;
    config.page_table_marked_bit = std::nullopt;
    config.page_table_read_offset =
        load_table ? std::int32_t(Entries * sizeof(std::uint64_t)) : 0;
    config.page_table_expected_entry = expected;
    config.silently_mirror_page_table = false;
    config.absolute_offset_page_table = true;
    config.detect_misaligned_access_via_page_table = 16 | 32 | 64 | 128;
    config.only_detect_misalignment_via_page_table_on_page_boundary = true;
    config.page_table_exclusive_access = true;
    return config;
}

// --- The same results ----------------------------------------------------------------------------

constexpr std::uint64_t PieceSize = 32 * PageSize;
constexpr std::array<std::uint64_t, 3> PieceBase{0x1000000, 0x2300000, 0x7700000};
constexpr int Programs = 400;
constexpr int Instructions = 40;
constexpr int FirstBase = 16; ///< X16-X23 hold addresses, X24-X25 what is added to them
constexpr int Bases = 8;

/// LDUR and STUR by the log2 of the size, then LDR and STR with a register added.
constexpr std::array<std::uint32_t, 5> LoadUnscaled{0x38400000, 0x78400000, 0xb8400000, 0xf8400000,
                                                    0x3cc00000};
constexpr std::array<std::uint32_t, 5> StoreUnscaled{0x38000000, 0x78000000, 0xb8000000, 0xf8000000,
                                                     0x3c800000};
constexpr std::array<std::uint32_t, 5> LoadAdded{0x38606800, 0x78606800, 0xb8606800, 0xf8606800,
                                                 0x3ce06800};
constexpr std::array<std::uint32_t, 5> StoreAdded{0x38206800, 0x78206800, 0xb8206800, 0xf8206800,
                                                  0x3ca06800};

struct State {
    std::array<std::uint64_t, 31> x{};
    std::uint64_t sp{};
    std::array<Dynarmic::A64::Vector, 8> v{};
    bool operator==(const State&) const = default;
};

void Fuzz(bool load_table, bool inline_accesses) {
    Dynarmic::SetInlineAccessBudget(inline_accesses ? std::size_t{1} << 30 : 0);
    std::mt19937_64 rng{0x5EED};
    // The plain JIT, then one that expects an entry.
    std::array<Memory, 2> memory;
    Memory model;
    std::array<std::array<std::uint64_t, 3>, 2> entry{};
    std::array<Table, 2> table{MakeTable(), MakeTable()};
    for (std::size_t piece = 0; piece < PieceBase.size(); ++piece) {
        model.Add(PieceBase[piece], PieceSize);
        for (std::uint64_t at = 0; at < PieceSize; ++at) {
            model.At(PieceBase[piece] + at) = std::uint8_t(rng());
        }
        for (std::size_t side = 0; side < 2; ++side) {
            entry[side][piece] = memory[side].Add(PieceBase[piece], PieceSize);
            for (std::uint64_t at = 0; at < PieceSize; ++at) {
                memory[side].At(PieceBase[piece] + at) = model.At(PieceBase[piece] + at);
            }
            for (std::uint64_t page = 0; page < PieceSize / PageSize; ++page) {
                // Some pages only the callbacks reach, some only for stores (GPU data).
                const std::uint64_t index = PieceBase[piece] / PageSize + page;
                table[side][index] = page % 4 == 1 ? 0 : entry[side][piece];
                table[side][Entries + index] = page % 8 == 1 ? 0 : entry[side][piece];
            }
        }
    }

    std::vector<std::uint32_t> code;
    std::vector<std::uint64_t> starts;
    for (int program = 0; program < Programs; ++program) {
        starts.push_back(CodeBase + code.size() * 4);
        for (int i = 0; i < Instructions; ++i) {
            const std::size_t size = rng() % 5;
            const bool load = rng() % 2;
            const std::uint32_t base = rng() % 6 == 0 ? 31 : FirstBase + rng() % Bases;
            const std::uint32_t data = rng() % 8;
            if (rng() % 3 == 0) {
                code.push_back((load ? LoadAdded : StoreAdded)[size] |
                               std::uint32_t(24 + rng() % 2) << 16 | base << 5 | data);
            } else {
                code.push_back((load ? LoadUnscaled : StoreUnscaled)[size] |
                               std::uint32_t(rng() % 512) << 12 | base << 5 | data);
            }
        }
        code.push_back(0xd4000001); // SVC #0
    }

    Dynarmic::ExclusiveMonitor monitor{2};
    std::uint64_t expected = NoEntry;
    std::array<Callbacks, 2> callbacks;
    std::array<std::unique_ptr<Dynarmic::A64::Jit>, 2> jit;
    for (std::size_t side = 0; side < 2; ++side) {
        callbacks[side].memory = &memory[side];
        callbacks[side].code = code;
        auto config = Config(callbacks[side], monitor, table[side].get(), load_table,
                             side ? &expected : nullptr);
        config.processor_id = std::uint8_t(side);
        jit[side] = std::make_unique<Dynarmic::A64::Jit>(config);
        callbacks[side].jit = jit[side].get();
    }
    const std::array<std::size_t, 2> space{jit[0]->GetCodeCacheSpaceRemaining(),
                                           jit[1]->GetCodeCacheSpaceRemaining()};

    for (int round = 0; round < 6 * Programs; ++round) {
        const int program = int(rng() % Programs);
        State state;
        for (auto& x : state.x) {
            x = rng();
        }
        const auto address = [&] {
            // Often at the end of a page, where an access can go on into the next one.
            const std::uint64_t page = 1 + rng() % (PieceSize / PageSize - 2);
            const std::uint64_t at = rng() % 2 ? PageSize - rng() % 24 : rng() % PageSize;
            return PieceBase[rng() % 3] + page * PageSize + at;
        };
        for (int i = 0; i < Bases; ++i) {
            state.x[FirstBase + i] = address();
        }
        state.x[24] = rng() % 1024;
        state.x[25] = std::uint64_t{0} - rng() % 1024;
        state.sp = address() & ~std::uint64_t{15};
        for (auto& v : state.v) {
            v = {rng(), rng()};
        }
        // Which one is expected can change between two entries to the code.
        const std::size_t choice = rng() % 4;
        expected = choice < 3 ? entry[1][choice] : NoEntry;

        const State before = state;
        for (std::size_t side = 0; side < 2; ++side) {
            auto& cpu = *jit[side];
            for (std::size_t i = 0; i < before.x.size(); ++i) {
                cpu.SetRegister(i, before.x[i]);
            }
            cpu.SetSP(before.sp);
            for (std::size_t i = 0; i < before.v.size(); ++i) {
                cpu.SetVector(i, before.v[i]);
            }
            cpu.SetPC(starts[program]);
            cpu.Run();
        }

        // The model.
        for (int i = 0; i < Instructions; ++i) {
            const std::uint32_t word = code[(starts[program] - CodeBase) / 4 + i];
            const std::uint32_t base = word >> 5 & 31;
            std::uint64_t vaddr = base == 31 ? state.sp : state.x[base];
            const bool added = word & (1u << 21);
            vaddr += added ? state.x[word >> 16 & 31]
                           : std::uint64_t(std::int64_t(std::uint64_t{word >> 12 & 511} << 55) >> 55);
            const bool vector = word & (1u << 26);
            const std::size_t bytes = vector ? 16 : std::size_t{1} << (word >> 30);
            std::array<std::uint64_t, 2> value{};
            const std::uint32_t data = word & 31;
            if (word & (1u << 22)) {
                for (std::size_t at = 0; at < bytes; ++at) {
                    value[at / 8] |= std::uint64_t{model.At(vaddr + at)} << (8 * (at % 8));
                }
                if (vector) {
                    state.v[data] = value;
                } else {
                    state.x[data] = value[0];
                }
            } else {
                value = vector ? state.v[data] : Dynarmic::A64::Vector{state.x[data], 0};
                for (std::size_t at = 0; at < bytes; ++at) {
                    model.At(vaddr + at) = std::uint8_t(value[at / 8] >> (8 * (at % 8)));
                }
            }
        }

        for (std::size_t side = 0; side < 2; ++side) {
            auto& cpu = *jit[side];
            State after;
            for (std::size_t i = 0; i < after.x.size(); ++i) {
                after.x[i] = cpu.GetRegister(i);
            }
            after.sp = cpu.GetSP();
            for (std::size_t i = 0; i < after.v.size(); ++i) {
                after.v[i] = cpu.GetVector(i);
            }
            CHECK(after == state);
        }
        CHECK(callbacks[0].reads == callbacks[1].reads);
        CHECK(callbacks[0].writes == callbacks[1].writes);
    }
    for (const std::uint64_t base : PieceBase) {
        for (std::uint64_t at = 0; at < PieceSize; ++at) {
            CHECK(memory[0].At(base + at) == model.At(base + at));
            CHECK(memory[1].At(base + at) == model.At(base + at));
        }
    }
    CHECK(callbacks[0].reads != 0 && callbacks[0].writes != 0);
    const auto bytes = [&](std::size_t side) {
        return double(space[side] - jit[side]->GetCodeCacheSpaceRemaining()) /
               double(Programs * Instructions);
    };
    std::printf("SIZE %s: %.1f bytes an access, %.1f expecting an entry\n",
                inline_accesses ? "inline" : "through the thunks", bytes(0), bytes(1));
    std::printf("PASS same results %s, %s: %llu loads and %llu stores took the callbacks\n",
                inline_accesses ? "inline" : "through the thunks",
                load_table ? "with a load table" : "with one table",
                static_cast<unsigned long long>(callbacks[1].reads),
                static_cast<unsigned long long>(callbacks[1].writes));
}

// --- The time it takes ---------------------------------------------------------------------------

double WalkNanoseconds(Memory& memory, std::uint64_t entry, std::uint64_t base, std::uint64_t size,
                       std::size_t nodes, bool expects, bool inline_accesses, bool matches) {
    Dynarmic::SetInlineAccessBudget(inline_accesses ? std::size_t{1} << 30 : 0);
    const Table table = MakeTable();
    for (std::uint64_t page = 0; page < size / PageSize; ++page) {
        table[base / PageSize + page] = entry;
    }
    // A ring through nodes of 64 bytes anywhere in the memory.
    std::mt19937_64 rng{11};
    std::vector<std::uint64_t> order;
    for (std::size_t i = 0; i < nodes; ++i) {
        order.push_back(base + (size / nodes * i + rng() % (size / nodes)) / 64 * 64);
    }
    std::shuffle(order.begin(), order.end(), rng);
    for (std::size_t i = 0; i < nodes; ++i) {
        std::memcpy(&memory.At(order[i]), &order[(i + 1) % nodes], 8);
    }

    Dynarmic::ExclusiveMonitor monitor{1};
    Callbacks callbacks;
    callbacks.memory = &memory;
    callbacks.code = {
        0xf9400000, // LDR X0,[X0]
        0xf9400401, // LDR X1,[X0,#8]
        0xf9400802, // LDR X2,[X0,#16]
        0x8b010063, // ADD X3,X3,X1
        0x8b020063, // ADD X3,X3,X2
        0xf9000c03, // STR X3,[X0,#24]
        0xf1000484, // SUBS X4,X4,#1
        0x54ffff21, // B.NE the first
        0xd4000001, // SVC #0
    };
    const std::uint64_t expected = matches ? entry : NoEntry;
    Dynarmic::A64::Jit jit{
        Config(callbacks, monitor, table.get(), false, expects ? &expected : nullptr)};
    callbacks.jit = &jit;
    double best = 1e9;
    constexpr std::uint64_t Steps = 2'000'000;
    for (int pass = 0; pass < 7; ++pass) {
        jit.SetRegister(0, order[0]);
        jit.SetRegister(4, Steps);
        jit.SetPC(CodeBase);
        const auto start = std::chrono::steady_clock::now();
        while (jit.GetRegister(4) != 0) {
            jit.Run();
        }
        const std::chrono::duration<double, std::nano> taken =
            std::chrono::steady_clock::now() - start;
        best = std::min(best, taken.count() / double(Steps));
    }
    CHECK(callbacks.reads == 0 && callbacks.writes == 0);
    return best;
}

void Time() {
    constexpr std::uint64_t Base = 0x10000000;
    constexpr std::uint64_t Size = 512ull << 20;
    Memory memory;
    const std::uint64_t entry = memory.Add(Base, Size);
    for (const std::size_t nodes : {256u, 4096u, 65536u}) {
        for (const bool inline_accesses : {true, false}) {
            const auto walk = [&](bool expects, bool matches) {
                return WalkNanoseconds(memory, entry, Base, Size, nodes, expects, inline_accesses,
                                       matches);
            };
            const double plain = walk(false, false);
            const double right = walk(true, true);
            const double wrong = walk(true, false);
            std::printf("TIME %zu nodes %s: %.2f ns a step, %.2f (%+.1f %%) expecting its entry, "
                        "%.2f (%+.1f %%) expecting another\n",
                        nodes, inline_accesses ? "inline" : "through thunks", plain, right,
                        (right / plain - 1) * 100, wrong, (wrong / plain - 1) * 100);
        }
    }
}

} // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    for (const bool load_table : {false, true}) {
        for (const bool inline_accesses : {true, false}) {
            Fuzz(load_table, inline_accesses);
        }
    }
    Time();
    return 0;
}
