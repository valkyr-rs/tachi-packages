/*
    Tachi Corners: rounds all four corners of app windows evenly.

    SPDX-FileCopyrightText: 2026 The Tachi project
    SPDX-License-Identifier: GPL-2.0-or-later
*/
#pragma once

#include <effect/effect.h>
#include <scene/borderradius.h>

#include <QHash>
#include <QSet>

namespace KWin
{

class TachiCornersEffect : public Effect
{
    Q_OBJECT

public:
    TachiCornersEffect();
    ~TachiCornersEffect() override;

    static bool supported();

    void reconfigure(ReconfigureFlags flags) override;
    void prePaintWindow(RenderView *view, EffectWindow *w, WindowPrePaintData &data) override;
    bool isActive() const override;
    // KWin assumes any effect in use draws over everything, and then gives
    // up the mouse pointer's own layer and full-screen apps' direct way to
    // the screen. Rounding is KWin's own, so nothing here needs that.
    bool blocksDirectScanout() const override;

private:
    void apply(EffectWindow *w);
    void watch(EffectWindow *w);
    void mark(EffectWindow *w);

    // The rounding the window frame asked for, kept so it can be put back.
    QHash<EffectWindow *, BorderRadius> m_original;
    // Windows to check just before they are next drawn.
    QSet<EffectWindow *> m_pending;
    double m_radius = 12.0; // from kwinrc [Effect-tachicorners] Radius
};

} // namespace KWin
