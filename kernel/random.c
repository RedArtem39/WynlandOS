/*
 * WynlandOS - kernel random numbers.
 *
 * getrandom() used to hand out raw TSC readings and /dev/urandom zeros:
 * everything that made keys from them -- TLS session keys in curl's
 * LibreSSL, glibc's stack guard, hash seeds -- was predictable.
 *
 * A DRBG over SHA-256: each request gets H(key || counter || fresh) --
 * stretched by ChaCha20 when it wants more than 32 bytes -- and the key is
 * replaced by H(key || "rekey" || ...), so output already handed out can't
 * be recomputed from a later state.
 * "fresh" mixes in the CPU's hardware generator (RDSEED/RDRAND, present
 * on every x86-64 CPU of the last decade and in QEMU with -cpu host) and
 * the TSC on every call, so the state keeps gaining entropy.
 */
#include <wynland/random.h>
#include <wynland/sha256.h>
#include <wynland/rtc.h>
#include <wynland/spinlock.h>

static Spinlock g_random_lock = SPINLOCK_INIT("random");   /* the state below */
static uint8_t  g_key[32];
static uint64_t g_counter;
static bool     g_seeded;
static int      g_hw = -1;   /* -1 unknown, 0 none, 1 rdrand, 2 rdseed+rdrand */

static inline uint64_t rdtsc(void)
{
    uint32_t lo, hi;
    __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
    return ((uint64_t)hi << 32) | lo;
}

static void detect_hw(void)
{
    uint32_t a, b, c, d;
    __asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(1), "c"(0));
    int rdrand = (c >> 30) & 1;
    __asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(7), "c"(0));
    int rdseed = (b >> 18) & 1;
    g_hw = rdseed && rdrand ? 2 : rdrand ? 1 : 0;
}

/* one 64-bit word from the hardware generator; false if it has none or
   it keeps failing (it may, briefly, under load) */
static bool hw_word(uint64_t *out, bool seed)
{
    if (g_hw < 0) detect_hw();
    if (g_hw == 0 || (seed && g_hw < 2)) return false;
    for (int tries = 0; tries < 16; tries++) {
        uint64_t v;
        uint8_t ok;
        if (seed) __asm__ volatile("rdseed %0; setc %1" : "=r"(v), "=qm"(ok));
        else      __asm__ volatile("rdrand %0; setc %1" : "=r"(v), "=qm"(ok));
        if (ok) { *out = v; return true; }
    }
    return false;
}

/* fresh input for this call: hardware words + TSC */
static void fresh(Sha256 *c)
{
    uint64_t w[5];
    for (int i = 0; i < 4; i++) {
        if (!hw_word(&w[i], false)) w[i] = 0;
    }
    w[4] = rdtsc();
    sha256_update(c, w, sizeof(w));
}

static void seed(void)
{
    Sha256 c;
    sha256_init(&c);
    uint64_t w[16];
    for (int i = 0; i < 16; i++) {
        if (!hw_word(&w[i], true) && !hw_word(&w[i], false)) w[i] = 0;
    }
    sha256_update(&c, w, sizeof(w));
    /* without a hardware generator: timing jitter across a few hash
       rounds and the clock -- weak, but no longer a constant */
    for (int i = 0; i < 64; i++) {
        uint64_t t = rdtsc();
        sha256_update(&c, &t, sizeof(t));
    }
    uint64_t now = rtc_get_unix_time();
    sha256_update(&c, &now, sizeof(now));
    sha256_final(&c, g_key);
    g_seeded = true;
}

/* CHACHA-BEGIN: ChaCha20 (RFC 8439), one block of its stream */
#define ROTL(v, n) (((v) << (n)) | ((v) >> (32 - (n))))
#define QR(a, b, c, d) do { \
        a += b; d = ROTL(d ^ a, 16); c += d; b = ROTL(b ^ c, 12); \
        a += b; d = ROTL(d ^ a, 8);  c += d; b = ROTL(b ^ c, 7); } while (0)
static void chacha_block(const uint32_t st[16], uint32_t out[16])
{
    uint32_t x[16];
    for (int i = 0; i < 16; i++) x[i] = st[i];
    for (int r = 0; r < 10; r++) {
        QR(x[0], x[4], x[8],  x[12]); QR(x[1], x[5], x[9],  x[13]);
        QR(x[2], x[6], x[10], x[14]); QR(x[3], x[7], x[11], x[15]);
        QR(x[0], x[5], x[10], x[15]); QR(x[1], x[6], x[11], x[12]);
        QR(x[2], x[7], x[8],  x[13]); QR(x[3], x[4], x[9],  x[14]);
    }
    for (int i = 0; i < 16; i++) out[i] = x[i] + st[i];
}
/* CHACHA-END */

/* A key for this call alone, out of the state and fresh input, and the state
   moved on: what was returned can't be computed again from it. */
static void take_key(uint8_t key[32])
{
    uint64_t f = spin_lock_irqsave(&g_random_lock);
    if (!g_seeded) seed();
    Sha256 c;
    sha256_init(&c);
    sha256_update(&c, g_key, sizeof(g_key));
    sha256_update(&c, &g_counter, sizeof(g_counter));
    fresh(&c);
    sha256_final(&c, key);
    g_counter++;
    sha256_init(&c);
    sha256_update(&c, g_key, sizeof(g_key));
    sha256_update(&c, "rekey", 5);
    sha256_update(&c, &g_counter, sizeof(g_counter));
    fresh(&c);
    sha256_final(&c, g_key);
    spin_unlock_irqrestore(&g_random_lock, f);
}

/* Up to 32 bytes: the key itself. More: ChaCha20's stream under it, as Linux
   does (every 32 bytes were a hash of their own: a megabyte took a third of
   a second). */
void random_bytes(void *buf, uint64_t len)
{
    uint8_t *out = (uint8_t *)buf;
    uint32_t st[16] = { 0x61707865, 0x3320646e, 0x79622d32, 0x6b206574 }, ks[16];
    take_key((uint8_t *)&st[4]);
    if (len <= 32) {
        for (uint64_t i = 0; i < len; i++) out[i] = ((const uint8_t *)&st[4])[i];
        len = 0;
    }
    while (len > 0) {
        chacha_block(st, ks);
        if (++st[12] == 0) st[13]++;
        uint64_t n = len < sizeof ks ? len : sizeof ks;
        for (uint64_t i = 0; i < n; i++) out[i] = ((const uint8_t *)ks)[i];
        out += n;
        len -= n;
    }
    for (int i = 0; i < 16; i++) ((volatile uint32_t *)st)[i] = ((volatile uint32_t *)ks)[i] = 0;
}

uint32_t random_u32(void)
{
    uint32_t v;
    random_bytes(&v, sizeof(v));
    return v;
}
