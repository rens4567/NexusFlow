#pragma once

#include <windows.h>
#include <string>

struct PhoneBridgeStatus {
    bool running = false;
    bool paired = false;
    bool connected = false;
    bool remotePowerEnabled = true;
    std::wstring savedCode;
    std::wstring deviceName;
    std::wstring statusText;
    std::wstring macAddress;
    unsigned long long lastNotifMs = 0;
    unsigned long long lastCmdMs = 0;
};

void StartPhoneBridge();
void StopPhoneBridge();
void ApplyPhoneBridgeEnabled(bool enabled);
void ApplyPhoneRemotePowerEnabled(bool enabled);
void PairPhoneWithCode(const std::wstring& code6);
void UnpairPhoneBridge();
PhoneBridgeStatus GetPhoneBridgeStatus();
bool SendPhoneNotificationReply(const std::wstring& replyId, const std::wstring& text);
bool SendPhoneMarkRead(const std::wstring& replyId);
