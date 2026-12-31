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

#include "Application.h"

#include <QGuiApplication>
#include <QMessageBox>
#include <QSessionManager>
#include <QStyleFactory>
#include <QTimer>

#include <Config.h>
#include "Logger.h"
#include "Error.h"
#include "Utils.h"
#include "Gui/Utils.h"
#include "Gui/MainWindow.h"
#include "Gui/TaskbarStatus.h"
#include "Gui/TrayIcon.h"
#include "Gui/Theme.h"
#include "Core/AirPods.h"
#include "Core/AutoStart.h"
#include "Core/Bluetooth.h"
#include "Core/GlobalMedia.h"
#include "Core/LowAudioLatency.h"
#include "Core/QuickConnect.h"
#include "Core/PlaybackMonitor.h"
#if defined APD_OS_WIN
    #include "Core/QuickConnect_win.h"
#endif
#include "Core/Settings.h"
#include "Core/Update.h"

namespace {

Gui::Theme::Mode ToThemeMode(Core::Settings::AppearanceMode mode)
{
    switch (mode) {
    case Core::Settings::AppearanceMode::System:
        return Gui::Theme::Mode::System;
    case Core::Settings::AppearanceMode::Light:
        return Gui::Theme::Mode::Light;
    case Core::Settings::AppearanceMode::Dark:
        return Gui::Theme::Mode::Dark;
    }
    return Gui::Theme::Mode::System;
}

} // namespace

ApdApplication::~ApdApplication()
{
    _manualDisconnectPauseThread.request_stop();
    if (_manualDisconnectPauseThread.joinable()) {
        _manualDisconnectPauseThread.join();
    }
    _autoBindThread.request_stop();
    if (_autoBindThread.joinable()) {
        _autoBindThread.join();
    }
    removeNativeEventFilter(this);
    Core::Settings::SetApplyObserver(nullptr);
    if (_translator) {
        removeTranslator(_translator.get());
    }
}

void ApdApplication::PreConstruction()
{
    QGuiApplication::setHighDpiScaleFactorRoundingPolicy(
        Qt::HighDpiScaleFactorRoundingPolicy::PassThrough);
}

void ApdApplication::InitSettings(Core::Settings::LoadResult loadResult)
{
    const auto result = loadResult;

    switch (result) {
    case Core::Settings::LoadResult::AbiIncompatible:
        QMessageBox::information(
            nullptr, Config::ProgramName,
            tr("Settings format has changed a bit and needs to be reconfigured."));
        [[fallthrough]];

    case Core::Settings::LoadResult::NoAbiField:
        FirstTimeUse();
        break;

    case Core::Settings::LoadResult::Successful:
        break;

    default:
        FatalError(std::format("Unhandled LoadResult: '{}'", Helper::ToUnderlying(result)), true);
    }

    Core::Settings::Apply();
}

void ApdApplication::FirstTimeUse()
{
    const auto &constMetaFields = Core::Settings::GetConstMetaFields();

    QMessageBox::information(
        nullptr, Config::ProgramName,
        tr("Hello, welcome to %1!\n"
           "\n"
           "This seems to be your first time using this program.\n"
           "Let's configure something together.")
            .arg(Config::ProgramName));

    auto current = Core::Settings::GetCurrent();

    // Auto run
    //
    current.auto_run =
        QMessageBox::question(
            nullptr, Config::ProgramName,
            tr("Do you want this program to launch when the system starts?\n"
               "\n"
               "If you frequently use AirPods with this computer, it is recommended that you click "
               "\"Yes\"."),
            QMessageBox::Yes | QMessageBox::No, QMessageBox::Yes) == QMessageBox::Yes;

    // Low audio latency
    //
    current.low_audio_latency =
        QMessageBox::question(
            nullptr, Config::ProgramName,
            tr("Do you want to enable the \"low audio latency\" feature?\n"
               "\n%1")
                .arg(constMetaFields.low_audio_latency.Description()),
            QMessageBox::Yes | QMessageBox::No, QMessageBox::No) == QMessageBox::Yes;

    Core::Settings::Save(std::move(current));

    QMessageBox::information(
        nullptr, Config::ProgramName,
        tr("Great! Everything is ready!\n"
           "\n"
           "Enjoy it all."));

    _trayIcon->ShowMessage(
        tr("You can find me in the system tray"),
        tr("Click the icon to view battery information, right-click to "
           "customize settings or quit."));
}

ApdApplication::ApdApplication(int argc, char *argv[]) : SingleApplication{argc, argv} {}

bool ApdApplication::Prepare(int argc, char *argv[])
{
    Error::Initialize();

    const auto &opts = _launchOptsMgr.Parse(argc, argv);

    Logger::Initialize(opts.enableTrace);

    LOG(Info, "Launched. Version: '{}'", Config::Version::String);
#if defined APD_BUILD_GIT_HASH
    LOG(Info, "Build git hash: '{}'", APD_BUILD_GIT_HASH);
#endif
#if defined APD_DEBUG
    LOG(Info, "Build configuration: Debug");
#else
    LOG(Info, "Build configuration: Not Debug");
#endif

    LOG(Info, "Opts: {}", opts);

    Logger::CleanUpOldLogFiles();

    if (!Gui::RegisterAnimationResources()) {
        LOG(Warn, "Animations.rcc could not be loaded. The popup will show no device picture.");
    }

    // Fusion is fully palette-driven, which is what makes light/dark theming and the Fluent
    // stylesheet consistent across every control. It must be set before any widget exists.
    setStyle(QStyleFactory::create("Fusion"));

    setFont(Gui::Theme::ApplicationFont(QLocale{}));
    setWindowIcon(QIcon{Config::QrcIconSvg});
    setQuitOnLastWindowClosed(false);

    connect(this, &ApdApplication::SetTranslatorSafely, this, &ApdApplication::SetTranslator);

#if defined APD_OS_WIN
    Core::OS::Windows::Winrt::Initialize();
#endif

    // pre-load for InitTranslator
    const auto settingsLoadResult = Core::Settings::Load();

    // Apply the saved appearance before constructing any visible widget. System mode keeps
    // following Windows changes; explicit light/dark modes only override the surface brightness.
    auto &theme = Gui::Theme::Manager::Instance();
    theme.SetMode(ToThemeMode(Core::Settings::GetCurrent().appearance_mode));
    theme.ApplyToApplication();

    InitTranslator();

#if defined APD_OS_WIN
    _quickConnectBackend = std::make_shared<Core::QuickConnect::WindowsBackend>();
#else
    _quickConnectBackend = std::make_shared<Core::QuickConnect::NullBackend>();
#endif
    _quickConnect = std::make_unique<Core::QuickConnect::Controller>(_quickConnectBackend);
    _quickConnect->SetBootSleepLockEnabled(!Core::Settings::GetCurrent().auto_connect_on_startup);
    _quickConnect->SetKeepHfpDisabled(Core::Settings::GetCurrent().fast_stereo_connect);
    _playbackMonitor = std::make_unique<Core::GlobalMedia::PlaybackMonitor>();
    connect(
        _playbackMonitor.get(), &Core::GlobalMedia::PlaybackMonitor::PlaybackChanged,
        _quickConnect.get(), &Core::QuickConnect::Controller::OnPlaybackStateChanged);

    _trayIcon = std::make_unique<Gui::TrayIcon>(
        [this] { return GetCurrentLoadedLocaleIndex(); }, *_quickConnect);
    _taskbarStatus = std::make_unique<Gui::TaskbarStatus>();
    _mainWindow = std::make_unique<Gui::MainWindow>();
    _mainWindow->StartUpdateChecks();
    _lowAudioLatencyController = std::make_unique<Core::LowAudioLatency::Controller>();
    _autoStartService = Core::AutoStart::CreateAutoStartService();
    _airPodsManager = std::make_unique<Core::AirPods::Manager>(this);

    qRegisterMetaType<Core::AirPods::State>("Core::AirPods::State");
    qRegisterMetaType<Core::QuickConnect::ConnectionState>(
        "Core::QuickConnect::ConnectionState");
    qRegisterMetaType<Core::QuickConnect::Outcome>("Core::QuickConnect::Outcome");
    qRegisterMetaType<Core::QuickConnect::HfpToggleResult>("Core::QuickConnect::HfpToggleResult");

    ConnectGuiComponents();
    ConnectAirPodsManager();

    connect(
        this, &QGuiApplication::commitDataRequest, this,
        [this](QSessionManager &) { HandleSystemPowerDown(); }, Qt::DirectConnection);

    installNativeEventFilter(this);

    Core::Settings::SetApplyObserver(this);

    _mainWindow->Unavailable();
    _trayIcon->Unavailable();
    _taskbarStatus->Unavailable();

    InitSettings(settingsLoadResult);

    return true;
}

void ApdApplication::ConnectAirPodsManager()
{
    auto *manager = _airPodsManager.get();
    auto *mainWindow = _mainWindow.get();

    connect(
        manager, &Core::AirPods::Manager::BoundDeviceUnavailable, this,
        [] {
            auto settings = Core::Settings::ModifiableAccess();
            settings->device_address = 0;
        },
        Qt::QueuedConnection);
    connect(
        manager, &Core::AirPods::Manager::StateUpdated, mainWindow, &Gui::MainWindow::UpdateState);
    connect(
        manager, &Core::AirPods::Manager::StateUpdated, _trayIcon.get(),
        &Gui::TrayIcon::UpdateState);
    connect(
        manager, &Core::AirPods::Manager::StateUpdated, _taskbarStatus.get(),
        &Gui::TaskbarStatus::UpdateState);
    connect(
        manager, &Core::AirPods::Manager::Disconnected, mainWindow, &Gui::MainWindow::Disconnect);
    connect(
        manager, &Core::AirPods::Manager::Disconnected, _trayIcon.get(),
        &Gui::TrayIcon::Disconnect);
    connect(
        manager, &Core::AirPods::Manager::Disconnected, _taskbarStatus.get(),
        &Gui::TaskbarStatus::Disconnect);
    connect(
        manager, &Core::AirPods::Manager::ScannerAvailabilityChanged, mainWindow,
        [this, mainWindow](bool available) {
            if (available) {
                mainWindow->Available();
                _trayIcon->Disconnect();
                _taskbarStatus->Disconnect();
            }
            else {
                mainWindow->Unavailable();
                _trayIcon->Unavailable();
                _taskbarStatus->Unavailable();
            }
        });
    connect(
        _quickConnect.get(), &Core::QuickConnect::Controller::ManualDisconnectRequested, this,
        [this, manager, mainWindow] {
            PauseMediaForManualDisconnect();
            manager->OnManualDisconnectRequested();
            mainWindow->Disconnect();
            _taskbarStatus->Disconnect();
        });
    connect(
        _quickConnect.get(), &Core::QuickConnect::Controller::ConnectionStateChanged, this,
        [this, manager, mainWindow](
            Core::QuickConnect::ConnectionState state, const QString &) {
            if (state == Core::QuickConnect::ConnectionState::Connected) {
                manager->SetEarDetectionSuppressed(false);
            }
            else if (state == Core::QuickConnect::ConnectionState::Disconnected) {
                mainWindow->Disconnect();
                _taskbarStatus->Disconnect();
            }
        });
    connect(
        manager, &Core::AirPods::Manager::DeviceConnectionChanged, _lowAudioLatencyController.get(),
        &Core::LowAudioLatency::Controller::SetDeviceConnectedSafely);
    connect(manager, &Core::AirPods::Manager::LidToggled, mainWindow, [mainWindow](bool opened) {
        if (opened) {
            if (Core::Settings::GetCurrent().popup_on_lid_open) {
                emit mainWindow->ShowWithoutActivatingSafely();
            }
        }
        else {
            emit mainWindow->HideSafely();
        }
    });
}

void ApdApplication::ConnectGuiComponents()
{
    connect(
        _trayIcon.get(), &Gui::TrayIcon::ShowMainWindowRequested, _mainWindow.get(),
        &Gui::MainWindow::Show);
    connect(
        _trayIcon.get(), &Gui::TrayIcon::UserUpdateRequested, _mainWindow.get(),
        &Gui::MainWindow::AskUserUpdate);
    connect(
        _trayIcon.get(), &Gui::TrayIcon::ToolTipChanged, _taskbarStatus.get(),
        &Gui::TaskbarStatus::SetToolTip);

    connect(
        _taskbarStatus.get(), &Gui::TaskbarStatus::ShowMainWindowRequested, _mainWindow.get(),
        &Gui::MainWindow::Show);
    connect(
        _taskbarStatus.get(), &Gui::TaskbarStatus::ShowTrayMenuRequested, _trayIcon.get(),
        &Gui::TrayIcon::ShowContextMenu);

    connect(
        _mainWindow.get(), &Gui::MainWindow::SilentUpdateAvailable, _trayIcon.get(),
        &Gui::TrayIcon::VersionUpdateAvailable);
}

int ApdApplication::Run()
{
    _airPodsManager->StartScanner();
    if (Core::Settings::GetCurrent().auto_connect_on_startup) {
        QTimer::singleShot(1500, _quickConnect.get(), [controller = _quickConnect.get()] {
            if (Core::Settings::GetCurrent().auto_connect_on_startup) {
                controller->RequestStartup();
            }
        });
    }
    else {
        bool isBootLaunch = _launchOptsMgr.GetOpts().autoStart;
#if defined APD_OS_WIN
        isBootLaunch = isBootLaunch || (GetTickCount64() < 180'000ULL);
#endif
        if (isBootLaunch) {
            _quickConnect->ArmBootDisconnectGuard(
                std::chrono::milliseconds{30'000},
                [probe = Core::GlobalMedia::CreatePlaybackProbe()] {
                    return probe() == std::optional<bool>{true};
                });
        }
    }
    return exec();
}

void ApdApplication::SetTranslator(const QLocale &locale)
{
    const auto localeName = locale.name();

    LOG(Info, "SetTranslator() locale: {}", localeName);

    if (locale.language() == QLocale::C) {
        LOG(Warn, "Try to set a possibly invalid locale name '{}', ignore", localeName);
        return;
    }

    const auto &availableLocales = Utils::AvailableLocales();

    int index = -1;
    for (int i = 0; i < availableLocales.size(); ++i) {
        if (availableLocales.at(i).name() == localeName) {
            index = i;
            break;
        }
    }

    if (index == -1) {
        LOG(Warn, "Try to set a untranslated language. locale name '{}', ignore", localeName);
        return;
    }

    if (_currentLoadedLocaleIndex == index) {
        Gui::Theme::ApplyApplicationTypography(locale);
        LOG(Warn, "Try to set a same locale name '{}', ignore", localeName);
        return;
    }

    std::unique_ptr<QTranslator> translator;
    if (index != 0) {
        QDir translationFolder = QCoreApplication::applicationDirPath();
        translationFolder.cd("translations");

        translator = std::make_unique<QTranslator>();
        if (!translator->load(locale, "apd", "_", translationFolder.absolutePath())) {
            LOG(Warn, "Failed to load translation for locale '{}', keep current language",
                localeName);
            return;
        }
    }

    Gui::Theme::ApplyApplicationTypography(locale);

    if (_translator) {
        removeTranslator(_translator.get());
    }
    if (translator) {
        installTranslator(translator.get());
    }
    _translator = std::move(translator);

    _currentLoadedLocaleIndex = index;
}

void ApdApplication::InitTranslator()
{
    LOG(Info, "currentLocale: {}", QLocale{}.name());

    const auto &localeFromSettings = Core::Settings::GetCurrent().language_locale;

    LOG(Info, "Locale from settings: '{}'", localeFromSettings);

    SetTranslator(localeFromSettings.isEmpty() ? QLocale{} : QLocale{localeFromSettings});
}

void ApdApplication::QuitSafely()
{
    Utils::Qt::QuitApplicationSafely();
}

void ApdApplication::HandleSystemPowerDown(void *nativeHwnd)
{
    const auto now = std::chrono::steady_clock::now();
    if (_lastPowerDownGuardTime != std::chrono::steady_clock::time_point{} &&
        now - _lastPowerDownGuardTime < std::chrono::seconds{3})
    {
        return;
    }
    _lastPowerDownGuardTime = now;

    if (!Core::Settings::GetCurrent().auto_connect_on_startup && _quickConnect) {
#if defined APD_OS_WIN
        struct ShutdownBlockGuard {
            HWND hwnd{};
            explicit ShutdownBlockGuard(void *raw) : hwnd{static_cast<HWND>(raw)}
            {
                if (hwnd != nullptr) {
                    ShutdownBlockReasonCreate(hwnd, L"Disconnecting AirPods...");
                }
            }
            ~ShutdownBlockGuard()
            {
                if (hwnd != nullptr) {
                    ShutdownBlockReasonDestroy(hwnd);
                }
            }
        } guard{nativeHwnd};
#else
        Q_UNUSED(nativeHwnd)
#endif
        LOG(Info, "System shutdown/suspend detected; running pre-shutdown sleep lock.");
        _quickConnect->DisconnectForShutdown();
    }
}

void ApdApplication::HandleSystemPowerResume()
{
    const auto now = std::chrono::steady_clock::now();
    if (_lastPowerResumeTime != std::chrono::steady_clock::time_point{} &&
        now - _lastPowerResumeTime < std::chrono::seconds{3})
    {
        return;
    }
    _lastPowerResumeTime = now;

    if (!_quickConnect) {
        return;
    }

    if (Core::Settings::GetCurrent().auto_connect_on_startup) {
        LOG(Info, "System resume detected; scheduling silent auto-connect.");
        QTimer::singleShot(1500, _quickConnect.get(), [controller = _quickConnect.get()] {
            if (Core::Settings::GetCurrent().auto_connect_on_startup) {
                controller->RequestStartup();
            }
        });
    }
    else {
        LOG(Info, "System resume detected; arming boot disconnect guard and syncing state.");
        _quickConnect->ArmBootDisconnectGuard(
            std::chrono::milliseconds{30'000},
            [probe = Core::GlobalMedia::CreatePlaybackProbe()] {
                return probe() == std::optional<bool>{true};
            });
        _quickConnect->SyncDeviceState();
    }
}

bool ApdApplication::nativeEventFilter(const QByteArray &eventType, void *message, qintptr *result)
{
    Q_UNUSED(result)
#if defined APD_OS_WIN
    #ifndef PBT_APMSUSPEND
        #define PBT_APMSUSPEND 0x0004
    #endif
    #ifndef PBT_APMRESUMESUSPEND
        #define PBT_APMRESUMESUSPEND 0x0007
    #endif
    #ifndef PBT_APMRESUMEAUTOMATIC
        #define PBT_APMRESUMEAUTOMATIC 0x0012
    #endif
    if (message != nullptr &&
        (eventType == "windows_generic_MSG" || eventType == "windows_dispatcher_MSG"))
    {
        const auto *msg = static_cast<const MSG *>(message);
        if (msg->message == WM_QUERYENDSESSION ||
            (msg->message == WM_ENDSESSION && msg->wParam != FALSE) ||
            (msg->message == WM_POWERBROADCAST && msg->wParam == PBT_APMSUSPEND))
        {
            HandleSystemPowerDown(msg->message == WM_POWERBROADCAST ? nullptr : msg->hwnd);
        }
        else if (
            msg->message == WM_POWERBROADCAST &&
            (msg->wParam == PBT_APMRESUMEAUTOMATIC || msg->wParam == PBT_APMRESUMESUSPEND))
        {
            HandleSystemPowerResume();
        }
    }
#else
    Q_UNUSED(eventType)
    Q_UNUSED(message)
#endif
    return false;
}

void ApdApplication::OnLanguageLocaleChanged(const QLocale &locale)
{
    emit SetTranslatorSafely(locale);
}

void ApdApplication::OnAppearanceModeChanged(Core::Settings::AppearanceMode mode)
{
    Gui::Theme::Manager::Instance().SetMode(ToThemeMode(mode));
}

void ApdApplication::OnAutoRunChanged(bool enable)
{
    _autoStartService->SetEnabled(enable);
}

void ApdApplication::OnLowAudioLatencyChanged(bool enable)
{
    _lowAudioLatencyController->ControlSafely(enable);
    _trayIcon->OnLowAudioLatencyChangedSafely(enable);
}

void ApdApplication::OnAutomaticEarDetectionChanged(bool enable)
{
    _airPodsManager->OnAutomaticEarDetectionChanged(enable);
}

void ApdApplication::OnPauseOnSingleEarChanged(bool enable)
{
    _airPodsManager->OnPauseOnSingleEarChanged(enable);
}

void ApdApplication::OnRssiMinChanged(int16_t rssiMin)
{
    _airPodsManager->OnRssiMinChanged(rssiMin);
}

void ApdApplication::OnDeviceAddressChanged(uint64_t address)
{
    if (address == 0) {
        emit _mainWindow->UnbindSafely();
        _trayIcon->Unbind();
    }
    else {
        emit _mainWindow->BindSafely();
        _trayIcon->Disconnect();
        _taskbarStatus->Disconnect();
    }

    // Queued rather than direct: this observer runs from `~ModifiableSafeAccessor`, which still
    // holds the settings mutex until it finishes. `OnBoundDeviceAddressChanged` joins the device
    // lookup thread, and `request_stop()` cannot interrupt the WinRT enumeration it is blocked
    // on, so calling it here would hold the settings mutex for the length of that enumeration
    // and stall every other thread touching settings.
    QMetaObject::invokeMethod(
        _airPodsManager.get(),
        [manager = _airPodsManager.get(), address] {
            manager->OnBoundDeviceAddressChanged(address);
        },
        Qt::QueuedConnection);
}

void ApdApplication::OnTrayIconBatteryChanged(Core::Settings::TrayIconBatteryBehavior behavior)
{
    emit _trayIcon->OnTrayIconBatteryChangedSafely(behavior);
}

void ApdApplication::OnTrayQuickConnectEnabledChanged(bool enable)
{
    _quickConnect->SetEnabled(enable);
}

void ApdApplication::OnTrayQuickConnectDeviceChanged(const QString &deviceId)
{
    _quickConnect->SetDeviceId(deviceId);
    QMetaObject::invokeMethod(
        _quickConnect.get(),
        [controller = _quickConnect.get()] { controller->SyncDeviceState(); },
        Qt::QueuedConnection);
    // Queued rather than direct: this observer runs while the settings mutex is held.
    QMetaObject::invokeMethod(
        this, [this, deviceId] { TryAutoBindAirPodsFromQuickConnect(deviceId); },
        Qt::QueuedConnection);
}

void ApdApplication::PauseMediaForManualDisconnect()
{
    if (_manualDisconnectPauseThread.joinable()) {
        _manualDisconnectPauseThread.join();
    }

    // Run off the GUI STA thread so WinRT SMTC .get() calls never block or deadlock.
    _manualDisconnectPauseThread = std::jthread{[] {
#if defined APD_OS_WIN
        Core::OS::Windows::Winrt::Initialize();
#endif
        LOG(Info, "Manual disconnect requested: pausing active media.");
        Core::GlobalMedia::PauseWithoutResume();
    }};
}

void ApdApplication::TryAutoBindAirPodsFromQuickConnect(const QString &deviceId)
{
    if (deviceId.isEmpty() || !_quickConnectBackend ||
        Core::Settings::GetCurrent().device_address != 0)
    {
        return;
    }

    _autoBindThread.request_stop();
    if (_autoBindThread.joinable()) {
        _autoBindThread.join();
    }

    _autoBindThread = std::jthread{[this, backend = _quickConnectBackend,
                                    deviceId](std::stop_token stopToken) {
#if defined APD_OS_WIN
        Core::OS::Windows::Winrt::Initialize();
#endif
        const auto addressOpt = backend->ResolveBluetoothAddress(deviceId, stopToken);
        if (stopToken.stop_requested() || !addressOpt.has_value() || *addressOpt == 0) {
            return;
        }

        const auto device = Core::Bluetooth::DeviceManager::FindDevice(*addressOpt);
        if (stopToken.stop_requested() || !device.has_value()) {
            return;
        }

        if (device->GetVendorId() != Core::AppleCP::VendorId ||
            Core::AppleCP::AirPods::GetModel(device->GetProductId()) ==
                Core::AirPods::Model::Unknown)
        {
            return;
        }

        QMetaObject::invokeMethod(
            this,
            [address = *addressOpt] {
                if (Core::Settings::GetCurrent().device_address == 0) {
                    LOG(Info,
                        "Auto-bound AirPods BLE address from Quick Connect selection.");
                    Core::Settings::ModifiableAccess()->device_address = address;
                }
            },
            Qt::QueuedConnection);
    }};
}

void ApdApplication::OnAudioAutoConnectEnabledChanged(bool enable)
{
    _quickConnect->SetAudioAutoConnectEnabled(enable);
    _playbackMonitor->SetEnabled(enable);
}

void ApdApplication::OnAutoConnectOnStartupChanged(bool enable)
{
    if (!_quickConnect) {
        return;
    }
    _quickConnect->SetBootSleepLockEnabled(!enable);
    if (enable) {
        _quickConnect->DisarmBootDisconnectGuard();
    }
}

void ApdApplication::OnTaskbarBatteryChanged(Core::Settings::TaskbarStatusBehavior behavior)
{
    emit _taskbarStatus->OnSettingsChangedSafely(behavior);
}
