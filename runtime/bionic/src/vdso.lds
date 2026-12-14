/* libminato-vdso.so (vdso.S): one loadable segment from address 0, readable and executable, in which every address
   equals its file offset, as Linux's vDSO image is laid out. tools/vdso-image.py then makes the segment reach the end
   of the file, so that the loaded image holds the section headers too, which bionic's start reads
   (__libc_init_vdso). */
PHDRS {
  image PT_LOAD FILEHDR PHDRS FLAGS(5);
  dynamic PT_DYNAMIC FLAGS(4);
  note PT_NOTE FLAGS(4);
  unwind PT_GNU_EH_FRAME FLAGS(4);
}
SECTIONS {
  . = SIZEOF_HEADERS;
  .hash : { *(.hash) } :image
  .dynsym : { *(.dynsym) }
  .dynstr : { *(.dynstr) }
  .gnu.version : { *(.gnu.version) }
  .gnu.version_d : { *(.gnu.version_d) }
  .dynamic : { *(.dynamic) } :image :dynamic
  .note : { *(.note.gnu.build-id) } :image :note
  .eh_frame_hdr : { *(.eh_frame_hdr) } :image :unwind
  .eh_frame : { KEEP(*(.eh_frame)) } :image
  .text : { *(.text*) } :image
  /DISCARD/ : { *(.data .data.* .bss .bss.* .note.GNU-stack .comment) }
}
