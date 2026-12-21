// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <effect/effecthandler.h>
#include <effect/effectwindow.h>

namespace KWin
{
// The two effects are separate plugins. The focus effect publishes the
// level it actually paints on their common EffectsHandler.
inline constexpr char wallpaperLevelProperty[] = "_tachiWallpaperBlurLevel";

inline bool wantsWallpaperBlur()
{
    const EffectWindow *w = effects->activeWindow();
    return w && !w->isDesktop() && !w->isDock() && !w->isMinimized() && !w->isDeleted()
        && (w->isNormalWindow() || w->isDialog());
}
}
