// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <qt/fext/fexttableview.h>

#include <qt/fext/displaytext.h>
#include <qt/fext/fextsortedlist.h>
#include <qt/fext/safeconnect.h>

#include <algorithm>

#include <QEvent>
#include <QHeaderView>
#include <QItemSelection>
#include <QItemSelectionModel>
#include <QKeyEvent>
#include <QKeySequence>
#include <QPainter>
#include <QScrollBar>
#include <QStyle>
#include <QStyleOptionFocusRect>

FextTableView::FextTableView(QWidget* parent) : QTableView(parent) {}

void FextTableView::setMessageModel(FextMessageModel* model)
{
    for (const QMetaObject::Connection& connection : m_connections) disconnect(connection);
    m_connections.clear();
    m_sorted_model = nullptr;
    m_message_model = model;
    // A choice that waits is for the model it was made with (the page gives it to the view it shows next).
    m_choice_waits = false;
    // Before setModel: these run before the slots of the view's own selection model, which moves a current row that
    // goes to the row above it (and scrolls there), so that the place is noted as the user saw it and a hidden current
    // row hands over to the row after it first. From here to the end of the removal, what the selection model says is
    // the model's doing, not the user's.
    if (model) {
        m_connections << fext::SafeConnect(model, &QAbstractItemModel::rowsAboutToBeInserted, this, fext::GuardPlace::LIST_VIEW,
                                           [this](const QModelIndex&, int, int) { noteAnchor(); });
        m_connections << fext::SafeConnect(model, &QAbstractItemModel::rowsAboutToBeRemoved, this, fext::GuardPlace::LIST_VIEW,
                                           [this](const QModelIndex&, int first, int last) {
                                               m_model_changing = true;
                                               noteAnchor();
                                               if (m_message_model->hidingRows()) moveCurrentPast(first, last);
                                           });
        // Rows that go or come in many places at once (FextMessageModel::RowsChange): the same, before Qt's selection
        // model keeps the selection through the change.
        m_connections << fext::SafeConnect(model, &QAbstractItemModel::layoutAboutToBeChanged, this, fext::GuardPlace::LIST_VIEW,
                                           [this](const QList<QPersistentModelIndex>&, QAbstractItemModel::LayoutChangeHint) {
                                               m_model_changing = true;
                                               noteAnchor();
                                               if (m_message_model->hidingRows()) moveCurrentPastHidden(*m_message_model);
                                               m_all_selected = allRowsSelected();
                                           });
    }
    setModel(model);
    // Qt keeps spans by row number, also while the view has no model and its rows change unseen: they are made anew
    // from the model below.
    clearSpans();
    if (!model) return;
    // The rows are laid out at once after a change, so that the view has kept its place (the newest end, at first)
    // before anything paints: a paint at the old place would ask the model for the cells of rows that are not on the
    // screen. (Qt lays them out later, when its timer fires, and some platforms paint before that.)
    m_connections << fext::SafeConnect(model, &QAbstractItemModel::rowsInserted, this, fext::GuardPlace::LIST_VIEW,
                                       [this](const QModelIndex&, int first, int last) {
                                           updateSpans(first, last);
                                           applyChoice(first, last);
                                           layOutNow();
                                       });
    m_connections << fext::SafeConnect(model, &QAbstractItemModel::rowsRemoved, this, fext::GuardPlace::LIST_VIEW,
                                       [this](const QModelIndex&, int, int) {
                                           layOutNow();
                                           m_model_changing = false;
                                       });
    m_connections << fext::SafeConnect(model, &QAbstractItemModel::layoutChanged, this, fext::GuardPlace::LIST_VIEW,
                                       [this](const QList<QPersistentModelIndex>&, QAbstractItemModel::LayoutChangeHint) { takeRowsChange(); });
    // The user chose rows: a choice that waits for rows gives way. (The selection model is made by setModel.)
    const auto chosen = [this] {
        if (!m_model_changing && !m_applying_choice) m_choice_waits = false;
    };
    m_connections << fext::SafeConnect(selectionModel(), &QItemSelectionModel::selectionChanged, this, fext::GuardPlace::LIST_VIEW,
                                       [chosen](const QItemSelection&, const QItemSelection&) { chosen(); });
    m_connections << fext::SafeConnect(selectionModel(), &QItemSelectionModel::currentChanged, this, fext::GuardPlace::LIST_VIEW,
                                       [chosen](const QModelIndex&, const QModelIndex&) { chosen(); });
    m_connections << fext::SafeConnect(model, &QAbstractItemModel::dataChanged, this, fext::GuardPlace::LIST_VIEW,
                                       [this](const QModelIndex& top_left, const QModelIndex& bottom_right) { updateSpans(top_left.row(), bottom_right.row()); });
    if (m_span_rows) {
        for (const int row : model->spanRowNumbers()) updateSpans(row, row);
    }
}

void FextTableView::setSortedModel(FextSortedModel* model)
{
    // No spans, no choice that waits and no place of the list in chain order: every row is a message that was read.
    setMessageModel(nullptr);
    m_sorted_model = model;
    // Before setModel, as in setMessageModel.
    m_connections << fext::SafeConnect(model, &QAbstractItemModel::layoutAboutToBeChanged, this, fext::GuardPlace::LIST_VIEW,
                                       [this](const QList<QPersistentModelIndex>&, QAbstractItemModel::LayoutChangeHint) {
                                           noteSortedRow();
                                           if (m_sorted_model->hidingRows()) moveCurrentPastHidden(*m_sorted_model);
                                       });
    setModel(model);
    m_connections << fext::SafeConnect(model, &QAbstractItemModel::layoutChanged, this, fext::GuardPlace::LIST_VIEW,
                                       [this](const QList<QPersistentModelIndex>&, QAbstractItemModel::LayoutChangeHint) { showSortedRow(); });
}

void FextTableView::noteSortedRow()
{
    layOutNow();
    const int row{rowAt(0)};
    const int stays{row >= 0 ? m_sorted_model->rowAfterHidden(row) : -1};
    m_sorted_row = stays >= 0 ? QPersistentModelIndex(m_sorted_model->index(stays, FextMessageModel::MESSAGE_COLUMN)) : QPersistentModelIndex();
    // A row that hands its place over gives the next one the top of the screen.
    m_sorted_offset = stays == row && row >= 0 ? rowViewportPosition(row) : 0;
}

void FextTableView::showSortedRow()
{
    layOutNow();
    if (m_sorted_row.isValid()) verticalScrollBar()->setValue(verticalHeader()->sectionPosition(m_sorted_row.row()) - m_sorted_offset);
    m_sorted_row = QPersistentModelIndex();
}

void FextTableView::layOutNow()
{
    executeDelayedItemsLayout();
}

FextTableView::Place FextTableView::place() const
{
    Place place;
    if (!m_message_model) return place;
    // A place still to be shown is where the list is.
    if (m_anchor_pending) {
        place.anchor = m_anchor;
        place.at_newest_end = m_follow_newest;
        return place;
    }
    const QScrollBar* const bar{verticalScrollBar()};
    place.at_newest_end = m_message_model->reachesNewestEnd() && bar->value() >= bar->maximum();
    place.anchor = m_message_model->anchorAt(rowAt(0));
    return place;
}

void FextTableView::restorePlace(const Place& place)
{
    // Applied by the next updateGeometries, as after a change of the model; a change that comes first keeps it.
    m_anchor = place.anchor;
    m_anchor_offset = 0;
    m_follow_newest = place.at_newest_end;
    m_anchor_pending = true;
}

FextTableView::Choice FextTableView::choice() const
{
    if (m_choice_waits) return m_choice;
    Choice choice;
    if (!m_message_model || !selectionModel()) return choice;
    const QModelIndex current{currentIndex()};
    if (current.isValid()) {
        choice.has_current = true;
        choice.current = m_message_model->itemKeyAt(current.row());
        choice.current_column = current.column();
    }
    // The selected rows as runs of neighbouring rows, in the list's order (a selection's ranges may overlap, touch,
    // and come in any order).
    std::vector<std::pair<int, int>> rows;
    for (const QItemSelectionRange& range : selectionModel()->selection()) rows.emplace_back(range.top(), range.bottom());
    std::sort(rows.begin(), rows.end());
    std::vector<std::pair<int, int>> runs;
    for (const std::pair<int, int>& range : rows) {
        if (!runs.empty() && range.first <= runs.back().second + 1) {
            runs.back().second = std::max(runs.back().second, range.second);
        } else {
            runs.push_back(range);
        }
    }
    for (size_t i = 0; i < runs.size() && i < MAX_CHOICE_RANGES; ++i) {
        choice.ranges.emplace_back(m_message_model->itemKeyAt(runs[i].first), m_message_model->itemKeyAt(runs[i].second));
    }
    return choice;
}

void FextTableView::restoreChoice(Choice choice)
{
    m_choice = std::move(choice);
    m_choice_waits = true;
    if (m_message_model) applyChoice(0, m_message_model->rowCount() - 1);
}

void FextTableView::applyChoice(int first, int last)
{
    if (!m_choice_waits || !m_message_model || !selectionModel() || first > last) return;
    QItemSelection selection;
    const int right{m_message_model->columnCount() - 1};
    for (const std::pair<FextItemKey, FextItemKey>& range : m_choice.ranges) {
        const std::pair<int, int> rows{m_message_model->rowsBetween(range.first, range.second)};
        const int top{std::max(rows.first, first)};
        const int bottom{std::min(rows.second, last)};
        if (top <= bottom) selection.append(QItemSelectionRange(m_message_model->index(top, 0), m_message_model->index(bottom, right)));
    }
    m_applying_choice = true;
    if (!selection.isEmpty()) selectionModel()->select(selection, QItemSelectionModel::Select | QItemSelectionModel::Rows);
    const int row{m_choice.has_current ? m_message_model->rowOfItem(m_choice.current) : -1};
    if (row >= first && row <= last && currentIndex().row() != row) {
        // Made current without scrolling to it: the place on the screen is restorePlace's.
        const bool scrolls{hasAutoScroll()};
        setAutoScroll(false);
        const int column{std::max(0, std::min(m_choice.current_column, right))};
        selectionModel()->setCurrentIndex(m_message_model->index(row, column), QItemSelectionModel::NoUpdate);
        setAutoScroll(scrolls);
    }
    m_applying_choice = false;
}

void FextTableView::noteAnchor()
{
    // A place that waits for its row is kept: so an empty list (its rows went, and noted the place as they went) is
    // never taken for one that shows its newest end.
    if (m_anchor_pending || !m_message_model) return;
    m_anchor_pending = true;
    const QScrollBar* const bar{verticalScrollBar()};
    m_follow_newest = m_follow_setting && m_message_model->reachesNewestEnd() && bar->value() >= bar->maximum();
    const int row{rowAt(0)};
    m_anchor = m_message_model->anchorAt(row);
    m_anchor_offset = row >= 0 ? rowViewportPosition(row) : 0;
}

void FextTableView::updateGeometries()
{
    fext::Guard(fext::GuardPlace::LIST_VIEW, [&] {
        // The screen showed the newest end and the view only changes its size (a banner came or went above it): it
        // keeps showing the newest end.
        QScrollBar* const scroll{verticalScrollBar()};
        const bool at_newest_end{m_follow_setting && m_message_model && m_message_model->reachesNewestEnd() && scroll->maximum() > 0 &&
                                 scroll->value() >= scroll->maximum()};
        QTableView::updateGeometries();
        if (!m_anchor_pending && at_newest_end) scroll->setValue(scroll->maximum());
        if (!m_anchor_pending || !m_message_model) return;
        // The place waits for its row: the list may be read anew (emptied first) and grow back in slices.
        QScrollBar* const bar{verticalScrollBar()};
        if (m_follow_newest) {
            if (m_message_model->rowCount() == 0) return;
            m_anchor_pending = false;
            bar->setValue(bar->maximum());
            return;
        }
        const int row{m_message_model->placeRow(m_anchor)};
        if (row < 0) return;
        m_anchor_pending = false;
        bar->setValue(verticalHeader()->sectionPosition(row) - m_anchor_offset);
    });
}

void FextTableView::moveCurrentPast(int first, int last)
{
    const QModelIndex current{currentIndex()};
    if (!current.isValid() || current.row() < first || current.row() > last) return;
    // The row after the hidden ones, or the one before them at the end of the list, so that Delete, Delete hides a
    // run of messages. It is made current before the rows go: the selection model then leaves it as it is.
    const int next{last + 1 < model()->rowCount() ? last + 1 : first - 1};
    if (next < 0) return;
    selectionModel()->setCurrentIndex(model()->index(next, current.column()), QItemSelectionModel::ClearAndSelect | QItemSelectionModel::Rows);
}

void FextTableView::moveCurrentPastHidden(const FextRowSource& rows)
{
    const QModelIndex current{currentIndex()};
    if (!current.isValid()) return;
    const int next{rows.rowAfterHidden(current.row())};
    if (next == current.row() || next < 0) return;
    selectionModel()->setCurrentIndex(model()->index(next, current.column()), QItemSelectionModel::ClearAndSelect | QItemSelectionModel::Rows);
}

bool FextTableView::allRowsSelected() const
{
    const QItemSelection selection{selectionModel() ? selectionModel()->selection() : QItemSelection{}};
    const int rows{model() ? model()->rowCount() : 0};
    return rows > 0 && selection.size() == 1 && selection[0].top() == 0 && selection[0].bottom() == rows - 1;
}

void FextTableView::takeRowsChange()
{
    // Qt keeps spans by row number, and the rows moved: they are made anew (a pass over the model's window).
    if (m_span_rows) {
        clearSpans();
        for (const int row : m_message_model->spanRowNumbers()) updateSpans(row, row);
    }
    // Qt keeps a selection of every row (of more than a thousand cells) by its first and last row only, which a
    // change that takes either out loses: the rows that stay are all selected again.
    const int rows{m_message_model->rowCount()};
    if (m_all_selected && rows > 0) {
        selectionModel()->select(QItemSelection(m_message_model->index(0, 0), m_message_model->index(rows - 1, m_message_model->columnCount() - 1)),
                                 QItemSelectionModel::ClearAndSelect | QItemSelectionModel::Rows);
    }
    m_all_selected = false;
    // Rows shown again in place: chosen as the choice that waits says (a row within a selected range).
    const std::vector<int>& inserted{m_message_model->rowsChange().inserted};
    for (size_t i = 0; i < inserted.size();) {
        size_t j{i + 1};
        while (j < inserted.size() && inserted[j] == inserted[j - 1] + 1) ++j;
        applyChoice(inserted[i], inserted[j - 1]);
        i = j;
    }
    layOutNow();
    m_model_changing = false;
}

void FextTableView::keyboardSearch(const QString& search)
{
    // Deliberately nothing: see the class comment.
}

void FextTableView::setRowHeight(RowHeight height)
{
    m_row_height = height;
    if (m_row_height) verticalHeader()->setDefaultSectionSize(m_row_height(font()));
}

void FextTableView::changeEvent(QEvent* event)
{
    fext::Guard(fext::GuardPlace::LIST_VIEW, [&] {
        QTableView::changeEvent(event);
        // A larger font (the user's, or the system's) makes every row higher at once; rows of one height keep the
        // header from holding a size per row.
        if (event->type() == QEvent::FontChange && m_row_height) verticalHeader()->setDefaultSectionSize(m_row_height(font()));
    });
}

void FextTableView::updateSpans(int first, int last)
{
    if (!m_message_model || !m_span_rows) return;
    for (int row = std::max(0, first); row <= last; ++row) {
        const int column{m_message_model->spanColumn(row)};
        if (column >= 0) {
            if (columnSpan(row, column) != FextMessageModel::COLUMN_COUNT - column) setSpan(row, column, 1, FextMessageModel::COLUMN_COUNT - column);
        } else if (columnSpan(row, FextMessageModel::PAID_BY_COLUMN) > 1) {
            // A failed read that was read again: its cells are its own again.
            setSpan(row, FextMessageModel::PAID_BY_COLUMN, 1, 1);
        }
    }
}

void FextTableView::keyPressEvent(QKeyEvent* event)
{
    fext::Guard(fext::GuardPlace::LIST_VIEW, [&] {
        const QModelIndex current{currentIndex()};
        // Esc lets go of the selected rows; the current row stays.
        if (event->key() == Qt::Key_Escape && event->modifiers() == Qt::NoModifier && selectionModel() && selectionModel()->hasSelection()) {
            clearSelection();
            event->accept();
            return;
        }
        if (event == QKeySequence::Copy && current.isValid() && current.column() == FextMessageModel::PAID_BY_COLUMN) {
            // The whole address (or the payer's kind), as plain text.
            fext::CopyToClipboard(current.data(FextMessageModel::PaidByRole).toString());
            event->accept();
            return;
        }
        QTableView::keyPressEvent(event);
    });
}

void FextTableView::paintEvent(QPaintEvent* event)
{
    fext::Guard(fext::GuardPlace::LIST_VIEW, [&] {
        QTableView::paintEvent(event);
        const QModelIndex current{currentIndex()};
        if (!hasFocus() || !current.isValid()) return;
        const int y{rowViewportPosition(current.row())};
        if (y < -rowHeight(current.row()) || y > viewport()->height()) return;
        QStyleOptionFocusRect focus;
        focus.initFrom(this);
        focus.rect = QRect(0, y, viewport()->width(), rowHeight(current.row()));
        focus.state |= QStyle::State_KeyboardFocusChange;
        focus.backgroundColor = palette().color(selectionModel()->isRowSelected(current.row(), QModelIndex()) ? QPalette::Highlight : QPalette::Base);
        QPainter painter(viewport());
        style()->drawPrimitive(QStyle::PE_FrameFocusRect, &focus, &painter, this);
    });
}
