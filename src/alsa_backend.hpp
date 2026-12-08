#pragma once

#include "audio_backend.hpp"
#include <alsa/asoundlib.h>
#include <atomic>
#include <string>

namespace crossfeed {

// A capture/playback pair is usable only when both handles negotiated the
// exact same rate; anything else pitch-shifts the audio silently. Header-only
// so tests can verify it without linking libasound.
inline bool alsa_rates_match(uint32_t capture_rate, uint32_t playback_rate) noexcept {
    return capture_rate != 0 && capture_rate == playback_rate;
}

class AlsaBackend : public AudioBackend {
public:
    AlsaBackend();
    ~AlsaBackend() override;

    bool init(CrossfeedDSP* dsp, const std::string& target_sink, uint32_t sample_rate, uint32_t buffer_frames) override;
    bool run() override;
    void stop() override;
    void configure_capture(const std::string& device) override;

    std::string get_backend_name() const override { return "ALSA Direct PCM"; }
    std::string get_active_target() const override { return out_device_; }
    std::string get_requested_target() const override { return requested_target_; }
    uint32_t get_sample_rate() const override { return sample_rate_; }
    uint32_t get_buffer_frames() const override { return buffer_frames_; }
    bool is_running() const override { return running_.load(); }

    std::vector<SinkDevice> list_sinks() override;

private:
    bool set_hw_params(snd_pcm_t* pcm, uint32_t& rate, uint32_t& frames);
    void cleanup();

    CrossfeedDSP* dsp_ = nullptr;
    std::string requested_target_ = "auto";
    std::string capture_device_ = "default";
    std::string in_device_ = "default";
    std::string out_device_ = "default";
    uint32_t sample_rate_ = 48000;
    uint32_t buffer_frames_ = 256;

    snd_pcm_t* capture_handle_ = nullptr;
    snd_pcm_t* playback_handle_ = nullptr;

    std::atomic<bool> running_{false};
    std::atomic<bool> stop_requested_{false};
};

} // namespace crossfeed
