/* WynlandOS - glibc's libm as Wine's win32u uses it: the font gamma ramp
 * (pow), plus MXCSR / x87 control word as a fresh process and a fresh
 * thread see them. ClearType text drew almost invisible under Wine: its
 * blend goes through a pow()-made ramp.
 * Build: gcc -O1 -pthread -o mathtest mathtest.c -lm
 */
#include <stdio.h>
#include <math.h>
#include <stdint.h>
#include <pthread.h>

static int fails;

static void fpstate(const char *who) {
    uint32_t mx; uint16_t cw;
    __asm__ volatile("stmxcsr %0" : "=m"(mx));
    __asm__ volatile("fnstcw %0" : "=m"(cw));
    int ok = (mx & 0xFFC0) == 0x1F80 && cw == 0x037F;   /* (the 6 low bits: sticky flags) */
    printf("  %s %s: MXCSR %#x, x87 CW %#x\n", ok ? "ok  " : "FAIL", who, mx, cw);
    fails += !ok;
}

static void ramp(const char *who) {
    /* win32u/font.c: gamma = 1000 * 1200 / 1400 */
    int gamma = 1000 * 1200 / 1400, bad = 0, all255 = 1;
    unsigned char enc[256], dec[256];
    for (int i = 0; i < 256; i++) {
        enc[i] = pow(i / 255., 1000. / gamma) * 255. + .5;
        dec[i] = pow(i / 255., gamma / 1000.) * 255. + .5;
        if (enc[i] != 255) all255 = 0;
    }
    /* reference points */
    if (enc[0] != 0 || enc[255] != 255 || enc[128] < 100 || enc[128] > 115) bad++;
    if (dec[128] < 135 || dec[128] > 150) bad++;
    printf("  %s %s: encode[0,64,128,255] = %d %d %d %d, decode[128] = %d%s\n", bad ? "FAIL" : "ok  ", who,
           enc[0], enc[64], enc[128], enc[255], dec[128], all255 ? " (ALL 255)" : "");
    volatile double x = 0.5, y = 1 / 1.4;
    double p = pow(x, y);
    printf("  %s %s: pow(0.5, 1/1.4) = %.9f, exp(1) = %.9f, log(10) = %.9f\n",
           fabs(p - 0.609507) < 1e-5 ? "ok  " : "FAIL", who, p, exp(x * 2), log(x * 20));
    fails += bad + (fabs(p - 0.609507) >= 1e-5);
}

static void *thr(void *a) { (void)a; fpstate("thread"); ramp("thread"); return 0; }

int main(void) {
    setvbuf(stdout, 0, _IONBF, 0);
    fpstate("main");
    ramp("main");
    pthread_t t; pthread_create(&t, 0, thr, 0); pthread_join(t, 0);
    printf(fails ? "mathtest: %d FAILED\n" : "mathtest: all passed\n", fails);
    return fails != 0;
}
