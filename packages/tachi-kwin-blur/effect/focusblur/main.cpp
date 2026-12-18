/*
    SPDX-FileCopyrightText: 2026 The Tachi project
    SPDX-License-Identifier: GPL-2.0-or-later
*/
#include "../focusblur.h"

namespace KWin
{

KWIN_EFFECT_FACTORY_SUPPORTED(TachiFocusBlurEffect, "metadata.json", return TachiFocusBlurEffect::supported();)

} // namespace KWin

#include "main.moc"
