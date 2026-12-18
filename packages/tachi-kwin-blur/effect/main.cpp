/*
    SPDX-FileCopyrightText: 2026 The Tachi project
    SPDX-License-Identifier: GPL-2.0-or-later
*/
#include "blur.h"

namespace KWin
{

KWIN_EFFECT_FACTORY_SUPPORTED(TachiBlurEffect, "metadata.json", return TachiBlurEffect::supported();)

} // namespace KWin

#include "main.moc"
