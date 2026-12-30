// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <qt/test/fextcomposertests.h>

#include <fext/log.h>
#include <qt/fext/fextcomposer.h>
#include <qt/fext/fextfeedialog.h>
#include <qt/fext/fextpage.h>
#include <qt/fext/fextpublisher.h>
#include <qt/fext/fextsearchbar.h>
#include <qt/fext/fexttableview.h>
#include <qt/fext/fexttextview.h>
#include <qt/fext/fextunits.h>
#include <qt/test/fexttestutil.h>

#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include <QAbstractButton>
#include <QApplication>
#include <QCheckBox>
#include <QClipboard>
#include <QDoubleSpinBox>
#include <QElapsedTimer>
#include <QHeaderView>
#include <QLabel>
#include <QMimeData>
#include <QPointer>
#include <QPushButton>
#include <QRadioButton>
#include <QTest>
#include <QTimer>

namespace {

using fext::PublishResult;
using fext::PublishState;
using fexttest::PageFixture;
using fexttest::WaitFor;

//! The address of the coin that pays, as the fake publisher says it.
const QString PAYER{"fec1qpaysforthismessage"};
//! The longest message that the fake publisher's node takes.
constexpr size_t MAX_BYTES{99745};

std::vector<unsigned char> Bytes(const std::string& text)
{
    return {text.begin(), text.end()};
}

//! Notes what it is asked, and answers what the case chose.
class FakePublisher final : public FextPublisher
{
public:
    struct State {
        fext::PublishFacts facts;
        fext::FeeFacts fees;
        CAmount fee{1650};
        PublishResult prepare_result{PublishResult::DONE};
        PublishResult publish_result{PublishResult::DONE};
        QString reason;
        int payers{1};
        //! Called by publish.
        std::function<void()> at_publish;
        std::vector<std::vector<unsigned char>> prepared;
        std::vector<fext::PaymentChoices> choices; //!< of each message prepared
        std::vector<uint256> published;
    };

    explicit FakePublisher(std::shared_ptr<State> state) : m_state(std::move(state)) {}
    fext::PublishFacts facts() const override { return m_state->facts; }
    fext::FeeFacts feeFacts() const override { return m_state->fees; }
    PublishResult prepare(const std::vector<unsigned char>& message, const fext::PaymentChoices& choices, fext::PreparedMessage& prepared, fext::DisplayText& reason) override
    {
        m_state->prepared.push_back(message);
        m_state->choices.push_back(choices);
        CMutableTransaction tx;
        tx.vout.emplace_back(0, CScript() << OP_RETURN << message);
        prepared.tx = MakeTransactionRef(tx);
        prepared.fee = m_state->fee;
        prepared.vsize = 165;
        prepared.chosen_rate = choices.fee_rate;
        prepared.wallet_fee = 165;
        prepared.change = 124998350;
        prepared.payer_address = PAYER;
        prepared.payers = m_state->payers;
        reason = fext::DataText(m_state->reason);
        return m_state->prepare_result;
    }
    PublishResult publish(const fext::PreparedMessage& prepared, fext::DisplayText& reason) override
    {
        if (m_state->at_publish) m_state->at_publish();
        m_state->published.push_back(prepared.tx->GetHash());
        reason = fext::DataText(m_state->reason);
        return m_state->publish_result;
    }

private:
    const std::shared_ptr<State> m_state;
};

//! A page with a composer whose wallet "main" can pay.
struct ComposerFixture : PageFixture {
    std::shared_ptr<FakePublisher::State> publisher{std::make_shared<FakePublisher::State>()};

    explicit ComposerFixture(bool attach = true) : PageFixture(attach)
    {
        publisher->facts.state = PublishState::READY;
        publisher->facts.wallet = "main";
        publisher->facts.max_bytes = MAX_BYTES;
        publisher->fees.wallet_rate = 1000;
        publisher->fees.lowest_rate = 1000;
        publisher->fees.max_fee = 500 * COIN;
        page->setAmountFormatter(fext::AmountFormatter(fext::DefaultUnit()));
        page->setPublisher(std::make_unique<FakePublisher>(publisher));
        // A widget that joins a page that shows already shows at the next turn of the event loop.
        QApplication::processEvents();
    }
    FextComposer& composer() const { return *page->composer(); }
    void type(const QString& text) const { composer().edit()->setPlainText(text); }
};

//! The transactions that the page named to the index as this program's own, in order.
std::vector<uint256> OwnTransactions(const fexttest::FakeRecord& record)
{
    std::vector<uint256> txids;
    for (const auto& request : record.Requests()) {
        if (request.kind == fexttest::FakeRecord::Request::Kind::MARK_OWN) txids.push_back(request.txid);
    }
    return txids;
}

//! While it lives, hands every dialog of a class that shows to the case, once each.
template <typename Dialog>
class DialogAnswer
{
public:
    explicit DialogAnswer(std::function<void(Dialog&)> answer) : m_answer(std::move(answer))
    {
        QObject::connect(&m_timer, &QTimer::timeout, [this] {
            for (QWidget* const widget : QApplication::topLevelWidgets()) {
                Dialog* const dialog{qobject_cast<Dialog*>(widget)};
                if (!dialog || !dialog->isVisible()) continue;
                m_timer.stop();
                ++shown;
                const QPointer<Dialog> shown_dialog{dialog};
                m_answer(*dialog);
                // A check that failed in the answer left it: the case would wait for the dialog for ever.
                if (shown_dialog && shown_dialog->isVisible()) shown_dialog->reject();
                m_timer.start(10);
                return;
            }
        });
        m_timer.start(10);
    }
    int shown{0};

private:
    const std::function<void(Dialog&)> m_answer;
    QTimer m_timer;
};

using Confirmation = DialogAnswer<FextSendDialog>;
using FeeChoice = DialogAnswer<FextFeeDialog>;

//! Confirms without the wait, which sentOnceConfirmed looks at.
void SendAtOnce(FextSendDialog& dialog)
{
    if (dialog.mayNeverConfirm()) dialog.mayNeverConfirm()->setChecked(true);
    if (dialog.highFee()) dialog.highFee()->setChecked(true);
    dialog.sendButton()->setEnabled(true);
    dialog.sendButton()->click();
}

} // namespace

FextComposerTests::FextComposerTests() = default;
FextComposerTests::~FextComposerTests() = default;

void FextComposerTests::init()
{
    m_recorder = std::make_unique<fexttest::QtMessageRecorder>();
    fext::ResetLogCountsForTest();
}

void FextComposerTests::cleanup()
{
    const QStringList messages{m_recorder->unexpected()};
    m_recorder.reset();
    QVERIFY2(messages.isEmpty(), qPrintable("Qt complained: " + messages.join(" | ")));
}

//! A typed text is sent as its UTF-8 bytes without the white space at its end, in any script; a text that shows nothing
//! is blank; and characters that the tab would show a reader as replacement marks are counted.
void FextComposerTests::textRules()
{
    const auto read = [](const QString& text) { return fext::ReadMessage(text, MAX_BYTES); };
    for (const char* const text : {"hello world", "  two\nlines", "你好，世界", "नमस्ते", "مرحبا بالعالم", "こんにちは", "안녕하세요", "👨‍👩‍👧‍👦 🇸🇬 👍🏽 ❤️", "a <b>tag</b> & ferrite:x?amount=1"}) {
        const fext::TypedMessage message{read(QString::fromUtf8(text))};
        QVERIFY2(message.bytes == Bytes(text), text);
        QVERIFY2(!message.blank && message.refused == 0, text);
    }
    QVERIFY(read("sent \t\n\n").bytes == Bytes("sent"));
    for (const QString& blank : {QString{}, QString{"  \n\t "}, QString{QChar(0x3000)}}) QVERIFY(read(blank).blank);

    // NUL, ESC, a right-to-left override, a byte order mark, a zero-width space, a private use character, a tab inside.
    for (const ushort c : {0x0000, 0x001B, 0x202E, 0xFEFF, 0x200B, 0xE000, 0x0009}) {
        const fext::TypedMessage message{read(QString{"a"} + QChar(c) + "b")};
        QVERIFY2(message.refused == 1, qPrintable(QString::number(c, 16)));
    }
    // A longer text than the node takes is measured only.
    const fext::TypedMessage large{fext::ReadMessage(QString(200, 'x') + QChar(0x202E), 100)};
    QCOMPARE(int(large.bytes.size()), 203);
    QCOMPARE(int(large.refused), 0);
}

//! "Remove them" leaves a text that may be sent, takes out nothing else, and is one step of the box's Undo.
void FextComposerTests::refusedCharactersRemoved()
{
    const QString esc{QChar(0x001B)};
    const QString rlo{QChar(0x202E)};
    QCOMPARE(fext::WithoutRefused("Pasted: " + esc + "[32mpassed" + esc + "[0m"), QString("Pasted: [32mpassed[0m"));
    QCOMPARE(fext::WithoutRefused("a\tb" + rlo + "c\nd"), QString("a bc\nd"));
    // Marks that come to stand beside each other once what was between them is gone.
    const QString marks{QChar(0x200F) + rlo + QChar(0x200F) + rlo + QChar(0x200F)};
    for (const QString& text : {marks, "x" + marks + "y", QString(40, QChar(0x0301)), "e" + QString(40, QChar(0x0301))}) {
        QCOMPARE(int(fext::ReadMessage(fext::WithoutRefused(text), MAX_BYTES).refused), 0);
    }
    const QString clean{QString::fromUtf8("👨‍👩‍👧‍👦 नमस्ते مرحبا\nline two")};
    QCOMPARE(fext::WithoutRefused(clean), clean);

    ComposerFixture f;
    QVERIFY(!f.composer().removeButton()->isVisible());
    f.type("one" + rlo + "two");
    QVERIFY(f.composer().removeButton()->isVisible());
    QVERIFY(!f.composer().sendButton()->isEnabled());
    QVERIFY(f.composer().note().contains("this text holds 1"));
    f.composer().removeButton()->click();
    QCOMPARE(f.composer().edit()->toPlainText(), QString("onetwo"));
    QVERIFY(!f.composer().removeButton()->isVisible());
    QVERIFY(f.composer().sendButton()->isEnabled());
    f.composer().edit()->undo();
    QCOMPARE(f.composer().edit()->toPlainText(), "one" + rlo + "two");
}

//! Send works only with a wallet that can pay, a node that has caught up and a text it takes, and the line under the box
//! says what is missing.
void FextComposerTests::whatStandsInTheWay()
{
    ComposerFixture f;
    FextComposer& composer{f.composer()};
    QVERIFY(!composer.sendButton()->isEnabled());
    f.type("hello");
    QVERIFY(composer.sendButton()->isEnabled());
    QCOMPARE(composer.note(), QString("5 of 80 bytes that every node passes on."));

    const auto blocked = [&](PublishState state, const QString& wallet, const QString& note) {
        f.publisher->facts.state = state;
        f.publisher->facts.wallet = wallet;
        f.page->walletChanged();
        QVERIFY2(!composer.sendButton()->isEnabled(), qPrintable(note));
        QVERIFY2(composer.note().contains(note), qPrintable(composer.note()));
        composer.send();
        QVERIFY(f.publisher->prepared.empty());
    };
    blocked(PublishState::NO_WALLET, {}, "Open a wallet");
    blocked(PublishState::WATCH_ONLY, "cold", "no private keys");
    blocked(PublishState::DATA_OFF, "main", "-datacarrier=0");
    f.publisher->facts.state = PublishState::READY;
    f.page->walletChanged();
    QVERIFY(composer.sendButton()->isEnabled());

    // The node catches up again after a long time off: the page hears of it from the index.
    f.record->EditStatus([](opreturn::RecordStatus& status) { status.node_known = true; status.initial_download = true; });
    f.record->Notify(fexttest::Change(opreturn::RecordChange::STATUS));
    QVERIFY(WaitFor([&] { return !composer.sendButton()->isEnabled(); }));
    QVERIFY(composer.note().contains("catching up"));
    f.record->EditStatus([](opreturn::RecordStatus& status) { status.initial_download = false; });
    f.record->Notify(fexttest::Change(opreturn::RecordChange::STATUS));
    QVERIFY(WaitFor([&] { return composer.sendButton()->isEnabled(); }));

    f.type(QString(81, 'x'));
    QVERIFY(composer.sendButton()->isEnabled());
    QVERIFY(composer.note().contains("may never confirm"));
    f.type(QString(int(MAX_BYTES) + 1, 'x'));
    QVERIFY(!composer.sendButton()->isEnabled());
    QVERIFY(composer.note().contains("at most 99,745 bytes"));
    f.type(" \n ");
    QVERIFY(!composer.sendButton()->isEnabled());
}

//! Cancel, Enter and closing the confirmation send nothing and keep the text.
void FextComposerTests::nothingWithoutAYes()
{
    ComposerFixture f;
    const std::vector<std::function<void(FextSendDialog&)>> refusals{
        [](FextSendDialog& dialog) { dialog.cancelButton()->click(); },
        [](FextSendDialog& dialog) { dialog.close(); },
        [](FextSendDialog& dialog) { QTest::keyClick(&dialog, Qt::Key_Return); },
        // A click on Send before it works.
        [](FextSendDialog& dialog) { dialog.sendButton()->click(); dialog.reject(); },
    };
    for (const auto& refusal : refusals) {
        f.type("not yet");
        Confirmation confirmation{refusal};
        f.composer().sendButton()->click();
        QCOMPARE(confirmation.shown, 1);
        QVERIFY(f.publisher->published.empty());
        QCOMPARE(f.composer().edit()->toPlainText(), QString("not yet"));
        QCOMPARE(f.composer().note(), QString("Nothing was sent."));
        QVERIFY(f.composer().sendButton()->isEnabled());
    }
    QCOMPARE(int(f.publisher->prepared.size()), 4);
    // No transaction was named to the index as one of this program.
    QVERIFY(OwnTransactions(*f.record).empty());
}

//! The confirmation shows the message, the fee, the address that readers will see and what comes back, and Send works
//! after the wait. Then the transaction is named to the index, goes to the node once, and the box is empty.
void FextComposerTests::sentOnceConfirmed()
{
    ComposerFixture f;
    f.type("Testing the FEXT tab. ferrite:x?amount=5 <b>bold</b>\n");
    size_t own_at_publish{0};
    f.publisher->at_publish = [&] { own_at_publish = OwnTransactions(*f.record).size(); };
    qint64 waited{0};
    Confirmation confirmation{[&](FextSendDialog& dialog) {
        QCOMPARE(dialog.findChild<FextTextView*>()->toPlainText(), QString("Testing the FEXT tab. ferrite:x?amount=5 <b>bold</b>"));
        QVERIFY(dialog.findChild<QLabel*>("feeLabel")->text().startsWith("0.00001650 FEC (10.00 atom/vB for 165 vB)"));
        QCOMPARE(dialog.findChild<QLabel*>("payerLabel")->text(), PAYER);
        QVERIFY(!dialog.findChild<QLabel*>("linkedLabel"));
        QVERIFY(dialog.findChild<QLabel*>("notesLabel")->text().contains("public for good"));
        QVERIFY(!dialog.mayNeverConfirm());
        QVERIFY(!dialog.findChild<QLabel*>("broadcastLabel"));
        QVERIFY(dialog.cancelButton()->isDefault() && !dialog.sendButton()->isDefault());
        for (const QLabel* const label : dialog.findChildren<QLabel*>()) {
            QCOMPARE(label->textFormat(), Qt::PlainText);
            QVERIFY(!label->openExternalLinks());
        }
        fexttest::Shot(dialog, "send-short");
        QElapsedTimer clock;
        clock.start();
        QVERIFY(!dialog.sendButton()->isEnabled());
        QVERIFY(WaitFor([&] { return dialog.sendButton()->isEnabled(); }));
        waited = clock.elapsed();
        dialog.sendButton()->click();
    }};
    fexttest::Shot(*f.page, "composer-typed");
    f.page->activateWindow();
    QVERIFY(QTest::qWaitForWindowActive(f.page.get()));
    f.composer().edit()->setFocus();
    QTest::keyClick(f.composer().edit(), Qt::Key_Return, Qt::ControlModifier);
    QCOMPARE(confirmation.shown, 1);
    QVERIFY2(waited > 2000, qPrintable(QString::number(waited)));
    QCOMPARE(int(f.publisher->prepared.size()), 1);
    QVERIFY(f.publisher->prepared[0] == Bytes("Testing the FEXT tab. ferrite:x?amount=5 <b>bold</b>"));
    QCOMPARE(int(f.publisher->published.size()), 1);
    QCOMPARE(int(own_at_publish), 1);
    QVERIFY(OwnTransactions(*f.record) == f.publisher->published);
    QVERIFY(f.composer().edit()->toPlainText().isEmpty());
    QVERIFY(f.composer().note().startsWith("Sent."));
    QVERIFY(!f.composer().sendButton()->isEnabled());
    // The box's Undo does not bring back what was sent.
    f.composer().edit()->undo();
    QVERIFY(f.composer().edit()->toPlainText().isEmpty());
    // The next message is another.
    f.type("again");
    QCOMPARE(f.composer().note(), QString("5 of 80 bytes that every node passes on."));
}

//! A message that older nodes do not take needs a tick, also after the wait; one of 80 bytes does not. The confirmation
//! says when coins of several addresses pay.
void FextComposerTests::longMessageNeedsTheTick()
{
    ComposerFixture f;
    f.type(QString(81, 'x'));
    auto confirmation = std::make_unique<Confirmation>([](FextSendDialog& dialog) {
        QVERIFY(dialog.mayNeverConfirm() && !dialog.mayNeverConfirm()->isChecked());
        fexttest::Shot(dialog, "send-long");
        QTest::qWait(FextSendDialog::DELAY_SECONDS * 1000 + 500);
        QVERIFY(!dialog.sendButton()->isEnabled());
        dialog.mayNeverConfirm()->setChecked(true);
        QVERIFY(dialog.sendButton()->isEnabled());
        dialog.mayNeverConfirm()->setChecked(false);
        QVERIFY(!dialog.sendButton()->isEnabled());
        dialog.mayNeverConfirm()->setChecked(true);
        dialog.sendButton()->click();
    });
    f.composer().send();
    QCOMPARE(int(f.publisher->published.size()), 1);
    confirmation.reset();

    f.type(QString(80, 'x'));
    f.publisher->payers = 3;
    Confirmation short_one{[](FextSendDialog& dialog) {
        QVERIFY(!dialog.mayNeverConfirm());
        const QLabel* const linked{dialog.findChild<QLabel*>("linkedLabel")};
        QVERIFY(linked && linked->text().startsWith("Coins of 3 addresses of this wallet pay"));
        fexttest::Shot(dialog, "send-linked");
        dialog.reject();
    }};
    f.composer().send();
    QCOMPARE(short_one.shown, 1);
}

//! The fee rate the user chooses goes to the publisher, for one message only: the next one, and another wallet, pay the
//! wallet's own rate again. Cancel and a message that was not sent leave the choice as it was.
void FextComposerTests::feeRateChosen()
{
    ComposerFixture f;
    FextComposer& composer{f.composer()};
    const QString wallet_rate{composer.feeButton()->text()};
    QCOMPARE(wallet_rate, QString("Fee: the wallet's own rate…"));
    f.type("in a hurry");
    const auto choose = [&](double rate) {
        FeeChoice choice{[&](FextFeeDialog& dialog) {
            dialog.ownRate()->setChecked(true);
            QVERIFY(dialog.rateBox()->isEnabled());
            dialog.rateBox()->setValue(rate);
            QVERIFY(dialog.okButton()->isEnabled());
            dialog.okButton()->click();
        }};
        composer.feeButton()->click();
        QCOMPARE(choice.shown, 1);
    };
    choose(25.125);
    QCOMPARE(composer.feeButton()->text(), QString("Fee: 25.125 atom/vB…"));
    {
        FeeChoice cancelled{[](FextFeeDialog& dialog) {
            QVERIFY(dialog.ownRate()->isChecked());
            QCOMPARE(dialog.rate(), CAmount{25125});
            dialog.walletRate()->setChecked(true);
            QCOMPARE(dialog.rate(), CAmount{0});
            dialog.reject();
        }};
        composer.feeButton()->click();
        QCOMPARE(cancelled.shown, 1);
        QCOMPARE(composer.choices().fee_rate, CAmount{25125});
    }
    {
        Confirmation refused{[](FextSendDialog& dialog) {
            const QLabel* const chosen{dialog.findChild<QLabel*>("chosenFeeLabel")};
            QVERIFY(chosen && chosen->text().contains("At the wallet's own rate the fee would be about 0.00000165 FEC"));
            QVERIFY(!dialog.highFee());
            dialog.reject();
        }};
        composer.send();
        QCOMPARE(refused.shown, 1);
        QCOMPARE(composer.choices().fee_rate, CAmount{25125});
    }
    {
        Confirmation confirmed{SendAtOnce};
        composer.send();
    }
    QCOMPARE(int(f.publisher->published.size()), 1);
    QCOMPARE(f.publisher->choices.back().fee_rate, CAmount{25125});
    QCOMPARE(composer.feeButton()->text(), wallet_rate);
    f.type("no hurry");
    {
        Confirmation confirmed{[](FextSendDialog& dialog) {
            QVERIFY(!dialog.findChild<QLabel*>("chosenFeeLabel"));
            SendAtOnce(dialog);
        }};
        composer.send();
    }
    QCOMPARE(f.publisher->choices.back().fee_rate, CAmount{0});

    // Another wallet decides for itself, also when it comes while the dialog is open.
    f.type("again");
    choose(30);
    f.publisher->facts.wallet = "other";
    f.page->walletChanged();
    QCOMPARE(composer.feeButton()->text(), wallet_rate);
    FeeChoice late{[&](FextFeeDialog& dialog) {
        dialog.ownRate()->setChecked(true);
        dialog.rateBox()->setValue(40);
        f.publisher->facts.wallet = "main";
        f.page->walletChanged();
        dialog.okButton()->click();
    }};
    composer.feeButton()->click();
    QCOMPARE(late.shown, 1);
    QCOMPARE(composer.choices().fee_rate, CAmount{0});
    // No wallet, no choice.
    f.publisher->facts.state = PublishState::NO_WALLET;
    f.publisher->facts.wallet.clear();
    f.page->walletChanged();
    QVERIFY(!composer.feeButton()->isEnabled());
}

//! The dialog says what the rate comes to for the message in the box, and takes neither a rate that the node refuses nor
//! one that takes the message above -maxtxfee.
void FextComposerTests::feeDialogLimits()
{
    ComposerFixture f;
    f.publisher->fees.wallet_rate = 2000;
    f.publisher->fees.lowest_rate = 1500;
    const auto open = [&](const std::function<void(FextFeeDialog&, const std::function<QString()>&)>& look) {
        FeeChoice choice{[&](FextFeeDialog& dialog) {
            look(dialog, [&dialog] {
                const QLabel& label{*dialog.findChild<QLabel*>("estimateLabel")};
                if (label.heightForWidth(label.width()) > label.height()) return "cut off: " + label.text();
                return label.text();
            });
            dialog.reject();
        }};
        f.composer().feeButton()->click();
        QCOMPARE(choice.shown, 1);
    };
    open([](FextFeeDialog& dialog, const std::function<QString()>& estimate) {
        QVERIFY(dialog.walletRate()->isChecked() && !dialog.rateBox()->isEnabled());
        QVERIFY(dialog.walletRate()->text().contains("now 2.00 atom/vB"));
        QVERIFY(estimate().startsWith("Write the message first"));
    });
    f.type(QString(875, 'x'));
    open([](FextFeeDialog& dialog, const std::function<QString()>& estimate) {
        QVERIFY(estimate().startsWith("About 0.00002000 FEC for the message of 875 bytes"));
        dialog.ownRate()->setChecked(true);
        dialog.rateBox()->setValue(1.499);
        QVERIFY(!dialog.okButton()->isEnabled());
        QCOMPARE(estimate(), QString("This node takes 1.50 atom/vB or more now."));
        QTest::keyClick(dialog.rateBox(), Qt::Key_Return);
        QVERIFY(dialog.isVisible());
        dialog.rateBox()->setValue(0);
        QVERIFY(!dialog.okButton()->isEnabled());
        dialog.rateBox()->setValue(1.5);
        QVERIFY(dialog.okButton()->isEnabled());
        QCOMPARE(dialog.findChild<QLabel*>("perKvbLabel")->text(), QString("0.00001500 FEC for 1,000 vB"));
        fexttest::Shot(dialog, "fee-dialog");
        // 1,000 virtual bytes at 100,000 atom/vB are one coin, and at 50 million atom/vB the 500 of -maxtxfee.
        dialog.rateBox()->setValue(99999);
        QVERIFY(estimate().startsWith("About "));
        dialog.rateBox()->setValue(100000);
        QVERIFY(estimate().startsWith("That is a high fee: about 1.00000000 FEC"));
        QVERIFY(dialog.okButton()->isEnabled());
        fexttest::Shot(dialog, "fee-dialog-high");
        dialog.rateBox()->setValue(50000000);
        QVERIFY(dialog.okButton()->isEnabled());
        dialog.rateBox()->setValue(50000001);
        QVERIFY(!dialog.okButton()->isEnabled());
        QVERIFY(estimate().contains("at most 500.00000000 FEC for one transaction (-maxtxfee)"));
        // The wallet's own rate can always be taken.
        dialog.walletRate()->setChecked(true);
        QVERIFY(dialog.okButton()->isEnabled());
    });
    // A wallet that cannot tell its rate, and a node that takes transactions without a fee.
    f.publisher->fees.wallet_rate = 0;
    f.publisher->fees.lowest_rate = 0;
    open([](FextFeeDialog& dialog, const std::function<QString()>& estimate) {
        QVERIFY(dialog.walletRate()->text().contains("cannot tell now"));
        QCOMPARE(estimate(), QString("The fee is shown before anything is sent."));
        dialog.ownRate()->setChecked(true);
        QVERIFY(!dialog.okButton()->isEnabled());
        dialog.rateBox()->setValue(0.001);
        QVERIFY(dialog.okButton()->isEnabled());
        QCOMPARE(dialog.rate(), CAmount{1});
    });
}

//! A fee of one coin or more needs a tick that names it, whatever made it so high, and a long message both ticks; one
//! atom less needs none.
void FextComposerTests::highFeeNeedsTheTick()
{
    ComposerFixture f;
    f.type(QString(81, 'x'));
    f.publisher->fee = 12 * COIN + 34;
    {
        Confirmation confirmation{[](FextSendDialog& dialog) {
            QVERIFY(dialog.highFee() && !dialog.highFee()->isChecked() && dialog.mayNeverConfirm());
            QCOMPARE(dialog.highFee()->text(), QString("I want to pay a fee of 12.00000034 FEC for this message."));
            QCOMPARE(dialog.highFee()->accessibleName(), dialog.highFee()->text());
            const QLabel* const high{dialog.findChild<QLabel*>("highFeeLabel")};
            QVERIFY(high && high->text().startsWith("The fee of this message is high: 12.00000034 FEC."));
            fexttest::Shot(dialog, "send-high-fee");
            QTest::qWait(FextSendDialog::DELAY_SECONDS * 1000 + 500);
            QVERIFY(!dialog.sendButton()->isEnabled());
            dialog.mayNeverConfirm()->setChecked(true);
            QVERIFY(!dialog.sendButton()->isEnabled());
            dialog.highFee()->setChecked(true);
            QVERIFY(dialog.sendButton()->isEnabled());
            dialog.mayNeverConfirm()->setChecked(false);
            QVERIFY(!dialog.sendButton()->isEnabled());
            dialog.mayNeverConfirm()->setChecked(true);
            dialog.sendButton()->click();
        }};
        f.composer().send();
        QCOMPARE(int(f.publisher->published.size()), 1);
    }
    f.type("short");
    for (const CAmount fee : {COIN - 1, COIN}) {
        f.publisher->fee = fee;
        Confirmation confirmation{[&](FextSendDialog& dialog) {
            QCOMPARE(bool(dialog.highFee()), fee >= COIN);
            dialog.reject();
        }};
        f.composer().send();
        QCOMPARE(confirmation.shown, 1);
    }
}

//! A wallet that cannot pay, a passphrase not given and a node that refuses: the text stays, and the line says why.
void FextComposerTests::failuresKeepTheText()
{
    ComposerFixture f;
    f.type("keep me");
    f.publisher->reason = "Insufficient funds";
    f.publisher->prepare_result = PublishResult::FAILED;
    {
        Confirmation confirmation{[](FextSendDialog& dialog) { dialog.reject(); }};
        f.composer().send();
        QCOMPARE(confirmation.shown, 0);
    }
    QCOMPARE(f.composer().note(), QString("Nothing was sent: Insufficient funds"));
    f.publisher->prepare_result = PublishResult::CANCELLED;
    f.composer().send();
    QCOMPARE(f.composer().note(), QString("Nothing was sent."));
    QVERIFY(f.publisher->published.empty());

    f.publisher->prepare_result = PublishResult::DONE;
    f.publisher->publish_result = PublishResult::FAILED;
    f.publisher->reason = "txn-mempool-conflict";
    Confirmation confirmation{SendAtOnce};
    f.composer().send();
    QCOMPARE(int(f.publisher->published.size()), 1);
    QCOMPARE(f.composer().note(), QString("Nothing was sent: txn-mempool-conflict"));
    QCOMPARE(f.composer().edit()->toPlainText(), QString("keep me"));
    QVERIFY(f.composer().sendButton()->isEnabled());
    // It stays until the user types or another wallet is to pay.
    f.page->walletChanged();
    QCOMPARE(f.composer().note(), QString("Nothing was sent: txn-mempool-conflict"));
    f.publisher->facts.wallet = "other";
    f.page->walletChanged();
    QCOMPARE(f.composer().note(), QString("7 of 80 bytes that every node passes on."));
}

//! A program that quits while the confirmation is open sends nothing, whatever the confirmation then says.
void FextComposerTests::nothingSentAfterShutdown()
{
    ComposerFixture f;
    f.type("too late");
    Confirmation confirmation{[&](FextSendDialog& dialog) {
        f.page->shutdown();
        SendAtOnce(dialog);
    }};
    f.composer().send();
    QCOMPARE(confirmation.shown, 1);
    QVERIFY(f.publisher->published.empty());
    QVERIFY(!f.composer().sendButton()->isEnabled());
    f.composer().send();
    QCOMPARE(int(f.publisher->prepared.size()), 1);
}

//! After a message is sent the list shows its newest end, where the message comes in, also from a search and from an
//! older place in the list; a message that was not sent leaves the list where it is.
void FextComposerTests::newestEndAfterSending()
{
    ComposerFixture f(false);
    fexttest::AddMessageRun(*f.record, 1, 200);
    f.record->Show({{0, 200}});
    f.record->SetMempool(true);
    f.page->attachRecord(f.record);
    QVERIFY(f.settle());
    f.page->searchBar()->typeText("message 7");
    QVERIFY(WaitFor([&] { return f.page->searching(); }));
    QVERIFY(f.messages().contains("message 70") && !f.messages().contains("message 100"));

    f.type("hello");
    {
        Confirmation confirmation{[](FextSendDialog& dialog) { dialog.reject(); }};
        f.composer().send();
        QVERIFY(f.page->searching());
    }
    f.publisher->at_publish = [&] {
        f.record->PutUnconfirmed(fexttest::Unconfirmed(9000, "hello"));
        f.record->PublishMempool();
    };
    Confirmation confirmation{SendAtOnce};
    f.composer().send();
    QVERIFY(!f.page->searching());
    QVERIFY(f.page->searchBar()->text().isEmpty());
    QVERIFY(WaitFor([&] { return f.settle() && f.heldMessages().value(f.model().rowCount() - 1) == "hello"; }));
    const FextTableView& view{*f.page->tableView()};
    QVERIFY(view.viewport()->rect().intersects(view.visualRect(f.model().index(f.model().rowCount() - 1, FextMessageModel::MESSAGE_COLUMN))));
    fexttest::Shot(*f.page, "composer-sent");
}

//! The line says where the message shows: at once, in the list once a block holds it, or not while the record is off.
void FextComposerTests::whereAMessageShows()
{
    ComposerFixture f;
    f.record->SetState(opreturn::State::RUNNING);
    const auto note = [&]() -> QString {
        f.record->Notify(fexttest::Change(opreturn::RecordChange::STATUS));
        QTest::qWait(50);
        f.type("hello");
        Confirmation confirmation{SendAtOnce};
        f.composer().send();
        return f.composer().note();
    };
    f.record->SetMempool(true);
    QVERIFY(note().contains("as unconfirmed until a block holds it"));
    f.record->SetMempool(false);
    QVERIFY(note().contains("once a block holds it"));
    f.record->SetState(opreturn::State::OFF);
    QVERIFY(note().contains("while the FEXT record is off"));
}

//! What is pasted goes in as plain text, what is copied out offers plain text only, and nothing is dropped in.
void FextComposerTests::plainTextOnly()
{
    ComposerFixture f;
    FextMessageEdit& edit{*f.composer().edit()};
    QVERIFY(!edit.acceptDrops());
    QMimeData* const pasted{new QMimeData};
    pasted->setText("plain");
    pasted->setHtml("<b>rich</b>");
    QApplication::clipboard()->setMimeData(pasted);
    edit.paste();
    QCOMPARE(edit.toPlainText(), QString("plain"));
    edit.selectAll();
    edit.copy();
    QCOMPARE(QApplication::clipboard()->mimeData()->formats(), QStringList{"text/plain"});
    QCOMPARE(QApplication::clipboard()->text(), QString("plain"));
}

//! The composer takes the height its texts need, and the list the rest, on a page of any height; and the confirmation
//! shows each of its texts in full.
void FextComposerTests::nothingCutOff()
{
    const auto in_full = [](const QWidget& widget) {
        for (const QLabel* const label : widget.findChildren<QLabel*>()) {
            if (label->isVisible() && label->height() < label->heightForWidth(label->width())) return false;
        }
        return true;
    };
    ComposerFixture f;
    for (const int height : {500, 680, 1000}) {
        f.page->resize(700, height);
        for (const int bytes : {5, 81}) {
            f.type(QString(bytes, 'x'));
            QApplication::processEvents();
            // Qt may give it the height of its texts at another width: a line more, whatever the page's height.
            const int spare{f.composer().height() - f.composer().heightForWidth(f.composer().width())};
            QVERIFY2(spare >= 0 && spare <= f.composer().fontMetrics().lineSpacing(), qPrintable(QString::number(spare)));
            QVERIFY(in_full(f.composer()));
        }
    }
    Confirmation confirmation{[&](FextSendDialog& dialog) {
        QVERIFY(in_full(dialog));
        dialog.resize(100, 100);
        QVERIFY(in_full(dialog));
        dialog.reject();
    }};
    f.composer().send();
    QCOMPARE(confirmation.shown, 1);
}

//! A page without a publisher has no composer. With one, its controls have names for a screen reader, and Tab goes from
//! the list to the box, with at most the list's header between them, and from there to
//! the fee and to Send.
void FextComposerTests::namesAndTabOrder()
{
    PageFixture without;
    QVERIFY(!without.page->composer());
    ComposerFixture f;
    f.type("hello");
    for (const QWidget* const widget : f.composer().findChildren<QWidget*>()) {
        if (widget->focusPolicy() == Qt::NoFocus || !widget->isVisible()) continue;
        QVERIFY2(!widget->accessibleName().isEmpty(), widget->metaObject()->className());
    }
    f.page->activateWindow();
    QVERIFY(QTest::qWaitForWindowActive(f.page.get()));
    f.page->tableView()->setFocus();
    QTest::keyClick(QApplication::focusWidget(), Qt::Key_Tab);
    // Newer versions of Qt keep the list's header right after the list; the Qt of the release builds goes on to the box.
    if (QApplication::focusWidget() == f.page->tableView()->horizontalHeader()) {
        QTest::keyClick(QApplication::focusWidget(), Qt::Key_Tab);
    }
    QCOMPARE(QApplication::focusWidget(), static_cast<QWidget*>(f.composer().edit()));
    for (QPushButton* const button : {f.composer().feeButton(), f.composer().sendButton()}) {
        QTest::keyClick(QApplication::focusWidget(), Qt::Key_Tab);
        QCOMPARE(QApplication::focusWidget(), static_cast<QWidget*>(button));
    }
}
