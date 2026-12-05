#ifndef MIKU_LIVE_VOICE_H
#define MIKU_LIVE_VOICE_H

#include "../bank/live_bank.h"
#include "../schedule/sustain.h"

enum {
    LIVE_VOICE_TILE = 64,
    LIVE_VOICE_PARTIALS = 112,
    LIVE_PULSE_INPUT = 256,
    LIVE_NATIVE_FFT = 1024,
    LIVE_VOICE_OCTAVE = 12 * 65536
};

typedef struct {
    uint32_t offset;
    int32_t phase_slew, level, level_slew;
} LivePartial;

typedef struct {
    unsigned next, end;
    int32_t gain;
    const LiveKey *attack;
} LiveRecordedCursor;

typedef struct {
    int32_t real, imag;
} LiveShortComplex;

typedef struct {
    union {
        LiveShortComplex transform[LIVE_NATIVE_FFT / 2];
        int32_t windowed[LIVE_NATIVE_FFT];
    };
    LiveShortComplex source[LIVE_NATIVE_FFT / 2 + 1];
    int32_t frame[LIVE_FRAME_SAMPLES], tail[LIVE_FRAME_SAMPLES];
    int levels[LIVE_VOICE_PARTIALS];
    unsigned active, complete, row, release_source, width, step, partials;
    unsigned frame_mask, tail_active;
    unsigned source_step;
    uint32_t absolute_phase, phase_offsets[LIVE_VOICE_PARTIALS];
} LiveShortOverlap;

typedef struct {
    const int16_t *kernel;
    unsigned nyquist, outputs;
    uint32_t step;
    int16_t db[LIVE_PULSE_INPUT + 1];
} PulseFrame;

typedef struct {
    int levels[LIVE_VOICE_PARTIALS];
    uint32_t offsets[LIVE_VOICE_PARTIALS];
    PulseFrame pulse;
} LiveHarmonicWork;

typedef struct {
    LiveHarmonicWork current, upcoming;
    int16_t lanes[2][LIVE_PULSE_INPUT / 2 + 2] __attribute__((aligned(4)));
    int32_t mix[LIVE_VOICE_TILE];
    int16_t output[LIVE_VOICE_TILE];
} LiveRenderWork;

typedef struct {
    const LiveBank *bank;
    const LiveKey *key;
    LiveSustain sustain;
    unsigned stage, held_samples, note_off, release_delay;
    unsigned stage_sample, sustain_row, next_sustain_row, splice_row, splice_time;
    unsigned sustain_unit_start, next_sustain_unit_start;
    unsigned attack_pitch_hz;
    unsigned release_samples;
    unsigned until_control, partials, previous_partials;
    unsigned stationary_art_gain_q12, release_gain_q12, release_spectral, release_lead_hops;
    unsigned base_control_age, base_control_count, art_base_row, art_base_dirty;
    unsigned art_suppression, previous_art_suppression;
    int32_t base_tuning_q16, base_control_bend[LIVE_RELEASE_STA_HOPS + LIVE_EXTRA_STA];
    int32_t art_base_q16, carried_base_q16, release_left_base_q16, release_right_base_q16;
    uint32_t nominal_pitch, requested_pitch, fundamental_phase, release_pitch_center;
    uint32_t release_harmonic_source;
    int32_t bend_q16, pitch_step, pitch_slew;
    uint32_t tremolo_phase;
    int32_t tremolo_target, tremolo_depth;
    uint16_t release_anchor_env[LIVE_ENV_POINTS];
    uint32_t release_anchor_pitch_q16;
    LivePartial partial[LIVE_VOICE_PARTIALS];
    LiveShortOverlap short_overlap;
    LiveRecordedCursor recorded, recorded_previous;
    unsigned recorded_fade;
    int32_t recorded_gain_slew;
    LiveRenderWork scratch;
} LiveVoice;

void live_voice_start_fresh(LiveVoice *voice, const LiveBank *bank, unsigned midi, uint32_t tuning_q30,
                            int32_t bend_q16);
void live_voice_tune(LiveVoice *voice, unsigned midi, uint32_t tuning_q30);
void live_voice_off(LiveVoice *voice);
void live_voice_bend(LiveVoice *voice, int32_t semitones_q16);
void live_voice_tremolo(LiveVoice *voice, unsigned depth_q15);
int live_voice_active(const LiveVoice *voice);
void live_voice_render(LiveVoice *voice, int16_t *mono, unsigned samples);
void live_voice_render_final(LiveVoice *voice, int16_t *mono, unsigned samples);

static inline int32_t live_voice_octave_bend(int16_t word)
{
    if (word <= 0) {
        return 0;
    }
    return word == 32767 ? LIVE_VOICE_OCTAVE : word * (LIVE_VOICE_OCTAVE / 32768);
}

#endif
