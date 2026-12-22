/*
 * Copyright 2026.
 * This file is part of Amity-esp32.
 * Amity-esp32 is free software: you can redistribute it and/or modify it under the terms of the
 * GNU General Public License as published by the Free Software Foundation, either version 3 of the
 * License, or (at your option) any later version.
 */

#pragma once
// The pinned SDK's ESP32 Wi-Fi commissioning driver for matter_network_change_test,
// which compiles the driver's functions from the SDK (matter_wifi_driver_sdk.json).
// Here are its class and what the functions use: the key-value store, the
// station and its configuration, which the test implements. The CHIP fakes'
// scripted driver and connectivity manager step aside for these, so
// consortium_network.cpp, included after this header, runs on the SDK's driver.
#include "platform/CHIPDeviceLayer.h"
#include "platform/ESP32/NetworkCommissioningDriver.h"
#include <algorithm>
#include <cstring>
#include <limits>
#include <string>

typedef struct {
    uint8_t ssid[33];
} wifi_ap_record_t;
extern "C" esp_err_t esp_wifi_set_config(wifi_interface_t interface, wifi_config_t *conf);
extern "C" esp_err_t esp_wifi_sta_get_ap_info(wifi_ap_record_t *ap_info);
extern "C" esp_err_t esp_wifi_disconnect(void);
enum {
    WIFI_REASON_MIC_FAILURE = 14,
    WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT = 15,
    WIFI_REASON_NO_AP_FOUND = 201,
    WIFI_REASON_AUTH_FAIL = 202,
    WIFI_REASON_HANDSHAKE_TIMEOUT = 204,
    WIFI_REASON_CONNECTION_FAIL = 205,
};

#define CHIP_ERROR_BUFFER_TOO_SMALL CHIP_CORE_ERROR(0x19)
#define CHIP_ERROR_PERSISTED_STORAGE_VALUE_NOT_FOUND CHIP_CORE_ERROR(0xa0)
#define ERR_OK 0

#define VerifyOrReturnError(expr, code) \
    do {                                \
        if (!(expr)) return code;       \
    } while (false)
#define VerifyOrExit(expr, action) \
    do {                           \
        if (!(expr)) {             \
            action;                \
            goto exit;             \
        }                          \
    } while (false)
#define ReturnErrorOnFailure(expr) \
    do {                           \
        const auto err_ = (expr);  \
        if (err_ != CHIP_NO_ERROR) return err_; \
    } while (false)
#define TEMPORARY_RETURN_IGNORED (void)
#define ChipLogError(...) ((void)0)
#define ChipLogProgress(...) ((void)0)

namespace chip {

template <class T, class U> bool CanCastTo(U value) { return value <= std::numeric_limits<T>::max(); }

namespace DeviceLayer {

namespace Internal {
inline constexpr size_t kMaxWiFiSSIDLength = 32;
inline constexpr size_t kMaxWiFiKeyLength = 64;
struct ESP32Utils {
    static bool IsStationProvisioned();
    static CHIP_ERROR IsStationConnected(bool &connected);
    static CHIP_ERROR ClearWiFiStationProvision();
    static CHIP_ERROR MapError(esp_err_t error) { return error == ESP_OK ? CHIP_NO_ERROR : CHIP_ERROR_INTERNAL; }
};
}  // namespace Internal

namespace PersistedStorage {
struct KeyValueStore {
    CHIP_ERROR Get(const char *key, void *value, size_t size, size_t *read = nullptr);
    CHIP_ERROR Put(const char *key, const void *value, size_t size);
    CHIP_ERROR Delete(const char *key);
};
KeyValueStore &KeyValueStoreMgr();
}  // namespace PersistedStorage

struct SdkConnectivityManager {
    enum WiFiStationMode { kWiFiStationMode_Disabled, kWiFiStationMode_Enabled };
    CHIP_ERROR SetWiFiStationMode(WiFiStationMode mode);
};
SdkConnectivityManager &SdkConnectivityMgr();

namespace NetworkCommissioning {

inline constexpr char kWiFiSSIDKeyName[] = "wifi-ssid";
inline constexpr char kWiFiCredentialsKeyName[] = "wifi-pass";
inline constexpr uint8_t kWiFiConnectNetworkTimeoutSeconds = 30;
struct NetworkStatusChangeCallback;

class SdkWiFiDriver final {
public:
    using ConnectCallback = Internal::WirelessDriver::ConnectCallback;
    class WiFiNetworkIterator final : public NetworkIterator {
    public:
        explicit WiFiNetworkIterator(SdkWiFiDriver *driver) : mDriver(driver) {}
        size_t Count() override;
        bool Next(Network &item) override;
        void Release() override { delete this; }

    private:
        SdkWiFiDriver *mDriver;
        bool mExhausted = false;
    };
    struct WiFiNetwork {
        char ssid[DeviceLayer::Internal::kMaxWiFiSSIDLength];
        uint8_t ssidLen = 0;
        char credentials[DeviceLayer::Internal::kMaxWiFiKeyLength];
        uint8_t credentialsLen = 0;
    };

    NetworkIterator *GetNetworks() { return new WiFiNetworkIterator(this); }
    CHIP_ERROR Init(NetworkStatusChangeCallback *callback);
    CHIP_ERROR CommitConfiguration();
    CHIP_ERROR RevertConfiguration();
    Status RemoveNetwork(ByteSpan networkId, MutableCharSpan &outDebugText, uint8_t &outNetworkIndex);
    void ConnectNetwork(ByteSpan networkId, ConnectCallback *callback);
    Status AddOrUpdateNetwork(ByteSpan ssid, ByteSpan credentials, MutableCharSpan &outDebugText,
                              uint8_t &outNetworkIndex);
    CHIP_ERROR ConnectWiFiNetwork(const char *ssid, uint8_t ssidLen, const char *key, uint8_t keyLen);
    void OnConnectWiFiNetwork();
    void OnConnectWiFiNetworkFailed();
    static void OnConnectWiFiNetworkFailed(chip::System::Layer *aLayer, void *aAppState);
    static SdkWiFiDriver &GetInstance();

private:
    bool NetworkMatch(const WiFiNetwork &network, ByteSpan networkId);
    CHIP_ERROR BackupConfiguration();

    WiFiNetwork mStagingNetwork;
    void *mpScanCallback = nullptr;
    ConnectCallback *mpConnectCallback = nullptr;
    NetworkStatusChangeCallback *mpStatusChangeCallback = nullptr;
    uint16_t mLastDisconnectedReason = 0;
};

}  // namespace NetworkCommissioning
}  // namespace DeviceLayer
}  // namespace chip

#define ESPWiFiDriver SdkWiFiDriver
#define ConnectivityManager SdkConnectivityManager
#define ConnectivityMgr SdkConnectivityMgr

// The SDK's file-scope lookups.
using namespace chip;
using namespace chip::DeviceLayer::Internal;
using namespace chip::DeviceLayer::NetworkCommissioning;
