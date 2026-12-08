#pragma once

#include "dsp.hpp"
#include <algorithm>
#include <cmath>
#include <complex>

namespace crossfeed {

// Wrap radian phase difference into (-pi, pi] in O(1) without loop hazards.
inline double wrap_phase_rad(double rad) noexcept {
    if (!std::isfinite(rad)) return 0.0;
    constexpr double pi = 3.14159265358979323846;
    constexpr double two_pi = 2.0 * pi;
    double wrapped = std::remainder(rad, two_pi);
    if (wrapped <= -pi) wrapped += two_pi;
    return wrapped;
}

// Steady-state response of a prepared DSP snapshot. For display/analysis on
// control threads only; includes the actual fractional-delay response.
struct StereoResponse {
    std::complex<double> direct;
    std::complex<double> cross;
    double mono_db() const { return db(direct + cross); }
    double side_db() const { return db(direct - cross); }
    static double db(std::complex<double> value) {
        const double mag = std::abs(value);
        if (!std::isfinite(mag)) return 0.0;
        return 20.0 * std::log10(std::max(1e-6, mag));
    }
    double phase_deg() const {
        const double mag_c = std::abs(cross), mag_d = std::abs(direct);
        if (!std::isfinite(mag_c) || !std::isfinite(mag_d) ||
            mag_c < 1e-9 || mag_d < 1e-9) return 0.0;
        constexpr double pi = 3.14159265358979323846;
        const double diff = wrap_phase_rad(std::arg(cross) - std::arg(direct));
        return diff * (180.0 / pi);
    }
};

inline StereoResponse response_at(const FilterParams& p, double frequency) {
    const double preamp = std::isfinite(p.preamp_linear) ? double(p.preamp_linear) : 1.0;
    if (!p.enabled) return {{preamp, 0.0}, {0.0, 0.0}};
    if (!CrossfeedDSP::valid_sample_rate(p.sample_rate) || !std::isfinite(frequency) ||
        !std::isfinite(p.cross_gain) || !std::isfinite(p.cross_coeffs.b0) ||
        !std::isfinite(p.cross_coeffs.b1) || !std::isfinite(p.cross_coeffs.a1)) {
        return {{preamp, 0.0}, {0.0, 0.0}};
    }
    const double omega = 6.28318530717958647692 * frequency / double(p.sample_rate);
    const auto z = std::polar(1.0, -omega);
    const auto& c = p.cross_coeffs;
    const auto denom = 1.0 + double(c.a1) * z;
    if (std::abs(denom) < 1e-12) return {{preamp, 0.0}, {0.0, 0.0}};
    const auto lp = (double(c.b0) + double(c.b1) * z) / denom;
    const auto k_lp = double(p.cross_gain) * lp;

    std::complex<double> delay_filter{1.0, 0.0};
    if (std::isfinite(p.delay_samples) && p.delay_samples > 0.001f) {
        const double delay = std::min(double(p.delay_samples), double(DelayLine::BUFFER_SIZE - 3));
        const double integral = std::floor(delay), fraction = delay - integral;
        std::complex<double> frac_filter;
        if (integral < 1.0) {
            frac_filter = 1.0 - fraction + fraction * z;
        } else {
            const double f = fraction;
            const double h_minus1 = -0.5 * f * f * f + 1.0 * f * f - 0.5 * f;
            const double h_0 = 1.5 * f * f * f - 2.5 * f * f + 1.0;
            const double h_1 = -1.5 * f * f * f + 2.0 * f * f + 0.5 * f;
            const double h_2 = 0.5 * f * f * f - 0.5 * f * f;
            frac_filter = h_minus1 * std::conj(z) + h_0 + h_1 * z + h_2 * z * z;
        }
        delay_filter = std::polar(1.0, -omega * integral) * frac_filter;
    }

    StereoResponse response{1.0 - k_lp, k_lp * delay_filter};
    response.direct *= preamp;
    response.cross *= preamp;
    return response;
}

inline double group_delay_us(const FilterParams& p, double frequency) {
    if (!p.enabled || !CrossfeedDSP::valid_sample_rate(p.sample_rate) ||
        !std::isfinite(frequency) || frequency < 1.0) return 0.0;
    const double nyquist_guard = 0.5 * double(p.sample_rate) - 1e-3;
    if (frequency >= nyquist_guard) return 0.0;
    const double df = std::max(1.0, frequency * 0.005);
    const double f_lo = std::max(0.0, frequency - df);
    const double f_hi = std::min(nyquist_guard, frequency + df);
    if (f_hi - f_lo < 1e-6) return 0.0;
    const auto r1 = response_at(p, f_lo);
    const auto r2 = response_at(p, f_hi);
    if (std::abs(r1.cross) < 1e-9 || std::abs(r1.direct) < 1e-9 ||
        std::abs(r2.cross) < 1e-9 || std::abs(r2.direct) < 1e-9) return 0.0;
    const double p1 = std::arg(r1.cross) - std::arg(r1.direct);
    const double p2 = std::arg(r2.cross) - std::arg(r2.direct);
    constexpr double pi = 3.14159265358979323846;
    const double dphi = wrap_phase_rad(p2 - p1);
    const double domega = 2.0 * pi * (f_hi - f_lo);
    const double tau_sec = -dphi / domega;
    return tau_sec * 1e6;
}

} // namespace crossfeed
