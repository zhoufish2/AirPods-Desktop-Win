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

#include "QuickConnect_win.h"

#include <Functiondiscoverykeys_devpkey.h>
#include <audioclient.h>
#include <cfgmgr32.h>
#include <devicetopology.h>
#include <ks.h>
#include <ksmedia.h>
#include <propvarutil.h>
#include <setupapi.h>
#include <winrt/Windows.Devices.Bluetooth.h>
#include <winrt/Windows.Devices.Enumeration.h>
#include <winrt/Windows.Foundation.Collections.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <future>
#include <map>
#include <set>
#include <thread>
#include <vector>

#include <QMetaObject>

#include "../Logger.h"

namespace Core::QuickConnect {
namespace {

constexpr auto kPropertyAepContainerId = L"System.Devices.Aep.ContainerId";

// Define DEVPKEY_Device_ContainerId locally to avoid INITGUID linkage issues.
constexpr DEVPROPKEY kDevPkeyContainerId{
    {0x8c7ed206, 0x3f8a, 0x4827, {0xb3, 0xab, 0xae, 0x9e, 0x1f, 0xae, 0xfc, 0x6c}}, 2};

constexpr auto kA2dpInstancePrefix =
    L"BTHENUM\\{0000110B-0000-1000-8000-00805F9B34FB}";
constexpr auto kHfpInstancePrefix =
    L"BTHENUM\\{0000111E-0000-1000-8000-00805F9B34FB}";
constexpr auto kAvrcpTargetPrefix =
    L"BTHENUM\\{0000110C-0000-1000-8000-00805F9B34FB}";
constexpr auto kAvrcpControllerPrefix =
    L"BTHENUM\\{0000110E-0000-1000-8000-00805F9B34FB}";
constexpr auto kBthServicePrefix = L"BTHENUM\\{";
constexpr auto kBthDevPrefix = L"BTHENUM\\DEV_";

#ifndef KSPROPERTY_ONESHOT_RECONNECT
    #define KSPROPERTY_ONESHOT_RECONNECT 0
#endif
#ifndef KSPROPERTY_ONESHOT_DISCONNECT
    #define KSPROPERTY_ONESHOT_DISCONNECT 1
#endif

struct PolicyDeviceShareMode {
    DWORD mode;
    DWORD unknown;
};

// Undocumented CoreAudio COM interface for setting default audio endpoints; vtable slot 13 is
// SetDefaultEndpoint(PCWSTR, ERole).
MIDL_INTERFACE("F8679F50-850A-41CF-9C72-430F290290C8")
IPolicyConfig : public IUnknown {
    virtual HRESULT STDMETHODCALLTYPE GetMixFormat(PCWSTR, WAVEFORMATEX **) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetDeviceFormat(PCWSTR, INT, WAVEFORMATEX **) = 0;
    virtual HRESULT STDMETHODCALLTYPE ResetDeviceFormat(PCWSTR) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetDeviceFormat(PCWSTR, WAVEFORMATEX *, WAVEFORMATEX *) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetProcessingPeriod(PCWSTR, INT, PINT64, PINT64) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetProcessingPeriod(PCWSTR, PINT64) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetShareMode(PCWSTR, PolicyDeviceShareMode *) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetShareMode(PCWSTR, PolicyDeviceShareMode *) = 0;
    virtual HRESULT STDMETHODCALLTYPE
    GetPropertyValue(PCWSTR, const PROPERTYKEY &, PROPVARIANT *) = 0;
    virtual HRESULT STDMETHODCALLTYPE
    SetPropertyValue(PCWSTR, const PROPERTYKEY &, PROPVARIANT *) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetDefaultEndpoint(PCWSTR, ERole) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetEndpointVisibility(PCWSTR, INT) = 0;
};

class DECLSPEC_UUID("870AF99C-171D-4F9E-AF0D-E63DF40C2BC9") PolicyConfigClient;

struct BtDeviceSearchParams {
    DWORD dwSize;
    BOOL fReturnAuthenticated;
    BOOL fReturnRemembered;
    BOOL fReturnUnknown;
    BOOL fReturnConnected;
    BOOL fIssueInquiry;
    UCHAR cTimeoutMultiplier;
    BYTE padding[7];
    HANDLE hRadio;
};
static_assert(sizeof(BtDeviceSearchParams) == 40);

struct BtDeviceInfo {
    DWORD dwSize;
    DWORD padding0;
    UINT64 Address;
    ULONG ulClassofDevice;
    BOOL fConnected;
    BOOL fRemembered;
    BOOL fAuthenticated;
    SYSTEMTIME stLastSeen;
    SYSTEMTIME stLastUsed;
    WCHAR szName[248];
};
static_assert(sizeof(BtDeviceInfo) == 560);

struct EndpointInfo {
    QString id;
    QString containerId;
    QString friendlyName;
    DWORD state{};
    EDataFlow flow{eRender};
};

class ScopedComApartment final
{
public:
    ScopedComApartment()
    {
        const HRESULT result = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        _uninitialize = SUCCEEDED(result);
        if (FAILED(result) && result != RPC_E_CHANGED_MODE) {
            LOG(Warn, "CoInitializeEx failed. HRESULT: {:#x}", result);
        }
    }

    ~ScopedComApartment()
    {
        if (_uninitialize) {
            CoUninitialize();
        }
    }

private:
    bool _uninitialize{};
};

QString GuidToString(const GUID &guid)
{
    wchar_t buffer[39]{};
    if (StringFromGUID2(guid, buffer, 39) == 0) {
        return {};
    }
    return QString::fromWCharArray(buffer);
}

GUID ToGuid(const winrt::guid &guid)
{
    return {
        guid.Data1,
        guid.Data2,
        guid.Data3,
        {
            guid.Data4[0],
            guid.Data4[1],
            guid.Data4[2],
            guid.Data4[3],
            guid.Data4[4],
            guid.Data4[5],
            guid.Data4[6],
            guid.Data4[7],
        },
    };
}

QString NormalizeContainerId(QString id)
{
    id = id.trimmed();
    if (id.startsWith('{') && id.endsWith('}')) {
        id = id.mid(1, id.size() - 2);
    }
    return id.toLower();
}

QString CanonicalContainerId(const QString &id)
{
    const auto normalized = NormalizeContainerId(id);
    if (normalized.isEmpty()) {
        return {};
    }
    return "{" + normalized.toUpper() + "}";
}

// Container ids and MMDevice endpoint ids are stable identifiers for the user's hardware, the same
// class of data the settings layer redacts for `device_address`. Log just enough of one to
// correlate lines within a single session.
QString MaskDeviceId(const QString &id)
{
    const auto trimmed = id.trimmed();
    if (trimmed.isEmpty()) {
        return "<empty>";
    }
    return "***" + trimmed.right(4);
}

QString ContainerIdFromInspectable(const winrt::Windows::Foundation::IInspectable &inspectable)
{
    if (!inspectable) {
        return {};
    }

    try {
        return QString::fromWCharArray(winrt::unbox_value<winrt::hstring>(inspectable).c_str());
    }
    catch (const winrt::hresult_error &) {
    }

    try {
        return GuidToString(ToGuid(winrt::unbox_value<winrt::guid>(inspectable)));
    }
    catch (const winrt::hresult_error &) {
    }

    return {};
}

QString ContainerIdFromProperty(const PROPVARIANT &value)
{
    if (value.vt == VT_CLSID && value.puuid != nullptr) {
        return GuidToString(*value.puuid);
    }
    if (value.vt == VT_LPWSTR && value.pwszVal != nullptr) {
        return QString::fromWCharArray(value.pwszVal);
    }
    if (value.vt == VT_BSTR && value.bstrVal != nullptr) {
        return QString::fromWCharArray(value.bstrVal);
    }
    return {};
}

OS::Windows::Com::UniquePtr<IMMDeviceEnumerator> CreateDeviceEnumerator()
{
    OS::Windows::Com::UniquePtr<IMMDeviceEnumerator> enumerator;
    const HRESULT result = CoCreateInstance(
        __uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, enumerator.GetIID(),
        reinterpret_cast<void **>(enumerator.ReleaseAndAddressOf()));
    if (FAILED(result)) {
        LOG(Warn, "Create MMDeviceEnumerator failed. HRESULT: {:#x}", result);
        return {};
    }
    return enumerator;
}

QString GetEndpointStringProperty(IPropertyStore &propertyStore, const PROPERTYKEY &key)
{
    PROPVARIANT value;
    PropVariantInit(&value);
    const HRESULT result = propertyStore.GetValue(key, &value);
    QString text;
    if (SUCCEEDED(result) && value.vt == VT_LPWSTR && value.pwszVal != nullptr) {
        text = QString::fromWCharArray(value.pwszVal).trimmed();
    }
    PropVariantClear(&value);
    return text;
}

QString GetEndpointDeviceName(IMMDevice &endpoint)
{
    OS::Windows::Com::UniquePtr<IPropertyStore> propertyStore;
    const HRESULT result =
        endpoint.OpenPropertyStore(STGM_READ, propertyStore.ReleaseAndAddressOf());
    if (FAILED(result) || !propertyStore) {
        return {};
    }

    auto name =
        GetEndpointStringProperty(*propertyStore.operator->(), PKEY_DeviceInterface_FriendlyName);
    if (name.isEmpty()) {
        name = GetEndpointStringProperty(*propertyStore.operator->(), PKEY_Device_FriendlyName);
    }
    return name;
}

QString GetEndpointFriendlyName(IPropertyStore &propertyStore)
{
    return GetEndpointStringProperty(propertyStore, PKEY_Device_FriendlyName);
}

std::optional<QString> GetEndpointContainerId(IMMDevice &endpoint, QString *outFriendlyName = nullptr)
{
    OS::Windows::Com::UniquePtr<IPropertyStore> propertyStore;
    HRESULT result = endpoint.OpenPropertyStore(STGM_READ, propertyStore.ReleaseAndAddressOf());
    if (FAILED(result)) {
        LOG(Warn, "Open endpoint property store failed. HRESULT: {:#x}", result);
        return std::nullopt;
    }

    if (outFriendlyName != nullptr) {
        *outFriendlyName = GetEndpointFriendlyName(*propertyStore.operator->());
    }

    PROPVARIANT containerValue;
    PropVariantInit(&containerValue);
    result = propertyStore->GetValue(PKEY_Device_ContainerId, &containerValue);
    if (FAILED(result)) {
        LOG(Warn, "Read endpoint container id failed. HRESULT: {:#x}", result);
        PropVariantClear(&containerValue);
        return std::nullopt;
    }

    const auto containerId = CanonicalContainerId(ContainerIdFromProperty(containerValue));
    PropVariantClear(&containerValue);
    if (containerId.isEmpty()) {
        return std::nullopt;
    }
    return containerId;
}

std::vector<EndpointInfo> EnumerateAudioEndpoints(std::stop_token stopToken)
{
    ScopedComApartment apartment;

    std::vector<EndpointInfo> endpoints;
    if (stopToken.stop_requested()) {
        return endpoints;
    }

    auto enumerator = CreateDeviceEnumerator();
    if (!enumerator) {
        return endpoints;
    }

    OS::Windows::Com::UniquePtr<IMMDeviceCollection> collection;
    HRESULT result = enumerator->EnumAudioEndpoints(
        eAll, DEVICE_STATEMASK_ALL, collection.ReleaseAndAddressOf());
    if (FAILED(result)) {
        LOG(Warn, "EnumAudioEndpoints failed. HRESULT: {:#x}", result);
        return endpoints;
    }

    UINT count{};
    result = collection->GetCount(&count);
    if (FAILED(result)) {
        LOG(Warn, "IMMDeviceCollection::GetCount failed. HRESULT: {:#x}", result);
        return endpoints;
    }

    endpoints.reserve(count);
    for (UINT i = 0; i < count; ++i) {
        if (stopToken.stop_requested()) {
            break;
        }

        OS::Windows::Com::UniquePtr<IMMDevice> endpoint;
        result = collection->Item(i, endpoint.ReleaseAndAddressOf());
        if (FAILED(result)) {
            LOG(Warn, "IMMDeviceCollection::Item failed. HRESULT: {:#x}", result);
            continue;
        }

        LPWSTR rawEndpointId{};
        result = endpoint->GetId(&rawEndpointId);
        if (FAILED(result)) {
            LOG(Warn, "IMMDevice::GetId failed. HRESULT: {:#x}", result);
            continue;
        }
        const QString endpointId = QString::fromWCharArray(rawEndpointId);
        CoTaskMemFree(rawEndpointId);

        QString friendlyName;
        auto containerId = GetEndpointContainerId(*endpoint.operator->(), &friendlyName);
        if (!containerId.has_value()) {
            continue;
        }

        DWORD state{};
        result = endpoint->GetState(&state);
        if (FAILED(result)) {
            LOG(Warn, "IMMDevice::GetState failed. HRESULT: {:#x}", result);
            continue;
        }

        EDataFlow flow = eRender;
        OS::Windows::Com::UniquePtr<IMMEndpoint> mmEndpoint;
        if (SUCCEEDED(endpoint->QueryInterface(
                mmEndpoint.GetIID(), reinterpret_cast<void **>(mmEndpoint.ReleaseAndAddressOf()))) &&
            mmEndpoint)
        {
            mmEndpoint->GetDataFlow(&flow);
        }

        endpoints.push_back({endpointId, containerId.value(), friendlyName, state, flow});
    }

    return endpoints;
}

std::map<QString, Device> EnumeratePairedBluetoothDevices(std::stop_token stopToken)
{
    OS::Windows::Winrt::Initialize();

    namespace WinrtBluetooth = winrt::Windows::Devices::Bluetooth;
    namespace WinrtDevices = winrt::Windows::Devices::Enumeration;

    std::map<QString, Device> devices;

    try {
        auto properties = winrt::single_threaded_vector<winrt::hstring>();
        properties.Append(kPropertyAepContainerId);

        const auto operation = WinrtDevices::DeviceInformation::FindAllAsync(
            WinrtBluetooth::BluetoothDevice::GetDeviceSelectorFromPairingState(true), properties);
        std::stop_callback cancelOperation{stopToken, [operation]() mutable noexcept {
                                               try {
                                                   operation.Cancel();
                                               }
                                               catch (...) {
                                               }
                                           }};
        const auto collection = operation.get();

        for (uint32_t i = 0; i < collection.Size(); ++i) {
            if (stopToken.stop_requested()) {
                break;
            }

            const auto info = collection.GetAt(i);
            const auto rawContainerId =
                ContainerIdFromInspectable(info.Properties().TryLookup(kPropertyAepContainerId));
            const auto containerId = CanonicalContainerId(rawContainerId);
            const auto containerKey = NormalizeContainerId(containerId);
            if (containerKey.isEmpty()) {
                continue;
            }

            auto name = QString::fromWCharArray(info.Name().c_str());
            if (name.isEmpty()) {
                name = containerId;
            }

            devices.try_emplace(containerKey, Device{containerId, name, false});
        }
    }
    catch (const OS::Windows::Winrt::Exception &ex) {
        if (!stopToken.stop_requested()) {
            LOG(Warn, "Bluetooth paired device enumeration failed. {}", Helper::ToString(ex));
        }
    }

    return devices;
}

HRESULT ResolveBtAudioFilter(
    IMMDeviceEnumerator &enumerator, const QString &endpointId, std::stop_token stopToken,
    QString &outFilterId, OS::Windows::Com::UniquePtr<IKsControl> &outKsControl)
{
    if (stopToken.stop_requested()) {
        return HRESULT_FROM_WIN32(ERROR_CANCELLED);
    }

    OS::Windows::Com::UniquePtr<IMMDevice> endpoint;
    const auto endpointIdW = endpointId.toStdWString();
    HRESULT result = enumerator.GetDevice(endpointIdW.c_str(), endpoint.ReleaseAndAddressOf());
    if (FAILED(result)) {
        LOG(Warn, "Get endpoint failed. Endpoint: {}, HRESULT: {:#x}", MaskDeviceId(endpointId),
            result);
        return result;
    }

    OS::Windows::Com::UniquePtr<IDeviceTopology> topology;
    result = endpoint->Activate(
        topology.GetIID(), CLSCTX_ALL, nullptr,
        reinterpret_cast<void **>(topology.ReleaseAndAddressOf()));
    if (FAILED(result)) {
        LOG(Warn, "Activate IDeviceTopology failed. Endpoint: {}, HRESULT: {:#x}",
            MaskDeviceId(endpointId), result);
        return result;
    }

    UINT connectorCount{};
    result = topology->GetConnectorCount(&connectorCount);
    if (FAILED(result)) {
        LOG(Warn, "IDeviceTopology::GetConnectorCount failed. Endpoint: {}, HRESULT: {:#x}",
            MaskDeviceId(endpointId), result);
        return result;
    }

    HRESULT lastError = E_NOINTERFACE;
    for (UINT i = 0; i < connectorCount; ++i) {
        if (stopToken.stop_requested()) {
            return HRESULT_FROM_WIN32(ERROR_CANCELLED);
        }

        OS::Windows::Com::UniquePtr<IConnector> connector;
        result = topology->GetConnector(i, connector.ReleaseAndAddressOf());
        if (FAILED(result)) {
            lastError = result;
            continue;
        }

        OS::Windows::Com::UniquePtr<IConnector> connectedConnector;
        result = connector->GetConnectedTo(connectedConnector.ReleaseAndAddressOf());
        if (FAILED(result) || !connectedConnector) {
            lastError = FAILED(result) ? result : E_FAIL;
            continue;
        }

        OS::Windows::Com::UniquePtr<IPart> part;
        result = connectedConnector->QueryInterface(
            part.GetIID(), reinterpret_cast<void **>(part.ReleaseAndAddressOf()));
        if (FAILED(result)) {
            lastError = result;
            continue;
        }

        OS::Windows::Com::UniquePtr<IDeviceTopology> connectedTopology;
        result = part->GetTopologyObject(connectedTopology.ReleaseAndAddressOf());
        if (FAILED(result)) {
            lastError = result;
            continue;
        }

        LPWSTR rawConnectedDeviceId{};
        result = connectedTopology->GetDeviceId(&rawConnectedDeviceId);
        if (FAILED(result)) {
            lastError = result;
            continue;
        }
        const QString filterId = QString::fromWCharArray(rawConnectedDeviceId);
        OS::Windows::Com::UniquePtr<IMMDevice> connectedDevice;
        result = enumerator.GetDevice(rawConnectedDeviceId, connectedDevice.ReleaseAndAddressOf());
        CoTaskMemFree(rawConnectedDeviceId);
        if (FAILED(result)) {
            lastError = result;
            continue;
        }

        OS::Windows::Com::UniquePtr<IKsControl> ksControl;
        result = connectedDevice->Activate(
            ksControl.GetIID(), CLSCTX_ALL, nullptr,
            reinterpret_cast<void **>(ksControl.ReleaseAndAddressOf()));
        if (SUCCEEDED(result) && ksControl) {
            outFilterId = filterId;
            outKsControl = std::move(ksControl);
            return S_OK;
        }
        lastError = result;
    }

    LOG(Warn, "No KS control interface found for endpoint: {}, HRESULT: {:#x}",
        MaskDeviceId(endpointId), lastError);
    return lastError;
}

bool SupportsBtAudioProperty(IKsControl &ksControl, ULONG propertyId, const QString &endpointId)
{
    KSPROPERTY property{
        KSPROPSETID_BtAudio,
        propertyId,
        KSPROPERTY_TYPE_BASICSUPPORT,
    };
    DWORD supportFlags{};
    ULONG returned{};
    const HRESULT result = ksControl.KsProperty(
        reinterpret_cast<PKSPROPERTY>(&property), sizeof(property), &supportFlags,
        sizeof(supportFlags), &returned);
    if (FAILED(result) || returned < sizeof(supportFlags) || (supportFlags & 0x1) == 0) {
        LOG(Warn, "BtAudio property {} unsupported. Endpoint: {}, HRESULT: {:#x}, flags: {:#x}",
            propertyId, MaskDeviceId(endpointId), result, supportFlags);
        return false;
    }
    return true;
}

HRESULT SendBtAudioProperty(
    IKsControl &ksControl, ULONG propertyId, const QString &endpointId, const char *actionName)
{
    if (!SupportsBtAudioProperty(ksControl, propertyId, endpointId)) {
        return E_NOTIMPL;
    }

    KSPROPERTY property{
        KSPROPSETID_BtAudio,
        propertyId,
        KSPROPERTY_TYPE_GET,
    };
    ULONG returned{};
    const HRESULT result = ksControl.KsProperty(
        reinterpret_cast<PKSPROPERTY>(&property), sizeof(property), nullptr, 0, &returned);
    if (FAILED(result)) {
        LOG(Warn, "BtAudio {} request failed. Endpoint: {}, HRESULT: {:#x}", actionName,
            MaskDeviceId(endpointId), result);
    }
    else {
        LOG(Info, "BtAudio {} request accepted. Endpoint: {}", actionName,
            MaskDeviceId(endpointId));
    }
    return result;
}

bool IsStereoA2dpFilter(const QString &filterId)
{
    return filterId.toLower().contains(QStringLiteral("0000110b"));
}

bool IsHandsFreeFilter(const QString &filterId, const QString &endpointName = {})
{
    if (IsStereoA2dpFilter(filterId)) {
        return false;
    }

    const auto lowerFilter = filterId.toLower();
    if (lowerFilter.contains(QStringLiteral("bthhfenum")) ||
        lowerFilter.contains(QStringLiteral("0000111e")) ||
        lowerFilter.contains(QStringLiteral("intelaudio")) ||
        lowerFilter.contains(QStringLiteral("intcbttopo")))
    {
        return true;
    }

    const auto lowerName = endpointName.toLower();
    return lowerName.contains(QStringLiteral("hands-free")) ||
           lowerName.contains(QStringLiteral("handsfree"));
}

std::optional<uint64_t> ExtractBluetoothAddressFromFilterId(const QString &filterId)
{
    const auto lower = filterId.toLower();
    int pos = 0;
    while ((pos = lower.indexOf(QLatin1Char('&'), pos)) != -1) {
        if (pos + 15 <= lower.size() && lower[pos + 13] == QLatin1Char('_') &&
            lower[pos + 14] == QLatin1Char('c'))
        {
            bool ok = false;
            const uint64_t address = lower.mid(pos + 1, 12).toULongLong(&ok, 16);
            if (ok && address != 0) {
                return address;
            }
        }
        ++pos;
    }
    return std::nullopt;
}

using FnBtFindFirst = HANDLE(WINAPI *)(const BtDeviceSearchParams *, BtDeviceInfo *);
using FnBtFindNext = BOOL(WINAPI *)(HANDLE, BtDeviceInfo *);
using FnBtFindClose = BOOL(WINAPI *)(HANDLE);
using FnBtGetInfo = DWORD(WINAPI *)(HANDLE, BtDeviceInfo *);
using FnBtEnumServices = DWORD(WINAPI *)(HANDLE, const BtDeviceInfo *, DWORD *, GUID *);
using FnBtSetServiceState = DWORD(WINAPI *)(HANDLE, const BtDeviceInfo *, const GUID *, DWORD);

constexpr GUID kHandsfreeServiceUuid{
    0x0000111E, 0x0000, 0x1000, {0x80, 0x00, 0x00, 0x80, 0x5F, 0x9B, 0x34, 0xFB}};

struct BthPropsApi {
    HMODULE module{};
    FnBtFindFirst findFirst{};
    FnBtFindNext findNext{};
    FnBtFindClose findClose{};
    FnBtGetInfo getInfo{};
    FnBtEnumServices enumServices{};
    FnBtSetServiceState setServiceState{};

    BthPropsApi()
    {
        module = LoadLibraryW(L"Bthprops.cpl");
        if (module == nullptr) {
            return;
        }
        findFirst =
            reinterpret_cast<FnBtFindFirst>(GetProcAddress(module, "BluetoothFindFirstDevice"));
        findNext =
            reinterpret_cast<FnBtFindNext>(GetProcAddress(module, "BluetoothFindNextDevice"));
        findClose =
            reinterpret_cast<FnBtFindClose>(GetProcAddress(module, "BluetoothFindDeviceClose"));
        getInfo = reinterpret_cast<FnBtGetInfo>(GetProcAddress(module, "BluetoothGetDeviceInfo"));
        enumServices = reinterpret_cast<FnBtEnumServices>(
            GetProcAddress(module, "BluetoothEnumerateInstalledServices"));
        setServiceState = reinterpret_cast<FnBtSetServiceState>(
            GetProcAddress(module, "BluetoothSetServiceState"));
    }

    bool IsQueryReady() const
    {
        return findFirst != nullptr && findNext != nullptr && findClose != nullptr &&
               getInfo != nullptr;
    }

    bool IsServiceControlReady() const
    {
        return IsQueryReady() && enumServices != nullptr && setServiceState != nullptr;
    }
};

const BthPropsApi &GetBthPropsApi()
{
    static const BthPropsApi api;
    return api;
}

std::optional<BtDeviceInfo> FindBluetoothDeviceInfo(uint64_t address)
{
    const auto &api = GetBthPropsApi();
    if (!api.IsQueryReady() || address == 0) {
        return std::nullopt;
    }

    BtDeviceSearchParams search{};
    search.dwSize = sizeof(search);
    search.fReturnAuthenticated = TRUE;
    search.fReturnRemembered = TRUE;
    search.fReturnConnected = TRUE;

    BtDeviceInfo info{};
    info.dwSize = sizeof(info);
    HANDLE handle = api.findFirst(&search, &info);
    if (handle == nullptr) {
        return std::nullopt;
    }

    std::optional<BtDeviceInfo> found;
    do {
        if (info.Address == address) {
            if (api.getInfo(nullptr, &info) == ERROR_SUCCESS) {
                found = info;
            }
            break;
        }
    } while (api.findNext(handle, &info));

    api.findClose(handle);
    return found;
}

std::optional<bool> QueryBluetoothLinkConnected(uint64_t address)
{
    const auto info = FindBluetoothDeviceInfo(address);
    if (!info.has_value()) {
        return std::nullopt;
    }
    return info->fConnected != FALSE;
}

std::optional<QString> ReadDefaultRenderEndpointId(IMMDeviceEnumerator &enumerator, ERole role)
{
    OS::Windows::Com::UniquePtr<IMMDevice> device;
    if (FAILED(enumerator.GetDefaultAudioEndpoint(eRender, role, device.ReleaseAndAddressOf())) ||
        !device)
    {
        return std::nullopt;
    }

    LPWSTR rawId{};
    if (FAILED(device->GetId(&rawId)) || rawId == nullptr) {
        return std::nullopt;
    }

    const QString id = QString::fromWCharArray(rawId);
    CoTaskMemFree(rawId);
    return id;
}

void LogSharedStreamHealth(IMMDevice &endpoint, const QString &endpointId)
{
    OS::Windows::Com::UniquePtr<IAudioClient> audioClient;
    HRESULT hr = endpoint.Activate(
        audioClient.GetIID(), CLSCTX_ALL, nullptr,
        reinterpret_cast<void **>(audioClient.ReleaseAndAddressOf()));
    if (FAILED(hr) || !audioClient) {
        LOG(Warn, "Shared stream check: IAudioClient activate failed. Endpoint: {}, HRESULT: {:#x}",
            MaskDeviceId(endpointId), hr);
        return;
    }

    WAVEFORMATEX *mixFormat{};
    hr = audioClient->GetMixFormat(&mixFormat);
    if (FAILED(hr) || mixFormat == nullptr) {
        LOG(Warn, "Shared stream check: GetMixFormat failed. Endpoint: {}, HRESULT: {:#x}",
            MaskDeviceId(endpointId), hr);
        return;
    }

    WAVEFORMATEX *closestFormat{};
    hr = audioClient->IsFormatSupported(AUDCLNT_SHAREMODE_SHARED, mixFormat, &closestFormat);
    if (closestFormat != nullptr) {
        CoTaskMemFree(closestFormat);
    }
    CoTaskMemFree(mixFormat);

    if (FAILED(hr)) {
        LOG(Warn, "Shared stream check: IsFormatSupported failed. Endpoint: {}, HRESULT: {:#x}",
            MaskDeviceId(endpointId), hr);
    }
    else {
        LOG(Info, "Shared stream check passed for endpoint {}", MaskDeviceId(endpointId));
    }
}

bool RouteDefaultPlaybackToEndpoint(IMMDeviceEnumerator &enumerator, const QString &endpointId)
{
    if (endpointId.isEmpty()) {
        return false;
    }

    OS::Windows::Com::UniquePtr<IMMDevice> device;
    const auto endpointW = endpointId.toStdWString();
    HRESULT hr = enumerator.GetDevice(endpointW.c_str(), device.ReleaseAndAddressOf());
    if (FAILED(hr) || !device) {
        LOG(Warn, "Default audio route skipped: GetDevice failed. Endpoint: {}, HRESULT: {:#x}",
            MaskDeviceId(endpointId), hr);
        return false;
    }

    DWORD state{};
    hr = device->GetState(&state);
    if (FAILED(hr) || state != DEVICE_STATE_ACTIVE) {
        LOG(Warn, "Default audio route skipped: endpoint {} not active (state={}).",
            MaskDeviceId(endpointId), state);
        return false;
    }

    LogSharedStreamHealth(*device.operator->(), endpointId);

    constexpr std::array<ERole, 3> kRoles{eConsole, eMultimedia, eCommunications};
    std::array<std::optional<QString>, 3> previousIds;
    bool allAlreadyMatch = true;
    for (std::size_t i = 0; i < kRoles.size(); ++i) {
        previousIds[i] = ReadDefaultRenderEndpointId(enumerator, kRoles[i]);
        if (!previousIds[i].has_value() ||
            previousIds[i]->compare(endpointId, Qt::CaseInsensitive) != 0)
        {
            allAlreadyMatch = false;
        }
    }
    if (allAlreadyMatch) {
        return true;
    }

    OS::Windows::Com::UniquePtr<IPolicyConfig> policyConfig;
    hr = CoCreateInstance(
        __uuidof(PolicyConfigClient), nullptr, CLSCTX_ALL, __uuidof(IPolicyConfig),
        reinterpret_cast<void **>(policyConfig.ReleaseAndAddressOf()));
    if (FAILED(hr) || !policyConfig) {
        LOG(Warn, "Create PolicyConfigClient failed. HRESULT: {:#x}", hr);
        return false;
    }

    std::array<bool, 3> attempted{};
    bool success = true;
    for (std::size_t i = 0; i < kRoles.size(); ++i) {
        attempted[i] = true;
        hr = policyConfig->SetDefaultEndpoint(endpointW.c_str(), kRoles[i]);
        if (FAILED(hr)) {
            LOG(Warn, "SetDefaultEndpoint failed. Endpoint: {}, role: {}, HRESULT: {:#x}",
                MaskDeviceId(endpointId), static_cast<int>(kRoles[i]), hr);
            success = false;
            break;
        }
    }

    if (success) {
        for (std::size_t i = 0; i < kRoles.size(); ++i) {
            const auto currentDefault = ReadDefaultRenderEndpointId(enumerator, kRoles[i]);
            if (!currentDefault.has_value() ||
                currentDefault->compare(endpointId, Qt::CaseInsensitive) != 0)
            {
                LOG(Warn, "Default audio route readback mismatch. Endpoint: {}, role: {}",
                    MaskDeviceId(endpointId), static_cast<int>(kRoles[i]));
                success = false;
                break;
            }
        }
    }

    if (success) {
        DWORD afterState{};
        if (FAILED(device->GetState(&afterState)) || afterState != DEVICE_STATE_ACTIVE) {
            LOG(Warn, "Default audio route lost active state during verification. Endpoint: {}",
                MaskDeviceId(endpointId));
            success = false;
        }
    }

    if (success) {
        LOG(Info, "Default playback audio routed to endpoint {}", MaskDeviceId(endpointId));
        return true;
    }

    for (std::size_t i = kRoles.size(); i > 0; --i) {
        const std::size_t idx = i - 1;
        if (!attempted[idx] || !previousIds[idx].has_value() || previousIds[idx]->isEmpty()) {
            continue;
        }
        const auto currentDefault = ReadDefaultRenderEndpointId(enumerator, kRoles[idx]);
        if (!currentDefault.has_value() ||
            currentDefault->compare(endpointId, Qt::CaseInsensitive) != 0 ||
            currentDefault->compare(*previousIds[idx], Qt::CaseInsensitive) == 0)
        {
            continue;
        }
        const auto previousW = previousIds[idx]->toStdWString();
        const HRESULT rollbackHr = policyConfig->SetDefaultEndpoint(previousW.c_str(), kRoles[idx]);
        if (FAILED(rollbackHr)) {
            LOG(Warn, "Default audio route rollback failed. Role: {}, HRESULT: {:#x}",
                static_cast<int>(kRoles[idx]), rollbackHr);
        }
    }
    return false;
}

std::mutex &GetSetupApiMutex()
{
    static std::mutex mutex;
    return mutex;
}

std::optional<uint64_t> ResolveBluetoothAddressFromPnp(const QString &containerId)
{
    const QString canonicalId = CanonicalContainerId(containerId);
    if (canonicalId.isEmpty()) {
        return std::nullopt;
    }

    GUID targetGuid{};
    if (FAILED(CLSIDFromString(canonicalId.toStdWString().c_str(), &targetGuid))) {
        return std::nullopt;
    }

    std::lock_guard<std::mutex> lock{GetSetupApiMutex()};

    HDEVINFO devInfoSet = SetupDiGetClassDevsW(nullptr, L"BTHENUM", nullptr, DIGCF_ALLCLASSES);
    if (devInfoSet == INVALID_HANDLE_VALUE) {
        return std::nullopt;
    }

    struct DevInfoGuard {
        HDEVINFO handle;
        ~DevInfoGuard()
        {
            SetupDiDestroyDeviceInfoList(handle);
        }
    } guard{devInfoSet};

    const QString devPrefix = QString::fromWCharArray(kBthDevPrefix);
    for (DWORD index = 0;; ++index) {
        SP_DEVINFO_DATA devInfoData{};
        devInfoData.cbSize = sizeof(devInfoData);
        if (!SetupDiEnumDeviceInfo(devInfoSet, index, &devInfoData)) {
            break;
        }

        DEVPROPTYPE propType{};
        GUID devGuid{};
        DWORD requiredSize = 0;
        if (!SetupDiGetDevicePropertyW(
                devInfoSet, &devInfoData, &kDevPkeyContainerId, &propType,
                reinterpret_cast<PBYTE>(&devGuid), sizeof(devGuid), &requiredSize, 0) ||
            propType != DEVPROP_TYPE_GUID || !IsEqualGUID(devGuid, targetGuid))
        {
            continue;
        }

        wchar_t instanceIdBuf[512]{};
        if (!SetupDiGetDeviceInstanceIdW(
                devInfoSet, &devInfoData, instanceIdBuf,
                static_cast<DWORD>(std::size(instanceIdBuf)), nullptr))
        {
            continue;
        }

        const QString upperId = QString::fromWCharArray(instanceIdBuf).toUpper();
        if (!upperId.startsWith(devPrefix) || upperId.size() < devPrefix.size() + 12) {
            continue;
        }

        bool ok = false;
        const uint64_t address = upperId.mid(devPrefix.size(), 12).toULongLong(&ok, 16);
        if (ok && address != 0) {
            return address;
        }
    }
    return std::nullopt;
}

#ifndef CONFIGFLAG_DISABLED
    #define CONFIGFLAG_DISABLED 0x00000001
#endif

bool IsDevNodeDisabled(DEVINST devInst)
{
    ULONG status = 0;
    ULONG problem = 0;
    return CM_Get_DevNode_Status(&status, &problem, devInst, 0) == CR_SUCCESS &&
           (status & DN_HAS_PROBLEM) != 0 && problem == CM_PROB_DISABLED;
}

bool HasConfigFlagDisabled(HDEVINFO devInfoSet, SP_DEVINFO_DATA &devInfoData)
{
    DWORD configFlags = 0;
    DWORD dataType = 0;
    DWORD requiredSize = 0;
    return SetupDiGetDeviceRegistryPropertyW(
               devInfoSet, &devInfoData, SPDRP_CONFIGFLAGS, &dataType,
               reinterpret_cast<PBYTE>(&configFlags), sizeof(configFlags), &requiredSize) &&
           (configFlags & CONFIGFLAG_DISABLED) != 0;
}

bool SetConfigFlagDisabled(HDEVINFO devInfoSet, SP_DEVINFO_DATA &devInfoData, bool disabled)
{
    DWORD configFlags = 0;
    DWORD dataType = 0;
    DWORD requiredSize = 0;
    SetupDiGetDeviceRegistryPropertyW(
        devInfoSet, &devInfoData, SPDRP_CONFIGFLAGS, &dataType,
        reinterpret_cast<PBYTE>(&configFlags), sizeof(configFlags), &requiredSize);

    const DWORD updatedFlags =
        disabled ? (configFlags | CONFIGFLAG_DISABLED) : (configFlags & ~CONFIGFLAG_DISABLED);
    if (updatedFlags == configFlags) {
        return true;
    }

    if (!SetupDiSetDeviceRegistryPropertyW(
            devInfoSet, &devInfoData, SPDRP_CONFIGFLAGS,
            reinterpret_cast<const BYTE *>(&updatedFlags), sizeof(updatedFlags)))
    {
        LOG(Warn, "SetupDiSetDeviceRegistryPropertyW(SPDRP_CONFIGFLAGS) failed. err={}",
            GetLastError());
        return false;
    }
    return true;
}

bool TryToggleBluetoothService(
    uint64_t btAddress, const QString &containerId, const GUID &serviceUuid, bool enabled)
{
    const auto &api = GetBthPropsApi();
    if (!api.IsServiceControlReady() || btAddress == 0) {
        return false;
    }

    const auto infoOpt = FindBluetoothDeviceInfo(btAddress);
    if (!infoOpt.has_value()) {
        LOG(Warn, "Cannot toggle BT service: paired device not found for container {}.",
            MaskDeviceId(containerId));
        return false;
    }

    const DWORD status = api.setServiceState(nullptr, &*infoOpt, &serviceUuid, enabled ? 1u : 0u);
    if (status == ERROR_SUCCESS || status == ERROR_INVALID_PARAMETER ||
        status == static_cast<DWORD>(E_INVALIDARG))
    {
        LOG(Info, "Bthprops setServiceState -> {} (status={}) for container {}.",
            enabled ? "ENABLED" : "DISABLED", status, MaskDeviceId(containerId));
        return true;
    }

    LOG(Warn, "Bthprops setServiceState -> {} failed (status={}) for container {}.",
        enabled ? "ENABLED" : "DISABLED", status, MaskDeviceId(containerId));
    return false;
}

bool ApplyPropChange(
    HDEVINFO devInfoSet, SP_DEVINFO_DATA &devInfoData, bool enable, const QString &serviceTag,
    const QString &containerId)
{
    SP_PROPCHANGE_PARAMS params{};
    params.ClassInstallHeader.cbSize = sizeof(SP_CLASSINSTALL_HEADER);
    params.ClassInstallHeader.InstallFunction = DIF_PROPERTYCHANGE;
    params.StateChange = enable ? DICS_ENABLE : DICS_DISABLE;
    params.Scope = DICS_FLAG_GLOBAL;
    params.HwProfile = 0;

    if (!SetupDiSetClassInstallParamsW(
            devInfoSet, &devInfoData, &params.ClassInstallHeader, sizeof(params)))
    {
        LOG(Warn, "SetupDiSetClassInstallParamsW failed for {} node (container={}, err={}).",
            serviceTag, MaskDeviceId(containerId), GetLastError());
        return false;
    }

    if (!SetupDiCallClassInstaller(DIF_PROPERTYCHANGE, devInfoSet, &devInfoData)) {
        LOG(Warn,
            "SetupDiCallClassInstaller(DIF_PROPERTYCHANGE -> {}) failed for {} node "
            "(container={}, err={}).",
            enable ? "ENABLE" : "DISABLE", serviceTag, MaskDeviceId(containerId), GetLastError());
        return false;
    }

    return true;
}

struct DevInfoGuard {
    HDEVINFO handle{INVALID_HANDLE_VALUE};
    ~DevInfoGuard()
    {
        if (handle != INVALID_HANDLE_VALUE) {
            SetupDiDestroyDeviceInfoList(handle);
        }
    }
};

struct ServiceNode {
    SP_DEVINFO_DATA devInfoData;
    QString instanceId;
    QString serviceTag;
    bool isHfp{};
    int enablePriority{};
    int disablePriority{};
};

std::vector<ServiceNode> CollectContainerServiceNodes(HDEVINFO devInfoSet, const GUID &targetGuid)
{
    const QString servicePrefix = QString::fromWCharArray(kBthServicePrefix);
    const QString a2dpPrefix = QString::fromWCharArray(kA2dpInstancePrefix);
    const QString hfpPrefix = QString::fromWCharArray(kHfpInstancePrefix);
    const QString avrcpTargetPrefix = QString::fromWCharArray(kAvrcpTargetPrefix);
    const QString avrcpControllerPrefix = QString::fromWCharArray(kAvrcpControllerPrefix);

    std::vector<ServiceNode> collected;
    for (DWORD index = 0;; ++index) {
        SP_DEVINFO_DATA devInfoData{};
        devInfoData.cbSize = sizeof(devInfoData);
        if (!SetupDiEnumDeviceInfo(devInfoSet, index, &devInfoData)) {
            break;
        }

        DEVPROPTYPE propType{};
        GUID devGuid{};
        DWORD requiredSize = 0;
        if (!SetupDiGetDevicePropertyW(
                devInfoSet, &devInfoData, &kDevPkeyContainerId, &propType,
                reinterpret_cast<PBYTE>(&devGuid), sizeof(devGuid), &requiredSize, 0) ||
            propType != DEVPROP_TYPE_GUID || !IsEqualGUID(devGuid, targetGuid))
        {
            continue;
        }

        wchar_t instanceIdBuf[512]{};
        if (!SetupDiGetDeviceInstanceIdW(
                devInfoSet, &devInfoData, instanceIdBuf,
                static_cast<DWORD>(std::size(instanceIdBuf)), nullptr))
        {
            continue;
        }

        const QString upperId = QString::fromWCharArray(instanceIdBuf).toUpper();
        // Match only BTHENUM\{...} service child nodes; never touch BTHENUM\DEV_<MAC>.
        if (!upperId.startsWith(servicePrefix)) {
            continue;
        }

        const bool isA2dp = upperId.startsWith(a2dpPrefix);
        const bool isHfp = upperId.startsWith(hfpPrefix);
        const bool isAvrcp =
            upperId.startsWith(avrcpTargetPrefix) || upperId.startsWith(avrcpControllerPrefix);
        const int enablePriority = isA2dp ? 0 : (isAvrcp ? 1 : (isHfp ? 3 : 2));
        // Disable A2DP first to drop audio cleanly, then other fast nodes; HFP uses Bthprops in parallel.
        const int disablePriority = isA2dp ? 0 : (isHfp ? 2 : 1);
        const QString tag = upperId.size() >= servicePrefix.size() + 8
                                ? upperId.mid(servicePrefix.size(), 8)
                                : QStringLiteral("SERVICE");

        collected.push_back({devInfoData, upperId, tag, isHfp, enablePriority, disablePriority});
    }
    return collected;
}

bool RestoreHandsFreeServiceNode(
    const QString &containerId, uint64_t btAddress, int *outChangedCount = nullptr)
{
    const QString canonicalId = CanonicalContainerId(containerId);
    GUID targetGuid{};
    if (canonicalId.isEmpty() ||
        FAILED(CLSIDFromString(canonicalId.toStdWString().c_str(), &targetGuid)))
    {
        return false;
    }

    if (!TryToggleBluetoothService(btAddress, containerId, kHandsfreeServiceUuid, true)) {
        return false;
    }

    std::this_thread::sleep_for(std::chrono::milliseconds{150});
    std::lock_guard<std::mutex> lock{GetSetupApiMutex()};
    HDEVINFO hfpSet = SetupDiGetClassDevsW(nullptr, L"BTHENUM", nullptr, DIGCF_ALLCLASSES);
    if (hfpSet != INVALID_HANDLE_VALUE) {
        DevInfoGuard guard{hfpSet};
        auto nodes = CollectContainerServiceNodes(hfpSet, targetGuid);
        for (auto &node : nodes) {
            if (!node.isHfp) {
                continue;
            }
            if (HasConfigFlagDisabled(hfpSet, node.devInfoData)) {
                SetConfigFlagDisabled(hfpSet, node.devInfoData, false);
            }
            if (IsDevNodeDisabled(node.devInfoData.DevInst)) {
                ApplyPropChange(hfpSet, node.devInfoData, true, node.serviceTag, containerId);
            }
            if (outChangedCount != nullptr) {
                ++(*outChangedCount);
            }
        }
    }
    return true;
}

bool SetContainerServicePnpNodesEnabled(
    const QString &containerId, bool enableServices, bool enableHfp, int *outChangedCount = nullptr)
{
    if (outChangedCount != nullptr) {
        *outChangedCount = 0;
    }

    const QString canonicalId = CanonicalContainerId(containerId);
    if (canonicalId.isEmpty()) {
        return false;
    }

    GUID targetGuid{};
    if (FAILED(CLSIDFromString(canonicalId.toStdWString().c_str(), &targetGuid))) {
        LOG(Warn, "Invalid container GUID for PnP sleep lock: {}", MaskDeviceId(containerId));
        return false;
    }

    const auto btAddress = ResolveBluetoothAddressFromPnp(containerId);

    int changedNodes = 0;
    bool allSucceeded = true;
    bool needEnableHfpService = false;
    bool needDisableHfpService = false;
    std::future<bool> asyncHfpDisable;

    struct PendingDisable {
        QString instanceId;
        QString serviceTag;
        bool isHfp{};
    };
    std::vector<PendingDisable> pendingDisable;
    bool hadNodes = false;

    {
        std::lock_guard<std::mutex> lock{GetSetupApiMutex()};
        HDEVINFO devInfoSet = SetupDiGetClassDevsW(nullptr, L"BTHENUM", nullptr, DIGCF_ALLCLASSES);
        if (devInfoSet == INVALID_HANDLE_VALUE) {
            LOG(Warn, "SetupDiGetClassDevsW(BTHENUM) failed. err={}", GetLastError());
            return false;
        }
        DevInfoGuard guard{devInfoSet};

        auto nodes = CollectContainerServiceNodes(devInfoSet, targetGuid);
        hadNodes = !nodes.empty();

        if (enableServices && enableHfp) {
            const bool hasHfpNode = std::any_of(
                nodes.begin(), nodes.end(), [](const ServiceNode &n) { return n.isHfp; });
            if (!hasHfpNode && btAddress.has_value()) {
                needEnableHfpService = true;
            }
        }

        std::sort(nodes.begin(), nodes.end(), [enableServices](const ServiceNode &a, const ServiceNode &b) {
            return enableServices ? (a.enablePriority < b.enablePriority)
                                  : (a.disablePriority < b.disablePriority);
        });

        // Start the slow Bthprops HFP disable (~3.3s on Intel SST) in parallel with disabling
        // the fast non-HFP nodes so shutdown lock finishes well before Windows terminates the app.
        if (!enableHfp && btAddress.has_value() && GetBthPropsApi().IsServiceControlReady()) {
            for (auto &node : nodes) {
                if (node.isHfp && !IsDevNodeDisabled(node.devInfoData.DevInst)) {
                    SetConfigFlagDisabled(devInfoSet, node.devInfoData, true);
                    needDisableHfpService = true;
                    asyncHfpDisable = std::async(
                        std::launch::async, [addr = *btAddress, cid = containerId]() {
                            return TryToggleBluetoothService(
                                addr, cid, kHandsfreeServiceUuid, false);
                        });
                    break;
                }
            }
        }

        for (auto &node : nodes) {
            const bool desiredEnabled = node.isHfp ? enableHfp : enableServices;
            const bool pnpDisabled = IsDevNodeDisabled(node.devInfoData.DevInst);
            const bool cfgDisabled = HasConfigFlagDisabled(devInfoSet, node.devInfoData);

            if (desiredEnabled) {
                if (!pnpDisabled && !cfgDisabled) {
                    continue;
                }
                if (cfgDisabled) {
                    SetConfigFlagDisabled(devInfoSet, node.devInfoData, false);
                }
                if (ApplyPropChange(devInfoSet, node.devInfoData, true, node.serviceTag, containerId)) {
                    ++changedNodes;
                    LOG(Info, "Set {} PnP node to ENABLED for container {}.", node.serviceTag,
                        MaskDeviceId(containerId));
                }
                else {
                    allSucceeded = false;
                }
            }
            else {
                if (pnpDisabled) {
                    if (!cfgDisabled) {
                        SetConfigFlagDisabled(devInfoSet, node.devInfoData, true);
                    }
                    continue;
                }
                if (node.isHfp && asyncHfpDisable.valid()) {
                    continue;
                }
                // On Intel SST systems, runtime DICS_DISABLE on 0000111E stalls ~4-6s and fails
                // with err=13. Persist CONFIGFLAG_DISABLED and disable via Bthprops directly,
                // keeping one DICS_DISABLE fallback only if Bthprops fails.
                if (node.isHfp && btAddress.has_value() && GetBthPropsApi().IsServiceControlReady())
                {
                    SetConfigFlagDisabled(devInfoSet, node.devInfoData, true);
                    needDisableHfpService = true;
                    continue;
                }
                const bool ok =
                    ApplyPropChange(devInfoSet, node.devInfoData, false, node.serviceTag, containerId);
                if (ok && IsDevNodeDisabled(node.devInfoData.DevInst)) {
                    ++changedNodes;
                    LOG(Info, "Set {} PnP node to DISABLED for container {}.", node.serviceTag,
                        MaskDeviceId(containerId));
                }
                else {
                    pendingDisable.push_back({node.instanceId, node.serviceTag, node.isHfp});
                }
            }
        }
    }

    // Tier 2 & 3 for stubborn nodes: wait briefly, retry DICS_DISABLE on a fresh HDEVINFO, and
    // persist CONFIGFLAG_DISABLED (plus Bthprops service disable for HFP) if the driver still
    // vetoes runtime removal.
    if (!pendingDisable.empty()) {
        std::this_thread::sleep_for(std::chrono::milliseconds{350});
        std::lock_guard<std::mutex> lock{GetSetupApiMutex()};
        HDEVINFO retrySet = SetupDiGetClassDevsW(nullptr, L"BTHENUM", nullptr, DIGCF_ALLCLASSES);
        if (retrySet != INVALID_HANDLE_VALUE) {
            DevInfoGuard guard{retrySet};
            auto nodes = CollectContainerServiceNodes(retrySet, targetGuid);
            for (const auto &pending : pendingDisable) {
                auto iter = std::find_if(nodes.begin(), nodes.end(), [&](const ServiceNode &n) {
                    return n.instanceId == pending.instanceId;
                });
                if (iter == nodes.end()) {
                    continue;
                }
                if (IsDevNodeDisabled(iter->devInfoData.DevInst)) {
                    ++changedNodes;
                    continue;
                }
                const bool ok = ApplyPropChange(
                    retrySet, iter->devInfoData, false, iter->serviceTag, containerId);
                if (ok && IsDevNodeDisabled(iter->devInfoData.DevInst)) {
                    ++changedNodes;
                    LOG(Info, "Set {} PnP node to DISABLED on retry for container {}.",
                        iter->serviceTag, MaskDeviceId(containerId));
                    continue;
                }

                // Tier 3: force-persist CONFIGFLAG_DISABLED for next boot / Fast Startup resume.
                const bool flagged = SetConfigFlagDisabled(retrySet, iter->devInfoData, true);
                LOG(Warn,
                    "Node {} resisted runtime DICS_DISABLE for container {} (configFlag={}).",
                    iter->serviceTag, MaskDeviceId(containerId), flagged ? "persisted" : "failed");
                if (pending.isHfp) {
                    needDisableHfpService = true;
                }
                if (flagged) {
                    ++changedNodes;
                }
                else {
                    allSucceeded = false;
                }
            }
        }
    }

    if (needDisableHfpService && btAddress.has_value()) {
        const bool hfpDisabled = asyncHfpDisable.valid()
                                     ? asyncHfpDisable.get()
                                     : TryToggleBluetoothService(
                                           *btAddress, containerId, kHandsfreeServiceUuid, false);
        if (hfpDisabled) {
            ++changedNodes;
        }
        else {
            bool fallbackDisabled = false;
            {
                std::lock_guard<std::mutex> lock{GetSetupApiMutex()};
                HDEVINFO hfpSet =
                    SetupDiGetClassDevsW(nullptr, L"BTHENUM", nullptr, DIGCF_ALLCLASSES);
                if (hfpSet != INVALID_HANDLE_VALUE) {
                    DevInfoGuard guard{hfpSet};
                    auto nodes = CollectContainerServiceNodes(hfpSet, targetGuid);
                    for (auto &node : nodes) {
                        if (!node.isHfp) {
                            continue;
                        }
                        if (IsDevNodeDisabled(node.devInfoData.DevInst) ||
                            (ApplyPropChange(
                                 hfpSet, node.devInfoData, false, node.serviceTag, containerId) &&
                             IsDevNodeDisabled(node.devInfoData.DevInst)))
                        {
                            fallbackDisabled = true;
                            ++changedNodes;
                        }
                    }
                }
            }
            if (!fallbackDisabled) {
                allSucceeded = false;
            }
        }
    }

    // If Tier 3 previously disabled HFP via Bthprops, restore it synchronously before connect.
    if (needEnableHfpService && btAddress.has_value()) {
        RestoreHandsFreeServiceNode(containerId, *btAddress, &changedNodes);
    }

    if (outChangedCount != nullptr) {
        *outChangedCount = changedNodes;
    }
    return hadNodes && allSucceeded;
}

bool SleepCancellable(std::stop_token stopToken, std::chrono::milliseconds duration)
{
    using namespace std::chrono_literals;
    auto remaining = duration;
    while (remaining > 0ms) {
        if (stopToken.stop_requested()) {
            return false;
        }
        const auto slice = remaining < 50ms ? remaining : 50ms;
        std::this_thread::sleep_for(slice);
        remaining -= slice;
    }
    return !stopToken.stop_requested();
}

bool SendContainerBtAudioProperty(
    const QString &containerId, ULONG propertyId, const char *actionName,
    const std::vector<EndpointInfo> &endpoints, std::stop_token stopToken,
    QString *outAcceptedRenderEndpointId = nullptr)
{
    ScopedComApartment apartment;

    auto enumerator = CreateDeviceEnumerator();
    if (!enumerator) {
        return false;
    }

    const auto selectedContainerKey = NormalizeContainerId(containerId);
    std::set<QString> sentFilters;
    bool accepted = false;

    const auto trySendForEndpoint = [&](const EndpointInfo &endpoint, bool requireStereoA2dp,
                                        bool skipHandsFree) -> bool {
        if (stopToken.stop_requested()) {
            return false;
        }
        if (NormalizeContainerId(endpoint.containerId) != selectedContainerKey) {
            return false;
        }
        // Only act on ACTIVE or UNPLUGGED endpoints; never touch user-disabled or absent devices.
        if (endpoint.state != DEVICE_STATE_ACTIVE && endpoint.state != DEVICE_STATE_UNPLUGGED) {
            return false;
        }

        QString filterId;
        OS::Windows::Com::UniquePtr<IKsControl> ksControl;
        if (FAILED(ResolveBtAudioFilter(
                *enumerator.operator->(), endpoint.id, stopToken, filterId, ksControl)))
        {
            return false;
        }

        if (requireStereoA2dp && !IsStereoA2dpFilter(filterId)) {
            return false;
        }
        if (skipHandsFree && IsHandsFreeFilter(filterId, endpoint.friendlyName)) {
            return false;
        }

        const auto normalizedFilter = filterId.toLower();
        if (!normalizedFilter.isEmpty() && !sentFilters.insert(normalizedFilter).second) {
            return false;
        }

        const HRESULT result =
            SendBtAudioProperty(*ksControl.operator->(), propertyId, endpoint.id, actionName);
        if (SUCCEEDED(result) && outAcceptedRenderEndpointId != nullptr &&
            endpoint.flow == eRender && !IsHandsFreeFilter(filterId, endpoint.friendlyName))
        {
            *outAcceptedRenderEndpointId = endpoint.id;
        }
        return SUCCEEDED(result);
    };

    if (propertyId == KSPROPERTY_ONESHOT_RECONNECT) {
        // Pass 1: explicitly target the stereo A2DP (0000110b) render filter.
        for (const auto &endpoint : endpoints) {
            if (stopToken.stop_requested()) {
                break;
            }
            if (endpoint.flow != eRender) {
                continue;
            }
            if (trySendForEndpoint(endpoint, true, true)) {
                return true;
            }
        }

        // Pass 2: any other non-Hands-Free render filter.
        for (const auto &endpoint : endpoints) {
            if (stopToken.stop_requested()) {
                break;
            }
            if (endpoint.flow != eRender) {
                continue;
            }
            if (trySendForEndpoint(endpoint, false, true)) {
                return true;
            }
        }

        // Pass 3: fallback to remaining ACTIVE/UNPLUGGED filters only if no stereo render filter
        // existed or accepted.
        for (const auto &endpoint : endpoints) {
            if (stopToken.stop_requested()) {
                break;
            }
            if (trySendForEndpoint(endpoint, false, false)) {
                return true;
            }
        }
    }
    else {
        // Disconnect every unique filter across ACTIVE and UNPLUGGED endpoints (render + capture)
        // so an idle HFP control link cannot keep the AirPods connected.
        for (const auto &endpoint : endpoints) {
            if (stopToken.stop_requested()) {
                break;
            }
            accepted = trySendForEndpoint(endpoint, false, false) || accepted;
        }
    }

    if (!accepted && !stopToken.stop_requested()) {
        LOG(Warn, "No endpoint accepted BtAudio {} request. Container: {}", actionName,
            MaskDeviceId(containerId));
    }
    return accepted;
}

} // namespace

WindowsBackend::WindowsBackend()
{
    const HRESULT result = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    _comInitialized = SUCCEEDED(result);
    if (FAILED(result) && result != RPC_E_CHANGED_MODE) {
        LOG(Warn, "WindowsBackend COM initialization failed. HRESULT: {:#x}", result);
    }

    RegisterNotifications();
}

WindowsBackend::~WindowsBackend()
{
    // Stop new callbacks first, then drop the snapshot, so a callback that is already past the
    // unregister point finds nothing to observe and returns without touching the Controller.
    UnregisterNotifications();
    StopObserving();
    SetController(nullptr);

    if (_comInitialized) {
        CoUninitialize();
    }
}

void WindowsBackend::SetController(Controller *controller)
{
    std::lock_guard<std::mutex> lock{_controllerMutex};
    _controller = controller;
}

void WindowsBackend::StopObserving()
{
    StopStateVerification();
    _observation.store({});
}

std::vector<Device> WindowsBackend::ListDevices(std::stop_token stopToken)
{
    auto pairedDevices = EnumeratePairedBluetoothDevices(stopToken);
    if (stopToken.stop_requested()) {
        return {};
    }
    const auto endpoints = EnumerateAudioEndpoints(stopToken);

    std::set<QString> endpointContainerKeys;
    std::set<QString> activeStereoContainerKeys;
    for (const auto &endpoint : endpoints) {
        const auto key = NormalizeContainerId(endpoint.containerId);
        if (key.isEmpty()) {
            continue;
        }
        endpointContainerKeys.insert(key);
        if (endpoint.state == DEVICE_STATE_ACTIVE && endpoint.flow == eRender &&
            !IsHandsFreeFilter({}, endpoint.friendlyName))
        {
            activeStereoContainerKeys.insert(key);
        }
    }

    std::vector<Device> devices;
    devices.reserve(pairedDevices.size());
    {
        std::lock_guard<std::mutex> lock{_nameMutex};
        for (auto &[containerKey, device] : pairedDevices) {
            if (!endpointContainerKeys.contains(containerKey)) {
                continue;
            }

            _knownNames[containerKey] = device.name;
            device.connected = activeStereoContainerKeys.contains(containerKey);
            devices.push_back(device);
        }
    }

    return devices;
}

namespace {

// Caller must hold `obs.stateMutex` if `obs` has already been published.
bool ComputeStereoConnected(
    const std::set<QString> &stereoRenderEndpointIds, const std::map<QString, bool> &activeStates,
    const std::vector<std::pair<QString, EDataFlow>> &flows)
{
    if (!stereoRenderEndpointIds.empty()) {
        for (const auto &epId : stereoRenderEndpointIds) {
            if (const auto iter = activeStates.find(epId);
                iter != activeStates.end() && iter->second)
            {
                return true;
            }
        }
        return false;
    }

    for (const auto &[epId, flow] : flows) {
        if (flow != eRender) {
            continue;
        }
        if (const auto iter = activeStates.find(epId); iter != activeStates.end() && iter->second) {
            return true;
        }
    }
    return false;
}

} // namespace

std::shared_ptr<WindowsBackend::Observation> WindowsBackend::BuildContainerObservation(
    const QString &id, std::stop_token stopToken, bool resolveTopology)
{
    const auto selectedContainerKey = NormalizeContainerId(id);
    if (selectedContainerKey.isEmpty() || stopToken.stop_requested()) {
        return {};
    }

    const auto previous = _observation.load();
    const bool reusePrevious =
        previous && NormalizeContainerId(previous->containerId) == selectedContainerKey;

    auto observation = std::make_shared<Observation>();
    observation->containerId = CanonicalContainerId(id);
    if (reusePrevious) {
        observation->bluetoothAddress = previous->bluetoothAddress;
    }

    const auto endpoints = EnumerateAudioEndpoints(stopToken);
    if (stopToken.stop_requested()) {
        return {};
    }

    std::vector<EndpointInfo> containerEndpoints;
    for (const auto &endpoint : endpoints) {
        if (NormalizeContainerId(endpoint.containerId) != selectedContainerKey) {
            continue;
        }
        observation->endpoints.push_back({endpoint.id, endpoint.state, endpoint.flow});
        observation->endpointIds.insert(endpoint.id);
        observation->activeStates[endpoint.id] = (endpoint.state == DEVICE_STATE_ACTIVE);
        containerEndpoints.push_back(endpoint);
    }

    {
        std::lock_guard<std::mutex> lock{_nameMutex};
        const auto iter = _knownNames.find(selectedContainerKey);
        if (iter != _knownNames.end()) {
            observation->deviceName = iter->second;
        }
    }

    if (!containerEndpoints.empty()) {
        ScopedComApartment apartment;
        if (auto enumerator = CreateDeviceEnumerator()) {
            if (observation->deviceName.isEmpty()) {
                for (const auto &ep : containerEndpoints) {
                    OS::Windows::Com::UniquePtr<IMMDevice> device;
                    const auto epW = ep.id.toStdWString();
                    if (SUCCEEDED(enumerator->GetDevice(epW.c_str(), device.ReleaseAndAddressOf())) &&
                        device)
                    {
                        auto name = GetEndpointDeviceName(*device.operator->());
                        if (!name.isEmpty()) {
                            observation->deviceName = name;
                            std::lock_guard<std::mutex> lock{_nameMutex};
                            _knownNames[selectedContainerKey] = name;
                            break;
                        }
                    }
                }
            }

            QString fallbackStereoRenderId;
            for (const auto &ep : containerEndpoints) {
                if (stopToken.stop_requested()) {
                    break;
                }
                if (ep.flow != eRender ||
                    (ep.state != DEVICE_STATE_ACTIVE && ep.state != DEVICE_STATE_UNPLUGGED))
                {
                    continue;
                }

                if (!resolveTopology && reusePrevious &&
                    previous->stereoRenderEndpointIds.contains(ep.id))
                {
                    observation->stereoRenderEndpointIds.insert(ep.id);
                    if (previous->preferredRenderEndpointId == ep.id) {
                        observation->preferredRenderEndpointId = ep.id;
                    }
                    else if (fallbackStereoRenderId.isEmpty()) {
                        fallbackStereoRenderId = ep.id;
                    }
                    continue;
                }

                QString filterId;
                OS::Windows::Com::UniquePtr<IKsControl> ksControl;
                if (SUCCEEDED(ResolveBtAudioFilter(
                        *enumerator.operator->(), ep.id, stopToken, filterId, ksControl)))
                {
                    if (!observation->bluetoothAddress.has_value()) {
                        observation->bluetoothAddress = ExtractBluetoothAddressFromFilterId(filterId);
                    }
                    if (!IsHandsFreeFilter(filterId, ep.friendlyName)) {
                        observation->stereoRenderEndpointIds.insert(ep.id);
                        if (IsStereoA2dpFilter(filterId)) {
                            observation->preferredRenderEndpointId = ep.id;
                        }
                        else if (fallbackStereoRenderId.isEmpty()) {
                            fallbackStereoRenderId = ep.id;
                        }
                    }
                }
            }

            if (observation->preferredRenderEndpointId.isEmpty() &&
                !fallbackStereoRenderId.isEmpty())
            {
                observation->preferredRenderEndpointId = fallbackStereoRenderId;
            }
        }
    }

    if (observation->deviceName.isEmpty()) {
        observation->deviceName = observation->containerId;
    }
    if (!observation->bluetoothAddress.has_value()) {
        observation->bluetoothAddress = ResolveBluetoothAddressFromPnp(id);
    }

    _observation.store(observation);
    return observation;
}

std::optional<Device> WindowsBackend::FindDevice(const QString &id, std::stop_token stopToken)
{
    if (stopToken.stop_requested()) {
        return std::nullopt;
    }

    const auto selectedContainerKey = NormalizeContainerId(id);
    if (selectedContainerKey.isEmpty()) {
        return std::nullopt;
    }

    // Fast path: probe only the cached MMDevice endpoints (~1-2 ms), skipping WinRT Bluetooth scan.
    if (const auto current = _observation.load();
        current && NormalizeContainerId(current->containerId) == selectedContainerKey &&
        !current->endpoints.empty())
    {
        ScopedComApartment apartment;
        if (auto enumerator = CreateDeviceEnumerator()) {
            auto updated = std::make_shared<Observation>();
            updated->containerId = current->containerId;
            updated->deviceName = current->deviceName;
            updated->preferredRenderEndpointId = current->preferredRenderEndpointId;
            updated->stereoRenderEndpointIds = current->stereoRenderEndpointIds;
            updated->bluetoothAddress = current->bluetoothAddress;

            bool allOk = true;
            bool anyUsable = false;
            std::vector<std::pair<QString, EDataFlow>> flows;
            flows.reserve(current->endpoints.size());

            for (const auto &ep : current->endpoints) {
                if (stopToken.stop_requested()) {
                    return std::nullopt;
                }
                OS::Windows::Com::UniquePtr<IMMDevice> device;
                const auto epW = ep.id.toStdWString();
                if (FAILED(enumerator->GetDevice(epW.c_str(), device.ReleaseAndAddressOf())) ||
                    !device)
                {
                    allOk = false;
                    break;
                }
                DWORD state{};
                if (FAILED(device->GetState(&state))) {
                    allOk = false;
                    break;
                }
                const bool active = (state == DEVICE_STATE_ACTIVE);
                if (active || state == DEVICE_STATE_UNPLUGGED) {
                    anyUsable = true;
                }
                updated->endpoints.push_back({ep.id, state, ep.flow});
                updated->endpointIds.insert(ep.id);
                updated->activeStates[ep.id] = active;
                flows.emplace_back(ep.id, ep.flow);
            }

            if (allOk && anyUsable) {
                const bool stereoConnected = ComputeStereoConnected(
                    updated->stereoRenderEndpointIds, updated->activeStates, flows);
                _observation.store(updated);
                return Device{updated->containerId, updated->deviceName, stereoConnected};
            }
        }
    }

    // Cache miss or stale endpoint: re-enumerate MMDevice endpoints only (still zero WinRT scan).
    const auto observation = BuildContainerObservation(id, stopToken, false);
    if (!observation || observation->endpoints.empty()) {
        return std::nullopt;
    }

    std::vector<std::pair<QString, EDataFlow>> flows;
    flows.reserve(observation->endpoints.size());
    for (const auto &ep : observation->endpoints) {
        flows.emplace_back(ep.id, ep.flow);
    }
    const bool stereoConnected = ComputeStereoConnected(
        observation->stereoRenderEndpointIds, observation->activeStates, flows);
    return Device{observation->containerId, observation->deviceName, stereoConnected};
}

void WindowsBackend::ObserveDevice(const QString &id, std::stop_token stopToken)
{
    if (stopToken.stop_requested()) {
        return;
    }

    if (NormalizeContainerId(id).isEmpty()) {
        StopObserving();
        return;
    }

    BuildContainerObservation(id, stopToken, true);
}

bool WindowsBackend::RequestReconnect(const QString &id, std::stop_token stopToken)
{
    using namespace std::chrono_literals;
    if (stopToken.stop_requested()) {
        return false;
    }

    const auto selectedContainerKey = NormalizeContainerId(id);
    if (selectedContainerKey.isEmpty()) {
        return false;
    }

    int wokenNodes = 0;
    SetContainerServicePnpNodesEnabled(id, true, !_keepHfpDisabled.load(), &wokenNodes);

    std::shared_ptr<Observation> observation;
    if (wokenNodes > 0) {
        for (int attempt = 0; attempt < 50; ++attempt) {
            if (stopToken.stop_requested()) {
                return false;
            }
            observation = BuildContainerObservation(id, stopToken, true);
            if (observation) {
                bool stereoActive = false;
                bool stereoUsable = false;
                for (const auto &ep : observation->endpoints) {
                    if (ep.flow != eRender || !observation->stereoRenderEndpointIds.contains(ep.id)) {
                        continue;
                    }
                    if (ep.state == DEVICE_STATE_ACTIVE) {
                        stereoActive = true;
                        stereoUsable = true;
                    }
                    else if (ep.state == DEVICE_STATE_UNPLUGGED) {
                        stereoUsable = true;
                    }
                }
                if (stereoActive) {
                    LOG(Info,
                        "Waking PnP node brought stereo A2DP straight to ACTIVE for container {}.",
                        MaskDeviceId(observation->containerId));
                    StartStateVerification(observation->containerId, true);
                    return true;
                }
                if (stereoUsable) {
                    if (!SleepCancellable(stopToken, 150ms)) {
                        return false;
                    }
                    break;
                }
            }
            if (!SleepCancellable(stopToken, 100ms)) {
                return false;
            }
        }
    }

    if (!observation) {
        observation = _observation.load();
    }
    if (!observation || NormalizeContainerId(observation->containerId) != selectedContainerKey ||
        observation->endpoints.empty())
    {
        observation = BuildContainerObservation(id, stopToken, false);
        if (!observation || observation->endpoints.empty()) {
            return false;
        }
    }

    // Fast path: strike the pre-warmed stereo A2DP render endpoint directly without re-enumerating.
    if (!observation->preferredRenderEndpointId.isEmpty() && !stopToken.stop_requested()) {
        ScopedComApartment apartment;
        if (auto enumerator = CreateDeviceEnumerator()) {
            QString filterId;
            OS::Windows::Com::UniquePtr<IKsControl> ksControl;
            if (SUCCEEDED(ResolveBtAudioFilter(
                    *enumerator.operator->(), observation->preferredRenderEndpointId, stopToken,
                    filterId, ksControl)))
            {
                const HRESULT result = SendBtAudioProperty(
                    *ksControl.operator->(), KSPROPERTY_ONESHOT_RECONNECT,
                    observation->preferredRenderEndpointId, "reconnect");
                if (SUCCEEDED(result)) {
                    if (!stopToken.stop_requested()) {
                        StartStateVerification(observation->containerId, true);
                    }
                    return true;
                }
            }
        }
    }

    std::vector<EndpointInfo> endpoints;
    endpoints.reserve(observation->endpoints.size());
    for (const auto &ep : observation->endpoints) {
        endpoints.push_back({ep.id, observation->containerId, {}, ep.state, ep.flow});
    }

    QString acceptedRenderEndpointId;
    const bool accepted = SendContainerBtAudioProperty(
        id, KSPROPERTY_ONESHOT_RECONNECT, "reconnect", endpoints, stopToken,
        &acceptedRenderEndpointId);
    if (accepted && !acceptedRenderEndpointId.isEmpty() &&
        acceptedRenderEndpointId != observation->preferredRenderEndpointId)
    {
        auto updated = std::make_shared<Observation>();
        updated->containerId = observation->containerId;
        updated->deviceName = observation->deviceName;
        updated->preferredRenderEndpointId = acceptedRenderEndpointId;
        updated->stereoRenderEndpointIds = observation->stereoRenderEndpointIds;
        updated->stereoRenderEndpointIds.insert(acceptedRenderEndpointId);
        updated->bluetoothAddress = observation->bluetoothAddress;
        updated->endpoints = observation->endpoints;
        updated->endpointIds = observation->endpointIds;
        {
            std::lock_guard<std::mutex> lock{observation->stateMutex};
            updated->activeStates = observation->activeStates;
        }
        _observation.store(updated);
    }

    if (accepted && !stopToken.stop_requested()) {
        StartStateVerification(observation->containerId, true);
    }
    return accepted;
}

bool WindowsBackend::RequestDisconnect(const QString &id, std::stop_token stopToken)
{
    if (stopToken.stop_requested()) {
        return false;
    }

    const auto selectedContainerKey = NormalizeContainerId(id);
    if (selectedContainerKey.isEmpty()) {
        return false;
    }

    auto observation = _observation.load();
    if (!observation || NormalizeContainerId(observation->containerId) != selectedContainerKey ||
        observation->endpoints.empty())
    {
        observation = BuildContainerObservation(id, stopToken, false);
        if (!observation || observation->endpoints.empty()) {
            return false;
        }
    }

    std::vector<EndpointInfo> endpoints;
    endpoints.reserve(observation->endpoints.size());
    for (const auto &ep : observation->endpoints) {
        endpoints.push_back({ep.id, observation->containerId, {}, ep.state, ep.flow});
    }

    // Send disconnect to every unique driver filter across ACTIVE and UNPLUGGED endpoints so an
    // idle HFP control link cannot keep the AirPods connected.
    const bool accepted = SendContainerBtAudioProperty(
        id, KSPROPERTY_ONESHOT_DISCONNECT, "disconnect", endpoints, stopToken);
    if (accepted && !stopToken.stop_requested()) {
        StartStateVerification(observation->containerId, false);
    }
    return accepted;
}

bool WindowsBackend::EnsureDefaultAudioOutput(const QString &id, std::stop_token stopToken)
{
    using namespace std::chrono_literals;
    if (stopToken.stop_requested()) {
        return false;
    }

    const auto selectedContainerKey = NormalizeContainerId(id);
    if (selectedContainerKey.isEmpty()) {
        return false;
    }

    ScopedComApartment apartment;
    auto enumerator = CreateDeviceEnumerator();
    if (!enumerator) {
        return false;
    }

    constexpr int kMaxAttempts = 6;
    for (int attempt = 0; attempt < kMaxAttempts; ++attempt) {
        if (stopToken.stop_requested()) {
            return false;
        }

        auto observation = _observation.load();
        if (!observation || NormalizeContainerId(observation->containerId) != selectedContainerKey ||
            observation->stereoRenderEndpointIds.empty())
        {
            observation = BuildContainerObservation(id, stopToken, true);
            if (!observation) {
                return false;
            }
        }

        QString targetRenderId;
        if (!observation->preferredRenderEndpointId.isEmpty()) {
            OS::Windows::Com::UniquePtr<IMMDevice> device;
            const auto epW = observation->preferredRenderEndpointId.toStdWString();
            DWORD state{};
            if (SUCCEEDED(enumerator->GetDevice(epW.c_str(), device.ReleaseAndAddressOf())) &&
                device && SUCCEEDED(device->GetState(&state)) && state == DEVICE_STATE_ACTIVE)
            {
                targetRenderId = observation->preferredRenderEndpointId;
            }
        }

        if (targetRenderId.isEmpty()) {
            for (const auto &epId : observation->stereoRenderEndpointIds) {
                OS::Windows::Com::UniquePtr<IMMDevice> device;
                const auto epW = epId.toStdWString();
                DWORD state{};
                if (SUCCEEDED(enumerator->GetDevice(epW.c_str(), device.ReleaseAndAddressOf())) &&
                    device && SUCCEEDED(device->GetState(&state)) && state == DEVICE_STATE_ACTIVE)
                {
                    targetRenderId = epId;
                    break;
                }
            }
        }

        if (!targetRenderId.isEmpty() &&
            RouteDefaultPlaybackToEndpoint(*enumerator.operator->(), targetRenderId))
        {
            return true;
        }

        if (attempt + 1 < kMaxAttempts && !SleepCancellable(stopToken, 250ms)) {
            return false;
        }
    }

    return false;
}

HfpToggleResult WindowsBackend::SetHandsFreeServiceEnabled(
    const QString &id, bool enabled, std::stop_token stopToken)
{
    if (stopToken.stop_requested()) {
        return HfpToggleResult::Failed;
    }

    const auto selectedContainerKey = NormalizeContainerId(id);
    if (selectedContainerKey.isEmpty()) {
        return HfpToggleResult::NoDevice;
    }

    const auto &api = GetBthPropsApi();
    if (!api.IsServiceControlReady()) {
        LOG(Warn, "Bthprops.cpl service control APIs unavailable.");
        return HfpToggleResult::Unsupported;
    }

    auto observation = _observation.load();
    if (!observation || NormalizeContainerId(observation->containerId) != selectedContainerKey ||
        !observation->bluetoothAddress.has_value())
    {
        observation = BuildContainerObservation(id, stopToken, true);
        if (!observation || !observation->bluetoothAddress.has_value()) {
            LOG(Warn, "Cannot toggle HFP service: no Bluetooth address resolved for container {}.",
                MaskDeviceId(id));
            return HfpToggleResult::NoDevice;
        }
    }

    const auto infoOpt = FindBluetoothDeviceInfo(*observation->bluetoothAddress);
    if (!infoOpt.has_value()) {
        LOG(Warn, "Cannot toggle HFP service: paired Bluetooth device not found for container {}.",
            MaskDeviceId(id));
        return HfpToggleResult::NoDevice;
    }

    DWORD count = 64;
    std::vector<GUID> services(count);
    const DWORD enumStatus = api.enumServices(nullptr, &*infoOpt, &count, services.data());
    if (enumStatus == ERROR_SUCCESS) {
        bool hfpInstalled = false;
        for (DWORD i = 0; i < count; ++i) {
            if (IsEqualGUID(services[i], kHandsfreeServiceUuid)) {
                hfpInstalled = true;
                break;
            }
        }
        if (hfpInstalled == enabled) {
            LOG(Info, "Hands-Free service already in desired state ({}) for container {}.",
                enabled ? "enabled" : "disabled", MaskDeviceId(id));
            return HfpToggleResult::Success;
        }
    }
    else {
        LOG(Warn, "BluetoothEnumerateInstalledServices returned {}. Proceeding with set state.",
            enumStatus);
    }

    const DWORD status =
        api.setServiceState(nullptr, &*infoOpt, &kHandsfreeServiceUuid, enabled ? 1u : 0u);
    if (status == ERROR_SUCCESS || status == ERROR_INVALID_PARAMETER ||
        status == static_cast<DWORD>(E_INVALIDARG))
    {
        LOG(Info, "Hands-Free service set to {} (status={}) for container {}.",
            enabled ? "enabled" : "disabled", status, MaskDeviceId(id));
        BuildContainerObservation(id, stopToken, true);
        return HfpToggleResult::Success;
    }

    if (status == ERROR_ACCESS_DENIED || status == static_cast<DWORD>(E_ACCESSDENIED)) {
        LOG(Warn, "BluetoothSetServiceState returned ACCESS_DENIED for container {}.",
            MaskDeviceId(id));
        return HfpToggleResult::AccessDenied;
    }

    LOG(Warn, "BluetoothSetServiceState failed (status={}) for container {}.", status,
        MaskDeviceId(id));
    return HfpToggleResult::Failed;
}

bool WindowsBackend::SetBootSleepLock(
    const QString &id, bool sleeping, bool keepHfpDisabled, std::stop_token stopToken)
{
    _keepHfpDisabled.store(keepHfpDisabled);
    if (stopToken.stop_requested()) {
        return false;
    }

    int changedCount = 0;
    const bool ok = SetContainerServicePnpNodesEnabled(
        id, !sleeping, !sleeping && !keepHfpDisabled, &changedCount);
    if (!sleeping && changedCount > 0 && !stopToken.stop_requested()) {
        BuildContainerObservation(id, stopToken, true);
    }
    return ok;
}

std::optional<uint64_t> WindowsBackend::ResolveBluetoothAddress(
    const QString &id, std::stop_token stopToken)
{
    if (stopToken.stop_requested()) {
        return std::nullopt;
    }
    const auto targetKey = NormalizeContainerId(id);
    if (targetKey.isEmpty()) {
        return std::nullopt;
    }
    if (const auto obs = _observation.load();
        obs && NormalizeContainerId(obs->containerId) == targetKey &&
        obs->bluetoothAddress.has_value() && *obs->bluetoothAddress != 0)
    {
        return obs->bluetoothAddress;
    }
    return ResolveBluetoothAddressFromPnp(id);
}

bool WindowsBackend::IsBluetoothLinkConnected(const QString &id, std::stop_token stopToken)
{
    if (stopToken.stop_requested()) {
        return false;
    }
    const auto targetKey = NormalizeContainerId(id);
    if (targetKey.isEmpty()) {
        return false;
    }
    std::optional<uint64_t> btAddress;
    if (const auto obs = _observation.load();
        obs && NormalizeContainerId(obs->containerId) == targetKey)
    {
        btAddress = obs->bluetoothAddress;
    }
    if (!btAddress.has_value()) {
        btAddress = ResolveBluetoothAddressFromPnp(id);
    }
    return btAddress.has_value() &&
           QueryBluetoothLinkConnected(*btAddress) == std::optional<bool>{true};
}

ULONG WindowsBackend::AddRef()
{
    return ++_refCount;
}

ULONG WindowsBackend::Release()
{
    const auto count = --_refCount;
    return count;
}

HRESULT WindowsBackend::QueryInterface(REFIID riid, void **object)
{
    if (object == nullptr) {
        return E_POINTER;
    }

    if (riid == __uuidof(IUnknown) || riid == __uuidof(IMMNotificationClient)) {
        *object = static_cast<IMMNotificationClient *>(this);
        AddRef();
        return S_OK;
    }

    *object = nullptr;
    return E_NOINTERFACE;
}

// Runs on an MMDevice notification thread. It must stay nonblocking and must not call back into
// the MMDevice API, so everything it needs was resolved beforehand and is updated in memory here.
HRESULT WindowsBackend::OnDeviceStateChanged(LPCWSTR deviceId, DWORD newState)
{
    if (deviceId == nullptr) {
        return S_OK;
    }

    const auto observation = _observation.load();
    const auto endpointId = QString::fromWCharArray(deviceId);
    if (!observation || !observation->endpointIds.contains(endpointId)) {
        return S_OK;
    }

    bool previousStereo = false;
    bool stereoActive = false;
    std::vector<std::pair<QString, EDataFlow>> flows;
    flows.reserve(observation->endpoints.size());
    for (const auto &ep : observation->endpoints) {
        flows.emplace_back(ep.id, ep.flow);
    }
    {
        std::lock_guard<std::mutex> lock{observation->stateMutex};
        previousStereo = ComputeStereoConnected(
            observation->stereoRenderEndpointIds, observation->activeStates, flows);
        observation->activeStates[endpointId] = (newState == DEVICE_STATE_ACTIVE);
        stereoActive = ComputeStereoConnected(
            observation->stereoRenderEndpointIds, observation->activeStates, flows);
    }

    if (stereoActive != previousStereo) {
        QueueEndpointState(observation->containerId, stereoActive);
    }
    return S_OK;
}

HRESULT WindowsBackend::OnDeviceAdded(LPCWSTR deviceId)
{
    Q_UNUSED(deviceId)
    return S_OK;
}

HRESULT WindowsBackend::OnDeviceRemoved(LPCWSTR deviceId)
{
    Q_UNUSED(deviceId)
    return S_OK;
}

HRESULT WindowsBackend::OnDefaultDeviceChanged(EDataFlow flow, ERole role, LPCWSTR defaultDeviceId)
{
    Q_UNUSED(flow)
    Q_UNUSED(role)
    Q_UNUSED(defaultDeviceId)
    return S_OK;
}

HRESULT WindowsBackend::OnPropertyValueChanged(LPCWSTR deviceId, const PROPERTYKEY key)
{
    Q_UNUSED(deviceId)
    Q_UNUSED(key)
    return S_OK;
}

void WindowsBackend::RegisterNotifications()
{
    _deviceEnumerator = CreateDeviceEnumerator();
    if (!_deviceEnumerator) {
        return;
    }

    const HRESULT result = _deviceEnumerator->RegisterEndpointNotificationCallback(this);
    if (FAILED(result)) {
        LOG(Warn, "RegisterEndpointNotificationCallback failed. HRESULT: {:#x}", result);
        _deviceEnumerator = nullptr;
    }
}

void WindowsBackend::UnregisterNotifications()
{
    if (!_deviceEnumerator) {
        return;
    }

    const HRESULT result = _deviceEnumerator->UnregisterEndpointNotificationCallback(this);
    if (FAILED(result)) {
        LOG(Warn, "UnregisterEndpointNotificationCallback failed. HRESULT: {:#x}", result);
    }
    _deviceEnumerator = nullptr;
}

void WindowsBackend::StartStateVerification(const QString &containerId, bool targetConnected)
{
    std::jthread previous;
    const auto canonicalId = CanonicalContainerId(containerId);
    const auto targetKey = NormalizeContainerId(containerId);
    if (targetKey.isEmpty()) {
        return;
    }

    {
        std::lock_guard<std::mutex> lock{_verifyMutex};
        _verifyThread.request_stop();
        previous = std::move(_verifyThread);
    }
    if (previous.joinable()) {
        previous.join();
    }

    std::lock_guard<std::mutex> lock{_verifyMutex};
    _verifyThread = std::jthread{[this, canonicalId, targetKey,
                                  targetConnected](std::stop_token stopToken) {
        using namespace std::chrono_literals;
        constexpr int kFastPhasePolls = 30;      // 30 * 200ms = 6.0s
        constexpr int kSlowPhasePolls = 78;      // 78 * 500ms = 39.0s (total 45.0s)
        constexpr int kMaxPolls = kFastPhasePolls + kSlowPhasePolls;
        constexpr int kEarlyLinkRetryPoll = 19;  // 4.0s
        constexpr int kSecondLinkRetryPoll = 39; // 10.5s
        constexpr int kA2dpRetryPoll = 62;       // 22.0s
        constexpr int kMaxRetries = 3;
        int retryCount = 0;

        for (int poll = 0; poll < kMaxPolls; ++poll) {
            const auto interval = (poll < kFastPhasePolls) ? 200ms : 500ms;
            if (!SleepCancellable(stopToken, interval)) {
                return;
            }

            const auto current = _observation.load();
            if (!current || NormalizeContainerId(current->containerId) != targetKey) {
                return;
            }

            const auto endpoints = EnumerateAudioEndpoints(stopToken);
            if (stopToken.stop_requested()) {
                return;
            }

            // Publish a fresh immutable endpoint set so OnDeviceStateChanged never races on
            // newly created IMMDevice ids discovered during Bluetooth profile negotiation.
            auto updated = std::make_shared<Observation>();
            updated->containerId = canonicalId;
            updated->deviceName = current->deviceName;
            updated->preferredRenderEndpointId = current->preferredRenderEndpointId;
            updated->stereoRenderEndpointIds = current->stereoRenderEndpointIds;
            updated->bluetoothAddress = current->bluetoothAddress;

            bool anyActive = false;
            std::vector<EndpointInfo> containerEndpoints;
            std::vector<std::pair<QString, EDataFlow>> flows;
            for (const auto &endpoint : endpoints) {
                if (NormalizeContainerId(endpoint.containerId) != targetKey) {
                    continue;
                }
                const bool active = (endpoint.state == DEVICE_STATE_ACTIVE);
                updated->endpoints.push_back({endpoint.id, endpoint.state, endpoint.flow});
                updated->endpointIds.insert(endpoint.id);
                updated->activeStates[endpoint.id] = active;
                flows.emplace_back(endpoint.id, endpoint.flow);
                containerEndpoints.push_back(endpoint);
                anyActive = anyActive || active;
            }

            // Classify any newly discovered eRender endpoint on the fly.
            if (!containerEndpoints.empty()) {
                ScopedComApartment apartment;
                if (auto enumerator = CreateDeviceEnumerator()) {
                    for (const auto &ep : containerEndpoints) {
                        if (stopToken.stop_requested()) {
                            return;
                        }
                        if (ep.flow != eRender ||
                            (ep.state != DEVICE_STATE_ACTIVE &&
                             ep.state != DEVICE_STATE_UNPLUGGED) ||
                            updated->stereoRenderEndpointIds.contains(ep.id))
                        {
                            continue;
                        }
                        QString filterId;
                        OS::Windows::Com::UniquePtr<IKsControl> ksControl;
                        if (SUCCEEDED(ResolveBtAudioFilter(
                                *enumerator.operator->(), ep.id, stopToken, filterId, ksControl)))
                        {
                            if (!updated->bluetoothAddress.has_value()) {
                                updated->bluetoothAddress =
                                    ExtractBluetoothAddressFromFilterId(filterId);
                            }
                            if (!IsHandsFreeFilter(filterId, ep.friendlyName)) {
                                updated->stereoRenderEndpointIds.insert(ep.id);
                                if (IsStereoA2dpFilter(filterId) ||
                                    updated->preferredRenderEndpointId.isEmpty())
                                {
                                    updated->preferredRenderEndpointId = ep.id;
                                }
                            }
                        }
                    }
                }
            }

            const bool stereoActive = ComputeStereoConnected(
                updated->stereoRenderEndpointIds, updated->activeStates, flows);
            _observation.store(updated);

            if (targetConnected) {
                if (stereoActive) {
                    QString activeRenderId;
                    if (!updated->preferredRenderEndpointId.isEmpty()) {
                        if (const auto iter =
                                updated->activeStates.find(updated->preferredRenderEndpointId);
                            iter != updated->activeStates.end() && iter->second)
                        {
                            activeRenderId = updated->preferredRenderEndpointId;
                        }
                    }
                    if (activeRenderId.isEmpty()) {
                        for (const auto &epId : updated->stereoRenderEndpointIds) {
                            if (const auto iter = updated->activeStates.find(epId);
                                iter != updated->activeStates.end() && iter->second)
                            {
                                activeRenderId = epId;
                                break;
                            }
                        }
                    }
                    if (activeRenderId.isEmpty()) {
                        for (const auto &ep : updated->endpoints) {
                            if (ep.flow == eRender && ep.state == DEVICE_STATE_ACTIVE) {
                                activeRenderId = ep.id;
                                break;
                            }
                        }
                    }

                    if (!activeRenderId.isEmpty()) {
                        ScopedComApartment apartment;
                        if (auto enumerator = CreateDeviceEnumerator()) {
                            for (int attempt = 0; attempt < 4; ++attempt) {
                                if (stopToken.stop_requested()) {
                                    return;
                                }
                                if (RouteDefaultPlaybackToEndpoint(
                                        *enumerator.operator->(), activeRenderId))
                                {
                                    break;
                                }
                                if (attempt + 1 < 4 && !SleepCancellable(stopToken, 200ms)) {
                                    return;
                                }
                            }
                        }
                    }

                    LOG(Info,
                        "State verification observed stereo A2DP active for container {}.",
                        MaskDeviceId(canonicalId));
                    QueueEndpointState(canonicalId, true);
                    return;
                }

                if (retryCount < kMaxRetries &&
                    (poll == kEarlyLinkRetryPoll || poll == kSecondLinkRetryPoll ||
                     poll == kA2dpRetryPoll))
                {
                    const auto linkState = updated->bluetoothAddress.has_value()
                                               ? QueryBluetoothLinkConnected(
                                                     *updated->bluetoothAddress)
                                               : std::nullopt;
                    const bool shouldRetry =
                        (poll == kEarlyLinkRetryPoll && linkState != std::optional<bool>{true}) ||
                        (poll == kSecondLinkRetryPoll && linkState == std::optional<bool>{false}) ||
                        (poll == kA2dpRetryPoll);
                    if (shouldRetry) {
                        ++retryCount;
                        LOG(Warn,
                            "Stereo A2DP not ready at poll {} (retry {}/{}, linkState={}); "
                            "sending bounded KS reconnect retry for container {}.",
                            poll, retryCount, kMaxRetries,
                            linkState.has_value() ? (*linkState ? "up" : "down") : "unknown",
                            MaskDeviceId(canonicalId));
                        bool sent = false;
                        if (!updated->preferredRenderEndpointId.isEmpty()) {
                            ScopedComApartment apartment;
                            if (auto enumerator = CreateDeviceEnumerator()) {
                                QString filterId;
                                OS::Windows::Com::UniquePtr<IKsControl> ksControl;
                                if (SUCCEEDED(ResolveBtAudioFilter(
                                        *enumerator.operator->(),
                                        updated->preferredRenderEndpointId, stopToken, filterId,
                                        ksControl)))
                                {
                                    sent = SUCCEEDED(SendBtAudioProperty(
                                        *ksControl.operator->(), KSPROPERTY_ONESHOT_RECONNECT,
                                        updated->preferredRenderEndpointId, "reconnect-retry"));
                                }
                            }
                        }
                        if (!sent && !stopToken.stop_requested()) {
                            SendContainerBtAudioProperty(
                                canonicalId, KSPROPERTY_ONESHOT_RECONNECT, "reconnect-retry",
                                containerEndpoints, stopToken);
                        }
                    }
                }
            }
            else {
                const auto linkState = updated->bluetoothAddress.has_value()
                                           ? QueryBluetoothLinkConnected(*updated->bluetoothAddress)
                                           : std::nullopt;
                if (!anyActive && linkState != std::optional<bool>{true}) {
                    LOG(Info,
                        "State verification observed target state false for container {}.",
                        MaskDeviceId(canonicalId));
                    QueueEndpointState(canonicalId, false);
                    return;
                }
            }
        }
    }};
}

void WindowsBackend::StopStateVerification()
{
    std::jthread threadToJoin;
    {
        std::lock_guard<std::mutex> lock{_verifyMutex};
        _verifyThread.request_stop();
        threadToJoin = std::move(_verifyThread);
    }
    if (threadToJoin.joinable()) {
        threadToJoin.join();
    }
}

void WindowsBackend::QueueEndpointState(const QString &containerId, bool connected)
{
    // `_controllerMutex` is only ever held for a pointer copy and the queued post, neither of which
    // can block, so taking it here cannot stall the notification thread. It is what keeps
    // `~Controller` from detaching between the null check and the post; the Controller clears
    // itself before it starts tearing down, and Qt drops queued metacalls for a destroyed object.
    std::lock_guard<std::mutex> lock{_controllerMutex};
    if (_controller == nullptr) {
        return;
    }

    QMetaObject::invokeMethod(
        _controller,
        [controller = _controller, containerId, connected]() {
            controller->OnEndpointStateChanged(containerId, connected);
        },
        Qt::QueuedConnection);
}

} // namespace Core::QuickConnect
