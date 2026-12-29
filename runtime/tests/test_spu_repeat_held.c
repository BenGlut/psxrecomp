/*
 * The repeat address a program writes while a voice plays stays until the next
 * key-on: a Loop Start flag inside streamed data must not move it.
 *
 * Build/run: ctest -R spu_repeat_held_test
 */

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

#include "../src/spu.c"

/* Dependencies owned by the surrounding runtime are inert in this unit test. */
uint64_t s_frame_count;

uint64_t psx_get_cycle_count(void) { return 0; }

void audio_trace_pcm(int tap, const int16_t *stereo, int frames) {
    (void)tap;
    (void)stereo;
    (void)frames;
}

void audio_trace_event(uint16_t kind, uint32_t a, uint32_t b) {
    (void)kind;
    (void)a;
    (void)b;
}

void psx_irq_raise(uint32_t bit, uint32_t detail) { (void)bit; (void)detail; }

uint32_t crc32_update(uint32_t crc, const uint8_t *data, size_t len) {
    (void)data;
    (void)len;
    return crc;
}

bool spu_shadow_enabled(void) { return false; }
void spu_shadow_reset(void) {}
void spu_shadow_process(int16_t *canon, int frames) {
    (void)canon;
    (void)frames;
}

static int failures;

#define CHECK(condition, message)                                               \
    do {                                                                        \
        if (!(condition)) {                                                     \
            fprintf(stderr, "FAIL: %s\n", message);                            \
            failures++;                                                         \
        } else {                                                                \
            printf("ok:   %s\n", message);                                     \
        }                                                                       \
    } while (0)

static void block(uint32_t addr, uint8_t flags) {
    spu_ram[addr] = 0x00; spu_ram[addr + 1u] = flags; memset(spu_ram + addr + 2u, 0x11, 14u);
}

static void run_blocks(int n) {
    for (int i = 0; i < n * SPU_BLOCK_SAMPLES; i++) (void)voice_next_sample(0, 0);
}

static void start(void) {
    spu_init();
    for (uint32_t a = 0x1000u; a < 0x1100u; a += 16u) block(a, 0x00u);
    block(0x1040u, 0x06u);                      /* Loop Start in the middle of the data */
    spu_write(0x1F801C04u, 0x1000u);            /* pitch 1.0 */
    spu_write(0x1F801C06u, 0x1000u >> 3);       /* start */
    spu_write(0x1F801C0Eu, 0x1000u >> 3);       /* repeat, before key-on */
    key_on(1u);
}

int main(void) {
    start(); run_blocks(8);
    CHECK(voices[0].repeat_addr == 0x1040u, "a Loop Start block sets the repeat address");

    start(); run_blocks(2); spu_write(0x1F801C0Eu, 0x1000u >> 3); run_blocks(6);
    CHECK(voices[0].repeat_addr == 0x1000u, "a repeat address written while playing stays");

    static uint8_t snap[1 << 20];
    uint32_t n = spu_snapshot_bytes();
    spu_snapshot_write(snap);
    voices[0].repeat_held = 0; voices[0].active = 0;
    CHECK(spu_snapshot_read(snap, n) && voices[0].active == 1 && voices[0].repeat_held == 1,
          "a save state carries it");

    key_on(1u); run_blocks(8);
    CHECK(voices[0].repeat_addr == 0x1040u, "a key-on ends it");

    start(); spu_write(0x1F801C0Eu, 0x1000u >> 3); block(0x1000u, 0x04u); run_blocks(1);
    CHECK(voices[0].repeat_addr == 0x1000u && !voices[0].repeat_held,
          "the first block's Loop Start wins over a write made just after key-on");

    printf(failures ? "FAILED (%d)\n" : "ALL PASS\n", failures);
    return failures ? 1 : 0;
}
