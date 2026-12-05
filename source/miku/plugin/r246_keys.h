#ifndef MIKU_R246_KEYS_H
#define MIKU_R246_KEYS_H

#include <stdint.h>

#define R246_KEY_TARGET ((const volatile uint32_t *)0xFF8012D4u)

#define R246_PHYSICAL_HELD ((const volatile uint8_t *)0x01AAD488u)
#define R246_KEY_OCTAVE ((const volatile int32_t *)0x01DFE4E0u)
#define R246_KEY_PITCH ((const int32_t *)0x01DFE530u)
#define R246_TUNING_TABLE ((const int32_t *)0x027FC720u)
#define R246_TUNING_INDEX (*(const volatile uint32_t *)0x018C2184u)

static inline int32_t r246_tuning(void)
{
    return R246_TUNING_TABLE[R246_TUNING_INDEX];
}

static inline uint32_t r246_note_boundary(unsigned midi, int32_t tuning)
{
    const int32_t midpoint = (R246_KEY_PITCH[midi - 1] + R246_KEY_PITCH[midi]) / 2;
    return (uint32_t)(((int64_t)midpoint * tuning) >> 30);
}

static unsigned r246_miku_note(uint32_t target, int32_t tuning, unsigned lowest, unsigned count)
{
    unsigned first = lowest, last = lowest + count;
    if (!target || tuning <= 0 || target < r246_note_boundary(first, tuning) ||
        target >= r246_note_boundary(last, tuning)) {
        return 0;
    }
    while (last - first > 1) {
        unsigned middle = (first + last) / 2;
        if (target < r246_note_boundary(middle, tuning)) {
            last = middle;
        } else {
            first = middle;
        }
    }
    return first;
}

#endif
