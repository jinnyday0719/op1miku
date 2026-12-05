#ifndef MIKU_SHARED_BANK_H
#define MIKU_SHARED_BANK_H

#include "live_bank.h"
#include "bank_sections.h"

enum {
    SHARED_PAGE_BYTES = 128,
    SHARED_MAP_ENTRIES = 128,
    SHARED_CACHE_PAGES = 16,
    SHARED_HEADER_BYTES = 32
};

typedef struct {
    uint32_t auto_offset, auto_size, lanes, directory;
} SharedAsset;

typedef struct {
    uint32_t address_plus_one;
    uint32_t data[SHARED_PAGE_BYTES / 4];
} SharedCachePage;

typedef struct {
    LiveBankRead read;
    void *context;
    uint32_t flash_size, raw_size;
    uint32_t header[SHARED_HEADER_BYTES / 4];
    struct {
        uint32_t start, size, map;
    } section[BANK_SECTION_COUNT];
    uint32_t map_position, map_count;
    uint32_t pages[SHARED_MAP_ENTRIES];
    SharedCachePage cache[SHARED_CACHE_PAGES];
} SharedFixed;

int shared_asset_read(SharedAsset *asset, LiveBankRead read, void *context, uint32_t size,
                      unsigned expected_lanes);
int shared_fixed_open(SharedFixed *fixed, const SharedAsset *asset, unsigned lane, LiveBankRead read,
                      void *context, uint32_t size);
int shared_fixed_read(void *context, uint32_t offset, void *destination, uint32_t size);

#endif
