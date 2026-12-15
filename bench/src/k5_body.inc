/* K5 body: lifted flag-producing ALU code followed by jcc/setcc/adc readers.
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Producers:  P_ADD(r,a,b) P_ADC(r,a,b) P_CMP(a,b) P_SUB(r,a,b) P_TEST(a,b) P_XOR(r,a,b)
 *             P_SHL1(r,a) P_DEC(r,a)   (DEC keeps CF, like x86)
 * Readers name the producer they follow, which is what a lifter with flag liveness knows:
 *             R_CF_ADD()  R_B_CMP()  R_NZ_TEST()  R_G_CMP()  R_NZ_DEC()  R_O_SHL()
 * K5_PUBLISH  makes ZF/CF visible to a callee that reads them (XR "publish where the far side
 *             reads").  Needs K5_FN, K5_CALLEE, K5_DECL. */
static NOINLINE uint32_t K5_CALLEE(uint32_t x) { return x + K5_CALLEE_READ; }

NOINLINE uint64_t K5_FN(uint32_t iters, uint32_t seed) {
  GMEM_PROLOGUE
  K5_DECL
#ifdef K_IS_CTL
  CTL_TAG();
#endif
  uint32_t eax, ebx, ecx = seed | 1u, edx = 0, ebp = 0x40000000u, esi, edi, acc = 0;
  for (uint32_t it = 0; it < iters; ++it) {
    esi = GA_WORK_IN + ((it * 128u) & 0xFFF80u);
    edi = GA_WORK_OUT + ((it * 128u) & 0xFFF80u);
    uint32_t cnt = 16;
    do {
      eax = LD32(esi);                         /* mov eax,[esi]        */
      ebx = LD32(esi + 4);                     /* mov ebx,[esi+4]      */
      P_ADD(eax, eax, ebx);                    /* add eax,ebx          */
      P_ADC(edx, edx, 0u);                     /* adc edx,0            */
      P_CMP(eax, ecx);                         /* cmp eax,ecx          */
      if (R_B_CMP()) {                         /* jb  .L1              */
        P_SUB(eax, eax, ecx);                  /* sub eax,ecx          */
        P_ADD(ecx, ecx, eax);                  /* add ecx,eax          */
        edx += R_CF_ADD();                     /* adc-like use of CF   */
      }
      P_TEST(eax, 0x80u);                      /* test eax,80h         */
      ebx = R_NZ_TEST();                       /* setnz bl             */
      P_XOR(eax, eax, edx);                    /* xor eax,edx          */
      P_SHL1(eax, eax);                        /* shl eax,1            */
      if (R_O_SHL()) acc += 3;                 /* jo  .L2              */
      P_CMP(eax, ebp);                         /* cmp eax,ebp          */
      if (R_G_CMP()) eax ^= ebx << 3;          /* jg  .L3 ; xor        */
      ST32(edi, eax);                          /* mov [edi],eax        */
      acc += eax ^ ebx;
      esi += 8;
      edi += 8;
      P_DEC(cnt, cnt);                         /* dec ecx'             */
    } while (R_NZ_DEC());                      /* jnz .loop            */
    if ((it & 15u) == 0) {                     /* call sub_x (reads ZF/CF) */
      K5_PUBLISH
      acc = K5_CALLEE(acc);
    }
  }
  return ((uint64_t)acc << 32) ^ edx ^ ecx;
}
