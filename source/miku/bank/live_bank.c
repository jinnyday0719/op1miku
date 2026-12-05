#include "live_bank.h"

#include <stddef.h>

const LiveKey *live_bank_key(const LiveBank *bank, unsigned midi)
{
    return bank && bank->ready && midi >= LIVE_LOW_KEY && midi - LIVE_LOW_KEY < LIVE_KEY_COUNT
               ? bank->keys + (midi - LIVE_LOW_KEY)
               : NULL;
}

const LiveFrame *live_bank_frame(const LiveBank *bank, const LiveTrack *track, unsigned index)
{
    if (!bank || !bank->ready || !track || index >= track->count ||
        (unsigned)track->first + index >= bank->frame_count) {
        return NULL;
    }
    return bank->frames + track->first + index;
}
