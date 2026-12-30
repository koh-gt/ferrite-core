// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <qt/fext/fextcoindialog.h>

#include <qt/fext/displaytext.h>
#include <qt/fext/fextstyle.h>
#include <qt/fext/fexttexts.h>
#include <qt/fext/safeconnect.h>
#include <qt/guiutil.h>

#include <algorithm>
#include <numeric>
#include <set>
#include <utility>

#include <QApplication>
#include <QBrush>
#include <QCheckBox>
#include <QEvent>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QKeyEvent>
#include <QLabel>
#include <QPalette>
#include <QPushButton>
#include <QRadioButton>
#include <QScrollBar>
#include <QTableView>
#include <QVBoxLayout>

namespace {

using fext::GuardPlace;

constexpr int DIALOG_WIDTH{760};
constexpr int DIALOG_HEIGHT{520};
//! The widest a label's column gets, in letters; the rest of a longer label is cut.
constexpr int LABEL_LETTERS{24};

QLabel* PlainLabel(QWidget* parent)
{
    QLabel* const label{new QLabel(parent)};
    label->setTextFormat(Qt::PlainText);
    label->setTextInteractionFlags(Qt::NoTextInteraction);
    label->setWordWrap(true);
    return label;
}

} // namespace

FextCoinModel::FextCoinModel(std::vector<fext::PayingCoin> coins, const std::vector<COutPoint>& ticked, std::function<QString(CAmount)> amount, QObject* parent)
    : QAbstractTableModel(parent), m_amount(std::move(amount))
{
    const std::set<COutPoint> chosen(ticked.begin(), ticked.end());
    m_coins.reserve(coins.size());
    for (fext::PayingCoin& coin : coins) {
        const bool tick{!coin.locked && chosen.count(coin.outpoint) > 0};
        m_coins.push_back({std::move(coin), tick});
    }
    m_order.resize(m_coins.size());
    std::iota(m_order.begin(), m_order.end(), size_t{0});
}

int FextCoinModel::rowCount(const QModelIndex& parent) const
{
    return parent.isValid() ? 0 : int(m_order.size());
}

int FextCoinModel::columnCount(const QModelIndex& parent) const
{
    return parent.isValid() ? 0 : int(COLUMN_COUNT);
}

QVariant FextCoinModel::headerData(int section, Qt::Orientation orientation, int role) const
{
    if (orientation != Qt::Horizontal || (role != Qt::DisplayRole && role != Qt::AccessibleTextRole)) return {};
    switch (section) {
    case TICK_COLUMN:
        return tr("Pays");
    case AMOUNT_COLUMN:
        return tr("Amount");
    case ADDRESS_COLUMN:
        return tr("Address");
    case LABEL_COLUMN:
        return tr("Label");
    case CONFIRMATIONS_COLUMN:
        return tr("Confirmations");
    case DATE_COLUMN:
        return tr("Date");
    }
    return {};
}

QVariant FextCoinModel::data(const QModelIndex& index, int role) const
{
    return fext::Guard(GuardPlace::PAGE, QVariant{}, [&]() -> QVariant {
        if (!index.isValid() || index.row() < 0 || index.row() >= rowCount()) return {};
        const Entry& entry{m_coins[m_order[index.row()]]};
        const fext::PayingCoin& coin{entry.coin};
        const int column{index.column()};
        if (role == Qt::CheckStateRole && column == TICK_COLUMN && !coin.locked) return entry.ticked ? Qt::Checked : Qt::Unchecked;
        // Grey, and still there for the keyboard and a screen reader, which pass over a row that is disabled.
        if (role == Qt::ForegroundRole && coin.locked) return QBrush(QApplication::palette().color(QPalette::Disabled, QPalette::Text));
        if (role == Qt::FontRole && column == ADDRESS_COLUMN) return fext::FixedPitchFont();
        if (role == Qt::TextAlignmentRole && (column == AMOUNT_COLUMN || column == CONFIRMATIONS_COLUMN)) return int(Qt::AlignRight | Qt::AlignVCenter);
        if (role != Qt::DisplayRole && role != Qt::AccessibleTextRole) return {};
        switch (column) {
        case TICK_COLUMN:
            if (coin.locked) return tr("locked");
            if (role != Qt::AccessibleTextRole) return {};
            return entry.ticked ? tr("ticked") : tr("not ticked");
        case AMOUNT_COLUMN:
            return m_amount(coin.value);
        case ADDRESS_COLUMN:
            return coin.address.isEmpty() ? tr("a script without an address") : coin.address;
        case LABEL_COLUMN:
            return coin.label.text();
        case CONFIRMATIONS_COLUMN:
            return coin.confirmations > 0 ? fext::NumberText(coin.confirmations) : tr("unconfirmed");
        case DATE_COLUMN:
            return GUIUtil::dateTimeStr(coin.time);
        }
        return {};
    });
}

bool FextCoinModel::setData(const QModelIndex& index, const QVariant& value, int role)
{
    return fext::Guard(GuardPlace::PAGE, false, [&] {
        if (!index.isValid() || index.row() >= rowCount() || index.column() != TICK_COLUMN || role != Qt::CheckStateRole) return false;
        Entry& entry{m_coins[m_order[index.row()]]};
        if (entry.coin.locked) return false;
        entry.ticked = value.toInt() == Qt::Checked;
        Q_EMIT dataChanged(index, index, {Qt::CheckStateRole, Qt::AccessibleTextRole});
        Q_EMIT tickedChanged();
        return true;
    });
}

Qt::ItemFlags FextCoinModel::flags(const QModelIndex& index) const
{
    if (!index.isValid() || index.row() >= rowCount()) return Qt::NoItemFlags;
    Qt::ItemFlags flags{Qt::ItemIsSelectable | Qt::ItemIsEnabled | Qt::ItemNeverHasChildren};
    if (index.column() == TICK_COLUMN && !coin(index.row()).locked) flags |= Qt::ItemIsUserCheckable;
    return flags;
}

void FextCoinModel::sort(int column, Qt::SortOrder order)
{
    fext::Guard(GuardPlace::PAGE, [&] {
        const auto rank = [](const Entry& entry) { return entry.ticked ? 0 : entry.coin.locked ? 2 : 1; };
        const auto before = [&](size_t a_place, size_t b_place) {
            const Entry& a{m_coins[order == Qt::AscendingOrder ? a_place : b_place]};
            const Entry& b{m_coins[order == Qt::AscendingOrder ? b_place : a_place]};
            switch (column) {
            case TICK_COLUMN:
                return rank(a) < rank(b);
            case AMOUNT_COLUMN:
                return a.coin.value < b.coin.value;
            case ADDRESS_COLUMN:
                return a.coin.address < b.coin.address;
            case LABEL_COLUMN:
                return a.coin.label.text().compare(b.coin.label.text(), Qt::CaseInsensitive) < 0;
            case CONFIRMATIONS_COLUMN:
                return a.coin.confirmations < b.coin.confirmations;
            case DATE_COLUMN:
                return a.coin.time < b.coin.time;
            }
            return false;
        };
        Q_EMIT layoutAboutToBeChanged({}, QAbstractItemModel::VerticalSortHint);
        const QModelIndexList from{persistentIndexList()};
        std::vector<size_t> places;
        for (const QModelIndex& index : from) places.push_back(m_order[index.row()]);
        std::stable_sort(m_order.begin(), m_order.end(), before);
        std::vector<int> rows(m_order.size());
        for (size_t row = 0; row < m_order.size(); ++row) rows[m_order[row]] = int(row);
        QModelIndexList to;
        for (int i = 0; i < from.size(); ++i) to.append(createIndex(rows[places[i]], from[i].column()));
        changePersistentIndexList(from, to);
        Q_EMIT layoutChanged({}, QAbstractItemModel::VerticalSortHint);
    });
}

void FextCoinModel::toggle(int row)
{
    if (row < 0 || row >= rowCount()) return;
    setData(index(row, TICK_COLUMN), isTicked(row) ? Qt::Unchecked : Qt::Checked, Qt::CheckStateRole);
}

std::vector<fext::PayingCoin> FextCoinModel::ticked() const
{
    std::vector<fext::PayingCoin> coins;
    for (const Entry& entry : m_coins) {
        if (entry.ticked) coins.push_back(entry.coin);
    }
    return coins;
}

FextCoinDialog::FextCoinDialog(const fext::CoinFacts& facts, const fext::PaymentChoices& choices, CAmount rate, int64_t message_bytes, const std::function<QString(CAmount)>& amount, QWidget* parent)
    : QDialog(parent), m_before(choices), m_rate(rate), m_message_bytes(message_bytes), m_reuse_avoided(facts.reuse_avoided), m_amount(amount),
      m_automatic(new QRadioButton(this)), m_only_ticked(new QRadioButton(this)), m_table(new QTableView(this)),
      m_model(new FextCoinModel(facts.coins, choices.coins, amount, this)), m_selected(PlainLabel(this)), m_consequence(PlainLabel(this)),
      m_change_back(new QCheckBox(this)), m_change_note(PlainLabel(this)), m_ok(new QPushButton(this))
{
    setWindowTitle(tr("The coins that pay for the next message"));
    setAccessibleName(tr("The coins that pay for the next message"));
    resize(DIALOG_WIDTH, DIALOG_HEIGHT);
    QVBoxLayout* const layout{new QVBoxLayout(this)};
    m_automatic->setText(tr("Automatic: any of this wallet's normal coins"));
    m_automatic->setAccessibleName(tr("Automatic: any of this wallet's normal coins"));
    layout->addWidget(m_automatic);
    m_only_ticked->setText(tr("Only the coins I tick"));
    m_only_ticked->setAccessibleName(tr("Only the coins I tick"));
    layout->addWidget(m_only_ticked);

    m_table->setAccessibleName(tr("The coins of this wallet; the space key ticks one"));
    m_table->setModel(m_model);
    m_table->setSelectionBehavior(QAbstractItemView::SelectRows);
    m_table->setSelectionMode(QAbstractItemView::SingleSelection);
    m_table->setEditTriggers(QAbstractItemView::NoEditTriggers);
    m_table->setTabKeyNavigation(false);
    m_table->setWordWrap(false);
    m_table->setDragEnabled(false);
    m_table->setAcceptDrops(false);
    m_table->setDragDropMode(QAbstractItemView::NoDragDrop);
    m_table->verticalHeader()->hide();
    m_table->verticalHeader()->setSectionResizeMode(QHeaderView::Fixed);
    QHeaderView* const header{m_table->horizontalHeader()};
    header->setAccessibleName(tr("Columns of the list; a click sorts it"));
    header->setStretchLastSection(false);
    for (int column = 0; column < m_model->columnCount(); ++column) header->setSectionResizeMode(column, QHeaderView::ResizeToContents);
    header->setSectionResizeMode(FextCoinModel::LABEL_COLUMN, QHeaderView::Interactive);
    header->resizeSection(FextCoinModel::LABEL_COLUMN, LABEL_LETTERS * fontMetrics().averageCharWidth());
    header->setSortIndicator(FextCoinModel::AMOUNT_COLUMN, Qt::DescendingOrder);
    m_table->setSortingEnabled(true);
    m_table->installEventFilter(this);
    layout->addWidget(m_table, 1);

    m_selected->setObjectName(QStringLiteral("selectedLabel"));
    layout->addWidget(m_selected);
    m_consequence->setObjectName(QStringLiteral("consequenceLabel"));
    layout->addWidget(m_consequence);
    if (facts.mweb_coins > 0) {
        QLabel* const mweb{PlainLabel(this)};
        mweb->setObjectName(QStringLiteral("mwebLabel"));
        mweb->setText(tr("MWEB coins do not pay for a message, so they are not in the list: %1, worth %2.")
                          .arg(facts.mweb_coins == 1 ? tr("1 coin") : tr("%1 coins").arg(fext::NumberText(facts.mweb_coins)), m_amount(facts.mweb_amount)));
        layout->addWidget(mweb);
    }
    m_change_back->setText(tr("Send the change back to the address of the ticked coin (with exactly one coin ticked)"));
    m_change_back->setAccessibleName(tr("Send the change back to the address of the ticked coin, with exactly one coin ticked"));
    m_change_back->setChecked(choices.change_to_payer);
    layout->addWidget(m_change_back);
    m_change_note->setObjectName(QStringLiteral("changeNoteLabel"));
    if (m_reuse_avoided) {
        m_change_note->setText(tr("This wallet does not use an address twice (its avoid_reuse setting), so the change always goes to a new one."));
    } else {
        m_change_note->setText(tr("With the change on this address, later messages paid from it show the same \"Paid by\" address. Anyone can then tell that they come "
                                  "from one wallet, and link them to the other payments of that address."));
    }
    layout->addWidget(m_change_note);

    QHBoxLayout* const buttons{new QHBoxLayout};
    buttons->addStretch(1);
    m_ok->setText(tr("OK"));
    m_ok->setAccessibleName(tr("OK"));
    m_ok->setDefault(true);
    buttons->addWidget(m_ok);
    QPushButton* const cancel{new QPushButton(this)};
    cancel->setText(tr("Cancel"));
    cancel->setAccessibleName(tr("Cancel"));
    cancel->setAutoDefault(false);
    buttons->addWidget(cancel);
    layout->addLayout(buttons);

    (choices.coins.empty() ? m_automatic : m_only_ticked)->setChecked(true);
    fext::SafeConnect(m_only_ticked, &QRadioButton::toggled, this, GuardPlace::PAGE, [this](bool only_ticked) {
        updateChoice();
        if (only_ticked) m_table->setFocus();
    });
    fext::SafeConnect(m_model, &FextCoinModel::tickedChanged, this, GuardPlace::PAGE, [this] { updateChoice(); });
    fext::SafeConnect(m_ok, &QPushButton::clicked, this, GuardPlace::PAGE, [this](bool) { accept(); });
    fext::SafeConnect(cancel, &QPushButton::clicked, this, GuardPlace::PAGE, [this](bool) { reject(); });
    if (m_model->rowCount() > 0) m_table->setCurrentIndex(m_model->index(0, FextCoinModel::AMOUNT_COLUMN));
    updateChoice();
    (choices.coins.empty() ? static_cast<QWidget*>(m_automatic) : m_table)->setFocus();
}

fext::PaymentChoices FextCoinDialog::choices() const
{
    fext::PaymentChoices choices{m_before};
    choices.coins.clear();
    choices.change_to_payer = false;
    if (!m_only_ticked->isChecked()) return choices;
    for (const fext::PayingCoin& coin : m_model->ticked()) choices.coins.push_back(coin.outpoint);
    choices.change_to_payer = m_change_back->isEnabled() && m_change_back->isChecked();
    return choices;
}

bool FextCoinDialog::eventFilter(QObject* object, QEvent* event)
{
    return fext::Guard(GuardPlace::PAGE, false, [&] {
        if (object == m_table && event->type() == QEvent::KeyPress) {
            const QKeyEvent* const key{static_cast<QKeyEvent*>(event)};
            // In whatever column the keyboard is, the space key ticks the row's coin.
            if (key->key() == Qt::Key_Space && key->modifiers() == Qt::NoModifier) {
                if (m_table->currentIndex().isValid()) m_model->toggle(m_table->currentIndex().row());
                return true;
            }
        }
        return QDialog::eventFilter(object, event);
    });
}

void FextCoinDialog::showEvent(QShowEvent* event)
{
    fext::Guard(GuardPlace::PAGE, [&] {
        QDialog::showEvent(event);
        if (m_width_fitted) return;
        m_width_fitted = true;
        // Wider than DIALOG_WIDTH where the wallet's addresses and the screen's fonts need it, so that a row shows whole.
        const QHeaderView* const header{m_table->horizontalHeader()};
        int row{0};
        for (int column = 0; column < header->count(); ++column) row += header->sectionSize(column);
        const int missing{row + m_table->verticalScrollBar()->sizeHint().width() - m_table->viewport()->width()};
        if (missing > 0) resize(width() + missing, height());
    });
}

void FextCoinDialog::updateChoice()
{
    const bool only_ticked{m_only_ticked->isChecked()};
    const std::vector<fext::PayingCoin> ticked{m_model->ticked()};
    CAmount value{0};
    int64_t vsize{m_message_bytes + fext::TRANSACTION_WITHOUT_COINS};
    std::set<QString> addresses;
    bool unconfirmed{false};
    for (const fext::PayingCoin& coin : ticked) {
        value += coin.value;
        vsize += coin.input_vsize;
        addresses.insert(coin.address);
        unconfirmed |= coin.confirmations <= 0;
    }
    const CAmount fee{m_message_bytes > 0 ? m_rate * vsize / 1000 : 0};
    const bool too_little{only_ticked && !ticked.empty() && value < fee};

    m_only_ticked->setEnabled(m_model->rowCount() > 0);
    m_table->setEnabled(only_ticked);
    m_change_back->setEnabled(only_ticked && ticked.size() == 1 && !ticked[0].address.isEmpty() && !m_reuse_avoided);
    m_ok->setEnabled(!only_ticked || !ticked.empty());

    QPalette palette{this->palette()};
    if (too_little) palette.setColor(QPalette::WindowText, fext::ProblemColour(palette.color(QPalette::Window)));
    m_selected->setPalette(palette);
    const QString coins{ticked.size() == 1 ? tr("1 coin") : tr("%1 coins").arg(fext::NumberText(int64_t(ticked.size())))};
    if (m_model->rowCount() == 0) {
        m_selected->setText(tr("This wallet has no coin that can pay for a message."));
    } else if (!only_ticked) {
        m_selected->setText(tr("The smallest confirmed coin that covers the fee pays alone; where no single one does, the wallet chooses among its coins."));
    } else if (ticked.empty()) {
        m_selected->setText(tr("Tick the coins that are to pay. All of them are spent, and what is left after the fee comes back to this wallet."));
    } else if (too_little) {
        m_selected->setText(tr("Selected: %1, %2. That does not cover the fee of the message in the box, about %3.").arg(coins, m_amount(value), m_amount(fee)));
    } else if (fee > 0) {
        m_selected->setText(tr("Selected: %1, %2. Estimated fee for the message in the box: about %3. The exact fee is shown before anything is sent.")
                                .arg(coins, m_amount(value), m_amount(fee)));
    } else {
        m_selected->setText(tr("Selected: %1, %2. The fee is shown before anything is sent.").arg(coins, m_amount(value)));
    }
    const bool links{only_ticked && addresses.size() > 1};
    unconfirmed = unconfirmed && only_ticked;
    m_consequence->setVisible(links || unconfirmed);
    if (links && unconfirmed) {
        m_consequence->setText(tr("Coins of %1 addresses pay together, so everyone can see that these addresses belong to one wallet.\n"
                                  "One of these coins is not confirmed yet. If its transaction never confirms, this message will not confirm either.")
                                   .arg(fext::NumberText(int64_t(addresses.size()))));
    } else if (links) {
        m_consequence->setText(tr("Coins of %1 addresses pay together, so everyone can see that these addresses belong to one wallet.").arg(fext::NumberText(int64_t(addresses.size()))));
    } else if (unconfirmed) {
        m_consequence->setText(tr("This coin is not confirmed yet. If its transaction never confirms, this message will not confirm either."));
    }
}
