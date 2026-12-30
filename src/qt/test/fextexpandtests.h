// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QT_TEST_FEXTEXPANDTESTS_H
#define BITCOIN_QT_TEST_FEXTEXPANDTESTS_H

#include <QObject>

/**
 * The rows of the FEXT tab's table that expand to show their message on several lines (fextexpandedrows.h): which rows
 * offer it, how the user expands and folds them, their bounds, and what the rest of the list does meanwhile.
 */
class FextExpandTests : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void init();
    void cleanup();

    void whichRowsExpand();
    void arrowClicks();
    void keysAndMenu();
    void linesAndText();
    void boundedLines();
    void boundedRows();
    void failedReads();
    void foldedWhileRead();
    void placesKept();
    void newestEndFollowed();
    void listChanges();
    void anotherMessageInTheRow();
    void sortedList();
    void widthAndFont();
    void rightToLeft();
    void cardsAndSearch();
    void pageGoesWhileItReads();
    void largeListStaysFast();
    void hostileBurst();
};

#endif // BITCOIN_QT_TEST_FEXTEXPANDTESTS_H
