/* DualShock config-mode query replies (0x45/0x46/0x47/0x4C) must match
 * Beetle frontio.c: 0x45 = 01,02,<analog>,02,01,00; 0x46/0x47/0x4C pick
 * their reply tail from the index byte (bytes 3..7). */

#include "sio.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

uint32_t sio_snapshot_bytes(void);
void sio_snapshot_write(uint8_t *p);
int sio_snapshot_read(const uint8_t *p, uint32_t len);

uint32_t i_stat = 0;
uint32_t i_mask = 0;
uint32_t g_debug_current_func_addr = 0;
uint32_t g_debug_last_store_pc = 0;
int psx_get_in_exception(void) { return 0; }
uint8_t psx_read_byte(uint32_t addr) { (void)addr; return 0; }
uint32_t psx_read_word(uint32_t addr) { (void)addr; return 0; }

/* sio.c gates card-transfer deferral on `psx_get_cycle_count() < deadline`, so
 * a constant clock would defer forever. Advance monotonically. */
uint64_t psx_get_cycle_count(void) {
    static uint64_t t;
    return t += 64;
}
uint32_t memory_get_sr(void) { return 0; }
void debug_server_poll(void) {}
void debug_server_log_sio_write(uint32_t a, uint32_t v, uint8_t w) {
    (void)a; (void)v; (void)w;
}
void starvation_ring_record(uint8_t k, uint8_t tx, uint8_t rx, uint16_t c,
                            uint16_t st, uint8_t d, uint8_t ss, uint16_t ms,
                            uint8_t mc, uint16_t sec, uint8_t di, uint32_t f) {
    (void)k; (void)tx; (void)rx; (void)c; (void)st; (void)d; (void)ss;
    (void)ms; (void)mc; (void)sec; (void)di; (void)f;
}
void card_read_summary_record(uint8_t s, uint8_t c, uint16_t sec, uint8_t e,
                              uint8_t chk, uint8_t d0, uint8_t d1, uint32_t f) {
    (void)s; (void)c; (void)sec; (void)e; (void)chk; (void)d0; (void)d1; (void)f;
}
void card_data_writes_arm(uint8_t v, uint16_t s, uint8_t i, uint8_t sl) {
    (void)v; (void)s; (void)i; (void)sl;
}
void event_ring_record_aux(uint16_t k, uint8_t d, uint32_t a) {
    (void)k; (void)d; (void)a;
}
void psx_irq_raise(uint32_t bit, uint32_t detail) {
    (void)detail; i_stat |= 1u << bit;
}
int memcard_is_present(int card) { (void)card; return 0; }
int memcard_read_sector(int card, int sector, uint8_t *buf) {
    (void)card; (void)sector; memset(buf, 0, 128); return -1;
}
int memcard_write_sector(int card, int sector, const uint8_t *buf) {
    (void)card; (void)sector; (void)buf; return -1;
}
void memcard_flush(int card) { (void)card; }

#define SIO_TX_DATA 0x1F801040u
#define SIO_RX_DATA 0x1F801040u
#define SIO_CTRL    0x1F80104Au
#define CTRL_TX_EN      (1u << 0)
#define CTRL_SELECT     (1u << 1)
#define CTRL_ACK        (1u << 4)
#define CTRL_ACK_IRQ_EN (1u << 12)
#define CTRL_SLOT       (1u << 13)

static int failures;

#define EXPECT(label, expected, actual) do {                                  \
    unsigned e_ = (unsigned)(expected), a_ = (unsigned)(actual);              \
    if (e_ != a_) {                                                           \
        fprintf(stderr, "FAIL %s: expected=0x%X actual=0x%X\n",             \
                label, e_, a_);                                               \
        failures++;                                                           \
    }                                                                         \
} while (0)

static uint8_t xchg(int slot, uint8_t tx) {
    const uint16_t ctrl = (uint16_t)(CTRL_TX_EN | CTRL_SELECT |
        CTRL_ACK_IRQ_EN | (slot ? CTRL_SLOT : 0));
    sio_write(SIO_CTRL, ctrl);
    sio_write(SIO_TX_DATA, tx);
    sio_tick(2000);
    const uint8_t rx = (uint8_t)sio_read(SIO_RX_DATA);
    sio_write(SIO_CTRL, ctrl | CTRL_ACK);
    return rx;
}

static void finish_six_data_bytes(int slot, unsigned already_sent) {
    while (already_sent++ < 6) (void)xchg(slot, 0x00);
}

static void enter_config(int slot, uint8_t id) {
    EXPECT("enter.prefix", 0xFF, xchg(slot, 0x01));
    EXPECT("enter.id", id, xchg(slot, 0x43));
    EXPECT("enter.ack", 0x5A, xchg(slot, 0x00));
    (void)xchg(slot, 0x01);
    finish_six_data_bytes(slot, 1);
}

/* Send cmd with index byte; compare the six data replies. */
static void query(const char *label, int slot, uint8_t cmd, uint8_t index,
                  const uint8_t expect[6]) {
    char buf[64];
    EXPECT("query.prefix", 0xFF, xchg(slot, 0x01));
    EXPECT("query.id", 0xF3, xchg(slot, cmd));
    EXPECT("query.ack", 0x5A, xchg(slot, 0x00));
    for (int i = 0; i < 6; i++) {
        const uint8_t rx = xchg(slot, i == 0 ? index : 0x00);
        snprintf(buf, sizeof buf, "%s[%d]", label, i);
        EXPECT(buf, expect[i], rx);
    }
}

int main(void) {
    static const uint8_t r45_dig[6] = { 0x01, 0x02, 0x00, 0x02, 0x01, 0x00 };
    static const uint8_t r45_ana[6] = { 0x01, 0x02, 0x01, 0x02, 0x01, 0x00 };
    static const uint8_t r46_0[6]   = { 0x00, 0x00, 0x01, 0x02, 0x00, 0x0A };
    static const uint8_t r46_1[6]   = { 0x00, 0x00, 0x01, 0x01, 0x01, 0x14 };
    static const uint8_t r47_0[6]   = { 0x00, 0x00, 0x02, 0x00, 0x01, 0x00 };
    static const uint8_t r47_1[6]   = { 0x00, 0x00, 0x00, 0x00, 0x00, 0x00 };
    static const uint8_t r4c_0[6]   = { 0x00, 0x00, 0x00, 0x04, 0x00, 0x00 };
    static const uint8_t r4c_1[6]   = { 0x00, 0x00, 0x00, 0x07, 0x00, 0x00 };

    sio_init();
    sio_connect_pad(0);
    sio_set_pad_config_capable(0, 1);
    enter_config(0, 0x41);              /* digital DualShock */
    query("45.digital", 0, 0x45, 0x00, r45_dig);
    query("46.idx0", 0, 0x46, 0x00, r46_0);
    query("46.idx1", 0, 0x46, 0x01, r46_1);
    query("47.idx0", 0, 0x47, 0x00, r47_0);
    query("47.idx1", 0, 0x47, 0x01, r47_1);
    query("4C.idx0", 0, 0x4C, 0x00, r4c_0);
    query("4C.idx1", 0, 0x4C, 0x01, r4c_1);

    /* 0x44 01 selects analog mode; 0x45 must then report it (index 4). */
    EXPECT("mode.prefix", 0xFF, xchg(0, 0x01));
    EXPECT("mode.id", 0xF3, xchg(0, 0x44));
    EXPECT("mode.ack", 0x5A, xchg(0, 0x00));
    (void)xchg(0, 0x01);
    finish_six_data_bytes(0, 1);
    query("45.analog", 0, 0x45, 0x00, r45_ana);

    if (failures) {
        fprintf(stderr, "DualShock config replies: %d failure(s)\n", failures);
        return 1;
    }
    printf("DualShock config replies: ok\n");
    return 0;
}

/* Standalone device test: not executing a render-only checkpoint. */
int g_psx_render_pass_active;

/* Match the current SIO flush-status query in this no-file fixture. */
int memcard_last_flush_result(int card) { (void)card; return 0; }
