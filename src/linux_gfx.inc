/* ======================================================================
 * Linux: piksel tamponu + yazı (stb_truetype, DejaVu Sans Mono)
 * GDI'daki gibi: draw_text(dc, font, x, y) -> (x, y) yazının sol üst köşesi
 * ====================================================================== */
#define STB_TRUETYPE_IMPLEMENTATION
#define STBTT_STATIC
#include "stb_truetype.h"

typedef struct { HDC dc; Buf b; } Dib; /* dc = &b (yazı çizimi için) */

static void dib_create(Dib *d, int w, int h) {
    free(d->b.p);
    memset(d, 0, sizeof *d);
    buf_alloc(&d->b, w, h);
    d->dc = &d->b;
}

/* --- yazı tipi dosyaları --- */
typedef struct { unsigned char *data; stbtt_fontinfo info; int ok; } TTF;
static TTF g_ttf[2]; /* 0 normal, 1 kalın */

static int ttf_load(TTF *t, const char *const *paths) {
    for (int i = 0; paths[i]; i++) {
        FILE *f = fopen(paths[i], "rb");
        if (!f) continue;
        fseek(f, 0, SEEK_END);
        long n = ftell(f);
        fseek(f, 0, SEEK_SET);
        t->data = (unsigned char *)malloc(n);
        if (fread(t->data, 1, n, f) == (size_t)n && stbtt_InitFont(&t->info, t->data, stbtt_GetFontOffsetForIndex(t->data, 0))) {
            fclose(f);
            t->ok = 1;
            return 1;
        }
        fclose(f);
        free(t->data);
        t->data = NULL;
    }
    return 0;
}
static void fonts_init(void) {
    static const char *const reg[] = {"fonts/DejaVuSansMono.ttf", "/usr/share/fonts/truetype/dejavu/DejaVuSansMono.ttf",
                                      "/usr/share/fonts/TTF/DejaVuSansMono.ttf", "/usr/share/fonts/dejavu/DejaVuSansMono.ttf", NULL};
    static const char *const bold[] = {"fonts/DejaVuSansMono-Bold.ttf", "/usr/share/fonts/truetype/dejavu/DejaVuSansMono-Bold.ttf",
                                       "/usr/share/fonts/TTF/DejaVuSansMono-Bold.ttf", "/usr/share/fonts/dejavu/DejaVuSansMono-Bold.ttf", NULL};
#ifdef RQ_MAC
    { /* .app paketinde: Contents/Resources/fonts */
        static char r1[1024], b1[1024];
        static const char *mreg[3], *mbold[3];
        char *bp = SDL_GetBasePath();
        snprintf(r1, sizeof r1, "%sfonts/DejaVuSansMono.ttf", bp ? bp : "");
        snprintf(b1, sizeof b1, "%sfonts/DejaVuSansMono-Bold.ttf", bp ? bp : "");
        if (bp) SDL_free(bp);
        mreg[0] = r1; mreg[1] = reg[0]; mreg[2] = NULL;
        mbold[0] = b1; mbold[1] = bold[0]; mbold[2] = NULL;
        if (!ttf_load(&g_ttf[0], mreg)) fprintf(stderr, "RetroQualizer: %s yok\n", r1);
        if (!ttf_load(&g_ttf[1], mbold)) g_ttf[1] = g_ttf[0];
        return;
    }
#endif
    if (!ttf_load(&g_ttf[0], reg)) fprintf(stderr, "RetroQualizer: DejaVuSansMono.ttf bulunamadi (fonts-dejavu-core)\n");
    if (!ttf_load(&g_ttf[1], bold)) g_ttf[1] = g_ttf[0];
}

/* --- boyut başına glif önbelleği --- */
typedef struct { uint32_t cp; int w, h, xo, yo, adv; unsigned char *a; } Glyph;
#define GCACHE 512
struct LFont {
    TTF *t;
    float scale;
    int ascent, height, size;
    Glyph g[GCACHE];
};

static HFONT make_font(int size, int bold) {
    HFONT f = (HFONT)calloc(1, sizeof(struct LFont));
    f->t = &g_ttf[bold ? 1 : 0];
    f->size = size;
    if (f->t->ok) {
        int asc, desc, gap;
        f->scale = stbtt_ScaleForMappingEmToPixels(&f->t->info, (float)size);
        stbtt_GetFontVMetrics(&f->t->info, &asc, &desc, &gap);
        f->ascent = (int)ceilf(asc * f->scale);
        f->height = f->ascent + (int)ceilf(-desc * f->scale);
    } else {
        f->ascent = size;
        f->height = size + size / 4;
    }
    return f;
}
static void font_free(HFONT f) {
    if (!f) return;
    for (int i = 0; i < GCACHE; i++) free(f->g[i].a);
    free(f);
}
static const Glyph *glyph(HFONT f, uint32_t cp) {
    unsigned h = (cp * 2654435761u) & (GCACHE - 1);
    for (int n = 0; n < GCACHE; n++, h = (h + 1) & (GCACHE - 1)) {
        Glyph *g = &f->g[h];
        if (g->a && g->cp == cp) return g;
        if (g->a && n < GCACHE - 1) continue;
        /* boş yuva (ya da tablo dolu: üzerine yaz) */
        free(g->a);
        memset(g, 0, sizeof *g);
        g->cp = cp;
        if (f->t->ok) {
            int adv, lsb, x0, y0, x1, y1;
            int gi = stbtt_FindGlyphIndex(&f->t->info, (int)cp);
            stbtt_GetGlyphHMetrics(&f->t->info, gi, &adv, &lsb);
            g->adv = (int)lroundf(adv * f->scale);
            stbtt_GetGlyphBitmapBox(&f->t->info, gi, f->scale, f->scale, &x0, &y0, &x1, &y1);
            g->w = x1 - x0;
            g->h = y1 - y0;
            g->xo = x0;
            g->yo = y0;
            g->a = (unsigned char *)calloc(1, (size_t)(g->w > 0 ? g->w : 1) * (g->h > 0 ? g->h : 1));
            if (g->w > 0 && g->h > 0) stbtt_MakeGlyphBitmap(&f->t->info, g->a, g->w, g->h, g->w, f->scale, f->scale, gi);
        } else {
            g->adv = f->size / 2;
            g->a = (unsigned char *)calloc(1, 1);
        }
        return g;
    }
    return NULL;
}

static HDC g_measure_dc;
static SIZE text_size(HFONT f, const wchar_t *s) {
    SIZE sz = {0, f->height};
    for (; *s; s++) {
        const Glyph *g = glyph(f, (uint32_t)*s);
        if (g) sz.cx += g->adv;
    }
    return sz;
}
static int line_h(HFONT f) { return f->height; }

static void draw_text(HDC dc, HFONT f, int x, int y, const wchar_t *s, RGB3 c) {
    Buf *b = (Buf *)dc;
    if (!b || !b->p) return;
    int base = y + f->ascent;
    for (; *s; s++) {
        const Glyph *g = glyph(f, (uint32_t)*s);
        if (!g) continue;
        int gx = x + g->xo, gy = base + g->yo;
        for (int j = 0; j < g->h; j++) {
            int yy = gy + j;
            if (yy < 0 || yy >= b->h) continue;
            uint32_t *row = b->p + (size_t)yy * b->w;
            const unsigned char *ar = g->a + (size_t)j * g->w;
            for (int i = 0; i < g->w; i++) {
                int xx = gx + i, al = ar[i];
                if (!al || xx < 0 || xx >= b->w) continue;
                uint32_t d = row[xx];
                int dr = (d >> 16) & 255, dg = (d >> 8) & 255, db = d & 255;
                dr += (c.r - dr) * al / 255;
                dg += (c.g - dg) * al / 255;
                db += (c.b - db) * al / 255;
                row[xx] = ((uint32_t)dr << 16) | ((uint32_t)dg << 8) | (uint32_t)db;
            }
        }
        x += g->adv;
    }
}

/* renk tekerindeki işaretçi halkası (GDI Ellipse karşılığı): yarıçap r, kalınlık t */
static void ring_aa(Buf *b, double cx, double cy, double r, double t, RGB3 c) {
    int x0 = (int)floor(cx - r - t), x1 = (int)ceil(cx + r + t), y0 = (int)floor(cy - r - t), y1 = (int)ceil(cy + r + t);
    for (int y = y0; y <= y1; y++) {
        if (y < 0 || y >= b->h) continue;
        for (int x = x0; x <= x1; x++) {
            if (x < 0 || x >= b->w) continue;
            double d = fabs(hypot(x + 0.5 - cx, y + 0.5 - cy) - r);
            double a = clampd(t / 2 + 0.5 - d, 0, 1);
            if (a <= 0) continue;
            uint32_t v = b->p[(size_t)y * b->w + x];
            int vr = (v >> 16) & 255, vg = (v >> 8) & 255, vb = v & 255;
            vr = (int)(vr + (c.r - vr) * a);
            vg = (int)(vg + (c.g - vg) * a);
            vb = (int)(vb + (c.b - vb) * a);
            b->p[(size_t)y * b->w + x] = ((uint32_t)vr << 16) | ((uint32_t)vg << 8) | (uint32_t)vb;
        }
    }
}

/* analizör yazıları: ondalıklı piksel boyutunda (pencere boyutuyla düzgün ölçeklenir) */
static HFONT make_scene_font(float size, int bold) {
    if (size < 6) size = 6;
    HFONT f = make_font((int)lroundf(size), bold);
    if (f->t->ok) {
        int asc, desc, gap;
        f->scale = stbtt_ScaleForMappingEmToPixels(&f->t->info, size);
        stbtt_GetFontVMetrics(&f->t->info, &asc, &desc, &gap);
        f->ascent = (int)ceilf(asc * f->scale);
        f->height = f->ascent + (int)ceilf(-desc * f->scale);
    }
    return f;
}
static void scene_font_free(HFONT f) { font_free(f); }
