/*
 * Copyright (C) 2024 acroreiser
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#include <hardware/hardware.h>
#include <hardware/camera3.h>
#include <hardware/camera.h>
#include <CameraParameters.h>
#include <CameraMetadata.h>
#include <cutils/ashmem.h>
#include <cutils/properties.h>
#include <ui/Fence.h>
#include <ui/GraphicBufferMapper.h>
#include <utils/Mutex.h>
#include <linux/errno.h>
#include <atomic>

#ifndef NELEM
#define NELEM(x) ((int)(sizeof(x) / sizeof((x)[0])))
#endif

/* Vendor-private gralloc usage flag requesting an NV12 buffer for the
 * video encoder; paired with the 0x102 pixel format below. */
#define GRALLOC_USAGE_VIDEO_ENCODER 0x00010000
/* HAL_PIXEL_FORMAT_NV12 equivalent used by the Samsung gralloc/camera
 * pipeline (no upstream name exists for it). */
#define HAL_PIXEL_FORMAT_EXYNOS_NV12M 0x105

#define MAX_SIZES_CNT 40
#define NSEC_PER_33MSEC 33000000LL

/* Upper bounds for the HAL1 handshake waits.  Without them a single
 * missed HAL1 callback hangs the camera service thread forever. */
#define PREVIEW_FRAME_TIMEOUT_MS 3000
#define JPEG_CAPTURE_TIMEOUT_MS  10000

using ::android::hardware::camera::common::helper::CameraParameters;
using ::android::hardware::camera::common::helper::CameraMetadata;
using ::android::hardware::camera::common::helper::Size;
using namespace android;

static Mutex hal3on1_lock;

static camera_module_t *hal1_module = 0;

typedef struct {
    camera3_device_t base;
    camera_device_t *hal1_device;
    const camera3_callback_ops_t *callback_ops;
    int camera_id;
    /* focus_state, buffer_size and jpeg_size are written from the HAL1
     * callback thread and read from the capture request thread.
     * Atomics (with acquire/release semantics) rather than volatile,
     * which is not a synchronization primitive on ARM. */
    std::atomic<uint8_t> focus_state;

    std::atomic<int> buffer_size;
    std::atomic<int> jpeg_size;
    uint8_t* buffer;
    uint8_t* jpeg;

    /* Set to 1 in hal1_data_callback() when a preview frame has been
     * copied into adapter->buffer; polled (and cleared before consuming)
     * in process_capture_request(). */
    std::atomic<int> preview_frame_ready;

    /* Set once a HAL1 preview frame has been copied into buffer.  Unlike
     * preview_frame_ready this stays set, so a still-capture request can
     * use the last viewfinder frame after take_picture() stopped preview. */
    std::atomic<bool> preview_frame_valid;

    /* Protected by hal1_buffer_lock: written in configure_streams(),
     * read in process_capture_request() and hal1_data_callback(). */
    int stream_width;
    int stream_height;

    /* Allocated capacities of buffer/jpeg.  Written from the
     * configure path only, read from the HAL1 callback thread to
     * bounds-check incoming frames. */
    int buffer_capacity;
    int jpeg_capacity;

    /* Set by camera3_flush(); cleared by camera3_configure_streams().
     * Lets process_capture_request() fail fast instead of stalling on
     * the HAL1 handshake timeouts after a flush. */
    std::atomic<bool> flushed;
} adapter_camera3_device_t;

/* Serializes HAL1 callback-thread access to adapter->buffer/jpeg against
 * configure_streams()/close() freeing or reallocating them. */
static Mutex hal1_buffer_lock;

/* Per-device registry so HAL1 callbacks can find their adapter from the
 * `user` pointer (the HAL1 device) instead of a global singleton.
 * All gts2 variants have exactly 2 cameras (front/back), no torch. */
static adapter_camera3_device_t *camera_adapters[2] = { NULL, NULL };

static int cam_index(int camera_id)
{
    if (camera_id >= 0 && camera_id < NELEM(camera_adapters))
        return camera_id;
    ALOGW("HAL3on1: invalid camera_id %d, clamping to 0", camera_id);
    return 0;
}

static adapter_camera3_device_t *adapter_for_hal1(const void *user)
{
    for (int i = 0; i < NELEM(camera_adapters); ++i)
        if (camera_adapters[i] && camera_adapters[i]->hal1_device == user)
            return camera_adapters[i];
    return NULL;
}

#define HAL1_CALL(hal1_device, func, ...) ({ \
    hal1_device->ops->func(hal1_device, ##__VA_ARGS__); \
})

typedef struct {
    bool use_memfd;
    bool use_limited_level;
    bool use_sysfs_torch;
    bool use_manual_exposure;
} adapter_config_t;

struct CameraMemory {
    void* data;
    camera_memory_t mem;
    int fd;
    bool owns_fd;
};

typedef struct {
    camera_module_callbacks_t hal1_callbacks;
    const camera_module_callbacks_t *hal3_callbacks;
} adapter_camera_module_callbacks_t;

static adapter_camera_module_callbacks_t adapter_callbacks;

adapter_config_t properties = {
    .use_memfd = false,
    .use_limited_level = false,
    .use_sysfs_torch = false,
    .use_manual_exposure = false,
};

// Put your sysfs path here or use HAL1 torch mode
#define SYSFS_FLASH_PATH_BRIGHTNESS "/sys/class/leds/torch-light0/brightness"

static CameraMetadata static_metadata[2];
static CameraParameters default_parameters[2];
static bool static_parameters_initialized[2] = { false, false };
static int current_camera_id = -1;

static int device_api_version = CAMERA_DEVICE_API_VERSION_3_3;

static camera_device_t *torch_hal1_device;
static bool torch_in_use = false;
static CameraParameters torch_params;

/*
 * exynos5433 gralloc private_handle_t layout (the beginning is identical to
 * native_handle_t).  We only need width/height here for BLOB buffers, so keep
 * a local prefix instead of pulling in gralloc_priv.h (which needs kernel ion
 * headers that are not available to vendor modules in all builds).
 */
#define EXYNOS_GRALLOC_MAGIC 0x3141592

typedef struct {
    int version;
    int numFds;
    int numInts;
    int fd;
    int fd1;
    int fd2;
    int magic;
    int flags;
    int size;
    int size1;
    int size2;
    int offset;
    int format;
    int unknown2;
    int internal_format;
    int format_top_bit;
    int frameworkFormat;
    int width;
    int height;
    int stride;
    int vstride;
} exynos_gralloc_handle_prefix_t;

static int get_gralloc_buffer_width(buffer_handle_t handle)
{
    const exynos_gralloc_handle_prefix_t *h =
            (const exynos_gralloc_handle_prefix_t *)handle;

    if (h == NULL || h->magic != EXYNOS_GRALLOC_MAGIC)
        return -1;

    return h->width;
}

static int get_legacy_module()
{
    int ret = 0;

    if (hal1_module)
        return NO_ERROR;

    // => /vendor/lib/hw/camera.legacy.universal5433.so
    ret = hw_get_module_by_class("camera", "legacy",
                                 (const hw_module_t**)&hal1_module);
    if (ret)
        ALOGE("failed to open legacy HAL1 camera module");

    return ret;
}

camera_device_t* get_hal1_device(const struct camera3_device *device)
{
    adapter_camera3_device_t *adapter_dev = (adapter_camera3_device_t *)device;

    return adapter_dev->hal1_device;
}

void hal1_data_callback(int32_t msg_type,
                        const camera_memory_t *data, unsigned int index,
                        camera_frame_metadata_t *metadata, void *user)
{
    Mutex::Autolock lock(hal1_buffer_lock);
    adapter_camera3_device_t *adapter = adapter_for_hal1(user);

    if (!data || !adapter) {
        ALOGE("Error: Invalid preview callback data or adapter\n");
        return;
    }
    switch (msg_type) {
    case CAMERA_MSG_PREVIEW_FRAME:
        if (!adapter->buffer) {
            ALOGE("Error: preview buffer not allocated\n");
            return;
        }
        if ((size_t)adapter->buffer_capacity < data->size) {
            /* The HAL1 preview size must not exceed what
             * configure_streams() allocated; drop instead of
             * overflowing the heap. */
            ALOGE("Error: preview frame (%zu bytes) exceeds buffer capacity (%d), dropping\n",
                  data->size, adapter->buffer_capacity);
            return;
        }
        memcpy(adapter->buffer, data->data, data->size);
        adapter->buffer_size = data->size;
        /* Release-store so the request thread's acquire load in
         * wait_for() observes the memcpy above. */
        adapter->preview_frame_ready.store(1, std::memory_order_release);
        adapter->preview_frame_valid.store(true, std::memory_order_release);

        break;

    case CAMERA_MSG_COMPRESSED_IMAGE:
        if (!adapter->jpeg) {
            ALOGE("Error: JPEG buffer not allocated\n");
            return;
        }
        if ((size_t)adapter->jpeg_capacity < data->size) {
            /* A noisy frame can produce a JPEG larger than the
             * 2 bytes/pixel estimate; grow the buffer to fit. */
            uint8_t *new_jpeg = (uint8_t *)realloc(adapter->jpeg, data->size);
            if (!new_jpeg) {
                ALOGE("Error: failed to grow JPEG buffer to %zu bytes, dropping\n",
                      data->size);
                return;
            }
            adapter->jpeg = new_jpeg;
            adapter->jpeg_capacity = data->size;
        }
        memcpy(adapter->jpeg, data->data, data->size);
        adapter->jpeg_size.store(data->size, std::memory_order_release);

        /* Do not spin here waiting for the request thread to consume the
         * JPEG: that would stall this (shared) HAL1 callback thread and
         * with it every preview frame.  If the request thread times out
         * or is torn down, it resets jpeg_size itself. */
        break;
    }
}

void process_camera_frame(void* buffer, size_t size, nsecs_t timestamp)
{
    ALOGV("Processing frame of size: %zu at timestamp: %lld\n", size, (long long)timestamp);
}

void hal1_data_timestamp_callback(nsecs_t timestamp, int32_t msg_type,
                                  const camera_memory_t* data, unsigned index, void* user)
{
    if (msg_type == CAMERA_MSG_VIDEO_FRAME) {
        ALOGV("Received video frame with timestamp: %lld ns, buffer index: %u\n",
              (long long)timestamp, index);

        if (data && data->data)
            process_camera_frame(data->data, data->size, timestamp);
        else
            ALOGE("Error: Data buffer is null!\n");

    } else
        ALOGE("Unexpected message type: %d\n", msg_type);
}

void release_memory(camera_memory_t* memory)
{
    if (memory) {
        CameraMemory* cameraMem = static_cast<CameraMemory*>(memory->handle);
        if (cameraMem) {
            if (cameraMem->data && cameraMem->data != MAP_FAILED) {
                munmap(cameraMem->data, cameraMem->mem.size);
            }
            /* Only close fds we allocated ourselves; a fd passed in by
             * HAL1 is still owned by the caller. */
            if (cameraMem->owns_fd && cameraMem->fd >= 0)
                close(cameraMem->fd);
            free(cameraMem);
        }
    }
}

camera_memory_t* get_memory(int fd, size_t buf_size, uint_t num_bufs, void* user)
{
    CameraMemory* cameraMem =
        static_cast<CameraMemory*>(malloc(sizeof(CameraMemory)));

    if (!cameraMem) {
        ALOGE("Error: Failed to allocate CameraMemory structure.");
        return nullptr;
    }

    size_t total_size;
    if (__builtin_mul_overflow(buf_size, (size_t)num_bufs, &total_size)) {
        ALOGE("Error: buffer size overflow %zu * %u", buf_size, num_bufs);
        free(cameraMem);
        return nullptr;
    }
    bool owns_fd = false;

    if (fd < 0) {
        if (properties.use_memfd)
            fd = memfd_create("CameraHeap", 0);
        else
            fd = ashmem_create_region("CameraHeap", total_size);

        if (fd < 0) {
            ALOGE("Error: Failed to create shared memory region.");
            free(cameraMem);
            return nullptr;
        }
        ftruncate(fd, total_size);
        owns_fd = true;
    }

    cameraMem->fd = fd;
    cameraMem->owns_fd = owns_fd;
    cameraMem->data = mmap(nullptr, total_size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);

    if (cameraMem->data == MAP_FAILED) {
        /* The old fallback created an unftruncate'd (0-size) memfd and
         * still returned a camera_memory_t with data == MAP_FAILED,
         * which HAL1 would memcpy into.  Fail cleanly instead. */
        ALOGE("Error: Failed to mmap %zu bytes (fd %d): %s",
              total_size, fd, strerror(errno));
        if (owns_fd)
            close(fd);
        free(cameraMem);
        return nullptr;
    }

    cameraMem->mem.data = cameraMem->data;
    cameraMem->mem.size = total_size;
    cameraMem->mem.handle = cameraMem;
    cameraMem->mem.release = release_memory;

    return &cameraMem->mem;
}

void hal1_notify_callback(int32_t msg_type, int32_t ext1, int32_t ext2, void* user)
{
    /* Take the same lock close() holds while clearing the registry and
     * freeing the adapter, so a late notify can't touch freed memory. */
    Mutex::Autolock lock(hal1_buffer_lock);
    adapter_camera3_device_t *adapter = adapter_for_hal1(user);

    if (!adapter) {
        ALOGE("Notify callback after device close (msg %d), ignoring\n", msg_type);
        return;
    }

    switch (msg_type) {
    case CAMERA_MSG_ERROR:
        switch (ext1) {
        case CAMERA_ERROR_UNKNOWN:
            ALOGE("Camera Error: Unknown error occurred.\n");
            break;
        case CAMERA_ERROR_SERVER_DIED:
            ALOGE("Camera Error: Media server died.\n");
            break;
        default:
            ALOGE("Camera Error: Error code %d\n", ext1);
            break;
        }
        break;

    case CAMERA_MSG_FOCUS:
        if (ext1 == true)
            adapter->focus_state = ANDROID_CONTROL_AF_STATE_FOCUSED_LOCKED;
        else
            adapter->focus_state = ANDROID_CONTROL_AF_STATE_NOT_FOCUSED_LOCKED;
        break;

    case CAMERA_MSG_SHUTTER:
        ALOGV("Camera Shutter: Shutter fired.\n");
        break;

    case CAMERA_MSG_FOCUS_MOVE:
        if (ext1 == true)
            adapter->focus_state = ANDROID_CONTROL_AF_STATE_ACTIVE_SCAN;
        else
            adapter->focus_state = ANDROID_CONTROL_AF_STATE_PASSIVE_SCAN;
        break;

    case CAMERA_MSG_ZOOM:
        ALOGE("Camera Zoom: Zoom level changed to %d.\n", ext1);
        break;
    default:
        ALOGE("Camera Notify: Unknown message type %d with ext1: %d, ext2: %d\n", msg_type, ext1, ext2);
        break;
    }
}

/*
 * Camera3
 */

static int camera3_close(hw_device_t *device)
{
    adapter_camera3_device_t *adapter_dev = (adapter_camera3_device_t *)device;

    if (adapter_dev->hal1_device) {
        /* Quiesce HAL1 before tearing anything down. */
        HAL1_CALL(adapter_dev->hal1_device, cancel_picture);
        HAL1_CALL(adapter_dev->hal1_device, stop_preview);
    }

    /* Remove from the registry first so late HAL1 callbacks bail out,
     * then take the same lock the callbacks use before freeing the
     * buffers they may still be copying into. */
    {
        Mutex::Autolock lock(hal1_buffer_lock);
        for (int i = 0; i < NELEM(camera_adapters); ++i)
            if (camera_adapters[i] == adapter_dev)
                camera_adapters[i] = NULL;

        free(adapter_dev->buffer);
        adapter_dev->buffer = NULL;
        adapter_dev->buffer_size = 0;
        adapter_dev->buffer_capacity = 0;
        free(adapter_dev->jpeg);
        adapter_dev->jpeg = NULL;
        adapter_dev->jpeg_size = 0;
        adapter_dev->jpeg_capacity = 0;
    }

    if (adapter_dev->hal1_device) {
        adapter_dev->hal1_device->common.close((hw_device_t *)adapter_dev->hal1_device);
    }

    int closed_id = adapter_dev->camera_id;
    free(adapter_dev);
    // Keep current_camera_id consistent when multiple cameras are open
    if (current_camera_id == closed_id) {
        current_camera_id = -1;
        for (int i = 0; i < NELEM(camera_adapters); ++i) {
            if (camera_adapters[i]) {
                current_camera_id = camera_adapters[i]->camera_id;
                break;
            }
        }
    }

    return NO_ERROR;
}

/*
 * Camera3 device ops
 */

static int camera3_initialize(const struct camera3_device *dev,
                              const camera3_callback_ops_t *callback_ops)
{
    adapter_camera3_device_t *adapter_dev = (adapter_camera3_device_t *)dev;

    if (!adapter_dev || !callback_ops)
        return -EINVAL;

    adapter_dev->callback_ops = callback_ops;

    return NO_ERROR;
}

/* Parameter diffs are kept per camera so back/front sessions do not
 * poison each other's prev/current state. */
static CameraParameters current_params[2];
static CameraParameters previous_params[2];

/* Return true if @value is present in a comma-separated HAL1 parameter
 * list such as "auto,continuous-picture,fixed". */
static bool hal1_list_contains(const char *list, const char *value)
{
    if (!list || !value || !*value)
        return false;

    const size_t value_len = strlen(value);
    const char *entry = list;

    while (*entry) {
        const char *comma = strchr(entry, ',');
        const size_t entry_len = comma ? (size_t)(comma - entry) : strlen(entry);

        if (entry_len == value_len && !strncmp(entry, value, value_len))
            return true;
        if (!comma)
            break;
        entry = comma + 1;
    }

    return false;
}

/* Set a focus mode that the HAL1 implementation actually accepts.
 *
 * The front sensor on gts2 is fixed-focus and rejects "auto" (and the
 * continuous modes).  Samsung's set_parameters() rejects the whole
 * parameter set in that case, so video size/format changes from the same
 * call are lost as well.  Fall back to a supported mode rather than
 * letting the entire configuration fail. */
static void set_supported_focus_mode(CameraParameters &params, const char *requested)
{
    const char *supported = params.get("focus-mode-values");

    if (!supported || !*supported)
        return;

    if (hal1_list_contains(supported, requested)) {
        params.set("focus-mode", requested);
        return;
    }

    if (hal1_list_contains(supported, "fixed")) {
        params.set("focus-mode", "fixed");
        return;
    }

    if (hal1_list_contains(supported, "infinity")) {
        params.set("focus-mode", "infinity");
        return;
    }

    /* Last resort: use the first mode advertised by HAL1. */
    const char *comma = strchr(supported, ',');
    const size_t len = comma ? (size_t)(comma - supported) : strlen(supported);
    char first_mode[32];

    if (len > 0 && len < sizeof(first_mode)) {
        memcpy(first_mode, supported, len);
        first_mode[len] = '\0';
        params.set("focus-mode", first_mode);
    }
}

/* True if the HAL1 parameter dump advertises @mode in focus-mode-values. */
static bool is_focus_mode_supported(CameraParameters &params, const char *mode)
{
    return hal1_list_contains(params.get("focus-mode-values"), mode);
}

static int camera3_configure_streams(const struct camera3_device *dev, camera3_stream_configuration_t* stream_config)
{
    Mutex::Autolock lock(hal3on1_lock);
    adapter_camera3_device_t *adapter = (adapter_camera3_device_t *)dev;
    if (!adapter || !stream_config) {
        return -EINVAL;
    }
    camera_device_t* hal1_device = adapter->hal1_device;
    int cam = (adapter->camera_id >= 0) ? adapter->camera_id : current_camera_id;
    CameraParameters &current_params = ::current_params[cam_index(cam)];

    if (!hal1_device) {
        return -ENODEV;
    }

    /* Stop any preview/capture running from a previous configuration
     * before the frame buffers are reallocated, so HAL1 callbacks
     * cannot race with the free() below (the free itself is done under
     * hal1_buffer_lock, which the callbacks also hold). */
    HAL1_CALL(hal1_device, cancel_picture);
    HAL1_CALL(hal1_device, stop_preview);
    adapter->flushed = false;
    /* Stream dimensions are per-session; do not let a previous session's
     * larger preview/video size suppress selection for this one. */
    {
        Mutex::Autolock l(hal1_buffer_lock);
        adapter->stream_width = 0;
        adapter->stream_height = 0;
    }

    char *settings = HAL1_CALL(hal1_device, get_parameters);
    CameraParameters preview_params;
    preview_params.unflatten(String8(settings));
    free(settings);

    ALOGI("----------------------------");
    ALOGI("| Configuring streams:");

    /* HAL1 produces one preview size for every output stream.  Select the
     * largest requested output by area so a 16:9 video stream is never fed
     * from a smaller 4:3 preview buffer (which would leave part of the
     * encoder input uninitialized).  Video dimensions are tracked
     * separately for HAL1's "video-size" parameter. */
    int selected_width = 0;
    int selected_height = 0;
    int video_width = 0;
    int video_height = 0;

    for (uint32_t i = 0; i < stream_config->num_streams; i++) {
        camera3_stream_t* stream = stream_config->streams[i];
        ALOGI("| p=%p  fmt=0x%.2x  type=%u  usage=0x%.8x  size=%4ux%-4u  buf_no=%u",
              stream,
              stream->format,
              stream->stream_type,
              stream->usage,
              stream->width,
              stream->height,
              stream->max_buffers);

        stream->max_buffers = 1;

        if (stream->stream_type == CAMERA3_STREAM_OUTPUT) {
            const bool is_blob = (stream->format == HAL_PIXEL_FORMAT_BLOB);

            switch (stream->format) {

            case HAL_PIXEL_FORMAT_BLOB: {
                int64_t jpeg_alloc64 = (int64_t)stream->width * stream->height * 2;
                if (jpeg_alloc64 <= 0 || jpeg_alloc64 > INT32_MAX) {
                    ALOGE("Invalid JPEG buffer dimensions %ux%u", stream->width, stream->height);
                    return -EINVAL;
                }
                int jpeg_alloc = (int)jpeg_alloc64;

                Mutex::Autolock lock(hal1_buffer_lock);
                free(adapter->jpeg);
                adapter->jpeg = (uint8_t*)malloc(jpeg_alloc);
                if (!adapter->jpeg) {
                    ALOGE("Failed to allocate %d byte JPEG buffer", jpeg_alloc);
                    adapter->jpeg_capacity = 0;
                    return -ENOMEM;
                }
                adapter->jpeg_capacity = jpeg_alloc;
                adapter->jpeg_size = 0;

                preview_params.set("picture-format", "jpeg");
                preview_params.setPictureSize(stream->width, stream->height);
                break;
            }

            case HAL_PIXEL_FORMAT_YCbCr_420_888:
            case HAL_PIXEL_FORMAT_YCrCb_420_SP:
                /* The framework rejects a HAL format override for these
                 * formats (only IMPLEMENTATION_DEFINED may be overridden).
                 * Keep the requested format and fill the planes through
                 * lockYCbCr() in process_capture_request(). */
                break;

            case HAL_PIXEL_FORMAT_IMPLEMENTATION_DEFINED:
                /* Keep IMPLEMENTATION_DEFINED for preview/texture streams.
                 * The old Exynos gralloc then allocates its native NV21M
                 * layout, which the display stack understands; forcing the
                 * standard YCrCb_420_SP format here gives a buffer the
                 * Samsung display path cannot consume (black preview).
                 * Ensure it picks that YUV layout even if the framework
                 * supplied no HW usage bits.  Video streams still need the
                 * contiguous NV12 layout. */
                stream->usage |= GRALLOC_USAGE_HW_TEXTURE;
                if (stream->usage & GRALLOC_USAGE_VIDEO_ENCODER)
                    stream->format = HAL_PIXEL_FORMAT_EXYNOS_NV12M;
                break;
            }

            if (!is_blob) {
                const int64_t area = (int64_t)stream->width * stream->height;
                const int64_t selected_area =
                        (int64_t)selected_width * selected_height;

                if (area > selected_area) {
                    selected_width = stream->width;
                    selected_height = stream->height;
                }
                if ((stream->usage & GRALLOC_USAGE_VIDEO_ENCODER) &&
                        area > (int64_t)video_width * video_height) {
                    video_width = stream->width;
                    video_height = stream->height;
                }
            }
        }
    }

    if (selected_width <= 0 || selected_height <= 0) {
        ALOGE("No preview-sized output stream configured");
        return -EINVAL;
    }

    {
        Mutex::Autolock l(hal1_buffer_lock);
        adapter->stream_width = selected_width;
        adapter->stream_height = selected_height;
    }
    preview_params.setPreviewSize(selected_width, selected_height);
    /* Buffer allocation is deferred until after set_parameters(): the HAL
     * may adjust the preview size, and allocating for the requested size
     * could leave the callback buffer too small (frames dropped) or make
     * the request path copy stale bytes past the delivered frame. */
    adapter->preview_frame_ready = 0;
    adapter->preview_frame_valid = false;
    adapter->jpeg_size = 0;

    ALOGE("----------------------------");

    HAL1_CALL(hal1_device, store_meta_data_in_buffers, 0);

    /*
     * Keep the parameter set minimal and stick to keys the Samsung HAL1
     * actually understands (compare with the get_parameters() dump above).
     * The upstream list contained Qualcomm QCamera2-only keys (zsl,
     * video-hfr, video-hsr, selectable-zone-af, denoise, lensshade,
     * scene-detect, long-shot, ...) which may make the Samsung HAL reject
     * the whole set_parameters() call.
     * Samsung delivers NV21 preview buffers
     * (BOARD_USE_SAMSUNG_CAMERAFORMAT_NV21), so request nv21 explicitly.
     */

    preview_params.set("preview-fps-range", "12000,30000");
    preview_params.set("preview-frame-rate", "30");
    preview_params.set("preview-flip", "off");
    preview_params.set("preview-format", "nv21");
    if (video_width > 0 && video_height > 0) {
        char video_size[32];
        snprintf(video_size, sizeof(video_size), "%dx%d",
                 video_width, video_height);
        preview_params.set("video-size", video_size);
    } else {
        preview_params.set("video-size", "1920x1080");
    }
    preview_params.set("whitebalance", "auto");
    preview_params.set("scene-mode", "auto");
    set_supported_focus_mode(preview_params, "auto");
    preview_params.set("auto-exposure-lock", "false");
    preview_params.set("auto-whitebalance-lock", "false");
    preview_params.set("flash-mode", "off");
    preview_params.set("antibanding", "auto");
    preview_params.set("face-detection", "off");
    preview_params.set("effect", "none");
    preview_params.set("zoom", "0");
    preview_params.set("exposure-compensation", "0");
    preview_params.set("jpeg-quality", "95");
    preview_params.set("jpeg-thumbnail-height", "288");
    preview_params.set("jpeg-thumbnail-width", "512");
    preview_params.set("jpeg-thumbnail-quality", "85");
    preview_params.set("iso", "auto");

    int rc = HAL1_CALL(hal1_device, set_parameters, preview_params.flatten());
    if (rc != NO_ERROR)
        ALOGE("HAL1 set_parameters failed: %d - check parameter keys/values "
              "against the get_parameters() dump!", rc);

    /* The HAL may have adjusted the preview size to one it can actually
     * produce (m_adjustPreviewSize).  Allocate the callback buffer for the
     * size it really uses, otherwise every frame is dropped by the
     * capacity check in hal1_data_callback() and the preview stays black. */
    CameraParameters actual_params = preview_params;
    char *actual_settings = HAL1_CALL(hal1_device, get_parameters);
    if (actual_settings) {
        CameraParameters parsed;
        parsed.unflatten(String8(actual_settings));
        free(actual_settings);

        int actual_w = 0, actual_h = 0;
        parsed.getPreviewSize(&actual_w, &actual_h);
        if (actual_w > 0 && actual_h > 0) {
            Mutex::Autolock l(hal1_buffer_lock);
            adapter->stream_width = actual_w;
            adapter->stream_height = actual_h;
            actual_params = parsed;
            ALOGI("HAL3on1: HAL1 preview size is %dx%d", actual_w, actual_h);
        }
    }

    /* Allocate the callback buffer for the size HAL1 will really deliver. */
    {
        Mutex::Autolock l(hal1_buffer_lock);
        int64_t frame_size = (int64_t)adapter->stream_width *
                             adapter->stream_height * 3 / 2;
        if (frame_size <= 0 || frame_size > INT32_MAX) {
            ALOGE("Invalid HAL1 preview buffer size %dx%d", adapter->stream_width,
                  adapter->stream_height);
            adapter->buffer_capacity = 0;
            return -EINVAL;
        }
        adapter->buffer_size = (int)frame_size;
        free(adapter->buffer);
        adapter->buffer = (uint8_t *)malloc((size_t)frame_size);
        if (!adapter->buffer) {
            ALOGE("Failed to allocate %d byte preview buffer", adapter->buffer_size.load());
            adapter->buffer_capacity = 0;
            return -ENOMEM;
        }
        adapter->buffer_capacity = (int)frame_size;
    }

    current_params = actual_params;

    /* Callbacks receive the HAL1 camera_device_t* as `user`; they use it
     * to look up their adapter in camera_adapters[]. */
    HAL1_CALL(hal1_device, set_callbacks, hal1_notify_callback, hal1_data_callback, hal1_data_timestamp_callback, get_memory, hal1_device);
    HAL1_CALL(hal1_device, enable_msg_type, CAMERA_MSG_PREVIEW_FRAME);
    HAL1_CALL(hal1_device, enable_msg_type, CAMERA_MSG_FOCUS);
    HAL1_CALL(hal1_device, enable_msg_type, CAMERA_MSG_FOCUS_MOVE);
    HAL1_CALL(hal1_device, enable_msg_type, CAMERA_MSG_SHUTTER);

    /*
     * We run without a display surface (the Camera3 framework gets the
     * preview through process_capture_request()).  Passing NULL is
     * how the HAL1 API selects the no-display / internal-buffer mode.
     * Exynos' HAL1 explicitly supports this and will use ION buffers
     * for preview and deliver CAMERA_MSG_PREVIEW_FRAME callbacks.
     */
    int pw_rc = HAL1_CALL(hal1_device, set_preview_window,
                          (struct preview_stream_ops *)NULL);
    if (pw_rc != NO_ERROR)
        ALOGE("HAL1 set_preview_window(NULL) failed: %d", pw_rc);

    rc = HAL1_CALL(hal1_device, start_preview);
    if (rc != NO_ERROR) {
        ALOGE("HAL1 start_preview failed: %d", rc);
        /* Without preview there is no frame source and every request
         * would time out; report the failure instead of pretending the
         * configuration succeeded. */
        return rc;
    }

    return NO_ERROR;
}

static const camera_metadata_t* camera3_construct_default_request_settings(const struct camera3_device *device, int template_type)
{
    if (!device) return nullptr;
    const adapter_camera3_device_t *adapter = (const adapter_camera3_device_t *)device;
    // Use per-device camera_id when available, fallback to global for legacy callers
    int cam_for_settings = (adapter->camera_id >= 0) ? adapter->camera_id : current_camera_id;
    CameraMetadata settings;

    static const uint8_t request_type = ANDROID_REQUEST_TYPE_CAPTURE;
    settings.update(ANDROID_REQUEST_TYPE, &request_type, 1);
    int32_t default_request_id = 0;
    settings.update(ANDROID_REQUEST_ID, &default_request_id, 1);
    uint8_t control_intent = 0;
    uint8_t focus_mode = ANDROID_CONTROL_AF_MODE_AUTO;
    uint8_t vs_mode = ANDROID_CONTROL_VIDEO_STABILIZATION_MODE_OFF;
    uint8_t opt_stab_mode = ANDROID_LENS_OPTICAL_STABILIZATION_MODE_OFF;
    uint8_t jpeg_quality = 95;

    switch (template_type) {
    case CAMERA3_TEMPLATE_PREVIEW:
        control_intent = ANDROID_CONTROL_CAPTURE_INTENT_PREVIEW;
        focus_mode = ANDROID_CONTROL_AF_MODE_CONTINUOUS_PICTURE;
        break;

    case CAMERA3_TEMPLATE_MANUAL:
        jpeg_quality = 100;
        control_intent = ANDROID_CONTROL_CAPTURE_INTENT_STILL_CAPTURE;
        focus_mode = ANDROID_CONTROL_AF_MODE_AUTO;
        break;

    case CAMERA3_TEMPLATE_STILL_CAPTURE:
        control_intent = ANDROID_CONTROL_CAPTURE_INTENT_STILL_CAPTURE;
        focus_mode = ANDROID_CONTROL_AF_MODE_CONTINUOUS_PICTURE;
        break;

    case CAMERA3_TEMPLATE_VIDEO_RECORD:
        control_intent = ANDROID_CONTROL_CAPTURE_INTENT_VIDEO_RECORD;
        focus_mode = ANDROID_CONTROL_AF_MODE_CONTINUOUS_PICTURE;
        break;

    case CAMERA3_TEMPLATE_VIDEO_SNAPSHOT:
        control_intent = ANDROID_CONTROL_CAPTURE_INTENT_STILL_CAPTURE;
        focus_mode = ANDROID_CONTROL_AF_MODE_CONTINUOUS_PICTURE;
        break;

    case CAMERA3_TEMPLATE_ZERO_SHUTTER_LAG:
        control_intent = ANDROID_CONTROL_CAPTURE_INTENT_PREVIEW;
        focus_mode = ANDROID_CONTROL_AF_MODE_CONTINUOUS_PICTURE;
        break;

    default:
        /* Never return NULL: the framework fails the whole request
         * creation for unknown templates. */
        control_intent = ANDROID_CONTROL_CAPTURE_INTENT_PREVIEW;
        focus_mode = ANDROID_CONTROL_AF_MODE_CONTINUOUS_PICTURE;
        break;
    }

    settings.update(ANDROID_CONTROL_CAPTURE_INTENT, &control_intent, 1);
    settings.update(ANDROID_CONTROL_VIDEO_STABILIZATION_MODE, &vs_mode, 1);
    settings.update(ANDROID_CONTROL_AF_MODE, &focus_mode, 1);
    settings.update(ANDROID_LENS_OPTICAL_STABILIZATION_MODE, &opt_stab_mode, 1);

    static const int32_t exposure_compensation = 0;
    settings.update(ANDROID_CONTROL_AE_EXPOSURE_COMPENSATION,
            &exposure_compensation, 1);

    static const uint8_t ae_lock = ANDROID_CONTROL_AE_LOCK_OFF;
    settings.update(ANDROID_CONTROL_AE_LOCK, &ae_lock, 1);

    static const uint8_t awb_lock = ANDROID_CONTROL_AWB_LOCK_OFF;
    settings.update(ANDROID_CONTROL_AWB_LOCK, &awb_lock, 1);

    static const uint8_t awb_mode = ANDROID_CONTROL_AWB_MODE_AUTO;
    settings.update(ANDROID_CONTROL_AWB_MODE, &awb_mode, 1);

    static const uint8_t control_mode = ANDROID_CONTROL_MODE_AUTO;
    settings.update(ANDROID_CONTROL_MODE, &control_mode, 1);

    static const uint8_t effect_mode = ANDROID_CONTROL_EFFECT_MODE_OFF;
    settings.update(ANDROID_CONTROL_EFFECT_MODE, &effect_mode, 1);

    /* 0 == ANDROID_CONTROL_SCENE_MODE_DISABLED */
    static const uint8_t scene_mode = ANDROID_CONTROL_SCENE_MODE_DISABLED;
    settings.update(ANDROID_CONTROL_SCENE_MODE, &scene_mode, 1);

    static const uint8_t ae_mode = ANDROID_CONTROL_AE_MODE_ON_AUTO_FLASH;
    settings.update(ANDROID_CONTROL_AE_MODE, &ae_mode, 1);

    static const uint8_t ab_mode = ANDROID_CONTROL_AE_ANTIBANDING_MODE_AUTO;
    settings.update(ANDROID_CONTROL_AE_ANTIBANDING_MODE, &ab_mode, 1);

    /*flash*/
    static const uint8_t flash_mode = ANDROID_FLASH_MODE_OFF;
    settings.update(ANDROID_FLASH_MODE, &flash_mode, 1);

//    /* Exposure time(Update the Min Exposure Time)*/
//    int64_t default_exposure_time = 10000000;
//   settings.update(ANDROID_SENSOR_EXPOSURE_TIME, &default_exposure_time, 1);

    /* frame duration */
    static const int64_t default_frame_duration = NSEC_PER_33MSEC;
    settings.update(ANDROID_SENSOR_FRAME_DURATION, &default_frame_duration, 1);

    /* sensitivity */
    static const int32_t default_sensitivity = 0;
    settings.update(ANDROID_SENSOR_SENSITIVITY, &default_sensitivity, 1);

    const int cam = cam_index(cam_for_settings);
    int32_t sensor_width = 0, sensor_height = 0;
    if (static_parameters_initialized[cam]) {
        sensor_width = static_metadata[cam].find(ANDROID_SENSOR_INFO_ACTIVE_ARRAY_SIZE).data.i32[2];
        sensor_height = static_metadata[cam].find(ANDROID_SENSOR_INFO_ACTIVE_ARRAY_SIZE).data.i32[3];
    }

    static const float lens_focus_distance = 0.0f;
    settings.update(ANDROID_LENS_FOCUS_DISTANCE, &lens_focus_distance, 1);

    static const uint8_t jpeg_gps_processing_method[32] = "None";
    settings.update(ANDROID_JPEG_GPS_PROCESSING_METHOD, jpeg_gps_processing_method, NELEM(jpeg_gps_processing_method));

    static const int64_t jpeg_gps_timestamp = 0;
    settings.update(ANDROID_JPEG_GPS_TIMESTAMP, &jpeg_gps_timestamp, 1);

    static const int32_t jpeg_orientation = 0;
    settings.update(ANDROID_JPEG_ORIENTATION, &jpeg_orientation, 1);

    static const int32_t jpeg_thumbnail_size[] = {
        0, 0
    };
    settings.update(ANDROID_JPEG_THUMBNAIL_SIZE, jpeg_thumbnail_size, NELEM(jpeg_thumbnail_size));

    static const uint8_t jpeg_thumbnail_quality = 85;
    settings.update(ANDROID_JPEG_THUMBNAIL_QUALITY, &jpeg_thumbnail_quality, 1);

    settings.update(ANDROID_JPEG_QUALITY, &jpeg_quality, 1);

    static const double jpeg_gps_coordinates[] = {
        0, 0
    };
    settings.update(ANDROID_JPEG_GPS_COORDINATES, jpeg_gps_coordinates, NELEM(jpeg_gps_coordinates));

    int32_t scaler_crop_region[4];
    scaler_crop_region[0] = 0;
    scaler_crop_region[1] = 0;
    scaler_crop_region[2] = sensor_width;
    scaler_crop_region[3] = sensor_height;
    settings.update(ANDROID_SCALER_CROP_REGION, scaler_crop_region, 4);

    return settings.release();
}

/* Helpers for CameraParameters and stream processing */

static int32_t clamp(int32_t value, int32_t min, int32_t max)
{
    if (value < min) return min;
    if (value > max) return max;
    return value;
}

/* Bounded wait for a HAL1 handshake flag; false on timeout.
 * Acquire loads pair with the release stores in hal1_data_callback(). */
static bool wait_for(std::atomic<int> *flag, int timeout_ms)
{
    int wait_ms = 0;

    while (flag->load(std::memory_order_acquire) == 0) {
        usleep(1000);
        if (++wait_ms >= timeout_ms)
            return false;
    }

    return true;
}

/* take_picture() stops preview on some HAL1 implementations, but the
 * Samsung Exynos HAL1 on these devices keeps streaming.  Calling
 * start_preview() while it is still running fails with
 *   state(4:PREVIEW_RUNNING->4:PREVIEW_RUNNING) is INVALID
 * so first give an already-running preview a chance to deliver a frame
 * and only restart it when no frame arrives. */
static void restart_preview_if_needed(adapter_camera3_device_t *adapter,
                                      camera_device_t *hal1_device,
                                      const char *context)
{
    adapter->preview_frame_ready.store(0, std::memory_order_release);

    if (wait_for(&adapter->preview_frame_ready, 250))
        return;

    int rc = HAL1_CALL(hal1_device, start_preview);
    if (rc != NO_ERROR)
        ALOGE("failed to restart HAL1 preview after %s: %d", context, rc);
}

void get_crop_point(int src_width, int src_height, int crop_width, int crop_height, int* crop_x, int* crop_y)
{
    if (crop_width > src_width ||
        crop_height > src_height) {
        *crop_x = 0;
        *crop_y = 0;
        return;
    }

    *crop_x = (src_width - crop_width) / 2;
    *crop_y = (src_height - crop_height) / 2;
}

struct yuv420sp_buffer {
    uint8_t* data;
    int width;
    int height;
    int size;
};

yuv420sp_buffer* yuv420sp_crop(const uint8_t* src_yuv420sp, int src_width, int src_height,
    int crop_x, int crop_y, int crop_width, int crop_height)
{
    int src_y_size = src_width * src_height;
    const uint8_t* src_y = src_yuv420sp;
    const uint8_t* src_uv = src_yuv420sp + src_y_size;

    /* Clamp the crop window to the source dimensions so that a stream
     * larger than the preview buffer in one dimension cannot make the
     * row copies below read out of bounds. */
    if (crop_width > src_width)
        crop_width = src_width;
    if (crop_height > src_height)
        crop_height = src_height;
    if (crop_x < 0)
        crop_x = 0;
    if (crop_y < 0)
        crop_y = 0;
    if (crop_x + crop_width > src_width)
        crop_x = src_width - crop_width;
    if (crop_y + crop_height > src_height)
        crop_y = src_height - crop_height;

    /* 420 chroma is subsampled 2x2: keep the origin and the size even so
     * the chroma rows stay byte-aligned. */
    crop_x &= ~1;
    crop_y &= ~1;
    if (crop_width > 1)
        crop_width &= ~1;
    if (crop_height > 1)
        crop_height &= ~1;

    yuv420sp_buffer* dst_buffer = (yuv420sp_buffer*)malloc(sizeof(yuv420sp_buffer));
    if (!dst_buffer)
        return NULL;

    dst_buffer->width = crop_width;
    dst_buffer->height = crop_height;

    int dst_y_size = crop_width * crop_height;
    int dst_uv_size = (crop_width / 2) * (crop_height / 2) * 2;
    dst_buffer->data = (uint8_t*)malloc(dst_y_size + dst_uv_size);
    if (!dst_buffer->data) {
        free(dst_buffer);
        return NULL;
    }
    dst_buffer->size = dst_y_size + dst_uv_size;

    uint8_t* dst_y = dst_buffer->data;
    uint8_t* dst_uv = dst_buffer->data + dst_y_size;

    for (int i = 0; i < crop_height; ++i) {
        const uint8_t* src_row = src_y + (crop_y + i) * src_width + crop_x;
        uint8_t* dst_row = dst_y + i * crop_width;
        memcpy(dst_row, src_row, crop_width);
    }

    for (int i = 0; i < crop_height / 2; ++i) {
        const uint8_t* src_row = src_uv + (crop_y / 2 + i) * src_width + crop_x;
        uint8_t* dst_row = dst_uv + i * crop_width;
        memcpy(dst_row, src_row, crop_width);
    }

    return dst_buffer;
}

/* Copy a tightly packed NV21 preview frame into a (possibly strided /
 * multi-planar) YUV_420_888 output buffer described by lockYCbCr().
 *
 * The HAL1 callback always delivers NV21.  For IMPLEMENTATION_DEFINED the
 * old Exynos gralloc allocates its native NV21M layout, and for
 * YCbCr_420_888 it allocates a single-plane NV21 buffer; in both cases
 * lockYCbCr() reports cr = start of the interleaved VU data and
 * cb = cr + 1, so the deinterleaved writes below reproduce the original
 * NV21 chroma order.  For the NV12M video format the roles are swapped
 * (cb = start of UV, cr = cb + 1), so the same writes produce NV12. */
static void copy_nv21_to_yuv420_888(const uint8_t *src, int src_w, int src_h,
                                    int dst_w, int dst_h,
                                    const android_ycbcr &dst)
{
    if (dst_w > src_w)
        dst_w = src_w;
    if (dst_h > src_h)
        dst_h = src_h;
    dst_w &= ~1;
    dst_h &= ~1;
    if (dst_w <= 0 || dst_h <= 0 || !dst.y || !dst.cb || !dst.cr ||
        dst.ystride == 0 || dst.cstride == 0)
        return;

    int crop_x = (src_w - dst_w) / 2;
    int crop_y = (src_h - dst_h) / 2;
    crop_x &= ~1;
    crop_y &= ~1;

    const uint8_t *src_y = src;
    const uint8_t *src_vu = src + (size_t)src_w * src_h;
    uint8_t *dst_y = (uint8_t *)dst.y;
    uint8_t *dst_cb = (uint8_t *)dst.cb;
    uint8_t *dst_cr = (uint8_t *)dst.cr;
    const size_t chroma_step = dst.chroma_step ? dst.chroma_step : 1;

    for (int row = 0; row < dst_h; ++row) {
        memcpy(dst_y + (size_t)row * dst.ystride,
               src_y + (size_t)(crop_y + row) * src_w + crop_x,
               dst_w);
    }

    for (int row = 0; row < dst_h / 2; ++row) {
        const uint8_t *vu = src_vu + (size_t)(crop_y / 2 + row) * src_w + crop_x;
        uint8_t *cb = dst_cb + (size_t)row * dst.cstride;
        uint8_t *cr = dst_cr + (size_t)row * dst.cstride;

        for (int col = 0; col < dst_w / 2; ++col) {
            cr[(size_t)col * chroma_step] = vu[2 * col];
            cb[(size_t)col * chroma_step] = vu[2 * col + 1];
        }
    }
}

// Ugly zoom mapping implementation. But better than nothing.
int hal3_to_hal1_zoom(int crop_left, int crop_top, int crop_right, int crop_bottom,
    int sensor_width, int sensor_height, int max_zoom_value) {
    float max_ratio = 2.0;
    int crop_width = crop_right - crop_left;
    int crop_height = crop_bottom - crop_top;

    if (max_zoom_value <= 0)
        return 0;
    if (crop_width <= 0 || crop_height <= 0)
        return 0;
    if (crop_left == 0 && crop_top == 0)
        return 0;

    float zoom_factor = ((float)sensor_width + (float)sensor_height) / ((float)crop_width + (float)crop_height);
    zoom_factor = zoom_factor / 2;

    int zoom_value = (int)(zoom_factor / (max_ratio / max_zoom_value));

    /* Clamp to the HAL1-advertised zoom range. */
    if (zoom_value < 0)
        zoom_value = 0;
    if (zoom_value > max_zoom_value)
        zoom_value = max_zoom_value;

    return zoom_value;
}

static int camera3_process_capture_request(const camera3_device_t* device, camera3_capture_request_t* request)
{
    adapter_camera3_device_t *adapter = (adapter_camera3_device_t *)device;

    /* Validate before dereferencing anything. */
    if (!request || request->num_output_buffers == 0 || !request->output_buffers ||
        !device || !adapter || !adapter->hal1_device) {
        ALOGE("Invalid capture request");
        return -EINVAL;
    }

    if (adapter->flushed) {
        ALOGE("Camera flushed; reconfigure before submitting requests");
        return -ENODEV;
    }

    camera_device_t* hal1_device = adapter->hal1_device;
    int cam_id = (adapter->camera_id >= 0) ? adapter->camera_id : current_camera_id;
    const int cam = cam_index(cam_id);
    CameraParameters &current_params = ::current_params[cam];
    CameraParameters &previous_params = ::previous_params[cam];

    int32_t sensor_width = 0, sensor_height = 0;
    if (static_parameters_initialized[cam]) {
        sensor_width = static_metadata[cam].find(ANDROID_SENSOR_INFO_ACTIVE_ARRAY_SIZE).data.i32[2];
        sensor_height = static_metadata[cam].find(ANDROID_SENSOR_INFO_ACTIVE_ARRAY_SIZE).data.i32[3];
    }
    /* The AF/AE region math below divides by the sensor dimensions;
     * fall back to sane values if static metadata is unavailable. */
    if (sensor_width <= 0 || sensor_height <= 0) {
        sensor_width = 1920;
        sensor_height = 1080;
    }
    CameraMetadata cm;
    if (request->settings)
        cm = request->settings;
    else
        cm = CameraMetadata(); // repeating request: use previous params, no new controls
    uint8_t capture_intent = ANDROID_CONTROL_CAPTURE_INTENT_PREVIEW;
    uint8_t ae_mode = ANDROID_CONTROL_AE_MODE_ON;
    bool use_scene = false;
    bool manual_focus = false;
    status_t e;

    if (cm.exists(ANDROID_CONTROL_MODE)) {
        switch (cm.find(ANDROID_CONTROL_MODE).data.u8[0]) {

        case ANDROID_CONTROL_MODE_USE_SCENE_MODE:
            use_scene = true;
            current_params.set("scene-detect", "off");
            break;

        case ANDROID_CONTROL_MODE_AUTO:
            use_scene = false;
            current_params.set("scene-detect", "on");
            current_params.set("scene-mode", "auto");
            break;

        case ANDROID_CONTROL_MODE_OFF:
            use_scene = false;
            current_params.set("scene-detect", "off");
            current_params.set("scene-mode", "auto");
            break;
        }
    }

    if (cm.exists(ANDROID_CONTROL_SCENE_MODE) && use_scene) {
        uint8_t scene_mode = cm.find(ANDROID_CONTROL_SCENE_MODE).data.u8[0];
        char scene_mode_str[32] = "auto";

        switch (scene_mode) {
        case ANDROID_CONTROL_SCENE_MODE_LANDSCAPE:
            strcpy(scene_mode_str, "landscape");
            break;
        case ANDROID_CONTROL_SCENE_MODE_SNOW:
            strcpy(scene_mode_str, "snow");
            break;
        case ANDROID_CONTROL_SCENE_MODE_SUNSET:
            strcpy(scene_mode_str, "sunset");
            break;
        case ANDROID_CONTROL_SCENE_MODE_STEADYPHOTO:
            strcpy(scene_mode_str, "steadyphoto");
            break;
        case ANDROID_CONTROL_SCENE_MODE_PARTY:
            strcpy(scene_mode_str, "party");
            break;
        case ANDROID_CONTROL_SCENE_MODE_CANDLELIGHT:
            strcpy(scene_mode_str, "candelight");
            break;
        case ANDROID_CONTROL_SCENE_MODE_PORTRAIT:
            strcpy(scene_mode_str, "portrait");
            break;
        case ANDROID_CONTROL_SCENE_MODE_NIGHT_PORTRAIT:
            strcpy(scene_mode_str, "night-portrait");
            break;
        case ANDROID_CONTROL_SCENE_MODE_THEATRE:
            strcpy(scene_mode_str, "theatre");
            break;
        case ANDROID_CONTROL_SCENE_MODE_NIGHT:
            strcpy(scene_mode_str, "night");
            break;
        case ANDROID_CONTROL_SCENE_MODE_ACTION:
            strcpy(scene_mode_str, "action");
            break;
        case ANDROID_CONTROL_SCENE_MODE_BEACH:
            strcpy(scene_mode_str, "beach");
            break;
        case ANDROID_CONTROL_SCENE_MODE_FIREWORKS:
            strcpy(scene_mode_str, "fireworks");
            break;
        case ANDROID_CONTROL_SCENE_MODE_SPORTS:
            strcpy(scene_mode_str, "sports");
            break;
        case ANDROID_CONTROL_SCENE_MODE_FACE_PRIORITY:
            strcpy(scene_mode_str, "face-priority");
            break;
        case ANDROID_CONTROL_SCENE_MODE_BARCODE:
            strcpy(scene_mode_str, "barcode");
            break;
        }

        current_params.set("scene-mode", scene_mode_str);
        current_params.set("scene-detect", "off");
        use_scene = true;
    }

    if (cm.exists(ANDROID_CONTROL_AE_MODE) && !use_scene) {
        ae_mode = cm.find(ANDROID_CONTROL_AE_MODE).data.u8[0];

        current_params.set("redeye-reduction", "disable");
        current_params.set("iso", "auto");

        switch (ae_mode) {
        case ANDROID_CONTROL_AE_MODE_OFF:
        case ANDROID_CONTROL_AE_MODE_ON:
            current_params.set("flash-mode", "off");
            break;

        case ANDROID_CONTROL_AE_MODE_ON_AUTO_FLASH:
            current_params.set("flash-mode", "auto");
            break;

        case ANDROID_CONTROL_AE_MODE_ON_ALWAYS_FLASH:
            current_params.set("flash-mode", "on");
            break;

        case ANDROID_CONTROL_AE_MODE_ON_AUTO_FLASH_REDEYE:
            current_params.set("redeye-reduction", "enable");
            current_params.set("flash-mode", "auto");
            break;
        }
    }

    if (cm.exists(ANDROID_FLASH_MODE) && !use_scene) {
        uint8_t flash_mode = cm.find(ANDROID_FLASH_MODE).data.u8[0];
        switch (flash_mode) {
        case ANDROID_FLASH_MODE_OFF:
            if (ae_mode == ANDROID_CONTROL_AE_MODE_OFF ||
                ae_mode == ANDROID_CONTROL_AE_MODE_ON)
                    current_params.set("flash-mode", "off");
            break;

        case ANDROID_FLASH_MODE_SINGLE:
            if (ae_mode == ANDROID_CONTROL_AE_MODE_OFF)
                current_params.set("flash-mode", "on");
            break;

        case ANDROID_FLASH_MODE_TORCH:
            current_params.set("flash-mode", "torch");
            break;
        }
    }

    if (cm.exists(ANDROID_CONTROL_AE_EXPOSURE_COMPENSATION) && !use_scene) {
        int32_t exposure_compensation = cm.find(ANDROID_CONTROL_AE_EXPOSURE_COMPENSATION).data.i32[0];
        char exposure_compensation_str[16];

        snprintf(exposure_compensation_str, sizeof(exposure_compensation_str), "%d", exposure_compensation);
        current_params.set("exposure-compensation", exposure_compensation_str);
    }

    if (cm.exists(ANDROID_CONTROL_AWB_MODE) && !use_scene) {
        uint8_t awb_mode = cm.find(ANDROID_CONTROL_AWB_MODE).data.u8[0];
        char awb_mode_str[32] = "auto";

        switch (awb_mode) {
        case ANDROID_CONTROL_AWB_MODE_AUTO:
            strcpy(awb_mode_str, "auto");
            break;
        case ANDROID_CONTROL_AWB_MODE_INCANDESCENT:
            strcpy(awb_mode_str, "incandescent");
            break;
        case ANDROID_CONTROL_AWB_MODE_FLUORESCENT:
            strcpy(awb_mode_str, "fluorescent");
            break;
        case ANDROID_CONTROL_AWB_MODE_WARM_FLUORESCENT:
            strcpy(awb_mode_str, "warm-fluorescent");
            break;
        case ANDROID_CONTROL_AWB_MODE_DAYLIGHT:
            strcpy(awb_mode_str, "daylight");
            break;
        case ANDROID_CONTROL_AWB_MODE_CLOUDY_DAYLIGHT:
            strcpy(awb_mode_str, "cloudy-daylight");
            break;
        case ANDROID_CONTROL_AWB_MODE_TWILIGHT:
            strcpy(awb_mode_str, "twilight");
            break;
        case ANDROID_CONTROL_AWB_MODE_SHADE:
            strcpy(awb_mode_str, "shade");
            break;
        case ANDROID_CONTROL_AWB_MODE_OFF:
            strcpy(awb_mode_str, "manual");
            break;
        }
        current_params.set("whitebalance", awb_mode_str);
    }

    if (cm.exists(ANDROID_CONTROL_AF_MODE) && !use_scene) {
        uint8_t af_mode = cm.find(ANDROID_CONTROL_AF_MODE).data.u8[0];
        char af_mode_str[32] = "auto";

        switch (af_mode) {
        case ANDROID_CONTROL_AF_MODE_AUTO:
            strcpy(af_mode_str, "auto");
            break;
        case ANDROID_CONTROL_AF_MODE_MACRO:
            strcpy(af_mode_str, "macro");
            break;
        case ANDROID_CONTROL_AF_MODE_CONTINUOUS_VIDEO:
            strcpy(af_mode_str, "continuous-video");
            break;
        case ANDROID_CONTROL_AF_MODE_CONTINUOUS_PICTURE:
            strcpy(af_mode_str, "continuous-picture");
            break;
        case ANDROID_CONTROL_AF_MODE_EDOF:
            strcpy(af_mode_str, "edof");
            break;
        case ANDROID_CONTROL_AF_MODE_OFF:
            /* "manual" is not a real HAL1 focus mode on most Samsung
             * sensors.  Only take the manual-focus path when the HAL
             * advertises it; otherwise set_supported_focus_mode() below
             * falls back to fixed/infinity and the later
             * ANDROID_LENS_FOCUS_DISTANCE block must not force "manual"
             * back in (that makes the whole set_parameters() call fail
             * with checkFocusMode on the fixed-focus front sensor). */
            strcpy(af_mode_str, "manual");
            manual_focus = is_focus_mode_supported(current_params, "manual");
            break;
        }
        set_supported_focus_mode(current_params, af_mode_str);
    }

    if (cm.exists(ANDROID_CONTROL_EFFECT_MODE)) {
        uint8_t effect_mode = cm.find(ANDROID_CONTROL_EFFECT_MODE).data.u8[0];
        char effect_mode_str[32] = "none";

        switch (effect_mode) {
        case ANDROID_CONTROL_EFFECT_MODE_OFF:
            strcpy(effect_mode_str, "none");
            break;
        case ANDROID_CONTROL_EFFECT_MODE_MONO:
            strcpy(effect_mode_str, "mono");
            break;
        case ANDROID_CONTROL_EFFECT_MODE_NEGATIVE:
            strcpy(effect_mode_str, "negative");
            break;
        case ANDROID_CONTROL_EFFECT_MODE_SOLARIZE:
            strcpy(effect_mode_str, "solarize");
            break;
        case ANDROID_CONTROL_EFFECT_MODE_SEPIA:
            strcpy(effect_mode_str, "sepia");
            break;
        case ANDROID_CONTROL_EFFECT_MODE_POSTERIZE:
            strcpy(effect_mode_str, "posterize");
            break;
        case ANDROID_CONTROL_EFFECT_MODE_WHITEBOARD:
            strcpy(effect_mode_str, "whiteboard");
            break;
        case ANDROID_CONTROL_EFFECT_MODE_BLACKBOARD:
            strcpy(effect_mode_str, "blackboard");
            break;
        case ANDROID_CONTROL_EFFECT_MODE_AQUA:
            strcpy(effect_mode_str, "aqua");
            break;
        }
        current_params.set("effect", effect_mode_str);
    }

    if (cm.exists(ANDROID_CONTROL_AE_ANTIBANDING_MODE)) {
        uint8_t antibanding_mode = cm.find(ANDROID_CONTROL_AE_ANTIBANDING_MODE).data.u8[0];
        char antibanding_mode_str[8] = "auto";

        switch (antibanding_mode) {
        case ANDROID_CONTROL_AE_ANTIBANDING_MODE_OFF:
            strcpy(antibanding_mode_str, "off");
            break;
        case ANDROID_CONTROL_AE_ANTIBANDING_MODE_AUTO:
            strcpy(antibanding_mode_str, "auto");
            break;
        case ANDROID_CONTROL_AE_ANTIBANDING_MODE_50HZ:
            strcpy(antibanding_mode_str, "50hz");
            break;
        case ANDROID_CONTROL_AE_ANTIBANDING_MODE_60HZ:
            strcpy(antibanding_mode_str, "60hz");
            break;
        }
        current_params.set("antibanding", antibanding_mode_str);
    }

    if (ae_mode == ANDROID_CONTROL_AE_MODE_OFF &&
        cm.exists(ANDROID_SENSOR_SENSITIVITY) /* &&
        cm.exists(ANDROID_SENSOR_EXPOSURE_TIME) */) {

        char exposure_time_str[20];

        if (properties.use_manual_exposure == true &&
            cm.exists(ANDROID_SENSOR_EXPOSURE_TIME)) {
            int64_t exposure_time = cm.find(ANDROID_SENSOR_EXPOSURE_TIME).data.i64[0];
            int64_t exposure_time_min = 0, exposure_time_max = 0;
            if (static_parameters_initialized[cam]) {
                exposure_time_min = static_metadata[cam].find(ANDROID_SENSOR_INFO_EXPOSURE_TIME_RANGE).data.i64[0];
                exposure_time_max = static_metadata[cam].find(ANDROID_SENSOR_INFO_EXPOSURE_TIME_RANGE).data.i64[1];
            }

            if (exposure_time > exposure_time_max)
                exposure_time = exposure_time_max;
            if (exposure_time < exposure_time_min)
                exposure_time = exposure_time_min;

            double result = (double)exposure_time / 1000000.0;
            snprintf(exposure_time_str, sizeof(exposure_time_str), "%.6f", result);
        }

        int32_t min_iso = 100, max_iso = 1600;
        if (static_parameters_initialized[cam]) {
            min_iso = static_metadata[cam].find(ANDROID_SENSOR_INFO_SENSITIVITY_RANGE).data.i32[0];
            max_iso = static_metadata[cam].find(ANDROID_SENSOR_INFO_SENSITIVITY_RANGE).data.i32[1];
        }
        int32_t iso = cm.find(ANDROID_SENSOR_SENSITIVITY).data.i32[0];
        const char* iso_str = "ISO100";

        if (iso > max_iso)
            iso = max_iso;
        if (iso < min_iso)
            iso = min_iso;

        if (iso > 1600)
            iso_str = "ISO3200";
        else if (iso > 800)
            iso_str = "ISO1600";
        else if (iso > 400)
            iso_str = "ISO800";
        else if (iso > 200)
            iso_str = "ISO400";
        else if (iso > 100)
            iso_str = "ISO200";

        /* Compose the manual-exposure parameter block and push it in a
         * single set_parameters() call; intermediate states (ISO without
         * exposure-time, zsl toggled alone) are rejected or misapplied
         * by the Samsung HAL. */
        current_params.set("iso", iso_str);
        if (properties.use_manual_exposure == true &&
            cm.exists(ANDROID_SENSOR_EXPOSURE_TIME)) {
            current_params.set("zsl", "off");
            current_params.set("exposure-time", exposure_time_str);
        } else {
            current_params.set("zsl", "on");
        }
        HAL1_CALL(hal1_device, set_parameters, current_params.flatten());
    }

    if (cm.exists(ANDROID_SCALER_CROP_REGION)) {
        int32_t* crop_region = cm.find(ANDROID_SCALER_CROP_REGION).data.i32;
        const char *max_zoom_str = current_params.get("max-zoom");
        int max_zoom = (max_zoom_str && atoi(max_zoom_str) > 0) ? atoi(max_zoom_str) : 1;
        int zoom_value_hal3 = hal3_to_hal1_zoom(crop_region[0], crop_region[1], crop_region[2], crop_region[3],
            sensor_width, sensor_height, max_zoom);

        current_params.set("zoom", zoom_value_hal3);
    }

    bool trigger_af = false;

    if (cm.exists(ANDROID_CONTROL_AF_REGIONS)) {
        int32_t* af_regions = cm.find(ANDROID_CONTROL_AF_REGIONS).data.i32;

        if (!af_regions[0] && !af_regions[1] && !af_regions[2] && !af_regions[3] && !af_regions[4])
        {
            current_params.set("focus-areas", "(0, 0, 0, 0, 0)");
            trigger_af = true;
        } else {
            char focus_areas_str[31];
            int32_t left, top, right, bottom, weight = 0;
            left = af_regions[0];
            top = af_regions[1];
            right = af_regions[2];
            bottom = af_regions[3];
            weight = af_regions[4];

            left = clamp((left * 2000 / sensor_width) - 1000, -999, 999);
            top = clamp((top * 2000 / sensor_height) - 1000, -999, 999);
            right = clamp((right * 2000 / sensor_width) - 1000, -999, 999);
            bottom = clamp((bottom * 2000 / sensor_height) - 1000, -999, 999);
            weight = clamp(weight, 1, 1000);

            snprintf(focus_areas_str, sizeof(focus_areas_str), "(%d, %d, %d, %d, %d)", left, top, right, bottom, weight);
            current_params.set("focus-areas", focus_areas_str);
            trigger_af = true;
        }
    }

    if (cm.exists(ANDROID_CONTROL_AE_REGIONS)) {
        int32_t* ae_regions = cm.find(ANDROID_CONTROL_AE_REGIONS).data.i32;

        if (!ae_regions[0] && !ae_regions[1] && !ae_regions[2] && !ae_regions[3] && !ae_regions[4])
            current_params.set("metering-areas", "(0, 0, 0, 0, 0)");
        else {
            char ae_areas_str[31];
            int32_t left, top, right, bottom, weight = 0;
            left = ae_regions[0];
            top = ae_regions[1];
            right = ae_regions[2];
            bottom = ae_regions[3];
            weight = ae_regions[4];

            left = clamp((left * 2000 / sensor_width) - 1000, -999, 999);
            top = clamp((top * 2000 / sensor_height) - 1000, -999, 999);
            right = clamp((right * 2000 / sensor_width) - 1000, -999, 999);
            bottom = clamp((bottom * 2000 / sensor_height) - 1000, -999, 999);
            weight = clamp(weight, 1, 1000);

            snprintf(ae_areas_str, sizeof(ae_areas_str), "(%d, %d, %d, %d, %d)", left, top, right, bottom, weight);
            current_params.set("metering-areas", ae_areas_str);
        }
    }

    if (cm.exists(ANDROID_CONTROL_AE_LOCK)) {
        uint8_t ae_lock = cm.find(ANDROID_CONTROL_AE_LOCK).data.u8[0];
        if (ae_lock == ANDROID_CONTROL_AE_LOCK_ON)
            current_params.set("auto-exposure-lock", "true");
        else
            current_params.set("auto-exposure-lock", "false");
    }

    if (cm.exists(ANDROID_CONTROL_AWB_LOCK)) {
        uint8_t awb_lock = cm.find(ANDROID_CONTROL_AWB_LOCK).data.u8[0];
        if (awb_lock == ANDROID_CONTROL_AWB_LOCK_ON)
            current_params.set("auto-whitebalance-lock", "true");
        else
            current_params.set("auto-whitebalance-lock", "false");
    }

    if (cm.exists(ANDROID_NOISE_REDUCTION_MODE)) {
        uint8_t noise_reduction = cm.find(ANDROID_NOISE_REDUCTION_MODE).data.u8[0];

        if (noise_reduction == ANDROID_NOISE_REDUCTION_MODE_FAST)
            current_params.set("denoise", "denoise-on");
        else
            current_params.set("denoise", "denoise-off");
    }

    if (cm.exists(ANDROID_SHADING_MODE)) {
        uint8_t lens_shading = cm.find(ANDROID_SHADING_MODE).data.u8[0];
        if (lens_shading == ANDROID_SHADING_MODE_FAST)
            current_params.set("lensshade", "enable");
        else
            current_params.set("lensshade", "disable");
    }

    if (cm.exists(ANDROID_JPEG_THUMBNAIL_SIZE)) {
        int32_t* jpeg_thumbnail_size = cm.find(ANDROID_JPEG_THUMBNAIL_SIZE).data.i32;
        char jpeg_thumbnail_size_str[2][16];
        snprintf(jpeg_thumbnail_size_str[0], sizeof(jpeg_thumbnail_size_str[0]), "%d", jpeg_thumbnail_size[0]);
        snprintf(jpeg_thumbnail_size_str[1], sizeof(jpeg_thumbnail_size_str[1]), "%d", jpeg_thumbnail_size[1]);
        current_params.set("jpeg-thumbnail-width", jpeg_thumbnail_size_str[0]);
        current_params.set("jpeg-thumbnail-height", jpeg_thumbnail_size_str[1]);
    }

    if (cm.exists(ANDROID_JPEG_THUMBNAIL_QUALITY)) {
        int32_t jpeg_thumbnail_quality = cm.find(ANDROID_JPEG_THUMBNAIL_QUALITY).data.u8[0];
        char jpeg_thumbnail_quality_str[4];
        snprintf(jpeg_thumbnail_quality_str, sizeof(jpeg_thumbnail_quality_str), "%d", jpeg_thumbnail_quality);
        current_params.set("jpeg-thumbnail-quality", jpeg_thumbnail_quality_str);
    }

    if (cm.exists(ANDROID_JPEG_QUALITY)) {
        int32_t jpeg_quality = cm.find(ANDROID_JPEG_QUALITY).data.u8[0];
        char jpeg_quality_str[4];
        snprintf(jpeg_quality_str, sizeof(jpeg_quality_str), "%d", jpeg_quality);
        current_params.set("jpeg-quality", jpeg_quality_str);
    }

    /* The Samsung HAL1 implementation derives the EXIF orientation from
     * the "rotation" parameter.  Without forwarding
     * ANDROID_JPEG_ORIENTATION every JPEG is written with rotation=0, so
     * portrait shots keep the sensor's landscape orientation and appear
     * rotated by 90 degrees. */
    if (cm.exists(ANDROID_JPEG_ORIENTATION)) {
        int32_t jpeg_orientation = cm.find(ANDROID_JPEG_ORIENTATION).data.i32[0];

        if (jpeg_orientation >= 0 && jpeg_orientation < 360 &&
                jpeg_orientation % 90 == 0) {
            char jpeg_orientation_str[4];
            snprintf(jpeg_orientation_str, sizeof(jpeg_orientation_str),
                     "%d", jpeg_orientation);
            current_params.set("rotation", jpeg_orientation_str);
        }
    }

    if (cm.exists(ANDROID_LENS_FOCUS_DISTANCE) &&
        manual_focus == true) {
        float focus_distance = cm.find(ANDROID_LENS_FOCUS_DISTANCE).data.f[0];
        char focus_distance_str[16];

        /* Only reachable when focus-mode-values contains "manual"; see
         * the AF_MODE_OFF handling above. */
        current_params.set("focus-mode", "manual");
        snprintf(focus_distance_str, sizeof(focus_distance_str), "%.1f", focus_distance);
        current_params.set("manual-focus-pos-type", "3");
        current_params.set("manual-focus-position", focus_distance);

        trigger_af = true;
    }

    if (trigger_af)
        HAL1_CALL(hal1_device, cancel_auto_focus);

    {
        /* Flatten once; reuse for compare, set and the prev-params copy. */
        String8 flat = current_params.flatten();
        String8 prev_flat = previous_params.flatten();
        /* String8::string() is private in modern libutils; c_str() is
         * the public accessor. */
        if (strcmp(flat.c_str(), prev_flat.c_str()) != 0)
            HAL1_CALL(hal1_device, set_parameters, flat);
    }
    previous_params = current_params;

    if (trigger_af)
        HAL1_CALL(hal1_device, auto_focus);

    {
        uint8_t af_state = adapter->focus_state.load(std::memory_order_acquire);
        cm.update(ANDROID_CONTROL_AF_STATE, &af_state, 1);
    }

    /* Only trigger a HAL1 still capture when the request actually has a
     * BLOB output.  With YUV-only still-capture requests the JPEG would
     * never be consumed and the HAL1 callback thread would block forever
     * waiting for the framework to pick it up. */
    bool has_blob_output = false;
    for (uint32_t i = 0; i < request->num_output_buffers; ++i)
        if (request->output_buffers[i].stream->format == HAL_PIXEL_FORMAT_BLOB)
            has_blob_output = true;

    bool still_capture_triggered = false;
    /* A request may have both preview and video outputs; they must all be
     * filled from the same HAL1 frame, so only wait once per request. */
    bool frame_acquired = false;

    if (cm.exists(ANDROID_CONTROL_CAPTURE_INTENT)) {
        capture_intent = cm.find(ANDROID_CONTROL_CAPTURE_INTENT).data.u8[0];

        if (capture_intent == ANDROID_CONTROL_CAPTURE_INTENT_STILL_CAPTURE &&
                has_blob_output) {
            HAL1_CALL(hal1_device, enable_msg_type, CAMERA_MSG_COMPRESSED_IMAGE);
            HAL1_CALL(hal1_device, take_picture);
            still_capture_triggered = true;
        }
    }

    /* Ignore input buffer */
    if (request->input_buffer)
        request->input_buffer->release_fence = -1;

    Vector<camera3_stream_buffer> buffers;
    buffers.setCapacity(request->num_output_buffers);
    bool request_failed = false;
    uint32_t buffers_locked = 0;

    for (uint32_t i = 0; i < request->num_output_buffers; ++i) {
        const camera3_stream_buffer_t& output_buffer = request->output_buffers[i];
        const Rect rect((int)output_buffer.stream->width, (int)output_buffer.stream->height);

        sp<Fence> acquire_fence = new Fence(output_buffer.acquire_fence);
        e = acquire_fence->wait(1000);
        if (e == TIMED_OUT) {
            ALOGE("buffer %p  frame %-4u  Wait on acquire fence timed out",
                  output_buffer.buffer, request->frame_number);
        }

        uint8_t *buf = NULL;
        android_ycbcr ycbcr;
        bool yuv_output = false;
        const int out_format = output_buffer.stream->format;

        /* YUV_420_888-family buffers must be locked through lockYCbCr():
         * gralloc_lock() rejects framework YCbCr_420_888 handles, and
         * IMPLEMENTATION_DEFINED resolves to the native multi-planar NV21M
         * layout whose chroma plane is not reachable through the single
         * pointer returned by lock(). */
        if (out_format == HAL_PIXEL_FORMAT_YCbCr_420_888 ||
            out_format == HAL_PIXEL_FORMAT_IMPLEMENTATION_DEFINED ||
            out_format == HAL_PIXEL_FORMAT_YCrCb_420_SP ||
            out_format == HAL_PIXEL_FORMAT_EXYNOS_NV12M) {
            status_t lock_res = GraphicBufferMapper::get().lockYCbCr(
                    *output_buffer.buffer, GRALLOC_USAGE_SW_WRITE_OFTEN,
                    rect, &ycbcr);
            if (lock_res != NO_ERROR) {
                ALOGE("failed to lock YUV output buffer %p (frame %u): %d",
                      output_buffer.buffer, request->frame_number, lock_res);
                request_failed = true;
                break;
            }
            yuv_output = true;
        } else {
            status_t lock_res = GraphicBufferMapper::get().lock(
                    *output_buffer.buffer, GRALLOC_USAGE_SW_WRITE_OFTEN,
                    rect, (void **)&buf);
            if (lock_res != NO_ERROR || !buf) {
                ALOGE("failed to lock output buffer %p (frame %u): %d",
                      output_buffer.buffer, request->frame_number, lock_res);
                request_failed = true;
                break;
            }
        }
        buffers_locked++;

        if (out_format == HAL_PIXEL_FORMAT_BLOB) {
            if (!wait_for(&adapter->jpeg_size, JPEG_CAPTURE_TIMEOUT_MS)) {
                ALOGE("frame %u: timed out waiting for JPEG from HAL1",
                      request->frame_number);
                request_failed = true;
                break;
            }
            /*
             * For a BLOB stream, the framework sizes the gralloc buffer to
             * the calculated JPEG buffer size and reads the camera3_jpeg_blob
             * footer from the END of that buffer.  The Camera3 stream
             * width/height are the JPEG *image* dimensions, not the buffer
             * size, so use the gralloc handle to get the real buffer width.
             */
            int jpeg_buffer_size = get_gralloc_buffer_width(*output_buffer.buffer);
            int jpeg_size = adapter->jpeg_size.load(std::memory_order_acquire);

            if (jpeg_buffer_size <= 0) {
                ALOGE("HAL3on1: cannot determine BLOB buffer size (gralloc magic mismatch)");
                adapter->jpeg_size = 0;
                request_failed = true;
                break;
            }

            if (jpeg_size > 0 &&
                    jpeg_size + (int)sizeof(camera3_jpeg_blob_t) <= jpeg_buffer_size) {
                {
                    Mutex::Autolock lock(hal1_buffer_lock);
                    memcpy(buf, adapter->jpeg, jpeg_size);
                }

                camera3_jpeg_blob_t jpegBlob;
                jpegBlob.jpeg_blob_id = CAMERA3_JPEG_BLOB_ID;
                jpegBlob.jpeg_size = (uint32_t)jpeg_size;

                memcpy((uint8_t *)buf + jpeg_buffer_size - sizeof(camera3_jpeg_blob_t),
                       &jpegBlob, sizeof(camera3_jpeg_blob_t));
            } else {
                /* Never submit a BLOB with indeterminate contents as OK:
                 * the framework would hand a corrupt JPEG to the app. */
                ALOGE("HAL3on1: JPEG (%d bytes) does not fit in %d byte BLOB buffer",
                      jpeg_size, jpeg_buffer_size);
                adapter->jpeg_size = 0;
                request_failed = true;
                break;
            }

            adapter->jpeg_size = 0;

            HAL1_CALL(hal1_device, disable_msg_type, CAMERA_MSG_COMPRESSED_IMAGE);

            /* HAL1 may stop preview when take_picture() is called.
             * Restart it if no frame arrives; a no-op on Exynos, which
             * keeps preview running. */
            restart_preview_if_needed(adapter, hal1_device, "still capture");
        } else {
            /* HAL1 stops preview when take_picture() is called, so a
             * still-capture request cannot wait for a fresh frame for its
             * preview output.  Use the last viewfinder frame instead.  For
             * ordinary preview/video requests, acquire one frame per
             * request and share it across all non-BLOB outputs. */
            if (!still_capture_triggered && !frame_acquired) {
                if (!wait_for(&adapter->preview_frame_ready, PREVIEW_FRAME_TIMEOUT_MS)) {
                    ALOGE("frame %u: timed out waiting for HAL1 preview frame",
                          request->frame_number);
                    request_failed = true;
                    break;
                }
                /* Clear before consuming so the next request's wait_for()
                 * blocks until HAL1 delivers the *next* frame. */
                adapter->preview_frame_ready = 0;
                frame_acquired = true;
            } else if (still_capture_triggered &&
                       !adapter->preview_frame_valid.load(std::memory_order_acquire)) {
                ALOGE("frame %u: no preview frame available for still capture",
                      request->frame_number);
                request_failed = true;
                break;
            }

            // Crop yuv buffer for streams smaller than preview.
            // Serialize against the HAL1 callback overwriting adapter->buffer.
            Mutex::Autolock buffer_lock(hal1_buffer_lock);
            int crop_x, crop_y;
            yuv420sp_buffer *crop_buf = NULL;

            if (yuv_output) {
                /* YUV_420_888 / IMPLEMENTATION_DEFINED / YCrCb_420_SP:
                 * write through the plane layout returned by lockYCbCr().
                 * Guard against a HAL1 preview size that differs from the
                 * configured stream size. */
                int src_w = adapter->stream_width;
                int src_h = adapter->stream_height;
                size_t src_size = (size_t)adapter->buffer_size;

                if (src_w > 0 && src_h > 0 &&
                        (size_t)src_w * (size_t)src_h * 3 / 2 > src_size)
                    src_h = (int)((size_t)src_size * 2 / ((size_t)src_w * 3)) & ~1;

                copy_nv21_to_yuv420_888(adapter->buffer, src_w, src_h,
                        output_buffer.stream->width,
                        output_buffer.stream->height, ycbcr);
            } else if (output_buffer.stream->width < adapter->stream_width ||
                       output_buffer.stream->height < adapter->stream_height) {
                get_crop_point(adapter->stream_width, adapter->stream_height,
                    output_buffer.stream->width, output_buffer.stream->height, &crop_x, &crop_y);

                crop_buf = yuv420sp_crop(adapter->buffer, adapter->stream_width, adapter->stream_height,
                    crop_x, crop_y, output_buffer.stream->width, output_buffer.stream->height);

                if (crop_buf) {
                    memcpy(buf, crop_buf->data, crop_buf->size);
                    free(crop_buf->data);
                    free(crop_buf);
                } else {
                    ALOGE("Failed to crop frame for stream %p\n", output_buffer.stream);
                    request_failed = true;
                    break;
                }
            } else {
                /* Full-size copy; clamp to the destination capacity. */
                size_t dst_capacity = (size_t)output_buffer.stream->width *
                        (size_t)output_buffer.stream->height * 3 / 2;
                size_t copy_len = (size_t)adapter->buffer_size;

                if (copy_len > dst_capacity)
                    copy_len = dst_capacity;

                memcpy(buf, adapter->buffer, copy_len);
            }
        }
    }

    if (request_failed) {
        adapter->jpeg_size = 0;
        /* If take_picture() was issued, HAL1 may have stopped the
         * preview; restart it or every subsequent request would time out. */
        if (still_capture_triggered)
            restart_preview_if_needed(adapter, hal1_device,
                                      "failed still capture");

        /* Unlock the buffers we locked; the framework reclaims them
         * after CAMERA3_MSG_ERROR / ERROR_REQUEST. */
        for (uint32_t i = 0; i < buffers_locked; ++i)
            GraphicBufferMapper::get().unlock(*request->output_buffers[i].buffer);

        camera3_notify_msg_t errorMsg;
        memset(&errorMsg, 0, sizeof(errorMsg));
        errorMsg.type = CAMERA3_MSG_ERROR;
        errorMsg.message.error.frame_number = request->frame_number;
        errorMsg.message.error.error_code = CAMERA3_MSG_ERROR_REQUEST;
        adapter->callback_ops->notify(adapter->callback_ops, &errorMsg);

        return NO_ERROR;
    }

    /*  Unlocking all buffers in separate loop allows to copy data from
        already processed buffer to not yet processed one */
    for (size_t i = 0; i < request->num_output_buffers; ++i) {
        const camera3_stream_buffer_t& output_buffer = request->output_buffers[i];

        GraphicBufferMapper::get().unlock(*output_buffer.buffer);
        buffers.push_back(output_buffer);
        buffers.editTop().acquire_fence = -1;
        buffers.editTop().release_fence = -1;
        buffers.editTop().status = CAMERA3_BUFFER_STATUS_OK;
    }

    auto timestamp = systemTime();
    int64_t sensor_timestamp = timestamp;
    int64_t sync_frame_number = request->frame_number;

    camera3_notify_msg_t msg;
    msg.type = CAMERA3_MSG_SHUTTER;
    msg.message.shutter.frame_number = sync_frame_number;
    msg.message.shutter.timestamp = timestamp;
    adapter->callback_ops->notify(adapter->callback_ops, &msg);

    cm.update(ANDROID_SENSOR_TIMESTAMP, &sensor_timestamp, 1);
    cm.update(ANDROID_SYNC_FRAME_NUMBER, &sync_frame_number, 1);

    auto result = cm.getAndLock();
    camera3_capture_result capture_result;
    capture_result.frame_number = sync_frame_number;
    capture_result.result = result;
    capture_result.num_output_buffers = buffers.size();
    capture_result.output_buffers = buffers.array();
    capture_result.input_buffer = NULL;
    capture_result.partial_result = 1;

    adapter->callback_ops->process_capture_result(adapter->callback_ops, &capture_result);
    cm.unlock(result);

    return NO_ERROR;
}

static void camera3_dump(const struct camera3_device *dev, int fd)
{
    adapter_camera3_device_t *adapter = (adapter_camera3_device_t *)dev;
    char buf[256];

    if (!adapter)
        return;

    int cam = (adapter->camera_id >= 0) ? adapter->camera_id : current_camera_id;
    // Snapshot dimensions under lock for consistent dump
    int w, h;
    {
        Mutex::Autolock l(hal1_buffer_lock);
        w = adapter->stream_width;
        h = adapter->stream_height;
    }
    int len = snprintf(buf, sizeof(buf),
            "gts2 camera hal3on1 adapter: cam=%d stream=%dx%d buffer_capacity=%d jpeg_capacity=%d flushed=%d\n",
            cam_index(cam), w, h,
            adapter->buffer_capacity, adapter->jpeg_capacity, adapter->flushed.load());
    if (len > 0) {
        if ((size_t)len >= sizeof(buf))
            len = sizeof(buf) - 1;
        ssize_t ret = write(fd, buf, (size_t)len);
        (void)ret;
    }
}

static int camera3_flush(const struct camera3_device *dev)
{
    adapter_camera3_device_t *adapter = (adapter_camera3_device_t *)dev;

    if (!adapter || !adapter->hal1_device)
        return -ENODEV;

    HAL1_CALL(adapter->hal1_device, cancel_picture);
    HAL1_CALL(adapter->hal1_device, stop_preview);

    /* Tell the request path to fail fast until the next configure_streams(). */
    adapter->flushed = true;

    return NO_ERROR;
}

static camera3_device_ops_t camera3_ops = {
    .initialize = camera3_initialize,
    .configure_streams = camera3_configure_streams,
    .register_stream_buffers = NULL,
    .construct_default_request_settings = camera3_construct_default_request_settings,
    .process_capture_request = camera3_process_capture_request,
    .get_metadata_vendor_tag_ops = NULL,
    .dump = camera3_dump,
    .flush = camera3_flush,
};

static int camera_device_open(const hw_module_t *module, const char *id, hw_device_t **device)
{
    int camera_id = atoi(id);

    if (camera_id < 0 || camera_id >= NELEM(camera_adapters)) {
        ALOGE("invalid camera id %d", camera_id);
        return -EINVAL;
    }

    if (get_legacy_module())
        return -EINVAL;

    // gts2 tablets (gts28ltexx/wifi, gts210 variants) have no torch LED.
    // Skip sysfs/HAL1 torch handling entirely; keep stub for framework
    // compatibility but do not touch hardware.
    // (If a future variant has flash, re-enable via use_sysfs_torch.)
    if (torch_in_use) {
        torch_in_use = false;
        if (torch_hal1_device) {
            torch_hal1_device->common.close((hw_device_t*)torch_hal1_device);
            torch_hal1_device = nullptr;
        }
    }

    camera_device_t *hal1_device;
    int ret = hal1_module->common.methods->open(&hal1_module->common, id, (hw_device_t **)&hal1_device);
    if (ret != 0) {
        ALOGE("Failed to open HAL1 device");
        return ret;
    }

    adapter_camera3_device_t *adapter = (adapter_camera3_device_t *)malloc(sizeof(adapter_camera3_device_t));
    if (!adapter) {
        ALOGE("Failed to allocate memory for adapter_camera3_device_t");
        hal1_device->common.close((hw_device_t *)hal1_device);
        return -ENOMEM;
    }

    /* NOTE: no memset() here - the struct contains std::atomics, which
     * are not safely zero-initializable via memset. */
    adapter->base.common.tag = HARDWARE_DEVICE_TAG;
    adapter->base.common.version = device_api_version;
    adapter->base.common.module = (hw_module_t *)module;
    adapter->base.common.close = camera3_close;
    adapter->base.ops = &camera3_ops;
    adapter->hal1_device = hal1_device;
    adapter->callback_ops = NULL;
    adapter->camera_id = camera_id;
    adapter->focus_state = 0;
    adapter->buffer_size = 0;
    adapter->jpeg_size = 0;
    adapter->buffer = NULL;
    adapter->jpeg = NULL;
    adapter->preview_frame_ready = 0;
    adapter->stream_width = 0;
    adapter->stream_height = 0;
    adapter->buffer_capacity = 0;
    adapter->jpeg_capacity = 0;
    adapter->preview_frame_valid = false;
    adapter->flushed = false;
    current_camera_id = camera_id; // legacy global, keep for dump fallback
    camera_adapters[camera_id] = adapter;
    *device = &adapter->base.common;

    return NO_ERROR;
}

/*
 * HAL3on1 Adapter module
 */
static int get_number_of_cameras(void)
{
    if (get_legacy_module())
        return -EINVAL;

    return hal1_module->get_number_of_cameras();
}

static void camera_convert_parameters(int camera_id, const char *settings, CameraMetadata *metadata)
{
    CameraParameters params;
    params.unflatten(String8(settings));
    char *token = NULL;

    static const camera_metadata_rational control_ae_compensation_step = {1, 3};
    metadata->update(ANDROID_CONTROL_AE_COMPENSATION_STEP, &control_ae_compensation_step, 1);

    int32_t control_ae_compensation_range[2] = { 0, 0 };
    const char* min_aec_str = params.get("min-exposure-compensation");
    if (min_aec_str)
        control_ae_compensation_range[0] = atoi(min_aec_str);
    else
        control_ae_compensation_range[0] = 0;

    const char* max_aec_str = params.get("max-exposure-compensation");
    if (max_aec_str)
        control_ae_compensation_range[1] = atoi(max_aec_str);
    else
        control_ae_compensation_range[1] = 0;

    metadata->update(ANDROID_CONTROL_AE_COMPENSATION_RANGE, control_ae_compensation_range,
                     NELEM(control_ae_compensation_range));

    int32_t scalar_formats[] = {
        ANDROID_SCALER_AVAILABLE_FORMATS_YCrCb_420_SP,
        ANDROID_SCALER_AVAILABLE_FORMATS_BLOB,
        ANDROID_SCALER_AVAILABLE_FORMATS_IMPLEMENTATION_DEFINED,
        ANDROID_SCALER_AVAILABLE_FORMATS_YCbCr_420_888,
    };
    size_t scalar_formats_count = sizeof(scalar_formats) / sizeof(int32_t);
    metadata->update(ANDROID_SCALER_AVAILABLE_FORMATS,
                     scalar_formats,
                     scalar_formats_count);

    const char* antibanding_mode_values = params.get("antibanding-values");
    char ab_modes[128];
    if (antibanding_mode_values)
        strlcpy(ab_modes, antibanding_mode_values, sizeof(ab_modes));
    else
        strcpy(ab_modes, "auto");
    token = strtok(ab_modes, ",");

    int antibanding_counter = 0;
    uint8_t available_antibanding_modes[4] = {};

    while (token != NULL) {
        if (!strcmp(token, "off"))
            available_antibanding_modes[antibanding_counter] = ANDROID_CONTROL_AE_ANTIBANDING_MODE_OFF;
        if (!strcmp(token, "auto"))
            available_antibanding_modes[antibanding_counter] = ANDROID_CONTROL_AE_ANTIBANDING_MODE_AUTO;
        if (!strcmp(token, "50hz"))
            available_antibanding_modes[antibanding_counter] = ANDROID_CONTROL_AE_ANTIBANDING_MODE_50HZ;
        if (!strcmp(token, "60hz"))
            available_antibanding_modes[antibanding_counter] = ANDROID_CONTROL_AE_ANTIBANDING_MODE_60HZ;

        if (available_antibanding_modes[antibanding_counter] ||
                (!strcmp(token, "none") || !strcmp(token, "off")))
            antibanding_counter++;

        token = strtok(NULL, ",");
    }

    metadata->update(ANDROID_CONTROL_AE_AVAILABLE_ANTIBANDING_MODES, available_antibanding_modes,
                     antibanding_counter > 0 ? antibanding_counter : 1);

    static const float min_focus_distance = 10.0;
    metadata->update(ANDROID_LENS_INFO_MINIMUM_FOCUS_DISTANCE, &min_focus_distance, 1);

    const char* focus_mode_values = params.get("focus-mode-values");
    char fm_modes[128];
    if (focus_mode_values)
        strlcpy(fm_modes, focus_mode_values, sizeof(fm_modes));
    else
        strcpy(fm_modes, "auto");
    token = strtok(fm_modes, ",");

    int fm_counter = 0;
    uint8_t avail_af_modes[6] = {};

    while (token != NULL) {
        if (!strcmp(token, "auto"))
            avail_af_modes[fm_counter] = ANDROID_CONTROL_AF_MODE_AUTO;
        if (!strcmp(token, "macro"))
            avail_af_modes[fm_counter] = ANDROID_CONTROL_AF_MODE_MACRO;
        if (!strcmp(token, "continuous-video"))
            avail_af_modes[fm_counter] = ANDROID_CONTROL_AF_MODE_CONTINUOUS_VIDEO;
        if (!strcmp(token, "continuous-picture"))
            avail_af_modes[fm_counter] = ANDROID_CONTROL_AF_MODE_CONTINUOUS_PICTURE;
        if (!strcmp(token, "edof"))
            avail_af_modes[fm_counter] = ANDROID_CONTROL_AF_MODE_EDOF;
        if (!strcmp(token, "manual")) {
            avail_af_modes[fm_counter] = ANDROID_CONTROL_AF_MODE_OFF;

            static const float min_focus_distance = 10.0;
            metadata->update(ANDROID_LENS_INFO_MINIMUM_FOCUS_DISTANCE, &min_focus_distance, 1);
        }

        if (avail_af_modes[fm_counter])
            fm_counter++;

        token = strtok(NULL, ",");
    }

    avail_af_modes[fm_counter] = ANDROID_CONTROL_AF_MODE_OFF;
    fm_counter++;

    metadata->update(ANDROID_CONTROL_AF_AVAILABLE_MODES, avail_af_modes, fm_counter);

    const char* manual_focus_modes = params.get("manual-focus-modes");
    uint8_t focus_distance_calibration = 0;

    if (manual_focus_modes)
        focus_distance_calibration = ANDROID_LENS_INFO_FOCUS_DISTANCE_CALIBRATION_CALIBRATED;

    metadata->update(ANDROID_LENS_INFO_FOCUS_DISTANCE_CALIBRATION, &focus_distance_calibration,
                     1);

    float focus_range[2] = { 10.0f, 0.1f };
    metadata->update(ANDROID_LENS_FOCUS_RANGE, focus_range,
                     2);

    const char* wb_values = params.get("whitebalance-values");
    char wb_modes[128];
    if (wb_values)
        strlcpy(wb_modes, wb_values, sizeof(wb_modes));
    else
        strcpy(wb_modes, "auto");
    token = strtok(wb_modes, ",");

    int wb_counter = 0;
    uint8_t available_awb_modes[9] = {};

    while (token != NULL) {
        if (!strcmp(token, "auto"))
            available_awb_modes[wb_counter] = ANDROID_CONTROL_AWB_MODE_AUTO;
        if (!strcmp(token, "incandescent"))
            available_awb_modes[wb_counter] = ANDROID_CONTROL_AWB_MODE_INCANDESCENT;
        if (!strcmp(token, "fluorescent"))
            available_awb_modes[wb_counter] = ANDROID_CONTROL_AWB_MODE_FLUORESCENT;
        if (!strcmp(token, "warm-fluorescent"))
            available_awb_modes[wb_counter] = ANDROID_CONTROL_AWB_MODE_WARM_FLUORESCENT;
        if (!strcmp(token, "daylight"))
            available_awb_modes[wb_counter] = ANDROID_CONTROL_AWB_MODE_DAYLIGHT;
        if (!strcmp(token, "cloudy-daylight"))
            available_awb_modes[wb_counter] = ANDROID_CONTROL_AWB_MODE_CLOUDY_DAYLIGHT;
        if (!strcmp(token, "twilight"))
            available_awb_modes[wb_counter] = ANDROID_CONTROL_AWB_MODE_TWILIGHT;
        if (!strcmp(token, "shade"))
            available_awb_modes[wb_counter] = ANDROID_CONTROL_AWB_MODE_SHADE;
        if (!strcmp(token, "manual"))
            available_awb_modes[wb_counter] = ANDROID_CONTROL_AWB_MODE_OFF;

        if (available_awb_modes[wb_counter])
            wb_counter++;

        token = strtok(NULL, ",");
    }

    metadata->update(ANDROID_CONTROL_AWB_AVAILABLE_MODES, available_awb_modes,
                     wb_counter);

    const char* scene_values = params.get("scene-mode-values");
    char scene_modes[256];
    if (scene_values)
        strlcpy(scene_modes, scene_values, sizeof(scene_modes));
    else
        strcpy(scene_modes, "auto");

    token = strtok(scene_modes, ",");

    int scene_counter = 0;
    uint8_t available_scene_modes[16] = {};

    while (token != NULL) {
        if (!strcmp(token, "landscape"))
            available_scene_modes[scene_counter] = ANDROID_CONTROL_SCENE_MODE_LANDSCAPE;
        if (!strcmp(token, "snow"))
            available_scene_modes[scene_counter] = ANDROID_CONTROL_SCENE_MODE_SNOW;
        if (!strcmp(token, "sunset"))
            available_scene_modes[scene_counter] = ANDROID_CONTROL_SCENE_MODE_SUNSET;
        if (!strcmp(token, "steadyphoto"))
            available_scene_modes[scene_counter] = ANDROID_CONTROL_SCENE_MODE_STEADYPHOTO;
        if (!strcmp(token, "party"))
            available_scene_modes[scene_counter] = ANDROID_CONTROL_SCENE_MODE_PARTY;
        if (!strcmp(token, "candelight"))
            available_scene_modes[scene_counter] = ANDROID_CONTROL_SCENE_MODE_CANDLELIGHT;
        if (!strcmp(token, "night-portrait"))
            available_scene_modes[scene_counter] = ANDROID_CONTROL_SCENE_MODE_NIGHT_PORTRAIT;
        if (!strcmp(token, "portrait"))
            available_scene_modes[scene_counter] = ANDROID_CONTROL_SCENE_MODE_PORTRAIT;
        if (!strcmp(token, "theatre"))
            available_scene_modes[scene_counter] = ANDROID_CONTROL_SCENE_MODE_THEATRE;
        if (!strcmp(token, "night"))
            available_scene_modes[scene_counter] = ANDROID_CONTROL_SCENE_MODE_NIGHT;
        if (!strcmp(token, "action"))
            available_scene_modes[scene_counter] = ANDROID_CONTROL_SCENE_MODE_ACTION;
        if (!strcmp(token, "beach"))
            available_scene_modes[scene_counter] = ANDROID_CONTROL_SCENE_MODE_BEACH;
        if (!strcmp(token, "fireworks"))
            available_scene_modes[scene_counter] = ANDROID_CONTROL_SCENE_MODE_FIREWORKS;
        if (!strcmp(token, "sports"))
            available_scene_modes[scene_counter] = ANDROID_CONTROL_SCENE_MODE_SPORTS;
        if (!strcmp(token, "face-priority"))
            available_scene_modes[scene_counter] = ANDROID_CONTROL_SCENE_MODE_FACE_PRIORITY;
        if (!strcmp(token, "barcode"))
            available_scene_modes[scene_counter] = ANDROID_CONTROL_SCENE_MODE_BARCODE;

        if (available_scene_modes[scene_counter])
            scene_counter++;

        token = strtok(NULL, ",");
    }

    metadata->update(ANDROID_CONTROL_AVAILABLE_SCENE_MODES, available_scene_modes,
                     scene_counter);

    uint8_t control_modes[] = {
        ANDROID_CONTROL_MODE_OFF,
        ANDROID_CONTROL_MODE_AUTO,
        ANDROID_CONTROL_MODE_USE_SCENE_MODE,
    };
    metadata->update(ANDROID_CONTROL_MODE, control_modes,
                     3);

    const char* effect_values = params.get("effect-values");
    char effect_modes[256];
    if (effect_values)
        strlcpy(effect_modes, effect_values, sizeof(effect_modes));
    else
        strcpy(effect_modes, "none");

    token = strtok(effect_modes, ",");

    int effect_counter = 0;
    uint8_t available_effect_modes[9] = {};

    while (token != NULL) {
        if (!strcmp(token, "none"))
            available_effect_modes[effect_counter] = ANDROID_CONTROL_EFFECT_MODE_OFF;
        if (!strcmp(token, "mono"))
            available_effect_modes[effect_counter] = ANDROID_CONTROL_EFFECT_MODE_MONO;
        if (!strcmp(token, "negative"))
            available_effect_modes[effect_counter] = ANDROID_CONTROL_EFFECT_MODE_NEGATIVE;
        if (!strcmp(token, "solarize"))
            available_effect_modes[effect_counter] = ANDROID_CONTROL_EFFECT_MODE_SOLARIZE;
        if (!strcmp(token, "sepia"))
            available_effect_modes[effect_counter] = ANDROID_CONTROL_EFFECT_MODE_SEPIA;
        if (!strcmp(token, "posterize"))
            available_effect_modes[effect_counter] = ANDROID_CONTROL_EFFECT_MODE_POSTERIZE;
        if (!strcmp(token, "whiteboard"))
            available_effect_modes[effect_counter] = ANDROID_CONTROL_EFFECT_MODE_WHITEBOARD;
        if (!strcmp(token, "blackboard"))
            available_effect_modes[effect_counter] = ANDROID_CONTROL_EFFECT_MODE_BLACKBOARD;
        if (!strcmp(token, "aqua"))
            available_effect_modes[effect_counter] = ANDROID_CONTROL_EFFECT_MODE_AQUA;

        if (available_effect_modes[effect_counter] ||
                (!strcmp(token, "none") || !strcmp(token, "off")))
            effect_counter++;

        token = strtok(NULL, ",");
    }

    metadata->update(ANDROID_CONTROL_AVAILABLE_EFFECTS, available_effect_modes,
                     effect_counter);

    const char* noise_reduction_supported = params.get("denoise");
    Vector<uint8_t> avail_noise_reduction_modes;
    avail_noise_reduction_modes.add(ANDROID_NOISE_REDUCTION_MODE_OFF);

    if (noise_reduction_supported)
        avail_noise_reduction_modes.add(ANDROID_NOISE_REDUCTION_MODE_FAST);

    metadata->update(ANDROID_NOISE_REDUCTION_AVAILABLE_NOISE_REDUCTION_MODES,
                     avail_noise_reduction_modes.array(),
                     avail_noise_reduction_modes.size());

    Vector<uint8_t> lens_shading_modes;
    lens_shading_modes.add(ANDROID_SHADING_MODE_OFF);

    const char* lens_shading = params.get("lensshade");
    if (lens_shading)
        lens_shading_modes.add(ANDROID_SHADING_MODE_FAST);

    metadata->update(ANDROID_SHADING_AVAILABLE_MODES, lens_shading_modes.array(),
            lens_shading_modes.size());

    uint8_t available_face_detect_modes[] = {
        ANDROID_STATISTICS_FACE_DETECT_MODE_OFF,
    };

    metadata->update(ANDROID_STATISTICS_INFO_AVAILABLE_FACE_DETECT_MODES,
                     available_face_detect_modes,
                     sizeof(available_face_detect_modes)/sizeof(available_face_detect_modes[0]));

    android::Vector<Size> preview_sizes;
    params.getSupportedPreviewSizes(preview_sizes);
    android::Vector<Size> picture_sizes;
    params.getSupportedPictureSizes(picture_sizes);
    android::Vector<Size> video_sizes;
    params.getSupportedVideoSizes(video_sizes);

    int sensor_width;
    int sensor_height;

    int32_t available_resolutions[MAX_SIZES_CNT * 2];
    size_t max_jpeg_size_sz = 0;

    int n = 0;
    for (size_t i = 0; i < picture_sizes.size() && n < MAX_SIZES_CNT * 2; i++) {
        available_resolutions[n] = picture_sizes[i].width;
        available_resolutions[n += 1] = picture_sizes[i].height;

        if (picture_sizes[i].width * picture_sizes[i].height > max_jpeg_size_sz) {
            sensor_width = picture_sizes[i].width;
            sensor_height = picture_sizes[i].height;
            max_jpeg_size_sz = picture_sizes[i].width * picture_sizes[i].height;
        }

        n++;
    }
    metadata->update(ANDROID_SCALER_AVAILABLE_PROCESSED_SIZES, available_resolutions, n);

    max_jpeg_size_sz = max_jpeg_size_sz * 3/2 + sizeof(camera3_jpeg_blob_t);

    int32_t max_jpeg_size = (int32_t)max_jpeg_size_sz;
    metadata->update(ANDROID_JPEG_MAX_SIZE,
                     &max_jpeg_size, 1);

    // Try to get full (raw) sensor size if available
    const char* sensor_size_str = params.get("raw-size");
    if (sensor_size_str)
        sscanf(sensor_size_str, "%dx%d", &sensor_width, &sensor_height);

    int32_t sensor_size[2] = {sensor_width, sensor_height};
    metadata->update(ANDROID_SENSOR_INFO_PIXEL_ARRAY_SIZE, sensor_size, 2);

    int32_t scaler_crop_region[4];
    scaler_crop_region[0] = 0;
    scaler_crop_region[1] = 0;
    scaler_crop_region[2] = sensor_width;
    scaler_crop_region[3] = sensor_height;
    metadata->update(ANDROID_SCALER_CROP_REGION, scaler_crop_region, 4);

    /* fake, but valid aspect ratio */
    const float sensor_info_physical_size[] = {
        5.0f,
        5.0f * (float)sensor_height / (float)sensor_width
    };
    metadata->update(ANDROID_SENSOR_INFO_PHYSICAL_SIZE, sensor_info_physical_size, NELEM(sensor_info_physical_size));

    int32_t active_array_size[] = {0, 0, sensor_width, sensor_height};
    metadata->update(ANDROID_SENSOR_INFO_ACTIVE_ARRAY_SIZE,
                     active_array_size, sizeof(active_array_size)/sizeof(active_array_size[0]));

    metadata->update(ANDROID_SCALER_AVAILABLE_RAW_SIZES, available_resolutions, n);

    const int32_t available_thumbnail_sizes[] = {0, 0,
                                                 176, 144,
                                                 320, 240,
                                                 432, 288,
                                                 480, 288,
                                                 512, 288,
                                                 512, 384
                                                };

    metadata->update(ANDROID_JPEG_AVAILABLE_THUMBNAIL_SIZES,
                     available_thumbnail_sizes,
                     sizeof(available_thumbnail_sizes)/sizeof(int32_t));

    const char* fps_ranges_str = params.get("preview-fps-range");

    int32_t available_fps_ranges[2] = {15, 30};
    if (fps_ranges_str) {
        int min_fps = 0;
        int max_fps = 0;
        sscanf(fps_ranges_str, "%d,%d", &min_fps, &max_fps);

        if (max_fps > 0) {
            available_fps_ranges[0] = min_fps / 1000;
            available_fps_ranges[1] = max_fps / 1000;
        }
    }

    metadata->update(ANDROID_CONTROL_AE_AVAILABLE_TARGET_FPS_RANGES,
                     available_fps_ranges, NELEM(available_fps_ranges));

    size_t max_stream_configs_size = (picture_sizes.size() + preview_sizes.size() + video_sizes.size()) * scalar_formats_count * 4;
    int32_t available_stream_configs[max_stream_configs_size];
    size_t idx = 0;

    for (size_t j = 0; j < scalar_formats_count; j++) {
        switch (scalar_formats[j]) {
        case HAL_PIXEL_FORMAT_BLOB:
            for (size_t i = 0; i < picture_sizes.size(); i++) {
                available_stream_configs[idx] = scalar_formats[j];
                available_stream_configs[idx+1] = picture_sizes[i].width;
                available_stream_configs[idx+2] = picture_sizes[i].height;
                available_stream_configs[idx+3] = ANDROID_SCALER_AVAILABLE_STREAM_CONFIGURATIONS_OUTPUT;
                idx+=4;
            }
            break;
        case HAL_PIXEL_FORMAT_IMPLEMENTATION_DEFINED:
        case HAL_PIXEL_FORMAT_YCrCb_420_SP:
            case HAL_PIXEL_FORMAT_YCbCr_420_888:
            for (size_t i = 0; i < preview_sizes.size(); i++) {
                available_stream_configs[idx] = scalar_formats[j];
                available_stream_configs[idx+1] = preview_sizes[i].width;
                available_stream_configs[idx+2] = preview_sizes[i].height;
                available_stream_configs[idx+3] = ANDROID_SCALER_AVAILABLE_STREAM_CONFIGURATIONS_OUTPUT;
                idx+=4;
            }
            break;
        }
    }

    metadata->update(ANDROID_SCALER_AVAILABLE_STREAM_CONFIGURATIONS,
                     available_stream_configs, idx);

    /* android.scaler.availableMinFrameDurations */
    int64_t available_min_durations[max_stream_configs_size];
    idx = 0;
    for (size_t j = 0; j < scalar_formats_count; j++) {
        switch (scalar_formats[j]) {
        default:
            for (size_t i = 0; i < preview_sizes.size(); i++) {
                available_min_durations[idx] = scalar_formats[j];
                available_min_durations[idx+1] = preview_sizes[i].width;
                available_min_durations[idx+2] = preview_sizes[i].height;
                available_min_durations[idx+3] = 33333333;
                idx+=4;
            }
            break;
        }
    }

    metadata->update(ANDROID_SCALER_AVAILABLE_MIN_FRAME_DURATIONS,
                     &available_min_durations[0], idx);

    /*available stall durations depend on the hw + sw and will be different for different devices */
    /*have to add for raw after implementation*/
    int32_t stall_formats[] = {HAL_PIXEL_FORMAT_BLOB};
    size_t stall_formats_count = sizeof(stall_formats)/sizeof(int32_t);

    size_t count = picture_sizes.size();
    size_t available_stall_size = count * 4;
    int64_t available_stall_durations[available_stall_size];
    idx = 0;

    for (uint32_t j = 0; j < stall_formats_count; j++) {
        if (stall_formats[j] == HAL_PIXEL_FORMAT_BLOB) {
            for (uint32_t i = 0; i < count; i++) {
                available_stall_durations[idx]   = stall_formats[j];
                available_stall_durations[idx+1] = picture_sizes[i].width;
                available_stall_durations[idx+2] = picture_sizes[i].height;
                available_stall_durations[idx+3] = 33333333;
                idx+=4;
            }
        }
    }

    metadata->update(ANDROID_SCALER_AVAILABLE_STALL_DURATIONS,
                     available_stall_durations,
                     idx);

    int32_t sensitivity_range[2];

    const char* min_iso_str = params.get("min-iso");
    if (min_iso_str)
        sensitivity_range[0] = atoi(min_iso_str);
    else
        sensitivity_range[0] = 0;

    const char* max_iso_str = params.get("max-iso");
    if (max_iso_str)
        sensitivity_range[1] = atoi(max_iso_str);
    else
        sensitivity_range[1] = 0;

    metadata->update(ANDROID_SENSOR_INFO_SENSITIVITY_RANGE, sensitivity_range,
                     sizeof(sensitivity_range) / sizeof(int32_t));

    int64_t exposure_time_range[2];

    if (properties.use_manual_exposure == true)
    {
        const char* min_exposure_time_str = params.get("min-exposure-time");
        if (min_exposure_time_str)
            exposure_time_range[0] = (int64_t)(atof(min_exposure_time_str) * 1000000.0);
        else
            exposure_time_range[0] = 0;

        const char* max_exposure_time_str = params.get("max-exposure-time");
        if (max_exposure_time_str)
            exposure_time_range[1] = (int64_t)(atof(max_exposure_time_str) * 1000000.0);
        else
            exposure_time_range[1] = 0;
    } else {
        exposure_time_range[0] = 0;
        exposure_time_range[1] = 0;
    }

    metadata->update(ANDROID_SENSOR_INFO_EXPOSURE_TIME_RANGE, exposure_time_range,
                     sizeof(exposure_time_range) / sizeof(int64_t));

    const char* flash_mode = params.get("flash-mode-values");

    uint8_t flash_available;
    if (flash_mode)
        flash_available = ANDROID_FLASH_INFO_AVAILABLE_TRUE;
    else
        flash_available = ANDROID_FLASH_INFO_AVAILABLE_FALSE;

    metadata->update(ANDROID_FLASH_INFO_AVAILABLE,
                     &flash_available, 1);

    uint8_t avail_leds = 0;
    metadata->update(ANDROID_LED_AVAILABLE_LEDS,
                     &avail_leds, 0);

    Vector<uint8_t> avail_ae_modes;
    avail_ae_modes.add(ANDROID_CONTROL_AE_MODE_ON);
    avail_ae_modes.add(ANDROID_CONTROL_AE_MODE_OFF);
    if (flash_mode) {
        avail_ae_modes.add(ANDROID_CONTROL_AE_MODE_ON_AUTO_FLASH);
        avail_ae_modes.add(ANDROID_CONTROL_AE_MODE_ON_ALWAYS_FLASH);
        const char* redeye = params.get("redeye-reduction");

        if (redeye)
            avail_ae_modes.add(ANDROID_CONTROL_AE_MODE_ON_AUTO_FLASH_REDEYE);
    }

    metadata->update(ANDROID_CONTROL_AE_AVAILABLE_MODES,
                     avail_ae_modes.array(),
                     avail_ae_modes.size());

    const char* focal_length_str = params.get("focal-length");
    float focal_length = 3.0;
    if (focal_length_str)
        sscanf(focal_length_str, "%f", &focal_length);

    metadata->update(ANDROID_LENS_INFO_AVAILABLE_FOCAL_LENGTHS,
                     &focal_length,
                     1);

    camera_metadata_rational exposure_compensation_step = {1, 3};
    const char* comp_step_str = params.get("exposure-compensation-step");
    if (comp_step_str) {
        double comp_step = atof(comp_step_str);
        if (comp_step > 0.0)
            exposure_compensation_step = {
                (int32_t)(comp_step * 1000 + 0.5), 1000
            };
    }

    metadata->update(ANDROID_CONTROL_AE_COMPENSATION_STEP,
                     &exposure_compensation_step, 1);

    const char* ae_lock_str = params.get("auto-exposure-lock-supported");
    uint8_t ae_lock_av = ANDROID_CONTROL_AE_LOCK_AVAILABLE_FALSE;
    if (ae_lock_str && !strcmp(ae_lock_str, "true"))
        ae_lock_av = ANDROID_CONTROL_AE_LOCK_AVAILABLE_TRUE;

    metadata->update(ANDROID_CONTROL_AE_LOCK_AVAILABLE, &ae_lock_av, 1);

    const char* awb_lock_str = params.get("auto-whitebalance-lock-supported");
    uint8_t awb_lock_av = ANDROID_CONTROL_AWB_LOCK_AVAILABLE_FALSE;
    if (awb_lock_str && !strcmp(awb_lock_str, "true"))
        awb_lock_av = ANDROID_CONTROL_AWB_LOCK_AVAILABLE_TRUE;

    metadata->update(ANDROID_CONTROL_AWB_LOCK_AVAILABLE, &awb_lock_av, 1);

    uint8_t available_vstab_modes[] = {ANDROID_CONTROL_VIDEO_STABILIZATION_MODE_OFF};
    metadata->update(ANDROID_CONTROL_AVAILABLE_VIDEO_STABILIZATION_MODES,
                     available_vstab_modes, NELEM(available_vstab_modes));

    // TODO: implement zoom properly
    const char* zoom_support_str = params.get("zoom-supported");
    float zoom_max = 1.0;

    if (zoom_support_str)
        zoom_max = 2.0f;

    metadata->update(ANDROID_SCALER_AVAILABLE_MAX_DIGITAL_ZOOM, &zoom_max, 1);

    uint8_t cropping_type = ANDROID_SCALER_CROPPING_TYPE_CENTER_ONLY;
    metadata->update(ANDROID_SCALER_CROPPING_TYPE, &cropping_type, 1);

    int32_t max_3a_regions[3] = {/*AE*/1,/*AWB*/ 0,/*AF*/ 1};
    metadata->update(ANDROID_CONTROL_MAX_REGIONS,
                     max_3a_regions, 3);

    uint8_t timestamp_source = ANDROID_SENSOR_INFO_TIMESTAMP_SOURCE_UNKNOWN;
    metadata->update(ANDROID_SENSOR_INFO_TIMESTAMP_SOURCE,
                     &timestamp_source, 1);

    int32_t max_input_streams = 0;
    metadata->update(ANDROID_REQUEST_MAX_NUM_INPUT_STREAMS,
                     &max_input_streams,
                     1);

    /* RAW, non-RAW reprocessing, non-RAW output.  We expose no RAW/input. */
    int32_t max_output_streams[3] = {0, 1, 3};
    metadata->update(ANDROID_REQUEST_MAX_NUM_OUTPUT_STREAMS,
                     max_output_streams, NELEM(max_output_streams));

    int64_t max_frame_duration = NSEC_PER_33MSEC;
    metadata->update(ANDROID_SENSOR_INFO_MAX_FRAME_DURATION,
                     &max_frame_duration, 1);

    int32_t io_format_map[] = {};
    metadata->update(ANDROID_SCALER_AVAILABLE_INPUT_OUTPUT_FORMATS_MAP,
                     io_format_map, 0);

    int32_t request_keys_basic[] = {
        ANDROID_CONTROL_AE_ANTIBANDING_MODE,
        ANDROID_CONTROL_AE_EXPOSURE_COMPENSATION,
        ANDROID_CONTROL_AE_LOCK,
        ANDROID_CONTROL_AE_MODE,
        ANDROID_CONTROL_AE_REGIONS,
        ANDROID_CONTROL_AE_TARGET_FPS_RANGE,
        ANDROID_CONTROL_AF_MODE,
        ANDROID_CONTROL_AF_REGIONS,
        ANDROID_CONTROL_AF_TRIGGER,
        ANDROID_CONTROL_AWB_LOCK,
        ANDROID_CONTROL_AWB_MODE,
        ANDROID_CONTROL_CAPTURE_INTENT,
        ANDROID_CONTROL_EFFECT_MODE,
        ANDROID_CONTROL_MODE,
        ANDROID_CONTROL_SCENE_MODE,
        ANDROID_CONTROL_VIDEO_STABILIZATION_MODE,
        ANDROID_FLASH_MODE,
        ANDROID_JPEG_ORIENTATION,
        ANDROID_JPEG_QUALITY,
        ANDROID_JPEG_THUMBNAIL_QUALITY,
        ANDROID_JPEG_THUMBNAIL_SIZE,
        //ANDROID_LENS_APERTURE,
        //ANDROID_LENS_FILTER_DENSITY,
        ANDROID_LENS_FOCAL_LENGTH,
        ANDROID_LENS_FOCUS_DISTANCE,
        //ANDROID_LENS_OPTICAL_STABILIZATION_MODE,
        ANDROID_NOISE_REDUCTION_MODE,
        ANDROID_REQUEST_ID,
        ANDROID_REQUEST_TYPE,
        ANDROID_SCALER_CROP_REGION,
        ANDROID_SENSOR_EXPOSURE_TIME,
        ANDROID_SENSOR_FRAME_DURATION,
        ANDROID_SENSOR_SENSITIVITY,
        ANDROID_SHADING_MODE,
    };

    size_t request_keys_cnt =
        sizeof(request_keys_basic)/sizeof(request_keys_basic[0]);
    Vector<int32_t> available_request_keys;
    available_request_keys.appendArray(request_keys_basic, request_keys_cnt);
    metadata->update(ANDROID_REQUEST_AVAILABLE_REQUEST_KEYS,
                     available_request_keys.array(), available_request_keys.size());

    int32_t result_keys_basic[] = {
        ANDROID_CONTROL_AE_MODE,
        ANDROID_CONTROL_AE_REGIONS,
        ANDROID_CONTROL_AE_STATE,
        ANDROID_CONTROL_AF_MODE,
        ANDROID_CONTROL_AF_REGIONS,
        ANDROID_CONTROL_AF_STATE,
        ANDROID_CONTROL_AWB_MODE,
        ANDROID_CONTROL_AWB_STATE,
        ANDROID_CONTROL_MODE,
        ANDROID_FLASH_MODE,
        ANDROID_FLASH_STATE,
        ANDROID_JPEG_QUALITY,
        ANDROID_JPEG_THUMBNAIL_QUALITY,
        ANDROID_JPEG_THUMBNAIL_SIZE,
        //ANDROID_LENS_APERTURE,
        //ANDROID_LENS_FILTER_DENSITY,
        ANDROID_LENS_FOCAL_LENGTH,
        ANDROID_LENS_FOCUS_DISTANCE,
        ANDROID_LENS_FOCUS_RANGE,
        //ANDROID_LENS_STATE,
        //ANDROID_LENS_OPTICAL_STABILIZATION_MODE,
        ANDROID_NOISE_REDUCTION_MODE,
        ANDROID_REQUEST_ID,
        ANDROID_SCALER_CROP_REGION,
        ANDROID_SHADING_MODE,
        ANDROID_SENSOR_EXPOSURE_TIME,
        ANDROID_SENSOR_FRAME_DURATION,
        ANDROID_SENSOR_SENSITIVITY,
        ANDROID_SENSOR_TIMESTAMP,
    };
    size_t result_keys_cnt =
        sizeof(result_keys_basic)/sizeof(result_keys_basic[0]);

    Vector<int32_t> available_result_keys;
    available_result_keys.appendArray(result_keys_basic, result_keys_cnt);
    metadata->update(ANDROID_REQUEST_AVAILABLE_RESULT_KEYS,
                     available_result_keys.array(), available_result_keys.size());

    int32_t available_characteristics_keys[] = {
        ANDROID_CONTROL_AE_AVAILABLE_ANTIBANDING_MODES,
        ANDROID_CONTROL_AE_AVAILABLE_MODES,
        ANDROID_CONTROL_AE_AVAILABLE_TARGET_FPS_RANGES,
        ANDROID_CONTROL_AE_COMPENSATION_RANGE,
        ANDROID_CONTROL_AE_COMPENSATION_STEP,
        ANDROID_CONTROL_AF_AVAILABLE_MODES,
        ANDROID_CONTROL_AVAILABLE_EFFECTS,
        ANDROID_CONTROL_AVAILABLE_MODES,
        ANDROID_SCALER_CROPPING_TYPE,
        ANDROID_SENSOR_INFO_TIMESTAMP_SOURCE,
        ANDROID_CONTROL_AVAILABLE_SCENE_MODES,
        ANDROID_CONTROL_AVAILABLE_VIDEO_STABILIZATION_MODES,
        ANDROID_CONTROL_AWB_AVAILABLE_MODES,
        ANDROID_CONTROL_MAX_REGIONS,
        ANDROID_FLASH_INFO_AVAILABLE,
        ANDROID_JPEG_AVAILABLE_THUMBNAIL_SIZES,
        ANDROID_JPEG_MAX_SIZE,
//      ANDROID_LENS_INFO_AVAILABLE_APERTURES,
        //   ANDROID_LENS_INFO_AVAILABLE_OPTICAL_STABILIZATION,
        ANDROID_LENS_INFO_MINIMUM_FOCUS_DISTANCE,
        //    ANDROID_LENS_INFO_SHADING_MAP_SIZE,
        ANDROID_LENS_INFO_FOCUS_DISTANCE_CALIBRATION,
        ANDROID_LENS_FACING,
        ANDROID_REQUEST_MAX_NUM_OUTPUT_STREAMS,
        ANDROID_REQUEST_MAX_NUM_INPUT_STREAMS,
        //     ANDROID_REQUEST_PIPELINE_MAX_DEPTH,
        ANDROID_REQUEST_AVAILABLE_CAPABILITIES,
        ANDROID_REQUEST_AVAILABLE_REQUEST_KEYS, ANDROID_REQUEST_AVAILABLE_RESULT_KEYS,
        ANDROID_REQUEST_AVAILABLE_CHARACTERISTICS_KEYS, //ANDROID_REQUEST_PARTIAL_RESULT_COUNT,
        ANDROID_SCALER_AVAILABLE_MAX_DIGITAL_ZOOM,
        ANDROID_SCALER_AVAILABLE_INPUT_OUTPUT_FORMATS_MAP,
        ANDROID_SCALER_AVAILABLE_STREAM_CONFIGURATIONS,
        /*ANDROID_SCALER_AVAILABLE_STALL_DURATIONS,*/
        ANDROID_SCALER_AVAILABLE_MIN_FRAME_DURATIONS,
        ANDROID_SENSOR_INFO_ACTIVE_ARRAY_SIZE,
        ANDROID_SENSOR_INFO_SENSITIVITY_RANGE,
        ANDROID_SENSOR_INFO_EXPOSURE_TIME_RANGE,
        ANDROID_SENSOR_INFO_MAX_FRAME_DURATION,
        ANDROID_SENSOR_INFO_PHYSICAL_SIZE,
        ANDROID_SENSOR_INFO_PIXEL_ARRAY_SIZE,
        ANDROID_SENSOR_ORIENTATION,
        ANDROID_NOISE_REDUCTION_AVAILABLE_NOISE_REDUCTION_MODES,
        ANDROID_SHADING_AVAILABLE_MODES,
        ANDROID_INFO_SUPPORTED_HARDWARE_LEVEL
    };
    metadata->update(ANDROID_REQUEST_AVAILABLE_CHARACTERISTICS_KEYS,
                     available_characteristics_keys,
                     sizeof(available_characteristics_keys)/sizeof(int32_t));
}

static int get_camera_info(int camera_id, struct camera_info *info)
{
    if (camera_id < 0 || camera_id >= NELEM(static_metadata))
        return -EINVAL;

    if (get_legacy_module())
        return -EINVAL;

    int ret = hal1_module->get_camera_info(camera_id, info);
    if (ret != 0)
        return ret;

    info->device_version = device_api_version;

    /* Serve repeat queries from the cache; rebuilding would leak the
     * previously released static metadata on every call. */
    if (static_parameters_initialized[camera_id]) {
        /* CameraMetadata does not implicitly convert to
         * camera_metadata_t*; hand out the cached buffer via
         * getAndLock()/unlock().  The unlock matters: non-const
         * find() (used for the sensor dimension reads below) refuses
         * to work on a locked CameraMetadata. */
        const camera_metadata_t *cached = static_metadata[camera_id].getAndLock();
        info->static_camera_characteristics = cached;
        static_metadata[camera_id].unlock(cached);
        return NO_ERROR;
    }

    camera_device_t *hal1_device;
    ret = hal1_module->common.methods->open(&hal1_module->common, !camera_id ? "0" : "1",
            (hw_device_t **)&hal1_device);
    if (ret != 0) {
        ALOGE("Failed to open HAL1 device");
        return ret;
    }

    CameraMetadata static_info;

    char *params = HAL1_CALL(hal1_device, get_parameters);

    hal1_device->common.close((hw_device_t*)hal1_device);

    camera_convert_parameters(camera_id, params, &static_info);

    Vector<uint8_t> available_capabilities;
    available_capabilities.add(ANDROID_REQUEST_AVAILABLE_CAPABILITIES_BACKWARD_COMPATIBLE);

    static_info.update(ANDROID_REQUEST_AVAILABLE_CAPABILITIES,
                      available_capabilities.array(),
                      available_capabilities.size());

    uint8_t supportedHardwareLevel = ANDROID_INFO_SUPPORTED_HARDWARE_LEVEL_LEGACY;
    if (properties.use_limited_level)
        supportedHardwareLevel = ANDROID_INFO_SUPPORTED_HARDWARE_LEVEL_LIMITED;

    static_info.update(ANDROID_INFO_SUPPORTED_HARDWARE_LEVEL, &supportedHardwareLevel, 1);

    int32_t sensor_orientation = info->orientation;
    static_info.update(ANDROID_SENSOR_ORIENTATION, &sensor_orientation, 1);

    uint8_t facing = (info->facing == CAMERA_FACING_BACK) ? ANDROID_LENS_FACING_BACK : ANDROID_LENS_FACING_FRONT;
    static_info.update(ANDROID_LENS_FACING, &facing, 1);

    info->static_camera_characteristics = static_info.release();

    static_metadata[camera_id] = info->static_camera_characteristics;
    default_parameters[camera_id].unflatten(String8(params));
    static_parameters_initialized[camera_id] = true;

    free(params);

    return NO_ERROR;
}

static int set_callbacks(const camera_module_callbacks_t *callbacks)
{
    adapter_callbacks.hal3_callbacks = callbacks;

    return NO_ERROR;
}

static int sysfs_torch_mode(const char* /*camera_id*/, bool /*enabled*/)
{
    // gts2 tablets have no torch/flash LED; report not available
    return -ENOSYS;
}

static int hal1_torch_mode(const char* /*camera_id*/, bool /*enabled*/)
{
    // No torch on this device family
    return -ENOSYS;
}

static int set_torch_mode(const char* camera_id, bool enabled)
{
    Mutex::Autolock lock(hal3on1_lock);
    (void)enabled;
    // All gts2 variants (gts28ltexx/wifi, gts210ltexx/wifi) have no flash.
    // Advertise NOT_AVAILABLE so the framework does not retry.
    if (adapter_callbacks.hal3_callbacks)
        adapter_callbacks.hal3_callbacks->torch_mode_status_change(
            adapter_callbacks.hal3_callbacks, camera_id,
            TORCH_MODE_STATUS_NOT_AVAILABLE);
    return -ENOSYS;
}

static int init()
{
    char value[PROPERTY_VALUE_MAX];
    property_get("persist.camera.hal3on1.use_memfd", value, "0");
    if (atoi(value) == 1) {
        ALOGI("HAL3on1: using memfd_create as shared memory");
        properties.use_memfd = true;
    }

    property_get("persist.camera.hal3on1.use_limited_level", value, "0");
    if (atoi(value) == 1) {
        ALOGI("HAL3on1: using hardware support level LIMITED");
        properties.use_limited_level = true;
    }

    property_get("persist.camera.hal3on1.use_sysfs_torch", value, "0");
    if (atoi(value) == 1) {
        // gts2 tablets have no torch; flag kept for compatibility but ignored
        ALOGW("HAL3on1: use_sysfs_torch requested but device has no flash, ignoring");
        properties.use_sysfs_torch = true;
    }

    property_get("persist.camera.hal3on1.use_manual_exposure", value, "0");
    if (atoi(value) == 1) {
        ALOGI("HAL3on1: DANGEROUS: manual exposure control will crash Camera HAL after snapshot!");
        properties.use_manual_exposure = true;
    }

    return NO_ERROR;
}

static struct hw_module_methods_t camera_module_methods = {
    .open = camera_device_open,
};

static camera_module_t camera3_module = {
    .common = {
        .tag = HARDWARE_MODULE_TAG,
        .module_api_version = CAMERA_MODULE_API_VERSION_2_4,
        .hal_api_version = HARDWARE_HAL_API_VERSION,
        .id = CAMERA_HARDWARE_MODULE_ID,
        .name = "Camera HAL3on1 Adapter",
        .author = "acroreiser",
        .methods = &camera_module_methods,
        .dso = NULL,
        .reserved = {0},
    },
    .get_number_of_cameras = get_number_of_cameras,
    .get_camera_info = get_camera_info,
    .set_callbacks = set_callbacks,
    .get_vendor_tag_ops = NULL,
    .open_legacy = NULL,
    .set_torch_mode = set_torch_mode,
    .init = init,
};

camera_module_t HAL_MODULE_INFO_SYM = camera3_module;
