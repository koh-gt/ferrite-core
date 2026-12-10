// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QT_FEXT_FEXTSETTINGS_H
#define BITCOIN_QT_FEXT_FEXTSETTINGS_H

#include <QtGlobal>

QT_BEGIN_NAMESPACE
class QSettings;
QT_END_NAMESPACE

/**
 * The FEXT tab's settings: the one place that reads and writes the keys of the group "fext/" in the GUI settings
 * (QSettings, the store of ferrite-qt, one per network). No other file of the tab spells a key, so that a key's
 * name, type, default and range are found here.
 *
 * The rule for a stored value that is bad. QSettings is a file the user controls, and a damaged or hand-edited
 * file must not break the page: a value of the wrong type or out of range is replaced by the key's default and the
 * key is written again with that default, so that it is found good the next time.
 *
 * GUI thread only (QSettings is used from the thread that made the application).
 */
namespace fext {

//! How the message list is shown (fext/view).
enum class ListView {
    TABLE, //!< a table of one line per message, with columns (the default)
    CARDS, //!< chat cards: a header line and the message, one card per message
};

//! The settings of the tab that its page applies, as read from the GUI settings.
struct TabSettings {
    ListView view{ListView::TABLE};
};

/**
 * Reads every key of TabSettings, each with its type and range check; a bad value is replaced by the default and
 * the key rewritten. Called when a page is made.
 */
TabSettings ReadTabSettings(QSettings& settings);

//! Stores the view; the page calls it when the user switches.
void WriteView(QSettings& settings, ListView view);

} // namespace fext

#endif // BITCOIN_QT_FEXT_FEXTSETTINGS_H
