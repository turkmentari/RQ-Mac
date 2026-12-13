#ifdef RQ_MAC
/* Mac: yardım 2 sütun; EQ, ses kaynağı ve Windows'a özgü satırlar yok, Ctrl yerine Cmd */
#define HELP_COLS 2
static int help_skip(int i) {
    static const wchar_t *const skip[] = {L"S   ", L"E   ", L"                             (RQ", L"Ekranın altına", L"D ",
                                          L"                             analizörün", L"Açılır", NULL};
    for (int k = 0; skip[k]; k++)
        if (!wcsncmp(HELP_LINES[i], skip[k], wcslen(skip[k]))) return 1;
    return 0;
}
static const wchar_t *help_text(int i) {
    const wchar_t *l = HELP_LINES[i];
    if (!wcsncmp(l, L"F11", 3)) return TR(L"F11 / Cmd + F / Çift tık      Tam ekran aç/kapat");
    if (!wcsncmp(l, L"W   ", 4)) return TR(L"W                            Başlık çubuğunu gizle/göster");
    if (!wcsncmp(l, L"Ctrl + S", 8)) return TR(L"Cmd + S                      Ayarları kaydet (çıkışta da otomatik)");
    if (!wcsncmp(l, L"Ctrl + Z", 8)) return TR(L"Cmd + Z                      Son değişikliği geri al (5 adıma kadar)");
    if (!wcsncmp(l, L"Ctrl + Yön", 10)) return TR(L"Cmd + Yön tuşları            Pencere boyutu");
    if (!wcsncmp(l, L"Sağ tık", 7)) return TR(L"Sağ tık / Ctrl + tık         Menü: Görünüm / Yardım / Dil / Çıkış");
    return TR(l);
}
#else
/* Linux (Pi): yardım ekranı 3 sütun (1920x360'a sığsın); pencereyle ilgili satırlar yok */
#define HELP_COLS 3
static int help_skip(int i) {
    static const wchar_t *const skip[] = {L"F11", L"Esc ", L"U ", L"W ", L"Kenar", L"Ctrl + Yön", L"Fare ile",
                                          L"Ekranın altına", L"D ", L"                             analizörün",
                                          L"                             (Equalizer", L"Açılır", NULL};
    for (int k = 0; skip[k]; k++)
        if (!wcsncmp(HELP_LINES[i], skip[k], wcslen(skip[k]))) return 1;
    return 0;
}
/* Pi'de farklı anlamı olan satırlar */
static const wchar_t *help_text(int i) {
    const wchar_t *l = HELP_LINES[i];
    if (!wcsncmp(l, L"S   ", 4)) return TR(L"S                            Ses kaynağı: Giriş / Yalnız analiz / Demo");
    if (!wcsncmp(l, L"E   ", 4)) return TR(L"E                            Ekolayzer: her bant ±12 dB, çıkan sese");
    return TR(l);
}
#endif
/* gösterilecek satırlar (başlık hariç); ardışık / sütun başındaki boş satırlar atılır */
static int help_items(int *idx) {
    int n = 0;
    for (int i = 1; i < N_HELP; i++) {
        if (help_skip(i)) continue;
        int blank = !HELP_LINES[i][0];
        if (blank && (n == 0 || !HELP_LINES[idx[n - 1]][0])) continue;
        idx[n++] = i;
    }
    while (n > 0 && !HELP_LINES[idx[n - 1]][0]) n--;
    return n;
}
static void help_cols(const int *idx, int n, int *start /* HELP_COLS+1 */) {
    int per = (n + HELP_COLS - 1) / HELP_COLS, k = 0;
    for (int c = 0; c < HELP_COLS; c++) {
        while (k < n && !HELP_LINES[idx[k]][0]) k++; /* sütun boş satırla başlamasın */
        start[c] = k;
        k += per;
        if (k > n) k = n;
    }
    start[HELP_COLS] = n;
}
static void help_size(int *w, int *h) {
    int idx[N_HELP], st[HELP_COLS + 1], lh = line_h(g_help_font), mw = 0, rows = 0;
    int n = help_items(idx);
    help_cols(idx, n, st);
    for (int i = 0; i < n; i++) {
        int tw = text_size(g_help_font, help_text(idx[i])).cx;
        if (tw > mw) mw = tw;
    }
    for (int c = 0; c < HELP_COLS; c++)
        if (st[c + 1] - st[c] > rows) rows = st[c + 1] - st[c];
    *w = HELP_COLS * mw + (HELP_COLS - 1) * 36 + 40;
    *h = lh * (rows + 2) + 24;
}
static void help_draw(Dib *d, const Theme *th) {
    int idx[N_HELP], st[HELP_COLS + 1], lh = line_h(g_help_font), mw = 0;
    int n = help_items(idx);
    help_cols(idx, n, st);
    for (int i = 0; i < n; i++) {
        int tw = text_size(g_help_font, help_text(idx[i])).cx;
        if (tw > mw) mw = tw;
    }
    fill_rect(&d->b, 0, 0, d->b.w, d->b.h, px(rgb3(6, 6, 6)));
    draw_text(d->dc, g_help_font, 20, 12, TR(HELP_LINES[0]), th->label);
    for (int c = 0; c < HELP_COLS; c++)
        for (int k = st[c]; k < st[c + 1]; k++)
            draw_text(d->dc, g_help_font, 20 + c * (mw + 36), 12 + (k - st[c] + 2) * lh, help_text(idx[k]),
                      rgb3(200, 200, 200));
}
