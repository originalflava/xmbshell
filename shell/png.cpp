/* Minimal PNG reader/writer for images paf refuses (palette and interlaced
 * PNGs, as the system's ur0:appmeta icons are). The reader handles every
 * standard colour type at bit depth 1-8 (16 keeps the high byte), with or
 * without Adam7 interlacing; zlib comes from paf. The writer stores plain
 * RGBA, non-interlaced, uncompressed deflate: the format paf decodes. */
#include <limits>
#include <paf.h>
#include <psp2/io/fcntl.h>
#include <psp2/kernel/clib.h>
#include <stdint.h>

#include "png.h"

extern "C" void xs_heap_sample(void); /* main.cpp: paf heap low-water mark */

using namespace paf;

static uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }

static int paeth(int a, int b, int c) {
    int p = a + b - c, pa = p - a, pb = p - b, pc = p - c;
    if (pa < 0) pa = -pa;
    if (pb < 0) pb = -pb;
    if (pc < 0) pc = -pc;
    return pa <= pb && pa <= pc ? a : pb <= pc ? b : c;
}

/* Undo the filter of one row in place; prev is NULL for the first row. */
static int unfilter(uint8_t *row, const uint8_t *prev, int bytes, int bpp, int type) {
    for (int i = 0; i < bytes; i++) {
        int a = i >= bpp ? row[i - bpp] : 0, b = prev ? prev[i] : 0, c = prev && i >= bpp ? prev[i - bpp] : 0;
        switch (type) {
        case 0: break;
        case 1: row[i] += a; break;
        case 2: row[i] += b; break;
        case 3: row[i] += (a + b) >> 1; break;
        case 4: row[i] += paeth(a, b, c); break;
        default: return -1;
        }
    }
    return 0;
}

struct Info {
    int w, h, depth, ctype, channels;
    uint8_t pal[256][4];
};

/* sample n of a row at bit depth d (scaled to 0..255 except for palette) */
static int sample(const uint8_t *row, int n, int d, int scale) {
    if (d == 8) return row[n];
    if (d == 16) return row[n * 2];
    int per = 8 / d, shift = 8 - d - (n % per) * d;
    int v = (row[n / per] >> shift) & ((1 << d) - 1);
    return scale ? v * 255 / ((1 << d) - 1) : v;
}

static void to_rgba(const Info &in, const uint8_t *row, int x, uint8_t *px) {
    int d = in.depth;
    switch (in.ctype) {
    case 0: px[0] = px[1] = px[2] = (uint8_t)sample(row, x, d, 1), px[3] = 255; break;
    case 2:
        for (int c = 0; c < 3; c++) px[c] = (uint8_t)sample(row, x * 3 + c, d, 1);
        px[3] = 255;
        break;
    case 3: {
        int i = sample(row, x, d, 0);
        for (int c = 0; c < 4; c++) px[c] = in.pal[i][c];
        break;
    }
    case 4: px[0] = px[1] = px[2] = (uint8_t)sample(row, x * 2, d, 1), px[3] = (uint8_t)sample(row, x * 2 + 1, d, 1); break;
    case 6:
        for (int c = 0; c < 4; c++) px[c] = (uint8_t)sample(row, x * 4 + c, d, 1);
        break;
    }
}

uint8_t *png_decode_rgba(const uint8_t *data, int len, int *w_out, int *h_out, int shrink) {
    static const uint8_t sig[8] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
    if (len < 33 || sceClibMemcmp(data, sig, 8) != 0) return NULL;
    Info in;
    sceClibMemset(&in, 0, sizeof in);
    for (int i = 0; i < 256; i++) in.pal[i][3] = 255;
    int interlace = 0;
    /* pass 1: header, palette, total IDAT size */
    int idat_total = 0;
    for (int p = 8; p + 12 <= len;) {
        uint32_t n = be32(data + p);
        const uint8_t *t = data + p + 4, *c = data + p + 8;
        if (n > (uint32_t)(len - p - 12)) return NULL;
        if (!sceClibMemcmp(t, "IHDR", 4)) {
            in.w = (int)be32(c), in.h = (int)be32(c + 4), in.depth = c[8], in.ctype = c[9], interlace = c[12];
        } else if (!sceClibMemcmp(t, "PLTE", 4)) {
            for (uint32_t i = 0; i < n / 3 && i < 256; i++)
                in.pal[i][0] = c[i * 3], in.pal[i][1] = c[i * 3 + 1], in.pal[i][2] = c[i * 3 + 2];
        } else if (!sceClibMemcmp(t, "tRNS", 4) && in.ctype == 3) {
            for (uint32_t i = 0; i < n && i < 256; i++) in.pal[i][3] = c[i];
        } else if (!sceClibMemcmp(t, "IDAT", 4)) {
            idat_total += (int)n;
        }
        p += 12 + (int)n;
    }
    static const int chans[7] = {1, 0, 3, 1, 2, 0, 4};
    if (in.w <= 0 || in.h <= 0 || in.w > 4096 || in.h > 4096 || in.ctype > 6 || !chans[in.ctype] && in.ctype != 0) return NULL;
    in.channels = chans[in.ctype];
    int bits = in.channels * in.depth;
    int bpp = bits < 8 ? 1 : bits / 8;

    /* passes: Adam7 or one full pass */
    static const int ax[7] = {0, 4, 0, 2, 0, 1, 0}, ay[7] = {0, 0, 4, 0, 2, 0, 1};
    static const int dx[7] = {8, 8, 4, 4, 2, 2, 1}, dy[7] = {8, 8, 8, 4, 4, 2, 2};
    int npass = interlace ? 7 : 1;
    int raw_size = 0;
    for (int ps = 0; ps < npass; ps++) {
        int pw = interlace ? (in.w - ax[ps] + dx[ps] - 1) / dx[ps] : in.w;
        int ph = interlace ? (in.h - ay[ps] + dy[ps] - 1) / dy[ps] : in.h;
        if (pw > 0 && ph > 0) raw_size += ph * (1 + (pw * bits + 7) / 8);
    }

    int f = shrink > 1 ? shrink : 1; /* keep every f-th pixel */
    int ow = in.w / f, oh = in.h / f;
    if (ow < 1 || oh < 1) return NULL; /* before any allocation: nothing to free */
    uint8_t *z = (uint8_t *)sce_paf_malloc(idat_total);
    uint8_t *raw = (uint8_t *)sce_paf_malloc(raw_size);
    uint8_t *out = (uint8_t *)sce_paf_malloc(ow * oh * 4);
    xs_heap_sample(); /* the decode's peak: file, packed data, every row and the pixels at once */
    if (!z || !raw || !out) goto fail;
    {
        int zp = 0;
        for (int p = 8; p + 12 <= len;) {
            uint32_t n = be32(data + p);
            if (!sceClibMemcmp(data + p + 4, "IDAT", 4)) {
                sceClibMemcpy(z + zp, data + p + 8, n);
                zp += (int)n;
            }
            p += 12 + (int)n;
        }
        int r = compress::Decompress(raw, raw_size, z, idat_total, compress::DecompressType_Zlib);
        if (r < 0) goto fail;
    }
    if (!interlace && f > 1) {
        /* box average of each f x f block, colour weighted by alpha (no dark
         * fringe from transparent pixels). One output row at a time, so the
         * sums need ow*16 bytes, freed at once */
        uint32_t *acc = (uint32_t *)sce_paf_malloc(ow * 4 * sizeof(uint32_t));
        if (!acc) goto fail;
        sceClibMemset(acc, 0, ow * 4 * sizeof(uint32_t));
        uint32_t n = (uint32_t)(f * f);
        uint8_t *row = raw;
        int rb = (in.w * bits + 7) / 8;
        const uint8_t *prev = NULL;
        for (int y = 0; y < in.h; y++) {
            if (unfilter(row + 1, prev, rb, bpp, row[0]) < 0) {
                sce_paf_free(acc);
                goto fail;
            }
            if (y / f < oh) {
                for (int x = 0; x < ow * f; x++) {
                    uint8_t p[4];
                    to_rgba(in, row + 1, x, p);
                    uint32_t *s = acc + (x / f) * 4;
                    s[0] += p[0] * p[3], s[1] += p[1] * p[3], s[2] += p[2] * p[3], s[3] += p[3];
                }
                if (y % f == f - 1) {
                    uint8_t *o = out + (y / f) * ow * 4;
                    for (int ox = 0; ox < ow; ox++, o += 4) {
                        uint32_t *s = acc + ox * 4, a = s[3];
                        if (a) o[0] = (uint8_t)((s[0] + a / 2) / a), o[1] = (uint8_t)((s[1] + a / 2) / a), o[2] = (uint8_t)((s[2] + a / 2) / a);
                        else o[0] = o[1] = o[2] = 0;
                        o[3] = (uint8_t)((a + n / 2) / n);
                    }
                    sceClibMemset(acc, 0, ow * 4 * sizeof(uint32_t));
                }
            }
            prev = row + 1;
            row += 1 + rb;
        }
        sce_paf_free(acc);
    } else {
        uint8_t *row = raw;
        for (int ps = 0; ps < npass; ps++) {
            int pw = interlace ? (in.w - ax[ps] + dx[ps] - 1) / dx[ps] : in.w;
            int ph = interlace ? (in.h - ay[ps] + dy[ps] - 1) / dy[ps] : in.h;
            if (pw <= 0 || ph <= 0) continue;
            int rb = (pw * bits + 7) / 8;
            const uint8_t *prev = NULL;
            for (int y = 0; y < ph; y++) {
                if (unfilter(row + 1, prev, rb, bpp, row[0]) < 0) goto fail;
                int iy = interlace ? ay[ps] + y * dy[ps] : y;
                for (int x = 0; x < pw; x++) {
                    int ix = interlace ? ax[ps] + x * dx[ps] : x;
                    if (ix % f || iy % f) continue;
                    int oxx = ix / f, oyy = iy / f;
                    if (oxx >= ow || oyy >= oh) continue;
                    to_rgba(in, row + 1, x, out + (oyy * ow + oxx) * 4);
                }
                prev = row + 1;
                row += 1 + rb;
            }
        }
    }
    sce_paf_free(z);
    sce_paf_free(raw);
    *w_out = ow;
    *h_out = oh;
    return out;
fail:
    if (z) sce_paf_free(z);
    if (raw) sce_paf_free(raw);
    if (out) sce_paf_free(out);
    return NULL;
}

/* Each output pixel averages its source box (at least 1 pixel), colour
 * weighted by alpha so transparent pixels leave no dark fringe. */
void rgba_resize(const uint8_t *src, int sw, int sh, uint8_t *dst, int dw, int dh) {
    for (int y = 0; y < dh; y++) {
        int y0 = y * sh / dh, y1 = (y + 1) * sh / dh;
        if (y1 <= y0) y1 = y0 + 1;
        for (int x = 0; x < dw; x++) {
            int x0 = x * sw / dw, x1 = (x + 1) * sw / dw;
            if (x1 <= x0) x1 = x0 + 1;
            uint32_t r = 0, g = 0, b = 0, a = 0, n = 0;
            for (int yy = y0; yy < y1 && yy < sh; yy++)
                for (int xx = x0; xx < x1 && xx < sw; xx++) {
                    const uint8_t *p = src + (yy * sw + xx) * 4;
                    r += p[0] * p[3], g += p[1] * p[3], b += p[2] * p[3], a += p[3], n++;
                }
            uint8_t *o = dst + (y * dw + x) * 4;
            if (a) o[0] = (uint8_t)((r + a / 2) / a), o[1] = (uint8_t)((g + a / 2) / a), o[2] = (uint8_t)((b + a / 2) / a);
            else o[0] = o[1] = o[2] = 0;
            o[3] = n ? (uint8_t)((a + n / 2) / n) : 0;
        }
    }
}

/* ---------- writer ---------- */

static uint32_t s_crc_table[256];

static uint32_t crc(uint32_t c, const uint8_t *p, int n) {
    if (!s_crc_table[1])
        for (uint32_t i = 0; i < 256; i++) {
            uint32_t v = i;
            for (int k = 0; k < 8; k++) v = v & 1 ? 0xEDB88320u ^ (v >> 1) : v >> 1;
            s_crc_table[i] = v;
        }
    c ^= 0xFFFFFFFFu;
    for (int i = 0; i < n; i++) c = s_crc_table[(c ^ p[i]) & 0xFF] ^ (c >> 8);
    return c ^ 0xFFFFFFFFu;
}

static void put32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)(v >> 24), p[1] = (uint8_t)(v >> 16), p[2] = (uint8_t)(v >> 8), p[3] = (uint8_t)v; }

/* Deflate with the fixed Huffman code, literals only: a real compressed
 * stream (paf refused files made of stored blocks), and simple to write. */
struct BitOut {
    uint8_t *p;
    uint32_t acc;
    int n;
};

static void bits(BitOut &o, uint32_t v, int n) {
    o.acc |= v << o.n;
    o.n += n;
    while (o.n >= 8) {
        *o.p++ = (uint8_t)o.acc;
        o.acc >>= 8;
        o.n -= 8;
    }
}

/* Huffman codes go most significant bit first */
static void code(BitOut &o, uint32_t c, int n) {
    uint32_t r = 0;
    for (int i = 0; i < n; i++) r |= ((c >> i) & 1) << (n - 1 - i);
    bits(o, r, n);
}


#define IDAT_CHUNK 8192

static const uint16_t k_len_base[29] = {3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
static const uint8_t k_len_extra[29] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
static const uint16_t k_dist_base[30] = {1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193, 257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577};
static const uint8_t k_dist_extra[30] = {0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13};

static void litlen(BitOut &o, int v) {
    if (v < 144) code(o, 0x30 + v, 8);
    else if (v < 256) code(o, 0x190 + v - 144, 9);
    else if (v < 280) code(o, v - 256, 7);
    else code(o, 0xC0 + v - 280, 8);
}

static void match(BitOut &o, int len, int dist) {
    int i = 28;
    while (k_len_base[i] > len) i--;
    litlen(o, 257 + i);
    bits(o, (uint32_t)(len - k_len_base[i]), k_len_extra[i]);
    int d = 29;
    while (k_dist_base[d] > dist) d--;
    code(o, (uint32_t)d, 5);
    bits(o, (uint32_t)(dist - k_dist_base[d]), k_dist_extra[d]);
}

/* 16 KB + 16 KB of match tables (were 128 KB + 128 KB on SceShell's heap for
 * a 16 KB icon). A 64x64 RGBA row is 256 bytes: a 4 KB window is plenty. */
#define HASH_BITS 12
#define WINDOW 4096

/* zlib stream of buf: LZ77 (greedy, hash chains) + fixed Huffman.
 * Returns the length, or -1. */
static int deflate_fixed(const uint8_t *buf, int len, uint8_t *z, int zmax) {
    int32_t *head = (int32_t *)sce_paf_malloc(sizeof(int32_t) << HASH_BITS);
    int32_t *prev = (int32_t *)sce_paf_malloc(sizeof(int32_t) * WINDOW);
    if (!head || !prev) {
        if (head) sce_paf_free(head);
        if (prev) sce_paf_free(prev);
        return -1;
    }
    for (int i = 0; i < 1 << HASH_BITS; i++) head[i] = -1;
    z[0] = 0x78, z[1] = 0x01;
    BitOut o = {z + 2, 0, 0};
    bits(o, 1, 1);
    bits(o, 1, 2);
    uint32_t s1 = 1, s2 = 0;
    for (int i = 0; i < len; i++) {
        s1 = (s1 + buf[i]) % 65521;
        s2 = (s2 + s1) % 65521;
    }
    int i = 0;
    while (i < len) {
        if (o.p - z > zmax - 16) {
            sce_paf_free(head);
            sce_paf_free(prev);
            return -1;
        }
        int best = 0, best_d = 0;
        if (i + 3 <= len) {
            uint32_t h = ((uint32_t)buf[i] << 10 ^ (uint32_t)buf[i + 1] << 5 ^ buf[i + 2]) & ((1 << HASH_BITS) - 1);
            int c = head[h], chain = 32;
            int maxl = len - i < 258 ? len - i : 258;
            while (c >= 0 && i - c <= WINDOW && chain--) {
                if (buf[c + best] == buf[i + best]) {
                    int l = 0;
                    while (l < maxl && buf[c + l] == buf[i + l]) l++;
                    if (l > best) {
                        best = l, best_d = i - c;
                        if (l == maxl) break;
                    }
                }
                c = prev[c & (WINDOW - 1)];
            }
            prev[i & (WINDOW - 1)] = head[h];
            head[h] = i;
        }
        if (best >= 3) {
            match(o, best, best_d);
            /* index the skipped positions */
            for (int k = 1; k < best && i + k + 3 <= len; k++) {
                int j = i + k;
                uint32_t h = ((uint32_t)buf[j] << 10 ^ (uint32_t)buf[j + 1] << 5 ^ buf[j + 2]) & ((1 << HASH_BITS) - 1);
                prev[j & (WINDOW - 1)] = head[h];
                head[h] = j;
            }
            i += best;
        } else {
            litlen(o, buf[i]);
            i++;
        }
    }
    litlen(o, 256);
    if (o.n) bits(o, 0, 8 - o.n);
    put32(o.p, s2 << 16 | s1);
    sce_paf_free(head);
    sce_paf_free(prev);
    return (int)(o.p + 4 - z);
}

int png_write_rgba(const char *path, const uint8_t *rgba, int w, int h) {
    /* filtered image data: Sub filter on every row */
    int stride = 1 + w * 4;
    int raw_len = h * stride;
    uint8_t *raw = (uint8_t *)sce_paf_malloc(raw_len);
    int zmax = raw_len + raw_len / 8 + 64;
    uint8_t *z = (uint8_t *)sce_paf_malloc(zmax);
    int chunks = (zmax + IDAT_CHUNK - 1) / IDAT_CHUNK;
    int total = 8 + 25 + zmax + chunks * 12 + 12;
    uint8_t *f = (uint8_t *)sce_paf_malloc(total);
    xs_heap_sample();
    if (!raw || !z || !f) {
        if (raw) sce_paf_free(raw);
        if (z) sce_paf_free(z);
        if (f) sce_paf_free(f);
        return -1;
    }
    for (int y = 0; y < h; y++) {
        uint8_t *r = raw + y * stride;
        const uint8_t *src = rgba + y * w * 4;
        r[0] = 1;
        for (int x = 0; x < w * 4; x++) r[1 + x] = (uint8_t)(src[x] - (x >= 4 ? src[x - 4] : 0));
    }
    int zlen = deflate_fixed(raw, raw_len, z, zmax);
    sce_paf_free(raw);
    if (zlen < 0) {
        sce_paf_free(z);
        sce_paf_free(f);
        return -1;
    }

    static const uint8_t sig[8] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
    sceClibMemcpy(f, sig, 8);
    uint8_t *p = f + 8;
    put32(p, 13);
    sceClibMemcpy(p + 4, "IHDR", 4);
    put32(p + 8, (uint32_t)w);
    put32(p + 12, (uint32_t)h);
    p[16] = 8, p[17] = 6, p[18] = 0, p[19] = 0, p[20] = 0;
    put32(p + 21, crc(0, p + 4, 17));
    p += 25;
    for (int off = 0; off < zlen; off += IDAT_CHUNK) {
        int n = zlen - off > IDAT_CHUNK ? IDAT_CHUNK : zlen - off;
        put32(p, (uint32_t)n);
        sceClibMemcpy(p + 4, "IDAT", 4);
        sceClibMemcpy(p + 8, z + off, n);
        put32(p + 8 + n, crc(0, p + 4, 4 + n));
        p += 12 + n;
    }
    put32(p, 0);
    sceClibMemcpy(p + 4, "IEND", 4);
    put32(p + 8, crc(0, p + 4, 4));
    p += 12;
    sce_paf_free(z);

    char tmp[160];
    sceClibSnprintf(tmp, sizeof tmp, "%s.tmp", path);
    SceUID fd = sceIoOpen(tmp, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0666);
    int r = -1;
    if (fd >= 0) {
        r = sceIoWrite(fd, f, (int)(p - f)) == (int)(p - f) ? 0 : -1;
        sceIoClose(fd);
        if (r == 0) {
            sceIoRemove(path);
            r = sceIoRename(tmp, path);
        } else {
            sceIoRemove(tmp);
        }
    }
    sce_paf_free(f);
    return r;
}
