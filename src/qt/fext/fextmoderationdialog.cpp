// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <qt/fext/fextmoderationdialog.h>

#include <fext/text.h>
#include <qt/fext/displaytext.h>
#include <qt/fext/fextmoderation.h>
#include <qt/fext/fextstyle.h>
#include <qt/fext/fexttexts.h>
#include <qt/fext/fexttextview.h>
#include <qt/fext/safeconnect.h>
#include <qt/guiutil.h>
#include <script/standard.h>

#include <algorithm>
#include <set>
#include <utility>
#include <vector>

#include <QFontMetrics>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QItemSelectionModel>
#include <QLabel>
#include <QPushButton>
#include <QScrollBar>
#include <QStyle>
#include <QTabWidget>
#include <QTableView>
#include <QVBoxLayout>

namespace {

using fext::GuardPlace;
using fext::ListKind;

//! The three lists the dialog shows, in the order of its tabs.
constexpr ListKind LISTS[3]{ListKind::HIDDEN_MESSAGES, ListKind::MUTED_PAYERS, ListKind::HIDDEN_TEXTS};

int Tab(ListKind kind)
{
    return kind == ListKind::MUTED_PAYERS ? 1 : kind == ListKind::HIDDEN_TEXTS ? 2 : 0;
}

//! The most characters a hidden text's sample shows on its line.
constexpr size_t SAMPLE_CODE_POINTS{80};
//! The dialog's size when it opens: wide enough for a transaction id and its output, and a dozen entries.
constexpr int DIALOG_WIDTH{720};
constexpr int DIALOG_HEIGHT{420};
//! The widest output number the width of a hidden message's column is made for (an output of 10,000 or more is cut).
constexpr char WIDEST_OUTPUT[]{":9999"};

} // namespace

FextModerationListModel::FextModerationListModel(const FextModeration& moderation, ListKind kind, QObject* parent)
    : QAbstractTableModel(parent), m_moderation(moderation), m_kind(kind)
{
}

int FextModerationListModel::rowCount(const QModelIndex& parent) const
{
    if (parent.isValid()) return 0;
    switch (m_kind) {
    case ListKind::HIDDEN_MESSAGES:
        return int(m_moderation.messages().size());
    case ListKind::MUTED_PAYERS:
        return int(m_moderation.payers().size());
    case ListKind::HIDDEN_TEXTS:
        return int(m_moderation.texts().size());
    case ListKind::TEXT_KEY:
        break;
    }
    return 0;
}

int FextModerationListModel::columnCount(const QModelIndex& parent) const
{
    if (parent.isValid()) return 0;
    return m_kind == ListKind::HIDDEN_MESSAGES ? 3 : 2;
}

size_t FextModerationListModel::entryOf(int row) const
{
    return size_t(rowCount() - 1 - row);
}

QVariant FextModerationListModel::headerData(int section, Qt::Orientation orientation, int role) const
{
    if (orientation != Qt::Horizontal || (role != Qt::DisplayRole && role != Qt::AccessibleTextRole)) return {};
    const bool last{section == columnCount() - 1};
    if (last) return m_kind == ListKind::MUTED_PAYERS ? tr("Muted on") : tr("Hidden on");
    switch (m_kind) {
    case ListKind::HIDDEN_MESSAGES:
        return section == 0 ? tr("Message (transaction and output)") : tr("Block");
    case ListKind::MUTED_PAYERS:
        return tr("Payer");
    case ListKind::HIDDEN_TEXTS:
        return tr("Text");
    case ListKind::TEXT_KEY:
        break;
    }
    return {};
}

QVariant FextModerationListModel::data(const QModelIndex& index, int role) const
{
    return fext::Guard(GuardPlace::PAGE, QVariant{}, [&]() -> QVariant {
        if (!index.isValid() || index.row() < 0 || index.row() >= rowCount()) return {};
        const size_t entry{entryOf(index.row())};
        const bool last{index.column() == columnCount() - 1};
        const bool fixed_pitch{index.column() == 0 && m_kind != ListKind::HIDDEN_TEXTS};
        if (role == Qt::FontRole && fixed_pitch) return fext::FixedPitchFont();
        if (role != Qt::DisplayRole && role != Qt::AccessibleTextRole) return {};
        switch (m_kind) {
        case ListKind::HIDDEN_MESSAGES: {
            const fext::HiddenMessage& m{m_moderation.messages()[entry]};
            if (last) return GUIUtil::dateTimeStr(m.added);
            if (index.column() == 0) return fext::TxidText(m.txid) + QStringLiteral(":") + QString::number(m.vout);
            // The block it was in when hidden: an unconfirmed one keeps saying so after its block came.
            return m.height < 0 ? tr("not in a block when hidden") : fext::NumberText(m.height);
        }
        case ListKind::MUTED_PAYERS: {
            const fext::MutedPayer& p{m_moderation.payers()[entry]};
            if (last) return GUIUtil::dateTimeStr(p.added);
            CTxDestination destination;
            if (ExtractDestination(p.script, destination)) return fext::AddressText(destination);
            return tr("a script without an address");
        }
        case ListKind::HIDDEN_TEXTS: {
            const fext::HiddenText& t{m_moderation.texts()[entry]};
            if (last) return GUIUtil::dateTimeStr(t.added);
            // The sample was made from a message: it is shown only through the display rules, on one line.
            std::vector<uint32_t> decoded;
            fext::DecodeUtf8(MakeUCharSpan(t.sample), decoded);
            return fext::MakeDisplayText(fext::DisplayMap(decoded, fext::DisplayMode::ONE_LINE), SAMPLE_CODE_POINTS).text();
        }
        case ListKind::TEXT_KEY:
            break;
        }
        return {};
    });
}

void FextModerationListModel::reload()
{
    beginResetModel();
    endResetModel();
}

FextModerationDialog::FextModerationDialog(FextModeration& moderation, QWidget* parent)
    : QDialog(parent), m_moderation(moderation), m_tabs(new QTabWidget(this)), m_show_again(new QPushButton(this))
{
    setWindowTitle(tr("Hidden and muted"));
    setAccessibleName(tr("Hidden and muted"));
    resize(DIALOG_WIDTH, DIALOG_HEIGHT);
    QVBoxLayout* const layout{new QVBoxLayout(this)};
    QLabel* const intro{new QLabel(this)};
    intro->setTextFormat(Qt::PlainText);
    intro->setTextInteractionFlags(Qt::NoTextInteraction);
    intro->setWordWrap(true);
    intro->setText(tr("What you hid and muted is only not shown, on this computer: nothing is deleted and nothing is sent anywhere. "
                      "Select entries to show them again."));
    layout->addWidget(intro);
    m_tabs->setAccessibleName(tr("The lists of hidden and muted messages"));
    layout->addWidget(m_tabs, 1);
    for (const ListKind kind : LISTS) {
        const int tab{Tab(kind)};
        QWidget* const page{new QWidget(m_tabs)};
        QVBoxLayout* const page_layout{new QVBoxLayout(page)};
        QTableView* const table{new QTableView(page)};
        m_models[tab] = new FextModerationListModel(m_moderation, kind, this);
        table->setModel(m_models[tab]);
        table->setSelectionBehavior(QAbstractItemView::SelectRows);
        table->setSelectionMode(QAbstractItemView::ExtendedSelection);
        table->setEditTriggers(QAbstractItemView::NoEditTriggers);
        table->setWordWrap(false);
        table->setDragEnabled(false);
        table->setAcceptDrops(false);
        table->setDragDropMode(QAbstractItemView::NoDragDrop);
        table->verticalHeader()->hide();
        QHeaderView* const header{table->horizontalHeader()};
        header->setAccessibleName(tr("Columns of the list"));
        // Each column as wide as what it shows: a hidden message's whole id with its output (the only way to tell two
        // messages of one block apart), in the fixed-pitch font it is drawn in; only a hidden text's sample takes
        // what is left, and is cut at its end. A narrow dialog scrolls the list sideways.
        header->setStretchLastSection(false);
        for (int column = 0; column < m_models[tab]->columnCount(); ++column) header->setSectionResizeMode(column, QHeaderView::ResizeToContents);
        if (kind == ListKind::HIDDEN_TEXTS) header->setSectionResizeMode(0, QHeaderView::Stretch);
        if (kind == ListKind::HIDDEN_MESSAGES) {
            const QFontMetrics fixed{fext::FixedPitchFont().resolve(table->font())};
            const int margins{2 * (table->style()->pixelMetric(QStyle::PM_FocusFrameHMargin, nullptr, table) + 1)};
            header->setSectionResizeMode(0, QHeaderView::Fixed);
            header->resizeSection(0, GUIUtil::TextWidth(fixed, fext::TxidText(uint256{}) + QLatin1String(WIDEST_OUTPUT)) + margins);
        }
        m_tables[tab] = table;
        m_full_notes[tab] = new QLabel(page);
        m_full_notes[tab]->setTextFormat(Qt::PlainText);
        m_full_notes[tab]->setTextInteractionFlags(Qt::NoTextInteraction);
        m_full_notes[tab]->setWordWrap(true);
        page_layout->addWidget(table, 1);
        page_layout->addWidget(m_full_notes[tab]);
        m_tabs->addTab(page, QString{});
        fext::SafeConnect(table->selectionModel(), &QItemSelectionModel::selectionChanged, this, GuardPlace::PAGE,
                          [this](const QItemSelection&, const QItemSelection&) { updateButton(); });
    }
    m_tables[Tab(ListKind::HIDDEN_MESSAGES)]->setAccessibleName(tr("Hidden messages"));
    m_tables[Tab(ListKind::MUTED_PAYERS)]->setAccessibleName(tr("Muted payers"));
    m_tables[Tab(ListKind::HIDDEN_TEXTS)]->setAccessibleName(tr("Hidden texts"));
    QHBoxLayout* const buttons{new QHBoxLayout};
    buttons->addStretch(1);
    m_show_again->setAutoDefault(false);
    buttons->addWidget(m_show_again);
    QPushButton* const close{new QPushButton(this)};
    close->setText(tr("Close"));
    close->setAccessibleName(tr("Close"));
    close->setAutoDefault(false);
    buttons->addWidget(close);
    layout->addLayout(buttons);
    fext::SafeConnect(close, &QPushButton::clicked, this, GuardPlace::PAGE, [this](bool) { this->close(); });
    fext::SafeConnect(m_show_again, &QPushButton::clicked, this, GuardPlace::PAGE, [this](bool) { showSelectedAgain(); });
    fext::SafeConnect(m_tabs, &QTabWidget::currentChanged, this, GuardPlace::PAGE, [this](int) { updateButton(); });
    fext::SafeConnect(&m_moderation, &FextModeration::changed, this, GuardPlace::PAGE, [this] { reload(); });
    reload();
}

QTableView* FextModerationDialog::table(ListKind kind) const
{
    return m_tables[Tab(kind)];
}

void FextModerationDialog::showEvent(QShowEvent* event)
{
    fext::Guard(GuardPlace::PAGE, [&] {
        QDialog::showEvent(event);
        if (m_width_fitted) return;
        m_width_fitted = true;
        // Wider than DIALOG_WIDTH where the screen's fonts need it, so that a hidden message's row shows whole: its id
        // with its output, its block and when it was hidden. (The tables are laid out by now.)
        QTableView* const messages{m_tables[Tab(ListKind::HIDDEN_MESSAGES)]};
        const QHeaderView* const header{messages->horizontalHeader()};
        int row{0};
        for (int column = 0; column < header->count(); ++column) {
            // The first column has its width already; the others are measured now, as their mode would later.
            if (column > 0) messages->resizeColumnToContents(column);
            row += header->sectionSize(column);
        }
        const int missing{row + messages->verticalScrollBar()->sizeHint().width() - messages->viewport()->width()};
        if (missing > 0) resize(width() + missing, height());
    });
}

void FextModerationDialog::reload()
{
    for (FextModerationListModel* const model : m_models) model->reload();
    const size_t messages{m_moderation.messages().size()};
    const size_t payers{m_moderation.payers().size()};
    const size_t texts{m_moderation.texts().size()};
    m_tabs->setTabText(Tab(ListKind::HIDDEN_MESSAGES), tr("Messages (%1)").arg(fext::NumberText(int64_t(messages))));
    m_tabs->setTabText(Tab(ListKind::MUTED_PAYERS), tr("Payers (%1)").arg(fext::NumberText(int64_t(payers))));
    m_tabs->setTabText(Tab(ListKind::HIDDEN_TEXTS), tr("Texts (%1)").arg(fext::NumberText(int64_t(texts))));
    // A full list says so: hiding more is refused until entries are shown again.
    m_full_notes[Tab(ListKind::HIDDEN_MESSAGES)]->setText(tr("This list holds %1 messages, as many as it can: show some again to hide others.")
                                                              .arg(fext::NumberText(int64_t(fext::MAX_HIDDEN_MESSAGES))));
    m_full_notes[Tab(ListKind::MUTED_PAYERS)]->setText(tr("This list holds %1 payers, as many as it can: unmute some to mute others.")
                                                           .arg(fext::NumberText(int64_t(fext::MAX_MUTED_PAYERS))));
    m_full_notes[Tab(ListKind::HIDDEN_TEXTS)]->setText(tr("This list holds %1 texts, as many as it can: show some again to hide others.")
                                                           .arg(fext::NumberText(int64_t(fext::MAX_HIDDEN_TEXTS))));
    m_full_notes[Tab(ListKind::HIDDEN_MESSAGES)]->setVisible(messages >= fext::MAX_HIDDEN_MESSAGES);
    m_full_notes[Tab(ListKind::MUTED_PAYERS)]->setVisible(payers >= fext::MAX_MUTED_PAYERS);
    m_full_notes[Tab(ListKind::HIDDEN_TEXTS)]->setVisible(texts >= fext::MAX_HIDDEN_TEXTS);
    updateButton();
}

void FextModerationDialog::updateButton()
{
    const int tab{m_tabs->currentIndex() < 0 ? 0 : m_tabs->currentIndex()};
    if (tab == Tab(ListKind::MUTED_PAYERS)) {
        m_show_again->setText(tr("Unmute"));
        m_show_again->setAccessibleName(tr("Unmute the selected payers"));
    } else {
        m_show_again->setText(tr("Show again"));
        m_show_again->setAccessibleName(tr("Show the selected entries again"));
    }
    m_show_again->setEnabled(m_tables[tab]->selectionModel()->hasSelection());
}

void FextModerationDialog::showSelectedAgain()
{
    const int tab{m_tabs->currentIndex() < 0 ? 0 : m_tabs->currentIndex()};
    const QModelIndexList rows{m_tables[tab]->selectionModel()->selectedRows()};
    if (rows.isEmpty()) return;
    std::vector<size_t> entries;
    for (const QModelIndex& row : rows) entries.push_back(m_models[tab]->entryOf(row.row()));
    // What the rows name is taken before the lists change.
    if (tab == Tab(ListKind::HIDDEN_MESSAGES)) {
        std::vector<std::pair<uint256, uint32_t>> ids;
        for (const size_t entry : entries) ids.emplace_back(m_moderation.messages()[entry].txid, m_moderation.messages()[entry].vout);
        m_moderation.unhideMessages(ids);
    } else if (tab == Tab(ListKind::MUTED_PAYERS)) {
        std::vector<CScript> scripts;
        for (const size_t entry : entries) scripts.push_back(m_moderation.payers()[entry].script);
        m_moderation.unmutePayers(scripts);
    } else {
        std::vector<uint64_t> hashes;
        for (const size_t entry : entries) hashes.push_back(m_moderation.texts()[entry].hash);
        m_moderation.unhideTexts(hashes);
    }
}

FextMuteDialog::FextMuteDialog(const QString& address, QWidget* parent)
    : QDialog(parent), m_question(new QLabel(this)), m_mute(new QPushButton(this)), m_cancel(new QPushButton(this))
{
    setWindowTitle(tr("Mute this payer"));
    setAccessibleName(tr("Mute this payer"));
    QVBoxLayout* const layout{new QVBoxLayout(this)};
    m_question->setTextFormat(Qt::PlainText);
    m_question->setTextInteractionFlags(Qt::NoTextInteraction);
    m_question->setWordWrap(true);
    m_question->setText(tr("Mute this payer? Every message that a coin of this address pays for will be hidden, on this computer only. "
                           "You can unmute it in Hidden and muted."));
    layout->addWidget(m_question);
    // The address in a label of its own, never inside the sentence: plain text in the fixed-pitch font (a look-alike
    // character shows as different), which the keyboard reaches and whose copy is plain text only, as the ids of the
    // tab's windows.
    m_address = new FextIdLabel(this);
    fext::SetPlain(*m_address, fext::DataText(address));
    // A description, not a name: the name of a label is what a screen reader reads instead of its text (the address).
    m_address->setAccessibleDescription(tr("The payer's address"));
    layout->addWidget(m_address);
    QHBoxLayout* const buttons{new QHBoxLayout};
    buttons->addStretch(1);
    m_mute->setText(tr("Mute"));
    m_mute->setAccessibleName(tr("Mute this payer"));
    m_mute->setAutoDefault(false);
    m_cancel->setText(tr("Cancel"));
    m_cancel->setAccessibleName(tr("Cancel"));
    // Enter alone does not mute.
    m_cancel->setDefault(true);
    buttons->addWidget(m_mute);
    buttons->addWidget(m_cancel);
    layout->addLayout(buttons);
    fext::SafeConnect(m_mute, &QPushButton::clicked, this, GuardPlace::PAGE, [this](bool) { accept(); });
    fext::SafeConnect(m_cancel, &QPushButton::clicked, this, GuardPlace::PAGE, [this](bool) { reject(); });
}
