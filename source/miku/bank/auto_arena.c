#include "auto_arena.h"

#include <stddef.h>
#include <string.h>

enum { HOT_END = 16383 };

#define ARENA_SIGNATURE "MIV8AR0"

typedef uint32_t ArenaWord __attribute__((may_alias));

_Static_assert(sizeof(ArenaIndex) == 36 && sizeof(ArenaMode) == 88 && sizeof(ArenaNote) == 20 &&
                   sizeof(LiveKey) == 144,
               "Automatic bank index layout");

static const ArenaMode *layouts(const ArenaIndex *index)
{
    return (const ArenaMode *)(index + 1);
}

static const ArenaNote (*notes(const ArenaIndex *index))[LIVE_KEY_COUNT]
{
    return (const ArenaNote(*)[LIVE_KEY_COUNT])(layouts(index) + index->slot_count);
}

static LiveKey (*keys(ArenaIndex *index))[LIVE_KEY_COUNT]
{
    return (void *)(notes(index) + index->slot_count);
}

static unsigned index_size(unsigned slots)
{
    return sizeof(ArenaIndex) +
           slots * (sizeof(ArenaMode) + LIVE_KEY_COUNT * (sizeof(ArenaNote) + sizeof(LiveKey)));
}

static void place_page(uint8_t *to, const uint8_t *from)
{
    ArenaWord *output = (ArenaWord *)to;
    const ArenaWord *input = (const ArenaWord *)from;
    for (unsigned i = 0; i < ARENA_PAGE / sizeof *output; ++i) {
        output[i] = input[i];
    }
}

static int bind_mode(Arena *state, unsigned number)
{
    LiveBank *bank = &state->banks[number];
    const ArenaMode *mode = &layouts(state->index)[number];
#define VIEW(section) ((void *)(state->pages + mode->destination[section] * ARENA_PAGE))
    bank->keys = keys(state->index)[number];
    bank->frames = VIEW(FRAMES);
    bank->frame_env = VIEW(FRAME_ENVELOPES);
    bank->recorded = VIEW(RECORDED);
    bank->native_sound = VIEW(NATIVE_SOUND);
    bank->release_sound = VIEW(RELEASE_SOUND);
    bank->release_response = VIEW(RELEASE_RESPONSE);
    bank->packed.onset_response = VIEW(ONSET_RESPONSE);
    bank->packed.bases = VIEW(RELEASE_BASES);
    bank->material.rows = VIEW(MATERIAL_ROWS);
    bank->material.amplitudes = VIEW(MATERIAL_AMPLITUDES);
    bank->material.phases = VIEW(MATERIAL_PHASES);
    bank->packed.attack_filter = VIEW(MATERIAL_ATTACK_FILTER);
    bank->packed.attack_gain = VIEW(MATERIAL_ATTACK_GAIN);
    bank->material.timed_sustain = VIEW(MATERIAL_STA_TIMED);
#undef VIEW
    bank->frame_count = mode->frame_count;
    bank->recorded_count = mode->recorded_count;
    bank->native_count = mode->native_count;
    bank->release_count = mode->release_count;
    bank->material.count = mode->partial_count;
    live_bank_build_table_offsets(bank);

    const unsigned bytes[] = {
        [FRAMES] = bank->frame_count * sizeof bank->frames[0],
        [FRAME_ENVELOPES] = 1,
        [RECORDED] = bank->recorded_count * sizeof bank->recorded[0],
        [NATIVE_SOUND] = bank->native_count * sizeof bank->native_sound[0],
        [RELEASE_SOUND] = bank->release_count * sizeof bank->release_sound[0],
        [RELEASE_RESPONSE] = LIVE_KEY_COUNT * sizeof bank->release_response[0],
        [ONSET_RESPONSE] = bank->packed.onset_count * sizeof bank->packed.onset_response[0],
        [RELEASE_BASES] = bank->packed.base_count * sizeof bank->packed.bases[0],
        [MATERIAL_ROWS] = bank->frame_count * sizeof bank->material.rows[0],
        [MATERIAL_AMPLITUDES] = bank->material.count * sizeof bank->material.amplitudes[0],
        [MATERIAL_PHASES] = bank->material.count * sizeof bank->material.phases[0],
        [MATERIAL_ATTACK_FILTER] = bank->packed.attack_count * sizeof bank->packed.attack_filter[0],
        [MATERIAL_ATTACK_GAIN] = bank->packed.attack_count * sizeof bank->packed.attack_gain[0],
        [MATERIAL_STA_TIMED] = LIVE_KEY_COUNT * sizeof bank->material.timed_sustain[0],
    };
    for (unsigned i = 0; i < MATERIAL_STA_TIMED; ++i) {
        if (bytes[i] > (mode->destination[i + 1] - mode->destination[i]) * ARENA_PAGE) {
            return 0;
        }
    }
    if (bytes[MATERIAL_STA_TIMED] > state->index->arena_bytes - mode->destination[MATERIAL_STA_TIMED] * ARENA_PAGE) {
        return 0;
    }
    bank->ready = 1;
    return 1;
}

static int valid_track(const LiveTrack *track, const ArenaMode *mode, int pcm)
{
    return track->first <= mode->frame_count && track->count <= mode->frame_count - track->first &&
           (!pcm ||
            (track->recorded_first <= mode->recorded_count &&
             (track->count + 1u) * LIVE_FRAME_SAMPLES + 1 <= mode->recorded_count - track->recorded_first));
}

static int valid_index(ArenaIndex *index, unsigned cold_pool)
{
    const unsigned bound = index->arena_bytes / ARENA_PAGE;
    for (unsigned mode = 0; mode < index->slot_count; ++mode) {
        const ArenaMode *layout = &layouts(index)[mode];
        if (!layout->frame_count || layout->frame_count > LIVE_FRAME_CAPACITY ||
            layout->native_count > LIVE_NATIVE_CAPACITY || layout->release_count > LIVE_RELEASE_SPECTRA ||
            layout->recorded_count > LIVE_RECORDED_CAPACITY ||
            layout->partial_count > LIVE_SOURCE_PARTIAL_CAPACITY) {
            return 0;
        }
        for (unsigned i = 0; i < BANK_SECTION_COUNT; ++i) {
            if (layout->destination[i] > bound ||
                (i && layout->destination[i] < layout->destination[i - 1])) {
                return 0;
            }
        }
        const unsigned env_rows =
            (layout->destination[RECORDED] - layout->destination[FRAME_ENVELOPES]) * ARENA_PAGE / LIVE_ENV_POINTS;
        for (unsigned key = 0; key < LIVE_KEY_COUNT; ++key) {
            const LiveKey *entry = &keys(index)[mode][key];
            const ArenaNote *note = &notes(index)[mode][key];
            if (!entry->onset.count || entry->onset.count > LIVE_ONSET_ROWS || !entry->sustain.count ||
                entry->sustain.count > LIVE_STATIONARY_ROWS || !entry->release.count ||
                !valid_track(&entry->onset, layout, 1) || !valid_track(&entry->sustain, layout, 1) ||
                !valid_track(&entry->release, layout, 1) ||
                (entry->sustain_neighbors[0].track.count &&
                 !valid_track(&entry->sustain_neighbors[0].track, layout, 0)) ||
                (entry->sustain_neighbors[1].track.count &&
                 !valid_track(&entry->sustain_neighbors[1].track, layout, 0)) ||
                (unsigned)entry->onset_env_first + entry->onset.count > env_rows ||
                (unsigned)entry->release_env_first + entry->release.count > env_rows ||
                (note->hot_start & 3u) || note->hot_start < index_size(index->slot_count) ||
                note->hot_start > index->pool_offset ||
                note->hot_count > (index->pool_offset - note->hot_start) / 4 || (note->cold_start & 3u) ||
                note->cold_start < index->resident_bytes + 4 || note->cold_start > cold_pool ||
                note->cold_count > (cold_pool - note->cold_start) / COLD_RECORD ||
                (note->cold_count / COLD_BATCH_ROWS + !!(note->cold_count % COLD_BATCH_ROWS)) *
                        COLD_BATCH_HEADER >
                    cold_pool - note->cold_start - note->cold_count * COLD_RECORD ||
                note->first_cold > ARENA_NEVER ||
                (note->cold_count == 0) != (note->first_cold == ARENA_NEVER)) {
                return 0;
            }
        }
    }
    return 1;
}

int arena_open(Arena **out, LiveBankRead read, void *file, unsigned size, unsigned expected_lanes,
               unsigned budget, LiveBankAllocate allocate)
{

    uint32_t head[9];
    if (!read(file, 0, head, sizeof head)) {
        return LIVE_BANK_LOAD_IO;
    }
    const unsigned resident = head[2], pool = head[3], count = head[4], pages = head[5];
    const unsigned slots = head[7];
    const unsigned revision = ((const uint8_t *)head)[7];
    if (memcmp(head, ARENA_SIGNATURE, 7) || (revision != '1' && revision != '2') ||
        head[6] != size || resident > size || !slots ||
        slots > ARENA_MAX_LANES || slots != expected_lanes || (resident & 3u) || pool < index_size(slots) ||
        pool > resident || (pool & 3u) || (revision == '1' && count >= 16384) ||
        (resident - pool) % ARENA_PAGE || count != (resident - pool) / ARENA_PAGE || !pages ||
        pages % ARENA_PAGE || pages / ARENA_PAGE >= HOT_END) {
        return LIVE_BANK_LOAD_FORMAT;
    }
    const unsigned views = sizeof(Arena) + slots * sizeof(LiveBank);
    if (views > budget || pages > budget - views || resident > budget - views - pages) {
        return LIVE_BANK_LOAD_MEMORY;
    }
    uint32_t pool_start;
    if (size - resident < sizeof pool_start || !read(file, resident, &pool_start, sizeof pool_start)) {
        return LIVE_BANK_LOAD_IO;
    }
    if (pool_start < resident + sizeof pool_start || pool_start > size || pool_start % 2048 ||
        (size - pool_start) % ARENA_PAGE || (size - pool_start) / ARENA_PAGE > 65536) {
        return LIVE_BANK_LOAD_FORMAT;
    }
    Arena *state = allocate(views);
    if (!state) {
        return LIVE_BANK_LOAD_MEMORY;
    }
    memset(state, 0, views);
    *out = state;
    state->cold_pool_start = pool_start;
    state->cold_pool_pages = (size - pool_start) / ARENA_PAGE;
    state->index = allocate(resident + pages);
    if (!state->index) {
        return LIVE_BANK_LOAD_MEMORY;
    }
    memcpy(state->index, head, sizeof head);
    state->pages = (uint8_t *)state->index + resident;
    state->loaded = sizeof head;
    state->crc = live_bank_crc32(UINT32_MAX, head + 2, 6 * sizeof head[0]);
    return 0;
}

int arena_load(Arena *state, LiveBankRead read, void *file, unsigned budget)
{
    const unsigned remaining = state->index->resident_bytes - state->loaded;
    const unsigned count = budget < remaining ? budget : remaining;
    if (count) {
        uint8_t *out = (uint8_t *)state->index + state->loaded;
        if (!read(file, state->loaded, out, count)) {
            return LIVE_BANK_LOAD_IO;
        }
        state->crc = live_bank_crc32(state->crc, out, count);
        state->loaded += count;
        if (count < remaining) {
            return 0;
        }
    }
    if (~state->crc != state->index->resident_crc) {
        return LIVE_BANK_LOAD_CRC;
    }
    if (!valid_index(state->index, state->cold_pool_start)) {
        return LIVE_BANK_LOAD_FORMAT;
    }
    for (unsigned mode = 0; mode < state->index->slot_count; ++mode) {
        if (!bind_mode(state, mode)) {
            return LIVE_BANK_LOAD_FORMAT;
        }
    }
    return 1;
}

void arena_cancel(Arena *state)
{
    state->note = NULL;
    ++state->epoch;
}

void arena_begin(Arena *state, unsigned mode, unsigned midi)
{
    const ArenaNote *note = &notes(state->index)[mode][midi - LIVE_LOW_KEY];
    ++state->epoch;
    state->hot_cursor = state->hot_time = state->age = state->cold_cursor = 0;
    state->cold_due = note->first_cold;
    state->note = note;
}

static inline __attribute__((always_inline)) int ready_pages(Arena *state, int wide)
{
    const ArenaNote *note = state->note;
    const uint8_t *resident = (const uint8_t *)state->index;
    const uint32_t *hot = (const uint32_t *)(resident + note->hot_start);
    const uint8_t *pool = resident + state->index->pool_offset;
    const unsigned arena_pages = state->index->arena_bytes / ARENA_PAGE;
    unsigned previous_base = 0;
    while (state->hot_cursor < note->hot_count) {
        unsigned cursor = state->hot_cursor;
        uint32_t entry = hot[cursor];
        unsigned base = 0;
        if (wide) {
            while (entry == HOT_END) {
                base += HOT_END + 1;
                if (base >= state->index->pool_pages || ++cursor == note->hot_count) {
                    return 0;
                }
                entry = hot[cursor];
            }
            if (base && (entry & HOT_END) == HOT_END) {
                return 0;
            }
        }
        const unsigned due = state->hot_time + (entry >> 28);
        if (due > state->age) {
            break;
        }
        const unsigned address = entry & HOT_END;
        if (address != HOT_END) {
            const unsigned page = base + ((entry >> 14) & HOT_END);
            if (address >= arena_pages || page >= state->index->pool_pages) {
                return 0;
            }
            place_page(state->pages + address * ARENA_PAGE, pool + page * ARENA_PAGE);
            previous_base = base;
        } else {
            const unsigned repeat = entry >> 14 & HOT_END;
            if (repeat) {
                if (!cursor || (wide && entry >> 28)) {
                    return 0;
                }

                const uint32_t first = hot[cursor - 1];
                const unsigned target = (first & HOT_END) + 1;
                const unsigned page = previous_base + (first >> 14 & HOT_END) + 1;
                if (target > arena_pages || repeat > arena_pages - target ||
                    page > state->index->pool_pages || repeat > state->index->pool_pages - page) {
                    return 0;
                }
                uint8_t *to = state->pages + target * ARENA_PAGE;
                const uint8_t *from = pool + page * ARENA_PAGE;
                for (unsigned i = 0; i < repeat; ++i) {
                    place_page(to, from);
                    to += ARENA_PAGE;
                    from += ARENA_PAGE;
                }
            }
        }
        state->hot_time = due;
        state->hot_cursor = cursor + 1;
    }
    return state->cold_due == ARENA_NEVER || state->cold_due > state->age;
}

int arena_ready(Arena *state)
{
    return state->index->signature[7] == '2' ? ready_pages(state, 1) : ready_pages(state, 0);
}

void arena_advance(Arena *state)
{
    ++state->age;
}

static unsigned cold_u16(const uint8_t *input)
{
    return input[0] | (unsigned)input[1] << 8;
}

static unsigned cold_id(const uint8_t *record)
{
    return cold_u16(record + 4);
}

static int cold_deadlines(Arena *state, const uint8_t *script, unsigned count, unsigned following)
{
    unsigned first = following, larger_id = state->cold_pool_pages;
    const unsigned pages = state->index->arena_bytes / ARENA_PAGE;
    state->cold_min_due[count] = first;
    for (unsigned i = count; i; --i) {
        const uint8_t *record = script + (i - 1) * COLD_RECORD;
        const unsigned id = cold_id(record), due = cold_u16(record + 2);
        if (id > larger_id || id >= state->cold_pool_pages || due > following || due == ARENA_NEVER ||
            cold_u16(record) >= pages) {
            return 0;
        }
        larger_id = id;
        if (due < first) {
            first = due;
        }
        state->cold_min_due[i - 1] = first;
    }
    return 1;
}

static int load_window(Arena *state, LiveBankRead read, void *file, const uint8_t *script, unsigned count)
{
    const unsigned begin = cold_id(script);
    if (begin - state->window_first < state->window_pages) {
        return 1;
    }
    unsigned end = begin;
    for (unsigned i = 1; i < count; ++i) {
        const unsigned id = cold_id(script + i * COLD_RECORD);
        if (id - begin >= COLD_WINDOW_PAGES || id / 16 > end / 16 + 1) {
            break;
        }
        end = id;
    }
    const unsigned pages = end - begin + 1;
    state->window_pages = 0;
    if (!read(file, state->cold_pool_start + begin * ARENA_PAGE, state->cold_window, pages * ARENA_PAGE)) {
        return 0;
    }
    state->window_first = begin;
    state->window_pages = pages;
    return 1;
}

int arena_fill(Arena *state, LiveBankRead read, void *file)
{
    uint32_t irq;
    __asm__ volatile("CLI %0;" : "=d"(irq) : : "memory");
    const ArenaNote *note = state->note;
    const unsigned epoch = state->epoch, cursor = state->cold_cursor, first_due = state->cold_due;
    __asm__ volatile("STI %0;" : : "d"(irq) : "memory");
    if (!note || cursor == note->cold_count) {
        return 1;
    }

    const unsigned first_row = cursor % COLD_BATCH_ROWS;
    const unsigned batch = cursor - first_row;
    const unsigned remaining = note->cold_count - batch;
    const unsigned count = remaining < COLD_BATCH_ROWS ? remaining : COLD_BATCH_ROWS;
    uint8_t *header = (uint8_t *)state->cold_script;
    const unsigned offset =
        note->cold_start + batch * COLD_RECORD + cursor / COLD_BATCH_ROWS * COLD_BATCH_HEADER;
    if (!read(file, offset, header, COLD_BATCH_HEADER + count * COLD_RECORD)) {
        return state->epoch == epoch ? LIVE_BANK_LOAD_IO : 1;
    }
    const uint8_t *record = header + COLD_BATCH_HEADER;
    const unsigned following = cold_u16(header + 2);
    if (cold_u16(header) != count || (count == remaining) != (following == ARENA_NEVER) ||
        !cold_deadlines(state, record, count, following)) {
        return LIVE_BANK_LOAD_FORMAT;
    }
    if (state->epoch != epoch) {
        return 1;
    }
    if (state->cold_min_due[first_row] != first_due) {
        return LIVE_BANK_LOAD_FORMAT;
    }

    unsigned i = first_row;
    record += i * COLD_RECORD;
    while (i < count) {
        if (state->epoch != epoch) {
            return 1;
        }
        if (!load_window(state, read, file, record, count - i)) {
            __asm__ volatile("CLI %0;" : "=d"(irq) : : "memory");
            const int current = state->epoch == epoch;
            if (current) {
                state->cold_cursor = batch + i;
            }
            __asm__ volatile("STI %0;" : : "d"(irq) : "memory");
            return current ? LIVE_BANK_LOAD_IO : 1;
        }
        const unsigned first = state->window_first, end = first + state->window_pages;
        const uint8_t *window = (const uint8_t *)state->cold_window;
        unsigned id;
        while (i < count && (id = cold_id(record)) < end) {
            const unsigned address = cold_u16(record);
            const unsigned due = state->cold_min_due[i + 1];
            __asm__ volatile("CLI %0;" : "=d"(irq) : : "memory");
            const int current = state->epoch == epoch;
            if (current) {
                place_page(state->pages + address * ARENA_PAGE, window + (id - first) * ARENA_PAGE);
                if (due != state->cold_due) {
                    state->cold_due = due;
                }
            }
            __asm__ volatile("STI %0;" : : "d"(irq) : "memory");
            if (!current) {
                return 1;
            }
            record += COLD_RECORD;
            ++i;
        }
    }
    __asm__ volatile("CLI %0;" : "=d"(irq) : : "memory");
    if (state->epoch == epoch) {
        state->cold_cursor = batch + count;
    }
    __asm__ volatile("STI %0;" : : "d"(irq) : "memory");
    return 1;
}
