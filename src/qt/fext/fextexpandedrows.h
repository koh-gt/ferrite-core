// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QT_FEXT_FEXTEXPANDEDROWS_H
#define BITCOIN_QT_FEXT_FEXTEXPANDEDROWS_H

#include <qt/fext/fextmessagedetails.h>
#include <uint256.h>

#include <cstddef>
#include <cstdint>
#include <list>
#include <memory>
#include <vector>

#include <QFont>
#include <QModelIndex>
#include <QPersistentModelIndex>
#include <QPointF>
#include <QTextLayout>

class FextReply;

QT_BEGIN_NAMESPACE
class QColor;
class QPainter;
class QRect;
QT_END_NAMESPACE

/**
 * The rows of the table that the user expanded, so that they show their message on several lines in place of its
 * beginning on one. The table (fexttableview.h) holds them, asks for their texts and gives them their height; the
 * delegate of the message column (fextmessagedelegate.h) draws them.
 *
 * Bounds. At most MAX_ROWS rows are expanded at once: one more folds the one expanded first. A row shows at most
 * MAX_LINES lines of its message, of at most TEXT_CODE_POINTS code points, and under them a line of the program's own
 * that says there is more; the details window shows a message whole. So an expanded row stays a few hundred pixels
 * high and costs one short layout, whatever its message holds.
 *
 * A message is anyone's text: each of its lines is laid out alone, in a QTextLayout of its own with the direction of
 * its own first strong character, and never shares a layout with program text (as fextlinepainter.h draws one line).
 *
 * A row is known by its index, which follows it while the list changes, and by the message it had when the user
 * expanded it. A list read anew starts with every row folded.
 *
 * GUI thread only.
 */
class FextExpandedRows
{
public:
    static constexpr size_t MAX_ROWS{16};
    static constexpr int MAX_LINES{12};
    static constexpr size_t TEXT_CODE_POINTS{2000};

    struct Row {
        enum class State : uint8_t {
            READING, //!< its text is being read: the row looks as before
            SHOWN,   //!< its text is shown
            FAILED,  //!< its text could not be read: the row says so under its message's beginning
        };
        QPersistentModelIndex index;
        //! The message it shows.
        uint256 txid;
        uint32_t vout{0};
        //! The read of its text, and the reply that brings it, cleared when the row folds.
        uint64_t ticket{0};
        std::shared_ptr<FextReply> reply;
        State state{State::READING};
        std::vector<fext::DisplayBlock> text;
        bool cut{false};

        // How the text is laid out, for the font and the width below (layOut).
        struct Line {
            std::unique_ptr<QTextLayout> layout;
            qreal top{0};
        };
        std::vector<Line> lines;
        QFont font;
        int width{-1};
        //! The height of the text's lines, without the line of program text.
        qreal text_height{0};
        //! The message goes on after the lines shown.
        bool more{false};

        ~Row();
        //! Lays the text out for a font and a width, unless it is laid out for them already.
        void layOut(const QFont& new_font, int new_width);
        //! Whether a line of program text stands under the message.
        bool hasProgramLine() const { return state == State::FAILED || (state == State::SHOWN && more); }
        //! The row's height for a font and the width of its text, given the height of a row of one line.
        int height(const QFont& new_font, int new_width, int row_height);
        //! Draws the text's lines in `area`, the first where a row of one line `row_height` high has it, clipped to
        //! `area` and `clip`.
        void draw(QPainter& painter, const QColor& color, const QRect& area, const QRect& clip, int row_height);
    };

    bool empty() const { return m_rows.empty(); }
    size_t size() const { return m_rows.size(); }
    //! The rows, the one expanded first at the front.
    std::list<Row>& rows() { return m_rows; }
    //! The row `row` of the list if it is expanded, whatever its state; null otherwise.
    Row* find(int row);
    //! The row whose text is read with `ticket`, or null.
    Row* findTicket(uint64_t ticket);
    Row& add(const QModelIndex& index, const uint256& txid, uint32_t vout);
    void remove(const Row* row);
    //! Lets go of the rows that the list no longer holds.
    void dropGone();
    void clear() { m_rows.clear(); }

private:
    std::list<Row> m_rows;
};

#endif // BITCOIN_QT_FEXT_FEXTEXPANDEDROWS_H
