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

#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <thread>
#include <vector>

#include <QObject>
#include <QMetaType>
#include <QString>
#include <QTimer>

namespace Core::QuickConnect {

class Controller;

enum class ConnectionState : uint32_t { Disconnected, Connecting, Connected, Disconnecting };

enum class Outcome : uint32_t {
    Disabled,
    NoDevice,          // nothing is configured yet
    DeviceUnavailable, // configured, but it is not reporting an audio endpoint right now
    AlreadyConnected,
    RequestStarted,
    Failed,
    Connected,
    TimedOut,
    AlreadyDisconnected,
    DisconnectStarted,
    Disconnected,
    DisconnectFailed,
    DisconnectTimedOut
};

enum class HfpToggleResult : uint32_t {
    Success,
    NoDevice,
    AccessDenied,
    Unsupported,
    Failed
};

struct Device {
    QString id;
    QString name;
    bool connected{};
};

class Backend
{
public:
    virtual ~Backend() = default;

    virtual void SetController(Controller *controller);
    virtual std::vector<Device> ListDevices(std::stop_token stopToken) = 0;
    // Fast single-device lookup used on the click/sync path. Defaults to filtering ListDevices().
    virtual std::optional<Device> FindDevice(const QString &id, std::stop_token stopToken);
    virtual bool RequestReconnect(const QString &id, std::stop_token stopToken) = 0;
    virtual bool RequestDisconnect(const QString &id, std::stop_token stopToken) = 0;
    virtual bool EnsureDefaultAudioOutput(const QString &id, std::stop_token stopToken)
    {
        Q_UNUSED(id)
        Q_UNUSED(stopToken)
        return true;
    }
    virtual HfpToggleResult
    SetHandsFreeServiceEnabled(const QString &id, bool enabled, std::stop_token stopToken)
    {
        Q_UNUSED(id)
        Q_UNUSED(enabled)
        Q_UNUSED(stopToken)
        return HfpToggleResult::Unsupported;
    }

    // Disables or re-enables the device's Windows Bluetooth audio PnP child nodes
    // (A2DP 0000110B and HFP 0000111E) to prevent boot/lock-screen hijacking.
    virtual bool SetBootSleepLock(
        const QString &id, bool sleeping, bool keepHfpDisabled, std::stop_token stopToken)
    {
        Q_UNUSED(id)
        Q_UNUSED(sleeping)
        Q_UNUSED(keepHfpDisabled)
        Q_UNUSED(stopToken)
        return true;
    }

    // Returns true when the underlying Classic Bluetooth ACL link is still connected.
    virtual bool IsBluetoothLinkConnected(const QString &id, std::stop_token stopToken)
    {
        Q_UNUSED(id)
        Q_UNUSED(stopToken)
        return false;
    }

    // Resolves the Classic Bluetooth MAC address for the given device container ID.
    virtual std::optional<uint64_t>
    ResolveBluetoothAddress(const QString &id, std::stop_token stopToken)
    {
        Q_UNUSED(id)
        Q_UNUSED(stopToken)
        return std::nullopt;
    }

    // Arms background observation for the configured device so external Windows Settings
    // connect/disconnect changes stay synced without initiating a KS request.
    virtual void ObserveDevice(const QString &id, std::stop_token stopToken)
    {
        Q_UNUSED(id)
        Q_UNUSED(stopToken)
    }

    // Called when the Controller no longer tracks a device (for example, when cleared or torn
    // down). A backend that arms system notifications must disarm them here.
    virtual void StopObserving() {}
};

class NullBackend final : public Backend
{
public:
    std::vector<Device> ListDevices(std::stop_token) override
    {
        return {};
    }
    bool RequestReconnect(const QString &, std::stop_token) override
    {
        return false;
    }
    bool RequestDisconnect(const QString &, std::stop_token) override
    {
        return false;
    }
};

class Controller final : public QObject
{
    Q_OBJECT

public:
    // How long to wait for the endpoint to transition after Windows accepted the KS request.
    // AirPods waking from sleep or handing off on Intel SST systems can take 23-33+ seconds.
    static constexpr std::chrono::milliseconds kDefaultResolveTimeout{45'000};
    static constexpr std::chrono::milliseconds kAutoRetryCooldown{30'000};

    // The backend is shared rather than borrowed because a reconnect request can still be inside a
    // blocking driver call when the Controller goes away; that worker is detached and keeps the
    // backend alive for as long as it needs it.
    //
    // `resolveTimeout` is a parameter so tests can drive the real timer instead of calling the
    // timeout slot by hand.
    explicit Controller(
        std::shared_ptr<Backend> backend,
        std::chrono::milliseconds resolveTimeout = kDefaultResolveTimeout,
        std::chrono::milliseconds autoRetryCooldown = kAutoRetryCooldown);
    ~Controller() override;

    void SetEnabled(bool enabled);
    bool IsEnabled() const;
    bool IsBusy() const;
    ConnectionState CurrentConnectionState() const;
    QString CurrentDeviceName() const;
    void SetAudioAutoConnectEnabled(bool enabled);
    void SetBootSleepLockEnabled(bool enabled);
    void SetExternalSleepLockDelay(std::chrono::milliseconds delay);
    void SetKeepHfpDisabled(bool disabled);
    void SyncBootSleepLock();
    void OnPlaybackStateChanged(bool playing);
    void SetDeviceId(QString id);
    std::vector<Device> Devices();
    void RefreshDevices();
    void SyncDeviceState();
    Outcome Toggle();
    Outcome Request();
    Outcome RequestStartup();
    Outcome RequestDisconnect();
    void ArmBootDisconnectGuard(
        std::chrono::milliseconds window = std::chrono::milliseconds{30'000},
        std::function<bool()> isPlaybackActive = {});
    void DisarmBootDisconnectGuard();
    bool DisconnectForShutdown(
        std::chrono::milliseconds maxWait = std::chrono::milliseconds{6500});
    void ApplyFastStereoMode(bool enableFastStereo);
    Outcome OnEndpointStateChanged(const QString &id, bool connected);
    Outcome ResolveTimedOut();

signals:
    void DevicesChanged();
    void OutcomeChanged(Core::QuickConnect::Outcome outcome, QString deviceName);
    void ConnectionStateChanged(Core::QuickConnect::ConnectionState state, QString deviceName);
    void ManualDisconnectRequested();
    void FastStereoModeApplied(
        bool enabledFastStereo, Core::QuickConnect::HfpToggleResult result);

private:
    enum class PendingAction : uint8_t { None, Connect, Disconnect };

    // Lets a worker post back without ever dereferencing a Controller that has started tearing
    // down. `~Controller` clears the pointer under the mutex before anything else happens, so a
    // worker either posts to a live Controller or finds nothing and gives up.
    struct Link {
        std::mutex mutex;
        Controller *controller{};
    };

    std::shared_ptr<Backend> _backend;
    std::shared_ptr<Link> _link{std::make_shared<Link>()};
    bool _enabled{};
    bool _audioAutoConnectEnabled{};
    bool _playbackActive{};
    bool _automaticRequest{};
    bool _startupSilentRequest{};
    bool _silentAllOutcomes{};
    bool _manualRequestJoined{};
    bool _bootGuardActive{};
    bool _bootSleepLockEnabled{};
    bool _keepHfpDisabled{};
    int _bootGuardDisconnectCount{};
    static constexpr int kMaxBootGuardDisconnects{2};
    std::function<bool()> _bootGuardPlaybackCheck;
    std::chrono::milliseconds _autoRetryCooldown;
    std::chrono::milliseconds _externalSleepLockDelay{5000};
    std::chrono::steady_clock::time_point _nextAutoRetry{};
    bool _pending{};
    PendingAction _pendingAction{PendingAction::None};
    ConnectionState _connectionState{ConnectionState::Disconnected};
    QString _deviceId;
    QString _activeDeviceName;
    QString _pendingDeviceId;
    QString _pendingDeviceName;
    QString _requestingDeviceId;
    bool _resolvedDuringRequest{};
    bool _syncAfterRefresh{};
    std::vector<Device> _devices;
    std::atomic<bool> _deviceRefreshRunning{};
    std::atomic<bool> _requestRunning{};
    std::jthread _deviceRefreshThread;
    std::jthread _audioRouteThread;
    std::jthread _hfpToggleThread;
    std::jthread _sleepLockThread;
    std::stop_source _requestStop;
    std::thread _requestThread;
    QTimer _resolveTimer;
    QTimer _bootGuardTimer;
    QTimer _externalSleepLockTimer;

    static void
    PostToController(const std::shared_ptr<Link> &link, std::function<void(Controller &)> work);

    QString DeviceNameFor(const QString &id) const;
    void SetConnectionState(ConnectionState state, const QString &deviceName = {});
    void StartRefresh(bool syncState);
    void TriggerDefaultAudioRoute(const QString &deviceId);
    void TriggerBootSleepLock(
        const QString &deviceId, bool sleeping, bool verifyLinkDisconnected = false);
    void TriggerBootGuardDisconnect();
    Outcome Request(bool automatic, bool silentErrors = false);
    Outcome RequestDisconnect(bool automatic, bool silent);
    Outcome Complete(Outcome outcome);
    void EmitOutcome(Outcome outcome, const QString &deviceName);
};

} // namespace Core::QuickConnect

Q_DECLARE_METATYPE(Core::QuickConnect::ConnectionState)
Q_DECLARE_METATYPE(Core::QuickConnect::Outcome)
Q_DECLARE_METATYPE(Core::QuickConnect::HfpToggleResult)
