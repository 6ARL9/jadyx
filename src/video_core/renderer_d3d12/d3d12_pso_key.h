// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <cstring>
#include <memory>
#include <span>
#include <string_view>
#include <vector>
#include <d3d12.h>

namespace D3D12 {

using PsoShaderSpans = std::array<std::span<const std::uint8_t>, 5>;
constexpr std::uint64_t PSO_SHADER_HASH_SEED = 14695981039346656037ULL;

inline std::uint64_t HashPsoShader(std::span<const std::uint8_t> bytes) noexcept {
    std::uint64_t hash = PSO_SHADER_HASH_SEED;
    for (const auto byte : bytes) {
        hash = (hash ^ byte) * 1099511628211ULL;
    }
    return hash;
}

/// A second digest, over words and by other steps: with HashPsoShader and the size, what tells
/// shaders apart once their bytes are gone (GraphicsPsoKey::ForgetBytecode).
inline std::uint64_t CheckPsoShader(std::span<const std::uint8_t> bytes) noexcept {
    std::uint64_t check = 0x9e3779b97f4a7c15ULL ^ bytes.size();
    const auto add = [&check](std::uint64_t word) {
        check = (check ^ word) * 0xbf58476d1ce4e5b9ULL;
        check ^= check >> 29;
    };
    size_t at = 0;
    for (; at + 8 <= bytes.size(); at += 8) {
        std::uint64_t word;
        std::memcpy(&word, bytes.data() + at, 8);
        add(word);
    }
    std::uint64_t rest = 0;
    for (; at < bytes.size(); ++at) {
        rest = rest << 8 | bytes[at];
    }
    add(rest);
    return check;
}

/// Owned alongside immutable linked DXIL. A descriptor may omit or replace a stage (stream
/// output disables PS), so only reuse a digest for the exact span that was hashed.
class PsoShaderHashCache {
public:
    explicit PsoShaderHashCache(PsoShaderSpans sources_) : sources{sources_} {
        for (size_t i = 0; i < sources.size(); ++i) {
            hashes[i] = HashPsoShader(sources[i]);
        }
    }

    [[nodiscard]] std::uint64_t Get(size_t stage, std::span<const std::uint8_t> bytes) const {
        return bytes.data() == sources[stage].data() && bytes.size() == sources[stage].size()
                   ? hashes[stage]
                   : HashPsoShader(bytes);
    }

private:
    PsoShaderSpans sources;
    std::array<std::uint64_t, 5> hashes{};
};

/// Host identity, independent of the guest key and pointer/padding representations. Shader
/// spans are kept alive by bytecode_owner. Root signatures are interned by PipelineCache and
/// outlive this per-device index. Hash collisions always compare the complete input bytes, unless
/// one of the two forgot them (ForgetBytecode): two digests and the size then.
struct GraphicsPsoKey {
    std::shared_ptr<const void> bytecode_owner;
    PsoShaderSpans shaders;
    // Shader bytes and their spans are immutable after MakeGraphicsPsoKey. State may still
    // acquire the depth-bounds word; its hash is evaluated separately at lookup.
    std::array<std::uint64_t, 5> shader_hashes{PSO_SHADER_HASH_SEED, PSO_SHADER_HASH_SEED,
        PSO_SHADER_HASH_SEED, PSO_SHADER_HASH_SEED, PSO_SHADER_HASH_SEED};
    ID3D12RootSignature* root{};
    std::vector<std::uint32_t> state;
    std::array<size_t, 5> shader_sizes{};
    std::array<std::uint64_t, 5> shader_checks{}; ///< only once the bytes are forgotten
    bool forgotten{};

    /// Lets go of the shaders' bytes: kept by the index for as long as the PSO lived, they were a
    /// hundred MiB that nothing read again.
    void ForgetBytecode() {
        if (forgotten) {
            return;
        }
        shader_checks = Checks();
        forgotten = true;
        shaders = {};
        bytecode_owner.reset();
    }

    [[nodiscard]] std::array<std::uint64_t, 5> Checks() const {
        if (forgotten) {
            return shader_checks;
        }
        std::array<std::uint64_t, 5> checks;
        for (size_t i = 0; i < shaders.size(); ++i) {
            checks[i] = CheckPsoShader(shaders[i]);
        }
        return checks;
    }

    bool operator==(const GraphicsPsoKey& other) const {
        if (root != other.root || state != other.state || shader_sizes != other.shader_sizes) {
            return false;
        }
        if (forgotten || other.forgotten) {
            return shader_hashes == other.shader_hashes && Checks() == other.Checks();
        }
        for (size_t i = 0; i < shaders.size(); ++i) {
            if (shaders[i].size() != other.shaders[i].size() ||
                (shaders[i].data() != other.shaders[i].data() &&
                 !std::ranges::equal(shaders[i], other.shaders[i]))) {
                return false;
            }
        }
        return true;
    }
};

struct GraphicsPsoKeyHash {
    size_t operator()(const GraphicsPsoKey& key) const noexcept {
        std::uint64_t hash = reinterpret_cast<std::uintptr_t>(key.root);
        const auto add = [&](std::uint64_t value) { hash = (hash ^ value) * 1099511628211ULL; };
        for (const auto word : key.state) {
            add(word);
        }
        for (size_t i = 0; i < key.shader_sizes.size(); ++i) {
            add(key.shader_sizes[i]);
            add(key.shader_hashes[i]);
        }
        return static_cast<size_t>(hash);
    }
};

inline GraphicsPsoKey MakeGraphicsPsoKey(const D3D12_GRAPHICS_PIPELINE_STATE_DESC& desc,
                                        std::shared_ptr<const void> bytecode_owner,
                                        const PsoShaderHashCache* shader_hashes = nullptr) {
    GraphicsPsoKey key{.bytecode_owner = std::move(bytecode_owner), .root = desc.pRootSignature};
    const std::array bytecodes{desc.VS, desc.HS, desc.DS, desc.GS, desc.PS};
    for (size_t i = 0; i < bytecodes.size(); ++i) {
        key.shaders[i] = {static_cast<const std::uint8_t*>(bytecodes[i].pShaderBytecode),
                          bytecodes[i].BytecodeLength};
        key.shader_sizes[i] = key.shaders[i].size();
        key.shader_hashes[i] = shader_hashes ? shader_hashes->Get(i, key.shaders[i])
                                           : HashPsoShader(key.shaders[i]);
    }
    auto& words = key.state;
    words.reserve(256 + desc.InputLayout.NumElements * 16);
    const auto add = [&](auto value) { words.push_back(static_cast<std::uint32_t>(value)); };
    const auto name = [&](const char* text) {
        const std::string_view string = text ? text : "";
        add(string.size());
        for (const unsigned char c : string) {
            add(c);
        }
    };
    add(desc.StreamOutput.NumEntries);
    for (UINT i = 0; i < desc.StreamOutput.NumEntries; ++i) {
        const auto& e = desc.StreamOutput.pSODeclaration[i];
        add(e.Stream); name(e.SemanticName); add(e.SemanticIndex);
        add(e.StartComponent); add(e.ComponentCount); add(e.OutputSlot);
    }
    add(desc.StreamOutput.NumStrides);
    for (UINT i = 0; i < desc.StreamOutput.NumStrides; ++i) {
        add(desc.StreamOutput.pBufferStrides[i]);
    }
    add(desc.StreamOutput.RasterizedStream);
    add(desc.BlendState.AlphaToCoverageEnable); add(desc.BlendState.IndependentBlendEnable);
    for (const auto& rt : desc.BlendState.RenderTarget) {
        add(rt.BlendEnable); add(rt.LogicOpEnable); add(rt.SrcBlend); add(rt.DestBlend);
        add(rt.BlendOp); add(rt.SrcBlendAlpha); add(rt.DestBlendAlpha); add(rt.BlendOpAlpha);
        add(rt.LogicOp); add(rt.RenderTargetWriteMask);
    }
    add(desc.SampleMask);
    const auto& r = desc.RasterizerState;
    add(r.FillMode); add(r.CullMode); add(r.FrontCounterClockwise); add(r.DepthBias);
    add(std::bit_cast<std::uint32_t>(r.DepthBiasClamp));
    add(std::bit_cast<std::uint32_t>(r.SlopeScaledDepthBias));
    add(r.DepthClipEnable); add(r.MultisampleEnable); add(r.AntialiasedLineEnable);
    add(r.ForcedSampleCount); add(r.ConservativeRaster);
    const auto& d = desc.DepthStencilState;
    add(d.DepthEnable); add(d.DepthWriteMask); add(d.DepthFunc); add(d.StencilEnable);
    add(d.StencilReadMask); add(d.StencilWriteMask);
    for (const auto& f : {d.FrontFace, d.BackFace}) {
        add(f.StencilFailOp); add(f.StencilDepthFailOp); add(f.StencilPassOp); add(f.StencilFunc);
    }
    add(desc.InputLayout.NumElements);
    for (UINT i = 0; i < desc.InputLayout.NumElements; ++i) {
        const auto& e = desc.InputLayout.pInputElementDescs[i];
        name(e.SemanticName); add(e.SemanticIndex); add(e.Format); add(e.InputSlot);
        add(e.AlignedByteOffset); add(e.InputSlotClass); add(e.InstanceDataStepRate);
    }
    add(desc.IBStripCutValue); add(desc.PrimitiveTopologyType); add(desc.NumRenderTargets);
    for (const auto format : desc.RTVFormats) {
        add(format);
    }
    add(desc.DSVFormat); add(desc.SampleDesc.Count); add(desc.SampleDesc.Quality);
    add(desc.NodeMask); add(desc.Flags);
    // CachedPSO is a driver optimization, not functional identity. No native blobs on Series.
    return key;
}

} // namespace D3D12
