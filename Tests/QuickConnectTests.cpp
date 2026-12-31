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

#include <QtTest>

#include <atomic>
#include <chrono>
#include <future>
#include <cmath>
#include <memory>
#include <mutex>

#include <QDataStream>
#include <QFile>
#include <QProcess>
#include <QProcessEnvironment>
#include <QTemporaryDir>

#include "Source/Core/QuickConnect.h"
#include "Source/Core/PlaybackMonitor.h"
#include "Source/Gui/TrayActivation.h"

using namespace std::chrono_literals;

namespace {

using Core::QuickConnect::ConnectionState;
using Core::QuickConnect::Controller;
using Core::QuickConnect::Device;
using Core::QuickConnect::HfpToggleResult;
using Core::QuickConnect::Outcome;

// Short enough to keep the suite fast, long enough that a queued completion always lands first.
constexpr auto kTestResolveTimeout = 250ms;

class FakeBackend final : public Core::QuickConnect::Backend
{
public:
    std::vector<Device> devices{{"{A}", "AirPods", false}};
    Controller *controller{};
    std::atomic<int> listCalls{};
    std::atomic<int> reconnectCalls{};
    std::atomic<int> disconnectCalls{};
    std::atomic<int> ensureDefaultOutputCalls{};
    std::atomic<int> hfpCalls{};
    std::atomic<int> lastHfpEnabled{-1};
    HfpToggleResult hfpResult{HfpToggleResult::Success};
    std::atomic<int> sleepLockCalls{};
    std::atomic<int> lastSleepLockSleeping{-1};
    std::atomic<int> lastSleepLockKeepHfp{-1};
    std::atomic<bool> linkConnected{false};
    mutable std::mutex sleepLockMutex;
    QString lastSleepLockDeviceId;
    std::atomic<int> observeCalls{};
    std::atomic<int> setControllerCalls{};
    std::atomic<int> stopObservingCalls{};

    void SetController(Controller *value) override
    {
        controller = value;
        ++setControllerCalls;
    }

    std::vector<Device> ListDevices(std::stop_token) override
    {
        ++listCalls;
        return devices;
    }

    bool RequestReconnect(const QString &id, std::stop_token) override
    {
        ++reconnectCalls;
        return id == "{A}";
    }

    bool RequestDisconnect(const QString &id, std::stop_token) override
    {
        ++disconnectCalls;
        return id == "{A}";
    }

    bool EnsureDefaultAudioOutput(const QString &id, std::stop_token) override
    {
        ++ensureDefaultOutputCalls;
        return id == "{A}";
    }

    HfpToggleResult
    SetHandsFreeServiceEnabled(const QString &, bool enabled, std::stop_token) override
    {
        ++hfpCalls;
        lastHfpEnabled = enabled ? 1 : 0;
        return hfpResult;
    }

    bool SetBootSleepLock(
        const QString &id, bool sleeping, bool keepHfpDisabled, std::stop_token) override
    {
        {
            std::lock_guard<std::mutex> lock{sleepLockMutex};
            lastSleepLockDeviceId = id;
        }
        lastSleepLockSleeping = sleeping ? 1 : 0;
        lastSleepLockKeepHfp = keepHfpDisabled ? 1 : 0;
        ++sleepLockCalls;
        return true;
    }

    bool IsBluetoothLinkConnected(const QString &, std::stop_token) override
    {
        return linkConnected.load();
    }

    void ObserveDevice(const QString &, std::stop_token) override
    {
        ++observeCalls;
    }

    void StopObserving() override
    {
        ++stopObservingCalls;
    }
};

// Blocks inside ListDevices until released, so a test can prove the GUI thread was never in there.
class BlockingBackend final : public Core::QuickConnect::Backend
{
public:
    std::promise<void> entered;
    bool connected{};

    std::vector<Device> ListDevices(std::stop_token stopToken) override
    {
        std::stop_callback cancel{stopToken, [this] { Unblock(); }};
        entered.set_value();
        _release.wait();
        return {{"{A}", "AirPods", connected}};
    }

    bool RequestReconnect(const QString &, std::stop_token) override
    {
        return false;
    }

    bool RequestDisconnect(const QString &, std::stop_token) override
    {
        return false;
    }

    void Unblock()
    {
        std::call_once(_releaseOnce, [this] { _releasePromise.set_value(); });
    }

private:
    std::promise<void> _releasePromise;
    std::shared_future<void> _release{_releasePromise.get_future()};
    std::once_flag _releaseOnce;
};

class FastPathBackend final : public Core::QuickConnect::Backend
{
public:
    bool connected{false};
    std::atomic<int> listCalls{};
    std::atomic<int> findCalls{};
    std::atomic<int> reconnectCalls{};
    std::atomic<int> disconnectCalls{};
    std::atomic<int> ensureDefaultOutputCalls{};
    std::atomic<int> observeCalls{};

    std::vector<Device> ListDevices(std::stop_token) override
    {
        ++listCalls;
        return {{"{A}", "AirPods", connected}};
    }

    std::optional<Device> FindDevice(const QString &id, std::stop_token) override
    {
        ++findCalls;
        if (id != "{A}") {
            return std::nullopt;
        }
        return Device{"{A}", "AirPods", connected};
    }

    bool RequestReconnect(const QString &id, std::stop_token) override
    {
        ++reconnectCalls;
        return id == "{A}";
    }

    bool RequestDisconnect(const QString &id, std::stop_token) override
    {
        ++disconnectCalls;
        return id == "{A}";
    }

    bool EnsureDefaultAudioOutput(const QString &id, std::stop_token) override
    {
        ++ensureDefaultOutputCalls;
        return id == "{A}";
    }

    void ObserveDevice(const QString &, std::stop_token) override
    {
        ++observeCalls;
    }
};

class BackendUnblockGuard final
{
public:
    explicit BackendUnblockGuard(std::shared_ptr<BlockingBackend> backend)
        : _backend{std::move(backend)}
    {
    }
    ~BackendUnblockGuard()
    {
        _backend->Unblock();
    }

private:
    std::shared_ptr<BlockingBackend> _backend;
};

} // namespace

class QuickConnectTests : public QObject
{
    Q_OBJECT

private slots:
    void initTestCase();

    void nativePlaybackProbeDetectsExternalPlayback()
    {
        if (!qEnvironmentVariableIsSet("APD_RUN_AUDIO_SMOKE_TEST")) {
            QSKIP("Set APD_RUN_AUDIO_SMOKE_TEST=1 to exercise Windows audio output");
        }
#if defined APD_OS_WIN
        const auto probe = Core::GlobalMedia::CreatePlaybackProbe();
        const auto read = [&] { return std::async(std::launch::async, probe).get(); };
        const auto initial = read();
        QVERIFY(initial.has_value());
        if (*initial) {
            QSKIP("Existing audio sessions are running; stop playback before the audio smoke test");
        }
        QTemporaryDir directory;
        QVERIFY(directory.isValid());
        QFile file{directory.filePath("playback.wav")};
        QVERIFY(file.open(QIODevice::WriteOnly));
        constexpr int sampleRate = 8000;
        constexpr int sampleCount = sampleRate * 2;
        QDataStream wav{&file};
        wav.setByteOrder(QDataStream::LittleEndian);
        wav.writeRawData("RIFF", 4);
        wav << quint32(36 + sampleCount * 2);
        wav.writeRawData("WAVEfmt ", 8);
        wav << quint32(16) << quint16(1) << quint16(1) << quint32(sampleRate)
            << quint32(sampleRate * 2) << quint16(2) << quint16(16);
        wav.writeRawData("data", 4);
        wav << quint32(sampleCount * 2);
        for (int i = 0; i < sampleCount; ++i) {
            wav << qint16(100 * std::sin(i * 2 * 3.141592653589793 * 250 / sampleRate));
        }
        file.close();
        auto environment = QProcessEnvironment::systemEnvironment();
        environment.insert("APD_PLAYBACK_TEST_WAV", file.fileName());
        QProcess player;
        player.setProcessEnvironment(environment);
        player.start(
            "powershell.exe",
            {"-NoProfile", "-NonInteractive", "-Command",
             "[System.Media.SoundPlayer]::new($env:APD_PLAYBACK_TEST_WAV).PlaySync()"});
        QVERIFY(player.waitForStarted());
        QTRY_VERIFY_WITH_TIMEOUT(read() == std::optional<bool>{true}, 5000);
        QVERIFY(player.waitForFinished(5000));
        QCOMPARE(player.exitCode(), 0);
        QTRY_VERIFY_WITH_TIMEOUT(read() == std::optional<bool>{false}, 5000);
#else
        QSKIP("The native playback smoke test requires Windows");
#endif
    }

    void manualClickJoinsAutomaticConnectedCheck()
    {
        auto backend = std::make_shared<BlockingBackend>();
        backend->connected = true;
        BackendUnblockGuard guard{backend};
        Controller controller{backend, kTestResolveTimeout};
        controller.SetDeviceId("{A}");
        controller.SetEnabled(true);
        controller.SetAudioAutoConnectEnabled(true);
        QSignalSpy outcomes{&controller, &Controller::OutcomeChanged};
        controller.OnPlaybackStateChanged(true);
        auto entered = backend->entered.get_future();
        QVERIFY(entered.wait_for(1s) == std::future_status::ready);
        QCOMPARE(controller.Request(), Outcome::RequestStarted);
        backend->Unblock();
        QTRY_VERIFY(!controller.IsBusy());
        QCOMPARE(outcomes.last().at(0).value<Outcome>(), Outcome::AlreadyConnected);
    }

    void playbackConnectsIndependentlyOfTrayAndDeduplicates()
    {
        auto backend = std::make_shared<FakeBackend>();
        Controller controller{backend, kTestResolveTimeout};
        controller.SetDeviceId("{A}");
        controller.SetAudioAutoConnectEnabled(true);
        QVERIFY(!controller.IsEnabled());
        QSignalSpy outcomes{&controller, &Controller::OutcomeChanged};
        controller.OnPlaybackStateChanged(true);
        QTRY_COMPARE(outcomes.count(), 1);
        QCOMPARE(outcomes.last().at(0).value<Outcome>(), Outcome::RequestStarted);
        controller.OnPlaybackStateChanged(true);
        controller.OnPlaybackStateChanged(false);
        controller.OnPlaybackStateChanged(true);
        QCOMPARE(backend->reconnectCalls.load(), 1);
        controller.OnEndpointStateChanged("{A}", true);
        QCOMPARE(outcomes.last().at(0).value<Outcome>(), Outcome::Connected);
        controller.OnPlaybackStateChanged(true);
        QCOMPARE(backend->listCalls.load(), 1);
    }

    void automaticConnectedCheckIsSilent()
    {
        auto backend = std::make_shared<FakeBackend>();
        backend->devices.front().connected = true;
        Controller controller{backend, kTestResolveTimeout};
        controller.SetDeviceId("{A}");
        controller.SetAudioAutoConnectEnabled(true);
        QSignalSpy outcomes{&controller, &Controller::OutcomeChanged};
        controller.OnPlaybackStateChanged(true);
        QTRY_VERIFY(!controller.IsBusy());
        QCOMPARE(backend->listCalls.load(), 1);
        QCOMPARE(outcomes.count(), 0);
        controller.SetEnabled(true);
        QCOMPARE(controller.Request(), Outcome::RequestStarted);
        QTRY_VERIFY(
            !outcomes.isEmpty() &&
            outcomes.last().at(0).value<Outcome>() == Outcome::AlreadyConnected);
        QCOMPARE(backend->reconnectCalls.load(), 0);
        QCOMPARE(outcomes.count(), 1);
    }

    void disabledOrUnconfiguredAutomaticConnectDoesNothing()
    {
        auto backend = std::make_shared<FakeBackend>();
        Controller controller{backend, kTestResolveTimeout};
        controller.SetEnabled(true);
        controller.SetDeviceId("{A}");
        controller.OnPlaybackStateChanged(true);
        controller.SetDeviceId({});
        controller.SetAudioAutoConnectEnabled(true);
        controller.OnPlaybackStateChanged(false);
        controller.OnPlaybackStateChanged(true);
        QTest::qWait(20);
        QCOMPARE(backend->listCalls.load(), 0);
    }

    void automaticFailureRequiresCooldownAndNewPlayback()
    {
        auto backend = std::make_shared<FakeBackend>();
        backend->devices = {{"{B}", "Unavailable headphones", false}};
        Controller controller{backend, kTestResolveTimeout, 80ms};
        controller.SetDeviceId("{B}");
        controller.SetAudioAutoConnectEnabled(true);
        QSignalSpy outcomes{&controller, &Controller::OutcomeChanged};
        controller.OnPlaybackStateChanged(true);
        QTRY_COMPARE(outcomes.count(), 1);
        QCOMPARE(outcomes.last().at(0).value<Outcome>(), Outcome::Failed);
        controller.OnPlaybackStateChanged(false);
        controller.OnPlaybackStateChanged(true);
        QCOMPARE(backend->reconnectCalls.load(), 1);
        QTest::qWait(100);
        controller.OnPlaybackStateChanged(true);
        QCOMPARE(backend->reconnectCalls.load(), 1);
        controller.OnPlaybackStateChanged(false);
        controller.OnPlaybackStateChanged(true);
        QTRY_COMPARE(outcomes.count(), 2);
        QCOMPARE(backend->reconnectCalls.load(), 2);
        controller.SetAudioAutoConnectEnabled(false);
        QTest::qWait(100);
        controller.OnPlaybackStateChanged(false);
        controller.OnPlaybackStateChanged(true);
        QCOMPARE(backend->reconnectCalls.load(), 2);
    }

    void playbackMonitorDebouncesSilenceAndStopsWhenDisabled()
    {
        std::atomic<int> sample{1};
        std::atomic<int> polls{};
        Core::GlobalMedia::PlaybackMonitor monitor{
            [&]() -> std::optional<bool> {
                ++polls;
                const int value = sample.load();
                return value < 0 ? std::nullopt : std::optional<bool>{value != 0};
            },
            5ms, 80ms};
        QSignalSpy changed{&monitor, &Core::GlobalMedia::PlaybackMonitor::PlaybackChanged};
        QTest::qWait(10);
        QCOMPARE(polls.load(), 0);
        monitor.SetEnabled(true);
        QTRY_COMPARE(changed.count(), 1);
        QCOMPARE(changed.last().at(0).toBool(), true);
        sample = 0;
        QTest::qWait(20);
        sample = 1;
        QTest::qWait(20);
        QCOMPARE(changed.count(), 1);
        sample = -1;
        QTest::qWait(100);
        QCOMPARE(changed.count(), 1);
        sample = 0;
        QTRY_COMPARE(changed.count(), 2);
        QCOMPARE(changed.last().at(0).toBool(), false);
        monitor.SetEnabled(false);
        const int stoppedPolls = polls.load();
        sample = 1;
        QTest::qWait(30);
        QCOMPARE(polls.load(), stoppedPolls);
        QCOMPARE(changed.count(), 2);
        monitor.SetEnabled(true);
        QTRY_COMPARE(changed.count(), 3);
    }

    // Controller
    void disabledRequestDoesNotCallBackend();
    void emptyDeviceIdReturnsNoDevice();
    void configuredButMissingDeviceReportsUnavailable();
    void connectedDeviceReturnsAlreadyConnected();
    void failedReconnectReturnsFailed();
    void repeatedClicksAlwaysReportProgress();
    void pendingRequestKeepsOriginalDevice();
    void endpointActivationCompletesRequest();
    void resolveTimerFiresOnItsOwn();
    void completionKeepsBackendObservationUntilCleared();
    void controllerDetachesBackendOnDestruction();
    void toggleConnectsAndDisconnects();
    void rapidClicksWhileDisconnectingAreDebounced();
    void disconnectTimeoutRollsBackToActualState();
    void externalEndpointChangeSyncsStateWhenIdle();
    void manualDisconnectSignalFiresImmediately();
    void fastPathSkipsFullDeviceEnumeration();
    void connectAndExternalActivationEnsureDefaultAudioOutput();
    void startupRequestIsSilentOnFailureAndNotifiesOnSuccess();
    void fastStereoModeCallsBackendAndEmitsResult();
    void bootGuardSilentlyDisconnectsHijackedDeviceWhenIdleAndNoAudio();
    void bootGuardSkipsDisconnectWhenPcAudioIsPlayingOrUserConnects();
    void disconnectForShutdownSendsExplicitDisconnectWhenConnected();
    void bootSleepLockEngagesOnSyncAndDisconnectAndWakesOnToggleOrDeviceChange();
    void disconnectForShutdownEngagesSleepLockEvenWhenDisconnected();
    void externalDisconnectAutomaticallyEngagesBootSleepLockAfterSettle();

    // Threading
    void deviceRefreshDoesNotBlockTheGuiThread();
    void reconnectRequestDoesNotBlockTheGuiThread();
    void controllerDestructionCancelsInFlightRefresh();

    // Tray activation
    void singleClickOpensMainWindowWhenQuickConnectIsDisabled();
    void singleClickRequestsQuickConnectImmediately();
    void doubleClickDoesNotOpenMainWindow();
    void contextMenuDoesNotRequestQuickConnect();
    void unknownActivationDoesNothing();
};

void QuickConnectTests::initTestCase()
{
    qRegisterMetaType<ConnectionState>();
    qRegisterMetaType<Outcome>();
    qRegisterMetaType<HfpToggleResult>();
}

//////////////////////////////////////////////////
// Controller
//

void QuickConnectTests::disabledRequestDoesNotCallBackend()
{
    auto backend = std::make_shared<FakeBackend>();
    Controller controller{backend, kTestResolveTimeout};
    controller.SetDeviceId("{A}");

    QCOMPARE(controller.Request(), Outcome::Disabled);
    QCOMPARE(backend->reconnectCalls.load(), 0);
}

void QuickConnectTests::emptyDeviceIdReturnsNoDevice()
{
    auto backend = std::make_shared<FakeBackend>();
    Controller controller{backend, kTestResolveTimeout};
    controller.SetEnabled(true);

    QCOMPARE(controller.Request(), Outcome::NoDevice);
    QCOMPARE(backend->reconnectCalls.load(), 0);
}

// "Nothing configured" and "the configured device is not around" are different problems and the
// tray says different things about them.
void QuickConnectTests::configuredButMissingDeviceReportsUnavailable()
{
    auto backend = std::make_shared<FakeBackend>();
    Controller controller{backend, kTestResolveTimeout};
    QSignalSpy spy{&controller, &Controller::OutcomeChanged};
    controller.SetEnabled(true);
    controller.SetDeviceId("{Missing}");

    QCOMPARE(controller.Request(), Outcome::RequestStarted);
    QVERIFY(spy.wait(2'000));
    QCOMPARE(spy.at(0).at(0).value<Outcome>(), Outcome::DeviceUnavailable);
    QCOMPARE(backend->reconnectCalls.load(), 0);
}

void QuickConnectTests::connectedDeviceReturnsAlreadyConnected()
{
    auto backend = std::make_shared<FakeBackend>();
    backend->devices = {{"{A}", "AirPods", true}};
    Controller controller{backend, kTestResolveTimeout};
    QSignalSpy spy{&controller, &Controller::OutcomeChanged};
    controller.SetEnabled(true);
    controller.SetDeviceId("{A}");

    QCOMPARE(controller.Request(), Outcome::RequestStarted);
    QVERIFY(spy.wait(2'000));
    QCOMPARE(spy.at(0).at(0).value<Outcome>(), Outcome::AlreadyConnected);
    QCOMPARE(backend->reconnectCalls.load(), 0);
}

void QuickConnectTests::failedReconnectReturnsFailed()
{
    auto backend = std::make_shared<FakeBackend>();
    backend->devices = {{"{B}", "AirPods Pro", false}};
    Controller controller{backend, kTestResolveTimeout};
    QSignalSpy spy{&controller, &Controller::OutcomeChanged};
    controller.SetEnabled(true);
    controller.SetDeviceId("{B}");

    QCOMPARE(controller.Request(), Outcome::RequestStarted);
    QVERIFY(spy.wait(2'000));
    QCOMPARE(spy.at(0).at(0).value<Outcome>(), Outcome::Failed);
    QCOMPARE(backend->reconnectCalls.load(), 1);
}

// An impatient user clicking again must always get an answer, and must never start a second
// reconnect - whichever internal phase the first one happens to be in.
void QuickConnectTests::repeatedClicksAlwaysReportProgress()
{
    auto backend = std::make_shared<FakeBackend>();
    Controller controller{backend, kTestResolveTimeout};
    QSignalSpy spy{&controller, &Controller::OutcomeChanged};
    controller.SetEnabled(true);
    controller.SetDeviceId("{A}");

    // First click starts the worker; the second lands while it is still running.
    QCOMPARE(controller.Request(), Outcome::RequestStarted);
    QCOMPARE(controller.Request(), Outcome::RequestStarted);
    QCOMPARE(spy.count(), 1);
    QCOMPARE(spy.at(0).at(0).value<Outcome>(), Outcome::RequestStarted);

    // Wait for the worker's completion, then click again while the resolve timer is pending.
    QTRY_COMPARE_WITH_TIMEOUT(spy.count(), 2, 2'000);
    QCOMPARE(controller.Request(), Outcome::RequestStarted);
    QCOMPARE(spy.count(), 3);

    QCOMPARE(backend->listCalls.load(), 1);
    QCOMPARE(backend->reconnectCalls.load(), 1);
}

void QuickConnectTests::pendingRequestKeepsOriginalDevice()
{
    auto backend = std::make_shared<FakeBackend>();
    Controller controller{backend, kTestResolveTimeout};
    QSignalSpy spy{&controller, &Controller::OutcomeChanged};
    controller.SetEnabled(true);
    controller.SetDeviceId("{A}");

    QCOMPARE(controller.Request(), Outcome::RequestStarted);
    QTRY_COMPARE_WITH_TIMEOUT(spy.count(), 1, 2'000);

    // Changing the selection mid-flight must not retarget the request already in progress.
    controller.SetDeviceId("{B}");
    QCOMPARE(controller.Request(), Outcome::RequestStarted);
    QCOMPARE(backend->listCalls.load(), 1);
    QCOMPARE(backend->reconnectCalls.load(), 1);
    QCOMPARE(controller.OnEndpointStateChanged("{A}", true), Outcome::Connected);
}

void QuickConnectTests::endpointActivationCompletesRequest()
{
    auto backend = std::make_shared<FakeBackend>();
    Controller controller{backend, kTestResolveTimeout};
    QSignalSpy spy{&controller, &Controller::OutcomeChanged};
    controller.SetEnabled(true);
    controller.SetDeviceId("{A}");

    QCOMPARE(controller.Request(), Outcome::RequestStarted);
    QTRY_COMPARE_WITH_TIMEOUT(spy.count(), 1, 2'000);
    spy.clear();

    // Windows reports the container id in canonical `{GUID}` form; matching is case-insensitive.
    QCOMPARE(controller.OnEndpointStateChanged("a", true), Outcome::Connected);
    QCOMPARE(spy.count(), 1);
    QCOMPARE(spy.at(0).at(0).value<Outcome>(), Outcome::Connected);
    QCOMPARE(spy.at(0).at(1).toString(), QString{"AirPods"});

    // A repeat notification for an already-completed request changes nothing.
    QCOMPARE(controller.OnEndpointStateChanged("{A}", true), Outcome::Connected);
    QCOMPARE(spy.count(), 1);
}

// Drives the real QTimer the constructor wires up, rather than calling the slot by hand.
void QuickConnectTests::resolveTimerFiresOnItsOwn()
{
    auto backend = std::make_shared<FakeBackend>();
    Controller controller{backend, kTestResolveTimeout};
    QSignalSpy spy{&controller, &Controller::OutcomeChanged};
    controller.SetEnabled(true);
    controller.SetDeviceId("{A}");

    QCOMPARE(controller.Request(), Outcome::RequestStarted);
    QTRY_COMPARE_WITH_TIMEOUT(spy.count(), 1, 2'000);
    spy.clear();

    QTRY_COMPARE_WITH_TIMEOUT(spy.count(), 1, 5'000);
    QCOMPARE(spy.at(0).at(0).value<Outcome>(), Outcome::TimedOut);
    QCOMPARE(spy.at(0).at(1).toString(), QString{"AirPods"});

    // The timer is single-shot; nothing else arrives.
    QCOMPARE(controller.ResolveTimedOut(), Outcome::TimedOut);
    QCOMPARE(spy.count(), 1);
}

// Observation stays armed after a request resolves so external connect/disconnect changes made in
// Windows Settings continue to sync to the tray. Clearing the device disarms observation.
void QuickConnectTests::completionKeepsBackendObservationUntilCleared()
{
    auto backend = std::make_shared<FakeBackend>();
    Controller controller{backend, kTestResolveTimeout};
    QSignalSpy spy{&controller, &Controller::OutcomeChanged};
    controller.SetEnabled(true);
    controller.SetDeviceId("{A}");

    QCOMPARE(controller.Request(), Outcome::RequestStarted);
    QTRY_COMPARE_WITH_TIMEOUT(spy.count(), 1, 2'000);
    QCOMPARE(backend->stopObservingCalls.load(), 0);

    QCOMPARE(controller.OnEndpointStateChanged("{A}", true), Outcome::Connected);
    QCOMPARE(backend->stopObservingCalls.load(), 0);

    controller.SetDeviceId({});
    QCOMPARE(backend->stopObservingCalls.load(), 1);
}

void QuickConnectTests::toggleConnectsAndDisconnects()
{
    auto backend = std::make_shared<FakeBackend>();
    Controller controller{backend, kTestResolveTimeout};
    QSignalSpy stateSpy{&controller, &Controller::ConnectionStateChanged};
    QSignalSpy outcomeSpy{&controller, &Controller::OutcomeChanged};
    controller.SetEnabled(true);
    controller.SetDeviceId("{A}");

    // Disconnected -> Toggle connects.
    QCOMPARE(controller.CurrentConnectionState(), ConnectionState::Disconnected);
    QCOMPARE(controller.Toggle(), Outcome::RequestStarted);
    QCOMPARE(controller.CurrentConnectionState(), ConnectionState::Connecting);
    QTRY_COMPARE_WITH_TIMEOUT(outcomeSpy.count(), 1, 2'000);
    QCOMPARE(controller.OnEndpointStateChanged("{A}", true), Outcome::Connected);
    QCOMPARE(controller.CurrentConnectionState(), ConnectionState::Connected);
    QCOMPARE(backend->reconnectCalls.load(), 1);

    // Connected -> Toggle disconnects.
    backend->devices.front().connected = true;
    outcomeSpy.clear();
    QCOMPARE(controller.Toggle(), Outcome::DisconnectStarted);
    QCOMPARE(controller.CurrentConnectionState(), ConnectionState::Disconnecting);
    QTRY_COMPARE_WITH_TIMEOUT(outcomeSpy.count(), 1, 2'000);
    QCOMPARE(outcomeSpy.last().at(0).value<Outcome>(), Outcome::DisconnectStarted);
    QCOMPARE(controller.OnEndpointStateChanged("{A}", false), Outcome::Disconnected);
    QCOMPARE(controller.CurrentConnectionState(), ConnectionState::Disconnected);
    QCOMPARE(backend->disconnectCalls.load(), 1);
    QVERIFY(stateSpy.count() >= 4);
}

void QuickConnectTests::rapidClicksWhileDisconnectingAreDebounced()
{
    auto backend = std::make_shared<FakeBackend>();
    backend->devices = {{"{A}", "AirPods", true}};
    Controller controller{backend, kTestResolveTimeout};
    QSignalSpy outcomeSpy{&controller, &Controller::OutcomeChanged};
    QSignalSpy manualSpy{&controller, &Controller::ManualDisconnectRequested};
    controller.SetEnabled(true);
    controller.SetDeviceId("{A}");

    controller.OnEndpointStateChanged("{A}", true);
    QCOMPARE(controller.Toggle(), Outcome::DisconnectStarted);
    QCOMPARE(controller.Toggle(), Outcome::DisconnectStarted);
    QCOMPARE(controller.RequestDisconnect(), Outcome::DisconnectStarted);
    QCOMPARE(manualSpy.count(), 1);

    QTRY_COMPARE_WITH_TIMEOUT(outcomeSpy.count(), 3, 2'000);
    QCOMPARE(backend->disconnectCalls.load(), 1);
    QCOMPARE(outcomeSpy.last().at(0).value<Outcome>(), Outcome::DisconnectStarted);
    QCOMPARE(controller.Toggle(), Outcome::DisconnectStarted);
    QCOMPARE(backend->disconnectCalls.load(), 1);
    QCOMPARE(manualSpy.count(), 1);
}

void QuickConnectTests::disconnectTimeoutRollsBackToActualState()
{
    auto backend = std::make_shared<FakeBackend>();
    backend->devices = {{"{A}", "AirPods", true}};
    Controller controller{backend, kTestResolveTimeout};
    QSignalSpy outcomeSpy{&controller, &Controller::OutcomeChanged};
    controller.SetEnabled(true);
    controller.SetDeviceId("{A}");

    controller.OnEndpointStateChanged("{A}", true);
    QCOMPARE(controller.RequestDisconnect(), Outcome::DisconnectStarted);
    QTRY_COMPARE_WITH_TIMEOUT(outcomeSpy.count(), 1, 2'000);
    outcomeSpy.clear();

    QTRY_COMPARE_WITH_TIMEOUT(outcomeSpy.count(), 1, 5'000);
    QCOMPARE(outcomeSpy.at(0).at(0).value<Outcome>(), Outcome::DisconnectTimedOut);

    // SyncDeviceState runs after timeout and sees the device is still connected.
    QTRY_COMPARE_WITH_TIMEOUT(
        controller.CurrentConnectionState(), ConnectionState::Connected, 2'000);
    QVERIFY(backend->observeCalls.load() >= 1);
}

void QuickConnectTests::externalEndpointChangeSyncsStateWhenIdle()
{
    auto backend = std::make_shared<FakeBackend>();
    Controller controller{backend, kTestResolveTimeout};
    QSignalSpy stateSpy{&controller, &Controller::ConnectionStateChanged};
    controller.SetDeviceId("{A}");

    QCOMPARE(controller.OnEndpointStateChanged("a", true), Outcome::Connected);
    QCOMPARE(controller.CurrentConnectionState(), ConnectionState::Connected);
    QCOMPARE(stateSpy.count(), 1);
    QCOMPARE(stateSpy.last().at(0).value<ConnectionState>(), ConnectionState::Connected);

    QCOMPARE(controller.OnEndpointStateChanged("{A}", false), Outcome::Disconnected);
    QCOMPARE(controller.CurrentConnectionState(), ConnectionState::Disconnected);
    QCOMPARE(stateSpy.count(), 2);
    QCOMPARE(stateSpy.last().at(0).value<ConnectionState>(), ConnectionState::Disconnected);
}

void QuickConnectTests::manualDisconnectSignalFiresImmediately()
{
    auto backend = std::make_shared<BlockingBackend>();
    backend->connected = true;
    BackendUnblockGuard guard{backend};
    Controller controller{backend, kTestResolveTimeout};
    QSignalSpy manualSpy{&controller, &Controller::ManualDisconnectRequested};
    controller.SetEnabled(true);
    controller.SetDeviceId("{A}");

    controller.OnEndpointStateChanged("{A}", true);
    QCOMPARE(controller.RequestDisconnect(), Outcome::DisconnectStarted);
    QCOMPARE(manualSpy.count(), 1);
    QVERIFY(backend->entered.get_future().wait_for(2s) == std::future_status::ready);
    QCOMPARE(controller.CurrentConnectionState(), ConnectionState::Disconnecting);
}

void QuickConnectTests::fastPathSkipsFullDeviceEnumeration()
{
    auto backend = std::make_shared<FastPathBackend>();
    Controller controller{backend, kTestResolveTimeout};
    QSignalSpy outcomeSpy{&controller, &Controller::OutcomeChanged};
    controller.SetEnabled(true);
    controller.SetDeviceId("{A}");

    controller.SyncDeviceState();
    QTRY_COMPARE_WITH_TIMEOUT(backend->observeCalls.load(), 1, 2'000);
    QTRY_COMPARE_WITH_TIMEOUT(backend->findCalls.load(), 1, 2'000);
    QCOMPARE(backend->listCalls.load(), 0);

    // Connect via Toggle uses FindDevice only.
    QCOMPARE(controller.Toggle(), Outcome::RequestStarted);
    QTRY_COMPARE_WITH_TIMEOUT(outcomeSpy.count(), 1, 2'000);
    QCOMPARE(backend->reconnectCalls.load(), 1);
    QCOMPARE(backend->findCalls.load(), 2);
    QCOMPARE(backend->listCalls.load(), 0);
    QCOMPARE(controller.OnEndpointStateChanged("{A}", true), Outcome::Connected);

    // Disconnect via Toggle uses FindDevice only.
    backend->connected = true;
    outcomeSpy.clear();
    QCOMPARE(controller.Toggle(), Outcome::DisconnectStarted);
    QTRY_COMPARE_WITH_TIMEOUT(outcomeSpy.count(), 1, 2'000);
    QCOMPARE(backend->disconnectCalls.load(), 1);
    QCOMPARE(backend->findCalls.load(), 3);
    QCOMPARE(backend->listCalls.load(), 0);
}

void QuickConnectTests::connectAndExternalActivationEnsureDefaultAudioOutput()
{
    auto backend = std::make_shared<FakeBackend>();
    Controller controller{backend, kTestResolveTimeout};
    QSignalSpy outcomeSpy{&controller, &Controller::OutcomeChanged};
    controller.SetEnabled(true);
    controller.SetDeviceId("{A}");

    // 1. Connect flow completes -> ensures default playback output.
    QCOMPARE(controller.Request(), Outcome::RequestStarted);
    QTRY_COMPARE_WITH_TIMEOUT(outcomeSpy.count(), 1, 2'000);
    QCOMPARE(controller.OnEndpointStateChanged("{A}", true), Outcome::Connected);
    QTRY_VERIFY_WITH_TIMEOUT(backend->ensureDefaultOutputCalls.load() >= 1, 2'000);
    const int afterConnect = backend->ensureDefaultOutputCalls.load();

    // 2. Repeat connected notification while already connected does not re-trigger routing.
    QCOMPARE(controller.OnEndpointStateChanged("{A}", true), Outcome::Connected);
    QTest::qWait(30);
    QCOMPARE(backend->ensureDefaultOutputCalls.load(), afterConnect);

    // 3. Request when already connected repairs default playback output.
    backend->devices.front().connected = true;
    outcomeSpy.clear();
    QCOMPARE(controller.Request(), Outcome::RequestStarted);
    QTRY_COMPARE_WITH_TIMEOUT(outcomeSpy.count(), 1, 2'000);
    QCOMPARE(outcomeSpy.at(0).at(0).value<Outcome>(), Outcome::AlreadyConnected);
    QTRY_VERIFY_WITH_TIMEOUT(backend->ensureDefaultOutputCalls.load() == afterConnect + 1, 2'000);

    // 4. External disconnect followed by external connect ensures default playback output once.
    QCOMPARE(controller.OnEndpointStateChanged("{A}", false), Outcome::Disconnected);
    QCOMPARE(controller.CurrentConnectionState(), ConnectionState::Disconnected);
    QCOMPARE(controller.OnEndpointStateChanged("{A}", true), Outcome::Connected);
    QTRY_VERIFY_WITH_TIMEOUT(backend->ensureDefaultOutputCalls.load() == afterConnect + 2, 2'000);
}

void QuickConnectTests::startupRequestIsSilentOnFailureAndNotifiesOnSuccess()
{
    auto backend = std::make_shared<FakeBackend>();
    Controller controller{backend, kTestResolveTimeout};
    QSignalSpy outcomeSpy{&controller, &Controller::OutcomeChanged};

    // Empty device does nothing and emits nothing.
    QCOMPARE(controller.RequestStartup(), Outcome::NoDevice);
    QCOMPARE(outcomeSpy.count(), 0);

    // Unavailable device fails silently without emitting any popup outcome.
    controller.SetDeviceId("{Missing}");
    QCOMPARE(controller.RequestStartup(), Outcome::RequestStarted);
    QTRY_VERIFY(!controller.IsBusy());
    QCOMPARE(outcomeSpy.count(), 0);

    // Successful connection still emits Outcome::Connected.
    backend->devices = {{"{A}", "AirPods", false}};
    Controller controller2{backend, kTestResolveTimeout};
    QSignalSpy outcomeSpy2{&controller2, &Controller::OutcomeChanged};
    controller2.SetDeviceId("{A}");
    QCOMPARE(controller2.RequestStartup(), Outcome::RequestStarted);
    QTRY_VERIFY(backend->reconnectCalls.load() == 1);
    QCOMPARE(outcomeSpy2.count(), 0);
    const auto stateOutcome = controller2.OnEndpointStateChanged("{A}", true);
    QVERIFY(stateOutcome == Outcome::Connected || stateOutcome == Outcome::RequestStarted);
    QTRY_COMPARE(outcomeSpy2.count(), 1);
    QCOMPARE(outcomeSpy2.at(0).at(0).value<Outcome>(), Outcome::Connected);
}

void QuickConnectTests::fastStereoModeCallsBackendAndEmitsResult()
{
    auto backend = std::make_shared<FakeBackend>();
    Controller controller{backend, kTestResolveTimeout};
    QSignalSpy appliedSpy{&controller, &Controller::FastStereoModeApplied};

    // Empty device reports NoDevice without touching backend.
    controller.ApplyFastStereoMode(true);
    QCOMPARE(appliedSpy.count(), 1);
    QCOMPARE(appliedSpy.last().at(0).toBool(), true);
    QCOMPARE(appliedSpy.last().at(1).value<HfpToggleResult>(), HfpToggleResult::NoDevice);
    QCOMPARE(backend->hfpCalls.load(), 0);

    // Enabling fast stereo disables HFP (enabled=false).
    controller.SetDeviceId("{A}");
    controller.ApplyFastStereoMode(true);
    QTRY_COMPARE(appliedSpy.count(), 2);
    QCOMPARE(backend->hfpCalls.load(), 1);
    QCOMPARE(backend->lastHfpEnabled.load(), 0);
    QCOMPARE(appliedSpy.last().at(0).toBool(), true);
    QCOMPARE(appliedSpy.last().at(1).value<HfpToggleResult>(), HfpToggleResult::Success);

    // Disabling fast stereo re-enables HFP (enabled=true).
    controller.ApplyFastStereoMode(false);
    QTRY_COMPARE(appliedSpy.count(), 3);
    QCOMPARE(backend->hfpCalls.load(), 2);
    QCOMPARE(backend->lastHfpEnabled.load(), 1);
    QCOMPARE(appliedSpy.last().at(0).toBool(), false);
    QCOMPARE(appliedSpy.last().at(1).value<HfpToggleResult>(), HfpToggleResult::Success);

    // AccessDenied propagates cleanly.
    backend->hfpResult = HfpToggleResult::AccessDenied;
    controller.ApplyFastStereoMode(true);
    QTRY_COMPARE(appliedSpy.count(), 4);
    QCOMPARE(appliedSpy.last().at(1).value<HfpToggleResult>(), HfpToggleResult::AccessDenied);
}

void QuickConnectTests::bootGuardSilentlyDisconnectsHijackedDeviceWhenIdleAndNoAudio()
{
    auto backend = std::make_shared<FakeBackend>();
    backend->devices.front().connected = true;
    Controller controller{backend, kTestResolveTimeout};
    QSignalSpy outcomeSpy{&controller, &Controller::OutcomeChanged};
    QSignalSpy manualSpy{&controller, &Controller::ManualDisconnectRequested};
    controller.SetDeviceId("{A}");
    controller.ArmBootDisconnectGuard(5s, [] { return false; });

    // Attempt 1: SyncDeviceState sees Windows already connected the AirPods -> silently releases.
    controller.SyncDeviceState();
    QTRY_COMPARE_WITH_TIMEOUT(backend->disconnectCalls.load(), 1, 2'000);
    QTRY_COMPARE_WITH_TIMEOUT(manualSpy.count(), 1, 2'000);
    const auto d1 = controller.OnEndpointStateChanged("{A}", false);
    QVERIFY(d1 == Outcome::Disconnected || d1 == Outcome::DisconnectStarted);
    QTRY_VERIFY_WITH_TIMEOUT(!controller.IsBusy(), 2'000);
    QCOMPARE(controller.CurrentConnectionState(), ConnectionState::Disconnected);
    QCOMPARE(outcomeSpy.count(), 0);

    // Attempt 2: Windows steals it back inside the guard window -> silently releases again.
    QCOMPARE(controller.OnEndpointStateChanged("{A}", true), Outcome::Connected);
    QTRY_COMPARE_WITH_TIMEOUT(backend->disconnectCalls.load(), 2, 2'000);
    const auto d2 = controller.OnEndpointStateChanged("{A}", false);
    QVERIFY(d2 == Outcome::Disconnected || d2 == Outcome::DisconnectStarted);
    QTRY_VERIFY_WITH_TIMEOUT(!controller.IsBusy(), 2'000);
    QCOMPARE(controller.CurrentConnectionState(), ConnectionState::Disconnected);
    QCOMPARE(outcomeSpy.count(), 0);

    // Attempt 3: cap reached (2 attempts) -> guard disarms and leaves the connection alone.
    QCOMPARE(controller.OnEndpointStateChanged("{A}", true), Outcome::Connected);
    QTest::qWait(40);
    QCOMPARE(backend->disconnectCalls.load(), 2);
}

void QuickConnectTests::bootGuardSkipsDisconnectWhenPcAudioIsPlayingOrUserConnects()
{
    // Case A: active PC audio playback skips disconnect and disarms the guard.
    {
        auto backend = std::make_shared<FakeBackend>();
        backend->devices.front().connected = true;
        Controller controller{backend, kTestResolveTimeout};
        QSignalSpy manualSpy{&controller, &Controller::ManualDisconnectRequested};
        std::atomic<int> probeCalls{};
        controller.SetDeviceId("{A}");
        controller.ArmBootDisconnectGuard(5s, [&probeCalls] {
            ++probeCalls;
            return true;
        });

        controller.SyncDeviceState();
        QTRY_VERIFY_WITH_TIMEOUT(probeCalls.load() >= 1, 2'000);
        QTRY_VERIFY_WITH_TIMEOUT(!controller.IsBusy(), 2'000);
        QCOMPARE(backend->disconnectCalls.load(), 0);
        QCOMPARE(manualSpy.count(), 0);
    }

    // Case B: manual user connect disarms the guard.
    {
        auto backend = std::make_shared<FakeBackend>();
        Controller controller{backend, kTestResolveTimeout};
        QSignalSpy outcomeSpy{&controller, &Controller::OutcomeChanged};
        controller.SetEnabled(true);
        controller.SetDeviceId("{A}");
        controller.ArmBootDisconnectGuard(5s, [] { return false; });

        QCOMPARE(controller.Request(), Outcome::RequestStarted);
        QTRY_COMPARE_WITH_TIMEOUT(outcomeSpy.count(), 1, 2'000);
        QCOMPARE(controller.OnEndpointStateChanged("{A}", true), Outcome::Connected);
        QTest::qWait(40);
        QCOMPARE(backend->disconnectCalls.load(), 0);
    }
}

void QuickConnectTests::disconnectForShutdownSendsExplicitDisconnectWhenConnected()
{
    auto backend = std::make_shared<FakeBackend>();
    backend->devices.front().connected = true;
    Controller controller{backend, kTestResolveTimeout};
    QSignalSpy manualSpy{&controller, &Controller::ManualDisconnectRequested};
    controller.SetDeviceId("{A}");

    // Disconnected -> does nothing.
    QCOMPARE(controller.DisconnectForShutdown(1s), false);
    QCOMPARE(backend->disconnectCalls.load(), 0);
    QCOMPARE(manualSpy.count(), 0);

    // Connected -> sends explicit disconnect synchronously within timeout.
    QCOMPARE(controller.OnEndpointStateChanged("{A}", true), Outcome::Connected);
    QCOMPARE(controller.DisconnectForShutdown(1s), true);
    QCOMPARE(backend->disconnectCalls.load(), 1);
    QCOMPARE(manualSpy.count(), 1);
}

void QuickConnectTests::bootSleepLockEngagesOnSyncAndDisconnectAndWakesOnToggleOrDeviceChange()
{
    auto backend = std::make_shared<FakeBackend>();
    Controller controller{backend, kTestResolveTimeout};
    controller.SetEnabled(true);
    controller.SetDeviceId("{A}");
    controller.SetKeepHfpDisabled(true);
    controller.SetBootSleepLockEnabled(true);

    // SyncDeviceState when disconnected arms the sleep lock with keepHfpDisabled propagated.
    QTRY_COMPARE_WITH_TIMEOUT(backend->sleepLockCalls.load(), 1, 2'000);
    QCOMPARE(backend->lastSleepLockSleeping.load(), 1);
    QCOMPARE(backend->lastSleepLockKeepHfp.load(), 1);

    controller.SyncDeviceState();
    QTRY_COMPARE_WITH_TIMEOUT(backend->sleepLockCalls.load(), 2, 2'000);
    QCOMPARE(backend->lastSleepLockSleeping.load(), 1);

    // Manual disconnect completion also re-arms the sleep lock.
    backend->devices.front().connected = true;
    controller.OnEndpointStateChanged("{A}", true);
    QCOMPARE(controller.RequestDisconnect(), Outcome::DisconnectStarted);
    QTRY_COMPARE_WITH_TIMEOUT(backend->disconnectCalls.load(), 1, 2'000);
    const auto d = controller.OnEndpointStateChanged("{A}", false);
    QVERIFY(d == Outcome::Disconnected || d == Outcome::DisconnectStarted);
    QTRY_COMPARE_WITH_TIMEOUT(backend->sleepLockCalls.load(), 3, 2'000);
    QCOMPARE(backend->lastSleepLockSleeping.load(), 1);

    // Switching devices wakes the previous device so it is not left disabled.
    controller.SetDeviceId("{B}");
    QTRY_COMPARE_WITH_TIMEOUT(backend->sleepLockCalls.load(), 4, 2'000);
    QCOMPARE(backend->lastSleepLockSleeping.load(), 0);
    {
        std::lock_guard<std::mutex> lock{backend->sleepLockMutex};
        QCOMPARE(backend->lastSleepLockDeviceId, QString{"{A}"});
    }

    // Disabling boot sleep lock wakes the current device immediately.
    controller.SetBootSleepLockEnabled(false);
    QTRY_COMPARE_WITH_TIMEOUT(backend->sleepLockCalls.load(), 5, 2'000);
    QCOMPARE(backend->lastSleepLockSleeping.load(), 0);
    {
        std::lock_guard<std::mutex> lock{backend->sleepLockMutex};
        QCOMPARE(backend->lastSleepLockDeviceId, QString{"{B}"});
    }
}

void QuickConnectTests::disconnectForShutdownEngagesSleepLockEvenWhenDisconnected()
{
    auto backend = std::make_shared<FakeBackend>();
    Controller controller{backend, kTestResolveTimeout};
    controller.SetDeviceId("{A}");
    controller.SetBootSleepLockEnabled(true);

    // Already disconnected, but sleep lock enabled -> still locks PnP nodes on shutdown.
    QTRY_COMPARE_WITH_TIMEOUT(backend->sleepLockCalls.load(), 1, 2'000);
    QCOMPARE(controller.DisconnectForShutdown(1s), true);
    QCOMPARE(backend->disconnectCalls.load(), 0);
    QCOMPARE(backend->sleepLockCalls.load(), 2);
    QCOMPARE(backend->lastSleepLockSleeping.load(), 1);

    // Connected + sleep lock enabled -> disconnects first, then locks PnP nodes.
    backend->devices.front().connected = true;
    QCOMPARE(controller.OnEndpointStateChanged("{A}", true), Outcome::Connected);
    QCOMPARE(controller.DisconnectForShutdown(2s), true);
    QCOMPARE(backend->disconnectCalls.load(), 1);
    QCOMPARE(backend->sleepLockCalls.load(), 3);
    QCOMPARE(backend->lastSleepLockSleeping.load(), 1);
}

void QuickConnectTests::externalDisconnectAutomaticallyEngagesBootSleepLockAfterSettle()
{
    auto backend = std::make_shared<FakeBackend>();
    Controller controller{backend, kTestResolveTimeout};
    controller.SetExternalSleepLockDelay(150ms);
    controller.SetDeviceId("{A}");
    controller.SetBootSleepLockEnabled(true);

    QTRY_COMPARE_WITH_TIMEOUT(backend->sleepLockCalls.load(), 1, 2'000);

    // Transient disconnect cancelled by quick reconnect must not lock PnP nodes.
    QCOMPARE(controller.OnEndpointStateChanged("{A}", true), Outcome::Connected);
    QCOMPARE(controller.OnEndpointStateChanged("{A}", false), Outcome::Disconnected);
    QTest::qWait(20);
    QCOMPARE(controller.OnEndpointStateChanged("{A}", true), Outcome::Connected);
    QTest::qWait(200);
    QCOMPARE(backend->sleepLockCalls.load(), 1);

    // Transient A2DP drop while Classic Bluetooth ACL link is still connected must not lock PnP nodes.
    backend->linkConnected = true;
    QCOMPARE(controller.OnEndpointStateChanged("{A}", true), Outcome::Connected);
    QCOMPARE(controller.OnEndpointStateChanged("{A}", false), Outcome::Disconnected);
    QTest::qWait(250);
    QCOMPARE(backend->sleepLockCalls.load(), 1);

    // Genuine external disconnect (ACL link down) settles and locks PnP nodes.
    backend->linkConnected = false;
    QCOMPARE(controller.OnEndpointStateChanged("{A}", true), Outcome::Connected);
    QCOMPARE(controller.OnEndpointStateChanged("{A}", false), Outcome::Disconnected);
    QTRY_COMPARE_WITH_TIMEOUT(backend->sleepLockCalls.load(), 2, 1'000);
    QCOMPARE(backend->lastSleepLockSleeping.load(), 1);

    // Repeat disconnected notifications while already Disconnected (e.g. from disabling 0000110B)
    // must not re-arm the external sleep lock timer.
    QCOMPARE(controller.OnEndpointStateChanged("{A}", false), Outcome::Disconnected);
    QCOMPARE(controller.OnEndpointStateChanged("{A}", false), Outcome::Disconnected);
    QTest::qWait(250);
    QCOMPARE(backend->sleepLockCalls.load(), 2);
}

void QuickConnectTests::controllerDetachesBackendOnDestruction()
{
    auto backend = std::make_shared<FakeBackend>();
    {
        Controller controller{backend, kTestResolveTimeout};
        QCOMPARE(backend->controller, &controller);
    }

    QVERIFY(backend->controller == nullptr);
    QCOMPARE(backend->setControllerCalls.load(), 2);
}

//////////////////////////////////////////////////
// Threading
//

void QuickConnectTests::deviceRefreshDoesNotBlockTheGuiThread()
{
    auto backend = std::make_shared<BlockingBackend>();
    Controller controller{backend, kTestResolveTimeout};
    BackendUnblockGuard unblockGuard{backend};
    QSignalSpy spy{&controller, &Controller::DevicesChanged};

    controller.RefreshDevices();
    QVERIFY(backend->entered.get_future().wait_for(2s) == std::future_status::ready);
    QCOMPARE(spy.count(), 0);

    backend->Unblock();
    QVERIFY(spy.wait(2'000));
    QCOMPARE(controller.Devices().size(), std::size_t{1});
}

void QuickConnectTests::reconnectRequestDoesNotBlockTheGuiThread()
{
    auto backend = std::make_shared<BlockingBackend>();
    Controller controller{backend, kTestResolveTimeout};
    BackendUnblockGuard unblockGuard{backend};
    QSignalSpy spy{&controller, &Controller::OutcomeChanged};
    controller.SetEnabled(true);
    controller.SetDeviceId("{A}");

    QCOMPARE(controller.Request(), Outcome::RequestStarted);
    QVERIFY(backend->entered.get_future().wait_for(2s) == std::future_status::ready);
    QCOMPARE(spy.count(), 0);

    backend->Unblock();
    QVERIFY(spy.wait(2'000));
    QCOMPARE(spy.at(0).at(0).value<Outcome>(), Outcome::Failed);
}

// Quitting while a refresh is in flight must not hang, and must not touch the dead Controller.
void QuickConnectTests::controllerDestructionCancelsInFlightRefresh()
{
    auto backend = std::make_shared<BlockingBackend>();
    {
        Controller controller{backend, kTestResolveTimeout};
        controller.RefreshDevices();
        QVERIFY(backend->entered.get_future().wait_for(2s) == std::future_status::ready);
    }

    QCoreApplication::processEvents();
}

//////////////////////////////////////////////////
// Tray activation
//
// These exercise the same activation decisions that TrayIcon drives.
//

void QuickConnectTests::singleClickOpensMainWindowWhenQuickConnectIsDisabled()
{
    QCOMPARE(
        Gui::GetTrayActivationAction(QSystemTrayIcon::Trigger, false),
        Gui::TrayActivationAction::ShowMainWindow);
}

void QuickConnectTests::singleClickRequestsQuickConnectImmediately()
{
    QCOMPARE(
        Gui::GetTrayActivationAction(QSystemTrayIcon::Trigger, true),
        Gui::TrayActivationAction::QuickConnect);
}

void QuickConnectTests::doubleClickDoesNotOpenMainWindow()
{
    for (const bool enabled : {false, true}) {
        QCOMPARE(
            Gui::GetTrayActivationAction(QSystemTrayIcon::DoubleClick, enabled),
            Gui::TrayActivationAction::None);
    }
}

void QuickConnectTests::contextMenuDoesNotRequestQuickConnect()
{
    QCOMPARE(
        Gui::GetTrayActivationAction(QSystemTrayIcon::Context, true),
        Gui::TrayActivationAction::None);
}

void QuickConnectTests::unknownActivationDoesNothing()
{
    QCOMPARE(
        Gui::GetTrayActivationAction(QSystemTrayIcon::Unknown, true),
        Gui::TrayActivationAction::None);
}

QTEST_GUILESS_MAIN(QuickConnectTests)

#include "QuickConnectTests.moc"
