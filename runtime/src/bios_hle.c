/* bios_hle.c — opt-in High-Level Emulation tier for PSX BIOS kernel services.
 *
 * See bios_hle.h for the design (LLE default + oracle, per-game opt-in,
 * unimplemented services fall through to the recompiled BIOS, boot shell-skip,
 * always-on observability ring).
 *
 * v1 service coverage — the B0 event family, ground-truthed instruction by
 * instruction against the SCPH1001 kernel (ROM 0xBFC11644..0xBFC11A84, kernel
 * RAM 0x1B44..0x1F8C; cross-checked with docs/psx_bios_disasm.txt B0 table @
 * 0x874 and PSX-SPX "Kernel: Events"):
 *
 *   B0:0x07 DeliverEvent(class, spec)
 *   B0:0x08 OpenEvent(class, spec, mode, func)
 *   B0:0x09 CloseEvent(event)
 *   B0:0x0B TestEvent(event)
 *   B0:0x0C EnableEvent(event)
 *   B0:0x0D DisableEvent(event)
 *
 * EvCB table: base pointer at kernel [0x120], size in bytes at [0x124], one
 * 0x1C-byte entry per event: +0x00 class, +0x04 status, +0x08 spec, +0x0C
 * mode, +0x10 func. Status values: 0 free, 0x1000 disabled, 0x2000 enabled,
 * 0x4000 ready/delivered. Mode values: 0x1000 = call callback on delivery,
 *0x2000 = mark ready (polled via TestEvent/WaitEvent).
 *
 * Everything else (WaitEvent — it blocks; threads; pads; the card/CD stack;
 * all of A0/C0) falls through to LLE in v1, exactly like gbarecomp's
 * machine-state SWIs. The recompiled BIOS stays fully load-bearing for them.
 *
 * TIMING NOTE: cycle costs charged here are approximations of the kernel
 * routine's dynamic instruction count (vector stub + table handler + body).
 * LLE accrues the exact count by executing; cycle-exact HLE is a documented
 * limitation of the opt-in tier. LLE remains the timing oracle.
 */

#include "bios_hle.h"
#include "psx_memory.h"

#include "cpu_state.h"
#include "psx_cycles.h"

#include <stddef.h>
#include <string.h>

/* fntrace.c — game-entry handoff latch (drives the boot turbo window). */
extern int fntrace_is_game_started(void);

/* ── hook slot (referenced by the generated dispatch trampoline) ─────────── */

int (*g_psx_bios_hle_hook)(struct CPUState* cpu, uint32_t phys) = NULL;

/* ── mode state ──────────────────────────────────────────────────────────── */

static int s_call_hle_on     = 0;   /* service kernel calls in HLE */
static int s_boot_skip_on    = 0;   /* one-shot shell intercept */
static int s_shell_skipped   = 0;   /* boot skip already fired */
static int s_null_guard_on   = 0;   /* refuse retail-refused libc writes */
static int s_heap_wanted     = 0;   /* [runtime] bios_heap = "retail" */
static int s_heap_on         = 0;   /* ... and the image is OpenBIOS */
static uint32_t s_heap       = 0;   /* guest address of the heap's descriptor */

/* Per-image anchors come from the LINKED recompiled BIOS itself
 * (psx_bios_image, emitted into <stem>_dispatch.c from the BIOS profile's
 * [recompiler.runtime_exports]). For SCPH1001 the shell is unpacked to RAM
 * 0x30000 by LoadRunShell (ROM 0xBFC06FF0: memcpy(0x80030000, 0xBFC18000,
 * 0x67FF0)) and entered via an indirect call, which always routes through
 * the dispatcher. A profile that omits an anchor exports 0 = the feature is
 * STRUCTURALLY UNAVAILABLE on that BIOS (never "address 0"): the boot skip
 * then simply never fires, and DeliverEvent callbacks stay LLE. */
#include "psx_bios_image.h"

/* Kernel EvCB table anchors (docs/psx_bios_disasm.txt; kseg1 like the kernel
 * itself uses so reads/writes are plain RAM traffic). */
#define KADDR_EVCB_BASE 0xA0000120u
#define KADDR_EVCB_SIZE 0xA0000124u

/* EvCB field offsets / values (SCPH1001 kernel + PSX-SPX). */
#define EVCB_STRIDE   0x1Cu
#define EV_CLASS      0x00u
#define EV_STATUS     0x04u
#define EV_SPEC       0x08u
#define EV_MODE       0x0Cu
#define EV_FUNC       0x10u
#define EVST_FREE     0x0000u
#define EVST_DISABLED 0x1000u
#define EVST_ENABLED  0x2000u
#define EVST_READY    0x4000u
#define EVMD_CALLBACK 0x1000u
#define EVMD_MARK     0x2000u

/* DeliverEvent's callback return site (psx_bios_image.deliver_event_ret):
 * the instruction after the kernel loop's `jalr v0` — the exact $ra an LLE
 * delivery gives the callback, reused here so the dispatch return contract
 * matches. 0 = unknown for this BIOS: callback delivery stays LLE. */

/* ── always-on ring ──────────────────────────────────────────────────────── */

static PsxHleCallEntry s_ring[PSX_HLE_RING_CAP];
static uint64_t        s_ring_seq = 0;

static void hle_record(uint32_t vector, uint32_t fn, const CPUState* cpu,
                       uint32_t v0, uint8_t route)
{
    if (!PSX_HAS_DIAGNOSTIC_RINGS) return;
    /* Thread attribution: current TCB via the kernel's process block chain
     * (0x108 -> PCB, PCB[0] -> running TCB; SCPH1001 layout, stable across
     * kernel versions). Distinguishes which guest thread issued each call —
     * load-bearing for event-consumption races (MMX6 card check). */
    uint32_t pcb = cpu->read_word(0xA0000108u);
    uint32_t pcb_phys = pcb & 0x1FFFFFFFu;
    uint32_t tcb = (pcb != 0u && pcb_phys < psx_ram_live_bytes())
                       ? cpu->read_word(0xA0000000u | pcb_phys) : 0u;
    extern int psx_get_in_exception(void);
    uint8_t in_exc = (uint8_t)(psx_get_in_exception() ? 1u : 0u);

    /* Collapse tight polling cycles: guest code that spins on a handful of
     * calls (e.g. MMX6's 4-way TestEvent card poll at ~175K calls/s) would
     * otherwise flush the whole ring in ~0.1s. If an identical call
     * (vector/fn/args/ra/result/route/thread) exists among the last 8
     * entries, count it there. The first and last occurrence cycles plus the
     * exact repeat count survive; any change in args, result, or issuing
     * thread appends a fresh entry, so every TRANSITION is ring-ordered. */
    uint64_t back = s_ring_seq < 8 ? s_ring_seq : 8;
    for (uint64_t k = 1; k <= back; k++) {
        PsxHleCallEntry* p = &s_ring[(s_ring_seq - k) & (PSX_HLE_RING_CAP - 1)];
        if (p->vector == vector && p->fn == fn && p->route == route &&
            p->a0 == cpu->gpr[4] && p->a1 == cpu->gpr[5] &&
            p->a2 == cpu->gpr[6] && p->a3 == cpu->gpr[7] &&
            p->ra == cpu->gpr[31] && p->v0 == v0 &&
            p->tcb == tcb && p->in_exc == in_exc) {
            p->repeat++;
            p->cycle_last = psx_get_cycle_count();
            return;
        }
    }
    PsxHleCallEntry* e = &s_ring[s_ring_seq & (PSX_HLE_RING_CAP - 1)];
    e->seq    = s_ring_seq;
    e->cycle  = psx_get_cycle_count();
    e->cycle_last = e->cycle;
    e->vector = vector;
    e->fn     = fn;
    e->a0     = cpu->gpr[4];
    e->a1     = cpu->gpr[5];
    e->a2     = cpu->gpr[6];
    e->a3     = cpu->gpr[7];
    e->ra     = cpu->gpr[31];
    e->v0     = v0;
    e->repeat = 1;
    e->tcb    = tcb;
    e->route  = route;
    e->in_exc = in_exc;
    s_ring_seq++;
}

uint64_t psx_hle_ring_seq(void) { return s_ring_seq; }

const PsxHleCallEntry* psx_hle_ring_entry(uint64_t seq_index)
{
    if (seq_index >= s_ring_seq) return NULL;
    if (s_ring_seq - seq_index > PSX_HLE_RING_CAP) return NULL; /* evicted */
    return &s_ring[seq_index & (PSX_HLE_RING_CAP - 1)];
}

/* ── B0 event services (SCPH1001 kernel semantics, on real guest EvCBs) ──── */

/* get_free_EvCB_slot (kernel 0x1D00): first status==0 slot index, else -1. */
static uint32_t ev_free_slot(const CPUState* cpu, uint32_t base, uint32_t n)
{
    for (uint32_t i = 0; i < n; i++) {
        if (cpu->read_word(base + i * EVCB_STRIDE + EV_STATUS) == EVST_FREE)
            return i;
    }
    return 0xFFFFFFFFu;
}

/* OpenEvent (kernel 0x1D8C): claim a free EvCB, fill it, status=disabled,
 * return 0xF1000000|slot; no free slot => 0xFFFFFFFF. */
static void hle_open_event(CPUState* cpu, uint32_t base, uint32_t n)
{
    uint32_t slot = ev_free_slot(cpu, base, n);
    if (slot == 0xFFFFFFFFu) {
        cpu->gpr[2] = 0xFFFFFFFFu;
    } else {
        uint32_t ev = base + slot * EVCB_STRIDE;
        cpu->write_word(ev + EV_CLASS,  cpu->gpr[4]);
        cpu->write_word(ev + EV_SPEC,   cpu->gpr[5]);
        cpu->write_word(ev + EV_MODE,   cpu->gpr[6]);
        cpu->write_word(ev + EV_FUNC,   cpu->gpr[7]);
        cpu->write_word(ev + EV_STATUS, EVST_DISABLED);
        cpu->gpr[2] = 0xF1000000u | slot;
    }
    psx_cpu_charge(40u + 6u * (slot == 0xFFFFFFFFu ? n : slot + 1u));
}

/* CloseEvent (kernel 0x1E1C): status=free, return 1. */
static void hle_close_event(CPUState* cpu, uint32_t base)
{
    uint32_t ev = base + (cpu->gpr[4] & 0xFFFFu) * EVCB_STRIDE;
    cpu->write_word(ev + EV_STATUS, EVST_FREE);
    cpu->gpr[2] = 1u;
    psx_cpu_charge(36u);
}

/* TestEvent (kernel 0x1EC8): ready => re-arm to enabled and return 1, else 0. */
static void hle_test_event(CPUState* cpu, uint32_t base)
{
    uint32_t ev = base + (cpu->gpr[4] & 0xFFFFu) * EVCB_STRIDE;
    if (cpu->read_word(ev + EV_STATUS) == EVST_READY) {
        cpu->write_word(ev + EV_STATUS, EVST_ENABLED);
        cpu->gpr[2] = 1u;
    } else {
        cpu->gpr[2] = 0u;
    }
    psx_cpu_charge(40u);
}

/* EnableEvent (kernel 0x1F10) / DisableEvent (kernel 0x1F4C): a non-free
 * event's status is set to enabled/disabled; return 1 either way. NOTE the
 * kernel really does discard a pending READY on EnableEvent — faithful. */
static void hle_set_event_status(CPUState* cpu, uint32_t base, uint32_t status)
{
    uint32_t ev = base + (cpu->gpr[4] & 0xFFFFu) * EVCB_STRIDE;
    if (cpu->read_word(ev + EV_STATUS) != EVST_FREE)
        cpu->write_word(ev + EV_STATUS, status);
    cpu->gpr[2] = 1u;
    psx_cpu_charge(40u);
}

/* DeliverEvent (kernel 0x1B44): for every ENABLED EvCB matching class+spec,
 * mode MARK => status=READY; mode CALLBACK => call the handler exactly as the
 * kernel's `jalr v0` does (same $ra, args untouched). */
static void hle_deliver_event(CPUState* cpu, uint32_t base, uint32_t n)
{
    uint32_t cls  = cpu->gpr[4];
    uint32_t spec = cpu->gpr[5];
    for (uint32_t i = 0; i < n; i++) {
        uint32_t ev = base + i * EVCB_STRIDE;
        if (cpu->read_word(ev + EV_STATUS) != EVST_ENABLED) continue;
        if (cpu->read_word(ev + EV_CLASS) != cls)  continue;
        if (cpu->read_word(ev + EV_SPEC)  != spec) continue;
        uint32_t mode = cpu->read_word(ev + EV_MODE);
        if (mode == EVMD_MARK) {
            cpu->write_word(ev + EV_STATUS, EVST_READY);
        } else if (mode == EVMD_CALLBACK) {
            uint32_t func = cpu->read_word(ev + EV_FUNC);
            /* deliver_event_ret == 0 never reaches here: configure() refuses
             * call-HLE when the linked BIOS exports no anchor (dropping a
             * callback silently wedges Ape LOAD card EvCBs). */
            if (func != 0 && psx_bios_image.deliver_event_ret != 0) {
                /* Nested guest call, same shape as any compiled call site.
                 * $ra is the kernel's real post-jalr address so the callback
                 * returns through the standard dispatch contract; the caller's
                 * $ra is restored before the hook returns. */
                uint32_t saved_ra = cpu->gpr[31];
                cpu->gpr[31] = psx_bios_image.deliver_event_ret;
                extern int g_exec_phase;   /* wall-time sampler (dirty_ram_interp.c) */
                int prev_phase = g_exec_phase;
                g_exec_phase = 3;   /* compiled route; dirty/native callees re-tag inside */
                psx_dispatch_call(cpu, func, psx_bios_image.deliver_event_ret);
                g_exec_phase = prev_phase;
                cpu->gpr[31] = saved_ra;
            }
        }
        /* mode==anything else: the kernel loop skips it — so do we. */
    }
    /* Return value: the kernel returns with v0 = last comparison scratch; no
     * caller may depend on it (libapi types DeliverEvent void). Set 0 for a
     * stable, observable value. */
    cpu->gpr[2] = 0u;
    psx_cpu_charge(36u + 12u * n);
}

/* B0 vector service. Returns 1 iff serviced in HLE. */
static int hle_service_b0(CPUState* cpu, uint32_t fn)
{
    /* Kernel executive not initialized yet (InitEvents hasn't run) => the
     * EvCB table doesn't exist; everything stays LLE. */
    uint32_t base = cpu->read_word(KADDR_EVCB_BASE);
    if (base == 0) return 0;
    uint32_t n = cpu->read_word(KADDR_EVCB_SIZE) / EVCB_STRIDE;
    if (n == 0 || n > 0x1000u) return 0; /* implausible table => LLE */

    switch (fn) {
    case 0x07u: hle_deliver_event(cpu, base, n);                  return 1;
    case 0x08u: hle_open_event(cpu, base, n);                     return 1;
    case 0x09u: hle_close_event(cpu, base);                       return 1;
    case 0x0Bu: hle_test_event(cpu, base);                        return 1;
    case 0x0Cu: hle_set_event_status(cpu, base, EVST_ENABLED);    return 1;
    case 0x0Du: hle_set_event_status(cpu, base, EVST_DISABLED);   return 1;
    default:    return 0; /* WaitEvent, threads, pads, card, ... => LLE */
    }
}

/* ── retail's refusals in the libc writers ───────────────────────────────── */

/* The retail kernel's A0 copy and fill routines do nothing when the guarded
 * pointer is NULL or the length is negative (PSX-SPX, "BIOS Memory
 * Fill/Copy/Compare"). OpenBIOS's ones write anyway, from address 0 upward:
 * over the exception vector and the kernel. A game that relies on the retail
 * refusal then loses its interrupts and stops (measured: a sound-buffer
 * memset(NULL, 0, 0x85E00) at start-up). Return 1 iff the call is one the
 * retail kernel refuses; a call it would perform stays LLE, byte and cycle. */
static int hle_refused_libc_write(CPUState* cpu, uint32_t fn)
{
    uint32_t guarded, len, v0;
    switch (fn) {
    case 0x27u: /* bcopy(src, dst, len): retail tests src and returns it */
    case 0x2Au: /* memcpy(dst, src, len) */
    case 0x2Cu: /* memmove(dst, src, len) */
        guarded = cpu->gpr[4]; len = cpu->gpr[6]; v0 = guarded; break;
    case 0x28u: /* bzero(dst, len) */
        guarded = cpu->gpr[4]; len = cpu->gpr[5];
        v0 = (len == 0u || len > 0x7FFFFFFFu) ? 0u : guarded; break;
    case 0x2Bu: /* memset(dst, byte, len) */
        guarded = cpu->gpr[4]; len = cpu->gpr[6];
        v0 = (len == 0u || len > 0x7FFFFFFFu) ? 0u : guarded; break;
    default:
        return 0;
    }
    if (guarded != 0u && len <= 0x7FFFFFFFu) return 0;
    /* A guest that installed its own routine owns its behavior: only the
     * kernel's ROM routine is stood in for. */
    if ((cpu->read_word(0xA0000200u + fn * 4u) & 0x1FF80000u) != 0x1FC00000u)
        return 0;
    cpu->gpr[2] = v0;
    psx_cpu_charge(24u); /* vector stub, table jump, the two tests */
    return 1;
}

/* ── the retail kernel's heap ────────────────────────────────────────────── */

/* The retail A0 heap (PSX-SPX, "BIOS Memory Allocation"): each block is one
 * header word, the payload size with bit 0 set while free, then the payload;
 * blocks follow one another; malloc takes the first free block that fits and
 * joins free neighbours on its way. OpenBIOS's blocks cost more, so a game that
 * fills its RAM with small blocks runs past 2 MiB, into the mirror of the
 * kernel (measured: 540 blocks, over by a few hundred bytes).
 *
 * All state is in guest RAM, so save states carry it: four words in front of
 * the first block, found again by their marks after a state is loaded. */
#define HEAP_MARK0 0x52484550u      /* "PEHR" */
#define HEAP_MARK1 0x31304C41u      /* "AL01" */
#define HEAP_HEAD  16u              /* mark, mark, own address, end */
#define HEAP_FREE  1u

static int heap_is_at(CPUState* cpu, uint32_t at)
{
    return cpu->read_word(at) == HEAP_MARK0 && cpu->read_word(at + 4u) == HEAP_MARK1 &&
           cpu->read_word(at + 8u) == at;
}

static int heap_find(CPUState* cpu)
{
    uint32_t a;
    if (s_heap && heap_is_at(cpu, s_heap)) return 1;
    for (a = 0x80010000u; a < 0x80200000u - HEAP_HEAD; a += 4u)
        if (heap_is_at(cpu, a)) { s_heap = a; return 1; }
    return 0;
}

static void heap_init(CPUState* cpu, uint32_t addr, uint32_t size)
{
    const uint32_t base = (addr + 3u) & ~3u;
    const uint32_t end = (addr + size) & ~3u;
    if (s_heap && heap_is_at(cpu, s_heap)) cpu->write_word(s_heap, 0u);
    s_heap = 0u;
    if (end <= base || end - base < HEAP_HEAD + 8u) return;
    s_heap = base;
    cpu->write_word(base, HEAP_MARK0);
    cpu->write_word(base + 4u, HEAP_MARK1);
    cpu->write_word(base + 8u, base);
    cpu->write_word(base + 12u, end);
    cpu->write_word(base + HEAP_HEAD, (end - base - HEAP_HEAD - 4u) | HEAP_FREE);
}

static uint32_t heap_alloc(CPUState* cpu, uint32_t size)
{
    uint32_t end, at, visited = 0u;
    if (!heap_find(cpu) || size > 0x7FFFFFF0u) return 0u;
    size = size ? (size + 3u) & ~3u : 4u;
    end = cpu->read_word(s_heap + 12u);
    for (at = s_heap + HEAP_HEAD; at < end; ) {
        uint32_t head = cpu->read_word(at), len = head & ~3u;
        ++visited;
        if (head & HEAP_FREE) {
            uint32_t next = at + 4u + len;
            while (next < end) {
                const uint32_t nh = cpu->read_word(next);
                if (!(nh & HEAP_FREE)) break;
                len += 4u + (nh & ~3u);
                next = at + 4u + len;
                ++visited;
            }
            if (len >= size) {
                if (len - size >= 8u) {
                    cpu->write_word(at, size);
                    cpu->write_word(at + 4u + size, (len - size - 4u) | HEAP_FREE);
                } else {
                    cpu->write_word(at, len);
                }
                psx_cpu_charge(60u + 8u * visited);
                return at + 4u;
            }
            cpu->write_word(at, len | HEAP_FREE);
        }
        at += 4u + len;
    }
    psx_cpu_charge(60u + 8u * visited);
    return 0u;
}

static void heap_free(CPUState* cpu, uint32_t ptr)
{
    if (!ptr || !heap_find(cpu)) return;
    cpu->write_word(ptr - 4u, cpu->read_word(ptr - 4u) | HEAP_FREE);
    psx_cpu_charge(20u);
}

/* 1 iff the call was one of the heap routines and has been done. */
static int hle_retail_heap(CPUState* cpu, uint32_t fn)
{
    const uint32_t a0 = cpu->gpr[4], a1 = cpu->gpr[5];
    uint32_t target, v0 = 0u, i;
    if (fn != 0x33u && fn != 0x34u && fn != 0x37u && fn != 0x38u && fn != 0x39u) return 0;
    if (!fntrace_is_game_started()) return 0;
    /* A routine the guest installed in the table stays the guest's. */
    target = cpu->read_word(0xA0000200u + fn * 4u) & 0x1FFFFFFFu;
    if (target >= 0x00010000u && (target & 0x1FF80000u) != 0x1FC00000u) return 0;
    switch (fn) {
    case 0x39u: heap_init(cpu, a0, a1); break;
    case 0x33u: v0 = heap_alloc(cpu, a0); break;
    case 0x34u: heap_free(cpu, a0); break;
    case 0x37u: /* calloc(count, size) */
        if (a1 && a0 > 0x7FFFFFF0u / a1) break;
        v0 = heap_alloc(cpu, a0 * a1);
        if (v0) for (i = 0u; i < a0 * a1; i++) cpu->write_byte(v0 + i, 0u);
        break;
    default: /* realloc(ptr, size) */
        if (!a0) { v0 = heap_alloc(cpu, a1); break; }
        if (!a1) { heap_free(cpu, a0); break; }
        v0 = heap_alloc(cpu, a1);
        if (v0) {
            const uint32_t old = cpu->read_word(a0 - 4u) & ~3u;
            const uint32_t n = old < a1 ? old : a1;
            for (i = 0u; i < n; i++) cpu->write_byte(v0 + i, cpu->read_byte(a0 + i));
            heap_free(cpu, a0);
        }
        break;
    }
    cpu->gpr[2] = v0;
    return 1;
}

/* ── boot shell-skip ─────────────────────────────────────────────────────── */

static int hle_boot_shell_skip(CPUState* cpu)
{
    if (!s_boot_skip_on || s_shell_skipped || fntrace_is_game_started())
        return 0;
    s_shell_skipped = 1;
    /* Return straight to LoadRunShell's call site: BIOS Main() proceeds to
     * step 8 (SYSTEM.CNF + game EXE load) exactly as if the shell had exited
     * immediately with no disc-menu interaction. Kernel state at this point
     * was built entirely by the real recompiled kernel init. */
    cpu->gpr[2] = 0u;
    hle_record(psx_bios_image.shell_entry_phys, 0u, cpu, 0u, PSX_HLE_ROUTE_BOOT);
    return 1;
}

int psx_bios_hle_boot_turbo_active(void)
{
    return s_boot_skip_on && !fntrace_is_game_started();
}

/* ── the hook ────────────────────────────────────────────────────────────── */

static int bios_hle_dispatch(struct CPUState* cpu, uint32_t phys)
{
    if (phys == 0xB0u) {
        uint32_t fn = cpu->gpr[9]; /* $t1 — the PSY-Q thunk's function number */
        int handled = s_call_hle_on ? hle_service_b0(cpu, fn) : 0;
        hle_record(0xB0u, fn, cpu, handled ? cpu->gpr[2] : 0u,
                   handled ? PSX_HLE_ROUTE_HLE : PSX_HLE_ROUTE_LLE);
        return handled;
    }
    if (phys == 0xA0u && s_null_guard_on &&
        hle_refused_libc_write(cpu, cpu->gpr[9])) {
        hle_record(0xA0u, cpu->gpr[9], cpu, cpu->gpr[2], PSX_HLE_ROUTE_HLE);
        return 1;
    }
    if (phys == 0xA0u && s_heap_on && hle_retail_heap(cpu, cpu->gpr[9])) {
        hle_record(0xA0u, cpu->gpr[9], cpu, cpu->gpr[2], PSX_HLE_ROUTE_HLE);
        return 1;
    }
    if (phys == 0xA0u || phys == 0xC0u) {
        /* No other A0/C0 services in v1 — observe + fall through. */
        hle_record(phys, cpu->gpr[9], cpu, 0u, PSX_HLE_ROUTE_LLE);
        return 0;
    }
    if (psx_bios_image.shell_entry_phys != 0 &&
        phys == psx_bios_image.shell_entry_phys)
        return hle_boot_shell_skip(cpu);
    return 0;
}

/* ── selection ───────────────────────────────────────────────────────────── */

int psx_bios_hle_dispatch_quiet(uint32_t address) {
    const uint32_t phys = address & 0x1FFFFFFFu;
    if (!g_psx_bios_hle_hook) return 1;
    if (g_psx_bios_hle_hook != bios_hle_dispatch) return 0;
    return phys != 0xA0u && phys != 0xB0u && phys != 0xC0u &&
        (!psx_bios_image.shell_entry_phys || phys != psx_bios_image.shell_entry_phys);
}

void psx_bios_hle_configure(int call_hle, int boot_skip)
{
    /* IMPORTANT (Ape Escape + OpenBIOS): clamp call-HLE to deliver_event_ret.
     * OpenBIOS omits the anchor; servicing B0:07 without it silently skips
     * CALLBACK EvCBs (HwCARD/SwCARD flag handlers at 0x80022930/0x80022980
     * never run → LOAD phase waits never complete). Plan should already
     * refuse; this is the runtime backstop. Boot-skip remains independent. */
    s_call_hle_on  = (call_hle && psx_bios_image.deliver_event_ret != 0) ? 1 : 0;
    /* Clamp to what THIS image can actually do, so the state the banner and
     * `hle_dump` report can never claim a skip that bios_hle_dispatch below is
     * structurally unable to perform. Callers are expected to have gone
     * through psx_bios_hle_plan(); this is the backstop, not the policy. */
    s_boot_skip_on = (boot_skip && psx_bios_image.shell_entry_phys != 0) ? 1 : 0;
    /* Rematch / session_reboot re-enters bring-up without process exit; the
     * shell-skip latch must arm again or peers run the interactive shell and
     * appear hung after netplay lockstep. */
    s_shell_skipped = 0;
    /* Not an option: a property of the image. Retail refuses these calls
     * itself, so only OpenBIOS needs it. */
    s_null_guard_on = psx_bios_image.image_id != NULL &&
                      strcmp(psx_bios_image.image_id, "OPENBIOS") == 0;
    s_heap_on = s_heap_wanted && s_null_guard_on;   /* retail has its own */
    s_heap = 0u;
    g_psx_bios_hle_hook =
        (s_call_hle_on || s_boot_skip_on || s_null_guard_on)
            ? &bios_hle_dispatch : NULL;
}

void psx_bios_hle_set_retail_heap(int on) { s_heap_wanted = on ? 1 : 0; }

int psx_bios_hle_enabled(void)           { return s_call_hle_on; }
int psx_bios_hle_boot_skip_enabled(void) { return s_boot_skip_on; }

const char* psx_bios_hle_backend_name(void)
{
    return s_call_hle_on ? "HLE (LLE fallback)" : "LLE (recompiled BIOS)";
}
