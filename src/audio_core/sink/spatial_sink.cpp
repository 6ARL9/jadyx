// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "audio_core/sink/spatial_sink.h"

#include <cmath>
#include <cstring>
#include <algorithm>
#include <span>

#include <mmdeviceapi.h>
#include <mmreg.h>
#include <objbase.h>
#include <wrl/implements.h>
#include <winrt/Windows.Media.Devices.h>

#include "audio_core/common/common.h"
#include "audio_core/sink/default_output_watch.h"
#include "audio_core/sink/null_sink.h"
#include "audio_core/sink/realtime_pacer.h"
#include "common/display_clock.h"
#include "common/frame_lag.h"
#include "audio_core/sink/sink_stream.h"
#include "audio_core/sink/surround_mix.h"
#include "common/logging.h"
#include "common/thread.h"

namespace AudioCore::Sink {
namespace {

using Microsoft::WRL::ComPtr;

/// Speaker object per game channel, in the Switch order (FL FR FC LFE BL BR). The 5.1 surrounds
/// sit at about 110 degrees, which the 7.1 bed calls the sides, as the XAudio2 matrix does.
constexpr std::array<AudioObjectType, Surround::GameChannels> BedObjects{
    AudioObjectType_FrontLeft,    AudioObjectType_FrontRight, AudioObjectType_FrontCenter,
    AudioObjectType_LowFrequency, AudioObjectType_SideLeft,   AudioObjectType_SideRight,
};

constexpr AudioObjectType BedMask() {
    u32 mask{};
    for (const AudioObjectType type : BedObjects) {
        mask |= static_cast<u32>(type);
    }
    return static_cast<AudioObjectType>(mask);
}

/// Fallback period when the spatial stream is gone: the guest still needs a clock.
constexpr u32 FallbackFrames = TargetSampleCount;
constexpr DWORD PeriodTimeoutMs = 100;
constexpr DWORD ActivationTimeoutMs = 2000;

constexpr WAVEFORMATEX ObjectFormat() {
    WAVEFORMATEX format{};
    format.wFormatTag = WAVE_FORMAT_IEEE_FLOAT;
    format.nChannels = 1;
    format.nSamplesPerSec = TargetSampleRate;
    format.wBitsPerSample = 32;
    format.nBlockAlign = sizeof(float);
    format.nAvgBytesPerSec = TargetSampleRate * sizeof(float);
    return format;
}

class ActivationHandler final
    : public Microsoft::WRL::RuntimeClass<
          Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>, Microsoft::WRL::FtmBase,
          IActivateAudioInterfaceCompletionHandler> {
public:
    ActivationHandler() : done{CreateEventExW(nullptr, nullptr, 0, EVENT_ALL_ACCESS)} {}
    ~ActivationHandler() override {
        if (done != nullptr) {
            CloseHandle(done);
        }
    }
    STDMETHODIMP ActivateCompleted(IActivateAudioInterfaceAsyncOperation*) override {
        SetEvent(done);
        return S_OK;
    }
    bool Wait() const {
        return done != nullptr && WaitForSingleObjectEx(done, ActivationTimeoutMs, FALSE) ==
                                      WAIT_OBJECT_0;
    }

private:
    HANDLE done;
};

/// The spatial client of the default output, or null (no device, no spatial API).
ComPtr<ISpatialAudioClient> ActivateSpatialClient() {
    std::wstring device_id;
    try {
        using namespace winrt::Windows::Media::Devices;
        device_id = MediaDevice::GetDefaultAudioRenderId(AudioDeviceRole::Default).c_str();
    } catch (const winrt::hresult_error& error) {
        LOG_WARNING(Service_Audio, "Spatial sound: no default output (HRESULT {:#010x})",
                    static_cast<u32>(error.code()));
        return nullptr;
    }
    if (device_id.empty()) {
        return nullptr;
    }
    const auto handler = Microsoft::WRL::Make<ActivationHandler>();
    ComPtr<IActivateAudioInterfaceAsyncOperation> operation;
    HRESULT result = ActivateAudioInterfaceAsync(device_id.c_str(), __uuidof(ISpatialAudioClient),
                                                 nullptr, handler.Get(), &operation);
    if (FAILED(result) || !handler->Wait()) {
        LOG_WARNING(Service_Audio, "Spatial sound: activation failed (HRESULT {:#010x})",
                    static_cast<u32>(FAILED(result) ? result : HRESULT_FROM_WIN32(WAIT_TIMEOUT)));
        return nullptr;
    }
    HRESULT activate_result{};
    ComPtr<IUnknown> unknown;
    ComPtr<ISpatialAudioClient> client;
    result = operation->GetActivateResult(&activate_result, &unknown);
    if (FAILED(result) || FAILED(activate_result) || FAILED(unknown.As(&client))) {
        LOG_WARNING(Service_Audio, "Spatial sound: no spatial client (HRESULT {:#010x})",
                    static_cast<u32>(FAILED(result) ? result : activate_result));
        return nullptr;
    }
    return client;
}

/// The guest side of a spatial stream: the sink's render thread pulls its samples while it plays.
class SpatialSinkStream final : public SinkStream {
public:
    SpatialSinkStream(Core::System& system_, u32 system_channels_, std::string name_,
                      StreamType type_)
        : SinkStream{system_, type_} {
        name = std::move(name_);
        system_channels = system_channels_;
        device_channels = Surround::GameChannels;
    }
    ~SpatialSinkStream() override {
        Finalize();
    }

    void Finalize() override {
        Stop();
    }
    void Start(bool) override {
        paused = false;
    }
    void Stop() override {
        if (!paused) {
            SignalPause();
        }
    }
};

} // Anonymous namespace

std::unique_ptr<SpatialSink> SpatialSink::TryCreate() {
    // The client lives in the MTA: this thread stays in it for the sink's life.
    const HRESULT com_result = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const bool com_initialized = SUCCEEDED(com_result);
    ComPtr<ISpatialAudioClient> client = ActivateSpatialClient();
    HRESULT available = E_NOINTERFACE;
    if (client != nullptr) {
        available = client->IsSpatialAudioStreamAvailable(
            __uuidof(ISpatialAudioObjectRenderStream), nullptr);
    }
    if (available != S_OK) {
        LOG_INFO(Service_Audio, "Spatial sound off (HRESULT {:#010x}); XAudio2 output",
                 static_cast<u32>(available));
        client.Reset();
        if (com_initialized) {
            CoUninitialize();
        }
        return nullptr;
    }
    return std::unique_ptr<SpatialSink>(new SpatialSink(std::move(client), com_initialized));
}

SpatialSink::SpatialSink(ComPtr<ISpatialAudioClient> client_, const bool com_initialized_)
    : client{std::move(client_)}, com_initialized{com_initialized_},
      com_thread_id{GetCurrentThreadId()} {
    device_channels = Surround::GameChannels;
}

SpatialSink::~SpatialSink() {
    StopRendering();
    CloseStreams();
    client.Reset();
    if (com_initialized && com_thread_id == GetCurrentThreadId()) {
        CoUninitialize();
    }
}

bool SpatialSink::StartRendering() {
    render_attempted = true;
    max_frames = FallbackFrames;
    period_event = CreateEventExW(nullptr, nullptr, 0, EVENT_MODIFY_STATE | SYNCHRONIZE);
    HRESULT result = period_event != nullptr ? S_OK : HRESULT_FROM_WIN32(GetLastError());
    u32 period_frames{};
    if (SUCCEEDED(result)) {
        result = OpenRenderStream(period_frames);
    }

    if (SUCCEEDED(result)) {
        max_frames = std::max<u32>(period_frames, 1);
        AudioObjectType native{};
        static_cast<void>(client->GetNativeStaticObjectTypeMask(&native));
        LOG_INFO(Service_Audio,
                 "Spatial sound output ready (games 5.1 as speaker objects, {} frames per period, "
                 "native bed mask {:#x})",
                 max_frames, static_cast<u32>(native));
    } else {
        LOG_ERROR(Audio_Sink,
                  "Spatial sound: render stream failed (HRESULT {:#010x}); using timed silent "
                  "output",
                  static_cast<u32>(result));
    }
    SizeBuffers();
    output_watch = std::make_unique<DefaultOutputWatch>(
        [this] { output_changed.store(true, std::memory_order_relaxed); });
    render_thread = std::jthread{[this](std::stop_token stop_token) { RenderLoop(stop_token); }};
    return render_stream != nullptr;
}

HRESULT SpatialSink::OpenRenderStream(u32& period_frames) {
    const WAVEFORMATEX format = ObjectFormat();
    HRESULT result = client->IsAudioObjectFormatSupported(&format);
    UINT32 frames{};
    if (SUCCEEDED(result)) {
        result = client->GetMaxFrameCount(&format, &frames);
    }
    if (SUCCEEDED(result)) {
        SpatialAudioObjectRenderStreamActivationParams params{};
        params.ObjectFormat = &format;
        params.StaticObjectTypeMask = BedMask();
        params.Category = AudioCategory_GameMedia;
        params.EventHandle = period_event;
        PROPVARIANT activation{};
        activation.vt = VT_BLOB;
        activation.blob.cbSize = sizeof(params);
        activation.blob.pBlobData = reinterpret_cast<BYTE*>(&params);
        result = client->ActivateSpatialAudioStream(&activation, IID_PPV_ARGS(&render_stream));
    }
    for (std::size_t i = 0; SUCCEEDED(result) && i < bed.size(); ++i) {
        result = render_stream->ActivateSpatialAudioObject(BedObjects[i], &bed[i]);
    }
    if (SUCCEEDED(result)) {
        result = render_stream->Start();
    }
    if (FAILED(result)) {
        ReleaseRenderStream();
    }
    period_frames = frames;
    return result;
}

void SpatialSink::ReleaseRenderStream() {
    if (render_stream != nullptr) {
        static_cast<void>(render_stream->Stop());
    }
    bed = {};
    render_stream.Reset();
}

void SpatialSink::SizeBuffers() {
    planes.assign(std::size_t{max_frames} * Surround::GameChannels, 0.0F);
    resampled.assign(std::size_t{max_frames} * Surround::GameChannels, 0.0F);
    scratch.assign(std::size_t{max_frames} * Surround::GameChannels, 0);
}

bool SpatialSink::TryRecover(const std::chrono::steady_clock::duration silent_for) {
    ReleaseRenderStream();
    ++recovery_attempts;
    // The old client may be the broken part (an internal error, or the output device changed):
    // ask for the default output's spatial client again.
    ComPtr<ISpatialAudioClient> fresh = ActivateSpatialClient();
    HRESULT result = E_NOINTERFACE;
    if (fresh != nullptr) {
        result = fresh->IsSpatialAudioStreamAvailable(
            __uuidof(ISpatialAudioObjectRenderStream), nullptr);
        if (result == S_OK) {
            client = std::move(fresh);
        } else if (SUCCEEDED(result)) {
            result = E_NOINTERFACE;
        }
    }
    u32 period_frames{};
    if (SUCCEEDED(result)) {
        ResetEvent(period_event); // No period of the old stream.
        result = OpenRenderStream(period_frames);
    }
    const auto silent_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(silent_for).count();
    if (FAILED(result)) {
        if (recovery_attempts <= 3 || recovery_attempts % 12 == 0) {
            LOG_WARNING(Audio_Sink,
                        "Spatial sound: still no output after {} ms (attempt {}, HRESULT "
                        "{:#010x}); trying again",
                        silent_ms, recovery_attempts, static_cast<u32>(result));
        }
        return false;
    }
    if (period_frames > max_frames) {
        max_frames = period_frames;
        SizeBuffers();
    }
    history = {};
    history_before = {};
    stretch.Reset();
    rate_carry = 0.0;
    ++recoveries;
    LOG_INFO(Audio_Sink,
             "Spatial sound: output back after {} ms of silence ({} attempt(s), {} frames per "
             "period, recovery {} this run)",
             silent_ms, recovery_attempts, period_frames, recoveries);
    recovery_attempts = 0;
    return true;
}

void SpatialSink::RenderLoop(std::stop_token stop_token) {
    using Clock = std::chrono::steady_clock;
    // Periods the system may skip before the stream counts as stalled (with audio_recover).
    constexpr u32 StalledPeriods = 5;
    Common::SetCurrentThreadName("SpatialOutput");
    const HRESULT com_result = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    bool live = render_stream != nullptr;
    u32 missed_periods = 0;
    Clock::time_point silent_since = Clock::now();
    Clock::time_point next_try = silent_since + std::chrono::seconds{1};
    RealtimePacer pacer;
    while (!stop_token.stop_requested()) {
        if (output_changed.exchange(false, std::memory_order_relaxed) &&
            recover_output.load(std::memory_order_relaxed)) {
            // Headset plugged in or pulled out: the stream plays to the old output, if any.
            live = false;
            missed_periods = 0;
            recovery_attempts = 0;
            silent_since = Clock::now();
            next_try = silent_since;
            pacer.Reset();
        }
        if (live) {
            const DWORD wait = WaitForSingleObjectEx(period_event, PeriodTimeoutMs, FALSE);
            if (wait == WAIT_OBJECT_0) {
                missed_periods = 0;
                if (!RenderPeriod()) {
                    live = false; // Spatial sound off or device lost: keep the guest's clock.
                }
            } else if (recover_output.load(std::memory_order_relaxed) &&
                       ++missed_periods >= StalledPeriods) {
                // The guest's audio stops with the periods: pace it as if the stream were gone.
                LOG_ERROR(Audio_Sink,
                          "Spatial sound: no period for {} ms; using timed silent output",
                          missed_periods * PeriodTimeoutMs);
                live = false;
            }
            if (!live) {
                missed_periods = 0;
                recovery_attempts = 0;
                silent_since = Clock::now();
                next_try = silent_since + std::chrono::seconds{1};
                pacer.Reset();
            }
            continue;
        }
        {
            std::scoped_lock lock{mutex};
            MixStreams(FallbackFrames);
        }
        pacer.Wait(FallbackFrames);
        if (!recover_output.load(std::memory_order_relaxed) || Clock::now() < next_try) {
            continue;
        }
        if (TryRecover(Clock::now() - silent_since)) {
            live = true;
            continue;
        }
        // 1 s, 2 s, then every 5 s: a stream that stays gone costs little.
        next_try = Clock::now() + std::chrono::seconds{recovery_attempts < 3   ? 1
                                                       : recovery_attempts < 6 ? 2
                                                                               : 5};
    }
    if (SUCCEEDED(com_result)) {
        CoUninitialize();
    }
}

bool SpatialSink::RenderPeriod() {
    UINT32 dynamic_objects{};
    UINT32 frames{};
    const HRESULT result = render_stream->BeginUpdatingAudioObjects(&dynamic_objects, &frames);
    if (FAILED(result)) {
        LOG_ERROR(Audio_Sink,
                  "Spatial sound: update failed (HRESULT {:#010x}); using timed silent output",
                  static_cast<u32>(result));
        return false;
    }
    frames = std::min(frames, max_frames);
    // audio_follow_display: as many guest frames as the display's pace asks for this period.
    u32 guest_frames = frames;
    double rate = Common::DisplayClock::AudioRate();
    // audio_wait_frames: none of them while the picture stands still, fewer to make up for less.
    using Play = Common::FrameLag::Play;
    Play play = Play::On;
    u32 longer = 0; // samples the sound may add by repeating itself
    if (Common::audio_waits_for_frames.load(std::memory_order_relaxed)) {
        if (const double lagging = Common::frame_lag.Rate(); lagging != 1.0) {
            rate = lagging;
        }
        const auto step = Common::frame_lag.Period(Common::DisplayClock::NowNs(),
                                                   static_cast<s64>(frames) * 1'000'000'000 /
                                                       static_cast<s64>(TargetSampleRate));
        play = step.play;
        longer = static_cast<u32>(std::clamp<s64>(
            step.longer_ns * static_cast<s64>(TargetSampleRate) / 1'000'000'000, 0,
            decltype(stretch)::LONGEST));
        LogFrameWaits();
        if (play == Play::Silence) {
            for (const auto& object : bed) {
                BYTE* buffer{};
                UINT32 bytes{};
                if (SUCCEEDED(object->GetBuffer(&buffer, &bytes))) {
                    std::memset(buffer, 0, bytes);
                }
            }
            history.fill(0.0F);
            history_before.fill(0.0F);
            static_cast<void>(render_stream->EndUpdatingAudioObjects());
            return true;
        }
    }
    if (rate != 1.0 && frames != 0) {
        const double wanted = rate_carry + static_cast<double>(frames) * rate;
        guest_frames = std::clamp<u32>(static_cast<u32>(wanted), 1, max_frames);
        rate_carry = wanted - static_cast<double>(guest_frames);
    } else {
        rate_carry = 0.0;
    }
    {
        std::scoped_lock lock{mutex};
        if (Common::audio_waits_for_frames.load(std::memory_order_relaxed)) {
            const u32 added = stretch.Render(planes.data(), max_frames, guest_frames, longer,
                                             [this](u32 count) { MixStreams(count); });
            if (added != 0) {
                Common::frame_lag.Longer(static_cast<s64>(added) * 1'000'000'000 /
                                         static_cast<s64>(TargetSampleRate));
            }
        } else {
            MixStreams(guest_frames);
        }
    }
    float* source = planes.data();
    if (guest_frames != frames) {
        Resample(guest_frames, frames);
        source = resampled.data();
    } else if (guest_frames != 0) {
        for (std::size_t channel = 0; channel < history.size(); ++channel) {
            const float* const plane = planes.data() + channel * max_frames;
            history_before[channel] = guest_frames > 1 ? plane[guest_frames - 2] : history[channel];
            history[channel] = plane[guest_frames - 1];
        }
    }
    if (play == Play::FadeOut || play == Play::FadeIn) {
        for (std::size_t channel = 0; channel < bed.size(); ++channel) {
            float* const plane = source + channel * max_frames;
            for (u32 k = 0; k < frames; ++k) {
                const float in = static_cast<float>(k + 1) / static_cast<float>(frames);
                plane[k] *= play == Play::FadeIn ? in : 1.0F - in;
            }
        }
    }
    guest_frames_played += guest_frames;
    device_frames_played += frames;
    if (const auto now = std::chrono::steady_clock::now();
        play == Play::On && Common::DisplayClock::AudioRate() != 1.0 &&
        now - rate_logged >= std::chrono::minutes{1}) {
        rate_logged = now;
        LOG_INFO(Audio_Sink,
                 "Spatial sound: guest audio played at {:.5f} of the device rate to follow the "
                 "display ({} guest frames in {} device frames since the last line)",
                 rate, guest_frames_played, device_frames_played);
        guest_frames_played = 0;
        device_frames_played = 0;
    }
    for (std::size_t channel = 0; channel < bed.size(); ++channel) {
        BYTE* buffer{};
        UINT32 bytes{};
        if (SUCCEEDED(bed[channel]->GetBuffer(&buffer, &bytes))) {
            Surround::WritePlane(
                std::span<const float>{source + channel * max_frames, frames},
                std::span<float>{reinterpret_cast<float*>(buffer), bytes / sizeof(float)});
        }
    }
    static_cast<void>(render_stream->EndUpdatingAudioObjects());
    return true;
}

void SpatialSink::LogFrameWaits() {
    const auto now = std::chrono::steady_clock::now();
    if (now - waits_logged < std::chrono::seconds{30}) {
        return;
    }
    waits_logged = now;
    if (const auto totals = Common::frame_lag.TakeTotals();
        totals.holds != 0 || totals.slowed_ns != 0 || totals.hurried != 0 ||
        totals.repeats != 0) {
        LOG_INFO(Audio_Sink,
                 "Sound waited for the picture {} times, {} ms, made up {} ms by {} repeats and {} ms "
                 "by its speed; {} frames shown shorter to catch up; the picture was {} ms behind at "
                 "most, and the sound heard over 45 ms ahead for {} ms",
                 totals.holds, totals.held_ns / 1'000'000, totals.repeated_ns / 1'000'000,
                 totals.repeats, totals.slowed_ns / 1'000'000, totals.hurried,
                 totals.most_behind_ns / 1'000'000, totals.apart_ns / 1'000'000);
    }
}

void SpatialSink::Resample(const u32 guest_frames, const u32 device_frames) {
    // Device frame k sits at guest position (k + 1) * guest / device - 1, -1 being the previous
    // period's last frame: the last device frame is the last guest frame, so periods join. Four
    // point (Catmull-Rom) interpolation: linear dulled high frequencies by up to 2 dB as the
    // position's fraction swept 0-1 about 48 times a second.
    const double step = static_cast<double>(guest_frames) / static_cast<double>(device_frames);
    const s64 last = static_cast<s64>(guest_frames) - 1;
    for (std::size_t channel = 0; channel < history.size(); ++channel) {
        const float* const in = planes.data() + channel * max_frames;
        float* const out = resampled.data() + channel * max_frames;
        const auto sample = [&](s64 index) {
            if (index < -1) {
                return history_before[channel];
            }
            if (index < 0) {
                return history[channel];
            }
            return in[index > last ? last : index];
        };
        for (u32 k = 0; k < device_frames; ++k) {
            const double position = static_cast<double>(k + 1) * step - 1.0;
            const s64 index = static_cast<s64>(std::floor(position));
            const float t = static_cast<float>(position - static_cast<double>(index));
            const float x0 = sample(index - 1);
            const float x1 = sample(index);
            const float x2 = sample(index + 1);
            const float x3 = sample(index + 2);
            out[k] = x1 + 0.5F * t *
                              (x2 - x0 +
                               t * (2.0F * x0 - 5.0F * x1 + 4.0F * x2 - x3 +
                                    t * (3.0F * (x1 - x2) + x3 - x0)));
        }
        history_before[channel] = guest_frames > 1 ? in[last - 1] : history[channel];
        history[channel] = in[last];
    }
}

void SpatialSink::MixStreams(const u32 frames) {
    std::fill(planes.begin(), planes.end(), 0.0F);
    const std::span<s16> period{scratch.data(), std::size_t{frames} * Surround::GameChannels};
    for (const auto& stream : sink_streams) {
        if (stream->GetStreamType() == StreamType::In || stream->IsPaused()) {
            continue;
        }
        stream->ProcessAudioOutAndRender(period, frames);
        Surround::AccumulateInterleaved(period, Surround::GameChannels, frames, planes, max_frames);
    }
}

void SpatialSink::StopRendering() {
    output_watch.reset();
    if (render_thread.joinable()) {
        render_thread.request_stop();
        render_thread.join();
    }
    ReleaseRenderStream();
    if (period_event != nullptr) {
        CloseHandle(period_event);
        period_event = nullptr;
    }
}

SinkStream* SpatialSink::AcquireSinkStream(Core::System& system, const u32 system_channels_,
                                           const std::string& name, const StreamType type) {
    std::scoped_lock lock{mutex};
    system_channels = system_channels_;
    SinkStreamPtr stream;
    if (type == StreamType::In) {
        stream = std::make_unique<NullSinkStreamImpl>(system, type);
        stream->SetSystemChannels(system_channels_);
    } else {
        if (!render_attempted) {
            static_cast<void>(StartRendering());
        }
        stream = std::make_unique<SpatialSinkStream>(system, system_channels_, name, type);
    }
    stream->SetDeviceVolume(device_volume);
    auto* result = stream.get();
    sink_streams.emplace_back(std::move(stream));
    return result;
}

void SpatialSink::CloseStream(SinkStream* stream) {
    std::scoped_lock lock{mutex};
    const auto it = std::find_if(sink_streams.begin(), sink_streams.end(),
                                 [stream](const auto& item) { return item.get() == stream; });
    if (it != sink_streams.end()) {
        sink_streams.erase(it);
    }
}

void SpatialSink::CloseStreams() {
    std::vector<SinkStreamPtr> streams;
    {
        std::scoped_lock lock{mutex};
        streams.swap(sink_streams);
    }
    streams.clear();
}

f32 SpatialSink::GetDeviceVolume() const {
    return device_volume;
}

void SpatialSink::SetDeviceVolume(const f32 volume) {
    std::scoped_lock lock{mutex};
    device_volume = volume;
    for (auto& stream : sink_streams) {
        stream->SetDeviceVolume(volume);
    }
}

void SpatialSink::SetSystemVolume(const f32 volume) {
    std::scoped_lock lock{mutex};
    for (auto& stream : sink_streams) {
        stream->SetSystemVolume(volume);
    }
}

} // namespace AudioCore::Sink
