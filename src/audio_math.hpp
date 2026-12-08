#pragma once

#include <cstdint>
#include <cstring>

#if defined(__SSE2__)
#include <xmmintrin.h>
#endif

namespace crossfeed {

// Flush IEEE-754 subnormals and -0.0f to +0.0f using bit-level inspection
// (immune to compiler FP assumptions and works even on pure load/store paths).
inline float flush_subnormal(float x) noexcept {
    uint32_t bits = 0;
    std::memcpy(&bits, &x, sizeof(bits));
    if ((bits & 0x7F800000u) == 0u) return 0.0f;
    return x;
}

// Sanitize one incoming PCM float32 sample: NaN/+Inf/-Inf set `invalid = true`
// and are silenced to +0.0f; subnormals and -0.0f flush to +0.0f without
// flagging `invalid`.
inline float sanitize_audio_sample(float x, bool& invalid) noexcept {
    uint32_t bits = 0;
    std::memcpy(&bits, &x, sizeof(bits));
    const uint32_t exp = bits & 0x7F800000u;
    if (exp == 0x7F800000u) {
        invalid = true;
        return 0.0f;
    }
    if (exp == 0u) return 0.0f;
    return x;
}

// PipeWire owns its callback thread. Restore its FP environment on return rather
// than depending on the application's linker flags or changing other clients.
class ScopedDenormals {
public:
    ScopedDenormals() noexcept {
#if defined(__SSE2__)
        previous_ = _mm_getcsr();
        _mm_setcsr(previous_ | (1u << 15) | (1u << 6)); // FTZ and DAZ
#elif defined(__aarch64__)
        __asm__ __volatile__("mrs %0, fpcr" : "=r"(previous_));
        uint64_t current = previous_ | (uint64_t{1} << 24);
        __asm__ __volatile__("msr fpcr, %0" : : "r"(current) : "memory");
#endif
    }
    ~ScopedDenormals() noexcept {
#if defined(__SSE2__)
        _mm_setcsr(previous_);
#elif defined(__aarch64__)
        __asm__ __volatile__("msr fpcr, %0" : : "r"(previous_) : "memory");
#endif
    }
    ScopedDenormals(const ScopedDenormals&) = delete;
    ScopedDenormals& operator=(const ScopedDenormals&) = delete;
private:
#if defined(__SSE2__)
    unsigned previous_;
#elif defined(__aarch64__)
    uint64_t previous_;
#endif
};

} // namespace crossfeed
