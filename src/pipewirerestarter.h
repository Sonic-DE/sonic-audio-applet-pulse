// SPDX-License-Identifier: LGPL-2.1-only OR LGPL-3.0-only OR LicenseRef-KDE-Accepted-LGPL
// SPDX-FileCopyrightText: 2026 Joseph Crowell <joseph.w.crowell@gmail.com>

#pragma once

#include <QElapsedTimer>
#include <QObject>
#include <QPointer>
#include <QStringList>
#include <QTimer>

#include <functional>

#include "pipewireprocesses.h"

// Restarts PipeWire and WirePlumber the way the running init system or session does it.
// Owned by the application, so closing the settings page doesn't cut a restart short.
class PipeWireRestarter : public QObject {
    Q_OBJECT
public:
    enum class Outcome {
        Restarted,
        NotRestarted,
        SystemdCrashed,
        SystemdFailed,
    };
    Q_ENUM(Outcome)

    // The running restarter, or a new one that starts on the next event loop pass.
    static PipeWireRestarter* start();
    ~PipeWireRestarter() override;

Q_SIGNALS:
    void finished(PipeWireRestarter::Outcome outcome, int exitCode);

private:
    enum class RunResult {
        NotAvailable,
        FailedToStart,
        Crashed,
        Exited,
    };
    enum class Verb {
        Status,
        Restart,
        Start,
    };
    using Done = std::function<void(RunResult result, int exitCode)>;
    using ServiceArguments = std::function<QStringList(const QString& service, Verb verb)>;

    explicit PipeWireRestarter(QObject* parent);

    static bool succeeded(RunResult result, int exitCode);
    static QString findProgram(const QString& name);
    void run(const QString& name, const QStringList& arguments, const Done& done);
    bool startDetached(const PipeWireProcess& process);
    void finish(Outcome outcome, int exitCode = 0);

    void trySystemd();
    void tryDinit();
    void tryOpenRc();
    void restartServices(const QString& tool, const ServiceArguments& arguments, void (PipeWireRestarter::*next)());
    void noteStartedServices();
    void refreshStartedServices();
    void confirmStarted(const QString& service, int attemptsLeft);
    void trySupervised();
    void tryArtixLauncher();
    void tryGentooLauncher();
    void tryUnsupervised();
    void pollStopped();
    void startCore();
    void pollSocket();
    void pollExecStarted();
    void startRemaining();

    QString m_tool; // dinitctl or rc-service while restarting services
    ServiceArguments m_serviceArguments;
    QStringList m_serviceQueue;
    QStringList m_startedServices; // dependents running before pipewire's restart
    bool m_serviceOk = true;

    QList<PipeWireProcess> m_processes;
    QList<PipeWireProcess> m_stopping; // signalled, not yet confirmed gone
    QList<PipeWireProcess> m_toStart; // stopped by us, not yet started again
    bool m_killed = false;
    bool m_startFailed = false;
    bool m_finished = false;
    QTimer m_pollTimer;
    QElapsedTimer m_elapsed;

    static QPointer<PipeWireRestarter> s_running;
};
