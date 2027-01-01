// Copyright (c) 2026-2027 LIQUIDBULLET Studios. All rights reserved.
// Source available, not open source: LICENSE.txt in the project root says what is allowed.
// Packs a picture into a PNG on several processors at once.
//
// The rows are cut into bands of about 768 KB. Each band is filtered and compressed by itself, ends
// on a whole byte and becomes an IDAT chunk of its own, with its own check sum, so that nothing has
// to wait for anything else; only the Adler sum over all of them is put together at the end. Every
// band starts without a history and its first row looks at no row above it, which costs a few
// bytes and is what lets a reader take the bands apart again (see `bloodwidow_unpng`).
//
// The pixels come as Windows has them (blue, green, red, alpha) and are turned on the way, a row at
// a time: there is never a second copy of the picture. A picture without anything see-through is
// stored with three bytes a pixel.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <immintrin.h>

#define SIMD __attribute__((target("ssse3")))

enum {
    BAND_BYTES = 768 * 1024,
    HASH_BITS = 15,
    DEPTH = 16, GOOD = 64, CALM = 16, INSIDE = 1,
    TOKENS = 65536,
    MAX_DIST = 32768,
    MAX_MATCH = 258,
    PAD = 16,          // room in front of a row for the pixel to its left
    THREADS_MAX = 16,
    ADLER_BASE = 65521,
};

// ---------------------------------------------------------------------------
// Tables
// ---------------------------------------------------------------------------

static const uint16_t LEN_BASE[29] = {3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
static const uint8_t LEN_EXTRA[29] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
static const uint16_t DIST_BASE[30] = {1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193, 257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577};
static const uint8_t DIST_EXTRA[30] = {0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13};
static const uint8_t CL_ORDER[19] = {16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15};

static uint8_t g_len_sym[256];      // length - 3 -> 0..28
static uint8_t g_dist_sym[512];     // distance - 1 below 256, else 256 + ((distance - 1) >> 7)
static uint32_t g_crc[8][256];
static INIT_ONCE g_once = INIT_ONCE_STATIC_INIT;

static BOOL CALLBACK make_tables(PINIT_ONCE once, PVOID arg, PVOID *out) {
    (void)once; (void)arg; (void)out;
    for (int s = 0; s < 29; s++) {
        int to = s == 28 ? 258 : LEN_BASE[s] + (1 << LEN_EXTRA[s]) - 1;
        for (int l = LEN_BASE[s]; l <= to && l <= 258; l++) g_len_sym[l - 3] = (uint8_t)s;
    }
    g_len_sym[255] = 28;
    for (int s = 0; s < 30; s++) {
        int from = DIST_BASE[s] - 1, to = from + (1 << DIST_EXTRA[s]) - 1;
        for (int d = from; d <= to; d++) {
            if (d < 256) g_dist_sym[d] = (uint8_t)s;
            else g_dist_sym[256 + (d >> 7)] = (uint8_t)s;
        }
    }
    for (uint32_t i = 0; i < 256; i++) {
        uint32_t c = i;
        for (int k = 0; k < 8; k++) c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1u)));
        g_crc[0][i] = c;
    }
    for (uint32_t i = 0; i < 256; i++) for (int t = 1; t < 8; t++) g_crc[t][i] = (g_crc[t - 1][i] >> 8) ^ g_crc[0][g_crc[t - 1][i] & 255u];
    return TRUE;
}

static uint32_t crc32_of(uint32_t crc, const uint8_t *p, size_t n) {
    crc = ~crc;
    while (n >= 8) {
        uint64_t v; memcpy(&v, p, 8);
        v ^= crc;
        crc = g_crc[7][v & 255] ^ g_crc[6][(v >> 8) & 255] ^ g_crc[5][(v >> 16) & 255] ^ g_crc[4][(v >> 24) & 255]
            ^ g_crc[3][(v >> 32) & 255] ^ g_crc[2][(v >> 40) & 255] ^ g_crc[1][(v >> 48) & 255] ^ g_crc[0][v >> 56];
        p += 8; n -= 8;
    }
    while (n--) crc = (crc >> 8) ^ g_crc[0][(crc ^ *p++) & 255u];
    return ~crc;
}

SIMD static uint32_t adler32_of(uint32_t adler, const uint8_t *p, size_t n) {
    uint32_t s1 = adler & 0xffffu, s2 = adler >> 16;
    size_t blocks = n / 32;
    n -= blocks * 32;
    const __m128i tap1 = _mm_setr_epi8(32, 31, 30, 29, 28, 27, 26, 25, 24, 23, 22, 21, 20, 19, 18, 17);
    const __m128i tap2 = _mm_setr_epi8(16, 15, 14, 13, 12, 11, 10, 9, 8, 7, 6, 5, 4, 3, 2, 1);
    const __m128i zero = _mm_setzero_si128(), ones = _mm_set1_epi16(1);
    while (blocks) {
        size_t run = blocks < 5552 / 32 ? blocks : 5552 / 32;
        blocks -= run;
        __m128i v_ps = _mm_set_epi32(0, 0, 0, (int)(s1 * (uint32_t)run)), v_s2 = _mm_set_epi32(0, 0, 0, (int)s2), v_s1 = zero;
        do {
            __m128i a = _mm_loadu_si128((const __m128i *)p), b = _mm_loadu_si128((const __m128i *)(p + 16));
            v_ps = _mm_add_epi32(v_ps, v_s1);
            v_s1 = _mm_add_epi32(v_s1, _mm_sad_epu8(a, zero));
            v_s2 = _mm_add_epi32(v_s2, _mm_madd_epi16(_mm_maddubs_epi16(a, tap1), ones));
            v_s1 = _mm_add_epi32(v_s1, _mm_sad_epu8(b, zero));
            v_s2 = _mm_add_epi32(v_s2, _mm_madd_epi16(_mm_maddubs_epi16(b, tap2), ones));
            p += 32;
        } while (--run);
        v_s2 = _mm_add_epi32(v_s2, _mm_slli_epi32(v_ps, 5));
        v_s1 = _mm_add_epi32(v_s1, _mm_shuffle_epi32(v_s1, 0x4E)); v_s1 = _mm_add_epi32(v_s1, _mm_shuffle_epi32(v_s1, 0xB1));
        v_s2 = _mm_add_epi32(v_s2, _mm_shuffle_epi32(v_s2, 0x4E)); v_s2 = _mm_add_epi32(v_s2, _mm_shuffle_epi32(v_s2, 0xB1));
        s1 = (s1 + (uint32_t)_mm_cvtsi128_si32(v_s1)) % ADLER_BASE;
        s2 = (uint32_t)_mm_cvtsi128_si32(v_s2) % ADLER_BASE;
    }
    while (n--) { s1 += *p++; s2 += s1; }
    return (s2 % ADLER_BASE) << 16 | (s1 % ADLER_BASE);
}

// The sum of two stretches that follow each other, the second `len2` bytes long.
static uint32_t adler32_join(uint32_t a1, uint32_t a2, uint64_t len2) {
    uint32_t rem = (uint32_t)(len2 % ADLER_BASE), s1 = a1 & 0xffffu, s2 = (rem * s1) % ADLER_BASE;
    s1 += (a2 & 0xffffu) + ADLER_BASE - 1;
    s2 += (a1 >> 16) + (a2 >> 16) + ADLER_BASE - rem;
    if (s1 >= ADLER_BASE) s1 -= ADLER_BASE;
    if (s1 >= ADLER_BASE) s1 -= ADLER_BASE;
    if (s2 >= (uint32_t)ADLER_BASE << 1) s2 -= (uint32_t)ADLER_BASE << 1;
    if (s2 >= ADLER_BASE) s2 -= ADLER_BASE;
    return s1 | s2 << 16;
}

static void be32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v; }

// ---------------------------------------------------------------------------
// Rows
// ---------------------------------------------------------------------------

// Blue, green, red, alpha to red, green, blue (and alpha). False when a pixel is see-through and
// there is no room for that.
SIMD static bool turn_row(const uint8_t *restrict from, uint8_t *restrict to, uint32_t w, bool alpha) {
    uint32_t x = 0;
    if (alpha) {
        const __m128i order = _mm_setr_epi8(2, 1, 0, 3, 6, 5, 4, 7, 10, 9, 8, 11, 14, 13, 12, 15);
        for (; x + 4 <= w; x += 4) _mm_storeu_si128((__m128i *)(to + x * 4), _mm_shuffle_epi8(_mm_loadu_si128((const __m128i *)(from + x * 4)), order));
        for (; x < w; x++) { to[x * 4] = from[x * 4 + 2]; to[x * 4 + 1] = from[x * 4 + 1]; to[x * 4 + 2] = from[x * 4]; to[x * 4 + 3] = from[x * 4 + 3]; }
        return true;
    }
    const __m128i order = _mm_setr_epi8(2, 1, 0, 6, 5, 4, 10, 9, 8, 14, 13, 12, -1, -1, -1, -1);
    __m128i all = _mm_set1_epi8(-1);
    // Sixteen bytes are written for twelve: the row has room behind it.
    for (; x + 4 <= w; x += 4) {
        __m128i v = _mm_loadu_si128((const __m128i *)(from + x * 4));
        all = _mm_and_si128(all, v);
        _mm_storeu_si128((__m128i *)(to + x * 3), _mm_shuffle_epi8(v, order));
    }
    uint8_t last = 255;
    for (; x < w; x++) { to[x * 3] = from[x * 4 + 2]; to[x * 3 + 1] = from[x * 4 + 1]; to[x * 3 + 2] = from[x * 4]; last &= from[x * 4 + 3]; }
    return last == 255 && (_mm_movemask_epi8(_mm_cmpeq_epi8(all, _mm_set1_epi8(-1))) & 0x8888) == 0x8888;
}

// The four ways of saying a row by what is around it. `c` and `p` have the pixel to the left in
// front of them (zeros at the edge); `p` is the row above.
static void say_sub(uint8_t *restrict o, const uint8_t *c, size_t n, size_t bpp) {
    const uint8_t *l = c - bpp;
    for (size_t i = 0; i < n; i++) o[i] = (uint8_t)(c[i] - l[i]);
}

static void say_up(uint8_t *restrict o, const uint8_t *c, const uint8_t *p, size_t n) {
    for (size_t i = 0; i < n; i++) o[i] = (uint8_t)(c[i] - p[i]);
}

static void say_avg(uint8_t *restrict o, const uint8_t *c, const uint8_t *p, size_t n, size_t bpp) {
    const uint8_t *l = c - bpp;
    for (size_t i = 0; i < n; i++) o[i] = (uint8_t)(c[i] - ((l[i] + p[i]) >> 1));
}

SIMD static void say_paeth(uint8_t *restrict o, const uint8_t *c, const uint8_t *p, size_t n, size_t bpp) {
    const uint8_t *l = c - bpp, *q = p - bpp;
    size_t i = 0;
    const __m128i zero = _mm_setzero_si128();
    for (; i + 8 <= n; i += 8) {
        __m128i a = _mm_unpacklo_epi8(_mm_loadl_epi64((const __m128i *)(l + i)), zero);
        __m128i b = _mm_unpacklo_epi8(_mm_loadl_epi64((const __m128i *)(p + i)), zero);
        __m128i d = _mm_unpacklo_epi8(_mm_loadl_epi64((const __m128i *)(q + i)), zero);
        __m128i x = _mm_unpacklo_epi8(_mm_loadl_epi64((const __m128i *)(c + i)), zero);
        __m128i pa = _mm_sub_epi16(b, d), pb = _mm_sub_epi16(a, d);
        __m128i pc = _mm_abs_epi16(_mm_add_epi16(pa, pb));
        pa = _mm_abs_epi16(pa); pb = _mm_abs_epi16(pb);
        __m128i least = _mm_min_epi16(pc, _mm_min_epi16(pa, pb));
        // The left one where it is nearest, else the upper one, else the one up and to the left.
        __m128i is_a = _mm_cmpeq_epi16(least, pa), is_b = _mm_cmpeq_epi16(least, pb);
        __m128i pred = _mm_or_si128(_mm_and_si128(is_a, a), _mm_andnot_si128(is_a, _mm_or_si128(_mm_and_si128(is_b, b), _mm_andnot_si128(is_b, d))));
        _mm_storel_epi64((__m128i *)(o + i), _mm_packus_epi16(_mm_and_si128(_mm_sub_epi16(x, pred), _mm_set1_epi16(255)), zero));
    }
    for (; i < n; i++) {
        int a = l[i], b = p[i], d = q[i], pa = b - d, pb = a - d, pc = pa + pb;
        if (pa < 0) pa = -pa;
        if (pb < 0) pb = -pb;
        if (pc < 0) pc = -pc;
        o[i] = (uint8_t)(c[i] - (pa <= pb && pa <= pc ? a : pb <= pc ? b : d));
    }
}

// How much there is to say: small numbers cost little, zeros least of all.
SIMD static uint32_t weight(const uint8_t *f, size_t n) {
    __m128i sum = _mm_setzero_si128();
    size_t i = 0;
    for (; i + 16 <= n; i += 16) sum = _mm_add_epi64(sum, _mm_sad_epu8(_mm_abs_epi8(_mm_loadu_si128((const __m128i *)(f + i))), _mm_setzero_si128()));
    uint32_t s = (uint32_t)_mm_cvtsi128_si32(sum) + (uint32_t)_mm_extract_epi16(sum, 4);
    for (; i < n; i++) s += f[i] < 128 ? f[i] : 256u - f[i];
    return s;
}

// ---------------------------------------------------------------------------
// Compressing
// ---------------------------------------------------------------------------

typedef struct { uint8_t *p; uint64_t acc; uint32_t n; } Bits;

static inline void put(Bits *w, uint32_t bits, uint32_t count) { w->acc |= (uint64_t)bits << w->n; w->n += count; }

// Up to 56 bits may wait; eight bytes are written whatever there is, so the room has to be there.
static inline void pass(Bits *w) {
    memcpy(w->p, &w->acc, 8);
    uint32_t bytes = w->n >> 3;
    w->p += bytes;
    w->acc >>= bytes * 8;
    w->n &= 7;
}

static void to_byte(Bits *w) {
    pass(w);
    if (w->n) { *w->p++ = (uint8_t)w->acc; w->acc = 0; w->n = 0; }
}

typedef struct { uint32_t freq; uint16_t sym; } Leaf;

// Code lengths for `n` symbols by how often each comes, none longer than `longest`.
static void lengths_of(const uint32_t *freq, int n, int longest, uint8_t *len) {
    Leaf leaf[288];
    uint32_t a[288];
    int used = 0;
    for (int i = 0; i < n; i++) { len[i] = 0; if (freq[i]) leaf[used++] = (Leaf){freq[i], (uint16_t)i}; }
    if (used == 0) return;
    if (used == 1) { len[leaf[0].sym] = 1; return; }
    // Rarest first.
    for (int gap = used / 2; gap > 0; gap /= 2)
        for (int i = gap; i < used; i++) {
            Leaf t = leaf[i]; int j = i;
            for (; j >= gap && (leaf[j - gap].freq > t.freq || (leaf[j - gap].freq == t.freq && leaf[j - gap].sym > t.sym)); j -= gap) leaf[j] = leaf[j - gap];
            leaf[j] = t;
        }
    for (int i = 0; i < used; i++) a[i] = leaf[i].freq;
    // Moffat and Katajainen's way, in place: first the parents, then the depths.
    a[0] += a[1];
    int root = 0, next_leaf = 2;
    for (int next = 1; next < used - 1; next++) {
        if (next_leaf >= used || a[root] < a[next_leaf]) { a[next] = a[root]; a[root++] = (uint32_t)next; } else a[next] = a[next_leaf++];
        if (next_leaf >= used || (root < next && a[root] < a[next_leaf])) { a[next] += a[root]; a[root++] = (uint32_t)next; } else a[next] += a[next_leaf++];
    }
    a[used - 2] = 0;
    for (int next = used - 3; next >= 0; next--) a[next] = a[a[next]] + 1;
    int avail = 1, taken = 0, depth = 0, next = used - 1;
    root = used - 2;
    while (avail > 0) {
        while (root >= 0 && (int)a[root] == depth) { taken++; root--; }
        while (avail > taken) { a[next--] = (uint32_t)depth; avail--; }
        avail = 2 * taken; depth++; taken = 0;
    }
    // Too long ones are shortened at the cost of others.
    uint32_t count[64] = {0};
    for (int i = 0; i < used; i++) count[a[i] < 63 ? a[i] : 63]++;
    for (int i = longest + 1; i < 64; i++) count[longest] += count[i];
    uint32_t total = 0;
    for (int i = longest; i > 0; i--) total += count[i] << (longest - i);
    while (total != 1u << longest) {
        count[longest]--;
        for (int i = longest - 1; i > 0; i--) if (count[i]) { count[i]--; count[i + 1] += 2; break; }
        total--;
    }
    int at = used;
    for (int l = 1; l <= longest; l++) for (uint32_t k = count[l]; k > 0; k--) len[leaf[--at].sym] = (uint8_t)l;
}

// The codes that go with those lengths, turned around: they are written from the lowest bit.
static void codes_of(const uint8_t *len, int n, uint16_t *code) {
    uint32_t count[16] = {0}, next[16];
    for (int i = 0; i < n; i++) count[len[i]]++;
    count[0] = 0;
    uint32_t c = 0;
    for (int l = 1; l < 16; l++) { c = (c + count[l - 1]) << 1; next[l] = c; }
    for (int i = 0; i < n; i++) {
        uint32_t l = len[i], v, r = 0;
        if (!l) { code[i] = 0; continue; }
        v = next[l]++;
        for (uint32_t k = 0; k < l; k++) { r = r << 1 | (v & 1u); v >>= 1; }
        code[i] = (uint16_t)r;
    }
}

// What a thread needs to work, made once for all its bands.
typedef struct {
    uint8_t *room;                 // everything below lies in this
    uint8_t *cur, *prev;           // a row each, turned, with PAD in front
    uint8_t *tries[4];             // the row said in each of the four ways
    uint8_t *raw;                  // the band as it is compressed
    uint8_t *out;
    uint32_t *head;
    uint32_t *chain;               // for each place of the last MAX_DIST, the one before it that began alike
    uint32_t *tok;
    size_t room_bytes;
    // How many bits each code took in the block before: what a match has to beat.
    uint8_t lit_bits[288], dist_bits[32];
    // So many blocks to come are not searched for matches: the last one had none worth it. And
    // how many it will be the next time, more each time in a row.
    uint32_t bare, rest;
} Bench;

typedef struct { uint8_t *chunk; uint32_t len; uint32_t adler; uint64_t raw; } Band;

typedef struct {
    const uint8_t *px;
    uint32_t w, h, bpp, stride, band_rows, bands;
    bool alpha;
    volatile LONG next;
    volatile LONG clear;           // a see-through pixel turned up where none was expected
    volatile LONG failed;
    Band *band;
} Job;

static inline uint32_t load32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static inline uint64_t load64(const uint8_t *p) { uint64_t v; memcpy(&v, p, 8); return v; }

// Writes the bytes `from`..`to` of the band as they are.
static void stored(Bits *w, const uint8_t *raw, uint32_t from, uint32_t to) {
    do {
        uint32_t n = to - from < 65535u ? to - from : 65535u;
        put(w, 0, 3);
        to_byte(w);
        w->p[0] = (uint8_t)n; w->p[1] = (uint8_t)(n >> 8); w->p[2] = (uint8_t)~n; w->p[3] = (uint8_t)(~n >> 8);
        memcpy(w->p + 4, raw + from, n);
        w->p += 4 + n;
        from += n;
    } while (from < to);
}

// Counts the bytes `p[0..n)` into `f`. Four tables: a run of one value would otherwise wait on
// its own last count every time.
static void tally(const uint8_t *p, uint32_t n, uint32_t *f) {
    uint32_t t[3][256];
    memset(t, 0, sizeof t);
    uint32_t i = 0;
    for (; i + 4 <= n; i += 4) { f[p[i]]++; t[0][p[i + 1]]++; t[1][p[i + 2]]++; t[2][p[i + 3]]++; }
    for (; i < n; i++) f[p[i]]++;
    for (int k = 0; k < 256; k++) f[k] += t[0][k] + t[1][k] + t[2][k];
}

// Writes one block: the tokens `tok[0..n)`, which stand for the bytes `from`..`to` of the band.
// `bare`: there are no tokens, every byte stands for itself.
static void block(Bench *b, Bits *w, const uint32_t *tok, uint32_t n, uint32_t *lf, uint32_t *df, uint32_t extra, const uint8_t *raw, uint32_t from, uint32_t to, bool bare) {
    uint8_t ll[288], dl[32], all[288 + 32], cl[19];
    uint16_t lc[288], dc[32], cc[19];
    lf[256] = 1;
    // Readers want two distance codes even where one or none is used.
    if (!df[0]) df[0] = 1;
    if (!df[1]) df[1] = 1;
    lengths_of(lf, 286, 15, ll);
    lengths_of(df, 30, 15, dl);
    int nl = 286, nd = 30;
    while (nl > 257 && !ll[nl - 1]) nl--;
    while (nd > 1 && !dl[nd - 1]) nd--;
    // A code that didn't come at all would be a long one.
    for (int i = 0; i < 286; i++) b->lit_bits[i] = ll[i] ? ll[i] : 13;
    for (int i = 0; i < 30; i++) b->dist_bits[i] = dl[i] ? dl[i] : 11;
    memcpy(all, ll, (size_t)nl);
    memcpy(all + nl, dl, (size_t)nd);
    // The lengths themselves, with their repeats counted.
    uint8_t seq[288 + 32], seq_extra[288 + 32];
    uint32_t cf[19] = {0};
    int ns = 0, total = nl + nd;
    for (int i = 0; i < total;) {
        uint8_t v = all[i];
        int run = 1;
        while (i + run < total && all[i + run] == v) run++;
        i += run;
        if (v == 0) {
            while (run >= 11) { int t = run > 138 ? 138 : run; seq[ns] = 18; seq_extra[ns++] = (uint8_t)(t - 11); run -= t; }
            if (run >= 3) { seq[ns] = 17; seq_extra[ns++] = (uint8_t)(run - 3); run = 0; }
            while (run-- > 0) { seq[ns] = 0; seq_extra[ns++] = 0; }
        } else {
            seq[ns] = v; seq_extra[ns++] = 0; run--;
            while (run >= 3) { int t = run > 6 ? 6 : run; seq[ns] = 16; seq_extra[ns++] = (uint8_t)(t - 3); run -= t; }
            while (run-- > 0) { seq[ns] = v; seq_extra[ns++] = 0; }
        }
    }
    for (int i = 0; i < ns; i++) cf[seq[i]]++;
    lengths_of(cf, 19, 7, cl);
    int nc = 19;
    while (nc > 4 && !cl[CL_ORDER[nc - 1]]) nc--;
    // Is it worth it? Otherwise the bytes go out as they are.
    uint64_t bits = 3 + 5 + 5 + 4 + 3 * (uint64_t)nc + extra;
    for (int i = 0; i < 19; i++) bits += (uint64_t)cf[i] * cl[i];
    bits += 2 * (uint64_t)cf[16] + 3 * (uint64_t)cf[17] + 7 * (uint64_t)cf[18];
    for (int i = 0; i < nl; i++) bits += (uint64_t)lf[i] * ll[i];
    for (int i = 0; i < nd; i++) bits += (uint64_t)df[i] * dl[i];
    uint64_t plain = (uint64_t)(to - from) + 5 * (uint64_t)((to - from + 65534u) / 65535u);
    // Where little repeats (a photo), matches cost more than they save: every code for one makes
    // the codes of all bytes a little longer. Then the bytes go out one by one.
    // Only looked at where most tokens are single bytes anyway; and the bytes alone win a tie and
    // a little more, because they are so much quicker to find.
    if (!bare && n == to - from) {
        // Not one match: the same as bytes alone, and the next blocks needn't look either.
        b->bare = b->rest; b->rest = b->rest < 15 ? b->rest * 2 + 1 : 15;
        bare = true;
    } else if (!bare && (uint64_t)n * 4 >= (uint64_t)(to - from) * 3) {
        uint32_t bf[288] = {0}, none[32] = {0};
        tally(raw + from, to - from, bf);
        uint8_t bl[288];
        bf[256] = 1;
        lengths_of(bf, 286, 15, bl);
        uint64_t alone = 3 + 5 + 5 + 4 + 3 * 19 + 7 * 40;
        for (int i = 0; i < 257; i++) alone += (uint64_t)bf[i] * bl[i];
        if (alone <= bits + (bits >> 6)) { b->bare = b->rest; b->rest = b->rest < 15 ? b->rest * 2 + 1 : 15; block(b, w, NULL, to - from, bf, none, 0, raw, from, to, true); return; }
        b->rest = 3;
    }
    if ((bits + 7) / 8 >= plain) { stored(w, raw, from, to); return; }
    codes_of(ll, 286, lc);
    codes_of(dl, 30, dc);
    codes_of(cl, 19, cc);
    put(w, 4, 3);       // not the last block; codes of its own
    put(w, (uint32_t)(nl - 257), 5);
    put(w, (uint32_t)(nd - 1), 5);
    put(w, (uint32_t)(nc - 4), 4);
    pass(w);
    for (int i = 0; i < nc; i++) { put(w, cl[CL_ORDER[i]], 3); pass(w); }
    for (int i = 0; i < ns; i++) {
        put(w, cc[seq[i]], cl[seq[i]]);
        if (seq[i] >= 16) put(w, seq_extra[i], seq[i] == 16 ? 2 : seq[i] == 17 ? 3 : 7);
        pass(w);
    }
    if (bare) {
        // Three at a time: 45 bits at most, with the seven that may wait.
        uint32_t i = from;
        for (; i + 3 <= to; i += 3) {
            put(w, lc[raw[i]], ll[raw[i]]); put(w, lc[raw[i + 1]], ll[raw[i + 1]]); put(w, lc[raw[i + 2]], ll[raw[i + 2]]);
            pass(w);
        }
        for (; i < to; i++) { put(w, lc[raw[i]], ll[raw[i]]); pass(w); }
        n = 0;
    }
    for (uint32_t i = 0; i < n; i++) {
        uint32_t t = tok[i];
        if (t < 256) {
            put(w, lc[t], ll[t]);
        } else {
            uint32_t l = (t >> 16) & 255u, d = t & 0x7fffu, ls = g_len_sym[l], ds = d < 256 ? g_dist_sym[d] : g_dist_sym[256 + (d >> 7)];
            put(w, lc[257 + ls], ll[257 + ls]);
            put(w, l + 3 - LEN_BASE[ls], LEN_EXTRA[ls]);
            put(w, dc[ds], dl[ds]);
            put(w, d + 1 - DIST_BASE[ds], DIST_EXTRA[ds]);
        }
        pass(w);
    }
    put(w, lc[256], ll[256]);
    pass(w);
}

static inline uint32_t same(const uint8_t *a, const uint8_t *b, uint32_t most) {
    uint32_t n = 0;
    while (n + 8 <= most) {
        uint64_t x = load64(a + n) ^ load64(b + n);
        if (x) return n + ((uint32_t)__builtin_ctzll(x) >> 3);
        n += 8;
    }
    while (n < most && a[n] == b[n]) n++;
    return n;
}

static inline uint32_t slot(uint32_t v) { return (v * 0x9E3779B1u) >> (32 - HASH_BITS); }

// Remembers that the four bytes with this slot stand at `at`, and what stood there before.
#define KEEP(s, at) (chain[(at) & (MAX_DIST - 1)] = head[s], head[s] = (at))

// The longest stretch before `pos` that goes on like the one at `pos` (which begins with `v`),
// among the last `tries` places that began alike, `cand` being the latest. 0 when there is none.
static inline uint32_t seek(const uint8_t *raw, const uint32_t *chain, uint32_t cand, uint32_t pos, uint32_t v, uint32_t most, uint32_t tries, uint32_t *dist) {
    uint32_t len = 0;
    while (cand < pos && pos - cand <= MAX_DIST) {
        if (load32(raw + cand) == v && (len == 0 || raw[cand + len] == raw[pos + len])) {
            uint32_t l = 4 + same(raw + cand + 4, raw + pos + 4, most - 4);
            if (l > len) {
                len = l; *dist = pos - cand;
                if (l >= GOOD || l >= most) break;
            }
        }
        if (--tries == 0) break;
        uint32_t next = chain[cand & (MAX_DIST - 1)];
        if (next >= cand) break;
        cand = next;
    }
    return len;
}

// Compresses `raw[0..n)` to `w`, in as many blocks as it takes, and ends on a whole byte.
static void squeeze(Bench *b, Bits *w, uint32_t n) {
    const uint8_t *raw = b->raw;
    uint32_t *head = b->head, *chain = b->chain, *tok = b->tok;
    memset(head, 0xff, sizeof(uint32_t) << HASH_BITS);
    // Every band begins the same way, whichever thread has it and whatever came before: the same
    // picture always gives the same file. Before anything is known, bytes count seven bits and
    // lengths and distances as if rare.
    memset(b->lit_bits, 7, 256);
    memset(b->lit_bits + 256, 9, 32);
    memset(b->dist_bits, 6, 32);
    b->bare = 0; b->rest = 3;
    uint32_t lf[288], df[32];
    uint32_t pos = 0;
    // The first block is a short one: it shows what the codes cost here, and whether matches pay.
    // Where they didn't, a short one now and then looks whether they do by now.
    uint32_t room = TOKENS / 16, miss = 0;
    while (pos < n) {
        uint32_t from = pos, nt = 0, extra = 0;
        memset(lf, 0, sizeof lf);
        memset(df, 0, sizeof df);
        if (b->bare) {
            b->bare--;
            pos = n - pos < TOKENS ? n : pos + TOKENS;
            tally(raw + from, pos - from, lf);
            block(b, w, NULL, pos - from, lf, df, 0, raw, from, pos, true);
            continue;
        }
        while (pos < n && nt < room) {
            if (pos + 8 > n) { lf[raw[pos]]++; tok[nt++] = raw[pos++]; continue; }
            uint32_t v = load32(raw + pos), s = slot(v), cand = head[s];
            KEEP(s, pos);
            // Where nothing was found for a while, one look has to do.
            uint32_t dist = 0, len = seek(raw, chain, cand, pos, v, n - pos < MAX_MATCH ? n - pos : MAX_MATCH, miss > CALM ? 1 : DEPTH, &dist);
            // A short match can cost more than the bytes it stands for, where those are cheap.
            if (len && len < 16) {
                uint32_t ls = g_len_sym[len - 3], d = dist - 1, ds = d < 256 ? g_dist_sym[d] : g_dist_sym[256 + (d >> 7)];
                uint32_t as_match = (uint32_t)b->lit_bits[257 + ls] + LEN_EXTRA[ls] + b->dist_bits[ds] + DIST_EXTRA[ds], plain = 0;
                for (uint32_t k = 0; k < len; k++) plain += b->lit_bits[raw[pos + k]];
                if (as_match >= plain) len = 0;
            }
            if (len == 0) {
                // Where nothing has been found for a while, it looks less often.
                uint32_t step = 1 + (miss++ >> 5);
                if (step > 8) step = 8;
                if (step > room - nt) step = room - nt;
                for (uint32_t k = 0; k < step; k++) { lf[raw[pos + k]]++; tok[nt++] = raw[pos + k]; }
                pos += step;
                continue;
            }
            miss = 0;
            // One step further on there may be a longer one.
            if (len < 32 && pos + 9 <= n) {
                uint32_t v2 = load32(raw + pos + 1), s2 = slot(v2), c2 = head[s2];
                uint32_t d2 = 0, len2 = seek(raw, chain, c2, pos + 1, v2, n - pos - 1 < MAX_MATCH ? n - pos - 1 : MAX_MATCH, DEPTH, &d2);
                if (len2 > len + 1) {
                    lf[v & 255u]++; tok[nt++] = v & 255u; pos++;
                    KEEP(s2, pos);
                    len = len2; dist = d2;
                }
            }
            uint32_t ls = g_len_sym[len - 3], d = dist - 1, ds = d < 256 ? g_dist_sym[d] : g_dist_sym[256 + (d >> 7)];
            lf[257 + ls]++; df[ds]++;
            extra += LEN_EXTRA[ls] + DIST_EXTRA[ds];
            tok[nt++] = 0x80000000u | (len - 3) << 16 | d;
            // What lies inside is remembered too, thinly: the next row finds it then.
            uint32_t end = pos + len;
            if (end + 8 <= n) {
                uint32_t step = len > 64 ? 16u : INSIDE, sk;
                for (uint32_t k = pos + 1; k < end - 1; k += step) { sk = slot(load32(raw + k)); KEEP(sk, k); }
                sk = slot(load32(raw + end - 1)); KEEP(sk, end - 1);
            }
            pos = end;
        }
        block(b, w, tok, nt, lf, df, extra, raw, from, pos, false);
        room = b->rest > 3 ? TOKENS / 16 : TOKENS;
    }
    // An empty stretch of plain bytes: after it the next band begins on a whole byte.
    put(w, 0, 3);
    to_byte(w);
    w->p[0] = 0; w->p[1] = 0; w->p[2] = 0xff; w->p[3] = 0xff;
    w->p += 4;
}

// ---------------------------------------------------------------------------
// Bands
// ---------------------------------------------------------------------------

static size_t out_room(const Job *j) {
    size_t raw = (size_t)j->band_rows * j->stride;
    return raw + 5 * (raw / 65535u + 2) + 64 * (raw / TOKENS + 2) + 256;
}

static bool bench_make(Bench *b, const Job *j) {
    size_t row = PAD + (size_t)j->w * 4 + 32, raw = (size_t)j->band_rows * j->stride + 16;
    size_t head = sizeof(uint32_t) << HASH_BITS, chain = sizeof(uint32_t) * MAX_DIST, tok = sizeof(uint32_t) * TOKENS, out = out_room(j);
    b->room_bytes = 6 * row + raw + head + chain + tok + out;
    b->room = VirtualAlloc(NULL, b->room_bytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!b->room) return false;
    uint8_t *p = b->room;
    b->cur = p + PAD; p += row;
    b->prev = p + PAD; p += row;
    for (int i = 0; i < 4; i++) { b->tries[i] = p; p += row; }
    b->raw = p; p += raw;
    b->head = (uint32_t *)p; p += head;
    b->chain = (uint32_t *)p; p += chain;
    b->tok = (uint32_t *)p; p += tok;
    b->out = p;
    return true;
}

// One band, from pixels to a finished IDAT chunk.
static void band_pack(Job *j, Bench *b, uint32_t index) {
    uint32_t y0 = index * j->band_rows, y1 = y0 + j->band_rows < j->h ? y0 + j->band_rows : j->h;
    size_t n = (size_t)j->w * j->bpp, in_row = (size_t)j->w * 4;
    uint8_t *raw = b->raw;
    int last = 1;
    for (uint32_t y = y0; y < y1; y++) {
        if (!turn_row(j->px + y * in_row, b->cur, j->w, j->alpha)) { InterlockedExchange(&j->clear, 1); return; }
        if (y == y0 && j->clear) return;
        uint8_t *line = raw + (size_t)(y - y0) * j->stride;
        if (y == y0) {
            // A band's first row never looks up: the bands can be read one by one that way.
            say_sub(b->tries[0], b->cur, n, j->bpp);
            line[0] = 1;
            memcpy(line + 1, b->tries[0], n);
            last = 1;
        } else if (!memcmp(b->cur, b->prev, n)) {
            // The row above again, as so often in a window: nothing to weigh. Up says it with
            // nothing but zeros, and so does Paeth; whichever was in use stays.
            if (last != 4) last = 2;
            line[0] = (uint8_t)last;
            memset(line + 1, 0, n);
        } else {
            say_sub(b->tries[0], b->cur, n, j->bpp);
            say_up(b->tries[1], b->cur, b->prev, n);
            say_avg(b->tries[2], b->cur, b->prev, n, j->bpp);
            say_paeth(b->tries[3], b->cur, b->prev, n, j->bpp);
            uint32_t cost[4], best = 0;
            for (int i = 0; i < 4; i++) cost[i] = weight(b->tries[i], n);
            for (int i = 1; i < 4; i++) if (cost[i] < cost[best]) best = (uint32_t)i;
            // A change of ways has to pay: rows said alike compress better together.
            if (cost[last - 1] <= cost[best] + (cost[best] >> 5)) best = (uint32_t)last - 1;
            last = (int)best + 1;
            line[0] = (uint8_t)last;
            memcpy(line + 1, b->tries[best], n);
        }
        uint8_t *t = b->cur; b->cur = b->prev; b->prev = t;
    }
    uint32_t bytes = (uint32_t)((size_t)(y1 - y0) * j->stride);
    // The chunk: its length, its name, the data and the sum over name and data.
    uint8_t *data = b->out + 8;
    Bits w = {data, 0, 0};
    if (index == 0) { w.p[0] = 0x78; w.p[1] = 0x01; w.p += 2; }
    squeeze(b, &w, bytes);
    uint32_t len = (uint32_t)(w.p - data);
    be32(b->out, len);
    memcpy(b->out + 4, "IDAT", 4);
    be32(data + len, crc32_of(0, b->out + 4, (size_t)len + 4));
    Band *band = &j->band[index];
    band->chunk = HeapAlloc(GetProcessHeap(), 0, (size_t)len + 12);
    if (!band->chunk) { InterlockedExchange(&j->failed, 1); return; }
    memcpy(band->chunk, b->out, (size_t)len + 12);
    band->len = len + 12;
    band->adler = adler32_of(1, raw, bytes);
    band->raw = bytes;
}

static DWORD WINAPI work(void *arg) {
    Job *j = arg;
    Bench b;
    if (!bench_make(&b, j)) { InterlockedExchange(&j->failed, 1); return 0; }
    // The pixel left of the first one is nothing.
    memset(b.cur - PAD, 0, PAD);
    memset(b.prev - PAD, 0, PAD);
    for (;;) {
        LONG i = InterlockedIncrement(&j->next) - 1;
        if (i >= (LONG)j->bands || j->clear || j->failed) break;
        band_pack(j, &b, (uint32_t)i);
    }
    VirtualFree(b.room, 0, MEM_RELEASE);
    return 0;
}

// How many threads a picture of so many bands is given: half of what the PC has, so that a game
// that runs meanwhile keeps the rest.
static uint32_t crew(uint32_t bands, uint32_t most) {
    DWORD cpus = GetActiveProcessorCount(ALL_PROCESSOR_GROUPS);
    uint32_t n = cpus >= 8 ? cpus / 2 : cpus >= 4 ? 4 : cpus ? cpus : 1;
    if (n > THREADS_MAX) n = THREADS_MAX;
    if (most && n > most) n = most;
    return n < bands ? n : bands;
}

typedef struct { uint32_t w, h, bands; bool alpha; Band *band; uint64_t total; } Packed;

static void drop(Packed *p) {
    if (!p) return;
    if (p->band) { for (uint32_t i = 0; i < p->bands; i++) if (p->band[i].chunk) HeapFree(GetProcessHeap(), 0, p->band[i].chunk); HeapFree(GetProcessHeap(), 0, p->band); }
    HeapFree(GetProcessHeap(), 0, p);
}

static bool run(Job *j, uint32_t most) {
    j->next = 0; j->clear = 0; j->failed = 0;
    j->bpp = j->alpha ? 4 : 3;
    j->stride = 1 + j->w * j->bpp;
    uint32_t rows = (BAND_BYTES + j->stride / 2) / j->stride;
    j->band_rows = rows < 1 ? 1 : rows > j->h ? j->h : rows;
    j->bands = (j->h + j->band_rows - 1) / j->band_rows;
    j->band = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(Band) * j->bands);
    if (!j->band) return false;
    uint32_t n = crew(j->bands, most);
    HANDLE thread[THREADS_MAX];
    uint32_t started = 0;
    for (uint32_t i = 1; i < n; i++) {
        HANDLE t = CreateThread(NULL, 128 * 1024, work, j, STACK_SIZE_PARAM_IS_A_RESERVATION, NULL);
        if (t) thread[started++] = t;
    }
    (void)work(j);
    if (started) (void)WaitForMultipleObjects(started, thread, TRUE, INFINITE);
    for (uint32_t i = 0; i < started; i++) CloseHandle(thread[i]);
    return true;
}

// Packs `w` by `h` pixels of four bytes (blue, green, red, alpha), rows from the top. Gives the
// size of the PNG and, in `handle`, what `bloodwidow_png_take` wants; 0 when there was no memory.
// `most` is the largest number of threads, 0 for as many as fit the PC.
uint64_t bloodwidow_png(const uint8_t *px, uint32_t w, uint32_t h, uint32_t most, uint64_t *handle) {
    *handle = 0;
    if (!px || !w || !h || w > 0x3fffffu || h > 0x3fffffu) return 0;
    InitOnceExecuteOnce(&g_once, make_tables, NULL, NULL);
    Packed *p = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof *p);
    if (!p) return 0;
    Job j = {.px = px, .w = w, .h = h, .alpha = false};
    bool ok = run(&j, most);
    if (ok && j.clear && !j.failed) {
        // Something in it is see-through after all: once more, with room for that.
        Packed half = {.bands = j.bands, .band = j.band};
        for (uint32_t i = 0; i < half.bands; i++) if (half.band[i].chunk) HeapFree(GetProcessHeap(), 0, half.band[i].chunk);
        HeapFree(GetProcessHeap(), 0, half.band);
        j.band = NULL;
        j.alpha = true;
        ok = run(&j, most);
    }
    p->w = w; p->h = h; p->bands = j.bands; p->alpha = j.alpha; p->band = j.band;
    if (!ok || j.failed || j.clear) { drop(p); return 0; }
    p->total = 8 + 25 + 21 + 12;
    for (uint32_t i = 0; i < p->bands; i++) p->total += p->band[i].len;
    *handle = (uint64_t)(uintptr_t)p;
    return p->total;
}

// Writes the PNG to `out`, which has room for all of it, and lets go of what was kept for it.
void bloodwidow_png_take(uint64_t handle, uint8_t *out, uint64_t room) {
    Packed *p = (Packed *)(uintptr_t)handle;
    if (!p) return;
    if (out && room >= p->total) {
        static const uint8_t sign[8] = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n'};
        uint8_t *o = out;
        memcpy(o, sign, 8); o += 8;
        be32(o, 13); memcpy(o + 4, "IHDR", 4);
        be32(o + 8, p->w); be32(o + 12, p->h);
        o[16] = 8; o[17] = p->alpha ? 6 : 2; o[18] = 0; o[19] = 0; o[20] = 0;
        be32(o + 21, crc32_of(0, o + 4, 17)); o += 25;
        uint32_t adler = 1;
        for (uint32_t i = 0; i < p->bands; i++) {
            memcpy(o, p->band[i].chunk, p->band[i].len); o += p->band[i].len;
            adler = i == 0 ? p->band[i].adler : adler32_join(adler, p->band[i].adler, p->band[i].raw);
        }
        // The end of the stream: a last, empty block and the sum over everything.
        be32(o, 9); memcpy(o + 4, "IDAT", 4);
        o[8] = 1; o[9] = 0; o[10] = 0; o[11] = 0xff; o[12] = 0xff;
        be32(o + 13, adler);
        be32(o + 17, crc32_of(0, o + 4, 13)); o += 21;
        be32(o, 0); memcpy(o + 4, "IEND", 4); be32(o + 8, 0xAE426082u);
    }
    drop(p);
}

// ---------------------------------------------------------------------------
// Work on pixels where they lie
// ---------------------------------------------------------------------------

// Where a picture's bytes lie: for work on them that needs no copy of them.
uint64_t bloodwidow_addr(const uint8_t *p) { return (uint64_t)(uintptr_t)p; }

// A smaller picture, `w` by `h`, from one of `pw` by `ph`: the sums of `Pic.shrunk`, to the bit.
// At most 8 by 8 pixels are looked at for each new one.
void bloodwidow_shrink(const uint8_t *px, uint32_t pw, uint32_t ph, uint8_t *out, uint32_t w, uint32_t h) {
    if (!px || !out || !w || !h || !pw || !ph) return;
    for (uint32_t y = 0; y < h; y++) {
        uint64_t y0 = (uint64_t)y * ph / h, y1 = ((uint64_t)y + 1) * ph / h;
        if (y1 < y0 + 1) y1 = y0 + 1;
        if (y1 > ph) y1 = ph;
        uint64_t ystep = (y1 - y0) / 8 ? (y1 - y0) / 8 : 1;
        uint8_t *o = out + (size_t)y * w * 4;
        for (uint32_t x = 0; x < w; x++, o += 4) {
            uint64_t x0 = (uint64_t)x * pw / w, x1 = ((uint64_t)x + 1) * pw / w;
            if (x1 < x0 + 1) x1 = x0 + 1;
            if (x1 > pw) x1 = pw;
            uint64_t xstep = (x1 - x0) / 8 ? (x1 - x0) / 8 : 1;
            uint32_t b = 0, g = 0, r = 0, n = 0;
            for (uint64_t sy = y0; sy < y1; sy += ystep) {
                const uint8_t *row = px + (size_t)(sy * pw) * 4;
                for (uint64_t sx = x0; sx < x1; sx += xstep) {
                    const uint8_t *s = row + sx * 4;
                    b += s[0]; g += s[1]; r += s[2]; n++;
                }
            }
            if (!n) n = 1;
            o[0] = (uint8_t)((b + n / 2) / n);
            o[1] = (uint8_t)((g + n / 2) / n);
            o[2] = (uint8_t)((r + n / 2) / n);
            o[3] = 255;
        }
    }
}

/* Copies `n` bytes of BGRA pixels and makes each of them opaque on the way: one pass over the
   memory instead of a copy and then a walk through every fourth byte. */
uint64_t bloodwidow_copy_opaque(uint8_t *to, const uint8_t *from, uint64_t n) {
    for (uint64_t i = 0; i + 4 <= n; i += 4) {
        uint32_t v;
        memcpy(&v, from + i, 4);
        v |= 0xFF000000u;
        memcpy(to + i, &v, 4);
    }
    return n;
}
