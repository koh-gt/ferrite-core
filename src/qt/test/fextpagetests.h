// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QT_TEST_FEXTPAGETESTS_H
#define BITCOIN_QT_TEST_FEXTPAGETESTS_H

#include <QObject>

/**
 * The FEXT page around its list, on the test double of the OP_RETURN index: the chat cards and the switch between
 * the two views, the banners, the introduction, the history dialog with the index's switches, the tab's settings
 * and the settings dialog, the count of new messages, and the accessible names of every control. (FextViewTests holds
 * the cases of the list itself: the loader, the model and the table.)
 *
 * Every case fails on a Qt warning written while it runs: init() installs a handler that records them, cleanup()
 * checks that none came. Every case begins and ends with no FEXT setting stored.
 */
class FextPageTests : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void initTestCase();
    void init();
    void cleanup();
    void cleanupTestCase();

    void switchKeepsPosition();
    void viewStoredAndChecked();
    void cardsShowEveryKindOfRow();
    void cardsShowFailedReads();
    void cardHeaderNotFromText();

    void historyShowsTheRecord();
    void sizeAndDateTexts();
    void historySwitchesFollowTheIndex();
    void historySizeLimitInBytes();
    void historySizeLimitAsks();
    void historySizeLimitQuestions();
    void historyFollowsAndGoesWithThePage();
    void storedChoicesChecked();
    void startOptionsRead();

    void bannerTextsConstant();
    void onlyFailedBannerHasIcon();
    void bannersFollowTheIndex();
    void bannerPlaces();
    void introCardOnce();
    void guardCaughtShowsBanner();

    void settingsLive();
    void unreadCounting();
    void unreadFromTheStart();
    void unreadCutByFailedRead();
    void accessibleNames();
    void largeHistoryCards();
};

#endif // BITCOIN_QT_TEST_FEXTPAGETESTS_H
