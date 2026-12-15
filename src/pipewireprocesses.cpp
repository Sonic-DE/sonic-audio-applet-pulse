// SPDX-License-Identifier: LGPL-2.1-only OR LGPL-3.0-only OR LicenseRef-KDE-Accepted-LGPL
// SPDX-FileCopyrightText: 2026 Joseph Crowell <joseph.w.crowell@gmail.com>

#include "pipewireprocesses.h"

#include <QByteArray>
#include <QFile>
#include <QtGlobal>

#include <cstring>

#include <sys/socket.h>
#include <sys/types.h>
#include <sys/un.h>
#include <unistd.h>

#if defined(Q_OS_LINUX)
#include <QDir>
#include <sys/stat.h>
#elif defined(Q_OS_FREEBSD)
#include <cerrno>
#include <vector>

#include <sys/param.h>
#include <sys/sysctl.h>
#include <sys/user.h>
#endif

using namespace Qt::StringLiterals;

namespace {
bool isPipeWireName(const QString& name)
{
    return name == "pipewire"_L1 || name == "pipewire-pulse"_L1 || name == "wireplumber"_L1;
}

QStringList splitNul(const QByteArray& data)
{
    QStringList result;
    for (const auto& part : data.split('\0')) {
        if (!part.isEmpty()) {
            result.append(QString::fromLocal8Bit(part));
        }
    }
    return result;
}

// An unreadable environment (empty data) never matches, so such a process is skipped.
bool sameSession(const QByteArray& environment)
{
    if (environment.isEmpty()) {
        return false;
    }
    const QByteArray ours = qgetenv("XDG_RUNTIME_DIR");
    const QByteArray key = QByteArrayLiteral("XDG_RUNTIME_DIR=");
    for (const auto& entry : environment.split('\0')) {
        if (entry.startsWith(key)) {
            return entry.mid(key.size()) == ours;
        }
    }
    return ours.isEmpty();
}

struct ProcessStat {
    bool valid = false;
    QString name;
    char state = 0;
    qint64 ppid = 0;
};

#if defined(Q_OS_LINUX)
QByteArray readProcFile(qint64 pid, const char* file)
{
    QFile f(u"/proc/%1/%2"_s.arg(pid).arg(QLatin1StringView(file)));
    if (!f.open(QIODevice::ReadOnly)) {
        return {};
    }
    return f.readAll();
}

// The command name sits in parentheses and may itself contain ')', so parse after the last one.
ProcessStat readStat(qint64 pid)
{
    ProcessStat stat;
    const QByteArray data = readProcFile(pid, "stat");
    const auto open = data.indexOf('(');
    const auto close = data.lastIndexOf(')');
    if (open < 0 || close < open) {
        return stat;
    }
    const auto fields = data.mid(close + 1).trimmed().split(' ');
    if (fields.size() < 2 || fields.at(0).isEmpty()) {
        return stat;
    }
    stat.name = QString::fromLocal8Bit(data.mid(open + 1, close - open - 1));
    stat.state = fields.at(0).at(0);
    stat.ppid = fields.at(1).toLongLong();
    stat.valid = true;
    return stat;
}
#elif defined(Q_OS_FREEBSD)
ProcessStat statFromInfo(const kinfo_proc& info)
{
    ProcessStat stat;
    stat.valid = true;
    stat.name = QString::fromLocal8Bit(info.ki_comm);
    stat.state = info.ki_stat == SZOMB ? 'Z' : 'R';
    stat.ppid = info.ki_ppid;
    return stat;
}

ProcessStat readStat(qint64 pid)
{
    int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PID, int(pid)};
    kinfo_proc info;
    size_t length = sizeof(info);
    if (sysctl(mib, 4, &info, &length, nullptr, 0) != 0 || length < sizeof(info)) {
        return {};
    }
    return statFromInfo(info);
}

QByteArray readProcString(qint64 pid, int what)
{
    int mib[4] = {CTL_KERN, KERN_PROC, what, int(pid)};
    size_t length = 0;
    if (sysctl(mib, 4, nullptr, &length, nullptr, 0) != 0 || length == 0) {
        return {};
    }
    QByteArray data(qsizetype(length), '\0');
    if (sysctl(mib, 4, data.data(), &length, nullptr, 0) != 0) {
        return {};
    }
    data.truncate(qsizetype(length));
    return data;
}
#endif

QString nameOf(qint64 pid)
{
    if (pid <= 0) {
        return {};
    }
    return readStat(pid).name;
}

void addIfPipeWire(QList<PipeWireProcess>& result, qint64 pid, const ProcessStat& stat, const QByteArray& arguments, const QByteArray& environment)
{
    if (!stat.valid || stat.state == 'Z' || !isPipeWireName(stat.name) || !sameSession(environment)) {
        return;
    }
    PipeWireProcess process;
    process.pid = pid;
    process.ppid = stat.ppid;
    process.name = stat.name;
    process.arguments = splitNul(arguments);
    if (process.arguments.isEmpty()) {
        return; // gone while reading
    }
    const ProcessStat parent = readStat(stat.ppid);
    process.parentName = parent.name;
    process.grandparentName = parent.valid ? nameOf(parent.ppid) : QString();
    result.append(process);
}
} // namespace

QList<PipeWireProcess> pipeWireProcesses()
{
    QList<PipeWireProcess> result;
#if defined(Q_OS_LINUX)
    const auto uid = getuid();
    const auto entries = QDir(u"/proc"_s).entryList(QDir::Dirs | QDir::NoDotAndDotDot);
    for (const auto& entry : entries) {
        bool ok = false;
        const qint64 pid = entry.toLongLong(&ok);
        if (!ok) {
            continue;
        }
        struct stat info;
        if (::stat(QFile::encodeName(u"/proc/"_s + entry).constData(), &info) != 0 || info.st_uid != uid) {
            continue;
        }
        const ProcessStat stat = readStat(pid);
        if (!stat.valid || !isPipeWireName(stat.name)) {
            continue;
        }
        addIfPipeWire(result, pid, stat, readProcFile(pid, "cmdline"), readProcFile(pid, "environ"));
    }
#elif defined(Q_OS_FREEBSD)
    int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_UID, int(getuid())};
    std::vector<kinfo_proc> infos;
    for (int attempt = 0; attempt < 2; ++attempt) {
        size_t length = 0;
        if (sysctl(mib, 4, nullptr, &length, nullptr, 0) != 0) {
            return result;
        }
        length += length / 4; // room for processes started in between
        infos.resize(length / sizeof(kinfo_proc) + 1);
        length = infos.size() * sizeof(kinfo_proc);
        if (sysctl(mib, 4, infos.data(), &length, nullptr, 0) == 0) {
            infos.resize(length / sizeof(kinfo_proc));
            break;
        }
        infos.clear();
        if (errno != ENOMEM) {
            return result;
        }
    }
    for (const auto& info : infos) {
        const ProcessStat stat = statFromInfo(info);
        if (stat.state == 'Z' || !isPipeWireName(stat.name)) {
            continue;
        }
        addIfPipeWire(result, info.ki_pid, stat, readProcString(info.ki_pid, KERN_PROC_ARGS), readProcString(info.ki_pid, KERN_PROC_ENV));
    }
#endif
    return result;
}

bool isProcessRunning(qint64 pid, const QString& name)
{
#if defined(Q_OS_LINUX) || defined(Q_OS_FREEBSD)
    const ProcessStat stat = readStat(pid);
    return stat.valid && stat.state != 'Z' && stat.name == name;
#else
    Q_UNUSED(pid)
    Q_UNUSED(name)
    return false;
#endif
}

bool pipeWireSocketAccepts()
{
    const QByteArray runtimeDir = qgetenv("XDG_RUNTIME_DIR");
    if (runtimeDir.isEmpty()) {
        return false;
    }
    const QByteArray path = runtimeDir + "/pipewire-0";
    sockaddr_un address{};
    if (size_t(path.size()) >= sizeof(address.sun_path)) {
        return false;
    }
    address.sun_family = AF_UNIX;
    std::memcpy(address.sun_path, path.constData(), size_t(path.size()));

    const int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        return false;
    }
    const bool connected = ::connect(fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0;
    ::close(fd);
    return connected;
}
