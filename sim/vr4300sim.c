/*
 * vr4300sim.c - small MIPS III (VR4300) simulator with a timing model, used to
 * estimate how fast the N64 build of the GB core runs.
 *
 * Timing model (per NEC VR4300 user manual / N64 measurements):
 *   - 1 cycle per instruction (5-stage pipeline, branch delay slots)
 *   - load-use interlock: +1 cycle if an instruction reads the register
 *     loaded by the immediately preceding load
 *   - MULT 5, MULTU 6, DMULT 8, DMULTU 8, DIV 37, DIVU 37, DDIV 69, DDIVU 69
 *     cycles latency until HI/LO can be read
 *   - I-cache 16 KiB direct mapped, 32 B lines; D-cache 8 KiB direct mapped,
 *     16 B lines, write-back + write-allocate
 *   - miss penalties are parameters (RDRAM latency) - reported separately
 *
 * usage: vr4300sim <flat.bin> <mode> <frames> [rom]
 * Output: instructions, base cycles (incl. interlocks), I/D misses, writebacks
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

#define RAM_SIZE (8u << 20)
#define LOAD_ADDR 0x00000400u
#define ROM_ADDR 0x00600000u

static uint8_t *ram;
static int64_t R[32];
static int64_t HI, LO;
static uint32_t pc, npc;

#define PROF_N 65536
static uint64_t prof_i[PROF_N], prof_c[PROF_N];
static uint64_t n_insn, cycles, imiss, dmiss, dwb, hilo_ready, n_loads, n_stores, n_ldi;
static uint32_t itag[512];
static uint8_t ivalid[512];
static uint32_t dtag[512];
static uint8_t dvalid[512], ddirty[512];

static void die(const char *m) { fprintf(stderr, "sim: %s at pc=%08X\n", m, pc); exit(2); }

static inline uint32_t phys(uint32_t a) {
    a &= 0x1FFFFFFF;
    if (a >= RAM_SIZE) { fprintf(stderr, "bad addr %08X pc=%08X\n", a, pc); exit(2); }
    return a;
}

static inline void icache(uint32_t pa) {
    uint32_t idx = (pa >> 5) & 511, tag = pa >> 14;
    if (!ivalid[idx] || itag[idx] != tag) { ivalid[idx] = 1; itag[idx] = tag; imiss++; }
}
static inline void dcache(uint32_t pa, int store) {
    uint32_t idx = (pa >> 4) & 511, tag = pa >> 13;
    if (!dvalid[idx] || dtag[idx] != tag) {
        if (dvalid[idx] && ddirty[idx]) dwb++;
        dvalid[idx] = 1; dtag[idx] = tag; ddirty[idx] = 0; dmiss++;
    }
    if (store) ddirty[idx] = 1;
}

static inline uint64_t rdmem(uint32_t a, int n) {
    uint32_t p = phys(a);
    if (p & (n - 1)) die("unaligned load");
    dcache(p, 0); n_loads++;
    uint64_t v = 0;
    for (int i = 0; i < n; i++) v = (v << 8) | ram[p + i];
    return v;
}
static inline void wrmem(uint32_t a, int n, uint64_t v) {
    uint32_t p = phys(a);
    if (p & (n - 1)) die("unaligned store");
    dcache(p, 1); n_stores++;
    for (int i = n - 1; i >= 0; i--) { ram[p + i] = (uint8_t)v; v >>= 8; }
}

static inline int64_t sx32(uint64_t v) { return (int64_t)(int32_t)(uint32_t)v; }

static void put32(uint32_t a, uint32_t v) { uint32_t p = phys(a); ram[p] = v >> 24; ram[p+1] = v >> 16; ram[p+2] = v >> 8; ram[p+3] = v; }
static uint32_t get32(uint32_t a) { uint32_t p = phys(a); return (ram[p]<<24)|(ram[p+1]<<16)|(ram[p+2]<<8)|ram[p+3]; }

static void run(void) {
    int last_load_reg = 0;
    for (;;) {
        uint32_t ipa = phys(pc);
        uint64_t c0 = cycles + dmiss * 40 + dwb * 25 + imiss * 50;
        uint32_t pidx = ((ipa - LOAD_ADDR) >> 2) & (PROF_N - 1);
        icache(ipa);
        uint32_t in = (ram[ipa] << 24) | (ram[ipa+1] << 16) | (ram[ipa+2] << 8) | ram[ipa+3];
        uint32_t op = in >> 26, rs = (in >> 21) & 31, rt = (in >> 16) & 31, rd = (in >> 11) & 31;
        uint32_t sa = (in >> 6) & 31, fn = in & 63;
        int64_t imm = (int16_t)(in & 0xFFFF);
        uint64_t uimm = in & 0xFFFF;
        uint32_t cur = pc;
        pc = npc;
        npc = pc + 4;
        n_insn++;
        cycles++;
        prof_i[pidx]++;
        { static uint32_t lastidx; static uint64_t lastc0; prof_c[lastidx] += c0 - lastc0; lastidx = pidx; lastc0 = c0; }

        /* load-use interlock */
        if (last_load_reg) {
            int reads_rt = op == 0 || op == 4 || op == 5 || op == 0x14 || op == 0x15 || (op >= 0x28 && op <= 0x2E) || op == 0x3F ||
                           op == 0x22 || op == 0x26 || op == 0x1A || op == 0x1B;
            if ((int)rs == last_load_reg || (reads_rt && (int)rt == last_load_reg)) { cycles++; n_ldi++; }
        }
        last_load_reg = 0;

        uint64_t a = (uint64_t)R[rs], b = (uint64_t)R[rt];
        uint32_t ea = (uint32_t)(a + imm);
        int64_t res;
#define WR(r, v) do { if (r) R[r] = (v); } while (0)
#define BR(cond) do { if (cond) npc = pc + ((uint32_t)imm << 2); } while (0)
#define BRL(cond) do { if (cond) npc = pc + ((uint32_t)imm << 2); else { pc = npc; npc = pc + 4; } } while (0)
#define HILO(lat) do { hilo_ready = cycles + (lat); } while (0)
#define WAITHILO() do { if (cycles < hilo_ready) cycles = hilo_ready; } while (0)
        switch (op) {
        case 0x00:
            switch (fn) {
            case 0x00: WR(rd, sx32((uint32_t)b << sa)); break;
            case 0x02: WR(rd, sx32((uint32_t)b >> sa)); break;
            case 0x03: WR(rd, sx32((uint32_t)((int32_t)b >> sa))); break;
            case 0x04: WR(rd, sx32((uint32_t)b << (a & 31))); break;
            case 0x06: WR(rd, sx32((uint32_t)b >> (a & 31))); break;
            case 0x07: WR(rd, sx32((uint32_t)((int32_t)b >> (a & 31)))); break;
            case 0x08: npc = (uint32_t)a; break;
            case 0x09: WR(rd, sx32(cur + 8)); npc = (uint32_t)a; break;
            case 0x0C: die("syscall");
            case 0x0D: return; /* break = end of program */
            case 0x0F: break;
            case 0x10: WAITHILO(); WR(rd, HI); break;
            case 0x11: HI = (int64_t)a; break;
            case 0x12: WAITHILO(); WR(rd, LO); break;
            case 0x13: LO = (int64_t)a; break;
            case 0x14: WR(rd, (int64_t)(b << (a & 63))); break;
            case 0x16: WR(rd, (int64_t)(b >> (a & 63))); break;
            case 0x17: WR(rd, (int64_t)b >> (a & 63)); break;
            case 0x18: { int64_t p = (int64_t)(int32_t)a * (int32_t)b; LO = sx32(p); HI = sx32((uint64_t)p >> 32); HILO(5); break; }
            case 0x19: { uint64_t p = (uint64_t)(uint32_t)a * (uint32_t)b; LO = sx32(p); HI = sx32(p >> 32); HILO(6); break; }
            case 0x1A: if ((int32_t)b) { LO = sx32((uint32_t)((int32_t)a / (int32_t)b)); HI = sx32((uint32_t)((int32_t)a % (int32_t)b)); } HILO(37); break;
            case 0x1B: if ((uint32_t)b) { LO = sx32((uint32_t)a / (uint32_t)b); HI = sx32((uint32_t)a % (uint32_t)b); } HILO(37); break;
            case 0x1C: { __int128 p = (__int128)(int64_t)a * (int64_t)b; LO = (int64_t)p; HI = (int64_t)(p >> 64); HILO(8); break; }
            case 0x1D: { unsigned __int128 p = (unsigned __int128)a * b; LO = (int64_t)p; HI = (int64_t)(p >> 64); HILO(8); break; }
            case 0x1E: if (b) { LO = (int64_t)a / (int64_t)b; HI = (int64_t)a % (int64_t)b; } HILO(69); break;
            case 0x1F: if (b) { LO = (int64_t)(a / b); HI = (int64_t)(a % b); } HILO(69); break;
            case 0x20: case 0x21: WR(rd, sx32(a + b)); break;
            case 0x22: case 0x23: WR(rd, sx32(a - b)); break;
            case 0x24: WR(rd, (int64_t)(a & b)); break;
            case 0x25: WR(rd, (int64_t)(a | b)); break;
            case 0x26: WR(rd, (int64_t)(a ^ b)); break;
            case 0x27: WR(rd, (int64_t)~(a | b)); break;
            case 0x2A: WR(rd, (int64_t)a < (int64_t)b); break;
            case 0x2B: WR(rd, a < b); break;
            case 0x2C: case 0x2D: WR(rd, (int64_t)(a + b)); break;
            case 0x2E: case 0x2F: WR(rd, (int64_t)(a - b)); break;
            case 0x30: case 0x31: case 0x32: case 0x33: case 0x36: break; /* traps: never taken here */
            case 0x34: if (a == b) die("trap (division by zero?)"); break;
            case 0x38: WR(rd, (int64_t)(b << sa)); break;
            case 0x3A: WR(rd, (int64_t)(b >> sa)); break;
            case 0x3B: WR(rd, (int64_t)b >> sa); break;
            case 0x3C: WR(rd, (int64_t)(b << (sa + 32))); break;
            case 0x3E: WR(rd, (int64_t)(b >> (sa + 32))); break;
            case 0x3F: WR(rd, (int64_t)b >> (sa + 32)); break;
            default: die("unknown SPECIAL");
            }
            break;
        case 0x01:
            switch (rt) {
            case 0x00: BR((int64_t)a < 0); break;
            case 0x01: BR((int64_t)a >= 0); break;
            case 0x02: BRL((int64_t)a < 0); break;
            case 0x03: BRL((int64_t)a >= 0); break;
            case 0x10: R[31] = sx32(cur + 8); BR((int64_t)a < 0); break;
            case 0x11: R[31] = sx32(cur + 8); BR((int64_t)a >= 0); break;
            default: die("unknown REGIMM");
            }
            break;
        case 0x02: npc = (pc & 0xF0000000) | ((in & 0x3FFFFFF) << 2); break;
        case 0x03: R[31] = sx32(cur + 8); npc = (pc & 0xF0000000) | ((in & 0x3FFFFFF) << 2); break;
        case 0x04: BR(a == b); break;
        case 0x05: BR(a != b); break;
        case 0x06: BR((int64_t)a <= 0); break;
        case 0x07: BR((int64_t)a > 0); break;
        case 0x08: case 0x09: WR(rt, sx32(a + imm)); break;
        case 0x0A: WR(rt, (int64_t)a < imm); break;
        case 0x0B: WR(rt, a < (uint64_t)imm); break;
        case 0x0C: WR(rt, (int64_t)(a & uimm)); break;
        case 0x0D: WR(rt, (int64_t)(a | uimm)); break;
        case 0x0E: WR(rt, (int64_t)(a ^ uimm)); break;
        case 0x0F: WR(rt, sx32((uint32_t)uimm << 16)); break;
        case 0x14: BRL(a == b); break;
        case 0x15: BRL(a != b); break;
        case 0x16: BRL((int64_t)a <= 0); break;
        case 0x17: BRL((int64_t)a > 0); break;
        case 0x18: case 0x19: WR(rt, (int64_t)(a + imm)); break;
        case 0x20: res = (int8_t)rdmem(ea, 1); WR(rt, res); last_load_reg = rt; break;
        case 0x21: res = (int16_t)rdmem(ea, 2); WR(rt, res); last_load_reg = rt; break;
        case 0x23: res = sx32(rdmem(ea, 4)); WR(rt, res); last_load_reg = rt; break;
        case 0x24: WR(rt, (int64_t)rdmem(ea, 1)); last_load_reg = rt; break;
        case 0x25: WR(rt, (int64_t)rdmem(ea, 2)); last_load_reg = rt; break;
        case 0x27: WR(rt, (int64_t)rdmem(ea, 4)); last_load_reg = rt; break;
        case 0x37: WR(rt, (int64_t)rdmem(ea, 8)); last_load_reg = rt; break;
        case 0x22: case 0x26: { /* LWL / LWR */
            uint32_t w = (uint32_t)rdmem(ea & ~3u, 4), by = ea & 3, old = (uint32_t)b, r;
            if (op == 0x22) r = (w << (8 * by)) | (by ? (old & ((1u << (8 * by)) - 1)) : 0);
            else { uint32_t sh = 8 * (3 - by); r = (w >> sh) | (sh ? (old & ~(0xFFFFFFFFu >> sh)) : 0); }
            WR(rt, sx32(r)); last_load_reg = rt; break;
        }
        case 0x1A: case 0x1B: { /* LDL / LDR */
            uint64_t w = rdmem(ea & ~7u, 8), old = b, r; uint32_t by = ea & 7;
            if (op == 0x1A) r = (w << (8 * by)) | (by ? (old & ((1ull << (8 * by)) - 1)) : 0);
            else { uint32_t sh = 8 * (7 - by); r = (w >> sh) | (sh ? (old & ~(~0ull >> sh)) : 0); }
            WR(rt, (int64_t)r); last_load_reg = rt; break;
        }
        case 0x28: wrmem(ea, 1, b); break;
        case 0x29: wrmem(ea, 2, b); break;
        case 0x2B: wrmem(ea, 4, b); break;
        case 0x3F: wrmem(ea, 8, b); break;
        case 0x2A: case 0x2E: { /* SWL / SWR */
            uint32_t w = (uint32_t)rdmem(ea & ~3u, 4), by = ea & 3, v = (uint32_t)b, r;
            n_loads--;
            if (op == 0x2A) r = by ? ((w & ~(0xFFFFFFFFu >> (8 * by))) | (v >> (8 * by))) : v;
            else { uint32_t sh = 8 * (3 - by); r = sh ? ((w & ~(0xFFFFFFFFu << sh)) | (v << sh)) : v; }
            wrmem(ea & ~3u, 4, r); break;
        }
        case 0x2C: case 0x2D: { /* SDL / SDR */
            uint64_t w = rdmem(ea & ~7u, 8), v = b, r; uint32_t by = ea & 7;
            n_loads--;
            if (op == 0x2C) r = by ? ((w & ~(~0ull >> (8 * by))) | (v >> (8 * by))) : v;
            else { uint32_t sh = 8 * (7 - by); r = sh ? ((w & ~(~0ull << sh)) | (v << sh)) : v; }
            wrmem(ea & ~7u, 8, r); break;
        }
        case 0x2F: /* CACHE: 0x0D = Create Dirty Exclusive (allocate D-line, no fill) */
            if (rt == 0x0D) {
                uint32_t p = phys(ea), idx = (p >> 4) & 511, tag = p >> 13;
                if (!(dvalid[idx] && dtag[idx] == tag)) {
                    if (dvalid[idx] && ddirty[idx]) dwb++;
                    dvalid[idx] = 1; dtag[idx] = tag;
                }
                ddirty[idx] = 1;
            }
            break;
        default: die("unknown opcode");
        }
    }
}

int main(int argc, char **argv) {
    if (argc < 4) { fprintf(stderr, "usage: %s bin mode frames [rom]\n", argv[0]); return 1; }
    ram = calloc(1, RAM_SIZE);
    FILE *f = fopen(argv[1], "rb");
    if (!f) { perror(argv[1]); return 1; }
    size_t n = fread(ram + LOAD_ADDR, 1, RAM_SIZE - LOAD_ADDR, f);
    fclose(f);
    (void)n;
    uint32_t romsize = 0;
    if (argc > 4) {
        f = fopen(argv[4], "rb");
        if (!f) { perror(argv[4]); return 1; }
        romsize = (uint32_t)fread(ram + ROM_ADDR, 1, 0x200000, f);
        fclose(f);
        uint32_t s = 0x8000; while (s < romsize) s <<= 1; romsize = s;
    }
    /* params block at 0x80000400: magic, mode, frames, romsize, rom_addr, out0, out1, out2 */
    if (get32(0x80000400) != 0x47424E43) { fprintf(stderr, "bad params magic\n"); return 1; }
    put32(0x80000404, (uint32_t)atoi(argv[2]));
    put32(0x80000408, (uint32_t)atoi(argv[3]));
    put32(0x8000040C, romsize);
    put32(0x80000410, 0x80000000u + ROM_ADDR);

    pc = 0x80000440; npc = pc + 4;
    R[29] = sx32(0x807FFF00);
    run();
    if (getenv("PROFILE")) {
        FILE *pf = fopen(getenv("PROFILE"), "w");
        for (int i = 0; i < PROF_N; i++) if (prof_i[i]) fprintf(pf, "%08X %llu %llu\n", 0x80000000u + LOAD_ADDR + i * 4, (unsigned long long)prof_i[i], (unsigned long long)prof_c[i]);
        fclose(pf);
    }
    printf("insn=%llu cycles=%llu imiss=%llu dmiss=%llu dwb=%llu loads=%llu stores=%llu ldi=%llu out=%u,%u,%u\n",
           (unsigned long long)n_insn, (unsigned long long)cycles, (unsigned long long)imiss,
           (unsigned long long)dmiss, (unsigned long long)dwb, (unsigned long long)n_loads,
           (unsigned long long)n_stores, (unsigned long long)n_ldi,
           get32(0x80000414), get32(0x80000418), get32(0x8000041C));
    return 0;
}
