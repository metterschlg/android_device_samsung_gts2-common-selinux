#
# Copyright (C) 2014 The CyanogenMod Project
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

ifneq ($(filter gts28ltexx gts28wifi gts210ltexx gts210wifi, $(TARGET_DEVICE)),)

# The Samsung HAL1 camera blob must never be installed as
# <partition>/lib/hw/camera.universal5433.so.  hw_get_module("camera") in
# the camera provider tries ro.hardware first, which is "universal5433" on
# these devices, so a camera.universal5433.so shadows the HAL3on1 adapter
# camera.exynos5.so (only reachable through ro.board.platform=exynos5).
# The provider would then expose HAL1 devices, which the Android 14 camera
# framework rejects with "Unsupported HIDL device HAL major version 1",
# leaving the device with zero cameras (logcat: 'CamPrvdr@2.4-legacy:
# Loaded "Exynos Camera HAL1" camera module' followed by
# "Unable to enumerate camera device 'device@1.0/legacy/0'").
#
# This cannot be done in device-common.mk: the blob entries are added by the
# vendor makefiles (gts2-common-vendor.mk, gts28ltexx-vendor.mk), which the
# build system loads only after device-common.mk has been fully parsed
# (inherit-product is deferred), so a filter-out there never sees them.
# Android.mk files are parsed after all product makefiles but before
# build/make/core/Makefile turns PRODUCT_COPY_FILES into copy rules, so this
# is the only place where the complete list can still be filtered.  The blob
# is re-added under its new name camera.legacy.universal5433.so in
# device-common.mk.  /vendor is a symlink to /system/vendor on these devices,
# so both destination spellings resolve to the same directory.
PRODUCT_COPY_FILES := $(filter-out \
    %camera.universal5433.so:$(TARGET_COPY_OUT_SYSTEM)/vendor/lib/hw/camera.universal5433.so \
    %camera.universal5433.so:$(TARGET_COPY_OUT_VENDOR)/lib/hw/camera.universal5433.so \
    %camera.universal5433.so:$(TARGET_COPY_OUT_SYSTEM)/lib/hw/camera.universal5433.so, \
    $(PRODUCT_COPY_FILES))

$(shell mkdir -p $(OUT_DIR)/target/product/$(TARGET_DEVICE)/obj/KERNEL_OBJ/drivers/muic/universal)
$(shell mkdir -p $(OUT_DIR)/target/product/$(TARGET_DEVICE)/obj/KERNEL_OBJ/drivers/net/wireless/bcmdhd4358)
$(shell mkdir -p $(OUT_DIR)/target/product/$(TARGET_DEVICE)/obj/KERNEL_OBJ/drivers/sensorhub/brcm/factory)
$(shell mkdir -p $(OUT_DIR)/target/product/$(TARGET_DEVICE)/obj/KERNEL_OBJ/drivers/media/platform/exynos/fimc-is/sensor)
$(shell mkdir -p $(OUT_DIR)/target/product/$(TARGET_DEVICE)/obj/KERNEL_OBJ/security/tima_uevent)

include $(call all-makefiles-under,$(LOCAL_PATH))

endif