#pragma once

#include <stddef.h>
#include <stdint.h>

enum {
    VKA_BC_NONE = 0,
    VKA_BC1_RGB,
    VKA_BC1_RGBA,
    VKA_BC2,
    VKA_BC3,
    VKA_BC4_UNORM,
    VKA_BC4_SNORM,
    VKA_BC5_UNORM,
    VKA_BC5_SNORM,
    VKA_BC7,
    VKA_BC6H_SFLOAT,
    VKA_BC6H_UFLOAT,
};

#ifdef __cplusplus
extern "C" {
#endif

/** Decode BCn block rows [y0_blk, y1_blk) into a tightly packed pixel band buffer. */
void vka_bc_decode_rows(uint8_t bc_dec, const uint8_t *src, size_t src_pitch, uint8_t *dst,
                        uint32_t width, uint32_t height, uint32_t y0_blk, uint32_t y1_blk);

/** Transcode BC1/BC2/BC3/BC7 block rows [y0_blk, y1_blk) into tightly packed ASTC 4x4 (16 B/block) rows. */
void vka_bc_transcode_astc_rows(uint8_t bc_dec, const uint8_t *src, size_t src_pitch, uint8_t *dst,
                                uint32_t width, uint32_t height, uint32_t y0_blk, uint32_t y1_blk);

#ifdef __cplusplus
}
#endif
