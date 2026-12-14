/* ======================================================================
 * Mac ana döngüsü: SDL2 penceresi, klavye / fare olayları, sağ tık menüsü,
 * katmanların ekrana aktarılması (linux_main.inc'den uyarlandı)
 * ====================================================================== */
int mac_screen_permission(int ask);
int mac_sck_failed(void);
void mac_log(const char *msg);

/* ---- katmanları ekrana sığdırıp karıştır (alfa ~%95, Windows'taki gibi) ---- */
static void lx_blend_scaled(Buf *dst, const Buf *src, int dx, int dy, int dw, int dh, int alpha) {
    if (dw < 1 || dh < 1) return;
    double sx = (double)src->w / dw, sy = (double)src->h / dh;
    for (int y = 0; y < dh; y++) {
        int Y = dy + y;
        if (Y < 0 || Y >= dst->h) continue;
        int y0 = (int)(y * sy), y1 = (int)((y + 1) * sy);
        if (y1 <= y0) y1 = y0 + 1;
        if (y1 > src->h) y1 = src->h;
        uint32_t *row = dst->p + (size_t)Y * dst->w;
        for (int x = 0; x < dw; x++) {
            int X = dx + x;
            if (X < 0 || X >= dst->w) continue;
            int x0 = (int)(x * sx), x1 = (int)((x + 1) * sx);
            if (x1 <= x0) x1 = x0 + 1;
            if (x1 > src->w) x1 = src->w;
            unsigned r = 0, g_ = 0, b = 0, n = 0;
            for (int j = y0; j < y1; j++) {
                const uint32_t *s = src->p + (size_t)j * src->w;
                for (int i = x0; i < x1; i++, n++) {
                    r += (s[i] >> 16) & 255;
                    g_ += (s[i] >> 8) & 255;
                    b += s[i] & 255;
                }
            }
            if (!n) continue;
            r /= n; g_ /= n; b /= n;
            uint32_t d = row[X];
            int dr = (d >> 16) & 255, dg = (d >> 8) & 255, db = d & 255;
            dr += ((int)r - dr) * alpha / 255;
            dg += ((int)g_ - dg) * alpha / 255;
            db += ((int)b - db) * alpha / 255;
            row[X] = ((uint32_t)dr << 16) | ((uint32_t)dg << 8) | (uint32_t)db;
        }
    }
}

/* ---- sağ tık menüsü ---- */
enum { MI_COLORS, MI_HELP, MI_SEP1, MI_TR, MI_EN, MI_DE, MI_RU, MI_SEP2, MI_EXIT, MI_N };
static const wchar_t *LX_LANGS[4] = {L"Türkçe", L"English", L"Deutsch", L"Русский"};
static int lx_menu_row(void) { return line_h(g_help_font) + 10; }
static int lx_menu_w(void) {
    int w = 0;
    for (int i = 0; i < 4; i++) {
        int t = text_size(g_help_font, LX_LANGS[i]).cx;
        if (t > w) w = t;
    }
    const wchar_t *it[3] = {TR(L"Görünüm"), TR(L"Yardım"), TR(L"Çıkış")};
    for (int i = 0; i < 3; i++) {
        int t = text_size(g_help_font, it[i]).cx;
        if (t > w) w = t;
    }
    return w + 34 + 16 + text_size(g_help_font, L"Q").cx + 20;
}
static int lx_menu_h(void) {
    int h = 12;
    for (int i = 0; i < MI_N; i++) h += (i == MI_SEP1 || i == MI_SEP2) ? 9 : lx_menu_row();
    return h;
}
static RECT lx_menu_rect(void) {
    int w = lx_menu_w(), h = lx_menu_h();
    int x = g_lx.menu_x, y = g_lx.menu_y, x0 = 0, x1 = g_lx.W;
    for (int i = 0; i < g_lx.nout; i++)
        if (x >= g_lx.o[i].ox && x < g_lx.o[i].ox + g_lx.o[i].w) { x0 = g_lx.o[i].ox; x1 = x0 + g_lx.o[i].w; }
    if (x + w > x1) x = x1 - w;
    if (y + h > g_lx.H) y = g_lx.H - h;
    if (x < x0) x = x0;
    if (y < 0) y = 0;
    RECT r = {x, y, x + w, y + h};
    return r;
}
static int lx_menu_hit(int mx, int my) {
    RECT r = lx_menu_rect();
    if (mx < r.left || mx >= r.right || my < r.top || my >= r.bottom) return -2; /* dışarıda */
    int y = r.top + 6;
    for (int i = 0; i < MI_N; i++) {
        int h = (i == MI_SEP1 || i == MI_SEP2) ? 9 : lx_menu_row();
        if (my >= y && my < y + h) return (i == MI_SEP1 || i == MI_SEP2) ? -1 : i;
        y += h;
    }
    return -1;
}
static void lx_menu_draw(Buf *b) {
    RECT r = lx_menu_rect();
    int w = r.right - r.left, h = r.bottom - r.top;
    fill_rect(b, r.left, r.top, w, h, px(rgb3(14, 14, 16)));
    rect_outline(b, r.left, r.top, w, h, px(rgb3(200, 200, 200)), 1);
    int y = r.top + 6, rh = lx_menu_row();
    const wchar_t *names[MI_N] = {TR(L"Görünüm"), TR(L"Yardım"), NULL, LX_LANGS[0], LX_LANGS[1], LX_LANGS[2], LX_LANGS[3], NULL, TR(L"Çıkış")};
    const wchar_t *keys[MI_N] = {L"T", L"H", NULL, NULL, NULL, NULL, NULL, NULL, L"Q"};
    int checked[MI_N] = {g_pick.active, g.show_help, 0, g.s.lang == 0, g.s.lang == 1, g.s.lang == 2, g.s.lang == 3, 0, 0};
    for (int i = 0; i < MI_N; i++) {
        if (i == MI_SEP1 || i == MI_SEP2) {
            fill_rect(b, r.left + 8, y + 4, w - 16, 1, px(rgb3(70, 70, 70)));
            y += 9;
            continue;
        }
        if (i == g_lx.menu_hot) fill_rect(b, r.left + 2, y, w - 4, rh, px(rgb3(45, 70, 110)));
        int ty = y + (rh - line_h(g_help_font)) / 2;
        if (checked[i]) draw_text(b, g_help_font, r.left + 10, ty, L"✓", rgb3(230, 230, 230));
        draw_text(b, g_help_font, r.left + 34, ty, names[i], rgb3(230, 230, 230));
        if (keys[i]) {
            int kw = text_size(g_help_font, keys[i]).cx;
            draw_text(b, g_help_font, r.right - 14 - kw, ty, keys[i], rgb3(150, 150, 150));
        }
        y += rh;
    }
}
static void lx_menu_cmd(int i) {
    g_lx.menu = 0;
    if (i == MI_COLORS) { if (g_pick.active) close_picker(); else open_picker(); }
    else if (i == MI_HELP) set_help(!g.show_help);
    else if (i >= MI_TR && i <= MI_RU) set_language(i - MI_TR);
    else if (i == MI_EXIT) request_quit();
}

/* tuvalin bir dikdörtgenini ilgili ekran dokularına yükle */
static void lx_upload(const Buf *b, int x, int y, int w, int h) {
    for (int i = 0; i < g_lx.nout; i++) {
        LxOut *o = &g_lx.o[i];
        int a = x > o->ox ? x : o->ox, z = x + w < o->ox + o->w ? x + w : o->ox + o->w;
        if (z <= a || h <= 0) continue;
        SDL_Rect r = {a - o->ox, y, z - a, h};
        SDL_UpdateTexture(o->tex, &r, b->p + (size_t)y * b->w + a, b->w * 4);
    }
}
static void lx_flip(void) {
    for (int i = 0; i < g_lx.nout; i++) {
        LxOut *o = &g_lx.o[i];
        SDL_RenderClear(o->ren);
        if (!o->rot) {
            SDL_RenderCopy(o->ren, o->tex, NULL, NULL);
        } else { /* dikey panel: yatay görüntüyü 90° çevirerek bas */
            SDL_Rect d = {(o->pw - o->w) / 2, (o->ph - o->h) / 2, o->w, o->h};
            SDL_RenderCopyEx(o->ren, o->tex, NULL, &d, o->rot, NULL, SDL_FLIP_NONE);
        }
        SDL_RenderPresent(o->ren);
    }
}

/* ekran kartı yolu: segment tamponlarının dokuları (sahne değişince yeniden yüklenir) */
typedef struct { const Buf *b; SDL_Texture *t; int w, h, gen; } GTex;
static GTex g_gtex[16];
static SDL_Texture *gpu_tex(const Buf *b) {
    SDL_Renderer *ren = g_lx.o[0].ren;
    GTex *e = NULL;
    for (int i = 0; i < 16; i++)
        if (g_gtex[i].b == b) { e = &g_gtex[i]; break; }
    if (!e)
        for (int i = 0; i < 16; i++)
            if (!g_gtex[i].b) { e = &g_gtex[i]; break; }
    if (!e) return NULL;
    if (!e->t || e->w != b->w || e->h != b->h) {
        if (e->t) SDL_DestroyTexture(e->t);
        e->t = SDL_CreateTexture(ren, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_STATIC, b->w, b->h);
        e->w = b->w;
        e->h = b->h;
        e->gen = -1;
    }
    e->b = b;
    if (e->t && e->gen != g_gpu_scene_gen) {
        /* tamponların alfa baytı 0: toplamalı (ADD) karışımda görünsün diye tam opak yüklenir */
        size_t n = (size_t)b->w * b->h;
        uint32_t *tmp = (uint32_t *)malloc(n * 4);
        if (tmp) {
            for (size_t i = 0; i < n; i++) tmp[i] = b->p[i] | 0xFF000000u;
            SDL_UpdateTexture(e->t, NULL, tmp, b->w * 4);
            free(tmp);
        }
        e->gen = g_gpu_scene_gen;
    }
    return e->t;
}
static void gpu_tex_reset(void) { /* renderer yeniden kurulunca */
    for (int i = 0; i < 16; i++) {
        if (g_gtex[i].t) SDL_DestroyTexture(g_gtex[i].t);
        memset(&g_gtex[i], 0, sizeof g_gtex[i]);
    }
}
static void lx_flip_gpu(void) {
    LxOut *o = &g_lx.o[0];
    SDL_RenderClear(o->ren);
    SDL_RenderCopy(o->ren, o->tex, NULL, NULL);
    double kx = (double)o->pw / (o->w > 0 ? o->w : 1), ky = (double)o->ph / (o->h > 0 ? o->h : 1);
    for (int i = 0; i < g_gbn; i++) {
        const GBlit *b = &g_gb[i];
        SDL_Texture *t = gpu_tex(b->src);
        if (!t) continue;
        SDL_SetTextureBlendMode(t, b->add ? SDL_BLENDMODE_ADD : SDL_BLENDMODE_NONE);
        int sw = b->w, sh = b->h;
        if (b->sx + sw > b->src->w) sw = b->src->w - b->sx;
        if (b->sy + sh > b->src->h) sh = b->src->h - b->sy;
        if (sw <= 0 || sh <= 0) continue;
        SDL_Rect sr = {b->sx, b->sy, sw, sh};
        SDL_Rect dr = {(int)lround(b->dx * kx), (int)lround(b->dy * ky), (int)lround(sw * kx), (int)lround(sh * ky)};
        SDL_RenderCopy(o->ren, t, &sr, &dr);
    }
    SDL_RenderPresent(o->ren);
}

/* 1: ekrana basıldı, 0: hiçbir şey değişmedi (sessizlikte boşa çizim yok) */
static int lx_present(int full) {
    /* katman yoksa analizör tamponu doğrudan, yalnızca değişen alanlarıyla gönderilir
       (zayıf kartlarda, ör. Pi Zero 2 W, bellek trafiğini birkaç kat azaltır) */
    static int had_overlay = 1;
    int overlay = g_lx.menu || g_helpw.hwnd || g_pickw.hwnd || g_eqw.hwnd;
    if (!overlay && g_gpu_frame) {
        static GBlit last[sizeof g_gb / sizeof g_gb[0]];
        static int lastn = -1, last_gen = -1;
        for (int i = 0; i < 3; i++) SetRectEmpty(&g_lx.pop[i]);
        int up = 0;
        if (full || had_overlay || g_gpu_upfull || g_sc.rebuilt) {
            lx_upload(&g.scr.b, 0, 0, g.scr.b.w, g.scr.b.h);
            up = 1;
        } else {
            for (int i = 0; i < g_gpu_upn; i++) {
                RECT d = g_gpu_up[i];
                lx_upload(&g.scr.b, d.left, d.top, d.right - d.left, d.bottom - d.top);
                up = 1;
            }
        }
        had_overlay = 0;
        /* görüntü yarım saniyedir hiç değişmiyorsa (sessizlik) ekrana basma: döngü bekler. Müzik çalarken
           aynı kalan tek tük kareler yine basılır, yoksa dikey senkron ritmi bozulup akıcılık düşer */
        static int same;
        if (!up && lastn == g_gbn && last_gen == g_gpu_scene_gen && !memcmp(last, g_gb, sizeof(GBlit) * (size_t)g_gbn)) {
            if (++same >= 30) return 0;
        } else
            same = 0;
        memcpy(last, g_gb, sizeof(GBlit) * (size_t)g_gbn);
        lastn = g_gbn;
        last_gen = g_gpu_scene_gen;
        lx_flip_gpu();
        return 1;
    }
    if (!overlay) {
        for (int i = 0; i < 3; i++) SetRectEmpty(&g_lx.pop[i]);
        if (full || had_overlay || g_sc.rebuilt) {
            lx_upload(&g.scr.b, 0, 0, g.scr.b.w, g.scr.b.h);
        } else {
            for (int i = 0; i < g_sc.np; i++) {
                RECT d = g_sc.p[i].dirty;
                lx_upload(&g.scr.b, d.left, d.top, d.right - d.left, d.bottom - d.top);
            }
        }
        had_overlay = 0;
        lx_flip();
        return 1;
    }
    had_overlay = 1;
    Buf *o = &g_lx.out;
    if (o->w != g_lx.W || o->h != g_lx.H) buf_alloc(o, g_lx.W, g_lx.H);
    memcpy(o->p, g.scr.b.p, (size_t)o->w * o->h * 4);
    PopWin *pw[3] = {&g_helpw, &g_pickw, &g_eqw};
    int order[3] = {2, 1, 0}; /* yardım en üstte */
    for (int k = 0; k < 3; k++) {
        int i = order[k];
        PopWin *p = pw[i];
        SetRectEmpty(&g_lx.pop[i]);
        if (!p->hwnd || !p->dib.b.p) continue;
        int w = p->dib.b.w, h = p->dib.b.h;
        int aw = g_lx.o[0].w; /* pencereler ilk ekranda açılır */
        double sc = fmin(*popwin_scale(p), fmin((double)(aw - 16) / w, (double)(g_lx.H - 6) / h));
        int dw = (int)(w * sc + 0.5), dh = (int)(h * sc + 0.5);
        int x = (aw - dw) / 2 + g_lx.pop_dx[i], y = (g_lx.H - dh) / 2 + g_lx.pop_dy[i];
        /* ekrandan tamamen çıkmasın: en az 60 px görünür kalsın */
        if (x > aw - 60) x = aw - 60;
        if (x + dw < 60) x = 60 - dw;
        if (y > g_lx.H - 40) y = g_lx.H - 40;
        if (y < 0) y = 0;
        SetRect(&g_lx.pop[i], x, y, x + dw, y + dh);
        g_lx.pop_sc[i] = sc;
        lx_blend_scaled(o, &p->dib.b, x, y, dw, dh, 242);
    }
    if (g_lx.menu) lx_menu_draw(o);
    lx_upload(o, 0, 0, o->w, o->h);
    lx_flip();
    return 1;
}

/* ---- fare ---- */
static int lx_pop_at(int x, int y) {
    int order[3] = {0, 1, 2}; /* yardım üstte */
    PopWin *pw[3] = {&g_helpw, &g_pickw, &g_eqw};
    for (int k = 0; k < 3; k++) {
        int i = order[k];
        POINT p = {x, y};
        if (pw[i]->hwnd && PtInRect(&g_lx.pop[i], p)) return i;
    }
    return -1;
}
static void lx_pop_mouse(int i, UINT msg, int x, int y, WPARAM wp) {
    double sc = g_lx.pop_sc[i] > 0 ? g_lx.pop_sc[i] : 1;
    int cx = (int)((x - g_lx.pop[i].left) / sc), cy = (int)((y - g_lx.pop[i].top) / sc);
    if (i == 1) picker_mouse_event(msg, cx, cy, wp);
    else if (i == 2) eq_mouse_event(msg, cx, cy, wp);
}
static WPARAM lx_mk(void) {
    WPARAM wp = 0;
    Uint32 b = SDL_GetMouseState(NULL, NULL);
    if (b & SDL_BUTTON_LMASK) wp |= MK_LBUTTON;
    if (b & SDL_BUTTON_RMASK) wp |= MK_RBUTTON;
    if (SDL_GetModState() & KMOD_SHIFT) wp |= MK_SHIFT;
    if (SDL_GetModState() & KMOD_CTRL) wp |= MK_CONTROL;
    return wp;
}

static void lx_mouse_down(int button, int x, int y) {
    if (g_lx.menu) {
        int it = lx_menu_hit(x, y);
        if (it >= 0) lx_menu_cmd(it);
        else if (it == -2) g_lx.menu = 0;
        return;
    }
    int pi = lx_pop_at(x, y);
    if (pi >= 0) {
        if (button == SDL_BUTTON_LEFT) {
            /* yardım her yerinden, Görünüm ve EQ boş (siyah) yerlerinden tutulup taşınır */
            double sc = g_lx.pop_sc[pi] > 0 ? g_lx.pop_sc[pi] : 1;
            int cx = (int)((x - g_lx.pop[pi].left) / sc), cy = (int)((y - g_lx.pop[pi].top) / sc);
            if (pi == 0 || (pi == 1 && !picker_hit(cx, cy)) || (pi == 2 && !eq_hit(cx, cy))) {
                g_lx.drag = pi + 1;
                g_lx.drag_mx = x; g_lx.drag_my = y;
                g_lx.drag_ox = g_lx.pop_dx[pi]; g_lx.drag_oy = g_lx.pop_dy[pi];
                return;
            }
            g_lx.cap = pi;
            lx_pop_mouse(pi, WM_LBUTTONDOWN, x, y, lx_mk() | MK_LBUTTON);
        } else if (button == SDL_BUTTON_RIGHT) {
            lx_pop_mouse(pi, WM_RBUTTONDOWN, x, y, lx_mk());
        }
        return;
    }
    if (button == SDL_BUTTON_RIGHT) {
        if (g.edit_layout) return;
        g_lx.menu = 1;
        g_lx.menu_x = x;
        g_lx.menu_y = y;
        g_lx.menu_hot = -1;
        return;
    }
    if (button != SDL_BUTTON_LEFT) return;
    if (g.edit_layout) {
        int e = 0, c = lay_hit(x, y, &e);
        if (c >= 0) {
            g.ed_drag = 1;
            g.ed_chan = c;
            g.ed_edges = e;
            g.ed_start.x = x;
            g.ed_start.y = y;
            g.ed_rect0 = lay_px(c);
        }
        return;
    }
    /* EQ / renk / yardım açıkken analizöre tıklama o ekranı kapatır */
    if (g_pick.active) close_picker();
    if (g.eq_open) set_eq(0);
    if (g.show_help) set_help(0);
    if (frameless()) { /* başlıksız pencere: analizörden tutup taşı */
        g_lx.wdrag = 1; /* wd_gx/gy: tıklanan noktanın pencere içi konumu (nokta); taşırken imlecin altında kalır */
        SDL_GetWindowPosition(g_lx.o[0].win, &g_lx.wd_wx, &g_lx.wd_wy);
        SDL_CaptureMouse(SDL_TRUE);
    }
}
static void lx_mouse_up(int button, int x, int y) {
    if (button == SDL_BUTTON_LEFT) {
        if (g_lx.wdrag) { g_lx.wdrag = 0; SDL_CaptureMouse(SDL_FALSE); remember_windowed(); }
        g_lx.drag = 0;
        if (g_lx.cap >= 0) lx_pop_mouse(g_lx.cap, WM_LBUTTONUP, x, y, lx_mk() & ~(WPARAM)MK_LBUTTON);
        g_lx.cap = -1;
        g.ed_drag = 0;
    }
}
static void lx_mouse_move(int x, int y) {
    if (g_lx.menu) {
        int it = lx_menu_hit(x, y);
        g_lx.menu_hot = it >= 0 ? it : -1;
        return;
    }
    if (g_lx.wdrag) return; /* pencere taşıma olay döngüsünde (nokta koordinatıyla) */
    if (g_lx.drag) {
        int i = g_lx.drag - 1;
        g_lx.pop_dx[i] = g_lx.drag_ox + x - g_lx.drag_mx;
        g_lx.pop_dy[i] = g_lx.drag_oy + y - g_lx.drag_my;
        return;
    }
    if (g.edit_layout) {
        if (g.ed_drag) layout_drag(x, y);
        return;
    }
    int pi = g_lx.cap >= 0 ? g_lx.cap : lx_pop_at(x, y);
    if (pi >= 0) lx_pop_mouse(pi, WM_MOUSEMOVE, x, y, lx_mk());
}
static void lx_wheel(int x, int y, int dy) {
    int pi = lx_pop_at(x, y);
    if (pi == 1 && dy && g_pick.active) { /* Görünüm: satır üstünde teker = - / + */
        double sc = g_lx.pop_sc[1] > 0 ? g_lx.pop_sc[1] : 1;
        if (picker_wheel((int)((x - g_lx.pop[1].left) / sc), (int)((y - g_lx.pop[1].top) / sc), dy)) picker_apply();
        return;
    }
    if (pi == 2 && dy) eq_mouse_event(WM_MOUSEWHEEL, (int)((x - g_lx.pop[2].left) / g_lx.pop_sc[2]),
                                      (int)((y - g_lx.pop[2].top) / g_lx.pop_sc[2]),
                                      lx_mk() | ((WPARAM)(uint16_t)(short)(dy > 0 ? 120 : -120) << 16));
}

/* ---- klavye: SDL tuşu -> Windows sanal tuş kodu ---- */
static int lx_vk(SDL_Keycode k) {
    if (k >= SDLK_a && k <= SDLK_z) return 'A' + (k - SDLK_a);
    if (k >= SDLK_0 && k <= SDLK_9) return '0' + (k - SDLK_0);
    switch (k) {
    case SDLK_LEFT: return VK_LEFT;
    case SDLK_RIGHT: return VK_RIGHT;
    case SDLK_UP: return VK_UP;
    case SDLK_DOWN: return VK_DOWN;
    case SDLK_PAGEUP: return VK_PRIOR;
    case SDLK_PAGEDOWN: return VK_NEXT;
    case SDLK_ESCAPE: return VK_ESCAPE;
    case SDLK_RETURN: case SDLK_KP_ENTER: return VK_RETURN;
    case SDLK_BACKSPACE: return VK_BACK;
    case SDLK_DELETE: return VK_DELETE;
    case SDLK_F1: return VK_F1;
    case SDLK_F11: return VK_F11;
    case SDLK_KP_0: return VK_NUMPAD0;
    case SDLK_KP_1: return VK_NUMPAD1;
    case SDLK_KP_2: return VK_NUMPAD2;
    case SDLK_KP_3: return VK_NUMPAD3;
    case SDLK_KP_4: return VK_NUMPAD4;
    case SDLK_KP_5: return VK_NUMPAD5;
    case SDLK_KP_6: return VK_NUMPAD6;
    case SDLK_KP_7: return VK_NUMPAD7;
    }
    return 0;
}

/* pencere dokusu: tuval = pencerenin iç alanı (piksel) */
static void lx_out_setup(int i) {
    LxOut *o = &g_lx.o[i];
    SDL_GetRendererOutputSize(o->ren, &o->pw, &o->ph);
    if (o->pw < 1) o->pw = 1;
    if (o->ph < 1) o->ph = 1;
    o->rot = 0;
    o->w = o->pw;
    o->h = o->ph;
    if (o->tex) SDL_DestroyTexture(o->tex);
    o->tex = SDL_CreateTexture(o->ren, SDL_PIXELFORMAT_RGB888, SDL_TEXTUREACCESS_STREAMING, o->w, o->h);
}
static void lx_canvas(void) {
    g_lx.o[0].ox = 0;
    g_lx.W = g_lx.o[0].w;
    g_lx.H = g_lx.o[0].h;
    if (getenv("RQ_DEBUG")) fprintf(stderr, "canvas %dx%d fs=%d\n", g_lx.W, g_lx.H, g.fullscreen);
    if (g.fullscreen) { /* tam ekran alanı = pencerenin şimdiki yeri ve boyutu (ekran koordinatı) */
        int x, y;
        SDL_GetWindowPosition(g_lx.o[0].win, &x, &y);
        SetRect(&g.fs_mon, x, y, x + g_lx.W, y + g_lx.H);
    }
    remember_windowed();
    g.force_full = 1;
}
static void lx_map(Uint32 wid, int *x, int *y) {
    (void)wid;
    LxOut *o = &g_lx.o[0];
    int ww, wh;
    SDL_GetWindowSize(o->win, &ww, &wh);
    if (ww > 0 && wh > 0 && (ww != o->w || wh != o->h)) { /* nokta -> piksel */
        *x = *x * o->w / ww;
        *y = *y * o->h / wh;
    }
}
/* başlıksız pencere: analizörü sürükleyince pencere taşınır, kenarlardan boyutlandırılır */
static SDL_HitTestResult lx_hit(SDL_Window *w, const SDL_Point *p, void *ud) {
    (void)ud;
    if (!g.hide_titlebar || g.fullscreen || g_lx.menu || g_pick.active || g.eq_open || g.show_help || g.edit_layout)
        return SDL_HITTEST_NORMAL;
    int ww, wh;
    SDL_GetWindowSize(w, &ww, &wh);
    const int e = 6;
    int l = p->x < e, r = p->x >= ww - e, t = p->y < e, b = p->y >= wh - e;
    if (t && l) return SDL_HITTEST_RESIZE_TOPLEFT;
    if (t && r) return SDL_HITTEST_RESIZE_TOPRIGHT;
    if (b && l) return SDL_HITTEST_RESIZE_BOTTOMLEFT;
    if (b && r) return SDL_HITTEST_RESIZE_BOTTOMRIGHT;
    if (t) return SDL_HITTEST_RESIZE_TOP;
    if (b) return SDL_HITTEST_RESIZE_BOTTOM;
    if (l) return SDL_HITTEST_RESIZE_LEFT;
    if (r) return SDL_HITTEST_RESIZE_RIGHT;
    /* iç alan sistemin sürükleme alanı değil: çift tık (tam ekran) bize gelsin, taşıma elle (lx_win_drag) */
    return SDL_HITTEST_NORMAL;
}
static int lx_open_outputs(void) {
    g_lx.nout = 1;
    g_lx_dual = 0;
    LxOut *o = &g_lx.o[0];
    int w = g.s.window_w > 100 ? g.s.window_w : 1280, h = g.s.window_h > 60 ? g.s.window_h : 360;
    int x = SDL_WINDOWPOS_CENTERED, y = SDL_WINDOWPOS_CENTERED;
    if (g.s.has_pos) { /* kayıtlı yer hâlâ bir ekranda mı? */
        for (int d = 0; d < SDL_GetNumVideoDisplays(); d++) {
            SDL_Rect r;
            if (SDL_GetDisplayBounds(d, &r) == 0 && g.s.window_x + 40 >= r.x && g.s.window_x + 40 < r.x + r.w &&
                g.s.window_y + 10 >= r.y && g.s.window_y + 10 < r.y + r.h) {
                x = g.s.window_x;
                y = g.s.window_y;
            }
        }
    }
    Uint32 fl = SDL_WINDOW_SHOWN | SDL_WINDOW_RESIZABLE | (g.hide_titlebar ? SDL_WINDOW_BORDERLESS : 0);
    o->win = SDL_CreateWindow("RQ", x, y, w, h, fl);
    if (!o->win) {
        fprintf(stderr, "RetroQualizer: pencere acilamadi: %s\n", SDL_GetError());
        return 0;
    }
    SDL_SetWindowMinimumSize(o->win, 200, 80);
    SDL_SetWindowHitTest(o->win, lx_hit, NULL);
    o->id = SDL_GetWindowID(o->win);
    o->ren = SDL_CreateRenderer(o->win, -1, SDL_RENDERER_ACCELERATED | SDL_RENDERER_PRESENTVSYNC);
    if (!o->ren) o->ren = SDL_CreateRenderer(o->win, -1, SDL_RENDERER_SOFTWARE);
    if (!o->ren) {
        fprintf(stderr, "RetroQualizer: renderer: %s\n", SDL_GetError());
        return 0;
    }
    SDL_GetWindowPosition(o->win, &g.win_x, &g.win_y);
    SDL_GetWindowSize(o->win, &g.win_w, &g.win_h);
    lx_out_setup(0);
    lx_canvas();
    return 1;
}

/* sistem sesi: ekran kaydı izni yoksa analizör sessiz kalır, ara ara uyarı + yeniden deneme */
static int g_mac_noperm;
static void mac_audio_start(void) {
    if (audio_open(&g_audio, SRC_LOOPBACK)) {
        g_mac_noperm = 0;
    } else {
        g_mac_noperm = 1;
        g_audio.kind = SRC_LOOPBACK; /* demo değil: sahte barlar gösterme */
        g_audio.last_write = -100;
    }
    g.s.source = SRC_LOOPBACK;
    reconfigure();
}
static void mac_audio_tick(void) {
    static double next;
    double t = now_s();
    if (t < next) return;
    next = t + 3.0;
    if (g_mac_noperm) {
        osd(L"%ls", TR(L"EKRAN KAYDI IZNI GEREKLI"));
        static int tries;
        if (++tries % 2 == 0) mac_audio_start(); /* 6 sn'de bir yeniden dene (izin sonradan verilmiş olabilir) */
    } else if (mac_sck_failed()) {
        mac_audio_start(); /* akış durmuş (ekran değişti vb.): yeniden aç */
    }
}

int main(int argc, char **argv) {
    (void)argc; (void)argv;
    /* macOS'ta "C" yerelinde swprintf Türkçe harfte (Ç, İ, Ş...) hata verip yazıyı boş/eski bırakıyor:
       Görünüm başlığı kutucuk çıkıyordu, bilgi yazısı önceki mesajda kalıyordu. UTF-8 karakter yereli. */
    if (!setlocale(LC_CTYPE, "UTF-8") && !setlocale(LC_CTYPE, "en_US.UTF-8")) setlocale(LC_CTYPE, "C.UTF-8");
    SDL_SetHint(SDL_HINT_VIDEO_MAC_FULLSCREEN_SPACES, "0"); /* F11: anında tam ekran (Spaces animasyonu yok) */
    SDL_SetHint(SDL_HINT_MAC_CTRL_CLICK_EMULATE_RIGHT_CLICK, "1");
    SDL_SetHint(SDL_HINT_MOUSE_FOCUS_CLICKTHROUGH, "1");
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO | SDL_INIT_EVENTS) != 0) {
        fprintf(stderr, "RetroQualizer: SDL_Init: %s\n", SDL_GetError());
        return 1;
    }
    g.s = settings_load();
    fonts_init();
    g.sp[0] = (Spectrum *)calloc(1, sizeof(Spectrum));
    g.sp[1] = (Spectrum *)calloc(1, sizeof(Spectrum));
    g_osd_font = make_font(22, 1);
    g_help_font = make_font(16, 0);
    g_pick_font = make_font(16, 1);
    g_pick_small = make_font(13, 0);

    g.hide_titlebar = g.s.hide_titlebar;
    if (!lx_open_outputs()) return 1;
    if (g.s.always_on_top) set_on_top(1);
    SDL_RendererInfo ri;
    int vsync = SDL_GetRendererInfo(g_lx.o[0].ren, &ri) == 0 && (ri.flags & SDL_RENDERER_PRESENTVSYNC);
    g.fullscreen = 0;
    g_lx.mouse_t = -100;
    update_cursor();
    SDL_StartTextInput();

    mac_audio_start(); /* her açılışta sistem sesi (Windows'taki kural) */
    { /* bulut denemesi: RQ_TEST_KEYS=T gibi tuşlar açılışta basılır (ör. Görünüm açık ekran görüntüsü) */
        const char *tk = getenv("RQ_TEST_KEYS");
        for (; tk && *tk; tk++) handle_key(*tk >= 'a' && *tk <= 'z' ? *tk - 32 : *tk);
    }
    if (g.s.start_fullscreen) set_fullscreen(1);
    g.last_frame = now_s();

    Settings saved = g.s;
    double save_t = now_s();
    while (!g_lx_quit) {
        SDL_Event e;
        while (SDL_PollEvent(&e)) {
            switch (e.type) {
            case SDL_QUIT:
                request_quit();
                break;
            case SDL_KEYDOWN: {
                int vk = lx_vk(e.key.keysym.sym);
                if (g_lx.menu && vk == VK_ESCAPE) { g_lx.menu = 0; break; }
                /* Mac: Cmd+F / Cmd+Ctrl+F = tam ekran (F11 dizüstünde Masaüstünü Göster'e gider) */
                if (vk == 'F' && (e.key.keysym.mod & KMOD_GUI)) { set_fullscreen(!g.fullscreen); break; }
                if (vk == 'Q' && (e.key.keysym.mod & KMOD_GUI)) { request_quit(); break; }
                if (vk) handle_key(vk);
                break;
            }
            case SDL_TEXTINPUT: {
                wchar_t w[32];
                MultiByteToWideChar(CP_UTF8, 0, e.text.text, -1, w, 32);
                for (int i = 0; w[i]; i++) handle_char(w[i]);
                break;
            }
            case SDL_MOUSEMOTION: {
                if (g_lx.wdrag) { /* başlıksız pencereyi taşı: pencere içi konum + pencerenin yeri = ekran konumu */
                    if (!frameless()) { g_lx.wdrag = 0; SDL_CaptureMouse(SDL_FALSE); break; }
                    int wx, wy;
                    SDL_GetWindowPosition(g_lx.o[0].win, &wx, &wy);
                    SDL_SetWindowPosition(g_lx.o[0].win, wx + e.motion.x - g_lx.wd_gx, wy + e.motion.y - g_lx.wd_gy);
                    break;
                }
                int x = e.motion.x, y = e.motion.y;
                lx_map(e.motion.windowID, &x, &y);
                g_lx.mx = x; g_lx.my = y;
                g_lx.mouse_t = now_s();
                lx_mouse_move(x, y);
                break;
            }
            case SDL_MOUSEBUTTONDOWN: {
                int x = e.button.x, y = e.button.y;
                g_lx.wd_gx = x; /* nokta: pencere taşıma başlarsa kullanılır */
                g_lx.wd_gy = y;
                lx_map(e.button.windowID, &x, &y);
                g_lx.mouse_t = now_s();
                if (e.button.button == SDL_BUTTON_LEFT && e.button.clicks == 2 && !g_lx.menu && lx_pop_at(x, y) < 0 &&
                    !g_pick.active && !g.show_help && !g.edit_layout) {
                    if (g_lx.wdrag) { g_lx.wdrag = 0; SDL_CaptureMouse(SDL_FALSE); }
                    set_fullscreen(!g.fullscreen); /* Windows'taki gibi çift tık = tam ekran */
                    break;
                }
                lx_mouse_down(e.button.button, x, y);
                break;
            }
            case SDL_MOUSEBUTTONUP: {
                int x = e.button.x, y = e.button.y;
                lx_map(e.button.windowID, &x, &y);
                lx_mouse_up(e.button.button, x, y);
                break;
            }
            case SDL_MOUSEWHEEL: {
                g_lx.mouse_t = now_s();
                /* teker yukarı = artır (doğal kaydırma açıksa yön geri çevrilir); trackpad küçük adımlarla birikir */
                static double acc;
                double dy = e.wheel.preciseY;
                if (e.wheel.direction == SDL_MOUSEWHEEL_FLIPPED) dy = -dy;
                acc += dy;
                double st = acc >= 1 ? floor(acc) : acc <= -1 ? ceil(acc) : 0;
                if (!st) break;
                acc -= st;
                if (g_lx.menu || lx_pop_at(g_lx.mx, g_lx.my) >= 0 || g.edit_layout) lx_wheel(g_lx.mx, g_lx.my, (int)st);
                else mac_vol_wheel(st); /* analizör üstünde teker = sistem sesi (çentik başına %2) */
                break;
            }
            case SDL_RENDER_DEVICE_RESET:
            case SDL_RENDER_TARGETS_RESET:
                gpu_tex_reset();
                g.force_full = 1;
                break;
            case SDL_WINDOWEVENT:
                if (e.window.event == SDL_WINDOWEVENT_CLOSE) { request_quit(); break; }
                if (e.window.event == SDL_WINDOWEVENT_MOVED) remember_windowed();
                if (e.window.event == SDL_WINDOWEVENT_SIZE_CHANGED || e.window.event == SDL_WINDOWEVENT_EXPOSED) {
                    for (int i = 0; i < g_lx.nout; i++) {
                        int pw = g_lx.o[i].pw, ph = g_lx.o[i].ph;
                        SDL_GetRendererOutputSize(g_lx.o[i].ren, &pw, &ph);
                        if (pw != g_lx.o[i].pw || ph != g_lx.o[i].ph) { lx_out_setup(i); lx_canvas(); }
                    }
                    g.force_full = 1;
                }
                break;
            }
        }
        if (g_lx_quit) break;
        mac_audio_tick();
        update_cursor();
        double t0 = now_s();
        render_frame();
        { /* 5 sn'de bir kare süresi kaydı (gecikme incelemesi) */
            static double lt, last, rsum, pmax;
            static int nf;
            double t1 = now_s();
            if (last > 0 && t1 - last > pmax) pmax = t1 - last;
            last = t1;
            rsum += t1 - t0;
            nf++;
            if (t1 - lt > 5.0) {
                char m[160];
                snprintf(m, sizeof m, "ekran: %.0f fps, cizim ort %.1f ms, kare arasi en cok %.0f ms, FFT %d, vsync %d",
                         nf / (t1 - lt), rsum / nf * 1000, pmax * 1000, g.sp[0]->fft_size, vsync);
                if (lt > 0) mac_log(m);
                lt = t1; rsum = 0; nf = 0; pmax = 0;
            }
        }
        /* ayar değiştiyse birkaç saniyede bir kaydet (Windows'ta çıkışta / Ctrl+S) */
        if (now_s() - save_t > 5.0) {
            save_t = now_s();
            if (memcmp(&saved, &g.s, sizeof saved)) { save_settings(); saved = g.s; }
        }
        /* dikey senkron yoksa (ya da fps ayarı düşükse) bekle */
        double period = 1.0 / g.s.fps, used = now_s() - t0;
        if ((!vsync || g.s.fps < 55 || !g_presented) && used < period) SDL_Delay((Uint32)((period - used) * 1000));
    }
    audio_stop(&g_audio);
    SDL_Quit();
    return 0;
}
