/*
 * bench.c - workload generator for the N64 performance simulation.
 * Compiled for MIPS and run under QEMU with instruction/cache plugins.
 * The difference between two runs with different frame counts yields the
 * per-frame cost of exactly one component.
 *
 * usage: bench <mode> <frames> [rom]
 *   cpu      CPU + timer + PPU timing of a ROM, no rendering, no audio
 *   full     ROM with rendering + audio (what the N64 actually does)
 *   render   144 scanlines/frame, worst case: BG + window + 10 sprites per line
 *   renderbg 144 scanlines/frame, BG only (typical)
 *   apu      32 kHz audio synthesis, all 4 channels active
 *   present  N64 frontend: copy frame into VI framebuffer + audio feed copy
 */
#include "../src/gb.c"
#include <stdio.h>
#include <stdlib.h>

static gb_t g;
static uint16_t fb[GB_W * GB_H];
static uint16_t vifb[GB_W * GB_H + 64];
static int16_t ring[4096 * 2];
static int16_t abuf[1024 * 2];

static uint8_t *load(const char *p, uint32_t *sz) {
    FILE *f = fopen(p, "rb");
    if (!f) { perror(p); exit(1); }
    fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
    uint32_t s = 0x8000; while (s < (uint32_t)n) s <<= 1;
    uint8_t *r = calloc(1, s);
    if (fread(r, 1, n, f) != (size_t)n) exit(1);
    fclose(f);
    *sz = s;
    return r;
}

static uint8_t dummy_rom[0x8000];

static void stress_state(bool sprites, bool cgb) {
    dummy_rom[0x147] = 0; dummy_rom[0x143] = cgb ? 0x80 : 0;
    gb_init(&g, dummy_rom, 0x8000, NULL, 0);
    gb_set_framebuffer(&g, fb, GB_W);
    srand(1);
    for (int b = 0; b < 2; b++) for (int i = 0; i < 0x2000; i++) g.vram[b][i] = (uint8_t)rand();
    if (cgb) for (int i = 0; i < 0x800; i++) g.vram[1][0x1800 + i] &= 0x2F; /* pal, bank, xflip; no prio */
    g.io[0x40] = sprites ? 0xE7 : 0x91;   /* LCD on, BG, (sprites 8x16, window @9C00) */
    g.io[0x42] = 3; g.io[0x43] = 5;       /* unaligned scroll */
    g.io[0x4A] = 72; g.io[0x4B] = 7 + 40; /* window covers lower-right area */
    for (int i = 0; i < 40; i++) {        /* 10 sprites on every line */
        g.oam[i * 4 + 0] = (uint8_t)(16 + (i / 10) * 36 + (i % 2) * 8);
        g.oam[i * 4 + 1] = (uint8_t)(8 + (i % 10) * 15);
        g.oam[i * 4 + 2] = (uint8_t)(i * 2);
        g.oam[i * 4 + 3] = (uint8_t)((i & 1) ? 0x20 : 0x00) | (cgb ? (i & 7) : 0);
    }
}

int main(int argc, char **argv) {
    if (argc < 3) return 1;
    const char *mode = argv[1];
    int frames = atoi(argv[2]);
    unsigned long long steps = 0, halted = 0, cyc = 0;

    if (!strcmp(mode, "cpu") || !strcmp(mode, "full")) {
        uint32_t sz; uint8_t *rom = load(argv[3], &sz);
        uint32_t ss = gb_header_ram_size(rom);
        gb_init(&g, rom, sz, ss ? calloc(1, ss) : NULL, ss);
        bool full = !strcmp(mode, "full");
        gb_set_framebuffer(&g, full ? fb : NULL, GB_W);
        if (full) gb_set_audio(&g, 32000, ring, 4096);
        g.skip_render = !full;
        for (int i = 0; i < frames; i++) {
            gb_run_frame(&g);
            gb_audio_read(&g, abuf, 1024);
        }
        fprintf(stderr, "steps/frame=%.0f halted=%.1f%%\n", (double)steps / frames, 100.0 * halted / cyc);
    } else if (!strncmp(mode, "render", 6)) {
        bool sprites = !strcmp(mode, "render") || !strcmp(mode, "rendercgb");
        bool cgb = !strcmp(mode, "rendercgb");
        stress_state(sprites, cgb);
        for (int i = 0; i < frames; i++) {
            g.wly = 0;
            for (int y = 0; y < GB_H; y++) { g.ly = y; render_line(&g); }
        }
    } else if (!strcmp(mode, "apu")) {
        stress_state(false, false);
        gb_set_audio(&g, 32000, ring, 4096);
        uint8_t regs[][2] = {
            {0x26,0x80},{0x24,0x77},{0x25,0xFF},
            {0x10,0x00},{0x11,0x80},{0x12,0xF0},{0x13,0x00},{0x14,0x87},
            {0x16,0x40},{0x17,0xF0},{0x18,0x80},{0x19,0x86},
            {0x1A,0x80},{0x1C,0x20},{0x1D,0x00},{0x1E,0x85},
            {0x21,0xF0},{0x22,0x31},{0x23,0x80},
        };
        for (unsigned i = 0; i < sizeof regs / 2; i++) apu_write(&g, regs[i][0], regs[i][1]);
        for (int i = 0; i < 16; i++) g.wave[i] = (uint8_t)(i * 17);
        for (int i = 0; i < frames; i++) {
            g.apu_pending += GB_CYCLES_PER_FRAME;
            apu_sync(&g);
            gb_audio_read(&g, abuf, 1024);
        }
    } else if (!strcmp(mode, "present")) {
        for (int i = 0; i < frames; i++) {
            uint8_t *dst = (uint8_t *)vifb;
            for (int y = 0; y < GB_H; y++) memcpy(dst + y * GB_W * 2, &fb[y * GB_W], GB_W * 2);
            /* audio buffer handoff (~535 stereo frames / video frame) */
            memcpy(ring, abuf, 535 * 4);
            fb[i % (GB_W * GB_H)] ^= 1;
        }
    }
    printf("%u\n", (unsigned)fb[0] ^ (unsigned)vifb[1]);
    return 0;
}
