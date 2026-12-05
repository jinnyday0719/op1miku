#ifndef MIKU_SOURCE_PULSE_H
#define MIKU_SOURCE_PULSE_H
#include <stdint.h>
enum { PULSE_INPUT = LIVE_PULSE_INPUT, PULSE_OUTPUT = LIVE_VOICE_PARTIALS };

#ifdef __bfin__
#include "pulse_mac.h"
enum { PULSE_KERNEL_CENTER = 0 };
#else
enum { PULSE_KERNEL_CENTER = PULSE_INPUT };
#endif
#include "phase_coeffs.inc"

static int pulse_db(int pcm)
{
    if (pcm < 1) {
        return -6400;
    }
    unsigned shift = 31 - (unsigned)__builtin_clz((unsigned)pcm);
    unsigned mantissa = shift > 7 ? (unsigned)pcm >> (shift - 7) : (unsigned)pcm << (7 - shift);

    int level = ((int)shift - 15) * 385 + mantissa_db_q6[mantissa - 128] + 167;
    return level < -6400 ? -6400 : level;
}

static void pulse_prepare(PulseFrame *frame, const int *amplitudes, unsigned present, unsigned nyquist,
                          uint32_t pitch_q16, uint32_t step, unsigned outputs)
{
    frame->kernel = (pitch_q16 < (180u << 16) ? phase_kernel_2048 : phase_kernel_1024) + PULSE_KERNEL_CENTER;
    if (nyquist > PULSE_INPUT) {
        nyquist = PULSE_INPUT;
    }
    if (present > nyquist) {
        present = nyquist;
    }
    frame->nyquist = nyquist;
    frame->outputs = outputs;
    frame->step = step;
    int16_t *db = frame->db;
    for (unsigned j = 1; j <= present; ++j) {
        db[j] = (int16_t)pulse_db(amplitudes[j - 1]);
    }
    db[0] = (int16_t)(pulse_db(amplitudes[0]) + 13 * 64);

    if (nyquist > present) {
        const int last = db[present], span = (int)(nyquist - present);
        for (unsigned j = present + 1; j <= nyquist; ++j) {
            db[j] = (int16_t)(last + (-80 * 64 - last) * (int)(j - present) / span);
        }
    }
}

static void pulse_offsets(const PulseFrame *frame, uint32_t *offsets, int16_t lanes[2][PULSE_INPUT / 2 + 2])
{
    const int16_t *kernel = frame->kernel;
#ifdef __bfin__
    const PulseWeights *weights =
        kernel == phase_kernel_2048 + PULSE_KERNEL_CENTER ? &pulse_weights_2048 : &pulse_weights_1024;
    for (unsigned j = 1; j <= frame->nyquist; ++j) {
        lanes[j & 1][(j - 1) / 2] = frame->db[j];
    }
    unsigned pairs[2];
    for (unsigned parity = 0; parity < 2; ++parity) {
        const unsigned length = (frame->nyquist + parity) / 2;
        pairs[parity] = (length + 1) / 2;

        for (unsigned j = length; j < pairs[parity] * 2 + 2; ++j) {
            lanes[parity][j] = 0;
        }
    }
#endif
    for (unsigned k = 1; k <= frame->outputs; ++k) {
        uint32_t sum = (uint32_t)(kernel[k] * frame->db[0]);
#ifdef __bfin__
        const unsigned parity = 1 - (k & 1);
        if (pairs[parity]) {
            sum += (uint32_t)pulse_dot(weights, k, lanes[parity], pairs[parity]);
        }
#else
        for (unsigned j = 1 + (k & 1); j <= frame->nyquist; j += 2) {
            sum += (uint32_t)((kernel[(int)k - (int)j] + kernel[k + j]) * frame->db[j]);
        }
#endif
        offsets[k - 1] = (sum << 6) + UINT32_C(0x40000000) - k * (frame->step << 8);
    }
}
#endif
