/*
    SPDX-FileCopyrightText: 2026 The Tachi project
    SPDX-License-Identifier: GPL-2.0-or-later
*/
#include "focus.h"

#include <effect/effecthandler.h>
#include <effect/effectwindow.h>

#include <QDBusConnection>
#include <QDBusMessage>
#include <QHash>

#include <algorithm>

namespace KWin
{

// One D-Bus signal carries every app with a window, as 5-byte records:
// the process id (32 bits, little-endian) and its state, 2 in front,
// 1 on screen, 0 hidden. tachi-focusd reads it (and checks it came from
// KWin). A whole list each time, so a missed signal costs nothing.
static const QString path = QStringLiteral("/org/tachi/Focus");
static const QString iface = QStringLiteral("org.tachi.Focus");

TachiFocusEffect::TachiFocusEffect()
{
    // Coalesce a burst without letting continuous activity postpone focus.
    m_timer.setSingleShot(true);
    m_timer.setTimerType(Qt::PreciseTimer);
    m_timer.setInterval(8);
    connect(&m_timer, &QTimer::timeout, this, [this]() {
        send(false);
    });

    connect(effects, &EffectsHandler::windowAdded, this, [this](EffectWindow *w) {
        track(w);
        schedule();
    });
    connect(effects, &EffectsHandler::windowClosed, this, &TachiFocusEffect::schedule);
    connect(effects, &EffectsHandler::windowActivated, this, &TachiFocusEffect::schedule);
    connect(effects, &EffectsHandler::desktopChanged, this, &TachiFocusEffect::schedule);
    connect(effects, &EffectsHandler::currentActivityChanged, this, &TachiFocusEffect::schedule);
    const auto windows = effects->stackingOrder();
    for (EffectWindow *w : windows) {
        track(w);
    }

    // tachi-focusd says Hello when it starts: it gets the whole list.
    QDBusConnection::sessionBus().connect(QString(), path, iface, QStringLiteral("Hello"), this, SLOT(hello()));
    schedule();
}

// Switched off or KWin is closing: nobody follows the windows any more. An
// empty list puts every app back to normal instead of leaving hidden ones slow.
TachiFocusEffect::~TachiFocusEffect()
{
    emitStates(QByteArray());
}

void TachiFocusEffect::hello()
{
    send(true);
}

void TachiFocusEffect::track(EffectWindow *w)
{
    connect(w, &EffectWindow::minimizedChanged, this, &TachiFocusEffect::schedule);
    connect(w, &EffectWindow::windowDesktopsChanged, this, &TachiFocusEffect::schedule);
}

void TachiFocusEffect::schedule()
{
    if (!m_timer.isActive()) {
        m_timer.start();
    }
}

void TachiFocusEffect::send(bool always)
{
    QHash<quint32, char> state;
    const EffectWindow *active = effects->activeWindow();
    const auto windows = effects->stackingOrder();
    for (const EffectWindow *w : windows) {
        if (w->isDeleted() || !(w->isNormalWindow() || w->isDialog())) {
            continue;
        }
        const pid_t pid = w->pid();
        if (pid <= 0) {
            continue;
        }
        char s = 0;
        if (w == active) {
            s = 2;
        } else if (!w->isMinimized() && w->isOnCurrentDesktop() && w->isOnCurrentActivity()) {
            s = 1;
        }
        // An app's state is its most visible window's.
        auto it = state.find(quint32(pid));
        if (it == state.end()) {
            state.insert(quint32(pid), s);
        } else {
            *it = std::max(*it, s);
        }
    }

    // Sorted, so the same windows give the same bytes and nothing is sent.
    QList<quint32> pids = state.keys();
    std::sort(pids.begin(), pids.end());
    QByteArray records;
    records.reserve(pids.size() * 5);
    for (quint32 pid : pids) {
        for (int shift = 0; shift < 32; shift += 8) {
            records.append(char((pid >> shift) & 0xff));
        }
        records.append(state.value(pid));
    }
    if (!always && records == m_last) {
        return;
    }
    m_last = records;
    emitStates(records);
}

void TachiFocusEffect::emitStates(const QByteArray &records)
{
    QDBusMessage msg = QDBusMessage::createSignal(path, iface, QStringLiteral("States"));
    msg << records;
    QDBusConnection::sessionBus().send(msg);
}

} // namespace KWin
