/*
 * Clean-room OSS Goodix Optical FOD Userspace HAL Core (onyx / gfonyx TA)
 */

#define LOG_TAG "GoodixTaCore"

#include "GoodixTaCore.h"

#include <android/log.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/dma-buf.h>
#include <linux/dma-heap.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/system_properties.h>
#include <time.h>
#include <unistd.h>

#include <chrono>
#include <cstring>

#define ALOGD(...) __android_log_print(ANDROID_LOG_DEBUG, LOG_TAG, __VA_ARGS__)
#define ALOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)
#define ALOGW(...) __android_log_print(ANDROID_LOG_WARN, LOG_TAG, __VA_ARGS__)
#define ALOGE(...) __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, __VA_ARGS__)

namespace yasvara::goodix {

namespace {

constexpr const char* kFpDevice = "/dev/xiaomi-fp";
constexpr const char* kQseeDmaHeap = "/dev/dma_heap/qcom,qseecom";
constexpr const char* kTaDir = "/vendor/firmware_mnt/image";
constexpr const char* kTaName = "gfonyx";
constexpr const char* kKeymasterTaName = "keymaster64";
constexpr const char* kWpInfoPath = "/sys/class/mi_display/disp-DSI-0/wp_info";

constexpr size_t kCmdDmaBufSize = 0x200000;  // 2 MB
constexpr uint32_t kOnyxProductId = 14;      // 0x0e

// /dev/xiaomi-fp IOCTLs
constexpr unsigned long kIocEnable = 0x80016700UL;
constexpr unsigned long kIocDisable = 0x6701UL;
constexpr unsigned long kIocReset = 0x6702UL;
constexpr unsigned long kIocEnableIrq = 0x6703UL;
constexpr unsigned long kIocDisableIrq = 0x6704UL;
constexpr unsigned long kIocSpiClkOn = 0x40046705UL;
constexpr unsigned long kIocSpiClkOff = 0x6706UL;
constexpr unsigned long kIocPowerOn = 0x40016707UL;
constexpr unsigned long kIocPowerOff = 0x40016708UL;

// TA Targets
constexpr uint32_t kTargetCore = 1000;
constexpr uint32_t kTargetAlgo = 1001;
constexpr uint32_t kTargetSensor = 1002;

// TA Commands (Target 1000: FingerprintCore)
constexpr uint32_t kCmdCoreSetActiveGroup = 0;
constexpr uint32_t kCmdCoreAuthenticate = 1;
constexpr uint32_t kCmdCoreEnroll = 3;
constexpr uint32_t kCmdCoreGetAuthId = 5;
constexpr uint32_t kCmdCoreRemove = 6;
constexpr uint32_t kCmdCoreEnumerate = 7;
constexpr uint32_t kCmdCoreSaveTemplates = 9;
constexpr uint32_t kCmdCoreSendHmacKey = 10;
constexpr uint32_t kCmdCoreGenChallenge = 14;
constexpr uint32_t kCmdCoreRevokeChallenge = 15;
constexpr uint32_t kCmdCoreInvalidateAuthId = 16;
constexpr uint32_t kCmdCoreAuthStop = 17;
constexpr uint32_t kCmdCoreResetLockout = 18;

// TA Commands (Target 1001: SZAlgo)
constexpr uint32_t kCmdAlgoInit = 0;
constexpr uint32_t kCmdAlgoEnrollImage = 1;
constexpr uint32_t kCmdAlgoAuthImage = 2;

// TA Commands (Target 1002: Sensor)
constexpr uint32_t kCmdSensorDetect = 1;
constexpr uint32_t kCmdSensorInit = 2;
constexpr uint32_t kCmdSensorCapture = 3;
constexpr uint32_t kCmdSensorSleep = 8;
constexpr uint32_t kCmdSensorWakeup = 9;

// Keymaster64 command
constexpr uint32_t kKmGetAuthTokenKey = 0x205;
constexpr uint32_t kKmVersion = 0x2;

// Goodix TA error codes
constexpr int32_t kGfErrSensorDetectRetry = 1112;
constexpr int32_t kGfErrLockoutTemp = 1171;
constexpr int32_t kGfErrLockoutPerm = 1172;

// 64-byte QSEECom_send_modified_cmd envelope
struct __attribute__((packed)) GfQseeCmd {
    uint64_t cmd_buf_paddr;   // +0x00: patched by QSEECom via ifd_data[0]
    uint32_t cmd_len;         // +0x08
    uint32_t seq_num;         // +0x0c
    uint64_t timestamp_ms;    // +0x10
    uint32_t reserved_18;     // +0x18
    int32_t tee_status;       // +0x1c: output status
    uint64_t carveout_paddr;  // +0x20: patched by QSEECom via ifd_data[1]
    uint32_t carveout_len;    // +0x28
    uint32_t reserved_2c[5];  // +0x2c..0x3f
};
static_assert(sizeof(GfQseeCmd) == 64, "GfQseeCmd must be 64 bytes");

int32_t propGetInt32(const char* name, int32_t def_val) {
    char buf[PROP_VALUE_MAX]{};
    int len = __system_property_get(name, buf);
    if (len <= 0) return def_val;
    char* end = nullptr;
    long v = strtol(buf, &end, 10);
    return (end != buf) ? static_cast<int32_t>(v) : def_val;
}

uint64_t localtimeSeconds() {
    struct timespec ts {};
    clock_gettime(CLOCK_REALTIME, &ts);
    return static_cast<uint64_t>(ts.tv_sec);
}

inline void writeU32(uint8_t* p, size_t off, uint32_t v) {
    memcpy(p + off, &v, sizeof(v));
}
inline void writeU64(uint8_t* p, size_t off, uint64_t v) {
    memcpy(p + off, &v, sizeof(v));
}
inline uint32_t readU32(const uint8_t* p, size_t off) {
    uint32_t v = 0;
    memcpy(&v, p + off, sizeof(v));
    return v;
}
inline uint64_t readU64(const uint8_t* p, size_t off) {
    uint64_t v = 0;
    memcpy(&v, p + off, sizeof(v));
    return v;
}
inline uint16_t readU16(const uint8_t* p, size_t off) {
    uint16_t v = 0;
    memcpy(&v, p + off, sizeof(v));
    return v;
}

inline void initHeader(uint8_t* buf, uint32_t target, uint32_t cmd) {
    GfCmdHeader hdr{};
    hdr.reset_flag = 0;
    hdr.target_id = target;
    hdr.cmd_id = cmd;
    hdr.result = 0;
    memcpy(buf, &hdr, sizeof(hdr));
}

}  // namespace

GoodixTaCore::GoodixTaCore() = default;

GoodixTaCore::~GoodixTaCore() {
    deinit();
}

int GoodixTaCore::loadQseeApi() {
    if (mQseeLib) return 0;
    mQseeLib = dlopen("libQSEEComAPI.so", RTLD_NOW);
    if (!mQseeLib) {
        ALOGE("dlopen(libQSEEComAPI.so) failed: %s", dlerror());
        return -ENOENT;
    }
    mQseeStartApp = reinterpret_cast<decltype(mQseeStartApp)>(dlsym(mQseeLib, "QSEECom_start_app"));
    mQseeShutdownApp =
            reinterpret_cast<decltype(mQseeShutdownApp)>(dlsym(mQseeLib, "QSEECom_shutdown_app"));
    mQseeSendCmd = reinterpret_cast<decltype(mQseeSendCmd)>(dlsym(mQseeLib, "QSEECom_send_cmd"));
    mQseeSendModCmd = reinterpret_cast<decltype(mQseeSendModCmd)>(
            dlsym(mQseeLib, "QSEECom_send_modified_cmd"));
    if (!mQseeStartApp || !mQseeShutdownApp || !mQseeSendCmd || !mQseeSendModCmd) {
        ALOGE("Missing required QSEECom symbols");
        dlclose(mQseeLib);
        mQseeLib = nullptr;
        return -ENOSYS;
    }
    return 0;
}

int GoodixTaCore::devOpen() {
    if (mDevFd >= 0) return 0;
    mDevFd = open(kFpDevice, O_RDWR | O_CLOEXEC);
    if (mDevFd < 0) {
        ALOGE("Failed to open %s: %s", kFpDevice, strerror(errno));
        return -errno;
    }
    return 0;
}

void GoodixTaCore::devClose() {
    if (mDevFd >= 0) {
        close(mDevFd);
        mDevFd = -1;
    }
}

int GoodixTaCore::devEnable() {
    if (ioctl(mDevFd, kIocEnable, &mNetlinkRoute) != 0) {
        ALOGE("GF_IOC_INIT failed: %s", strerror(errno));
        return -errno;
    }
    ALOGI("Device enabled (netlink_route=%u)", mNetlinkRoute);
    return 0;
}

int GoodixTaCore::devDisable() {
    return ioctl(mDevFd, kIocDisable) == 0 ? 0 : -errno;
}

int GoodixTaCore::devEnablePower() {
    if (ioctl(mDevFd, kIocPowerOn, "vreg3v3") != 0) {
        ALOGE("GF_IOC_ENABLE_POWER failed: %s", strerror(errno));
        return -errno;
    }
    return 0;
}

int GoodixTaCore::devDisablePower() {
    return ioctl(mDevFd, kIocPowerOff, "vreg3v3") == 0 ? 0 : -errno;
}

int GoodixTaCore::devReset() {
    if (ioctl(mDevFd, kIocReset) != 0) {
        ALOGE("GF_IOC_RESET failed: %s", strerror(errno));
        return -errno;
    }
    return 0;
}

int GoodixTaCore::devControlSpiClock(bool enable) {
    if (mDevFd < 0) return -EBADF;
    int ret = enable ? ioctl(mDevFd, kIocSpiClkOn, &mSpiClockRate) : ioctl(mDevFd, kIocSpiClkOff);
    if (ret != 0) {
        ALOGE("controlSpiClock(%d) failed: %s", enable ? 1 : 0, strerror(errno));
        return -errno;
    }
    return 0;
}

int GoodixTaCore::devEnableIrq() {
    return ioctl(mDevFd, kIocEnableIrq) == 0 ? 0 : -errno;
}

int GoodixTaCore::devDisableIrq() {
    return ioctl(mDevFd, kIocDisableIrq) == 0 ? 0 : -errno;
}

int GoodixTaCore::allocCmdDmaBuf(size_t size) {
    if (mCmdDmaFd >= 0) return 0;

    mDmaHeapFd = open(kQseeDmaHeap, O_RDONLY | O_CLOEXEC);
    if (mDmaHeapFd < 0) {
        ALOGE("Failed to open %s: %s", kQseeDmaHeap, strerror(errno));
        return -errno;
    }

    struct dma_heap_allocation_data alloc {};
    alloc.len = size;
    alloc.fd_flags = O_RDWR | O_CLOEXEC;
    alloc.heap_flags = 0;

    if (ioctl(mDmaHeapFd, DMA_HEAP_IOCTL_ALLOC, &alloc) != 0) {
        ALOGE("DMA_HEAP_IOCTL_ALLOC(%zu) failed: %s", size, strerror(errno));
        close(mDmaHeapFd);
        mDmaHeapFd = -1;
        return -errno;
    }

    mCmdDmaFd = static_cast<int>(alloc.fd);
    mCmdDmaSize = size;
    mCmdDmaPtr = mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, mCmdDmaFd, 0);
    if (mCmdDmaPtr == MAP_FAILED) {
        ALOGE("mmap(cmd_dmabuf) failed: %s", strerror(errno));
        mCmdDmaPtr = nullptr;
        close(mCmdDmaFd);
        mCmdDmaFd = -1;
        close(mDmaHeapFd);
        mDmaHeapFd = -1;
        return -errno;
    }

    syncDmaBuf(DMA_BUF_SYNC_START | DMA_BUF_SYNC_RW);
    return 0;
}

void GoodixTaCore::freeCmdDmaBuf() {
    if (mCmdDmaPtr) {
        munmap(mCmdDmaPtr, mCmdDmaSize);
        mCmdDmaPtr = nullptr;
    }
    if (mCmdDmaFd >= 0) {
        close(mCmdDmaFd);
        mCmdDmaFd = -1;
    }
    if (mDmaHeapFd >= 0) {
        close(mDmaHeapFd);
        mDmaHeapFd = -1;
    }
    mCmdDmaSize = 0;
}

int GoodixTaCore::syncDmaBuf(uint64_t flags) {
    if (mCmdDmaFd < 0) return -EBADF;
    struct dma_buf_sync sync_arg {};
    sync_arg.flags = flags;
    return ioctl(mCmdDmaFd, DMA_BUF_IOCTL_SYNC, &sync_arg);
}

int GoodixTaCore::startTa() {
    if (mTaHandle) return 0;
    int ret = mQseeStartApp(&mTaHandle, kTaDir, kTaName, 0x1000);
    if (ret != 0 || !mTaHandle) {
        ALOGE("QSEECom_start_app(%s) failed: ret=%d errno=%d", kTaName, ret, errno);
        mTaHandle = nullptr;
        return ret != 0 ? ret : -EIO;
    }
    ALOGI("Loaded TrustZone TA '%s'", kTaName);
    return 0;
}

void GoodixTaCore::stopTa() {
    if (mTaHandle && mQseeShutdownApp) {
        mQseeShutdownApp(&mTaHandle);
        mTaHandle = nullptr;
    }
    mHmacSent = false;
}

int GoodixTaCore::sendHmacKey() {
    if (mHmacSent) return 0;

    QSEECom_handle* km = nullptr;
    int ret = mQseeStartApp(&km, kTaDir, kKeymasterTaName, 0x1000);
    if (ret != 0 || !km) {
        ALOGE("QSEECom_start_app(%s) failed: %d", kKeymasterTaName, ret);
        return -EIO;
    }

    uint8_t cmd_buf[284]{};
    initHeader(cmd_buf, kTargetCore, kCmdCoreSendHmacKey);

    uint32_t km_req[2] = {kKmGetAuthTokenKey, kKmVersion};
    ret = mQseeSendCmd(km, km_req, sizeof(km_req), cmd_buf + 0x1c, 256);
    int32_t km_status = static_cast<int32_t>(readU32(cmd_buf, 0x1c));
    mQseeShutdownApp(&km);

    if (ret != 0 || km_status != 0) {
        ALOGE("keymaster64 GET_AUTH_TOKEN_KEY failed: ret=%d status=%d", ret, km_status);
        return -EIO;
    }

    ret = doSendCommand(cmd_buf, sizeof(cmd_buf));
    if (ret == 0) {
        int32_t ta_res = static_cast<int32_t>(readU32(cmd_buf, 0x0c));
        if (ta_res != 0) {
            ALOGE("gfonyx sendHmacKey TA error: %d", ta_res);
            return ta_res;
        }
        mHmacSent = true;
        ALOGI("Provisioned keymaster64 HMAC key to gfonyx TA");
    }
    return ret;
}

int GoodixTaCore::doSendCommand(void* buf, uint32_t len) {
    if (!mTaHandle || !mCmdDmaPtr || len > mCmdDmaSize) {
        return -EINVAL;
    }

    memcpy(mCmdDmaPtr, buf, len);
    syncDmaBuf(DMA_BUF_SYNC_END | DMA_BUF_SYNC_RW);

    auto* qcmd = reinterpret_cast<GfQseeCmd*>(mTaHandle->ion_sbuffer);
    memset(qcmd, 0, sizeof(GfQseeCmd));
    qcmd->cmd_len = len;
    qcmd->seq_num = ++mSeqNum;
    qcmd->timestamp_ms = localtimeSeconds() * 1000ULL;
    qcmd->reserved_18 = 0;
    qcmd->tee_status = 0;
    qcmd->carveout_len = 0;

    QSEECom_ion_fd_info ifd{};
    ifd.data[0].fd = mCmdDmaFd;
    ifd.data[0].cmd_buf_offset = 0;
    ifd.data[1].fd = 0;
    ifd.data[1].cmd_buf_offset = 0;

    int ret = mQseeSendModCmd(mTaHandle, qcmd, sizeof(GfQseeCmd), qcmd, sizeof(GfQseeCmd), &ifd);
    syncDmaBuf(DMA_BUF_SYNC_START | DMA_BUF_SYNC_RW);
    if (ret != 0) {
        ALOGE("QSEECom_send_modified_cmd failed: ret=%d errno=%d", ret, errno);
        return ret;
    }

    memcpy(buf, mCmdDmaPtr, len);
    if (qcmd->tee_status != 0) {
        ALOGE("gfonyx TEE status=%d (target=%u cmd=%u)", qcmd->tee_status,
              readU32(static_cast<uint8_t*>(buf), 4), readU32(static_cast<uint8_t*>(buf), 8));
        return qcmd->tee_status;
    }
    return 0;
}

int GoodixTaCore::invokeCommand(void* buf, uint32_t len) {
    std::lock_guard<std::mutex> lock(mTaMutex);

    auto* bytes = static_cast<uint8_t*>(buf);
    uint32_t target = readU32(bytes, 4);
    uint32_t cmd = readU32(bytes, 8);

    // Lazily provision keymaster64 HMAC key on first FingerprintCore crypto cmd
    // (authenticate=1, enroll=3, generateChallenge=14)
    if (!mHmacSent && target == kTargetCore && cmd <= 14 && ((0x400EU >> cmd) & 1U)) {
        sendHmacKey();
    }

    devControlSpiClock(true);
    int ret = doSendCommand(buf, len);
    devControlSpiClock(false);

    if (ret != 0) return ret;

    uint32_t reset_flag = readU32(bytes, 0);
    int32_t ta_result = static_cast<int32_t>(readU32(bytes, 12));
    if (reset_flag != 0) {
        ALOGW("TA requested sensor reset (target=%u cmd=%u)", target, cmd);
        devReset();
    }
    return ta_result;
}

int GoodixTaCore::sensorDoResetBeforeWakeup(uint8_t screen_idx) {
    uint8_t buf[32]{};
    initHeader(buf, kTargetSensor, kCmdSensorWakeup);
    buf[0x1d] = screen_idx;
    buf[0x1e] = 1;
    int ret = invokeCommand(buf, sizeof(buf));
    devReset();
    return ret;
}

int GoodixTaCore::sensorDoWakeup(uint8_t screen_idx, bool* out_need_reset) {
    uint8_t buf[32]{};
    initHeader(buf, kTargetSensor, kCmdSensorWakeup);
    buf[0x1d] = screen_idx;
    int ret = invokeCommand(buf, sizeof(buf));
    if (ret == 0) {
        mSensorAwake = true;
        if (out_need_reset) *out_need_reset = (buf[0x1c] != 0);
    }
    return ret;
}

int GoodixTaCore::sensorDetect() {
    uint8_t buf[44]{};
    for (int attempt = 0; attempt < 4; ++attempt) {
        memset(buf, 0, sizeof(buf));
        initHeader(buf, kTargetSensor, kCmdSensorDetect);
        int ret = invokeCommand(buf, sizeof(buf));
        if (ret != kGfErrSensorDetectRetry) {
            return ret;
        }
        ALOGW("detectSensor retry %d", attempt + 1);
        devReset();
    }
    return kGfErrSensorDetectRetry;
}

int GoodixTaCore::sensorInit() {
    uint8_t buf[776]{};
    initHeader(buf, kTargetSensor, kCmdSensorInit);

    buf[0x284] = 1;
    writeU32(buf, 0x2f8, kOnyxProductId);
    writeU32(buf, 0x2fc, static_cast<uint32_t>(propGetInt32("vendor.panel.display", 12)));
    writeU32(buf, 0x300,
             static_cast<uint32_t>(propGetInt32("persist.vendor.sys.fp.disable_study", 0)));
    buf[0x304] = static_cast<uint8_t>(propGetInt32("vendor.panel.ui.ready", 1));
    buf[0x305] = static_cast<uint8_t>(propGetInt32("vendor.panel.light.offset", 0));
    buf[0x306] = static_cast<uint8_t>(propGetInt32("vendor.panel.mistouch", 1));

    // Read panel wp_info (cell_id)
    int fd = open(kWpInfoPath, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        ALOGE("Failed to open %s: %s", kWpInfoPath, strerror(errno));
        return -errno;
    }
    ssize_t n = read(fd, buf + 0x2af, 64);
    close(fd);
    if (n <= 0) {
        ALOGE("Failed to read wp_info (n=%zd)", n);
        return -EIO;
    }
    uint32_t wp_len = static_cast<uint32_t>(n);
    if (wp_len > 0 && buf[0x2af + wp_len - 1] == '\n') {
        buf[0x2af + wp_len - 1] = '\0';
        --wp_len;
    }
    writeU32(buf, 0x2f0, wp_len);
    ALOGI("sensorInit: productId=%u panel_display=%u wp_info='%.*s' (len=%u)", kOnyxProductId,
          readU32(buf, 0x2fc), static_cast<int>(wp_len), reinterpret_cast<char*>(buf + 0x2af),
          wp_len);

    return invokeCommand(buf, sizeof(buf));
}

int GoodixTaCore::sensorWakeup() {
    if (mSensorAwake) return 0;
    bool need_reset = false;
    int ret = sensorDoWakeup(0, &need_reset);
    if (ret == 0 && need_reset) {
        devReset();
    }
    return ret;
}

int GoodixTaCore::sensorSleep() {
    if (!mSensorAwake) return 0;
    uint8_t buf[28]{};
    initHeader(buf, kTargetSensor, kCmdSensorSleep);
    int ret = invokeCommand(buf, sizeof(buf));
    if (ret == 0) {
        mSensorAwake = false;
    }
    return ret;
}

int GoodixTaCore::sensorCaptureImage(uint32_t op, uint32_t retry) {
    uint8_t buf[40]{};
    initHeader(buf, kTargetSensor, kCmdSensorCapture);
    writeU32(buf, 0x1c, retry);
    writeU32(buf, 0x20, op);
    return invokeCommand(buf, sizeof(buf));
}

int GoodixTaCore::algoInit() {
    uint8_t buf[40]{};
    initHeader(buf, kTargetAlgo, kCmdAlgoInit);
    writeU32(buf, 0x24, 1);
    int ret = invokeCommand(buf, sizeof(buf));
    if (ret == 0) {
        uint32_t max_t = readU32(buf, 0x24);
        if (max_t > 0 && max_t <= 10) mMaxTemplates = max_t;
        ALOGI("algoInit OK (max_templates=%u)", mMaxTemplates);
    }
    return ret;
}

int GoodixTaCore::algoAuthImage(uint32_t retry, uint32_t* out_gid, uint32_t* out_fid,
                                hw_auth_token_t* out_hat, bool* out_need_retry) {
    uint8_t buf[148]{};
    initHeader(buf, kTargetAlgo, kCmdAlgoAuthImage);
    writeU32(buf, 0x1c, retry);
    writeU32(buf, 0x24, 0);
    buf[0x8e] = 0;  // disable telemetry dump

    int ret = invokeCommand(buf, sizeof(buf));
    if (out_gid) *out_gid = readU32(buf, 0x2c);
    if (out_fid) *out_fid = readU32(buf, 0x30);
    if (out_hat) memcpy(out_hat, buf + 0x3c, sizeof(hw_auth_token_t));
    if (out_need_retry) *out_need_retry = (buf[0x8c] != 0);
    return ret;
}

int GoodixTaCore::algoEnrollImage(uint32_t* out_gid, uint32_t* out_fid, uint16_t* out_remaining) {
    uint8_t buf[64]{};
    initHeader(buf, kTargetAlgo, kCmdAlgoEnrollImage);
    int ret = invokeCommand(buf, sizeof(buf));
    if (out_gid) *out_gid = readU32(buf, 0x1c);
    if (out_fid) *out_fid = readU32(buf, 0x20);
    if (out_remaining) *out_remaining = readU16(buf, 0x28);
    return ret;
}

int GoodixTaCore::coreOnAuthStop(int32_t auth_result, uint32_t fid, uint32_t retry_count,
                                 uint64_t* out_lockout_ms) {
    uint8_t buf[56]{};
    initHeader(buf, kTargetCore, kCmdCoreAuthStop);
    writeU32(buf, 0x1c, static_cast<uint32_t>(auth_result));
    writeU32(buf, 0x20, fid);
    writeU32(buf, 0x24, retry_count);
    int ret = invokeCommand(buf, sizeof(buf));
    if (out_lockout_ms) *out_lockout_ms = readU64(buf, 0x28);
    return ret;
}

int GoodixTaCore::init() {
    int ret = loadQseeApi();
    if (ret != 0) return ret;

    ret = devOpen();
    if (ret != 0) return ret;

    ret = devEnable();
    if (ret != 0) return ret;

    ret = devEnablePower();
    if (ret != 0) return ret;

    ret = devReset();
    if (ret != 0) return ret;

    ret = allocCmdDmaBuf(kCmdDmaBufSize);
    if (ret != 0) return ret;

    devControlSpiClock(true);
    ret = startTa();
    devControlSpiClock(false);
    if (ret != 0) return ret;

    ret = sensorDoResetBeforeWakeup(255);
    if (ret != 0) {
        ALOGE("sensorDoResetBeforeWakeup failed: %d", ret);
        return ret;
    }

    ret = sensorDoWakeup(255, nullptr);
    if (ret != 0) {
        ALOGE("sensorDoWakeup failed: %d", ret);
        return ret;
    }

    ret = sensorDetect();
    if (ret != 0) {
        ALOGE("sensorDetect failed: %d", ret);
        return ret;
    }

    ret = sensorInit();
    if (ret != 0) {
        ALOGE("sensorInit failed: %d", ret);
        return ret;
    }

    ret = algoInit();
    if (ret != 0) {
        ALOGE("algoInit failed: %d", ret);
        return ret;
    }

    devEnableIrq();
    sensorSleep();

    mStopWorker = false;
    mWorker = std::thread(&GoodixTaCore::workerLoop, this);
    ALOGI("GoodixTaCore OSS initialized cleanly (zero libgf_hal.so, zero GdxEnc, zero fx.tunnel)");
    return 0;
}

void GoodixTaCore::deinit() {
    {
        std::lock_guard<std::mutex> lock(mStateMutex);
        mStopWorker = true;
        mCancelRequested = true;
    }
    mWorkerCv.notify_all();
    mUiReadyCv.notify_all();
    if (mWorker.joinable()) {
        mWorker.join();
    }

    devDisableIrq();
    sensorSleep();
    stopTa();
    freeCmdDmaBuf();
    devDisablePower();
    devDisable();
    devClose();

    if (mQseeLib) {
        dlclose(mQseeLib);
        mQseeLib = nullptr;
    }
}

void GoodixTaCore::setNotify(fingerprint_notify_t cb) {
    std::lock_guard<std::mutex> lock(mNotifyMutex);
    mNotify = cb;
}

void GoodixTaCore::emitAcquired(int32_t code) {
    fingerprint_notify_t cb = nullptr;
    {
        std::lock_guard<std::mutex> lock(mNotifyMutex);
        cb = mNotify;
    }
    if (!cb) return;
    fingerprint_msg_t msg{};
    msg.type = FINGERPRINT_ACQUIRED;
    msg.data.acquired.acquired_info = static_cast<fingerprint_acquired_info_t>(code);
    cb(&msg);
}

void GoodixTaCore::emitError(fingerprint_error_t err) {
    fingerprint_notify_t cb = nullptr;
    {
        std::lock_guard<std::mutex> lock(mNotifyMutex);
        cb = mNotify;
    }
    if (!cb) return;
    fingerprint_msg_t msg{};
    msg.type = FINGERPRINT_ERROR;
    msg.data.error = err;
    cb(&msg);
}

int GoodixTaCore::setActiveGroup(uint32_t gid, const char* store_path) {
    mActiveGid = gid;
    uint8_t buf[288]{};
    initHeader(buf, kTargetCore, kCmdCoreSetActiveGroup);
    writeU32(buf, 0x1c, gid);
    if (store_path && store_path[0] != '\0') {
        size_t len = strnlen(store_path, 255);
        memcpy(buf + 0x20, store_path, len);
    }
    int ret = invokeCommand(buf, sizeof(buf));
    sync();
    return ret;
}

uint64_t GoodixTaCore::generateChallenge() {
    uint8_t buf[40]{};
    initHeader(buf, kTargetCore, kCmdCoreGenChallenge);
    int ret = invokeCommand(buf, sizeof(buf));
    return ret == 0 ? readU64(buf, 0x20) : 0;
}

int GoodixTaCore::revokeChallenge(uint64_t challenge) {
    uint8_t buf[40]{};
    initHeader(buf, kTargetCore, kCmdCoreRevokeChallenge);
    writeU64(buf, 0x20, challenge);
    return invokeCommand(buf, sizeof(buf));
}

uint64_t GoodixTaCore::getAuthenticatorId() {
    uint8_t buf[40]{};
    initHeader(buf, kTargetCore, kCmdCoreGetAuthId);
    int ret = invokeCommand(buf, sizeof(buf));
    return ret == 0 ? readU64(buf, 0x20) : 0;
}

uint64_t GoodixTaCore::invalidateAuthenticatorId() {
    uint8_t buf[40]{};
    initHeader(buf, kTargetCore, kCmdCoreInvalidateAuthId);
    int ret = invokeCommand(buf, sizeof(buf));
    return ret == 0 ? readU64(buf, 0x20) : 0;
}

int GoodixTaCore::resetLockout(const hw_auth_token_t* hat) {
    if (!hat) return -EINVAL;
    uint8_t buf[100]{};
    initHeader(buf, kTargetCore, kCmdCoreResetLockout);
    memcpy(buf + 0x1c, hat, sizeof(hw_auth_token_t));
    return invokeCommand(buf, sizeof(buf));
}

int GoodixTaCore::enumerate(fingerprint_finger_id_t* out_fids, uint32_t* out_count) {
    uint8_t buf[112]{};
    initHeader(buf, kTargetCore, kCmdCoreEnumerate);
    int ret = invokeCommand(buf, sizeof(buf));
    uint32_t found = 0;
    if (ret == 0 && out_fids) {
        uint32_t max_out = out_count ? *out_count : NUM_FINGERS;
        if (max_out > 10) max_out = 10;
        for (uint32_t i = 0; i < 10 && found < max_out; ++i) {
            uint32_t fid = readU32(buf, 0x48 + i * 4);
            if (fid != 0) {
                out_fids[found++].fid = fid;
            }
        }
    }
    if (out_count) *out_count = found;
    return ret;
}

int GoodixTaCore::removeTemplates(uint32_t gid, uint32_t fid) {
    uint8_t buf[120]{};
    initHeader(buf, kTargetCore, kCmdCoreRemove);
    writeU32(buf, 0x1c, gid);
    writeU32(buf, 0x20, fid);
    return invokeCommand(buf, sizeof(buf));
}

int GoodixTaCore::saveTemplates(uint32_t gid, uint32_t fid) {
    uint8_t buf[36]{};
    initHeader(buf, kTargetCore, kCmdCoreSaveTemplates);
    writeU32(buf, 0x1c, gid);
    writeU32(buf, 0x20, fid);
    return invokeCommand(buf, sizeof(buf));
}

int GoodixTaCore::authenticate(uint64_t operation_id, uint32_t gid) {
    uint8_t buf[48]{};
    initHeader(buf, kTargetCore, kCmdCoreAuthenticate);
    writeU32(buf, 0x1c, gid);
    writeU64(buf, 0x20, operation_id);
    int ret = invokeCommand(buf, sizeof(buf));
    if (ret != 0) {
        ALOGE("authenticate TA cmd failed: %d", ret);
        if (ret == kGfErrLockoutTemp || ret == kGfErrLockoutPerm) {
            emitError(FINGERPRINT_ERROR_LOCKOUT);
        }
        return ret;
    }

    mCancelRequested = false;
    mFingerUp = false;
    mMode = Mode::Authenticate;
    emitAcquired(1021);  // ready for auth
    return 0;
}

int GoodixTaCore::enroll(const hw_auth_token_t* hat, uint32_t gid, uint32_t /*timeout_sec*/) {
    if (!hat) return -EINVAL;
    uint8_t buf[108]{};
    initHeader(buf, kTargetCore, kCmdCoreEnroll);
    writeU32(buf, 0x1c, gid);
    memcpy(buf + 0x20, hat, sizeof(hw_auth_token_t));
    int ret = invokeCommand(buf, sizeof(buf));
    if (ret != 0) {
        ALOGE("enroll TA cmd failed: %d", ret);
        return ret;
    }

    mCancelRequested = false;
    mFingerUp = false;
    mMode = Mode::Enroll;
    return 0;
}

int GoodixTaCore::cancel() {
    mCancelRequested = true;
    mMode = Mode::Idle;
    {
        std::lock_guard<std::mutex> lock(mStateMutex);
        mPendingFingerDown = false;
    }
    mUiReadyCv.notify_all();
    mWorkerCv.notify_all();
    emitError(FINGERPRINT_ERROR_CANCELED);
    return 0;
}

void GoodixTaCore::onFingerDown() {
    mFingerUp = false;
    mFingerDown = true;
    if (mMode.load() != Mode::Idle) {
        {
            std::lock_guard<std::mutex> lock(mStateMutex);
            mPendingFingerDown = true;
        }
        mWorkerCv.notify_one();
    }
    emitAcquired(1022);
}

void GoodixTaCore::onFingerUp() {
    mFingerDown = false;
    mFingerUp = true;
    mUiReady = false;
    mUiReadyCv.notify_all();
    emitAcquired(1023);
}

void GoodixTaCore::onUiReady(int32_t param) {
    {
        std::lock_guard<std::mutex> lock(mStateMutex);
        mUiReady = true;
    }
    mUiReadyCv.notify_all();
    emitAcquired(param == 6 ? 1050 : 1020);
}

void GoodixTaCore::onUiClear() {
    std::lock_guard<std::mutex> lock(mStateMutex);
    mUiReady = false;
}

bool GoodixTaCore::waitUiReady(int timeout_ms) {
    std::unique_lock<std::mutex> lock(mStateMutex);
    return mUiReadyCv.wait_for(lock, std::chrono::milliseconds(timeout_ms), [this]() {
        return mUiReady.load() || mFingerUp.load() || mCancelRequested.load() || mStopWorker;
    }) && mUiReady.load() && !mFingerUp.load() && !mCancelRequested.load();
}

void GoodixTaCore::workerLoop() {
    while (true) {
        {
            std::unique_lock<std::mutex> lock(mStateMutex);
            mWorkerCv.wait(lock, [this]() { return mPendingFingerDown || mStopWorker; });
            if (mStopWorker) return;
            mPendingFingerDown = false;
        }

        Mode mode = mMode.load();
        if (mode == Mode::Authenticate) {
            handleAuthFingerDown();
        } else if (mode == Mode::Enroll) {
            handleEnrollFingerDown();
        }
    }
}

void GoodixTaCore::handleAuthFingerDown() {
    auto t0 = std::chrono::steady_clock::now();

    if (sensorWakeup() != 0) {
        ALOGE("auth: sensorWakeup failed");
        return;
    }

    if (!waitUiReady(350)) {
        ALOGD("auth: aborted while waiting for LHBM UI ready");
        sensorSleep();
        return;
    }

    uint32_t gid = 0;
    uint32_t fid = 0;
    hw_auth_token_t hat{};
    int32_t last_res = -1;
    uint32_t retry = 0;

    for (; retry < 5; ++retry) {
        if (mCancelRequested.load() || mFingerUp.load()) {
            break;
        }
        int cap_ret = sensorCaptureImage(2, retry);
        if (cap_ret != 0) {
            last_res = cap_ret;
            ALOGW("auth: captureImage(retry=%u) err=%d", retry, cap_ret);
            continue;
        }
        if (mCancelRequested.load() || mFingerUp.load()) {
            break;
        }

        bool need_retry = false;
        last_res = algoAuthImage(retry, &gid, &fid, &hat, &need_retry);
        if (last_res == 0 && fid != 0) {
            mMode = Mode::Idle;
            // Signal ACQUIRED_GOOD first so SystemUI's udfps.uithread unconfigures LHBM
            // before hideUdfpsOverlay() runs on the main thread.
            emitAcquired(FINGERPRINT_ACQUIRED_GOOD);
            break;
        }

        if (!need_retry) {
            emitAcquired(FINGERPRINT_ACQUIRED_GOOD);
            break;
        }
    }

    uint64_t lockout_ms = 0;
    int stop_ret = coreOnAuthStop(last_res, fid, retry, &lockout_ms);
    sensorSleep();

    if (last_res == 0 && fid != 0) {
        auto dt = std::chrono::duration_cast<std::chrono::milliseconds>(
                          std::chrono::steady_clock::now() - t0)
                          .count();
        ALOGI("auth: MATCHED fid=%u retry=%u total=%lld ms (zero GdxEnc)", fid, retry,
              static_cast<long long>(dt));

        fingerprint_notify_t cb = nullptr;
        {
            std::lock_guard<std::mutex> lock(mNotifyMutex);
            cb = mNotify;
        }
        if (cb) {
            fingerprint_msg_t msg{};
            msg.type = FINGERPRINT_AUTHENTICATED;
            msg.data.authenticated.finger.fid = fid;
            memcpy(&msg.data.authenticated.hat, &hat, sizeof(hw_auth_token_t));
            cb(&msg);
        }
        return;
    }

    if (last_res != 0 && !mCancelRequested.load() && !mFingerUp.load()) {
        if (stop_ret == kGfErrLockoutTemp || stop_ret == kGfErrLockoutPerm) {
            mMode = Mode::Idle;
            emitError(FINGERPRINT_ERROR_LOCKOUT);
        } else {
            fingerprint_notify_t cb = nullptr;
            {
                std::lock_guard<std::mutex> lock(mNotifyMutex);
                cb = mNotify;
            }
            if (cb) {
                fingerprint_msg_t msg{};
                msg.type = FINGERPRINT_AUTHENTICATED;
                msg.data.authenticated.finger.fid = 0;  // not matched
                cb(&msg);
            }
        }
    }
}

void GoodixTaCore::handleEnrollFingerDown() {
    if (sensorWakeup() != 0) {
        ALOGE("enroll: sensorWakeup failed");
        return;
    }

    if (!waitUiReady(350)) {
        sensorSleep();
        return;
    }

    int cap_ret = sensorCaptureImage(1, 0);
    if (cap_ret != 0) {
        ALOGW("enroll: captureImage failed: %d", cap_ret);
        emitAcquired(FINGERPRINT_ACQUIRED_INSUFFICIENT);
        sensorSleep();
        return;
    }

    emitAcquired(FINGERPRINT_ACQUIRED_GOOD);
    uint32_t gid = 0;
    uint32_t fid = 0;
    uint16_t remaining = 0;
    int res = algoEnrollImage(&gid, &fid, &remaining);
    sensorSleep();

    if (res != 0) {
        ALOGW("enroll: enrollImage failed: %d", res);
        emitAcquired(FINGERPRINT_ACQUIRED_PARTIAL);
        return;
    }

    if (remaining == 0) {
        saveTemplates(gid, fid);
        mMode = Mode::Idle;
    }

    fingerprint_notify_t cb = nullptr;
    {
        std::lock_guard<std::mutex> lock(mNotifyMutex);
        cb = mNotify;
    }
    if (cb) {
        fingerprint_msg_t msg{};
        msg.type = FINGERPRINT_TEMPLATE_ENROLLING;
        msg.data.enroll.finger.fid = fid;
        msg.data.enroll.samples_remaining = remaining;
        cb(&msg);
    }
}

}  // namespace yasvara::goodix
