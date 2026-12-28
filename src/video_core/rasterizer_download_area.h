// SPDX-FileCopyrightText: Copyright 2023 yuzu Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <atomic>

#include "common/common_types.h"

namespace VideoCore {

struct RasterizerDownloadArea {
    VAddr start_address;
    VAddr end_address;
    bool preemtive;
    /// DownloadAreaEpoch() when the area was checked; a later epoch makes it stale.
    u64 epoch{~u64{}};
};

/// A game's "exact GPU reads": a CPU read waits for a GPU write not yet in guest memory, and a read
/// checks again after every fence. Off, the guest may read a preflushable range before its download
/// lands, but core 0 does not stop for the GPU's whole queue on each rewritten page.
inline std::atomic<bool> exact_gpu_reads{false};

inline bool ExactGpuReads() {
    return exact_gpu_reads.load(std::memory_order_relaxed);
}

inline void SetExactGpuReads(bool enabled) {
    exact_gpu_reads.store(enabled, std::memory_order_relaxed);
}

/// boot.cfg "guest_lock_first=1" (D3D12::GuestLockGate).
inline std::atomic<bool> guest_lock_first{false};

inline bool GuestLockFirst() {
    return guest_lock_first.load(std::memory_order_relaxed);
}

inline void SetGuestLockFirst(bool enabled) {
    guest_lock_first.store(enabled, std::memory_order_relaxed);
}

/// boot.cfg "guest_lock_spin_us=N" (D3D12::GuestLockGate): a guest core that finds a cache lock
/// taken tries it again for up to N microseconds before it blocks on it. 0 blocks at once.
inline std::atomic<u32> guest_lock_spin_us{0};

inline u32 GuestLockSpinUs() {
    return guest_lock_spin_us.load(std::memory_order_relaxed);
}

inline void SetGuestLockSpinUs(u32 microseconds) {
    guest_lock_spin_us.store(microseconds, std::memory_order_relaxed);
}

/// boot.cfg "uniform_exact=1": a draw's constants next to bytes the GPU wrote, but free of them, are
/// still streamed from guest memory instead of brought up to date in their buffer before the draw,
/// and what the commands write next to such bytes waits for the draw that reads it.
inline std::atomic<bool> exact_uniform_buffers{false};

inline bool ExactUniformBuffers() {
    return exact_uniform_buffers.load(std::memory_order_relaxed);
}

inline void SetExactUniformBuffers(bool enabled) {
    exact_uniform_buffers.store(enabled, std::memory_order_relaxed);
}

/// boot.cfg "indirect_direct=1": indirect draws take their arguments from the guest's memory where
/// they can, instead of from a record rebuilt for each (renderer_d3d12/d3d12_indirect_path.h).
inline std::atomic<bool> direct_indirect_draws{false};

inline bool DirectIndirectDraws() {
    return direct_indirect_draws.load(std::memory_order_relaxed);
}

inline void SetDirectIndirectDraws(bool enabled) {
    direct_indirect_draws.store(enabled, std::memory_order_relaxed);
}

/// boot.cfg "download_slices=1": the fence thread lands the GPU's buffer writes in guest memory
/// DOWNLOAD_SLICE_BYTES at a time and lets the cache locks go between slices. Each fence downloads
/// every buffer range the GPU wrote; Bayonetta 3 writes 10-15 MiB a frame while playing, and
/// landing it (a three-way merge with the CPU's writes) held both cache locks for several ms at a
/// time: the guest cores waited 1.2-1.5 s of every 7 s window for them when reading memory the GPU
/// writes, in the windows where the downloads ran at 600-1000 MiB/s and only there.
inline std::atomic<bool> download_slices{false};
inline constexpr u64 DOWNLOAD_SLICE_BYTES = 256 * 1024;

inline bool DownloadSlices() {
    return download_slices.load(std::memory_order_relaxed);
}

inline void SetDownloadSlices(bool enabled) {
    download_slices.store(enabled, std::memory_order_relaxed);
}

/// boot.cfg "buffer_downloads=read": each fence downloads only the GPU's buffer writes to pages the
/// guest CPU has read (the pages GetFlushArea marked preflushable), as yuzu's design intends, not
/// every buffer range the GPU wrote. Bayonetta 3 writes a 25 MiB pool every frame that the fence
/// thread landed in guest memory at 700-750 MiB/s, holding the cache locks a quarter of the time.
/// A write left on the GPU stays GPU-modified: a CPU read of it flushes it (and marks it read), a
/// CPU write over it drops those bytes from the GPU marks as before, and a buffer the collector
/// would delete is downloaded at the next fence first instead of at once.
inline std::atomic<bool> buffer_downloads_read{false};

inline bool BufferDownloadsRead() {
    return buffer_downloads_read.load(std::memory_order_relaxed);
}

inline void SetBufferDownloadsRead(bool enabled) {
    buffer_downloads_read.store(enabled, std::memory_order_relaxed);
}

/// boot.cfg "read_images_kept=1": an image the guest CPU has read (a luminance readback, a small
/// ring of them) is downloaded again after every GPU write to it, up to READ_IMAGE_KEPT_BYTES. The
/// first read of an image flushes it and marks it read; later reads find no flush to do and rely
/// on downloads queued when the image is bound as a render target, which other writes (blits,
/// compute, a render target bound once and drawn to every frame) never queue: the guest then read
/// the first frame's values for the whole session.
inline std::atomic<bool> read_images_kept{false};
/// boot.cfg "read_images_kept_kib=N": the largest image kept current (256 KiB unless set). Bayonetta 2
/// reads a ring of four 3.6 MiB depth images along with its 32x32 luminance ring.
inline std::atomic<u64> read_image_kept_bytes{256 * 1024};

inline u64 ReadImageKeptBytes() {
    return read_image_kept_bytes.load(std::memory_order_relaxed);
}

inline void SetReadImageKeptBytes(u64 bytes) {
    read_image_kept_bytes.store(bytes, std::memory_order_relaxed);
}

inline bool ReadImagesKept() {
    return read_images_kept.load(std::memory_order_relaxed);
}

inline void SetReadImagesKept(bool enabled) {
    read_images_kept.store(enabled, std::memory_order_relaxed);
}

/// boot.cfg "tiny_reads_exact=1": exact GPU reads for render targets of a few texels alone. A read
/// of one the CPU read before takes the last download that landed, without waiting for a newer one
/// on its way: right for an exposure read every frame, wrong for a value the guest draws once,
/// reads once and keeps. Breath of the Wild draws the colour of each type of water into one texel
/// and reads it two frames later; one frame of ours late, the water has another colour, or none,
/// for good. With this such a read waits for the download, until the guest has read the target for
/// long enough to show that it does so all the time (VideoCommon::RecurrentReads).
inline std::atomic<bool> tiny_reads_exact{false};
/// One texel of a linear target takes a 128 byte row. The exposures and light queries a game reads
/// every frame are larger and stay as they are: waiting for those would hold every frame.
inline constexpr u64 TINY_READ_BYTES = 256;
/// Up to this size, what lands goes to the log as numbers (VideoCommon::TinyReadbackLog).
inline constexpr u64 TINY_LOG_BYTES = 1024;

inline bool TinyReadsExact() {
    return tiny_reads_exact.load(std::memory_order_relaxed);
}

inline void SetTinyReadsExact(bool enabled) {
    tiny_reads_exact.store(enabled, std::memory_order_relaxed);
}

/// Advanced once a guest frame, and before every fence and syncpoint the GPU thread signals while
/// exact GPU reads are on. A CPU read that skips the flush check because an earlier read checked
/// the same area must not skip it once the guest can have learned of GPU work done after that
/// check.
inline std::atomic<u64> download_area_epoch{0};

inline u64 DownloadAreaEpoch() {
    return download_area_epoch.load(std::memory_order_acquire);
}

inline void AdvanceDownloadAreaEpoch() {
    download_area_epoch.fetch_add(1, std::memory_order_acq_rel);
}

} // namespace VideoCore
