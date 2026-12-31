//
// AirPodsDesktop - AirPods Desktop User Experience Enhancement Program.
// Copyright (C) 2021-2022 SpriteOvO
//
// This program is free software: you can redistribute it and/or modify
// it under the terms of the GNU General Public License as published by
// the Free Software Foundation, either version 3 of the License, or
// (at your option) any later version.
//
// This program is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
// GNU General Public License for more details.
//
// You should have received a copy of the GNU General Public License
// along with this program.  If not, see <https://www.gnu.org/licenses/>.
//

#include "AapEarMonitor.h"

#include <windows.h>
#include <setupapi.h>
#include <cfgmgr32.h>
#include <devpkey.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <string>
#include <vector>

#include "../Logger.h"

namespace Core::Aap {
namespace {

constexpr GUID kMagicAapInterfaceGuid = {
    0x9EEC98BB, 0x3C54, 0x45D4, {0xA8, 0x43, 0x79, 0x00, 0xC4, 0x63, 0x5E, 0x08}};
constexpr GUID kAapServiceInterfaceGuid = {
    0x74EC2172, 0x0BAD, 0x4D01, {0x8F, 0x77, 0x99, 0x7B, 0x2B, 0xE0, 0x72, 0x2A}};

constexpr std::array<uint8_t, 16> kHandshakePacket = {
    0x00, 0x00, 0x04, 0x00, 0x01, 0x00, 0x02, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
constexpr std::array<uint8_t, 14> kEnableFeaturesPacket = {
    0x04, 0x00, 0x04, 0x00, 0x4D, 0x00, 0xD7,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
constexpr std::array<uint8_t, 10> kRequestNotificationsPacket = {
    0x04, 0x00, 0x04, 0x00, 0x0F, 0x00, 0xFF, 0xFF, 0xFF, 0xFF};

constexpr int kMaxSessions = 4;
constexpr DWORD kReadSilenceTimeoutMs = 3000;
constexpr DWORD kInitAckWindowMs = 500;
constexpr size_t kMaxLoggedPackets = 6;

struct InterfaceCandidate {
    std::wstring path;
    const char *kind{};
};

struct HandleGuard {
    HANDLE handle{INVALID_HANDLE_VALUE};
    ~HandleGuard()
    {
        if (handle != nullptr && handle != INVALID_HANDLE_VALUE) {
            CloseHandle(handle);
        }
    }
    HandleGuard() = default;
    explicit HandleGuard(HANDLE h) : handle{h} {}
    HandleGuard(const HandleGuard &) = delete;
    HandleGuard &operator=(const HandleGuard &) = delete;
};

struct DevInfoGuard {
    HDEVINFO handle{INVALID_HANDLE_VALUE};
    ~DevInfoGuard()
    {
        if (handle != INVALID_HANDLE_VALUE) {
            SetupDiDestroyDeviceInfoList(handle);
        }
    }
};

// Keeps one overlapped ReadFile armed while init writes run, and guarantees CancelIoEx + drain
// before OVERLAPPED/buffer/event leave scope on every exit path.
struct PendingRead {
    HANDLE device{INVALID_HANDLE_VALUE};
    HANDLE stopEvent{nullptr};
    HANDLE readEvent{nullptr};
    OVERLAPPED overlapped{};
    std::array<uint8_t, 4096> buffer{};
    bool pending{false};

    PendingRead(HANDLE dev, HANDLE stop) : device{dev}, stopEvent{stop}
    {
        readEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    }

    ~PendingRead()
    {
        CancelAndDrain();
        if (readEvent != nullptr) {
            CloseHandle(readEvent);
        }
    }

    PendingRead(const PendingRead &) = delete;
    PendingRead &operator=(const PendingRead &) = delete;

    void CancelAndDrain()
    {
        if (!pending) {
            return;
        }
        DWORD bytes = 0;
        CancelIoEx(device, &overlapped);
        GetOverlappedResult(device, &overlapped, &bytes, TRUE);
        pending = false;
    }

    // Returns true if a read completed synchronously (with `outBytes` / `outErr` set).
    bool ArmIfNeeded(DWORD &outBytes, DWORD &outErr)
    {
        outBytes = 0;
        outErr = ERROR_SUCCESS;
        if (pending) {
            return false;
        }
        ResetEvent(readEvent);
        overlapped = {};
        overlapped.hEvent = readEvent;
        BOOL ok = ReadFile(
            device, buffer.data(), static_cast<DWORD>(buffer.size()), &outBytes, &overlapped);
        if (ok) {
            return true;
        }
        const DWORD err = GetLastError();
        if (err == ERROR_IO_PENDING) {
            pending = true;
            return false;
        }
        outErr = err;
        return true;
    }

    enum class WaitResult { Packet, Timeout, Stopped, Error };

    WaitResult Wait(DWORD timeoutMs, DWORD &outBytes, DWORD &outErr)
    {
        if (readEvent == nullptr) {
            outErr = ERROR_OUTOFMEMORY;
            return WaitResult::Error;
        }

        if (!pending) {
            if (ArmIfNeeded(outBytes, outErr)) {
                return outErr == ERROR_SUCCESS ? WaitResult::Packet : WaitResult::Error;
            }
        }

        HANDLE handles[2] = {stopEvent, readEvent};
        const DWORD wait = WaitForMultipleObjects(2, handles, FALSE, timeoutMs);
        if (wait == WAIT_OBJECT_0) {
            CancelAndDrain();
            return WaitResult::Stopped;
        }
        if (wait == WAIT_OBJECT_0 + 1) {
            pending = false;
            BOOL ok = GetOverlappedResult(device, &overlapped, &outBytes, FALSE);
            outErr = ok ? ERROR_SUCCESS : GetLastError();
            return ok ? WaitResult::Packet : WaitResult::Error;
        }
        if (wait == WAIT_TIMEOUT) {
            return WaitResult::Timeout;
        }
        CancelAndDrain();
        outErr = GetLastError();
        return WaitResult::Error;
    }
};

bool EqualsCaseInsensitive(std::wstring_view a, std::wstring_view b)
{
    if (a.size() != b.size()) {
        return false;
    }
    for (size_t i = 0; i < a.size(); ++i) {
        if (std::towupper(a[i]) != std::towupper(b[i])) {
            return false;
        }
    }
    return true;
}

std::string FormatPacketHead(std::span<const uint8_t> packet, size_t maxBytes = 12)
{
    const size_t count = std::min(packet.size(), maxBytes);
    std::string out;
    out.reserve(count * 3);
    char hex[4]{};
    for (size_t i = 0; i < count; ++i) {
        std::snprintf(hex, sizeof(hex), i == 0 ? "%02X" : " %02X", packet[i]);
        out += hex;
    }
    return out;
}

bool IsHandshakeAck(std::span<const uint8_t> data)
{
    // AirPods Pro 3 responds with an 18-byte record starting with `01 00 04 00`.
    return data.size() >= 4 && data[0] == 0x01 && data[1] == 0x00 && data[2] == 0x04 &&
           data[3] == 0x00;
}

bool IsFeatureFlagsAck(std::span<const uint8_t> data)
{
    return data.size() >= 6 && data[0] == 0x04 && data[1] == 0x00 && data[2] == 0x04 &&
           data[3] == 0x00 && data[4] == 0x2B && data[5] == 0x00;
}

std::vector<InterfaceCandidate> FindMatchingInterfacePaths(uint64_t targetAddress)
{
    std::vector<InterfaceCandidate> matched;
    if (targetAddress == 0) {
        return matched;
    }

    const auto enumerate = [&](const GUID &guid, const char *kind, const wchar_t *enumerator) {
        HDEVINFO rawSet = SetupDiGetClassDevsW(
            &guid, enumerator, nullptr, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
        if (rawSet == INVALID_HANDLE_VALUE) {
            return;
        }
        DevInfoGuard guard{rawSet};

        SP_DEVICE_INTERFACE_DATA ifData{};
        ifData.cbSize = sizeof(ifData);
        for (DWORD idx = 0; SetupDiEnumDeviceInterfaces(rawSet, nullptr, &guid, idx, &ifData);
             ++idx)
        {
            DWORD required = 0;
            SetupDiGetDeviceInterfaceDetailW(rawSet, &ifData, nullptr, 0, &required, nullptr);
            if (required == 0) {
                continue;
            }

            std::vector<uint8_t> buf(required);
            auto *detail = reinterpret_cast<PSP_DEVICE_INTERFACE_DETAIL_DATA_W>(buf.data());
            detail->cbSize = sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W);
            SP_DEVINFO_DATA devInfo{};
            devInfo.cbSize = sizeof(devInfo);
            if (!SetupDiGetDeviceInterfaceDetailW(
                    rawSet, &ifData, detail, required, nullptr, &devInfo))
            {
                continue;
            }

            const std::wstring path{detail->DevicePath};
            std::wstring instanceId;
            std::wstring parentId;

            wchar_t idBuf[MAX_DEVICE_ID_LEN]{};
            if (SetupDiGetDeviceInstanceIdW(rawSet, &devInfo, idBuf, MAX_DEVICE_ID_LEN, nullptr)) {
                instanceId = idBuf;
            }

            DEVINST parent = 0;
            if (CM_Get_Parent(&parent, devInfo.DevInst, 0) == CR_SUCCESS) {
                wchar_t parentBuf[MAX_DEVICE_ID_LEN]{};
                if (CM_Get_Device_IDW(parent, parentBuf, MAX_DEVICE_ID_LEN, 0) == CR_SUCCESS) {
                    parentId = parentBuf;
                }
            }

            auto addr = ExtractBluetoothAddressFromPath(instanceId);
            if (!addr.has_value()) {
                addr = ExtractBluetoothAddressFromPath(parentId);
            }
            if (!addr.has_value()) {
                addr = ExtractBluetoothAddressFromPath(path);
            }
            if (addr != targetAddress) {
                continue;
            }

            const bool duplicate = std::any_of(
                matched.begin(), matched.end(), [&](const InterfaceCandidate &existing) {
                    return EqualsCaseInsensitive(existing.path, path);
                });
            if (!duplicate) {
                matched.push_back({path, kind});
            }
        }
    };

    enumerate(kMagicAapInterfaceGuid, "MagicAAP", L"BTHENUM");
    enumerate(kAapServiceInterfaceGuid, "AAP-Service", L"BTHENUM");
    if (matched.empty()) {
        enumerate(kMagicAapInterfaceGuid, "MagicAAP", nullptr);
        enumerate(kAapServiceInterfaceGuid, "AAP-Service", nullptr);
    }
    return matched;
}

bool WriteOverlapped(
    HANDLE hDevice, HANDLE stopEvent, std::span<const uint8_t> data, DWORD &outErr,
    DWORD timeoutMs = 2000)
{
    outErr = ERROR_SUCCESS;
    HANDLE rawEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (rawEvent == nullptr) {
        outErr = GetLastError();
        return false;
    }
    HandleGuard eventGuard{rawEvent};

    OVERLAPPED overlapped{};
    overlapped.hEvent = rawEvent;

    DWORD bytesWritten = 0;
    BOOL ok = WriteFile(
        hDevice, data.data(), static_cast<DWORD>(data.size()), &bytesWritten, &overlapped);
    if (!ok) {
        const DWORD err = GetLastError();
        if (err == ERROR_IO_PENDING) {
            HANDLE handles[2] = {stopEvent, rawEvent};
            const DWORD wait = WaitForMultipleObjects(2, handles, FALSE, timeoutMs);
            if (wait == WAIT_OBJECT_0 + 1) {
                ok = GetOverlappedResult(hDevice, &overlapped, &bytesWritten, FALSE);
                if (!ok) {
                    outErr = GetLastError();
                }
            }
            else {
                CancelIoEx(hDevice, &overlapped);
                GetOverlappedResult(hDevice, &overlapped, &bytesWritten, TRUE);
                outErr = (wait == WAIT_TIMEOUT) ? ERROR_TIMEOUT : ERROR_OPERATION_ABORTED;
                return false;
            }
        }
        else {
            outErr = err;
            return false;
        }
    }
    return ok && bytesWritten == data.size();
}

} // namespace

EarMonitor::EarMonitor()
{
    _stopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
}

EarMonitor::~EarMonitor()
{
    Stop();
    if (_stopEvent != nullptr) {
        CloseHandle(static_cast<HANDLE>(_stopEvent));
        _stopEvent = nullptr;
    }
}

void EarMonitor::SetCallbacks(OnReadingFn onReading, OnDisconnectedFn onDisconnected)
{
    std::lock_guard<std::mutex> lock{_mutex};
    _onReading = std::move(onReading);
    _onDisconnected = std::move(onDisconnected);
}

bool EarMonitor::IsRunning() const
{
    return _running.load();
}

void EarMonitor::Stop()
{
    if (_stopEvent != nullptr) {
        SetEvent(static_cast<HANDLE>(_stopEvent));
    }
    _worker.request_stop();
    if (_worker.joinable()) {
        _worker.join();
    }
    _running.store(false);
}

void EarMonitor::Start(uint64_t bluetoothAddress)
{
    Stop();
    if (bluetoothAddress == 0 || _stopEvent == nullptr) {
        return;
    }

    HANDLE stopEvent = static_cast<HANDLE>(_stopEvent);
    ResetEvent(stopEvent);
    _running.store(true);

    _worker = std::jthread{[this, bluetoothAddress, stopEvent](std::stop_token stopToken) {
        struct RunningGuard {
            std::atomic<bool> &flag;
            ~RunningGuard()
            {
                flag.store(false);
            }
        } runningGuard{_running};

        const auto handlePacket = [&](std::span<const uint8_t> packet, size_t &loggedCount,
                                      bool &receivedAny, bool &receivedEar) {
            receivedAny = true;
            if (loggedCount < kMaxLoggedPackets) {
                ++loggedCount;
                LOG(Info, "AAP rx #{}: len={}, head={}", loggedCount, packet.size(),
                    FormatPacketHead(packet));
            }
            else {
                LOG(Trace, "AAP packet received: size={}, op={:#04x} {:#04x}", packet.size(),
                    packet.size() > 4 ? packet[4] : 0, packet.size() > 5 ? packet[5] : 0);
            }

            if (const auto reading = ParseEarDetectionPacket(packet)) {
                receivedEar = true;
                LOG(Info, "AAP ear packet: primary={}, secondary={}",
                    static_cast<unsigned>(reading->primary),
                    static_cast<unsigned>(reading->secondary));
                OnReadingFn onReading;
                {
                    std::lock_guard<std::mutex> lock{_mutex};
                    onReading = _onReading;
                }
                if (onReading) {
                    onReading(*reading);
                }
            }
        };

        const auto notifyDisconnected = [&]() {
            OnDisconnectedFn onDisconnected;
            {
                std::lock_guard<std::mutex> lock{_mutex};
                onDisconnected = _onDisconnected;
            }
            if (onDisconnected) {
                onDisconnected();
            }
        };

        bool openedOnce = false;
        bool fatalReadError = false;

        for (int session = 1; session <= kMaxSessions && !stopToken.stop_requested(); ++session) {
            if (session > 1) {
                const DWORD delayMs = openedOnce ? 500 : static_cast<DWORD>((session - 1) * 1000);
                if (WaitForSingleObject(stopEvent, delayMs) == WAIT_OBJECT_0 ||
                    stopToken.stop_requested())
                {
                    return;
                }
            }

            const auto candidates = FindMatchingInterfacePaths(bluetoothAddress);
            HANDLE rawDevice = INVALID_HANDLE_VALUE;
            const char *openedKind = "";

            for (const auto &candidate : candidates) {
                if (stopToken.stop_requested()) {
                    return;
                }
                HANDLE h = CreateFileW(
                    candidate.path.c_str(), GENERIC_READ | GENERIC_WRITE,
                    FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                    FILE_FLAG_OVERLAPPED, nullptr);
                if (h != INVALID_HANDLE_VALUE) {
                    rawDevice = h;
                    openedKind = candidate.kind;
                    break;
                }
            }

            if (rawDevice == INVALID_HANDLE_VALUE) {
                continue;
            }

            openedOnce = true;
            HandleGuard deviceGuard{rawDevice};
            LOG(Info,
                "AAP ear monitor opened {} interface (session {}/{}, candidates={}).", openedKind,
                session, kMaxSessions, candidates.size());

            PendingRead reader{rawDevice, stopEvent};
            if (reader.readEvent == nullptr) {
                LOG(Warn, "AAP ear monitor: failed to create read event.");
                fatalReadError = true;
                break;
            }

            size_t loggedPackets = 0;
            bool receivedAnyPacket = false;
            bool receivedEarPacket = false;
            bool resubscribedOnce = false;

            const auto pumpAckWindow = [&](bool (*isAck)(std::span<const uint8_t>)) -> bool {
                const auto deadline =
                    std::chrono::steady_clock::now() + std::chrono::milliseconds{kInitAckWindowMs};
                while (!stopToken.stop_requested()) {
                    const auto now = std::chrono::steady_clock::now();
                    if (now >= deadline) {
                        return true;
                    }
                    const auto remainMs = static_cast<DWORD>(
                        std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now)
                            .count());
                    DWORD bytesRead = 0;
                    DWORD err = ERROR_SUCCESS;
                    const auto res = reader.Wait(std::max<DWORD>(1, remainMs), bytesRead, err);
                    if (res == PendingRead::WaitResult::Packet && bytesRead > 0) {
                        const std::span<const uint8_t> pkt{reader.buffer.data(), bytesRead};
                        handlePacket(pkt, loggedPackets, receivedAnyPacket, receivedEarPacket);
                        if (isAck(pkt)) {
                            return true;
                        }
                    }
                    else if (res == PendingRead::WaitResult::Timeout) {
                        return true;
                    }
                    else if (res == PendingRead::WaitResult::Stopped) {
                        return false;
                    }
                    else {
                        if (err != ERROR_OPERATION_ABORTED) {
                            LOG(Warn, "AAP ear monitor read failed during init (err={}).", err);
                            fatalReadError = true;
                        }
                        return false;
                    }
                }
                return false;
            };

            // Arm the first overlapped ReadFile before writing handshake/init packets so early
            // responses cannot be missed.
            {
                DWORD bytes = 0;
                DWORD err = ERROR_SUCCESS;
                if (reader.ArmIfNeeded(bytes, err)) {
                    if (err == ERROR_SUCCESS && bytes > 0) {
                        handlePacket(
                            {reader.buffer.data(), bytes}, loggedPackets, receivedAnyPacket,
                            receivedEarPacket);
                    }
                    else if (err != ERROR_SUCCESS && err != ERROR_OPERATION_ABORTED) {
                        LOG(Warn, "AAP ear monitor initial read failed (err={}).", err);
                        fatalReadError = true;
                        break;
                    }
                }
            }

            DWORD writeErr = ERROR_SUCCESS;
            if (!WriteOverlapped(rawDevice, stopEvent, kHandshakePacket, writeErr)) {
                LOG(Warn, "AAP ear monitor: failed to send handshake (err={}).", writeErr);
                continue;
            }
            if (!pumpAckWindow(IsHandshakeAck)) {
                break;
            }

            if (!WriteOverlapped(rawDevice, stopEvent, kEnableFeaturesPacket, writeErr)) {
                LOG(Warn, "AAP ear monitor: failed to send enable-features (err={}).", writeErr);
                continue;
            }
            if (!pumpAckWindow(IsFeatureFlagsAck)) {
                break;
            }

            if (!WriteOverlapped(rawDevice, stopEvent, kRequestNotificationsPacket, writeErr)) {
                LOG(Warn, "AAP ear monitor: failed to request notifications (err={}).", writeErr);
                continue;
            }
            LOG(Info,
                "AAP ear monitor initialized ({}); waiting for ear detection events.", openedKind);

            bool reopenForSilence = false;
            while (!stopToken.stop_requested()) {
                const bool needWatchdog =
                    !receivedAnyPacket || (!receivedEarPacket && !resubscribedOnce);
                const DWORD timeoutMs = needWatchdog ? kReadSilenceTimeoutMs : INFINITE;

                DWORD bytesRead = 0;
                DWORD err = ERROR_SUCCESS;
                const auto res = reader.Wait(timeoutMs, bytesRead, err);
                if (res == PendingRead::WaitResult::Packet) {
                    if (bytesRead > 0) {
                        handlePacket(
                            {reader.buffer.data(), bytesRead}, loggedPackets, receivedAnyPacket,
                            receivedEarPacket);
                    }
                }
                else if (res == PendingRead::WaitResult::Timeout) {
                    if (!receivedAnyPacket) {
                        LOG(Warn,
                            "AAP ear monitor received no packets within {} ms (attempt {}/{}); "
                            "reopening {} interface.",
                            kReadSilenceTimeoutMs, session, kMaxSessions, openedKind);
                        reopenForSilence = true;
                        break;
                    }
                    if (!receivedEarPacket && !resubscribedOnce) {
                        resubscribedOnce = true;
                        LOG(Info,
                            "AAP ear monitor received traffic but no ear packet yet; "
                            "re-sending notification subscription.");
                        if (!WriteOverlapped(
                                rawDevice, stopEvent, kRequestNotificationsPacket, writeErr))
                        {
                            LOG(Warn,
                                "AAP ear monitor: failed to re-send notifications (err={}).",
                                writeErr);
                            reopenForSilence = true;
                            break;
                        }
                    }
                }
                else if (res == PendingRead::WaitResult::Stopped) {
                    break;
                }
                else {
                    if (err != ERROR_OPERATION_ABORTED) {
                        LOG(Warn, "AAP ear monitor read failed (err={}); disconnecting.", err);
                        fatalReadError = true;
                    }
                    break;
                }
            }

            if (fatalReadError || stopToken.stop_requested() || !reopenForSilence) {
                break;
            }
        }

        if (!openedOnce && !stopToken.stop_requested()) {
            LOG(Info,
                "AAP ear monitor: MagicAAP device interface not available; using BLE ear "
                "detection.");
            return;
        }

        if (fatalReadError && !stopToken.stop_requested()) {
            notifyDisconnected();
        }
    }};
}

} // namespace Core::Aap
