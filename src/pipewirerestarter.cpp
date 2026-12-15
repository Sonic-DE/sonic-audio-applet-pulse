// SPDX-License-Identifier: LGPL-2.1-only OR LGPL-3.0-only OR LicenseRef-KDE-Accepted-LGPL
// SPDX-FileCopyrightText: 2026 Joseph Crowell <joseph.w.crowell@gmail.com>

#include "pipewirerestarter.h"

#include <QCoreApplication>
#include <QDir>
#include <QFileInfo>
#include <QProcess>
#include <QStandardPaths>

#include <Sonic/Logging/Log>

#include <algorithm>
#include <memory>
#include <utility>

#include <signal.h>
#include <sys/types.h>

using namespace std::chrono_literals;
using namespace Qt::StringLiterals;

QPointer<PipeWireRestarter> PipeWireRestarter::s_running;

namespace {
constexpr auto POLL_INTERVAL = 100ms;
constexpr qint64 TERM_WAIT_MS = 3000;
constexpr qint64 KILL_WAIT_MS = 4000; // total, including the time before SIGKILL
constexpr qint64 SOCKET_WAIT_MS = 5000;
constexpr qint64 EXEC_WAIT_MS = 2000; // for pipewire's context.exec to bring the others back
constexpr auto CONFIRM_INTERVAL = 200ms;
constexpr int CONFIRM_ATTEMPTS = 25; // with the interval: 5 s for a dependent to come back

const auto PIPEWIRE = u"pipewire"_s;
const auto PIPEWIRE_PULSE = u"pipewire-pulse"_s;
const auto WIREPLUMBER = u"wireplumber"_s;

bool isSupervised(const PipeWireProcess& process)
{
    for (const auto& name : {process.parentName, process.grandparentName}) {
        if (name == "runsv"_L1 || name == "s6-supervise"_L1) {
            return true;
        }
    }
    return false;
}

// pipewire-pulse may run as `pipewire -c pipewire-pulse.conf`; only a plain pipewire is the core.
bool isCore(const PipeWireProcess& process)
{
    if (process.name != PIPEWIRE) {
        return false;
    }
    const auto arguments = process.arguments.mid(1);
    for (const auto& argument : arguments) {
        if (argument == "-c"_L1 || argument == "--config"_L1 || argument.startsWith("--config="_L1)) {
            return false;
        }
    }
    return true;
}

void sendSignal(const PipeWireProcess& process, int signal)
{
    if (!isProcessRunning(process.pid, process.name)) {
        return;
    }
    sonicInfo() << "Sending" << (signal == SIGKILL ? "SIGKILL" : "SIGTERM") << "to" << process.name << process.pid;
    ::kill(pid_t(process.pid), signal);
}
} // namespace

PipeWireRestarter* PipeWireRestarter::start()
{
    if (s_running) {
        return s_running;
    }
    auto restarter = new PipeWireRestarter(QCoreApplication::instance());
    s_running = restarter;
    // Queued, so the caller can connect to finished() before anything can emit it.
    QMetaObject::invokeMethod(restarter, &PipeWireRestarter::trySystemd, Qt::QueuedConnection);
    return restarter;
}

PipeWireRestarter::PipeWireRestarter(QObject* parent)
    : QObject(parent)
    , m_processes(pipeWireProcesses())
{
    for (const auto& process : std::as_const(m_processes)) {
        sonicInfo() << "Found" << process.name << process.pid << "parent" << process.parentName << "grandparent" << process.grandparentName
                    << process.arguments;
    }
}

PipeWireRestarter::~PipeWireRestarter()
{
    const auto processes = findChildren<QProcess*>(Qt::FindDirectChildrenOnly);
    for (auto* process : processes) {
        process->disconnect(this);
        sonicWarning() << "Quitting while" << process->program() << "still runs; stopping it";
        delete process;
    }

    if (!m_toStart.isEmpty()) {
        sonicWarning() << "Quitting during a PipeWire restart; starting the stopped processes now";
        for (const auto& process : std::as_const(m_stopping)) {
            sendSignal(process, SIGKILL);
        }
        for (const auto& process : std::as_const(m_toStart)) {
            startDetached(process);
        }
    }
}

bool PipeWireRestarter::succeeded(RunResult result, int exitCode)
{
    return result == RunResult::Exited && exitCode == 0;
}

QString PipeWireRestarter::findProgram(const QString& name)
{
    QString program = QStandardPaths::findExecutable(name);
    if (program.isEmpty() && (name == "systemctl"_L1 || name == "dinitctl"_L1 || name == "rc-service"_L1)) {
        // A desktop session's PATH may lack the sbin folders.
        program = QStandardPaths::findExecutable(name, {u"/usr/sbin"_s, u"/sbin"_s, u"/usr/local/sbin"_s});
    }
    return program;
}

void PipeWireRestarter::run(const QString& name, const QStringList& arguments, const Done& done)
{
    const QString program = findProgram(name);
    if (program.isEmpty()) {
        sonicInfo() << name << "not found";
        done(RunResult::NotAvailable, 0);
        return;
    }

    auto process = new QProcess(this);
    process->setProgram(program);
    process->setArguments(arguments);
    process->setStandardInputFile(QProcess::nullDevice());
    process->setStandardOutputFile(QProcess::nullDevice());
    process->setStandardErrorFile(QProcess::nullDevice());

    auto handled = std::make_shared<bool>(false);
    connect(process, &QObject::destroyed, [program] {
        sonicDebug() << "Released the process object of" << program;
    });
    connect(process, &QProcess::finished, this, [process, program, arguments, done, handled](int exitCode, QProcess::ExitStatus status) {
        if (*handled) {
            return;
        }
        *handled = true;
        process->deleteLater();
        if (status == QProcess::CrashExit) {
            sonicWarning() << program << arguments << "crashed";
            done(RunResult::Crashed, 0);
            return;
        }
        if (exitCode != 0) {
            // Status checks exit non-zero by design; callers warn when it matters.
            sonicInfo() << program << arguments << "exited with code" << exitCode;
        }
        done(RunResult::Exited, exitCode);
    });
    connect(process, &QProcess::errorOccurred, this, [process, program, done, handled](QProcess::ProcessError error) {
        if (error != QProcess::FailedToStart || *handled) {
            return;
        }
        *handled = true;
        process->deleteLater();
        sonicWarning() << "Failed to start" << program << process->errorString();
        done(RunResult::FailedToStart, 0);
    });

    sonicInfo() << "Running" << program << arguments;
    process->start();
}

bool PipeWireRestarter::startDetached(const PipeWireProcess& process)
{
    const QString first = process.arguments.value(0);
    const QString program = QDir::isAbsolutePath(first) ? first : findProgram(process.name);
    if (program.isEmpty()) {
        sonicWarning() << "Can't find the program to start" << process.name;
        m_startFailed = true;
        return false;
    }

    QProcess starter;
    starter.setProgram(program);
    starter.setArguments(process.arguments.mid(1));
    starter.setStandardInputFile(QProcess::nullDevice());
    starter.setStandardOutputFile(QProcess::nullDevice());
    starter.setStandardErrorFile(QProcess::nullDevice());
    qint64 pid = 0;
    if (!starter.startDetached(&pid)) {
        sonicWarning() << "Failed to start" << program << starter.errorString();
        m_startFailed = true;
        return false;
    }
    sonicInfo() << "Started" << program << process.arguments.mid(1) << "as" << pid << "with the environment of System Settings";
    return true;
}

void PipeWireRestarter::finish(Outcome outcome, int exitCode)
{
    if (m_finished) {
        return;
    }
    m_finished = true;
    m_pollTimer.stop();
    sonicInfo() << "PipeWire restart finished:" << outcome << exitCode;
    if (s_running == this) {
        s_running.clear();
    }
    Q_EMIT finished(outcome, exitCode);
    deleteLater();
}

void PipeWireRestarter::trySystemd()
{
    if (!QFileInfo::exists(u"/run/systemd/system"_s)) {
        tryDinit();
        return;
    }
    sonicInfo() << "Trying systemd user units";
    run(u"systemctl"_s,
        {u"--user"_s, u"restart"_s, u"wireplumber.service"_s, u"pipewire.service"_s},
        [this](RunResult result, int exitCode) {
            switch (result) {
            case RunResult::NotAvailable:
            case RunResult::FailedToStart:
                tryDinit();
                return;
            case RunResult::Crashed:
                finish(Outcome::SystemdCrashed);
                return;
            case RunResult::Exited:
                finish(exitCode == 0 ? Outcome::Restarted : Outcome::SystemdFailed, exitCode);
                return;
            }
        });
}

void PipeWireRestarter::tryDinit()
{
    restartServices(
        u"dinitctl"_s,
        [](const QString& service, Verb verb) {
            switch (verb) {
            case Verb::Status:
                return QStringList{u"is-started"_s, service};
            case Verb::Restart:
                return QStringList{u"restart"_s, service};
            case Verb::Start:
                break;
            }
            return QStringList{u"start"_s, service};
        },
        &PipeWireRestarter::tryOpenRc);
}

void PipeWireRestarter::tryOpenRc()
{
    if (!QFileInfo::exists(u"/run/openrc"_s)) {
        trySupervised();
        return;
    }
    restartServices(
        u"rc-service"_s,
        [](const QString& service, Verb verb) {
            switch (verb) {
            case Verb::Status:
                return QStringList{u"--user"_s, service, u"status"_s};
            case Verb::Restart:
                return QStringList{u"--user"_s, service, u"restart"_s};
            case Verb::Start:
                break;
            }
            return QStringList{u"--user"_s, service, u"start"_s};
        },
        &PipeWireRestarter::trySupervised);
}

void PipeWireRestarter::restartServices(const QString& tool, const ServiceArguments& arguments, void (PipeWireRestarter::*next)())
{
    m_tool = tool;
    m_serviceArguments = arguments;
    run(tool, arguments(PIPEWIRE, Verb::Status), [this, next](RunResult result, int exitCode) {
        if (!succeeded(result, exitCode)) {
            sonicInfo() << m_tool << "doesn't run a pipewire service";
            (this->*next)();
            return;
        }
        sonicInfo() << "Restarting PipeWire through" << m_tool;
        m_serviceOk = true;
        m_serviceQueue = {PIPEWIRE_PULSE, WIREPLUMBER};
        m_startedServices.clear();
        noteStartedServices();
    });
}

void PipeWireRestarter::noteStartedServices()
{
    if (m_serviceQueue.isEmpty()) {
        run(m_tool, m_serviceArguments(PIPEWIRE, Verb::Restart), [this](RunResult result, int exitCode) {
            if (!succeeded(result, exitCode)) {
                sonicWarning() << "Restarting the pipewire service failed";
                m_serviceOk = false;
            }
            m_serviceQueue = m_startedServices;
            refreshStartedServices();
        });
        return;
    }
    const QString service = m_serviceQueue.takeFirst();
    run(m_tool, m_serviceArguments(service, Verb::Status), [this, service](RunResult result, int exitCode) {
        if (succeeded(result, exitCode)) {
            m_startedServices.append(service);
        }
        noteStartedServices();
    });
}

// Restart what pipewire's restart left running, start what it stopped.
void PipeWireRestarter::refreshStartedServices()
{
    if (m_serviceQueue.isEmpty()) {
        finish(m_serviceOk ? Outcome::Restarted : Outcome::NotRestarted);
        return;
    }
    const QString service = m_serviceQueue.takeFirst();
    run(m_tool, m_serviceArguments(service, Verb::Status), [this, service](RunResult result, int exitCode) {
        const Verb verb = succeeded(result, exitCode) ? Verb::Restart : Verb::Start;
        run(m_tool, m_serviceArguments(service, verb), [this, service](RunResult result, int exitCode) {
            if (!succeeded(result, exitCode)) {
                sonicInfo() << "Bringing back the" << service << "service didn't succeed at once; checking its status";
            }
            confirmStarted(service, CONFIRM_ATTEMPTS);
        });
    });
}

// The service manager may still be bringing a dependent back from pipewire's restart (OpenRC reports it
// as starting and refuses a second start), so judge by its status, not by our own command.
void PipeWireRestarter::confirmStarted(const QString& service, int attemptsLeft)
{
    run(m_tool, m_serviceArguments(service, Verb::Status), [this, service, attemptsLeft](RunResult result, int exitCode) {
        if (succeeded(result, exitCode)) {
            refreshStartedServices();
            return;
        }
        if (attemptsLeft > 0) {
            QTimer::singleShot(CONFIRM_INTERVAL, this, [this, service, attemptsLeft] {
                confirmStarted(service, attemptsLeft - 1);
            });
            return;
        }
        sonicWarning() << "The" << service << "service isn't running after bringing it back";
        m_serviceOk = false;
        refreshStartedServices();
    });
}

void PipeWireRestarter::trySupervised()
{
    const bool supervised = std::any_of(m_processes.cbegin(), m_processes.cend(), [](const PipeWireProcess& process) {
        return process.name == PIPEWIRE && isSupervised(process);
    });
    if (!supervised) {
        tryArtixLauncher();
        return;
    }
    sonicInfo() << "PipeWire runs under runit or s6; stopping it so the supervisor restarts it";
    for (const auto& process : std::as_const(m_processes)) {
        if (isSupervised(process)) {
            sendSignal(process, SIGTERM);
        }
    }
    finish(Outcome::Restarted);
}

void PipeWireRestarter::tryArtixLauncher()
{
    const bool hasPipeWire = std::any_of(m_processes.cbegin(), m_processes.cend(), [](const PipeWireProcess& process) {
        return process.name == PIPEWIRE;
    });
    if (!hasPipeWire || findProgram(u"artix-pipewire-launcher"_s).isEmpty()) {
        tryGentooLauncher();
        return;
    }
    sonicInfo() << "Trying artix-pipewire-launcher";
    run(u"artix-pipewire-launcher"_s, {u"restart"_s}, [this](RunResult result, int exitCode) {
        if (succeeded(result, exitCode)) {
            finish(Outcome::Restarted);
            return;
        }
        tryGentooLauncher();
    });
}

void PipeWireRestarter::tryGentooLauncher()
{
    const bool launcherLayout = std::any_of(m_processes.cbegin(), m_processes.cend(), [](const PipeWireProcess& process) {
        return process.name == PIPEWIRE && process.parentName == WIREPLUMBER;
    });
    const QString launcher = findProgram(u"gentoo-pipewire-launcher"_s);
    if (!launcherLayout || launcher.isEmpty()) {
        tryUnsupervised();
        return;
    }
    // The script ends by exec'ing wireplumber and never exits, so it can't be waited for.
    sonicInfo() << "Restarting PipeWire through" << launcher;
    QProcess starter;
    starter.setProgram(launcher);
    starter.setArguments({u"restart"_s});
    starter.setStandardInputFile(QProcess::nullDevice());
    starter.setStandardOutputFile(QProcess::nullDevice());
    starter.setStandardErrorFile(QProcess::nullDevice());
    if (starter.startDetached()) {
        finish(Outcome::Restarted);
        return;
    }
    sonicWarning() << "Failed to start" << launcher << starter.errorString();
    tryUnsupervised();
}

void PipeWireRestarter::tryUnsupervised()
{
    const bool hasPipeWire = std::any_of(m_processes.cbegin(), m_processes.cend(), [](const PipeWireProcess& process) {
        return process.name == PIPEWIRE;
    });
    if (!hasPipeWire) {
        sonicWarning() << "No way found to restart PipeWire; nothing was restarted";
        finish(Outcome::NotRestarted);
        return;
    }

    sonicInfo() << "Restarting this session's PipeWire processes directly";
    QList<PipeWireProcess> kept;
    for (const auto& process : std::as_const(m_processes)) {
        // Processes pipewire started itself (context.exec) come back with it.
        if (process.parentName != PIPEWIRE) {
            kept.append(process);
        }
    }

    m_stopping.clear();
    for (const auto& process : std::as_const(m_processes)) {
        if (isProcessRunning(process.pid, process.name)) {
            sendSignal(process, SIGTERM);
            m_stopping.append(process);
        }
    }
    m_toStart = kept;
    m_killed = false;
    m_elapsed.start();

    disconnect(&m_pollTimer, nullptr, this, nullptr);
    connect(&m_pollTimer, &QTimer::timeout, this, &PipeWireRestarter::pollStopped);
    m_pollTimer.start(POLL_INTERVAL);
    pollStopped();
}

void PipeWireRestarter::pollStopped()
{
    m_stopping.removeIf([](const PipeWireProcess& process) {
        return !isProcessRunning(process.pid, process.name);
    });
    if (m_stopping.isEmpty()) {
        m_pollTimer.stop();
        startCore();
        return;
    }
    if (!m_killed && m_elapsed.elapsed() >= TERM_WAIT_MS) {
        sonicWarning() << "PipeWire processes ignored SIGTERM; killing them";
        for (const auto& process : std::as_const(m_stopping)) {
            sendSignal(process, SIGKILL);
        }
        m_killed = true;
    } else if (m_killed && m_elapsed.elapsed() >= KILL_WAIT_MS) {
        for (const auto& process : std::as_const(m_stopping)) {
            sonicWarning() << process.name << process.pid << "is still running; not restarting";
        }
        m_toStart.clear(); // the old processes still run, so audio isn't gone
        finish(Outcome::NotRestarted);
    }
}

void PipeWireRestarter::startCore()
{
    bool startedCore = false;
    for (auto it = m_toStart.begin(); it != m_toStart.end();) {
        if (isCore(*it)) {
            startDetached(*it);
            startedCore = true;
            it = m_toStart.erase(it);
        } else {
            ++it;
        }
    }
    if (!startedCore) {
        startRemaining();
        return;
    }
    m_elapsed.start();
    disconnect(&m_pollTimer, nullptr, this, nullptr);
    connect(&m_pollTimer, &QTimer::timeout, this, &PipeWireRestarter::pollSocket);
    m_pollTimer.start(POLL_INTERVAL);
    pollSocket();
}

void PipeWireRestarter::pollSocket()
{
    const bool accepts = pipeWireSocketAccepts();
    if (!accepts && m_elapsed.elapsed() < SOCKET_WAIT_MS) {
        return;
    }
    if (!accepts) {
        sonicWarning() << "PipeWire's socket didn't accept connections in time; starting the rest anyway";
    }
    m_elapsed.start();
    disconnect(&m_pollTimer, nullptr, this, nullptr);
    connect(&m_pollTimer, &QTimer::timeout, this, &PipeWireRestarter::pollExecStarted);
    pollExecStarted();
}

// pipewire's context.exec may start the others again; on FreeBSD they don't even stay its children.
// Start only what hasn't come back by itself, so nothing runs twice.
void PipeWireRestarter::pollExecStarted()
{
    const auto running = pipeWireProcesses();
    m_toStart.removeIf([&running](const PipeWireProcess& wanted) {
        const bool back = std::any_of(running.cbegin(), running.cend(), [&wanted](const PipeWireProcess& process) {
            return process.name == wanted.name && process.arguments.mid(1) == wanted.arguments.mid(1);
        });
        if (back) {
            sonicInfo() << wanted.name << wanted.arguments.mid(1) << "came back by itself";
        }
        return back;
    });
    if (m_toStart.isEmpty() || m_elapsed.elapsed() >= EXEC_WAIT_MS) {
        m_pollTimer.stop();
        startRemaining();
    }
}

void PipeWireRestarter::startRemaining()
{
    const auto remaining = std::exchange(m_toStart, {});
    for (const auto& process : remaining) {
        startDetached(process);
    }
    finish(m_startFailed ? Outcome::NotRestarted : Outcome::Restarted);
}

#include "moc_pipewirerestarter.cpp"
