/*
 * Compressed and split Xbox disc images, read as the plain 2048-byte-sector
 * image they hold. Shared by both cores (xemu's "x1disc" block driver,
 * block_x1disc.c, and hakuX's XDVDFS reader) and the game library.
 *
 *   CCI  "CCIM": Cerbios' format (Team Resurgent's Repackinator/XboxToolkit),
 *        2048-byte sectors stored raw or as one LZ4 block each.
 *   CSO  "CISO": v1 (raw deflate, the PSP's) and v2 (LZ4, as MakeMHz's Xbox
 *        tool writes it, or maxcso's LZ4/deflate mix).
 *   ZSO  "ZISO": LZ4 blocks.
 *   ISO  a plain image (only useful split, see below).
 *
 * A split image is name.1.ext, name.2.ext, ... (FATX's 4 GiB file limit).
 * Each part is either a whole image of its own (CCI, raw ISO parts), the
 * parts read one after another, or one container's bytes cut at arbitrary
 * points (a CSO whose index runs past its first file); both are detected.
 *
 * Reads are thread-safe as long as the part read functions are: nothing is
 * cached between calls.
 */
#ifndef X1BOX_DISC_H
#define X1BOX_DISC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define X1BOX_DISC_MAX_PARTS 16

typedef struct X1Disc X1Disc;

/* Reads len bytes of a part at off; returns the bytes read, <0 on error. */
typedef int64_t (*X1DiscReadFn)(void *opaque, uint64_t off, void *buf, size_t len);

typedef struct X1DiscPart {
    X1DiscReadFn read;
    void *opaque;
    uint64_t size;      /* the part file's size in bytes */
} X1DiscPart;

/* True when head (a file's first bytes, 4 at least) is a compressed image's
 * (CCI, CSO or ZSO). */
bool x1box_disc_probe(const void *head, size_t len);

/* Opens the image made of n parts, in order (n = 1 for one file). NULL on
 * failure, with the reason in err when it is given. */
X1Disc *x1box_disc_open(const X1DiscPart *parts, unsigned n, char *err, size_t err_len);

/* The same over file descriptors, which stay the caller's. */
X1Disc *x1box_disc_open_fds(const int *fds, unsigned n, char *err, size_t err_len);

/* "CCI", "CSO", "ZSO" or "ISO" */
const char *x1box_disc_format(const X1Disc *d);
unsigned x1box_disc_parts(const X1Disc *d);

/* The size of the image it holds, in bytes. */
uint64_t x1box_disc_size(const X1Disc *d);

/* Reads len bytes of the image at off; zeros past its end. False on a
 * damaged block or a failed file read. */
bool x1box_disc_read(X1Disc *d, uint64_t off, void *buf, size_t len);

void x1box_disc_close(X1Disc *d);

/* For a file name "stem.<n>.ext" with ext a disc image's (iso, xiso, cci,
 * cso, zso): n (1..99), with the stem's length in stem_len when given.
 * Anything else: 0. */
unsigned x1box_disc_split_index(const char *name, size_t *stem_len);

/* For a path that is a split image's first part (stem.1.ext), the paths of
 * the parts after it that exist (stem.2.ext ...), malloc'd, into out; their
 * count is returned. 0 for anything else. Free each with free(). */
unsigned x1box_disc_later_part_paths(const char *path, char *out[X1BOX_DISC_MAX_PARTS - 1]);

/* LZ4's block format into dst until cap bytes are written (bytes after
 * that, an image's padding, are ignored). Returns the bytes written, or -1
 * for input that isn't LZ4. */
int x1box_lz4_decode(const uint8_t *src, size_t n, uint8_t *dst, size_t cap);

#ifdef __cplusplus
}
#endif

#endif
