// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QT_TEST_FEXTMODERATIONTESTS_H
#define BITCOIN_QT_TEST_FEXTMODERATIONTESTS_H

#include <QObject>

/**
 * The FEXT tab's local moderation, on the test double of the OP_RETURN index and in a directory of each case's
 * own: hiding a message (Delete) and Undo, where the list is after a hide and after a change that shows rows again
 * (the first row on the screen, the current row, the selection), hiding a text whatever invisible characters its
 * copies hold, muting a payer after the plain mute dialog, the same three from the row menu for the rows it is opened
 * on, hiding repeated texts without ever hiding a row shown, the Hidden and muted dialog that shows everything again,
 * the rules of the settings, the count of new messages while messages are hidden, and the files: who may read them,
 * and what a damaged, oversized or special file does.
 *
 * Every case fails on a Qt warning written while it runs, and begins and ends with no FEXT setting stored.
 */
class FextModerationTests : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void init();
    void cleanup();

    void hideAndUndo();
    void hideKeepsThePlace();
    void hiddenUnconfirmedHandsOver();
    void shownAgainAfterItsBlock();
    void showingAgainKeepsThePlace();
    void undoAtTheNewestEnd();
    void shownAgainAmongTheLastRows();
    void shownAgainInsideTheSelection();
    void everyRangeChosenAgain();
    void choiceWaitsForItsRows();
    void hidingInOnePass();
    void cellsAskedAgainAfterAHide();
    void hidingManyAsksFirst();
    void hiddenCopyHandsItsTextOver();
    void hideInAStoppedSearch();
    void keysOfHiding();
    void hideTextCatchesLookAlikes();
    void muteDialogPlain();
    void mutedPayerNeverShows();
    void handOverWhileAPayerIsMuted();
    void feeRateWaitsForTheFee();
    void rowMenuHides();
    void rowMenuHidesTheText();
    void rowMenuMutesThePayer();
    void repeatedTextsStable();
    void repeatedTextKeepsACopy();
    void everythingShownAgain();
    void rulesOfTheSettings();
    void lineSaysMessagesAreHidden();
    void fullTableOfRepeatsSaysSo();
    void unreadCountsOnlyShown();
    void filesOwnerOnly();
    void damagedListsSetAside();
    void listsLeftAlone();
    void fullDiskKeepsTheLists();
    void keyKeptAndChecked();
    void fullListRefuses();
    void dialogsArePlain();
    void largeLists();
    void largeWindowHides();
};

#endif // BITCOIN_QT_TEST_FEXTMODERATIONTESTS_H
