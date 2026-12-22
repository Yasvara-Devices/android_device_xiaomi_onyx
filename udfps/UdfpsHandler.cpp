/*
 * Copyright (C) 2024-2026 The LineageOS Project
 * Copyright (C) 2026 Yasvara OS
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define LOG_TAG "UdfpsHandler.onyx"

#include <aidl/android/hardware/biometrics/fingerprint/BnFingerprint.h>
#include <android-base/logging.h>
#include <android-base/unique_fd.h>

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <sched.h>
#include <sys/ioctl.h>
#include <sys/resource.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <thread>

#include <display/drm/mi_disp.h>
#include <touch/xiaomi_touch.h>

#include "UdfpsHandler.h"

namespace {

constexpr int32_t kCmdFodPressStatus = 1;
constexpr int32_t kParamFodPressed = 1;
constexpr int32_t kParamFodReleased = 0;

constexpr int32_t kCmdNit = 10;
constexpr int32_t kParamNitFod = 1;
constexpr int32_t kParamNitNone = 0;

constexpr int64_t kPostAuthCooldownMs = 150;

constexpr const char* kDispFeaturePath = "/dev/mi_display/disp_feature";
constexpr const char* kTouchDevPath = "/dev/xiaomi-touch";

constexpr disp_base kDisplayBasePrimary = {
        .flag = 0,
        .disp_id = MI_DISP_PRIMARY,
};

constexpr common_data_t kTouchDataPrimary = {
        .touch_id = MI_DISP_PRIMARY,
        .cmd = SET_CUR_VALUE,
        .mode = THP_FOD_DOWNUP_CTL,
        .data_len = 1,
        .data_buf = {},
};

inline int64_t steadyNowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
                   std::chrono::steady_clock::now().time_since_epoch())
            .count();
}

// Zero-allocation stack reader for /dev/mi_display/disp_feature events.
bool readDispEvent(int fd, disp_event& header, uint8_t* dataBuf, size_t maxDataLen,
                   size_t& outDataLen) {
    ssize_t n = TEMP_FAILURE_RETRY(read(fd, &header, sizeof(header)));
    if (n != static_cast<ssize_t>(sizeof(header))) {
        LOG(ERROR) << "unexpected display event header size: " << n;
        return false;
    }

    if (header.length < sizeof(header)) {
        LOG(ERROR) << "invalid display event length: " << header.length;
        return false;
    }

    size_t dataLen = header.length - sizeof(header);
    if (dataLen == 0) {
        outDataLen = 0;
        return true;
    }

    if (dataLen <= maxDataLen) {
        ssize_t dn = TEMP_FAILURE_RETRY(read(fd, dataBuf, dataLen));
        if (dn != static_cast<ssize_t>(dataLen)) {
            LOG(ERROR) << "unexpected display event data size: " << dn;
            return false;
        }
        outDataLen = dataLen;
        return true;
    }

    // Drain oversized payload safely so stream framing never desyncs.
    uint8_t drain[64];
    size_t remaining = dataLen;
    size_t copied = 0;
    while (remaining > 0) {
        size_t chunk = remaining < sizeof(drain) ? remaining : sizeof(drain);
        ssize_t dn = TEMP_FAILURE_RETRY(read(fd, drain, chunk));
        if (dn <= 0) {
            LOG(ERROR) << "failed draining oversized display event: " << dn;
            return false;
        }
        if (copied < maxDataLen) {
            size_t toCopy = std::min(static_cast<size_t>(dn), maxDataLen - copied);
            std::memcpy(dataBuf + copied, drain, toCopy);
            copied += toCopy;
        }
        remaining -= static_cast<size_t>(dn);
    }
    outDataLen = copied;
    return true;
}

}  // anonymous namespace

using ::aidl::android::hardware::biometrics::fingerprint::AcquiredInfo;

class XiaomiOnyxUdfpsHandler : public UdfpsHandler {
  public:
    void init(fingerprint_device_t* device) override {
        mDevice = device;
        mTouchFd = android::base::unique_fd(open(kTouchDevPath, O_RDWR | O_CLOEXEC));
        mDispFd = android::base::unique_fd(open(kDispFeaturePath, O_RDWR | O_CLOEXEC));

        if (mTouchFd.get() >= 0) {
            ioctl(mTouchFd.get(), TOUCH_IOC_SELECT_TOUCH_ID, MI_DISP_PRIMARY);
        } else {
            PLOG(ERROR) << "failed to open " << kTouchDevPath;
        }
        if (mDispFd.get() < 0) {
            PLOG(ERROR) << "failed to open " << kDispFeaturePath;
        }

        // Dedicated real-time listener thread for LHBM ui-ready and panel power mode.
        std::thread([this]() {
            struct sched_param sp = {.sched_priority = 2};
            if (sched_setscheduler(0, SCHED_FIFO, &sp) != 0) {
                setpriority(PRIO_PROCESS, 0, -20);
            }

            android::base::unique_fd fd(open(kDispFeaturePath, O_RDWR | O_CLOEXEC));
            if (fd.get() < 0) {
                PLOG(ERROR) << "listener failed to open " << kDispFeaturePath;
                return;
            }

            for (__u32 type : {MI_DISP_EVENT_FOD, MI_DISP_EVENT_POWER}) {
                struct disp_event_req req = {
                        .base = kDisplayBasePrimary,
                        .type = type,
                };
                if (ioctl(fd.get(), MI_DISP_IOCTL_REGISTER_EVENT, &req) < 0) {
                    PLOG(ERROR) << "failed to register display event " << type;
                    return;
                }
            }

            struct pollfd pfd = {
                    .fd = fd.get(),
                    .events = POLLIN,
                    .revents = 0,
            };

            disp_event header{};
            uint8_t payload[64];
            size_t payloadLen = 0;

            while (true) {
                int ret = poll(&pfd, 1, -1);
                if (ret < 0) {
                    if (errno == EINTR) continue;
                    PLOG(ERROR) << "poll failed on " << kDispFeaturePath;
                    continue;
                }
                if (!(pfd.revents & POLLIN)) {
                    continue;
                }

                if (!readDispEvent(fd.get(), header, payload, sizeof(payload), payloadLen) ||
                    payloadLen == 0) {
                    continue;
                }

                if (header.type == MI_DISP_EVENT_POWER) {
                    onPowerMode(static_cast<int>(payload[0]));
                    continue;
                }
                if (header.type != MI_DISP_EVENT_FOD) {
                    continue;
                }

                int value = static_cast<int>(payload[0]);

                // In doze the kernel first reports it is waiting for a refresh-rate switch,
                // with the ready bit clear. Ignore so Goodix does not abort capture early.
                if (value & LOCAL_HBM_NEED_UPDATE_TO_FOD_FPS) continue;

                bool localHbmUiReady = (value & LOCAL_HBM_UI_READY) != 0;
                if (localHbmUiReady == mUiReady.exchange(localHbmUiReady, std::memory_order_acq_rel)) {
                    continue;
                }

                if (localHbmUiReady) {
                    // Only forward NIT_FOD if finger is still down; if press extCmd is still
                    // in flight on the binder thread, defer so cmd=1,1 strictly precedes cmd=10,1.
                    if (!mFingerDown.load(std::memory_order_acquire)) {
                        mUiReady.store(false, std::memory_order_release);
                        continue;
                    }
                    if (!mPressNotified.load(std::memory_order_acquire)) {
                        mDeferredUiReady.store(true, std::memory_order_release);
                        // Re-check in case press finished right before we set mDeferredUiReady.
                        if (mPressNotified.load(std::memory_order_acquire) &&
                            mDeferredUiReady.exchange(false, std::memory_order_acq_rel)) {
                            mDevice->extCmd(mDevice, kCmdNit, kParamNitFod);
                        }
                        continue;
                    }
                    mDevice->extCmd(mDevice, kCmdNit, kParamNitFod);
                } else {
                    mDeferredUiReady.store(false, std::memory_order_release);
                    mDevice->extCmd(mDevice, kCmdNit, kParamNitNone);
                }
            }
        }).detach();
    }

    void onFingerDown(uint32_t /*x*/, uint32_t /*y*/, float /*minor*/, float /*major*/) override {
        if (mIgnoreTouches.load(std::memory_order_acquire)) return;
        if (steadyNowMs() < mAuthCooldownUntilMs.load(std::memory_order_acquire)) return;

        // Deduplicate: never fire duplicate FOD_PRESSED / LHBM requests while already down.
        if (mFingerDown.exchange(true, std::memory_order_acq_rel)) return;

        mPressNotified.store(false, std::memory_order_release);
        mDeferredUiReady.store(false, std::memory_order_release);

        // 1. Trigger hardware LHBM FIRST so the kernel disp_lhbm_fod RT kthread starts
        //    panel DSI transmission immediately in parallel with Goodix prep.
        {
            std::lock_guard<std::mutex> lock(mPanelLock);
            if (panelDark()) {
                mLhbmPending = true;
            } else {
                requestLhbmLocked();
            }
        }

        // 2. Notify Goodix HAL + touch panel while LHBM DSI command is in flight.
        mDevice->extCmd(mDevice, kCmdFodPressStatus, kParamFodPressed);
        mPressNotified.store(true, std::memory_order_release);

        // If LHBM_UI_READY arrived while extCmd(1, 1) was running, forward NIT_FOD now.
        if (mDeferredUiReady.exchange(false, std::memory_order_acq_rel) &&
            mFingerDown.load(std::memory_order_acquire)) {
            mDevice->extCmd(mDevice, kCmdNit, kParamNitFod);
        }

        sendTouchFodCtl(1);
    }

    void onFingerUp() override {
        // Strict atomic deduplication: prevents 2x-3x duplicate cmd=1,param=0 calls that
        // corrupt Goodix's internal semaphore (postSem=1) and cause dark/stuck captures.
        if (!mFingerDown.exchange(false, std::memory_order_acq_rel)) return;

        mPressNotified.store(false, std::memory_order_release);
        mDeferredUiReady.store(false, std::memory_order_release);

        // Disable LHBM first so the bright spot vanishes immediately.
        struct disp_local_hbm_req req = {
                .base = kDisplayBasePrimary,
                .local_hbm_value = LHBM_TARGET_BRIGHTNESS_OFF_FINGER_UP,
        };
        if (mDispFd.get() >= 0) {
            ioctl(mDispFd.get(), MI_DISP_IOCTL_SET_LOCAL_HBM, &req);
        }

        mDevice->extCmd(mDevice, kCmdFodPressStatus, kParamFodReleased);
        sendTouchFodCtl(0);

        std::lock_guard<std::mutex> lock(mPanelLock);
        mLhbmPending = false;
        if (mDozeRaised) {
            setDozeBrightness(DOZE_TO_NORMAL);
            mDozeRaised = false;
        }
    }

    void onUiReady() override {
        // Framework confirms UDFPS illumination UI is ready on screen.
        if (!mFingerDown.load(std::memory_order_acquire)) return;
        std::lock_guard<std::mutex> lock(mPanelLock);
        if (mLhbmPending && !panelDark()) {
            mLhbmPending = false;
            requestLhbmLocked();
        }
    }

    void setIgnoreDisplayTouches(bool shouldIgnore) override {
        mIgnoreTouches.store(shouldIgnore, std::memory_order_release);
        if (shouldIgnore) {
            onFingerUp();
        }
    }

    void onAcquired(int32_t result, int32_t /*vendorCode*/) override {
        switch (static_cast<AcquiredInfo>(result)) {
            case AcquiredInfo::GOOD:
            case AcquiredInfo::PARTIAL:
            case AcquiredInfo::INSUFFICIENT:
            case AcquiredInfo::SENSOR_DIRTY:
            case AcquiredInfo::TOO_SLOW:
            case AcquiredInfo::TOO_FAST:
            case AcquiredInfo::TOO_DARK:
            case AcquiredInfo::TOO_BRIGHT:
            case AcquiredInfo::IMMOBILE:
            case AcquiredInfo::LIFT_TOO_SOON:
                onFingerUp();
                break;
            default:
                break;
        }
    }

    void cancel() override { onFingerUp(); }

    void onAuthenticationSucceeded() override {
        mAuthCooldownUntilMs.store(steadyNowMs() + kPostAuthCooldownMs, std::memory_order_release);
        onFingerUp();
    }

    void onAuthenticationFailed() override { onFingerUp(); }

  private:
    bool panelDark() const {
        return mPowerMode != MI_DISP_POWER_ON && mPowerMode != MI_DISP_POWER_LP1 &&
               mPowerMode != MI_DISP_POWER_LP2;
    }

    void sendTouchFodCtl(int value) {
        if (mTouchFd.get() < 0) return;
        common_data_t data = kTouchDataPrimary;
        data.data_buf[0] = value;
        ioctl(mTouchFd.get(), TOUCH_IOC_COMMON_DATA, &data);
    }

    void setDozeBrightness(__u32 value) {
        if (mDispFd.get() < 0) return;
        struct disp_doze_brightness_req req = {
                .base = kDisplayBasePrimary,
                .doze_brightness = value,
        };
        if (ioctl(mDispFd.get(), MI_DISP_IOCTL_SET_DOZE_BRIGHTNESS, &req) < 0) {
            PLOG(ERROR) << "set doze brightness " << value;
        }
    }

    void requestLhbmLocked() {
        if ((mPowerMode == MI_DISP_POWER_LP1 || mPowerMode == MI_DISP_POWER_LP2) &&
            !mDozeRaised) {
            setDozeBrightness(DOZE_BRIGHTNESS_HBM);
            mDozeRaised = true;
        }
        if (mDispFd.get() >= 0) {
            struct disp_local_hbm_req req = {
                    .base = kDisplayBasePrimary,
                    .local_hbm_value = LHBM_TARGET_BRIGHTNESS_WHITE_1000NIT,
            };
            ioctl(mDispFd.get(), MI_DISP_IOCTL_SET_LOCAL_HBM, &req);
        }
    }

    void onPowerMode(int mode) {
        std::lock_guard<std::mutex> lock(mPanelLock);
        mPowerMode = mode;
        if (mode != MI_DISP_POWER_LP1 && mode != MI_DISP_POWER_LP2) {
            mDozeRaised = false;
        }
        if (mLhbmPending && !panelDark()) {
            mLhbmPending = false;
            if (mFingerDown.load(std::memory_order_acquire)) {
                requestLhbmLocked();
            }
        }
    }

    fingerprint_device_t* mDevice = nullptr;
    android::base::unique_fd mTouchFd;
    android::base::unique_fd mDispFd;

    std::atomic<int64_t> mAuthCooldownUntilMs{0};
    std::atomic<bool> mFingerDown{false};
    std::atomic<bool> mPressNotified{false};
    std::atomic<bool> mDeferredUiReady{false};
    std::atomic<bool> mUiReady{false};
    std::atomic<bool> mIgnoreTouches{false};

    std::mutex mPanelLock;
    int mPowerMode = MI_DISP_POWER_ON;
    bool mLhbmPending = false;
    bool mDozeRaised = false;
};

static UdfpsHandler* create() {
    return new XiaomiOnyxUdfpsHandler();
}

static void destroy(UdfpsHandler* handler) {
    delete handler;
}

extern "C" UdfpsHandlerFactory UDFPS_HANDLER_FACTORY = {
        .create = create,
        .destroy = destroy,
};
