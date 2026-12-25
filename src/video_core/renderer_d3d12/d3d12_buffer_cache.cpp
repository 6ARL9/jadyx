// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <atomic>
#include <bit>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "common/alignment.h"
#include "common/logging.h"
#include "common/thread.h"
#include "common/write_combined_copy.h"
#include "video_core/buffer_cache/buffer_cache.h"
#include "video_core/geometry_hunt.h"
#include "video_core/gpu_fast_paths.h"
#include "video_core/perf_counters.h"
#include "video_core/renderer_d3d12/d3d12_buffer_cache.h"
#include "video_core/renderer_d3d12/d3d12_vertex_realign.h"
#include "video_core/renderer_d3d12/d3d12_descriptor_heap.h"
#include "video_core/renderer_d3d12/d3d12_draw_metrics.h"
#include "video_core/renderer_d3d12/d3d12_index_rotation.h"
#include "video_core/renderer_d3d12/d3d12_resource_utils.h"
#include "video_core/renderer_d3d12/d3d12_scheduler.h"
#include "video_core/renderer_d3d12/d3d12_texture_cache.h"
#include "video_core/surface.h"

namespace D3D12 {
namespace {
std::atomic_bool uniform_upload_copy_enabled{};
std::atomic_bool uniform_reuse_enabled{};
std::atomic<u64> lost_vertex_slot_draws{};
// Buffer::Transition logs the first upload into a buffer between a work's bindings, and Copy the
// first one it returns to UAV. The GPU thread alone records bindings.
bool logged_upload_into_uav{};
bool logged_upload_left_uav{};
}
void SetUniformUploadCopy(bool enabled) {
    uniform_upload_copy_enabled.store(enabled, std::memory_order_relaxed);
}
void SetUniformReuse(bool enabled) {
    uniform_reuse_enabled.store(enabled, std::memory_order_relaxed);
}
namespace {
std::atomic_bool buffer_recycle_wide{false};
std::atomic_bool spare_buffers_enabled{false};
}
void SetBufferRecycle(bool enabled) {
    buffer_recycle_wide.store(enabled, std::memory_order_relaxed);
}
void SetSpareBuffers(bool enabled) {
    spare_buffers_enabled.store(enabled, std::memory_order_relaxed);
}
u64 LostVertexSlotDraws() noexcept {
    return lost_vertex_slot_draws.load(std::memory_order_relaxed);
}

u32 BufferCacheRuntime::CheckVertexSlots(u32 enabled) {
    const u32 missing = enabled & ~(applied_vertex_mask | pending_vertex_mask);
    if (missing == 0) [[likely]] {
        return 0;
    }
    const u64 count = lost_vertex_slot_draws.fetch_add(1, std::memory_order_relaxed) + 1;
    // Powers of two: the first ones and then a trickle, never a flood.
    if ((count & (count - 1)) == 0) {
        LOG_WARNING(Render,
                    "D3D12 glitch: draw #{} would run without vertex slots {:#x} (enabled {:#x}, "
                    "on list {:#x}, known {:#x}): its command list started inside the draw",
                    count, missing, enabled, applied_vertex_mask, known_vertex_mask);
    }
    return missing;
}

void BufferCacheRuntime::InvalidateGeometry() noexcept {
    applied_index.reset();
    applied_vertex_mask = 0;
}


void BufferCacheRuntime::ReadCheckpointBuffer(Buffer& buffer, u64 offset,
                                             std::span<u8> output) {
    constexpr u64 Limit = 1024 * 1024;
    if (output.empty() || output.size() > Limit || offset > buffer.SizeBytes() ||
        output.size() > buffer.SizeBytes() - offset) {
        throw std::invalid_argument("Pulse: invalid buffer readback range");
    }
    std::span<u8> mapped;
    // Operation-local allocation: unlike Request(), this never becomes a resident pool entry.
    auto readback = CreateMappedBuffer(device.Get(), output.size(), D3D12_HEAP_TYPE_READBACK,
                                       mapped);
    auto charge = std::make_shared<Common::MemoryCharge>(Common::MemoryAccount::StagingReadback,
                                                       Common::AlignUp<u64>(output.size(), 65536));
    // Retain before recording the first reference. If recording/Finish fails, the scheduler owns
    // the resource until its tick retires (or device teardown), rather than leaving a dangling
    // raw pointer in an unsubmitted command stream.
    scheduler.DeferRelease(readback, [charge] {});
    buffer.Transition(D3D12_RESOURCE_STATE_COPY_SOURCE);
    scheduler.CommandList()->CopyBufferRegion(readback.Get(), 0, buffer.Handle(), offset,
                                               output.size());
    scheduler.Finish();
    ThrowIfFailed(device.Get()->GetDeviceRemovedReason(), "Pulse buffer readback device");
    const D3D12_RANGE range{0, output.size()};
    void* data{};
    ThrowIfFailed(readback->Map(0, &range, &data), "Map Pulse buffer readback");
    std::memcpy(output.data(), data, output.size());
    const D3D12_RANGE written{0, 0};
    readback->Unmap(0, &written);
}

namespace {

using PrimitiveTopology = Tegra::Engines::Maxwell3D::Regs::PrimitiveTopology;
using IndexFormat = Tegra::Engines::Maxwell3D::Regs::IndexFormat;

/// Rewrites count vertices of an emulated topology as a list D3D12 can draw; vertex(i) gives the
/// vertex number of the i-th guest vertex. Same triangulation as the Vulkan backend's quad passes.
template <typename Vertex>
void AssembleTopology(PrimitiveTopology topology, u32 count, Vertex&& vertex,
                      std::vector<u32>& out) {
    out.clear();
    switch (topology) {
    case PrimitiveTopology::Quads:
        for (u32 quad = 0; quad + 4 <= count; quad += 4) {
            for (const u32 i : {0u, 1u, 2u, 0u, 2u, 3u}) {
                out.push_back(vertex(quad + i));
            }
        }
        break;
    case PrimitiveTopology::QuadStrip:
        for (u32 base = 0; base + 4 <= count; base += 2) {
            for (const u32 i : {0u, 3u, 1u, 0u, 2u, 3u}) {
                out.push_back(vertex(base + i));
            }
        }
        break;
    case PrimitiveTopology::TriangleFan:
    case PrimitiveTopology::Polygon:
        for (u32 i = 1; i + 1 < count; ++i) {
            out.push_back(vertex(0));
            out.push_back(vertex(i));
            out.push_back(vertex(i + 1));
        }
        break;
    case PrimitiveTopology::LineLoop:
        if (count < 2) {
            break;
        }
        for (u32 i = 0; i + 1 < count; ++i) {
            out.push_back(vertex(i));
            out.push_back(vertex(i + 1));
        }
        out.push_back(vertex(count - 1));
        out.push_back(vertex(0));
        break;
    default:
        for (u32 i = 0; i < count; ++i) {
            out.push_back(vertex(i));
        }
        break;
    }
}

u32 IndexSize(IndexFormat format) {
    switch (format) {
    case IndexFormat::UnsignedByte:
        return 1;
    case IndexFormat::UnsignedShort:
        return 2;
    case IndexFormat::UnsignedInt:
        return 4;
    }
    return 4;
}

/// Out-of-range fix: vertex numbers at or above limit would fetch zeros (a spike to the model
/// origin). In lists the whole primitive collapses onto one of its good vertices, so nothing is
/// rasterized; in strips the bad vertex restarts the strip (or repeats the previous good one).
void DropOutOfRange(PrimitiveTopology topology, std::vector<u32>& out, u32 limit, u32 cut,
                    bool has_cut) {
    u32 group = 0;
    switch (topology) {
    case PrimitiveTopology::Points:
        group = 1;
        break;
    case PrimitiveTopology::Lines:
    case PrimitiveTopology::LineLoop:
        group = 2;
        break;
    case PrimitiveTopology::Triangles:
    case PrimitiveTopology::Quads:
    case PrimitiveTopology::QuadStrip:
    case PrimitiveTopology::TriangleFan:
    case PrimitiveTopology::Polygon:
        group = 3;
        break;
    case PrimitiveTopology::LinesAdjacency:
        group = 4;
        break;
    case PrimitiveTopology::TrianglesAdjacency:
        group = 6;
        break;
    default:
        break;
    }
    if (group == 0) {
        u32 last_good = 0;
        for (u32& value : out) {
            if (has_cut && value == cut) {
                continue;
            }
            if (value >= limit) {
                value = has_cut ? cut : last_good;
            } else {
                last_good = value;
            }
        }
        return;
    }
    for (size_t first = 0; first + group <= out.size(); first += group) {
        bool bad = false;
        u32 good = 0;
        bool found = false;
        for (u32 i = 0; i < group; ++i) {
            const u32 value = out[first + i];
            if (value >= limit) {
                bad = true;
            } else if (!found) {
                good = value;
                found = true;
            }
        }
        if (bad) {
            std::fill_n(out.begin() + first, group, good);
        }
    }
}

} // Anonymous namespace

Buffer::Buffer(BufferCacheRuntime& runtime, VideoCommon::NullBufferParams params)
    : VideoCommon::BufferBase(params), runtime{&runtime}, scheduler{&runtime.scheduler},
      id{runtime.next_buffer_id++}, buffer{runtime.CreateDefaultBuffer(4)}, address{buffer ? buffer->GetGPUVirtualAddress() : 0},
      charge{Common::MemoryAccount::BufferCache, 4} {}

Buffer::Buffer(BufferCacheRuntime& runtime, VAddr cpu_addr, u64 size_bytes, bool)
    : VideoCommon::BufferBase(cpu_addr, size_bytes), runtime{&runtime},
      scheduler{&runtime.scheduler},
      id{runtime.next_buffer_id++},
      // Whole 256-byte blocks: a guest cbuf ending with the buffer still fits a CBV.
      buffer{runtime.CreateDefaultBuffer(
          Common::AlignUp(size_bytes, D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT))},
      address{buffer ? buffer->GetGPUVirtualAddress() : 0},
      charge{Common::MemoryAccount::BufferCache,
             Common::AlignUp(size_bytes, D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT)} {}

Buffer::~Buffer() {
    ReleaseBuffer();
}

void Buffer::ReleaseBuffer() {
    if (!scheduler || !buffer) {
        return;
    }
    if (runtime) {
        const u64 width = buffer->GetDesc().Width;
        runtime->RecycleBuffer(std::move(buffer), width);
    } else {
        scheduler->DeferRelease(std::move(buffer));
    }
}

Buffer& Buffer::operator=(Buffer&& other) noexcept {
    if (this != &other) {
        ReleaseBuffer();
        static_cast<VideoCommon::BufferBase&>(*this) = std::move(other);
        runtime = other.runtime;
        scheduler = other.scheduler;
        id = other.id;
        generation = other.generation;
        writes = other.writes;
        pending_begin = 0;
        pending_end = 0;
        buffer = std::move(other.buffer);
        address = std::exchange(other.address, 0);
        state = other.state;
        state_tick = other.state_tick;
        uav_work = other.uav_work;
        read_work = other.read_work;
        charge = std::move(other.charge);
    }
    return *this;
}

D3D12_RESOURCE_STATES Buffer::CurrentState() const noexcept {
    return scheduler && state_tick == scheduler->CurrentTick() ? state
                                                               : D3D12_RESOURCE_STATE_COMMON;
}

void Buffer::Transition(D3D12_RESOURCE_STATES next, bool mark_written) {
    if (!scheduler || !buffer) {
        return;
    }
    if (mark_written && (next == D3D12_RESOURCE_STATE_UNORDERED_ACCESS ||
                         next == D3D12_RESOURCE_STATE_COPY_DEST ||
                         next == D3D12_RESOURCE_STATE_STREAM_OUT)) {
        ++generation;
        writes[generation % NUM_WRITES] = pending_end != 0
            ? Write{generation, pending_begin, pending_end}
            : Write{generation, 0, ~0ULL};
    }
    pending_end = 0;
    const u64 tick = scheduler->CurrentTick();
    const D3D12_RESOURCE_STATES current = state_tick == tick ? state : D3D12_RESOURCE_STATE_COMMON;
    const u64 work = scheduler->Work();
    if (work != 0 && uav_work == work && next == D3D12_RESOURCE_STATE_GENERIC_READ) {
        // Another binding of this draw or dispatch writes it: it stays a UAV (Scheduler::BeginWork),
        // and its UAV barrier is in. AMD hardware, the Series included, reads buffers in any state.
        if (current == D3D12_RESOURCE_STATE_UNORDERED_ACCESS) {
            return;
        }
        // A later binding's upload (SynchronizeBuffer) took it out of UAV to COPY_DEST. Left in a
        // read state, the work's writes were lost from its state, and the next reader got no
        // barrier: it read the buffer while the dispatch still wrote it (geometry flickering as
        // the camera turned). Keep this when optimizing transitions: skipping it, or letting the
        // last binding's read state win, brings that flicker back. It costs one transition only
        // in this case.
        if (!logged_upload_into_uav) {
            LOG_INFO(Render, "D3D12: a buffer a work writes took an upload between its bindings");
            logged_upload_into_uav = true;
        }
        next = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    } else if (work != 0 && uav_work == work &&
               current == D3D12_RESOURCE_STATE_UNORDERED_ACCESS &&
               next == D3D12_RESOURCE_STATE_UNORDERED_ACCESS) {
        return;
    }
    // A read binding of this draw or dispatch took it out of a previous one's UAV and a later
    // binding writes it: those writes then reach this work only through a transition to a read
    // state and back, which nets out to UAV to UAV (see ForEachImageTransition). The cache binds
    // uniform and storage buffers in a fixed order, so the back transition gets a UAV barrier.
    const bool back_to_uav = work != 0 && read_work == work &&
                             next == D3D12_RESOURCE_STATE_UNORDERED_ACCESS &&
                             current != D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    if (work != 0 && current == D3D12_RESOURCE_STATE_UNORDERED_ACCESS &&
        next != D3D12_RESOURCE_STATE_UNORDERED_ACCESS) {
        read_work = work;
    }
    if (next == D3D12_RESOURCE_STATE_UNORDERED_ACCESS && work != 0) {
        uav_work = work;
    }
    CommandStream* const cmd = scheduler->CommandList();
    if (current == next) {
        if (next == D3D12_RESOURCE_STATE_UNORDERED_ACCESS) {
            // Orders the previous draw's or dispatch's writes before this one.
            const D3D12_RESOURCE_BARRIER barrier = UavBarrier(buffer.Get());
            cmd->ResourceBarrier(1, &barrier);
        } else if (next == D3D12_RESOURCE_STATE_COPY_DEST) {
            // Copies into one resource are unordered without a barrier between them, and the
            // Series runs them in parallel: CreateBuffer's zero fill landed over the data
            // JoinOverlap copies in. A round trip through COMMON waits for the earlier copy.
            const D3D12_RESOURCE_BARRIER barriers[2]{
                TransitionBarrier(buffer.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
                                  D3D12_RESOURCE_STATE_COMMON),
                TransitionBarrier(buffer.Get(), D3D12_RESOURCE_STATE_COMMON,
                                  D3D12_RESOURCE_STATE_COPY_DEST),
            };
            cmd->ResourceBarrier(2, barriers);
        }
    } else {
        TransitionResource(cmd, buffer.Get(), current, next);
        if (back_to_uav) {
            const D3D12_RESOURCE_BARRIER barrier = UavBarrier(buffer.Get());
            cmd->ResourceBarrier(1, &barrier);
        }
    }
    state = next;
    state_tick = tick;
}

namespace {
/// Spare classes in 64 KiB pages (cache buffers are whole pages): at most a third larger than a
/// request, up to 4 MiB.
constexpr std::array<u64, 16> SPARE_CLASS_PAGES{1, 2, 3, 4, 5, 6, 8, 10, 12, 16, 20, 24, 32, 40,
                                                48, 64};
constexpr size_t SPARE_CLASSES = SPARE_CLASS_PAGES.size();
constexpr u64 SPARE_PAGE = 64ULL * 1024;
constexpr u64 SPARE_BUDGET = 32ULL * 1024 * 1024;
/// Before any room load asked: this many of each class up to 256 KiB.
constexpr u32 SPARE_SEED = 8;
constexpr size_t SPARE_SEEDED_CLASSES = 4;
/// Demand is summed over windows of this many frames (a room load takes a few).
constexpr u64 SPARE_WINDOW = 30;

constexpr u64 SpareBytes(size_t index) {
    return SPARE_CLASS_PAGES[index] * SPARE_PAGE;
}

size_t SpareClass(u64 size) {
    for (size_t i = 0; i < SPARE_CLASSES; ++i) {
        if (SpareBytes(i) >= size) {
            return i;
        }
    }
    return SPARE_CLASSES;
}
} // namespace

struct BufferCacheRuntime::SpareBuffers {
    explicit SpareBuffers(BufferHeapPool& heaps_) : heaps{heaps_} {
        for (size_t i = 0; i < SPARE_SEEDED_CLASSES; ++i) {
            target[i] = SPARE_SEED;
        }
        thread = std::jthread{[this](std::stop_token stop) { Run(stop); }};
        Request();
    }

    ~SpareBuffers() {
        thread.request_stop();
        thread.join();
    }

    /// GPU thread: a request the recycled buffers did not serve, served or not.
    void Demand(u64 size) {
        const size_t index = SpareClass(size);
        if (index != SPARE_CLASSES) {
            ++window_demand[index];
        }
    }

    /// GPU thread: a spare of the request's class, or null.
    ComPtr<ID3D12Resource> Take(u64 size) {
        const size_t index = SpareClass(size);
        if (index == SPARE_CLASSES) {
            return {};
        }
        ComPtr<ID3D12Resource> buffer;
        {
            std::scoped_lock lock{mutex};
            if (!stock[index].empty()) {
                buffer = std::move(stock[index].back());
                stock[index].pop_back();
            }
        }
        if (buffer) {
            ++taken;
            Request();
        } else {
            ++missed;
        }
        return buffer;
    }

    /// GPU thread: lets go of the stock in the heap being emptied (never used by the GPU).
    void LeaveDrainingHeap() {
        std::vector<ComPtr<ID3D12Resource>> out;
        {
            std::scoped_lock lock{mutex};
            for (auto& buffers : stock) {
                for (size_t i = 0; i < buffers.size();) {
                    if (!heaps.InDrainingHeap(buffers[i].Get())) {
                        ++i;
                        continue;
                    }
                    out.push_back(std::move(buffers[i]));
                    buffers[i] = std::move(buffers.back());
                    buffers.pop_back();
                }
            }
        }
    }

    /// GPU thread, once a frame: targets from the peak demand of a window, within the budget.
    void TickFrame() {
        if (++frame % SPARE_WINDOW != 0) {
            return;
        }
        if (frame % (SPARE_WINDOW * 120) == 0) {
            // A quarter less a minute: a part of the game that asks for less frees its stock.
            for (u32& value : peak) {
                value -= value / 4;
            }
        }
        std::array<u32, SPARE_CLASSES> wanted{};
        u64 bytes = 0;
        for (size_t i = 0; i < SPARE_CLASSES; ++i) {
            peak[i] = (std::max)(peak[i], window_demand[i]);
            window_demand[i] = 0;
            wanted[i] = (std::max)(peak[i], i < SPARE_SEEDED_CLASSES ? SPARE_SEED : 0U);
            bytes += wanted[i] * SpareBytes(i);
        }
        if (bytes > SPARE_BUDGET) {
            for (u32& value : wanted) {
                value = static_cast<u32>(value * SPARE_BUDGET / bytes);
            }
        }
        std::vector<ComPtr<ID3D12Resource>> extra;
        bool short_of = false;
        {
            std::scoped_lock lock{mutex};
            target = wanted;
            for (size_t i = 0; i < SPARE_CLASSES; ++i) {
                while (stock[i].size() > target[i]) {
                    extra.push_back(std::move(stock[i].back()));
                    stock[i].pop_back();
                }
                short_of = short_of || stock[i].size() < target[i];
            }
        }
        // Never used by the GPU: released here.
        extra.clear();
        if (short_of) {
            Request();
        }
    }

    std::string Report() {
        std::scoped_lock lock{mutex};
        size_t count = 0;
        u64 bytes = 0;
        for (size_t i = 0; i < SPARE_CLASSES; ++i) {
            count += stock[i].size();
            bytes += stock[i].size() * SpareBytes(i);
        }
        std::string text = fmt::format("spare buffers: {} taken, {} not in stock, {} made, {} "
                                       "refused, stock {} ({} KiB)",
                                       taken, missed, made, refused, count, bytes / 1024);
        taken = missed = made = refused = 0;
        return text;
    }

private:
    void Request() {
        {
            std::scoped_lock lock{mutex};
            wanted_work = true;
        }
        wake.notify_one();
    }

    void Run(std::stop_token stop) {
        Common::SetCurrentThreadName("D3D12SpareBuffers");
        Common::SetCurrentThreadPriority(Common::ThreadPriority::Low);
        while (true) {
            {
                std::unique_lock lock{mutex};
                if (!wake.wait(lock, stop, [this] { return wanted_work; })) {
                    return;
                }
                wanted_work = false;
            }
            // The class furthest below its target first, one buffer at a time.
            while (!stop.stop_requested()) {
                size_t index = SPARE_CLASSES;
                {
                    std::scoped_lock lock{mutex};
                    u32 deficit = 0;
                    for (size_t i = 0; i < SPARE_CLASSES; ++i) {
                        const u32 have = static_cast<u32>(stock[i].size());
                        if (have < target[i] && target[i] - have > deficit) {
                            deficit = target[i] - have;
                            index = i;
                        }
                    }
                }
                if (index == SPARE_CLASSES) {
                    break;
                }
                ComPtr<ID3D12Resource> buffer = heaps.Create(SpareBytes(index));
                std::scoped_lock lock{mutex};
                if (!buffer) {
                    // Short of memory or the pool is off: until the next request.
                    ++refused;
                    break;
                }
                stock[index].push_back(std::move(buffer));
                ++made;
            }
        }
    }

    BufferHeapPool& heaps;
    // GPU thread.
    std::array<u32, SPARE_CLASSES> window_demand{};
    std::array<u32, SPARE_CLASSES> peak{};
    u64 frame{};
    // Under mutex (taken and missed: GPU thread, read by Report on it too).
    std::mutex mutex;
    std::condition_variable_any wake;
    bool wanted_work{};
    std::array<std::vector<ComPtr<ID3D12Resource>>, SPARE_CLASSES> stock;
    std::array<u32, SPARE_CLASSES> target{};
    u64 taken{};
    u64 missed{};
    u64 made{};
    u64 refused{};
    std::jthread thread; ///< last: stopped before the members it uses
};

BufferCacheRuntime::BufferCacheRuntime(const Device& device_, Scheduler& scheduler_,
                                       StagingBufferPool& staging_,
                                       TransferBufferPool& transfer_buffers_,
                                       Tegra::MaxwellDeviceMemoryManager& device_memory_)
    : device{device_}, scheduler{scheduler_}, staging{staging_},
      transfer_buffers{transfer_buffers_}, device_memory{device_memory_}, buffer_heaps{device_},
      uniform_upload_copy{uniform_upload_copy_enabled.load(std::memory_order_relaxed)},
      uniform_reuse{uniform_reuse_enabled.load(std::memory_order_relaxed)} {
    if (spare_buffers_enabled.load(std::memory_order_relaxed)) {
        spare_buffers = std::make_unique<SpareBuffers>(buffer_heaps);
    }
    LOG_INFO(Render, "D3D12: buffer cache runtime ready (short uniform upload copy {}, uniform "
                     "reuse {}, spare buffers {})",
             uniform_upload_copy ? "on" : "off", uniform_reuse ? "on" : "off",
             spare_buffers ? "on" : "off");

}

namespace {
/// Recycled buffers are not charged to any cache, so the pool stays small.
constexpr u64 MAX_RECYCLED_SIZE = 4ULL * 1024 * 1024;
constexpr u64 MAX_RECYCLED_BYTES = 24ULL * 1024 * 1024;
constexpr u64 RECYCLED_FRAMES = 30;
} // namespace

BufferCacheRuntime::~BufferCacheRuntime() {
    spare_buffers.reset();
    for (RecycledBuffer& entry : recycled) {
        scheduler.DeferRelease(std::move(entry.resource));
    }
}

void BufferCacheRuntime::RecycleBuffer(ComPtr<ID3D12Resource> resource, u64 size) {
    const u64 budget = buffer_recycle_wide.load(std::memory_order_relaxed) ? 64ULL << 20
                                                                            : MAX_RECYCLED_BYTES;
    if (!VideoCore::FastPaths::Enabled() || size > MAX_RECYCLED_SIZE ||
        recycled_bytes + size > budget ||
        (buffer_heaps.Draining() && buffer_heaps.InDrainingHeap(resource.Get()))) {
        scheduler.DeferRelease(std::move(resource));
        return;
    }
    recycled_bytes += size;
    recycled.push_back({.resource = std::move(resource), .size = size,
                        .tick = scheduler.CurrentTick(), .frame = recycle_frame});
}

ComPtr<ID3D12Resource> BufferCacheRuntime::CreateDefaultBuffer(u64 size) {
    if (!recycled.empty()) {
        const u64 tick = scheduler.CurrentTick();
        // The exact size, or with SetBufferRecycle the smallest that is at most a quarter (at
        // least 64 KiB) larger: views and copies take their sizes from the cache, not the width.
        const u64 slack = buffer_recycle_wide.load(std::memory_order_relaxed)
                              ? (std::max)(size / 4, u64{64} * 1024)
                              : 0;
        size_t best = recycled.size();
        for (size_t i = 0; i < recycled.size(); ++i) {
            const RecycledBuffer& entry = recycled[i];
            if (entry.size < size || entry.size > size + slack || entry.tick >= tick) {
                continue;
            }
            if (best == recycled.size() || entry.size < recycled[best].size) {
                best = i;
                if (entry.size == size) {
                    break;
                }
            }
        }
        if (best != recycled.size()) {
            RecycledBuffer& entry = recycled[best];
            ComPtr<ID3D12Resource> reused = std::move(entry.resource);
            recycled_bytes -= entry.size;
            entry = std::move(recycled.back());
            recycled.pop_back();
            ++recycle_hits;
            return reused;
        }
        ++recycle_misses;
    }
    if (spare_buffers) {
        spare_buffers->Demand(size);
        if (ComPtr<ID3D12Resource> spare = spare_buffers->Take(size)) {
            return spare;
        }
    }
    using VideoCore::Perf::Counter;
    const auto create_begin = std::chrono::steady_clock::now();
    // A range of a heap made earlier: committing each buffer took about 0.3 ms, 100 to 170 of
    // them in one frame at Metroid Prime Remastered's room transitions. The committed fallback
    // counts its own faults (CreateCommittedBuffer).
    ComPtr<ID3D12Resource> placed;
    {
        const VideoCore::Perf::ScopedFaults create_faults{Counter::ResourceCreateFaults};
        placed = buffer_heaps.Create(size);
    }
    if (placed) {
        const u64 elapsed = VideoCore::Perf::ElapsedUs(create_begin);
        VideoCore::Perf::Add(Counter::ResourceCreateUs, elapsed);
        VideoCore::Perf::Add(Counter::ResourcesCreated, 1);
        VideoCore::Perf::Add(Counter::BufferCacheCreateUs, elapsed);
        VideoCore::Perf::Add(Counter::BufferCacheCreates, 1);
        VideoCore::Perf::Add(Counter::BufferCachePlaced, 1);
        return placed;
    }
    // Storage buffers and image buffers are UAVs.
    HRESULT hr = S_OK;
    const auto create = [&] {
        return CreateCommittedBuffer(device.Get(), size, D3D12_HEAP_TYPE_DEFAULT,
                                     D3D12_RESOURCE_STATE_COMMON,
                                     D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                                     "CreateCommittedResource (buffer cache)", &hr);
    };
    ComPtr<ID3D12Resource> buffer = create();
    if (!buffer && hr == E_OUTOFMEMORY &&
        transfer_buffers.ReclaimAfterOutOfMemory(size, "cached buffer")) {
        buffer = create();
        if (buffer) {
            LOG_INFO(Render, "D3D12: cached buffer created after reclaiming");
        }
    }
    if (!buffer) {
        ThrowIfFailed(hr, "CreateCommittedResource (buffer cache)");
    }
    VideoCore::Perf::Add(Counter::BufferCacheCreateUs, VideoCore::Perf::ElapsedUs(create_begin));
    VideoCore::Perf::Add(Counter::BufferCacheCreates, 1);
    return buffer;
}

void BufferCacheRuntime::TickFrame(Common::SlotVector<Buffer>&) noexcept {
    ++recycle_frame;
    buffer_heaps.TickFrame();
    if (spare_buffers) {
        spare_buffers->TickFrame();
    }
    const bool draining = buffer_heaps.Draining();
    if (draining && spare_buffers) {
        spare_buffers->LeaveDrainingHeap();
    }
    const u64 keep_frames =
        buffer_recycle_wide.load(std::memory_order_relaxed) ? 600 : RECYCLED_FRAMES;
    for (size_t i = 0; i < recycled.size();) {
        if (recycle_frame - recycled[i].frame < keep_frames &&
            !(draining && buffer_heaps.InDrainingHeap(recycled[i].resource.Get()))) {
            ++i;
            continue;
        }
        recycled_bytes -= recycled[i].size;
        scheduler.DeferRelease(std::move(recycled[i].resource));
        recycled[i] = std::move(recycled.back());
        recycled.pop_back();
    }
    if (recycle_frame % 1800 == 0 && recycle_hits + recycle_misses != 0) {
        LOG_INFO(Render, "D3D12: recycled cache buffers: {} reused, {} not found, {} kept ({} KiB); "
                 "{}{}{}", recycle_hits, recycle_misses, recycled.size(), recycled_bytes / 1024,
                 buffer_heaps.Report(), spare_buffers ? "; " : "",
                 spare_buffers ? spare_buffers->Report() : std::string{});
        recycle_hits = 0;
        recycle_misses = 0;
    }
}
bool BufferCacheRuntime::MovesBuffers() const {
    return buffer_heaps.Draining();
}
bool BufferCacheRuntime::MustMove(const Buffer& buffer) const {
    return buffer_heaps.InDrainingHeap(buffer.Handle());
}
bool BufferCacheRuntime::RoomToMove(u64 size) const {
    return buffer_heaps.RoomToMove(
        Common::AlignUp(size, D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT));
}
void BufferCacheRuntime::StopMoving() {
    buffer_heaps.StopDraining();
}
void BufferCacheRuntime::Finish() { scheduler.Finish(); }
u64 BufferCacheRuntime::CurrentTick() { return scheduler.CurrentTick(); }
bool BufferCacheRuntime::IsFree(u64 tick) { return scheduler.IsFree(tick); }
void BufferCacheRuntime::Wait(u64 tick) { scheduler.Wait(tick); }
u64 BufferCacheRuntime::GetDeviceLocalMemory() const {
    const u64 budget = device.CacheMemoryBudget();
    return budget != 0 ? budget : 4ULL * 1024 * 1024 * 1024;
}
u64 BufferCacheRuntime::GetDeviceMemoryUsage() const {
    return device.CacheMemoryUsage();
}
StagingBufferRef BufferCacheRuntime::UploadStagingBuffer(size_t size) { return staging.Request(size, MemoryUsage::Upload); }
StagingBufferRef BufferCacheRuntime::DownloadStagingBuffer(size_t size, bool deferred) { return staging.Request(size, MemoryUsage::Download, deferred); }
void BufferCacheRuntime::FreeDeferredStagingBuffer(StagingBufferRef& ref) { staging.FreeDeferred(ref); }

namespace {
/// A copy past either resource is dropped by command validation; this names the cache buffers
/// behind it (guest address, size the cache believes, resource width), first 32 only.
void ReportCopyOutOfRange(const Buffer* dst, ID3D12Resource* dst_raw, const Buffer* src,
                          ID3D12Resource* src_raw, const VideoCommon::BufferCopy& copy) {
    if (!dst_raw || !src_raw) {
        return;
    }
    const u64 dst_width = dst_raw->GetDesc().Width;
    const u64 src_width = src_raw->GetDesc().Width;
    if (copy.dst_offset + copy.size <= dst_width && copy.src_offset + copy.size <= src_width) {
        return;
    }
    static std::atomic<u32> reported{};
    if (reported.fetch_add(1, std::memory_order_relaxed) >= 32) {
        return;
    }
    const auto describe = [](const Buffer* buffer, u64 width) {
        if (!buffer) {
            return fmt::format("raw width {}", width);
        }
        return fmt::format("buffer id {} gva {:#x} cache size {} width {}", buffer->Id(),
                           buffer->CpuAddr(), buffer->SizeBytes(), width);
    };
    LOG_ERROR(Render,
              "D3D12: buffer copy out of range: {} bytes, src offset {} ({}), dst offset {} ({})",
              copy.size, copy.src_offset, describe(src, src_width), copy.dst_offset,
              describe(dst, dst_width));
}
} // namespace

void BufferCacheRuntime::Copy(Buffer* dst, ID3D12Resource* dst_raw, Buffer* src,
                              ID3D12Resource* src_raw,
                              std::span<const VideoCommon::BufferCopy> copies) {
    auto* cmd = scheduler.CommandList();
    if (dst_raw == src_raw) {
        // A buffer cannot be COPY_SOURCE and COPY_DEST at once: bounce through a scratch buffer.
        u64 scratch_size = 0;
        for (const auto& copy : copies) {
            scratch_size += copy.size;
        }
        if (scratch_size == 0) {
            return;
        }
        // In COMMON, new or reused: the copy below promotes it to COPY_DEST.
        ComPtr<ID3D12Resource> scratch = transfer_buffers.Acquire(scratch_size, false, "buffer copy");
        std::vector<VideoCommon::BufferCopy> to_scratch;
        std::vector<VideoCommon::BufferCopy> from_scratch;
        u64 offset = 0;
        for (const auto& copy : copies) {
            to_scratch.push_back({.src_offset = copy.src_offset, .dst_offset = offset,
                                  .size = copy.size});
            from_scratch.push_back({.src_offset = offset, .dst_offset = copy.dst_offset,
                                    .size = copy.size});
            offset += copy.size;
        }
        Copy(nullptr, scratch.Get(), src, src_raw, to_scratch);
        const D3D12_RESOURCE_BARRIER to_source{
            .Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION,
            .Transition = {.pResource = scratch.Get(),
                           .Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                           .StateBefore = D3D12_RESOURCE_STATE_COPY_DEST,
                           .StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE}};
        cmd->ResourceBarrier(1, &to_source);
        Copy(dst, dst_raw, nullptr, scratch.Get(), from_scratch);
        transfer_buffers.Release(std::move(scratch));
        return;
    }
    // Cache buffers are tracked (Buffer::Transition). Raw resources are staging memory, whose
    // state never changes, or the scratch buffer above, promoted from COMMON.
    const bool restore_read = dst && dst->State() == D3D12_RESOURCE_STATE_GENERIC_READ;
    // An upload between the bindings of a work that writes the buffer. Left in COPY_DEST, the
    // work's writes raced the copy, and the next reader's transition out of COPY_DEST waited for
    // the copy alone, not for the work (the buffer side of Image::Transition's left_uav_in_work).
    // Buffer::Transition's own case only covers a later read binding of the same work.
    const bool restore_uav = dst && dst->State() == D3D12_RESOURCE_STATE_UNORDERED_ACCESS &&
                             dst->WrittenByWork(scheduler.Work());
    if (dst) {
        u64 begin = ~0ULL;
        u64 end = 0;
        for (const auto& copy : copies) {
            if (copy.size != 0) {
                begin = (std::min<u64>)(begin, copy.dst_offset);
                end = (std::max<u64>)(end, copy.dst_offset + copy.size);
            }
        }
        if (end != 0) dst->ExpectWrite(begin, end);
        dst->Transition(D3D12_RESOURCE_STATE_COPY_DEST);
    }
    if (src) src->Transition(D3D12_RESOURCE_STATE_GENERIC_READ);
    for (const auto& copy : copies) {
        ReportCopyOutOfRange(dst, dst_raw, src, src_raw, copy);
        if (VideoCommon::FullCapture::Active()) VideoCommon::FullCapture::Event("buffer_copy",
            fmt::format("{{\"src_address\":{},\"dst_address\":{},\"src_offset\":{},\"dst_offset\":{},\"size\":{}}}",
                src ? src->CpuAddr() : 0, dst ? dst->CpuAddr() : 0,
                copy.src_offset, copy.dst_offset, copy.size));
        cmd->CopyBufferRegion(dst_raw, copy.dst_offset, src_raw, copy.src_offset, copy.size);
    }
    // An upload can touch a vertex/index buffer whose IA binding is still cached. Restore its
    // readable state: the generic cache may skip rebinding an unchanged guest vertex stream.
    if (restore_read) dst->Transition(D3D12_RESOURCE_STATE_GENERIC_READ);
    // Back to UAV with a UAV barrier (Buffer::Transition's back_to_uav): the work runs after the
    // copy. Keep this when optimizing transitions; it costs one transition only in this case.
    if (restore_uav) {
        if (!logged_upload_left_uav) {
            LOG_INFO(Render, "D3D12: a buffer a work writes went back to UAV after an upload");
            logged_upload_left_uav = true;
        }
        dst->Transition(D3D12_RESOURCE_STATE_UNORDERED_ACCESS, false);
    }
}
void BufferCacheRuntime::CopyBuffer(Buffer& dst, Buffer& src, std::span<const VideoCommon::BufferCopy> copies, bool, bool) { Copy(&dst, dst.Handle(), &src, src.Handle(), copies); }
void BufferCacheRuntime::CopyBuffer(Buffer& dst, ID3D12Resource* src, std::span<const VideoCommon::BufferCopy> copies, bool, bool) { Copy(&dst, dst.Handle(), nullptr, src, copies); }
void BufferCacheRuntime::CopyBuffer(ID3D12Resource* dst, Buffer& src, std::span<const VideoCommon::BufferCopy> copies, bool, bool) { Copy(nullptr, dst, &src, src.Handle(), copies); }

void BufferCacheRuntime::ClearBuffer(Buffer& dst, u32 offset, size_t size, u32 value) {
    auto upload = staging.Request(size, MemoryUsage::Upload);
    // Zero, the usual value, in one memset; others word by word, then the partial last word.
    const size_t words = size / sizeof(value);
    u8* const data = upload.mapped_span.data();
    if (value == 0) {
        std::memset(data, 0, size);
    } else {
        for (size_t word = 0; word < words; ++word) {
            std::memcpy(data + word * sizeof(value), &value, sizeof(value));
        }
        std::memcpy(data + words * sizeof(value), &value, size - words * sizeof(value));
    }
    const VideoCommon::BufferCopy copy{.src_offset = upload.offset, .dst_offset = offset, .size = size};
    CopyBuffer(dst, upload.buffer, {&copy, 1}, true);
}

bool BufferCacheRuntime::IsEmulatedTopology(PrimitiveTopology topology) noexcept {
    switch (topology) {
    case PrimitiveTopology::Quads:
    case PrimitiveTopology::QuadStrip:
    case PrimitiveTopology::TriangleFan:
    case PrimitiveTopology::Polygon:
    case PrimitiveTopology::LineLoop:
        return true;
    default:
        return false;
    }
}

void BufferCacheRuntime::BindIndexBuffer(PrimitiveTopology topology, IndexFormat format,
                                         u32 first, u32 num_indices, Buffer& buffer, u32 offset,
                                         u32 size) {
    rewritten_count.reset();
    if (trace_buffers) {
        const bool rewritten = IsEmulatedTopology(topology) || format == IndexFormat::UnsignedByte ||
                               NeedsRestartRewrite(format) || last_vertex_first;
        trace_buffers->push_back({.kind = rewritten ? TracedBuffer::Kind::RewrittenIndex
                                                    : TracedBuffer::Kind::Index,
                                  .buffer = &buffer, .offset = offset, .size = size,
                                  .stride = IndexSize(format),
                                  .device_addr = buffer.CpuAddr() + offset});
    }
    const u32 index_size = IndexSize(format);
    const u64 byte_offset = offset + static_cast<u64>(first) * index_size;
    const u32 index_limit = CheckIndexRange(topology, buffer, byte_offset, num_indices, index_size);
    if (index_limit == 0 && !IsEmulatedTopology(topology) && format != IndexFormat::UnsignedByte &&
        !NeedsRestartRewrite(format) && !last_vertex_first) {
        buffer.Transition(D3D12_RESOURCE_STATE_GENERIC_READ);
        pending_index = D3D12_INDEX_BUFFER_VIEW{
            .BufferLocation = buffer.Address() + offset,
            .SizeInBytes = size,
            .Format = format == IndexFormat::UnsignedShort ? DXGI_FORMAT_R16_UINT
                                                           : DXGI_FORMAT_R32_UINT,
        };
        return;
    }
    // D3D12 has neither these topologies nor 8-bit indices nor restart values other than all ones:
    // rewrite the guest's indices on the
    // CPU from guest memory (the Vulkan backend uses compute passes instead), remembering the
    // rewrite: most draws repeat every frame with the same indices.
    if (!logged_rewrite) {
        LOG_INFO(Render, "D3D12: rewriting indexed draws on the CPU (topology {}, format {})",
                 static_cast<u32>(topology), static_cast<u32>(format));
        logged_rewrite = true;
    }
    const IndexRewriteCache::Key key{.buffer_id = buffer.Id(), .offset = byte_offset,
                                     .count = num_indices, .format = static_cast<u8>(index_size),
                                     .topology = RewriteTopology(topology),
                                     .restart = index_restart.value_or(0),
                                     .has_restart = index_restart.has_value(),
                                     .index_limit = index_limit};
    IndexRewriteCache::Entry* entry = rewrite_cache.Find(key);
    // The inline buffer's generation says nothing: each draw brings its own indices.
    const bool is_inline = !inline_indices.empty();
    if (entry && !is_inline && entry->generation == buffer.Generation()) {
        VideoCore::Perf::Add(VideoCore::Perf::Counter::IndexRewriteReuses, 1);
        BindRewrittenIndices(*entry);
        return;
    }
    const auto start = std::chrono::steady_clock::now();
    guest_indices.resize(static_cast<size_t>(num_indices) * index_size);
    if (is_inline) {
        const size_t available =
            byte_offset < inline_indices.size() ? inline_indices.size() - byte_offset : 0;
        const size_t bytes = std::min(available, guest_indices.size());
        if (bytes != 0) {
            std::memcpy(guest_indices.data(), inline_indices.data() + byte_offset, bytes);
        }
        std::fill(guest_indices.begin() + bytes, guest_indices.end(), u8{0});
    } else {
        device_memory.ReadBlockUnsafe(buffer.CpuAddr() + byte_offset, guest_indices.data(),
                                      guest_indices.size());
    }
    if (entry && entry->source == guest_indices) {
        // Another part of the buffer was written, not these indices.
        entry->generation = buffer.Generation();
        VideoCore::Perf::Add(VideoCore::Perf::Counter::IndexRewriteRechecks, 1);
    } else {
        const u32 cut = format == IndexFormat::UnsignedInt ? 0xFFFFFFFFu : 0xFFFFu;
        const auto guest_index = [&](u32 i) -> u32 {
            const u8* const data = guest_indices.data() + static_cast<size_t>(i) * index_size;
            switch (index_size) {
            case 1:
                return data[0];
            case 2: {
                u16 value;
                std::memcpy(&value, data, sizeof(value));
                return value;
            }
            default: {
                u32 value;
                std::memcpy(&value, data, sizeof(value));
                return value;
            }
            }
        };
        const auto read = [&](u32 i) -> u32 {
            const u32 value = guest_index(i);
            return value == index_restart ? cut : value;
        };
        AssembleTopology(topology, num_indices, read, rewrite_scratch);
        if (index_limit != 0) {
            DropOutOfRange(topology, rewrite_scratch, index_limit, cut, index_restart.has_value());
        }
        if (last_vertex_first) {
            RotateRewrite(topology, index_restart ? std::optional<u32>{cut} : std::nullopt);
        }
        entry = &rewrite_cache.Obtain(key);
        entry->generation = buffer.Generation();
        entry->source.assign(guest_indices.begin(), guest_indices.end());
        entry->SetRewrite(rewrite_scratch, format == IndexFormat::UnsignedInt);
        rewrite_cache.Account();
        VideoCore::Perf::Add(VideoCore::Perf::Counter::IndexRewrites, 1);
    }
    VideoCore::Perf::Add(VideoCore::Perf::Counter::IndexRewriteNs,
                         static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                              std::chrono::steady_clock::now() - start)
                                              .count()));
    BindRewrittenIndices(*entry);
}

u32 BufferCacheRuntime::CheckIndexRange(PrimitiveTopology topology, Buffer& buffer,
                                        u64 byte_offset, u32 num_indices, u32 index_size) {
    namespace GeoHunt = VideoCommon::GeoHunt;
    if (vertex_limit == 0 || num_indices == 0 || !inline_indices.empty() || !GeoHunt::OobCheck()) {
        return 0;
    }
    const s64 limit = s64{vertex_limit} - vertex_base;
    if (limit <= 0 || limit > s64{0xFFFFFFFF}) {
        return 0;
    }
    // Indices this narrow cannot reach the limit: most draws end here without reading anything.
    if ((index_size == 1 && limit > 0xFF) || (index_size == 2 && limit > 0xFFFF)) {
        return 0;
    }
    const u64 buffer_id = buffer.Id();
    const u32 restart = index_restart.value_or(0);
    const bool has_restart = index_restart.has_value();
    u64 hash = buffer_id * 0x9E3779B97F4A7C15ull ^ byte_offset ^ (u64{num_indices} << 20);
    hash *= 0xBF58476D1CE4E5B9ull;
    IndexRange& range = index_ranges[(hash >> 40) & (INDEX_RANGE_SLOTS - 1)];
    const u64 generation = buffer.Generation();
    const bool same_range = range.buffer_id == buffer_id && range.offset == byte_offset &&
                            range.count == num_indices && range.index_size == index_size &&
                            range.restart == restart && range.has_restart == has_restart;
    // The buffer was written, but nowhere in these indices (it also holds vertices and uniforms
    // that change every frame): the scan still stands.
    if (same_range && range.generation != generation &&
        !buffer.WrittenSince(range.generation, byte_offset,
                             byte_offset + u64{num_indices} * index_size)) {
        VideoCore::Perf::AddDetailed(VideoCore::Perf::Counter::IndexRangeKeeps, 1);
        range.generation = generation;
    }
    if (!same_range || range.generation != generation) [[unlikely]] {
        const bool timed = VideoCore::Perf::DetailedGpuProfileEnabled();
        const auto start = timed ? std::chrono::steady_clock::now()
                                 : std::chrono::steady_clock::time_point{};
        guest_indices.resize(static_cast<size_t>(num_indices) * index_size);
        device_memory.ReadBlockUnsafe(buffer.CpuAddr() + byte_offset, guest_indices.data(),
                                      guest_indices.size());
        const u32 max_index = MaxIndex(guest_indices.data(), num_indices, index_size,
                                       index_restart);
        range = IndexRange{.buffer_id = buffer_id, .offset = byte_offset,
                           .generation = generation, .count = num_indices, .restart = restart,
                           .max_index = max_index,
                           .index_size = static_cast<u8>(index_size),
                           .has_restart = has_restart};
        if (timed) {
            VideoCore::Perf::Add(
                VideoCore::Perf::Counter::IndexRewriteNs,
                static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                     std::chrono::steady_clock::now() - start)
                                     .count()));
        }
    }
    if (range.max_index < static_cast<u64>(limit)) [[likely]] {
        return 0;
    }
    if (range.reported_limit != static_cast<u32>(limit)) {
        range.reported_limit = static_cast<u32>(limit);
        ReportIndexRange(topology, buffer, byte_offset, num_indices, index_size, range.max_index,
                         static_cast<u32>(limit));
    }
    return GeoHunt::OobFix() ? static_cast<u32>(limit) : 0;
}

u32 BufferCacheRuntime::MaxIndex(const u8* data, u32 count, u32 index_size,
                                 std::optional<u32> restart) noexcept {
    // Branch-free loops the compiler vectorizes; the restart value counts as 0.
    const auto scan = [&]<typename T>(T) -> u32 {
        const T* const values = reinterpret_cast<const T*>(data);
        const T skip = static_cast<T>(restart.value_or(0));
        const bool use_skip = restart.has_value();
        T max_value = 0;
        if (use_skip) {
            for (u32 i = 0; i < count; ++i) {
                const T value = values[i];
                max_value = (std::max)(max_value, static_cast<T>(value == skip ? 0 : value));
            }
        } else {
            for (u32 i = 0; i < count; ++i) {
                max_value = (std::max)(max_value, values[i]);
            }
        }
        return max_value;
    };
    switch (index_size) {
    case 1:
        return scan(u8{});
    case 2:
        return scan(u16{});
    default:
        return scan(u32{});
    }
}

void BufferCacheRuntime::ReportIndexRange(PrimitiveTopology topology, Buffer& buffer,
                                          u64 byte_offset, u32 num_indices, u32 index_size,
                                          u32 max_index, u32 limit) {
    // Rare (once per range and limit): count the bad indices for the log.
    namespace GeoHunt = VideoCommon::GeoHunt;
    guest_indices.resize(static_cast<size_t>(num_indices) * index_size);
    device_memory.ReadBlockUnsafe(buffer.CpuAddr() + byte_offset, guest_indices.data(),
                                  guest_indices.size());
    const u32 mask = index_size == 1 ? 0xFFu : index_size == 2 ? 0xFFFFu : 0xFFFFFFFFu;
    const std::optional<u32> skip =
        index_restart ? std::optional<u32>{*index_restart & mask} : std::nullopt;
    u32 bad = 0;
    u32 first_bad = 0;
    u32 first_bad_value = 0;
    for (u32 i = 0; i < num_indices; ++i) {
        u32 value = 0;
        std::memcpy(&value, guest_indices.data() + static_cast<size_t>(i) * index_size,
                    index_size);
        if (value != skip && value >= limit && bad++ == 0) {
            first_bad = i;
            first_bad_value = value;
        }
    }
    GeoHunt::ReportOob({.index_address = buffer.CpuAddr() + byte_offset,
                        .count = num_indices,
                        .index_size = index_size,
                        .max_index = max_index,
                        .bad = bad,
                        .first_bad = first_bad,
                        .first_bad_value = first_bad_value,
                        .base_vertex = vertex_base,
                        .vertex_limit = vertex_limit,
                        .topology = static_cast<u32>(topology),
                        .fixed = GeoHunt::OobFix()});
}

bool BufferCacheRuntime::NeedsRestartRewrite(IndexFormat format) const noexcept {
    if (!index_restart) {
        return false;
    }
    const u32 cut = format == IndexFormat::UnsignedShort ? 0xFFFFu : 0xFFFFFFFFu;
    return (*index_restart & cut) != cut;
}

void BufferCacheRuntime::EmulateTopology(PrimitiveTopology topology, u32 first, u32 count) {
    // A generated list depends on nothing but the draw: no generation, no source bytes.
    const IndexRewriteCache::Key key{.buffer_id = 0, .offset = first, .count = count,
                                     .format = 0, .topology = RewriteTopology(topology)};
    IndexRewriteCache::Entry* entry = rewrite_cache.Find(key);
    if (entry) {
        VideoCore::Perf::Add(VideoCore::Perf::Counter::IndexRewriteReuses, 1);
    } else {
        AssembleTopology(topology, count, [first](u32 i) { return first + i; }, rewrite_scratch);
        if (last_vertex_first) {
            RotateRewrite(topology, std::nullopt);
        }
        entry = &rewrite_cache.Obtain(key);
        entry->SetRewrite(rewrite_scratch, first + count > 0xFFFF);
        rewrite_cache.Account();
        VideoCore::Perf::Add(VideoCore::Perf::Counter::IndexRewrites, 1);
    }
    BindRewrittenIndices(*entry);
}

void BufferCacheRuntime::RotateRewrite(PrimitiveTopology topology, std::optional<u32> cut) {
    switch (topology) {
    case PrimitiveTopology::TriangleStrip:
        StripToRotatedTriangles(rewrite_scratch, cut, rotation_scratch);
        break;
    case PrimitiveTopology::Triangles:
        RotateTriangles(rewrite_scratch, cut);
        break;
    default:
        // Assembled above in whole triangles, cuts included.
        RotateTriangles(rewrite_scratch);
        break;
    }
}

void BufferCacheRuntime::BindRewrittenIndices(IndexRewriteCache::Entry& entry) {
    rewritten_count = entry.count;
    if (entry.count == 0) {
        return;
    }
    const u64 tick = scheduler.CurrentTick();
    if (entry.upload_tick != tick) {
        // Staging memory of an earlier list may be recycled by now. Within one list, every draw
        // of these indices shares one upload.
        const StagingBufferRef upload = staging.Request(entry.rewrite.size(), MemoryUsage::Upload);
        std::memcpy(upload.mapped_span.data(), entry.rewrite.data(), entry.rewrite.size());
        entry.upload_tick = tick;
        entry.upload_address = upload.buffer->GetGPUVirtualAddress() + upload.offset;
    }
    pending_index = D3D12_INDEX_BUFFER_VIEW{
        .BufferLocation = entry.upload_address,
        .SizeInBytes = static_cast<UINT>(entry.rewrite.size()),
        .Format = entry.wide ? DXGI_FORMAT_R32_UINT : DXGI_FORMAT_R16_UINT,
    };
}

void BufferCacheRuntime::BindVertexBuffer(u32 index, Buffer& buffer, u32 offset, u32 size,
                                          u32 stride) {
    if (trace_buffers) {
        trace_buffers->push_back({.kind = TracedBuffer::Kind::Vertex, .slot = index,
                                  .buffer = &buffer, .offset = offset, .size = size,
                                  .stride = stride, .device_addr = buffer.CpuAddr() + offset});
    }
    const u32 bit = index < VideoCommon::NUM_VERTEX_BUFFERS ? 1U << index : 0U;
    if (bit != 0 && BindRepackedVertices(index, buffer, offset, size, stride)) [[unlikely]] {
        repacked_vertex_slots |= bit;
        return;
    }
    repacked_vertex_slots &= ~bit;
    buffer.Transition(D3D12_RESOURCE_STATE_GENERIC_READ);
    BindVertexBuffer(index, buffer.Handle(), offset, size, stride);
}

bool BufferCacheRuntime::BindRepackedVertices(u32 index, Buffer& buffer, u32 offset, u32 size,
                                              u32 stride) {
    // Most draws: every slot in place and a 4-aligned stream, no plan to make.
    if (!vertex_layout && (offset & 3) == 0) [[likely]] {
        return false;
    }
    const std::optional<VertexRepack> plan =
        vertex_layout ? vertex_layout->PlanBind(index, offset, size, stride)
                      : VertexLayout::PlanDirectBind(offset, size, stride);
    if (!plan) {
        return false;
    }
    const std::optional<D3D12_VERTEX_BUFFER_VIEW> view =
        vertex_realigner ? vertex_realigner->Repack(buffer, offset, size, *plan) : std::nullopt;
    if (!view) {
        if (!logged_unrepacked) {
            logged_unrepacked = true;
            LOG_WARNING(Render,
                        "D3D12: vertex stream at offset {:#x} size {} stride {} bound in place: "
                        "too large to repack, its attributes may be fetched wrongly",
                        offset, size, stride);
        }
        return false;
    }
    SetVertexView(index, *view);
    return true;
}

void BufferCacheRuntime::SetVertexView(u32 index, const D3D12_VERTEX_BUFFER_VIEW& view) noexcept {
    pending_vertex[index] = view;
    pending_vertex_mask |= 1u << index;
    last_vertex[index] = view;
    known_vertex_mask |= 1u << index;
}

void BufferCacheRuntime::BindVertexBuffer(u32 index, ID3D12Resource* buffer, u32 offset,
                                          u32 size, u32 stride) {
    if (index >= VideoCommon::NUM_VERTEX_BUFFERS || !buffer) {
        return;
    }
    SetVertexView(index, D3D12_VERTEX_BUFFER_VIEW{
                             .BufferLocation = buffer->GetGPUVirtualAddress() + offset,
                             .SizeInBytes = size,
                             .StrideInBytes = stride,
                         });
}

void BufferCacheRuntime::BindVertexBuffers(VideoCommon::HostBindings<Buffer>& bindings) {
    for (u32 i = bindings.min_index; i < bindings.max_index; ++i) {
        const u32 slot = i - bindings.min_index;
        BindVertexBuffer(i, *bindings.buffers[slot], static_cast<u32>(bindings.offsets[slot]),
                         static_cast<u32>(bindings.sizes[slot]),
                         static_cast<u32>(bindings.strides[slot]));
    }
}

void BufferCacheRuntime::KeepVertexBufferReadable(Buffer& buffer) {
    buffer.Transition(D3D12_RESOURCE_STATE_GENERIC_READ);
}

void BufferCacheRuntime::ApplyGeometry(CommandStream* cmd) {
    if (pending_index && (!applied_index || std::memcmp(&*applied_index, &*pending_index,
                                                        sizeof(D3D12_INDEX_BUFFER_VIEW)) != 0)) {
        cmd->IASetIndexBuffer(&*pending_index);
        applied_index = pending_index;
    }
    applied_vertex_mask |= pending_vertex_mask;
    // One call per run of consecutive slots (usually a single run from slot 0).
    for (u32 mask = pending_vertex_mask; mask != 0;) {
        const u32 first = static_cast<u32>(std::countr_zero(mask));
        const u32 count = static_cast<u32>(std::countr_one(mask >> first));
        cmd->IASetVertexBuffers(first, count, &pending_vertex[first]);
        mask &= count + first >= 32 ? 0u : ~0u << (first + count);
    }
    pending_index.reset();
    pending_vertex_mask = 0;
    rewritten_count.reset();
}

bool BufferCacheRuntime::UniformNeedsPadding(u32 size) const {
    return descriptor_queue && descriptor_queue->ConstantBufferReach(size) > size;
}

std::span<u8> BufferCacheRuntime::BindMappedUniformBuffer(size_t, u32, u32 size) {
    VideoCore::Perf::AddDetailed(VideoCore::Perf::Counter::CbvStreamed, 1);
    if (VideoCore::Perf::DetailedGpuProfileEnabled()) {
        DrawMetrics::uniform_upload_bytes.fetch_add(size, std::memory_order_relaxed);
        const size_t bin = size <= 64 ? 0 : size <= 128 ? 1 : size <= 256 ? 2 : size <= 512 ? 3 : 4;
        DrawMetrics::uniform_upload_sizes[bin].fetch_add(1, std::memory_order_relaxed);
    }
    // A root CBV reads past size when the shader uses more than the guest bound: zeros there, as a
    // table CBV would give.
    const u32 reach = descriptor_queue ? descriptor_queue->ConstantBufferReach(size) : size;
    const UniformUpload upload = uniform_stream.Request(reach, scheduler.CurrentTick(),
        [this](size_t bytes) {
            const auto ref = staging.Request(bytes, MemoryUsage::Upload);
            return UniformUpload{ref.mapped_span, ref.buffer->GetGPUVirtualAddress() + ref.offset,
                                 ref.buffer, ref.offset};
        });
    if (trace_buffers) {
        trace_buffers->push_back({.kind = TracedBuffer::Kind::StreamedUniform,
                                  .slot = traced_uniforms++, .size = size,
                                  .mapped = upload.mapped.data()});
    }
    if (descriptor_queue) {
        descriptor_queue->AddConstantBuffer(upload.address, size);
    }
    if (reach > size) {
        std::memset(upload.mapped.data() + size, 0, reach - size);
    }
    last_uniform_address = upload.address;
    last_uniform_resource = static_cast<ID3D12Resource*>(upload.resource);
    last_uniform_offset = upload.offset;
    return upload.mapped.first(size);
}

bool BufferCacheRuntime::BindGuestUniformBuffer(size_t stage, u32 index, DAddr device_addr,
                                                u32 size) {
    // Traced uniforms keep their own copy per draw.
    // Read live: the glitch hunt page turns it off while the game runs.
    if (!uniform_reuse_enabled.load(std::memory_order_relaxed) || trace_buffers || size == 0) {
        return false;
    }
    // Compared in place: a buffer split across separately mapped pages takes the copying path.
    const u8* const guest = device_memory.GetSpan(device_addr, size);
    if (!guest) {
        return false;
    }
    StreamedUniform& streamed = streamed_uniforms[stage][index];
    const u32 reach = descriptor_queue ? descriptor_queue->ConstantBufferReach(size) : size;
    // The stream hands out memory for the submission being recorded only: an earlier copy is
    // bound again within its tick alone. It still holds zeros up to its own reach.
    if (streamed.tick == scheduler.CurrentTick() && streamed.device_addr == device_addr &&
        streamed.size == size && streamed.reach >= reach &&
        std::memcmp(streamed.bytes.data(), guest, size) == 0) {
        VideoCore::Perf::AddDetailed(VideoCore::Perf::Counter::CbvReused, 1);
        if (descriptor_queue) {
            descriptor_queue->AddConstantBuffer(streamed.address, size);
        }
        streamed_hosts[stage][index] = {streamed.resource, streamed.offset, device_addr,
                                        streamed.tick, size};
        return true;
    }
    // Guest memory is read once: into the cached copy, then from it to the stream.
    streamed.bytes.resize(size);
    std::memcpy(streamed.bytes.data(), guest, size);
    const std::span<u8> mapped = BindMappedUniformBuffer(stage, index, size);
    if (UseWriteCombinedUniformCopy(size)) {
        Common::CopyToWriteCombined(mapped.data(), streamed.bytes.data(), size);
    } else {
        std::memcpy(mapped.data(), streamed.bytes.data(), size);
    }
    streamed.device_addr = device_addr;
    streamed.tick = scheduler.CurrentTick();
    streamed.address = last_uniform_address;
    streamed.resource = last_uniform_resource;
    streamed.offset = last_uniform_offset;
    streamed.size = size;
    streamed.reach = reach;
    streamed_hosts[stage][index] = {streamed.resource, streamed.offset, device_addr,
                                    streamed.tick, size};
    return true;
}

void BufferCacheRuntime::BindUniformBuffer(Buffer& buffer, u32 offset, u32 size) {
    if (!descriptor_queue) {
        return;
    }
    // A CBV spans whole 256-byte blocks and must stay inside its resource; the null buffer (an
    // unbound guest cbuf) does not hold one. A root CBV must also hold all the shader may read.
    const u32 reach = descriptor_queue->ConstantBufferReach(size);
    const u64 aligned = Common::AlignUp(reach, D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT);
    const bool fits = buffer.Handle() && buffer.SizeBytes() != 0 &&
                      offset + aligned <= Common::AlignUp(buffer.SizeBytes(),
                                                          D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT);
    if (trace_buffers) {
        trace_buffers->push_back({.kind = fits ? TracedBuffer::Kind::Uniform
                                               : TracedBuffer::Kind::NullUniform,
                                  .slot = traced_uniforms++, .buffer = fits ? &buffer : nullptr,
                                  .offset = offset, .size = size,
                                  .stride = static_cast<u32>(buffer.SizeBytes()),
                                  .device_addr = buffer.CpuAddr() + offset});
    }
    if (!fits) {
        VideoCore::Perf::AddDetailed(reach > size ? VideoCore::Perf::Counter::CbvRootClamped
                                                  : VideoCore::Perf::Counter::CbvNull,
                                     1);
        descriptor_queue->AddConstantBuffer(0, 0);
        return;
    }
    VideoCore::Perf::AddDetailed(VideoCore::Perf::Counter::CbvPersistent, 1);
    buffer.Transition(D3D12_RESOURCE_STATE_GENERIC_READ);
    descriptor_queue->AddConstantBuffer(buffer.Address() + offset, size);
}

void BufferCacheRuntime::BindStorageBuffer(Buffer& buffer, u32 offset, u32 size,
                                           bool is_written) {
    if (!descriptor_queue) {
        return;
    }
    // A buffer the cache merged with other data (vertices, say) stays in the state of its last
    // binding; AMD hardware, the Series included, reads buffers in any state.
    buffer.Transition(is_written ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS
                                 : D3D12_RESOURCE_STATE_GENERIC_READ);
    const u64 available = buffer.SizeBytes() > offset ? buffer.SizeBytes() - offset : 0;
    const u32 clamped = static_cast<u32>(std::min<u64>(size, available));
    if (trace_buffers) trace_buffers->push_back({.kind = TracedBuffer::Kind::Storage,
        .slot = static_cast<u32>(trace_buffers->size()), .buffer = &buffer,
        .offset = offset, .size = clamped, .device_addr = buffer.CpuAddr() + offset,
        .written = is_written});
    descriptor_queue->AddStorageBuffer(clamped != 0 ? buffer.Handle() : nullptr, offset, clamped);
}

void BufferCacheRuntime::BindTransformFeedbackBuffers(VideoCommon::HostBindings<Buffer>& bindings) {
    for (size_t index = 0; index < transform_feedback.size(); ++index) {
        TransformFeedbackBinding& binding = transform_feedback[index];
        binding = {};
        if (index >= bindings.buffers.size() || bindings.sizes[index] == 0) {
            continue;
        }
        Buffer& buffer = *bindings.buffers[index];
        const u64 offset = bindings.offsets[index];
        // A root UAV reads whole words from a 4-byte aligned address.
        if (!buffer.Handle() || offset % 4 != 0 || offset >= buffer.SizeBytes()) {
            continue;
        }
        const u64 size = std::min<u64>(bindings.sizes[index], buffer.SizeBytes() - offset);
        binding = {.buffer = &buffer, .address = buffer.Address() + offset,
                   .size = static_cast<u32>(size)};
    }
}

void BufferCacheRuntime::BindTextureBuffer(Buffer& buffer, u32 offset, u32 size,
                                           VideoCore::Surface::PixelFormat format) {
    if (!descriptor_queue) {
        return;
    }
    buffer.Transition(D3D12_RESOURCE_STATE_GENERIC_READ);
    if (trace_buffers) trace_buffers->push_back({.kind = TracedBuffer::Kind::Texture,
        .slot = static_cast<u32>(trace_buffers->size()), .buffer = &buffer,
        .offset = offset, .size = size, .stride = static_cast<u32>(format),
        .device_addr = buffer.CpuAddr() + offset});
    descriptor_queue->AddTexelBuffer(buffer.Handle(), offset, size, SurfaceFormat(format).view,
                                     VideoCore::Surface::BytesPerBlock(format), false);
}

void BufferCacheRuntime::BindImageBuffer(Buffer& buffer, u32 offset, u32 size,
                                         VideoCore::Surface::PixelFormat format) {
    if (!descriptor_queue) {
        return;
    }
    buffer.Transition(D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    if (trace_buffers) trace_buffers->push_back({.kind = TracedBuffer::Kind::Image,
        .slot = static_cast<u32>(trace_buffers->size()), .buffer = &buffer,
        .offset = offset, .size = size, .stride = static_cast<u32>(format),
        .device_addr = buffer.CpuAddr() + offset, .written = true});
    descriptor_queue->AddTexelBuffer(buffer.Handle(), offset, size, SurfaceFormat(format).view,
                                     VideoCore::Surface::BytesPerBlock(format), true);
}

template class VideoCommon::BufferCache<BufferCacheParams>;

} // namespace D3D12
