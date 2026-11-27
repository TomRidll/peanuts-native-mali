#include "vka_bc_decode.h"
#include "bc_decoder.h"

namespace {
struct bc_geom {
    uint8_t src_bpb;
    uint8_t dec_bpp;
};

bc_geom bc_geom_of(uint8_t bc_dec) {
    switch (bc_dec) {
    case VKA_BC1_RGB:
    case VKA_BC1_RGBA:
        return {8, 4};
    case VKA_BC2:
    case VKA_BC3:
    case VKA_BC7:
        return {16, 4};
    case VKA_BC4_UNORM:
    case VKA_BC4_SNORM:
        return {8, 1};
    case VKA_BC5_UNORM:
    case VKA_BC5_SNORM:
        return {16, 2};
    case VKA_BC6H_SFLOAT:
    case VKA_BC6H_UFLOAT:
        return {16, 8};
    default:
        return {0, 0};
    }
}
} // namespace

extern "C" void vka_bc_decode_rows(uint8_t bc_dec, const uint8_t *src, size_t src_pitch, uint8_t *dst,
                                   uint32_t width, uint32_t height, uint32_t y0_blk, uint32_t y1_blk) {
    bc_geom g = bc_geom_of(bc_dec);
    if (!g.src_bpb || !src || !dst || !width || !height || y0_blk >= y1_blk) return;

    uint32_t py0 = y0_blk * 4u;
    uint32_t py1 = y1_blk * 4u;
    if (py1 > height) py1 = height;
    if (py0 >= py1) return;
    uint32_t band_h = py1 - py0;
    uint32_t bx = (width + 3u) / 4u;

    for (uint32_t by = y0_blk; by < y1_blk; by++) {
        uint32_t ly = (by - y0_blk) * 4u;
        if (ly >= band_h) break;
        const uint8_t *srow = src + (size_t)(by - y0_blk) * src_pitch;
        for (uint32_t x = 0; x < bx; x++) {
            uint32_t px = x * 4u;
            const uint8_t *blk = srow + (size_t)x * g.src_bpb;
            // DecodeBc* uses `width` for row pitch and indexes relative to `dst` itself.
            uint8_t *dp = dst + ((size_t)ly * width + px) * g.dec_bpp;
            switch (bc_dec) {
            case VKA_BC1_RGB:
                bcn::DecodeBc1(blk, dp, px, ly, width, band_h);
                for (uint32_t dy = 0; dy < 4u && ly + dy < band_h; dy++) {
                    for (uint32_t dx = 0; dx < 4u && px + dx < width; dx++)
                        dp[((size_t)dy * width + dx) * 4u + 3u] = 0xFF;
                }
                break;
            case VKA_BC1_RGBA:
                bcn::DecodeBc1(blk, dp, px, ly, width, band_h);
                break;
            case VKA_BC2:
                bcn::DecodeBc2(blk, dp, px, ly, width, band_h);
                break;
            case VKA_BC3:
                bcn::DecodeBc3(blk, dp, px, ly, width, band_h);
                break;
            case VKA_BC4_UNORM:
                bcn::DecodeBc4(blk, dp, px, ly, width, band_h, false);
                break;
            case VKA_BC4_SNORM:
                bcn::DecodeBc4(blk, dp, px, ly, width, band_h, true);
                break;
            case VKA_BC5_UNORM:
                bcn::DecodeBc5(blk, dp, px, ly, width, band_h, false);
                break;
            case VKA_BC5_SNORM:
                bcn::DecodeBc5(blk, dp, px, ly, width, band_h, true);
                break;
            case VKA_BC7:
                bcn::DecodeBc7(blk, dp, px, ly, width, band_h);
                break;
            case VKA_BC6H_SFLOAT:
                bcn::DecodeBc6(blk, dp, px, ly, width, band_h, true);
                break;
            case VKA_BC6H_UFLOAT:
                bcn::DecodeBc6(blk, dp, px, ly, width, band_h, false);
                break;
            default:
                break;
            }
        }
    }
}
