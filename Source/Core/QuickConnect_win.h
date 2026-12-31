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

#if !defined APD_OS_WIN
    #error "This file shouldn't be compiled."
#endif

#include "QuickConnect.h"
#include "OS/Windows.h"

#include <atomic>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <thread>

#include <mmdeviceapi.h>

namespace Core::QuickConnect {

class WindowsBackend final : public Backend, public IMMNotificationClient
{
public:
    WindowsBackend();
    ~WindowsBackend() override;

    void SetController(Controller *controller) override;
    std::vector<Device> ListDevices(std::stop_token stopToken) override;
    std::optional<Device> FindDevice(const QString &id, std::stop_token stopToken) override;
    bool RequestReconnect(const QString &id, std::stop_token stopToken) override;
    bool RequestDisconnect(const QString &id, std::stop_token stopToken) override;
    bool EnsureDefaultAudioOutput(const QString &id, std::stop_token stopToken) override;
    HfpToggleResult
    SetHandsFreeServiceEnabled(const QString &id, bool enabled, std::stop_token stopToken) override;
    bool SetBootSleepLock(
        const QString &id, bool sleeping, bool keepHfpDisabled, std::stop_token stopToken) override;
    bool IsBluetoothLinkConnected(const QString &id, std::stop_token stopToken) override;
    std::optional<uint64_t>
    ResolveBluetoothAddress(const QString &id, std::stop_token stopToken) override;
    void ObserveDevice(const QString &id, std::stop_token stopToken) override;
    void StopObserving() override;

    ULONG STDMETHODCALLTYPE AddRef() override;
    ULONG STDMETHODCALLTYPE Release() override;
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **object) override;

    HRESULT STDMETHODCALLTYPE OnDeviceStateChanged(LPCWSTR deviceId, DWORD newState) override;
    HRESULT STDMETHODCALLTYPE OnDeviceAdded(LPCWSTR deviceId) override;
    HRESULT STDMETHODCALLTYPE OnDeviceRemoved(LPCWSTR deviceId) override;
    HRESULT STDMETHODCALLTYPE
    OnDefaultDeviceChanged(EDataFlow flow, ERole role, LPCWSTR defaultDeviceId) override;
    HRESULT STDMETHODCALLTYPE
    OnPropertyValueChanged(LPCWSTR deviceId, const PROPERTYKEY key) override;

private:
    // What `OnDeviceStateChanged` needs in order to decide, without touching COM.
    //
    // The MMDevice API forbids a notification callback from blocking, from releasing the final
    // reference on an MMDevice object, and from calling back into the API. Resolving an endpoint's
    // container id inside the callback would do all three, so `ObserveDevice`/connect/disconnect
    // resolve the endpoint ids up front and the callback only updates this snapshot.
    struct CachedEndpoint {
        QString id;
        DWORD state{};
        EDataFlow flow{eRender};
    };

    struct Observation {
        QString containerId;                  // canonical `{GUID}`, handed to the Controller
        QString deviceName;
        QString preferredRenderEndpointId;
        std::set<QString> stereoRenderEndpointIds;
        std::optional<uint64_t> bluetoothAddress;
        std::vector<CachedEndpoint> endpoints;
        std::set<QString> endpointIds;        // exact IMMDevice ids belonging to that container
        mutable std::mutex stateMutex;
        std::map<QString, bool> activeStates; // endpointId -> DEVICE_STATE_ACTIVE
    };

    OS::Windows::Com::UniquePtr<IMMDeviceEnumerator> _deviceEnumerator;
    std::atomic<std::shared_ptr<Observation>> _observation;
    Controller *_controller{};
    std::atomic<ULONG> _refCount{1};
    std::mutex _controllerMutex;
    std::mutex _nameMutex;
    std::map<QString, QString> _knownNames;
    std::mutex _verifyMutex;
    std::jthread _verifyThread;
    std::atomic<bool> _keepHfpDisabled{};
    bool _comInitialized{};

    void RegisterNotifications();
    void UnregisterNotifications();
    std::shared_ptr<Observation>
    BuildContainerObservation(const QString &id, std::stop_token stopToken, bool resolveTopology);
    void StartStateVerification(const QString &containerId, bool targetConnected);
    void StopStateVerification();
    void QueueEndpointState(const QString &containerId, bool connected);
};

} // namespace Core::QuickConnect
