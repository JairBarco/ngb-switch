/* Synthetic function-order file for NGB_FUNC_ORDER (ADR 0026), CI only: GNU ld --section-ordering-file syntax.
   A real one lists the hot lifted functions of a console profile, hottest first; the Makefile keeps
   libnx's crt0 ahead of it. */
.text : {
  *(.text.ngb_fiber_entry_c)
  *(.text.ngb_rt_entry_slow)
}
