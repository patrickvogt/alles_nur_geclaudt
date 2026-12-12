OUTPUT_FORMAT("elf32-bigmips")
ENTRY(_start)
SECTIONS {
  . = 0x80000400;
  .params : { KEEP(*(.params)) }
  . = 0x80000440;
  .text : { *(.text.start) *(.text*) }
  .rodata : { *(.rodata*) }
  .data : { *(.data*) *(.sdata*) *(.lit8) *(.lit4) }
  .bss : { *(.sbss*) *(.scommon) *(.bss*) *(COMMON) }
  /DISCARD/ : { *(.MIPS.abiflags) *(.reginfo) *(.pdr) *(.comment) *(.gnu.attributes) *(.mdebug*) }
}
