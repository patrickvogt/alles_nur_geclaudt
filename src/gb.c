/*
 * gb.c - Game Boy / Game Boy Color emulation core (CPU, MMU, MBC, PPU,
 * timer, APU, CGB extensions). Instruction-level timing.
 */
#include "gb.h"
#include <string.h>

/* Fixed cache placement (see GB_ALIGN in gb.h): the Makefile builds gb.o
 * with one .text and one .rodata section; aligning them to the I-cache
 * (16 KiB) and D-cache (8 KiB) size fixes the cache index of every function
 * and of the opcode jump table, independent of the rest of the program. */
#if defined(N64)
__asm__(".pushsection .text\n.balign 16384\ngb_text_start:\n.popsection\n"
        ".pushsection .rodata\n.balign 8192\n.popsection");
/* moves the code that follows to I-cache offset pos_ (only for code at the
 * end of the file: everything after it moves too) */
#define TEXT_AT(pos_) __asm__(".pushsection .text\n.skip ((" #pos_ ") - ((. - gb_text_start) & 16383)) & 16383\n.popsection")
#else
#define TEXT_AT(pos_)
#endif

#define FZ 0x80
#define FN 0x40
#define FH 0x20
#define FC 0x10

#define IO(r) (g->io[(r) & 0x7F])
#define IF    (g->io[0x0F])

static void update_map(gb_t *g);
/* the page cpu_run fetches opcodes from (see FETCH); update_map forgets it */
static const uint8_t *fetch_mem;
static uint16_t fetch_page = 0xFFFF;
static void io_write(gb_t *g, uint8_t r, uint8_t v);
static uint8_t io_read(gb_t *g, uint8_t r);
static void apu_sync(gb_t *g);
static void apu_write(gb_t *g, uint8_t r, uint8_t v);
static void stat_update(gb_t *g);
static void gb_sync(gb_t *g);
static void schedule(gb_t *g);
static void cgb_pair_update(gb_t *g, int pal);
static void bgpal_flush(gb_t *g);
static uint32_t bgcol_dirty;   /* BG colours written since the last drawn line (bit = colour) */
/* Lines are drawn late and in batches: a line whose time has come is only
 * queued (lines defer_first .. +defer_n-1), and the queue is drawn when
 * something it depends on changes (render_flush) or at VBlank. Palette
 * writes meanwhile go to pal_log, which render_flush applies line by line,
 * so games that change palettes on every line still draw in one batch. */
static uint8_t defer_first, defer_n;
static struct { uint8_t line, reg, idx, v; } pal_log[1024];
static int pal_log_n;
static void render_flush(gb_t *g);
/* sprites per line, sorted once per batch by render_flush (sl_on) */
static bool sl_on;
static uint8_t sl_n[144], sl_idx[144][10];
static void pal_log_write(gb_t *g, uint8_t r, uint8_t v);
static int rdp_batch(gb_t *g, int *kp);

/* ======================================================================
 * Cartridge header
 * ==================================================================== */
uint32_t gb_header_rom_size(const uint8_t *h) {
    uint8_t c = h[0x148];
    if (c <= 8) return 0x8000u << c;
    return 0x8000;
}

uint32_t gb_header_ram_size(const uint8_t *h) {
    static const uint32_t s[6] = {0, 0x800, 0x2000, 0x8000, 0x20000, 0x10000};
    int mbc = gb_header_mbc(h);
    if (mbc == MBC_2) return 0x200;
    uint8_t c = h[0x149];
    return c < 6 ? s[c] : 0;
}

int gb_header_mbc(const uint8_t *h) {
    switch (h[0x147]) {
    case 0x00: case 0x08: case 0x09: return MBC_NONE;
    case 0x01: case 0x02: case 0x03: return MBC_1;
    case 0x05: case 0x06: return MBC_2;
    case 0x0F: case 0x10: case 0x11: case 0x12: case 0x13: return MBC_3;
    case 0x19: case 0x1A: case 0x1B: case 0x1C: case 0x1D: case 0x1E: return MBC_5;
    case 0xFF: return MBC_1; /* HuC1 behaves close enough to MBC1 */
    default: return MBC_5;
    }
}

static bool header_battery(uint8_t t) {
    switch (t) {
    case 0x03: case 0x06: case 0x09: case 0x0D: case 0x0F: case 0x10:
    case 0x13: case 0x1B: case 0x1E: case 0x22: case 0xFF: return true;
    }
    return false;
}

/* ======================================================================
 * Memory
 * ==================================================================== */
static inline uint32_t ram_bank_eff(gb_t *g) {
    switch (g->mbc) {
    case MBC_1: return g->mbc1_mode ? g->rom_bank_hi : 0;
    case MBC_3: return g->ram_bank & 3;
    case MBC_5: return g->ram_bank;
    default: return 0;
    }
}

static uint8_t cart_ram_read(gb_t *g, uint16_t a) {
    if (!g->ram_enable) return 0xFF;
    if (g->mbc == MBC_2) return g->sram ? (g->sram[a & 0x1FF] | 0xF0) : 0xFF;
    if (g->mbc == MBC_3 && g->ram_bank >= 8) {
        if (g->ram_bank <= 0x0C) return g->rtc_latched[g->ram_bank - 8];
        return 0xFF;
    }
    if (!g->sram_size) return 0xFF;
    uint32_t off = (ram_bank_eff(g) * 0x2000u + (a - 0xA000u)) & (g->sram_size - 1);
    return g->sram[off];
}

static void cart_ram_write(gb_t *g, uint16_t a, uint8_t v) {
    if (!g->ram_enable) return;
    if (g->mbc == MBC_2) {
        if (!g->sram) return;
        uint8_t *p = &g->sram[a & 0x1FF];
        v |= 0xF0;
        if (*p != v) { *p = v; g->sram_dirty = true; }
        return;
    }
    if (g->mbc == MBC_3 && g->ram_bank >= 8) {
        if (g->ram_bank <= 0x0C) {
            g->rtc[g->ram_bank - 8] = v;
            g->rtc_latched[g->ram_bank - 8] = v;
            if (g->ram_bank == 8) g->rtc_cycles = 0;
        }
        return;
    }
    if (!g->sram_size) return;
    uint32_t off = (ram_bank_eff(g) * 0x2000u + (a - 0xA000u)) & (g->sram_size - 1);
    if (g->sram[off] != v) { g->sram[off] = v; g->sram_dirty = true; }
}

static void mbc_write(gb_t *g, uint16_t a, uint8_t v) {
    switch (g->mbc) {
    case MBC_NONE:
        return;
    case MBC_1:
        if (a < 0x2000) g->ram_enable = (v & 0x0F) == 0x0A;
        else if (a < 0x4000) { g->rom_bank = v & 0x1F; if (!g->rom_bank) g->rom_bank = 1; }
        else if (a < 0x6000) g->rom_bank_hi = v & 3;
        else g->mbc1_mode = v & 1;
        break;
    case MBC_2:
        if (a < 0x4000) {
            if (a & 0x100) { g->rom_bank = v & 0x0F; if (!g->rom_bank) g->rom_bank = 1; }
            else g->ram_enable = (v & 0x0F) == 0x0A;
        }
        break;
    case MBC_3:
        if (a < 0x2000) g->ram_enable = (v & 0x0F) == 0x0A;
        else if (a < 0x4000) { g->rom_bank = v & 0x7F; if (!g->rom_bank) g->rom_bank = 1; }
        else if (a < 0x6000) g->ram_bank = v;
        else {
            if (g->rtc_latch_state == 0 && v == 1) memcpy(g->rtc_latched, g->rtc, 5);
            g->rtc_latch_state = v;
        }
        break;
    case MBC_5:
        if (a < 0x2000) g->ram_enable = (v & 0x0F) == 0x0A;
        else if (a < 0x3000) g->rom_bank = (g->rom_bank & 0x100) | v;
        else if (a < 0x4000) g->rom_bank = (g->rom_bank & 0xFF) | ((v & 1) << 8);
        else if (a < 0x6000) g->ram_bank = v & 0x0F;
        break;
    }
    update_map(g);
}

static void update_map(gb_t *g) {
    fetch_page = 0xFFFF;
    uint32_t b0 = 0, bx = (uint32_t)g->rom_bank;
    if (g->mbc == MBC_1) {
        bx = ((uint32_t)g->rom_bank_hi << 5) | (uint32_t)g->rom_bank;
        if (g->mbc1_mode) b0 = (uint32_t)g->rom_bank_hi << 5;
    }
    if (g->mbc == MBC_NONE) bx = 1;
    b0 &= g->rom_banks - 1;
    bx &= g->rom_banks - 1;
    for (int i = 0; i < 4; i++) {
        g->rmap[i]     = g->rom + b0 * 0x4000u + i * 0x1000u;
        g->rmap[4 + i] = g->rom + bx * 0x4000u + i * 0x1000u;
        g->wmap[i] = g->wmap[4 + i] = NULL;
    }
    g->rmap[8] = g->vram[g->vram_bank];
    g->rmap[9] = g->vram[g->vram_bank] + 0x1000;
    g->wmap[8] = g->vram_lazy ? NULL : g->vram[g->vram_bank];
    g->wmap[9] = g->vram_lazy ? NULL : g->vram[g->vram_bank] + 0x1000;

    g->rmap[0xA] = g->rmap[0xB] = NULL;
    g->wmap[0xA] = g->wmap[0xB] = NULL;
    if (g->ram_enable && g->sram_size >= 0x2000 && g->mbc != MBC_2 &&
        !(g->mbc == MBC_3 && g->ram_bank >= 8)) {
        uint8_t *p = g->sram + ((ram_bank_eff(g) * 0x2000u) & (g->sram_size - 1));
        g->rmap[0xA] = p;
        g->rmap[0xB] = p + 0x1000;
    }
    g->rmap[0xC] = g->wmap[0xC] = g->wram[0];
    g->rmap[0xD] = g->wmap[0xD] = g->wram[g->wram_bank];
    g->rmap[0xE] = g->wmap[0xE] = g->wram[0];
    g->rmap[0xF] = NULL;
    g->wmap[0xF] = NULL;
}

static uint8_t rd_slow(gb_t *g, uint16_t a) {
    if (a < 0xC000) return cart_ram_read(g, a);
    if (a < 0xFE00) return g->wram[g->wram_bank][a & 0xFFF];
    if (a < 0xFEA0) return g->oam[a - 0xFE00];
    if (a < 0xFF00) return 0xFF;
    if (a < 0xFF80) return io_read(g, a & 0x7F);
    if (a < 0xFFFF) return g->hram[a & 0x7F];
    return g->ie;
}

static inline uint8_t rd(gb_t *g, uint16_t a) {
    const uint8_t *p = g->rmap[a >> 12];
    if (p) return p[a & 0xFFF];
    return rd_slow(g, a);
}

static void wr_slow(gb_t *g, uint16_t a, uint8_t v) {
    if (a < 0x8000) { mbc_write(g, a, v); return; }
    if (a < 0xA000) {   /* only while lines are drawn late (vram_lazy) */
        if (g->pending >= g->render_due) gb_sync(g);
        if (defer_n) render_flush(g);
        g->vram[g->vram_bank][a & 0x1FFF] = v;
        return;
    }
    if (a < 0xC000) { cart_ram_write(g, a, v); return; }
    if (a < 0xFE00) { g->wram[g->wram_bank][a & 0xFFF] = v; return; }
    if (a < 0xFEA0) {
        if (g->pending >= g->render_due) gb_sync(g);
        if (defer_n) render_flush(g);
        g->oam[a - 0xFE00] = v;
        return;
    }
    if (a < 0xFF00) return;
    if (a < 0xFF80) { io_write(g, a & 0x7F, v); return; }
    if (a < 0xFFFF) { g->hram[a & 0x7F] = v; return; }
    g->ie = v;
}

static inline void wr(gb_t *g, uint16_t a, uint8_t v) {
    uint8_t *p = g->wmap[a >> 12];
    if (p) { p[a & 0xFFF] = v; return; }
    wr_slow(g, a, v);
}

/* ======================================================================
 * IO registers
 * ==================================================================== */
static const uint8_t apu_read_mask[0x30] = {
    0x80,0x3F,0x00,0xFF,0xBF, 0xFF,0x3F,0x00,0xFF,0xBF,
    0x7F,0xFF,0x9F,0xFF,0xBF, 0xFF,0xFF,0x00,0x00,0xBF,
    0x00,0x00,0x70, 0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,
};

static uint16_t cgb_color(const uint8_t *pal, int idx) {
    uint16_t c = pal[idx * 2] | (pal[idx * 2 + 1] << 8);
    return gb_rgb(c & 31, (c >> 5) & 31, (c >> 10) & 31);
}

static uint8_t io_read(gb_t *g, uint8_t r) {
    if (r) gb_sync(g);
    if (defer_n && (r | 2) == 0x6B) render_flush(g);   /* palette data: apply pal_log */
    switch (r) {
    case 0x00: {
        uint8_t sel = g->io[0] & 0x30, low = 0x0F;
        if (!(sel & 0x10)) low &= ~(g->keys & 0x0F);
        if (!(sel & 0x20)) low &= ~(g->keys >> 4);
        return 0xC0 | sel | low;
    }
    case 0x02: return g->io[2] | (g->cgb ? 0x7C : 0x7E);
    case 0x04: return (uint8_t)(g->div >> 8);
    case 0x07: return g->io[7] | 0xF8;
    case 0x0F: return g->io[0x0F] | 0xE0;
    case 0x41: {
        uint8_t v = 0x80 | (g->io[0x41] & 0x78);
        if (g->io[0x40] & 0x80) {
            v |= g->ppu_mode;
            if (g->ly == g->io[0x45]) v |= 4;
        }
        return v;
    }
    case 0x44: return (g->io[0x40] & 0x80) ? g->ly : 0;
    case 0x4D: return g->cgb ? (0x7E | (g->double_speed ? 0x80 : 0) | (g->io[0x4D] & 1)) : 0xFF;
    case 0x4F: return g->cgb ? (0xFE | g->vram_bank) : 0xFF;
    case 0x55:
        if (!g->cgb) return 0xFF;
        return g->hdma_len <= 0 ? 0xFF : (uint8_t)((g->hdma_len - 1) & 0x7F);
    case 0x68: case 0x6A: return g->cgb ? (g->io[r] | 0x40) : 0xFF;
    case 0x69: return g->cgb ? g->bgpal[g->io[0x68] & 0x3F] : 0xFF;
    case 0x6B: return g->cgb ? g->objpal[g->io[0x6A] & 0x3F] : 0xFF;
    case 0x70: return g->cgb ? (0xF8 | g->wram_bank) : 0xFF;
    }
    if (r >= 0x10 && r < 0x40) {
        apu_sync(g);
        if (r >= 0x30) return g->wave[r - 0x30];
        if (r == 0x26) {
            uint8_t v = 0x70 | (g->apu_on ? 0x80 : 0);
            for (int i = 0; i < 4; i++) if (g->ch[i].on) v |= 1 << i;
            return v;
        }
        return g->io[r] | apu_read_mask[r - 0x10];
    }
    if (r >= 0x4C) {
        if (r == 0x4C || r == 0x56 || (r >= 0x6C && r != 0x70)) return g->cgb ? g->io[r] : 0xFF;
        return 0xFF;
    }
    return g->io[r];
}

static void hdma_block(gb_t *g) {
    for (int i = 0; i < 16; i++)
        g->vram[g->vram_bank][(g->hdma_dst + i) & 0x1FFF] = rd(g, (uint16_t)(g->hdma_src + i));
    g->hdma_src += 16;
    g->hdma_dst += 16;
}

static void io_write_(gb_t *g, uint8_t r, uint8_t v);
static void io_write(gb_t *g, uint8_t r, uint8_t v) {
    /* CGB palettes only matter for drawing: unless a line is due to be
     * drawn first (render_due, as for VRAM), the hardware need not be
     * brought up to date, and no event changes. Games rewrite them on
     * every line (Happy Hippo: 870 writes per frame) */
    if (r >= 0x68 && r <= 0x6B) {
        if (g->pending >= g->render_due) gb_sync(g);   /* queues the lines due */
        if ((r & 1) && g->cgb && defer_n) pal_log_write(g, r, v);
        else io_write_(g, r, v);
        return;
    }
    gb_sync(g);
    if (defer_n && r >= 0x40 && r <= 0x6B) render_flush(g);   /* registers the drawing reads */
    io_write_(g, r, v);
    schedule(g);
}

static void io_write_(gb_t *g, uint8_t r, uint8_t v) {
    if (r >= 0x10 && r < 0x40) { apu_write(g, r, v); return; }
    switch (r) {
    case 0x00: g->io[0] = v & 0x30; return;
    case 0x02:
        g->io[2] = v & 0x83;
        if ((v & 0x81) == 0x81) {
            if (g->serial_cb) g->serial_cb(g, g->io[1]);
            g->serial_timer = 4096;
        }
        return;
    case 0x04: g->div = 0; return;
    case 0x07: g->io[7] = v & 7; return;
    case 0x0F: g->io[0x0F] = v & 0x1F; return;
    case 0x40: {
        bool was = g->io[0x40] & 0x80, now = v & 0x80;
        g->io[0x40] = v;
        if (was && !now) {
            g->ly = 0; g->ppu_mode = 0; g->ppu_clock = 0; g->lcd_off_clock = 0;
            g->stat_line = false;
        } else if (!was && now) {
            g->ly = 0; g->ppu_mode = 2; g->ppu_clock = 0; g->wly = 0;
            stat_update(g);
        }
        return;
    }
    case 0x41: g->io[0x41] = v & 0x78; stat_update(g); return;
    case 0x44: return;
    case 0x45: g->io[0x45] = v; if (g->io[0x40] & 0x80) stat_update(g); return;
    case 0x46: {
        g->io[0x46] = v;
        uint16_t src = (uint16_t)v << 8;
        for (int i = 0; i < 0xA0; i++) g->oam[i] = rd(g, (uint16_t)(src + i));
        return;
    }
    case 0x4D: if (g->cgb) g->io[0x4D] = v & 1; return;
    case 0x4F: if (g->cgb) { g->vram_bank = v & 1; update_map(g); } return;
    case 0x55:
        if (!g->cgb) return;
        g->io[0x55] = v;
        if (g->hdma_len > 0 && !(v & 0x80)) { g->hdma_len = -1; return; }
        g->hdma_src = ((g->io[0x51] << 8) | g->io[0x52]) & 0xFFF0;
        g->hdma_dst = ((g->io[0x53] << 8) | g->io[0x54]) & 0x1FF0;
        if (v & 0x80) {
            g->hdma_len = (v & 0x7F) + 1;
        } else {
            int n = (v & 0x7F) + 1;
            while (n--) hdma_block(g);
            g->hdma_len = -1;
        }
        return;
    case 0x69:
        if (g->cgb) {
            int i = g->io[0x68] & 0x3F;
            g->bgpal[i] = v;
            /* games rewrite palettes many times per frame: the colours are
             * only computed when the next line is drawn */
            g->bgpal_dirty |= (uint8_t)(1 << (i >> 3));
            bgcol_dirty |= 1u << (i >> 1);
            if (g->io[0x68] & 0x80) g->io[0x68] = 0x80 | ((i + 1) & 0x3F);
        }
        return;
    case 0x6B:
        if (g->cgb) {
            int i = g->io[0x6A] & 0x3F;
            g->objpal[i] = v;
            g->objcol[i >> 1] = cgb_color(g->objpal, i >> 1);
            if (g->io[0x6A] & 0x80) g->io[0x6A] = 0x80 | ((i + 1) & 0x3F);
        }
        return;
    case 0x70:
        if (g->cgb) { g->wram_bank = (v & 7) ? (v & 7) : 1; update_map(g); }
        return;
    }
    g->io[r] = v;
}

/* ======================================================================
 * Timer / serial / RTC
 * ==================================================================== */
static inline void timer_tick(gb_t *g, int cyc) {
    uint32_t old = g->div, nw = old + (uint32_t)cyc;
    if (g->io[7] & 4) {
        static const int sh[4] = {10, 4, 6, 8};
        int s = sh[g->io[7] & 3];
        uint32_t n = (nw >> s) - (old >> s);
        while (n--) {
            if (++g->io[5] == 0) { g->io[5] = g->io[6]; IF |= 4; }
        }
    }
    g->div = nw & 0xFFFF;
}

static void rtc_second(gb_t *g) {
    uint8_t *r = g->rtc;
    if (r[4] & 0x40) return;
    if (++r[0] != 60) { r[0] &= 63; return; }
    r[0] = 0;
    if (++r[1] != 60) { r[1] &= 63; return; }
    r[1] = 0;
    if (++r[2] != 24) { r[2] &= 31; return; }
    r[2] = 0;
    uint16_t d = (uint16_t)(r[3] | ((r[4] & 1) << 8)) + 1;
    if (d > 511) { d = 0; r[4] |= 0x80; }
    r[3] = d & 0xFF;
    r[4] = (r[4] & 0xFE) | (d >> 8);
}

/* ======================================================================
 * PPU
 * ==================================================================== */
static void stat_update(gb_t *g) {
    uint8_t s = g->io[0x41];
    bool line = false;
    if ((s & 0x40) && g->ly == g->io[0x45]) line = true;
    if ((s & 0x08) && g->ppu_mode == 0) line = true;
    if ((s & 0x10) && g->ppu_mode == 1) line = true;
    if ((s & 0x20) && g->ppu_mode == 2) line = true;
    if (line && !g->stat_line) IF |= 2;
    g->stat_line = line;
}

/* bit-interleave tables: tile row bytes -> 8 packed 2-bit pixels.
 * pixel px (0 = leftmost) ends up in bits (15-2px):(14-2px). */
static void init_tables(gb_t *g) {
    for (int v = 0; v < 256; v++) {
        uint16_t a = 0, b = 0;
        for (int i = 0; i < 8; i++) if (v & (1 << i)) { a |= (uint16_t)(1 << (2 * i)); b |= (uint16_t)(1 << (2 * (7 - i))); }
        g->ilv[v] = a; g->ilv_flip[v] = b;
    }
}

static inline uint32_t tile_pattern(const gb_t *g, uint8_t lo, uint8_t hi, bool flip) {
    return flip ? (uint32_t)(g->ilv_flip[lo] | (g->ilv_flip[hi] << 1)) : (uint32_t)(g->ilv[lo] | (g->ilv[hi] << 1));
}

#if defined(N64)
/* allocate the output row's cache lines without reading RDRAM first
 * (only for cached KSEG0 addresses; the whole row is always overwritten) */
static inline void cache_create_row(uint16_t *out) {
    uintptr_t p = (uintptr_t)out;
    if ((p & 15) || (p & 0xE0000000u) != 0x80000000u) return;
    for (int i = 0; i < GB_W * 2; i += 16)
        __asm__ volatile("cache 0x0D, 0(%0)" :: "r"(p + i) : "memory");
}
#else
static inline void cache_create_row(uint16_t *out) { (void)out; }
#endif

#define PX(k) out[x + (k)] = pal[(pat >> (14 - 2 * (k))) & 3]
#define BGI(k) lb[x + (k)] = (uint8_t)(((pat >> (14 - 2 * (k))) & 3) | prio)

/* DMG background/window: one palette and no per-tile attributes, so two
 * pixels can be looked up and stored at once (pal2: 4-bit pixel pair ->
 * 32-bit word). The pixels of the tiles are a stream of 2-bit indices in q;
 * qn says how many of them (the lowest 2*qn bits) are still to be drawn.
 * Full tiles are drawn with constant shifts: qn is 0 (tile starts at an
 * even x) or 1 (one pixel of the previous tile is still pending). */
typedef uint32_t u32_alias __attribute__((may_alias));
/* filled right away: skip -ftrivial-auto-var-init (libdragon sets =pattern) */
#if defined(__GNUC__) && __GNUC__ >= 12
#define UNINIT __attribute__((uninitialized))
#else
#define UNINIT
#endif
typedef uint16_t u16_alias __attribute__((may_alias));
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
#define PAIR(left, right, bits) (((uint32_t)(left) << (bits)) | (right))
#else
#define PAIR(left, right, bits) (((uint32_t)(right) << (bits)) | (left))
#endif

/* BG colour index pairs for line_bg */
static const uint16_t lb2[16] = {
    PAIR(0,0,8), PAIR(0,1,8), PAIR(0,2,8), PAIR(0,3,8), PAIR(1,0,8), PAIR(1,1,8), PAIR(1,2,8), PAIR(1,3,8),
    PAIR(2,0,8), PAIR(2,1,8), PAIR(2,2,8), PAIR(2,3,8), PAIR(3,0,8), PAIR(3,1,8), PAIR(3,2,8), PAIR(3,3,8),
};

static void cgb_pair_update(gb_t *g, int p) {
    const uint16_t *c = &g->bgcol[p * 4];
    for (int i = 0; i < 16; i++) g->bg_cpal2[p][i] = PAIR(c[i >> 2], c[i & 3], 16);
}

static void draw_tiles_dmg(gb_t *g, uint16_t *restrict out, int x, int x1, uint16_t map, int sx, int sy, bool need_bg) {
    bool unsigned_idx = g->io[0x40] & 0x10;
    const uint8_t *maprow = &g->vram[0][map + ((sy >> 3) & 31) * 32];
    const uint8_t *trow = &g->vram[0][(sy & 7) * 2];
    uint8_t *restrict lb = g->line_bg;
    uint16_t pal[4] UNINIT;
    uint8_t bgp = g->io[0x47];
    for (int i = 0; i < 4; i++) pal[i] = g->dmg_pal[(bgp >> (i * 2)) & 3];
    /* the pair table only changes with BGP or the frontend's palette */
    uint32_t *pal2 = g->bg_pal2;
    if (pal2[0] != PAIR(pal[0], pal[0], 16) || pal2[5] != PAIR(pal[1], pal[1], 16) ||
        pal2[10] != PAIR(pal[2], pal[2], 16) || pal2[15] != PAIR(pal[3], pal[3], 16))
        for (int i = 0; i < 16; i++) pal2[i] = PAIR(pal[i >> 2], pal[i & 3], 16);
    int tx = (sx >> 3) & 31;
#define NEXT_PAT() ({ uint8_t t_ = maprow[tx]; tx = (tx + 1) & 31; \
    const uint8_t *tb_ = trow + (unsigned_idx ? t_ * 16 : 0x1000 + (int8_t)t_ * 16); \
    (uint32_t)(g->ilv[tb_[0]] | (g->ilv[tb_[1]] << 1)); })
#define EMIT1() do { unsigned ci_ = (q >> (2 * --qn)) & 3; out[x] = pal[ci_]; \
    if (need_bg) lb[x] = (uint8_t)ci_; \
    x++; } while (0)

    /* first (partial) tile: draw pixel by pixel until x is even, keeping
     * one pixel back if the next tile would otherwise start at an odd x */
    uint32_t q = NEXT_PAT();
    int qn = 8 - (sx & 7);
    int keep = (x + qn) & 1;
    while (qn > keep && x < x1) EMIT1();
    /* full tiles, two pixels per store */
    if (qn) {
        while (x + 8 <= x1) {
            q = (q << 16) | NEXT_PAT();
            u32_alias *o = (u32_alias *)&out[x];
            o[0] = pal2[(q >> 14) & 15]; o[1] = pal2[(q >> 10) & 15];
            o[2] = pal2[(q >> 6) & 15];  o[3] = pal2[(q >> 2) & 15];
            if (need_bg) {
                u16_alias *b = (u16_alias *)&lb[x];
                b[0] = lb2[(q >> 14) & 15]; b[1] = lb2[(q >> 10) & 15];
                b[2] = lb2[(q >> 6) & 15];  b[3] = lb2[(q >> 2) & 15];
            }
            x += 8;
        }
    } else {
        while (x + 8 <= x1) {
            q = NEXT_PAT();
            u32_alias *o = (u32_alias *)&out[x];
            o[0] = pal2[(q >> 12) & 15]; o[1] = pal2[(q >> 8) & 15];
            o[2] = pal2[(q >> 4) & 15];  o[3] = pal2[q & 15];
            if (need_bg) {
                u16_alias *b = (u16_alias *)&lb[x];
                b[0] = lb2[(q >> 12) & 15]; b[1] = lb2[(q >> 8) & 15];
                b[2] = lb2[(q >> 4) & 15];  b[3] = lb2[q & 15];
            }
            x += 8;
        }
    }
    /* rest of the line */
    while (x < x1) {
        if (!qn) { q = NEXT_PAT(); qn = 8; }
        EMIT1();
    }
#undef NEXT_PAT
#undef EMIT1
}

/* CGB background/window: like draw_tiles_dmg, but every tile has its own
 * palette, bank, flips and priority. When tiles start at an odd x, the first
 * pixel pair of a tile combines the last pixel of the previous tile (cp, lp)
 * with its first pixel and is assembled by hand; the other three pairs come
 * from the tile's palette pair table. */
static void draw_tiles_cgb(gb_t *g, uint16_t *restrict out, int x, int x1, uint16_t map, int sx, int sy, bool need_bg) {
    bool unsigned_idx = g->io[0x40] & 0x10;
    int fy = sy & 7;
    int rowoff = map + ((sy >> 3) & 31) * 32;
    const uint8_t *maprow = &g->vram[0][rowoff], *attrrow = &g->vram[1][rowoff];
    uint8_t *restrict lb = g->line_bg;
    int tx = (sx >> 3) & 31;
    uint32_t q;                       /* pattern of the current tile */
    const uint16_t *pal;              /* its palette */
    const uint32_t *pal2;             /* its pixel pair table */
    uint8_t prio;                     /* 0x80 if BG has priority over sprites */
#define NEXT_TILE() do { uint8_t t_ = maprow[tx], a_ = attrrow[tx]; tx = (tx + 1) & 31; \
    int r_ = (a_ & 0x40) ? 7 - fy : fy; \
    const uint8_t *tb_ = &g->vram[(a_ >> 3) & 1][(unsigned_idx ? t_ * 16 : 0x1000 + (int8_t)t_ * 16) + r_ * 2]; \
    q = tile_pattern(g, tb_[0], tb_[1], a_ & 0x20); \
    pal = &g->bgcol[(a_ & 7) * 4]; pal2 = g->bg_cpal2[a_ & 7]; prio = a_ & 0x80; } while (0)
#define EMIT1() do { unsigned ci_ = (q >> (2 * --qn)) & 3; out[x] = pal[ci_]; \
    if (need_bg) lb[x] = (uint8_t)(ci_ | prio); \
    x++; } while (0)

    NEXT_TILE();
    int qn = 8 - (sx & 7);
    int keep = (x + qn) & 1;
    while (qn > keep && x < x1) EMIT1();
    if (qn) {
        /* one pixel of the previous tile is pending */
        uint16_t cp = pal[q & 3];
        uint8_t lp = (uint8_t)((q & 3) | prio);
        while (x + 8 <= x1) {
            NEXT_TILE();
            u32_alias *o = (u32_alias *)&out[x];
            o[0] = PAIR(cp, pal[q >> 14], 16); o[1] = pal2[(q >> 10) & 15];
            o[2] = pal2[(q >> 6) & 15];        o[3] = pal2[(q >> 2) & 15];
            if (need_bg) {
                u16_alias *b = (u16_alias *)&lb[x];
                uint16_t pp = prio ? 0x8080 : 0;
                b[0] = (uint16_t)PAIR(lp, (q >> 14) | prio, 8); b[1] = lb2[(q >> 10) & 15] | pp;
                b[2] = lb2[(q >> 6) & 15] | pp;               b[3] = lb2[(q >> 2) & 15] | pp;
            }
            cp = pal[q & 3];
            lp = (uint8_t)((q & 3) | prio);
            x += 8;
        }
        if (x < x1) {
            out[x] = cp;
            if (need_bg) lb[x] = lp;
            x++;
        }
        qn = 0;
    } else {
        while (x + 8 <= x1) {
            NEXT_TILE();
            u32_alias *o = (u32_alias *)&out[x];
            o[0] = pal2[(q >> 12) & 15]; o[1] = pal2[(q >> 8) & 15];
            o[2] = pal2[(q >> 4) & 15];  o[3] = pal2[q & 15];
            if (need_bg) {
                u16_alias *b = (u16_alias *)&lb[x];
                uint16_t pp = prio ? 0x8080 : 0;
                b[0] = lb2[(q >> 12) & 15] | pp; b[1] = lb2[(q >> 8) & 15] | pp;
                b[2] = lb2[(q >> 4) & 15] | pp;  b[3] = lb2[q & 15] | pp;
            }
            x += 8;
        }
    }
    while (x < x1) {
        if (!qn) { NEXT_TILE(); qn = 8; }
        EMIT1();
    }
#undef NEXT_TILE
#undef EMIT1
}

static void draw_tiles(gb_t *g, uint16_t *restrict out, int x, int x1, uint16_t map, int sx, int sy, bool need_bg) {
    if (!((uintptr_t)out & 3)) {
        if (g->cgb) draw_tiles_cgb(g, out, x, x1, map, sx, sy, need_bg);
        else draw_tiles_dmg(g, out, x, x1, map, sx, sy, need_bg);
        return;
    }
    uint8_t lcdc = g->io[0x40];
    bool unsigned_idx = lcdc & 0x10;
    int fy = sy & 7;
    const uint8_t *maprow = &g->vram[0][map + ((sy >> 3) & 31) * 32];
    const uint8_t *attrrow = &g->vram[1][map + ((sy >> 3) & 31) * 32];
    uint8_t *restrict lb = g->line_bg;
    uint16_t dmgpal[4];
    if (!g->cgb) {
        uint8_t bgp = g->io[0x47];
        for (int i = 0; i < 4; i++) dmgpal[i] = g->dmg_pal[(bgp >> (i * 2)) & 3];
    }
    while (x < x1) {
        int tx = (sx >> 3) & 31;
        uint8_t tile = maprow[tx];
        uint8_t attr = g->cgb ? attrrow[tx] : 0;
        int row = (attr & 0x40) ? 7 - fy : fy;
        uint16_t taddr = unsigned_idx ? tile * 16 : (uint16_t)(0x1000 + (int8_t)tile * 16);
        const uint8_t *tb = &g->vram[(attr >> 3) & 1][taddr + row * 2];
        uint32_t pat = tile_pattern(g, tb[0], tb[1], attr & 0x20);
        const uint16_t *restrict pal = g->cgb ? &g->bgcol[(attr & 7) * 4] : dmgpal;
        uint8_t prio = attr & 0x80;
        int px = sx & 7, n = 8 - px;
        if (n > x1 - x) n = x1 - x;
        if (n == 8) {
            PX(0); PX(1); PX(2); PX(3); PX(4); PX(5); PX(6); PX(7);
            if (need_bg) { BGI(0); BGI(1); BGI(2); BGI(3); BGI(4); BGI(5); BGI(6); BGI(7); }
        } else {
            pat <<= 2 * px;
            for (int k = 0; k < n; k++) {
                PX(k);
                if (need_bg) BGI(k);
            }
        }
        x += n; sx += n;
    }
}

static void render_line(gb_t *g) {
    uint8_t lcdc = g->io[0x40];
    int ly = g->ly;
    int wx = g->io[0x4B] - 7, wy = g->io[0x4A];
    bool win = (lcdc & 0x20) && wy <= ly && wx < GB_W && (g->cgb || (lcdc & 1));

    if (g->skip_render || !g->fb || (g->interlace && (ly & 1) != g->field)) {
        if (win) g->wly++;
        return;
    }
    uint16_t *out = g->fb + ly * g->fb_stride;
    cache_create_row(out);
    if (g->bgpal_dirty) bgpal_flush(g);

    /* sprite selection first: BG priority info is only needed with sprites */
    int idx[10] UNINIT, n = 0;
    int h = (lcdc & 4) ? 16 : 8;
    if (sl_on) {
        n = sl_n[ly];
        for (int i = 0; i < n; i++) idx[i] = sl_idx[ly][i];
    } else if (lcdc & 2) {
        /* sprite top y = o[0] - 16; on this line if y <= ly < y + h */
        unsigned l16 = (unsigned)ly + 16;
        for (const uint8_t *o = g->oam; o < g->oam + 160; o += 4)
            if (__builtin_expect(l16 - o[0] < (unsigned)h, 0)) {
                idx[n++] = (int)(o - g->oam) >> 2;
                if (n == 10) break;
            }
    }

    if (g->cgb || (lcdc & 1)) {
        int bgend = win ? (wx < 0 ? 0 : wx) : GB_W;
        uint16_t bgmap = (lcdc & 0x08) ? 0x1C00 : 0x1800;
        if (bgend > 0)
            draw_tiles(g, out, 0, bgend, bgmap, g->io[0x43], (g->io[0x42] + ly) & 0xFF, n > 0);
        if (win) {
            uint16_t wmap = (lcdc & 0x40) ? 0x1C00 : 0x1800;
            draw_tiles(g, out, bgend, GB_W, wmap, bgend - wx, g->wly, n > 0);
            g->wly++;
        }
    } else {
        uint16_t c = g->dmg_pal[0];
        for (int x = 0; x < GB_W; x++) out[x] = c;
        if (n) memset(g->line_bg, 0, GB_W);
    }
    if (!n) return;

    if (!g->cgb) { /* DMG: lower X wins, then lower OAM index */
        for (int i = 1; i < n; i++) {
            int t = idx[i], j = i - 1;
            while (j >= 0 && g->oam[idx[j] * 4 + 1] > g->oam[t * 4 + 1]) { idx[j + 1] = idx[j]; j--; }
            idx[j + 1] = t;
        }
    }
    uint8_t owned[GB_W + 16] UNINIT;   /* +8 margin each side: no bounds checks per pixel */
    memset(owned, 0, sizeof owned);
    owned[0] = 0;
    bool bg_master = lcdc & 1;
    uint16_t obp[2][4] UNINIT;
    if (!g->cgb) {
        for (int i = 0; i < 4; i++) {
            obp[0][i] = g->dmg_pal[(g->io[0x48] >> (i * 2)) & 3];
            obp[1][i] = g->dmg_pal[(g->io[0x49] >> (i * 2)) & 3];
        }
    }
    for (int k = 0; k < n; k++) {
        const uint8_t *o = &g->oam[idx[k] * 4];
        int sy = o[0] - 16, sx = o[1] - 8;
        if (sx <= -8 || sx >= GB_W) continue;
        uint8_t tile = o[2], attr = o[3];
        int row = ly - sy;
        if (attr & 0x40) row = h - 1 - row;
        if (h == 16) tile &= 0xFE;
        int bank = g->cgb ? (attr >> 3) & 1 : 0;
        const uint8_t *tb = &g->vram[bank][tile * 16 + row * 2];
        if (!(tb[0] | tb[1])) continue;   /* fully transparent row */
        uint32_t pat = tile_pattern(g, tb[0], tb[1], attr & 0x20);
        const uint16_t *restrict pal = g->cgb ? &g->objcol[(attr & 7) * 4] : obp[(attr >> 4) & 1];
        /* sprite pixel hidden when BG colour != 0 and (bg & pm) != 0:
         * pm = 0xFF if this sprite is behind BG, 0x80 = CGB per-tile BG priority
         * (never set on DMG), 0 when CGB master priority is off */
        uint8_t pm = (g->cgb && !bg_master) ? 0 : ((attr & 0x80) ? 0xFF : 0x80);
        int p0 = sx < 0 ? -sx : 0, p1 = sx > GB_W - 8 ? GB_W - sx : 8;
        uint8_t *restrict ow = &owned[8];   /* indexed with the screen x */
        const uint8_t *restrict bgl = g->line_bg;
        if (p0 == 0 && p1 == 8) {   /* fully visible: unrolled, constant shifts */
            ow += sx; bgl += sx;
            uint16_t *restrict o2 = &out[sx];
#define SPX(k) do { int ci_ = (pat >> (14 - 2 * (k))) & 3; \
            if (ci_ && !ow[k]) { ow[k] = 1; uint8_t bg_ = bgl[k]; \
                if (!((bg_ & 3) && (bg_ & pm))) o2[k] = pal[ci_]; } } while (0)
            SPX(0); SPX(1); SPX(2); SPX(3); SPX(4); SPX(5); SPX(6); SPX(7);
#undef SPX
            continue;
        }
        pat <<= 2 * p0;
        for (int px = sx + p0; px < sx + p1; px++, pat <<= 2) {
            int ci = (pat >> 14) & 3;
            if (!ci || ow[px]) continue;
            ow[px] = 1;
            uint8_t bg = bgl[px];
            if ((bg & 3) && (bg & pm)) continue;
            out[px] = pal[ci];
        }
    }
}

/* keeps the code from here on where it was before render_line shrank */
TEXT_AT(12448);
static void ppu_tick(gb_t *g, int dots) {
    if (!(g->io[0x40] & 0x80)) {
        g->lcd_off_clock += dots;
        if (g->lcd_off_clock >= GB_CYCLES_PER_FRAME) {
            g->lcd_off_clock -= GB_CYCLES_PER_FRAME;
            g->frame_done = true;
        }
        return;
    }
    g->ppu_clock += dots;
    for (;;) {
        switch (g->ppu_mode) {
        case 2:
            if (g->ppu_clock < 80) return;
            g->ppu_clock -= 80;
            g->ppu_mode = 3;
            if (g->skip_render || !g->fb) render_line(g);
            else { if (!defer_n) defer_first = (uint8_t)g->ly; defer_n++; }
            break;
        case 3:
            if (g->ppu_clock < 172) return;
            g->ppu_clock -= 172;
            g->ppu_mode = 0;
            if (g->hdma_len > 0) {
                if (defer_n) render_flush(g);
                hdma_block(g);
                if (--g->hdma_len == 0) g->hdma_len = -1;
            }
            stat_update(g);
            break;
        case 0:
            if (g->ppu_clock < 204) return;
            g->ppu_clock -= 204;
            g->ly++;
            if (g->ly == 144) {
                if (defer_n) render_flush(g);
                g->ppu_mode = 1;
                IF |= 1;
                g->frame_done = true;
            } else {
                g->ppu_mode = 2;
            }
            stat_update(g);
            break;
        case 1:
            if (g->ppu_clock < 456) return;
            g->ppu_clock -= 456;
            g->ly++;
            if (g->ly == 154) { g->ly = 0; g->wly = 0; g->ppu_mode = 2; }
            stat_update(g);
            break;
        }
    }
}

/* Dots until the next PPU state change that has to happen on time: one the
 * CPU cannot see happen without syncing first. Every IO access syncs (so
 * STAT and LY are always read up to date), so only these need an event:
 * a change that can raise a STAT interrupt (stat_dots_left), an HDMA block at mode 0,
 * VBlank, and drawing the first line of a frame. The other lines are drawn
 * late, in batches, by the next sync: everything they depend on syncs first
 * when written (IO registers, and VRAM/OAM through render_due, see
 * schedule). Keeps the interpreter and the renderer out of each other's
 * cache. The rest is done in passing by the next ppu_tick. */
static int stat_dots_left(gb_t *g, int ev);

static int ppu_dots_left(gb_t *g) {
    if (!(g->io[0x40] & 0x80)) return GB_CYCLES_PER_FRAME - (int)g->lcd_off_clock;
    /* position in the line (mode 2: 0-79, mode 3: 80-251, mode 0: 252-455)
     * and in the frame (70224 dots, VBlank from line 144) */
    static const int base[4] = {252, 0, 0, 80};
    int ly = g->ly, off = base[g->ppu_mode] + g->ppu_clock, pos = ly * 456 + off;
    int to_frame = 154 * 456 - pos;
    int ev = ly < 144 ? 144 * 456 - pos : to_frame + 144 * 456;   /* VBlank */
#define AT_LINE_OFFSET(t) (ly < 144 && off < (t) ? (t) - off : ly < 143 ? 456 - off + (t) : to_frame + (t))
    if (g->fb && !g->skip_render && ly >= 144 && to_frame + 80 < ev) ev = to_frame + 80;
    if (g->hdma_len > 0) { int d = AT_LINE_OFFSET(252); if (d < ev) ev = d; }
#undef AT_LINE_OFFSET
    if (g->io[0x41] & 0x78) ev = stat_dots_left(g, ev);
    return ev;
}

/* CPU cycles until the next line is drawn (from the start of a visible line
 * to its mode 3); VRAM/OAM writes after that sync first */
static void render_schedule(gb_t *g) {
    bool lazy = g->fb && !g->skip_render && (g->io[0x40] & 0x80) && g->ly < 144;
    int32_t due = INT32_MAX;
    if (lazy) {
        static const int base[4] = {252, 0, 0, 80};
        int off = base[g->ppu_mode] + g->ppu_clock;
        if (off < 80) due = 80 - off;
        else if (g->ly < 143) due = 456 - off + 80;
        if (due != INT32_MAX && g->double_speed) due *= 2;
    }
    g->render_due = due;
    if (lazy != g->vram_lazy) { g->vram_lazy = lazy; update_map(g); }
}

/* ======================================================================
 * APU
 * ==================================================================== */
static const uint8_t duty_tab[4][8] = {
    {0,0,0,0,0,0,0,1}, {1,0,0,0,0,0,0,1}, {1,0,0,0,0,1,1,1}, {0,1,1,1,1,1,1,0},
};

static inline int chan_period(gb_t *g, int n) {
    gb_chan_t *c = &g->ch[n];
    if (n < 2) return (2048 - c->freq) * 4;
    if (n == 2) return (2048 - c->freq) * 2;
    uint8_t nr43 = g->io[0x22];
    int r = nr43 & 7, s = nr43 >> 4;
    int div = r ? r * 16 : 8;
    return div << s;
}

static int sweep_calc(gb_chan_t *c) {
    int d = c->sweep_shadow >> c->sweep_shift;
    int f = c->sweep_dir ? c->sweep_shadow - d : c->sweep_shadow + d;
    if (c->sweep_dir) c->sweep_neg = true;
    if (f > 2047) c->on = false;
    return f;
}

static void chan_trigger(gb_t *g, int n) {
    gb_chan_t *c = &g->ch[n];
    static const uint8_t envreg[4] = {0x12, 0x17, 0, 0x21};
    c->on = c->dac;
    if (c->length == 0) c->length = (n == 2) ? 256 : 64;
    c->timer = chan_period(g, n);
    if (n != 2) {
        uint8_t e = g->io[envreg[n]];
        c->volume = e >> 4;
        c->env_dir = (e >> 3) & 1;
        c->env_period = e & 7;
        c->env_timer = c->env_period;
    }
    if (n == 2) c->pos = 0;
    if (n == 3) c->lfsr = 0x7FFF;
    if (n == 0) {
        c->sweep_shadow = c->freq;
        c->sweep_timer = c->sweep_period ? c->sweep_period : 8;
        c->sweep_en = c->sweep_period || c->sweep_shift;
        c->sweep_neg = false;
        if (c->sweep_shift) sweep_calc(c);
    }
}

static void frame_seq(gb_t *g) {
    int s = g->fs_step;
    if (!(s & 1)) {
        for (int i = 0; i < 4; i++) {
            gb_chan_t *c = &g->ch[i];
            if (c->length_en && c->length > 0 && --c->length == 0) c->on = false;
        }
    }
    if (s == 2 || s == 6) {
        gb_chan_t *c = &g->ch[0];
        if (--c->sweep_timer <= 0) {
            c->sweep_timer = c->sweep_period ? c->sweep_period : 8;
            if (c->sweep_en && c->sweep_period) {
                int f = sweep_calc(c);
                if (f <= 2047 && c->sweep_shift) {
                    c->sweep_shadow = c->freq = f;
                    sweep_calc(c);
                }
            }
        }
    }
    if (s == 7) {
        for (int i = 0; i < 4; i++) {
            if (i == 2) continue;
            gb_chan_t *c = &g->ch[i];
            if (c->env_period && --c->env_timer <= 0) {
                c->env_timer = c->env_period;
                if (c->env_dir && c->volume < 15) c->volume++;
                else if (!c->env_dir && c->volume > 0) c->volume--;
            }
        }
    }
    g->fs_step = (s + 1) & 7;
}

/* The channel loops are unrolled so that every switch on the channel number
 * folds away; apu_advance/apu_emit run once per output sample. */
static void apu_advance(gb_t *g, int cyc) {
    g->fs_timer -= cyc;
    while (g->fs_timer <= 0) { g->fs_timer += 8192; frame_seq(g); }
#ifdef GB_NO_AUDIO
    /* no sound output: the waveform positions are never heard. Length,
     * sweep and envelope above still run, the status in NR52 stays exact */
    return;
#endif
#pragma GCC unroll 4
    for (int n = 0; n < 4; n++) {
        gb_chan_t *c = &g->ch[n];
        if (!c->on) continue;
        c->timer -= cyc;
        if (c->timer > 0) continue;
        int p = chan_period(g, n);
        if (n < 3) {
            /* usually a single step per sample: avoid the division (37 cycles) */
            int steps = c->timer + p > 0 ? 1 : 1 + (-c->timer) / p;
            c->timer += steps * p;
            c->pos = (c->pos + steps) & (n < 2 ? 7 : 31);
        } else {
            bool w7 = g->io[0x22] & 8;
            while (c->timer <= 0) {
                c->timer += p;
                uint16_t x = (c->lfsr ^ (c->lfsr >> 1)) & 1;
                c->lfsr = (c->lfsr >> 1) | (x << 14);
                if (w7) c->lfsr = (c->lfsr & ~0x40) | (x << 6);
            }
        }
    }
}

static inline __attribute__((always_inline)) int chan_out(gb_t *g, int n) {
    gb_chan_t *c = &g->ch[n];
    if (!c->dac) return 0;
    int v = 0;
    if (c->on) {
        switch (n) {
        case 0: case 1: v = duty_tab[c->duty][c->pos] ? c->volume : 0; break;
        case 2: {
            int s = g->wave[c->pos >> 1];
            s = (c->pos & 1) ? (s & 0xF) : (s >> 4);
            v = c->wave_shift ? s >> (c->wave_shift - 1) : 0;
            break;
        }
        case 3: v = (c->lfsr & 1) ? 0 : c->volume; break;
        }
    }
    return v * 2 - 15;
}

static void apu_emit(gb_t *g) {
    int l = 0, r = 0;
    if (g->apu_on) {
        uint8_t nr51 = g->io[0x25];
#pragma GCC unroll 4
        for (int n = 0; n < 4; n++) {
            int v = chan_out(g, n);
            if (nr51 & (0x10 << n)) l += v;
            if (nr51 & (0x01 << n)) r += v;
        }
        l *= ((g->io[0x24] >> 4) & 7) + 1;
        r *= (g->io[0x24] & 7) + 1;
    }
    /* scale to ~int16 and remove DC with a simple high-pass filter */
    int32_t il = l * 60 << 8, ir = r * 60 << 8;
    if (g->mono) { il = ir = (l + r) * 60 << 7; g->hp_r = g->hp_l; }
    int32_t ol = il - g->hp_l, or_ = ir - g->hp_r;
    g->hp_l = il - ((ol * 255) >> 8);
    g->hp_r = ir - ((or_ * 255) >> 8);
    ol >>= 8; or_ >>= 8;
    ol = ol > 32767 ? 32767 : ol < -32768 ? -32768 : ol;
    or_ = or_ > 32767 ? 32767 : or_ < -32768 ? -32768 : or_;
    if (g->abuf && (g->abuf_w - g->abuf_r) < g->abuf_len) {
        uint32_t i = (g->abuf_w & (g->abuf_len - 1)) * 2;
        g->abuf[i] = (int16_t)ol;
        g->abuf[i + 1] = (int16_t)or_;
        g->abuf_w++;
    }
}

static void apu_run(gb_t *g, uint32_t *pendp);

static void apu_sync(gb_t *g) {
    uint32_t pend = g->apu_pending;
    g->apu_pending = 0;
    if (!g->sample_rate) { if (g->apu_on) apu_advance(g, (int)pend); return; }
    /* fixed-point stepping: no division per sample (DIV = 37 cycles on VR4300) */
    while (pend) {
        uint32_t need = (uint32_t)(g->smp_left + 0xFFFF) >> 16;
        if (need > pend) {
            if (g->apu_on) apu_advance(g, (int)pend);
            g->smp_left -= (int32_t)(pend << 16);
            break;
        }
        /* until the next frame sequencer step nothing changes but the
         * waveform positions: synthesise in one go */
        if (g->apu_on && g->fs_timer > (int32_t)need) { apu_run(g, &pend); continue; }
        if (g->apu_on && need) apu_advance(g, (int)need);
        pend -= need;
        g->smp_left -= (int32_t)(need << 16);
        apu_emit(g);
        g->smp_left += g->smp_step;
    }
}

static void audio_timing(gb_t *g) {
    g->smp_step = g->sample_rate ? (int32_t)(((uint64_t)GB_CLOCK << 16) / g->sample_rate) : 0;
    g->smp_left = g->smp_step;
}

static void apu_write(gb_t *g, uint8_t r, uint8_t v) {
    apu_sync(g);
    if (r >= 0x30) { g->wave[r - 0x30] = v; return; }
    if (!g->apu_on && r != 0x26) {
        /* DMG: length counters stay writable while the APU is powered off */
        if (!g->cgb) {
            if (r == 0x11 || r == 0x16) g->ch[r == 0x11 ? 0 : 1].length = 64 - (v & 63);
            else if (r == 0x1B) g->ch[2].length = 256 - v;
            else if (r == 0x20) g->ch[3].length = 64 - (v & 63);
        }
        return;
    }
    g->io[r] = v;
    gb_chan_t *c;
    switch (r) {
    case 0x10: c = &g->ch[0];
        if (c->sweep_dir && !(v & 8) && c->sweep_neg) c->on = false;
        c->sweep_period = (v >> 4) & 7; c->sweep_dir = (v >> 3) & 1; c->sweep_shift = v & 7; break;
    case 0x11: case 0x16: c = &g->ch[r == 0x11 ? 0 : 1];
        c->duty = v >> 6; c->length = 64 - (v & 63); break;
    case 0x12: case 0x17: case 0x21: c = &g->ch[r == 0x12 ? 0 : r == 0x17 ? 1 : 3];
        c->dac = (v & 0xF8) != 0; if (!c->dac) c->on = false; break;
    case 0x13: case 0x18: case 0x1D: c = &g->ch[r == 0x13 ? 0 : r == 0x18 ? 1 : 2];
        c->freq = (c->freq & 0x700) | v; break;
    case 0x14: case 0x19: case 0x1E: case 0x23: {
        int n = r == 0x14 ? 0 : r == 0x19 ? 1 : r == 0x1E ? 2 : 3;
        c = &g->ch[n];
        if (n < 3) c->freq = (c->freq & 0xFF) | ((v & 7) << 8);
        bool was_en = c->length_en;
        c->length_en = v & 0x40;
        /* extra length clock when enabling during a step that won't clock length */
        bool no_len_next = g->fs_step & 1;
        if (no_len_next && !was_en && c->length_en && c->length > 0)
            if (--c->length == 0 && !(v & 0x80)) c->on = false;
        if (v & 0x80) {
            bool reload = c->length == 0;
            chan_trigger(g, n);
            if (reload && c->length_en && no_len_next) c->length--;
        }
        break;
    }
    case 0x1A: c = &g->ch[2]; c->dac = v & 0x80; if (!c->dac) c->on = false; break;
    case 0x1B: g->ch[2].length = 256 - v; break;
    case 0x1C: g->ch[2].wave_shift = (v >> 5) & 3; break;
    case 0x20: g->ch[3].length = 64 - (v & 63); break;
    case 0x26: {
        bool on = v & 0x80;
        if (!on && g->apu_on) {
            for (int i = 0x10; i < 0x26; i++) g->io[i] = 0;
            for (int i = 0; i < 4; i++) {
                gb_chan_t *k = &g->ch[i];
                int len = k->length;
                uint16_t lfsr = k->lfsr;
                memset(k, 0, sizeof *k);
                k->lfsr = lfsr;
                if (!g->cgb) k->length = len;
            }
        }
        if (on && !g->apu_on) { g->fs_step = 0; g->fs_timer = 8192; }
        g->apu_on = on;
        break;
    }
    }
}

uint32_t gb_audio_available(gb_t *g) { return g->abuf_w - g->abuf_r; }

uint32_t gb_audio_read(gb_t *g, int16_t *dst, uint32_t frames) {
    /* at most two blocks: up to the end of the ring, then from its start */
    uint32_t r = g->abuf_r, n = g->abuf_w - r;
    if (n > frames) n = frames;
    if (!n) return 0;
    uint32_t i = r & (g->abuf_len - 1), first = g->abuf_len - i;
    if (first > n) first = n;
    memcpy(dst, &g->abuf[i * 2], first * 4);
    if (n > first) memcpy(dst + first * 2, g->abuf, (n - first) * 4);
    g->abuf_r = r + n;
    return n;
}

/* ======================================================================
 * CPU (SM83)
 * The CPU registers live in local variables while the interpreter runs, so
 * the compiler keeps them in MIPS registers. The LD/ALU cases were generated
 * from the original reference interpreter.
 * ==================================================================== */
/* Memory access inside cpu_run. The fast path is a page-table lookup. The
 * slow path (IO, cartridge RAM/MBC, OAM, HRAM) may bring the hardware up to
 * date, so the cycle counter goes back to g first; afterwards it is
 * reloaded and the interrupt state is re-checked (an IO access can
 * raise an interrupt or write IE/IF). */
#define CPU_RELOAD() do { pend = g->pending; chk = true; } while (0)
#define RD(a_) ({ uint16_t ra_ = (uint16_t)(a_); const uint8_t *rp_ = g->rmap[ra_ >> 12]; uint8_t rv_; \
    if (__builtin_expect(rp_ != NULL, 1)) rv_ = rp_[ra_ & 0xFFF]; \
    else { g->pending = pend; rv_ = rd_slow(g, ra_); CPU_RELOAD(); } rv_; })
#define WR(a_, v_) do { uint16_t wa_ = (uint16_t)(a_); uint8_t wv_ = (uint8_t)(v_); uint8_t *wp_ = g->wmap[wa_ >> 12]; \
    if (__builtin_expect(wp_ != NULL, 1)) wp_[wa_ & 0xFFF] = wv_; \
    else { g->pending = pend; wr_slow(g, wa_, wv_); CPU_RELOAD(); } } while (0)
/* the opcode cases below also call rd()/wr() directly */
#define rd(g_, a_) RD(a_)
#define wr(g_, a_, v_) WR(a_, v_)
#define rBC ((uint16_t)((B << 8) | C))
#define rDE ((uint16_t)((D << 8) | E))
#define rHL ((uint16_t)((H << 8) | L))
#define SETBC(v) do { uint16_t v_ = (uint16_t)(v); B = v_ >> 8; C = (uint8_t)v_; } while (0)
#define SETDE(v) do { uint16_t v_ = (uint16_t)(v); D = v_ >> 8; E = (uint8_t)v_; } while (0)
#define SETHL(v) do { uint16_t v_ = (uint16_t)(v); H = v_ >> 8; L = (uint8_t)v_; } while (0)
/* the interpreter stays at its I-cache position when the code above
 * shrinks (GB_NO_AUDIO) */
TEXT_AT(288);
/* ldh to HRAM (FF80-FFFE, plain memory) skips the slow path. */
/* Opcodes: through the page the PC is on (fetch_mem[addr], fetch_page = its
 * first address), saving the page-table lookup. Globals rather than locals
 * and the page change in a function of its own: cpu_run has no registers to
 * spare, and the compiler then keeps them where they were. */
static __attribute__((noinline)) int fetch_miss(gb_t *g, uint16_t a) {
    const uint8_t *p = g->rmap[a >> 12];
    if (!p) return -1;   /* IO / HRAM page: through RD */
    fetch_page = a & 0xF000;
    fetch_mem = p - fetch_page;
    return p[a & 0xFFF];
}
#define FETCH(a_) ({ uint16_t fa_ = (uint16_t)(a_); uint8_t fv_; \
    if (__builtin_expect((fa_ & 0xF000) == fetch_page, 1)) fv_ = fetch_mem[fa_]; \
    else { int fm_ = fetch_miss(g, fa_); fv_ = fm_ >= 0 ? (uint8_t)fm_ : RD(fa_); } fv_; })
#define IMM8() RD(PC++)
#define IMM16() ({ uint16_t lo_ = RD(PC); uint16_t hi_ = RD(PC + 1); PC += 2; (uint16_t)(lo_ | (hi_ << 8)); })
#define PUSH(v) do { uint16_t pv_ = (uint16_t)(v); SP--; WR(SP, pv_ >> 8); SP--; WR(SP, pv_); } while (0)
#define POP() ({ uint16_t lo_ = RD(SP); SP++; uint16_t hi_ = RD(SP); SP++; (uint16_t)(lo_ | (hi_ << 8)); })
#define CARRY ((F & FC) ? 1 : 0)
#define ADD8(v, cin) do { int v_ = (v), c_ = (cin), r_ = A + v_ + c_; \
    F = (uint8_t)(((r_ & 0xFF) ? 0 : FZ) | (((A & 0xF) + (v_ & 0xF) + c_) > 0xF ? FH : 0) | (r_ > 0xFF ? FC : 0)); A = (uint8_t)r_; } while (0)
#define SUB8(v, cin, store) do { int v_ = (v), c_ = (cin), r_ = A - v_ - c_; \
    F = (uint8_t)(((r_ & 0xFF) ? 0 : FZ) | FN | (((A & 0xF) - (v_ & 0xF) - c_) < 0 ? FH : 0) | (r_ < 0 ? FC : 0)); if (store) A = (uint8_t)r_; } while (0)
#define ALU(op_, v) do { uint8_t av_ = (v); switch (op_) { \
    case 0: ADD8(av_, 0); break; case 1: ADD8(av_, CARRY); break; \
    case 2: SUB8(av_, 0, 1); break; case 3: SUB8(av_, CARRY, 1); break; \
    case 4: A &= av_; F = (uint8_t)((A ? 0 : FZ) | FH); break; \
    case 5: A ^= av_; F = A ? 0 : FZ; break; \
    case 6: A |= av_; F = A ? 0 : FZ; break; \
    default: SUB8(av_, 0, 0); break; } } while (0)
#define INC8(v) ({ uint8_t iv_ = (v), ir_ = (uint8_t)(iv_ + 1); \
    F = (uint8_t)((F & FC) | (ir_ ? 0 : FZ) | ((iv_ & 0xF) == 0xF ? FH : 0)); ir_; })
#define DEC8(v) ({ uint8_t iv_ = (v), ir_ = (uint8_t)(iv_ - 1); \
    F = (uint8_t)((F & FC) | FN | (ir_ ? 0 : FZ) | ((iv_ & 0xF) == 0 ? FH : 0)); ir_; })
#define ADDHL(v) do { uint32_t hl_ = rHL, av_ = (v), r_ = hl_ + av_; \
    F = (uint8_t)((F & FZ) | (((hl_ & 0xFFF) + (av_ & 0xFFF)) > 0xFFF ? FH : 0) | (r_ > 0xFFFF ? FC : 0)); SETHL(r_); } while (0)
#define SPE8() ({ uint8_t e_ = IMM8(); \
    F = (uint8_t)((((SP & 0xF) + (e_ & 0xF)) > 0xF ? FH : 0) | (((SP & 0xFF) + e_) > 0xFF ? FC : 0)); (uint16_t)(SP + (int8_t)e_); })
#define CB_SET(x, r_, c_) do { (x) = (uint8_t)(r_); F = (uint8_t)(((x) ? 0 : FZ) | ((c_) ? FC : 0)); } while (0)
#define CB_RLC(x)  do { uint8_t v_ = (x); CB_SET(x, (v_ << 1) | (v_ >> 7), v_ >> 7); } while (0)
#define CB_RRC(x)  do { uint8_t v_ = (x); CB_SET(x, (v_ >> 1) | (v_ << 7), v_ & 1); } while (0)
#define CB_RL(x)   do { uint8_t v_ = (x); CB_SET(x, (v_ << 1) | CARRY, v_ >> 7); } while (0)
#define CB_RR(x)   do { uint8_t v_ = (x); CB_SET(x, (v_ >> 1) | (CARRY << 7), v_ & 1); } while (0)
#define CB_SLA(x)  do { uint8_t v_ = (x); CB_SET(x, v_ << 1, v_ >> 7); } while (0)
#define CB_SRA(x)  do { uint8_t v_ = (x); CB_SET(x, (v_ >> 1) | (v_ & 0x80), v_ & 1); } while (0)
#define CB_SWAP(x) do { uint8_t v_ = (x); CB_SET(x, (v_ >> 4) | (v_ << 4), 0); } while (0)
#define CB_SRL(x)  do { uint8_t v_ = (x); CB_SET(x, v_ >> 1, v_ & 1); } while (0)
#define CB_BIT(b, v) do { F = (uint8_t)((F & FC) | FH | (((v) & (1 << (b))) ? 0 : FZ)); } while (0)
/* taken relative jump; a short jump back may close an idle loop (see idle_len) */
#define JR_TAKEN() do { int8_t d_ = (int8_t)v; \
    uint16_t t_ = (uint16_t)(PC + d_); \
    if (__builtin_expect(d_ < 0 && d_ >= -16 && t_ != no_idle, 0)) { \
        int32_t np_ = idle_skip(g, t_, (uint16_t)(PC - 2), pend, rHL, rDE, rBC); \
        if (np_ < 0) no_idle = t_; else pend = np_; } \
    PC = t_; } while (0)

/* Idle loops. Games often wait for an interrupt by polling a flag:
 *     wait: ldh a,[flag] / cp 1 / jr nz,wait
 * Such a loop only reads WRAM/HRAM into A (by address or through HL, DE or
 * BC), tests A and branches back. Until
 * the next scheduled event nothing can change that memory (only an interrupt
 * handler can, and interrupts come from events), and every pass ends in the
 * same state as the one before. So when the branch back is taken, the whole
 * passes that end before the next event are counted instead of run, and the
 * last one runs normally: the timing stays exactly the same. Only loops in
 * ROM are recognized, so the result can be cached per ROM page. */
static struct { const uint8_t *page; uint16_t pc; uint8_t len, src; } idle_cache[8];

/* the loop whose last pass ran without an interrupt. It stays armed across
 * calls of cpu_run: between them only the hardware runs, which does not
 * write WRAM/HRAM (only a taken interrupt disarms it) */
static uint16_t idle_armed = 0xFFFF;
static bool dmg_mode;   /* see gb_set_dmg_mode */
static uint16_t no_idle = 0xFFFF;      /* last jump target found not to be an idle loop */

static int32_t idle_skip(gb_t *g, uint16_t tgt, uint16_t br, int32_t pend, uint16_t hl, uint16_t de, uint16_t bc);

/* Runs instructions until the next scheduled event (or end of frame).
 * The cycle counter lives in a register. Interrupts, HALT,
 * the EI delay and the HALT bug are only looked at when something may have
 * changed them ("chk"): on entry, after a slow memory access and after
 * EI/RETI/HALT. Nothing else can raise or enable an interrupt. */
static void cpu_run(gb_t *g) {
    uint8_t A = g->a, F = g->f, B = g->b, C = g->c, D = g->d, E = g->e, H = g->h, L = g->l;
    uint16_t SP = g->sp, PC = g->pc;
    int32_t pend = g->pending;
    bool chk = true;
    no_idle = 0xFFFF;
    while (pend < g->next_event) {
        int cyc;
        uint8_t op;
        if (chk) {
            chk = false;
            uint8_t irq = g->ie & IF & 0x1F;
            if (irq) {
                g->halted = false;
                if (g->ime) {
                    int i = 0;
                    while (!(irq & (1 << i))) i++;
                    IF &= ~(1 << i);
                    idle_armed = 0xFFFF;
                    g->ime = false;
                    g->ime_pending = false;
                    PUSH(PC);
                    PC = (uint16_t)(0x40 + i * 8);
                    pend += 20;
                    chk = true;
                    continue;
                }
            }
            if (g->halted) {
                int c2 = g->next_event - pend;
                if (c2 < 4) c2 = 4;
                pend += (c2 + 3) & ~3;
                chk = true;
                continue;
            }
            /* EI takes effect after the next instruction: check again after it */
            if (g->ime_pending) { g->ime_pending = false; g->ime = true; chk = true; }
            /* HALT bug: the byte after HALT is read twice */
            if (g->halt_bug) { g->halt_bug = false; op = RD(PC); goto exec; }
        }
        op = FETCH(PC);
        PC++;
    exec:;
        uint16_t t;
        uint8_t v;
        (void)t; (void)v;
        switch (op) {
    case 0x40: cyc = 4; break;
    case 0x41: B = C; cyc = 4; break;
    case 0x42: B = D; cyc = 4; break;
    case 0x43: B = E; cyc = 4; break;
    case 0x44: B = H; cyc = 4; break;
    case 0x45: B = L; cyc = 4; break;
    case 0x46: B = RD(rHL); cyc = 8; break;
    case 0x47: B = A; cyc = 4; break;
    case 0x48: C = B; cyc = 4; break;
    case 0x49: cyc = 4; break;
    case 0x4A: C = D; cyc = 4; break;
    case 0x4B: C = E; cyc = 4; break;
    case 0x4C: C = H; cyc = 4; break;
    case 0x4D: C = L; cyc = 4; break;
    case 0x4E: C = RD(rHL); cyc = 8; break;
    case 0x4F: C = A; cyc = 4; break;
    case 0x50: D = B; cyc = 4; break;
    case 0x51: D = C; cyc = 4; break;
    case 0x52: cyc = 4; break;
    case 0x53: D = E; cyc = 4; break;
    case 0x54: D = H; cyc = 4; break;
    case 0x55: D = L; cyc = 4; break;
    case 0x56: D = RD(rHL); cyc = 8; break;
    case 0x57: D = A; cyc = 4; break;
    case 0x58: E = B; cyc = 4; break;
    case 0x59: E = C; cyc = 4; break;
    case 0x5A: E = D; cyc = 4; break;
    case 0x5B: cyc = 4; break;
    case 0x5C: E = H; cyc = 4; break;
    case 0x5D: E = L; cyc = 4; break;
    case 0x5E: E = RD(rHL); cyc = 8; break;
    case 0x5F: E = A; cyc = 4; break;
    case 0x60: H = B; cyc = 4; break;
    case 0x61: H = C; cyc = 4; break;
    case 0x62: H = D; cyc = 4; break;
    case 0x63: H = E; cyc = 4; break;
    case 0x64: cyc = 4; break;
    case 0x65: H = L; cyc = 4; break;
    case 0x66: H = RD(rHL); cyc = 8; break;
    case 0x67: H = A; cyc = 4; break;
    case 0x68: L = B; cyc = 4; break;
    case 0x69: L = C; cyc = 4; break;
    case 0x6A: L = D; cyc = 4; break;
    case 0x6B: L = E; cyc = 4; break;
    case 0x6C: L = H; cyc = 4; break;
    case 0x6D: cyc = 4; break;
    case 0x6E: L = RD(rHL); cyc = 8; break;
    case 0x6F: L = A; cyc = 4; break;
    case 0x70: WR(rHL, B); cyc = 8; break;
    case 0x71: WR(rHL, C); cyc = 8; break;
    case 0x72: WR(rHL, D); cyc = 8; break;
    case 0x73: WR(rHL, E); cyc = 8; break;
    case 0x74: WR(rHL, H); cyc = 8; break;
    case 0x75: WR(rHL, L); cyc = 8; break;
    case 0x76: /* HALT */
        if (!g->ime && (g->ie & IF & 0x1F)) g->halt_bug = true; else g->halted = true;
        chk = true; cyc = 4; break;
    case 0x77: WR(rHL, A); cyc = 8; break;
    case 0x78: A = B; cyc = 4; break;
    case 0x79: A = C; cyc = 4; break;
    case 0x7A: A = D; cyc = 4; break;
    case 0x7B: A = E; cyc = 4; break;
    case 0x7C: A = H; cyc = 4; break;
    case 0x7D: A = L; cyc = 4; break;
    case 0x7E: A = RD(rHL); cyc = 8; break;
    case 0x7F: cyc = 4; break;
    case 0x80: ALU(0, B); cyc = 4; break;
    case 0x81: ALU(0, C); cyc = 4; break;
    case 0x82: ALU(0, D); cyc = 4; break;
    case 0x83: ALU(0, E); cyc = 4; break;
    case 0x84: ALU(0, H); cyc = 4; break;
    case 0x85: ALU(0, L); cyc = 4; break;
    case 0x86: ALU(0, RD(rHL)); cyc = 8; break;
    case 0x87: ALU(0, A); cyc = 4; break;
    case 0x88: ALU(1, B); cyc = 4; break;
    case 0x89: ALU(1, C); cyc = 4; break;
    case 0x8A: ALU(1, D); cyc = 4; break;
    case 0x8B: ALU(1, E); cyc = 4; break;
    case 0x8C: ALU(1, H); cyc = 4; break;
    case 0x8D: ALU(1, L); cyc = 4; break;
    case 0x8E: ALU(1, RD(rHL)); cyc = 8; break;
    case 0x8F: ALU(1, A); cyc = 4; break;
    case 0x90: ALU(2, B); cyc = 4; break;
    case 0x91: ALU(2, C); cyc = 4; break;
    case 0x92: ALU(2, D); cyc = 4; break;
    case 0x93: ALU(2, E); cyc = 4; break;
    case 0x94: ALU(2, H); cyc = 4; break;
    case 0x95: ALU(2, L); cyc = 4; break;
    case 0x96: ALU(2, RD(rHL)); cyc = 8; break;
    case 0x97: ALU(2, A); cyc = 4; break;
    case 0x98: ALU(3, B); cyc = 4; break;
    case 0x99: ALU(3, C); cyc = 4; break;
    case 0x9A: ALU(3, D); cyc = 4; break;
    case 0x9B: ALU(3, E); cyc = 4; break;
    case 0x9C: ALU(3, H); cyc = 4; break;
    case 0x9D: ALU(3, L); cyc = 4; break;
    case 0x9E: ALU(3, RD(rHL)); cyc = 8; break;
    case 0x9F: ALU(3, A); cyc = 4; break;
    case 0xA0: ALU(4, B); cyc = 4; break;
    case 0xA1: ALU(4, C); cyc = 4; break;
    case 0xA2: ALU(4, D); cyc = 4; break;
    case 0xA3: ALU(4, E); cyc = 4; break;
    case 0xA4: ALU(4, H); cyc = 4; break;
    case 0xA5: ALU(4, L); cyc = 4; break;
    case 0xA6: ALU(4, RD(rHL)); cyc = 8; break;
    case 0xA7: ALU(4, A); cyc = 4; break;
    case 0xA8: ALU(5, B); cyc = 4; break;
    case 0xA9: ALU(5, C); cyc = 4; break;
    case 0xAA: ALU(5, D); cyc = 4; break;
    case 0xAB: ALU(5, E); cyc = 4; break;
    case 0xAC: ALU(5, H); cyc = 4; break;
    case 0xAD: ALU(5, L); cyc = 4; break;
    case 0xAE: ALU(5, RD(rHL)); cyc = 8; break;
    case 0xAF: ALU(5, A); cyc = 4; break;
    case 0xB0: ALU(6, B); cyc = 4; break;
    case 0xB1: ALU(6, C); cyc = 4; break;
    case 0xB2: ALU(6, D); cyc = 4; break;
    case 0xB3: ALU(6, E); cyc = 4; break;
    case 0xB4: ALU(6, H); cyc = 4; break;
    case 0xB5: ALU(6, L); cyc = 4; break;
    case 0xB6: ALU(6, RD(rHL)); cyc = 8; break;
    case 0xB7: ALU(6, A); cyc = 4; break;
    case 0xB8: ALU(7, B); cyc = 4; break;
    case 0xB9: ALU(7, C); cyc = 4; break;
    case 0xBA: ALU(7, D); cyc = 4; break;
    case 0xBB: ALU(7, E); cyc = 4; break;
    case 0xBC: ALU(7, H); cyc = 4; break;
    case 0xBD: ALU(7, L); cyc = 4; break;
    case 0xBE: ALU(7, RD(rHL)); cyc = 8; break;
    case 0xBF: ALU(7, A); cyc = 4; break;
    case 0x00: { cyc = 4; break; }
    case 0x01: SETBC(IMM16()); { cyc = 12; break; }
    case 0x02: wr(g, rBC, A); { cyc = 8; break; }
    case 0x03: SETBC(rBC + 1); { cyc = 8; break; }
    case 0x04: B = INC8(B); { cyc = 4; break; }
    case 0x05: B = DEC8(B); { cyc = 4; break; }
    case 0x06: B = IMM8(); { cyc = 8; break; }
    case 0x07: v = A >> 7; A = (uint8_t)((A << 1) | v); F = v ? FC : 0; { cyc = 4; break; }
    case 0x08: t = IMM16(); wr(g, t, SP & 0xFF); wr(g, (uint16_t)(t + 1), SP >> 8); { cyc = 20; break; }
    case 0x09: ADDHL(rBC); { cyc = 8; break; }
    case 0x0A: A = rd(g, rBC); { cyc = 8; break; }
    case 0x0B: SETBC(rBC - 1); { cyc = 8; break; }
    case 0x0C: C = INC8(C); { cyc = 4; break; }
    case 0x0D: C = DEC8(C); { cyc = 4; break; }
    case 0x0E: C = IMM8(); { cyc = 8; break; }
    case 0x0F: v = A & 1; A = (uint8_t)((A >> 1) | (v << 7)); F = v ? FC : 0; { cyc = 4; break; }

    case 0x10: /* STOP */
        PC++;
        if (g->cgb && (g->io[0x4D] & 1)) {
            /* the cycles so far still count at the old speed */
            g->pending = pend;
            gb_sync(g);
            g->double_speed = !g->double_speed;
            g->io[0x4D] &= ~1;
            g->div = 0;
            schedule(g);
            CPU_RELOAD();
        }
        { cyc = 4; break; }
    case 0x11: SETDE(IMM16()); { cyc = 12; break; }
    case 0x12: wr(g, rDE, A); { cyc = 8; break; }
    case 0x13: SETDE(rDE + 1); { cyc = 8; break; }
    case 0x14: D = INC8(D); { cyc = 4; break; }
    case 0x15: D = DEC8(D); { cyc = 4; break; }
    case 0x16: D = IMM8(); { cyc = 8; break; }
    case 0x17: v = A >> 7; A = (uint8_t)((A << 1) | ((F & FC) ? 1 : 0)); F = v ? FC : 0; { cyc = 4; break; }
    case 0x18: v = IMM8(); goto jr;
    case 0x19: ADDHL(rDE); { cyc = 8; break; }
    case 0x1A: A = rd(g, rDE); { cyc = 8; break; }
    case 0x1B: SETDE(rDE - 1); { cyc = 8; break; }
    case 0x1C: E = INC8(E); { cyc = 4; break; }
    case 0x1D: E = DEC8(E); { cyc = 4; break; }
    case 0x1E: E = IMM8(); { cyc = 8; break; }
    case 0x1F: v = A & 1; A = (uint8_t)((A >> 1) | ((F & FC) ? 0x80 : 0)); F = v ? FC : 0; { cyc = 4; break; }

    case 0x20: v = IMM8(); if (!(F & FZ)) goto jr; { cyc = 8; break; }
    case 0x21: SETHL(IMM16()); { cyc = 12; break; }
    case 0x22: wr(g, rHL, A); SETHL(rHL + 1); { cyc = 8; break; }
    case 0x23: SETHL(rHL + 1); { cyc = 8; break; }
    case 0x24: H = INC8(H); { cyc = 4; break; }
    case 0x25: H = DEC8(H); { cyc = 4; break; }
    case 0x26: H = IMM8(); { cyc = 8; break; }
    case 0x27: {
        int a = A;
        if (!(F & FN)) {
            if ((F & FC) || a > 0x99) { a += 0x60; F |= FC; }
            if ((F & FH) || (a & 0x0F) > 0x09) a += 0x06;
        } else {
            if (F & FC) a -= 0x60;
            if (F & FH) a -= 0x06;
        }
        A = (uint8_t)a;
        F = (F & (FN | FC)) | (A ? 0 : FZ);
        { cyc = 4; break; }
    }
    case 0x28: v = IMM8(); if (F & FZ) goto jr; { cyc = 8; break; }
    case 0x29: ADDHL(rHL); { cyc = 8; break; }
    case 0x2A: A = rd(g, rHL); SETHL(rHL + 1); { cyc = 8; break; }
    case 0x2B: SETHL(rHL - 1); { cyc = 8; break; }
    case 0x2C: L = INC8(L); { cyc = 4; break; }
    case 0x2D: L = DEC8(L); { cyc = 4; break; }
    case 0x2E: L = IMM8(); { cyc = 8; break; }
    case 0x2F: A = ~A; F |= FN | FH; { cyc = 4; break; }

    case 0x30: v = IMM8(); if (!(F & FC)) goto jr; { cyc = 8; break; }
    case 0x31: SP = IMM16(); { cyc = 12; break; }
    case 0x32: wr(g, rHL, A); SETHL(rHL - 1); { cyc = 8; break; }
    case 0x33: SP++; { cyc = 8; break; }
    case 0x34: wr(g, rHL, INC8(rd(g, rHL))); { cyc = 12; break; }
    case 0x35: wr(g, rHL, DEC8(rd(g, rHL))); { cyc = 12; break; }
    case 0x36: wr(g, rHL, IMM8()); { cyc = 12; break; }
    case 0x37: F = (F & FZ) | FC; { cyc = 4; break; }
    case 0x38: v = IMM8(); if (F & FC) goto jr; { cyc = 8; break; }
    jr: JR_TAKEN(); { cyc = 12; break; }   /* all taken relative jumps */
    case 0x39: ADDHL(SP); { cyc = 8; break; }
    case 0x3A: A = rd(g, rHL); SETHL(rHL - 1); { cyc = 8; break; }
    case 0x3B: SP--; { cyc = 8; break; }
    case 0x3C: A = INC8(A); { cyc = 4; break; }
    case 0x3D: A = DEC8(A); { cyc = 4; break; }
    case 0x3E: A = IMM8(); { cyc = 8; break; }
    case 0x3F: F = (F & (FZ | FC)) ^ FC; { cyc = 4; break; }

    case 0xC0: if (!(F & FZ)) { PC = POP(); { cyc = 20; break; } } { cyc = 8; break; }
    case 0xC1: SETBC(POP()); { cyc = 12; break; }
    case 0xC2: t = IMM16(); if (!(F & FZ)) { PC = t; { cyc = 16; break; } } { cyc = 12; break; }
    case 0xC3: PC = IMM16(); { cyc = 16; break; }
    case 0xC4: t = IMM16(); if (!(F & FZ)) { PUSH(PC); PC = t; { cyc = 24; break; } } { cyc = 12; break; }
    case 0xC5: PUSH(rBC); { cyc = 16; break; }
    case 0xC6: ALU(0, IMM8()); { cyc = 8; break; }
    case 0xC8: if (F & FZ) { PC = POP(); { cyc = 20; break; } } { cyc = 8; break; }
    case 0xC9: PC = POP(); { cyc = 16; break; }
    case 0xCA: t = IMM16(); if (F & FZ) { PC = t; { cyc = 16; break; } } { cyc = 12; break; }
    case 0xCB: { /* compact: CB ops are rare, keep the I-cache footprint small */
        uint8_t cbop = IMM8();
        int r = cbop & 7, bit = (cbop >> 3) & 7;
        uint8_t x = 0;
        switch (r) {
        case 0: x = B; break;
        case 1: x = C; break;
        case 2: x = D; break;
        case 3: x = E; break;
        case 4: x = H; break;
        case 5: x = L; break;
        case 6: x = RD(rHL); break;
        case 7: x = A; break;
        }
        cyc = r == 6 ? 16 : 8;
        switch (cbop >> 6) {
        case 0:
            switch (bit) {
            case 0: CB_RLC(x); break;  case 1: CB_RRC(x); break;
            case 2: CB_RL(x); break;   case 3: CB_RR(x); break;
            case 4: CB_SLA(x); break;  case 5: CB_SRA(x); break;
            case 6: CB_SWAP(x); break; default: CB_SRL(x); break;
            }
            break;
        case 1:
            CB_BIT(bit, x);
            if (r == 6) cyc = 12;
            goto cb_done;
        case 2: x &= (uint8_t)~(1 << bit); break;
        default: x |= (uint8_t)(1 << bit); break;
        }
        switch (r) {
        case 0: B = x; break;
        case 1: C = x; break;
        case 2: D = x; break;
        case 3: E = x; break;
        case 4: H = x; break;
        case 5: L = x; break;
        case 6: WR(rHL, x); break;
        case 7: A = x; break;
        }
    cb_done:
        break;
    }
    case 0xCC: t = IMM16(); if (F & FZ) { PUSH(PC); PC = t; { cyc = 24; break; } } { cyc = 12; break; }
    case 0xCD: t = IMM16(); PUSH(PC); PC = t; { cyc = 24; break; }
    case 0xCE: ALU(1, IMM8()); { cyc = 8; break; }

    case 0xD0: if (!(F & FC)) { PC = POP(); { cyc = 20; break; } } { cyc = 8; break; }
    case 0xD1: SETDE(POP()); { cyc = 12; break; }
    case 0xD2: t = IMM16(); if (!(F & FC)) { PC = t; { cyc = 16; break; } } { cyc = 12; break; }
    case 0xD4: t = IMM16(); if (!(F & FC)) { PUSH(PC); PC = t; { cyc = 24; break; } } { cyc = 12; break; }
    case 0xD5: PUSH(rDE); { cyc = 16; break; }
    case 0xD6: ALU(2, IMM8()); { cyc = 8; break; }
    case 0xD8: if (F & FC) { PC = POP(); { cyc = 20; break; } } { cyc = 8; break; }
    case 0xD9: PC = POP(); g->ime = true; chk = true; { cyc = 16; break; }
    case 0xDA: t = IMM16(); if (F & FC) { PC = t; { cyc = 16; break; } } { cyc = 12; break; }
    case 0xDC: t = IMM16(); if (F & FC) { PUSH(PC); PC = t; { cyc = 24; break; } } { cyc = 12; break; }
    case 0xDE: ALU(3, IMM8()); { cyc = 8; break; }

    case 0xE0: v = IMM8(); if (v >= 0x80 && v != 0xFF) g->hram[v & 0x7F] = A; else wr(g, (uint16_t)(0xFF00 | v), A); { cyc = 12; break; }
    case 0xE1: SETHL(POP()); { cyc = 12; break; }
    case 0xE2: wr(g, (uint16_t)(0xFF00 | C), A); { cyc = 8; break; }
    case 0xE5: PUSH(rHL); { cyc = 16; break; }
    case 0xE6: ALU(4, IMM8()); { cyc = 8; break; }
    case 0xE8: SP = SPE8(); { cyc = 16; break; }
    case 0xE9: PC = rHL; { cyc = 4; break; }
    case 0xEA: wr(g, IMM16(), A); { cyc = 16; break; }
    case 0xEE: ALU(5, IMM8()); { cyc = 8; break; }

    case 0xF0: v = IMM8(); A = v >= 0x80 && v != 0xFF ? g->hram[v & 0x7F] : rd(g, (uint16_t)(0xFF00 | v)); { cyc = 12; break; }
    case 0xF1: t = POP(); A = t >> 8; F = t & 0xF0; { cyc = 12; break; }
    case 0xF2: A = rd(g, (uint16_t)(0xFF00 | C)); { cyc = 8; break; }
    case 0xF3: g->ime = false; g->ime_pending = false; { cyc = 4; break; }
    case 0xF5: PUSH((uint16_t)((A << 8) | F)); { cyc = 16; break; }
    case 0xF6: ALU(6, IMM8()); { cyc = 8; break; }
    case 0xF8: SETHL(SPE8()); { cyc = 12; break; }
    case 0xF9: SP = rHL; { cyc = 8; break; }
    case 0xFA: A = rd(g, IMM16()); { cyc = 16; break; }
    case 0xFB: g->ime_pending = true; chk = true; { cyc = 4; break; }
    case 0xFE: ALU(7, IMM8()); { cyc = 8; break; }

    case 0xC7: case 0xCF: case 0xD7: case 0xDF:
    case 0xE7: case 0xEF: case 0xF7: case 0xFF:
        PUSH(PC); PC = op & 0x38; { cyc = 16; break; }

    case 0xD3: case 0xDB: case 0xDD: case 0xE3: case 0xE4: case 0xEB:
    case 0xEC: case 0xED: case 0xF4: case 0xFC: case 0xFD:
        /* illegal opcode: lock up like real hardware */
        PC--;
        g->halted = true;
        g->ime = false;
        chk = true;
        { cyc = 4; break; }
    default: __builtin_unreachable();   /* all 256 opcodes have a case: no range check */
        }
        pend += cyc;
    }
    g->pending = pend;
    g->a = A; g->f = F; g->b = B; g->c = C; g->d = D; g->e = E; g->h = H; g->l = L;
    g->sp = SP; g->pc = PC;
}
#undef rd
#undef wr

/* ======================================================================
 * Public API
 * ==================================================================== */
static void tick(gb_t *g, int cyc) {
    timer_tick(g, cyc);
    int dots = g->double_speed ? cyc >> 1 : cyc;
    ppu_tick(g, dots);
    g->apu_pending += (uint32_t)dots;
    if (g->serial_timer > 0) {
        g->serial_timer -= cyc;
        if (g->serial_timer <= 0) {
            g->serial_timer = 0;
            g->io[1] = 0xFF;
            g->io[2] &= 0x7F;
            IF |= 8;
        }
    }
    if (g->has_rtc) {
        g->rtc_cycles += (uint32_t)dots;
        if (g->rtc_cycles >= GB_CLOCK) { g->rtc_cycles -= GB_CLOCK; rtc_second(g); }
    }
}

/* CPU cycles until the next thing that can raise an interrupt or end a frame */
static void schedule(gb_t *g) {
    int32_t ev = ppu_dots_left(g);
    if (g->double_speed) ev *= 2;
    if (g->io[7] & 4) {
        static const int sh[4] = {10, 4, 6, 8};
        int s = sh[g->io[7] & 3];
        uint32_t t = (((g->div >> s) + (256u - g->io[5])) << s) - g->div;
        if ((int32_t)t < ev) ev = (int32_t)t;
    }
    if (g->serial_timer > 0 && g->serial_timer < ev) ev = g->serial_timer;
    if (ev < 1) ev = 1;
    if (g->frame_done) ev = 0;   /* makes cpu_run return at once */
    g->next_event = ev;
    render_schedule(g);
}

/* bring timer/PPU/APU/serial up to the CPU's current time */
static void gb_sync(gb_t *g) {
    int32_t cyc = g->pending;
    if (cyc <= 0) return;
    g->pending = 0;
    tick(g, cyc);
    schedule(g);
}

void gb_run_frame(gb_t *g) {
    if (g->keys & ~g->prev_keys) IF |= 0x10;
    g->prev_keys = g->keys;

    g->frame_done = false;
    schedule(g);
    uint32_t total = 0, limit = GB_CYCLES_PER_FRAME * 4;
    while (!g->frame_done) {
        cpu_run(g);
        if (g->pending >= g->next_event) {
            total += (uint32_t)g->pending;
            gb_sync(g);
            if (total > limit) break;
        }
    }
    gb_sync(g);
    if (defer_n) render_flush(g);
    apu_sync(g);
}

void gb_bench_render_line(gb_t *g) { render_line(g); }
void gb_bench_apu_write(gb_t *g, uint8_t reg, uint8_t v) { apu_write(g, reg, v); }
void gb_bench_apu_sync(gb_t *g) { apu_sync(g); }

void gb_set_framebuffer(gb_t *g, uint16_t *fb, int stride) { g->fb = fb; g->fb_stride = stride; }

void gb_copy_lines(uint16_t *dst, const uint16_t *src, int stride, int parity) {
    typedef uint64_t u64_alias __attribute__((may_alias));
    for (int y = parity; y < GB_H; y += 2) {
        u64_alias *d = (u64_alias *)(dst + y * stride);
        const u64_alias *s = (const u64_alias *)(src + y * stride);
        cache_create_row(dst + y * stride);
        for (int i = 0; i < GB_W / 4; i += 4) { uint64_t a = s[i], b = s[i + 1], c = s[i + 2], e = s[i + 3]; d[i] = a; d[i + 1] = b; d[i + 2] = c; d[i + 3] = e; }
    }
}

void gb_set_audio(gb_t *g, uint32_t rate, int16_t *ring, uint32_t frames) {
#ifdef GB_NO_AUDIO
    rate = 0; ring = NULL; frames = 0;   /* built without sound: no samples */
#endif
    g->sample_rate = rate;
    g->abuf = ring;
    g->abuf_len = frames;
    g->abuf_w = g->abuf_r = 0;
    audio_timing(g);
}

void gb_reset(gb_t *g) {
    uint8_t *rom = g->rom, *sram = g->sram;
    uint32_t rs = g->rom_size, ss = g->sram_size;
    uint16_t *fb = g->fb; int st = g->fb_stride;
    uint32_t rate = g->sample_rate, alen = g->abuf_len;
    int16_t *abuf = g->abuf;
    void (*scb)(gb_t *, uint8_t) = g->serial_cb;
    uint8_t rtc[5]; memcpy(rtc, g->rtc, 5);

    memset(g, 0, sizeof *g);
    g->rom = rom; g->rom_size = rs; g->sram = sram; g->sram_size = ss;
    g->fb = fb; g->fb_stride = st; g->serial_cb = scb;
    g->sample_rate = rate; g->abuf = abuf; g->abuf_len = alen;
    memcpy(g->rtc, rtc, 5);

    g->rom_banks = rs / 0x4000;
    if (g->rom_banks < 2) g->rom_banks = 2;
    g->mbc = gb_header_mbc(rom);
    g->has_battery = header_battery(rom[0x147]);
    g->has_rtc = rom[0x147] == 0x0F || rom[0x147] == 0x10;
    /* 0x80: GBC game that also runs on the Game Boy, 0xC0: GBC only */
    g->cgb = (rom[0x143] & 0x80) && !(dmg_mode && rom[0x143] != 0xC0);
    g->rom_bank = 1;
    g->wram_bank = 1;
    idle_armed = 0xFFFF;
    bgcol_dirty = 0;
    defer_n = 0; pal_log_n = 0;
    g->hdma_len = -1;

    if (g->cgb) {
        g->a = 0x11; g->f = 0x80; g->b = 0x00; g->c = 0x00;
        g->d = 0xFF; g->e = 0x56; g->h = 0x00; g->l = 0x0D;
    } else {
        g->a = 0x01; g->f = 0xB0; g->b = 0x00; g->c = 0x13;
        g->d = 0x00; g->e = 0xD8; g->h = 0x01; g->l = 0x4D;
    }
    g->sp = 0xFFFE;
    g->pc = 0x0100;
    g->div = 0xABCC;

    g->io[0x00] = 0x30;
    g->io[0x0F] = 0x01;
    g->io[0x40] = 0x91;
    g->io[0x47] = 0xFC;
    g->io[0x48] = 0xFF;
    g->io[0x49] = 0xFF;
    g->ppu_mode = 2;
    g->render_due = INT32_MAX;

    g->apu_on = true;
    g->fs_timer = 8192;
    g->io[0x24] = 0x77;
    g->io[0x25] = 0xF3;
    g->io[0x26] = 0xF1;
    for (int i = 0; i < 4; i++) g->ch[i].lfsr = 0x7FFF;

    for (int i = 0; i < 64; i++) { g->bgpal[i] = 0xFF; g->objpal[i] = 0xFF; }
    for (int i = 0; i < 32; i++) { g->bgcol[i] = cgb_color(g->bgpal, i); g->objcol[i] = cgb_color(g->objpal, i); }
    for (int p = 0; p < 8; p++) cgb_pair_update(g, p);

    g->dmg_pal[0] = gb_rgb(28, 31, 26);
    g->dmg_pal[1] = gb_rgb(17, 24, 14);
    g->dmg_pal[2] = gb_rgb(6, 13, 10);
    g->dmg_pal[3] = gb_rgb(1, 3, 4);

    init_tables(g);
    audio_timing(g);
    update_map(g);
}

int gb_init(gb_t *g, uint8_t *rom, uint32_t rom_size, uint8_t *sram, uint32_t sram_size) {
    if (rom_size < 0x8000 || (rom_size & (rom_size - 1))) return -1;
    if (sram_size & (sram_size - 1)) return -2;
    memset(g, 0, sizeof *g);
    memset(idle_cache, 0, sizeof idle_cache);   /* a new ROM may sit at the same address */
    g->rom = rom;
    g->rom_size = rom_size;
    g->sram = sram;
    g->sram_size = sram ? sram_size : 0;
    gb_reset(g);
    return 0;
}

/* idle loop helpers (see idle_cache above); kept at the end of the file so
 * that they do not move the hot code's cache positions */
/* The idle-loop helpers run hundreds of times per frame: they go where the
 * I-cache is coldest in DKC and Happy Hippo (sim/vr4300sim.c profile) */
TEXT_AT(8832);
static bool idle_ram(uint16_t a) { return (a >= 0xC000 && a < 0xE000) || (a >= 0xFF80 && a != 0xFFFF); }

/* cycles of one pass of the loop tgt..br (br = the branch back), 0 if not
 * idle; *src: where A is read from (0 fixed address, 1 HL, 2 DE, 3 BC) */
static int idle_len(gb_t *g, uint16_t tgt, uint16_t br, int *src) {
    if (br >= 0x8000 || (tgt >> 12) != (br >> 12)) return 0;
    const uint8_t *page = g->rmap[tgt >> 12];
    if (!page) return 0;
    unsigned slot = (tgt ^ (tgt >> 3)) & 7;
    if (idle_cache[slot].page == page && idle_cache[slot].pc == tgt) { *src = idle_cache[slot].src; return idle_cache[slot].len; }
    const uint8_t *m = page - (tgt & 0xF000);   /* m[addr] for addresses on this page */
    uint16_t a = tgt;
    int len = 0, from = 0;
    if (tgt != br) {   /* "jr @" alone is an idle loop too */
        /* A = a WRAM/HRAM byte */
        if (m[a] == 0xF0 && idle_ram((uint16_t)(0xFF00 | m[a + 1]))) { a += 2; len += 12; }
        else if (m[a] == 0xFA && idle_ram((uint16_t)(m[a + 1] | (m[a + 2] << 8)))) { a += 3; len += 16; }
        else if (m[a] == 0x7E || m[a] == 0x1A || m[a] == 0x0A) {   /* ld a,[hl] / [de] / [bc] */
            from = m[a] == 0x7E ? 1 : m[a] == 0x1A ? 2 : 3; a += 1; len += 8;
        }
        else goto no;
        /* then up to 3 tests of A that set Z/C from A alone */
        for (int n = 0; n < 3 && a < br; n++) {
            uint8_t op = m[a];
            if (op == 0xA7 || op == 0xB7) { a += 1; len += 4; }                       /* and a / or a */
            else if (op == 0xE6 || op == 0xF6 || op == 0xEE || op == 0xFE) { a += 2; len += 8; } /* and/or/xor/cp n */
            else if (op == 0xCB && (m[a + 1] & 0xC7) == 0x47) { a += 2; len += 8; }   /* bit b,a */
            else goto no;
        }
        if (a != br) goto no;
    }
    len += 12;   /* the branch back, taken */
    idle_cache[slot].page = page; idle_cache[slot].pc = tgt;
    idle_cache[slot].len = (uint8_t)len; idle_cache[slot].src = (uint8_t)from;
    *src = from;
    return len;
no:
    idle_cache[slot].page = page; idle_cache[slot].pc = tgt; idle_cache[slot].len = 0;
    return 0;
}

/* At a taken jump from br back to tgt (pend = cycles before the jump): skip
 * the whole passes before the next event. The pass that ends here must have
 * started after the last interrupt, or the value it tested may be stale (an
 * interrupt handler between the load and the jump may have changed it), so
 * the first pass after an interrupt only arms the loop. Returns the new
 * cycle count, or -1 if this is no idle loop. */
static __attribute__((noinline)) int32_t idle_skip(gb_t *g, uint16_t tgt, uint16_t br, int32_t pend,
                                                   uint16_t hl, uint16_t de, uint16_t bc) {
    static const uint8_t *armed_page;   /* the armed loop's ROM page, length and source */
    static int armed_len, armed_src;
    int src, l;
    if (tgt == idle_armed && g->rmap[tgt >> 12] == armed_page) { l = armed_len; src = armed_src; }
    else {
        src = 0; l = idle_len(g, tgt, br, &src);
        if (!l) return -1;   /* the caller remembers it and stops asking */
    }
    /* through a register pair: only if it points to WRAM/HRAM right now (the
     * pair does not change inside the loop) */
    if (src && !idle_ram(src == 1 ? hl : src == 2 ? de : bc)) return pend;
    if (idle_armed != tgt) {
        idle_armed = tgt; armed_page = g->rmap[tgt >> 12]; armed_len = l; armed_src = src;
        return pend;
    }
    int32_t r = g->next_event - pend - 13;   /* passes must end before the event */
    if (r >= l) pend += r / l * l;
    return pend;
}

/* Brings the colours of the BG palettes written since the last drawn line
 * up to date (see io_write_ 0x69). */
static __attribute__((noinline)) void bgpal_flush(gb_t *g) {
    /* only the colours written: a colour is in 7 of its palette's 16 pairs */
    for (int p = 0; p < 8; p++) {
        if (!(g->bgpal_dirty & (1 << p))) continue;
        uint16_t *c = &g->bgcol[p * 4];
        uint32_t *pal2 = g->bg_cpal2[p];
        for (int k = 0; k < 4; k++) {
            if (!(bgcol_dirty & (1u << (p * 4 + k)))) continue;
            uint16_t col = cgb_color(g->bgpal, p * 4 + k);
            c[k] = col;
            for (int j = 0; j < 4; j++) {
                pal2[k * 4 + j] = PAIR(col, c[j], 16);
                pal2[j * 4 + k] = PAIR(c[j], col, 16);
            }
        }
    }
    g->bgpal_dirty = 0;
    bgcol_dirty = 0;
}

void gb_set_dmg_mode(bool on) { dmg_mode = on; }

/* With STAT interrupt sources enabled: dots until the next mode or line
 * change that can raise the interrupt (at most ev). The changes between
 * need no event: ppu_tick goes through them one by one (stat_update), so
 * the STAT line is right when the next one comes. */
static int stat_dots_left(gb_t *g, int ev) {
    static const int len[4] = {204, 456, 80, 172};
    uint8_t s = g->io[0x41], lyc = g->io[0x45];
    int mode = g->ppu_mode, ly = g->ly, d = len[mode] - g->ppu_clock;
    while (d < ev) {
        bool hit;
        switch (mode) {
        case 2: mode = 3; hit = false; break;
        case 3: mode = 0; hit = s & 0x08; break;
        case 0:
            ly++;
            if (ly == 144) { mode = 1; hit = s & 0x10; } else { mode = 2; hit = s & 0x20; }
            hit |= (s & 0x40) && ly == lyc;
            break;
        default:
            ly++;
            if (ly == 154) { ly = 0; mode = 2; hit = s & 0x20; } else hit = false;
            hit |= (s & 0x40) && ly == lyc;
            break;
        }
        if (hit) return d;
        d += len[mode];
    }
    return ev;
}

static void pal_apply(gb_t *g, uint8_t r, int i, uint8_t v) {
    if (r == 0x69) {
        g->bgpal[i] = v;
        g->bgpal_dirty |= (uint8_t)(1 << (i >> 3));
        bgcol_dirty |= 1u << (i >> 1);
    } else {
        g->objpal[i] = v;
        g->objcol[i >> 1] = cgb_color(g->objpal, i >> 1);
    }
}

/* Draws the queued lines (see defer_n), each with the palettes written
 * before its time, then applies the rest of pal_log. */
static __attribute__((noinline)) void render_flush(gb_t *g) {
    int ly = g->ly, k = 0;
    /* sprites cannot change during the batch: one pass over OAM sorts
     * them onto its lines, in OAM order, at most 10 per line */
    int first = defer_first, last = defer_first + defer_n - 1;
    for (int l = first; l <= last; l++) sl_n[l] = 0;
    uint8_t lcdc = g->io[0x40];
    if (lcdc & 2) {
        int h = (lcdc & 4) ? 16 : 8;
        for (int i = 0; i < 40; i++) {
            int y0 = g->oam[i * 4] - 16, a = y0 > first ? y0 : first, b = y0 + h - 1 < last ? y0 + h - 1 : last;
            for (int l = a; l <= b; l++)
                if (sl_n[l] < 10) sl_idx[l][sl_n[l]++] = (uint8_t)i;
        }
    }
    sl_on = true;
    for (int n = g->rdp ? rdp_batch(g, &k) : 0; n < defer_n; n++) {
        int line = defer_first + n;
        for (; k < pal_log_n && pal_log[k].line <= line; k++) pal_apply(g, pal_log[k].reg, pal_log[k].idx, pal_log[k].v);
        g->ly = (uint8_t)line;
        render_line(g);
    }
    sl_on = false;
    for (; k < pal_log_n; k++) pal_apply(g, pal_log[k].reg, pal_log[k].idx, pal_log[k].v);
    g->ly = (uint8_t)ly;
    defer_n = 0;
    pal_log_n = 0;
}

/* FF69/FF6B written while lines are queued: those lines still need the
 * old colours, so the write waits in pal_log (with its index) */
static __attribute__((noinline)) void pal_log_write(gb_t *g, uint8_t r, uint8_t v) {
    if (pal_log_n == (int)(sizeof pal_log / sizeof pal_log[0])) { render_flush(g); io_write_(g, r, v); return; }
    uint8_t *ix = &g->io[r - 1];
    int i = *ix & 0x3F;
    pal_log[pal_log_n].line = (uint8_t)(defer_first + defer_n);
    pal_log[pal_log_n].reg = r;
    pal_log[pal_log_n].idx = (uint8_t)i;
    pal_log[pal_log_n].v = v;
    pal_log_n++;
    if (*ix & 0x80) *ix = (uint8_t)(0x80 | ((i + 1) & 0x3F));
}

/* where the interpreter and the renderer leave the I-cache coldest */
TEXT_AT(11360);
/* Samples up to the next frame sequencer step (or the end of pend), the
 * same as apu_advance + apu_emit per sample: within the run only timers,
 * positions and the LFSR change, so the channels live in registers and
 * their outputs, already panned and scaled, come from small tables. */
static __attribute__((noinline)) void apu_run(gb_t *g, uint32_t *pendp) {
    uint8_t nr51 = g->io[0x25], nr50 = g->io[0x24];
    int wl = ((((nr50 >> 4) & 7) + 1)) * 60, wr = ((nr50 & 7) + 1) * 60;
    /* mono: the left tables hold left + right, the sum is shifted one less */
    bool mono = g->mono;
#define MONO_MIX() do { if (mono) { ml += mr; mr = 0; } } while (0)
    int32_t sqL[2][8], sqR[2][8], wvL[32], wvR[32], nzL[2], nzR[2];
    gb_chan_t *c0 = &g->ch[0], *c1 = &g->ch[1], *c2 = &g->ch[2], *c3 = &g->ch[3];
    for (int n = 0; n < 2; n++) {
        gb_chan_t *c = &g->ch[n];
        int ml = nr51 & (0x10 << n) ? wl : 0, mr = nr51 & (0x01 << n) ? wr : 0;
        MONO_MIX();
        for (int k = 0; k < 8; k++) {
            int v = !c->dac ? 0 : (c->on && duty_tab[c->duty][k] ? c->volume : 0) * 2 - 15;
            sqL[n][k] = v * ml; sqR[n][k] = v * mr;
        }
    }
    {
        int ml = nr51 & 0x40 ? wl : 0, mr = nr51 & 0x04 ? wr : 0;
        MONO_MIX();
        for (int k = 0; k < 32; k++) {
            int v = 0;
            if (c2->dac) {
                if (c2->on) {
                    int x = g->wave[k >> 1];
                    x = (k & 1) ? (x & 0xF) : (x >> 4);
                    v = c2->wave_shift ? x >> (c2->wave_shift - 1) : 0;
                }
                v = v * 2 - 15;
            }
            wvL[k] = v * ml; wvR[k] = v * mr;
        }
        ml = nr51 & 0x80 ? wl : 0; mr = nr51 & 0x08 ? wr : 0;
        MONO_MIX();
        for (int k = 0; k < 2; k++) {
            int v = !c3->dac ? 0 : (c3->on && !k ? c3->volume : 0) * 2 - 15;
            nzL[k] = v * ml; nzR[k] = v * mr;
        }
    }
    bool on0 = c0->on, on1 = c1->on, on2 = c2->on, on3 = c3->on, w7 = g->io[0x22] & 8;
    int p0 = chan_period(g, 0), p1 = chan_period(g, 1), p2 = chan_period(g, 2), p3 = chan_period(g, 3);
    int t0 = c0->timer, t1 = c1->timer, t2 = c2->timer, t3 = c3->timer;
    int q0 = c0->pos, q1 = c1->pos, q2 = c2->pos;
    uint32_t lfsr = c3->lfsr;
    int32_t fs = g->fs_timer, sl = g->smp_left, step = g->smp_step, hl = g->hp_l, hr = g->hp_r;
    uint32_t pend = *pendp, w = g->abuf_w, mask = g->abuf_len - 1;
    uint32_t space = g->abuf ? g->abuf_len - (g->abuf_w - g->abuf_r) : 0;
    int16_t *buf = g->abuf;
    /* a ring line starting at w is written whole before it is read: create
     * it in the cache instead of reading it from RAM first */
#if defined(N64)
    bool cc = ((uintptr_t)buf & 15) == 0 && ((uintptr_t)buf & 0xE0000000u) == 0x80000000u;
#define RING_CREATE(p_) __asm__ volatile("cache 0x0D, 0(%0)" :: "r"(p_) : "memory")
#else
    bool cc = false;
#define RING_CREATE(p_) ((void)(p_))
#endif
#define SQ_STEP(t, p, q, m) do { t -= (int)need; if (t <= 0) { \
        int s_ = t + p > 0 ? 1 : 1 + (-t) / p; t += s_ * p; q = (q + s_) & (m); } } while (0)
#define APU_LOOP(MONO_) \
    for (;;) { \
        uint32_t need = (uint32_t)(sl + 0xFFFF) >> 16; \
        if (need > pend || fs <= (int32_t)need) break; \
        fs -= (int32_t)need; pend -= need; sl -= (int32_t)(need << 16); \
        if (on0) SQ_STEP(t0, p0, q0, 7); \
        if (on1) SQ_STEP(t1, p1, q1, 7); \
        if (on2) SQ_STEP(t2, p2, q2, 31); \
        if (on3) { \
            t3 -= (int)need; \
            while (t3 <= 0) { \
                t3 += p3; \
                uint32_t x = (lfsr ^ (lfsr >> 1)) & 1; \
                lfsr = (lfsr >> 1) | (x << 14); \
                if (w7) lfsr = (lfsr & ~0x40u) | (x << 6); \
            } \
        } \
        int32_t il = (sqL[0][q0] + sqL[1][q1] + wvL[q2] + nzL[lfsr & 1]) << ((MONO_) ? 7 : 8); \
        int32_t ol = il - hl, or_; \
        hl = il - ((ol * 255) >> 8); \
        ol >>= 8; \
        ol = ol > 32767 ? 32767 : ol < -32768 ? -32768 : ol; \
        if (MONO_) or_ = ol; \
        else { \
            int32_t ir = (sqR[0][q0] + sqR[1][q1] + wvR[q2] + nzR[lfsr & 1]) << 8; \
            or_ = ir - hr; \
            hr = ir - ((or_ * 255) >> 8); \
            or_ >>= 8; \
            or_ = or_ > 32767 ? 32767 : or_ < -32768 ? -32768 : or_; \
        } \
        if (space) { \
            space--; \
            uint32_t i = (w & mask) * 2; \
            if (cc && !(w & 3) && space >= 3) RING_CREATE(&buf[i]); \
            buf[i] = (int16_t)ol; buf[i + 1] = (int16_t)or_; \
            w++; \
        } \
        sl += step; \
    }
    /* separate loops: in the stereo one the mono case costs nothing */
    if (mono) APU_LOOP(1)
    else APU_LOOP(0)
#undef APU_LOOP
#undef RING_CREATE
#undef SQ_STEP
#undef MONO_MIX
    if (mono) hr = hl;
    c0->timer = t0; c1->timer = t1; c2->timer = t2; c3->timer = t3;
    c0->pos = q0; c1->pos = q1; c2->pos = q2; c3->lfsr = (uint16_t)lfsr;
    g->fs_timer = fs; g->smp_left = sl; g->hp_l = hl; g->hp_r = hr;
    g->abuf_w = w;
    *pendp = pend;
}

/* ======================================================================
 * RDP renderer
 * ==================================================================== */
/* With g->rdp, render_flush turns its batch of lines into RDP commands
 * instead of pixels. The tiles of a BG/window tile row and the sprite rows
 * become CI8 texels (palette * 4 + colour), so one rectangle draws a whole
 * row of tiles whatever their palettes; the colours are in the TLUT, which
 * is reloaded whenever a palette changes (games change them on every line).
 * TLUT: 0-31 BG, 32-63 sprites (colour 0 transparent through alpha
 * compare). Where the BG is drawn over sprites, it is drawn once more with
 * entries 0-31 reloaded with colour 0 transparent. TMEM: the BG tile row
 * at 0, the window one after it (together at most 22 tiles), sprite rows
 * at 1408. Syncs follow libdragon's autosync rules. */
/* the RDP code where the I-cache is least needed while it runs (measured) */
TEXT_AT(7168);
static uint64_t *rq;              /* commands */
static int rq_n, rq_cap;          /* in 64-bit words */
static uint8_t *rs;               /* staging: textures, palettes */
static uint32_t rs_n, rs_cap, rs_phys;
static uint32_t rq_used;          /* autosync: resources in use since their sync */
static uint64_t r_spread[256];    /* tile row byte -> 8 bytes 0/1, leftmost pixel first */
static uint8_t r_rev[256];        /* bit reverse (x flip) */
static uint16_t r_tl[64] __attribute__((aligned(16)));   /* TLUT as loaded */

#define R_TILE(n) (1u << (n))
#define R_TMEM (1u << 8)
#define R_PIPE (1u << 16)
#define R_CMD(id) ((uint64_t)(id) << 56)
#define REP8(v) ((uint64_t)(v) * 0x0101010101010101ull)
enum { R_FMT_RGBA16 = 2, R_FMT_CI8 = 9, R_FMT_I4 = 16 };
enum { T_BG = 0, T_WIN = 1, T_SPR = 2, T_TLUT = 7 };
#define R_SPR_TMEM 1408
#define R_SPR_PITCH 80
#define R_TRANSP REP8(32)          /* a sprite colour 0 */

#if defined(N64)
static inline void line_create(void *p) { __asm__ volatile("cache 0x0D, 0(%0)" :: "r"(p) : "memory"); }
#else
static inline void line_create(void *p) { (void)p; }
#endif

static inline void rq_put(uint64_t w) {
    if (!(rq_n & 1)) line_create(&rq[rq_n]);
    rq[rq_n++] = w;
}
/* a resource is changed: sync first if it may still be in use */
static void rq_change(uint32_t res) {
    res &= rq_used;
    if (!res) return;
    if (res & 0xFF) { rq_put(R_CMD(0x28)); rq_used &= ~0xFFu; }      /* SYNC_TILE */
    if (res & 0xFF00) { rq_put(R_CMD(0x26)); rq_used &= ~0xFF00u; }  /* SYNC_LOAD */
    if (res & R_PIPE) { rq_put(R_CMD(0x27)); rq_used &= ~R_PIPE; }   /* SYNC_PIPE */
}
static uint8_t *rs_alloc(uint32_t size) {
    uint8_t *p = rs + rs_n;
    size = (size + 15) & ~15u;
    for (uint32_t i = 0; i < size; i += 16) line_create(p + i);
    rs_n += size;
    return p;
}
static void r_set_tile(int tile, int fmt, int tmem, int pitch) {
    rq_change(R_TILE(tile));
    rq_put(R_CMD(0x35) | (uint64_t)fmt << 51 | (uint64_t)(pitch >> 3) << 41 | (uint64_t)(tmem >> 3) << 32
           | (uint32_t)tile << 24 | 1u << 19 | 1u << 9);
}
static void r_tex_image(const void *p, int fmt, int width) {
    rq_change(R_PIPE);
    rq_put(R_CMD(0x3D) | (uint64_t)fmt << 51 | (uint64_t)(width - 1) << 32
           | ((rs_phys + (uint32_t)((const uint8_t *)p - rs)) & 0x1FFFFFF));
}
/* rows t0..t1-1 of a CI8 image (width texels, row t0 at p) into a tile */
static void r_load_tile(int tile, const uint8_t *p, int width, int t0, int t1) {
    r_tex_image(p - t0 * width, R_FMT_CI8, width);
    rq_change(R_TMEM | R_TILE(tile));
    rq_used |= R_TILE(tile);
    rq_put(R_CMD(0x34) | (uint64_t)(t0 * 4) << 32 | (uint32_t)tile << 24
           | (uint32_t)((width - 1) * 4) << 12 | (uint32_t)((t1 - 1) * 4));
}
/* half pictures (g->interlace): only the lines with (y & 1) == r_field are
 * drawn, into an image of those lines (line y is its line y >> 1) */
static bool r_il;
static int r_field;
static int r_bta[2];   /* half pictures: tile row of the band's texture row 0 (T_BG, T_WIN) */
/* the rect in output lines y0..y1-1; dt: texture rows per output line */
static void r_rect_out(int tile, int x0, int y0, int x1, int y1, int s, int t, int dt) {
    rq_used |= R_PIPE | R_TILE(tile) | R_TMEM;
    rq_put(R_CMD(0x24) | (uint64_t)(x1 * 4) << 44 | (uint64_t)(y1 * 4) << 32 | (uint32_t)tile << 24
           | (uint32_t)(x0 * 4) << 12 | (uint32_t)(y0 * 4));
    rq_put((uint64_t)(uint16_t)(s * 32) << 48 | (uint64_t)(uint16_t)(t * 32) << 32 | 1u << 26 | (uint32_t)dt << 10);
}
/* GB lines y0..y1-1, texture row t at line y0, one texture row per GB line */
static void r_rect(int tile, int x0, int y0, int x1, int y1, int s, int t) {
    if (!r_il) { r_rect_out(tile, x0, y0, x1, y1, s, t, 1); return; }
    int fa = y0 + ((y0 ^ r_field) & 1);   /* first line drawn */
    if (fa >= y1) return;
    /* the band holds only the rows of drawn lines, one after the other */
    r_rect_out(tile, x0, fa >> 1, x1, (fa >> 1) + ((y1 - fa + 1) >> 1), s, (t + fa - y0 - r_bta[tile]) >> 1, 1);
}
/* TLUT entries base..base+n-1 from r_tl (all BG, 0-31, or all sprite
 * ones, 32-63); clear0: the BG colours 0 transparent. LOAD_TLUT writes
 * the image's first texel at the tile's TMEM address: tile T_TLUT is set
 * to entry base. */
static void r_tlut(int base, int n, bool clear0) {
    uint16_t *p = (uint16_t *)rs_alloc((uint32_t)n * 2);
    for (int i = 0; i < n; i++) p[i] = r_tl[base + i];
    if (clear0) for (int i = 0; i < 32; i += 4) p[i] &= (uint16_t)~1u;
    r_set_tile(T_TLUT, R_FMT_I4, 0x800 + base * 8, 256 + 8);
    r_tex_image(p, R_FMT_RGBA16, 256 + 4);
    rq_change(R_TMEM);
    rq_used |= R_TILE(T_TLUT);
    rq_put(R_CMD(0x30) | (uint32_t)T_TLUT << 24 | (uint32_t)(n - 1) << 14);
}

static inline uint64_t r_row(const uint8_t *tb, int xflip, uint64_t base) {
    unsigned lo = tb[0], hi = tb[1];
    if (xflip) { lo = r_rev[lo]; hi = r_rev[hi]; }
    return r_spread[lo] | (r_spread[hi] << 1) | base;
}

/* state of the batch being drawn */
static struct {
    int scx, wx, wxs, bgend, nbg, nwin, h, y0, bgt, wt;
    bool cgb, win, prio_on, uns, bg_prio, win_prio;
    uint8_t bgpr[24], wpr[24];   /* tiles with the BG priority attribute */
} rb;

/* rows ta..tb of tile row R (map columns c0..c0+n-1) into tile `tile` */
static void r_band(gb_t *g, int tile, uint16_t map, int R, int c0, int n, int ta, int tb, uint8_t *pr, bool *anypr) {
    int pitch = n * 8;
    /* half pictures: only rows ta, ta + 2, ..., stored one after the other */
    int st = r_il ? 2 : 1, rows = (tb - ta) / st + 1;
    uint8_t *dst = rs_alloc((uint32_t)(rows * pitch));
    uint64_t *o0 = (uint64_t *)dst;
    const uint8_t *mr = &g->vram[0][map + R * 32], *ar = &g->vram[1][map + R * 32];
    bool any = false;
    for (int j = 0; j < n; j++) {
        int c = (c0 + j) & 31;
        uint8_t ti = mr[c], a = rb.cgb ? ar[c] : 0;
        const uint8_t *tb0 = &g->vram[(a >> 3) & 1][rb.uns ? ti * 16 : 0x1000 + (int8_t)ti * 16];
        uint64_t base = REP8((a & 7) * 4);
        int xf = a & 0x20;
        pr[j] = a & 0x80;
        any |= pr[j] != 0;
        uint64_t *o = o0 + j;
        if (a & 0x40) for (int r = ta; r <= tb; r += st, o += n) *o = r_row(&tb0[(7 - r) * 2], xf, base);
        else for (int r = ta; r <= tb; r += st, o += n) *o = r_row(&tb0[r * 2], xf, base);
    }
    *anypr = any;
    if (r_il) { r_bta[tile] = ta; r_load_tile(tile, dst, pitch, 0, rows); }
    else r_load_tile(tile, dst, pitch, ta, tb + 1);
}

/* BG/window over x0..x1-1, lines ya..yb-1 (in the current segment), drawn
 * with the TLUT's colour 0 transparent; prio_only: only tiles with the
 * priority attribute */
static void r_over_part(int tile, int x0, int x1, int ya, int yb, int soff, int t, const uint8_t *pr, bool prio_only) {
    if (!prio_only) { r_rect(tile, x0, ya, x1, yb, x0 + soff, t); return; }
    for (int x = x0; x < x1; ) {
        int s = x + soff, xe = x + 8 - (s & 7);
        if (xe > x1) xe = x1;
        if (pr[s >> 3]) r_rect(tile, x, ya, xe, yb, s, t);
        x = xe;
    }
}
static void r_over(int x0, int x1, int ya, int yb, bool prio_only) {
    int b1 = x1 < rb.bgend ? x1 : rb.bgend;
    if (x0 < b1 && (!prio_only || rb.bg_prio))
        r_over_part(T_BG, x0, b1, ya, yb, rb.scx & 7, rb.bgt + ya - rb.y0, rb.bgpr, prio_only);
    if (rb.win) {
        int w0 = x0 > rb.wxs ? x0 : rb.wxs;
        if (w0 < x1 && (!prio_only || rb.win_prio))
            r_over_part(T_WIN, w0, x1, ya, yb, -rb.wx, rb.wt + ya - rb.y0, rb.wpr, prio_only);
    }
}

/* the sprites of lines y0..y1-1 (um: their OAM bits, at most 10); ov: then
 * the BG where it is over them (BG priority, ov is false if no sprite needs
 * it); returns true if the TLUT was changed for that */
static bool r_sprites(gb_t *g, int y0, int y1, uint64_t um, const uint64_t *lm, bool ov) {
    int list[10], n = 0;
    for (int i = 0; um; i++, um >>= 1) if (um & 1) list[n++] = i;
    if (!rb.cgb) {   /* DMG: lower X first, then lower OAM index */
        for (int i = 1; i < n; i++) {
            int t = list[i], j = i - 1;
            while (j >= 0 && g->oam[list[j] * 4 + 1] > g->oam[t * 4 + 1]) { list[j + 1] = list[j]; j--; }
            list[j + 1] = t;
        }
    }
    int st = r_il ? 2 : 1;   /* half pictures: strip row r is line y0 + 2r */
    int rows = (y1 - y0 + st - 1) / st, h = rb.h;
    uint8_t *dst = rs_alloc((uint32_t)(rows * R_SPR_PITCH));
    bool behind = false;
    for (int j = 0; j < n; j++) {
        const uint8_t *o = &g->oam[list[j] * 4];
        int sy = o[0] - 16, tile = h == 16 ? o[2] & 0xFE : o[2], a = o[3];
        const uint8_t *tb0 = &g->vram[rb.cgb ? (a >> 3) & 1 : 0][tile * 16];
        uint64_t base = REP8(32 + (rb.cgb ? (a & 7) : ((a >> 4) & 1)) * 4);
        uint64_t bit = 1ull << list[j];
        behind |= (a & 0x80) != 0;
        for (int r = 0; r < rows; r++) {
            int y = y0 + r * st, row = y - sy;
            uint64_t v = R_TRANSP;
            if (lm[y] & bit) {
                if (a & 0x40) row = h - 1 - row;
                v = r_row(&tb0[row * 2], a & 0x20, base);
            }
            ((uint64_t *)(dst + r * R_SPR_PITCH))[j] = v;
        }
    }
    r_load_tile(T_SPR, dst, R_SPR_PITCH, 0, rows);
    bool tl = false;
    /* lowest priority first; with BG priority: sprites behind the BG, the
     * BG over them, the other sprites, the BG tiles that have priority */
    for (int pass = 0; pass < 2; pass++) {
        for (int j = n - 1; j >= 0; j--) {
            const uint8_t *o = &g->oam[list[j] * 4];
            if ((ov && (o[3] & 0x80)) != (pass == 0)) continue;
            int sy = o[0] - 16, sx = o[1] - 8;
            int ya = sy > y0 ? sy : y0, yb = sy + h < y1 ? sy + h : y1;
            int xa = sx > 0 ? sx : 0, xb = sx + 8 < GB_W ? sx + 8 : GB_W;
            if (r_il) {
                int fa = ya + ((ya ^ r_field) & 1);
                if (fa < yb) r_rect_out(T_SPR, xa, fa >> 1, xb, (fa >> 1) + ((yb - fa + 1) >> 1), j * 8 + xa - sx, (fa - y0) >> 1, 1);
            } else {
                r_rect_out(T_SPR, xa, ya, xb, yb, j * 8 + xa - sx, ya - y0, 1);
            }
        }
        if (!ov) continue;
        bool need = pass == 0 ? behind : rb.cgb && (rb.bg_prio || (rb.win && rb.win_prio));
        if (!need) continue;
        if (!tl) { r_tlut(0, 32, true); tl = true; }
        for (int j = n - 1; j >= 0; j--) {
            const uint8_t *o = &g->oam[list[j] * 4];
            if (((o[3] & 0x80) != 0) != (pass == 0)) continue;
            int sy = o[0] - 16, sx = o[1] - 8;
            int ya = sy > y0 ? sy : y0, yb = sy + h < y1 ? sy + h : y1;
            int xa = sx > 0 ? sx : 0, xb = sx + 8 < GB_W ? sx + 8 : GB_W;
            r_over(xa, xb, ya, yb, pass == 1);
        }
    }
    return tl;
}

/* render_flush's batch as RDP commands; returns the number of lines done
 * (the rest is drawn on the CPU: buffers full, or DMG with the BG off) */
static __attribute__((noinline)) int rdp_batch(gb_t *g, int *kp) {
    int first = defer_first, last = defer_first + defer_n - 1;
    uint8_t lcdc = g->io[0x40];
    rb.cgb = g->cgb;
    if (!rq || (!rb.cgb && !(lcdc & 1))) return 0;
    int k = *kp;
    int scx = g->io[0x43], scy = g->io[0x42], wx = g->io[0x4B] - 7, wy = g->io[0x4A];
    bool winen = (lcdc & 0x20) && wx < GB_W;
    uint16_t bgmap = (lcdc & 0x08) ? 0x1C00 : 0x1800, wmap = (lcdc & 0x40) ? 0x1C00 : 0x1800;
    rb.scx = scx; rb.wx = wx; rb.wxs = wx < 0 ? 0 : wx; rb.h = (lcdc & 4) ? 16 : 8;
    rb.prio_on = !rb.cgb || (lcdc & 1);
    rb.uns = lcdc & 0x10;
    r_il = g->interlace; r_field = g->field & 1;
    int st = r_il ? 2 : 1;   /* half pictures: segments of every other line */

    /* colours */
    if (rb.cgb) {
        for (int i = 0; i < 32; i++) {
            r_tl[i] = cgb_color(g->bgpal, i);
            r_tl[32 + i] = cgb_color(g->objpal, i) & ((i & 3) ? 0xFFFF : 0xFFFE);
        }
    } else {
        for (int i = 0; i < 4; i++) {
            r_tl[i] = g->dmg_pal[(g->io[0x47] >> (i * 2)) & 3] | 1;
            r_tl[32 + i] = g->dmg_pal[(g->io[0x48] >> (i * 2)) & 3] & (i ? 0xFFFF : 0xFFFE);
            r_tl[36 + i] = g->dmg_pal[(g->io[0x49] >> (i * 2)) & 3] & (i ? 0xFFFF : 0xFFFE);
        }
    }
    int bg_lo = 0, bg_hi = 31, ob_lo = 0, ob_hi = 31;   /* TLUT entries to reload (hi < 0: none) */

    /* sprites on screen per line (bits: OAM index), at most 10 a line */
    uint64_t lm[144], bm = 0;   /* bm: sprites behind the BG */
    for (int i = 0; i < 40; i++) if (g->oam[i * 4 + 3] & 0x80) bm |= 1ull << i;
    for (int y = first; y <= last; y++) {
        uint64_t m = 0;
        for (int i = 0; i < sl_n[y]; i++) {
            int idx = sl_idx[y][i], sx = g->oam[idx * 4 + 1] - 8;
            if (sx > -8 && sx < GB_W) m |= 1ull << idx;
        }
        lm[y] = m;
    }

    r_set_tile(T_SPR, R_FMT_CI8, R_SPR_TMEM, R_SPR_PITCH);
    int ws = -1, bgR = -1, wR = -1;
    /* sprites that need no BG over them are drawn later, for up to 8 lines
     * at once (lines pend0..pend1-1): before the OBJ colours change */
    int pend0 = -1, pend1 = 0;
    uint64_t pum = 0;
#define FLUSH_SPR() do { if (pend0 >= 0) { r_sprites(g, pend0, pend1, pum, lm, false); pend0 = -1; pum = 0; } } while (0)
    int y = first;
    while (y <= last) {
        /* room for a segment at worst */
        if (rq_n + 224 > rq_cap || rs_n + 2560 > rs_cap) break;
        for (; k < pal_log_n && pal_log[k].line <= y; k++) {
            int r = pal_log[k].reg, b = pal_log[k].idx, i = b >> 1;
            if (r == 0x69) {   /* as pal_apply, the colour into the TLUT too */
                g->bgpal[b] = pal_log[k].v;
                g->bgpal_dirty |= (uint8_t)(1 << (b >> 3));
                bgcol_dirty |= 1u << i;
                r_tl[i] = cgb_color(g->bgpal, i);
                if (bg_hi < 0) bg_lo = bg_hi = i;
                else { if (i < bg_lo) bg_lo = i; if (i > bg_hi) bg_hi = i; }
            } else {
                FLUSH_SPR();
                g->objpal[b] = pal_log[k].v;
                uint16_t c = cgb_color(g->objpal, i);
                g->objcol[i] = c;
                r_tl[32 + i] = c & ((i & 3) ? 0xFFFF : 0xFFFE);
                if (ob_hi < 0) ob_lo = ob_hi = i;
                else { if (i < ob_lo) ob_lo = i; if (i > ob_hi) ob_hi = i; }
            }
        }
        bool win = winen && wy <= y;
        if (r_il && (y & 1) != r_field) {   /* a line of the other half */
            if (win) g->wly++;
            y++;
            continue;
        }
        if (win != ws) {   /* layout of the tile rows in TMEM */
            ws = win;
            rb.win = win;
            rb.bgend = win ? rb.wxs : GB_W;
            rb.nbg = rb.bgend > 0 ? ((scx & 7) + rb.bgend + 7) >> 3 : 0;
            rb.nwin = win ? ((GB_W - 1 - wx) >> 3) + 1 : 0;
            if (rb.nbg) r_set_tile(T_BG, R_FMT_CI8, 0, rb.nbg * 8);
            if (rb.nwin) r_set_tile(T_WIN, R_FMT_CI8, rb.nbg * 64, rb.nwin * 8);
            bgR = wR = -1;
        }
        int bl = (scy + y) & 255, R = bl >> 3, t = bl & 7;
        int wl = g->wly, WR = wl >> 3, wt = wl & 7;
        /* the segment: lines y..y1-1, drawn with the same TLUT and tile rows */
        uint64_t um = lm[y];
        int y1 = y + st;
        while (y1 <= last && y1 - y < 8 * st) {
            if (k < pal_log_n && pal_log[k].line <= y1) break;   /* palettes change */
            if (winen && (wy <= y1) != win) break;
            if ((((scy + y1) & 255) >> 3) != R) break;
            if (win && ((wl + y1 - y) >> 3) != WR) break;
            uint64_t nm = um | lm[y1];
            if (nm != um && __builtin_popcountll(nm) > 10) break;
            um = nm;
            y1 += st;
        }
        if (bg_hi >= 0) { r_tlut(bg_lo, bg_hi - bg_lo + 1, false); bg_hi = -1; }
        if (ob_hi >= 0) { r_tlut(32 + ob_lo, ob_hi - ob_lo + 1, false); ob_hi = -1; }
        int rest = last - y;
        if (rb.nbg && R != bgR) {
            r_band(g, T_BG, bgmap, R, scx >> 3, rb.nbg, t, t + rest < 7 ? t + rest : 7, rb.bgpr, &rb.bg_prio);
            bgR = R;
        }
        if (win && WR != wR) {
            r_band(g, T_WIN, wmap, WR, 0, rb.nwin, wt, wt + rest < 7 ? wt + rest : 7, rb.wpr, &rb.win_prio);
            wR = WR;
        }
        if (rb.bgend > 0) r_rect(T_BG, 0, y, rb.bgend, y1, scx & 7, t);
        if (win) r_rect(T_WIN, rb.wxs, y, GB_W, y1, rb.wxs - wx, wt);
        if (um) {
            bool ov = rb.prio_on && ((um & bm) || (rb.cgb && ((rb.nbg && rb.bg_prio) || (win && rb.win_prio))));
            if (ov) {
                FLUSH_SPR();
                rb.y0 = y; rb.bgt = t; rb.wt = wt;
                if (r_sprites(g, y, y1, um, lm, true)) { bg_lo = 0; bg_hi = 31; }
            } else {
                if (pend0 >= 0 && (y != pend1 || y1 - pend0 > 8 * st || __builtin_popcountll(pum | um) > 10)) FLUSH_SPR();
                if (pend0 < 0) pend0 = y;
                pend1 = y1;
                pum |= um;
            }
        }
        if (winen) {   /* window lines (half pictures: the window may start on the skipped line) */
            int lo = y > wy ? y : wy, hi = y1 < last + 1 ? y1 : last + 1;
            if (hi > lo) g->wly += hi - lo;
        }
        y = y1;
    }
    FLUSH_SPR();
#undef FLUSH_SPR
    *kp = k;
    return (y < last + 1 ? y : last + 1) - first;
}

void gb_rdp_begin(gb_t *g, uint64_t *cmd, int cmd_words, uint8_t *stage, uint32_t stage_phys, uint32_t stage_bytes) {
    static bool init;
    if (!init) {
        for (int v = 0; v < 256; v++) {
            uint8_t *p = (uint8_t *)&r_spread[v];
            int rv = 0;
            for (int i = 0; i < 8; i++) {
                p[i] = (uint8_t)((v >> (7 - i)) & 1);
                if (v & (1 << i)) rv |= 0x80 >> i;
            }
            r_rev[v] = (uint8_t)rv;
        }
        init = true;
    }
    (void)g;
    rq = cmd; rq_cap = cmd_words; rq_n = 0;
    rs = stage; rs_cap = stage_bytes; rs_n = 0; rs_phys = stage_phys;
    /* nothing from before may still use what the commands change */
    rq_used = 0;
    rq_put(R_CMD(0x27)); rq_put(R_CMD(0x28)); rq_put(R_CMD(0x26));
}

int gb_rdp_end(gb_t *g, uint32_t *stage_used) {
    (void)g;
    int n = rq_n > 3 ? rq_n : 0;
    if (stage_used) *stage_used = rs_n;
    rq = NULL;
    return n;
}
