/* K2 body: register-heavy lifted integer code over a guest register file.
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Needs: K2_FN, K2_INNER, K2_DECL (function-entry declarations), GET(r), SET(r,v),
 *        K2_SYNC_OUT / K2_SYNC_IN (around a call into another lifted function), and the
 *        gmem_select.inc macros. Every assignment goes through SET so 64-bit pinned registers
 *        keep 32-bit semantics. */
static NOINLINE void K2_INNER(void) {
  K2_DECL
  GMEM_PROLOGUE
  SET(eax, GET(eax) ^ GET(ebx));                       /* xor eax,ebx            */
  SET(ecx, LD32(GA_WORK_IN + (GET(eax) & 0xFFFFCu)));  /* mov ecx,[eax+work]     */
  SET(edx, GET(edx) + GET(ecx));                       /* add edx,ecx            */
  SET(eax, GET(eax) + (GET(edx) >> 5));                /* lea / shr / add        */
  K2_LEAVE
}

NOINLINE uint64_t K2_FN(uint32_t iters, uint32_t seed) {
  K2_DECL
  GMEM_PROLOGUE
#ifdef K_IS_CTL
  CTL_TAG();
#endif
  SET(eax, 0);
  SET(ecx, 0);
  SET(edx, seed);
  SET(ebx, seed * 0x9E3779B1u);
  SET(ebp, 0x12345678u);
  for (uint32_t it = 0; it < iters; ++it) {
    SET(esi, GA_WORK_IN + ((it * 64u) & 0xFFFC0u));
    SET(edi, GA_WORK_OUT + ((it * 64u) & 0xFFFC0u));
    for (int k = 0; k < 16; ++k) {
      SET(eax, LD32(GET(esi)));                          /* mov eax,[esi]          */
      SET(edx, GET(eax));                                /* mov edx,eax            */
      SET(edx, GET(edx) >> 3);                           /* shr edx,3              */
      SET(eax, GET(eax) ^ GET(ebx));                     /* xor eax,ebx            */
      SET(ecx, GET(eax) * 0x2545F491u);                  /* imul ecx,eax,2545F491h */
      SET(ebx, GET(ebx) + GET(ecx));                     /* add ebx,ecx            */
      SET(ebx, (GET(ebx) << 7) | (GET(ebx) >> 25));      /* rol ebx,7              */
      SET(eax, GET(eax) + GET(edx) + GET(ebp));          /* lea eax,[eax+edx+ebp]  */
      SET(ebp, GET(ebp) ^ (GET(eax) >> 11));             /* mov/shr/xor            */
      ST32(GET(edi), GET(eax) ^ GET(ecx));               /* mov [edi],eax          */
      SET(esi, GET(esi) + 4);                            /* add esi,4              */
      SET(edi, GET(edi) + 4);                            /* add edi,4              */
    }
    if ((it & 3u) == 0) {                                /* call sub_inner         */
      K2_SYNC_OUT
      K2_INNER();
      K2_SYNC_IN
    }
  }
  uint64_t r = ((uint64_t)GET(eax) << 32) ^ GET(ebx) ^ ((uint64_t)GET(ebp) << 7) ^ GET(edx);
  K2_LEAVE
  return r;
}
