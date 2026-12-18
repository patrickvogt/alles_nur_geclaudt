/*
 * bench_n64.c - freestanding benchmark driver for the VR4300 simulator.
 * It is linked with the ROM build's own build/gb.o, so the simulated machine
 * code is exactly the code the N64 ROM runs, at the same cache positions:
 * gb.o aligns itself to the cache sizes, g is placed like in main.c
 * (GB_PLACED), and gb_run_frame runs on a stack at the same cache position
 * as in the ROM (ROM_STACK below).
 *
 * modes: 1 cpu  2 full  3 render(worst, DMG)  4 renderbg  5 rendercgb(worst)  6 apu  7 present
 *        8 render only (the ROM's screen after 60 frames)  9 full, frames skipped
 *        10 like 2, half pictures (every other line, alternating, the rest copied)
 *        11 like 2, drawn by the RDP (only the commands are made, nothing runs them)
 *        12 like 11, half pictures (the RDP copies the other lines)
 *        13 14 15 the scenes of 3 4 5 as whole frames drawn by the RDP, GB CPU halted
 *        23 24 25 the same with the frames skipped (13 - 23 = cost of the drawing)
 * mode + 200: mono sound
 * 2 - 9 - 8 = what drawing costs besides the drawing itself (PPU events)
 */
#include <stddef.h>
#include <stdint.h>

void *memcpy(void *d, const void *s, size_t n);
void *memset(void *d, int c, size_t n);
int memcmp(const void *a, const void *b, size_t n);

#include "../src/gb.h"
#ifndef ANG_AUDIO_RATE
#define ANG_AUDIO_RATE 32000   /* as the ROM (src/main.c) */
#endif

struct params {
    uint32_t magic, mode, frames, romsize, rom_addr, out0, out1, out2;
    uint32_t pad[8];
};
__attribute__((section(".params"), used)) volatile struct params params = { 0x47424E43 };

/* memset/memcpy: newlib's own (linked from libc.a), as in the ROM */
int memcmp(const void *a, const void *b, size_t n) {
    const uint8_t *x = a, *y = b;
    for (; n; n--, x++, y++) if (*x != *y) return *x - *y;
    return 0;
}

static GB_PLACED(g_slot);
#define g (g_slot.g)

/* Stack pointer at the call of gb_run_frame in the ROM: libdragon's IPL3
 * starts main with sp = end of RDRAM - 0x10, and main (run_game is inlined)
 * has a 640 byte frame. Only the position modulo 8 KiB (D-cache) matters.
 * Update this when the frame of main changes (see build/rom_dis.txt). */
#define ROM_STACK (0x80800000u - 0x10 - 640)
void run_on_stack(void (*fn)(gb_t *), gb_t *arg, uint32_t sp);
__asm__(
    ".text\n"
    ".set noreorder\n"
    ".globl run_on_stack\n"
    "run_on_stack:\n"
    "  move $t0, $sp\n"
    "  addiu $a2, $a2, -16\n"
    "  sd $ra, 8($a2)\n"
    "  sd $t0, 0($a2)\n"
    "  move $sp, $a2\n"
    "  move $t9, $a0\n"
    "  jalr $t9\n"
    "  move $a0, $a1\n"
    "  ld $ra, 8($sp)\n"
    "  ld $t0, 0($sp)\n"
    "  jr $ra\n"
    "  move $sp, $t0\n"
    ".set reorder\n");
static uint16_t fb[GB_W * GB_H] __attribute__((aligned(16)));
static uint16_t vifb[GB_W * GB_H] __attribute__((aligned(16)));
static int16_t ring[4096 * 2] __attribute__((aligned(16)));
static int16_t abuf[1024 * 2];
static uint8_t sram_buf[0x20000];
static uint8_t dummy_rom[0x8000];
static uint32_t rng = 1;
static uint8_t rnd(void) { rng = rng * 1103515245u + 12345u; return (uint8_t)(rng >> 16); }

static void stress_state(int sprites, int cgb) {
    dummy_rom[0x147] = 0; dummy_rom[0x143] = cgb ? 0x80 : 0;
    gb_init(&g, dummy_rom, 0x8000, NULL, 0);
    gb_set_framebuffer(&g, fb, GB_W);
    for (int b = 0; b < 2; b++) for (int i = 0; i < 0x2000; i++) g.vram[b][i] = rnd();
    if (cgb) for (int i = 0; i < 0x800; i++) g.vram[1][0x1800 + i] &= 0x2F;
    g.io[0x40] = sprites ? 0xE7 : 0x91;
    g.io[0x42] = 3; g.io[0x43] = 5;
    g.io[0x4A] = 72; g.io[0x4B] = 7 + 40;
    for (int i = 0; i < 40; i++) {
        g.oam[i * 4 + 0] = (uint8_t)(16 + (i / 10) * 36 + (i % 2) * 8);
        g.oam[i * 4 + 1] = (uint8_t)(8 + (i % 10) * 15);
        g.oam[i * 4 + 2] = (uint8_t)(i * 2);
        g.oam[i * 4 + 3] = (uint8_t)(((i & 1) ? 0x20 : 0x00) | (cgb ? (i & 7) : 0));
    }
}

#define RDP_CMD_WORDS 6144
static uint64_t rdp_cmd[RDP_CMD_WORDS] __attribute__((aligned(16)));
static uint8_t rdp_stage[96 * 1024] __attribute__((aligned(16)));

void bench_main(void) {
    int mode = (int)params.mode, frames = (int)params.frames;
    uint32_t steps = 0, halted = 0, cyc = 0;
    bool mono = mode >= 200;   /* mode + 200: mono sound */
    if (mono) mode -= 200;

    if (mode == 1 || mode == 2 || mode == 8 || mode == 9 || mode == 10 || mode == 11 || mode == 12) {
        uint8_t *rom = (uint8_t *)(uintptr_t)params.rom_addr;
        uint32_t ss = gb_header_ram_size(rom);
#ifdef BENCH_DMG_MODE   /* BENCH_CFLAGS=-DBENCH_DMG_MODE: 0x80 games as Game Boy games */
        gb_set_dmg_mode(true);
#endif
        gb_init(&g, rom, params.romsize, ss ? sram_buf : NULL, ss);
        gb_set_framebuffer(&g, mode == 1 ? NULL : fb, GB_W);
        if (mode != 1) gb_set_audio(&g, ANG_AUDIO_RATE, ring, 4096);
        g.mono = mono;
        g.rdp = mode == 11 || mode == 12;
        g.skip_render = mode == 1 || mode == 9;
        for (int i = 0; i < (mode == 8 ? 60 : frames); i++) {
            uint16_t *cur = (i & 1) ? vifb : fb, *prev = (i & 1) ? fb : vifb;
            if (mode == 12) { g.interlace = true; g.field = (uint8_t)(i & 1); }
            if (mode == 10) { g.interlace = true; g.field = (uint8_t)(i & 1); gb_set_framebuffer(&g, cur, GB_W); }
            if (g.rdp) gb_rdp_begin(&g, rdp_cmd, RDP_CMD_WORDS, rdp_stage, (uint32_t)(uintptr_t)rdp_stage & 0x1FFFFFFF, sizeof rdp_stage);
            run_on_stack(gb_run_frame, &g, ROM_STACK);
            if (g.rdp) { uint32_t su; params.out2 = (uint32_t)gb_rdp_end(&g, &su); }
            if (mode == 10) gb_copy_lines(cur, prev, GB_W, !(i & 1));
            gb_audio_read(&g, abuf, 1024);
        }
        if (mode == 8) {
            int wly = g.wly, ly = g.ly;
            for (int i = 0; i < frames; i++) {
                g.wly = 0;
                for (int y = 0; y < GB_H; y++) { g.ly = y; gb_bench_render_line(&g); }
            }
            g.wly = wly; g.ly = ly;
        }
    } else if (mode >= 3 && mode <= 5) {
        stress_state(mode != 4, mode == 5);
        for (int i = 0; i < frames; i++) {
            g.wly = 0;
            for (int y = 0; y < GB_H; y++) { g.ly = y; gb_bench_render_line(&g); }
        }
    } else if ((mode >= 13 && mode <= 15) || (mode >= 23 && mode <= 25)) {
        int scene = mode % 10;
        dummy_rom[0x100] = 0x76; dummy_rom[0x101] = 0x18; dummy_rom[0x102] = 0xFD;   /* halt / jr -3 */
        stress_state(scene != 4, scene == 5);
        g.rdp = mode < 20;
        g.skip_render = mode >= 20;
        for (int i = 0; i < frames; i++) {
            if (g.rdp) gb_rdp_begin(&g, rdp_cmd, RDP_CMD_WORDS, rdp_stage, (uint32_t)(uintptr_t)rdp_stage & 0x1FFFFFFF, sizeof rdp_stage);
            run_on_stack(gb_run_frame, &g, ROM_STACK);
            if (g.rdp) steps = (uint32_t)gb_rdp_end(&g, &cyc);   /* command words, staging bytes */
        }
        params.out0 = steps; params.out1 = cyc;
        return;
    } else if (mode == 6) {
        stress_state(0, 0);
        gb_set_audio(&g, ANG_AUDIO_RATE, ring, 4096);
        static const uint8_t regs[][2] = {
            {0x26,0x80},{0x24,0x77},{0x25,0xFF},
            {0x10,0x00},{0x11,0x80},{0x12,0xF0},{0x13,0x00},{0x14,0x87},
            {0x16,0x40},{0x17,0xF0},{0x18,0x80},{0x19,0x86},
            {0x1A,0x80},{0x1C,0x20},{0x1D,0x00},{0x1E,0x85},
            {0x21,0xF0},{0x22,0x31},{0x23,0x80},
        };
        for (unsigned i = 0; i < sizeof regs / 2; i++) gb_bench_apu_write(&g, regs[i][0], regs[i][1]);
        for (int i = 0; i < 16; i++) g.wave[i] = (uint8_t)(i * 17);
        for (int i = 0; i < frames; i++) {
            g.apu_pending += GB_CYCLES_PER_FRAME;
            gb_bench_apu_sync(&g);
            gb_audio_read(&g, abuf, 1024);
        }
    } else if (mode == 7) {
        for (int i = 0; i < frames; i++) {
            uint8_t *dst = (uint8_t *)vifb;
            for (int y = 0; y < GB_H; y++) memcpy(dst + y * GB_W * 2, &fb[y * GB_W], GB_W * 2);
            memcpy(ring, abuf, 535 * 4);
            fb[i % (GB_W * GB_H)] ^= 1;
        }
    }
    params.out0 = steps;
    params.out1 = cyc ? (uint32_t)((uint64_t)halted * 1000 / cyc) : 0;
    params.out2 = fb[0] ^ vifb[1];
}

__asm__(
    ".section .text.start,\"ax\",@progbits\n"
    ".globl _start\n"
    ".set noreorder\n"
    "_start:\n"
    "  la $gp, _gp\n"
    "  jal bench_main\n"
    "  nop\n"
    "  break\n"
    "  nop\n"
    ".set reorder\n"
    ".previous\n");
