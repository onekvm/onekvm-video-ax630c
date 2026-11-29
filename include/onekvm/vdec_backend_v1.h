#ifndef ONEKVM_VDEC_BACKEND_V1_H
#define ONEKVM_VDEC_BACKEND_V1_H

#include <onekvm/video_backend_v1.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Optional, independent entry point in a platform video backend DSO.
 * Missing this symbol does not disable capture or VENC. All structures are
 * append-only; both parties check struct_size before accessing fields. */
#define ONEKVM_VDEC_BACKEND_ABI_V1 1u
#define ONEKVM_VDEC_BACKEND_QUERY_SYMBOL "onekvm_vdec_backend_query"
#define ONEKVM_VDEC_FEATURE_HARDWARE (1ull << 0)
#define ONEKVM_VDEC_FEATURE_DMA_BUF  (1ull << 1)
#define ONEKVM_VDEC_PIXEL_MASK(format) (1ull << (format))

enum onekvm_vdec_result_v1 {
    ONEKVM_VDEC_OK = 0,
    ONEKVM_VDEC_AGAIN = 1, /* submit: NOT consumed; receive: no frame yet */
    ONEKVM_VDEC_EOF = 2,   /* receive only: EOS fully drained */
    ONEKVM_VDEC_INVALID = -1,
    ONEKVM_VDEC_UNSUPPORTED = -2,
    ONEKVM_VDEC_BUSY = -3,
    ONEKVM_VDEC_NO_MEMORY = -4,
    ONEKVM_VDEC_INTERNAL = -6,
    ONEKVM_VDEC_TIMEOUT = -8,
    ONEKVM_VDEC_HARDWARE_ERROR = -9,
};

#define ONEKVM_VDEC_PACKET_EOS      (1u << 0)
#define ONEKVM_VDEC_PACKET_KEYFRAME (1u << 1)

struct onekvm_vdec_caps_v1 {
    uint32_t struct_size;
    uint32_t flags; /* reserved, zero */
    uint64_t codec_mask; /* explicit VIDEO_CODEC values; no AUTO */
    uint64_t pixel_format_mask;
    uint32_t max_width;
    uint32_t max_height;
    uint32_t max_sessions;
    uint32_t max_inflight_frames;
    uint32_t max_packet_bytes;
    uint32_t reserved;
};

struct onekvm_vdec_config_v1 {
    uint32_t struct_size;
    uint32_t codec;
    uint32_t width;  /* maximum coded dimensions for this session */
    uint32_t height;
    uint32_t pixel_format; /* requested output, not compressed input */
    uint32_t flags; /* reserved, zero */
};

/* H.264/H.265: complete Annex-B access units, parameter sets included before
 * dependent pictures. JPEG: complete images. submit copies/consumes all input
 * before returning OK; it never retains the caller's pointer. EOS is a
 * separate empty packet. pts_ns/tag belong to the decoded picture and must
 * survive B-frame reordering. tag is an opaque caller identifier. */
struct onekvm_vdec_packet_v1 {
    uint32_t struct_size;
    uint32_t flags;
    const uint8_t *data;
    uint64_t size;
    uint64_t pts_ns;
    uint64_t tag;
};

struct onekvm_vdec_plane_v1 {
    const uint8_t *data; /* read-only, CPU-coherent; NULL for DMA-BUF-only */
    uint64_t size; /* bytes accessible from data / dma_buf_offset */
    uint32_t stride; /* bytes per row */
    int32_t dma_buf_fd; /* borrowed, -1 if absent; never close this fd */
    uint64_t dma_buf_offset;
};

/* A successful receive always returns a nonzero release token. The backend
 * pins every plane/FD until exactly one frame_release, even across subsequent
 * submit/receive calls. No CPU copy is required at the ABI boundary.
 * width/height are visible dimensions after codec cropping. v1 pixel formats
 * are 8-bit YUV420P/NV12/NV21 or packed little-endian RGB565. bit_depth is the
 * decoded source precision (8), color_range uses video_backend_v1 values. */
struct onekvm_vdec_frame_v1 {
    uint32_t struct_size;
    uint32_t flags; /* reserved, zero */
    uint32_t width;
    uint32_t height;
    uint32_t pixel_format;
    uint32_t plane_count;
    uint32_t bit_depth;
    uint32_t color_range;
    uint64_t pts_ns;
    uint64_t tag;
    uint64_t token;
    struct onekvm_vdec_plane_v1 planes[3];
};

struct onekvm_vdec_backend_v1 {
    uint32_t struct_size;
    uint32_t abi_version;
    const char *driver_id; /* must match the selected platform descriptor */
    const char *backend_name;
    uint64_t features;

    /* Static/cached capabilities only: no decoder allocation, MMIO or wake. */
    int32_t (*capabilities)(struct onekvm_vdec_caps_v1 *caps,
                            char *error, uint32_t error_capacity);
    int32_t (*create)(const struct onekvm_vdec_config_v1 *config,
                      void **decoder, char *error, uint32_t error_capacity);
    int32_t (*submit)(void *decoder, const struct onekvm_vdec_packet_v1 *packet,
                      uint32_t timeout_ms, char *error, uint32_t error_capacity);
    int32_t (*receive)(void *decoder, struct onekvm_vdec_frame_v1 *frame,
                       uint32_t timeout_ms, char *error, uint32_t error_capacity);
    void (*frame_release)(void *decoder, uint64_t token);
    /* Discard queued input/output and reference pictures for seek/loop.
     * reset/destroy require all received frames to have been released. */
    int32_t (*reset)(void *decoder, char *error, uint32_t error_capacity);
    void (*destroy)(void *decoder);
};

/* Session operations are serialized by the caller, except immutable frame
 * reads. Separate sessions may run concurrently; backend arbitrates hardware.
 * timeout_ms=0 never waits. All waits are bounded by the supplied deadline.
 * Errors never select a software decoder or reset unrelated VIN/VENC blocks.
 * The DSO/table stays loaded through the final frame release and destroy. */
typedef int32_t (*onekvm_vdec_backend_query_fn)(uint32_t requested_abi,
                                               const void **backend_api);
ONEKVM_VIDEO_EXPORT int32_t onekvm_vdec_backend_query(uint32_t requested_abi,
                                                     const void **backend_api);

#ifdef __cplusplus
}
#endif
#endif
