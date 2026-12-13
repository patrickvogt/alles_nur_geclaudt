OUTPUT_FORMAT("elf32-bigmips")
ENTRY(_start)
/* .rodata and .bss sit at fixed addresses, so the data layout (and with it
 * the D-cache conflicts) does not change when the code size changes:
 * measurements of two code versions stay comparable. */
SECTIONS {
  . = 0x80000400;
  .params : { KEEP(*(.params)) }
  . = 0x80000440;
  .text : { *(.text.start) *(.text*) }
  . = 0x80020000;
  .rodata : { *(.rodata*) }
  .data : { *(.data*) *(.sdata*) *(.lit8) *(.lit4) }
  . = 0x80030000;
  .bss : { *(.sbss*) *(.scommon) *(.bss*) *(COMMON) }
  /DISCARD/ : { *(.MIPS.abiflags) *(.reginfo) *(.pdr) *(.comment) *(.gnu.attributes) *(.mdebug*) }
}
