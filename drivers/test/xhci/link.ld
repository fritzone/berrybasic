ENTRY(_start)
SECTIONS
{
    . = 0x40080000;                     /* QEMU virt RAM starts at 0x40000000 */
    .text   : { *(.text.boot) *(.text*) }
    .rodata : { *(.rodata*) }
    .data   : { *(.data*) }
    . = ALIGN(16);
    __bss_start = .;
    .bss    : { *(.bss*) *(COMMON) }
    . = ALIGN(16);
    __bss_end = .;
    . += 0x20000;
    . = ALIGN(16);
    __stack_top = .;
}
