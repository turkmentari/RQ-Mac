/* ======================================================================
 * Linux: açılır pencereler (renk / EQ / yardım) ayrı pencere değil, analizörün
 * üstüne çizilen katmanlar. Ekrana sığacak kadar küçültülüp ortalanır
 * (lx_present); fare olayları linux_main.inc'de bu katmanlara yönlendirilir.
 * ====================================================================== */
static double *popwin_scale(PopWin *pw) { return &g.s.pop_scale[pw == &g_helpw ? 0 : pw == &g_pickw ? 1 : 2]; }
static void popwin_place(PopWin *pw) { (void)pw; }
static void popwin_show(PopWin *pw, int w, int h) {
    if (pw->dib.b.w != w || pw->dib.b.h != h || !pw->dib.dc) dib_create(&pw->dib, w, h);
    pw->hwnd = (HWND)1; /* görünür */
}
static void popwin_hide(PopWin *pw) { pw->hwnd = NULL; }
static void popwin_chrome(PopWin *pw) {
    Buf *b = &pw->dib.b;
    rect_outline(b, 0, 0, b->w, b->h, px(WHITE), 2);
}
static void popwin_present(PopWin *pw) {
    if (pw->hwnd) popwin_chrome(pw);
}
static void popups_place(void) {}
