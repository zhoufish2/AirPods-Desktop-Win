//
// AirPodsDesktop - AirPods Desktop User Experience Enhancement Program.
// Copyright (C) 2021-2022 SpriteOvO
//
// This program is free software: you can redistribute it and/or modify
// it under the terms of the GNU General Public License as published by
// the Free Software Foundation, either version 3 of the License, or
// (at your option) any later version.
//

#include "AutoStart.h"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QProcess>
#include <QSettings>
#include <QUuid>

#include <Windows.h>
#include <sddl.h>

#include <vector>

#include <Config.h>
#include "../Logger.h"

namespace Core::AutoStart {

namespace {

QString CurrentUserSid()
{
    HANDLE token{};
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) {
        return {};
    }

    DWORD size = 0;
    GetTokenInformation(token, TokenUser, nullptr, 0, &size);
    if (size == 0) {
        CloseHandle(token);
        return {};
    }

    std::vector<BYTE> buffer(size);
    QString sidString;
    if (GetTokenInformation(token, TokenUser, buffer.data(), size, &size)) {
        const auto *tokenUser = reinterpret_cast<const TOKEN_USER *>(buffer.data());
        LPWSTR rawSid{};
        if (ConvertSidToStringSidW(tokenUser->User.Sid, &rawSid) && rawSid != nullptr) {
            sidString = QString::fromWCharArray(rawSid);
            LocalFree(rawSid);
        }
    }

    CloseHandle(token);
    return sidString;
}

bool RunSchtasks(const QStringList &arguments, int *outExitCode = nullptr, QString *outErr = nullptr)
{
    QProcess process;
    process.setProgram(QStringLiteral("schtasks.exe"));
    process.setArguments(arguments);
    process.setCreateProcessArgumentsModifier([](QProcess::CreateProcessArguments *args) {
        args->flags |= CREATE_NO_WINDOW;
    });
    process.start();
    if (!process.waitForFinished(10'000)) {
        process.kill();
        if (outErr != nullptr) {
            *outErr = QStringLiteral("Timed out waiting for schtasks.exe");
        }
        return false;
    }
    if (outExitCode != nullptr) {
        *outExitCode = process.exitCode();
    }
    if (outErr != nullptr) {
        *outErr = QString::fromLocal8Bit(process.readAllStandardError()).trimmed();
    }
    return process.exitStatus() == QProcess::NormalExit && process.exitCode() == 0;
}

QString BuildTaskXml(const QString &exePath, const QString &appDir, const QString &userSid)
{
    const QString escapedExe = exePath.toHtmlEscaped();
    const QString escapedDir = appDir.toHtmlEscaped();
    const QString escapedSid = userSid.toHtmlEscaped();
    const QString userIdElement =
        escapedSid.isEmpty() ? QString{}
                             : QStringLiteral("      <UserId>%1</UserId>\r\n").arg(escapedSid);

    return QStringLiteral(
               "<?xml version=\"1.0\" encoding=\"UTF-16\"?>\r\n"
               "<Task version=\"1.2\" xmlns=\"http://schemas.microsoft.com/windows/2004/02/mit/task\">\r\n"
               "  <Triggers>\r\n"
               "    <LogonTrigger>\r\n"
               "      <Enabled>true</Enabled>\r\n"
               "%1"
               "    </LogonTrigger>\r\n"
               "  </Triggers>\r\n"
               "  <Principals>\r\n"
               "    <Principal id=\"Author\">\r\n"
               "%1"
               "      <LogonType>InteractiveToken</LogonType>\r\n"
               "      <RunLevel>HighestAvailable</RunLevel>\r\n"
               "    </Principal>\r\n"
               "  </Principals>\r\n"
               "  <Settings>\r\n"
               "    <MultipleInstancesPolicy>IgnoreNew</MultipleInstancesPolicy>\r\n"
               "    <DisallowStartIfOnBatteries>false</DisallowStartIfOnBatteries>\r\n"
               "    <StopIfGoingOnBatteries>false</StopIfGoingOnBatteries>\r\n"
               "    <AllowHardTerminate>false</AllowHardTerminate>\r\n"
               "    <StartWhenAvailable>true</StartWhenAvailable>\r\n"
               "    <AllowStartOnDemand>true</AllowStartOnDemand>\r\n"
               "    <Enabled>true</Enabled>\r\n"
               "    <ExecutionTimeLimit>PT0S</ExecutionTimeLimit>\r\n"
               "    <Priority>4</Priority>\r\n"
               "  </Settings>\r\n"
               "  <Actions Context=\"Author\">\r\n"
               "    <Exec>\r\n"
               "      <Command>%2</Command>\r\n"
               "      <Arguments>--autostart</Arguments>\r\n"
               "      <WorkingDirectory>%3</WorkingDirectory>\r\n"
               "    </Exec>\r\n"
               "  </Actions>\r\n"
               "</Task>\r\n")
        .arg(userIdElement, escapedExe, escapedDir);
}

void RemoveLegacyRunKey()
{
    QSettings registry{
        "HKEY_CURRENT_USER\\SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Run",
        QSettings::Registry64Format};
    if (registry.contains(Config::ProgramName)) {
        registry.remove(Config::ProgramName);
    }
}

class WindowsService final : public Service
{
public:
    void SetEnabled(bool enabled) override
    {
        if (!enabled) {
            RemoveLegacyRunKey();

            int exitCode = 0;
            QString err;
            if (RunSchtasks(
                    {QStringLiteral("/Delete"), QStringLiteral("/TN"), Config::ProgramName,
                     QStringLiteral("/F")},
                    &exitCode, &err))
            {
                LOG(Info, "Removed autostart scheduled task '{}'.", Config::ProgramName);
            }
            else {
                LOG(Debug,
                    "Remove autostart scheduled task '{}' returned exitCode={}, err='{}'.",
                    Config::ProgramName, exitCode, err);
            }
            return;
        }

        const QString exePath = QDir::toNativeSeparators(QCoreApplication::applicationFilePath());
        const QString appDir = QDir::toNativeSeparators(QCoreApplication::applicationDirPath());
        const QString userSid = CurrentUserSid();
        const QString xml = BuildTaskXml(exePath, appDir, userSid);

        // Use a scoped QFile instead of QTemporaryFile: QTemporaryFile keeps its Win32 handle open
        // after close() until destruction, causing schtasks.exe to fail with a sharing violation.
        const QString xmlPath = QDir::toNativeSeparators(QDir::temp().filePath(
            QStringLiteral("apd_task_%1.xml")
                .arg(QUuid::createUuid().toString(QUuid::Id128))));
        {
            QFile file{xmlPath};
            if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
                LOG(Warn, "Failed to create temporary XML file for scheduled task: {}",
                    file.errorString());
                return;
            }

            const QByteArray bom("\xFF\xFE", 2);
            const QByteArray utf16Bytes(
                reinterpret_cast<const char *>(xml.utf16()),
                static_cast<qsizetype>(xml.size() * 2));
            const bool wroteAll = (file.write(bom) == bom.size()) &&
                                  (file.write(utf16Bytes) == utf16Bytes.size()) && file.flush();
            file.close();
            if (!wroteAll) {
                QFile::remove(xmlPath);
                LOG(Warn, "Failed to write temporary XML file for scheduled task.");
                return;
            }
        }

        int exitCode = 0;
        QString err;
        const bool created = RunSchtasks(
            {QStringLiteral("/Create"), QStringLiteral("/TN"), Config::ProgramName,
             QStringLiteral("/XML"), xmlPath, QStringLiteral("/F")},
            &exitCode, &err);
        QFile::remove(xmlPath);

        if (created) {
            RemoveLegacyRunKey();
            LOG(Info, "Registered highest-privilege autostart scheduled task '{}'.",
                Config::ProgramName);
        }
        else {
            LOG(Warn,
                "Failed to register autostart scheduled task '{}' (exitCode={}, err='{}').",
                Config::ProgramName, exitCode, err);
        }
    }
};

} // namespace

std::unique_ptr<Service> CreateAutoStartService()
{
    return std::make_unique<WindowsService>();
}

} // namespace Core::AutoStart
