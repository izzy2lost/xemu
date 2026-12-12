/*
 * hakuX native core — boot and run a title.
 */
#include "native/core/core.h"
#include "native/core/xcheat.h"
#include "native/dev/dev.h"
#include "native/dev/usb.h"
#include "native/hle/hle_native.h"
#include "native/core/mmio.h"
#include "native/core/mods.h"
#include "native/state/save.h"

#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <strings.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <unistd.h>

#define MAIN_STACK_SIZE (256u * 1024u)

static NcThread *g_boot;
static bool g_relaunch;
static char g_loadstate[512];   /* boot into this savestate (nc_core_set_loadstate) */
static char g_boot_xbe[512];    /* an XBE on the hard disk to boot (nc_core_set_boot_xbe) */
static bool g_loaded;

void nc_core_set_relaunch(bool on)
{
    g_relaunch = on;
}

void nc_core_set_boot_xbe(const char *path)
{
    snprintf(g_boot_xbe, sizeof(g_boot_xbe), "%s", path ? path : "");
}

void nc_core_set_loadstate(const char *path)
{
    snprintf(g_loadstate, sizeof(g_loadstate), "%s", path ? path : "");
}
static bool core_hook_query(void *opaque, uint32_t eip);

/* The title can't start: why, for the activity's dialog (NC_FATAL_BOOT). */
static bool boot_failed(const char *why)
{
    nc_hle_set_fatal(NC_FATAL_BOOT, why);
    return false;
}

/* A hard-disk folder's files over the disc at prefix (the folder an XBE
 * launched from the hard disk sees as D:); their count. */
static unsigned overlay_folder(NcDisc *disc, const char *host, const char *prefix)
{
    DIR *d = opendir(host);
    unsigned n = 0;
    struct dirent *de;
    while (d && (de = readdir(d))) {
        if (de->d_name[0] == '.') {
            continue;
        }
        char h[512], p[512];
        snprintf(h, sizeof(h), "%s/%s", host, de->d_name);
        snprintf(p, sizeof(p), "%s\\%s", prefix, de->d_name);
        struct stat st;
        if (stat(h, &st) != 0) {
            continue;
        }
        if (S_ISDIR(st.st_mode)) {
            n += overlay_folder(disc, h, p);
        } else if (nc_disc_overlay_file(disc, p, h)) {
            n++;
        }
    }
    if (d) {
        closedir(d);
    }
    return n;
}

/* The game's file is the problem, not the core (NC_FATAL_DISC). */
static bool disc_failed(const char *why)
{
    nc_hle_set_fatal(NC_FATAL_DISC, why);
    return false;
}

bool nc_core_boot(NcCore *c, int disc_fd)
{
    memset(c, 0, sizeof(*c));
    c->disc.fd = -1;
    /* NC_RAM_MB=128 (debug kit size): a dev switch for memory investigations. */
    const char *mb = getenv("NC_RAM_MB");
    /* A Chihiro has 128 MiB too. */
    const uint32_t ram = (mb && atoi(mb) == 128) || nc_chihiro_enabled() ? 128u << 20 : NC_RAM_RETAIL;
    /* a savestate's kernel objects are where its boot made them (KERN v3
     * moved the pool's first range) */
    nc_kernel_pool_for(g_loadstate[0] ? nc_kern_state_kprocess(g_loadstate) : 0);
    if (!nc_vm_init(&c->vm, ram) || !nc_kernel_init(&c->kernel, &c->vm)) {
        return boot_failed("The emulated console couldn't be set up.");
    }
    if (g_relaunch) {
        /* the last title's kept memory (D3D's saved display), where it was */
        nc_kernel_av_saved_set(nc_mm_keep_restore(&c->kernel));
    }
    nc_dev_nv2a_init();
    nc_dev_apu_init(&c->vm); /* before the catch-all, which would claim its window */
    nc_dev_ohci_init(&c->vm);
    nc_dev_aci_init(&c->vm);
    nc_dev_nvnet_init(&c->vm);          /* before the catch-all too */
    nc_dev_misc_init();
    if (disc_fd < 0) {
        return disc_failed("The game's file can't be opened.");
    }
    if (!nc_disc_open(&c->disc, disc_fd)) {
        close(disc_fd);
        return disc_failed("The game's file isn't an Xbox disc image.");
    }
    /* What boots: the disc's default.xbe; a relaunch's XBE (XLaunchNewImage,
     * NativeCoreActivity starts the core again) and the page for the title;
     * a savestate's XBE; or an XBE on the hard disk the activity asked for
     * (the dashboard). One on the hard disk sees its folder as D:, so the
     * folder's files go over the disc's root before the overlay is sealed. */
    static uint8_t page[NC_LAUNCH_PAGE];
    bool have_page = false;
    char xbe_path[NC_LAUNCH_PAGE] = "\\default.xbe";
    char hdd_path[NC_LAUNCH_PAGE] = "";         /* the hard disk's XBE, whole */
    NcStateInfo info;
    if (g_loadstate[0]) {
        if (!nc_state_read_info(g_loadstate, &info)) {
            nc_hle_set_fatal(NC_FATAL_STATE, "the savestate can't be read");
            return false;
        }
        snprintf(hdd_path, sizeof(hdd_path), "%s", info.xbe_path);
    } else if (g_relaunch) {
        char file[512];
        nc_kernel_relaunch_file(file, sizeof(file));
        FILE *fp = fopen(file, "rb");
        if (fp) {
            have_page = fread(page, 1, NC_LAUNCH_PAGE, fp) == NC_LAUNCH_PAGE;
            fclose(fp);
            unlink(file);
        }
        if (have_page) {
            nc_kernel_launch_path(page, hdd_path, sizeof(hdd_path));
        }
    } else if (g_boot_xbe[0]) {
        snprintf(hdd_path, sizeof(hdd_path), "%s", g_boot_xbe);
    }
    int part;
    char dir[NC_LAUNCH_PAGE], name[NC_LAUNCH_PAGE];
    const bool hdd = nc_kernel_hdd_path(hdd_path, &part, dir, sizeof(dir), name, sizeof(name));
    if (hdd) {
        char rel[NC_LAUNCH_PAGE * 2], host[512];
        snprintf(rel, sizeof(rel), "%s%s%s", dir, *dir ? "\\" : "", name);
        if (nc_io_host_path(part, rel, host, sizeof(host)) != 1) {
            nc_log("hakuX-native-frontier", "boot: Partition%d\\%s isn't on the hard disk", part, rel);
            if (!strcasecmp(name, "xboxdash.xbe")) {
                /* the dialog without "try in xemu" (no game to try) */
                return disc_failed("This needs the Xbox dashboard, which hakuX doesn't have yet. Import yours in "
                                   "Settings, under Insignia: Import Dashboard.");
            }
            char why[NC_LAUNCH_PAGE * 2 + 64];
            snprintf(why, sizeof(why), "%s isn't on the hard disk.", rel);
            return boot_failed(why);
        }
        /* A Chihiro game's D: is its whole filesystem, where boot.id is; its
         * XBE can sit in a folder of it (Maximum Tune: \A\V307.xbe, the data
         * in \Data). */
        size_t root = strlen(dir);
        if (nc_chihiro_enabled()) {
            for (size_t at = root; at > 0;) {
                char id[NC_LAUNCH_PAGE + 16];
                snprintf(id, sizeof(id), "%.*s\\boot.id", (int)at, dir);
                if (nc_io_host_path(part, id, host, sizeof(host)) == 1) {
                    root = at;
                    break;
                }
                while (at > 0 && dir[at - 1] != '\\') {
                    at--;
                }
                at = at > 0 ? at - 1 : 0;
            }
        }
        if (root) {
            char top[NC_LAUNCH_PAGE];
            snprintf(top, sizeof(top), "%.*s", (int)root, dir);
            nc_io_host_path(part, top, host, sizeof(host));
        } else {
            snprintf(host, sizeof(host), "%s/Partition%d", nc_io_hdd_root(), part);
        }
        const unsigned n = overlay_folder(&c->disc, host, "");
        snprintf(xbe_path, sizeof(xbe_path), "%s%s\\%s", dir[root] ? "\\" : "", dir[root] ? dir + root + 1 : "", name);
        snprintf(c->kernel.image_path, sizeof(c->kernel.image_path), "\\Device\\Harddisk0\\Partition%d\\%s", part,
                 rel);
        nc_log("hakuX-native-frontier", "boot: %s from the hard disk (%u files of %s as D:)", c->kernel.image_path,
               n, host);
    }
    nc_mods_install(&c->disc);          /* the mods' files and XBE patches, the cheats */
    nc_disc_overlay_seal(&c->disc);     /* sealed by the mods, or for the hard disk's files */
    static const char cd[] = "\\Device\\CdRom0";
    if (g_loadstate[0]) {
        /* a savestate: the XBE it was running (a relaunched title's own) */
        if (!hdd && !strncasecmp(info.xbe_path, cd, sizeof(cd) - 1) && info.xbe_path[sizeof(cd) - 1] == '\\') {
            snprintf(xbe_path, sizeof(xbe_path), "%s", info.xbe_path + sizeof(cd) - 1);
            snprintf(c->kernel.image_path, sizeof(c->kernel.image_path), "%s", info.xbe_path);
        }
        nc_log("hakuX-native-frontier", "savestate: booting %s for %s", xbe_path, g_loadstate);
    } else if (g_relaunch && !hdd) {
        if (have_page && nc_kernel_launch_xbe(page, xbe_path, sizeof(xbe_path))) {
            snprintf(c->kernel.image_path, sizeof(c->kernel.image_path), "\\Device\\CdRom0%s", xbe_path);
            nc_log("hakuX-native-frontier", "relaunch: %s (launch type %u)", c->kernel.image_path,
                   *(const uint32_t *)page);
        } else {
            nc_log("hakuX-native-frontier", "relaunch: no launch data page, booting the disc's default.xbe");
            have_page = false;
            snprintf(xbe_path, sizeof(xbe_path), "%s", "\\default.xbe");
        }
    }
    if (nc_chihiro_enabled()) {
        /* A Chihiro game on a disc (an image repacked as an Xbox disc, its
         * XBE renamed default.xbe): the cabinet by the XBE its boot.id names */
        char game[NC_LAUNCH_PAGE];
        snprintf(game, sizeof(game), "%s", xbe_path);
        NcDiscFile id;
        char named[0x20] = "";
        if (!hdd && nc_disc_find(&c->disc, "\\boot.id", &id) && id.size >= 0xC0 &&
            nc_disc_read(&c->disc, &id, 0xA0, named, sizeof(named) - 1) && named[0]) {
            snprintf(game, sizeof(game), "%s", named);
            nc_log("hakuX-native-frontier", "Chihiro disc: boot.id names %s", named);
        }
        nc_chihiro_set_game(game);      /* the cabinet it was made for */
        nc_chihiro_set_kernel(&c->kernel);
    }
    if (!nc_xbe_load(&c->vm, &c->disc, xbe_path, &c->kernel, &c->xbe)) {
        char why[256];
        snprintf(why, sizeof(why), "The game's program (%s) can't be loaded: it's damaged, or hakuX doesn't support "
                 "it yet.", xbe_path[0] == '\\' ? xbe_path + 1 : xbe_path);
        return boot_failed(why);
    }
    nc_kernel_title_loaded(&c->kernel, &c->disc, &c->xbe.file, c->xbe.info.base, c->xbe.info.sizeof_image);
    if (have_page) {
        nc_kernel_launch_page_restore(&c->kernel, page);
    }
    nc_kernel_title_fixups(&c->kernel, &c->xbe.info);
    /* From BoxForever 3.2.0/3.2.1. Project Gotham Racing pins ordinary heap
     * pages for DMA: keep them below the contiguous range a track loads into
     * (track loads and race exit). */
    const uint32_t title_id = c->xbe.info.title_id;
    c->vm.prefer_low_commits = title_id == 0x4d530003u && c->vm.ram_size == NC_RAM_RETAIL;
    /* The Sands of Time uses about 1 MiB more Xbox RAM in its first level
     * when reads complete at host speed; Morrowind (original and GOTY) needs
     * console read timing in exterior cell loads. */
    c->kernel.pace_reads = title_id == 0x5553001du || title_id == 0x42530001u || title_id == 0x42530005u;
    if (c->kernel.pace_reads) {
        nc_log("hakuX-native-io", "console read timing for %08x", title_id);
    }
    g_nc_wp_all_views = title_id == 0x53450088u;  /* OutRun 2006 */
    /* True Crime: New York City */
    c->kernel.limit_dvd_streaming = title_id == 0x41560045u;
    if (c->kernel.limit_dvd_streaming) {
        nc_log("hakuX-native-io", "DVD streaming limited to 6 MB/s and 100 reads/s for %08x", title_id);
    }

    NcCpuConfig cfg = {
        .membase = c->vm.base,
        .sysop = nc_kernel_sysop,
        .opaque = &c->kernel,
        .hook_query = core_hook_query,
        .idt_base = c->kernel.idt_va,
        .idt_limit = 0x7FF,
    };
    c->cpu = nc_cpu_create(&cfg, c->kernel.kpcr_va);
    if (!c->cpu) {
        return boot_failed("The emulated CPU couldn't start.");
    }
    nc_mods_bind(&c->vm, c->cpu, &c->xbe.info);

    uint32_t stack = MAIN_STACK_SIZE;
    if (c->xbe.stack_commit > stack) {
        stack = nc_align_up(c->xbe.stack_commit, NC_PAGE);
    }
    /* the built-in trainers chosen for this title (core/xcheat.c): run before
     * the entry point; a savestate already holds what they patched */
    const uint32_t start = g_loadstate[0] ? c->xbe.info.entry
                                          : nc_xcheat_install(&c->kernel, &c->vm, c->xbe.info.entry,
                                                              c->xbe.info.title_id);
    g_boot = nc_kernel_boot_thread(&c->kernel, c->cpu, start, stack);
    if (!g_boot) {
        return boot_failed("The emulated CPU couldn't start.");
    }
    nc_log("hakuX-native-frontier", "stage S1 entry %08x, stack %08x-%08x, fs %08x",
           c->xbe.info.entry, g_boot->stack_limit, g_boot->stack_base, c->kernel.kpcr_va);

    /* The HLE GPU layer: its hooks come from the title's signature scan. */
    c->kernel.hle_hook = nc_hle_hook;
    c->kernel.hle_after_sysop = nc_hle_after_sysop;
    nc_hle_boot(&c->kernel, &c->vm, c->cpu, &g_boot->ctx);
    nc_state_attach(c);
    if (g_loadstate[0]) {
        const char *err = nc_state_load(g_loadstate);
        if (err) {
            char why[384];
            snprintf(why, sizeof(why), "The savestate couldn't be loaded: %s.", err);
            nc_hle_set_fatal(NC_FATAL_STATE, why);
            return false;
        }
        nc_kernel_loaded_fixups(&c->kernel, c->xbe.info.title_id);
        nc_mods_after_load(&c->kernel, c->kernel.image_path);
        g_loaded = true;
    }
    return true;
}

void nc_core_run(NcCore *c)
{
    /* The guest thread's short host waits (a Sleep(0) poll that went on, the
     * idle CPU) end when they should: Linux lets a normal thread's timed
     * wait run 50 us late by default. */
    prctl(PR_SET_TIMERSLACK, 1000UL, 0, 0, 0);
    /* a savestate: the thread it was running, or the scheduler first */
    const NcCpuContext *start = g_loaded ? nc_kstate_start_context(&c->kernel) : &g_boot->ctx;
    nc_cpu_run(c->cpu, start ? start : &g_boot->ctx);
    const NcKernel *k = &c->kernel;
    if (k->stop) {
        nc_log("hakuX-native-frontier", "stop: %s", k->stop_reason);
    } else {
        nc_log("hakuX-native-frontier", "stop: guest executed HLT");
    }
    unsigned threads = 0;
    for (unsigned i = 0; i < NC_MAX_THREADS; i++) {
        threads += k->threads[i].state != NC_T_FREE;
    }
    const NcKExport *first = nc_kernel_export(k->first_ordinal);
    nc_log("hakuX-native-frontier", "summary stage=%s kernel_calls=%llu first_call=%s threads=%u",
           k->first_ordinal ? "S2" : "S1", (unsigned long long)k->calls,
           first ? first->name : "-", threads);
}

/* Hooked guest addresses: the HLE GPU's functions and device-access sites. */
static bool core_hook_query(void *opaque, uint32_t eip)
{
    return nc_x86mmio_is_site(eip) || nc_hle_hook_query(opaque, eip);
}

/* A fault in translated code the core can't take as the guest's: where the
 * guest was, and what it was doing, before the process goes down with it.
 * Faults elsewhere go on to ART's handlers unreported (its null checks). */
static bool fault_report(NcCore *c, uintptr_t pc, uint64_t va, const char *what)
{
    /* FEX maps a pc outside its code buffer to the vCPU's current EIP, not
     * 0: every fault in the process took this for the guest's, ART's null
     * checks on the UI thread too (a Galaxy Tab S9, Orta: the dumps, the UI
     * thread with them, then an ANR). Only translated code's. */
    uint32_t eip;
    if (!nc_cpu_sample_pc(c->cpu, pc, &eip) || !eip) {
        return false;
    }
    nc_log("hakuX-native-frontier", "host fault: %s at guest %08llx, eip %08x (host pc %p)", what,
           (unsigned long long)va, eip, (void *)pc);
    nc_kernel_dump_recent(-1);
    nc_kernel_dump_threads(&c->kernel, -1);
    return false;
}

/* bumped from the fault handlers of any thread (atomically), read by the stats */
uint64_t g_nc_faults_callret, g_nc_faults_dirty, g_nc_faults_mmio, g_nc_faults_unaligned;

static struct {
    uint32_t eip, n;
} g_mfs[16];

static void mmio_fault_sample(uint32_t eip)
{
    if (__atomic_load_n(&g_nc_faults_mmio, __ATOMIC_RELAXED) & 63) {
        return;
    }
    unsigned k = 0;
    while (k < 16 && g_mfs[k].n && g_mfs[k].eip != eip) {
        k++;
    }
    if (k < 16) {
        g_mfs[k].eip = eip;
        g_mfs[k].n++;
    }
}

unsigned nc_mmio_fault_top(uint32_t *eips, uint32_t *counts, unsigned max)
{
    unsigned n = 0;
    for (; n < max; n++) {
        int best = -1;
        for (unsigned k = 0; k < 16; k++) {
            if (g_mfs[k].n && (best < 0 || g_mfs[k].n > g_mfs[best].n)) {
                best = (int)k;
            }
        }
        if (best < 0) {
            break;
        }
        eips[n] = g_mfs[best].eip;
        counts[n] = g_mfs[best].n * 64;
        g_mfs[best].n = 0;
    }
    memset(g_mfs, 0, sizeof(g_mfs));
    return n;
}

void nc_mmio_fault_sites(char *buf, size_t len)
{
    size_t o = 0;
    buf[0] = 0;
    for (unsigned r = 0; r < 6 && o + 24 < len; r++) {
        int best = -1;
        for (unsigned k = 0; k < 16; k++) {
            if (g_mfs[k].n && (best < 0 || g_mfs[k].n > g_mfs[best].n)) {
                best = (int)k;
            }
        }
        if (best < 0) {
            break;
        }
        o += (size_t)snprintf(buf + o, len - o, " %08x:%u", g_mfs[best].eip, g_mfs[best].n * 64);
        g_mfs[best].n = 0;
    }
    memset(g_mfs, 0, sizeof(g_mfs));
}

bool nc_core_fault(NcCore *c, int sig, siginfo_t *info, void *ucontext)
{
    if (sig == SIGILL) {
        return false;
    }
    const uintptr_t pc = ((ucontext_t *)ucontext)->uc_mcontext.pc;
    if (sig == SIGBUS && nc_cpu_unaligned_fault(c->cpu, info->si_code, ucontext)) {
        /* Doom 3 keeps a critical section at 0x00BFD88E: RtlEnterCriticalSection's
         * lock inc of its LockCount (0x00BFD89E) took the core down */
        if (__atomic_fetch_add(&g_nc_faults_unaligned, 1, __ATOMIC_RELAXED) < 4) {
            nc_log("hakuX-native", "unaligned atomic at guest %08llx, eip %08x",
                   (unsigned long long)nc_vm_guest_of(&c->vm, info->si_addr), nc_cpu_guest_eip_at(c->cpu, pc));
        }
        return true;
    }
    if (nc_cpu_callret_fault(c->cpu, (uintptr_t)info->si_addr, ucontext)) {
        __atomic_fetch_add(&g_nc_faults_callret, 1, __ATOMIC_RELAXED);
        return true;
    }
    {   /* NC_WATCHPA: a guest store to the watched RAM, with its EIP */
        const uint64_t gva = nc_vm_guest_of(&c->vm, info->si_addr);
        const uint32_t gpa = gva != UINT64_MAX ? nc_vm_phys(&c->vm, (uint32_t)gva) : UINT32_MAX;
        if (gpa != UINT32_MAX && nc_hle_watch_pa(gpa)) {
            nc_hle_watch_store((uint32_t)gva, gpa, nc_cpu_guest_eip_at(c->cpu, pc), 0);
            static unsigned framed;
            NcFrame *wf = framed < 20 ? nc_cpu_fault_frame(c->cpu, ucontext) : NULL;
            if (wf) {
                /* the stack's words that look like the title's code: return addresses */
                framed++;
                char fr[400];
                int n = 0;
                const uint32_t esp = nc_frame_gpr(wf, NC_ESP);
                for (uint32_t i = 0; i < 160 && n < (int)sizeof(fr) - 12; i++) {
                    const uint32_t a = esp + 4 * i;
                    if (nc_vm_phys(&c->vm, a) == UINT32_MAX) {
                        break;
                    }
                    const uint32_t w = nc_vm_rd32(&c->vm, a);
                    if (w >= 0x11000 && w < 0x160000) {
                        n += snprintf(fr + n, sizeof(fr) - (size_t)n, " %x:%08x", i * 4, w);
                    }
                }
                nc_log("hakuX-native-watch", "  esp %08x stack%s", esp, fr);
            }
        }
    }
    if (nc_hle_dirty_fault(info)) {
        __atomic_fetch_add(&g_nc_faults_dirty, 1, __ATOMIC_RELAXED);
        return true;
    }
    if (nc_mmio_fault(&c->vm, info, ucontext)) {
        __atomic_fetch_add(&g_nc_faults_mmio, 1, __ATOMIC_RELAXED);
        mmio_fault_sample(nc_cpu_guest_eip_at(c->cpu, pc));
        /* From translated code: that instruction is hooked from now on. */
        nc_x86mmio_note(nc_cpu_guest_eip_at(c->cpu, pc));
        return true;
    }
    /* A guest page the guest doesn't have: the title's page tables may map
     * it since the last flush (the access runs again), or else from
     * translated code the title's page-fault handler, if it has one, maps it.
     * An access past the window's ends is the guest's at the wrapped address
     * (Forza after a race: [0xFFFFFFC4 + 0x60], a NULL list entry's field):
     * the title's fault when that page is missing, as on the Xbox. */
    uint64_t va = nc_vm_guest_of(&c->vm, info->si_addr);
    const uint64_t wrapped = va == UINT64_MAX ? nc_vm_guest_of_wrapped(&c->vm, info->si_addr) : UINT64_MAX;
    if (wrapped != UINT64_MAX) {
        va = wrapped;
    }
    if (sig != SIGSEGV || va == UINT64_MAX) {
        return fault_report(c, pc, (uint64_t)(uintptr_t)info->si_addr, "outside the guest");
    }
    if (nc_vm_phys(&c->vm, (uint32_t)va) != UINT32_MAX) {
        return fault_report(c, pc, va, wrapped != UINT64_MAX ? "wrapped, to a mapped page" : "mapped page");
    }
    if (nc_paging_fault(&c->kernel, (uint32_t)va)) {
        /* mapped now; the wrapped access would only fault again */
        return wrapped == UINT64_MAX || fault_report(c, pc, va, "wrapped, to a page the tables map");
    }
    NcFrame *f = nc_cpu_fault_frame(c->cpu, ucontext);
    if (!f) {
        nc_kernel_call_fault(&c->kernel, (uint32_t)va, nc_cpu_fault_is_write(ucontext));
        return false;
    }
    if (wrapped != UINT64_MAX) {
        nc_log("hakuX-native-frontier", "guest fault at %08x (wrapped address), eip %08x", (uint32_t)va,
               nc_frame_eip(f));
    }
    if (!nc_kernel_page_fault(&c->kernel, f, (uint32_t)va, nc_cpu_fault_is_write(ucontext))) {
        /* the guest's state for the report: its registers, the code at EIP and the stack top */
        const uint32_t eip = nc_frame_eip(f);
        nc_log("hakuX-native-frontier", "guest fault at %08x: eip %08x eax %08x ecx %08x edx %08x ebx %08x esp %08x "
               "ebp %08x esi %08x edi %08x", (uint32_t)va, eip, nc_frame_gpr(f, NC_EAX), nc_frame_gpr(f, NC_ECX),
               nc_frame_gpr(f, NC_EDX), nc_frame_gpr(f, NC_EBX), nc_frame_gpr(f, NC_ESP), nc_frame_gpr(f, NC_EBP),
               nc_frame_gpr(f, NC_ESI), nc_frame_gpr(f, NC_EDI));
        for (int part = 0; part < 2; part++) {
            const uint32_t at = part ? nc_frame_gpr(f, NC_ESP) : eip - 32;
            char hex[3 * 64 + 1];
            int n = 0;
            for (uint32_t i = 0; i < 64 && nc_vm_phys(&c->vm, at + i) != UINT32_MAX; i++) {
                n += snprintf(hex + n, sizeof(hex) - (size_t)n, "%02x%s", *(const uint8_t *)nc_vm_host(&c->vm, at + i),
                              i % 4 == 3 ? " " : "");
            }
            hex[n] = 0;
            nc_log("hakuX-native-frontier", "guest fault: %s at %08x: %s", part ? "stack" : "code from eip-32", at,
                   hex);
        }
        /* debug: NC_FAULT_DUMP=<file> writes the guest's low 8 MiB (the XBE image), unmapped pages as zeros */
        const char *dump = getenv("NC_FAULT_DUMP");
        FILE *df = dump ? fopen(dump, "wb") : NULL;
        if (df) {
            static uint8_t zero[NC_PAGE];
            for (uint32_t p = 0; p < 0x800000; p += NC_PAGE) {
                fwrite(nc_vm_phys(&c->vm, p) != UINT32_MAX ? nc_vm_host(&c->vm, p) : zero, 1, NC_PAGE, df);
            }
            fclose(df);
            nc_log("hakuX-native-frontier", "guest fault: low memory written to %s", dump);
        }
        /* debug: NC_FAULT_DUMP_RAM=<file> writes all of RAM by physical address (the
         * contiguous window), for what a corrupted heap held */
        const char *ram = getenv("NC_FAULT_DUMP_RAM");
        FILE *rf = ram ? fopen(ram, "wb") : NULL;
        if (rf) {
            static uint8_t zero[NC_PAGE];
            for (uint32_t p = 0; p < c->vm.ram_size; p += NC_PAGE) {
                const uint32_t v = NC_CONTIG_WINDOW + p;
                fwrite(nc_vm_phys(&c->vm, v) != UINT32_MAX ? nc_vm_host(&c->vm, v) : zero, 1, NC_PAGE, rf);
            }
            fclose(rf);
            nc_log("hakuX-native-frontier", "guest fault: RAM written to %s", ram);
        }
        return fault_report(c, pc, va, "the title doesn't handle it");
    }
    nc_cpu_fault_resume(c->cpu, ucontext);
    return true;
}
