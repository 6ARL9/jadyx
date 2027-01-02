// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <array>
#include <optional>
#include <string>
#include <vector>

#include "common/common_types.h"
#include "common/settings.h"
#include "common/wake_flag.h"
#include "common/windows/cpu_pin.h"
#include "core/file_sys/actor_distance.h"
#include "core/frame_rate_help.h"
#include "core/hle/kernel/core_lending.h"
#include "core/wake_distance.h"
#include "jadyx/app/boot_renderer_decls.h"
#include "jadyx/input/uwp_input.h"
#include "jadyx/settings/graphics_settings.h"
#include "jadyx/settings/upscaling.h"
#include "video_core/frame_pipeline.h"
#include "video_core/renderer_d3d12/d3d12_async_pipelines.h"
#include "video_core/renderer_d3d12/d3d12_frame_gen_pacer.h"
#include "video_core/renderer_d3d12/d3d12_pipeline_key_mode.h"

namespace Jadyx {

/// Games never emit the sentinels; without an explicit time they run this long.
constexpr u32 DEFAULT_GAME_RUN_SECONDS = 120;

/// Optional boot.cfg next to boot.nro (written by package-appx.ps1 -RunSeconds).
struct BootConfig {
    /// > 0: the payload does not emit the sentinels (deko3d examples, games, ...); run it this long.
    u32 run_seconds{};
    /// > 0: the game's bottleneck capture starts this many seconds into the session ("hunt_at="),
    /// so PC runs time a scene with no one at the pad.
    u32 hunt_at{};
    /// > 0: a frame chain timeline (the T key) starts this many seconds in ("frame_trace_at=").
    u32 frame_trace_at{};
    /// > 0: frame chain timelines saved automatically when the game raises its swap interval
    /// (drops to a lower frame rate), 300 vsyncs before and 180 after ("frame_trace_on_drop=").
    u32 frame_trace_on_drop{};
    /// The bottleneck capture starts at the 64th dispatch of this compute shader ("hunt_cs=").
    u64 hunt_cs{};
    /// The storage buffers of this compute shader are dumped around four dispatches ("cs_inputs=").
    u64 cs_inputs{};
    /// > 0: the session closes this many seconds in ("quit_at="), for unattended PC runs.
    u32 quit_at{};
    /// PC test budget; hard process-commit enforcement belongs to local-run.ps1.
    u32 memory_limit_mib{};
    /// Per-core JIT code cache ("jit_cache_mib="). Full, it is cleared with all the blocks'
    /// metadata, so it bounds the JIT's memory: a large game compiled 400+ MiB in two minutes on
    /// the default 512 MiB per core, and 1 GiB with the metadata, without ever releasing any.
    /// At 128 the same game filled it twice during its load (~150 MiB a core) and recompiled
    /// everything; it is committed as it fills, so a smaller game never pays for the rest.
    /// Short of memory, the caches stop growing instead (JIT_CAP_FLOOR): at 128 for a game that
    /// had come close, it compiled 1.2M blocks loading.
    u32 jit_cache_mib{256};
    /// Guest loads and stores call shared thunks ("jit_thunks=0" emits them inline in each block:
    /// no call per access, but much bigger code in the same caches).
    bool jit_thunks{true};
    /// "jit_inline_mib=N": with the thunks, accesses are emitted inline until the code caches
    /// together hold N MiB (Dynarmic::SetInlineAccessBudget); 0 keeps every access on a thunk.
    u32 jit_inline_mib{};
    /// "jit_page_reuse=N": 64-bit guest loads within N bytes of each other from one address, and
    /// runs of stores, look the page table up once (0: every access). "jit_page_reuse_stores=0":
    /// only loads. "jit_copy_free=1": values still needed stay in host registers rather than going
    /// to the stack. "jit_forward=1": a register written by halves and read whole does not go
    /// through memory. "jit_frame_pointer=0": blocks leave the host's frame pointer alone.
    /// (Dynarmic::A64::UserConfig.)
    u32 jit_page_reuse{};
    bool jit_page_reuse_stores{true};
    bool jit_copy_free{};
    bool jit_forward{};
    bool jit_frame_pointer{true};
    /// "jit_scalars=1": floats stay in the vector registers between operations
    /// (Dynarmic::A64::UserConfig::scalars_in_vector_registers).
    bool jit_scalars{};
    /// "jit_plain_acquire=1": the game's load-acquires do not take the value away from the other
    /// cores (Dynarmic::A64::UserConfig::plain_ordered_loads).
    bool jit_plain_acquire{};
    /// "jit_host_flags=1": a branch or a select right after a comparison uses the host's flags
    /// (Dynarmic::A64::UserConfig::branch_on_host_flags).
    bool jit_host_flags{};
    /// "jit_fold_offsets=1": accesses that share a page table entry add their offset themselves
    /// (Dynarmic::A64::UserConfig::fold_access_offsets).
    bool jit_fold_offsets{};
    /// "jit_profile_used=1": of the blocks prepared at boot, the ones the game no longer runs leave
    /// its profile, so the next boot does not prepare them (Core::JitPrewarm::AgeRecords).
    bool jit_profile_used{};
    /// "jit_expect_offset=1": guest loads and stores go ahead with the offset most of the game's
    /// memory has while its page is looked up (Common::PageTable::SetJitExpectsOffset).
    bool jit_expect_offset{false};
    /// JIT code memory mapped twice, executable and writable, so no page changes protection per
    /// compiled block ("jit_dual_map=0" keeps paged W^X). Used only where the runtime passes a probe.
    bool jit_dual_map{true};
    /// One A64 code cache for all the cores of a process ("jit_shared_cache=1"): a block compiled
    /// on one core runs on every core instead of each compiling its own copy. Needs jit_dual_map;
    /// without it the cores keep private caches.
    bool jit_shared_cache{false};
    /// A guest instruction cache invalidation reaches every core's JIT ("icache_broadcast=0": only
    /// the core that ran it, as before; for comparisons).
    bool icache_broadcast{true};
    /// JIT code chunks locked in the working set through their write view ("jit_lock_code=0"
    /// leaves them pageable): short of memory the console trimmed a page code was being written
    /// to, and the write faulted.
    bool jit_lock_code{true};
    /// Locked chunks also locked through their executable view ("jit_lock_exec=0" leaves it to
    /// be mapped on first run): a first run of code in a page made another core's store into the
    /// same page fault on the console.
    bool jit_lock_exec{true};
    /// Locking a chunk raises the working set maximum past what the app reaches
    /// ("jit_lock_no_trim=0" raises only the minimum, as before): with the maximum left at the
    /// locked code plus one chunk, every chunk locked while a game ran trimmed gigabytes out of
    /// the working set (Dynarmic::SetLockedCodeKeepsWorkingSet).
    bool jit_lock_no_trim{true};
    /// Texture memory past which clean textures unused for a while are evicted even with headroom
    /// left ("texture_cap_mib=", 0 turns it off). They decode again from guest memory when used.
    /// At 1024 a heavy world entry kept 830 MiB of textures through its load and ran out of memory;
    /// at 768 the cap evicts during the load and the same entry held.
    u32 texture_cap_mib{768};
    /// Free app memory the textures leave alone ("texture_cap_line_mib=", 0 keeps the cap fixed).
    /// Above it the cap grows into the rest; texture_cap_mib stays the floor. Below guest swap's low
    /// mark, so cold guest memory leaves first: a world with 1150 MiB of live textures and 1 GiB free
    /// sat over the cap for good, evicting, moving and creating textures all the time (30 heaps a
    /// minute), and came with bursts of half-second frames. 768 leaves room for a load spike (500
    /// MiB in ten seconds was seen) while they evict.
    std::optional<u32> texture_cap_line_mib{768};
    /// Small sampled textures placed at 4 KiB instead of 64 KiB ("small_textures=0" turns it off).
    bool small_textures{true};
    /// A texture heap class that grew gets one spare heap made on another thread while memory
    /// is plentiful ("spare_heaps=0" turns it off).
    bool spare_heaps{true};
    /// Guest buffers placed in pooled heaps instead of one committed resource each
    /// ("buffer_heaps=0" turns it off).
    bool buffer_heaps{true};
    /// Largest buffer placed in those heaps, in MiB ("buffer_heap_max_mib=N", 1 to 16).
    u32 buffer_heap_max_mib{16};
    /// Transfer buffers placed in pooled heaps too ("transfer_heaps=0|1").
    bool transfer_heaps{true};
    /// Seconds an extra empty texture heap is kept without pressure ("idle_heap_seconds=N").
    u32 idle_heap_seconds{10};
    /// 3D textures in GPU memory, not the CPU-writable heaps ("volumes_in_gpu_memory=0|1"; off).
    bool volumes_in_gpu_memory{};
    /// Streamed volume parts uploaded per frame, in MiB ("volume_upload_mib=N", 1 to 64).
    u32 volume_upload_mib{6};
    /// Block-linear color textures of 64 KiB and more unswizzled on the GPU on upload
    /// ("gpu_unswizzle=0" brings back the CPU).
    bool gpu_unswizzle{true};
    /// Commit held back for the driver: a pipeline object that runs out of memory releases it and
    /// is created again ("oom_reserve_mib=0" turns it off).
    u32 oom_reserve_mib{32};
    /// What a draw does while its pipeline builds: is skipped, so the game never stops for a new
    /// pipeline ("full"), is skipped unless it is a full-screen pass or a target's first
    /// ("balanced"), or waits ("async_pipelines=off"). Unset follows the game's graphics settings.
    std::optional<D3D12::AsyncPipelines> async_pipelines;
    /// Draws of this many vertices or fewer always wait for their pipeline ("wait_small_draws=",
    /// 0 turns it off).
    u32 wait_small_draws{};
    /// Pipeline build workers, 1-8 ("pso_workers="); 0 keeps the default of 4.
    u32 pso_workers{};
    /// Workers that build the disk cache on the loading screen, 1-12 ("pso_boot_workers="); 0
    /// keeps the default of one per logical CPU.
    u32 pso_boot_workers{};
    /// Build priority levels (D3D12::SetPipelineBuildPriority): 0 below normal ... 4 time
    /// critical. Base of every build ("pso_priority=", default 0); a build some thread waits for
    /// ("pso_boost=", default 0, off).
    u32 pso_priority{0};
    u32 pso_boost{0};
    /// A thread blocked on a pipeline lends its CPUs to the build ("pso_lend=0" turns it off).
    bool pso_lend{true};
    /// Draws are recorded ahead of their pipelines ("pso_defer=0" turns it off).
    bool pso_defer{true};
    /// The driver's compiled PSOs kept on disk and handed back to it ("pso_blobs=1"); off by
    /// default, as the console's driver may not take them.
    bool pso_blobs{};
    /// Upload staging in CPU-cached memory instead of write-combined ("cached_staging=0" turns it
    /// off).
    bool cached_staging{true};
    /// Plain textures in CPU-writable heaps, their first upload written in place
    /// ("cpu_texture_writes=0" turns it off); cache-coherent UMA devices only.
    bool cpu_texture_writes{true};
    /// Over the texture cap, MiB of live textures a frame moves out of mostly free heaps
    /// ("heap_compaction_mib=", 0 keeps them in place).
    u32 heap_compaction_mib{32};
    /// D3D12 debug layer (renderer_debug); PC only, the console has no SDK layers.
    bool debug_layer{};
    /// With the debug layer, GPU-based validation too ("debug_layer=gbv").
    bool gpu_validation{};
    /// DRED breadcrumbs and page-fault tracking ("dred=1"); diagnostic and deliberately opt-in.
    bool dred{};
    /// GPU-written breadcrumbs around every command ("gpu_breadcrumbs=1", turns dred on): a hang
    /// report names the command the GPU never finished. Slows the GPU down.
    bool gpu_breadcrumbs{};
    /// Each command also closed alone on a scratch list ("close_probe=1"): names the call that
    /// fails a command list's Close. Slow, diagnostic only.
    bool close_probe{};
    /// Release idle pipelines' PSOs ("pso_eviction=0" keeps them unless memory nearly runs out).
    bool pso_eviction{true};
    /// Build dormant PSOs in the background while memory is plentiful ("pso_prewarm=0" leaves
    /// them to their first draw).
    bool pso_prewarm{true};
    /// Indirect draw macros read GPU-written arguments back on the CPU ("indirect_macro_cpu=1"):
    /// A/B against drawing from the GPU-side arguments.
    bool indirect_macro_cpu{};
    /// Sample counts reach the guest as never zero ("occlusion_force_visible=1"): A/B for
    /// objects the game's occlusion culling drops.
    bool occlusion_force_visible{};
    /// A global UAV barrier after every draw and dispatch ("uav_sync=1"): A/B for flicker from a
    /// barrier the renderer misses.
    bool uav_sync{};
    /// Depth targets at a mip level of a mipmapped image become separate aliased images again
    /// ("mip_rt=0"): reproduces the alias path depth pyramids took before.
    bool mip_render_targets{true};
    /// A render target redrawn at another size uploads guest memory again instead of taking the
    /// previous size's contents on the GPU ("rt_inherit=0").
    bool render_target_inheritance{true};
    bool reclaim_superseded_images{true};
    /// Filtered MIN/MAX sampler reductions go to the hardware although the device reports no
    /// support ("min_max_filter=force").
    bool force_min_max_filter{};
    /// Filtered MIN/MAX samplers filter normally with no shader emulation ("min_max_filter=off"):
    /// A/B for the cost of the emulation; results are wrong.
    bool skip_min_max_filter{};
    /// The shader emulates filtered MIN/MAX reductions the device has ("min_max_filter=emulate"):
    /// times on a desktop GPU the path consoles without the reductions take.
    bool emulate_min_max_filter{};
    /// Look for a removed device after every descriptor a draw writes ("descriptor_checks=1"), to
    /// name the view that removed it; costs a kernel call per descriptor.
    bool descriptor_checks{};
    /// Controller-accessible bounded F7 equivalent, shown only in diagnostic packages.
    bool material_capture_menu{};
    /// Controller bottleneck capture ("hunt=1"): LocalState/jadyx/log/jadyx_hunt.txt, read by
    /// tools/xbox/hunt-report.py. Shown only in diagnostic packages (package-appx.ps1 -Hunt).
    bool hunt_menu{};
    /// Geometry glitch hunt page in the in-game menu ("glitch_hunt_menu=1"): a capture of what
    /// every draw read, for tools/xbox/glitch-report.py, and live A/B renderer switches.
    bool glitch_hunt_menu{};
    /// Frames one glitch capture takes ("glitch_frames=N", 1-240; 0 = 20).
    u32 glitch_frames{};
    /// Geometry hunt ("geo_hunt=1"): re-hashes clean buffer pages at bind time and logs the
    /// guest writes the tracker missed (LocalState/jadyx/log/geometry). "geo_hunt_check_kb=N" /
    /// "geo_hunt_upload_kb=N" set the per-frame budgets (0 = 4096 / 32768).
    bool geo_hunt{};
    /// "pso_menu=1": the quick menu row that changes pso_boost at run time.
    bool pso_menu{};
    /// Out-of-range index check and fix (on by default): "geo_oob=0" turns both off,
    /// "geo_oob_fix=0" keeps the check and its log but draws the triangles as they are.
    bool geo_oob{true};
    bool geo_oob_fix{true};
    u32 geo_hunt_check_kb{};
    u32 geo_hunt_upload_kb{};
    /// On by default ("precise_writes=0" or the glitch hunt page turns it off): CPU writes into a
    /// GPU-written page but over none of its GPU bytes apply at once instead of being gathered.
    bool precise_writes{true};
    /// Guest shuffles read their source lanes through indices the wave agrees on (on unless
    /// "shuffle_wave_uniform=0"): the Series driver reads the first lane's source on every lane.
    bool shuffle_wave_uniform{true};
    /// Per-pixel texture picks from handle arrays sample a pool through a remap table (on unless
    /// "texture_remap=0").
    bool texture_remap{true};
    /// Decode block-compressed 3D textures to plain texels on the CPU, as SetBcArrayDecode does
    /// for 2D arrays: 2 all of them ("bc_3d=decode"), 1 only BC6H ("bc_3d=hdr"), 0 none
    /// ("bc_3d=native", the default while it is measured).
    u8 bc_3d_mode{};
    /// Split large texture unswizzles across helper threads ("parallel_unswizzle=0" turns it off).
    bool parallel_unswizzle{true};
    /// Keep one large staging upload buffer across frames ("keep_large_staging=0" turns it off).
    bool keep_large_staging{true};
    /// "staging_lean_mib=N" (0-2048): free app memory under which upload memory is kept small
    /// (D3D12::SetStagingLeanMib).
    u32 staging_lean_mib{};
    /// "texture_critical_keep=1": reloaded textures survive the Critical level too
    /// (D3D12::SetTextureCriticalKeep).
    bool texture_critical_keep{};
    /// "buffer_heap_drain=1": half-used heaps of buffers are emptied (D3D12::HeapDrain).
    bool buffer_heap_drain{};
    /// Probe how the console reads each shape of BC6H 3D texture a game creates
    /// ("bc_volume_probe=1"): measurement only, results in the log.
    bool bc_volume_probe{};
    /// Probe how the console reads each shape of BC 2D array the emulator decodes
    /// ("bc_array_probe=1"): measurement only, results in the log.
    bool bc_array_probe{};
    /// BC 2D arrays kept compressed through an integer alias ("bc_array_alias=0|1|2"; 2 by
    /// default: mipmapped ones too).
    u8 bc_array_alias{2};
    /// Large BC volumes read and uploaded in the background ("bc_volume_stream=0|1").
    bool bc_volume_stream{true};
    /// Games on external storage read through a block cache ("rom_cache=0|1"; off by default).
    bool rom_cache{};
    /// Games on external storage learn their read order and read ahead ("rom_learn=0|1").
    bool rom_learn{true};
    /// Every read of the game's storage written to the log for offline study ("rom_trace=1").
    bool rom_trace{};
    /// MiB of the console's storage for blocks of games on external storage already read
    /// ("rom_cache_mib=0-8192"; 0 turns it off).
    u32 rom_cache_mib{1024};
    /// Seconds without reads after which a game's USB drive gets a small one, so it does not go to
    /// rest ("drive_awake_s=0-60"; 0 leaves it alone).
    u32 drive_awake_s{};
    /// No black screens between two scenes of a game ("picture_keep=1"), for at most
    /// "picture_keep_s=1-60" each, under text that covers up to "picture_keep_sparse=0-50" % of a
    /// black picture (D3D12::PictureKeeper).
    bool picture_keep{};
    u32 picture_keep_s{12};
    u32 picture_keep_sparse{10};
    /// What a fade to black gets down to on the screen, in % ("picture_keep_level=0-100"), and the
    /// longest the next scene takes to come over the last ("picture_keep_change_ms=0-3000").
    u32 picture_keep_level{65};
    u32 picture_keep_change_ms{900};
    /// Soft gradients without the steps of the game's formats ("picture_smooth=1"); needs
    /// picture_keep.
    bool picture_smooth{};
    /// "rom_cache_keep=1": that cache and its index stay from run to run (SetRomDiskCacheKeep).
    bool rom_cache_keep{};
    /// Storage reads held to 40 MB/s ("read_pacing=0|1").
    bool read_pacing{true};
    /// The cache also reads ahead of in-order reads ("rom_readahead=0|1"; off by default).
    bool rom_readahead{};
    /// Fine per-draw D3D12 CPU timers ("gpu_profile=1"). Off because clock reads are measurable.
    bool gpu_profile{};
    /// Writes every translated guest shader to the dump folder ("dump_guest_shaders=1").
    bool dump_guest_shaders{};
    bool full_gpu_capture{};
    bool full_gpu_capture_self_test{};
    /// Render targets are read back only after each operation ("gpu_capture_targets=after").
    bool full_gpu_capture_targets_after{};
    std::vector<u64> full_gpu_capture_ps; // gpu_capture_ps=: only these pixel shaders, in full
    /// Logs CPU buffer writes lost to GPU-written ranges ("buffer_write_origins=1").
    bool buffer_write_origins{};
    /// Per-core JIT elapsed time and slow callback counts ("cpu_profile=1"). Diagnostic only.
    bool cpu_profile{};
    /// In-process sampling profiler over every named thread ("profile=1"; "profile=full" adds the
    /// gpu_profile and cpu_profile timers): stacks and CPU time per thread in
    /// LocalState/jadyx/log/jadyx_profile.txt, read by tools/xbox/profile-report.py. Off unless a
    /// diagnostic package asks for it (package-appx.ps1 -Profile).
    bool profile{};
    u32 profile_hz{250};      ///< "profile_hz=": samples per second of each running thread.
    u32 profile_window{20};   ///< "profile_window=": seconds per report window.
    /// "profile_stall_ms=": how late a frame is when every thread is sampled (10-1000).
    u32 profile_stall_ms{35};
    /// "profile_stall_stride=": while it is, every thread is sampled once in this many ticks.
    u32 profile_stall_stride{2};
    /// "profile_threads=": only threads whose name starts with one of these (comma separated).
    std::string profile_threads;
    /// "profile_stall_only=1": sample only while a frame is late.
    bool profile_stall_only{};
    /// "core_nudge=1": while a frame is late, the emulated cores are suspended and resumed for a
    /// moment every 2 ms, as a stall-only profile does (Common::SamplingProfiler nudge_only).
    bool core_nudge{};
    /// "core_nudge_ms=": how late a frame is before the cores are nudged (10-100).
    u32 core_nudge_ms{22};
    /// "core_nudge_follow=1": core_nudge_ms is how late a frame is at 60 fps; a game at 30 fps is
    /// late 16.7 ms later (Common::SamplingProfiler::Options::follow_frame_rate).
    bool core_nudge_follow{};
    /// "scratch_release_s=N" (0-600): the large upload scratch of the texture cache goes back to
    /// the system after N seconds unused (VideoCommon::scratch_release_seconds; 0 keeps it).
    u32 scratch_release_s{};
    /// "texture_reload_keep_s=N" (0-600): an image made again soon after the GC evicted it stays
    /// through GCs that are not aggressive for N seconds (VideoCommon::gc_reload_keep_frames).
    u32 texture_reload_keep_s{};
    /// "readback_keep=1": small readback buffers (128 KiB and less) stay for the session instead
    /// of going back and being made again (D3D12::SetKeepSmallReadbacks).
    bool readback_keep{};
    /// "readback_prewarm=N" (0-64): N readback buffers of 64 KiB and N of 128 KiB made before the
    /// game draws, readbacks of 64 KiB and less sharing them (D3D12::SetPrewarmReadbacks).
    u32 readback_prewarm{};
    /// "astc_batch=1": ASTC images recompressed to BC on the GPU a batch of bands at a time
    /// (D3D12::SetAstcBatch).
    bool astc_batch{};
    /// "heap_keep_targets=1": over the texture cap, one empty heap per render target class stays
    /// (D3D12::SetKeepTargetHeaps).
    bool heap_keep_targets{};
    /// "buffer_recycle=1": cache buffers handed back serve requests a little smaller and stay
    /// longer (D3D12::SetBufferRecycle).
    bool buffer_recycle{};
    /// "buffer_spares=1": cache buffers made ahead on a background thread
    /// (D3D12::SetSpareBuffers).
    bool buffer_spares{};
    /// "astc_scan_direct=1": the alpha scan of an ASTC image reads guest memory where it is
    /// instead of a copy of it (VideoCommon::astc_scan_direct).
    bool astc_scan_direct{};
    /// "image_recycle=1": released placed textures kept for the next of their description
    /// (D3D12::SetImageRecycle).
    bool image_recycle{};
    /// "shader_code_on_disk=1": built pipelines keep no copy of their shaders' DXIL
    /// (D3D12::SetDxilOnDisk).
    bool shader_code_on_disk{};
    /// "texture_light=1": textures that are only sampled are made without the right to be render
    /// targets, which takes less memory (D3D12::SetLightTextures).
    bool texture_light{};
    /// "cpu_write_queue_entries=N": writes each guest CPU write queue holds (1024-32768; 0 keeps
    /// VideoCommon::CpuWriteQueue's 4096).
    u32 cpu_write_queue_entries{};
    /// "cpu_write_merge=1": a queued write grown by the next one that touches it
    /// (VideoCommon::CpuWriteQueue::SetMergeWrites).
    bool cpu_write_merge{};
    /// "cpu_write_try_first=1": OnCPUWrite at once when the cache locks are free, the queue only
    /// when they are taken (VideoCommon::CpuWriteQueue::SetTryFirst).
    bool cpu_write_try_first{};
    /// "cpu_write_open=1": the first queued store into a page lets the next ones through as plain
    /// stores (VideoCommon::CpuWriteOpen).
    bool cpu_write_open{};
    /// "cpu_write_open_runs=1": with it, runs of stores share a page table entry all the same
    /// (jit_page_reuse_stores), and whoever closes a page waits for the runs under way
    /// (VideoCommon::CpuWriteOpen::SetStoresInRuns).
    bool cpu_write_open_runs{};
    /// "vsync_follow_display=1": the emulated vsync at the display's measured refresh, a few ms
    /// after each vblank (Common::DisplayClock).
    bool vsync_follow_display{};
    /// "audio_follow_display=1": with vsync_follow_display, the audio output plays the guest's samples
    /// at the display's pace too (Common::DisplayClock::AudioRate), so audio stays with video.
    bool audio_follow_display{};
    /// "audio_wait_frames=1": picture and sound stay together (Common::FrameLag) in a game whose
    /// scenes at 30 frames a second move on by frames.
    bool audio_wait_frames{};
    /// "audio_recover=0": a failed or stalled audio output stays silent until the game restarts;
    /// on (the default), the sink opens the output again (AudioCore::Sink::recover_output).
    bool audio_recover{true};
    /// "image_tasks_shared=1": the thread that waits for the image workers (the ASTC alpha scan,
    /// split reads, unswizzling) takes the tasks none has begun (Tegra::Texture::ParallelTasks).
    bool image_tasks_shared{};
    /// "present_pick=1": the display shows a color image of the framebuffer's size the GPU drew
    /// before another image at the address modified later (VideoCommon::PresentDiag).
    bool present_pick{};
    /// "present_hold=1": after GPU-drawn frames, an image the GPU never drew (or guest memory) is
    /// not shown for a few composites; the screen keeps the last frame (VideoCommon::PresentDiag).
    bool present_hold{};
    /// "black_watch=1": every composited frame sampled, runs of black frames logged
    /// (D3D12::BlackWatch).
    bool black_watch{};
    /// "volume_slices=1": a streamed BC volume unswizzled a chunk of slices at a time
    /// (D3D12::SetVolumeSlices).
    bool volume_slices{};
    /// "texture_read_split=1": a texture read for a GPU decode flushes the buffer cache once per
    /// run of device memory and copies on the helper threads (VideoCommon::texture_read_split).
    bool texture_read_split{};
    /// How idle emulated cores wait for work ("idle_spin=off|adaptive|adaptive:<us>|fixed:<us>").
    Common::SpinPolicy idle_spin{};
    /// Per-game JIT profile, compiled before the guest runs ("jit_prewarm=1", the default),
    /// only learned ("jit_prewarm=record") or disabled ("jit_prewarm=0").
    enum class JitPrewarm { Off, Record, Warm } jit_prewarm{JitPrewarm::Warm};
    /// Fixed prewarm budget per core for A/B tests ("jit_prewarm_mib="), 0 for the learned one
    /// (PrewarmBudget). The learned step is still observed and stored as usual.
    u32 jit_prewarm_mib{};
    /// XAudio2 performance samples and queue counters ("audio_profile=1").
    bool audio_profile{};
    /// Timed silent output for comparison and audio-device diagnosis ("audio=null").
    bool null_audio{};
    /// Diagnostic only: ignore requests for 30 Hz presentation ("force_swap_interval=1").
    bool force_swap_interval_one{};
    /// Copy and present frames on a thread of their own, so the GPU thread never waits for the
    /// display ("async_present=0" presents on the GPU thread, as Present used to).
    bool async_present{true};
    /// Present on a GPU queue of its own, so a frame's copy to the screen does not wait behind
    /// the emulation's next work ("present_queue=0" turns it off).
    bool present_queue{true};
    /// Sampler border colors as the guest GPU keeps them ("border_color=exact|8bit|bw",
    /// D3D12::BorderColorMode).
    u8 border_color{};
    /// Pipelines keyed by the depth bias D3D12 applies, slope and clamp in 1/16 steps
    /// ("depth_bias_round=0" turns it off).
    bool depth_bias_round{true};
    /// Shader outputs to 8-bit UNORM targets round ties down like the guest ("unorm_round=0"
    /// turns it off).
    bool unorm_round{true};
    /// Cube samples with NaN or zero directions read a defined face ("cube_sanitize=0" turns it
    /// off).
    bool cube_sanitize{true};
    /// Lowered fp16 math flushes half denormals as the guest's FTZ ("half_ftz=0" turns it off).
    bool half_ftz{true};
    /// Single-sample alpha-to-coverage with the guest's dither, in the shader ("a2c_shader=0"
    /// turns it off).
    bool a2c_shader{true};
    /// BC1-3 textures up to 32 KiB decoded on the CPU with the guest's palette
    /// ("small_bc_palette=0" turns it off).
    bool small_bc_palette{true};
    /// BC textures kept as plain texels (arrays, unaligned extents, the guest palette) decoded by
    /// a compute shader instead of the CPU ("bc_gpu_decode=0" turns it off).
    bool bc_gpu_decode{true};
    /// Texture heaps and staging created without the OS zeroing their pages
    /// ("not_zeroed_heaps=0" turns it off).
    bool not_zeroed_heaps{true};
    /// Frames generated between the game's ("frame_gen=off|auto|30|60"): auto takes games under
    /// 28 fps (on average) to 30 and under 56 to 60. Unset follows the game's graphics settings
    /// (on is auto).
    std::optional<D3D12::FrameGenMode> frame_gen;
    /// Single-sample depth bias added in the fragment shader ("depth_bias_shader=0" turns it off).
    bool depth_bias_shader{true};
    /// That bias read from root constants instead of built into each pipeline
    /// ("depth_bias_constants=0" turns it off).
    bool depth_bias_constants{true};
    /// FSR on an image that already has the screen's size ("fsr_same_size=0" turns it off).
    bool fsr_same_size{true};
    /// With FSR chosen, FSR does the enlargement a game does itself before it draws its interface
    /// ("scene_enlarge=0" leaves the game's filter; D3D12::SceneEnlarger).
    bool scene_enlarge{true};
    /// "texture_lod_bias=-1..0": D3D12::SetTextureLodBias.
    f32 texture_lod_bias{};
    /// "anisotropy_masks=1": the added filtering on masks and normal maps too
    /// (D3D12::SetMasksFilteredAsWorld).
    bool anisotropy_masks{};
    /// "color_feedback_mib=N" (64-2048): D3D12::SetColorFeedbackBudget.
    u32 color_feedback_mib{256};
    /// Whether the GPU reads process memory in place, probed and logged at device creation
    /// ("memory_import_probe=1").
    bool memory_import_probe{};
    /// This boot's image upscaling instead of the saved one, for test runs ("upscaling=fsr";
    /// upscaling.h ParseUpscaling lists the values). Not saved.
    std::optional<Upscaling> upscaling;
    /// Make the D3D12 command list calls on a thread of their own, so the GPU thread only records
    /// them ("async_record=0" makes them on the GPU thread, as before the recorder). boot.cfg
    /// wins over Settings > Graphics and the game's own Graphics.
    bool async_record{true};
    /// Draw descriptor tables written on the recording thread ("descriptor_defer=0" writes them on
    /// the GPU thread); needs async_record. On since the console A/B of 0.3.9.111.
    bool descriptor_defer{true};
    /// An NV event the guest keeps giving up on stalls the guest until the GPU reaches it
    /// ("nv_event_stall=1", as before); by default the GPU commands are flushed and the wait goes on.
    bool nv_event_stall{false};
    /// Release the displayed buffers with a fence on the composite ("nv_release_fence=0" releases
    /// them with none and waits for every composite, as before).
    bool nv_release_fence{true};
    /// When the host side of a GPU syncpoint is signalled ("gpu_fence=immediate", "=safe", "=wait",
    /// "=balanced", "=accurate"), over Settings > Graphics and the game's own (GpuFence). "=safe"
    /// waits as often as "=wait" where a GPU-written buffer is downloaded every frame.
    std::optional<GpuFence> gpu_fence;
    /// Keep the previous draw's pipeline while no register its key reads changed
    /// ("pipeline_key_reuse=1"; "=check" refreshes the key and logs every reuse that would have
    /// drawn with another pipeline; "=0" turns it off).
    D3D12::PipelineKeyTracking::Mode pipeline_key_reuse{D3D12::PipelineKeyTracking::Mode::On};
    /// Keys that differ only in state their pipeline cannot show share one pipeline ("pso_fold=on";
    /// "=check" keeps the pipelines apart, logs what it would save and compares the ones it would
    /// merge; "=off"). Off until it has passed on the console.
    D3D12::PipelineKeyFold::Mode pso_fold{D3D12::PipelineKeyFold::Mode::Off};
    /// The rules it may use, a hexadecimal mask ("pso_fold_rules=ff"): one build tests each.
    u32 pso_fold_rules{D3D12::PipelineKeyFold::ALL_RULES};
    // The draw-path reuse below is on since the console A/B of 0.3.9.111 (per-draw CPU down about
    // 15%); each one turns off with "<key>=0".
    bool upload_copy{true}; ///< Short uniform copies through write-combined stores.
    bool uniform_reuse{true}; ///< Rebind unchanged streamed uniforms within a submission.
    bool rt_early_out{true}; ///< Skip re-preparing unchanged attachments per draw ("rt_early_out=0").
    bool stage_view_cache{true}; ///< Reuse each stage's resolved views and samplers.
    /// Bind the last draw's texture descriptors when a draw resolves the same views and samplers
    /// ("texture_replay=0|1|check", D3D12::TextureReplayMode).
    u8 texture_replay{1};
    /// The frame chain (VideoCore::FramePipeline): "present_mailbox=0|1|check" and
    /// "vsync_nowait=0|1|check".
    VideoCore::FramePipeline::Mode present_mailbox{VideoCore::FramePipeline::Mode::On};
    VideoCore::FramePipeline::Mode vsync_nowait{VideoCore::FramePipeline::Mode::On};
    /// "guest_clock_scale=50-100", over the game's own setting (CoreTiming::SetGuestClockPercent).
    std::optional<u32> guest_clock_percent;
    /// "guest_clock_frame_ms=0|20-60": host milliseconds of a frame before the guest's clock all but
    /// stops until the next one (CoreTiming::SetGuestClockFrameBudget). 0 turns it off.
    u32 guest_clock_frame_ms{};
    /// "guest_clock_follow_interval=1": that budget goes by the frame rate the game asks for, so a
    /// game that chose 20 fps for a while can go back to 30 (CoreTiming::SetGuestClockFollowsInterval).
    bool guest_clock_follow_interval{};
    /// "guest_clock_help=A,B" (50-100 each, 0 off): the counter's percent while a game that chose
    /// 20 fps could do 30, and while its frames only just fit 30 (Core::Timing::FrameRateHelp).
    Core::Timing::FrameRateHelp::Rules guest_clock_help{};
    /// "actor_distance=animals,enemies,objects": percents (100-300) of the distance at which Breath
    /// of the Wild shows each kind of actor (FileSys::ActorDistance).
    /// "actor_first_px=animals,enemies,objects": also so far that an actor is no taller than that
    /// many lines of a 1080p picture when it first shows (6-200).
    FileSys::ActorDistance::Settings actor_distance;
    /// "actor_distance_floor=1.0": the least that game multiplies those distances by as it runs
    /// (Loader::SetDistanceFloor). 0: its own factor.
    float actor_distance_floor{};
    /// "placement_help=Animal_,...": starts of the names of the kinds of actor that show up by
    /// their distance alone in that game (Core::Placement::Helper). None by default.
    std::vector<std::string> placement_help;
    /// "wake_distance=Enemy_:150,...": the distance at which the creatures of that game wake up, in
    /// percent of its own, by the starts of their names (Core::Placement::WakeDistance).
    std::vector<Core::Placement::WakeRule> wake_distance;
    /// "tiny_reads_exact=1" (VideoCore::SetTinyReadsExact).
    bool tiny_reads_exact{};
    /// "exact_gpu_reads=0|1", over the game's own setting (VideoCore::SetExactGpuReads).
    std::optional<bool> exact_gpu_reads;
    /// "semaphore_order=supersede|strict" (VideoCore::SemaphoreOrder); supersede by default.
    bool semaphore_order_strict{};
    /// "swap_interval_hold=0|1|check".
    VideoCore::FramePipeline::Mode swap_interval_hold{VideoCore::FramePipeline::Mode::Off};
    /// "pso_budget=0|1|check" (D3D12::SetPsoBudget).
    VideoCore::FramePipeline::Mode pso_budget{VideoCore::FramePipeline::Mode::On};
    /// "pso_budget_slack=0": that budget is 6 ms even in frames that keep the GPU thread busy
    /// (D3D12::SetPsoBudgetSlack).
    bool pso_budget_slack{true};
    /// "gpu_profile_every=N": the phases of the draws of one heavy frame in N are timed
    /// (VideoCore::Perf::SetPhaseTimersEvery). 0 turns it off.
    u32 gpu_profile_every{};
    /// "fault_parts=1" (VideoCore::Perf::SetFaultParts). Diagnostic only.
    bool fault_parts{};
    /// "guest_threads_every=N": what each of the game's threads runs or waits for, every N seconds
    /// (15-600) while it plays, for a game whose characters stop with the picture still moving.
    u32 guest_threads_every{};
    /// "guest_lend_core=WAIT,RUN,REST" and "guest_lend_priority=N" (Kernel::CoreLending).
    Kernel::CoreLending::Rules guest_lend{};
    /// "pso_loading=0|1|check" (D3D12::SetPsoLoading).
    VideoCore::FramePipeline::Mode pso_loading{VideoCore::FramePipeline::Mode::On};
    /// "cpu_write_defer=0|1|check" (VideoCommon::CpuWriteQueue). boot.cfg wins over Settings >
    /// Graphics and the game's own Graphics, where it is off until the player turns it on.
    VideoCore::FramePipeline::Mode cpu_write_defer{VideoCore::FramePipeline::Mode::Off};
    /// "cpu_write_test=1" (VideoCommon::CpuWriteQueue::TestPhase). Diagnostic only.
    bool cpu_write_test{};
    /// "jit_read_table=0|1|check" (Common::PageTable::SetJitReadTable).
    VideoCore::FramePipeline::Mode jit_read_table{VideoCore::FramePipeline::Mode::On};
    /// Pushbuffer reads skip FlushRegion over memory no cache holds GPU writes for.
    bool dma_flush_filter{true};
    bool draw_sampler_reuse{true}; ///< Gather-local TSC resolution.
    /// Where pixel and vertex shaders keep large local memory: 0 auto (boot probe), 1 pool,
    /// 2 private arrays ("ps_scratch=" and "vs_scratch=auto|uav|native",
    /// D3D12::LocalMemoryScratchMode).
    u8 ps_scratch{};
    u8 vs_scratch{};
    /// Indexed local memory of up to this many words stays private when the pool is on
    /// ("scratch_private=N", D3D12::SetLocalMemoryPrivateWords).
    u32 scratch_private{64};
    /// Host timing waits sleep on a high-resolution timer and wait only its lateness on the CPU
    /// ("timer_sleep=0" waits the last timer tick on the CPU, as before).
    bool timer_sleep{true};
    /// Most microseconds a host timing wait spends on the CPU before its deadline
    /// ("timer_spin=<us>"); past that a late timer makes the event late. Unset follows the
    /// timer's learned lateness ("timer_spin=auto"), which on Series keeps nearly every wait on
    /// the CPU: 0.3.8.70 measured a whole core spent there and 2-3 FPS less than with 100 us.
    std::optional<u32> timer_spin_us{100};
    /// Exclusive loads and stores emitted inline through the page table ("inline_exclusives=0"
    /// calls the exclusive monitor for each one, as before 0.3.8.71).
    bool inline_exclusives{true};
    /// Where the guest cores and other named threads run among the app's cores ("cpu_pin=cores"
    /// gives each guest core a physical core, "cpu_pin=split" its first logical processor and the
    /// rest the second ones, "cpu_pin=map:name=core.logical,..." or "cpu_pin=topology" each
    /// named thread where the map says, the default); off leaves them to the scheduler.
    Common::Windows::CpuPin cpu_pin{Common::Windows::CpuPin::Map};
    /// A cpu_pin key in boot.cfg: it wins over the fixed core map setting.
    bool cpu_pin_from_boot_cfg{};
    /// "cpu_pin_follow=1": the map's place for a guest core follows the busiest emulated core
    /// (Common::Windows::FollowBusiestGuestCore).
    bool cpu_pin_follow{};
    /// "cheat_restore=1": when the cheat list changes, the game's code gets its own bytes back
    /// where cheats wrote it (Core::Memory::SetCheatRestore).
    bool cheat_restore{};
    /// "cheat_write_same=1": cheats write even what is there already (SetCheatWriteSame).
    bool cheat_write_same{};
    /// "cheat_start_s=N" (0-300): seconds after the game's first frame the cheats begin
    /// (Core::Memory::SetCheatStart).
    u32 cheat_start_s{};
    /// "read_images_kept=1": images the CPU reads are downloaded again after each GPU write
    /// (VideoCore::SetReadImagesKept).
    bool read_images_kept{};
    /// "read_images_kept_kib=N" (4-16384): the largest image read_images_kept keeps current
    /// (VideoCore::SetReadImageKeptBytes); 256 KiB unless set.
    u32 read_images_kept_kib{256};
    /// "guest_lock_first=1": a guest core waiting for a cache lock gets it before the GPU thread's
    /// next draw (D3D12::GuestLockGate).
    bool guest_lock_first{};
    /// "readback_log=0": no sampled log lines for GPU downloads and for CPU reads that waited for
    /// a flush (VideoCommon::ReadbackTrace::log_enabled).
    bool readback_log{true};
    /// "pso_boot_max=N" (0-16384): most pipelines of earlier sessions built at boot, the ones a
    /// draw waited for first and then the most recently drawn (D3D12::SetPipelineBootMax). Each
    /// costs driver time at boot and memory for the session.
    u32 pso_boot_max{4096};
    /// "pso_prewarm_free_mib=N" (512-4096): free app memory over which the pipelines not built at
    /// boot are built in the background, one at a time (D3D12::SetPipelinePrewarmFree).
    u32 pso_prewarm_free_mib{1536};
    /// "texture_pressure_mib=N" (448-1536): free app memory at and under which textures unused
    /// for a few seconds are dropped (D3D12::SetTexturePressureMib).
    u32 texture_pressure_mib{768};
    /// "jit_profile_release=0": keep each core's JIT profile in memory after the warm pass
    /// (Core::SetPrewarmProfileRelease).
    bool jit_profile_release{true};
    /// "guest_lock_spin_us=N" (0-2000): a guest core that finds a cache lock taken tries it again
    /// for up to N microseconds before it blocks (D3D12::GuestLockGate::LockAsGuest). 0: blocks.
    u32 guest_lock_spin_us{};
    /// "download_slices=1": the fence thread lands buffer downloads a slice at a time and lets the
    /// cache locks go between slices (VideoCore::SetDownloadSlices).
    bool download_slices{};
    /// "buffer_downloads=read": fences download only the GPU's buffer writes to pages the guest
    /// CPU has read (VideoCore::SetBufferDownloadsRead); "all" downloads every one.
    bool buffer_downloads_read{};
    /// Settings > Graphics "Fixed core map" (the game's own over the global one): the topology
    /// map instead of the default, which pins only the GPU thread.
    bool fixed_core_map{};
    /// VideoCore::FastPaths, from Settings > Graphics and the game's own Graphics.
    bool gpu_fast_paths{true};
    /// VideoCommon::CpuWriteQueue::SetAllWrites, from Settings > Graphics and the game's own Graphics.
    bool cpu_write_all{true};
    bool cpu_probe{}; ///< Measures the app's logical processors before the guest (cpu_probe.h).
    bool timer_profile{}; ///< HostTiming waits only; opt-in, separate from draw profiling.
    /// File name of a game in LocalState\games to boot instead of boot.nro (package-appx.ps1 -Game).
    std::string game;
    /// Eden's log filter (e.g. "*:Info HW.GPU:Debug"); empty keeps the default.
    std::string log_filter;
    /// Graphics bugs, unsupported features and every UNIMPLEMENTED/assert, deduplicated and
    /// counted in LocalState/jadyx/log/jadyx_graphics_bugs.{log,json} ("bug_tracker=0" disables it).
    bool bug_tracker{true};
    /// Null renderer even with a window, to tell GPU hangs from CPU ones.
    bool null_renderer{};
    /// Presented frame whose draws the D3D12 renderer logs; 0 keeps its default.
    u32 traced_frame{};
    /// Presented frames the trace spans from traced_frame on (boot.cfg "trace_frames=").
    u32 traced_frames{1};
    s32 material_probe_x{-1}, material_probe_y{-1};
    u32 material_capture_frames{2}; // gpu_capture_frames=: new guest frames per menu capture
    /// "gpu_capture_text_mib=N" (1-64): text of one menu capture, with 4096 draws per 2 MiB.
    u32 material_capture_text_mib{2};
    /// "gpu_capture_inputs=1": a menu capture also reads back the GPU-written images each draw
    /// samples (D3D12::SetMaterialCaptureInputs).
    bool material_capture_inputs{};
    /// "gpu_capture_thumbs=1": the images of a menu capture also go to the log as small pictures
    /// (D3D12::SetMaterialCaptureThumbs).
    bool material_capture_thumbs{};
    /// "color_feedback=0": a draw that samples its own colour target reads it in place, which
    /// D3D12 leaves undefined, instead of from a snapshot (D3D12::SetColorFeedback).
    bool color_feedback{true};
    /// "wait_indexed_passes=0": Balanced leaves out full-screen passes drawn with an index buffer
    /// while their pipeline builds (D3D12::SetWaitIndexedPasses).
    bool wait_indexed_passes{true};
    /// "wait_recurrent_targets=1": the first draw to a new image of a target the game redraws all
    /// the time waits for its pipeline (D3D12::SetWaitRecurrentTargets).
    bool wait_recurrent_targets{};
    u32 material_capture_frame{}; // Opt-in deterministic homebrew diagnostic gate; zero in Series package.
    bool material_gpu_probe{};
    std::array<u64, 2> material_snapshot_ps{};
    std::array<u32, 2> material_snapshot_vertices{};
    /// Keep D3D12 block-compressed 2D arrays compressed instead of decoding them on the CPU.
    bool bc_arrays_native{};
    /// How ASTC reaches D3D12 ("astc="): BC3 for single textures and RGBA8 for arrays. "gpu" (the
    /// default since 0.2.59) performs both decode and BC3 encode on the GPU; "bc3" keeps the CPU
    /// reference path and "cpu" expands every image to RGBA8.
    enum class Astc { Bc3, Gpu, GpuRgba, Cpu } astc{Astc::Gpu};
    /// ASTC 2D arrays: 0 "astc_arrays=auto" (the default) keeps them BC and probes each new one,
    /// the shapes whose layers the Series reads from the wrong place (0.2.44, 0.4.0.13) become
    /// RGBA8; 1 "astc_arrays=rgba" makes all RGBA8 (four times the memory: one array of 121
    /// layers took 650 MiB and closed a game at the 5 GiB limit); 2 "astc_arrays=bc3" all BC,
    /// unprobed. Same values as VideoCommon::AstcArrayMode.
    int astc_arrays{};
    /// ASTC without alpha as BC1, half of BC3 ("astc_opaque=bc1", the default), or as BC3 like
    /// the rest ("astc_opaque=bc3").
    bool astc_opaque_bc3{};
    /// Big mipmapped ASTC textures without their top level, a quarter of their memory
    /// ("astc_mip0=drop", the default), or whole ("astc_mip0=keep").
    bool astc_drop_mip0{true};
    bool astc_verify{};
    bool stencil_blit_verify{};
    /// DXIL signing: 0 the validator, 1 own digest ("dxil_sign=hash"), 2 both ("dxil_sign=verify").
    int dxil_sign{};
    /// Keep signed DXIL across sessions, on by default ("dxil_cache=0" turns it off).
    bool dxil_cache{true};
    bool gpu_failure_probe{};
    bool gpu_removal_probe{};
    unsigned rom_storage_checks{}; // 1=record token, 2=restore after a process restart
    bool file_manager_gate{};
    bool network_import_gate{};
    bool log_export_gate{};
    bool astc_sync{};
    bool astc_fresh{};
    /// Played by hand ("play=1"): runs until the app is closed, without frame dumps or draw trace.
    bool play{};
    /// Every minute of play, the process heaps and the memory map ("memory_audit=1" turns it on):
    /// what the commit no owner accounts for is made of. Off by default: walking the heaps locks
    /// them and walking the address space holds up every page fault, about 90 ms in all. In a 131
    /// minute session of Breath of the Wild each of its 121 reports was a stutter, 137 of the 522
    /// of the session and 12 of its 41 seconds of pauses.
    bool memory_audit{};
    /// "memory_census=1": the same once in a session, when 700 MiB are left: the game stops for
    /// about half a second.
    bool memory_census{};
    bool pool_trim{true};
    bool host_trim{true};
    /// Permafrost: cold guest memory written to LocalState/jadyx/permafrost.bin when the app runs short
    /// ("guest_swap=0" turns it off, private DRAM backing only). Below guest_swap_watch_mib of headroom the
    /// guest's use of its memory is sampled. Below guest_swap_low_mib granules idle for
    /// guest_swap_idle_ms and then untouched on probation for guest_swap_probation_ms go to disk
    /// until guest_swap_high_mib is free again, guest_swap_batch_mib at a time (0: all at once);
    /// guest_swap_reserve_mib of commit is held for a demand commit that would fail. A read back
    /// pauses the guest threads while it commits and fills its pages (guest_swap_pause_fill=0:
    /// guest_swap_fill_pages pages at a time, unpaused); guest_swap_prefetch=0 leaves hot granules
    /// to the faults.
    bool guest_swap{true};
    u32 guest_swap_watch_mib{1536};
    u32 guest_swap_low_mib{1024};
    u32 guest_swap_high_mib{1280};
    u32 guest_swap_idle_ms{8000};
    u32 guest_swap_probation_ms{1500};
    u32 guest_swap_reserve_mib{32};
    u32 guest_swap_batch_mib{64};
    u32 guest_swap_fill_pages{4};
    bool guest_swap_prefetch{true};
    bool guest_swap_pause_fill{true};
    /// With the pause, the host threads that reach guest memory are paused too
    /// (guest_swap_pause_hosts=0: the guest threads only).
    bool guest_swap_pause_hosts{true};
    /// "guest_swap_pause_io=1": a read back's pause suspends the threads inside a game file read
    /// without waiting for them to stop (Common::Permafrost::Config::pause_skip_io).
    bool guest_swap_pause_skip_io{};
    /// "guest_swap_prefault=1": a texture or buffer upload reads what is swapped of its range
    /// back at once (Common::Permafrost::Prefault).
    bool guest_swap_prefault{};
    /// One owner for the free memory (jadyx/app/memory_coordinator.h, "memory_coordinator=0" turns
    /// it off): when Permafrost evicts what the guest reads straight back, the textures and the
    /// trims give way first and only then Permafrost's marks come down, never below
    /// memory_coordinator_floor_mib for its low mark.
    bool memory_coordinator{true};
    u32 memory_coordinator_floor_mib{512};
    /// The coordinator's guest stall marks, in ms of stall per second, and how long a stall must
    /// last before Permafrost's marks come down ("coordinator_stall_on_ms=", "..._off_ms=",
    /// "coordinator_grace_ms="). Unset: Jadyx::MemoryCoordinator::Config's (32, 8, 3000).
    std::optional<u32> coordinator_stall_on_ms;
    std::optional<u32> coordinator_stall_off_ms;
    std::optional<u32> coordinator_grace_ms;
    /// "coordinator_free_first=1": a stalled guest gets free memory before textures are dropped
    /// (MemoryCoordinator::Config::free_first).
    bool coordinator_free_first{};
    /// "texture_age_by_time=1": short of memory, how long an unused texture stays counts in time
    /// and not in frames once a game runs under 30 fps (D3D12::SetTextureAgeByTime).
    bool texture_age_by_time{};
    /// "texture_evict_by_need=1": short of memory, that time follows how much is missing
    /// (D3D12::SetTextureEvictByNeed).
    bool texture_evict_by_need{};
    /// "texture_idle_s=N" (30-3600, 0 off): clean textures nobody used for N seconds go before
    /// anything is short (D3D12::SetTextureIdleSeconds).
    u32 texture_idle_s{};
    /// "texture_save_idle_s=N" (3-600, 0 off): images the GPU wrote and nobody used for N seconds are
    /// saved to the guest's memory and dropped when memory is short (D3D12::SetTextureSaveIdleSeconds).
    u32 texture_save_idle_s{};
    /// "system_trim_free_mib=N" (0-640): free app memory at which the system empties the working
    /// set; the textures give way before it (D3D12::SetSystemTrimFreeMib).
    u32 system_trim_free_mib{};
    /// "provoking_by_index=1": flat inputs of the last vertex of each triangle through the order of
    /// the indices, instead of a generated geometry stage (D3D12::SetProvokingByIndex).
    bool provoking_by_index{};
    /// "pipeline_share=1": a draw whose pipeline would only repeat one that exists takes that one
    /// (D3D12::SetPipelineSharing).
    bool pipeline_share{};
    /// Diagnostics: "guest_code_refs=text,text": the game's instructions around each use of those
    /// strings go to the log when it loads (Loader::SetCodeReferences).
    std::string guest_code_refs;
    /// "texture_large_keep_s=N": textures of 8 MiB and more stay N seconds after their last use
    /// unless memory is critical (D3D12::SetLargeTextureKeep). 0: like any other.
    u32 texture_large_keep_s{};
    /// "gpu_hot_spots=N": N bursts of a second, spread over the heavy frames of the session, in
    /// which the GPU thread is sampled 1000 times a second; the stacks go to the log.
    u32 gpu_hot_spots{};
    /// "pad_sample_ms=N" (1-16, 0 the default): how often the game's pads are sampled for it
    /// (Service::HID::SetPadSamplePeriod).
    u32 pad_sample_ms{};
    /// "pad_log=1": the buttons and sticks the game gets go to the log (Jadyx::SetPadLog).
    bool pad_log{};
    /// "uniform_exact=1": constants next to bytes the GPU wrote are still streamed
    /// (VideoCore::SetExactUniformBuffers).
    bool uniform_exact{};
    /// "texture_view_users=1": an image that is deleted only touches what referred to it
    /// (VideoCommon::ViewUsers).
    bool texture_view_users{};
    /// "indirect_direct=1": indirect draws take their arguments from the guest's memory where they
    /// can (VideoCore::SetDirectIndirectDraws).
    bool indirect_direct{};
    /// "gpu_steps=N[,ms]": up to N single frames of the session, taken apart and only while a frame
    /// costs the GPU `ms` or more, are timed step by step on the GPU and go to the log
    /// (D3D12::SetGpuSteps). No other frame is touched.
    u32 gpu_steps{};
    u32 gpu_steps_ms{14};
    /// "core_hot_spots=N[,draws]": the same for the emulated cores and the GPU thread together, with
    /// the game's code behind each sample, past `draws` draws a frame. core_nudge goes on between them.
    u32 core_hot_spots{};
    u32 core_hot_spots_draws{1500};
    /// Guest memory through the host-mapped arena. Xbox uses a bounded hybrid section; "full" is
    /// diagnostic and falls back to hybrid if the complete mapping cannot be created.
    enum class Fastmem { Off, Auto, Hybrid, Full } fastmem{Fastmem::Off};
    u32 fastmem_hot_mib{384};
    /// "cpu_accuracy=accurate|auto|unsafe". Unsafe: reduced-error floating point cut the guest core's
    /// frame enough to stop most falls to 20 fps while the camera turns.
    Settings::CpuAccuracy cpu_accuracy{Settings::CpuAccuracy::Unsafe};
    /// GPU and DMA accuracy ("gpu_accuracy=low|high", "dma_accuracy=default|unsafe|safe"), for
    /// A/B runs of what the high level costs the GPU thread.
    Settings::GpuAccuracy gpu_accuracy{Settings::GpuAccuracy::High};
    /// A game's advanced graphics; there is no boot.cfg key.
    Settings::AnisotropyMode anisotropy{Settings::AnisotropyMode::Default};
    Settings::ConsoleMode console_mode{Settings::ConsoleMode::Docked};
    Settings::DmaAccuracy dma_accuracy{Settings::DmaAccuracy::Default};
    /// Legacy setting for backends with draw-skipping async shaders. D3D12 always preserves
    /// dependent draws, while preparing DXIL/PSOs on workers regardless of this setting.
    bool async_shaders{true};
    /// Buttons to press at given times ("input=25:L+R" lines).
    std::vector<InputStep> input_script;
    /// Pulse phase-2 gate ("pulse_cycles=", with tools/xbox/pulse_nro as boot.nro): capture,
    /// destroy and restore the homebrew this many times (pulse_gate.h). 0 runs normally.
    u32 pulse_cycles{};
    u32 pulse_seed{1}; ///< "pulse_seed=": the random delays between captures
    /// Pulse phase-1 gate ("pulse_store=1", pulse_store_gate.h): the Store in LocalState, with
    /// process terminations across restarts. Runs before the phase-2 gate when both are set.
    bool pulse_store{};
    /// Played from the library: Pulse sessions (pulse_sessions.h), when the player has them on.
    bool pulse_sessions{};
    /// Off after a failed resume, for the fresh boot that follows, or by "pulse_resume=0": the
    /// game boots fresh and the stored session is left as it was.
    bool pulse_resume{true};
    /// "airplane=1": the game sees no internet connection, as in the Switch's airplane mode.
    bool airplane_mode{};
};

/// A game's advanced graphics as its starting config. The session reads them while it sets up, before
/// the game's file is open, and boot.cfg, parsed after this, still wins.
void UseGameAdvancedGraphics(BootConfig& config, u64 program_id);

/// Applies install_path's boot.cfg, when there is one, to `config`. Some keys take effect right here
/// (the ones with no field in BootConfig). A line "@<title id> key=value" (the id in hex) applies
/// its key only when `program_id` is that game; written after the general keys, it wins.
void ParseBootConfigFile(const std::string& install_path, BootConfig& config, u64 program_id);

} // namespace Jadyx
