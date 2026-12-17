HAL3ON1_PATH := $(call my-dir)

include $(CLEAR_VARS)

LOCAL_PATH := $(HAL3ON1_PATH)
LOCAL_C_INCLUDES := \
    system/media/camera/include \
    frameworks/native/include \
    external/libyuv/include

LOCAL_SRC_FILES := \
    HAL3on1-adapter.cpp

LOCAL_SHARED_LIBRARIES := \
    libhardware \
    liblog \
    libutils \
    libcutils \
    libbase \
    libhidltransport \
    libcamera_metadata \
    libgui_vendor \
    libui \
    android.hidl.token@1.0-utils \
    android.hardware.graphics.bufferqueue@1.0 \
    libbinder \
    libjpeg

LOCAL_STATIC_LIBRARIES := \
    android.hardware.camera.common-helper \
    libarect \
    libyuv_static

# NOTE: the correct variable is LOCAL_CPPFLAGS - LOCAL_CPP_FLAGS is not a
# recognized build variable, so the -DLOG_NDEBUG used to be silently dropped
# and all ALOGV logging stayed compiled in.
LOCAL_CPPFLAGS += -DLOG_NDEBUG

LOCAL_HEADER_LIBRARIES := libnativebase_headers
LOCAL_MODULE_RELATIVE_PATH := hw
# Install as camera.universal5433.so: hw_get_module("camera") resolves the
# variant from ro.hardware first, which is "universal5433" on these devices
# (androidboot.hardware=universal5433), and only then falls back to
# ro.board.platform ("exynos5").  The name that always wins must belong to
# the adapter; the Samsung HAL1 blob lives at camera.legacy.universal5433.so
# and is loaded explicitly via hw_get_module_by_class("camera", "legacy")
# in get_legacy_module().  Do NOT use camera.$(TARGET_BOARD_PLATFORM) here -
# that only wins when camera.universal5433.so is absent, and a stray blob
# install under that name would silently shadow the adapter.
LOCAL_MODULE := camera.universal5433
LOCAL_MODULE_TAGS := optional
LOCAL_32_BIT_ONLY := true
LOCAL_PROPRIETARY_MODULE := true

include $(BUILD_SHARED_LIBRARY)
