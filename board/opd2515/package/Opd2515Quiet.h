/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Copyright (c) 2026 yzddMr6 and contributors. All rights reserved. */
/*
 * OPPO Pad Mini (OPD2515): waiting without polling, so that the CPU clusters can reach their deep idle states.
 *
 * Every subsystem that used to poll has one switch in opd2515_quiet_mask (XNU osfmk/arm64/cpu.c, `pm quiet` on the serial
 * console). With its bit clear a driver polls exactly as before. With the bit set it sleeps until its interrupt, a request from
 * another thread, or a deadline of its own, and looks by itself once a second, so that a lost wake-up costs a second at most.
 *
 * The first half is plain C without kernel calls, shared by the drivers and tests/quiet_host_test.cpp. The second half (KERNEL)
 * is the wake-up word and the two interrupt sources that several drivers use.
 *
 * Provenance: the lost-interrupt watch, the storm guard, and the order of the PMIC steps (prove the line with a level trigger, clear
 * the arbiter in the handler and the latch in the thread) follow UniXNU for the OnePlus Pad 2 Pro v0.15.0
 * (https://github.com/yzddmr6/onepluspad-2pro-macos: WifiIrq.h, Sm8750Irq.h, Sm8750PmicIrq.h; BSD-2-Clause-Patent).
 */
#pragma once
#include <stdint.h>

/* ---- Switches: bits of opd2515_quiet_mask. The kernel has its own copies of OPD_QUIET_USB and OPD_QUIET_WSTICK. ---- */
enum {
    OPD_QUIET_WIFI   = 1u << 0,  /* rings' MSI instead of a 1..8 ms poll */
    OPD_QUIET_TOUCH  = 1u << 1,  /* controller's idle scan and its interrupt while nothing touches the panel */
    OPD_QUIET_AUDIO  = 1u << 2,  /* no silence to the ADSP while no one plays */
    OPD_QUIET_BT     = 1u << 3,  /* UART receive interrupt */
    OPD_QUIET_USB    = 1u << 4,  /* DWC3 event interrupt: serial console and en1 */
    OPD_QUIET_FRPC   = 1u << 5,  /* FastRPC replies wake their waiter */
    OPD_QUIET_GPU    = 1u << 6,  /* frequency thread parked while the GPU is idle */
    OPD_QUIET_CPU    = 1u << 7,  /* governor parked while both clusters are at the bottom */
    OPD_QUIET_PEN    = 1u << 8,  /* pen charger interrupt */
    OPD_QUIET_BTN    = 1u << 9,  /* power and volume keys: PMIC interrupt */
    OPD_QUIET_DPAUD  = 1u << 10, /* DisplayPort audio hotplug */
    OPD_QUIET_WSTICK = 1u << 12, /* WindowServer's display timers on a static screen (osfmk/kern/mk_timer.c) */
};
#define OPD_QUIET_ALL 0x17ffu
#define OPD_QUIET_SUBSYSTEMS 13u

/* Parse the entire argument or leave the active mask alone. In particular,
 * truncating 0x17FD at 'F' would turn on the touch experiment. */
static inline int opd_quiet_parse_mask(const char *hex, uint32_t *out) {
    uint32_t mask = 0u;
    if (!*hex) return 0;
    for (; *hex; ++hex) {
        const char c = *hex;
        uint32_t d;
        if (c >= '0' && c <= '9') d = (uint32_t)(c - '0');
        else if (c >= 'a' && c <= 'f') d = (uint32_t)(c - 'a') + 10u;
        else if (c >= 'A' && c <= 'F') d = (uint32_t)(c - 'A') + 10u;
        else return 0;
        if (mask > (OPD_QUIET_ALL >> 4)) return 0;
        mask = (mask << 4) | d;
    }
    if (mask & ~OPD_QUIET_ALL) return 0;
    *out = mask;
    return 1;
}

/* What the loops did, one entry per bit, for `pm quiet`. */
typedef struct {
    uint64_t loops;    /* passes of the loop */
    uint64_t irqs;     /* interrupts taken */
    uint64_t kicks;    /* sleeps ended by another thread */
    uint64_t timeouts; /* sleeps that ended by the clock */
    uint64_t lost;     /* of these, with work nobody had announced */
    uint32_t armed;    /* 1: the interrupt path is in use, 0: polling, 2: given up (storm or no interrupt) */
} OpdQuietCount;

/* ---- Lost interrupts ---- */
#define OPD_SLEEP_MAX_MS    1000u /* the longest sleep of any converted loop */
#define OPD_SLEEP_LOST_MS   10u   /* the longest one after an interrupt was lost, until one comes again */
#define OPD_SLEEP_JUDGED_MS 5u    /* a shorter sleep says nothing about a lost interrupt */

typedef struct {
    uint32_t lost;       /* since boot */
    uint32_t inARow;     /* since the last interrupt that came */
    uint64_t interrupts; /* the count when the last sleep ended */
} OpdSleepWatch;

typedef enum { OPD_SLEPT_IRQ, OPD_SLEPT_KICK, OPD_SLEPT_CLOCK, OPD_SLEPT_LOST } OpdSlept;

/* How long to sleep when the loop's own deadlines allow `ms`. live: the interrupt is attached and on. */
static inline uint32_t opd_sleep_limit(const OpdSleepWatch *w, uint32_t ms, int live) {
    const uint32_t longest = (!live || w->inARow != 0u) ? OPD_SLEEP_LOST_MS : OPD_SLEEP_MAX_MS;
    return ms < longest ? ms : longest;
}

/* What ended a sleep of `ms`. pending: there was work although nothing had said so. */
static inline OpdSlept opd_sleep_judge(OpdSleepWatch *w, uint64_t interrupts, int kicked, uint32_t ms, int pending) {
    const int interrupted = interrupts != w->interrupts;
    w->interrupts = interrupts;
    if (interrupted) {
        w->inARow = 0u;
        return OPD_SLEPT_IRQ;
    }
    if (kicked) return OPD_SLEPT_KICK;
    if (ms < OPD_SLEEP_JUDGED_MS || !pending) return OPD_SLEPT_CLOCK;
    w->lost++;
    w->inARow++;
    return OPD_SLEPT_LOST;
}

static inline void opd_quiet_count(OpdQuietCount *c, OpdSlept why) {
    if (why == OPD_SLEPT_KICK) c->kicks++;
    else if (why != OPD_SLEPT_IRQ) c->timeouts++;
    if (why == OPD_SLEPT_LOST) c->lost++;
}

/* The earliest of a loop's deadlines (ms of one clock) as a sleep from now: 0 when one has passed. */
static inline uint32_t opd_sleep_until(uint64_t now, uint64_t due, uint32_t ms) {
    if (due <= now) return 0u;
    return (due - now) < (uint64_t)ms ? (uint32_t)(due - now) : ms;
}

/* ---- Interrupt storms: a level line that nobody clears ---- */
typedef struct {
    uint64_t start;
    uint32_t count;
    uint32_t tripped;
} OpdStormGuard;

/* An interrupt that found nothing to do. 1: more than `limit` of them within `window` ticks; the caller masks the line. */
static inline int opd_storm(OpdStormGuard *g, uint64_t now, uint64_t window, uint32_t limit) {
    if (g->tripped) return 1;
    if (g->count == 0u || now - g->start > window) {
        g->start = now;
        g->count = 0u;
    }
    if (++g->count > limit) g->tripped = 1u;
    return g->tripped != 0u;
}

/* ---- Heavy traffic is polled once a millisecond, as before: a wake-up per interrupt would cost more ---- */
typedef struct {
    uint64_t markMs, packets, busyUntilMs;
} OpdRateGate;

/* 1 while about 1000 packets a second or more go by. */
static inline int opd_rate_busy(OpdRateGate *g, uint64_t nowMs, uint64_t packets) {
    const uint64_t dt = nowMs - g->markMs;
    if (dt >= 10u) {
        if (packets - g->packets >= dt) g->busyUntilMs = nowMs + 20u;
        g->markMs = nowMs;
        g->packets = packets;
    }
    return nowMs < g->busyUntilMs;
}

/* ArmCpu retains an attached handler until shutdown. Close admission before
 * restoring polling registers; an IRQ already past the gate must leave first. */
typedef struct { uint32_t active, users; } OpdIrqGate;
static inline int opd_irq_active(const OpdIrqGate *g) { return __atomic_load_n(&g->active, __ATOMIC_SEQ_CST) != 0; }
static inline void opd_irq_open(OpdIrqGate *g) { __atomic_store_n(&g->active, 1u, __ATOMIC_SEQ_CST); }
static inline void opd_irq_close(OpdIrqGate *g) { __atomic_store_n(&g->active, 0u, __ATOMIC_SEQ_CST); }
static inline int opd_irq_drained(const OpdIrqGate *g) { return !__atomic_load_n(&g->users, __ATOMIC_SEQ_CST); }
static inline void opd_irq_leave(OpdIrqGate *g) { __atomic_fetch_sub(&g->users, 1u, __ATOMIC_SEQ_CST); }
static inline int opd_irq_enter(OpdIrqGate *g) {
    __atomic_fetch_add(&g->users, 1u, __ATOMIC_SEQ_CST);
    if (opd_irq_active(g)) return 1;
    opd_irq_leave(g);
    return 0;
}

/* ---- Parking a periodic control loop ---- */
typedef struct {
    uint32_t calm;   /* ticks in a row with nothing to control */
    uint32_t parked;
} OpdPark;

/* After each tick. calm: this tick found nothing to control. 1: park (or stay parked). */
static inline int opd_park_step(OpdPark *p, int calm, uint32_t need) {
    if (!calm) {
        p->calm = 0u;
        p->parked = 0u;
        return 0;
    }
    if (p->calm < need) p->calm++;
    p->parked = p->calm >= need;
    return p->parked != 0u;
}

/* ---- Touch controller: idle scan while nothing touches the panel ---- */
#define OPD_TOUCH_IDLE_AFTER_MS 3000u
typedef enum { OPD_TOUCH_STAY, OPD_TOUCH_TO_IDLE, OPD_TOUCH_TO_ACTIVE } OpdTouchMove;
typedef struct {
    uint64_t usedMs;   /* last contact, pen frame, command or gesture tick */
    uint32_t chipIdle; /* the controller was told to scan slowly */
} OpdTouchIdle;

/* After each frame and each command. used: a contact, or a signal that may become one. */
static inline OpdTouchMove opd_touch_step(OpdTouchIdle *t, uint64_t nowMs, int allowed, int used) {
    if (used || t->usedMs == 0u || nowMs < t->usedMs) t->usedMs = nowMs;
    if (t->chipIdle) return (used || !allowed) ? OPD_TOUCH_TO_ACTIVE : OPD_TOUCH_STAY;
    return (allowed && nowMs - t->usedMs >= OPD_TOUCH_IDLE_AFTER_MS) ? OPD_TOUCH_TO_IDLE : OPD_TOUCH_STAY;
}

/* ---- TLMM pin interrupts (pinctrl@f100000, 0x1000 per pin) through the summary line, SPI 208 ---- */
#define OPD_TLMM_SUMMARY_INTID  240u
#define OPD_TLMM_INTR_CFG       0x08u
#define OPD_TLMM_INTR_STATUS    0x0cu
#define OPD_TLMM_CFG_ENABLE     (1u << 0)
#define OPD_TLMM_CFG_POLARITY   (1u << 1)
#define OPD_TLMM_CFG_DETECT(x)  ((x) << 2) /* 1 rising, 2 falling, 3 both */
#define OPD_TLMM_CFG_RAW_STATUS (1u << 4)
#define OPD_TLMM_CFG_WAKEUP_EN  (1u << 7)
#define OPD_TLMM_CFG_TARGET(x)  ((x) << 8)

/* INTR_CFG for a falling edge to the apps processor. The edge is latched in INTR_STATUS whether enabled or not. */
static inline uint32_t opd_tlmm_falling_cfg(uint32_t found, int enable) {
    const uint32_t owned = OPD_TLMM_CFG_ENABLE | OPD_TLMM_CFG_POLARITY | OPD_TLMM_CFG_DETECT(3u) | OPD_TLMM_CFG_RAW_STATUS |
                           OPD_TLMM_CFG_WAKEUP_EN | OPD_TLMM_CFG_TARGET(7u);
    return (found & ~owned) | (enable ? OPD_TLMM_CFG_ENABLE : 0u) | OPD_TLMM_CFG_POLARITY | OPD_TLMM_CFG_DETECT(2u) |
           OPD_TLMM_CFG_RAW_STATUS | OPD_TLMM_CFG_TARGET(3u);
}

/* ---- PMIC interrupts through the SPMI arbiter v8 (PDC pin 1, SPI 746) ---- */
#define OPD_PMIC_INTID          778u
#define OPD_PMIC_CHANNEL_PA     0x0c900000ull /* + 0x200 per APID */
#define OPD_PMIC_CHANNEL_STRIDE 0x200u
#define OPD_PMIC_ACC_ENABLE     0x100u
#define OPD_PMIC_IRQ_STATUS     0x104u
#define OPD_PMIC_IRQ_CLEAR      0x108u
#define OPD_PMIC_REG_RT_STS     0x10u
#define OPD_PMIC_REG_SET_TYPE   0x11u /* 1: edge */
#define OPD_PMIC_REG_POL_HIGH   0x12u
#define OPD_PMIC_REG_POL_LOW    0x13u
#define OPD_PMIC_REG_LATCH_CLR  0x14u
#define OPD_PMIC_REG_EN_SET     0x15u
#define OPD_PMIC_REG_EN_CLR     0x16u
#define OPD_PDC_PA              0x0b220000ull
#define OPD_PDC_PIN_CFG(pin)    (0x110u + 4u * (pin))
#define OPD_PDC_PIN_PMIC        1u
#define OPD_PDC_CFG_LEVEL_HIGH  4u
#define OPD_PDC_CFG_ENABLE      (1u << 3)
#define OPD_PDC_SPI_LEVEL_PA    0x179600f0ull /* one bit per SPI: 1 level */
#define OPD_PDC_SPI_LEVEL_BYTES 0xf8u

typedef struct {
    uint8_t edge, high, low; /* SET_TYPE, POLARITY_HIGH, POLARITY_LOW */
} OpdPmicTrigger;

static inline OpdPmicTrigger opd_pmic_both_edges(OpdPmicTrigger found, uint8_t bits) {
    const OpdPmicTrigger t = { (uint8_t)(found.edge | bits), (uint8_t)(found.high | bits), (uint8_t)(found.low | bits) };
    return t;
}

/* The level the pins have now: the peripheral triggers as soon as it is enabled, which proves the whole path. */
static inline OpdPmicTrigger opd_pmic_level_now(OpdPmicTrigger found, uint8_t bits, uint8_t level) {
    const OpdPmicTrigger t = { (uint8_t)(found.edge & ~bits), (uint8_t)((found.high & ~bits) | (level & bits)),
                               (uint8_t)((found.low & ~bits) | (~level & bits)) };
    return t;
}

/*
 * The bus the PMIC steps run on. i: the peripheral, by its place in the owner's list. rd/wr: the arbiter's channel registers, any
 * context. get/set: one peripheral register over SPMI, thread context; 0 on success.
 */
typedef struct {
    uint32_t (*rd)(void *ctx, unsigned i, uint32_t off);
    void (*wr)(void *ctx, unsigned i, uint32_t off, uint32_t v);
    int (*get)(void *ctx, unsigned i, uint8_t reg, uint8_t *v);
    int (*set)(void *ctx, unsigned i, uint8_t reg, uint8_t v);
} OpdPmicBus;

static inline int opd_pmic_disable(const OpdPmicBus *b, void *ctx, unsigned i, uint8_t bits) {
    int rc = b->set(ctx, i, OPD_PMIC_REG_EN_CLR, bits);
    rc |= b->set(ctx, i, OPD_PMIC_REG_LATCH_CLR, bits);
    b->wr(ctx, i, OPD_PMIC_IRQ_CLEAR, bits);
    return rc;
}

/* prove: trigger on the present level; otherwise on both edges. */
static inline int opd_pmic_enable(const OpdPmicBus *b, void *ctx, unsigned i, uint8_t bits, int prove) {
    uint8_t level = 0u;
    if (prove) {
        const int rc = b->get(ctx, i, OPD_PMIC_REG_RT_STS, &level);
        if (rc) return rc;
    }
    OpdPmicTrigger f = { 0u, 0u, 0u };
    int rc = opd_pmic_disable(b, ctx, i, bits);
    rc |= b->get(ctx, i, OPD_PMIC_REG_SET_TYPE, &f.edge);
    rc |= b->get(ctx, i, OPD_PMIC_REG_POL_HIGH, &f.high);
    rc |= b->get(ctx, i, OPD_PMIC_REG_POL_LOW, &f.low);
    if (rc) return rc;
    const OpdPmicTrigger t = prove ? opd_pmic_level_now(f, bits, level) : opd_pmic_both_edges(f, bits);
    rc |= b->set(ctx, i, OPD_PMIC_REG_SET_TYPE, t.edge);
    rc |= b->set(ctx, i, OPD_PMIC_REG_POL_HIGH, t.high);
    rc |= b->set(ctx, i, OPD_PMIC_REG_POL_LOW, t.low);
    if (rc) return rc;
    b->wr(ctx, i, OPD_PMIC_ACC_ENABLE, 1u);
    rc = b->set(ctx, i, OPD_PMIC_REG_LATCH_CLR, bits);
    if (rc) return rc;
    return b->set(ctx, i, OPD_PMIC_REG_EN_SET, bits);
}

/* The handler's part: what the peripheral triggered; releases the arbiter's line. */
static inline uint32_t opd_pmic_take(const OpdPmicBus *b, void *ctx, unsigned i) {
    const uint32_t status = b->rd(ctx, i, OPD_PMIC_IRQ_STATUS);
    if (status) b->wr(ctx, i, OPD_PMIC_IRQ_CLEAR, status);
    return status;
}

/* The thread's part, before it reads the level: a change after that read is a new interrupt. */
static inline int opd_pmic_rearm(const OpdPmicBus *b, void *ctx, unsigned i, uint8_t bits) {
    return b->set(ctx, i, OPD_PMIC_REG_LATCH_CLR, bits);
}

/* ------------------------------------------------------------------------------------------------------------- kernel */
#ifdef KERNEL
#include <kern/clock.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <mach/mach_time.h>

#ifdef __cplusplus
extern "C" {
#endif
extern volatile uint32_t opd2515_quiet_mask;
extern OpdQuietCount opd2515_quiet_count[OPD_QUIET_SUBSYSTEMS]; /* Opd2515ThermalPower.cpp */
extern volatile uint32_t opd2515_tlmm_dead;                     /* the summary line was masked: nobody cleared it */
/* Called when a bit of the mask changes, so that threads asleep in one mode notice the other. */
void opd2515_wifi_kick(void);
void opd2515_touch_kick(void);
void opd2515_audio_pump_kick(void);
void opd2515_bt_kick(void);
void opd2515_frpc_kick(void);
void opd2515_gpu_kick(void);
void opd2515_gov_unpark(void);
void opd2515_penchg_kick(void);
void opd2515_buttons_kick(void);
void opd2515_dpaud_kick(void);
#ifdef __cplusplus
}
#endif

static inline int opd_quiet(uint32_t bit) { return (__atomic_load_n(&opd2515_quiet_mask, __ATOMIC_ACQUIRE) & bit) != 0u; }

static inline uint64_t opd_quiet_ms(void) {
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / 1000000ull;
}

/*
 * A wake-up word. Whoever leaves work for the owner moves the generation and wakes it, from any context, also primary interrupt
 * context. The owner reads the generation before it looks for work and sleeps only while it has not moved.
 */
typedef struct {
    uint32_t gen;
} OpdWake;

static inline uint32_t opd_wake_gen(const OpdWake *w) { return __atomic_load_n(&w->gen, __ATOMIC_SEQ_CST); }

static inline void opd_wake_kick(OpdWake *w) {
    (void)__atomic_add_fetch(&w->gen, 1u, __ATOMIC_SEQ_CST);
    (void)thread_wakeup((event_t)&w->gen);
}

/* 1: the generation is not `seen` any more. 0: the time is up. Sleeps of 20 ms and more may be coalesced by 1/8. */
static inline int opd_wake_wait(OpdWake *w, uint32_t seen, uint32_t ms) {
    if (opd_wake_gen(w) != seen) return 1;
    if (ms == 0u) ms = 1u;
    if (ms >= 20u) {
        (void)assert_wait_timeout_with_leeway((event_t)&w->gen, THREAD_UNINT, TIMEOUT_URGENCY_SYS_NORMAL | TIMEOUT_URGENCY_LEEWAY,
                                              ms, ms / 8u, NSEC_PER_MSEC);
    } else {
        (void)assert_wait_timeout((event_t)&w->gen, THREAD_UNINT, ms, NSEC_PER_MSEC);
    }
    if (opd_wake_gen(w) != seen) {
        (void)clear_wait(current_thread(), THREAD_AWAKENED);
        return 1;
    }
    (void)thread_block(THREAD_CONTINUE_NULL);
    return opd_wake_gen(w) != seen;
}

#ifdef __cplusplus
/* ArmCpu.cpp. IOReturn, but some of the callers do not have that type. */
extern "C" int armcpu_spi_share(uint32_t intid, void (*handler)(void *), void *context);
extern "C" int armcpu_spi_mask(uint32_t intid, bool masked);

/* One plain load or store: Gunyah cannot emulate anything else on a device page. */
__attribute__((noinline)) static uint32_t opd_mmio_rd(volatile uint8_t *base, uint32_t off) {
    uint32_t v = 0;
    volatile uint8_t *a = base + off;
    __asm__ volatile("ldr %w0, [%1]\n\tdsb ld" : "=r"(v) : "r"(a) : "memory");
    return v;
}
__attribute__((noinline)) static void opd_mmio_wr(volatile uint8_t *base, uint32_t off, uint32_t v) {
    volatile uint8_t *a = base + off;
    __asm__ volatile("dsb st\n\tstr %w0, [%1]\n\tdsb sy" : : "r"(v), "r"(a) : "memory");
}

/*
 * One pin's falling edge. The summary line is shared: each pin's handler looks at its own pin. The edge stays latched until the
 * owner clears it, so one that comes while the pin is masked fires as it is armed.
 */
struct OpdTlmmPin {
    volatile uint8_t *page; /* the pin's registers, CTL at +0 */
    uint32_t armedCfg, maskedCfg, savedCfg;
    OpdIrqGate gate;
    OpdWake *wake;
    OpdQuietCount *count;
    OpdStormGuard storm;
    uint64_t stormTicks;
    bool attached, tried;

    static void irq(void *ctx) {
        OpdTlmmPin *p = static_cast<OpdTlmmPin *>(ctx);
        if (!opd_irq_enter(&p->gate)) return;
        if (!(opd_mmio_rd(p->page, OPD_TLMM_INTR_CFG) & OPD_TLMM_CFG_ENABLE) || !latched(p->page)) {
            if (opd_storm(&p->storm, mach_absolute_time(), p->stormTicks, 2000u)) {
                (void)armcpu_spi_mask(OPD_TLMM_SUMMARY_INTID, true);
                opd2515_tlmm_dead = 1u;
                p->count->armed = 2u;
            }
        } else {
            opd_mmio_wr(p->page, OPD_TLMM_INTR_CFG, p->maskedCfg);
            p->count->irqs++;
            opd_wake_kick(p->wake);
        }
        opd_irq_leave(&p->gate);
    }
    static bool latched(volatile uint8_t *page) { return (opd_mmio_rd(page, OPD_TLMM_INTR_STATUS) & 1u) != 0u; }

    /* Once: a line that cannot be had now will not be had later either. */
    bool open(volatile uint8_t *va, OpdWake *w, OpdQuietCount *c, bool keepLatch = false) {
        if (opd_irq_active(&gate)) return live();
        if ((tried && !attached) || opd2515_tlmm_dead) return false;
        savedCfg = opd_mmio_rd(va, OPD_TLMM_INTR_CFG);
        page = va;
        wake = w;
        count = c;
        maskedCfg = opd_tlmm_falling_cfg(savedCfg, 0);
        armedCfg = opd_tlmm_falling_cfg(savedCfg, 1);
        nanoseconds_to_absolutetime(100000000ull, &stormTicks); /* 2000 stray interrupts in 100 ms */
        opd_mmio_wr(page, OPD_TLMM_INTR_CFG, maskedCfg);
        if (!tried) {
            tried = true;
            attached = armcpu_spi_share(OPD_TLMM_SUMMARY_INTID, irq, this) == 0;
        }
        if (!attached) {
            opd_mmio_wr(page, OPD_TLMM_INTR_CFG, savedCfg);
            return false;
        }
        if (!keepLatch) clear();
        storm = {};
        count->armed = 1u;
        opd_irq_open(&gate);
        return true;
    }
    void close() {
        if (!opd_irq_active(&gate)) return;
        opd_irq_close(&gate);
        mask(); // never mask the shared summary line to retire one pin
        while (!opd_irq_drained(&gate)) delay_for_interval(1, NSEC_PER_MSEC);
        opd_mmio_wr(page, OPD_TLMM_INTR_CFG, savedCfg);
        count->armed = 0u;
    }
    bool live() const { return opd_irq_active(&gate) && opd2515_tlmm_dead == 0u; }
    void clear() { opd_mmio_wr(page, OPD_TLMM_INTR_STATUS, 0u); }
    void arm() { opd_mmio_wr(page, OPD_TLMM_INTR_CFG, armedCfg); }
    void mask() { opd_mmio_wr(page, OPD_TLMM_INTR_CFG, maskedCfg); }
};
#endif /* __cplusplus */
#endif /* KERNEL */
