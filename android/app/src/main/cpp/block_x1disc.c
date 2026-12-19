/*
 * "x1disc" block driver: a CCI, CSO or ZSO disc image, or a split image
 * (name.1.iso, name.2.iso ...), in the DVD drive, read-only, as the plain
 * image it holds (x1box_disc.h). Probed by its magic; a split image's later
 * parts are descriptors the Android front end registers for the drive's
 * file before the machine starts (x1box_disc_set_later_parts), and those
 * make the probe pick this driver for a plain ISO's first part too.
 */
#include "qemu/osdep.h"
#include "qapi/error.h"
#include "block/block-io.h"
#include "block/block_int.h"
#include "qemu/module.h"

#include "x1box_disc.h"

#ifdef __ANDROID__
#include <android/log.h>
#endif

typedef struct BDRVX1DiscState {
    X1Disc *disc;
} BDRVX1DiscState;

static struct {
    char *filename;
    unsigned n;
    int fds[X1BOX_DISC_MAX_PARTS - 1];
} g_later;

/* For the drive whose file is filename: the parts after its first. n = 0
 * clears it. The descriptors stay the caller's and must stay open. */
void x1box_disc_set_later_parts(const char *filename, const int *fds, unsigned n);
void x1box_disc_set_later_parts(const char *filename, const int *fds, unsigned n)
{
    g_free(g_later.filename);
    g_later.filename = NULL;
    g_later.n = 0;
    if (filename && n && n < X1BOX_DISC_MAX_PARTS) {
        g_later.filename = g_strdup(filename);
        memcpy(g_later.fds, fds, n * sizeof(int));
        g_later.n = n;
    }
}

static bool has_later_parts(const char *filename)
{
    return g_later.n && filename && g_later.filename &&
           !strcmp(filename, g_later.filename);
}

static int x1disc_probe(const uint8_t *buf, int buf_size, const char *filename)
{
    if (x1box_disc_probe(buf, buf_size > 0 ? (size_t)buf_size : 0)) {
        return 100;
    }
    return has_later_parts(filename) ? 100 : 0;
}

/* The first part: from the coroutine of a request, or the main loop at
 * open (bdrv_pread works in either). Both hold the graph read lock. */
static int64_t TSA_NO_TSA first_part_read(void *opaque, uint64_t off,
                                          void *buf, size_t len)
{
    BlockDriverState *bs = opaque;
    int ret = bdrv_pread(bs->file, off, len, buf, 0);
    return ret < 0 ? ret : (int64_t)len;
}

static int64_t later_part_read(void *opaque, uint64_t off, void *buf,
                               size_t len)
{
    const int fd = (int)(intptr_t)opaque;
    ssize_t n;
    do {
        n = pread(fd, buf, len, (off_t)off);
    } while (n < 0 && errno == EINTR);
    return n;
}

static int x1disc_open(BlockDriverState *bs, QDict *options, int flags,
                       Error **errp)
{
    BDRVX1DiscState *s = bs->opaque;
    X1DiscPart parts[X1BOX_DISC_MAX_PARTS];
    unsigned n = 1;
    char err[256] = "";
    int64_t size;
    int ret;

    GLOBAL_STATE_CODE();

    bdrv_graph_rdlock_main_loop();
    ret = bdrv_apply_auto_read_only(bs, NULL, errp);
    bdrv_graph_rdunlock_main_loop();
    if (ret < 0) {
        return ret;
    }

    ret = bdrv_open_file_child(NULL, options, "file", bs, errp);
    if (ret < 0) {
        return ret;
    }

    GRAPH_RDLOCK_GUARD_MAINLOOP();

    size = bdrv_getlength(bs->file->bs);
    if (size < 0) {
        error_setg_errno(errp, -size, "can't get the disc image's size");
        return size;
    }
    parts[0] = (X1DiscPart){ first_part_read, bs, (uint64_t)size };
    if (has_later_parts(bs->file->bs->filename) || has_later_parts(bs->filename)) {
        for (unsigned i = 0; i < g_later.n; i++) {
            struct stat st;
            if (fstat(g_later.fds[i], &st) != 0) {
                error_setg_errno(errp, errno, "can't read part %u", i + 2);
                return -errno;
            }
            parts[n++] = (X1DiscPart){ later_part_read,
                                       (void *)(intptr_t)g_later.fds[i],
                                       (uint64_t)st.st_size };
        }
    }
    s->disc = x1box_disc_open(parts, n, err, sizeof(err));
    if (!s->disc) {
        error_setg(errp, "can't open the disc image: %s", err);
        return -EINVAL;
    }
#ifdef __ANDROID__
    __android_log_print(ANDROID_LOG_INFO, "xemu-android",
                        "x1disc: %s image in %u part(s), %llu bytes",
                        x1box_disc_format(s->disc), x1box_disc_parts(s->disc),
                        (unsigned long long)x1box_disc_size(s->disc));
#endif
    return 0;
}

static void x1disc_refresh_limits(BlockDriverState *bs, Error **errp)
{
    bs->bl.request_alignment = BDRV_SECTOR_SIZE;
}

static int64_t coroutine_fn GRAPH_RDLOCK
x1disc_co_getlength(BlockDriverState *bs)
{
    BDRVX1DiscState *s = bs->opaque;
    return x1box_disc_size(s->disc);
}

static int coroutine_fn GRAPH_RDLOCK
x1disc_co_preadv(BlockDriverState *bs, int64_t offset, int64_t bytes,
                 QEMUIOVector *qiov, BdrvRequestFlags flags)
{
    BDRVX1DiscState *s = bs->opaque;
    const size_t chunk = 256 * 1024;
    uint8_t *buf = g_try_malloc(MIN((int64_t)chunk, bytes));
    int64_t done = 0;
    int ret = 0;

    if (!buf) {
        return -ENOMEM;
    }
    /* No lock: x1box_disc_read keeps no state between reads. */
    while (done < bytes) {
        size_t n = MIN(chunk, (size_t)(bytes - done));
        if (!x1box_disc_read(s->disc, offset + done, buf, n)) {
            ret = -EIO;
            break;
        }
        qemu_iovec_from_buf(qiov, done, buf, n);
        done += n;
    }
    g_free(buf);
    return ret;
}

static void x1disc_close(BlockDriverState *bs)
{
    BDRVX1DiscState *s = bs->opaque;
    x1box_disc_close(s->disc);
    s->disc = NULL;
}

static BlockDriver bdrv_x1disc = {
    .format_name         = "x1disc",
    .instance_size       = sizeof(BDRVX1DiscState),
    .bdrv_probe          = x1disc_probe,
    .bdrv_open           = x1disc_open,
    .bdrv_child_perm     = bdrv_default_perms,
    .bdrv_refresh_limits = x1disc_refresh_limits,
    .bdrv_co_getlength   = x1disc_co_getlength,
    .bdrv_co_preadv      = x1disc_co_preadv,
    .bdrv_close          = x1disc_close,
    .is_format           = true,
};

static void bdrv_x1disc_init(void)
{
    bdrv_register(&bdrv_x1disc);
}

block_init(bdrv_x1disc_init);
