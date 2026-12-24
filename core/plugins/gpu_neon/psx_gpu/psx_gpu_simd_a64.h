// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright 2026 tyrannotorus, from Deadstation 1 (built on PCSX ReARMed): https://github.com/tyrannotorus/emulator-deadstation-1
// From the loops of psx_gpu_simd.c: Copyright (C) 2011 Gilead Kutnick "Exophase", 2022 Gražvydas Ignotas "notaz"
//
/*
 * The loops of psx_gpu_simd.c that take the time, for 64-bit ARM.
 *
 * An in-order core like the Cortex-A53 mostly waited for its own results in
 * the generic ones: these do two blocks (16 pixels) side by side, in fewer
 * instructions. What they draw is the same to the bit.
 *
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU General Public License as
 * published by the Free Software Foundation; either version 2 of
 * the License, or (at your option) any later version.
 */

// psx_gpu.h's types again, not the registers psx_gpu_simd.c names after them
#undef vec_2x64s
#undef vec_2x64u
#undef vec_4x32s
#undef vec_4x32u
#undef vec_8x16s
#undef vec_8x16u
#undef vec_16x8s
#undef vec_16x8u
#undef vec_1x64s
#undef vec_1x64u
#undef vec_2x32s
#undef vec_2x32u
#undef vec_4x16s
#undef vec_4x16u
#undef vec_8x8s
#undef vec_8x8u

#define a64_inline static inline __attribute__((always_inline))

#define a64_prefetch(p) __builtin_prefetch(p, 1, 3)

// Two halves of a vector, by way of the core registers: a load to a vector
// register keeps the core from doing anything else beside it.
a64_inline uint8x16_t a64_load_halves(const void *low, const void *high)
{
  u64 a, b;
  memcpy(&a, low, 8);
  memcpy(&b, high, 8);
  __asm__("" : "+r"(a), "+r"(b));
  return vcombine_u8(vcreate_u8(a), vcreate_u8(b));
}

a64_inline uint16x8_t a64_load_pixels(const u16 *fb_ptr)
{
  return vreinterpretq_u16_u8(a64_load_halves(fb_ptr, fb_ptr + 4));
}

// Blocks are taken in pairs: after an odd last one goes a copy of it that
// draws nothing. The buffer always has room for that.
a64_inline void a64_pad_blocks(psx_gpu_struct *psx_gpu)
{
  u32 num_blocks = psx_gpu->num_blocks;

  if (num_blocks & 1)
  {
    block_struct *block = &psx_gpu->blocks[num_blocks];
    block->uv = block[-1].uv;
    block->draw_mask_bits = 0xFF;
    block->fb_ptr = block[-1].fb_ptr;
  }
}

/* setup */

// the whole parts of eight 16.16: four, and four a step on
a64_inline uint8x16_t a64_whole_8(uint32x4_t a, uint32x4_t dx4)
{
  return vreinterpretq_u8_u16(vaddhn_high_u32(vshrn_n_u32(a, 16), a, dx4));
}

// ... the low bytes of sixteen
a64_inline uint8x16_t a64_whole_16(uint32x4_t a, uint32x4_t dx4, uint32x4_t dx8,
 uint32x4_t dx12)
{
  return vuzp1q_u8(a64_whole_8(a, dx4),
   vreinterpretq_u8_u16(vaddhn_high_u32(vaddhn_u32(a, dx8), a, dx12)));
}

a64_inline u64 a64_dither_row(const psx_gpu_struct *psx_gpu, u32 left_x, u32 y)
{
  u32 dither_row = psx_gpu->dither_table[y & 0x3];
  u32 dither_shift = (left_x & 0x3) * 8;

  dither_row = (dither_row >> dither_shift) | (dither_row << (-dither_shift & 31));
  return dither_row | (u64)dither_row << 32;
}

// room for a span's blocks: the count with them
a64_inline u32 a64_add_blocks(psx_gpu_struct *psx_gpu, u32 num_blocks,
 u32 span_num_blocks)
{
  num_blocks += span_num_blocks;
  if (num_blocks > MAX_BLOCKS)
  {
    psx_gpu->num_blocks = num_blocks - span_num_blocks;
    flush_render_block_buffer(psx_gpu);
    num_blocks = span_num_blocks;
  }
  return num_blocks;
}

// setup_blocks_uv_adj_hack() with what the span's loop has at hand: a call would
// lose all the vector registers. 'edge' is whether it's the first or last span.
a64_inline void a64_uv_adj_hack(const psx_gpu_struct *psx_gpu, u32 hacks,
 block_struct *block, int edge, u32 left_x, u32 span_num_blocks, u32 right_mask,
 const vec_4x32u *span_uvrg_offset, int swizzled)
{
  s32 offset = __builtin_ctz(right_mask | 0x100) - 1;
  s32 toffset = 8 * (span_num_blocks - 1) + offset - 1;
  u32 u, v;

  if (!(hacks & AHACK_TEXTURE_ADJ_U) && (!edge || toffset < 0))
    return;

  toffset += left_x;
  u = span_uvrg_offset->e[0] + psx_gpu->uvrg_dx.e[0] * toffset;
  v = span_uvrg_offset->e[1] + psx_gpu->uvrg_dx.e[1] * toffset;
  u = (u >> 16) & psx_gpu->texture_mask_width;
  v = (v >> 16) & psx_gpu->texture_mask_height;
  if (swizzled)
  {
    u32 u_saved = u;
    u = (u & 0x0f) | ((v & 0x0f) << 4);
    v = (v & 0xf0) | (u_saved >> 4);
  }
  block->uv.e[offset] = (v << 8) | u;
}

a64_inline void a64_setup_blocks_unshaded_textured(psx_gpu_struct *psx_gpu,
 int swizzled)
{
  const edge_data_struct *span_edge_data = psx_gpu->span_edge_data;
  const vec_4x32u *span_uvrg_offset = psx_gpu->span_uvrg_offset;
  const uint32x2_t uv_dx = vld1_u32(psx_gpu->uvrg_dx.e);
  const uint32x4_t u_span = vld1q_u32(psx_gpu->u_block_span.e);
  const uint32x4_t v_span = vld1q_u32(psx_gpu->v_block_span.e);
  const uint32x4_t u_dx4 = vdupq_lane_u32(vshl_n_u32(uv_dx, 2), 0);
  const uint32x4_t v_dx4 = vdupq_lane_u32(vshl_n_u32(uv_dx, 2), 1);
  const uint32x4_t u_dx8 = vaddq_u32(u_dx4, u_dx4);
  const uint32x4_t v_dx8 = vaddq_u32(v_dx4, v_dx4);
  const uint32x4_t u_dx12 = vaddq_u32(u_dx8, u_dx4);
  const uint32x4_t v_dx12 = vaddq_u32(v_dx8, v_dx4);
  const uint32x4_t u_dx16 = vaddq_u32(u_dx8, u_dx8);
  const uint32x4_t v_dx16 = vaddq_u32(v_dx8, v_dx8);
  const uint8x16_t u_mask = vdupq_n_u8(psx_gpu->texture_mask_width);
  const uint8x16_t v_mask = vdupq_n_u8(psx_gpu->texture_mask_height);
  const u32 hacks = psx_gpu->hacks_active &
   (AHACK_TEXTURE_ADJ_U | AHACK_TEXTURE_ADJ_V);
  u16 *const vram_out_ptr = psx_gpu->vram_out_ptr;
  const u32 num_spans = psx_gpu->num_spans;
  u32 num_blocks = psx_gpu->num_blocks;
  u32 span;

  for (span = 0; span < num_spans; span++, span_edge_data++, span_uvrg_offset++)
  {
    s32 span_num_blocks = span_edge_data->num_blocks;
    u32 left_x = span_edge_data->left_x;
    u32 y = span_edge_data->y;
    block_struct *block, *block_last;
    uint32x4_t u32s, v32s;
    uint32x2_t uv;
    u64 dither;
    u16 *fb_ptr;

    if (!span_num_blocks)
      continue;

    num_blocks = a64_add_blocks(psx_gpu, num_blocks, span_num_blocks);
    block = &psx_gpu->blocks[num_blocks - span_num_blocks];
    block_last = &psx_gpu->blocks[num_blocks - 1];

    fb_ptr = vram_out_ptr + left_x + (y * 1024);
    a64_prefetch(fb_ptr);
    dither = a64_dither_row(psx_gpu, left_x, y);

    uv = vmla_n_u32(vld1_u32(span_uvrg_offset->e), uv_dx, left_x);
    u32s = vaddq_u32(vdupq_lane_u32(uv, 0), u_span);
    v32s = vaddq_u32(vdupq_lane_u32(uv, 1), v_span);

    for (; span_num_blocks > 0; span_num_blocks -= 2, block += 2)
    {
      uint8x16_t u = a64_whole_16(u32s, u_dx4, u_dx8, u_dx12);
      uint8x16_t v = a64_whole_16(v32s, v_dx4, v_dx8, v_dx12);

      u32s = vaddq_u32(u32s, u_dx16);
      v32s = vaddq_u32(v32s, v_dx16);

      u = vandq_u8(u, u_mask);
      v = vandq_u8(v, v_mask);
      if (swizzled)
      {
        uint8x16_t u_saved = u;
        u = vsliq_n_u8(u, v, 4);
        v = vsriq_n_u8(v, u_saved, 4);
      }

      a64_prefetch((u8 *)fb_ptr + 31);
      vst1q_u8((u8 *)block[0].uv.e, vzip1q_u8(u, v));
      vst1q_u8((u8 *)block[1].uv.e, vzip2q_u8(u, v));
      block[0].draw_mask_bits = 0;
      block[1].draw_mask_bits = 0;
      block[0].fb_ptr = fb_ptr;
      block[1].fb_ptr = fb_ptr + 8;
      memcpy(block[0].dither_offsets.e, &dither, 8);
      memcpy(block[1].dither_offsets.e, &dither, 8);
      fb_ptr += 16;
    }

    block_last->draw_mask_bits = span_edge_data->right_mask;
    if (unlikely(hacks))
      a64_uv_adj_hack(psx_gpu, hacks, block_last,
       span == 0 || span == num_spans - 1, left_x, span_edge_data->num_blocks,
       span_edge_data->right_mask, span_uvrg_offset, swizzled);
  }

  psx_gpu->num_blocks = num_blocks;
}

a64_inline void a64_setup_blocks_shaded_textured(psx_gpu_struct *psx_gpu,
 int swizzled)
{
  const edge_data_struct *span_edge_data = psx_gpu->span_edge_data;
  const vec_4x32u *span_uvrg_offset = psx_gpu->span_uvrg_offset;
  const u32 *span_b_offset = psx_gpu->span_b_offset;
  const uint32x4_t uvrg_dx = vld1q_u32(psx_gpu->uvrg_dx.e);
  const uint32x4_t u_span = vld1q_u32(psx_gpu->u_block_span.e);
  const uint32x4_t v_span = vld1q_u32(psx_gpu->v_block_span.e);
  const uint32x4_t r_span = vld1q_u32(psx_gpu->r_block_span.e);
  const uint32x4_t g_span = vld1q_u32(psx_gpu->g_block_span.e);
  const uint32x4_t b_span = vld1q_u32(psx_gpu->b_block_span.e);
  const u32 b_dx = psx_gpu->b_block_span.e[1];
  const uint32x4_t dx4 = vshlq_n_u32(uvrg_dx, 2);
  const uint32x4_t u_dx4 = vdupq_laneq_u32(dx4, 0);
  const uint32x4_t v_dx4 = vdupq_laneq_u32(dx4, 1);
  const uint32x4_t r_dx4 = vdupq_laneq_u32(dx4, 2);
  const uint32x4_t g_dx4 = vdupq_laneq_u32(dx4, 3);
  const uint32x4_t b_dx4 = vdupq_n_u32(b_dx << 2);
  const uint32x4_t u_dx8 = vaddq_u32(u_dx4, u_dx4);
  const uint32x4_t v_dx8 = vaddq_u32(v_dx4, v_dx4);
  const uint32x4_t r_dx8 = vaddq_u32(r_dx4, r_dx4);
  const uint32x4_t g_dx8 = vaddq_u32(g_dx4, g_dx4);
  const uint32x4_t b_dx8 = vaddq_u32(b_dx4, b_dx4);
  const uint8x16_t uv_mask = vcombine_u8(
   vdup_n_u8(psx_gpu->texture_mask_width),
   vdup_n_u8(psx_gpu->texture_mask_height));
  const u32 hacks = psx_gpu->hacks_active &
   (AHACK_TEXTURE_ADJ_U | AHACK_TEXTURE_ADJ_V);
  u16 *const vram_out_ptr = psx_gpu->vram_out_ptr;
  const u32 num_spans = psx_gpu->num_spans;
  u32 num_blocks = psx_gpu->num_blocks;
  u32 span;

  for (span = 0; span < num_spans;
       span++, span_edge_data++, span_uvrg_offset++, span_b_offset++)
  {
    u32 span_num_blocks = span_edge_data->num_blocks;
    u32 left_x = span_edge_data->left_x;
    u32 y = span_edge_data->y;
    uint32x4_t u32s, v32s, r32s, g32s, b32s, uvrg;
    block_struct *block;
    u64 dither;
    u16 *fb_ptr;

    if (!span_num_blocks)
      continue;

    num_blocks = a64_add_blocks(psx_gpu, num_blocks, span_num_blocks);
    block = &psx_gpu->blocks[num_blocks - span_num_blocks];

    fb_ptr = vram_out_ptr + left_x + (y * 1024);
    a64_prefetch(fb_ptr);
    dither = a64_dither_row(psx_gpu, left_x, y);

    uvrg = vmlaq_n_u32(vld1q_u32(span_uvrg_offset->e), uvrg_dx, left_x);
    u32s = vaddq_u32(vdupq_laneq_u32(uvrg, 0), u_span);
    v32s = vaddq_u32(vdupq_laneq_u32(uvrg, 1), v_span);
    r32s = vaddq_u32(vdupq_laneq_u32(uvrg, 2), r_span);
    g32s = vaddq_u32(vdupq_laneq_u32(uvrg, 3), g_span);
    b32s = vaddq_u32(vdupq_n_u32(*span_b_offset + b_dx * left_x), b_span);

    for (; span_num_blocks; span_num_blocks--, block++)
    {
      uint8x16_t uv = vuzp1q_u8(a64_whole_8(u32s, u_dx4),
       a64_whole_8(v32s, v_dx4));
      uint8x16_t rg = vuzp1q_u8(a64_whole_8(r32s, r_dx4),
       a64_whole_8(g32s, g_dx4));
      uint8x8_t b = vmovn_u16(vreinterpretq_u16_u8(a64_whole_8(b32s, b_dx4)));
      uint8x8_t u, v;

      u32s = vaddq_u32(u32s, u_dx8);
      v32s = vaddq_u32(v32s, v_dx8);
      r32s = vaddq_u32(r32s, r_dx8);
      g32s = vaddq_u32(g32s, g_dx8);
      b32s = vaddq_u32(b32s, b_dx8);

      uv = vandq_u8(uv, uv_mask);
      u = vget_low_u8(uv);
      v = vget_high_u8(uv);
      if (swizzled)
      {
        uint8x8_t u_saved = u;
        u = vsli_n_u8(u, v, 4);
        v = vsri_n_u8(v, u_saved, 4);
      }

      a64_prefetch((u8 *)fb_ptr + 15);
      vst1q_u8((u8 *)block->uv.e, vzip1q_u8(vcombine_u8(u, u),
       vcombine_u8(v, v)));
      vst1q_u8(block->r.e, rg); // and g
      vst1_u8(block->b.e, b);
      block->draw_mask_bits = 0;
      block->fb_ptr = fb_ptr;
      memcpy(block->dither_offsets.e, &dither, 8);
      fb_ptr += 8;
    }

    block[-1].draw_mask_bits = span_edge_data->right_mask;
    if (unlikely(hacks))
      a64_uv_adj_hack(psx_gpu, hacks, &block[-1],
       span == 0 || span == num_spans - 1, left_x, span_edge_data->num_blocks,
       span_edge_data->right_mask, span_uvrg_offset, swizzled);
  }

  psx_gpu->num_blocks = num_blocks;
}

void setup_blocks_shaded_textured_dithered_swizzled_indirect(psx_gpu_struct
 *psx_gpu)
{
  a64_setup_blocks_shaded_textured(psx_gpu, 1);
}

void setup_blocks_shaded_textured_dithered_unswizzled_indirect(psx_gpu_struct
 *psx_gpu)
{
  a64_setup_blocks_shaded_textured(psx_gpu, 0);
}

void setup_blocks_unshaded_textured_dithered_swizzled_indirect(psx_gpu_struct
 *psx_gpu)
{
  a64_setup_blocks_unshaded_textured(psx_gpu, 1);
}

void setup_blocks_unshaded_textured_dithered_unswizzled_indirect(psx_gpu_struct
 *psx_gpu)
{
  a64_setup_blocks_unshaded_textured(psx_gpu, 0);
}

/* texture */

// The barriers keep the bytes in the core registers, where fetching them goes
// on beside the vector instructions.
a64_inline u64 a64_texels_4(const u8 *texture_ptr, u64 uv)
{
  u64 r = texture_ptr[(u16)uv];
  r |= (u64)texture_ptr[(u16)(uv >> 16)] << 8;
  r |= (u64)texture_ptr[(u16)(uv >> 32)] << 16;
  r |= (u64)texture_ptr[uv >> 48] << 24;
  __asm__("" : "+r"(r));
  return r;
}

a64_inline uint8x8_t a64_texels_8(const u8 *texture_ptr, const block_struct *block)
{
  u64 uv[2], r;
  memcpy(uv, block->uv.e, 16);
  r = a64_texels_4(texture_ptr, uv[0]) | a64_texels_4(texture_ptr, uv[1]) << 32;
  __asm__("" : "+r"(r));
  return vcreate_u8(r);
}

a64_inline uint8x16_t a64_texels_16(const u8 *texture_ptr, const block_struct *block)
{
  return vcombine_u8(a64_texels_8(texture_ptr, &block[0]),
   a64_texels_8(texture_ptr, &block[1]));
}

a64_inline u64 a64_clut_texels_4(const u8 *texture_ptr, const u16 *clut_ptr,
 u64 uv)
{
  u64 r = clut_ptr[texture_ptr[(u16)uv]];
  r |= (u64)clut_ptr[texture_ptr[(u16)(uv >> 16)]] << 16;
  r |= (u64)clut_ptr[texture_ptr[(u16)(uv >> 32)]] << 32;
  r |= (u64)clut_ptr[texture_ptr[uv >> 48]] << 48;
  __asm__("" : "+r"(r));
  return r;
}

a64_inline uint16x8_t a64_clut_texels_8(const u8 *texture_ptr,
 const u16 *clut_ptr, const block_struct *block)
{
  u64 uv[2];
  memcpy(uv, block->uv.e, 16);
  return vreinterpretq_u16_u64(vcombine_u64(
   vcreate_u64(a64_clut_texels_4(texture_ptr, clut_ptr, uv[0])),
   vcreate_u64(a64_clut_texels_4(texture_ptr, clut_ptr, uv[1]))));
}

/* shade */

// A channel of 5 bits times the colour, over 16, clamped to 8 bits: that is
// all the dithering and the 5 bits of the result look at.
a64_inline uint8x16_t a64_modulate(uint8x16_t texels, uint8x16_t colors)
{
  uint16x8_t low = vmull_u8(vget_low_u8(texels), vget_low_u8(colors));
  uint16x8_t high = vmull_high_u8(texels, colors);
  return vqshrn_high_n_u16(vqshrn_n_u16(low, 4), high, 4);
}

// ... of all 32 values, when there is one colour
a64_inline uint8x16x2_t a64_modulate_table(u32 color)
{
  static const u8 v[32] __attribute__((aligned(32))) = {
     0,  1,  2,  3,  4,  5,  6,  7,  8,  9, 10, 11, 12, 13, 14, 15,
    16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31 };
  uint8x16x2_t r;
  r.val[0] = a64_modulate(vld1q_u8(v), vdupq_n_u8(color));
  r.val[1] = a64_modulate(vld1q_u8(v + 16), vdupq_n_u8(color));
  return r;
}

// the 5 bits of each channel, from the low and high bytes of the pixels
typedef struct { uint8x16_t r, g, b; } a64_rgb;

a64_inline a64_rgb a64_split(uint8x16_t low, uint8x16_t high)
{
  const uint8x16_t c_0x1f = vdupq_n_u8(0x1f);
  a64_rgb c;
  c.r = vandq_u8(low, c_0x1f);
  c.g = vandq_u8(vsliq_n_u8(vshrq_n_u8(low, 5), high, 3), c_0x1f);
  c.b = vandq_u8(vshrq_n_u8(high, 2), c_0x1f);
  return c;
}

// and back, from the top 5 of 8 bits; the top bit is that of 'top'
a64_inline uint8x16_t a64_join_low(a64_rgb c)
{
  return vsriq_n_u8(vshlq_n_u8(c.g, 2), c.r, 3);
}

a64_inline uint8x16_t a64_join_high(a64_rgb c, uint8x16_t top)
{
  return vsriq_n_u8(vsriq_n_u8(top, c.b, 1), c.g, 6);
}

a64_inline a64_rgb a64_modulate_blocks(const block_struct *block, a64_rgb c)
{
  c.r = a64_modulate(c.r, a64_load_halves(block[0].r.e, block[1].r.e));
  c.g = a64_modulate(c.g, a64_load_halves(block[0].g.e, block[1].g.e));
  c.b = a64_modulate(c.b, a64_load_halves(block[0].b.e, block[1].b.e));
  return c;
}

a64_inline a64_rgb a64_dither_blocks(const block_struct *block, a64_rgb c)
{
  int8x16_t dither = vreinterpretq_s8_u8(a64_load_halves(
   block[0].dither_offsets.e, block[1].dither_offsets.e));
  c.r = vsqaddq_u8(c.r, dither);
  c.g = vsqaddq_u8(c.g, dither);
  c.b = vsqaddq_u8(c.b, dither);
  return c;
}

// All ones where the frame buffer stays: outside the span, or texel 0. Of two
// blocks, a byte for a pixel.
a64_inline uint8x16_t a64_keep_mask(const block_struct *block, uint8x16_t texels)
{
  uint8x16_t bits = vcombine_u8(
   vld1_dup_u8((const u8 *)&block[0].draw_mask_bits),
   vld1_dup_u8((const u8 *)&block[1].draw_mask_bits));
  bits = vtstq_u8(bits, vreinterpretq_u8_u64(vdupq_n_u64(0x8040201008040201)));
  __asm__("" : "+w"(bits)); // or it comes apart into three instructions
  return vorrq_u8(vceqzq_u8(texels), bits);
}

a64_inline void a64_store_direct(const block_struct *block, uint16x8_t pixels,
 uint16x8_t keep)
{
  u16 *fb_ptr = block->fb_ptr;
  vst1q_u16(fb_ptr, vbslq_u16(keep, a64_load_pixels(fb_ptr), pixels));
}

a64_inline void a64_store_blocks(block_struct *block, uint8x16_t low,
 uint8x16_t high, uint8x16_t keep, int direct)
{
  uint16x8_t pixels_a = vreinterpretq_u16_u8(vzip1q_u8(low, high));
  uint16x8_t pixels_b = vreinterpretq_u16_u8(vzip2q_u8(low, high));
  uint16x8_t keep_a = vreinterpretq_u16_u8(vzip1q_u8(keep, keep));
  uint16x8_t keep_b = vreinterpretq_u16_u8(vzip2q_u8(keep, keep));

  if (direct)
  {
    // one after the other: they can be the same pixels of two triangles
    a64_store_direct(&block[0], pixels_a, keep_a);
    a64_store_direct(&block[1], pixels_b, keep_b);
  }
  else
  {
    vst1q_u16(block[0].draw_mask.e, keep_a);
    vst1q_u16(block[1].draw_mask.e, keep_b);
    vst1q_u16(block[0].pixels.e, pixels_a);
    vst1q_u16(block[1].pixels.e, pixels_b);
  }
}

// With texture_8bpp the texels are fetched here too, beside the shading of the
// two blocks before.
a64_inline void a64_shade_blocks_modulated(psx_gpu_struct *psx_gpu,
 int shaded, int dithered, int direct, int texture_8bpp)
{
  block_struct *block = psx_gpu->blocks;
  s32 num_blocks = psx_gpu->num_blocks;
  const u8 *texture_ptr = psx_gpu->texture_page_ptr;
  const uint8x16_t msb_mask = vdupq_n_u8(direct ? psx_gpu->mask_msb >> 8 : 0);
  uint8x16x2_t table_r, table_g, table_b;
  uint16x8_t texels_a, texels_b;
  u16 clut[256];

  if (!shaded)
  {
    u32 color = psx_gpu->triangle_color;
    table_r = a64_modulate_table(color & 0xFF);
    table_g = a64_modulate_table((color >> 8) & 0xFF);
    table_b = a64_modulate_table((color >> 16) & 0xFF);
  }

  a64_pad_blocks(psx_gpu);
  if (texture_8bpp)
  {
    memcpy(clut, psx_gpu->clut_ptr, sizeof(clut)); // they can be drawn over
    texels_a = a64_clut_texels_8(texture_ptr, clut, &block[0]);
    texels_b = a64_clut_texels_8(texture_ptr, clut, &block[1]);
  }

  for (; num_blocks > 0; num_blocks -= 2, block += 2)
  {
    uint8x16_t low, high, keep;
    a64_rgb c;

    if (!texture_8bpp)
    {
      texels_a = a64_load_pixels(block[0].texels.e);
      texels_b = a64_load_pixels(block[1].texels.e);
    }
    low = vuzp1q_u8(vreinterpretq_u8_u16(texels_a),
     vreinterpretq_u8_u16(texels_b));
    high = vuzp2q_u8(vreinterpretq_u8_u16(texels_a),
     vreinterpretq_u8_u16(texels_b));
    if (texture_8bpp)
    {
      texels_a = a64_clut_texels_8(texture_ptr, clut, &block[2]);
      texels_b = a64_clut_texels_8(texture_ptr, clut, &block[3]);
    }

    keep = a64_keep_mask(block, vorrq_u8(low, high));
    c = a64_split(low, high);
    if (shaded)
      c = a64_modulate_blocks(block, c);
    else
    {
      c.r = vqtbl2q_u8(table_r, c.r);
      c.g = vqtbl2q_u8(table_g, c.g);
      c.b = vqtbl2q_u8(table_b, c.b);
    }
    if (dithered)
      c = a64_dither_blocks(block, c);

    if (direct)
      high = vorrq_u8(high, msb_mask);
    a64_store_blocks(block, a64_join_low(c), a64_join_high(c, high), keep,
     direct);
  }
}

a64_inline void a64_shade_blocks_unmodulated(psx_gpu_struct *psx_gpu,
 int direct, int texture_8bpp)
{
  block_struct *block = psx_gpu->blocks;
  s32 num_blocks = psx_gpu->num_blocks;
  const u8 *texture_ptr = psx_gpu->texture_page_ptr;
  const uint16x8_t test_mask = vld1q_u16(psx_gpu->test_mask.e);
  const uint16x8_t msb_mask = vdupq_n_u16(direct ? psx_gpu->mask_msb : 0);
  uint16x8_t texels[2], next[2];
  u16 clut[256];
  int i;

  a64_pad_blocks(psx_gpu);
  if (texture_8bpp)
  {
    memcpy(clut, psx_gpu->clut_ptr, sizeof(clut));
    next[0] = a64_clut_texels_8(texture_ptr, clut, &block[0]);
    next[1] = a64_clut_texels_8(texture_ptr, clut, &block[1]);
  }

  for (; num_blocks > 0; num_blocks -= 2, block += 2)
  {
    uint16x8_t keep[2];

    for (i = 0; i < 2; i++)
    {
      if (texture_8bpp)
      {
        texels[i] = next[i];
        next[i] = a64_clut_texels_8(texture_ptr, clut, &block[2 + i]);
      }
      else
        texels[i] = a64_load_pixels(block[i].texels.e);
      keep[i] = vtstq_u16(vld1q_dup_u16((const u16 *)&block[i].draw_mask_bits),
       test_mask);
      __asm__("" : "+w"(keep[i]));
      keep[i] = vorrq_u16(keep[i], vceqzq_u16(texels[i]));
    }
    for (i = 0; i < 2; i++)
    {
      if (direct)
        a64_store_direct(&block[i], vorrq_u16(texels[i], msb_mask), keep[i]);
      else
      {
        vst1q_u16(block[i].draw_mask.e, keep[i]);
        vst1q_u16(block[i].pixels.e, texels[i]);
      }
    }
  }
}

// 16 colours: what is the same for each of them is worked out in the CLUT, and
// a texel looks up the result.
a64_inline void a64_shade_blocks_4bpp(psx_gpu_struct *psx_gpu, u32 color,
 int shaded, int dithered, int direct)
{
  block_struct *block = psx_gpu->blocks;
  s32 num_blocks = psx_gpu->num_blocks;
  const u8 *texture_ptr = psx_gpu->texture_page_ptr;
  const uint8x16x2_t clut = vld2q_u8((const u8 *)psx_gpu->clut_ptr);
  // the texel's top bit, and not 0 unless the texel is
  const uint8x16_t clut_top = vbicq_u8(
   vorrq_u8(clut.val[1], vdupq_n_u8((direct ? psx_gpu->mask_msb >> 8 : 0) | 1)),
   vceqzq_u8(vorrq_u8(clut.val[0], clut.val[1])));
  a64_rgb clut_c = a64_split(clut.val[0], clut.val[1]);
  uint8x16_t clut_low, clut_high, texels, next_texels;

  if (!shaded)
  {
    clut_c.r = a64_modulate(clut_c.r, vdupq_n_u8(color));
    clut_c.g = a64_modulate(clut_c.g, vdupq_n_u8(color >> 8));
    clut_c.b = a64_modulate(clut_c.b, vdupq_n_u8(color >> 16));
    clut_low = a64_join_low(clut_c);
    clut_high = a64_join_high(clut_c, clut_top);
  }

  a64_pad_blocks(psx_gpu);
  texels = a64_texels_16(texture_ptr, block);
  for (; num_blocks > 0; num_blocks -= 2, block += 2, texels = next_texels)
  {
    uint8x16_t top = vqtbl1q_u8(clut_top, texels);
    uint8x16_t keep = a64_keep_mask(block, top);
    uint8x16_t low, high;

    // beside the shading; after the last pair for nothing
    next_texels = a64_texels_16(texture_ptr, block + 2);

    if (shaded || dithered)
    {
      a64_rgb c;
      c.r = vqtbl1q_u8(clut_c.r, texels);
      c.g = vqtbl1q_u8(clut_c.g, texels);
      c.b = vqtbl1q_u8(clut_c.b, texels);
      if (shaded)
        c = a64_modulate_blocks(block, c);
      if (dithered)
        c = a64_dither_blocks(block, c);
      low = a64_join_low(c);
      high = a64_join_high(c, top);
    }
    else
    {
      low = vqtbl1q_u8(clut_low, texels);
      high = vqtbl1q_u8(clut_high, texels);
    }
    a64_store_blocks(block, low, high, keep, direct);
  }
}

void shade_blocks_textured_unmodulated_direct(psx_gpu_struct *psx_gpu)
{
  a64_shade_blocks_unmodulated(psx_gpu, 1, 0);
}

void shade_blocks_textured_unmodulated_indirect(psx_gpu_struct *psx_gpu)
{
  a64_shade_blocks_unmodulated(psx_gpu, 0, 0);
}

#define a64_shade_blocks_builder(shading, shaded, dithering, dithered)         \
void shade_blocks_##shading##_textured_modulated_##dithering##_direct(         \
 psx_gpu_struct *psx_gpu)                                                      \
{                                                                              \
  if (!shaded && !dithered && psx_gpu->triangle_color == 0x808080)             \
    shade_blocks_textured_unmodulated_direct(psx_gpu);                         \
  else                                                                         \
    a64_shade_blocks_modulated(psx_gpu, shaded, dithered, 1, 0);               \
}                                                                              \
                                                                               \
void shade_blocks_##shading##_textured_modulated_##dithering##_indirect(       \
 psx_gpu_struct *psx_gpu)                                                      \
{                                                                              \
  if (!shaded && !dithered && psx_gpu->triangle_color == 0x808080)             \
    shade_blocks_textured_unmodulated_indirect(psx_gpu);                       \
  else                                                                         \
    a64_shade_blocks_modulated(psx_gpu, shaded, dithered, 0, 0);               \
}                                                                              \

a64_shade_blocks_builder(shaded, 1, dithered, 1)
a64_shade_blocks_builder(shaded, 1, undithered, 0)
a64_shade_blocks_builder(unshaded, 0, dithered, 1)
a64_shade_blocks_builder(unshaded, 0, undithered, 0)

// The texture_blocks and shade_blocks of a handler in one go, if it has them
// here.
int texture_shade_blocks(psx_gpu_struct *psx_gpu,
 void (*texture_blocks)(psx_gpu_struct *psx_gpu),
 void (*shade_blocks)(psx_gpu_struct *psx_gpu))
{
  enum { direct = 1, dithered = 2, shaded = 4, unmodulated = 8 };
  static const struct {
    void (*shade_blocks)(psx_gpu_struct *psx_gpu);
    u32 mode;
  } modes[] = {
    { shade_blocks_unshaded_textured_modulated_dithered_direct, dithered | direct },
    { shade_blocks_textured_unmodulated_direct, unmodulated | direct },
    { shade_blocks_shaded_textured_modulated_dithered_direct, shaded | dithered | direct },
    { shade_blocks_textured_unmodulated_indirect, unmodulated },
    { shade_blocks_unshaded_textured_modulated_dithered_indirect, dithered },
    { shade_blocks_shaded_textured_modulated_dithered_indirect, shaded | dithered },
    { shade_blocks_unshaded_textured_modulated_undithered_direct, direct },
    { shade_blocks_unshaded_textured_modulated_undithered_indirect, 0 },
    { shade_blocks_shaded_textured_modulated_undithered_direct, shaded | direct },
    { shade_blocks_shaded_textured_modulated_undithered_indirect, shaded },
  };
  u32 color = psx_gpu->triangle_color;
  u32 mode, i;

  if (texture_blocks != texture_blocks_4bpp &&
      texture_blocks != texture_blocks_8bpp)
    return 0;

  for (i = 0; modes[i].shade_blocks != shade_blocks; )
    if (++i == sizeof(modes) / sizeof(modes[0]))
      return 0;
  mode = modes[i].mode;
  if (!(mode & (shaded | dithered)) && color == 0x808080)
    mode |= unmodulated;

  if (texture_blocks == texture_blocks_4bpp)
  {
    if (psx_gpu->current_texture_mask & psx_gpu->dirty_textures_4bpp_mask)
      update_texture_4bpp_cache(psx_gpu);
    if (mode & unmodulated)
      color = 0x808080; // that is 1

    switch (mode & ~unmodulated)
    {
#define mode_case(m) case m: a64_shade_blocks_4bpp(psx_gpu, color,             \
     (m) & shaded, (m) & dithered, (m) & direct); break
      mode_case(0);
      mode_case(direct);
      mode_case(dithered);
      mode_case(dithered | direct);
      mode_case(shaded);
      mode_case(shaded | direct);
      mode_case(shaded | dithered);
      mode_case(shaded | dithered | direct);
#undef mode_case
    }
  }
  else
  {
    if (psx_gpu->current_texture_mask & psx_gpu->dirty_textures_8bpp_mask)
      update_texture_8bpp_cache(psx_gpu);

    switch (mode)
    {
#define mode_case(m) case m: a64_shade_blocks_modulated(psx_gpu,               \
     (m) & shaded, (m) & dithered, (m) & direct, 1); break
      mode_case(0);
      mode_case(direct);
      mode_case(dithered);
      mode_case(dithered | direct);
      mode_case(shaded);
      mode_case(shaded | direct);
      mode_case(shaded | dithered);
      mode_case(shaded | dithered | direct);
#undef mode_case
      case unmodulated:
        a64_shade_blocks_unmodulated(psx_gpu, 0, 1);
        break;
      case unmodulated | direct:
        a64_shade_blocks_unmodulated(psx_gpu, 1, 1);
        break;
    }
  }
  return 1;
}
