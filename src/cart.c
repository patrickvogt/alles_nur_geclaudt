/*
 * cart.c - dump ROM / SRAM of a Game Boy cartridge via the Transfer Pak.
 *
 * The Transfer Pak exposes the cartridge bus: we can read the GB address
 * space 0x0000-0xBFFF and write to it, which lets us drive the cartridge's
 * own MBC (bank switching) exactly like a Game Boy would.
 */
#include <libdragon.h>
#include <string.h>
#include "cart.h"
#include "gb.h"

#define CHUNK 0x400

static uint8_t xfer[CHUNK] __attribute__((aligned(16)));

static int reg(int port, uint16_t addr, uint8_t v) {
    uint8_t buf[32] __attribute__((aligned(16)));
    memset(buf, v, sizeof buf);
    return tpak_write(port, addr, buf, sizeof buf);
}

int cart_find_tpak(void) {
    for (int p = 0; p < 4; p++)
        if (joypad_get_accessory_type(p) == JOYPAD_ACCESSORY_TYPE_TRANSFER_PAK)
            return p;
    return -1;
}

const char *cart_strerror(int err) {
    switch (err) {
    case -1: return "No Transfer Pak found";
    case -2: return "No cartridge in Transfer Pak";
    case -3: return "Bad cartridge contact";
    case -4: return "Invalid header - clean cartridge";
    case -5: return "Read error";
    case -6: return "Write error";
    case -7: return "ROM too large for RAM";
    case -8: return "Different cartridge inserted";
    default: return "Unknown error";
    }
}

static int read_block(int port, uint16_t addr, uint8_t *dst, uint32_t len) {
    while (len) {
        uint32_t n = len > CHUNK ? CHUNK : len;
        if (tpak_read(port, addr, xfer, (uint16_t)n) != 0) return -5;
        memcpy(dst, xfer, n);
        dst += n; addr += n; len -= n;
    }
    return 0;
}

int cart_open(int port, cart_info_t *ci) {
    memset(ci, 0, sizeof *ci);
    ci->port = port;
    if (port < 0) return -1;
    int r = tpak_init(port);
    if (r == TPAK_ERROR_NO_TPAK) return -1;
    if (r == TPAK_ERROR_NO_CARTRIDGE) return -2;
    if (r != 0) return -3;

    /* put MBC into a known state (MBC1 mode 0, bank 1, RAM disabled) */
    reg(port, 0x0000, 0x00);
    reg(port, 0x6000, 0x00);
    reg(port, 0x4000, 0x00);
    reg(port, 0x2000, 0x01);

    uint8_t h[0x160];
    if (read_block(port, 0x0000, h, sizeof h) != 0) return -5;
    memcpy(ci->header, h, sizeof ci->header);

    /* header checksum */
    uint8_t x = 0;
    for (int i = 0x134; i <= 0x14C; i++) x = (uint8_t)(x - h[i] - 1);
    if (x != h[0x14D]) return -4;

    ci->type = h[0x147];
    ci->mbc = gb_header_mbc(h);
    ci->rom_size = gb_header_rom_size(h);
    ci->ram_size = gb_header_ram_size(h);
    ci->cgb = (h[0x143] & 0x80) != 0;
    ci->cgb_only = h[0x143] == 0xC0;
    ci->global_checksum = (uint16_t)((h[0x14E] << 8) | h[0x14F]);
    switch (ci->type) {
    case 0x03: case 0x06: case 0x09: case 0x0D: case 0x0F: case 0x10:
    case 0x13: case 0x1B: case 0x1E: case 0xFF: ci->battery = true;
    }
    ci->rtc = ci->type == 0x0F || ci->type == 0x10;

    int tl = ci->cgb ? 11 : 16;
    for (int i = 0; i < tl; i++) {
        char c = (char)h[0x134 + i];
        if (!c) break;
        ci->title[i] = (c >= 32 && c < 127) ? c : '?';
    }
    return 0;
}

bool cart_still_same(cart_info_t *ci) {
    if (tpak_init(ci->port) != 0) return false;
    reg(ci->port, 0x0000, 0x00);
    reg(ci->port, 0x6000, 0x00);
    uint8_t h[0x160];
    if (read_block(ci->port, 0x0000, h, sizeof h) != 0) return false;
    return memcmp(h + 0x134, ci->header + 0x134, 0x150 - 0x134) == 0;
}

/* read ROM bank b (16 KiB) to dst */
static int read_bank(cart_info_t *ci, uint32_t b, uint8_t *dst) {
    int p = ci->port;
    uint16_t src = 0x4000;
    switch (ci->mbc) {
    case MBC_NONE:
        src = (uint16_t)(b * 0x4000);
        break;
    case MBC_1:
        if (b && (b & 0x1F) == 0) {
            /* banks 0x20/0x40/0x60 are only reachable through 0x0000 in mode 1 */
            reg(p, 0x4000, (uint8_t)(b >> 5));
            reg(p, 0x6000, 0x01);
            src = 0x0000;
        } else {
            reg(p, 0x6000, 0x00);
            reg(p, 0x2000, (uint8_t)(b & 0x1F));
            reg(p, 0x4000, (uint8_t)((b >> 5) & 3));
        }
        break;
    case MBC_2:
        reg(p, 0x2100, (uint8_t)b);
        break;
    case MBC_3:
        reg(p, 0x2000, (uint8_t)b);
        break;
    default: /* MBC5 */
        reg(p, 0x2000, (uint8_t)(b & 0xFF));
        reg(p, 0x3000, (uint8_t)(b >> 8));
        break;
    }
    if (b == 0) src = 0x0000;
    int r = read_block(p, src, dst, 0x4000);
    if (ci->mbc == MBC_1) { reg(p, 0x6000, 0x00); reg(p, 0x4000, 0x00); }
    return r;
}

int cart_read_rom(cart_info_t *ci, uint8_t *dst, cart_progress_t cb) {
    uint32_t banks = ci->rom_size / 0x4000;
    for (uint32_t b = 0; b < banks; b++) {
        int r = -5;
        for (int tries = 0; tries < 3 && r; tries++) r = read_bank(ci, b, dst + b * 0x4000);
        if (r) return r;
        if (cb) cb(b + 1, banks);
    }
    return 0;
}

bool cart_verify_rom(cart_info_t *ci, const uint8_t *rom) {
    uint16_t sum = 0;
    for (uint32_t i = 0; i < ci->rom_size; i++)
        if (i != 0x14E && i != 0x14F) sum += rom[i];
    return sum == ci->global_checksum;
}

static void ram_on(cart_info_t *ci) {
    reg(ci->port, 0x0000, 0x0A);
    if (ci->mbc == MBC_1) reg(ci->port, 0x6000, 0x01);
}

static void ram_off(cart_info_t *ci) {
    if (ci->mbc == MBC_1) { reg(ci->port, 0x6000, 0x00); reg(ci->port, 0x4000, 0x00); }
    if (ci->mbc == MBC_3 || ci->mbc == MBC_5) reg(ci->port, 0x4000, 0x00);
    reg(ci->port, 0x0000, 0x00);
}

int cart_read_ram(cart_info_t *ci, uint8_t *dst) {
    if (!ci->ram_size) return 0;
    ram_on(ci);
    int r = 0;
    if (ci->mbc == MBC_2) {
        r = read_block(ci->port, 0xA000, dst, 0x200);
        for (int i = 0; i < 0x200; i++) dst[i] |= 0xF0;
    } else {
        uint32_t banks = ci->ram_size >= 0x2000 ? ci->ram_size / 0x2000 : 1;
        uint32_t len = ci->ram_size >= 0x2000 ? 0x2000 : ci->ram_size;
        for (uint32_t b = 0; b < banks && !r; b++) {
            reg(ci->port, 0x4000, (uint8_t)b);
            r = read_block(ci->port, 0xA000, dst + b * 0x2000, len);
        }
    }
    ram_off(ci);
    return r;
}

static int write_block(int port, uint16_t addr, const uint8_t *src, uint32_t len) {
    while (len) {
        uint32_t n = len > CHUNK ? CHUNK : len;
        memcpy(xfer, src, n);
        if (tpak_write(port, addr, xfer, (uint16_t)n) != 0) return -6;
        src += n; addr += n; len -= n;
    }
    return 0;
}

int cart_write_ram(cart_info_t *ci, const uint8_t *src) {
    if (!ci->ram_size) return 0;
    if (!cart_still_same(ci)) return -8;
    ram_on(ci);
    int r = 0;
    static uint8_t check[0x2000] __attribute__((aligned(16)));
    if (ci->mbc == MBC_2) {
        r = write_block(ci->port, 0xA000, src, 0x200);
        if (!r) r = read_block(ci->port, 0xA000, check, 0x200);
        for (int i = 0; !r && i < 0x200; i++)
            if (((check[i] ^ src[i]) & 0x0F) != 0) r = -6;
    } else {
        uint32_t banks = ci->ram_size >= 0x2000 ? ci->ram_size / 0x2000 : 1;
        uint32_t len = ci->ram_size >= 0x2000 ? 0x2000 : ci->ram_size;
        for (uint32_t b = 0; b < banks && !r; b++) {
            reg(ci->port, 0x4000, (uint8_t)b);
            r = write_block(ci->port, 0xA000, src + b * 0x2000, len);
            if (!r) r = read_block(ci->port, 0xA000, check, len);
            if (!r && memcmp(check, src + b * 0x2000, len) != 0) r = -6;
        }
    }
    ram_off(ci);
    return r;
}

int cart_read_rtc(cart_info_t *ci, uint8_t rtc[5]) {
    if (!ci->rtc) return 0;
    int p = ci->port;
    reg(p, 0x0000, 0x0A);
    reg(p, 0x6000, 0x00);
    reg(p, 0x6000, 0x01);   /* latch */
    int r = 0;
    for (int i = 0; i < 5 && !r; i++) {
        uint8_t buf[32] __attribute__((aligned(16)));
        reg(p, 0x4000, (uint8_t)(0x08 + i));
        r = tpak_read(p, 0xA000, buf, 32) ? -5 : 0;
        rtc[i] = buf[0];
    }
    reg(p, 0x4000, 0x00);
    reg(p, 0x0000, 0x00);
    return r;
}
