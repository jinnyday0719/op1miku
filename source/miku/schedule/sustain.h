#ifndef MIKU_OP1_LIVE_SUSTAIN_H
#define MIKU_OP1_LIVE_SUSTAIN_H

#include "cut_ratios.h"

typedef struct {
    unsigned frames, minimum, cursor, end, next_pair;
} LiveSustain;

static inline void live_sustain_start(LiveSustain *s, unsigned frames, unsigned minimum)
{
    s->frames = frames;
    s->minimum = minimum < frames ? minimum : frames;
    s->cursor = 0;
    s->end = frames;

    s->next_pair = 1;
}

static inline unsigned live_sustain_next(LiveSustain *s)
{
    if (!s->frames) {
        return 0;
    }
    if (s->cursor == s->end) {
        const float *ratio = live_cut[s->next_pair];
        s->next_pair = (s->next_pair + 1) & 511u;
        unsigned left = (unsigned)((double)(s->frames * ratio[0]) + .5);
        unsigned right = (unsigned)((double)(s->frames * ratio[1]) + .5);
        unsigned end = s->frames - right;
        if (end <= left) {
            end = left + 1;
        }
        if (end - left < s->minimum) {
            unsigned extend = (s->minimum - (end - left) + 1) / 2;
            left = left > extend ? left - extend : 0;
            end = left + s->minimum;
            if (end > s->frames) {
                end = s->frames;
            }
        }
        s->cursor = left;
        s->end = end;
    }
    return s->cursor++;
}

#endif
