OUTPUT_FORMAT("elf32-bigmips")
ENTRY(_start)
/* .rodata and .bss sit at fixed addresses, so the data layout of the
 * benchmark driver does not change when its code size changes. gb.o aligns
 * its own sections to the cache sizes (like in the ROM). */
SECTIONS {
  . = 0x80000400;
  .params : { KEEP(*(.params)) }
  . = 0x80000440;
  .text : { *(.text.start) *(.text*) }
  . = 0x80040000;
  .rodata : { *(.rodata*) }
  .data : {
    *(.data*)
    _gp = ALIGN(16) + 0x7FF0;
    *(.sdata*) *(.lit8) *(.lit4)
  }
  . = 0x80050000;
  .bss : { *(.sbss*) *(.scommon) *(.bss*) *(COMMON) }
  /DISCARD/ : { *(.MIPS.abiflags) *(.reginfo) *(.pdr) *(.comment) *(.gnu.attributes) *(.mdebug*) *(.debug*) }
}
