#ifndef MIKU_CATALOG140_H
#define MIKU_CATALOG140_H
#include <stdint.h>

typedef struct {
    const uint8_t *data;
    const uint8_t *preset_masks;
    uint32_t bytes, glyph_offset;
    uint16_t voices, modes, syllables, assets, preset_count;
} M140Catalog;

enum { M140_STORAGE_FIXED, M140_STORAGE_AUTO, M140_STORAGE_SHARED };
enum { M140_MAX_VOICES = 64, M140_MAX_VOICE_MODES = 64 };
enum { M140_PRESET_MAGIC = 8, M140_PRESET_HEADER = M140_PRESET_MAGIC + 2,
       M140_PRESET_VOICES = 8, M140_MAX_PRESETS = M140_PRESET_VOICES * M140_MAX_VOICE_MODES };

int m140_header(const uint8_t h[20], uint32_t file_bytes, uint32_t *dir_bytes);
int m140_parse(M140Catalog *out, const uint8_t *dir, uint32_t dir_bytes, uint32_t file_bytes);
uint32_t m140_preset_gap(const M140Catalog *c);
int m140_presets_header(const M140Catalog *c, const uint8_t header[M140_PRESET_HEADER], uint32_t gap, unsigned *count);
int m140_attach_presets(M140Catalog *c, uint8_t *dir, const uint8_t *masks, unsigned count);
int m140_infer_presets(M140Catalog *c);
int m140_supports_voice(const M140Catalog *c, unsigned preset, unsigned v);
unsigned m140_preset_voice(const M140Catalog *c, unsigned preset, unsigned preferred);
unsigned m140_local_mode(const M140Catalog *c, unsigned preset, unsigned v);
unsigned m140_mode_kind(const M140Catalog *c, unsigned v, unsigned m);
unsigned m140_display_labels(const M140Catalog *c, unsigned v, unsigned m,
                             char voice_name[16], char title[16], char heading[16]);
unsigned m140_step_count(const M140Catalog *c, unsigned v, unsigned m);
unsigned m140_step_syllable(const M140Catalog *c, unsigned v, unsigned m, unsigned step);
unsigned m140_step_lane(const M140Catalog *c, unsigned v, unsigned m, unsigned step);
typedef struct {
    uint32_t offset, stored_bytes, bytes, extents;
    unsigned storage, lanes, fixed_lane, low_key;
} M140AssetView;

int m140_asset_view(const M140Catalog *c, unsigned voice, unsigned mode, int octave, M140AssetView *out);
unsigned m140_mouth(const M140Catalog *c, unsigned syllable);
enum { M140_MAX_SPANS = 256 };
typedef struct { uint8_t row, left, right; } M140Span;
unsigned m140_copy_glyph(const M140Catalog *c, unsigned syllable, M140Span out[M140_MAX_SPANS]);
#endif
