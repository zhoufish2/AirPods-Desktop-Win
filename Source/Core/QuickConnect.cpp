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

#include "QuickConnect.h"

#include <algorithm>
#include <future>
#include <utility>

#include <QMetaObject>

#include "../Assert.h"
#include "../Logger.h"

namespace Core::QuickConnect {
namespace {

QString NormalizeId(QString id)
{
    id = id.trimmed();
    if (id.startsWith('{') && id.endsWith('}')) {
        id = id.mid(1, id.size() - 2);
    }
    return id.toLower();
}

} // namespace

void Backend::SetController(Controller *controller)
{
    Q_UNUSED(controller)
}

std::optional<Device> Backend::FindDevice(const QString &id, std::stop_token stopToken)
{
    const auto devices = ListDevices(stopToken);
    const auto target = NormalizeId(id);
    const auto iter = std::find_if(devices.begin(), devices.end(), [&](const Device &device) {
        return NormalizeId(device.id) == target;
    });
    if (iter == devices.end()) {
        return std::nullopt;
    }
    return *iter;
}

Controller::Controller(
    std::shared_ptr<Backend> backend, std::chrono::milliseconds resolveTimeout,
    std::chrono::milliseconds autoRetryCooldown)
    : QObject{nullptr}, _backend{std::move(backend)}, _autoRetryCooldown{autoRetryCooldown}
{
    APD_ASSERT(_backend != nullptr);

    _link->controller = this;
    _backend->SetController(this);

    _resolveTimer.setSingleShot(true);
    _resolveTimer.setInterval(resolveTimeout);
    QObject::connect(&_resolveTimer, &QTimer::timeout, this, &Controller::ResolveTimedOut);

    _bootGuardTimer.setSingleShot(true);
    QObject::connect(
        &_bootGuardTimer, &QTimer::timeout, this, &Controller::DisarmBootDisconnectGuard);

    _externalSleepLockTimer.setSingleShot(true);
    QObject::connect(&_externalSleepLockTimer, &QTimer::timeout, this, [this] {
        if (_bootSleepLockEnabled && !_deviceId.isEmpty() && !IsBusy() &&
            _connectionState == ConnectionState::Disconnected)
        {
            LOG(Info, "External disconnect settled; engaging PnP sleep lock.");
            TriggerBootSleepLock(_deviceId, true, true);
        }
    });
}

Controller::~Controller()
{
    _bootGuardTimer.stop();
    _externalSleepLockTimer.stop();
    // Detach the workers from this object first, so anything still running posts nowhere.
    {
        std::lock_guard<std::mutex> lock{_link->mutex};
        _link->controller = nullptr;
    }

    _deviceRefreshThread.request_stop();
    _audioRouteThread.request_stop();
    _hfpToggleThread.request_stop();
    _sleepLockThread.request_stop();
    _requestStop.request_stop();

    // The refresh worker cancels promptly - WinRT enumeration takes a stop callback and the
    // endpoint walk checks between items - so waiting for it costs nothing.
    if (_deviceRefreshThread.joinable()) {
        _deviceRefreshThread.join();
    }

    if (_audioRouteThread.joinable()) {
        _audioRouteThread.join();
    }

    if (_hfpToggleThread.joinable()) {
        _hfpToggleThread.join();
    }

    if (_sleepLockThread.joinable()) {
        _sleepLockThread.join();
    }

    // The reconnect worker can be inside a blocking KsProperty call that has no cancellation point,
    // and the driver decides when that returns. Joining it here would freeze the GUI thread on
    // quit, so let it finish on its own; it holds a shared reference to the backend and posts
    // through `_link`, so it cannot outlive anything it touches.
    if (_requestThread.joinable()) {
        _requestThread.detach();
    }

    _backend->SetController(nullptr);
}

void Controller::PostToController(
    const std::shared_ptr<Link> &link, std::function<void(Controller &)> work)
{
    std::lock_guard<std::mutex> lock{link->mutex};
    if (link->controller == nullptr) {
        return;
    }

    QMetaObject::invokeMethod(
        link->controller,
        [controller = link->controller, work = std::move(work)]() { work(*controller); },
        Qt::QueuedConnection);
}

void Controller::SetEnabled(bool enabled)
{
    _enabled = enabled;
}

bool Controller::IsEnabled() const
{
    return _enabled;
}

void Controller::SetAudioAutoConnectEnabled(bool enabled)
{
    _audioAutoConnectEnabled = enabled;
    if (!enabled) {
        _playbackActive = false;
    }
}

void Controller::SetBootSleepLockEnabled(bool enabled)
{
    const bool changed = (_bootSleepLockEnabled != enabled);
    _bootSleepLockEnabled = enabled;
    if (!changed || _deviceId.isEmpty()) {
        return;
    }
    if (!enabled) {
        _externalSleepLockTimer.stop();
        TriggerBootSleepLock(_deviceId, false);
    }
    else if (!IsBusy() && _connectionState == ConnectionState::Disconnected) {
        TriggerBootSleepLock(_deviceId, true, true);
    }
}

void Controller::SetExternalSleepLockDelay(std::chrono::milliseconds delay)
{
    _externalSleepLockDelay = delay;
}

void Controller::SetKeepHfpDisabled(bool disabled)
{
    _keepHfpDisabled = disabled;
}

void Controller::SyncBootSleepLock()
{
    if (_deviceId.isEmpty()) {
        return;
    }
    if (_bootSleepLockEnabled && !IsBusy() && _connectionState == ConnectionState::Disconnected) {
        TriggerBootSleepLock(_deviceId, true, true);
    }
    else if (!_bootSleepLockEnabled) {
        TriggerBootSleepLock(_deviceId, false);
    }
}

bool Controller::IsBusy() const
{
    return _pending || _requestRunning;
}

ConnectionState Controller::CurrentConnectionState() const
{
    return _connectionState;
}

QString Controller::CurrentDeviceName() const
{
    if (!_activeDeviceName.isEmpty()) {
        return _activeDeviceName;
    }
    return DeviceNameFor(_deviceId);
}

void Controller::SetConnectionState(ConnectionState state, const QString &deviceName)
{
    const bool nameChanged = !deviceName.isEmpty() && deviceName != _activeDeviceName;
    if (nameChanged) {
        _activeDeviceName = deviceName;
    }
    if (_connectionState == state && !nameChanged) {
        return;
    }
    _connectionState = state;
    emit ConnectionStateChanged(_connectionState, CurrentDeviceName());
}

void Controller::OnPlaybackStateChanged(bool playing)
{
    const bool started = playing && !_playbackActive;
    _playbackActive = playing;
    if (!started || !_audioAutoConnectEnabled || _deviceId.isEmpty() || _pending ||
        _requestRunning || std::chrono::steady_clock::now() < _nextAutoRetry)
    {
        return;
    }
    Request(true);
}

void Controller::SetDeviceId(QString id)
{
    const auto oldDeviceId = _deviceId;
    const bool changed = NormalizeId(_deviceId) != NormalizeId(id);
    _deviceId = std::move(id);

    if (changed && !oldDeviceId.isEmpty()) {
        _externalSleepLockTimer.stop();
        TriggerBootSleepLock(oldDeviceId, false);
    }

    if (_deviceId.isEmpty()) {
        _activeDeviceName.clear();
        _backend->StopObserving();
        if (!IsBusy()) {
            SetConnectionState(ConnectionState::Disconnected, {});
        }
        return;
    }

    if (changed && !IsBusy()) {
        _activeDeviceName = DeviceNameFor(_deviceId);
    }
}

std::vector<Device> Controller::Devices()
{
    return _devices;
}

QString Controller::DeviceNameFor(const QString &id) const
{
    const auto iter = std::find_if(_devices.begin(), _devices.end(), [&](const Device &device) {
        return NormalizeId(device.id) == NormalizeId(id);
    });
    return iter != _devices.end() ? iter->name : QString{};
}

void Controller::RefreshDevices()
{
    StartRefresh(false);
}

void Controller::SyncDeviceState()
{
    if (_deviceId.isEmpty()) {
        _backend->StopObserving();
        if (!IsBusy()) {
            SetConnectionState(ConnectionState::Disconnected, {});
        }
        return;
    }
    StartRefresh(true);
}

void Controller::StartRefresh(bool syncState)
{
    if (_deviceRefreshRunning.exchange(true)) {
        if (syncState) {
            _syncAfterRefresh = true;
        }
        return;
    }

    if (_deviceRefreshThread.joinable()) {
        _deviceRefreshThread.join();
    }

    const QString observeDeviceId = _deviceId;
    _deviceRefreshThread = std::jthread{[backend = _backend, link = _link, observeDeviceId,
                                         syncState](std::stop_token stopToken) {
        if (syncState && !observeDeviceId.isEmpty()) {
            auto deviceOpt = backend->FindDevice(observeDeviceId, stopToken);
            if (stopToken.stop_requested()) {
                return;
            }

            backend->ObserveDevice(observeDeviceId, stopToken);
            if (stopToken.stop_requested()) {
                return;
            }

            PostToController(link, [deviceOpt = std::move(deviceOpt),
                                    observeDeviceId](Controller &self) mutable {
                self._deviceRefreshRunning = false;

                const auto targetKey = NormalizeId(observeDeviceId);
                const auto iter =
                    std::find_if(self._devices.begin(), self._devices.end(), [&](const Device &d) {
                        return NormalizeId(d.id) == targetKey;
                    });
                if (deviceOpt.has_value()) {
                    if (iter != self._devices.end()) {
                        *iter = *deviceOpt;
                    }
                    else {
                        self._devices.push_back(*deviceOpt);
                    }
                }
                else if (iter != self._devices.end()) {
                    self._devices.erase(iter);
                }

                if (!self.IsBusy() && NormalizeId(self._deviceId) == targetKey) {
                    if (deviceOpt.has_value()) {
                        self.SetConnectionState(
                            deviceOpt->connected ? ConnectionState::Connected
                                                 : ConnectionState::Disconnected,
                            deviceOpt->name);
                        if (deviceOpt->connected && self._bootGuardActive) {
                            self.TriggerBootGuardDisconnect();
                        }
                        else if (!deviceOpt->connected && self._bootSleepLockEnabled) {
                            self.TriggerBootSleepLock(observeDeviceId, true, true);
                        }
                    }
                    else {
                        self.SetConnectionState(ConnectionState::Disconnected, {});
                    }
                }

                if (self._syncAfterRefresh) {
                    self._syncAfterRefresh = false;
                    self.SyncDeviceState();
                }
            });
            return;
        }

        auto devices = backend->ListDevices(stopToken);
        if (stopToken.stop_requested()) {
            return;
        }

        PostToController(link, [devices = std::move(devices),
                                observeDeviceId](Controller &self) mutable {
            self._devices = std::move(devices);
            self._deviceRefreshRunning = false;

            if (!self._deviceId.isEmpty() && !self.IsBusy() &&
                NormalizeId(self._deviceId) == NormalizeId(observeDeviceId))
            {
                const auto iter =
                    std::find_if(self._devices.begin(), self._devices.end(), [&](const Device &d) {
                        return NormalizeId(d.id) == NormalizeId(self._deviceId);
                    });
                if (iter != self._devices.end()) {
                    self.SetConnectionState(
                        iter->connected ? ConnectionState::Connected
                                        : ConnectionState::Disconnected,
                        iter->name);
                }
                else {
                    self.SetConnectionState(ConnectionState::Disconnected, {});
                }
            }

            emit self.DevicesChanged();

            if (self._syncAfterRefresh) {
                self._syncAfterRefresh = false;
                self.SyncDeviceState();
            }
        });
    }};
}

void Controller::TriggerDefaultAudioRoute(const QString &deviceId)
{
    if (deviceId.isEmpty()) {
        return;
    }

    _audioRouteThread.request_stop();
    if (_audioRouteThread.joinable()) {
        _audioRouteThread.join();
    }

    _audioRouteThread = std::jthread{[backend = _backend, deviceId](std::stop_token stopToken) {
        backend->EnsureDefaultAudioOutput(deviceId, stopToken);
    }};
}

void Controller::TriggerBootSleepLock(
    const QString &deviceId, bool sleeping, bool verifyLinkDisconnected)
{
    if (deviceId.isEmpty()) {
        return;
    }

    _sleepLockThread.request_stop();
    if (_sleepLockThread.joinable()) {
        _sleepLockThread.join();
    }

    const bool keepHfpDisabled = _keepHfpDisabled;
    _sleepLockThread = std::jthread{[backend = _backend, deviceId, sleeping, keepHfpDisabled,
                                     verifyLinkDisconnected](std::stop_token stopToken) {
        if (sleeping && verifyLinkDisconnected &&
            backend->IsBluetoothLinkConnected(deviceId, stopToken))
        {
            LOG(Info, "Skip PnP sleep lock because Bluetooth ACL link is still connected.");
            return;
        }
        backend->SetBootSleepLock(deviceId, sleeping, keepHfpDisabled, stopToken);
    }};
}

Outcome Controller::Toggle()
{
    if (IsBusy()) {
        const auto inFlightOutcome = _pendingAction == PendingAction::Disconnect
                                         ? Outcome::DisconnectStarted
                                         : Outcome::RequestStarted;
        const auto deviceName = _pending ? _pendingDeviceName : DeviceNameFor(_requestingDeviceId);
        EmitOutcome(inFlightOutcome, deviceName);
        return inFlightOutcome;
    }

    if (_connectionState == ConnectionState::Connected) {
        return RequestDisconnect();
    }
    return Request();
}

Outcome Controller::Request()
{
    return Request(false, false);
}

Outcome Controller::RequestStartup()
{
    if (_deviceId.isEmpty()) {
        return Outcome::NoDevice;
    }
    return Request(true, true);
}

void Controller::ApplyFastStereoMode(bool enableFastStereo)
{
    _keepHfpDisabled = enableFastStereo;
    const QString targetDeviceId = _deviceId;
    if (targetDeviceId.isEmpty()) {
        emit FastStereoModeApplied(enableFastStereo, HfpToggleResult::NoDevice);
        return;
    }

    _hfpToggleThread.request_stop();
    if (_hfpToggleThread.joinable()) {
        _hfpToggleThread.join();
    }

    _hfpToggleThread = std::jthread{[backend = _backend, link = _link, targetDeviceId,
                                     enableFastStereo](std::stop_token stopToken) {
        const auto result =
            backend->SetHandsFreeServiceEnabled(targetDeviceId, !enableFastStereo, stopToken);
        if (stopToken.stop_requested()) {
            return;
        }
        PostToController(link, [enableFastStereo, result](Controller &self) {
            emit self.FastStereoModeApplied(enableFastStereo, result);
            if (result == HfpToggleResult::Success) {
                self.SyncDeviceState();
            }
        });
    }};
}

void Controller::ArmBootDisconnectGuard(
    std::chrono::milliseconds window, std::function<bool()> isPlaybackActive)
{
    _bootGuardActive = true;
    _bootGuardDisconnectCount = 0;
    _bootGuardPlaybackCheck = std::move(isPlaybackActive);
    _bootGuardTimer.start(window);
    LOG(Info, "Boot disconnect guard armed for {} ms.", window.count());
}

void Controller::DisarmBootDisconnectGuard()
{
    if (!_bootGuardActive && !_bootGuardTimer.isActive()) {
        return;
    }
    _bootGuardTimer.stop();
    _bootGuardActive = false;
    _bootGuardPlaybackCheck = {};
    LOG(Info, "Boot disconnect guard disarmed.");
}

bool Controller::DisconnectForShutdown(std::chrono::milliseconds maxWait)
{
    if (_deviceId.isEmpty()) {
        return false;
    }
    const bool wasConnected = (_connectionState != ConnectionState::Disconnected);
    if (!wasConnected && !_bootSleepLockEnabled) {
        return false;
    }

    DisarmBootDisconnectGuard();
    _externalSleepLockTimer.stop();
    if (wasConnected) {
        emit ManualDisconnectRequested();
    }
    _deviceRefreshThread.request_stop();
    _sleepLockThread.request_stop();

    auto stopSource = std::make_shared<std::stop_source>();
    auto promise = std::make_shared<std::promise<bool>>();
    auto future = promise->get_future();
    const QString deviceId = _deviceId;
    const bool engageSleepLock = _bootSleepLockEnabled;
    const bool keepHfpDisabled = _keepHfpDisabled;

    LOG(Info, "Pre-shutdown guard (wasConnected={}, sleepLock={}, maxWait={} ms).", wasConnected,
        engageSleepLock, maxWait.count());
    std::thread{[backend = _backend, deviceId, wasConnected, engageSleepLock, keepHfpDisabled,
                 stopSource, promise]() {
        bool result = false;
        if (wasConnected) {
            result = backend->RequestDisconnect(deviceId, stopSource->get_token());
        }
        if (engageSleepLock) {
            if (wasConnected && !stopSource->stop_requested()) {
                std::this_thread::sleep_for(std::chrono::milliseconds{50});
            }
            const bool locked =
                backend->SetBootSleepLock(deviceId, true, keepHfpDisabled, stopSource->get_token());
            if (!wasConnected) {
                result = locked;
            }
        }
        promise->set_value(result);
    }}.detach();

    if (future.wait_for(maxWait) == std::future_status::ready) {
        const bool ok = future.get();
        LOG(Info, "Pre-shutdown guard finished (result={}).", ok);
        return ok;
    }

    stopSource->request_stop();
    LOG(Warn, "Pre-shutdown guard timed out after {} ms.", maxWait.count());
    return false;
}

void Controller::TriggerBootGuardDisconnect()
{
    if (!_bootGuardActive || _deviceId.isEmpty() || IsBusy()) {
        return;
    }
    if (_bootGuardDisconnectCount >= kMaxBootGuardDisconnects) {
        LOG(Warn, "Boot disconnect guard reached max attempts ({}); disarming.",
            kMaxBootGuardDisconnects);
        DisarmBootDisconnectGuard();
        return;
    }

    ++_bootGuardDisconnectCount;
    LOG(Info, "Boot disconnect guard releasing auto-connected device (attempt {}/{}).",
        _bootGuardDisconnectCount, kMaxBootGuardDisconnects);
    RequestDisconnect(true, true);
}

Outcome Controller::Request(bool automatic, bool silentErrors)
{
    if (!automatic) {
        DisarmBootDisconnectGuard();
    }
    if (!automatic && IsBusy()) {
        _manualRequestJoined = true;
        _startupSilentRequest = false;
        _silentAllOutcomes = false;
    }
    // A click while work is already under way always answers with the same outcome, whether that
    // work is the enumeration/driver round trip or the wait for the endpoint transition. The
    // caller decides how loudly to report it.
    if (_pending) {
        const auto inFlightOutcome = _pendingAction == PendingAction::Disconnect
                                         ? Outcome::DisconnectStarted
                                         : Outcome::RequestStarted;
        EmitOutcome(inFlightOutcome, _pendingDeviceName);
        return inFlightOutcome;
    }

    if (_requestRunning) {
        const auto inFlightOutcome = _pendingAction == PendingAction::Disconnect
                                         ? Outcome::DisconnectStarted
                                         : Outcome::RequestStarted;
        EmitOutcome(inFlightOutcome, DeviceNameFor(_requestingDeviceId));
        return inFlightOutcome;
    }

    if (!automatic && !_enabled) {
        EmitOutcome(Outcome::Disabled, {});
        return Outcome::Disabled;
    }

    if (_deviceId.isEmpty()) {
        EmitOutcome(Outcome::NoDevice, {});
        return Outcome::NoDevice;
    }

    _requestRunning = true;
    _externalSleepLockTimer.stop();
    _pendingAction = PendingAction::Connect;
    _automaticRequest = automatic;
    _startupSilentRequest = silentErrors;
    _silentAllOutcomes = false;
    _manualRequestJoined = !automatic;
    _requestingDeviceId = _deviceId;
    _resolvedDuringRequest = false;
    SetConnectionState(ConnectionState::Connecting, DeviceNameFor(_deviceId));

    if (_requestThread.joinable()) {
        _requestThread.join();
    }

    _requestStop = std::stop_source{};

    _requestThread =
        std::thread{[backend = _backend, link = _link, stopToken = _requestStop.get_token(),
                     requestedDeviceId = _deviceId]() {
            const auto deviceOpt = backend->FindDevice(requestedDeviceId, stopToken);

            auto outcome = Outcome::DeviceUnavailable;
            bool actualConnected = false;
            QString deviceName;
            if (deviceOpt.has_value()) {
                deviceName = deviceOpt->name;
                actualConnected = deviceOpt->connected;
                if (deviceOpt->connected) {
                    outcome = Outcome::AlreadyConnected;
                    backend->EnsureDefaultAudioOutput(requestedDeviceId, stopToken);
                }
                else {
                    outcome = backend->RequestReconnect(requestedDeviceId, stopToken)
                                  ? Outcome::RequestStarted
                                  : Outcome::Failed;
                }
            }

            if (stopToken.stop_requested()) {
                return;
            }

            PostToController(link, [requestedDeviceId, deviceName = std::move(deviceName), outcome,
                                    actualConnected](Controller &self) mutable {
                self._requestRunning = false;
                self._requestingDeviceId.clear();

                if (outcome == Outcome::RequestStarted) {
                    if (self._resolvedDuringRequest) {
                        self._resolvedDuringRequest = false;
                        self._pendingAction = PendingAction::None;
                        self.SetConnectionState(ConnectionState::Connected, deviceName);
                        self.TriggerDefaultAudioRoute(requestedDeviceId);
                        self.EmitOutcome(Outcome::Connected, deviceName);
                        return;
                    }

                    self._pending = true;
                    self._pendingDeviceId = requestedDeviceId;
                    self._pendingDeviceName = deviceName;
                    self.SetConnectionState(ConnectionState::Connecting, deviceName);
                    self._resolveTimer.start();
                }
                else {
                    self._pendingAction = PendingAction::None;
                    self.SetConnectionState(
                        actualConnected ? ConnectionState::Connected
                                        : ConnectionState::Disconnected,
                        deviceName);
                }

                self._resolvedDuringRequest = false;
                self.EmitOutcome(outcome, deviceName);
            });
        }};

    return Outcome::RequestStarted;
}

Outcome Controller::RequestDisconnect()
{
    return RequestDisconnect(false, false);
}

Outcome Controller::RequestDisconnect(bool automatic, bool silent)
{
    if (!automatic && IsBusy()) {
        _manualRequestJoined = true;
        _startupSilentRequest = false;
        _silentAllOutcomes = false;
    }

    if (_pending) {
        const auto inFlightOutcome = _pendingAction == PendingAction::Disconnect
                                         ? Outcome::DisconnectStarted
                                         : Outcome::RequestStarted;
        EmitOutcome(inFlightOutcome, _pendingDeviceName);
        return inFlightOutcome;
    }

    if (_requestRunning) {
        const auto inFlightOutcome = _pendingAction == PendingAction::Disconnect
                                         ? Outcome::DisconnectStarted
                                         : Outcome::RequestStarted;
        EmitOutcome(inFlightOutcome, DeviceNameFor(_requestingDeviceId));
        return inFlightOutcome;
    }

    if (!automatic && !_enabled) {
        EmitOutcome(Outcome::Disabled, {});
        return Outcome::Disabled;
    }

    if (_deviceId.isEmpty()) {
        EmitOutcome(Outcome::NoDevice, {});
        return Outcome::NoDevice;
    }

    const auto playbackCheck = (automatic && silent) ? _bootGuardPlaybackCheck
                                                     : std::function<bool()>{};
    if (!playbackCheck) {
        // Notify listeners synchronously so ear detection is suppressed and stale battery caches
        // are cleared before Windows starts tearing down the Bluetooth link.
        emit ManualDisconnectRequested();
    }

    _requestRunning = true;
    _externalSleepLockTimer.stop();
    _pendingAction = PendingAction::Disconnect;
    _automaticRequest = automatic;
    _startupSilentRequest = silent;
    _silentAllOutcomes = silent;
    _manualRequestJoined = !automatic;
    _requestingDeviceId = _deviceId;
    _resolvedDuringRequest = false;
    if (!playbackCheck) {
        SetConnectionState(ConnectionState::Disconnecting, DeviceNameFor(_deviceId));
    }

    if (_requestThread.joinable()) {
        _requestThread.join();
    }

    _requestStop = std::stop_source{};

    _requestThread =
        std::thread{[backend = _backend, link = _link, stopToken = _requestStop.get_token(),
                     requestedDeviceId = _deviceId, playbackCheck]() {
            if (playbackCheck && playbackCheck()) {
                if (stopToken.stop_requested()) {
                    return;
                }
                PostToController(link, [](Controller &self) {
                    self._requestRunning = false;
                    self._requestingDeviceId.clear();
                    self._pendingAction = PendingAction::None;
                    self._automaticRequest = false;
                    self._startupSilentRequest = false;
                    self._silentAllOutcomes = false;
                    self._resolvedDuringRequest = false;
                    LOG(Info,
                        "Boot disconnect guard skipped disconnect because PC audio is playing.");
                    self.DisarmBootDisconnectGuard();
                });
                return;
            }

            if (playbackCheck) {
                PostToController(link, [requestedDeviceId](Controller &self) {
                    emit self.ManualDisconnectRequested();
                    if (self._pendingAction == PendingAction::Disconnect &&
                        NormalizeId(self._requestingDeviceId) == NormalizeId(requestedDeviceId))
                    {
                        self.SetConnectionState(
                            ConnectionState::Disconnecting, self.DeviceNameFor(requestedDeviceId));
                    }
                });
            }

            const auto deviceOpt = backend->FindDevice(requestedDeviceId, stopToken);

            auto outcome = Outcome::DeviceUnavailable;
            bool actualConnected = false;
            QString deviceName;
            if (deviceOpt.has_value()) {
                deviceName = deviceOpt->name;
                actualConnected = deviceOpt->connected;
                if (!deviceOpt->connected) {
                    outcome = Outcome::AlreadyDisconnected;
                }
                else {
                    outcome = backend->RequestDisconnect(requestedDeviceId, stopToken)
                                  ? Outcome::DisconnectStarted
                                  : Outcome::DisconnectFailed;
                }
            }

            if (stopToken.stop_requested()) {
                return;
            }

            PostToController(link, [requestedDeviceId, deviceName = std::move(deviceName), outcome,
                                    actualConnected](Controller &self) mutable {
                self._requestRunning = false;
                self._requestingDeviceId.clear();

                if (outcome == Outcome::DisconnectStarted) {
                    if (self._resolvedDuringRequest) {
                        self._resolvedDuringRequest = false;
                        self._pendingAction = PendingAction::None;
                        self.SetConnectionState(ConnectionState::Disconnected, deviceName);
                        if (self._bootSleepLockEnabled) {
                            self.TriggerBootSleepLock(requestedDeviceId, true, false);
                        }
                        self.EmitOutcome(Outcome::Disconnected, deviceName);
                        return;
                    }

                    self._pending = true;
                    self._pendingDeviceId = requestedDeviceId;
                    self._pendingDeviceName = deviceName;
                    self.SetConnectionState(ConnectionState::Disconnecting, deviceName);
                    self._resolveTimer.start();
                }
                else {
                    self._pendingAction = PendingAction::None;
                    self.SetConnectionState(
                        actualConnected ? ConnectionState::Connected
                                        : ConnectionState::Disconnected,
                        deviceName);
                }

                self._resolvedDuringRequest = false;
                self.EmitOutcome(outcome, deviceName);
            });
        }};

    return Outcome::DisconnectStarted;
}

Outcome Controller::OnEndpointStateChanged(const QString &id, bool connected)
{
    if (_requestRunning && NormalizeId(id) == NormalizeId(_requestingDeviceId)) {
        const bool matchesTarget =
            (_pendingAction == PendingAction::Connect && connected) ||
            (_pendingAction == PendingAction::Disconnect && !connected);
        if (matchesTarget) {
            _resolvedDuringRequest = true;
        }
        return _pendingAction == PendingAction::Disconnect ? Outcome::DisconnectStarted
                                                           : Outcome::RequestStarted;
    }

    if (!_pending) {
        if (!_deviceId.isEmpty() && NormalizeId(id) == NormalizeId(_deviceId)) {
            const bool becameConnected =
                connected && _connectionState != ConnectionState::Connected;
            const bool becameDisconnected =
                !connected && _connectionState == ConnectionState::Connected;
            SetConnectionState(
                connected ? ConnectionState::Connected : ConnectionState::Disconnected,
                DeviceNameFor(_deviceId));
            if (connected && _bootGuardActive) {
                _externalSleepLockTimer.stop();
                TriggerBootGuardDisconnect();
            }
            else if (connected) {
                _externalSleepLockTimer.stop();
                if (becameConnected) {
                    TriggerDefaultAudioRoute(_deviceId);
                }
            }
            else if (_bootSleepLockEnabled && becameDisconnected) {
                _externalSleepLockTimer.start(_externalSleepLockDelay);
            }
        }
        return connected ? Outcome::Connected : Outcome::Disconnected;
    }

    if (NormalizeId(id) != NormalizeId(_pendingDeviceId)) {
        return _pendingAction == PendingAction::Disconnect ? Outcome::DisconnectStarted
                                                           : Outcome::RequestStarted;
    }

    if (_pendingAction == PendingAction::Connect && connected) {
        return Complete(Outcome::Connected);
    }

    if (_pendingAction == PendingAction::Disconnect && !connected) {
        return Complete(Outcome::Disconnected);
    }

    return _pendingAction == PendingAction::Disconnect ? Outcome::DisconnectStarted
                                                       : Outcome::RequestStarted;
}

Outcome Controller::ResolveTimedOut()
{
    if (!_pending) {
        return Outcome::TimedOut;
    }

    const bool wasDisconnect = (_pendingAction == PendingAction::Disconnect);
    const auto outcome =
        Complete(wasDisconnect ? Outcome::DisconnectTimedOut : Outcome::TimedOut);

    // Re-query the actual endpoint state so a timed-out transition falls back to reality.
    SyncDeviceState();
    return outcome;
}

Outcome Controller::Complete(Outcome outcome)
{
    _resolveTimer.stop();
    _pending = false;
    _pendingAction = PendingAction::None;

    const auto completedDeviceId = _pendingDeviceId;
    const auto deviceName = _pendingDeviceName;
    _pendingDeviceId.clear();
    _pendingDeviceName.clear();

    if (outcome == Outcome::Connected) {
        SetConnectionState(ConnectionState::Connected, deviceName);
        TriggerDefaultAudioRoute(completedDeviceId);
    }
    else if (outcome == Outcome::Disconnected) {
        SetConnectionState(ConnectionState::Disconnected, deviceName);
        if (_bootSleepLockEnabled) {
            TriggerBootSleepLock(completedDeviceId, true, false);
        }
    }

    EmitOutcome(outcome, deviceName);

    return outcome;
}

void Controller::EmitOutcome(Outcome outcome, const QString &deviceName)
{
    // An automatic check of an already connected device must not open the battery window.
    // Startup auto-connect only notifies when a connection actually succeeds.
    // Boot disconnect guard suppresses all notifications.
    const bool silent =
        (_silentAllOutcomes && !_manualRequestJoined) ||
        (_automaticRequest && !_manualRequestJoined && outcome == Outcome::AlreadyConnected) ||
        (_startupSilentRequest && !_manualRequestJoined && outcome != Outcome::Connected);
    if (_automaticRequest && (outcome == Outcome::Failed || outcome == Outcome::TimedOut ||
                              outcome == Outcome::DeviceUnavailable))
    {
        _nextAutoRetry = std::chrono::steady_clock::now() + _autoRetryCooldown;
    }
    if (outcome != Outcome::RequestStarted && outcome != Outcome::DisconnectStarted) {
        _automaticRequest = false;
        _startupSilentRequest = false;
        _silentAllOutcomes = false;
    }
    if (silent) {
        return;
    }
    emit OutcomeChanged(outcome, deviceName);
}

} // namespace Core::QuickConnect
