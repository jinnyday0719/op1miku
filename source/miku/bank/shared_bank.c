#include "shared_bank.h"
#include <string.h>

enum {
    WRAPPER_HEADER = 24,
    DIRECTORY_ROW = 8,
    FIXED_INFO = 4 + SHARED_HEADER_BYTES + 8 * BANK_SECTION_COUNT,
    MAX_VIRTUAL_SIZE = 4900000
};

static int contains(unsigned total, unsigned offset, unsigned bytes)
{
    return offset <= total && bytes <= total - offset;
}

int shared_asset_read(SharedAsset *asset, LiveBankRead read, void *context, uint32_t size,
                      unsigned expected_lanes)
{
    uint32_t header[WRAPPER_HEADER / 4];
    if (size < sizeof header) {
        return LIVE_BANK_LOAD_FORMAT;
    }
    if (!read(context, 0, header, sizeof header)) {
        return LIVE_BANK_LOAD_IO;
    }
    if (memcmp(header, "MIV8SH01", 8) || header[4] != expected_lanes || !header[4] || header[4] > 32 ||
        (header[2] & 2047u) || header[3] < 36 || !contains(size, header[2], header[3]) ||
        header[5] < WRAPPER_HEADER || (header[5] & 3u) ||
        !contains(header[2], header[5], header[4] * DIRECTORY_ROW)) {
        return LIVE_BANK_LOAD_FORMAT;
    }
    *asset = (SharedAsset){header[2], header[3], header[4], header[5]};
    return 1;
}

int shared_fixed_open(SharedFixed *fixed, const SharedAsset *asset, unsigned lane, LiveBankRead read,
                      void *context, uint32_t size)
{
    if (lane >= asset->lanes) {
        return LIVE_BANK_LOAD_FORMAT;
    }
    uint32_t directory[DIRECTORY_ROW / 4];
    if (!read(context, asset->directory + lane * DIRECTORY_ROW, directory, sizeof directory)) {
        return LIVE_BANK_LOAD_IO;
    }
    uint32_t desc[FIXED_INFO / 4];
    if ((directory[0] & 3u) || directory[0] < WRAPPER_HEADER || directory[1] != sizeof desc ||
        !contains(size, directory[0], sizeof desc)) {
        return LIVE_BANK_LOAD_FORMAT;
    }
    if (!read(context, directory[0], desc, sizeof desc)) {
        return LIVE_BANK_LOAD_IO;
    }
    if (desc[0] < SHARED_HEADER_BYTES || desc[0] > MAX_VIRTUAL_SIZE || memcmp(desc + 1, "MIKUQ8B1", 8) ||
        (desc[3] >> 31)) {
        return LIVE_BANK_LOAD_FORMAT;
    }
    fixed->read = read;
    fixed->context = context;
    fixed->flash_size = size;
    fixed->raw_size = desc[0];
    memcpy(fixed->header, desc + 1, sizeof fixed->header);
    const uint32_t *info = desc + 1 + SHARED_HEADER_BYTES / 4;
    unsigned end = SHARED_HEADER_BYTES;
    for (unsigned i = 0; i < BANK_SECTION_COUNT; ++i) {
        const unsigned bytes = info[2 * i], map = info[2 * i + 1];
        if (bytes > fixed->raw_size - end) {
            return LIVE_BANK_LOAD_FORMAT;
        }
        const unsigned pages = (bytes + SHARED_PAGE_BYTES - 1) / SHARED_PAGE_BYTES;
        if (pages && ((map & 3u) || !contains(size, map, pages * sizeof(uint32_t)))) {
            return LIVE_BANK_LOAD_FORMAT;
        }
        fixed->section[i].start = end;
        fixed->section[i].size = bytes;
        fixed->section[i].map = map;
        end += bytes;
    }
    return end == fixed->raw_size ? 1 : LIVE_BANK_LOAD_FORMAT;
}

static int map_pages(SharedFixed *fixed, unsigned section, unsigned page)
{
    const unsigned map = fixed->section[section].map;
    const unsigned total = (fixed->section[section].size + SHARED_PAGE_BYTES - 1) / SHARED_PAGE_BYTES;
    const unsigned offset = map + page * sizeof(uint32_t);
    if (offset - fixed->map_position < fixed->map_count * sizeof(uint32_t)) {
        return 1;
    }
    const unsigned block = page - page % SHARED_MAP_ENTRIES;
    const unsigned count = total - block < SHARED_MAP_ENTRIES ? total - block : SHARED_MAP_ENTRIES;
    fixed->map_count = 0;
    fixed->map_position = map + block * sizeof(uint32_t);
    if (!fixed->read(fixed->context, fixed->map_position, fixed->pages, count * sizeof(uint32_t))) {
        return 0;
    }
    for (unsigned i = 0; i < count; ++i) {
        if ((fixed->pages[i] & 3u) || !contains(fixed->flash_size, fixed->pages[i], SHARED_PAGE_BYTES)) {
            return 0;
        }
    }
    fixed->map_count = count;
    return 1;
}

static int read_section(SharedFixed *fixed, unsigned section, unsigned offset, uint8_t *out, unsigned bytes)
{
    while (bytes) {
        const unsigned page = offset / SHARED_PAGE_BYTES;
        const unsigned in_page = offset % SHARED_PAGE_BYTES;
        if (!map_pages(fixed, section, page)) {
            return 0;
        }
        const unsigned entry =
            (fixed->section[section].map + page * sizeof(uint32_t) - fixed->map_position) / sizeof(uint32_t);
        const unsigned address = fixed->pages[entry];
        unsigned pages = 1;
        while (entry + pages < fixed->map_count && pages * SHARED_PAGE_BYTES < bytes + in_page &&
               fixed->pages[entry + pages] == address + pages * SHARED_PAGE_BYTES) {
            ++pages;
        }
        unsigned count = pages * SHARED_PAGE_BYTES - in_page;
        if (count > bytes) {
            count = bytes;
        }
        if (pages > 1) {
            if (!fixed->read(fixed->context, address + in_page, out, count)) {
                return 0;
            }
        } else {
            SharedCachePage *cache = &fixed->cache[(address / SHARED_PAGE_BYTES) % SHARED_CACHE_PAGES];
            if (cache->address_plus_one != address + 1) {
                cache->address_plus_one = 0;
                if (!fixed->read(fixed->context, address, cache->data, SHARED_PAGE_BYTES)) {
                    return 0;
                }
                cache->address_plus_one = address + 1;
            }
            memcpy(out, (const uint8_t *)cache->data + in_page, count);
        }
        offset += count;
        out += count;
        bytes -= count;
    }
    return 1;
}

int shared_fixed_read(void *context, uint32_t offset, void *destination, uint32_t size)
{
    SharedFixed *fixed = context;
    uint8_t *out = destination;
    if (!contains(fixed->raw_size, offset, size)) {
        return 0;
    }
    if (offset < SHARED_HEADER_BYTES) {
        unsigned count = SHARED_HEADER_BYTES - offset;
        if (count > size) {
            count = size;
        }
        memcpy(out, (const uint8_t *)fixed->header + offset, count);
        out += count;
        offset += count;
        size -= count;
    }
    for (unsigned i = 0; i < BANK_SECTION_COUNT && size; ++i) {
        const unsigned start = fixed->section[i].start;
        const unsigned end = start + fixed->section[i].size;
        if (offset >= end) {
            continue;
        }
        if (offset < start) {
            return 0;
        }
        const unsigned count = size < end - offset ? size : end - offset;
        if (!read_section(fixed, i, offset - start, out, count)) {
            return 0;
        }
        offset += count;
        out += count;
        size -= count;
    }
    return size == 0;
}
