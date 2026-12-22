/* Clock test (test build only), M4 code cave: free zero-filled flash in the main image's gap (after the master cave). */
MEMORY { CAVE (rx) : ORIGIN = 0x080AC000, LENGTH = 0x4000 }
SECTIONS {
  .cave : { *(.text .text.* .rodata .rodata.*) } > CAVE
  /DISCARD/ : { *(.data .data.* .bss .bss.* COMMON .ARM.exidx* .comment) }
}
