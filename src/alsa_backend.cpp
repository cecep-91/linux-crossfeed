#include "alsa_backend.hpp"
#include <iostream>
#include <vector>

namespace crossfeed {

AlsaBackend::AlsaBackend() = default;

AlsaBackend::~AlsaBackend() {
    cleanup();
}

std::vector<SinkDevice> AlsaBackend::list_sinks() {
    std::vector<SinkDevice> list;
    void** hints;
    if (snd_device_name_hint(-1, "pcm", &hints) < 0) {
        return list;
    }

    for (void** n = hints; *n != nullptr; ++n) {
        char* name = snd_device_name_get_hint(*n, "NAME");
        char* desc = snd_device_name_get_hint(*n, "DESC");
        char* ioid = snd_device_name_get_hint(*n, "IOID");

        if (name && (!ioid || std::string(ioid) == "Output")) {
            SinkDevice s;
            s.name = name;
            s.description = desc ? desc : name;
            list.push_back(s);
        }
        if (name) free(name);
        if (desc) free(desc);
        if (ioid) free(ioid);
    }
    snd_device_name_free_hint(hints);
    return list;
}

bool AlsaBackend::set_hw_params(snd_pcm_t* pcm, uint32_t& rate, uint32_t& frames) {
    snd_pcm_hw_params_t* params;
    snd_pcm_hw_params_alloca(&params);

    if (snd_pcm_hw_params_any(pcm, params) < 0) return false;
    if (snd_pcm_hw_params_set_access(pcm, params, SND_PCM_ACCESS_RW_INTERLEAVED) < 0) return false;
    if (snd_pcm_hw_params_set_format(pcm, params, SND_PCM_FORMAT_FLOAT_LE) < 0) return false;
    if (snd_pcm_hw_params_set_channels(pcm, params, 2) < 0) return false;

    unsigned int hw_rate = rate;
    if (snd_pcm_hw_params_set_rate_near(pcm, params, &hw_rate, nullptr) < 0) return false;
    rate = hw_rate;

    snd_pcm_uframes_t period_size = frames;
    if (snd_pcm_hw_params_set_period_size_near(pcm, params, &period_size, nullptr) < 0) return false;
    frames = static_cast<uint32_t>(period_size);

    snd_pcm_uframes_t buf_size = period_size * 4;
    if (snd_pcm_hw_params_set_buffer_size_near(pcm, params, &buf_size) < 0) return false;

    if (snd_pcm_hw_params(pcm, params) < 0) return false;
    return true;
}

void AlsaBackend::configure_capture(const std::string& device) {
    capture_device_ = device;
}

bool AlsaBackend::init(CrossfeedDSP* dsp, const std::string& target_sink, uint32_t sample_rate, uint32_t buffer_frames) {
    cleanup();
    stop_requested_.store(false, std::memory_order_release);
    if (!dsp || buffer_frames == 0 || buffer_frames > 65536) return false;

    dsp_ = dsp;
    requested_target_ = target_sink.empty() ? "auto" : target_sink;
    sample_rate_ = sample_rate;
    buffer_frames_ = buffer_frames;

    if (!target_sink.empty() && target_sink != "auto") {
        out_device_ = target_sink;
    } else {
        out_device_ = "default";
    }

    in_device_ = capture_device_.empty() ? "default" : capture_device_;
    if (in_device_ == "default") {
        std::cerr << "[crossfeed] ALSA warning: capturing from 'default' is usually a microphone, "
                     "not the system mix. For system audio, load the snd-aloop kernel module, have "
                     "applications play to hw:Loopback,1,0 and run with --alsa-in hw:Loopback,1,1.\n";
    }

    uint32_t capture_rate = sample_rate_;
    uint32_t capture_frames = buffer_frames_;
    uint32_t playback_rate = sample_rate_;
    uint32_t playback_frames = buffer_frames_;

    if (snd_pcm_open(&capture_handle_, in_device_.c_str(), SND_PCM_STREAM_CAPTURE, 0) < 0) {
        std::cerr << "[crossfeed] ALSA: Failed to open capture device " << in_device_ << std::endl;
        return false;
    }

    if (!set_hw_params(capture_handle_, capture_rate, capture_frames)) {
        std::cerr << "[crossfeed] ALSA: Failed to set capture hw params." << std::endl;
        cleanup();
        return false;
    }

    if (snd_pcm_open(&playback_handle_, out_device_.c_str(), SND_PCM_STREAM_PLAYBACK, 0) < 0) {
        std::cerr << "[crossfeed] ALSA: Failed to open playback device " << out_device_ << std::endl;
        cleanup();
        return false;
    }

    if (!set_hw_params(playback_handle_, playback_rate, playback_frames)) {
        std::cerr << "[crossfeed] ALSA: Failed to set playback hw params." << std::endl;
        cleanup();
        return false;
    }

    if (!alsa_rates_match(capture_rate, playback_rate)) {
        std::cerr << "[crossfeed] ALSA: capture negotiated " << capture_rate << " Hz but playback "
                  << playback_rate << " Hz. Refusing to run pitch-shifted; choose devices that "
                     "share a rate or set --rate accordingly.\n";
        cleanup();
        return false;
    }
    sample_rate_ = playback_rate;
    const uint32_t chosen_frames = playback_frames > 0 ? playback_frames : buffer_frames;
    buffer_frames_ = std::clamp(chosen_frames, 1u, 65536u);

    const auto req = dsp_->get_requested_params();
    if (!dsp_->set_all_params(static_cast<float>(sample_rate_), req.level_db, req.freq_hz,
                              req.delay_us, req.enabled, req.limiter)) {
        std::cerr << "[crossfeed] ALSA: Negotiated rate " << sample_rate_
                  << " Hz is outside supported DSP range (8000-192000 Hz)." << std::endl;
        cleanup();
        return false;
    }
    return true;
}

bool AlsaBackend::run() {
    if (!capture_handle_ || !playback_handle_ || !dsp_) return false;
    if (stop_requested_.load(std::memory_order_acquire)) {
        cleanup();
        return true;
    }

    running_.store(true, std::memory_order_release);
    std::cout << "[crossfeed] ALSA audio loop running (" << sample_rate_ << " Hz, " << buffer_frames_ << " frames)..." << std::endl;

    std::vector<float> in_buf(buffer_frames_ * 2);
    std::vector<float> out_buf(buffer_frames_ * 2);
    bool fatal_error = false;
    bool wait_supported = true;

    while (!stop_requested_.load(std::memory_order_acquire)) {
        if (wait_supported) {
            if (snd_pcm_state(capture_handle_) == SND_PCM_STATE_PREPARED) {
                if (snd_pcm_start(capture_handle_) < 0) {
                    wait_supported = false;
                }
            }
            if (wait_supported) {
                const int wrc = snd_pcm_wait(capture_handle_, 100);
                if (wrc == 0) continue;
                if (wrc < 0) {
                    if (wrc == -EAGAIN || wrc == -EINTR) continue;
                    const int rec = snd_pcm_recover(capture_handle_, wrc, 1);
                    if (rec < 0) {
                        if (!stop_requested_.load(std::memory_order_acquire)) {
                            std::cerr << "[crossfeed] ALSA capture wait error: " << snd_strerror(rec) << std::endl;
                            fatal_error = true;
                        }
                        break;
                    }
                    continue;
                }
            }
        }

        snd_pcm_sframes_t r = snd_pcm_readi(capture_handle_, in_buf.data(), buffer_frames_);
        if (r < 0) {
            if (r == -EAGAIN || r == -EINTR) continue;
            const int rec = snd_pcm_recover(capture_handle_, static_cast<int>(r), 1);
            if (rec < 0) {
                if (!stop_requested_.load(std::memory_order_acquire)) {
                    std::cerr << "[crossfeed] ALSA read error: " << snd_strerror(rec) << std::endl;
                    fatal_error = true;
                }
                break;
            }
            continue;
        }
        if (r == 0) continue;

        dsp_->process_interleaved(in_buf.data(), out_buf.data(), static_cast<size_t>(r));

        snd_pcm_sframes_t written = 0;
        while (written < r && !stop_requested_.load(std::memory_order_acquire)) {
            snd_pcm_sframes_t w = snd_pcm_writei(
                playback_handle_, out_buf.data() + static_cast<size_t>(written) * 2,
                static_cast<snd_pcm_uframes_t>(r - written));
            if (w < 0) {
                if (w == -EINTR) continue;
                if (w == -EAGAIN) {
                    (void)snd_pcm_wait(playback_handle_, 50);
                    continue;
                }
                const int rec = snd_pcm_recover(playback_handle_, static_cast<int>(w), 1);
                if (rec < 0) {
                    if (!stop_requested_.load(std::memory_order_acquire)) {
                        std::cerr << "[crossfeed] ALSA write error: " << snd_strerror(rec) << std::endl;
                        fatal_error = true;
                    }
                    break;
                }
                continue;
            }
            if (w == 0) {
                (void)snd_pcm_wait(playback_handle_, 50);
                continue;
            }
            written += w;
        }
        if (fatal_error) break;
    }

    running_.store(false, std::memory_order_release);
    cleanup();
    return !fatal_error || stop_requested_.load(std::memory_order_acquire);
}

void AlsaBackend::stop() {
    stop_requested_.store(true, std::memory_order_release);
}

void AlsaBackend::cleanup() {
    running_.store(false, std::memory_order_release);
    if (playback_handle_) {
        snd_pcm_drop(playback_handle_);
        snd_pcm_close(playback_handle_);
        playback_handle_ = nullptr;
    }
    if (capture_handle_) {
        snd_pcm_drop(capture_handle_);
        snd_pcm_close(capture_handle_);
        capture_handle_ = nullptr;
    }
}

} // namespace crossfeed
