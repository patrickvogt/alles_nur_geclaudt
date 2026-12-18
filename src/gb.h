/*
 * gb.h - portable Game Boy / Game Boy Color emulation core.
 * No platform dependencies: the frontend supplies ROM/SRAM buffers,
 * a 160x144 RGBA5551 framebuffer, and collects audio samples.
 */
#ifndef GB_CORE_H
#define GB_CORE_H

#include <stdint.h>
#include <stdbool.h>

#define GB_W 160
#define GB_H 144
#define GB_CYCLES_PER_FRAME 70224
#define GB_CLOCK 4194304

/* Joypad bits (1 = pressed) */
enum {
    GB_KEY_RIGHT  = 0x01,
    GB_KEY_LEFT   = 0x02,
    GB_KEY_UP     = 0x04,
    GB_KEY_DOWN   = 0x08,
    GB_KEY_A      = 0x10,
    GB_KEY_B      = 0x20,
    GB_KEY_SELECT = 0x40,
    GB_KEY_START  = 0x80,
};

enum { MBC_NONE, MBC_1, MBC_2, MBC_3, MBC_5 };

typedef struct {
    bool on, dac;
    int length;          /* remaining length counter */
    bool length_en;
    int volume, env_dir, env_period, env_timer;
    int freq;            /* 11-bit */
    int timer;           /* cycles until next duty/wave/lfsr step */
    int pos;             /* duty position / wave position */
    int duty;
    /* sweep (ch1) */
    int sweep_period, sweep_dir, sweep_shift, sweep_timer, sweep_shadow;
    bool sweep_en, sweep_neg;
    /* noise (ch4) */
    uint16_t lfsr;
    int wave_shift;      /* ch3 volume code */
} gb_chan_t;

/*
 * Layout matters for the N64's 8 KiB direct-mapped D-cache: everything that
 * is touched on every emulated instruction sits together at the start
 * (registers, memory map, IO, HRAM, timing state); big arrays come last.
 */
typedef struct gb {
    /* ---- hot: CPU ---- */
    /* r8 order = opcode register encoding: B C D E H L (F) A */
    uint8_t b, c, d, e, h, l, f, a;
    uint16_t sp, pc;
    bool ime, ime_pending, halted, halt_bug;

    /* ---- hot: scheduling ---- */
    int32_t pending;     /* CPU cycles executed since last sync */
    int32_t next_event;  /* sync when pending reaches this */
    bool frame_done;
    bool double_speed;
    bool cgb;
    uint8_t ie;

    /* ---- hot: memory map ---- */
    const uint8_t *rmap[16];
    uint8_t *wmap[16];
    uint8_t io[0x80];
    uint8_t hram[0x80];
    uint8_t oam[0xA0];   /* scanned on every visible line */

    /* ---- memory ---- */
    uint8_t *rom;
    uint32_t rom_size;
    uint32_t rom_banks;
    uint8_t *sram;
    uint32_t sram_size;
    uint32_t ram_banks;

    /* ---- cartridge / MBC ---- */
    int mbc;
    bool has_battery, has_rtc;
    bool ram_enable;
    int rom_bank, rom_bank_hi, ram_bank, mbc1_mode;
    bool sram_dirty;
    /* MBC3 RTC */
    uint8_t rtc[5], rtc_latched[5];
    int rtc_latch_state;
    uint32_t rtc_cycles;

    /* ---- CGB ---- */
    int vram_bank, wram_bank;
    uint8_t bgpal[64], objpal[64];
    uint16_t bgcol[32], objcol[32];
    uint16_t hdma_src, hdma_dst;
    int hdma_len;        /* remaining 16-byte blocks, -1 = inactive */

    /* ---- timer ---- */
    uint32_t div;        /* internal 16-bit divider (kept in 32 bits) */
    int serial_timer;

    /* ---- PPU ---- */
    int ppu_mode, ppu_clock, ly, wly;
    bool stat_line;
    uint32_t lcd_off_clock;
    bool skip_render;
    bool interlace;      /* draw only the lines with (ly & 1) == field */
    uint8_t field;
    bool vram_lazy;      /* lines are drawn late: VRAM writes check render_due */
    uint8_t bgpal_dirty; /* CGB: BG palettes (bits) whose bgcol/bg_cpal2 are out of date */
    bool rdp;            /* drawn frames become RDP commands (gb_rdp_begin) */
    int32_t render_due;  /* CPU cycles after the last sync when the next line is drawn */
    uint16_t *fb;
    int fb_stride;       /* in pixels */
    uint16_t dmg_pal[4];
    uint32_t bg_pal2[16];  /* DMG: two pixels per 32-bit store (see draw_tiles_dmg) */
    uint32_t bg_cpal2[8][16]; /* CGB: the same per BG palette (see bgpal_dirty) */
    /* tile row bytes -> 8 packed 2-bit pixels (normal / x-flipped); kept
     * here instead of as globals so that their cache position is fixed */
    uint16_t ilv[256], ilv_flip[256];
    uint8_t line_bg[GB_W] __attribute__((aligned(4))); /* bg color index | 0x80 if BG has priority (CGB) */

    /* ---- APU ---- */
    gb_chan_t ch[4];
    uint8_t wave[16];
    bool apu_on;
    int fs_step, fs_timer;
    uint32_t apu_pending;   /* cycles not yet synthesised */
    uint32_t sample_rate;
    int32_t smp_left;       /* 16.16 fixed: cycles until next sample */
    int32_t smp_step;       /* 16.16 fixed: cycles per sample */
    int16_t *abuf;          /* interleaved stereo ring buffer */
    uint32_t abuf_len;      /* in stereo frames, power of two */
    volatile uint32_t abuf_w, abuf_r;
    int32_t hp_l, hp_r;     /* DC-removal filter state */
    bool mono;              /* both sides get (left + right) / 2 */

    /* ---- input / misc ---- */
    uint8_t keys, prev_keys;
    void (*serial_cb)(struct gb *g, uint8_t byte);

    /* ---- cold: big memories ---- */
    /* +1 KiB gap: with banks exactly 8 KiB apart, tile map and CGB attribute
     * map (and both tile banks) would share D-cache lines and evict each
     * other on every tile (about -20 % render time for GBC games) */
    uint8_t vram[2][0x2000 + 0x400];
    uint8_t wram[8][0x1000];
} gb_t;

/* The N64 caches are direct mapped (D-cache 8 KiB, I-cache 16 KiB), so
 * which data evict each other depends on their addresses modulo the cache
 * size. The frontend places gb_t at a fixed offset from an 8 KiB boundary
 * (GB_PLACED) and gb.c aligns its code and constant data to the cache sizes:
 * the cache layout of the emulator is then the same in every build and in
 * the VR4300 simulator. GB_OFFSET was chosen with sim/placement.sh. */
#define GB_ALIGN 8192
#ifndef GB_OFFSET
#define GB_OFFSET 2816   /* middle of the best range (2560-3072) of all positions in 256-byte steps */
#endif
/* declares a placed gb_t: "static GB_PLACED(slot);", then use slot.g */
#define GB_PLACED(name) \
    struct { uint8_t pad[GB_OFFSET]; gb_t g; } name __attribute__((aligned(GB_ALIGN)))

/* rom/sram buffers are owned by caller. sram may be NULL if size 0. */
int  gb_init(gb_t *g, uint8_t *rom, uint32_t rom_size, uint8_t *sram, uint32_t sram_size);
void gb_reset(gb_t *g);
/* Run GBC games that also work on the original Game Boy (header byte 0x143
 * = 0x80) as Game Boy games: no colours, but no double speed either. Takes
 * effect at the next gb_init/gb_reset; GBC-only games (0xC0) ignore it. */
void gb_set_dmg_mode(bool on);
void gb_set_framebuffer(gb_t *g, uint16_t *fb, int stride_pixels);
/* Half pictures (g->interlace): copies the lines with (y & 1) == parity of
 * the previous picture src into dst (both GB_W x GB_H, stride in pixels) */
void gb_copy_lines(uint16_t *dst, const uint16_t *src, int stride_pixels, int parity);
/* RDP renderer (g->rdp): the lines of the next drawn frame become RDP
 * commands in cmd (at most cmd_words), with their textures and palettes in
 * stage (stage_phys: its RDRAM address; both 16-byte aligned, written
 * through the cache). Lines it cannot do are drawn into the framebuffer as
 * usual. gb_rdp_end returns the number of command words (0: nothing for
 * the RDP) and the staging bytes used; the commands expect 1-cycle mode
 * with TLUT (RGBA16), alpha compare and the texture as combiner output. */
void gb_rdp_begin(gb_t *g, uint64_t *cmd, int cmd_words, uint8_t *stage, uint32_t stage_phys, uint32_t stage_bytes);
int gb_rdp_end(gb_t *g, uint32_t *stage_used);
/* Built with GB_NO_AUDIO (./build.sh --no-audio) no samples are made:
 * the sound registers still behave, gb_audio_read returns nothing. */
void gb_set_audio(gb_t *g, uint32_t sample_rate, int16_t *ring, uint32_t ring_frames);
void gb_run_frame(gb_t *g);
uint32_t gb_audio_available(gb_t *g);
uint32_t gb_audio_read(gb_t *g, int16_t *dst, uint32_t frames);

/* single steps for the VR4300 benchmark (sim/bench_n64.c) */
void gb_bench_render_line(gb_t *g);
void gb_bench_apu_write(gb_t *g, uint8_t reg, uint8_t v);
void gb_bench_apu_sync(gb_t *g);

/* Cartridge header helpers */
uint32_t gb_header_rom_size(const uint8_t *hdr0);   /* pass pointer to ROM offset 0 */
uint32_t gb_header_ram_size(const uint8_t *hdr0);
int      gb_header_mbc(const uint8_t *hdr0);

/* RGB555 (GB order) -> N64 RGBA5551 */
static inline uint16_t gb_rgb(int r5, int g5, int b5) {
    return (uint16_t)((r5 << 11) | (g5 << 6) | (b5 << 1) | 1);
}

#endif
