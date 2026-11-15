#include "dsp.hpp"
#include "audio_math.hpp"
#include <algorithm>
#include <cstring>

namespace crossfeed {

constexpr double PI = 3.14159265358979323846;

// Catmull-Rom interpolation between p1..p2 with neighbors p0/p3; can overshoot
// the endpoints, which is exactly what a cheap true-peak estimate needs.
static inline float catmull_rom(float p0, float p1, float p2, float p3, float t) noexcept {
    const float t2 = t * t, t3 = t2 * t;
    return 0.5f * ((2.0f * p1) + (-p0 + p2) * t +
                   (2.0f * p0 - 5.0f * p1 + 4.0f * p2 - p3) * t2 +
                   (-p0 + 3.0f * p1 - 3.0f * p2 + p3) * t3);
}

// Slide a 4-sample signal history by one sample.
static inline void tp_push4(float* history, float sample) noexcept {
    history[0] = history[1];
    history[1] = history[2];
    history[2] = history[3];
    history[3] = sample;
}

// True-peak estimate over one history: the endpoints of the p1..p2 segment
// plus three interpolated phases (4x oversampling). Called with a complete
// 4-sample window only.
static inline float tp_segment(const float* h) noexcept {
    float peak = std::max(std::abs(h[1]), std::max(std::abs(h[2]), std::abs(h[3])));
    for (int phase = 1; phase <= 3; ++phase)
        peak = std::max(peak, std::abs(catmull_rom(h[0], h[1], h[2], h[3], phase * 0.25f)));
    return peak;
}

CrossfeedDSP::CrossfeedDSP() {
    recompute_coeffs(control_params_);
    requested_params_ = control_params_;
    control_snapshot_.current = control_params_;
    for (auto& p : param_buffers_) p = control_snapshot_;
    pending_snapshot_ = control_snapshot_;
    pending_params_ = control_params_;
}

bool CrossfeedDSP::valid_sample_rate(float rate) noexcept {
    return std::isfinite(rate) && rate >= MIN_SAMPLE_RATE && rate <= MAX_SAMPLE_RATE;
}

bool CrossfeedDSP::normalize_params(FilterParams& p) {
    if (!valid_sample_rate(p.sample_rate) || !std::isfinite(p.level_db) ||
        !std::isfinite(p.freq_hz) || !std::isfinite(p.delay_us) ||
        !std::isfinite(p.phase_apf_hz) || !std::isfinite(p.center_trim_db) ||
        !std::isfinite(p.shadow_hz) || !std::isfinite(p.preamp_db)) return false;
    // Keep distance from the degenerate Nyquist boundary, including at 8 kHz.
    const float ceiling = p.sample_rate * 0.45f;
    p.preamp_db = std::clamp(p.preamp_db, -24.0f, 12.0f);
    p.level_db = std::clamp(p.level_db, MIN_LEVEL_DB, MAX_LEVEL_DB);
    p.freq_hz = std::clamp(p.freq_hz, MIN_FREQ_HZ, std::min(MAX_FREQ_HZ, ceiling));
    p.delay_us = std::clamp(p.delay_us, MIN_DELAY_US, MAX_DELAY_US);
    p.phase_apf_hz = std::clamp(p.phase_apf_hz, MIN_PHASE_APF_HZ, std::min(MAX_PHASE_APF_HZ, ceiling));
    p.center_trim_db = std::clamp(p.center_trim_db, MIN_CENTER_TRIM_DB, MAX_CENTER_TRIM_DB);
    p.shadow_hz = std::clamp(p.shadow_hz, MIN_SHADOW_HZ, std::min(MAX_SHADOW_HZ, ceiling));
    return true;
}

bool CrossfeedDSP::publish_locked(FilterParams p) {
    // An unsupported negotiated rate keeps audio in dry fallback, but must not
    // block control updates: only a valid requested rate moves the control
    // rate, so parameters stay adjustable (at the last valid rate) until the
    // graph negotiates something the DSP can prepare.
    const uint32_t requested = requested_rate_.load(std::memory_order_acquire);
    if (requested != 0 && valid_sample_rate(static_cast<float>(requested)))
        p.sample_rate = static_cast<float>(requested);
    if (!valid_sample_rate(p.sample_rate) || !std::isfinite(p.level_db) ||
        !std::isfinite(p.freq_hz) || !std::isfinite(p.delay_us) ||
        !std::isfinite(p.phase_apf_hz) || !std::isfinite(p.center_trim_db) ||
        !std::isfinite(p.shadow_hz) || !std::isfinite(p.preamp_db)) return false;

    // Preserve pristine target parameters requested by caller
    requested_params_ = p;
    requested_params_.preamp_db = std::clamp(p.preamp_db, -24.0f, 12.0f);
    requested_params_.level_db = std::clamp(p.level_db, MIN_LEVEL_DB, MAX_LEVEL_DB);
    requested_params_.freq_hz = std::clamp(p.freq_hz, MIN_FREQ_HZ, MAX_FREQ_HZ);
    requested_params_.delay_us = std::clamp(p.delay_us, MIN_DELAY_US, MAX_DELAY_US);
    requested_params_.phase_apf_hz = std::clamp(p.phase_apf_hz, MIN_PHASE_APF_HZ, MAX_PHASE_APF_HZ);
    requested_params_.center_trim_db = std::clamp(p.center_trim_db, MIN_CENTER_TRIM_DB, MAX_CENTER_TRIM_DB);
    requested_params_.shadow_hz = std::clamp(p.shadow_hz, MIN_SHADOW_HZ, MAX_SHADOW_HZ);

    if (!normalize_params(p)) return false;
    // A publish that sounds identical (slot stores, meter resets) must not
    // trigger a 20 ms fade between two engines producing the same output.
    const bool audible_change = !same_sound(control_params_, p) ||
        control_params_.sample_rate != p.sample_rate ||
        control_params_.enabled != p.enabled ||
        control_params_.preamp_db != p.preamp_db;
    p.generation = audible_change ? control_params_.generation + 1 : control_params_.generation;
    recompute_coeffs(p);
    for (unsigned slot = 0; slot < 2; ++slot) {
        auto& saved = control_snapshot_.slots[slot];
        saved.sample_rate = p.sample_rate;
        normalize_params(saved);
        recompute_coeffs(saved);
    }
    control_params_ = p;
    control_snapshot_.current = p;
    param_buffers_[write_idx_] = control_snapshot_;
    // Acquire recovers a slot released by the reader; release publishes ours.
    write_idx_ = exchange_idx_.exchange(write_idx_ | DIRTY, std::memory_order_acq_rel) & ~DIRTY;
    return true;
}

bool CrossfeedDSP::set_params(float sample_rate, float level_db, float freq_hz, bool enabled) {
    if (!valid_sample_rate(sample_rate)) return false;
    std::lock_guard<std::mutex> lock(write_mutex_);
    auto p = requested_params_;
    p.sample_rate = sample_rate;
    p.level_db = level_db;
    p.freq_hz = freq_hz;
    p.enabled = enabled;
    return publish_locked(p);
}

bool CrossfeedDSP::set_all_params(float sample_rate, float level_db, float freq_hz,
                                  float delay_us, float phase_apf_hz, float center_trim_db,
                                  float shadow_hz, bool advanced_effects, bool enabled,
                                  bool limiter, bool legacy_voicing) {
    if (!valid_sample_rate(sample_rate)) return false;
    std::lock_guard<std::mutex> lock(write_mutex_);
    auto p = requested_params_;
    p.sample_rate = sample_rate;
    p.level_db = level_db;
    p.freq_hz = freq_hz;
    p.delay_us = delay_us;
    p.phase_apf_hz = phase_apf_hz;
    p.center_trim_db = center_trim_db;
    p.shadow_hz = shadow_hz;
    p.advanced_effects = advanced_effects;
    p.enabled = enabled;
    p.limiter = limiter;
    p.legacy_voicing = legacy_voicing;
    return publish_locked(p);
}

bool CrossfeedDSP::set_numeric(float FilterParams::*field, float value) {
    std::lock_guard<std::mutex> lock(write_mutex_);
    auto p = requested_params_;
    p.*field = value;
    return publish_locked(p);
}

bool CrossfeedDSP::set_level_db(float value) {
    return set_numeric(&FilterParams::level_db, value);
}

bool CrossfeedDSP::set_freq_hz(float value) {
    return set_numeric(&FilterParams::freq_hz, value);
}

bool CrossfeedDSP::set_delay_us(float value) {
    return set_numeric(&FilterParams::delay_us, value);
}

bool CrossfeedDSP::set_phase_apf_hz(float value) {
    return set_numeric(&FilterParams::phase_apf_hz, value);
}

bool CrossfeedDSP::set_center_trim_db(float value) {
    return set_numeric(&FilterParams::center_trim_db, value);
}

bool CrossfeedDSP::set_shadow_hz(float value) {
    return set_numeric(&FilterParams::shadow_hz, value);
}

void CrossfeedDSP::set_enabled(bool value) {
    std::lock_guard<std::mutex> lock(write_mutex_);
    auto p = requested_params_;
    p.enabled = value;
    publish_locked(p);
}

void CrossfeedDSP::set_advanced_effects(bool value) {
    std::lock_guard<std::mutex> lock(write_mutex_);
    auto p = requested_params_;
    p.advanced_effects = value;
    publish_locked(p);
}

void CrossfeedDSP::set_limiter(bool value) {
    std::lock_guard<std::mutex> lock(write_mutex_);
    auto p = requested_params_;
    p.limiter = value;
    publish_locked(p);
}

FilterParams CrossfeedDSP::get_params() const {
    std::lock_guard<std::mutex> lock(write_mutex_);
    return control_params_;
}

bool CrossfeedDSP::get_limiter() const { return get_params().limiter; }

FilterParams CrossfeedDSP::get_requested_params() const {
    std::lock_guard<std::mutex> lock(write_mutex_);
    return requested_params_;
}

float CrossfeedDSP::get_level_db() const { return get_params().level_db; }

float CrossfeedDSP::get_freq_hz() const { return get_params().freq_hz; }

float CrossfeedDSP::get_delay_us() const { return get_params().delay_us; }

float CrossfeedDSP::get_phase_apf_hz() const { return get_params().phase_apf_hz; }

float CrossfeedDSP::get_center_trim_db() const { return get_params().center_trim_db; }

float CrossfeedDSP::get_shadow_hz() const { return get_params().shadow_hz; }

float CrossfeedDSP::get_sample_rate() const { return get_params().sample_rate; }

bool CrossfeedDSP::get_advanced_effects() const { return get_params().advanced_effects; }

bool CrossfeedDSP::is_enabled() const { return get_params().enabled; }

void CrossfeedDSP::request_sample_rate(uint32_t rate) noexcept {
    requested_rate_.store(rate, std::memory_order_release);
}

bool CrossfeedDSP::service_sample_rate() {
    std::lock_guard<std::mutex> lock(write_mutex_);
    const auto rate = requested_rate_.load(std::memory_order_acquire);
    if (rate == 0 || static_cast<float>(rate) == control_params_.sample_rate) return true;
    if (!valid_sample_rate(static_cast<float>(rate))) return false;
    auto p = requested_params_;
    p.sample_rate = static_cast<float>(rate);
    return publish_locked(p);
}

void CrossfeedDSP::reset() {
    reset_requested_.store(true, std::memory_order_release);
}

void CrossfeedDSP::recompute_coeffs(FilterParams& params) {
    params.preamp_linear = static_cast<float>(std::pow(10.0, params.preamp_db / 20.0));
    params.gain2 = std::pow(10.0f, params.level_db / 20.0f);
    params.trim_linear = std::pow(10.0f, params.center_trim_db / 20.0f);
    params.delay_samples = (params.delay_us / 1000000.0f) * params.sample_rate;
    // Legacy keeps the exact historical computation (bit-identical output).
    // Flat-mono: direct path is a flat tap, and the cross gain is capped so
    // the mono sum stays within +-1.5 dB of unity for ANY cross-path phase
    // (delay, APF, shadow) by the triangle inequality: |1 + X| in
    // [1-x, 1+x] with x <= FLAT_MONO_MAX_CROSS.
    params.cross_gain = params.legacy_voicing
        ? params.gain2
        : std::min(params.gain2, FLAT_MONO_MAX_CROSS);

    if (params.legacy_voicing) {
        double dir_gain_db = FULL_DIR_GAIN * (params.gain2 / FULL_GAIN2);
        compute_lowshelf(params.dir_coeffs, params.sample_rate, params.freq_hz, 0.7071f, dir_gain_db);
    } else {
        params.dir_coeffs = BiquadCoeffs{}; // Flat direct tap, decoupled from blend.
    }
    compute_lowpass(params.cross_coeffs, params.sample_rate, params.freq_hz, 0.5f);
    compute_allpass(params.apf_coeffs, params.sample_rate, params.phase_apf_hz, 0.7071f);
    compute_lowpass(params.shadow_coeffs, params.sample_rate, params.shadow_hz, 0.7071f);
}

void CrossfeedDSP::compute_lowshelf(BiquadCoeffs& out, float sample_rate, float freq, float q, float gain_db) {
    if (!valid_sample_rate(sample_rate) || !std::isfinite(freq) || freq <= 0.0f ||
        freq >= sample_rate * 0.5f || !std::isfinite(q) || q <= 0.0f || !std::isfinite(gain_db)) {
        out = BiquadCoeffs{};
        return;
    }
    double A = std::pow(10.0, static_cast<double>(gain_db) / 40.0);
    double w0 = 2.0f * PI * freq / sample_rate;
    double cos_w = std::cos(w0);
    double sin_w = std::sin(w0);
    double alpha = sin_w / (2.0f * q);
    double sqrtA = std::sqrt(A);

    double a0 = (A + 1.0f) + (A - 1.0f) * cos_w + 2.0f * sqrtA * alpha;
    if (std::abs(a0) < 1e-9f) {
        out = BiquadCoeffs{};
        return;
    }
    double inv_a0 = 1.0f / a0;

    out.b0 = (A * ((A + 1.0f) - (A - 1.0f) * cos_w + 2.0f * sqrtA * alpha)) * inv_a0;
    out.b1 = (2.0f * A * ((A - 1.0f) - (A + 1.0f) * cos_w)) * inv_a0;
    out.b2 = (A * ((A + 1.0f) - (A - 1.0f) * cos_w - 2.0f * sqrtA * alpha)) * inv_a0;
    out.a1 = (-2.0f * ((A - 1.0f) + (A + 1.0f) * cos_w)) * inv_a0;
    out.a2 = ((A + 1.0f) + (A - 1.0f) * cos_w - 2.0f * sqrtA * alpha) * inv_a0;
}

void CrossfeedDSP::compute_lowpass(BiquadCoeffs& out, float sample_rate, float freq, float q) {
    if (!valid_sample_rate(sample_rate) || !std::isfinite(freq) || freq <= 0.0f ||
        freq >= sample_rate * 0.5f || !std::isfinite(q) || q <= 0.0f) {
        out = BiquadCoeffs{};
        return;
    }
    double w0 = 2.0f * PI * freq / sample_rate;
    double cos_w = std::cos(w0);
    double sin_w = std::sin(w0);
    double alpha = sin_w / (2.0f * q);

    double a0 = 1.0f + alpha;
    if (std::abs(a0) < 1e-9f) {
        out = BiquadCoeffs{};
        return;
    }
    double inv_a0 = 1.0f / a0;

    out.b0 = ((1.0f - cos_w) * 0.5f) * inv_a0;
    out.b1 = (1.0f - cos_w) * inv_a0;
    out.b2 = ((1.0f - cos_w) * 0.5f) * inv_a0;
    out.a1 = (-2.0f * cos_w) * inv_a0;
    out.a2 = (1.0f - alpha) * inv_a0;
}

void CrossfeedDSP::compute_allpass(BiquadCoeffs& out, float sample_rate, float freq, float q) {
    if (!valid_sample_rate(sample_rate) || !std::isfinite(freq) || freq <= 0.0f ||
        freq >= sample_rate * 0.5f || !std::isfinite(q) || q <= 0.0f) {
        out = BiquadCoeffs{};
        return;
    }
    double w0 = 2.0f * PI * freq / sample_rate;
    double cos_w = std::cos(w0);
    double sin_w = std::sin(w0);
    double alpha = sin_w / (2.0f * q);

    double a0 = 1.0f + alpha;
    if (std::abs(a0) < 1e-9f) {
        out = BiquadCoeffs{};
        return;
    }
    double inv_a0 = 1.0f / a0;

    out.b0 = (1.0f - alpha) * inv_a0;
    out.b1 = (-2.0f * cos_w) * inv_a0;
    out.b2 = 1.0f;
    out.a1 = (-2.0f * cos_w) * inv_a0;
    out.a2 = (1.0f - alpha) * inv_a0;
}


void CrossfeedDSP::Engine::reset(const FilterParams& p) noexcept {
    dir_l.reset(); dir_r.reset(); cross_l.reset(); cross_r.reset();
    apf_l.reset(); apf_r.reset(); shadow_l.reset(); shadow_r.reset();
    delay_l.reset(); delay_r.reset();
    params = p;
    delay_samples = p.delay_samples;
    delay_step = 0.0f;
    delay_remaining = 0;
}

void CrossfeedDSP::Engine::retarget(const FilterParams& p) noexcept {
    params = p;
    delay_remaining = std::max(1u, static_cast<unsigned>(p.sample_rate * TRANSITION_SECONDS));
    delay_step = (p.delay_samples - delay_samples) / static_cast<float>(delay_remaining);
}

void CrossfeedDSP::Engine::process(float l, float r, float& out_l, float& out_r) noexcept {
    if (delay_remaining > 0) {
        delay_samples += delay_step;
        if (--delay_remaining == 0) delay_samples = params.delay_samples;
    }
    const float dl = dir_l.process(l, params.dir_coeffs);
    const float dr = dir_r.process(r, params.dir_coeffs);
    const float cl = cross_l.process(l, params.cross_coeffs);
    const float cr = cross_r.process(r, params.cross_coeffs);
    // Keep histories warm even in pure/bypass mode, so enabling a stage never
    // replays stale samples from the last time it was used.
    delay_l.write(apf_l.process(shadow_l.process(cl, params.shadow_coeffs), params.apf_coeffs));
    delay_r.write(apf_r.process(shadow_r.process(cr, params.shadow_coeffs), params.apf_coeffs));
    if (!params.enabled) {
        // Bypass follows the processed path's active output trim. Pure mode
        // has no trim on either path. Shared preamp is applied by the caller.
        const float trim = params.advanced_effects ? params.trim_linear : 1.0f;
        out_l = l * trim; out_r = r * trim;
    } else if (params.advanced_effects) {
        out_l = (dl + params.cross_gain * delay_r.read(delay_samples)) * params.trim_linear;
        out_r = (dr + params.cross_gain * delay_l.read(delay_samples)) * params.trim_linear;
    } else {
        out_l = dl + params.cross_gain * cr;
        out_r = dr + params.cross_gain * cl;
    }
}

bool CrossfeedDSP::begin_block() noexcept {
    if (exchange_idx_.load(std::memory_order_acquire) & DIRTY) {
        read_idx_ = exchange_idx_.exchange(read_idx_, std::memory_order_acq_rel) & ~DIRTY;
        pending_snapshot_ = param_buffers_[read_idx_];
        pending_params_ = pending_snapshot_.current;
    }
    if (meter_revision_ != pending_snapshot_.meter_reset) {
        meters_ = ListeningStatus{};
        env_in_l_ = env_in_r_ = env_out_l_ = env_out_r_ = 0.0f;
        meter_revision_ = pending_snapshot_.meter_reset;
    }
    const bool reset = reset_requested_.exchange(false, std::memory_order_acquire);
    if (reset) {
        // An explicit reset clears the engines below; stale envelope peaks and
        // holds from before it would read as phantom levels in telemetry. The
        // fault latches (clips, invalid input) report history, not level, and
        // stay put until METERS RESET clears them.
        env_in_l_ = env_in_r_ = env_out_l_ = env_out_r_ = 0.0f;
        meters_.env_in_l = meters_.env_in_r = meters_.env_out_l = meters_.env_out_r = 0.0f;
        meters_.input_hold = meters_.output_hold = 0.0f;
        meters_.hold_in_l = meters_.hold_in_r = 0.0f;
        meters_.hold_out_l = meters_.hold_out_r = 0.0f;
    }
    const uint32_t rate = requested_rate_.load(std::memory_order_acquire);
    if (rate != 0 && pending_params_.sample_rate != static_cast<float>(rate)) {
        // Do not use coefficients or delay histories belonging to another rate.
        awaiting_rate_ = true;
        started_ = false;
        fade_remaining_ = 0;
        // Meters still run on the passthrough path, so the envelope must decay
        // at the rate actually in effect — the prepared rate is stale here and
        // would leave meter_decay_ latched at unity, pinning every envelope at
        // whatever transient came first.
        meter_decay_ = std::max(0.0f, 1.0f - 2.7637f / static_cast<float>(rate));
        return false;
    }
    // Envelope decay of ~24 dB/s as a per-sample multiplier: the first-order
    // expansion of 10^(-24/(20*rate)) needs no pow on this thread.
    meter_decay_ = 1.0f - 2.7637f / pending_params_.sample_rate;
    if (input_reset_pending_) {
        // Sanitization keeps new poison out of the filters; any state the bad
        // data already reached is cleared once, at a block boundary, without
        // disturbing an ongoing fade's parameters.
        input_reset_pending_ = false;
        engines_[active_engine_].reset(engines_[active_engine_].params);
        engines_[1 - active_engine_].reset(engines_[1 - active_engine_].params);
    }
    if (limiter_config_rate_ != pending_params_.sample_rate || reset)
        configure_limiter(pending_params_.sample_rate);
    if (pending_params_.limiter != limiter_on_) {
        // A fresh enable starts from unity gain with an empty hold; rings stay
        // warm, so a peak that entered just before enabling may pass through.
        limiter_on_ = pending_params_.limiter;
        if (limiter_on_) {
            lim_env_ = 1.0f;
            lim_hold_.reset();
        }
    }
    auto& current = engines_[active_engine_];
    if (!started_ || reset || current.params.sample_rate != pending_params_.sample_rate) {
        current.reset(pending_params_);
        started_ = true;
        fade_remaining_ = 0;
        if (awaiting_rate_ && !reset) {
            engines_[1 - active_engine_] = current;
            current.params.enabled = false;
            // Recovery fades from the actual unscaled rate-fallback output.
            current.params.advanced_effects = false;
            current.params.preamp_linear = 1.0f;
            fade_length_ = std::max(1u, static_cast<unsigned>(pending_params_.sample_rate * TRANSITION_SECONDS));
            fade_remaining_ = fade_length_;
        }
        awaiting_rate_ = false;
    } else if (fade_remaining_ == 0 && current.params.generation != pending_params_.generation) {
        auto& next = engines_[1 - active_engine_];
        next = current;
        next.retarget(pending_params_);
        fade_length_ = std::max(1u, static_cast<unsigned>(pending_params_.sample_rate * TRANSITION_SECONDS));
        fade_remaining_ = fade_length_;
    }
    return true;
}

void CrossfeedDSP::configure_limiter(float sample_rate) noexcept {
    unsigned lookahead = static_cast<unsigned>(sample_rate * LIMITER_LOOKAHEAD_SECONDS);
    if (lookahead < 1) lookahead = 1;
    lim_ring_l_.configure(lookahead);
    lim_ring_r_.configure(lookahead);
    lim_hold_.configure(lookahead);
    lim_ring_l_.reset();
    lim_ring_r_.reset();
    std::fill(lim_tp_l_, lim_tp_l_ + 4, 0.0f);
    std::fill(lim_tp_r_, lim_tp_r_ + 4, 0.0f);
    lim_tp_fill_ = 0;
    // The hold turns a crest into a step L samples early; one one-pole with
    // k/L per sample converges as e^-k, so k = 18 leaves ~1e-8 of the step
    // by the time the crest emerges — no exp/pow on the audio thread.
    const float attack = 18.0f / static_cast<float>(lookahead);
    lim_attack_coef_ = attack < 1.0f ? attack : 1.0f;
    const float release = sample_rate * LIMITER_RELEASE_SECONDS;
    lim_release_coef_ = release > 1.0f ? 1.0f / release : 1.0f;
    limiter_config_rate_ = sample_rate;
}

void CrossfeedDSP::process_sample(float l, float r, float& out_l, float& out_r) noexcept {
    engines_[active_engine_].process(l, r, out_l, out_r);
    const float gain = engines_[active_engine_].params.preamp_linear;
    out_l *= gain; out_r *= gain;
    if (fade_remaining_ > 0) {
        float next_l, next_r;
        engines_[1 - active_engine_].process(l, r, next_l, next_r);
        const unsigned next_engine = 1 - active_engine_;
        const float next_gain = engines_[next_engine].params.preamp_linear;
        next_l *= next_gain; next_r *= next_gain;
        const float mix = 1.0f - static_cast<float>(fade_remaining_ - 1) / static_cast<float>(fade_length_);
        out_l += mix * (next_l - out_l);
        out_r += mix * (next_r - out_r);
        if (--fade_remaining_ == 0) active_engine_ = 1 - active_engine_;
    }
    // Stereo-linked lookahead limiter on the post-mix signal (after fades and
    // preamp, so crossfading engines sum before limiting). The delayed samples
    // meet the current, fully-converged envelope: the attack window matches
    // the lookahead, so a peak's required gain is reached before it emerges.
    // Rings and inter-sample histories stay warm even while the stage is off;
    // only envelope math is gated.
    const float lim_delayed_l = lim_ring_l_.process(out_l);
    const float lim_delayed_r = lim_ring_r_.process(out_r);
    tp_push4(lim_tp_l_, out_l);
    tp_push4(lim_tp_r_, out_r);
    if (lim_tp_fill_ < 4) ++lim_tp_fill_;
    if (limiter_on_) {
        float link = std::max(std::abs(out_l), std::abs(out_r));
        if (lim_tp_fill_ >= 4) {
            // The inter-sample estimate of the segment ending one sample ago
            // is complete here; both of its samples have yet to emerge from
            // the ring, so the attack still converges before it is heard.
            link = std::max(link, std::max(tp_segment(lim_tp_l_), tp_segment(lim_tp_r_)));
        }
        const float hold = lim_hold_.process(link);
        const float required = hold > LIMITER_CEILING_LINEAR ? LIMITER_CEILING_LINEAR / hold : 1.0f;
        const float coef = required < lim_env_ ? lim_attack_coef_ : lim_release_coef_;
        lim_env_ += (required - lim_env_) * coef;
        if (lim_env_ < block_limiter_gain_) block_limiter_gain_ = lim_env_;
        out_l = lim_delayed_l * lim_env_;
        out_r = lim_delayed_r * lim_env_;
    }
}

void CrossfeedDSP::process_interleaved(const float* in, float* out, size_t frames) noexcept {
    if (frames == 0) return;
    ScopedDenormals denormals;
    block_input_peak_ = block_output_peak_ = 0;
    block_in_l_ = block_in_r_ = block_out_l_ = block_out_r_ = 0;
    block_tp_in_ = block_tp_out_ = 0;
    block_rms_sum_ = 0;
    block_frames_ = 0;
    block_limiter_gain_ = 1.0f;
    block_input_invalid_ = false;
    const bool ready = begin_block();
    for (size_t i = 0; i < frames; ++i) {
        float l = in[2 * i], r = in[2 * i + 1];
        if (!std::isfinite(l)) { l = 0.0f; block_input_invalid_ = true; }
        if (!std::isfinite(r)) { r = 0.0f; block_input_invalid_ = true; }
        if (ready) process_sample(l, r, out[2 * i], out[2 * i + 1]);
        else { out[2 * i] = l; out[2 * i + 1] = r; }
        meter_sample(l, r, out[2 * i], out[2 * i + 1]);
    }
    publish_meters();
}

void CrossfeedDSP::process_planar(const float* in_l, const float* in_r, float* out_l, float* out_r, size_t frames) noexcept {
    if (frames == 0) return;
    ScopedDenormals denormals;
    block_input_peak_ = block_output_peak_ = 0;
    block_in_l_ = block_in_r_ = block_out_l_ = block_out_r_ = 0;
    block_tp_in_ = block_tp_out_ = 0;
    block_rms_sum_ = 0;
    block_frames_ = 0;
    block_limiter_gain_ = 1.0f;
    block_input_invalid_ = false;
    const bool ready = begin_block();
    for (size_t i = 0; i < frames; ++i) {
        float l = in_l[i], r = in_r[i];
        if (!std::isfinite(l)) { l = 0.0f; block_input_invalid_ = true; }
        if (!std::isfinite(r)) { r = 0.0f; block_input_invalid_ = true; }
        if (ready) process_sample(l, r, out_l[i], out_r[i]);
        else { out_l[i] = l; out_r[i] = r; }
        meter_sample(l, r, out_l[i], out_r[i]);
    }
    publish_meters();
}

bool CrossfeedDSP::same_sound(const FilterParams& a, const FilterParams& b) noexcept {
    return a.level_db == b.level_db && a.freq_hz == b.freq_hz && a.delay_us == b.delay_us &&
        a.phase_apf_hz == b.phase_apf_hz && a.center_trim_db == b.center_trim_db &&
        a.shadow_hz == b.shadow_hz && a.advanced_effects == b.advanced_effects &&
        a.limiter == b.limiter && a.legacy_voicing == b.legacy_voicing;
}

bool CrossfeedDSP::set_snapshot(FilterParams params) {
    std::lock_guard<std::mutex> lock(write_mutex_);
    return publish_locked(params);
}

bool CrossfeedDSP::set_preamp_db(float value) { return set_numeric(&FilterParams::preamp_db, value); }

void CrossfeedDSP::reset_meters() {
    std::lock_guard<std::mutex> lock(write_mutex_);
    ++control_snapshot_.meter_reset;
    publish_locked(control_params_);
}

bool CrossfeedDSP::store_slot(unsigned slot) {
    if (slot > 1) return false;
    std::lock_guard<std::mutex> lock(write_mutex_);
    control_snapshot_.slots[slot] = control_params_;
    control_snapshot_.valid[slot] = true;
    return publish_locked(control_params_);
}

bool CrossfeedDSP::recall_slot(unsigned slot) {
    if (slot > 1) return false;
    std::lock_guard<std::mutex> lock(write_mutex_);
    if (!control_snapshot_.valid[slot]) return false;
    auto p = control_snapshot_.slots[slot];
    p.enabled = true;
    p.preamp_db = control_params_.preamp_db; // Shared listening level, not part of an A/B candidate.
    p.sample_rate = control_params_.sample_rate;
    return publish_locked(p);
}

bool CrossfeedDSP::get_slot(unsigned slot, FilterParams& params) const {
    if (slot > 1) return false;
    std::lock_guard<std::mutex> lock(write_mutex_);
    if (!control_snapshot_.valid[slot]) return false;
    params = control_snapshot_.slots[slot];
    return true;
}

ListeningStatus CrossfeedDSP::get_listening_status() const {
    std::lock_guard<std::mutex> lock(meter_read_mutex_);
    if (meter_exchange_.load(std::memory_order_acquire) & DIRTY)
        meter_read_ = meter_exchange_.exchange(meter_read_, std::memory_order_acq_rel) & ~DIRTY;
    return meter_buffers_[meter_read_];
}

void CrossfeedDSP::meter_sample(float l, float r, float out_l, float out_r) noexcept {
    const float al = std::abs(l), ar = std::abs(r);
    const float aol = std::abs(out_l), aor = std::abs(out_r);
    if (al > block_in_l_) block_in_l_ = al;
    if (ar > block_in_r_) block_in_r_ = ar;
    if (aol > block_out_l_) block_out_l_ = aol;
    if (aor > block_out_r_) block_out_r_ = aor;
    // Decay envelopes: a telemetry poll slower than the audio quantum still
    // sees any transient that rose above the decaying maximum.
    env_in_l_ = std::max(al, env_in_l_ * meter_decay_);
    env_in_r_ = std::max(ar, env_in_r_ * meter_decay_);
    env_out_l_ = std::max(aol, env_out_l_ * meter_decay_);
    env_out_r_ = std::max(aor, env_out_r_ * meter_decay_);
    block_rms_sum_ += static_cast<double>(out_l) * out_l + static_cast<double>(out_r) * out_r;
    ++block_frames_;
    // True-peak: per-channel Catmull-Rom midpoints between the p1..p2 segment
    // of a 4-sample window (3 of 4 phases; endpoints cover phase 0). The
    // kernel can overshoot its endpoints, which linear interpolation never
    // does; channels stay separate so anti-phase content cannot cancel.
    if (tp_hist_fill_ < 4) {
        tp_in_l_[tp_hist_fill_] = l;
        tp_in_r_[tp_hist_fill_] = r;
        tp_out_l_[tp_hist_fill_] = out_l;
        tp_out_r_[tp_hist_fill_] = out_r;
        ++tp_hist_fill_;
        if (tp_hist_fill_ == 4) {
            block_tp_in_ = std::max(block_tp_in_,
                std::max(tp_segment(tp_in_l_), tp_segment(tp_in_r_)));
            block_tp_out_ = std::max(block_tp_out_,
                std::max(tp_segment(tp_out_l_), tp_segment(tp_out_r_)));
        }
        return;
    }
    tp_push4(tp_in_l_, l);
    tp_push4(tp_in_r_, r);
    tp_push4(tp_out_l_, out_l);
    tp_push4(tp_out_r_, out_r);
    block_tp_in_ = std::max(block_tp_in_, std::max(tp_segment(tp_in_l_), tp_segment(tp_in_r_)));
    block_tp_out_ = std::max(block_tp_out_, std::max(tp_segment(tp_out_l_), tp_segment(tp_out_r_)));
    // Clip flagging uses the true-peak estimate: inter-sample overs count.
    meters_.input_clip |= block_tp_in_ >= 1.0f;
    meters_.output_clip |= block_tp_out_ >= 1.0f;
    if (std::isfinite(al) && std::isfinite(ar)) block_input_peak_ = std::max(block_input_peak_, std::max(al, ar));
    if (std::isfinite(aol) && std::isfinite(aor)) block_output_peak_ = std::max(block_output_peak_, std::max(aol, aor));
    meters_.input_clip |= std::max(al, ar) >= 1 || !std::isfinite(l) || !std::isfinite(r);
    meters_.output_clip |= std::max(aol, aor) >= 1 || !std::isfinite(out_l) || !std::isfinite(out_r);
}

void CrossfeedDSP::publish_meters() noexcept {
    meters_.input_peak = block_input_peak_;
    meters_.output_peak = block_output_peak_;
    meters_.limiter_gain = block_limiter_gain_;
    meters_.in_l = block_in_l_;
    meters_.in_r = block_in_r_;
    meters_.out_l = block_out_l_;
    meters_.out_r = block_out_r_;
    meters_.env_in_l = env_in_l_;
    meters_.env_in_r = env_in_r_;
    meters_.env_out_l = env_out_l_;
    meters_.env_out_r = env_out_r_;
    meters_.tp_in = block_tp_in_;
    meters_.tp_out = block_tp_out_;
    if (block_frames_ > 0) {
        const float mean = static_cast<float>(block_rms_sum_ / block_frames_);
        meters_.rms_out = std::sqrt(mean);
    } else {
        meters_.rms_out = 0.0f;
    }
    meters_.input_hold = std::max(meters_.input_hold, block_input_peak_);
    meters_.output_hold = std::max(meters_.output_hold, block_output_peak_);
    meters_.hold_in_l = std::max(meters_.hold_in_l, block_in_l_);
    meters_.hold_in_r = std::max(meters_.hold_in_r, block_in_r_);
    meters_.hold_out_l = std::max(meters_.hold_out_l, block_out_l_);
    meters_.hold_out_r = std::max(meters_.hold_out_r, block_out_r_);
    if (block_input_invalid_) {
        meters_.input_invalid = true;
        input_reset_pending_ = true;
    }
    meter_buffers_[meter_write_] = meters_;
    meter_write_ = meter_exchange_.exchange(meter_write_ | DIRTY, std::memory_order_acq_rel) & ~DIRTY;
}

} // namespace crossfeed
