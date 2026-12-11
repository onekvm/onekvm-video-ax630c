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
static unsigned jpeg_dma_attempts, jpeg_rgb_attempts;
static struct ax_encoder *active_jenc;
static unsigned jenc_jobs;
static bool jenc_overflow;

int __wrap_ax_tdp_jpeg_yuyv_acquire(struct ax_tdp *tdp,
    struct onekvm_v4l2_transform_frame *frame, uint32_t width, uint32_t height,
    int fd, uint32_t stride, uint32_t input_width, uint32_t input_height,
    int full_range, int *recreated)
{
    assert(fd == 789);
    *recreated = 0;
    jpeg_dma_attempts++;
    return -ENOTSUP;
}

int __wrap_ax_tdp_jpeg_rgb_acquire(struct ax_tdp *tdp,
    struct onekvm_v4l2_transform_frame *frame, uint32_t width, uint32_t height,
    int fd, uint32_t stride, uint32_t input_width, uint32_t input_height,
    int full_range)
{
    assert(fd == 789);
    jpeg_rgb_attempts++;
    return -EIO;
}

int __wrap_ioctl(int fd, unsigned long request, ...)
{
    if (fd == 567) {
        struct ax_encoder *enc = active_jenc;

        switch (request) {
        case HANTRO_IOCH_SYNC_FRAMEBUF:
        case HANTRO_IOCH_RESERVE_CMDBUF:
        case HANTRO_IOCH_RELEASE_CMDBUF:
            return 0;
        case HANTRO_IOCH_LINK_RUN_CMDBUF:
            assert(enc->cmd[16] == enc->scale_phys);
            jenc_jobs++;
            return 0;
        case HANTRO_IOCH_WAIT_CMDBUF: {
            uint32_t *regs = (void *)(enc->status + STATUS_SLOT_REG_OFF(0, 0));
            uint8_t *scan = enc->fb_map + enc->geom.off_out + enc->jpeg_header.size;

            if (jenc_overflow) {
                jenc_overflow = false;
                regs[1] = AX_JENC_IRQ_BUFFER_FULL;
                return 0;
            }
            regs[1] = AX_JENC_IRQ_FRAME_READY;
            regs[9] = 3;
            scan[0] = 0;
            scan[1] = 0xff;
            scan[2] = 0xd9;
            return 0;
        }
        default:
            assert(!"unexpected JENC ioctl");
            return -1;
        }
    }
    if (fd == 456) {
        assert(pins == 0 && request == HANTRO_IOCH_RELEASE_DMABUF);
        released_jpeg_imports++;
        return 0;
    }
    assert(fd == 123 && pins == 0);
    if (request == VIDIOC_EXPBUF) {
        va_list ap;
        va_start(ap, request);
        va_arg(ap, struct v4l2_exportbuffer *)->fd = 789;
        va_end(ap);
        return 0;
    }
    assert(request == VIDIOC_STREAMOFF || request == VIDIOC_REQBUFS ||
           request == VIDIOC_QBUF);
    if (request == VIDIOC_QBUF)
        queued++;
    return 0;
}

int __wrap_close(int fd)
{
    if (fd == 789)
        return 0;
    assert(fd == 123 && pins == 0);
    closes++;
    return 0;
}

static void test_jpeg_dma_retry_backoff(struct ax_source *src)
{
    struct ax_encoder jpeg = { .venc_fd = -1 };
    src->cap_fd = 123;
    ax_tdp_init(&jpeg.scale_hw);
    assert(ax_jenc_copy_capture(&jpeg, src, 0, 64) == -EIO);
    assert(jpeg_dma_attempts == 1 && jpeg_rgb_attempts == 1);
    assert(jpeg.scale_retry_delay_ms == 250);

    /* Keep the fixture independent of scheduler delays. */
    jpeg.scale_retry_at_ms = ax_now_ms() + 10000;
    assert(ax_jenc_copy_capture(&jpeg, src, 0, 64) == -EIO);
    assert(jpeg_dma_attempts == 1 && jpeg_rgb_attempts == 2);

    jpeg.scale_retry_at_ms = 0;
    assert(ax_jenc_copy_capture(&jpeg, src, 0, 64) == -EIO);
    assert(jpeg_dma_attempts == 2 && jpeg_rgb_attempts == 3);
    assert(jpeg.scale_retry_delay_ms == 500);
    src->cap_fd = -1;
}

static void test_jenc_retries_overflow_on_same_input(void)
{
    uint32_t cmd[AX_JENC_WORDS];
    uint32_t status[(STATUS_SLOT_REG_OFF(0, 0) / sizeof(uint32_t)) + 512];
    struct ax_encoder jpeg = {
        .venc_fd = 567, .codec = ONEKVM_VIDEO_CODEC_MJPEG,
        .cmd = cmd, .status = (uint8_t *)status,
        .scale_phys = 0x40000000, .jpeg_input_stride = 64,
        .geom = { .w = 32, .h = 32, .off_out = 2048 },
        .fb = { .bus_addr = 0x50000000 }, .rate = { .quality = 1 },
        .jpeg_quality_limit = 100,
    };
    bool wait_failed = false;

    jpeg.geom.span = jpeg.geom.off_out + ax_jenc_output_capacity(32, 32);
    jpeg.fb.size = jpeg.geom.span;
    jpeg.fb_map = calloc(1, jpeg.fb.size);
    assert(jpeg.fb_map);
    active_jenc = &jpeg;
    jenc_overflow = true;
    assert(ax_jenc_encode(&jpeg, &wait_failed) == 0);
    assert(!wait_failed && jenc_jobs == 2 && jpeg.jpeg_header.quality == 95);
    assert(jpeg.packet_len == jpeg.jpeg_header.size + 3);
    assert(ax_jenc_encode(&jpeg, &wait_failed) == 0);
    assert(jenc_jobs == 3 && jpeg.jpeg_header.quality == 95);
    jpeg.jpeg_quality_frames = 119;
    assert(ax_jenc_encode(&jpeg, &wait_failed) == 0 && jpeg.jpeg_header.quality == 95);
    assert(ax_jenc_encode(&jpeg, &wait_failed) == 0 && jpeg.jpeg_header.quality == 96);
    free(jpeg.fb_map);
    active_jenc = NULL;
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
    test_jpeg_dma_retry_backoff(&src);
    test_jenc_retries_overflow_on_same_input();
    test_encoder_output_limit();
    puts("capture teardown: drain previews, release all DMA-BUF borrowers (preview, snapshot, encoder scaler) before VIN, failed-open cleanup PASS");
    return 0;
}
