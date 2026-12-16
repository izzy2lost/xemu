/*
 * hakuX native core — executive, HAL, AV and title services.
 *
 * Ex pool and non-volatile (EEPROM) settings, XBE section loading, object
 * references, DbgPrint, the HAL and AV calls the titles make, and the DPC and
 * interrupt objects (recorded; their guest routines run once the core can
 * call into guest code).
 */
#include "native/kernel/kernel.h"
#include "native/core/xbe_load.h"
#include "native/core/xdvdfs.h"
#include "native/dev/dev.h"
#include "native/kernel/xc_crypto.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

#define POOL_HDR 16u  /* our header before each Ex pool block: its size, then POOL_PAGES */
#define POOL_PAGES 0x53454741u /* "AGES": a block of whole pages, not in the pool */

/* ------------------------------------------------------------------ pool */

/* A block of a page or more takes whole pages of its own and gives them back
 * when freed, as the kernel's pool does (MiAllocatePoolPages): in the pool,
 * a large temporary buffer grew it for good, and that memory never went
 * back to the title (JSRF's stage loads ran out of RAM). */
static uint32_t pool_alloc(NcKernel *k, uint32_t size)
{
    if (size + POOL_HDR > NC_PAGE) {
        const uint32_t len = nc_align_up(size + POOL_HDR, NC_PAGE);
        const uint32_t pa = nc_vm_alloc_phys_high(k->vm, len);
        if (pa != UINT32_MAX) {
            const uint32_t p = NC_CONTIG_WINDOW | pa;
            memset(nc_vm_host(k->vm, p), 0, len);
            nc_vm_wr32(k->vm, p, size);
            nc_vm_wr32(k->vm, p + 4, POOL_PAGES);
            k->pool_ex += len;
            return p + POOL_HDR;
        }
    }
    uint32_t p = nc_pool_alloc(k, size + POOL_HDR);
    if (!p) {
        return 0;
    }
    nc_vm_wr32(k->vm, p, size);
    k->pool_ex += size + POOL_HDR;
    return p + POOL_HDR;
}

/* ExAllocatePool(NumberOfBytes) */
static uint64_t ExAllocatePool(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    return pool_alloc(k, a[0]);
}

/* ExAllocatePoolWithTag(NumberOfBytes, Tag) */
static uint64_t ExAllocatePoolWithTag(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    return pool_alloc(k, a[0]);
}

/* ExFreePool(P) */
static uint64_t ExFreePool(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    if (a[0]) {
        const uint32_t hdr = a[0] - POOL_HDR;
        const uint32_t size = nc_vm_rd32(k->vm, hdr) + POOL_HDR;
        if (nc_vm_rd32(k->vm, hdr + 4) == POOL_PAGES) {
            const uint32_t len = nc_align_up(size, NC_PAGE);
            nc_vm_wr32(k->vm, hdr + 4, 0);
            k->pool_ex -= len;
            nc_vm_free_phys(k->vm, hdr & ~NC_CONTIG_WINDOW, len);
        } else {
            k->pool_ex -= size;
            nc_pool_free(k, hdr, size);
        }
    }
    return 0;
}

/* ExQueryPoolBlockSize(PoolBlock) */
static uint64_t ExQueryPoolBlockSize(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    return nc_vm_rd32(k->vm, a[0] - POOL_HDR);
}

/* ------------------------------------------------- non-volatile settings */

/* The console's EEPROM (256 bytes), kept as <hdd>/eeprom.bin so it stays the
 * same from boot to boot, like the chip: titles sign saves with keys derived
 * from it (XAPI reads the whole image, XC_MAX_ALL, for console-bound
 * signatures), and a different one each boot makes every save "damaged".
 * Every setting is served from this one image. Layout: encrypted section
 * (hash 0x00, confounder 0x14, HD key 0x1C, game region 0x2C), factory
 * section (checksum 0x30, serial 0x34, MAC 0x40, online key 0x48, AV region
 * 0x58), user section (checksum 0x60, time zone 0x64-0x8F, language 0x90,
 * video 0x94, audio 0x98, parental games 0x9C / password 0xA0 / movies 0xA4,
 * online addresses 0xA8-0xB7, misc 0xB8, DVD region 0xBC). */
#define EEPROM_SIZE 0x100u
#define REG_BINARY 3
#define REG_DWORD 4
#define XC_MAX_OS 0xFFu                 /* the user section, whole */
#define XC_MAX_FACTORY 0x1FFu           /* the factory section, whole */
#define XC_ENCRYPTED_SECTION 0xFFFEu
#define XC_MAX_ALL 0xFFFFu

typedef struct NvSetting {
    uint16_t index, offset, size;
} NvSetting;

static const NvSetting k_nv[] = {
    {0x00, 0x64, 4}, {0x01, 0x68, 4},  {0x02, 0x6C, 4},  {0x03, 0x78, 4},  {0x04, 0x7C, 4},
    {0x05, 0x88, 4}, {0x06, 0x8C, 4},  {0x07, 0x90, 4},  {0x08, 0x94, 4},  {0x09, 0x98, 4},
    {0x0A, 0x9C, 4}, {0x0B, 0xA0, 4},  {0x0C, 0xA4, 4},  {0x0D, 0xA8, 4},  {0x0E, 0xAC, 4},
    {0x0F, 0xB0, 4}, {0x10, 0xB4, 4},  {0x11, 0xB8, 4},  {0x12, 0xBC, 4},
    {0x100, 0x34, 12}, {0x101, 0x40, 6}, {0x102, 0x48, 16}, {0x103, 0x58, 4}, {0x104, 0x2C, 4},
    /* the sections whole: Splinter Cell Chaos Theory reads the user section
     * (XC_MAX_OS) and, refused, asked again and again */
    {XC_MAX_OS, 0x60, 0x60}, {XC_MAX_FACTORY, 0x30, 0x30},
    {XC_ENCRYPTED_SECTION, 0x00, 0x30}, {XC_MAX_ALL, 0x00, EEPROM_SIZE},
};

static uint8_t g_eeprom[EEPROM_SIZE];
static bool g_eeprom_ready;

/* The app's video settings (nc_kernel_set_video). */
static int64_t g_video_flags = -1;
static int g_av_pack = NC_AV_PACK_HDTV;

void nc_kernel_set_video(int64_t flags, int av_pack)
{
    g_video_flags = flags;
    g_av_pack = av_pack;
}

/* x1box: the console keys of xemu's console (nc_kernel_set_console_keys),
 * so that saves are signed as xemu signs them: one hard disk for both
 * cores. */
static uint8_t g_cert_key[16], g_console_hd[16];
static bool g_have_cert, g_have_hd;

void nc_kernel_set_console_keys(const uint8_t *cert_key, const uint8_t *hd_key)
{
    g_have_cert = cert_key != NULL;
    g_have_hd = hd_key != NULL;
    if (cert_key) {
        memcpy(g_cert_key, cert_key, 16);
    }
    if (hd_key) {
        memcpy(g_console_hd, hd_key, 16);
    }
}

/* The app's language (nc_kernel_set_language); 0 keeps the stored one. */
static int g_language;

void nc_kernel_set_language(int language)
{
    g_language = language >= 1 && language <= 9 ? language : 0;
}

/* The app's time zone (nc_kernel_set_time_zone): minutes east of UTC. */
static int g_tz_minutes;

void nc_kernel_set_time_zone(int minutes_east)
{
    g_tz_minutes = minutes_east;
}

/* The Xbox EEPROM section checksum: ones' complement of the carry-folded sum. */
static uint32_t eeprom_checksum(const uint8_t *p, unsigned len)
{
    uint32_t high = 0, low = 0;
    for (unsigned i = 0; i + 4 <= len; i += 4) {
        const uint32_t v = nc_rd32(p + i);
        high += (uint32_t)(((uint64_t)low + v) >> 32);
        low += v;
    }
    return ~(high + low);
}

static void eeprom_seal(void)
{
    nc_wr32(g_eeprom + 0x30, eeprom_checksum(g_eeprom + 0x34, 0x2C));
    nc_wr32(g_eeprom + 0x60, eeprom_checksum(g_eeprom + 0x64, 0x5C));
}

static void eeprom_path(char *p, size_t len)
{
    snprintf(p, len, "%s/eeprom.bin", nc_io_hdd_root());
}

/* A new console's EEPROM: a fixed serial and MAC, English, stereo, no
 * parental limits, the region of the first title it runs. */
static void eeprom_create(NcKernel *k)
{
    const bool pal = k->game_region == 4;
    memset(g_eeprom, 0, sizeof(g_eeprom));
    nc_wr32(g_eeprom + 0x2C, k->game_region ? k->game_region : 1);
    memcpy(g_eeprom + 0x34, "000000000001", 12);
    static const uint8_t mac[6] = {0x00, 0x50, 0xF2, 0x00, 0x00, 0x01};
    memcpy(g_eeprom + 0x40, mac, sizeof(mac));
    nc_wr32(g_eeprom + 0x58, pal ? 0x00800300u : 0x00400100u); /* PAL-I / NTSC-M */
    nc_wr32(g_eeprom + 0x90, 1);                                 /* English */
    nc_wr32(g_eeprom + 0xBC, pal ? 2 : 1);                       /* DVD region */
    eeprom_seal();
}

static void eeprom_store(void)
{
    char p[320];
    eeprom_path(p, sizeof(p));
    FILE *out = fopen(p, "wb");
    if (!out || fwrite(g_eeprom, 1, sizeof(g_eeprom), out) != sizeof(g_eeprom)) {
        nc_log("hakuX-native", "ex: can't keep the EEPROM in %s", p);
    }
    if (out) {
        fflush(out);
        fsync(fileno(out));
        fclose(out);
    }
}

static uint8_t *eeprom(NcKernel *k)
{
    if (!g_eeprom_ready) {
        char p[320];
        eeprom_path(p, sizeof(p));
        FILE *in = fopen(p, "rb");
        const bool have = in && fread(g_eeprom, 1, sizeof(g_eeprom), in) == sizeof(g_eeprom);
        if (in) {
            fclose(in);
        }
        if (!have) {
            eeprom_create(k);
            eeprom_store();
            nc_log("hakuX-native", "ex: new console EEPROM in %s", p);
        }
        /* Every console got the same MAC (eeprom_create's, 00:50:F2:00:00:01):
         * two on one LAN must differ for System Link, so this one takes a
         * random one of the prefix, kept. Saves are signed with the HD key,
         * not the MAC: they stay valid. */
        static const uint8_t k_shared_mac[6] = {0x00, 0x50, 0xF2, 0x00, 0x00, 0x01};
        if (!memcmp(g_eeprom + 0x40, k_shared_mac, sizeof(k_shared_mac))) {
            do {
                arc4random_buf(g_eeprom + 0x43, 3);
            } while (!memcmp(g_eeprom + 0x40, k_shared_mac, sizeof(k_shared_mac)));
            eeprom_seal();
            eeprom_store();
            nc_log("hakuX-native", "ex: this console's MAC is now %02x:%02x:%02x:%02x:%02x:%02x", g_eeprom[0x40],
                   g_eeprom[0x41], g_eeprom[0x42], g_eeprom[0x43], g_eeprom[0x44], g_eeprom[0x45]);
        }
        /* The HD key, which titles sign their saves with, was the 16 bytes
         * at 0x36 (serial and MAC); it is kept in its own field (0x1C, the
         * encrypted section's) from now on, so a new serial or MAC leaves
         * every save valid. */
        static const uint8_t k_zero16[16];
        if (!memcmp(g_eeprom + 0x1C, k_zero16, 16)) {
            memcpy(g_eeprom + 0x1C, g_eeprom + 0x36, 16);
            eeprom_store();
        }
        /* x1box: xemu's console's HD key, kept, so that saves locked to the
         * console are xemu's too (the app re-signs the ones made before:
         * HakuxSaveResigner, which keeps the key this had) */
        if (g_have_hd && memcmp(g_eeprom + 0x1C, g_console_hd, 16)) {
            memcpy(g_eeprom + 0x1C, g_console_hd, 16);
            eeprom_store();
            nc_log("hakuX-native", "ex: the HD key is xemu's console's now");
        }
        /* Every console had the same serial (eeprom_create's) and an empty
         * online key: Insignia (Xbox Live) tells consoles apart by them, so
         * this one takes its own, kept. */
        if (!memcmp(g_eeprom + 0x34, "000000000001", 12)) {
            uint8_t r[12];
            arc4random_buf(r, sizeof(r));
            for (int i = 0; i < 12; i++) {
                g_eeprom[0x34 + i] = (uint8_t)('0' + r[i] % 10);
            }
            if (g_eeprom[0x34] == '0') {
                g_eeprom[0x34] = '1';
            }
            if (!memcmp(g_eeprom + 0x48, k_zero16, 16)) {
                arc4random_buf(g_eeprom + 0x48, 16);
            }
            eeprom_seal();
            eeprom_store();
            nc_log("hakuX-native", "ex: this console's serial is now %.12s, with an online key of its own",
                   (const char *)g_eeprom + 0x34);
        }
        /* The regions follow the running title (a library mixes NTSC and
         * PAL discs); the rest stays as stored. A title always sees the
         * same image. */
        const bool pal = k->game_region == 4;
        nc_wr32(g_eeprom + 0x2C, k->game_region ? k->game_region : 1);
        nc_wr32(g_eeprom + 0x58, pal ? 0x00800300u : 0x00400100u);
        nc_wr32(g_eeprom + 0xBC, pal ? 2 : 1);
        /* So do the video settings: the app's (widescreen, 480p...). */
        if (g_video_flags >= 0) {
            nc_wr32(g_eeprom + 0x94, (uint32_t)g_video_flags);
        }
        if (g_language) {
            nc_wr32(g_eeprom + 0x90, (uint32_t)g_language);
        }
        /* And the time zone, the phone's: its offset from UTC now as the
         * bias (UTC = local time + bias, minutes), without daylight saving
         * rules of its own (no names, dates or standard / daylight biases). */
        nc_wr32(g_eeprom + 0x64, (uint32_t)-g_tz_minutes);
        memset(g_eeprom + 0x68, 0, 8);
        memset(g_eeprom + 0x78, 0, 8);
        memset(g_eeprom + 0x88, 0, 8);
        eeprom_seal();
        g_eeprom_ready = true;
        nc_log("hakuX-native", "ex: video flags %08x, AV pack %d, language %u, time zone bias %d min",
               nc_rd32(g_eeprom + 0x94), g_av_pack, nc_rd32(g_eeprom + 0x90), (int32_t)nc_rd32(g_eeprom + 0x64));
    }
    return g_eeprom;
}

static const NvSetting *nv_find(uint32_t index)
{
    static int no_sections = -1;        /* debug: NC_NV_NO_SECTIONS=1, XC_MAX_OS / FACTORY unknown (A/B) */
    if (no_sections < 0) {
        no_sections = getenv("NC_NV_NO_SECTIONS") != NULL;
    }
    if (no_sections && (index == XC_MAX_OS || index == XC_MAX_FACTORY)) {
        return NULL;
    }
    for (unsigned i = 0; i < sizeof(k_nv) / sizeof(k_nv[0]); i++) {
        if (k_nv[i].index == index) {
            return &k_nv[i];
        }
    }
    return NULL;
}

/* ExQueryNonVolatileSetting(ValueIndex, Type, Value, ValueLength, ResultLength) */
static uint64_t ExQueryNonVolatileSetting(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    const NvSetting *s = nv_find(a[0]);
    if (!s) {
        nc_log("hakuX-native", "ex: non-volatile setting 0x%x not known", a[0]);
        return 0xC0000034u; /* STATUS_OBJECT_NAME_NOT_FOUND */
    }
    if (a[1]) {
        nc_vm_wr32(k->vm, a[1], s->size == 4 ? REG_DWORD : REG_BINARY);
    }
    if (a[4]) {
        nc_vm_wr32(k->vm, a[4], s->size);
    }
    if (a[3] < s->size) {
        return 0xC0000023u; /* STATUS_BUFFER_TOO_SMALL */
    }
    memcpy(nc_vm_host(k->vm, a[2]), eeprom(k) + s->offset, s->size);
    return NC_STATUS_SUCCESS;
}

/* ExSaveNonVolatileSetting(ValueIndex, Type, Value, ValueLength): the user
 * section (and the factory AV region, which the dashboard may set) only. */
static uint64_t ExSaveNonVolatileSetting(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    const NvSetting *s = nv_find(a[0]);
    if (!s || s->index > 0x103 || (s->index >= 0x100 && s->index != 0x103)) {
        return 0xC0000022u; /* STATUS_ACCESS_DENIED */
    }
    uint8_t *e = eeprom(k);
    const uint32_t n = a[3] < s->size ? a[3] : s->size;
    memset(e + s->offset, 0, s->size);
    memcpy(e + s->offset, nc_vm_host(k->vm, a[2]), n);
    eeprom_seal();
    eeprom_store();
    return NC_STATUS_SUCCESS;
}

/* ---------------------------------------------------------- XBE sections */

/* XBE section header: Flags 0x00, VirtualAddress 0x04, VirtualSize 0x08, FileAddress 0x0C,
 * FileSize 0x10, SectionName 0x14, SectionReferenceCount 0x18. */
/* A section header's name (SectionName 0x14), for the logs. */
static const char *section_name(NcKernel *k, uint32_t s)
{
    const uint32_t name = nc_vm_rd32(k->vm, s + 0x14);
    return name && nc_vm_phys(k->vm, name) != UINT32_MAX ? (const char *)nc_vm_host(k->vm, name) : "?";
}

static uint64_t XeLoadSection(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    const uint32_t s = a[0];
    uint32_t refs = nc_vm_rd32(k->vm, s + 0x18);
    nc_vm_wr32(k->vm, s + 0x18, refs + 1);
    const uint32_t va = nc_vm_rd32(k->vm, s + 0x04), vsize = nc_vm_rd32(k->vm, s + 0x08);
    nc_log("hakuX-native", "ex: load section %.8s %08x+%x (refs %u)", section_name(k, s), va, vsize, refs + 1);
    if (refs) {
        return NC_STATUS_SUCCESS;
    }
    const uint32_t raw = nc_vm_rd32(k->vm, s + 0x0C), rsize = nc_vm_rd32(k->vm, s + 0x10);
    if (!nc_xbe_back(k->vm, va, vsize)) {
        nc_vm_wr32(k->vm, s + 0x18, 0);
        return NC_STATUS_NO_MEMORY;
    }
    uint8_t *dst = nc_vm_host(k->vm, va);
    memset(dst, 0, vsize);
    if (!nc_disc_read(k->disc, k->xbe_file, raw, dst, rsize < vsize ? rsize : vsize)) {
        return 0xC000009Cu; /* STATUS_DEVICE_DATA_ERROR */
    }
    nc_kernel_section_fixups(k, va, vsize, section_name(k, s));
    nc_cpu_invalidate(k->cpu, va, vsize);
    return NC_STATUS_SUCCESS;
}

/* An unloaded section's pages go back, except those it shares with the
 * headers or with a section still loaded. */
static void section_release(NcKernel *k, uint32_t s, uint32_t va, uint32_t vsize)
{
    const uint32_t base = k->xbe_base, hdr_end = base + nc_vm_rd32(k->vm, base + 0x108);
    const uint32_t nsec = nc_vm_rd32(k->vm, base + 0x11C), secs = nc_vm_rd32(k->vm, base + 0x120);
    for (uint64_t p = va & ~(NC_PAGE - 1); p < (uint64_t)va + vsize; p += NC_PAGE) {
        bool shared = p < hdr_end;
        for (uint32_t i = 0; i < nsec && !shared; i++) {
            const uint32_t o = secs + i * 0x38;
            if (o == s || !nc_vm_rd32(k->vm, o + 0x18)) {
                continue;
            }
            const uint32_t ova = nc_vm_rd32(k->vm, o + 0x04), osize = nc_vm_rd32(k->vm, o + 0x08);
            shared = ova < p + NC_PAGE && (uint64_t)ova + osize > p;
        }
        const uint32_t pa = nc_vm_phys(k->vm, (uint32_t)p);
        if (!shared && pa != UINT32_MAX) {
            nc_vm_unmap(k->vm, (uint32_t)p, NC_PAGE);
            nc_vm_free_phys(k->vm, pa, NC_PAGE);
        }
    }
}

static uint64_t XeUnloadSection(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    const uint32_t s = a[0];
    uint32_t refs = nc_vm_rd32(k->vm, s + 0x18);
    if (!refs) {
        return NC_STATUS_INVALID_PARAMETER;
    }
    nc_vm_wr32(k->vm, s + 0x18, refs - 1);
    nc_log("hakuX-native", "ex: unload section %.8s (refs %u)", section_name(k, s), refs - 1);
    if (refs == 1) {
        const uint32_t va = nc_vm_rd32(k->vm, s + 0x04), vsize = nc_vm_rd32(k->vm, s + 0x08);
        section_release(k, s, va, vsize);
        nc_cpu_invalidate(k->cpu, va, vsize);
    }
    return NC_STATUS_SUCCESS;
}

/* ---------------------------------------------------------------- objects */

#define NT_CURRENT_THREAD 0xFFFFFFFEu

/* ObReferenceObjectByHandle(Handle, ObjectType, ReturnedObject) */
static uint64_t ObReferenceObjectByHandle(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    uint32_t obj;
    if (a[0] == NT_CURRENT_THREAD) {
        obj = k->current->ethread;
    } else {
        obj = nc_ob_lookup(k, a[0], NULL);
        if (!obj) {
            return NC_STATUS_INVALID_HANDLE;
        }
    }
    const uint32_t hdr = obj - 0x10;
    if (a[1] && nc_vm_rd32(k->vm, hdr + 8) != a[1]) {
        return NC_STATUS_OBJECT_TYPE_MISMATCH;
    }
    nc_vm_wr32(k->vm, hdr, nc_vm_rd32(k->vm, hdr) + 1);
    nc_vm_wr32(k->vm, a[2], obj);
    return NC_STATUS_SUCCESS;
}

/* ObfDereferenceObject(Object) */
static uint64_t ObfDereferenceObject(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    nc_ob_dereference(k, a[0]);
    return 0;
}

/* ------------------------------------------------------------------- Dbg */

/* The guest's string at va in buf (at most len - 1 bytes), as far as its
 * pages are mapped: a title's bad pointer ends it rather than faulting the
 * host. */
static const char *guest_str(NcKernel *k, uint32_t va, char *buf, size_t len)
{
    size_t n = 0;
    for (; n + 1 < len; n++) {
        if ((!n || !((va + n) & (NC_PAGE - 1))) && nc_vm_phys(k->vm, va + (uint32_t)n) == UINT32_MAX) {
            break;
        }
        const char c = *(const char *)nc_vm_host(k->vm, va + (uint32_t)n);
        if (!c) {
            break;
        }
        buf[n] = c;
    }
    buf[n] = 0;
    return buf;
}

/* DbgPrint(Format, ...): the common printf conversions, arguments from the guest stack. */
static uint64_t DbgPrint(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    const uint32_t esp = nc_frame_gpr(f, NC_ESP);
    uint32_t argp = esp + 8; /* after the return address and Format */
    char fmtbuf[512], arg[256];
    const char *fmt = guest_str(k, a[0], fmtbuf, sizeof(fmtbuf));
    char out[512];
    size_t n = 0;
    for (const char *p = fmt; *p && n < sizeof(out) - 32; p++) {
        if (*p != '%') {
            out[n++] = *p;
            continue;
        }
        char spec[16] = "%";
        size_t s = 1;
        p++;
        while (*p && strchr("-+ #0123456789.lh", *p) && s < sizeof(spec) - 2) {
            if (*p != 'l' && *p != 'h') {
                spec[s++] = *p;
            }
            p++;
        }
        if (!*p) {
            break;
        }
        spec[s++] = *p;
        spec[s] = 0;
        uint32_t v = nc_vm_rd32(k->vm, argp);
        switch (*p) {
        case 's': n += (size_t)snprintf(out + n, sizeof(out) - n, spec, v ? guest_str(k, v, arg, sizeof(arg)) : "(null)"); argp += 4; break;
        case 'c': case 'd': case 'i': case 'u': case 'x': case 'X':
            n += (size_t)snprintf(out + n, sizeof(out) - n, spec, v); argp += 4; break;
        case 'p': n += (size_t)snprintf(out + n, sizeof(out) - n, "%08x", v); argp += 4; break;
        case '%': out[n++] = '%'; break;
        default: n += (size_t)snprintf(out + n, sizeof(out) - n, "<%s>", spec); argp += 4; break;
        }
    }
    n = n < sizeof(out) ? n : sizeof(out) - 1;     /* snprintf counts what did not fit */
    while (n && (out[n - 1] == '\n' || out[n - 1] == '\r')) {
        n--;
    }
    out[n] = 0;
    nc_log("hakuX-native-dbg", "%s", out);
    return 0;
}

static uint64_t DbgBreakPoint(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    nc_log("hakuX-native-dbg", "DbgBreakPoint from %08x", nc_vm_rd32(k->vm, nc_frame_gpr(f, NC_ESP)));
    return 0;
}

/* ------------------------------------------------------------- HAL, AV */

static uint32_t g_av_saved;

uint32_t nc_kernel_av_saved(void)
{
    return g_av_saved;
}

void nc_kernel_av_saved_set(uint32_t va)
{
    g_av_saved = va;
}

static uint64_t AvGetSavedDataAddress(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    static unsigned s_logged;
    if (s_logged++ < 4) {
        nc_log("hakuX-native", "AvGetSavedDataAddress: %08x", g_av_saved);
    }
    return g_av_saved;
}

static uint64_t AvSetSavedDataAddress(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    nc_log("hakuX-native", "AvSetSavedDataAddress %08x", a[0]);
    g_av_saved = a[0];
    return 0;
}

#define AV_QUERY_AV_CAPABILITIES 6u
#define AV_STANDARD_MASK         0x00000F00u
#define AV_REFRESH_MASK          0x00C00000u

/* The AV pack as the TV encoder's capabilities (AV_PACK_*) and as the system
 * controller's AV pack register (SMC 0x04) report it. */
static uint32_t av_pack_caps(void)
{
    switch (g_av_pack) {
    case NC_AV_PACK_STANDARD: return 1;
    case NC_AV_PACK_SCART: return 3;
    case NC_AV_PACK_VGA: return 5;
    case NC_AV_PACK_SVIDEO: return 6;
    default: return 4; /* HDTV (component) */
    }
}

static uint32_t av_pack_smc(void)
{
    switch (g_av_pack) {
    case NC_AV_PACK_STANDARD: return 0x06;
    case NC_AV_PACK_SCART: return 0x00;
    case NC_AV_PACK_VGA: return 0x02;
    case NC_AV_PACK_SVIDEO: return 0x04;
    default: return 0x01; /* HDTV (component) */
    }
}

/* AvSendTVEncoderOption(RegisterBase, Option, Param, Result) */
static uint64_t AvSendTVEncoderOption(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    uint32_t r = 0;
    if (a[1] == AV_QUERY_AV_CAPABILITIES) {
        /* The AV pack (the app's: component by default), the factory video
         * standard and refresh, and the user's video flags (480p, 720p,
         * widescreen...): D3D lists its display modes from these. */
        const uint8_t *e = eeprom(k);
        r = av_pack_caps() | (nc_rd32(e + 0x58) & (AV_STANDARD_MASK | AV_REFRESH_MASK)) |
            (nc_rd32(e + 0x94) & ~(AV_STANDARD_MASK | 0xFFu));
    }
    static uint32_t s_logged;
    if (!(s_logged & (1u << (a[1] & 31)))) {
        s_logged |= 1u << (a[1] & 31);
        nc_log("hakuX-native", "av: TV encoder option %u param %08x -> %08x", a[1], a[2], r);
    }
    if (a[3]) {
        nc_vm_wr32(k->vm, a[3], r);
    }
    return 0;
}

/* AV mode encodings: WSS for anamorphic SD, and the two wide HD timings. */
#define AV_MODE_WSS 0x10000000u
#define AV_MODE_720P 0x880B0A02u
#define AV_MODE_1080I 0x880E0C03u

/* AvSetDisplayMode(RegisterBase, Step, Mode, Format, Pitch, FrameBuffer) */
static uint64_t AvSetDisplayMode(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    nc_log("hakuX-native", "av: display mode %08x format %08x pitch %u fb %08x", a[2], a[3], a[4], a[5]);
    if (a[2]) {
        const uint32_t mode = a[2];
        nc_dev_av_set_widescreen((mode & AV_MODE_WSS) || mode == AV_MODE_720P || mode == AV_MODE_1080I);
        /* AV mode bit 30: the 50 Hz modes (PAL 576-line timings, as
         * 0x58030314 is); the 480-line, 480p and HD modes are 60 Hz. */
        nc_dev_nv2a_refresh(a[2] & 0x40000000u ? 50 : 60);
        nc_dev_nv2a_display_mode(a[4], a[3], a[2] & 0x40000000u ? 50 : 60);
    }
    /* The kernel points the scanout at the frame buffer. D3D flips move it
     * after; nxdk's XVideoSetMode never does, its programs (SDL, the Insignia
     * Setup Assistant) draw into this one with the CPU. */
    if (a[5]) {
        nc_dev_nv2a_display_start(a[5] & 0x7FFFFFFFu);
    }
    return 0;
}

/* HalReadWritePCISpace(BusNumber, SlotNumber, RegisterNumber, Buffer, Length, WritePCISpace) */
static uint64_t HalReadWritePCISpace(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    nc_log("hakuX-native", "hal: PCI %s bus %u slot %u reg %02x len %u", a[5] & 0xff ? "write" : "read", a[0], a[1],
           a[2], a[4]);
    if (!(a[5] & 0xff)) {
        memset(nc_vm_host(k->vm, a[3]), 0, a[4]);
    }
    return 0;
}

static uint64_t HalNothing(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    return 0;
}

/* PhyGetLinkState(Update): XNET_ETHERNET_LINK_* flags, a 100 Mb/s full-duplex
 * link while System Link has a wire (nvnet.c), else 0: the cable is out. */
static uint64_t PhyGetLinkState(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    const uint32_t state = nc_dev_nvnet_link_up() ? 0x01u | 0x02u | 0x08u : 0; /* ACTIVE | 100MBPS | FULL_DUPLEX */
    static bool logged;
    if (!logged) {
        logged = true;
        nc_log("hakuX-native", "phy: the title asks for the link: %s", state ? "up, 100 Mb/s full duplex" : "down");
    }
    return state;
}

static uint32_t data_va(NcKernel *k, const char *name);

void nc_kernel_relaunch_file(char *out, size_t n)
{
    snprintf(out, n, "%s/../relaunch.bin", nc_io_hdd_root());
}

/* LAUNCH_DATA_PAGE: Header { LaunchDataType, TitleId, szLaunchPath[520], Flags },
 * then LaunchData at +0x400. XAPI's XLaunchNewImage stores the path as the
 * device directory, ';', the file name ("\Device\CdRom0;morrowind.xbe"). */
#define LAUNCH_PATH_OFF 8
#define LAUNCH_PATH_LEN 520

bool nc_kernel_launch_xbe(const uint8_t page[NC_LAUNCH_PAGE], char *out, size_t n)
{
    char p[LAUNCH_PATH_LEN + 1];
    memcpy(p, page + LAUNCH_PATH_OFF, LAUNCH_PATH_LEN);
    p[LAUNCH_PATH_LEN] = 0;
    static const char cd[] = "\\Device\\CdRom0";
    if (strncasecmp(p, cd, sizeof(cd) - 1) != 0) {
        return false;
    }
    const char *rest = p + sizeof(cd) - 1;
    size_t m = 0;
    if (*rest != '\\' && *rest != ';' && m + 1 < n) {
        out[m++] = '\\';
    }
    for (; *rest && m + 1 < n; rest++) {
        out[m++] = *rest == ';' ? '\\' : *rest;
    }
    out[m] = 0;
    return m > 1;
}

void nc_kernel_launch_path(const uint8_t page[NC_LAUNCH_PAGE], char *out, size_t n)
{
    snprintf(out, n, "%.*s", LAUNCH_PATH_LEN, (const char *)page + LAUNCH_PATH_OFF);
}

bool nc_kernel_hdd_path(const char *p, int *part, char *dir, size_t dn, char *file, size_t fn)
{
    static const char hd[] = "\\Device\\Harddisk0\\Partition";
    if (strncasecmp(p, hd, sizeof(hd) - 1) != 0 || p[sizeof(hd) - 1] < '1' || p[sizeof(hd) - 1] > '9') {
        return false;
    }
    *part = p[sizeof(hd) - 1] - '0';
    const char *rest = p + sizeof(hd);
    /* "dir;file" (XLaunchNewImage's, the dashboard's), or a whole path (Halo 2's
     * title update, "...\\TDATA\\4d530064\\$u\\default.xbe") */
    const char *semi = strchr(rest, ';');
    if (!semi) {
        semi = strrchr(rest, '\\');
    }
    if (!semi || !semi[1]) {
        return false;
    }
    while (*rest == '\\') {
        rest++;
    }
    size_t dl = rest < semi ? (size_t)(semi - rest) : 0;
    while (dl && rest[dl - 1] == '\\') {
        dl--;
    }
    snprintf(dir, dn, "%.*s", (int)dl, rest);
    snprintf(file, fn, "%s", semi + 1);
    return true;
}

bool nc_kernel_launch_hdd(const uint8_t page[NC_LAUNCH_PAGE], int *part, char *dir, size_t dn, char *file,
                          size_t fn)
{
    char p[LAUNCH_PATH_LEN + 1];
    nc_kernel_launch_path(page, p, sizeof(p));
    return nc_kernel_hdd_path(p, part, dir, dn, file, fn);
}

void nc_kernel_launch_page_restore(NcKernel *k, const uint8_t page[NC_LAUNCH_PAGE])
{
    const uint32_t slot = data_va(k, "LaunchDataPage");
    const uint32_t va = slot ? nc_mm_contig_alloc(k, NC_LAUNCH_PAGE) : 0;
    if (!va) {
        nc_log("hakuX-native", "relaunch: no launch data page for the title");
        return;
    }
    memcpy(nc_vm_host(k->vm, va), page, NC_LAUNCH_PAGE);
    nc_vm_wr32(k->vm, slot, va);
}

/* HalReturnToFirmware(Routine): 2 (ReturnFirmwareQuickReboot) with a launch
 * data page is XLaunchNewImage. The core can't reboot in place (its state
 * lives for one run), so the page goes to a file and the app starts the core
 * again (NativeCoreActivity), which boots the XBE the page names. */
static uint64_t HalReturnToFirmware(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    const uint32_t slot = data_va(k, "LaunchDataPage");
    const uint32_t page = slot ? nc_vm_rd32(k->vm, slot) : 0;
    char xbe[LAUNCH_PATH_LEN] = "", dir[LAUNCH_PATH_LEN], file[LAUNCH_PATH_LEN];
    int part;
    if (a[0] == 2 && page &&
        (nc_kernel_launch_xbe(nc_vm_host(k->vm, page), xbe, sizeof(xbe)) ||
         (nc_kernel_launch_hdd(nc_vm_host(k->vm, page), &part, dir, sizeof(dir), file, sizeof(file)) &&
          snprintf(xbe, sizeof(xbe), "Partition%d\\%s%s%s", part, dir, *dir ? "\\" : "", file) > 0))) {
        char path[512];
        nc_kernel_relaunch_file(path, sizeof(path));
        FILE *fp = fopen(path, "wb");
        const bool ok = fp && fwrite(nc_vm_host(k->vm, page), 1, NC_LAUNCH_PAGE, fp) == NC_LAUNCH_PAGE;
        if (fp) {
            fclose(fp);
        }
        if (ok) {
            k->relaunch = true;
            nc_mm_keep_save(k, g_av_saved);
            nc_kernel_request_stop(k, f, "relaunch into %s (launch type %u)", xbe, nc_vm_rd32(k->vm, page));
            return 0;
        }
        nc_log("hakuX-native", "relaunch: can't write %s", path);
    }
    char launch[LAUNCH_PATH_LEN + 1] = "";
    if (page) {
        memcpy(launch, nc_vm_host(k->vm, page + LAUNCH_PATH_OFF), LAUNCH_PATH_LEN);
    }
    /* the title is done (the dashboard, a reboot): the game closes */
    k->quit = true;
    nc_kernel_request_stop(k, f, "title returned to the firmware (routine %u%s%s)", a[0],
                           page ? ", launch path " : "", launch);
    return 0;
}

/* ExReadWriteRefurbInfo(RefurbInfo, ValueLength, DoWrite): the hard disk's
 * refurb record (power cycles, first set time). Read: none kept (zeros, as
 * a new console's); a write is taken and dropped. Only the dashboard asks. */
static uint64_t ExReadWriteRefurbInfo(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    if (!a[2] && a[0] && a[1] && a[1] <= 0x1000) {
        memset(nc_vm_host(k->vm, a[0]), 0, a[1]);
    }
    return NC_STATUS_SUCCESS;
}

/* HalEnableSecureTrayEject(): the eject button; no tray here. */
static uint64_t HalEnableSecureTrayEject(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    return 0;
}

/* HalReadSMCTrayState(TrayState, TrayStateChangeCount): closed, no disc.
 * Only the dashboard asks; with a disc it would boot it (the dashboard's own
 * image when it runs from one). */
static uint64_t HalReadSMCTrayState(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    if (a[0]) {
        nc_vm_wr32(k->vm, a[0], 0x40);      /* SMC_TRAY_STATE_CLOSED, no media */
    }
    if (a[1]) {
        nc_vm_wr32(k->vm, a[1], 0);
    }
    return NC_STATUS_SUCCESS;
}

static uint64_t HalInitiateShutdown(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    k->quit = true;
    nc_kernel_request_stop(k, f, "title shut the console down");
    return 0;
}

/* HalReadSMBusValue(Address, Command, ReadWord, DataValue): SMC version, tray, AV pack. */
static uint64_t HalReadSMBusValue(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    static const char version[3] = {'P', '0', '1'};
    static unsigned version_idx;
    uint32_t v = 0;
    if ((a[0] & 0xFE) == 0x20) {
        switch (a[1]) {
        case 0x01: v = (uint8_t)version[version_idx++ % 3]; break;
        case 0x03: v = 0x60; break; /* tray closed, media present */
        case 0x04: v = av_pack_smc(); break; /* the AV pack, as the TV encoder reports it */
        default: break;
        }
    }
    if (a[3]) {
        nc_vm_wr32(k->vm, a[3], v);
    }
    return NC_STATUS_SUCCESS;
}

/* ------------------------------------------------- caches, network PHY */

static uint64_t FscGetCacheSize(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    return 16;
}

static uint64_t KeBugCheck(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    nc_kernel_request_stop(k, f, "KeBugCheck(%08x) from %08x", a[0], nc_vm_rd32(k->vm, nc_frame_gpr(f, NC_ESP)));
    return 0;
}

/* ----------------------------------------------------------- DPC objects */

/* KDPC: Type 0x00, Inserted 0x02, DpcListEntry 0x04, DeferredRoutine 0x0C, DeferredContext 0x10,
 * SystemArgument1 0x14, SystemArgument2 0x18. */
static uint64_t KeInitializeDpc(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    uint8_t *d = nc_vm_host(k->vm, a[0]);
    memset(d, 0, 0x1C);
    d[0] = 19; /* DpcObject */
    nc_vm_wr32(k->vm, a[0] + 0x0C, a[1]);
    nc_vm_wr32(k->vm, a[0] + 0x10, a[2]);
    return 0;
}

/* KeSaveFloatingPointState / KeRestoreFloatingPointState: guest FPU state stays put. */
static uint64_t KeFloatingPointState(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    return NC_STATUS_SUCCESS;
}

/* ----------------------------------------------------- title information */

static uint32_t data_va(NcKernel *k, const char *name)
{
    for (unsigned o = 1; o < NC_KORDINAL_MAX; o++) {
        const NcKExport *e = nc_kernel_export(o);
        if (e && e->abi == NC_KABI_DATA && strcmp(e->name, name) == 0) {
            return k->data_va[o];
        }
    }
    return 0;
}

void nc_kernel_title_loaded(NcKernel *k, const NcDisc *disc, const NcDiscFile *xbe, uint32_t xbe_base,
                            uint32_t image_size)
{
    nc_dev_av_set_widescreen(false);
    k->disc = disc;
    k->xbe_file = xbe;
    k->xbe_base = xbe_base;
    k->xbe_size = image_size;
    nc_mm_note_image(xbe_base, image_size);

    /* Certificate (header 0x118): GameRegion at 0xA0. */
    const uint32_t cert = nc_vm_rd32(k->vm, xbe_base + 0x118);
    const uint32_t region = nc_vm_rd32(k->vm, cert + 0xA0);
    k->game_region = region & 1 ? 1 : region & 2 ? 2 : region & 4 ? 4 : 1;

    /* XeImageFileName: ANSI_STRING { Length, MaximumLength, Buffer }. */
    const char *path = k->image_path[0] ? k->image_path : "\\Device\\CdRom0\\default.xbe";
    const uint32_t len = (uint32_t)strlen(path) + 1;
    uint32_t buf = nc_pool_alloc(k, len);
    memcpy(nc_vm_host(k->vm, buf), path, len);
    uint32_t s = data_va(k, "XeImageFileName");
    if (s) {
        *(uint16_t *)nc_vm_host(k->vm, s) = (uint16_t)(len - 1);
        *(uint16_t *)nc_vm_host(k->vm, s + 2) = (uint16_t)len;
        nc_vm_wr32(k->vm, s + 4, buf);
    }
    nc_kernel_set_hd_key(k);

    /* XGetAVPack returns *HalBootSMCVideoMode: the SMC's AV pack register,
     * which the kernel reads at boot. Left 0 it is SCART, and a title that
     * gates its HD modes on component (Halo 2) stayed in 480i. */
    s = data_va(k, "HalBootSMCVideoMode");
    if (s) {
        nc_vm_wr32(k->vm, s, av_pack_smc());
    }
}

const uint8_t *nc_kernel_eeprom(NcKernel *k)
{
    return eeprom(k);
}

/*
 * x1box: the title's keys as the console's kernel makes them at its start,
 * each HMAC-SHA1(the certificate key, the key the XBE's certificate holds)
 * cut to 16 bytes: XboxSignatureKey (its saves, certificate +0xC0),
 * XboxLANKey (System Link, +0xB0), XboxAlternateSignatureKeys (the saves of
 * the alternate title IDs it reads, +0xD0, 16 of them). Without the
 * certificate key (no BIOS dump) they stay the zero placeholders.
 */
static void derive_keys(NcKernel *k, const char *name, uint32_t src, unsigned n)
{
    const uint32_t va = data_va(k, name);
    if (!va) {
        return;
    }
    for (unsigned i = 0; i < n; i++) {
        uint8_t d[20];
        nc_hmac_sha1(g_cert_key, 16, nc_vm_host(k->vm, src + 16 * i), 16, NULL, 0, d);
        memcpy(nc_vm_host(k->vm, va + 16 * i), d, 16);
    }
}

static void set_title_keys(NcKernel *k)
{
    if (!g_have_cert || !k->xbe_base) {
        return;
    }
    const uint32_t cert = nc_vm_rd32(k->vm, k->xbe_base + 0x118);
    if (nc_vm_phys(k->vm, cert) == UINT32_MAX || nc_vm_phys(k->vm, cert + 0x1CF) == UINT32_MAX ||
        nc_vm_rd32(k->vm, cert) < 0x1D0) {
        nc_log("hakuX-native", "ex: the title's certificate has no keys: they stay zero");
        return;
    }
    derive_keys(k, "XboxSignatureKey", cert + 0xC0, 1);
    derive_keys(k, "XboxLANKey", cert + 0xB0, 1);
    derive_keys(k, "XboxAlternateSignatureKeys", cert + 0xD0, 16);
}

void nc_kernel_set_hd_key(NcKernel *k)
{
    const uint32_t va = data_va(k, "XboxHDKey");
    if (va) {
        memcpy(nc_vm_host(k->vm, va), eeprom(k) + 0x1C, 16);   /* see eeprom() */
    }
    set_title_keys(k);
}

/* ------------------------------------------- interlocked lists, 64-bit */

/* A kernel call runs with the guest's one CPU held: none of these can be
 * interrupted by a guest thread or ISR, which is what the Xbox kernel's
 * spinlock (cli on its one CPU) and cmpxchg8b give. LIST_ENTRY: Flink,
 * Blink. SLIST_HEADER: Next, Depth (16), Sequence (16). */

static uint64_t rd64(NcKernel *k, uint32_t va)
{
    return (uint64_t)nc_vm_rd32(k->vm, va) | (uint64_t)nc_vm_rd32(k->vm, va + 4) << 32;
}

static void wr64(NcKernel *k, uint32_t va, uint64_t v)
{
    nc_vm_wr32(k->vm, va, (uint32_t)v);
    nc_vm_wr32(k->vm, va + 4, (uint32_t)(v >> 32));
}

/* ExInterlockedAddLargeInteger(Addend, Increment, Lock) -> the old value */
static uint64_t ExInterlockedAddLargeInteger(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    const uint64_t old = rd64(k, a[0]);
    wr64(k, a[0], old + ((uint64_t)a[1] | (uint64_t)a[2] << 32));
    return old;
}

/* ExInterlockedAddLargeStatistic(Addend, Increment: ULONG), fastcall */
static uint64_t ExInterlockedAddLargeStatistic(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    wr64(k, a[0], rd64(k, a[0]) + a[1]);
    return 0;
}

/* ExInterlockedCompareExchange64(Destination, Exchange, Comparand), fastcall:
 * the old value; Exchange and Comparand point at theirs */
static uint64_t ExInterlockedCompareExchange64(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    const uint64_t old = rd64(k, a[0]);
    if (old == rd64(k, a[2])) {
        wr64(k, a[0], rd64(k, a[1]));
    }
    return old;
}

/* ExfInterlockedInsertHeadList(ListHead, ListEntry), fastcall -> the old first entry, NULL if it was empty */
static uint64_t ExfInterlockedInsertHeadList(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    const uint32_t head = a[0], e = a[1], first = nc_vm_rd32(k->vm, head);
    nc_vm_wr32(k->vm, e, first);
    nc_vm_wr32(k->vm, e + 4, head);
    nc_vm_wr32(k->vm, first + 4, e);
    nc_vm_wr32(k->vm, head, e);
    return first == head ? 0 : first;
}

/* ExfInterlockedInsertTailList(ListHead, ListEntry), fastcall -> the old last entry, NULL if it was empty */
static uint64_t ExfInterlockedInsertTailList(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    const uint32_t head = a[0], e = a[1], last = nc_vm_rd32(k->vm, head + 4);
    nc_vm_wr32(k->vm, e, head);
    nc_vm_wr32(k->vm, e + 4, last);
    nc_vm_wr32(k->vm, last, e);
    nc_vm_wr32(k->vm, head + 4, e);
    return last == head ? 0 : last;
}

/* ExfInterlockedRemoveHeadList(ListHead), fastcall -> the entry removed, NULL if empty */
static uint64_t ExfInterlockedRemoveHeadList(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    const uint32_t head = a[0], first = nc_vm_rd32(k->vm, head);
    if (first == head) {
        return 0;
    }
    const uint32_t next = nc_vm_rd32(k->vm, first);
    nc_vm_wr32(k->vm, head, next);
    nc_vm_wr32(k->vm, next + 4, head);
    return first;
}

/* InterlockedPushEntrySList(ListHead, ListEntry), fastcall -> the old first entry */
static uint64_t InterlockedPushEntrySList(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    const uint32_t first = nc_vm_rd32(k->vm, a[0]), ds = nc_vm_rd32(k->vm, a[0] + 4);
    nc_vm_wr32(k->vm, a[1], first);
    nc_vm_wr32(k->vm, a[0], a[1]);
    nc_vm_wr32(k->vm, a[0] + 4, ds + 0x00010001u);     /* Depth + 1, Sequence + 1 */
    return first;
}

/* InterlockedPopEntrySList(ListHead), fastcall -> the entry taken, NULL if empty */
static uint64_t InterlockedPopEntrySList(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    const uint32_t first = nc_vm_rd32(k->vm, a[0]);
    if (!first) {
        return 0;
    }
    nc_vm_wr32(k->vm, a[0], nc_vm_rd32(k->vm, first));
    const uint32_t ds = nc_vm_rd32(k->vm, a[0] + 4);
    nc_vm_wr32(k->vm, a[0] + 4, (ds & 0xFFFF0000u) | ((ds - 1) & 0xFFFFu));
    return first;
}

/* InterlockedFlushSList(ListHead), fastcall -> the old first entry; the list is empty */
static uint64_t InterlockedFlushSList(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    const uint32_t first = nc_vm_rd32(k->vm, a[0]);
    nc_vm_wr32(k->vm, a[0], 0);
    nc_vm_wr32(k->vm, a[0] + 4, nc_vm_rd32(k->vm, a[0] + 4) & 0xFFFF0000u);
    return first;
}

/* ------------------------------------------------------------ Dbg, Mm debug */

/* DbgBreakPointWithStatus(Status), DbgLoadImageSymbols, DbgUnLoadImageSymbols:
 * no debugger is attached */
static uint64_t DbgNothing(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    return 0;
}

/* DbgPrompt(Prompt, Response, MaximumResponseLength) -> ULONG: no debugger answers */
static uint64_t DbgPrompt(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    char p[256];
    nc_log("hakuX-native-dbg", "DbgPrompt: %s", a[0] ? guest_str(k, a[0], p, sizeof(p)) : "");
    if (a[1] && a[2]) {
        *(char *)nc_vm_host(k->vm, a[1]) = 0;
    }
    return 0;
}

/* The debug kit's extra memory: a retail console has none. */
/* MmDbgAllocateMemory(NumberOfBytes, Protect) -> NULL */
static uint64_t MmDbgAllocateMemory(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    return 0;
}

/* MmDbgWriteCheck(VirtualAddress, Opaque) -> a writable address for it, or NULL */
static uint64_t MmDbgWriteCheck(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    return nc_vm_phys(k->vm, a[0]) == UINT32_MAX ? 0 : a[0];
}

/* KeBugCheckEx(BugCheckCode, Parameter1..4) */
static uint64_t KeBugCheckEx(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    nc_kernel_request_stop(k, f, "KeBugCheckEx(%08x, %08x, %08x, %08x, %08x) from %08x", a[0], a[1], a[2], a[3], a[4],
                           nc_vm_rd32(k->vm, nc_frame_gpr(f, NC_ESP)));
    return 0;
}

/* --------------------------------------------------------------- HAL */

static uint8_t g_smc_scratch;

/* HalWriteSMCScratchRegister(ScratchRegister): the SMC's scratch byte (the
 * dashboard's boot reason flags); kept, nothing reads it back here */
static uint64_t HalWriteSMCScratchRegister(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    g_smc_scratch = (uint8_t)a[0];
    return 0;
}

/* HalRequestSoftwareInterrupt(Request: KIRQL), fastcall: a DISPATCH_LEVEL
 * request runs queued DPCs once the IRQL is below it; APC_LEVEL has nothing
 * to do here (APCs run in alertable waits). HalClearSoftwareInterrupt: nothing
 * stays requested. */
static uint64_t HalRequestSoftwareInterrupt(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    if ((uint8_t)a[0] == 2 && *(uint8_t *)nc_vm_host(k->vm, k->kpcr_va + 0x24) < 2 && nc_dpc_pending()) {
        k->resched = true;
    }
    return 0;
}

/* HalEnableSystemInterrupt(BusInterruptLevel, InterruptMode),
 * HalDisableSystemInterrupt(BusInterruptLevel): a line is delivered while an
 * interrupt object is connected to it (intr.c), which is what the Xbox
 * kernel's KeConnectInterrupt enables it for. */

/* READ_PORT_BUFFER_UCHAR/USHORT/ULONG(Port, Buffer, Count),
 * WRITE_PORT_BUFFER_*: rep ins / rep outs. */
static void port_buffer(NcKernel *k, const uint32_t *a, unsigned bytes, bool out)
{
    for (uint32_t i = 0; i < a[2]; i++) {
        uint8_t *p = nc_vm_host(k->vm, a[1] + i * bytes);
        if (out) {
            uint32_t v = 0;
            memcpy(&v, p, bytes);
            nc_port_out((uint16_t)a[0], bytes, v);
        } else {
            const uint32_t v = nc_port_in((uint16_t)a[0], bytes);
            memcpy(p, &v, bytes);
        }
    }
}

static uint64_t READ_PORT_BUFFER_UCHAR(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    port_buffer(k, a, 1, false);
    return 0;
}

static uint64_t READ_PORT_BUFFER_USHORT(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    port_buffer(k, a, 2, false);
    return 0;
}

static uint64_t READ_PORT_BUFFER_ULONG(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    port_buffer(k, a, 4, false);
    return 0;
}

static uint64_t WRITE_PORT_BUFFER_UCHAR(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    port_buffer(k, a, 1, true);
    return 0;
}

static uint64_t WRITE_PORT_BUFFER_USHORT(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    port_buffer(k, a, 2, true);
    return 0;
}

static uint64_t WRITE_PORT_BUFFER_ULONG(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    port_buffer(k, a, 4, true);
    return 0;
}

void nc_ex_register(NcKernel *k)
{
    nc_kernel_impl(k, "ExInterlockedAddLargeInteger", ExInterlockedAddLargeInteger);
    nc_kernel_impl(k, "ExInterlockedAddLargeStatistic", ExInterlockedAddLargeStatistic);
    nc_kernel_impl(k, "ExInterlockedCompareExchange64", ExInterlockedCompareExchange64);
    nc_kernel_impl(k, "ExfInterlockedInsertHeadList", ExfInterlockedInsertHeadList);
    nc_kernel_impl(k, "ExfInterlockedInsertTailList", ExfInterlockedInsertTailList);
    nc_kernel_impl(k, "ExfInterlockedRemoveHeadList", ExfInterlockedRemoveHeadList);
    nc_kernel_impl(k, "InterlockedPushEntrySList", InterlockedPushEntrySList);
    nc_kernel_impl(k, "InterlockedPopEntrySList", InterlockedPopEntrySList);
    nc_kernel_impl(k, "InterlockedFlushSList", InterlockedFlushSList);
    nc_kernel_impl(k, "DbgBreakPointWithStatus", DbgNothing);
    nc_kernel_impl(k, "DbgLoadImageSymbols", DbgNothing);
    nc_kernel_impl(k, "DbgUnLoadImageSymbols", DbgNothing);
    nc_kernel_impl(k, "DbgPrompt", DbgPrompt);
    nc_kernel_impl(k, "MmDbgAllocateMemory", MmDbgAllocateMemory);
    nc_kernel_impl(k, "MmDbgFreeMemory", DbgNothing);
    nc_kernel_impl(k, "MmDbgQueryAvailablePages", DbgNothing);
    nc_kernel_impl(k, "MmDbgReleaseAddress", DbgNothing);
    nc_kernel_impl(k, "MmDbgWriteCheck", MmDbgWriteCheck);
    nc_kernel_impl(k, "KeBugCheckEx", KeBugCheckEx);
    nc_kernel_impl(k, "HalWriteSMCScratchRegister", HalWriteSMCScratchRegister);
    nc_kernel_impl(k, "HalRequestSoftwareInterrupt", HalRequestSoftwareInterrupt);
    nc_kernel_impl(k, "HalClearSoftwareInterrupt", HalNothing);
    nc_kernel_impl(k, "HalEnableSystemInterrupt", HalNothing);
    nc_kernel_impl(k, "HalDisableSystemInterrupt", HalNothing);
    nc_kernel_impl(k, "FscInvalidateIdleBlocks", HalNothing);
    nc_kernel_impl(k, "READ_PORT_BUFFER_UCHAR", READ_PORT_BUFFER_UCHAR);
    nc_kernel_impl(k, "READ_PORT_BUFFER_USHORT", READ_PORT_BUFFER_USHORT);
    nc_kernel_impl(k, "READ_PORT_BUFFER_ULONG", READ_PORT_BUFFER_ULONG);
    nc_kernel_impl(k, "WRITE_PORT_BUFFER_UCHAR", WRITE_PORT_BUFFER_UCHAR);
    nc_kernel_impl(k, "WRITE_PORT_BUFFER_USHORT", WRITE_PORT_BUFFER_USHORT);
    nc_kernel_impl(k, "WRITE_PORT_BUFFER_ULONG", WRITE_PORT_BUFFER_ULONG);

    nc_kernel_impl(k, "ExAllocatePool", ExAllocatePool);
    nc_kernel_impl(k, "ExAllocatePoolWithTag", ExAllocatePoolWithTag);
    nc_kernel_impl(k, "ExFreePool", ExFreePool);
    nc_kernel_impl(k, "ExQueryPoolBlockSize", ExQueryPoolBlockSize);
    nc_kernel_impl(k, "ExQueryNonVolatileSetting", ExQueryNonVolatileSetting);
    nc_kernel_impl(k, "ExSaveNonVolatileSetting", ExSaveNonVolatileSetting);
    nc_kernel_impl(k, "XeLoadSection", XeLoadSection);
    nc_kernel_impl(k, "XeUnloadSection", XeUnloadSection);
    nc_kernel_impl(k, "ObReferenceObjectByHandle", ObReferenceObjectByHandle);
    nc_kernel_impl(k, "ObfDereferenceObject", ObfDereferenceObject);
    nc_kernel_impl(k, "DbgPrint", DbgPrint);
    nc_kernel_impl(k, "DbgBreakPoint", DbgBreakPoint);
    nc_kernel_impl(k, "AvGetSavedDataAddress", AvGetSavedDataAddress);
    nc_kernel_impl(k, "AvSetSavedDataAddress", AvSetSavedDataAddress);
    nc_kernel_impl(k, "AvSendTVEncoderOption", AvSendTVEncoderOption);
    nc_kernel_impl(k, "AvSetDisplayMode", AvSetDisplayMode);
    nc_kernel_impl(k, "HalReadWritePCISpace", HalReadWritePCISpace);
    nc_kernel_impl(k, "HalRegisterShutdownNotification", HalNothing);
    nc_kernel_impl(k, "HalIsResetOrShutdownPending", HalNothing);
    nc_kernel_impl(k, "HalReturnToFirmware", HalReturnToFirmware);
    nc_kernel_impl(k, "HalReadSMCTrayState", HalReadSMCTrayState);
    nc_kernel_impl(k, "ExReadWriteRefurbInfo", ExReadWriteRefurbInfo);
    nc_kernel_impl(k, "HalEnableSecureTrayEject", HalEnableSecureTrayEject);
    nc_kernel_impl(k, "HalInitiateShutdown", HalInitiateShutdown);
    nc_kernel_impl(k, "HalReadSMBusValue", HalReadSMBusValue);
    nc_kernel_impl(k, "HalWriteSMBusValue", HalNothing);
    nc_kernel_impl(k, "FscGetCacheSize", FscGetCacheSize);
    nc_kernel_impl(k, "FscSetCacheSize", HalNothing);
    nc_kernel_impl(k, "PhyGetLinkState", PhyGetLinkState);
    nc_kernel_impl(k, "PhyInitialize", HalNothing);     /* STATUS_SUCCESS: the PHY is ready (nvnet.c) */
    nc_kernel_impl(k, "KeBugCheck", KeBugCheck);
    nc_kernel_impl(k, "KeStallExecutionProcessor", HalNothing);
    nc_kernel_impl(k, "KeSaveFloatingPointState", KeFloatingPointState);
    nc_kernel_impl(k, "KeRestoreFloatingPointState", KeFloatingPointState);
    nc_kernel_impl(k, "KeInitializeDpc", KeInitializeDpc);
}
