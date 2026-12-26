// SPDX-License-Identifier: BSD-2-Clause-Patent
// Same IRQ policy and protocol helpers used in the OPD2515 kernel.
#include "Opd2515Quiet.h"
#include "Opd2515AwdlProto.h"
#include "Opd2515BtProto.h"
#include "Opd2515WifiDpProto.h"

#include <cassert>
#include <cstdio>
#include <initializer_list>

static void testMask() {
    static_assert(OPD_QUIET_ALL == (OPD_QUIET_WIFI | OPD_QUIET_TOUCH | OPD_QUIET_AUDIO |
        OPD_QUIET_BT | OPD_QUIET_USB | OPD_QUIET_FRPC | OPD_QUIET_GPU | OPD_QUIET_CPU |
        OPD_QUIET_PEN | OPD_QUIET_BTN | OPD_QUIET_DPAUD | OPD_QUIET_WSTICK));
    uint32_t mask = 0;
    for (auto text : {"17FD", "17fd", "000017Fd"}) {
        assert(opd_quiet_parse_mask(text, &mask));
        assert(mask == 0x17fd && !(mask & OPD_QUIET_TOUCH));
    }
    for (auto bad : {"", "17?", "17fd!", "800", "100000002", "-1", " 2"}) {
        assert(!opd_quiet_parse_mask(bad, &mask) && mask == 0x17fd);
    }
    assert(opd_quiet_parse_mask("0", &mask) && !mask);
}

static void testWake() {
    OpdSleepWatch watch{};
    OpdQuietCount counts{};
    assert(opd_sleep_limit(&watch, 3000, 1) == 1000);
    assert(opd_sleep_limit(&watch, 1000, 0) == 10);
    assert(opd_sleep_until(250, 249, 1000) == 0);
    assert(opd_sleep_until(250, 253, 1000) == 3);
    assert(opd_sleep_until(250, UINT64_MAX, 1000) == 1000);
    // Deadlines shorter than the IRQ grace period are not evidence of loss.
    assert(opd_sleep_judge(&watch, 0, 0, 4, 1) == OPD_SLEPT_CLOCK);
    opd_quiet_count(&counts, opd_sleep_judge(&watch, 0, 0, 5, 1));
    assert(counts.timeouts == 1 && counts.lost == 1 && watch.inARow == 1);
    assert(opd_sleep_limit(&watch, 1000, 1) == 10);
    assert(opd_sleep_limit(&watch, 3, 1) == 3);
    opd_quiet_count(&counts, opd_sleep_judge(&watch, 0, 1, 10, 1));
    assert(counts.kicks == 1 && watch.inARow == 1);
    // An IRQ that also moves the wake word is not a second kick.
    opd_quiet_count(&counts, opd_sleep_judge(&watch, 1, 1, 10, 1));
    assert(counts.kicks == 1 && counts.timeouts == 1 && !watch.inARow && watch.lost == 1);
    assert(opd_sleep_limit(&watch, 1000, 1) == 1000);

    OpdStormGuard guard{};
    assert(!opd_storm(&guard, 1, 100, 2));
    assert(!opd_storm(&guard, 102, 100, 2)); // new window
    assert(!opd_storm(&guard, 201, 100, 2));
    assert(opd_storm(&guard, 202, 100, 2) && opd_storm(&guard, 600, 100, 2));

    OpdRateGate rate{};
    assert(!opd_rate_busy(&rate, 10, 9));
    assert(opd_rate_busy(&rate, 20, 19)); // 10 packets in 10 ms
    assert(opd_rate_busy(&rate, 39, 19));
    assert(!opd_rate_busy(&rate, 40, 19));
}

static void testParking() {
    OpdPark park{};
    for (unsigned i = 0; i < 7; ++i) assert(!opd_park_step(&park, 1, 8));
    assert(opd_park_step(&park, 1, 8));
    assert(!opd_park_step(&park, 0, 8) && park.calm == 0);
    OpdTouchIdle touch{};
    assert(opd_touch_step(&touch, 100, 1, 1) == OPD_TOUCH_STAY);
    assert(opd_touch_step(&touch, 3099, 1, 0) == OPD_TOUCH_STAY);
    assert(opd_touch_step(&touch, 3100, 1, 0) == OPD_TOUCH_TO_IDLE);
    touch.chipIdle = 1; // successful controller acknowledgement
    assert(opd_touch_step(&touch, 3450, 1, 0) == OPD_TOUCH_STAY);
    assert(opd_touch_step(&touch, 3451, 1, 1) == OPD_TOUCH_TO_ACTIVE);
    assert(opd_touch_step(&touch, 3452, 0, 0) == OPD_TOUCH_TO_ACTIVE);
    touch.chipIdle = 0;
    assert(opd_touch_step(&touch, 7000, 0, 0) == OPD_TOUCH_STAY);
    assert(opd_touch_step(&touch, 1, 1, 0) == OPD_TOUCH_STAY);
}

static void testRadioDeadlines() {
    // QCA HAL destination SRNG: timer in 8 us ticks, batch in 32-bit words.
    using opd2515_dp::encodeDstRingIrq;
    assert(encodeDstRingIrq(64, 8, 200) == 0x00190200);
    assert(encodeDstRingIrq(8, 4, 4096) == 0x02000020);
    assert(encodeDstRingIrq(4096, 8, 600000) == 0xffff7fff);
    assert(encodeDstRingIrq(0, 8, 0) == 0);
    // AWDL: next AW sequence starts at 1; slot changes at 4, 8, ... (16 TU/AW).
    opd2515_awdl::AwdlEngineState aw{};
    assert(aw.usToNextChanSeqSlot(0) == 49152);
    assert(aw.usToNextChanSeqSlot(49151) == 1);
    assert(aw.usToNextChanSeqSlot(49152) == 65536);
    aw.isMaster = false;
    aw.hasMasterSyncPhase = true;
    aw.masterAwAnchorLocalUs = 120000;
    aw.masterAwAnchorSeq = 65535;
    assert(aw.usToNextChanSeqSlot(119999) == 1);
    assert(aw.usToNextChanSeqSlot(120000) == 65536);
    // Orne: 2 s IBS idle, 400 ms advertising rotation, 32-bit clock rollover.
    OpdBtEngine bt{};
    OpdBtIbs ibs{};
    assert(opd_bt_pump_wait_ms(&bt, &ibs, 100, 1000) == 1000);
    ibs.on = 1;
    ibs.tx = 2;
    ibs.last_tx_ms = UINT32_MAX - 999;
    assert(opd_bt_pump_wait_ms(&bt, &ibs, 990, 1000) == 10);
    assert(opd_bt_pump_wait_ms(&bt, &ibs, 1000, 1000) == 1);
    ibs.on = 0;
    for (unsigned i = 0; i < 2; ++i) bt.madv[i].used = bt.madv[i].enabled = 1;
    assert(opd_bt_pump_wait_ms(&bt, &ibs, 350, 1000) == 50);
    bt.chip_q_count = 1;
    assert(opd_bt_pump_wait_ms(&bt, &ibs, 350, 1000) == 10);
    assert(opd_bt_pump_wait_ms(&bt, &ibs, 350, 3) == 3);
}

// SPMI peripheral bytes and arbiter words are distinct address spaces.
// Register expectations from qpnpint_regs / pmic_arb and UniXNU-piano v0.15.0.
struct Pmic {
    uint8_t regs[256]{};
    uint32_t status = 0;
    bool enabled = false;
    unsigned clears = 0;
    unsigned failClear = 0;
    bool failLevel = false;

    static uint32_t rd(void *ctx, unsigned, uint32_t off) {
        assert(off == 0x104);
        return static_cast<Pmic *>(ctx)->status;
    }
    static void wr(void *ctx, unsigned, uint32_t off, uint32_t v) {
        auto &p = *static_cast<Pmic *>(ctx);
        if (off == 0x100) p.enabled = v == 1;
        else { assert(off == 0x108); p.status &= ~v; }
    }
    static int get(void *ctx, unsigned, uint8_t reg, uint8_t *v) {
        if (reg == 0x10 && static_cast<Pmic *>(ctx)->failLevel) return -3;
        *v = static_cast<Pmic *>(ctx)->regs[reg];
        return 0;
    }
    static int set(void *ctx, unsigned, uint8_t reg, uint8_t v) {
        auto &p = *static_cast<Pmic *>(ctx);
        if (reg == 0x14 && ++p.clears == p.failClear) return -1;
        if (reg == 0x15) assert(p.enabled);
        p.regs[reg] = v;
        return 0;
    }
};

static void testInterrupts() {
    // TLMM: retain wakeup-present and unrelated bits, clear PDC enable.
    assert(opd_tlmm_falling_cfg(0x80c0, 1) == 0x835b);
    assert(opd_tlmm_falling_cfg(0x80c0, 0) == 0x835a);
    const OpdPmicBus bus{Pmic::rd, Pmic::wr, Pmic::get, Pmic::set};
    Pmic p{};
    p.regs[0x10] = 2;
    p.regs[0x11] = 0x83;
    p.failLevel = true;
    assert(opd_pmic_enable(&bus, &p, 0, 3, 1) == -3);
    assert(!p.enabled && !p.regs[0x15] && p.regs[0x11] == 0x83);
    p.failLevel = false;
    assert(opd_pmic_enable(&bus, &p, 0, 3, 1) == 0);
    assert(p.regs[0x11] == 0x80 && p.regs[0x12] == 2 && p.regs[0x13] == 1);
    assert(p.regs[0x15] == 3);
    p.status = 2;
    assert(opd_pmic_take(&bus, &p, 0) == 2 && p.status == 0 && p.clears == 2);
    assert(opd_pmic_rearm(&bus, &p, 0, 3) == 0 && p.clears == 3);
    assert(opd_pmic_enable(&bus, &p, 0, 3, 0) == 0);
    assert(p.regs[0x11] == 0x83 && p.regs[0x12] == 3 && p.regs[0x13] == 3);
    for (unsigned failure : {1u, 2u}) {
        Pmic bad{};
        bad.failClear = failure;
        assert(opd_pmic_enable(&bus, &bad, 0, 3, 0) != 0);
        assert(bad.regs[0x15] == 0); // never enable a source whose latch could not be cleared
    }
}

static void testIrqDrain() {
    OpdIrqGate gate{};
    assert(!opd_irq_enter(&gate) && opd_irq_drained(&gate));
    opd_irq_open(&gate);
    assert(opd_irq_enter(&gate));
    opd_irq_close(&gate); // quiet off while the primary is in flight
    assert(!opd_irq_enter(&gate) && !opd_irq_drained(&gate));
    opd_irq_leave(&gate);
    assert(opd_irq_drained(&gate) && !opd_irq_active(&gate));
    assert(!opd_irq_enter(&gate)); // retained route, polling bring-up
    opd_irq_open(&gate); // re-enable with a fresh register snapshot
    assert(opd_irq_enter(&gate));
    opd_irq_leave(&gate);
    opd_irq_close(&gate);
    assert(opd_irq_drained(&gate));
}

int main() {
    testIrqDrain();
    testMask();
    testWake();
    testParking();
    testRadioDeadlines();
    testInterrupts();
    std::puts("quiet_host_test: ALL PASS");
}
