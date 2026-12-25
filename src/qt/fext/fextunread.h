// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QT_FEXT_FEXTUNREAD_H
#define BITCOIN_QT_FEXT_FEXTUNREAD_H

#include <uint256.h>

#include <cstddef>
#include <cstdint>
#include <set>
#include <utility>
#include <vector>

/**
 * The count of new messages that the FEXT tab's button shows ("FEXT (3)") while the FEXT page is not seen: another
 * tab is shown, or the window is minimised. The page starts it when it stops being seen (a page made hidden: from
 * its first read), and resets it when it is seen again and while the node is still catching up, whose blocks are not
 * new to the user; the list's model (fextmessagemodel.h) tells it of the messages it receives while it counts.
 *
 * What counts. A message counts once, by its transaction and output (txid and vout), whether it first arrives
 * unconfirmed or in a block, and only if the list shows it (it passes the list's filter). What the user has seen does
 * not count: at the start the counter takes the newest block height the list showed (or the node's tip, when that is
 * higher: the blocks of a node that has just caught up) and the unconfirmed messages it showed. So:
 *  - a message counted while unconfirmed is not counted again when its block arrives, nor when a reorganisation
 *    returns it to the unconfirmed list and another block takes it (the hand-over between the two lists);
 *  - an unconfirmed message seen before the page was hidden is not counted when its block arrives;
 *  - nor is a confirmed one of the newest the list read before (at most the 256 newest it holds the cells of, by
 *    their ids) when a reorganisation moves it into a block above the heights seen;
 *  - only messages at heights above every height counted so far, or seen, count as confirmed: older history read
 *    later (a backfill, a gap filled) is not new, and a block that replaces one at the same height in a
 *    reorganisation is not counted again (a message only the replacing block holds is then not counted: the count
 *    never counts one twice, but may miss one there). While a rule of the list needs to know who paid, or the fee, a
 *    message comes into the list later than its block, once the index has looked that up (fext::PassesRules): then
 *    every message at a height above those seen at the start counts when it comes, and its id keeps it from being
 *    counted twice;
 *  - a trim removes old heights only, and changes nothing.
 * The count stops at MAX_COUNT ("99+"). A message whose row the list received without its cells (the list reads the
 * cells of at most the 256 newest rows of a refresh) cannot be checked against the ones counted: then the count is
 * marked as cut short ("FEXT (12+)"). So it is when the list could not read the rows of a new height (it shows a
 * failed row there): read again later, their messages are below the heights counted and do not count.
 *
 * Costs: memory for the ids seen and counted, at most the unconfirmed rows the list shows (the bound of the index's
 * list, MEMPOOL_MAX_OUTPUTS + MEMPOOL_MAX_NEW_OUTPUTS, 5,024), the 256 newest confirmed rows read, and MAX_COUNT,
 * about 80 bytes each; time per message one look-up in them (logarithmic). GUI thread only.
 */
class FextUnreadCount
{
public:
    //! The count stops here; the button then shows "99+".
    static constexpr int MAX_COUNT{100};
    //! A message: its transaction and its output.
    using MessageId = std::pair<uint256, uint32_t>;

    /**
     * Starts counting from what the list showed: blocks up to `seen_tip` (-1: none) and the unconfirmed messages
     * `seen_unconfirmed`. The count is 0.
     */
    void start(int32_t seen_tip, const std::vector<MessageId>& seen_unconfirmed);
    //! Stops counting and forgets what it knew; the count is 0.
    void reset();
    bool counting() const { return m_counting; }

    //! The highest height the count has accounted for: confirmed rows above it are new.
    int32_t tip() const { return m_tip; }
    //! The highest height seen at the start: a confirmed row at or below it is never new.
    int32_t seenTip() const { return m_seen_tip; }
    /**
     * A confirmed row that may be new, with its message's id, or without (`id` null) when the list has no cells of
     * the row: one the list received above tip(), or above seenTip() while rows come later than their blocks.
     * Returns whether the count or its mark changed.
     */
    bool confirmedArrived(const MessageId* id);
    //! The list has every confirmed row up to `height`: rows at or below it are no longer new.
    void tipRead(int32_t height);
    //! An unconfirmed row the list received. Returns whether the count changed.
    bool unconfirmedArrived(const MessageId& id);

    int count() const { return m_count; }
    //! Whether some message could not be checked, so that the count may be short.
    bool cut() const { return m_cut; }

private:
    //! Counts a message not known yet. Returns whether it was new.
    bool add(const MessageId& id);

    bool m_counting{false};
    int32_t m_seen_tip{-1};
    int32_t m_tip{-1};
    std::set<MessageId> m_known;
    int m_count{0};
    bool m_cut{false};
};

#endif // BITCOIN_QT_FEXT_FEXTUNREAD_H
