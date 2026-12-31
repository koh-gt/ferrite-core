// Copyright (c) 2009-2018 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <qt/test/uritests.h>

#include <qt/guiutil.h>
#include <qt/walletmodel.h>

#include <QUrl>

void URITests::uriTests()
{
    SendCoinsRecipient rv;
    QUrl uri;
    uri.setUrl(QString("ferrite:LEr4HnaeFWYhBmGxCfP2po1NPRueIk8kM2?req-dontexist="));
    QVERIFY(!GUIUtil::parseBitcoinURI(uri, &rv));

    uri.setUrl(QString("ferrite:LEr4HnaeFWYhBmGxCfP2po1NPRueIk8kM2?dontexist="));
    QVERIFY(GUIUtil::parseBitcoinURI(uri, &rv));
    QVERIFY(rv.address == QString("LEr4HnaeFWYhBmGxCfP2po1NPRueIk8kM2"));
    QVERIFY(rv.label == QString());
    QVERIFY(rv.amount == 0);

    uri.setUrl(QString("ferrite:LEr4HnaeFWYhBmGxCfP2po1NPRueIk8kM2?label=Wikipedia Example Address"));
    QVERIFY(GUIUtil::parseBitcoinURI(uri, &rv));
    QVERIFY(rv.address == QString("LEr4HnaeFWYhBmGxCfP2po1NPRueIk8kM2"));
    QVERIFY(rv.label == QString("Wikipedia Example Address"));
    QVERIFY(rv.amount == 0);

    uri.setUrl(QString("ferrite:LEr4HnaeFWYhBmGxCfP2po1NPRueIk8kM2?amount=0.001"));
    QVERIFY(GUIUtil::parseBitcoinURI(uri, &rv));
    QVERIFY(rv.address == QString("LEr4HnaeFWYhBmGxCfP2po1NPRueIk8kM2"));
    QVERIFY(rv.label == QString());
    QVERIFY(rv.amount == 100000);

    uri.setUrl(QString("ferrite:LEr4HnaeFWYhBmGxCfP2po1NPRueIk8kM2?amount=1.001"));
    QVERIFY(GUIUtil::parseBitcoinURI(uri, &rv));
    QVERIFY(rv.address == QString("LEr4HnaeFWYhBmGxCfP2po1NPRueIk8kM2"));
    QVERIFY(rv.label == QString());
    QVERIFY(rv.amount == 100100000);

    uri.setUrl(QString("ferrite:LEr4HnaeFWYhBmGxCfP2po1NPRueIk8kM2?amount=100&label=Wikipedia Example"));
    QVERIFY(GUIUtil::parseBitcoinURI(uri, &rv));
    QVERIFY(rv.address == QString("LEr4HnaeFWYhBmGxCfP2po1NPRueIk8kM2"));
    QVERIFY(rv.amount == 10000000000LL);
    QVERIFY(rv.label == QString("Wikipedia Example"));

    uri.setUrl(QString("ferrite:LEr4HnaeFWYhBmGxCfP2po1NPRueIk8kM2?message=Wikipedia Example Address"));
    QVERIFY(GUIUtil::parseBitcoinURI(uri, &rv));
    QVERIFY(rv.address == QString("LEr4HnaeFWYhBmGxCfP2po1NPRueIk8kM2"));
    QVERIFY(rv.label == QString());

    QVERIFY(GUIUtil::parseBitcoinURI("ferrite:LEr4HnaeFWYhBmGxCfP2po1NPRueIk8kM2?message=Wikipedia Example Address", &rv));
    QVERIFY(rv.address == QString("LEr4HnaeFWYhBmGxCfP2po1NPRueIk8kM2"));
    QVERIFY(rv.label == QString());

    uri.setUrl(QString("ferrite:LEr4HnaeFWYhBmGxCfP2po1NPRueIk8kM2?req-message=Wikipedia Example Address"));
    QVERIFY(GUIUtil::parseBitcoinURI(uri, &rv));

    uri.setUrl(QString("ferrite:LEr4HnaeFWYhBmGxCfP2po1NPRueIk8kM2?amount=1,000&label=Wikipedia Example"));
    QVERIFY(!GUIUtil::parseBitcoinURI(uri, &rv));

    uri.setUrl(QString("ferrite:LEr4HnaeFWYhBmGxCfP2po1NPRueIk8kM2?amount=1,000.0&label=Wikipedia Example"));
    QVERIFY(!GUIUtil::parseBitcoinURI(uri, &rv));

    // Labels and messages keep every character of a text as people write it
    const auto parse = [&rv](const QString& name, const QString& text) {
        const QString encoded{QString::fromLatin1(QUrl::toPercentEncoding(text))};
        return GUIUtil::parseBitcoinURI(QString("ferrite:LEr4HnaeFWYhBmGxCfP2po1NPRueIk8kM2?amount=2&%1=%2").arg(name, encoded), &rv) &&
               rv.address == QString("LEr4HnaeFWYhBmGxCfP2po1NPRueIk8kM2") && rv.amount == 200000000;
    };
    const QString acute{QChar(0x0301)};
    for (const QString& text : {
             QString("Invoice 12-34 for Anna & Ben"),
             QString("Cafe") + acute,
             QString::fromUtf8("a\xCC\x82\xCC\x81 \xE1\xBA\xA5"),                                                    // Vietnamese, with two marks and as one character
             QString::fromUtf8("\xE0\xB8\x97\xE0\xB8\xB5\xE0\xB9\x88\xE0\xB8\x99\xE0\xB8\xB5\xE0\xB9\x88"),             // Thai
             QString::fromUtf8("\xE0\xA4\x95\xE0\xA5\x8D\xE0\xA4\xB7\xE0\xA4\xBF"),                                     // Hindi
             QString::fromUtf8("\xD8\xA8\xD9\x91\xD9\x8E"),                                                           // Arabic
             QString::fromUtf8("\xF0\x9F\x91\xA9\xE2\x80\x8D\xF0\x9F\x91\xA9\xE2\x80\x8D\xF0\x9F\x91\xA7 \xF0\x9F\x91\x8D\xF0\x9F\x8F\xBD"), // emoji
             QString("a") + acute.repeated(8) + "b" + acute.repeated(8),
             QString("x").repeated(1000),
         }) {
        QVERIFY(parse("label", text));
        QCOMPARE(rv.label, text);
        QVERIFY(parse("message", text));
        QCOMPARE(rv.message, text);
    }

    // A character keeps its first eight marks, and a text its first thousand characters
    const QString joiner{QChar(0x200D)};
    const QString ellipsis{QChar(0x2026)};
    const QList<QPair<QString, QString>> limited{
        {QString("a") + acute.repeated(9) + "b", QString("a") + acute.repeated(8) + "b"},
        {QString("a") + acute.repeated(5) + joiner + acute.repeated(5), QString("a") + acute.repeated(5) + joiner + acute.repeated(3)},
        {QString("x").repeated(1001), QString("x").repeated(1000) + ellipsis},
        {QString::fromUtf8("\xF0\x9F\x91\x8D").repeated(1001), QString::fromUtf8("\xF0\x9F\x91\x8D").repeated(1000) + ellipsis},
    };
    for (const auto& texts : limited) {
        QVERIFY(parse("label", texts.first));
        QCOMPARE(rv.label, texts.second);
        QVERIFY(parse("message", texts.first));
        QCOMPARE(rv.message, texts.second);
        QVERIFY(GUIUtil::parseBitcoinURI(QString("ferrite:") + QString::fromLatin1(QUrl::toPercentEncoding(texts.first)), &rv));
        QCOMPARE(rv.address, texts.second);
    }

    // Direction-override controls are stripped and Unicode line/paragraph separators collapse to spaces in every field
    const QList<QPair<QString, QString>> sanitized_all{
        {QString("Alice") + QChar(0x202E) + QString("Bob") + QChar(0x202C), QString("AliceBob")},
        {QString("a") + QChar(0x2066) + QString("b") + QChar(0x2069) + QChar(0x200E) + QChar(0x200F) + QChar(0x061C), QString("ab")},
        {QString("a") + QChar(0x2028) + QString("b") + QChar(0x2029) + QString("c"), QString("a b c")},
    };
    for (const auto& texts : sanitized_all) {
        QVERIFY(parse("label", texts.first));
        QCOMPARE(rv.label, texts.second);
        QVERIFY(parse("message", texts.first));
        QCOMPARE(rv.message, texts.second);
        QVERIFY(GUIUtil::parseBitcoinURI(QString("ferrite:") + QString::fromLatin1(QUrl::toPercentEncoding(texts.first)), &rv));
        QCOMPARE(rv.address, texts.second);
    }

    // Percent-encoded ASCII control characters (decoded by QUrl::path()) are stripped or collapsed to spaces
    const QList<QPair<QString, QString>> sanitized_path{
        {QString("line1\nline2\r\nline3\tline4"), QString("line1 line2 line3 line4")},
        {QString("hi") + QChar(0x0007) + QChar(0x001B) + QString("there"), QString("hithere")},
        {QString("\n").repeated(1000), QString(" ").repeated(1000)},
    };
    for (const auto& texts : sanitized_path) {
        QVERIFY(GUIUtil::parseBitcoinURI(QString("ferrite:") + QString::fromLatin1(QUrl::toPercentEncoding(texts.first)), &rv));
        QCOMPARE(rv.address, texts.second);
    }
}
