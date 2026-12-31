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

#include "AirPods.h"

#include <algorithm>
#include <utility>

#include "GlobalMedia.h"
#include "../Error.h"
#include "../Helper.h"
#include "../Logger.h"

namespace Core::AirPods {

QString Details::ResolveDisplayName(QString deviceName, Model model)
{
    deviceName.remove(" - Find My");

    const bool isDefaultModelName =
        (model == Model::AirPods_Max_USB_C && deviceName == "AirPods Max") ||
        (model == Model::AirPods_5 && deviceName == "AirPods");
    return deviceName.isEmpty() || isDefaultModelName ? Helper::ToString(model) : deviceName;
}

void Details::EarDetectionTracker::SetPauseOnSingleEar(bool enable)
{
    _pauseOnSingleEar = enable;
}

std::optional<bool> Details::EarDetectionTracker::UpdateCount(int inEarCount)
{
    if (!_lastInEarCount.has_value()) {
        _lastInEarCount = inEarCount;
        return std::nullopt;
    }

    const int prevCount = *_lastInEarCount;
    _lastInEarCount = inEarCount;

    std::optional<bool> action;
    if (_pauseOnSingleEar) {
        if (inEarCount < prevCount) {
            action = false;
        }
        else if (inEarCount > prevCount) {
            action = true;
        }
    }
    else {
        const bool prevAny = (prevCount > 0);
        const bool currAny = (inEarCount > 0);
        if (prevAny != currAny) {
            action = currAny;
        }
    }

    // Avoid duplicate Pause on simultaneous dual-ear removal (2 -> 1 -> 0) and duplicate Play on
    // re-insertion (0 -> 1 -> 2), which can trigger legacy Play/Pause key toggles.
    if (!action.has_value() || _lastEmittedPlay == action) {
        return std::nullopt;
    }
    _lastEmittedPlay = action;
    return action;
}

std::optional<bool> Details::EarDetectionTracker::Update(const State &state)
{
    const int inEarCount = (state.pods.left.isInEar ? 1 : 0) + (state.pods.right.isInEar ? 1 : 0);
    return UpdateCount(inEarCount);
}

void Details::EarDetectionTracker::Reset()
{
    _lastInEarCount.reset();
    _lastEmittedPlay.reset();
}

Manager::Manager(QObject *parent) : QObject{parent}
{
    _stateMgr.SetOnDiscardState([this] {
        _lidTracker.OnLost(Details::LidTracker::Clock::now());
        QMetaObject::invokeMethod(this, [this] { emit Disconnected(); }, Qt::QueuedConnection);
    });

    _adWatcher.CbReceived() += [this](auto &&...args) {
        std::optional<bool> mediaAction;
        {
            std::lock_guard<std::mutex> lock{_mutex};
            mediaAction = OnAdvertisementReceived(std::forward<decltype(args)>(args)...);
        }
        // Run cross-process media pause/play outside `_mutex` so subsequent BLE frames are not blocked.
        if (mediaAction.has_value()) {
            if (*mediaAction) {
                GlobalMedia::Play();
            }
            else {
                GlobalMedia::Pause();
            }
        }
    };

    _aapEarMonitor.SetCallbacks(
        [this](Core::Aap::EarDetectionReading reading) { OnAapEarDetectionReceived(reading); },
        [this] { OnAapMonitorDisconnected(); });

    _adWatcher.CbStateChanged() += [this](auto &&...args) {
        std::lock_guard<std::mutex> lock{_mutex};
        OnAdvWatcherStateChanged(std::forward<decltype(args)>(args)...);
    };
}

Manager::~Manager()
{
    _aapEarMonitor.Stop();
    StopScanner();

    _deviceLookupThread.request_stop();
    if (_deviceLookupThread.joinable()) {
        _deviceLookupThread.join();
    }
}

void Manager::StartScanner()
{
    {
        std::lock_guard<std::mutex> lock{_mutex};
        if (!_boundDevice.has_value() || !_deviceConnected) {
            LOG(Info, "Skip Bluetooth AdvWatcher start because the bound device is disconnected.");
            return;
        }
        if (_scannerWanted) {
            return;
        }
        _scannerWanted = true;
    }

    if (!_adWatcher.Start()) {
        std::lock_guard<std::mutex> lock{_mutex};
        _scannerWanted = false;
        LOG(Warn, "Bluetooth AdvWatcher start failed.");
    }
    else {
        LOG(Info, "Bluetooth AdvWatcher start succeeded.");
    }
}

void Manager::StopScanner()
{
    {
        std::lock_guard<std::mutex> lock{_mutex};
        if (!_scannerWanted) {
            return;
        }
        _scannerWanted = false;
    }

    if (!_adWatcher.Stop()) {
        LOG(Warn, "AsyncScanner::Stop() failed.");
    }
    else {
        LOG(Info, "AsyncScanner::Stop() succeeded.");
    }
}

void Manager::OnRssiMinChanged(int16_t rssiMin)
{
    std::lock_guard<std::mutex> lock{_mutex};
    _stateMgr.OnRssiMinChanged(rssiMin);
}

void Manager::OnAutomaticEarDetectionChanged(bool enable)
{
    std::lock_guard<std::mutex> lock{_mutex};
    _automaticEarDetection = enable;
}

void Manager::OnPauseOnSingleEarChanged(bool enable)
{
    std::lock_guard<std::mutex> lock{_mutex};
    _earDetection.SetPauseOnSingleEar(enable);
    LOG(Info, "pause_on_single_ear changed to {}", enable);
}

void Manager::OnManualDisconnectRequested()
{
    {
        std::lock_guard<std::mutex> lock{_mutex};
        _suppressEarDetection = true;
        _aapEarActive = false;
        _earDetection.Reset();
        _lidTracker.Reset();
        _stateMgr.Disconnect();
    }
    // Synchronously release any MagicAAP handle outside `_mutex` before QuickConnect disables PnP nodes.
    _aapEarMonitor.Stop();
    QMetaObject::invokeMethod(this, [this] { StopScanner(); }, Qt::QueuedConnection);
    LOG(Info,
        "Manual disconnect requested: suppressing ear detection and clearing cached battery.");
}

void Manager::SetEarDetectionSuppressed(bool suppressed)
{
    bool shouldResumeScanner = false;
    uint64_t aapAddressToStart = 0;
    {
        std::lock_guard<std::mutex> lock{_mutex};
        if (_suppressEarDetection != suppressed) {
            _suppressEarDetection = suppressed;
            LOG(Info, "Ear detection suppression set to {}.", suppressed);
        }
        shouldResumeScanner =
            !suppressed && _boundDevice.has_value() && _deviceConnected && !_scannerWanted;
        if (!suppressed && _boundDevice.has_value() && _deviceConnected &&
            !_aapEarMonitor.IsRunning())
        {
            aapAddressToStart = _boundDevice->GetAddress();
        }
    }

    if (aapAddressToStart != 0) {
        _aapEarMonitor.Start(aapAddressToStart);
    }
    if (shouldResumeScanner) {
        QMetaObject::invokeMethod(this, [this] { StartScanner(); }, Qt::QueuedConnection);
    }
}

void Manager::OnBoundDeviceAddressChanged(uint64_t address)
{
    _aapEarMonitor.Stop();
    _deviceLookupThread.request_stop();
    if (_deviceLookupThread.joinable()) {
        _deviceLookupThread.join();
    }

    std::lock_guard<std::mutex> lock{_mutex};

    _requestedDeviceAddress = address;
    _boundDevice.reset();
    _boundModel = Model::Unknown;
    _deviceConnected = false;
    _aapEarActive = false;
    _stateMgr.Disconnect();
    _lidTracker.Reset();
    _earDetection.Reset();
    emit DeviceConnectionChanged(false);
    QMetaObject::invokeMethod(this, [this] { StopScanner(); }, Qt::QueuedConnection);

    if (address == 0) {
        LOG(Info, "Unbind device.");
        return;
    }

    LOG(Info, "Bind a new device.");

    _deviceLookupThread = std::jthread{[this, address](std::stop_token stopToken) {
        OS::Windows::Winrt::Initialize();
        auto device = Bluetooth::DeviceManager::FindDevice(address);
        if (stopToken.stop_requested()) {
            return;
        }

        QMetaObject::invokeMethod(
            this,
            [this, address, device = std::move(device)]() mutable {
                CompleteBoundDeviceLookup(address, std::move(device));
            },
            Qt::QueuedConnection);
    }};
}

void Manager::CompleteBoundDeviceLookup(uint64_t address, std::optional<Bluetooth::Device> device)
{
    std::lock_guard<std::mutex> lock{_mutex};

    if (address != _requestedDeviceAddress) {
        LOG(Info, "Ignore a stale bound-device lookup result.");
        return;
    }

    if (!device.has_value()) {
        LOG(Warn, "The bound device address is no longer available.");
        emit BoundDeviceUnavailable();
        return;
    }

    _boundDevice = std::move(device);
    _boundModel = AppleCP::AirPods::GetModel(_boundDevice->GetProductId());

    _deviceName = QString::fromStdString([&] {
        auto name = _boundDevice->GetName();
        return name.find("Bluetooth") != std::string::npos ? std::string{} : name;
    }());

    _boundDevice->CbConnectionStatusChanged() += [this](auto &&...args) {
        std::lock_guard<std::mutex> lock{_mutex};
        OnBoundDeviceConnectionStateChanged(std::forward<decltype(args)>(args)...);
    };

    OnBoundDeviceConnectionStateChanged(_boundDevice->GetConnectionState());
}

void Manager::OnBoundDeviceConnectionStateChanged(Bluetooth::DeviceState state)
{
    const bool oldDeviceConnected = _deviceConnected;
    bool newDeviceConnected = state == Bluetooth::DeviceState::Connected;
    bool doDisconnect = oldDeviceConnected && !newDeviceConnected;
    _deviceConnected = newDeviceConnected;
    if (newDeviceConnected) {
        _suppressEarDetection = false;
    }
    else {
        _aapEarActive = false;
    }
    const uint64_t aapAddress =
        (newDeviceConnected && _boundDevice.has_value()) ? _boundDevice->GetAddress() : 0;
    emit DeviceConnectionChanged(newDeviceConnected);

    QMetaObject::invokeMethod(
        this,
        [this, newDeviceConnected, aapAddress] {
            if (newDeviceConnected) {
                bool shouldStartAap = false;
                {
                    std::lock_guard<std::mutex> lock{_mutex};
                    shouldStartAap = _deviceConnected && !_suppressEarDetection;
                }
                if (shouldStartAap && aapAddress != 0) {
                    _aapEarMonitor.Start(aapAddress);
                }
                StartScanner();
            }
            else {
                _aapEarMonitor.Stop();
                StopScanner();
            }
        },
        Qt::QueuedConnection);

    if (doDisconnect) {
        _stateMgr.Disconnect();
        // The AirPods drop the Bluetooth connection when the lid closes, and the scanner stops
        // before the closed lid is advertised. Forget the last lid state so that the next
        // opening always shows the popup.
        _lidTracker.Reset();
        _earDetection.Reset();
    }

    LOG(Info, "The device we bound is updated. current: {}, new: {}", oldDeviceConnected,
        newDeviceConnected);
}

std::optional<bool> Manager::OnStateChanged(Details::StateManager::UpdateEvent updateEvent)
{
    const auto &oldState = updateEvent.oldState;
    auto &newState = updateEvent.newState;

    newState.displayName = Details::ResolveDisplayName(_deviceName, newState.model);

    emit StateUpdated(newState);

    using Lid = Details::LidTracker::Lid;
    const auto lidOf = [](const State &state) {
        if (!state.caseBox.isBothPodsInCase) {
            return Lid::Unobservable;
        }
        return state.caseBox.isLidOpened ? Lid::Opened : Lid::Closed;
    };
    std::optional<Lid> oldLid;
    if (oldState.has_value()) {
        oldLid = lidOf(*oldState);
    }
    const auto lidOpened =
        _lidTracker.Update(oldLid, lidOf(newState), Details::LidTracker::Clock::now());
    if (lidOpened.has_value()) {
        OnLidOpened(*lidOpened);
    }

    // When MagicAAP is delivering real-time ear-detection packets, skip BLE ear transitions to
    // avoid double-triggers or stale non-broadcasting pod flags overriding AAP.
    if (!_aapEarActive) {
        // Compared against the tracker rather than `oldState`: `StateManager` drops its cached state
        // when the device is lost, and the next update would otherwise start over without a baseline.
        if (auto changed = _earDetection.Update(newState)) {
            return OnBothInEar(*changed, newState.pods.left.isInEar, newState.pods.right.isInEar);
        }
    }
    return std::nullopt;
}

void Manager::OnAapEarDetectionReceived(Core::Aap::EarDetectionReading reading)
{
    const bool primaryInEar = (reading.primary == Core::Aap::EarStatus::InEar);
    const bool secondaryInEar = (reading.secondary == Core::Aap::EarStatus::InEar);
    const int inEarCount = (primaryInEar ? 1 : 0) + (secondaryInEar ? 1 : 0);

    std::optional<bool> mediaAction;
    {
        std::lock_guard<std::mutex> lock{_mutex};
        if (!_deviceConnected || _suppressEarDetection) {
            return;
        }
        if (!_aapEarActive) {
            _aapEarActive = true;
            _earDetection.Reset();
            LOG(Info,
                "AAP ear monitor active (primary={}, secondary={}); overriding BLE ear detection.",
                Helper::ToUnderlying(reading.primary), Helper::ToUnderlying(reading.secondary));
        }
        if (auto changed = _earDetection.UpdateCount(inEarCount)) {
            mediaAction = OnBothInEar(*changed, primaryInEar, secondaryInEar);
        }
    }

    if (mediaAction.has_value()) {
        if (*mediaAction) {
            GlobalMedia::Play();
        }
        else {
            GlobalMedia::Pause();
        }
    }
}

void Manager::OnAapMonitorDisconnected()
{
    std::lock_guard<std::mutex> lock{_mutex};
    if (_aapEarActive) {
        _aapEarActive = false;
        _earDetection.Reset();
        LOG(Info, "AAP ear monitor disconnected; falling back to BLE ear detection.");
    }
}

void Manager::OnLidOpened(bool opened)
{
    emit LidToggled(opened);
}

std::optional<bool> Manager::OnBothInEar(bool isBothInEar, bool leftInEar, bool rightInEar)
{
    if (_suppressEarDetection) {
        LOG(Info, "automatic_ear_detection: suppressed during manual disconnect. ({}, L={}, R={})",
            isBothInEar, leftInEar, rightInEar);
        return std::nullopt;
    }

    if (!_automaticEarDetection) {
        LOG(Info,
            "automatic_ear_detection: Do nothing because it is disabled. ({}, L={}, R={})",
            isBothInEar, leftInEar, rightInEar);
        return std::nullopt;
    }

    LOG(Info, "automatic_ear_detection: inEar action -> {} (L={}, R={})",
        isBothInEar ? "play" : "pause", leftInEar, rightInEar);

    return isBothInEar;
}

std::optional<bool>
Manager::OnAdvertisementReceived(const Bluetooth::AdvertisementWatcher::ReceivedData &data)
{
    if (!Details::Advertisement::IsDesiredAdv(data)) {
        return std::nullopt;
    }

    Details::Advertisement adv{data};

    if (!_deviceConnected) {
        LOG(Info, "AirPods advertisement received, but device disconnected.");
        return std::nullopt;
    }

    if (_boundModel != Model::Unknown && adv.GetAdvState().model != _boundModel) {
        LOG(Trace, "Ignore advertisement for a model other than the bound device.");
        return std::nullopt;
    }

    LOG(Trace, "AirPods advertisement received. Data: {}, Address Hash: {}, RSSI: {}",
        Helper::ToString(adv.GetDesensitizedData()), Helper::Hash(data.address), data.rssi);

    auto optUpdateEvent = _stateMgr.OnAdvReceived(std::move(adv));
    if (optUpdateEvent.has_value()) {
        return OnStateChanged(std::move(optUpdateEvent.value()));
    }
    return std::nullopt;
}

void Manager::OnAdvWatcherStateChanged(
    Bluetooth::AdvertisementWatcher::State state, const std::optional<std::string> &optError)
{
    switch (state) {
    case Bluetooth::AdvertisementWatcher::State::Started:
        emit ScannerAvailabilityChanged(true);
        LOG(Info, "Bluetooth AdvWatcher started.");
        break;

    case Bluetooth::AdvertisementWatcher::State::Stopped:
        if (_scannerWanted) {
            emit ScannerAvailabilityChanged(false);
            LOG(Warn, "Bluetooth AdvWatcher stopped. Error: '{}'.", optError.value_or("nullopt"));
        }
        else {
            LOG(Info, "Bluetooth AdvWatcher stopped intentionally.");
        }
        break;

    default:
        FatalError("Unhandled adv watcher state: '{}'", Helper::ToUnderlying(state));
    }
}

std::vector<Bluetooth::Device> GetDevices()
{
    std::vector<Bluetooth::Device> devices =
        Bluetooth::DeviceManager::GetDevicesByState(Bluetooth::DeviceState::Paired);

    LOG(Info, "Paired devices count: {}", devices.size());

    devices.erase(
        std::remove_if(
            devices.begin(), devices.end(),
            [](const auto &device) {
                const auto vendorId = device.GetVendorId();
                const auto productId = device.GetProductId();
                const auto doErase = vendorId != AppleCP::VendorId ||
                                     AppleCP::AirPods::GetModel(productId) == Model::Unknown;

                LOG(Trace, "Device VendorId: '{}', ProductId: '{}', doErase: {}", vendorId,
                    productId, doErase);
                return doErase;
            }),
        devices.end());

    LOG(Info, "AirPods devices count: {} (filtered)", devices.size());
    return devices;
}

} // namespace Core::AirPods
