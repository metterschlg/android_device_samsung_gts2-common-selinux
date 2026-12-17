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
# <partition>/lib/hw/camera.universal5433.so: the HAL3on1 adapter is built
# as camera.universal5433 (see camera-hal3on1/Android.mk) because
# hw_get_module("camera") tries ro.hardware ("universal5433") first and
# that name must belong to the adapter.  The blob is instead installed as
# camera.legacy.universal5433.so (device-common.mk) for the adapter's
# hw_get_module_by_class("camera", "legacy").  The vendor copy entries are
# filtered out at the END of device-common.mk - NOT here: all PRODUCT_*
# variables are .KATI_READONLY by the time Android.mk files are parsed
# ("cannot assign to readonly variable: PRODUCT_COPY_FILES").

$(shell mkdir -p $(OUT_DIR)/target/product/$(TARGET_DEVICE)/obj/KERNEL_OBJ/drivers/muic/universal)
$(shell mkdir -p $(OUT_DIR)/target/product/$(TARGET_DEVICE)/obj/KERNEL_OBJ/drivers/net/wireless/bcmdhd4358)
$(shell mkdir -p $(OUT_DIR)/target/product/$(TARGET_DEVICE)/obj/KERNEL_OBJ/drivers/sensorhub/brcm/factory)
$(shell mkdir -p $(OUT_DIR)/target/product/$(TARGET_DEVICE)/obj/KERNEL_OBJ/drivers/media/platform/exynos/fimc-is/sensor)
$(shell mkdir -p $(OUT_DIR)/target/product/$(TARGET_DEVICE)/obj/KERNEL_OBJ/security/tima_uevent)

include $(call all-makefiles-under,$(LOCAL_PATH))

endif