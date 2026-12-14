/* ======================================================================
 * Mac: tek SDL penceresi (boyutlandırılabilir). Windows'taki gibi pencere modu +
 * tam ekran (F11 / Cmd+F / Cmd+Ctrl+F), W = başlık çubuğu, U = her zaman üstte.
 * Açılır ekranlar (Görünüm / Yardım) pencerenin içine çizilen katmanlardır.
 * ====================================================================== */
typedef struct {
    SDL_Window *win;
    SDL_Renderer *ren;
    SDL_Texture *tex;
    Uint32 id;
    int ox, w, h, rot, pw, ph;
} LxOut;
typedef struct {
    int W, H;             /* tuval = pencerenin iç alanı */
    int nout;
    LxOut o[2];
    Buf out;              /* ekrana giden son görüntü (analizör + katmanlar) */
    int mx, my;
    double mouse_t;
    int cap;
    RECT pop[3];
    double pop_sc[3];
    int menu, menu_x, menu_y, menu_hot;
    int cursor_shown;
    int pop_dx[3], pop_dy[3]; /* açılır ekranların ortadan kaydırılması (boş yerden sürükleyerek) */
    int drag, drag_mx, drag_my, drag_ox, drag_oy; /* drag: sürüklenen ekran + 1 */
    int wdrag, wd_gx, wd_gy, wd_wx, wd_wy; /* başlıksız pencereyi elle taşıma */
    double fs_t;          /* son tam ekran geçişi: geçiş sırasındaki boyutlar pencere boyutu sayılmaz */
} LxState;
static LxState g_lx = {.cap = -1, .menu_hot = -1, .cursor_shown = -1};
static int lx_present(int full);
static int g_presented = 1; /* son kare ekrana basıldı mı (basılmadıysa döngü kendisi bekler) */

static int frameless(void) { return g.hide_titlebar && !g.fullscreen; }

static void client_screen_rect(int *x, int *y, int *w, int *h) {
    SDL_Window *wn = g_lx.o[0].win;
    if (!wn) { *x = g.win_x; *y = g.win_y; *w = g.win_w; *h = g.win_h; return; }
    SDL_GetWindowPosition(wn, x, y);
    SDL_GetWindowSize(wn, w, h);
}
static void set_client_rect(int x, int y, int w, int h, int move) {
    SDL_Window *wn = g_lx.o[0].win;
    if (!wn || g.fullscreen) return;
    if (move) SDL_SetWindowPosition(wn, x, y);
    SDL_SetWindowSize(wn, w, h);
}
static void remember_windowed(void) {
    SDL_Window *wn = g_lx.o[0].win;
    if (!wn || g.fullscreen || now_s() - g_lx.fs_t < 1.5) return;
    Uint32 f = SDL_GetWindowFlags(wn);
    if (f & (SDL_WINDOW_MINIMIZED | SDL_WINDOW_MAXIMIZED | SDL_WINDOW_FULLSCREEN | SDL_WINDOW_FULLSCREEN_DESKTOP)) return;
    int x, y, w, h;
    client_screen_rect(&x, &y, &w, &h);
    if (w >= 50 && h >= 50) { g.win_x = x; g.win_y = y; g.win_w = w; g.win_h = h; }
}
static void update_cursor(void) {
    int show = !g.fullscreen || g_lx.menu || g_pick.active || g.eq_open || g.show_help || g.edit_layout ||
               now_s() - g_lx.mouse_t < 3.0;
    if (show != g_lx.cursor_shown) {
        SDL_ShowCursor(show ? SDL_ENABLE : SDL_DISABLE);
        g_lx.cursor_shown = show;
    }
}
static void set_fullscreen(int on) {
    SDL_Window *wn = g_lx.o[0].win;
    if (on == g.fullscreen || !wn) return;
    if (on) {
        remember_windowed();
        g.s.fs_zoom = 1.0;
        int d = SDL_GetWindowDisplayIndex(wn);
        SDL_Rect r;
        if (d >= 0 && SDL_GetDisplayBounds(d, &r) == 0) SetRect(&g.fs_mon, r.x, r.y, r.x + r.w, r.y + r.h);
        g.fullscreen = 1;
        g_lx.fs_t = now_s();
        SDL_SetWindowFullscreen(wn, SDL_WINDOW_FULLSCREEN_DESKTOP);
    } else {
        g.fullscreen = 0;
        g_lx.fs_t = now_s();
        SDL_SetWindowFullscreen(wn, 0);
        SDL_SetWindowBordered(wn, g.hide_titlebar ? SDL_FALSE : SDL_TRUE);
        SDL_SetWindowSize(wn, g.win_w, g.win_h);
        SDL_SetWindowPosition(wn, g.win_x, g.win_y);
    }
    g.force_full = 1;
    update_cursor();
}
static void set_titlebar_hidden(int hidden) {
    g.hide_titlebar = hidden;
    if (g.fullscreen || !g_lx.o[0].win) return;
    SDL_SetWindowBordered(g_lx.o[0].win, hidden ? SDL_FALSE : SDL_TRUE);
}
static void set_on_top(int on) {
    g.on_top = on;
    if (g_lx.o[0].win) SDL_SetWindowAlwaysOnTop(g_lx.o[0].win, on ? SDL_TRUE : SDL_FALSE);
}
