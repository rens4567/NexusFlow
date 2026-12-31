#include "phone_bridge.h"

#include "app_support.h"
#include "dynamic_island.h"

#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
#include <shlobj.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#pragma comment(lib, "ws2_32.lib")
#pragma comment(lib, "iphlpapi.lib")

namespace {

constexpr uint16_t kTcpPort = 47890;
constexpr uint16_t kPhoneUdpPort = 47891;
constexpr uint16_t kPcUdpPort = 47892;

std::atomic<bool> g_running{false};
std::atomic<bool> g_stopping{false};
std::atomic<bool> g_enabled{true};
std::atomic<bool> g_remotePowerEnabled{true};

HANDLE g_serverThread = nullptr;
HANDLE g_wakeEvent = nullptr;

std::mutex g_stateMtx;
std::wstring g_pairToken;
std::wstring g_pairCode;
std::wstring g_deviceName;
std::wstring g_statusText = L"Не подключён (введите код с телефона)";
bool g_connected = false;
int g_phoneNotifAccess = -1; // -1=unknown, 0=disabled, 1=enabled
unsigned long long g_lastNotifMs = 0;
unsigned long long g_lastCmdMs = 0;
ULONGLONG g_lastProbeMs = 0;
int g_pairBurstLeft = 0;
std::wstring g_pendingPairCode;
std::deque<std::string> g_txLines;

std::atomic<bool> g_autoAcceptFiles{false};
std::wstring g_receiveDir;
std::wstring g_lastReceivedText;
std::wstring g_lastSentText;
std::wstring g_lastReceivedFilePath;
std::wstring g_lastTransferStatus;
PhoneTransferOffer g_pendingOffer;
PhoneTransferProgress g_xferProgress;

struct OutboundXfer {
    std::string id;
    bool isFile = false;
    std::wstring name;
    std::wstring filePath;
    std::string textUtf8;
    uint64_t totalBytes = 0;
    ULONGLONG createdMs = 0;
};
std::unordered_map<std::string, OutboundXfer> g_outXfers;
std::atomic<uint64_t> g_xferSeq{1};

void LogBridgeDiag(const std::wstring& line) {
    static std::mutex s_logMtx;
    std::lock_guard<std::mutex> lock(s_logMtx);
    std::wstring path = AppDataDir() + L"\\notif_diag.log";
    HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE | GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return;
    LARGE_INTEGER sz{};
    if (GetFileSizeEx(h, &sz) && sz.QuadPart > 24576) {
        SetFilePointer(h, 0, nullptr, FILE_BEGIN);
        SetEndOfFile(h);
    } else {
        SetFilePointer(h, 0, nullptr, FILE_END);
    }
    SYSTEMTIME st{};
    GetLocalTime(&st);
    wchar_t hdr[48]{};
    _snwprintf_s(hdr, _TRUNCATE, L"%02u:%02u:%02u.%03u ", st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
    std::wstring full = std::wstring(hdr) + L"[BRIDGE] " + line + L"\r\n";
    int n = WideCharToMultiByte(CP_UTF8, 0, full.c_str(), static_cast<int>(full.size()), nullptr, 0, nullptr, nullptr);
    if (n > 0) {
        std::string u8(static_cast<size_t>(n), '\0');
        WideCharToMultiByte(CP_UTF8, 0, full.c_str(), static_cast<int>(full.size()), u8.data(), n, nullptr, nullptr);
        DWORD wr = 0;
        WriteFile(h, u8.data(), static_cast<DWORD>(u8.size()), &wr, nullptr);
    }
    CloseHandle(h);
}

std::string WToUtf8(const std::wstring& ws) {
    if (ws.empty()) return {};
    int len = WideCharToMultiByte(CP_UTF8, 0, ws.c_str(), static_cast<int>(ws.size()), nullptr, 0, nullptr, nullptr);
    if (len <= 0) return {};
    std::string out(static_cast<size_t>(len), '\0');
    WideCharToMultiByte(CP_UTF8, 0, ws.c_str(), static_cast<int>(ws.size()), out.data(), len, nullptr, nullptr);
    return out;
}

std::wstring Utf8ToW(const std::string& s) {
    if (s.empty()) return {};
    int len = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), nullptr, 0);
    if (len <= 0) return {};
    std::wstring out(static_cast<size_t>(len), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), out.data(), len);
    return out;
}

std::wstring CleanCode6(const std::wstring& raw) {
    std::wstring digits;
    for (wchar_t c : raw) {
        if (c >= L'0' && c <= L'9') {
            digits.push_back(c);
            if (digits.size() == 6) break;
        }
    }
    return digits;
}

std::string GenerateTokenHex() {
    LARGE_INTEGER li{};
    QueryPerformanceCounter(&li);
    uint64_t seed = static_cast<uint64_t>(GetTickCount64()) ^
                    (static_cast<uint64_t>(li.QuadPart) * 0x9E3779B97F4A7C15ULL) ^
                    (static_cast<uint64_t>(GetCurrentProcessId()) << 17);
    seed ^= seed >> 30;
    seed *= 0xBF58476D1CE4E5B9ULL;
    seed ^= seed >> 27;
    char buf[32]{};
    _snprintf_s(buf, _TRUNCATE, "%08X%08X", static_cast<uint32_t>(seed >> 32), static_cast<uint32_t>(seed));
    return buf;
}

std::string GetComputerNameUtf8() {
    wchar_t name[MAX_COMPUTERNAME_LENGTH + 1]{};
    DWORD n = ARRAYSIZE(name);
    if (!GetComputerNameW(name, &n) || n == 0) wcscpy_s(name, L"NexusFlow-PC");
    return WToUtf8(name);
}

struct NetEndpoint {
    uint32_t ipNetOrder = 0;
    uint32_t bcastNetOrder = 0;
    std::string ipStr;
};

std::vector<NetEndpoint> EnumLocalIpv4Broadcasts() {
    std::vector<NetEndpoint> res;
    ULONG sz = 16384;
    std::vector<uint8_t> buf(sz);
    auto* addrs = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buf.data());
    ULONG rc = GetAdaptersAddresses(AF_INET, GAA_FLAG_INCLUDE_PREFIX, nullptr, addrs, &sz);
    if (rc == ERROR_BUFFER_OVERFLOW) {
        buf.resize(sz);
        addrs = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buf.data());
        rc = GetAdaptersAddresses(AF_INET, GAA_FLAG_INCLUDE_PREFIX, nullptr, addrs, &sz);
    }
    if (rc == NO_ERROR) {
        for (auto* a = addrs; a; a = a->Next) {
            if (a->OperStatus != IfOperStatusUp) continue;
            if (a->IfType == IF_TYPE_SOFTWARE_LOOPBACK) continue;
            for (auto* u = a->FirstUnicastAddress; u; u = u->Next) {
                if (!u->Address.lpSockaddr || u->Address.lpSockaddr->sa_family != AF_INET) continue;
                auto* sin = reinterpret_cast<sockaddr_in*>(u->Address.lpSockaddr);
                uint32_t ipHost = ntohl(sin->sin_addr.s_addr);
                // Ignore APIPA 169.254.x.x and loopback
                if ((ipHost >> 24) == 127 || (ipHost >> 16) == 0xA9FE) continue;
                uint8_t prefixLen = u->OnLinkPrefixLength;
                if (prefixLen > 32) prefixLen = 24;
                uint32_t mask = (prefixLen == 0) ? 0u : (~0u << (32 - prefixLen));
                uint32_t bcastHost = ipHost | (~mask);

                NetEndpoint ep;
                ep.ipNetOrder = sin->sin_addr.s_addr;
                ep.bcastNetOrder = htonl(bcastHost);
                char ipBuf[INET_ADDRSTRLEN]{};
                inet_ntop(AF_INET, &sin->sin_addr, ipBuf, sizeof(ipBuf));
                ep.ipStr = ipBuf;
                res.push_back(std::move(ep));
            }
        }
    }
    return res;
}

void CollectLocalMacsAndBcasts(std::string& outMacsCsv, std::string& outBcastsCsv, std::wstring* outPrimaryMacW = nullptr) {
    outMacsCsv.clear();
    outBcastsCsv.clear();
    std::vector<std::string> ethMacs, wifiMacs, bcasts;
    ULONG sz = 16384;
    std::vector<uint8_t> buf(sz);
    auto* addrs = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buf.data());
    ULONG rc = GetAdaptersAddresses(AF_INET, GAA_FLAG_INCLUDE_PREFIX, nullptr, addrs, &sz);
    if (rc == ERROR_BUFFER_OVERFLOW) {
        buf.resize(sz);
        addrs = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buf.data());
        rc = GetAdaptersAddresses(AF_INET, GAA_FLAG_INCLUDE_PREFIX, nullptr, addrs, &sz);
    }
    if (rc == NO_ERROR) {
        for (auto* a = addrs; a; a = a->Next) {
            if (a->OperStatus != IfOperStatusUp) continue;
            if (a->IfType == IF_TYPE_SOFTWARE_LOOPBACK || a->PhysicalAddressLength != 6) continue;
            char mac[24]{};
            _snprintf_s(mac, _TRUNCATE, "%02X:%02X:%02X:%02X:%02X:%02X",
                        a->PhysicalAddress[0], a->PhysicalAddress[1], a->PhysicalAddress[2],
                        a->PhysicalAddress[3], a->PhysicalAddress[4], a->PhysicalAddress[5]);
            if (a->IfType == IF_TYPE_ETHERNET_CSMACD) ethMacs.emplace_back(mac);
            else if (a->IfType == IF_TYPE_IEEE80211) wifiMacs.emplace_back(mac);

            for (auto* u = a->FirstUnicastAddress; u; u = u->Next) {
                if (!u->Address.lpSockaddr || u->Address.lpSockaddr->sa_family != AF_INET) continue;
                auto* sin = reinterpret_cast<sockaddr_in*>(u->Address.lpSockaddr);
                uint32_t ipHost = ntohl(sin->sin_addr.s_addr);
                if ((ipHost >> 24) == 127 || (ipHost >> 16) == 0xA9FE) continue;
                uint8_t prefixLen = u->OnLinkPrefixLength;
                if (prefixLen > 32) prefixLen = 24;
                uint32_t mask = (prefixLen == 0) ? 0u : (~0u << (32 - prefixLen));
                in_addr baddr{};
                baddr.s_addr = htonl(ipHost | (~mask));
                char ipBuf[INET_ADDRSTRLEN]{};
                inet_ntop(AF_INET, &baddr, ipBuf, sizeof(ipBuf));
                bcasts.emplace_back(ipBuf);
            }
        }
    }
    for (const auto& m : ethMacs) {
        if (!outMacsCsv.empty()) outMacsCsv += ",";
        outMacsCsv += m;
    }
    for (const auto& m : wifiMacs) {
        if (!outMacsCsv.empty()) outMacsCsv += ",";
        outMacsCsv += m;
    }
    for (const auto& b : bcasts) {
        if (!outBcastsCsv.empty()) outBcastsCsv += ",";
        outBcastsCsv += b;
    }
    if (outPrimaryMacW) {
        if (!ethMacs.empty()) *outPrimaryMacW = Utf8ToW(ethMacs[0]);
        else if (!wifiMacs.empty()) *outPrimaryMacW = Utf8ToW(wifiMacs[0]);
        else outPrimaryMacW->clear();
    }
}

void ExecutePcPowerActionAsync(const std::string& cmd) {
    std::thread([cmd]() {
        Sleep(240);
        if (cmd == "SLEEP") {
            using PFN_SetSuspendState = BOOLEAN(WINAPI*)(BOOLEAN, BOOLEAN, BOOLEAN);
            HMODULE hPowr = LoadLibraryW(L"powrprof.dll");
            if (hPowr) {
                auto pSuspend = reinterpret_cast<PFN_SetSuspendState>(GetProcAddress(hPowr, "SetSuspendState"));
                if (pSuspend) pSuspend(FALSE, FALSE, FALSE);
                FreeLibrary(hPowr);
            }
            return;
        }
        HANDLE tok = nullptr;
        if (OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &tok)) {
            TOKEN_PRIVILEGES tp{};
            if (LookupPrivilegeValueW(nullptr, SE_SHUTDOWN_NAME, &tp.Privileges[0].Luid)) {
                tp.PrivilegeCount = 1;
                tp.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
                AdjustTokenPrivileges(tok, FALSE, &tp, 0, nullptr, nullptr);
            }
            CloseHandle(tok);
        }
        if (cmd == "REBOOT") {
            ExitWindowsEx(EWX_REBOOT | EWX_FORCEIFHUNG, SHTDN_REASON_MAJOR_APPLICATION);
        } else if (cmd == "SHUTDOWN") {
            if (!ExitWindowsEx(EWX_POWEROFF | EWX_FORCEIFHUNG, SHTDN_REASON_MAJOR_APPLICATION)) {
                ExitWindowsEx(EWX_SHUTDOWN | EWX_FORCEIFHUNG, SHTDN_REASON_MAJOR_APPLICATION);
            }
        }
    }).detach();
}

void BroadcastUdpToPhones(SOCKET udpSock, const std::string& payloadTemplateWithIpPlaceholder) {
    if (udpSock == INVALID_SOCKET) return;
    auto eps = EnumLocalIpv4Broadcasts();
    for (const auto& ep : eps) {
        std::string msg = payloadTemplateWithIpPlaceholder;
        size_t pos = msg.find("{IP}");
        if (pos != std::string::npos) msg.replace(pos, 4, ep.ipStr);

        sockaddr_in dst{};
        dst.sin_family = AF_INET;
        dst.sin_port = htons(kPhoneUdpPort);
        dst.sin_addr.s_addr = ep.bcastNetOrder;
        sendto(udpSock, msg.c_str(), static_cast<int>(msg.size()), 0,
               reinterpret_cast<const sockaddr*>(&dst), sizeof(dst));

        sockaddr_in dstAll{};
        dstAll.sin_family = AF_INET;
        dstAll.sin_port = htons(kPhoneUdpPort);
        dstAll.sin_addr.s_addr = INADDR_BROADCAST;
        sendto(udpSock, msg.c_str(), static_cast<int>(msg.size()), 0,
               reinterpret_cast<const sockaddr*>(&dstAll), sizeof(dstAll));
    }
}

std::vector<std::string> SplitPipeFields(const std::string& line, size_t maxFields) {
    std::vector<std::string> parts;
    size_t start = 0;
    while (parts.size() + 1 < maxFields) {
        size_t bar = line.find('|', start);
        if (bar == std::string::npos) break;
        parts.push_back(line.substr(start, bar - start));
        start = bar + 1;
    }
    parts.push_back(line.substr(start));
    return parts;
}

struct ClientConn {
    SOCKET sock = INVALID_SOCKET;
    std::string rxBuf;
    bool authed = false;
    std::wstring devName;
    ULONGLONG lastRxMs = 0;
};

void EnsureDirRecursiveW(const std::wstring& dir) {
    if (dir.empty()) return;
    for (size_t i = 0; i < dir.size(); ++i) {
        if ((dir[i] == L'\\' || dir[i] == L'/') && i > 2) {
            CreateDirectoryW(dir.substr(0, i).c_str(), nullptr);
        }
    }
    CreateDirectoryW(dir.c_str(), nullptr);
}

std::wstring ResolveReceiveDirLocked() {
    if (!g_receiveDir.empty()) {
        EnsureDirRecursiveW(g_receiveDir);
        return g_receiveDir;
    }
    std::wstring base = GetDefaultPhoneReceiveDir();
    EnsureDirRecursiveW(base);
    return base;
}

std::wstring SanitizeTransferFileName(const std::wstring& raw) {
    std::wstring s = raw;
    size_t sl = s.find_last_of(L"\\/");
    if (sl != std::wstring::npos) s = s.substr(sl + 1);
    for (auto& ch : s) {
        if (ch < 32 || wcschr(L"\\/:*?\"<>|", ch)) ch = L'_';
    }
    while (!s.empty() && (s.front() == L'.' || s.front() == L' ')) s.erase(s.begin());
    while (!s.empty() && (s.back() == L'.' || s.back() == L' ')) s.pop_back();
    if (s.empty() || s == L"." || s == L"..") s = L"file_from_phone.bin";
    return s;
}

std::wstring MakeUniqueDestPath(const std::wstring& dir, const std::wstring& fileName) {
    std::wstring clean = SanitizeTransferFileName(fileName);
    std::wstring candidate = dir + L"\\" + clean;
    if (GetFileAttributesW(candidate.c_str()) == INVALID_FILE_ATTRIBUTES) return candidate;
    size_t dot = clean.find_last_of(L'.');
    std::wstring stem = (dot == std::wstring::npos) ? clean : clean.substr(0, dot);
    std::wstring ext = (dot == std::wstring::npos) ? L"" : clean.substr(dot);
    for (int n = 2; n < 10000; ++n) {
        std::wstring alt = dir + L"\\" + stem + L" (" + std::to_wstring(n) + L")" + ext;
        if (GetFileAttributesW(alt.c_str()) == INVALID_FILE_ATTRIBUTES) return alt;
    }
    return dir + L"\\" + stem + L"_" + std::to_wstring(GetTickCount64()) + ext;
}

std::wstring FormatByteSizeW(uint64_t bytes) {
    wchar_t buf[64]{};
    if (bytes < 1024ULL) {
        _snwprintf_s(buf, _TRUNCATE, L"%llu Б", static_cast<unsigned long long>(bytes));
    } else if (bytes < 1024ULL * 1024ULL) {
        _snwprintf_s(buf, _TRUNCATE, L"%.1f КБ", bytes / 1024.0);
    } else if (bytes < 1024ULL * 1024ULL * 1024ULL) {
        _snwprintf_s(buf, _TRUNCATE, L"%.1f МБ", bytes / 1048576.0);
    } else {
        _snwprintf_s(buf, _TRUNCATE, L"%.2f ГБ", bytes / 1073741824.0);
    }
    return buf;
}

bool CopyTextToWindowsClipboard(const std::wstring& text) {
    if (text.empty()) return false;
    for (int attempt = 0; attempt < 6; ++attempt) {
        if (OpenClipboard(nullptr)) {
            EmptyClipboard();
            size_t bytes = (text.size() + 1) * sizeof(wchar_t);
            HGLOBAL hg = GlobalAlloc(GMEM_MOVEABLE, bytes);
            if (hg) {
                void* p = GlobalLock(hg);
                if (p) {
                    memcpy(p, text.data(), bytes);
                    GlobalUnlock(hg);
                    SetClipboardData(CF_UNICODETEXT, hg);
                } else {
                    GlobalFree(hg);
                }
            }
            CloseClipboard();
            return true;
        }
        Sleep(12);
    }
    return false;
}

std::wstring BuildTextSnippet(const std::wstring& text) {
    std::wstring sn;
    sn.reserve(120);
    for (wchar_t c : text) {
        if (c == L'\r' || c == L'\n' || c == L'\t') {
            if (!sn.empty() && sn.back() != L' ') sn.push_back(L' ');
        } else {
            sn.push_back(c);
        }
        if (sn.size() >= 92) {
            sn += L"…";
            break;
        }
    }
    return sn;
}

std::string MakeNextXferId() {
    uint64_t seq = g_xferSeq.fetch_add(1);
    char buf[48]{};
    _snprintf_s(buf, _TRUNCATE, "xf_%llu_%lu", static_cast<unsigned long long>(seq), GetTickCount());
    return buf;
}

void ConfigureHighSpeedStreamSocket(SOCKET s) {
    u_long nb = 0;
    ioctlsocket(s, FIONBIO, &nb);
    BOOL nodelay = TRUE;
    setsockopt(s, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&nodelay), sizeof(nodelay));
    int rcvBuf = 1048576;
    int sndBuf = 1048576;
    setsockopt(s, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<const char*>(&rcvBuf), sizeof(rcvBuf));
    setsockopt(s, SOL_SOCKET, SO_SNDBUF, reinterpret_cast<const char*>(&sndBuf), sizeof(sndBuf));
    DWORD timeoutMs = 30000;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeoutMs), sizeof(timeoutMs));
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&timeoutMs), sizeof(timeoutMs));
}

bool SendAllRaw(SOCKET s, const char* data, size_t len) {
    size_t sent = 0;
    while (sent < len && !g_stopping.load()) {
        int chunk = static_cast<int>(std::min<size_t>(len - sent, 262144));
        int n = send(s, data + sent, chunk, 0);
        if (n <= 0) return false;
        sent += static_cast<size_t>(n);
    }
    return sent == len;
}

void HandleXferPutWorker(SOCKET s, std::string headerLine, std::string initialTail) {
    // Format: XFER_PUT|<token>|<TEXT|FILE>|<byteLen>|<extra1>|<titleOrName>
    while (!headerLine.empty() && (headerLine.back() == '\r' || headerLine.back() == '\n')) headerLine.pop_back();
    auto parts = SplitPipeFields(headerLine, 6);
    std::string expectedToken;
    {
        std::lock_guard<std::mutex> lock(g_stateMtx);
        expectedToken = WToUtf8(g_pairToken);
    }
    if (parts.size() < 6 || expectedToken.empty() || parts[1] != expectedToken) {
        const char err[] = "XFER_ERR|AUTH\n";
        send(s, err, sizeof(err) - 1, 0);
        closesocket(s);
        return;
    }

    ConfigureHighSpeedStreamSocket(s);
    const std::string& kind = parts[2];
    uint64_t totalBytes = 0;
    try { totalBytes = std::stoull(parts[3]); } catch (...) { totalBytes = 0; }
    const std::string& extra1 = parts[4];
    const std::wstring titleOrName = Utf8ToW(parts[5]);

    if (kind == "TEXT") {
        if (totalBytes > 16ULL * 1024ULL * 1024ULL) {
            const char err[] = "XFER_ERR|TOO_LARGE\n";
            send(s, err, sizeof(err) - 1, 0);
            closesocket(s);
            return;
        }
        std::string payload;
        payload.reserve(static_cast<size_t>(totalBytes));
        if (!initialTail.empty()) {
            size_t take = std::min<size_t>(initialTail.size(), static_cast<size_t>(totalBytes));
            payload.append(initialTail.data(), take);
        }
        std::vector<char> buf(65536);
        while (payload.size() < totalBytes && !g_stopping.load()) {
            int want = static_cast<int>(std::min<size_t>(buf.size(), static_cast<size_t>(totalBytes - payload.size())));
            int r = recv(s, buf.data(), want, 0);
            if (r <= 0) break;
            payload.append(buf.data(), static_cast<size_t>(r));
        }
        if (payload.size() == totalBytes) {
            const char ok[] = "XFER_OK\n";
            SendAllRaw(s, ok, sizeof(ok) - 1);
            std::wstring textW = Utf8ToW(payload);
            const bool copied = (extra1 != "0") ? CopyTextToWindowsClipboard(textW) : false;
            {
                std::lock_guard<std::mutex> lock(g_stateMtx);
                g_lastReceivedText = textW;
                g_lastNotifMs = GetTickCount64();
                g_lastTransferStatus = L"Получен текст: " + std::to_wstring(textW.size()) + L" симв." +
                                       (copied ? L" (скопирован в буфер)" : L"");
            }
            LogBridgeDiag(L"XFER_PUT TEXT bytes=" + std::to_wstring(totalBytes) + L" chars=" + std::to_wstring(textW.size()));
            std::wstring ttl = std::to_wstring(textW.size()) + L" симв." + (copied ? L" · в буфере ПК" : L"");
            std::wstring snip = BuildTextSnippet(textW);
            NotifyIslandPhoneNotification(L"📋 Текст с телефона", ttl, snip, L"", L"nexusflow://phone", textW);
        } else {
            const char err[] = "XFER_ERR|TRUNC\n";
            send(s, err, sizeof(err) - 1, 0);
        }
        closesocket(s);
        return;
    }

    if (kind == "FILE") {
        std::wstring dir;
        {
            std::lock_guard<std::mutex> lock(g_stateMtx);
            dir = ResolveReceiveDirLocked();
            if (g_pendingOffer.active && (extra1 == WToUtf8(g_pendingOffer.xferId) || g_pendingOffer.fileName == titleOrName)) {
                g_pendingOffer = PhoneTransferOffer{};
            }
            g_xferProgress.active = true;
            g_xferProgress.upload = false;
            g_xferProgress.fileName = SanitizeTransferFileName(titleOrName);
            g_xferProgress.doneBytes = 0;
            g_xferProgress.totalBytes = totalBytes;
            g_xferProgress.mbps = 0.0;
        }
        std::wstring finalPath = MakeUniqueDestPath(dir, titleOrName);
        std::wstring partPath = finalPath + L".part";
        HANDLE hf = CreateFileW(partPath.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                                FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
        if (hf == INVALID_HANDLE_VALUE) {
            {
                std::lock_guard<std::mutex> lock(g_stateMtx);
                g_xferProgress.active = false;
                g_lastTransferStatus = L"Ошибка записи файла: " + SanitizeTransferFileName(titleOrName);
            }
            const char err[] = "XFER_ERR|IO\n";
            send(s, err, sizeof(err) - 1, 0);
            closesocket(s);
            return;
        }

        const ULONGLONG tStart = GetTickCount64();
        uint64_t done = 0;
        bool writeOk = true;
        if (!initialTail.empty()) {
            size_t take = std::min<size_t>(initialTail.size(), static_cast<size_t>(totalBytes));
            DWORD wr = 0;
            if (!WriteFile(hf, initialTail.data(), static_cast<DWORD>(take), &wr, nullptr) || wr != take) {
                writeOk = false;
            }
            done += wr;
        }
        std::vector<char> buf(262144); // 256 KB wire-speed raw buffer (zero compression)
        ULONGLONG lastUiTick = tStart;
        while (writeOk && done < totalBytes && !g_stopping.load()) {
            int want = static_cast<int>(std::min<uint64_t>(buf.size(), totalBytes - done));
            int r = recv(s, buf.data(), want, 0);
            if (r <= 0) {
                writeOk = false;
                break;
            }
            DWORD wr = 0;
            if (!WriteFile(hf, buf.data(), static_cast<DWORD>(r), &wr, nullptr) || wr != static_cast<DWORD>(r)) {
                writeOk = false;
                break;
            }
            done += wr;
            ULONGLONG now = GetTickCount64();
            if ((now - lastUiTick) >= 120) {
                lastUiTick = now;
                double sec = std::max(0.001, (now - tStart) / 1000.0);
                std::lock_guard<std::mutex> lock(g_stateMtx);
                g_xferProgress.doneBytes = done;
                g_xferProgress.mbps = (done / 1048576.0) / sec;
            }
        }
        CloseHandle(hf);

        if (writeOk && done == totalBytes) {
            MoveFileExW(partPath.c_str(), finalPath.c_str(), MOVEFILE_REPLACE_EXISTING);
            const char ok[] = "XFER_OK\n";
            SendAllRaw(s, ok, sizeof(ok) - 1);
            double sec = std::max(0.001, (GetTickCount64() - tStart) / 1000.0);
            double mbps = (done / 1048576.0) / sec;
            wchar_t spd[48]{};
            _snwprintf_s(spd, _TRUNCATE, L"%.1f МБ/с", mbps);
            std::wstring cleanName = SanitizeTransferFileName(titleOrName);
            std::wstring szStr = FormatByteSizeW(done);
            {
                std::lock_guard<std::mutex> lock(g_stateMtx);
                g_xferProgress.active = false;
                g_lastReceivedFilePath = finalPath;
                g_lastNotifMs = GetTickCount64();
                g_lastTransferStatus = L"Принят: " + cleanName + L" (" + szStr + L" · " + spd + L")";
            }
            LogBridgeDiag(L"XFER_PUT FILE ok name=" + cleanName + L" bytes=" + std::to_wstring(done) + L" speed=" + spd);
            NotifyIslandPhoneNotification(L"📥 Файл принят", cleanName,
                                          szStr + L" · без сжатия (" + spd + L")", L"", finalPath);
        } else {
            DeleteFileW(partPath.c_str());
            {
                std::lock_guard<std::mutex> lock(g_stateMtx);
                g_xferProgress.active = false;
                g_lastTransferStatus = L"Передача прервана: " + SanitizeTransferFileName(titleOrName);
            }
            const char err[] = "XFER_ERR|TRUNC\n";
            send(s, err, sizeof(err) - 1, 0);
        }
        closesocket(s);
        return;
    }

    closesocket(s);
}

void HandleXferGetWorker(SOCKET s, std::string headerLine) {
    // Format: XFER_GET|<token>|<xferId>
    while (!headerLine.empty() && (headerLine.back() == '\r' || headerLine.back() == '\n')) headerLine.pop_back();
    auto parts = SplitPipeFields(headerLine, 3);
    std::string expectedToken;
    OutboundXfer xf;
    bool found = false;
    {
        std::lock_guard<std::mutex> lock(g_stateMtx);
        expectedToken = WToUtf8(g_pairToken);
        if (parts.size() >= 3 && !expectedToken.empty() && parts[1] == expectedToken) {
            auto it = g_outXfers.find(parts[2]);
            if (it != g_outXfers.end()) {
                xf = it->second;
                g_outXfers.erase(it);
                found = true;
            }
        }
    }
    if (!found) {
        const char err[] = "ERR|NOT_FOUND\n";
        send(s, err, sizeof(err) - 1, 0);
        closesocket(s);
        return;
    }

    ConfigureHighSpeedStreamSocket(s);

    if (!xf.isFile) {
        std::string hdr = "OK|" + std::to_string(xf.textUtf8.size()) + "\n";
        if (SendAllRaw(s, hdr.data(), hdr.size()) &&
            SendAllRaw(s, xf.textUtf8.data(), xf.textUtf8.size())) {
            std::lock_guard<std::mutex> lock(g_stateMtx);
            g_lastTransferStatus = L"Отправлен текст на телефон (" + std::to_wstring(xf.textUtf8.size()) + L" Б)";
        }
        closesocket(s);
        return;
    }

    HANDLE hf = CreateFileW(xf.filePath.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                            FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (hf == INVALID_HANDLE_VALUE) {
        const char err[] = "ERR|OPEN_FAIL\n";
        send(s, err, sizeof(err) - 1, 0);
        closesocket(s);
        return;
    }
    LARGE_INTEGER fsz{};
    GetFileSizeEx(hf, &fsz);
    uint64_t totalBytes = static_cast<uint64_t>(std::max<LONGLONG>(0, fsz.QuadPart));
    {
        std::lock_guard<std::mutex> lock(g_stateMtx);
        g_xferProgress.active = true;
        g_xferProgress.upload = true;
        g_xferProgress.fileName = xf.name;
        g_xferProgress.doneBytes = 0;
        g_xferProgress.totalBytes = totalBytes;
        g_xferProgress.mbps = 0.0;
    }

    std::string hdr = "OK|" + std::to_string(totalBytes) + "\n";
    bool ok = SendAllRaw(s, hdr.data(), hdr.size());
    std::vector<char> buf(262144);
    const ULONGLONG tStart = GetTickCount64();
    ULONGLONG lastUiTick = tStart;
    uint64_t sent = 0;
    while (ok && sent < totalBytes && !g_stopping.load()) {
        DWORD rd = 0;
        if (!ReadFile(hf, buf.data(), static_cast<DWORD>(buf.size()), &rd, nullptr) || rd == 0) {
            ok = false;
            break;
        }
        if (!SendAllRaw(s, buf.data(), rd)) {
            ok = false;
            break;
        }
        sent += rd;
        ULONGLONG now = GetTickCount64();
        if ((now - lastUiTick) >= 120) {
            lastUiTick = now;
            double sec = std::max(0.001, (now - tStart) / 1000.0);
            std::lock_guard<std::mutex> lock(g_stateMtx);
            g_xferProgress.doneBytes = sent;
            g_xferProgress.mbps = (sent / 1048576.0) / sec;
        }
    }
    CloseHandle(hf);
    closesocket(s);

    double sec = std::max(0.001, (GetTickCount64() - tStart) / 1000.0);
    double mbps = (sent / 1048576.0) / sec;
    wchar_t spd[48]{};
    _snwprintf_s(spd, _TRUNCATE, L"%.1f МБ/с", mbps);
    {
        std::lock_guard<std::mutex> lock(g_stateMtx);
        g_xferProgress.active = false;
        g_lastTransferStatus = ok
            ? (L"Отправлен на телефон: " + xf.name + L" (" + FormatByteSizeW(sent) + L" · " + spd + L")")
            : (L"Ошибка отправки: " + xf.name);
    }
    if (ok) {
        NotifyIslandPhoneNotification(L"📤 Отправлено на телефон", xf.name,
                                      FormatByteSizeW(sent) + L" · без сжатия (" + spd + L")");
    }
}

void HandlePhoneLine(ClientConn& c, const std::string& rawLine) {
    std::string line = rawLine;
    while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) line.pop_back();
    if (line.empty()) return;

    auto parts = SplitPipeFields(line, 5);
    if (parts.empty()) return;

    std::string expectedToken;
    {
        std::lock_guard<std::mutex> lock(g_stateMtx);
        expectedToken = WToUtf8(g_pairToken);
    }

    if (parts[0] == "HELLO" && parts.size() >= 3) {
        if (expectedToken.empty() || parts[1] != expectedToken) return;
        c.authed = true;
        c.devName = Utf8ToW(parts[2]);
        if (c.devName.empty()) c.devName = L"Android";
        int capNotif = -1;
        if (parts.size() >= 5) {
            if (parts[4] == "1") capNotif = 1;
            else if (parts[4] == "0") capNotif = 0;
        }
        {
            std::lock_guard<std::mutex> lock(g_stateMtx);
            g_deviceName = c.devName;
            g_connected = true;
            if (capNotif >= 0) g_phoneNotifAccess = capNotif;
            g_pairBurstLeft = 0;
            g_statusText = (g_phoneNotifAccess == 0)
                ? (L"Подключён: " + c.devName + L" (включите Доступ к уведомлениям на телефоне!)")
                : (L"Подключён по Wi-Fi: " + c.devName);
        }
        LogBridgeDiag(L"HELLO auth dev=" + c.devName + L" capsNotif=" + std::to_wstring(capNotif));
        AppSetStringSetting(L"phoneDeviceName", c.devName);
        std::string macs, bcasts;
        CollectLocalMacsAndBcasts(macs, bcasts);
        const std::string ack = "OK|" + GetComputerNameUtf8() + "|" + macs + "|" + bcasts + "\n";
        send(c.sock, ack.c_str(), static_cast<int>(ack.size()), 0);
        return;
    }

    if (parts[0] == "CAPS" && parts.size() >= 2) {
        if (!c.authed) return;
        const int capNotif = (parts[1] == "1") ? 1 : 0;
        {
            std::lock_guard<std::mutex> lock(g_stateMtx);
            g_phoneNotifAccess = capNotif;
            if (g_connected) {
                g_statusText = (capNotif == 0)
                    ? (L"Подключён: " + g_deviceName + L" (включите Доступ к уведомлениям на телефоне!)")
                    : (L"Подключён по Wi-Fi: " + g_deviceName);
            }
        }
        LogBridgeDiag(L"CAPS notifAccess=" + std::to_wstring(capNotif));
        return;
    }

    if (parts[0] == "CMD" && parts.size() >= 2) {
        if (!c.authed) return;
        std::string cmd = parts[1];
        if (cmd == "PROBE") {
            std::lock_guard<std::mutex> lock(g_stateMtx);
            g_lastCmdMs = GetTickCount64();
            const char ack[] = "CMD_ACK|PROBE\n";
            send(c.sock, ack, sizeof(ack) - 1, 0);
            return;
        }
        if (!g_remotePowerEnabled.load()) {
            const char err[] = "CMD_ERR|DISABLED\n";
            send(c.sock, err, sizeof(err) - 1, 0);
            return;
        }
        if (cmd == "SHUTDOWN" || cmd == "SLEEP" || cmd == "REBOOT") {
            {
                std::lock_guard<std::mutex> lock(g_stateMtx);
                g_lastCmdMs = GetTickCount64();
            }
            const std::string ack = "CMD_ACK|" + cmd + "\n";
            send(c.sock, ack.c_str(), static_cast<int>(ack.size()), 0);
            const std::wstring msg = (cmd == "SLEEP") ? L"ПК переходит в сон (команда с телефона)"
                                   : (cmd == "REBOOT" ? L"ПК перезагружается (команда с телефона)"
                                                      : L"ПК выключается (команда с телефона)");
            NotifyIslandPhoneNotification(L"📱 Питание ПК", L"Дистанционная команда", msg);
            ExecutePcPowerActionAsync(cmd);
        }
        return;
    }

    if (parts[0] == "PING") {
        if (c.authed) {
            const char pong[] = "PONG\n";
            send(c.sock, pong, sizeof(pong) - 1, 0);
        }
        return;
    }

    if (parts[0] == "NOTIF" && parts.size() >= 4) {
        if (!c.authed) {
            // Optional inline token auth if HELLO wasn't received first: NOTIF|token|app|title|body
            if (parts.size() >= 5 && !expectedToken.empty() && parts[1] == expectedToken) {
                c.authed = true;
                std::wstring app = Utf8ToW(parts[2]);
                std::wstring title = Utf8ToW(parts[3]);
                std::wstring body = Utf8ToW(parts[4]);
                if (app.empty()) app = L"Телефон";
                {
                    std::lock_guard<std::mutex> lock(g_stateMtx);
                    g_connected = true;
                    g_lastNotifMs = GetTickCount64();
                }
                LogBridgeDiag(L"NOTIF(inline) app=" + app + L" title=" + title);
                if (g_enabled.load()) NotifyIslandPhoneNotification(L"📱 " + app, title, body);
            }
            return;
        }
        if (!g_enabled.load()) {
            LogBridgeDiag(L"NOTIF dropped (bridge disabled)");
            return;
        }
        auto nParts = SplitPipeFields(line, 5);
        if (nParts.size() < 4) return;
        std::wstring app = Utf8ToW(nParts[1]);
        std::wstring title = Utf8ToW(nParts[2]);
        std::wstring body = Utf8ToW(nParts[3]);
        std::wstring replyId = (nParts.size() >= 5) ? Utf8ToW(nParts[4]) : L"";
        if (app.empty()) app = L"Телефон";
        {
            std::lock_guard<std::mutex> lock(g_stateMtx);
            g_lastNotifMs = GetTickCount64();
        }
        LogBridgeDiag(L"NOTIF rx app=" + app + L" title=" + title + (replyId.empty() ? L"" : (L" replyId=" + replyId)));
        NotifyIslandPhoneNotification(L"📱 " + app, title, body, replyId);
        return;
    }

    if (parts[0] == "XFER_OFFER" && parts.size() >= 4) {
        if (!c.authed) return;
        std::string xid = parts[1];
        uint64_t fsize = 0;
        try { fsize = std::stoull(parts[2]); } catch (...) { fsize = 0; }
        std::wstring fname = SanitizeTransferFileName(Utf8ToW(parts[3]));
        if (g_autoAcceptFiles.load()) {
            {
                std::lock_guard<std::mutex> lock(g_stateMtx);
                g_lastTransferStatus = L"Автоприём: " + fname + L" (" + FormatByteSizeW(fsize) + L")...";
            }
            const std::string acc = "XFER_ACCEPT|" + xid + "\n";
            send(c.sock, acc.c_str(), static_cast<int>(acc.size()), 0);
            NotifyIslandPhoneNotification(L"📥 Входящий файл", fname,
                                          FormatByteSizeW(fsize) + L" · автозагрузка без сжатия",
                                          L"", L"nexusflow://phone");
        } else {
            {
                std::lock_guard<std::mutex> lock(g_stateMtx);
                g_pendingOffer.active = true;
                g_pendingOffer.xferId = Utf8ToW(xid);
                g_pendingOffer.fileName = fname;
                g_pendingOffer.totalBytes = fsize;
                g_lastTransferStatus = L"Ожидает приёма: " + fname + L" (" + FormatByteSizeW(fsize) + L")";
            }
            NotifyIslandPhoneNotification(L"📱 Входящий файл", fname,
                                          FormatByteSizeW(fsize) + L" · нажмите «Открыть» для приёма",
                                          L"", L"nexusflow://phone");
        }
        return;
    }
}

DWORD WINAPI ServerThreadProc(LPVOID) {
    WSADATA wsa{};
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) return 0;

    SOCKET listenSock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (listenSock != INVALID_SOCKET) {
        BOOL reuse = TRUE;
        setsockopt(listenSock, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&reuse), sizeof(reuse));
        u_long nb = 1;
        ioctlsocket(listenSock, FIONBIO, &nb);
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = INADDR_ANY;
        addr.sin_port = htons(kTcpPort);
        if (bind(listenSock, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) != 0 ||
            listen(listenSock, 8) != 0) {
            closesocket(listenSock);
            listenSock = INVALID_SOCKET;
        }
    }

    SOCKET udpRecv = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (udpRecv != INVALID_SOCKET) {
        BOOL reuse = TRUE;
        setsockopt(udpRecv, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&reuse), sizeof(reuse));
        u_long nb = 1;
        ioctlsocket(udpRecv, FIONBIO, &nb);
        sockaddr_in uaddr{};
        uaddr.sin_family = AF_INET;
        uaddr.sin_addr.s_addr = INADDR_ANY;
        uaddr.sin_port = htons(kPcUdpPort);
        if (bind(udpRecv, reinterpret_cast<const sockaddr*>(&uaddr), sizeof(uaddr)) != 0) {
            closesocket(udpRecv);
            udpRecv = INVALID_SOCKET;
        }
    }

    SOCKET udpBcast = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (udpBcast != INVALID_SOCKET) {
        BOOL bcast = TRUE;
        setsockopt(udpBcast, SOL_SOCKET, SO_BROADCAST, reinterpret_cast<const char*>(&bcast), sizeof(bcast));
    }

    std::vector<ClientConn> clients;

    while (!g_stopping.load()) {
        if (!g_enabled.load()) {
            for (auto& c : clients) closesocket(c.sock);
            clients.clear();
            {
                std::lock_guard<std::mutex> lock(g_stateMtx);
                g_connected = false;
            }
            WaitForSingleObject(g_wakeEvent, 350);
            continue;
        }

        // Send pairing or reconnect probes over LAN Wi-Fi
        const ULONGLONG now = GetTickCount64();
        std::string pairBurstMsg;
        std::string findProbeMsg;
        {
            std::lock_guard<std::mutex> lock(g_stateMtx);
            if (g_pairBurstLeft > 0 && !g_pendingPairCode.empty() && !g_pairToken.empty()) {
                if ((now - g_lastProbeMs) >= 180) {
                    --g_pairBurstLeft;
                    g_lastProbeMs = now;
                    pairBurstMsg = "NXF_PAIR_REQ|" + WToUtf8(g_pendingPairCode) + "|{IP}|" +
                                   std::to_string(kTcpPort) + "|" + GetComputerNameUtf8() + "|" +
                                   WToUtf8(g_pairToken);
                    if (g_pairBurstLeft == 0 && !g_connected) {
                        g_statusText = L"Поиск телефона по Wi-Fi (проверьте код " + g_pendingPairCode + L")...";
                    }
                }
            } else if (!g_pairToken.empty() && !g_connected && (now - g_lastProbeMs) >= 8000) {
                g_lastProbeMs = now;
                findProbeMsg = "NXF_FIND|" + WToUtf8(g_pairToken) + "|{IP}|" +
                               std::to_string(kTcpPort) + "|" + GetComputerNameUtf8();
            }
        }
        if (!pairBurstMsg.empty()) BroadcastUdpToPhones(udpBcast, pairBurstMsg);
        if (!findProbeMsg.empty()) BroadcastUdpToPhones(udpBcast, findProbeMsg);

        // Poll UDP discovery requests ("NXF_WHOIS|<token>") from phones whose PC IP changed
        if (udpRecv != INVALID_SOCKET) {
            char rx[512]{};
            sockaddr_in from{};
            int fromLen = sizeof(from);
            int n = recvfrom(udpRecv, rx, sizeof(rx) - 1, 0, reinterpret_cast<sockaddr*>(&from), &fromLen);
            if (n > 0) {
                rx[n] = '\0';
                auto parts = SplitPipeFields(rx, 4);
                std::string tok;
                {
                    std::lock_guard<std::mutex> lock(g_stateMtx);
                    tok = WToUtf8(g_pairToken);
                }
                if (parts.size() >= 2 && parts[0] == "NXF_WHOIS" && !tok.empty() && parts[1] == tok) {
                    auto eps = EnumLocalIpv4Broadcasts();
                    if (!eps.empty()) {
                        // Pick same subnet interface if possible, otherwise first local IP
                        std::string bestIp = eps[0].ipStr;
                        for (const auto& ep : eps) {
                            if ((ep.ipNetOrder & 0x00FFFFFFu) == (from.sin_addr.s_addr & 0x00FFFFFFu)) {
                                bestIp = ep.ipStr;
                                break;
                            }
                        }
                        std::string reply = "NXF_HOST|" + tok + "|" + bestIp + "|" +
                                            std::to_string(kTcpPort) + "|" + GetComputerNameUtf8();
                        sendto(udpRecv, reply.c_str(), static_cast<int>(reply.size()), 0,
                               reinterpret_cast<const sockaddr*>(&from), fromLen);
                    }
                }
            }
        }

        // Accept new TCP phone connections
        if (listenSock != INVALID_SOCKET) {
            for (;;) {
                SOCKET cs = accept(listenSock, nullptr, nullptr);
                if (cs == INVALID_SOCKET) break;
                u_long nb = 1;
                ioctlsocket(cs, FIONBIO, &nb);
                ClientConn cc;
                cc.sock = cs;
                cc.lastRxMs = now;
                clients.push_back(std::move(cc));
            }
        }

        // Service connected clients via select() with short 60ms timeout
        if (!clients.empty()) {
            std::vector<std::string> pendingTx;
            {
                std::lock_guard<std::mutex> lock(g_stateMtx);
                while (!g_txLines.empty()) {
                    pendingTx.push_back(std::move(g_txLines.front()));
                    g_txLines.pop_front();
                }
            }
            if (!pendingTx.empty()) {
                for (auto& c : clients) {
                    if (!c.authed) continue;
                    for (const auto& tx : pendingTx) {
                        send(c.sock, tx.c_str(), static_cast<int>(tx.size()), 0);
                    }
                    break;
                }
            }

            fd_set rfds{};
            FD_ZERO(&rfds);
            for (const auto& c : clients) FD_SET(c.sock, &rfds);
            timeval tv{0, 60000};
            select(0, &rfds, nullptr, nullptr, &tv);

            for (size_t i = clients.size(); i-- > 0;) {
                auto& c = clients[i];
                if (FD_ISSET(c.sock, &rfds)) {
                    char buf[2048]{};
                    int r = recv(c.sock, buf, sizeof(buf), 0);
                    if (r < 0 && WSAGetLastError() == WSAEWOULDBLOCK) continue;
                    if (r <= 0) {
                        const bool wasAuthed = c.authed;
                        closesocket(c.sock);
                        clients.erase(clients.begin() + static_cast<ptrdiff_t>(i));
                        if (wasAuthed) {
                            bool anyOtherAuthed = false;
                            for (const auto& o : clients) if (o.authed) { anyOtherAuthed = true; break; }
                            if (!anyOtherAuthed) {
                                std::lock_guard<std::mutex> lock(g_stateMtx);
                                g_connected = false;
                                if (!g_pairToken.empty()) {
                                    g_statusText = L"Ожидание телефона в Wi-Fi (" + g_deviceName + L")";
                                }
                            }
                        }
                        continue;
                    }
                    c.lastRxMs = now;
                    c.rxBuf.append(buf, static_cast<size_t>(r));
                    if (c.rxBuf.size() > 32768) c.rxBuf.erase(0, c.rxBuf.size() - 4096);
                    bool detached = false;
                    for (;;) {
                        size_t nl = c.rxBuf.find('\n');
                        if (nl == std::string::npos) break;
                        std::string line = c.rxBuf.substr(0, nl);
                        std::string tail = c.rxBuf.substr(nl + 1);
                        c.rxBuf = tail;
                        if (line.rfind("XFER_PUT|", 0) == 0) {
                            SOCKET hs = c.sock;
                            c.sock = INVALID_SOCKET;
                            clients.erase(clients.begin() + static_cast<ptrdiff_t>(i));
                            std::thread(HandleXferPutWorker, hs, std::move(line), std::move(tail)).detach();
                            detached = true;
                            break;
                        }
                        if (line.rfind("XFER_GET|", 0) == 0) {
                            SOCKET hs = c.sock;
                            c.sock = INVALID_SOCKET;
                            clients.erase(clients.begin() + static_cast<ptrdiff_t>(i));
                            std::thread(HandleXferGetWorker, hs, std::move(line)).detach();
                            detached = true;
                            break;
                        }
                        HandlePhoneLine(c, line);
                    }
                    if (detached) continue;
                } else if ((now - c.lastRxMs) > 65000) {
                    const bool wasAuthed = c.authed;
                    closesocket(c.sock);
                    clients.erase(clients.begin() + static_cast<ptrdiff_t>(i));
                    if (wasAuthed) {
                        bool anyOtherAuthed = false;
                        for (const auto& o : clients) if (o.authed) { anyOtherAuthed = true; break; }
                        if (!anyOtherAuthed) {
                            std::lock_guard<std::mutex> lock(g_stateMtx);
                            g_connected = false;
                            if (!g_pairToken.empty()) {
                                g_statusText = L"Ожидание телефона в Wi-Fi (" + g_deviceName + L")";
                            }
                        }
                    }
                }
            }
        } else {
            WaitForSingleObject(g_wakeEvent, 120);
        }
    }

    for (auto& c : clients) closesocket(c.sock);
    clients.clear();
    if (listenSock != INVALID_SOCKET) closesocket(listenSock);
    if (udpRecv != INVALID_SOCKET) closesocket(udpRecv);
    if (udpBcast != INVALID_SOCKET) closesocket(udpBcast);
    WSACleanup();
    return 0;
}

} // namespace

void StartPhoneBridge() {
    if (g_running.exchange(true)) return;
    g_stopping = false;
    {
        std::lock_guard<std::mutex> lock(g_stateMtx);
        g_pairToken = AppStringSetting::make(L"phonePairToken").get();
        g_pairCode = AppStringSetting::make(L"phonePairCode").get();
        g_deviceName = AppStringSetting::make(L"phoneDeviceName").get();
        g_autoAcceptFiles.store(AppGetIntSetting(L"phoneAutoAcceptFiles") != 0);
        g_receiveDir = AppStringSetting::make(L"phoneReceiveDir").get();
        if (!g_pairToken.empty()) {
            g_statusText = L"Ожидание телефона в Wi-Fi (" + (g_deviceName.empty() ? g_pairCode : g_deviceName) + L")";
            g_lastProbeMs = 0; // trigger immediate NXF_FIND probe
        } else {
            g_statusText = L"Не подключён (введите 6-значный код)";
        }
    }
    g_wakeEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    g_serverThread = CreateThread(nullptr, 0, ServerThreadProc, nullptr, 0, nullptr);
}

void StopPhoneBridge() {
    if (!g_running.exchange(false)) return;
    g_stopping = true;
    if (g_wakeEvent) SetEvent(g_wakeEvent);
    if (g_serverThread) {
        WaitForSingleObject(g_serverThread, 2500);
        CloseHandle(g_serverThread);
        g_serverThread = nullptr;
    }
    if (g_wakeEvent) {
        CloseHandle(g_wakeEvent);
        g_wakeEvent = nullptr;
    }
}

void ApplyPhoneBridgeEnabled(bool enabled) {
    g_enabled.store(enabled);
    if (g_wakeEvent) SetEvent(g_wakeEvent);
}

void ApplyPhoneRemotePowerEnabled(bool enabled) {
    g_remotePowerEnabled.store(enabled);
}

void PairPhoneWithCode(const std::wstring& code6) {
    std::wstring clean = CleanCode6(code6);
    if (clean.size() != 6) {
        std::lock_guard<std::mutex> lock(g_stateMtx);
        g_statusText = L"Нужно 6 цифр кода с телефона";
        return;
    }
    std::wstring newTok = Utf8ToW(GenerateTokenHex());
    AppSetStringSetting(L"phonePairCode", clean);
    AppSetStringSetting(L"phonePairToken", newTok);
    {
        std::lock_guard<std::mutex> lock(g_stateMtx);
        g_pairCode = clean;
        g_pairToken = newTok;
        g_pendingPairCode = clean;
        g_pairBurstLeft = 10;
        g_lastProbeMs = 0;
        g_connected = false;
        g_statusText = L"Ищем телефон с кодом " + clean + L" в Wi-Fi...";
    }
    if (g_wakeEvent) SetEvent(g_wakeEvent);
}

void UnpairPhoneBridge() {
    AppSetStringSetting(L"phonePairCode", L"");
    AppSetStringSetting(L"phonePairToken", L"");
    AppSetStringSetting(L"phoneDeviceName", L"");
    {
        std::lock_guard<std::mutex> lock(g_stateMtx);
        g_pairCode.clear();
        g_pairToken.clear();
        g_pendingPairCode.clear();
        g_deviceName.clear();
        g_pairBurstLeft = 0;
        g_connected = false;
        g_statusText = L"Телефон отвязан";
    }
    if (g_wakeEvent) SetEvent(g_wakeEvent);
}

PhoneBridgeStatus GetPhoneBridgeStatus() {
    std::string macs, bcasts;
    std::wstring primaryMac;
    CollectLocalMacsAndBcasts(macs, bcasts, &primaryMac);
    std::lock_guard<std::mutex> lock(g_stateMtx);
    PhoneBridgeStatus s;
    s.running = g_running.load();
    s.paired = !g_pairToken.empty();
    s.connected = g_connected;
    s.remotePowerEnabled = g_remotePowerEnabled.load();
    s.autoAcceptFiles = g_autoAcceptFiles.load();
    s.savedCode = g_pairCode;
    s.deviceName = g_deviceName;
    s.statusText = g_statusText;
    s.macAddress = primaryMac;
    s.receiveDir = g_receiveDir.empty() ? GetDefaultPhoneReceiveDir() : g_receiveDir;
    s.lastReceivedText = g_lastReceivedText;
    s.lastSentText = g_lastSentText;
    s.lastReceivedFilePath = g_lastReceivedFilePath;
    s.lastTransferStatus = g_lastTransferStatus;
    s.pendingOffer = g_pendingOffer;
    s.xferProgress = g_xferProgress;
    s.lastNotifMs = g_lastNotifMs;
    s.lastCmdMs = g_lastCmdMs;
    return s;
}

std::wstring GetDefaultPhoneReceiveDir() {
    PWSTR dlPath = nullptr;
    std::wstring out;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Downloads, 0, nullptr, &dlPath)) && dlPath) {
        out = std::wstring(dlPath) + L"\\NexusFlow";
        CoTaskMemFree(dlPath);
    } else {
        out = AppDataDir() + L"\\Received";
    }
    return out;
}

void ApplyPhoneFileSettings(bool autoAcceptFiles, const std::wstring& receiveDir) {
    g_autoAcceptFiles.store(autoAcceptFiles);
    std::lock_guard<std::mutex> lock(g_stateMtx);
    g_receiveDir = receiveDir;
}

bool SendTextToPhone(const std::wstring& text) {
    if (text.empty()) return false;
    std::string utf8 = WToUtf8(text);
    if (utf8.empty()) return false;
    std::string id = MakeNextXferId();
    std::string line = "XFER_READY|" + id + "|TEXT|" + std::to_string(utf8.size()) + "|clipboard\n";
    {
        std::lock_guard<std::mutex> lock(g_stateMtx);
        if (!g_connected) return false;
        OutboundXfer xf;
        xf.id = id;
        xf.isFile = false;
        xf.name = L"text.txt";
        xf.textUtf8 = std::move(utf8);
        xf.totalBytes = xf.textUtf8.size();
        xf.createdMs = GetTickCount64();
        g_outXfers[id] = std::move(xf);
        if (g_txLines.size() >= 32) g_txLines.pop_front();
        g_txLines.push_back(std::move(line));
        g_lastSentText = text;
        g_lastTransferStatus = L"Отправка текста на телефон (" + std::to_wstring(text.size()) + L" симв.)...";
    }
    if (g_wakeEvent) SetEvent(g_wakeEvent);
    NotifyIslandSettingChange(L"Текст → телефон", std::to_wstring(text.size()) + L" симв.", false);
    return true;
}

bool SendClipboardTextToPhone(HWND ownerHwnd) {
    std::wstring text;
    for (int attempt = 0; attempt < 5; ++attempt) {
        if (OpenClipboard(ownerHwnd)) {
            HANDLE hData = GetClipboardData(CF_UNICODETEXT);
            if (hData) {
                const wchar_t* p = static_cast<const wchar_t*>(GlobalLock(hData));
                if (p) {
                    text = p;
                    GlobalUnlock(hData);
                }
            }
            CloseClipboard();
            break;
        }
        Sleep(10);
    }
    if (text.empty()) return false;
    return SendTextToPhone(text);
}

bool SendFileToPhone(const std::wstring& filePath) {
    if (filePath.empty()) return false;
    WIN32_FILE_ATTRIBUTE_DATA fad{};
    if (!GetFileAttributesExW(filePath.c_str(), GetFileExInfoStandard, &fad) ||
        (fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
        return false;
    }
    uint64_t fsize = (static_cast<uint64_t>(fad.nFileSizeHigh) << 32) | fad.nFileSizeLow;
    std::wstring cleanName = SanitizeTransferFileName(filePath);
    std::string id = MakeNextXferId();
    std::string line = "XFER_READY|" + id + "|FILE|" + std::to_string(fsize) + "|" + WToUtf8(cleanName) + "\n";
    {
        std::lock_guard<std::mutex> lock(g_stateMtx);
        if (!g_connected) return false;
        OutboundXfer xf;
        xf.id = id;
        xf.isFile = true;
        xf.name = cleanName;
        xf.filePath = filePath;
        xf.totalBytes = fsize;
        xf.createdMs = GetTickCount64();
        g_outXfers[id] = std::move(xf);
        if (g_txLines.size() >= 32) g_txLines.pop_front();
        g_txLines.push_back(std::move(line));
        g_lastTransferStatus = L"Подготовка отправки: " + cleanName + L" (" + FormatByteSizeW(fsize) + L")...";
    }
    if (g_wakeEvent) SetEvent(g_wakeEvent);
    return true;
}

bool AcceptPendingPhoneFile() {
    std::string line;
    std::wstring fname;
    {
        std::lock_guard<std::mutex> lock(g_stateMtx);
        if (!g_connected || !g_pendingOffer.active) return false;
        line = "XFER_ACCEPT|" + WToUtf8(g_pendingOffer.xferId) + "\n";
        fname = g_pendingOffer.fileName;
        g_pendingOffer.active = false;
        g_lastTransferStatus = L"Приём файла: " + fname + L"...";
        if (g_txLines.size() >= 32) g_txLines.pop_front();
        g_txLines.push_back(std::move(line));
    }
    if (g_wakeEvent) SetEvent(g_wakeEvent);
    return true;
}

void RejectPendingPhoneFile() {
    std::lock_guard<std::mutex> lock(g_stateMtx);
    if (!g_pendingOffer.active) return;
    std::string line = "XFER_REJECT|" + WToUtf8(g_pendingOffer.xferId) + "\n";
    g_lastTransferStatus = L"Отклонён: " + g_pendingOffer.fileName;
    g_pendingOffer = PhoneTransferOffer{};
    if (g_connected) {
        if (g_txLines.size() >= 32) g_txLines.pop_front();
        g_txLines.push_back(std::move(line));
        if (g_wakeEvent) SetEvent(g_wakeEvent);
    }
}

bool SendPhoneNotificationReply(const std::wstring& replyId, const std::wstring& text) {
    if (replyId.empty() || text.empty()) return false;
    std::wstring cleanId = replyId;
    std::wstring cleanTxt = text;
    for (auto& ch : cleanId) if (ch == L'|' || ch == L'\r' || ch == L'\n') ch = L' ';
    for (auto& ch : cleanTxt) if (ch == L'|' || ch == L'\r' || ch == L'\n') ch = L' ';
    std::string line = "REPLY|" + WToUtf8(cleanId) + "|" + WToUtf8(cleanTxt) + "\n";
    {
        std::lock_guard<std::mutex> lock(g_stateMtx);
        if (!g_connected) return false;
        if (g_txLines.size() >= 16) g_txLines.pop_front();
        g_txLines.push_back(std::move(line));
    }
    LogBridgeDiag(L"TX REPLY id=" + cleanId);
    if (g_wakeEvent) SetEvent(g_wakeEvent);
    return true;
}

bool SendPhoneMarkRead(const std::wstring& replyId) {
    if (replyId.empty()) return false;
    std::wstring cleanId = replyId;
    for (auto& ch : cleanId) if (ch == L'|' || ch == L'\r' || ch == L'\n') ch = L' ';
    std::string line = "MARKREAD|" + WToUtf8(cleanId) + "\n";
    {
        std::lock_guard<std::mutex> lock(g_stateMtx);
        if (!g_connected) return false;
        if (g_txLines.size() >= 16) g_txLines.pop_front();
        g_txLines.push_back(std::move(line));
    }
    LogBridgeDiag(L"TX MARKREAD id=" + cleanId);
    if (g_wakeEvent) SetEvent(g_wakeEvent);
    return true;
}
