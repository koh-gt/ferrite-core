// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <qt/fext/fextmessageactions.h>

#include <qt/fext/displaytext.h>
#include <qt/fext/fextmessagedialog.h>
#include <qt/fext/fextmessageexport.h>
#include <qt/fext/fextmessagemodel.h>
#include <qt/fext/fexttableview.h>
#include <qt/fext/fexttransactiondialog.h>
#include <qt/fext/fextworker.h>
#include <qt/fext/safeconnect.h>
#include <qt/guiutil.h>

#include <algorithm>
#include <utility>

#include <QAction>
#include <QChar>
#include <QDir>
#include <QItemSelectionModel>
#include <QMenu>
#include <QPoint>
#include <QStandardPaths>
#include <QWidget>

namespace {

using fext::GuardPlace;

//! The name of the slot the worker posts a copy to, and of its type.
const char* const COPY_METHOD{"onCopy"};
const char* const COPY_TYPE{"FextCopyResultPtr"};
//! The same for the text of a row that expands.
const char* const TEXT_METHOD{"onMessageText"};
const char* const TEXT_TYPE{"FextMessageTextPtr"};

//! Whether two ids name the same message.
bool SameMessage(const FextMessageId& a, const FextMessageId& b)
{
    return a.txid == b.txid && a.vout == b.vout;
}

} // namespace

// The definition C++14 needs for a constant of a class type that is used by reference.
constexpr std::chrono::milliseconds FextMessageActions::COPY_DEADLINE;

FextMessageActions::FextMessageActions(QWidget* page, FextMessageModel* model)
    : QObject(page), m_page(page), m_rows(model), m_copy_timer(new QTimer(this)), m_menu(new QMenu(page))
{
    fext::RegisterDetailsMetaTypes();
    setUpMenu();
    // A copy is the answer to its action: past its deadline, or once the clipboard changed meanwhile (the user copied
    // something elsewhere, which no box needs to tell), it is withdrawn.
    m_copy_timer->setSingleShot(true);
    fext::SafeConnect(m_copy_timer, &QTimer::timeout, this, GuardPlace::PAGE, [this] {
        if (m_copy_out == 0) return;
        withdrawCopy();
        fext::ShowNotice(m_page, tr("The message could not be read in time, so nothing was copied. Try again."));
    });
    fext::OnClipboardChange(this, [this] { fext::Guard(GuardPlace::PAGE, [&] { withdrawCopy(); }); });
}

FextMessageActions::~FextMessageActions()
{
    detach();
    if (m_text_view) m_text_view->setTextReader(nullptr);
    // The windows are the page's children and go with it; nothing of theirs reaches this object any more.
    for (const QPointer<FextMessageDialog>& window : m_details) {
        if (window) QObject::disconnect(window, nullptr, this, nullptr);
    }
    for (const QPointer<FextTransactionDialog>& window : m_transactions) {
        if (window) QObject::disconnect(window, nullptr, this, nullptr);
    }
}

void FextMessageActions::setUpMenu()
{
    m_menu->setObjectName(QStringLiteral("rowMenu"));
    // No entry's text holds anything of a message: each is the program's own.
    m_expand = m_menu->addAction(tr("Expand this row"));
    m_expand->setVisible(false);
    m_show_details = m_menu->addAction(tr("Show details"));
    m_show_transaction = m_menu->addAction(tr("Show transaction"));
    m_menu->addSeparator();
    m_copy_text = m_menu->addAction(tr("Copy text"));
    m_copy_hex_menu = m_menu->addMenu(tr("Copy as hex"));
    m_copy_message_hex = m_copy_hex_menu->addAction(tr("Message bytes"));
    m_copy_script_hex = m_copy_hex_menu->addAction(tr("Whole script"));
    m_copy_txid = m_menu->addAction(tr("Copy transaction ID"));
    m_copy_message_id = m_menu->addAction(tr("Copy message ID"));
    m_copy_payer = m_menu->addAction(tr("Copy paid-by address"));
    m_copy_height = m_menu->addAction(tr("Copy block height"));
    m_menu->addSeparator();
    m_export_action = m_menu->addAction(tr("Export…"));
    fext::SafeConnect(m_export_action, &QAction::triggered, this, GuardPlace::PAGE, [this](bool) { exportMessages(m_menu_view); });
    const auto on = [this](QAction* action, std::function<void(const Target&)> act) {
        fext::SafeConnect(action, &QAction::triggered, this, GuardPlace::PAGE, [this, act](bool) {
            if (m_menu_target.message) act(m_menu_target);
        });
    };
    on(m_show_details, [this](const Target& target) { openDetails(target); });
    on(m_show_transaction, [this](const Target& target) { openTransaction(target.id); });
    on(m_copy_text, [this](const Target& target) { copyRead(target, FextCopyKind::TEXT); });
    on(m_copy_message_hex, [this](const Target& target) { copyRead(target, FextCopyKind::MESSAGE_HEX); });
    on(m_copy_script_hex, [this](const Target& target) { copyRead(target, FextCopyKind::SCRIPT_HEX); });
    on(m_copy_txid, [this](const Target& target) { copyNow(fext::TxidText(target.id.txid)); });
    on(m_copy_message_id, [this](const Target& target) { copyNow(fext::TxidText(target.id.txid) + QLatin1Char(':') + QString::number(target.id.vout)); });
    on(m_copy_payer, [this](const Target& target) { copyNow(target.row.paid_by_address); });
    on(m_copy_height, [this](const Target& target) { copyNow(QString::number(target.row.height)); });
}

void FextMessageActions::addView(FextTableView* view)
{
    view->setContextMenuPolicy(Qt::CustomContextMenu);
    fext::SafeConnect(view, &QWidget::customContextMenuRequested, this, GuardPlace::PAGE, [this, view](const QPoint& position) { showRowMenu(view, position); });
    // Enter or a double click on a message opens its details; on a row whose read failed the page reads it again.
    fext::SafeConnect(view, &QAbstractItemView::activated, this, GuardPlace::PAGE, [this](const QModelIndex& index) { showDetails(index.row()); });
}

void FextMessageActions::setTextView(FextTableView* view)
{
    m_text_view = view;
    view->setTextReader([this](int row, uint64_t ticket) { return readText(row, ticket); });
    fext::SafeConnect(m_expand, &QAction::triggered, this, GuardPlace::PAGE, [this](bool) {
        if (m_text_view && m_menu_index.isValid()) m_text_view->setExpanded(m_menu_index.row(), !m_text_view->isExpanded(m_menu_index.row()));
    });
}

void FextMessageActions::addToPageMenu(QMenu* menu, std::function<FextTableView*()> shown_view)
{
    QAction* const action{menu->addAction(tr("Export…"))};
    action->setObjectName(QStringLiteral("exportAction"));
    fext::SafeConnect(action, &QAction::triggered, this, GuardPlace::PAGE, [this, shown_view](bool) { exportMessages(shown_view()); });
}

void FextMessageActions::addRowEntries(const QList<QAction*>& entries, std::function<void(int row)> prepare)
{
    // After the copy actions and their separator, apart from Export…, which acts on the selection or the whole list.
    m_menu->insertActions(m_export_action, entries);
    m_menu->insertSeparator(m_export_action);
    m_prepare_entries = std::move(prepare);
}

void FextMessageActions::exportMessages(FextTableView* view)
{
    // One export at a time. A dialog that closed goes at the event loop's next turn: it is no longer the export.
    if (m_export && m_export->isVisible()) {
        m_export->raise();
        m_export->activateWindow();
        return;
    }
    if (!m_record) return;
    // The selection's rows, joined, in the list's order: a selection of whole rows is ranges of rows.
    std::vector<std::pair<int, int>> rows;
    if (view && view->selectionModel()) {
        for (const QItemSelectionRange& range : view->selectionModel()->selection()) rows.emplace_back(range.top(), range.bottom());
    }
    std::sort(rows.begin(), rows.end());
    std::vector<FextItemKey> selected_keys;
    size_t selected_total{0};
    int next{0};
    for (const std::pair<int, int>& range : rows) {
        const int first{std::max(range.first, next)};
        if (first > range.second) continue;
        const size_t room{fext::EXPORT_MAX_ROWS + 1 - std::min(selected_keys.size(), fext::EXPORT_MAX_ROWS + 1)};
        const std::vector<FextItemKey> part{m_rows->messageItems(first, range.second, room, selected_total)};
        selected_keys.insert(selected_keys.end(), part.begin(), part.end());
        next = range.second + 1;
    }
    // All the list holds, or its newest EXPORT_MAX_ROWS when it holds more.
    size_t all_total{0};
    const std::vector<FextItemKey> all_keys{m_rows->messageItems(0, m_rows->rowsShown() - 1, fext::EXPORT_MAX_ROWS, all_total, true)};
    const auto items = [](const std::vector<FextItemKey>& keys) {
        std::vector<FextExportItem> out;
        out.reserve(keys.size());
        for (const FextItemKey& key : keys) {
            FextExportItem item;
            item.confirmed = key.kind == FextMessageModel::RowKind::MESSAGE;
            item.key = key.key;
            item.txid = key.txid;
            item.vout = key.vout;
            out.push_back(item);
        }
        return out;
    };
    QWidget* const page{m_page};
    const QString test_file{m_export_file_for_test};
    const auto choose_file = [page, test_file] {
        if (!test_file.isEmpty()) return test_file;
        // The name is the program's own: nothing of a message is ever part of a file's name or path.
        const QString suggested{QDir(QStandardPaths::writableLocation(QStandardPaths::DocumentsLocation)).filePath(QStringLiteral("fext-messages.csv"))};
        return GUIUtil::getSaveFileName(page, tr("Export FEXT messages"), suggested, tr("Comma separated file (*.csv)"), nullptr);
    };
    m_export = new FextExportDialog(m_record, items(selected_keys), selected_total, items(all_keys), all_total, choose_file, m_page);
    m_export->show();
}

void FextMessageActions::attachRecord(std::shared_ptr<interfaces::OpReturnRecord> record)
{
    if (m_record) return;
    m_record = std::move(record);
}

void FextMessageActions::detach()
{
    // An export reads too: it stops, and saves nothing.
    if (m_export) m_export->abandon();
    if (m_worker) m_worker->stop();
    m_worker.reset();
    m_record.reset();
    withdrawCopy();
    // No text of a row comes any more, and none reaches this object once it has gone.
    if (m_text_view) m_text_view->foldUnread();
}

std::shared_ptr<FextWorker> FextMessageActions::worker()
{
    if (!m_worker && m_record) m_worker = std::make_shared<FextWorker>(m_record);
    return m_worker;
}

void FextMessageActions::setAmountFormatter(std::function<QString(CAmount)> formatter)
{
    m_amount_formatter = std::move(formatter);
    for (const QPointer<FextMessageDialog>& window : m_details) {
        if (window) window->setAmountFormatter(m_amount_formatter);
    }
    for (const QPointer<FextTransactionDialog>& window : m_transactions) {
        if (window) window->setAmountFormatter(m_amount_formatter);
    }
}

void FextMessageActions::recordChanged()
{
    for (const QPointer<FextMessageDialog>& window : m_details) {
        if (window) window->recheck();
    }
    for (const QPointer<FextTransactionDialog>& window : m_transactions) {
        if (window) window->recheck();
    }
}

void FextMessageActions::mempoolChanged()
{
    // Only a message that is not in a block the index wrote can come or go with the unconfirmed list (one that left
    // the chain may come back to it).
    for (const QPointer<FextMessageDialog>& window : m_details) {
        if (window && window->followsMempool()) window->recheck();
    }
    for (const QPointer<FextTransactionDialog>& window : m_transactions) {
        if (window && window->followsMempool()) window->recheck();
    }
}

FextMessageActions::Target FextMessageActions::targetOf(int row) const
{
    Target target;
    // Only a message the list has read: its id and its facts are known.
    const FextRowData* const data{m_rows->rowDataAt(row)};
    if (!data) return target;
    target.message = true;
    target.loaded = true;
    target.row = *data;
    target.id.txid = data->txid;
    target.id.vout = data->vout;
    const FextItemKey key{m_rows->itemKeyAt(row)};
    if (key.kind == FextMessageModel::RowKind::MESSAGE) {
        target.id.confirmed = true;
        target.id.key = key.key;
    }
    return target;
}

void FextMessageActions::showDetails(int row)
{
    const Target target{targetOf(row)};
    if (target.message) openDetails(target);
}

void FextMessageActions::showTransaction(int row)
{
    const Target target{targetOf(row)};
    if (target.message) openTransaction(target.id);
}

void FextMessageActions::prepareRowMenu(int row)
{
    m_menu_target = targetOf(row);
    // Only the table's rows expand, and only those whose message their cell does not show whole.
    const bool in_table{m_text_view && m_menu_view == m_text_view && m_text_view->model() && row >= 0};
    m_menu_index = in_table ? m_text_view->model()->index(row, FextMessageModel::MESSAGE_COLUMN) : QModelIndex();
    m_expand->setVisible(in_table);
    m_expand->setEnabled(in_table && m_text_view->canExpand(row));
    if (in_table && m_text_view->isExpanded(row)) {
        m_expand->setText(tr("Fold this row"));
    } else {
        m_expand->setText(tr("Expand this row"));
    }
    const bool message{m_menu_target.message};
    for (QAction* const action : {m_show_details, m_show_transaction, m_copy_text, m_copy_message_hex, m_copy_script_hex, m_copy_txid, m_copy_message_id}) {
        action->setEnabled(message);
    }
    m_copy_hex_menu->menuAction()->setEnabled(message);
    m_copy_payer->setEnabled(message && !m_menu_target.row.paid_by_address.isEmpty());
    m_copy_height->setEnabled(message && m_menu_target.id.confirmed);
    // Export… is always offered while the index is there: the selection, or all the list holds.
    m_export_action->setEnabled(bool(m_record));
    if (m_prepare_entries) m_prepare_entries(row);
}

void FextMessageActions::showRowMenu(FextTableView* view, const QPoint& position)
{
    // The row under the pointer, or for the menu key the current row.
    QModelIndex index{view->indexAt(position)};
    QPoint place{position};
    if (!index.isValid()) {
        index = view->currentIndex();
        if (index.isValid()) place = view->visualRect(index).center();
    }
    m_menu_view = view;
    prepareRowMenu(index.isValid() ? index.row() : -1);
    m_menu->popup(view->viewport()->mapToGlobal(place));
}

template <typename Window>
void FextMessageActions::makeRoom(std::deque<QPointer<Window>>& windows)
{
    windows.erase(std::remove_if(windows.begin(), windows.end(), [](const QPointer<Window>& window) { return window.isNull(); }), windows.end());
    while (windows.size() >= MAX_WINDOWS) {
        // The oldest goes; it deletes itself once closed.
        if (windows.front()) windows.front()->close();
        windows.pop_front();
    }
}

void FextMessageActions::openDetails(const Target& target)
{
    for (const QPointer<FextMessageDialog>& window : m_details) {
        if (window && SameMessage(window->messageId(), target.id)) {
            window->raise();
            window->activateWindow();
            return;
        }
    }
    const std::shared_ptr<FextWorker> reader{worker()};
    if (!reader) return;
    makeRoom(m_details);
    FextMessageDialog* const window{new FextMessageDialog(reader, target.id, target.loaded ? &target.row : nullptr, m_page)};
    window->setAmountFormatter(m_amount_formatter);
    fext::SafeConnect(window, &FextMessageDialog::transactionRequested, this, GuardPlace::PAGE, [this](const FextMessageId& id) { openTransaction(id); });
    m_details.push_back(window);
    window->show();
}

void FextMessageActions::openTransaction(const FextMessageId& id)
{
    for (const QPointer<FextTransactionDialog>& window : m_transactions) {
        if (window && window->messageId().txid == id.txid) {
            window->raise();
            window->activateWindow();
            return;
        }
    }
    const std::shared_ptr<FextWorker> reader{worker()};
    if (!reader) return;
    makeRoom(m_transactions);
    FextTransactionDialog* const window{new FextTransactionDialog(reader, id, m_page)};
    window->setAmountFormatter(m_amount_formatter);
    fext::SafeConnect(window, &FextTransactionDialog::detailsRequested, this, GuardPlace::PAGE, [this](const FextMessageId& message) {
        // Another message of the transaction: the details window reads all of it; the list may not have read it.
        Target target;
        target.message = true;
        target.id = message;
        openDetails(target);
    });
    m_transactions.push_back(window);
    window->show();
}

void FextMessageActions::copyNow(const QString& text)
{
    // A copy asked for later wins over one that a worker still reads.
    withdrawCopy();
    fext::CopyToClipboard(text);
}

void FextMessageActions::withdrawCopy()
{
    m_copy_timer->stop();
    if (m_copy_reply) m_copy_reply->clear();
    m_copy_reply.reset();
    m_copy_out = 0;
}

void FextMessageActions::copyRead(const Target& target, FextCopyKind kind)
{
    const std::shared_ptr<FextWorker> reader{worker()};
    if (!reader) return;
    // The copy asked for before this one, if it is still being read, is dropped.
    withdrawCopy();
    m_copy_reply = std::make_shared<FextReply>(this);
    m_copy_out = 1;
    const uint64_t ticket{++m_copy_ticket};
    const std::shared_ptr<FextReply> reply{m_copy_reply};
    const FextMessageId id{target.id};
    reader->submit([reply, id, kind, ticket](interfaces::OpReturnRecord& record, const std::atomic<bool>& stop) {
        if (!reply->live()) return;
        // A read that throws is one that failed: nothing is copied, and the box says so.
        auto result = std::make_shared<FextCopyResult>();
        fext::Guard(GuardPlace::LOADER, [&] { *result = fext::ReadMessageForCopy(record, id, kind, stop); });
        result->ticket = ticket;
        if (!stop.load()) reply->post(COPY_METHOD, COPY_TYPE, FextCopyResultPtr{std::move(result)});
    });
    m_copy_timer->start(int(m_copy_deadline.count()));
}

std::shared_ptr<FextReply> FextMessageActions::readText(int row, uint64_t ticket)
{
    const Target target{targetOf(row)};
    const std::shared_ptr<FextWorker> reader{worker()};
    if (!reader || !target.message) return nullptr;
    const auto reply = std::make_shared<FextReply>(this);
    const FextMessageId id{target.id};
    reader->submit([reply, id, ticket](interfaces::OpReturnRecord& record, const std::atomic<bool>& stop) {
        // The row folded again before its turn came.
        if (!reply->live()) return;
        // A read that throws is one that failed, which the row says.
        auto text = std::make_shared<FextMessageText>();
        fext::Guard(GuardPlace::LOADER, [&] { *text = fext::ReadMessageText(record, id, FextExpandedRows::TEXT_CODE_POINTS, stop); });
        text->ticket = ticket;
        if (!stop.load()) reply->post(TEXT_METHOD, TEXT_TYPE, FextMessageTextPtr{std::move(text)});
    });
    return reply;
}

void FextMessageActions::onMessageText(FextMessageTextPtr text)
{
    fext::Guard(GuardPlace::PAGE, [&] {
        if (m_text_view) m_text_view->showText(*text);
    });
}

void FextMessageActions::onCopy(FextCopyResultPtr result)
{
    fext::Guard(GuardPlace::PAGE, [&] {
        // Only the copy asked for last.
        if (result->ticket != m_copy_ticket || m_copy_out == 0) return;
        withdrawCopy();
        if (result->read) {
            fext::CopyToClipboard(result->text);
        } else {
            fext::ShowNotice(m_page, tr("The message could not be read, so nothing was copied. It may have left the chain or the mempool."));
        }
    });
}

FextExportDialog* FextMessageActions::exportDialog() const
{
    return m_export && m_export->isVisible() ? m_export.data() : nullptr;
}

std::vector<FextMessageDialog*> FextMessageActions::detailsWindows() const
{
    std::vector<FextMessageDialog*> windows;
    for (const QPointer<FextMessageDialog>& window : m_details) {
        if (window) windows.push_back(window);
    }
    return windows;
}

std::vector<FextTransactionDialog*> FextMessageActions::transactionWindows() const
{
    std::vector<FextTransactionDialog*> windows;
    for (const QPointer<FextTransactionDialog>& window : m_transactions) {
        if (window) windows.push_back(window);
    }
    return windows;
}
