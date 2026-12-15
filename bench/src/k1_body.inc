/* K1 body: guest memory traffic in the shape of lifted x86 (render-list walk + vertex transform).
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Included by k1_mem.c once per strategy, after gmem_select.inc. Needs K1_FN. */
NOINLINE uint64_t K1_FN(uint32_t iters, uint32_t seed) {
  GMEM_PROLOGUE
#ifdef K_IS_CTL
  CTL_TAG();
#endif
  uint32_t eax, ecx, edx, ebx, esi, edi, ebp;
  uint32_t acc = seed;
  for (uint32_t it = 0; it < iters; ++it) {
    /* --- sub_render_list: walk 192 objects (mov esi,[esi]; test [esi+8],1; jz ...) --- */
    esi = GA_OBJECTS + ((it * 977u) & 8191u) * 128u;
    for (int n = 0; n < 192; ++n) {
      eax = LD32(esi + 0x08);                 /* mov eax,[esi+8]    */
      if (eax & 1u) {                         /* test al,1 ; jz     */
        ecx = LD32(esi + 0x0c);               /* mov ecx,[esi+0Ch]  */
        edx = LD32(esi + 0x10);               /* mov edx,[esi+10h]  */
        ecx += edx;                           /* add ecx,edx        */
        ST32(esi + 0x14, ecx);                /* mov [esi+14h],ecx  */
        acc += ecx;
        if ((eax & 0x30u) == 0x30u) {         /* rarely: touch the far heap (cache/TLB miss) */
          ebp = LD32(esi + 0x1c);
          acc ^= LD32(ebp);
        }
      }
      ebx = LD32(esi + 0x18);                 /* movzx ebx, byte [esi+18h] */
      ebx = (ebx & 0xFFu) << 6;               /* shl ebx,6          */
      acc = (acc << 1 | acc >> 31) ^ LD32(GA_MATS + ebx + 4); /* rol / xor [ebx+mats+4] */
      esi = LD32(esi + 0x00);                 /* mov esi,[esi]      */
    }
    /* --- sub_transform_vertices: 4x3 matrix at [edi], 96 vertices --- */
    edi = GA_MATS + (it & 255u) * 64u;
    uint32_t src = GA_VIN + ((it * 96u) & 0xFFFFu) * 16u;
    uint32_t dst = GA_VOUT + ((it * 96u) & 0xFFFFu) * 16u;
    for (int v = 0; v < 96; ++v) {
      uint32_t s = src + (uint32_t)v * 16u, d = dst + (uint32_t)v * 16u;
      if (s >= GA_VIN + 0x100000u) { s -= 0x100000u; d -= 0x100000u; }
      float x = LDF(s + 0), y = LDF(s + 4), z = LDF(s + 8);   /* fld dword [esi] ... */
      float ox = x * LDF(edi + 0) + y * LDF(edi + 16) + z * LDF(edi + 32) + LDF(edi + 48);
      float oy = x * LDF(edi + 4) + y * LDF(edi + 20) + z * LDF(edi + 36) + LDF(edi + 52);
      float oz = x * LDF(edi + 8) + y * LDF(edi + 24) + z * LDF(edi + 40) + LDF(edi + 56);
      STF(d + 0, ox);                                         /* fstp dword [edi] ... */
      STF(d + 4, oy);
      STF(d + 8, oz);
      ST32(d + 12, LD32(s + 12) ^ it);
    }
  }
  return acc;
}
