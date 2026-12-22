// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QT_TEST_FEXTVIEWTESTS_H
#define BITCOIN_QT_TEST_FEXTVIEWTESTS_H

#include <qt/test/fexttestutil.h>

#include <memory>

#include <QObject>

/** The FEXT tab's page, model, loader and table, on the test double of the OP_RETURN index. */
class FextViewTests : public QObject
{
    Q_OBJECT

    //! Qt's messages during the case (see QtMessageRecorder).
    std::unique_ptr<fexttest::QtMessageRecorder> m_recorder;

private Q_SLOTS:
    void initTestCase();
    void init();
    void cleanup();
    void newestLastWithGapRows();
    void windowGrowsBothEnds();
    void removalsByRange();
    void gapRowsFilledInPlace();
    void placeholdersThenData();
    void unconfirmedAfterConfirmed();
    void handOverShownOnce();
    void handOverBetweenTheTwoLooks();
    void reorganisationReturnsMessage();
    void tipReplacedListHeardFirst();
    void confirmedThroughAHole();
    void recordedBeforeTheListHeard();
    void removalBetweenTwoReads();
    void resultAfterItsRemoval();
    void reorganisationInOneNotification();
    void severalStepsInOneNotification();
    void removalLooksLikeFailedRead();
    void pendingGapTurnsOutPruned();
    void rebuildAsTheIndexDoesIt();
    void unconfirmedRowsAll();
    void readsFailOnceAndWorkAgain();
    void pageGoesWhileACallIsOnItsWay();
    void indexFailsWhileItRemovesRows();
    void switchedOffAndOnAndRebuilt();
    void staleReadsRetried();
    void givenUpReadsAskedAgain();
    void failedReadShownInRow();
    void failedRecordShowsBanner();
    void statusAskedWhileOffOrFailed();
    void rowsUpdatedReadAgain();
    void binaryBlankAndNul();
    void rolesHoldNoPayload();
    void rtlIsolated();
    void marksClipped();
    void throwingOverrides();
    void notificationsFromOtherThreads();
    void destroyedInEveryOrder();
    void cacheKeepsTheScreen();
    void startReadsTheNewestEndOnly();
    void tipReplacedWithMoreRows();
    void shortcutReadsAboveTheStandingBlock();
    void deepReorgReplacesStaleCells();
    void emptyTipBlocksReplaced();
    void busyBlocksReplacedByOneRow();
    void olderResultAfterNewer();
    void windowReadFails();
    void removedRangesCutToTheWindow();
    void gapRowsInOneInsert();
    void unconfirmedInsertsInRuns();
    void listSwitchedOffAndOnForgetsEntries();
    void attachThrowsLeavesNothing();
    void stoppedLoaderMakesNoRow();
    void columnsMakeRoomForTheMessage();
    void pictureSets();
    void rowReadBeforeAnUpdateIsReadAgain();
    void longMessageCutAtACluster();
    void typingDoesNotSearch();
    void columnMenuAndSavedColumns();
    void payersSizesAndBurned();
    void fixedPitchForAddressesAndIds();
    void screenCellsReadFirst();
    void tabOrderFollowsThePage();
    void copyFromTheList();
    // The details window, the transaction view, the row menu and copying.
    void detailsOpenFromTheList();
    void blockTimeLabelled();
    void hugeMessageOpens();
    void copyJoinsBlocks();
    void nulShownAndExported();
    void hexShowsPrintableAsciiOnly();
    void copyTextIsCut();
    void windowsTakeTheNewKey();
    void throwingReadIsAFailedRead();
    void detailsFollowTheMessage();
    void staleReadsCountForNothing();
    void lateCopyWithdrawn();
    void windowsReadOffTheGuiThread();
    void transactionOfManyInputs();
    void transactionShowsInputsAndOutputs();
    void transactionOfEachKind();
    void keyboardOpensAndCopies();
    void transactionCopyMenu();
    void unconfirmedTransaction();
    void rowMenuAndCopy();
    void exportFormulaGuard();
    void exportLimits();
    void exportFromTheMenu();
    void exportWritesTheChosenMessages();
    void exportResultTexts();
    void exportStoppedByTheUser();
    void exportOffersTheNewest();
    void exportTextOnOneLine();
    void iconsFollowThePalette();
    void cacheDropsTheRowsUsedLeastRecently();
    void spanningRemovalLeavesStandingBlocks();
    void waitForLoaderThreadsHasALimit();
    void pageGoesWithoutItsSlots();
    void cellsReadAfterARemovalWaitForTheRefresh();
    void growthReadAfterARemovalWaitsForTheRefresh();
    void refreshOfAWindowWithoutItsNewestEnd();
    void failedRowReadAgainByTheTimer();
    void appliedResultIsLetGo();
    void jobsOfAnEarlierEpochReadNothing();
    void scriptLongerThanItsHeadMarkedCut();
    void largeHistory();
    void cleanupTestCase();
};

#endif // BITCOIN_QT_TEST_FEXTVIEWTESTS_H
