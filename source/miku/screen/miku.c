#include "op1_feature.h"
#include "op1_plugin.h"
#include "seq/seq_text.h"
#include <stdint.h>
#include <string.h>
#include "miku.h"

enum { REST, WIDE, MOUTH_I, MOUTH_U, MOUTH_E, MOUTH_O, MOUTHS };
enum { JAWS = 17 };
enum { MAIN_PORTRAIT, CLASSIC_PORTRAIT, PORTRAIT_COUNT };
static volatile uint8_t slot_portrait[8];
static volatile unsigned portrait_picker_open;
static int32_t blue_encoder_remainder;
static void *jaw_set[2][JAWS], *lip_set[2][MOUTHS], **jaw, **lip;
static MikuGlyphCache lyric_glyph;
static void *classic_backdrop, *classic_front, *classic_hair, *main_eye_caps;


void miku_leave_art_picker(void)
{
    portrait_picker_open = 0;
    blue_encoder_remainder = 0;
}

int miku_blue_input(unsigned slot, int event, int value)
{
    if (event == OP1_ENG_PUSH) {
        if (value) {
            portrait_picker_open ^= 1u;
            blue_encoder_remainder = 0;
        }
        return 1;
    }
    if (!portrait_picker_open) {
        return 0;
    }
    if (op1_eng_detents(&blue_encoder_remainder, value) % 2) {
        slot_portrait[slot] ^= 1u;
    }
    return 1;
}

static unsigned jaw_q8;
enum { LID_POSES = 8 };
static void *lids[2][LID_POSES], *open_fold[2];
static unsigned blink_ms, blink_wait, blink_sequence;

static unsigned last_attack;
static unsigned shown_mouth, held_ms, previous_note, released_ms;
static int width_q8, height_q8;
static const uint8_t ink[] = {229, 241, 231, 255};
static const uint8_t blue[] = {95, 169, 255, 255};
static const uint8_t green[] = {78, 212, 143, 255};
static const uint8_t orange[] = {255, 151, 83, 255};
static const uint8_t teal[] = {77, 220, 191, 255};

enum { REQUIRED_LAYERS = 6 + 15 + JAWS + 2 * MOUTHS - 1 + 2 * LID_POSES };
static unsigned matched_layers;
static struct {
    uint8_t portrait, jaw, lip, lid;
} visible;

static void show_pose(void **nodes, unsigned count, unsigned next, uint8_t *current)
{
    if (*current == next) return;
    if (*current > count) {
        for (unsigned i = 0; i < count; ++i) {
            if (nodes[i]) op1_node_set_visible(nodes[i], i == next);
        }
    } else {
        if (*current < count && nodes[*current]) op1_node_set_visible(nodes[*current], 0);
        if (next < count && nodes[next]) op1_node_set_visible(nodes[next], 1);
    }
    *current = next;
}

static void *find_svg_node(void *screen, const char *name)
{
    void *document = screen ? *(void **)screen : NULL;
    void *(*lookup)(void *, const char *, int) = (void *)0x019eb8ac;
    return document ? lookup(document, name, 0) : NULL;
}

static void *bind_portrait_layer(void *screen, const char *name)
{
    void *node = find_svg_node(screen, name);
    if (node) ++matched_layers;
    return node;
}

static int open_portrait(void *screen)
{
    void **screen_fields = screen;
    void **screen_loader = screen_fields ? screen_fields[2] : NULL;
    if (!screen_loader || !screen_fields[0] || screen_loader[0] != screen_fields[0]) return 0;
    int fd = op1_file_open("/yaffs2/user/miku.svg", OP1_FILE_READ);
    if (fd < 0) return 0;
    if (op1_file_close(fd)) return 0;
    void *loader[2] = {NULL, "../../user/miku.svg"};
    void *(*load)(void *) = (void *)0x01a503d8;
    void *document = load(loader);
    if (!document || loader[0] != document) return 0;
    unsigned char *placeholder = screen_fields[0];
    screen_fields[0] = screen_loader[0] = document;
    unsigned char *vtable = *(unsigned char **)(placeholder + 0x54);
    void (*destroy)(void *, int) = *(void (**)(void *, int))(vtable + 0x0c);
    destroy(placeholder + *(int16_t *)(vtable + 8), 3);
    return 1;
}

static void *visible_glyph;

static void init_glyphs(void *screen)
{
    visible_glyph = NULL;
    lyric_glyph.syllable_token = lyric_glyph.count = 0;
    uint8_t *group = find_svg_node(screen, "lyrics");
    if (!group) return;
    void **first = *(void ***)(group + 0x44);
    void **end = *(void ***)(group + 0x48);
    for (; first != end; ++first) op1_node_set_visible(*first, 0);
}

static void select_glyph(void *screen, unsigned count)
{
    uint32_t key = 2166136261u;
    const uint8_t *data = (const void *)lyric_glyph.spans;
    for (unsigned i = 0; i < count * sizeof(*lyric_glyph.spans); ++i)
        key = (key ^ data[i]) * 16777619u;
    if (visible_glyph) op1_node_set_visible(visible_glyph, 0);
    visible_glyph = NULL;
    if (count) {
        char name[] = "k00000000";
        for (unsigned i = 8; i; --i) {
            name[i] = "0123456789abcdef"[key & 15];
            key >>= 4;
        }
        visible_glyph = find_svg_node(screen, name);
        if (visible_glyph) op1_node_set_visible(visible_glyph, 1);
    }
}

static void screen_init(void *screen)
{
    static const char *const jaw_ids[PORTRAIT_COUNT][JAWS] = {
        [MAIN_PORTRAIT] = {
            "jaw0", "jaw1", "jaw2", "jaw3",
            "jaw4", "jaw5", "jaw6", "jaw7",
            "jaw8", "jaw9", "jaw10", "jaw11",
            "jaw12", "jaw13", "jaw14", NULL,
            NULL,
        },
        [CLASSIC_PORTRAIT] = {
            "oldjaw0", "oldjaw1", "oldjaw2", "oldjaw3",
            "oldjaw4", "oldjaw5", "oldjaw6", "oldjaw7",
            "oldjaw8", "oldjaw9", "oldjaw10", "oldjaw11",
            "oldjaw12", "oldjaw13", "oldjaw14", "oldjaw15",
            "oldjaw16",
        },
    };
    static const char *const lip_ids[PORTRAIT_COUNT][MOUTHS] = {
        [MAIN_PORTRAIT] = {
            "liprest", "lipwide", "lipi", "lipu",
            "lipe", "lipo",
        },
        [CLASSIC_PORTRAIT] = {
            NULL, "oldlipwide", "oldlipi", "oldlipu",
            "oldlipe", "oldlipo",
        },
    };
    static const char *const blink_ids[PORTRAIT_COUNT][LID_POSES] = {
        [MAIN_PORTRAIT] = {
            "blink1", "blink2", "blink3", "blink4",
            "blink5", "blink6", "blink7", "blink8",
        },
        [CLASSIC_PORTRAIT] = {
            "oldblink1", "oldblink2", "oldblink3", "oldblink4",
            "oldblink5", "oldblink6", "oldblink7", "oldblink8",
        },
    };
    matched_layers = 0;
    if (!open_portrait(screen)) return;
    init_glyphs(screen);
    classic_backdrop = bind_portrait_layer(screen, "classic");
    classic_front = bind_portrait_layer(screen, "classicfront");
    classic_hair = bind_portrait_layer(screen, "classichair");
    main_eye_caps = bind_portrait_layer(screen, "caps");
    open_fold[MAIN_PORTRAIT] = bind_portrait_layer(screen, "folds");
    open_fold[CLASSIC_PORTRAIT] = bind_portrait_layer(screen, "oldfolds");
    blink_ms = blink_sequence = 0;
    blink_wait = 2320;
    for (unsigned art = 0; art < PORTRAIT_COUNT; ++art) {
        for (unsigned i = 0; i < JAWS; ++i) {
            if (jaw_ids[art][i]) {
                jaw_set[art][i] = bind_portrait_layer(screen, jaw_ids[art][i]);
            }
        }
        for (unsigned i = 0; i < MOUTHS; ++i) {
            if (lip_ids[art][i]) {
                lip_set[art][i] = bind_portrait_layer(screen, lip_ids[art][i]);
            }
        }
        for (unsigned i = 0; i < LID_POSES; ++i) {
            lids[art][i] = bind_portrait_layer(screen, blink_ids[art][i]);
        }
    }
    visible.portrait = PORTRAIT_COUNT;
}

static __attribute__((noinline)) void select_art(unsigned art)
{
    if (visible.portrait == art) {
        return;
    }
    visible.portrait = art;
    visible.jaw = visible.lip = visible.lid = UINT8_MAX;
    jaw = jaw_set[art];
    lip = lip_set[art];
    for (unsigned i = 0; i < JAWS; ++i) {
        void *other = jaw_set[art ^ 1][i];
        if (other) {
            op1_node_set_visible(other, 0);
        }
    }
    for (unsigned i = 0; i < MOUTHS; ++i) {
        void *other = lip_set[art ^ 1][i];
        if (other) {
            op1_node_set_visible(other, 0);
        }
    }
    if (classic_backdrop) {
        op1_node_set_visible(classic_backdrop, art == CLASSIC_PORTRAIT);
    }
    if (classic_front) {
        op1_node_set_visible(classic_front, art == CLASSIC_PORTRAIT);
    }
    if (main_eye_caps) {
        op1_node_set_visible(main_eye_caps, art == MAIN_PORTRAIT);
    }
    if (classic_hair) {
        op1_node_set_visible(classic_hair, art == CLASSIC_PORTRAIT);
    }
    unsigned other = art ^ 1;
    if (open_fold[other]) {
        op1_node_set_visible(open_fold[other], 0);
    }
    for (unsigned i = 0; i < LID_POSES; ++i) {
        if (lids[other][i]) {
            op1_node_set_visible(lids[other][i], 0);
        }
    }
    jaw_q8 = held_ms = previous_note = released_ms = 0;
    width_q8 = 64 * 256;
    height_q8 = 2 * 256;
    shown_mouth = art == CLASSIC_PORTRAIT ? WIDE : REST;
}

static void label(void *r, int x, int y, int scale, const char *s, const uint8_t *color)
{
    sq_text(r, OP1_Q10(x), OP1_Q10(y), scale, s, scale >= 1700 ? 2048 : 1024, color);
}

static unsigned elapsed;
static int wave(unsigned phase)
{
    static const int8_t sine[32] = {0,    25,   49,   71,   90,   106,  117, 125, 127, 125, 117,
                                    106,  90,   71,   49,   25,   0,    -25, -49, -71, -90, -106,
                                    -117, -125, -127, -125, -117, -106, -90, -71, -49, -25};
    unsigned i = phase >> 3 & 31, f = phase & 7;
    return (sine[i] * (int)(8 - f) + sine[(i + 1) & 31] * (int)f) / 8;
}

static __attribute__((noinline)) void sustain_classic_lip(unsigned shape)
{
    static const struct {
        int x10, y10, slope, gain_q8;
    } edge[MOUTHS] = {{963, 850, 460, 256}, {942, 796, 487, 256}, {953, 852, 293, 743},
                      {977, 864, 146, 630}, {966, 838, 483, 556}, {986, 847, 460, 488}};
    int amount = 0;
    if (held_ms > 180) {
        unsigned t = held_ms - 180;
        int ramp = t < 300 ? (int)t : 300;
        int breath = 127 - wave(192 + t * 256u / 1120u);
        int drift = 127 - wave(192 + t * 256u / 1730u);
        amount = (2 * breath + drift) * ramp / 1080;
    }

    amount = (amount * edge[shape].gain_q8 + 128) >> 8;
    int skew = (amount * edge[shape].slope + 512) / 1024;
    int offset = (amount * edge[shape].y10 - skew * edge[shape].x10) / 10;
    int32_t matrix[9] = {1024, skew, 0, 0, 1024 - amount, 0, 0, offset, 1024};
    if (lip[shape]) {
        op1_node_set_transform(lip[shape], matrix);
    }

    static const unsigned root_open[] = {0, 1024, 444, 476, 585, 712};
    static const unsigned scale_root[] = {0,   181, 256, 314, 362, 405, 443, 479, 512, 543,  572,
                                          600, 627, 653, 677, 701, 724, 746, 768, 789, 810,  830,
                                          849, 868, 887, 905, 923, 941, 958, 975, 991, 1008, 1024};
    unsigned scale = 1024 - amount, idx = scale >> 5, frac = scale & 31;
    unsigned root = scale_root[idx];
    if (frac) {
        root += ((scale_root[idx + 1] - root) * frac + 16) >> 5;
    }
    int goal = shape == WIDE ? 0 : (666 * (1024 - ((root_open[shape] * root + 512) >> 10)) + 512) >> 10;
    jaw_q8 = (unsigned)((int)jaw_q8 + (goal - (int)jaw_q8) * 42 / 100);
    unsigned pose = (jaw_q8 + 16) >> 5;
    if (pose >= JAWS) {
        pose = JAWS - 1;
    }
    show_pose(jaw, JAWS, pose, &visible.jaw);
}

static __attribute__((noinline)) void sustain_lip(unsigned shape, unsigned midi, unsigned dt)
{
    static const unsigned widths[MOUTHS] = {64, 78, 74, 40, 67, 44};
    static const unsigned heights[MOUTHS] = {2, 39, 14, 15, 26, 34};
    int w = (int)widths[shape] * 256;
    static const unsigned opening[MOUTHS] = {2, 35, 14, 14, 23, 30};
    int h = (int)opening[shape] * 256;
    if (!midi && released_ms >= 50) {
        w = widths[REST] * 256;
        h = heights[REST] * 256;
    } else if (held_ms > 160) {
        unsigned t = held_ms - 160;
        int ramp = t < 240 ? (int)t : 240;
        int breath = 2 * (127 - wave(192 + t * 256u / 1270u)) + 127 - wave(192 + t * 256u / 1810u);
        h -= (int)heights[shape] * (breath * ramp / 5350);
    }
    int weight = (int)(256 * dt / (dt + 45));
    int sx = 1024, sy = 1024;
    if (shape == REST) {
        width_q8 = w;
        height_q8 = h;
    } else {
        width_q8 += (w - width_q8) * weight / 256;
        height_q8 += (h - height_q8) * weight / 256;
        sx = width_q8 * 4 / (int)widths[shape];
        sy = height_q8 * 4 / (int)heights[shape];
    }

    int skew = (sx - sy) * 105 / 1024;
    int32_t matrix[9] = {
        sx, skew, 0, 0, sy, 0, (1024 - sx) * 1052 / 10, ((1024 - sy) * 1065 - skew * 1052) / 10, 1024};
    if (lip[shape]) {
        op1_node_set_transform(lip[shape], matrix);
    }
    int goal = (height_q8 - 2 * 256) * 16 / 37;
    if (goal < 0) {
        goal = 0;
    }
    jaw_q8 = (unsigned)((int)jaw_q8 + (goal - (int)jaw_q8) * weight / 256);
    unsigned pose = (jaw_q8 + 128) >> 8;
    if (pose >= JAWS) {
        pose = JAWS - 1;
    }
    show_pose(jaw, JAWS, pose, &visible.jaw);
}

static void update_eyelids(unsigned dt)
{
    static const unsigned intervals[] = {3940, 3120, 5340, 4290, 3610, 4850, 3220};
    blink_ms += dt;
    unsigned stage = 0;
    if (blink_ms >= blink_wait) {
        unsigned t = blink_ms - blink_wait;

        if (t < 128) {
            stage = 1 + t / 16;
        } else if (t < 159) {
            stage = LID_POSES;
        } else if (t < 306) {
            stage = 7 - (t - 159) / 21;
        } else {
            blink_ms = t - 306;
            blink_wait = intervals[blink_sequence];
            blink_sequence = (blink_sequence + 1) % 7;
        }
    }
    unsigned pose = stage ? stage - 1 : LID_POSES;
    if (visible.lid == pose) return;
    if (open_fold[visible.portrait]) {
        op1_node_set_visible(open_fold[visible.portrait], stage == 0);
    }
    show_pose(lids[visible.portrait], LID_POSES, pose, &visible.lid);
}

static void stroke(void *r, int x, int y, int xx, int yy, int width, const uint8_t *color)
{
    op1_pt a = {x * 256, y * 256}, b = {xx * 256, yy * 256};
    op1_raster_line(r, &a, &b, width, color);
}

static int trajectory(int u, int bend)
{
    return 57 * 4 + u * 3 / 4 - u * u / 220 - bend * u / 24576;
}

static void draw_song(void *r, int held, int depth, int bend)
{
    static const uint8_t thread[] = {79, 132, 144, 255};
    static const uint8_t echo[] = {155, 153, 191, 255};
    const int left = 181 * 4;
    enum { SEGMENTS = 16, STRIDE = 8 };
    int16_t echo_y[SEGMENTS + 1];
    int x = left, y = trajectory(0, bend);
    echo_y[0] = y + 5;
    for (int i = 1; i <= SEGMENTS; ++i) {
        int u = i * STRIDE;
        int center = trajectory(u, bend);
        int drift = held && depth ? wave(3 * u - elapsed / 2) * depth / 32768 : 0;
        int aperture = drift * u / 420;
        int next_x = left + u * 4;
        stroke(r, x, y, next_x, center + aperture, 1024, thread);
        x = next_x;
        y = center + aperture;
        echo_y[i] = center + 5 + u / 13 - aperture;
    }
    for (int i = 0; i < SEGMENTS; ++i) {
        x = left + i * STRIDE * 4;
        stroke(r, x, echo_y[i], x + STRIDE * 4, echo_y[i + 1], 1024, echo);
    }
    if (!held) {
        return;
    }
    for (unsigned i = 0; i < 2; ++i) {
        int u = (int)((elapsed / 10 + 60 * i) % 116) + 8;
        int x = left + 4 * u, y = trajectory(u, bend) - 12;

        stroke(r, x - 8, y + 3, x + 4, y - 2, 3500, orange);
        stroke(r, x + 5, y - 2, x + 5, y - 31, 1280, orange);
        stroke(r, x + 5, y - 31, x + 18, y - 22, 1280, orange);
    }
}

static void draw_bank_glyph(void *r, unsigned count)
{
    const int width = op1_dev_scale();
    for (unsigned i = 0; i < count; ++i) {
        const M140Span span = lyric_glyph.spans[i];
        const int y = (16 + span.row) * 4 + 2;
        stroke(r, 800 + span.left, y, 800 + span.right, y, width, ink);
    }
}

static void screen_update(void *screen, int dt)
{
    if (matched_layers != REQUIRED_LAYERS) {
        void *r = op1_raster();
        char state[] = "ART 00/00";
        state[7] = '0' + REQUIRED_LAYERS / 10;
        state[8] = '0' + REQUIRED_LAYERS % 10;
        state[4] = '0' + matched_layers / 10;
        state[5] = '0' + matched_layers % 10;
        label(r, 186, 120, 1150, state, orange);
        return;
    }
    static const char *const pitches[] = {"C", "C#", "D", "D#", "E", "F", "F#", "G", "G#", "A", "A#", "B"};
    int slot = OP1_SCREEN_SLOT & 7;
    unsigned picking = portrait_picker_open;
    select_art(slot_portrait[slot]);
    MikuDisplay display = {.note = 0};
    int valid = miku_screen_selection(slot, &display, &lyric_glyph);
    const unsigned midi = display.note;
    const unsigned mouth = display.mouth;
    const char *voice = display.voice, *mode = display.mode;
    if (midi && display.attack != last_attack) {
        previous_note = 0;
        last_attack = display.attack;
    }
    unsigned pc = midi % 12;
    unsigned step = dt > 0 && dt < 150 ? (unsigned)dt : 33;
    unsigned idle_delay = visible.portrait == CLASSIC_PORTRAIT ? 100 : 170;
    if (!valid) {
        shown_mouth = visible.portrait == CLASSIC_PORTRAIT ? WIDE : REST;
        released_ms = idle_delay;
    } else if (midi) {
        shown_mouth = mouth;
        released_ms = 0;
    } else if (released_ms < idle_delay) {

        released_ms += step;
        if (released_ms >= idle_delay) {
            shown_mouth = visible.portrait == CLASSIC_PORTRAIT ? WIDE : REST;
        }
    }
    if (!midi || midi != previous_note) {
        held_ms = 0;
    } else {
        held_ms = (held_ms > 300000 ? 2000 : held_ms) + step;
    }
    previous_note = midi;
    if (visible.portrait == CLASSIC_PORTRAIT) {
        sustain_classic_lip(shown_mouth);
    } else {
        sustain_lip(shown_mouth, midi, step);
    }
    show_pose(lip, MOUTHS, shown_mouth, &visible.lip);

    update_eyelids(step);
    if (display.glyph_changed) select_glyph(screen, display.span_count);
    op1_screen_draw_cached(screen, dt, classic_backdrop);
    void *r = op1_raster();
    int16_t live[4];
    op1_synth_knobs_live(slot, live);
    if (midi) {
        elapsed = (elapsed + step) % 74240;
    } else {
        elapsed = 0;
    }
    draw_song(r, midi != 0, live[2] > 0 ? live[2] : 0, live[3] > 0 ? live[3] / 2 : 0);

    const char *heading = picking ? (visible.portrait == MAIN_PORTRAIT ? "ART:1/2" : "ART:2/2") : display.heading;
    label(r, 205, 10, 1100, heading, blue);
    if (!display.span_count && mode[0]) {
        int length = 0;
        while (mode[length]) ++length;
        const int scale = length <= 7 ? 2400 : 2400 * 7 / length;
        label(r, 205, 24, scale, mode, ink);
    } else if (display.span_count && !visible_glyph) {
        draw_bank_glyph(r, display.span_count);
    }
    if (midi) {
        char note[5], *p = note;
        for (const char *c = pitches[pc]; *c; ++c) {
            *p++ = *c;
        }
        *p++ = '0' + midi / 12 - 1;
        *p = 0;
        label(r, 275, 26, 1490, note, orange);
    }
    label(r, 205, 104, 1100, "VOICE", green);
    unsigned length = 0;
    while (voice[length]) {
        ++length;
    }
    int voice_scale = length > 9 ? 1900 * 9 / (int)length : 1900;
    label(r, 205, 118, voice_scale, voice, teal);
}

const op1_screen_t SCREEN_miku = {screen_init, screen_update};
