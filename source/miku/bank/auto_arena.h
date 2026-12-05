#ifndef MIKU_AUTO_ARENA_H
#define MIKU_AUTO_ARENA_H

#include "live_bank.h"
#include "bank_sections.h"

enum {
    ARENA_MAX_LANES = 32,
    ARENA_PAGE = 128,
    ARENA_NEVER = 65535,
    COLD_RECORD = 6,
    COLD_BATCH_ROWS = 640,
    COLD_BATCH_HEADER = 4,
    COLD_WINDOW_PAGES = 128
};

typedef struct {
    uint32_t destination[BANK_SECTION_COUNT];
    uint32_t frame_count, recorded_count, native_count, release_count, partial_count;
} ArenaMode;

typedef struct {
    uint32_t hot_start, hot_count, cold_start, cold_count, first_cold;
} ArenaNote;

typedef struct {
    char signature[8];
    uint32_t resident_bytes, pool_offset, pool_pages, arena_bytes, file_bytes;
    uint32_t slot_count, resident_crc;
} ArenaIndex;

typedef struct {
    ArenaIndex *index;
    uint8_t *pages;
    unsigned loaded;
    uint32_t crc;
    const ArenaNote *volatile note;
    volatile unsigned epoch, cold_cursor, cold_due;
    unsigned hot_cursor, hot_time, age;
    uint32_t cold_pool_start, cold_pool_pages;
    unsigned window_first, window_pages;
    uint32_t cold_script[(COLD_BATCH_ROWS * COLD_RECORD + COLD_BATCH_HEADER) / 4];
    uint16_t cold_min_due[COLD_BATCH_ROWS + 1];
    uint32_t cold_window[COLD_WINDOW_PAGES * ARENA_PAGE / 4];
    LiveBank banks[];
} Arena;

int arena_open(Arena **out, LiveBankRead read, void *file, unsigned size, unsigned expected_lanes,
               unsigned budget, LiveBankAllocate allocate);
int arena_load(Arena *state, LiveBankRead read, void *file, unsigned budget);
int arena_fill(Arena *state, LiveBankRead read, void *file);
void arena_begin(Arena *state, unsigned mode, unsigned midi);
void arena_cancel(Arena *state);
int arena_ready(Arena *state);
void arena_advance(Arena *state);

#endif
