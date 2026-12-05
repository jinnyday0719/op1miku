#ifndef MIKU_SCREEN_H
#define MIKU_SCREEN_H

#include "../bank/catalog140.h"
typedef struct {
    M140Span spans[M140_MAX_SPANS];
    unsigned catalog_revision, syllable_token, count;
} MikuGlyphCache;

typedef struct {
    char voice[16], mode[16], heading[16];
    unsigned note, mouth, attack, span_count, glyph_changed;
} MikuDisplay;
int miku_screen_selection(unsigned slot, MikuDisplay *display, MikuGlyphCache *glyph);
int miku_blue_input(unsigned slot, int event, int value);
void miku_leave_art_picker(void);

#endif
