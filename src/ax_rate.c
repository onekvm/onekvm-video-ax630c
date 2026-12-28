/* SPDX-License-Identifier: MIT */
#include "ax_rate.h"

#include <math.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

int ax_rate_set_quality(struct ax_rate *rate, double quality)
{
    if (!rate || !isfinite(quality) || quality < 0 || quality > 1)
        return -1;
    rate->quality = quality;
    return 0;
}

int ax_rate_configure(struct ax_rate *rate,
                      const struct onekvm_video_encoder_config_v1 *config)
{
    struct onekvm_video_encoder_config_v1 c = {0};
    struct ax_rate next = {0};
    const size_t base = offsetof(struct onekvm_video_encoder_config_v1, bitrate_kbps);

    if (!rate || !config || config->struct_size < base)
        return -1;
    memcpy(&c, config, base);
    /* Optional fields may be absent on older ABI callers. */
#define COPY_FIELD(field) \
    if (config->struct_size >= offsetof(struct onekvm_video_encoder_config_v1, field) + sizeof(c.field)) \
        c.field = config->field
    COPY_FIELD(bitrate_kbps);
    COPY_FIELD(initial_qp);
    COPY_FIELD(min_qp);
    COPY_FIELD(max_qp);
#undef COPY_FIELD
    if (ax_rate_set_quality(&next, c.quality_factor) ||
        (c.bitrate_kbps && (c.bitrate_kbps < 100 || c.bitrate_kbps > 50000)) ||
        c.initial_qp < 0 || c.initial_qp > 51 ||
        c.min_qp < 0 || c.min_qp > 51 || c.max_qp < 0 || c.max_qp > 51 ||
        (c.min_qp && c.max_qp && c.min_qp > c.max_qp) || c.fps < 0 || c.fps > 240)
        return -1;
    next.min_qp = c.min_qp > (int)VCENC_QP_MIN ? (uint32_t)c.min_qp : VCENC_QP_MIN;
    next.max_qp = c.max_qp ? (uint32_t)c.max_qp : VCENC_QP_MAX;
    if (next.min_qp > next.max_qp)
        return -1;
    next.initial_qp = vcenc_rc_clampu(c.initial_qp ? c.initial_qp : 32,
                                     next.min_qp, next.max_qp);
    next.bitrate_kbps = (uint32_t)c.bitrate_kbps;
    next.fps = (uint32_t)c.fps;
#ifndef AXERA_NANOKVM_GO
    int adaptive;
    if (config->struct_size >= sizeof(struct onekvm_video_encoder_options_v1)) {
        const struct onekvm_video_encoder_options_v1 *options = (const void *)config;
        adaptive = options->adaptive_compression == 1;
    } else {
        const char *opt = getenv("ONEKVM_AX_ADAPTIVE_INTRA_QP");
        adaptive = opt && !strcmp(opt, "1");
    }
    next.adaptive_intra = adaptive && c.bitrate_kbps > 0 &&
                          !c.initial_qp && !c.min_qp && !c.max_qp;
#endif
    *rate = next;
    return 0;
}

uint32_t ax_rate_target_kbps(const struct ax_rate *rate, uint32_t w, uint32_t h,
                             uint32_t fps)
{
    double target;

    if (rate->bitrate_kbps)
        return rate->bitrate_kbps;
    /* 1080p60 at full quality targets 10 Mbps; scale bits per pixel/frame. */
    target = (double)w * h * 10000.0 / (1920.0 * 1080.0) *
             rate->quality * fps / 60.0;
    if (target < 100)
        return 100;
    if (target > 50000)
        return 50000;
    return (uint32_t)target;
}

void ax_rate_retarget(struct ax_rate *rate, const struct ax_rate *settings)
{
    struct ax_rate next = *settings;
    if (rate->ready) {
        struct vcenc_rc *rc = &next.controller;
        *rc = rate->controller;
        next.ready = 1;
        next.constrained = rate->constrained && next.adaptive_intra &&
                           next.bitrate_kbps < 2400;
        rc->qp_min = next.min_qp;
        rc->qp_max = next.max_qp;
        vcenc_rc_set_target(rc, 1000.0 * ax_rate_target_kbps(&next, rc->w, rc->h, rc->fps),
                            rc->fps);
        rc->qp_seed = vcenc_rc_clampu(rc->qp_seed, rc->qp_min, rc->qp_max);
        if (rate->initial_qp != next.initial_qp) {
            /* Apply an explicit new seed at the next scheduled IDR. */
            rc->qp_seed = next.initial_qp;
            rc->retargeted = 1;
        }
    }
    *rate = next;
}

uint32_t ax_rate_prepare(struct ax_rate *rate, struct vcenc_rc *next,
                         uint32_t codec, uint32_t w, uint32_t h,
                         uint32_t input_fps, uint32_t gop, int idr)
{
    struct vcenc_rc *rc = &rate->controller;
    uint32_t fps = rate->fps;
    if (!fps || (input_fps && input_fps < fps)) fps = input_fps;
    if (!fps) fps = 60;
    double target = (double)ax_rate_target_kbps(rate, w, h, fps) * 1000.0;

    if (!rate->ready || rc->codec != codec || rc->w != w || rc->h != h) {
        vcenc_rc_init(rc, codec, w, h, fps, target, gop, VCENC_RC_CBR);
        rc->qp_min = rate->min_qp;
        rc->qp_max = rate->max_qp;
        rc->qp_seed = rc->qp_i = rc->qp_last = rate->initial_qp;
        rate->ready = 1;
    } else {
        vcenc_rc_set_target(rc, target, fps);
        vcenc_rc_set_gop(rc, gop);
    }
    rate->constrained = rate->adaptive_intra && w == 1920 && h == 1080 && fps == 60 &&
                        (rate->bitrate_kbps <= 2000 ||
                         (rate->constrained && rate->bitrate_kbps < 2400));
    /* Commit feedback only after a complete, validated access unit. */
    *next = *rc;
    uint32_t qp = vcenc_rc_pick_qp(next, idr);
    if (idr && rate->constrained) {
        /* On a busy desktop the normal CBR decision can already exceed
         * the seed. Reserve two QP steps of detail over the previous P
         * frames instead of four. Ignore short runs between recovery IDRs.
         * pick_qp cleared next's P history, so read the committed GOP. */
        uint32_t floor = vcenc_rc_seed_qp(codec, vcenc_rc_bpp(next)) + 2;
        if (rc->gop_p_n >= 4) {
            long mean_p = lrint(rc->gop_p_qp_sum / rc->gop_p_n);
            floor = vcenc_rc_clampu(mean_p - 2, floor, VCENC_RC_P_CEIL_LATER - 2);
        }
        if (qp < floor)
            next->pending_qp = next->qp_i = vcenc_rc_clampu(floor, next->qp_min, next->qp_max);
    }
    return next->pending_qp;
}

void ax_rate_commit(struct ax_rate *rate, struct vcenc_rc *next, size_t bytes)
{
    vcenc_rc_update(next, (double)bytes * 8.0, next->pending_qp);
    rate->controller = *next;
}
