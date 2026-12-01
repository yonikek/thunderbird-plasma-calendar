/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once

#include <QLoggingCategory>

// Diagnostics of the Plasma-side provider. Debug and info messages are off by
// default; warnings are always shown. Enable the diagnostics with, for example,
// QT_LOGGING_RULES="org.kde.thunderbirdcalendar.debug=true" (see the README).
Q_DECLARE_LOGGING_CATEGORY(TBCalPlasma)
