#ifndef MIKU_LIVE_BANK_H
#define MIKU_LIVE_BANK_H

#include <stdint.h>

#if defined(MIKU_R246_HUNDEKRAFT_331) && !defined(LIVE_BANK_SIZED)
#define LIVE_BANK_SIZED
#endif
#ifdef LIVE_BANK_SIZED
#define LIVE_TABLE(name, count) (*name)
#else
#define LIVE_TABLE(name, count) name[count]
#endif

enum {
    LIVE_LOW_KEY = 65,
    LIVE_KEY_COUNT = 24,
    LIVE_FRAME_SAMPLES = 256,
    LIVE_SAMPLE_RATE = 44100,
    LIVE_ENV_POINTS = 80,
    LIVE_ENV_STEP_HZ = 150,
    LIVE_RELEASE_LEAD_HOPS = 20,
    LIVE_RELEASE_ENV_POINTS = 2 * LIVE_ENV_POINTS,
    LIVE_RELEASE_GAIN_ONE = 1024,
    LIVE_RELEASE_SHAPE_ONE = 512,
    LIVE_RELEASE_ONSET_HOPS = 26,
    LIVE_RELEASE_ONSET_WEIGHTS = 4,
    LIVE_RELEASE_STA_HOPS = 160,
    LIVE_RELEASE_BASE_ONE = 65536,
    LIVE_BASE_NEIGHBOR_LIMITED = 1,
    LIVE_RESONANCE_TABLE_COUNT = 149 * 1601,
    LIVE_FRAME_CAPACITY = 2560,
    LIVE_RECORDED_PROBES = 4,
    LIVE_RECORDED_GUARD = LIVE_FRAME_SAMPLES + 1,
    LIVE_RECORDED_CAPACITY =
        LIVE_FRAME_CAPACITY * LIVE_FRAME_SAMPLES + 3 * LIVE_KEY_COUNT * LIVE_RECORDED_GUARD
};

typedef int (*LiveBankRead)(void *context, uint32_t offset, void *dst, uint32_t size);

typedef struct {
    uint16_t probe_hz[LIVE_RECORDED_PROBES];
    uint8_t probe_amplitude[LIVE_RECORDED_PROBES];
    uint32_t pitch_q16;
} LiveFrame;

typedef struct {
    uint16_t first, count;
    uint32_t recorded_first;
} LiveTrack;

typedef struct {
    LiveTrack track;
    uint32_t pitch_q16;
} LiveSustainNeighbor;

typedef struct {
    LiveTrack onset, sustain, release;
    uint16_t release_voiced_hops;
    uint16_t onset_env_first;
    uint8_t held_env[LIVE_ENV_POINTS];
    uint32_t held_source_q16;
    uint32_t sustain_pitch_q16;
    LiveSustainNeighbor sustain_neighbors[2];
    uint16_t release_env_first;
} LiveKey;

typedef struct {
    int32_t pitch_q16;
    int32_t base_delta_q16;
    int32_t energy_loss_q16;
    uint16_t suppression_q15;
    uint16_t flags;
} LiveBaseNeighbor;

typedef struct {
    int32_t center_pitch_q16;
    int32_t source_pitch_q16;
    int32_t base_q16;
    int32_t upward_cap_q16;
    LiveBaseNeighbor neighbor[2];
    uint16_t source_index;
    uint16_t reserved;
} LiveBaseCurve;

enum {
    LIVE_SOURCE_PARTIAL_CAPACITY = 180000,
    LIVE_ATTACK_ROWS = 64,
    LIVE_NATIVE_CAPACITY = 2048,
    LIVE_RELEASE_SPECTRA = 160,
    LIVE_EXTRA_ONSET = 5,
    LIVE_EXTRA_STA = 15,
    LIVE_TIMED_STA_HOPS = 14
};
typedef struct {
    uint32_t first, pitch_q16;
    uint16_t count, spectrum;
} LiveSourceRow;

typedef struct {
    char tag[8];
    uint32_t count;
    LiveSourceRow LIVE_TABLE(rows, LIVE_FRAME_CAPACITY);
    uint8_t LIVE_TABLE(amplitudes, LIVE_SOURCE_PARTIAL_CAPACITY);
    uint8_t LIVE_TABLE(phases, LIVE_SOURCE_PARTIAL_CAPACITY);
    uint8_t LIVE_TABLE(timed_sustain, LIVE_KEY_COUNT)[LIVE_TIMED_STA_HOPS][LIVE_ENV_POINTS];
} LiveMaterial;

enum {
    LIVE_ONSET_ROWS = LIVE_RELEASE_ONSET_HOPS + LIVE_EXTRA_ONSET,
    LIVE_STATIONARY_ROWS = LIVE_RELEASE_STA_HOPS + LIVE_EXTRA_STA
};

typedef struct {
    uint8_t LIVE_TABLE(onset_response,
                       LIVE_KEY_COUNT *LIVE_ONSET_ROWS *LIVE_RELEASE_ONSET_WEIGHTS)[LIVE_ENV_POINTS];
    LiveBaseCurve LIVE_TABLE(bases, LIVE_KEY_COUNT *(LIVE_ONSET_ROWS + LIVE_STATIONARY_ROWS + 1));
    uint8_t LIVE_TABLE(attack_filter, LIVE_KEY_COUNT *LIVE_ATTACK_ROWS)[10];
    uint8_t LIVE_TABLE(attack_gain, LIVE_KEY_COUNT *LIVE_ATTACK_ROWS)[4];
    uint16_t onset_offsets[LIVE_KEY_COUNT][LIVE_ONSET_ROWS];
    uint16_t base_offsets[LIVE_KEY_COUNT], attack_offsets[LIVE_KEY_COUNT];
    uint16_t onset_count, base_count, attack_count;
    uint8_t stationary_start[LIVE_KEY_COUNT];
} LivePackedTables;

typedef struct {
    LiveKey LIVE_TABLE(keys, LIVE_KEY_COUNT);
    LiveFrame LIVE_TABLE(frames, LIVE_FRAME_CAPACITY);
    uint8_t LIVE_TABLE(frame_env, LIVE_FRAME_CAPACITY)[LIVE_ENV_POINTS];
    uint8_t LIVE_TABLE(recorded, LIVE_RECORDED_CAPACITY);
    uint32_t recorded_count;
    uint16_t frame_count;
    uint8_t LIVE_TABLE(native_sound, LIVE_NATIVE_CAPACITY)[1026];
    uint8_t LIVE_TABLE(release_sound, LIVE_RELEASE_SPECTRA)[1026];
    uint8_t LIVE_TABLE(release_response, LIVE_KEY_COUNT)[LIVE_RELEASE_LEAD_HOPS + 1][LIVE_RELEASE_ENV_POINTS];
    uint8_t release_response_tag[8];
    uint32_t native_count, release_count;
    LiveMaterial material;
    LivePackedTables packed;
    unsigned ready;
    unsigned pitch_offset;
} LiveBank;
#undef LIVE_TABLE

const LiveKey *live_bank_key(const LiveBank *bank, unsigned midi);
const LiveFrame *live_bank_frame(const LiveBank *bank, const LiveTrack *track, unsigned index);

enum {
    LIVE_BANK_LOAD_IO = -1,
    LIVE_BANK_LOAD_FORMAT = -2,
    LIVE_BANK_LOAD_MEMORY = -4,
    LIVE_BANK_LOAD_CRC = -5
};

typedef void *(*LiveBankAllocate)(uint32_t bytes);
typedef void (*LiveBankFree)(void *memory);

typedef struct {
    LiveBank *bank;
    LiveBankRead read;
    void *context;
#ifdef LIVE_BANK_SIZED
    LiveBankAllocate allocate;
#endif
    uint32_t crc, expected_crc;
    uint32_t file_size, file_offset, section_offset;
    uint32_t frame_count, recorded_count, envelope_count;
    uint32_t command_remaining, copy_distance;
    unsigned section, compact, opcode, word_bytes;
    unsigned input_start, input_end;
    uint8_t word[4];
    uint8_t input[2048];
} LiveBankLoader;

#ifdef LIVE_BANK_SIZED

int live_bank_start_sized(LiveBankLoader *loader, LiveBank *bank, LiveBankRead read, void *context,
                          uint32_t file_size, LiveBankAllocate allocate);
void live_bank_free_sized(LiveBank *bank, LiveBankFree release);
void live_bank_build_table_offsets(LiveBank *bank);
#else
int live_bank_start_prepared(LiveBankLoader *loader, LiveBank *bank, LiveBankRead read, void *context,
                             uint32_t file_size);
int live_bank_load_prepared(LiveBank *bank, LiveBankRead read, void *context, uint32_t file_size);
#endif

uint32_t live_bank_crc32(uint32_t crc, const void *data, uint32_t bytes);
int live_bank_step_prepared(LiveBankLoader *loader, unsigned byte_budget);

#endif
