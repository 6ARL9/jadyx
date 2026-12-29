// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

/* This file is part of the dynarmic project.
 * Copyright (c) 2016 MerryMage
 * SPDX-License-Identifier: 0BSD
 */

#pragma once

#include <algorithm>
#include <array>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <type_traits>
#include <vector>

#include "common/container/unordered_map.h"
#include "common/container/unordered_set.h"
#include <boost/container/stable_vector.hpp>
#include <boost/container/small_vector.hpp>

#include "dynarmic/backend/x64/xbyak.h"
#include "dynarmic/mcl/bit.hpp"
#include "dynarmic/backend/exception_handler.h"
#include "dynarmic/backend/x64/link_table.h"
#include "dynarmic/backend/x64/reg_alloc.h"
#include "dynarmic/common/fp/fpcr.h"
#include "dynarmic/ir/location_descriptor.h"
#include "dynarmic/ir/terminal.h"

namespace Dynarmic::IR {
class Block;
class Inst;
}  // namespace Dynarmic::IR

namespace Dynarmic {
enum class OptimizationFlag : u32;
}  // namespace Dynarmic

namespace Dynarmic::Backend::X64 {

class A64EmitX64;
class BlockOfCode;

using A64FullVectorWidth = std::integral_constant<size_t, 128>;

// Array alias that always sizes itself according to the given type T
// relative to the size of a vector register. e.g. T = u32 would result
// in a std::array<u32, 4>.
template<typename T>
using VectorArray = std::array<T, A64FullVectorWidth::value / mcl::bitsizeof<T>>;

template<typename T>
using HalfVectorArray = std::array<T, A64FullVectorWidth::value / mcl::bitsizeof<T> / 2>;

using SharedLabel = Xbyak::Label*;
/// Where the bit a block's last branch checks is: on the stack, or in the host's flags.
enum class CheckBit : std::uint8_t {
    OnStack,
    NotZero, ///< set if the zero flag is not
    Zero,    ///< set if the zero flag is
    Carry,   ///< set if the carry flag is
};

struct EmitContext {
    EmitContext(RegAlloc& reg_alloc, IR::Block& block, boost::container::stable_vector<Xbyak::Label>& shared_labels);
    virtual ~EmitContext();
    virtual FP::FPCR FPCR(bool fpcr_controlled = true) const = 0;
    virtual bool HasOptimization(OptimizationFlag flag) const = 0;

    [[nodiscard]] inline Xbyak::Label* GenSharedLabel() noexcept {
        return &shared_labels.emplace_back();
    }

    std::vector<std::function<void()>> deferred_emits;
    RegAlloc& reg_alloc;
    IR::Block& block;
    boost::container::stable_vector<Xbyak::Label>& shared_labels;
    /// See A64::UserConfig::scalars_in_vector_registers.
    bool scalars_in_xmm = false;
    /// Loads whose value only goes to the lowest element of an emulated vector register: they leave
    /// it in a host one, with zeros above.
    std::vector<const IR::Inst*> vector_loads;

    [[nodiscard]] bool IsVectorLoad(const IR::Inst* inst) const noexcept {
        return std::find(vector_loads.begin(), vector_loads.end(), inst) != vector_loads.end();
    }

    /// See A64::UserConfig::branch_on_host_flags.
    bool keeps_flags = false;
    /// The GetNZCVFromOp whose flags the host has, its carry as ARM's, from where it was emitted up
    /// to flags_until and no further: anything emitted there may change them.
    const IR::Inst* flags_of = nullptr;
    const std::uint8_t* flags_until = nullptr;
    /// Whether the emulated state got those same flags, which is what conditions read.
    bool flags_stored = false;
    /// Both, as the instruction being emitted starts.
    bool flags_ready = false;

    void HostHasFlags(const IR::Inst* nzcv, const std::uint8_t* at) noexcept {
        flags_of = nzcv;
        flags_until = at;
        flags_stored = false;
    }

    /// The A64SetCheckBit that ends the block, when the branch reads it where it is; and the test
    /// just before it, when nothing else reads that.
    const IR::Inst* check_bit = nullptr;
    const IR::Inst* check_source = nullptr;
    CheckBit check_in = CheckBit::OnStack;
};

class EmitX64 {
public:
    struct BlockDescriptor {
        CodePtr entrypoint;    // Entrypoint of emitted code
        std::uint32_t size;    // Length in bytes of emitted code
        /// Compiled ahead of its first run. No other block jumps to it until then: a jump to it
        /// leaves for the dispatcher, as if it did not exist, and the lookup there links it
        /// (UseBlock). So which of the blocks prepared at boot a game runs is known at no cost to
        /// the emitted code.
        bool unused = false;
    };
    static_assert(sizeof(BlockDescriptor) == 16);

    explicit EmitX64(BlockOfCode& code);
    virtual ~EmitX64();

    /// Looks up an emitted host block in the cache.
    std::optional<BlockDescriptor> GetBasicBlock(IR::LocationDescriptor descriptor) const;

    /// Where emitted code may jump to for that block: null when there is none, or it never ran.
    CodePtr GetLinkTarget(IR::LocationDescriptor descriptor) const;

    /// A block compiled ahead is about to run: links to it the blocks that lead to it. The caller
    /// may write code (as for Emit).
    void UseBlock(IR::LocationDescriptor descriptor);

    /// Empties the entire cache.
    virtual void ClearCache();

    /// Invalidates a selection of basic blocks.
    void InvalidateBasicBlocks(const ::Common::unordered_set<IR::LocationDescriptor>& locations);

//protected:
    // Microinstruction emitters
#define OPCODE(name, type, ...) void Emit##name(EmitContext& ctx, IR::Inst* inst);
#define A32OPC(...)
#define A64OPC(...)
#include "dynarmic/ir/opcodes.inc"
#undef OPCODE
#undef A32OPC
#undef A64OPC
    void EmitInvalid(EmitContext& ctx, IR::Inst* inst);

    // Helpers
    virtual std::string LocationDescriptorToFriendlyName(const IR::LocationDescriptor&) const = 0;
    void EmitAddCycles(size_t cycles);
    /// `host_has_flags`: they are still those of the emulated state (EmitContext::HostHasFlags).
    Xbyak::Label EmitCond(IR::Cond cond, bool host_has_flags = false);
    BlockDescriptor RegisterBlock(const IR::LocationDescriptor& location_descriptor, CodePtr entrypoint, size_t size, bool unused = false);
    void PushRSBHelper(Xbyak::Reg64 loc_desc_reg, Xbyak::Reg64 index_reg, IR::LocationDescriptor target);

#ifndef NDEBUG
    void EmitVerboseDebuggingOutput(RegAlloc& reg_alloc);
#endif
    virtual bool EmitLeafTerminal(IR::Term::LeafTerminal const& terminal, IR::LocationDescriptor initial_location, bool is_single_step) noexcept = 0;
    virtual bool EmitTerminal(IR::Term::Terminal const& terminal, IR::LocationDescriptor initial_location, bool is_single_step) noexcept = 0;

    // Patching
    enum class PatchKind : std::uint64_t { Jg, Jz, Jmp, MovRcx };
    /// A site in emitted code that jumps to (or loads) a block's entrypoint, packed in one word:
    /// the address in the low 48 bits (user-mode x64 addresses fit), the distance to the site's
    /// unlinked stub in the next 14 (0 when it has none) and the kind in the top two. One map
    /// entry per linked block: four lists of four inline pointers cost ~230 bytes each, 3 x 109 MiB
    /// in a large game.
    class PatchSite {
    public:
        static constexpr std::uint32_t MAX_STUB_OFFSET = (std::uint32_t{1} << 14) - 1;

        PatchSite(PatchKind kind, CodePtr location, std::uint32_t stub_offset = 0) noexcept
            : bits{reinterpret_cast<std::uint64_t>(location)
                   | (static_cast<std::uint64_t>(stub_offset) << STUB_SHIFT)
                   | (static_cast<std::uint64_t>(kind) << KIND_SHIFT)} {}
        explicit PatchSite(std::uint64_t bits_) noexcept
            : bits{bits_} {}
        [[nodiscard]] std::uint64_t Bits() const noexcept { return bits; }
        [[nodiscard]] PatchKind Kind() const noexcept { return static_cast<PatchKind>(bits >> KIND_SHIFT); }
        [[nodiscard]] CodePtr Location() const noexcept {
            return reinterpret_cast<CodePtr>(bits & ((std::uint64_t{1} << STUB_SHIFT) - 1));
        }
        [[nodiscard]] std::uint32_t StubOffset() const noexcept {
            return static_cast<std::uint32_t>((bits >> STUB_SHIFT) & MAX_STUB_OFFSET);
        }

    private:
        static constexpr unsigned STUB_SHIFT = 48;
        static constexpr unsigned KIND_SHIFT = 62;
        std::uint64_t bits;
    };
    static_assert(sizeof(PatchSite) == sizeof(std::uint64_t));
    void AddPatchSite(const IR::LocationDescriptor& target_desc, PatchKind kind);
    void AddPatchSite(const IR::LocationDescriptor& target_desc, PatchSite site);
    /// Points every site linked to `target_desc` at `target_code_ptr`, or unlinks them (nullptr).
    void Patch(const IR::LocationDescriptor& target_desc, CodePtr target_code_ptr);
    /// Retargets one site. The default re-emits it in place with EmitPatch*.
    virtual void ApplyPatch(PatchSite site, const IR::LocationDescriptor& target_desc, CodePtr target_code_ptr);
    virtual void Unpatch(const IR::LocationDescriptor& target_desc);
    virtual void EmitPatchJg(const IR::LocationDescriptor& target_desc, CodePtr target_code_ptr = nullptr) = 0;
    virtual void EmitPatchJz(const IR::LocationDescriptor& target_desc, CodePtr target_code_ptr = nullptr) = 0;
    virtual void EmitPatchJmp(const IR::LocationDescriptor& target_desc, CodePtr target_code_ptr = nullptr) = 0;
    virtual void EmitPatchMovRcx(CodePtr target_code_ptr = nullptr) = 0;

    // State
    BlockOfCode& code;
    ExceptionHandler exception_handler;
    ::Common::unordered_map<IR::LocationDescriptor, BlockDescriptor> block_descriptors;
    LinkTable patch_information;  ///< Sites by the block they lead to.

    // We need materialized protected members
    friend class A64EmitX64;
};

}  // namespace Dynarmic::Backend::X64
