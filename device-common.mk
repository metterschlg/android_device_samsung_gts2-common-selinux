LOCAL_PATH := device/samsung/gts2-common

PRODUCT_CHARACTERISTICS := tablet

# API
#error: found duplicate sysprop assignments:
#ro.vndk.version=current
#ro.vndk.version=34
#PRODUCT_PROPERTY_OVERRIDES += \
#    ro.vndk.version=current

# APN Definitions - override incomplete/broken lineageos version with Samsung version
PRODUCT_COPY_FILES += \
    $(LOCAL_PATH)/configs/telephony/apns-conf.xml:$(TARGET_COPY_OUT_PRODUCT)/etc/apns-conf.xml \
    $(LOCAL_PATH)/configs/telephony/spn-conf.xml:$(TARGET_COPY_OUT_PRODUCT)/etc/spn-conf.xml

# Audio
PRODUCT_PACKAGES += \
    android.hardware.audio.service \
    android.hardware.bluetooth.audio@2.0-impl \
    audio.bluetooth.default \
    android.hardware.audio@7.1-impl \
    android.hardware.audio.effect@7.0-impl \
    audio.primary.universal5433 \
    audio.r_submix.default \
    audio.usb.default \
    libtinycompress \
    libcsc
#   libseirenhw \

	
PRODUCT_COPY_FILES += \
    $(LOCAL_PATH)/configs/audio/audio_effects.xml:$(TARGET_COPY_OUT_VENDOR)/etc/audio_effects.xml \
    $(LOCAL_PATH)/configs/audio/audio_policy.conf:$(TARGET_COPY_OUT_VENDOR)/etc/audio_policy.conf \
    $(LOCAL_PATH)/configs/audio/audio_policy_configuration.xml:$(TARGET_COPY_OUT_VENDOR)/etc/audio_policy_configuration.xml \
    frameworks/av/services/audiopolicy/config/a2dp_in_audio_policy_configuration_7_0.xml:$(TARGET_COPY_OUT_VENDOR)/etc/a2dp_in_audio_policy_configuration_7_0.xml \
    frameworks/av/services/audiopolicy/config/bluetooth_audio_policy_configuration.xml:$(TARGET_COPY_OUT_VENDOR)/etc/bluetooth_audio_policy_configuration.xml \
    frameworks/av/services/audiopolicy/config/audio_policy_volumes.xml:$(TARGET_COPY_OUT_VENDOR)/etc/audio_policy_volumes.xml \
    frameworks/av/services/audiopolicy/config/default_volume_tables.xml:$(TARGET_COPY_OUT_VENDOR)/etc/default_volume_tables.xml \
    frameworks/av/services/audiopolicy/config/r_submix_audio_policy_configuration.xml:$(TARGET_COPY_OUT_VENDOR)/etc/r_submix_audio_policy_configuration.xml \
    frameworks/av/services/audiopolicy/config/usb_audio_policy_configuration.xml:$(TARGET_COPY_OUT_VENDOR)/etc/usb_audio_policy_configuration.xml

# Additional native libraries
PRODUCT_COPY_FILES += \
    $(LOCAL_PATH)/configs/public.libraries.txt:$(TARGET_COPY_OUT_VENDOR)/etc/public.libraries.txt

# Bluetooth
PRODUCT_PACKAGES += \
    android.hardware.bluetooth@1.0-impl \
    android.hardware.bluetooth@1.0-service \
    libbt-vendor

PRODUCT_PROPERTY_OVERRIDES += \
    ro.bt.bdaddr_path="/efs/bluetooth/bt_addr"

# BPF - needed for ultra legacy devices
PRODUCT_PROPERTY_OVERRIDES += \
    ro.kernel.ebpf.supported=false

# Camera
# HAL3on1 adapter (camera.universal5433.so) presenting HAL 3.3 to the
# framework and backing it with the Samsung HAL1 blob.  The adapter must
# own the camera.universal5433.so name because hw_get_module("camera")
# resolves ro.hardware (=universal5433, from androidboot.hardware) before
# ro.board.platform (=exynos5).  The blob is installed as
# camera.legacy.universal5433.so so the adapter can load it via
# hw_get_module_by_class("camera", "legacy").
#
# camera.device@1.0-impl-legacy (hardware/lineage/interfaces) is a HAL1-only
# wrapper and gets rejected by the Android 14 camera framework - do not use.
# The HAL3 device of the adapter is wrapped by camera.device@3.x-impl.
PRODUCT_PACKAGES += \
    android.hardware.camera.provider@2.5-service \
    camera.device@3.2-impl \
    camera.device@3.3-impl \
    camera.universal5433 \
    libexynoscamera_shim \
    libstagefright_shim

# Camera - install the Samsung HAL1 blob under its legacy name so
# hw_get_module_by_class("camera", "legacy") finds it from inside the
# adapter.  Any vendor-side copy entry that installs the blob as
# camera.universal5433.so is removed by the filter-out at the END of this
# file.  The vendor makefile is pulled in with a plain include (not
# inherit-product) so that its entries really are in PRODUCT_COPY_FILES
# when the filter runs; inherit-product is deferred and would re-add the
# blob after the filter.  The filter cannot be done in Android.mk at all
# because PRODUCT_* variables are readonly there.
PRODUCT_COPY_FILES += \
    vendor/samsung/gts2-common/proprietary/system/vendor/lib/hw/camera.universal5433.so:$(TARGET_COPY_OUT_VENDOR)/lib/hw/camera.legacy.universal5433.so

# HAL3on1 runtime configuration (see camera-hal3on1/HAL3on1-adapter.cpp init())
PRODUCT_PROPERTY_OVERRIDES += \
    persist.camera.hal3on1.use_memfd=1 \
    persist.camera.hal3on1.use_limited_level=1

# Charger
PRODUCT_PACKAGES += \
    charger \
    charger_res_images

# Codecs
#
# The OMX service is a vendor process and loads SP-HALs through the vendor
# linker namespace, which only searches /odm/lib and /vendor/lib.  The Exynos
# OMX plugin (libstagefrighthw) and its dependencies are built from source
# into /system/lib, so they must be mirrored into /vendor/lib as well.
#
# The mirroring is done by the exynos-omx-vendor-libs phony package (see
# omx/Android.mk).  It CANNOT be done with PRODUCT_COPY_FILES: product
# makefiles are expanded during product config parsing (product_config.mk,
# included from envsetup.mk) before envsetup.mk defines any TARGET_OUT_*
# output path, so $(TARGET_OUT_SHARED_LIBRARIES) expands to nothing there
# and ninja dies with
#   error: ninja: '/libcsc.so', needed by
#   'out/target/product/gts28ltexx/system/vendor/lib/libcsc.so', missing
#   and no known rule to make it
PRODUCT_PACKAGES += \
    libExynosOMX_Core \
    libExynosOMX_Resourcemanager \
    libstagefrighthw \
    libstagefright_foundation \
    libOMX.Exynos.AVC.Decoder \
    libOMX.Exynos.AVC.Encoder \
    libOMX.Exynos.HEVC.Decoder \
    libOMX.Exynos.MPEG4.Decoder \
    libOMX.Exynos.MPEG4.Encoder \
    libOMX.Exynos.VP8.Decoder \
    libOMX.Exynos.VP8.Encoder \
    libOMX.Exynos.WMV.Decoder \
    libcsc \
    libexynosv4l2 \
    libion_exynos \
    libexynosutils \
    libexynosscaler \
    libexynosgscaler \
    exynos-omx-vendor-libs

# libstagefrighthw is an ordinary system library and is linked against the
# platform-only libstagefright_foundation and libion.  A vendor OMX service
# cannot resolve those from /system/lib (its linker namespace only searches
# /vendor/lib), so the plugin never loads and IOmxStore exposes no
# OMX.Exynos.* components at all.  MediaCodecList then falls back to
# c2.android.avc.encoder, which cannot map the camera HAL's NV12M buffers
# ("C2SoftAvcEnc: graphic view map err = 14"), so recordings stay at 0:00.
# Both libraries are therefore included in the vendor mirror below.
#
# The OMX components must come from hardware/samsung_slsi/openmax, not from
# proprietary_vendor_samsung.  The prebuilt blobs are linked against an old
# libion_exynos that exported the exynos_ion_* API; the source-built
# libion_exynos has no such symbols, so every prebuilt component that uses
# them fails to load:
#
#   dlopen failed: cannot locate symbol "exynos_ion_free_handle"
#     referenced by "/system/lib/omx/libOMX.Exynos.AVC.Encoder.so"
#
# libstagefrighthw scans /system/lib/omx (EXYNOS_OMX_INSTALL_PATH), so the
# prebuilt copies installed there by find-vendor-blobs would shadow our
# source-built components.  They are filtered out at the end of this file;
# exynos-omx-vendor-libs also mirrors the source-built components into the
# vendor OMX directory for the prebuilt OMX core.

# Configstore
PRODUCT_PROPERTY_OVERRIDES += \
    ro.surface_flinger.max_frame_buffer_acquired_buffers=3

# Configstore
PRODUCT_PACKAGES += \
    disable_configstore
    
# Display
#PRODUCT_PACKAGES += \
#   AdvancedDisplay

# APEX
PRODUCT_COPY_FILES += \
    $(LOCAL_PATH)/configs/ld.config.txt:$(TARGET_COPY_OUT_SYSTEM)/etc/swcodec/ld.config.txt

# LiveDisplay
PRODUCT_PACKAGES += \
    vendor.lineage.livedisplay@2.0-service.gts2

# DRM
PRODUCT_PACKAGES += \
    android.hardware.drm@1.0-impl \
    android.hardware.drm@1.0-service \
    android.hardware.drm-service.clearkey

# Fingerprint
#PRODUCT_PACKAGES += \
#    android.hardware.biometrics.fingerprint@2.1-service.samsung \
#    libbauthtzcommon_shim

# Flat device tree for boot image
PRODUCT_HOST_PACKAGES += \
    dtbhtoolExynos

# First Model API LEVEL
$(call inherit-product, $(SRC_TARGET_DIR)/product/product_launched_with_k.mk)

# Gatekeeper
PRODUCT_PACKAGES += \
    android.hardware.gatekeeper@1.0-service.software

# Gps
PRODUCT_PACKAGES += \
    android.hardware.gnss@1.0-impl.universal5433 \
    android.hardware.gnss@1.0-service.universal5433 \
    libshim_gpsd

PRODUCT_COPY_FILES += \
    $(LOCAL_PATH)/configs/gps/gps.conf:$(TARGET_COPY_OUT_VENDOR)/etc/gps.conf \
    $(LOCAL_PATH)/configs/gps/gps.xml:$(TARGET_COPY_OUT_VENDOR)/etc/gps.xml \
    $(LOCAL_PATH)/configs/gps/gnss.conf:$(TARGET_COPY_OUT_VENDOR)/etc/gnss.conf

# Graphics
PRODUCT_AAPT_CONFIG := xlarge
PRODUCT_AAPT_PREF_CONFIG := xhdpi
PRODUCT_AAPT_PREBUILT_DPI := hdpi mdpi

PRODUCT_PACKAGES += \
    android.hardware.graphics.allocator@2.0-impl \
    android.hardware.graphics.allocator@2.0-service \
    android.hardware.graphics.composer@2.1-service \
    android.hardware.graphics.mapper@2.0-impl-2.1 \
    libfimg \
    libhwc2on1adapter \
    libion

# Lineage Health
PRODUCT_PACKAGES += \
    vendor.lineage.health-service.default

# Healthd
PRODUCT_PACKAGES += \
    android.hardware.health@2.1-impl \
    android.hardware.health@2.1-service

# LPM
PRODUCT_PACKAGES += \
    libsuspend

# HIDL
PRODUCT_PACKAGES += \
    libhwbinder \
    libhidltransport \
    vndservicemanager

# Keylayout
PRODUCT_COPY_FILES += \
    $(LOCAL_PATH)/configs/idc/ft5x06_ts.idc:$(TARGET_COPY_OUT_VENDOR)/usr/idc/ft5x06_ts.idc \
    $(LOCAL_PATH)/configs/keylayout/gpio-keys.kl:$(TARGET_COPY_OUT_VENDOR)/usr/keylayout/gpio-keys.kl \
    $(LOCAL_PATH)/configs/keylayout/sec_touchkey.kl:$(TARGET_COPY_OUT_VENDOR)/usr/keylayout/sec_touchkey.kl

# Keymaster
PRODUCT_PACKAGES += \
    android.hardware.keymaster@4.1-service

# Lights
PRODUCT_PACKAGES += \
    android.hardware.light-service.samsung

# Media
PRODUCT_COPY_FILES += \
    frameworks/av/media/libstagefright/data/media_codecs_google_audio.xml:$(TARGET_COPY_OUT_VENDOR)/etc/media_codecs_google_audio.xml \
    frameworks/av/media/libstagefright/data/media_codecs_google_telephony.xml:$(TARGET_COPY_OUT_VENDOR)/etc/media_codecs_google_telephony.xml \
    frameworks/av/media/libstagefright/data/media_codecs_google_video.xml:$(TARGET_COPY_OUT_VENDOR)/etc/media_codecs_google_video.xml  \
    $(LOCAL_PATH)/configs/media/media_codecs.xml:$(TARGET_COPY_OUT_VENDOR)/etc/media_codecs.xml \
    $(LOCAL_PATH)/configs/media/media_codecs_performance.xml:$(TARGET_COPY_OUT_VENDOR)/etc/media_codecs_performance.xml \
    $(LOCAL_PATH)/configs/media/media_profiles_V1_0.xml:$(TARGET_COPY_OUT_VENDOR)/etc/media_profiles_V1_0.xml

# Memory
PRODUCT_PACKAGES += \
    android.hardware.memtrack@1.0-impl \
    memtrack.exynos5

# MobiCore
#PRODUCT_PACKAGES += \
#   mcDriverDaemon

# Net
PRODUCT_PACKAGES += \
    android.system.net.netd@1.0 \
    libandroid_net \
    netutils-wrapper-1.0

# OMX
PRODUCT_PACKAGES += \
    android.hardware.media.omx@1.0-service

# Overlay
DEVICE_PACKAGE_OVERLAYS += \
    device/samsung/gts2-common/overlay

# Permissions
#     frameworks/native/data/etc/android.hardware.fingerprint.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.fingerprint.xml \

PRODUCT_COPY_FILES += \
    frameworks/native/data/etc/android.hardware.audio.low_latency.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.audio.low_latency.xml \
    frameworks/native/data/etc/android.hardware.bluetooth_le.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.bluetooth_le.xml \
    frameworks/native/data/etc/android.hardware.bluetooth.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.bluetooth.xml \
    frameworks/native/data/etc/android.hardware.camera.autofocus.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.camera.autofocus.xml \
    frameworks/native/data/etc/android.hardware.camera.front.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.camera.front.xml \
    frameworks/native/data/etc/android.hardware.ethernet.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.ethernet.xml \
    frameworks/native/data/etc/android.hardware.location.gps.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.location.gps.xml \
    frameworks/native/data/etc/android.hardware.opengles.aep.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.opengles.aep.xml \
    frameworks/native/data/etc/android.hardware.sensor.accelerometer.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.sensor.accelerometer.xml \
    frameworks/native/data/etc/android.hardware.sensor.compass.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.sensor.compass.xml \
    frameworks/native/data/etc/android.hardware.sensor.gyroscope.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.sensor.gyroscope.xml \
    frameworks/native/data/etc/android.hardware.sensor.light.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.sensor.light.xml \
    frameworks/native/data/etc/android.hardware.touchscreen.multitouch.jazzhand.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.touchscreen.multitouch.jazzhand.xml \
    frameworks/native/data/etc/android.hardware.usb.accessory.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.usb.accessory.xml \
    frameworks/native/data/etc/android.hardware.usb.host.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.usb.host.xml \
    frameworks/native/data/etc/android.hardware.vulkan.level-0.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.vulkan.level-0.xml \
    frameworks/native/data/etc/android.hardware.vulkan.level-1.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.vulkan.level-1.xml \
    frameworks/native/data/etc/android.hardware.vulkan.version-1_0_3.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.vulkan.version-1_0_3.xml \
    frameworks/native/data/etc/android.hardware.wifi.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.wifi.xml \
    frameworks/native/data/etc/android.hardware.wifi.direct.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.wifi.direct.xml \
    frameworks/native/data/etc/android.software.freeform_window_management.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.software.freeform_window_management.xml \
    frameworks/native/data/etc/android.software.midi.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.software.midi.xml \
    frameworks/native/data/etc/android.software.print.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.software.print.xml \
    frameworks/native/data/etc/android.software.picture_in_picture.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.software.picture_in_picture.xml \
    frameworks/native/data/etc/android.software.sip.voip.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.software.sip.voip.xml \
    frameworks/native/data/etc/tablet_core_hardware.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/tablet_core_hardware.xml

# Power
PRODUCT_PACKAGES += \
    android.hardware.power@1.0-impl \
    android.hardware.power@1.0-service

# Ramdisk
PRODUCT_PACKAGES += \
    fstab.universal5433 \
    init.samsung.rc \
    init.universal5433.rc \
    init.universal5433.usb.rc \
    init.wifi.rc \
    ueventd.universal5433.rc

# RenderScript HAL
PRODUCT_PACKAGES += \
    android.hardware.renderscript@1.0-impl

# RRO
PRODUCT_ENFORCE_RRO_TARGETS := \
    framework-res

# Seccomp policy
PRODUCT_COPY_FILES += \
    $(LOCAL_PATH)/seccomp/mediacodec-seccomp.policy:$(TARGET_COPY_OUT_VENDOR)/etc/seccomp_policy/mediacodec.policy

# Sensors
PRODUCT_PACKAGES += \
    android.hardware.sensors@1.0-impl \
    android.hardware.sensors@1.0-service

# Setup dalvik vm configs
$(call inherit-product, frameworks/native/build/phone-xhdpi-4096-dalvik-heap.mk)

# Soong namespaces
PRODUCT_SOONG_NAMESPACES += \
    $(LOCAL_PATH) \
    hardware/google/interfaces \
    hardware/google/pixel \
    hardware/samsung

# System
PRODUCT_PROPERTY_OVERRIDES += \
    persist.sys.binary_xml=false

# USB HAL
PRODUCT_PACKAGES += \
    android.hardware.usb@1.3-service.basic

# Vendor security patch level
PRODUCT_PROPERTY_OVERRIDES += \
    ro.lineage.build.vendor_security_patch=2018-01-05

# VNDK
# Patch/hexedit DRM to look for older version of libprotobuf-cpp-lite.so
PRODUCT_COPY_FILES += \
    prebuilts/vndk/v29/arm/arch-arm-armv7-a-neon/shared/vndk-core/libprotobuf-cpp-lite.so:$(TARGET_COPY_OUT_VENDOR)/lib/libprotobuf-v29-lite.so \
    prebuilts/vndk/v32/arm/arch-arm-armv7-a-neon/shared/vndk-sp/libutils.so:$(TARGET_COPY_OUT_VENDOR)/lib/libutils-v32.so

# Wifi
PRODUCT_PACKAGES += \
    android.hardware.wifi@1.0-service.legacy \
    hostapd \
    libwpa_client \
    macloader \
    wificond \
    wifiloader \
    wpa_supplicant \
    wpa_supplicant.conf

PRODUCT_COPY_FILES += \
    $(LOCAL_PATH)/configs/wifi/p2p_supplicant_overlay.conf:$(TARGET_COPY_OUT_VENDOR)/etc/wifi/p2p_supplicant_overlay.conf \
    $(LOCAL_PATH)/configs/wifi/wpa_supplicant_overlay.conf:$(TARGET_COPY_OUT_VENDOR)/etc/wifi/wpa_supplicant_overlay.conf

# call Samsung LSI board support package
$(call inherit-product, hardware/samsung_slsi/exynos5/exynos5.mk)
$(call inherit-product, hardware/samsung_slsi/exynos5433/exynos5433.mk)

# Vendor
#
# NOTE: use a plain include here, NOT inherit-product.  inherit-product is
# deferred: it only appends an @inherit: tag to PRODUCT_COPY_FILES and the
# referenced makefile is imported (and its PRODUCT_COPY_FILES expanded) only
# after this file has been parsed.  A filter-out at the end of this file
# therefore cannot see any entry coming from the vendor makefile - which is
# exactly why the Samsung HAL1 blob kept being installed as
# camera.universal5433.so and shadowing the adapter.  Including the vendor
# makefile directly makes its entries visible to the filter below.
include vendor/samsung/gts2-common/gts2-common-vendor.mk

# Camera - drop every vendor copy entry that installs the Samsung HAL1 blob
# as camera.universal5433.so (any destination path: vendor/lib/hw,
# system/vendor/lib/hw, ...).  This MUST stay BELOW the direct include of
# gts2-common-vendor.mk above; with inherit-product the vendor entries would
# only be expanded after this filter and would survive.  It cannot move to
# Android.mk: PRODUCT_* variables are .KATI_READONLY during Android.mk
# parsing, which broke the build with "cannot assign to readonly variable".
#
# The entry we re-added above (.../camera.universal5433.so ->
# .../camera.legacy.universal5433.so) is NOT matched: the pattern matches the
# full "src:dst" entry, and that one ends in camera.legacy.universal5433.so.
#
# NOTE: if gts28ltexx.mk inherits vendor/samsung/gts28ltexx/gts28ltexx-vendor.mk
# AFTER this file and that makefile also copies the blob under the
# camera.universal5433.so name, repeat this filter-out at the end of
# gts28ltexx.mk (or drop the entry from the vendor repo).  Check with:
#   grep -rn "camera.universal5433.so" vendor/samsung/
PRODUCT_COPY_FILES := $(filter-out \
    %camera.universal5433.so:system/vendor/lib/hw/camera.universal5433.so \
    %camera.universal5433.so:$(TARGET_COPY_OUT_SYSTEM)/vendor/lib/hw/camera.universal5433.so \
    %camera.universal5433.so:$(TARGET_COPY_OUT_VENDOR)/lib/hw/camera.universal5433.so \
    %camera.universal5433.so:$(TARGET_COPY_OUT_SYSTEM)/lib/hw/camera.universal5433.so \
    %camera.universal5433.so:$(TARGET_COPY_OUT_ODM)/lib/hw/camera.universal5433.so, \
    $(PRODUCT_COPY_FILES))

# OMX - drop the prebuilt OMX component blobs.  The vendor makefile copies
# proprietary/system/lib/omx/*.so over /system/lib/omx, which is exactly the
# directory the source-built libstagefrighthw scans, so the prebuilt blobs
# (which cannot resolve exynos_ion_* against the current libion_exynos) would
# shadow the working source-built components.  The same blobs must not be
# mirrored into the vendor OMX directory either; exynos-omx-vendor-libs
# installs the source-built components there instead.
PRODUCT_COPY_FILES := $(filter-out \
    vendor/samsung/gts2-common/proprietary/system/lib/omx/%:system/lib/omx/% \
    vendor/samsung/gts2-common/proprietary/system/lib/omx/%:$(TARGET_COPY_OUT_VENDOR)/lib/omx/% \
    %:$(TARGET_COPY_OUT_VENDOR)/lib/omx/%, \
    $(PRODUCT_COPY_FILES))
