/*
 * Clean-room OSS Goodix Optical FOD Userspace HAL Core (onyx / gfonyx TA)
 *
 * Replaces proprietary libgf_hal.so (362 KB) completely:
 *   - Direct /dev/xiaomi-fp ioctls
 *   - Direct /dev/dma_heap/qcom,qseecom DMA-BUF allocation + sync
 *   - Direct libQSEEComAPI.so transport to hardware-signed gfonyx & keymaster64 TAs
 *   - Zero GdxEnc telemetry dump (eliminates 4 KB TA round-trip + 27 hex log lines)
 *   - Zero MIUI fx.tunnel Binder service, SZProductTest, HalDump, or HIDL deps
 *   - Immediate FINGERPRINT_AUTHENTICATED notification before post-auth sleep
 */

#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <thread>

#include "fingerprint-v2.h"

namespace yasvara::goodix {

struct QSEECom_handle {
    unsigned char* ion_sbuffer;
};

struct QSEECom_ion_fd_data {
    int32_t fd;
    uint32_t cmd_buf_offset;
};

struct QSEECom_ion_fd_info {
    QSEECom_ion_fd_data data[4];
};

// 28-byte common command header for gfonyx TA
struct __attribute__((packed)) GfCmdHeader {
    uint32_t reset_flag;  // +0x00: 0 on send; non-zero on reply triggers sensor reset
    uint32_t target_id;   // +0x04: 1000=CORE, 1001=ALGO, 1002=SENSOR
    uint32_t cmd_id;      // +0x08: operation ID
    int32_t result;       // +0x0c: gf_error status from TA
    uint32_t reserved[3]; // +0x10..0x1b
};
static_assert(sizeof(GfCmdHeader) == 28, "GfCmdHeader must be 28 bytes");

enum class Mode : uint8_t {
    Idle = 0,
    Authenticate = 1,
    Enroll = 2,
};

class GoodixTaCore {
  public:
    GoodixTaCore();
    ~GoodixTaCore();

    int init();
    void deinit();

    void setNotify(fingerprint_notify_t cb);

    // FingerprintCore operations (Target 1000)
    int setActiveGroup(uint32_t gid, const char* store_path);
    uint64_t generateChallenge();
    int revokeChallenge(uint64_t challenge);
    uint64_t getAuthenticatorId();
    uint64_t invalidateAuthenticatorId();
    int resetLockout(const hw_auth_token_t* hat);
    int enumerate(fingerprint_finger_id_t* out_fids, uint32_t* out_count);
    int removeTemplates(uint32_t gid, uint32_t fid);
    int saveTemplates(uint32_t gid, uint32_t fid);

    // Async state-machine operations
    int authenticate(uint64_t operation_id, uint32_t gid);
    int enroll(const hw_auth_token_t* hat, uint32_t gid, uint32_t timeout_sec);
    int cancel();

    // UDFPS extension commands (extCmd)
    void onFingerDown();
    void onFingerUp();
    void onUiReady(int32_t param);
    void onUiClear();

  private:
    // Kernel /dev/xiaomi-fp ioctls
    int devOpen();
    void devClose();
    int devEnable();
    int devDisable();
    int devEnablePower();
    int devDisablePower();
    int devReset();
    int devControlSpiClock(bool enable);
    int devEnableIrq();
    int devDisableIrq();

    // DMA-BUF (/dev/dma_heap/qcom,qseecom)
    int allocCmdDmaBuf(size_t size);
    void freeCmdDmaBuf();
    int syncDmaBuf(uint64_t flags);

    // QSEECom TA transport
    int loadQseeApi();
    int startTa();
    void stopTa();
    int sendHmacKey();
    int invokeCommand(void* buf, uint32_t len);
    int doSendCommand(void* buf, uint32_t len);

    // Sensor & Algo TA commands
    int sensorDoResetBeforeWakeup(uint8_t screen_idx);
    int sensorDoWakeup(uint8_t screen_idx, bool* out_need_reset);
    int sensorDetect();
    int sensorInit();
    int sensorWakeup();
    int sensorSleep();
    int sensorCaptureImage(uint32_t op, uint32_t retry);
    int algoInit();
    int algoAuthImage(uint32_t retry, uint32_t* out_gid, uint32_t* out_fid,
                      hw_auth_token_t* out_hat, bool* out_need_retry);
    int algoEnrollImage(uint32_t* out_gid, uint32_t* out_fid, uint16_t* out_remaining);
    int coreOnAuthStop(int32_t auth_result, uint32_t fid, uint32_t retry_count,
                       uint64_t* out_lockout_ms);

    // Worker thread for capture + matching / enrollment
    void workerLoop();
    void handleAuthFingerDown();
    void handleEnrollFingerDown();
    bool waitUiReady(int timeout_ms);
    void emitAcquired(int32_t code);
    void emitError(fingerprint_error_t err);

    // Device & DMA-BUF handles
    int mDevFd = -1;
    uint8_t mNetlinkRoute = 0;
    uint32_t mSpiClockRate = 0;

    int mDmaHeapFd = -1;
    int mCmdDmaFd = -1;
    void* mCmdDmaPtr = nullptr;
    size_t mCmdDmaSize = 0;

    // QSEECom API function pointers
    void* mQseeLib = nullptr;
    int (*mQseeStartApp)(QSEECom_handle**, const char*, const char*, uint32_t) = nullptr;
    int (*mQseeShutdownApp)(QSEECom_handle**) = nullptr;
    int (*mQseeSendCmd)(QSEECom_handle*, void*, uint32_t, void*, uint32_t) = nullptr;
    int (*mQseeSendModCmd)(QSEECom_handle*, void*, uint32_t, void*, uint32_t,
                           QSEECom_ion_fd_info*) = nullptr;

    QSEECom_handle* mTaHandle = nullptr;
    uint32_t mSeqNum = 0;
    bool mHmacSent = false;
    bool mSensorAwake = false;

    std::mutex mTaMutex;
    std::mutex mNotifyMutex;
    fingerprint_notify_t mNotify = nullptr;

    // Worker state
    std::mutex mStateMutex;
    std::condition_variable mWorkerCv;
    std::condition_variable mUiReadyCv;
    std::thread mWorker;
    bool mStopWorker = false;

    std::atomic<Mode> mMode{Mode::Idle};
    std::atomic<bool> mFingerDown{false};
    std::atomic<bool> mFingerUp{false};
    std::atomic<bool> mUiReady{false};
    std::atomic<bool> mCancelRequested{false};
    bool mPendingFingerDown = false;

    uint32_t mActiveGid = 0;
    uint32_t mMaxTemplates = 5;
};

}  // namespace yasvara::goodix
