// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <qt/fext/fexttableview.h>

#include <qt/fext/displaytext.h>
#include <qt/fext/safeconnect.h>

#include <algorithm>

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
}

void FextTableView::layOutNow()
{
    executeDelayedItemsLayout();
}

void FextTableView::noteAnchor()
{
    if (m_anchor_pending || !m_message_model) return;
    m_anchor_pending = true;
    const QScrollBar* const bar{verticalScrollBar()};
    m_follow_newest = m_message_model->reachesNewestEnd() && bar->value() >= bar->maximum();
    const int row{rowAt(0)};
    m_anchor = m_message_model->anchorAt(row);
    m_anchor_offset = row >= 0 ? rowViewportPosition(row) : 0;
}

void FextTableView::updateGeometries()
{
    fext::Guard(fext::GuardPlace::LIST_VIEW, [&] {
        QTableView::updateGeometries();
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

void FextTableView::updateSpans(int first, int last)
{
    if (!m_message_model) return;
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
