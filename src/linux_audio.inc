/* ======================================================================
 * Linux ses katmanı (SDL2; Pi'de PipeWire/PulseAudio üstünden)
 *   SRC_LOOPBACK : "GİRİŞ"  - hat girişi + Bluetooth karışımı (PipeWire'daki rq_in
 *                  boş çıkışının monitörü) yakalanır, programın EQ'sundan geçirilip
 *                  USB ses kartının çıkışına verilir; analizör EQ sonrası sesi gösterir
 *   SRC_MIC      : yalnızca analiz (çıkışa ses verilmez)
 *   SRC_DEMO     : sentetik sinyal (main.c)
 * Cihaz seçimi (isteğe bağlı ortam değişkenleri, ad içinde aranır, büyük/küçük harf duyarsız):
 *   RQ_IN  = yakalama cihazı   (varsayılan: adında "RetroQualizer" geçen, yoksa sistem varsayılanı)
 *   RQ_OUT = çıkış cihazı      (varsayılan: adında "RetroQualizer" GEÇMEYEN ilk cihaz; "none" = çıkış yok, yalnız analiz)
 *   RQ_MIC = analiz-yalnız kaynak için yakalama cihazı
 * ====================================================================== */
#define SILENCE_TIMEOUT 0.15

static double now_s(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec * 1e-9;
}

typedef struct {
    int kind;
    volatile int32_t sample_rate;
    wchar_t name[128];
    float ring[3][RING]; /* 0 = mono, 1 = sol, 2 = sağ (EQ sonrası) */
    int pos;
    volatile double last_write;
    pthread_mutex_t cs;
    SDL_AudioDeviceID cap, out;
    int passthrough;
    /* demo */
    double t0;
    uint32_t rng;
} Audio;

static Audio g_audio = {.cs = PTHREAD_MUTEX_INITIALIZER};
static int g_analyze_only; /* RQ_OUT=none: ses çıkışı ve EQ yok (Bluetooth alıcısı / analiz cihazı) */

/* ---------------- EQ: 31 biquad (1/3 oktav aralıklı; uçlarda raf filtreleri) ----------------
 * 12 bantlık EQ eğrisi (main.c'deki Catmull-Rom eğrisi) 1/12 oktav aralıklı noktalarda
 * örneklenir; 31 filtrenin kazançları bu eğriye en küçük kareler yöntemiyle oturtulur. */
#define LXEQ_N 31
static const double LXEQ_F[LXEQ_N] = {20, 25, 31.5, 40, 50, 63, 80, 100, 125, 160, 200, 250, 315, 400, 500, 630,
                                      800, 1000, 1250, 1600, 2000, 2500, 3150, 4000, 5000, 6300, 8000, 10000,
                                      12500, 16000, 20000};
typedef struct { double b0, b1, b2, a1, a2; } Biquad;
typedef struct { int on; double pre; Biquad q[LXEQ_N]; } EqCoef;
static EqCoef g_eqc[2];            /* çift tampon: ana iş parçacığı yazar, ses iş parçacığı okur */
static volatile int g_eqc_cur;     /* ses iş parçacığının kullandığı tampon */
static double g_eqz[2][LXEQ_N][2]; /* filtre durumları (kanal başına) */
static volatile float g_out_peak;  /* EQ sonrası tepe (CLIP ışığı) */

/* k. filtre: ilki alçak raf (low shelf), sonuncusu yüksek raf (high shelf), arası tepe */
static Biquad lxeq_peak_k(int k, double gain_db, double fs) {
    double A = pow(10.0, gain_db / 40.0);
    if (k == 0 || k == LXEQ_N - 1) { /* RBJ raf, S = 1 */
        double f = k == 0 ? 25.0 : 16000.0, w = 2 * M_PI * f / fs, c = cos(w), al = sin(w) / 2 * sqrt(2.0), sa = 2 * sqrt(A) * al;
        double b0, b1, b2, a0, a1, a2;
        if (k == 0) {
            b0 = A * ((A + 1) - (A - 1) * c + sa); b1 = 2 * A * ((A - 1) - (A + 1) * c); b2 = A * ((A + 1) - (A - 1) * c - sa);
            a0 = (A + 1) + (A - 1) * c + sa; a1 = -2 * ((A - 1) + (A + 1) * c); a2 = (A + 1) + (A - 1) * c - sa;
        } else {
            b0 = A * ((A + 1) + (A - 1) * c + sa); b1 = -2 * A * ((A - 1) + (A + 1) * c); b2 = A * ((A + 1) + (A - 1) * c - sa);
            a0 = (A + 1) - (A - 1) * c + sa; a1 = 2 * ((A - 1) - (A + 1) * c); a2 = (A + 1) - (A - 1) * c - sa;
        }
        Biquad b = {b0 / a0, b1 / a0, b2 / a0, a1 / a0, a2 / a0};
        return b;
    }
    const double Q = 1.2; /* geniş çan: komşu filtreler örtüşür, toplam eğri pürüzsüz olur */
    double w = 2 * M_PI * LXEQ_F[k] / fs, al = sin(w) / (2 * Q), c = cos(w);
    double a0 = 1 + al / A;
    Biquad b = {(1 + al * A) / a0, -2 * c / a0, (1 - al * A) / a0, -2 * c / a0, (1 - al / A) / a0};
    return b;
}
static double lxeq_db(const Biquad *b, double f, double fs) {
    double w = 2 * M_PI * f / fs, c1 = cos(w), s1 = sin(w), c2 = cos(2 * w), s2 = sin(2 * w);
    double nr = b->b0 + b->b1 * c1 + b->b2 * c2, ni = -(b->b1 * s1 + b->b2 * s2);
    double dr = 1 + b->a1 * c1 + b->a2 * c2, di = -(b->a1 * s1 + b->a2 * s2);
    return 10 * log10((nr * nr + ni * ni) / (dr * dr + di * di) + 1e-30);
}
/* küçük doğrusal sistem çözücü (Gauss, kısmi pivot) */
static void lxeq_solve(double A[LXEQ_N][LXEQ_N], double *x) {
    int n = LXEQ_N;
    for (int i = 0; i < n; i++) {
        int p = i;
        for (int r = i + 1; r < n; r++)
            if (fabs(A[r][i]) > fabs(A[p][i])) p = r;
        if (p != i) {
            for (int c = 0; c < n; c++) { double t = A[i][c]; A[i][c] = A[p][c]; A[p][c] = t; }
            double t = x[i]; x[i] = x[p]; x[p] = t;
        }
        double d = A[i][i];
        if (fabs(d) < 1e-12) continue;
        for (int r = i + 1; r < n; r++) {
            double k = A[r][i] / d;
            for (int c = i; c < n; c++) A[r][c] -= k * A[i][c];
            x[r] -= k * x[i];
        }
    }
    for (int i = n - 1; i >= 0; i--) {
        double s = x[i];
        for (int c = i + 1; c < n; c++) s -= A[i][c] * x[c];
        x[i] = fabs(A[i][i]) < 1e-12 ? 0 : s / A[i][i];
    }
}
/* fr/gv: hedef eğri (Hz, dB), n nokta; pre: ön kazanç dB */
static void lx_eq_set(int on, const double *fr, const double *gv, int n, double pre) {
    double fs = g_audio.sample_rate > 0 ? g_audio.sample_rate : 48000;
    EqCoef *c = &g_eqc[!g_eqc_cur];
    c->on = on;
    c->pre = pow(10.0, pre / 20.0);
    double g[LXEQ_N] = {0};
    if (on) {
        static double B[256][LXEQ_N];
        if (n > 256) n = 256;
        for (int k = 0; k < LXEQ_N; k++) { /* birim (1 dB) yanıtlar */
            Biquad b = lxeq_peak_k(k, 6.0, fs);
            for (int j = 0; j < n; j++) B[j][k] = lxeq_db(&b, fr[j], fs) / 6.0;
        }
        for (int it = 0; it < 6; it++) {
            double M[LXEQ_N][LXEQ_N], r[LXEQ_N], e[256];
            for (int j = 0; j < n; j++) {
                double resp = 0;
                for (int k = 0; k < LXEQ_N; k++) {
                    if (g[k] == 0) continue;
                    Biquad b = lxeq_peak_k(k, g[k], fs);
                    resp += lxeq_db(&b, fr[j], fs);
                }
                e[j] = gv[j] - resp;
            }
            for (int a = 0; a < LXEQ_N; a++) {
                r[a] = 0;
                for (int j = 0; j < n; j++) r[a] += B[j][a] * e[j];
                for (int b2 = 0; b2 < LXEQ_N; b2++) {
                    double s = a == b2 ? 0.02 : 0; /* hafif düzenleme: komşu filtreler birbirini yemesin */
                    for (int j = 0; j < n; j++) s += B[j][a] * B[j][b2];
                    M[a][b2] = s;
                }
            }
            lxeq_solve(M, r);
            for (int k = 0; k < LXEQ_N; k++) g[k] = clampd(g[k] + r[k], -20.0, 20.0);
        }
    }
    { double gm = 0; for (int k = 0; k < LXEQ_N; k++) if (fabs(g[k]) > gm) gm = fabs(g[k]); if (getenv("RQ_EQDEBUG")) fprintf(stderr, "eq max filter gain %.1f\n", gm); }
    for (int k = 0; k < LXEQ_N; k++) c->q[k] = lxeq_peak_k(k, g[k], fs);
    __atomic_store_n(&g_eqc_cur, !g_eqc_cur, __ATOMIC_RELEASE);
}

/* ---------------- çıkış FIFO'su (tek üretici / tek tüketici) ---------------- */
#define LXF_N 32768 /* stereo kare */
static float g_fifo[LXF_N][2];
static volatile unsigned g_fw, g_fr;
#define LXF_TARGET 1536 /* hedef gecikme (kare): ~32 ms */

static void lx_out_cb(void *ud, Uint8 *stream, int len) {
    (void)ud;
    float *o = (float *)stream;
    int frames = len / 8;
    unsigned w = __atomic_load_n(&g_fw, __ATOMIC_ACQUIRE), r = g_fr;
    unsigned fill = w - r;
    if (fill > LXF_TARGET * 4) r = w - LXF_TARGET; /* çok geride kaldık: gecikmeyi kısalt */
    for (int i = 0; i < frames; i++) {
        if (r != w) {
            o[2 * i] = g_fifo[r & (LXF_N - 1)][0];
            o[2 * i + 1] = g_fifo[r & (LXF_N - 1)][1];
            r++;
        } else {
            o[2 * i] = o[2 * i + 1] = 0;
        }
    }
    __atomic_store_n(&g_fr, r, __ATOMIC_RELEASE);
}

static void lx_cap_cb(void *ud, Uint8 *stream, int len) {
    Audio *a = (Audio *)ud;
    const float *in = (const float *)stream;
    int frames = len / 8;
    const EqCoef *c = &g_eqc[__atomic_load_n(&g_eqc_cur, __ATOMIC_ACQUIRE)];
    float pk = 0;
    unsigned w = g_fw;
    pthread_mutex_lock(&a->cs);
    for (int i = 0; i < frames; i++) {
        double v[2] = {in[2 * i], in[2 * i + 1]};
        if (c->on && a->passthrough) {
            for (int ch = 0; ch < 2; ch++) {
                double x = v[ch] * c->pre;
                for (int k = 0; k < LXEQ_N; k++) { /* DF2T */
                    const Biquad *q = &c->q[k];
                    double *z = g_eqz[ch][k];
                    double y = q->b0 * x + z[0];
                    z[0] = q->b1 * x - q->a1 * y + z[1];
                    z[1] = q->b2 * x - q->a2 * y;
                    x = y;
                }
                v[ch] = x;
            }
        }
        float l = (float)v[0], r = (float)v[1];
        float al = fabsf(l), ar = fabsf(r);
        if (al > pk) pk = al;
        if (ar > pk) pk = ar;
        a->ring[0][a->pos] = 0.5f * (l + r);
        a->ring[1][a->pos] = l;
        a->ring[2][a->pos] = r;
        a->pos = (a->pos + 1) & (RING - 1);
        if (a->passthrough) {
            g_fifo[w & (LXF_N - 1)][0] = l > 1 ? 1 : l < -1 ? -1 : l;
            g_fifo[w & (LXF_N - 1)][1] = r > 1 ? 1 : r < -1 ? -1 : r;
            w++;
        }
    }
    a->last_write = now_s();
    pthread_mutex_unlock(&a->cs);
    if (a->passthrough) {
        unsigned rd = __atomic_load_n(&g_fr, __ATOMIC_ACQUIRE);
        if (w - rd > LXF_N - 1024) w = rd + LXF_TARGET; /* çıkış durmuş: taşmasın */
        __atomic_store_n(&g_fw, w, __ATOMIC_RELEASE);
    }
    if (pk > g_out_peak) g_out_peak = pk;
}

static void ring_latest(Audio *a, int ch, float *out, int n) {
    if (now_s() - a->last_write > SILENCE_TIMEOUT) {
        memset(out, 0, n * sizeof(float));
        return;
    }
    pthread_mutex_lock(&a->cs);
    int p = (a->pos - n) & (RING - 1);
    const float *r = a->ring[ch];
    for (int i = 0; i < n; i++) out[i] = r[(p + i) & (RING - 1)];
    pthread_mutex_unlock(&a->cs);
}

static int lx_icontains(const char *h, const char *n) {
    if (!h || !n || !*n) return 0;
    size_t ln = strlen(n);
    for (; *h; h++)
        if (!strncasecmp(h, n, ln)) return 1;
    return 0;
}
/* want: aranan ad parçası (NULL = yok); avoid: adında bu geçeni seçme. -1 = cihaz yok */
static int lx_find_dev(int capture, const char *want, const char *avoid, const char **name) {
    int n = SDL_GetNumAudioDevices(capture);
    *name = NULL;
    if (want)
        for (int i = 0; i < n; i++)
            if (lx_icontains(SDL_GetAudioDeviceName(i, capture), want)) { *name = SDL_GetAudioDeviceName(i, capture); return i; }
    if (avoid)
        for (int i = 0; i < n; i++)
            if (!lx_icontains(SDL_GetAudioDeviceName(i, capture), avoid)) { *name = SDL_GetAudioDeviceName(i, capture); return i; }
    return n > 0 ? -2 : -1; /* -2: sistem varsayılanı */
}

#ifdef RQ_MAC
/* Mac: sistem sesi ScreenCaptureKit ile (mac_sck.m); EQ / ses çıkışı yok, yalnızca analiz */
int mac_sck_start(void (*cb)(void *ud, const float *l, const float *r, int frames, int rate), void *ud);
void mac_sck_stop(void);
static int g_mac_sck;
static void mac_sck_cb(void *ud, const float *l, const float *r, int frames, int rate) {
    Audio *a = (Audio *)ud;
    if (rate > 0 && rate != a->sample_rate) a->sample_rate = rate;
    pthread_mutex_lock(&a->cs);
    for (int i = 0; i < frames; i++) {
        float L = l[i], R = r ? r[i] : l[i];
        a->ring[0][a->pos] = 0.5f * (L + R);
        a->ring[1][a->pos] = L;
        a->ring[2][a->pos] = R;
        a->pos = (a->pos + 1) & (RING - 1);
    }
    a->last_write = now_s();
    pthread_mutex_unlock(&a->cs);
}
#endif
static void audio_stop(Audio *a) {
#ifdef RQ_MAC
    if (g_mac_sck) mac_sck_stop();
    g_mac_sck = 0;
#endif
    if (a->cap) SDL_CloseAudioDevice(a->cap);
    if (a->out) SDL_CloseAudioDevice(a->out);
    a->cap = a->out = 0;
}

static int audio_open(Audio *a, int kind) {
    audio_stop(a);
    a->kind = kind;
    a->pos = 0;
    a->last_write = -100;
    memset(a->ring, 0, sizeof a->ring);
    memset(g_eqz, 0, sizeof g_eqz);
    a->sample_rate = 48000;
    a->passthrough = 0;
    if (kind == SRC_DEMO) {
        wcscpy(a->name, L"Sentetik demo");
        a->t0 = now_s();
        a->rng = 7;
        return 1;
    }
#ifdef RQ_MAC
    g_analyze_only = 1;
    if (kind == SRC_LOOPBACK) {
        if (!mac_sck_start(mac_sck_cb, a)) return 0;
        g_mac_sck = 1;
        wcscpy(a->name, L"Sistem sesi");
        a->last_write = now_s(); /* sessizken de "kaynak açık" say */
        return 1;
    }
#endif
    SDL_AudioSpec want, have;
    memset(&want, 0, sizeof want);
    want.freq = 48000;
    want.format = AUDIO_F32SYS;
    want.channels = 2;
    want.samples = 512;
    want.userdata = a;
    const char *cname = NULL;
    const char *env = getenv(kind == SRC_MIC ? "RQ_MIC" : "RQ_IN");
    int ci = lx_find_dev(1, env && *env ? env : (kind == SRC_MIC ? NULL : "RetroQualizer"), NULL, &cname);
    if (ci == -1) return 0;
    want.callback = lx_cap_cb;
    a->cap = SDL_OpenAudioDevice(cname, 1, &want, &have, 0);
    if (!a->cap) return 0;
    if (kind == SRC_LOOPBACK) {
        const char *oname = NULL;
        const char *oenv = getenv("RQ_OUT");
        /* RQ_OUT=none: yalnızca analiz. Ses hiçbir yere verilmez, EQ kullanılmaz */
        g_analyze_only = oenv && (!strcasecmp(oenv, "none") || !strcmp(oenv, "-"));
        int oi = g_analyze_only ? -1 : lx_find_dev(0, oenv && *oenv ? oenv : NULL, "RetroQualizer", &oname);
        /* çıkış rq_in'in kendisi olursa ses kendine döner: öyle bir cihaz varsa açma */
        if (oi != -1 && !(oname == NULL && cname && lx_icontains(cname, "RetroQualizer"))) {
            SDL_AudioSpec ow = want, oh;
            ow.callback = lx_out_cb;
            ow.userdata = NULL;
            g_fw = g_fr = 0;
            a->out = SDL_OpenAudioDevice(oname, 0, &ow, &oh, 0);
            a->passthrough = a->out != 0;
        }
    }
    MultiByteToWideChar(CP_UTF8, 0, cname ? cname : (kind == SRC_MIC ? "Mikrofon" : "Loopback"), -1, a->name, 128);
    if (a->out) SDL_PauseAudioDevice(a->out, 0);
    SDL_PauseAudioDevice(a->cap, 0);
    return 1;
}
