// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QT_TEST_FEXTSEARCHTESTS_H
#define BITCOIN_QT_TEST_FEXTSEARCHTESTS_H

#include <interfaces/opreturn.h>
#include <qt/fext/fextloader.h>

#include <vector>

#include <QObject>

/**
 * The search of the FEXT tab, on the test double of the OP_RETURN index: the text search and what it finds whatever
 * invisible characters a message holds, the payer search, the jumps to a transaction, a block and a date, the line
 * that tells how far a search has read, Stop, a new search that stops the one that runs, and the keys. Every read
 * of a search is checked to be made on the loader thread.
 *
 * Every case fails on a Qt warning written while it runs (init() and cleanup(), as in FextPageTests), and begins and
 * ends with no FEXT setting stored.
 */
class FextSearchTests : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void init();
    void cleanup();

    void textSearchIgnoresInvisibles();
    void searchEndsAroundTheSelectedRow();
    void searchReadsOnlyOnTheLoader();
    void newEpochStopsTheRunningJob();
    void typingAgainReplacesTheSearch();
    void stopEndsTheSearch();
    void searchStatusTransitions();
    void stopStaysWhileTheSearchRuns();
    void problemColourStandsOut();
    void refreshUnderASearchReadsLittle();
    void progressSaysHowFar();
    void searchWholeMessages();
    void wholeMessagesWithAsciiOnly();
    void unconfirmedSearchLimit();
    void searchDuringConfirmation();
    void searchDuringReadFailure();
    void asciiDuringPayerSearch();
    void transactionJump();
    void newSearchForgetsTheJumpOnItsWay();
    void foundRowIsTheTransactions();
    void paidBySearch();
    void paidBySearchTakesNewMessages();
    void dateJump();
    void blockJump();
    void goToTransactionOffered();
    void keysOfTheSearch();
    void largeSearch();
};

/**
 * Takes the loader's results in place of a page: the relay (fextloader.h) calls these by name, as queued calls on the
 * thread the catcher lives in.
 */
class FextResultCatcher : public QObject
{
    Q_OBJECT

public:
    std::vector<FextJobResultPtr> results;

public Q_SLOTS:
    void onRecordChanged(opreturn::RecordChange) {}
    void onMempoolChanged() {}
    void onLoaderResult(FextJobResultPtr result) { results.push_back(result); }
};

#endif // BITCOIN_QT_TEST_FEXTSEARCHTESTS_H
