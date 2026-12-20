#
# Copyright (C) 2026 The LineageOS Project
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#      http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.
#

LOCAL_PATH := $(call my-dir)

# The OMX service (android.hardware.media.omx@1.0-service) is a vendor
# process.  It loads the OMX plugin and its component libraries through the
# vendor linker namespace, which only searches /odm/lib and /vendor/lib.
# libstagefrighthw and its Exynos dependencies are built from source
# (hardware/samsung_slsi/exynos*) into /system/lib, so they have to be
# mirrored into the vendor library directory as well.
#
# This can NOT be done with PRODUCT_COPY_FILES in device-common.mk: product
# makefiles are expanded while build/make/core/product_config.mk imports
# them, and that happens from envsetup.mk BEFORE envsetup.mk defines any
# TARGET_OUT_* output path (those follow only after board_config.mk).  Every
# $(TARGET_OUT_SHARED_LIBRARIES) in a product makefile therefore expands to
# the empty string, the copy pair degenerates to "/libcsc.so", and ninja
# aborts with
#   error: ninja: '/libcsc.so', needed by
#   'out/target/product/gts28ltexx/system/vendor/lib/libcsc.so',
#   missing and no known rule to make it
#
# Android.mk files are parsed after envsetup.mk is done, so the output path
# variables are available here.  This phony package is added to
# PRODUCT_PACKAGES in device-common.mk; LOCAL_ADDITIONAL_DEPENDENCIES makes
# it wait until the mirrored libraries have been built and installed, and
# LOCAL_POST_INSTALL_CMD then copies them into $(TARGET_OUT_VENDOR)/lib.
# (On this device there is no separate vendor partition, so
# TARGET_OUT_VENDOR_SHARED_LIBRARIES is out/.../system/vendor/lib and the
# copies end up in the system image, exactly where the file_contexts
# entries added for the vendor mirror expect them.)

# libstagefright_foundation and libion are needed by libstagefrighthw and
# the source-built OMX components.  They are normal platform libraries, so
# they only exist in /system/lib unless mirrored here; without them the
# vendor OMX service cannot dlopen the plugin and no Exynos encoder is
# registered (leaving only the unusable C2 software AVC encoder).
#
# libExynosOMX_Resourcemanager is mirrored as well so the source-built
# components are paired with the source-built resource manager instead of
# the older proprietary copy (the prebuilt core itself is kept: it scans
# /vendor/lib/omx, which is exactly where these components are installed).
exynos_omx_mirror_libs := \
    libstagefrighthw.so \
    libstagefright_foundation.so \
    libExynosOMX_Resourcemanager.so \
    libcsc.so \
    libexynosv4l2.so \
    libion.so \
    libion_exynos.so \
    libexynosutils.so \
    libexynosscaler.so \
    libexynosgscaler.so

# OMX components built from hardware/samsung_slsi/openmax.  They are also
# mirrored into the vendor OMX directory so that either the source-built
# libExynosOMX_Core (which scans /system/lib/omx) or the prebuilt one (which
# scans /vendor/lib/omx) picks up the source-built components.  The prebuilt
# proprietary/system/lib/omx blobs must not be used: they need the legacy
# exynos_ion_* symbols that the current libion_exynos no longer exports.
exynos_omx_components := \
    libOMX.Exynos.AVC.Decoder.so \
    libOMX.Exynos.AVC.Encoder.so \
    libOMX.Exynos.HEVC.Decoder.so \
    libOMX.Exynos.MPEG4.Decoder.so \
    libOMX.Exynos.MPEG4.Encoder.so \
    libOMX.Exynos.VP8.Decoder.so \
    libOMX.Exynos.VP8.Encoder.so \
    libOMX.Exynos.WMV.Decoder.so

include $(CLEAR_VARS)

LOCAL_MODULE := exynos-omx-vendor-libs
LOCAL_MODULE_TAGS := optional

LOCAL_ADDITIONAL_DEPENDENCIES := \
    $(addprefix $(TARGET_OUT_SHARED_LIBRARIES)/,$(exynos_omx_mirror_libs)) \
    $(addprefix $(TARGET_OUT_SHARED_LIBRARIES)/omx/,$(exynos_omx_components))

LOCAL_POST_INSTALL_CMD := \
    $(hide) mkdir -p $(TARGET_OUT_VENDOR_SHARED_LIBRARIES)/omx \
    $(foreach l,$(exynos_omx_mirror_libs),\
        && echo "Mirror: $(TARGET_OUT_VENDOR_SHARED_LIBRARIES)/$(l)" \
        && cp -f $(TARGET_OUT_SHARED_LIBRARIES)/$(l) $(TARGET_OUT_VENDOR_SHARED_LIBRARIES)/$(l)) \
    $(foreach l,$(exynos_omx_components),\
        && echo "Mirror OMX component: $(TARGET_OUT_VENDOR_SHARED_LIBRARIES)/omx/$(l)" \
        && cp -f $(TARGET_OUT_SHARED_LIBRARIES)/omx/$(l) $(TARGET_OUT_VENDOR_SHARED_LIBRARIES)/omx/$(l))

include $(BUILD_PHONY_PACKAGE)

exynos_omx_mirror_libs :=
exynos_omx_components :=
