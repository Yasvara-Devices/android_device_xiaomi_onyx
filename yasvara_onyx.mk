#
# SPDX-FileCopyrightText: The LineageOS Project
# SPDX-License-Identifier: Apache-2.0
#


# EXTREME: R8 whole-program optimization for ALL Java modules
FULL_SYSTEM_OPTIMIZE_JAVA := true

# Inherit from those products. Most specific first.
$(call inherit-product, $(SRC_TARGET_DIR)/product/core_64_bit_only.mk)
$(call inherit-product, $(SRC_TARGET_DIR)/product/full_base_telephony.mk)

# Disable default camera
PRODUCT_NO_CAMERA := true

# Inherit Yasvara standalone common phone configuration.
$(call inherit-product, vendor/yasvara/config/common_phone.mk)

# Inherit from onyx device
$(call inherit-product, device/xiaomi/onyx/device.mk)

# MiuiCamera (replaces Aperture, see PRODUCT_NO_CAMERA above)
$(call inherit-product, device/xiaomi/onyx-miuicamera/device.mk)

PRODUCT_NAME := yasvara_onyx
PRODUCT_DEVICE := onyx
PRODUCT_MANUFACTURER := Xiaomi
PRODUCT_BRAND := POCO
PRODUCT_MODEL := 25053PC47G

PRODUCT_SYSTEM_NAME := onyx_global
PRODUCT_SYSTEM_DEVICE := onyx

# Include all languages
$(call inherit-product, $(SRC_TARGET_DIR)/product/languages_full.mk)

PRODUCT_BUILD_PROP_OVERRIDES += \
    BuildDesc="onyx_global-user 17 CP2A.260605.016 OS4.0.2.0.XOLMIXM release-keys" \
    BuildFingerprint=POCO/onyx_global/onyx:17/CP2A.260605.016/OS4.0.2.0.XOLMIXM:user/release-keys \
    DeviceName=$(PRODUCT_SYSTEM_DEVICE) \
    DeviceProduct=$(PRODUCT_SYSTEM_NAME)

PRODUCT_GMS_CLIENTID_BASE := android-xiaomi

PRODUCT_OTA_ENFORCE_VINTF_KERNEL_REQUIREMENTS := false

# Audio Workarounds
PRODUCT_PROPERTY_OVERRIDES += \
    vendor.audio.agm.memlog.enable=false \
    vendor.audio.feature.agm_memlog.enable=false

# Remove AOSP duplicates (replaced by Google Phone, Messages)
# Exclude Google WallpaperPicker (conflicts with AOSP ThemePicker customization)
# In Android 16, use dash prefix to exclude modules from build
PRODUCT_PACKAGES += \
    -Dialer \
    -messaging \
    -WallpaperPickerGoogleRelease \
    -Aperture \
    -Glimpse \
    -Gallery2 \
    Messages \
    Photos

# Pentas: game dashboard, per-game GPU/thermal/touch tuning. Event-driven
# (TaskStackListener), so it costs nothing while no game is in front.
PRODUCT_PACKAGES += \
    Pentas \
    Laras

# Alih: translates a game's text in place. Bound only while such a game runs.
PRODUCT_PACKAGES += \
    Alih \
    AlihBridge

# Rekam: screen recorder. Its engine process exists only while recording.
PRODUCT_PACKAGES += \
    Rekam

# About phone (design/about-phone): this device's maintainer, and the camera sensors' real
# megapixels per camera id (the HAL reports only the binned arrays, 13 and 5 MP).
PRODUCT_PRODUCT_PROPERTIES += \
    ro.yasvara.maintainer=IRedDragonICY \
    ro.yasvara.maintainer.url=https://github.com/IRedDragonICY \
    ro.yasvara.camera.mp=0:50,1:20

# Optimized DEXopt
PRODUCT_DEX_PREOPT_DEFAULT_COMPILER_FILTER := speed-profile
# system_server = backbone of Android, ALL methods AOT compiled (zero JIT)
PRODUCT_SYSTEM_SERVER_COMPILER_FILTER := speed

PRODUCT_SYSTEM_PROPERTIES += \
    pm.dexopt.post-boot=speed-profile \
    pm.dexopt.install=speed-profile \
    pm.dexopt.install-fast=speed-profile \
    pm.dexopt.bg-dexopt=speed-profile \
    pm.dexopt.first-use=speed-profile \
    pm.dexopt.first-boot=verify \
    pm.dexopt.boot-after-ota=verify \
    pm.dexopt.ab-ota=speed-profile \
    dalvik.vm.dex2oat-filter=speed \
    dalvik.vm.image-dex2oat-filter=speed \
    dalvik.vm.dex2oat-cpu-set=0,1,2,3,4,5,6 \
    dalvik.vm.dex2oat-threads=6 \
    dalvik.vm.boot-dex2oat-threads=8 \
    dalvik.vm.restore-dex2oat-threads=8 \
    dalvik.vm.boot-dex2oat-cpu-set=0,1,2,3,4,5,6,7

# Force speed AOT (100% methods compiled) for performance-critical apps
PRODUCT_DEXPREOPT_SPEED_APPS += \
    Launcher3QuickStep \
    SystemUI \
    Settings \
    Telecom \
    TeleService \
    TelephonyProvider \
    Bluetooth \
    NetworkStack \
    PackageInstaller \
    SettingsIntelligence \
    DocumentsUI \
    ThemePicker \
    FaceUnlock \
    Pentas \
    Laras \
    Alih \
    Rekam

# Strip unnecessary density resources — POCO F7 is xxhdpi (504 DPI)
# Removes mdpi/hdpi/xhdpi drawables from ALL apps → saves 50-100MB system-wide
# Ship English and Indonesian only: system locales, and every built app's
# resources (aapt2 -c drops other translations; values-in is Indonesian).
PRODUCT_LOCALES := en_US id_ID
PRODUCT_AAPT_CONFIG := normal in
PRODUCT_AAPT_PREF_CONFIG := xxhdpi

# Override dalvik heap for 12GB RAM device (default is 6GB profile)
# Bigger heaps = less GC pauses = smoother Launcher scrolling
PRODUCT_VENDOR_PROPERTIES += \
    dalvik.vm.heapstartsize=24m \
    dalvik.vm.heapgrowthlimit=512m \
    dalvik.vm.heapsize=768m \
    dalvik.vm.heaptargetutilization=0.65 \
    dalvik.vm.heapminfree=8m \
    dalvik.vm.heapmaxfree=64m \
    dalvik.vm.enable_time_based_gc_trigger=true \
    dalvik.vm.heap-memory-gc-cost-factor=0.59 \
    dalvik.vm.dex2oat-Xms=64m \
    dalvik.vm.dex2oat-Xmx=512m \
    dalvik.vm.dex2oat-flags=--inline-max-code-units=48 --inline-max-instructions-for-small-method=6 --inline-max-total-instructions=1536 --inline-max-cumulated-dex-registers=48

# Yasvara Wave-4: ART 17 inliner tuning for Cortex-A720 (compensates enable_inliner_weights=ENABLED
# where a ref field getter costs 4 > default small-method floor 3) + boot image parity.
PRODUCT_DEX_PREOPT_DEFAULT_FLAGS += \
    --inline-max-code-units=48 \
    --inline-max-instructions-for-small-method=6 \
    --inline-max-total-instructions=1536 \
    --inline-max-cumulated-dex-registers=48

PRODUCT_DEX_PREOPT_BOOT_FLAGS += \
    --inline-max-code-units=48 \
    --inline-max-instructions-for-small-method=6 \
    --inline-max-total-instructions=1536 \
    --inline-max-cumulated-dex-registers=48

# EXTREME: Strip ALL debug info from dexpreopt output
# Removes .debug_* sections from .odex files → -30-80MB system-wide
WITH_DEXPREOPT_DEBUG_INFO := false
PRODUCT_OTHER_JAVA_DEBUG_INFO := false
PRODUCT_MINIMIZE_JAVA_DEBUG_INFO := true

# Generate DexMetadata (.dm) files — contains compiler profiles
# Guides dex2oat to prioritize hot methods → better 1st boot app launch
PRODUCT_DEX_PREOPT_GENERATE_DM_FILES := true

# USAP Pool disabled (matches stock HOS 4 and AOSP 17 default): enabling it leaks
# /dev/socket/usap_pool_primary into forked child apps, triggering FinalizerDaemon
# SELinux getopt denials on every app GC.
PRODUCT_SYSTEM_PROPERTIES += \
    dalvik.vm.usap_pool_enabled=false

# ART GC tuning for 12GB RAM — allow bigger heap before GC triggers (AOSP default is 2.0)
PRODUCT_PROPERTY_OVERRIDES += \
    dalvik.vm.foreground-heap-growth-multiplier=2.5

# madvise: Prefetch art files up to 200MB into page cache
# vdex/odex already set to 100MB by AOSP runtime_libart.mk
PRODUCT_SYSTEM_PROPERTIES += \
    dalvik.vm.madvise.artfile.size=209715200

# Disable system tracing daemons & persistent logging — saves CPU + disk writes → battery.
# Place in PRODUCT_PRODUCT_PROPERTIES (/product/etc/build.prop) so system `init` loads them
# AFTER /system/build.prop (overriding base_system.mk's persist.traced.enable=1) without
# hitting vendor_init SELinux property_service denials.
PRODUCT_PRODUCT_PROPERTIES += \
    persist.traced.enable=0 \
    persist.traced_perf.enable=0 \
    ro.logd.kernel=false \
    logd.logpersistd.enable=false \
    persist.logd.logpersistd=clear \
    persist.bluetooth.btsnooplogmode=disabled

# ART lock profiling disabled — removes overhead in userdebug builds
PRODUCT_PROPERTY_OVERRIDES += \
    dalvik.vm.lockprof.threshold=0

# Boot optimization: skip unused zygote_next pre-fork (-44 MiB RAM, removes -20 prio boot contention)
# and ship uncompressed APEXes (zero runtime decompression to /data/apex/decompressed, -321 MiB /data)
PRODUCT_SYSTEM_PROPERTIES += \
    persist.zygote.zygote_next.start_on_boot=false
PRODUCT_COMPRESSED_APEX := false
