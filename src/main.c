/*
 * RetroQualizer  -  retro grafik spektrum analizörü + sistem EQ'su (C / Win32)
 * ===================================================
 * Python (pygame) sürümünün C karşılığı (+ stereo, serbest yerleşim, favori renkler). Tek bağımsız .exe:
 *   - Pencere ve çizim: saf Win32 + GDI (32 bit DIB arka tampon, yazılımsal çizim)
 *   - Ses: WASAPI (loopback = bilgisayarın çaldığı ses, mikrofon) + demo sinyali
 *   - FFT, bant ağırlıkları, bar balistiği, tepe göstergesi: bu dosyada
 *
 * Akış: Ses kaynağı -> Spektrum -> Bar balistiği -> Tepe -> Renderer
 * Ayarlar: %APPDATA%\RetroQualizer\settings.json (Ctrl+S ve çıkışta kaydedilir)
 *
 * Derleme (mingw-w64): build.bat / build.sh
 */

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define COBJMACROS
#define _USE_MATH_DEFINES
#include <windows.h>
#include <mmsystem.h>
#include <shellapi.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <propsys.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>
#include <ctype.h>
#include <math.h>
#include <emmintrin.h>
#else
#include "plat_linux.h"
#endif

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define APP_TITLE L"RetroQualizer"
#define MAXB 64          /* en fazla bant */
#define MAXSEG 80        /* en fazla segment */
#define RING 32768       /* ses halka tamponu (örnek) */
#define FFT_MAX 16384
#define MAXFAV 12        /* en fazla favori renk */
#define EQP_N 8          /* EQ preset yuvası */
#define EQP_NAME 16
#define CP_N 5           /* renk preset yuvası */

static double clampd(double v, double lo, double hi) { return v < lo ? lo : (v > hi ? hi : v); }
static int clampi(int v, int lo, int hi) { return v < lo ? lo : (v > hi ? hi : v); }

/* ======================================================================
 * Renk yardımcıları (piksel biçimi: 0x00RRGGBB, DIB ile uyumlu)
 * ====================================================================== */
typedef struct { int r, g, b; } RGB3;

static RGB3 rgb3(int r, int g, int b) { RGB3 c = {r, g, b}; return c; }
static RGB3 cscale(RGB3 c, double k) {
    return rgb3(clampi((int)(c.r * k), 0, 255), clampi((int)(c.g * k), 0, 255), clampi((int)(c.b * k), 0, 255));
}
static RGB3 cmix(RGB3 a, RGB3 b, double t) {
    return rgb3((int)(a.r + (b.r - a.r) * t), (int)(a.g + (b.g - a.g) * t), (int)(a.b + (b.b - a.b) * t));
}
static uint32_t px(RGB3 c) { return ((uint32_t)c.r << 16) | ((uint32_t)c.g << 8) | (uint32_t)c.b; }
static COLORREF cref(RGB3 c) { return RGB(c.r, c.g, c.b); }
static const RGB3 WHITE = {255, 255, 255};
/* parlaklık: k < 1 karartır; k > 1 rengin tonunu bozmadan en parlağına kadar çıkar,
   artanı beyaza açılarak verir (1 px segmentler de canlı görünsün) */
static RGB3 cbright(RGB3 c, double k) {
    if (k == 1.0) return c;
    if (k < 1) return cscale(c, k);
    int mx = c.r > c.g ? (c.r > c.b ? c.r : c.b) : (c.g > c.b ? c.g : c.b);
    if (mx <= 0) return c;
    double full = 255.0 / mx; /* bu kata kadar ton korunur */
    if (k <= full) return cscale(c, k);
    return cmix(cscale(c, full), WHITE, fmin(0.55, (k / full - 1) * 0.3));
}

/* ======================================================================
 * Temalar
 * ====================================================================== */
typedef struct {
    const char *key;
    const wchar_t *name;
    int nz;
    double lim[4];
    RGB3 col[4];
    RGB3 ghost_tint;
    double ghost_mix;
    RGB3 label;
    double glow_strength;
    double peak_whiten;
} Theme;

#define N_THEMES 5
#define THEME_CUSTOM N_THEMES
static const Theme THEMES[N_THEMES] = {
    /* 90'lar hi-fi: alt yeşil, orta sarı, üst turuncu/kırmızı */
    {"hifi", L"CLASSIC HI-FI", 4, {0.60, 0.80, 0.90, 1.01},
     {{40, 255, 90}, {255, 225, 40}, {255, 140, 20}, {255, 40, 30}}, {70, 90, 70}, 0.35, {90, 200, 120}, 0.55, 0.30},
    /* tek renkli amber */
    {"amber", L"AMBER", 2, {0.85, 1.01}, {{255, 170, 30}, {255, 105, 20}}, {90, 60, 20}, 0.35, {230, 150, 40}, 0.55, 0.30},
    /* yeşil fosfor */
    {"phosphor", L"GREEN PHOSPHOR", 1, {1.01}, {{70, 255, 120}}, {30, 80, 45}, 0.35, {70, 220, 110}, 0.70, 0.30},
    /* turkuaz VFD, üst segmentler kırmızı */
    {"vfd", L"VFD CYAN", 2, {0.82, 1.01}, {{90, 255, 235}, {255, 70, 70}}, {40, 90, 90}, 0.35, {90, 230, 215}, 0.75, 0.30},
    /* buz mavisi */
    {"ice", L"ICE BLUE", 3, {0.70, 0.88, 1.01}, {{80, 170, 255}, {170, 220, 255}, {255, 255, 255}}, {40, 60, 90}, 0.35,
     {110, 170, 240}, 0.55, 0.30},
};

static RGB3 theme_color_at(const Theme *t, double frac) {
    for (int i = 0; i < t->nz; i++)
        if (frac < t->lim[i]) return t->col[i];
    return t->col[t->nz - 1];
}

static RGB3 ghost_color(const Theme *t, RGB3 base, double ghost) {
    if (ghost <= 0) return rgb3(0, 0, 0);
    return cscale(cmix(base, t->ghost_tint, t->ghost_mix), ghost * 1.6);
}

static Theme make_custom(int c[3][3]) {
    Theme t;
    memset(&t, 0, sizeof t);
    RGB3 low = rgb3(c[0][0], c[0][1], c[0][2]);
    t.key = "custom";
    t.name = L"CUSTOM";
    t.nz = 3;
    t.lim[0] = 0.60; t.lim[1] = 0.85; t.lim[2] = 1.01;
    t.col[0] = low;
    t.col[1] = rgb3(c[1][0], c[1][1], c[1][2]);
    t.col[2] = rgb3(c[2][0], c[2][1], c[2][2]);
    t.ghost_tint = cmix(low, rgb3(60, 60, 60), 0.6);
    t.ghost_mix = 0.35;
    t.label = cmix(low, rgb3(160, 160, 160), 0.3);
    t.glow_strength = 0.55;
    t.peak_whiten = 0.30;
    return t;
}

/* ======================================================================
 * Ayarlar
 * ====================================================================== */
enum { SRC_LOOPBACK, SRC_MIC, SRC_DEMO, N_SOURCES };
enum { PEAK_TEMP, PEAK_CONT, PEAK_OFF, N_PEAKS };
static const char *SOURCE_KEYS[N_SOURCES] = {"loopback", "mic", "demo"};
#ifdef _WIN32
static const wchar_t *SOURCE_NAMES[N_SOURCES] = {L"LOOPBACK (BILGISAYAR SESI)", L"MIKROFON / LINE-IN", L"DEMO SINYALI"};
#else
static const wchar_t *SOURCE_NAMES[N_SOURCES] = {L"GIRIS (LINE-IN + BLUETOOTH)", L"YALNIZ ANALIZ (SES CIKISI YOK)", L"DEMO SINYALI"};
#endif
static const char *PEAK_KEYS[N_PEAKS] = {"temporary", "continuous", "off"};
static const char *EL_KEYS[3] = {"label_color", "scale_color", "peak_color"};
static const wchar_t *PEAK_NAMES[N_PEAKS] = {L"GECICI (DUSEN)", L"SUREKLI (SABIT)", L"KAPALI"};
static const int BAND_CHOICES[4] = {10, 15, 20, 31};
static const double GHOST_LEVELS[5] = {0.0, 0.05, 0.08, 0.12, 0.18};

/* renk presetleri: tema, bar renkleri, çerçeve, etiket / ölçek / tepe renkleri */
typedef struct {
    int used, theme, frame_w;
    int custom[3][3], frame[3], elc[3], el[3][3];
    wchar_t name[EQP_NAME];
    int look;               /* görünüm ayarları da kayıtlı mı (eski presetlerde yalnızca renkler var) */
    double lk[38];          /* [35] segment kalınlığı px (0 OTO, -1 kayıtta yok); [30..31] pencere boyutu (0 = yok); bant, segment, genişlik, yükseklik, tepe, kazanç, düşüş, stereo yerleşimi... (look_get) */
} ColorPreset;
#define CP_NUMS 26
#define CP_LOOK 38

typedef struct {
    int bands, source, theme, peak_mode, start_fullscreen;
    int bar_width, bar_gap, segments;
    double height_scale, segment_gap_ratio;
    int seg_px;             /* segment kalınlığı (px); 0 = OTO (segment aralığından) */
    int fft_size;
    double db_range, gain_db, slope_db_per_oct, attack_ms, fall_speed;
    double peak_hold_s, peak_gravity;
    double ghost;
    int glow, labels, osd, fps;
    int custom[3][3];
    int window_w, window_h, window_x, window_y, has_pos;
    int hide_titlebar, always_on_top;
    double fs_zoom;
    int fs_labels;          /* L: tam ekranda frekans/dB etiketleri */
    int stereo;             /* M: iki kanal ayrı analizör */
    int stereo_custom;      /* Y: kanallar elle yerleştirildi */
    double lay[2][4];       /* elle yerleşim: sol/sağ kanal (x, y, w, h) alan oranı */
    int nfav;               /* renk tekeri favorileri */
    int fav[MAXFAV][3];
    int frame_w;            /* analizör çerçevesi kalınlığı (0 = yok) */
    int frame_color[3];
    int eq_on;              /* EQ: sistem çıkışına uygula */
    int eq_curve;           /* sürüklerken komşu bantlar: 0 dar, 1 orta, 2 geniş çan eğrisi */
    double eq[4][31];       /* eski (v1.5-1.7): analizör bant sayısı başına kazançlar; artık kullanılmıyor */
    double eq12[12];        /* EQ: 12 sabit bant, dB (aradaki frekanslar eğriden) */
    double eq_makeup;       /* EQ çıkışına make-up gain, dB */
    int eq_autogain;        /* OTO KISMA: en çok yükseltilen frekans kadar genel sesi kıs (kırpılmasın) */
    int route_on;           /* Windows: sanal kablo yönlendirmesi (EQ'yu RQ uygular, seçilen cihaza çalar) */
    wchar_t route_out[256]; /* yönlendirmenin çıkış cihazı (MMDevice kimliği) */
    int dock;               /* D: masaüstünde analizöre yer ayır (AppBar) */
    int color_linked;       /* renk tekeri: seçilen renk alt/orta/üst üçüne birden */
    double pop_scale[3];    /* açılır pencerelerin ölçeği: yardım, renk, EQ */
    int eqp_used[EQP_N];    /* EQ presetleri: 12 bant + make-up, adıyla */
    double eqp[EQP_N][13];
    wchar_t eqp_name[EQP_N][EQP_NAME];
    int lang;               /* arayüz dili: 0 Türkçe, 1 English, 2 Deutsch, 3 Русский */
    int el_custom[3];       /* elle seçilmiş renk mi: 0 etiket, 1 frekans/dB ölçeği, 2 tepe çizgisi (0 = tema rengi) */
    int el_col[3][3];
    ColorPreset cp[CP_N];
    char app_src[64];       /* seçili uygulama kaynağının exe adı (boş = sistemin tüm sesi; Windows) */
    char known[12][320];    /* medya oturumu açtığı görülen oynatıcı/tarayıcılar: "exe|ad|yol" (kapalıyken de listelenir) */
    int player;             /* stereo: iki analizörün arasında çalan parça kumandası (Windows) */
    double label_scale;     /* J / Shift+J: etiket yazılarının boyutu (1 = otomatik boyut) */
    double num_scale;       /* K / Shift+K: frekans / dB yazılarının boyutu */
    double menu_scale;      /* sağ tık menüsünün boyutu (Görünüm ekranından) */
    double seg_bright;      /* segment parlaklığı (1 = tema rengi) */
    double lab_bright;      /* etiket (başlık / göstergeler) parlaklığı */
} Settings;

static Settings settings_defaults(void) {
    Settings s;
    memset(&s, 0, sizeof s);
    s.bands = 20; s.source = SRC_LOOPBACK; s.theme = 0; s.peak_mode = PEAK_TEMP;
    s.bar_width = 34; s.bar_gap = 10; s.segments = 28; s.height_scale = 0.78; s.segment_gap_ratio = 0.32;
    s.fft_size = 0; s.db_range = 60.0; s.gain_db = 6.0; s.slope_db_per_oct = 1.5; s.attack_ms = 12.0;
    s.fall_speed = 1.4; s.peak_hold_s = 0.7; s.peak_gravity = 2.2;
    s.ghost = 0.08; s.glow = 1; s.labels = 1; s.osd = 1; s.fps = 60;
    s.eq_curve = 1;
    s.color_linked = 1;
    s.player = 1;
    s.label_scale = 1.0;
    s.num_scale = 1.0;
    s.menu_scale = 1.0;
    s.seg_bright = 1.0;
    s.lab_bright = 1.0;
    s.pop_scale[0] = s.pop_scale[1] = s.pop_scale[2] = 1.0;
    int cl[3][3] = {{40, 255, 90}, {255, 225, 40}, {255, 40, 30}};
    memcpy(s.custom, cl, sizeof cl);
    s.window_w = 1280; s.window_h = 720; s.has_pos = 0;
    s.fs_zoom = 1.0;
    double lay[2][4] = {{0.02, 0.04, 0.47, 0.92}, {0.51, 0.04, 0.47, 0.92}};
    memcpy(s.lay, lay, sizeof lay);
    s.frame_color[0] = 90; s.frame_color[1] = 200; s.frame_color[2] = 120;
    return s;
}

static int effective_fft_size(const Settings *s) {
    if (s->fft_size == 2048 || s->fft_size == 4096 || s->fft_size == 8192 || s->fft_size == 16384) return s->fft_size;
    return s->bands >= 31 ? 8192 : 4096;
}

static void settings_validate(Settings *s) {
    int ok = 0;
    for (int i = 0; i < 4; i++) ok |= (s->bands == BAND_CHOICES[i]);
    if (!ok) s->bands = 20;
    if (s->source < 0 || s->source >= N_SOURCES) s->source = SRC_LOOPBACK;
    if (s->peak_mode < 0 || s->peak_mode >= N_PEAKS) s->peak_mode = PEAK_TEMP;
    if (s->theme < 0 || s->theme > THEME_CUSTOM) s->theme = 0;
    s->bar_width = clampi(s->bar_width, 2, 400);
    s->bar_gap = clampi(s->bar_gap, 0, 200);
    s->segments = clampi(s->segments, 6, MAXSEG);
    s->height_scale = clampd(s->height_scale, 0.15, 1.0);
    s->segment_gap_ratio = clampd(s->segment_gap_ratio, 0.0, 0.7);
    s->seg_px = clampi(s->seg_px, 0, 200);
    s->db_range = clampd(s->db_range, 20.0, 100.0);
    s->gain_db = clampd(s->gain_db, -30.0, 40.0);
    s->fall_speed = clampd(s->fall_speed, 0.1, 8.0);
    s->ghost = clampd(s->ghost, 0.0, 0.4);
    s->fps = clampi(s->fps, 30, 240);
    s->window_w = s->window_w < 320 ? 320 : s->window_w;
    s->window_h = s->window_h < 200 ? 200 : s->window_h;
    s->fs_zoom = clampd(s->fs_zoom, 0.2, 10.0);
    s->attack_ms = clampd(s->attack_ms, 0.1, 1000.0);
    s->peak_hold_s = clampd(s->peak_hold_s, 0.0, 30.0);
    s->peak_gravity = clampd(s->peak_gravity, 0.01, 100.0);
    s->slope_db_per_oct = clampd(s->slope_db_per_oct, -12.0, 12.0);
    s->label_scale = clampd(s->label_scale, 0.5, 3.0);
    s->num_scale = clampd(s->num_scale, 0.5, 3.0);
    s->menu_scale = clampd(s->menu_scale, 0.7, 2.0);
    s->seg_bright = clampd(s->seg_bright, 0.2, 3.0);
    s->lab_bright = clampd(s->lab_bright, 0.2, 3.0);
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 3; j++) s->custom[i][j] = clampi(s->custom[i][j], 0, 255);
    s->nfav = clampi(s->nfav, 0, MAXFAV);
    for (int i = 0; i < s->nfav; i++)
        for (int j = 0; j < 3; j++) s->fav[i][j] = clampi(s->fav[i][j], 0, 255);
    s->frame_w = clampi(s->frame_w, 0, 20);
    for (int j = 0; j < 3; j++) s->frame_color[j] = clampi(s->frame_color[j], 0, 255);
    for (int i = 0; i < CP_N; i++) {
        ColorPreset *c = &s->cp[i];
        if (c->theme < 0 || c->theme > THEME_CUSTOM) c->theme = 0;
        c->frame_w = clampi(c->frame_w, 0, 20);
        for (int j = 0; j < 9; j++) (&c->custom[0][0])[j] = clampi((&c->custom[0][0])[j], 0, 255);
        for (int j = 0; j < 9; j++) (&c->el[0][0])[j] = clampi((&c->el[0][0])[j], 0, 255);
        for (int j = 0; j < 3; j++) {
            c->frame[j] = clampi(c->frame[j], 0, 255);
            c->elc[j] = c->elc[j] ? 1 : 0;
        }
    }
    for (int i = 0; i < 3; i++) {
        s->el_custom[i] = s->el_custom[i] ? 1 : 0;
        for (int j = 0; j < 3; j++) s->el_col[i][j] = clampi(s->el_col[i][j], 0, 255);
    }
    for (int b = 0; b < 4; b++)
        for (int i = 0; i < 31; i++) s->eq[b][i] = clampd(s->eq[b][i], -12.0, 12.0);
    s->eq_curve = clampi(s->eq_curve, 0, 2);
    s->player = s->player ? 1 : 0;
    for (int i = 0; i < 12; i++) s->eq12[i] = clampd(s->eq12[i], -12.0, 12.0);
    s->eq_makeup = clampd(s->eq_makeup, -12.0, 12.0);
    s->lang = clampi(s->lang, 0, 3);
    for (int i = 0; i < EQP_N; i++)
        for (int j = 0; j < 13; j++) s->eqp[i][j] = clampd(s->eqp[i][j], -12.0, 12.0);
    for (int i = 0; i < 3; i++) s->pop_scale[i] = clampd(s->pop_scale[i], 0.5, 3.0);
    for (int c = 0; c < 2; c++) {
        double *r = s->lay[c];
        r[2] = clampd(r[2], 0.05, 1.0);
        r[3] = clampd(r[3], 0.05, 1.0);
        r[0] = clampd(r[0], 0.0, 1.0 - r[2]);
        r[1] = clampd(r[1], 0.0, 1.0 - r[3]);
    }
}

#ifdef _WIN32
static void settings_path(wchar_t *out, size_t n, const wchar_t *app, int make_dir) {
    const wchar_t *base = _wgetenv(L"APPDATA");
    if (!base) base = L".";
    _snwprintf(out, n, L"%ls\\%ls", base, app);
    out[n - 1] = 0;
    if (make_dir) CreateDirectoryW(out, NULL);
    size_t l = wcslen(out);
    _snwprintf(out + l, n - l, L"\\settings.json");
    out[n - 1] = 0;
}
#elif defined(RQ_MAC)
/* Mac: ~/Library/Application Support/RetroQualizer/settings.json */
static void settings_path(wchar_t *out, size_t n, const wchar_t *app, int make_dir) {
    char base[MAX_PATH], a8[256], full[MAX_PATH * 2];
    const char *h = getenv("HOME");
    snprintf(base, sizeof base, "%s/Library", h && *h ? h : ".");
    if (make_dir) mkdir(base, 0755);
    strncat(base, "/Application Support", sizeof base - strlen(base) - 1);
    WideCharToMultiByte(CP_UTF8, 0, app, -1, a8, sizeof a8, NULL, NULL);
    snprintf(full, sizeof full, "%s/%s", base, a8);
    if (make_dir) { mkdir(base, 0755); mkdir(full, 0755); }
    strncat(full, "/settings.json", sizeof full - strlen(full) - 1);
    MultiByteToWideChar(CP_UTF8, 0, full, -1, out, (int)n);
}
#else
/* Linux: $XDG_CONFIG_HOME/RetroQualizer/settings.json (varsayılan ~/.config) */
static void settings_path(wchar_t *out, size_t n, const wchar_t *app, int make_dir) {
    char base[MAX_PATH], a8[256], full[MAX_PATH * 2];
    const char *x = getenv("XDG_CONFIG_HOME"), *h = getenv("HOME");
    if (x && *x) snprintf(base, sizeof base, "%s", x);
    else snprintf(base, sizeof base, "%s/.config", h && *h ? h : ".");
    WideCharToMultiByte(CP_UTF8, 0, app, -1, a8, sizeof a8, NULL, NULL);
    snprintf(full, sizeof full, "%s/%s", base, a8);
    if (make_dir) { mkdir(base, 0755); mkdir(full, 0755); }
    strncat(full, "/settings.json", sizeof full - strlen(full) - 1);
    MultiByteToWideChar(CP_UTF8, 0, full, -1, out, (int)n);
}
#endif

/* --- çok küçük JSON okuyucu: yalnızca düz "anahtar": değer çiftleri --- */
static const char *jfind(const char *js, const char *key) {
    char pat[64];
    snprintf(pat, sizeof pat, "\"%s\"", key);
    const char *p = strstr(js, pat);
    if (!p) return NULL;
    p += strlen(pat);
    while (*p && isspace((unsigned char)*p)) p++;
    if (*p != ':') return NULL;
    p++;
    while (*p && isspace((unsigned char)*p)) p++;
    return p;
}
/* "anahtar": ["...", "..."] -> UTF-16 dizeler (yalnızca \" ve \\ kaçışları) */
static void jstrs(const char *js, const char *key, wchar_t (*out)[EQP_NAME], int count) {
    const char *p = jfind(js, key);
    if (!p || *p != '[') return;
    p++;
    for (int k = 0; k < count; k++) {
        while (*p && *p != '"' && *p != ']') p++;
        if (*p != '"') return;
        p++;
        char buf[128];
        int n = 0;
        while (*p && *p != '"') {
            if (*p == '\\' && p[1]) p++;
            if (n < 127) buf[n++] = *p;
            p++;
        }
        buf[n] = 0;
        if (*p == '"') p++;
        MultiByteToWideChar(CP_UTF8, 0, buf, -1, out[k], EQP_NAME);
        out[k][EQP_NAME - 1] = 0;
    }
}
static void jnum(const char *js, const char *key, double *v) {
    const char *p = jfind(js, key);
    if (!p) return;
    if (*p == 't') { *v = 1; return; }
    if (*p == 'f') { *v = 0; return; }
    char *end;
    double d = strtod(p, &end);
    if (end != p && isfinite(d)) *v = d;
}
static void jint(const char *js, const char *key, int *v) {
    double d = *v;
    jnum(js, key, &d);
    *v = (int)floor(d + 0.5);
}
static int jstr_index(const char *js, const char *key, const char *const *names, int n, int def) {
    const char *p = jfind(js, key);
    if (!p || *p != '"') return def;
    p++;
    for (int i = 0; i < n; i++) {
        size_t l = strlen(names[i]);
        if (strncmp(p, names[i], l) == 0 && p[l] == '"') return i;
    }
    return def;
}
static void jrgb(const char *js, const char *key, int out[3]) {
    const char *p = jfind(js, key);
    if (!p || *p != '[') return;
    p++;
    int v[3];
    for (int i = 0; i < 3; i++) {
        char *end;
        double d = strtod(p, &end);
        if (end == p) return;
        v[i] = (int)d;
        p = end;
        while (*p && (isspace((unsigned char)*p) || *p == ',')) p++;
    }
    memcpy(out, v, sizeof v);
}

/* "anahtar": [a, b, c, ...] -> out (en fazla count sayı); okunan sayı adedini döner */
static int jnums(const char *js, const char *key, double *out, int count) {
    const char *p = jfind(js, key);
    if (!p || *p != '[') return 0;
    p++;
    int k = 0;
    while (k < count) {
        while (*p && (isspace((unsigned char)*p) || *p == ',')) p++;
        char *end;
        double d = strtod(p, &end);
        if (end == p) break;
        out[k++] = d;
        p = end;
    }
    return k;
}

/* "favorites": [[r, g, b], ...] */
static void jfavs(const char *js, Settings *s) {
    const char *p = jfind(js, "favorites");
    if (!p || *p != '[') return;
    p++;
    s->nfav = 0;
    while (s->nfav < MAXFAV) {
        while (*p && (isspace((unsigned char)*p) || *p == ',')) p++;
        if (*p != '[') break;
        p++;
        int v[3], k;
        for (k = 0; k < 3; k++) {
            while (*p && (isspace((unsigned char)*p) || *p == ',')) p++;
            char *end;
            double d = strtod(p, &end);
            if (end == p) break;
            v[k] = (int)d;
            p = end;
        }
        if (k < 3) break;
        memcpy(s->fav[s->nfav++], v, sizeof v);
        while (*p && *p != ']') p++;
        if (*p) p++;
    }
}

static int settings_load_file(Settings *s, const wchar_t *path) {
    FILE *f = _wfopen(path, L"rb");
    if (!f) return 0;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (n <= 0 || n > 1 << 20) { fclose(f); return 0; }
    char *js = (char *)malloc(n + 1);
    size_t got = fread(js, 1, n, f);
    fclose(f);
    js[got] = 0;

    const char *theme_keys[N_THEMES + 1];
    for (int i = 0; i < N_THEMES; i++) theme_keys[i] = THEMES[i].key;
    theme_keys[N_THEMES] = "custom";

    jint(js, "bands", &s->bands);
    s->source = jstr_index(js, "source", SOURCE_KEYS, N_SOURCES, s->source);
    s->theme = jstr_index(js, "theme", theme_keys, N_THEMES + 1, s->theme);
    s->peak_mode = jstr_index(js, "peak_mode", PEAK_KEYS, N_PEAKS, s->peak_mode);
    jint(js, "start_fullscreen", &s->start_fullscreen);
    jint(js, "bar_width", &s->bar_width);
    jint(js, "bar_gap", &s->bar_gap);
    jint(js, "segments", &s->segments);
    jnum(js, "height_scale", &s->height_scale);
    jnum(js, "segment_gap_ratio", &s->segment_gap_ratio);
    jint(js, "segment_px", &s->seg_px);
    jint(js, "fft_size", &s->fft_size);
    jnum(js, "db_range", &s->db_range);
    jnum(js, "gain_db", &s->gain_db);
    jnum(js, "slope_db_per_oct", &s->slope_db_per_oct);
    jnum(js, "attack_ms", &s->attack_ms);
    jnum(js, "fall_speed", &s->fall_speed);
    jnum(js, "peak_hold_s", &s->peak_hold_s);
    jnum(js, "peak_gravity", &s->peak_gravity);
    jnum(js, "ghost", &s->ghost);
    jint(js, "glow", &s->glow);
    jint(js, "labels", &s->labels);
    jint(js, "osd", &s->osd);
    jint(js, "fps", &s->fps);
    jrgb(js, "custom_low", s->custom[0]);
    jrgb(js, "custom_mid", s->custom[1]);
    jrgb(js, "custom_high", s->custom[2]);
    jint(js, "window_w", &s->window_w);
    jint(js, "window_h", &s->window_h);
    const char *px_ = jfind(js, "window_x"), *py_ = jfind(js, "window_y");
    if (px_ && py_ && *px_ != 'n' && *py_ != 'n') {
        s->window_x = (int)strtol(px_, NULL, 10);
        s->window_y = (int)strtol(py_, NULL, 10);
        s->has_pos = 1;
    }
    jint(js, "hide_titlebar", &s->hide_titlebar);
    jint(js, "always_on_top", &s->always_on_top);
    jnum(js, "fs_zoom", &s->fs_zoom);
    jint(js, "fs_labels", &s->fs_labels);
    jint(js, "stereo", &s->stereo);
    jint(js, "stereo_custom", &s->stereo_custom);
    jnums(js, "layout_left", s->lay[0], 4);
    jnums(js, "layout_right", s->lay[1], 4);
    jfavs(js, s);
    jint(js, "frame_width", &s->frame_w);
    jrgb(js, "frame_color", s->frame_color);
    for (int i = 0; i < 3; i++) {
        const char *q = jfind(js, EL_KEYS[i]);
        if (q && *q == '[') {
            jrgb(js, EL_KEYS[i], s->el_col[i]);
            s->el_custom[i] = 1;
        }
    }
    jint(js, "eq_on", &s->eq_on);
    jint(js, "eq_curve", &s->eq_curve);
    jnums(js, "eq_12", s->eq12, 12);
    jnum(js, "eq_makeup", &s->eq_makeup);
    jint(js, "eq_autogain", &s->eq_autogain);
    jint(js, "route_on", &s->route_on);
    { /* "route_out": "{0.0.0.00000000}.{guid}" (kaçış gerekmez) */
        const char *q = jfind(js, "route_out");
        if (q && *q == '"') {
            char b[256];
            int n = 0;
            for (q++; *q && *q != '"' && n < 255; q++) b[n++] = *q;
            b[n] = 0;
            MultiByteToWideChar(CP_UTF8, 0, b, -1, s->route_out, 256);
            s->route_out[255] = 0;
        }
    }
    jnums(js, "eq_10", s->eq[0], 10);
    jnums(js, "eq_15", s->eq[1], 15);
    jnums(js, "eq_20", s->eq[2], 20);
    jnums(js, "eq_31", s->eq[3], 31);
    jint(js, "dock", &s->dock);
    jint(js, "color_linked", &s->color_linked);
    jnums(js, "popup_scale", s->pop_scale, 3);
    for (int i = 0; i < EQP_N; i++) {
        char k[16];
        snprintf(k, sizeof k, "eq_preset_%d", i + 1);
        s->eqp_used[i] = jnums(js, k, s->eqp[i], 13) == 13;
    }
    jstrs(js, "eq_preset_names", s->eqp_name, EQP_N);
    {
        wchar_t names[CP_N][EQP_NAME];
        memset(names, 0, sizeof names);
        jstrs(js, "color_preset_names", names, CP_N);
        for (int i = 0; i < CP_N; i++) {
            char k[24];
            double v[CP_NUMS];
            snprintf(k, sizeof k, "color_preset_%d", i + 1);
            ColorPreset *c = &s->cp[i];
            if (jnums(js, k, v, CP_NUMS) != CP_NUMS) continue;
            c->used = 1;
            c->theme = (int)v[0];
            c->frame_w = (int)v[1];
            for (int j = 0; j < 9; j++) (&c->custom[0][0])[j] = (int)v[2 + j];
            for (int j = 0; j < 3; j++) c->frame[j] = (int)v[11 + j];
            for (int j = 0; j < 3; j++) c->elc[j] = (int)v[14 + j];
            for (int j = 0; j < 9; j++) (&c->el[0][0])[j] = (int)v[17 + j];
            memcpy(c->name, names[i], sizeof c->name);
            snprintf(k, sizeof k, "color_preset_%d_look", i + 1);
            int nl = jnums(js, k, c->lk, CP_LOOK);
            c->look = nl >= 30; /* ilk sürümde pencere boyutu yoktu */
            if (nl < 32) c->lk[30] = c->lk[31] = 0;
            if (nl < 34) c->lk[32] = c->lk[33] = 0; /* etiket / kumanda boyutu yok: değiştirme */
            if (nl < 35) c->lk[34] = 0; /* menü boyutu yok: değiştirme */
            if (nl < 36) c->lk[35] = -1; /* segment kalınlığı yok: değiştirme */
            if (nl < 38) c->lk[36] = c->lk[37] = 0; /* parlaklıklar yok: değiştirme */
        }
    }
    jint(js, "language", &s->lang);
    jint(js, "player", &s->player);
    jnum(js, "label_scale", &s->label_scale);
    jnum(js, "num_scale", &s->num_scale);
    jnum(js, "menu_scale", &s->menu_scale);
    jnum(js, "segment_brightness", &s->seg_bright);
    jnum(js, "label_brightness", &s->lab_bright);
    {
        const char *q = jfind(js, "media_apps");
        if (q && *q == '[') {
            q++;
            for (int k = 0; k < 12; k++) {
                while (*q && *q != '"' && *q != ']') q++;
                if (*q != '"') break;
                q++;
                int n = 0;
                while (*q && *q != '"') {
                    if (*q == '\\' && q[1]) q++;
                    if (n < 319) s->known[k][n++] = *q;
                    q++;
                }
                s->known[k][n] = 0;
                if (*q == '"') q++;
            }
        }
    }
    {
        const char *q = jfind(js, "app_source");
        if (q && *q == '"') {
            int k = 0;
            for (q++; *q && *q != '"' && k < 63; q++)
                if (*q != '\\') s->app_src[k++] = *q;
            s->app_src[k] = 0;
        }
    }
    free(js);
    return 1;
}

static Settings settings_load(void) {
    Settings s = settings_defaults();
    wchar_t path[MAX_PATH];
    settings_path(path, MAX_PATH, L"RetroQualizer", 0);
    if (!settings_load_file(&s, path)) {
        /* ilk açılış: önceki adla (RetroAnalyzerC) ya da Python sürümüyle kaydedilmiş ayarları devral */
        settings_path(path, MAX_PATH, L"RetroAnalyzerC", 0);
        if (!settings_load_file(&s, path)) {
            settings_path(path, MAX_PATH, L"RetroAnalyzer", 0);
            if (!settings_load_file(&s, path)) {
                /* hiç ayar yok: arayüz dilini Windows dilinden seç */
                switch (PRIMARYLANGID(GetUserDefaultUILanguage())) {
                case LANG_TURKISH: s.lang = 0; break;
                case LANG_GERMAN:  s.lang = 2; break;
                case LANG_RUSSIAN: s.lang = 3; break;
                default:           s.lang = 1; break;
                }
#ifndef _WIN32
                s.fs_labels = 1; /* Pi: ekran hep tam ekran */
#endif
            }
        }
    }
    settings_validate(&s);
    return s;
}

static void settings_save(const Settings *s) {
    wchar_t path[MAX_PATH];
    settings_path(path, MAX_PATH, L"RetroQualizer", 1);
    FILE *f = _wfopen(path, L"wb");
    if (!f) return;
    const char *theme_key = s->theme == THEME_CUSTOM ? "custom" : THEMES[s->theme].key;
#define B(x) ((x) ? "true" : "false")
    fprintf(f, "{\n");
    fprintf(f, "  \"bands\": %d,\n  \"source\": \"%s\",\n  \"theme\": \"%s\",\n  \"peak_mode\": \"%s\",\n",
            s->bands, SOURCE_KEYS[s->source], theme_key, PEAK_KEYS[s->peak_mode]);
    fprintf(f, "  \"start_fullscreen\": %s,\n", B(s->start_fullscreen));
    fprintf(f, "  \"bar_width\": %d,\n  \"bar_gap\": %d,\n  \"segments\": %d,\n", s->bar_width, s->bar_gap, s->segments);
    fprintf(f, "  \"height_scale\": %.6g,\n  \"segment_gap_ratio\": %.6g,\n  \"segment_px\": %d,\n", s->height_scale,
            s->segment_gap_ratio, s->seg_px);
    fprintf(f, "  \"fft_size\": %d,\n  \"db_range\": %.6g,\n  \"gain_db\": %.6g,\n", s->fft_size, s->db_range, s->gain_db);
    fprintf(f, "  \"slope_db_per_oct\": %.6g,\n  \"attack_ms\": %.6g,\n  \"fall_speed\": %.6g,\n", s->slope_db_per_oct,
            s->attack_ms, s->fall_speed);
    fprintf(f, "  \"peak_hold_s\": %.6g,\n  \"peak_gravity\": %.6g,\n", s->peak_hold_s, s->peak_gravity);
    fprintf(f, "  \"ghost\": %.6g,\n  \"glow\": %s,\n  \"labels\": %s,\n  \"osd\": %s,\n  \"fps\": %d,\n", s->ghost,
            B(s->glow), B(s->labels), B(s->osd), s->fps);
    const char *cn[3] = {"custom_low", "custom_mid", "custom_high"};
    for (int i = 0; i < 3; i++)
        fprintf(f, "  \"%s\": [%d, %d, %d],\n", cn[i], s->custom[i][0], s->custom[i][1], s->custom[i][2]);
    fprintf(f, "  \"window_w\": %d,\n  \"window_h\": %d,\n", s->window_w, s->window_h);
    if (s->has_pos)
        fprintf(f, "  \"window_x\": %d,\n  \"window_y\": %d,\n", s->window_x, s->window_y);
    else
        fprintf(f, "  \"window_x\": null,\n  \"window_y\": null,\n");
    fprintf(f, "  \"hide_titlebar\": %s,\n  \"always_on_top\": %s,\n  \"fs_zoom\": %.6g,\n", B(s->hide_titlebar),
            B(s->always_on_top), s->fs_zoom);
    fprintf(f, "  \"fs_labels\": %s,\n  \"stereo\": %s,\n  \"stereo_custom\": %s,\n", B(s->fs_labels), B(s->stereo),
            B(s->stereo_custom));
    const char *ln[2] = {"layout_left", "layout_right"};
    for (int c = 0; c < 2; c++)
        fprintf(f, "  \"%s\": [%.4f, %.4f, %.4f, %.4f],\n", ln[c], s->lay[c][0], s->lay[c][1], s->lay[c][2], s->lay[c][3]);
    fprintf(f, "  \"favorites\": [");
    for (int i = 0; i < s->nfav; i++)
        fprintf(f, "%s[%d, %d, %d]", i ? ", " : "", s->fav[i][0], s->fav[i][1], s->fav[i][2]);
    fprintf(f, "],\n");
    fprintf(f, "  \"frame_width\": %d,\n  \"frame_color\": [%d, %d, %d],\n", s->frame_w, s->frame_color[0],
            s->frame_color[1], s->frame_color[2]);
    for (int i = 0; i < 3; i++)
        if (s->el_custom[i]) fprintf(f, "  \"%s\": [%d, %d, %d],\n", EL_KEYS[i], s->el_col[i][0], s->el_col[i][1], s->el_col[i][2]);
    fprintf(f, "  \"eq_on\": %s,\n  \"eq_curve\": %d,\n  \"eq_12\": [", B(s->eq_on), s->eq_curve);
    for (int i = 0; i < 12; i++) fprintf(f, "%s%.1f", i ? ", " : "", s->eq12[i]);
    fprintf(f, "],\n  \"eq_makeup\": %.1f,\n  \"eq_autogain\": %s,\n", s->eq_makeup, B(s->eq_autogain));
    {
        char ro[512];
        WideCharToMultiByte(CP_UTF8, 0, s->route_out, -1, ro, sizeof ro, NULL, NULL);
        for (char *c = ro; *c; c++)
            if (*c == '"' || *c == '\\') *c = '_';
        fprintf(f, "  \"route_on\": %s,\n  \"route_out\": \"%s\",\n", B(s->route_on), ro);
    }
    for (int b = 0; b < 4; b++) {
        fprintf(f, "  \"eq_%d\": [", BAND_CHOICES[b]);
        for (int i = 0; i < BAND_CHOICES[b]; i++) fprintf(f, "%s%.1f", i ? ", " : "", s->eq[b][i]);
        fprintf(f, "],\n");
    }
    fprintf(f, "  \"dock\": %s,\n  \"color_linked\": %s,\n", B(s->dock), B(s->color_linked));
    fprintf(f, "  \"player\": %s,\n", B(s->player));
    fprintf(f, "  \"label_scale\": %.2f,\n  \"num_scale\": %.2f,\n  \"menu_scale\": %.2f,\n", s->label_scale, s->num_scale, s->menu_scale);
    fprintf(f, "  \"segment_brightness\": %.2f,\n  \"label_brightness\": %.2f,\n", s->seg_bright, s->lab_bright);
    if (s->app_src[0]) fprintf(f, "  \"app_source\": \"%s\",\n", s->app_src);
    if (s->known[0][0]) {
        fprintf(f, "  \"media_apps\": [");
        for (int k = 0, first = 1; k < 12; k++) {
            if (!s->known[k][0]) continue;
            fprintf(f, "%s\"", first ? "" : ", ");
            first = 0;
            for (const char *c = s->known[k]; *c; c++) {
                if (*c == '"' || *c == '\\') fputc('\\', f);
                fputc(*c, f);
            }
            fputc('"', f);
        }
        fprintf(f, "],\n");
    }
    fprintf(f, "  \"popup_scale\": [%.3f, %.3f, %.3f],\n", s->pop_scale[0], s->pop_scale[1], s->pop_scale[2]);
    for (int i = 0; i < EQP_N; i++) {
        if (!s->eqp_used[i]) continue;
        fprintf(f, "  \"eq_preset_%d\": [", i + 1);
        for (int j = 0; j < 13; j++) fprintf(f, "%s%.1f", j ? ", " : "", s->eqp[i][j]);
        fprintf(f, "],\n");
    }
    for (int i = 0; i < CP_N; i++) {
        const ColorPreset *c = &s->cp[i];
        if (!c->used) continue;
        fprintf(f, "  \"color_preset_%d\": [%d, %d", i + 1, c->theme, c->frame_w);
        for (int j = 0; j < 9; j++) fprintf(f, ", %d", (&c->custom[0][0])[j]);
        for (int j = 0; j < 3; j++) fprintf(f, ", %d", c->frame[j]);
        for (int j = 0; j < 3; j++) fprintf(f, ", %d", c->elc[j]);
        for (int j = 0; j < 9; j++) fprintf(f, ", %d", (&c->el[0][0])[j]);
        fprintf(f, "],\n");
        if (c->look) {
            fprintf(f, "  \"color_preset_%d_look\": [", i + 1);
            for (int j = 0; j < CP_LOOK; j++) fprintf(f, "%s%.6g", j ? ", " : "", c->lk[j]);
            fprintf(f, "],\n");
        }
    }
    fprintf(f, "  \"color_preset_names\": [");
    for (int i = 0; i < CP_N; i++) {
        char u[128], e[260];
        WideCharToMultiByte(CP_UTF8, 0, s->cp[i].name, -1, u, sizeof u, NULL, NULL);
        int n = 0;
        for (const char *c = u; *c && n < 256; c++) {
            if (*c == '"' || *c == '\\') e[n++] = '\\';
            e[n++] = *c;
        }
        e[n] = 0;
        fprintf(f, "%s\"%s\"", i ? ", " : "", e);
    }
    fprintf(f, "],\n");
    fprintf(f, "  \"eq_preset_names\": [");
    for (int i = 0; i < EQP_N; i++) {
        char u[128], e[260];
        WideCharToMultiByte(CP_UTF8, 0, s->eqp_name[i], -1, u, sizeof u, NULL, NULL);
        int n = 0;
        for (const char *c = u; *c && n < 256; c++) {
            if (*c == '"' || *c == '\\') e[n++] = '\\';
            e[n++] = *c;
        }
        e[n] = 0;
        fprintf(f, "%s\"%s\"", i ? ", " : "", e);
    }
    fprintf(f, "],\n  \"language\": %d\n}\n", s->lang);
#undef B
    fclose(f);
}

/* ======================================================================
 * Spektrum: Hann penceresi -> FFT -> güç -> (bant x bin) ağırlıkları -> dB -> 0..1
 * ====================================================================== */
static const double ISO10[] = {31.5, 63, 125, 250, 500, 1000, 2000, 4000, 8000, 16000};
/* 20 bant için ISO karşılığı yok: 25 Hz'den başlayan 1/2 oktav serisi */
static const double ISO20[] = {25, 35, 50, 71, 100, 140, 200, 280, 400, 560, 800, 1100, 1600, 2200,
                               3200, 4500, 6300, 9000, 12500, 18000};
static const double ISO15[] = {25, 40, 63, 100, 160, 250, 400, 630, 1000, 1600, 2500, 4000, 6300, 10000, 16000};
static const double ISO31[] = {20, 25, 31.5, 40, 50, 63, 80, 100, 125, 160, 200, 250, 315, 400, 500, 630,
                               800, 1000, 1250, 1600, 2000, 2500, 3150, 4000, 5000, 6300, 8000, 10000,
                               12500, 16000, 20000};

typedef struct {
    int sample_rate, fft_size, n_bands_req;
    int n;                       /* gerçek bant sayısı (Nyquist altı) */
    double centers[MAXB];
    wchar_t labels[MAXB][12];
    int w_start[MAXB], w_count[MAXB];
    float *w[MAXB];
    float slope_oct[MAXB];
    float bw_hz[MAXB];      /* bant genişliği (Hz): kısa FFT'nin yeterli olup olmadığına bakılır */
    float window[FFT_MAX];
    double amp_scale, enbw;
    /* FFT çalışma alanı */
    double re[FFT_MAX], im[FFT_MAX], cosT[FFT_MAX / 2], sinT[FFT_MAX / 2];
    int rev[FFT_MAX];
    float power[FFT_MAX / 2 + 1];
} Spectrum;

static void format_freq(double f, wchar_t *out) {
    wchar_t buf[32];
    if (f >= 1000) _snwprintf(buf, 32, L"%.2f", f / 1000.0);
    else _snwprintf(buf, 32, L"%.1f", f);
    buf[31] = 0;
    /* sondaki sıfırları ve noktayı at */
    size_t l = wcslen(buf);
    if (wcschr(buf, L'.')) {
        while (l > 0 && buf[l - 1] == L'0') buf[--l] = 0;
        if (l > 0 && buf[l - 1] == L'.') buf[--l] = 0;
    }
    if (f >= 1000) wcscat(buf, L"k");
    wcsncpy(out, buf, 11);
    out[11] = 0;
}

static void spectrum_configure(Spectrum *sp, int sample_rate, int fft_size, int n_bands) {
    if (sp->sample_rate == sample_rate && sp->fft_size == fft_size && sp->n_bands_req == n_bands) return;
    sp->sample_rate = sample_rate;
    sp->fft_size = fft_size;
    sp->n_bands_req = n_bands;
    int n = fft_size;

    /* Hann penceresi (numpy.hanning ile aynı) */
    double wsum = 0, w2 = 0;
    for (int i = 0; i < n; i++) {
        double w = 0.5 - 0.5 * cos(2 * M_PI * i / (n - 1));
        sp->window[i] = (float)w;
        wsum += w;
        w2 += w * w;
    }
    sp->amp_scale = 2.0 / wsum;
    sp->enbw = n * w2 / (wsum * wsum);

    /* FFT tabloları */
    int bits = 0;
    while ((1 << bits) < n) bits++;
    for (int i = 0; i < n; i++) {
        int r = 0;
        for (int b = 0; b < bits; b++)
            if (i & (1 << b)) r |= 1 << (bits - 1 - b);
        sp->rev[i] = r;
    }
    for (int i = 0; i < n / 2; i++) {
        sp->cosT[i] = cos(2 * M_PI * i / n);
        sp->sinT[i] = -sin(2 * M_PI * i / n);
    }

    /* merkez frekansları */
    const double *src = ISO20;
    int cnt = 20;
    if (n_bands == 10) { src = ISO10; cnt = 10; }
    else if (n_bands == 15) { src = ISO15; cnt = 15; }
    else if (n_bands == 31) { src = ISO31; cnt = 31; }
    double nyq = sample_rate / 2.0;
    sp->n = 0;
    for (int i = 0; i < cnt; i++)
        if (src[i] < nyq * 0.98) sp->centers[sp->n++] = src[i];
    int nb = sp->n;
    for (int i = 0; i < nb; i++) format_freq(sp->centers[i], sp->labels[i]);

    /* bant sınırları: komşu merkezlerin geometrik ortası */
    double edges[MAXB + 1];
    double *c = sp->centers;
    for (int i = 1; i < nb; i++) edges[i] = sqrt(c[i - 1] * c[i]);
    double r0 = nb > 1 ? c[1] / c[0] : 2.0;
    double r1 = nb > 1 ? c[nb - 1] / c[nb - 2] : 2.0;
    edges[0] = c[0] / sqrt(r0);
    edges[nb] = fmin(c[nb - 1] * sqrt(r1), nyq);

    /* ağırlıklar: her bin [f-df/2, f+df/2] aralığının banda düşen oranı */
    double df = (double)sample_rate / n;
    int nbins = n / 2 + 1;
    for (int b = 0; b < MAXB; b++) {
        free(sp->w[b]);
        sp->w[b] = NULL;
        sp->w_count[b] = 0;
    }
    for (int b = 0; b < nb; b++) {
        double lo = edges[b], hi = edges[b + 1];
        int k0 = (int)floor(lo / df - 1), k1 = (int)ceil(hi / df + 1);
        k0 = clampi(k0, 0, nbins - 1);
        k1 = clampi(k1, 0, nbins - 1);
        int count = k1 - k0 + 1;
        float *w = (float *)calloc(count, sizeof(float));
        double total = 0;
        for (int k = k0; k <= k1; k++) {
            double f = k * df;
            double ov = (fmin(f + df / 2, hi) - fmax(f - df / 2, lo)) / df;
            if (ov < 0) ov = 0;
            if (f < 15.0) ov = 0; /* DC ve infrasonik bileşenleri dışla */
            w[k - k0] = (float)ov;
            total += ov;
        }
        if (total > 0 && total < 1.0) /* bin'den dar bant: interpolasyon */
            for (int k = 0; k < count; k++) w[k] = (float)(w[k] / total);
        sp->w[b] = w;
        sp->w_start[b] = k0;
        sp->w_count[b] = count;
        sp->slope_oct[b] = (float)log2(c[b] / 1000.0);
        sp->bw_hz[b] = (float)(hi - lo);
    }
}

static void fft(Spectrum *sp) {
    int n = sp->fft_size;
    double *re = sp->re, *im = sp->im;
    for (int i = 0; i < n; i++) {
        int j = sp->rev[i];
        if (j > i) {
            double t = re[i]; re[i] = re[j]; re[j] = t;
            t = im[i]; im[i] = im[j]; im[j] = t;
        }
    }
    for (int len = 2; len <= n; len <<= 1) {
        int half = len >> 1, step = n / len;
        for (int i = 0; i < n; i += len) {
            for (int j = 0; j < half; j++) {
                double wr = sp->cosT[j * step], wi = sp->sinT[j * step];
                int a = i + j, b = a + half;
                double xr = re[b] * wr - im[b] * wi;
                double xi = re[b] * wi + im[b] * wr;
                re[b] = re[a] - xr; im[b] = im[a] - xi;
                re[a] += xr; im[a] += xi;
            }
        }
    }
}

/* samples: fft_size uzunluğunda mono. out: 0..1 seviyeler */
static void spectrum_process(Spectrum *sp, const float *samples, double gain_db, double db_range, double slope,
                             float *out) {
    int n = sp->fft_size;
    for (int i = 0; i < n; i++) {
        sp->re[i] = samples[i] * sp->window[i];
        sp->im[i] = 0;
    }
    fft(sp);
    for (int k = 0; k <= n / 2; k++) {
        double mag = sqrt(sp->re[k] * sp->re[k] + sp->im[k] * sp->im[k]) * sp->amp_scale;
        sp->power[k] = (float)(mag * mag / sp->enbw);
    }
    for (int b = 0; b < sp->n; b++) {
        double bp = 0;
        const float *w = sp->w[b];
        const float *p = sp->power + sp->w_start[b];
        for (int k = 0; k < sp->w_count[b]; k++) bp += w[k] * p[k];
        double db = 10.0 * log10(bp + 1e-14) + gain_db + slope * sp->slope_oct[b];
        out[b] = (float)clampd((db + db_range) / db_range, 0.0, 1.0);
    }
}

/* ======================================================================
 * Bar balistiği + tepe göstergesi
 * ====================================================================== */
/* [kanal][bant]: kanal 0 = mono / sol, 1 = sağ */
static float g_level[2][MAXB], g_peak_pos[2][MAXB], g_peak_vel[2][MAXB], g_peak_hold[2][MAXB];

static void ballistics_update(int c, const float *target, int n, double dt, double attack_ms, double fall_speed) {
    double a = 1.0 - exp(-dt / fmax(attack_ms / 1000.0, 1e-4));
    float *lv = g_level[c];
    for (int i = 0; i < n; i++) {
        if (target[i] > lv[i]) lv[i] += (float)((target[i] - lv[i]) * a);
        else lv[i] = (float)fmax(target[i], lv[i] - fall_speed * dt);
    }
}

static void peaks_reset(void) {
    memset(g_peak_pos, 0, sizeof g_peak_pos);
    memset(g_peak_vel, 0, sizeof g_peak_vel);
    memset(g_peak_hold, 0, sizeof g_peak_hold);
}

static void peaks_update(int c, int n, double dt, int mode, double hold_s, double gravity) {
    const float *lv = g_level[c];
    float *g_peak_pos_ = g_peak_pos[c], *g_peak_vel_ = g_peak_vel[c], *g_peak_hold_ = g_peak_hold[c];
#define g_peak_pos g_peak_pos_
#define g_peak_vel g_peak_vel_
#define g_peak_hold g_peak_hold_
    for (int i = 0; i < n; i++) {
        if (mode == PEAK_CONT) {
            if (lv[i] > g_peak_pos[i]) g_peak_pos[i] = lv[i];
            g_peak_vel[i] = 0;
            continue;
        }
        if (lv[i] >= g_peak_pos[i]) {
            g_peak_pos[i] = lv[i];
            g_peak_vel[i] = 0;
            g_peak_hold[i] = (float)hold_s;
        } else {
            g_peak_hold[i] -= (float)dt;
            if (g_peak_hold[i] <= 0) {
                g_peak_vel[i] += (float)(gravity * dt); /* yer çekimi: hız artar */
                g_peak_pos[i] -= (float)(g_peak_vel[i] * dt);
            }
            if (g_peak_pos[i] < lv[i]) g_peak_pos[i] = lv[i]; /* tepe barın altına inmez */
        }
    }
#undef g_peak_pos
#undef g_peak_vel
#undef g_peak_hold
}

/* ======================================================================
 * Ses kaynakları: WASAPI (loopback / mikrofon) ve demo sinyali
 * ====================================================================== */
#ifdef _WIN32
static const GUID MY_CLSID_MMDeviceEnumerator = {0xBCDE0395, 0xE52F, 0x467C, {0x8E, 0x3D, 0xC4, 0x57, 0x92, 0x91, 0x69, 0x2E}};
static const GUID MY_IID_IMMDeviceEnumerator = {0xA95664D2, 0x9614, 0x4F35, {0xA7, 0x46, 0xDE, 0x8D, 0xB6, 0x36, 0x17, 0xE6}};
static const GUID MY_IID_IAudioClient = {0x1CB9AD4C, 0xDBFA, 0x4C32, {0xB1, 0x78, 0xC2, 0xF5, 0x68, 0xA7, 0x03, 0xB2}};
static const GUID MY_IID_IAudioCaptureClient = {0xC8ADBD64, 0xE71E, 0x48A0, {0xA4, 0xDE, 0x18, 0x5C, 0x39, 0x5C, 0xD3, 0x17}};
static const GUID MY_SUBTYPE_FLOAT = {0x00000003, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71}};
static const PROPERTYKEY MY_PKEY_FriendlyName = {{0xA45C254E, 0xDF1C, 0x4EFD, {0x80, 0x20, 0x67, 0xD1, 0x46, 0xA8, 0x50, 0xE0}}, 14};

#define SILENCE_TIMEOUT 0.15 /* bu süre veri gelmezse sessizlik kabul edilir */

static LARGE_INTEGER g_qpf;
static double now_s(void) {
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return (double)t.QuadPart / (double)g_qpf.QuadPart;
}

typedef struct {
    int kind;
    volatile LONG sample_rate;
    wchar_t name[128];
    volatile LONG target_pid; /* loopback: 0 = sistemin tüm sesi, değilse yalnızca bu işlem ağacı */
    wchar_t app_name[64];
    float ring[3][RING]; /* 0 = mono (tüm kanalların ortalaması), 1 = sol, 2 = sağ */
    int pos;
    volatile double last_write;
    CRITICAL_SECTION cs;
    HANDLE thread, ready;
    volatile LONG stop;
    HRESULT init_hr;
    float tmp[3][8192];
    /* demo */
    double t0;
    uint32_t rng;
} Audio;

static Audio g_audio;

static void ring_write(Audio *a, int n) {
    EnterCriticalSection(&a->cs);
    for (int i = 0; i < n; i++) {
        a->ring[0][a->pos] = a->tmp[0][i];
        a->ring[1][a->pos] = a->tmp[1][i];
        a->ring[2][a->pos] = a->tmp[2][i];
        a->pos = (a->pos + 1) & (RING - 1);
    }
    a->last_write = now_s();
    LeaveCriticalSection(&a->cs);
}

static void ring_latest(Audio *a, int ch, float *out, int n) {
    /* WASAPI loopback hiçbir şey çalmıyorken paket göndermez; tamponda kalan
       son ses "donmasın" diye sessizlik döndürülür */
    if (now_s() - a->last_write > SILENCE_TIMEOUT) {
        memset(out, 0, n * sizeof(float));
        return;
    }
    EnterCriticalSection(&a->cs);
    int p = (a->pos - n) & (RING - 1);
    const float *r = a->ring[ch];
    for (int i = 0; i < n; i++) out[i] = r[(p + i) & (RING - 1)];
    LeaveCriticalSection(&a->cs);
}

static void get_default_id(IMMDeviceEnumerator *en, int kind, wchar_t *out, size_t n) {
    IMMDevice *dev = NULL;
    out[0] = 0;
    if (SUCCEEDED(IMMDeviceEnumerator_GetDefaultAudioEndpoint(en, kind == SRC_LOOPBACK ? eRender : eCapture, eConsole, &dev))) {
        LPWSTR id = NULL;
        if (SUCCEEDED(IMMDevice_GetId(dev, &id)) && id) {
            wcsncpy(out, id, n - 1);
            out[n - 1] = 0;
            CoTaskMemFree(id);
        }
        IMMDevice_Release(dev);
    }
}

/* Tek uygulamanın sesi: işlem loopback'i (Windows 10 2004+). ActivateAudioInterfaceAsync tamamlanma
   nesnesi C ile elle yazılır; IAgileObject da döndürülür ki MTA'dan çağrılabilsin */
typedef struct { DWORD TargetProcessId; int ProcessLoopbackMode; } RqPlbParams;
typedef struct { int ActivationType; RqPlbParams p; } RqActParams;
typedef HRESULT(WINAPI *PFN_AAIA)(LPCWSTR, REFIID, PROPVARIANT *, IActivateAudioInterfaceCompletionHandler *,
                                  IActivateAudioInterfaceAsyncOperation **);
static const GUID MY_IID_IAAICompletion = {0x41d949ab, 0x9862, 0x444a, {0x80, 0xf6, 0xc2, 0x61, 0x33, 0x4d, 0xa5, 0xeb}};
static const GUID MY_IID_IAgileObject = {0x94ea2b94, 0xe9cc, 0x49e0, {0xc0, 0xff, 0xee, 0x64, 0xca, 0x8f, 0x5b, 0x90}};
static const GUID MY_IID_IUnknown = {0x00000000, 0x0000, 0x0000, {0xC0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46}};
typedef struct { IActivateAudioInterfaceCompletionHandler iface; volatile LONG ref; HANDLE done; } PlbHandler;
static HRESULT STDMETHODCALLTYPE plb_qi(IActivateAudioInterfaceCompletionHandler *t, REFIID r, void **o) {
    if (IsEqualGUID(r, &MY_IID_IUnknown) || IsEqualGUID(r, &MY_IID_IAAICompletion) || IsEqualGUID(r, &MY_IID_IAgileObject)) {
        *o = t;
        t->lpVtbl->AddRef(t);
        return S_OK;
    }
    *o = NULL;
    return E_NOINTERFACE;
}
static ULONG STDMETHODCALLTYPE plb_addref(IActivateAudioInterfaceCompletionHandler *t) {
    return (ULONG)InterlockedIncrement(&((PlbHandler *)t)->ref);
}
static ULONG STDMETHODCALLTYPE plb_release(IActivateAudioInterfaceCompletionHandler *t) {
    PlbHandler *h = (PlbHandler *)t;
    LONG r = InterlockedDecrement(&h->ref);
    if (r == 0) {
        CloseHandle(h->done);
        free(h);
    }
    return (ULONG)r;
}
static HRESULT STDMETHODCALLTYPE plb_completed(IActivateAudioInterfaceCompletionHandler *t, IActivateAudioInterfaceAsyncOperation *op) {
    (void)op;
    SetEvent(((PlbHandler *)t)->done);
    return S_OK;
}
static IActivateAudioInterfaceCompletionHandlerVtbl PLB_VT = {plb_qi, plb_addref, plb_release, plb_completed};

static HRESULT proc_loopback_client(DWORD pid, IAudioClient **out) {
    static PFN_AAIA fn;
    *out = NULL;
    if (!fn) {
        HMODULE m = LoadLibraryW(L"Mmdevapi.dll");
        if (m) fn = (PFN_AAIA)(void *)GetProcAddress(m, "ActivateAudioInterfaceAsync");
    }
    if (!fn) return E_NOTIMPL;
    RqActParams ap = {1 /* PROCESS_LOOPBACK */, {pid, 0 /* INCLUDE_TARGET_PROCESS_TREE */}};
    PROPVARIANT pv;
    PropVariantInit(&pv);
    pv.vt = VT_BLOB;
    pv.blob.cbSize = sizeof ap;
    pv.blob.pBlobData = (BYTE *)&ap;
    PlbHandler *h = (PlbHandler *)calloc(1, sizeof *h);
    if (!h) return E_OUTOFMEMORY;
    h->iface.lpVtbl = &PLB_VT;
    h->ref = 1;
    h->done = CreateEventW(NULL, TRUE, FALSE, NULL);
    IActivateAudioInterfaceAsyncOperation *op = NULL;
    HRESULT hr = fn(L"VAD\\Process_Loopback", &MY_IID_IAudioClient, &pv, &h->iface, &op);
    if (SUCCEEDED(hr)) {
        if (WaitForSingleObject(h->done, 3000) != WAIT_OBJECT_0) hr = E_FAIL;
        else {
            HRESULT ar = E_FAIL;
            IUnknown *u = NULL;
            hr = IActivateAudioInterfaceAsyncOperation_GetActivateResult(op, &ar, &u);
            if (SUCCEEDED(hr)) hr = ar;
            if (SUCCEEDED(hr) && u) hr = IUnknown_QueryInterface(u, &MY_IID_IAudioClient, (void **)out);
            if (u) IUnknown_Release(u);
        }
    }
    if (op) IActivateAudioInterfaceAsyncOperation_Release(op);
    h->iface.lpVtbl->Release(&h->iface);
    return hr;
}

static int pid_alive(DWORD pid) {
    HANDLE ph = OpenProcess(SYNCHRONIZE, FALSE, pid);
    if (!ph) return GetLastError() == ERROR_ACCESS_DENIED;
    int alive = WaitForSingleObject(ph, 0) == WAIT_TIMEOUT;
    CloseHandle(ph);
    return alive;
}

/* analizör girişi için ses düzeyi telafisi: Windows ses düzeyi yazılımla uygulanıyorsa loopback
   sesi kısılmış gelir; analiz ses düzeyinden bağımsız olsun diye geri yükseltilir (xvol_tick).
   Çizimde uygulanır (frame_update); yakalanan ses ve CLIP ölçümü ham kalır. */
static volatile float g_an_gain = 1.0f;

/* Bir yakalama oturumu: aç, veri oku; hata / varsayılan cihaz değişimi / durdurma ile döner */
static HRESULT run_capture(Audio *a, int first) {
    IMMDeviceEnumerator *en = NULL;
    IMMDevice *dev = NULL;
    IAudioClient *ac = NULL;
    IAudioCaptureClient *cc = NULL;
    WAVEFORMATEX *wf = NULL;
    wchar_t cur_id[512], chk_id[512];
    int loop = a->kind == SRC_LOOPBACK;
    DWORD tpid = loop ? (DWORD)a->target_pid : 0;
    HANDLE evt = NULL;
    HRESULT hr;
    if (tpid) { /* yalnızca seçilen uygulama (ve alt işlemleri) */
        hr = proc_loopback_client(tpid, &ac);
        if (FAILED(hr)) goto done;
        wf = (WAVEFORMATEX *)CoTaskMemAlloc(sizeof(WAVEFORMATEX));
        if (!wf) { hr = E_OUTOFMEMORY; goto done; }
        memset(wf, 0, sizeof *wf);
        wf->wFormatTag = WAVE_FORMAT_PCM;
        wf->nChannels = 2;
        wf->nSamplesPerSec = 48000;
        wf->wBitsPerSample = 16;
        wf->nBlockAlign = 4;
        wf->nAvgBytesPerSec = 48000 * 4;
        evt = CreateEventW(NULL, FALSE, FALSE, NULL);
        hr = IAudioClient_Initialize(ac, AUDCLNT_SHAREMODE_SHARED,
                                     AUDCLNT_STREAMFLAGS_LOOPBACK | AUDCLNT_STREAMFLAGS_EVENTCALLBACK | 0x80000000 /* AUTOCONVERTPCM */ |
                                         0x08000000 /* SRC_DEFAULT_QUALITY */,
                                     200000, 0, wf, NULL);
        if (FAILED(hr)) goto done;
        hr = IAudioClient_SetEventHandle(ac, evt);
        if (FAILED(hr)) goto done;
        wcsncpy(a->name, a->app_name[0] ? a->app_name : L"App", 127);
        a->name[127] = 0;
        goto have_client;
    }
    hr = CoCreateInstance(&MY_CLSID_MMDeviceEnumerator, NULL, CLSCTX_ALL, &MY_IID_IMMDeviceEnumerator, (void **)&en);
    if (FAILED(hr)) goto done;
    hr = IMMDeviceEnumerator_GetDefaultAudioEndpoint(en, loop ? eRender : eCapture, eConsole, &dev);
    if (FAILED(hr)) goto done;
    get_default_id(en, a->kind, cur_id, 512);

    IPropertyStore *ps = NULL;
    if (SUCCEEDED(IMMDevice_OpenPropertyStore(dev, STGM_READ, &ps))) {
        PROPVARIANT pv;
        PropVariantInit(&pv);
        if (SUCCEEDED(IPropertyStore_GetValue(ps, &MY_PKEY_FriendlyName, &pv)) && pv.vt == VT_LPWSTR && pv.pwszVal) {
            wcsncpy(a->name, pv.pwszVal, 127);
            a->name[127] = 0;
        }
        PropVariantClear(&pv);
        IPropertyStore_Release(ps);
    }

    hr = IMMDevice_Activate(dev, &MY_IID_IAudioClient, CLSCTX_ALL, NULL, (void **)&ac);
    if (FAILED(hr)) goto done;
    hr = IAudioClient_GetMixFormat(ac, &wf);
    if (FAILED(hr)) goto done;
    hr = IAudioClient_Initialize(ac, AUDCLNT_SHAREMODE_SHARED, loop ? AUDCLNT_STREAMFLAGS_LOOPBACK : 0, 1000000, 0, wf, NULL);
    if (FAILED(hr)) goto done;
have_client:
    hr = IAudioClient_GetService(ac, &MY_IID_IAudioCaptureClient, (void **)&cc);
    if (FAILED(hr)) goto done;

    int ch = wf->nChannels < 1 ? 1 : wf->nChannels;
    int bits = wf->wBitsPerSample;
    int is_float = wf->wFormatTag == WAVE_FORMAT_IEEE_FLOAT;
    if (wf->wFormatTag == WAVE_FORMAT_EXTENSIBLE && wf->cbSize >= 22) {
        const GUID *sub = (const GUID *)((const BYTE *)wf + 24);
        is_float = IsEqualGUID(sub, &MY_SUBTYPE_FLOAT);
    }
    int bps = wf->nBlockAlign / ch; /* kanal başına bayt */

    hr = IAudioClient_Start(ac);
    if (FAILED(hr)) goto done;
    InterlockedExchange(&a->sample_rate, (LONG)wf->nSamplesPerSec);
    if (first) {
        a->init_hr = S_OK;
        SetEvent(a->ready);
    }

    double last_check = now_s();
    while (!a->stop) {
        if (evt) WaitForSingleObject(evt, 20);
        else Sleep(4);
        UINT32 pk = 0;
        hr = IAudioCaptureClient_GetNextPacketSize(cc, &pk);
        if (FAILED(hr)) break;
        while (pk > 0 && !a->stop) {
            BYTE *data;
            UINT32 frames;
            DWORD flags;
            hr = IAudioCaptureClient_GetBuffer(cc, &data, &frames, &flags, NULL, NULL);
            if (FAILED(hr)) goto done;
            UINT32 done_f = 0;
            while (done_f < frames) {
                int m = (int)(frames - done_f);
                if (m > 8192) m = 8192;
                if (flags & AUDCLNT_BUFFERFLAGS_SILENT) {
                    for (int c = 0; c < 3; c++) memset(a->tmp[c], 0, m * sizeof(float));
                } else {
                    const BYTE *base = data + (size_t)done_f * wf->nBlockAlign;
                    for (int i = 0; i < m; i++) {
                        const BYTE *fr = base + (size_t)i * wf->nBlockAlign;
                        double acc = 0, left = 0, right = 0;
                        for (int c = 0; c < ch; c++) {
                            const BYTE *s = fr + c * bps;
                            double v;
                            if (is_float && bps == 4) v = *(const float *)s;
                            else if (is_float && bps == 8) v = *(const double *)s;
                            else if (bps == 2) v = *(const int16_t *)s / 32768.0;
                            else if (bps == 3) v = (int32_t)(((uint32_t)s[0] << 8) | ((uint32_t)s[1] << 16) | ((uint32_t)s[2] << 24)) / 2147483648.0;
                            else if (bps == 4) v = *(const int32_t *)s / 2147483648.0;
                            else v = 0;
                            acc += v;
                            if (c == 0) left = v;
                            if (c == 1) right = v;
                        }
                        if (ch == 1) right = left;
                        a->tmp[0][i] = (float)(acc / ch);
                        a->tmp[1][i] = (float)left;
                        a->tmp[2][i] = (float)right;
                    }
                    (void)bits;
                }
                ring_write(a, m);
                done_f += m;
            }
            IAudioCaptureClient_ReleaseBuffer(cc, frames);
            hr = IAudioCaptureClient_GetNextPacketSize(cc, &pk);
            if (FAILED(hr)) goto done;
        }
        /* varsayılan cihaz değiştiyse (ör. kulaklık takıldı) yeniden aç */
        if (now_s() - last_check > 1.0) {
            last_check = now_s();
            if (tpid) { /* uygulama kapandıysa sistem sesine dön */
                if (!pid_alive(tpid)) {
                    InterlockedExchange(&a->target_pid, 0);
                    hr = S_FALSE;
                    break;
                }
                continue;
            }
            get_default_id(en, a->kind, chk_id, 512);
            if (chk_id[0] && wcscmp(chk_id, cur_id) != 0) {
                hr = S_FALSE;
                break;
            }
        }
    }
done:
    if (first && FAILED(hr)) {
        a->init_hr = hr;
        SetEvent(a->ready);
    }
    if (ac) IAudioClient_Stop(ac);
    if (cc) IAudioCaptureClient_Release(cc);
    if (ac) IAudioClient_Release(ac);
    if (wf) CoTaskMemFree(wf);
    if (evt) CloseHandle(evt);
    if (dev) IMMDevice_Release(dev);
    if (en) IMMDeviceEnumerator_Release(en);
    return hr;
}

static DWORD WINAPI capture_thread(LPVOID p) {
    Audio *a = (Audio *)p;
    CoInitializeEx(NULL, COINIT_MULTITHREADED);
    int first = 1;
    while (!a->stop) {
        HRESULT hr = run_capture(a, first);
        if (first && FAILED(hr)) break;
        first = 0;
        for (int i = 0; i < 50 && !a->stop; i++) Sleep(10); /* yeniden denemeden önce kısa bekleme */
    }
    CoUninitialize();
    return 0;
}

static void audio_stop(Audio *a) {
    if (a->thread) {
        InterlockedExchange(&a->stop, 1);
        WaitForSingleObject(a->thread, 3000);
        CloseHandle(a->thread);
        a->thread = NULL;
    }
    if (a->ready) {
        CloseHandle(a->ready);
        a->ready = NULL;
    }
}

/* İstenen kaynağı açar; başarısızsa 0 döner */
static int audio_open(Audio *a, int kind) {
    audio_stop(a);
    a->kind = kind;
    a->stop = 0;
    a->pos = 0;
    a->last_write = -100;
    memset(a->ring, 0, sizeof a->ring);
    a->sample_rate = 48000;
    if (kind == SRC_DEMO) {
        wcscpy(a->name, L"Sentetik demo");
        a->t0 = now_s();
        a->rng = 7;
        return 1;
    }
    wcscpy(a->name, kind == SRC_LOOPBACK ? L"Loopback" : L"Mikrofon");
    a->init_hr = E_FAIL;
    a->ready = CreateEventW(NULL, TRUE, FALSE, NULL);
    a->thread = CreateThread(NULL, 0, capture_thread, a, 0, NULL);
    if (!a->thread) return 0;
    if (WaitForSingleObject(a->ready, 5000) != WAIT_OBJECT_0 || FAILED(a->init_hr)) {
        audio_stop(a);
        return 0;
    }
    return 1;
}
#else
#include "linux_audio.inc"
#endif

static double g_agc_lvl = -1000; /* OTO SEVİYE: müziğin yavaş izlenen RMS düzeyi (dBFS) */

static double demo_noise(Audio *a) {
    a->rng ^= a->rng << 13;
    a->rng ^= a->rng >> 17;
    a->rng ^= a->rng << 5;
    return ((a->rng & 0xFFFFFF) / 16777216.0 - 0.5) * 3.4641; /* ~birim varyans */
}

/* 120 BPM davul + bas + akor + hi-hat + frekans taraması.
   ch 0 = mono (Python sürümüyle aynı), 1/2 = sol/sağ: hi-hat sağda, tarama kanallar arasında gezinir */
static void demo_read(Audio *a, int ch, float *out, int n) {
    static const double notes[8] = {55.0, 55.0, 65.4, 49.0, 73.4, 65.4, 55.0, 41.2};
    static const double chord_f[5] = {220.0, 261.6, 329.6, 392.0, 523.3};
    const double sr = 48000.0, beat = 0.5;
    double now = now_s() - a->t0;
    double prev = demo_noise(a);
    for (int i = 0; i < n; i++) {
        double t = now - (n - 1 - i) / sr;
        double tb = fmod(t, beat);
        if (tb < 0) tb += beat;
        double kphase = 2 * M_PI * (45 * tb + 65 * (1 - exp(-tb * 25)) / 25);
        double kick = sin(kphase) * exp(-tb * 9) * 0.9;
        int idx = ((int)floor(t / beat)) & 7;
        double bass = sin(2 * M_PI * notes[idx] * t) * 0.35 * (0.6 + 0.4 * exp(-tb * 4));
        double chord = 0;
        for (int k = 0; k < 5; k++) chord += sin(2 * M_PI * chord_f[k] * t);
        chord *= 0.05 * (0.7 + 0.3 * sin(2 * M_PI * 0.25 * t));
        double th = fmod(t, beat / 2);
        if (th < 0) th += beat / 2;
        double nz = demo_noise(a);
        double hat = (nz - prev) * exp(-th * 40) * 0.12;
        prev = nz;
        double st = fmod(t, 8.0) / 8.0;
        if (st < 0) st += 1;
        double sweep = sin(2 * M_PI * 100 * 8.0 * (pow(120, st) - 1) / log(120)) * 0.06;
        if (ch == 0) {
            out[i] = (float)(kick + bass + chord + hat + sweep);
        } else {
            double pan = 0.5 + 0.5 * sin(2 * M_PI * t / 6.0); /* 0 = sol, 1 = sağ */
            double k = ch == 1 ? 1.0 - pan : pan;
            double hk = ch == 1 ? 0.35 : 1.4, ck = ch == 1 ? 1.4 : 0.6;
            out[i] = (float)(kick + bass + chord * ck + hat * hk + sweep * 2.0 * k);
        }
    }
}

static void audio_read(Audio *a, int ch, float *out, int n) {
    if (a->kind == SRC_DEMO) demo_read(a, ch, out, n);
    else ring_latest(a, ch, out, n);
}

/* ======================================================================
 * Piksel tamponu ve çizim yardımcıları
 * ====================================================================== */
typedef struct { int w, h; uint32_t *p; } Buf;

static void buf_alloc(Buf *b, int w, int h) {
    free(b->p);
    b->w = w < 1 ? 1 : w;
    b->h = h < 1 ? 1 : h;
    b->p = (uint32_t *)calloc((size_t)b->w * b->h, 4);
}

static int clip_rect(const Buf *b, int *x, int *y, int *w, int *h) {
    if (*x < 0) { *w += *x; *x = 0; }
    if (*y < 0) { *h += *y; *y = 0; }
    if (*x + *w > b->w) *w = b->w - *x;
    if (*y + *h > b->h) *h = b->h - *y;
    return *w > 0 && *h > 0;
}

static void fill_rect(Buf *b, int x, int y, int w, int h, uint32_t c) {
    if (!clip_rect(b, &x, &y, &w, &h)) return;
    for (int j = 0; j < h; j++) {
        uint32_t *row = b->p + (size_t)(y + j) * b->w + x;
        for (int i = 0; i < w; i++) row[i] = c;
    }
}

/* köşeleri 1 px kırpılmış dikdörtgen (pygame border_radius=1 karşılığı) */
static void fill_rect_round(Buf *b, int x, int y, int w, int h, uint32_t c, int round) {
    if (!round || w < 3 || h < 3) { fill_rect(b, x, y, w, h, c); return; }
    fill_rect(b, x + 1, y, w - 2, 1, c);
    fill_rect(b, x, y + 1, w, h - 2, c);
    fill_rect(b, x + 1, y + h - 1, w - 2, 1, c);
}

static void rect_outline(Buf *b, int x, int y, int w, int h, uint32_t c, int t) {
    fill_rect(b, x, y, w, t, c);
    fill_rect(b, x, y + h - t, w, t, c);
    fill_rect(b, x, y, t, h, c);
    fill_rect(b, x + w - t, y, t, h, c);
}

/* px = px * mul/256 + add (yarı saydam koyu panel) */
static void shade_rect(Buf *b, int x, int y, int w, int h, int mul, int add) {
    if (!clip_rect(b, &x, &y, &w, &h)) return;
    for (int j = 0; j < h; j++) {
        uint32_t *row = b->p + (size_t)(y + j) * b->w + x;
        for (int i = 0; i < w; i++) {
            uint32_t v = row[i];
            int r = ((v >> 16) & 255) * mul / 256 + add;
            int g = ((v >> 8) & 255) * mul / 256 + add;
            int bl = (v & 255) * mul / 256 + add;
            row[i] = ((uint32_t)(r > 255 ? 255 : r) << 16) | ((uint32_t)(g > 255 ? 255 : g) << 8) | (uint32_t)(bl > 255 ? 255 : bl);
        }
    }
}

/* src(sx,sy,w,h) -> dst(dx,dy); add=1 ise doygun toplama (parlama) */
static void blit(Buf *dst, int dx, int dy, const Buf *src, int sx, int sy, int w, int h, int add) {
    if (sx < 0) { w += sx; dx -= sx; sx = 0; }
    if (sy < 0) { h += sy; dy -= sy; sy = 0; }
    if (sx + w > src->w) w = src->w - sx;
    if (sy + h > src->h) h = src->h - sy;
    if (dx < 0) { w += dx; sx -= dx; dx = 0; }
    if (dy < 0) { h += dy; sy -= dy; dy = 0; }
    if (dx + w > dst->w) w = dst->w - dx;
    if (dy + h > dst->h) h = dst->h - dy;
    if (w <= 0 || h <= 0) return;
    for (int j = 0; j < h; j++) {
        uint32_t *d = dst->p + (size_t)(dy + j) * dst->w + dx;
        const uint32_t *s = src->p + (size_t)(sy + j) * src->w + sx;
        if (!add) {
            memcpy(d, s, (size_t)w * 4);
        } else {
            int i = 0;
#if defined(_WIN32) || defined(__SSE2__)
            /* SSE2: 4 pikseli tek komutta doygun topla */
            for (; i + 4 <= w; i += 4) {
                __m128i va = _mm_loadu_si128((const __m128i *)(d + i));
                __m128i vc = _mm_loadu_si128((const __m128i *)(s + i));
                _mm_storeu_si128((__m128i *)(d + i), _mm_adds_epu8(va, vc));
            }
#elif defined(__ARM_NEON) || defined(__ARM_NEON__)
            /* NEON (Raspberry Pi): 4 pikseli tek komutta doygun topla */
            for (; i + 4 <= w; i += 4)
                vst1q_u8((uint8_t *)(d + i), vqaddq_u8(vld1q_u8((const uint8_t *)(d + i)), vld1q_u8((const uint8_t *)(s + i))));
#endif
            for (; i < w; i++) {
                uint32_t a = d[i], c = s[i];
                if (!c) continue;
                uint32_t r = ((a >> 16) & 255) + ((c >> 16) & 255);
                uint32_t g = ((a >> 8) & 255) + ((c >> 8) & 255);
                uint32_t bl = (a & 255) + (c & 255);
                d[i] = ((r > 255 ? 255 : r) << 16) | ((g > 255 ? 255 : g) << 8) | (bl > 255 ? 255 : bl);
            }
        }
    }
}

/* ayrılabilir kutu bulanıklığı (radius r), kenar dışı siyah */
static void box_blur(Buf *b, int r) {
    int w = b->w, h = b->h, n = w > h ? w : h;
    int *tr = (int *)malloc(n * sizeof(int) * 3);
    int div = 2 * r + 1;
    for (int pass = 0; pass < 2; pass++) {
        int len = pass == 0 ? w : h, lines = pass == 0 ? h : w;
        for (int l = 0; l < lines; l++) {
            for (int i = 0; i < len; i++) {
                uint32_t v = pass == 0 ? b->p[(size_t)l * w + i] : b->p[(size_t)i * w + l];
                tr[i * 3] = (v >> 16) & 255;
                tr[i * 3 + 1] = (v >> 8) & 255;
                tr[i * 3 + 2] = v & 255;
            }
            int sr = 0, sg = 0, sb = 0;
            for (int i = -r; i <= r; i++)
                if (i >= 0 && i < len) { sr += tr[i * 3]; sg += tr[i * 3 + 1]; sb += tr[i * 3 + 2]; }
            for (int i = 0; i < len; i++) {
                uint32_t v = ((uint32_t)(sr / div) << 16) | ((uint32_t)(sg / div) << 8) | (uint32_t)(sb / div);
                if (pass == 0) b->p[(size_t)l * w + i] = v;
                else b->p[(size_t)i * w + l] = v;
                int o = i - r, in = i + r + 1;
                if (o >= 0) { sr -= tr[o * 3]; sg -= tr[o * 3 + 1]; sb -= tr[o * 3 + 2]; }
                if (in < len) { sr += tr[in * 3]; sg += tr[in * 3 + 1]; sb += tr[in * 3 + 2]; }
            }
        }
    }
    free(tr);
}

#ifdef _WIN32
/* --- DIB arka tamponu (GDI ile yazı yazılabilen piksel tamponu) --- */
typedef struct { HDC dc; HBITMAP bmp, old; Buf b; } Dib;

static void dib_create(Dib *d, int w, int h) {
    if (d->dc) {
        SelectObject(d->dc, d->old);
        DeleteObject(d->bmp);
        DeleteDC(d->dc);
    }
    memset(d, 0, sizeof *d);
    if (w < 1) w = 1;
    if (h < 1) h = 1;
    BITMAPINFO bi;
    memset(&bi, 0, sizeof bi);
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = w;
    bi.bmiHeader.biHeight = -h; /* yukarıdan aşağı */
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    void *bits = NULL;
    d->dc = CreateCompatibleDC(NULL);
    d->bmp = CreateDIBSection(d->dc, &bi, DIB_RGB_COLORS, &bits, NULL, 0);
    d->old = (HBITMAP)SelectObject(d->dc, d->bmp);
    d->b.w = w;
    d->b.h = h;
    d->b.p = (uint32_t *)bits;
    SetBkMode(d->dc, TRANSPARENT);
    SetTextAlign(d->dc, TA_TOP | TA_LEFT);
}

static HFONT make_font(int size, int bold) {
    return CreateFontW(-size, 0, 0, 0, bold ? FW_BOLD : FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, OUT_TT_PRECIS,
                       CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY, FIXED_PITCH | FF_MODERN, L"Consolas");
}


/* ======================================================================
 * Analizör yazıları (etiket, frekans, dB, başlık, göstergeler): GDI'nin
 * hinting'li küçük boyutlarda harf biçimini bozmasın diye Consolas'ı
 * stb_truetype ile tam hedef boyutta (ondalıklı piksel) rasterleştiriyoruz.
 * Böylece pencere hangi boyutta olursa olsun harfler aynı biçimde ve net kalır.
 * Consolas dosyası bulunamazsa eski GDI çizimine düşülür.
 * ====================================================================== */
#define STB_TRUETYPE_IMPLEMENTATION
#define STBTT_STATIC
#include "stb_truetype.h"

typedef struct { unsigned char *data; stbtt_fontinfo info; int ok; } WTTF;
static WTTF g_wttf[2];
static int g_wttf_tried;

static int wttf_load(WTTF *t, const wchar_t *name) {
    wchar_t path[MAX_PATH];
    UINT n = GetWindowsDirectoryW(path, MAX_PATH);
    if (!n || n > MAX_PATH - 40) return 0;
    _snwprintf(path + n, MAX_PATH - n, L"\\Fonts\\%ls", name);
    path[MAX_PATH - 1] = 0;
    FILE *f = _wfopen(path, L"rb");
    if (!f) return 0;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz <= 0) { fclose(f); return 0; }
    t->data = (unsigned char *)malloc(sz);
    if (t->data && fread(t->data, 1, sz, f) == (size_t)sz &&
        stbtt_InitFont(&t->info, t->data, stbtt_GetFontOffsetForIndex(t->data, 0))) {
        fclose(f);
        t->ok = 1;
        return 1;
    }
    fclose(f);
    free(t->data);
    t->data = NULL;
    return 0;
}
static void wttf_init(void) {
    if (g_wttf_tried) return;
    g_wttf_tried = 1;
    wttf_load(&g_wttf[0], L"consola.ttf");
    if (!wttf_load(&g_wttf[1], L"consolab.ttf") && g_wttf[0].ok) g_wttf[1] = g_wttf[0];
    if (!g_wttf[0].ok && g_wttf[1].ok) g_wttf[0] = g_wttf[1];
}

#define SF_SUB 4    /* yatay alt-piksel konumları (harf aralıkları eşit kalsın) */
#define SF_CACHE 512
typedef struct { uint32_t cp; int sub, w, h, xo, yo; unsigned char *a; } SGlyph;
typedef struct {
    HFONT h;
    WTTF *t;
    float scale, adv;
    int ascent, height;
    SGlyph g[SF_CACHE];
} SFont;
static SFont *g_sf[16];

static SFont *sfont_of(HFONT h) {
    if (!h) return NULL;
    for (int i = 0; i < 16; i++)
        if (g_sf[i] && g_sf[i]->h == h) return g_sf[i];
    return NULL;
}

/* analizör yazı tipi: ondalıklı piksel boyutunda */
static HFONT make_scene_font(float size, int bold) {
    if (size < 6) size = 6;
    HFONT h = make_font((int)lroundf(size), bold);
    wttf_init();
    WTTF *t = &g_wttf[bold ? 1 : 0];
    if (!h || !t->ok) return h;
    int slot = -1;
    for (int i = 0; i < 16; i++)
        if (!g_sf[i]) { slot = i; break; }
    if (slot < 0) return h;
    SFont *f = (SFont *)calloc(1, sizeof(SFont));
    if (!f) return h;
    f->h = h;
    f->t = t;
    f->scale = stbtt_ScaleForMappingEmToPixels(&t->info, size);
    int asc, desc, gap, adv, lsb;
    stbtt_GetFontVMetrics(&t->info, &asc, &desc, &gap);
    f->ascent = (int)ceilf(asc * f->scale);
    f->height = f->ascent + (int)ceilf(-desc * f->scale);
    stbtt_GetCodepointHMetrics(&t->info, '0', &adv, &lsb);
    f->adv = adv * f->scale;
    g_sf[slot] = f;
    return h;
}
static void scene_font_free(HFONT h) {
    if (!h) return;
    for (int i = 0; i < 16; i++)
        if (g_sf[i] && g_sf[i]->h == h) {
            for (int k = 0; k < SF_CACHE; k++) free(g_sf[i]->g[k].a);
            free(g_sf[i]);
            g_sf[i] = NULL;
        }
    DeleteObject(h);
}

static const SGlyph *sf_glyph(SFont *f, uint32_t cp, int sub) {
    unsigned hs = ((cp * 2654435761u) ^ (unsigned)sub * 40503u) & (SF_CACHE - 1);
    for (int n = 0; n < SF_CACHE; n++, hs = (hs + 1) & (SF_CACHE - 1)) {
        SGlyph *g = &f->g[hs];
        if (g->a && g->cp == cp && g->sub == sub) return g;
        if (g->a && n < SF_CACHE - 1) continue;
        free(g->a);
        memset(g, 0, sizeof *g);
        g->cp = cp;
        g->sub = sub;
        int gi = stbtt_FindGlyphIndex(&f->t->info, (int)cp);
        float sx = (float)sub / SF_SUB;
        int x0, y0, x1, y1;
        stbtt_GetGlyphBitmapBoxSubpixel(&f->t->info, gi, f->scale, f->scale, sx, 0, &x0, &y0, &x1, &y1);
        g->w = x1 - x0;
        g->h = y1 - y0;
        g->xo = x0;
        g->yo = y0;
        g->a = (unsigned char *)calloc(1, (size_t)(g->w > 0 ? g->w : 1) * (g->h > 0 ? g->h : 1));
        if (g->a && g->w > 0 && g->h > 0)
            stbtt_MakeGlyphBitmapSubpixel(&f->t->info, g->a, g->w, g->h, g->w, f->scale, f->scale, sx, 0, gi);
        return g;
    }
    return NULL;
}

/* koyu zeminde açık yazı ince/soluk görünmesin: kapsama değerine hafif gamma */
static unsigned char g_cov[256];
static void cov_init(void) {
    if (g_cov[255]) return;
    for (int i = 0; i < 256; i++) g_cov[i] = (unsigned char)lround(255.0 * pow(i / 255.0, 0.78));
}

static int sf_text_w(SFont *f, const wchar_t *s) {
    return (int)lroundf(f->adv * (float)wcslen(s));
}

static int sf_draw(SFont *f, HDC dc, int x, int y, const wchar_t *s, RGB3 c) {
    DIBSECTION ds;
    HGDIOBJ bmp = GetCurrentObject(dc, OBJ_BITMAP);
    if (!bmp || GetObjectW(bmp, sizeof ds, &ds) != sizeof ds || !ds.dsBm.bmBits || ds.dsBm.bmBitsPixel != 32) return 0;
    GdiFlush();
    cov_init();
    int W = ds.dsBm.bmWidth, H = ds.dsBm.bmHeight;
    uint32_t *px0 = (uint32_t *)ds.dsBm.bmBits;
    int base = y + f->ascent;
    for (int k = 0; s[k]; k++) {
        float pen = x + f->adv * k;
        int ix = (int)floorf(pen);
        int sub = (int)((pen - ix) * SF_SUB + 0.5f);
        if (sub >= SF_SUB) { sub = 0; ix++; }
        const SGlyph *g = sf_glyph(f, (uint32_t)s[k], sub);
        if (!g || !g->a) continue;
        int gx = ix + g->xo, gy = base + g->yo;
        for (int j = 0; j < g->h; j++) {
            int yy = gy + j;
            if (yy < 0 || yy >= H) continue;
            uint32_t *row = px0 + (size_t)yy * W; /* bu programdaki tüm DIB'ler yukarıdan aşağı */
            const unsigned char *ar = g->a + (size_t)j * g->w;
            for (int i = 0; i < g->w; i++) {
                int xx = gx + i, al = g_cov[ar[i]];
                if (!al || xx < 0 || xx >= W) continue;
                uint32_t d = row[xx];
                int dr = (d >> 16) & 255, dg = (d >> 8) & 255, db = d & 255;
                dr += (c.r - dr) * al / 255;
                dg += (c.g - dg) * al / 255;
                db += (c.b - db) * al / 255;
                row[xx] = (d & 0xFF000000u) | ((uint32_t)dr << 16) | ((uint32_t)dg << 8) | (uint32_t)db;
            }
        }
    }
    return 1;
}

static HDC g_measure_dc;
static SIZE text_size(HFONT f, const wchar_t *s) {
    SIZE sz = {0, 0};
    SFont *sf = sfont_of(f);
    if (sf) {
        sz.cx = sf_text_w(sf, s);
        sz.cy = sf->height;
        return sz;
    }
    HGDIOBJ o = SelectObject(g_measure_dc, f);
    GetTextExtentPoint32W(g_measure_dc, s, (int)wcslen(s), &sz);
    SelectObject(g_measure_dc, o);
    return sz;
}
static int line_h(HFONT f) {
    SFont *sf = sfont_of(f);
    if (sf) return sf->height;
    TEXTMETRICW tm;
    HGDIOBJ o = SelectObject(g_measure_dc, f);
    GetTextMetricsW(g_measure_dc, &tm);
    SelectObject(g_measure_dc, o);
    return tm.tmHeight + tm.tmExternalLeading;
}
static void draw_text(HDC dc, HFONT f, int x, int y, const wchar_t *s, RGB3 c) {
    SFont *sf = sfont_of(f);
    if (sf && sf_draw(sf, dc, x, y, s, c)) return;
    HGDIOBJ o = SelectObject(dc, f);
    SetTextColor(dc, cref(c));
    TextOutW(dc, x, y, s, (int)wcslen(s));
    SelectObject(dc, o);
}
#else
#include "linux_gfx.inc"
#endif

/* ======================================================================
 * Uygulama durumu
 * ====================================================================== */
/* analizörden bağımsız, sürüklenebilir açılır pencere (T / H / E) */
typedef struct {
    HWND hwnd;
    Dib dib;
    int moved;          /* kullanıcı taşıdıysa artık otomatik ortalanmaz */
    int dragging;
    POINT drag_cur, drag_win;
    int resizing;       /* köşeden ölçekleme: 1 sol-üst, 2 sağ-üst, 3 sol-alt, 4 sağ-alt */
    RECT rs_win;
    double rs_scale;
} PopWin;

typedef struct {
    HWND hwnd;
    Settings s;
    Spectrum *sp[2];
    Dib scr;
    int fullscreen, hide_titlebar, on_top;
    int win_x, win_y, win_w, win_h; /* pencere modunda istemci alanı (ekran koordinatı) */
    wchar_t osd_text[128];
    double osd_until;
    int show_help, signal;
    double last_click;
    int dragging;
    POINT drag_cursor, drag_win;
    double last_frame;
    Theme custom_theme;
    int quitting;
    int prev_overlay, force_full;
    double src_retry_until; /* oturum açılışında ses hizmeti hazır değilse sistem sesini bu ana dek yeniden dene */
    int show_fps, fps_frames;
    double fps_t0, fps_val, draw_ms, draw_acc;
    /* Y: kanal yerleşimi düzenleme */
    int edit_layout, ed_drag, ed_chan, ed_edges;
    POINT ed_start;
    RECT ed_rect0;
    /* sürükleme + ekranın altına yapışma */
    int snapped, presnap_w, dr_w, dr_h, dr_offy, os_apply; /* snapped: 1 alt, 2 üst */
    POINT dr_cur0;
    double dr_fx;
    RECT os_rect;
    /* E: ekolayzer penceresi */
    int eq_open, eq_drag; /* eq_drag: 1..12 bant, EQ_DRAG_MK = make-up */
    float in_peak;        /* son karedeki örnek tepe değeri (doğrusal) */
    float band_db[MAXB];  /* son karedeki bant seviyeleri, dB (görsel eğim düzeltmesi çıkarılmış) */
    double clip_until, eq_out_db;
    /* EQ presetleri (1 tabanlı; 0 = yok) */
    int eqp_save_mode, eqp_cur, eqp_edit, eqp_click_i;
    double eqp_click_t;
    wchar_t eqp_buf[EQP_NAME];
    double eq_pending; /* >0: bu andan sonra EQ ayar dosyası yazılacak */
    /* D: masaüstünde yer ayırma (AppBar) */
    int docked, dock_edge;
    RECT predock;
    RECT fs_mon; /* tam ekrana geçilen monitör (analizörün yerini korumak için) */
    /* stereo: çalan parça kumandası */
    RECT player_rc, pl_btn[4], gap_rc, pl_use[4]; /* pl_use: çizilen/tıklanan düğmeler (Sistem'de 3'ü ortalanır) */ /* gap_rc: stereo panellerin arasındaki boşluk (çift tık = kumanda aç/kapa) */
    int pl_art, pl_ib, pl_lh, pl_flash, pl_art_ver, pl_art_size, pl_has_art, pl_text_ver;
    double pl_flash_t, pl_marq_t0;
    float vol_level;   /* kapak üstünde tekerle sistem sesi: son değer ve zamanı (gösterge için) */
    int vol_mute, vol_panel, vol_sys; /* son tekerin hedefi: vol_sys = sağ analizör (sistem) */
    int mute_app, mute_sys;           /* sol (uygulama) / sağ (sistem) sessiz mi */
    uint32_t *app_icon;               /* seçili kaynağın simgesi (kapak yoksa), ICON_N x ICON_N */
    int app_icon_ver, pl_icon_ver;
    double vol_t, vol_poll_t;
    wchar_t app_exe[64]; /* seçili uygulama kaynağı (boş = sistem) */
    wchar_t app_path[MAX_PATH], app_aumid[128]; /* kapalıysa başlatmak için */
    int app_pending;     /* seçili uygulama çalışmıyor: açılınca yakalamaya başlanır (o zamana dek sessiz) */
    double app_check_t;
    Buf pl_artbuf;
    Dib pl_strip;
} App;

static App g;

/* ---- çeviri tablosu: Türkçe, English, Deutsch, Русский (gen.py ile üretildi) ---- */
static const wchar_t *const I18N[][4] = {
    {L"SANAL KABLO: EQ'nun giremediği cihazlar (ör. AirPods) için; VB-CABLE gerekir. ÇIKIŞ'a tık: cihazı değiştir", L"VIRTUAL CABLE: for devices the EQ can't reach (e.g. AirPods); needs VB-CABLE. Click OUTPUT: change device", L"VIRTUELLES KABEL: für Geräte, die der EQ nicht erreicht (z. B. AirPods); braucht VB-CABLE. AUSGANG klicken: Gerät wechseln", L"ВИРТУАЛЬНЫЙ КАБЕЛЬ: для устройств, куда EQ не попадает (напр. AirPods); нужен VB-CABLE. Клик по ВЫХОД: сменить устройство"},
    {L"SANAL KABLO: KAPALI", L"VIRTUAL CABLE: OFF", L"VIRTUELLES KABEL: AUS", L"ВИРТ. КАБЕЛЬ: ВЫКЛ"},
    {L"SANAL KABLO: AÇIK", L"VIRTUAL CABLE: ON", L"VIRTUELLES KABEL: AN", L"ВИРТ. КАБЕЛЬ: ВКЛ"},
    {L"ÇIKIŞ:", L"OUTPUT:", L"AUSGANG:", L"ВЫХОД:"},
    {L"(cihaz yok)", L"(no device)", L"(kein Gerät)", L"(нет устройства)"},
    {L"SANAL KABLO BULUNAMADI: VB-CABLE kurun (sayfası tarayıcıda açıldı)", L"VIRTUAL CABLE NOT FOUND: install VB-CABLE (page opened in browser)", L"VIRTUELLES KABEL NICHT GEFUNDEN: VB-CABLE installieren (Seite im Browser geöffnet)", L"ВИРТ. КАБЕЛЬ НЕ НАЙДЕН: установите VB-CABLE (страница открыта в браузере)"},
    {L"SANAL KABLO: Windows çıkışı kabloya alınamadı", L"VIRTUAL CABLE: could not switch Windows output to the cable", L"VIRTUELLES KABEL: Windows-Ausgang konnte nicht umgestellt werden", L"ВИРТ. КАБЕЛЬ: не удалось переключить вывод Windows на кабель"},
    {L"SANAL KABLO: çıkış cihazı açılamadı, yeniden deneniyor", L"VIRTUAL CABLE: output device could not be opened, retrying", L"VIRTUELLES KABEL: Ausgabegerät nicht geöffnet, neuer Versuch", L"ВИРТ. КАБЕЛЬ: устройство вывода не открылось, повтор"},
    {L"SANAL KABLO: EQ SESE UYGULANIYOR", L"VIRTUAL CABLE: EQ APPLIED TO SOUND", L"VIRTUELLES KABEL: EQ WIRD ANGEWENDET", L"ВИРТ. КАБЕЛЬ: EQ ПРИМЕНЯЕТСЯ"},
    {L"SANAL KABLO: EQ KAPALI (DÜZ)", L"VIRTUAL CABLE: EQ OFF (FLAT)", L"VIRTUELLES KABEL: EQ AUS (LINEAR)", L"ВИРТ. КАБЕЛЬ: EQ ВЫКЛ (РОВНО)"},
    {L"&1   Renkler\tT", L"&1   Colors\tT", L"&1   Farben\tT", L"&1   Цвета\tT"},
    {L"&2   EQ\tE", L"&2   EQ\tE", L"&2   EQ\tE", L"&2   Эквалайзер\tE"},
    {L"&3   Yardım\tH", L"&3   Help\tH", L"&3   Hilfe\tH", L"&3   Справка\tH"},
    {L"&5   Çıkış\tQ", L"&5   Exit\tQ", L"&5   Beenden\tQ", L"&5   Выход\tQ"},
    {L"&7   Çıkış\tQ", L"&7   Exit\tQ", L"&7   Beenden\tQ", L"&7   Выход\tQ"},
    {L"SİSTEM", L"SYSTEM", L"SYSTEM", L"СИСТЕМА"},
    {L"%ls AÇILIYOR", L"OPENING %ls", L"%ls WIRD GEÖFFNET", L"ОТКРЫВАЕТСЯ %ls"},
    {L"%ls KAPALI: AÇILINCA DİNLENECEK", L"%ls NOT RUNNING: WILL LISTEN WHEN OPENED", L"%ls NICHT GESTARTET: WIRD BEIM START ERFASST", L"%ls НЕ ЗАПУЩЕН: БУДЕТ СЛУШАТЬ ПРИ ЗАПУСКЕ"},
    {L"%ls KAPANDI", L"%ls CLOSED", L"%ls BEENDET", L"%ls ЗАКРЫТ"},
    {L"ÇALAN UYGULAMA YOK", L"NO APP PLAYING", L"KEINE APP SPIELT", L"НИЧЕГО НЕ ИГРАЕТ"},
    {L"%ls AÇILAMADI", L"CANNOT OPEN %ls", L"%ls NICHT GEÖFFNET", L"НЕ ОТКРЫТЬ %ls"},
    {L"&6   Ses kaynağı", L"&6   Audio source", L"&6   Audioquelle", L"&6   Источник звука"},
    {L"Sistem (tüm sesler)", L"System (all audio)", L"System (gesamter Ton)", L"Система (весь звук)"},
    {L"(ses çalan uygulama yok)", L"(no app playing audio)", L"(keine App mit Ton)", L"(нет приложений со звуком)"},
    {L"SISTEM (TUM SESLER)", L"SYSTEM (ALL AUDIO)", L"SYSTEM (GESAMTER TON)", L"СИСТЕМА (ВЕСЬ ЗВУК)"},
    {L"%ls KAPANDI -> SISTEM", L"%ls CLOSED -> SYSTEM", L"%ls BEENDET -> SYSTEM", L"%ls ЗАКРЫТ -> СИСТЕМА"},
    {L"UYGULAMA SESI ALINAMADI (Windows 10 2004+ gerekir) -> SISTEM", L"CANNOT CAPTURE APP AUDIO (needs Windows 10 2004+) -> SYSTEM", L"APP-TON NICHT ERFASSBAR (Windows 10 2004+ nötig) -> SYSTEM", L"ЗВУК ПРИЛОЖЕНИЯ НЕДОСТУПЕН (нужна Windows 10 2004+) -> СИСТЕМА"},
    {L"LOOPBACK ACILAMADI", L"LOOPBACK FAILED", L"LOOPBACK FEHLGESCHLAGEN", L"LOOPBACK НЕ ОТКРЫТ"},
    {L"Ses Kaynağı", L"Audio Source", L"Audioquelle", L"Источник звука"},
    {L"Ekolayzer", L"Equalizer", L"Equalizer", L"Эквалайзер"},
    {L"YALNIZ ANALIZ MODU: EQ YOK", L"ANALYSIS ONLY MODE: NO EQ", L"NUR-ANALYSE-MODUS: KEIN EQ", L"РЕЖИМ ТОЛЬКО АНАЛИЗА: БЕЗ ЭКВАЛАЙЗЕРА"},
    {L"Görünüm", L"Appearance", L"Darstellung", L"Внешний вид"},
    {L"Dil Seçimi", L"Language", L"Sprache", L"Язык"},
    {L"Yardım", L"Help", L"Hilfe", L"Справка"},
    {L"Otomatik Başlat (Açık)", L"Autostart (On)", L"Autostart (Ein)", L"Автозапуск (Вкл)"},
    {L"Otomatik Başlat (Kapalı)", L"Autostart (Off)", L"Autostart (Aus)", L"Автозапуск (Выкл)"},
    {L"OTOMATIK BASLAT ACIK", L"AUTOSTART ON", L"AUTOSTART EIN", L"АВТОЗАПУСК ВКЛ"},
    {L"OTOMATIK BASLAT KAPALI", L"AUTOSTART OFF", L"AUTOSTART AUS", L"АВТОЗАПУСК ВЫКЛ"},
    {L"OTOMATIK BASLAT AYARLANAMADI", L"AUTOSTART COULD NOT BE SET", L"AUTOSTART NICHT MOEGLICH", L"НЕ УДАЛОСЬ НАСТРОИТЬ АВТОЗАПУСК"},
    {L"STORE SURUMU: AYARLAR > UYGULAMALAR > BASLANGIC", L"STORE VERSION: SETTINGS > APPS > STARTUP", L"STORE-VERSION: EINSTELLUNGEN > APPS > AUTOSTART", L"ВЕРСИЯ STORE: ПАРАМЕТРЫ > ПРИЛОЖЕНИЯ > АВТОЗАГРУЗКА"},
    {L"Çıkış", L"Exit", L"Beenden", L"Выход"},
    {L"Kontroller (Açık)", L"Controls (On)", L"Steuerung (An)", L"Управление (вкл.)"},
    {L"Kontroller (Kapalı)", L"Controls (Off)", L"Steuerung (Aus)", L"Управление (выкл.)"},
    {L"&5   Kumanda (stereo)", L"&5   Controls (stereo)", L"&5   Steuerung (Stereo)", L"&5   Управление (стерео)"},
    {L"&4   Dil (Language)", L"&4   Language", L"&4   Sprache (Language)", L"&4   Язык (Language)"},
    {L"  (EKRANA SIGDI)", L"  (FITS SCREEN)", L"  (BILDSCHIRMFÜLLEND)", L"  (ПО РАЗМЕРУ ЭКРАНА)"},
    {L"%.0f FPS  CIZIM %.1f ms  %dx%d", L"%.0f FPS  DRAW %.1f ms  %dx%d", L"%.0f FPS  ZEICHNEN %.1f ms  %dx%d", L"%.0f FPS  ОТРИСОВКА %.1f мс  %dx%d"},
    {L"%d  BOŞ", L"%d  EMPTY", L"%d  LEER", L"%d  ПУСТО"},
    {L"%d BANT", L"%d BANDS", L"%d BÄNDER", L"%d ПОЛОС"},
    {L"%d SEGMENT", L"%d SEGMENTS", L"%d SEGMENTE", L"%d СЕГМЕНТОВ"},
    {L"%hs ACILAMADI -> DEMO", L"%hs FAILED -> DEMO", L"%hs NICHT VERFÜGBAR -> DEMO", L"%hs НЕДОСТУПЕН -> ДЕМО"},
    {L"(ADSIZ)", L"(UNNAMED)", L"(OHNE NAMEN)", L"(БЕЗ ИМЕНИ)"},
    {L"+ FAVORİ", L"+ FAVORITE", L"+ FAVORIT", L"+ ИЗБРАННОЕ"},
    {L"4 ÇERÇEVE", L"4 FRAME", L"4 RAHMEN", L"4 РАМКА"},
    {L"A  HEPSİ AYNI", L"A  ALL SAME", L"A  ALLE GLEICH", L"A  ВСЕ ОДИНАКОВО"},
    {L"ACIK", L"ON", L"AN", L"ВКЛ"},
    {L"ALT", L"LOW", L"UNTEN", L"НИЗ"},
    {L"ORTA", L"MID", L"MITTE", L"СРЕД."},
    {L"ÜST", L"HIGH", L"OBEN", L"ВЕРХ"},
    {L"ÇERÇEVE", L"FRAME", L"RAHMEN", L"РАМКА"},
    {L"TÜM BÖLGELER", L"ALL ZONES", L"ALLE ZONEN", L"ВСЕ ЗОНЫ"},
    {L"ALT BÖLGE", L"LOW ZONE", L"UNTERE ZONE", L"НИЖНЯЯ ЗОНА"},
    {L"ORTA BÖLGE", L"MID ZONE", L"MITTLERE ZONE", L"СРЕДНЯЯ ЗОНА"},
    {L"ÜST BÖLGE", L"HIGH ZONE", L"OBERE ZONE", L"ВЕРХНЯЯ ЗОНА"},
    {L"RENK SEÇİCİ  -  %ls   #%02X%02X%02X", L"COLOR PICKER  -  %ls   #%02X%02X%02X", L"FARBWÄHLER  -  %ls   #%02X%02X%02X", L"ВЫБОР ЦВЕТА  -  %ls   #%02X%02X%02X"},
    {L"AYARLAR KAYDEDILDI", L"SETTINGS SAVED", L"EINSTELLUNGEN GESPEICHERT", L"НАСТРОЙКИ СОХРАНЕНЫ"},
    {L"BAR GENISLIGI %d px", L"BAR WIDTH %d px", L"BALKENBREITE %d px", L"ШИРИНА ПОЛОС %d px"},
    {L"BASLIK CUBUGU %ls", L"TITLE BAR %ls", L"TITELLEISTE %ls", L"ЗАГОЛОВОК %ls"},
    {L"BOSLUK %d px", L"GAP %d px", L"ABSTAND %d px", L"ПРОМЕЖУТОК %d px"},
    {L"DAR", L"NARROW", L"SCHMAL", L"УЗКО"},
    {L"GENİŞ", L"WIDE", L"BREIT", L"ШИРОКО"},
    {L"DEMO SINYALI", L"DEMO SIGNAL", L"DEMOSIGNAL", L"ДЕМО-СИГНАЛ"},
    {L"DUSUS HIZI %.1f", L"FALL SPEED %.1f", L"FALLGESCHWINDIGKEIT %.1f", L"СКОРОСТЬ СПАДА %.1f"},
    {L"EKOLAYZER  -  %d BANT", L"EQUALIZER  -  %d BANDS", L"EQUALIZER  -  %d BÄNDER", L"ЭКВАЛАЙЗЕР  -  %d ПОЛОС"},
    {L"EKRANIN ALTINDA YER AYRILDI", L"SPACE RESERVED AT BOTTOM", L"PLATZ UNTEN RESERVIERT", L"МЕСТО ВНИЗУ ЗАРЕЗЕРВИРОВАНО"},
    {L"EKRANIN USTUNDE YER AYRILDI", L"SPACE RESERVED AT TOP", L"PLATZ OBEN RESERVIERT", L"МЕСТО ВВЕРХУ ЗАРЕЗЕРВИРОВАНО"},
    {L"EQ AÇIK", L"EQ ON", L"EQ AN", L"EQ ВКЛ"},
    {L"EQ KAPALI", L"EQ OFF", L"EQ AUS", L"EQ ВЫКЛ"},
    {L"RQ EQ KURULU DEĞİL: sistem sesine uygulamak için kurun", L"RQ EQ NOT INSTALLED: install it to apply to system audio", L"RQ EQ NICHT INSTALLIERT: installieren, um es auf den Systemton anzuwenden", L"RQ EQ НЕ УСТАНОВЛЕН: установите, чтобы применить к системному звуку"},
    {L"EQ'YU KUR", L"INSTALL EQ", L"EQ INSTALLIEREN", L"УСТАНОВИТЬ EQ"},
    {L"EQ'YU GÜNCELLE", L"UPDATE EQ", L"EQ AKTUALISIEREN", L"ОБНОВИТЬ EQ"},
    {L"YENİ CİHAZA KUR", L"INSTALL ON NEW DEVICE", L"AUF NEUEM GERÄT INSTALLIEREN", L"УСТАНОВИТЬ НА НОВОЕ УСТРОЙСТВО"},
    {L"EQ'YU KALDIR", L"UNINSTALL EQ", L"EQ DEINSTALLIEREN", L"УДАЛИТЬ EQ"},
    {L"EQ, RQ'nun kendi ses eklentisiyle tüm sistem sesine uygulanır. Kurulum bir kez yönetici izni ister.", L"The EQ is applied to all system audio by RQ's own audio plug-in. Installing asks for administrator permission once.", L"Der EQ wirkt über RQs eigenes Audio-Plug-in auf den gesamten Systemton. Die Installation fragt einmal nach Administratorrechten.", L"EQ применяется ко всему системному звуку собственным аудиомодулем RQ. Установка один раз запросит права администратора."},
    {L"RQ EQ: KAPALI (DÜZ)", L"RQ EQ: OFF (FLAT)", L"RQ EQ: AUS (LINEAR)", L"RQ EQ: ВЫКЛ (ЛИНЕЙНО)"},
    {L"RQ EQ: SİSTEM SESİNE UYGULANIYOR", L"RQ EQ: APPLIED TO SYSTEM AUDIO", L"RQ EQ: AUF SYSTEMTON ANGEWENDET", L"RQ EQ: ПРИМЕНЁН К СИСТЕМНОМУ ЗВУКУ"},
    {L"YAZILAMADI: RQ EQ ayar dosyasına yazma izni yok", L"WRITE FAILED: no permission for the RQ EQ settings file", L"SCHREIBFEHLER: keine Schreibrechte für die RQ-EQ-Einstellungsdatei", L"ОШИБКА ЗАПИСИ: нет прав на файл настроек RQ EQ"},
    {L"RQ EQ ESKİ SÜRÜM: güncelleyin", L"RQ EQ IS OUTDATED: please update", L"RQ EQ VERALTET: bitte aktualisieren", L"RQ EQ УСТАРЕЛ: обновите"},
    {L"YENİ SES CİHAZI: EQ bu cihaza henüz kurulmadı", L"NEW AUDIO DEVICE: EQ is not installed on it yet", L"NEUES AUDIOGERÄT: EQ dort noch nicht installiert", L"НОВОЕ АУДИОУСТРОЙСТВО: EQ на нём ещё не установлен"},
    {L"RQ EQ sistemden kaldırılsın mı? (Ses birkaç saniye kesilir)", L"Remove RQ EQ from the system? (Audio stops for a few seconds)", L"RQ EQ vom System entfernen? (Der Ton setzt einige Sekunden aus)", L"Удалить RQ EQ из системы? (Звук пропадёт на несколько секунд)"},
    {L"İPTAL EDİLDİ: yönetici izni verilmedi", L"CANCELLED: administrator permission was not given", L"ABGEBROCHEN: keine Administratorrechte erteilt", L"ОТМЕНЕНО: права администратора не предоставлены"},
    {L"RQ EQ KALDIRILDI", L"RQ EQ REMOVED", L"RQ EQ ENTFERNT", L"RQ EQ УДАЛЁН"},
    {L"RQ EQ KALDIRILDI: Windows'u yeniden başlatın", L"RQ EQ REMOVED: please restart Windows", L"RQ EQ ENTFERNT: bitte Windows neu starten", L"RQ EQ УДАЛЁН: перезагрузите Windows"},
    {L"KALDIRMA BAŞARISIZ", L"REMOVAL FAILED", L"ENTFERNEN FEHLGESCHLAGEN", L"УДАЛЕНИЕ НЕ УДАЛОСЬ"},
    {L"RQ EQ KURULDU: SİSTEM SESİNE UYGULANIYOR", L"RQ EQ INSTALLED: APPLIED TO SYSTEM AUDIO", L"RQ EQ INSTALLIERT: AUF SYSTEMTON ANGEWENDET", L"RQ EQ УСТАНОВЛЕН: ПРИМЕНЁН К СИСТЕМНОМУ ЗВУКУ"},
    {L"RQ EQ KURULDU: etkinleşmesi için Windows'u yeniden başlatın", L"RQ EQ INSTALLED: restart Windows to activate it", L"RQ EQ INSTALLIERT: zum Aktivieren Windows neu starten", L"RQ EQ УСТАНОВЛЕН: перезагрузите Windows для включения"},
    {L"KURULDU AMA BAZI CİHAZLARA TAKILAMADI", L"INSTALLED, BUT SOME DEVICES COULD NOT BE HOOKED", L"INSTALLIERT, ABER NICHT AUF ALLEN GERÄTEN", L"УСТАНОВЛЕН, НО НЕ НА ВСЕХ УСТРОЙСТВАХ"},
    {L"UYARI: EQ bu cihazın ses yoluna girmedi (Windows eklentiyi yüklemedi)", L"WARNING: EQ is not in this device's audio path (Windows did not load the plug-in)", L"WARNUNG: EQ ist nicht im Audiopfad dieses Geräts (Windows hat das Plug-in nicht geladen)", L"ВНИМАНИЕ: EQ не в аудиотракте устройства (Windows не загрузила модуль)"},
    {L"UYARI: EQ yüklü ama bu cihazın sesi ondan geçmiyor", L"WARNING: EQ is loaded but this device's audio does not pass through it", L"WARNUNG: EQ ist geladen, aber der Ton dieses Geräts läuft nicht hindurch", L"ВНИМАНИЕ: EQ загружен, но звук устройства через него не проходит"},
    {L"KURULUM BAŞARISIZ", L"INSTALLATION FAILED", L"INSTALLATION FEHLGESCHLAGEN", L"УСТАНОВКА НЕ УДАЛАСЬ"},
    {L"ETIKETLER %ls", L"LABELS %ls", L"BESCHRIFTUNG %ls", L"ПОДПИСИ %ls"},
    {L"EĞRİ", L"CURVE", L"KURVE", L"КРИВАЯ"},
    {L"FAVORİLER", L"FAVORITES", L"FAVORITEN", L"ИЗБРАННОЕ"},
    {L"GECICI (DUSEN)", L"TEMPORARY (FALLING)", L"TEMPORÄR (FALLEND)", L"ВРЕМЕННЫЙ (ПАДАЕТ)"},
    {L"SUREKLI (SABIT)", L"CONTINUOUS (HOLD)", L"DAUERHAFT (HALTEN)", L"ПОСТОЯННЫЙ (УДЕРЖАНИЕ)"},
    {L"KAPALI", L"OFF", L"AUS", L"ВЫКЛ"},
    {L"GERI ALINACAK DEGISIKLIK YOK", L"NOTHING TO UNDO", L"NICHTS RÜCKGÄNGIG ZU MACHEN", L"НЕЧЕГО ОТМЕНЯТЬ"},
    {L"GERI ALINDI  (%d ADIM KALDI)", L"UNDONE  (%d STEPS LEFT)", L"RÜCKGÄNGIG  (%d SCHRITTE ÜBRIG)", L"ОТМЕНЕНО  (ОСТАЛОСЬ ШАГОВ: %d)"},
    {L"GIZLI", L"HIDDEN", L"AUSGEBLENDET", L"СКРЫТ"},
    {L"GORUNUR", L"VISIBLE", L"SICHTBAR", L"ВИДИМ"},
    {L"HER ZAMAN USTTE %ls", L"ALWAYS ON TOP %ls", L"IMMER IM VORDERGRUND %ls", L"ПОВЕРХ ВСЕХ ОКОН %ls"},
    {L"KALINLIK %d px", L"WIDTH %d px", L"STÄRKE %d px", L"ТОЛЩИНА %d px"},
    {L"KAYDET", L"SAVE", L"SPEICHERN", L"СОХРАНИТЬ"},
    {L"KAZANC %+.0f dB", L"GAIN %+.0f dB", L"VERSTÄRKUNG %+.0f dB", L"УСИЛЕНИЕ %+.0f dB"},
    {L"KENARA BIRAKINCA YINE YER AYRILIR", L"DROP AT AN EDGE TO RESERVE SPACE AGAIN", L"AM RAND ABLEGEN = WIEDER RESERVIEREN", L"ОТПУСТИТЕ У КРАЯ, ЧТОБЫ СНОВА ЗАРЕЗЕРВИРОВАТЬ"},
    {L"L  SOL KANAL", L"L  LEFT CHANNEL", L"L  LINKER KANAL", L"L  ЛЕВЫЙ КАНАЛ"},
    {L"R  SAĞ KANAL", L"R  RIGHT CHANNEL", L"R  RECHTER KANAL", L"R  ПРАВЫЙ КАНАЛ"},
    {L"LOOPBACK (BILGISAYAR SESI)", L"LOOPBACK (COMPUTER AUDIO)", L"LOOPBACK (COMPUTERTON)", L"LOOPBACK (ЗВУК КОМПЬЮТЕРА)"},
    {L"MIKROFON / LINE-IN", L"MICROPHONE / LINE-IN", L"MIKROFON / LINE-IN", L"МИКРОФОН / ЛИНЕЙНЫЙ ВХОД"},
    {L"Mikrofon", L"Microphone", L"Mikrofon", L"Микрофон"},
    {L"Sentetik demo", L"Synthetic demo", L"Synthetische Demo", L"Синтетическое демо"},
    {L"MONO", L"MONO", L"MONO", L"МОНО"},
    {L"OLCEK %%%.0f%ls", L"SCALE %%%.0f%ls", L"SKALIERUNG %%%.0f%ls", L"МАСШТАБ %%%.0f%ls"},
    {L"OLCEK (Z/X) TAM EKRANDA CALISIR", L"SCALE (Z/X) WORKS IN FULLSCREEN", L"SKALIERUNG (Z/X) NUR IM VOLLBILD", L"МАСШТАБ (Z/X) РАБОТАЕТ В ПОЛНОЭКРАННОМ РЕЖИМЕ"},
    {L"OSD ACIK", L"OSD ON", L"OSD AN", L"OSD ВКЛ"},
    {L"EKRAN KAYDI IZNI GEREKLI", L"SCREEN RECORDING PERMISSION NEEDED", L"BILDSCHIRMAUFNAHME-ERLAUBNIS NOTIG", L"НУЖНО РАЗРЕШЕНИЕ ЗАПИСИ ЭКРАНА"},
    {L"F11 / Cmd + F / Çift tık      Tam ekran aç/kapat", L"F11 / Cmd + F / Double-click  Toggle fullscreen", L"F11 / Cmd + F / Doppelklick   Vollbild ein/aus", L"F11 / Cmd + F / Двойной щелчок Полный экран вкл/выкл"},
    {L"W                            Başlık çubuğunu gizle/göster", L"W                            Hide/show the title bar", L"W                            Titelleiste aus-/einblenden", L"W                            Скрыть/показать заголовок"},
    {L"Cmd + S                      Ayarları kaydet (çıkışta da otomatik)", L"Cmd + S                      Save settings (also automatic on exit)", L"Cmd + S                      Einstellungen speichern (auch beim Beenden)", L"Cmd + S                      Сохранить настройки (и при выходе)"},
    {L"Cmd + Z                      Son değişikliği geri al (5 adıma kadar)", L"Cmd + Z                      Undo last change (up to 5 steps)", L"Cmd + Z                      Letzte Änderung rückgängig (bis 5 Schritte)", L"Cmd + Z                      Отменить изменение (до 5 шагов)"},
    {L"Cmd + Yön tuşları            Pencere boyutu", L"Cmd + Arrow keys             Window size", L"Cmd + Pfeiltasten            Fenstergröße", L"Cmd + стрелки                Размер окна"},
    {L"Sağ tık / Ctrl + tık         Menü: Görünüm / Yardım / Dil / Çıkış", L"Right-click / Ctrl + click   Menu: Appearance / Help / Language / Quit", L"Rechtsklick / Ctrl + Klick   Menü: Darstellung / Hilfe / Sprache / Beenden", L"Правый щелчок / Ctrl + щелчок Меню: Вид / Справка / Язык / Выход"},
    {L"OTO KISMA", L"AUTO TRIM", L"AUTO-PEGEL", L"АВТОСНИЖЕНИЕ"},
    {L"OTOMATIK STEREO YERLESIM", L"AUTOMATIC STEREO LAYOUT", L"AUTOMATISCHES STEREO-LAYOUT", L"АВТОМАТИЧЕСКАЯ СТЕРЕОРАСКЛАДКА"},
    {L"PARLAMA %ls", L"GLOW %ls", L"LEUCHTEN %ls", L"СВЕЧЕНИЕ %ls"},
    {L"PENCERE %dx%d", L"WINDOW %dx%d", L"FENSTER %dx%d", L"ОКНО %dx%d"},
    {L"PRESET %d KAYDEDILDI  -  AD YAZIP ENTER", L"PRESET %d SAVED  -  TYPE A NAME, ENTER", L"PRESET %d GESPEICHERT  -  NAMEN EINGEBEN, ENTER", L"ПРЕСЕТ %d СОХРАНЁН  -  ВВЕДИТЕ ИМЯ, ENTER"},
    {L"PRESET %d SILINDI", L"PRESET %d DELETED", L"PRESET %d GELÖSCHT", L"ПРЕСЕТ %d УДАЛЁН"},
    {L"PRESET %d", L"PRESET %d", L"PRESET %d", L"ПРЕСЕТ %d"},
    {L"PRESET: %ls", L"PRESET: %ls", L"PRESET: %ls", L"ПРЕСЕТ: %ls"},
    {L"SEGMENT BOSLUGU %%%d", L"SEGMENT GAP %%%d", L"SEGMENTABSTAND %%%d", L"ЗАЗОР СЕГМЕНТОВ %%%d"},
    {L"SIFIRLA", L"RESET", L"RESET", L"СБРОС"},
    {L"SEGMENT KALINLIĞI", L"SEGMENT HEIGHT", L"SEGMENTHÖHE", L"ТОЛЩИНА СЕГМЕНТА"},
    {L"SEGMENT PARLAKLIĞI", L"SEGMENT BRIGHTNESS", L"SEGMENTHELLIGKEIT", L"ЯРКОСТЬ СЕГМЕНТОВ"},
    {L"ETİKET PARLAKLIĞI", L"LABEL BRIGHTNESS", L"BESCHRIFTUNGSHELLIGKEIT", L"ЯРКОСТЬ ПОДПИСЕЙ"},
    {L"OTO", L"AUTO", L"AUTO", L"АВТО"},
    {L"SONUK SEGMENT %%%d", L"GHOST SEGMENTS %%%d", L"GEISTERSEGMENTE %%%d", L"ТУСКЛЫЕ СЕГМЕНТЫ %%%d"},
    {L"STEREO (SOL | SAG)", L"STEREO (LEFT | RIGHT)", L"STEREO (LINKS | RECHTS)", L"СТЕРЕО (ЛЕВЫЙ | ПРАВЫЙ)"},
    {L"TAM EKRAN ETIKETLER %ls", L"FULLSCREEN LABELS %ls", L"VOLLBILD-BESCHRIFTUNG %ls", L"ПОДПИСИ (ПОЛНЫЙ ЭКРАН) %ls"},
    {L"TEMA: %ls", L"THEME: %ls", L"THEMA: %ls", L"ТЕМА: %ls"},
    {L"TEPE SIFIRLANDI", L"PEAKS RESET", L"SPITZEN ZURÜCKGESETZT", L"ПИКИ СБРОШЕНЫ"},
    {L"TEPE: %ls", L"PEAK: %ls", L"SPITZE: %ls", L"ПИК: %ls"},
    {L"VARSAYILAN GORUNUM", L"DEFAULT LOOK", L"STANDARDANSICHT", L"ВИД ПО УМОЛЧАНИЮ"},
    {L"YER AYIRMA (D) PENCERE MODUNDA CALISIR", L"SPACE RESERVE (D) WORKS IN WINDOW MODE", L"PLATZRESERVIERUNG (D) NUR IM FENSTERMODUS", L"РЕЗЕРВ МЕСТА (D) РАБОТАЕТ В ОКОННОМ РЕЖИМЕ"},
    {L"YER AYIRMA KAPALI", L"SPACE RESERVE OFF", L"PLATZRESERVIERUNG AUS", L"РЕЗЕРВ МЕСТА ВЫКЛ"},
    {L"YER AYRILAMADI", L"COULD NOT RESERVE SPACE", L"PLATZ NICHT RESERVIERBAR", L"НЕ УДАЛОСЬ ЗАРЕЗЕРВИРОВАТЬ МЕСТО"},
    {L"YERLESIM ICIN ONCE STEREO (M)", L"SWITCH TO STEREO (M) FIRST", L"ZUERST STEREO (M) EINSCHALTEN", L"СНАЧАЛА ВКЛЮЧИТЕ СТЕРЕО (M)"},
    {L"YERLESIM KAYDEDILDI", L"LAYOUT SAVED", L"LAYOUT GESPEICHERT", L"РАСКЛАДКА СОХРАНЕНА"},
    {L"YERLEŞİM: sürükle = taşı   kenar/köşe = boyut   Y / Enter = bitir   Del = otomatik", L"LAYOUT: drag = move   edge/corner = size   Y / Enter = done   Del = automatic", L"LAYOUT: ziehen = verschieben   Rand/Ecke = Größe   Y / Enter = fertig   Entf = automatisch", L"РАСКЛАДКА: тянуть = перенос   край/угол = размер   Y / Enter = готово   Del = авто"},
    {L"YUKSEKLIK %%%d", L"HEIGHT %%%d", L"HÖHE %%%d", L"ВЫСОТА %%%d"},
    {L"YÜKSEKLİK", L"HEIGHT", L"HÖHE", L"ВЫСОТА"},
    {L"YUVA SEÇ", L"PICK SLOT", L"PLATZ WÄHLEN", L"ВЫБЕРИТЕ"},
    {L"ÇERÇEVE YOK", L"NO FRAME", L"KEIN RAHMEN", L"БЕЗ РАМКИ"},
    {L"DİL: TÜRKÇE", L"LANGUAGE: ENGLISH", L"SPRACHE: DEUTSCH", L"ЯЗЫК: РУССКИЙ"},
    {L"Fare: tekerden ton/doygunluk, çubuktan parlaklık   Boş yer: taşı   Köşe: büyüt/küçült", L"Mouse: wheel = hue/saturation, bar = brightness   Empty area: move   Corner: resize", L"Maus: Rad = Farbton/Sättigung, Balken = Helligkeit   Freie Fläche: verschieben   Ecke: Größe", L"Мышь: круг = тон/насыщенность, полоса = яркость   Пустое место: перенос   Угол: размер"},
    {L"Seçilen renk alt/orta/üst üçüne birden uygulanır.  1 / 2 / 3: o bölgeyi ayrı renk yap", L"The picked color applies to low/mid/high together.  1 / 2 / 3: give that zone its own color", L"Die gewählte Farbe gilt für unten/mitte/oben.  1 / 2 / 3: eigene Farbe für diese Zone", L"Цвет применяется к низу/середине/верху сразу.  1 / 2 / 3: отдельный цвет для зоны"},
    {L"A: hepsi aynı renk   4: çerçeve   Sol/Sağ: ton   Yukarı/Aşağı: doygunluk", L"A: all the same color   4: frame   Left/Right: hue   Up/Down: saturation", L"A: alle gleiche Farbe   4: Rahmen   Links/Rechts: Farbton   Hoch/Runter: Sättigung", L"A: все одним цветом   4: рамка   Влево/Вправо: тон   Вверх/Вниз: насыщенность"},
    {L"Çerçeve kalınlığı: - / + düğmeleri veya klavyeden - / +  (0 = çerçeve yok)", L"Frame width: - / + buttons or the - / + keys  (0 = no frame)", L"Rahmenstärke: Schaltflächen - / + oder Tasten - / +  (0 = kein Rahmen)", L"Толщина рамки: кнопки - / + или клавиши - / +  (0 = без рамки)"},
    {L"Favori: E ekle, tık uygula, Shift+tık üç bölgeye, sağ tık sil", L"Favorites: E add, click apply, Shift+click all three zones, right-click delete", L"Favoriten: E hinzufügen, Klick anwenden, Umschalt+Klick alle Zonen, Rechtsklick löschen", L"Избранное: E добавить, клик применить, Shift+клик ко всем зонам, правый клик удалить"},
    {L"5: etiketler   6: frekans/dB   7: tepe çizgileri   0: seçiliyi tema rengine döndür", L"5: labels   6: frequency/dB   7: peak lines   0: reset selected to theme color", L"5: Beschriftung   6: Frequenz/dB   7: Spitzenlinien   0: Auswahl auf Themenfarbe zurück", L"5: подписи   6: частота/дБ   7: линии пиков   0: вернуть выбранному цвет темы"},
    {L"ETİKETLER", L"LABELS", L"BESCHRIFTUNG", L"ПОДПИСИ"},
    {L"FREKANS / dB", L"FREQUENCY / dB", L"FREQUENZ / dB", L"ЧАСТОТА / дБ"},
    {L"TEPE ÇİZGİLERİ", L"PEAK LINES", L"SPITZENLINIEN", L"ЛИНИИ ПИКОВ"},
    {L"1 BAR RENGİ", L"1 BAR COLOR", L"1 BALKENFARBE", L"1 ЦВЕТ ПОЛОС"},
    {L"2 ETİKET", L"2 LABELS", L"2 BESCHRIFT.", L"2 ПОДПИСИ"},
    {L"3 FREKANS/dB", L"3 FREQ/dB", L"3 FREQ/dB", L"3 ЧАСТОТА/дБ"},
    {L"4 TEPE", L"4 PEAKS", L"4 SPITZEN", L"4 ПИКИ"},
    {L"5 ÇERÇEVE", L"5 FRAME", L"5 RAHMEN", L"5 РАМКА"},
    {L"1 BARLAR", L"1 BARS", L"1 BALKEN", L"1 ПОЛОСЫ"},
    {L"2 TEPE", L"2 PEAKS", L"2 SPITZEN", L"2 ПИКИ"},
    {L"3 ETİKET", L"3 LABELS", L"3 BESCHRIFT.", L"3 ПОДПИСИ"},
    {L"4 FREKANS/dB", L"4 FREQ/dB", L"4 FREQ/dB", L"4 ЧАСТОТА/дБ"},
    {L"ÇERÇEVE KALINLIĞI", L"FRAME WIDTH", L"RAHMENSTÄRKE", L"ТОЛЩИНА РАМКИ"},
    {L"YOK", L"NONE", L"KEINE", L"НЕТ"},
    {L"BAR RENGİ", L"BAR COLOR", L"BALKENFARBE", L"ЦВЕТ ПОЛОС"},
    {L"PRESETLER", L"PRESETS", L"PRESETS", L"ПРЕСЕТЫ"},
    {L"1: bar rengi (tüm barlar)   2: etiket   3: frekans/dB   4: tepe   5: çerçeve", L"1: bar color (all bars)   2: labels   3: frequency/dB   4: peaks   5: frame", L"1: Balkenfarbe (alle Balken)   2: Beschriftung   3: Frequenz/dB   4: Spitzen   5: Rahmen", L"1: цвет полос (все полосы)   2: подписи   3: частота/дБ   4: пики   5: рамка"},
    {L"0: seçiliyi tema rengine döndür   Sol/Sağ: ton   Yukarı/Aşağı: doygunluk   PgUp/PgDn: parlaklık", L"0: reset selected to theme color   Left/Right: hue   Up/Down: saturation   PgUp/PgDn: brightness", L"0: Auswahl auf Themenfarbe   Links/Rechts: Farbton   Hoch/Runter: Sättigung   PgUp/PgDn: Helligkeit", L"0: вернуть цвет темы   Влево/Вправо: тон   Вверх/Вниз: насыщенность   PgUp/PgDn: яркость"},
    {L"Preset: KAYDET sonra yuva (ya da Shift+tık)   Tık: yükle   Çift tık: ad ver   Sağ tık: sil", L"Presets: SAVE then a slot (or Shift+click)   Click: load   Double-click: name   Right-click: delete", L"Presets: SPEICHERN, dann Platz (oder Umschalt+Klick)   Klick: laden   Doppelklick: Name   Rechtsklick: löschen", L"Пресеты: СОХРАНИТЬ, затем слот (или Shift+клик)   Клик: загрузить   Двойной клик: имя   Правый клик: удалить"},
    {L"Favori: E ekle, tık uygula, sağ tık sil", L"Favorites: E add, click apply, right-click delete", L"Favoriten: E hinzufügen, Klick anwenden, Rechtsklick löschen", L"Избранное: E добавить, клик применить, правый клик удалить"},
    {L"T / Enter / Esc: kapat", L"T / Enter / Esc: close", L"T / Enter / Esc: schließen", L"T / Enter / Esc: закрыть"},
    {L"0 TEMA RENGİ", L"0 THEME COLOR", L"0 THEMENFARBE", L"0 ЦВЕТ ТЕМЫ"},
    {L"PgUp/PgDn: parlaklık   T / Enter / Esc: kapat", L"PgUp/PgDn: brightness   T / Enter / Esc: close", L"PgUp/PgDn: Helligkeit   T / Enter / Esc: schließen", L"PgUp/PgDn: яркость   T / Enter / Esc: закрыть"},
    {L"Sürgüyü sürükle: komşu bantlar çan eğrisiyle birlikte (EĞRİ: DAR / ORTA / GENİŞ)", L"Drag a slider: neighbouring bands follow a bell curve (CURVE: NARROW / MID / WIDE)", L"Regler ziehen: Nachbarbänder folgen einer Glockenkurve (KURVE: SCHMAL / MITTE / BREIT)", L"Тяните ползунок: соседние полосы следуют колоколу (КРИВАЯ: УЗКО / СРЕД. / ШИРОКО)"},
    {L"Tekerlek: tek bant ±0.5 dB   Sağ tık: bandı sıfırla   MAKE-UP: çıkış kazancı   CLIP'e tık: söndür", L"Wheel: one band ±0.5 dB   Right-click: reset band   MAKE-UP: output gain   Click CLIP: clear", L"Mausrad: ein Band ±0.5 dB   Rechtsklick: Band zurücksetzen   MAKE-UP: Ausgangspegel   Klick auf CLIP: löschen", L"Колесо: одна полоса ±0.5 dB   Правый клик: сброс полосы   MAKE-UP: выходное усиление   Клик по CLIP: погасить"},
    {L"OTO KISMA: yükseltilen frekans kadar genel sesi kısar (kırpılmaz ama ses düşer). Kapalıyken CLIP'i izleyin", L"AUTO TRIM: lowers the overall level by the largest boost (no clipping, but quieter). When off, watch CLIP", L"AUTO-PEGEL: senkt den Gesamtpegel um die größte Anhebung (kein Clipping, aber leiser). Wenn aus: CLIP beachten", L"АВТОСНИЖЕНИЕ: снижает общий уровень на величину подъёма (без клиппинга, но тише). Если выкл, следите за CLIP"},
    {L"Aradaki tüm frekanslar 12 banttan geçen yumuşak eğriye göre ayarlanır (noktalar: analizör bantları)", L"All frequencies in between follow a smooth curve through the 12 bands (dots: analyzer bands)", L"Alle Frequenzen dazwischen folgen einer glatten Kurve durch die 12 Bänder (Punkte: Analyzer-Bänder)", L"Все промежуточные частоты следуют плавной кривой через 12 полос (точки: полосы анализатора)"},
    {L"PRESET: tık = çağır   KAYDET sonra yuva (ya da Shift+tık) = kaydet   çift tık = ad   sağ tık = sil", L"PRESET: click = load   SAVE then a slot (or Shift+click) = save   double-click = name   right-click = delete", L"PRESET: Klick = laden   SPEICHERN, dann Platz (oder Umschalt+Klick) = speichern   Doppelklick = Name   Rechtsklick = löschen", L"ПРЕСЕТ: клик = загрузить   СОХРАНИТЬ, затем ячейка (или Shift+клик) = сохранить   двойной клик = имя   правый клик = удалить"},
    {L"Boş (siyah) yerden sürükle: taşı   Köşe: büyüt/küçült   E / Esc: kapat", L"Drag an empty (black) area: move   Corner: resize   E / Esc: close", L"Freie (schwarze) Fläche ziehen: verschieben   Ecke: Größe   E / Esc: schließen", L"Тяните за пустое (чёрное) место: перенос   Угол: размер   E / Esc: закрыть"},
#ifndef _WIN32
    {L"GIRIS (LINE-IN + BLUETOOTH)", L"INPUT (LINE-IN + BLUETOOTH)", L"EINGANG (LINE-IN + BLUETOOTH)", L"ВХОД (LINE-IN + BLUETOOTH)"},
    {L"YALNIZ ANALIZ (SES CIKISI YOK)", L"ANALYZE ONLY (NO AUDIO OUTPUT)", L"NUR ANALYSE (KEINE AUDIOAUSGABE)", L"ТОЛЬКО АНАЛИЗ (БЕЗ ВЫВОДА ЗВУКА)"},
    {L"EQ: SESE UYGULANIYOR", L"EQ: APPLIED TO THE AUDIO", L"EQ: AUF DEN TON ANGEWENDET", L"EQ: ПРИМЕНЁН К ЗВУКУ"},
    {L"EQ KAPALI (DÜZ)", L"EQ OFF (FLAT)", L"EQ AUS (LINEAR)", L"EQ ВЫКЛ (ЛИНЕЙНО)"},
    {L"EQ: SES ÇIKIŞI YOK (yalnızca analiz)", L"EQ: NO AUDIO OUTPUT (analysis only)", L"EQ: KEINE AUDIOAUSGABE (nur Analyse)", L"EQ: НЕТ ВЫВОДА ЗВУКА (только анализ)"},
    {L"Renkler", L"Colors", L"Farben", L"Цвета"},
    {L"S                            Ses kaynağı: Giriş / Yalnız analiz / Demo", L"S                            Audio source: Input / Analyze only / Demo", L"S                            Tonquelle: Eingang / Nur Analyse / Demo", L"S                            Источник: Вход / Только анализ / Демо"},
    {L"E                            Ekolayzer: her bant ±12 dB, çıkan sese", L"E                            Equalizer: ±12 dB per band, on the output", L"E                            Equalizer: ±12 dB je Band, auf den Ausgang", L"E                            Эквалайзер: ±12 dB на полосу, для выхода"},
#endif
    {L"RetroQualizer zaten çalışıyor.", L"RetroQualizer is already running.", L"RetroQualizer läuft bereits.", L"RetroQualizer уже запущен."},
    {L"RETROQUALIZER  -  KISAYOLLAR", L"RETROQUALIZER  -  SHORTCUTS", L"RETROQUALIZER  -  TASTENKÜRZEL", L"RETROQUALIZER  -  ГОРЯЧИЕ КЛАВИШИ"},
    {L"F11 / Alt+Enter / Çift tık   Tam ekran (borderless) aç/kapat", L"F11 / Alt+Enter / Dbl-click  Fullscreen (borderless) on/off", L"F11 / Alt+Enter / Doppelkl.  Vollbild (randlos) an/aus", L"F11 / Alt+Enter / Дв. клик   Полный экран (без рамки) вкл/выкл"},
    {L"Esc                          Tam ekrandan çık  (pencerede: kapat)", L"Esc                          Leave fullscreen  (in window: quit)", L"Esc                          Vollbild verlassen  (im Fenster: beenden)", L"Esc                          Выйти из полного экрана  (в окне: закрыть)"},
    {L"Q                            Programı kapat", L"Q                            Quit", L"Q                            Programm beenden", L"Q                            Закрыть программу"},
    {L"B                            Bant sayısı: 10 / 15 / 20 / 31", L"B                            Number of bands: 10 / 15 / 20 / 31", L"B                            Bänderzahl: 10 / 15 / 20 / 31", L"B                            Число полос: 10 / 15 / 20 / 31"},
    {L"S                            Ses kaynağı: Loopback / Mikrofon / Demo", L"S                            Audio source: Loopback / Microphone / Demo", L"S                            Tonquelle: Loopback / Mikrofon / Demo", L"S                            Источник: Loopback / Микрофон / Демо"},
    {L"M                            Mono / Stereo (sol ve sağ kanal ayrı)", L"M                            Mono / Stereo (separate left and right)", L"M                            Mono / Stereo (links und rechts getrennt)", L"M                            Моно / Стерео (левый и правый отдельно)"},
    {L"Y                            Stereo kanalları fareyle yerleştir", L"Y                            Arrange stereo channels with the mouse", L"Y                            Stereokanäle mit der Maus anordnen", L"Y                            Расставить стереоканалы мышью"},
    {L"P                            Tepe modu: Geçici / Sürekli / Kapalı", L"P                            Peak mode: Temporary / Continuous / Off", L"P                            Spitzenmodus: Temporär / Dauerhaft / Aus", L"P                            Режим пиков: Временный / Постоянный / Выкл"},
    {L"R                            Tepe noktalarını sıfırla", L"R                            Reset peaks", L"R                            Spitzen zurücksetzen", L"R                            Сбросить пики"},
    {L"T                            Renk tekeri (özel renk, presetler, çerçeve)", L"T                            Color wheel (custom color, presets, frame)", L"T                            Farbrad (eigene Farbe, Presets, Rahmen)", L"T                            Цветовой круг (свой цвет, пресеты, рамка)"},
    {L"E                            Ekolayzer: her bant ±12 dB, sistem sesine", L"E                            Equalizer: ±12 dB per band, on system audio", L"E                            Equalizer: ±12 dB je Band, auf Systemton", L"E                            Эквалайзер: ±12 dB на полосу, для системного звука"},
    {L"                             (RQ'nun kendi EQ'su; ilk açılışta bir kez kurulur)", L"                             (RQ's own EQ; installed once on first use)", L"                             (RQs eigener EQ; wird einmalig installiert)", L"                             (собственный EQ RQ; устанавливается один раз)"},
    {L"Shift + T                    Hazır temalar", L"Shift + T                    Preset themes", L"Umschalt + T                 Vorgefertigte Themen", L"Shift + T                    Готовые темы"},
    {L"Sol / Sağ                    Bar genişliği", L"Left / Right                 Bar width", L"Links / Rechts               Balkenbreite", L"Влево / Вправо               Ширина полос"},
    {L"Shift + Sol / Sağ            Barlar arası boşluk (gap)", L"Shift + Left / Right         Gap between bars", L"Umschalt + Links / Rechts    Abstand zwischen Balken", L"Shift + Влево / Вправо       Промежуток между полосами"},
    {L"Yukarı / Aşağı               Dikey yükseklik (scale)", L"Up / Down                    Vertical height (scale)", L"Hoch / Runter                Vertikale Höhe (Skalierung)", L"Вверх / Вниз                 Высота (масштаб)"},
    {L"PageUp / PageDown            Segment sayısı", L"PageUp / PageDown            Number of segments", L"Bild auf / Bild ab           Anzahl der Segmente", L"PageUp / PageDown            Число сегментов"},
    {L"Shift + Yukarı / Aşağı       Segment arası boşluk", L"Shift + Up / Down            Gap between segments", L"Umschalt + Hoch / Runter     Abstand zwischen Segmenten", L"Shift + Вверх / Вниз         Зазор между сегментами"},
    {L"+ / -                        Kazanç (gain, dB)", L"+ / -                        Gain (dB)", L"+ / -                        Verstärkung (dB)", L"+ / -                        Усиление (dB)"},
    {L", / .                        Bar düşüş hızı", L", / .                        Bar fall speed", L", / .                        Fallgeschwindigkeit der Balken", L", / .                        Скорость спада полос"},
    {L"V                            Sönük (ghost) segment parlaklığı", L"V                            Ghost segment brightness", L"V                            Helligkeit der Geistersegmente", L"V                            Яркость тусклых сегментов"},
    {L"J / Shift + J                Etiket yazılarını büyüt / küçült", L"J / Shift + J                Labels larger / smaller", L"J / Umschalt + J             Beschriftung größer / kleiner", L"J / Shift + J                Подписи крупнее / мельче"},
    {L"K / Shift + K                Frekans / dB yazılarını büyüt / küçült", L"K / Shift + K                Frequency / dB text larger / smaller", L"K / Umschalt + K             Frequenz-/dB-Text größer / kleiner", L"K / Shift + K                Подписи частот / dB крупнее / мельче"},
    {L"ETIKET BOYUTU %%%.0f", L"LABEL SIZE %%%.0f", L"BESCHRIFTUNG %%%.0f", L"РАЗМЕР ПОДПИСЕЙ %%%.0f"},
    {L"MENU BOYUTU %%%.0f", L"MENU SIZE %%%.0f", L"MENÜGRÖSSE %%%.0f", L"РАЗМЕР МЕНЮ %%%.0f"},
    {L"MENÜ BOYUTU", L"MENU SIZE", L"MENÜGRÖSSE", L"РАЗМЕР МЕНЮ"},
    {L"ETİKET BOYUTU", L"LABEL SIZE", L"BESCHRIFTUNG", L"РАЗМЕР ПОДПИСЕЙ"},
    {L"FREKANS/dB BOYUTU", L"FREQ/dB SIZE", L"FREQ/dB-GRÖSSE", L"РАЗМЕР ЧАСТОТ/дБ"},
    {L"BOŞ", L"EMPTY", L"LEER", L"ПУСТО"},
    {L"SEGMENT SAYISI", L"SEGMENTS", L"SEGMENTE", L"СЕГМЕНТЫ"},
    {L"SEGMENT ARALIĞI", L"SEGMENT GAP", L"SEGMENTABSTAND", L"ЗАЗОР СЕГМЕНТОВ"},
    {L"BAR GENİŞLİĞİ", L"BAR WIDTH", L"BALKENBREITE", L"ШИРИНА ПОЛОС"},
    {L"PEAK HOLD SÜRESİ", L"PEAK HOLD TIME", L"PEAK-HALTEZEIT", L"УДЕРЖАНИЕ ПИКА"},
    {L"BARLAR ARASI BOŞLUK", L"BAR GAP", L"BALKENABSTAND", L"ЗАЗОР ПОЛОС"},
    {L"BAR DÜŞÜŞ HIZI", L"BAR FALL SPEED", L"FALLGESCHWINDIGKEIT", L"СКОРОСТЬ СПАДА"},
    {L"KAZANÇ", L"GAIN", L"VERSTÄRKUNG", L"УСИЛЕНИЕ"},
    {L"GHOST SEGMENT", L"GHOST SEGMENT", L"GHOST-SEGMENT", L"ТЕНЕВЫЕ СЕГМЕНТЫ"},
    {L"%.1f sn", L"%.1f s", L"%.1f s", L"%.1f с"},
    {L"30.0 sn", L"30.0 s", L"30.0 s", L"30.0 с"},
    {L"FREKANS/dB BOYUTU %%%.0f", L"FREQUENCY/dB SIZE %%%.0f", L"FREQUENZ/dB GRÖSSE %%%.0f", L"РАЗМЕР ЧАСТОТ/dB %%%.0f"},
    {L"G                            Parlama (glow) efekti", L"G                            Glow effect", L"G                            Leuchteffekt", L"G                            Эффект свечения"},
    {L"L                            Başlık / göstergeler (frekans/dB hep görünür)", L"L                            Title / indicators (frequency/dB always shown)", L"L                            Titel / Anzeigen (Frequenz/dB immer sichtbar)", L"L                            Заголовок / индикаторы (частота/дБ всегда видны)"},
    {L"O                            Ayar değişince ekran mesajı (OSD)", L"O                            On-screen message on changes (OSD)", L"O                            Bildschirmmeldung bei Änderungen (OSD)", L"O                            Сообщение на экране при изменении (OSD)"},
    {L"0 (sıfır)                    Görünüm ayarlarını varsayılana döndür", L"0 (zero)                     Reset the look to defaults", L"0 (Null)                     Ansicht auf Standard zurücksetzen", L"0 (ноль)                     Вернуть вид по умолчанию"},
    {L"Ctrl + S                     Ayarları kaydet (çıkışta da otomatik)", L"Ctrl + S                     Save settings (also automatic on exit)", L"Strg + S                     Einstellungen speichern (auch beim Beenden)", L"Ctrl + S                     Сохранить настройки (и при выходе)"},
    {L"Ctrl + Z                     Son değişikliği geri al (5 adıma kadar)", L"Ctrl + Z                     Undo the last change (up to 5 steps)", L"Strg + Z                     Letzte Änderung rückgängig (bis 5 Schritte)", L"Ctrl + Z                     Отменить изменение (до 5 шагов)"},
    {L"U                            Her zaman üstte (on top)", L"U                            Always on top", L"U                            Immer im Vordergrund", L"U                            Поверх всех окон"},
    {L"W                            Windows başlık çubuğunu gizle/göster", L"W                            Hide/show the Windows title bar", L"W                            Windows-Titelleiste aus-/einblenden", L"W                            Скрыть/показать заголовок окна"},
    {L"Kenar / köşe sürükle         Başlık gizliyken pencere boyutu", L"Drag edge / corner           Window size when the title is hidden", L"Rand / Ecke ziehen           Fenstergröße ohne Titelleiste", L"Тянуть край / угол           Размер окна без заголовка"},
    {L"Ctrl + Yön tuşları           Pencere boyutu", L"Ctrl + Arrow keys            Window size", L"Strg + Pfeiltasten           Fenstergröße", L"Ctrl + Стрелки               Размер окна"},
    {L"Fare ile sürükle             Başlık gizliyken pencereyi taşı", L"Drag with mouse              Move the window when the title is hidden", L"Mit Maus ziehen              Fenster ohne Titelleiste verschieben", L"Тянуть мышью                 Перенос окна без заголовка"},
    {L"Ekranın altına / üstüne çek  Tam genişliğe yapışır", L"Drag to bottom / top         Snaps to full width", L"An Unter-/Oberkante ziehen   Rastet auf volle Breite ein", L"К низу / верху экрана        Прилипает на всю ширину"},
    {L"D                            Masaüstünde yer ayır: büyütülen pencereler", L"D                            Reserve desktop space: maximized windows", L"D                            Platz reservieren: maximierte Fenster", L"D                            Резерв места: развёрнутые окна"},
    {L"                             analizörün kenarında durur (tekrar D: kapat)", L"                             stop at the analyzer's edge (D again: off)", L"                             enden am Analyzer (nochmals D: aus)", L"                             останавливаются у анализатора (снова D: выкл)"},
    {L"Açılır pencereler            Boş (siyah) yerden taşınır, köşeden büyür/küçülür", L"Popup windows                Move from empty (black) areas, resize from corners", L"Popup-Fenster                An freien (schwarzen) Flächen verschieben, Ecken: Größe", L"Всплывающие окна             Перенос за пустое (чёрное) место, размер за угол"},
    {L"Sağ tık                      Menü: Renkler / EQ / Yardım / Dil / Çıkış", L"Right-click                  Menu: Colors / EQ / Help / Language / Exit", L"Rechtsklick                  Menü: Farben / EQ / Hilfe / Sprache / Beenden", L"Правый клик                  Меню: Цвета / EQ / Справка / Язык / Выход"},
    {L"Z / X                        Tam ekranda analizörü küçült / büyüt", L"Z / X                        Shrink / enlarge the analyzer in fullscreen", L"Z / X                        Analyzer im Vollbild verkleinern / vergrößern", L"Z / X                        Уменьшить / увеличить анализатор (полный экран)"},
    {L"F                            FPS / çizim süresi göstergesi", L"F                            FPS / draw time display", L"F                            FPS- / Zeichenzeit-Anzeige", L"F                            Показ FPS / времени отрисовки"},
    {L"F1 / H                       Bu yardım ekranı (Esc: kapat)", L"F1 / H                       This help screen (Esc: close)", L"F1 / H                       Diese Hilfe (Esc: schließen)", L"F1 / H                       Эта справка (Esc: закрыть)"},
};
#define N_I18N ((int)(sizeof I18N / sizeof I18N[0]))

/* metni seçili dile çevir (bulunamazsa kendisi). Sabit dizeler için adres
   önbelleği; değişen tamponlar (aygıt adı, durum satırı) için TRS. */
static const wchar_t *TRS(const wchar_t *s) {
    if (!g.s.lang || !s) return s;
    for (int i = 0; i < N_I18N; i++)
        if (!wcscmp(I18N[i][0], s)) return I18N[i][g.s.lang];
    return s;
}
static const wchar_t *TR(const wchar_t *s) {
    if (!g.s.lang) return s;
    static const wchar_t *key[1024];
    static short idx[1024];
    unsigned h = (unsigned)(((uintptr_t)s >> 3) * 2654435761u) & 1023;
    for (int n = 0; n < 1024; n++, h = (h + 1) & 1023) {
        if (key[h] == s) return idx[h] < 0 ? s : I18N[idx[h]][g.s.lang];
        if (!key[h]) {
            int f = -1;
            for (int i = 0; i < N_I18N; i++)
                if (!wcscmp(I18N[i][0], s)) { f = i; break; }
            key[h] = s;
            idx[h] = (short)f;
            return f < 0 ? s : I18N[f][g.s.lang];
        }
    }
    return TRS(s);
}
static PopWin g_helpw, g_pickw, g_eqw;

/* ======================================================================
 * Renderer: geometri + önbellek sütunları
 * ----------------------------------------------------------------------
 * Tema/geometri değişince bir kez üretilir (her panel = bir kanal analizörü):
 *   ghost  : sönük (pasif) segment matrisi -> arka plana gömülür
 *   lit    : tüm segmentleri yanık tek bir sütun
 *   peakc  : tepe göstergesi için beyaza yakın sütun
 *   glow   : lit'in bulanıklaştırılmış hali (VFD/fosfor parlaması)
 * Her karede her bant için lit'in yalnızca yanması gereken alt kısmı kopyalanır.
 * ====================================================================== */
typedef struct {
    RECT vp;     /* panelin yerleşeceği alan */
    int align;   /* -1 sola yasla, 0 ortala, 1 sağa yasla */
    int fit;     /* 1: barları alan genişliğine yay (stereo) */
    int tag;     /* 0 mono, 1 sol kanal, 2 sağ kanal */
    int ann;     /* göstergeler (LOOPBACK/PEAK/SIGNAL...) bu panelde */
} PanelSpec;

typedef struct {
    PanelSpec spec;
    int n, bw, gap, xs[MAXB], col_h, y0, tops[MAXSEG], bottoms[MAXSEG], title_y, glow_m, lab_step;
    Buf ghost, lit, peakc, glow, litr, glowr, litw, gloww; /* litr/glowr: LED yazıdaki kırmızı, litw/gloww: beyaz harfler */
    RECT dirty;
    RECT toggle; /* sol panelde SPOTIFY ON/OFF yazısı (tıklanır) */
    int fo;      /* çerçevenin barlardan taşma payı (yoksa 0): etiketler çerçevenin köşelerine hizalanır */
    int box_top; /* analizörün (çerçeve varsa çerçevenin) üst kenarı: bilgi yazısı bunun üstündeki boşluğa ortalanır */
} Panel;

typedef struct {
    int scr_w, scr_h, zoom_i, n, sr, nbands, np;
    PanelSpec specs[2];
    int bar_width, bar_gap, segments, hs_i, sgr_i, ghost_i, glow, reserve, show, dbr_i, seg_px, sb_i, lb_i;
    int theme, custom[9];
    int frame_w, frame_color[3];
    int el_custom[3], el_col[3][3];
    int player;
    int ls_i, ns_i;      /* etiket / frekans-dB yazı boyutu */
} RKey;

typedef struct {
    RKey key;
    int valid, rebuilt;
    int np, segs, has_glow;
    Panel p[2];
    Dib bg;
    int fs, fs_base, base_line; /* base_line: ölçeksiz yazı yüksekliği (yerleşim bununla, etiket boyutundan bağımsız) */
    HFONT font, small;
    int nfs;              /* frekans / dB yazıları (K) */
    HFONT nfont, nsmall;
    int lab_step_min; /* stereo: iki panelde aynı frekans seyreltmesi */
} Scene;

static Scene g_sc;
static HFONT g_osd_font, g_help_font, g_pick_font, g_pick_small;

#ifdef _WIN32
static const wchar_t *ANN_TEXT[7] = {L"LOOPBACK", L"MIC", L"DEMO", L"PEAK", L"HOLD", L"STEREO", L"SIGNAL"};
#else
static const wchar_t *ANN_TEXT[7] = {L"INPUT", L"ANALYZE", L"DEMO", L"PEAK", L"HOLD", L"STEREO", L"SIGNAL"};
#endif

/* etiket / ölçek / tepe renkleri: elle seçildiyse o, değilse temadan */
static RGB3 el_rgb(const Settings *s, int i) { return rgb3(s->el_col[i][0], s->el_col[i][1], s->el_col[i][2]); }
static RGB3 label_color(const Settings *s, const Theme *th) { return s->el_custom[0] ? el_rgb(s, 0) : th->label; }
/* analizör üstündeki başlık / göstergeler: etiket parlaklığı ile */
static RGB3 label_draw_color(const Settings *s, const Theme *th) { return cbright(label_color(s, th), s->lab_bright); }
static RGB3 el_default(const Theme *th, int i) {
    if (i == 0) return th->label;
    if (i == 1) return cscale(th->label, 0.55);
    return cmix(theme_color_at(th, 0.95), WHITE, th->peak_whiten);
}

static int g_seg_auto_px; /* son çizimde bir segmentin kalınlığı (px, ölçeksiz): OTO'dan çıkışta başlangıç */
static void panel_build(Scene *S, Panel *P, const Settings *s, const Theme *th, int n, wchar_t (*labels)[12],
                        int reserve_labels, int draw_labels, double zoom) {
    P->n = n;
    SetRectEmpty(&P->toggle);
    RECT vp = P->spec.vp;
    int W = vp.right - vp.left, H = vp.bottom - vp.top, VX = vp.left, VY = vp.top;
    int line = S->base_line ? S->base_line : line_h(S->font); /* etiket boyutu barların yerini değiştirmez */

    /* etiket alanı tam ekranda da ayrılır (çizilmese bile) ki barlar
       pencere modundakiyle birebir aynı boyutta kalsın */
    int top_res = reserve_labels ? line * 2 + 10 : 0;
    int bot_res = reserve_labels ? line + 12 : 0;
    int mx = reserve_labels ? (int)fmax(16, (int)(W * 0.04)) : (int)fmax(8, (int)(W * 0.02));
    if (reserve_labels && P->spec.fit && mx < 44) mx = 44; /* dB cetveline yer */
    if (reserve_labels && S->nfont) { /* K ile büyüyen frekans yazıları alta sığsın */
        int nl = line_h(S->nfont);
        if (nl > line) bot_res += nl - line;
    }
    int my = (int)fmax(10, (int)(H * 0.03));
    int avail_h = H - top_res - bot_res - 2 * my;
    if (avail_h < 10) avail_h = 10;
    /* dB cetveli için gereken yan pay (K boyutuna göre); her iki
       panelde aynı kuralla hesaplanır, böylece sol ve sağ analizör birebir aynı kalır */
    int scale_need = 0;
    if (reserve_labels && S->nsmall) {
        wchar_t t[16];
        _snwprintf(t, 16, L"%d", -((int)s->db_range / 10) * 10);
        t[15] = 0;
        int dbw = text_size(S->nsmall, t).cx, dw2 = text_size(S->nsmall, L"dB").cx;
        scale_need = (dbw > dw2 ? dbw : dw2) + 10; /* sağ kenar x = xs[0] - 8 - fo */
    }
    int bw = 1, gap = 0, total = 0;
    for (int pass = 0; pass < 3; pass++) {
    int avail_w = W - 2 * mx < 10 ? 10 : W - 2 * mx;
    if (P->spec.fit) {
        /* bar/boşluk oranını koruyarak alanın genişliğini doldur */
        double r = (double)s->bar_gap / (s->bar_width > 0 ? s->bar_width : 1);
        bw = (int)(avail_w / (n + (n - 1) * r));
        if (bw < 1) bw = 1;
        gap = (int)(bw * r);
        total = n * bw + (n - 1) * gap;
        while (n > 1 && total + (n - 1) <= avail_w && gap < bw * 3) { gap++; total += n - 1; }
    } else {
        /* yatay yerleşim: sığmazsa orantılı küçült */
        bw = (int)lround(s->bar_width * zoom);
        if (bw < 1) bw = 1;
        gap = (int)lround(s->bar_gap * zoom);
        total = n * bw + (n - 1) * gap;
        if (total > avail_w) {
            double k = (double)avail_w / total;
            gap = (int)(gap * k);
            bw = (avail_w - (n - 1) * gap) / n;
            if (bw < 1) bw = 1;
            total = n * bw + (n - 1) * gap;
        }
    }
    if (!scale_need) break;
    {   /* çerçeve + parlama payı dahil cetvel sığıyor mu? sığmıyorsa kenar payını büyüt */
        double pt = (double)(int)(avail_h * s->height_scale) / (s->segments > 0 ? s->segments : 1);
        int gm = (int)fmax(3, (int)(fmin(bw, pt) * 0.7));
        int fo_e = s->frame_w > 0 ? gm + 4 + s->frame_w : 0;
        int need = scale_need + fo_e;
        int side = (W - total) / 2;
        if (P->spec.fit || P->spec.align) side = mx;
        if (side >= need || W - 2 * need < 10) break;
        mx = need;
    }
    }
    P->bw = bw;
    P->gap = gap;
    int x0 = VX + (W - total) / 2;
    if (P->spec.align < 0) x0 = VX + mx;
    else if (P->spec.align > 0) x0 = VX + W - mx - total;
    for (int i = 0; i < n; i++) P->xs[i] = x0 + i * (bw + gap);

    /* dikey yerleşim */
    int col_h = (int)(avail_h * s->height_scale);
    if (col_h < s->segments) col_h = s->segments;
    P->col_h = col_h;
    P->y0 = VY + top_res + my + (avail_h - col_h) / 2;
    int segs = s->segments;
    double pitch = (double)col_h / segs;
    double g_ = pitch * s->segment_gap_ratio;
    if (s->seg_px > 0) { /* sabit kalınlık: yükseklik ve segment sayısı aynı, aradaki boşluk kalan kısım */
        double th = fmin(fmax(1.0, s->seg_px * zoom), pitch);
        g_ = pitch - th;
    }
    if (pitch - g_ < 1) g_ = fmax(0.0, pitch - 1);
    g_seg_auto_px = (int)lround((pitch - g_) / (zoom > 0 ? zoom : 1));
    for (int i = 0; i < segs; i++) { /* i = 0 en alttaki segment */
        int top = (int)lround(col_h - (i + 1) * pitch + g_ / 2);
        int bot = (int)lround(col_h - i * pitch - g_ / 2);
        if (bot <= top) bot = top + 1;
        P->tops[i] = top;
        P->bottoms[i] = bot;
    }

    /* sütun tamponları */
    buf_alloc(&P->ghost, bw, col_h);
    buf_alloc(&P->lit, bw, col_h);
    buf_alloc(&P->peakc, bw, col_h);
    buf_alloc(&P->litr, bw, col_h);
    buf_alloc(&P->litw, bw, col_h);
    double sb = s->seg_bright;
    const RGB3 RED = cbright(rgb3(255, 36, 28), sb), WH = rgb3(235, 235, 235);
    int round = fmin(bw, pitch) >= 6;
    for (int i = 0; i < segs; i++) {
        int ry = P->tops[i], rh = P->bottoms[i] - P->tops[i];
        RGB3 c0 = theme_color_at(th, (i + 0.5) / segs), c = cbright(c0, sb);
        fill_rect_round(&P->ghost, 0, ry, bw, rh, px(ghost_color(th, c0, s->ghost)), round);
        fill_rect_round(&P->lit, 0, ry, bw, rh, px(c), round);
        fill_rect_round(&P->litr, 0, ry, bw, rh, px(RED), round);
        fill_rect_round(&P->litw, 0, ry, bw, rh, px(WH), round);
        RGB3 pc = cbright(s->el_custom[2] ? el_rgb(s, 2) : cmix(c0, WHITE, th->peak_whiten), sb);
        fill_rect_round(&P->peakc, 0, ry, bw, rh, px(pc), round);
        if (rh >= 4 && bw >= 4) {
            /* segmentin üst kenarında ince parlak şerit: fiziksel LED/VFD hissi */
            int hh = rh / 5 < 1 ? 1 : rh / 5;
            fill_rect(&P->lit, 1, ry, bw - 2, hh, px(cmix(c, WHITE, 0.35)));
            fill_rect(&P->litr, 1, ry, bw - 2, hh, px(cmix(RED, WHITE, 0.35)));
            fill_rect(&P->litw, 1, ry, bw - 2, hh, px(WHITE));
            fill_rect(&P->peakc, 1, ry, bw - 2, hh, px(s->el_custom[2] ? cmix(pc, WHITE, 0.35) : cmix(c, WHITE, 0.6)));
        }
    }

    /* ince segmentlerde (1-3 px) parlaklık %100'ün üstündeyse segmentin hemen altına ve üstüne
       yarı saydam ışık satırları: çekirdek ince kalır ama ışık miktarı artar (bir pikselin rengi
       en parlak haline zaten ulaştığı için başka türlü daha parlak görünemez) */
    if (sb > 1.0) {
        double a = fmin(1.0, (sb - 1.0) / 2.0);
        for (int i = 0; i < segs; i++) {
            int ry = P->tops[i], rh = P->bottoms[i] - P->tops[i];
            if (rh > 3) continue;
            int up_free = i + 1 < segs ? ry - P->bottoms[i + 1] : ry; /* üstteki segmentle arası */
            int dn_free = i > 0 ? P->tops[i - 1] - (ry + rh) : col_h - (ry + rh);
            int nh = rh >= 2 ? 2 : 1; /* her yana en çok kaç satır */
            RGB3 c = cbright(theme_color_at(th, (i + 0.5) / segs), sb);
            RGB3 pc = cbright(s->el_custom[2] ? el_rgb(s, 2) : cmix(theme_color_at(th, (i + 0.5) / segs), WHITE, th->peak_whiten), sb);
            for (int k = 1; k <= nh; k++) {
                double f = a * (k == 1 ? 0.75 : 0.35);
                Buf *bufs[4] = {&P->lit, &P->litr, &P->litw, &P->peakc};
                RGB3 cols[4] = {cscale(c, f), cscale(RED, f), cscale(WH, f), cscale(pc, f)};
                for (int q = 0; q < 4; q++) {
                    if (up_free - k >= 1) fill_rect(bufs[q], 0, ry - k, bw, 1, px(cols[q]));
                    if (dn_free - k >= 1) fill_rect(bufs[q], 0, ry + rh - 1 + k, bw, 1, px(cols[q]));
                }
            }
        }
    }

    /* parlama (bloom) */
    int m = (int)fmax(3, (int)(fmin(bw, pitch) * 0.7));
    P->glow_m = m;
    if (s->glow) {
        int gw = bw + 2 * m, gh = col_h + 2 * m;
        double gs = fmin(2.0, th->glow_strength * sb); /* parlama da segment parlaklığıyla */
        buf_alloc(&P->glow, gw, gh);
        blit(&P->glow, m, m, &P->lit, 0, 0, bw, col_h, 0);
        int f = m / 2 < 2 ? 2 : m / 2;
        box_blur(&P->glow, f);
        box_blur(&P->glow, f);
        shade_rect(&P->glow, 0, 0, gw, gh, (int)(256 * gs), 0);
        buf_alloc(&P->glowr, gw, gh);
        blit(&P->glowr, m, m, &P->litr, 0, 0, bw, col_h, 0);
        box_blur(&P->glowr, f);
        box_blur(&P->glowr, f);
        shade_rect(&P->glowr, 0, 0, gw, gh, (int)(256 * gs), 0);
        buf_alloc(&P->gloww, gw, gh);
        blit(&P->gloww, m, m, &P->litw, 0, 0, bw, col_h, 0);
        box_blur(&P->gloww, f);
        box_blur(&P->gloww, f);
        shade_rect(&P->gloww, 0, 0, gw, gh, (int)(256 * gs), 0);
    }

    /* statik arka plan: sönük segmentler */
    for (int i = 0; i < n; i++) blit(&S->bg.b, P->xs[i], P->y0, &P->ghost, 0, 0, bw, col_h, 0);
    P->title_y = VY + 8;

    /* çerçeve: barların ve parlamanın dışında, ayarlanabilir kalınlık ve renk */
    int fo = 0; /* çerçevenin etiketleri dışarı ittiği mesafe */
    if (s->frame_w > 0 && n > 0) {
        int fw = s->frame_w, pad = m + 4;
        int fx = P->xs[0] - pad - fw, fy = P->y0 - pad - fw;
        int fwid = total + 2 * (pad + fw), fh = col_h + 2 * (pad + fw);
        rect_outline(&S->bg.b, fx, fy, fwid, fh, px(rgb3(s->frame_color[0], s->frame_color[1], s->frame_color[2])), fw);
        fo = pad + fw;
    }
    P->box_top = P->y0 - fo;
    P->fo = fo;
    { /* başlık / göstergeler: analizörün (çerçevenin) hemen üstünde, köşelere hizalı */
        int hb = line_h(S->font) + line_h(S->small);
        int ty = P->box_top - hb - 6;
        if (ty > P->title_y) P->title_y = ty;
    }

    /* frekans / dB ölçeği her zaman çizilir; L yalnızca başlığı ve göstergeleri kapatır */
    if (reserve_labels && n > 0) {
        RGB3 lab = label_draw_color(s, th), dim = cscale(lab, 0.55);
        RGB3 tl = th->label, sc_lab, sc_unit, sc_db, sc_line;
        if (s->el_custom[1]) {
            RGB3 c = el_rgb(s, 1);
            sc_lab = c; sc_db = c; sc_unit = cscale(c, 0.75); sc_line = cscale(c, 0.45);
        } else {
            sc_lab = cscale(tl, 0.55); sc_db = cscale(tl, 0.45); sc_unit = cscale(tl, 0.4); sc_line = cscale(tl, 0.25);
        }
        HDC dc = S->bg.dc;
        HFONT font = S->nfont, small = S->nsmall; /* frekans / dB: K ile boyutlanır */
        /* alt çizgi (çerçeve yoksa) */
        if (!fo) fill_rect(&S->bg.b, P->xs[0], P->y0 + col_h + 3, P->xs[n - 1] + bw - P->xs[0] + 1, 1, px(sc_line));
        GdiFlush();
        /* frekans etiketleri: sığmayanları seyrelt */
        int widest = 0;
        for (int i = 0; i < n; i++) {
            int w = text_size(font, labels[i]).cx;
            if (w > widest) widest = w;
        }
        int step = S->lab_step_min > 1 ? S->lab_step_min : 1;
        while (widest > step * (bw + gap) - 2 && step < 8) step++;
        P->lab_step = step;
        int ly = P->y0 + col_h + 8 + fo;
        for (int i = 0; i < n; i += step) {
            int w = text_size(font, labels[i]).cx;
            draw_text(dc, font, P->xs[i] + bw / 2 - w / 2, ly, labels[i], sc_lab);
        }

        /* dB cetveli: solda; stereoda sol analizörün cetveli sağında (iki analizör ortaya bakar, simetrik) */
        int db_right = P->spec.tag == 1;
        int x_right = P->xs[0] - 8 - fo, x_left = P->xs[n - 1] + bw + 8 + fo;
        int sh = line_h(small);
        for (int db = 0; db >= -(int)s->db_range; db -= 10) {
            double frac = 1.0 + db / s->db_range;
            int y = P->y0 + (int)(col_h * (1 - frac));
            wchar_t t[16];
            if (db) _snwprintf(t, 16, L"%d", db);
            else wcscpy(t, db_right ? L"0" : L" 0");
            t[15] = 0;
            int w = text_size(small, t).cx;
            draw_text(dc, small, db_right ? x_left : x_right - w, y - sh / 2, t, sc_db);
        }
        int dbw = text_size(small, L"dB").cx;
        draw_text(dc, small, db_right ? x_left : x_right - dbw, P->y0 - sh - 4 - (fo ? 4 : 0), L"dB", sc_unit);

        font = S->font; /* başlıklar: J ile boyutlanır */
        small = S->small;
        /* ön panel başlığı: dar alanda göstergelerle çakışacaksa çizilmez */
        const wchar_t *title = P->spec.tag == 1 ? L"LEFT CHANNEL   L"
                             : P->spec.tag == 2 ? L"RIGHT CHANNEL   R" : L"STEREO GRAPHIC SPECTRUM ANALYZER";
        int span = P->xs[n - 1] + bw - P->xs[0];
        int ann_w = 0;
        if (P->spec.ann) {
            ann_w = 7 * 12 + 3 * 14;
            for (int i = 0; i < 7; i++) ann_w += text_size(font, ANN_TEXT[i]).cx;
        }
#ifdef _WIN32
        SetRectEmpty(&P->toggle);
#endif
        if (draw_labels && text_size(font, title).cx + 24 <= span - ann_w) {
            wchar_t sub[64];
            _snwprintf(sub, 64, L"%d-BAND  REAL TIME  FFT", n);
            sub[63] = 0;
            draw_text(dc, font, P->xs[0] - P->fo, P->title_y, title, lab);
            draw_text(dc, small, P->xs[0] - P->fo, P->title_y + line_h(font), sub, dim);
        }
        GdiFlush();
    }
}

typedef struct {
    int source, peak_mode, signal, stereo;
    const wchar_t *info;
} Status;

/* VFD panellerdeki gibi sabit yazılı göstergeler: aktif olan yanar, diğerleri sönük */
static void draw_annunciators(Scene *S, Panel *P, HDC dc, RGB3 lab, const Status *st) {
    RGB3 on = cmix(lab, WHITE, 0.25), off = cscale(lab, 0.16);
    int act[7] = {st->source == SRC_LOOPBACK, st->source == SRC_MIC, st->source == SRC_DEMO,
                  st->peak_mode != PEAK_OFF, st->peak_mode == PEAK_CONT, st->stereo, st->signal};
    int group_end[3] = {2, 4, 6};
    int x = P->xs[P->n - 1] + P->bw + P->fo, y = P->title_y;
    for (int i = 6; i >= 0; i--) {
        int w = text_size(S->font, ANN_TEXT[i]).cx;
        x -= w;
        draw_text(dc, S->font, x, y, ANN_TEXT[i], act[i] ? on : off);
        x -= 12;
        if (i == 5 || i == 3) x -= 14; /* grup aralığı */
    }
    (void)group_end;
    int iw = text_size(S->small, st->info).cx;
    draw_text(dc, S->small, P->xs[P->n - 1] + P->bw + P->fo - iw, y + line_h(S->font), st->info, cscale(lab, 0.45));
}

/* ======================================================================
 * LED matris yazısı: barların sütun x segment ızgarasında harf/rakam yakma
 * (ses değişirken: stereo = sol analizörde VOLUME, sağda değer; mono = ikisi alt alta)
 * ====================================================================== */
static unsigned char g_mtx[2][MAXB * MAXSEG]; /* [sütun * segs + segment], segment 0 = en alt */
static int g_mtx_on[2];

typedef struct { char c; unsigned char r[7]; } Glyph5;
static const Glyph5 FONT57[] = {
    {'V', {17, 17, 17, 17, 17, 10, 4}},  {'O', {14, 17, 17, 17, 17, 17, 14}}, {'L', {16, 16, 16, 16, 16, 16, 31}},
    {'U', {17, 17, 17, 17, 17, 17, 14}}, {'M', {17, 27, 21, 21, 17, 17, 17}}, {'E', {31, 16, 16, 30, 16, 16, 31}},
    {'T', {31, 4, 4, 4, 4, 4, 4}},       {'0', {14, 17, 19, 21, 25, 17, 14}}, {'1', {4, 12, 4, 4, 4, 4, 14}},
    {'2', {14, 17, 1, 2, 4, 8, 31}},     {'3', {31, 2, 4, 2, 1, 17, 14}},     {'4', {2, 6, 10, 18, 31, 2, 2}},
    {'5', {31, 16, 30, 1, 1, 17, 14}},   {'6', {6, 8, 16, 30, 17, 17, 14}},   {'7', {31, 1, 2, 4, 8, 8, 8}},
    {'8', {14, 17, 17, 14, 17, 17, 14}}, {'9', {14, 17, 17, 15, 1, 2, 12}},
    {'S', {15, 16, 16, 14, 1, 1, 30}}, {'Y', {17, 17, 10, 4, 4, 4, 4}},
    {'A', {14, 17, 17, 31, 17, 17, 17}}, {'P', {30, 17, 17, 30, 16, 16, 16}},
};
static const Glyph5 FONT35[] = {
    {'V', {5, 5, 5, 5, 2}}, {'O', {7, 5, 5, 5, 7}}, {'L', {4, 4, 4, 4, 7}}, {'U', {5, 5, 5, 5, 7}},
    {'M', {5, 7, 7, 5, 5}}, {'E', {7, 4, 6, 4, 7}}, {'T', {7, 2, 2, 2, 2}}, {'0', {7, 5, 5, 5, 7}},
    {'1', {2, 6, 2, 2, 7}}, {'2', {7, 1, 7, 4, 7}}, {'3', {7, 1, 7, 1, 7}}, {'4', {5, 5, 7, 1, 1}},
    {'5', {7, 4, 7, 1, 7}}, {'6', {7, 4, 7, 5, 7}}, {'7', {7, 1, 2, 2, 2}}, {'8', {7, 5, 7, 5, 7}},
    {'9', {7, 5, 7, 1, 7}}, {'S', {7, 4, 7, 1, 7}}, {'Y', {5, 5, 2, 2, 2}},
    {'A', {2, 5, 7, 5, 5}}, {'P', {6, 5, 6, 4, 4}},
};

static const unsigned char *mtx_glyph(int big, char c) {
    const Glyph5 *f = big ? FONT57 : FONT35;
    int nf = big ? (int)(sizeof FONT57 / sizeof *FONT57) : (int)(sizeof FONT35 / sizeof *FONT35);
    for (int i = 0; i < nf; i++)
        if (f[i].c == c) return f[i].r;
    return NULL;
}

/* satırları ızgaraya yaz; sığmazsa 0. ys: harfin her satırı kaç segment (sütunlar segmentlerden
   geniş olduğu için yazı dikeyde uzatılır, yoksa basık görünür) */
static int g_mtx_allred; /* MUTE iki satıra bölündüyse de kırmızı */
static int mtx_try_x(unsigned char *m, int cols, int segs, const char *const *lines, int nl, int big, int ys, int xs) {
    int fw = big ? 5 : 3, gw = fw * xs, gh = (big ? 7 : 5) * ys;
    int h = nl * gh + (nl - 1) * ys;
    int lw[4];
    for (int l = 0; l < nl; l++) { /* her harf gw sütun, harfler aralıksız; boşluk karakteri 1 sütun */
        lw[l] = 0;
        for (const char *c = lines[l]; *c; c++) lw[l] += *c == ' ' ? 1 : gw;
        if (lw[l] > cols) return 0;
    }
    if (h > segs) return 0;
    memset(m, 0, (size_t)cols * segs);
    int top = (segs - h) / 2; /* üstten satır */
    for (int l = 0; l < nl; l++) {
        int x = (cols - lw[l]) / 2;
        const char *mw = strstr(lines[l], "MUTE");
        for (const char *ch = lines[l]; *ch; ch++) {
            if (*ch == ' ') { x++; continue; }
            /* değer (rakamlar / MUTE) kırmızı: 2, VOL / SYS VOL yazısı tema rengi: 1 */
#ifdef RQ_MAC
            /* Mac: SYS ve MUTE kırmızı, VOL ve sayı beyaz */
            const char *sw = strstr(lines[l], "SYS");
            unsigned char on = g_mtx_allred || (mw && ch >= mw && ch < mw + 4) || (sw && ch >= sw && ch < sw + 3) ? 2 : 3;
#else
            unsigned char on = g_mtx_allred || (*ch >= '0' && *ch <= '9') || (mw && ch >= mw && ch < mw + 4) ? 2 : 1;
#endif
            const unsigned char *g_ = mtx_glyph(big, *ch);
            if (g_)
                for (int r = 0; r < gh; r++)
                    for (int c = 0; c < gw; c++)
                        if (g_[r / ys] & (1 << (fw - 1 - c / xs))) {
                            int col = x + c, row = top + l * (gh + ys) + r;
                            m[col * segs + (segs - 1 - row)] = on;
                        }
            x += gw;
        }
    }
    return 1;
}

static int mtx_try(unsigned char *m, int cols, int segs, const char *const *lines, int nl, int big, int ys) {
    return mtx_try_x(m, cols, segs, lines, nl, big, ys, 1);
}

/* adaylardan ilk sığanı seç; her harf 3 sütun (3x5), aralıksız; her adayda önce doğru en-boy oranı (ys) */
static int g_mtx_ys = 1;
static int mtx_fit(unsigned char *m, int cols, int segs, const char *const cands[][4], const int *ncand, int nc) {
    for (int i = 0; i < nc; i++) /* adaylar tercih sırasında: önce tek satır */
        for (int ys = g_mtx_ys; ys >= 1; ys--)
            if (mtx_try(m, cols, segs, cands[i], ncand[i], 0, ys)) return 1;
    return 0;
}

static void mtx_ys_for(int pi, int segs) {
    /* sütun aralığı / segment aralığı: harf piksellerinin kareye yakın görünmesi için */
    const Panel *P = &g_sc.p[pi];
    double ratio = P->col_h > 0 && segs > 0 ? (P->bw + P->gap) / ((double)P->col_h / segs) : 1;
    g_mtx_ys = (int)(ratio + 0.5);
    if (g_mtx_ys < 1) g_mtx_ys = 1;
    if (g_mtx_ys > 4) g_mtx_ys = 4;
}

/* tekerin çevrildiği analizörde "APP VOL 56" (sol: uygulama) ya da "SYS VOL 56" (sağ / kaynak Sistem); sığmazsa alt alta */
static void mtx_volume(int pi, int cols, int segs, int level, int mute, int sys) {
    if (pi < 0 || pi > 1) return;
    mtx_ys_for(pi, segs);
    char v[8], l1[24];
    snprintf(v, sizeof v, "%d", level);
    const char *val = mute ? "MUTE" : v;
    /* kaynak Sistem ise iki analizörde de SYS VOL; uygulama seçiliyse sol APP VOL, sağ SYS VOL */
    int sl = sys || !g.app_exe[0];
    const char *pre = sl ? "SYS VOL" : "APP VOL";
    snprintf(l1, sizeof l1, "%s %s", pre, val);
    const char *c[][4] = {{l1}, {pre, val}, {sl ? "SYS" : "APP", val}, {val}};
    const int nc[] = {1, 2, 2, 1};
    g_mtx_on[pi] = mtx_fit(g_mtx[pi], cols, segs, c, nc, 4);
}

/* sessiz: o analizörde kırmızı MUTE */
static void mtx_mute(int pi, int cols, int segs) {
    if (pi < 0 || pi > 1) return;
    mtx_ys_for(pi, segs);
    const char *w[][4] = {{"MUTE"}};
    const int nw[] = {1};
    g_mtx_on[pi] = mtx_fit(g_mtx[pi], cols, segs, w, nw, 1);
}

/* ekran kartı yolu (Mac): katman yokken barlar tuvale çizilmez; hazır segment tamponları ekran kartına
   bir kez yüklenir ve her karede yalnızca hangi parçanın nereye konacağı listesi verilir (g_gb).
   İşlemci her karede milyonlarca pikseli kopyalamaz; tuval yalnızca değişen yazılar için güncellenir. */
typedef struct { const Buf *src; int sx, sy, w, h, dx, dy, add; } GBlit;
static GBlit g_gb[2 * MAXB * 4 + 8];
static int g_gbn;
static int g_gpu_allow;     /* kabuk: ekran kartı yolu kullanılabilir (katman/menü yok) */
static int g_gpu_frame;     /* bu kare ekran kartı yoluyla çizildi */
static int g_gpu_scene_gen; /* sahne yeniden kurulunca artar: dokular yeniden yüklenir */
static RECT g_gpu_up[2];    /* bu karede tuvalden yüklenecek küçük alanlar (göstergeler) */
static int g_gpu_upn, g_gpu_upfull;
static void gb_add(const Buf *src, int sx, int sy, int w, int h, int dx, int dy, int add) {
    if (w <= 0 || h <= 0 || g_gbn >= (int)(sizeof g_gb / sizeof g_gb[0])) return;
    GBlit *b = &g_gb[g_gbn++];
    b->src = src; b->sx = sx; b->sy = sy; b->w = w; b->h = h; b->dx = dx; b->dy = dy; b->add = add;
}
/* göstergelerin son çizilen durumu: değişmediyse yeniden çizilmez */
static struct { int source, peak_mode, signal, stereo, valid; wchar_t info[200]; uint32_t col; } g_ann_last;

static void scene_draw(Scene *S, Dib *scr, const Settings *s, const Theme *th, int n, wchar_t (*labels)[12], int np,
                       const PanelSpec *specs, float *const *levels, float *const *peaks, const Status *st,
                       double zoom, int reserve_labels, int show_labels, int sample_rate, int full) {
    RKey k;
    memset(&k, 0, sizeof k);
    k.scr_w = scr->b.w; k.scr_h = scr->b.h;
    k.zoom_i = (int)lround(zoom * 10000);
    k.n = n; k.sr = sample_rate; k.nbands = s->bands; k.np = np;
    for (int i = 0; i < np; i++) k.specs[i] = specs[i];
    k.bar_width = s->bar_width; k.bar_gap = s->bar_gap; k.segments = s->segments;
    k.hs_i = (int)lround(s->height_scale * 1000);
    k.sgr_i = (int)lround(s->segment_gap_ratio * 1000);
    k.seg_px = s->seg_px;
    k.sb_i = (int)lround(s->seg_bright * 100);
    k.lb_i = (int)lround(s->lab_bright * 100);
    k.ghost_i = (int)lround(s->ghost * 1000);
    k.glow = s->glow; k.reserve = reserve_labels; k.show = show_labels;
    k.dbr_i = (int)lround(s->db_range * 10);
    k.theme = s->theme;
    if (s->theme == THEME_CUSTOM) memcpy(k.custom, s->custom, sizeof k.custom);
    k.frame_w = s->frame_w;
    k.player = s->player;
    k.ls_i = (int)lround(s->label_scale * 100);
    k.ns_i = (int)lround(s->num_scale * 100);
    if (s->frame_w) memcpy(k.frame_color, s->frame_color, sizeof k.frame_color);
    for (int i = 0; i < 3; i++)
        if (s->el_custom[i]) {
            k.el_custom[i] = 1;
            memcpy(k.el_col[i], s->el_col[i], sizeof k.el_col[i]);
        }

    S->rebuilt = 0;
    if (!S->valid || memcmp(&k, &S->key, sizeof k) != 0) {
        int H = specs[0].vp.bottom - specs[0].vp.top;
        /* yazı boyutu ondalıklı: pencere büyüdükçe adım adım değil, düzgün ölçeklenir
           (fs/nfs alanları boyut x 64 olarak saklanır) */
        double fs0 = fmax(10, fmin(18, H / 48.0));
        int fs0_i = (int)lround(fs0 * 64);
        if (fs0_i != S->fs_base || !S->base_line) {
            HFONT bf = make_scene_font((float)fs0, 1);
            S->base_line = line_h(bf);
            scene_font_free(bf);
            S->fs_base = fs0_i;
        }
        double fsf = fmax(6, fs0 * s->label_scale);
        int fs = (int)lround(fsf * 64);
        if (fs != S->fs || !S->font) {
            if (S->font) scene_font_free(S->font);
            if (S->small) scene_font_free(S->small);
            S->font = make_scene_font((float)fsf, 1);
            S->small = make_scene_font((float)fmax(6, fsf - 2 * s->label_scale), 1);
            S->fs = fs;
        }
        double nfsf = fmax(6, fs0 * s->num_scale);
        int nfs = (int)lround(nfsf * 64);
        if (nfs != S->nfs || !S->nfont) {
            if (S->nfont) scene_font_free(S->nfont);
            if (S->nsmall) scene_font_free(S->nsmall);
            S->nfont = make_scene_font((float)nfsf, 1);
            S->nsmall = make_scene_font((float)fmax(6, nfsf - 2 * s->num_scale), 1);
            S->nfs = nfs;
        }
        if (S->bg.b.w != scr->b.w || S->bg.b.h != scr->b.h || !S->bg.dc) dib_create(&S->bg, scr->b.w, scr->b.h);
        GdiFlush();
        S->np = np;
        S->segs = s->segments;
        S->has_glow = s->glow;
        S->lab_step_min = 0;
        for (int pass = 0; pass < 2; pass++) {
            memset(S->bg.b.p, 0, (size_t)scr->b.w * scr->b.h * 4);
            int smin = 99, smax = 0;
            for (int i = 0; i < np; i++) {
                S->p[i].spec = specs[i];
                S->p[i].lab_step = 1;
                panel_build(S, &S->p[i], s, th, n, labels, reserve_labels, show_labels, zoom);
                if (S->p[i].lab_step < smin) smin = S->p[i].lab_step;
                if (S->p[i].lab_step > smax) smax = S->p[i].lab_step;
            }
            if (smin == smax) break;
            S->lab_step_min = smax; /* bir panel seyrelttiyse diğeri de aynı adımla yazsın */
        }
        S->key = k;
        S->valid = 1;
        S->rebuilt = 1;
    }

    /* değişen alan: barlar + parlama payı + (gösterge paneli için) üst yazı satırları */
    for (int pi = 0; pi < S->np; pi++) {
        Panel *P = &S->p[pi];
        int m = P->glow_m;
        int top = (show_labels && P->spec.ann ? P->title_y : P->y0) - m - 2;
        RECT d = {P->xs[0] - m - 2 - P->fo, top, P->xs[P->n - 1] + P->bw + m + 2 + P->fo, P->y0 + P->col_h + m + 2};
        if (show_labels && P->spec.ann) d.left = P->spec.vp.left; /* bilgi satırı uzun olabilir */
        if (d.left < 0) d.left = 0;
        if (d.top < 0) d.top = 0;
        if (d.right > scr->b.w) d.right = scr->b.w;
        if (d.bottom > scr->b.h) d.bottom = scr->b.h;
        if (d.right < d.left) d.right = d.left;
        if (d.bottom < d.top) d.bottom = d.top;
        P->dirty = d;
    }

    GdiFlush();
    int gpu = g_gpu_allow && !g_mtx_on[0] && !g_mtx_on[1];
    static int prev_gpu;
    if (gpu && !prev_gpu) full = 1; /* tuvalde önceki karelerin barları kalmasın */
    prev_gpu = gpu;
    g_gpu_frame = gpu;
    g_gbn = 0;
    g_gpu_upn = 0;
    g_gpu_upfull = 0;
    if (S->rebuilt) g_gpu_scene_gen++;
    if (full || S->rebuilt) {
        memcpy(scr->b.p, S->bg.b.p, (size_t)scr->b.w * scr->b.h * 4);
        S->rebuilt = 1;
        g_gpu_upfull = 1;
        g_ann_last.valid = 0;
    } else if (gpu) {
        /* tuvalde barlar yok: yalnız göstergeler değiştiyse onların alanı yenilenir (aşağıda) */
    } else {
        /* yalnızca değişen alanı arka plandan geri yükle (4K tam ekranda büyük kazanç) */
        for (int pi = 0; pi < S->np; pi++) {
            RECT d = S->p[pi].dirty;
            size_t rowb = (size_t)(d.right - d.left) * 4;
            for (int y = d.top; y < d.bottom; y++) {
                size_t off = (size_t)y * scr->b.w + d.left;
                memcpy(scr->b.p + off, S->bg.b.p + off, rowb);
            }
        }
    }

    int segs = S->segs;
    for (int pi = 0; pi < S->np; pi++) {
        Panel *P = &S->p[pi];
        const float *lv = levels[pi], *pk = peaks ? peaks[pi] : NULL;
        if (gpu) { /* ekran kartı: yalnız liste */
            int col_h = P->col_h, y0 = P->y0, bw = P->bw, m = P->glow_m;
            int nn = n < P->n ? n : P->n;
            for (int i = 0; i < nn; i++) {
                int x = P->xs[i];
                int kk = (int)(lv[i] * segs + 1e-6);
                if (kk > 0) {
                    int yt = P->tops[(kk < segs ? kk : segs) - 1];
                    if (S->has_glow) gb_add(&P->glow, 0, yt, bw + 2 * m, col_h - yt + 2 * m, x - m, y0 + yt - m, 1);
                    gb_add(&P->lit, 0, yt, bw, col_h - yt, x, y0 + yt, 0);
                }
                if (pk) {
                    int j = (int)ceil(pk[i] * segs - 1e-6) - 1;
                    if (j >= 0) {
                        if (j > segs - 1) j = segs - 1;
                        int t = P->tops[j], b = P->bottoms[j];
                        if (S->has_glow) gb_add(&P->glow, 0, t, bw + 2 * m, b - t + 2 * m, x - m, y0 + t - m, 1);
                        gb_add(&P->peakc, 0, t, bw, b - t, x, y0 + t, 0);
                    }
                }
            }
            continue;
        }
        int col_h = P->col_h, y0 = P->y0, bw = P->bw, m = P->glow_m;
        int nn = n < P->n ? n : P->n;
        if (g_mtx_on[pi]) { /* LED matris yazısı: spektrum yerine yazının segmentleri yanar */
            for (int i = 0; i < nn; i++)
                for (int j = 0; j < segs; j++) {
                    int v = g_mtx[pi][i * segs + j];
                    if (!v) continue;
                    int x = P->xs[i], t = P->tops[j], b = P->bottoms[j];
                    const Buf *gb = v == 2 ? &P->glowr : v == 3 ? &P->gloww : &P->glow;
                    const Buf *lb = v == 2 ? &P->litr : v == 3 ? &P->litw : &P->lit;
                    if (S->has_glow) blit(&scr->b, x - m, y0 + t - m, gb, 0, t, bw + 2 * m, b - t + 2 * m, 1);
                    blit(&scr->b, x, y0 + t, lb, 0, t, bw, b - t, 0);
                }
            continue;
        }
        for (int i = 0; i < nn; i++) {
            int x = P->xs[i];
            int kk = (int)(lv[i] * segs + 1e-6);
            if (kk > 0) {
                int yt = P->tops[(kk < segs ? kk : segs) - 1];
                if (S->has_glow) blit(&scr->b, x - m, y0 + yt - m, &P->glow, 0, yt, bw + 2 * m, col_h - yt + 2 * m, 1);
                blit(&scr->b, x, y0 + yt, &P->lit, 0, yt, bw, col_h - yt, 0);
            }
            if (pk) {
                int j = (int)ceil(pk[i] * segs - 1e-6) - 1;
                if (j >= 0) {
                    if (j > segs - 1) j = segs - 1;
                    int t = P->tops[j], b = P->bottoms[j];
                    if (S->has_glow) blit(&scr->b, x - m, y0 + t - m, &P->glow, 0, t, bw + 2 * m, b - t + 2 * m, 1);
                    blit(&scr->b, x, y0 + t, &P->peakc, 0, t, bw, b - t, 0);
                }
            }
        }
    }
    RGB3 lc = label_draw_color(s, th);
    uint32_t lcu = px(lc);
    int ann_same = g_ann_last.valid && g_ann_last.source == st->source && g_ann_last.peak_mode == st->peak_mode &&
                   g_ann_last.signal == st->signal && g_ann_last.stereo == st->stereo && g_ann_last.col == lcu &&
                   !wcscmp(g_ann_last.info, st->info);
    for (int pi = 0; pi < S->np; pi++) {
        Panel *P = &S->p[pi];
        if (!(show_labels && P->spec.ann && P->n > 0)) continue;
        if (gpu && !g_gpu_upfull) {
            if (ann_same) continue; /* değişmedi: dokuda duruyor */
            /* gösterge alanını arka plandan geri yükle, yeniden çiz, yalnız o alanı yükle */
            RECT a = {P->spec.vp.left, P->title_y - 2, P->xs[P->n - 1] + P->bw + P->fo + 2,
                      P->title_y + line_h(S->font) + line_h(S->small) + 3};
            if (a.bottom > P->box_top - 1) a.bottom = P->box_top - 1;
            if (a.left < 0) a.left = 0;
            if (a.top < 0) a.top = 0;
            if (a.right > scr->b.w) a.right = scr->b.w;
            if (a.bottom > scr->b.h) a.bottom = scr->b.h;
            if (a.right <= a.left || a.bottom <= a.top) continue;
            for (int y = a.top; y < a.bottom; y++) {
                size_t off = (size_t)y * scr->b.w + a.left;
                memcpy(scr->b.p + off, S->bg.b.p + off, (size_t)(a.right - a.left) * 4);
            }
            if (g_gpu_upn < 2) g_gpu_up[g_gpu_upn++] = a;
        }
        draw_annunciators(S, P, scr->dc, lc, st);
    }
    g_ann_last.valid = 1;
    g_ann_last.source = st->source; g_ann_last.peak_mode = st->peak_mode;
    g_ann_last.signal = st->signal; g_ann_last.stereo = st->stereo; g_ann_last.col = lcu;
    wcsncpy(g_ann_last.info, st->info, 199);
    g_ann_last.info[199] = 0;
}

static void draw_osd(Dib *scr, const wchar_t *text, double alpha, const Theme *th) {
    if (alpha <= 0 || !text[0]) return;
    if (alpha > 1) alpha = 1;
    RGB3 c = cscale(cmix(th->label, WHITE, 0.3), alpha);
    HFONT f = g_osd_font;
    if (g_sc.valid && g_sc.np > 0) {
        /* yazı en dar analizörün genişliğine sığmazsa küçük yazı tipi */
        static HFONT small_f[4];
        static const int sizes[4] = {19, 16, 14, 12};
        int minw = 1 << 30;
        for (int pi = 0; pi < g_sc.np && pi < 2; pi++) {
            int pw = g_sc.p[pi].spec.vp.right - g_sc.p[pi].spec.vp.left - 8;
            if (g_sc.p[pi].n > 0 && pw < minw) minw = pw;
        }
        for (int k = 0; k < 4 && text_size(f, text).cx > minw; k++) {
            if (!small_f[k]) small_f[k] = make_font(sizes[k], 1);
            f = small_f[k];
        }
    }
    int w = text_size(f, text).cx, h = line_h(f);
    if (g_sc.valid && g_sc.np > 0) {
        /* her analizörün üstündeki boşluğa: yatayda barların, dikeyde boşluğun ortasına */
        for (int pi = 0; pi < g_sc.np && pi < 2; pi++) {
            const Panel *P = &g_sc.p[pi];
            if (P->n <= 0) continue;
            int top = P->spec.vp.top, gap = (P->title_y < P->box_top ? P->title_y : P->box_top) - top; /* başlığın üstündeki boşluk */
            int cx = (P->xs[0] + P->xs[P->n - 1] + P->bw) / 2;
            int x = cx - w / 2, y = top + (gap - h) / 2;
            if (x + w > P->spec.vp.right) x = P->spec.vp.right - w;
            if (x < P->spec.vp.left) x = P->spec.vp.left;
            if (y < top) y = top;
            draw_text(scr->dc, f, x, y, text, c);
        }
        return;
    }
    draw_text(scr->dc, g_osd_font, (scr->b.w - w) / 2, (int)(scr->b.h * 0.04), text, c);
}

/* ======================================================================
 * Analizörden bağımsız açılır pencereler (T: renk tekeri, H: yardım).
 * Kendi boyutlarında açılır; analizör penceresi küçük olsa da kırpılmaz.
 * Odak almazlar: tuşlar ana pencereye gitmeye devam eder.
 * ====================================================================== */
static void picker_mouse_event(UINT msg, int x, int y, WPARAM wp);
static void handle_key(int vk);
static void handle_char(wchar_t ch);
static int eq_mouse_event(UINT msg, int x, int y, WPARAM wp);
static int eq_hit(int x, int y);
static int picker_hit(int x, int y);
#define POP_DRAG_H 44 /* üstteki bu şerit pencereyi taşımak için tutamak */

#ifdef _WIN32
static PopWin *popwin_of(HWND h) {
    return h == g_pickw.hwnd ? &g_pickw : h == g_eqw.hwnd ? &g_eqw : &g_helpw;
}

/* her açılır pencerenin kalıcı ölçeği (köşeden büyütülüp küçültülür) */
static double *popwin_scale(PopWin *pw) { return &g.s.pop_scale[pw == &g_helpw ? 0 : pw == &g_pickw ? 1 : 2]; }
static int popwin_w(PopWin *pw) { return (int)(pw->dib.b.w * *popwin_scale(pw) + 0.5); }
static int popwin_h(PopWin *pw) { return (int)(pw->dib.b.h * *popwin_scale(pw) + 0.5); }

#define POP_GRIP 18 /* köşe tutamaklarının boyu (ekran pikseli) */
static int popwin_corner(HWND h, int x, int y) {
    RECT r;
    GetClientRect(h, &r);
    int l = x < POP_GRIP, rt = x >= r.right - POP_GRIP, t = y < POP_GRIP, b = y >= r.bottom - POP_GRIP;
    if (t && l) return 1;
    if (t && rt) return 2;
    if (b && l) return 3;
    if (b && rt) return 4;
    return 0;
}

static void popwin_blit(PopWin *pw, HDC dc) {
    if (!pw->dib.dc) return;
    int w = popwin_w(pw), h = popwin_h(pw);
    if (w == pw->dib.b.w && h == pw->dib.b.h) {
        BitBlt(dc, 0, 0, w, h, pw->dib.dc, 0, 0, SRCCOPY);
    } else {
        SetStretchBltMode(dc, HALFTONE);
        SetBrushOrgEx(dc, 0, 0, NULL);
        StretchBlt(dc, 0, 0, w, h, pw->dib.dc, 0, 0, pw->dib.b.w, pw->dib.b.h, SRCCOPY);
    }
}

static LRESULT CALLBACK popup_proc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    PopWin *pw = popwin_of(h);
    int wx = (short)LOWORD(lp), wy = (short)HIWORD(lp); /* pencere pikseli */
    double sc = *popwin_scale(pw);
    int x = (int)(wx / sc), y = (int)(wy / sc); /* içerik (ölçeksiz) koordinatı */
    switch (msg) {
    case WM_MOUSEACTIVATE:
        /* açılır pencere odak almaz; tıklanınca klavye odağı analizöre geçsin ki
           Esc ve diğer kısayollar analizöre tıklamadan da çalışsın */
        if (GetForegroundWindow() != g.hwnd) SetForegroundWindow(g.hwnd);
        if (GetFocus() != g.hwnd) SetFocus(g.hwnd);
        return MA_NOACTIVATE;
    case WM_KEYDOWN: /* yine de buraya gelen tuşlar analizörün kısayollarıdır */
        handle_key((int)wp);
        return 0;
    case WM_CHAR:
        handle_char((wchar_t)wp);
        return 0;
    case WM_SETCURSOR: {
        POINT c;
        GetCursorPos(&c);
        ScreenToClient(h, &c);
        int k = pw->resizing ? pw->resizing : popwin_corner(h, c.x, c.y);
        SetCursor(LoadCursorW(NULL, k == 1 || k == 4 ? (LPCWSTR)IDC_SIZENWSE
                                    : k ? (LPCWSTR)IDC_SIZENESW : (LPCWSTR)IDC_ARROW));
        return TRUE;
    }
    case WM_LBUTTONDOWN: {
        int k = popwin_corner(h, wx, wy);
        if (k) { /* köşeden ölçekle: karşı köşe sabit kalır */
            pw->resizing = k;
            pw->moved = 1;
            GetCursorPos(&pw->drag_cur);
            GetWindowRect(h, &pw->rs_win);
            pw->rs_scale = sc;
            SetCapture(h);
            return 0;
        }
        /* yardım her yerinden, renk ve EQ boş (siyah) yerlerinden sürüklenir */
        if (pw == &g_helpw || (pw == &g_pickw && !picker_hit(x, y)) || (pw == &g_eqw && !eq_hit(x, y))) {
            pw->dragging = 1;
            pw->moved = 1;
            GetCursorPos(&pw->drag_cur);
            RECT r;
            GetWindowRect(h, &r);
            pw->drag_win.x = r.left;
            pw->drag_win.y = r.top;
            SetCapture(h);
            return 0;
        }
    }
        /* fallthrough */
    case WM_RBUTTONDOWN:
    case WM_MOUSEMOVE:
    case WM_LBUTTONUP:
        if (pw->resizing) {
            if (msg == WM_MOUSEMOVE && (wp & MK_LBUTTON)) {
                POINT c;
                GetCursorPos(&c);
                int k = pw->resizing, dx = c.x - pw->drag_cur.x, dy = c.y - pw->drag_cur.y;
                RECT r0 = pw->rs_win;
                int w0 = r0.right - r0.left, h0 = r0.bottom - r0.top;
                int nw = w0 + (k == 2 || k == 4 ? dx : -dx), nh = h0 + (k >= 3 ? dy : -dy);
                double ns = pw->rs_scale * 0.5 * ((double)nw / w0 + (double)nh / h0); /* oran korunur */
                ns = clampd(ns, 0.5, 3.0);
                *popwin_scale(pw) = ns;
                int w = popwin_w(pw), hh = popwin_h(pw);
                int nx = k == 2 || k == 4 ? r0.left : r0.right - w;
                int ny = k >= 3 ? r0.top : r0.bottom - hh;
                SetWindowPos(h, NULL, nx, ny, w, hh, SWP_NOZORDER | SWP_NOACTIVATE);
                HDC dc = GetDC(h);
                popwin_blit(pw, dc);
                ReleaseDC(h, dc);
            } else if (msg != WM_MOUSEMOVE || !(wp & MK_LBUTTON)) {
                pw->resizing = 0;
                ReleaseCapture();
            }
            return 0;
        }
        if (pw->dragging) {
            if (msg == WM_MOUSEMOVE && (wp & MK_LBUTTON)) {
                POINT c;
                GetCursorPos(&c);
                SetWindowPos(h, NULL, pw->drag_win.x + c.x - pw->drag_cur.x, pw->drag_win.y + c.y - pw->drag_cur.y, 0, 0,
                             SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
            } else if (msg != WM_MOUSEMOVE || !(wp & MK_LBUTTON)) {
                pw->dragging = 0;
                ReleaseCapture();
            }
            return 0;
        }
        if (pw == &g_pickw) picker_mouse_event(msg, x, y, wp);
        else if (pw == &g_eqw) eq_mouse_event(msg, x, y, wp);
        return 0;
    case WM_MOUSEWHEEL:
        if (pw == &g_eqw) {
            POINT p = {wx, wy};
            ScreenToClient(h, &p);
            eq_mouse_event(msg, (int)(p.x / sc), (int)(p.y / sc), wp);
        }
        return 0;
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(h, &ps);
        popwin_blit(pw, dc);
        EndPaint(h, &ps);
        return 0;
    }
    case WM_ERASEBKGND:
        return 1;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

/* analizörün ortasına yerleştir, monitörün içinde tut */
static void popwin_place(PopWin *pw) {
    if (!pw->hwnd || !IsWindowVisible(pw->hwnd)) return;
    int w = popwin_w(pw), h = popwin_h(pw);
    if (pw->moved) { /* kullanıcının koyduğu yerde kalsın, yalnızca boyut güncellensin */
        SetWindowPos(pw->hwnd, NULL, 0, 0, w, h, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
        return;
    }
    RECT r;
    GetWindowRect(g.hwnd, &r);
    MONITORINFO mi;
    mi.cbSize = sizeof mi;
    GetMonitorInfoW(MonitorFromWindow(g.hwnd, MONITOR_DEFAULTTONEAREST), &mi);
    RECT a = g.fullscreen ? mi.rcMonitor : mi.rcWork;
    int x = (r.left + r.right) / 2 - w / 2, y = (r.top + r.bottom) / 2 - h / 2;
    if (x + w > a.right) x = a.right - w;
    if (y + h > a.bottom) y = a.bottom - h;
    if (x < a.left) x = a.left;
    if (y < a.top) y = a.top;
    SetWindowPos(pw->hwnd, NULL, x, y, w, h, SWP_NOZORDER | SWP_NOACTIVATE);
}

static void popwin_show(PopWin *pw, int w, int h) {
    if (!pw->hwnd) {
        pw->hwnd = CreateWindowExW(WS_EX_LAYERED | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW, L"RetroQualizerPopup", L"",
                                   WS_POPUP, 0, 0, w, h, g.hwnd, NULL, GetModuleHandleW(NULL), NULL);
        SetLayeredWindowAttributes(pw->hwnd, 0, 242, LWA_ALPHA);
    }
    if (pw->dib.b.w != w || pw->dib.b.h != h || !pw->dib.dc) dib_create(&pw->dib, w, h);
    ShowWindow(pw->hwnd, SW_SHOWNOACTIVATE);
    popwin_place(pw);
}

static void popwin_hide(PopWin *pw) {
    if (pw->hwnd) ShowWindow(pw->hwnd, SW_HIDE);
}

/* beyaz kenar + köşelerde ölçekleme tutamağı işaretleri (içerik çizildikten sonra) */
static void popwin_chrome(PopWin *pw) {
    Buf *b = &pw->dib.b;
    GdiFlush();
    uint32_t wc = px(WHITE), gc = px(rgb3(150, 150, 150));
    double sc = *popwin_scale(pw);
    rect_outline(b, 0, 0, b->w, b->h, wc, sc < 0.8 ? 2 : 1); /* küçültünce de görünsün */
    int L = (int)(12 / sc + 0.5), t = sc < 0.8 ? 2 : 1;
    if (L < 6) L = 6;
    int W = b->w, H = b->h;
    /* sağ-alt ve sol-alt köşede iki kısa çizgi */
    fill_rect(b, W - 3 - L, H - 3 - t, L, t, gc);
    fill_rect(b, W - 3 - t, H - 3 - L, t, L, gc);
    fill_rect(b, 3, H - 3 - t, L, t, gc);
    fill_rect(b, 3, H - 3 - L, t, L, gc);
}

static void popwin_present(PopWin *pw) {
    if (!pw->hwnd || !IsWindowVisible(pw->hwnd)) return;
    popwin_chrome(pw);
    HDC dc = GetDC(pw->hwnd);
    popwin_blit(pw, dc);
    ReleaseDC(pw->hwnd, dc);
}

static void popups_place(void) {
    popwin_place(&g_helpw);
    popwin_place(&g_pickw);
    popwin_place(&g_eqw);
}

#else
#include "linux_popup.inc"
#endif

/* --- yardım --- */
static const wchar_t *HELP_LINES[] = {
    L"RETROQUALIZER  -  KISAYOLLAR",
    L"",
    L"F11 / Alt+Enter / Çift tık   Tam ekran (borderless) aç/kapat",
    L"Esc                          Tam ekrandan çık  (pencerede: kapat)",
    L"Q                            Programı kapat",
    L"",
    L"B                            Bant sayısı: 10 / 15 / 20 / 31",
    L"S                            Ses kaynağı: Loopback / Mikrofon / Demo",
    L"M                            Mono / Stereo (sol ve sağ kanal ayrı)",
    L"Y                            Stereo kanalları fareyle yerleştir",
    L"P                            Tepe modu: Geçici / Sürekli / Kapalı",
    L"R                            Tepe noktalarını sıfırla",
    L"T                            Renk tekeri (özel renk, presetler, çerçeve)",
    L"E                            Ekolayzer: her bant ±12 dB, sistem sesine",
    L"                             (RQ'nun kendi EQ'su; ilk açılışta bir kez kurulur)",
    L"Shift + T                    Hazır temalar",
    L"",
    L"Sol / Sağ                    Bar genişliği",
    L"Shift + Sol / Sağ            Barlar arası boşluk (gap)",
    L"Yukarı / Aşağı               Dikey yükseklik (scale)",
    L"PageUp / PageDown            Segment sayısı",
    L"Shift + Yukarı / Aşağı       Segment arası boşluk",
    L"+ / -                        Kazanç (gain, dB)",
    L", / .                        Bar düşüş hızı",
    L"",
    L"V                            Sönük (ghost) segment parlaklığı",
    L"G                            Parlama (glow) efekti",
    L"J / Shift + J                Etiket yazılarını büyüt / küçült",
    L"K / Shift + K                Frekans / dB yazılarını büyüt / küçült",
    L"L                            Başlık / göstergeler (frekans/dB hep görünür)",
    L"O                            Ayar değişince ekran mesajı (OSD)",
    L"0 (sıfır)                    Görünüm ayarlarını varsayılana döndür",
    L"",
    L"Ctrl + S                     Ayarları kaydet (çıkışta da otomatik)",
    L"Ctrl + Z                     Son değişikliği geri al (5 adıma kadar)",
    L"U                            Her zaman üstte (on top)",
    L"W                            Windows başlık çubuğunu gizle/göster",
    L"Kenar / köşe sürükle         Başlık gizliyken pencere boyutu",
    L"Ctrl + Yön tuşları           Pencere boyutu",
    L"Fare ile sürükle             Başlık gizliyken pencereyi taşı",
    L"Ekranın altına / üstüne çek  Tam genişliğe yapışır",
    L"D                            Masaüstünde yer ayır: büyütülen pencereler",
    L"                             analizörün kenarında durur (tekrar D: kapat)",
    L"Açılır pencereler            Boş (siyah) yerden taşınır, köşeden büyür/küçülür",
    L"Sağ tık                      Menü: Renkler / EQ / Yardım / Dil / Çıkış",
    L"Z / X                        Tam ekranda analizörü küçült / büyüt",
    L"F                            FPS / çizim süresi göstergesi",
    L"F1 / H                       Bu yardım ekranı (Esc: kapat)",
};
#define N_HELP ((int)(sizeof HELP_LINES / sizeof HELP_LINES[0]))

#ifdef _WIN32
static void help_size(int *w, int *h) {
    int lh = line_h(g_help_font), mw = 0;
    for (int i = 0; i < N_HELP; i++) {
        int tw = text_size(g_help_font, TR(HELP_LINES[i])).cx;
        if (tw > mw) mw = tw;
    }
    *w = mw + 40;
    *h = lh * N_HELP + 30;
}

static void help_draw(Dib *d, const Theme *th) {
    (void)th;
    int lh = line_h(g_help_font);
    GdiFlush();
    fill_rect(&d->b, 0, 0, d->b.w, d->b.h, px(rgb3(6, 6, 6)));
    rect_outline(&d->b, 0, 0, d->b.w, d->b.h, px(WHITE), 1);
    for (int i = 0; i < N_HELP; i++)
        draw_text(d->dc, g_help_font, 20, 15 + i * lh, TR(HELP_LINES[i]), i == 0 ? WHITE : rgb3(200, 200, 200));
    GdiFlush();
}
#else
#include "linux_help.inc"
#endif

/* ======================================================================
 * Renk ekranı (HSV)
 *   teker: açı = ton, merkezden uzaklık = doygunluk; sağ çubuk: parlaklık
 *   hedefler: BAR (tüm barlar tek renk), ETİKET, FREKANS/dB, TEPE, ÇERÇEVE
 *   presetler: KAYDET + 8 yuva (tema, bar, etiket, ölçek, tepe, çerçeve)
 * ====================================================================== */
#ifdef _WIN32
#define PICK_R 150
#else
#define PICK_R 80 /* 360 px yüksek ekrana sığsın */
#endif

typedef struct {
    int active, target, dragging; /* target: 0 bar, 3 çerçeve, 4 etiket, 5 frekans/dB, 6 tepe; dragging: 1 teker, 2 parlaklık */
    double h, s, v;
    RGB3 colors[7];     /* 0..2 bar (alt/orta/üst; seçilince üçü aynı), 3 çerçeve, 4 etiket, 5 frekans/dB, 6 tepe */
    int cust[3];        /* 4..6 elle seçildi mi (0 = tema rengi) */
    RGB3 orig[3];       /* açılıştaki bar renkleri (değişmediyse tema korunur) */
    /* presetler (1 tabanlı; 0 = yok) */
    int cp_save_mode, cp_cur, cp_edit, cp_click_i, cp_pick; /* cp_pick: kaydedilecek yuva (1..), KAYDET ile onaylanır */
    double cp_click_t;
    wchar_t cp_buf[EQP_NAME];
    Buf wheel; /* üst bayt = alfa */
} Picker;
static Picker g_pick;
static void picker_reload(void);
static void osd(const wchar_t *fmt, ...);

static void rgb_to_hsv(RGB3 c, double *h, double *s, double *v) {
    double r = c.r / 255.0, g_ = c.g / 255.0, b = c.b / 255.0;
    double mx = fmax(r, fmax(g_, b)), mn = fmin(r, fmin(g_, b)), d = mx - mn;
    *v = mx;
    *s = mx > 0 ? d / mx : 0;
    if (d <= 0) { *h = 0; return; }
    double hh;
    if (mx == r) hh = (g_ - b) / d;
    else if (mx == g_) hh = 2 + (b - r) / d;
    else hh = 4 + (r - g_) / d;
    hh /= 6.0;
    if (hh < 0) hh += 1;
    *h = hh;
}

static void hsv_to_rgbf(double h, double s, double v, double *r, double *g_, double *b) {
    h = fmod(h, 1.0);
    if (h < 0) h += 1;
    double hh = h * 6;
    int i = (int)hh % 6;
    double f = hh - floor(hh), p = v * (1 - s), q = v * (1 - s * f), t = v * (1 - s * (1 - f));
    switch (i) {
    case 0: *r = v; *g_ = t; *b = p; break;
    case 1: *r = q; *g_ = v; *b = p; break;
    case 2: *r = p; *g_ = v; *b = t; break;
    case 3: *r = p; *g_ = q; *b = v; break;
    case 4: *r = t; *g_ = p; *b = v; break;
    default: *r = v; *g_ = p; *b = q; break;
    }
}

static RGB3 hsv_rgb(double h, double s, double v) {
    double r, g_, b;
    hsv_to_rgbf(h, s, v, &r, &g_, &b);
    return rgb3((int)(r * 255 + 0.5), (int)(g_ * 255 + 0.5), (int)(b * 255 + 0.5));
}

static void picker_select(int idx) {
    g_pick.target = idx;
    rgb_to_hsv(g_pick.colors[idx == 0 ? 2 : idx], &g_pick.h, &g_pick.s, &g_pick.v);
}

/* seçilen rengi hedefe yaz; bar hedefinde tüm barlar (alt/orta/üst) aynı renk olur */
static void picker_set(RGB3 c) {
    if (g_pick.target < 3) g_pick.colors[0] = g_pick.colors[1] = g_pick.colors[2] = c;
    else g_pick.colors[g_pick.target] = c;
    if (g_pick.target >= 4) g_pick.cust[g_pick.target - 4] = 1;
}

static void picker_commit(void) { picker_set(hsv_rgb(g_pick.h, g_pick.s, g_pick.v)); }

static void build_wheel(int R) {
    int d = 2 * R;
    buf_alloc(&g_pick.wheel, d, d);
    for (int y = 0; y < d; y++)
        for (int x = 0; x < d; x++) {
            double dx = x - R + 0.5, dy = y - R + 0.5;
            double r = sqrt(dx * dx + dy * dy) / R;
            double hue = fmod(atan2(-dy, dx) * 180.0 / M_PI + 360.0, 360.0) / 360.0;
            RGB3 c = hsv_rgb(hue, fmin(r, 1.0), 1.0);
            double a = clampd((1.0 - r) * R, 0, 1); /* kenarı yumuşat */
            g_pick.wheel.p[(size_t)y * d + x] = ((uint32_t)(a * 255) << 24) | px(c);
        }
}

/* renklerin altındaki ayar satırları (iki sütun): yazı, -, değer, + */
enum { PR_FRAME, PR_MENU, PR_LABEL, PR_LABBR, PR_NUM, PR_SEGS, PR_SEGGAP, PR_SEGPX, PR_SEGBR, PR_HEIGHT, PR_BARW, PR_PEAK, PR_GAP, PR_FALL, PR_GAIN, PR_GHOST, PR_N };
#define PR_LEFT 8 /* sol sütundaki satır sayısı */
static const wchar_t *PR_NAMES[PR_N] = {L"ÇERÇEVE KALINLIĞI", L"MENÜ BOYUTU", L"ETİKET BOYUTU", L"ETİKET PARLAKLIĞI", L"FREKANS/dB BOYUTU",
                                        L"SEGMENT SAYISI", L"SEGMENT ARALIĞI", L"SEGMENT KALINLIĞI", L"SEGMENT PARLAKLIĞI", L"YÜKSEKLİK", L"BAR GENİŞLİĞİ", L"PEAK HOLD SÜRESİ",
                                        L"BARLAR ARASI BOŞLUK", L"BAR DÜŞÜŞ HIZI", L"KAZANÇ", L"GHOST SEGMENT"};

/* satırın değer yazısı */
static void prow_text(int r, wchar_t *t, int n) {
    const Settings *s = &g.s;
    switch (r) {
    case PR_FRAME:
        if (s->frame_w) _snwprintf(t, n, L"%d px", s->frame_w);
        else wcsncpy(t, TR(L"YOK"), n);
        break;
    case PR_MENU: _snwprintf(t, n, L"%%%.0f", s->menu_scale * 100); break;
    case PR_LABEL: _snwprintf(t, n, L"%%%.0f", s->label_scale * 100); break;
    case PR_NUM: _snwprintf(t, n, L"%%%.0f", s->num_scale * 100); break;
    case PR_LABBR: _snwprintf(t, n, L"%%%.0f", s->lab_bright * 100); break;
    case PR_SEGBR: _snwprintf(t, n, L"%%%.0f", s->seg_bright * 100); break;
    case PR_HEIGHT: _snwprintf(t, n, L"%%%d", (int)(s->height_scale * 100 + 1e-6)); break;
    case PR_SEGS: _snwprintf(t, n, L"%d", s->segments); break;
    case PR_SEGGAP:
        if (s->seg_px > 0) wcsncpy(t, TR(L"OTO"), n); /* kalınlık sabitken boşluk ondan çıkar */
        else _snwprintf(t, n, L"%%%d", (int)(s->segment_gap_ratio * 100 + 1e-6));
        break;
    case PR_SEGPX:
        if (s->seg_px > 0) _snwprintf(t, n, L"%d px", s->seg_px);
        else wcsncpy(t, TR(L"OTO"), n);
        break;
    case PR_BARW: _snwprintf(t, n, L"%d px", s->bar_width); break;
    case PR_PEAK: _snwprintf(t, n, TR(L"%.1f sn"), s->peak_hold_s); break;
    case PR_GAP: _snwprintf(t, n, L"%d px", s->bar_gap); break;
    case PR_FALL: _snwprintf(t, n, L"%.1f", s->fall_speed); break;
    case PR_GHOST: _snwprintf(t, n, L"%%%d", (int)(s->ghost * 100 + 0.5)); break;
    default: _snwprintf(t, n, L"%+.0f dB", s->gain_db); break;
    }
    t[n - 1] = 0;
}

/* d: -1 / +1 adım, 0: varsayılana dön (değere tıklama). Klavye kısayollarıyla aynı adımlar; anında uygulanır */
static void prow_change(int r, int d) {
    Settings *s = &g.s;
    Settings df = settings_defaults();
    switch (r) {
    case PR_FRAME: s->frame_w = d ? clampi(s->frame_w + d, 0, 20) : df.frame_w; break;
    case PR_MENU: s->menu_scale = d ? round(clampd(s->menu_scale + 0.1 * d, 0.7, 2.0) * 10) / 10 : 1.0; break;
    case PR_LABEL: s->label_scale = d ? round(clampd(s->label_scale + d * 0.03, 0.5, 3.0) * 100) / 100 : 1.0; break;
    case PR_LABBR: s->lab_bright = d ? round(clampd(s->lab_bright + d * 0.05, 0.2, 3.0) * 100) / 100 : 1.0; break;
    case PR_HEIGHT: s->height_scale = d ? round(clampd(s->height_scale + d * 0.04, 0.15, 1.0) * 100) / 100 : df.height_scale; break;
    case PR_SEGBR: s->seg_bright = d ? round(clampd(s->seg_bright + d * 0.05, 0.2, 3.0) * 100) / 100 : 1.0; break;
    case PR_NUM: s->num_scale = d ? round(clampd(s->num_scale + d * 0.03, 0.5, 3.0) * 100) / 100 : 1.0; break;
    case PR_SEGS: s->segments = d ? clampi(s->segments + d, 6, MAXSEG) : df.segments; break;
    case PR_SEGGAP:
        s->seg_px = 0; /* aralık elle ayarlanınca kalınlık OTO'ya döner */
        s->segment_gap_ratio = d ? round(clampd(s->segment_gap_ratio + d * 0.02, 0.0, 0.7) * 100) / 100 : df.segment_gap_ratio;
        break;
    case PR_SEGPX: /* OTO'dan çıkarken şu anki kalınlıktan başlar; 1 px'in altı = OTO */
        if (!d) s->seg_px = 0;
        else s->seg_px = clampi((s->seg_px > 0 ? s->seg_px : (g_seg_auto_px > 0 ? g_seg_auto_px : 8)) + d, 0, 200);
        break;
    case PR_BARW: s->bar_width = d ? clampi(s->bar_width + d * (s->bar_width < 12 ? 1 : 2), 2, 400) : df.bar_width; break;
    case PR_PEAK: s->peak_hold_s = d ? round(clampd(s->peak_hold_s + d * 0.1, 0.0, 30.0) * 10) / 10 : df.peak_hold_s; break;
    case PR_GAP: s->bar_gap = d ? clampi(s->bar_gap + d, 0, 200) : df.bar_gap; break;
    case PR_FALL: s->fall_speed = d ? round(clampd(s->fall_speed + d * 0.1, 0.1, 8.0) * 10) / 10 : df.fall_speed; break;
    case PR_GHOST: s->ghost = d ? round(clampd(s->ghost + d * 0.01, 0.0, 0.4) * 100) / 100 : df.ghost; break; /* sönük segment, %1 adım */
    default: s->gain_db = d ? clampd(s->gain_db + d, -30.0, 40.0) : df.gain_db; break;
    }
    g.force_full = 1;
}

/* sağdaki renk kutuları, yukarıdan aşağı: BARLAR, TEPE, ETİKET, FREKANS/dB, ÇERÇEVE */
static const int BTN_TARGET[5] = {0, 6, 4, 5, 3};
static const wchar_t *BTN_NAMES[5] = {L"1 BARLAR", L"2 TEPE", L"3 ETİKET", L"4 FREKANS/dB", L"5 ÇERÇEVE"};

typedef struct {
    RECT panel, wheel, slider, buttons[5], rows[PR_N][4], psave, preset[CP_N]; /* buttons: renk kutuları; rows: yazı, -, (değer), + */
    int preset_label_y, hints_y;
} PickLayout;

/* kendi penceresinde, (0,0) kökenli sabit yerleşim */
static PickLayout picker_layout(void) {
    PickLayout L;
    int R = PICK_R;
    if (!g_pick.wheel.p) build_wheel(R);
    int pad = 22, slider_w = 26, gap = 10, line = line_h(g_pick_font), sl = line_h(g_pick_small);
    /* sol: teker + parlaklık çubuğu; yanında alt alta renk kutuları */
    int wy = pad + line + 12;
    SetRect(&L.wheel, pad, wy, pad + 2 * R, wy + 2 * R);
    SetRect(&L.slider, L.wheel.right + pad, wy, L.wheel.right + pad + slider_w, wy + 2 * R);
    int colx = L.slider.right + pad + 8, cbw = 0;
    for (int i = 0; i < 5; i++) {
        int w = text_size(g_pick_small, TR(BTN_NAMES[i])).cx + 28;
        if (w > cbw) cbw = w;
    }
    if (cbw < 170) cbw = 170;
    /* altta: ayar satırları, iki sütun; her sütunda yazı, -, değer, + hizalı */
    int lab_w = 0, t;
    for (int r = 0; r < PR_N; r++) {
        t = text_size(g_pick_small, TR(PR_NAMES[r])).cx;
        if (t > lab_w) lab_w = t;
    }
    lab_w += 14;
    int pm_w = 40, sw_h = 26, rgap = 8, cgap = 28, cp_h = sl + 16; /* ince satırlar, dar -/+ */
    int val_w = text_size(g_pick_small, L"+40 dB").cx;
    t = text_size(g_pick_small, TR(L"30.0 sn")).cx;
    if (t > val_w) val_w = t;
    val_w += 24;
    int rows_w = pad + 2 * (lab_w + pm_w + gap + val_w + gap + pm_w) + cgap + pad;
    /* presetler: KAYDET + 8 yuva; yuvalar okunacak kadar geniş olsun */
    int save_w = text_size(g_pick_small, TR(L"YUVA SEÇ")).cx + 20;
    t = text_size(g_pick_small, TR(L"KAYDET")).cx + 20;
    if (t > save_w) save_w = t;
    int pgap = 8, min_slot = 110;
    int pre_w = pad + save_w + 12 + CP_N * min_slot + (CP_N - 1) * pgap + pad;
    int pw = colx + cbw + pad;
    if (rows_w > pw) pw = rows_w;
    if (pre_w > pw) pw = pre_w;
    cbw = pw - pad - colx; /* kutular sağ kenara kadar uzar */
    int bh = (2 * R - 4 * gap) / 5;
    for (int i = 0; i < 5; i++) {
        int by = wy + i * (bh + gap);
        SetRect(&L.buttons[i], colx, by, colx + cbw, i == 4 ? wy + 2 * R : by + bh);
    }
    int ry = L.wheel.bottom + 22;
    int col_w = (pw - 2 * pad - cgap) / 2;
    for (int r = 0; r < PR_N; r++) {
        RECT *row = L.rows[r];
        int c = r >= PR_LEFT, x0 = pad + c * (col_w + cgap), x1 = x0 + col_w;
        int y = ry + (c ? r - PR_LEFT : r) * (sw_h + rgap);
        int vx = x0 + lab_w + pm_w + gap, vw = x1 - pm_w - gap - vx;
        SetRect(&row[0], x0, y, x0 + lab_w, y + sw_h);
        SetRect(&row[1], x0 + lab_w, y, x0 + lab_w + pm_w, y + sw_h);
        SetRect(&row[2], vx, y, vx + vw, y + sw_h);
        SetRect(&row[3], vx + vw + gap, y, x1, y + sw_h);
    }
    L.preset_label_y = ry + PR_LEFT * sw_h + (PR_LEFT - 1) * rgap + 18;
    int py = L.preset_label_y;
    SetRect(&L.psave, pad, py, pad + save_w, py + cp_h);
    int px0 = pad + save_w + 12, slot_w = (pw - pad - px0 - (CP_N - 1) * pgap) / CP_N;
    for (int i = 0; i < CP_N; i++)
        SetRect(&L.preset[i], px0 + i * (slot_w + pgap), py, i == CP_N - 1 ? pw - pad : px0 + i * (slot_w + pgap) + slot_w,
                py + cp_h);
    L.hints_y = py + cp_h + pad;
    SetRect(&L.panel, 0, 0, pw, L.hints_y);
    return L;
}

/* bir presetin renkleri: 0..2 bar, 3 etiket, 4 frekans/dB, 5 tepe */
static void cp_colors(const ColorPreset *p, RGB3 out[6]) {
    int c[3][3];
    memcpy(c, p->custom, sizeof c);
    Theme ct;
    const Theme *t = p->theme == THEME_CUSTOM ? (ct = make_custom(c), &ct) : &THEMES[p->theme];
    out[0] = theme_color_at(t, 0.3);
    out[1] = theme_color_at(t, 0.72);
    out[2] = theme_color_at(t, 0.95);
    for (int i = 0; i < 3; i++) out[3 + i] = p->elc[i] ? rgb3(p->el[i][0], p->el[i][1], p->el[i][2]) : el_default(t, i);
}

static void picker_draw(Dib *scr, RGB3 accent) {
    PickLayout L = picker_layout();
    Buf *b = &scr->b;
    RECT P = L.panel;
    int pw = P.right - P.left, ph = P.bottom - P.top;
    GdiFlush();
    fill_rect(b, 0, 0, pw, ph, px(rgb3(8, 8, 8)));
    rect_outline(b, 0, 0, pw, ph, px(WHITE), 1);

    /* teker: alfa ile zemine karıştır */
    int d = 2 * PICK_R;
    for (int y = 0; y < d; y++) {
        int sy = L.wheel.top + y;
        if (sy < 0 || sy >= b->h) continue;
        for (int x = 0; x < d; x++) {
            int sx = L.wheel.left + x;
            if (sx < 0 || sx >= b->w) continue;
            uint32_t w = g_pick.wheel.p[(size_t)y * d + x];
            int a = w >> 24;
            if (!a) continue;
            uint32_t *dp = b->p + (size_t)sy * b->w + sx, dv = *dp;
            int r = (((w >> 16) & 255) * a + ((dv >> 16) & 255) * (255 - a)) / 255;
            int g_ = (((w >> 8) & 255) * a + ((dv >> 8) & 255) * (255 - a)) / 255;
            int bl = ((w & 255) * a + (dv & 255) * (255 - a)) / 255;
            *dp = ((uint32_t)r << 16) | ((uint32_t)g_ << 8) | (uint32_t)bl;
        }
    }

    /* parlaklık çubuğu (tam parlak -> siyah) */
    RECT S = L.slider;
    int sh = S.bottom - S.top, sw = S.right - S.left;
    double tr, tg, tb;
    hsv_to_rgbf(g_pick.h, g_pick.s, 1.0, &tr, &tg, &tb);
    for (int y = 0; y < sh; y++) {
        double k = 1.0 - (double)y / (sh > 1 ? sh - 1 : 1);
        fill_rect(b, S.left, S.top + y, sw, 1, px(rgb3((int)(tr * 255 * k), (int)(tg * 255 * k), (int)(tb * 255 * k))));
    }
    rect_outline(b, S.left, S.top, sw, sh, px(rgb3(90, 90, 90)), 1);
    int vy = S.top + (int)((1.0 - g_pick.v) * (sh - 1));
    rect_outline(b, S.left - 4, vy - 2, sw + 8, 5, px(WHITE), 1);

    /* renk kutuları: BARLAR (üç bölgenin rengiyle), TEPE, ETİKET, FREKANS/dB, ÇERÇEVE */
    for (int i = 0; i < 5; i++) {
        RECT B = L.buttons[i];
        int bw = B.right - B.left, bh = B.bottom - B.top;
        if (i == 0) {
            for (int k = 0; k < 3; k++) { /* tema geçişliyse üç rengi yan yana göster */
                int x0 = B.left + bw * k / 3, x1 = B.left + bw * (k + 1) / 3;
                fill_rect(b, x0, B.top, x1 - x0, bh, px(g_pick.colors[k]));
            }
        } else {
            fill_rect(b, B.left, B.top, bw, bh, px(g_pick.colors[BTN_TARGET[i]]));
        }
        if (g_pick.target == BTN_TARGET[i]) rect_outline(b, B.left - 3, B.top - 3, bw + 6, bh + 6, px(WHITE), 2);
    }

    /* ayar satırları (çerçeve, menü, etiket, frekans/dB): yazı, -, değer, + */
    {
        for (int r = 0; r < PR_N; r++)
            for (int i = 1; i < 4; i++) {
                RECT B = L.rows[r][i];
                int bw = B.right - B.left, bh = B.bottom - B.top;
                if (i == 2) {
                    rect_outline(b, B.left, B.top, bw, bh, px(rgb3(45, 45, 45)), 1);
                } else {
                    fill_rect(b, B.left, B.top, bw, bh, px(rgb3(40, 40, 40)));
                    rect_outline(b, B.left, B.top, bw, bh, px(accent), 1);
                }
            }
    }

    /* presetler: KAYDET + yuvalar (altta renk şeridi) */
    {
        RECT S = L.psave;
        int sm = g_pick.cp_save_mode, armed = sm && g_pick.cp_pick;
        fill_rect(b, S.left, S.top, S.right - S.left, S.bottom - S.top,
                  px(armed ? rgb3(210, 30, 25) : sm ? rgb3(110, 20, 15) : rgb3(30, 30, 30)));
        rect_outline(b, S.left, S.top, S.right - S.left, S.bottom - S.top, px(sm ? rgb3(255, 70, 50) : accent), sm ? 2 : 1);
        for (int i = 0; i < CP_N; i++) {
            RECT Q = L.preset[i];
            int qw = Q.right - Q.left, qh = Q.bottom - Q.top;
            const ColorPreset *cp = &g.s.cp[i];
            int cur = g_pick.cp_cur == i + 1, ed = g_pick.cp_edit == i + 1;
            fill_rect(b, Q.left, Q.top, qw, qh, px(cp->used ? rgb3(22, 22, 22) : rgb3(14, 14, 14)));
            int pk = sm && g_pick.cp_pick == i + 1; /* kaydedilecek yuva */
            RGB3 bc = pk ? rgb3(255, 70, 50) : ed ? WHITE : cur ? accent : sm ? rgb3(160, 50, 40) : rgb3(60, 60, 60);
            /* solda beyaz kutu içinde siyah yuva numarası */
            int nbw = text_size(g_pick_small, L"8").cx + 10;
            fill_rect(b, Q.left + 2, Q.top + 2, nbw, qh - 4, px(rgb3(235, 235, 235)));
            rect_outline(b, Q.left, Q.top, qw, qh, px(bc), cur || ed || pk ? 2 : 1);
            if (!cp->used) continue;
            RGB3 cc[6];
            cp_colors(cp, cc);
            int sx = Q.left + nbw + 6, sw = qw - nbw - 10, sy = Q.bottom - 9;
            for (int k = 0; k < 6; k++) {
                int x0 = sx + sw * k / 6, x1 = sx + sw * (k + 1) / 6;
                fill_rect(b, x0, sy, x1 - x0 - (k == 2 ? 2 : 0), 5, px(cc[k]));
            }
        }
    }

    /* --- yazılar ve işaretçi --- */
    HDC dc = scr->dc;
    RGB3 cur = g_pick.colors[g_pick.target == 0 ? 2 : g_pick.target];
    wchar_t title[96];
    static const wchar_t *ZONE_TITLES[7] = {L"BAR RENGİ", L"BAR RENGİ", L"BAR RENGİ", L"ÇERÇEVE",
                                            L"ETİKETLER", L"FREKANS / dB", L"TEPE ÇİZGİLERİ"};
    _snwprintf(title, 96, TR(L"RENK SEÇİCİ  -  %ls   #%02X%02X%02X"), TR(ZONE_TITLES[g_pick.target]), cur.r, cur.g, cur.b);
    title[95] = 0;
    draw_text(dc, g_pick_font, 22, 22, title, accent);

    double R = PICK_R, ang = g_pick.h * 2 * M_PI;
    int mx = (int)((L.wheel.left + L.wheel.right) / 2.0 + cos(ang) * g_pick.s * R);
    int my = (int)((L.wheel.top + L.wheel.bottom) / 2.0 - sin(ang) * g_pick.s * R);
#ifdef _WIN32
    HGDIOBJ ob = SelectObject(dc, GetStockObject(NULL_BRUSH));
    HPEN pk = CreatePen(PS_SOLID, 3, RGB(0, 0, 0)), pw1 = CreatePen(PS_SOLID, 1, RGB(255, 255, 255));
    HGDIOBJ op = SelectObject(dc, pk);
    Ellipse(dc, mx - 8, my - 8, mx + 8, my + 8);
    SelectObject(dc, pw1);
    Ellipse(dc, mx - 7, my - 7, mx + 7, my + 7);
    SelectObject(dc, op);
    SelectObject(dc, ob);
    DeleteObject(pk);
    DeleteObject(pw1);
#else
    ring_aa(b, mx + 0.5, my + 0.5, 7.5, 3, rgb3(0, 0, 0));
    ring_aa(b, mx + 0.5, my + 0.5, 7, 1, rgb3(255, 255, 255));
#endif

    for (int i = 0; i < 5; i++) {
        RECT B = L.buttons[i];
        RGB3 c = g_pick.colors[i == 0 ? 1 : BTN_TARGET[i]];
        int lum = (c.r + c.g + c.b) / 3;
        RGB3 tc = lum > 110 ? rgb3(0, 0, 0) : rgb3(230, 230, 230);
        const wchar_t *t = TR(BTN_NAMES[i]);
        SIZE sz = text_size(g_pick_small, t);
        draw_text(dc, g_pick_small, (B.left + B.right) / 2 - sz.cx / 2, (B.top + B.bottom) / 2 - sz.cy / 2, t, tc);
    }
    for (int k = 0; k < PR_N * 4; k++) {
        int r = k / 4, i = k % 4;
        RECT B = L.rows[r][i];
        wchar_t t[40];
        RGB3 tc = i ? rgb3(220, 220, 220) : rgb3(170, 170, 170);
        if (i == 0) wcscpy(t, TR(PR_NAMES[r]));
        else if (i == 1) wcscpy(t, L"-");
        else if (i == 3) wcscpy(t, L"+");
        else prow_text(r, t, 40);
        t[39] = 0;
        HFONT f = i == 1 || i == 3 ? g_pick_font : g_pick_small;
        SIZE sz = text_size(f, t);
        int tx = i == 0 ? B.left : (B.left + B.right) / 2 - sz.cx / 2;
        draw_text(dc, f, tx, (B.top + B.bottom) / 2 - sz.cy / 2, t, tc);
    }
    {
        RECT S = L.psave;
        const wchar_t *st = g_pick.cp_save_mode && !g_pick.cp_pick ? TR(L"YUVA SEÇ") : TR(L"KAYDET");
        SIZE ts = text_size(g_pick_small, st);
        draw_text(dc, g_pick_small, (S.left + S.right - ts.cx) / 2, (S.top + S.bottom - ts.cy) / 2, st,
                  g_pick.cp_save_mode ? WHITE : rgb3(210, 210, 210));
        for (int i = 0; i < CP_N; i++) {
            RECT Q = L.preset[i];
            wchar_t nm[EQP_NAME + 4];
            RGB3 tc = rgb3(200, 200, 200);
            if (g_pick.cp_edit == i + 1) {
                _snwprintf(nm, EQP_NAME + 4, L"%ls%ls", g_pick.cp_buf, fmod(now_s(), 1.0) < 0.5 ? L"_" : L" ");
                tc = WHITE;
            } else if (g.s.cp[i].used) {
                if (g.s.cp[i].name[0]) wcsncpy(nm, g.s.cp[i].name, EQP_NAME);
                else _snwprintf(nm, EQP_NAME, TR(L"PRESET %d"), i + 1);
            } else {
                wcscpy(nm, TR(L"BOŞ"));
                tc = rgb3(110, 110, 110);
            }
            nm[EQP_NAME + 3] = 0;
            int nbw = text_size(g_pick_small, L"8").cx + 10;
            {
                wchar_t nb[4];
                _snwprintf(nb, 4, L"%d", i + 1);
                nb[3] = 0;
                SIZE ns = text_size(g_pick_small, nb);
                draw_text(dc, g_pick_small, Q.left + 2 + (nbw - ns.cx) / 2, (Q.top + Q.bottom - ns.cy) / 2, nb, rgb3(0, 0, 0));
            }
            Q.left += nbw + 2; /* geri kalan alan */
            int maxw = Q.right - Q.left - 8;
            while (wcslen(nm) > 1 && text_size(g_pick_small, nm).cx > maxw) nm[wcslen(nm) - 1] = 0;
            if (!g.s.cp[i].used && g_pick.cp_edit != i + 1) { /* boş yuva: yazı ortada */
                SIZE ts = text_size(g_pick_small, nm);
                draw_text(dc, g_pick_small, (Q.left + Q.right - ts.cx) / 2, (Q.top + Q.bottom - ts.cy) / 2, nm, tc);
            } else {
                draw_text(dc, g_pick_small, Q.left + 5, Q.top + 3, nm, tc);
            }
        }
    }
    GdiFlush();
}

static void picker_size(int *w, int *h) {
    PickLayout L = picker_layout();
    *w = L.panel.right;
    *h = L.panel.bottom;
}

static void picker_open(const RGB3 cols[7], const int cust[3]) {
    for (int i = 0; i < 7; i++) g_pick.colors[i] = cols[i];
    for (int i = 0; i < 3; i++) g_pick.cust[i] = cust[i];
    for (int i = 0; i < 3; i++) g_pick.orig[i] = cols[i];
    g_pick.active = 1;
    if (g_pick.target == 1 || g_pick.target == 2) g_pick.target = 0;
    picker_select(g_pick.target);
}

static int picker_drag(int x, int y, const PickLayout *L) {
    if (g_pick.dragging == 1) {
        double R = (L->wheel.right - L->wheel.left) / 2.0;
        double cx = (L->wheel.left + L->wheel.right) / 2.0, cy = (L->wheel.top + L->wheel.bottom) / 2.0;
        double dx = x - cx, dy = y - cy;
        g_pick.h = fmod(atan2(-dy, dx) * 180.0 / M_PI + 360.0, 360.0) / 360.0;
        g_pick.s = fmin(1.0, hypot(dx, dy) / R);
        if (g_pick.v < 0.15) g_pick.v = 1.0; /* siyahta takılı kalmasın */
    } else {
        int sh = L->slider.bottom - L->slider.top;
        g_pick.v = clampd(1.0 - (double)(y - L->slider.top) / sh, 0, 1);
    }
    picker_commit();
    return 1;
}

/* --- renk presetleri --- */
static void reconfigure(void);
static void set_eq(int on);
static void eq_schedule(void);
static void layout_edit_end(void);
#ifdef _WIN32
static void remember_windowed(void);
static void set_client_rect(int x, int y, int w, int h, int move);
static void dock_pos(void);
static void popups_place(void);
#endif
/* presetle birlikte saklanan görünüm (parametrik) ayarları; pencere konumu, ses kaynağı, EQ ve dil hariç */
static void look_get(const Settings *s, double *v) {
    int k = 0;
    v[k++] = s->bands; v[k++] = s->peak_mode; v[k++] = s->bar_width; v[k++] = s->bar_gap; v[k++] = s->segments;
    v[k++] = s->height_scale; v[k++] = s->segment_gap_ratio; v[k++] = s->ghost; v[k++] = s->glow; v[k++] = s->labels;
    v[k++] = s->fs_labels; v[k++] = s->gain_db; v[k++] = s->fall_speed; v[k++] = s->db_range;
    v[k++] = s->slope_db_per_oct; v[k++] = s->attack_ms; v[k++] = s->peak_hold_s; v[k++] = s->peak_gravity;
    v[k++] = s->fs_zoom; v[k++] = s->stereo; v[k++] = s->stereo_custom; v[k++] = s->player;
    for (int i = 0; i < 2; i++)
        for (int j = 0; j < 4; j++) v[k++] = s->lay[i][j];
}
static void look_set(Settings *s, const double *v) {
    int k = 0;
    s->bands = (int)v[k++]; s->peak_mode = (int)v[k++]; s->bar_width = (int)v[k++]; s->bar_gap = (int)v[k++];
    s->segments = (int)v[k++]; s->height_scale = v[k++]; s->segment_gap_ratio = v[k++]; s->ghost = v[k++];
    s->glow = v[k++] != 0; s->labels = v[k++] != 0; s->fs_labels = v[k++] != 0; s->gain_db = v[k++];
    s->fall_speed = v[k++]; s->db_range = v[k++]; s->slope_db_per_oct = v[k++]; s->attack_ms = v[k++];
    s->peak_hold_s = v[k++]; s->peak_gravity = v[k++]; s->fs_zoom = v[k++]; s->stereo = v[k++] != 0;
    s->stereo_custom = v[k++] != 0; s->player = v[k++] != 0;
    for (int i = 0; i < 2; i++)
        for (int j = 0; j < 4; j++) s->lay[i][j] = v[k++];
    settings_validate(s);
}

static void cp_rename(int i) {
    g_pick.cp_edit = i + 1;
    wcsncpy(g_pick.cp_buf, g.s.cp[i].name, EQP_NAME);
    g_pick.cp_buf[EQP_NAME - 1] = 0;
}

static void cp_save(int i) {
    ColorPreset *p = &g.s.cp[i];
    const Settings *s = &g.s;
    if (!p->used) p->name[0] = 0;
    p->used = 1;
    p->theme = s->theme;
    memcpy(p->custom, s->custom, sizeof p->custom);
    p->frame_w = s->frame_w;
    memcpy(p->frame, s->frame_color, sizeof p->frame);
    memcpy(p->elc, s->el_custom, sizeof p->elc);
    memcpy(p->el, s->el_col, sizeof p->el);
    p->look = 1;
    look_get(s, p->lk);
    p->lk[32] = s->label_scale;
    p->lk[33] = s->num_scale;
    p->lk[34] = s->menu_scale;
    p->lk[35] = s->seg_px;
    p->lk[36] = s->seg_bright;
    p->lk[37] = s->lab_bright;
    p->lk[30] = p->lk[31] = 0;
#ifdef _WIN32
    remember_windowed(); /* tam ekrandaysa son pencere boyutu */
    p->lk[30] = g.win_w;
    p->lk[31] = g.win_h;
#endif
    g_pick.cp_save_mode = 0;
    g_pick.cp_pick = 0;
    g_pick.cp_cur = i + 1;
    cp_rename(i);
}

static void cp_load(int i) {
    const ColorPreset *p = &g.s.cp[i];
    Settings *s = &g.s;
    s->theme = p->theme;
    memcpy(s->custom, p->custom, sizeof s->custom);
    s->frame_w = p->frame_w;
    memcpy(s->frame_color, p->frame, sizeof s->frame_color);
    memcpy(s->el_custom, p->elc, sizeof s->el_custom);
    memcpy(s->el_col, p->el, sizeof s->el_col);
    if (p->look) { /* segment, bant, genişlik, yükseklik, stereo... hepsi */
        int bands = s->bands, stereo = s->stereo;
        look_set(s, p->lk);
        if (p->lk[32] > 0) s->label_scale = clampd(p->lk[32], 0.5, 3.0);
        if (p->lk[33] > 0) s->num_scale = clampd(p->lk[33], 0.5, 3.0);
        if (p->lk[34] > 0) s->menu_scale = clampd(p->lk[34], 0.7, 2.0);
        if (p->lk[35] >= 0) s->seg_px = clampi((int)p->lk[35], 0, 200);
        if (p->lk[36] > 0) s->seg_bright = clampd(p->lk[36], 0.2, 3.0);
        if (p->lk[37] > 0) s->lab_bright = clampd(p->lk[37], 0.2, 3.0);
        if (!s->stereo && g.edit_layout) layout_edit_end();
        if (bands != s->bands) {
            reconfigure();
            if (g.eq_open) set_eq(1);
            eq_schedule();
        }
        if (bands != s->bands || stereo != s->stereo) {
            peaks_reset();
            memset(g_level, 0, sizeof g_level);
        }
#ifdef _WIN32
        int ww = (int)p->lk[30], wh = (int)p->lk[31];
        if (ww >= 200 && wh >= 100) { /* pencere boyutu: sol üst köşe yerinde kalır */
            remember_windowed();
            g.win_w = ww;
            g.win_h = wh;
            if (!g.fullscreen && !IsZoomed(g.hwnd)) {
                set_client_rect(g.win_x, g.win_y, ww, wh, 0);
                if (g.docked) dock_pos();
            }
            popups_place();
        }
#endif
        g.force_full = 1;
    }
    g_pick.cp_cur = i + 1;
    g_pick.cp_edit = 0;
    picker_reload();
    osd(TR(L"PRESET: %ls"), p->name[0] ? p->name : TR(L"(ADSIZ)"));
}

/* ad yazma: 1 = tuş tüketildi */
static int cp_edit_key(int vk) {
    if (!g_pick.cp_edit) return 0;
    int i = g_pick.cp_edit - 1;
    if (vk == VK_RETURN) {
        wcsncpy(g.s.cp[i].name, g_pick.cp_buf, EQP_NAME);
        g.s.cp[i].name[EQP_NAME - 1] = 0;
        g_pick.cp_edit = 0;
    } else if (vk == VK_ESCAPE) {
        g_pick.cp_edit = 0;
    } else if (vk == VK_BACK) {
        size_t n = wcslen(g_pick.cp_buf);
        if (n) g_pick.cp_buf[n - 1] = 0;
    }
    return 1;
}

static int cp_edit_char(wchar_t ch) {
    if (!g_pick.cp_edit) return 0;
    size_t n = wcslen(g_pick.cp_buf);
    if (ch >= 32 && ch != 127 && n < EQP_NAME - 1) {
        g_pick.cp_buf[n] = (wchar_t)towupper(ch);
        g_pick.cp_buf[n + 1] = 0;
    }
    return 1;
}

/* renk penceresinde etkileşimli yer mi? (değilse tıklayınca pencere taşınır) */
static int picker_hit(int x, int y) {
    PickLayout L = picker_layout();
    POINT p = {x, y};
    double R = (L.wheel.right - L.wheel.left) / 2.0;
    if (hypot(x - (L.wheel.left + L.wheel.right) / 2.0, y - (L.wheel.top + L.wheel.bottom) / 2.0) <= R + 4) return 1;
    if (PtInRect(&L.slider, p) || PtInRect(&L.psave, p)) return 1;
    for (int i = 0; i < 5; i++)
        if (PtInRect(&L.buttons[i], p)) return 1;
    for (int i = 0; i < 4; i++)
        for (int r = 0; r < PR_N && i; r++)
            if (PtInRect(&L.rows[r][i], p)) return 1;
    for (int i = 0; i < CP_N; i++)
        if (PtInRect(&L.preset[i], p)) return 1;
    return 0;
}

/* fare: renkler değiştiyse 1 döner */
#ifdef _WIN32
static void menu_preview(void);
static void menu_preview_tick(void);
#endif
/* satır değişince: o satırın adı ve yeni değeri */
static void prow_feedback(int r) {
    wchar_t v[40];
    prow_text(r, v, 40);
    /* etiket boyu / parlaklığı: bilgi yazısı başlıkların yerine çıkıp onları gizlerdi, değişim görünmezdi */
    if (r == PR_LABEL || r == PR_LABBR) g.osd_until = 0;
    else osd(L"%ls  %ls", TR(PR_NAMES[r]), v);
#ifdef _WIN32
    if (r == PR_MENU) menu_preview();
#endif
}

/* satırın (yazı, -, değer, +) üstünde fare tekeri: adım adım değiştirir; renkler yeniden uygulanacaksa 1 */
static int picker_wheel(int x, int y, int steps) {
    PickLayout L = picker_layout();
    for (int r = 0; r < PR_N; r++) {
        RECT a = L.rows[r][0];
        a.right = L.rows[r][3].right;
        a.top -= 3; a.bottom += 3; /* satır arası boşluk da sayılsın */
        POINT p = {x, y};
        if (!PtInRect(&a, p)) continue;
        for (int i = 0; i < abs(steps); i++) prow_change(r, steps > 0 ? 1 : -1);
        prow_feedback(r);
        return r == PR_FRAME;
    }
    return 0;
}

static int picker_mouse(UINT type, int x, int y, int shift) {
    PickLayout L = picker_layout();
    POINT p = {x, y};
    if (type == WM_RBUTTONDOWN) {
        for (int i = 0; i < CP_N; i++)
            if (PtInRect(&L.preset[i], p) && g.s.cp[i].used) { /* sağ tık: yuvayı sil */
                memset(&g.s.cp[i], 0, sizeof g.s.cp[i]);
                if (g_pick.cp_cur == i + 1) g_pick.cp_cur = 0;
                if (g_pick.cp_edit == i + 1) g_pick.cp_edit = 0;
                osd(TR(L"PRESET %d SILINDI"), i + 1);
            }
        return 0;
    }
    if (type == WM_LBUTTONDOWN) {
        double R = (L.wheel.right - L.wheel.left) / 2.0;
        double cx = (L.wheel.left + L.wheel.right) / 2.0, cy = (L.wheel.top + L.wheel.bottom) / 2.0;
        if (hypot(x - cx, y - cy) <= R + 4) g_pick.dragging = 1;
        else if (PtInRect(&L.slider, p)) g_pick.dragging = 2;
        else {
            for (int i = 0; i < 5; i++)
                if (PtInRect(&L.buttons[i], p)) picker_select(BTN_TARGET[i]);
            for (int r = 0; r < PR_N; r++) {
                int op = PtInRect(&L.rows[r][1], p) ? -1 : PtInRect(&L.rows[r][3], p) ? 1 : PtInRect(&L.rows[r][2], p) ? 0 : 9;
                if (op == 9) continue;
                prow_change(r, op);
                prow_feedback(r);
                return r == PR_FRAME; /* çerçeve: renkler yeniden uygulanır */
            }
            if (PtInRect(&L.psave, p)) {
                if (g_pick.cp_save_mode && g_pick.cp_pick) { /* yuva seçildi: kırmızı KAYDET o yuvaya kaydeder */
                    cp_save(g_pick.cp_pick - 1);
                } else {
                    g_pick.cp_save_mode = !g_pick.cp_save_mode;
                    g_pick.cp_pick = 0;
                }
                g_pick.cp_edit = 0;
                return 0;
            }
            for (int i = 0; i < CP_N; i++)
                if (PtInRect(&L.preset[i], p)) {
                    double t = now_s();
                    int dbl = g_pick.cp_click_i == i + 1 && t - g_pick.cp_click_t < 0.4;
                    g_pick.cp_click_i = i + 1;
                    g_pick.cp_click_t = t;
                    if (shift) cp_save(i);
                    else if (g_pick.cp_save_mode) g_pick.cp_pick = i + 1; /* önce yuva seçilir */
                    else if (dbl && g.s.cp[i].used) cp_rename(i);
                    else if (g.s.cp[i].used) cp_load(i);
                    return 0; /* ayarlar doğrudan değişti; picker_apply gerekmez */
                }
            return 0;
        }
        return picker_drag(x, y, &L);
    }
    if (type == WM_MOUSEMOVE && g_pick.dragging) return picker_drag(x, y, &L);
    if (type == WM_LBUTTONUP) g_pick.dragging = 0;
    return 0;
}

/* klavye: işlendiyse 1, renk değiştiyse *changed=1 */
static int picker_key(int vk, int *changed) {
    *changed = 0;
    if (vk == '1' || vk == VK_NUMPAD1) { picker_select(0); return 1; }
    if (vk == '2' || vk == VK_NUMPAD2) { picker_select(6); return 1; }
    if (vk == '3' || vk == VK_NUMPAD3) { picker_select(4); return 1; }
    if (vk == '4' || vk == VK_NUMPAD4) { picker_select(5); return 1; }
    if (vk == '5' || vk == VK_NUMPAD5) { picker_select(3); return 1; }
    if (vk == '0' || vk == VK_NUMPAD0) return 1; /* Görünüm açıkken 0 bir şey yapmaz */
    if (vk == VK_LEFT || vk == VK_RIGHT) g_pick.h = fmod(g_pick.h + (vk == VK_RIGHT ? 1 : -1) / 120.0 + 1.0, 1.0);
    else if (vk == VK_UP || vk == VK_DOWN) g_pick.s = clampd(g_pick.s + (vk == VK_UP ? 0.03 : -0.03), 0, 1);
    else if (vk == VK_PRIOR || vk == VK_NEXT) g_pick.v = clampd(g_pick.v + (vk == VK_PRIOR ? 0.03 : -0.03), 0, 1);
    else return 0;
    picker_commit();
    *changed = 1;
    return 1;
}

/* ======================================================================
 * Pencere / tam ekran yönetimi
 * ====================================================================== */
static int g_osd_always; /* bu mesaj OSD kapalıyken de gösterilir (Ctrl+S) */
static void osd(const wchar_t *fmt, ...) {
    va_list ap;
    g_osd_always = 0;
    va_start(ap, fmt);
    _vsnwprintf(g.osd_text, 127, fmt, ap);
    va_end(ap);
    g.osd_text[127] = 0;
    g.osd_until = now_s() + 1.5; /* bütün bilgi yazıları 1.5 sn */
}

static const Theme *current_theme(void) {
    if (g.s.theme == THEME_CUSTOM) {
        g.custom_theme = make_custom(g.s.custom);
        return &g.custom_theme;
    }
    return &THEMES[g.s.theme];
}

static void dock_pos(void);
static void dock_register(void);
static void dock_unregister(void);

#ifdef _WIN32
static DWORD windowed_style(void) {
    /* başlıksız: WS_THICKFRAME kenarlardan boyutlandırmayı sağlar; çerçeve WM_NCCALCSIZE ile gizlenir */
    return g.hide_titlebar ? (WS_POPUP | WS_THICKFRAME | WS_SYSMENU | WS_MINIMIZEBOX | WS_VISIBLE)
                           : (WS_OVERLAPPEDWINDOW | WS_VISIBLE);
}

static int frameless(void) { return g.hide_titlebar && !g.fullscreen; }

static void adjust_rect(RECT *r, DWORD style) {
    if (frameless()) return; /* istemci alanı = pencere */
    AdjustWindowRectEx(r, style, FALSE, 0);
}

/* istemci alanı (x, y, w, h) olacak şekilde pencereyi yerleştir */
static void set_client_rect(int x, int y, int w, int h, int move) {
    RECT r = {x, y, x + w, y + h};
    adjust_rect(&r, (DWORD)GetWindowLongPtrW(g.hwnd, GWL_STYLE));
    SetWindowPos(g.hwnd, g.on_top ? HWND_TOPMOST : HWND_NOTOPMOST, r.left, r.top, r.right - r.left, r.bottom - r.top,
                 SWP_FRAMECHANGED | SWP_SHOWWINDOW | (move ? 0 : SWP_NOMOVE));
}

static void client_screen_rect(int *x, int *y, int *w, int *h) {
    RECT rc;
    GetClientRect(g.hwnd, &rc);
    POINT p = {0, 0};
    ClientToScreen(g.hwnd, &p);
    *x = p.x; *y = p.y; *w = rc.right; *h = rc.bottom;
}

static void remember_windowed(void) {
    if (g.fullscreen || IsIconic(g.hwnd) || IsZoomed(g.hwnd)) return;
    int x, y, w, h;
    client_screen_rect(&x, &y, &w, &h);
    if (w >= 50 && h >= 50) { g.win_x = x; g.win_y = y; g.win_w = w; g.win_h = h; }
}

static void update_cursor(void) {
    int hide = g.fullscreen && !g_pick.active && !g.edit_layout;
    SetCursor(hide ? NULL : LoadCursorW(NULL, (LPCWSTR)IDC_ARROW));
}

static void set_fullscreen(int on) {
    if (on == g.fullscreen) return;
    if (on) {
        /* tam ekrandan dönünce aynı yer/boyut kullanılsın; ayrıca tam ekrandaki
           analizör bu pencere boyutunu referans alır (ölçek 1.0 = pencere boyutu) */
        remember_windowed();
        g.s.fs_zoom = 1.0; /* tam ekran her zaman pencerenin o anki ölçüsüyle açılır (Z/X o oturumluk) */
        dock_unregister(); /* tam ekranda çalışma alanı rezervi kalksın */
        g.fullscreen = 1;
        MONITORINFO mi;
        mi.cbSize = sizeof mi;
        GetMonitorInfoW(MonitorFromWindow(g.hwnd, MONITOR_DEFAULTTONEAREST), &mi);
        RECT r = mi.rcMonitor;
        g.fs_mon = r;
        SetWindowLongPtrW(g.hwnd, GWL_STYLE, WS_POPUP | WS_VISIBLE);
        SetWindowPos(g.hwnd, g.on_top ? HWND_TOPMOST : HWND_TOP, r.left, r.top, r.right - r.left, r.bottom - r.top,
                     SWP_FRAMECHANGED | SWP_SHOWWINDOW);
        SetForegroundWindow(g.hwnd);
    } else {
        g.fullscreen = 0;
        SetWindowLongPtrW(g.hwnd, GWL_STYLE, windowed_style());
        set_client_rect(g.win_x, g.win_y, g.win_w, g.win_h, 1);
        if (g.docked) dock_register();
    }
    update_cursor();
    popups_place();
}

static void set_titlebar_hidden(int hidden) {
    int x, y, w, h;
    client_screen_rect(&x, &y, &w, &h);
    g.hide_titlebar = hidden;
    if (g.fullscreen) return; /* tam ekrandan çıkınca uygulanır */
    SetWindowLongPtrW(g.hwnd, GWL_STYLE, windowed_style());
    set_client_rect(x, y, w, h, 1);
    dock_pos();
}

static void set_on_top(int on) {
    g.on_top = on;
    SetWindowPos(g.hwnd, on ? HWND_TOPMOST : HWND_NOTOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
}
#elif defined(RQ_MAC)
#include "mac_win.inc"
#else
#include "linux_win.inc"
#endif

static void save_settings(void) {
    Settings *s = &g.s;
    s->start_fullscreen = g.fullscreen;
    s->hide_titlebar = g.hide_titlebar;
    s->always_on_top = g.on_top;
    remember_windowed();
    if (g.win_w > 0) {
        s->window_w = g.win_w;
        s->window_h = g.win_h;
        s->window_x = g.win_x;
        s->window_y = g.win_y;
        s->has_pos = 1;
    }
    settings_save(s);
}

/* tam ekranda analizör alanı: ekranın tüm genişliği, yükseklik = pencere yüksekliği x ölçek;
   pencere modundaki dikey yerinde kalır (ölçek değişince merkezi etrafında büyür, ekrandan taşmaz) */
static RECT fs_viewport(int W, int H, double *z_out, double *zmax_out) {
    int bw = g.win_w > 0 ? g.win_w : 1280, bh = g.win_h > 0 ? g.win_h : 720;
    double zmax = (double)H / bh;
    double z = fmin(g.s.fs_zoom, zmax);
    int vw = W, vh = (int)(bh * z);
    int cx = W / 2, cy = H / 2;
    if (g.fs_mon.right > g.fs_mon.left && g.win_w > 0) {
        cx = g.win_x - g.fs_mon.left + bw / 2;
        cy = g.win_y - g.fs_mon.top + bh / 2;
    }
    int x = cx - vw / 2, y = cy - vh / 2;
    if (x + vw > W) x = W - vw;
    if (y + vh > H) y = H - vh;
    if (x < 0) x = 0;
    if (y < 0) y = 0;
    RECT r = {x, y, x + vw, y + vh};
    if (z_out) *z_out = z;
    if (zmax_out) *zmax_out = zmax;
    return r;
}

#ifdef _WIN32
/* ======================================================================
 * Stereo: iki analizörün arasında çalan parça kumandası
 * (önceki / oynat-duraklat / sonraki / tekrar, altında albüm kapağı, altında kayan parça adı)
 * ====================================================================== */
#include "media_win.inc"
#include <endpointvolume.h>
static const GUID MY_IID_IAudioEndpointVolume = {0x5CDF2C82, 0x841E, 0x4546, {0x97, 0x22, 0x0C, 0xF7, 0x40, 0x78, 0x22, 0x9A}};

#define ICON_N 256 /* kaynak simgesi tamponu */
static int player_on(void) { return 0; } /* kumanda kaldırıldı (kullanıcı, 2026-11-08) */

/* kumanda: yalnızca önceki / oynat-duraklat / sonraki; boşluğun ortasında (kapak ve yazı yok) */
static int player_ib(int maxw, int maxh) {
    int ib = (int)fmin(maxw / 4.4, maxh * 0.14);
    if (ib > 56) ib = 56;
    return ib < 14 ? 0 : ib;
}

/* kumandayı iki panelin arasındaki boşluğa yerleştir */
static void player_place(const PanelSpec *sp) {
    SetRectEmpty(&g.player_rc);
    for (int i = 0; i < 4; i++) SetRectEmpty(&g.pl_btn[i]);
    int x0 = sp[0].vp.right, x1 = sp[1].vp.left;
    int t = sp[0].vp.top < sp[1].vp.top ? sp[0].vp.top : sp[1].vp.top;
    int b = sp[0].vp.bottom > sp[1].vp.bottom ? sp[0].vp.bottom : sp[1].vp.bottom;
    int ib = player_ib(x1 - x0 - 12, b - t);
    if (!ib) return; /* sığmıyor */
    ib = (int)lround(ib * g.s.num_scale); /* K / Shift+K; merkez aynı kalır */
    int maxib = (int)((x1 - x0 - 4) / 4.2);
    if (ib > maxib) ib = maxib;
    if (ib > b - t) ib = b - t;
    if (ib < 8) ib = 8;
    int gx = (int)(ib * 0.6), w = 3 * ib + 2 * gx;
    int cx = (x0 + x1) / 2, cy = (t + b) / 2;
    SetRect(&g.player_rc, cx - w / 2, cy - ib / 2, cx - w / 2 + w, cy - ib / 2 + ib);
    g.pl_ib = ib;
    for (int i = 0; i < 3; i++) {
        int bx = g.player_rc.left + i * (ib + gx);
        SetRect(&g.pl_btn[i], bx, g.player_rc.top, bx + ib, g.player_rc.top + ib);
    }
}

/* simgeler: birim karede içeride mi? (u, v: 0..1, v aşağı) */
static int tri_in(double u, double v, double ax, double ay, double bx, double by, double cx, double cy) {
    double d1 = (u - bx) * (ay - by) - (ax - bx) * (v - by);
    double d2 = (u - cx) * (by - cy) - (bx - cx) * (v - cy);
    double d3 = (u - ax) * (cy - ay) - (cx - ax) * (v - ay);
    int neg = d1 < 0 || d2 < 0 || d3 < 0, pos = d1 > 0 || d2 > 0 || d3 > 0;
    return !(neg && pos);
}
static int icon_in(int kind, double u, double v) {
    switch (kind) {
    case 0: /* önceki: |◀◀ */
        return (u >= 0.14 && u <= 0.22 && v >= 0.24 && v <= 0.76) || tri_in(u, v, 0.55, 0.24, 0.55, 0.76, 0.22, 0.5) ||
               tri_in(u, v, 0.88, 0.24, 0.88, 0.76, 0.55, 0.5);
    case 1: /* oynat ▶ */
        return tri_in(u, v, 0.28, 0.16, 0.28, 0.84, 0.86, 0.5);
    case 2: /* duraklat ❚❚ */
        return v >= 0.18 && v <= 0.82 && ((u >= 0.26 && u <= 0.43) || (u >= 0.57 && u <= 0.74));
    case 3: /* sonraki: ▶▶| */
        return (u >= 0.78 && u <= 0.86 && v >= 0.24 && v <= 0.76) || tri_in(u, v, 0.12, 0.24, 0.12, 0.76, 0.45, 0.5) ||
               tri_in(u, v, 0.45, 0.24, 0.45, 0.76, 0.78, 0.5);
    case 5: { /* hoparlör + ses dalgaları */
        if (u >= 0.10 && u <= 0.30 && v >= 0.38 && v <= 0.62) return 1;
        if (tri_in(u, v, 0.30, 0.38, 0.54, 0.14, 0.54, 0.86) || tri_in(u, v, 0.30, 0.38, 0.30, 0.62, 0.54, 0.86)) return 1;
        double dx = u - 0.54, dy = v - 0.5, r = sqrt(dx * dx + dy * dy);
        if (dx > 0.06 && fabs(dy) < dx * 1.1 && (fabs(r - 0.18) < 0.04 || fabs(r - 0.32) < 0.04)) return 1;
        return 0;
    }
    default: { /* tekrar: açık halka + ok */
        double dx = u - 0.5, dy = 0.5 - v, r = sqrt(dx * dx + dy * dy);
        double a = atan2(dy, dx) * 180.0 / M_PI; /* -180..180, saat yönünün tersi */
        if (fabs(r - 0.30) <= 0.055 && !(a > 35 && a < 95)) return 1;
        /* ok ucu: halkanın 95° ucunda, saat yönünün tersine (sola) bakar */
        double ex = 0.5 + 0.30 * cos(95 * M_PI / 180), ey = 0.5 - 0.30 * sin(95 * M_PI / 180);
        return tri_in(u, v, ex + 0.02, ey - 0.15, ex + 0.02, ey + 0.15, ex - 0.17, ey);
    }
    }
}
static void icon_draw(Buf *b, RECT r, int kind, RGB3 c) {
    int w = r.right - r.left, h = r.bottom - r.top;
    for (int y = 0; y < h; y++) {
        int yy = r.top + y;
        if (yy < 0 || yy >= b->h) continue;
        for (int x = 0; x < w; x++) {
            int xx = r.left + x;
            if (xx < 0 || xx >= b->w) continue;
            int cov = 0;
            for (int sy = 0; sy < 4; sy++)
                for (int sx = 0; sx < 4; sx++) cov += icon_in(kind, (x + (sx + 0.5) / 4) / w, (y + (sy + 0.5) / 4) / h);
            if (!cov) continue;
            uint32_t *d = b->p + (size_t)yy * b->w + xx, v = *d;
            int dr = (v >> 16) & 255, dg = (v >> 8) & 255, db = v & 255;
            dr += (c.r - dr) * cov / 16;
            dg += (c.g - dg) * cov / 16;
            db += (c.b - db) * cov / 16;
            *d = ((uint32_t)dr << 16) | ((uint32_t)dg << 8) | (uint32_t)db;
        }
    }
}

/* albüm kapağını kumanda boyutuna ölçekle (çift doğrusal, en-boy korunur) */
static void player_scale_art(int size) {
    EnterCriticalSection(&g_media.cs);
    /* kapak yoksa seçili kaynağın simgesi */
    int use_media = g_media.have && g_media.art;
    const uint32_t *src = use_media ? g_media.art : g.app_icon;
    int ver = use_media ? g_media.art_ver * 2 : g.app_icon_ver * 2 + 1;
    if (ver == g.pl_art_ver && size == g.pl_art_size) {
        LeaveCriticalSection(&g_media.cs);
        return;
    }
    g.pl_art_ver = ver;
    g.pl_art_size = size;
    g.pl_has_art = src != NULL;
    buf_alloc(&g.pl_artbuf, size, size);
    memset(g.pl_artbuf.p, 0, (size_t)size * size * 4);
    if (src) {
        int sw = use_media ? g_media.art_w : ICON_N, sh = use_media ? g_media.art_h : ICON_N;
        double k = fmin((double)size / sw, (double)size / sh);
        int dw = (int)(sw * k), dh = (int)(sh * k), ox = (size - dw) / 2, oy = (size - dh) / 2;
        for (int y = 0; y < dh; y++) {
            double fy = (y + 0.5) / k - 0.5;
            int y0 = (int)floor(fy);
            double ty = fy - y0;
            int ya = y0 < 0 ? 0 : y0 >= sh ? sh - 1 : y0, yb = y0 + 1 >= sh ? sh - 1 : y0 + 1 < 0 ? 0 : y0 + 1;
            for (int x = 0; x < dw; x++) {
                double fx = (x + 0.5) / k - 0.5;
                int x0 = (int)floor(fx);
                double tx = fx - x0;
                int xa = x0 < 0 ? 0 : x0 >= sw ? sw - 1 : x0, xb = x0 + 1 >= sw ? sw - 1 : x0 + 1 < 0 ? 0 : x0 + 1;
                uint32_t p00 = src[ya * sw + xa], p01 = src[ya * sw + xb];
                uint32_t p10 = src[yb * sw + xa], p11 = src[yb * sw + xb];
                uint32_t o = 0;
                for (int sh_ = 0; sh_ < 24; sh_ += 8) {
                    double a = ((p00 >> sh_) & 255) * (1 - tx) + ((p01 >> sh_) & 255) * tx;
                    double c = ((p10 >> sh_) & 255) * (1 - tx) + ((p11 >> sh_) & 255) * tx;
                    o |= (uint32_t)(a * (1 - ty) + c * ty + 0.5) << sh_;
                }
                g.pl_artbuf.p[(size_t)(oy + y) * size + ox + x] = o;
            }
        }
    }
    LeaveCriticalSection(&g_media.cs);
}

static void player_draw(Dib *scr, RGB3 lab) {
    RECT R = g.player_rc;
    if (IsRectEmpty(&R) || !g_sc.font) return;
    media_start();
    Buf *b = &scr->b;
    GdiFlush();
    /* zemin: arka plandan geri yükle */
    for (int y = R.top; y < R.bottom; y++) {
        if (y < 0 || y >= b->h || y >= g_sc.bg.b.h) continue;
        int x0 = R.left < 0 ? 0 : R.left, x1 = R.right > b->w ? b->w : R.right;
        if (x1 > x0) memcpy(b->p + (size_t)y * b->w + x0, g_sc.bg.b.p + (size_t)y * b->w + x0, (size_t)(x1 - x0) * 4);
    }
    EnterCriticalSection(&g_media.cs);
    int playing = g_media.playing;
    int no_ses = g_media.ok && !g_media.have; /* çalan medya oturumu yok */
#ifdef RQ_MEDIA_FAKE
    no_ses = !g_media.have;
#endif
    LeaveCriticalSection(&g_media.cs);
    double t = now_s();
    /* önceki / oynat-duraklat / sonraki */
    for (int i = 0; i < 3; i++) {
        g.pl_use[i] = g.pl_btn[i];
        RGB3 c = no_ses ? cscale(lab, 0.3) : lab;
        if (g.pl_flash == i + 1 && t - g.pl_flash_t < 0.18) c = cmix(c, WHITE, 0.6);
        int kind = i == 0 ? 0 : i == 1 ? (playing ? 2 : 1) : 3;
        icon_draw(b, g.pl_use[i], kind, c);
    }
    SetRectEmpty(&g.pl_use[3]);
}

static void app_activate(void);
static int player_art_hit(int x, int y);
/* tıklama: kumanda düğmeleri ve sol paneldeki SPOTIFY ON/OFF; işlendiyse 1 */
static int player_click(int x, int y) {
    if (!player_on()) return 0; /* kumanda kaldırıldı */
    POINT p = {x, y};
    if (g.s.stereo && g_sc.np == 2 && PtInRect(&g_sc.p[0].toggle, p)) {
        g.s.player = !g.s.player;
        g.force_full = 1;
        return 1;
    }
    if (!player_on() || IsRectEmpty(&g.player_rc)) return 0;
    static const int CMD[3] = {MC_PREV, MC_PLAYPAUSE, MC_NEXT};
    for (int i = 0; i < 3; i++)
        if (PtInRect(&g.pl_use[i], p)) {
            if (i == 1) g_media.playing = !g_media.playing; /* hemen göster; oturum birazdan doğrular */
            media_send(CMD[i]);
            g.pl_flash = i + 1;
            g.pl_flash_t = now_s();
            return 1;
        }
    return 0;
}

/* ======================================================================
 * Ses kaynağı seçimi: o an ses oturumu açık uygulamalar (Spotify, tarayıcı, VLC...)
 * ====================================================================== */
#include <audiopolicy.h>
#include <tlhelp32.h>
static const GUID MY_IID_IAudioSessionManager2 = {0x77aa99a0, 0x1bd6, 0x484f, {0x8b, 0xc7, 0x2c, 0x65, 0x4c, 0x9a, 0x9b, 0x6f}};
static const GUID MY_IID_IAudioSessionControl2 = {0xbfb7ff88, 0x7239, 0x4fc9, {0x8f, 0xa2, 0x07, 0xc9, 0x50, 0xbe, 0x9c, 0x6d}};
static const GUID MY_IID_ISimpleAudioVolume = {0x87CE5498, 0x68D6, 0x44E5, {0x92, 0x15, 0x6D, 0xA4, 0x7E, 0xF8, 0x83, 0xD8}};

#define APP_MAX 48
typedef struct { wchar_t exe[64], name[64], path[MAX_PATH], aumid[128]; DWORD pid; int active, media; } AppSrc;
static AppSrc g_apps[APP_MAX];
static int g_napps;

/* işlemin exe adı (küçük harf, yolsuz) */
static int pid_exe(DWORD pid, wchar_t *out, int n) {
    out[0] = 0;
    HANDLE ph = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!ph) return 0;
    wchar_t path[MAX_PATH];
    DWORD len = MAX_PATH;
    int ok = QueryFullProcessImageNameW(ph, 0, path, &len);
    CloseHandle(ph);
    if (!ok) return 0;
    const wchar_t *b = wcsrchr(path, L'\\');
    b = b ? b + 1 : path;
    wcsncpy(out, b, n - 1);
    out[n - 1] = 0;
    for (wchar_t *c = out; *c; c++) *c = towlower(*c);
    return 1;
}

/* aynı exe adıyla en üstteki ata işlem (tarayıcıların sesi alt işlemlerde çalar; ağacın kökü yakalanır) */
static DWORD pid_root(DWORD pid, const wchar_t *exe) {
    HANDLE sn = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (sn == INVALID_HANDLE_VALUE) return pid;
    for (int depth = 0; depth < 16; depth++) {
        PROCESSENTRY32W pe;
        pe.dwSize = sizeof pe;
        DWORD parent = 0;
        for (BOOL ok = Process32FirstW(sn, &pe); ok; ok = Process32NextW(sn, &pe))
            if (pe.th32ProcessID == pid) { parent = pe.th32ParentProcessID; break; }
        if (!parent) break;
        int same = 0;
        pe.dwSize = sizeof pe;
        for (BOOL ok = Process32FirstW(sn, &pe); ok; ok = Process32NextW(sn, &pe))
            if (pe.th32ProcessID == parent) { same = !_wcsicmp(pe.szExeFile, exe); break; }
        if (!same) break;
        pid = parent;
    }
    CloseHandle(sn);
    return pid;
}

static void app_friendly(const wchar_t *exe, const wchar_t *disp, wchar_t *out, int n) {
    static const wchar_t *const MAP[][2] = {
        {L"spotify.exe", L"Spotify"}, {L"chrome.exe", L"Google Chrome"}, {L"msedge.exe", L"Microsoft Edge"},
        {L"firefox.exe", L"Firefox"}, {L"opera.exe", L"Opera"}, {L"brave.exe", L"Brave"}, {L"vlc.exe", L"VLC"},
        {L"winamp.exe", L"Winamp"}, {L"foobar2000.exe", L"foobar2000"}, {L"wmplayer.exe", L"Windows Media Player"},
        {L"microsoft.media.player.exe", L"Media Player"}, {L"music.ui.exe", L"Groove"}, {L"discord.exe", L"Discord"},
        {L"aimp.exe", L"AIMP"}, {L"musicbee.exe", L"MusicBee"}, {L"itunes.exe", L"iTunes"}, {L"mpc-hc64.exe", L"MPC-HC"},
        {L"potplayermini64.exe", L"PotPlayer"}, {L"deezer.exe", L"Deezer"}, {L"tidal.exe", L"TIDAL"},
        {L"applemusic.exe", L"Apple Music"}, {L"ms-teams.exe", L"Teams"}, {L"zoom.exe", L"Zoom"},
    };
    for (size_t i = 0; i < sizeof MAP / sizeof *MAP; i++)
        if (!wcscmp(exe, MAP[i][0])) { wcsncpy(out, MAP[i][1], n - 1); out[n - 1] = 0; return; }
    if (disp && disp[0] && disp[0] != L'@') { wcsncpy(out, disp, n - 1); out[n - 1] = 0; return; }
    wcsncpy(out, exe, n - 1);
    out[n - 1] = 0;
    wchar_t *dot = wcsrchr(out, L'.');
    if (dot) *dot = 0;
    if (out[0]) out[0] = towupper(out[0]);
}

/* varsayılan çıkıştaki her uygulama oturumu için fn (sistem sesleri ve bu program hariç) */
typedef void (*SessFn)(IAudioSessionControl2 *c2, DWORD pid, void *ctx);
static int sess_each(SessFn fn, void *ctx) {
    IMMDeviceEnumerator *en = NULL;
    IMMDevice *dev = NULL;
    IAudioSessionManager2 *mgr = NULL;
    IAudioSessionEnumerator *se = NULL;
    int ok = 0;
    if (SUCCEEDED(CoCreateInstance(&MY_CLSID_MMDeviceEnumerator, NULL, CLSCTX_ALL, &MY_IID_IMMDeviceEnumerator, (void **)&en)) &&
        SUCCEEDED(IMMDeviceEnumerator_GetDefaultAudioEndpoint(en, eRender, eConsole, &dev)) &&
        SUCCEEDED(IMMDevice_Activate(dev, &MY_IID_IAudioSessionManager2, CLSCTX_ALL, NULL, (void **)&mgr)) &&
        SUCCEEDED(IAudioSessionManager2_GetSessionEnumerator(mgr, &se))) {
        int cnt = 0;
        IAudioSessionEnumerator_GetCount(se, &cnt);
        ok = 1;
        for (int i = 0; i < cnt; i++) {
            IAudioSessionControl *c = NULL;
            IAudioSessionControl2 *c2 = NULL;
            if (FAILED(IAudioSessionEnumerator_GetSession(se, i, &c))) continue;
            if (SUCCEEDED(IAudioSessionControl_QueryInterface(c, &MY_IID_IAudioSessionControl2, (void **)&c2))) {
                DWORD pid = 0;
                AudioSessionState st = AudioSessionStateExpired;
                IAudioSessionControl2_GetState(c2, &st);
                if (IAudioSessionControl2_IsSystemSoundsSession(c2) != S_OK && SUCCEEDED(IAudioSessionControl2_GetProcessId(c2, &pid)) &&
                    pid && pid != GetCurrentProcessId() && st != AudioSessionStateExpired)
                    fn(c2, pid, ctx);
                IAudioSessionControl2_Release(c2);
            }
            IAudioSessionControl_Release(c);
        }
    }
    if (se) IAudioSessionEnumerator_Release(se);
    if (mgr) IAudioSessionManager2_Release(mgr);
    if (dev) IMMDevice_Release(dev);
    if (en) IMMDeviceEnumerator_Release(en);
    return ok;
}

static int pid_path(DWORD pid, wchar_t *out, DWORD n) {
    out[0] = 0;
    HANDLE ph = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!ph) return 0;
    int ok = QueryFullProcessImageNameW(ph, 0, out, &n);
    CloseHandle(ph);
    if (!ok) out[0] = 0;
    return out[0] != 0;
}

static void scan_fn(IAudioSessionControl2 *c2, DWORD pid, void *ctx) {
    (void)ctx;
    wchar_t exe[64];
    if (!pid_exe(pid, exe, 64)) return;
    AudioSessionState st = AudioSessionStateInactive;
    IAudioSessionControl2_GetState(c2, &st);
    for (int i = 0; i < g_napps; i++)
        if (!wcscmp(g_apps[i].exe, exe)) {
            g_apps[i].active |= st == AudioSessionStateActive;
            if (!g_apps[i].pid) g_apps[i].pid = pid;
            if (!g_apps[i].path[0]) pid_path(pid, g_apps[i].path, MAX_PATH);
            return;
        }
    if (g_napps >= APP_MAX) return;
    AppSrc *A = &g_apps[g_napps++];
    memset(A, 0, sizeof *A);
    wcscpy(A->exe, exe);
    A->pid = pid;
    pid_path(pid, A->path, MAX_PATH);
    A->active = st == AudioSessionStateActive;
    LPWSTR dn = NULL;
    IAudioSessionControl2_GetDisplayName(c2, &dn);
    app_friendly(exe, dn, A->name, 64);
    if (dn) CoTaskMemFree(dn);
}

/* bilinen oynatıcılar: kuruluysa (kapalı olsa da) listelenir. yol %DEGISKEN% içerebilir; "@exe" = App Paths kaydı */
typedef struct { const wchar_t *exe, *name, *p1, *p2, *aumid; } KnownPlayer;
static const KnownPlayer KNOWN_PLAYERS[] = {
    {L"spotify.exe", L"Spotify", L"%APPDATA%\\Spotify\\Spotify.exe", NULL, L"SpotifyAB.SpotifyMusic_zpdnekdrzrea0!Spotify"},
    {L"chrome.exe", L"Google Chrome", L"@chrome.exe", L"%ProgramFiles%\\Google\\Chrome\\Application\\chrome.exe", NULL},
    {L"msedge.exe", L"Microsoft Edge", L"@msedge.exe", L"%ProgramFiles(x86)%\\Microsoft\\Edge\\Application\\msedge.exe", NULL},
    {L"firefox.exe", L"Firefox", L"@firefox.exe", L"%ProgramFiles%\\Mozilla Firefox\\firefox.exe", NULL},
    {L"opera.exe", L"Opera", L"%LOCALAPPDATA%\\Programs\\Opera\\opera.exe", L"%LOCALAPPDATA%\\Programs\\Opera GX\\opera.exe", NULL},
    {L"brave.exe", L"Brave", L"@brave.exe", L"%LOCALAPPDATA%\\BraveSoftware\\Brave-Browser\\Application\\brave.exe", NULL},
    {L"vlc.exe", L"VLC", L"@vlc.exe", L"%ProgramFiles%\\VideoLAN\\VLC\\vlc.exe", NULL},
    {L"winamp.exe", L"Winamp", L"%ProgramFiles(x86)%\\Winamp\\winamp.exe", L"%ProgramFiles%\\Winamp\\winamp.exe", NULL},
    {L"foobar2000.exe", L"foobar2000", L"%ProgramFiles(x86)%\\foobar2000\\foobar2000.exe", L"%ProgramFiles%\\foobar2000\\foobar2000.exe", NULL},
    {L"aimp.exe", L"AIMP", L"%ProgramFiles%\\AIMP\\AIMP.exe", L"%ProgramFiles(x86)%\\AIMP\\AIMP.exe", NULL},
    {L"musicbee.exe", L"MusicBee", L"%ProgramFiles(x86)%\\MusicBee\\MusicBee.exe", L"%ProgramFiles%\\MusicBee\\MusicBee.exe", NULL},
    {L"itunes.exe", L"iTunes", L"@itunes.exe", L"%ProgramFiles%\\iTunes\\iTunes.exe", NULL},
    {L"applemusic.exe", L"Apple Music", NULL, NULL, L"AppleInc.AppleMusicWin_nzyj5cx40ttqa!App"},
    {L"microsoft.media.player.exe", L"Media Player", NULL, NULL, L"Microsoft.ZuneMusic_8wekyb3d8bbwe!Microsoft.ZuneMusic"},
    {L"wmplayer.exe", L"Windows Media Player", L"@wmplayer.exe", L"%ProgramFiles%\\Windows Media Player\\wmplayer.exe", NULL},
    {L"deezer.exe", L"Deezer", L"%LOCALAPPDATA%\\Programs\\deezer-desktop\\Deezer.exe", NULL, NULL},
    {L"tidal.exe", L"TIDAL", L"%LOCALAPPDATA%\\TIDAL\\TIDAL.exe", NULL, NULL},
    {L"amazon music.exe", L"Amazon Music", L"%LOCALAPPDATA%\\Amazon Music\\Amazon Music.exe", NULL, NULL},
};

static int file_exists(const wchar_t *p) {
    DWORD a = GetFileAttributesW(p);
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}
static int resolve_path(const wchar_t *spec, wchar_t *out) {
    out[0] = 0;
    if (!spec) return 0;
    if (spec[0] == L'@') { /* App Paths kaydı */
        wchar_t key[200];
        _snwprintf(key, 200, L"Software\\Microsoft\\Windows\\CurrentVersion\\App Paths\\%ls", spec + 1);
        key[199] = 0;
        HKEY roots[2] = {HKEY_CURRENT_USER, HKEY_LOCAL_MACHINE};
        for (int r = 0; r < 2; r++) {
            wchar_t v[MAX_PATH];
            DWORD sz = sizeof v;
            if (RegGetValueW(roots[r], key, NULL, RRF_RT_REG_SZ | RRF_RT_REG_EXPAND_SZ, NULL, v, &sz) == ERROR_SUCCESS) {
                wchar_t *q = v;
                if (*q == L'"') { q++; wchar_t *e = wcschr(q, L'"'); if (e) *e = 0; }
                ExpandEnvironmentStringsW(q, out, MAX_PATH);
                if (file_exists(out)) return 1;
            }
        }
        out[0] = 0;
        return 0;
    }
    ExpandEnvironmentStringsW(spec, out, MAX_PATH);
    if (file_exists(out)) return 1;
    out[0] = 0;
    return 0;
}
/* mağaza uygulaması kurulu mu (shell:AppsFolder\kimlik çözülebiliyor mu) */
typedef HRESULT(WINAPI *PFN_SHCreateItem)(PCWSTR, IBindCtx *, REFIID, void **);
static int aumid_installed(const wchar_t *aumid) {
    static PFN_SHCreateItem fn;
    if (!fn) fn = (PFN_SHCreateItem)(void *)GetProcAddress(GetModuleHandleW(L"shell32.dll"), "SHCreateItemFromParsingName");
    if (!fn) return 0;
    static const GUID IID_ShellItem_ = {0x43826d1e, 0xe718, 0x42ee, {0xbc, 0x55, 0xa1, 0xe2, 0x61, 0xc3, 0x7b, 0xfe}};
    wchar_t p[200];
    _snwprintf(p, 200, L"shell:AppsFolder\\%ls", aumid);
    p[199] = 0;
    IUnknown *it = NULL;
    if (FAILED(fn(p, NULL, &IID_ShellItem_, (void **)&it)) || !it) return 0;
    IUnknown_Release(it);
    return 1;
}

static AppSrc *apps_find(const wchar_t *exe) {
    for (int i = 0; i < g_napps; i++)
        if (!_wcsicmp(g_apps[i].exe, exe)) return &g_apps[i];
    return NULL;
}
static AppSrc *apps_add(const wchar_t *exe, const wchar_t *name) {
    if (g_napps >= APP_MAX) return NULL;
    AppSrc *A = &g_apps[g_napps++];
    memset(A, 0, sizeof *A);
    wcsncpy(A->exe, exe, 63);
    for (wchar_t *c = A->exe; *c; c++) *c = towlower(*c);
    wcsncpy(A->name, name, 63);
    return A;
}

/* ses çalarken görülen uygulamayı hatırla (kapalıyken de listelensin) */
static void known_remember(const AppSrc *A) {
    if (!A->path[0]) return;
    char line[320], ex[64];
    WideCharToMultiByte(CP_UTF8, 0, A->exe, -1, ex, 64, NULL, NULL);
    char nm[64], pa[MAX_PATH * 3];
    WideCharToMultiByte(CP_UTF8, 0, A->name, -1, nm, 64, NULL, NULL);
    WideCharToMultiByte(CP_UTF8, 0, A->path, -1, pa, sizeof pa, NULL, NULL);
    snprintf(line, sizeof line, "%s|%s|%s", ex, nm, pa);
    int slot = -1;
    for (int k = 0; k < 12; k++) {
        const char *bar = strchr(g.s.known[k], '|');
        if (g.s.known[k][0] && bar && (size_t)(bar - g.s.known[k]) == strlen(ex) && !strncmp(g.s.known[k], ex, strlen(ex))) {
            if (!strcmp(g.s.known[k], line)) return;
            slot = k;
            break;
        }
    }
    if (slot < 0) { /* yeni: en başa, en eskisi düşer */
        memmove(g.s.known[1], g.s.known[0], sizeof g.s.known[0] * 11);
        slot = 0;
    }
    snprintf(g.s.known[slot], sizeof g.s.known[slot], "%s", line);
}

/* exe'nin açıklaması (ör. "VLC media player"); yoksa boş */
typedef DWORD(WINAPI *PFN_GFVISize)(LPCWSTR, LPDWORD);
typedef BOOL(WINAPI *PFN_GFVI)(LPCWSTR, DWORD, DWORD, LPVOID);
typedef BOOL(WINAPI *PFN_VQV)(LPCVOID, LPCWSTR, LPVOID *, PUINT);
static void exe_description(const wchar_t *path, wchar_t *out, int n) {
    static PFN_GFVISize fsz;
    static PFN_GFVI fget;
    static PFN_VQV fq;
    out[0] = 0;
    if (!fsz) {
        HMODULE m = LoadLibraryW(L"version.dll");
        if (!m) return;
        fsz = (PFN_GFVISize)(void *)GetProcAddress(m, "GetFileVersionInfoSizeW");
        fget = (PFN_GFVI)(void *)GetProcAddress(m, "GetFileVersionInfoW");
        fq = (PFN_VQV)(void *)GetProcAddress(m, "VerQueryValueW");
    }
    if (!fsz || !fget || !fq) return;
    DWORD h = 0, sz = fsz(path, &h);
    if (!sz || sz > 1 << 20) return;
    void *buf = malloc(sz);
    if (!buf) return;
    if (fget(path, 0, sz, buf)) {
        struct { WORD lang, cp; } *tr = NULL;
        UINT tl = 0;
        if (fq(buf, L"\\VarFileInfo\\Translation", (LPVOID *)&tr, &tl) && tl >= 4) {
            wchar_t q[80];
            _snwprintf(q, 80, L"\\StringFileInfo\\%04x%04x\\FileDescription", tr->lang, tr->cp);
            q[79] = 0;
            wchar_t *v = NULL;
            UINT vl = 0;
            if (fq(buf, q, (LPVOID *)&v, &vl) && v && vl > 1) {
                wcsncpy(out, v, n - 1);
                out[n - 1] = 0;
            }
        }
    }
    free(buf);
}

/* komut satırından exe yolu ("C:\..\x.exe" -arg  ya da  C:\..\x.exe %1) */
static int cmd_exe(const wchar_t *cmd, wchar_t *out) {
    wchar_t tmp[MAX_PATH * 2];
    out[0] = 0;
    while (*cmd == L' ') cmd++;
    if (*cmd == L'"') {
        const wchar_t *e = wcschr(cmd + 1, L'"');
        if (!e || e - cmd - 1 >= MAX_PATH) return 0;
        wcsncpy(tmp, cmd + 1, e - cmd - 1);
        tmp[e - cmd - 1] = 0;
    } else {
        wcsncpy(tmp, cmd, MAX_PATH * 2 - 1);
        tmp[MAX_PATH * 2 - 1] = 0;
        wchar_t low[MAX_PATH * 2];
        wcscpy(low, tmp);
        for (wchar_t *c = low; *c; c++) *c = towlower(*c);
        wchar_t *x = wcsstr(low, L".exe");
        if (!x) return 0;
        tmp[x - low + 4] = 0;
    }
    ExpandEnvironmentStringsW(tmp, out, MAX_PATH);
    return file_exists(out);
}

static int known_player(const wchar_t *exe) {
    for (size_t k = 0; k < sizeof KNOWN_PLAYERS / sizeof *KNOWN_PLAYERS; k++)
        if (!_wcsicmp(KNOWN_PLAYERS[k].exe, exe)) return (int)k;
    return -1;
}

/* yoldan oynatıcı/tarayıcı ekle (Windows'un kendi klasörü ve bu program hariç) */
static void apps_add_path(const wchar_t *path) {
    wchar_t windir[MAX_PATH], self[MAX_PATH];
    GetWindowsDirectoryW(windir, MAX_PATH);
    GetModuleFileNameW(NULL, self, MAX_PATH);
    if (!_wcsnicmp(path, windir, wcslen(windir)) || !_wcsicmp(path, self)) return;
    const wchar_t *b = wcsrchr(path, L'\\');
    b = b ? b + 1 : path;
    if (apps_find(b)) return;
    wchar_t nm[64] = L"";
    int k = known_player(b);
    if (k >= 0) wcscpy(nm, KNOWN_PLAYERS[k].name);
    else exe_description(path, nm, 64);
    if (!nm[0]) {
        wchar_t low[64];
        wcsncpy(low, b, 63);
        low[63] = 0;
        for (wchar_t *c = low; *c; c++) *c = towlower(*c);
        app_friendly(low, NULL, nm, 64);
    }
    AppSrc *A = apps_add(b, nm);
    if (A) {
        wcsncpy(A->path, path, MAX_PATH - 1);
        A->media = 1;
    }
}

/* Windows'a kayıtlı tarayıcılar (StartMenuInternet) ve ses/video dosyalarını açan oynatıcılar (RegisteredApplications) */
static void apps_registered(void) {
    HKEY roots[2] = {HKEY_CURRENT_USER, HKEY_LOCAL_MACHINE};
    for (int r = 0; r < 2; r++) {
        HKEY k;
        if (RegOpenKeyExW(roots[r], L"Software\\Clients\\StartMenuInternet", 0, KEY_READ, &k) == ERROR_SUCCESS) {
            for (DWORD i = 0;; i++) {
                wchar_t sub[256], cmd[MAX_PATH * 2], path[MAX_PATH];
                DWORD sl = 256, cs = sizeof cmd;
                if (RegEnumKeyExW(k, i, sub, &sl, NULL, NULL, NULL, NULL) != ERROR_SUCCESS) break;
                wcscat(sub, L"\\shell\\open\\command");
                if (RegGetValueW(k, sub, NULL, RRF_RT_REG_SZ | RRF_RT_REG_EXPAND_SZ | RRF_NOEXPAND, NULL, cmd, &cs) == ERROR_SUCCESS &&
                    cmd_exe(cmd, path))
                    apps_add_path(path);
            }
            RegCloseKey(k);
        }
        if (RegOpenKeyExW(roots[r], L"Software\\RegisteredApplications", 0, KEY_READ, &k) == ERROR_SUCCESS) {
            static const wchar_t *EXT[] = {L".mp3", L".flac", L".m4a", L".ogg", L".wma", L".aac", L".opus", L".mp4", L".mkv", L".avi"};
            for (DWORD i = 0;; i++) {
                wchar_t nm[256], cap[512];
                DWORD nl = 256, cl = sizeof cap, type = 0;
                LONG e = RegEnumValueW(k, i, nm, &nl, NULL, &type, (BYTE *)cap, &cl);
                if (e == ERROR_NO_MORE_ITEMS) break;
                if (e != ERROR_SUCCESS || type != REG_SZ) continue;
                cap[511] = 0;
                wchar_t fa[600];
                _snwprintf(fa, 600, L"%ls\\FileAssociations", cap);
                fa[599] = 0;
                for (size_t x = 0; x < sizeof EXT / sizeof *EXT; x++) {
                    wchar_t prog[256], key[400], cmd[MAX_PATH * 2], path[MAX_PATH];
                    DWORD ps = sizeof prog, cs = sizeof cmd;
                    if (RegGetValueW(roots[r], fa, EXT[x], RRF_RT_REG_SZ, NULL, prog, &ps) != ERROR_SUCCESS) continue;
                    _snwprintf(key, 400, L"%ls\\shell\\open\\command", prog);
                    key[399] = 0;
                    if (RegGetValueW(HKEY_CLASSES_ROOT, key, NULL, RRF_RT_REG_SZ | RRF_RT_REG_EXPAND_SZ | RRF_NOEXPAND, NULL, cmd, &cs) ==
                            ERROR_SUCCESS &&
                        cmd_exe(cmd, path)) {
                        apps_add_path(path);
                        break;
                    }
                }
            }
            RegCloseKey(k);
        }
    }
}

/* bu exe bir medya oturumu açtı mı (oynatıcılar ve tarayıcılar açar, oyunlar ve diğer programlar açmaz) */
static int gsmtc_has(const wchar_t *exe) {
    wchar_t base[64];
    wcsncpy(base, exe, 63);
    base[63] = 0;
    for (wchar_t *c = base; *c; c++) *c = towlower(*c);
    wchar_t *dot = wcsrchr(base, L'.');
    if (dot) *dot = 0;
    if (wcslen(base) < 3 || !g_media.thread) return 0;
    int hit = 0;
    EnterCriticalSection(&g_media.cs);
    for (int i = 0; i < g_media.nids && !hit; i++) hit = media_match(g_media.ids[i], base);
    LeaveCriticalSection(&g_media.cs);
    return hit;
}

static int app_cmp(const void *a, const void *b) {
    const AppSrc *x = (const AppSrc *)a, *y = (const AppSrc *)b;
    if (x->active != y->active) return y->active - x->active;
    if (!x->pid != !y->pid) return x->pid ? -1 : 1;
    return _wcsicmp(x->name, y->name);
}

/* liste: yalnızca tarayıcılar ve medya oynatıcılar (oyunlar, sohbet vb. değil). Kaynaklar:
   bilinen oynatıcılar (kuruluysa), Windows'a kayıtlı tarayıcı ve ses/video oynatıcıları, medya oturumu açtığı görülen
   uygulamalar (hatırlanır). Ses çalan diğer programlar listelenmez. Açılışta ve menü her açıldığında taranır */
static AppSrc g_base[APP_MAX]; /* açılışta bu kullanıcı için taranan kurulu tarayıcı/oynatıcılar */
static int g_nbase = -1;
static void apps_refresh(void);
/* açılış taraması: bu bilgisayarda kurulu tarayıcı ve oynatıcılar (menü bundan oluşur) */
static void apps_scan(void) {
    media_start(); /* medya oturumu açan uygulamaları toplar (oynatıcı/tarayıcı tanıma) */
    g_napps = 0;
    for (size_t k = 0; k < sizeof KNOWN_PLAYERS / sizeof *KNOWN_PLAYERS; k++) {
        const KnownPlayer *K = &KNOWN_PLAYERS[k];
        if (apps_find(K->exe)) continue;
        wchar_t path[MAX_PATH] = L"";
        int ok = resolve_path(K->p1, path) || resolve_path(K->p2, path);
        if (!ok && K->aumid && aumid_installed(K->aumid)) ok = 1;
        if (!ok) continue;
        AppSrc *A = apps_add(K->exe, K->name);
        if (!A) break;
        wcscpy(A->path, path);
        if (K->aumid && !path[0]) wcsncpy(A->aumid, K->aumid, 127);
        A->media = 1;
    }
    apps_registered();
    memcpy(g_base, g_apps, sizeof(AppSrc) * (size_t)g_napps);
    g_nbase = g_napps;
    apps_refresh();
}

/* menü açılırken: açılış listesi + hatırlananlar + şu an çalanların durumu (kurulum taraması yinelenmez) */
static void apps_refresh(void) {
    if (g_nbase < 0) {
        apps_scan();
        return;
    }
    memcpy(g_apps, g_base, sizeof(AppSrc) * (size_t)g_nbase);
    g_napps = g_nbase;
    for (int k = 0; k < 12; k++) {
        if (!g.s.known[k][0]) continue;
        wchar_t w[320];
        MultiByteToWideChar(CP_UTF8, 0, g.s.known[k], -1, w, 320);
        w[319] = 0;
        wchar_t *b1 = wcschr(w, L'|'), *b2 = b1 ? wcschr(b1 + 1, L'|') : NULL;
        if (!b1 || !b2) continue;
        *b1 = *b2 = 0;
        if (apps_find(w) || !file_exists(b2 + 1)) continue;
        AppSrc *A = apps_add(w, b1 + 1);
        if (A) {
            wcsncpy(A->path, b2 + 1, MAX_PATH - 1);
            A->media = 1;
        }
    }
    int first_sess = g_napps;
    sess_each(scan_fn, NULL); /* çalanlar: listedekilerle birleşir, yeni olan yalnızca medya oturumu varsa kalır */
    for (int i = first_sess; i < g_napps; i++)
        if (gsmtc_has(g_apps[i].exe)) {
            g_apps[i].media = 1;
            known_remember(&g_apps[i]);
        }
    int n = 0;
    for (int i = 0; i < g_napps; i++)
        if (g_apps[i].media) g_apps[n++] = g_apps[i];
    g_napps = n;
    /* oturumu olmayan ama çalışan uygulamaların işlem kimliği */
    HANDLE sn = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (sn != INVALID_HANDLE_VALUE) {
        PROCESSENTRY32W pe;
        pe.dwSize = sizeof pe;
        for (BOOL ok = Process32FirstW(sn, &pe); ok; ok = Process32NextW(sn, &pe)) {
            AppSrc *A = apps_find(pe.szExeFile);
            if (A && !A->pid) A->pid = pe.th32ProcessID;
        }
        CloseHandle(sn);
    }
#ifdef RQ_MEDIA_FAKE
    if (!g_napps) {
        static const wchar_t *F[4][2] = {{L"spotify.exe", L"Spotify"}, {L"steam.exe", L"Steam"}, {L"vlc.exe", L"VLC"}, {L"notepad.exe", L"Notepad"}};
        for (int i = 0; i < 4; i++) {
            AppSrc *A = apps_add(F[i][0], F[i][1]);
            A->active = i != 2;
        }
    }
#endif
    qsort(g_apps, (size_t)g_napps, sizeof *g_apps, app_cmp); /* çalanlar üstte, sonra alfabetik */
}

/* çalışmayan uygulamayı başlat */
static int app_launch(const wchar_t *path, const wchar_t *aumid) {
    if (path && path[0] && (INT_PTR)ShellExecuteW(NULL, L"open", path, NULL, NULL, SW_SHOWNORMAL) > 32) return 1;
    if (aumid && aumid[0]) {
        wchar_t cmd[200];
        _snwprintf(cmd, 200, L"shell:AppsFolder\\%ls", aumid);
        cmd[199] = 0;
        if ((INT_PTR)ShellExecuteW(NULL, L"open", cmd, NULL, NULL, SW_SHOWNORMAL) > 32) return 1;
    }
    return 0;
}

/* exe adıyla çalışan işlem (ağacın kökü) */
static DWORD exe_running(const wchar_t *exe) {
    DWORD pid = 0;
    HANDLE sn = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (sn == INVALID_HANDLE_VALUE) return 0;
    PROCESSENTRY32W pe;
    pe.dwSize = sizeof pe;
    for (BOOL ok = Process32FirstW(sn, &pe); ok && !pid; ok = Process32NextW(sn, &pe))
        if (!_wcsicmp(pe.szExeFile, exe)) pid = pe.th32ProcessID;
    CloseHandle(sn);
    return pid ? pid_root(pid, exe) : 0;
}

/* ses düzeyi: uygulama seçiliyse o uygulamanın oturum(lar)ı, değilse sistem (varsayılan çıkış) */
typedef struct { int set_lvl, set_mute, found; float lvl, out_lvl; BOOL mute, out_mute; } VolCtx;
static void vol_fn(IAudioSessionControl2 *c2, DWORD pid, void *ctx) {
    VolCtx *v = (VolCtx *)ctx;
    wchar_t exe[64];
    if (!pid_exe(pid, exe, 64) || wcscmp(exe, g.app_exe)) return;
    ISimpleAudioVolume *sv = NULL;
    if (FAILED(IAudioSessionControl2_QueryInterface(c2, &MY_IID_ISimpleAudioVolume, (void **)&sv))) return;
    if (!v->found) {
        ISimpleAudioVolume_GetMasterVolume(sv, &v->out_lvl);
        ISimpleAudioVolume_GetMute(sv, &v->out_mute);
    }
    v->found = 1;
    if (v->set_lvl) ISimpleAudioVolume_SetMasterVolume(sv, v->lvl, NULL);
    if (v->set_mute) ISimpleAudioVolume_SetMute(sv, v->mute, NULL);
    ISimpleAudioVolume_Release(sv);
}

/* kendi ses değişikliklerimizin imzası: dış değişiklik bildiriminde bunlar ayıklanır */
static const GUID RQ_VOL_CTX = {0x7a1c52e3, 0x4b8d, 0x4f21, {0x9e, 0x6a, 0x52, 0x51, 0x56, 0x4f, 0x4c, 0x31}};

/* level < 0: değiştirme; mute < 0: değiştirme. Eski değerleri döndürür; hedef yoksa 0 */
static int vol_access(int app, float *cur, BOOL *cur_mute, float level, int mute) {
    if (app && g.app_exe[0]) {
        VolCtx v = {level >= 0, mute >= 0, 0, level, 0, mute > 0, FALSE};
        sess_each(vol_fn, &v);
        if (!v.found) return 0;
        *cur = v.out_lvl;
        *cur_mute = v.out_mute;
        return 1;
    }
    IMMDeviceEnumerator *en = NULL;
    IMMDevice *dev = NULL;
    IAudioEndpointVolume *v = NULL;
    int ok = 0;
    if (SUCCEEDED(CoCreateInstance(&MY_CLSID_MMDeviceEnumerator, NULL, CLSCTX_ALL, &MY_IID_IMMDeviceEnumerator, (void **)&en)) &&
        SUCCEEDED(IMMDeviceEnumerator_GetDefaultAudioEndpoint(en, eRender, eConsole, &dev)) &&
        SUCCEEDED(IMMDevice_Activate(dev, &MY_IID_IAudioEndpointVolume, CLSCTX_ALL, NULL, (void **)&v))) {
        v->lpVtbl->GetMasterVolumeLevelScalar(v, cur);
        v->lpVtbl->GetMute(v, cur_mute);
        if (level >= 0) v->lpVtbl->SetMasterVolumeLevelScalar(v, level, &RQ_VOL_CTX);
        if (mute >= 0) v->lpVtbl->SetMute(v, mute > 0, &RQ_VOL_CTX);
        ok = 1;
    }
    if (v) v->lpVtbl->Release(v);
    if (dev) IMMDevice_Release(dev);
    if (en) IMMDeviceEnumerator_Release(en);
    return ok;
}

/* ---- dış ses değişikliği (klavye ses tuşları, Windows karıştırıcısı vb.) ----
   varsayılan çıkış aygıtına IAudioEndpointVolumeCallback kaydedilir; bildirim başka bir
   iş parçacığından gelir, yalnızca değerler saklanır ve ana döngü SYS VOL göstergesini açar */
static const GUID MY_IID_IAudioEndpointVolumeCallback = {0x657804fa, 0xd6ad, 0x4496, {0x8a, 0x60, 0x35, 0x27, 0x52, 0xaf, 0x4f, 0x89}};
static const GUID MY_IID_IUnknown_ = {0x00000000, 0x0000, 0x0000, {0xC0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46}};
#define VOL_PANEL_ALL 9 /* göstergeyi tüm analizörlerde aç */
static volatile LONG g_xv_seq;     /* her dış bildirimde artar */
static volatile LONG g_xv_lvl;     /* ses x 10000 */
static volatile LONG g_xv_mute;
static LONG g_xv_seen;
typedef struct { IAudioEndpointVolumeCallbackVtbl *lpVtbl; } XVolCb;
static HRESULT STDMETHODCALLTYPE xv_qi(IAudioEndpointVolumeCallback *This, REFIID riid, void **pp) {
    if (IsEqualGUID(riid, &MY_IID_IUnknown_) || IsEqualGUID(riid, &MY_IID_IAudioEndpointVolumeCallback)) {
        *pp = This;
        return S_OK;
    }
    *pp = NULL;
    return E_NOINTERFACE;
}
static ULONG STDMETHODCALLTYPE xv_addref(IAudioEndpointVolumeCallback *This) { (void)This; return 1; } /* statik nesne */
static ULONG STDMETHODCALLTYPE xv_release(IAudioEndpointVolumeCallback *This) { (void)This; return 1; }
static HRESULT STDMETHODCALLTYPE xv_notify(IAudioEndpointVolumeCallback *This, AUDIO_VOLUME_NOTIFICATION_DATA *d) {
    (void)This;
    if (!d || IsEqualGUID(&d->guidEventContext, &RQ_VOL_CTX)) return S_OK; /* kendi tekerimiz: zaten gösteriliyor */
    InterlockedExchange(&g_xv_lvl, (LONG)lround(d->fMasterVolume * 10000));
    InterlockedExchange(&g_xv_mute, d->bMuted ? 1 : 0);
    InterlockedIncrement(&g_xv_seq);
    return S_OK;
}
static IAudioEndpointVolumeCallbackVtbl g_xv_vtbl = {xv_qi, xv_addref, xv_release, xv_notify};
static XVolCb g_xv_cb = {&g_xv_vtbl};
static IAudioEndpointVolume *g_xv_ep;
static wchar_t g_xv_id[256];
static double g_xv_check_t;

static void xvol_unregister(void) {
    if (!g_xv_ep) return;
    g_xv_ep->lpVtbl->UnregisterControlChangeNotify(g_xv_ep, (IAudioEndpointVolumeCallback *)&g_xv_cb);
    g_xv_ep->lpVtbl->Release(g_xv_ep);
    g_xv_ep = NULL;
    g_xv_id[0] = 0;
}

/* varsayılan çıkış aygıtı değiştiyse bildirimi yeni aygıta taşı (saniyede bir bakılır) */
static void xvol_check(void) {
    double t = now_s();
    if (g_xv_check_t > 0 && t - g_xv_check_t < 1.0) return;
    g_xv_check_t = t;
    IMMDeviceEnumerator *en = NULL;
    IMMDevice *dev = NULL;
    LPWSTR id = NULL;
    if (SUCCEEDED(CoCreateInstance(&MY_CLSID_MMDeviceEnumerator, NULL, CLSCTX_ALL, &MY_IID_IMMDeviceEnumerator, (void **)&en)) &&
        SUCCEEDED(IMMDeviceEnumerator_GetDefaultAudioEndpoint(en, eRender, eConsole, &dev)) &&
        SUCCEEDED(IMMDevice_GetId(dev, &id)) && id) {
        if (!g_xv_ep || wcscmp(id, g_xv_id) != 0) {
            xvol_unregister();
            IAudioEndpointVolume *v = NULL;
            if (SUCCEEDED(IMMDevice_Activate(dev, &MY_IID_IAudioEndpointVolume, CLSCTX_ALL, NULL, (void **)&v))) {
                if (SUCCEEDED(v->lpVtbl->RegisterControlChangeNotify(v, (IAudioEndpointVolumeCallback *)&g_xv_cb))) {
                    g_xv_ep = v;
                    wcsncpy(g_xv_id, id, 255);
                    g_xv_id[255] = 0;
                } else v->lpVtbl->Release(v);
            }
            g_xv_seen = g_xv_seq; /* aygıt değişimi bir ses değişikliği sayılmaz */
        }
    } else xvol_unregister();
    if (id) CoTaskMemFree(id);
    if (dev) IMMDevice_Release(dev);
    if (en) IMMDeviceEnumerator_Release(en);
}

/* çalan uygulamaların (ör. Spotify) kendi ses düzeyi: Spotify'ın ses çubuğu Windows'taki uygulama
   ses düzeyine bağlıdır. Çalan (etkin) oturumlar arasında en yüksek düzey alınır. */
static void sess_vol_fn(IAudioSessionControl2 *c2, DWORD pid, void *ctx) {
    (void)pid;
    float *mx = (float *)ctx;
    AudioSessionState st = AudioSessionStateInactive;
    IAudioSessionControl2_GetState(c2, &st);
    if (st != AudioSessionStateActive) return;
    ISimpleAudioVolume *sv = NULL;
    if (FAILED(IAudioSessionControl2_QueryInterface(c2, &MY_IID_ISimpleAudioVolume, (void **)&sv))) return;
    float v = 1;
    BOOL m = FALSE;
    if (SUCCEEDED(ISimpleAudioVolume_GetMasterVolume(sv, &v)) && SUCCEEDED(ISimpleAudioVolume_GetMute(sv, &m)) && !m && v > *mx) *mx = v;
    ISimpleAudioVolume_Release(sv);
}
static float sess_gain(void) {
    float mx = -1;
    if (!sess_each(sess_vol_fn, &mx) || mx < 0) return 1.0f; /* çalan uygulama yok */
    if (mx < 0.01f) mx = 0.01f; /* en çok +40 dB */
    return 1.0f / mx;
}

static void rt_tick(void);
/* dışarıdan ses değiştiyse SYS VOL göstergesini (tüm analizörlerde) aç */
static void xvol_tick(void) {
    rt_tick();
    xvol_check();
    { /* analiz ses düzeyinden bağımsız: yazılım ses düzeyini (dB) geri al, en çok +40 dB */
        static double t_g, t_s;
        static float sg = 1.0f;
        static int hw = -1;
        static IAudioEndpointVolume *last;
        double t = now_s();
        if (g_xv_ep != last) { last = g_xv_ep; hw = -1; t_g = 0; }
        if (g_xv_ep && t - t_g >= 0.1) {
            t_g = t;
            if (hw < 0) {
                DWORD m = 0;
                hw = SUCCEEDED(g_xv_ep->lpVtbl->QueryHardwareSupport(g_xv_ep, &m)) && (m & 1); /* donanım ses düzeyi: loopback ondan önce */
            }
            float db = 0;
            float gk = 1.0f;
            if (!hw && SUCCEEDED(g_xv_ep->lpVtbl->GetMasterVolumeLevel(g_xv_ep, &db))) {
                if (db < -40) db = -40;
                if (db > 0) db = 0;
                gk = (float)pow(10.0, -db / 20.0);
            }
            if (t - t_s >= 0.3) { /* uygulamanın (Spotify) kendi ses çubuğu */
                t_s = t;
                sg = sess_gain();
            }
            gk *= sg;
            if (gk > 100.0f) gk = 100.0f; /* toplamda en çok +40 dB */
            g_an_gain = gk;
        } else if (!g_xv_ep) g_an_gain = 1.0f;
    }
    LONG seq = g_xv_seq;
    if (seq == g_xv_seen) return;
    g_xv_seen = seq;
    g.vol_level = g_xv_lvl / 10000.0f;
    g.vol_mute = g_xv_mute != 0;
    g.vol_panel = VOL_PANEL_ALL;
    g.vol_sys = 1;
    g.vol_t = now_s();
    g.mute_sys = g.vol_mute;
    if (!g.app_exe[0]) g.mute_app = g.mute_sys;
    g.force_full = 1;
}

static int vol_panel_at(int x, int y) {
    POINT p = {x, y};
    int pi = -1;
    for (int i = 0; i < g_sc.np; i++)
        if (PtInRect(&g_sc.p[i].spec.vp, p)) pi = i;
    return pi;
}

/* stereoda sağ analizör sistem sesini, sol (ve mono) seçili uygulamanın sesini yönetir */
static int panel_is_sys(int pi) { (void)pi; return 1; } /* analizörler yalnızca sistem sesini ayarlar */

/* analizörlerin üstünde fare tekeri: çentik başına %2 */
static int vol_wheel(int x, int y, int delta) {
    int pi = vol_panel_at(x, y);
    if (pi < 0) return 0;
    int sys = panel_is_sys(pi);
    g.vol_panel = pi;
    g.vol_sys = sys;
    float cur = 0;
    BOOL mute = FALSE;
    if (vol_access(!sys, &cur, &mute, -1, -1)) {
        cur += 0.02f * delta / 120.0f;
        cur = cur < 0 ? 0 : cur > 1 ? 1 : cur;
        cur = (float)(floor(cur * 50 + 0.5) / 50); /* %2 adımlarına otur */
        int unmute = mute && delta > 0;
        float dummy;
        BOOL dm;
        vol_access(!sys, &dummy, &dm, cur, unmute ? 0 : -1);
        if (unmute) mute = FALSE;
        g.vol_level = cur;
        g.vol_mute = mute;
        g.vol_t = now_s();
        g.vol_poll_t = 0; /* sessiz durumlarını hemen yenile */
    }
#ifdef RQ_MEDIA_FAKE
    else { /* test: ses aygıtı yoksa da göstergeyi çiz */
        g.vol_level = (float)fmin(1, fmax(0, (g.vol_t > 0 ? g.vol_level : 0.5f) + 0.02f * delta / 120.0f));
        if (delta > 0) *(sys ? &g.mute_sys : &g.mute_app) = 0;
        g.vol_mute = 0;
        g.vol_t = now_s();
    }
#endif
    return 1;
}

/* analizör üstünde tekere (orta tuşa) tıklama: o analizörün hedefini sessize al / aç */
static int vol_mute_click(int x, int y) {
    int pi = vol_panel_at(x, y);
    if (pi < 0) return 0;
    int sys = panel_is_sys(pi);
    float cur = 0;
    BOOL mute = FALSE;
    if (vol_access(!sys, &cur, &mute, -1, -1)) {
        float d;
        BOOL dm;
        vol_access(!sys, &d, &dm, -1, !mute);
        *(sys ? &g.mute_sys : &g.mute_app) = !mute;
    }
#ifdef RQ_MEDIA_FAKE
    else if (sys) g.mute_sys = !g.mute_sys;
    else g.mute_app = !g.mute_app;
#endif
    g.vol_t = 0; /* VOL göstergesi yerine MUTE */
    g.vol_poll_t = 0;
    g.force_full = 1;
    return 1;
}

/* sessiz durumları dışarıdan da (Windows ses karıştırıcısı) değişebilir: yarım saniyede bir yokla */
static void vol_poll(void) {
    xvol_tick();
    double t = now_s();
    if (t - g.vol_poll_t < 0.5) return;
    g.vol_poll_t = t;
    float cur;
    BOOL mute;
    int ms = g.mute_sys, ma = g.mute_app;
    if (vol_access(0, &cur, &mute, -1, -1)) g.mute_sys = mute != 0;
    if (!g.app_exe[0]) g.mute_app = g.mute_sys;
    else if (vol_access(1, &cur, &mute, -1, -1)) g.mute_app = mute != 0;
    if (ms != g.mute_sys || ma != g.mute_app) g.force_full = 1;
}

/* seçili kaynağın simgesi: kapak gelmezse kapağın yerine çizilir */
static void app_icon_path(const wchar_t *path) {
    free(g.app_icon);
    g.app_icon = NULL;
    g.app_icon_ver++;
    if (!path || !path[0]) return;
    HICON hi = NULL;
    UINT id = 0;
    if (PrivateExtractIconsW(path, 0, 256, 256, &hi, &id, 1, 0) != 1 || !hi) {
        hi = NULL;
        ExtractIconExW(path, 0, &hi, NULL, 1);
    }
    if (!hi) return;
    Dib d;
    memset(&d, 0, sizeof d);
    dib_create(&d, ICON_N, ICON_N);
    if (d.dc) {
        memset(d.b.p, 0, (size_t)ICON_N * ICON_N * 4);
        int is = ICON_N * 5 / 8, o = (ICON_N - is) / 2;
        DrawIconEx(d.dc, o, o, hi, is, is, 0, NULL, DI_NORMAL);
        GdiFlush();
        g.app_icon = (uint32_t *)malloc((size_t)ICON_N * ICON_N * 4);
        if (g.app_icon)
            for (int i = 0; i < ICON_N * ICON_N; i++) g.app_icon[i] = d.b.p[i] & 0xFFFFFF;
        SelectObject(d.dc, d.old);
        DeleteObject(d.bmp);
        DeleteDC(d.dc);
    }
    DestroyIcon(hi);
}
static void app_icon_load(DWORD pid) {
    wchar_t path[MAX_PATH] = L"";
    if (pid) pid_path(pid, path, MAX_PATH);
    app_icon_path(path);
}

/* kapağa çift tık: çalan uygulamanın penceresini öne getir, kapalı/gizliyse başlat */
typedef struct { const wchar_t *exe; HWND found; } FindWin;
static BOOL CALLBACK find_win_cb(HWND h, LPARAM lp) {
    FindWin *f = (FindWin *)lp;
    if (!IsWindowVisible(h) && !IsIconic(h)) return TRUE;
    if (GetWindow(h, GW_OWNER) || GetWindowTextLengthW(h) == 0) return TRUE;
    DWORD pid = 0;
    GetWindowThreadProcessId(h, &pid);
    wchar_t exe[64];
    if (pid_exe(pid, exe, 64) && !wcscmp(exe, f->exe)) {
        f->found = h;
        return FALSE;
    }
    return TRUE;
}
/* başka bir pencereyi öne getir: Windows yalnızca ön plandaki iş parçacığına izin verir, girdiyi geçici bağla */
static void force_foreground(HWND w) {
    if (IsIconic(w)) ShowWindow(w, SW_RESTORE);
    else ShowWindow(w, SW_SHOW);
    HWND fg = GetForegroundWindow();
    DWORD me = GetCurrentThreadId(), ft = fg ? GetWindowThreadProcessId(fg, NULL) : 0;
    int att = ft && ft != me && AttachThreadInput(me, ft, TRUE);
    BringWindowToTop(w);
    SetForegroundWindow(w);
    if (att) AttachThreadInput(me, ft, FALSE);
}

/* çalışan bir işlemi yeniden başlat (tek kopyalı uygulamalar mevcut pencereyi gösterir).
   Mağaza (paket) uygulamaları exe yolundan açılamaz: kimlikleriyle shell:AppsFolder üzerinden açılır */
typedef LONG(WINAPI *PFN_GetAumid)(HANDLE, UINT32 *, PWSTR);
static int relaunch_exe(const wchar_t *exe) {
    HANDLE sn = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (sn == INVALID_HANDLE_VALUE) return 0;
    PROCESSENTRY32W pe;
    pe.dwSize = sizeof pe;
    wchar_t path[MAX_PATH] = L"", aumid[256] = L"";
    for (BOOL ok = Process32FirstW(sn, &pe); ok && !path[0]; ok = Process32NextW(sn, &pe))
        if (!_wcsicmp(pe.szExeFile, exe)) {
            HANDLE ph = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pe.th32ProcessID);
            if (ph) {
                DWORD len = MAX_PATH;
                if (!QueryFullProcessImageNameW(ph, 0, path, &len)) path[0] = 0;
                static PFN_GetAumid gam;
                if (!gam) gam = (PFN_GetAumid)(void *)GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "GetApplicationUserModelId");
                UINT32 n = 256;
                if (!gam || gam(ph, &n, aumid) != 0) aumid[0] = 0;
                CloseHandle(ph);
            }
        }
    CloseHandle(sn);
    if (aumid[0]) {
        wchar_t cmd[300];
        _snwprintf(cmd, 300, L"shell:AppsFolder\\%ls", aumid);
        cmd[299] = 0;
        if ((INT_PTR)ShellExecuteW(NULL, L"open", cmd, NULL, NULL, SW_SHOWNORMAL) > 32) return 1;
    }
    if (path[0] && (INT_PTR)ShellExecuteW(NULL, L"open", path, NULL, NULL, SW_SHOWNORMAL) > 32) return 1;
    return 0;
}

/* pencerenin uygulama kimliği (görev çubuğu kimliği; tarayıcılar ve mağaza uygulamaları exe adından farklı kimlik kullanır) */
typedef HRESULT(WINAPI *PFN_SHGetPSForWindow)(HWND, REFIID, void **);
static const GUID MY_IID_IPropertyStore = {0x886d8eeb, 0x8cf2, 0x4446, {0x8d, 0x02, 0xcd, 0xba, 0x1d, 0xbd, 0xcf, 0x99}};
static const PROPERTYKEY MY_PKEY_AppUserModel_ID = {{0x9F4C2855, 0x9F79, 0x4B39, {0xA8, 0xD0, 0xE1, 0xD4, 0x2D, 0xE1, 0xD5, 0xF3}}, 5};
static int window_aumid(HWND h, wchar_t *out, int n) {
    static PFN_SHGetPSForWindow fn;
    out[0] = 0;
    if (!fn) fn = (PFN_SHGetPSForWindow)(void *)GetProcAddress(GetModuleHandleW(L"shell32.dll"), "SHGetPropertyStoreForWindow");
    if (!fn) return 0;
    IPropertyStore *ps = NULL;
    if (FAILED(fn(h, &MY_IID_IPropertyStore, (void **)&ps)) || !ps) return 0;
    PROPVARIANT pv;
    PropVariantInit(&pv);
    if (SUCCEEDED(IPropertyStore_GetValue(ps, &MY_PKEY_AppUserModel_ID, &pv)) && pv.vt == VT_LPWSTR && pv.pwszVal) {
        wcsncpy(out, pv.pwszVal, n - 1);
        out[n - 1] = 0;
    }
    PropVariantClear(&pv);
    IPropertyStore_Release(ps);
    return out[0] != 0;
}
typedef struct { const wchar_t *aumid; HWND found; DWORD pid; } FindAumid;
static BOOL CALLBACK find_aumid_cb(HWND h, LPARAM lp) {
    FindAumid *f = (FindAumid *)lp;
    if (!IsWindowVisible(h) && !IsIconic(h)) return TRUE;
    if (GetWindow(h, GW_OWNER) || GetWindowTextLengthW(h) == 0) return TRUE;
    wchar_t id[256];
    if (window_aumid(h, id, 256) && !_wcsicmp(id, f->aumid)) {
        f->found = h;
        return FALSE;
    }
    return TRUE;
}

/* kimlikten exe tahmini: çalışan işlemlerden adı kimliğin içinde geçen en uzunu (ör. OperaSoftware.OperaWebBrowser -> opera.exe) */
static int aumid_guess_exe(const wchar_t *aumid, wchar_t *out, int n) {
    wchar_t low[256];
    wcsncpy(low, aumid, 255);
    low[255] = 0;
    for (wchar_t *c = low; *c; c++) *c = towlower(*c);
    out[0] = 0;
    HANDLE sn = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (sn == INVALID_HANDLE_VALUE) return 0;
    PROCESSENTRY32W pe;
    pe.dwSize = sizeof pe;
    size_t best = 0;
    for (BOOL ok = Process32FirstW(sn, &pe); ok; ok = Process32NextW(sn, &pe)) {
        wchar_t base[MAX_PATH];
        wcsncpy(base, pe.szExeFile, MAX_PATH - 1);
        base[MAX_PATH - 1] = 0;
        for (wchar_t *c = base; *c; c++) *c = towlower(*c);
        wchar_t *dot = wcsrchr(base, L'.');
        if (dot) *dot = 0;
        size_t l = wcslen(base);
        if (l >= 4 && l > best && wcsstr(low, base)) {
            best = l;
            _snwprintf(out, n, L"%ls.exe", base);
            out[n - 1] = 0;
        }
    }
    CloseHandle(sn);
    return out[0] != 0;
}

static void app_activate(void) {
    wchar_t exe[64] = L"", aumid[128];
    EnterCriticalSection(&g_media.cs);
    wcscpy(aumid, g_media.have ? g_media.aumid : L"");
    LeaveCriticalSection(&g_media.cs);
    if (aumid[0]) { /* önce kimliği taşıyan pencere */
        FindAumid fa = {aumid, NULL, 0};
        EnumWindows(find_aumid_cb, (LPARAM)&fa);
        if (fa.found) {
            force_foreground(fa.found);
            return;
        }
    }
    if (g.app_exe[0]) wcscpy(exe, g.app_exe);
    else if (aumid[0] && !wcschr(aumid, L'!') && !wcsstr(aumid, L".exe") && !wcsstr(aumid, L".EXE") &&
             aumid_guess_exe(aumid, exe, 64)) {
        /* exe kimlikten tahmin edildi */
    } else if (aumid[0] && !wcschr(aumid, L'!')) { /* masaüstü uygulaması: kimlik genelde exe adıdır */
        wchar_t low[128];
        const wchar_t *b = wcsrchr(aumid, L'\\');
        wcscpy(low, b ? b + 1 : aumid);
        for (wchar_t *c = low; *c; c++) *c = towlower(*c);
        if (wcsstr(low, L"308046b0af4a39cb")) wcscpy(low, L"firefox");
        if (wcslen(low) < 4 || wcscmp(low + wcslen(low) - 4, L".exe")) wcscat(low, L".exe");
        wcsncpy(exe, low, 63);
        exe[63] = 0;
    }
    if (exe[0]) {
        FindWin f = {exe, NULL};
        EnumWindows(find_win_cb, (LPARAM)&f);
        if (f.found) {
            force_foreground(f.found);
            return;
        }
    }
    /* görünür pencere yok (ör. Spotify tepsiye küçülmüş): uygulamayı yeniden çalıştırmak penceresini açar */
    if (aumid[0] && wcschr(aumid, L'!')) {
        wchar_t cmd[200];
        _snwprintf(cmd, 200, L"shell:AppsFolder\\%ls", aumid);
        cmd[199] = 0;
        if ((INT_PTR)ShellExecuteW(NULL, L"open", cmd, NULL, NULL, SW_SHOWNORMAL) > 32) return;
    }
    if (exe[0] && relaunch_exe(exe)) return;
    if (g.app_exe[0] && app_launch(g.app_path, g.app_aumid)) return; /* seçili uygulama kapalı: başlat */
    if (!exe[0] && !aumid[0]) osd(L"%ls", TR(L"ÇALAN UYGULAMA YOK"));
    else osd(TR(L"%ls AÇILAMADI"), exe[0] ? exe : aumid);
}

static int player_art_hit(int x, int y) {
    if (!player_on() || IsRectEmpty(&g.player_rc)) return 0;
    int ay = g.player_rc.top + g.pl_ib + 12;
    RECT r = {g.player_rc.left, ay, g.player_rc.left + g.pl_art, ay + g.pl_art};
    POINT p = {x, y};
    return PtInRect(&r, p);
}

/* ses değişirken analizörlerin LED matrisinde VOLUME ve değeri; son değişiklikten 1 sn sonra kaybolur */
static int vol_visible(void) { return g.vol_t > 0 && now_s() - g.vol_t < 1.0; }

static int player_hot(int x, int y) {
    POINT p = {x, y};
    if (g.s.stereo && g_sc.np == 2 && PtInRect(&g_sc.p[0].toggle, p)) return 1;
    if (!player_on()) return 0;
    for (int i = 0; i < 4; i++)
        if (PtInRect(&g.pl_use[i], p)) return 1;
    return 0;
}
#endif

/* Paneller: mono = tek analizör; stereo = sol kanal sola, sağ kanal sağa yaslı,
   aralarında boşluk, ikisi de genişliğe yayılır; elle yerleşim (Y) = kayıtlı oranlar */
static int compute_layout(int W, int H, PanelSpec *sp, double *zoom) {
    double z = 1.0;
    RECT fsvp;
    if (g.fullscreen) fsvp = fs_viewport(W, H, &z, NULL);
    else SetRect(&fsvp, 0, 0, W, H);
    *zoom = z;
    memset(sp, 0, sizeof(PanelSpec) * 2);
#ifdef _WIN32
    SetRectEmpty(&g.player_rc);
    SetRectEmpty(&g.gap_rc);
#endif
#ifndef _WIN32
    if (g_lx_dual) { /* iki ekran: sol kanal 1. ekranın, sağ kanal 2. ekranın tamamında */
        int hw = W / 2;
        for (int c = 0; c < 2; c++) {
            sp[c].fit = 1;
            sp[c].tag = c + 1;
            sp[c].ann = 1;
            SetRect(&sp[c].vp, c * hw, fsvp.top, c ? W : hw, fsvp.bottom);
        }
        return 2;
    }
#endif
    if (!g.s.stereo) {
        sp[0].vp = fsvp;
        sp[0].ann = 1;
        sp[0].fit = g.fullscreen; /* tam ekranda barlar ekran genişliğine yayılır */
        return 1;
    }
    for (int c = 0; c < 2; c++) {
        sp[c].fit = 1;
        sp[c].tag = c + 1;
        sp[c].ann = c == 1;
    }
    if (g.s.stereo_custom) {
        for (int c = 0; c < 2; c++) {
            const double *r = g.s.lay[c];
            /* tam ekranda oranlar ekrana değil, pencere boyutundaki alana göre */
            int AW = fsvp.right - fsvp.left, AH = fsvp.bottom - fsvp.top;
            SetRect(&sp[c].vp, fsvp.left + (int)(r[0] * AW), fsvp.top + (int)(r[1] * AH),
                    fsvp.left + (int)((r[0] + r[2]) * AW), fsvp.top + (int)((r[1] + r[3]) * AH));
        }
    } else {
        RECT A = fsvp; /* stereo da tam ekranda pencere boyutunda kalır */
        int aw = A.right - A.left;
        int gap = (int)fmax(24, aw * 0.04);
#ifdef _WIN32
#endif
        int hw = (aw - gap) / 2;
        SetRect(&sp[0].vp, A.left, A.top, A.left + hw, A.bottom);
        SetRect(&sp[1].vp, A.right - hw, A.top, A.right, A.bottom);
        sp[0].align = -1;
        sp[1].align = 1;
    }
#ifdef _WIN32
    if (sp[1].vp.left > sp[0].vp.right)
        SetRect(&g.gap_rc, sp[0].vp.right, fsvp.top, sp[1].vp.left, fsvp.bottom);
    if (player_on()) player_place(sp);
#endif
    return 2;
}

/* çift çözünürlük: uzun FFT bası ayırır ama geç tepki verir (8192 = 170 ms pencere). Yeterince geniş
   bantlar (orta / tiz) kısa FFT'den (2048 = 43 ms) okunur: barlar sese ~60 ms daha erken tepki verir */
#define FAST_FFT 2048
static Spectrum *g_spf[2];
static void reconfigure(void) {
    for (int c = 0; c < 2; c++) {
        spectrum_configure(g.sp[c], (int)g_audio.sample_rate, effective_fft_size(&g.s), g.s.bands);
        if (!g_spf[c]) g_spf[c] = (Spectrum *)calloc(1, sizeof(Spectrum));
        spectrum_configure(g_spf[c], (int)g_audio.sample_rate, FAST_FFT, g.s.bands);
    }
}

static void open_source(int kind, int announce) {
    if (audio_open(&g_audio, kind)) {
        g.s.source = kind; /* yalnızca başarılı seçim kalıcı tercih olarak kaydedilir */
        if (announce) osd(L"%ls", TR(SOURCE_NAMES[kind]));
    } else {
        /* istenen kaynak açılamadı: demo ile devam et, kullanıcıya bildir */
        audio_open(&g_audio, SRC_DEMO);
        osd(TR(L"%hs ACILAMADI -> DEMO"), kind == SRC_LOOPBACK ? "LOOPBACK" : "MIC");
    }
    reconfigure();
}

#ifdef _WIN32
/* seçili uygulamanın sesini yakalamaya başla; desteklenmiyorsa sisteme dön */
static int app_capture(DWORD pid) {
    g_audio.target_pid = (LONG)pid;
    if (audio_open(&g_audio, SRC_LOOPBACK)) {
        g.s.source = SRC_LOOPBACK;
        g.app_pending = 0;
        return 1;
    }
    g_audio.target_pid = 0;
    g_audio.app_name[0] = 0;
    g.app_exe[0] = 0;
    g.s.app_src[0] = 0;
    g.app_pending = 0;
    app_icon_path(NULL);
    if (audio_open(&g_audio, SRC_LOOPBACK)) g.s.source = SRC_LOOPBACK;
    else audio_open(&g_audio, SRC_DEMO);
    osd(L"%ls", TR(L"UYGULAMA SESI ALINAMADI (Windows 10 2004+ gerekir) -> SISTEM"));
    return 0;
}

/* sağ tık menüsünden kaynak: -1 = sistemin tüm sesi, değilse g_apps[i].
   Uygulama kapalıysa (launch ise) başlatılır; açılana dek analizör sessiz kalır, açılınca o dinlenir */
static void app_select_ex(int i, int launch) {
#ifdef RQ_MEDIA_FAKE
    if (i >= 0 && !g_apps[i].pid && !g_apps[i].path[0]) { /* test: sahte kaynak (ses yakalamadan yalnızca arayüz) */
        wcscpy(g.app_exe, g_apps[i].exe);
        wcscpy(g_audio.app_name, g_apps[i].name);
        app_icon_load(GetCurrentProcessId());
        media_set_pref(g.app_exe);
        osd(L"%ls", g_apps[i].name);
        return;
    }
#endif
    if (i < 0) {
        g_audio.target_pid = 0;
        g_audio.app_name[0] = 0;
        g.app_exe[0] = 0;
        g.s.app_src[0] = 0;
        g.app_pending = 0;
        app_icon_path(NULL);
        if (audio_open(&g_audio, SRC_LOOPBACK)) {
            g.s.source = SRC_LOOPBACK;
            osd(L"%ls", TR(L"SISTEM (TUM SESLER)"));
        } else {
            audio_open(&g_audio, SRC_DEMO);
            osd(L"%ls", TR(L"LOOPBACK ACILAMADI"));
        }
    } else {
        AppSrc A = g_apps[i];
        wcscpy(g.app_exe, A.exe);
        wcsncpy(g_audio.app_name, A.name, 63);
        g_audio.app_name[63] = 0;
        WideCharToMultiByte(CP_UTF8, 0, g.app_exe, -1, g.s.app_src, 64, NULL, NULL);
        wcscpy(g.app_path, A.path);
        if (!g.app_path[0] && A.pid) pid_path(A.pid, g.app_path, MAX_PATH);
        wcscpy(g.app_aumid, A.aumid);
        app_icon_path(g.app_path);
        DWORD pid = A.pid ? pid_root(A.pid, A.exe) : 0;
        if (pid) {
            if (app_capture(pid)) osd(L"%ls", A.name);
        } else { /* kapalı: başlat, açılınca dinle */
            audio_stop(&g_audio);
            g_audio.kind = SRC_LOOPBACK;
            g_audio.target_pid = 0;
            g.s.source = SRC_LOOPBACK;
            g.app_pending = 1;
            g.app_check_t = now_s();
            if (launch) {
                if (app_launch(g.app_path, g.app_aumid)) osd(TR(L"%ls AÇILIYOR"), A.name);
                else osd(TR(L"%ls AÇILAMADI"), A.name);
            } else osd(TR(L"%ls KAPALI: AÇILINCA DİNLENECEK"), A.name);
        }
    }
    g.vol_poll_t = 0;
    media_set_pref(g.app_exe);
    reconfigure();
}
static void app_select(int i) { app_select_ex(i, 0); } /* kapalı uygulama başlatılmaz; açılınca dinlenir */

/* render döngüsünden: seçili uygulama kapandıysa bekle, açıldıysa yakala */
static void app_watch(void) {
    if (!g.app_exe[0] || g_audio.kind != SRC_LOOPBACK) return;
    double t = now_s();
    if (!g.app_pending) {
        if (!g_audio.target_pid) { /* yakalama iş parçacığı uygulamanın kapandığını gördü */
            audio_stop(&g_audio);
            g.app_pending = 1;
            g.app_check_t = t;
            osd(TR(L"%ls KAPANDI"), g_audio.app_name);
        }
        return;
    }
    if (t - g.app_check_t < 1.0) return;
    g.app_check_t = t;
    DWORD pid = exe_running(g.app_exe);
    if (pid) {
        if (!g.app_path[0]) pid_path(pid, g.app_path, MAX_PATH);
        if (!g.app_icon) app_icon_path(g.app_path);
        app_capture(pid);
        g.vol_poll_t = 0;
        media_set_pref(g.app_exe);
        reconfigure();
    }
}
#endif

static void set_eq(int on);

/* ayarlardaki renkleri renk ekranına yükle (açılışta ve preset yüklenince) */
static void picker_reload(void) {
    RGB3 cols[7];
    if (g.s.theme == THEME_CUSTOM) {
        for (int i = 0; i < 3; i++) cols[i] = rgb3(g.s.custom[i][0], g.s.custom[i][1], g.s.custom[i][2]);
    } else {
        const Theme *t = current_theme();
        cols[0] = theme_color_at(t, 0.3);
        cols[1] = theme_color_at(t, 0.72);
        cols[2] = theme_color_at(t, 0.95);
    }
    cols[3] = rgb3(g.s.frame_color[0], g.s.frame_color[1], g.s.frame_color[2]);
    for (int i = 0; i < 3; i++) cols[4 + i] = g.s.el_custom[i] ? el_rgb(&g.s, i) : el_default(current_theme(), i);
    picker_open(cols, g.s.el_custom);
}

static void open_picker(void) {
    if (g.eq_open) set_eq(0); /* EQ ve renk ekranı aynı anda açık olmaz */
    g_pick.cp_save_mode = 0;
    g_pick.cp_pick = 0;
    g_pick.cp_edit = 0;
    picker_reload();
    int w, h;
    picker_size(&w, &h);
    popwin_show(&g_pickw, w, h);
    update_cursor();
}

static void close_picker(void) {
    g_pick.active = 0;
    g_pick.dragging = 0;
    g_pick.cp_edit = 0;
    g_pick.cp_save_mode = 0;
    g_pick.cp_pick = 0;
    popwin_hide(&g_pickw);
    update_cursor();
}

static void set_help(int on) {
    g.show_help = on;
    if (on) {
        int w, h;
        help_size(&w, &h);
        popwin_show(&g_helpw, w, h);
    } else {
        popwin_hide(&g_helpw);
    }
}

static void picker_apply(void) {
    g.s.frame_color[0] = g_pick.colors[3].r;
    g.s.frame_color[1] = g_pick.colors[3].g;
    g.s.frame_color[2] = g_pick.colors[3].b;
    for (int i = 0; i < 3; i++) {
        g.s.el_custom[i] = g_pick.cust[i];
        if (g_pick.cust[i]) {
            g.s.el_col[i][0] = g_pick.colors[4 + i].r;
            g.s.el_col[i][1] = g_pick.colors[4 + i].g;
            g.s.el_col[i][2] = g_pick.colors[4 + i].b;
        }
    }
    /* bölge renkleri değişmediyse (yalnızca çerçeve/etiket ayarlandıysa) hazır tema korunur */
    if (g.s.theme == THEME_CUSTOM || memcmp(g_pick.colors, g_pick.orig, sizeof g_pick.orig)) {
        for (int i = 0; i < 3; i++) {
            g.s.custom[i][0] = g_pick.colors[i].r;
            g.s.custom[i][1] = g_pick.colors[i].g;
            g.s.custom[i][2] = g_pick.colors[i].b;
        }
        g.s.theme = THEME_CUSTOM;
    }
    /* temaya bağlı kalanların kutuları güncel tema rengini göstersin */
    for (int i = 0; i < 3; i++)
        if (!g_pick.cust[i]) g_pick.colors[4 + i] = el_default(current_theme(), i);
    if (g_pick.target >= 4 && !g_pick.cust[g_pick.target - 4]) picker_select(g_pick.target);
}

static void picker_mouse_event(UINT msg, int x, int y, WPARAM wp) {
    if (!g_pick.active) return;
    if (msg == WM_LBUTTONDOWN) SetCapture(g_pickw.hwnd);
    if (msg == WM_LBUTTONUP) ReleaseCapture();
    if (picker_mouse(msg, x, y, (wp & MK_SHIFT) != 0)) picker_apply();
}

/* ======================================================================
 * E: ekolayzer (her analizör bandı için ±12 dB)
 * Windows: RQ'nun kendi APO'su (rqeq.dll, RQ.exe içinde gömülü) sistem sesine
 * uygular; ilk kullanımda "EQ'YU KUR" bir kez yönetici izniyle kurar
 * (rqeq_install.inc). Eğri %ProgramData%\RetroQualizer\eq.txt'ye yazılır,
 * APO dosyayı izler; değişiklik anında duyulur.
 * Linux/Pi: EQ programın kendi ses yolunda (linux_audio.inc).
 * ====================================================================== */
#ifdef _WIN32
#include "rqeq_install.inc"
#include "rqroute.inc"
#endif
#define EQ_MAX 12.0
#define EQ_PAD 20
#define EQ_COL 54
/* 12 sabit EQ bandı (aralıklar eşit değil; eğri log-frekansta parça parça hesaplanır) */
#define EQ_N 12
static const double EQ_FREQ[EQ_N] = {30, 60, 120, 240, 500, 1000, 2000, 4000, 8000, 12000, 16000, 20000};
static const wchar_t *EQ_LABELS[EQ_N] = {L"30", L"60", L"120", L"240", L"500", L"1k",
                                         L"2k", L"4k", L"8k", L"12k", L"16k", L"20k"};

/* f -> bant ekseni (0 = 30 Hz, 11 = 20 kHz; aradaki yer o aralıkta log-oran);
   ilk aralığın dışına aynı eğimle uzar */
static double eq_band_pos(double f) {
    if (f <= EQ_FREQ[0]) return log(f / EQ_FREQ[0]) / log(EQ_FREQ[1] / EQ_FREQ[0]);
    for (int i = 0; i < EQ_N - 1; i++)
        if (f <= EQ_FREQ[i + 1]) return i + log(f / EQ_FREQ[i]) / log(EQ_FREQ[i + 1] / EQ_FREQ[i]);
    return EQ_N - 1 + log(f / EQ_FREQ[EQ_N - 1]) / log(EQ_FREQ[EQ_N - 1] / EQ_FREQ[EQ_N - 2]);
}
static double eq_band_freq(double u) {
    int i = u < 0 ? 0 : u >= EQ_N - 1 ? EQ_N - 2 : (int)u;
    return EQ_FREQ[i] * pow(EQ_FREQ[i + 1] / EQ_FREQ[i], u - i);
}
#ifdef _WIN32
#define EQ_TRACK_H 240
#else
#define EQ_TRACK_H 150 /* 360 px yüksek ekrana sığsın */
#endif
static const wchar_t *EQ_HINTS[] = {
    L"Sürgüyü sürükle: komşu bantlar çan eğrisiyle birlikte (EĞRİ: DAR / ORTA / GENİŞ)",
    L"Tekerlek: tek bant ±0.5 dB   Sağ tık: bandı sıfırla   MAKE-UP: çıkış kazancı   CLIP'e tık: söndür",
    L"OTO KISMA: yükseltilen frekans kadar genel sesi kısar (kırpılmaz ama ses düşer). Kapalıyken CLIP'i izleyin",
    L"Aradaki tüm frekanslar 12 banttan geçen yumuşak eğriye göre ayarlanır (noktalar: analizör bantları)",
    L"PRESET: tık = çağır   KAYDET sonra yuva (ya da Shift+tık) = kaydet   çift tık = ad   sağ tık = sil",
    L"Boş (siyah) yerden sürükle: taşı   Köşe: büyüt/küçült   E / Esc: kapat",
    L"SANAL KABLO: EQ'nun giremediği cihazlar (ör. AirPods) için; VB-CABLE gerekir. ÇIKIŞ'a tık: cihazı değiştir",
};
#ifdef _WIN32
#define N_EQ_HINTS 7
#else
#define N_EQ_HINTS 0
#endif
static int g_eq_found = -1;         /* -1 bakılmadı, 0 kurulu değil, 1 kurulu */
static int g_eq_state, g_eq_newdev; /* Windows: 0 yok / 1 kurulu / 2 DLL eski; EQ takılmamış etkin cihaz sayısı */
#define APO_TIP L"EQ, RQ'nun kendi ses eklentisiyle tüm sistem sesine uygulanır. Kurulum bir kez yönetici izni ister."
static int eq_find_apo(void);
static const wchar_t *eq_btn_label(void);
static wchar_t g_eq_status[200];

typedef struct {
    int w, h, n, x0, track_y, label_y, status_y, hints_y;
    int mk_x;   /* make-up fader merkezi */
    RECT led;   /* clipping ışığı */
    RECT autog; /* OTO KISMA düğmesi */
    RECT psave, preset[EQP_N]; /* preset: KAYDET + yuvalar */
    int preset_y;
    RECT onoff, reset, curve[3];
    RECT apo_dl; /* APO yoksa: indirme düğmesi (yoksa boş) */
    RECT rt_on, rt_out; /* Windows: sanal kablo aç/kapa + çıkış cihazı (yoksa boş) */
    int tip_y;
} EqLayout;
static const wchar_t *EQ_CURVE_NAMES[3] = {L"DAR", L"ORTA", L"GENİŞ"};
static const double EQ_CURVE_SIGMA[3] = {0.45, 0.9, 1.6}; /* çan genişliği, oktav */
static double g_eq_base[EQ_N]; /* sürükleme başındaki kazançlar */

static double *eq_gains(void) { return g.s.eq12; }

/* f frekansındaki kazanç: 12 bant noktasından geçen Catmull-Rom eğrisi
   (log-frekans ekseninde); uç bantların dışında düz devam eder */
static double eq_curve_gn(const double *gn, double f) {
    double u = eq_band_pos(f);
    if (u <= 0) return gn[0];
    if (u >= EQ_N - 1) return gn[EQ_N - 1];
    int i = (int)u;
    double t = u - i;
    double p0 = gn[i > 0 ? i - 1 : 0], p1 = gn[i], p2 = gn[i + 1], p3 = gn[i + 2 < EQ_N ? i + 2 : EQ_N - 1];
    double v = 0.5 * (2 * p1 + (-p0 + p2) * t + (2 * p0 - 5 * p1 + 4 * p2 - p3) * t * t + (-p0 + 3 * p1 - 3 * p2 + p3) * t * t * t);
    return clampd(v, -EQ_MAX, EQ_MAX);
}
static double eq_curve_at(double f) { return eq_curve_gn(g.s.eq12, f); }

static EqLayout eq_layout(void) {
    EqLayout L;
    int sl = line_h(g_pick_small), line = line_h(g_pick_font);
    L.n = EQ_N;
    int hint_w = 0;
    for (int i = 0; i < N_EQ_HINTS; i++) {
        int w = text_size(g_pick_small, TR(EQ_HINTS[i])).cx;
        if (w > hint_w) hint_w = w;
    }
    const wchar_t *btn = eq_btn_label();
    int apo_miss = btn && g_eq_state == 0, dl_w = 0;
    if (btn) {
        dl_w = text_size(g_pick_small, TR(btn)).cx + 28;
        int need = text_size(g_pick_font, TR(L"UYARI: EQ bu cihazın ses yoluna girmedi (Windows eklentiyi yüklemedi)")).cx + 16 + dl_w;
        if (need > hint_w) hint_w = need;
    }
    if (apo_miss) {
        int tip_w = text_size(g_pick_small, TR(APO_TIP)).cx;
        if (tip_w > hint_w) hint_w = tip_w;
    }
    int scale_w = 46; /* sol dB ölçeği */
    int right_w = 34 + EQ_COL + 120; /* ayraç + make-up fader + clip ışığı / OTO KISMA */
    int body_w = scale_w + L.n * EQ_COL + right_w;
    L.w = body_w + 2 * EQ_PAD;
    if (L.w < hint_w + 2 * EQ_PAD) L.w = hint_w + 2 * EQ_PAD;
    if (L.w < 780) L.w = 780;
    L.x0 = (L.w - body_w) / 2 + scale_w;
    L.mk_x = L.x0 + L.n * EQ_COL + 34 + EQ_COL / 2;
    int bh = 28, bw_on = 110, bw_rs = 100;
    SetRect(&L.onoff, L.w - EQ_PAD - bw_on, 8, L.w - EQ_PAD, 8 + bh);
    SetRect(&L.reset, L.onoff.left - 10 - bw_rs, 8, L.onoff.left - 10, 8 + bh);
    int cw = 66, cx = L.reset.left - 18 - 3 * cw - 2 * 4;
    for (int i = 0; i < 3; i++) SetRect(&L.curve[i], cx + i * (cw + 4), 8, cx + i * (cw + 4) + cw, 8 + bh);
    L.track_y = POP_DRAG_H + sl + 14;
    L.label_y = L.track_y + EQ_TRACK_H + 12;
    int lc = L.mk_x + EQ_COL / 2 + 60; /* sağ sütunun ortası */
    SetRect(&L.led, lc - 15, L.track_y, lc + 15, L.track_y + 30);
    int ay = L.led.bottom + 6 + 3 * sl + 14;
    SetRect(&L.autog, lc - 50, ay, lc + 50, ay + 26);
    L.preset_y = L.label_y + sl + 16;
    {
        int ph = 44, sw = 96, gap = 6;
        int pw = (L.w - 2 * EQ_PAD - sw - 14 - (EQP_N - 1) * gap) / EQP_N;
        int px0 = EQ_PAD + sw + 14;
        SetRect(&L.psave, EQ_PAD, L.preset_y, EQ_PAD + sw, L.preset_y + ph);
        for (int i = 0; i < EQP_N; i++)
            SetRect(&L.preset[i], px0 + i * (pw + gap), L.preset_y, px0 + i * (pw + gap) + pw, L.preset_y + ph);
        L.status_y = L.preset_y + ph + 14;
    }
    L.hints_y = L.status_y + line + 8;
    SetRectEmpty(&L.apo_dl);
    SetRectEmpty(&L.rt_on);
    SetRectEmpty(&L.rt_out);
    if (btn) SetRect(&L.apo_dl, L.w - EQ_PAD - dl_w, L.status_y - 5, L.w - EQ_PAD, L.status_y + line + 5);
#ifdef _WIN32
    { /* sanal kablo satırı */
        int ry = L.status_y + line + 10, rh = sl + 10;
        int ow = text_size(g_pick_small, TR(L"SANAL KABLO: KAPALI")).cx;
        int ow2 = text_size(g_pick_small, TR(L"SANAL KABLO: AÇIK")).cx;
        if (ow2 > ow) ow = ow2;
        SetRect(&L.rt_on, EQ_PAD, ry, EQ_PAD + ow + 24, ry + rh);
        if (g.s.route_on) SetRect(&L.rt_out, L.rt_on.right + 10, ry, L.w - EQ_PAD, ry + rh);
        L.hints_y = ry + rh + 10;
    }
#endif
    L.tip_y = L.hints_y;
    if (apo_miss) L.hints_y += sl + 6; /* kurulum ipucu satırı */
    L.h = L.hints_y + N_EQ_HINTS * sl + EQ_PAD;
    return L;
}

static void eq_size(int *w, int *h) {
    EqLayout L = eq_layout();
    *w = L.w;
    *h = L.h;
}

static int eq_gain_y(const EqLayout *L, double gain) {
    return L->track_y + (int)((EQ_MAX - gain) / (2 * EQ_MAX) * (EQ_TRACK_H - 1) + 0.5);
}

/* EQ penceresinde etkileşimli yer mi? (değilse tıklayınca pencere taşınır) */
static int eq_hit(int x, int y) {
    EqLayout L = eq_layout();
    POINT p = {x, y};
    if (PtInRect(&L.onoff, p) || PtInRect(&L.reset, p) || PtInRect(&L.led, p) || PtInRect(&L.autog, p) ||
        PtInRect(&L.psave, p) || PtInRect(&L.apo_dl, p) || PtInRect(&L.rt_on, p) || PtInRect(&L.rt_out, p))
        return 1;
    for (int i = 0; i < EQP_N; i++)
        if (PtInRect(&L.preset[i], p)) return 1;
    for (int i = 0; i < 3; i++)
        if (PtInRect(&L.curve[i], p)) return 1;
    return x >= L.x0 - 8 && x <= L.mk_x + EQ_COL / 2 && y >= L.track_y - 30 && y <= L.label_y + 20; /* sürgüler */
}

#ifdef _WIN32
/* RQ EQ (kendi APO'muz) kurulu mu? */
static int eq_find_apo(void) {
    if (g_eq_found >= 0) return g_eq_found;
    g_eq_state = rqeq_status(&g_eq_newdev);
    return g_eq_found = g_eq_state != 0;
}
/* durum düğmesinin yazısı (NULL: düğme yok) */
static const wchar_t *eq_btn_label(void) {
    eq_find_apo();
    if (g_eq_state == 0) return L"EQ'YU KUR";
    if (g_eq_state == 2) return L"EQ'YU GÜNCELLE";
    if (g_eq_newdev > 0) return L"YENİ CİHAZA KUR";
    return L"EQ'YU KALDIR";
}
#else
/* Linux: EQ programın içinde (APO gerekmez) */
static int eq_find_apo(void) { return g_eq_found = 1; }
static const wchar_t *eq_btn_label(void) { return NULL; }
#endif

static double eq_preamp(double mx);

#ifdef _WIN32
/* EQ eğrisini 1/12 oktav noktalarda örnekle, 31 filtreye oturt, RQ EQ ayar dosyasına yaz */
/* off = 1: ayar değişmeden sistem EQ'sunu düz yap (programdan çıkarken) */
static void rt_status(void);
static void eq_write_mode(int off) {
    g.eq_pending = 0;
    if (!g.s.route_on && !eq_find_apo()) {
        wcscpy(g_eq_status, L"RQ EQ KURULU DEĞİL: sistem sesine uygulamak için kurun");
        return;
    }
    int on = g.s.eq_on && !off;
    double g31[RQEQ_N] = {0}, pre = 0;
    if (on) {
        double fr[128], gv[128], mx = 0;
        int n = 0;
        for (double fq = 20.0; fq <= 20000.0 && n < 128; fq *= pow(2.0, 1.0 / 12)) {
            fr[n] = fq;
            gv[n] = eq_curve_at(fq);
            if (gv[n] > mx) mx = gv[n];
            n++;
        }
        rqeq_fit(fr, gv, n, 48000.0, g31);
        pre = eq_preamp(mx);
    }
    if (g.s.route_on) { /* EQ'yu RQ kendisi uygular; APO (kuruluysa) düz kalır ki iki kez uygulanmasın */
        rt_set_eq(on, g31, pre);
        if (eq_find_apo()) rqeq_write_settings(0, NULL, 0);
        rt_status();
        return;
    }
    if (!rqeq_write_settings(on, g31, pre)) {
        wcscpy(g_eq_status, L"YAZILAMADI: RQ EQ ayar dosyasına yazma izni yok");
        return;
    }
    if (g_eq_state == 2) wcscpy(g_eq_status, L"RQ EQ ESKİ SÜRÜM: güncelleyin");
    else if (g_eq_newdev > 0) wcscpy(g_eq_status, L"YENİ SES CİHAZI: EQ bu cihaza henüz kurulmadı");
    else if (rqeq_reboot_pending()) wcscpy(g_eq_status, L"RQ EQ KURULDU: etkinleşmesi için Windows'u yeniden başlatın");
    else wcscpy(g_eq_status, g.s.eq_on ? L"RQ EQ: SİSTEM SESİNE UYGULANIYOR" : L"RQ EQ: KAPALI (DÜZ)");
}

/* KUR / GÜNCELLE / YENİ CİHAZA KUR / KALDIR düğmesi */
static void eq_install_click(void) {
    eq_find_apo();
    int uninst = g_eq_state == 1 && g_eq_newdev == 0;
    if (uninst && MessageBoxW(g_eqw.hwnd, TR(L"RQ EQ sistemden kaldırılsın mı? (Ses birkaç saniye kesilir)"), APP_TITLE,
                              MB_YESNO | MB_ICONQUESTION | MB_TOPMOST) != IDYES)
        return;
    int rc = rqeq_run_elevated(g.hwnd, uninst ? L"/rqeq-uninstall" : L"/rqeq-install");
    g_eq_found = -1;
    eq_find_apo();
    if (!uninst && g_eq_found) eq_write_mode(0); /* eğriyi hemen uygula */
    if (rc == -1) wcscpy(g_eq_status, L"İPTAL EDİLDİ: yönetici izni verilmedi");
    else if (uninst) wcscpy(g_eq_status, rc == RQI_OK ? L"RQ EQ KALDIRILDI" : rc == RQI_REBOOT ? L"RQ EQ KALDIRILDI: Windows'u yeniden başlatın" : L"KALDIRMA BAŞARISIZ");
    else if (rc == RQI_OK) wcscpy(g_eq_status, L"RQ EQ KURULDU: SİSTEM SESİNE UYGULANIYOR");
    else if (rc == RQI_REBOOT) wcscpy(g_eq_status, L"RQ EQ KURULDU: etkinleşmesi için Windows'u yeniden başlatın");
    else if (rc == RQI_FAIL_DEV && g_eq_found) wcscpy(g_eq_status, L"KURULDU AMA BAZI CİHAZLARA TAKILAMADI");
    else wcscpy(g_eq_status, L"KURULUM BAŞARISIZ");
    int w, h;
    eq_size(&w, &h);
    popwin_show(&g_eqw, w, h);
}

/* ---- sanal kablo yönlendirmesi (rqroute.inc) ---- */
static int g_rt_err; /* 0 yok, 1 kablo yok, 2 varsayılan değiştirilemedi / çıkış yok */
static void rt_status(void) {
    if (!g.s.route_on) return;
    if (g_rt_err == 1) wcscpy(g_eq_status, L"SANAL KABLO BULUNAMADI: VB-CABLE kurun (sayfası tarayıcıda açıldı)");
    else if (g_rt_err == 2) wcscpy(g_eq_status, L"SANAL KABLO: Windows çıkışı kabloya alınamadı");
    else if (g_rt.state == 2) wcscpy(g_eq_status, L"SANAL KABLO: çıkış cihazı açılamadı, yeniden deneniyor");
    else wcscpy(g_eq_status, g.s.eq_on ? L"SANAL KABLO: EQ SESE UYGULANIYOR" : L"SANAL KABLO: EQ KAPALI (DÜZ)");
}
static void rt_apply(void) {
    g_rt_err = 0;
    int r = rt_start(g.s.route_out, 256);
    if (r == 0) g_rt_err = 1;
    else if (r < 0) g_rt_err = 2;
    eq_write_mode(0);
}
static void eq_route_click(void) {
    g.s.route_on = !g.s.route_on;
    if (g.s.route_on) {
        rt_apply();
        if (g_rt_err == 1) {
            g.s.route_on = 0;
            ShellExecuteW(NULL, L"open", L"https://vb-audio.com/Cable/", NULL, NULL, SW_SHOWNORMAL);
            wcscpy(g_eq_status, L"SANAL KABLO BULUNAMADI: VB-CABLE kurun (sayfası tarayıcıda açıldı)");
        }
    } else {
        rt_stop(1);
        g_rt_err = 0;
        g_eq_status[0] = 0;
        eq_write_mode(0); /* APO kuruluysa EQ yeniden onunla */
    }
    save_settings();
    int w, h;
    eq_size(&w, &h);
    popwin_show(&g_eqw, w, h);
}
static void eq_route_out_click(void) {
    rt_next_out(g.s.route_out, 256);
    save_settings();
}
/* saniyede bir: kullanıcı Windows'tan başka bir çıkış seçtiyse onu yönlendirmenin
   çıkışı yap ve varsayılanı yeniden kabloya al; durum yazısını tazele */
static void rt_tick(void) {
    static double t0;
    if (!g.s.route_on || !g_rt.thread || g.quitting) return;
    double t = now_s();
    if (t - t0 < 1.0) return;
    t0 = t;
    wchar_t def[RT_IDLEN];
    rt_default_id(def);
    if (def[0] && g_rt.cable[0] && wcscmp(def, g_rt.cable) != 0) {
        RtDev L[16];
        int n = rt_enum(NULL, L, 16);
        for (int i = 0; i < n; i++)
            if (wcscmp(L[i].id, def) == 0) {
                wcsncpy(g.s.route_out, def, 255);
                g.s.route_out[255] = 0;
                EnterCriticalSection(&g_rt.cs);
                wcscpy(g_rt.want, def);
                LeaveCriticalSection(&g_rt.cs);
                save_settings();
            }
        rt_set_default(g_rt.cable);
    }
    if (!wcsstr(g_eq_status, L"SANAL KABLO BULUNAMADI")) rt_status();
}
#else
/* Linux: eğriyi 1/12 oktav noktalarda örnekle, ses iş parçacığının filtrelerine oturt */
static void eq_write_mode(int off) {
    g.eq_pending = 0;
    double fr[128], gv[128], mx = 0;
    int n = 0;
    for (double fq = 20.0; fq <= 20000.0 && n < 128; fq *= pow(2.0, 1.0 / 12)) {
        fr[n] = fq;
        gv[n] = eq_curve_at(fq);
        if (gv[n] > mx) mx = gv[n];
        n++;
    }
    int on = g.s.eq_on && !off;
    lx_eq_set(on, fr, gv, n, on ? eq_preamp(mx) : 0.0);
    if (!g_audio.passthrough && g_audio.kind != SRC_DEMO)
        wcscpy(g_eq_status, L"EQ: SES ÇIKIŞI YOK (yalnızca analiz)");
    else
        wcscpy(g_eq_status, g.s.eq_on ? L"EQ: SESE UYGULANIYOR" : L"EQ KAPALI (DÜZ)");
}
#endif

static void eq_write(void) { eq_write_mode(0); }

static void eq_schedule(void) { g.eq_pending = now_s() + 0.15; }

#define EQ_DRAG_MK (EQ_N + 1)

/* eğrinin en yüksek noktası (20 Hz - 20 kHz) */
static double eq_curve_max(void) {
    double mx = -EQ_MAX;
    for (double fq = 20.0; fq <= 20000.0; fq *= pow(2.0, 1.0 / 12)) {
        double v = eq_curve_at(fq);
        if (v > mx) mx = v;
    }
    return mx;
}

/* EQ'nun ön kazancı. OTO KISMA açıksa en çok yükseltilen frekans kadar tüm ses
   kısılır (hiçbir frekans kırpılmaz ama tiz yükseltince genel ses düşer);
   kapalıysa (varsayılan) yalnızca make-up uygulanır, CLIP ışığı uyarır. */
static double eq_preamp(double mx) { return (g.s.eq_autogain && mx > 0 ? -mx : 0.0) + g.s.eq_makeup; }

/* clipping ışığı: yakalanan ses 0 dBFS'e değdiyse ya da EQ + make-up sonrası
   tahmini tepe 0 dBFS'i aşıyorsa yanar (1.5 sn tutulur) */
static void eq_clip_update(void) {
#ifndef _WIN32
    /* Pi: analizör EQ sonrası sesi görür; tepe doğrudan ölçülür (tahmin gerekmez) */
    if (g_out_peak > g.in_peak) g.in_peak = g_out_peak;
    g_out_peak = 0;
    g.eq_out_db = 20.0 * log10(fmax(g.in_peak, 1e-9));
    if (g.in_peak >= 0.999f) g.clip_until = now_s() + 1.5;
    return;
#endif
    double pk = 20.0 * log10(fmax(g.in_peak, 1e-9));
    double gain = 0;
    if (g.s.eq_on) {
        /* tepeyi belirleyen, sinyalde gerçekten enerji olan bantlardır: her bandın
           EQ kazancını o bandın en güçlü banda göre seviyesiyle tartarak etkin
           yükseltmeyi bul (sessiz tiz bantları yükseltmek tepeyi artırmaz) */
        const Spectrum *sp = g.sp[0];
        double dmax = -1e9, eff = -1e9;
        for (int i = 0; sp && i < sp->n; i++)
            if (g.band_db[i] > dmax) dmax = g.band_db[i];
        for (int i = 0; sp && i < sp->n; i++) {
            double e = eq_curve_at(sp->centers[i]) + (g.band_db[i] - dmax);
            if (e > eff) eff = e;
        }
        if (eff < -EQ_MAX) eff = 0;
        gain = eq_preamp(eq_curve_max()) + eff;
    }
    g.eq_out_db = pk + gain;
    if (g.in_peak >= 0.999f || g.eq_out_db > 0.0) g.clip_until = now_s() + 1.5;
}

/* yumuşak kenarlı daire: renk c, kenarda zemine karışır */
static void disc_aa(Buf *b, double cx, double cy, double r, RGB3 c, double alpha) {
    int x0 = (int)floor(cx - r - 1), x1 = (int)ceil(cx + r + 1), y0 = (int)floor(cy - r - 1), y1 = (int)ceil(cy + r + 1);
    for (int y = y0; y <= y1; y++) {
        if (y < 0 || y >= b->h) continue;
        for (int x = x0; x <= x1; x++) {
            if (x < 0 || x >= b->w) continue;
            double d = hypot(x + 0.5 - cx, y + 0.5 - cy);
            double a = clampd(r - d + 0.5, 0, 1) * alpha;
            if (a <= 0) continue;
            uint32_t *p = b->p + (size_t)y * b->w + x, v = *p;
            int rr = (int)(c.r * a + ((v >> 16) & 255) * (1 - a)), gg = (int)(c.g * a + ((v >> 8) & 255) * (1 - a)),
                bb = (int)(c.b * a + (v & 255) * (1 - a));
            *p = ((uint32_t)rr << 16) | ((uint32_t)gg << 8) | (uint32_t)bb;
        }
    }
}

/* retro müzik setlerindeki gibi: küçük yuvarlak metal knob, ortasında kırmızı led */
static void eq_knob(Buf *b, int cx, int cy, int on, int active) {
    double x = cx + 0.5, y = cy + 0.5;
    disc_aa(b, x, y + 1.5, 10.5, rgb3(0, 0, 0), 0.6);           /* gölge */
    disc_aa(b, x, y, 10, rgb3(40, 40, 40), 1);                  /* dış kenar */
    disc_aa(b, x, y, 9, rgb3(150, 150, 150), 1);                /* metal gövde */
    disc_aa(b, x - 1.2, y - 1.6, 6.8, rgb3(195, 195, 195), 0.8); /* üst ışık */
    disc_aa(b, x, y, 4.4, rgb3(30, 10, 10), 1);                 /* led yuvası */
    if (on) {
        disc_aa(b, x, y, active ? 6.5 : 5.2, rgb3(255, 40, 20), 0.25); /* hale */
        disc_aa(b, x, y, 3.4, active ? rgb3(255, 120, 90) : rgb3(255, 35, 20), 1);
        disc_aa(b, x - 0.9, y - 1.0, 1.2, rgb3(255, 210, 200), 0.9); /* parıltı */
    } else {
        disc_aa(b, x, y, 3.4, rgb3(95, 15, 10), 1);
    }
}

static void eq_draw(Dib *d, const Theme *th, RGB3 accent) {
    EqLayout L = eq_layout();
    Buf *b = &d->b;
    int on = g.s.eq_on;
    const double *gn = eq_gains();
    GdiFlush();
    fill_rect(b, 0, 0, L.w, L.h, px(rgb3(8, 8, 8)));
    rect_outline(b, 0, 0, L.w, L.h, px(WHITE), 1);
    fill_rect(b, 1, 1, L.w - 2, POP_DRAG_H - 2, px(rgb3(18, 18, 18)));
    /* düğmeler */
    RGB3 onc = on ? WHITE : rgb3(70, 70, 70);
    fill_rect(b, L.onoff.left, L.onoff.top, L.onoff.right - L.onoff.left, L.onoff.bottom - L.onoff.top,
              px(on ? cscale(onc, 0.35) : rgb3(30, 30, 30)));
    rect_outline(b, L.onoff.left, L.onoff.top, L.onoff.right - L.onoff.left, L.onoff.bottom - L.onoff.top, px(onc), 2);
    fill_rect(b, L.reset.left, L.reset.top, L.reset.right - L.reset.left, L.reset.bottom - L.reset.top, px(rgb3(30, 30, 30)));
    rect_outline(b, L.reset.left, L.reset.top, L.reset.right - L.reset.left, L.reset.bottom - L.reset.top, px(accent), 1);
    for (int i = 0; i < 3; i++) {
        RECT C = L.curve[i];
        int sel = i == g.s.eq_curve;
        fill_rect(b, C.left, C.top, C.right - C.left, C.bottom - C.top, px(sel ? cscale(accent, 0.35) : rgb3(30, 30, 30)));
        rect_outline(b, C.left, C.top, C.right - C.left, C.bottom - C.top, px(sel ? accent : rgb3(70, 70, 70)), sel ? 2 : 1);
    }

    /* dB ölçek çizgileri */
    int xa = L.x0 - 8, xb = L.x0 + L.n * EQ_COL;
    for (int db = -12; db <= 12; db += 6) {
        int y = eq_gain_y(&L, db);
        fill_rect(b, xa, y, xb - xa, 1, px(db == 0 ? rgb3(80, 80, 80) : rgb3(36, 36, 36)));
    }
    /* sürgüler */
    RGB3 bar = on ? accent : rgb3(110, 110, 110);
    int y0 = eq_gain_y(&L, 0);
    for (int i = 0; i < L.n; i++) {
        int cx = L.x0 + i * EQ_COL + EQ_COL / 2;
        fill_rect(b, cx - 1, L.track_y, 3, EQ_TRACK_H, px(rgb3(40, 40, 40)));
        int y = eq_gain_y(&L, gn[i]);
        int top = y < y0 ? y : y0, hh = abs(y - y0);
        if (hh) fill_rect(b, cx - 3, top, 7, hh, px(cscale(bar, 0.55)));
    }
    /* aradaki frekansların eğrisi + analizör bantlarının bu eğrideki yerleri */
    {
        RGB3 cc = on ? cmix(accent, WHITE, 0.4) : rgb3(140, 140, 140);
        double xc0 = L.x0 + EQ_COL / 2.0;
        int prev = -1;
        for (int xx = xa; xx < xb + 8; xx++) {
            double f = eq_band_freq((xx - xc0) / EQ_COL);
            if (f < 20 || f > 20000) continue;
            int yy = eq_gain_y(&L, eq_curve_at(f));
            int a = prev < 0 ? yy : prev, lo = a < yy ? a : yy, hi = a < yy ? yy : a;
            fill_rect(b, xx, lo, 1, hi - lo + 1, px(cc));
            prev = yy;
        }
        const Spectrum *sp = g.sp[0];
        for (int i = 0; sp && i < sp->n; i++) {
            double f = sp->centers[i];
            if (f > 20000) continue;
            int xx = (int)(xc0 + eq_band_pos(f) * EQ_COL + 0.5);
            int yy = eq_gain_y(&L, eq_curve_at(f));
            fill_rect(b, xx - 2, yy - 2, 5, 5, px(WHITE));
        }
    }
    /* make-up fader + clipping ışığı */
    {
        int sep = L.x0 + L.n * EQ_COL + 17;
        fill_rect(b, sep, L.track_y - 20, 1, EQ_TRACK_H + 40, px(rgb3(60, 60, 60)));
        int cx = L.mk_x;
        fill_rect(b, cx - 1, L.track_y, 3, EQ_TRACK_H, px(rgb3(40, 40, 40)));
        int y = eq_gain_y(&L, g.s.eq_makeup);
        int top = y < y0 ? y : y0, hh = abs(y - y0);
        RGB3 mc = on ? WHITE : rgb3(110, 110, 110);
        if (hh) fill_rect(b, cx - 3, top, 7, hh, px(cscale(mc, 0.5)));
        eq_knob(b, cx, y, on, g.eq_drag == EQ_DRAG_MK);
        for (int i = 0; i < L.n; i++) /* bant knobları eğrinin üstünde kalsın */
            eq_knob(b, L.x0 + i * EQ_COL + EQ_COL / 2, eq_gain_y(&L, gn[i]), on, i == g.eq_drag - 1);
        int clip = now_s() < g.clip_until;
        RECT Ld = L.led;
        int lw = Ld.right - Ld.left;
        if (clip) fill_rect(b, Ld.left - 4, Ld.top - 4, lw + 8, lw + 8, px(rgb3(90, 0, 0))); /* hale */
        fill_rect(b, Ld.left, Ld.top, lw, lw, px(clip ? rgb3(255, 40, 30) : rgb3(55, 8, 8)));
        rect_outline(b, Ld.left, Ld.top, lw, lw, px(clip ? rgb3(255, 170, 160) : rgb3(110, 40, 40)), 1);
        RECT A = L.autog;
        int ag = g.s.eq_autogain;
        fill_rect(b, A.left, A.top, A.right - A.left, A.bottom - A.top, px(ag ? cscale(accent, 0.35) : rgb3(30, 30, 30)));
        rect_outline(b, A.left, A.top, A.right - A.left, A.bottom - A.top, px(ag ? accent : rgb3(70, 70, 70)), ag ? 2 : 1);
    }
    /* presetler: KAYDET + yuvalar (içlerinde eğrinin küçük resmi) */
    {
        RECT S = L.psave;
        int sm = g.eqp_save_mode;
        fill_rect(b, S.left, S.top, S.right - S.left, S.bottom - S.top, px(sm ? rgb3(110, 20, 15) : rgb3(30, 30, 30)));
        rect_outline(b, S.left, S.top, S.right - S.left, S.bottom - S.top, px(sm ? rgb3(255, 70, 50) : accent), sm ? 2 : 1);
        for (int i = 0; i < EQP_N; i++) {
            RECT P = L.preset[i];
            int pw = P.right - P.left, ph = P.bottom - P.top;
            int cur = g.eqp_cur == i + 1, ed = g.eqp_edit == i + 1;
            fill_rect(b, P.left, P.top, pw, ph, px(g.s.eqp_used[i] ? rgb3(22, 22, 22) : rgb3(14, 14, 14)));
            RGB3 bc = ed ? WHITE : cur ? accent : sm ? rgb3(160, 50, 40) : rgb3(60, 60, 60);
            rect_outline(b, P.left, P.top, pw, ph, px(bc), cur || ed ? 2 : 1);
            if (!g.s.eqp_used[i]) continue;
            /* küçük eğri: alt yarıda, ±12 dB */
            int cy0 = P.top + ph - 13, amp = 9, prev = -1;
            fill_rect(b, P.left + 4, cy0, pw - 8, 1, px(rgb3(45, 45, 45)));
            for (int x = 0; x < pw - 8; x++) {
                double f = eq_band_freq((double)x / (pw - 9) * (EQ_N - 1));
                int yy = cy0 - (int)(eq_curve_gn(g.s.eqp[i], f) / EQ_MAX * amp + (eq_curve_gn(g.s.eqp[i], f) > 0 ? 0.5 : -0.5));
                int a0 = prev < 0 ? yy : prev, lo = a0 < yy ? a0 : yy, hi = a0 < yy ? yy : a0;
                fill_rect(b, P.left + 4 + x, lo, 1, hi - lo + 1, px(cur ? cmix(accent, WHITE, 0.3) : rgb3(170, 170, 170)));
                prev = yy;
            }
        }
    }
    GdiFlush();
    /* yazılar */
    HDC dc = d->dc;
    wchar_t t[200];
    _snwprintf(t, 200, TR(L"EKOLAYZER  -  %d BANT"), L.n);
    t[199] = 0;
    draw_text(dc, g_pick_font, EQ_PAD, 12, t, accent);
    const wchar_t *ot = on ? TR(L"EQ AÇIK") : TR(L"EQ KAPALI");
    SIZE ts = text_size(g_pick_font, ot);
    draw_text(dc, g_pick_font, (L.onoff.left + L.onoff.right - ts.cx) / 2, (L.onoff.top + L.onoff.bottom - ts.cy) / 2, ot,
              on ? WHITE : rgb3(150, 150, 150));
    ts = text_size(g_pick_small, TR(L"EĞRİ"));
    draw_text(dc, g_pick_small, L.curve[0].left - 8 - ts.cx, (L.curve[0].top + L.curve[0].bottom - ts.cy) / 2, TR(L"EĞRİ"),
              rgb3(140, 140, 140));
    for (int i = 0; i < 3; i++) {
        RECT C = L.curve[i];
        ts = text_size(g_pick_small, TR(EQ_CURVE_NAMES[i]));
        draw_text(dc, g_pick_small, (C.left + C.right - ts.cx) / 2, (C.top + C.bottom - ts.cy) / 2, TR(EQ_CURVE_NAMES[i]),
                  i == g.s.eq_curve ? WHITE : rgb3(150, 150, 150));
    }
    ts = text_size(g_pick_small, TR(L"SIFIRLA"));
    draw_text(dc, g_pick_small, (L.reset.left + L.reset.right - ts.cx) / 2, (L.reset.top + L.reset.bottom - ts.cy) / 2,
              TR(L"SIFIRLA"), rgb3(200, 200, 200));
    int sl = line_h(g_pick_small);
    for (int db = -12; db <= 12; db += 6) {
        _snwprintf(t, 16, L"%+d", db);
        if (!db) wcscpy(t, L"0 dB");
        ts = text_size(g_pick_small, t);
        draw_text(dc, g_pick_small, xa - 6 - ts.cx, eq_gain_y(&L, db) - sl / 2, t, rgb3(120, 120, 120));
    }
    for (int i = 0; i < L.n; i++) {
        int cx = L.x0 + i * EQ_COL + EQ_COL / 2;
        _snwprintf(t, 16, gn[i] == 0 ? L"0" : L"%+.1f", gn[i]);
        ts = text_size(g_pick_small, t);
        draw_text(dc, g_pick_small, cx - ts.cx / 2, L.track_y - sl - 8, t, gn[i] == 0 ? rgb3(110, 110, 110) : rgb3(220, 220, 220));
        ts = text_size(g_pick_small, EQ_LABELS[i]);
        draw_text(dc, g_pick_small, cx - ts.cx / 2, L.label_y, EQ_LABELS[i], rgb3(160, 160, 160));
    }
    {
        _snwprintf(t, 16, g.s.eq_makeup == 0 ? L"0" : L"%+.1f", g.s.eq_makeup);
        ts = text_size(g_pick_small, t);
        draw_text(dc, g_pick_small, L.mk_x - ts.cx / 2, L.track_y - sl - 8, t, rgb3(220, 220, 220));
        ts = text_size(g_pick_small, L"MAKE-UP");
        draw_text(dc, g_pick_small, L.mk_x - ts.cx / 2, L.label_y, L"MAKE-UP", rgb3(200, 200, 200));
        int lc = (L.led.left + L.led.right) / 2;
        ts = text_size(g_pick_small, L"CLIP");
        draw_text(dc, g_pick_small, lc - ts.cx / 2, L.led.bottom + 6, L"CLIP",
                  now_s() < g.clip_until ? rgb3(255, 90, 80) : rgb3(150, 150, 150));
        if (g.in_peak > 1e-6f) _snwprintf(t, 16, L"%+.1f", g.eq_out_db);
        else wcscpy(t, L"-inf");
        ts = text_size(g_pick_small, t);
        draw_text(dc, g_pick_small, lc - ts.cx / 2, L.led.bottom + 6 + sl, t, g.eq_out_db > 0 ? rgb3(255, 90, 80) : rgb3(130, 130, 130));
        ts = text_size(g_pick_small, L"dBFS");
        draw_text(dc, g_pick_small, lc - ts.cx / 2, L.led.bottom + 6 + 2 * sl, L"dBFS", rgb3(110, 110, 110));
        RECT A = L.autog;
        ts = text_size(g_pick_small, TR(L"OTO KISMA"));
        draw_text(dc, g_pick_small, (A.left + A.right - ts.cx) / 2, (A.top + A.bottom - ts.cy) / 2, TR(L"OTO KISMA"),
                  g.s.eq_autogain ? WHITE : rgb3(150, 150, 150));
    }
    {
        RECT S = L.psave;
        const wchar_t *st = g.eqp_save_mode ? TR(L"YUVA SEÇ") : TR(L"KAYDET");
        ts = text_size(g_pick_small, st);
        draw_text(dc, g_pick_small, (S.left + S.right - ts.cx) / 2, (S.top + S.bottom - ts.cy) / 2, st,
                  g.eqp_save_mode ? WHITE : rgb3(210, 210, 210));
        for (int i = 0; i < EQP_N; i++) {
            RECT P = L.preset[i];
            wchar_t nm[EQP_NAME + 4];
            RGB3 tc = rgb3(200, 200, 200);
            if (g.eqp_edit == i + 1) {
                _snwprintf(nm, EQP_NAME + 4, L"%ls%ls", g.eqp_buf, fmod(now_s(), 1.0) < 0.5 ? L"_" : L" ");
                tc = WHITE;
            } else if (g.s.eqp_used[i]) {
                if (g.s.eqp_name[i][0]) wcsncpy(nm, g.s.eqp_name[i], EQP_NAME);
                else _snwprintf(nm, EQP_NAME, TR(L"PRESET %d"), i + 1);
            } else {
                _snwprintf(nm, EQP_NAME, TR(L"%d  BOŞ"), i + 1);
                tc = rgb3(85, 85, 85);
            }
            nm[EQP_NAME + 3] = 0;
            /* sığmazsa kırp */
            int maxw = P.right - P.left - 8;
            while (wcslen(nm) > 1 && text_size(g_pick_small, nm).cx > maxw) nm[wcslen(nm) - 1] = 0;
            draw_text(dc, g_pick_small, P.left + 5, P.top + 3, nm, tc);
        }
    }
    if (!g_eq_status[0]) eq_write(); /* durum mesajını doldurur */
    const wchar_t *diag_warn = NULL;
#ifdef _WIN32
    { /* ses çalarken EQ gerçekten ses yolunda mı? (DLL'in durum dosyası, saniyede bir bakılır) */
        static double t_chk, t_bad;
        static int diag = 3;
        double t = now_s();
        if (t - t_chk >= 1.0) {
            t_chk = t;
            diag = (!g.s.route_on && g_eq_state == 1 && g.s.eq_on && g_xv_id[0] && !wcsstr(g_eq_status, L"yeniden başlat")) ? rqeq_diag(g_xv_id) : 3;
            if (diag == 3 || !g.signal) t_bad = 0;
            else if (t_bad == 0) t_bad = t;
        }
        if (t_bad > 0 && t - t_bad >= 3.0)
            diag_warn = diag == 2 ? L"UYARI: EQ yüklü ama bu cihazın sesi ondan geçmiyor"
                                  : L"UYARI: EQ bu cihazın ses yoluna girmedi (Windows eklentiyi yüklemedi)";
    }
#endif
    int okc = g_eq_found == 1 && g_eq_state == 1 && g_eq_newdev == 0 && !wcsstr(g_eq_status, L"YAZILAMADI") && !wcsstr(g_eq_status, L"BULUNAMADI") &&
              !wcsstr(g_eq_status, L"BAŞARISIZ") && !wcsstr(g_eq_status, L"İPTAL") && !wcsstr(g_eq_status, L"TAKILAMADI") &&
              !wcsstr(g_eq_status, L"YENİDEN BAŞLAT") && !wcsstr(g_eq_status, L"yeniden başlat") && !wcsstr(g_eq_status, L"KALDIRILDI");
#ifdef _WIN32
    if (g.s.route_on) okc = wcsstr(g_eq_status, L"SANAL KABLO: EQ") != NULL && g_rt.state == 1;
    if (!IsRectEmpty(&L.rt_on)) { /* sanal kablo düğmeleri */
        RECT R = L.rt_on;
        int ro = g.s.route_on;
        GdiFlush();
        fill_rect(b, R.left, R.top, R.right - R.left, R.bottom - R.top, px(ro ? cscale(accent, 0.35) : rgb3(30, 30, 30)));
        rect_outline(b, R.left, R.top, R.right - R.left, R.bottom - R.top, px(ro ? accent : rgb3(90, 90, 90)), ro ? 2 : 1);
        const wchar_t *lb = TR(ro ? L"SANAL KABLO: AÇIK" : L"SANAL KABLO: KAPALI");
        SIZE ls = text_size(g_pick_small, lb);
        draw_text(dc, g_pick_small, (R.left + R.right - ls.cx) / 2, (R.top + R.bottom - ls.cy) / 2, lb, ro ? WHITE : rgb3(170, 170, 170));
        if (!IsRectEmpty(&L.rt_out)) {
            static double t_nm;
            static wchar_t nm[128];
            if (now_s() - t_nm > 1.0) { t_nm = now_s(); rt_out_name(g.s.route_out, nm, 128); }
            RECT O = L.rt_out;
            GdiFlush();
            fill_rect(b, O.left, O.top, O.right - O.left, O.bottom - O.top, px(rgb3(30, 30, 30)));
            rect_outline(b, O.left, O.top, O.right - O.left, O.bottom - O.top, px(rgb3(90, 90, 90)), 1);
            wchar_t txt[200];
            _snwprintf(txt, 199, L"%ls %ls", TR(L"ÇIKIŞ:"), nm[0] ? nm : TR(L"(cihaz yok)"));
            txt[199] = 0;
            int maxw = O.right - O.left - 12;
            while (wcslen(txt) > 1 && text_size(g_pick_small, txt).cx > maxw) txt[wcslen(txt) - 1] = 0;
            SIZE os = text_size(g_pick_small, txt);
            draw_text(dc, g_pick_small, O.left + 6, (O.top + O.bottom - os.cy) / 2, txt, rgb3(210, 210, 210));
        }
    }
#endif
    if (diag_warn) draw_text(dc, g_pick_font, EQ_PAD, L.status_y, TR(diag_warn), rgb3(240, 110, 60));
    else draw_text(dc, g_pick_font, EQ_PAD, L.status_y, TRS(g_eq_status), okc ? rgb3(120, 220, 140) : rgb3(240, 170, 60));
    if (!IsRectEmpty(&L.apo_dl)) { /* RQ EQ: KUR / GÜNCELLE / YENİ CİHAZA KUR / KALDIR */
        RECT D = L.apo_dl;
        const wchar_t *btn = eq_btn_label();
        int quiet = g_eq_state == 1 && g_eq_newdev == 0; /* KALDIR: göze batmasın */
        GdiFlush();
        fill_rect(b, D.left, D.top, D.right - D.left, D.bottom - D.top, px(quiet ? rgb3(30, 30, 30) : rgb3(70, 45, 10)));
        rect_outline(b, D.left, D.top, D.right - D.left, D.bottom - D.top, px(quiet ? rgb3(90, 90, 90) : rgb3(240, 170, 60)), quiet ? 1 : 2);
        SIZE ds = text_size(g_pick_small, TR(btn));
        draw_text(dc, g_pick_small, (D.left + D.right - ds.cx) / 2, (D.top + D.bottom - ds.cy) / 2, TR(btn),
                  quiet ? rgb3(150, 150, 150) : WHITE);
        if (g_eq_state == 0)
            draw_text(dc, g_pick_small, EQ_PAD, L.tip_y, TR(APO_TIP), rgb3(200, 160, 90));
    }
    for (int i = 0; i < N_EQ_HINTS; i++)
        draw_text(dc, g_pick_small, EQ_PAD, L.hints_y + i * sl, TR(EQ_HINTS[i]), rgb3(140, 140, 140));
    GdiFlush();
}

static int eq_preset_at(const EqLayout *L, POINT p) {
    for (int i = 0; i < EQP_N; i++)
        if (PtInRect(&L->preset[i], p)) return i;
    return -1;
}

static void eq_preset_rename(int i) {
    g.eqp_edit = i + 1;
    wcsncpy(g.eqp_buf, g.s.eqp_name[i], EQP_NAME);
    g.eqp_buf[EQP_NAME - 1] = 0;
}

/* şu anki 12 bant + make-up'ı yuvaya kaydet, sonra ad yazdır */
static void eq_preset_save(int i) {
    memcpy(g.s.eqp[i], g.s.eq12, sizeof g.s.eq12);
    g.s.eqp[i][12] = g.s.eq_makeup;
    if (!g.s.eqp_used[i]) g.s.eqp_name[i][0] = 0;
    g.s.eqp_used[i] = 1;
    g.eqp_save_mode = 0;
    g.eqp_cur = i + 1;
    eq_preset_rename(i);
    osd(TR(L"PRESET %d KAYDEDILDI  -  AD YAZIP ENTER"), i + 1);
}

static void eq_preset_load(int i) {
    memcpy(g.s.eq12, g.s.eqp[i], sizeof g.s.eq12);
    g.s.eq_makeup = g.s.eqp[i][12];
    g.eqp_cur = i + 1;
    g.eqp_edit = 0;
    osd(TR(L"PRESET: %ls"), g.s.eqp_name[i][0] ? g.s.eqp_name[i] : TR(L"(ADSIZ)"));
}

/* ad yazma: 1 = tuş tüketildi */
static int eq_preset_edit_key(int vk) {
    if (!g.eqp_edit) return 0;
    int i = g.eqp_edit - 1;
    if (vk == VK_RETURN) {
        wcsncpy(g.s.eqp_name[i], g.eqp_buf, EQP_NAME);
        g.s.eqp_name[i][EQP_NAME - 1] = 0;
        g.eqp_edit = 0;
    } else if (vk == VK_ESCAPE) {
        g.eqp_edit = 0;
    } else if (vk == VK_BACK) {
        size_t n = wcslen(g.eqp_buf);
        if (n) g.eqp_buf[n - 1] = 0;
    }
    return 1; /* yazarken kısayollar çalışmasın */
}

static int eq_preset_edit_char(wchar_t ch) {
    if (!g.eqp_edit) return 0;
    size_t n = wcslen(g.eqp_buf);
    if (ch >= 32 && ch != 127 && n < EQP_NAME - 1) {
        g.eqp_buf[n] = (wchar_t)towupper(ch);
        g.eqp_buf[n + 1] = 0;
    }
    return 1;
}

/* popup penceresinden fare olayları; 1 = bir şey değişti */
static int eq_mouse_event(UINT msg, int x, int y, WPARAM wp) {
    if (!g.eq_open) return 0;
    EqLayout L = eq_layout();
    POINT p = {x, y};
    double *gn = eq_gains();
    int col = x >= L.x0 ? (x - L.x0) / EQ_COL : -1;
    int in_cols = col >= 0 && col < L.n && y >= L.track_y - 30 && y <= L.label_y + 20;
    int in_mk = abs(x - L.mk_x) <= EQ_COL / 2 && y >= L.track_y - 30 && y <= L.label_y + 20;
    int changed = 0;
    if (msg == WM_LBUTTONDOWN) {
        if (PtInRect(&L.apo_dl, p)) {
#ifdef _WIN32
            eq_install_click();
#endif
#ifdef _WIN32
        } else if (PtInRect(&L.rt_on, p)) {
            eq_route_click();
        } else if (PtInRect(&L.rt_out, p)) {
            eq_route_out_click();
#endif
        } else if (PtInRect(&L.onoff, p)) {
            g.s.eq_on = !g.s.eq_on;
            changed = 1;
        } else if (PtInRect(&L.reset, p)) {
            for (int i = 0; i < EQ_N; i++) gn[i] = 0;
            g.s.eq_makeup = 0;
            changed = 1;
        } else if (PtInRect(&L.led, p)) {
            g.clip_until = 0; /* ışığı söndür */
        } else if (PtInRect(&L.autog, p)) {
            g.s.eq_autogain = !g.s.eq_autogain;
            changed = 1;
        } else if (PtInRect(&L.psave, p)) {
            g.eqp_save_mode = !g.eqp_save_mode;
            g.eqp_edit = 0;
        } else if (eq_preset_at(&L, p) >= 0) {
            int i = eq_preset_at(&L, p);
            double t = now_s();
            int dbl = g.eqp_click_i == i + 1 && t - g.eqp_click_t < 0.4;
            g.eqp_click_i = i + 1;
            g.eqp_click_t = t;
            if (g.eqp_save_mode || (wp & MK_SHIFT)) {
                eq_preset_save(i);
            } else if (dbl && g.s.eqp_used[i]) {
                eq_preset_rename(i);
            } else if (g.s.eqp_used[i]) {
                eq_preset_load(i);
                changed = 1;
            }
        } else if (in_mk) {
            g.eq_drag = EQ_DRAG_MK;
            SetCapture(g_eqw.hwnd);
            msg = WM_MOUSEMOVE;
            wp |= MK_LBUTTON;
        } else if (PtInRect(&L.curve[0], p) || PtInRect(&L.curve[1], p) || PtInRect(&L.curve[2], p)) {
            g.s.eq_curve = PtInRect(&L.curve[0], p) ? 0 : PtInRect(&L.curve[1], p) ? 1 : 2;
        } else if (in_cols) {
            g.eq_drag = col + 1;
            memcpy(g_eq_base, gn, sizeof g_eq_base);
            SetCapture(g_eqw.hwnd);
            msg = WM_MOUSEMOVE; /* basılan yere hemen ayarla */
            wp |= MK_LBUTTON;
        }
    }
    if (msg == WM_MOUSEMOVE && g.eq_drag && (wp & MK_LBUTTON)) {
        double v = EQ_MAX - (double)(y - L.track_y) / (EQ_TRACK_H - 1) * 2 * EQ_MAX;
        v = round(clampd(v, -EQ_MAX, EQ_MAX) * 2) / 2; /* 0.5 dB adım */
        if (fabs(v) < 0.26) v = 0;
        if (g.eq_drag == EQ_DRAG_MK) {
            if (g.s.eq_makeup != v) { g.s.eq_makeup = v; changed = 1; }
            if (changed) eq_schedule();
            return changed;
        }
        /* tutulan bant v'ye gider; komşular aynı farkı çan eğrisi (Gauss, oktav
           cinsinden uzaklık) ağırlığıyla alır */
        int k = g.eq_drag - 1;
        double delta = v - g_eq_base[k], sg = EQ_CURVE_SIGMA[g.s.eq_curve];
        const double *fc = EQ_FREQ;
        for (int j = 0; j < L.n; j++) {
            double nv;
            if (j == k) {
                nv = v;
            } else {
                double oct = log2(fc[j] / fc[k]);
                double wgt = exp(-oct * oct / (2 * sg * sg));
                nv = wgt < 0.02 ? g_eq_base[j] : g_eq_base[j] + delta * wgt;
                nv = round(clampd(nv, -EQ_MAX, EQ_MAX) * 10) / 10;
            }
            if (gn[j] != nv) { gn[j] = nv; changed = 1; }
        }
    } else if (msg == WM_LBUTTONUP || (msg == WM_MOUSEMOVE && g.eq_drag)) {
        if (g.eq_drag) ReleaseCapture();
        g.eq_drag = 0;
    } else if (msg == WM_RBUTTONDOWN && eq_preset_at(&L, p) >= 0) {
        int i = eq_preset_at(&L, p); /* sağ tık: yuvayı sil */
        if (g.s.eqp_used[i]) {
            g.s.eqp_used[i] = 0;
            g.s.eqp_name[i][0] = 0;
            if (g.eqp_cur == i + 1) g.eqp_cur = 0;
            if (g.eqp_edit == i + 1) g.eqp_edit = 0;
            osd(TR(L"PRESET %d SILINDI"), i + 1);
        }
    } else if (msg == WM_RBUTTONDOWN && in_mk) {
        g.s.eq_makeup = 0;
        changed = 1;
    } else if (msg == WM_MOUSEWHEEL && in_mk) {
        g.s.eq_makeup = clampd(g.s.eq_makeup + (GET_WHEEL_DELTA_WPARAM(wp) > 0 ? 0.5 : -0.5), -EQ_MAX, EQ_MAX);
        changed = 1;
    } else if (msg == WM_RBUTTONDOWN && in_cols) {
        gn[col] = 0;
        changed = 1;
    } else if (msg == WM_MOUSEWHEEL && in_cols) {
        int dz = GET_WHEEL_DELTA_WPARAM(wp);
        gn[col] = clampd(gn[col] + (dz > 0 ? 0.5 : -0.5), -EQ_MAX, EQ_MAX);
        changed = 1;
    }
    if (changed) eq_schedule();
    return changed;
}

static void set_eq(int on) {
#ifndef _WIN32
    if (on && g_analyze_only) { /* analiz cihazı: ses geçmez, EQ'nun etkileyeceği bir çıkış yok */
        osd(L"%ls", TR(L"YALNIZ ANALIZ MODU: EQ YOK"));
        on = 0;
    }
#endif
    g.eq_open = on;
    g.eq_drag = 0;
    g.eqp_edit = 0;
    g.eqp_save_mode = 0;
    if (on) {
        if (g_pick.active) close_picker(); /* renk ekranıyla aynı anda açık olmaz */
        g_eq_found = -1; /* kurulum / yeni cihaz durumu değişmiş olabilir: yeniden bak */
        g_eq_status[0] = 0;
        int w, h;
        eq_size(&w, &h);
        popwin_show(&g_eqw, w, h);
    } else {
        popwin_hide(&g_eqw);
    }
}

static void request_quit(void) {
    if (g.quitting) return;
    g.quitting = 1;
#ifdef _WIN32
    media_stop();
#endif
    save_settings();
    eq_write_mode(1); /* çıkışta sistem sesi düz kalsın; açılışta ayar yeniden uygulanır */
#ifdef _WIN32
    rt_stop(1); /* sanal kablo: Windows çıkışını gerçek cihaza geri al */
#endif
    dock_unregister();
    DestroyWindow(g.hwnd);
}

/* ======================================================================
 * Y: kanal yerleşimi düzenleme (fareyle taşı / kenar-köşeden boyutlandır)
 * ====================================================================== */
#define ED_L 1
#define ED_R 2
#define ED_T 4
#define ED_B 8

/* elle yerleşim oranlarının referans alanı: pencerede tüm alan, tam ekranda pencere boyutlu alan */
static RECT lay_area(void) {
    RECT a = {0, 0, g.scr.b.w, g.scr.b.h};
    if (g.fullscreen) a = fs_viewport(g.scr.b.w, g.scr.b.h, NULL, NULL);
    return a;
}

static void lay_store(int c, RECT r) {
    RECT a = lay_area();
    double W = a.right - a.left, H = a.bottom - a.top;
    double *l = g.s.lay[c];
    l[0] = (r.left - a.left) / W;
    l[1] = (r.top - a.top) / H;
    l[2] = (r.right - r.left) / W;
    l[3] = (r.bottom - r.top) / H;
}

static RECT lay_px(int c) {
    const double *r = g.s.lay[c];
    RECT a = lay_area();
    int W = a.right - a.left, H = a.bottom - a.top;
    RECT o = {a.left + (int)(r[0] * W), a.top + (int)(r[1] * H), a.left + (int)((r[0] + r[2]) * W),
              a.top + (int)((r[1] + r[3]) * H)};
    return o;
}

/* hangi kanal ve hangi kenar? -1 = hiçbiri; edges 0 = taşı */
static int lay_hit(int x, int y, int *edges) {
    const int B = 10;
    for (int c = 1; c >= 0; c--) {
        RECT r = lay_px(c);
        if (x < r.left - B / 2 || x > r.right + B / 2 || y < r.top - B / 2 || y > r.bottom + B / 2) continue;
        int e = 0;
        if (x < r.left + B) e |= ED_L;
        else if (x > r.right - B) e |= ED_R;
        if (y < r.top + B) e |= ED_T;
        else if (y > r.bottom - B) e |= ED_B;
        *edges = e;
        return c;
    }
    return -1;
}

static void layout_edit_begin(void) {
    if (!g.s.stereo) {
        osd(TR(L"YERLESIM ICIN ONCE STEREO (M)"));
        return;
    }
    if (!g.s.stereo_custom) {
        /* otomatik yerleşimden başla */
        PanelSpec sp[2];
        double z;
        int W = g.scr.b.w, H = g.scr.b.h;
        compute_layout(W, H, sp, &z);
        for (int c = 0; c < 2; c++) lay_store(c, sp[c].vp);
        g.s.stereo_custom = 1;
    }
    g.edit_layout = 1;
    update_cursor();
}

static void layout_edit_end(void) {
    g.edit_layout = 0;
    g.ed_drag = 0;
    ReleaseCapture();
    update_cursor();
    osd(TR(L"YERLESIM KAYDEDILDI"));
}

static void layout_drag(int x, int y) {
    RECT a = lay_area();
    int dx = x - g.ed_start.x, dy = y - g.ed_start.y;
    RECT r = g.ed_rect0;
    const int MINW = 120, MINH = 80;
    if (!g.ed_edges) {
        OffsetRect(&r, dx, dy);
        int w = r.right - r.left, h = r.bottom - r.top;
        if (r.left < a.left) OffsetRect(&r, a.left - r.left, 0);
        if (r.top < a.top) OffsetRect(&r, 0, a.top - r.top);
        if (r.right > a.right) OffsetRect(&r, a.right - r.right, 0);
        if (r.bottom > a.bottom) OffsetRect(&r, 0, a.bottom - r.bottom);
        (void)w; (void)h;
    } else {
        if (g.ed_edges & ED_L) r.left = clampi(r.left + dx, a.left, r.right - MINW);
        if (g.ed_edges & ED_R) r.right = clampi(r.right + dx, r.left + MINW, a.right);
        if (g.ed_edges & ED_T) r.top = clampi(r.top + dy, a.top, r.bottom - MINH);
        if (g.ed_edges & ED_B) r.bottom = clampi(r.bottom + dy, r.top + MINH, a.bottom);
    }
    lay_store(g.ed_chan, r);
}

#ifdef _WIN32
static LPCWSTR edge_cursor(int e) {
    if ((e & (ED_L | ED_T)) == (ED_L | ED_T) || (e & (ED_R | ED_B)) == (ED_R | ED_B)) return (LPCWSTR)IDC_SIZENWSE;
    if ((e & (ED_R | ED_T)) == (ED_R | ED_T) || (e & (ED_L | ED_B)) == (ED_L | ED_B)) return (LPCWSTR)IDC_SIZENESW;
    if (e & (ED_L | ED_R)) return (LPCWSTR)IDC_SIZEWE;
    if (e & (ED_T | ED_B)) return (LPCWSTR)IDC_SIZENS;
    return (LPCWSTR)IDC_SIZEALL;
}
#else

#endif

static void draw_layout_editor(Dib *scr, const Theme *th) {
    RGB3 c = cmix(th->label, WHITE, 0.3);
    GdiFlush();
    for (int ch = 0; ch < 2; ch++) {
        RECT r = lay_px(ch);
        int w = r.right - r.left, h = r.bottom - r.top;
        RGB3 cc = (g.ed_drag && g.ed_chan == ch) ? WHITE : c;
        rect_outline(&scr->b, r.left, r.top, w, h, px(cc), 2);
        int hs = 9; /* köşe tutamakları */
        fill_rect(&scr->b, r.left, r.top, hs, hs, px(cc));
        fill_rect(&scr->b, r.right - hs, r.top, hs, hs, px(cc));
        fill_rect(&scr->b, r.left, r.bottom - hs, hs, hs, px(cc));
        fill_rect(&scr->b, r.right - hs, r.bottom - hs, hs, hs, px(cc));
    }
    for (int ch = 0; ch < 2; ch++) {
        RECT r = lay_px(ch);
        draw_text(scr->dc, g_osd_font, r.left + 14, r.top + 12, ch == 0 ? TR(L"L  SOL KANAL") : TR(L"R  SAĞ KANAL"), c);
    }
    const wchar_t *t = TR(L"YERLEŞİM: sürükle = taşı   kenar/köşe = boyut   Y / Enter = bitir   Del = otomatik");
    int tw = text_size(g_help_font, t).cx;
    draw_text(scr->dc, g_help_font, (scr->b.w - tw) / 2, scr->b.h - 30, t, c);
}

/* ======================================================================
 * Sürükleme: pencere ekranın altına / üstüne getirilince yapışır (genişlik = çalışma
 * alanı, alt kenar görev çubuğunun hemen üstü ya da üst kenar ekranın tepesi);
 * geri çekilince eski genişliğine döner
 * ====================================================================== */
#ifdef _WIN32
#define SNAP_PX 24
#define SNAP_RELEASE 60 /* yapışmış / yer ayrılmış pencere bu kadar çekilince kurtulur */
static void dock_unregister(void);

/* görünmez yeniden boyutlandırma kenarları (Win10/11 başlıklı pencere) */
static void frame_insets(int *dl, int *dr, int *db) {
    *dl = *dr = *db = 0;
    if (frameless()) return;
    typedef HRESULT(WINAPI * GetAttrFn)(HWND, DWORD, PVOID, DWORD);
    static GetAttrFn get_attr;
    static int tried;
    if (!tried) {
        tried = 1;
        HMODULE dwm = LoadLibraryW(L"dwmapi.dll");
        if (dwm) get_attr = (GetAttrFn)(void *)GetProcAddress(dwm, "DwmGetWindowAttribute");
    }
    RECT wr, ext;
    if (!get_attr || !GetWindowRect(g.hwnd, &wr) || FAILED(get_attr(g.hwnd, 9 /* EXTENDED_FRAME_BOUNDS */, &ext, sizeof ext)))
        return;
    *dl = ext.left - wr.left;
    *dr = wr.right - ext.right;
    *db = wr.bottom - ext.bottom;
    if (*dl < 0 || *dl > 32) *dl = 0;
    if (*dr < 0 || *dr > 32) *dr = 0;
    if (*db < 0 || *db > 32) *db = 0;
}

static void drag_begin(POINT cur) {
    RECT wr;
    GetWindowRect(g.hwnd, &wr);
    int w = wr.right - wr.left;
    if (!g.snapped && !g.docked) {
        /* önceki oturumdan / boyutlandırmadan kalan tam genişlik + kenara değme = yapışık say */
        MONITORINFO mi;
        mi.cbSize = sizeof mi;
        GetMonitorInfoW(MonitorFromWindow(g.hwnd, MONITOR_DEFAULTTONEAREST), &mi);
        RECT wa = mi.rcWork;
        int dl, dr, db;
        frame_insets(&dl, &dr, &db);
        if (wr.left + dl <= wa.left && wr.right - dr >= wa.right) {
            if (wr.bottom - db >= wa.bottom - 2) g.snapped = 1;
            else if (wr.top <= wa.top + 2) g.snapped = 2;
            if (g.snapped && (g.presnap_w <= 50 || g.presnap_w >= w)) g.presnap_w = (wa.right - wa.left) * 3 / 5;
        }
    }
    g.dr_w = g.snapped && g.presnap_w > 0 ? g.presnap_w : w; /* yapışıkken serbest genişlik */
    g.dr_h = wr.bottom - wr.top;
    g.dr_fx = w > 0 ? (double)(cur.x - wr.left) / w : 0.5;
    g.dr_offy = cur.y - wr.top;
    g.dr_cur0 = cur;
}

/* imleç konumuna göre pencerenin olması gereken dikdörtgeni */
static RECT drag_rect(POINT cur) {
    RECT r;
    if (g.docked) { /* D ile yer ayrılmış: yeterince çekilince ayrılmış alan bırakılır */
        if (abs(cur.y - g.dr_cur0.y) < SNAP_RELEASE) {
            GetWindowRect(g.hwnd, &r);
            return r;
        }
        dock_unregister(); /* g.s.dock açık kalır: kenara geri bırakılınca yeniden yer ayrılır */
        g.docked = 0;
        MONITORINFO mi;
        mi.cbSize = sizeof mi;
        GetMonitorInfoW(MonitorFromPoint(cur, MONITOR_DEFAULTTONEAREST), &mi);
        int mw = mi.rcWork.right - mi.rcWork.left, pw = g.predock.right - g.predock.left;
        g.dr_w = pw > 50 && pw < mw ? pw : mw * 3 / 5;
        g.snapped = 0;
        osd(TR(L"KENARA BIRAKINCA YINE YER AYRILIR"));
    }
    int w = g.dr_w, h = g.dr_h;
    r.left = cur.x - (int)(g.dr_fx * w);
    r.top = cur.y - g.dr_offy;
    r.right = r.left + w;
    r.bottom = r.top + h;
    MONITORINFO mi;
    mi.cbSize = sizeof mi;
    GetMonitorInfoW(MonitorFromPoint(cur, MONITOR_DEFAULTTONEAREST), &mi);
    RECT wa = mi.rcWork;
    int dl, dr, db;
    frame_insets(&dl, &dr, &db);
    /* yapışmışken kurtulmak için daha uzun çekmek gerekir (titremesin) */
    int near_b = g.snapped == 1 ? SNAP_RELEASE : SNAP_PX, near_t = g.snapped == 2 ? SNAP_RELEASE : SNAP_PX;
    if (r.bottom - db >= wa.bottom - near_b) {
        if (!g.snapped) g.presnap_w = w;
        g.snapped = 1;
        r.left = wa.left - dl;
        r.right = wa.right + dr;
        r.bottom = wa.bottom + db;
        r.top = r.bottom - h;
    } else if (r.top <= wa.top + near_t) { /* üste yapışma: üst kenar çalışma alanının en üstü */
        if (!g.snapped) g.presnap_w = w;
        g.snapped = 2;
        r.left = wa.left - dl;
        r.right = wa.right + dr;
        r.top = wa.top;
        r.bottom = r.top + h;
    } else {
        g.snapped = 0;
    }
    return r;
}

/* ======================================================================
 * D: masaüstünde analizöre yer ayır (AppBar). Analizör ekranın üstüne ya da
 * altına tam genişlikte yerleşir ve Windows çalışma alanını daraltır: diğer
 * programlar büyütüldüğünde (maximize) analizörün kenarına kadar uzanır.
 * Kenar, pencerenin konumuna göre seçilir (üst yarı = üst, alt yarı = alt).
 * ====================================================================== */
#define WM_APPBAR_CB (WM_APP + 1)
#define WM_APP_MAXFIX (WM_APP + 9)
static int g_ab_reg;

static void dock_pos(void) {
    if (!g_ab_reg) return;
    RECT wr;
    GetWindowRect(g.hwnd, &wr);
    int dl, dr, db;
    frame_insets(&dl, &dr, &db);
    int h = (wr.bottom - db) - wr.top; /* görünen yükseklik */
    MONITORINFO mi;
    mi.cbSize = sizeof mi;
    GetMonitorInfoW(MonitorFromWindow(g.hwnd, MONITOR_DEFAULTTONEAREST), &mi);
    APPBARDATA ab;
    memset(&ab, 0, sizeof ab);
    ab.cbSize = sizeof ab;
    ab.hWnd = g.hwnd;
    ab.uEdge = g.dock_edge;
    ab.rc = mi.rcMonitor;
    if (g.dock_edge == ABE_TOP) ab.rc.bottom = ab.rc.top + h;
    else ab.rc.top = ab.rc.bottom - h;
    SHAppBarMessage(ABM_QUERYPOS, &ab); /* görev çubuğu vb. ile çakışmayı Windows düzeltir */
    if (g.dock_edge == ABE_TOP) ab.rc.bottom = ab.rc.top + h;
    else ab.rc.top = ab.rc.bottom - h;
    SHAppBarMessage(ABM_SETPOS, &ab);
    g.snapped = 0;
    SetWindowPos(g.hwnd, NULL, ab.rc.left - dl, ab.rc.top, (ab.rc.right - ab.rc.left) + dl + dr,
                 (ab.rc.bottom - ab.rc.top) + db, SWP_NOZORDER | SWP_NOACTIVATE);
}

static void dock_register(void) {
    if (g_ab_reg) return;
    APPBARDATA ab;
    memset(&ab, 0, sizeof ab);
    ab.cbSize = sizeof ab;
    ab.hWnd = g.hwnd;
    ab.uCallbackMessage = WM_APPBAR_CB;
    g_ab_reg = SHAppBarMessage(ABM_NEW, &ab) != 0;
    dock_pos();
}

static void dock_unregister(void) {
    if (!g_ab_reg) return;
    APPBARDATA ab;
    memset(&ab, 0, sizeof ab);
    ab.cbSize = sizeof ab;
    ab.hWnd = g.hwnd;
    SHAppBarMessage(ABM_REMOVE, &ab);
    g_ab_reg = 0;
}

/* edge: ABE_TOP / ABE_BOTTOM, -1 = pencerenin konumuna göre */
static void dock_on(int edge) {
    RECT wr;
    GetWindowRect(g.hwnd, &wr);
    MONITORINFO mi;
    mi.cbSize = sizeof mi;
    GetMonitorInfoW(MonitorFromWindow(g.hwnd, MONITOR_DEFAULTTONEAREST), &mi);
    int mw = mi.rcWork.right - mi.rcWork.left;
    if (wr.right - wr.left < mw) {
        g.predock = wr;
    } else if (g.presnap_w > 50 && g.presnap_w < mw) { /* yapışıkken: yapışma öncesi genişlik */
        g.predock = wr;
        g.predock.left = mi.rcWork.left + (mw - g.presnap_w) / 2;
        g.predock.right = g.predock.left + g.presnap_w;
    }
    g.dock_edge = edge >= 0 ? edge
                            : (wr.top + wr.bottom) / 2 < (mi.rcMonitor.top + mi.rcMonitor.bottom) / 2 ? ABE_TOP : ABE_BOTTOM;
    g.docked = 1;
    g.s.dock = 1;
    dock_register();
}

static void dock_off(void) {
    dock_unregister();
    g.docked = 0;
    g.s.dock = 0;
    /* pencere olduğu yerde ve boyutta kalır (eskiden yer ayırma öncesine dönüyordu);
       kenara yapışık sayılır: sürükleyip ayırınca yer ayırma öncesi genişliğe döner */
    MONITORINFO mi0;
    mi0.cbSize = sizeof mi0;
    GetMonitorInfoW(MonitorFromWindow(g.hwnd, MONITOR_DEFAULTTONEAREST), &mi0);
    int pw = g.predock.right - g.predock.left;
    if (pw > 50 && pw < mi0.rcWork.right - mi0.rcWork.left) g.presnap_w = pw;
    g.snapped = g.dock_edge == ABE_TOP ? 2 : 1;
}

/* sürükleme bitti: yer ayırma modu açıksa ve kenara yapıştırıldıysa yeniden yer ayır */
static void drag_end(void) {
    if (g.s.dock && !g.docked && g.snapped && !g.fullscreen) {
        dock_on(g.snapped == 2 ? ABE_TOP : ABE_BOTTOM);
        if (g_ab_reg) osd(g.dock_edge == ABE_TOP ? TR(L"EKRANIN USTUNDE YER AYRILDI") : TR(L"EKRANIN ALTINDA YER AYRILDI"));
    }
}

static void dock_toggle(void) {
    if (g.docked || g.s.dock) { /* serbest bırakılmış ama mod açıksa da kapat */
        if (g.docked) dock_off();
        g.s.dock = 0;
        osd(TR(L"YER AYIRMA KAPALI"));
    } else {
        dock_on(-1);
        osd(g_ab_reg ? (g.dock_edge == ABE_TOP ? TR(L"EKRANIN USTUNDE YER AYRILDI") : TR(L"EKRANIN ALTINDA YER AYRILDI"))
                     : TR(L"YER AYRILAMADI"));
        if (!g_ab_reg) { g.docked = 0; g.s.dock = 0; }
    }
}
#else
/* Pi: pencere yok, yer ayırma yok */
static void dock_pos(void) {}
static void dock_register(void) {}
static void dock_unregister(void) {}
static void dock_toggle(void) {}
#endif

/* ======================================================================
 * Ctrl+Z: ayar değişikliklerini geri al (5 adım).
 * Her karede ayarlar son kaydedilen durumla karşılaştırılır; değişiklik
 * 0.4 sn durulunca (sürgü sürükleme, art arda tuş) tek adım olarak kaydedilir.
 * Pencere konumu/boyutu, kaynak, yer ayırma ve pencere ölçekleri sayılmaz.
 * ====================================================================== */
#define UNDO_N 5
static Settings g_undo[UNDO_N], g_undo_cur;
static int g_undo_n, g_undo_init;
static double g_undo_t;

static void undo_norm(Settings *a, const Settings *ref) { /* sayılmayan alanları ref'ten al */
    a->window_w = ref->window_w; a->window_h = ref->window_h;
    a->window_x = ref->window_x; a->window_y = ref->window_y; a->has_pos = ref->has_pos;
    a->start_fullscreen = ref->start_fullscreen; a->hide_titlebar = ref->hide_titlebar;
    a->always_on_top = ref->always_on_top; a->source = ref->source; a->dock = ref->dock;
    memcpy(a->pop_scale, ref->pop_scale, sizeof a->pop_scale);
}

static int undo_differs(const Settings *a, const Settings *b) {
    Settings x = *a;
    undo_norm(&x, b);
    return memcmp(&x, b, sizeof x) != 0;
}

static void undo_tick(void) {
    double t = now_s();
    if (!g_undo_init) { g_undo_cur = g.s; g_undo_init = 1; return; }
    if (!undo_differs(&g.s, &g_undo_cur)) { g_undo_t = 0; return; }
    if (g_undo_t == 0) { g_undo_t = t; return; }
    if (t - g_undo_t < 0.4 || g.eq_drag || g_pick.dragging) return; /* değişiklik sürüyor */
    if (g_undo_n == UNDO_N) memmove(&g_undo[0], &g_undo[1], sizeof(Settings) * (UNDO_N - 1)), g_undo_n--;
    g_undo[g_undo_n++] = g_undo_cur;
    g_undo_cur = g.s;
    g_undo_t = 0;
}

static void undo_apply(const Settings *old) {
    Settings n = *old;
    undo_norm(&n, &g.s);
    int bands = g.s.bands != n.bands, stereo = g.s.stereo != n.stereo;
    int eq = g.s.eq_on != n.eq_on || g.s.eq_makeup != n.eq_makeup || g.s.eq_autogain != n.eq_autogain ||
             memcmp(g.s.eq12, n.eq12, sizeof n.eq12);
    g.s = n;
    if (bands) reconfigure();
    if (stereo) { peaks_reset(); memset(g_level, 0, sizeof g_level); }
    if (eq) eq_schedule();
    if (g_pick.active) open_picker(); /* renk tekeri güncel renkleri göstersin */
    g.force_full = 1;
}

static void undo(void) {
    if (undo_differs(&g.s, &g_undo_cur)) { /* henüz kaydedilmemiş son değişiklik */
        undo_apply(&g_undo_cur);
        g_undo_t = 0;
        osd(TR(L"GERI ALINDI  (%d ADIM KALDI)"), g_undo_n);
        return;
    }
    if (!g_undo_n) { osd(TR(L"GERI ALINACAK DEGISIKLIK YOK")); return; }
    g_undo_cur = g_undo[--g_undo_n];
    undo_apply(&g_undo_cur);
    osd(TR(L"GERI ALINDI  (%d ADIM KALDI)"), g_undo_n);
}

/* arayüz dilini değiştir; açık pencereler yeni metin boyutlarına göre yeniden kurulur */
static void set_language(int lang) {
    g.s.lang = clampi(lang, 0, 3);
    if (g.show_help) set_help(1);
    if (g_pick.active) open_picker();
    if (g.eq_open) set_eq(1);
    g.force_full = 1;
    osd(L"%ls", TR(L"DİL: TÜRKÇE"));
}

/* ======================================================================
 * Klavye
 * ====================================================================== */
static void handle_key(int vk) {
    Settings *s = &g.s;
    int shift = GetKeyState(VK_SHIFT) < 0, ctrl = GetKeyState(VK_CONTROL) < 0;
    if (!ctrl && eq_preset_edit_key(vk)) return; /* preset adı yazılıyor */
    if (!ctrl && cp_edit_key(vk)) return;

    /* renk tekeri açıkken: kendi tuşları + kapatma tuşları */
    if (g_pick.active) {
        if (vk == 'T' || vk == VK_RETURN || vk == VK_ESCAPE) { close_picker(); return; }
        int changed;
        if (!ctrl && picker_key(vk, &changed)) {
            if (changed) picker_apply();
            return;
        }
    }
    /* yerleşim düzenleme açıkken */
    if (g.edit_layout) {
        if (vk == 'Y' || vk == VK_RETURN || vk == VK_ESCAPE) { layout_edit_end(); return; }
        if (vk == VK_DELETE || vk == VK_BACK) {
            s->stereo_custom = 0;
            layout_edit_end();
            osd(TR(L"OTOMATIK STEREO YERLESIM"));
            return;
        }
    }

    if (ctrl && vk == 'Z') {
        undo();
    } else if (ctrl && vk == 'S') {
        save_settings();
        osd(TR(L"AYARLAR KAYDEDILDI"));
        g_osd_always = 1;
    } else if (ctrl && (vk == VK_LEFT || vk == VK_RIGHT || vk == VK_UP || vk == VK_DOWN)) {
        if (!g.fullscreen) {
            int x, y, w, h;
            client_screen_rect(&x, &y, &w, &h);
            w += vk == VK_LEFT ? -20 : (vk == VK_RIGHT ? 20 : 0);
            h += vk == VK_UP ? -20 : (vk == VK_DOWN ? 20 : 0);
            if (w < 320) w = 320;
            if (h < 200) h = 200;
            set_client_rect(x, y, w, h, 0);
            dock_pos();
            client_screen_rect(&x, &y, &w, &h);
            osd(TR(L"PENCERE %dx%d"), w, h);
        }
    } else if (ctrl) {
        return;
    } else if (vk == 'U') {
        set_on_top(!g.on_top);
        osd(TR(L"HER ZAMAN USTTE %ls"), g.on_top ? TR(L"ACIK") : TR(L"KAPALI"));
    } else if (vk == 'W') {
        set_titlebar_hidden(!g.hide_titlebar);
        osd(TR(L"BASLIK CUBUGU %ls"), g.hide_titlebar ? TR(L"GIZLI") : TR(L"GORUNUR"));
    } else if (vk == 'Z' || vk == 'X') {
        if (!g.fullscreen) {
            osd(TR(L"OLCEK (Z/X) TAM EKRANDA CALISIR"));
        } else {
            double z, zmax;
            fs_viewport(g.scr.b.w, g.scr.b.h, &z, &zmax);
            z = vk == 'X' ? z * 1.05 : z / 1.05;
            s->fs_zoom = round(clampd(z, 0.2, zmax) * 1000) / 1000;
            osd(TR(L"OLCEK %%%.0f%ls"), s->fs_zoom * 100, s->fs_zoom >= zmax - 1e-3 ? TR(L"  (EKRANA SIGDI)") : L"");
        }
    } else if (vk == VK_F11) {
        set_fullscreen(!g.fullscreen);
    } else if (vk == VK_ESCAPE) {
        if (g.show_help) set_help(0);
        else if (g.eq_open) set_eq(0);
        else if (g.fullscreen) set_fullscreen(0);
        else request_quit();
    } else if (vk == 'Q') {
        request_quit();
    } else if (vk == VK_F1 || vk == 'H') {
        set_help(!g.show_help);
    } else if (vk == 'E') {
        set_eq(!g.eq_open);
    } else if (vk == 'D') {
        if (g.fullscreen) osd(TR(L"YER AYIRMA (D) PENCERE MODUNDA CALISIR"));
        else dock_toggle();
    } else if (vk == 'B') {
        int i = 0;
        while (i < 4 && BAND_CHOICES[i] != s->bands) i++;
        s->bands = BAND_CHOICES[(i + 1) % 4];
        reconfigure();
        if (g.eq_open) set_eq(1); /* sürgü sayısı değişti */
        eq_schedule();
        osd(TR(L"%d BANT"), s->bands);
    } else if (vk == 'S') {
        open_source((g_audio.kind + 1) % N_SOURCES, 1);
    } else if (vk == 'M') {
        s->stereo = !s->stereo;
        if (!s->stereo && g.edit_layout) layout_edit_end();
        peaks_reset();
        memset(g_level, 0, sizeof g_level);
        osd(s->stereo ? TR(L"STEREO (SOL | SAG)") : TR(L"MONO"));
    } else if (vk == 'Y') {
        layout_edit_begin();
    } else if (vk == 'P') {
        s->peak_mode = (s->peak_mode + 1) % N_PEAKS;
        peaks_reset();
        osd(TR(L"TEPE: %ls"), TR(PEAK_NAMES[s->peak_mode]));
    } else if (vk == 'R') {
        peaks_reset();
        osd(TR(L"TEPE SIFIRLANDI"));
    } else if (vk == 'T' && shift) {
        s->theme = (s->theme + 1) % (N_THEMES + 1);
        osd(TR(L"TEMA: %ls"), current_theme()->name);
    } else if (vk == 'T') {
        open_picker();
    } else if (vk == VK_LEFT || vk == VK_RIGHT) {
        int d = vk == VK_RIGHT ? 1 : -1;
        if (shift) {
            s->bar_gap = clampi(s->bar_gap + d, 0, 200);
            osd(TR(L"BOSLUK %d px"), s->bar_gap);
        } else {
            s->bar_width = clampi(s->bar_width + d * (s->bar_width < 12 ? 1 : 2), 2, 400);
            osd(TR(L"BAR GENISLIGI %d px"), s->bar_width);
        }
    } else if (vk == VK_UP || vk == VK_DOWN) {
        int d = vk == VK_UP ? 1 : -1;
        if (shift) {
            s->seg_px = 0;
            s->segment_gap_ratio = round(clampd(s->segment_gap_ratio + d * 0.02, 0.0, 0.7) * 100) / 100;
            osd(TR(L"SEGMENT BOSLUGU %%%d"), (int)(s->segment_gap_ratio * 100 + 1e-6));
        } else {
            s->height_scale = round(clampd(s->height_scale + d * 0.04, 0.15, 1.0) * 100) / 100;
            osd(TR(L"YUKSEKLIK %%%d"), (int)(s->height_scale * 100 + 1e-6));
        }
    } else if (vk == VK_PRIOR || vk == VK_NEXT) {
        s->segments = clampi(s->segments + (vk == VK_PRIOR ? 1 : -1), 6, MAXSEG);
        osd(TR(L"%d SEGMENT"), s->segments);
    } else if (vk == 'V') {
        int best = 0;
        for (int i = 1; i < 5; i++)
            if (fabs(GHOST_LEVELS[i] - s->ghost) < fabs(GHOST_LEVELS[best] - s->ghost)) best = i;
        s->ghost = GHOST_LEVELS[(best + 1) % 5];
        osd(TR(L"SONUK SEGMENT %%%d"), (int)(s->ghost * 100 + 0.5));
    } else if (vk == 'J') { /* etiket yazıları: J büyüt, Shift+J küçült (barlar yerinde kalır) */
        s->label_scale = round(clampd(s->label_scale + (shift ? -0.03 : 0.03), 0.5, 3.0) * 100) / 100;
        g.force_full = 1;
        /* bilgi yazısı yok: yazı başlıkların yerine çıkıp onları gizlerdi, boyut değişimi görünmezdi */
        g.osd_until = 0;
    } else if (vk == 'K') { /* frekans / dB yazıları: K büyüt, Shift+K küçült (barlar yerinde kalır) */
        s->num_scale = round(clampd(s->num_scale + (shift ? -0.03 : 0.03), 0.5, 3.0) * 100) / 100;
        g.force_full = 1;
        osd(TR(L"FREKANS/dB BOYUTU %%%.0f"), s->num_scale * 100);
    } else if (vk == 'G') {
        s->glow = !s->glow;
        osd(TR(L"PARLAMA %ls"), s->glow ? TR(L"ACIK") : TR(L"KAPALI"));
    } else if (vk == 'L') {
        if (g.fullscreen) {
            s->fs_labels = !s->fs_labels;
            osd(TR(L"TAM EKRAN ETIKETLER %ls"), s->fs_labels ? TR(L"ACIK") : TR(L"KAPALI"));
        } else {
            s->labels = !s->labels;
            osd(TR(L"ETIKETLER %ls"), s->labels ? TR(L"ACIK") : TR(L"KAPALI"));
        }
    } else if (vk == 'O') {
        s->osd = !s->osd;
        wcscpy(g.osd_text, s->osd ? TR(L"OSD ACIK") : L"");
        g.osd_until = now_s() + 1.5;
    } else if (vk == 'F') {
        g.show_fps = !g.show_fps;
        g.fps_t0 = now_s();
        g.fps_frames = 0;
        g.draw_acc = 0;
    } else if (vk == '0' || vk == VK_NUMPAD0) {
        Settings d = settings_defaults();
        s->bar_width = d.bar_width; s->bar_gap = d.bar_gap; s->segments = d.segments;
        s->height_scale = d.height_scale; s->segment_gap_ratio = d.segment_gap_ratio; s->seg_px = d.seg_px;
        s->ghost = d.ghost; s->glow = d.glow; s->gain_db = d.gain_db; s->fall_speed = d.fall_speed;
        s->label_scale = d.label_scale; s->num_scale = d.num_scale; s->menu_scale = d.menu_scale;
        s->seg_bright = d.seg_bright; s->lab_bright = d.lab_bright;
        g.force_full = 1;
        osd(TR(L"VARSAYILAN GORUNUM"));
    }
}

/* + - , . gibi karakterler klavye düzeninden bağımsız WM_CHAR ile işlenir */
static void handle_char(wchar_t ch) {
    Settings *s = &g.s;
    if (eq_preset_edit_char(ch)) return;
    if (cp_edit_char(ch)) return;
    if (g_pick.active) { /* renk tekeri açıkken + / - çerçeve kalınlığı */
        if (ch == L'+' || ch == L'=' || ch == L'*') s->frame_w = clampi(s->frame_w + 1, 0, 20);
        else if (ch == L'-' || ch == L'_') s->frame_w = clampi(s->frame_w - 1, 0, 20);
        return;
    }
    if (ch == L'+' || ch == L'=' || ch == L'*') {
        s->gain_db = fmin(40.0, s->gain_db + 1.0);
        osd(TR(L"KAZANC %+.0f dB"), s->gain_db);
    } else if (ch == L'-' || ch == L'_') {
        s->gain_db = fmax(-30.0, s->gain_db - 1.0);
        osd(TR(L"KAZANC %+.0f dB"), s->gain_db);
    } else if (ch == L',' || ch == L'.') {
        s->fall_speed = round(clampd(s->fall_speed + (ch == L'.' ? 0.1 : -0.1), 0.1, 8.0) * 10) / 10;
        osd(TR(L"DUSUS HIZI %.1f"), s->fall_speed);
    }
}

/* ======================================================================
 * Kare çizimi
 * ====================================================================== */
static float g_samples[FFT_MAX], g_target[MAXB];

#ifdef _WIN32
/* EQ / görünüm ekranı açıkken başka bir programa, masaüstüne ya da görev çubuğuna tıklanınca kapansın.
   Açılır pencereler odak almaz; dışarı tıklanınca ön plandaki pencere bizim olmaktan çıkar (küresel kanca yok). */
static int is_our_window(HWND w) {
    HWND root = w ? GetAncestor(w, GA_ROOT) : NULL;
    return root && (root == g.hwnd || GetWindow(root, GW_OWNER) == g.hwnd);
}
static void popups_outside_click(void) {
    static int was_ours = 1;
    int ours = is_our_window(GetForegroundWindow());
    if (!ours && was_ours && (g.eq_open || g_pick.active)) {
        if (g_pick.active) close_picker();
        if (g.eq_open) set_eq(0);
    }
    was_ours = ours;
}
#endif

#ifdef RQ_MAC
/* Mac: sistem sesi değişince (klavye, menü çubuğu, teker) iki analizörde SYS VOL XX; 0 / sessizde MUTE */
static int mac_vol_visible(void) { return g.vol_t > 0 && now_s() - g.vol_t < 1.5; }
static void mac_vol_tick(void) {
    static double t_last;
    static int known, lvl_i = -1, mute_last = -1;
    double t = now_s();
    if (t - t_last < 0.12) return;
    t_last = t;
    float l = 0;
    int m = 0;
    int okv = mac_vol_get(&l, &m);
    static int logged = -1;
    if (okv != logged) {
        logged = okv;
        mac_log(okv ? "sistem sesi: cikis aygitinin ses ayari okunuyor" : "sistem sesi: cikis aygitinin ses ayari YOK (SYS VOL gosterilemez)");
    }
    if (!okv) { /* aygıtın ses ayarı yok */
        if (g.mute_sys) g.force_full = 1;
        g.mute_sys = 0;
        known = 0;
        return;
    }
    int li = (int)(l * 100 + 0.5);
    if (known && li == lvl_i && m == mute_last) return;
    g.vol_level = l;
    g.vol_mute = m;
    g.mute_sys = m || li == 0;
    if (known) g.vol_t = t; /* açılışta gösterme, yalnızca değişince */
    known = 1;
    lvl_i = li;
    mute_last = m;
    g.force_full = 1;
}
/* analizör üstünde teker: çentik başına %2 (Windows'taki gibi) */
static void mac_vol_wheel(double steps) {
    float l = 0;
    int m = 0;
    if (!mac_vol_get(&l, &m)) return;
    l = (float)fmin(1, fmax(0, floor((l + 0.02 * steps) * 50 + 0.5) / 50));
    mac_vol_set(l, m && steps > 0 ? 0 : -1);
}
#endif

static void render_frame(void) {
    double t = now_s();
    double dt = t - g.last_frame;
    g.last_frame = t;
    if (dt > 0.1) dt = 0.1;
    if (dt < 0) dt = 0;

#ifdef _WIN32
    RECT rc;
    GetClientRect(g.hwnd, &rc);
    int W = rc.right, H = rc.bottom;
    if (W < 1 || H < 1 || IsIconic(g.hwnd)) return;
#else
    int W = g_lx.W, H = g_lx.H;
#endif
    if (W != g.scr.b.w || H != g.scr.b.h || !g.scr.dc) {
        dib_create(&g.scr, W, H);
        g.force_full = 1;
    }

    Settings *s = &g.s;
#ifdef _WIN32
    if (g_audio.kind == SRC_DEMO && t < g.src_retry_until) {
        static double next_try;
        if (t >= next_try) {
            next_try = t + 3.0;
            if (audio_open(&g_audio, SRC_LOOPBACK)) g.src_retry_until = 0;
            else audio_open(&g_audio, SRC_DEMO);
            reconfigure();
        }
    }
#endif
    if ((int)g_audio.sample_rate != g.sp[0]->sample_rate) reconfigure(); /* cihaz değişmiş olabilir */
    int nfft = g.sp[0]->fft_size, n = g.sp[0]->n;
    int nch = s->stereo ? 2 : 1;

    /* analiz: mono = tüm kanalların ortalaması; stereo = sol ve sağ ayrı */
    int show_peaks = s->peak_mode != PEAK_OFF;
    g.signal = 0;
    g.in_peak = 0;
    for (int b = 0; b < MAXB; b++) g.band_db[b] = -1000;
    /* OTO SEVİYE: göstergeler hiçbir ses ayarından (Windows, uygulama, Spotify'ın kendi çubuğu)
       etkilenmesin. Windows ses düzeyi anında geri alınır; geri kalanı için müziğin genel düzeyi
       yavaşça izlenip hep aynı hedefe (-14 dBFS RMS) getirilir. Sessizlikte donar. */
    float disp_gain = 1.0f;
    if (g_audio.kind != SRC_DEMO) {
#ifdef _WIN32
        double vg = g_an_gain, sum = 0;
#else
        double vg = 1.0, sum = 0;
#endif
        int cnt = 0;
        for (int c = 0; c < nch; c++) {
            audio_read(&g_audio, s->stereo ? c + 1 : 0, g_samples, nfft);
            for (int i = 0; i < nfft; i++) sum += (double)g_samples[i] * g_samples[i];
            cnt += nfft;
        }
        double r = sqrt(sum / (cnt > 0 ? cnt : 1)) * vg;
        double rdb = 20.0 * log10(r + 1e-12);
        if (rdb > -60) { /* müzik var */
            if (g_agc_lvl < -500) g_agc_lvl = rdb;
            double tau = rdb > g_agc_lvl ? 0.5 : 1.5; /* yükselişe hızlı, düşüşe daha yavaş uy */
            double k = dt / tau;
            if (k > 1) k = 1;
            g_agc_lvl += (rdb - g_agc_lvl) * k;
        }
        double gdb = g_agc_lvl < -500 ? 0 : -14.0 - g_agc_lvl;
        if (gdb > 40) gdb = 40;
        if (gdb < -12) gdb = -12;
        disp_gain = (float)(vg * pow(10.0, gdb / 20.0));
        if (disp_gain > 100.0f) disp_gain = 100.0f;
    }
    for (int c = 0; c < nch; c++) {
        audio_read(&g_audio, s->stereo ? c + 1 : 0, g_samples, nfft);
        float mx = 0;
        for (int i = 0; i < nfft; i++) {
            float a = fabsf(g_samples[i]);
            if (a > mx) mx = a;
        }
        g.signal |= mx > 1e-4f;
        if (mx > g.in_peak) g.in_peak = mx;
        if (disp_gain != 1.0f)
            for (int i = 0; i < nfft; i++) g_samples[i] *= disp_gain;
        spectrum_process(g.sp[c], g_samples, s->gain_db, s->db_range, s->slope_db_per_oct, g_target);
        if (nfft > FAST_FFT && g_spf[c] && g_spf[c]->n == n && g_spf[c]->fft_size == FAST_FFT) {
            static float tf[MAXB];
            Spectrum *f = g_spf[c];
            spectrum_process(f, g_samples + (nfft - FAST_FFT), s->gain_db, s->db_range, s->slope_db_per_oct, tf);
            double df = (double)f->sample_rate / FAST_FFT;
            for (int b = 0; b < n; b++)
                if (f->bw_hz[b] >= 5.0 * df) g_target[b] = tf[b]; /* bant en az 5 bin: kısa FFT doğru ölçer */
        }
        for (int b = 0; b < n; b++) { /* EQ clip tahmini için gerçek bant seviyesi */
            float d = (float)(g_target[b] * s->db_range - s->slope_db_per_oct * g.sp[c]->slope_oct[b]);
            if (d > g.band_db[b]) g.band_db[b] = d;
        }
        ballistics_update(c, g_target, n, dt, s->attack_ms, s->fall_speed);
        if (show_peaks) peaks_update(c, n, dt, s->peak_mode, s->peak_hold_s, s->peak_gravity);
    }

    /* çizim: tam ekranda etiketler L ile ayrıca açılır; yerleşim pencere modundakiyle aynı */
    const Theme *th = current_theme();
    PanelSpec specs[2];
    double zoom;
    int np = compute_layout(W, H, specs, &zoom);
    int show_labels = g.fullscreen ? s->fs_labels : s->labels;
    int reserve = 1; /* frekans/dB ölçeği hep görünür: bar boyu L ile değişmez */

    wchar_t info[200], dev[49];
    wcsncpy(dev, TRS(g_audio.name), 48);
    dev[48] = 0;
    _snwprintf(info, 200, L"%ls  %d Hz  FFT %d  %ls", dev, (int)g_audio.sample_rate, nfft, th->name);
    info[199] = 0;
    Status st = {g_audio.kind, s->peak_mode, g.signal, s->stereo, info};
    double remaining = g.osd_until - now_s();
    /* bilgi yazısı görünürken ve kaybolduktan 1 sn sonrasına kadar panel başlıkları gizlenir */
    int osd_on = s->osd || g_osd_always;
    int hide_hdr = osd_on && remaining > -1.0 && g.osd_until > 0;
    int overlay = (osd_on && remaining > 0) || hide_hdr || g.show_fps || g.edit_layout;
#ifdef _WIN32
    vol_poll();
    popups_outside_click();
    menu_preview_tick();
    overlay |= vol_visible() || g.mute_app || g.mute_sys;
    app_watch();
#endif
#ifdef RQ_MAC
    mac_vol_tick();
    overlay |= mac_vol_visible() || g.mute_sys;
#endif
    /* katman (OSD / FPS / yerleşim) bu veya önceki karede varsa tüm ekran yenilenir */
    int full = overlay || g.prev_overlay || g.force_full;
    g.prev_overlay = overlay;
    g.force_full = 0;
#ifdef _WIN32
    g_mtx_on[0] = g_mtx_on[1] = 0;
    for (int pi = 0; pi < np && pi < 2; pi++) {
        int sys = 1; /* yalnızca SYS VOL */
        if (vol_visible() && (pi == g.vol_panel || g.vol_panel == VOL_PANEL_ALL))
            mtx_volume(pi, n, s->segments, (int)(g.vol_level * 100 + 0.5), g.vol_mute, sys);
        else if (sys ? g.mute_sys : g.mute_app) mtx_mute(pi, n, s->segments);
    }
#endif
#ifdef RQ_MAC
    g_mtx_on[0] = g_mtx_on[1] = 0;
    for (int pi = 0; pi < np && pi < 2; pi++) {
        if (g.mute_sys) mtx_mute(pi, n, s->segments); /* ses 0 ya da sessiz: kırmızı MUTE */
        else if (mac_vol_visible()) mtx_volume(pi, n, s->segments, (int)(g.vol_level * 100 + 0.5), 0, 1);
    }
#endif
    float *lv[2] = {g_level[0], g_level[1]};
    float *pk[2] = {g_peak_pos[0], g_peak_pos[1]};
#ifdef RQ_MAC
    /* ekran kartı yolu: tuvale katman (bilgi yazısı, menü, açılır ekran, FPS...) çizilmeyecekse */
    static int no_gpu = -1;
    if (no_gpu < 0) no_gpu = getenv("RQ_NO_GPU") != NULL;
    g_gpu_allow = !no_gpu && !overlay && !g_lx.menu && !g_helpw.hwnd && !g_pickw.hwnd && !g_eqw.hwnd;
#endif
    scene_draw(&g_sc, &g.scr, s, th, n, g.sp[0]->labels, np, specs, lv, show_peaks ? pk : NULL, &st, zoom, reserve,
               show_labels, g.sp[0]->sample_rate, full);
    full |= g_sc.rebuilt;
    if (hide_hdr) {
        int lh = line_h(g_sc.font);
        for (int pi = 0; pi < g_sc.np; pi++) {
            Panel *P = &g_sc.p[pi];
            int y1 = P->title_y - 2, y2 = P->title_y + lh + line_h(g_sc.small) + 3;
            int fy = P->box_top - 1; /* çerçeveye/barlara dokunma */
            if (y2 > fy) y2 = fy;
            int x1 = P->xs[0] - P->fo, x2 = P->xs[P->n - 1] + P->bw + P->fo; /* yalnız başlık alanı ("dB" kalsın) */
            if (P->spec.ann) { /* bilgi satırı soldan taşabilir */
                int iw = text_size(g_sc.small, info).cx;
                if (x2 - iw < x1) x1 = x2 - iw;
            }
            if (x1 < 0) x1 = 0;
            if (x2 > W) x2 = W;
            if (y1 < 0) y1 = 0;
            if (y2 > y1 && x2 > x1) fill_rect(&g.scr.b, x1, y1, x2 - x1, y2 - y1, 0);
        }
    }

#ifdef _WIN32
    if (player_on()) player_draw(&g.scr, label_color(s, th));
#endif
    if (g.edit_layout) draw_layout_editor(&g.scr, th);
    if (osd_on && remaining > 0) draw_osd(&g.scr, g.osd_text, remaining / 0.2, th);
    if (g.show_fps) {
        /* F: kare hızı ve kare başına çizim süresi (takılma teşhisi için) */
        g.fps_frames++;
        g.draw_acc += now_s() - t;
        if (t - g.fps_t0 >= 0.5) {
            g.fps_val = g.fps_frames / (t - g.fps_t0);
            g.draw_ms = g.draw_acc * 1000.0 / g.fps_frames;
            g.fps_frames = 0;
            g.draw_acc = 0;
            g.fps_t0 = t;
        }
        wchar_t ft[96];
        _snwprintf(ft, 96, TR(L"%.0f FPS  CIZIM %.1f ms  %dx%d"), g.fps_val, g.draw_ms, W, H);
        ft[95] = 0;
        draw_text(g.scr.dc, g_help_font, 8, 6, ft, rgb3(200, 200, 200));
    }

#ifdef _WIN32
    HDC wdc = GetDC(g.hwnd);
    if (full) {
        BitBlt(wdc, 0, 0, W, H, g.scr.dc, 0, 0, SRCCOPY);
    } else {
        for (int i = 0; i < g_sc.np; i++) {
            RECT d = g_sc.p[i].dirty;
            BitBlt(wdc, d.left, d.top, d.right - d.left, d.bottom - d.top, g.scr.dc, d.left, d.top, SRCCOPY);
        }
        RECT pr = g.player_rc;
        if (player_on() && !IsRectEmpty(&pr))
            BitBlt(wdc, pr.left, pr.top, pr.right - pr.left, pr.bottom - pr.top, g.scr.dc, pr.left, pr.top, SRCCOPY);
    }
    ReleaseDC(g.hwnd, wdc);
    GdiFlush();
#else

#endif

    /* açılır pencereler (kendi boyutlarında) */
    RGB3 accent = WHITE; /* Görünüm / EQ / Yardım: bar renginden bağımsız, beyaz */
    if (g_pick.active) {
        picker_draw(&g_pickw.dib, accent);
        popwin_present(&g_pickw);
    }
    if (g.show_help) {
        help_draw(&g_helpw.dib, th);
        popwin_present(&g_helpw);
    }
    if (g.eq_open) {
        eq_clip_update();
        eq_draw(&g_eqw.dib, th, accent);
        popwin_present(&g_eqw);
    }
#ifdef RQ_MAC
    g_presented = lx_present(full);
#elif !defined(_WIN32)
    lx_present(full);
#endif
    if (g.eq_pending > 0 && now_s() >= g.eq_pending) eq_write();
    undo_tick();
}

#ifdef _WIN32
/* ======================================================================
 * Pencere prosedürü
 * ====================================================================== */
/* ======================================================================
 * Sağ tık menüsü: Windows menüsü yerine EQ / renk ekranlarıyla aynı görünüm
 *   1 Ses Kaynağı ▸   2 Ekolayzer   3 Görünüm   4 Dil Seçimi ▸   5 Kontroller   6 Yardım   (Çıkış)
 *   Fare: üzerine gel / tıkla.  Klavye: rakam, yukarı/aşağı, sağ/Enter, sol, Esc
 * ====================================================================== */
#define MENU_MAX 72
typedef struct {
    const wchar_t *label; /* NULL: ayraç */
    wchar_t text[96];
    const wchar_t *key;   /* sağdaki kısayol */
    int id, num, sub, check, gray, live;
} MItem;
static struct {
    HWND w[2];
    Dib d[2];
    MItem it[2][MENU_MAX];
    RECT r[2][MENU_MAX];
    int n[2], hot[2], sub, sub_row, kf, done, cmd, title_h;
    RGB3 accent;
} g_menu;

/* seçim kareleri yalnızca ses kaynağı listesinde */
static int menu_chk(int k) { return k == 1 && g_menu.sub == 1 ? 18 : 0; }
static const wchar_t *mi_text(const MItem *m) { return m->label ? m->label : m->text; }
static int mi_sep(const MItem *m) { return !m->label && !m->text[0]; }

static MItem *menu_add(int k, const wchar_t *label, const wchar_t *key, int id, int num, int sub, int check, int gray) {
    if (g_menu.n[k] >= MENU_MAX) return NULL;
    MItem *m = &g_menu.it[k][g_menu.n[k]++];
    memset(m, 0, sizeof *m);
    m->label = label; m->key = key; m->id = id; m->num = num; m->sub = sub; m->check = check; m->gray = gray;
    return m;
}

/* Otomatik başlatma: HKCU\...\Run altında "RetroQualizer" değeri (yönetici izni gerekmez, yalnızca bu kullanıcı).
   Durum her seferinde kayıt defterinden okunur; ayrı bir ayar tutulmaz */
#define RUN_KEY L"Software\\Microsoft\\Windows\\CurrentVersion\\Run"
#define RUN_APPROVED L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\StartupApproved\\Run"
#define RUN_VAL L"RetroQualizer"
/* Görev Yöneticisi > Başlangıç'ta "Devre dışı" yapılan kayıt StartupApproved altında tek baytla işaretlenir
   (ilk bayt çift = etkin, tek = devre dışı); Run değeri durduğu hâlde Windows programı başlatmaz */
static int autostart_disabled_by_windows(void) {
    HKEY k;
    BYTE b[12];
    DWORD n = sizeof b, t = 0;
    int dis = 0;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, RUN_APPROVED, 0, KEY_READ, &k) != ERROR_SUCCESS) return 0;
    if (RegQueryValueExW(k, RUN_VAL, NULL, &t, b, &n) == ERROR_SUCCESS && t == REG_BINARY && n >= 1) dis = b[0] & 1;
    RegCloseKey(k);
    return dis;
}
/* Run'daki komut (tırnaksız exe yolu); yoksa 0 */
static int autostart_path(wchar_t *out, DWORD cch) {
    HKEY k;
    wchar_t v[MAX_PATH + 64];
    DWORD n = sizeof v - sizeof(wchar_t), t = 0;
    out[0] = 0;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, RUN_KEY, 0, KEY_READ, &k) != ERROR_SUCCESS) return 0;
    LONG r = RegQueryValueExW(k, RUN_VAL, NULL, &t, (BYTE *)v, &n);
    RegCloseKey(k);
    if (r != ERROR_SUCCESS) return 0;
    v[n / sizeof(wchar_t)] = 0;
    const wchar_t *p = v;
    if (*p == L'"') p++;
    wcsncpy(out, p, cch - 1);
    out[cch - 1] = 0;
    wchar_t *q = wcschr(out, L'"');
    if (q) *q = 0;
    return 1;
}
static int autostart_get(void) {
    wchar_t p[MAX_PATH + 64];
    return autostart_path(p, MAX_PATH + 64) && !autostart_disabled_by_windows();
}
/* Store (MSIX) paketinde Run anahtarı sanallaştırılır ve işe yaramaz */
static int is_packaged(void) {
    typedef LONG(WINAPI * PFN)(UINT32 *, PWSTR);
    PFN f = (PFN)(void *)GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "GetCurrentPackageFullName");
    UINT32 n = 0;
    return f && f(&n, NULL) != 15700L; /* APPMODEL_ERROR_NO_PACKAGE */
}
static int autostart_set(int on) {
    HKEY k;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, RUN_KEY, 0, NULL, 0, KEY_SET_VALUE, NULL, &k, NULL) != ERROR_SUCCESS) return 0;
    LONG r;
    if (on) {
        wchar_t self[MAX_PATH], cmd[MAX_PATH + 32];
        GetModuleFileNameW(NULL, self, MAX_PATH);
        self[MAX_PATH - 1] = 0;
        _snwprintf(cmd, MAX_PATH + 32, L"\"%ls\" --autostart", self);
        cmd[MAX_PATH + 31] = 0;
        r = RegSetValueExW(k, RUN_VAL, 0, REG_SZ, (const BYTE *)cmd, (DWORD)((wcslen(cmd) + 1) * sizeof(wchar_t)));
    } else {
        r = RegDeleteValueW(k, RUN_VAL);
        if (r == ERROR_FILE_NOT_FOUND) r = ERROR_SUCCESS;
    }
    RegCloseKey(k);
    /* Windows'un "devre dışı" işaretini de temizle: açınca gerçekten başlasın */
    if (RegCreateKeyExW(HKEY_CURRENT_USER, RUN_APPROVED, 0, NULL, 0, KEY_SET_VALUE, NULL, &k, NULL) == ERROR_SUCCESS) {
        if (on) {
            static const BYTE en[12] = {2, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
            RegSetValueExW(k, RUN_VAL, 0, REG_BINARY, en, sizeof en);
        } else
            RegDeleteValueW(k, RUN_VAL);
        RegCloseKey(k);
    }
    return r == ERROR_SUCCESS;
}
/* Açılışta: otomatik başlatma açıksa ve kayıttaki exe artık yoksa (taşınmış / yeniden adlandırılmış),
   yolu şu anki exe'ye günceller. Otomatik açılışları %APPDATA%\RetroQualizer\autostart.log'a yazar (son 20 satır) */
static void autostart_boot(int autostarted) {
    wchar_t p[MAX_PATH + 64], self[MAX_PATH];
    GetModuleFileNameW(NULL, self, MAX_PATH);
    self[MAX_PATH - 1] = 0;
    if (!is_packaged() && autostart_path(p, MAX_PATH + 64) && GetFileAttributesW(p) == INVALID_FILE_ATTRIBUTES)
        autostart_set(1);
    if (!autostarted) return;
    wchar_t lp[MAX_PATH + 32];
    settings_path(lp, MAX_PATH, L"RetroQualizer", 1);
    wchar_t *sl = wcsrchr(lp, L'\\');
    if (sl) wcscpy(sl + 1, L"autostart.log");
    char old[4096] = "";
    FILE *f = _wfopen(lp, L"rb");
    if (f) {
        size_t n = fread(old, 1, sizeof old - 1, f);
        old[n] = 0;
        fclose(f);
    }
    const char *keep = old; /* son ~19 satırı tut */
    int lines = 0;
    for (const char *c = old; *c; c++) lines += *c == '\n';
    while (lines > 19 && (keep = strchr(keep, '\n'))) { keep++; lines--; }
    if (!keep) keep = "";
    SYSTEMTIME st;
    GetLocalTime(&st);
    char sp8[MAX_PATH * 3];
    WideCharToMultiByte(CP_UTF8, 0, self, -1, sp8, sizeof sp8, NULL, NULL);
    f = _wfopen(lp, L"wb");
    if (f) {
        fputs(keep, f);
        fprintf(f, "%04d-%02d-%02d %02d:%02d:%02d  otomatik baslatildi  %s\n", st.wYear, st.wMonth, st.wDay, st.wHour,
                st.wMinute, st.wSecond, sp8);
        fclose(f);
    }
}
static void autostart_toggle(void) {
    if (is_packaged()) {
        osd(L"%ls", TR(L"STORE SURUMU: AYARLAR > UYGULAMALAR > BASLANGIC"));
        return;
    }
    int on = !autostart_get();
    if (autostart_set(on) && autostart_get() == on) osd(L"%ls", on ? TR(L"OTOMATIK BASLAT ACIK") : TR(L"OTOMATIK BASLAT KAPALI"));
    else osd(L"%ls", TR(L"OTOMATIK BASLAT AYARLANAMADI"));
}

static void menu_build_main(void) {
    g_menu.n[0] = 0;
    menu_add(0, TR(L"Ekolayzer"), L"E", 2, 1, 0, g.eq_open, 0);
    menu_add(0, TR(L"Görünüm"), L"T", 3, 2, 0, g_pick.active, 0);
    menu_add(0, TR(L"Dil Seçimi"), NULL, 0, 3, 2, 0, 0);
    menu_add(0, autostart_get() ? TR(L"Otomatik Başlat (Açık)") : TR(L"Otomatik Başlat (Kapalı)"), NULL, 7, 4, 0, 0, 0);
    menu_add(0, TR(L"Yardım"), L"H", 6, 5, 0, g.show_help, 0);
    menu_add(0, NULL, NULL, 0, 0, 0, 0, 0);
    menu_add(0, TR(L"Çıkış"), L"Q", 4, 0, 0, 0, 0);
}

static void menu_build_sub(int which) {
    g_menu.n[1] = 0;
    if (which == 1) { /* ses kaynağı */
        apps_refresh();
        int sys_on = g_audio.kind == SRC_LOOPBACK && !g.app_exe[0];
        menu_add(1, TR(L"Sistem (tüm sesler)"), NULL, 100, 0, 0, sys_on, 0);
        menu_add(1, NULL, NULL, 0, 0, 0, 0, 0);
        if (!g_napps) menu_add(1, TR(L"(ses çalan uygulama yok)"), NULL, 0, 0, 0, 0, 1);
        for (int i = 0; i < g_napps && g_menu.n[1] < MENU_MAX; i++) {
            int on = g_audio.kind == SRC_LOOPBACK && !wcscmp(g.app_exe, g_apps[i].exe);
            MItem *m = menu_add(1, NULL, NULL, 101 + i, 0, 0, on, 0);
            wcsncpy(m->text, g_apps[i].name, 95);
            m->text[95] = 0;
            m->live = g_apps[i].active;
        }
    } else { /* dil */
        static const wchar_t *LANGS[4] = {L"Türkçe", L"English", L"Deutsch", L"Русский"};
        for (int i = 0; i < 4; i++) menu_add(1, LANGS[i], NULL, 10 + i, 0, 0, g.s.lang == i, 0);
    }
    g_menu.hot[1] = -1;
}

static HFONT g_mfont, g_msmall; /* menü yazıları: Görünüm'deki MENÜ BOYUTU ile */
static double g_mfs;
#define MS(v) ((int)lround((v) * g.s.menu_scale))
#define MENU_PAD MS(10)
static void menu_fonts(void) {
    if (g_mfont && g_mfs == g.s.menu_scale) return;
    if (g_mfont) DeleteObject(g_mfont);
    if (g_msmall) DeleteObject(g_msmall);
    g_mfont = make_font(MS(16), 1);
    g_msmall = make_font(MS(13), 0);
    g_mfs = g.s.menu_scale;
}
static void menu_layout(int k) {
    int line = line_h(g_mfont), row_h = line + MS(14), sep_h = MS(11);
    int numw = k == 0 ? text_size(g_mfont, L"8").cx + MS(14) : 0;
    int labw = 0, keyw = 0, anysub = 0, livew = 0;
    for (int i = 0; i < g_menu.n[k]; i++) {
        MItem *m = &g_menu.it[k][i];
        if (mi_sep(m)) continue;
        int w = text_size(g_mfont, mi_text(m)).cx;
        if (m->live) livew = 22;
        if (w > labw) labw = w;
        if (m->key) {
            int kw = text_size(g_msmall, m->key).cx;
            if (kw > keyw) keyw = kw;
        }
        if (m->sub) anysub = 1;
    }
    int title_h = 0;
    if (k == 0) {
        title_h = line + MS(16);
        int tw = text_size(g_mfont, L"RETROQUALIZER").cx;
        if (tw > labw + numw + 16) labw = tw - numw - 16;
    }
    g_menu.title_h = k == 0 ? title_h : g_menu.title_h;
    int w = 2 * MENU_PAD + MS(12) + numw + menu_chk(k) + labw + livew + MS(28) + keyw + (anysub ? MS(18) : 0) + MS(8);
    if (w < MS(200)) w = MS(200);
    int y = MENU_PAD + title_h;
    for (int i = 0; i < g_menu.n[k]; i++) {
        int hh = mi_sep(&g_menu.it[k][i]) ? sep_h : row_h;
        SetRect(&g_menu.r[k][i], MENU_PAD, y, w - MENU_PAD, y + hh);
        y += hh + (hh == row_h ? 2 : 0);
    }
    int h = y + MENU_PAD;
    if (g_menu.d[k].b.w != w || g_menu.d[k].b.h != h || !g_menu.d[k].dc) dib_create(&g_menu.d[k], w, h);
}

static void menu_paint(int k) {
    Dib *d = &g_menu.d[k];
    Buf *b = &d->b;
    if (!d->dc || !g_menu.w[k]) return;
    RGB3 ac = g_menu.accent;
    int numw = k == 0 ? text_size(g_mfont, L"8").cx + MS(14) : 0;
    GdiFlush();
    fill_rect(b, 0, 0, b->w, b->h, px(rgb3(8, 8, 8)));
    if (k == 0) fill_rect(b, MENU_PAD, MENU_PAD + g_menu.title_h - 8, b->w - 2 * MENU_PAD, 1, px(rgb3(45, 45, 45)));
    for (int i = 0; i < g_menu.n[k]; i++) { /* önce pikseller */
        MItem *m = &g_menu.it[k][i];
        RECT R = g_menu.r[k][i];
        int rw = R.right - R.left, rh = R.bottom - R.top;
        if (mi_sep(m)) { fill_rect(b, R.left + 4, R.top + rh / 2, rw - 8, 1, px(rgb3(45, 45, 45))); continue; }
        int hot = i == g_menu.hot[k] || (k == 0 && g_menu.sub && i == g_menu.sub_row);
        if (hot && !m->gray) {
            fill_rect(b, R.left, R.top, rw, rh, px(rgb3(40, 40, 40)));
            rect_outline(b, R.left, R.top, rw, rh, px(ac), 1);
        }
        int cx = R.left + MS(12) + numw, cy = R.top + rh / 2;
        if (menu_chk(k)) {
            if (m->check) fill_rect(b, cx, cy - 4, 8, 8, px(m->gray ? rgb3(70, 70, 70) : ac)); /* seçili kaynak: LED */
            else if (m->id) rect_outline(b, cx, cy - 4, 8, 8, px(rgb3(55, 55, 55)), 1);
        }
        if (m->sub) { /* sağa ok */
            int ax = R.right - MS(16);
            for (int j = 0; j < 5; j++) fill_rect(b, ax + j, cy - 5 + j, 1, 11 - 2 * j, px(hot ? WHITE : rgb3(150, 150, 150)));
        }
        if (m->live) { /* ses çalıyor: küçük ekolayzer simgesi */
            int lx = R.left + 12 + numw + menu_chk(k) + text_size(g_mfont, mi_text(m)).cx + 10;
            static const int hh[3] = {6, 11, 8};
            for (int j = 0; j < 3; j++) fill_rect(b, lx + j * 4, cy + 5 - hh[j], 3, hh[j], px(ac));
        }
    }
    rect_outline(b, 0, 0, b->w, b->h, px(WHITE), 1);
    HDC dc = d->dc;
    int line = line_h(g_mfont), sl = line_h(g_msmall);
    if (k == 0) draw_text(dc, g_mfont, MENU_PAD + MS(4), MENU_PAD + MS(2), L"RETROQUALIZER", ac);
    for (int i = 0; i < g_menu.n[k]; i++) { /* sonra yazılar */
        MItem *m = &g_menu.it[k][i];
        if (mi_sep(m)) continue;
        RECT R = g_menu.r[k][i];
        int hot = i == g_menu.hot[k] || (k == 0 && g_menu.sub && i == g_menu.sub_row);
        int ty = (R.top + R.bottom) / 2 - line / 2;
        RGB3 tc = m->gray ? rgb3(85, 85, 85) : k == 1 && m->check && !menu_chk(k) ? ac /* seçili dil */
                  : hot || (k == 1 && m->check) ? WHITE : rgb3(200, 200, 200);
        if (m->num) {
            wchar_t nb[4];
            _snwprintf(nb, 4, L"%d", m->num);
            nb[3] = 0;
            draw_text(dc, g_mfont, R.left + MS(10), ty, nb, m->gray ? rgb3(85, 85, 85) : ac);
        }
        draw_text(dc, g_mfont, R.left + MS(12) + numw + menu_chk(k), ty, mi_text(m), tc);
        if (m->key) {
            int kw = text_size(g_msmall, m->key).cx;
            draw_text(dc, g_msmall, R.right - MS(12) - kw, (R.top + R.bottom) / 2 - sl / 2, m->key, rgb3(140, 140, 140));
        }
    }
    GdiFlush();
    HDC wdc = GetDC(g_menu.w[k]);
    BitBlt(wdc, 0, 0, b->w, b->h, dc, 0, 0, SRCCOPY);
    ReleaseDC(g_menu.w[k], wdc);
}

static RECT menu_area(POINT p) {
    MONITORINFO mi;
    mi.cbSize = sizeof mi;
    GetMonitorInfoW(MonitorFromPoint(p, MONITOR_DEFAULTTONEAREST), &mi);
    return g.fullscreen ? mi.rcMonitor : mi.rcWork;
}

static void menu_place(int k, int x, int y) {
    int w = g_menu.d[k].b.w, h = g_menu.d[k].b.h;
    POINT p = {x, y};
    RECT a = menu_area(p);
    if (x + w > a.right) x = a.right - w;
    if (y + h > a.bottom) y = a.bottom - h;
    if (x < a.left) x = a.left;
    if (y < a.top) y = a.top;
    SetWindowPos(g_menu.w[k], HWND_TOPMOST, x, y, w, h, SWP_NOACTIVATE | SWP_SHOWWINDOW);
}

static void menu_close_sub(void) {
    if (!g_menu.sub) return;
    g_menu.sub = 0;
    g_menu.kf = 0;
    ShowWindow(g_menu.w[1], SW_HIDE);
}

static void menu_open_sub(int row) {
    MItem *m = &g_menu.it[0][row];
    if (!m->sub) return;
    if (g_menu.sub == m->sub && g_menu.sub_row == row) return;
    g_menu.sub = m->sub;
    g_menu.sub_row = row;
    menu_build_sub(m->sub);
    menu_layout(1);
    RECT mr;
    GetWindowRect(g_menu.w[0], &mr);
    int w = g_menu.d[1].b.w;
    int x = mr.right - 2, y = mr.top + g_menu.r[0][row].top - MENU_PAD;
    POINT p = {x, y};
    RECT a = menu_area(p);
    if (x + w > a.right) x = mr.left - w + 2; /* sağa sığmıyorsa sola aç */
    menu_place(1, x, y);
    menu_paint(1);
}

/* ekran noktasındaki satır: *k = 0 ana, 1 alt menü; yoksa -1 */
static int menu_hit(POINT sp, int *k) {
    for (int kk = 1; kk >= 0; kk--) {
        if (kk == 1 && !g_menu.sub) continue;
        RECT wr;
        GetWindowRect(g_menu.w[kk], &wr);
        if (!PtInRect(&wr, sp)) continue;
        *k = kk;
        POINT c = {sp.x - wr.left, sp.y - wr.top};
        for (int i = 0; i < g_menu.n[kk]; i++)
            if (!mi_sep(&g_menu.it[kk][i]) && PtInRect(&g_menu.r[kk][i], c)) return i;
        return -1;
    }
    *k = -1;
    return -1;
}

static void menu_activate(int k, int i) {
    if (i < 0 || i >= g_menu.n[k]) return;
    MItem *m = &g_menu.it[k][i];
    if (mi_sep(m) || m->gray) return;
    if (k == 0 && m->sub) {
        menu_open_sub(i);
        g_menu.kf = 1;
        for (int j = 0; j < g_menu.n[1]; j++)
            if (!mi_sep(&g_menu.it[1][j]) && !g_menu.it[1][j].gray) { g_menu.hot[1] = j; break; }
        menu_paint(1);
        return;
    }
    if (!m->id) return;
    g_menu.cmd = m->id;
    g_menu.done = 1;
}

static void menu_step(int dir) {
    int k = g_menu.kf, n = g_menu.n[k], i = g_menu.hot[k];
    for (int t = 0; t < n; t++) {
        i = (i + dir + n) % n;
        if (i < 0) i = 0;
        if (!mi_sep(&g_menu.it[k][i]) && !g_menu.it[k][i].gray) break;
    }
    g_menu.hot[k] = i;
}

static double g_menu_prev_until;
static LRESULT CALLBACK menu_proc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_MOUSEACTIVATE:
        return MA_NOACTIVATE;
    case WM_NCHITTEST:
        if (g_menu_prev_until > 0) return HTTRANSPARENT; /* önizleme: tıklama geçer, seçim yok */
        break;
    case WM_CAPTURECHANGED:
        if ((HWND)lp != g_menu.w[0]) g_menu.done = 1;
        return 0;
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(h, &ps);
        int k = h == g_menu.w[1];
        if (g_menu.d[k].dc) BitBlt(dc, 0, 0, g_menu.d[k].b.w, g_menu.d[k].b.h, g_menu.d[k].dc, 0, 0, SRCCOPY);
        EndPaint(h, &ps);
        return 0;
    }
    case WM_ERASEBKGND:
        return 1;
    case WM_SETCURSOR:
        SetCursor(LoadCursorW(NULL, (LPCWSTR)IDC_ARROW));
        return TRUE;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

static void menu_windows(HWND owner) {
    for (int k = 0; k < 2; k++)
        if (!g_menu.w[k])
            g_menu.w[k] = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_TOPMOST | WS_EX_NOACTIVATE, L"RetroQualizerMenu", L"",
                                          WS_POPUP, 0, 0, 10, 10, owner, NULL, GetModuleHandleW(NULL), NULL);
}

/* Görünüm'de MENÜ BOYUTU değişince: menünün yeni boyutunu 2 sn yalnızca göster (tıklanamaz) */
static void menu_preview(void) {
    menu_windows(g.hwnd);
    g_menu.accent = cmix(label_color(&g.s, current_theme()), WHITE, 0.2);
    g_menu.sub = 0;
    g_menu.hot[0] = g_menu.hot[1] = -1;
    menu_fonts();
    menu_build_main();
    menu_layout(0);
    ShowWindow(g_menu.w[1], SW_HIDE);
    /* Görünüm penceresinin yanına (sağa sığmazsa sola), üst kenarı hizalı */
    RECT pr;
    GetWindowRect(g_pickw.hwnd, &pr);
    POINT c = {(pr.left + pr.right) / 2, (pr.top + pr.bottom) / 2};
    RECT a = menu_area(c);
    int w = g_menu.d[0].b.w, x = pr.right + 12;
    if (x + w > a.right) x = pr.left - 12 - w;
    if (x < a.left) x = pr.right - w - 12; /* iki yana da sığmıyorsa Görünüm'ün üstüne */
    menu_place(0, x, pr.top);
    menu_paint(0);
    InvalidateRect(g_menu.w[0], NULL, FALSE);
    g_menu_prev_until = now_s() + 2.0;
}
static void menu_preview_tick(void) {
    if (g_menu_prev_until > 0 && now_s() >= g_menu_prev_until) {
        g_menu_prev_until = 0;
        if (g_menu.w[0]) ShowWindow(g_menu.w[0], SW_HIDE);
    }
}

/* menüyü aç, seçilen komutu döndür (0: vazgeçildi) */
static int menu_run(HWND owner, POINT at) {
    menu_windows(owner);
    g_menu_prev_until = 0;
    const Theme *th = current_theme();
    g_menu.accent = cmix(label_color(&g.s, th), WHITE, 0.2);
    g_menu.sub = 0;
    g_menu.kf = 0;
    g_menu.hot[0] = g_menu.hot[1] = -1;
    g_menu.done = 0;
    g_menu.cmd = 0;
    menu_fonts();
    menu_build_main();
    menu_layout(0);
    menu_place(0, at.x, at.y);
    menu_paint(0);
    SetCapture(g_menu.w[0]);
    MSG m;
    int was_down = 1; /* menüyü açan tuş henüz bırakılmış olabilir */
    while (!g_menu.done) {
        if (!GetMessageW(&m, NULL, 0, 0)) {
            PostQuitMessage((int)m.wParam);
            break;
        }
        int repaint = 0;
        if (m.message >= WM_MOUSEFIRST && m.message <= WM_MOUSELAST) {
            if (m.message == WM_MOUSEWHEEL) continue;
            POINT sp = m.pt;
            int k, i = menu_hit(sp, &k);
            if (m.message == WM_MOUSEMOVE) {
                if (k >= 0) {
                    g_menu.kf = k;
                    if (g_menu.hot[k] != i) { g_menu.hot[k] = i; repaint = 1; }
                    if (k == 0 && i >= 0) {
                        if (g_menu.it[0][i].sub) menu_open_sub(i);
                        else menu_close_sub();
                    }
                }
            } else if (m.message == WM_LBUTTONDOWN || m.message == WM_RBUTTONDOWN || m.message == WM_MBUTTONDOWN) {
                if (k < 0) g_menu.done = 1; /* dışarı tıklandı */
            } else if (m.message == WM_LBUTTONUP || m.message == WM_RBUTTONUP) {
                if (k >= 0 && i >= 0) { menu_activate(k, i); repaint = 1; }
            }
        } else if (m.message == WM_KEYDOWN || m.message == WM_SYSKEYDOWN) {
            int vk = (int)m.wParam;
            repaint = 1;
            if (vk == VK_ESCAPE || (vk == VK_LEFT && g_menu.kf == 1)) {
                if (g_menu.kf == 1) menu_close_sub();
                else g_menu.done = 1;
            } else if (vk == VK_UP || vk == VK_DOWN) {
                menu_step(vk == VK_DOWN ? 1 : -1);
                if (g_menu.kf == 0 && g_menu.hot[0] >= 0 && !g_menu.it[0][g_menu.hot[0]].sub) menu_close_sub();
            } else if (vk == VK_RETURN || vk == VK_SPACE || (vk == VK_RIGHT && g_menu.kf == 0)) {
                menu_activate(g_menu.kf, g_menu.hot[g_menu.kf]);
            } else if (vk == VK_MENU || vk == VK_APPS) {
                g_menu.done = 1;
            } else if (vk >= '1' && vk <= '9') {
                int k = g_menu.kf;
                if (k == 0) {
                    for (int i = 0; i < g_menu.n[0]; i++)
                        if (g_menu.it[0][i].num == vk - '0') { g_menu.hot[0] = i; menu_activate(0, i); break; }
                } else { /* alt menüde n. seçenek */
                    for (int i = 0, c = 0; i < g_menu.n[1]; i++)
                        if (!mi_sep(&g_menu.it[1][i]) && ++c == vk - '0') { menu_activate(1, i); break; }
                }
            }
        } else if (m.message == WM_CHAR || m.message == WM_SYSCHAR || m.message == WM_KEYUP || m.message == WM_SYSKEYUP) {
            /* yut */
        } else {
            TranslateMessage(&m);
            DispatchMessageW(&m);
        }
        /* başka bir programın üstüne tıklanınca da kapansın (yakalama her zaman bunu görmez) */
        int down = (GetAsyncKeyState(VK_LBUTTON) | GetAsyncKeyState(VK_RBUTTON) | GetAsyncKeyState(VK_MBUTTON)) & 0x8000;
        if (down && !was_down) {
            POINT cp;
            GetCursorPos(&cp);
            int kk;
            menu_hit(cp, &kk);
            if (kk < 0) g_menu.done = 1;
        }
        was_down = down != 0;
        HWND fg = GetForegroundWindow();
        if (fg != owner && fg != g_menu.w[0] && fg != g_menu.w[1]) g_menu.done = 1; /* başka pencereye geçildi */
        if (repaint && !g_menu.done) {
            menu_paint(0);
            if (g_menu.sub) menu_paint(1);
        }
    }
    if (GetCapture() == g_menu.w[0]) ReleaseCapture();
    ShowWindow(g_menu.w[1], SW_HIDE);
    ShowWindow(g_menu.w[0], SW_HIDE);
    g_menu.sub = 0;
    return g_menu.cmd;
}

static LRESULT CALLBACK wndproc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_NCCALCSIZE:
        if (wp && frameless()) return 0; /* başlıksız: tüm pencere istemci alanı */
        break;
    case WM_NCACTIVATE:
        /* başlıksız modda odak değişince Windows çerçeve/başlığı istemci alanının üstüne
           yeniden çizmesin: lParam = -1 çerçeve boyamasını atlatır */
        g.force_full = 1;
        if (frameless()) return DefWindowProcW(h, msg, wp, -1);
        break;
    case WM_NCPAINT:
        if (frameless()) return 0;
        break;
    case WM_SETTEXT:
    case WM_SETICON:
        if (frameless()) { /* bunlar da başlığı boyar; boyamayı geçici olarak kapat */
            LONG_PTR st = GetWindowLongPtrW(h, GWL_STYLE);
            SetWindowLongPtrW(h, GWL_STYLE, st & ~WS_VISIBLE);
            LRESULT r = DefWindowProcW(h, msg, wp, lp);
            SetWindowLongPtrW(h, GWL_STYLE, st);
            g.force_full = 1;
            return r;
        }
        break;
    case WM_ACTIVATE:
        g.force_full = 1;
        break;
    case WM_NCHITTEST:
        if (frameless() && !IsZoomed(h)) {
            /* başlıksız modda kenar / köşeden boyutlandırma */
            POINT p = {(short)LOWORD(lp), (short)HIWORD(lp)};
            RECT r;
            GetWindowRect(h, &r);
            const int B = 8;
            int l = p.x < r.left + B, rt = p.x >= r.right - B, t = p.y < r.top + B, b = p.y >= r.bottom - B;
            if (t && l) return HTTOPLEFT;
            if (t && rt) return HTTOPRIGHT;
            if (b && l) return HTBOTTOMLEFT;
            if (b && rt) return HTBOTTOMRIGHT;
            if (l) return HTLEFT;
            if (rt) return HTRIGHT;
            if (t) return HTTOP;
            if (b) return HTBOTTOM;
            return HTCLIENT;
        }
        break;
    case WM_KEYDOWN:
        handle_key((int)wp);
        return 0;
    case WM_SYSKEYDOWN:
        if (wp == VK_RETURN) { /* Alt+Enter */
            if (!(lp & (1 << 30))) set_fullscreen(!g.fullscreen);
            return 0;
        }
        if (wp == VK_F10) return 0;
        break;
    case WM_SYSCHAR:
        if (wp == VK_RETURN) return 0; /* bip sesini engelle */
        break;
    case WM_CHAR:
        handle_char((wchar_t)wp);
        return 0;
    case WM_LBUTTONDOWN: {
        int x = (short)LOWORD(lp), y = (short)HIWORD(lp);
        if (g.edit_layout) {
            int e = 0, c = lay_hit(x, y, &e);
            if (c >= 0) {
                g.ed_drag = 1;
                g.ed_chan = c;
                g.ed_edges = e;
                g.ed_start.x = x;
                g.ed_start.y = y;
                g.ed_rect0 = lay_px(c);
                SetCapture(h);
            }
            return 0;
        }
        /* EQ / renk / yardım ekranı açıkken analizöre tıklama o ekranı kapatır */
        if (g_pick.active || g.eq_open || g.show_help) {
            if (g_pick.active) close_picker();
            if (g.eq_open) set_eq(0);
            if (g.show_help) set_help(0);
            g.last_click = 0;
            return 0;
        }
        if (player_click(x, y)) {
            g.last_click = 0;
            return 0;
        }
        double t = now_s();
        if (t - g.last_click < 0.35) {
            g.dragging = 0;
            ReleaseCapture();
            POINT pt = {x, y};
            (void)pt;
            set_fullscreen(!g.fullscreen);
            g.last_click = 0;
            return 0;
        }
        g.last_click = t;
        /* başlık çubuğu gizliyken pencere fareyle sürüklenerek taşınır */
        if (frameless()) {
            GetCursorPos(&g.drag_cursor);
            drag_begin(g.drag_cursor);
            g.dragging = 1;
            SetCapture(h);
        }
        return 0;
    }
    case WM_MOUSEMOVE:
        if (g.edit_layout) {
            if (g.ed_drag) layout_drag((short)LOWORD(lp), (short)HIWORD(lp));
            return 0;
        }
        if (g.dragging) {
            if (!(wp & MK_LBUTTON)) {
                g.dragging = 0;
                ReleaseCapture();
                drag_end();
                return 0;
            }
            POINT c;
            GetCursorPos(&c);
            if (abs(c.x - g.drag_cursor.x) + abs(c.y - g.drag_cursor.y) < 2) return 0;
            RECT r = drag_rect(c);
            SetWindowPos(h, NULL, r.left, r.top, r.right - r.left, r.bottom - r.top, SWP_NOZORDER | SWP_NOACTIVATE);
        }
        return 0;
    case WM_MBUTTONDOWN:
        if (vol_mute_click((short)LOWORD(lp), (short)HIWORD(lp))) return 0;
        break;
    case WM_MOUSEWHEEL: {
        POINT wp_ = {(short)LOWORD(lp), (short)HIWORD(lp)}; /* ekran koordinatı */
        ScreenToClient(h, &wp_);
        if (vol_wheel(wp_.x, wp_.y, GET_WHEEL_DELTA_WPARAM(wp))) return 0;
        break;
    }
    case WM_RBUTTONUP: {
        if (g.edit_layout) return 0;
        POINT c;
        GetCursorPos(&c);
        SetForegroundWindow(h);
        SetCursor(LoadCursorW(NULL, (LPCWSTR)IDC_ARROW)); /* tam ekranda imleç gizli olabilir */
        SetTimer(h, 2, 15, NULL); /* menü açıkken de analizör çizilmeye devam etsin */
        int cmd = menu_run(h, c);
        KillTimer(h, 2);
        if (cmd == 3) {
            if (g_pick.active) close_picker();
            else open_picker();
        } else if (cmd == 2) {
            set_eq(!g.eq_open);
        } else if (cmd == 6) {
            set_help(!g.show_help);
        } else if (cmd == 7) {
            autostart_toggle();
        } else if (cmd == 4) {
            request_quit();
        } else if (cmd >= 10 && cmd < 14) {
            set_language(cmd - 10);
        } else if (cmd == 100) {
            app_select(-1);
        } else if (cmd > 100 && cmd <= 100 + g_napps) {
            app_select(cmd - 101);
        }
        update_cursor();
        return 0;
    }
    case WM_LBUTTONUP:
        g.ed_drag = 0;
        if (g.dragging) {
            g.dragging = 0;
            drag_end();
        }
        ReleaseCapture();
        return 0;
    case WM_SETCURSOR:
        if (LOWORD(lp) == HTCLIENT) {
            if (g.edit_layout) {
                POINT p;
                GetCursorPos(&p);
                ScreenToClient(h, &p);
                int e = 0;
                if (g.ed_drag) e = g.ed_edges;
                else if (lay_hit(p.x, p.y, &e) < 0) e = -1;
                SetCursor(LoadCursorW(NULL, e < 0 ? (LPCWSTR)IDC_ARROW : edge_cursor(e)));
                return TRUE;
            }
            POINT cp_;
            GetCursorPos(&cp_);
            ScreenToClient(h, &cp_);
            if (player_hot(cp_.x, cp_.y)) { /* tam ekranda da görünsün */
                SetCursor(LoadCursorW(NULL, (LPCWSTR)IDC_HAND));
                return TRUE;
            }
            update_cursor();
            return TRUE;
        }
        break;
    case WM_SYSCOMMAND:
        /* başlık çubuğuna çift tıklama / büyüt düğmesi / Win+Yukarı: Windows'un büyütmesi
           analizörü ekrana gerer; bunun yerine oranları koruyan tam ekran kullanılır */
        if ((wp & 0xFFF0) == SC_MAXIMIZE) {
            set_fullscreen(1);
            return 0;
        }
        if ((wp & 0xFFF0) == SC_RESTORE && g.fullscreen && !IsIconic(h)) {
            set_fullscreen(0);
            return 0;
        }
        break;
    case WM_APP_MAXFIX:
        ShowWindow(h, SW_RESTORE);
        set_fullscreen(1);
        return 0;
    case WM_SIZE:
        if (wp == SIZE_MAXIMIZED && !g.fullscreen) { /* başka yoldan büyütüldüyse (ör. Aero Snap) */
            PostMessageW(h, WM_APP_MAXFIX, 0, 0);
            break;
        }
        /* fallthrough */
    case WM_MOVE:
        remember_windowed();
        popups_place();
        break;
    case WM_GETMINMAXINFO: {
        MINMAXINFO *mm = (MINMAXINFO *)lp;
        mm->ptMinTrackSize.x = 200;
        mm->ptMinTrackSize.y = 120;
        return 0;
    }
    case WM_ENTERSIZEMOVE: {
        SetTimer(h, 1, 15, NULL); /* başlıktan sürükleme/boyutlandırma sırasında da çizmeye devam */
        POINT c;
        GetCursorPos(&c);
        drag_begin(c);
        return 0;
    }
    case WM_MOVING: { /* başlık çubuğundan sürükleme: alta / üste yapışma */
        if (g.fullscreen) break;
        POINT c;
        GetCursorPos(&c);
        RECT r = drag_rect(c);
        *(RECT *)lp = r;
        g.os_rect = r;
        g.os_apply = 1;
        return TRUE;
    }
    case WM_SIZING:
        g.snapped = 0; /* elle boyutlandırıldı */
        break;
    case WM_WINDOWPOSCHANGING:
        if (g.os_apply) { /* WM_MOVING'de belirlenen boyutu da uygula */
            WINDOWPOS *wpos = (WINDOWPOS *)lp;
            wpos->x = g.os_rect.left;
            wpos->y = g.os_rect.top;
            wpos->cx = g.os_rect.right - g.os_rect.left;
            wpos->cy = g.os_rect.bottom - g.os_rect.top;
            wpos->flags &= ~(SWP_NOSIZE | SWP_NOMOVE);
            g.os_apply = 0;
        }
        break;
    case WM_EXITSIZEMOVE:
        g.os_apply = 0;
        KillTimer(h, 1);
        dock_pos(); /* yükseklik değiştiyse ayrılan alanı güncelle */
        drag_end();
        return 0;
    case WM_APPBAR_CB:
        if (wp == ABN_POSCHANGED) dock_pos();
        return 0;
    case WM_ACTIVATEAPP:
        if (g_ab_reg) {
            APPBARDATA ab;
            memset(&ab, 0, sizeof ab);
            ab.cbSize = sizeof ab;
            ab.hWnd = h;
            SHAppBarMessage(ABM_ACTIVATE, &ab);
        }
        break;
    case WM_TIMER:
        render_frame();
        return 0;
    case WM_DPICHANGED: {
        if (!g.fullscreen) {
            RECT *r = (RECT *)lp;
            SetWindowPos(h, NULL, r->left, r->top, r->right - r->left, r->bottom - r->top, SWP_NOZORDER | SWP_NOACTIVATE);
        }
        return 0;
    }
    case WM_PAINT: {
        PAINTSTRUCT ps;
        BeginPaint(h, &ps);
        EndPaint(h, &ps);
        g.force_full = 1;
        render_frame();
        return 0;
    }
    case WM_ERASEBKGND:
        return 1;
    case WM_CLOSE:
        request_quit();
        return 0;
    case WM_QUERYENDSESSION:
        save_settings();
        eq_write_mode(1);
#ifdef _WIN32
        rt_stop(1);
#endif
        return TRUE;
    case WM_DESTROY:
        dock_unregister();
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

static void enable_dpi_awareness(void) {
    HMODULE u = GetModuleHandleW(L"user32.dll");
    typedef BOOL(WINAPI * SetCtx)(HANDLE);
    SetCtx f = u ? (SetCtx)(void *)GetProcAddress(u, "SetProcessDpiAwarenessContext") : NULL;
    if (f && f((HANDLE)-4)) return; /* PER_MONITOR_AWARE_V2 */
    HMODULE sh = LoadLibraryW(L"shcore.dll");
    if (sh) {
        typedef HRESULT(WINAPI * SetAw)(int);
        SetAw f2 = (SetAw)(void *)GetProcAddress(sh, "SetProcessDpiAwareness");
        if (f2 && SUCCEEDED(f2(2))) return;
    }
    SetProcessDPIAware();
}

int WINAPI WinMain(HINSTANCE inst, HINSTANCE prev, LPSTR cmd, int show) {
    (void)prev; (void)cmd; (void)show;
    { /* yönetici kipinde RQ EQ kurulumu / kaldırma (EQ penceresindeki düğmeden) */
        int arc = rqeq_admin_main(cmd);
        if (arc >= 0) return arc;
    }
    enable_dpi_awareness();
    QueryPerformanceFrequency(&g_qpf);
    timeBeginPeriod(1);
    InitializeCriticalSection(&g_audio.cs);
    CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);

    g.s = settings_load();

    /* tek kopya: ikinci açılışta uyar ve çalışan pencereyi öne getir */
    int autostarted = cmd && strstr(cmd, "--autostart") != NULL;
    HANDLE single = CreateMutexW(NULL, TRUE, L"Local\\RetroQualizer.SingleInstance");
    if (single && GetLastError() == ERROR_ALREADY_EXISTS) {
        if (autostarted) return 0; /* zaten açık: oturum açılışında uyarı gösterme */
        HWND other = FindWindowW(L"RetroQualizer", NULL);
        MessageBoxW(NULL, TR(L"RetroQualizer zaten çalışıyor."), APP_TITLE,
                    MB_OK | MB_ICONINFORMATION | MB_SETFOREGROUND | MB_TOPMOST);
        if (other) {
            if (IsIconic(other)) ShowWindow(other, SW_RESTORE);
            SetForegroundWindow(other);
        }
        return 0;
    }
    autostart_boot(autostarted);
    g.hide_titlebar = g.s.hide_titlebar;
    g.on_top = g.s.always_on_top;
    g.sp[0] = (Spectrum *)calloc(1, sizeof(Spectrum));
    g.sp[1] = (Spectrum *)calloc(1, sizeof(Spectrum));
    g_measure_dc = CreateCompatibleDC(NULL);
    g_osd_font = make_font(22, 1);
    g_help_font = make_font(16, 0);
    g_pick_font = make_font(16, 1);
    g_pick_small = make_font(13, 0);

    WNDCLASSEXW wc;
    memset(&wc, 0, sizeof wc);
    wc.cbSize = sizeof wc;
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = wndproc;
    wc.hInstance = inst;
    wc.hIcon = LoadIconW(inst, MAKEINTRESOURCEW(1));
    wc.hIconSm = (HICON)LoadImageW(inst, MAKEINTRESOURCEW(1), IMAGE_ICON, GetSystemMetrics(SM_CXSMICON),
                                   GetSystemMetrics(SM_CYSMICON), 0);
    wc.hCursor = LoadCursorW(NULL, (LPCWSTR)IDC_ARROW);
    wc.hbrBackground = (HBRUSH)GetStockObject(BLACK_BRUSH);
    wc.lpszClassName = L"RetroQualizer";
    RegisterClassExW(&wc);

    WNDCLASSEXW pc = wc; /* açılır pencereler */
    pc.style = 0;
    pc.lpfnWndProc = popup_proc;
    pc.hIcon = pc.hIconSm = NULL;
    pc.lpszClassName = L"RetroQualizerPopup";
    RegisterClassExW(&pc);
    pc.lpfnWndProc = menu_proc; /* sağ tık menüsü */
    pc.lpszClassName = L"RetroQualizerMenu";
    RegisterClassExW(&pc);

    /* kaydedilmiş konum hâlâ bir monitörde mi? (monitör çıkarılmış olabilir) */
    int cw = g.s.window_w, ch = g.s.window_h, cx, cy;
    POINT probe = {g.s.window_x + 40, g.s.window_y + 10};
    if (g.s.has_pos && MonitorFromPoint(probe, MONITOR_DEFAULTTONULL)) {
        cx = g.s.window_x;
        cy = g.s.window_y;
    } else {
        RECT wa;
        SystemParametersInfoW(SPI_GETWORKAREA, 0, &wa, 0);
        cx = wa.left + ((wa.right - wa.left) - cw) / 2;
        cy = wa.top + ((wa.bottom - wa.top) - ch) / 2;
        if (cx < wa.left) cx = wa.left;
        if (cy < wa.top) cy = wa.top;
    }
    g.win_x = cx; g.win_y = cy; g.win_w = cw; g.win_h = ch;
    RECT r = {cx, cy, cx + cw, cy + ch};
    DWORD style = windowed_style() & ~WS_VISIBLE;
    adjust_rect(&r, style);
    g.hwnd = CreateWindowExW(0, wc.lpszClassName, APP_TITLE, style, r.left, r.top, r.right - r.left, r.bottom - r.top,
                             NULL, NULL, inst, NULL);
    if (!g.hwnd) return 1;

#ifdef _WIN32
    /* kaynak seçimi kaldırıldı: her zaman sistemin tüm sesi */
    g.s.app_src[0] = 0; /* açılışta kaynak her zaman Sistem */
#endif
#ifdef _WIN32
    if (g.s.route_on) { /* sanal kablo: Windows çıkışını kabloya al, EQ'yu RQ uygular */
        rt_apply();
        if (g_rt_err == 1) g.s.route_on = 0; /* kablo kaldırılmış */
    }
#endif
    open_source(SRC_LOOPBACK, 0); /* her açılışta sistem sesi (kullanıcı kuralı) */
    if (autostarted) g.src_retry_until = now_s() + 120; /* Windows açılırken ses hizmeti geç hazır olabilir */
    ShowWindow(g.hwnd, SW_SHOW);
    set_client_rect(cx, cy, cw, ch, 1); /* DPI ölçeği uygulandıktan sonra tam istemci boyutu */
    if (g.on_top) set_on_top(1);
    if (g.s.eq_on) eq_schedule(); /* kayıtlı EQ'yu sisteme yeniden uygula */
    if (g.s.dock) { /* yalnızca kenara yapışık açıldıysa yer ayır */
        POINT c;
        GetCursorPos(&c);
        drag_begin(c); /* tam genişlik + kenar = yapışık algılanır */
        if (g.snapped) dock_on(g.snapped == 2 ? ABE_TOP : ABE_BOTTOM);
    }
    if (g.s.start_fullscreen) set_fullscreen(1);
    g.last_frame = now_s();

    /* Dikey senkron: DWM birleştiricisinin her ekran yenilemesinde (vblank) bir kare.
       Uyku tabanlı 60 fps zamanlaması ekran yenilemesiyle faz kaydırıp kare atlatır
       (takılma); DwmFlush ile kareler tam yenileme anına hizalanır. */
    HMODULE dwm = LoadLibraryW(L"dwmapi.dll");
    typedef HRESULT(WINAPI * DwmFlushFn)(void);
    DwmFlushFn dwm_flush = dwm ? (DwmFlushFn)(void *)GetProcAddress(dwm, "DwmFlush") : NULL;
    int refresh = 60, vsync_skip = 0;
    double refresh_checked = 0;

    MSG m;
    double next = now_s();
    for (;;) {
        while (PeekMessageW(&m, NULL, 0, 0, PM_REMOVE)) {
            if (m.message == WM_QUIT) goto out;
            TranslateMessage(&m);
            DispatchMessageW(&m);
        }
        double t0 = now_s();
        if (t0 - refresh_checked > 1.0) { /* pencere başka monitöre geçmiş olabilir */
            refresh_checked = t0;
            HDC dc = GetDC(g.hwnd);
            int hz = GetDeviceCaps(dc, VREFRESH);
            ReleaseDC(g.hwnd, dc);
            refresh = hz > 1 ? hz : 60;
        }
        /* fps ayarı ekran tazelemesinden düşükse her k'inci vblank'te çiz */
        int every = (int)floor((double)refresh / g.s.fps + 0.5);
        if (every < 1) every = 1;
        if (vsync_skip <= 0) {
            render_frame();
            vsync_skip = every;
        }
        vsync_skip--;

        int synced = 0;
        if (dwm_flush && !IsIconic(g.hwnd)) {
            double a = now_s();
            synced = SUCCEEDED(dwm_flush()) && now_s() - a > 0.0005;
        }
        if (synced) {
            next = now_s();
            continue;
        }
        /* yedek: DWM yoksa / simge durumundaysa zamanlayıcıyla sınırla */
        vsync_skip = 0;
        double period = 1.0 / g.s.fps;
        next += period;
        double t = now_s();
        if (next < t - period) next = t; /* geride kaldıysa yakala */
        double wait = next - t;
        if (wait > 0.002) MsgWaitForMultipleObjects(0, NULL, FALSE, (DWORD)((wait - 0.001) * 1000), QS_ALLINPUT);
        while (now_s() < next) {
            if (GetQueueStatus(QS_ALLINPUT)) break;
            Sleep(0);
        }
    }
out:
    xvol_unregister();
    audio_stop(&g_audio);
    timeEndPeriod(1);
    CoUninitialize();
    return 0;
}
#elif defined(RQ_MAC)
#include "mac_main.inc"
#else
#include "linux_main.inc"
#endif
