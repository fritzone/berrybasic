// Entry point of the xHCI test harness on QEMU's `virt` machine (EL1, MMU off).
    .section .text.boot
    .global _start
_start:
    ldr     x0, =__stack_top
    mov     sp, x0
    mrs     x1, cpacr_el1               // allow FP/SIMD (the C code may use it)
    orr     x1, x1, #(3 << 20)
    msr     cpacr_el1, x1
    isb
    ldr     x0, =vectors
    msr     vbar_el1, x0
    isb
    ldr     x1, =__bss_start            // clear .bss (8-byte aligned by link.ld)
    ldr     x2, =__bss_end
1:  cmp     x1, x2
    b.hs    2f
    str     xzr, [x1], #8
    b       1b
2:  bl      main
3:  wfe
    b       3b

// Any exception is fatal here: report it and stop.
    .balign 2048
vectors:
    .rept 16
    .balign 128
    b       fault
    .endr
fault:
    mrs     x0, esr_el1
    mrs     x1, elr_el1
    mrs     x2, far_el1
    bl      harness_fault
4:  wfe
    b       4b
