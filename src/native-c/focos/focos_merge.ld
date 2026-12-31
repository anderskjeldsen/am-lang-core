/* Linker script of focOS modules ("ld -r --gc-sections -e am_focos_program").
   The loader takes at most 48 sections, wants every one at address 0 and
   knows .text*, .focos.program.1 and the plain data kinds. Functions and
   data arrive in their own sections (-ffunction-sections -fdata-sections)
   so that the unused ones can go; this puts the rest back into four. */
SECTIONS
{
  .text 0 : { *(.text .text.*) }
  .focos.program.1 0 : { KEEP(*(.focos.program.1)) }
  .rodata 0 : { *(.rodata .rodata.*) }
  .data 0 : { *(.data .data.*) }
  .bss 0 : { *(.bss .bss.* COMMON) }
  /DISCARD/ : { *(.eh_frame) *(.comment) *(.note.*) }
}
