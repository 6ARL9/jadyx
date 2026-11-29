// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <chrono>
#include <functional>
#include <mutex>
#include <thread>
#include <utility>

#include <dxgi1_3.h>

#include "common/display_clock.h"
#include "common/logging.h"
#include "video_core/frame_trace.h"
#include "video_core/perf_counters.h"
#include "video_core/renderer_d3d12/d3d12_menu_image.h"
#include "video_core/renderer_d3d12/d3d12_swapchain.h"

namespace D3D12 {

namespace {

/// A wait longer than this means the swapchain stopped presenting (a suspended app, a lost
/// device): the frame is dropped, and a lost device is reported by the next submission.
constexpr DWORD FRAME_WAIT_TIMEOUT_MS = 1000;
/// How long the window may stay bound to the frontend's swapchain after the handoff.
constexpr int HANDOFF_RETRIES = 40, HANDOFF_RETRY_MS = 50;

std::mutex handoff_mutex;
std::function<void()> window_handoff;

} // Anonymous namespace

void SetWindowHandoff(std::function<void()> release) {
    std::scoped_lock lock{handoff_mutex};
    window_handoff = std::move(release);
}

Swapchain::Swapchain(const Device& device, IUnknown* core_window, u32 width_, u32 height_)
    : width{width_}, height{height_} {
    DXGI_SWAP_CHAIN_DESC1 desc{
        .Width = width,
        .Height = height,
        .Format = FORMAT,
        .Stereo = FALSE,
        .SampleDesc = {.Count = 1, .Quality = 0},
        .BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT,
        .BufferCount = IMAGE_COUNT,
        .Scaling = DXGI_SCALING_STRETCH,
        .SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD,
        .AlphaMode = DXGI_ALPHA_MODE_IGNORE,
        .Flags = DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT,
    };
    std::function<void()> handoff;
    {
        std::scoped_lock lock{handoff_mutex};
        handoff = std::exchange(window_handoff, nullptr);
    }
    if (handoff) handoff();
    ComPtr<IDXGISwapChain1> swapchain1;
    HRESULT hr = device.Factory()->CreateSwapChainForCoreWindow(device.PresentQueue(), core_window,
                                                                &desc, nullptr, &swapchain1);
    // DXGI may unbind the frontend's swapchain from the window a moment after its last
    // reference goes: until then the window refuses a new one with E_INVALIDARG.
    for (int attempt = 0; handoff && hr == E_INVALIDARG && attempt < HANDOFF_RETRIES; ++attempt) {
        std::this_thread::sleep_for(std::chrono::milliseconds{HANDOFF_RETRY_MS});
        hr = device.Factory()->CreateSwapChainForCoreWindow(device.PresentQueue(), core_window,
                                                            &desc, nullptr, &swapchain1);
        if (SUCCEEDED(hr)) {
            LOG_INFO(Render, "D3D12: window free after the handoff in {} ms",
                     (attempt + 1) * HANDOFF_RETRY_MS);
        }
    }
    if (FAILED(hr)) {
        LOG_WARNING(Render, "D3D12: waitable swapchain rejected (0x{:08X}); Present will block",
                    static_cast<u32>(hr));
        desc.Flags = 0;
        hr = device.Factory()->CreateSwapChainForCoreWindow(device.PresentQueue(), core_window,
                                                            &desc, nullptr, &swapchain1);
    }
    ThrowIfFailed(hr, "CreateSwapChainForCoreWindow");
    ThrowIfFailed(swapchain1.As(&swapchain), "IDXGISwapChain3 query");
    if (desc.Flags & DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT) {
        // A waitable swapchain keeps its own latency, not the device's (IDXGIDevice1).
        if (FAILED(swapchain->SetMaximumFrameLatency(MAX_FRAME_LATENCY))) {
            LOG_WARNING(Render, "D3D12: SetMaximumFrameLatency({}) failed", MAX_FRAME_LATENCY);
        }
        frame_latency_waitable = swapchain->GetFrameLatencyWaitableObject();
    }
    GetImages();
    LOG_INFO(Render, "D3D12: swapchain {}x{}, {} images, frame latency {}", width, height,
             IMAGE_COUNT,
             frame_latency_waitable ? fmt::format("{} (waitable)", MAX_FRAME_LATENCY)
                                    : std::string("default (Present blocks)"));
}

Swapchain::~Swapchain() {
    if (frame_latency_waitable != nullptr) {
        CloseHandle(frame_latency_waitable);
    }
}

void Swapchain::GetImages() {
    for (u32 i = 0; i < IMAGE_COUNT; ++i) {
        ThrowIfFailed(swapchain->GetBuffer(i, IID_PPV_ARGS(&images[i])),
                      "IDXGISwapChain::GetBuffer");
    }
}

bool Swapchain::Resize(u32 new_width, u32 new_height) {
    // ResizeBuffers refuses to run while a reference to a back buffer is alive.
    for (ComPtr<ID3D12Resource>& image : images) {
        image.Reset();
    }
    const UINT flags = frame_latency_waitable != nullptr
                           ? DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT
                           : 0;
    const HRESULT hr = swapchain->ResizeBuffers(IMAGE_COUNT, new_width, new_height, FORMAT, flags);
    if (FAILED(hr)) {
        LOG_ERROR(Render, "D3D12: swapchain resize to {}x{} failed (0x{:08X})", new_width,
                  new_height, static_cast<u32>(hr));
        GetImages();
        return false;
    }
    width = new_width;
    height = new_height;
    GetImages();
    LOG_INFO(Render, "D3D12: swapchain resized to {}x{}", width, height);
    return true;
}

u32 Swapchain::CurrentIndex() const {
    return swapchain->GetCurrentBackBufferIndex();
}

bool Swapchain::WaitForFrame(u32 latency) {
    if (frame_latency_waitable == nullptr) {
        return true;
    }
    const u32 want_held = MAX_FRAME_LATENCY - std::clamp(latency, 1U, MAX_FRAME_LATENCY);
    if (held_frames > want_held) {
        // The latency went up: a held count is a frame the swapchain already accepts.
        --held_frames;
        return true;
    }
    const VideoCore::FrameTrace::ScopedSpan trace_wait{
        VideoCore::FrameTrace::Event::HostPresentLong, 1};
    // Not alertable: an APC ending the wait early would let Present block.
    while (held_frames < want_held &&
           WaitForSingleObjectEx(frame_latency_waitable, FRAME_WAIT_TIMEOUT_MS, FALSE) !=
               WAIT_TIMEOUT) {
        ++held_frames;
    }
    if (WaitForSingleObjectEx(frame_latency_waitable, FRAME_WAIT_TIMEOUT_MS, FALSE) ==
        WAIT_TIMEOUT) {
        LOG_WARNING(Render, "D3D12: the swapchain accepted no frame for {} ms; frame dropped",
                    FRAME_WAIT_TIMEOUT_MS);
        return false;
    }
    return true;
}

void Swapchain::Present(u32 sync_interval) {
    {
        const VideoCore::FrameTrace::ScopedSpan trace_present{
            VideoCore::FrameTrace::Event::HostPresentLong, 0};
        ThrowIfFailed(swapchain->Present(sync_interval, 0), "IDXGISwapChain::Present");
    }
    NoteDisplay();
}

void Swapchain::NoteDisplay() {
    using VideoCore::Perf::Counter;
    const auto now = std::chrono::steady_clock::now();
    if (last_present != std::chrono::steady_clock::time_point{}) {
        const auto us = static_cast<u64>(
            std::chrono::duration_cast<std::chrono::microseconds>(now - last_present).count());
        VideoCore::Perf::Add(Counter::DisplayPresents, 1);
        constexpr u64 VBLANK_US = 16667;
        constexpr u64 LATE_US = 25000;
        if (us > LATE_US) {
            VideoCore::Perf::Add(Counter::DisplayLatePresents, 1);
            VideoCore::Perf::Add(Counter::DisplayLateUs, us - VBLANK_US);
        }
    }
    last_present = now;
    if (!stats_usable) {
        return;
    }
    DXGI_FRAME_STATISTICS stats{};
    const HRESULT hr = swapchain->GetFrameStatistics(&stats);
    if (FAILED(hr)) {
        // Disjoint: a gap in the statistics (a mode change, the window hidden); start over.
        have_stats = false;
        clock_base = false;
        if (hr != DXGI_ERROR_FRAME_STATISTICS_DISJOINT && ++stats_failures == 64) {
            stats_usable = false;
            LOG_INFO(Render, "D3D12: the swapchain gives no frame statistics (0x{:08X}); the "
                     "display is measured by present times only", static_cast<u32>(hr));
        }
        return;
    }
    stats_failures = 0;
    // The statistics follow the display, a frame or two behind the presents: diff only once an
    // image more has been shown, so the vblanks in between are counted with it.
    if (have_stats && stats.PresentCount == last_stats.PresentCount) {
        return;
    }
    if (have_stats && stats.PresentCount > last_stats.PresentCount &&
        stats.SyncRefreshCount >= last_stats.SyncRefreshCount) {
        VideoCore::Perf::Add(Counter::DisplayShown, stats.PresentCount - last_stats.PresentCount);
        VideoCore::Perf::Add(Counter::DisplayVblanks,
                             stats.SyncRefreshCount - last_stats.SyncRefreshCount);
    }
    last_stats = stats;
    have_stats = true;
    NoteDisplayClock(stats);
}

void Swapchain::NoteDisplayClock(const DXGI_FRAME_STATISTICS& stats) {
    static const u64 frequency = [] {
        LARGE_INTEGER value{};
        QueryPerformanceFrequency(&value);
        return static_cast<u64>(value.QuadPart);
    }();
    const auto qpc = static_cast<u64>(stats.SyncQPCTime.QuadPart);
    if (frequency == 0 || qpc == 0) {
        return;
    }
    // The steady clock's epoch is the performance counter's on Windows.
    const u64 vblank_ns = qpc / frequency * 1'000'000'000ULL +
                          qpc % frequency * 1'000'000'000ULL / frequency;
    const u64 count = stats.SyncRefreshCount;
    if (!clock_base || count < clock_base_count || vblank_ns < clock_base_ns) {
        clock_base = true;
        clock_base_count = count;
        clock_base_ns = vblank_ns;
        return;
    }
    const u64 vblanks = count - clock_base_count;
    if (vblanks < 300) {
        return;
    }
    const u64 period = (vblank_ns - clock_base_ns) / vblanks;
    Common::DisplayClock::Publish(period, vblank_ns);
    if (!clock_logged) {
        clock_logged = true;
        LOG_INFO(Render, "D3D12: the display refreshes at {:.3f} Hz ({} vblanks measured){}",
                 1e9 / static_cast<double>(period), vblanks,
                 Common::DisplayClock::follow.load(std::memory_order_relaxed)
                     ? "; the emulated vsync follows it, 3 ms after each vblank"
                     : "");
    }
    // A minute's baseline: long enough to be exact, short enough to follow a mode change.
    if (vblanks >= 3600) {
        clock_base_count = count;
        clock_base_ns = vblank_ns;
    }
}

} // namespace D3D12
