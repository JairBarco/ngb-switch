/* Synthetic function-order file for NGB_FUNC_ORDER (ADR 0026), CI only: GNU ld --section-ordering-file syntax.
   The body below is exactly what `ngb profile --order` writes for a fake sample set naming two runtime functions
   (tools/tests/test_profile.py checks that), so CI links the generator's own syntax. A real one lists the hot lifted
   functions of the player's profile, hottest first, and stays in ~/ngb-local; the Makefile keeps libnx's crt0 ahead. */
.text : {
  *(.text.ngb_fiber_entry_c .text.ngb_fiber_entry_c.* .text.hot.ngb_fiber_entry_c)
  *(.text.ngb_rt_entry_slow .text.ngb_rt_entry_slow.* .text.hot.ngb_rt_entry_slow)
}
