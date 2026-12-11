/* SPDX-License-Identifier: MIT */
#ifndef AX_MJPEG_H
#define AX_MJPEG_H

#include <jpeglib.h>
#include <setjmp.h>
#include <stdbool.h>
#include "vcmd_abi.h"
#if defined(__aarch64__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
#include <arm_neon.h>
#endif

#define AX_JENC_DEV "/dev/es_jenc"
#define AX_JENC_MODULE 3
#define AX_JENC_PACKET_LIMIT ((4u << 20) - 1)
#ifdef AX630C_JENC_OVERFLOW_TEST
#ifndef AX630C_STANDALONE
#error "The JENC overflow test requires the standalone diagnostic build"
#endif
#define AX_JENC_DMA_LIMIT (2u << 20)
#else
#define AX_JENC_DMA_LIMIT AX_JENC_PACKET_LIMIT
#endif
#define AX_JENC_IRQ_FRAME_READY 0x004u
#define AX_JENC_IRQ_BUFFER_FULL 0x020u
#define AX_JENC_IRQ_FAULTS (0x008u | 0x010u | 0x040u | 0x200u)
#define AX_JENC_WORDS 578
#define AX_JENC_MAX_W 1920u
#define AX_JENC_MAX_H 1080u

static inline uint32_t ax_jenc_stride(uint32_t width)
{
    return ((width + 15) & ~15u) * 2;
}

static inline uint32_t ax_jenc_output_capacity(uint32_t width, uint32_t height)
{
    /* Two bytes per padded pixel plus header space, bounded by Tight's
     * 22-bit JPEG length field and the Web multipart receiver. */
    uint32_t bytes = ax_jenc_stride(width) * ((height + 15) & ~15u) + 4096;

    return bytes < AX_JENC_DMA_LIMIT ? bytes : AX_JENC_DMA_LIMIT;
}

static uint8_t ax_jenc_sample(int v)
{
    v = (v + 128) >> 8;
    return v < 0 ? 0 : v > 255 ? 255 : (uint8_t)v;
}

#if defined(__aarch64__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
static uint8x8_t ax_jenc_samples(int16x8_t a, int ca, int16x8_t b, int cb,
                                 int16x8_t c, int cc, int bias)
{
    int32x4_t lo = vmlal_n_s16(vdupq_n_s32(bias), vget_low_s16(a), ca);
    int32x4_t hi = vmlal_high_n_s16(vdupq_n_s32(bias), a, ca);

    lo = vmlal_n_s16(lo, vget_low_s16(b), cb);
    hi = vmlal_high_n_s16(hi, b, cb);
    lo = vmlal_n_s16(lo, vget_low_s16(c), cc);
    hi = vmlal_high_n_s16(hi, c, cc);
    return vqmovn_u16(vcombine_u16(vqrshrun_n_s32(lo, 8), vqrshrun_n_s32(hi, 8)));
}
#endif

/* Normalize the bridge's BT.709 samples to the JPEG BT.601 full-range
 * convention. Input is read from a cached TDP buffer and output is DMA. */
static void ax_jenc_convert(uint8_t *out, const uint8_t *in, uint32_t width,
                            uint32_t height, uint32_t stride, uint32_t dst_stride,
                            bool full)
{
    const int pedestal = full ? 0 : 16;
    const int cy = full ? 256 : 298, cby = full ? 26 : 30, cry = full ? 50 : 57;
    const int cbcb = full ? 253 : 288, crcb = full ? -28 : -32;
    const int cbcr = full ? -19 : -21, crcr = full ? 252 : 287;

    for (uint32_t y = 0; y < height; ++y) {
        const uint8_t *src = in + (size_t)y * stride;
        uint8_t *dst = out + (size_t)y * dst_stride;
        uint32_t x = 0;
#if defined(__aarch64__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
        for (; x + 32 <= width * 2; x += 32) {
            uint8x8x4_t v = vld4_u8(src + x);
            int16x8_t y0 = vreinterpretq_s16_u16(vsubl_u8(v.val[0], vdup_n_u8(pedestal)));
            int16x8_t cb = vreinterpretq_s16_u16(vsubl_u8(v.val[1], vdup_n_u8(128)));
            int16x8_t y1 = vreinterpretq_s16_u16(vsubl_u8(v.val[2], vdup_n_u8(pedestal)));
            int16x8_t cr = vreinterpretq_s16_u16(vsubl_u8(v.val[3], vdup_n_u8(128)));
            uint8x8x4_t normalized = {{
                ax_jenc_samples(y0, cy, cb, cby, cr, cry, 0),
                ax_jenc_samples(y0, 0, cb, cbcb, cr, crcb, 128 << 8),
                ax_jenc_samples(y1, cy, cb, cby, cr, cry, 0),
                ax_jenc_samples(y0, 0, cb, cbcr, cr, crcr, 128 << 8),
            }};

            vst4_u8(dst + x, normalized);
        }
#endif
        for (; x < width * 2; x += 4) {
            int y0 = src[x] - pedestal, y1 = src[x + 2] - pedestal;
            int cb = src[x + 1] - 128, cr = src[x + 3] - 128;
            int shift = cby * cb + cry * cr;

            dst[x] = ax_jenc_sample(cy * y0 + shift);
            dst[x + 1] = ax_jenc_sample((128 << 8) + cbcb * cb + crcb * cr);
            dst[x + 2] = ax_jenc_sample(cy * y1 + shift);
            dst[x + 3] = ax_jenc_sample((128 << 8) + cbcr * cb + crcr * cr);
        }
        for (; x < dst_stride; x += 4)
            memcpy(dst + x, dst + x - 4, 4);
    }
    for (uint32_t y = height; y < ((height + 15) & ~15u); y++)
        memcpy(out + (size_t)y * dst_stride, out + (size_t)(height - 1) * dst_stride,
               dst_stride);
}

static int ax_jenc_expand(unsigned value, unsigned bits)
{
    return (value << (8 - bits)) | (value >> (2 * bits - 8));
}

static void ax_jenc_rgb565(uint8_t *out, const uint8_t *in, uint32_t width,
                           uint32_t height, uint32_t stride, uint32_t dst_stride)
{
    for (uint32_t y = 0; y < height; ++y) {
        const uint8_t *src = in + (size_t)y * stride;
        uint8_t *dst = out + (size_t)y * dst_stride;
        uint32_t x = 0;
#if defined(__aarch64__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
        for (; x + 32 <= width * 2; x += 32) {
            uint16x8x2_t pix = vld2q_u16((const uint16_t *)(src + x));
            uint16x8_t r[2], g[2], b[2];

            for (unsigned i = 0; i < 2; ++i) {
                uint16x8_t rb = vshrq_n_u16(pix.val[i], 11);
                uint16x8_t gb = vandq_u16(vshrq_n_u16(pix.val[i], 5), vdupq_n_u16(63));
                uint16x8_t bb = vandq_u16(pix.val[i], vdupq_n_u16(31));

                r[i] = vorrq_u16(vshlq_n_u16(rb, 3), vshrq_n_u16(rb, 2));
                g[i] = vorrq_u16(vshlq_n_u16(gb, 2), vshrq_n_u16(gb, 4));
                b[i] = vorrq_u16(vshlq_n_u16(bb, 3), vshrq_n_u16(bb, 2));
            }
            int16x8_t rm = vreinterpretq_s16_u16(vrhaddq_u16(r[0], r[1]));
            int16x8_t gm = vreinterpretq_s16_u16(vrhaddq_u16(g[0], g[1]));
            int16x8_t bm = vreinterpretq_s16_u16(vrhaddq_u16(b[0], b[1]));
            uint8x8x4_t normalized = {{
                ax_jenc_samples(vreinterpretq_s16_u16(r[0]), 77,
                                vreinterpretq_s16_u16(g[0]), 150,
                                vreinterpretq_s16_u16(b[0]), 29, 0),
                ax_jenc_samples(rm, -43, gm, -85, bm, 128, 128 << 8),
                ax_jenc_samples(vreinterpretq_s16_u16(r[1]), 77,
                                vreinterpretq_s16_u16(g[1]), 150,
                                vreinterpretq_s16_u16(b[1]), 29, 0),
                ax_jenc_samples(rm, 128, gm, -107, bm, -21, 128 << 8),
            }};

            vst4_u8(dst + x, normalized);
        }
#endif
        for (; x < width * 2; x += 4) {
            unsigned p0 = src[x] | (unsigned)src[x + 1] << 8;
            unsigned p1 = src[x + 2] | (unsigned)src[x + 3] << 8;
            int r0 = ax_jenc_expand(p0 >> 11, 5), r1 = ax_jenc_expand(p1 >> 11, 5);
            int g0 = ax_jenc_expand(p0 >> 5 & 63, 6), g1 = ax_jenc_expand(p1 >> 5 & 63, 6);
            int b0 = ax_jenc_expand(p0 & 31, 5), b1 = ax_jenc_expand(p1 & 31, 5);
            int r = (r0 + r1 + 1) / 2, g = (g0 + g1 + 1) / 2, b = (b0 + b1 + 1) / 2;

            dst[x] = ax_jenc_sample(77 * r0 + 150 * g0 + 29 * b0);
            dst[x + 1] = ax_jenc_sample((128 << 8) - 43 * r - 85 * g + 128 * b);
            dst[x + 2] = ax_jenc_sample(77 * r1 + 150 * g1 + 29 * b1);
            dst[x + 3] = ax_jenc_sample((128 << 8) + 128 * r - 107 * g - 21 * b);
        }
        for (; x < dst_stride; x += 4)
            memcpy(dst + x, dst + x - 4, 4);
    }
    for (uint32_t y = height; y < ((height + 15) & ~15u); y++)
        memcpy(out + (size_t)y * dst_stride, out + (size_t)(height - 1) * dst_stride,
               dst_stride);
}

struct ax_jenc_header {
    uint32_t width, height;
    int quality;
    size_t size;
    uint8_t bytes[1024];
    uint32_t quant[32];
};

struct ax_jenc_header_builder {
    struct jpeg_compress_struct jpeg;
    struct jpeg_error_mgr error;
    jmp_buf escape;
    unsigned char *table_bytes;
    unsigned long table_size;
    bool created;
};

static void ax_jenc_header_error(j_common_ptr jpeg)
{
    struct ax_jenc_header_builder *builder = jpeg->client_data;

    longjmp(builder->escape, 1);
}

/* Only generate JPEG syntax here. JENC performs the DCT, quantization and
 * entropy coding, and writes EOI. The tables match the register program. */
static int ax_jenc_header_prepare(struct ax_jenc_header *header,
                                  uint32_t width, uint32_t height, int quality)
{
    struct ax_jenc_header_builder *b;
    volatile int result = -EIO;
    const uint8_t frame_scan[] = {
        0xff, 0xc0, 0, 17, 8,
        height >> 8, height & 0xff, width >> 8, width & 0xff, 3,
        1, 0x22, 0, 2, 0x11, 1, 3, 0x11, 1,
        0xff, 0xda, 0, 12, 3, 1, 0, 2, 0x11, 3, 0x11, 0, 63, 0,
    };

    if (header->width == width && header->height == height &&
        header->quality == quality)
        return 0;
    b = calloc(1, sizeof(*b));
    if (!b)
        return -ENOMEM;
    b->jpeg.err = jpeg_std_error(&b->error);
    b->error.error_exit = ax_jenc_header_error;
    b->jpeg.client_data = b;
    if (setjmp(b->escape))
        goto done;
    jpeg_create_compress(&b->jpeg);
    b->created = true;
    b->jpeg.input_components = 3;
    b->jpeg.in_color_space = JCS_YCbCr;
    jpeg_set_defaults(&b->jpeg);
    jpeg_set_quality(&b->jpeg, quality, TRUE);
    jpeg_mem_dest(&b->jpeg, &b->table_bytes, &b->table_size);
    jpeg_write_tables(&b->jpeg);
    if (b->table_size < 4 || b->table_size - 2 + sizeof(frame_scan) > sizeof(header->bytes))
        goto done;
    memcpy(header->bytes, b->table_bytes, b->table_size - 2);
    memcpy(header->bytes + b->table_size - 2, frame_scan, sizeof(frame_scan));
    /* JENC reads four consecutive column coefficients per register, in
     * groups of two columns, top half before bottom half. */
    for (unsigned t = 0; t < 2; t++) {
        const UINT16 *q = b->jpeg.quant_tbl_ptrs[t]->quantval;
        for (unsigned i = 0; i < 16; i++) {
            unsigned base = 2 * (i / 4) + (i & 1) + ((i & 2) ? 32 : 0);
            header->quant[t * 16 + i] = (uint32_t)q[base] << 24 |
                                       (uint32_t)q[base + 8] << 16 |
                                       (uint32_t)q[base + 16] << 8 |
                                       q[base + 24];
        }
    }
    header->size = b->table_size - 2 + sizeof(frame_scan);
    header->width = width;
    header->height = height;
    header->quality = quality;
    result = 0;
done:
    if (b->created || b->jpeg.mem)
        jpeg_destroy_compress(&b->jpeg);
    free(b->table_bytes);
    free(b);
    return result;
}

static void ax_jenc_build_cmd(uint32_t *cmd, const struct ax_jenc_header *header,
                             uint32_t input, uint32_t stride, uint32_t output,
                             uint32_t capacity, uint64_t status)
{
    uint32_t *sw = cmd + 4;
    unsigned i = 516;
    uint32_t w = header->width, h = header->height;
    uint32_t aligned_w = (w + 15) & ~15u, aligned_h = (h + 15) & ~15u;

    memset(cmd, 0, AX_JENC_WORDS * sizeof(*cmd));
    cmd[0] = RREG_HDR(1, 0x68);
    cmd[4] = WREG_BURST(511, SWREG_ADDR(1));
    sw[1] = 0x9fd;             /* IRQ sources */
    sw[2] = 0xf0;              /* stream/input endian */
    sw[3] = 0xff000000;        /* AXI read/write IDs */
    sw[4] = 0x80000000;
    sw[5] = (aligned_w / 8) << 20 | (aligned_h / 8) << 8;
    sw[8] = output + header->size;
    sw[9] = capacity - header->size;
    sw[12] = input;
    sw[20] = stride << 16;
    sw[38] = 2u << 28;         /* packed YUYV */
    sw[39] = 0x4c85962b;
    sw[40] = 0x1d509090;
    sw[41] = 0xb6940000;
    sw[81] = 0x10000000;       /* standard JPEG Huffman tables */
    memcpy(&sw[82], header->quant, sizeof(header->quant));
    sw[193] = 0x10;
    sw[210] = stride << 11;   /* packed input row length in bytes */
    sw[246] = 0x1000;
    sw[261] = 0x0400;
    sw[272] = UINT32_MAX;
    sw[289] = 0x9090b694;
    sw[349] = 0x80000000;
    /* Clear the auxiliary JENC banks before starting a new still frame. */
    for (unsigned toggle = 0; toggle < 4; ++toggle) {
        cmd[i++] = WREG_BURST(1, 0x1184);
        cmd[i++] = toggle & 1 ? 0 : 0x10;
    }
    cmd[i++] = WREG_BURST(1, 0x2800);
    cmd[i++] = 0x44;
    for (unsigned bank = 0; bank < 16; ++bank) {
        cmd[i++] = WREG_BURST(1, 0x2014 + bank * 0x20);
        cmd[i++] = 0;
    }
    cmd[i++] = WREG_BURST(1, SWREG_ADDR(5));
    cmd[i++] = sw[5] | 1;
    cmd[i++] = STALL_WORD(1);
    i++;
    cmd[i++] = RREG_HDR(512, SUBMODULE_MAIN_ADDR);
    cmd[i++] = (uint32_t)status;
    cmd[i++] = status >> 32;
    i++;
    cmd[i++] = CLRINT_WORD(SWREG_ADDR(5));
    cmd[i++] = 0xfffffffe;
    cmd[i++] = CLRINT_WORD(SWREG_ADDR(1));
    cmd[i++] = UINT32_MAX;
    cmd[i++] = RREG_HDR(27, 0);
    i += 3;
    cmd[i] = JMP_TAIL_WORD;
}

#endif
