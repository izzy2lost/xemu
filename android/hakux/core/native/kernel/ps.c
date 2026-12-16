/*
 * hakuX native core — threads and the scheduler.
 *
 * Every guest thread runs on the core's one JIT thread. A thread that isn't
 * running keeps its CPU state in NcThread.ctx; switching happens inside a
 * system op (a kernel call) by saving the frame and loading another context.
 * Like the Xbox's one CPU, only one guest thread runs at a time; the highest
 * priority ready thread runs, round-robin within a priority.
 *
 * Guest layouts (nxdk xboxkrnl.h, CC0; 32-bit):
 *   KTHREAD (0x110): Header 0x00 (Type, Size 0x02, SignalState 0x04, WaitListHead 0x08),
 *     MutantListHead 0x10, StackBase 0x1C, StackLimit 0x20, KernelStack 0x24, TlsData 0x28,
 *     State 0x2C, NpxState 0x30, Priority 0x32, ApcState.ApcListHead[2] 0x34, ApcState.Process 0x44,
 *     Quantum 0x6C, BasePriority 0x70, ThreadListEntry 0x104
 *   KPROCESS (0x1C): ReadyListHead 0x00, ThreadListHead 0x08, StackCount 0x10,
 *     ThreadQuantum 0x14 (XSetProcessQuantumLength: ms * 3), BasePriority 0x18
 *   ETHREAD (0x140): Tcb 0x00, ExitStatus 0x120, UniqueThread 0x12C, StartAddress 0x130
 *   KPCR: NT_TIB (ExceptionList 0x00, StackBase 0x04, StackLimit 0x08),
 *     PRCB at 0x28 starting with CurrentThread
 */
#include "native/kernel/kernel.h"
#include "native/dev/usb.h"

#include <stdio.h>
#include <time.h>
#include <unistd.h>

#define KT_TYPE          0x00
#define KT_SIZE          0x02
#define KT_SIGNAL_STATE  0x04
#define KT_WAIT_LIST     0x08
#define KT_MUTANT_LIST   0x10
#define KT_STACK_BASE    0x1C
#define KT_STACK_LIMIT   0x20
#define KT_KERNEL_STACK  0x24
#define KT_TLS_DATA      0x28
#define KT_STATE         0x2C
#define KT_NPX_STATE     0x30
#define KT_PRIORITY      0x32
#define KT_APC_LISTS     0x34
#define KT_APC_PROCESS   0x44
#define KT_QUANTUM       0x6C
#define KT_BASE_PRIORITY 0x70
#define KT_THREAD_LIST   0x104
#define KTHREAD_SIZE     0x110
#define ET_EXIT_STATUS   0x120
#define ET_UNIQUE_THREAD 0x12C
#define ET_START_ADDRESS 0x130
#define ETHREAD_SIZE     0x140
#define THREAD_OBJECT    6
#define KP_READY_LIST    0x00
#define KP_THREAD_LIST   0x08
#define KP_QUANTUM       0x14
#define KP_BASE_PRIORITY 0x18
#define KPROCESS_SIZE    0x1C

#define PCR_EXCEPTION_LIST 0x00
#define PCR_STACK_BASE     0x04
#define PCR_STACK_LIMIT    0x08
#define PCR_CURRENT_THREAD 0x28

/* FX_SAVE_AREA (nboxkrnl ki.hpp): FLOATING_SAVE_AREA (an FXSAVE image, 512
 * bytes, then Cr0NpxState) and 12 bytes of alignment */
#define FX_SAVE_AREA          0x210
#define FX_CONTROL_WORD       0x00
#define FX_MXCSR              0x18
#define FX_CR0_NPX_STATE      0x200
#define NPX_STATE_NOT_LOADED  0x0A      /* CR0_TS | CR0_MP */

#define STACK_REGION   0xD0000000u
#define STACK_GUARD    0x10000u
#define DEFAULT_STACK  0x10000u
#define MIN_STACK      0x3000u  /* the kernel's KERNEL_STACK_SIZE: smaller requests get this */
#define DEFAULT_PRIORITY 8

static void list_init(NcVm *vm, uint32_t head)
{
    nc_vm_wr32(vm, head, head);
    nc_vm_wr32(vm, head + 4, head);
}

/* Stack slots in the kernel stack region, each with an unmapped guard below.
 * A slot given back (a thread's end, MmDeleteKernelStack) is taken again by
 * a stack it holds, what it has over kept as a slot of its own; the region
 * ends at the GPU's view of RAM, where an allocation fails instead of
 * mapping over it (titles start a thread per movie and load). */
bool nc_ps_stack_alloc(NcKernel *k, uint32_t size, uint32_t *base)
{
    if (!k->next_stack_va) {
        k->next_stack_va = STACK_REGION;
    }
    const uint32_t span = STACK_GUARD + nc_align_up(size, STACK_GUARD);
    for (unsigned i = 0; i < k->nstack_free; i++) {
        const uint32_t va = k->stack_free[i].va, have = k->stack_free[i].span;
        if (have < span || !nc_vm_alloc_at(k->vm, va + STACK_GUARD, size, NULL)) {
            continue;
        }
        k->stack_free[i] = k->stack_free[--k->nstack_free];
        if (have - span >= 2 * STACK_GUARD) {
            k->stack_free[k->nstack_free].va = va + span;   /* the rest, a slot of its own */
            k->stack_free[k->nstack_free++].span = have - span;
        }
        *base = va + STACK_GUARD;
        return true;
    }
    const uint32_t slot = k->next_stack_va;
    if (span > NC_GPU_WINDOW - slot) {
        nc_log("hakuX-native", "ps: the stack region is full (%u KiB more asked)", size >> 10);
        return false;
    }
    if (!nc_vm_alloc_at(k->vm, slot + STACK_GUARD, size, NULL)) {
        return false;
    }
    k->next_stack_va = slot + span;
    *base = slot + STACK_GUARD;
    return true;
}

void nc_ps_stack_free(NcKernel *k, uint32_t base, uint32_t size)
{
    const uint32_t slot = base - STACK_GUARD, span = STACK_GUARD + nc_align_up(size, STACK_GUARD);
    if (base < STACK_REGION + STACK_GUARD || base % STACK_GUARD || !size || span > k->next_stack_va - slot ||
        k->nstack_free == sizeof(k->stack_free) / sizeof(k->stack_free[0])) {
        return;     /* not a slot of the region, or no room to keep it: its addresses stay used */
    }
    for (unsigned i = 0; i < k->nstack_free; i++) {
        if (slot < k->stack_free[i].va + k->stack_free[i].span && k->stack_free[i].va < slot + span) {
            return; /* given back already */
        }
    }
    k->stack_free[k->nstack_free].va = slot;
    k->stack_free[k->nstack_free++].span = span;
}

static NcThread *thread_create(NcKernel *k, uint32_t stack_size, uint32_t tls_size, uint32_t ext_size)
{
    NcThread *t = NULL;
    for (unsigned i = 0; i < NC_MAX_THREADS && !t; i++) {
        if (k->threads[i].state == NC_T_FREE) {
            t = &k->threads[i];
        }
    }
    if (!t) {
        nc_log("hakuX-native", "ps: out of thread slots");
        return NULL;
    }
    if ((unsigned)(t - k->threads) + 1 > k->threads_hi) {
        k->threads_hi = (unsigned)(t - k->threads) + 1;
    }
    uint32_t et = nc_ob_create(k, NC_OB_THREAD, ETHREAD_SIZE + ext_size);
    if (!et) {
        return NULL;
    }
    /* The stack's top as the Xbox kernel lays it out (KiInitializeContextThread;
     * nboxkrnl, after Cxbx-Reloaded): the FX save area right under StackBase,
     * the TLS under it, the thread's frames under that. The TIB's StackBase
     * (fs:[4]) is the save area's bottom: XAPI sizes the TLS as
     * align16(template) + 4 and indexes it from there with a negative TLS
     * index, so its first dword (pointing at the 16-byte aligned block after
     * it) is at exactly fs:[4] - TlsDataSize. Without the save area a title's
     * frames sat 0x210 bytes nearer the top than on the console: Silent
     * Hill 2 reads 0x170 bytes over its stack pointer near the bottom of its
     * calls, into the save area there, past the stack here (a fault the
     * title doesn't handle: the game gone, loading a room). */
    const uint32_t tls = nc_align_up(tls_size, 4);
    /* As the real PsCreateSystemThreadEx, no thread gets less than 12 KiB:
     * Splinter Cell starts one asking for under a page and uses ~5 KiB. */
    if (!stack_size) {
        stack_size = DEFAULT_STACK;
    } else if (stack_size < MIN_STACK) {
        stack_size = MIN_STACK;
    }
    const uint32_t size = nc_align_up(stack_size + FX_SAVE_AREA + tls + 16, NC_PAGE);
    uint32_t base;
    if (!nc_ps_stack_alloc(k, size, &base)) {
        return NULL;
    }
    const uint32_t top = base + size;
    const uint32_t tib = top - FX_SAVE_AREA;

    NcVm *vm = k->vm;
    uint8_t *fx = nc_vm_host(vm, tib);         /* the top page's: a slot may come back used */
    memset(fx, 0, FX_SAVE_AREA);
    *(uint16_t *)(fx + FX_CONTROL_WORD) = 0x27F;
    nc_vm_wr32(vm, tib + FX_MXCSR, 0x1F80);
    nc_vm_wr32(vm, tib + FX_CR0_NPX_STATE, NPX_STATE_NOT_LOADED);
    uint8_t *kt = nc_vm_host(vm, et);
    kt[KT_TYPE] = THREAD_OBJECT;
    kt[KT_SIZE] = KTHREAD_SIZE / 4;
    kt[KT_NPX_STATE] = NPX_STATE_NOT_LOADED;
    list_init(vm, et + KT_WAIT_LIST);
    list_init(vm, et + KT_MUTANT_LIST);
    list_init(vm, et + KT_APC_LISTS);
    list_init(vm, et + KT_APC_LISTS + 8);
    nc_vm_wr32(vm, et + KT_STACK_BASE, top);
    nc_vm_wr32(vm, et + KT_STACK_LIMIT, base);
    nc_vm_wr32(vm, et + KT_KERNEL_STACK, (tib - tls) & ~15u);
    nc_vm_wr32(vm, et + KT_TLS_DATA, tls ? tib - tls : 0);
    if (tls >= 4) {
        nc_vm_wr32(vm, tib - tls, tib - tls + 4);
    }
    kt[KT_PRIORITY] = DEFAULT_PRIORITY;
    kt[KT_BASE_PRIORITY] = DEFAULT_PRIORITY;
    nc_vm_wr32(vm, et + KT_QUANTUM, 36);
    if (!k->kprocess && (k->kprocess = nc_pool_alloc(k, KPROCESS_SIZE)) != 0) {
        memset(nc_vm_host(vm, k->kprocess), 0, KPROCESS_SIZE);
        list_init(vm, k->kprocess + KP_READY_LIST);
        list_init(vm, k->kprocess + KP_THREAD_LIST);
        nc_vm_wr32(vm, k->kprocess + KP_QUANTUM, 60); /* 20 ms */
        *(uint8_t *)nc_vm_host(vm, k->kprocess + KP_BASE_PRIORITY) = DEFAULT_PRIORITY;
    }
    nc_vm_wr32(vm, et + KT_APC_PROCESS, k->kprocess);

    NcApc *apcs = t->apcs; /* the slot's APC queue storage is reused */
    const unsigned apc_cap = t->apc_cap;
    memset(t, 0, sizeof(*t));
    t->apcs = apcs;
    t->apc_cap = apc_cap;
    t->state = NC_T_SUSPENDED;
    t->ethread = et;
    t->id = ++k->next_thread_id * 4;
    t->priority = DEFAULT_PRIORITY;
    t->stack_base = top;
    t->stack_limit = base;
    t->tib_base = tib;
    t->frame_top = (tib - tls) & ~15u;
    t->exception_list = 0xFFFFFFFFu;
    nc_vm_wr32(vm, et + ET_UNIQUE_THREAD, t->id);
    return t;
}

/* After a state saved before the FX save area (THRD v1): its threads' frames
 * sit where they were, 0x210 bytes nearer their stacks' tops than the
 * console has them. A page over each such stack, zeroed, gives a title's
 * reads past the top what the save area gives them there (Silent Hill 2's
 * main thread reads 12 bytes over its top loading a room); it goes with the
 * stack (the scheduler's free of a terminated thread). Nothing else is ever
 * there: the region's slots begin with their guards. */
void nc_ps_old_stacks(NcKernel *k)
{
    unsigned n = 0;
    for (unsigned i = 0; i < NC_MAX_THREADS; i++) {
        const NcThread *t = &k->threads[i];
        if (t->state == NC_T_FREE || t->tib_base || t->stack_base >= NC_GPU_WINDOW ||
            nc_vm_phys(k->vm, t->stack_base) != UINT32_MAX) {
            continue;
        }
        if (nc_vm_alloc_at(k->vm, t->stack_base, NC_PAGE, NULL)) {
            memset(nc_vm_host(k->vm, t->stack_base), 0, NC_PAGE);
            n++;
        }
    }
    if (n) {
        nc_log("hakuX-native", "ps: %u threads from a state without the FX save area: a page over each stack", n);
    }
}

/* KPCR fields that follow the running thread. */
static void pcr_enter(NcKernel *k, NcThread *t)
{
    nc_vm_wr32(k->vm, k->kpcr_va + PCR_EXCEPTION_LIST, t->exception_list);
    nc_vm_wr32(k->vm, k->kpcr_va + PCR_STACK_BASE, t->tib_base ? t->tib_base : t->stack_base);
    nc_vm_wr32(k->vm, k->kpcr_va + PCR_STACK_LIMIT, t->stack_limit);
    nc_vm_wr32(k->vm, k->kpcr_va + PCR_CURRENT_THREAD, t->ethread);
}

NcThread *nc_kernel_boot_thread(NcKernel *k, NcCpu *cpu, uint32_t entry, uint32_t stack_size)
{
    k->cpu = cpu;
    NcThread *t = thread_create(k, stack_size, 0, 0);
    if (!t) {
        return NULL;
    }
    nc_vm_wr32(k->vm, t->ethread + ET_START_ADDRESS, entry);
    uint32_t esp = t->frame_top - 16 - 4;
    nc_vm_wr32(k->vm, esp, k->thread_return_va);
    nc_context_init(cpu, &t->ctx, entry, esp);
    t->state = NC_T_RUNNING;
    k->current = t;
    pcr_enter(k, t);
    nc_irq_attach(cpu);
    return t;
}

NcThread *nc_ps_thread_of(NcKernel *k, uint32_t ethread)
{
    for (unsigned i = 0; i < NC_MAX_THREADS; i++) {
        if (k->threads[i].state != NC_T_FREE && k->threads[i].ethread == ethread) {
            return &k->threads[i];
        }
    }
    return NULL;
}

NcThread *nc_ps_kernel_thread(NcKernel *k, uint32_t stack_size, int priority)
{
    NcThread *t = thread_create(k, stack_size, 0, 0);
    if (t) {
        t->priority = priority;
        nc_log("hakuX-native", "ps: kernel thread %u, priority %d, stack %08x-%08x", t->id, priority,
               t->stack_limit, t->stack_base);
    }
    return t;
}

/* The process quantum: KPROCESS ThreadQuantum, in thirds of a millisecond
 * (60: 20 ms; XSetProcessQuantumLength writes it). */
static uint64_t quantum_ns(NcKernel *k)
{
    const uint32_t q = k->kprocess ? nc_vm_rd32(k->vm, k->kprocess + KP_QUANTUM) : 0;
    return (uint64_t)(q ? q : 60) * 1000000u / 3;
}

/* A Chihiro game's ready thread starved of the CPU for STARVE_NS runs once at
 * priority 15, as NT's balance set manager boosts one ready that long
 * (KiScanReadyQueues): Virtua Cop 3 (a disc) on its first boot raised its
 * CPU-load counter to priority 10 to spin, while the main thread (15) waited
 * for a critical section handed to a priority 8 thread that never ran, so
 * the flag that stops the counter was never set. Chihiro mode only: a
 * retail title's scheduling stays as it was. Not in savestates (Chihiro
 * mode has none); g_boosted holds the priority a boosted thread goes back to. */
#define STARVE_NS 1000000000ull
static uint64_t g_ready_since[NC_MAX_THREADS];
static int g_boosted[NC_MAX_THREADS];
static bool g_boost_init;

/* Boosts the threads ready and unrun for STARVE_NS; true if one was. */
static bool starve_boost(NcKernel *k, uint64_t now)
{
    if (!nc_chihiro_enabled()) {
        return false;
    }
    if (!g_boost_init) {
        for (unsigned i = 0; i < NC_MAX_THREADS; i++) {
            g_boosted[i] = -1;
        }
        g_boost_init = true;
    }
    bool any = false;
    for (unsigned i = 0; i < k->threads_hi; i++) {
        NcThread *t = &k->threads[i];
        if (t->state != NC_T_READY || t->suspend || t == k->isr_thread || t == k->dpc_thread ||
            t->priority >= 15) {
            g_ready_since[i] = 0;
            continue;
        }
        if (!g_ready_since[i]) {
            g_ready_since[i] = now;
        } else if (now - g_ready_since[i] >= STARVE_NS && g_boosted[i] < 0) {
            static unsigned s_logged;
            if (s_logged++ < 16) {
                nc_log("hakuX-native", "ps: t%u (priority %d) ready %.1f s without running: priority 15 for a turn",
                       t->id, t->priority, (now - g_ready_since[i]) / 1e9);
            }
            g_boosted[i] = t->priority;
            t->priority = 15;
            any = true;
        }
    }
    return any;
}

/* The thread waits or its quantum ran out: a boost ends (unless the title set
 * its priority meanwhile). */
static void starve_unboost(NcKernel *k, NcThread *t)
{
    const unsigned i = (unsigned)(t - k->threads);
    if (g_boost_init && g_boosted[i] >= 0) {
        if (t->priority == 15) {
            t->priority = g_boosted[i];
        }
        g_boosted[i] = -1;
    }
}

/* Threads of one priority share the CPU in slices. Without them a thread
 * polling at that priority kept it for good once interrupts handed it back:
 * Bink's scheduler in Halo spins on a zero-timeout wait for a task mutex the
 * title's thread holds, ready at the same priority, and the movie stopped. */
void nc_ps_slice_end(NcKernel *k, uint64_t now)
{
    NcThread *cur = k->current;
    if (!cur || cur != k->slice_thread || cur->state != NC_T_RUNNING) {
        return; /* an ISR or a DPC runs: the slice ends once its thread is back */
    }
    if (g_boost_init && g_boosted[cur - k->threads] >= 0) {
        cur->slice_expired = true;      /* a boost lasts one quantum */
        k->resched = true;
        k->slice_due_ns = 0;
        return;
    }
    for (unsigned i = 0; i < k->threads_hi; i++) {
        const NcThread *t = &k->threads[i];
        if (t != cur && t->state == NC_T_READY && !t->suspend && t->priority >= cur->priority) {
            /* the back of its priority's queue (nc_ps_schedule), a new quantum */
            cur->slice_expired = true;
            k->resched = true;
            k->slice_due_ns = 0;
            g_nc_sched.slices++;
            return;
        }
    }
    if (starve_boost(k, now)) {
        k->resched = true;              /* a boosted thread may outrank it now */
    }
    cur->slice_used_ns = 0;
    cur->slice_start_ns = now;
    k->slice_due_ns = now + quantum_ns(k);
}

void nc_ps_yield(NcKernel *k)
{
    if (k->current) {
        k->current->slice_expired = true;   /* behind the threads it gives way to */
    }
    k->resched = true;
}

void nc_ps_schedule(NcKernel *k, NcFrame *f)
{
    g_nc_sched.schedules++;
    k->resched = false;
    NcThread *cur = k->current;
    /* The frame always goes back through the saved context: a wait that ends
     * in this call writes its status there, even when the same thread
     * continues. */
    if (cur && cur->state != NC_T_TERMINATED && !cur->fresh) {
        nc_frame_save(f, &cur->ctx);
        cur->exception_list = nc_vm_rd32(k->vm, k->kpcr_va + PCR_EXCEPTION_LIST);
    }
    /* Threads of one priority take turns in the order they became ready, as
     * the NT scheduler's queues have them. Round-robin by slot after the
     * thread that switched out, the threads in the slots between two
     * periodic threads and a spinning one never ran: Splinter Cell Chaos
     * Theory's DirectSound thread polls at the main thread's priority, three
     * timer threads woke every few milliseconds, and each wait handed the CPU
     * back to the poller (the slots after them), which got a new quantum
     * every time; the main thread, ready in an earlier slot, starved and the
     * load stalled behind its loading picture. A thread switched out while
     * running keeps its place and the rest of its quantum; one whose quantum
     * ran out goes to the back with a new one; one that waits gets a new one
     * and its place when it is ready again. */
    const uint64_t now = nc_ke_now_ns();
    /* At DISPATCH_LEVEL a thread isn't preempted (its quantum, a readied
     * thread): it runs on until it lowers the IRQL or waits. Only an ISR
     * comes in between. A switch here hands its IRQL to the next thread. */
    uint8_t *irql = nc_vm_host(k->vm, k->kpcr_va + 0x24);
    const bool pinned = cur && cur->state == NC_T_RUNNING && !cur->suspend && cur != k->isr_thread &&
                        cur != k->dpc_thread && !k->in_isr && !k->in_dpc && *irql >= 2;
    if (cur && cur != k->isr_thread && cur != k->dpc_thread &&
        (cur->state != NC_T_RUNNING || cur->slice_expired)) {
        starve_unboost(k, cur);         /* it waits, ends, or its quantum is over (not preempted) */
    }
    if (cur && cur->state == NC_T_RUNNING) {
        if (cur->slice_expired) {
            cur->ready_seq = ++k->ready_clock;
            cur->slice_used_ns = 0;
        } else {
            cur->ready_seq = cur->run_seq ? cur->run_seq : ++k->ready_clock;
            if (cur == k->slice_thread && cur->slice_start_ns) {
                cur->slice_used_ns += now - cur->slice_start_ns;
            }
        }
        cur->slice_expired = false;
        cur->state = NC_T_READY;
    } else if (cur) {
        cur->slice_used_ns = 0;         /* it waits or ends: a new quantum when it runs again */
        cur->slice_expired = false;
        cur->ready_seq = 0;
        if (cur == k->slice_thread) {
            k->slice_thread = NULL;
        }
    }

    k->force_switch = false;

    /* A thread that waits raised (the Chihiro's Sega USB driver waits for its
     * transfer at DISPATCH_LEVEL), or suspends itself so, keeps its IRQL; the
     * CPU drops to PASSIVE_LEVEL while it is off, as the kernel's idle loop drains the DPCs
     * whatever IRQL the waiter had, or the DPC that ends the wait never runs. */
    if (cur && !pinned && cur->state != NC_T_TERMINATED && cur != k->isr_thread && cur != k->dpc_thread &&
        !k->in_isr && !k->in_dpc && *irql > 0) {
        static unsigned s_logged;
        if (s_logged++ < 8) {
            nc_log("hakuX-native", "ps: thread t%u leaves the CPU (state %d%s) at IRQL %u: lowered meanwhile", cur->id,
                   cur->state, cur->suspend ? ", suspended" : "", *irql);
        }
        cur->wait_irql = *irql;
        cur->has_wait_irql = true;
        *irql = 0;
    }

    /* Code an ISR interrupted above DISPATCH_LEVEL continues first. Then the
     * highest priority ready thread, round-robin after the current one. When
     * every thread waits, the guest CPU idles until the next timeout, timer
     * or interrupt. */
    const unsigned start = cur ? (unsigned)(cur - k->threads) + 1 : 0;
    NcThread *next = NULL;
    uint64_t idle_since = 0;
    bool clock_first = false;   /* nothing ready behind the interrupt work: the clock after all */
    for (;;) {
        bool fired;
        nc_io_poll(k); /* a disc read done sets the event a thread waits on */
        nc_intr_dispatch(k, true);
        nc_dpc_dispatch(k);
        /* the ISR or DPC readied runs before timeouts fall due (nc_intr_ahead) */
        const bool clock = clock_first || !nc_intr_ahead(k);
        const uint64_t timer_due = clock ? nc_timer_poll(k, &fired) : 0;
        uint64_t deadline = clock ? nc_ke_check_waits(k) : 0;
        if (timer_due && (!deadline || timer_due < deadline)) {
            deadline = timer_due;
        }
        if (k->resume_first && k->resume_first->state == NC_T_READY && !k->in_isr) {
            next = k->resume_first;
        } else if (pinned && !(k->isr_thread && k->isr_thread->state == NC_T_READY)) {
            next = cur;
        } else {
            for (unsigned n = 0; n < NC_MAX_THREADS; n++) {
                NcThread *t = &k->threads[(start + n) % NC_MAX_THREADS];
                if (t->state != NC_T_READY || t->suspend) {
                    continue;
                }
                if (!t->ready_seq) {
                    t->ready_seq = ++k->ready_clock;    /* ready since the last pass */
                }
                if (!next || t->priority > next->priority ||
                    (t->priority == next->priority && t->ready_seq < next->ready_seq)) {
                    next = t;
                }
            }
        }
        if (next) {
            break;
        }
        if (!clock) {
            clock_first = true;
            continue;
        }
        /* Idle. With no timeout pending only an interrupt can wake a thread:
         * give up after a while without one. Paused meanwhile, here it
         * waits (the pause's wake brings it round). */
        nc_kernel_pause_point(k, f, true);
        const uint64_t now = nc_ke_now_ns();
        if (!idle_since) {
            idle_since = now;
        }
        if (!deadline && now - idle_since > 30ull * 1000000000u) {
            nc_kernel_request_stop(k, f, "no runnable thread: every thread waits with no timeout (idle 30 s)");
            return;
        }
        g_nc_sched.idles++;
        nc_irq_idle_wait(deadline ? nc_ke_host_ns(deadline) : 0, 1000000000u);    /* on the host's clock */
        nc_ke_update_time(k);
    }
    const bool was_resume_first = next == k->resume_first;
    if (next == k->resume_first) {
        k->resume_first = NULL;
    }
    if (next != cur) {
        g_nc_sched.switches++;
    }
    if (cur && cur != next && cur->state == NC_T_TERMINATED) {
        /* Off its stack for good: the pages go back (titles start threads per
         * movie and load), the slot can hold a new thread. Its ETHREAD stays,
         * signaled, for whoever still holds a handle. */
        const uint32_t end = cur->stack_base + (cur->tib_base ? 0 : NC_PAGE);  /* nc_ps_old_stacks's page */
        for (uint32_t p = cur->stack_limit; p < end; p += NC_PAGE) {
            const uint32_t pa = nc_vm_phys(k->vm, p);
            if (pa != UINT32_MAX) {
                nc_vm_unmap(k->vm, p, NC_PAGE); /* unmapped before it can be handed out again */
                nc_vm_free_phys(k->vm, pa & ~(NC_PAGE - 1), NC_PAGE);
            }
        }
        nc_ps_stack_free(k, cur->stack_limit, cur->stack_base - cur->stack_limit);
        cur->state = NC_T_FREE;
    }
    if (next->has_wait_irql) {
        *irql = next->wait_irql;        /* its wait done, back at the IRQL it waited at */
        next->has_wait_irql = false;
    } else if (next != cur && *irql > 0 && !was_resume_first && next != k->isr_thread && next != k->dpc_thread &&
               !k->in_isr && !k->in_dpc) {
        /* (an interrupted thread back from its ISR has its own IRQL) */
        static unsigned s_logged;
        if (s_logged++ < 12) {
            nc_log("hakuX-native", "ps: t%u starts at IRQL %u it didn't raise (from t%u, state %d%s)", next->id,
                   *irql, cur ? cur->id : 0, cur ? (int)cur->state : -1, pinned ? ", pinned" : "");
        }
    }
    nc_frame_load(f, &next->ctx);
    next->fresh = false;
    pcr_enter(k, next);
    k->current = next;
    next->state = NC_T_RUNNING;
    g_ready_since[next - k->threads] = 0;
    next->run_seq = next->ready_seq;    /* its place, kept if it is switched out */
    next->ready_seq = 0;
    if (next != k->isr_thread && next != k->dpc_thread) {
        /* the rest of its quantum (an ISR or a DPC neither ends nor restarts it) */
        const uint64_t q = quantum_ns(k), t0 = nc_ke_now_ns();
        k->slice_thread = next;
        next->slice_start_ns = t0;
        k->slice_due_ns = t0 + (next->slice_used_ns < q ? q - next->slice_used_ns : 1);
        nc_kernel_clock_arm(k); /* back from an ISR, its slice may be over */
    }
}

void nc_ps_terminate_current(NcKernel *k, uint32_t status)
{
    NcThread *t = k->current;
    if (!t) {
        return;
    }
    t->state = NC_T_TERMINATED;
    nc_vm_wr32(k->vm, t->ethread + ET_EXIT_STATUS, status);
    nc_vm_wr32(k->vm, t->ethread + KT_SIGNAL_STATE, 1); /* the thread object is signaled */
    k->resched = true;
}

/* PsCreateSystemThreadEx(ThreadHandle, ThreadExtensionSize, KernelStackSize, TlsDataSize,
 *   ThreadId, StartRoutine, StartContext, CreateSuspended, DebuggerThread, SystemRoutine).
 * TLS data sits at the top of the stack. With a SystemRoutine the thread starts in
 * SystemRoutine(StartRoutine, StartContext), else in StartRoutine(StartContext). */
static uint64_t PsCreateSystemThreadEx(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    NcThread *t = thread_create(k, a[2], a[3], a[1]);
    if (!t) {
        return NC_STATUS_INSUFFICIENT_RESOURCES;
    }
    nc_vm_wr32(k->vm, t->ethread + ET_START_ADDRESS, a[5]);
    uint32_t esp = t->frame_top - 16;
    uint32_t eip;
    if (a[9]) {
        esp -= 12;
        nc_vm_wr32(k->vm, esp, k->thread_return_va);
        nc_vm_wr32(k->vm, esp + 4, a[5]);
        nc_vm_wr32(k->vm, esp + 8, a[6]);
        eip = a[9];
    } else {
        esp -= 8;
        nc_vm_wr32(k->vm, esp, k->thread_return_va);
        nc_vm_wr32(k->vm, esp + 4, a[6]);
        eip = a[5];
    }
    nc_context_init(k->cpu, &t->ctx, eip, esp);

    uint32_t h = nc_ob_handle(k, t->ethread, NC_OB_THREAD);
    if (a[0]) {
        nc_vm_wr32(k->vm, a[0], h);
    }
    if (a[4]) {
        nc_vm_wr32(k->vm, a[4], t->id);
    }
    t->state = NC_T_READY;
    t->suspend = (a[7] & 0xff) ? 1 : 0;
    nc_log("hakuX-native", "ps: thread %u created: start %08x (%s), stack %08x-%08x (asked %x), tls %u%s", t->id,
           a[5], a[9] ? "via system routine" : "direct", t->stack_limit, t->stack_base, a[2], a[3],
           t->suspend ? ", suspended" : "");
    return NC_STATUS_SUCCESS;
}

/* The thread a handle names (NtCurrentThread is -2). */
static NcThread *thread_of_handle(NcKernel *k, uint32_t handle)
{
    if (handle == 0xFFFFFFFEu) {
        return k->current;
    }
    enum NcObType type;
    uint32_t obj = nc_ob_lookup(k, handle, &type);
    return obj && type == NC_OB_THREAD ? nc_ps_thread_of(k, obj) : NULL;
}

static uint32_t suspend(NcKernel *k, NcThread *t)
{
    uint32_t prev = t->suspend++;
    if (t == k->current) {
        k->resched = true;
    }
    return prev;
}

static uint32_t resume(NcKernel *k, NcThread *t)
{
    uint32_t prev = t->suspend;
    if (t->suspend && !--t->suspend) {
        k->resched = true;
    }
    return prev;
}

void nc_ps_debug_resume(NcKernel *k, unsigned id)
{
    for (unsigned i = 0; i < NC_MAX_THREADS; i++) {
        NcThread *t = &k->threads[i];
        if (t->state != NC_T_FREE && t->id == id) {
            nc_log("hakuX-native", "debug: t%u resumed (suspend count was %u)", id, resume(k, t));
            return;
        }
    }
}

/* NtSuspendThread(ThreadHandle, PreviousSuspendCount) / NtResumeThread(...) */
static uint64_t NtSuspendThread(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    NcThread *t = thread_of_handle(k, a[0]);
    if (!t) {
        return NC_STATUS_INVALID_HANDLE;
    }
    uint32_t prev = suspend(k, t);
    if (a[1]) {
        nc_vm_wr32(k->vm, a[1], prev);
    }
    return NC_STATUS_SUCCESS;
}

static uint64_t NtResumeThread(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    NcThread *t = thread_of_handle(k, a[0]);
    if (!t) {
        /* a thread that has exited: nothing to resume (a valid handle still) */
        enum NcObType type;
        if (!nc_ob_lookup(k, a[0], &type) || type != NC_OB_THREAD) {
            return NC_STATUS_INVALID_HANDLE;
        }
        if (a[1]) {
            nc_vm_wr32(k->vm, a[1], 0);
        }
        return NC_STATUS_SUCCESS;
    }
    uint32_t prev = resume(k, t);
    if (a[1]) {
        nc_vm_wr32(k->vm, a[1], prev);
    }
    return NC_STATUS_SUCCESS;
}

/* KeSuspendThread(Thread) / KeResumeThread(Thread) -> previous suspend count */
static uint64_t KeSuspendThread(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    NcThread *t = nc_ps_thread_of(k, a[0]);
    return t ? suspend(k, t) : 0;
}

static uint64_t KeResumeThread(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    NcThread *t = nc_ps_thread_of(k, a[0]);
    return t ? resume(k, t) : 0;
}

/* PsTerminateSystemThread(ExitStatus): never returns. */
static uint64_t PsTerminateSystemThread(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    nc_log("hakuX-native", "ps: thread %u exits (%08x)", k->current ? k->current->id : 0, a[0]);
    nc_ps_terminate_current(k, a[0]);
    return 0;
}

/* PsCreateSystemThread(ThreadHandle, ThreadId, StartRoutine, StartContext, DebuggerThread):
 * PsCreateSystemThreadEx with the default stack and no TLS or extension */
static uint64_t PsCreateSystemThread(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    const uint32_t ex[10] = {a[0], 0, 0, 0, a[1], a[2], a[3], 0, a[4], 0};
    return PsCreateSystemThreadEx(k, f, ex);
}

/* Ends t's alertable wait with STATUS_ALERTED; returns whether it was waiting so. */
static bool alert(NcKernel *k, NcThread *t)
{
    if (t->state != NC_T_WAITING || !t->wait.alertable) {
        return false;
    }
    nc_context_set_gpr(&t->ctx, NC_EAX, 0x00000101u); /* STATUS_ALERTED */
    t->state = NC_T_READY;
    if (k->current && t->priority > k->current->priority) {
        k->resched = true;
    }
    return true;
}

/* KeAlertThread(Thread, AlertMode) -> BOOLEAN it was alerted already (an alert
 * isn't kept pending here: one not waiting alertably is not alerted) */
static uint64_t KeAlertThread(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    NcThread *t = nc_ps_thread_of(k, a[0]);
    if (t) {
        alert(k, t);
    }
    return 0;
}

/* KeAlertResumeThread(Thread) -> previous suspend count */
static uint64_t KeAlertResumeThread(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    NcThread *t = nc_ps_thread_of(k, a[0]);
    if (!t) {
        return 0;
    }
    alert(k, t);
    return resume(k, t);
}

/* PsQueryStatistics(ProcessStatistics): PS_STATISTICS { Length, ThreadCount, HandleCount } */
static uint64_t PsQueryStatistics(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    if (nc_vm_rd32(k->vm, a[0]) != 12) {
        return NC_STATUS_INVALID_PARAMETER;
    }
    uint32_t threads = 0, handles = 0;
    for (unsigned i = 0; i < k->threads_hi; i++) {
        const enum NcThreadState st = k->threads[i].state;
        threads += st != NC_T_FREE && st != NC_T_TERMINATED && &k->threads[i] != k->dpc_thread &&
                   &k->threads[i] != k->isr_thread;
    }
    for (unsigned i = 1; i < NC_MAX_HANDLES; i++) {
        handles += k->handle_table[i].object != 0;
    }
    nc_vm_wr32(k->vm, a[0] + 4, threads);
    nc_vm_wr32(k->vm, a[0] + 8, handles);
    return NC_STATUS_SUCCESS;
}

/* PsSetCreateThreadNotifyRoutine(NotifyRoutine): accepted, never called (no
 * title in the census registers one; the debug monitor does) */
static uint64_t PsSetCreateThreadNotifyRoutine(NcKernel *k, NcFrame *f, const uint32_t *a)
{
    nc_log("hakuX-native", "ps: thread notify routine %08x registered: not called here", a[0]);
    return NC_STATUS_SUCCESS;
}

void nc_ps_register(NcKernel *k)
{
    nc_kernel_impl(k, "PsCreateSystemThread", PsCreateSystemThread);
    nc_kernel_impl(k, "KeAlertThread", KeAlertThread);
    nc_kernel_impl(k, "KeAlertResumeThread", KeAlertResumeThread);
    nc_kernel_impl(k, "PsQueryStatistics", PsQueryStatistics);
    nc_kernel_impl(k, "PsSetCreateThreadNotifyRoutine", PsSetCreateThreadNotifyRoutine);
    nc_kernel_impl(k, "PsCreateSystemThreadEx", PsCreateSystemThreadEx);
    nc_kernel_impl(k, "PsTerminateSystemThread", PsTerminateSystemThread);
    nc_kernel_impl(k, "NtSuspendThread", NtSuspendThread);
    nc_kernel_impl(k, "NtResumeThread", NtResumeThread);
    nc_kernel_impl(k, "KeSuspendThread", KeSuspendThread);
    nc_kernel_impl(k, "KeResumeThread", KeResumeThread);
}

/* Every thread for a fault or timeout report: what it is doing or waiting
 * for (dispatcher type, signal state), and the top of its stack. */
void nc_kernel_dump_threads(NcKernel *k, int fd)
{
    static const char *const k_state[] = {"free", "ready", "running", "waiting", "suspended", "terminated"};
    char line[640];
    const uint64_t now = nc_ke_now_ns();
    for (unsigned i = 0; i < NC_MAX_THREADS; i++) {
        const NcThread *t = &k->threads[i];
        if (t->state == NC_T_FREE) {
            continue;
        }
        const bool cur = t == k->current;
        const uint32_t eip = cur && k->frame ? nc_frame_eip(k->frame) : nc_context_eip(&t->ctx);
        const uint32_t esp = cur && k->frame ? nc_frame_gpr(k->frame, NC_ESP) : nc_context_gpr(&t->ctx, NC_ESP);
        int n = snprintf(line, sizeof(line), "hakuX-native-frontier:   thread t%u %s prio %d%s eip %08x esp %08x",
                         t->id, k_state[t->state], t->priority, t->suspend ? " suspended" : "", eip, esp);
        if (t->state == NC_T_WAITING) {
            n += snprintf(line + n, sizeof(line) - (size_t)n, " | wait%s%s", t->wait.wait_all ? " all" : "",
                          t->wait.alertable ? " alertable" : "");
            if (t->wait.deadline_ns) {
                n += snprintf(line + n, sizeof(line) - (size_t)n, " in %lld ms",
                              (long long)((int64_t)(t->wait.deadline_ns - now) / 1000000));
            }
            for (unsigned w = 0; w < t->wait.count && w < 6; w++) {
                const uint32_t o = t->wait.objects[w];
                n += snprintf(line + n, sizeof(line) - (size_t)n, " %08x(type %u sig %d)", o,
                              nc_vm_phys(k->vm, o) != UINT32_MAX ? *(const uint8_t *)nc_vm_host(k->vm, o) : 0xFF,
                              nc_vm_phys(k->vm, o + 4) != UINT32_MAX ? (int)nc_vm_rd32(k->vm, o + 4) : -1);
            }
            if (t->wait.cs) {
                n += snprintf(line + n, sizeof(line) - (size_t)n, " cs %08x", t->wait.cs);
            }
        }
        if (nc_vm_phys(k->vm, esp) != UINT32_MAX) {
            n += snprintf(line + n, sizeof(line) - (size_t)n, " | stack");
            for (unsigned w = 0; w < 8 && nc_vm_phys(k->vm, esp + 4 * w) != UINT32_MAX; w++) {
                n += snprintf(line + n, sizeof(line) - (size_t)n, " %08x", nc_vm_rd32(k->vm, esp + 4 * w));
            }
            /* Return address candidates deeper down: dwords inside the title image. */
            n += snprintf(line + n, sizeof(line) - (size_t)n, " | calls");
            unsigned found = 0;
            for (unsigned w = 8; w < 512 && found < 12 && nc_vm_phys(k->vm, esp + 4 * w) != UINT32_MAX; w++) {
                const uint32_t v = nc_vm_rd32(k->vm, esp + 4 * w);
                if (v >= k->xbe_base && v < k->xbe_base + k->xbe_size) {
                    n += snprintf(line + n, sizeof(line) - (size_t)n, " %08x", v);
                    found++;
                }
            }
        }
        line[n++] = '\n';
        nc_dump_line(fd, line, (size_t)n);
    }
}
