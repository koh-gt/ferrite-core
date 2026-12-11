// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <qt/fext/fexttableview.h>

#include <qt/fext/displaytext.h>
#include <qt/fext/safeconnect.h>

#include <algorithm>

#include <QEvent>
#include <QHeaderView>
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
    m_message_model = model;
    setModel(model);
    // Qt keeps spans by row number, also while the view has no model and its rows change unseen: they are made anew
    // from the model below.
    clearSpans();
    if (!model) return;
    const auto note = [this](const QModelIndex&, int, int) { noteAnchor(); };
    m_connections << fext::SafeConnect(model, &QAbstractItemModel::rowsAboutToBeInserted, this, fext::GuardPlace::LIST_VIEW, note);
    m_connections << fext::SafeConnect(model, &QAbstractItemModel::rowsAboutToBeRemoved, this, fext::GuardPlace::LIST_VIEW, note);
    // The rows are laid out at once after a change, so that the view has kept its place (the newest end, at first)
    // before anything paints: a paint at the old place would ask the model for the cells of rows that are not on the
    // screen. (Qt lays them out later, when its timer fires, and some platforms paint before that.)
    m_connections << fext::SafeConnect(model, &QAbstractItemModel::rowsInserted, this, fext::GuardPlace::LIST_VIEW,
                                       [this](const QModelIndex&, int first, int last) {
                                           updateSpans(first, last);
                                           layOutNow();
                                       });
    m_connections << fext::SafeConnect(model, &QAbstractItemModel::rowsRemoved, this, fext::GuardPlace::LIST_VIEW,
                                       [this](const QModelIndex&, int, int) { layOutNow(); });
    m_connections << fext::SafeConnect(model, &QAbstractItemModel::dataChanged, this, fext::GuardPlace::LIST_VIEW,
                                       [this](const QModelIndex& top_left, const QModelIndex& bottom_right) { updateSpans(top_left.row(), bottom_right.row()); });
    if (m_span_rows) {
        for (const int row : model->spanRowNumbers()) updateSpans(row, row);
    }
}

void FextTableView::layOutNow()
{
    executeDelayedItemsLayout();
}

FextTableView::Place FextTableView::place() const
{
    Place place;
    if (!m_message_model) return place;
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

void FextTableView::noteAnchor()
{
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
        m_anchor_pending = false;
        QScrollBar* const bar{verticalScrollBar()};
        if (m_follow_newest) {
            bar->setValue(bar->maximum());
            return;
        }
        const int row{m_message_model->rowOf(m_anchor)};
        if (row >= 0) bar->setValue(verticalHeader()->sectionPosition(row) - m_anchor_offset);
    });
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
