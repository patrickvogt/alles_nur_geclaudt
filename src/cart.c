/*
 * cart.c - dump ROM / SRAM of a Game Boy cartridge via the Transfer Pak.
 *
 * The Transfer Pak exposes the cartridge bus: we can read the GB address
 * space 0x0000-0xBFFF and write to it, which lets us drive the cartridge's
 * own MBC (bank switching) exactly like a Game Boy would.
 */
#include <libdragon.h>
#include <joybus_accessory.h>
#include <string.h>
#include "cart.h"
#include "gb.h"

/* ----------------------------------------------------------------------
 * Transfer Pak access
 *
 * The joybus moves 32 bytes per transaction and takes about 1.5 ms for
 * one, so the transfer speed is set by the number of transactions. Unlike
 * libdragon's tpak_read/tpak_write, this code
 *  - sets the Transfer Pak bank register only when it changes (tpak_read
 *    sets it on every call, tpak_write on every MBC register write),
 *  - keeps two reads queued, so the next one starts the moment the
 *    previous one ends (the SI interrupt starts it, not the main loop),
 *  - checks the CRC of every block and reads just that block again
 *    instead of failing the whole ROM's checksum at the end.
 * The Transfer Pak shows the cartridge's 16 KiB bank "bank" of the GB
 * address space (0: 0x0000, 1: 0x4000, 2: 0x8000) at 0xC000-0xFFFF.
 * ---------------------------------------------------------------------- */
#define TP_BANK  0xA000
#define TP_DATA  0xC000
#define BLK      32

static int tp_bank = -1;   /* current bank register value, -1 = unknown */

/* address with its 5-bit checksum (as libdragon's joybus_accessory.c) */
static uint16_t acc_addr(uint16_t addr) {
    static const uint8_t xor_table[16] = {0, 0, 0, 0, 0, 0x15, 0x1F, 0x0B, 0x16, 0x19, 0x07, 0x0E, 0x1C, 0x0D, 0x1A, 0x01};
    uint16_t c = 0;
    addr &= 0xFFE0;
    for (int i = 15; i >= 5; i--) if ((addr >> i) & 1) c ^= xor_table[i];
    return addr | (c & 0x1F);
}

static uint8_t acc_crc(const uint8_t *d) {
    unsigned crc = 0;
    for (int i = 0; i < BLK; i++) {
        unsigned x = crc ^ d[i];
        crc = 0;
        if (x & 0x80) crc ^= 0x89;
        if (x & 0x40) crc ^= 0x86;
        if (x & 0x20) crc ^= 0x43;
        if (x & 0x10) crc ^= 0xE3;
        if (x & 0x08) crc ^= 0xB3;
        if (x & 0x04) crc ^= 0x9B;
        if (x & 0x02) crc ^= 0x8F;
        if (x & 0x01) crc ^= 0x85;
    }
    return (uint8_t)crc;
}

static int acc_write(int port, uint16_t addr, const uint8_t *data) {
    /* like tpak_write, the reply CRC is not checked: RAM writes are verified
     * by reading them back, register writes show in the data read later */
    int r = joybus_accessory_write(port, addr, data);
    return r == JOYBUS_ACCESSORY_IO_STATUS_NO_PAK ? -2 : 0;
}

static int tp_set_bank(int port, int bank) {
    if (bank == tp_bank) return 0;
    uint8_t buf[BLK];
    memset(buf, bank, sizeof buf);
    tp_bank = -1;
    int r = acc_write(port, TP_BANK, buf);
    if (!r) tp_bank = bank;
    return r;
}

/* write v to GB address addr (an MBC register) */
static int reg(int port, uint16_t addr, uint8_t v) {
    uint8_t buf[BLK];
    memset(buf, v, sizeof buf);
    int r = tp_set_bank(port, addr >> 14);
    return r ? r : acc_write(port, (uint16_t)(TP_DATA + (addr & 0x3FFF)), buf);
}

/* one queued read: the SI interrupt copies the reply into the slot */
typedef struct {
    uint8_t out[64] __attribute__((aligned(8)));
    volatile bool done;
} rd_slot_t;
static rd_slot_t slots[2] = {{.done = true}, {.done = true}};

static void rd_done(uint64_t *out, void *ctx) {
    rd_slot_t *sl = ctx;
    memcpy(sl->out, out, sizeof sl->out);
    sl->done = true;
}

static void rd_start(int port, uint16_t addr, rd_slot_t *sl) {
    uint8_t in[64] __attribute__((aligned(8)));
    memset(in, 0, sizeof in);
    uint16_t a = acc_addr(addr);
    int i = port;                 /* one 0x00 byte skips each port before it */
    in[i++] = 3;                  /* send: command + address */
    in[i++] = BLK + 1;            /* receive: data + CRC */
    in[i++] = 0x02;               /* accessory read */
    in[i++] = (uint8_t)(a >> 8);
    in[i++] = (uint8_t)a;
    i += BLK + 1;
    in[i] = 0xFE;
    in[63] = 0x01;
    sl->done = false;
    joybus_exec_async(in, rd_done, sl);
}

/* a block whose CRC was wrong: read it again until the CRC matches, or
 * until two reads agree (then the CRC itself was garbled) */
static int rd_retry(int port, uint16_t addr, uint8_t *dst, const uint8_t *first) {
    uint8_t prev[BLK], cur[BLK] __attribute__((aligned(8)));
    memcpy(prev, first, BLK);
    for (int t = 0; t < 8; t++) {
        int r = joybus_accessory_read(port, addr, cur);
        if (r == JOYBUS_ACCESSORY_IO_STATUS_NO_PAK) return -2;
        if (r == JOYBUS_ACCESSORY_IO_STATUS_OK || memcmp(cur, prev, BLK) == 0) {
            memcpy(dst, cur, BLK);
            return 0;
        }
        memcpy(prev, cur, BLK);
    }
    return -5;
}

/* read len bytes (a multiple of 32) from Transfer Pak address taddr on */
static int tp_read(int port, uint16_t taddr, uint8_t *dst, uint32_t len) {
    uint32_t n = len / BLK, issued = 0;
    int err = 0;
    while (issued < n && issued < 2) { rd_start(port, (uint16_t)(taddr + issued * BLK), &slots[issued & 1]); issued++; }
    for (uint32_t k = 0; k < n; k++) {
        rd_slot_t *sl = &slots[k & 1];
        while (!sl->done) {}
        __asm__ volatile("" ::: "memory");   /* sl->out was written by the interrupt */
        const uint8_t *d = &sl->out[port + 5];
        uint8_t crc = sl->out[port + 5 + BLK];
        uint8_t *o = dst + k * BLK;
        bool ok = acc_crc(d) == crc;
        if (ok) memcpy(o, d, BLK);
        else {
            uint8_t first[BLK];
            memcpy(first, d, BLK);
            if (!err) err = rd_retry(port, (uint16_t)(taddr + k * BLK), o, first);
        }
        if (err) break;
        if (issued < n) { rd_start(port, (uint16_t)(taddr + issued * BLK), sl); issued++; }
    }
    /* a slot still queued must finish before the slots are used again */
    for (int i = 0; i < 2; i++) while (!slots[i].done) {}
    return err;
}

/* read len bytes (a multiple of 32) at GB address addr */
static int read_block(int port, uint16_t addr, uint8_t *dst, uint32_t len) {
    while (len) {
        uint32_t n = 0x4000 - (addr & 0x3FFF);
        if (n > len) n = len;
        int r = tp_set_bank(port, addr >> 14);
        if (!r) r = tp_read(port, (uint16_t)(TP_DATA + (addr & 0x3FFF)), dst, n);
        if (r) return r == -2 ? -2 : -5;
        dst += n; addr = (uint16_t)(addr + n); len -= n;
    }
    return 0;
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

int cart_open(int port, cart_info_t *ci) {
    memset(ci, 0, sizeof *ci);
    ci->port = port;
    if (port < 0) return -1;
    int r = tpak_init(port);
    tp_bank = -1;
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
    tp_bank = -1;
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

/* write len bytes (a multiple of 32) at GB address addr */
static int write_block(int port, uint16_t addr, const uint8_t *src, uint32_t len) {
    for (; len; len -= BLK, addr = (uint16_t)(addr + BLK), src += BLK) {
        int r = tp_set_bank(port, addr >> 14);
        if (!r) r = acc_write(port, (uint16_t)(TP_DATA + (addr & 0x3FFF)), src);
        if (r) return -6;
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
        uint8_t buf[BLK];
        reg(p, 0x4000, (uint8_t)(0x08 + i));
        r = read_block(p, 0xA000, buf, BLK);
        rtc[i] = buf[0];
    }
    reg(p, 0x4000, 0x00);
    reg(p, 0x0000, 0x00);
    return r;
}
