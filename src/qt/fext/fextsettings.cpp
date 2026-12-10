// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <qt/fext/fextsettings.h>

#include <QSettings>
#include <QString>
#include <QVariant>

namespace fext {
namespace {

//! The keys, all in the group "fext/" of the GUI settings.
QString ViewKey() { return QStringLiteral("fext/view"); }

//! The stored texts of the two views.
QString ViewText(ListView view)
{
    return view == ListView::CARDS ? QStringLiteral("cards") : QStringLiteral("table");
}

} // namespace

TabSettings ReadTabSettings(QSettings& settings)
{
    TabSettings read;
    // fext/view: the text "table" or "cards"; anything else is the default, and is replaced by it. A missing key is
    // the default too, and stays missing.
    if (settings.contains(ViewKey())) {
        const QVariant view{settings.value(ViewKey())};
        if (view.type() == QVariant::String && view.toString() == ViewText(ListView::CARDS)) {
            read.view = ListView::CARDS;
        } else if (view.type() != QVariant::String || view.toString() != ViewText(ListView::TABLE)) {
            WriteView(settings, read.view);
        }
    }
    return read;
}

void WriteView(QSettings& settings, ListView view)
{
    settings.setValue(ViewKey(), ViewText(view));
}

} // namespace fext
