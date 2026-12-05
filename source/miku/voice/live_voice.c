#include "live_voice.h"

#include <string.h>
#include <stddef.h>

#include "tables.inc"
#include "pulse.h"
#include "q8_tables.inc"

enum { VOICE_IDLE, VOICE_ONSET, VOICE_SUSTAIN, VOICE_RELEASE };

enum {
    FRAME = LIVE_FRAME_SAMPLES,
    TILE = LIVE_VOICE_TILE,
    GLIDE_SAMPLES = 75 * FRAME,
    ATTACK_FADE = FRAME / 2,
    ONSET_JOIN = 4 * FRAME,
    SUSTAIN_JOIN = 4 * FRAME,
    RELEASE_LEAD = LIVE_RELEASE_LEAD_HOPS * FRAME,
    RELEASE_JOIN = 4 * FRAME,
    RELEASE_FADE = FRAME,
    TREMOLO_PHASE_STEP = ((UINT64_C(5) << 32) + LIVE_SAMPLE_RATE / 2) / LIVE_SAMPLE_RATE,
    TREMOLO_DEPTH_STEP = 24
};

typedef struct {
    const LiveFrame *first, *second;
    unsigned weight, anchor_weight, gain;
    uint32_t source_pitch;
    uint32_t source_center;
    const uint8_t *held_env, *first_env, *second_env, *anchor_env;
    const uint16_t *release_anchor_env;
    uint8_t (*release_response)[LIVE_RELEASE_ENV_POINTS];
    uint8_t (*onset_response)[LIVE_ENV_POINTS];
    unsigned release_fraction;
    unsigned onset_phase;
    unsigned release_base_gain;
    uint32_t harmonic_source;
} Spectrum;

static unsigned smaller(unsigned a, unsigned b)
{
    return a < b ? a : b;
}

static unsigned larger(unsigned a, unsigned b)
{
    return a > b ? a : b;
}

static int32_t lerp_q8(int32_t a, int32_t b, unsigned weight)
{
    return a + (((b - a) * (int32_t)weight + 128) >> 8);
}

static uint32_t lerp_pitch(uint32_t a, uint32_t b, unsigned weight)
{
    return (a >> 8) * (256 - weight) + (b >> 8) * weight + (uint32_t)lerp_q8(a & 255, b & 255, weight);
}

static unsigned join_gain(unsigned elapsed, unsigned length)
{
    if (elapsed >= length) {
        return 256;
    }
    unsigned x = elapsed * 256 / length;
    return (x * x * (768 - 2 * x) + 32768) >> 16;
}

static int32_t amplitude(int32_t level)
{
    return level < 32767 ? level : 32767;
}

static int32_t output_level(int32_t level)
{

    return amplitude((level * 24260 + 16384) >> 15);
}

static uint32_t ratio_for_bend(int32_t semitones_q16)
{
    unsigned shifted = (unsigned)(semitones_q16 < 0 ? semitones_q16 + LIVE_VOICE_OCTAVE : semitones_q16);
    unsigned index = shifted >> 13;
    uint32_t ratio = octave_ratio_q16[index];
    if (index < 96) {
        uint32_t diff = octave_ratio_q16[index + 1] - ratio;
        ratio += (diff * (shifted & 8191) + 4096) >> 13;
    }
    return semitones_q16 < 0 ? (ratio + 1) >> 1 : ratio;
}

static uint32_t requested_pitch(uint32_t nominal, int32_t bend)
{
    return (uint32_t)(((uint64_t)nominal * ratio_for_bend(bend) + 32768) >> 16);
}

static int32_t pitch_step(uint32_t pitch_q16)
{

    return (int32_t)(pitch_q16 + (pitch_q16 >> 12) * 1991 + ((pitch_q16 & 4095) * 1991 >> 12));
}

static int32_t source_glide_bend(unsigned age)
{

    if (age >= GLIDE_SAMPLES) {
        return 0;
    }
    int position = (int)age;
    int bend;
    if (position < 17 * FRAME) {
        bend = -32768 + 19661 * position / (17 * FRAME);
    } else if (position < 41 * FRAME) {
        position -= 17 * FRAME;
        int wave = sine_q15[position * 1024 / (24 * FRAME)];
        bend = -13107 + 7340 * position / (24 * FRAME) - (((wave * wave) >> 15) * 918 >> 15);
    } else {
        bend = -5767 * (GLIDE_SAMPLES - position) / (34 * FRAME);
    }
    return bend;
}

static uint32_t source_glide(uint32_t pitch, unsigned age)
{
    return requested_pitch(pitch, source_glide_bend(age));
}

static int32_t base_tuning(uint32_t tuning)
{
    unsigned ratio = (unsigned)(((uint64_t)tuning + 8192) >> 14);
    if (!ratio) {
        return 0;
    }
    int32_t octaves = 0;
    while (ratio < 65536) {
        ratio <<= 1;
        --octaves;
    }
    while (ratio >= 131072) {
        ratio >>= 1;
        ++octaves;
    }
    unsigned first = 0, end = 96;
    while (end - first > 1) {
        unsigned middle = (first + end) >> 1;
        if (octave_ratio_q16[middle] <= ratio) {
            first = middle;
        } else {
            end = middle;
        }
    }
    const unsigned low = octave_ratio_q16[first], high = octave_ratio_q16[first + 1];
    return octaves * LIVE_VOICE_OCTAVE + (int32_t)(first * 8192 + (ratio - low) * 8192 / (high - low));
}

static int32_t note_base_pitch(const LiveVoice *voice)
{
    return ((int32_t)(voice->key - voice->bank->keys) + LIVE_LOW_KEY - (int)voice->bank->pitch_offset - 69) * 65536 + voice->base_tuning_q16;
}

static int32_t source_control_bend(const LiveVoice *voice, unsigned source_index)
{
    return source_index < voice->base_control_count ? voice->base_control_bend[source_index]
                                                    : voice->bend_q16;
}

static unsigned base_pitch_weight(unsigned distance, unsigned width)
{
    if (distance >= width) {
        return 65536;
    }
    while (width > 65535) {
        distance >>= 1;
        width >>= 1;
    }
    return (distance << 16) / width;
}

static int32_t base_level_weight(int32_t delta, unsigned weight)
{
    return (int32_t)(((int64_t)delta * weight + 32768) >> 16);
}

static int32_t evaluate_base(const LiveBaseCurve *curve, int32_t source_target, int32_t prepared_target,
                             unsigned *history)
{
    const unsigned side = source_target >= curve->center_pitch_q16;
    const LiveBaseNeighbor *neighbor = &curve->neighbor[side];
    const int32_t width = neighbor->pitch_q16 - curve->center_pitch_q16;
    int32_t base = curve->base_q16;
    if (width) {
        const int32_t offset = source_target - curve->center_pitch_q16;
        const unsigned weight = side ? base_pitch_weight(offset, width) : base_pitch_weight(-offset, -width);
        unsigned suppression = neighbor->suppression_q15;
        if (history) {
            const unsigned step = 9830;
            suppression = suppression > *history ? smaller(suppression, *history + step)
                                                 : *history - smaller(*history - suppression, step);
            *history = suppression;
        }
        const unsigned mix = (weight * (32768 - suppression) + 16384) >> 15;
        int32_t term = base_level_weight(neighbor->base_delta_q16, mix);
        if ((neighbor->flags & LIVE_BASE_NEIGHBOR_LIMITED) && term > 20 * LIVE_RELEASE_BASE_ONE) {
            term = 20 * LIVE_RELEASE_BASE_ONE;
        }
        base += term + base_level_weight(neighbor->energy_loss_q16, weight - mix);
    } else if (history) {
        *history = 0;
    }
    if (curve->source_pitch_q16 != INT32_MIN) {
        const int32_t shift = prepared_target - curve->source_pitch_q16;
        base += (shift >> 1) + (shift > 0 ? curve->upward_cap_q16 : 0);
    }
    return base;
}

static int32_t ending_bend(const LiveVoice *voice, int elapsed)
{
    int falling = elapsed - ((int)voice->key->release_voiced_hops - 5) * FRAME;
    return falling > 0 ? -(falling * 768 / 170) : 0;
}

static void update_art_base(LiveVoice *voice)
{
    const unsigned row = voice->stage_sample >> 8;
    if (row == voice->art_base_row && !voice->art_base_dirty) {
        return;
    }
    if (row != voice->art_base_row) {
        voice->art_base_row = row;
        voice->previous_art_suppression = voice->art_suppression;
    }
    const unsigned offset = voice->stage_sample & (FRAME - 1);
    const int32_t score_pitch =
        note_base_pitch(voice) +
        (voice->note_off ? ending_bend(voice, RELEASE_LEAD - (int)voice->release_delay - (int)offset)
                         : source_glide_bend(voice->held_samples - offset));
    const LiveBank *bank = voice->bank;
    const unsigned key = voice->key - bank->keys;
    const LiveBaseCurve *curve = bank->packed.bases + bank->packed.base_offsets[key] + row;
    voice->art_suppression = voice->previous_art_suppression;
    voice->art_base_q16 = evaluate_base(curve, score_pitch + source_control_bend(voice, curve->source_index),
                                        score_pitch + voice->bend_q16, &voice->art_suppression);
    voice->art_base_dirty = 0;
}

static unsigned release_db_gain(int32_t db)
{

    const int32_t semitones = base_level_weight(db, 130624);
    const unsigned magnitude = semitones < 0 ? -semitones : semitones;
    const unsigned octave = magnitude / (12 * 65536);
    const int32_t remainder = magnitude % (12 * 65536);
    const unsigned gain = ratio_for_bend(semitones < 0 ? -remainder : remainder);
    if (semitones < 0) {
        return octave <= 16 ? ((gain >> octave) + 32) >> 6 : 0;
    }
    if (octave >= 6) {
        return UINT16_MAX;
    }
    return smaller(((gain << octave) + 32) >> 6, UINT16_MAX);
}

static uint32_t apply_stationary_pitch(uint32_t requested, uint32_t source, uint32_t center)
{
    if (!source || !center) {
        return requested;
    }

    int32_t delta = (int32_t)(source >> 8) - (int32_t)(center >> 8);
    int32_t limit = (int32_t)(center >> 13);
    if (delta > limit) {
        delta = limit;
    }
    if (delta < -limit) {
        delta = -limit;
    }
    int32_t ratio_q14 = (delta * 16384) / (int32_t)(center >> 8);
    return (uint32_t)((int32_t)requested + ((int32_t)(requested >> 9) * ratio_q14 >> 5));
}

static const LiveFrame *record(const LiveVoice *voice, const LiveTrack *track, unsigned row)
{
    return live_bank_frame(voice->bank, track, smaller(row, track->count - 1));
}

static void stationary_neighbor(const LiveVoice *voice, Spectrum *s, unsigned position)
{
    const LiveKey *key = voice->key;
    uint32_t center = key->sustain_pitch_q16;
    uint32_t requested = voice->requested_pitch;
    unsigned upper = requested >= center;
    const LiveSustainNeighbor *neighbor = key->sustain_neighbors + upper;
    s->source_center = center;
    if (!neighbor->track.count || key->sustain.count < 2 || requested == center) {
        return;
    }
    unsigned span = upper ? neighbor->pitch_q16 - center : center - neighbor->pitch_q16;
    unsigned distance = upper ? requested - center : center - requested;
    if (!span) {
        return;
    }
    unsigned neighbor_weight = distance >= span ? 256 : (distance >> 8) * 256 / larger(1, span >> 8);
    if (!neighbor_weight) {
        return;
    }

    unsigned count = key->sustain.count - 1;
    unsigned length = neighbor->track.count - 1;
    unsigned row = voice->sustain_row;
    unsigned where = row * FRAME;
    if (voice->next_sustain_row == row + 1) {
        where += position;
    }
    unsigned aligned = count > length ? where * length / count : where;
    const LiveFrame *first = record(voice, &neighbor->track, aligned >> 8);
    const LiveFrame *second = record(voice, &neighbor->track, (aligned >> 8) + 1);
    const LiveFrame *anchor =
        s->anchor_weight ? record(voice, &neighbor->track,
                                  (count > length ? voice->splice_row * length / count : voice->splice_row))
                         : first;
    uint32_t pitch = lerp_pitch(first->pitch_q16, second->pitch_q16, aligned & 255);
    pitch = lerp_pitch(pitch, anchor->pitch_q16, s->anchor_weight);
    s->source_pitch = lerp_pitch(s->source_pitch, pitch, neighbor_weight);
    s->source_center = lerp_pitch(center, neighbor->pitch_q16, neighbor_weight);
}

static Spectrum sustain_spectrum(const LiveVoice *voice, unsigned position)
{
    const LiveTrack *track = &voice->key->sustain;
    const LiveFrame *a = record(voice, track, voice->sustain_row);
    const LiveFrame *b = a;
    if (voice->next_sustain_row == voice->sustain_row + 1) {
        b = record(voice, track, voice->next_sustain_row);
    }
    Spectrum s = {.first = a,
                  .second = b,
                  .weight = position,
                  .gain = 256,
                  .source_pitch = lerp_pitch(a->pitch_q16, b->pitch_q16, position),
                  .held_env = voice->key->held_env,
                  .harmonic_source = voice->key->held_source_q16};
    if (voice->splice_time) {
        unsigned elapsed = SUSTAIN_JOIN - voice->splice_time + position - voice->stage_sample;
        const LiveFrame *anchor = record(voice, track, voice->splice_row);
        s.anchor_weight = 256 - join_gain(elapsed, SUSTAIN_JOIN);
        s.source_pitch = lerp_pitch(s.source_pitch, anchor->pitch_q16, s.anchor_weight);
    }
    stationary_neighbor(voice, &s, position);
    return s;
}

static int prepares_release_spectrum(const LiveVoice *voice)
{

    return voice->release_spectral && voice->release_delay >= 3 * FRAME;
}

static unsigned resonance_lead_hops(int32_t left, int32_t right)
{
    return left - right >= 15 * LIVE_RELEASE_BASE_ONE ? 15 : LIVE_RELEASE_LEAD_HOPS;
}

static int sustain_splices(unsigned current, unsigned next)
{
    return next != current + 1 && next != current;
}

static unsigned next_sustain_row(LiveVoice *voice)
{
    voice->next_sustain_unit_start = voice->sustain.cursor == voice->sustain.end;
    return live_sustain_next(&voice->sustain);
}

static void release_response_at(Spectrum *s, const LiveVoice *voice, unsigned ahead, int next_splice)
{
    if (!voice->note_off) {
        return;
    }
    const int32_t left = next_splice ? voice->carried_base_q16 : voice->release_left_base_q16;
    const unsigned lead =
        next_splice ? resonance_lead_hops(left, voice->release_right_base_q16) : voice->release_lead_hops;
    const unsigned span = lead * FRAME;
    const unsigned remaining = voice->release_delay > ahead ? voice->release_delay - ahead : 0;
    if (remaining >= span) {
        return;
    }
    const unsigned elapsed = span - remaining;
    const unsigned key = voice->key - voice->bank->keys;
    s->release_base_gain = LIVE_RELEASE_GAIN_ONE;
    if (voice->release_right_base_q16 <= left) {
        const int32_t current_base =
            voice->stage == VOICE_ONSET ? voice->art_base_q16 : voice->carried_base_q16;
        const unsigned weight = (elapsed << 16) / span;
        s->release_base_gain =
            release_db_gain(base_level_weight(voice->release_right_base_q16 - current_base, weight));
    }
    if (voice->stage == VOICE_ONSET) {
        unsigned row = voice->stage_sample >> 8;
        const LiveBank *bank = voice->bank;
        s->onset_response = bank->packed.onset_response + bank->packed.onset_offsets[key][row];
        s->onset_phase = elapsed * LIVE_RELEASE_ONSET_WEIGHTS / lead;
        return;
    }
    const unsigned position =
        lead == LIVE_RELEASE_LEAD_HOPS ? elapsed : elapsed * LIVE_RELEASE_LEAD_HOPS / lead;
    s->release_response = voice->bank->release_response[key] + (position >> 8);
    s->release_fraction = position & 255;
}

static Spectrum spectrum_at(const LiveVoice *voice, unsigned ahead)
{
    const LiveKey *key = voice->key;
    if (voice->stage == VOICE_SUSTAIN) {
        Spectrum s = sustain_spectrum(voice, voice->stage_sample + ahead);

        unsigned envelope_at = ahead;
        if (voice->note_off && !voice->stage_sample && prepares_release_spectrum(voice)) {
            envelope_at += FRAME;
        }
        const int next_splice = voice->next_sustain_unit_start && envelope_at >= FRAME - voice->stage_sample;
        release_response_at(&s, voice, envelope_at, next_splice);
        return s;
    }

    if (voice->stage == VOICE_ONSET) {
        unsigned elapsed = voice->stage_sample + ahead;
        unsigned end = key->onset.count * FRAME;
        const LiveFrame *boundary = record(voice, &key->onset, elapsed >> 8);
        unsigned row = voice->stage_sample >> 8;
        unsigned previous_row = row ? row - 1 : 0;
        const LiveFrame *previous = record(voice, &key->onset, previous_row);
        const LiveFrame *current = record(voice, &key->onset, row);
        unsigned timeline_weight =
            (32768 - sine_q15[512 + (((voice->stage_sample & 255) + ahead) << 2)] + 128) >> 8;
        const LiveFrame *sta = record(voice, &key->sustain, voice->sustain_row);
        unsigned join = smaller(ONSET_JOIN, end);
        unsigned weight = elapsed > end - join ? join_gain(elapsed - (end - join), join) : 0;
        Spectrum s = {.first = previous,
                      .second = current,
                      .first_env = voice->bank->frame_env[key->onset_env_first + previous_row],
                      .second_env = voice->bank->frame_env[key->onset_env_first + row],
                      .anchor_env = key->held_env,
                      .weight = timeline_weight,
                      .anchor_weight = weight,
                      .gain = join_gain(elapsed, ATTACK_FADE),
                      .source_pitch = sta->pitch_q16,
                      .source_center = key->sustain_pitch_q16,
                      .harmonic_source = key->held_source_q16};

        if (boundary->pitch_q16) {
            release_response_at(&s, voice, ahead, 0);
        }
        return s;
    }

    const unsigned length = key->release.count * FRAME;
    const unsigned elapsed = smaller(voice->stage_sample + ahead, length);
    unsigned row = smaller(elapsed >> 8, key->release.count - 1);
    unsigned next = smaller(row + 1, key->release.count - 1);
    const LiveFrame *frames = voice->bank->frames + key->release.first;
    Spectrum s = {.first = frames + row,
                  .second = frames + next,
                  .first_env = voice->bank->frame_env[key->release_env_first + row],
                  .second_env = voice->bank->frame_env[key->release_env_first + next],
                  .release_anchor_env = voice->release_anchor_env,
                  .weight = elapsed & 255,
                  .anchor_weight = 256 - join_gain(elapsed, smaller(RELEASE_JOIN, length)),
                  .gain = join_gain(length - elapsed, smaller(RELEASE_FADE, length)),
                  .source_pitch = voice->release_anchor_pitch_q16,
                  .source_center = voice->release_pitch_center,
                  .harmonic_source = voice->release_harmonic_source};
    return s;
}

static int32_t blend_level(const Spectrum *s, int32_t a, int32_t b, int32_t anchor)
{
    int32_t level = lerp_q8(lerp_q8(a, b, s->weight), anchor, s->anchor_weight);
    return (level * (int32_t)s->gain + 128) >> 8;
}

static int32_t envelope_q12(const uint8_t *env, unsigned bin, unsigned fraction)
{
    int32_t a = q8_env[env[bin]];
    int32_t b = bin + 1 < LIVE_ENV_POINTS ? q8_env[env[bin + 1]] : 0;
    return a + (((b - a) * (int32_t)fraction + 2048) >> 12);
}

static int32_t base_envelope(const Spectrum *s, unsigned location)
{
    unsigned bin = location >> 12;
    unsigned fraction = location & 4095;
    if (s->held_env) {
        return envelope_q12(s->held_env, bin, fraction);
    }
    int32_t a = envelope_q12(s->first_env, bin, fraction);
    int32_t b = envelope_q12(s->second_env, bin, fraction);
    int32_t anchor_level = 0;
    if (s->anchor_weight) {
        if (s->release_anchor_env) {
            int32_t first = s->release_anchor_env[bin];
            int32_t second = bin + 1 < LIVE_ENV_POINTS ? s->release_anchor_env[bin + 1] : 0;
            anchor_level = first + (((second - first) * (int32_t)fraction + 2048) >> 12);
        } else {
            anchor_level = envelope_q12(s->anchor_env, bin, fraction);
        }
    }
    return blend_level(s, a, b, anchor_level);
}

static int32_t release_gain_at(const uint8_t *row, unsigned bin, unsigned fraction)
{
    const int32_t a = q8_release_response[row[bin]];
    const int32_t b = bin + 1 < LIVE_RELEASE_ENV_POINTS ? q8_release_response[row[bin + 1]] : a;
    return a + (((b - a) * (int32_t)fraction + 2048) >> 12);
}

static int32_t onset_gain_at(const uint8_t *row, unsigned bin, unsigned fraction)
{
    const int32_t a = q8_onset_response[row[bin]];
    const int32_t b = bin + 1 < LIVE_ENV_POINTS ? q8_onset_response[row[bin + 1]] : a;
    return a + (((b - a) * (int32_t)fraction + 2048) >> 12);
}

static int32_t harmonic_envelope(const Spectrum *s, unsigned location)
{
    const int32_t level = base_envelope(s, location);
    int32_t gain;
    if (s->release_response) {
        const unsigned bin = location >> 11;
        const unsigned fraction = (location << 1) & 4095;
        gain = release_gain_at(s->release_response[0], bin, fraction);
        if (s->release_fraction) {
            gain = lerp_q8(gain, release_gain_at(s->release_response[1], bin, fraction), s->release_fraction);
        }
    } else if (s->onset_response) {
        const unsigned bin = location >> 12;
        const unsigned fraction = location & 4095;
        const unsigned weight = s->onset_phase >> 8;
        gain = weight ? onset_gain_at(s->onset_response[weight - 1], bin, fraction) : LIVE_RELEASE_SHAPE_ONE;
        if (s->onset_phase & 255) {
            gain =
                lerp_q8(gain, onset_gain_at(s->onset_response[weight], bin, fraction), s->onset_phase & 255);
        }
    } else {
        return level;
    }
    gain =
        smaller(((uint32_t)gain * s->release_base_gain + LIVE_RELEASE_SHAPE_ONE / 2) / LIVE_RELEASE_SHAPE_ONE,
                UINT16_MAX);
    return amplitude(((uint32_t)level * gain + LIVE_RELEASE_GAIN_ONE / 2) / LIVE_RELEASE_GAIN_ONE);
}

static uint32_t harmonic_source_pitch(const Spectrum *s)
{
    uint32_t source = s->harmonic_source;
    if (s->held_env) {
        return source;
    }
    uint32_t a = s->first->pitch_q16, b = s->second->pitch_q16;
    if (!a && !b) {
        return source;
    }
    uint32_t recorded = lerp_pitch(a ? a : b, b ? b : a, s->weight);
    return lerp_pitch(recorded, source, s->anchor_weight);
}

static void begin_release(LiveVoice *voice)
{
    Spectrum s = spectrum_at(voice, 0);
    for (unsigned i = 0; i < LIVE_ENV_POINTS; ++i) {
        voice->release_anchor_env[i] = (uint16_t)harmonic_envelope(&s, i << 12);
    }
    voice->release_harmonic_source = harmonic_source_pitch(&s);
    voice->release_gain_q12 = voice->stationary_art_gain_q12;
    voice->release_anchor_pitch_q16 = s.source_pitch;
    voice->release_pitch_center = s.source_center;
    voice->stage = VOICE_RELEASE;
    voice->stage_sample = 0;

    voice->release_samples = (voice->key->release.count + 1) * FRAME;
}

static void release_span_from_endpoints(LiveVoice *voice)
{
    voice->release_lead_hops =
        resonance_lead_hops(voice->release_left_base_q16, voice->release_right_base_q16);
}

static void carry_release_span(LiveVoice *voice)
{
    voice->release_left_base_q16 = voice->carried_base_q16;
    release_span_from_endpoints(voice);
}

static void advance(LiveVoice *voice, unsigned count)
{
    voice->held_samples = smaller(voice->held_samples + count, GLIDE_SAMPLES);
    const unsigned control_hops = LIVE_RELEASE_STA_HOPS + LIVE_EXTRA_STA;
    voice->base_control_age = smaller(voice->base_control_age + count, control_hops * FRAME);
    voice->stage_sample += count;
    if (voice->note_off && voice->stage != VOICE_RELEASE) {
        voice->release_delay -= count;
    }
    if (voice->stage == VOICE_ONSET && voice->stage_sample == voice->key->onset.count * FRAME) {
        voice->carried_base_q16 = voice->art_base_q16;
        voice->stage = VOICE_SUSTAIN;
        voice->stage_sample = 0;
        voice->sustain_unit_start = 1;
        if (voice->note_off) {
            carry_release_span(voice);
        }
    } else if (voice->stage == VOICE_SUSTAIN) {
        voice->splice_time -= smaller(voice->splice_time, count);
        if (voice->stage_sample == FRAME) {
            unsigned previous = voice->sustain_row;
            voice->sustain_row = voice->next_sustain_row;
            voice->sustain_unit_start = voice->next_sustain_unit_start;
            voice->next_sustain_row = next_sustain_row(voice);
            voice->stage_sample = 0;
            if (sustain_splices(previous, voice->sustain_row)) {
                voice->splice_row = previous;
                voice->splice_time = SUSTAIN_JOIN;
            }
            if (voice->note_off && voice->sustain_unit_start) {
                carry_release_span(voice);
            }
        }
    } else if (voice->stage == VOICE_RELEASE && voice->stage_sample == voice->release_samples) {
        voice->stage = VOICE_IDLE;
    }
}

static unsigned voiced_base_gain(const Spectrum *s, uint32_t pitch)
{
    uint32_t source = harmonic_source_pitch(s);
    if (source < (50u << 16)) {
        return 4096;
    }

    return smaller(8192, ((pitch >> 8) * 4096) / (source >> 8));
}

static const LiveTrack *recorded_track(const LiveVoice *voice, unsigned *elapsed)
{
    *elapsed = voice->stage_sample;
    if (voice->stage == VOICE_ONSET) {
        return &voice->key->onset;
    }
    if (voice->stage == VOICE_RELEASE) {
        return &voice->key->release;
    }
    *elapsed += voice->sustain_row * FRAME;
    return &voice->key->sustain;
}

static unsigned recorded_pitch_gain(uint32_t target, uint32_t source)
{

    return source < (50u << 16) ? 4096 : smaller(8192, ((target >> 8) * 4096) / (source >> 8));
}

static unsigned recorded_transfer(const LiveFrame *frame, uint32_t pitch, unsigned inverse_hz,
                                  const int *levels, unsigned partials)
{
    if (!frame->pitch_q16) {
        return 4096;
    }
    unsigned fallback = recorded_pitch_gain(pitch, frame->pitch_q16);
    uint32_t sum = 0;
    for (unsigned i = 0; i < LIVE_RECORDED_PROBES; ++i) {
        unsigned probe = q8_probe[frame->probe_amplitude[i]];
        unsigned harmonic = larger(1, (frame->probe_hz[i] * inverse_hz + (1u << 19)) >> 20);
        unsigned gain = probe && harmonic <= partials
                            ? smaller(8192, ((unsigned)levels[harmonic - 1] * 4096) / probe)
                            : fallback;
        sum += gain * gain;
    }
    sum /= LIVE_RECORDED_PROBES;
    unsigned result = 0;
    for (unsigned bit = 1u << 26; bit; bit >>= 2) {
        if (sum >= result + bit) {
            sum -= result + bit;
            result = (result >> 1) + bit;
        } else {
            result >>= 1;
        }
    }
    return result;
}

static void control_recorded(LiveVoice *voice, unsigned count, uint32_t pitch, const int *levels,
                             unsigned partials)
{
    unsigned elapsed;
    const LiveTrack *track = recorded_track(voice, &elapsed);
    elapsed += count;
    unsigned frame = elapsed / FRAME;
    unsigned row = smaller(frame, track->count - 1);
    unsigned previous = frame > 0 ? smaller(frame - 1, track->count - 1) : row;
    const LiveFrame *frames = voice->bank->frames + track->first;
    unsigned inverse_hz = (1u << 20) / ((pitch + 32768) >> 16);
    int32_t a = (int32_t)recorded_transfer(frames + previous, pitch, inverse_hz, levels, partials);
    const unsigned weight = elapsed % FRAME;
    int32_t linear = a;
    if (weight && row != previous) {
        int32_t b = (int32_t)recorded_transfer(frames + row, pitch, inverse_hz, levels, partials);
        linear = lerp_q8(a, b, weight);
    }

    int32_t target = ((linear * 23744 + 2048) >> 12) << 8;
    voice->recorded_gain_slew = (target - voice->recorded.gain) / (int32_t)count;
}

static const uint16_t short_reverse[512] = {
    0,   256, 128, 384, 64,  320, 192, 448, 32,  288, 160, 416, 96,  352, 224, 480, 16,  272, 144, 400, 80,
    336, 208, 464, 48,  304, 176, 432, 112, 368, 240, 496, 8,   264, 136, 392, 72,  328, 200, 456, 40,  296,
    168, 424, 104, 360, 232, 488, 24,  280, 152, 408, 88,  344, 216, 472, 56,  312, 184, 440, 120, 376, 248,
    504, 4,   260, 132, 388, 68,  324, 196, 452, 36,  292, 164, 420, 100, 356, 228, 484, 20,  276, 148, 404,
    84,  340, 212, 468, 52,  308, 180, 436, 116, 372, 244, 500, 12,  268, 140, 396, 76,  332, 204, 460, 44,
    300, 172, 428, 108, 364, 236, 492, 28,  284, 156, 412, 92,  348, 220, 476, 60,  316, 188, 444, 124, 380,
    252, 508, 2,   258, 130, 386, 66,  322, 194, 450, 34,  290, 162, 418, 98,  354, 226, 482, 18,  274, 146,
    402, 82,  338, 210, 466, 50,  306, 178, 434, 114, 370, 242, 498, 10,  266, 138, 394, 74,  330, 202, 458,
    42,  298, 170, 426, 106, 362, 234, 490, 26,  282, 154, 410, 90,  346, 218, 474, 58,  314, 186, 442, 122,
    378, 250, 506, 6,   262, 134, 390, 70,  326, 198, 454, 38,  294, 166, 422, 102, 358, 230, 486, 22,  278,
    150, 406, 86,  342, 214, 470, 54,  310, 182, 438, 118, 374, 246, 502, 14,  270, 142, 398, 78,  334, 206,
    462, 46,  302, 174, 430, 110, 366, 238, 494, 30,  286, 158, 414, 94,  350, 222, 478, 62,  318, 190, 446,
    126, 382, 254, 510, 1,   257, 129, 385, 65,  321, 193, 449, 33,  289, 161, 417, 97,  353, 225, 481, 17,
    273, 145, 401, 81,  337, 209, 465, 49,  305, 177, 433, 113, 369, 241, 497, 9,   265, 137, 393, 73,  329,
    201, 457, 41,  297, 169, 425, 105, 361, 233, 489, 25,  281, 153, 409, 89,  345, 217, 473, 57,  313, 185,
    441, 121, 377, 249, 505, 5,   261, 133, 389, 69,  325, 197, 453, 37,  293, 165, 421, 101, 357, 229, 485,
    21,  277, 149, 405, 85,  341, 213, 469, 53,  309, 181, 437, 117, 373, 245, 501, 13,  269, 141, 397, 77,
    333, 205, 461, 45,  301, 173, 429, 109, 365, 237, 493, 29,  285, 157, 413, 93,  349, 221, 477, 61,  317,
    189, 445, 125, 381, 253, 509, 3,   259, 131, 387, 67,  323, 195, 451, 35,  291, 163, 419, 99,  355, 227,
    483, 19,  275, 147, 403, 83,  339, 211, 467, 51,  307, 179, 435, 115, 371, 243, 499, 11,  267, 139, 395,
    75,  331, 203, 459, 43,  299, 171, 427, 107, 363, 235, 491, 27,  283, 155, 411, 91,  347, 219, 475, 59,
    315, 187, 443, 123, 379, 251, 507, 7,   263, 135, 391, 71,  327, 199, 455, 39,  295, 167, 423, 103, 359,
    231, 487, 23,  279, 151, 407, 87,  343, 215, 471, 55,  311, 183, 439, 119, 375, 247, 503, 15,  271, 143,
    399, 79,  335, 207, 463, 47,  303, 175, 431, 111, 367, 239, 495, 31,  287, 159, 415, 95,  351, 223, 479,
    63,  319, 191, 447, 127, 383, 255, 511,
};

static inline __attribute__((always_inline)) int32_t short_product_shift(int32_t a, int32_t b, unsigned shift)
{
    uint32_t a_low = (uint32_t)a & 65535u;
    uint32_t b_low = (uint32_t)b & 65535u;
    uint32_t low = a_low * b_low + (1u << (shift - 1));
    uint32_t high = (uint32_t)(a >> 16) * (uint32_t)b + (uint32_t)(b >> 16) * a_low;
    return (int32_t)((high << (16 - shift)) + (low >> shift));
}

#if defined(__bfin__)

static inline __attribute__((always_inline)) LiveShortComplex fft_rotate_mac(LiveShortComplex value,
                                                                             uint32_t twiddle)
{
    uint32_t real_bits = (uint32_t)value.real ^ 32768u;
    uint32_t imag_bits = (uint32_t)value.imag ^ 32768u;
    uint64_t low, high;
    __asm__("A1 = %[re].L * %[w].H, A0 = %[re].L * %[w].L (IS);\n\t"
            "%H[lo] = (A1 += %[im].L * %[w].L), %[lo] = (A0 -= %[im].L * %[w].H) (IS);\n\t"
            "A1 = %[re].H * %[w].H, A0 = %[re].H * %[w].L (IS);\n\t"
            "%H[hi] = (A1 += %[im].H * %[w].L), %[hi] = (A0 -= %[im].H * %[w].H) (IS);"
            : [lo] "=&d"(low), [hi] "=d"(high)
            : [re] "d"(real_bits), [im] "d"(imag_bits), [w] "d"(twiddle)
            : "A0", "A1", "cc");
    int32_t real_low = (int32_t)low, imag_low = (int32_t)(low >> 32);
    int32_t real_high = (int32_t)high, imag_high = (int32_t)(high >> 32);
    int co = (int16_t)twiddle;
    int si = (int32_t)twiddle >> 16;
    return (LiveShortComplex){
        (int32_t)(((uint32_t)real_high << 1) + (uint32_t)((real_low + 16384) >> 15) + co - si),
        (int32_t)(((uint32_t)imag_high << 1) + (uint32_t)((imag_low + 16384) >> 15) + co + si),
    };
}

static inline uint32_t fft_twiddle(int co, int si)
{
    uint32_t result;
    __asm__("%0 = PACK(%1.L,%2.L);" : "=d"(result) : "d"(si), "d"(co));
    return result;
}
#endif

static LiveShortComplex short_rotate(LiveShortComplex value, int co, int si)
{
#if defined(__bfin__)
    return fft_rotate_mac(value, fft_twiddle(co, si));
#else
    int32_t real_low = value.real & 32767, imag_low = value.imag & 32767;
    int32_t real_high = value.real >> 15, imag_high = value.imag >> 15;
    int32_t real = (real_low * co - imag_low * si + 16384) >> 15;
    int32_t imag = (real_low * si + imag_low * co + 16384) >> 15;
    return (LiveShortComplex){
        (int32_t)((uint32_t)real + (uint32_t)real_high * (uint32_t)co - (uint32_t)imag_high * (uint32_t)si),
        (int32_t)((uint32_t)imag + (uint32_t)real_high * (uint32_t)si + (uint32_t)imag_high * (uint32_t)co),
    };
#endif
}

static void short_fft_stages(LiveShortComplex *data, unsigned count, unsigned first_span, unsigned last_span)
{
    unsigned step = 1024 / first_span;
    for (unsigned span = first_span; span <= last_span; span <<= 1, step >>= 1) {
        unsigned half = span >> 1;
        for (unsigned base = 0; base < count; base += span) {
            LiveShortComplex *low = data + base, *high = low + half;
            LiveShortComplex a = low[0], b = high[0];
            low[0] = (LiveShortComplex){a.real + b.real, a.imag + b.imag};
            high[0] = (LiveShortComplex){a.real - b.real, a.imag - b.imag};
            for (unsigned k = 1, phase = step; k < half; ++k, phase += step) {
                a = low[k];
                b = short_rotate(high[k], sine_q15[2 * phase + 512], sine_q15[2 * phase]);
                low[k] = (LiveShortComplex){a.real + b.real, a.imag + b.imag};
                high[k] = (LiveShortComplex){a.real - b.real, a.imag - b.imag};
            }
        }
    }
}

enum { ABSENT_AMPLITUDE = UINT8_MAX };

static unsigned short_source_index(const uint8_t *source, unsigned count, unsigned harmonic, unsigned width)
{
    unsigned index = harmonic == 1 ? 0 : larger(1, (harmonic * width + 16384) >> 15) - 1;
    index = smaller(index, count - 1);
    if (index + 1 < count && source[index] != ABSENT_AMPLITUDE && source[index + 1] != ABSENT_AMPLITUDE &&
        q8_amplitude[source[index + 1]] * 1000u > q8_amplitude[source[index]] * 3162u) {
        ++index;
    }
    if (index > 0 && index + 1 < count && source[index] != ABSENT_AMPLITUDE &&
        source[index - 1] != ABSENT_AMPLITUDE &&
        q8_amplitude[source[index - 1]] * 1000u > q8_amplitude[source[index]] * 3162u) {
        --index;
    }
    while (index + 1 < count && source[index] == ABSENT_AMPLITUDE) {
        ++index;
    }
    return index;
}

static const uint16_t native_output_weight[FRAME + 1] = {
    0,     1,     2,     5,     9,     13,    19,    26,    34,    43,    53,    64,    76,    89,    103,
    118,   135,   152,   170,   189,   209,   230,   252,   275,   299,   324,   350,   376,   404,   432,
    462,   492,   524,   556,   589,   623,   658,   693,   730,   767,   805,   844,   884,   925,   966,
    1008,  1051,  1095,  1140,  1185,  1231,  1278,  1325,  1374,  1423,  1472,  1523,  1574,  1625,  1678,
    1731,  1784,  1839,  1894,  1949,  2006,  2062,  2120,  2178,  2236,  2295,  2355,  2415,  2476,  2537,
    2599,  2661,  2724,  2787,  2851,  2915,  2979,  3044,  3110,  3176,  3242,  3309,  3376,  3443,  3511,
    3579,  3648,  3716,  3785,  3855,  3925,  3995,  4065,  4136,  4206,  4277,  4349,  4420,  4492,  4564,
    4636,  4708,  4781,  4853,  4926,  4999,  5072,  5145,  5219,  5292,  5365,  5439,  5512,  5586,  5660,
    5733,  5807,  5881,  5955,  6028,  6102,  6176,  6249,  6323,  6396,  6470,  6543,  6616,  6689,  6762,
    6835,  6908,  6980,  7053,  7125,  7197,  7269,  7341,  7412,  7483,  7554,  7625,  7696,  7766,  7836,
    7906,  7975,  8044,  8113,  8181,  8250,  8317,  8385,  8452,  8519,  8585,  8651,  8717,  8782,  8847,
    8911,  8975,  9039,  9102,  9165,  9227,  9289,  9350,  9411,  9471,  9531,  9590,  9649,  9707,  9765,
    9822,  9878,  9934,  9990,  10045, 10099, 10153, 10206, 10258, 10310, 10362, 10412, 10463, 10512, 10561,
    10609, 10656, 10703, 10750, 10795, 10840, 10884, 10928, 10970, 11012, 11054, 11094, 11134, 11174, 11212,
    11250, 11287, 11323, 11359, 11393, 11427, 11461, 11493, 11525, 11556, 11586, 11616, 11644, 11672, 11699,
    11725, 11751, 11775, 11799, 11822, 11844, 11866, 11886, 11906, 11925, 11943, 11961, 11977, 11993, 12007,
    12021, 12035, 12047, 12058, 12069, 12079, 12088, 12096, 12103, 12109, 12115, 12119, 12123, 12126, 12128,
    12130, 12130,
};

static void native_pull(LiveShortOverlap *work, const LiveBank *bank, const uint8_t *source, unsigned first,
                        unsigned end)
{
    const unsigned width = work->width;
    const unsigned threshold = width > 32768 ? 1073741824u / width : 32768;
    const LiveSourceRow *source_row = &bank->material.rows[work->row];
    const unsigned count = source_row->count;
    const uint8_t *amplitude = bank->material.amplitudes + source_row->first;
    const uint8_t *source_phase = bank->material.phases + source_row->first;
    unsigned previous = 0, chosen = 0, gain = 0;
    int co = 32767, si = 0;
    for (unsigned bin = first; bin < end; ++bin) {
        LiveShortComplex value = {0, 0};
        const unsigned x = bin * work->step;
        const unsigned fraction = x & 65535;
        const unsigned harmonic = (x + 32768) >> 16;
        if (harmonic && harmonic <= work->partials && fraction != 32768 &&
            (fraction < threshold || fraction >= 65536 - threshold)) {
            if (harmonic != previous) {
                previous = harmonic;
                chosen = short_source_index(amplitude, count, harmonic, width);
                unsigned chosen_amplitude = q8_amplitude[amplitude[chosen]];
                gain = chosen_amplitude >= 2 && amplitude[chosen] != ABSENT_AMPLITUDE
                           ? ((unsigned)work->levels[harmonic - 1] << 12) / chosen_amplitude
                           : 0;
                if (gain > 32768) {
                    gain = 32768;
                }
                unsigned phase = work->absolute_phase * harmonic + work->phase_offsets[harmonic - 1];
                phase -= ((uint32_t)source_phase[chosen] + 64u) << 24;
                unsigned angle = (phase + 1048576u) >> 21;
                co = sine_q15[(angle + 512) & 2047];
                si = sine_q15[angle];
            }
            const unsigned near = smaller(fraction, 65536 - fraction);
            const unsigned square = (near * near) >> 16;
            const unsigned quartic = (square * square) >> 13;
            const int32_t stretch = short_product_shift(near, (int32_t)width - 32768, 15);
            int32_t offset = (int32_t)near + short_product_shift(stretch, 65536 - quartic, 16);
            if (fraction > 32768) {
                offset = -offset;
            }
            const int32_t position =
                short_product_shift((int32_t)((chosen + 1) << 16) + offset, work->source_step, 16);
            if (gain && position >= 0 && position < 512 * 65536) {
                unsigned compact = position;
                if (compact < 128u * 65536) {
                    compact *= 2;
                } else if (compact < 256u * 65536) {
                    compact += 128u * 65536;
                } else {
                    compact = compact / 2 + 256u * 65536;
                }
                unsigned at = compact >> 16, t = compact & 65535;
                int a = q8_spectrum[source[2 * at]], b = q8_spectrum[source[2 * at + 1]];
                value.real = a + short_product_shift(q8_spectrum[source[2 * at + 2]] - a, t, 16);
                value.imag = b + short_product_shift(q8_spectrum[source[2 * at + 3]] - b, t, 16);
                value = short_rotate(value, co, si);
                value.real = short_product_shift(value.real, gain, 12);
                value.imag = short_product_shift(value.imag, gain, 12);
            }
        }
        if (!bin || bin == LIVE_NATIVE_FFT / 2) {
            value.imag = 0;
        }
        work->source[bin] = value;
    }
}

static void native_pack(LiveShortOverlap *work, unsigned first, unsigned end)
{
    for (unsigned k = first; k < end; ++k) {
        LiveShortComplex a = work->source[k], b = work->source[LIVE_NATIVE_FFT / 2 - k];
        if (!(a.real | a.imag | b.real | b.imag)) {
            work->transform[short_reverse[k]] = (LiveShortComplex){0, 0};
            continue;
        }
        LiveShortComplex delta = {a.real - b.real, a.imag + b.imag};
        delta = short_rotate(delta, sine_q15[2 * k + 512], sine_q15[2 * k]);
        unsigned destination = short_reverse[k];
        work->transform[destination] =
            (LiveShortComplex){a.real + b.real - delta.imag, a.imag - b.imag + delta.real};
    }
}

static void native_finish_transform(LiveShortComplex *data)
{
    const unsigned half = LIVE_NATIVE_FFT / 4;
    const unsigned middle = half / 2;
    LiveShortComplex *high = data + half;
    data[0] = (LiveShortComplex){data[0].real + high[0].real, data[0].imag + high[0].imag};
    for (unsigned k = 1; k < middle; ++k) {
        LiveShortComplex b = short_rotate(high[k], sine_q15[4 * k + 512], sine_q15[4 * k]);
        data[k] = (LiveShortComplex){data[k].real + b.real, data[k].imag + b.imag};
    }
    for (unsigned k = middle; k < half; ++k) {
        LiveShortComplex b = short_rotate(high[k], sine_q15[4 * k + 512], sine_q15[4 * k]);
        high[k] = (LiveShortComplex){data[k].real - b.real, data[k].imag - b.imag};
    }
}

static unsigned native_window_weight(unsigned i)
{
    return native_output_weight[smaller(i, 2 * FRAME - i)];
}

static void native_synthesize(LiveShortOverlap *work)
{

    for (unsigned i = 0; i < 2 * FRAME; i += 2) {
        unsigned index = ((i + LIVE_NATIVE_FFT - FRAME) & (LIVE_NATIVE_FFT - 1)) >> 1;
        LiveShortComplex *pair = &work->transform[index];
        pair->real = short_product_shift(pair->real, native_window_weight(i), 16);
        pair->imag = short_product_shift(pair->imag, native_window_weight(i + 1), 16);
    }
}

static int has_attack_spectrum(const LiveVoice *voice, unsigned row)
{
    const LiveSourceRow *source = &voice->bank->material.rows[voice->key->onset.first + row];
    return source->count && !(source->spectrum & 0x8000u);
}

static const uint8_t *timed_sustain_env(const LiveVoice *voice, unsigned hop)
{
    if (voice->note_off || hop >= LIVE_TIMED_STA_HOPS ||
        !has_attack_spectrum(voice, voice->key->onset.count - 1)) {
        return NULL;
    }
    return voice->bank->material.timed_sustain[voice->key - voice->bank->keys][hop];
}

static void short_begin_hop(LiveVoice *voice, unsigned count, uint32_t pitch, uint32_t requested,
                            const int *levels, unsigned partials, const uint32_t *offsets)
{
    LiveShortOverlap *work = &voice->short_overlap;
    unsigned ready = work->complete;
    work->frame_mask = work->tail_active | (ready << 1);
    work->tail_active = ready;
    if (work->frame_mask) {
        for (unsigned i = 0; i < FRAME; ++i) {
            work->frame[i] = work->tail[i] + (ready ? work->windowed[LIVE_NATIVE_FFT - FRAME + i] : 0);
        }
        if (ready) {
            memcpy(work->tail, work->windowed, sizeof work->tail);
        } else {
            memset(work->tail, 0, sizeof work->tail);
        }
    }
    work->complete = 0;
    work->active = 0;
    const int releasing = voice->stage == VOICE_RELEASE;
    const int onset = voice->stage == VOICE_ONSET;
    const unsigned onset_next = (voice->stage_sample >> 8) + 1;
    const int joining = onset && onset_next == voice->key->onset.count;
    if (!releasing && voice->note_off && !prepares_release_spectrum(voice)) {
        return;
    }

    unsigned row, source_pitch, center;
    if (releasing) {

        const unsigned next = (voice->stage_sample + FRAME) / FRAME;
        if (next >= voice->key->release.count || voice->release_samples - voice->stage_sample < 3 * FRAME) {
            return;
        }
        row = voice->key->release.first + next;
        const LiveSourceRow *source = &voice->bank->material.rows[row];
        if (!source->count || !(source->spectrum & 0x8000u)) {
            return;
        }
        source_pitch = source->pitch_q16;
        center = source_pitch;
    } else if (onset && !joining) {
        if (!has_attack_spectrum(voice, onset_next)) {
            return;
        }
        row = voice->key->onset.first + onset_next;
        source_pitch = voice->bank->material.rows[row].pitch_q16;
        center = source_pitch;
    } else {
        if (joining && !has_attack_spectrum(voice, onset_next - 1)) {
            return;
        }
        row = voice->key->sustain.first + (joining ? voice->sustain_row : voice->next_sustain_row);
        const LiveSourceRow *source = &voice->bank->material.rows[row];
        if (!source->count || (source->spectrum & 0x8000u)) {
            return;
        }
        source_pitch = voice->bank->frames[row].pitch_q16;
        center = voice->key->sustain_pitch_q16;
    }
    if (source_pitch < (50u << 16)) {
        return;
    }
    int *upcoming_levels = voice->scratch.upcoming.levels;
    uint32_t *upcoming_offsets = voice->scratch.upcoming.offsets;
    if (releasing || onset) {

        const unsigned ahead = FRAME + count;
        Spectrum endpoint;
        unsigned base_gain;
        if (releasing) {
            endpoint = spectrum_at(voice, ahead);
            pitch = apply_stationary_pitch(requested, endpoint.source_pitch, endpoint.source_center);
            const int elapsed =
                RELEASE_LEAD + (int)(voice->stage_sample + ahead);
            const int falling = elapsed - ((int)voice->key->release_voiced_hops - 5) * FRAME;
            if (falling > 0) {
                pitch = requested_pitch(pitch, -(falling * 768 / 170));
            }
            base_gain =
                lerp_q8(voiced_base_gain(&endpoint, pitch), voice->release_gain_q12, endpoint.anchor_weight);
        } else {
            requested = source_glide(voice->requested_pitch, voice->held_samples + FRAME);
            const LiveFrame *frame = &voice->bank->frames[row];
            endpoint =
                (Spectrum){.first = frame, .second = frame, .gain = 256, .harmonic_source = source_pitch};
            if (!joining) {
                const uint8_t *env = voice->bank->frame_env[voice->key->onset_env_first + onset_next];
                endpoint.first_env = endpoint.second_env = env;
                pitch = requested;
                base_gain = voiced_base_gain(&endpoint, pitch);
            } else {
                endpoint.held_env = voice->key->held_env;
                const uint8_t *timed = timed_sustain_env(voice, 0);
                if (timed) {
                    endpoint.held_env = timed;
                }
                pitch = source_glide(voice->requested_pitch, voice->held_samples);
                base_gain = voice->stationary_art_gain_q12;
            }
        }
        const unsigned spacing = (pitch + LIVE_ENV_STEP_HZ * 8) / (LIVE_ENV_STEP_HZ * 16);
        partials = smaller(LIVE_VOICE_PARTIALS, ((LIVE_ENV_POINTS << 12) - 1) / spacing);
        for (unsigned i = 0, location = spacing; i < partials; ++i, location += spacing) {
            upcoming_levels[i] =
                amplitude((output_level(harmonic_envelope(&endpoint, location)) * base_gain + 2048) >> 12);
        }
        if (onset && partials && requested > center) {

            const unsigned source_location = (center + LIVE_ENV_STEP_HZ * 8) / (LIVE_ENV_STEP_HZ * 16);
            const int source_level = output_level(harmonic_envelope(&endpoint, source_location));
            const int fundamental = amplitude((source_level * base_gain + 2048) >> 12);
            upcoming_levels[0] = larger(upcoming_levels[0], fundamental);
        }
        PulseFrame *upcoming = &voice->scratch.upcoming.pulse;
        pulse_prepare(upcoming, upcoming_levels, partials, (22050u << 16) / pitch, pitch,
                      (uint32_t)pitch_step(pitch), partials);
        pulse_offsets(upcoming, upcoming_offsets, voice->scratch.lanes);
        levels = upcoming_levels;
        offsets = upcoming_offsets;
    }
    work->row = row;
    work->release_source = releasing;
    work->width = (((requested + 4096) >> 13) << 15) / ((center + 4096) >> 13);
    work->step = (44100u << 11) / ((pitch + 1024) >> 11);
    work->source_step = (source_pitch / 44100) * 1024 + ((source_pitch % 44100) * 1024) / 44100;
    work->absolute_phase = voice->fundamental_phase + (uint32_t)pitch_step(pitch) * 512u;
    work->partials = partials;
    memcpy(work->levels, levels, partials * sizeof *levels);
    memcpy(work->phase_offsets, offsets, partials * sizeof *offsets);
    work->active = 1;
}

static void short_tick(LiveVoice *voice)
{
    LiveShortOverlap *work = &voice->short_overlap;
    if (!work->active) {
        return;
    }
    unsigned spectrum = voice->bank->material.rows[work->row].spectrum & 0x7fffu;
    const uint8_t *data =
        work->release_source ? voice->bank->release_sound[spectrum] : voice->bank->native_sound[spectrum];

    const unsigned first_bins = work->release_source ? 64 : 128;
    switch (voice->stage_sample & (FRAME - 1)) {
    case 0:
        native_pull(work, voice->bank, data, 0, first_bins);
        break;
    case 64:
        native_pull(work, voice->bank, data, first_bins, 513);
        native_pack(work, 0, 256);
        break;
    case 128:
        native_pack(work, 256, 512);
        short_fft_stages(work->transform, 512, 2, 16);
        break;
    case 192:
        short_fft_stages(work->transform, 512, 32, 256);
        native_finish_transform(work->transform);
        native_synthesize(work);
        work->complete = 1;
        break;
    }
}

static void control(LiveVoice *voice)
{
    const unsigned control_hop = voice->base_control_age >> 8;
    if (control_hop < LIVE_RELEASE_STA_HOPS + LIVE_EXTRA_STA && control_hop == voice->base_control_count) {
        voice->base_control_bend[control_hop] = voice->bend_q16;
        ++voice->base_control_count;
    }
    if (voice->stage == VOICE_ONSET) {
        update_art_base(voice);
    }
    if (voice->stage != VOICE_RELEASE && voice->note_off && !voice->release_delay) {
        begin_release(voice);
    }

    unsigned count = TILE;
    if (voice->stage == VOICE_RELEASE) {
        count = smaller(count, voice->release_samples - voice->stage_sample);
    } else {
        count = smaller(count, FRAME - (voice->stage_sample & 255));
        if (voice->note_off) {
            count = smaller(count, voice->release_delay);
        }
    }
    Spectrum s = spectrum_at(voice, count);
    if (voice->stage == VOICE_SUSTAIN && !voice->stage_sample && voice->short_overlap.complete &&
        voice->short_overlap.tail_active) {

        const unsigned age = (voice->held_samples >> 8) - voice->key->onset.count;
        const uint8_t *timed = timed_sustain_env(voice, age + 1);
        if (timed) {
            s.held_env = timed;
        }
    }

    uint32_t pitch = voice->note_off ? voice->requested_pitch
                                     : source_glide(voice->requested_pitch, voice->held_samples + count);
    const uint32_t target_pitch = pitch;
    int32_t base_gain_q12;
    if (voice->stage == VOICE_SUSTAIN) {

        base_gain_q12 = voice->stationary_art_gain_q12;
    } else {
        base_gain_q12 = (int32_t)voiced_base_gain(&s, pitch);
        if (voice->stage == VOICE_ONSET) {
            voice->stationary_art_gain_q12 = (unsigned)base_gain_q12;
        } else {
            base_gain_q12 = lerp_q8(base_gain_q12, voice->release_gain_q12, s.anchor_weight);
        }
    }
    if (voice->stage != VOICE_ONSET) {
        pitch = apply_stationary_pitch(pitch, s.source_pitch, s.source_center);
    } else if (s.anchor_weight) {
        uint32_t stationary = apply_stationary_pitch(pitch, s.source_pitch, s.source_center);
        pitch = lerp_pitch(pitch, stationary, s.anchor_weight);
    }
    if (voice->note_off) {

        int elapsed = voice->stage == VOICE_RELEASE
                          ? RELEASE_LEAD + (int)(voice->stage_sample + count)
                          : RELEASE_LEAD + (int)count - (int)voice->release_delay;
        pitch = requested_pitch(pitch, ending_bend(voice, elapsed));
    }

    int32_t target_step = pitch_step(pitch);
    voice->pitch_slew = (target_step - voice->pitch_step) / (int32_t)count;
    if (voice->stage == VOICE_SUSTAIN && voice->stage_sample &&
        (!voice->note_off || voice->short_overlap.frame_mask == 3)) {
        for (unsigned i = 0; i < voice->partials; ++i) {
            voice->partial[i].level_slew = 0;
            voice->partial[i].phase_slew = 0;
        }
        voice->recorded_gain_slew = 0;
        voice->until_control = count;
        return;
    }

    unsigned spacing = (pitch + LIVE_ENV_STEP_HZ * 8) / (LIVE_ENV_STEP_HZ * 16);
    unsigned needed = smaller(LIVE_VOICE_PARTIALS, ((LIVE_ENV_POINTS << 12) - 1) / spacing);
    voice->partials = larger(needed, voice->previous_partials);
    voice->previous_partials = needed;
    int *levels = voice->scratch.current.levels;
    for (unsigned i = 0, location = spacing; i < needed; ++i, location += spacing) {
        levels[i] = amplitude((output_level(harmonic_envelope(&s, location)) * base_gain_q12 + 2048) >> 12);
    }

    int32_t fundamental_ratio = base_gain_q12;
    if (voice->stage == VOICE_SUSTAIN && voice->key->sustain_pitch_q16) {
        fundamental_ratio = (int32_t)(((target_pitch >> 8) * 4096u) / (voice->key->sustain_pitch_q16 >> 8));
    }
    if (needed && fundamental_ratio > 4096) {
        unsigned source_location = (spacing << 12) / (unsigned)fundamental_ratio;
        int32_t source_level = output_level(harmonic_envelope(&s, source_location));
        int32_t source_amplitude = amplitude((source_level * base_gain_q12 + 2048) >> 12);
        if (source_amplitude > levels[0]) {
            levels[0] = source_amplitude;
        }
    }
    uint32_t *offsets = voice->scratch.current.offsets;
    unsigned phase_count = smaller(needed, PULSE_OUTPUT);
    PulseFrame *current = &voice->scratch.current.pulse;
    pulse_prepare(current, levels, needed, (22050u << 16) / pitch, pitch, (uint32_t)target_step, phase_count);
    pulse_offsets(current, offsets, voice->scratch.lanes);
    for (unsigned i = 0; i < voice->partials; ++i) {
        LivePartial *part = voice->partial + i;
        int32_t level = i < needed ? levels[i] : 0;
        part->level_slew = ((level << 8) - part->level) / (int32_t)count;
        part->phase_slew = 0;
        if (i < phase_count && level > 0) {
            if (part->level < 128) {
                part->offset = offsets[i];
            } else {
                part->phase_slew = (int32_t)(offsets[i] - part->offset) / (int32_t)count;
            }
        }
    }
    voice->attack_pitch_hz = (pitch + 32768) >> 16;
    control_recorded(voice, count, pitch, levels, needed);
    if (!(voice->stage_sample & (FRAME - 1))) {
        short_begin_hop(voice, count, pitch, target_pitch, levels, needed, offsets);
    }
    voice->until_control = count;
}

enum { ATTACK_TAPS = 8, ATTACK_ROWS = LIVE_ATTACK_ROWS, ATTACK_STEP = 128 };
_Static_assert(ATTACK_STEP % 64 == 0, "attack boundary must align with the render step");
_Static_assert(ATTACK_ROWS >= 2 * (LIVE_RELEASE_ONSET_HOPS + LIVE_EXTRA_ONSET) + 1,
               "attack interpolation needs an endpoint row");
typedef struct {
    unsigned row;
    int16_t decoded[2][10] __attribute__((aligned(4)));
} AttackFilterRows;

#if defined(__bfin__)
typedef uint32_t AttackPacked __attribute__((__may_alias__));

static inline uint32_t attack_coeff_pair(uint32_t a, uint32_t b, uint32_t weights)
{
    uint32_t coefficients;
    const uint32_t rounding = 32768;

    __asm__("A0 = %[rounding];\n\t"
            "A1 = A0;\n\t"
            "A1 += %[a].H * %[weights].H, A0 += %[a].L * %[weights].H;\n\t"
            "%[result].H = (A1 += %[b].H * %[weights].L), "
            "%[result].L = (A0 += %[b].L * %[weights].L) (T);"
            : [result] "=d"(coefficients)
            : [a] "d"(a), [b] "d"(b), [weights] "d"(weights), [rounding] "d"(rounding)
            : "A0", "A1", "cc");
    return coefficients;
}

static inline int32_t attack_filter_mac(const uint8_t *samples, const int16_t *a, const int16_t *b,
                                        unsigned weight)
{
    const AttackPacked *first = (const AttackPacked *)a;
    const AttackPacked *second = (const AttackPacked *)b;
    unsigned next_weight = weight << 7;

    unsigned first_weight = 32768 - next_weight - (next_weight == 0);
    uint32_t weights = (first_weight << 16) | next_weight;
    uint32_t middle = attack_coeff_pair(first[0], second[0], weights);
    int32_t sum = q8_recorded[samples[0]] * (int16_t)middle +
                  (q8_recorded[samples[-1]] + q8_recorded[samples[1]]) * (int16_t)(middle >> 16);
    for (unsigned pair = 1; pair < ATTACK_TAPS / 2; ++pair) {
        unsigned k = pair * 2;
        uint32_t coefficients = attack_coeff_pair(first[pair], second[pair], weights);
        sum += (q8_recorded[samples[-(int)k]] + q8_recorded[samples[k]]) * (int16_t)coefficients;
        sum +=
            (q8_recorded[samples[-(int)k - 1]] + q8_recorded[samples[k + 1]]) * (int16_t)(coefficients >> 16);
    }
    uint32_t last = attack_coeff_pair(first[4], second[4], weights);
    return sum + (q8_recorded[samples[-8]] + q8_recorded[samples[8]]) * (int16_t)last;
}
#endif

static int32_t recorded_attack_sample(const uint8_t *pcm, const LiveKey *key, const LiveBank *bank,
                                      unsigned at, AttackFilterRows *rows)
{
    const uint8_t *samples = pcm + at;
    unsigned relative = at - key->onset.recorded_first;
    unsigned row = relative / ATTACK_STEP;
    if (row >= 2 * (unsigned)key->onset.count || row >= ATTACK_ROWS - 1) {
        return q8_recorded[samples[0]];
    }
    if (row != rows->row) {
        const unsigned note = key - bank->keys;
        uint8_t (*const filter)[10] = bank->packed.attack_filter + bank->packed.attack_offsets[note] + row;
        for (unsigned tap = 0; tap < 10; ++tap) {
            rows->decoded[0][tap] = q8_filter[filter[0][tap]];
            rows->decoded[1][tap] = q8_filter[filter[1][tap]];
        }
        rows->row = row;
    }
    const int16_t *a = rows->decoded[0];
    const int16_t *b = rows->decoded[1];
    unsigned weight = 2 * (relative & (ATTACK_STEP - 1));
#if defined(__bfin__)
    if (relative >= ATTACK_TAPS) {
        return (attack_filter_mac(samples, a, b, weight) + 2048) >> 12;
    }
#endif
    int32_t sum = q8_recorded[samples[0]] * lerp_q8(a[0], b[0], weight);
    for (unsigned k = 1; k <= ATTACK_TAPS; ++k) {
        int32_t left = k <= relative ? q8_recorded[samples[-(int)k]] : 0;
        sum += (left + q8_recorded[samples[k]]) * lerp_q8(a[k], b[k], weight);
    }
    return (sum + 2048) >> 12;
}

static unsigned recorded_join_gain(unsigned i)
{

    return (32768 - sine_q15[512 + i * 4]) >> 1;
}

static void render_recorded(LiveVoice *voice, int32_t *mix, unsigned count)
{
    unsigned elapsed;
    const LiveTrack *track = recorded_track(voice, &elapsed);
    unsigned is_release = voice->stage == VOICE_RELEASE;
    const uint8_t *pcm = voice->bank->recorded;
    unsigned at = track->recorded_first + elapsed;
    unsigned terminal = track->recorded_first + track->count * FRAME;
    unsigned end = terminal + FRAME;
    LiveRecordedCursor *current = &voice->recorded;
    LiveRecordedCursor *previous = &voice->recorded_previous;
    if (current->next != at || current->end != end) {
        *previous = *current;
        voice->recorded_fade = FRAME;
    }
    const LiveKey *attack = voice->stage == VOICE_ONSET ? voice->key : 0;
    unsigned fade = voice->recorded_fade;
    unsigned old = previous->next;
    int32_t gain = current->gain;
    int32_t slope = voice->recorded_gain_slew;
    int32_t previous_gain = (previous->gain + 128) >> 8;
    AttackFilterRows filter, previous_filter;
    filter.row = previous_filter.row = UINT32_MAX;
    for (unsigned j = 0; j < count; ++j) {
        int32_t value = attack     ? recorded_attack_sample(pcm, attack, voice->bank, at, &filter)
                        : at < end ? q8_recorded[pcm[at]]
                                   : 0;
        if (is_release && at >= terminal) {
            unsigned remaining = at < end ? end - at : 0;
            unsigned callback_end = voice->release_samples - voice->stage_sample - j - 1;
            remaining = smaller(remaining, callback_end);
            value = (value * (int32_t)recorded_join_gain(remaining) + 16384) >> 15;
        }
        value = short_product_shift(value, (gain + 128) >> 8, 15);
        if (fade) {
            int32_t prior = 0;
            if (previous_gain && old < previous->end) {
                prior = previous->attack ? recorded_attack_sample(pcm, previous->attack, voice->bank, old,
                                                                  &previous_filter)
                                         : q8_recorded[pcm[old]];
                prior = (prior * previous_gain + 16384) >> 15;
            }
            unsigned weight = recorded_join_gain(FRAME - fade--);

            value = lerp_q8(prior, value, (weight + 64) >> 7);
            ++old;
        }
        mix[j] += value;
        gain += slope;
        ++at;
    }
    voice->recorded_fade = fade;
    previous->next = old;
    *current = (LiveRecordedCursor){at, end, gain, attack};
}

static unsigned attack_group(unsigned hz)
{
    return (hz >= 4500) + (hz >= 6000) + (hz >= 8000) + (hz >= 12000);
}

static void attack_gains(const LiveVoice *voice, unsigned count, int32_t first[5], int32_t last[5])
{
    unsigned row = voice->stage_sample / ATTACK_STEP;
    unsigned weight = 2 * (voice->stage_sample & (ATTACK_STEP - 1));
    if (row + 1 >= ATTACK_ROWS || row + 1 >= 2 * (unsigned)voice->key->onset.count + 1) {
        return;
    }
    unsigned note = voice->key - voice->bank->keys;
    const LiveBank *bank = voice->bank;
    uint8_t (*const gains)[4] = bank->packed.attack_gain + bank->packed.attack_offsets[note];
    for (unsigned band = 1; band < 5; ++band) {
        const unsigned a = q8_gain[gains[row][band - 1]];
        const unsigned b = q8_gain[gains[row + 1][band - 1]];
        first[band] = lerp_q8(a, b, weight);
        last[band] = lerp_q8(a, b, weight + 2 * count);
    }
}

static void apply_tremolo(LiveVoice *voice, int16_t *out, unsigned count)
{

    const int32_t target = voice->stage == VOICE_SUSTAIN && !voice->note_off ? voice->tremolo_target : 0;
    int32_t depth = voice->tremolo_depth;
    if (!target && !depth) {
        return;
    }

    uint32_t phase = voice->tremolo_phase;
    for (unsigned j = 0; j < count; ++j) {
        const unsigned index = phase >> 21;
        const int32_t wave = lerp_q8(sine_q15[index], sine_q15[(index + 1) & 2047], (phase >> 13) & 255);
        const int32_t gain = 32768 - ((depth * (32767 - wave) + 32768) >> 16);
        out[j] = (int16_t)((out[j] * gain + 16384) >> 15);
        phase += TREMOLO_PHASE_STEP;
        if (depth < target) {
            depth += smaller(target - depth, TREMOLO_DEPTH_STEP);
        } else if (depth > target) {
            depth -= smaller(depth - target, TREMOLO_DEPTH_STEP);
        }
    }
    voice->tremolo_phase = phase;
    voice->tremolo_depth = depth;
}

static void render_tile(LiveVoice *voice, int16_t *out, unsigned count)
{
    if (voice->short_overlap.frame_mask == 3) {
        for (unsigned i = 0; i < voice->partials; ++i) {
            LivePartial *part = voice->partial + i;
            if ((part->level + 128) >> 8 || part->level_slew) {
                part->level += part->level_slew * (int32_t)count;
                part->offset += (uint32_t)part->phase_slew * count;
            }
        }
        voice->fundamental_phase += (uint32_t)voice->pitch_step * count +
                                    (uint32_t)voice->pitch_slew * (count * (count - 1) / 2);
        voice->pitch_step += voice->pitch_slew * (int32_t)count;
        unsigned elapsed;
        const LiveTrack *track = recorded_track(voice, &elapsed);
        voice->recorded.next = track->recorded_first + elapsed + count;
        voice->recorded.end = track->recorded_first + (track->count + 1) * FRAME;
        voice->recorded.attack = voice->stage == VOICE_ONSET ? voice->key : 0;
        voice->recorded.gain += voice->recorded_gain_slew * (int32_t)count;
        voice->recorded_fade = 0;
        for (unsigned j = 0; j < count; ++j) {
            int32_t sample = voice->short_overlap.frame[(voice->stage_sample + j) & (FRAME - 1)];
            if (sample > 32767) {
                sample = 32767;
            }
            if (sample < -32768) {
                sample = -32768;
            }
            out[j] = (int16_t)sample;
        }
        apply_tremolo(voice, out, count);
        return;
    }
    int32_t *mix = voice->scratch.mix;
    memset(mix, 0, count * sizeof mix[0]);
    uint32_t phase = voice->fundamental_phase;
    uint32_t step = (uint32_t)voice->pitch_step;
    uint32_t slew = (uint32_t)voice->pitch_slew;
    uint32_t last_step = step + slew * (count - 1);
    unsigned highest_step = larger(step, last_step);
    unsigned mask = voice->short_overlap.frame_mask;
    unsigned safe_harmonics = UINT32_C(0x7ff00000) / highest_step;
    int32_t first_gain[5] = {4096, 4096, 4096, 4096, 4096};
    int32_t last_gain[5] = {4096, 4096, 4096, 4096, 4096};
    unsigned attack_pitch = voice->stage == VOICE_ONSET ? voice->attack_pitch_hz : 0;
    if (attack_pitch) {
        attack_gains(voice, count, first_gain, last_gain);
    }
    for (unsigned i = 0; i < voice->partials; ++i) {
        LivePartial *part = voice->partial + i;
        int32_t level = part->level, level_slew = part->level_slew;
        if ((level + 128) >> 8 || level_slew) {
            int32_t next_level = level + level_slew * (int32_t)count;
            if (attack_pitch) {
                unsigned group = attack_group((i + 1) * attack_pitch);
                if (first_gain[group] != 4096 || last_gain[group] != 4096) {
                    level = short_product_shift(level, first_gain[group], 12);
                    int32_t end = short_product_shift(next_level, last_gain[group], 12);
                    int32_t distance = end - level;
                    level_slew = count == TILE ? distance / TILE : distance / (int32_t)count;
                }
            }
            uint32_t p = phase * (i + 1) + part->offset;
            uint32_t d = step * (i + 1) + (uint32_t)part->phase_slew;
            uint32_t dd = slew * (i + 1);
            if (i < safe_harmonics) {
                for (unsigned j = 0; j < count; ++j) {
                    unsigned k = (p + UINT32_C(1048576)) >> 21;
                    mix[j] += (sine_q15[k] * ((level + 128) >> 8) + 16384) >> 15;
                    p += d;
                    d += dd;
                    level += level_slew;
                }
            } else {

                uint32_t limit = UINT32_C(0x7ff00000) / (i + 1);
                unsigned first = 0, end = count;
                if (step <= limit) {
                    end = (limit - step) / slew + 1;
                } else if (last_step <= limit) {
                    first = (step - limit - 1) / (0u - slew) + 1;
                    p += d * first + dd * (first * (first - 1) / 2);
                    d += dd * first;
                    level += level_slew * (int32_t)first;
                } else {
                    end = 0;
                }
                for (unsigned j = first; j < end; ++j) {
                    unsigned k = (p + UINT32_C(1048576)) >> 21;
                    mix[j] += (sine_q15[k] * ((level + 128) >> 8) + 16384) >> 15;
                    p += d;
                    d += dd;
                    level += level_slew;
                }
            }
            part->level = next_level;
            part->offset += (uint32_t)part->phase_slew * count;
        }
    }
    voice->fundamental_phase += step * count + slew * (count * (count - 1) / 2);
    voice->pitch_step += voice->pitch_slew * (int32_t)count;
    render_recorded(voice, mix, count);
    if (mask) {
        for (unsigned j = 0; j < count; ++j) {
            unsigned i = (voice->stage_sample + j) & (FRAME - 1);
            unsigned dry =
                mask == 2 ? 32768 - recorded_join_gain(i) : recorded_join_gain(i);
            mix[j] = voice->short_overlap.frame[i] + short_product_shift(mix[j], dry, 15);
        }
    }
    for (unsigned j = 0; j < count; ++j) {
        int32_t sample = mix[j];
        if (sample > 32767) {
            sample = 32767;
        }
        if (sample < -32768) {
            sample = -32768;
        }
        out[j] = (int16_t)sample;
    }
    apply_tremolo(voice, out, count);
}

static inline void clear_voice_words(void *area, size_t bytes)
{
    typedef uint32_t Word __attribute__((may_alias));
    Word *words = area;
    for (size_t i = 0; i < bytes / sizeof *words; ++i)
        words[i] = 0;
}

static void reset_voice(LiveVoice *voice, const LiveBank *bank)
{
    const size_t transform_start = offsetof(LiveVoice, short_overlap);
    const size_t transform_end = offsetof(LiveVoice, short_overlap.frame);
    _Static_assert(offsetof(LiveVoice, short_overlap) % 4 == 0 &&
                   offsetof(LiveVoice, short_overlap.frame) % 4 == 0 &&
                   offsetof(LiveVoice, scratch) % 4 == 0, "Word-aligned reset spans");
    clear_voice_words(voice, transform_start);
    clear_voice_words((uint8_t *)voice + transform_end, offsetof(LiveVoice, scratch) - transform_end);
    voice->bank = bank;
}

void live_voice_tune(LiveVoice *voice, unsigned midi, uint32_t tuning_q30)
{
    const uint64_t scaled = (uint64_t)midi_hz_q16[midi - 53 - voice->bank->pitch_offset] * tuning_q30;
    voice->nominal_pitch = (uint32_t)((scaled + (1u << 29)) >> 30);
    voice->base_tuning_q16 = base_tuning(tuning_q30);
    voice->art_base_dirty = 1;
    voice->requested_pitch = requested_pitch(voice->nominal_pitch, voice->bend_q16);
    voice->until_control = 0;
}

void live_voice_start_fresh(LiveVoice *voice, const LiveBank *bank, unsigned midi, uint32_t tuning_q30,
                            int32_t bend_q16)
{
    reset_voice(voice, bank);
    voice->bend_q16 = bend_q16;
    const LiveKey *key = live_bank_key(voice->bank, midi);
    if (!key || !key->onset.count || !key->sustain.count || !key->release.count) {
        return;
    }
    voice->key = key;
    live_voice_tune(voice, midi, tuning_q30);
    voice->pitch_step = pitch_step(source_glide(voice->requested_pitch, 0));

    live_sustain_start(&voice->sustain, key->sustain.count, 20);
    voice->sustain_row = live_sustain_next(&voice->sustain);
    voice->next_sustain_row = next_sustain_row(voice);
    voice->stage = VOICE_ONSET;
    voice->art_base_row = UINT32_MAX;
    voice->tremolo_phase = UINT32_C(1) << 30;
}

void live_voice_off(LiveVoice *voice)
{
    if (!live_voice_active(voice) || voice->note_off) {
        return;
    }

    voice->release_spectral = voice->stage == VOICE_SUSTAIN;
    voice->note_off = 1;
    voice->release_delay = RELEASE_LEAD;
    unsigned until_sustain = 0;
    if (voice->stage == VOICE_ONSET) {

        until_sustain = voice->key->onset.count * FRAME - voice->stage_sample;
        voice->release_delay = larger(voice->release_delay, until_sustain + FRAME);
    }
    const unsigned elapsed = voice->release_delay - until_sustain;
    const unsigned within_hop = until_sustain ? 0 : voice->stage_sample;
    unsigned hops = (within_hop + elapsed - 1) >> 8;
    unsigned row = voice->sustain_row;
    if (hops) {
        LiveSustain future = voice->sustain;
        row = voice->next_sustain_row;
        while (--hops) {
            row = live_sustain_next(&future);
        }
    }
    const int32_t pitch = note_base_pitch(voice);
    const int32_t left_pitch = pitch + ending_bend(voice, RELEASE_LEAD - FRAME);
    const int32_t right_pitch = pitch + ending_bend(voice, RELEASE_LEAD);
    const LiveBank *bank = voice->bank;
    const unsigned key = voice->key - bank->keys;
    const LiveBaseCurve *stationary =
        bank->packed.bases + bank->packed.base_offsets[key] + voice->key->onset.count;
    const unsigned first = bank->packed.stationary_start[key];
    const LiveBaseCurve *left = stationary + (row - first);
    const LiveBaseCurve *right = stationary + (voice->key->sustain.count - first);

    voice->release_left_base_q16 =
        evaluate_base(left, left_pitch + source_control_bend(voice, left->source_index),
                      left_pitch + voice->bend_q16, NULL);
    voice->release_right_base_q16 =
        evaluate_base(right, right_pitch + source_control_bend(voice, right->source_index),
                      right_pitch + voice->bend_q16, NULL);

    if (voice->stage == VOICE_SUSTAIN && voice->sustain_unit_start) {
        carry_release_span(voice);
    } else {
        release_span_from_endpoints(voice);
    }
    voice->art_base_dirty = 1;
    voice->until_control = 0;
}

void live_voice_bend(LiveVoice *voice, int32_t semitones_q16)
{
    if (semitones_q16 > LIVE_VOICE_OCTAVE) {
        semitones_q16 = LIVE_VOICE_OCTAVE;
    }
    if (semitones_q16 < -LIVE_VOICE_OCTAVE) {
        semitones_q16 = -LIVE_VOICE_OCTAVE;
    }
    if (semitones_q16 == voice->bend_q16) {
        return;
    }
    voice->bend_q16 = semitones_q16;
    voice->art_base_dirty = 1;
    voice->requested_pitch = requested_pitch(voice->nominal_pitch, semitones_q16);
    voice->until_control = 0;
}

void live_voice_tremolo(LiveVoice *voice, unsigned depth_q15)
{

    voice->tremolo_target = (smaller(depth_q15, 32768) * 3 + 2) >> 2;
}

int live_voice_active(const LiveVoice *voice)
{
    return voice->stage != VOICE_IDLE;
}

static inline __attribute__((always_inline)) void render_voice(LiveVoice *voice, int16_t *mono,
                                                              unsigned samples, int final)
{
    while (samples && live_voice_active(voice)) {
        if (!voice->until_control) {
            control(voice);
        }
        unsigned count = smaller(voice->until_control, samples);
        count = smaller(count, 64 - (voice->stage_sample & 63));
        if (!final || count != samples) {
            short_tick(voice);
        }
        render_tile(voice, mono, count);
        advance(voice, count);
        voice->until_control -= count;
        mono += count;
        samples -= count;
    }
    if (samples) {
        memset(mono, 0, samples * sizeof mono[0]);
    }
}

void live_voice_render(LiveVoice *voice, int16_t *mono, unsigned samples)
{
    render_voice(voice, mono, samples, 0);
}

void live_voice_render_final(LiveVoice *voice, int16_t *mono, unsigned samples)
{
    render_voice(voice, mono, samples, 1);
}
