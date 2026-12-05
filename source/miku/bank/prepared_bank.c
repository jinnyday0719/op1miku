#include "live_bank.h"
#include "bank_sections.h"

#include <stddef.h>
#include <string.h>

static const char signature[8] = {'M', 'I', 'K', 'U', 'Q', '8', 'B', '1'};
static const char response_tag[8] = {'R', 'E', 'S', 'P', 'O', 'N', 'S', '3'};
#define COMPACT_FLAG (UINT32_C(1) << 31)
#define MATERIAL_FLAG (UINT32_C(1) << 30)
#define PACKED_TABLE_FLAG (UINT32_C(1) << 31)
#define SPARSE_FRAME_FLAG (UINT32_C(1) << 30)
enum { HEADER_BYTES = 20, COMMAND_BYTES = 4, OPCODE_SHIFT = 30 };
enum { LITERAL, ZERO_FILL, BACK_COPY };
_Static_assert(sizeof(LiveSourceRow) == 12 && offsetof(LiveMaterial, count) == 8, "harmonic bank layout");

#if !defined(__BYTE_ORDER__) || __BYTE_ORDER__ != __ORDER_LITTLE_ENDIAN__
#error "The SCB layout requires a little-endian target"
#endif
_Static_assert(sizeof(LiveTrack) == 8 && offsetof(LiveTrack, recorded_first) == 4, "SCB track layout");
_Static_assert(sizeof(LiveFrame) == 16 && offsetof(LiveFrame, probe_amplitude) == 8 &&
                   offsetof(LiveFrame, pitch_q16) == 12,
               "Q8 frame layout");
_Static_assert(sizeof(LiveBaseNeighbor) == 16 && sizeof(LiveBaseCurve) == 52, "SCB release base layout");
_Static_assert(sizeof(LiveKey) == 144 && offsetof(LiveKey, release_voiced_hops) == 24 &&
                   offsetof(LiveKey, onset_env_first) == 26 && offsetof(LiveKey, held_env) == 28 &&
                   offsetof(LiveKey, held_source_q16) == 108 && offsetof(LiveKey, sustain_pitch_q16) == 112 &&
                   offsetof(LiveKey, sustain_neighbors) == 116 && offsetof(LiveKey, release_env_first) == 140,
               "Q8 key layout");

#define BANK_PAYLOAD_FIELDS(X)                                                                               \
    X(KEYS, keys)                                                                                            \
    X(FRAMES, frames) X(FRAME_ENVELOPES, frame_env) X(RECORDED, recorded) X(NATIVE_SOUND, native_sound)      \
        X(RELEASE_SOUND, release_sound) X(RELEASE_RESPONSE, release_response)                                \
            X(ONSET_RESPONSE, packed.onset_response) X(RELEASE_BASES, packed.bases)                          \
                X(MATERIAL_ROWS, material.rows) X(MATERIAL_AMPLITUDES, material.amplitudes)                  \
                    X(MATERIAL_PHASES, material.phases) X(MATERIAL_ATTACK_FILTER, packed.attack_filter)      \
                        X(MATERIAL_ATTACK_GAIN, packed.attack_gain)                                          \
                            X(MATERIAL_STA_TIMED, material.timed_sustain)

static const uint8_t *section_data(const LiveBank *bank, unsigned section)
{
    switch (section) {
#define DATA_CASE(id, field)                                                                                 \
    case id:                                                                                                 \
        return (const uint8_t *)bank->field;
        BANK_PAYLOAD_FIELDS(DATA_CASE)
#undef DATA_CASE
    case RELEASE_RESPONSE_TAG:
        return bank->release_response_tag;
    case MATERIAL_HEADER:
        return (const uint8_t *)bank->material.tag;
    default:
        return NULL;
    }
}

static uint32_t get32(const uint8_t *p)
{
    return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

typedef uint32_t BankWord __attribute__((may_alias));

uint32_t live_bank_crc32(uint32_t crc, const void *data, uint32_t bytes)
{
    static const uint32_t table[4][256] = {
#include "prepared_crc32.inc"
    };
    const uint8_t *p = data;
    while (bytes && ((uintptr_t)p & 3u)) {
        crc = (crc >> 8) ^ table[0][(crc ^ *p++) & 255];
        --bytes;
    }
    while (bytes >= 4) {
        crc ^= *(const BankWord *)p;
        crc = table[3][crc & 255] ^ table[2][(crc >> 8) & 255] ^ table[1][(crc >> 16) & 255] ^
              table[0][crc >> 24];
        p += 4;
        bytes -= 4;
    }
    while (bytes--) {
        crc = (crc >> 8) ^ table[0][(crc ^ *p++) & 255];
    }
    return crc;
}

static int uses_commands(unsigned section)
{
    return section != RELEASE_RESPONSE_TAG && section != MATERIAL_HEADER;
}

static unsigned load_section_size(const LiveBankLoader *loader, unsigned section)
{
    const LiveMaterial *material = &loader->bank->material;
    const LivePackedTables *packed = &loader->bank->packed;
    switch (section) {
    case KEYS:
        return LIVE_KEY_COUNT * sizeof(LiveKey);
    case FRAMES:
        return loader->frame_count * sizeof(LiveFrame);
    case FRAME_ENVELOPES:
        return loader->envelope_count * sizeof(loader->bank->frame_env[0]);
    case RECORDED:
        return loader->recorded_count * sizeof(loader->bank->recorded[0]);
    case NATIVE_SOUND:
        return loader->bank->native_count * sizeof(loader->bank->native_sound[0]);
    case RELEASE_SOUND:
        return loader->bank->release_count * sizeof(loader->bank->release_sound[0]);
    case RELEASE_RESPONSE:
        return LIVE_KEY_COUNT * sizeof(loader->bank->release_response[0]);
    case ONSET_RESPONSE:
        return packed->onset_count * sizeof(packed->onset_response[0]);
    case RELEASE_BASES:
        return packed->base_count * sizeof(packed->bases[0]);
    case RELEASE_RESPONSE_TAG:
        return sizeof response_tag;
    case MATERIAL_HEADER:
        return 12;
    case MATERIAL_ROWS:
        return loader->frame_count * sizeof(LiveSourceRow);
    case MATERIAL_AMPLITUDES:
        return material->count * sizeof(material->amplitudes[0]);
    case MATERIAL_PHASES:
        return material->count;
    case MATERIAL_ATTACK_FILTER:
        return packed->attack_count * sizeof(packed->attack_filter[0]);
    case MATERIAL_ATTACK_GAIN:
        return packed->attack_count * sizeof(packed->attack_gain[0]);
    case MATERIAL_STA_TIMED:
        return LIVE_KEY_COUNT * sizeof(material->timed_sustain[0]);
    default:
        return 0;
    }
}

#ifdef LIVE_BANK_SIZED
static void set_section_data(LiveBank *bank, unsigned section, void *memory)
{
    switch (section) {
#define SET_CASE(id, field)                                                                                  \
    case id:                                                                                                 \
        bank->field = memory;                                                                                \
        break;
        BANK_PAYLOAD_FIELDS(SET_CASE)
#undef SET_CASE
    }
}

static int allocate_sections(LiveBankLoader *loader, unsigned first, unsigned end)
{
    uint32_t bytes = 0;
    for (unsigned section = first; section < end; ++section) {
        bytes += (load_section_size(loader, section) + 3u) & ~3u;
    }
    uint8_t *memory = loader->allocate(bytes);
    if (!memory) {
        return 0;
    }
    for (unsigned section = first; section < end; ++section) {
        set_section_data(loader->bank, section, memory);
        memory += (load_section_size(loader, section) + 3u) & ~3u;
    }
    return 1;
}

void live_bank_free_sized(LiveBank *bank, LiveBankFree release)
{
    if (bank->material.rows) {
        release(bank->material.rows);
    }
    if (bank->release_sound) {
        release(bank->release_sound);
    }
    if (bank->native_sound) {
        release(bank->native_sound);
    }
    if (bank->keys) {
        release(bank->keys);
    }
    memset(bank, 0, sizeof *bank);
}
#endif
#undef BANK_PAYLOAD_FIELDS

static int valid_material(const LiveBankLoader *loader)
{
    const LiveMaterial *m = &loader->bank->material;
    for (unsigned i = 0; i < loader->frame_count; ++i) {
        const LiveSourceRow *row = &m->rows[i];
        if (!row->count) {
            continue;
        }
        unsigned spectrum = row->spectrum & 0x7fffu;
        if (row->first > m->count || row->count > m->count - row->first ||
            spectrum >=
                ((row->spectrum & 0x8000u) ? loader->bank->release_count : loader->bank->native_count) ||
            row->pitch_q16 < (50u << 16) || row->pitch_q16 >= (4000u << 16)) {
            return 0;
        }
    }
    return 1;
}

static int valid_track(const LiveTrack *track, const LiveBankLoader *loader)
{
    const uint32_t samples = track->count * LIVE_FRAME_SAMPLES + LIVE_RECORDED_GUARD;
    return track->count && (uint32_t)track->first + track->count <= loader->frame_count &&
           track->recorded_first <= loader->recorded_count &&
           samples <= loader->recorded_count - track->recorded_first;
}

static int valid_keys(const LiveBankLoader *loader)
{
    for (unsigned i = 0; i < LIVE_KEY_COUNT; ++i) {
        const LiveKey *key = &loader->bank->keys[i];
        const uint32_t pitch = key->sustain_pitch_q16;
        if (!valid_track(&key->onset, loader) || !valid_track(&key->sustain, loader) ||
            key->onset.count > LIVE_RELEASE_ONSET_HOPS + LIVE_EXTRA_ONSET ||
            key->sustain.count > LIVE_RELEASE_STA_HOPS + LIVE_EXTRA_STA ||
            !valid_track(&key->release, loader) || key->release.count > 256 ||
            key->release_voiced_hops > key->release.count ||
            (uint32_t)key->onset_env_first + key->onset.count > loader->envelope_count ||
            (uint32_t)key->release_env_first + key->release.count > loader->envelope_count ||
            pitch < (50u << 16) || pitch >= (4000u << 16) ||
            key->held_source_q16 >= (LIVE_SAMPLE_RATE / 2u << 16)) {
            return 0;
        }
        for (unsigned side = 0; side < 2; ++side) {
            const LiveSustainNeighbor *neighbor = &key->sustain_neighbors[side];
            if (!neighbor->track.count) {
                continue;
            }
            if (!valid_track(&neighbor->track, loader) || neighbor->pitch_q16 < (50u << 16) ||
                neighbor->pitch_q16 >= (4000u << 16) ||
                (side == 0 ? neighbor->pitch_q16 >= pitch : neighbor->pitch_q16 <= pitch)) {
                return 0;
            }
        }
    }
    return 1;
}

void live_bank_build_table_offsets(LiveBank *bank)
{

    static const uint8_t cut_start[LIVE_STATIONARY_ROWS + 1] = {
#include "../schedule/compact_starts.inc"
    };
    LivePackedTables *tables = &bank->packed;
    unsigned weights = 0, curves = 0, attack = 0;
    for (unsigned k = 0; k < LIVE_KEY_COUNT; ++k) {
        const unsigned onset = bank->keys[k].onset.count;
        const unsigned sustain = bank->keys[k].sustain.count;
        for (unsigned row = 0; row < onset; ++row) {
            tables->onset_offsets[k][row] = weights;

            int elapsed = onset < LIVE_RELEASE_LEAD_HOPS ? (int)row + 1
                                                         : LIVE_RELEASE_LEAD_HOPS + (int)row - (int)onset;
            if (elapsed > 0) {
                weights += (elapsed * LIVE_RELEASE_ONSET_WEIGHTS + LIVE_RELEASE_LEAD_HOPS - 1) /
                           LIVE_RELEASE_LEAD_HOPS;
            }
        }
        unsigned start = onset < LIVE_RELEASE_LEAD_HOPS ? LIVE_RELEASE_LEAD_HOPS - 1 - onset : 0;
        if (start > cut_start[sustain]) {
            start = cut_start[sustain];
        }
        tables->stationary_start[k] = start;
        tables->base_offsets[k] = curves;
        tables->attack_offsets[k] = attack;
        curves += onset + sustain - start + 1;
        attack += 2 * onset + 1;
    }
    tables->onset_count = weights;
    tables->base_count = curves;
    tables->attack_count = attack;
}

static int start_prepared(LiveBankLoader *loader, LiveBank *bank, LiveBankRead read, void *context,
                          uint32_t file_size)
{
    if (loader) {
        loader->read = NULL;
    }
    if (!bank) {
        return LIVE_BANK_LOAD_FORMAT;
    }
    bank->ready = 0;
    bank->frame_count = 0;
    bank->recorded_count = 0;

    uint8_t header[HEADER_BYTES], counts[12];
    if (!loader || !read || file_size < sizeof header + sizeof counts) {
        return LIVE_BANK_LOAD_FORMAT;
    }
    if (!read(context, 0, header, sizeof header)) {
        return LIVE_BANK_LOAD_IO;
    }
    if (memcmp(header, signature, sizeof signature)) {
        return LIVE_BANK_LOAD_FORMAT;
    }
    const uint32_t raw_frames = get32(header + 8), recorded = get32(header + 12);
    const uint32_t frames = raw_frames & ~(COMPACT_FLAG | MATERIAL_FLAG);
    if (!(raw_frames & MATERIAL_FLAG) || !frames || frames > LIVE_FRAME_CAPACITY || !recorded ||
        recorded > LIVE_RECORDED_CAPACITY) {
        return LIVE_BANK_LOAD_FORMAT;
    }
    if (!read(context, sizeof header, counts, sizeof counts)) {
        return LIVE_BANK_LOAD_IO;
    }
    uint32_t raw_native = get32(counts);
    const uint32_t layout_flags = PACKED_TABLE_FLAG | SPARSE_FRAME_FLAG;
    if ((raw_native & layout_flags) != layout_flags) {
        return LIVE_BANK_LOAD_FORMAT;
    }
    bank->native_count = raw_native & ~layout_flags;
    bank->release_count = get32(counts + 4);
    const uint32_t envelope_count = get32(counts + 8);
    if (!bank->native_count || bank->native_count > LIVE_NATIVE_CAPACITY ||
        bank->release_count > LIVE_RELEASE_SPECTRA || !envelope_count || envelope_count > frames) {
        return LIVE_BANK_LOAD_FORMAT;
    }
    memset(loader, 0, offsetof(LiveBankLoader, input));
    loader->bank = bank;
    loader->context = context;
    loader->crc = live_bank_crc32(live_bank_crc32(UINT32_MAX, header + 8, 8), counts, sizeof counts);
    loader->expected_crc = get32(header + 16);
    loader->file_size = file_size;
    loader->file_offset = sizeof header + sizeof counts;
    loader->frame_count = frames;
    loader->recorded_count = recorded;
    loader->envelope_count = envelope_count;
    loader->compact = !!(raw_frames & COMPACT_FLAG);

    uint32_t min_size = loader->file_offset + load_section_size(loader, MATERIAL_HEADER);
    for (unsigned section = KEYS; section < BASE_SECTION_COUNT; ++section) {
        unsigned size = load_section_size(loader, section);
        min_size += size && loader->compact && uses_commands(section) ? COMMAND_BYTES : size;
    }
    if (file_size < min_size) {
        return LIVE_BANK_LOAD_FORMAT;
    }
    loader->read = read;
    return 1;
}

#ifdef LIVE_BANK_SIZED
int live_bank_start_sized(LiveBankLoader *loader, LiveBank *bank, LiveBankRead read, void *context,
                          uint32_t file_size, LiveBankAllocate allocate)
{
    if (!bank) {
        return LIVE_BANK_LOAD_FORMAT;
    }
    memset(bank, 0, sizeof *bank);
    int result = start_prepared(loader, bank, read, context, file_size);
    if (result != 1) {
        return result;
    }
    loader->allocate = allocate;
    if (!allocate || !allocate_sections(loader, KEYS, NATIVE_SOUND) ||
        !allocate_sections(loader, NATIVE_SOUND, RELEASE_SOUND)) {
        loader->read = NULL;
        return LIVE_BANK_LOAD_MEMORY;
    }
    return 1;
}
#else
int live_bank_start_prepared(LiveBankLoader *loader, LiveBank *bank, LiveBankRead read, void *context,
                             uint32_t file_size)
{
    return start_prepared(loader, bank, read, context, file_size) == 1;
}
#endif

static void copy_buffer(uint8_t *destination, const uint8_t *source, unsigned bytes)
{
    if (!(((uintptr_t)destination | (uintptr_t)source) & 3u)) {
        unsigned words = bytes / 4;
        for (unsigned i = 0; i < words; ++i) {
            ((BankWord *)destination)[i] = ((const BankWord *)source)[i];
        }
        destination += words * 4;
        source += words * 4;
        bytes -= words * 4;
    }
    for (unsigned i = 0; i < bytes; ++i) {
        destination[i] = source[i];
    }
}

static void zero_buffer(uint8_t *out, unsigned bytes)
{
    while (bytes && ((uintptr_t)out & 3u)) {
        *out++ = 0;
        --bytes;
    }
    unsigned words = bytes / 4;
    for (unsigned i = 0; i < words; ++i) {
        ((BankWord *)out)[i] = 0;
    }
    out += words * 4;
    bytes -= words * 4;
    for (unsigned i = 0; i < bytes; ++i) {
        out[i] = 0;
    }
}

static int read_payload(LiveBankLoader *loader, uint8_t *out, unsigned limit, unsigned *budget, int buffered)
{
    unsigned take = limit < *budget ? limit : *budget;
    unsigned available = loader->file_size - loader->file_offset;
    if (take > available) {
        return LIVE_BANK_LOAD_FORMAT;
    }

    if (loader->input_start == loader->input_end && buffered && take < sizeof loader->input &&
        *budget >= 64) {
        unsigned refill = *budget / 2;
        if (refill > sizeof loader->input) {
            refill = sizeof loader->input;
        }
        if (refill > available) {
            refill = available;
        }
        if (!loader->read(loader->context, loader->file_offset, loader->input, refill)) {
            return LIVE_BANK_LOAD_IO;
        }
        loader->crc = live_bank_crc32(loader->crc, loader->input, refill);
        loader->input_start = 0;
        loader->input_end = refill;
        *budget -= refill;
        if (take > *budget) {
            take = *budget;
        }
    }

    unsigned cached = loader->input_end - loader->input_start;
    if (cached) {
        if (take > cached) {
            take = cached;
        }
        const uint8_t *input = loader->input + loader->input_start;
        unsigned charge = ((uintptr_t)input | (uintptr_t)out) & 3u ? take : (take + 1) / 2;
        copy_buffer(out, input, take);
        loader->input_start += take;
        *budget -= charge;
    } else {
        if (!loader->read(loader->context, loader->file_offset, out, take)) {
            return LIVE_BANK_LOAD_IO;
        }
        loader->crc = live_bank_crc32(loader->crc, out, take);
        *budget -= take;
    }
    loader->file_offset += take;
    return (int)take;
}

static int read_word(LiveBankLoader *loader, unsigned *budget, uint32_t *word)
{
    if (!loader->word_bytes && *budget >= 4 && loader->input_end - loader->input_start >= 4) {
        *word = get32(loader->input + loader->input_start);
        loader->input_start += 4;
        loader->file_offset += 4;
        *budget -= 4;
        return 1;
    }
    while (loader->word_bytes < sizeof loader->word && *budget) {
        unsigned need = sizeof loader->word - loader->word_bytes;
        int got = read_payload(loader, loader->word + loader->word_bytes, need, budget, 1);
        if (got < 0) {
            return got;
        }
        loader->word_bytes += (unsigned)got;
    }
    if (loader->word_bytes != sizeof loader->word) {
        return 0;
    }
    loader->word_bytes = 0;
    *word = get32(loader->word);
    return 1;
}

static int read_command(LiveBankLoader *loader, unsigned remaining, unsigned *budget)
{
    if (!loader->command_remaining) {
        uint32_t command;
        int status = read_word(loader, budget, &command);
        if (status <= 0) {
            return status;
        }
        loader->opcode = command >> OPCODE_SHIFT;
        loader->command_remaining = command & ((UINT32_C(1) << OPCODE_SHIFT) - 1);
        loader->copy_distance = 0;
        if (loader->opcode > BACK_COPY || !loader->command_remaining ||
            loader->command_remaining > remaining) {
            return LIVE_BANK_LOAD_FORMAT;
        }
    }
    if (loader->opcode == BACK_COPY && !loader->copy_distance) {
        uint32_t distance;
        int status = read_word(loader, budget, &distance);
        if (status <= 0) {
            return status;
        }
        if (distance < loader->command_remaining || distance > loader->section_offset) {
            return LIVE_BANK_LOAD_FORMAT;
        }
        loader->copy_distance = distance;
    }
    return 1;
}

int live_bank_step_prepared(LiveBankLoader *loader, unsigned byte_budget)
{
    if (!loader || !loader->read) {
        return LIVE_BANK_LOAD_FORMAT;
    }
    if (loader->section == BANK_SECTION_COUNT) {
        return 1;
    }

    int error = LIVE_BANK_LOAD_FORMAT;
    while (loader->section < BANK_SECTION_COUNT && byte_budget) {
        unsigned section = loader->section;
        unsigned remaining = load_section_size(loader, section) - loader->section_offset;
        if (!remaining) {
            ++loader->section;
            continue;
        }
        unsigned bytes = remaining;
        unsigned opcode = LITERAL;
        unsigned compressed_section = loader->compact && uses_commands(section);
        if (compressed_section) {
            int status = read_command(loader, remaining, &byte_budget);
            if (status < 0) {
                error = status;
                goto invalid;
            }
            if (!status || !byte_budget) {
                return 0;
            }
            bytes = loader->command_remaining;
            opcode = loader->opcode;
        }
        unsigned take = bytes < byte_budget ? bytes : byte_budget;
        uint8_t *out = (uint8_t *)section_data(loader->bank, section) + loader->section_offset;
        if (opcode == LITERAL) {
            int got = read_payload(loader, out, take, &byte_budget, compressed_section);
            if (got < 0) {
                error = got;
                goto invalid;
            }
            take = (unsigned)got;
        } else {

            const unsigned aligned = !(((uintptr_t)out | loader->copy_distance) & 3u);
            unsigned weight = opcode == ZERO_FILL || aligned ? 2 : 1;
            unsigned max_take = byte_budget > UINT32_MAX / weight ? UINT32_MAX : byte_budget * weight;
            take = bytes < max_take ? bytes : max_take;
            if (opcode == BACK_COPY) {
                copy_buffer(out, out - loader->copy_distance, take);
            } else {
                zero_buffer(out, take);
            }
            byte_budget -= take / weight + !!(take % weight);
        }
        if (compressed_section) {
            loader->command_remaining -= take;
        }
        loader->section_offset += take;
        if (take == remaining) {
            if (section == KEYS) {
                if (!valid_keys(loader)) {
                    goto invalid;
                }
                live_bank_build_table_offsets(loader->bank);
#ifdef LIVE_BANK_SIZED
                if (!allocate_sections(loader, RELEASE_SOUND, RELEASE_RESPONSE_TAG)) {
                    error = LIVE_BANK_LOAD_MEMORY;
                    goto invalid;
                }
#endif
            }
            if (section == MATERIAL_HEADER) {
                const LiveMaterial *material = &loader->bank->material;
                if (memcmp(material->tag, "HARMON02", 8) || !material->count ||
                    material->count > LIVE_SOURCE_PARTIAL_CAPACITY) {
                    goto invalid;
                }
            }
#ifdef LIVE_BANK_SIZED
            if (section == MATERIAL_HEADER && !allocate_sections(loader, MATERIAL_ROWS, BANK_SECTION_COUNT)) {
                error = LIVE_BANK_LOAD_MEMORY;
                goto invalid;
            }
#endif
            ++loader->section;
            loader->section_offset = 0;
        }
    }
    if (loader->section < BANK_SECTION_COUNT) {
        return 0;
    }
    if (loader->file_offset != loader->file_size) {
        goto invalid;
    }
    if (~loader->crc != loader->expected_crc) {
        error = LIVE_BANK_LOAD_CRC;
        goto invalid;
    }
    if (!valid_material(loader) ||
        memcmp(loader->bank->release_response_tag, response_tag, sizeof response_tag)) {
        goto invalid;
    }
    loader->bank->frame_count = (uint16_t)loader->frame_count;
    loader->bank->recorded_count = loader->recorded_count;
    loader->bank->ready = 1;
    return 1;

invalid:
    loader->read = NULL;
    return error;
}

#ifndef LIVE_BANK_SIZED
int live_bank_load_prepared(LiveBank *bank, LiveBankRead read, void *context, uint32_t file_size)
{
    LiveBankLoader loader;
    return live_bank_start_prepared(&loader, bank, read, context, file_size) &&
           live_bank_step_prepared(&loader, UINT32_MAX) == 1;
}
#endif
