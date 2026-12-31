#pragma once

#include <windows.h>
#include <cstdint>
#include <string>

struct PhoneTransferOffer {
    bool active = false;
    std::wstring xferId;
    std::wstring fileName;
    uint64_t totalBytes = 0;
};

struct PhoneTransferProgress {
    bool active = false;
    bool upload = false; // true = PC -> Phone, false = Phone -> PC
    std::wstring fileName;
    uint64_t doneBytes = 0;
    uint64_t totalBytes = 0;
    double mbps = 0.0;
};

struct PhoneBridgeStatus {
    bool running = false;
    bool paired = false;
    bool connected = false;
    bool remotePowerEnabled = true;
    bool autoAcceptFiles = false;
    std::wstring savedCode;
    std::wstring deviceName;
    std::wstring statusText;
    std::wstring macAddress;
    std::wstring receiveDir;
    std::wstring lastReceivedText;
    std::wstring lastSentText;
    std::wstring lastReceivedFilePath;
    std::wstring lastTransferStatus;
    PhoneTransferOffer pendingOffer;
    PhoneTransferProgress xferProgress;
    unsigned long long lastNotifMs = 0;
    unsigned long long lastCmdMs = 0;
};

void StartPhoneBridge();
void StopPhoneBridge();
void ApplyPhoneBridgeEnabled(bool enabled);
void ApplyPhoneRemotePowerEnabled(bool enabled);
void ApplyPhoneFileSettings(bool autoAcceptFiles, const std::wstring& receiveDir);
std::wstring GetDefaultPhoneReceiveDir();
void PairPhoneWithCode(const std::wstring& code6);
void UnpairPhoneBridge();
PhoneBridgeStatus GetPhoneBridgeStatus();
bool SendPhoneNotificationReply(const std::wstring& replyId, const std::wstring& text);
bool SendPhoneMarkRead(const std::wstring& replyId);
bool SendTextToPhone(const std::wstring& text);
bool SendClipboardTextToPhone(HWND ownerHwnd = nullptr);
bool SendFileToPhone(const std::wstring& filePath);
bool AcceptPendingPhoneFile();
void RejectPendingPhoneFile();
