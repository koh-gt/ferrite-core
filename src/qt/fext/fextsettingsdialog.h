// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QT_FEXT_FEXTSETTINGSDIALOG_H
#define BITCOIN_QT_FEXT_FEXTSETTINGSDIALOG_H

#include <qt/fext/fextsettings.h>

#include <QDialog>

namespace Ui {
class FextSettingsDialog;
}

/**
 * "FEXT settings": the tab's settings, each of which applies at once (fextsettings.h): the view (table or chat
 * cards), the number of new messages on the FEXT button, unconfirmed messages (the index's switch, also in the
 * history dialog), scrolling to new messages at the bottom of the list, whether a text search reads whole messages,
 * and the rules of local moderation that are switches (repeated texts, ASCII only, a minimum fee rate).
 *
 * Like the history dialog it knows nothing of the index or of the stored keys: the page shows it the settings and
 * the facts of the switch (showSettings) and carries out and stores what the user chooses, which the dialog
 * signals. It is a child of the page and goes with it.
 *
 * GUI thread only.
 */
class FextSettingsDialog : public QDialog
{
    Q_OBJECT

public:
    //! What the dialog shows.
    struct Facts {
        fext::TabSettings settings;
        //! The unconfirmed messages are shown (the list of unconfirmed outputs is kept), and the switch acts now
        //! (the page has the index and the node is known: before, the index would ignore it).
        bool mempool_on{false};
        bool mempool_switchable{false};
        //! The option of the list was set when the program started: the note under the switch, with its setting.
        bool mempool_explicit{false};
        QString mempool_setting;
    };

    explicit FextSettingsDialog(QWidget* parent);
    ~FextSettingsDialog();

    void showSettings(const Facts& facts);

Q_SIGNALS:
    void viewChosen(fext::ListView view);
    void showUnreadChosen(bool show);
    void mempoolSwitched(bool show);
    void followNewestChosen(bool follow);
    void searchWholeChosen(bool whole);
    void hideRepeatedChosen(bool hide);
    void asciiOnlyChosen(bool only);
    //! In atoms per 1,000 virtual bytes.
    void minFeeRateChosen(qint64 rate);

private:
    Ui::FextSettingsDialog* const ui;
};

#endif // BITCOIN_QT_FEXT_FEXTSETTINGSDIALOG_H
