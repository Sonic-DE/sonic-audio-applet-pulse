// SPDX-License-Identifier: LGPL-2.1-only OR LGPL-3.0-only OR LicenseRef-KDE-Accepted-LGPL
// SPDX-FileCopyrightText: 2026 Joseph Crowell <joseph.w.crowell@gmail.com>

#pragma once

#include <QList>
#include <QString>
#include <QStringList>

struct PipeWireProcess {
    qint64 pid = 0;
    qint64 ppid = 0;
    QString name; // command name: pipewire, pipewire-pulse or wireplumber
    QString parentName;
    QString grandparentName;
    QStringList arguments; // arguments[0] is the program as started
};

// This user's PipeWire processes that share our XDG_RUNTIME_DIR, so other logins stay untouched.
QList<PipeWireProcess> pipeWireProcesses();

// False when the process is gone, a zombie, or now has another command name.
bool isProcessRunning(qint64 pid, const QString& name);

// True when $XDG_RUNTIME_DIR/pipewire-0 accepts a connection.
bool pipeWireSocketAccepts();
