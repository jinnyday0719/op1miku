#include "catalog140.h"
#include "live_bank.h"
#include <string.h>

#pragma GCC optimize ("Os")

enum { HEADER = 32, VOICE = 20, MODE = 28, SYLLABLE = 8, ASSET = 20, STEP = 4 };
static unsigned u16(const uint8_t *p)
{
    return p[0] | ((unsigned)p[1] << 8);
}

static uint32_t u32(const uint8_t *p)
{
    return u16(p) | ((uint32_t)u16(p + 2) << 16);
}

int m140_header(const uint8_t h[20], uint32_t file, uint32_t *size)
{
    if (file < 20 + HEADER || memcmp(h, "MIKUSCB4", 8) || memcmp(h + 8, "M140", 4)) {
        return 0;
    }
    uint32_t n = u32(h + 12);
    if (n < HEADER || n > 65536 || n > file - 20) {
        return 0;
    }
    *size = n;
    return 1;
}

static const uint8_t *voice(const M140Catalog *c, unsigned i)
{
    return c->data + HEADER + i * VOICE;
}

static const uint8_t *mode(const M140Catalog *c, unsigned i)
{
    return voice(c, c->voices) + i * MODE;
}

static const uint8_t *syllable(const M140Catalog *c, unsigned i)
{
    return mode(c, c->modes) + i * SYLLABLE;
}

static const uint8_t *asset(const M140Catalog *c, unsigned i)
{
    return syllable(c, c->syllables) + i * ASSET;
}

static const uint8_t *step(const M140Catalog *c, unsigned i)
{
    return asset(c, c->assets) + i * STEP;
}

static const uint8_t *selected(const M140Catalog *c, unsigned v, unsigned m)
{
    if (!c || v >= c->voices) {
        return 0;
    }
    const uint8_t *p = voice(c, v);
    return m < u16(p + 18) ? mode(c, u16(p + 16) + m) : 0;
}

static int label_ok(const uint8_t *p)
{
    for (unsigned i = 0; i < 16; i++) {
        if (!p[i]) {
            return i != 0;
        }
        if (p[i] < 32 || p[i] > 126) {
            return 0;
        }
    }
    return 0;
}

int m140_parse(M140Catalog *out, const uint8_t *p, uint32_t size, uint32_t file)
{
    if (!p || size < HEADER || size > 65536 || file < 20 + size || memcmp(p, "MIKUDIR1", 8) ||
        ~live_bank_crc32(UINT32_MAX, p + 12, size - 12) != u32(p + 8) || u32(p + 12) != 0x42b69017u || u16(p + 16) != 4) {
        return 0;
    }
    M140Catalog c = {.data = p, .bytes = size, .voices = u16(p + 18),
                     .modes = u16(p + 20), .syllables = u16(p + 22), .assets = u16(p + 24)};
    unsigned steps = u16(p + 26), headings = u32(p + 28);
    if (!c.voices || c.voices > M140_MAX_VOICES || !c.modes || !c.assets || !c.syllables ||
        !headings || headings > 256) {
        return 0;
    }
    c.glyph_offset = HEADER + c.voices * VOICE + c.modes * MODE + c.syllables * SYLLABLE +
                     c.assets * ASSET + steps * STEP + headings * 16;
    if (c.glyph_offset > size) {
        return 0;
    }
    for (unsigned i = 0; i < headings; ++i) {
        if (!label_ok(step(&c, steps) + i * 16)) {
            return 0;
        }
    }
    unsigned next = 0;
    for (unsigned i = 0; i < c.voices; i++) {
        const uint8_t *v = voice(&c, i);
        unsigned n = u16(v + 18);
        if (!label_ok(v) || u16(v + 16) != next || !n || n > M140_MAX_VOICE_MODES || next + n > c.modes) {
            return 0;
        }
        next += n;
    }
    if (next != c.modes) {
        return 0;
    }
    uint32_t end = 20 + size;
    for (unsigned i = 0; i < c.assets; i++) {
        const uint8_t *a = asset(&c, i);
        uint32_t start = u32(a), n = u32(a + 4);
        if (start < end || start > file || !n || n > file - start || u32(a + 12) < 36 ||
            u32(a + 16) > n / 8 || (!u32(a + 16) && n != u32(a + 12)) || a[8] > M140_STORAGE_SHARED ||
            !a[9] || a[9] > 32 || (!a[8] && a[9] != 1) || u16(a + 10) || (a[8] && (start & 2047))) {
            return 0;
        }
        end = start + n;
    }
    if (end != file) {
        return 0;
    }
    unsigned cursor = 0;
    for (unsigned i = 0; i < c.syllables; ++i) {
        const uint8_t *s = syllable(&c, i);
        const unsigned count = u16(s + 2);
        if (!s[0] || s[0] > 5 || s[1] || !count || count > M140_MAX_SPANS || u32(s + 4) != cursor ||
            count * sizeof(M140Span) > size - c.glyph_offset - cursor) {
            return 0;
        }
        const M140Span *spans = (const M140Span *)(p + c.glyph_offset + cursor);
        for (unsigned j = 0; j < count; ++j) {
            const M140Span span = spans[j];
            if (span.row >= 48 || span.left >= span.right || span.right > 240 ||
                (j && (span.row < spans[j - 1].row ||
                       (span.row == spans[j - 1].row && span.left < spans[j - 1].right)))) {
                return 0;
            }
        }
        cursor += count * sizeof(M140Span);
    }
    if (c.glyph_offset + cursor != size) {
        return 0;
    }
    unsigned next_step = 0;
    for (unsigned i = 0; i < c.modes; i++) {
        const uint8_t *m = mode(&c, i);
        unsigned kind = m[16], first = u16(m + 20), n = u16(m + 22), payload = u16(m + 18);
        if (!label_ok(m) || kind > 3 || m[17] >= headings || payload >= c.assets || !n || first != next_step ||
            first + n > steps || (kind == 0 && n != 24) || (kind == 1 && n != 1)) {
            return 0;
        }
        next_step += n;
        unsigned alternate = u16(m + 24);
        if ((m[26] != 53 && m[26] != 65) ||
            (alternate != 65535 && (m[26] != 53 || alternate >= c.assets))) return 0;
        for (unsigned variant = 0; variant < (alternate == 65535 ? 1u : 2u); ++variant) {
        const uint8_t *a = asset(&c, variant ? alternate : payload);
        if ((kind == 0 && a[8] != M140_STORAGE_FIXED) || (kind == 1 && a[8] == M140_STORAGE_AUTO) ||
            (kind >= 2 && a[8] == M140_STORAGE_FIXED)) {
            return 0;
        }
        for (unsigned j = first; j < first + n; j++) {
            const uint8_t *s = step(&c, j);
            if (u16(s) >= c.syllables || (variant && kind == 1 ? m[27] : s[2]) >= a[9] || s[3]) {
                return 0;
            }
        }
        }
    }
    if (next_step != steps) {
        return 0;
    }
    *out = c;
    return 1;
}

uint32_t m140_preset_gap(const M140Catalog *c)
{
    return u32(asset(c, 0)) - (20 + c->bytes);
}

int m140_presets_header(const M140Catalog *c, const uint8_t p[M140_PRESET_HEADER], uint32_t gap, unsigned *count_out)
{
    if (memcmp(p, "MIPSET01", M140_PRESET_MAGIC)) {
        return 0;
    }
    if (gap < M140_PRESET_HEADER) {
        return -1;
    }
    const unsigned count = u16(p + M140_PRESET_MAGIC);
    const uint32_t bytes = M140_PRESET_HEADER + count;
    if (c->voices > M140_PRESET_VOICES || !count || count > M140_MAX_PRESETS ||
        count > c->modes || bytes > gap) {
        return -1;
    }
    *count_out = count;
    return 1;
}

static int same_preset(const M140Catalog *c, const uint8_t *a, const uint8_t *b)
{
    const unsigned count = u16(a + 22);
    if (a[16] != b[16] || a[26] != b[26] || (u16(a+24) == 65535) != (u16(b+24) == 65535) || count != u16(b + 22) || strcmp((const char *)a, (const char *)b)) {
        return 0;
    }
    const uint8_t *headings = step(c, u16(c->data + 26));
    if (strcmp((const char *)(headings + a[17] * 16), (const char *)(headings + b[17] * 16))) {
        return 0;
    }
    const uint8_t *a_step = step(c, u16(a + 20));
    const uint8_t *b_step = step(c, u16(b + 20));
    for (unsigned i = 0; i < count; ++i) {
        if (u16(a_step + i * STEP) != u16(b_step + i * STEP)) {
            return 0;
        }
    }
    return 1;
}

int m140_attach_presets(M140Catalog *c, uint8_t *dir, const uint8_t *p, unsigned count)
{
    unsigned used[M140_PRESET_VOICES] = {0};
    const unsigned voice_limit = 1u << c->voices;
    for (unsigned i = 0; i < count; ++i) {
        const unsigned mask = p[i];
        if (!mask || mask >= voice_limit) {
            return 0;
        }
        const uint8_t *first = NULL;
        for (unsigned v = 0; v < c->voices; ++v) {
            if (!(mask & (1u << v))) {
                continue;
            }
            const uint8_t *m = selected(c, v, used[v]++);
            if (!m || (first && !same_preset(c, first, m))) {
                return 0;
            }
            if (!first) {
                first = m;
            }
        }
    }
    for (unsigned v = 0; v < c->voices; ++v) {
        if (used[v] != u16(voice(c, v) + 18)) {
            return 0;
        }
    }
    /* Every mode has at least one step, and each step's fourth byte is reserved. */
    uint8_t *masks = dir + (step(c, 0) - c->data) + 3;
    for (unsigned i = 0; i < count; ++i) {
        masks[i * STEP] = p[i];
    }
    c->preset_masks = masks;
    c->preset_count = count;
    return 1;
}

int m140_infer_presets(M140Catalog *c)
{
    const unsigned count = u16(voice(c, 0) + 18);
    for (unsigned v = 1; v < c->voices; ++v) {
        const uint8_t *vrow = voice(c, v);
        if (u16(vrow + 18) != count) return 0;
        for (unsigned i = 0; i < count; ++i) {
            if (!same_preset(c, mode(c, i), mode(c, u16(vrow + 16) + i))) return 0;
        }
    }
    c->preset_count = count;
    return 1;
}

int m140_supports_voice(const M140Catalog *c, unsigned preset, unsigned v)
{
    return !c->preset_masks || (c->preset_masks[preset * STEP] & (1u << v));
}

unsigned m140_preset_voice(const M140Catalog *c, unsigned preset, unsigned preferred)
{
    if (m140_supports_voice(c, preset, preferred)) return preferred;
    return __builtin_ctz((unsigned)c->preset_masks[preset * STEP]);
}

unsigned m140_local_mode(const M140Catalog *c, unsigned preset, unsigned v)
{
    if (!c->preset_masks) return preset;
    const unsigned bit = 1u << v;
    unsigned local = 0;
    for (unsigned i = 0; i < preset; ++i) {
        local += (c->preset_masks[i * STEP] & bit) != 0;
    }
    return local;
}

unsigned m140_mode_kind(const M140Catalog *c, unsigned v, unsigned m)
{
    const uint8_t *p = selected(c, v, m);
    return p ? p[16] : 0;
}

unsigned m140_display_labels(const M140Catalog *c, unsigned v, unsigned m,
                             char voice_name[16], char title[16], char heading[16])
{
    const uint8_t *vrow = voice(c, v);
    const uint8_t *row = mode(c, u16(vrow + 16) + m);
    memcpy(voice_name, vrow, 16);
    memcpy(title, row, 16);
    memcpy(heading, step(c, u16(c->data + 26)) + row[17] * 16, 16);
    return row[16];
}

unsigned m140_step_count(const M140Catalog *c, unsigned v, unsigned m)
{
    const uint8_t *p = selected(c, v, m);
    return p ? u16(p + 22) : 0;
}

static const uint8_t *selected_step(const M140Catalog *c, unsigned v, unsigned m, unsigned i)
{
    const uint8_t *p = selected(c, v, m);
    return p && i < u16(p + 22) ? step(c, u16(p + 20) + i) : 0;
}

unsigned m140_step_syllable(const M140Catalog *c, unsigned v, unsigned m, unsigned i)
{
    const uint8_t *p = selected_step(c, v, m, i);
    return p ? u16(p) : 0;
}

unsigned m140_step_lane(const M140Catalog *c, unsigned v, unsigned m, unsigned i)
{
    const uint8_t *p = selected_step(c, v, m, i);
    return p ? p[2] : 0;
}

int m140_asset_view(const M140Catalog *c, unsigned v, unsigned m, int octave, M140AssetView *out)
{
    const uint8_t *row = selected(c, v, m);
    if (!row || (octave != 0 && octave != 1)) return 0;
    unsigned index = u16(row + (octave ? 24 : 18));
    if (index >= c->assets) return 0;
    const uint8_t *a = asset(c, index);
    *out = (M140AssetView){u32(a), u32(a + 4), u32(a + 12), u32(a + 16),
                           a[8], a[9], octave ? row[27] : step(c, u16(row + 20))[2],
                           octave ? 65u : row[26]};
    return 1;
}

unsigned m140_mouth(const M140Catalog *c, unsigned i)
{
    return c && i < c->syllables ? syllable(c, i)[0] : 0;
}

unsigned m140_copy_glyph(const M140Catalog *c, unsigned i, M140Span out[M140_MAX_SPANS])
{
    if (!c || i >= c->syllables) {
        return 0;
    }
    const uint8_t *s = syllable(c, i);
    const unsigned count = u16(s + 2);
    memcpy(out, c->data + c->glyph_offset + u32(s + 4), count * sizeof *out);
    return count;
}
