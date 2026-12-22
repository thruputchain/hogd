/* Code and data are separate address spaces in the VM, so both start at 0;
 * link with --no-check-sections. The stack is lowest, so overflowing it traps. */
ENTRY(_start)

__stack_top = 16K;

MEMORY
{
  CODE (rx) : ORIGIN = 0, LENGTH = 256K
  DATA (rw) : ORIGIN = 0, LENGTH = 64K
}

__heap_end = ORIGIN(DATA) + LENGTH(DATA);

SECTIONS
{
  .text 0 : ALIGN(4)
  {
    KEEP(*(.text._start))
    *(.text .text.*)
  } > CODE

  .rodata __stack_top : ALIGN(8) { *(.srodata .srodata.* .rodata .rodata.*) } > DATA
  .data : ALIGN(8) { *(.sdata .sdata.* .data .data.*) } > DATA
  .bss (NOLOAD) : ALIGN(8) { *(.sbss .sbss.* .bss .bss.* COMMON) } > DATA
  . = ALIGN(8);
  __heap_base = .;

  thruputsyscallapiv0 0 (INFO) : { KEEP(*(thruputsyscallapiv0)) }

  /DISCARD/ : { *(.eh_frame .eh_frame.* .comment .riscv.attributes) }
}
