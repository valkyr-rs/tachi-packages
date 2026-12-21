/*
    Tachi Corners: rounds all four corners of app windows evenly.

    KDE's window manager can already clip a window to rounded corners; the
    Breeze frame only asks for a small curve, and none at the bottom when the
    window has no side borders. This sets one even, softer curve on every
    framed window, and leaves square the windows the frame wants square
    (maximised, full screen). The desktop's pop-ups are rounded the same way.
    Apps that draw their own frame (most GNOME apps) round their own corners
    and are left alone.

    It does almost no work while the screen is drawn: a window is only
    checked once, just before it is next drawn, after it appears, changes surface,
    or KDE resets its rounding (the frame changed, it was maximised or
    restored). Checking just before drawing means KDE has finished setting
    the window up, so the rounding sticks.

    SPDX-FileCopyrightText: 2026 The Tachi project
    SPDX-License-Identifier: GPL-2.0-or-later
*/
#include "corners.h"

#include <effect/effecthandler.h>
#include <effect/effectwindow.h>
#include <scene/windowitem.h>
#include <window.h>

#include <KConfigGroup>
#include <KSharedConfig>

#include <algorithm>

namespace KWin
{

TachiCornersEffect::TachiCornersEffect()
{
    reconfigure(ReconfigureAll);
    connect(effects, &EffectsHandler::windowAdded, this, &TachiCornersEffect::watch);
    connect(effects, &EffectsHandler::windowDeleted, this, [this](EffectWindow *w) {
        m_original.remove(w);
        m_pending.remove(w);
    });
    const auto windows = effects->stackingOrder();
    for (EffectWindow *w : windows) {
        watch(w);
    }
}

void TachiCornersEffect::watch(EffectWindow *w)
{
    // KDE puts the frame's own rounding back when the frame asks for a new
    // one.
    if (Window *window = w->window()) {
        const auto changed = [this, w]() { mark(w); };
        connect(window, &Window::borderRadiusChanged, this, changed);
        // WindowItemX11 reattaches the surface and resets the radius here.
        // The Wayland and internal items set it at construction.
        connect(window, &Window::surfaceChanged, this, changed);
        connect(window, &Window::windowClassChanged, this, changed);
    }
    connect(w, &EffectWindow::windowDecorationChanged, this, &TachiCornersEffect::mark);
    mark(w);
}

void TachiCornersEffect::mark(EffectWindow *w)
{
    m_pending.insert(w);
}

void TachiCornersEffect::prePaintWindow(RenderView *view, EffectWindow *w, WindowPrePaintData &data)
{
    if (m_pending.remove(w)) {
        apply(w);
    }
    effects->prePaintWindow(view, w, data);
}

TachiCornersEffect::~TachiCornersEffect()
{
    for (auto it = m_original.cbegin(); it != m_original.cend(); ++it) {
        if (WindowItem *item = it.key()->windowItem()) {
            item->windowContainer()->setBorderRadius(it.value());
        }
    }
}

bool TachiCornersEffect::supported()
{
    return effects->isOpenGLCompositing();
}

void TachiCornersEffect::reconfigure(ReconfigureFlags)
{
    const KConfigGroup group = KSharedConfig::openConfig(QStringLiteral("kwinrc"))->group(QStringLiteral("Effect-tachicorners"));
    m_radius = std::clamp(group.readEntry("Radius", 12.0), 0.0, 32.0);
    const auto windows = effects->stackingOrder();
    for (EffectWindow *w : windows) {
        mark(w);
    }
    effects->addRepaintFull();
}

bool TachiCornersEffect::isActive() const
{
    // Only part of drawing the screen while a window waits to be checked.
    return !m_pending.isEmpty();
}

bool TachiCornersEffect::blocksDirectScanout() const
{
    return false;
}

void TachiCornersEffect::apply(EffectWindow *w)
{
    WindowItem *item = w->windowItem();
    // Framed app windows, and the desktop's pop-ups (the Tachi menu, tray
    // and calendar), which otherwise keep square corners where they meet
    // the top bar.
    const bool popup = w->isAppletPopup()
        || (w->windowClass().contains(QLatin1String("plasmashell")) && !w->isDock() && !w->isDesktop());
    if (!item || w->isDeleted() || (!popup && !w->hasDecoration())) {
        return;
    }
    Item *container = item->windowContainer();
    const BorderRadius current = container->borderRadius();
    const BorderRadius ours(m_radius);
    if (current == ours) {
        return;
    }
    // The frame set its own rounding since we last looked (a new window, or it
    // was maximised or restored): remember it, then round only if the frame
    // wants round top corners at all. A square frame (a maximised window) is
    // left as it is, with no redraw.
    m_original.insert(w, current);
    if (!popup && current.topLeft() <= 0 && current.topRight() <= 0) {
        return;
    }
    container->setBorderRadius(ours);
    w->addRepaintFull();
}

} // namespace KWin
