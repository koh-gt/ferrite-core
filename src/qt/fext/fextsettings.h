// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QT_FEXT_FEXTSETTINGS_H
#define BITCOIN_QT_FEXT_FEXTSETTINGS_H

#include <opreturn/options.h>

#include <cstdint>

#include <QString>
#include <QtGlobal>

class ArgsManager;

QT_BEGIN_NAMESPACE
class QSettings;
QT_END_NAMESPACE

/**
 * The FEXT tab's settings: the one place that reads and writes the keys of the group "fext/" in the GUI settings
 * (QSettings, the store of ferrite-qt, one per network). No other file of the tab spells a key, so that a key's
 * name, type, default and range are found here. It also reads the options of the command line and ferrite.conf
 * that the tab shows (ReadStartOptions).
 *
 * Two kinds of keys. The tab's own (TabSettings) take effect in the page. The choices for the OP_RETURN index
 * (fext/record, fext/mempool, fext/maxSize, opreturn::StoredChoices) are given to the index at the next start (the
 * extension reads them after the node's base initialization) and are stored when the user makes them in the
 * history or settings dialog, not when the index confirms them; while the program runs the index takes the
 * choice through its own switch.
 *
 * The rule for a stored value that is bad. QSettings is a file the user controls, and a damaged or hand-edited
 * file must not break the page: a value of the wrong type or out of range is replaced by the key's default and the
 * key is written again with that default, so that it is found good the next time. Booleans and numbers are read in
 * every form QSettings gives them back in: a settings file in the INI format and the Windows registry return them
 * as text ("true", "42").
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
    //! The introduction to FEXT was closed for good (fext/introShown).
    bool intro_shown{false};
    //! The FEXT button shows the number of new messages while the page is not seen (fext/showUnread).
    bool show_unread{true};
    //! A list scrolled to its bottom follows new messages (fext/followNewest).
    bool follow_newest{true};
    //! A text search looks at the whole of a long message, not only at its first 64 KiB (fext/searchWhole).
    bool search_whole{false};
    //! Of messages with the same text, only the first one read is shown (fext/hideRepeated).
    bool hide_repeated{false};
    //! Only messages of plain ASCII text are shown (fext/asciiOnly).
    bool ascii_only{false};
    //! Messages whose transaction paid less are hidden, in atoms per 1,000 virtual bytes, 0 (none) to
    //! fext::MAX_MIN_FEE_RATE (fext/minFeeRate).
    int64_t min_fee_rate{0};
};

/**
 * Reads every key of TabSettings, each with its type and range check; a bad value is replaced by the default and
 * the key rewritten. Called when a page is made.
 */
TabSettings ReadTabSettings(QSettings& settings);

//! Stores the view; the page calls it when the user switches.
void WriteView(QSettings& settings, ListView view);
//! Stores that the introduction was closed for good.
void WriteIntroShown(QSettings& settings);
//! Store the choices of the settings dialog.
void WriteShowUnread(QSettings& settings, bool show);
void WriteFollowNewest(QSettings& settings, bool follow);
void WriteSearchWhole(QSettings& settings, bool whole);
void WriteHideRepeated(QSettings& settings, bool hide);
void WriteAsciiOnly(QSettings& settings, bool only);
void WriteMinFeeRate(QSettings& settings, int64_t rate);

/**
 * The choices for the index, each read in the form QSettings stores it in: fext/record and fext/mempool when a
 * boolean or the text "true" or "false"; fext/maxSize (MiB) when a whole number, or its decimal text, that fits an
 * int64_t. A value of another type is no choice; whether a size limit may be set is for opreturn::ResolveOptions to
 * say.
 */
opreturn::StoredChoices ReadStoredChoices(const QSettings& settings);

/**
 * The rule for a bad stored value, for the choices for the index: a value ReadStoredChoices takes as no choice, and
 * a size limit that may not be set (not 0 and not from MIN_MAX_SIZE_MIB to MAX_MAX_SIZE_MIB), is removed, which is
 * what the default of these keys is (no choice). Called when a page is made.
 */
void CheckStoredChoices(QSettings& settings);

//! Store the choices the user made for the index.
void WriteRecordChoice(QSettings& settings, bool keep);
void WriteMempoolChoice(QSettings& settings, bool show);
void WriteSizeLimitChoice(QSettings& settings, int64_t mib);

/**
 * The options the program was started with that the tab shows. The page cannot ask the index for them: the index
 * tells only which of its options are set (RecordStatus::explicit_options), not their values, and -blocksonly is
 * the node's.
 */
struct StartOptions {
    //! -blocksonly: the node receives no unconfirmed transactions.
    bool blocks_only{false};
    //! The option that rebuilds the index at every start is set to a true value, under either of its names.
    bool reindex{false};
    /**
     * Each option of the index that a switch of the tab can change, as the note under that switch names it: its
     * first name and the value it was read with ("-opreturnindex=0", "-opreturnmaxsize=2048"), whichever of its
     * names was set; its first name alone when it is not set or its value cannot be read.
     */
    QString record_setting;
    QString mempool_setting;
    QString max_size_setting;
    //! The node's prune target in bytes, for the explanation of history that a pruned node misses: 0 without
    //! pruning, the largest uint64_t with manual pruning.
    uint64_t prune_target_bytes{0};
};

//! Reads the start options from the node's arguments. Never throws. Called once, after the node's base
//! initialization (the arguments do not change while the program runs).
StartOptions ReadStartOptions(const ArgsManager& args);

} // namespace fext

#endif // BITCOIN_QT_FEXT_FEXTSETTINGS_H
