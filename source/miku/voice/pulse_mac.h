#ifndef MIKU_SOURCE_PULSE_MAC_H
#define MIKU_SOURCE_PULSE_MAC_H

enum { PULSE_ODD_COEFFICIENTS = PULSE_INPUT + PULSE_OUTPUT / 2 };

typedef struct {
    int16_t forward[2][PULSE_ODD_COEFFICIENTS + 4];
    int16_t reverse[2][PULSE_ODD_COEFFICIENTS + 4];
} __attribute__((aligned(4))) PulseWeights;

#include "pulse_coefficients.inc"

static inline int pulse_dot(const PulseWeights *weights, unsigned harmonic, const int16_t *levels,
                            unsigned pairs)
{
    const unsigned first = 1 + (harmonic & 1);
    const unsigned right_index = (PULSE_INPUT - 1 + harmonic + first) / 2;
    const unsigned left_index = PULSE_ODD_COEFFICIENTS - 1 - (PULSE_INPUT - 1 + harmonic - first) / 2;
    const int16_t *right = weights->forward[right_index & 1] + (right_index & ~1u);
    const int16_t *left = weights->reverse[left_index & 1] + (left_index & ~1u);
    int sum, forward, reverse, level;
    __asm__("I0 = %[levels];\n\t"
            "%[sum] = 0;\n\t"
            "L0 = %[sum];\n\t"
            "A1 = A0 = 0;\n\t"
            "%[forward] = [%[right]++];\n\t"
            "%[reverse] = [%[left]++];\n\t"
            "%[level] = [I0++];\n\t"
            "LSETUP (1f, 2f) LC0 = %[pairs];\n\t"
            "1: A1 += %[forward].H * %[level].H, A0 += %[forward].L * %[level].L (IS)"
            " || %[forward] = [%[right]++] || NOP;\n\t"
            "2: A1 += %[reverse].H * %[level].H, A0 += %[reverse].L * %[level].L (IS)"
            " || %[reverse] = [%[left]++] || %[level] = [I0++];\n\t"
            "%[sum] = (A0 += A1);"
            : [sum] "=&d"(sum), [forward] "=&d"(forward), [reverse] "=&d"(reverse), [level] "=&d"(level),
              [right] "+&a"(right), [left] "+&a"(left)
            : [levels] "a"(levels), [pairs] "a"(pairs)
            : "A0", "A1", "I0", "L0", "LC0", "LT0", "LB0", "cc", "memory");
    return sum;
}

#endif
