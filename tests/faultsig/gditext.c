/* WynlandOS - GDI text under Wine: black text on white into a 32-bit DIB
 * section, three qualities (plain, greyscale AA, ClearType); for each the
 * darkest pixel and how many pixels are dark at all. ClearType text drew
 * almost invisible through the Wayland driver. Also a few pow() values.
 * Build: x86_64-w64-mingw32-gcc -O1 -o gditext.exe gditext.c -lgdi32
 */
#include <windows.h>
#include <stdio.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

/* "win": the menu's own font at DEFAULT_QUALITY drawn into a real window
   (the Wayland driver's surface), then read back from the window's DC;
   the window stays SECS seconds for a screenshot */
static LRESULT CALLBACK wp(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (m == WM_PAINT) {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(h, &ps);
        RECT r; GetClientRect(h, &r);
        FillRect(dc, &r, GetStockObject(WHITE_BRUSH));
        NONCLIENTMETRICSA nm = { sizeof nm };
        SystemParametersInfoA(SPI_GETNONCLIENTMETRICS, sizeof nm, &nm, 0);
        HFONT f = CreateFontIndirectA(&nm.lfMenuFont);
        HGDIOBJ o = SelectObject(dc, f);
        SetTextColor(dc, RGB(0, 0, 0));
        SetBkMode(dc, TRANSPARENT);
        for (int i = 0; i < 6; i++) TextOutA(dc, 10, 10 + i * 20, "File Edit Search View Help", 26);
        SelectObject(dc, o); DeleteObject(f);
        EndPaint(h, &ps);
        return 0;
    }
    if (m == WM_DESTROY) { PostQuitMessage(0); return 0; }
    return DefWindowProcA(h, m, w, l);
}

static int win_test(int secs) {
    NONCLIENTMETRICSA nm = { sizeof nm };
    SystemParametersInfoA(SPI_GETNONCLIENTMETRICS, sizeof nm, &nm, 0);
    printf("  menu font %s, height %ld, quality %d\n", nm.lfMenuFont.lfFaceName, nm.lfMenuFont.lfHeight, nm.lfMenuFont.lfQuality);
    WNDCLASSA wc = { 0, wp, 0, 0, GetModuleHandleA(0), 0, LoadCursor(0, IDC_ARROW), 0, 0, "gdiwin" };
    RegisterClassA(&wc);
    HWND h = CreateWindowA("gdiwin", "gditext window", WS_OVERLAPPEDWINDOW | WS_VISIBLE, 50, 50, 400, 200, 0, 0, 0, 0);
    DWORD t0 = GetTickCount();
    MSG msg;
    int done = 0, fails = 0;
    while (GetTickCount() - t0 < (DWORD)secs * 1000) {
        while (PeekMessageA(&msg, 0, 0, 0, PM_REMOVE)) { TranslateMessage(&msg); DispatchMessageA(&msg); }
        if (!done && GetTickCount() - t0 > 2000) {
            done = 1;
            BITMAPINFO bi = { { sizeof(BITMAPINFOHEADER), 256, -128, 1, 32, BI_RGB } };
            void *bits;
            HDC mem = CreateCompatibleDC(0);
            HBITMAP bm = CreateDIBSection(mem, &bi, DIB_RGB_COLORS, &bits, 0, 0);
            SelectObject(mem, bm);
            HDC wdc = GetDC(h);
            BitBlt(mem, 0, 0, 256, 128, wdc, 0, 0, SRCCOPY);
            ReleaseDC(h, wdc);
            unsigned *px = bits, darkest = 0xFFFFFF;
            int dark = 0, mid = 0, a0 = 0;
            for (int i = 0; i < 256 * 128; i++) {
                unsigned p = px[i] & 0xFFFFFF;
                unsigned lum = ((p >> 16) & 255) + ((p >> 8) & 255) + (p & 255);
                if (lum < ((darkest >> 16) & 255) + ((darkest >> 8) & 255) + (darkest & 255)) darkest = p;
                if (lum < 3 * 96) dark++; else if (lum < 3 * 230) mid++;
                if (lum < 3 * 230 && (px[i] >> 24) == 0) a0++;
            }
            int ok = dark > 150;
            printf("  %s window: darkest %06x, %d dark, %d in between, %d text pixels with alpha 0\n",
                   ok ? "ok  " : "FAIL", darkest, dark, mid, a0);
            fails += !ok;
            DeleteObject(bm); DeleteDC(mem);
        }
        Sleep(20);
    }
    DestroyWindow(h);
    printf(fails ? "gditext window: FAILED\n" : "gditext window: passed\n");
    return fails;
}

int main(int argc, char **argv) {
    setvbuf(stdout, 0, _IONBF, 0);
    if (argc > 1 && !strcmp(argv[1], "win")) return win_test(argc > 2 ? atoi(argv[2]) : 4);
    int fails = 0;
    BITMAPINFO bi = { { sizeof(BITMAPINFOHEADER), 256, -48, 1, 32, BI_RGB } };
    const int q[3] = { NONANTIALIASED_QUALITY, ANTIALIASED_QUALITY, CLEARTYPE_QUALITY };
    const char *qn[3] = { "plain", "greyscale", "cleartype" };
    for (int k = 0; k < 3; k++) {
        void *bits;
        HDC dc = CreateCompatibleDC(0);
        HBITMAP bm = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, 0, 0);
        SelectObject(dc, bm);
        RECT r = { 0, 0, 256, 48 };
        FillRect(dc, &r, GetStockObject(WHITE_BRUSH));
        HFONT f = CreateFontA(-24, 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, 0, 0, q[k], 0, "Tahoma");
        SelectObject(dc, f);
        SetTextColor(dc, RGB(0, 0, 0));
        SetBkMode(dc, TRANSPARENT);
        TextOutA(dc, 4, 8, "File Edit Help", 14);
        GdiFlush();
        unsigned *px = bits, darkest = 0xFFFFFF;
        int dark = 0, mid = 0;
        for (int i = 0; i < 256 * 48; i++) {
            unsigned p = px[i] & 0xFFFFFF;
            unsigned lum = ((p >> 16) & 255) + ((p >> 8) & 255) + (p & 255);
            if (lum < ((darkest >> 16) & 255) + ((darkest >> 8) & 255) + (darkest & 255)) darkest = p;
            if (lum < 3 * 96) dark++;
            else if (lum < 3 * 230) mid++;
        }
        int ok = dark > 150;
        printf("  %s %-9s darkest %06x, %d dark pixels, %d in between, alpha of one %02x\n",
               ok ? "ok  " : "FAIL", qn[k], darkest, dark, mid, px[20 * 256 + 10] >> 24);
        fails += !ok;
        DeleteObject(f); DeleteObject(bm); DeleteDC(dc);
    }
    UINT st = 0, gm = 0;
    SystemParametersInfoA(SPI_GETFONTSMOOTHINGTYPE, 0, &st, 0);
    SystemParametersInfoA(SPI_GETFONTSMOOTHINGCONTRAST, 0, &gm, 0);
    printf("  smoothing type %u, contrast %u\n", st, gm);
    volatile double a = 0.5, b = 1 / 1.4;
    printf("  pow(0.5, 1/1.4) = %.6f (want 0.609507), sqrt(2) = %.6f, exp(1) = %.6f\n", pow(a, b), sqrt(a * 4), exp(a * 2));
    if (fabs(pow(a, b) - 0.609507) > 1e-5) { printf("  FAIL pow\n"); fails++; }
    printf(fails ? "gditext: %d FAILED\n" : "gditext: all passed\n", fails);
    return fails;
}
