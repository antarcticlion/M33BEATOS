/* QEMU mps2-an505（Cortex-M33、Secure）で M33BEATOS を試す（2026-10-17）。SSRAM1 の Secure の窓（0x10000000、4MB）に全部を置く */
MEMORY { RAM (rwx) : ORIGIN = 0x10000000, LENGTH = 4M }
ENTRY(reset_handler)
SECTIONS {
    .text : { KEEP(*(.vectors)) *(.text*) *(.rodata*) . = ALIGN(8); } > RAM
    .data : { *(.data*) . = ALIGN(8); } > RAM
    .bss (NOLOAD) : { __bss_start = .; *(.bss*) *(COMMON) . = ALIGN(8); __bss_end = .; } > RAM
    .stack (NOLOAD) : { . = ALIGN(8); . += 16K; __stack_top = .; } > RAM
}
