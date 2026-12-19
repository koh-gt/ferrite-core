// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QT_TEST_FEXTSAFETYTESTS_H
#define BITCOIN_QT_TEST_FEXTSAFETYTESTS_H

#include <qt/test/fexttestutil.h>

#include <memory>

#include <QList>
#include <QObject>
#include <QUrl>

/** Keeps the URLs handed to it as the handler of a URL scheme (QDesktopServices::setUrlHandler). */
class FextUrlCatcher : public QObject
{
    Q_OBJECT

public:
    QList<QUrl> urls;

public Q_SLOTS:
    void open(const QUrl& url) { urls << url; }
};

/** The FEXT tab with messages anyone can write: nothing of them is interpreted, opened, logged or dragged out. */
class FextSafetyTests : public QObject
{
    Q_OBJECT

    //! Qt's messages during the case (see QtMessageRecorder).
    std::unique_ptr<fexttest::QtMessageRecorder> m_recorder;

private Q_SLOTS:
    void init();
    void cleanup();
    void widgetsArePlain();
    void accessibleTextPlain();
    void qtWarningsClean();
    void nothingOpens();
    void dragAndDropRefused();
    // The details window, the transaction view, the row menu and copying.
    void windowsArePlain();
    void clipboardOnlyOnCopy();
    void dragIsPlain();
    void windowsOpenNothing();
};

#endif // BITCOIN_QT_TEST_FEXTSAFETYTESTS_H
