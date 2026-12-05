#include "kn_mem.h"
#include "op1_feature.h"
#include "op1_feature_sound.h"
#include "op1_plugin.h"

#include <stddef.h>
#include <string.h>

#include "live_bank.h"
#include "auto_arena.h"
#include "catalog140.h"
#include "shared_bank.h"
#include "live_voice.h"
#include "r246_keys.h"
#include "../screen/miku.h"

#if !defined(MIKU_R246_HUNDEKRAFT_331) || !defined(__bfin__)
#error "This plug-in uses the R246 Blackfin sound selector and heap"
#endif

#define PLAY_MODE (*(const volatile uint32_t *)0xFF801038u)
#define SYNTH_SLOT (*(const volatile uint32_t *)0xFF8016D4u & 7u)
#define SYNTH_TYPE ((const volatile uint32_t *)0xFF8016E4u)
#define DISK_ACTIVE (*(const volatile uint8_t *)0xFF906EF9u)
#define R246_MALLOC ((void *(*)(uint32_t))0x01A9F348u)
#define R246_FREE ((void (*)(void *))0x01AA0040u)

enum {
    LOAD_RETRY = LIVE_BANK_LOAD_IO,
    LOAD_INVALID = LIVE_BANK_LOAD_FORMAT,
    LOAD_NO_FILE = -3,
    LOAD_NO_RAM = LIVE_BANK_LOAD_MEMORY,
};
enum { ATTACK_CONTINUES, ATTACK_STARTS, ATTACK_REPLACES };
enum { MODE_SCALE, MODE_FIXED, MODE_SEQUENCE, MODE_RANDOM };
enum {
    NO_VOICE = OP1_VOICES,
    SOURCE_BLOCK = OP1_BLOCK / 2,
    LOAD_BYTES_PER_PASS = 68 * 1024,
    LOAD_RETRY_PASSES = 8,
    LOAD_MAX_RETRIES = 2,
    NAND_PAGE = 2048,
    PHYSICAL_LOW_KEY = 53,
    NO_SLOT = 8,
    HEAP_LIMIT = 5000000,
};

extern const op1_engine_ext2_t ENGINE_miku;

typedef struct {
    int fd;
    uint32_t position;
    const uint32_t *extent_map;
    unsigned extent_count;
    uint32_t base, size;
    uint8_t *page;
} BankFile;

typedef struct {
    uint32_t offset, size;
    uint8_t automatic, lanes, storage, lane;
    unsigned stored_bytes, extents, low_key;
} AssetSpan;

typedef struct {
    uint8_t slot, voice, mode;
    uint32_t revision;
    int8_t octave;
} Selection;

typedef struct {
    int16_t blue, green;
    uint16_t preset;
    uint8_t initialized;
    Selection choice;
} MenuMemo;

typedef struct {
    LiveBank bank;
    Arena *arena;
    AssetSpan asset;
    uint32_t auto_base, auto_size;
    uint32_t *extent_map;
    unsigned slot;
    int16_t engine_word;
    unsigned ready;
    unsigned payload_bytes;
    union {
        LiveVoice voice;
        struct {
            LiveBankLoader reader;
            BankFile file;
            uint32_t page[NAND_PAGE / sizeof(uint32_t)];
            SharedFixed shared;
        } loading;
    };
} Workspace;

_Static_assert(sizeof(((Workspace *)0)->loading) <= sizeof(LiveVoice),
               "The shared fixed reader fits in the existing load workspace");

static Workspace *workspace;
static Workspace *volatile published;
static volatile unsigned owner = NO_VOICE, pending = NO_VOICE;
static volatile unsigned owner_held, release_pending;
static volatile int load_failed;
static volatile uint8_t retired[OP1_VOICES];
static volatile unsigned draining, has_output, attack_id;
static const LiveBank *owner_bank;
static unsigned owner_midi, attack_transition;
static uint32_t owner_target;
static int32_t owner_tuning, previous_gain;
static int16_t previous;
static unsigned retry_count, retry_delay;
static unsigned pending_slot = NO_SLOT;
static unsigned owner_physical, owner_shadowed;
static unsigned blocked_keys_slot = NO_SLOT;
static uint32_t blocked_keys;
static Selection configured = {.slot = NO_SLOT};
static AssetSpan selected_asset;
static M140Catalog catalog;
static MenuMemo menu;
static volatile unsigned switching_slot = NO_SLOT;
static int32_t remainder[2];
static unsigned active_slot = NO_SLOT;
static unsigned watch_return;
enum { RETURN_PROBE_PASSES = 16, RETURN_PROBE_MAX = 256 };
static unsigned return_interval;

static unsigned last_rendered_step = UINT32_MAX;
static unsigned played_step = UINT32_MAX, press_cursor = UINT32_MAX;
static uint32_t assigned_keys;
static uint16_t key_steps[LIVE_KEY_COUNT];
static const uint16_t *random_steps;
static uint32_t random_state = UINT32_C(0x7bc54a23);

static const uint16_t fade[] = {32768, 32748, 32687, 32585, 32443, 32261, 32040, 31780, 31481, 31145, 30773,
                                30364, 29921, 29444, 28935, 28394, 27824, 27225, 26599, 25948, 25273, 24576,
                                23859, 23123, 22370, 21602, 20821, 20030, 19229, 18421, 17608, 16792, 15976,
                                15160, 14347, 13539, 12738, 11947, 11166, 10398, 9645,  8909,  8192,  7495,
                                6820,  6169,  5543,  4944,  4374,  3833,  3324,  2847,  2404,  1995,  1623,
                                1287,  988,   728,   507,   325,   183,   81,    20,    0};
_Static_assert(sizeof fade / sizeof fade[0] == SOURCE_BLOCK, "handoff length");

static int16_t auto_tail[SOURCE_BLOCK], tail_previous;
static unsigned tail_pending, auto_rendered;

static unsigned knob_choice(int16_t value, unsigned count)
{
    return ((unsigned)(value > 0 ? value : 0) * count) >> 15;
}

static Selection menu_selection(unsigned slot)
{
    if (!catalog.data || slot >= NO_SLOT || slot != active_slot) {
        return (Selection){.slot = NO_SLOT};
    }
    MenuMemo *memo = &menu;
    if (slot == switching_slot) {
        return memo->choice;
    }
    const volatile int16_t *knobs = op1_synth_knobs(slot);
    const int16_t blue = knobs[0], green = knobs[1];
    if (!memo->initialized || memo->blue != blue || memo->green != green) {
        const unsigned preset = knob_choice(blue, catalog.preset_count);
        const unsigned voice = m140_preset_voice(&catalog, preset, knob_choice(green, catalog.voices));
        const unsigned mode = m140_local_mode(&catalog, preset, voice);
        unsigned revision = memo->choice.revision;
        if (!memo->initialized || preset != memo->preset) {
            press_cursor = UINT32_MAX;
            remainder[1] = 0;
            ++revision;
        } else if (voice != memo->choice.voice) {
            ++revision;
        }
        *memo = (MenuMemo){blue, green, preset, 1, {slot, voice, mode, revision}};
    }
    Selection result = memo->choice;
    result.octave = R246_KEY_OCTAVE[slot];
    return result;
}

static int same_selection(Selection a, Selection b)
{
    return a.slot == b.slot && a.voice == b.voice && a.mode == b.mode && a.revision == b.revision && a.octave == b.octave;
}

static unsigned mode_kind(Selection selection)
{
    return m140_mode_kind(&catalog, selection.voice, selection.mode);
}

static unsigned sounding_midi(uint32_t target, int32_t tuning)
{
    const unsigned first = PHYSICAL_LOW_KEY + (configured.octave == 1 ? 12 : 0);
    unsigned midi = r246_miku_note(target, tuning, first, LIVE_KEY_COUNT);
    return midi ? LIVE_LOW_KEY + midi - first : 0;
}

static unsigned catalog_revision;

int miku_screen_selection(unsigned slot, MikuDisplay *display, MikuGlyphCache *glyph)
{
    uint32_t mask;
    __asm__ volatile("CLI %0;" : "=d"(mask) : : "memory");
    const Selection choice = menu_selection(slot);
    if (choice.slot >= NO_SLOT) {
        __asm__ volatile("STI %0;" : : "d"(mask) : "memory");
        display->glyph_changed = glyph->syllable_token != 0;
        glyph->syllable_token = glyph->count = 0;
        return 0;
    }
    const unsigned kind = m140_display_labels(&catalog, choice.voice, choice.mode,
                                              display->voice, display->mode, display->heading);
    const int ready = published && !draining && same_selection(choice, configured);
    const int valid = ready && (kind < MODE_SEQUENCE || played_step != UINT32_MAX) &&
                      (!owner_held || has_output);
    const unsigned note = valid && owner_held && slot == SYNTH_SLOT && R246_KEY_OCTAVE[slot] == configured.octave
                              ? owner_midi - LIVE_LOW_KEY + selected_asset.low_key : 0;
    display->note = note;
    display->attack = attack_id;
    const unsigned step = kind == MODE_FIXED ? 0 : ready ? last_rendered_step : UINT32_MAX;
    unsigned syllable_token = 0;
    if (step < m140_step_count(&catalog, choice.voice, choice.mode)) {
        const unsigned syllable = m140_step_syllable(&catalog, choice.voice, choice.mode, step);
        display->mouth = note ? m140_mouth(&catalog, syllable) : 0;
        syllable_token = syllable + 1;
    }
    if (glyph->catalog_revision != catalog_revision || glyph->syllable_token != syllable_token) {
        glyph->catalog_revision = catalog_revision;
        glyph->syllable_token = syllable_token;
        glyph->count = syllable_token ? m140_copy_glyph(&catalog, syllable_token - 1, glyph->spans) : 0;
        display->glyph_changed = 1;
    }
    display->span_count = glyph->count;
    __asm__ volatile("STI %0;" : : "d"(mask) : "memory");
    return valid;
}

_Static_assert(OP1_BLOCK == 128 && OP1_VOICE_RATE == 88200 && OP1_SAMPLE_RATE == LIVE_SAMPLE_RATE,
               "OP-1 synth callback rates");

static void retire_owner(void)
{

    retired[owner] = owner != pending;
    if (published && published->arena) {
        arena_cancel(published->arena);
    }
    auto_rendered = tail_pending = 0;
    owner = NO_VOICE;
    owner_bank = NULL;
    owner_held = 0;
    release_pending = 0;
    attack_transition = ATTACK_CONTINUES;
    previous = 0;
}

static void drop_pending(void)
{
    if (pending != owner) {
        retired[pending] = 1;
    }
    pending = NO_VOICE;
    pending_slot = NO_SLOT;
}

static int physical_key_held(unsigned midi)
{
    return R246_PHYSICAL_HELD[midi - LIVE_LOW_KEY] != 0;
}

static void snapshot_blocked_keys(unsigned slot)
{
    blocked_keys_slot = slot;
    blocked_keys = 0;
    for (unsigned key = 0; key < LIVE_KEY_COUNT; ++key) {
        if (R246_PHYSICAL_HELD[key]) {
            blocked_keys |= UINT32_C(1) << key;
        }
    }
}

static int slot_is_miku(unsigned slot)
{
    const volatile int16_t *words = op1_synth_knobs(slot);
    const int order = words[4] - OP1_ENGINE_MAGIC;
    return SYNTH_TYPE[slot] == 14 && order > 0 && order < OP1_SLOTS &&
           op1_sound_engine(order) == &ENGINE_miku.ext.voice;
}

static int selected(void)
{
    return !DISK_ACTIVE && PLAY_MODE == 0 && slot_is_miku(SYNTH_SLOT);
}

static int controls_ready(unsigned slot)
{
    return published && !draining && switching_slot == NO_SLOT && slot == active_slot &&
           selected() && same_selection(menu_selection(slot), configured);
}

static __attribute__((optimize("Os"))) int disk_read(BankFile *file, uint32_t offset, void *destination, uint32_t bytes)
{
    uint8_t *out = destination;
    if (offset != file->position && op1_file_seek(file->fd, (int32_t)offset, 0) != (int32_t)offset) {
        return 0;
    }
    file->position = offset;
    while (bytes) {
        unsigned count = bytes > 32768 ? 32768 : bytes;
        const unsigned in_page = file->position % NAND_PAGE;

        if (in_page && count > NAND_PAGE - in_page) {
            count = NAND_PAGE - in_page;
        }
        uint32_t small;
        uint8_t *dest = out;
        if ((uintptr_t)out & 3u) {
            dest = file->page ? file->page : (uint8_t *)&small;
            const unsigned capacity = file->page ? NAND_PAGE : sizeof small;
            if (count > capacity) {
                count = capacity;
            }
        }
        int got = op1_file_read(file->fd, dest, count);
        if (got <= 0 || (unsigned)got > count) {
            return 0;
        }
        if (dest != out) {
            memcpy(out, dest, (unsigned)got);
        }
        out += got;
        bytes -= got;
        file->position += got;
    }
    return 1;
}

static unsigned extent_index(const uint32_t *map, unsigned count, uint32_t offset)
{
    unsigned first = 0, last = count;
    while (first + 1 < last) {
        unsigned mid = first + (last - first) / 2;
        if (map[2 * mid] > offset) last = mid;
        else first = mid;
    }
    return first;
}

static int file_read_at(void *context, uint32_t offset, void *destination, uint32_t bytes)
{
    BankFile *file = context;
    if (offset > file->size || bytes > file->size - offset) return 0;
    offset += file->base;
    if (!file->extent_count) return disk_read(file, offset, destination, bytes);
    const uint32_t *map = file->extent_map;
    unsigned first = extent_index(map, file->extent_count, offset);
    uint8_t *out = destination;
    while (bytes) {
        unsigned count = bytes;
        if (first + 1 < file->extent_count && map[2 * first + 2] - offset < count)
            count = map[2 * first + 2] - offset;
        if (!disk_read(file, map[2 * first + 1] + offset - map[2 * first], out, count)) return 0;
        offset += count;
        out += count;
        bytes -= count;
        ++first;
    }
    return 1;
}

static void *allocate_workspace(uint32_t bytes)
{
    void *memory = R246_MALLOC(bytes);
    const uintptr_t address = (uintptr_t)memory;
    if ((address & 3u) || address < KN_HEAP0_LO || address >= KN_HEAP0_HI) {
        return NULL;
    }
    if (bytes > KN_HEAP0_HI - address) {
        R246_FREE(memory);
        return NULL;
    }
    return memory;
}

static unsigned rounded_bytes(unsigned bytes)
{
    return (bytes + 3u) & ~3u;
}

static unsigned available_payload(void)
{
    unsigned used = rounded_bytes(catalog.bytes);
    if (workspace) {
        used += sizeof *workspace + workspace->payload_bytes;
    }
    if (random_steps) {
        used += rounded_bytes(
            (catalog.syllables + 1 + m140_step_count(&catalog, configured.voice, configured.mode)) *
            sizeof random_steps[0]);
    }
    return used < HEAP_LIMIT ? HEAP_LIMIT - used : 0;
}

static void *allocate_payload(uint32_t bytes)
{
    const unsigned budget = available_payload();
    if (bytes > (budget & ~3u)) return NULL;
    const unsigned size = rounded_bytes(bytes);
    void *memory = allocate_workspace(size);
    if (memory) {
        workspace->payload_bytes += size;
    }
    return memory;
}

static unsigned moved(unsigned current, int delta, unsigned count)
{
    int next = (int)current + delta;
    return next < 0 ? 0 : next >= (int)count ? count - 1 : (unsigned)next;
}

static unsigned move_encoder(unsigned current, unsigned count, int32_t *rest, int delta)
{
    if ((!current && *rest < 0) || (current + 1 == count && *rest > 0)) {
        *rest = 0;
    }
    const unsigned next = moved(current, op1_eng_detents(rest, delta), count);
    if ((!next && *rest < 0) || (next + 1 == count && *rest > 0)) {
        *rest = 0;
    }
    return next;
}

static int load_preset_table(BankFile *file, M140Catalog *next, uint8_t *directory)
{
    const uint32_t gap = m140_preset_gap(next);
    if (gap >= M140_PRESET_MAGIC) {
        const uint32_t start = 20 + next->bytes;
        uint8_t header[M140_PRESET_HEADER] __attribute__((aligned(4)));
        const unsigned bytes = gap < sizeof header ? gap : sizeof header;
        if (!file_read_at(file, start, header, bytes)) return LOAD_RETRY;
        unsigned count;
        const int status = m140_presets_header(next, header, gap, &count);
        if (status < 0) return LOAD_INVALID;
        if (status > 0) {
            uint8_t *masks = allocate_workspace(count);
            if (!masks) return LOAD_NO_RAM;
            int result = LOAD_RETRY;
            if (file_read_at(file, start + sizeof header, masks, count)) {
                result = m140_attach_presets(next, directory, masks, count) ? 1 : LOAD_INVALID;
            }
            R246_FREE(masks);
            return result;
        }
    }
    return m140_infer_presets(next) ? 1 : LOAD_INVALID;
}

static int load_catalog(unsigned slot)
{
    const int fd = op1_file_open("/yaffs2/user/miku.scb", OP1_FILE_READ);
    if (fd < 0) {
        return LOAD_NO_FILE;
    }
    const int32_t length = op1_file_seek(fd, 0, 2);
    BankFile file = {.fd = fd};
    uint32_t header[5], size = 0;
    uint8_t *directory = NULL;
    M140Catalog next;
    int result = LOAD_RETRY;
    if (length >= 0) {
        file.position = file.size = (uint32_t)length;
        if (file.size < sizeof header) {
            result = LOAD_INVALID;
        } else if (!file_read_at(&file, 0, header, sizeof header)) {
            result = LOAD_RETRY;
        } else if (!m140_header((const uint8_t *)header, file.size, &size)) {
            result = LOAD_INVALID;
        } else if (!(directory = allocate_workspace(size))) {
            result = LOAD_NO_RAM;
        } else if (!file_read_at(&file, sizeof header, directory, size)) {
            result = LOAD_RETRY;
        } else {
            result = m140_parse(&next, directory, size, file.size) ?
                     load_preset_table(&file, &next, directory) : LOAD_INVALID;
        }
    }
    if (op1_file_close(fd) != 0 && result >= 0) {
        result = LOAD_RETRY;
    }
    if (result > 0) {
        uint32_t mask;
        __asm__ volatile("CLI %0;" : "=d"(mask) : : "memory");
        if (selected() && SYNTH_SLOT == slot) {
            catalog = next;
            ++catalog_revision;
            directory = NULL;
            watch_return = 0;
        } else {
            result = 0;
        }
        __asm__ volatile("STI %0;" : : "d"(mask) : "memory");
    }
    if (directory) {
        R246_FREE(directory);
    }
    return result;
}

static void free_workspace(void)
{
    if (workspace) {
        if (workspace->extent_map) R246_FREE(workspace->extent_map);
        if (workspace->arena) {
            if (workspace->arena->index) {
                R246_FREE(workspace->arena->index);
            }
            R246_FREE(workspace->arena);
        } else {
            live_bank_free_sized(&workspace->bank, R246_FREE);
        }
        R246_FREE(workspace);
        workspace = NULL;
    }
}

static int same_asset(AssetSpan a, AssetSpan b)
{
    return a.offset == b.offset && a.size == b.size && a.automatic == b.automatic && a.lanes == b.lanes &&
           a.storage == b.storage && a.lane == b.lane;
}

static unsigned step_count(Selection selection)
{
    return m140_step_count(&catalog, selection.voice, selection.mode);
}

static unsigned step_lane(Selection selection, unsigned step)
{
    return m140_step_lane(&catalog, selection.voice, selection.mode, step);
}

static int prepare_random_steps(void)
{
    const unsigned steps = step_count(configured);
    if (random_steps || mode_kind(configured) != MODE_RANDOM || steps < 2) {
        return 1;
    }
    const unsigned syllables = catalog.syllables;
    const unsigned bytes = rounded_bytes((syllables + 1 + steps) * sizeof(uint16_t));
    if (bytes > available_payload()) {
        return 0;
    }
    uint16_t *start = allocate_workspace(bytes);
    if (!start) {
        return 0;
    }
    uint16_t *positions = start + syllables + 1;
    memset(start, 0, (syllables + 1) * sizeof *start);
    for (unsigned step = 0; step < steps; ++step) {
        const unsigned id = m140_step_syllable(&catalog, configured.voice, configured.mode, step);
        ++start[id + 1];
    }
    for (unsigned id = 0; id < syllables; ++id) {
        start[id + 1] += start[id];
    }
    for (unsigned step = steps; step; --step) {
        const unsigned id = m140_step_syllable(&catalog, configured.voice, configured.mode, step - 1);
        positions[--start[id + 1]] = step - 1;
    }
    for (unsigned id = 0; id < syllables; ++id) {
        start[id] = start[id + 1];
    }
    start[syllables] = steps;
    random_steps = start;
    return 1;
}

static int change_bank(Selection next)
{
    const unsigned kind = mode_kind(next);
    M140AssetView view;
    AssetSpan asset = {0};
    if (m140_asset_view(&catalog, next.voice, next.mode, next.octave, &view)) {
        asset = (AssetSpan){view.offset, view.bytes, kind >= MODE_SEQUENCE, view.lanes,
                            view.storage, kind == MODE_FIXED ? view.fixed_lane : 0,
                            view.stored_bytes, view.extents, view.low_key};
    }
    const int reuse = asset.size && workspace && same_asset(asset, workspace->asset);
    uint32_t mask;
    __asm__ volatile("CLI %0;" : "=d"(mask) : : "memory");
    if (!same_selection(menu_selection(next.slot), next)) {
        __asm__ volatile("STI %0;" : : "d"(mask) : "memory");
        return 0;
    }
    if (pending != NO_VOICE) {
        drop_pending();
    }
    if (owner != NO_VOICE) {
        retire_owner();
    }
    published = NULL;
    draining = 0;
    const int octave_changed = configured.slot == next.slot && configured.octave != next.octave;
    const int range_only = octave_changed && configured.voice == next.voice &&
                           configured.mode == next.mode && configured.revision == next.revision;
    if (octave_changed) {
        snapshot_blocked_keys(next.slot);
    }
    configured = next;
    selected_asset = asset;
    assigned_keys = 0;
    if (!range_only) {
        last_rendered_step = played_step = UINT32_MAX;
        if (kind != MODE_SEQUENCE) press_cursor = UINT32_MAX;
    }
    const uint16_t *steps = random_steps;
    random_steps = NULL;
    load_failed = 0;
    if (reuse) {
        workspace->slot = next.slot;
        workspace->engine_word = op1_synth_knobs(next.slot)[4];
    }
    __asm__ volatile("STI %0;" : : "d"(mask) : "memory");
    if (steps) {
        R246_FREE((void *)steps);
    }
    retry_count = retry_delay = 0;
    if (!reuse) {
        free_workspace();
    }
    return 1;
}

static void discard(void)
{
    uint32_t mask;
    __asm__ volatile("CLI %0;" : "=d"(mask) : : "memory");
    if (pending != NO_VOICE) {
        drop_pending();
    }
    if (owner != NO_VOICE) {
        retire_owner();
    }
    published = NULL;
    draining = 0;
    configured = (Selection){.slot = NO_SLOT};
    memset(&selected_asset, 0, sizeof selected_asset);
    assigned_keys = 0;
    last_rendered_step = played_step = press_cursor = UINT32_MAX;
    load_failed = 0;
    const uint8_t *directory = catalog.data;
    const uint16_t *steps = random_steps;
    random_steps = NULL;
    memset(&catalog, 0, sizeof catalog);
    memset(&menu, 0, sizeof menu);
    remainder[0] = remainder[1] = 0;
    miku_leave_art_picker();
    active_slot = NO_SLOT;
    __asm__ volatile("STI %0;" : : "d"(mask) : "memory");
    retry_count = retry_delay = 0;
    free_workspace();
    if (directory) {
        R246_FREE((void *)directory);
    }
    if (steps) {
        R246_FREE((void *)steps);
    }
}

static __attribute__((optimize("Os"))) int start_bank(BankFile *file)
{
    if (sizeof(Workspace) > available_payload()) {
        return LOAD_NO_RAM;
    }
    Workspace *next = allocate_workspace(sizeof *next);
    if (!next) {
        return LOAD_NO_RAM;
    }
    memset(next, 0, sizeof *next);
    next->asset = selected_asset;
    next->slot = configured.slot;
    next->engine_word = op1_synth_knobs(next->slot)[4];
    workspace = next;
    if (next->asset.extents) {
        const unsigned n = next->asset.extents;
        uint32_t *map = allocate_payload(n * 8u);
        if (!map) return LOAD_NO_RAM;
        next->extent_map = map;
        if (!disk_read(file, next->asset.offset, map, n * 8u)) return LOAD_RETRY;
        const unsigned limit = next->asset.offset + next->asset.stored_bytes;
        if (map[0] != 0) return LOAD_INVALID;
        for (unsigned i = 0; i < n; ++i) {
            unsigned end = i + 1 == n ? file->size : map[2*i+2];
            if (end <= map[2*i] || end > file->size || map[2*i+1] > limit ||
                end - map[2*i] > limit - map[2*i+1]) return LOAD_INVALID;
        }
        file->base = 0;
        file->extent_map = map;
        file->extent_count = n;
    }
    SharedAsset shared;
    const int wrapped = next->asset.storage == M140_STORAGE_SHARED;
    if (wrapped) {
        const int read = shared_asset_read(&shared, file_read_at, file, file->size, next->asset.lanes);
        if (read < 0) {
            return read;
        }
    }
    if (next->asset.automatic) {
        if (wrapped) {
            file->base += shared.auto_offset;
            file->size = shared.auto_size;
        }
        next->auto_base = file->base;
        next->auto_size = file->size;
        const int result = arena_open(&next->arena, file_read_at, file, file->size, next->asset.lanes,
                                      available_payload(), allocate_payload);
        return result < 0 ? result : 1;
    }
    file->page = (uint8_t *)next->loading.page;
    next->loading.file = *file;
    if (wrapped) {
        SharedFixed *fixed = &next->loading.shared;
        const int read = shared_fixed_open(fixed, &shared, next->asset.lane, file_read_at,
                                           &next->loading.file, file->size);
        if (read < 0) {
            return read;
        }
        return live_bank_start_sized(&next->loading.reader, &next->bank, shared_fixed_read, fixed,
                                     fixed->raw_size, allocate_payload);
    }
    return live_bank_start_sized(&next->loading.reader, &next->bank, file_read_at, &next->loading.file,
                                 file->size, allocate_payload);
}

static __attribute__((optimize("Os"))) int load_step(void)
{

    const int fd = op1_file_open("/yaffs2/user/miku.scb", OP1_FILE_READ);
    if (fd < 0) {
        return LOAD_NO_FILE;
    }

    BankFile file = {.fd = fd, .base = selected_asset.offset, .size = selected_asset.size};
    int result = 1;
    if (!workspace) {
        result = start_bank(&file);
    } else if (workspace->arena) {
        file.extent_map = workspace->extent_map;
        file.extent_count = workspace->asset.extents;
        file.base = workspace->auto_base;
        file.size = workspace->auto_size;
    } else {
        workspace->loading.file.fd = fd;
        workspace->loading.file.position = 0;
    }
    if (result == 1) {
        if (workspace->arena) {
            result = arena_load(workspace->arena, file_read_at, &file, LOAD_BYTES_PER_PASS);
        } else {
            result = live_bank_step_prepared(&workspace->loading.reader, LOAD_BYTES_PER_PASS);
        }
    }
    if (op1_file_close(fd) != 0 && result >= 0) {
        return LOAD_RETRY;
    }
    if (result == 1) {
        unsigned shift = LIVE_LOW_KEY - workspace->asset.low_key;
        if (workspace->arena) {
            for (unsigned i = 0; i < workspace->asset.lanes; ++i)
                workspace->arena->banks[i].pitch_offset = shift;
            if (workspace->extent_map) {
                const uint32_t *map = workspace->extent_map;
                unsigned start = workspace->auto_base + workspace->arena->index->resident_bytes;
                unsigned end = workspace->auto_base + workspace->auto_size;
                unsigned i = extent_index(map, workspace->asset.extents, start);
                if (i + 1 < workspace->asset.extents && map[2*i+2] < end) return LOAD_INVALID;
                workspace->auto_base += map[2*i+1] - map[2*i];
            }
        } else {
            workspace->bank.pitch_offset = shift;
        }
        if (workspace->extent_map) {
            R246_FREE(workspace->extent_map);
            workspace->extent_map = NULL;
            workspace->payload_bytes -= workspace->asset.extents * 8u;
        }
        workspace->ready = 1;
    }
    return result;
}

static int fill_auto(Workspace *set)
{
    Arena *arena = set->arena;
    const ArenaNote *note = arena->note;
    if (!note || arena->cold_cursor == note->cold_count) {
        return 1;
    }
    const int fd = op1_file_open("/yaffs2/user/miku.scb", OP1_FILE_READ);
    if (fd < 0) {
        return LOAD_RETRY;
    }
    BankFile file = {.fd = fd, .base = set->auto_base, .size = set->auto_size};
    const int result = arena_fill(arena, file_read_at, &file);
    return op1_file_close(fd) != 0 && result >= 0 ? LOAD_RETRY : result;
}

static void handle_load_error(int loaded)
{
    free_workspace();
    if ((loaded == LOAD_RETRY || loaded == LOAD_NO_FILE) && retry_count < LOAD_MAX_RETRIES) {
        ++retry_count;
        retry_delay = LOAD_RETRY_PASSES;
        return;
    }
    uint32_t mask;
    __asm__ volatile("CLI %0;" : "=d"(mask) : : "memory");
    load_failed = loaded;
    if (pending != NO_VOICE) {
        drop_pending();
    }
    __asm__ volatile("STI %0;" : : "d"(mask) : "memory");
}

static void service_playing(Workspace *active)
{
    if (!active->arena) {
        return;
    }
    const int result = fill_auto(active);
    if (result >= 0) {
        retry_count = 0;
        return;
    }

    if (result == LOAD_RETRY && retry_count < LOAD_MAX_RETRIES) {
        ++retry_count;
        return;
    }
    uint32_t mask;
    __asm__ volatile("CLI %0;" : "=d"(mask) : : "memory");
    if (owner != NO_VOICE) {
        retire_owner();
    }
    published = NULL;
    __asm__ volatile("STI %0;" : : "d"(mask) : "memory");
    handle_load_error(result);
}

static Selection active_selection(void)
{
    uint32_t mask;
    __asm__ volatile("CLI %0;" : "=d"(mask) : : "memory");
    const Selection choice = menu_selection(SYNTH_SLOT);
    __asm__ volatile("STI %0;" : : "d"(mask) : "memory");
    return choice;
}

static int begin_selector_release(void)
{
    uint32_t mask;
    __asm__ volatile("CLI %0;" : "=d"(mask) : : "memory");
    const int playing = owner != NO_VOICE;
    if (pending != NO_VOICE) {
        drop_pending();
    }
    if (playing) {
        draining = 1;
        if (owner_held) {
            owner_held = 0;
            release_pending = 1;
        }
    }
    __asm__ volatile("STI %0;" : : "d"(mask) : "memory");
    return playing;
}

static void service(int event, int32_t argument)
{
    if (event == OP1_EV_DISK && argument == 0) {
        discard();
        watch_return = 1;
        return_interval = RETURN_PROBE_PASSES;
        return;
    }
    if (event != OP1_EV_SERVICE) {
        return;
    }
    const unsigned slot = selected() ? SYNTH_SLOT : NO_SLOT;
    if (slot != active_slot) {
        discard();
        active_slot = slot;
    }
    if (slot == NO_SLOT) {
        return;
    }
    if (!catalog.data) {
        if (watch_return && load_failed == LOAD_NO_FILE) {
            if (++retry_delay < return_interval) {
                return;
            }
            retry_delay = 0;
            if (return_interval < RETURN_PROBE_MAX) {
                return_interval *= 2;
            }
            load_failed = 0;
        }
        if (!load_failed) {
            if (retry_delay) {
                --retry_delay;
            } else {
                const int loaded = load_catalog(slot);
                if (loaded < 0) {
                    handle_load_error(loaded);
                }
            }
        }
        return;
    }
    const Selection choice = active_selection();
    if (choice.slot == NO_SLOT) {
        return;
    }
    if (draining || !same_selection(choice, configured)) {
        if (choice.slot == configured.slot) {

            if (draining ? owner != NO_VOICE : begin_selector_release()) {
                if (published) {
                    service_playing(workspace);
                }
                return;
            }
        }
        if (!change_bank(choice)) {
            return;
        }
    }
    if (published) {
        service_playing(workspace);
        return;
    }
    if (load_failed || !selected_asset.size) {
        return;
    }
    if (retry_delay) {
        --retry_delay;
        return;
    }
    if (!prepare_random_steps()) {
        handle_load_error(LOAD_NO_RAM);
        return;
    }
    const int loaded = workspace && workspace->ready ? 1 : load_step();
    if (!selected() || SYNTH_SLOT != slot) {
        discard();
        return;
    }
    if (loaded < 0) {
        if (same_selection(active_selection(), configured)) {
            handle_load_error(loaded);
        } else {
            free_workspace();
        }
        return;
    }
    if (!loaded) {
        return;
    }

    uint32_t mask;
    __asm__ volatile("CLI %0;" : "=d"(mask) : : "memory");
    if (!selected() || SYNTH_SLOT != slot) {
        __asm__ volatile("STI %0;" : : "d"(mask) : "memory");
        discard();
        return;
    }
    if (same_selection(menu_selection(SYNTH_SLOT), configured)) {
        snapshot_blocked_keys(configured.slot);
        published = workspace;
    }
    __asm__ volatile("STI %0;" : : "d"(mask) : "memory");
}

static void finish_unheard_press(int released);

static void note_on(void *self, const int16_t *params)
{
    (void)params;
    const unsigned slot = (unsigned)op1_voice_index(self);
    const unsigned synth = SYNTH_SLOT;
    uint32_t mask;
    __asm__ volatile("CLI %0;" : "=d"(mask) : : "memory");
    if (!controls_ready(synth)) {
        if (slot == pending) {
            drop_pending();
        }
        if (slot == owner) {
            owner_shadowed = 1;
        } else {
            retired[slot] = 1;
        }
        __asm__ volatile("STI %0;" : : "d"(mask) : "memory");
        return;
    }
    if (pending != NO_VOICE) {
        finish_unheard_press(0);
    } else if (!owner_held) {
        assigned_keys = 0;
    }
    pending = slot;
    pending_slot = synth;
    retired[slot] = 0;
    __asm__ volatile("STI %0;" : : "d"(mask) : "memory");
}

static void note_off(void *self)
{
    uint32_t mask;
    __asm__ volatile("CLI %0;" : "=d"(mask) : : "memory");
    const unsigned slot = (unsigned)op1_voice_index(self);
    if (slot == pending) {
        finish_unheard_press(1);
    }
    if (slot == owner && !(owner_shadowed && owner_physical && physical_key_held(owner_midi))) {
        owner_held = 0;
        release_pending = 1;
    }
    __asm__ volatile("STI %0;" : : "d"(mask) : "memory");
}

static int finished(void *self)
{
    return retired[op1_voice_index(self)];
}

static int32_t knob(int16_t word)
{
    return word > 0 ? word : 0;
}

static unsigned random_rank(unsigned count)
{
    random_state ^= random_state << 13;
    random_state ^= random_state >> 17;
    random_state ^= random_state << 5;
    return random_state % count;
}

static unsigned next_step(void)
{
    const unsigned count = step_count(configured);
    if (count < 2) {
        return 0;
    }
    if (mode_kind(configured) == MODE_SEQUENCE) {
        return press_cursor == UINT32_MAX || press_cursor + 1 == count ? 0 : press_cursor + 1;
    }
    if (press_cursor == UINT32_MAX) {
        return random_rank(count);
    }

    const unsigned prior = m140_step_syllable(&catalog, configured.voice, configured.mode, press_cursor);
    const unsigned first = random_steps[prior], after = random_steps[prior + 1];
    const unsigned eligible = count - (after - first);
    if (!eligible) {
        return press_cursor;
    }
    const unsigned pick = random_rank(eligible);
    const uint16_t *positions = random_steps + catalog.syllables + 1;
    unsigned low = first, high = after;
    while (low < high) {
        const unsigned middle = low + (high - low) / 2;
        if ((unsigned)positions[middle] - (middle - first) <= pick) {
            low = middle + 1;
        } else {
            high = middle;
        }
    }
    return pick + (low - first);
}

static unsigned record_press(unsigned midi)
{
    const unsigned key = midi - LIVE_LOW_KEY;
    press_cursor = next_step();
    key_steps[key] = press_cursor;
    assigned_keys |= UINT32_C(1) << key;
    return press_cursor;
}

static void finish_unheard_press(int released)
{
    Workspace *active = published;
    if (active && (active->arena || blocked_keys) && controls_ready(pending_slot)) {
        const unsigned midi = sounding_midi(R246_KEY_TARGET[pending], r246_tuning());
        if (midi) {
            const uint32_t key = UINT32_C(1) << (midi - LIVE_LOW_KEY);
            blocked_keys &= ~key;
            if (active->arena) {
                record_press(midi);
                if (released) {
                    assigned_keys &= ~key;
                }
            }
        }
    }
    drop_pending();
}

static const LiveBank *automatic_press_bank(Workspace *active, unsigned midi)
{
    played_step = record_press(midi);
    return &active->arena->banks[step_lane(configured, played_step)];
}

static void capture_auto_tail(Workspace *active)
{
    tail_previous = previous;

    const int ready = arena_ready(active->arena);
    if (ready) {
        live_voice_render_final(&active->voice, auto_tail, SOURCE_BLOCK);
    }
    for (unsigned i = 0; i < SOURCE_BLOCK; ++i) {
        int32_t level = ready ? ((int32_t)auto_tail[i] * previous_gain) >> 15 : previous;
        auto_tail[i] = (int16_t)((level * fade[i]) >> 15);
    }
}

static int16_t clamp_pcm(int value)
{
    if (value > 32767) {
        return 32767;
    }
    if (value < -32768) {
        return -32768;
    }
    return (int16_t)value;
}

static void mix_auto_tail(int16_t *out)
{
    int32_t last = tail_previous;
    for (unsigned i = 0; i < SOURCE_BLOCK; ++i) {
        const int current = auto_tail[i];
        out[2 * i] = clamp_pcm(out[2 * i] + ((last + current) >> 1));
        out[2 * i + 1] = clamp_pcm(out[2 * i + 1] + current);
        last = current;
    }
    tail_pending = 0;
}

static void start_note(Workspace *active, const LiveBank *bank, unsigned slot, unsigned midi, int32_t tuning,
                       uint32_t target, int16_t orange)
{
    if (active->arena) {

        if (owner != NO_VOICE) {
            const unsigned keep_tail = auto_rendered || tail_pending;
            if (auto_rendered) {
                capture_auto_tail(active);
            }
            retire_owner();
            tail_pending = keep_tail;
        }
        arena_begin(active->arena, (unsigned)(bank - active->arena->banks), midi);
    }
    attack_transition = owner == NO_VOICE ? ATTACK_STARTS : ATTACK_REPLACES;

    if (attack_transition == ATTACK_REPLACES) {
        live_voice_render_final(&active->voice, active->voice.scratch.output, SOURCE_BLOCK);
    }
    if (owner != NO_VOICE && owner != slot) {
        retired[owner] = 1;
    }
    owner = slot;
    retired[slot] = 0;
    owner_bank = bank;
    owner_midi = midi;
    owner_target = target;
    owner_tuning = tuning;
    owner_held = 1;
    owner_physical = physical_key_held(midi);
    owner_shadowed = 0;
    blocked_keys &= ~(UINT32_C(1) << (midi - LIVE_LOW_KEY));
    release_pending = 0;
    has_output = 0;
    live_voice_start_fresh(&active->voice, bank, midi, tuning, live_voice_octave_bend(orange));
}

static unsigned key_midi(const LiveBank *bank, uint32_t target, int32_t tuning)
{
    const unsigned midi = sounding_midi(target, tuning);
    const LiveKey *key = live_bank_key(bank, midi);
    return key && key->onset.count && key->sustain.count && key->release.count ? midi : 0;
}

static void render(void *self, int16_t *out, const int16_t *params)
{
    const unsigned slot = (unsigned)op1_voice_index(self);
    Workspace *active = published;
    const unsigned built = (unsigned)op1_current_slot();
    if (built >= 8) {
        if (slot == pending) drop_pending();
        if (slot == owner) retire_owner();
    } else if (active && (active->slot != built || SYNTH_SLOT != built || SYNTH_TYPE[built] != 14 ||
                          op1_synth_knobs(built)[4] != active->engine_word)) {
        if (owner != NO_VOICE && slot == owner) {
            retire_owner();
        }
        active = NULL;
    } else if (active && R246_KEY_OCTAVE[built] != configured.octave) {
        if (slot == pending) drop_pending();
        if (slot == owner && owner_held) {
            owner_held = 0;
            release_pending = draining = 1;
        }
    } else if (active && !draining && (slot == pending || slot == owner)) {
        const int32_t tuning = r246_tuning();

        if (pending != NO_VOICE && pending_slot == built && controls_ready(built)) {
            const uint32_t target = R246_KEY_TARGET[pending];
            if (target) {
                const unsigned midi = sounding_midi(target, tuning);
                if (midi) {
                    const LiveBank *bank = active->arena ? automatic_press_bank(active, midi) : &active->bank;
                    const LiveKey *key = live_bank_key(bank, midi);
                    if (key && key->onset.count && key->sustain.count && key->release.count) {
                        start_note(active, bank, pending, midi, tuning, target, params[3]);
                    }
                } else if (tuning > 0 && owner_held && owner == pending) {

                    owner_held = 0;
                    release_pending = 1;
                }
                drop_pending();
            }
        }
        if (slot == owner) {

            const uint32_t target = R246_KEY_TARGET[slot];
            const unsigned old_key = owner_midi - LIVE_LOW_KEY;
            if (owner_held && owner_shadowed && owner_physical && !physical_key_held(owner_midi)) {
                owner_held = 0;
                release_pending = 1;
            }
            if (blocked_keys_slot == built) {
                for (uint32_t keys = blocked_keys; keys; keys &= keys - 1) {
                    const unsigned key = __builtin_ctz(keys);
                    if (!R246_PHYSICAL_HELD[key]) {
                        blocked_keys &= ~(UINT32_C(1) << key);
                    }
                }
            }
            if (owner_held && active->arena) {

                uint32_t older = assigned_keys & ~(UINT32_C(1) << old_key);
                while (older) {
                    const unsigned key = __builtin_ctz(older);
                    if (!R246_PHYSICAL_HELD[key]) {
                        assigned_keys &= ~(UINT32_C(1) << key);
                    }
                    older &= older - 1;
                }
            }
            if (owner_held && pending != slot && target != owner_target) {
                const int ready = controls_ready(built);
                const unsigned midi = ready ? key_midi(owner_bank, target, tuning) : sounding_midi(target, tuning);
                if (midi && midi != owner_midi) {
                    const unsigned key = midi - LIVE_LOW_KEY;
                    const uint32_t bit = UINT32_C(1) << key;
                    if (!ready) {
                        if (blocked_keys_slot == built && R246_PHYSICAL_HELD[key]) {
                            blocked_keys |= bit;
                        }
                        owner_target = target;
                    } else if (blocked_keys_slot == built && (blocked_keys & bit)) {
                        owner_target = target;
                    } else {
                        const LiveBank *bank = owner_bank;
                        if (active->arena && R246_PHYSICAL_HELD[key]) {
                            const int previous_down = R246_PHYSICAL_HELD[old_key];
                            if (!previous_down) {
                                assigned_keys &= ~(UINT32_C(1) << old_key);
                            }
                            if (previous_down || !(assigned_keys & bit)) {
                                bank = automatic_press_bank(active, midi);
                            } else {
                                played_step = key_steps[key];
                                if (mode_kind(configured) == MODE_RANDOM) {
                                    press_cursor = played_step;
                                }
                                bank = &active->arena->banks[step_lane(configured, played_step)];
                            }
                        }
                        start_note(active, bank, slot, midi, tuning, target, params[3]);
                    }
                } else if (midi && ready) {
                    owner_target = target;
                }
            }
            if (tuning > 0 && tuning != owner_tuning) {
                live_voice_tune(&active->voice, owner_midi, tuning);
                owner_tuning = tuning;
            }
        }
    }
    if (!active || slot != owner || (active->arena && !arena_ready(active->arena))) {
        for (unsigned i = 0; i < OP1_BLOCK; ++i) {
            out[i] = 0;
        }
        if (active && slot == owner && active->arena) {
            previous = 0;
            auto_rendered = 0;
            if (tail_pending) {
                mix_auto_tail(out);
            }
        }
        return;
    }

    LiveVoice *voice = &active->voice;
    live_voice_bend(voice, live_voice_octave_bend(params[3]));
    live_voice_tremolo(voice, knob(params[2]));
    if (release_pending) {
        live_voice_off(voice);
        release_pending = 0;
    }

    _Static_assert((unsigned)SOURCE_BLOCK == (unsigned)LIVE_VOICE_TILE, "voice output buffer size");
    int16_t *source = voice->scratch.output;
    int32_t gain = op1_voice_vel_gain(self);
    if (gain >= 32766) {
        gain = 32768;
    }
    if (attack_transition == ATTACK_REPLACES) {

        int32_t last = previous;
        for (unsigned i = 0; i < SOURCE_BLOCK; ++i) {
            int32_t level = (source[i] * previous_gain) >> 15;
            int32_t current = (level * fade[i]) >> 15;
            out[2 * i] = (int16_t)((last + current) >> 1);
            out[2 * i + 1] = (int16_t)current;
            last = current;
        }
        previous = 0;
        previous_gain = gain;
        attack_transition = ATTACK_CONTINUES;
        return;
    }
    live_voice_render(voice, source, SOURCE_BLOCK);
    if (!has_output) {
        last_rendered_step = active->arena ? played_step : owner_midi - LIVE_LOW_KEY;
        ++attack_id;
        has_output = 1;
    }
    if (active->arena) {
        arena_advance(active->arena);
    }
    if (attack_transition == ATTACK_STARTS) {
        previous_gain = gain;
    }
    attack_transition = ATTACK_CONTINUES;
    const int32_t gain_step = gain - previous_gain;
    uint32_t ramp = (uint32_t)previous_gain * SOURCE_BLOCK;
    previous_gain = gain;
    int16_t last = previous;
    if (!gain_step && gain == 32768) {
        for (unsigned i = 0; i < SOURCE_BLOCK; ++i) {
            const int16_t current = source[i];
            out[2 * i] = (int16_t)(((int32_t)last + current) >> 1);
            out[2 * i + 1] = current;
            last = current;
        }
    } else {
        for (unsigned i = 0; i < SOURCE_BLOCK; ++i) {
            ramp += gain_step;
            int32_t current = ((int32_t)source[i] * (int32_t)(ramp / SOURCE_BLOCK)) >> 15;
            out[2 * i] = (int16_t)(((int32_t)last + current) >> 1);
            out[2 * i + 1] = current;
            last = current;
        }
    }
    previous = last;
    if (active->arena) {
        auto_rendered = 1;
        if (tail_pending) {
            mix_auto_tail(out);
        }
    }
    if (!live_voice_active(voice)) {
        retire_owner();
    }
}

#define R246_KNOB_DISPATCH ((void (*)(int, int16_t *))0x019B6C0Cu)
static void turn_continuous(int index, int value)
{
    int16_t delta;
    if (value < -16384 || value > 16383) {
        delta = (int16_t)value;
        R246_KNOB_DISPATCH(index, &delta);
        delta = (int16_t)value;
    } else {
        delta = (int16_t)(2 * value);
    }
    R246_KNOB_DISPATCH(index, &delta);
}

static int menu_word(unsigned index, unsigned count)
{
    return (index * 32768 + count - 1) / count;
}

static void select_preset(Selection old, unsigned preset, unsigned voice, int reset_voice)
{
    const unsigned stored_voice = knob_choice(menu.green, catalog.voices);
    switching_slot = old.slot;
    int changed = 1;
    if (preset != menu.preset) {
        changed = op1_engine_word_set(&ENGINE_miku.ext.voice, 0, menu_word(preset, catalog.preset_count));
    }
    if (changed && (reset_voice || voice != stored_voice)) {
        op1_engine_word_set(&ENGINE_miku.ext.voice, 1, menu_word(voice, catalog.voices));
    }

    // Commit both words together for playback and remember changes made between service calls.
    uint32_t mask;
    __asm__ volatile("CLI %0;" : "=d"(mask) : : "memory");
    switching_slot = NO_SLOT;
    menu_selection(old.slot);
    __asm__ volatile("STI %0;" : : "d"(mask) : "memory");
}

static void turn_preset(Selection current, int value, unsigned count)
{
    const unsigned next = move_encoder(menu.preset, count, &remainder[0], value);
    if (next != menu.preset) {
        const unsigned voice = m140_preset_voice(&catalog, next, current.voice);
        select_preset(current, next, voice, 0);
    }
}

static void choose_preset_voice(Selection choice, int event, int value)
{
    if (event == OP1_ENG_PUSH && !value) return;
    uint8_t voices[M140_MAX_VOICES];
    unsigned count = 0, current = 0;
    for (unsigned voice = 0; voice < catalog.voices; ++voice) {
        if (m140_supports_voice(&catalog, menu.preset, voice)) {
            if (voice == choice.voice) {
                current = count;
            }
            voices[count++] = voice;
        }
    }
    if (event == OP1_ENG_PUSH) {
        select_preset(choice, menu.preset, voices[0], 1);
    } else {
        const unsigned next = move_encoder(current, count, &remainder[1], value);
        if (next != current) {
            select_preset(choice, menu.preset, voices[next], 0);
        }
    }
}

static int knob_input(int page, int event, int index, int value)
{
    if (page != OP1_ENG_T1 || (unsigned)index >= 4 ||
        (event != OP1_ENG_TURN && event != OP1_ENG_PUSH)) {
        return 0;
    }
    const unsigned slot = SYNTH_SLOT;
    if (index < 2) {
        if (!catalog.data || slot != active_slot || switching_slot != NO_SLOT || !selected()) return 1;
        if (event == OP1_ENG_PUSH && value) remainder[index] = 0;
        if (index == 0 && miku_blue_input(slot, event, value)) return 1;
        const Selection choice = active_selection();
        if (choice.slot == slot) {
            if (index == 0) {
                turn_preset(choice, value, catalog.preset_count);
            } else {
                choose_preset_voice(choice, event, value);
            }
        }
        return 1;
    }
    if (!controls_ready(slot)) return 1;
    if (event == OP1_ENG_TURN) {
        turn_continuous(index, value);
        return 1;
    }
    if (value) {
        return op1_engine_word_set(&ENGINE_miku.ext.voice, index, 0);
    }
    return 1;
}

const op1_engine_ext2_t ENGINE_miku = {
    .ext =
        {
            .voice =
                {
                    .note_on = note_on,
                    .render = render,
                    .note_off = note_off,
                    .press = {OP1_PRESS_NONE, OP1_PRESS_NONE, OP1_PRESS_NONE, OP1_PRESS_NONE},
                },
            .finished = finished,
        },
    .input = knob_input,
    .service = service,
};
