// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <bit>
#include <charconv>
#include <cstddef>
#include <cstdlib>
#include <fstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "common/page_table.h"
#include "common/pulse_diagnostics.h"
#include "core/hle/kernel/k_scheduler.h"
#include "core/loader/distance_floor.h"
#include "core/placement_help.h"
#include "jadyx/app/alloc_watch.h"
#include "jadyx/app/boot_config.h"
#include "jadyx/app/boot_diag.h"
#include "jadyx/settings/uwp_system_settings.h"

namespace Jadyx {

void UseGameAdvancedGraphics(BootConfig& config, u64 program_id) {
    const GameGraphics game = program_id != 0 ? LoadGameGraphics(program_id) : GameGraphics{};
    const GraphicsSettings graphics = ResolveGraphics(LoadGraphicsSettings(), game);
    config.async_record = graphics.async_record;
    config.cpu_write_defer = graphics.cpu_write_queue ? VideoCore::FramePipeline::Mode::On
                                                      : VideoCore::FramePipeline::Mode::Off;
    config.gpu_fast_paths = graphics.gpu_fast_paths;
    config.cpu_write_all = true; // The queue's row queues every write: one switch.
    config.fixed_core_map = graphics.fixed_core_map;
    if (program_id == 0) return;
    const GameAdvancedGraphics& advanced = game.advanced;
    config.anisotropy = advanced.anisotropy;
    config.astc_drop_mip0 = !advanced.full_textures;
    if (advanced.texture_cap_mib != 0) config.texture_cap_mib = advanced.texture_cap_mib;
    config.gpu_accuracy = advanced.gpu_accuracy;
    config.pso_workers = advanced.shader_workers;
    config.console_mode = advanced.console_mode;
}

void ParseBootConfigFile(const std::string& install_path, BootConfig& config, u64 program_id) {
        // Memory keys: their own chain, ahead of the one below, which is as deep as
        // MSVC lets an else-if chain nest.
        const auto parse_memory_key = [&config](const std::string& line) {
            if (line == "small_textures=1" || line == "small_textures=0") {
                config.small_textures = line == "small_textures=1";
                WriteDiag("boot.cfg: " + line);
            } else if (line == "jit_thunks=1" || line == "jit_thunks=0") {
                config.jit_thunks = line == "jit_thunks=1";
                WriteDiag("boot.cfg: " + line);
            } else if (line == "jit_shared_cache=1" || line == "jit_shared_cache=0") {
                config.jit_shared_cache = line == "jit_shared_cache=1";
                WriteDiag("boot.cfg: " + line);
            } else if (line == "jit_expect_offset=1" || line == "jit_expect_offset=0") {
                config.jit_expect_offset = line == "jit_expect_offset=1";
                WriteDiag("boot.cfg: " + line);
            } else if (line == "icache_broadcast=1" || line == "icache_broadcast=0") {
                config.icache_broadcast = line == "icache_broadcast=1";
                WriteDiag("boot.cfg: " + line);
            } else if (line == "spare_heaps=1" || line == "spare_heaps=0") {
                config.spare_heaps = line == "spare_heaps=1";
                WriteDiag("boot.cfg: " + line);
            } else if (line == "buffer_heaps=1" || line == "buffer_heaps=0") {
                config.buffer_heaps = line == "buffer_heaps=1";
                WriteDiag("boot.cfg: " + line);
            } else if (line == "transfer_heaps=1" || line == "transfer_heaps=0") {
                config.transfer_heaps = line == "transfer_heaps=1";
                WriteDiag("boot.cfg: " + line);
            } else if (line.starts_with("buffer_heap_max_mib=")) {
                const auto value = line.substr(20);
                unsigned long parsed{};
                const auto result = std::from_chars(
                    value.data(), value.data() + value.size(), parsed);
                if (result.ec == std::errc{} &&
                    result.ptr == value.data() + value.size() && parsed >= 1 && parsed <= 16) {
                    config.buffer_heap_max_mib = static_cast<u32>(parsed);
                    WriteDiag("boot.cfg: " + line);
                } else {
                    WriteDiag("boot.cfg: invalid buffer_heap_max_mib, ignored");
                }
            } else if (line.starts_with("idle_heap_seconds=")) {
                const auto value = line.substr(18);
                unsigned long parsed{};
                const auto result = std::from_chars(
                    value.data(), value.data() + value.size(), parsed);
                if (result.ec == std::errc{} &&
                    result.ptr == value.data() + value.size() && parsed <= 600) {
                    config.idle_heap_seconds = static_cast<u32>(parsed);
                    WriteDiag("boot.cfg: " + line);
                } else {
                    WriteDiag("boot.cfg: invalid idle_heap_seconds, ignored");
                }
            } else if (line == "volumes_in_gpu_memory=1" || line == "volumes_in_gpu_memory=0") {
                config.volumes_in_gpu_memory = line == "volumes_in_gpu_memory=1";
                WriteDiag("boot.cfg: " + line);
            } else if (line.starts_with("volume_upload_mib=")) {
                const auto value = line.substr(18);
                unsigned long parsed{};
                const auto result = std::from_chars(
                    value.data(), value.data() + value.size(), parsed);
                if (result.ec == std::errc{} &&
                    result.ptr == value.data() + value.size() && parsed >= 1 && parsed <= 64) {
                    config.volume_upload_mib = static_cast<u32>(parsed);
                    WriteDiag("boot.cfg: " + line);
                } else {
                    WriteDiag("boot.cfg: invalid volume_upload_mib, ignored");
                }
            } else if (line == "cpu_texture_writes=1" ||
                       line == "cpu_texture_writes=0") {
                config.cpu_texture_writes = line == "cpu_texture_writes=1";
                WriteDiag("boot.cfg: " + line);
            } else if (line.starts_with("scratch_private=")) {
                config.scratch_private = static_cast<u32>(
                    std::strtoul(line.c_str() + sizeof("scratch_private=") - 1, nullptr, 10));
                WriteDiag("boot.cfg: " + line);
            } else if (line == "cached_staging=1" || line == "cached_staging=0") {
                config.cached_staging = line == "cached_staging=1";
                WriteDiag("boot.cfg: " + line);
            } else if (line.starts_with("heap_compaction_mib=")) {
                const auto value = line.substr(20);
                unsigned long parsed{};
                const auto result = std::from_chars(
                    value.data(), value.data() + value.size(), parsed);
                if (result.ec == std::errc{} &&
                    result.ptr == value.data() + value.size() && parsed <= 1024) {
                    config.heap_compaction_mib = static_cast<u32>(parsed);
                    WriteDiag("boot.cfg: heap compaction " + std::to_string(parsed) +
                              " MiB a frame");
                } else {
                    WriteDiag("boot.cfg: invalid heap_compaction_mib, ignored");
                }
            } else if (line == "gpu_unswizzle=1" || line == "gpu_unswizzle=0") {
                config.gpu_unswizzle = line == "gpu_unswizzle=1";
                WriteDiag("boot.cfg: " + line);
            } else if (line == "guest_swap=1" || line == "guest_swap=0") {
                config.guest_swap = line == "guest_swap=1";
                WriteDiag("boot.cfg: " + line);
            } else if (line == "memory_coordinator=1" ||
                       line == "memory_coordinator=0") {
                config.memory_coordinator = line == "memory_coordinator=1";
                WriteDiag("boot.cfg: " + line);
            } else if (line.starts_with("memory_coordinator_floor_mib=")) {
                config.memory_coordinator_floor_mib = std::clamp(
                    static_cast<u32>(std::strtoul(line.c_str() + 29, nullptr, 10)),
                    256U, 2048U);
                WriteDiag("boot.cfg: memory coordinator floor " +
                          std::to_string(config.memory_coordinator_floor_mib) + " MiB");
            } else if (line.starts_with("guest_swap_low_mib=")) {
                config.guest_swap_low_mib = std::clamp(
                    static_cast<u32>(std::strtoul(line.c_str() + 19, nullptr, 10)),
                    64U, 2048U);
                WriteDiag("boot.cfg: guest swap low " +
                          std::to_string(config.guest_swap_low_mib) + " MiB");
            } else if (line.starts_with("guest_swap_high_mib=")) {
                config.guest_swap_high_mib = std::clamp(
                    static_cast<u32>(std::strtoul(line.c_str() + 20, nullptr, 10)),
                    64U, 3072U);
                WriteDiag("boot.cfg: guest swap high " +
                          std::to_string(config.guest_swap_high_mib) + " MiB");
            } else if (line.starts_with("guest_swap_watch_mib=")) {
                config.guest_swap_watch_mib = std::clamp(
                    static_cast<u32>(std::strtoul(line.c_str() + 21, nullptr, 10)),
                    64U, 4096U);
                WriteDiag("boot.cfg: guest swap watch " +
                          std::to_string(config.guest_swap_watch_mib) + " MiB");
            } else if (line.starts_with("guest_swap_idle_ms=")) {
                config.guest_swap_idle_ms = std::clamp(
                    static_cast<u32>(std::strtoul(line.c_str() + 19, nullptr, 10)),
                    0U, 120000U);
                WriteDiag("boot.cfg: guest swap idle " +
                          std::to_string(config.guest_swap_idle_ms) + " ms");
            } else if (line.starts_with("guest_swap_probation_ms=")) {
                config.guest_swap_probation_ms = std::clamp(
                    static_cast<u32>(std::strtoul(line.c_str() + 24, nullptr, 10)),
                    50U, 60000U);
                WriteDiag("boot.cfg: guest swap probation " +
                          std::to_string(config.guest_swap_probation_ms) + " ms");
            } else if (line.starts_with("guest_swap_batch_mib=")) {
                config.guest_swap_batch_mib = std::clamp(
                    static_cast<u32>(std::strtoul(line.c_str() + 21, nullptr, 10)),
                    0U, 2048U);
                WriteDiag("boot.cfg: guest swap batch " +
                          std::to_string(config.guest_swap_batch_mib) + " MiB");
            } else if (line.starts_with("guest_swap_reserve_mib=")) {
                config.guest_swap_reserve_mib = std::clamp(
                    static_cast<u32>(std::strtoul(line.c_str() + 23, nullptr, 10)),
                    0U, 256U);
                WriteDiag("boot.cfg: guest swap reserve " +
                          std::to_string(config.guest_swap_reserve_mib) + " MiB");
            } else if (line.starts_with("guest_swap_fill_pages=")) {
                config.guest_swap_fill_pages = std::clamp(
                    static_cast<u32>(std::strtoul(line.c_str() + 22, nullptr, 10)),
                    1U, 16U);
                WriteDiag("boot.cfg: guest swap fill " +
                          std::to_string(config.guest_swap_fill_pages) + " pages");
            } else if (line == "guest_swap_prefetch=1" || line == "guest_swap_prefetch=0") {
                config.guest_swap_prefetch = line == "guest_swap_prefetch=1";
                WriteDiag("boot.cfg: " + line);
            } else if (line == "guest_swap_pause_hosts=1" ||
                       line == "guest_swap_pause_hosts=0") {
                config.guest_swap_pause_hosts = line == "guest_swap_pause_hosts=1";
            } else if (line == "guest_swap_pause_fill=1" ||
                       line == "guest_swap_pause_fill=0") {
                config.guest_swap_pause_fill = line == "guest_swap_pause_fill=1";
                WriteDiag("boot.cfg: " + line);
            } else if (line.starts_with("oom_reserve_mib=")) {
                config.oom_reserve_mib = std::clamp(
                    static_cast<u32>(std::strtoul(line.c_str() + 16, nullptr, 10)),
                    0U, 256U);
                WriteDiag("boot.cfg: driver memory reserve " +
                          std::to_string(config.oom_reserve_mib) + " MiB");
            } else {
                WriteDiag("boot.cfg: IGNORED unknown memory key " + line);
            }
        };
        const auto parse_pipeline_key = [&config](const std::string& line) {
            if (line == "async_pipelines=off") {
                config.async_pipelines = D3D12::AsyncPipelines::Off;
                WriteDiag("boot.cfg: " + line);
            } else if (line == "async_pipelines=balanced") {
                config.async_pipelines = D3D12::AsyncPipelines::Balanced;
                WriteDiag("boot.cfg: " + line);
            } else if (line == "async_pipelines=full") {
                config.async_pipelines = D3D12::AsyncPipelines::Full;
                WriteDiag("boot.cfg: " + line);
            } else if (line == "pso_blobs=1" || line == "pso_blobs=0") {
                config.pso_blobs = line == "pso_blobs=1";
                WriteDiag("boot.cfg: " + line);
            } else if (line.starts_with("wait_small_draws=")) {
                config.wait_small_draws = std::min(
                    static_cast<u32>(std::strtoul(line.c_str() + 17, nullptr, 10)),
                    1024U);
                WriteDiag("boot.cfg: draws of " +
                          std::to_string(config.wait_small_draws) +
                          " vertices or fewer wait for their pipeline");
            } else if (line.starts_with("pso_workers=")) {
                config.pso_workers = std::clamp(
                    static_cast<u32>(std::strtoul(line.c_str() + 12, nullptr, 10)),
                    1U, 8U);
                WriteDiag("boot.cfg: " + std::to_string(config.pso_workers) +
                          " pipeline build workers");
            } else if (line.starts_with("pso_boot_workers=")) {
                config.pso_boot_workers = std::clamp(
                    static_cast<u32>(std::strtoul(line.c_str() + 17, nullptr, 10)),
                    1U, 12U);
                WriteDiag("boot.cfg: " + std::to_string(config.pso_boot_workers) +
                          " loading screen pipeline workers");
            } else if (line.starts_with("pso_priority=")) {
                config.pso_priority = std::min(
                    static_cast<u32>(std::strtoul(line.c_str() + 13, nullptr, 10)), 4U);
                WriteDiag("boot.cfg: pipeline build base priority level " +
                          std::to_string(config.pso_priority));
            } else if (line.starts_with("pso_boost=")) {
                config.pso_boost = std::min(
                    static_cast<u32>(std::strtoul(line.c_str() + 10, nullptr, 10)), 4U);
                WriteDiag("boot.cfg: waited pipeline build priority level " +
                          std::to_string(config.pso_boost));
            } else if (line.starts_with("pso_defer=")) {
                config.pso_defer = line != "pso_defer=0";
                WriteDiag(config.pso_defer ? "boot.cfg: draws are recorded ahead of their pipelines"
                                           : "boot.cfg: draws wait for their pipelines");
            } else if (line.starts_with("pso_lend=")) {
                config.pso_lend = line != "pso_lend=0";
                WriteDiag(config.pso_lend ? "boot.cfg: waiters lend their CPUs to pipeline builds"
                                          : "boot.cfg: waiters keep their CPUs from pipeline builds");
            } else {
                WriteDiag("boot.cfg: IGNORED unknown pipeline key " + line);
            }
        };
        // GPU queue and rendering switches (a lambda of their own: the main chain
        // is at the compiler's nesting limit).
        const auto parse_render_key = [&config](const std::string& line) {
            // "name=0" or "name=1".
            const auto set_switch = [&line](std::string_view name, bool& value,
                                            std::string_view what) {
                if (line.size() != name.size() + 2 || !line.starts_with(name) ||
                    line[name.size()] != '=' ||
                    (line.back() != '0' && line.back() != '1')) {
                    return false;
                }
                value = line.back() == '1';
                WriteDiag("boot.cfg: " + std::string(what) + (value ? " on" : " off"));
                return true;
            };
            if (set_switch("present_queue", config.present_queue,
                           "present queue of its own") ||
                set_switch("depth_bias_round", config.depth_bias_round,
                           "depth bias rounding") ||
                set_switch("unorm_round", config.unorm_round,
                           "UNORM8 outputs rounded ties down") ||
                set_switch("cube_sanitize", config.cube_sanitize,
                           "cube directions sanitized") ||
                set_switch("half_ftz", config.half_ftz, "fp16 denormal flush") ||
                set_switch("a2c_shader", config.a2c_shader,
                           "alpha to coverage in the shader") ||
                set_switch("small_bc_palette", config.small_bc_palette,
                           "small BC1-3 with the guest palette") ||
                set_switch("bc_gpu_decode", config.bc_gpu_decode,
                           "decoded BC textures on the GPU") ||
                set_switch("not_zeroed_heaps", config.not_zeroed_heaps,
                           "heaps created without zeroing") ||
                set_switch("depth_bias_shader", config.depth_bias_shader,
                           "depth bias in the shader") ||
                set_switch("depth_bias_constants", config.depth_bias_constants,
                           "depth bias from root constants") ||
                set_switch("fsr_same_size", config.fsr_same_size,
                           "FSR on images of the screen's size") ||
                set_switch("scene_enlarge", config.scene_enlarge,
                           "FSR where the game enlarges its own picture") ||
                set_switch("memory_import_probe", config.memory_import_probe,
                           "memory import probe")) {
                return;
            }
            // "<name>=0|1|check": a mechanism off, on, or off with what it would do
            // counted.
            const auto set_mode = [&line](std::string_view name,
                                          VideoCore::FramePipeline::Mode& value,
                                          std::string_view what) {
                using VideoCore::FramePipeline::Mode;
                if (!line.starts_with(name) || line.size() <= name.size() ||
                    line[name.size()] != '=') {
                    return false;
                }
                const std::string_view arg = std::string_view(line).substr(name.size() + 1);
                if (arg == "0") {
                    value = Mode::Off;
                } else if (arg == "1") {
                    value = Mode::On;
                } else if (arg == "check") {
                    value = Mode::Check;
                } else {
                    return false;
                }
                WriteDiag("boot.cfg: " + std::string(what) +
                          (value == Mode::On      ? " on"
                           : value == Mode::Check ? " checked"
                                                  : " off"));
                return true;
            };
            if (set_mode("present_mailbox", config.present_mailbox,
                         "present mailbox") ||
                set_mode("vsync_nowait", config.vsync_nowait,
                         "vsync without waiting for the GPU thread") ||
                set_mode("swap_interval_hold", config.swap_interval_hold,
                         "swap interval 2 held against a passing 3") ||
                set_mode("pso_budget", config.pso_budget,
                         "pipeline wait budget per frame") ||
                set_mode("pso_loading", config.pso_loading,
                         "pipeline builds on loading screens") ||
                set_mode("cpu_write_defer", config.cpu_write_defer,
                         "guest CPU writes queued without the cache locks") ||
                set_mode("jit_read_table", config.jit_read_table,
                         "guest loads of GPU memory through a JIT load table")) {
                return;
            }
            if (line.starts_with("frame_gen=")) {
                const std::string value = line.substr(10);
                if (value == "off" || value == "0") {
                    config.frame_gen = D3D12::FrameGenMode::Off;
                } else if (value == "auto" || value == "1") {
                    config.frame_gen = D3D12::FrameGenMode::Auto;
                } else if (value == "30") {
                    config.frame_gen = D3D12::FrameGenMode::Target30;
                } else if (value == "60") {
                    config.frame_gen = D3D12::FrameGenMode::Target60;
                } else {
                    WriteDiag("boot.cfg: invalid frame_gen (off, auto, 30, 60), ignored");
                    return;
                }
                WriteDiag("boot.cfg: frame generation " + value);
            } else if (line == "border_color=exact" || line == "border_color=8bit" ||
                       line == "border_color=bw") {
                config.border_color = line == "border_color=8bit" ? 1
                                      : line == "border_color=bw" ? 2
                                                                  : 0;
                WriteDiag("boot.cfg: sampler border colors " + line.substr(13));
            } else {
                WriteDiag("boot.cfg: IGNORED unknown render key " + line);
            }
        };
        std::ifstream cfg{install_path + "\\boot.cfg"};
        for (std::string line; std::getline(cfg, line);) {
            // "@<title id> key=value": the key for that game alone. Games differ in which
            // emulated core sets their frame and in how they pace it, and one boot.cfg serves
            // every game of the library.
            if (line.starts_with('@')) {
                const std::size_t separator = line.find(' ');
                const char* const id_begin = line.data() + 1;
                const char* const id_end =
                    line.data() + (separator == std::string::npos ? line.size() : separator);
                u64 title_id{};
                const auto parsed_id = std::from_chars(id_begin, id_end, title_id, 16);
                if (separator == std::string::npos || parsed_id.ec != std::errc{} ||
                    parsed_id.ptr != id_end) {
                    WriteDiag("boot.cfg: IGNORED bad game line " + line);
                    continue;
                }
                if (title_id != program_id) {
                    continue;
                }
                line.erase(0, separator + 1);
                WriteDiag("boot.cfg: for this game: " + line);
            }
            // Outside the chain below, which is at the compiler's nesting limit.
            if (line.starts_with("guest_lock_spin_us=")) {
                const std::string_view value = std::string_view{line}.substr(19);
                u32 parsed{};
                const auto result =
                    std::from_chars(value.data(), value.data() + value.size(), parsed);
                if (result.ec == std::errc{} && result.ptr == value.data() + value.size() &&
                    parsed <= 2000) {
                    config.guest_lock_spin_us = parsed;
                    WriteDiag("boot.cfg: a guest core tries a taken cache lock again for " +
                              std::to_string(parsed) + " us before it blocks");
                } else {
                    WriteDiag("boot.cfg: invalid guest_lock_spin_us (0-2000), ignored");
                }
                continue;
            }
            if (line.starts_with("pso_boot_max=")) {
                const std::string_view value = std::string_view{line}.substr(13);
                u32 parsed{};
                const auto result =
                    std::from_chars(value.data(), value.data() + value.size(), parsed);
                if (result.ec == std::errc{} && result.ptr == value.data() + value.size() &&
                    parsed <= 16384) {
                    config.pso_boot_max = parsed;
                    WriteDiag("boot.cfg: at most " + std::to_string(parsed) +
                              " pipelines of earlier sessions built at boot");
                } else {
                    WriteDiag("boot.cfg: invalid pso_boot_max (0-16384), ignored");
                }
                continue;
            }
            if (line.starts_with("pso_prewarm_free_mib=") ||
                line.starts_with("texture_pressure_mib=")) {
                const bool prewarm = line.starts_with("pso_");
                const std::string_view value =
                    std::string_view{line}.substr(line.find('=') + 1);
                const u32 lowest = prewarm ? 512 : 448;
                const u32 highest = prewarm ? 4096 : 1536;
                u32 parsed{};
                const auto result =
                    std::from_chars(value.data(), value.data() + value.size(), parsed);
                if (result.ec == std::errc{} && result.ptr == value.data() + value.size() &&
                    parsed >= lowest && parsed <= highest) {
                    (prewarm ? config.pso_prewarm_free_mib : config.texture_pressure_mib) = parsed;
                    WriteDiag("boot.cfg: " + line);
                } else {
                    WriteDiag("boot.cfg: IGNORED out of range " + line);
                }
                continue;
            }
            if (line == "jit_profile_release=0" || line == "jit_profile_release=1") {
                config.jit_profile_release = line.back() == '1';
                WriteDiag("boot.cfg: " + line);
                continue;
            }
            if (line == "readback_log=0" || line == "readback_log=1") {
                config.readback_log = line.back() == '1';
                WriteDiag(std::string{"boot.cfg: sampled log lines of GPU downloads "} +
                          (config.readback_log ? "on" : "off"));
                continue;
            }
            if (line == "jit_lock_no_trim=0" || line == "jit_lock_no_trim=1") {
                config.jit_lock_no_trim = line.back() == '1';
                WriteDiag(std::string{"boot.cfg: locking JIT code keeps the working set "} +
                          (config.jit_lock_no_trim ? "on" : "off"));
                continue;
            }
            if (line.starts_with("guest_clock_scale=")) {
                const std::string_view value = std::string_view{line}.substr(18);
                u32 parsed{};
                const auto result = std::from_chars(value.data(), value.data() + value.size(), parsed);
                if (result.ec == std::errc{} && result.ptr == value.data() + value.size() &&
                    parsed >= 50 && parsed <= 100) {
                    config.guest_clock_percent = parsed;
                    WriteDiag("boot.cfg: guest clock at " + std::to_string(parsed) + " %");
                } else {
                    WriteDiag("boot.cfg: invalid guest_clock_scale (50-100), ignored");
                }
                continue;
            }
            if (line.starts_with("guest_clock_help=")) {
                const std::string_view value = std::string_view{line}.substr(17);
                const char* const end = value.data() + value.size();
                Core::Timing::FrameRateHelp::Rules rules{};
                const auto first = std::from_chars(value.data(), end, rules.slower_percent);
                const bool pair = first.ec == std::errc{} && first.ptr != end && *first.ptr == ',';
                const auto second = pair ? std::from_chars(first.ptr + 1, end, rules.near_percent)
                                         : first;
                const auto sound = [](u32 percent) { return percent >= 40 && percent <= 100; };
                if (value == "0") {
                    config.guest_clock_help = {};
                    WriteDiag("boot.cfg: guest clock helps no frame rate");
                } else if (pair && second.ec == std::errc{} && second.ptr == end &&
                           sound(rules.slower_percent) && sound(rules.near_percent)) {
                    config.guest_clock_help = rules;
                    WriteDiag("boot.cfg: guest clock at " + std::to_string(rules.slower_percent) +
                              " % while a game at a slower rate could do better, " +
                              std::to_string(rules.near_percent) + " % while it only just does");
                } else {
                    WriteDiag("boot.cfg: invalid guest_clock_help (0 or 40-100,40-100), ignored");
                }
                continue;
            }
            if (line == "guest_clock_follow_interval=0" || line == "guest_clock_follow_interval=1") {
                config.guest_clock_follow_interval = line.back() == '1';
                WriteDiag(std::string{"boot.cfg: guest clock lateness forgotten when the game "
                                      "raises its frame rate "} +
                          (config.guest_clock_follow_interval ? "on" : "off"));
                continue;
            }
            if (line.starts_with("actor_distance=")) {
                namespace Actors = FileSys::ActorDistance;
                const std::string value = line.substr(15);
                const auto percents =
                    Actors::Parse(value, Actors::MIN_PERCENT, Actors::MAX_PERCENT);
                if (percents) {
                    config.actor_distance.percents = *percents;
                    WriteDiag("boot.cfg: distance of animals, enemies and objects at " + value +
                              " % of the game's");
                } else {
                    WriteDiag("boot.cfg: invalid actor_distance (three percents of 100-300: "
                              "animals,enemies,objects), ignored");
                }
                continue;
            }
            if (line.starts_with("placement_help=")) {
                const std::string value = line.substr(15);
                if (value == "0") {
                    config.placement_help.clear();
                    WriteDiag("boot.cfg: placement help off");
                } else if (auto names = Core::Placement::Helper::Parse(value)) {
                    config.placement_help = std::move(*names);
                    WriteDiag("boot.cfg: " + value + "... show up by their distance alone");
                } else {
                    WriteDiag("boot.cfg: invalid placement_help (starts of names of four letters "
                              "or more, or 0), ignored");
                }
                continue;
            }
            if (line.starts_with("wake_distance=")) {
                const std::string value = line.substr(14);
                if (value == "0") {
                    config.wake_distance.clear();
                    WriteDiag("boot.cfg: creatures wake at the game's own distance");
                } else if (auto rules = Core::Placement::WakeDistance::Parse(value)) {
                    config.wake_distance = std::move(*rules);
                    WriteDiag("boot.cfg: creatures wake at this percent of the game's distance: " +
                              value);
                } else {
                    WriteDiag("boot.cfg: invalid wake_distance (Start_of_name:100-300,... or 0), ignored");
                }
                continue;
            }
            if (line.starts_with("actor_first_px=")) {
                namespace Actors = FileSys::ActorDistance;
                const std::string value = line.substr(15);
                const auto pixels = Actors::Parse(value, Actors::MIN_PIXELS, Actors::MAX_PIXELS);
                if (pixels) {
                    config.actor_distance.first_pixels = *pixels;
                    WriteDiag("boot.cfg: animals, enemies and objects first seen at most " + value +
                              " lines tall");
                } else {
                    WriteDiag("boot.cfg: invalid actor_first_px (three heights of 6-200 lines: "
                              "animals,enemies,objects), ignored");
                }
                continue;
            }
            if (line == "provoking_by_index=0" || line == "provoking_by_index=1") {
                config.provoking_by_index = line.back() == '1';
                WriteDiag(std::string{"boot.cfg: flat inputs of a triangle's last vertex through "} +
                          (config.provoking_by_index ? "the order of the indices"
                                                     : "a generated geometry stage"));
                continue;
            }
            if (line == "pipeline_share=0" || line == "pipeline_share=1") {
                config.pipeline_share = line.back() == '1';
                WriteDiag(std::string{"boot.cfg: pipelines that only repeat one share it "} +
                          (config.pipeline_share ? "on" : "off"));
                continue;
            }
            if (line.starts_with("visible_tests=")) {
                const char* cursor = line.c_str() + 14;
                for (char* end{}; *cursor != '\0'; cursor = *end == ',' ? end + 1 : end) {
                    const u64 hash = std::strtoull(cursor, &end, 16);
                    if (end == cursor) {
                        break;
                    }
                    D3D12::SetVisibleTest(hash);
                }
                WriteDiag("boot.cfg: always visible, the tests drawn with " + line.substr(14));
                continue;
            }
            if (line.starts_with("actor_distance_floor=")) {
                const float parsed = std::strtof(line.c_str() + 21, nullptr);
                if (parsed == 0.0f || (parsed >= 0.5f && parsed <= 2.0f &&
                                       Loader::DistanceFloor::Immediate(parsed))) {
                    config.actor_distance_floor = parsed;
                    WriteDiag("boot.cfg: " + line);
                } else {
                    WriteDiag("boot.cfg: invalid " + line + " (0, or sixteenths and eighths from "
                              "0.5 to 2), ignored");
                }
                continue;
            }
            if (line.starts_with("guest_code_refs=")) {
                config.guest_code_refs = line.substr(16);
                WriteDiag("boot.cfg: the game's code around " + config.guest_code_refs +
                          " goes to the log");
                continue;
            }
            if (line.starts_with("guest_clock_frame_ms=")) {
                const std::string_view value = std::string_view{line}.substr(21);
                u32 parsed{};
                const auto result =
                    std::from_chars(value.data(), value.data() + value.size(), parsed);
                if (result.ec == std::errc{} && result.ptr == value.data() + value.size() &&
                    (parsed == 0 || (parsed >= 20 && parsed <= 60))) {
                    config.guest_clock_frame_ms = parsed;
                    WriteDiag("boot.cfg: guest clock waits for frames over " +
                              std::to_string(parsed) + " ms (0: never)");
                } else {
                    WriteDiag("boot.cfg: invalid guest_clock_frame_ms (0, 20-60), ignored");
                }
                continue;
            }
            // The least anisotropic filtering for this game; its own menu row may ask for more.
            if (line == "anisotropy=2" || line == "anisotropy=4" || line == "anisotropy=8" ||
                line == "anisotropy=16") {
                using Mode = Settings::AnisotropyMode;
                const Mode asked = line == "anisotropy=2"   ? Mode::X2
                                   : line == "anisotropy=4" ? Mode::X4
                                   : line == "anisotropy=8" ? Mode::X8
                                                            : Mode::X16;
                if (static_cast<int>(asked) > static_cast<int>(config.anisotropy)) {
                    config.anisotropy = asked;
                }
                WriteDiag("boot.cfg: at least " + line.substr(11) + "x anisotropic filtering");
                continue;
            }
            if (line == "pso_budget_slack=0" || line == "pso_budget_slack=1") {
                config.pso_budget_slack = line.back() == '1';
                WriteDiag(std::string{"boot.cfg: pipeline wait budget "} +
                          (config.pso_budget_slack ? "within the GPU thread's idle time"
                                                   : "the same in every frame"));
                continue;
            }
            if (line == "coordinator_free_first=0" || line == "coordinator_free_first=1") {
                config.coordinator_free_first = line.back() == '1';
                WriteDiag(std::string{"boot.cfg: a stalled guest gets "} +
                          (config.coordinator_free_first ? "free memory" : "the textures' memory") +
                          " first");
                continue;
            }
            if (line.starts_with("texture_save_idle_s=")) {
                const std::string_view value = std::string_view{line}.substr(line.find('=') + 1);
                u32 parsed{};
                const auto result =
                    std::from_chars(value.data(), value.data() + value.size(), parsed);
                if (result.ec == std::errc{} && result.ptr == value.data() + value.size() &&
                    parsed <= 600U) {
                    config.texture_save_idle_s = parsed;
                    WriteDiag("boot.cfg: " + line);
                } else {
                    WriteDiag("boot.cfg: IGNORED out of range " + line);
                }
                continue;
            }
            if (line.starts_with("texture_idle_s=") || line.starts_with("system_trim_free_mib=")) {
                const bool idle = line.starts_with("texture_idle_s=");
                const std::string_view value = std::string_view{line}.substr(line.find('=') + 1);
                u32 parsed{};
                const auto result =
                    std::from_chars(value.data(), value.data() + value.size(), parsed);
                if (result.ec == std::errc{} && result.ptr == value.data() + value.size() &&
                    parsed <= (idle ? 3600U : 640U)) {
                    (idle ? config.texture_idle_s : config.system_trim_free_mib) = parsed;
                    WriteDiag("boot.cfg: " + line);
                } else {
                    WriteDiag("boot.cfg: IGNORED out of range " + line);
                }
                continue;
            }
            if (line == "texture_age_by_time=0" || line == "texture_age_by_time=1") {
                config.texture_age_by_time = line.back() == '1';
                WriteDiag(std::string{"boot.cfg: idle textures kept for as many "} +
                          (config.texture_age_by_time ? "seconds in a slow game as at 30 fps"
                                                      : "frames whatever the speed"));
                continue;
            }
            if (line == "texture_evict_by_need=0" || line == "texture_evict_by_need=1") {
                config.texture_evict_by_need = line.back() == '1';
                WriteDiag(std::string{"boot.cfg: short of memory, unused textures go "} +
                          (config.texture_evict_by_need ? "sooner the more is missing"
                                                        : "after two seconds"));
                continue;
            }
            if (line.starts_with("texture_large_keep_s=")) {
                config.texture_large_keep_s = (std::min)(
                    static_cast<u32>(std::strtoul(line.c_str() + 21, nullptr, 10)), 600u);
                WriteDiag("boot.cfg: large textures kept " +
                          std::to_string(config.texture_large_keep_s) + " s after their last use");
                continue;
            }
            if (line.starts_with("core_hot_spots=")) {
                config.core_hot_spots = (std::min)(
                    static_cast<u32>(std::strtoul(line.c_str() + 15, nullptr, 10)), 60u);
                if (const size_t comma = line.find(','); comma != std::string::npos) {
                    config.core_hot_spots_draws = static_cast<u32>(
                        std::strtoul(line.c_str() + comma + 1, nullptr, 10));
                }
                WriteDiag("boot.cfg: emulated cores and GPU thread sampled in " +
                          std::to_string(config.core_hot_spots) + " bursts of a second, past " +
                          std::to_string(config.core_hot_spots_draws) + " draws a frame");
                continue;
            }
            if (line.starts_with("gpu_steps=")) {
                char* end = nullptr;
                config.gpu_steps =
                    (std::min)(static_cast<u32>(std::strtoul(line.c_str() + 10, &end, 10)), 100u);
                if (*end == ',') {
                    config.gpu_steps_ms =
                        (std::min)(static_cast<u32>(std::strtoul(end + 1, nullptr, 10)), 100u);
                }
                WriteDiag("boot.cfg: " + std::to_string(config.gpu_steps) +
                          " frames of " + std::to_string(config.gpu_steps_ms) +
                          " ms or more on the GPU timed step by step");
                continue;
            }
            if (line.starts_with("gpu_hot_spots=")) {
                config.gpu_hot_spots = (std::min)(
                    static_cast<u32>(std::strtoul(line.c_str() + 14, nullptr, 10)), 60u);
                WriteDiag("boot.cfg: GPU thread sampled in " +
                          std::to_string(config.gpu_hot_spots) + " bursts of a second");
                continue;
            }
            if (line == "anisotropy_masks=0" || line == "anisotropy_masks=1") {
                config.anisotropy_masks = line.back() == '1';
                WriteDiag(std::string{"boot.cfg: masks and normal maps filtered "} +
                          (config.anisotropy_masks ? "like the world's other textures"
                                                   : "as the game asks"));
                continue;
            }
            if (line.starts_with("color_feedback_mib=")) {
                const u32 mib = static_cast<u32>(std::strtoul(line.c_str() + 19, nullptr, 10));
                if (mib >= 64 && mib <= 2048) {
                    config.color_feedback_mib = mib;
                    WriteDiag("boot.cfg: up to " + std::to_string(mib) +
                              " MiB a frame of copies for draws that sample their own target");
                } else {
                    WriteDiag("boot.cfg: invalid color_feedback_mib (64-2048), ignored");
                }
                continue;
            }
            if (line.starts_with("texture_lod_bias=")) {
                const f32 bias = std::strtof(line.c_str() + 17, nullptr);
                if (bias >= -1.0f && bias <= 0.0f) {
                    config.texture_lod_bias = bias;
                    WriteDiag("boot.cfg: level of detail of the world's textures " +
                              std::to_string(bias));
                } else {
                    WriteDiag("boot.cfg: invalid texture_lod_bias (-1 to 0), ignored");
                }
                continue;
            }
            if (line.starts_with("gpu_profile_every=")) {
                const u32 frames = static_cast<u32>(std::strtoul(line.c_str() + 18, nullptr, 10));
                config.gpu_profile_every = frames == 0 ? 0 : (std::max)(frames, 30u);
                WriteDiag("boot.cfg: draw phases timed in one heavy frame of " +
                          std::to_string(config.gpu_profile_every));
                continue;
            }
            if (line == "large_blocks=0" || line == "large_blocks=1") {
                AllocWatch::TrackLarge(line.back() == '1');
                WriteDiag("boot.cfg: " + line);
                continue;
            }
            if (line.starts_with("pad_sample_ms=")) {
                config.pad_sample_ms = (std::min)(
                    static_cast<u32>(std::strtoul(line.c_str() + 14, nullptr, 10)), 16u);
                WriteDiag("boot.cfg: " + line);
                continue;
            }
            if (line == "pad_log=0" || line == "pad_log=1") {
                config.pad_log = line.back() == '1';
                WriteDiag("boot.cfg: " + line);
                continue;
            }
            if (line == "texture_view_users=0" || line == "texture_view_users=1") {
                config.texture_view_users = line.back() == '1';
                WriteDiag("boot.cfg: " + line);
                continue;
            }
            if (line == "indirect_direct=0" || line == "indirect_direct=1") {
                config.indirect_direct = line.back() == '1';
                WriteDiag("boot.cfg: " + line);
                continue;
            }
            if (line == "uniform_exact=0" || line == "uniform_exact=1") {
                config.uniform_exact = line.back() == '1';
                WriteDiag("boot.cfg: " + line);
                continue;
            }
            if (line == "memory_census=0" || line == "memory_census=1") {
                config.memory_census = line.back() == '1';
                WriteDiag("boot.cfg: " + line);
                continue;
            }
            if (line == "guest_lend_core=open") {
                config.guest_lend.wait_ms = Kernel::CoreLending::TICK_MS;
                config.guest_lend.open = true;
                WriteDiag("boot.cfg: " + line);
                continue;
            }
            if (line.starts_with("guest_lend_core=")) {
                // Milliseconds a background thread waits for its core before it gets core 3, how
                // long it may keep it, and the pause after a loan cut short. 0 turns it off.
                std::array<u32, 3> ms{0, 30, 20};
                const char* at = line.c_str() + line.find('=') + 1;
                for (u32& value : ms) {
                    char* end = nullptr;
                    const unsigned long parsed = std::strtoul(at, &end, 10);
                    if (end == at) {
                        break;
                    }
                    value = static_cast<u32>((std::min)(parsed, 2000UL));
                    if (*end != ',') {
                        break;
                    }
                    at = end + 1;
                }
                config.guest_lend.wait_ms = ms[0];
                config.guest_lend.open = false;
                config.guest_lend.run_ms = (std::max)(ms[1], Kernel::CoreLending::TICK_MS);
                config.guest_lend.rest_ms = ms[2];
                WriteDiag("boot.cfg: " + line);
                continue;
            }
            if (line.starts_with("guest_lend_priority=")) {
                char* end = nullptr;
                const unsigned long least =
                    std::strtoul(line.c_str() + line.find('=') + 1, &end, 10);
                const unsigned long most = *end == ',' ? std::strtoul(end + 1, nullptr, 10) : 63UL;
                config.guest_lend.least_priority =
                    static_cast<s32>(std::clamp(least, 30UL, 63UL));
                config.guest_lend.most_priority = static_cast<s32>(std::clamp(most, 30UL, 63UL));
                WriteDiag("boot.cfg: " + line);
                continue;
            }
            if (line.starts_with("guest_threads_every=")) {
                const unsigned long parsed =
                    std::strtoul(line.substr(line.find('=') + 1).c_str(), nullptr, 10);
                if (parsed == 0 || (parsed >= 15 && parsed <= 600)) {
                    config.guest_threads_every = static_cast<u32>(parsed);
                }
                WriteDiag("boot.cfg: the game's threads every " +
                          std::to_string(config.guest_threads_every) + " s");
                continue;
            }
            if (line == "fault_parts=0" || line == "fault_parts=1") {
                config.fault_parts = line.back() == '1';
                WriteDiag(std::string{"boot.cfg: page faults counted by kind of work "} +
                          (config.fault_parts ? "on" : "off"));
                continue;
            }
            if (line == "tiny_reads_exact=0" || line == "tiny_reads_exact=1") {
                config.tiny_reads_exact = line.back() == '1';
                WriteDiag(std::string{"boot.cfg: exact reads of render targets of a few texels "} +
                          (config.tiny_reads_exact ? "on" : "off"));
                continue;
            }
            if (line.starts_with("gpu_capture_text_mib=")) {
                const u32 capture_mib =
                    static_cast<u32>(std::strtoul(line.c_str() + 21, nullptr, 10));
                if (capture_mib >= 1 && capture_mib <= 64) {
                    config.material_capture_text_mib = capture_mib;
                    WriteDiag("boot.cfg: graphics capture text up to " +
                              std::to_string(capture_mib) + " MiB");
                } else {
                    WriteDiag("boot.cfg: invalid gpu_capture_text_mib (1-64), ignored");
                }
                continue;
            }
            if (line == "gpu_capture_thumbs=0" || line == "gpu_capture_thumbs=1") {
                config.material_capture_thumbs = line.back() == '1';
                WriteDiag(std::string{"boot.cfg: graphics capture pictures in the log: "} +
                          (config.material_capture_thumbs ? "on" : "off"));
                continue;
            }
            if (line == "color_feedback=0" || line == "color_feedback=1") {
                config.color_feedback = line.back() == '1';
                WriteDiag(std::string{"boot.cfg: draws that sample their own colour target read "} +
                          (config.color_feedback ? "a copy" : "it in place"));
                continue;
            }
            if (line == "wait_indexed_passes=0" || line == "wait_indexed_passes=1") {
                config.wait_indexed_passes = line.back() == '1';
                WriteDiag(std::string{"boot.cfg: indexed full-screen passes wait for their "
                                      "pipeline: "} +
                          (config.wait_indexed_passes ? "on" : "off"));
                continue;
            }
            if (line == "wait_recurrent_targets=0" || line == "wait_recurrent_targets=1") {
                config.wait_recurrent_targets = line.back() == '1';
                WriteDiag(std::string{"boot.cfg: targets redrawn all the time wait for their first "
                                      "pipeline: "} +
                          (config.wait_recurrent_targets ? "on" : "off"));
                continue;
            }
            if (line == "gpu_capture_inputs=0" || line == "gpu_capture_inputs=1") {
                config.material_capture_inputs = line.back() == '1';
                WriteDiag(std::string{"boot.cfg: graphics capture reads sampled inputs back: "} +
                          (config.material_capture_inputs ? "on" : "off"));
                continue;
            }
            if (line.starts_with("gpu_capture_frames=")) {
                config.material_capture_frames = static_cast<u32>(std::strtoul(line.c_str() + 19, nullptr, 10));
                WriteDiag("boot.cfg: graphics capture spans " +
                          std::to_string(config.material_capture_frames) + " new guest frames");
                continue;
            }
            if (line.starts_with("gpu_capture_ps=")) {
                // Hex pixel shader hashes, separated by ':' (deploy splits boot.cfg on commas).
                config.full_gpu_capture_ps.clear();
                std::string_view rest{line};
                rest.remove_prefix(15);
                while (!rest.empty() && config.full_gpu_capture_ps.size() < 8) {
                    const std::size_t end = rest.find_first_of(":;+ ");
                    const std::string_view token = rest.substr(0, end);
                    u64 hash = 0;
                    const auto [ptr, ec] = std::from_chars(token.data(), token.data() + token.size(), hash, 16);
                    if (ec == std::errc{} && hash != 0) config.full_gpu_capture_ps.push_back(hash);
                    if (end == std::string_view::npos) break;
                    rest.remove_prefix(end + 1);
                }
                WriteDiag("boot.cfg: full capture limited to " +
                          std::to_string(config.full_gpu_capture_ps.size()) + " pixel shaders");
                continue;
            }
            if (line == "glitch_hunt_menu=1") {
                config.glitch_hunt_menu = true;
                WriteDiag("boot.cfg: geometry glitch hunt menu enabled");
                continue;
            }
            if (line == "jit_lock_exec=0") {
                config.jit_lock_exec = false;
                WriteDiag("boot.cfg: JIT code locked through its write view only");
                continue;
            }
            if (line == "pso_menu=1") {
                config.pso_menu = true;
                WriteDiag("boot.cfg: waited pipeline build priority row in the quick menu");
                continue;
            }
            if (line == "geo_hunt=1") {
                config.geo_hunt = true;
                WriteDiag("boot.cfg: geometry hunt enabled");
                continue;
            }
            if (line == "geo_oob=0") {
                config.geo_oob = false;
                WriteDiag("boot.cfg: out-of-range index check off");
                continue;
            }
            if (line == "geo_oob_fix=0") {
                config.geo_oob_fix = false;
                WriteDiag("boot.cfg: out-of-range triangles drawn as they are");
                continue;
            }
            if (line.starts_with("geo_hunt_check_kb=") || line.starts_with("geo_hunt_upload_kb=")) {
                const bool check = line.starts_with("geo_hunt_check_kb=");
                u32 value{};
                try {
                    value = static_cast<u32>(std::stoul(line.substr(line.find('=') + 1)));
                } catch (...) {
                    value = 0;
                }
                (check ? config.geo_hunt_check_kb : config.geo_hunt_upload_kb) = value;
                WriteDiag(std::string{"boot.cfg: geometry hunt "} + (check ? "check" : "upload") +
                          " budget KiB " + std::to_string(value));
                continue;
            }
            if (line.starts_with("glitch_frames=")) {
                try {
                    config.glitch_frames = static_cast<u32>(std::stoul(line.substr(14)));
                } catch (...) {
                    config.glitch_frames = 0;
                }
                WriteDiag("boot.cfg: glitch capture frames " + std::to_string(config.glitch_frames));
                continue;
            }
            if (line == "shuffle_wave_uniform=0" || line == "shuffle_wave_uniform=1") {
                config.shuffle_wave_uniform = line.back() == '1';
                WriteDiag(std::string{"boot.cfg: shuffle_wave_uniform "} +
                          (config.shuffle_wave_uniform ? "on" : "off"));
                continue;
            }
            if (line == "bc_3d=decode" || line == "bc_3d=hdr" || line == "bc_3d=native") {
                config.bc_3d_mode = line == "bc_3d=decode" ? 2 : line == "bc_3d=hdr" ? 1 : 0;
                WriteDiag(std::string{"boot.cfg: D3D12 block-compressed 3D textures "} +
                          (config.bc_3d_mode == 2   ? "decoded on the CPU"
                           : config.bc_3d_mode == 1 ? "decoded on the CPU when BC6H"
                                                    : "stay compressed"));
                continue;
            }
            if (line == "bc_array_alias=0" || line == "bc_array_alias=1" ||
                line == "bc_array_alias=2") {
                config.bc_array_alias = static_cast<u8>(line.back() - '0');
                WriteDiag(std::string{"boot.cfg: D3D12 BC array alias "} + line.back());
                continue;
            }
            if (line == "rom_learn=0" || line == "rom_learn=1") {
                config.rom_learn = line.back() == '1';
                WriteDiag(std::string{"boot.cfg: ROM learned read-ahead "} +
                          (config.rom_learn ? "on" : "off"));
                continue;
            }
            if (line == "core_nudge_follow=0" || line == "core_nudge_follow=1") {
                config.core_nudge_follow = line.back() == '1';
                WriteDiag(std::string{"boot.cfg: core nudge counts lateness from the game's frame "
                                      "rate "} +
                          (config.core_nudge_follow ? "on" : "off"));
                continue;
            }
            if (line == "core_nudge=0" || line == "core_nudge=1") {
                config.core_nudge = line.back() == '1';
                WriteDiag(std::string{"boot.cfg: core nudge "} + (config.core_nudge ? "on" : "off"));
                continue;
            }
            if (line.starts_with("core_nudge_ms=")) {
                const unsigned long parsed =
                    std::strtoul(line.substr(line.find('=') + 1).c_str(), nullptr, 10);
                if (parsed >= 10 && parsed <= 100) {
                    config.core_nudge_ms = static_cast<u32>(parsed);
                } else {
                    WriteDiag("boot.cfg: invalid " + line + " (10-100), ignored");
                }
                continue;
            }
            if (line.starts_with("coordinator_stall_on_ms=") ||
                line.starts_with("coordinator_stall_off_ms=") ||
                line.starts_with("coordinator_grace_ms=")) {
                const std::string key = line.substr(0, line.find('='));
                const unsigned long parsed =
                    std::strtoul(line.substr(line.find('=') + 1).c_str(), nullptr, 10);
                const bool grace = key == "coordinator_grace_ms";
                if ((grace && parsed <= 60000) || (!grace && parsed <= 1000)) {
                    const u32 value = static_cast<u32>(parsed);
                    if (key == "coordinator_stall_on_ms") {
                        config.coordinator_stall_on_ms = value;
                    } else if (key == "coordinator_stall_off_ms") {
                        config.coordinator_stall_off_ms = value;
                    } else {
                        config.coordinator_grace_ms = value;
                    }
                    WriteDiag("boot.cfg: memory coordinator " + key.substr(12) + " " +
                              std::to_string(value));
                } else {
                    WriteDiag("boot.cfg: invalid " + line + ", ignored");
                }
                continue;
            }
            if (line.starts_with("texture_reload_keep_s=")) {
                const unsigned long parsed =
                    std::strtoul(line.substr(line.find('=') + 1).c_str(), nullptr, 10);
                if (parsed <= 600) {
                    config.texture_reload_keep_s = static_cast<u32>(parsed);
                    WriteDiag("boot.cfg: textures made again after an eviction kept " +
                              std::to_string(parsed) + " s");
                } else {
                    WriteDiag("boot.cfg: invalid " + line + " (0-600), ignored");
                }
                continue;
            }
            if (line.starts_with("scratch_release_s=")) {
                const unsigned long parsed =
                    std::strtoul(line.substr(line.find('=') + 1).c_str(), nullptr, 10);
                if (parsed <= 600) {
                    config.scratch_release_s = static_cast<u32>(parsed);
                    WriteDiag("boot.cfg: texture upload scratch given back after " +
                              std::to_string(parsed) + " s unused");
                } else {
                    WriteDiag("boot.cfg: invalid " + line + " (0-600), ignored");
                }
                continue;
            }
            if (line == "guest_swap_pause_io=0" || line == "guest_swap_pause_io=1") {
                config.guest_swap_pause_skip_io = line.back() == '1';
                WriteDiag(std::string{"boot.cfg: guest swap pauses skip threads in disk reads "} +
                          (config.guest_swap_pause_skip_io ? "on" : "off"));
                continue;
            }
            if (line == "guest_swap_prefault=0" || line == "guest_swap_prefault=1") {
                config.guest_swap_prefault = line.back() == '1';
                WriteDiag(std::string{"boot.cfg: guest swap ranges read back before uploads "} +
                          (config.guest_swap_prefault ? "on" : "off"));
                continue;
            }
            if (line == "readback_keep=0" || line == "readback_keep=1") {
                config.readback_keep = line.back() == '1';
                WriteDiag(std::string{"boot.cfg: small readback buffers kept "} +
                          (config.readback_keep ? "on" : "off"));
                continue;
            }
            if (line == "astc_batch=0" || line == "astc_batch=1") {
                config.astc_batch = line.back() == '1';
                WriteDiag(std::string{"boot.cfg: ASTC GPU uploads in batches of bands "} +
                          (config.astc_batch ? "on" : "off"));
                continue;
            }
            if (line == "buffer_recycle=0" || line == "buffer_recycle=1") {
                config.buffer_recycle = line.back() == '1';
                WriteDiag(std::string{"boot.cfg: cache buffers recycled by near size "} +
                          (config.buffer_recycle ? "on" : "off"));
                continue;
            }
            if (line == "buffer_spares=0" || line == "buffer_spares=1") {
                config.buffer_spares = line.back() == '1';
                WriteDiag(std::string{"boot.cfg: cache buffers made ahead "} +
                          (config.buffer_spares ? "on" : "off"));
                continue;
            }
            if (line == "volume_slices=0" || line == "volume_slices=1") {
                config.volume_slices = line.back() == '1';
                WriteDiag(std::string{"boot.cfg: streamed volumes unswizzled by slices "} +
                          (config.volume_slices ? "on" : "off"));
                continue;
            }
            if (line.starts_with("cpu_write_queue_entries=")) {
                const unsigned long parsed =
                    std::strtoul(line.substr(line.find('=') + 1).c_str(), nullptr, 10);
                if (parsed >= 1024 && parsed <= 32768) {
                    config.cpu_write_queue_entries = static_cast<u32>(parsed);
                    WriteDiag("boot.cfg: guest CPU write queues of " + std::to_string(parsed) +
                              " writes");
                } else {
                    WriteDiag("boot.cfg: invalid " + line + " (1024-32768), ignored");
                }
                continue;
            }
            if (line.starts_with("jit_inline_mib=")) {
                const unsigned long parsed =
                    std::strtoul(line.substr(line.find('=') + 1).c_str(), nullptr, 10);
                if (parsed <= 1024) {
                    config.jit_inline_mib = static_cast<u32>(parsed);
                    WriteDiag("boot.cfg: guest memory accesses inline until the JIT caches hold " +
                              std::to_string(parsed) + " MiB, then through thunks");
                } else {
                    WriteDiag("boot.cfg: invalid " + line + " (0-1024), ignored");
                }
                continue;
            }
            if (line.starts_with("jit_page_reuse=")) {
                const unsigned long parsed =
                    std::strtoul(line.substr(line.find('=') + 1).c_str(), nullptr, 10);
                if (parsed <= 2048) {
                    config.jit_page_reuse = static_cast<u32>(parsed);
                    WriteDiag("boot.cfg: " + line);
                } else {
                    WriteDiag("boot.cfg: invalid " + line + " (0-2048), ignored");
                }
                continue;
            }
            if (line.starts_with("jit_") && (line.ends_with("=0") || line.ends_with("=1"))) {
                bool* const flag = line.starts_with("jit_page_reuse_stores=") ? &config.jit_page_reuse_stores
                                   : line.starts_with("jit_copy_free=")       ? &config.jit_copy_free
                                   : line.starts_with("jit_forward=")         ? &config.jit_forward
                                   : line.starts_with("jit_scalars=")         ? &config.jit_scalars
                                   : line.starts_with("jit_plain_acquire=")   ? &config.jit_plain_acquire
                                   : line.starts_with("jit_host_flags=")      ? &config.jit_host_flags
                                   : line.starts_with("jit_fold_offsets=")    ? &config.jit_fold_offsets
                                   : line.starts_with("jit_frame_pointer=")   ? &config.jit_frame_pointer
                                   : line.starts_with("jit_profile_used=")    ? &config.jit_profile_used
                                                                              : nullptr;
                if (flag) {
                    *flag = line.back() == '1';
                    WriteDiag("boot.cfg: " + line);
                    continue;
                }
            }
            if (line == "present_pick=0" || line == "present_pick=1") {
                config.present_pick = line.back() == '1';
                WriteDiag(std::string{"boot.cfg: the display shows the GPU-drawn image of the "
                                      "framebuffer's size among those at its address "} +
                          (config.present_pick ? "on" : "off"));
                continue;
            }
            if (line == "present_hold=0" || line == "present_hold=1") {
                config.present_hold = line.back() == '1';
                WriteDiag(std::string{"boot.cfg: the last frame kept instead of an image the GPU "
                                      "never drew "} +
                          (config.present_hold ? "on" : "off"));
                continue;
            }
            if (line == "black_watch=0" || line == "black_watch=1") {
                config.black_watch = line.back() == '1';
                WriteDiag(std::string{"boot.cfg: black screens watched in the composited frames "} +
                          (config.black_watch ? "on" : "off"));
                continue;
            }
            if (line == "image_tasks_shared=0" || line == "image_tasks_shared=1") {
                config.image_tasks_shared = line.back() == '1';
                WriteDiag(std::string{"boot.cfg: image work shared by the workers and the thread "
                                      "waiting for it "} +
                          (config.image_tasks_shared ? "on" : "off"));
                continue;
            }
            if (line == "audio_recover=0" || line == "audio_recover=1") {
                config.audio_recover = line.back() == '1';
                WriteDiag(std::string{"boot.cfg: audio output opened again when it fails "} +
                          (config.audio_recover ? "on" : "off"));
                continue;
            }
            if (line == "audio_follow_display=0" || line == "audio_follow_display=1") {
                config.audio_follow_display = line.back() == '1';
                WriteDiag(std::string{"boot.cfg: audio played at the display's pace "} +
                          (config.audio_follow_display ? "on" : "off"));
                continue;
            }
            if (line == "audio_wait_frames=0" || line == "audio_wait_frames=1") {
                config.audio_wait_frames = line.back() == '1';
                WriteDiag(std::string{"boot.cfg: sound waits for the picture "} +
                          (config.audio_wait_frames ? "on" : "off"));
                continue;
            }
            if (line == "vsync_follow_display=0" || line == "vsync_follow_display=1") {
                config.vsync_follow_display = line.back() == '1';
                WriteDiag(std::string{"boot.cfg: emulated vsync follows the display's measured "
                                      "refresh "} +
                          (config.vsync_follow_display ? "on" : "off"));
                continue;
            }
            if (line == "cpu_write_try_first=0" || line == "cpu_write_try_first=1") {
                config.cpu_write_try_first = line.back() == '1';
                WriteDiag(std::string{"boot.cfg: guest CPU writes applied at once when the cache "
                                      "locks are free, queued only when busy "} +
                          (config.cpu_write_try_first ? "on" : "off"));
                continue;
            }
            if (line == "cpu_write_open_runs=0" || line == "cpu_write_open_runs=1") {
                config.cpu_write_open_runs = line.back() == '1';
                WriteDiag("boot.cfg: " + line);
                continue;
            }
            if (line == "cpu_write_open=0" || line == "cpu_write_open=1") {
                config.cpu_write_open = line.back() == '1';
                WriteDiag(std::string{"boot.cfg: pages opened to plain stores by their first "
                                      "queued one "} +
                          (config.cpu_write_open ? "on" : "off"));
                continue;
            }
            if (line == "cpu_write_merge=0" || line == "cpu_write_merge=1") {
                config.cpu_write_merge = line.back() == '1';
                WriteDiag(std::string{"boot.cfg: touching guest CPU writes merged in the queue "} +
                          (config.cpu_write_merge ? "on" : "off"));
                continue;
            }
            if (line == "shader_code_on_disk=0" || line == "shader_code_on_disk=1") {
                config.shader_code_on_disk = line.back() == '1';
                WriteDiag(std::string{"boot.cfg: shader code of built pipelines left on disk "} +
                          (config.shader_code_on_disk ? "on" : "off"));
                continue;
            }
            if (line == "texture_light=0" || line == "texture_light=1") {
                config.texture_light = line.back() == '1';
                WriteDiag(std::string{"boot.cfg: textures only sampled made lighter "} +
                          (config.texture_light ? "on" : "off"));
                continue;
            }
            if (line == "image_recycle=0" || line == "image_recycle=1") {
                config.image_recycle = line.back() == '1';
                WriteDiag(std::string{"boot.cfg: released textures recycled "} +
                          (config.image_recycle ? "on" : "off"));
                continue;
            }
            if (line == "astc_scan_direct=0" || line == "astc_scan_direct=1") {
                config.astc_scan_direct = line.back() == '1';
                WriteDiag(std::string{"boot.cfg: ASTC alpha scan in guest memory "} +
                          (config.astc_scan_direct ? "on" : "off"));
                continue;
            }
            if (line == "texture_read_split=0" || line == "texture_read_split=1") {
                config.texture_read_split = line.back() == '1';
                WriteDiag(std::string{"boot.cfg: texture reads split over helper threads "} +
                          (config.texture_read_split ? "on" : "off"));
                continue;
            }
            if (line == "heap_keep_targets=0" || line == "heap_keep_targets=1") {
                config.heap_keep_targets = line.back() == '1';
                WriteDiag(std::string{"boot.cfg: render target heaps kept over the texture cap "} +
                          (config.heap_keep_targets ? "on" : "off"));
                continue;
            }
            if (line.starts_with("readback_prewarm=")) {
                const unsigned long parsed =
                    std::strtoul(line.substr(line.find('=') + 1).c_str(), nullptr, 10);
                if (parsed <= 64) {
                    config.readback_prewarm = static_cast<u32>(parsed);
                    WriteDiag("boot.cfg: " + std::to_string(parsed) +
                              " readback buffers of 64 and of 128 KiB made at start");
                } else {
                    WriteDiag("boot.cfg: invalid " + line + " (0-64), ignored");
                }
                continue;
            }
            if (line.starts_with("profile_threads=")) {
                config.profile_threads = line.substr(line.find('=') + 1);
                WriteDiag("boot.cfg: profiler threads " + config.profile_threads);
                continue;
            }
            if (line == "profile_stall_only=0" || line == "profile_stall_only=1") {
                config.profile_stall_only = line.back() == '1';
                WriteDiag(std::string{"boot.cfg: profiler only while a frame is late "} +
                          (config.profile_stall_only ? "on" : "off"));
                continue;
            }
            if (line.starts_with("profile_stall_ms=") ||
                line.starts_with("profile_stall_stride=")) {
                const bool stall_ms = line.starts_with("profile_stall_ms=");
                const unsigned long parsed =
                    std::strtoul(line.substr(line.find('=') + 1).c_str(), nullptr, 10);
                if (stall_ms && parsed >= 10 && parsed <= 1000) {
                    config.profile_stall_ms = static_cast<u32>(parsed);
                } else if (!stall_ms && parsed >= 1 && parsed <= 64) {
                    config.profile_stall_stride = static_cast<u32>(parsed);
                } else {
                    WriteDiag("boot.cfg: invalid " + line + ", ignored");
                }
                continue;
            }
            if (line.starts_with("drive_awake_s=")) {
                config.drive_awake_s = std::min(
                    static_cast<u32>(std::strtoul(line.c_str() + 14, nullptr, 10)), 60U);
                WriteDiag("boot.cfg: " +
                          (config.drive_awake_s != 0
                               ? "the USB drive gets a small read after " +
                                     std::to_string(config.drive_awake_s) + " s without any"
                               : std::string{"the USB drive may go to rest"}));
                continue;
            }
            if (line == "picture_keep=0" || line == "picture_keep=1") {
                config.picture_keep = line.back() == '1';
                WriteDiag(std::string{"boot.cfg: the last picture shown instead of black between "
                                      "scenes "} +
                          (config.picture_keep ? "on" : "off"));
                continue;
            }
            if (line == "picture_smooth=0" || line == "picture_smooth=1") {
                config.picture_smooth = line.back() == '1';
                WriteDiag(std::string{"boot.cfg: soft gradients made smooth "} +
                          (config.picture_smooth ? "on" : "off"));
                continue;
            }
            if (line.starts_with("picture_keep_s=") || line.starts_with("picture_keep_sparse=")) {
                const bool seconds = line.starts_with("picture_keep_s=");
                const unsigned long parsed =
                    std::strtoul(line.substr(line.find('=') + 1).c_str(), nullptr, 10);
                if (seconds && parsed >= 1 && parsed <= 60) {
                    config.picture_keep_s = static_cast<u32>(parsed);
                } else if (!seconds && parsed <= 50) {
                    config.picture_keep_sparse = static_cast<u32>(parsed);
                } else {
                    WriteDiag("boot.cfg: invalid " + line + ", ignored");
                    continue;
                }
                WriteDiag("boot.cfg: " + line);
                continue;
            }
            if (line.starts_with("picture_keep_level=") ||
                line.starts_with("picture_keep_change_ms=")) {
                const bool level = line.starts_with("picture_keep_level=");
                const unsigned long parsed =
                    std::strtoul(line.substr(line.find('=') + 1).c_str(), nullptr, 10);
                if (parsed > (level ? 100ul : 3000ul)) {
                    WriteDiag("boot.cfg: invalid " + line + ", ignored");
                    continue;
                }
                (level ? config.picture_keep_level : config.picture_keep_change_ms) =
                    static_cast<u32>(parsed);
                WriteDiag("boot.cfg: " + line);
                continue;
            }
            if (line == "rom_cache_keep=0" || line == "rom_cache_keep=1") {
                config.rom_cache_keep = line.back() == '1';
                WriteDiag(std::string{"boot.cfg: ROM disk cache kept from run to run "} +
                          (config.rom_cache_keep ? "on" : "off"));
                continue;
            }
            if (line.starts_with("rom_cache_mib=")) {
                const unsigned long parsed =
                    std::strtoul(line.substr(line.find('=') + 1).c_str(), nullptr, 10);
                if (parsed <= 8192) {
                    config.rom_cache_mib = static_cast<u32>(parsed);
                    WriteDiag("boot.cfg: ROM disk cache " + std::to_string(parsed) + " MiB");
                } else {
                    WriteDiag("boot.cfg: invalid " + line + " (0-2048), ignored");
                }
                continue;
            }
            if (line == "read_pacing=0" || line == "read_pacing=1") {
                config.read_pacing = line.back() == '1';
                WriteDiag(std::string{"boot.cfg: storage read pacing "} +
                          (config.read_pacing ? "on" : "off"));
                continue;
            }
            if (line == "rom_trace=0" || line == "rom_trace=1") {
                config.rom_trace = line.back() == '1';
                WriteDiag(std::string{"boot.cfg: ROM read trace "} +
                          (config.rom_trace ? "on" : "off"));
                continue;
            }
            if (line == "rom_readahead=0" || line == "rom_readahead=1") {
                config.rom_readahead = line.back() == '1';
                WriteDiag(std::string{"boot.cfg: ROM read-ahead "} +
                          (config.rom_readahead ? "on" : "off"));
                continue;
            }
            if (line == "rom_cache=0" || line == "rom_cache=1") {
                config.rom_cache = line.back() == '1';
                WriteDiag(std::string{"boot.cfg: ROM read cache "} +
                          (config.rom_cache ? "on" : "off"));
                continue;
            }
            if (line == "bc_volume_stream=0" || line == "bc_volume_stream=1") {
                config.bc_volume_stream = line.back() == '1';
                WriteDiag(std::string{"boot.cfg: D3D12 BC volume streaming "} +
                          (config.bc_volume_stream ? "on" : "off"));
                continue;
            }
            if (line == "bc_array_probe=0" || line == "bc_array_probe=1") {
                config.bc_array_probe = line.back() == '1';
                WriteDiag(std::string{"boot.cfg: D3D12 BC array probe "} +
                          (config.bc_array_probe ? "on" : "off"));
                continue;
            }
            if (line == "bc_volume_probe=0" || line == "bc_volume_probe=1") {
                config.bc_volume_probe = line.back() == '1';
                WriteDiag(std::string{"boot.cfg: D3D12 BC volume probe "} +
                          (config.bc_volume_probe ? "on" : "off"));
                continue;
            }
            if (line == "keep_large_staging=0" || line == "keep_large_staging=1") {
                config.keep_large_staging = line.back() == '1';
                WriteDiag(std::string{"boot.cfg: one large staging upload buffer "} +
                          (config.keep_large_staging ? "kept across frames" : "not kept"));
                continue;
            }
            if (line == "parallel_unswizzle=0" || line == "parallel_unswizzle=1") {
                config.parallel_unswizzle = line.back() == '1';
                WriteDiag(std::string{"boot.cfg: large texture unswizzles "} +
                          (config.parallel_unswizzle ? "split across threads" : "on one thread"));
                continue;
            }
            if (line == "texture_remap=0" || line == "texture_remap=1") {
                config.texture_remap = line.back() == '1';
                WriteDiag(std::string{"boot.cfg: texture_remap "} +
                          (config.texture_remap ? "on" : "off"));
                continue;
            }
            if (line == "precise_writes=0" || line == "precise_writes=1") {
                config.precise_writes = line.back() == '1';
                WriteDiag(std::string{"boot.cfg: precise_writes "} + (config.precise_writes ? "on" : "off"));
                continue;
            }
            if (line == "semaphore_order=strict" || line == "semaphore_order=supersede") {
                config.semaphore_order_strict = line.ends_with("strict");
                WriteDiag(std::string("boot.cfg: semaphore order ") +
                          (config.semaphore_order_strict ? "strict" : "supersede"));
                continue;
            }
            if (line == "exact_gpu_reads=0" || line == "exact_gpu_reads=1") {
                config.exact_gpu_reads = line.back() == '1';
                WriteDiag(std::string("boot.cfg: exact GPU reads ") + (*config.exact_gpu_reads ? "on" : "off"));
                continue;
            }
            if (line.starts_with("jit_prewarm_mib=")) {
                const std::string_view value = std::string_view{line}.substr(16);
                u32 parsed{};
                const auto result = std::from_chars(value.data(), value.data() + value.size(), parsed);
                if (result.ec == std::errc{} && result.ptr == value.data() + value.size() &&
                    parsed >= 8 && parsed <= 192) {
                    config.jit_prewarm_mib = parsed;
                    WriteDiag("boot.cfg: JIT prewarm fixed at " + std::to_string(parsed) +
                              " MiB per core");
                } else {
                    WriteDiag("boot.cfg: invalid jit_prewarm_mib (8-192), ignored");
                }
                continue;
            }
            if (line == "uniform_reuse=0" || line == "uniform_reuse=1") {
                config.uniform_reuse = line.back() == '1';
                WriteDiag(std::string("boot.cfg: unchanged streamed uniform reuse ") +
                          (config.uniform_reuse ? "on" : "off"));
                continue;
            }
            if (line == "cpu_pin=off" || line == "cpu_pin=cores" || line == "cpu_pin=split") {
                using Common::Windows::CpuPin;
                const auto value = line.substr(8);
                config.cpu_pin = value == "cores"   ? CpuPin::Cores
                                 : value == "split" ? CpuPin::Split
                                                    : CpuPin::Off;
                config.cpu_pin_from_boot_cfg = true;
                WriteDiag("boot.cfg: cpu_pin " + value);
                continue;
            }
            if (line == "buffer_downloads=read" || line == "buffer_downloads=all") {
                config.buffer_downloads_read = line.ends_with("read");
                WriteDiag(std::string{"boot.cfg: GPU buffer writes downloaded at fences: "} +
                          (config.buffer_downloads_read ? "only pages the CPU has read" : "all"));
                continue;
            }
            if (line == "download_slices=0" || line == "download_slices=1") {
                config.download_slices = line.back() == '1';
                WriteDiag(std::string{"boot.cfg: GPU buffer writes landed in guest memory in "
                                      "slices, letting the cache locks go between them "} +
                          (config.download_slices ? "on" : "off"));
                continue;
            }
            if (line == "guest_lock_first=0" || line == "guest_lock_first=1") {
                config.guest_lock_first = line.back() == '1';
                WriteDiag(std::string{"boot.cfg: a guest core waiting for a cache lock gets it "
                                      "before the next draw "} +
                          (config.guest_lock_first ? "on" : "off"));
                continue;
            }
            if (line.starts_with("read_images_kept_kib=")) {
                const unsigned long parsed =
                    std::strtoul(line.substr(line.find('=') + 1).c_str(), nullptr, 10);
                if (parsed >= 4 && parsed <= 16384) {
                    config.read_images_kept_kib = static_cast<u32>(parsed);
                    WriteDiag("boot.cfg: images the CPU reads kept current up to " +
                              std::to_string(parsed) + " KiB");
                } else {
                    WriteDiag("boot.cfg: invalid " + line + " (4-16384), ignored");
                }
                continue;
            }
            if (line == "read_images_kept=0" || line == "read_images_kept=1") {
                config.read_images_kept = line.back() == '1';
                WriteDiag(std::string{"boot.cfg: images the CPU reads downloaded again after each "
                                      "GPU write "} +
                          (config.read_images_kept ? "on" : "off"));
                continue;
            }
            if (line == "texture_critical_keep=0" || line == "texture_critical_keep=1") {
                config.texture_critical_keep = line.back() == '1';
                WriteDiag("boot.cfg: " + line);
                continue;
            }
            if (line == "buffer_heap_drain=0" || line == "buffer_heap_drain=1") {
                config.buffer_heap_drain = line.back() == '1';
                WriteDiag("boot.cfg: " + line);
                continue;
            }
            if (line.starts_with("staging_lean_mib=")) {
                const unsigned long parsed =
                    std::strtoul(line.substr(line.find('=') + 1).c_str(), nullptr, 10);
                config.staging_lean_mib = static_cast<u32>((std::min)(parsed, 2048UL));
                WriteDiag("boot.cfg: small upload memory under " +
                          std::to_string(config.staging_lean_mib) + " MiB free");
                continue;
            }
            if (line.starts_with("cheat_start_s=")) {
                const unsigned long parsed =
                    std::strtoul(line.substr(line.find('=') + 1).c_str(), nullptr, 10);
                config.cheat_start_s = static_cast<u32>((std::min)(parsed, 300UL));
                WriteDiag("boot.cfg: cheats begin " + std::to_string(config.cheat_start_s) +
                          " s after the game's first frame");
                continue;
            }
            if (line == "cheat_write_same=0" || line == "cheat_write_same=1") {
                config.cheat_write_same = line.back() == '1';
                WriteDiag(std::string{"boot.cfg: cheats write what is there already "} +
                          (config.cheat_write_same ? "on" : "off"));
                continue;
            }
            if (line == "cheat_restore=0" || line == "cheat_restore=1") {
                config.cheat_restore = line.back() == '1';
                WriteDiag(std::string{"boot.cfg: cheats turned off give the game's code its own "
                                      "bytes back "} +
                          (config.cheat_restore ? "on" : "off"));
                continue;
            }
            if (line == "cpu_pin_follow=0" || line == "cpu_pin_follow=1") {
                config.cpu_pin_follow = line.back() == '1';
                WriteDiag(std::string{"boot.cfg: the guest core with a physical core of its own "
                                      "follows the busiest one "} +
                          (config.cpu_pin_follow ? "on" : "off"));
                continue;
            }
            if (line == "cpu_pin=topology" || line.starts_with("cpu_pin=map:")) {
                const std::string_view map = line == "cpu_pin=topology" ?
                    Common::Windows::CpuPinTopology : std::string_view{line}.substr(12);
                if (Common::Windows::SetCpuPinMap(map)) {
                    config.cpu_pin = Common::Windows::CpuPin::Map;
                    config.cpu_pin_from_boot_cfg = true;
                    WriteDiag("boot.cfg: cpu_pin map " + std::string(map));
                } else {
                    WriteDiag("boot.cfg: cpu_pin map does not parse, ignored: " + line);
                }
                continue;
            }
            if (line.starts_with("guest_yield_pause=")) {
                Kernel::KScheduler::SetEmptyYieldPause(static_cast<u32>(
                    std::strtoul(line.c_str() + 18, nullptr, 10)));
                WriteDiag("boot.cfg: " + line);
                continue;
            }
            if (line == "rt_early_out=0") {
                config.rt_early_out = false;
                WriteDiag("boot.cfg: attachments prepared again on every draw");
                continue;
            }
            if (line == "descriptor_defer=0" || line == "descriptor_defer=1") {
                config.descriptor_defer = line.back() == '1';
                WriteDiag(std::string("boot.cfg: draw descriptor tables written on the ") +
                          (config.descriptor_defer ? "recording" : "GPU") + " thread");
                continue;
            }
            if (line == "dma_flush_filter=0" || line == "dma_flush_filter=1") {
                config.dma_flush_filter = line.back() == '1';
                WriteDiag(std::string("boot.cfg: pushbuffer flush filter ") +
                          (config.dma_flush_filter ? "on" : "off"));
                continue;
            }
            if (line == "texture_replay=0" || line == "texture_replay=1" ||
                line == "texture_replay=check") {
                config.texture_replay = line == "texture_replay=1"       ? 1
                                        : line == "texture_replay=check" ? 2
                                                                         : 0;
                WriteDiag(std::string("boot.cfg: texture descriptor replay ") +
                          (config.texture_replay == 1   ? "on"
                           : config.texture_replay == 2 ? "checked"
                                                        : "off"));
                continue;
            }
            if (line == "stage_view_cache=0" || line == "stage_view_cache=1") {
                config.stage_view_cache = line.back() == '1';
                WriteDiag(std::string("boot.cfg: stage view and sampler reuse ") +
                          (config.stage_view_cache ? "on" : "off"));
                continue;
            }
            if (line.starts_with("submit_draws=")) {
                const std::string_view value = std::string_view{line}.substr(13);
                u32 parsed{};
                const auto result = std::from_chars(value.data(), value.data() + value.size(), parsed);
                if (result.ec == std::errc{} && result.ptr == value.data() + value.size() &&
                    parsed >= 128 && parsed <= 4096) {
                    D3D12::SetSubmitDraws(parsed);
                    WriteDiag("boot.cfg: command list submitted every " +
                              std::to_string(parsed) + " draws");
                } else {
                    WriteDiag("boot.cfg: invalid submit_draws (128-4096), ignored");
                }
                continue;
            }
            if (line.starts_with("present_queue=") ||
                line.starts_with("border_color=") ||
                line.starts_with("depth_bias_round=") ||
                line.starts_with("unorm_round=") ||
                line.starts_with("cube_sanitize=") || line.starts_with("half_ftz=") ||
                line.starts_with("a2c_shader=") ||
                line.starts_with("small_bc_palette=") ||
                line.starts_with("bc_gpu_decode=") ||
                line.starts_with("not_zeroed_heaps=") ||
                line.starts_with("depth_bias_shader=") ||
                line.starts_with("depth_bias_constants=") ||
                line.starts_with("fsr_same_size=") ||
                line.starts_with("scene_enlarge=") ||
                line.starts_with("frame_gen=") ||
                line.starts_with("memory_import_probe=") ||
                line.starts_with("present_mailbox=") ||
                line.starts_with("vsync_nowait=") ||
                line.starts_with("swap_interval_hold=") ||
                line.starts_with("pso_budget=") ||
                line.starts_with("pso_loading=") ||
                line.starts_with("cpu_write_defer=") ||
                line.starts_with("jit_read_table=")) {
                parse_render_key(line);
                continue;
            }
            if (line.starts_with("async_pipelines=") ||
                line.starts_with("wait_small_draws=") ||
                line.starts_with("pso_workers=") ||
                line.starts_with("pso_boot_workers=") ||
                line.starts_with("pso_priority=") ||
                line.starts_with("pso_boost=") ||
                line.starts_with("pso_lend=") ||
                line.starts_with("pso_defer=") ||
                line.starts_with("pso_blobs=")) {
                parse_pipeline_key(line);
                continue;
            }
            if (line.starts_with("guest_swap") || line.starts_with("small_textures=") ||
                line.starts_with("memory_coordinator") ||
                line.starts_with("oom_reserve_mib=") ||
                line.starts_with("spare_heaps=") ||
                line.starts_with("buffer_heaps=") ||
                line.starts_with("transfer_heaps=") ||
                line.starts_with("buffer_heap_max_mib=") ||
                line.starts_with("idle_heap_seconds=") ||
                line.starts_with("volumes_in_gpu_memory=") ||
                line.starts_with("volume_upload_mib=") ||
                line.starts_with("jit_thunks=") ||
                line.starts_with("jit_shared_cache=") ||
                line.starts_with("jit_expect_offset=") ||
                line.starts_with("icache_broadcast=") ||
                line.starts_with("gpu_unswizzle=") ||
                line.starts_with("cached_staging=") ||
                line.starts_with("cpu_texture_writes=") ||
                line.starts_with("heap_compaction_mib=")) {
                parse_memory_key(line);
                continue;
            }
            constexpr std::string_view key = "run_seconds=";
            constexpr std::string_view hunt_at_key = "hunt_at=";
            if (line.starts_with(hunt_at_key)) {
                config.hunt_at = static_cast<u32>(
                    std::strtoul(line.c_str() + hunt_at_key.size(), nullptr, 10));
                WriteDiag("boot.cfg: bottleneck capture at " +
                          std::to_string(config.hunt_at) + " s");
            } else if (line.starts_with("hunt_cs=")) {
                config.hunt_cs = std::strtoull(line.c_str() + 8, nullptr, 16);
                WriteDiag("boot.cfg: bottleneck capture when compute shader " +
                          line.substr(8) + " is warm");
            } else if (line.starts_with("cs_inputs=")) {
                config.cs_inputs = std::strtoull(line.c_str() + 10, nullptr, 16);
                WriteDiag("boot.cfg: storage buffers of compute shader " +
                          line.substr(10) + " dumped");
            } else if (line.starts_with("frame_trace_")) {
                // One branch for both keys: MSVC caps how deep this chain nests.
                if (line.starts_with("frame_trace_at=")) {
                    config.frame_trace_at = static_cast<u32>(
                        std::strtoul(line.c_str() + 15, nullptr, 10));
                    WriteDiag("boot.cfg: frame chain timeline at " +
                              std::to_string(config.frame_trace_at) + " s");
                } else if (line.starts_with("frame_trace_on_drop=")) {
                    config.frame_trace_on_drop = static_cast<u32>(
                        std::strtoul(line.c_str() + 20, nullptr, 10));
                    WriteDiag("boot.cfg: frame chain timelines on swap interval "
                              "rise: " + std::to_string(config.frame_trace_on_drop));
                }
            } else if (line.starts_with("quit_at=")) {
                config.quit_at =
                    static_cast<u32>(std::strtoul(line.c_str() + 8, nullptr, 10));
                WriteDiag("boot.cfg: session closes at " +
                          std::to_string(config.quit_at) + " s");
            } else if (line.starts_with(key)) {
                config.run_seconds =
                    static_cast<u32>(std::strtoul(line.c_str() + key.size(), nullptr, 10));
                WriteDiag("boot.cfg: run " + std::to_string(config.run_seconds) + " s");
            } else if (line == "descriptor_checks=1") {
                config.descriptor_checks = true;
                WriteDiag("boot.cfg: device removal checks after every draw descriptor");
            } else if (line == "dred=1") {
                config.dred = true;
                WriteDiag("boot.cfg: DRED breadcrumbs and page-fault tracking enabled");
            } else if (line == "gpu_breadcrumbs=1") {
                config.dred = true;
                config.gpu_breadcrumbs = true;
                WriteDiag("boot.cfg: GPU breadcrumbs around every command (and DRED)");
            } else if (line == "close_probe=1") {
                config.close_probe = true;
                WriteDiag("boot.cfg: every command also closed alone on a scratch list");
            } else if (line == "jit_lock_code=0") {
                config.jit_lock_code = false;
                WriteDiag("boot.cfg: JIT code memory stays pageable");
            } else if (line == "jit_dual_map=0") {
                config.jit_dual_map = false;
                WriteDiag("boot.cfg: JIT code memory keeps paged W^X");
            } else if (line == "pso_eviction=0") {
                config.pso_eviction = false;
                WriteDiag("boot.cfg: idle pipelines keep their PSOs");
            } else if (line == "indirect_macro_cpu=1") {
                config.indirect_macro_cpu = true;
                WriteDiag("boot.cfg: indirect draw macros read GPU-written arguments on the CPU");
            } else if (line == "occlusion_force_visible=1") {
                config.occlusion_force_visible = true;
                WriteDiag("boot.cfg: occlusion results reach the game as never zero");
            } else if (line == "uav_sync=1") {
                config.uav_sync = true;
                WriteDiag("boot.cfg: UAV barrier after every draw and dispatch");
            } else if (line == "rt_reclaim=0") {
                config.reclaim_superseded_images = false;
                WriteDiag("boot.cfg: superseded render targets wait for the GC");
            } else if (line == "mip_rt=0") {
                config.mip_render_targets = false;
                WriteDiag("boot.cfg: depth targets at a mip level use aliased images");
            } else if (line == "rt_inherit=0" || line == "rt_inherit=1") {
                config.render_target_inheritance = line.back() == '1';
                WriteDiag(std::string("boot.cfg: render targets at a new size ") +
                          (config.render_target_inheritance
                               ? "inherit the previous size on the GPU"
                               : "upload guest memory"));
            } else if (line == "min_max_filter=force") {
                config.force_min_max_filter = true;
                WriteDiag("boot.cfg: filtered min/max sampler reduction forced on");
            } else if (line == "min_max_filter=off") {
                config.skip_min_max_filter = true;
                WriteDiag("boot.cfg: filtered min/max sampler reduction not emulated");
            } else if (line == "pulse_resume=0") {
                config.pulse_resume = false;
                WriteDiag("boot.cfg: Pulse sessions are not resumed");
            } else if (line == "min_max_filter=emulate") {
                config.emulate_min_max_filter = true;
                WriteDiag("boot.cfg: filtered min/max sampler reduction always emulated");
            } else if (line == "airplane=1") {
                config.airplane_mode = true;
                WriteDiag("boot.cfg: airplane mode, the game sees no internet");
            } else if (line == "pso_prewarm=0") {
                config.pso_prewarm = false;
                WriteDiag("boot.cfg: dormant PSOs wait for their first draw");
            } else if (line == "gpu_capture_self_test=1") {
                config.full_gpu_capture = true;
                config.full_gpu_capture_self_test = true;
                WriteDiag("boot.cfg: full capture synthetic GPU gate enabled");
            } else if (line == "gpu_capture_full=1") {
                config.full_gpu_capture = true;
                config.material_capture_menu = true;
                WriteDiag("boot.cfg: full synchronous GPU capture enabled (menu)");
            } else if (line == "gpu_capture_targets=after") {
                config.full_gpu_capture_targets_after = true;
                WriteDiag("boot.cfg: full capture reads render targets after operations only");
            } else if (line == "buffer_write_origins=1") {
                config.buffer_write_origins = true;
                WriteDiag("boot.cfg: buffer GPU-write origins traced");
            } else if (line == "dump_guest_shaders=1") {
                config.dump_guest_shaders = true;
                WriteDiag("boot.cfg: guest shader dump enabled");
            } else if (line == "gpu_profile=1") {
                config.gpu_profile = true;
                WriteDiag("boot.cfg: detailed D3D12 GPU-thread profiling enabled");
            } else if (line == "upload_copy=0" || line == "upload_copy=1") {
                config.upload_copy = line.back() == '1';
                WriteDiag(std::string("boot.cfg: short uniform write-combined copy ") +
                          (config.upload_copy ? "on" : "off"));
            } else if (line == "draw_sampler_reuse=0" || line == "draw_sampler_reuse=1") {
                config.draw_sampler_reuse = line.back() == '1';
                WriteDiag(std::string("boot.cfg: draw-local sampler resolution reuse ") +
                          (config.draw_sampler_reuse ? "on" : "off"));
            } else if (line == "ps_scratch=auto" || line == "ps_scratch=uav" ||
                       line == "ps_scratch=native" || line == "vs_scratch=auto" ||
                       line == "vs_scratch=uav" || line == "vs_scratch=native") {
                const u8 mode = line.ends_with("=uav") ? 1 : line.ends_with("=native") ? 2 : 0;
                (line.starts_with("ps_") ? config.ps_scratch : config.vs_scratch) = mode;
                WriteDiag("boot.cfg: " + line);
            } else if (line == "cpu_probe=1") {
                config.cpu_probe = true;
                WriteDiag("boot.cfg: CPU probe before the guest");
            } else if (line == "timer_profile=1") {
                config.timer_profile = true;
                WriteDiag("boot.cfg: HostTiming requested waits/sleeps/spin elapsed profiling enabled");
            } else if (line == "cpu_write_test=1") {
                config.cpu_write_test = true;
                WriteDiag("boot.cfg: guest CPU write test, one phase per pacing window");
            } else if (line == "cpu_profile=1") {
                config.cpu_profile = true;
            } else if (line == "profile=1") {
                config.profile = true;
                WriteDiag("boot.cfg: sampling profiler on");
            } else if (line == "profile=full") {
                // The fine timers read the clock about 15 times a draw: they slow the
                // GPU thread down, so they are not part of the plain profile.
                config.profile = true;
                config.gpu_profile = true;
                config.cpu_profile = true;
                WriteDiag("boot.cfg: sampling profiler with GPU and CPU timers");
            } else if (line.starts_with("profile_hz=") ||
                       line.starts_with("profile_window=")) {
                const bool hz = line.starts_with("profile_hz=");
                const std::string value = line.substr(line.find('=') + 1);
                const unsigned long parsed = std::strtoul(value.c_str(), nullptr, 10);
                if (hz && parsed >= 10 && parsed <= 1000) {
                    config.profile_hz = static_cast<u32>(parsed);
                } else if (!hz && parsed >= 1 && parsed <= 600) {
                    config.profile_window = static_cast<u32>(parsed);
                } else {
                    WriteDiag("boot.cfg: invalid " + line + ", ignored");
                }
            } else if (line.starts_with("idle_spin=")) {
                if (const auto policy = Common::SpinPolicy::Parse(line.substr(10))) {
                    config.idle_spin = *policy;
                    WriteDiag("boot.cfg: idle cores " + policy->Describe());
                } else {
                    WriteDiag("boot.cfg: invalid idle_spin, ignored");
                }
            } else if (line.starts_with("texture_cap_mib=") ||
                       line.starts_with("texture_cap_line_mib=")) {
                // One branch for both: another else-if passes the compiler's nesting limit.
                const bool cap_line = line.starts_with("texture_cap_line_mib=");
                const auto value = line.substr(cap_line ? 21 : 16);
                unsigned long parsed{};
                const auto result = std::from_chars(value.data(), value.data() + value.size(), parsed);
                if (result.ec == std::errc{} && result.ptr == value.data() + value.size() && parsed <= 1048576) {
                    if (cap_line) {
                        config.texture_cap_line_mib = static_cast<u32>(parsed);
                    } else {
                        config.texture_cap_mib = static_cast<u32>(parsed);
                    }
                    WriteDiag(std::string("boot.cfg: texture cap ") + (cap_line ? "line " : "") +
                              std::to_string(parsed) + " MiB");
                } else {
                    WriteDiag(std::string("boot.cfg: invalid ") +
                              (cap_line ? "texture_cap_line_mib" : "texture_cap_mib") + ", ignored");
                }
            } else if (line.starts_with("memory_limit_mib=")) {
                const auto value = line.substr(17);
                unsigned long parsed{};
                const auto result = std::from_chars(value.data(), value.data() + value.size(), parsed);
                if (result.ec == std::errc{} && result.ptr == value.data() + value.size() && parsed <= 1048576) {
                    config.memory_limit_mib = static_cast<u32>(parsed);
                } else {
                    WriteDiag("boot.cfg: invalid memory_limit_mib, ignored");
                }
            } else if (line == "pulse_store=1") {
                config.pulse_store = true;
                WriteDiag("boot.cfg: Pulse store gate");
            } else if (line.starts_with("pulse_cycles=") ||
                       line.starts_with("pulse_seed=")) {
                const bool cycles = line.starts_with("pulse_cycles=");
                const std::string_view value =
                    std::string_view{line}.substr(line.find('=') + 1);
                u32 parsed{};
                const auto result = std::from_chars(value.data(), value.data() + value.size(), parsed);
                if (result.ec != std::errc{} || result.ptr != value.data() + value.size() ||
                    (cycles && parsed > 100000)) {
                    WriteDiag("boot.cfg: invalid " + line + ", ignored");
                } else if (cycles) {
                    config.pulse_cycles = parsed;
                    WriteDiag("boot.cfg: Pulse gate, " + std::to_string(parsed) + " cycles");
                } else {
                    config.pulse_seed = parsed;
                }
            } else if (line.starts_with("jit_cache_mib=")) {
                const std::string_view value = std::string_view{line}.substr(14);
                u32 parsed{};
                const auto result = std::from_chars(value.data(), value.data() + value.size(), parsed);
                if (result.ec == std::errc{} && result.ptr == value.data() + value.size() &&
                    parsed >= 32 && parsed <= 512) {
                    config.jit_cache_mib = parsed;
                } else {
                    WriteDiag("boot.cfg: invalid jit_cache_mib (32-512), ignored");
                }
            } else if (line == "jit_prewarm=record") {
                config.jit_prewarm = BootConfig::JitPrewarm::Record;
            } else if (line == "jit_prewarm=1") {
                config.jit_prewarm = BootConfig::JitPrewarm::Warm;
            } else if (line == "jit_prewarm=0") {
                config.jit_prewarm = BootConfig::JitPrewarm::Off;
                WriteDiag("boot.cfg: JIT prewarm off");
            } else if (line == "audio_profile=1") {
                config.audio_profile = true;
                WriteDiag("boot.cfg: XAudio2 profiling enabled");
            } else if (line == "audio=null") {
                config.null_audio = true;
                WriteDiag("boot.cfg: timed Null audio");
            } else if (line == "audio=xaudio2") {
                config.null_audio = false;
                WriteDiag("boot.cfg: XAudio2 audio");
            } else if (line.starts_with("audio=")) {
                config.null_audio = false;
                WriteDiag("boot.cfg: unknown audio backend '" + line.substr(6) +
                          "', using XAudio2");
            } else if (line.starts_with("upscaling=")) {
                config.upscaling =
                    ParseUpscaling(std::string_view{line}.substr(10));
                WriteDiag(config.upscaling
                              ? "boot.cfg: image upscaling " + line.substr(10)
                              : "boot.cfg: unknown upscaling '" + line.substr(10) +
                                    "', using the saved one");
            } else if (line == "async_present=0" || line == "async_present=1") {
                config.async_present = line.back() == '1';
                WriteDiag(std::string("boot.cfg: presentation thread ") +
                          (config.async_present ? "on" : "off"));
            } else if (line == "nv_event_stall=0" || line == "nv_event_stall=1") {
                config.nv_event_stall = line.back() == '1';
                WriteDiag(std::string("boot.cfg: failing NV events ") +
                          (config.nv_event_stall ? "stall the guest" : "flush the GPU"));
            } else if (line == "nv_release_fence=0" || line == "nv_release_fence=1") {
                config.nv_release_fence = line.back() == '1';
                WriteDiag(std::string("boot.cfg: display release fence ") +
                          (config.nv_release_fence ? "on" : "off"));
            } else if (line == "gpu_fence=immediate" || line == "gpu_fence=safe" ||
                       line == "gpu_fence=wait" || line == "gpu_fence=balanced" ||
                       line == "gpu_fence=accurate") {
                const std::string value = line.substr(10);
                config.gpu_fence = value == "immediate"  ? GpuFence::Immediate
                                   : value == "safe"     ? GpuFence::Safe
                                   : value == "wait"     ? GpuFence::Wait
                                   : value == "balanced" ? GpuFence::Balanced
                                                         : GpuFence::Accurate;
                WriteDiag("boot.cfg: GPU fence " + value);
            } else if (line == "async_record=0" || line == "async_record=1") {
                config.async_record = line.back() == '1';
                WriteDiag(std::string("boot.cfg: command list recording thread ") +
                          (config.async_record ? "on" : "off"));
            } else if (line == "pipeline_key_reuse=0" ||
                       line == "pipeline_key_reuse=1" ||
                       line == "pipeline_key_reuse=check") {
                using D3D12::PipelineKeyTracking::Mode;
                const std::string value = line.substr(19);
                config.pipeline_key_reuse = value == "check" ? Mode::Check
                                            : value == "1"   ? Mode::On
                                                             : Mode::Off;
                WriteDiag("boot.cfg: pipeline key reuse " +
                          std::string(value == "check" ? "checked"
                                      : value == "1"   ? "on"
                                                       : "off"));
            } else if (line == "pso_fold=off" || line == "pso_fold=check" ||
                       line == "pso_fold=on") {
                using D3D12::PipelineKeyFold::Mode;
                const std::string value = line.substr(9);
                config.pso_fold = value == "on"      ? Mode::On
                                  : value == "check" ? Mode::Check
                                                     : Mode::Off;
                WriteDiag("boot.cfg: pipeline key folding " + value);
            } else if (line.starts_with("pso_fold_rules=")) {
                const std::string value = line.substr(15);
                u32 rules = 0;
                const auto [end, error] =
                    std::from_chars(value.data(), value.data() + value.size(), rules, 16);
                if (error == std::errc{} && end == value.data() + value.size()) {
                    config.pso_fold_rules = rules;
                    WriteDiag("boot.cfg: pipeline key folding rules " + value);
                } else {
                    WriteDiag("boot.cfg: IGNORED " + line);
                }
            } else if (line == "timer_spin=auto") {
                config.timer_spin_us.reset();
                WriteDiag("boot.cfg: host timing follows the timer's lateness");
            } else if (line == "inline_exclusives=0" || line == "inline_exclusives=1") {
                config.inline_exclusives = line.back() == '1';
                WriteDiag(std::string("boot.cfg: exclusive accesses ") +
                          (config.inline_exclusives ? "inline" : "through the monitor"));
            } else if (line.starts_with("timer_spin=")) {
                const auto value = line.substr(11);
                u32 parsed{};
                const auto result = std::from_chars(value.data(), value.data() + value.size(), parsed);
                if (result.ec == std::errc{} && result.ptr == value.data() + value.size() && parsed <= 100000) {
                    config.timer_spin_us = parsed;
                    WriteDiag("boot.cfg: host timing waits at most " + value +
                              " us on the CPU");
                } else {
                    WriteDiag("boot.cfg: invalid timer_spin, ignored");
                }
            } else if (line == "timer_sleep=0" || line == "timer_sleep=1") {
                config.timer_sleep = line.back() == '1';
                WriteDiag(std::string("boot.cfg: host timing sleeps on ") +
                          (config.timer_sleep ? "a high-resolution timer"
                                              : "timer ticks"));
            } else if (line == "force_swap_interval=1") {
                config.force_swap_interval_one = true;
                WriteDiag("boot.cfg: forcing guest swap intervals above one to one");
            } else if (line == "debug_layer=1" || line == "debug_layer=gbv") {
                config.debug_layer = true;
                config.gpu_validation = line == "debug_layer=gbv";
                WriteDiag(config.gpu_validation
                              ? "boot.cfg: D3D12 debug layer with GPU-based validation"
                              : "boot.cfg: D3D12 debug layer");
            } else if (line == "material_gpu_probe=1") {
                config.material_gpu_probe = true;
                WriteDiag("boot.cfg: isolated material GPU intermediate probe enabled");
            } else if (line == "hunt=1") {
                config.hunt_menu = true;
                WriteDiag("boot.cfg: controller bottleneck capture menu enabled");
            } else if (line == "material_capture_menu=1") {
                config.material_capture_menu = true;
                WriteDiag("boot.cfg: controller graphics capture menu enabled");
            } else if (line == "bug_tracker=0") {
                config.bug_tracker = false;
                WriteDiag("boot.cfg: bug tracker off");
            } else if (line.starts_with("log_filter=")) {
                config.log_filter = line.substr(11);
                WriteDiag("boot.cfg: log filter " + config.log_filter);
            } else if (line.starts_with("dump_shader=")) {
                const char* cursor = line.c_str() + 12;
                for (char* end{}; *cursor != '\0'; cursor = *end == ',' ? end + 1 : end) {
                    const u64 hash = std::strtoull(cursor, &end, 16);
                    if (end == cursor) {
                        break;
                    }
                    D3D12::SetDumpedShader(hash);
                }
                WriteDiag("boot.cfg: dumping shader " + line.substr(12));
            } else if (line.starts_with("cs_split=")) {
                const u32 factor = static_cast<u32>(
                    std::strtoul(line.c_str() + 9, nullptr, 10));
                // 16 by default (experimental); cs_split=1 turns the split off.
                if (factor >= 1 && factor <= 16 && std::has_single_bit(factor)) {
                    D3D12::SetComputeWorkgroupSplit(factor);
                    WriteDiag(factor == 1
                                  ? std::string("boot.cfg: compute dispatches not split")
                                  : "boot.cfg: small compute dispatches split by " +
                                        std::to_string(factor));
                } else {
                    WriteDiag("boot.cfg: cs_split wants 1, 2, 4, 8 or 16; ignored");
                }
            } else if (line.starts_with("skip_shader=")) {
                const u64 hash = std::strtoull(line.c_str() + 12, nullptr, 16);
                if (hash != 0) {
                    D3D12::SetSkippedShader(hash);
                    WriteDiag("boot.cfg: skipping draws with shader " + line.substr(12));
                }
            } else if (line.starts_with("drop_gs=")) {
                const u64 hash = std::strtoull(line.c_str() + 8, nullptr, 16);
                if (hash != 0) {
                    D3D12::SetGeometryDroppedShader(hash);
                    WriteDiag("boot.cfg: building VS " + line.substr(8) +
                              " without its geometry shader");
                }
            } else if (line.starts_with("material_capture_frame=")) {
                config.material_capture_frame = static_cast<u32>(
                    std::strtoul(line.c_str() + 23, nullptr, 10));
            } else if (line.starts_with("material_snapshot_vertices0=")) {
                config.material_snapshot_vertices[0] = static_cast<u32>(std::strtoul(line.c_str() + 28, nullptr, 10));
            } else if (line.starts_with("material_snapshot_vertices1=")) {
                config.material_snapshot_vertices[1] = static_cast<u32>(std::strtoul(line.c_str() + 28, nullptr, 10));
            } else if (line.starts_with("material_snapshot_ps0=")) {
                config.material_snapshot_ps[0] = std::strtoull(line.c_str() + 22, nullptr, 16);
            } else if (line.starts_with("material_snapshot_ps1=")) {
                config.material_snapshot_ps[1] = std::strtoull(line.c_str() + 22, nullptr, 16);
            } else if (line.starts_with("material_probe_x=")) {
                config.material_probe_x = static_cast<s32>(std::strtol(line.c_str() + 17, nullptr, 10));
            } else if (line.starts_with("material_probe_y=")) {
                config.material_probe_y = static_cast<s32>(std::strtol(line.c_str() + 17, nullptr, 10));
            } else if (line.starts_with("trace_frames=")) {
                config.traced_frames = std::max<u32>(
                    1, static_cast<u32>(std::strtoul(line.c_str() + 13, nullptr, 10)));
                WriteDiag("boot.cfg: trace spans " + std::to_string(config.traced_frames) +
                          " frames");
            } else if (line.starts_with("trace_frame=")) {
                config.traced_frame =
                    static_cast<u32>(std::strtoul(line.c_str() + 12, nullptr, 10));
                WriteDiag("boot.cfg: trace frame " + std::to_string(config.traced_frame));
            } else if (line == "bc_arrays=native") {
                config.bc_arrays_native = true;
                WriteDiag("boot.cfg: D3D12 block-compressed arrays stay compressed");
            } else if (line == "astc=gpu" || line == "astc=gpu-rgba" ||
                       line == "astc=cpu" || line == "astc=bc3") {
                using Astc = decltype(config.astc);
                config.astc = line == "astc=gpu"        ? Astc::Gpu
                              : line == "astc=gpu-rgba" ? Astc::GpuRgba
                              : line == "astc=cpu"      ? Astc::Cpu
                                                       : Astc::Bc3;
                WriteDiag("boot.cfg: ASTC " + line.substr(5));
            } else if (line == "astc_arrays=auto" || line == "astc_arrays=rgba" ||
                       line == "astc_arrays=bc3") {
                config.astc_arrays = line == "astc_arrays=rgba" ? 1
                                     : line == "astc_arrays=bc3" ? 2
                                                                 : 0;
                WriteDiag("boot.cfg: ASTC arrays " + line.substr(12));
            } else if (line == "astc_opaque=bc1" || line == "astc_opaque=bc3") {
                config.astc_opaque_bc3 = line == "astc_opaque=bc3";
                WriteDiag("boot.cfg: opaque ASTC " + line.substr(12));
            } else if (line == "astc_mip0=drop" || line == "astc_mip0=keep") {
                config.astc_drop_mip0 = line == "astc_mip0=drop";
                WriteDiag("boot.cfg: ASTC top level " + line.substr(10));
            } else if (line == "astc_fresh=1") {
                config.astc_fresh = true;
                WriteDiag("boot.cfg: new ASTC scratch resources for every GPU upload");
            } else if (line == "astc_sync=1") {
                config.astc_sync = true;
                WriteDiag("boot.cfg: wait for the GPU after every GPU ASTC upload");
            } else if (line == "gpu_failure_probe=removed") {
                config.gpu_failure_probe = true;
                config.gpu_removal_probe = true;
            } else if (line == "gpu_failure_probe=1") {
                config.gpu_failure_probe = true;
            } else if (line == "rom_storage_checks=record") {
                config.rom_storage_checks = 1;
            } else if (line == "file_manager_gate=1") {
                config.file_manager_gate = true;
            } else if (line == "network_import_gate=1") {
                config.network_import_gate = true;
            } else if (line == "log_export_gate=1") {
                config.log_export_gate = true;
            } else if (line == "rom_storage_checks=restore") {
                config.rom_storage_checks = 2;
            } else if (line == "astc_verify=1") {
                config.astc_verify = true;
                WriteDiag("boot.cfg: verify first GPU BC3 upload against CPU");
            } else if (line == "dxil_sign=hash" || line == "dxil_sign=verify") {
                config.dxil_sign = line == "dxil_sign=hash" ? 1 : 2;
                WriteDiag("boot.cfg: " + line);
            } else if (line == "dxil_cache=0" || line == "dxil_cache=1") {
                config.dxil_cache = line == "dxil_cache=1";
                WriteDiag("boot.cfg: " + line);
            } else if (line == "stencil_blit_verify=1") {
                config.stencil_blit_verify = true;
                WriteDiag("boot.cfg: read back the first depth-stencil blits");
            } else if (line == "fastmem=0" || line == "fastmem=1" ||
                       line == "fastmem=hybrid" || line == "fastmem=full") {
                using Fastmem = decltype(config.fastmem);
                config.fastmem = line == "fastmem=0"      ? Fastmem::Off
                                 : line == "fastmem=full" ? Fastmem::Full
                                 : line == "fastmem=hybrid" ? Fastmem::Hybrid
                                                           : Fastmem::Auto;
                WriteDiag("boot.cfg: " + line);
            } else if (line == "cpu_accuracy=accurate" || line == "cpu_accuracy=auto" ||
                       line == "cpu_accuracy=unsafe") {
                config.cpu_accuracy = line == "cpu_accuracy=accurate"
                    ? Settings::CpuAccuracy::Accurate
                    : line == "cpu_accuracy=unsafe" ? Settings::CpuAccuracy::Unsafe
                                                    : Settings::CpuAccuracy::Auto;
                WriteDiag("boot.cfg: " + line);
            } else if (line == "gpu_accuracy=low" || line == "gpu_accuracy=high") {
                config.gpu_accuracy = line == "gpu_accuracy=low"
                    ? Settings::GpuAccuracy::Low : Settings::GpuAccuracy::High;
                WriteDiag("boot.cfg: " + line);
            } else if (line == "dma_accuracy=default" || line == "dma_accuracy=unsafe" ||
                       line == "dma_accuracy=safe") {
                config.dma_accuracy = line == "dma_accuracy=unsafe"
                    ? Settings::DmaAccuracy::Unsafe
                    : line == "dma_accuracy=safe" ? Settings::DmaAccuracy::Safe
                                                  : Settings::DmaAccuracy::Default;
                WriteDiag("boot.cfg: " + line);
            } else if (line.starts_with("fastmem_hot_mib=")) {
                const auto requested = static_cast<u32>(
                    std::strtoul(line.c_str() + 16, nullptr, 10));
                config.fastmem_hot_mib = std::clamp(requested, 128U, 448U);
                WriteDiag("boot.cfg: fastmem hot " +
                          std::to_string(config.fastmem_hot_mib) + " MiB");
            } else if (line == "async_shaders=0") {
                config.async_shaders = false;
                WriteDiag("boot.cfg: asynchronous shaders off");
            } else if (line.starts_with("alloc_watch=")) {
                // Byte sizes as the heap report prints them, separated by commas or
                // colons (a PowerShell -File argument splits at commas).
                std::vector<std::size_t> sizes;
                for (std::string_view rest = std::string_view{line}.substr(12);
                     !rest.empty();) {
                    const size_t comma = rest.find_first_of(",:");
                    const std::string_view item = rest.substr(0, comma);
                    std::size_t size{};
                    if (std::from_chars(item.data(), item.data() + item.size(), size)
                            .ec == std::errc{}) {
                        sizes.push_back(size);
                    }
                    rest = comma == std::string_view::npos ? std::string_view{}
                                                           : rest.substr(comma + 1);
                }
                AllocWatch::Watch(sizes);
                WriteDiag("boot.cfg: watching " + std::to_string(sizes.size()) +
                          " allocation sizes");
            } else if (line == "pso_probe=1") {
                D3D12::SetPsoCostProbe(true);
                WriteDiag("boot.cfg: measuring the driver's commit per graphics PSO");
            } else if (line == "host_trim=0") {
                config.host_trim = false;
                WriteDiag("boot.cfg: host_trim off");
            } else if (line == "pool_trim=0") {
                config.pool_trim = false;
                WriteDiag("boot.cfg: pool_trim off");
            } else if (line == "memory_audit=1" || line == "memory_audit=0") {
                config.memory_audit = line == "memory_audit=1";
                WriteDiag("boot.cfg: " + line);
            } else if (line == "pulse_diag=1") {
                Common::Pulse::SetDiagnostics(true);
                WriteDiag("boot.cfg: Pulse diagnostics on (GPU VA, shader code, page watch)");
            } else if (line == "play=1") {
                config.play = true;
                WriteDiag("boot.cfg: played by hand, no time limit or frame dumps");
            } else if (line == "renderer=null") {
                config.null_renderer = true;
                WriteDiag("boot.cfg: Null renderer");
            } else if (line.starts_with("input=")) {
                if (auto step = ParseInputStep(line.substr(6))) {
                    config.input_script.push_back(std::move(*step));
                    WriteDiag("boot.cfg: input " + line.substr(6));
                } else {
                    WriteDiag("boot.cfg: IGNORED bad input line " + line.substr(6));
                }
            } else if (line.starts_with("game=")) {
                config.game = line.substr(5);
                WriteDiag("boot.cfg: game " + config.game);
            }
        }
}

} // namespace Jadyx
