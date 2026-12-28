/* SPDX-License-Identifier: MIT */
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ax_rate.h"
#include "vcenc_encode.h"

static struct onekvm_video_encoder_config_v1 config(void)
{
    return (struct onekvm_video_encoder_config_v1) {
        .struct_size = sizeof(struct onekvm_video_encoder_config_v1),
        .codec = ONEKVM_VIDEO_CODEC_H265, .quality_factor = 0.5, .fps = 60,
        .initial_qp = 22, .min_qp = 12, .max_qp = 48,
    };
}

static void bounds_and_feedback(void)
{
    for (unsigned codec = 0; codec < 2; codec++) {
        struct ax_rate rate;
        struct vcenc_rc next;
        struct onekvm_video_encoder_config_v1 c = config();
        c.min_qp = 30;
        c.max_qp = 36;
        assert(ax_rate_configure(&rate, &c) == 0);
        assert(rate.initial_qp == 30);
        for (unsigned i = 0; i < 600; i++) {
            unsigned qp = ax_rate_prepare(&rate, &next, codec, 1920, 1080, 60, 30, i % 30 == 0);
            assert(qp >= 30 && qp <= 36);
            /* A rich scene must reach the configured ceiling. */
            if (i == 29)
                assert(qp == 36);
            if (i == 599)
                assert(qp == 30);
            ax_rate_commit(&rate, &next, i < 300 ? 500000 : 32);
        }
        assert(rate.controller.frames == 600);
    }
}

static void config_and_retarget(void)
{
    struct ax_rate rate;
    struct vcenc_rc next, retry;
    struct onekvm_video_encoder_config_v1 c = config();
    assert(ax_rate_configure(&rate, &c) == 0);
    assert(rate.min_qp == 16 && rate.max_qp == 48 && rate.initial_qp == 22);
    assert(ax_rate_target_kbps(&rate, 1920, 1080, 60) == 5000);
    assert(ax_rate_target_kbps(&rate, 3840, 2160, 30) == 10000);
    assert(ax_rate_set_quality(&rate, 0.1) == 0);
    assert(ax_rate_target_kbps(&rate, 1920, 1080, 60) == 1000);
    assert(ax_rate_prepare(&rate, &next, 1, 1920, 1080, 60, 30, 1) == 22);
    /* An encode failure must not advance feedback or the GOP's QP state. */
    assert(ax_rate_prepare(&rate, &retry, 1, 1920, 1080, 60, 30, 1) == 22);
    assert(rate.controller.frames == 0 && memcmp(&next, &retry, sizeof(next)) == 0);
    ax_rate_commit(&rate, &next, 25000);
    assert(ax_rate_set_quality(&rate, 0.8) == 0);
    ax_rate_prepare(&rate, &next, 1, 1920, 1080, 30, 30, 0);
    assert(rate.controller.frames == 1 && rate.controller.bitrate == 4000000);
    assert(rate.controller.fps == 30);
    ax_rate_commit(&rate, &next, 1000);
    ax_rate_prepare(&rate, &next, 1, 1280, 720, 60, 30, 1);
    assert(next.frames == 0 && next.w == 1280 && next.h == 720);

    c.fps = 0;
    assert(ax_rate_configure(&rate, &c) == 0);
    ax_rate_prepare(&rate, &next, 1, 1920, 1080, 120, 30, 1);
    assert(next.fps == 120 && next.bitrate == 10000000);
    ax_rate_prepare(&rate, &next, 1, 3840, 2160, 30, 30, 1);
    assert(next.fps == 30 && next.bitrate == 10000000);

    c.bitrate_kbps = 2400;
    assert(ax_rate_configure(&rate, &c) == 0);
    ax_rate_set_quality(&rate, 0.01);
    assert(ax_rate_target_kbps(&rate, 3840, 2160, 30) == 2400);
    c.struct_size = offsetof(struct onekvm_video_encoder_config_v1, bitrate_kbps);
    assert(ax_rate_configure(&rate, &c) == 0 && rate.bitrate_kbps == 0);
    assert(rate.min_qp == 16 && rate.max_qp == 51 && rate.initial_qp == 32);
    c = config();
    c.max_qp = 12;
    assert(ax_rate_configure(&rate, &c) != 0);
    c = config();
    c.min_qp = 40;
    c.max_qp = 30;
    assert(ax_rate_configure(&rate, &c) != 0);
    c = config();
    c.quality_factor = NAN;
    assert(ax_rate_configure(&rate, &c) != 0);
    assert(ax_rate_set_quality(&rate, INFINITY) != 0);
    assert(ax_rate_set_quality(&rate, -0.1) != 0);
}

static void adaptive_intra(unsigned codec)
{
    const char *key = "ONEKVM_AX_ADAPTIVE_INTRA_QP";
    struct onekvm_video_encoder_config_v1 c = {
        .struct_size = sizeof(c), .quality_factor = 0.5, .fps = 0, .bitrate_kbps = 2000,
    };
    struct ax_rate rate, settings;
    struct vcenc_rc next, retry;
    const unsigned floor = codec == ENC_CODEC_HEVC ? 37 : 39;

    struct onekvm_video_encoder_options_v1 options = { .base = c, .adaptive_compression = 1 };
    options.base.struct_size = sizeof(options);
    assert(unsetenv(key) == 0);
    assert(ax_rate_configure(&rate, &options.base) == 0);
#ifdef AXERA_NANOKVM_GO
    assert(!rate.adaptive_intra);
#else
    assert(ax_rate_prepare(&rate, &next, codec, 1920, 1080, 60, 30, 1) == floor);
    ax_rate_commit(&rate, &next, 12000);
    assert(rate.constrained);
    assert(setenv(key, "1", 1) == 0);
    options.adaptive_compression = 0;
    assert(ax_rate_configure(&settings, &options.base) == 0);
    ax_rate_retarget(&rate, &settings);
    assert(!rate.constrained && !rate.adaptive_intra && rate.controller.frames == 1);
    options.adaptive_compression = 1;
    assert(ax_rate_configure(&settings, &options.base) == 0);
    ax_rate_retarget(&rate, &settings);
    ax_rate_prepare(&rate, &next, codec, 1920, 1080, 60, 30, 1);
    assert(rate.constrained && rate.controller.frames == 1);
    options.base.min_qp = 12;
    assert(ax_rate_configure(&settings, &options.base) == 0 && !settings.adaptive_intra);
#endif
    assert(setenv(key, "true", 1) == 0);
    assert(ax_rate_configure(&rate, &c) == 0);
    assert(ax_rate_prepare(&rate, &next, codec, 1920, 1080, 60, 30, 1) == 32);
    assert(!rate.constrained);
    assert(setenv(key, "1", 1) == 0);
    assert(ax_rate_configure(&rate, &c) == 0);
#ifdef AXERA_NANOKVM_GO
    assert(!rate.adaptive_intra);
    assert(unsetenv(key) == 0);
    (void)settings; (void)retry; (void)floor;
#else
    for (unsigned i = 0; i < 300; ++i) {
        int idr = i % 30 == 0;
        unsigned qp = ax_rate_prepare(&rate, &next, codec, 1920, 1080, 60, 30, idr);
        assert(rate.constrained && rate.initial_qp == 32);
        assert(qp == next.pending_qp);
        if (idr) {
            assert(qp == floor && next.qp_i == qp);
            assert(ax_rate_prepare(&rate, &retry, codec, 1920, 1080, 60, 30, 1) == qp);
            assert(rate.controller.frames == i);
        }
        ax_rate_commit(&rate, &next, idr ? 12000 : 256);
        assert(rate.controller.qp_last == qp);
    }
    const int caps[] = {2200, 2400, 2200, 2000, 0, 2200};
    const int low[] = {1, 0, 0, 1, 0, 0};
    for (unsigned i = 0; i < sizeof(caps) / sizeof(caps[0]); ++i) {
        c.bitrate_kbps = caps[i];
        assert(ax_rate_configure(&settings, &c) == 0);
        ax_rate_retarget(&rate, &settings);
        assert(rate.controller.frames == 300 + i);
        assert(rate.controller.bitrate == (caps[i] ? caps[i] : 5000) * 1000);
        unsigned qp = ax_rate_prepare(&rate, &next, codec, 1920, 1080, 60, 30, 1);
        assert(rate.constrained == low[i]);
        assert(low[i] ? qp == floor : qp < floor);
        ax_rate_commit(&rate, &next, 12000);
    }
    /* The first GOP can reach QP 51. Its feedback must not push the
     * adaptive floor past 44, or ratchet up on subsequent IDRs. */
    c.bitrate_kbps = 1600;
    assert(ax_rate_configure(&rate, &c) == 0);
    for (unsigned i = 0; i < 120; i++) {
        const int idr = i % 30 == 0;
        unsigned qp = ax_rate_prepare(&rate, &next, codec, 1920, 1080, 60, 30, idr);
        if (!i)
            assert(qp == floor);
        else if (idr) {
            assert(rate.controller.gop_p_n == 29 && !next.gop_p_n);
            assert(qp == 44 && next.qp_i == qp && next.pending_qp == qp);
            assert(ax_rate_prepare(&rate, &retry, codec, 1920, 1080, 60, 30, 1) == qp);
        }
        ax_rate_commit(&rate, &next, idr ? 16000 : 64000);
    }
    /* Preserve feedback across a retarget but ignore a P sample too
     * short to describe the scene after a forced keyframe. */
    c.bitrate_kbps = 2200;
    assert(ax_rate_configure(&settings, &c) == 0);
    ax_rate_retarget(&rate, &settings);
    assert(ax_rate_prepare(&rate, &next, codec, 1920, 1080, 60, 30, 1) == 44);
    ax_rate_commit(&rate, &next, 16000);
    ax_rate_prepare(&rate, &next, codec, 1920, 1080, 60, 30, 0);
    ax_rate_commit(&rate, &next, 64000);
    assert(rate.controller.gop_p_n == 1);
    c.bitrate_kbps = 1800;
    assert(ax_rate_configure(&settings, &c) == 0);
    ax_rate_retarget(&rate, &settings);
    assert(ax_rate_prepare(&rate, &next, codec, 1920, 1080, 60, 30, 1) == floor);
    for (unsigned count = 3; count <= 4; count++) {
        rate.controller.gop_p_n = count;
        rate.controller.gop_p_qp_sum = 43.0 * count;
        unsigned qp = ax_rate_prepare(&rate, &next, codec, 1920, 1080, 60, 30, 1);
        assert(qp == (count == 4 ? 41 : floor));
    }

    c.bitrate_kbps = 1500;
    assert(ax_rate_configure(&rate, &c) == 0);
    ax_rate_prepare(&rate, &next, codec, 1280, 720, 60, 30, 1);
    assert(!rate.constrained);
    ax_rate_prepare(&rate, &next, codec, 1920, 1080, 30, 30, 1);
    assert(!rate.constrained);
    ax_rate_prepare(&rate, &next, codec, 1920, 1080, 120, 30, 1);
    assert(!rate.constrained);
    for (unsigned i = 0; i < 3; ++i) {
        /* Explicit values matching the defaults are still manual controls. */
        c.initial_qp = i == 0 ? 32 : 0;
        c.min_qp = i == 1 ? 16 : 0;
        c.max_qp = i == 2 ? 51 : 0;
        assert(ax_rate_configure(&rate, &c) == 0);
        assert(ax_rate_prepare(&rate, &next, codec, 1920, 1080, 60, 30, 1) == 32);
        assert(!rate.constrained);
    }
    assert(unsetenv(key) == 0);
#endif
}

static void pps_and_frame_qp_are_independent(void)
{
    vcenc_geom geom;
    uint32_t words[ENC_CMDBUF_WORDS];
    assert(vcenc_geom_build(&geom, 1920, 1080) == 0);
    for (unsigned codec = 0; codec < 2; codec++) {
        struct vcenc_frame frame = {
            .frame_num = 1, .qp = 38, .pic_init_qp = 22,
            .rc_mode = ENC_RC_FIXQP, .codec = codec,
        };
        assert(vcenc_build_encode_cmdbuf(words, 0x50000000, &geom, 0x60000000, &frame));
        uint32_t sw7 = words[5 + 7 - 1];
        assert((sw7 >> 26) == 22 && ((sw7 >> 8) & 63) == 38);
        assert((words[5 + 6 - 1] & 1) == 0);
    }
}

int main(void)
{
    bounds_and_feedback();
    config_and_retarget();
    adaptive_intra(ENC_CODEC_H264);
    adaptive_intra(ENC_CODEC_HEVC);
    pps_and_frame_qp_are_independent();
    puts("AX630C rate control: PASS");
    return 0;
}
