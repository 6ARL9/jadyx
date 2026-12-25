// SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <chrono>

#include <array>
#include <atomic>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include <wrl/client.h>
#include <spatialaudioclient.h>

#include "audio_core/sink/sink.h"
#include "audio_core/sink/sound_stretch.h"
#include "audio_core/sink/surround_layout.h"
#include "common/polyfill_thread.h"

namespace AudioCore::Sink {

class DefaultOutputWatch;

/// Output through the Windows spatial sound API, used when the console (or PC) has Dolby Atmos,
/// Windows Sonic or DTS on. Those formats leave the plain endpoint in stereo, so XAudio2 alone
/// would never see surround: here the games get 5.1 and each channel becomes a speaker object
/// that the system renders to Atmos or Sonic. Every stream is mixed by one render thread paced
/// by the system's period event; if the spatial stream fails, it keeps pacing in silence.
class SpatialSink final : public Sink {
public:
    /// nullptr when no spatial format is on: the caller then uses XAudio2.
    static std::unique_ptr<SpatialSink> TryCreate();
    ~SpatialSink() override;

    SinkStream* AcquireSinkStream(Core::System& system, u32 system_channels,
                                  const std::string& name, StreamType type) override;
    void CloseStream(SinkStream* stream) override;
    void CloseStreams() override;
    f32 GetDeviceVolume() const override;
    void SetDeviceVolume(f32 volume) override;
    void SetSystemVolume(f32 volume) override;

private:
    SpatialSink(Microsoft::WRL::ComPtr<ISpatialAudioClient> client_, bool com_initialized_);

    bool StartRendering(); ///< Lazily, with the first output stream; callers hold `mutex`.
    /// Activates and starts the render stream and its bed objects on `client`; on failure
    /// nothing is left open. `period_frames` gets the stream's largest period.
    HRESULT OpenRenderStream(u32& period_frames);
    void ReleaseRenderStream();
    /// planes, resampled and scratch for periods of max_frames.
    void SizeBuffers();
    /// On the render thread, while silent: a fresh client and stream. True when they play.
    bool TryRecover(std::chrono::steady_clock::duration silent_for);
    void RenderLoop(std::stop_token stop_token);
    bool RenderPeriod();
    void MixStreams(u32 frames); ///< Callers hold `mutex`.
    void StopRendering();

    mutable std::mutex mutex;
    std::vector<SinkStreamPtr> sink_streams;
    Microsoft::WRL::ComPtr<ISpatialAudioClient> client;
    Microsoft::WRL::ComPtr<ISpatialAudioObjectRenderStream> render_stream;
    std::array<Microsoft::WRL::ComPtr<ISpatialAudioObject>, Surround::GameChannels> bed;
    HANDLE period_event{};
    u32 max_frames{};
    std::vector<float> planes;  ///< GameChannels planes of max_frames; sized once at start.
    std::vector<s16> scratch;   ///< One stream's interleaved 5.1 for a period; sized once.
    /// The device's frames when the guest's are played at Common::DisplayClock::AudioRate():
    /// GameChannels planes of max_frames, linearly interpolated from `planes`.
    std::vector<float> resampled;
    std::array<float, Surround::GameChannels> history{};        ///< Each plane's last guest frame,
    std::array<float, Surround::GameChannels> history_before{}; ///< and the one before it.
    SoundStretch<Surround::GameChannels> stretch; ///< audio_wait_frames: repeats of the sound.
    double rate_carry{};       ///< The fraction of a guest frame owed to the next period.
    u64 guest_frames_played{}; ///< Guest and device frames since the last log line.
    u64 device_frames_played{};
    std::chrono::steady_clock::time_point rate_logged{};
    std::chrono::steady_clock::time_point waits_logged{};
    void Resample(u32 guest_frames, u32 device_frames);
    /// audio_wait_frames: how much the sound waited, every half minute.
    void LogFrameWaits();
    bool render_attempted{};
    u32 recovery_attempts{}; ///< Since the stream was last lost (render thread).
    u32 recoveries{};        ///< Times the stream came back this run (render thread).
    std::atomic<bool> output_changed{}; ///< Set by output_watch, taken by the render thread.
    std::unique_ptr<DefaultOutputWatch> output_watch;
    bool com_initialized{}; ///< By TryCreate's thread; released there, as XAudio2Sink does.
    unsigned long com_thread_id{};
    std::jthread render_thread;
};

} // namespace AudioCore::Sink
