/* SPDX-License-Identifier: MIT */
#define _GNU_SOURCE
#include <assert.h>
#include <stdarg.h>
#include "../src/ax630c_video.c"

static struct ax_source *current;
static unsigned pins, closes, queued;

void __wrap_onekvm_v4l2_transform_destroy(struct onekvm_v4l2_transform *transform)
{
    if (!transform) return;
    /* The preview must have finished before dropping its imports. */
    assert(current->display_job_index == -1);
    assert(pins > 0);
    pins--;
}

static unsigned released_jpeg_imports;

int __wrap_ioctl(int fd, unsigned long request, ...)
{
    if (fd == 456) {
        assert(pins == 0 && request == HANTRO_IOCH_RELEASE_DMABUF);
        released_jpeg_imports++;
        return 0;
    }
    assert(fd == 123 && pins == 0);
    assert(request == VIDIOC_STREAMOFF || request == VIDIOC_REQBUFS ||
           request == VIDIOC_QBUF);
    if (request == VIDIOC_QBUF)
        queued++;
    return 0;
}

int __wrap_close(int fd)
{
    assert(fd == 123 && pins == 0);
    closes++;
    return 0;
}

static void test_shared_capture(struct ax_source *src)
{
    struct ax_encoder video = { .venc_fd = -1, .codec = ONEKVM_VIDEO_CODEC_H265 };
    struct ax_encoder jpeg = { .venc_fd = -1, .codec = ONEKVM_VIDEO_CODEC_MJPEG };
    unsigned previous_closes = closes;

    for (unsigned round = 0; round < 4; round++) {
        src->video_encoder = &video;
        src->jpeg_encoder = &jpeg;
        video.bound = jpeg.bound = src;
        src->cap_fd = 123;
        src->streaming = 1;
        src->nbufs = AX_MAX_BUFS;
        assert(!ax_video_producing(src, ax_now_ms()));
        src->held = 1;
        src->held_index = 0;
        ax_offer_jpeg_frame(src);
        ax_requeue(src);
        assert(src->jpeg_index == 0);
        src->video_frame_ms = 0;
        assert(ax_video_producing(src, ax_now_ms()));
        src->held = 1;
        src->held_index = 1;
        queued = 0;
        ax_offer_jpeg_frame(src);
        ax_requeue(src);
        assert(queued == 1 && src->jpeg_index == 1);
        ax_source_interrupt(src);
        pthread_mutex_lock(&src->lock);
        assert(ax_copy_secondary_jpeg(&jpeg, src, NULL, 0) < 0);
        pthread_mutex_unlock(&src->lock);
        atomic_store(&src->interrupted, 0);

        struct ax_encoder *first = round % 2 ? &jpeg : &video;
        struct ax_encoder *last = round % 2 ? &video : &jpeg;
        assert(ax_encoder_unbind_source(first, NULL, 0) == 0);
        assert(src->streaming && src->cap_fd == 123 && queued == 2);
        assert(ax_encoder_unbind_source(first, NULL, 0) == 0);
        assert(ax_encoder_unbind_source(last, NULL, 0) == 0);
        assert(!src->streaming && src->cap_fd == -1);
        assert(!ax_video_producing(src, ax_now_ms()));
    }
    assert(closes == previous_closes + 4);
}

static void *finish_venc_job(void *opaque)
{
    struct ax_source *src = opaque;

    pthread_mutex_lock(&src->lock);
    assert(src->held && src->cap_fd == 123);
    src->video_reads_vin = 0;
    ax_requeue(src);
    pthread_cond_broadcast(&src->jpeg_cv);
    pthread_mutex_unlock(&src->lock);
    return NULL;
}

static void test_capture_waits_for_venc(struct ax_source *src)
{
    const uint8_t *data = NULL;
    uint32_t stride = 0;
    unsigned previous_closes = closes;
    pthread_t encoder;

    pthread_mutex_lock(&src->lock);
    src->cap_fd = 123;
    src->streaming = 1;
    src->held = 1;
    src->held_index = 0;
    src->video_reads_vin = 1;
    assert(ax_grab_frame_budget(src, &data, &stride, NULL, 0, 1) == 1);
    assert(pthread_create(&encoder, NULL, finish_venc_job, src) == 0);
    assert(ax_capture_stop(src) == 0);
    assert(!src->video_reads_vin && !src->held && closes == previous_closes + 1);
    pthread_mutex_unlock(&src->lock);
    assert(pthread_join(encoder, NULL) == 0);
}

static void *finish_jenc_job(void *opaque)
{
    struct ax_source *src = opaque;

    pthread_mutex_lock(&src->lock);
    assert(src->jpeg_encoder->scale_phys && released_jpeg_imports == 0);
    src->jpeg_reads_scale = 0;
    pthread_cond_broadcast(&src->jpeg_cv);
    pthread_mutex_unlock(&src->lock);
    return NULL;
}

static void test_capture_releases_jpeg_scale(struct ax_source *src)
{
    struct ax_encoder jpeg = {
        .venc_fd = 456, .codec = ONEKVM_VIDEO_CODEC_MJPEG,
        .scale_phys = 0x40000000, .jpeg_input_stride = 3840,
    };
    pthread_t encoder;

    pthread_mutex_lock(&src->lock);
    src->jpeg_encoder = &jpeg;
    src->jpeg_reads_scale = 1;
    jpeg.scale_hw.transform = (struct onekvm_v4l2_transform *)(uintptr_t)3;
    pins = 1;
    assert(pthread_create(&encoder, NULL, finish_jenc_job, src) == 0);
    assert(ax_capture_stop(src) == 0);
    assert(!pins && !jpeg.scale_phys && !jpeg.jpeg_input_stride);
    assert(released_jpeg_imports == 1);
    src->jpeg_encoder = NULL;
    pthread_mutex_unlock(&src->lock);
    assert(pthread_join(encoder, NULL) == 0);
}

static void test_encoder_output_limit(void)
{
    struct ax_encoder enc = { .codec = ONEKVM_VIDEO_CODEC_MJPEG };
    uint32_t width, height;

    ax_encoder_output_size(&enc, 0, 3840, 2160, &width, &height);
    assert(width == 1920 && height == 1080);
    ax_encoder_output_size(&enc, 13660768, 3840, 2160, &width, &height);
    assert(width == 1366 && height == 768);
    enc.codec = ONEKVM_VIDEO_CODEC_H265;
    ax_encoder_output_size(&enc, 0, 3840, 2160, &width, &height);
    assert(width == 3840 && height == 2160);
}

int main(void)
{
    struct ax_source src;
    ax_source_init(&src);
    current = &src;
    /* Both preview and full-resolution snapshots can retain an entire old
     * VIN pool. Model their references after the conversion has completed. */
    for (int failed_open = 0; failed_open <= 1; failed_open++) {
        src.display_hw.transform = (struct onekvm_v4l2_transform *)(uintptr_t)1;
        src.snapshot_hw.transform = (struct onekvm_v4l2_transform *)(uintptr_t)2;
        pins = 2;
        src.display_job_index = 0;
        src.display_job_complete = 1;
        src.cap_fd = failed_open ? -1 : 123;
        src.streaming = !failed_open;
        src.nbufs = failed_open ? 0 : AX_MAX_BUFS;
        ax_capture_stop(&src);
        assert(pins == 0 && !src.display_hw.transform && !src.snapshot_hw.transform);
        assert(src.cap_fd == -1 && !src.streaming && src.nbufs == 0);
        ax_capture_stop(&src);  /* Repeated teardown must be harmless. */
    }
    assert(closes == 1);

    /* The encoder's TDP scaler also caches imports of the whole ring and is
     * used outside src->lock: the encoder thread drops it before VIN frees
     * the old pool for a same-size restart or a new mode. */
    struct ax_encoder enc = { .venc_fd = -1 };
    enc.scale_hw.transform = (struct onekvm_v4l2_transform *)(uintptr_t)3;
    pins = 1;
    src.cap_fd = 123;
    src.streaming = 1;
    src.nbufs = AX_MAX_BUFS;
    snprintf(src.device, sizeof(src.device), "/nonexistent/onekvm-vin");
    assert(ax_encoder_capture_start(&enc, &src, 2560, 1440, NULL, 0) != 0);
    assert(pins == 0 && !enc.scale_hw.transform && src.cap_fd == -1);
    assert(closes == 2);
    test_shared_capture(&src);
    test_capture_waits_for_venc(&src);
    test_capture_releases_jpeg_scale(&src);
    test_encoder_output_limit();
    puts("capture teardown: drain previews, release all DMA-BUF borrowers (preview, snapshot, encoder scaler) before VIN, failed-open cleanup PASS");
    return 0;
}
