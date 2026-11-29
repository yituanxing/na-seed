/* Experimental native AArch64 Rust/DRM FFI linker: copy of native
 * high-half Limine layout with GOT kept in mapped data (never discard
 * Rust-origin global address relocations). */
OUTPUT_FORMAT(elf64-littleaarch64)
ENTRY(kmain)
PHDRS {
  requests PT_LOAD FLAGS(0x06);
  text PT_LOAD FLAGS(0x05);
  rodata PT_LOAD FLAGS(0x04);
  data PT_LOAD FLAGS(0x06);
}
SECTIONS {
  . = 0xffffffff80000000; /* Limine ELF loader's >= 0xffffffff80000000 PHDR floor */
  .limine_requests : {
    KEEP(*(.limine_requests_start))
    KEEP(*(.limine_requests))
    KEEP(*(.limine_requests_end))
  } :requests
  . = ALIGN(4096);
  .text : { *(.text .text.*) } :text
  . = ALIGN(4096);
  .rodata : { *(.rodata .rodata.*) } :rodata
  . = ALIGN(4096);
  .data : { *(.data .data.*) } :data
  .got : { *(.got .got.*) } :data
  .bss : { *(.bss .bss.*) *(COMMON) } :data
  /DISCARD/ : { *(.eh_frame*) *(.note .note.*) }
}
