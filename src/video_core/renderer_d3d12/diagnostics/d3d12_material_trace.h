// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstddef>
#include <cstdint>
#include <array>

namespace D3D12 {

// Only single-texel probe formats support bounded ROI readback (DXGI values).
constexpr std::uint32_t MaterialProbeRegionBytes(std::uint32_t format) {
    return format == 2 ? 16 : format == 26 ? 4 : 0;
}

// Explicit shader/count selections may need all four 1080p G-buffer inputs.
// This remains subordinate to the capture-wide readback cap and present reserve.
class MaterialSampledInputBudget {
public:
    static constexpr std::uint64_t MAX_RESOURCE_BYTES = 8ULL << 20;
    static constexpr std::uint64_t MAX_BYTES = 32ULL << 20;
    bool Fits(std::uint64_t count) const {
        return count && count <= MAX_RESOURCE_BYTES && count <= MAX_BYTES - bytes;
    }
    bool Commit(std::uint64_t count) {
        if (!Fits(count)) return false;
        bytes += count;
        return true;
    }
private:
    std::uint64_t bytes{};
};

// At most two selected draws per capture; their MRT snapshots share a fixed budget.
// Configuration is
// generic (shader hashes supplied by the diagnostic package), never a game workaround.
class MaterialSnapshotSelection {
public:
    static constexpr std::uint64_t MAX_BYTES = 32ULL << 20;
    void Begin(std::array<std::uint64_t, 2> requested,
               std::array<std::uint32_t, 2> counts = {}) {
        shaders = requested;
        vertices = counts;
        bytes = 0;
    }
    bool Matches(std::uint64_t shader, std::uint32_t count) const {
        if (!shader) return false;
        for (std::size_t i = 0; i < shaders.size(); ++i)
            if (shaders[i] == shader && (!vertices[i] || vertices[i] == count)) return true;
        return false;
    }
    bool Targeted(std::uint64_t shader, std::uint32_t count) const {
        if (!shader) return false;
        for (std::size_t i = 0; i < shaders.size(); ++i)
            if (shaders[i] == shader && vertices[i] && vertices[i] == count) return true;
        return false;
    }
    bool Consume(std::uint64_t shader, std::uint32_t count = 0) {
        bool selected = false;
        for (std::size_t i = 0; i < shaders.size(); ++i) {
            if (shader && shaders[i] == shader && (!vertices[i] || vertices[i] == count)) {
                shaders[i] = 0;
                selected = true;
            }
        }
        return selected;
    }
    bool AllowBytes(std::uint64_t count) {
        if (!count || count > MAX_BYTES - bytes) return false;
        bytes += count;
        return true;
    }
private:
    std::array<std::uint64_t, 2> shaders{};
    std::array<std::uint32_t, 2> vertices{};
    std::uint64_t bytes{};
};

// Native block bytes, including typeless and sRGB variants. Zero means unsupported.
constexpr std::uint32_t MaterialBlockBytes(std::uint32_t format) {
    if ((format >= 70 && format <= 72) || (format >= 79 && format <= 81)) return 8;
    if ((format >= 73 && format <= 78) || (format >= 82 && format <= 84) ||
        (format >= 94 && format <= 99)) return 16;
    return 0;
}

// Metadata only. A request lasts one presented frame; neither budget affects rendering.
class MaterialTraceBudget {
public:
    static constexpr std::size_t MAX_DRAWS = 4096;
    static constexpr std::size_t MAX_BYTES = 2 * 1024 * 1024;

    /// text_bytes and draws bound this capture (boot.cfg "gpu_capture_text_mib="): a frame of
    /// Breath of the Wild has 4500 draws and its water comes after the first 2 MiB of lines.
    void Begin(std::uint64_t pixel_shader = 0, std::size_t text_bytes = MAX_BYTES,
               std::size_t draws = MAX_DRAWS) {
        *this = {};
        active = true;
        shader = pixel_shader;
        max_bytes = text_bytes;
        max_draws = draws;
    }
    void End() { active = false; }
    bool Active() const { return active; }
    bool Select(std::uint64_t pixel_shader) {
        if (!active || (shader != 0 && shader != pixel_shader)) return false;
        ++matched;
        if (selected == max_draws || bytes == max_bytes) return false;
        ++selected;
        return true;
    }
    bool AllowBytes(std::size_t count) {
        if (!active || count > max_bytes - bytes) {
            if (active) {
                bytes = max_bytes;
                ++dropped_lines;
            }
            return false;
        }
        bytes += count;
        return true;
    }
    std::size_t matched{}, selected{}, bytes{}, dropped_lines{};

private:
    bool active{};
    std::uint64_t shader{};
    std::size_t max_bytes{MAX_BYTES};
    std::size_t max_draws{MAX_DRAWS};
};

/// Text of one menu capture in MiB (1-64; 2 by default), with room for 4096 draws per 2 MiB.
/// Set before boot (boot.cfg "gpu_capture_text_mib=N").
void SetMaterialCaptureText(std::uint32_t mebibytes);

/// A menu capture also reads back what each draw samples of the images the GPU wrote (targets
/// of earlier passes), once per image and pixel shader: per-channel min, max and mean on a
/// "D3D12 trace dump in_..." line and trace\in_....bmp. Off by default (boot.cfg
/// "gpu_capture_inputs=1"); the capture waits for the GPU at each one.
void SetMaterialCaptureInputs(bool enabled);

/// Every image a capture dumps also goes to the log as a small picture ("D3D12 thumb" lines:
/// ImageThumbnail), so a log alone shows what was on screen and in each pass (boot.cfg
/// "gpu_capture_thumbs=1").
void SetMaterialCaptureThumbs(bool enabled);

} // namespace D3D12
