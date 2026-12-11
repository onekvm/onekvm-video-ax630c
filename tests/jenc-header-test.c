/* SPDX-License-Identifier: MIT */
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../src/ax_mjpeg.h"

static void check_header(void)
{
    const unsigned w = 32, h = 32;
    struct ax_jenc_header hdr = {0};
    struct jpeg_compress_struct jpeg;
    struct jpeg_decompress_struct decoder;
    struct jpeg_error_mgr error;
    uint8_t row[32 * 3];
    uint8_t *software = NULL;
    unsigned long software_size = 0;
    uint8_t *payload;
    size_t scan, scan_size;
    uint32_t command[AX_JENC_WORDS];

    assert(ax_jenc_header_prepare(&hdr, w, h, 73) == 0);
    assert(hdr.size < sizeof(hdr.bytes) && hdr.bytes[0] == 0xff && hdr.bytes[1] == 0xd8);
    jpeg.err = jpeg_std_error(&error);
    jpeg_create_compress(&jpeg);
    jpeg_mem_dest(&jpeg, &software, &software_size);
    jpeg.image_width = w;
    jpeg.image_height = h;
    jpeg.input_components = 3;
    jpeg.in_color_space = JCS_RGB;
    jpeg_set_defaults(&jpeg);
    jpeg_set_quality(&jpeg, 73, TRUE);
    jpeg_start_compress(&jpeg, TRUE);
    memset(row, 80, sizeof(row));
    while (jpeg.next_scanline < jpeg.image_height) {
        JSAMPROW line = row;
        assert(jpeg_write_scanlines(&jpeg, &line, 1) == 1);
    }
    jpeg_finish_compress(&jpeg);
    for (scan = 2; scan + 1 < software_size; scan += 2) {
        size_t length = (size_t)software[scan + 2] * 256 + software[scan + 3];
        assert(software[scan] == 0xff && length >= 2);
        if (software[scan + 1] == 0xda) {
            scan += length + 2;
            break;
        }
        scan += length;
    }
    assert(scan + 2 < software_size);
    scan_size = software_size - scan;
    payload = malloc(hdr.size + scan_size);
    assert(payload);
    memcpy(payload, hdr.bytes, hdr.size);
    memcpy(payload + hdr.size, software + scan, scan_size);

    decoder.err = jpeg_std_error(&error);
    jpeg_create_decompress(&decoder);
    jpeg_mem_src(&decoder, payload, hdr.size + scan_size);
    assert(jpeg_read_header(&decoder, TRUE) == JPEG_HEADER_OK);
    assert(decoder.image_width == w && decoder.image_height == h);
    assert(jpeg_start_decompress(&decoder));
    while (decoder.output_scanline < decoder.output_height) {
        JSAMPROW line = row;
        assert(jpeg_read_scanlines(&decoder, &line, 1) == 1);
        for (size_t i = 0; i < sizeof(row); i++)
            assert(row[i] == 80);
    }
    assert(jpeg_finish_decompress(&decoder));
    jpeg_destroy_decompress(&decoder);

    ax_jenc_build_cmd(command, &hdr, 0x48000000, w * 2, 0x50000000, 0x44000000, false);
    assert(command[12] == 0x50000000 + hdr.size);
    assert(command[13] == AX_JENC_OUTPUT - hdr.size);
    assert(command[16] == 0x48000000 && command[24] == (w * 2u << 16));
    assert(command[563] == 0x44000000 && command[574] == JMP_TAIL_WORD);
    assert(!memcmp(command + 4 + 82, hdr.quant, sizeof(hdr.quant)));
    ax_jenc_build_cmd(command, &hdr, 0x48000000, w * 2, 0x50000000, 0x44000000, true);
    assert(command[6] == 0x1f0 && command[42] == 0x40000000 && command[45] == 0xb6947a88);

    uint32_t medium = hdr.quant[0];
    assert(ax_jenc_header_prepare(&hdr, w, h, 100) == 0 && hdr.quant[0] == 0x01010101);
    assert(ax_jenc_header_prepare(&hdr, w, h, 1) == 0 && hdr.quant[0] > medium);
    jpeg_destroy_compress(&jpeg);
    free(software);
    free(payload);
}

static void check_colour(void)
{
    const uint8_t samples[] = {16, 128, 235, 128, 126, 70, 126, 190};
    uint8_t out[16 * 32];

    ax_jenc_convert(out, samples, 4, 1, 8, 32, false);
    assert(out[0] == 0 && out[1] == 128 && out[2] == 255 && out[3] == 128);
    assert(out[5] < 70 && out[7] > 190);
    for (unsigned i = 1; i < 16; ++i)
        assert(!memcmp(out, out + 32 * i, 32));

    const uint8_t rgb[] = {0, 0, 0xff, 0xff, 0, 0xf8, 0, 0xf8};
    ax_jenc_rgb565(out, rgb, 4, 1, 8, 32);
    assert(out[0] == 0 && out[1] == 128 && out[2] == 255 && out[3] == 128);
    assert(out[4] == 77 && out[5] == 85 && out[6] == 77 && out[7] == 255);
}

int main(void)
{
    check_header();
    check_colour();
    puts("JENC header, complete JPEG decoding, quantization and colour range PASS");
}
