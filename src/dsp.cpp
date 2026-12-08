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
    const ControlSnapshot initial{control_params_, 0};
    for (auto& p : param_buffers_) p = initial;
    pending_snapshot_ = initial;
}

bool CrossfeedDSP::valid_sample_rate(float rate) noexcept {
    return std::isfinite(rate) && rate >= MIN_SAMPLE_RATE && rate <= MAX_SAMPLE_RATE;
}

bool CrossfeedDSP::normalize_params(FilterParams& p) {
    if (!valid_sample_rate(p.sample_rate) || !std::isfinite(p.level_db) ||
        !std::isfinite(p.freq_hz) || !std::isfinite(p.delay_us) ||
        !std::isfinite(p.preamp_db)) return false;
    // Keep distance from the degenerate Nyquist boundary, including at 8 kHz.
    const float ceiling = p.sample_rate * 0.45f;
    p.preamp_db = flush_subnormal(std::clamp(p.preamp_db, -24.0f, 12.0f));
    p.level_db = flush_subnormal(std::clamp(p.level_db, MIN_LEVEL_DB, MAX_LEVEL_DB));
    p.freq_hz = flush_subnormal(std::clamp(p.freq_hz, MIN_FREQ_HZ, std::min(MAX_FREQ_HZ, ceiling)));
    p.delay_us = flush_subnormal(std::clamp(p.delay_us, MIN_DELAY_US, MAX_DELAY_US));
    return true;
}

bool CrossfeedDSP::publish_locked(FilterParams p) {
    // An unsupported negotiated rate keeps audio in dry fallback, but must not
    // block control updates: only a valid requested rate moves the control
    // rate, so parameters stay adjustable (at the last valid rate) until the
    // graph negotiates something the DSP can prepare.
    const uint64_t requested = requested_rate_.load(std::memory_order_acquire);
    if (requested & RATE_REQUESTED_BIT) {
        const float req_hz = static_cast<float>(static_cast<uint32_t>(requested));
        if (valid_sample_rate(req_hz)) p.sample_rate = req_hz;
    }
    if (!valid_sample_rate(p.sample_rate) || !std::isfinite(p.level_db) ||
        !std::isfinite(p.freq_hz) || !std::isfinite(p.delay_us) ||
        !std::isfinite(p.preamp_db)) return false;

    // Preserve pristine target parameters requested by caller.
    FilterParams requested_target = p;
    requested_target.preamp_db = flush_subnormal(std::clamp(p.preamp_db, -24.0f, 12.0f));
    requested_target.level_db = flush_subnormal(std::clamp(p.level_db, MIN_LEVEL_DB, MAX_LEVEL_DB));
    requested_target.freq_hz = flush_subnormal(std::clamp(p.freq_hz, MIN_FREQ_HZ, MAX_FREQ_HZ));
    requested_target.delay_us = flush_subnormal(std::clamp(p.delay_us, MIN_DELAY_US, MAX_DELAY_US));

    if (!normalize_params(p)) return false;
    // A publish that sounds identical (slot stores, meter resets) must not
    // trigger a 20 ms fade between two engines producing the same output.
    const bool audible_change = !same_sound(control_params_, p) ||
        control_params_.sample_rate != p.sample_rate ||
        control_params_.enabled != p.enabled ||
        control_params_.preamp_db != p.preamp_db;
    p.generation = audible_change ? control_params_.generation + 1 : control_params_.generation;
    recompute_coeffs(p);

    requested_target.generation = p.generation;
    recompute_coeffs(requested_target);
    requested_params_ = requested_target;

    for (unsigned slot = 0; slot < 2; ++slot) {
        if (!slot_valid_[slot]) continue;
        auto& saved = slots_[slot];
        if (saved.sample_rate != p.sample_rate || saved.preamp_db != p.preamp_db) {
            saved.sample_rate = p.sample_rate;
            saved.preamp_db = p.preamp_db;
            normalize_params(saved);
            recompute_coeffs(saved);
        }
    }
    control_params_ = p;
    param_buffers_[write_idx_] = ControlSnapshot{p, control_meter_reset_};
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
                                  float delay_us, bool enabled, bool limiter) {
    if (!valid_sample_rate(sample_rate)) return false;
    std::lock_guard<std::mutex> lock(write_mutex_);
    auto p = requested_params_;
    p.sample_rate = sample_rate;
    p.level_db = level_db;
    p.freq_hz = freq_hz;
    p.delay_us = delay_us;
    p.enabled = enabled;
    p.limiter = limiter;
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

void CrossfeedDSP::set_enabled(bool value) {
    std::lock_guard<std::mutex> lock(write_mutex_);
    auto p = requested_params_;
    p.enabled = value;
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

float CrossfeedDSP::get_sample_rate() const { return get_params().sample_rate; }

bool CrossfeedDSP::is_enabled() const { return get_params().enabled; }

void CrossfeedDSP::request_sample_rate(uint32_t rate) noexcept {
    requested_rate_.store(RATE_REQUESTED_BIT | static_cast<uint64_t>(rate), std::memory_order_release);
}

bool CrossfeedDSP::service_sample_rate() {
    std::lock_guard<std::mutex> lock(write_mutex_);
    const uint64_t requested = requested_rate_.load(std::memory_order_acquire);
    if (!(requested & RATE_REQUESTED_BIT)) return true;
    const float rate = static_cast<float>(static_cast<uint32_t>(requested));
    if (!valid_sample_rate(rate)) return false;
    if (rate == control_params_.sample_rate) return true;
    auto p = requested_params_;
    p.sample_rate = rate;
    return publish_locked(p);
}

void CrossfeedDSP::reset() {
    reset_requested_.store(true, std::memory_order_release);
}

void CrossfeedDSP::compute_lowpass_1p(OnePoleCoeffs& out, float sample_rate, float freq) {
    if (!valid_sample_rate(sample_rate) || !std::isfinite(freq) || freq <= 0.0f ||
        freq >= sample_rate * 0.5f) {
        out = OnePoleCoeffs{};
        return;
    }
    const double K = std::tan(PI * static_cast<double>(freq) / static_cast<double>(sample_rate));
    const double inv_a0 = 1.0 / (1.0 + K);
    const double b = K * inv_a0;
    out.b0 = flush_subnormal(static_cast<float>(b));
    out.b1 = out.b0;
    out.a1 = flush_subnormal(static_cast<float>((K - 1.0) * inv_a0));
    if (!(std::abs(out.a1) < 1.0f) || out.b0 <= 0.0f) {
        out = OnePoleCoeffs{};
    }
}

void CrossfeedDSP::recompute_coeffs(FilterParams& params) {
    params.preamp_linear = flush_subnormal(
        static_cast<float>(std::pow(10.0, static_cast<double>(params.preamp_db) / 20.0)));
    // Complementary 1st-order crossfeed: g = 10^(level_db/20), k = g/(1+g).
    // Direct DC = 1 - k = 1/(1+g), Cross DC = k = g/(1+g) => exact |level_db|
    // separation at DC and D(z) + C(z) = 1 identically when delay is 0.
    const double g = std::pow(10.0, static_cast<double>(params.level_db) / 20.0);
    params.cross_gain = flush_subnormal(static_cast<float>(g / (1.0 + g)));
    params.delay_samples = flush_subnormal((params.delay_us / 1000000.0f) * params.sample_rate);
    compute_lowpass_1p(params.cross_coeffs, params.sample_rate, params.freq_hz);
}

void CrossfeedDSP::Engine::reset(const FilterParams& p) noexcept {
    cross_l.reset();
    cross_r.reset();
    delay_l.reset();
    delay_r.reset();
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
    const float cl = cross_l.process(l, params.cross_coeffs);
    const float cr = cross_r.process(r, params.cross_coeffs);
    // Keep histories warm even when bypassed so re-enabling never replays stale audio.
    delay_l.write(cl);
    delay_r.write(cr);
    if (!params.enabled) {
        out_l = l;
        out_r = r;
    } else {
        const float delayed_r = delay_r.read(delay_samples);
        const float delayed_l = delay_l.read(delay_samples);
        out_l = (l - params.cross_gain * cl) + params.cross_gain * delayed_r;
        out_r = (r - params.cross_gain * cr) + params.cross_gain * delayed_l;
    }
}

void CrossfeedDSP::reset_block_meters() noexcept {
    block_input_peak_ = block_output_peak_ = 0.0f;
    block_in_l_ = block_in_r_ = block_out_l_ = block_out_r_ = 0.0f;
    block_tp_in_ = block_tp_out_ = 0.0f;
    block_rms_sum_ = 0.0;
    block_frames_ = 0;
    block_limiter_gain_ = 1.0f;
    block_input_invalid_ = false;
}

void CrossfeedDSP::reset_true_peak_history() noexcept {
    std::fill(tp_in_l_, tp_in_l_ + 4, 0.0f);
    std::fill(tp_in_r_, tp_in_r_ + 4, 0.0f);
    std::fill(tp_out_l_, tp_out_l_ + 4, 0.0f);
    std::fill(tp_out_r_, tp_out_r_ + 4, 0.0f);
    tp_hist_fill_ = 0;
}

bool CrossfeedDSP::begin_block() noexcept {
    if (exchange_idx_.load(std::memory_order_acquire) & DIRTY) {
        read_idx_ = exchange_idx_.exchange(read_idx_, std::memory_order_acq_rel) & ~DIRTY;
        pending_snapshot_ = param_buffers_[read_idx_];
    }
    const auto& target = pending_snapshot_.current;
    if (meter_revision_ != pending_snapshot_.meter_reset) {
        meters_ = ListeningStatus{};
        env_in_l_ = env_in_r_ = env_out_l_ = env_out_r_ = 0.0f;
        reset_true_peak_history();
        meter_revision_ = pending_snapshot_.meter_reset;
    }
    const bool reset = reset_requested_.exchange(false, std::memory_order_acquire);
    if (reset) {
        env_in_l_ = env_in_r_ = env_out_l_ = env_out_r_ = 0.0f;
        meters_.env_in_l = meters_.env_in_r = meters_.env_out_l = meters_.env_out_r = 0.0f;
        meters_.input_hold = meters_.output_hold = 0.0f;
        meters_.hold_in_l = meters_.hold_in_r = 0.0f;
        meters_.hold_out_l = meters_.hold_out_r = 0.0f;
        reset_true_peak_history();
    }
    const uint64_t requested = requested_rate_.load(std::memory_order_acquire);
    if (requested & RATE_REQUESTED_BIT) {
        const uint32_t rate = static_cast<uint32_t>(requested);
        if (target.sample_rate != static_cast<float>(rate)) {
            // Do not use coefficients or delay histories belonging to another rate.
            awaiting_rate_ = true;
            started_ = false;
            fade_remaining_ = 0;
            reset_true_peak_history();
            meter_decay_ = rate > 0
                ? std::max(0.0f, 1.0f - 2.7637f / static_cast<float>(rate))
                : 0.0f;
            return false;
        }
    }
    // Envelope decay of ~24 dB/s as a per-sample multiplier: the first-order
    // expansion of 10^(-24/(20*rate)) needs no pow on this thread.
    meter_decay_ = 1.0f - 2.7637f / target.sample_rate;
    if (input_reset_pending_) {
        // Sanitization keeps new poison out of the filters; any state the bad
        // data already reached is cleared once, at a block boundary, without
        // disturbing an ongoing fade's parameters.
        input_reset_pending_ = false;
        if (started_) {
            engines_[active_engine_].reset(engines_[active_engine_].params);
            engines_[1 - active_engine_].reset(engines_[1 - active_engine_].params);
        }
        reset_true_peak_history();
    }
    if (!started_ || limiter_config_rate_ != target.sample_rate || reset)
        configure_limiter(target.sample_rate);
    if (target.limiter != limiter_on_) {
        limiter_on_ = target.limiter;
        if (limiter_on_) {
            lim_env_ = 1.0f;
            lim_hold_.reset();
        }
    }
    auto& current = engines_[active_engine_];
    if (!started_ || reset || current.params.sample_rate != target.sample_rate) {
        current.reset(target);
        started_ = true;
        fade_remaining_ = 0;
        reset_true_peak_history();
        if (awaiting_rate_ && !reset) {
            engines_[1 - active_engine_] = current;
            current.params.enabled = false;
            // Recovery fades from the actual unscaled rate-fallback output.
            current.params.preamp_linear = 1.0f;
            fade_length_ = std::max(1u, static_cast<unsigned>(target.sample_rate * TRANSITION_SECONDS));
            fade_remaining_ = fade_length_;
        }
        awaiting_rate_ = false;
    } else if (fade_remaining_ == 0 && current.params.generation != target.generation) {
        auto& next = engines_[1 - active_engine_];
        next = current;
        next.retarget(target);
        fade_length_ = std::max(1u, static_cast<unsigned>(target.sample_rate * TRANSITION_SECONDS));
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
    lim_env_ = 1.0f;
    std::fill(lim_tp_l_, lim_tp_l_ + 4, 0.0f);
    std::fill(lim_tp_r_, lim_tp_r_ + 4, 0.0f);
    lim_tp_fill_ = 0;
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
    const float lim_delayed_l = lim_ring_l_.process(out_l);
    const float lim_delayed_r = lim_ring_r_.process(out_r);
    tp_push4(lim_tp_l_, out_l);
    tp_push4(lim_tp_r_, out_r);
    if (lim_tp_fill_ < 4) ++lim_tp_fill_;
    if (limiter_on_) {
        float link = std::max(std::abs(out_l), std::abs(out_r));
        if (lim_tp_fill_ >= 4) {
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
    if (frames == 0 || !out) return;
    if (!in) {
        std::fill(out, out + frames * 2, 0.0f);
        return;
    }
    ScopedDenormals denormals;
    reset_block_meters();
    const bool ready = begin_block();
    for (size_t i = 0; i < frames; ++i) {
        const float l = sanitize_audio_sample(in[2 * i], block_input_invalid_);
        const float r = sanitize_audio_sample(in[2 * i + 1], block_input_invalid_);
        float ol, oright;
        if (ready) process_sample(l, r, ol, oright);
        else { ol = l; oright = r; }
#if !defined(__SSE2__) && !defined(__aarch64__)
        ol = flush_subnormal(ol);
        oright = flush_subnormal(oright);
#endif
        out[2 * i] = ol;
        out[2 * i + 1] = oright;
        meter_sample(l, r, ol, oright);
    }
    publish_meters();
}

void CrossfeedDSP::process_planar(const float* in_l, const float* in_r, float* out_l, float* out_r, size_t frames) noexcept {
    if (frames == 0 || !out_l || !out_r) return;
    if (!in_l || !in_r) {
        std::fill(out_l, out_l + frames, 0.0f);
        std::fill(out_r, out_r + frames, 0.0f);
        return;
    }
    ScopedDenormals denormals;
    reset_block_meters();
    const bool ready = begin_block();
    for (size_t i = 0; i < frames; ++i) {
        const float l = sanitize_audio_sample(in_l[i], block_input_invalid_);
        const float r = sanitize_audio_sample(in_r[i], block_input_invalid_);
        float ol, oright;
        if (ready) process_sample(l, r, ol, oright);
        else { ol = l; oright = r; }
#if !defined(__SSE2__) && !defined(__aarch64__)
        ol = flush_subnormal(ol);
        oright = flush_subnormal(oright);
#endif
        out_l[i] = ol;
        out_r[i] = oright;
        meter_sample(l, r, ol, oright);
    }
    publish_meters();
}

bool CrossfeedDSP::same_sound(const FilterParams& a, const FilterParams& b) noexcept {
    return a.level_db == b.level_db && a.freq_hz == b.freq_hz &&
        a.delay_us == b.delay_us && a.limiter == b.limiter;
}

bool CrossfeedDSP::set_snapshot(FilterParams params) {
    if (!valid_sample_rate(params.sample_rate)) return false;
    std::lock_guard<std::mutex> lock(write_mutex_);
    return publish_locked(params);
}

bool CrossfeedDSP::set_preamp_db(float value) { return set_numeric(&FilterParams::preamp_db, value); }

void CrossfeedDSP::reset_meters() {
    std::lock_guard<std::mutex> lock(write_mutex_);
    ++control_meter_reset_;
    publish_locked(requested_params_);
}

bool CrossfeedDSP::store_slot(unsigned slot) {
    if (slot > 1) return false;
    std::lock_guard<std::mutex> lock(write_mutex_);
    slots_[slot] = control_params_;
    slots_[slot].enabled = true;
    slot_valid_[slot] = true;
    return true;
}

bool CrossfeedDSP::recall_slot(unsigned slot) {
    if (slot > 1) return false;
    std::lock_guard<std::mutex> lock(write_mutex_);
    if (!slot_valid_[slot]) return false;
    auto p = slots_[slot];
    p.enabled = true;
    p.preamp_db = requested_params_.preamp_db; // Shared listening level, not part of an A/B candidate.
    p.sample_rate = control_params_.sample_rate;
    return publish_locked(p);
}

bool CrossfeedDSP::get_slot(unsigned slot, FilterParams& params) const {
    if (slot > 1) return false;
    std::lock_guard<std::mutex> lock(write_mutex_);
    if (!slot_valid_[slot]) return false;
    params = slots_[slot];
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
    env_in_l_ = std::max(al, env_in_l_ * meter_decay_);
    env_in_r_ = std::max(ar, env_in_r_ * meter_decay_);
    env_out_l_ = std::max(aol, env_out_l_ * meter_decay_);
    env_out_r_ = std::max(aor, env_out_r_ * meter_decay_);
    block_rms_sum_ += static_cast<double>(out_l) * out_l + static_cast<double>(out_r) * out_r;
    ++block_frames_;
    const float peak_in = std::max(al, ar);
    block_input_peak_ = std::max(block_input_peak_, peak_in);
    block_tp_in_ = std::max(block_tp_in_, peak_in);
    if (std::isfinite(aol) && std::isfinite(aor)) {
        const float peak_out = std::max(aol, aor);
        block_output_peak_ = std::max(block_output_peak_, peak_out);
        block_tp_out_ = std::max(block_tp_out_, peak_out);
    }
    meters_.input_clip |= peak_in >= 1.0f;
    meters_.output_clip |= std::max(aol, aor) >= 1.0f || !std::isfinite(out_l) || !std::isfinite(out_r);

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
            meters_.input_clip |= block_tp_in_ >= 1.0f;
            meters_.output_clip |= block_tp_out_ >= 1.0f;
        }
        return;
    }
    tp_push4(tp_in_l_, l);
    tp_push4(tp_in_r_, r);
    tp_push4(tp_out_l_, out_l);
    tp_push4(tp_out_r_, out_r);
    block_tp_in_ = std::max(block_tp_in_, std::max(tp_segment(tp_in_l_), tp_segment(tp_in_r_)));
    block_tp_out_ = std::max(block_tp_out_, std::max(tp_segment(tp_out_l_), tp_segment(tp_out_r_)));
    meters_.input_clip |= block_tp_in_ >= 1.0f;
    meters_.output_clip |= block_tp_out_ >= 1.0f;
}

void CrossfeedDSP::publish_meters() noexcept {
    env_in_l_ = flush_subnormal(env_in_l_);
    env_in_r_ = flush_subnormal(env_in_r_);
    env_out_l_ = flush_subnormal(env_out_l_);
    env_out_r_ = flush_subnormal(env_out_r_);
    meters_.input_peak = flush_subnormal(block_input_peak_);
    meters_.output_peak = flush_subnormal(block_output_peak_);
    meters_.limiter_gain = block_limiter_gain_;
    meters_.in_l = flush_subnormal(block_in_l_);
    meters_.in_r = flush_subnormal(block_in_r_);
    meters_.out_l = flush_subnormal(block_out_l_);
    meters_.out_r = flush_subnormal(block_out_r_);
    meters_.env_in_l = env_in_l_;
    meters_.env_in_r = env_in_r_;
    meters_.env_out_l = env_out_l_;
    meters_.env_out_r = env_out_r_;
    meters_.tp_in = flush_subnormal(block_tp_in_);
    meters_.tp_out = flush_subnormal(block_tp_out_);
    if (block_frames_ > 0) {
        const float mean = static_cast<float>(block_rms_sum_ / static_cast<double>(block_frames_));
        meters_.rms_out = flush_subnormal(std::sqrt(std::max(0.0f, mean)));
    } else {
        meters_.rms_out = 0.0f;
    }
    meters_.input_hold = std::max(meters_.input_hold, meters_.input_peak);
    meters_.output_hold = std::max(meters_.output_hold, meters_.output_peak);
    meters_.hold_in_l = std::max(meters_.hold_in_l, meters_.in_l);
    meters_.hold_in_r = std::max(meters_.hold_in_r, meters_.in_r);
    meters_.hold_out_l = std::max(meters_.hold_out_l, meters_.out_l);
    meters_.hold_out_r = std::max(meters_.hold_out_r, meters_.out_r);
    if (block_input_invalid_) {
        meters_.input_invalid = true;
        input_reset_pending_ = true;
    }
    meter_buffers_[meter_write_] = meters_;
    meter_write_ = meter_exchange_.exchange(meter_write_ | DIRTY, std::memory_order_acq_rel) & ~DIRTY;
}

} // namespace crossfeed
