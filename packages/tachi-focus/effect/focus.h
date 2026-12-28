/*
    Tachi Focus, window side: tells tachi-focusd which apps are in front,
    which are on screen and which are hidden (minimised, or on another
    desktop or activity). It never paints, so it costs nothing per frame.

    SPDX-FileCopyrightText: 2026 The Tachi project
    SPDX-License-Identifier: GPL-2.0-or-later
*/
#pragma once

#include <effect/effect.h>

#include <QByteArray>
#include <QTimer>

namespace KWin
{

class TachiFocusEffect : public Effect
{
    Q_OBJECT

public:
    TachiFocusEffect();
    ~TachiFocusEffect() override;

    static bool supported()
    {
        return true;
    }
    bool isActive() const override
    {
        return false;
    }

private Q_SLOTS:
    void hello();

private:
    void track(EffectWindow *w);
    void schedule();
    void send(bool always);
    void emitStates(const QByteArray &records);

    QTimer m_timer;
    QByteArray m_last;
};

} // namespace KWin
