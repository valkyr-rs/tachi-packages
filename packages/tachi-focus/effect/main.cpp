/*
    SPDX-FileCopyrightText: 2026 The Tachi project
    SPDX-License-Identifier: GPL-2.0-or-later
*/
#include "focus.h"

namespace KWin
{

KWIN_EFFECT_FACTORY_SUPPORTED(TachiFocusEffect, "metadata.json", return TachiFocusEffect::supported();)

} // namespace KWin

#include "main.moc"
