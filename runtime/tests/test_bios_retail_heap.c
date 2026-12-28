/* [runtime] bios_heap = "retail": the retail kernel's heap stands in for
 * OpenBIOS's, whose bigger block headers overflow a game that fills its RAM with
 * small blocks. Drives the real g_psx_bios_hle_hook pointer. */
#include "bios_hle.h"
#include "cpu_state.h"
#include "psx_bios_image.h"

#include <stdio.h>
#include <string.h>

PsxBiosImageInfo psx_bios_image;
uint32_t g_psx_ram_size = 0x200000u;
static int s_started = 1;
int fntrace_is_game_started(void) { return s_started; }
int psx_get_in_exception(void) { return 0; }
int g_exec_phase;
void psx_cpu_charge(uint32_t cycles) { (void)cycles; }
uint64_t psx_get_cycle_count(void) { return 0; }
void psx_dispatch_call(CPUState* cpu, uint32_t addr, uint32_t stop) {
    (void)cpu; (void)addr; (void)stop;
}

static uint8_t ram[0x200000];
static uint32_t s_table_entry = 0x2580u;      /* the kernel's routine */
static uint32_t at(uint32_t addr) { return addr & 0x1FFFFFu; }
static uint8_t read_byte(uint32_t a) { return ram[at(a)]; }
static void write_byte(uint32_t a, uint8_t v) { ram[at(a)] = v; }
static uint32_t read_word(uint32_t a)
{
    uint32_t v;
    if (a >= 0xA0000200u && a < 0xA0000500u) return s_table_entry;
    memcpy(&v, &ram[at(a)], 4);
    return v;
}
static void write_word(uint32_t a, uint32_t v) { memcpy(&ram[at(a)], &v, 4); }

static int failures;
static void expect(int cond, const char* what)
{
    if (!cond) { printf("FAIL: %s\n", what); failures++; }
}

static int call(uint32_t fn, uint32_t a0, uint32_t a1, uint32_t* v0)
{
    CPUState cpu;
    memset(&cpu, 0, sizeof cpu);
    cpu.read_word = read_word;
    cpu.write_word = write_word;
    cpu.read_byte = read_byte;
    cpu.write_byte = write_byte;
    cpu.gpr[4] = a0; cpu.gpr[5] = a1; cpu.gpr[9] = fn;
    int handled = g_psx_bios_hle_hook ? g_psx_bios_hle_hook(&cpu, 0xA0u) : 0;
    if (v0) *v0 = cpu.gpr[2];
    return handled;
}

#define BASE 0x80100000u

int main(void)
{
    uint32_t a = 0, b = 0, c = 0, d = 0;
    psx_bios_image.image_id = "OPENBIOS";
    psx_bios_hle_set_retail_heap(0);
    psx_bios_hle_configure(0, 0);
    expect(!call(0x33u, 16u, 0u, NULL), "not asked for: the image's own heap");

    psx_bios_hle_set_retail_heap(1);
    psx_bios_hle_configure(0, 0);
    s_started = 0;
    expect(!call(0x39u, BASE, 0x1000u, NULL), "the kernel's own boot is left alone");
    s_started = 1;

    expect(call(0x39u, BASE, 0x1000u, NULL), "InitHeap");
    expect(call(0x33u, 16u, 0u, &a) && a >= BASE, "first block");
    expect(call(0x33u, 6u, 0u, &b) && b == a + 16u + 4u, "one header word per block");
    expect(call(0x33u, 16u, 0u, &c) && c == b + 8u + 4u, "sizes round up to a word");
    expect(call(0x34u, a, 0u, NULL) && call(0x34u, b, 0u, NULL), "free");
    expect(call(0x33u, 28u, 0u, &d) && d == a, "free neighbours are joined");
    expect(call(0x33u, 0x2000u, 0u, &d) && d == 0u, "too big gives NULL");

    write_word(c, 0x12345678u);
    expect(call(0x38u, c, 64u, &d) && d && read_word(d) == 0x12345678u, "realloc keeps the bytes");
    write_word(d, 0xFFFFFFFFu);
    call(0x34u, d, 0u, NULL);
    expect(call(0x37u, 4u, 4u, &d) && d && read_word(d) == 0u, "calloc clears");

    s_table_entry = 0x80012345u;
    expect(!call(0x33u, 16u, 0u, NULL), "a routine the guest installed is left alone");
    s_table_entry = 0x2580u;

    psx_bios_image.image_id = "SCPH-1001";
    psx_bios_hle_configure(0, 0);
    expect(!call(0x33u, 16u, 0u, NULL), "no stand-in on a retail image");

    if (failures) { printf("%d failure(s)\n", failures); return 1; }
    printf("bios retail heap: all checks passed\n");
    return 0;
}
