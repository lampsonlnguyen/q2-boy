// SPDX-License-Identifier: GPL-2.0-or-later
// Cartridges and the cartridge insert (slot.h), ported from q2-n64's Q2Frontend.cpp.
#include "slot.h"

#include "q2_lang.h"
#include "platform.h"

#include <ctype.h>
#include <dlfcn.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* One scene per system, and the Famicom's (fc) and Super Famicom's (sfc) for NES and SNES games
 * from Japan. */
enum { SCENE_FC = SYSTEM_COUNT, SCENE_SFC, SCENE_COUNT };
static const char *const names[SCENE_COUNT] = {"gb", "gbc", "gba", "nes", "snes", "fc", "sfc"};

/* A scene's file is found at start and read only when a game of its system is shown: its
 * cartridge (small) stays read; the console's pictures (480 KB each) only while an insert plays. */
typedef struct {
    bool found, ok, failed;           /* a file; its cartridge read; it could not be read */
    char path[1024];
    uint32_t *plate, *cart;
    int cw, ch, lx, ly, lw, lh;
    int seat_x, seat_y, slot_y, hover_y, led_x, led_y, led_w, led_h;
    int scr_x, scr_y, scr_w, scr_h;   /* a handheld's screen, lit with the game once it's in; or 0 */
    uint32_t *door;                   /* the console opened for the cartridge (the NES's door up), or NULL */
    uint32_t *rear;                   /* the cartridge's back (cw x ch): it turns round before going in */
    int bay_x0, bay_y0, bay_x1, bay_y1;   /* a front loader's bay: it goes in lying down; or 0 */
} Scene;

static Scene scenes[SCENE_COUNT];
static SlotHost host;

static inline int clampi(int v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : v; }
static inline float clampf(float v, float lo, float hi) { return v < lo ? lo : v > hi ? hi : v; }

static inline uint32_t mix(uint32_t a, uint32_t b, unsigned w) { /* w 0..256: b's weight */
    if (w >= 256) return b & 0xffffff;
    uint32_t rb = ((a & 0xff00ff) * (256 - w) + (b & 0xff00ff) * w) >> 8;
    uint32_t g = ((a & 0x00ff00) * (256 - w) + (b & 0x00ff00) * w) >> 8;
    return (rb & 0xff00ff) | (g & 0x00ff00);
}

/* ---- the scene files (zlib, opened at run time: the player links no zlib) -------------------- */
typedef int (*Uncompress)(unsigned char *, unsigned long *, const unsigned char *, unsigned long);
static Uncompress uncompress_fn(void) {
    static bool tried;
    static Uncompress fn;
    if (!tried) {
        tried = true;
        void *lib = dlopen("libz.so.1", RTLD_NOW | RTLD_LOCAL);
        if (lib) fn = (Uncompress)dlsym(lib, "uncompress");
        if (!fn) fprintf(stderr, "slot: no zlib (libz.so.1): plain covers\n");
    }
    return fn;
}

typedef struct { const unsigned char *d; size_t n, at; } Reader;
static unsigned u16(Reader *r) {
    unsigned v = r->at + 2 <= r->n ? r->d[r->at] | r->d[r->at + 1] << 8 : 0;
    r->at += 2;
    return v;
}
static unsigned u32(Reader *r) { unsigned lo = u16(r); return lo | u16(r) << 16; }
/* A picture, or with out NULL only stepped over. Inflated straight into the picture and turned
 * from RGBA bytes to ARGB words where it lies: no second buffer. */
static bool unpack(Reader *r, unsigned w, unsigned h, uint32_t **out) {
    unsigned size = u32(r);
    /* No sums that can wrap round: size_t is 32 bits on the Q2. */
    if (r->at > r->n || size > r->n - r->at || !w || !h || w > 1024 || h > 1024) return false;
    if (out) {
        Uncompress fn = uncompress_fn();
        unsigned long len = (unsigned long)w * h * 4, got = len;
        uint32_t *px = fn ? malloc(len) : NULL;
        if (!px || fn((unsigned char *)px, &got, r->d + r->at, size) != 0 || got != len) {
            free(px);
            return false;
        }
        const unsigned char *b = (const unsigned char *)px;
        for (size_t i = 0; i < (size_t)w * h; ++i, b += 4)
            px[i] = (uint32_t)b[3] << 24 | b[0] << 16 | b[1] << 8 | b[2];
        *out = px;
    }
    r->at += size;
    return true;
}

/* Reads the scene's cartridge and numbers (once), and with console its pictures too. */
static bool load_scene(Scene *s, bool console) {
    if (!s->found || s->failed) return false;
    if (s->ok && (!console || s->plate)) return true;
    FILE *f = fopen(s->path, "rb");
    if (!f) { s->failed = true; return false; }
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    unsigned char *d = n > 8 && n < 16 * 1024 * 1024 ? malloc(n) : NULL;
    bool ok = d && fread(d, 1, n, f) == (size_t)n;
    fclose(f);
    bool first = !s->ok;
    uint32_t *plate = NULL, *door = NULL, *cart = NULL, *rear = NULL;
    Reader r = {d, (size_t)n, 4};
    ok = ok && !memcmp(d, "Q2S2", 4) && u16(&r) == WIDTH && u16(&r) == HEIGHT &&
         unpack(&r, WIDTH, HEIGHT, console ? &plate : NULL);
    int cw = ok ? (int)u16(&r) : 0, ch = ok ? (int)u16(&r) : 0;
    ok = ok && unpack(&r, cw, ch, first ? &cart : NULL);
    Scene t = *s;
    if (ok) {
        t.cw = cw, t.ch = ch;
        t.lx = u16(&r), t.ly = u16(&r), t.lw = u16(&r), t.lh = u16(&r);
        t.seat_x = (int16_t)u16(&r), t.seat_y = (int16_t)u16(&r), t.slot_y = u16(&r), t.hover_y = u16(&r);
        t.led_x = u16(&r), t.led_y = u16(&r), t.led_w = u16(&r), t.led_h = u16(&r);
        /* Extras, by flag: 1, the screen's box; 2, the console opened; 4, the cartridge's back; 8, a bay. */
        uint32_t extras = u32(&r);
        if (extras & 1) t.scr_x = u16(&r), t.scr_y = u16(&r), t.scr_w = u16(&r), t.scr_h = u16(&r);
        if (t.scr_w > WIDTH || t.scr_h > HEIGHT) ok = false;
        if (ok && (extras & 2) && !unpack(&r, WIDTH, HEIGHT, console ? &door : NULL)) ok = false;
        if (ok && (extras & 4) && !unpack(&r, cw, ch, first ? &rear : NULL)) ok = false;
        if (ok && (extras & 8)) t.bay_x0 = u16(&r), t.bay_y0 = u16(&r), t.bay_x1 = u16(&r), t.bay_y1 = u16(&r);
        ok = ok && r.at <= r.n && t.led_w <= WIDTH && t.led_h <= HEIGHT &&
             t.lw && t.lh && t.lw <= WIDTH && t.lh <= HEIGHT && t.lx + t.lw <= t.cw && t.ly + t.lh <= t.ch;
    }
    free(d);
    if (!ok) {
        free(plate); free(door); free(cart); free(rear);
        if (first) s->failed = true;   /* a bad file: plain covers for its games */
        fprintf(stderr, "slot: could not read %s\n", s->path);
        return false;
    }
    if (first) {
        t.cart = cart, t.rear = rear, t.ok = true;
        *s = t;
        fprintf(stderr, "slot: %s\n", s->path);
    }
    if (console) s->plate = plate, s->door = door;
    return true;
}

/* The console's pictures, let go once an insert is over. */
static void drop_console(Scene *s) {
    free(s->plate);
    free(s->door);
    s->plate = s->door = NULL;
}

void slot_keep(enum CartridgeSystem system) {
    int japan = system == SYSTEM_NES ? SCENE_FC : system == SYSTEM_SNES ? SCENE_SFC : -1;
    for (int i = 0; i < SCENE_COUNT; ++i) {
        Scene *s = &scenes[i];
        if (i == (int)system || i == japan || !s->ok) continue;
        drop_console(s);
        free(s->cart);
        free(s->rear);
        s->cart = s->rear = NULL;
        s->ok = false;   /* read again if one of its games is shown */
    }
}

void slot_open(const char *app_dir, const char *data_dir, const SlotHost *h) {
    host = *h;
    if (getenv("Q2BOY_PLAINCOVERS")) return;
    for (int sys = 0; sys < SCENE_COUNT; ++sys) {
        const char *dirs[] = {data_dir, app_dir};
        for (int i = 0; i < 2 && !scenes[sys].found; ++i) {
            Scene *s = &scenes[sys];
            if (!dirs[i] || snprintf(s->path, sizeof s->path, "%s/slot-%s.q2s", dirs[i], names[sys]) >= (int)sizeof s->path)
                continue;
            s->found = access(s->path, R_OK) == 0;
        }
    }
}

/* A Japanese release by its file name's region tag: "(Japan)", "(J)", "(JP)", "[J]"... */
static bool from_japan(const char *name) {
    static const char *const tags[] = {"(japan", "(j)", "(jp)", "(jpn)", "[j]", "(j,", ", j)", "famicom"};
    char low[256];
    size_t n = 0;
    for (; name[n] && n < sizeof low - 1; ++n) low[n] = (char)tolower((unsigned char)name[n]);
    low[n] = 0;
    for (size_t i = 0; i < sizeof tags / sizeof *tags; ++i)
        if (strstr(low, tags[i])) return true;
    return false;
}

/* The scene a game goes into: the Famicom (Super Famicom) for a Japanese NES (SNES) game when
 * there is one, and for any of them when the NES (SNES) has none; else its system's. */
static bool usable(const Scene *s) { return s->found && !s->failed; }
static Scene *pick_scene(enum CartridgeSystem system, const char *name) {
    if (system >= SYSTEM_COUNT) return NULL;
    int japan = system == SYSTEM_NES ? SCENE_FC : system == SYSTEM_SNES ? SCENE_SFC : -1;
    if (japan >= 0 && usable(&scenes[japan]) && (!usable(&scenes[system]) || (name && from_japan(name))))
        return &scenes[japan];
    return usable(&scenes[system]) ? &scenes[system] : NULL;
}
/* The scene a game goes into, its cartridge read; a scene that can't be read gives way to the
 * next choice (or none). */
static Scene *scene_for(enum CartridgeSystem system, const char *name) {
    Scene *s;
    while ((s = pick_scene(system, name)) && !load_scene(s, false)) {}
    return s;
}

bool slot_ready(enum CartridgeSystem system) { return pick_scene(system, NULL) != NULL; }

/* ---- pictures ------------------------------------------------------------------------------- */
/* A picture sampled bilinearly at (u, v) in its own pixels; alpha in the top byte. */
static uint32_t sample(const uint32_t *px, int w, int h, float u, float v) {
    u = clampf(u - 0.5f, 0, w - 1.001f);
    v = clampf(v - 0.5f, 0, h - 1.001f);
    int x = (int)u, y = (int)v, x1 = x + 1 < w ? x + 1 : w - 1, y1 = y + 1 < h ? y + 1 : h - 1;
    unsigned fx = (unsigned)((u - x) * 256), fy = (unsigned)((v - y) * 256);
#define LERP(a, b, f) ((((((a) >> 8 & 0xff00ff) * (256 - (f)) + ((b) >> 8 & 0xff00ff) * (f)) >> 8) & 0xff00ff) << 8 | \
                       (((((a) & 0xff00ff) * (256 - (f)) + ((b) & 0xff00ff) * (f)) >> 8) & 0xff00ff))
    uint32_t top = LERP(px[y * w + x], px[y * w + x1], fx), bot = LERP(px[y1 * w + x], px[y1 * w + x1], fx);
    return LERP(top, bot, fy);
#undef LERP
}

/* px drawn into the canvas over (x, y, dw, dh), faded by alpha (0..256). */
static void blit(uint32_t *canvas, const uint32_t *px, int w, int h, float x, float y, float dw, float dh,
                 unsigned alpha) {
    if (dw < 1 || dh < 1 || !alpha) return;
    int x0 = clampi((int)floorf(x), 0, WIDTH), x1 = clampi((int)ceilf(x + dw), 0, WIDTH);
    int y0 = clampi((int)floorf(y), 0, HEIGHT), y1 = clampi((int)ceilf(y + dh), 0, HEIGHT);
    bool exact = fabsf(dw - w) < 0.01f && fabsf(dh - h) < 0.01f;
    for (int yy = y0; yy < y1; ++yy) {
        float v = (yy + 0.5f - y) * h / dh;
        if (v < 0 || v >= h) continue;
        uint32_t *row = canvas + yy * WIDTH;
        for (int xx = x0; xx < x1; ++xx) {
            float u = (xx + 0.5f - x) * w / dw;
            if (u < 0 || u >= w) continue;
            uint32_t c = exact ? px[(int)v * w + (int)u] : sample(px, w, h, u, v);
            unsigned a = (((c >> 24) + (c >> 31)) * alpha) >> 8;
            if (a) row[xx] = 0xff000000u | mix(row[xx], c, a);
        }
    }
}

static void fill(uint32_t *canvas, int x, int y, int w, int h, uint32_t c, unsigned alpha) {
    for (int yy = clampi(y, 0, HEIGHT); yy < clampi(y + h, 0, HEIGHT); ++yy)
        for (int xx = clampi(x, 0, WIDTH); xx < clampi(x + w, 0, WIDTH); ++xx)
            canvas[yy * WIDTH + xx] = 0xff000000u | mix(canvas[yy * WIDTH + xx], c, alpha);
}
static void fill_round(uint32_t *canvas, int x, int y, int w, int h, int r, uint32_t c, unsigned alpha) {
    if (r > w / 2) r = w / 2;
    if (r > h / 2) r = h / 2;
    for (int yy = 0; yy < h; ++yy) {
        int dy = yy < r ? r - yy : yy >= h - r ? yy - (h - r - 1) : 0;
        int inset = dy ? r - (int)sqrtf((float)(r * r - dy * dy)) : 0;
        fill(canvas, x + inset, y + yy, w - 2 * inset, 1, c, alpha);
    }
}

/* ---- labels and cartridges ------------------------------------------------------------------ */
static void stem_of(const char *name, char *out, size_t n) {
    snprintf(out, n, "%s", name);
    char *dot = strrchr(out, '.');
    if (dot && dot != out) *dot = 0;
}

/* The label: the cover filling it (cropped towards the top, where box art carries its title),
 * or for a game without one a dark label with its name. */
static void make_label(uint32_t *label, int lw, int lh, const uint32_t *px, unsigned w, unsigned h, bool art,
                       const char *title) {
    if (art && w && h) {
        float scale = fmaxf((float)lw / w, (float)lh / h);
        float ox = (w - lw / scale) * 0.5f, oy = (h - lh / scale) * 0.2f;
        for (int y = 0; y < lh; ++y)
            for (int x = 0; x < lw; ++x) {
                uint32_t c = sample(px, (int)w, (int)h, ox + (x + 0.5f) / scale, oy + (y + 0.5f) / scale);
                label[y * lw + x] = 0xff000000u | mix(0xffffff, c, (c >> 24) + (c >> 31));
            }
    } else {
        uint32_t *scratch = calloc((size_t)WIDTH * HEIGHT, 4);
        if (!scratch) return;
        /* A small label (a Game Boy's, a GBA's) is drawn at twice its size and scaled down, so a name fits
         * in smaller type than the font's smallest. */
        const int k = lw < 96 && lh < 70 ? 2 : 1, vw = lw * k, vh = lh * k;
        int band = vh * 3 / 10 < 26 ? vh * 3 / 10 : 26;
        for (int y = 0; y < vh; ++y)
            fill(scratch, 0, y, vw, 1, mix(0x2f4470, 0x16203a, y * 256 / vh), 256);
        if (host.text) {
            char line[128];
            snprintf(line, sizeof line, "%s", title);
            /* one line, or two broken at a space, each cut to fit */
            char second[128] = "";
            if (host.text_width(line, 16) > vw - 8) {
                char *sp = NULL;
                for (char *p = line; *p; ++p) {
                    char keep = *p;
                    *p = 0;
                    bool fits = host.text_width(line, 16) <= vw - 8;
                    *p = keep;
                    if (!fits) break;
                    if (*p == ' ') sp = p;
                }
                if (sp) { snprintf(second, sizeof second, "%s", sp + 1); *sp = 0; }
            }
            for (char *t = line; host.text_width(t, 16) > vw - 8 && *t;) t[strlen(t) - 1] = 0;
            for (char *t = second; host.text_width(t, 16) > vw - 8 && *t;) t[strlen(t) - 1] = 0;
            /* The "GAME" band goes when a short label needs both lines for the name. */
            int lines = *second ? 2 : 1, block = lines * 17 + (lines - 1) * 2;
            if (band + 2 + block + 4 > vh) band = 0;
            if (band) {
                fill(scratch, 0, band, vw, 2, 0xe6b422, 256);
                const char *tag = "GAME";
                host.text(scratch, (vw - host.text_width(tag, 16)) / 2, band / 2 - 8, tag, 0xffe6b422, 16);
            }
            int top = band ? band + 2 : 0;
            int y = top + (vh - top - block) / 2 - 2;
            host.text(scratch, (vw - host.text_width(line, 16)) / 2, y, line, 0xfff0f0f3, 16);
            if (*second) host.text(scratch, (vw - host.text_width(second, 16)) / 2, y + 19, second, 0xfff0f0f3, 16);
        }
        /* Back to the label's size, k x k pixels to one. */
        for (int y = 0; y < lh; ++y)
            for (int x = 0; x < lw; ++x) {
                unsigned r = 0, g = 0, b = 0;
                for (int j = 0; j < k; ++j)
                    for (int i = 0; i < k; ++i) {
                        uint32_t c = scratch[(y * k + j) * WIDTH + x * k + i];
                        r += c >> 16 & 255, g += c >> 8 & 255, b += c & 255;
                    }
                label[y * lw + x] = (r / (k * k)) << 16 | (g / (k * k)) << 8 | b / (k * k);
            }
        free(scratch);
        for (int i = 0; i < lw * lh; ++i) label[i] |= 0xff000000u;
    }
    int gloss = lh * 3 / 10;
    for (int y = 0; y < gloss; ++y)
        for (int x = 0; x < lw; ++x)
            label[y * lw + x] = 0xff000000u | mix(label[y * lw + x], 0xffffff, 22 - y * 22 / gloss);
}

/* The scene's cartridge with a label pasted in: round top corners, shaded as lit from above. */
static uint32_t *make_cart(const Scene *s, const uint32_t *label) {
    uint32_t *cart = malloc((size_t)s->cw * s->ch * 4);
    if (!cart) return NULL;
    memcpy(cart, s->cart, (size_t)s->cw * s->ch * 4);
    for (int y = 0; y < s->lh; ++y)
        for (int x = 0; x < s->lw; ++x) {
            const int r = 3, cx = x < r ? r - x : x >= s->lw - r ? x - (s->lw - 1 - r) : 0, cy = y < r ? r - y : 0;
            if (cx && cy && cx * cx + cy * cy > r * r) continue;
            uint32_t *p = &cart[(s->ly + y) * s->cw + s->lx + x];
            if ((*p >> 24) < 200) continue;
            *p = 0xff000000u | mix(label[y * s->lw + x], 0x000000, 20 + y * 30 / s->lh);
        }
    return cart;
}

#define COVER_FIT_W 140
#define COVER_FIT_H 116
void slot_dress(enum CartridgeSystem system, const uint32_t *art, unsigned w, unsigned h, bool has_art,
                const char *name, uint32_t *out, unsigned *ow, unsigned *oh) {
    *ow = *oh = 0;
    const Scene *s = scene_for(system, name);
    if (!s) return;
    char title[256];
    stem_of(name, title, sizeof title);
    uint32_t *label = calloc((size_t)s->lw * s->lh, 4);
    if (!label) return;
    make_label(label, s->lw, s->lh, art, w, h, has_art, title);
    uint32_t *cart = make_cart(s, label);
    free(label);
    if (!cart) return;
    /* A landscape cartridge kept to the box a portrait cover's art fills, so its foot clears
     * the game's name under Cover Flow. */
    float fit = fminf(COVER_FIT_W / (float)s->cw, COVER_FIT_H / (float)s->ch);
    int dw = (int)lroundf(s->cw * fit), dh = (int)lroundf(s->ch * fit);
    for (int y = 0; y < dh; ++y)
        for (int x = 0; x < dw; ++x)
            out[y * dw + x] = sample(cart, s->cw, s->ch, (x + 0.5f) * s->cw / dw, (y + 0.5f) * s->ch / dh);
    free(cart);
    *ow = (unsigned)dw;
    *oh = (unsigned)dh;
}

/* ---- the insert ----------------------------------------------------------------------------- */
/* The Q2 Pod theme, as it hands a card game its pop-up's look (Q2_POPUP, q2-pod patch/games.c
 * popup_env): "<style> <box> <frame> <title> <text> <pick> <pick_text>". The box is its
 * background (Light Mode's paper), pick its accent. Without it, dark. */
typedef struct { uint32_t box, title, text, pick; bool light; } Theme;
static Theme read_theme(void) {
    Theme t = {0x1b1c20, 0xf0f0f3, 0x9a9ca6, 0x8a8f99, false};
    const char *env = getenv("Q2_POPUP");
    char style[16];
    unsigned c[6];
    if (env && sscanf(env, "%15s %x %x %x %x %x %x", style, &c[0], &c[1], &c[2], &c[3], &c[4], &c[5]) == 7) {
        t.box = c[0] & 0xffffff, t.title = c[2] & 0xffffff, t.text = c[3] & 0xffffff, t.pick = c[4] & 0xffffff;
        unsigned lum = ((t.box >> 16 & 255) * 3 + (t.box >> 8 & 255) * 6 + (t.box & 255)) / 10;
        t.light = lum > 128;
    }
    return t;
}

/* The backdrop: the theme's background, a touch lighter at the top, and a pool of its accent's
 * light behind the console. */
static void backdrop(uint32_t *out, const Theme *t) {
    uint32_t top = mix(t->box, t->light ? 0x000000 : 0xffffff, t->light ? 10 : 12);
    uint32_t glow = t->light ? mix(t->box, t->pick, 60) : mix(mix(t->box, 0xffffff, 60), t->pick, 120);
    float strength = t->light ? 0.45f : 0.6f;
    for (int y = 0; y < HEIGHT; ++y) {
        uint32_t base = mix(top, t->box, y * 256 / HEIGHT);
        for (int x = 0; x < WIDTH; ++x) {
            float dx = (x - WIDTH / 2) / 215.0f, dy = (y - 212) / 150.0f, r2 = dx * dx + dy * dy;
            float k = r2 >= 1 ? 0 : (1 - r2) * (1 - r2) * strength;
            out[y * WIDTH + x] = 0xff000000u | mix(base, glow, (unsigned)(k * 256));
        }
    }
}

/* The clunk of a cartridge going home, at 22,050 Hz: a falling low thump, the connector's click
 * and, a moment later, the slot closing on it. */
static int16_t *clunk(unsigned *frames) {
    const unsigned rate = 22050, n = rate * 22 / 100;
    int16_t *out = malloc(n * 4);
    if (!out) return NULL;
    uint32_t noise = 0x1234567u;
    float hp = 0, prev = 0, phase = 0;
    for (unsigned i = 0; i < n; ++i) {
        float t = (float)i / rate;
        phase += 2.0f * 3.14159265f * (150.0f - 80.0f * fminf(1.0f, t / 0.06f)) / rate;
        float s = 0.55f * sinf(phase) * expf(-t / 0.045f);
        noise = noise * 1664525u + 1013904223u;
        float white = (float)(int32_t)noise / 2147483648.0f;
        hp = 0.6f * (hp + white - prev);
        prev = white;
        s += 0.5f * hp * expf(-t / 0.005f);
        if (t > 0.038f)
            s += 0.28f * hp * expf(-(t - 0.038f) / 0.004f) + 0.12f * sinf(phase * 1.7f) * expf(-(t - 0.038f) / 0.03f);
        int16_t v = (int16_t)clampf(s * 30000.0f, -32767.0f, 32767.0f);
        out[2 * i] = out[2 * i + 1] = v;
    }
    *frames = n;
    return out;
}

static float ease_out(float t) { t = 1 - t; return 1 - t * t * t; }
static float lerpf(float a, float b, float t) { return a + (b - a) * t; }

void slot_play(enum CartridgeSystem system, const char *directory, const char *fallback, const char *name,
               bool from_cover) {
    Scene *s = scene_for(system, name);
    if (!s || !load_scene(s, true)) return;
    uint32_t *canvas = platform_canvas();
    char title[256];
    stem_of(name, title, sizeof title);

    const uint32_t *art;
    unsigned aw, ah;
    bool has_art = cover_image(directory, fallback, name, system, &art, &aw, &ah);
    uint32_t *label = calloc((size_t)s->lw * s->lh, 4);
    uint32_t *before = malloc((size_t)WIDTH * HEIGHT * 4), *stage = malloc((size_t)WIDTH * HEIGHT * 4);
    uint32_t *opened = s->door ? malloc((size_t)WIDTH * HEIGHT * 4) : NULL;
    if (!label || !before || !stage || (s->door && !opened)) {
        free(label); free(before); free(stage); free(opened);
        drop_console(s);
        return;
    }
    make_label(label, s->lw, s->lh, art, aw, ah, has_art, title);
    uint32_t *cart = make_cart(s, label);
    free(label);
    if (!cart) { free(before); free(stage); free(opened); drop_console(s); return; }
    /* A handheld's screen shows the game once the cartridge is in. */
    uint32_t *screen = s->scr_w && s->scr_h ? malloc((size_t)s->scr_w * s->scr_h * 4) : NULL;
    if (screen) make_label(screen, s->scr_w, s->scr_h, art, aw, ah, has_art, title);
    memcpy(before, canvas, (size_t)WIDTH * HEIGHT * 4);

    /* The console over the theme's backdrop, put together once. */
    Theme theme = read_theme();
    backdrop(stage, &theme);
    if (opened) memcpy(opened, stage, (size_t)WIDTH * HEIGHT * 4);
    for (int i = 0; i < WIDTH * HEIGHT; ++i) {
        unsigned a = s->plate[i] >> 24;
        if (a) stage[i] = 0xff000000u | mix(stage[i], s->plate[i], a + (a >> 7));
        if (opened && (a = s->door[i] >> 24)) opened[i] = 0xff000000u | mix(opened[i], s->door[i], a + (a >> 7));
    }
    drop_console(s);   /* in stage (and opened) now */

    /* Where the cartridge starts: Cover Flow's middle one, at its size, or above the screen. */
    int cov_x = s->seat_x, cov_y = -s->ch, cov_w = s->cw, cov_h = s->ch;
    if (from_cover) cover_centre_rect(directory, fallback, name, system, &cov_x, &cov_y, &cov_w, &cov_h);
    float s0 = from_cover ? (float)cov_w / s->cw : 1.0f;
    float start_x = (float)cov_x, start_y = (float)cov_y;
    float seat_x = (float)s->seat_x, seat_y = (float)s->seat_y, hover_y = (float)s->hover_y;

    unsigned clunk_n = 0, clunk_sent = 0;
    int16_t *sound = clunk(&clunk_n);
    bool clunked = false;
    uint32_t back = stage[WIDTH * 30 + WIDTH / 2];

    /* The timeline, in ms. Cover Flow fades into the console as the cartridge rises (0-340).
     * Then, where the scene has its back, the cartridge turns round (380 ms); else a breath.
     * Then it goes in: dropped into the slot (260 ms), or, for a front loader, laid down in front
     * of the bay (320 ms) and slid into it (280 ms). The clunk, the light and the name follow,
     * and a door shuts. */
    const bool lie = s->bay_y1 > s->bay_y0;
    const unsigned morph_ms = 340, turn_ms = s->rear ? 380 : 120, drop_ms = morph_ms + turn_ms;
    const unsigned lay_ms = lie ? drop_ms + 320 : drop_ms;
    const unsigned seat_ms = lay_ms + (lie ? 280 : 260), end_ms = seat_ms + 530;
    const float lie_h = s->ch * 0.3f;   /* lying down: seen from the front, foreshortened */
    const float lie_y = lie ? s->bay_y1 - lie_h * 0.35f : 0;
    uint64_t t0 = clock_ns();
    for (;;) {
        if (quitting) break;
        bool skip = host.pump && host.pump();
        unsigned ms = (unsigned)((clock_ns() - t0) / 1000000);
        if (skip || ms > end_ms) ms = end_ms;
        float morph = ease_out(fminf(1.0f, ms / (float)morph_ms));
        int shake = 0;
        if (ms >= seat_ms && ms < seat_ms + 200) {
            float u = (ms - seat_ms) / 200.0f;
            shake = (int)lroundf(3.0f * (1 - u) * (1 - u) * cosf(u * 3.0f * 3.14159265f));
        }
        unsigned light = ms < seat_ms ? 0 : (ms - seat_ms) * 256 / 140 > 256 ? 256 : (ms - seat_ms) * 256 / 140;
        unsigned fade = (unsigned)(morph * 256);
        /* A console with a door: it opens while the cartridge turns, stays open while it goes in
         * and shuts on it. Mixed in before's room, which is free by then. */
        const uint32_t *scene = stage;
        unsigned open = 0;
        if (opened && ms >= morph_ms) {
            open = ms < drop_ms ? (ms - morph_ms) * 256 / (drop_ms - morph_ms)
                 : ms < seat_ms + 80 ? 256
                 : ms < seat_ms + 260 ? 256 - (ms - seat_ms - 80) * 256 / 180 : 0;
            if (open >= 256) scene = opened;
            else if (open) {
                for (int i = 0; i < WIDTH * HEIGHT; ++i) before[i] = 0xff000000u | mix(stage[i], opened[i], open);
                scene = before;
            }
        }
        for (int y = 0; y < HEIGHT; ++y) {
            const uint32_t *pl = scene + clampi(y - shake, 0, HEIGHT - 1) * WIDTH;
            const uint32_t *old = before + y * WIDTH;
            uint32_t *row = canvas + y * WIDTH;
            for (int x = 0; x < WIDTH; ++x) row[x] = fade >= 256 ? pl[x] : 0xff000000u | mix(old[x], pl[x], fade);
        }
        /* The cartridge's box this frame, which face shows, and how much of it. */
        float cx, cy, w = s->cw, h = s->ch;
        const uint32_t *face = cart;
        unsigned alpha = 256;
        float edge = 0;   /* lying down: its near end, seen as a dark edge under it */
        int hide_above = -1, hide_below = HEIGHT;   /* rows the console covers it in */
        if (ms < morph_ms) {
            float scale = lerpf(s0, 1.0f, morph);
            cx = lerpf(start_x, seat_x, morph);
            cy = lerpf(start_y, hover_y, morph);
            w *= scale, h *= scale;
        } else if (ms < drop_ms) {
            cx = seat_x;
            cy = hover_y - 5.0f * sinf((ms - morph_ms) / (float)turn_ms * 3.14159265f);
            if (s->rear) {   /* turning round on its upright axis: narrowing to its edge, then its back */
                float u = (ms - morph_ms) / (float)turn_ms;
                float c = cosf(3.14159265f * (u * u * (3 - 2 * u)));
                float nw = fmaxf(3.0f, s->cw * fabsf(c));
                cx = seat_x + (s->cw - nw) / 2;
                w = nw;
                if (c < 0) face = s->rear;
            }
        } else if (!lie) {   /* dropped into the slot, behind the console's top */
            cx = seat_x;
            float u = ms < seat_ms ? (ms - drop_ms) / (float)(seat_ms - drop_ms) : 1;
            cy = lerpf(hover_y, seat_y, u * u);
            if (s->rear) face = s->rear;
            hide_below = s->slot_y;
        } else {             /* a front loader: laid down in front of the bay, then slid into it */
            cx = seat_x;
            if (s->rear) face = s->rear;
            if (ms < lay_ms) {
                float u = ease_out((ms - drop_ms) / (float)(lay_ms - drop_ms));
                float bottom = lerpf(hover_y + s->ch, lie_y + lie_h, u);
                h = lie_h + (s->ch - lie_h) * cosf(u * 1.5707963f);
                edge = 4 * u;
                cy = bottom - h - edge;
            } else {
                float v = ms < seat_ms ? (ms - lay_ms) / (float)(seat_ms - lay_ms) : 1;
                v = v * v;
                float k = 1 - 0.06f * v;   /* farther in, a little smaller */
                h = lie_h * k, w = s->cw * k;
                cx = seat_x + (s->cw - w) / 2;
                edge = 4 * k;
                cy = lie_y - v * (lie_h + 6) - edge;
                hide_above = s->bay_y0;   /* past the bay's top edge: inside, under the door */
                if (ms >= seat_ms) alpha = open;   /* the door shuts on it */
            }
        }
        if (ms >= seat_ms) cy += shake;
        blit(canvas, face, s->cw, s->ch, cx, cy, w, h, alpha);
        if (edge >= 1)
            fill(canvas, (int)lroundf(cx + 2), (int)lroundf(cy + h), (int)lroundf(w - 4), (int)lroundf(edge),
                 0x3a3a40, alpha * 230 / 256);
        /* Where the console covers it: the scene again over those rows of its columns. */
        for (int y = 0; y < HEIGHT; ++y) {
            if (y >= hide_above + shake && y < hide_below + shake) continue;
            if ((float)y + 1 < cy || (float)y > cy + h + edge + 1) continue;
            const uint32_t *pl = scene + clampi(y - shake, 0, HEIGHT - 1) * WIDTH;
            for (int x = clampi((int)cx - 1, 0, WIDTH); x < clampi((int)ceilf(cx + w) + 1, 0, WIDTH); ++x)
                canvas[y * WIDTH + x] = pl[x];
        }
        if (screen && ms >= seat_ms + 80) {
            unsigned on = (ms - seat_ms - 80) * 256 / 420 > 256 ? 256 : (ms - seat_ms - 80) * 256 / 420;
            blit(canvas, screen, s->scr_w, s->scr_h, (float)s->scr_x, (float)(s->scr_y + shake),
                 (float)s->scr_w, (float)s->scr_h, on);
        }
        if (light) {   /* the power light: red, glowing on the console round it */
            int lcx = s->led_x + s->led_w / 2, lcy = s->led_y + s->led_h / 2 + shake, r = s->led_w;
            fill_round(canvas, lcx - r, lcy - r, 2 * r, 2 * r, r, 0xff3020, light * 30 / 256);
            fill_round(canvas, lcx - r / 2, lcy - r / 2, r, r, r / 2, 0xff2a1a, light * 220 / 256);
            fill_round(canvas, lcx - r / 4, lcy - r / 4 - 1, r / 2, r / 2, r / 4, 0xffb0a0, light * 120 / 256);
        }
        if (ms >= seat_ms && host.text) {
            unsigned a = (ms - seat_ms) * 256 / 280 > 256 ? 256 : (ms - seat_ms) * 256 / 280;
            char line[256];
            snprintf(line, sizeof line, "%s", title);
            while (*line && host.text_width(line, 24) > WIDTH - 40) line[strlen(line) - 1] = 0;
            host.text(canvas, (WIDTH - host.text_width(line, 24)) / 2, 18, line, 0xff000000u | mix(back, theme.title, a), 24);
            host.text(canvas, (WIDTH - host.text_width(q2l_text("Loading..."), 16)) / 2, 48, q2l_text("Loading..."),
                      0xff000000u | mix(back, theme.text, a), 16);
        }
        platform_present(0);
        if (ms >= seat_ms && !clunked && sound) { clunked = true; platform_audio_set_rate(22050); }
        if (clunked && clunk_sent < clunk_n && (clock_ns() - t0) / 1000000 < seat_ms + 400) {
            unsigned n = clunk_n - clunk_sent > 2048 ? 2048 : clunk_n - clunk_sent;
            platform_audio_write(sound + clunk_sent * 2, n, 0);
            clunk_sent += n;
            platform_audio_service();
        }
        if (ms >= end_ms) break;
        platform_wait(clock_ns() + 15000000ull);
    }
    free(sound);
    free(screen);
    free(cart);
    free(before);
    free(stage);
    free(opened);
}
