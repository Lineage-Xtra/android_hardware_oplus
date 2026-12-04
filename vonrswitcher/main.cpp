/*
 * SPDX-FileCopyrightText: 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#define LOG_TAG "vonrswitcher"

#include <android-base/logging.h>
#include <android-base/properties.h>
#include <android/binder_manager.h>
#include <android/binder_process.h>

#include <aidl/vendor/oplus/hardware/radio/BnOplusRadioIndication.h>
#include <aidl/vendor/oplus/hardware/radio/BnOplusRadioResponse.h>
#include <aidl/vendor/oplus/hardware/radio/IOplusRadio.h>

#include <array>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <optional>
#include <string>
#include <thread>

using aidl::vendor::oplus::hardware::radio::BnOplusRadioIndication;
using aidl::vendor::oplus::hardware::radio::BnOplusRadioResponse;
using aidl::vendor::oplus::hardware::radio::IOplusRadio;
using aidl::vendor::oplus::hardware::radio::Oem_key_log_err_msg_type;
using aidl::vendor::oplus::hardware::radio::Oem_log_packet_type;
using aidl::vendor::oplus::hardware::radio::OplusRadioResponseInfo;
using android::base::GetBoolProperty;
using android::base::GetProperty;
using std::chrono_literals::operator""ms;
using std::chrono_literals::operator""s;

namespace {

constexpr auto kIRadioAidlServiceName = "vendor.oplus.hardware.radio.IRadioStable/OplusRadio";
constexpr auto kPropertyVoNrEnabledPrefix = "persist.radio.is_vonr_enabled_";
constexpr int kMaxSimSlot = 2;
constexpr int32_t kOplusRilSerial = 1002;
constexpr int32_t kRadioErrorRequestNotSupported = 6;
// OplusRadioAidlImpl::setPsDetachAttachAction: 1 = PS_ATTACH, 4 = PS_DETACH.
constexpr int32_t kPsActionAttach = 1;
constexpr int32_t kPsActionDetach = 4;
constexpr int kMaxRetries = 30;
constexpr auto kPsReattachDelay = 500ms;
constexpr auto kResponseTimeout = 5s;

/** No-op indication stub required by OplusRadioAidlImpl::setCallback. */
class VoNrRadioIndication : public BnOplusRadioIndication {
  public:
    ndk::ScopedAStatus networkInfoInd(int32_t, const std::vector<std::string>&) override {
        return ndk::ScopedAStatus::ok();
    }
    ndk::ScopedAStatus oemHotswapProcessInd(int32_t, int32_t, int32_t) override {
        return ndk::ScopedAStatus::ok();
    }
    ndk::ScopedAStatus oemHotswapSetInd(int32_t, int32_t) override {
        return ndk::ScopedAStatus::ok();
    }
    ndk::ScopedAStatus oemKeyLogErrInd(int32_t, const Oem_key_log_err_msg_type&) override {
        return ndk::ScopedAStatus::ok();
    }
    ndk::ScopedAStatus oemLargeDataKeyLogErrInd(int32_t, const std::vector<int32_t>&) override {
        return ndk::ScopedAStatus::ok();
    }
    ndk::ScopedAStatus oemLogPacketInd(int32_t, const Oem_log_packet_type&) override {
        return ndk::ScopedAStatus::ok();
    }
    ndk::ScopedAStatus oemPinPukRetryNumInd(int32_t, int32_t, int32_t, int32_t) override {
        return ndk::ScopedAStatus::ok();
    }
    ndk::ScopedAStatus smlDeviceLockInfoChangedInd(int32_t, const std::string&) override {
        return ndk::ScopedAStatus::ok();
    }
    ndk::ScopedAStatus smlEncryptedSerialIdInd(int32_t, const std::vector<std::string>&) override {
        return ndk::ScopedAStatus::ok();
    }
    ndk::ScopedAStatus subsidyDeviceLockInfoChangedInd(int32_t, const std::string&) override {
        return ndk::ScopedAStatus::ok();
    }
    ndk::ScopedAStatus regionlockStatusChangedInd(int32_t,
                                                  const std::vector<uint8_t>&) override {
        return ndk::ScopedAStatus::ok();
    }
    ndk::ScopedAStatus nrEvolutionTypeIndication(int32_t, int32_t) override {
        return ndk::ScopedAStatus::ok();
    }
    ndk::ScopedAStatus singleSimConfigChangedInd(int32_t, int32_t) override {
        return ndk::ScopedAStatus::ok();
    }
    ndk::ScopedAStatus offlineLockStatusChangedInd(int32_t, const std::vector<int32_t>&) override {
        return ndk::ScopedAStatus::ok();
    }
};

/** Synchronous waiter for IOplusRadio VoNR get/set callbacks. */
class VoNrRadioResponse : public BnOplusRadioResponse {
  public:
    void prepare() {
        std::lock_guard<std::mutex> lk(mu_);
        done_ = false;
        error_ = -1;
        vonr_enabled_ = false;
    }

    bool waitForResult(int32_t* error, bool* vonr_enabled = nullptr) {
        std::unique_lock<std::mutex> lk(mu_);
        if (!cv_.wait_for(lk, kResponseTimeout, [this] { return done_; })) {
            return false;
        }
        *error = error_;
        if (vonr_enabled != nullptr) {
            *vonr_enabled = vonr_enabled_;
        }
        return true;
    }

    ndk::ScopedAStatus setCallbackExtResponse() override { return ndk::ScopedAStatus::ok(); }
    ndk::ScopedAStatus setNrModeResponse(const OplusRadioResponseInfo&, int32_t) override {
        return ndk::ScopedAStatus::ok();
    }
    ndk::ScopedAStatus getNrModeResponse(const OplusRadioResponseInfo&, int32_t) override {
        return ndk::ScopedAStatus::ok();
    }
    ndk::ScopedAStatus setModemErrorFatalResponse(const OplusRadioResponseInfo&) override {
        return ndk::ScopedAStatus::ok();
    }
    ndk::ScopedAStatus setVoNrEnabledResponse(const OplusRadioResponseInfo& info) override {
        complete(info.error, false);
        return ndk::ScopedAStatus::ok();
    }
    ndk::ScopedAStatus getVoNrEnabledResponse(const OplusRadioResponseInfo& info,
                                              bool result) override {
        complete(info.error, result);
        return ndk::ScopedAStatus::ok();
    }
    ndk::ScopedAStatus setEccListResponse(const OplusRadioResponseInfo&,
                                          const std::string&) override {
        return ndk::ScopedAStatus::ok();
    }
    ndk::ScopedAStatus SetHsrModeForListeningResponse(const OplusRadioResponseInfo&,
                                                      int32_t) override {
        return ndk::ScopedAStatus::ok();
    }
    ndk::ScopedAStatus SetLogIdForListeningResponse(const OplusRadioResponseInfo&,
                                                    int32_t) override {
        return ndk::ScopedAStatus::ok();
    }
    ndk::ScopedAStatus setSlowStartResponse(const OplusRadioResponseInfo&) override {
        return ndk::ScopedAStatus::ok();
    }
    ndk::ScopedAStatus setCtVolteModeResponse(const OplusRadioResponseInfo&) override {
        return ndk::ScopedAStatus::ok();
    }
    ndk::ScopedAStatus simlockReqResponse(const OplusRadioResponseInfo&,
                                          const std::vector<uint8_t>&) override {
        return ndk::ScopedAStatus::ok();
    }
    ndk::ScopedAStatus updateRegionlockBlobResponse(const OplusRadioResponseInfo&,
                                                    const std::vector<uint8_t>&) override {
        return ndk::ScopedAStatus::ok();
    }
    ndk::ScopedAStatus updateRegionlockStatusResponse(const OplusRadioResponseInfo&,
                                                      const std::vector<uint8_t>&) override {
        return ndk::ScopedAStatus::ok();
    }
    ndk::ScopedAStatus getRegionlockStatusResponse(const OplusRadioResponseInfo&,
                                                   const std::vector<uint8_t>&) override {
        return ndk::ScopedAStatus::ok();
    }
    ndk::ScopedAStatus setNwCongestionCfgResponse(const OplusRadioResponseInfo&,
                                                  const std::vector<uint8_t>&) override {
        return ndk::ScopedAStatus::ok();
    }
    ndk::ScopedAStatus setModemEsimStatusResponse(const OplusRadioResponseInfo&) override {
        return ndk::ScopedAStatus::ok();
    }
    ndk::ScopedAStatus getSimlockOperatorIdResponse(const OplusRadioResponseInfo&,
                                                    int32_t) override {
        return ndk::ScopedAStatus::ok();
    }
    ndk::ScopedAStatus getSimlockFeestateResponse(const OplusRadioResponseInfo&, int32_t) override {
        return ndk::ScopedAStatus::ok();
    }
    ndk::ScopedAStatus setSimlockFeestateResponse(const OplusRadioResponseInfo&) override {
        return ndk::ScopedAStatus::ok();
    }
    ndk::ScopedAStatus getSimlockUnlockStateResponse(const OplusRadioResponseInfo&,
                                                     int32_t) override {
        return ndk::ScopedAStatus::ok();
    }
    ndk::ScopedAStatus setSimlockFactoryResetTimeResponse(const OplusRadioResponseInfo&) override {
        return ndk::ScopedAStatus::ok();
    }
    ndk::ScopedAStatus getSimlockFactoryResetTimeResponse(const OplusRadioResponseInfo&,
                                                          const std::vector<uint8_t>&) override {
        return ndk::ScopedAStatus::ok();
    }
    ndk::ScopedAStatus setSimlockActivateTimeResponse(const OplusRadioResponseInfo&) override {
        return ndk::ScopedAStatus::ok();
    }
    ndk::ScopedAStatus getSimlockActivateTimeResponse(const OplusRadioResponseInfo&,
                                                      const std::vector<uint8_t>&) override {
        return ndk::ScopedAStatus::ok();
    }
    ndk::ScopedAStatus getSimlockFeatureResponse(const OplusRadioResponseInfo&,
                                                 const std::vector<uint8_t>&) override {
        return ndk::ScopedAStatus::ok();
    }
    ndk::ScopedAStatus getSimlockLockMarkResponse(const OplusRadioResponseInfo&,
                                                  const std::vector<uint8_t>&) override {
        return ndk::ScopedAStatus::ok();
    }
    ndk::ScopedAStatus getSimlockDeviceLockStateResponse(const OplusRadioResponseInfo&,
                                                         int32_t) override {
        return ndk::ScopedAStatus::ok();
    }
    ndk::ScopedAStatus getSimlockDeviceLockinfoResponse(const OplusRadioResponseInfo&,
                                                        const std::vector<uint8_t>&) override {
        return ndk::ScopedAStatus::ok();
    }
    ndk::ScopedAStatus getSimlockVersionInfoResponse(const OplusRadioResponseInfo&,
                                                     const std::vector<uint8_t>&) override {
        return ndk::ScopedAStatus::ok();
    }
    ndk::ScopedAStatus getSimlockMaxRetryResponse(const OplusRadioResponseInfo&, int32_t) override {
        return ndk::ScopedAStatus::ok();
    }
    ndk::ScopedAStatus getSimlockCurrentRetryResponse(const OplusRadioResponseInfo&,
                                                      int32_t) override {
        return ndk::ScopedAStatus::ok();
    }
    ndk::ScopedAStatus setPsDetachAttachActionResponse(
            const OplusRadioResponseInfo& info) override {
        complete(info.error, false);
        return ndk::ScopedAStatus::ok();
    }
    ndk::ScopedAStatus unlockRegionlockResponse(const OplusRadioResponseInfo&, int32_t) override {
        return ndk::ScopedAStatus::ok();
    }
    ndk::ScopedAStatus updateRegionlockKeyResponse(const OplusRadioResponseInfo&,
                                                   int32_t) override {
        return ndk::ScopedAStatus::ok();
    }
    ndk::ScopedAStatus getRegionlockSettingDataResponse(const OplusRadioResponseInfo&,
                                                        const std::vector<uint8_t>&) override {
        return ndk::ScopedAStatus::ok();
    }
    ndk::ScopedAStatus setRegionlockSettingDataResponse(const OplusRadioResponseInfo&,
                                                        int32_t) override {
        return ndk::ScopedAStatus::ok();
    }
    ndk::ScopedAStatus setSimlockOfflineLockResponse(const OplusRadioResponseInfo&) override {
        return ndk::ScopedAStatus::ok();
    }
    ndk::ScopedAStatus getSimlockOfflineLockResponse(const OplusRadioResponseInfo&,
                                                     const std::vector<int32_t>&) override {
        return ndk::ScopedAStatus::ok();
    }

  private:
    void complete(int32_t error, bool vonr_enabled) {
        std::lock_guard<std::mutex> lk(mu_);
        error_ = error;
        vonr_enabled_ = vonr_enabled;
        done_ = true;
        cv_.notify_all();
    }

    std::mutex mu_;
    std::condition_variable cv_;
    bool done_ = false;
    int32_t error_ = -1;
    bool vonr_enabled_ = false;
};

std::optional<bool> DesiredVoNrForSlot(int slot) {
    const std::string key = kPropertyVoNrEnabledPrefix + std::to_string(slot);
    if (GetProperty(key, "").empty()) {
        return std::nullopt;
    }
    return GetBoolProperty(key, false);
}

/** Triggers a PS detach/attach so the modem refreshes 5GS/IMS VoNR capability. */
void RefreshPsRegistration(int slot, const std::shared_ptr<IOplusRadio>& radio,
                           const std::shared_ptr<VoNrRadioResponse>& resp_cb) {
    auto send_action = [&](int32_t action, const char* label) {
        resp_cb->prepare();
        int32_t error = -1;
        auto status = radio->setPsDetachAttachAction(kOplusRilSerial, action);
        if (!status.isOk()) {
            LOG(WARNING) << label << " binder call failed for SIM" << slot << ": "
                         << status.getDescription();
            return;
        }
        if (!resp_cb->waitForResult(&error)) {
            LOG(WARNING) << label << " timed out for SIM" << slot;
            return;
        }
        if (error != 0) {
            LOG(WARNING) << label << " failed for SIM" << slot << " (error=" << error << ")";
        } else {
            LOG(INFO) << label << " succeeded for SIM" << slot;
        }
    };

    send_action(kPsActionDetach, "PS_DETACH");
    std::this_thread::sleep_for(kPsReattachDelay);
    send_action(kPsActionAttach, "PS_ATTACH");
}

bool BindSlotRadio(int slot, std::array<std::shared_ptr<IOplusRadio>, kMaxSimSlot>* radios,
                   std::array<std::shared_ptr<VoNrRadioResponse>, kMaxSimSlot>* resp_cbs) {
    if ((*radios)[slot]) {
        return true;
    }

    auto instance = kIRadioAidlServiceName + std::to_string(slot);
    if (!AServiceManager_isDeclared(instance.c_str())) {
        return false;
    }

    auto radio = IOplusRadio::fromBinder(
            ndk::SpAIBinder(AServiceManager_waitForService(instance.c_str())));
    if (!radio) {
        LOG(ERROR) << "Failed to get service " << instance;
        return false;
    }

    auto resp_cb = ndk::SharedRefBase::make<VoNrRadioResponse>();
    auto ind_cb = ndk::SharedRefBase::make<VoNrRadioIndication>();
    auto cb_status = radio->setCallback(resp_cb, ind_cb);
    if (!cb_status.isOk()) {
        LOG(ERROR) << "setCallback failed for SIM" << slot << ": " << cb_status.getDescription();
        return false;
    }

    (*radios)[slot] = std::move(radio);
    (*resp_cbs)[slot] = std::move(resp_cb);
    return true;
}

bool SyncSlotVoNr(int slot, const std::shared_ptr<IOplusRadio>& radio,
                  const std::shared_ptr<VoNrRadioResponse>& resp_cb,
                  std::optional<bool>* synced_value) {
    for (int retry = 0; retry < kMaxRetries; ++retry) {
        auto desired = DesiredVoNrForSlot(slot);
        if (!desired.has_value()) {
            *synced_value = std::nullopt;
            return true;
        }

        resp_cb->prepare();
        int32_t error = -1;
        bool current = false;
        auto get_status = radio->getVoNrEnabled(kOplusRilSerial);
        if (get_status.isOk() && resp_cb->waitForResult(&error, &current) && error == 0 &&
            current == *desired) {
            LOG(INFO) << "SIM" << slot << " VoNR already " << (*desired ? "enabled" : "disabled");
            *synced_value = desired;
            return true;
        }
        if (error == kRadioErrorRequestNotSupported) {
            LOG(INFO) << "getVoNrEnabled not supported for SIM" << slot;
            *synced_value = desired;
            return true;
        }

        resp_cb->prepare();
        error = -1;
        auto set_status = radio->setVoNrEnabled(kOplusRilSerial, *desired);
        if (set_status.isOk() && resp_cb->waitForResult(&error) && error == 0) {
            LOG(INFO) << "Set VoNR " << (*desired ? "enabled" : "disabled") << " for SIM" << slot;
            RefreshPsRegistration(slot, radio, resp_cb);
            *synced_value = desired;
            return true;
        }
        if (error == kRadioErrorRequestNotSupported) {
            LOG(INFO) << "setVoNrEnabled not supported for SIM" << slot;
            *synced_value = desired;
            return true;
        }

        LOG(WARNING) << "setVoNrEnabled(" << *desired << ") failed for SIM" << slot
                     << " (error=" << error << ", retry " << (retry + 1) << "/" << kMaxRetries
                     << ")";
        std::this_thread::sleep_for(1s);
    }

    return false;
}

}  // namespace

int main() {
    ABinderProcess_setThreadPoolMaxThreadCount(1);
    ABinderProcess_startThreadPool();

    int rc = EXIT_SUCCESS;
    std::array<std::shared_ptr<IOplusRadio>, kMaxSimSlot> radios{};
    std::array<std::shared_ptr<VoNrRadioResponse>, kMaxSimSlot> resp_cbs{};
    std::array<std::optional<bool>, kMaxSimSlot> synced_vonr{};

    for (int slot = 0; slot < kMaxSimSlot; ++slot) {
        if (!DesiredVoNrForSlot(slot).has_value() ||
            !AServiceManager_isDeclared((kIRadioAidlServiceName + std::to_string(slot)).c_str())) {
            continue;
        }
        if (!BindSlotRadio(slot, &radios, &resp_cbs) ||
            !SyncSlotVoNr(slot, radios[slot], resp_cbs[slot], &synced_vonr[slot])) {
            rc = EXIT_FAILURE;
        }
    }

    // Re-check once in case the property changed while another slot was syncing.
    for (int slot = 0; slot < kMaxSimSlot; ++slot) {
        auto desired = DesiredVoNrForSlot(slot);
        if (!desired.has_value() || desired == synced_vonr[slot] ||
            !AServiceManager_isDeclared((kIRadioAidlServiceName + std::to_string(slot)).c_str())) {
            continue;
        }
        if (!BindSlotRadio(slot, &radios, &resp_cbs) ||
            !SyncSlotVoNr(slot, radios[slot], resp_cbs[slot], &synced_vonr[slot])) {
            rc = EXIT_FAILURE;
        }
    }

    return rc;
}
