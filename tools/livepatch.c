/*
 * WynlandOS - livepatch: one file's new contents inside a packed live image
 * (tools/livepack.c), as a small patch for a stick already written.
 *
 *   livepatch <stick.img> <new file> <out.patch> <block>-<block> ...
 *
 * The ranges are the file's own 4 KB blocks in the root file system, in
 * order (debugfs "stat"). The file keeps its size (pad it), so nothing else
 * of the file system changes. A piece packed anew takes as many sectors as
 * the old one: the others stay where they are. The patch: records of u64
 * place on the stick, u32 length, the old bytes, the new ones
 * (tools/stickpatch.py checks the first and writes the second).
 */
#define main livepack_main
#include "livepack.c"
#undef main

static int unpack(const uint8_t *s, size_t n, uint8_t *d)
{
    const uint8_t *se = s + n; uint8_t *o = d, *de = d + CHUNK;
    while (s < se) {
        const uint8_t t = *s++;
        size_t l = t >> 4, m = t & 15;
        if (l == 15) { uint8_t b; do { b = *s++; l += b; } while (b == 255); }
        if (l > (size_t)(se - s) || l > (size_t)(de - o)) return -1;
        memcpy(o, s, l); o += l; s += l;
        if (s >= se) break;
        const size_t off = s[0] | (size_t)s[1] << 8;
        s += 2;
        if (!off || off > (size_t)(o - d)) return -1;
        if (m == 15) { uint8_t b; do { b = *s++; m += b; } while (b == 255); }
        m += 4;
        if (m > (size_t)(de - o)) return -1;
        for (const uint8_t *r = o - off; m--; ) *o++ = *r++;
    }
    return o - d == CHUNK ? 0 : -1;
}

/* the longest match of some (hash chains); the first `raw` bytes literal */
static size_t pack_well(const uint8_t *src, uint8_t *dst, size_t raw)
{
    static int32_t head[1 << 16], prev[CHUNK];
    memset(head, -1, sizeof head);
    const uint8_t *anchor = src, *end = src + CHUNK;
    uint8_t *op = dst;
    size_t i = 0, in = 0;
#define H(p) ((rd32(p) * 2654435761u) >> 16)
    while (i < CHUNK - 12) {
        for (; in < i; in++) { const uint32_t h = H(src + in); prev[in] = head[h]; head[h] = (int32_t)in; }
        size_t best = 3, at = 0;
        if (i >= raw)
            for (int32_t r = head[H(src + i)], n = 64; r >= 0 && i - (size_t)r <= 65535 && n--; r = prev[r]) {
                size_t l = 0;
                while (i + l < CHUNK - 5 && src[r + l] == src[i + l]) l++;
                if (l > best) best = l, at = (size_t)r;
            }
        if (best < 4) { i++; continue; }
        op = put_seq(op, anchor, (size_t)(src + i - anchor), i - at, best);
        i += best;
        anchor = src + i;
    }
    return (size_t)(put_seq(op, anchor, (size_t)(end - anchor), 0, 0) - dst);
}

static void rec(FILE *f, uint64_t at, uint32_t n, const uint8_t *was, const uint8_t *now)
{
    fwrite(&at, 8, 1, f); fwrite(&n, 4, 1, f); fwrite(was, 1, n, f); fwrite(now, 1, n, f);
}

#define DIE(...) do { fprintf(stderr, "livepatch: " __VA_ARGS__); fputc('\n', stderr); return 1; } while (0)
int main(int argc, char **argv)
{
    if (argc < 5) DIE("<stick.img> <new file> <out.patch> <block>-<block> ...");
    FILE *in = fopen(argv[1], "rb"), *nf = fopen(argv[2], "rb");
    if (!in || !nf) DIE("a file is missing");
    static uint8_t mbr[512], hd[512];
    if (fread(mbr, 1, 512, in) != 512 || mbr[0x1CE + 4] != 0xDA) DIE("not a live image");
    const uint64_t root = (uint64_t)rd32(mbr + 0x1CE + 8) * 512;
    fseeko(in, (off_t)root, SEEK_SET);
    if (fread(hd, 1, 512, in) != 512 || memcmp(hd, "WYNPACK2", 8)) DIE("no pack");
    const uint32_t n = rd32(hd + 16), tb = (n * 8 + 511) / 512 * 512;
    uint8_t *tab = malloc(tb), *was = malloc(tb);
    if (fread(tab, 1, tb, in) != tb) DIE("no table");
    memcpy(was, tab, tb);
    fseeko(nf, 0, SEEK_END);
    const size_t len = (size_t)ftello(nf);
    rewind(nf);
    size_t cap = 0;
    uint8_t *file = calloc(1, len + 4096);
    if (fread(file, 1, len, nf) != len) DIE("short read");
    FILE *out = fopen(argv[3], "wb");
    uint8_t *d = malloc(CHUNK), *p = malloc(CHUNK + 512), *q = malloc(2 * CHUNK);
    uint64_t at = root + 512 + tb;
    for (uint32_t c = 0; c < n; c++) {
        const uint32_t z = rd32(tab + 8 * c), sec = (z + 511) / 512 * 512;
        const uint64_t lo = (uint64_t)c * CHUNK, hi = lo + CHUNK;
        size_t fo = 0;
        int touched = 0;
        for (int a = 4; a < argc; a++) {
            unsigned long b0, b1;
            if (sscanf(argv[a], "%lu-%lu", &b0, &b1) != 2 || b1 < b0) DIE("a range: %s", argv[a]);
            for (unsigned long b = b0; b <= b1; b++, fo += 4096) {
                const uint64_t w = root + (uint64_t)b * 4096;     /* (4 KB pieces may cross a chunk) */
                for (uint32_t k = 0; k < 4096 && fo + k < len; k += 512) {
                    if (w + k < lo || w + k >= hi) continue;
                    if (!touched) {
                        if (!z) DIE("piece %u is empty", c);
                        fseeko(in, (off_t)at, SEEK_SET);
                        if (fread(p, 1, sec, in) != sec) DIE("short read");
                        if (z == CHUNK) memcpy(d, p, CHUNK); else if (unpack(p, z, d)) DIE("piece %u does not unpack", c);
                        if (piece_sum(d) != rd32(tab + 8 * c + 4)) DIE("piece %u: another sum", c);
                        touched = 1;
                    }
                    if (!fo && !k && memcmp(d + (w - lo), file, 16)) DIE("block %lu does not start as the file does", b);
                    memcpy(d + (w + k - lo), file + fo + k, 512);
                }
            }
        }
        cap = fo;
        if (touched) {
            uint32_t s;
            if (z == CHUNK) { memcpy(q, d, CHUNK); s = CHUNK; }
            else {
                size_t raw = 0, step = CHUNK / 4;
                s = (uint32_t)pack_well(d, q, 0);
                if (s > sec) DIE("piece %u: %u bytes, room for %u", c, s, sec);
                while ((s + 511) / 512 * 512 != sec && step) {        /* longer, to the same sectors */
                    const uint32_t t = (uint32_t)pack_well(d, q, raw + step);
                    if (t <= sec) raw += step, s = t;
                    step /= 2;
                }
                s = (uint32_t)pack_well(d, q, raw);
                if ((s + 511) / 512 * 512 != sec) DIE("piece %u: %u bytes do not come to %u", c, s, sec);
            }
            memset(q + s, 0, sec - s);
            static uint8_t back[CHUNK];
            if (s != CHUNK && (unpack(q, s, back) || memcmp(back, d, CHUNK))) DIE("piece %u: does not come back the same", c);
            const uint32_t sum = piece_sum(d);
            memcpy(tab + 8 * c, &s, 4); memcpy(tab + 8 * c + 4, &sum, 4);
            rec(out, at, sec, p, q);
            printf("piece %u: %u bytes, were %u, at %llu\n", c, s, z, (unsigned long long)at);
        }
        at += sec;
    }
    if (len > cap) DIE("the file has %zu bytes, its blocks %zu", len, cap);
    rec(out, root + 512, tb, was, tab);
    return fclose(out) ? 1 : 0;
}
