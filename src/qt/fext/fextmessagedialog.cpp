// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <qt/fext/fextmessagedialog.h>

#include <opreturn/script.h>
#include <qt/fext/displaytext.h>
#include <qt/fext/fextstyle.h>
#include <qt/fext/fexttexts.h>
#include <qt/fext/fexttextview.h>
#include <qt/fext/fextworker.h>
#include <qt/fext/safeconnect.h>
#include <qt/guiutil.h>

#include <algorithm>
#include <vector>

#include <QDialogButtonBox>
#include <QFormLayout>
#include <QHBoxLayout>
#include <QLabel>
#include <QLocale>
#include <QPalette>
#include <QPushButton>
#include <QStackedWidget>
#include <QStringList>
#include <QTabBar>
#include <QTabWidget>
#include <QTimer>
#include <QVBoxLayout>

namespace {

using fext::GuardPlace;
using Where = FextMessageStatus::Where;

//! The names of the window's slots that a worker posts to (FextReply), and of their types.
const char* const DETAILS_METHOD{"onDetails"};
const char* const DETAILS_TYPE{"FextMessageDetailsPtr"};
const char* const STATUS_METHOD{"onStatus"};
const char* const STATUS_TYPE{"FextMessageStatusPtr"};

//! The lines the hex view gets in one event while it is filled: about a twentieth of a second's work on a slow
//! computer (2,048 lines took 4 ms here).
constexpr size_t HEX_LINES_PER_EVENT{2048};
//! The size the window opens at: room for the form and about twenty lines of the message.
constexpr int WINDOW_WIDTH{720};
constexpr int WINDOW_HEIGHT{700};

//! A label of the window: plain text, never a link. `selectable` for a value a user may want to copy (an id, an
//! address): a FextIdLabel, which the keyboard reaches and which copies plain text only.
QLabel* PlainLabel(QWidget* parent, bool selectable = false)
{
    if (selectable) return new FextIdLabel(parent);
    QLabel* const label{new QLabel(parent)};
    label->setTextFormat(Qt::PlainText);
    label->setOpenExternalLinks(false);
    label->setTextInteractionFlags(Qt::NoTextInteraction);
    label->setWordWrap(true);
    return label;
}

//! Gives a label of program text that explains the fields the grey of the program's secondary text.
void SetSecondary(QLabel& label)
{
    QPalette palette{label.palette()};
    palette.setColor(QPalette::WindowText, fext::ProgramTextColor(palette, false));
    label.setPalette(palette);
}

} // namespace

FextMessageDialog::FextMessageDialog(std::shared_ptr<FextWorker> worker, const FextMessageId& id, const FextRowData* row, QWidget* parent)
    : QDialog(parent), m_worker(std::move(worker)), m_reply(std::make_shared<FextReply>(this)), m_id(id)
{
    fext::RegisterDetailsMetaTypes();
    setAttribute(Qt::WA_DeleteOnClose);
    setWindowTitle(tr("Message details"));
    setAccessibleName(tr("Message details"));
    setSizeGripEnabled(true);
    resize(WINDOW_WIDTH, WINDOW_HEIGHT);
    setUpForm();
    setUpContent();
    setUpButtons();
    if (row) {
        showRow(*row);
    } else {
        m_status_value->setText(tr("Loading…"));
        m_burned_title->hide();
        m_burned_value->hide();
        m_others_title->hide();
        m_others_value->hide();
        m_payer_inputs->hide();
        m_payer_note->hide();
    }
    // Tab reaches the ids after the message, so that the window opens with the focus where it did before they took
    // the focus at all: on the message, not on the first id.
    setTabOrder(m_hex_view, m_block_hash);
    setTabOrder(m_block_hash, m_txid_value);
    setTabOrder(m_txid_value, m_payer_value);
    requestDetails();
}

FextMessageDialog::~FextMessageDialog()
{
    // Nothing a worker makes after this reaches the window, and its work stops at its next look.
    m_reply->clear();
}

void FextMessageDialog::setUpForm()
{
    QVBoxLayout* const layout{new QVBoxLayout(this)};
    QFormLayout* const form{new QFormLayout};
    form->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
    const auto title = [this](QLabel* label) {
        label->setTextInteractionFlags(Qt::NoTextInteraction);
        return label;
    };

    QLabel* const status_title{title(PlainLabel(this))};
    status_title->setText(tr("Status:"));
    m_status_value = PlainLabel(this);
    form->addRow(status_title, m_status_value);

    m_time_title = title(PlainLabel(this));
    m_time_title->setText(tr("Block time:"));
    m_time_value = PlainLabel(this);
    form->addRow(m_time_title, m_time_value);

    QLabel* const block_title{title(PlainLabel(this))};
    block_title->setText(tr("Block:"));
    QHBoxLayout* const block{new QHBoxLayout};
    m_block_value = PlainLabel(this);
    m_block_value->setWordWrap(false);
    m_block_hash = PlainLabel(this, true);
    block->addWidget(m_block_value);
    block->addWidget(m_block_hash, 1);
    form->addRow(block_title, block);

    QLabel* const tx_title{title(PlainLabel(this))};
    tx_title->setText(tr("Transaction:"));
    QVBoxLayout* const tx{new QVBoxLayout};
    m_txid_value = PlainLabel(this, true);
    SetPlain(*m_txid_value, fext::DataText(fext::TxidText(m_id.txid)));
    m_output_value = PlainLabel(this);
    tx->addWidget(m_txid_value);
    tx->addWidget(m_output_value);
    form->addRow(tx_title, tx);

    QLabel* const payer_title{title(PlainLabel(this))};
    payer_title->setText(tr("Paid by:"));
    QVBoxLayout* const payer{new QVBoxLayout};
    QHBoxLayout* const payer_line{new QHBoxLayout};
    m_payer_value = PlainLabel(this, true);
    m_payer_inputs = PlainLabel(this);
    m_payer_inputs->setWordWrap(false);
    payer_line->addWidget(m_payer_value);
    payer_line->addWidget(m_payer_inputs);
    payer_line->addStretch(1);
    m_payer_note = PlainLabel(this);
    m_payer_note->setText(tr("The coin spent by the first input; not proof of who wrote this."));
    SetSecondary(*m_payer_note);
    payer->addLayout(payer_line);
    payer->addWidget(m_payer_note);
    form->addRow(payer_title, payer);

    QLabel* const fee_title{title(PlainLabel(this))};
    fee_title->setText(tr("Fee:"));
    m_fee_value = PlainLabel(this);
    form->addRow(fee_title, m_fee_value);

    QLabel* const size_title{title(PlainLabel(this))};
    size_title->setText(tr("Size:"));
    m_size_value = PlainLabel(this);
    form->addRow(size_title, m_size_value);

    m_burned_title = title(PlainLabel(this));
    m_burned_title->setText(tr("Burned:"));
    m_burned_value = PlainLabel(this);
    form->addRow(m_burned_title, m_burned_value);

    QLabel* const kind_title{title(PlainLabel(this))};
    kind_title->setText(tr("Kind:"));
    m_kind_value = PlainLabel(this);
    form->addRow(kind_title, m_kind_value);

    m_others_title = title(PlainLabel(this));
    m_others_title->setText(tr("Other messages:"));
    m_others_value = PlainLabel(this);
    form->addRow(m_others_title, m_others_value);

    layout->addLayout(form);
    // A fixed notice: the text below is a stranger's, shown as it is, and FEXT does nothing it says.
    QLabel* const notice{PlainLabel(this)};
    notice->setText(tr("Written by whoever paid for this transaction. Shown as plain text. FEXT never acts on what a message says."));
    SetSecondary(*notice);
    layout->addWidget(notice);
}

void FextMessageDialog::setUpContent()
{
    QVBoxLayout* const layout{static_cast<QVBoxLayout*>(this->layout())};
    m_content = new QStackedWidget(this);
    // While the message is read, and when it cannot be: a line of the program's own, never in a view of the message.
    m_content_state = PlainLabel(this);
    m_content_state->setAlignment(Qt::AlignCenter);
    m_content_state->setText(tr("Loading…"));
    m_content->addWidget(m_content_state);

    m_tabs = new QTabWidget(this);
    m_tabs->setAccessibleName(tr("The message"));
    m_tabs->tabBar()->setAccessibleName(tr("Text or hexadecimal"));
    const auto page = [this](FextTextView*& view, QLabel*& cut) {
        QWidget* const tab{new QWidget(m_tabs)};
        QVBoxLayout* const tab_layout{new QVBoxLayout(tab)};
        view = new FextTextView(tab);
        cut = PlainLabel(tab);
        cut->hide();
        tab_layout->addWidget(view, 1);
        tab_layout->addWidget(cut);
        return tab;
    };
    m_tabs->addTab(page(m_text_view, m_text_cut), tr("Text"));
    m_tabs->addTab(page(m_hex_view, m_hex_cut), tr("Hex"));
    m_text_view->setAccessibleName(tr("Message as text"));
    m_hex_view->setAccessibleName(tr("Message in hexadecimal"));
    m_hex_view->setFont(fext::FixedPitchFont());
    // A line of hex keeps its columns: it is never wrapped.
    m_hex_view->setLineWrapMode(QPlainTextEdit::NoWrap);
    fext::SafeConnect(m_tabs, &QTabWidget::currentChanged, this, GuardPlace::PAGE, [this](int index) {
        if (m_tabs->widget(index) == m_hex_view->parentWidget()) fillHex();
    });
    m_content->addWidget(m_tabs);
    layout->addWidget(m_content, 1);

    m_notes = PlainLabel(this);
    m_notes->hide();
    layout->addWidget(m_notes);
}

void FextMessageDialog::setUpButtons()
{
    QDialogButtonBox* const buttons{new QDialogButtonBox(this)};
    const auto add = [&](const QString& text, QDialogButtonBox::ButtonRole role) {
        QPushButton* const button{buttons->addButton(text, role)};
        // Enter in the window does not press a button by itself.
        button->setAutoDefault(false);
        return button;
    };
    m_transaction_button = add(tr("Transaction…"), QDialogButtonBox::ActionRole);
    m_transaction_button->setAccessibleName(tr("Show the transaction"));
    m_copy_text_button = add(tr("Copy text"), QDialogButtonBox::ActionRole);
    m_copy_text_button->setAccessibleName(tr("Copy the text"));
    m_copy_hex_button = add(tr("Copy as hex"), QDialogButtonBox::ActionRole);
    m_copy_hex_button->setAccessibleName(tr("Copy the message in hexadecimal"));
    m_copy_txid_button = add(tr("Copy transaction ID"), QDialogButtonBox::ActionRole);
    m_copy_txid_button->setAccessibleName(tr("Copy the transaction ID"));
    QPushButton* const close_button{add(tr("Close"), QDialogButtonBox::RejectRole)};
    close_button->setAccessibleName(tr("Close"));
    m_copy_text_button->setEnabled(false);
    m_copy_hex_button->setEnabled(false);
    fext::SafeConnect(m_transaction_button, &QPushButton::clicked, this, GuardPlace::PAGE, [this](bool) { Q_EMIT transactionRequested(m_id); });
    fext::SafeConnect(m_copy_text_button, &QPushButton::clicked, this, GuardPlace::PAGE, [this](bool) { copyText(); });
    fext::SafeConnect(m_copy_hex_button, &QPushButton::clicked, this, GuardPlace::PAGE, [this](bool) { copyHex(); });
    fext::SafeConnect(m_copy_txid_button, &QPushButton::clicked, this, GuardPlace::PAGE, [this](bool) { fext::CopyToClipboard(fext::TxidText(m_id.txid)); });
    fext::SafeConnect(close_button, &QPushButton::clicked, this, GuardPlace::PAGE, [this](bool) { close(); });
    static_cast<QVBoxLayout*>(layout())->addWidget(buttons);
}

void FextMessageDialog::setAmountFormatter(std::function<QString(CAmount)> formatter)
{
    m_amount_formatter = std::move(formatter);
    showBurned(m_value);
}

void FextMessageDialog::showRow(const FextRowData& row)
{
    m_where = row.height >= 0 ? FextMessageStatus::Where::CONFIRMED : FextMessageStatus::Where::UNCONFIRMED;
    if (row.height >= 0) {
        // The confirmations come with the worker's read.
        m_status_value->setText(tr("Confirmed in block %1").arg(fext::NumberText(row.height)));
        m_time_title->setText(tr("Block time:"));
        m_time_value->setText(tr("%1 (time set by the miner)").arg(GUIUtil::dateTimeStr(row.time)));
        m_block_value->setText(fext::NumberText(row.height));
    } else {
        if (row.confirming) {
            m_status_value->setText(tr("Confirming: in a block that the FEXT record has not read yet"));
        } else {
            m_status_value->setText(tr("Unconfirmed, first seen %1").arg(GUIUtil::dateTimeStr(row.time)));
        }
        m_time_title->setText(tr("First seen:"));
        m_time_value->setText(tr("%1 (by this node)").arg(GUIUtil::dateTimeStr(row.time)));
        m_block_value->setText(tr("none yet"));
    }
    // Counted from 0, as the transaction view's # column and the message ID count.
    m_output_value->setText(tr("Output %1").arg(fext::NumberText(row.vout)));
    showPayer(row.paid_by_kind, fext::DataText(row.paid_by_address), row.inputs);
    showFee(row.fee, row.vsize, row.paid_by_kind, 0);
    m_size_value->setText(tr("%1 bytes of message").arg(fext::NumberText(row.data_size)));
    m_value = row.value;
    showBurned(row.value);
    showKind(row.flags);
    m_others_title->hide();
    m_others_value->hide();
    m_tabs->setCurrentIndex((row.flags & opreturn::ROW_UTF8) ? 0 : 1);
}

void FextMessageDialog::showPayer(opreturn::PaidByKind kind, const fext::DisplayText& address, uint32_t inputs)
{
    switch (kind) {
    case opreturn::PaidByKind::SCRIPT:
        if (address.isEmpty()) {
            m_payer_value->setText(tr("a script without an address"));
        } else {
            SetPlain(*m_payer_value, address);
        }
        break;
    case opreturn::PaidByKind::PENDING:
        m_payer_value->setText(tr("looking up…"));
        break;
    case opreturn::PaidByKind::UNAVAILABLE:
        // Also when the index could not read the coin: whether the node prunes is not known here.
        m_payer_value->setText(tr("not known: this node no longer has the data of the coin (it may prune old blocks)"));
        break;
    case opreturn::PaidByKind::COINBASE:
        m_payer_value->setText(tr("new coins (coinbase): the miner's payout, which spends no coin"));
        break;
    case opreturn::PaidByKind::HOGEX:
        m_payer_value->setText(tr("MWEB peg-out: the paying side is inside MWEB, hidden by design"));
        break;
    }
    // Only an address is shown in the fixed-pitch font of ids.
    m_payer_value->setFont(kind == opreturn::PaidByKind::SCRIPT && !address.isEmpty() ? fext::FixedPitchFont() : font());
    // New coins and a peg-out spend no coin: nothing to say about one.
    m_payer_note->setVisible(kind != opreturn::PaidByKind::COINBASE && kind != opreturn::PaidByKind::HOGEX);
    m_payer_inputs->setVisible(inputs > 1);
    if (inputs == 2) {
        m_payer_inputs->setText(tr("+1 other input"));
    } else if (inputs > 2) {
        m_payer_inputs->setText(tr("+%1 other inputs").arg(fext::NumberText(inputs - 1)));
    }
}

void FextMessageDialog::showFee(CAmount fee, uint32_t vsize, opreturn::PaidByKind kind, uint32_t tx_flags)
{
    if (fee >= 0 && vsize > 0) {
        m_fee_value->setText(tr("%1 atoms · %2 atom/vB").arg(fext::NumberText(fee), QLocale().toString(double(fee) / vsize, 'f', 1)));
    } else if (kind == opreturn::PaidByKind::COINBASE) {
        m_fee_value->setText(tr("none: new coins pay no fee"));
    } else if (kind == opreturn::PaidByKind::HOGEX || (tx_flags & (opreturn::TX_HAS_MWEB | opreturn::TX_HAS_PEGIN))) {
        m_fee_value->setText(tr("not known: the transaction has an MWEB part, whose amounts are hidden by design"));
    } else if (kind == opreturn::PaidByKind::PENDING || (tx_flags & opreturn::TX_SPENT_PENDING)) {
        m_fee_value->setText(tr("not known yet: the coins it spends are still being looked up"));
    } else {
        m_fee_value->setText(tr("not known: the coins it spends are not all known on this computer"));
    }
}

void FextMessageDialog::showSize(uint32_t data_size, uint32_t script_size, uint16_t flags, size_t pushes)
{
    if ((flags & opreturn::ROW_MULTI_PUSH) && pushes > 1) {
        m_size_value->setText(tr("%1 bytes of message in %2 pushes, in a script of %3 bytes")
                                  .arg(fext::NumberText(data_size), fext::NumberText(int64_t(pushes)), fext::NumberText(script_size)));
    } else {
        m_size_value->setText(tr("%1 bytes of message in a script of %2 bytes").arg(fext::NumberText(data_size), fext::NumberText(script_size)));
    }
}

void FextMessageDialog::showKind(uint16_t flags)
{
    if (flags & opreturn::ROW_PARSE_ERROR) {
        m_kind_value->setText(tr("Cut off: a push runs past the end of the script, so the message is the raw bytes after OP_RETURN"));
    } else if (!(flags & opreturn::ROW_PUSH_ONLY)) {
        m_kind_value->setText(tr("Not push-only: the message is the raw bytes after OP_RETURN"));
    } else if (flags & opreturn::ROW_EMPTY) {
        m_kind_value->setText(tr("Empty"));
    } else if (flags & opreturn::ROW_UTF8) {
        m_kind_value->setText(tr("Text (UTF-8)"));
    } else {
        m_kind_value->setText(tr("Binary (not valid UTF-8)"));
    }
}

void FextMessageDialog::showBurned(CAmount value)
{
    // Shown only when the output destroys coins, as most OP_RETURN outputs carry none.
    m_burned_title->setVisible(value > 0);
    m_burned_value->setVisible(value > 0);
    if (value <= 0) return;
    if (m_amount_formatter) {
        m_burned_value->setText(tr("This output destroys %1").arg(m_amount_formatter(value)));
    } else {
        m_burned_value->setText(tr("This output destroys %1 atoms").arg(fext::NumberText(value)));
    }
}

void FextMessageDialog::showNotes(const fext::DisplayCounts& counts)
{
    // One part per kind of character the display rules replaced, each counted.
    QStringList parts;
    const auto count = [&](size_t n, const QString& one, const QString& many) {
        if (n == 1) parts << one;
        if (n > 1) parts << many;
    };
    count(counts.control, tr("1 control character"), tr("%1 control characters").arg(fext::NumberText(int64_t(counts.control))));
    count(counts.direction, tr("1 direction character"), tr("%1 direction characters").arg(fext::NumberText(int64_t(counts.direction))));
    count(counts.invisible, tr("1 invisible character"), tr("%1 invisible characters").arg(fext::NumberText(int64_t(counts.invisible))));
    count(counts.private_use, tr("1 private-use character"), tr("%1 private-use characters").arg(fext::NumberText(int64_t(counts.private_use))));
    count(counts.marks, tr("1 stacked mark"), tr("%1 stacked marks").arg(fext::NumberText(int64_t(counts.marks))));
    count(counts.cluster, tr("1 character of an overlong cluster"), tr("%1 characters of overlong clusters").arg(fext::NumberText(int64_t(counts.cluster))));
    if (parts.isEmpty()) {
        m_notes->hide();
        return;
    }
    m_notes->setText(tr("Shown with replacements: %1. The exact bytes are on the Hex tab.").arg(parts.join(tr(", "))));
    m_notes->show();
}

void FextMessageDialog::showStatus(const FextMessageStatus& status)
{
    switch (status.where) {
    case Where::CONFIRMED:
        if (status.confirmations == 1) {
            m_status_value->setText(tr("Confirmed in block %1 (1 confirmation)").arg(fext::NumberText(status.height)));
        } else {
            m_status_value->setText(tr("Confirmed in block %1 (%2 confirmations)").arg(fext::NumberText(status.height), fext::NumberText(status.confirmations)));
        }
        m_time_title->setText(tr("Block time:"));
        m_time_value->setText(tr("%1 (time set by the miner)").arg(GUIUtil::dateTimeStr(status.block_time)));
        m_block_value->setText(fext::NumberText(status.height));
        SetPlain(*m_block_hash, fext::DataText(fext::TxidText(status.block_hash)));
        break;
    case Where::CONFIRMING:
        m_status_value->setText(tr("Confirming in block %1, which the FEXT record has not read yet").arg(fext::NumberText(status.height)));
        m_time_title->setText(tr("First seen:"));
        m_time_value->setText(tr("%1 (by this node)").arg(GUIUtil::dateTimeStr(status.first_seen)));
        m_block_value->setText(fext::NumberText(status.height));
        SetPlain(*m_block_hash, fext::DataText(fext::TxidText(status.block_hash)));
        break;
    case Where::UNCONFIRMED:
        m_status_value->setText(tr("Unconfirmed, first seen %1").arg(GUIUtil::dateTimeStr(status.first_seen)));
        m_time_title->setText(tr("First seen:"));
        m_time_value->setText(tr("%1 (by this node)").arg(GUIUtil::dateTimeStr(status.first_seen)));
        m_block_value->setText(tr("none yet"));
        m_block_hash->clear();
        break;
    // The message went: the fields stay as they were, and the status says why.
    case Where::REORGANISED:
        m_status_value->setText(tr("This message is no longer in the main chain (reorganisation)"));
        break;
    case Where::TRIMMED:
        m_status_value->setText(tr("This message was removed from the FEXT record to keep the record under its size limit"));
        break;
    case Where::NOT_SHOWN:
        m_status_value->setText(tr("The FEXT record does not show this message at the moment"));
        break;
    case Where::LEFT_MEMPOOL:
        m_status_value->setText(tr("This message is no longer in this node's mempool"));
        break;
    case Where::MINED_NOT_READ:
        m_status_value->setText(tr("In a block that the FEXT record has not read yet"));
        break;
    case Where::READ_FAILED:
        // Not knowing is no news: the status stays, and the window asks again at the next change.
        break;
    }
    if (status.where == Where::READ_FAILED) return;
    m_where = status.where;
    if (status.Found()) {
        m_id.confirmed = status.where == Where::CONFIRMED;
        if (m_id.confirmed) m_id.key = status.key;
        // Who paid and the fee, which become known after a message is first seen.
        if (m_details && m_details->read) {
            showPayer(status.tx.paid_by_kind, fext::DataText(status.paid_by_address), status.tx.n_in);
            showFee(status.tx.fee, status.tx.vsize, status.tx.paid_by_kind, status.tx.tx_flags);
        }
    }
}

void FextMessageDialog::showDetails(const FextMessageDetails& details)
{
    showStatus(details.status);
    if (!details.read) {
        // The views stay hidden: a line of the program says why there is nothing to show.
        if (details.status.where == Where::READ_FAILED) {
            m_content_state->setText(tr("This message could not be read now. The window reads it again with the next block."));
        } else {
            m_content_state->setText(tr("This message is no longer available on this computer."));
        }
        m_content->setCurrentWidget(m_content_state);
        return;
    }
    m_output_value->setText(tr("Output %1").arg(fext::NumberText(details.vout)));
    showPayer(details.tx.paid_by_kind, details.paid_by, details.tx.n_in);
    showFee(details.tx.fee, details.tx.vsize, details.tx.paid_by_kind, details.tx.tx_flags);
    showSize(details.data_size, details.script_size, details.flags, details.pushes);
    m_value = details.value;
    showBurned(details.value);
    showKind(details.flags);
    const bool others{details.tx.n_rows > 1};
    m_others_title->setVisible(others);
    m_others_value->setVisible(others);
    if (details.tx.n_rows == 2) {
        m_others_value->setText(tr("This transaction has 1 more OP_RETURN output (not standard)"));
    } else if (details.tx.n_rows > 2) {
        m_others_value->setText(tr("This transaction has %1 more OP_RETURN outputs (not standard)").arg(fext::NumberText(details.tx.n_rows - 1)));
    }
    m_text_view->showBlocks(details.text);
    if (m_tabs->currentWidget() == m_hex_view->parentWidget()) {
        QTimer::singleShot(0, this, [this] { fext::Guard(GuardPlace::PAGE, [&] { fillHex(); }); });
    }
    m_text_cut->setVisible(details.text_cut);
    if (details.text_cut) {
        m_text_cut->setText(tr("Showing the first %1 characters of %2 bytes. Copy as hex copies the whole message.")
                                .arg(fext::NumberText(int64_t(details.text_code_points)), fext::NumberText(details.data_size)));
    }
    m_hex_cut->setVisible(details.hex_cut);
    if (details.hex_cut) {
        m_hex_cut->setText(tr("Showing the first %1 of %2 bytes. Copy as hex copies the whole message.")
                               .arg(fext::NumberText(int64_t(fext::DETAILS_HEX_BYTES)), fext::NumberText(details.data_size)));
    }
    showNotes(details.counts);
    m_content->setCurrentWidget(m_tabs);
    m_copy_text_button->setEnabled(true);
    m_copy_hex_button->setEnabled(true);
}

void FextMessageDialog::fillHex()
{
    if (m_hex_filled || !m_details || !m_details->read) return;
    m_hex_filled = true;
    m_hex_view->showBlocks(std::vector<fext::DisplayBlock>(m_details->hex.begin(), m_details->hex.begin() + std::min(m_details->hex.size(), HEX_LINES_PER_EVENT)));
    m_hex_next = std::min(m_details->hex.size(), HEX_LINES_PER_EVENT);
    if (m_hex_next < m_details->hex.size()) QTimer::singleShot(0, this, [this] { fext::Guard(GuardPlace::PAGE, [&] { appendHexLines(); }); });
}

void FextMessageDialog::appendHexLines()
{
    const size_t end{std::min(m_details->hex.size(), m_hex_next + HEX_LINES_PER_EVENT)};
    m_hex_view->appendBlocks(m_details->hex, m_hex_next, end);
    m_hex_next = end;
    if (m_hex_next < m_details->hex.size()) QTimer::singleShot(0, this, [this] { fext::Guard(GuardPlace::PAGE, [&] { appendHexLines(); }); });
}

void FextMessageDialog::requestDetails()
{
    if (m_worker->stopped()) return;
    m_reading = true;
    const std::shared_ptr<FextReply> reply{m_reply};
    const FextMessageId id{m_id};
    m_worker->submit([reply, id](interfaces::OpReturnRecord& record, const std::atomic<bool>& stop) {
        // A window that closed before its turn wants nothing.
        if (!reply->live()) return;
        // A read that throws is one that failed (READ_FAILED): the window hears of it, and asks again later.
        auto details = std::make_shared<FextMessageDetails>();
        fext::Guard(GuardPlace::LOADER, [&] { *details = fext::ReadMessageDetails(record, id, stop); });
        if (!stop.load()) reply->post(DETAILS_METHOD, DETAILS_TYPE, FextMessageDetailsPtr{std::move(details)});
    });
}

void FextMessageDialog::requestStatus()
{
    if (m_worker->stopped()) return;
    m_reading = true;
    const std::shared_ptr<FextReply> reply{m_reply};
    const FextMessageId id{m_id};
    m_worker->submit([reply, id](interfaces::OpReturnRecord& record, const std::atomic<bool>& stop) {
        if (!reply->live()) return;
        auto status = std::make_shared<FextMessageStatus>();
        fext::Guard(GuardPlace::LOADER, [&] { *status = fext::ReadMessageStatus(record, id, stop); });
        if (!stop.load()) reply->post(STATUS_METHOD, STATUS_TYPE, FextMessageStatusPtr{std::move(status)});
    });
}

void FextMessageDialog::recheck()
{
    // One read at a time: a change while one is out is looked at when it returns.
    if (m_reading) {
        m_recheck_wanted = true;
        return;
    }
    // A message not read yet (its read failed) is read whole; one read is only looked for.
    if (m_details && m_details->read) {
        requestStatus();
    } else {
        requestDetails();
    }
}

void FextMessageDialog::onDetails(FextMessageDetailsPtr details)
{
    fext::Guard(GuardPlace::PAGE, [&] {
        m_reading = false;
        // The first full read is kept; a later one (after a failure) replaces a failed one only.
        if (!m_details || !m_details->read) {
            m_details = details;
            showDetails(*details);
        } else {
            showStatus(details->status);
        }
        if (m_recheck_wanted) {
            m_recheck_wanted = false;
            recheck();
        }
    });
}

void FextMessageDialog::onStatus(FextMessageStatusPtr status)
{
    fext::Guard(GuardPlace::PAGE, [&] {
        m_reading = false;
        showStatus(*status);
        if (m_recheck_wanted) {
            m_recheck_wanted = false;
            recheck();
        }
    });
}

void FextMessageDialog::copyText()
{
    if (m_details && m_details->read) fext::CopyToClipboard(fext::JoinedText(m_details->text));
}

void FextMessageDialog::copyHex()
{
    if (m_details && m_details->read) fext::CopyToClipboard(fext::HexText(fext::MessageBytes(m_details->script)));
}
