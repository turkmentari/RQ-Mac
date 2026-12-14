/* Linux'ta Mac kabuğunu denemek için mac_sck.m yerine: sistem sesi yerine pembe-ish test sinyali */
#include <pthread.h>
#include <math.h>
#include <unistd.h>
#include <stdlib.h>
typedef void (*RqAudioCb)(void *ud, const float *l, const float *r, int frames, int rate);
static RqAudioCb g_cb; static void *g_ud; static volatile int g_run; static pthread_t g_th;
const char *mac_ui_lang(void) { const char *l = getenv("RQ_LANG"); return l ? l : "tr"; }
int mac_screen_permission(int ask) { (void)ask; return getenv("RQ_NOPERM") ? 0 : 1; }
int mac_sck_failed(void) { return 0; }
static void *th(void *a) {
    (void)a; float L[480], R[480]; double ph[6] = {0}; const double f[6] = {60, 250, 1000, 3000, 8000, 14000};
    while (g_run) {
        for (int i = 0; i < 480; i++) {
            double s = 0; static double t; t += 1.0 / 48000; for (int k = 0; k < 6; k++) { ph[k] += 2 * M_PI * f[k] / 48000; double env = 0.5 + 0.5 * sin(2 * M_PI * t * (0.7 + 0.53 * k) + k); s += 0.12 * env * env * sin(ph[k]); }
            L[i] = (float)s; R[i] = (float)(s * 0.5);
        }
        g_cb(g_ud, L, R, 480, 48000); usleep(10000);
    }
    return 0;
}
int mac_sck_start(RqAudioCb cb, void *ud) { if (!mac_screen_permission(1)) return 0; g_cb = cb; g_ud = ud; g_run = 1; pthread_create(&g_th, 0, th, 0); return 1; }
void mac_sck_stop(void) { if (g_run) { g_run = 0; pthread_join(g_th, 0); } }
void mac_log(const char *msg) { (void)msg; }
/* test: sistem sesi (RQ_NOVOL = ses ayarı olmayan aygıt) */
static float g_vl = 0.5f; static int g_vm;
int mac_vol_get(float *l, int *m) { if (getenv("RQ_NOVOL")) return 0; *l = g_vl; *m = g_vm; return 1; }
int mac_vol_set(float l, int m) { if (getenv("RQ_NOVOL")) return 0; if (l >= 0) g_vl = l; if (m >= 0) g_vm = m; return 1; }
