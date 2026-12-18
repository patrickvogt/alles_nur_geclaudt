/*
 * ANG - Alles nur geclaudt: plays the Game Boy / Game Boy Color cartridge
 * that is plugged into an N64 Transfer Pak.
 *
 * 1. finds the Transfer Pak, reads the cartridge header
 * 2. dumps the whole ROM (and battery RAM / RTC) into RDRAM
 * 3. emulates it; battery RAM can be written back to the real cartridge
 */
#include <libdragon.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <malloc.h>
#include "gb.h"
#include "cart.h"

#define ANG_VERSION "v0.31415"
#ifndef ANG_AUDIO_RATE
#define ANG_AUDIO_RATE 32000   /* 22050 with ./build.sh --audio-rate-low */
#endif
#define AUDIO_RATE ANG_AUDIO_RATE
/* At most this many GB frames per drawn picture when behind (the others are
 * emulated without drawing); beyond that the game slows down instead */
#define MAX_FRAMES_PER_PICTURE 8
#define RING_FRAMES 4096

/* fixed cache placement, see GB_PLACED in gb.h */
static GB_PLACED(gb_slot);
#define gb (gb_slot.g)
static cart_info_t cart;
static uint8_t *rom, *sram;
static uint16_t gbfb[GB_W * GB_H] __attribute__((aligned(16)));
static int16_t ring[RING_FRAMES * 2] __attribute__((unused, aligned(16)));   /* kept with --no-audio: same memory layout */
static bool smooth_filter = false;
/* half frames: each drawn picture computes every other line (even and odd
 * lines alternate), the other lines come from the previous picture */
static bool half_frames = false;
static bool mono_audio = false;
static bool rdp_render = true;   /* draw with the RDP (pause menu "Render") */
static int palette_idx = 0;

static const uint8_t palettes[][4][3] = {
    {{28, 31, 26}, {17, 24, 14}, {6, 13, 10}, {1, 3, 4}},     /* green (DMG) */
    {{31, 31, 31}, {21, 21, 21}, {10, 10, 10}, {0, 0, 0}},    /* grey */
    {{31, 30, 22}, {24, 19, 10}, {13, 9, 6}, {4, 2, 2}},      /* Sepia */
    {{30, 31, 31}, {14, 24, 31}, {4, 10, 22}, {1, 2, 8}},     /* blue */
};
static const char *palette_names[] = {"Green", "Grey", "Sepia", "Blue"};
#define NUM_PALETTES 4

/* ----------------------------------------------------------------------
 * display helpers
 * -------------------------------------------------------------------- */
static void video_menu_mode(void) {
    display_close();
    display_init(RESOLUTION_320x240, DEPTH_16_BPP, 2, GAMMA_NONE, FILTERS_RESAMPLE);
}

static void rdp_forget_surfaces(void);
static void rdp_free_buffers(void);

static void video_game_mode(void) {
    rspq_wait();   /* no RDP work may still use the old surfaces */
    rdp_forget_surfaces();
    display_close();
    /* Init with the default 4:3 output: libdragon's aspect-ratio border
     * calculation produces negative borders (and an out-of-range VI scale)
     * for images narrower than 4:3 such as the Game Boy's 10:9. */
    resolution_t res = {
        .width = GB_W,
        .height = GB_H,
        .interlaced = INTERLACE_OFF,
    };
    /* FILTERS_DISABLED is refused by libdragon for widths < 320 */
    display_init(res, DEPTH_16_BPP, 3, GAMMA_NONE, FILTERS_RESAMPLE);

    /* 10:9 picture: full height, pillarboxed. The display area is 640 VI
     * pixels for 4:3, so 10:9 needs 640 * (10/9) / (4/3) = 533 pixels. */
    const int vis_w = 640 * 10 * 3 / (9 * 4);
    vi_borders_t b = { .left = (640 - vis_w) / 2, .right = (640 - vis_w + 1) / 2, .up = 0, .down = 0 };
    vi_write_begin();
    vi_set_borders(b);
    vi_set_xscale(GB_W);
    vi_set_yscale(GB_H);
    /* Sharp scaling: the VI bug that makes libdragon refuse AA_MODE_NONE
     * below 320 pixels needs HSTART < 128; the left border puts us above. */
    if (!smooth_filter) vi_set_aa_mode(VI_AA_MODE_NONE);
    vi_write_end();
}

static uint32_t C(int r, int g, int b) { return graphics_make_color(r, g, b, 255); }

static void text_center(surface_t *s, int y, const char *t) {
    int x = (int)(s->width - strlen(t) * 8) / 2;
    graphics_draw_text(s, x < 0 ? 0 : x, y, t);
}

static void apply_palette(void) {
    for (int i = 0; i < 4; i++)
        gb.dmg_pal[i] = gb_rgb(palettes[palette_idx][i][0], palettes[palette_idx][i][1], palettes[palette_idx][i][2]);
}

/* ----------------------------------------------------------------------
 * input
 * -------------------------------------------------------------------- */
static uint8_t read_keys(joypad_buttons_t b, joypad_inputs_t in) {
    uint8_t k = 0;
    if (b.d_right || in.stick_x > 40) k |= GB_KEY_RIGHT;
    if (b.d_left || in.stick_x < -40) k |= GB_KEY_LEFT;
    if (b.d_up || in.stick_y > 40) k |= GB_KEY_UP;
    if (b.d_down || in.stick_y < -40) k |= GB_KEY_DOWN;
    if (b.a || b.c_down) k |= GB_KEY_A;
    if (b.b || b.c_left) k |= GB_KEY_B;
    if (b.z || b.c_up) k |= GB_KEY_SELECT;
    if (b.start) k |= GB_KEY_START;
    return k;
}

/* ----------------------------------------------------------------------
 * main menu / loading
 * -------------------------------------------------------------------- */
static char status_msg[64];

static void draw_title(surface_t *s) {
    graphics_fill_screen(s, C(16, 20, 40));
    graphics_set_color(C(255, 210, 80), 0);
    text_center(s, 14, "ANG " ANG_VERSION);
    graphics_set_color(C(255, 255, 255), 0);
    text_center(s, 26, "Alles nur geclaudt");
    graphics_set_color(C(150, 160, 200), 0);
    text_center(s, 38, "Game Boy / Color emulator for N64");
    graphics_set_color(C(255, 255, 255), 0);
}

static void progress_cb(uint32_t done, uint32_t total) {
    /* never wait for the screen: that would stall the transfer */
    surface_t *s = display_try_get();
    if (!s) return;
    draw_title(s);
    char buf[64];
    snprintf(buf, sizeof buf, "Reading \"%s\" ...", cart.title);
    text_center(s, 90, buf);
    int w = 240, x = 40, y = 115;
    graphics_draw_box(s, x - 2, y - 2, w + 4, 16, C(255, 255, 255));
    graphics_draw_box(s, x, y, w, 12, C(16, 20, 40));
    graphics_draw_box(s, x, y, (int)(w * done / total), 12, C(80, 200, 120));
    snprintf(buf, sizeof buf, "%lu / %lu KiB", (unsigned long)(done * 16), (unsigned long)(total * 16));
    text_center(s, 140, buf);
    text_center(s, 180, "Do not move the cartridge!");
    display_show(s);
}

static const char *mbc_name(int m) {
    static const char *n[] = {"ROM", "MBC1", "MBC2", "MBC3", "MBC5"};
    return n[m];
}

/* red framed error box */
static void error_box(surface_t *s, int y, const char *title, const char *l1, const char *l2, const char *l3) {
    graphics_draw_box(s, 12, y, 296, 62, C(255, 80, 80));
    graphics_draw_box(s, 14, y + 2, 292, 58, C(70, 10, 10));
    graphics_set_color(C(255, 120, 120), 0);
    text_center(s, y + 7, title);
    graphics_set_color(C(255, 255, 255), 0);
    if (l1) text_center(s, y + 23, l1);
    if (l2) text_center(s, y + 34, l2);
    if (l3) text_center(s, y + 45, l3);
}

/* Konami code (up up down down left right left right B A) in the main menu
 * reveals the dedication. Returns true while the code is being completed, so
 * the final B and A do not also trigger their normal menu actions. */
static bool show_dedication;
/* GBC games that also run on the Game Boy (header 0x143 = 0x80): once the
 * header is read, A (or START) starts them as Game Boy Color games, Z as
 * Game Boy games (no colours, but faster: no double speed) */
static bool play_as_gbc;

static bool konami_step(joypad_buttons_t p) {
    enum { K_UP = 1, K_DOWN, K_LEFT, K_RIGHT, K_B, K_A };
    static const uint8_t seq[10] = {K_UP, K_UP, K_DOWN, K_DOWN, K_LEFT, K_RIGHT, K_LEFT, K_RIGHT, K_B, K_A};
    static int pos;
    /* d-pad or analog stick (the stick also works as d-pad in games) */
    int sx = joypad_get_axis_pressed(JOYPAD_PORT_1, JOYPAD_AXIS_STICK_X);
    int sy = joypad_get_axis_pressed(JOYPAD_PORT_1, JOYPAD_AXIS_STICK_Y);
    int key = p.d_up || sy > 0 ? K_UP : p.d_down || sy < 0 ? K_DOWN :
              p.d_left || sx < 0 ? K_LEFT : p.d_right || sx > 0 ? K_RIGHT :
              p.b ? K_B : p.a ? K_A : 0;
    if (!key) return false;
    if (key == seq[pos]) {
        bool swallow = pos >= 8;
        if (++pos == 10) { show_dedication = true; pos = 0; }
        return swallow;
    }
    /* mismatch: "up" can still start a new code (after up up up keep 2) */
    pos = key == K_UP ? (pos == 2 ? 2 : 1) : 0;
    return false;
}

/* returns true when a game was loaded */
static bool main_menu(void) {
    video_menu_mode();
    bool have_cart = false;
    int err = 0, last_logged = 1;
    int frames = 0;
    for (;;) {
        joypad_poll();
        joypad_buttons_t p = joypad_get_buttons_pressed(JOYPAD_PORT_1);
        if (konami_step(p)) { p.a = 0; p.b = 0; }
        int port = cart_find_tpak();
        /* accessory detection needs a few polls: search ~1 s before reporting */
        bool searching = frames < 60;
        if (frames < 1000) frames++;
        bool no_tpak = port < 0 && !searching;
        int shown_err = have_cart ? 0 : (no_tpak ? -1 : err);
        if (shown_err != last_logged && !searching) {
            if (shown_err) debugf("ANG: ERROR: %s\n", cart_strerror(shown_err));
            else if (port >= 0) debugf("ANG: Transfer Pak found on port %d\n", port + 1);
            last_logged = shown_err;
        }

        /* combo cartridge already read: A starts it in colour */
        if (p.a && have_cart && cart.cgb && !cart.cgb_only) { play_as_gbc = true; break; }
        if (p.a) {
            err = cart_open(port, &cart);
            have_cart = err == 0;
            status_msg[0] = 0;
            if (have_cart && p.a && cart.rom_size + cart.ram_size + 0x100000 > get_memory_size() - 0x80000) {
                err = -7; have_cart = false;
            }
        }
        if (p.b) { have_cart = false; err = 0; }
        bool dmg_ok = have_cart && cart.cgb && !cart.cgb_only;

        surface_t *s = display_get();
        draw_title(s);
        char buf[80];
        int y = 64;
        for (int i = 0; i < 4; i++) {
            joypad_accessory_type_t t = joypad_get_accessory_type(i);
            const char *n = !joypad_is_connected(i) ? "-" :
                t == JOYPAD_ACCESSORY_TYPE_TRANSFER_PAK ? "Transfer Pak" :
                t == JOYPAD_ACCESSORY_TYPE_RUMBLE_PAK ? "Rumble Pak" :
                t == JOYPAD_ACCESSORY_TYPE_CONTROLLER_PAK ? "Controller Pak" :
                t == JOYPAD_ACCESSORY_TYPE_NONE ? "Controller" : "Accessory?";
            snprintf(buf, sizeof buf, "Port %d: %s", i + 1, n);
            graphics_draw_text(s, 64, y, buf);
            y += 10;
        }
        y += 10;
        if (have_cart) {
            graphics_set_color(C(255, 210, 80), 0);
            snprintf(buf, sizeof buf, "Cartridge: %s", cart.title);
            graphics_draw_text(s, 40, y, buf); y += 12;
            graphics_set_color(C(255, 255, 255), 0);
            snprintf(buf, sizeof buf, "Type: %s%s%s  %s", mbc_name(cart.mbc),
                     cart.battery ? "+Batt" : "", cart.rtc ? "+RTC" : "",
                     cart.cgb_only ? "(GBC only)" : cart.cgb ? "(GBC)" : "(GB)");
            graphics_draw_text(s, 40, y, buf); y += 10;
            snprintf(buf, sizeof buf, "ROM: %lu KiB  RAM: %lu KiB", (unsigned long)(cart.rom_size / 1024),
                     (unsigned long)(cart.ram_size / 1024));
            graphics_draw_text(s, 40, y, buf); y += 20;
            graphics_set_color(C(120, 255, 140), 0);
            if (dmg_ok) {
                text_center(s, y, "A: Load as Game Boy Color");
                text_center(s, y + 10, "Z: Load as Game Boy (faster)   B: Back");
            } else {
                text_center(s, y, "START: Load game   B: Back");
            }
        } else if (searching) {
            text_center(s, y, "Searching for Transfer Pak ...");
        } else if (no_tpak) {
            error_box(s, y - 4, "ERROR: No Transfer Pak found",
                      "Insert Transfer Pak into controller.",
                      "Emulator: enable Transfer Pak and",
                      "assign a Game Boy ROM as cartridge.");
        } else if (err) {
            error_box(s, y - 4, "ERROR", cart_strerror(err),
                      err == -2 || err == -3 || err == -4 ? "Reinsert/clean the cartridge," : NULL,
                      "then press A.");
        } else {
            snprintf(buf, sizeof buf, "Transfer Pak found on port %d.", port + 1);
            graphics_set_color(C(120, 255, 140), 0);
            text_center(s, y, buf);
            graphics_set_color(C(255, 255, 255), 0);
            text_center(s, y + 14, "Insert cartridge, then press A");
        }
        if (status_msg[0]) {
            graphics_set_color(C(255, 210, 80), 0);
            text_center(s, 200, status_msg);
        }
        graphics_set_color(C(110, 110, 140), 0);
        text_center(s, 212, "In game: L = menu, hold R = turbo");
        if (show_dedication) {
            graphics_set_color(C(255, 210, 80), 0);
            text_center(s, 226, "dedicated to Gunpei Yokoi");
        }
        graphics_set_color(C(255, 255, 255), 0);
        display_show(s);

        if (have_cart && p.start) { play_as_gbc = true; break; }
        if (dmg_ok && p.z) { play_as_gbc = false; break; }
    }

    /* ---- load ---- */
    free(rom); free(sram);
    rdp_free_buffers();
    rom = malloc(cart.rom_size);
    sram = cart.ram_size ? malloc(cart.ram_size < 0x800 ? 0x800 : cart.ram_size) : NULL;
    if (!rom || (cart.ram_size && !sram)) { snprintf(status_msg, sizeof status_msg, "Not enough memory"); return false; }
    if (sram) memset(sram, 0xFF, cart.ram_size);

    int r = cart_read_rom(&cart, rom, progress_cb);
    if (r) { snprintf(status_msg, sizeof status_msg, "%s", cart_strerror(r)); return false; }
    bool ok = cart_verify_rom(&cart, rom);
    if (cart.ram_size) cart_read_ram(&cart, sram);

    if (!ok) {
        /* many carts have a wrong global checksum; still warn */
        for (;;) {
            joypad_poll();
            joypad_buttons_t p = joypad_get_buttons_pressed(JOYPAD_PORT_1);
            surface_t *s = display_get();
            draw_title(s);
            graphics_set_color(C(255, 200, 80), 0);
            text_center(s, 90, "Checksum mismatch!");
            graphics_set_color(C(255, 255, 255), 0);
            text_center(s, 110, "Possibly a bad contact while reading.");
            text_center(s, 140, "A: Start anyway");
            text_center(s, 152, "B: Cancel (clean cartridge)");
            display_show(s);
            if (p.a) break;
            if (p.b) return false;
        }
    }

    gb_set_dmg_mode(cart.cgb && !cart.cgb_only && !play_as_gbc);
    if (gb_init(&gb, rom, cart.rom_size, sram, cart.ram_size)) {
        snprintf(status_msg, sizeof status_msg, "Unsupported ROM header");
        return false;
    }
    if (cart.rtc) {
        cart_read_rtc(&cart, gb.rtc);
        gb.rtc[0] &= 63; gb.rtc[1] &= 63; gb.rtc[2] &= 31; gb.rtc[4] &= 0xC1;
        memcpy(gb.rtc_latched, gb.rtc, 5);
    }
    apply_palette();
    return true;
}

/* ----------------------------------------------------------------------
 * RDP renderer buffers: one set per surface, so a set is only reused when
 * the RDP is done with it (the surface has been shown and given back)
 * -------------------------------------------------------------------- */
#define RDP_SETS 3
#define RDP_CMD_WORDS 8192
#define RDP_STAGE_BYTES (96 * 1024)
static uint64_t *rdp_cmd[RDP_SETS];
static uint8_t *rdp_stage[RDP_SETS];
static void *rdp_owner[RDP_SETS];

static void rdp_forget_surfaces(void) {
    for (int i = 0; i < RDP_SETS; i++) rdp_owner[i] = NULL;
}

/* between games: the next ROM may need the room */
static void rdp_free_buffers(void) {
    rspq_wait();
    for (int i = 0; i < RDP_SETS; i++) {
        free(rdp_cmd[i]); free(rdp_stage[i]);
        rdp_cmd[i] = NULL; rdp_stage[i] = NULL;
    }
    rdp_forget_surfaces();
}

/* the buffer set of surface s, -1 if there is none (out of memory) */
static int rdp_slot(surface_t *s) {
    if (!rdp_cmd[0]) {
        for (int i = 0; i < RDP_SETS; i++) {
            rdp_cmd[i] = memalign(16, RDP_CMD_WORDS * 8);
            rdp_stage[i] = memalign(16, RDP_STAGE_BYTES);
            if (!rdp_cmd[i] || !rdp_stage[i]) {
                for (int j = 0; j <= i; j++) { free(rdp_cmd[j]); free(rdp_stage[j]); rdp_cmd[j] = NULL; rdp_stage[j] = NULL; }
                rdp_render = false;
                return -1;
            }
        }
    }
    for (int i = 0; i < RDP_SETS; i++) if (rdp_owner[i] == s->buffer) return i;
    for (int i = 0; i < RDP_SETS; i++) if (!rdp_owner[i]) { rdp_owner[i] = s->buffer; return i; }
    rdp_forget_surfaces();   /* surfaces changed */
    rdp_owner[0] = s->buffer;
    return 0;
}

/* ----------------------------------------------------------------------
 * in-game
 * -------------------------------------------------------------------- */
/* The emulator renders straight into the VI framebuffer (cached view), so no
 * per-frame copy is needed; the last shown frame is kept for the pause menu. */
static uint16_t *last_frame;
static int last_stride;

/* Audio. Normally every AI buffer gets exactly the samples the emulator made.
 * A game too heavy for the N64 runs slower than real time and makes fewer
 * samples than the AI plays; padding the gaps sounds scratchy. Instead the
 * samples there are get stretched over the buffer: the sound then slows
 * down with the game, without clicks. */
#ifdef GB_NO_AUDIO
/* built with ./build.sh --no-audio: no sound at all (reference for speed) */
static void audio_on(void) {}
static void audio_off(void) {}
static void feed_audio(void) {}
#else
#define AUDIO_MAX_LEN 2048
static int16_t stretch_in[(AUDIO_MAX_LEN + 1) * 2];
static int16_t audio_last[2];       /* last sample played, for seamless stretching */
static float audio_ratio = 1.0f;    /* smoothed share of a buffer the emulator delivers */

static void feed_audio(void) {
    int len = audio_get_buffer_length();
    if (len > AUDIO_MAX_LEN) len = AUDIO_MAX_LEN;   /* never: 32 kHz gives 640 */
    while (audio_can_write()) {
        uint32_t avail = gb_audio_available(&gb);
        if (avail >= (uint32_t)len) {
            short *buf = audio_write_begin();
            gb_audio_read(&gb, buf, (uint32_t)len);
            audio_last[0] = buf[(len - 1) * 2]; audio_last[1] = buf[(len - 1) * 2 + 1];
            audio_ratio = 1.0f;
            audio_write_end();
            continue;
        }
        /* not enough samples: wait while the AI still has some queued */
        if (audio_get_queued_buffers() > 2) break;
        /* the emulator fell behind: stretch n samples over the buffer, n
         * following the emulator's (smoothed) speed */
        audio_ratio = audio_ratio * 0.75f + 0.25f * (float)avail / (float)len;
        uint32_t n = (uint32_t)(audio_ratio * (float)len);
        if (n > avail) n = avail;
        stretch_in[0] = audio_last[0]; stretch_in[1] = audio_last[1];
        n = gb_audio_read(&gb, &stretch_in[2], n);
        short *buf = audio_write_begin();
        /* point 0 is the last sample played, points 1..n the new ones */
        uint32_t step = (n << 16) / (uint32_t)len;
        for (int i = 0; i < len; i++) {
            uint32_t x = (uint32_t)(i + 1) * step, k = x >> 16;
            int32_t f = (int32_t)(x & 0xFFFF);
            if (k >= n) { k = n; f = 0; }
            for (int c = 0; c < 2; c++) {
                int32_t a = stretch_in[k * 2 + c], b = f ? stretch_in[(k + 1) * 2 + c] : a;
                buf[i * 2 + c] = (int16_t)(a + (int32_t)(((int64_t)(b - a) * f) >> 16));
            }
        }
        audio_last[0] = buf[(len - 1) * 2]; audio_last[1] = buf[(len - 1) * 2 + 1];
        audio_write_end();
    }
}

static void audio_on(void) {
    audio_init(AUDIO_RATE, 4);
    gb_set_audio(&gb, (uint32_t)audio_get_frequency(), ring, RING_FRAMES);
}

static void audio_off(void) { audio_close(); }
#endif

static int save_to_cart(void) {
    if (!cart.ram_size) return 0;
    int r = cart_write_ram(&cart, sram);
    if (r == 0) gb.sram_dirty = false;
    return r;
}

/* returns false to go back to the main menu */
static bool pause_menu(void) {
    int sel = 0;
    char msg[24] = "";
    static uint16_t backup[GB_W * GB_H];
    rspq_wait();   /* the RDP may still be drawing the last picture */
    if (last_frame) {
        data_cache_hit_invalidate(last_frame, (unsigned long)last_stride * 2 * GB_H);
        for (int y = 0; y < GB_H; y++) memcpy(&backup[y * GB_W], &last_frame[y * last_stride], GB_W * 2);
    }
    else
        memset(backup, 0, sizeof backup);
    last_frame = NULL;   /* surfaces get reused by the menu */
    for (;;) {
        joypad_poll();
        joypad_buttons_t p = joypad_get_buttons_pressed(JOYPAD_PORT_1);
        const int N = 9;
        if (p.d_down || p.c_down) sel = (sel + 1) % N;
        if (p.d_up || p.c_up) sel = (sel + N - 1) % N;
        if (p.b || p.l) { memcpy(gbfb, backup, sizeof backup); return true; }
        bool left = p.d_left, act = p.a || p.d_right || left;

        if (act) {
            switch (sel) {
            case 0: memcpy(gbfb, backup, sizeof backup); return true;
            case 1:
                if (!cart.ram_size) { strcpy(msg, "No save RAM"); break; }
                strcpy(msg, "Saving...");
                {
                    int r = save_to_cart();
                    strcpy(msg, r == 0 ? "Saved!" : r == -8 ? "Wrong cartridge!" : "Error!");
                }
                break;
            case 2:
                gb_reset(&gb); apply_palette();
                return true;
            case 3:
                palette_idx = (palette_idx + (left ? NUM_PALETTES - 1 : 1)) % NUM_PALETTES;
                apply_palette();
                break;
            case 4:
                smooth_filter = !smooth_filter;
                video_game_mode();
                break;
            case 5:
                half_frames = !half_frames;
                break;
            case 6:
                mono_audio = !mono_audio;
                break;
            case 7:
                rdp_render = !rdp_render;
                break;
            case 8:
                if (gb.sram_dirty && p.a) {
                    if (!strcmp(msg, "A again = discard")) { memcpy(gbfb, backup, sizeof backup); return false; }
                    strcpy(msg, "A again = discard");
                } else if (p.a) return false;
                break;
            }
        }

        /* render: dimmed game + menu */
        for (int i = 0; i < GB_W * GB_H; i++) {
            uint16_t c = backup[i];
            gbfb[i] = (uint16_t)(((c >> 2) & 0x39CE) | 1);
        }
        surface_t *s = display_get();
        uint8_t *dst = s->buffer;
        for (int y = 0; y < GB_H; y++) memcpy(dst + y * s->stride, &gbfb[y * GB_W], GB_W * 2);

        const char *items[9];
        char pal[24];
        snprintf(pal, sizeof pal, "Palette: %s", palette_names[palette_idx]);
        items[0] = "Resume";
        items[1] = "Save to cartridge";
        items[2] = "Reset";
        items[3] = gb.cgb ? "Palette: (GBC)" : pal;
        items[4] = smooth_filter ? "Filter: smooth" : "Filter: sharp";
        items[5] = half_frames ? "Half frames: on" : "Half frames: off";
        items[6] = mono_audio ? "Sound: mono" : "Sound: stereo";
        items[7] = rdp_render ? "Render: RDP" : "Render: CPU (slow)";
        items[8] = "Main menu";
        graphics_set_color(C(255, 210, 80), 0);
        graphics_draw_text(s, 4, 6, cart.title);
        for (int i = 0; i < N; i++) {
            graphics_set_color(i == sel ? C(120, 255, 140) : C(230, 230, 230), 0);
            graphics_draw_text(s, 4, 22 + i * 11, i == sel ? ">" : " ");
            graphics_draw_text(s, 14, 22 + i * 11, items[i]);
        }
        graphics_set_color(gb.sram_dirty ? C(255, 140, 100) : C(150, 150, 150), 0);
        graphics_draw_text(s, 4, 121, gb.sram_dirty ? "Not saved" : (cart.ram_size ? "Saved" : ""));
        graphics_set_color(C(255, 255, 255), 0);
        graphics_draw_text(s, 4, 133, msg);
        data_cache_hit_writeback(s->buffer, s->stride * GB_H);
        display_show(s);
        feed_audio();
    }
}

static void run_game(void) {
    video_game_mode();
    memset(gbfb, 0, sizeof gbfb);
    gb_set_framebuffer(&gb, gbfb, GB_W);
    last_frame = NULL;   /* video_game_mode() made new surfaces */
    audio_on();

    const uint64_t frame_ticks = (uint64_t)TICKS_PER_SECOND * GB_CYCLES_PER_FRAME / GB_CLOCK;
    uint64_t next = get_ticks();

    for (;;) {
        joypad_poll();
        joypad_buttons_t held = joypad_get_buttons_held(JOYPAD_PORT_1);
        joypad_buttons_t pressed = joypad_get_buttons_pressed(JOYPAD_PORT_1);
        joypad_inputs_t in = joypad_get_inputs(JOYPAD_PORT_1);
        gb.keys = read_keys(held, in);
        gb.mono = mono_audio;   /* gb_reset clears it */

        if (pressed.l) {
            audio_off();
            bool cont = pause_menu();
            if (!cont) break;
            audio_on();
            next = get_ticks();
            continue;
        }

        bool turbo = held.r;
        uint64_t now = get_ticks();
        if (!turbo && now < next) {
            feed_audio();
            continue;
        }
        /* how far behind are we? emulate all due frames, draw only the last
         * one (game speed and audio stay correct, only display rate drops) */
        int todo = turbo ? 4 : 1 + (int)((now - next) / frame_ticks);
        if (todo > MAX_FRAMES_PER_PICTURE) { todo = MAX_FRAMES_PER_PICTURE; next = now; }
        surface_t *s = display_try_get();
        uint16_t *target = s ? (uint16_t *)CachedAddr(s->buffer) : NULL;
        if (target) gb_set_framebuffer(&gb, target, (int)(s->stride / 2));
        int slot = rdp_render && target ? rdp_slot(s) : -1;
        gb.rdp = slot >= 0;
        if (gb.rdp) gb_rdp_begin(&gb, rdp_cmd[slot], RDP_CMD_WORDS, rdp_stage[slot], PhysicalAddr(rdp_stage[slot]), RDP_STAGE_BYTES);
        /* half frames need the previous picture for the other lines */
        gb.interlace = half_frames && target && last_frame && last_frame != target && last_stride == (int)(s->stride / 2);
        if (gb.interlace) gb.field ^= 1;
        for (int i = 0; i < todo; i++) {
            gb.skip_render = !target || i != todo - 1;
            gb_run_frame(&gb);
            next += frame_ticks;
            if (turbo) gb.abuf_r = gb.abuf_w; /* drop audio while fast-forwarding */
            feed_audio();
        }
        if (turbo) next = get_ticks();
        if (s) {
            /* with the RDP the last picture may still be (partly) in the
             * RDP's hands: then the RDP copies the other lines too */
            if (gb.interlace && !gb.rdp) gb_copy_lines(target, last_frame, last_stride, !gb.field);
            data_cache_hit_writeback(target, s->stride * GB_H);   /* lines drawn on the CPU */
            uint32_t staged = 0;
            int words = gb.rdp ? gb_rdp_end(&gb, &staged) : 0;
            if (gb.rdp && (words || gb.interlace)) {
                rdpq_attach(s, NULL);
                /* half pictures: the image of one half's lines (stride doubled) */
                surface_t half = surface_make((uint8_t *)s->buffer + gb.field * s->stride, FMT_RGBA16, GB_W, GB_H / 2, s->stride * 2);
                if (gb.interlace) {
                    int o = !gb.field;
                    surface_t dst = surface_make((uint8_t *)s->buffer + o * s->stride, FMT_RGBA16, GB_W, GB_H / 2, s->stride * 2);
                    surface_t src = surface_make((uint8_t *)last_frame + o * s->stride, FMT_RGBA16, GB_W, GB_H / 2, s->stride * 2);
                    rdpq_set_color_image(&dst);
                    rdpq_set_mode_copy(false);
                    rdpq_tex_blit(&src, 0, 0, NULL);
                }
                if (words) {
                    data_cache_hit_writeback(rdp_cmd[slot], (unsigned long)words * 8);
                    data_cache_hit_writeback(rdp_stage[slot], staged);
                    rdpq_set_color_image(gb.interlace ? &half : s);
                    rdpq_set_mode_standard();
                    rdpq_mode_tlut(TLUT_RGBA16);
                    rdpq_mode_alphacompare(1);
                    rdpq_mode_combiner(RDPQ_COMBINER_TEX);
                    rdpq_mode_dithering(DITHER_NONE_NONE);
                    rdpq_exec(rdp_cmd[slot], words * 8);
                }
                rdpq_detach_show();
            } else {
                display_show(s);
            }
            last_frame = target;
            last_stride = (int)(s->stride / 2);
        }
        gb.rdp = false;
    }
    audio_off();
}

/* libdragon registers its accessory detection (Transfer Pak probe) only via a
 * constructor in joypad_accessory.o. The tpak_* API does not reference that
 * object, so without this the linker drops it and no Transfer Pak is ever
 * detected. Referencing one of its public functions forces it into the link. */
void (*volatile keep_accessory_detection)(joypad_port_t, bool) = joypad_set_rumble_active;

int main(void) {
    debug_init_isviewer();
    joypad_init();
    timer_init();
    display_init(RESOLUTION_320x240, DEPTH_16_BPP, 2, GAMMA_NONE, FILTERS_RESAMPLE);
    rdpq_init();

    for (;;) {
        if (main_menu()) run_game();
    }
}
