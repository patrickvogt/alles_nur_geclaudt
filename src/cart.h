/* cart.h - reading/writing a real Game Boy cartridge through the N64 Transfer Pak */
#ifndef CART_H
#define CART_H

#include <stdint.h>
#include <stdbool.h>

typedef struct {
    int port;
    uint8_t header[0x150];
    char title[17];
    int mbc;
    uint8_t type;
    uint32_t rom_size, ram_size;
    bool cgb, cgb_only, battery, rtc;
    uint16_t global_checksum;
} cart_info_t;

typedef void (*cart_progress_t)(uint32_t done, uint32_t total);

int  cart_find_tpak(void);                 /* first port with a Transfer Pak, or -1 */
int  cart_open(int port, cart_info_t *ci); /* 0 ok, <0 error */
const char *cart_strerror(int err);
int  cart_read_rom(cart_info_t *ci, uint8_t *dst, cart_progress_t cb);
bool cart_verify_rom(cart_info_t *ci, const uint8_t *rom);
int  cart_read_ram(cart_info_t *ci, uint8_t *dst);
int  cart_write_ram(cart_info_t *ci, const uint8_t *src);
int  cart_read_rtc(cart_info_t *ci, uint8_t rtc[5]);
bool cart_still_same(cart_info_t *ci);     /* re-reads header, compares */

#endif
