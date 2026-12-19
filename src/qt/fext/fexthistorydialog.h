// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QT_FEXT_FEXTHISTORYDIALOG_H
#define BITCOIN_QT_FEXT_FEXTHISTORYDIALOG_H

#include <interfaces/opreturn.h>
#include <qt/fext/fextsettings.h>

#include <cstdint>

#include <QDialog>

namespace Ui {
class FextHistoryDialog;
}

/**
 * "History on this computer": what the OP_RETURN index (the FEXT record) holds on this computer, and its switches.
 *
 * It shows the index's state, its size and size limit, how many messages it holds, which blocks, and the ranges of
 * the history that are missing (the newest MAX_LISTED_RANGES of them, with the reason of each); and it offers the
 * switches that work while the program runs: keep the record or not, show unconfirmed messages or not, the size
 * limit (in MiB; 0 for none), and Rebuild. Under each switch whose option was set on the command line or in
 * ferrite.conf, a note says so and that the choice here lasts until the program restarts. The size limit takes the
 * mouse wheel only while it has the keyboard focus: a limit below the record's size removes history at once, and a
 * turn of the wheel over the dialog must not do that.
 *
 * Who does what. The dialog knows nothing of the index: the page (fextpage.h) gives it the facts it shows
 * (showFacts, at each notification of the index and once a second while the index sends none), and carries out
 * what the user chooses, which the dialog signals. So the page stays the one place that calls the index and stores
 * the choices, and the dialog cannot outlive what it would call: it is a child of the page and goes with it. A
 * switch is enabled only while the index acts on it (the node is known and the index has not stopped, and for the
 * record not while it has failed: Rebuild makes it again). After a choice the dialog does not assume its effect:
 * the page tells it what each switch shows (fextpendingswitch.h).
 *
 * GUI thread only. It never waits and holds nothing of the index but the snapshot it was last given.
 */
class FextHistoryDialog : public QDialog
{
    Q_OBJECT

public:
    //! What the dialog shows: the index's state as the page last heard it.
    struct Facts {
        //! The page has had the index: `status` is the index's, as last reported.
        bool has_status{false};
        //! The page holds the index now (it lets go of it when the program quits).
        bool attached{false};
        opreturn::RecordStatus status;
        //! The snapshot of what the index shows: its gaps. Null until the page has the index.
        opreturn::VisibilityRef visibility;
        //! What the two switches show: the record is kept, the unconfirmed messages are shown.
        bool record_kept{false};
        bool mempool_on{false};
        fext::StartOptions options;
    };

    //! The most ranges of missing history the dialog lists: the newest ones.
    static constexpr int MAX_LISTED_RANGES{100};

    explicit FextHistoryDialog(QWidget* parent);
    ~FextHistoryDialog();

    //! Shows the facts. The list of missing ranges is made again only when the snapshot changed.
    void showFacts(const Facts& facts);
    //! The index refused the size limit chosen (setMaxSize returned false): the limit shown is the index's again.
    void refuseSizeLimit();

protected:
    //! Keeps the mouse wheel from the size limit while the box does not have the keyboard focus.
    bool eventFilter(QObject* watched, QEvent* event) override;

Q_SIGNALS:
    //! The user switched the record on or off.
    void recordSwitched(bool keep);
    //! The user switched the unconfirmed messages on or off.
    void mempoolSwitched(bool show);
    //! The user chose a size limit, in MiB (0: none).
    void sizeLimitChosen(qint64 mib);
    //! The user asked to rebuild the record (the page asks to confirm first).
    void rebuildRequested();

private:
    void showState();
    void showSwitches();
    void showGaps();
    //! Shows the index's size limit in the spin box, when it changed or when `force`: a value the user is typing is
    //! not overwritten by a notification that did not change the limit.
    void showSizeLimit(bool force);

    Ui::FextHistoryDialog* const ui;
    Facts m_facts;
    //! The snapshot the list of missing ranges was made from.
    opreturn::VisibilityRef m_listed;
    //! The size limit the spin box shows, in MiB, as the index reported it; -1 before the first.
    int m_shown_limit_mib{-1};
};

#endif // BITCOIN_QT_FEXT_FEXTHISTORYDIALOG_H
