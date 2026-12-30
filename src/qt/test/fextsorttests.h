// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QT_TEST_FEXTSORTTESTS_H
#define BITCOIN_QT_TEST_FEXTSORTTESTS_H

#include <QObject>

/**
 * The table of the FEXT tab in an order the user chose (fextsortedlist.h): what stands where, that the list stands
 * still, and what the rest of the page does with it.
 */
class FextSortTests : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void init();
    void cleanup();

    void eachOrder();
    void headerClicks();
    void menuSorts();
    void standsStillAndRefreshes();
    void hiddenRowsGoAtOnce();
    void searchedAndSorted();
    void backToChainOrder();
    void boundedRows();
    void stoppedReads();
    void failedReads();
    void removalsWhileRead();
    void listsInStepWithTheIndex();
    void actionsOnSortedRows();
    void otherViewsAndJumps();
    void jumpAnsweredWhileSorted();
    void arrowAfterTheCards();
    void columnsKept();
    void readsOffTheGuiThread();
    void pageGoesWhileItReads();
    void largeHistorySorted();
};

#endif // BITCOIN_QT_TEST_FEXTSORTTESTS_H
