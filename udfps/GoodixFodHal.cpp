/*
 * Clean-room OSS replacement for fingerprint.goodix_fod.default.so (Step 2 + Step 3)
 *
 * Eliminates:
 *   - Proprietary libgf_hal.so (362 KB) completely
 *   - Legacy HIDL dependencies (libhidlbase, libhwbinder, libhidltransport, libion)
 *   - Unused MIUI fx.tunnel Binder service, GdxEnc 27-line hex dump, SZProductTest, HalDump
 *
 * Links only liblog + libc++ + libc + libm + libdl (dlopens libQSEEComAPI.so).
 */

#define LOG_TAG "GoodixFodHal"

#include <android/log.h>
#include <errno.h>
#include <hardware/hardware.h>
#include <hardware/hw_auth_token.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <cstdint>
#include <memory>

#include "GoodixTaCore.h"
#include "fingerprint-v2.h"

#define ALOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)
#define ALOGE(...) __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, __VA_ARGS__)

namespace {

std::unique_ptr<yasvara::goodix::GoodixTaCore> gCore;
uint32_t gActiveGroupId = 0;

int fp_close(hw_device_t* dev) {
    if (!dev || !gCore) {
        ALOGE("fp_close: no device");
        return -1;
    }

    gCore->deinit();
    gCore.reset();
    free(dev);
    return 0;
}

int fp_set_notify(fingerprint_device_t* dev, fingerprint_notify_t notify) {
    dev->notify = notify;
    gCore->setNotify(notify);
    return 0;
}

uint64_t fp_generate_challenge(fingerprint_device_t* dev) {
    uint64_t challenge = gCore->generateChallenge();

    fingerprint_msg_t msg{};
    msg.type = FINGERPRINT_CHALLENGE_GENERATED;
    msg.data.challenge.value = challenge;
    if (dev->notify) {
        dev->notify(&msg);
    }
    return 0;
}

int fp_revoke_challenge(fingerprint_device_t* dev, uint64_t challenge) {
    int ret = gCore->revokeChallenge(challenge);
    if (ret == 0) {
        fingerprint_msg_t msg{};
        msg.type = FINGERPRINT_CHALLENGE_REVOKED;
        msg.data.challenge.value = challenge;
        if (dev->notify) {
            dev->notify(&msg);
        }
    } else {
        ALOGE("revokeChallenge error: %d", ret);
    }
    return ret;
}

int fp_enroll(fingerprint_device_t* /*dev*/, const hw_auth_token_t* hat) {
    int ret = gCore->enroll(hat, gActiveGroupId, 60);
    if (ret != 0) {
        ALOGE("enroll error: %d", ret);
    }
    return ret;
}

uint64_t fp_get_authenticator_id(fingerprint_device_t* dev) {
    uint64_t auth_id = gCore->getAuthenticatorId();

    fingerprint_msg_t msg{};
    msg.type = FINGERPRINT_AUTHENTICATOR_ID_RETRIEVED;
    msg.data.authenticator.id = auth_id;
    if (dev->notify) {
        dev->notify(&msg);
    }
    return 0;
}

uint64_t fp_invalidate_authenticator_id(fingerprint_device_t* dev) {
    uint64_t auth_id = gCore->invalidateAuthenticatorId();

    fingerprint_msg_t msg{};
    msg.type = FINGERPRINT_AUTHENTICATOR_ID_INVALIDATED;
    msg.data.authenticator.id = auth_id;
    if (dev->notify) {
        dev->notify(&msg);
    }
    return 0;
}

int fp_cancel(fingerprint_device_t* /*dev*/) {
    return gCore->cancel();
}

int fp_enumerate(fingerprint_device_t* dev) {
    fingerprint_finger_id_t fids[NUM_FINGERS]{};
    uint32_t count = NUM_FINGERS;

    fingerprint_msg_t msg{};
    msg.type = FINGERPRINT_TEMPLATE_ENUMERATING;

    int ret = gCore->enumerate(fids, &count);
    if (ret == 0) {
        uint32_t limit = count < NUM_FINGERS ? count : NUM_FINGERS;
        for (uint32_t i = 0; i < limit; ++i) {
            msg.data.enumerated.fingers[i] = fids[i];
        }
    } else {
        ALOGE("enumerate error: %d", ret);
    }

    if (dev->notify) {
        dev->notify(&msg);
    }
    return ret;
}

int fp_remove(fingerprint_device_t* dev, uint32_t* fids, uint32_t count) {
    fingerprint_msg_t msg{};
    msg.type = FINGERPRINT_TEMPLATE_REMOVED;

    uint32_t out_idx = 0;
    uint32_t limit = count < NUM_FINGERS ? count : NUM_FINGERS;
    for (uint32_t i = 0; i < limit; ++i) {
        int ret = gCore->removeTemplates(gActiveGroupId, fids[i]);
        if (ret == 0) {
            msg.data.removed.fingers[out_idx++].fid = fids[i];
        } else {
            ALOGE("removeTemplates(%u) error: %d", fids[i], ret);
        }
    }

    if (dev->notify) {
        dev->notify(&msg);
    }
    return 0;
}

int fp_set_active_group(fingerprint_device_t* /*dev*/, uint32_t userid, const char* store_path) {
    gActiveGroupId = userid;
    int ret = gCore->setActiveGroup(userid, store_path);
    sync();
    return ret;
}

int fp_authenticate(fingerprint_device_t* /*dev*/, uint64_t operation_id) {
    int ret = gCore->authenticate(operation_id, gActiveGroupId);
    if (ret != 0) {
        ALOGE("authenticate error: %d", ret);
    }
    return ret;
}

int fp_reset_lockout(fingerprint_device_t* dev, const hw_auth_token_t* hat) {
    int ret = gCore->resetLockout(hat);
    if (ret != 0) {
        ALOGE("resetLockout error: %d", ret);
    }
    fingerprint_msg_t msg{};
    msg.type = FINGERPRINT_RESET_LOCKOUT;
    if (dev->notify) {
        dev->notify(&msg);
    }
    return ret;
}

void fp_on_pointer_down(fingerprint_device_t*, int32_t, int32_t, int32_t, float, float) {}
void fp_on_pointer_up(fingerprint_device_t*, int32_t) {}

int fp_ext_cmd(fingerprint_device_t* dev, int32_t cmd, int32_t param) {
    uint8_t op = static_cast<uint8_t>(cmd & 0xff);

    if (op == 1) {
        if (param == 1) {
            gCore->onFingerDown();
        } else if (param == 0) {
            gCore->onFingerUp();
        } else if (dev->notify) {
            fingerprint_msg_t msg{};
            msg.type = FINGERPRINT_ACQUIRED;
            dev->notify(&msg);
        }
    } else if (op == 10) {
        if (param == 0) {
            gCore->onUiClear();
        } else {
            gCore->onUiReady(param);
        }
    }

    return 0;
}

int fp_open(const hw_module_t* module, const char* /*id*/, hw_device_t** device) {
    if (!device) {
        ALOGE("NULL device on open");
        return -EINVAL;
    }

    auto* dev = static_cast<fingerprint_device_t*>(calloc(1, sizeof(fingerprint_device_t)));
    if (!dev) {
        ALOGE("out of memory");
        return -ENOMEM;
    }

    dev->common.tag = HARDWARE_DEVICE_TAG;
    dev->common.version = FINGERPRINT_MODULE_API_VERSION_2_1;
    dev->common.module = const_cast<hw_module_t*>(module);
    dev->common.close = fp_close;

    dev->set_notify = fp_set_notify;
    dev->generate_challenge = fp_generate_challenge;
    dev->revoke_challenge = fp_revoke_challenge;
    dev->enroll = fp_enroll;
    dev->get_authenticator_id = fp_get_authenticator_id;
    dev->invalidate_authenticator_id = fp_invalidate_authenticator_id;
    dev->cancel = fp_cancel;
    dev->enumerate = fp_enumerate;
    dev->remove = fp_remove;
    dev->set_active_group = fp_set_active_group;
    dev->authenticate = fp_authenticate;
    dev->reset_lockout = fp_reset_lockout;
    dev->onPointerDown = fp_on_pointer_down;
    dev->onPointerUp = fp_on_pointer_up;
    dev->extCmd = fp_ext_cmd;

    if (gCore) {
        gCore->deinit();
        gCore.reset();
    }

    gCore = std::make_unique<yasvara::goodix::GoodixTaCore>();
    int ret = gCore->init();
    if (ret != 0) {
        ALOGE("GoodixTaCore::init failed: %d", ret);
        gCore.reset();
        free(dev);
        return ret;
    }

    *device = &dev->common;
    ALOGI("Opened full-OSS Goodix FOD HAL (zero libgf_hal, zero HIDL, zero fx.tunnel, zero GdxEnc)");
    return 0;
}

hw_module_methods_t gFingerprintModuleMethods = {
        .open = fp_open,
};

}  // namespace

extern "C" fingerprint_module_t HAL_MODULE_INFO_SYM = {
        .common =
                {
                        .tag = HARDWARE_MODULE_TAG,
                        .module_api_version = FINGERPRINT_MODULE_API_VERSION_2_1,
                        .hal_api_version = HARDWARE_HAL_API_VERSION,
                        .id = FINGERPRINT_HARDWARE_MODULE_ID,
                        .name = "Goodix FOD Fingerprint HAL (Full OSS)",
                        .author = "Yasvara OS",
                        .methods = &gFingerprintModuleMethods,
                },
};
