/* SPDX-License-Identifier: MIT */
#define _GNU_SOURCE
#include <assert.h>
#include <stdarg.h>
#include "../src/ax630c_video.c"

static unsigned pending[AX_MAX_BUFS], next, count, queued[AX_MAX_BUFS], requeues;
static int never_empty;
int __real_poll(struct pollfd *, nfds_t, int);
int __wrap_poll(struct pollfd *fds, nfds_t nfd, int timeout)
{
    if (nfd && fds[0].fd == 123) {
        fds[0].revents = next < count ? POLLIN : 0;
        return fds[0].revents ? 1 : 0;
    }
    return __real_poll(fds, nfd, timeout);
}
int __wrap_ioctl(int fd, unsigned long request, ...)
{
    assert(fd == 123);
    va_list args; va_start(args, request);
    struct v4l2_buffer *buf = va_arg(args, struct v4l2_buffer *); va_end(args);
    if (request == VIDIOC_DQBUF) {
        if (next >= count && !never_empty) { errno = EAGAIN; return -1; }
        buf->index = never_empty ? (next++ + 1) % AX_MAX_BUFS : pending[next++];
        return 0;
    }
    assert(request == VIDIOC_QBUF && requeues < AX_MAX_BUFS);
    queued[requeues++] = buf->index;
    return 0;
}
struct waiter { struct ax_encoder *enc; struct ax_source *src; int rc; };
static void *wait_slot(void *arg)
{
    struct waiter *waiter = arg;
    char error[64];
    waiter->rc = ax_wait_encode_slot(waiter->enc, waiter->src, error, sizeof(error));
    return NULL;
}
int main(void)
{
    /* A 60 Hz source paced before encoding delivers the requested count,
     * without catch-up bursts after a long stall or reset. */
    for (unsigned fps = 1; fps <= 60; fps++) {
        struct ax_pacer pacer = {0};
        unsigned frames = 0;
        for (uint64_t now = 1000000000; now < 2000000000; now += 1000000) {
            uint64_t deadline = ax_pacer_deadline(&pacer, fps, 60);
            if (!pacer.fps) continue;
            if (!deadline || now >= deadline) { frames++; ax_pacer_advance(&pacer, now); }
        }
        if (fps < 60) assert(frames == fps);
        else assert(frames == 0); /* Native capture keeps its own clock. */
    }
    struct ax_pacer pacer = {0};
    assert(!ax_pacer_deadline(&pacer, 30, 60));
    ax_pacer_advance(&pacer, 1000000000);
    ax_pacer_advance(&pacer, 4000000000);
    assert(pacer.next_ns > 4000000000 && pacer.next_ns < 4034000000);
    assert(!ax_pacer_deadline(&pacer, 60, 60));
    assert(!ax_pacer_deadline(&pacer, 30, 60));
    assert(ax_nominal_fps(59) == 60 && ax_nominal_fps(29) == 30);
    assert(ax_nominal_fps(24) == 24 && ax_nominal_fps(25) == 25);
    /* Automatic must clear an existing manual deadline and publish native
     * timing at both 120 Hz and 30 Hz, including no-signal cadence. */
    assert(!ax_pacer_deadline(&pacer, 0, 120) && !pacer.fps);
    assert(ax_effective_fps(0, 120) == 120);
    assert(ax_effective_fps(0, 30) == 30);
    assert(ax_effective_fps(0, 5) == 5);
    assert(ax_effective_fps(30, 120) == 30);
    struct onekvm_video_encoder_config_v1 config = {
        .struct_size = sizeof(config), .codec = ONEKVM_VIDEO_CODEC_H264,
        .quality_factor = 0.5, .fps = 60,
    };
    void *opaque = NULL;
    char create_error[128];
    assert(ax_encoder_create(&config, &opaque, create_error, sizeof(create_error)) == 0);
    struct ax_encoder *automatic = opaque;
    assert(automatic->fps == 60);
    struct vcenc_rc feedback;
    ax_rate_prepare(&automatic->rate, &feedback, ENC_CODEC_H264, 1920, 1080, 60, 30, 1);
    ax_rate_commit(&automatic->rate, &feedback, 7500);
    automatic->pps_qp = automatic->rate.initial_qp;
    automatic->seq = 7;
    automatic->pacer.next_ns = 1234;
    atomic_store(&automatic->color_info, 8);
    config.bitrate_kbps = 1500;
    assert(ax_encoder_reset(automatic, &config, create_error, sizeof(create_error)) == 0);
    assert(!automatic->force_idr && automatic->seq == 7);
    assert(automatic->pacer.next_ns == 1234 && atomic_load(&automatic->color_info) == 8);
    assert(automatic->rate.controller.frames == 1 && automatic->rate.controller.bitrate == 1500000);
    assert(automatic->rate.controller.last_idr_bits == 60000);
    config.min_qp = 19;
    config.initial_qp = 22;
    config.max_qp = 24;
    assert(ax_encoder_reset(automatic, &config, create_error, sizeof(create_error)) == 0);
    assert(!automatic->force_idr && automatic->pps_qp == 32);
    assert(ax_rate_prepare(&automatic->rate, &feedback, ENC_CODEC_H264, 1920, 1080, 60, 30, 0) == 24);
    ax_rate_commit(&automatic->rate, &feedback, 500);
    assert(ax_rate_prepare(&automatic->rate, &feedback, ENC_CODEC_H264, 1920, 1080, 60, 30, 1) == 22);
    config.max_qp = 15;
    assert(ax_encoder_reset(automatic, &config, create_error, sizeof(create_error)) < 0);
    assert(automatic->rate.max_qp == 24 && automatic->rate.controller.frames == 2);
    assert(ax_encoder_request_keyframe(automatic, NULL, 0) == 0);
    config.struct_size = offsetof(struct onekvm_video_encoder_config_v1, bitrate_kbps);
    assert(ax_encoder_reset(automatic, &config, create_error, sizeof(create_error)) == 0);
    assert(automatic->force_idr && !automatic->rate.bitrate_kbps);
    assert(automatic->rate.max_qp == 51 && automatic->rate.controller.frames == 2);
    automatic->force_idr = 0;
    config.fps = 0;
    assert(ax_encoder_reset(automatic, &config, create_error, sizeof(create_error)) == 0);
    assert(automatic->fps == 0 && automatic->force_idr && !automatic->rate.ready);
    assert(!automatic->pacer.next_ns && !atomic_load(&automatic->color_info));
    automatic->force_idr = 0;
    config.gop = 45;
    assert(ax_encoder_reset(automatic, &config, create_error, sizeof(create_error)) == 0);
    assert(automatic->force_idr && automatic->gop == 45);
    ax_encoder_destroy(automatic);

    struct ax_source src;
    ax_source_init(&src);
    uint8_t frames[AX_MAX_BUFS][8];
    src.streaming = 1; src.cap_fd = 123; src.nbufs = AX_MAX_BUFS; src.fps = 60;
    for (unsigned i = 0; i < AX_MAX_BUFS; i++) src.map[i] = frames[i];
    src.held = 1; src.held_index = 0;
    /* Slot 1 is still borrowed by the preview worker, never queued or drained. */
    src.display_job_index = 1; src.display_job_complete = 0;
    pending[0] = 2; pending[1] = 3; pending[2] = 4; count = 3;
    const uint8_t *frame = frames[0];
    char error[128];
    {
        /* Row-buffered scaler must match the original per-pixel algorithm. */
        static const uint32_t sz[][4] = {{1920,1080,1280,720},{1920,1080,640,480},
            {1280,720,1920,1080},{3840,2160,1920,1080},{1366,768,1280,720},{1920,1080,1920,1080}};
        for (unsigned i = 0; i < sizeof(sz) / sizeof(sz[0]); i++) {
            uint32_t sw = sz[i][0], sh = sz[i][1], dw = sz[i][2], dh = sz[i][3], stride = sw * 2 + 64;
            uint8_t *in = malloc((size_t)stride * sh), *got = malloc((size_t)dw * dh * 2),
                    *ref = malloc((size_t)dw * dh * 2);
            for (size_t k = 0; k < (size_t)stride * sh; k++) in[k] = (uint8_t)(k * 2654435761u >> 13);
            for (uint32_t y = 0; y < dh; y++)
                for (uint32_t x = 0; x < dw; x += 2) {
                    const uint8_t *r = in + (size_t)(uint64_t)y * sh / dh * stride;
                    uint32_t sx = (uint32_t)((uint64_t)x * sw / dw) & ~1u;
                    memcpy(ref + ((size_t)y * dw + x) * 2, r + (size_t)sx * 2, 4);
                }
            ax_scale_yuyv(got, dw, dh, in, stride, sw, sh);
            assert(!memcmp(got, ref, (size_t)dw * dh * 2));
            free(in); free(got); free(ref);
        }
    }
    {
        /* Capture latency = one live input frame + age of the VIN stamp at
         * DQBUF. Idle poll() time must not appear in it. */
        struct v4l2_buffer b = {.flags = V4L2_BUF_FLAG_TIMESTAMP_MONOTONIC};
        struct timespec t;
        uint64_t now, ns;

        src.fps = 60;
        clock_gettime(CLOCK_MONOTONIC, &t);
        now = (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
        ns = now - 5000000ull;
        b.timestamp.tv_sec = ns / 1000000000ull;
        b.timestamp.tv_usec = ns % 1000000000ull / 1000;
        ax_update_capture_latency(&src, &b, ns);
        assert(src.capture_ns >= 16666666ull + 5000000ull &&
               src.capture_ns < 16666666ull + 5000000ull + 2000000ull);
        src.fps = 30;
        ax_update_capture_latency(&src, &b, ns);
        assert(src.capture_ns >= 33333333ull + 5000000ull);
        b.flags = 0; /* non-monotonic stamp: frame period only */
        ax_update_capture_latency(&src, &b, ns);
        assert(src.capture_ns == 33333333ull);
        b.flags = V4L2_BUF_FLAG_TIMESTAMP_MONOTONIC;
        ax_update_capture_latency(&src, &b, now + 1000000000ull); /* future */
        assert(src.capture_ns == 33333333ull);
    }
    assert(ax_latest_capture(&src, &frame, error, sizeof(error)) == 0);
    assert(frame == frames[4] && src.held_index == 4 && src.held);
    assert(next == 3 && requeues == 3 && queued[0] == 0 && queued[1] == 2 && queued[2] == 3);
    ax_requeue(&src); assert(queued[3] == 4 && requeues == 4);
    /* The drain remains bounded even if completed buffers keep arriving. */
    src.display_job_index = -1; src.held = 1; src.held_index = 0;
    next = requeues = 0; never_empty = 1;
    assert(ax_latest_capture(&src, &frame, error, sizeof(error)) == 0);
    assert(next == AX_MAX_BUFS - 1 && requeues == AX_MAX_BUFS - 1);
    ax_requeue(&src);
    never_empty = 0;
    /* Invalid driver indices do not leak the buffer already held. */
    src.held = 1; src.held_index = 0; next = requeues = 0;
    pending[0] = AX_MAX_BUFS; count = 1;
    assert(ax_latest_capture(&src, &frame, error, sizeof(error)) < 0);
    assert(!src.held && requeues == 1 && queued[0] == 0);

    /* Even without an RGB consumer, low-FPS waits must keep VIN moving. */
    next = requeues = 0; pending[0] = 1; count = 1;
    ax_service_auxiliary(&src);
    assert(next == 1 && requeues == 1 && queued[0] == 1 && !src.held);
    next = count = requeues = 0;

    struct ax_encoder enc = {.fps = 1};
    enc.pacer.fps = 1; enc.pacer.next_ns = ax_now_ns() + 1000000000;
    src.wake_fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    assert(src.wake_fd >= 0);
    struct waiter waiter = {.enc = &enc, .src = &src};
    pthread_t thread; assert(!pthread_create(&thread, NULL, wait_slot, &waiter));
    usleep(10000);
    assert(!pthread_mutex_trylock(&src.lock)); pthread_mutex_unlock(&src.lock);
    uint64_t start = ax_now_ms(); ax_source_interrupt(&src);
    pthread_join(thread, NULL);
    assert(waiter.rc < 0 && ax_now_ms() - start < 100);
    close(src.wake_fd);
#ifdef ONEKVM_VIDEO_PACKET_V1_BASE_SIZE
    /* Older cores provide only the base packet: never write the new tail. */
    struct onekvm_video_packet_v1 packet = {.struct_size = ONEKVM_VIDEO_PACKET_V1_BASE_SIZE};
    packet.duration_ns = 0xaabbccdd11223344ull;
    ax_packet_duration(&enc, &src, &packet);
    assert(packet.duration_ns == 0xaabbccdd11223344ull);
    packet.struct_size = sizeof(packet); enc.fps = 30; src.fps = 59;
    ax_packet_duration(&enc, &src, &packet); assert(packet.duration_ns == 1000000000ull / 30);
    enc.fps = 60; ax_packet_duration(&enc, &src, &packet);
    assert(packet.duration_ns == 1000000000ull / 60);
    enc.placeholder = 1; ax_packet_duration(&enc, &src, &packet);
    assert(packet.duration_ns == 200000000);
    enc.fps = 1; ax_packet_duration(&enc, &src, &packet);
    assert(packet.duration_ns == 1000000000);
#endif
    puts("pacing/capture: 1-60 FPS, stalled deadlines, latest VIN, borrowed slots, bounded drain, interrupt, old ABI PASS");
    return 0;
}
