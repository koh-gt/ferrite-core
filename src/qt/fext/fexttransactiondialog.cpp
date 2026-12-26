// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <qt/fext/fexttransactiondialog.h>

#include <qt/fext/displaytext.h>
#include <qt/fext/fextstyle.h>
#include <qt/fext/fexttexts.h>
#include <qt/fext/fexttextview.h>
#include <qt/fext/fextworker.h>
#include <qt/fext/safeconnect.h>
#include <qt/guiutil.h>

#include <QAction>
#include <QDialogButtonBox>
#include <QFormLayout>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QLabel>
#include <QLocale>
#include <QMenu>
#include <QPalette>
#include <QPushButton>
#include <QSplitter>
#include <QStringList>
#include <QTableView>
#include <QVBoxLayout>

namespace {

using fext::GuardPlace;
using Where = FextMessageStatus::Where;

const char* const TRANSACTION_METHOD{"onTransaction"};
const char* const TRANSACTION_TYPE{"FextTransactionDetailsPtr"};
const char* const STATUS_METHOD{"onStatus"};
const char* const STATUS_TYPE{"FextMessageStatusPtr"};

constexpr int WINDOW_WIDTH{860};
constexpr int WINDOW_HEIGHT{820};
//! A lock time from this value on is a time (seconds since 1970), below it a block height.
constexpr uint32_t LOCKTIME_TIME_FROM{500000000};
//! The height of a coin that an unconfirmed transaction made (the node's MEMPOOL_HEIGHT).
constexpr uint32_t UNCONFIRMED_COIN_HEIGHT{0x7FFFFFFF};
//! A transaction id in a cell: its first and last digits, as the list shortens it.
constexpr int SHORT_TXID_HEAD{16};
constexpr int SHORT_TXID_TAIL{8};
//! The most lines of a coinbase's data shown (its scriptSig has at most 100 bytes, seven lines).
constexpr int COINBASE_LINES{8};
//! The rows a table looks at to fit its columns to their texts: a transaction of 10,000 inputs is fitted as fast as
//! a short one.
constexpr int SIZE_HINT_ROWS{100};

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

void SetSecondary(QLabel& label)
{
    QPalette palette{label.palette()};
    palette.setColor(QPalette::WindowText, fext::ProgramTextColor(palette, false));
    label.setPalette(palette);
}

} // namespace

FextTransactionTableModel::FextTransactionTableModel(Side side, QObject* parent)
    : QAbstractTableModel(parent), m_side(side), m_fixed_pitch_font(fext::FixedPitchFont())
{
    m_bold_font.setBold(true);
}

void FextTransactionTableModel::setDetails(FextTransactionDetailsPtr details)
{
    beginResetModel();
    m_details = std::move(details);
    endResetModel();
}

void FextTransactionTableModel::setAmountFormatter(std::function<QString(CAmount)> formatter)
{
    m_amount_formatter = std::move(formatter);
    if (rowCount() > 0) Q_EMIT dataChanged(index(0, 0), index(rowCount() - 1, columnCount() - 1));
}

int FextTransactionTableModel::rowCount(const QModelIndex& parent) const
{
    return fext::Guard(GuardPlace::PAGE, 0, [&] {
        if (parent.isValid() || !m_details) return 0;
        return int(m_side == Side::INPUTS ? m_details->inputs.size() : m_details->outputs.size());
    });
}

int FextTransactionTableModel::columnCount(const QModelIndex& parent) const
{
    return parent.isValid() ? 0 : (m_side == Side::INPUTS ? int(IN_COLUMNS) : int(OUT_COLUMNS));
}

Qt::ItemFlags FextTransactionTableModel::flags(const QModelIndex& index) const
{
    return index.isValid() ? Qt::ItemFlags{Qt::ItemIsEnabled | Qt::ItemIsSelectable} : Qt::ItemFlags{};
}

QVariant FextTransactionTableModel::headerData(int section, Qt::Orientation orientation, int role) const
{
    return fext::Guard(GuardPlace::PAGE, QVariant{}, [&]() -> QVariant {
        if (orientation != Qt::Horizontal || (role != Qt::DisplayRole && role != Qt::AccessibleTextRole)) return {};
        if (m_side == Side::INPUTS) {
            switch (section) {
            case IN_INDEX: return tr("#");
            case IN_SPENDS: return tr("Spends");
            case IN_ADDRESS: return tr("Address");
            case IN_AMOUNT: return tr("Amount");
            case IN_COIN: return tr("Coin from");
            case IN_NOTES: return tr("Notes");
            }
            return {};
        }
        switch (section) {
        case OUT_INDEX: return tr("#");
        case OUT_KIND: return tr("Kind");
        case OUT_ADDRESS: return tr("Address or message");
        case OUT_AMOUNT: return tr("Amount");
        case OUT_NOTES: return tr("Notes");
        }
        return {};
    });
}

QString FextTransactionTableModel::amount(CAmount value) const
{
    return m_amount_formatter ? m_amount_formatter(value) : tr("%1 atoms").arg(fext::NumberText(value));
}

QString FextTransactionTableModel::text(int row, int column) const
{
    if (m_side == Side::INPUTS) {
        const FextTxInput& input{m_details->inputs[size_t(row)]};
        const bool known{input.state == opreturn::SpentState::KNOWN};
        switch (column) {
        case IN_INDEX:
            return fext::NumberText(row);
        case IN_SPENDS: {
            if (input.state == opreturn::SpentState::NONE) return tr("new coins (coinbase)");
            const QString txid{fext::TxidText(input.prevout.hash)};
            return txid.left(SHORT_TXID_HEAD) + QChar(0x2026) + txid.right(SHORT_TXID_TAIL) + QLatin1Char(':') + QString::number(input.prevout.n);
        }
        case IN_ADDRESS:
            switch (input.state) {
            case opreturn::SpentState::KNOWN:
                if (!input.address.isEmpty()) return input.address;
                return input.script.size() == input.script_size ? tr("script") : tr("script of %1 bytes").arg(fext::NumberText(input.script_size));
            case opreturn::SpentState::PENDING:
                return tr("looking up…");
            case opreturn::SpentState::UNAVAILABLE:
                return tr("not known: this node does not have the coin's data (it may prune old blocks)");
            case opreturn::SpentState::NONE:
                return {};
            }
            return {};
        case IN_AMOUNT:
            if (known) return amount(input.value);
            return input.state == opreturn::SpentState::NONE ? QString{} : tr("not known");
        case IN_COIN:
            if (!known) return {};
            if (input.coin_height == UNCONFIRMED_COIN_HEIGHT) return tr("an unconfirmed transaction");
            if (input.pegout_coin) return tr("MWEB peg-out, block %1").arg(fext::NumberText(input.coin_height));
            if (input.coinbase_coin) return tr("coinbase, block %1").arg(fext::NumberText(input.coin_height));
            return tr("block %1").arg(fext::NumberText(input.coin_height));
        case IN_NOTES:
            // A HogEx's input 0 spends the coins inside MWEB: no one paid for the transaction with it.
            if (row == 0 && input.state != opreturn::SpentState::NONE && !(m_details->tx_flags & opreturn::TX_HOGEX)) return tr("paid by");
            if (!input.same_as_first) return {};
            return input.address.isEmpty() ? tr("same script as input 0") : tr("same address as input 0");
        }
        return {};
    }
    const FextTxOutput& output{m_details->outputs[size_t(row)]};
    switch (column) {
    case OUT_INDEX:
        return fext::NumberText(row);
    case OUT_KIND:
        switch (output.kind) {
        case FextTxOutput::Kind::THIS_MESSAGE: return tr("this message");
        case FextTxOutput::Kind::MESSAGE: return tr("message");
        case FextTxOutput::Kind::PAYMENT: return tr("payment or change");
        case FextTxOutput::Kind::WITNESS_COMMITMENT: return tr("witness commitment");
        case FextTxOutput::Kind::PEGIN: return tr("MWEB peg-in");
        case FextTxOutput::Kind::UNSPENDABLE: return tr("unspendable script");
        case FextTxOutput::Kind::MWEB_COINS: return tr("coins held in MWEB");
        }
        return {};
    case OUT_ADDRESS:
        switch (output.kind) {
        case FextTxOutput::Kind::THIS_MESSAGE:
        case FextTxOutput::Kind::MESSAGE:
            // The message's first characters, as the display rules made them.
            return output.text.text();
        case FextTxOutput::Kind::PAYMENT:
            return output.address.isEmpty() ? tr("script") : output.address;
        case FextTxOutput::Kind::WITNESS_COMMITMENT:
        case FextTxOutput::Kind::PEGIN:
        case FextTxOutput::Kind::UNSPENDABLE:
        case FextTxOutput::Kind::MWEB_COINS:
            return tr("script");
        }
        return {};
    case OUT_AMOUNT:
        return amount(output.value);
    case OUT_NOTES: {
        QStringList notes;
        if (output.back_to_first) notes << (output.address.isEmpty() ? tr("back to the script of input 0") : tr("back to the address of input 0"));
        if (output.another_opreturn) notes << tr("another OP_RETURN output (not standard)");
        if ((output.kind == FextTxOutput::Kind::THIS_MESSAGE || output.kind == FextTxOutput::Kind::MESSAGE) && output.value > 0) notes << tr("burns coins");
        return notes.join(tr("; "));
    }
    }
    return {};
}

QVariant FextTransactionTableModel::data(const QModelIndex& index, int role) const
{
    return fext::Guard(GuardPlace::PAGE, QVariant{}, [&]() -> QVariant {
        if (!index.isValid() || index.row() >= rowCount()) return {};
        const int column{index.column()};
        const bool amount_column{(m_side == Side::INPUTS && column == IN_AMOUNT) || (m_side == Side::OUTPUTS && column == OUT_AMOUNT)};
        switch (role) {
        case Qt::DisplayRole:
        case Qt::AccessibleTextRole:
            return text(index.row(), column);
        case Qt::TextAlignmentRole:
            return int((amount_column ? Qt::AlignRight : Qt::AlignLeft) | Qt::AlignVCenter);
        case Qt::FontRole: {
            const bool ids{(m_side == Side::INPUTS && (column == IN_SPENDS || column == IN_ADDRESS)) ||
                           (m_side == Side::OUTPUTS && column == OUT_ADDRESS && m_details->outputs[size_t(index.row())].kind == FextTxOutput::Kind::PAYMENT)};
            if (ids) return m_fixed_pitch_font;
            // The message the view was opened for stands out.
            if (m_side == Side::OUTPUTS && column == OUT_KIND && m_details->outputs[size_t(index.row())].kind == FextTxOutput::Kind::THIS_MESSAGE) return m_bold_font;
            return {};
        }
        }
        return {};
    });
}

QString FextTransactionTableModel::addressAt(int row) const
{
    if (row < 0 || row >= rowCount()) return {};
    return m_side == Side::INPUTS ? m_details->inputs[size_t(row)].address : m_details->outputs[size_t(row)].address;
}

QString FextTransactionTableModel::amountAt(int row) const
{
    if (row < 0 || row >= rowCount()) return {};
    if (m_side == Side::OUTPUTS) return amount(m_details->outputs[size_t(row)].value);
    const FextTxInput& input{m_details->inputs[size_t(row)]};
    return input.state == opreturn::SpentState::KNOWN ? amount(input.value) : QString{};
}

QString FextTransactionTableModel::scriptHexAt(int row) const
{
    if (row < 0 || row >= rowCount()) return {};
    // Only a script read whole: the first bytes of a longer one would pass for all of it.
    if (m_side == Side::INPUTS) {
        const FextTxInput& input{m_details->inputs[size_t(row)]};
        if (input.state != opreturn::SpentState::KNOWN || input.script.size() != input.script_size) return {};
        return fext::HexText(input.script);
    }
    const FextTxOutput& output{m_details->outputs[size_t(row)]};
    return output.script.size() == output.script_size ? fext::HexText(output.script) : QString{};
}

QString FextTransactionTableModel::previousOutputAt(int row) const
{
    if (m_side != Side::INPUTS || row < 0 || row >= rowCount()) return {};
    const FextTxInput& input{m_details->inputs[size_t(row)]};
    if (input.state == opreturn::SpentState::NONE) return {};
    return fext::TxidText(input.prevout.hash) + QLatin1Char(':') + QString::number(input.prevout.n);
}

FextTransactionDialog::FextTransactionDialog(std::shared_ptr<FextWorker> worker, const FextMessageId& id, QWidget* parent)
    : QDialog(parent), m_worker(std::move(worker)), m_reply(std::make_shared<FextReply>(this)), m_id(id)
{
    fext::RegisterDetailsMetaTypes();
    setAttribute(Qt::WA_DeleteOnClose);
    setWindowTitle(tr("Transaction"));
    setAccessibleName(tr("Transaction"));
    setSizeGripEnabled(true);
    resize(WINDOW_WIDTH, WINDOW_HEIGHT);
    setUpForm();
    setUpTables();
    // Tab reaches the ids after the tables, so that the window opens with the focus on its inputs, not on the first id.
    setTabOrder(m_outputs_view, m_txid_value);
    setTabOrder(m_txid_value, m_block_hash);
    requestTransaction();
}

FextTransactionDialog::~FextTransactionDialog()
{
    m_reply->clear();
}

void FextTransactionDialog::setUpForm()
{
    QVBoxLayout* const layout{new QVBoxLayout(this)};
    QFormLayout* const form{new QFormLayout};
    form->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
    QLabel* const txid_title{PlainLabel(this)};
    txid_title->setText(tr("Transaction ID:"));
    m_txid_value = PlainLabel(this, true);
    SetPlain(*m_txid_value, fext::DataText(fext::TxidText(m_id.txid)));
    form->addRow(txid_title, m_txid_value);

    QLabel* const status_title{PlainLabel(this)};
    status_title->setText(tr("Status:"));
    m_status_value = PlainLabel(this);
    m_status_value->setText(tr("Loading…"));
    form->addRow(status_title, m_status_value);

    QLabel* const block_title{PlainLabel(this)};
    block_title->setText(tr("Block:"));
    QHBoxLayout* const block{new QHBoxLayout};
    m_block_value = PlainLabel(this);
    m_block_value->setWordWrap(false);
    m_block_hash = PlainLabel(this, true);
    block->addWidget(m_block_value);
    block->addWidget(m_block_hash, 1);
    form->addRow(block_title, block);

    m_time_title = PlainLabel(this);
    m_time_title->setText(tr("Block time:"));
    m_time_value = PlainLabel(this);
    form->addRow(m_time_title, m_time_value);

    QLabel* const kind_title{PlainLabel(this)};
    kind_title->setText(tr("Kind:"));
    m_kind_value = PlainLabel(this);
    form->addRow(kind_title, m_kind_value);

    QLabel* const size_title{PlainLabel(this)};
    size_title->setText(tr("Size:"));
    m_size_value = PlainLabel(this);
    form->addRow(size_title, m_size_value);

    QLabel* const version_title{PlainLabel(this)};
    version_title->setText(tr("Version:"));
    m_version_value = PlainLabel(this);
    form->addRow(version_title, m_version_value);

    QLabel* const amounts_title{PlainLabel(this)};
    amounts_title->setText(tr("In and out:"));
    m_amounts_value = PlainLabel(this);
    form->addRow(amounts_title, m_amounts_value);

    QLabel* const fee_title{PlainLabel(this)};
    fee_title->setText(tr("Fee:"));
    m_fee_value = PlainLabel(this);
    form->addRow(fee_title, m_fee_value);

    m_mweb_title = PlainLabel(this);
    m_mweb_title->setText(tr("MWEB:"));
    m_mweb_value = PlainLabel(this);
    form->addRow(m_mweb_title, m_mweb_value);

    m_messages_title = PlainLabel(this);
    m_messages_title->setText(tr("Messages:"));
    m_messages_value = PlainLabel(this);
    form->addRow(m_messages_title, m_messages_value);
    // Shown only for a transaction they concern.
    for (QLabel* const label : {m_mweb_title, m_mweb_value, m_messages_title, m_messages_value}) label->hide();
    layout->addLayout(form);
}

void FextTransactionDialog::setUpTables()
{
    QVBoxLayout* const layout{static_cast<QVBoxLayout*>(this->layout())};
    m_state = PlainLabel(this);
    m_state->setText(tr("Loading…"));
    layout->addWidget(m_state);

    const auto table = [this](FextTransactionTableModel::Side side, FextTransactionTableModel*& model) {
        model = new FextTransactionTableModel(side, this);
        QTableView* const view{new QTableView(this)};
        view->setModel(model);
        view->horizontalHeader()->setAccessibleName(tr("Columns of the table"));
        view->verticalHeader()->hide();
        view->setSelectionBehavior(QAbstractItemView::SelectRows);
        view->setSelectionMode(QAbstractItemView::SingleSelection);
        view->setEditTriggers(QAbstractItemView::NoEditTriggers);
        view->setDragEnabled(false);
        view->setAcceptDrops(false);
        view->setDragDropMode(QAbstractItemView::NoDragDrop);
        view->setWordWrap(false);
        view->setTabKeyNavigation(false);
        view->horizontalHeader()->setStretchLastSection(true);
        view->horizontalHeader()->setResizeContentsPrecision(SIZE_HINT_ROWS);
        view->setContextMenuPolicy(Qt::CustomContextMenu);
        fext::SafeConnect(view, &QWidget::customContextMenuRequested, this, GuardPlace::PAGE,
                          [this, view, model](const QPoint& position) { showTableMenu(view, model, position); });
        return view;
    };
    QSplitter* const splitter{new QSplitter(Qt::Vertical, this)};
    QWidget* const inputs{new QWidget(splitter)};
    QVBoxLayout* const inputs_layout{new QVBoxLayout(inputs)};
    inputs_layout->setContentsMargins(0, 0, 0, 0);
    QLabel* const inputs_title{PlainLabel(inputs)};
    inputs_title->setText(tr("Inputs, with the coins they spend"));
    m_inputs_view = table(FextTransactionTableModel::Side::INPUTS, m_inputs);
    m_inputs_view->setAccessibleName(tr("Inputs"));
    m_inputs_more = PlainLabel(inputs);
    m_inputs_more->hide();
    m_coinbase_title = PlainLabel(inputs);
    m_coinbase_title->setText(tr("Data of the coinbase, chosen by its miner, as bytes:"));
    m_coinbase_view = new FextTextView(inputs);
    m_coinbase_view->setAccessibleName(tr("Data of the coinbase"));
    m_coinbase_view->setFont(fext::FixedPitchFont());
    m_coinbase_view->setLineWrapMode(QPlainTextEdit::NoWrap);
    m_coinbase_view->setMaximumHeight(COINBASE_LINES * m_coinbase_view->fontMetrics().lineSpacing());
    m_coinbase_title->hide();
    m_coinbase_view->hide();
    inputs_layout->addWidget(inputs_title);
    inputs_layout->addWidget(m_inputs_view, 1);
    inputs_layout->addWidget(m_inputs_more);
    inputs_layout->addWidget(m_coinbase_title);
    inputs_layout->addWidget(m_coinbase_view);

    QWidget* const outputs{new QWidget(splitter)};
    QVBoxLayout* const outputs_layout{new QVBoxLayout(outputs)};
    outputs_layout->setContentsMargins(0, 0, 0, 0);
    QLabel* const outputs_title{PlainLabel(outputs)};
    outputs_title->setText(tr("Outputs"));
    m_outputs_view = table(FextTransactionTableModel::Side::OUTPUTS, m_outputs);
    m_outputs_view->setAccessibleName(tr("Outputs"));
    m_outputs_more = PlainLabel(outputs);
    m_outputs_more->hide();
    outputs_layout->addWidget(outputs_title);
    outputs_layout->addWidget(m_outputs_view, 1);
    outputs_layout->addWidget(m_outputs_more);
    // Enter or a double click on another message of the transaction opens its details, as on the list's rows.
    fext::SafeConnect(m_outputs_view, &QAbstractItemView::activated, this, GuardPlace::PAGE, [this](const QModelIndex& index) {
        if (!m_details || index.row() < 0 || size_t(index.row()) >= m_details->outputs.size()) return;
        if (m_details->outputs[size_t(index.row())].kind != FextTxOutput::Kind::MESSAGE) return;
        FextMessageId id;
        id.txid = m_details->txid;
        id.vout = uint32_t(index.row());
        Q_EMIT detailsRequested(id);
    });
    layout->addWidget(splitter, 1);

    // What "Paid by" does and does not tell, and why some facts are not known.
    QLabel* const note{PlainLabel(this)};
    note->setText(tr("Input 0 spends the coin that paid for this transaction: FEXT calls it \"Paid by\". That does not tell who wrote "
                     "the message: whoever controls that coin, or anyone who built the transaction with its owner, may have, and the "
                     "inputs need not belong to one person. FEXT does not know which computer sent the transaction. The MWEB part of a "
                     "transaction is hidden by design, and a node that prunes old blocks may no longer have the data of a coin."));
    SetSecondary(*note);
    layout->addWidget(note);

    QDialogButtonBox* const buttons{new QDialogButtonBox(this)};
    QPushButton* const copy{buttons->addButton(tr("Copy transaction ID"), QDialogButtonBox::ActionRole)};
    copy->setAccessibleName(tr("Copy the transaction ID"));
    copy->setAutoDefault(false);
    QPushButton* const close_button{buttons->addButton(tr("Close"), QDialogButtonBox::RejectRole)};
    close_button->setAccessibleName(tr("Close"));
    fext::SafeConnect(copy, &QPushButton::clicked, this, GuardPlace::PAGE, [this](bool) { fext::CopyToClipboard(fext::TxidText(m_id.txid)); });
    fext::SafeConnect(close_button, &QPushButton::clicked, this, GuardPlace::PAGE, [this](bool) { close(); });
    layout->addWidget(buttons);
}

void FextTransactionDialog::setAmountFormatter(std::function<QString(CAmount)> formatter)
{
    m_amount_formatter = formatter;
    m_inputs->setAmountFormatter(formatter);
    m_outputs->setAmountFormatter(std::move(formatter));
    if (m_details && m_details->read) showAmounts(*m_details);
}

bool FextTransactionDialog::followsMempool() const
{
    return m_status.where != Where::CONFIRMED;
}

void FextTransactionDialog::showStatus(const FextMessageStatus& status)
{
    switch (status.where) {
    case Where::CONFIRMED:
        if (status.confirmations == 1) {
            m_status_value->setText(tr("Confirmed in block %1 (1 confirmation), position %2 of %3 in the block")
                                        .arg(fext::NumberText(status.height), fext::NumberText(int64_t(status.txpos) + 1), fext::NumberText(status.block_txs)));
        } else {
            m_status_value->setText(tr("Confirmed in block %1 (%2 confirmations), position %3 of %4 in the block")
                                        .arg(fext::NumberText(status.height), fext::NumberText(status.confirmations), fext::NumberText(int64_t(status.txpos) + 1),
                                             fext::NumberText(status.block_txs)));
        }
        m_block_value->setText(fext::NumberText(status.height));
        SetPlain(*m_block_hash, fext::DataText(fext::TxidText(status.block_hash)));
        m_time_title->setText(tr("Block time:"));
        m_time_value->setText(tr("%1 (time set by the miner)").arg(GUIUtil::dateTimeStr(status.block_time)));
        break;
    case Where::CONFIRMING:
        m_status_value->setText(tr("Confirming in block %1, which the FEXT record has not read yet").arg(fext::NumberText(status.height)));
        m_block_value->setText(fext::NumberText(status.height));
        SetPlain(*m_block_hash, fext::DataText(fext::TxidText(status.block_hash)));
        m_time_title->setText(tr("First seen:"));
        m_time_value->setText(tr("%1 (by this node)").arg(GUIUtil::dateTimeStr(status.first_seen)));
        break;
    case Where::UNCONFIRMED:
        m_status_value->setText(tr("Unconfirmed, first seen %1").arg(GUIUtil::dateTimeStr(status.first_seen)));
        m_block_value->setText(tr("none yet"));
        m_block_hash->clear();
        m_time_title->setText(tr("First seen:"));
        m_time_value->setText(tr("%1 (by this node)").arg(GUIUtil::dateTimeStr(status.first_seen)));
        break;
    // The transaction went: the rest stays as it was read, and the status says why.
    case Where::REORGANISED:
        m_status_value->setText(tr("This transaction is no longer in the main chain (reorganisation)"));
        break;
    case Where::TRIMMED:
        m_status_value->setText(tr("This transaction was removed from the FEXT record to keep the record under its size limit"));
        break;
    case Where::NOT_SHOWN:
        m_status_value->setText(tr("The FEXT record does not show this transaction at the moment"));
        break;
    case Where::LEFT_MEMPOOL:
        m_status_value->setText(tr("This transaction is no longer in this node's mempool"));
        break;
    case Where::MINED_NOT_READ:
        m_status_value->setText(tr("In a block that the FEXT record has not read yet"));
        break;
    case Where::READ_FAILED:
        break;
    }
    if (status.where == Where::READ_FAILED) return;
    m_status = status;
    if (status.Found()) {
        m_id.confirmed = status.where == Where::CONFIRMED;
        if (m_id.confirmed) m_id.key = status.key;
    }
}

void FextTransactionDialog::showKindAndSizes(const FextTransactionDetails& details)
{
    if (details.tx_flags & opreturn::TX_COINBASE) {
        m_kind_value->setText(tr("Coinbase: new coins for the miner"));
    } else if (details.tx_flags & opreturn::TX_HOGEX) {
        m_kind_value->setText(tr("HogEx: the MWEB peg-outs of this block"));
    } else {
        m_kind_value->setText(tr("Ordinary transaction"));
    }
    m_size_value->setText(tr("%1 bytes · %2 vbytes · weight %3").arg(fext::NumberText(details.size), fext::NumberText(details.vsize), fext::NumberText(details.weight)));
    if (details.locktime == 0) {
        m_version_value->setText(tr("version %1 · lock time 0 (none)").arg(fext::NumberText(details.version)));
    } else if (details.locktime < LOCKTIME_TIME_FROM) {
        m_version_value->setText(tr("version %1 · lock time %2 (a block height)").arg(fext::NumberText(details.version), fext::NumberText(details.locktime)));
    } else {
        m_version_value->setText(tr("version %1 · lock time %2 (a time)").arg(fext::NumberText(details.version), GUIUtil::dateTimeStr(details.locktime)));
    }
    const bool mweb{(details.tx_flags & opreturn::TX_HAS_MWEB) != 0};
    m_mweb_title->setVisible(mweb);
    m_mweb_value->setVisible(mweb);
    if (mweb) {
        // Each count with its own singular, as the other counts of the tab.
        const QString pegins{details.n_pegin == 1 ? tr("1 peg-in") : tr("%1 peg-ins").arg(fext::NumberText(details.n_pegin))};
        const QString pegouts{details.n_pegout == 1 ? tr("1 peg-out") : tr("%1 peg-outs").arg(fext::NumberText(details.n_pegout))};
        const QString kernels{details.n_kernel == 1 ? tr("1 kernel") : tr("%1 kernels").arg(fext::NumberText(details.n_kernel))};
        m_mweb_value->setText(tr("This transaction also has an MWEB part: %1, %2, %3. MWEB amounts and addresses are hidden by design.").arg(pegins, pegouts, kernels));
    }
    const bool several{details.opreturn_outputs > 1};
    m_messages_title->setVisible(several);
    m_messages_value->setVisible(several);
    if (several) {
        m_messages_value->setText(tr("%1 OP_RETURN outputs. Standard transactions carry at most one; this one does not keep to the standard rules.")
                                      .arg(fext::NumberText(int64_t(details.opreturn_outputs))));
    }
}

void FextTransactionDialog::showAmounts(const FextTransactionDetails& details)
{
    const auto amount = [this](CAmount value) { return m_amount_formatter ? m_amount_formatter(value) : tr("%1 atoms").arg(fext::NumberText(value)); };
    const QString inputs{details.inputs_total == 1 ? tr("1 input") : tr("%1 inputs").arg(fext::NumberText(int64_t(details.inputs_total)))};
    const QString outputs{details.outputs_total == 1 ? tr("1 output") : tr("%1 outputs").arg(fext::NumberText(int64_t(details.outputs_total)))};
    // The inputs' total only when the coin of every input is known.
    if (details.in_total >= 0) {
        m_amounts_value->setText(tr("%1, %2 · %3, %4").arg(inputs, amount(details.in_total), outputs, amount(details.out_total)));
    } else {
        m_amounts_value->setText(tr("%1 · %2, %3").arg(inputs, outputs, amount(details.out_total)));
    }
    bool pending{false};
    for (const FextTxInput& input : details.inputs) pending = pending || input.state == opreturn::SpentState::PENDING;
    if (details.fee >= 0 && details.vsize > 0) {
        m_fee_value->setText(tr("%1 atoms · %2 atom/vB").arg(fext::NumberText(details.fee), QLocale().toString(double(details.fee) / details.vsize, 'f', 1)));
    } else if (details.tx_flags & opreturn::TX_COINBASE) {
        m_fee_value->setText(tr("none: new coins pay no fee"));
    } else if (details.tx_flags & (opreturn::TX_HOGEX | opreturn::TX_HAS_MWEB | opreturn::TX_HAS_PEGIN)) {
        m_fee_value->setText(tr("not known: the transaction has an MWEB part, whose amounts are hidden by design"));
    } else if (pending) {
        m_fee_value->setText(tr("not known yet: the coins it spends are still being looked up"));
    } else {
        m_fee_value->setText(tr("not known: the coins it spends are not all known on this computer"));
    }
}

void FextTransactionDialog::showDetails(const FextTransactionDetails& details)
{
    showStatus(details.status);
    if (!details.read) {
        if (details.status.where == Where::READ_FAILED) {
            m_state->setText(tr("This transaction could not be read now. The window reads it again with the next block."));
        } else {
            m_state->setText(tr("This transaction is no longer available on this computer."));
        }
        m_state->show();
        return;
    }
    m_state->hide();
    showKindAndSizes(details);
    showAmounts(details);
    m_inputs->setDetails(m_details);
    m_outputs->setDetails(m_details);
    m_inputs_view->resizeColumnsToContents();
    m_outputs_view->resizeColumnsToContents();
    // The tables list at most TX_TABLE_ROWS rows each; a line says how many more there are.
    const size_t more_inputs{details.inputs_total - details.inputs.size()};
    m_inputs_more->setVisible(more_inputs > 0);
    if (more_inputs == 1) {
        m_inputs_more->setText(tr("and 1 more input, not shown"));
    } else if (more_inputs > 1) {
        m_inputs_more->setText(tr("and %1 more inputs, not shown").arg(fext::NumberText(int64_t(more_inputs))));
    }
    const size_t more_outputs{details.outputs_total - details.outputs.size()};
    m_outputs_more->setVisible(more_outputs > 0);
    if (more_outputs == 1) {
        m_outputs_more->setText(tr("and 1 more output, not shown"));
    } else if (more_outputs > 1) {
        m_outputs_more->setText(tr("and %1 more outputs, not shown").arg(fext::NumberText(int64_t(more_outputs))));
    }
    const bool coinbase{(details.tx_flags & opreturn::TX_COINBASE) != 0};
    m_coinbase_title->setVisible(coinbase);
    m_coinbase_view->setVisible(coinbase);
    // Miners put tags there: shown as bytes and printable ASCII, never decoded as text.
    if (coinbase) m_coinbase_view->showBlocks(fext::MakeHexLines(details.coinbase_script_sig, details.coinbase_script_sig.size()));
}

void FextTransactionDialog::requestTransaction()
{
    if (m_worker->stopped()) return;
    m_reading = true;
    const std::shared_ptr<FextReply> reply{m_reply};
    const FextMessageId id{m_id};
    m_worker->submit([reply, id](interfaces::OpReturnRecord& record, const std::atomic<bool>& stop) {
        if (!reply->live()) return;
        // A read that throws is one that failed (READ_FAILED): the view hears of it, and asks again later.
        auto details = std::make_shared<FextTransactionDetails>();
        fext::Guard(GuardPlace::LOADER, [&] { *details = fext::ReadTransactionDetails(record, id, stop); });
        if (!stop.load()) reply->post(TRANSACTION_METHOD, TRANSACTION_TYPE, FextTransactionDetailsPtr{std::move(details)});
    });
}

void FextTransactionDialog::requestStatus()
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

void FextTransactionDialog::recheck()
{
    if (m_reading) {
        m_recheck_wanted = true;
        return;
    }
    // While coins it spends are still looked up, the whole transaction is read again, so that they show once known;
    // after that only where it is.
    bool pending{false};
    if (m_details) {
        for (const FextTxInput& input : m_details->inputs) pending = pending || input.state == opreturn::SpentState::PENDING;
    }
    if (m_details && m_details->read && !pending) {
        requestStatus();
    } else {
        requestTransaction();
    }
}

void FextTransactionDialog::onTransaction(FextTransactionDetailsPtr details)
{
    fext::Guard(GuardPlace::PAGE, [&] {
        m_reading = false;
        // A transaction read whole replaces what the view shows (its coins may have become known meanwhile); a
        // failed read changes only the status.
        if (details->read || !m_details || !m_details->read) {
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

void FextTransactionDialog::onStatus(FextMessageStatusPtr status)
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

void FextTransactionDialog::showTableMenu(QTableView* view, FextTransactionTableModel* model, const QPoint& position)
{
    QModelIndex index{view->indexAt(position)};
    if (!index.isValid()) index = view->currentIndex();
    if (!index.isValid()) return;
    const int row{index.row()};
    // The window deletes itself when it is closed, and it can be closed while its menu is open: the desktop may ask
    // any window to close at any time. So the menu is not a local object shown with exec(). exec() would wait here
    // in an event loop of its own, and the window deleted in that loop would delete the menu, its child, as if it
    // were made with new, while this function still uses both. popup() returns at once instead: the menu deletes
    // itself when it closes, or goes with the window, and each entry keeps the text that it copies.
    QMenu* const menu{new QMenu(this)};
    menu->setAttribute(Qt::WA_DeleteOnClose);
    const auto add = [menu](const QString& label, const QString& text) {
        QAction* const action{menu->addAction(label)};
        // An entry for something the row does not have is off.
        action->setEnabled(!text.isEmpty());
        fext::SafeConnect(action, &QAction::triggered, menu, GuardPlace::PAGE, [text](bool) { fext::CopyToClipboard(text); });
    };
    add(tr("Copy address"), model->addressAt(row));
    add(tr("Copy amount"), model->amountAt(row));
    add(tr("Copy script as hex"), model->scriptHexAt(row));
    if (model == m_inputs) add(tr("Copy previous output"), model->previousOutputAt(row));
    menu->popup(view->viewport()->mapToGlobal(view->visualRect(index).center()));
}
