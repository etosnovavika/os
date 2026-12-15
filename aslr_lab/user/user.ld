OUTPUT_ARCH("riscv")

/* Разделяем код и данные, чтобы задать им разные права доступа. */
PHDRS
{
  text PT_LOAD FLAGS(5);
  data PT_LOAD FLAGS(6);
  dynamic PT_DYNAMIC FLAGS(6);
}

SECTIONS
{
  . = 0;
  .text : { *(.text .text.*) } :text
  .rodata : { *(.srodata .srodata.* .rodata .rodata.*) } :text
  .eh_frame : { *(.eh_frame .eh_frame.*) } :text
  .dynsym : { *(.dynsym) } :text
  .dynstr : { *(.dynstr) } :text
  .hash : { *(.hash) } :text
  .gnu.hash : { *(.gnu.hash) } :text
  /* Размещаем записи RELA в загружаемом сегменте, чтобы ядро могло их прочитать. */
  .rela.dyn : { *(.rela .rela.*) } :text

  /* Начинаем записываемый сегмент с новой страницы, чтобы отделить его от кода. */
  . = ALIGN(0x1000);
  /* Загружаем .dynamic вместе с данными и обозначаем её через PT_DYNAMIC. */
  .dynamic : { *(.dynamic) } :data :dynamic
  .got : { *(.got .got.*) } :data
  .data : { *(.sdata .sdata.* .data .data.*) } :data
  .bss : { *(.sbss .sbss.* .bss .bss.*) *(COMMON) } :data
  PROVIDE(end = .);
}
