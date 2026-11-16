SECTIONS {
  .rom 0x10000000 : {
    FILL(0x70477047)
    . = 0x00000; KEEP(*(.vectors))
    . = 0x00180; KEEP(*(.hang))
    . = 0x002B0; KEEP(*(.stub_printf))
    . = 0x00300; KEEP(*(.stub_putc_log))
    . = 0x00340; KEEP(*(.stub_flash_memcpy))
    . = 0x003AC; KEEP(*(.stub_delay))
    . = 0x00400; KEEP(*(.reset))
    . = 0x00B2A; KEEP(*(.stub_memcpy))
    . = 0x00BAA; KEEP(*(.stub_memset))
    . = 0x083B4; KEEP(*(.stub_memcpy_alias))
    . = 0x09D50; KEEP(*(.stub_malloc))
    . = 0x09E3C; KEEP(*(.stub_free))
    . = 0x09E88; KEEP(*(.stub_heap_free))
    . = 0x0B5E8; KEEP(*(.stub_delay))
    . = 0x5C000;
  }
  /DISCARD/ : { *(.ARM.attributes) *(.comment) }
}
