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
    uint16_t *fb;
    int fb_stride;       /* in pixels */
    uint16_t dmg_pal[4];
    uint8_t line_bg[GB_W]; /* bg color index | 0x80 if BG has priority (CGB) */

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

    /* ---- input / misc ---- */
    uint8_t keys, prev_keys;
    void (*serial_cb)(struct gb *g, uint8_t byte);

    /* ---- cold: big memories ---- */
    uint8_t oam[0xA0];
    /* +1 KiB gap: with banks exactly 8 KiB apart, tile map and CGB attribute
     * map (and both tile banks) would share D-cache lines and evict each
     * other on every tile (about -20 % render time for GBC games) */
    uint8_t vram[2][0x2000 + 0x400];
    uint8_t wram[8][0x1000];
} gb_t;

/* rom/sram buffers are owned by caller. sram may be NULL if size 0. */
int  gb_init(gb_t *g, uint8_t *rom, uint32_t rom_size, uint8_t *sram, uint32_t sram_size);
void gb_reset(gb_t *g);
void gb_set_framebuffer(gb_t *g, uint16_t *fb, int stride_pixels);
void gb_set_audio(gb_t *g, uint32_t sample_rate, int16_t *ring, uint32_t ring_frames);
void gb_run_frame(gb_t *g);
uint32_t gb_audio_available(gb_t *g);
uint32_t gb_audio_read(gb_t *g, int16_t *dst, uint32_t frames);

/* Cartridge header helpers */
uint32_t gb_header_rom_size(const uint8_t *hdr0);   /* pass pointer to ROM offset 0 */
uint32_t gb_header_ram_size(const uint8_t *hdr0);
int      gb_header_mbc(const uint8_t *hdr0);

/* RGB555 (GB order) -> N64 RGBA5551 */
static inline uint16_t gb_rgb(int r5, int g5, int b5) {
    return (uint16_t)((r5 << 11) | (g5 << 6) | (b5 << 1) | 1);
}

#endif
