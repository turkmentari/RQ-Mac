/*
 * RetroQualizer - Linux / Raspberry Pi katmanı: main.c'nin kullandığı Win32 türleri,
 * sabitleri ve küçük yardımcıların karşılıkları. Pencere, ses ve yazı tipi işleri
 * linux_*.inc dosyalarında (SDL2 + stb_truetype).
 */
#ifndef PLAT_LINUX_H
#define PLAT_LINUX_H

/* Mac de bu katmanı kullanır (SDL2); farkları RQ_MAC altında */
#if defined(__APPLE__) && !defined(RQ_MAC)
#define RQ_MAC
#endif

#define _GNU_SOURCE
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>
#include <wctype.h>
#include <ctype.h>
#include <math.h>
#include <stdarg.h>
#include <locale.h>
#include <unistd.h>
#include <errno.h>
#include <sys/stat.h>
#include <pthread.h>
#include <SDL.h>
#if defined(__SSE2__)
#include <emmintrin.h>
#elif defined(__ARM_NEON) || defined(__ARM_NEON__)
#include <arm_neon.h>
#endif

typedef int BOOL;
typedef unsigned int UINT;
typedef uint32_t DWORD;
typedef int32_t LONG;
typedef uint8_t BYTE;
typedef uintptr_t WPARAM;
typedef intptr_t LPARAM;
typedef uint32_t COLORREF;
typedef void *HWND;
typedef void *HDC;
typedef void *HGDIOBJ;
typedef const wchar_t *LPCWSTR;
typedef struct LFont *HFONT;
typedef struct { LONG x, y; } POINT;
typedef struct { LONG left, top, right, bottom; } RECT;
typedef struct { LONG cx, cy; } SIZE;

#define TRUE 1
#define FALSE 0
#define MAX_PATH 1024
#define RGB(r, g, b) ((COLORREF)(((BYTE)(r)) | ((uint32_t)(BYTE)(g) << 8) | ((uint32_t)(BYTE)(b) << 16)))
#define LOWORD(l) ((uint16_t)((uintptr_t)(l) & 0xffff))
#define HIWORD(l) ((uint16_t)(((uintptr_t)(l) >> 16) & 0xffff))
#define GET_WHEEL_DELTA_WPARAM(wp) ((short)HIWORD(wp))

/* fare mesajları (yalnızca açılır pencere işleyicilerine kod olarak gider) */
#define WM_MOUSEMOVE 0x0200
#define WM_LBUTTONDOWN 0x0201
#define WM_LBUTTONUP 0x0202
#define WM_RBUTTONDOWN 0x0204
#define WM_RBUTTONUP 0x0205
#define WM_MOUSEWHEEL 0x020A
#define MK_LBUTTON 0x0001
#define MK_RBUTTON 0x0002
#define MK_SHIFT 0x0004
#define MK_CONTROL 0x0008

/* sanal tuş kodları (Windows değerleri; SDL tuşları bunlara çevrilir) */
#define VK_BACK 0x08
#define VK_RETURN 0x0D
#define VK_SHIFT 0x10
#define VK_CONTROL 0x11
#define VK_ESCAPE 0x1B
#define VK_PRIOR 0x21
#define VK_NEXT 0x22
#define VK_LEFT 0x25
#define VK_UP 0x26
#define VK_RIGHT 0x27
#define VK_DOWN 0x28
#define VK_DELETE 0x2E
#define VK_NUMPAD0 0x60
#define VK_NUMPAD1 0x61
#define VK_NUMPAD2 0x62
#define VK_NUMPAD3 0x63
#define VK_NUMPAD4 0x64
#define VK_NUMPAD5 0x65
#define VK_NUMPAD6 0x66
#define VK_NUMPAD7 0x67
#define VK_F1 0x70
#define VK_F10 0x79
#define VK_F11 0x7A

#define SW_SHOWNORMAL 1
#define ShellExecuteW(a, b, c, d, e, f) ((void)0) /* Pi'de tarayıcı yok */

static inline BOOL SetRect(RECT *r, int l, int t, int rr, int b) { r->left = l; r->top = t; r->right = rr; r->bottom = b; return 1; }
static inline BOOL SetRectEmpty(RECT *r) { return SetRect(r, 0, 0, 0, 0); }
static inline BOOL PtInRect(const RECT *r, POINT p) { return p.x >= r->left && p.x < r->right && p.y >= r->top && p.y < r->bottom; }
static inline BOOL OffsetRect(RECT *r, int dx, int dy) { r->left += dx; r->right += dx; r->top += dy; r->bottom += dy; return 1; }
static inline BOOL IsRectEmpty(const RECT *r) { return r->right <= r->left || r->bottom <= r->top; }
static inline void GdiFlush(void) {}
#define SetCapture(h) ((void)(h))
#define ReleaseCapture() ((void)0)

static inline short GetKeyState(int vk) {
    SDL_Keymod m = SDL_GetModState();
    if (vk == VK_SHIFT) return (m & KMOD_SHIFT) ? (short)0x8000 : 0;
#ifdef RQ_MAC
    if (vk == VK_CONTROL) return (m & (KMOD_CTRL | KMOD_GUI)) ? (short)0x8000 : 0; /* Mac: Cmd = Ctrl */
#else
    if (vk == VK_CONTROL) return (m & KMOD_CTRL) ? (short)0x8000 : 0;
#endif
    return 0;
}

#define _snwprintf swprintf
#define _vsnwprintf vswprintf

/* UTF-8 <-> wchar_t (Linux'ta wchar_t = UTF-32) */
#define CP_UTF8 65001
static inline int MultiByteToWideChar(int cp, int fl, const char *s, int n, wchar_t *out, int outn) {
    (void)cp; (void)fl; (void)n;
    const unsigned char *p = (const unsigned char *)s;
    int k = 0;
    while (*p && k < outn - 1) {
        uint32_t c = *p++;
        int more = c >= 0xF0 ? 3 : c >= 0xE0 ? 2 : c >= 0xC0 ? 1 : 0;
        if (more) c &= 0x3F >> more;
        while (more-- > 0 && (*p & 0xC0) == 0x80) c = (c << 6) | (*p++ & 0x3F);
        out[k++] = (wchar_t)c;
    }
    if (outn > 0) out[k] = 0;
    return k + 1;
}
static inline int WideCharToMultiByte(int cp, int fl, const wchar_t *s, int n, char *out, int outn, void *a, void *b) {
    (void)cp; (void)fl; (void)n; (void)a; (void)b;
    int k = 0;
    for (; *s; s++) {
        uint32_t c = (uint32_t)*s;
        char t[4];
        int m;
        if (c < 0x80) { t[0] = (char)c; m = 1; }
        else if (c < 0x800) { t[0] = (char)(0xC0 | (c >> 6)); t[1] = (char)(0x80 | (c & 63)); m = 2; }
        else if (c < 0x10000) { t[0] = (char)(0xE0 | (c >> 12)); t[1] = (char)(0x80 | ((c >> 6) & 63)); t[2] = (char)(0x80 | (c & 63)); m = 3; }
        else { t[0] = (char)(0xF0 | (c >> 18)); t[1] = (char)(0x80 | ((c >> 12) & 63)); t[2] = (char)(0x80 | ((c >> 6) & 63)); t[3] = (char)(0x80 | (c & 63)); m = 4; }
        if (k + m >= outn) break;
        memcpy(out + k, t, m);
        k += m;
    }
    if (outn > 0) out[k] = 0;
    return k + 1;
}
static inline FILE *_wfopen(const wchar_t *path, const wchar_t *mode) {
    char p[MAX_PATH * 4], m[16];
    WideCharToMultiByte(CP_UTF8, 0, path, -1, p, sizeof p, NULL, NULL);
    WideCharToMultiByte(CP_UTF8, 0, mode, -1, m, sizeof m, NULL, NULL);
    return fopen(p, m);
}

/* arayüz dili: LANG / LC_ALL ortam değişkeninden */
#define LANG_TURKISH 0x1f
#define LANG_GERMAN 0x07
#define LANG_RUSSIAN 0x19
#define LANG_ENGLISH 0x09
#define PRIMARYLANGID(l) ((l) & 0x3ff)
#ifdef RQ_MAC
const char *mac_ui_lang(void); /* mac_sck.m: sistemin tercih ettiği dil ("tr", "en"...) */
int mac_vol_get(float *lvl, int *mute); /* mac_sck.m: varsayılan çıkışın ses düzeyi (0..1) / sessiz */
int mac_vol_set(float lvl, int mute);   /* <0: o değeri değiştirme */
void mac_log(const char *msg);           /* ~/Library/Logs/RQ.log */
#endif
static inline int GetUserDefaultUILanguage(void) {
#ifdef RQ_MAC
    const char *l = mac_ui_lang();
#else
    const char *l = getenv("LC_ALL");
    if (!l || !*l) l = getenv("LC_MESSAGES");
    if (!l || !*l) l = getenv("LANG");
#endif
    if (!l) return LANG_ENGLISH;
    if (!strncmp(l, "tr", 2)) return LANG_TURKISH;
    if (!strncmp(l, "de", 2)) return LANG_GERMAN;
    if (!strncmp(l, "ru", 2)) return LANG_RUSSIAN;
    return LANG_ENGLISH;
}

/* yazı tipi silme (scene_draw): linux_gfx.inc */
static void font_free(HFONT f);
#define DeleteObject(f) font_free(f)

/* iki ekran: sol kanal 1. ekranda, sağ kanal 2. ekranda (linux_main.inc) */
static int g_lx_dual;

/* pencere kapatma = programdan çıkış isteği */
static volatile int g_lx_quit;
#define DestroyWindow(h) ((void)(h), g_lx_quit = 1)

#endif
