// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <qt/fext/fextcomposer.h>

#include <fext/text.h>
#include <qt/fext/displaytext.h>
#include <qt/fext/fextcoindialog.h>
#include <qt/fext/fextfeedialog.h>
#include <qt/fext/fextstyle.h>
#include <qt/fext/fexttexts.h>
#include <qt/fext/fexttextview.h>
#include <qt/fext/safeconnect.h>
#include <uint256.h>

#include <algorithm>
#include <limits>
#include <utility>

#include <QApplication>
#include <QByteArray>
#include <QCheckBox>
#include <QDesktopWidget>
#include <QFontMetrics>
#include <QFrame>
#include <QGridLayout>
#include <QGuiApplication>
#include <QHBoxLayout>
#include <QKeySequence>
#include <QLabel>
#include <QLayout>
#include <QLocale>
#include <QMargins>
#include <QMimeData>
#include <QPalette>
#include <QPointer>
#include <QPushButton>
#include <QRect>
#include <QScreen>
#include <QScrollArea>
#include <QShortcut>
#include <QSize>
#include <QSizePolicy>
#include <QTextCursor>
#include <QTextDocument>
#include <QTextDocumentFragment>
#include <QVBoxLayout>
#include <QVector>

namespace {

using fext::GuardPlace;
using fext::PublishResult;
using fext::PublishState;

//! The lines of text the composer's box shows; a longer message scrolls.
constexpr int EDIT_LINES{2};
//! The confirmation's width, and the lines of the message it shows at least and at most.
constexpr int DIALOG_WIDTH{620};
constexpr int DIALOG_MIN_LINES{2};
constexpr int DIALOG_MAX_LINES{8};
//! The least height of the part of the confirmation that scrolls on a low screen.
constexpr int LEAST_TEXT_HEIGHT{120};
//! A paragraph of the confirmation's text view holds at most this many code points (see FextTextView).
constexpr size_t BLOCK_CODE_POINTS{2048};
constexpr int COUNTDOWN_MS{1000};

std::vector<uint32_t> CodePoints(const QString& text)
{
    const QVector<uint> code_points{text.toUcs4()};
    return {code_points.begin(), code_points.end()};
}

//! The height of a text box that shows this many lines.
int HeightOfLines(const QPlainTextEdit& edit, int lines)
{
    return lines * QFontMetrics(edit.font()).lineSpacing() + 2 * int(edit.document()->documentMargin()) + 2 * edit.frameWidth();
}

//! The height that a layout needs at this width, its wrapped texts included.
int HeightAt(QLayout& layout, int width)
{
    return layout.hasHeightForWidth() ? layout.totalHeightForWidth(width) : layout.totalSizeHint().height();
}

//! The height that a dialog can have on the screen of this window, with room for the window's own frame.
int HeightOnScreen(const QWidget* parent)
{
    const QRect screen{parent ? QApplication::desktop()->availableGeometry(parent) : QGuiApplication::primaryScreen()->availableGeometry()};
    return screen.height() * 9 / 10;
}

QLabel* PlainLabel(QWidget* parent)
{
    QLabel* const label{new QLabel(parent)};
    label->setTextFormat(Qt::PlainText);
    label->setTextInteractionFlags(Qt::NoTextInteraction);
    label->setWordWrap(true);
    return label;
}

//! The bytes a text is sent as: without the white space at its end, which no reader sees.
QByteArray SentBytes(const QString& typed)
{
    int end{typed.size()};
    while (end > 0 && typed.at(end - 1).isSpace()) --end;
    return typed.left(end).toUtf8();
}

} // namespace

namespace fext {

TypedMessage ReadMessage(const QString& typed, size_t max_bytes)
{
    TypedMessage message;
    const QByteArray utf8{SentBytes(typed)};
    message.bytes.assign(utf8.begin(), utf8.end());
    if (message.bytes.size() > max_bytes) {
        message.blank = message.bytes.empty();
        return message;
    }
    std::vector<uint32_t> decoded;
    DecodeUtf8(message.bytes, decoded);
    const Mapped shown{DisplayMap(decoded, DisplayMode::MULTI_LINE)};
    message.blank = IsBlank(shown);
    message.refused = shown.Counts().Total();
    return message;
}

QString WithoutRefused(const QString& typed)
{
    std::vector<uint32_t> text{CodePoints(typed)};
    std::replace(text.begin(), text.end(), uint32_t{'\t'}, uint32_t{' '});
    // What is left when marks go can bring two characters together that the rules look at as a pair: again, until the
    // rules leave the text as it is. Each round takes at least one character out.
    for (;;) {
        const Mapped shown{DisplayMap(text, DisplayMode::MULTI_LINE)};
        const DisplayCounts& counts{shown.Counts()};
        if (counts.Total() == 0) return MakeDisplayText(shown).text();
        text = shown.Text();
        // The marks: U+FFFD, and for an ASCII control its picture (U+2400 to U+241F, and U+2421).
        text.erase(std::remove_if(text.begin(), text.end(), [&counts](uint32_t c) {
            return c == REPLACEMENT_CHARACTER || (counts.control > 0 && ((c >= 0x2400 && c <= 0x241F) || c == 0x2421));
        }), text.end());
    }
}

} // namespace fext

FextMessageEdit::FextMessageEdit(QWidget* parent) : QPlainTextEdit(parent)
{
    setAcceptDrops(false);
    setTabChangesFocus(true);
}

QMimeData* FextMessageEdit::createMimeDataFromSelection() const
{
    return fext::PlainMimeData(fext::Guard(GuardPlace::PAGE, QString{}, [&] { return textCursor().selection().toPlainText(); }));
}

FextSendDialog::FextSendDialog(const std::vector<unsigned char>& message, const fext::PreparedMessage& prepared, const QString& wallet,
                               const std::function<QString(CAmount)>& amount, QWidget* parent)
    : QDialog(parent), m_send(new QPushButton(this)), m_cancel(new QPushButton(this))
{
    setWindowTitle(tr("Send this message?"));
    setAccessibleName(tr("Send this message?"));
    QVBoxLayout* const layout{new QVBoxLayout(this)};
    // What the user reads scrolls where the screen is too low for all of it. What the user ticks and presses, with the
    // warnings that the ticks answer, stands under it and is always in sight.
    QScrollArea* const area{new QScrollArea(this)};
    area->setObjectName(QStringLiteral("factsArea"));
    area->setFrameShape(QFrame::NoFrame);
    area->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    area->setWidgetResizable(true);
    QWidget* const reading{new QWidget(area)};
    QVBoxLayout* const to_read{new QVBoxLayout(reading)};
    to_read->setContentsMargins(0, 0, 0, 0);

    // The bytes that the transaction holds, shown as every FEXT tab shows a message of a stranger.
    FextTextView* const text{new FextTextView(this)};
    std::vector<uint32_t> decoded;
    fext::DecodeUtf8(message, decoded);
    text->showBlocks(fext::MakeDisplayBlocks(fext::DisplayMap(decoded, fext::DisplayMode::MULTI_LINE), std::numeric_limits<size_t>::max(), BLOCK_CODE_POINTS));
    text->setAccessibleName(tr("The message, as readers will see it"));
    const int lines{int(std::count(message.begin(), message.end(), uint8_t{'\n'})) + int(message.size() / 60) + 1};
    text->setFixedHeight(HeightOfLines(*text, std::max(DIALOG_MIN_LINES, std::min(lines, DIALOG_MAX_LINES))));
    to_read->addWidget(text);

    QGridLayout* const facts{new QGridLayout};
    facts->setColumnStretch(1, 1);
    const auto add_fact = [&](const QString& name, QLabel* value) {
        QLabel* const label{PlainLabel(this)};
        label->setWordWrap(false);
        fext::SetPlain(*label, fext::DataText(name));
        const int row{facts->rowCount()};
        facts->addWidget(label, row, 0);
        facts->addWidget(value, row, 1);
    };
    const QLocale locale;
    QLabel* const size{PlainLabel(this)};
    size->setText(tr("%1 bytes").arg(fext::NumberText(int64_t(message.size()))));
    add_fact(tr("Size"), size);
    const QString fee_text{amount(prepared.fee)};
    QLabel* const fee{PlainLabel(this)};
    fee->setObjectName(QStringLiteral("feeLabel"));
    fee->setText(tr("%1 (%2 atom/vB for %3 vB)").arg(fee_text, locale.toString(prepared.vsize > 0 ? double(prepared.fee) / double(prepared.vsize) : 0.0, 'f', 2), fext::NumberText(prepared.vsize)));
    add_fact(tr("Fee"), fee);
    // The message itself has no value: what the coins hold is the fee and the change.
    QLabel* const coins{PlainLabel(this)};
    coins->setObjectName(QStringLiteral("coinsLabel"));
    const QString value{amount(prepared.fee + prepared.change)};
    const QString number{fext::NumberText(prepared.coins)};
    if (prepared.coins == 1 && prepared.coins_chosen) {
        coins->setText(tr("1 coin of %1, which you chose").arg(value));
    } else if (prepared.coins == 1) {
        coins->setText(tr("1 coin of %1, which the wallet chose").arg(value));
    } else if (prepared.coins_chosen) {
        coins->setText(tr("%1 coins of %2 together, which you chose").arg(number, value));
    } else {
        coins->setText(tr("%1 coins of %2 together, which the wallet chose").arg(number, value));
    }
    add_fact(tr("Paid with"), coins);
    QLabel* const change{PlainLabel(this)};
    change->setObjectName(QStringLiteral("changeLabel"));
    if (prepared.change > 0 && prepared.change_to_payer) {
        change->setText(tr("%1 goes back to the address that pays").arg(amount(prepared.change)));
    } else if (prepared.change > 0) {
        change->setText(tr("%1 comes back to this wallet, to a new address").arg(amount(prepared.change)));
    } else {
        change->setText(tr("nothing comes back"));
    }
    add_fact(tr("Change"), change);
    QLabel* const from{PlainLabel(this)};
    fext::SetPlain(*from, fext::DataText(wallet));
    add_fact(tr("Wallet"), from);
    if (prepared.payer_address.isEmpty()) {
        QLabel* const payer{PlainLabel(this)};
        payer->setText(tr("a coin without an address"));
        add_fact(tr("Paid by"), payer);
    } else {
        FextIdLabel* const payer{new FextIdLabel(this)};
        payer->setObjectName(QStringLiteral("payerLabel"));
        fext::SetPlain(*payer, fext::DataText(prepared.payer_address));
        payer->setAccessibleDescription(tr("The address that readers see as Paid by"));
        add_fact(tr("Paid by"), payer);
    }
    to_read->addLayout(facts);
    if (prepared.payers > 1) {
        QLabel* const linked{PlainLabel(this)};
        linked->setObjectName(QStringLiteral("linkedLabel"));
        linked->setText(tr("Coins of %1 addresses of this wallet pay for this message, so everyone can see that these addresses belong together.")
                            .arg(fext::NumberText(int64_t(prepared.payers))));
        to_read->addWidget(linked);
    }
    if (prepared.unconfirmed) {
        QLabel* const unconfirmed{PlainLabel(this)};
        unconfirmed->setObjectName(QStringLiteral("unconfirmedLabel"));
        unconfirmed->setText(tr("A coin that pays is not confirmed yet. If its transaction never confirms, this message will not confirm either."));
        to_read->addWidget(unconfirmed);
    }
    if (prepared.chosen_rate != 0 && prepared.wallet_fee > 0) {
        QLabel* const chosen{PlainLabel(this)};
        chosen->setObjectName(QStringLiteral("chosenFeeLabel"));
        chosen->setText(tr("You chose this fee rate. At the wallet's own rate the fee would be about %1.").arg(amount(prepared.wallet_fee)));
        to_read->addWidget(chosen);
    }

    QLabel* const notes{PlainLabel(this)};
    notes->setObjectName(QStringLiteral("notesLabel"));
    notes->setText(tr("The message is public for good: everyone can read it, and nobody can change it or take it back. It is not encrypted.\n\n"
                      "Everyone can see the address that paid, and follow the change. Whoever knows that the address is yours knows that you sent the message.\n\n"
                      "Your node gives the message to its own peers first. Without Tor or a proxy, they can link it to your IP address."));
    to_read->addWidget(notes);
    if (!prepared.wallet_broadcast) {
        QLabel* const broadcast{PlainLabel(this)};
        broadcast->setObjectName(QStringLiteral("broadcastLabel"));
        broadcast->setText(tr("This program was started with -walletbroadcast=0. Send gives the message to the node's peers all the same."));
        to_read->addWidget(broadcast);
    }
    area->setWidget(reading);
    // As the dialog's own background: setWidget() turns this on.
    reading->setAutoFillBackground(false);
    area->viewport()->setAutoFillBackground(false);
    layout->addWidget(area, 1);

    if (message.size() > fext::LEGACY_RELAY_BYTES) {
        QLabel* const large{PlainLabel(this)};
        large->setObjectName(QStringLiteral("largeLabel"));
        large->setText(tr("Nodes and miners with a %1-byte limit refuse longer messages. Until a miner takes it, the transaction and "
                          "its change stay unconfirmed, and there is no way to call it back.")
                           .arg(fext::NumberText(int64_t(fext::LEGACY_RELAY_BYTES))));
        layout->addWidget(large);
        m_may_never_confirm = new QCheckBox(tr("I understand that this message may never confirm."), this);
        m_may_never_confirm->setAccessibleName(tr("I understand that this message may never confirm."));
        layout->addWidget(m_may_never_confirm);
        fext::SafeConnect(m_may_never_confirm, &QCheckBox::toggled, this, GuardPlace::PAGE, [this](bool) { updateSend(); });
    }
    if (prepared.fee >= fext::HIGH_FEE) {
        QLabel* const high{PlainLabel(this)};
        high->setObjectName(QStringLiteral("highFeeLabel"));
        QPalette palette{high->palette()};
        palette.setColor(QPalette::WindowText, fext::ProblemColour(palette.color(QPalette::Window)));
        high->setPalette(palette);
        high->setText(tr("The fee of this message is high: %1. The miner who takes the message keeps it, and there is no way to get it back.").arg(fee_text));
        layout->addWidget(high);
        m_high_fee = new QCheckBox(tr("I want to pay a fee of %1 for this message.").arg(fee_text), this);
        m_high_fee->setAccessibleName(tr("I want to pay a fee of %1 for this message.").arg(fee_text));
        layout->addWidget(m_high_fee);
        fext::SafeConnect(m_high_fee, &QCheckBox::toggled, this, GuardPlace::PAGE, [this](bool) { updateSend(); });
    }

    QHBoxLayout* const buttons{new QHBoxLayout};
    buttons->addStretch(1);
    m_send->setAutoDefault(false);
    m_cancel->setText(tr("Cancel"));
    m_cancel->setAccessibleName(tr("Cancel"));
    m_cancel->setDefault(true);
    buttons->addWidget(m_send);
    buttons->addWidget(m_cancel);
    layout->addLayout(buttons);
    fext::SafeConnect(m_send, &QPushButton::clicked, this, GuardPlace::PAGE, [this](bool) { accept(); });
    fext::SafeConnect(m_cancel, &QPushButton::clicked, this, GuardPlace::PAGE, [this](bool) { reject(); });
    m_countdown.setInterval(COUNTDOWN_MS);
    fext::SafeConnect(&m_countdown, &QTimer::timeout, this, GuardPlace::PAGE, [this] {
        if (--m_seconds_left <= 0) m_countdown.stop();
        updateSend();
    });
    m_countdown.start();
    updateSend();
    m_cancel->setFocus();
    // The wrapped texts need this height at this width; a window made smaller would cut them off, so on a low screen
    // the part to read scrolls.
    const QMargins margins{layout->contentsMargins()};
    const int text_height{HeightAt(*to_read, DIALOG_WIDTH - margins.left() - margins.right())};
    area->setFixedHeight(text_height);
    const int full_height{HeightAt(*layout, DIALOG_WIDTH)};
    area->setMinimumHeight(0);
    area->setMaximumHeight(QWIDGETSIZE_MAX);
    const int height{std::min(full_height, std::max(full_height - text_height + LEAST_TEXT_HEIGHT, HeightOnScreen(parent)))};
    const bool scrolls{height < full_height};
    area->setFocusPolicy(scrolls ? Qt::StrongFocus : Qt::NoFocus);
    // A scroll bar that came and went while the window gets its size would leave the texts too narrow to fit.
    area->setVerticalScrollBarPolicy(scrolls ? Qt::ScrollBarAlwaysOn : Qt::ScrollBarAlwaysOff);
    setMinimumSize(DIALOG_WIDTH, height);
    resize(DIALOG_WIDTH, height);
}

void FextSendDialog::updateSend()
{
    if (m_seconds_left > 0) {
        m_send->setText(tr("Send (%1)").arg(m_seconds_left));
    } else {
        m_send->setText(tr("Send"));
    }
    m_send->setAccessibleName(tr("Send this message"));
    const auto ticked = [](const QCheckBox* box) { return !box || box->isChecked(); };
    m_send->setEnabled(m_seconds_left <= 0 && ticked(m_may_never_confirm) && ticked(m_high_fee));
}

FextComposer::FextComposer(std::unique_ptr<FextPublisher> publisher, QWidget* parent)
    : QWidget(parent), m_publisher(std::move(publisher)), m_title(PlainLabel(this)), m_edit(new FextMessageEdit(this)),
      m_note(PlainLabel(this)), m_remove(new QPushButton(this)), m_coins(new QPushButton(this)), m_fee(new QPushButton(this)), m_send(new QPushButton(this))
{
    // Its wrapped texts would take a share of a tall page: the list gets it.
    setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Maximum);
    QVBoxLayout* const layout{new QVBoxLayout(this)};
    layout->setContentsMargins(4, 4, 4, 4);
    layout->setSpacing(4);
    layout->addWidget(m_title);
    m_edit->setAccessibleName(tr("Write a public message"));
    m_edit->setPlaceholderText(tr("Write a public message…"));
    m_edit->setFixedHeight(HeightOfLines(*m_edit, EDIT_LINES));
    layout->addWidget(m_edit);
    QHBoxLayout* const row{new QHBoxLayout};
    row->addWidget(m_note, 1);
    m_remove->setText(tr("Remove them"));
    m_remove->setAccessibleName(tr("Remove the characters that FEXT does not send"));
    m_remove->setAutoDefault(false);
    m_remove->hide();
    row->addWidget(m_remove, 0, Qt::AlignTop);
    layout->addLayout(row);
    QHBoxLayout* const buttons{new QHBoxLayout};
    m_coins->setToolTip(tr("Choose the coins that pay for the next message"));
    m_coins->setAutoDefault(false);
    buttons->addWidget(m_coins);
    m_fee->setToolTip(tr("Choose the fee rate of the next message"));
    m_fee->setAutoDefault(false);
    buttons->addWidget(m_fee);
    buttons->addStretch(1);
    m_send->setText(tr("Send…"));
    m_send->setAccessibleName(tr("Send the message"));
    m_send->setToolTip(tr("Shows the fee and asks before anything is sent (Ctrl+Enter)"));
    m_send->setAutoDefault(false);
    buttons->addWidget(m_send);
    layout->addLayout(buttons);
    setChoices({});

    fext::SafeConnect(m_edit, &QPlainTextEdit::textChanged, this, GuardPlace::PAGE, [this] { textChanged(); });
    fext::SafeConnect(m_remove, &QPushButton::clicked, this, GuardPlace::PAGE, [this](bool) {
        const QString cleaned{fext::WithoutRefused(m_edit->toPlainText())};
        // One step of the box's own undo.
        QTextCursor cursor{m_edit->document()};
        cursor.select(QTextCursor::Document);
        cursor.insertText(cleaned);
        m_edit->setFocus();
    });
    fext::SafeConnect(m_coins, &QPushButton::clicked, this, GuardPlace::PAGE, [this](bool) { chooseCoins(); });
    fext::SafeConnect(m_fee, &QPushButton::clicked, this, GuardPlace::PAGE, [this](bool) { chooseFee(); });
    fext::SafeConnect(m_send, &QPushButton::clicked, this, GuardPlace::PAGE, [this](bool) { send(); });
    for (const int key : {Qt::Key_Return, Qt::Key_Enter}) {
        QShortcut* const shortcut{new QShortcut(QKeySequence(Qt::CTRL + key), m_edit)};
        shortcut->setContext(Qt::WidgetShortcut);
        fext::SafeConnect(shortcut, &QShortcut::activated, this, GuardPlace::PAGE, [this] { send(); });
    }
    refresh();
}

FextComposer::~FextComposer() = default;

QString FextComposer::note() const
{
    return m_note->text();
}

void FextComposer::setNodeState(bool syncing, ShownIn shown_in)
{
    m_shown_in = shown_in;
    if (syncing == m_syncing) return;
    m_syncing = syncing;
    updateNote();
}

void FextComposer::refresh()
{
    if (m_stopped) return;
    const auto before = m_facts;
    m_facts = m_publisher->facts();
    // What became of a message of another wallet says nothing about this one, and what was chosen for it is not chosen
    // for this one.
    if (m_facts.wallet_id != before.wallet_id || m_facts.wallet != before.wallet) {
        m_outcome_shown = false;
        setChoices({});
    }
    if (m_facts.wallet.isEmpty()) {
        m_title->setText(tr("Send a message"));
    } else {
        m_title->setText(tr("Send a message, paid for by the wallet %1").arg(fext::DataText(m_facts.wallet).text()));
    }
    // Another wallet, or the limit of the node.
    m_typed = fext::ReadMessage(m_edit->toPlainText(), m_facts.max_bytes);
    updateNote();
}

void FextComposer::stop()
{
    m_stopped = true;
    m_send->setEnabled(false);
    m_coins->setEnabled(false);
    m_fee->setEnabled(false);
}

void FextComposer::textChanged()
{
    m_typed = fext::ReadMessage(m_edit->toPlainText(), m_facts.max_bytes);
    m_outcome_shown = false;
    updateNote();
}

void FextComposer::showNote(const QString& text, bool problem)
{
    QPalette palette{this->palette()};
    if (problem) palette.setColor(QPalette::WindowText, fext::ProblemColour(palette.color(QPalette::Window)));
    m_note->setPalette(palette);
    fext::SetPlain(*m_note, fext::DataText(text));
}

void FextComposer::setAmountFormatter(std::function<QString(CAmount)> formatter)
{
    m_amount = std::move(formatter);
    // The button can name an amount.
    setChoices(m_choices, m_chosen_value);
}

void FextComposer::setChoices(const fext::PaymentChoices& choices, CAmount chosen_value)
{
    m_choices = choices;
    m_chosen_value = chosen_value;
    if (m_choices.coins.empty()) {
        m_coins->setText(tr("Coins: automatic…"));
        m_coins->setAccessibleName(tr("Coins that pay for the next message: automatic"));
    } else {
        const QString coins{m_choices.coins.size() == 1 ? tr("1 coin") : tr("%1 coins").arg(fext::NumberText(int64_t(m_choices.coins.size())))};
        const QString value{m_amount ? m_amount(m_chosen_value) : QString{}};
        if (m_choices.change_to_payer) {
            m_coins->setText(tr("Coins: %1, %2, change back to it…").arg(coins, value));
        } else {
            m_coins->setText(tr("Coins: %1, %2…").arg(coins, value));
        }
        m_coins->setAccessibleName(tr("Coins that pay for the next message: %1, %2").arg(coins, value));
    }
    if (m_choices.fee_rate == 0) {
        m_fee->setText(tr("Fee: the wallet's own rate…"));
        m_fee->setAccessibleName(tr("Fee of the next message: the wallet's own rate"));
    } else {
        const QString rate{fext::RateNumberText(m_choices.fee_rate)};
        m_fee->setText(tr("Fee: %1 atom/vB…").arg(rate));
        m_fee->setAccessibleName(tr("Fee of the next message: %1 atom/vB").arg(rate));
    }
}

void FextComposer::chooseCoins()
{
    if (m_sending || m_stopped) return;
    refresh();
    if (!m_coins->isEnabled()) return;
    // As for the fee, below.
    const QPointer<FextComposer> self{this};
    const auto before = m_facts;
    const int64_t bytes{m_typed.blank ? 0 : int64_t(m_typed.bytes.size())};
    const CAmount rate{m_choices.fee_rate != 0 ? m_choices.fee_rate : m_publisher->feeFacts().wallet_rate};
    const QPointer<FextCoinDialog> dialog{new FextCoinDialog(m_publisher->coinFacts(), m_choices, rate, bytes, m_amount, this)};
    const bool chosen{dialog->exec() == QDialog::Accepted};
    const fext::PaymentChoices choices{chosen && dialog ? dialog->choices() : fext::PaymentChoices{}};
    CAmount value{0};
    if (chosen && dialog) {
        for (const fext::PayingCoin& coin : dialog->model()->ticked()) value += coin.value;
    }
    delete dialog.data();
    if (!self || m_stopped || !chosen) return;
    refresh();
    if (m_facts.wallet_id != before.wallet_id || m_facts.wallet != before.wallet) return;
    setChoices(choices, value);
}

void FextComposer::chooseFee()
{
    if (m_sending || m_stopped) return;
    refresh();
    if (!m_fee->isEnabled()) return;
    // The dialog runs an event loop: the composer may be gone after it, and another wallet may be the one to pay.
    const QPointer<FextComposer> self{this};
    const auto before = m_facts;
    const int64_t bytes{m_typed.blank ? 0 : int64_t(m_typed.bytes.size())};
    const QPointer<FextFeeDialog> dialog{new FextFeeDialog(m_publisher->feeFacts(), m_choices.fee_rate, bytes, m_amount, this)};
    const bool chosen{dialog->exec() == QDialog::Accepted};
    const CAmount rate{chosen && dialog ? dialog->rate() : 0};
    delete dialog.data();
    if (!self || m_stopped || !chosen) return;
    refresh();
    if (m_facts.wallet_id != before.wallet_id || m_facts.wallet != before.wallet) return;
    fext::PaymentChoices choices{m_choices};
    choices.fee_rate = rate;
    setChoices(choices, m_chosen_value);
}

void FextComposer::updateNote()
{
    const PublishState state{m_facts.state == PublishState::READY && m_syncing ? PublishState::SYNCING : m_facts.state};
    const bool too_long{m_typed.bytes.size() > m_facts.max_bytes};
    m_send->setEnabled(!m_stopped && !m_sending && state == PublishState::READY && !m_typed.blank && !too_long && m_typed.refused == 0);
    m_remove->setVisible(state == PublishState::READY && m_typed.refused > 0);
    m_coins->setEnabled(!m_stopped && !m_sending && state == PublishState::READY);
    m_fee->setEnabled(m_coins->isEnabled());
    if (m_outcome_shown) return;
    switch (state) {
    case PublishState::NO_WALLET:
        showNote(tr("Open a wallet to send a message."));
        return;
    case PublishState::WATCH_ONLY:
        showNote(tr("This wallet holds no private keys, so it cannot pay for a message."));
        return;
    case PublishState::DATA_OFF:
        showNote(tr("This node was started with -datacarrier=0 or a -datacarriersize that is too small, so it sends no message."));
        return;
    case PublishState::SYNCING:
        showNote(tr("The node is still catching up with the chain. You can send a message once it has finished."));
        return;
    case PublishState::READY:
        break;
    }
    const QString size{fext::NumberText(int64_t(m_typed.bytes.size()))};
    if (too_long) {
        showNote(tr("%1 bytes. This node sends at most %2 bytes.").arg(size, fext::NumberText(int64_t(m_facts.max_bytes))), true);
    } else if (m_typed.refused > 0) {
        showNote(tr("%1 bytes. FEXT does not send control characters or invisible characters, and this text holds %2.").arg(size, fext::NumberText(int64_t(m_typed.refused))), true);
    } else if (m_typed.blank) {
        showNote(tr("Everyone can read a message, and nobody can take it back."));
    } else if (m_typed.bytes.size() > fext::LEGACY_RELAY_BYTES) {
        showNote(tr("%1 bytes. Above %2 bytes, some nodes refuse the message and it may never confirm.").arg(size, fext::NumberText(int64_t(fext::LEGACY_RELAY_BYTES))));
    } else {
        showNote(tr("%1 of %2 bytes under the older relay limit.").arg(size, fext::NumberText(int64_t(fext::LEGACY_RELAY_BYTES))));
    }
}

void FextComposer::send()
{
    if (m_sending) return;
    refresh();
    if (!m_send->isEnabled()) return;
    // The passphrase dialog and the confirmation run event loops: the composer may be gone after each.
    const QPointer<FextComposer> self{this};
    const std::vector<unsigned char> message{m_typed.bytes};
    const fext::PaymentChoices choices{m_choices};
    const QString wallet{m_facts.wallet};
    m_sending = true;
    m_outcome_shown = false;
    m_send->setEnabled(false);
    m_coins->setEnabled(false);
    m_fee->setEnabled(false);
    // Whatever happens below, also an exception, the composer can send again.
    struct Done {
        const QPointer<FextComposer>& composer;
        ~Done()
        {
            if (!composer) return;
            composer->m_sending = false;
            fext::Guard(GuardPlace::PAGE, [this] { composer->updateNote(); });
        }
    } const done{self};

    fext::PreparedMessage prepared;
    fext::DisplayText reason;
    PublishResult result{m_publisher->prepare(message, choices, prepared, reason)};
    if (!self || m_stopped) return;
    if (result == PublishResult::DONE) {
        const QPointer<FextSendDialog> dialog{new FextSendDialog(message, prepared, wallet, m_amount, this)};
        const bool confirmed{dialog->exec() == QDialog::Accepted};
        delete dialog.data();
        if (!self || m_stopped) return;
        if (!confirmed) {
            result = PublishResult::CANCELLED;
        } else {
            Q_EMIT sending(prepared.tx->GetHash());
            result = m_publisher->publish(prepared, reason);
        }
    }
    m_outcome_shown = true;
    if (result == PublishResult::CANCELLED) {
        showNote(tr("Nothing was sent."));
        return;
    }
    if (result == PublishResult::FAILED) {
        showNote(tr("Nothing was sent: %1").arg(reason.isEmpty() ? tr("the message could not be prepared") : reason.text()), true);
        return;
    }
    // The text goes, and with it what the box could bring back by Undo: it was sent. That changes the text, and so the
    // line, which says what became of the message from here on.
    m_edit->clear();
    setChoices({});
    m_outcome_shown = true;
    switch (m_shown_in) {
    case ShownIn::LIST_NOW:
        showNote(tr("Sent. The message shows at the end of the list, as unconfirmed until a block holds it."));
        break;
    case ShownIn::LIST_LATER:
        showNote(tr("Sent. The message shows in the list once a block holds it."));
        break;
    case ShownIn::NOWHERE_YET:
        showNote(tr("Sent. The list does not show it while the FEXT record is off."));
        break;
    }
    Q_EMIT sent();
}
