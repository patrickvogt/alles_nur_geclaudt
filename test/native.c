/* Native PC test harness for the GB core.
 * usage: native <rom.gb> [frames] [out.ppm]
 * Prints serial output (blargg tests report there) and dumps the final frame. */
#include "../src/gb.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static void serial(gb_t *g, uint8_t b) { (void)g; putchar(b); fflush(stdout); }

int main(int argc, char **argv) {
    if (argc < 2) { fprintf(stderr, "usage: %s rom [frames] [out.ppm]\n", argv[0]); return 1; }
    FILE *f = fopen(argv[1], "rb");
    if (!f) { perror("rom"); return 1; }
    fseek(f, 0, SEEK_END); long sz = ftell(f); fseek(f, 0, SEEK_SET);
    uint32_t rsz = 0x8000; while (rsz < (uint32_t)sz) rsz <<= 1;
    uint8_t *rom = calloc(1, rsz);
    if (fread(rom, 1, sz, f) != (size_t)sz) return 1;
    fclose(f);

    static gb_t g;
    uint32_t ssz = gb_header_ram_size(rom);
    uint8_t *sram = ssz ? calloc(1, ssz) : NULL;
    if (gb_init(&g, rom, rsz, sram, ssz)) { fprintf(stderr, "init failed\n"); return 1; }
    static uint16_t fb[GB_W * GB_H];
    static int16_t ring[8192 * 2];
    gb_set_framebuffer(&g, fb, GB_W);
    gb_set_audio(&g, 32000, ring, 8192);
    g.serial_cb = serial;

    int frames = argc > 2 ? atoi(argv[2]) : 600;
    clock_t t0 = clock();
    int16_t tmp[4096 * 2];
    long samples = 0;
    uint32_t audio_hash = 2166136261u;   /* FNV-1a over all samples: compare builds bit-exactly */
    for (int i = 0; i < frames; i++) {
        gb_run_frame(&g);
        uint32_t n = gb_audio_read(&g, tmp, 4096);
        for (uint32_t k = 0; k < n * 2; k++) audio_hash = (audio_hash ^ (uint16_t)tmp[k]) * 16777619u;
        samples += n;
    }
    double secs = (double)(clock() - t0) / CLOCKS_PER_SEC;
    fprintf(stderr, "\n%d frames in %.2fs (%.0f fps), %ld audio frames (hash %08x), cgb=%d mbc=%d\n",
            frames, secs, frames / (secs > 0 ? secs : 1e-9), samples, (unsigned)audio_hash, g.cgb, g.mbc);

    /* blargg: result also stored at $A000 (status) with signature DE B0 61, text from $A004 */
    if (sram && ssz >= 0x100 && sram[1] == 0xDE && sram[2] == 0xB0 && sram[3] == 0x61)
        fprintf(stderr, "[A000 status=%02X] %s\n", sram[0], (char *)&sram[4]);

    if (argc > 3) {
        FILE *o = fopen(argv[3], "wb");
        fprintf(o, "P6\n%d %d\n255\n", GB_W, GB_H);
        for (int i = 0; i < GB_W * GB_H; i++) {
            uint16_t p = fb[i];
            uint8_t rgb[3] = { (uint8_t)(((p >> 11) & 31) << 3), (uint8_t)(((p >> 6) & 31) << 3), (uint8_t)(((p >> 1) & 31) << 3) };
            fwrite(rgb, 1, 3, o);
        }
        fclose(o);
    }
    return 0;
}
