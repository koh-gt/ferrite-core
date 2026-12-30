// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QT_TEST_FEXTCOMPOSERTESTS_H
#define BITCOIN_QT_TEST_FEXTCOMPOSERTESTS_H

#include <memory>

#include <QObject>

namespace fexttest {
class QtMessageRecorder;
} // namespace fexttest

/**
 * The composer of the FEXT tab with a publisher that only notes what it is asked: what may be sent, what the user is
 * asked, and what the page does after. FextHookTests sends with a wallet and a node.
 */
class FextComposerTests : public QObject
{
    Q_OBJECT

public:
    FextComposerTests();
    ~FextComposerTests();

private Q_SLOTS:
    void init();
    void cleanup();
    void textRules();
    void refusedCharactersRemoved();
    void whatStandsInTheWay();
    void nothingWithoutAYes();
    void sentOnceConfirmed();
    void longMessageNeedsTheTick();
    void coinsChosen();
    void coinDialogTicks();
    void coinDialogSorts();
    void confirmationNamesTheCoins();
    void confirmationFitsTheScreen();
    void feeRateChosen();
    void feeDialogLimits();
    void highFeeNeedsTheTick();
    void failuresKeepTheText();
    void nothingSentAfterShutdown();
    void newestEndAfterSending();
    void whereAMessageShows();
    void plainTextOnly();
    void nothingCutOff();
    void namesAndTabOrder();

private:
    std::unique_ptr<fexttest::QtMessageRecorder> m_recorder;
};

#endif // BITCOIN_QT_TEST_FEXTCOMPOSERTESTS_H
