/*
 * Compressed and split Xbox disc images (x1box_disc.h).
 *
 * Layouts, all little-endian:
 *
 * CCI: a 32-byte header: "CCIM", header size (32), image bytes (u64),
 *   index offset (u64), block size (2048), version (1), index shift (u8),
 *   2 reserved. The index holds blocks+1 u32 entries: (entry & 0x7fffffff)
 *   << shift is a block's file offset, the top bit set for an LZ4 block. An
 *   LZ4 block is a padding-count byte, the LZ4 data, then that much padding.
 *   A raw block is the sector itself.
 *
 * CSO/ZSO: a 24-byte header: "CISO"/"ZISO", header size, image bytes
 *   (u64), block size (u32), version (u8), index shift (u8), 2 reserved;
 *   the index (blocks+1 u32) at byte 24.
 *   - ZSO and CSO v1: the top bit marks a raw block; others are LZ4 (ZSO)
 *     or raw deflate (CSO v1, the PSP's).
 *   - CSO v2: the top bit marks an LZ4 block; others are raw when a whole
 *     block long, else deflate (maxcso). MakeMHz's Xbox CSO (stellar-cso
 *     ciso.py) is v2 with LZ4 only, each LZ4 block keeping the 4-byte
 *     block header of the LZ4 frame it was cut from.
 *
 * MakeMHz's tool splits at about 4 GiB into name.1.cso and name.2.cso: the
 * second file has no header, and the index's offsets start again from 0
 * for the blocks in it. A drop in the index marks where the next part
 * begins. (A container cut into files with offsets running on across them
 * is read as one stream.)
 */
#include "x1box_disc.h"

#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>
#include <zlib.h>
#ifdef __ANDROID__
#include <android/log.h>
#endif

enum { K_RAW, K_CCI, K_CSO, K_ZSO };

#define RUN_BYTES (512u * 1024u)    /* compressed bytes taken in one part read */
#define MAX_BLOCK (1u << 20)

/* Parts read as one byte stream */
typedef struct Stream {
    unsigned n;
    X1DiscPart part[X1BOX_DISC_MAX_PARTS];
    uint64_t start[X1BOX_DISC_MAX_PARTS];
    uint64_t size;
} Stream;

typedef struct Vol {
    int kind;
    int version;
    Stream s;
    uint64_t first;     /* the image offset its first byte is at */
    uint64_t size;      /* image bytes it holds */
    uint32_t block;
    unsigned shift;
    uint64_t blocks;
    uint32_t *index;    /* blocks + 1 */
    /* offsets start again in each part (MakeMHz's split CSO): the first
     * block of part k is seg_first[k]; nseg 1 for one stream */
    unsigned nseg;
    uint64_t seg_first[X1BOX_DISC_MAX_PARTS];
} Vol;

struct X1Disc {
    unsigned nvol;
    unsigned nparts;
    Vol vol[X1BOX_DISC_MAX_PARTS];
    uint64_t size;
};

static void set_err(char *err, size_t len, const char *fmt, ...)
{
    if (err && len) {
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(err, len, fmt, ap);
        va_end(ap);
    }
}

static uint32_t rd32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static uint64_t rd64(const uint8_t *p)
{
    return (uint64_t)rd32(p) | (uint64_t)rd32(p + 4) << 32;
}

static bool part_read(const X1DiscPart *p, uint64_t off, void *buf, size_t len)
{
    uint8_t *b = buf;
    while (len) {
        const int64_t n = p->read(p->opaque, off, b, len);
        if (n <= 0) {
            return false;
        }
        b += n;
        off += (uint64_t)n;
        len -= (size_t)n;
    }
    return true;
}

static bool stream_read(const Stream *s, uint64_t off, void *buf, size_t len)
{
    uint8_t *b = buf;
    if (off + len > s->size || off + len < off) {
        return false;
    }
    unsigned i = 0;
    while (i + 1 < s->n && off >= s->start[i + 1]) {
        i++;
    }
    while (len) {
        const uint64_t in = off - s->start[i];
        const uint64_t avail = s->part[i].size - in;
        const size_t n = len < avail ? len : (size_t)avail;
        if (!n || !part_read(&s->part[i], in, b, n)) {
            return false;
        }
        b += n;
        off += n;
        len -= n;
        i++;
    }
    return true;
}

int x1box_lz4_decode(const uint8_t *src, size_t n, uint8_t *dst, size_t cap)
{
    const uint8_t *ip = src, *const iend = src + n;
    uint8_t *op = dst, *const oend = dst + cap;
    while (op < oend) {
        if (ip >= iend) {
            return -1;
        }
        const unsigned token = *ip++;
        size_t lit = token >> 4;
        if (lit == 15) {
            unsigned b;
            do {
                if (ip >= iend) {
                    return -1;
                }
                b = *ip++;
                lit += b;
            } while (b == 255);
        }
        if (lit > (size_t)(iend - ip) || lit > (size_t)(oend - op)) {
            return -1;
        }
        memcpy(op, ip, lit);
        op += lit;
        ip += lit;
        if (op == oend) {
            break;          /* full: anything left is padding */
        }
        if (iend - ip < 2) {
            return -1;
        }
        const size_t back = (size_t)ip[0] | (size_t)ip[1] << 8;
        ip += 2;
        if (!back || back > (size_t)(op - dst)) {
            return -1;
        }
        size_t match = token & 15;
        if (match == 15) {
            unsigned b;
            do {
                if (ip >= iend) {
                    return -1;
                }
                b = *ip++;
                match += b;
            } while (b == 255);
        }
        match += 4;
        if (match > (size_t)(oend - op)) {
            return -1;
        }
        const uint8_t *m = op - back;
        if (back >= match) {
            memcpy(op, m, match);
        } else {
            for (size_t k = 0; k < match; k++) {
                op[k] = m[k];   /* overlapping: repeats what was just written */
            }
        }
        op += match;
    }
    return (int)(op - dst);
}

static bool inflate_raw(const uint8_t *src, size_t n, uint8_t *dst, size_t want)
{
    z_stream z;
    memset(&z, 0, sizeof(z));
    if (inflateInit2(&z, -15) != Z_OK) {
        return false;
    }
    z.next_in = (Bytef *)src;
    z.avail_in = (uInt)n;
    z.next_out = dst;
    z.avail_out = (uInt)want;
    const int r = inflate(&z, Z_FINISH);
    const bool ok = (r == Z_STREAM_END || r == Z_OK || r == Z_BUF_ERROR) && z.total_out == want;
    inflateEnd(&z);
    return ok;
}

static uint64_t entry_off(const Vol *v, uint64_t i)
{
    return (uint64_t)(v->index[i] & 0x7fffffffu) << v->shift;
}

static bool lz4_cso(const uint8_t *b, size_t span, uint8_t *out, size_t want)
{
    /* MakeMHz: an LZ4 frame's block, its 4-byte size first (top bit: stored) */
    if (span >= 4) {
        const uint32_t h = rd32(b), sz = h & 0x7fffffffu;
        if (sz && sz <= span - 4) {
            if (h & 0x80000000u) {
                if (sz >= want) {
                    memcpy(out, b + 4, want);
                    return true;
                }
            } else if (x1box_lz4_decode(b + 4, sz, out, want) == (int)want) {
                return true;
            }
        }
    }
    return x1box_lz4_decode(b, span, out, want) == (int)want;   /* maxcso: the bare block */
}

/* Block i, its stored bytes at b (span long, more for a part's last), into
 * out (want bytes) */
static bool block_decode(const Vol *v, uint64_t i, const uint8_t *b, size_t span, uint8_t *out, size_t want)
{
    const bool top = v->index[i] & 0x80000000u;
    if (v->kind == K_CCI) {
        if (!top && span == want) {
            memcpy(out, b, want);
            return true;
        }
        return span > 1 && (size_t)b[0] < span - 1 &&
               x1box_lz4_decode(b + 1, span - 1 - b[0], out, want) == (int)want;
    }
    if (v->kind == K_CSO && v->version >= 2) {
        if (top) {
            return lz4_cso(b, span, out, want);
        }
        if (span >= v->block) {
            memcpy(out, b, want);
            return true;
        }
        return inflate_raw(b, span, out, want);
    }
    /* ZSO, CSO v1 */
    if (top) {
        if (span < want) {
            return false;
        }
        memcpy(out, b, want);
        return true;
    }
    return v->kind == K_ZSO ? x1box_lz4_decode(b, span, out, want) == (int)want
                            : inflate_raw(b, span, out, want);
}

/* A block that does not decode means the image is damaged: some tools write
 * such images (one Def Jam: Fight for NY CCI had 14 undecodable blocks and
 * ~400 sectors holding the data from 1024 sectors away). Said once, since a
 * game retries. */
static void bad_block(uint64_t b)
{
    static int said;
    if (!said) {
        said = 1;
#ifdef __ANDROID__
        __android_log_print(ANDROID_LOG_ERROR, "x1disc",
                            "block %llu of the disc image does not decode: the image is damaged; "
                            "make it again from the original",
                            (unsigned long long)b);
#else
        fprintf(stderr, "x1disc: block %llu does not decode: the image is damaged\n",
                (unsigned long long)b);
#endif
    }
}

static unsigned seg_of(const Vol *v, uint64_t b)
{
    unsigned k = 0;
    while (k + 1 < v->nseg && b >= v->seg_first[k + 1]) {
        k++;
    }
    return k;
}

/* Where block b's stored bytes end. A part's last block runs to the next
 * part's first in the index, so its length is not known; and MakeMHz's
 * tool stores the image's end offset rounded down to the index alignment,
 * cutting the last block short. Those run up to a block and an LZ4 header
 * past their start, or the file's end (the decoders stop at a block's
 * end). */
static uint64_t block_end(const Vol *v, uint64_t b)
{
    const unsigned k = seg_of(v, b);
    const bool seg_last = b + 1 == (k + 1 < v->nseg ? v->seg_first[k + 1] : v->blocks);
    if (!seg_last || (v->kind == K_CCI && k + 1 == v->nseg)) {
        return entry_off(v, b + 1);
    }
    const uint64_t at = entry_off(v, b);
    const uint64_t limit = v->nseg > 1 ? v->s.part[k].size : v->s.size;
    const uint64_t end = at + v->block + 8;
    return end < limit ? end : limit;
}

static bool src_read(const Vol *v, unsigned seg, uint64_t off, void *buf, size_t len)
{
    if (v->nseg == 1) {
        return stream_read(&v->s, off, buf, len);
    }
    const X1DiscPart *p = &v->s.part[seg];
    return off + len <= p->size && part_read(p, off, buf, len);
}

static bool vol_read(const Vol *v, uint64_t off, uint8_t *out, size_t len)
{
    if (v->kind == K_RAW) {
        return stream_read(&v->s, off, out, len);
    }
    uint8_t *run = NULL, *tmp = NULL;
    size_t run_cap = 0;
    bool ok = true;
    while (len && ok) {
        const uint64_t bi = off / v->block;
        const size_t in = (size_t)(off % v->block);
        /* blocks [bi, bi+k) in one read */
        const unsigned seg = seg_of(v, bi);
        const uint64_t seg_end = seg + 1 < v->nseg ? v->seg_first[seg + 1] : v->blocks;
        uint64_t k = 1;
        const uint64_t lo = entry_off(v, bi);
        while (bi + k < seg_end && (uint64_t)k * v->block < in + len &&
               block_end(v, bi + k) - lo <= RUN_BYTES) {
            k++;
        }
        const uint64_t hi = block_end(v, bi + k - 1);
        if (hi < lo || hi - lo > RUN_BYTES + (uint64_t)v->block + 64) {
            ok = false;
            break;
        }
        if (hi - lo > run_cap) {
            uint8_t *r = realloc(run, (size_t)(hi - lo));
            if (!r) {
                ok = false;
                break;
            }
            run = r;
            run_cap = (size_t)(hi - lo);
        }
        if (hi > lo && !src_read(v, seg, lo, run, (size_t)(hi - lo))) {
            ok = false;
            break;
        }
        for (uint64_t j = 0; j < k && len && ok; j++) {
            const uint64_t b = bi + j;
            const uint64_t at = entry_off(v, b), end = block_end(v, b);
            const uint64_t bstart = b * v->block;
            const size_t bsize = (size_t)(v->size - bstart < v->block ? v->size - bstart : v->block);
            const size_t from = j ? 0 : in;
            const size_t n = len < bsize - from ? len : bsize - from;
            uint8_t *dst;
            if (from == 0 && n == bsize) {
                dst = out;  /* a whole block straight into the caller's buffer */
            } else {
                if (!tmp && !(tmp = malloc(v->block))) {
                    ok = false;
                    break;
                }
                dst = tmp;
            }
            if (end < at || !block_decode(v, b, run + (at - lo), (size_t)(end - at), dst, bsize)) {
                bad_block(b);
                ok = false;
                break;
            }
            if (dst == tmp) {
                memcpy(out, tmp + from, n);
            }
            out += n;
            off += n;
            len -= n;
        }
    }
    free(run);
    free(tmp);
    return ok;
}

static int kind_of(const uint8_t *h)
{
    if (!memcmp(h, "CCIM", 4)) {
        return K_CCI;
    }
    if (!memcmp(h, "CISO", 4)) {
        return K_CSO;
    }
    if (!memcmp(h, "ZISO", 4)) {
        return K_ZSO;
    }
    return K_RAW;
}

bool x1box_disc_probe(const void *head, size_t len)
{
    return len >= 4 && kind_of(head) != K_RAW;
}

/* A container's header and index over its stream */
static bool vol_open(Vol *v, int kind, char *err, size_t err_len)
{
    uint8_t h[32];
    uint64_t index_off;
    v->kind = kind;
    if (kind == K_RAW) {
        v->size = v->s.size;
        return true;
    }
    if (!stream_read(&v->s, 0, h, kind == K_CCI ? 32 : 24)) {
        set_err(err, err_len, "the header can't be read");
        return false;
    }
    if (kind == K_CCI) {
        v->size = rd64(h + 8);
        index_off = rd64(h + 16);
        v->block = rd32(h + 24);
        v->version = h[28];
        v->shift = h[29];
        if (rd32(h + 4) != 32 || v->version != 1) {
            set_err(err, err_len, "a CCI version this reader doesn't know (%u)", v->version);
            return false;
        }
    } else {
        v->size = rd64(h + 8);
        v->block = rd32(h + 16);
        v->version = h[20];
        v->shift = h[21];
        index_off = 24;
        if (v->version > 2) {
            set_err(err, err_len, "a %s version this reader doesn't know (%u)",
                    kind == K_ZSO ? "ZSO" : "CSO", v->version);
            return false;
        }
    }
    if (v->block < 512 || v->block > MAX_BLOCK || (v->block & (v->block - 1)) || v->shift > 16 || !v->size) {
        set_err(err, err_len, "a damaged header (block %u, shift %u)", v->block, v->shift);
        return false;
    }
    v->blocks = (v->size + v->block - 1) / v->block;
    const uint64_t index_bytes = (v->blocks + 1) * 4;
    if (v->blocks > (1ull << 28) || index_off + index_bytes > v->s.size) {
        set_err(err, err_len, "the image is cut short (its index runs past the file)");
        return false;
    }
    uint8_t *raw = malloc((size_t)index_bytes);
    v->index = malloc((size_t)index_bytes);
    bool ok = raw && v->index && stream_read(&v->s, index_off, raw, (size_t)index_bytes);
    v->nseg = 1;
    for (uint64_t i = 0; ok && i <= v->blocks; i++) {
        v->index[i] = rd32(raw + i * 4);
        if (i && entry_off(v, i) < entry_off(v, i - 1)) {
            /* offsets start again: the next part's blocks (MakeMHz) */
            ok = v->nseg < v->s.n && i < v->blocks;
            if (ok) {
                v->seg_first[v->nseg++] = i;
            }
        }
    }
    free(raw);
    if (!ok) {
        set_err(err, err_len, v->s.n > 1 ? "the index is damaged (or a part is missing)" : "the index is damaged");
        return false;
    }
    if (v->nseg > 1 && v->nseg != v->s.n) {
        set_err(err, err_len, "%u parts, but the index fills %u", v->s.n, v->nseg);
        return false;
    }
    /* every block inside the file it is in */
    for (unsigned k = 0; k < v->nseg; k++) {
        const uint64_t last = (k + 1 < v->nseg ? v->seg_first[k + 1] : v->blocks) - 1;
        const uint64_t limit = v->nseg > 1 ? v->s.part[k].size : v->s.size;
        if (entry_off(v, last) >= limit ||
            (k + 1 == v->nseg && entry_off(v, v->blocks) > limit)) {
            set_err(err, err_len, "the image is cut short (a missing part?)");
            return false;
        }
    }
    return true;
}

X1Disc *x1box_disc_open(const X1DiscPart *parts, unsigned n, char *err, size_t err_len)
{
    if (!n || n > X1BOX_DISC_MAX_PARTS) {
        set_err(err, err_len, "%u parts", n);
        return NULL;
    }
    int kind[X1BOX_DISC_MAX_PARTS];
    for (unsigned i = 0; i < n; i++) {
        uint8_t h[4];
        if (parts[i].size < 4 || !part_read(&parts[i], 0, h, 4)) {
            set_err(err, err_len, "part %u can't be read", i + 1);
            return NULL;
        }
        kind[i] = kind_of(h);
    }
    bool same = true, rest_raw = true;
    for (unsigned i = 1; i < n; i++) {
        same &= kind[i] == kind[0];
        rest_raw &= kind[i] == K_RAW;
    }
    if (!same && !(kind[0] != K_RAW && rest_raw)) {
        set_err(err, err_len, "the parts are different kinds of image");
        return NULL;
    }
    X1Disc *d = calloc(1, sizeof(*d));
    if (!d) {
        set_err(err, err_len, "out of memory");
        return NULL;
    }
    d->nparts = n;
    if (same) {
        /* each part a whole image of its own, one after another */
        d->nvol = n;
        for (unsigned i = 0; i < n; i++) {
            Vol *v = &d->vol[i];
            v->s.n = 1;
            v->s.part[0] = parts[i];
            v->s.size = parts[i].size;
        }
    } else {
        /* one container cut into files */
        d->nvol = 1;
        Stream *s = &d->vol[0].s;
        s->n = n;
        for (unsigned i = 0; i < n; i++) {
            s->part[i] = parts[i];
            s->start[i] = s->size;
            s->size += parts[i].size;
        }
    }
    for (unsigned i = 0; i < d->nvol; i++) {
        char why[160] = "";
        if (!vol_open(&d->vol[i], kind[i], why, sizeof(why))) {
            if (d->nvol > 1) {
                set_err(err, err_len, "part %u: %s", i + 1, why);
            } else {
                set_err(err, err_len, "%s", why);
            }
            x1box_disc_close(d);
            return NULL;
        }
        d->vol[i].first = d->size;
        d->size += d->vol[i].size;
    }
    return d;
}

static int64_t fd_read(void *opaque, uint64_t off, void *buf, size_t len)
{
    const int fd = (int)(intptr_t)opaque;
    for (;;) {
        const ssize_t n = pread(fd, buf, len, (off_t)off);
        if (n < 0 && errno == EINTR) {
            continue;
        }
        return n;
    }
}

X1Disc *x1box_disc_open_fds(const int *fds, unsigned n, char *err, size_t err_len)
{
    X1DiscPart parts[X1BOX_DISC_MAX_PARTS];
    if (!n || n > X1BOX_DISC_MAX_PARTS) {
        set_err(err, err_len, "%u parts", n);
        return NULL;
    }
    for (unsigned i = 0; i < n; i++) {
        struct stat st;
        if (fds[i] < 0 || fstat(fds[i], &st) != 0) {
            set_err(err, err_len, "part %u can't be opened", i + 1);
            return NULL;
        }
        parts[i] = (X1DiscPart){fd_read, (void *)(intptr_t)fds[i], (uint64_t)st.st_size};
    }
    return x1box_disc_open(parts, n, err, err_len);
}

const char *x1box_disc_format(const X1Disc *d)
{
    switch (d->vol[0].kind) {
    case K_CCI:
        return "CCI";
    case K_CSO:
        return "CSO";
    case K_ZSO:
        return "ZSO";
    default:
        return "ISO";
    }
}

unsigned x1box_disc_parts(const X1Disc *d)
{
    return d->nparts;
}

uint64_t x1box_disc_size(const X1Disc *d)
{
    return d->size;
}

bool x1box_disc_read(X1Disc *d, uint64_t off, void *buf, size_t len)
{
    uint8_t *out = buf;
    unsigned i = 0;
    while (len) {
        if (off >= d->size) {
            memset(out, 0, len);
            return true;
        }
        while (i + 1 < d->nvol && off >= d->vol[i + 1].first) {
            i++;
        }
        while (off < d->vol[i].first) {
            i--;
        }
        Vol *v = &d->vol[i];
        const uint64_t in = off - v->first;
        const size_t n = len < v->size - in ? len : (size_t)(v->size - in);
        if (!vol_read(v, in, out, n)) {
            return false;
        }
        out += n;
        off += n;
        len -= n;
    }
    return true;
}

void x1box_disc_close(X1Disc *d)
{
    if (d) {
        for (unsigned i = 0; i < d->nvol; i++) {
            free(d->vol[i].index);
        }
        free(d);
    }
}

static const char *const k_split_exts[] = {"iso", "xiso", "cci", "cso", "zso"};

unsigned x1box_disc_split_index(const char *name, size_t *stem_len)
{
    const char *ext = strrchr(name, '.');
    if (!ext || ext == name) {
        return 0;
    }
    bool known = false;
    for (size_t i = 0; i < sizeof(k_split_exts) / sizeof(k_split_exts[0]); i++) {
        known |= !strcasecmp(ext + 1, k_split_exts[i]);
    }
    if (!known) {
        return 0;
    }
    const char *d = ext;
    while (d > name && d[-1] >= '0' && d[-1] <= '9') {
        d--;
    }
    if (d == ext || ext - d > 2 || d - 1 <= name || d[-1] != '.') {
        return 0;
    }
    const unsigned n = (unsigned)atoi(d);
    if (!n) {
        return 0;
    }
    if (stem_len) {
        *stem_len = (size_t)(d - 1 - name);
    }
    return n;
}

unsigned x1box_disc_later_part_paths(const char *path, char *out[X1BOX_DISC_MAX_PARTS - 1])
{
    const char *base = strrchr(path, '/');
    base = base ? base + 1 : path;
    size_t stem_len;
    if (x1box_disc_split_index(base, &stem_len) != 1) {
        return 0;
    }
    const size_t dir_len = (size_t)(base - path);
    const char *ext = strrchr(base, '.');
    unsigned count = 0;
    for (unsigned n = 2; n <= X1BOX_DISC_MAX_PARTS; n++) {
        const size_t cap = strlen(path) + 8;
        char *p = malloc(cap);
        if (!p) {
            break;
        }
        snprintf(p, cap, "%.*s%.*s.%u%s", (int)dir_len, path, (int)stem_len, base, n, ext);
        struct stat st;
        if (stat(p, &st) != 0 || !S_ISREG(st.st_mode)) {
            free(p);
            break;
        }
        out[count++] = p;
    }
    return count;
}
