// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QT_FEXT_FEXTMESSAGEDETAILS_H
#define BITCOIN_QT_FEXT_FEXTMESSAGEDETAILS_H

#include <amount.h>
#include <fext/text.h>
#include <interfaces/opreturn.h>
#include <opreturn/format.h>
#include <qt/fext/displaytext.h>
#include <uint256.h>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

#include <QMetaType>
#include <QString>

/**
 * What the tab reads for one message rather than for the list: where the message is now, its whole text and bytes
 * for the details window (fextmessagedialog.h), and what a copy action copies. Each function is one operation of
 * the index's interface, run on a worker thread (fextworker.h): it takes one snapshot of the unconfirmed list and
 * then one of the index, makes every read with them, and reads again with new ones when the removal counter moved
 * meanwhile, at most fext::STALE_TRIES times. When it moved under every try, nothing that was read counts: the result
 * is READ_FAILED (nothing read, nothing to copy), and a window keeps what it shows, says that the message could not
 * be read now and asks again at the index's next notification. The decoding and the display rules run on the worker
 * too, so the GUI thread only receives finished display text.
 *
 * A message is named by its transaction and output (FextMessageId), which stay the same wherever it goes: from the
 * unconfirmed list into a block, out of a block that leaves the chain, into another block. The window also gives
 * the key it last saw the message at, which spares a look-up while the message stays there.
 *
 * Costs. A message's script is at most MAX_OUTPUT_SCRIPT_SIZE bytes (about 1 MB), read in the index's pieces; its
 * decoding and the display mapping are linear in it. What a window keeps is bounded by the display limits below and
 * the script: at most about 5 MB for the largest message.
 */
namespace fext {
//! The code points of a message's text the details window shows and Copy text copies: 256 Ki.
static constexpr size_t DETAILS_TEXT_CODE_POINTS{262144};
//! The bytes of a message the hex view shows: 256 KiB, 16,384 lines.
static constexpr size_t DETAILS_HEX_BYTES{262144};
//! A line of a text view longer than this many code points is cut into blocks of at most this many (DisplayBlock).
static constexpr size_t DISPLAY_BLOCK_CODE_POINTS{2048};
//! How long a read waits for the index's thread for unconfirmed outputs to hand it an unconfirmed transaction, once:
//! no answer in time is READ_FAILED at once, never another wait, since one worker reads for every window and copy.
//! The thread answers within MEMPOOL_INTERVAL (a quarter of a second), unless it is busy looking up the coins of many
//! transactions; a window whose read got no answer asks again at the next notification.
static constexpr std::chrono::seconds MEMPOOL_ANSWER_WAIT{2};
//! How often work that waits for such an answer looks whether it is told to stop.
static constexpr std::chrono::milliseconds STOP_LOOK_INTERVAL{50};
//! The inputs, and the outputs, the transaction view lists at most; a count says how many more there are.
static constexpr size_t TX_TABLE_ROWS{10000};
//! The script bytes of each OP_RETURN output read for the transaction view: its table shows the first characters
//! only (the details window reads a message whole).
static constexpr size_t TX_ROW_SCRIPT{4096};
//! The bytes of the long scripts of spent coins read for the transaction view, in all. A script longer than
//! SPENT_SCRIPT_INLINE_SIZE has no address; past this budget its bytes are left out, and only its size is shown.
static constexpr size_t TX_SPENT_SCRIPTS{256 * 1024};
//! The code points of a message the transaction view's table shows.
static constexpr size_t TX_MESSAGE_CODE_POINTS{64};
} // namespace fext

//! A message: its transaction and output, and the row it was last seen at.
struct FextMessageId {
    uint256 txid;
    uint32_t vout{0};
    //! The message was last seen confirmed, as the row at `key`.
    bool confirmed{false};
    opreturn::RowKey key;
};
Q_DECLARE_METATYPE(FextMessageId)

//! Where a message is now.
struct FextMessageStatus {
    enum class Where : uint8_t {
        CONFIRMED,      //!< a row of the index: `key`, in the block at `height`
        CONFIRMING,     //!< unconfirmed, in a block of the chain (`height`) that the index has not written yet
        UNCONFIRMED,    //!< in this node's mempool
        REORGANISED,    //!< was confirmed, and its block left the main chain: in neither list now
        TRIMMED,        //!< was confirmed below the index's floor: removed to keep the index under its size limit
        NOT_SHOWN,      //!< the index (or the unconfirmed list) shows nothing where it was: off, rebuilt, not read yet
        LEFT_MEMPOOL,   //!< was unconfirmed, and is in neither list now
        MINED_NOT_READ, //!< was unconfirmed; a block holds it, which the index has not written
        READ_FAILED,    //!< a read of the index's files failed: nothing is known
    };
    Where where{Where::READ_FAILED};
    opreturn::RowKey key;     //!< CONFIRMED
    int32_t height{-1};       //!< CONFIRMED, CONFIRMING
    int32_t confirmations{0}; //!< CONFIRMED: the blocks from its block to the index's tip, its own included
    uint256 block_hash;       //!< CONFIRMED, CONFIRMING
    int64_t block_time{0};    //!< CONFIRMED
    uint32_t block_txs{0};    //!< CONFIRMED: the transactions of its block
    uint32_t txpos{0};        //!< CONFIRMED: the transaction's position in its block
    int64_t first_seen{0};    //!< UNCONFIRMED, CONFIRMING: when this node first saw the transaction
    //! When found: the transaction's facts as they stand now (who paid and the fee become known after a message
    //! is first seen), with the payer's address, empty when it has none.
    opreturn::TxBrief tx;
    QString paid_by_address;

    //! The message was found (confirmed, confirming or unconfirmed).
    bool Found() const { return where == Where::CONFIRMED || where == Where::CONFIRMING || where == Where::UNCONFIRMED; }
};

//! The message as the details window shows it.
struct FextMessageDetails {
    FextMessageStatus status;
    //! The message was found and its script read whole; otherwise only `status` says anything.
    bool read{false};
    uint256 txid;
    uint32_t vout{0};
    uint16_t flags{0};       //!< opreturn::RowFlag bits of the script
    CAmount value{0};        //!< burned with the output
    uint32_t script_size{0}; //!< bytes of the whole script
    uint32_t data_size{0};   //!< bytes of the message
    size_t pushes{0};        //!< the data pushes of a push-only script
    //! The transaction's facts: who paid, the fee, its size, its inputs, outputs and rows.
    opreturn::TxBrief tx;
    //! The address of the coin that paid (tx.paid_by), for a SCRIPT payer with one; empty otherwise.
    QString paid_by_address;
    fext::DisplayText paid_by;
    //! The first DETAILS_TEXT_CODE_POINTS code points of the text, on several lines, as display blocks.
    std::vector<fext::DisplayBlock> text;
    bool text_cut{false};
    //! The code points the blocks hold (line breaks included).
    size_t text_code_points{0};
    //! What the display rules replaced in the whole text.
    fext::DisplayCounts counts;
    //! The first DETAILS_HEX_BYTES bytes, as the lines of the hex view.
    std::vector<fext::DisplayBlock> hex;
    bool hex_cut{false};
    //! The whole script, for Copy as hex.
    std::vector<unsigned char> script;
};

using FextMessageDetailsPtr = std::shared_ptr<const FextMessageDetails>;
using FextMessageStatusPtr = std::shared_ptr<const FextMessageStatus>;
Q_DECLARE_METATYPE(FextMessageDetailsPtr)
Q_DECLARE_METATYPE(FextMessageStatusPtr)

//! What a copy action copies of a message.
enum class FextCopyKind : uint8_t {
    TEXT,        //!< its text on several lines, as the details window shows it
    MESSAGE_HEX, //!< its bytes in hexadecimal
    SCRIPT_HEX,  //!< the whole script in hexadecimal
};

//! What work read for a copy action.
struct FextCopyResult {
    uint64_t ticket{0};
    //! The message was read; otherwise nothing is copied.
    bool read{false};
    QString text;
};
using FextCopyResultPtr = std::shared_ptr<const FextCopyResult>;
Q_DECLARE_METATYPE(FextCopyResultPtr)

//! What work read for a row of the table that shows its message on several lines (fextexpandedrows.h).
struct FextMessageText {
    uint64_t ticket{0};
    //! The message was read; otherwise `text` says nothing.
    bool read{false};
    //! The beginning of the text, a block per line, and whether anything was left out.
    std::vector<fext::DisplayBlock> text;
    bool cut{false};
};
using FextMessageTextPtr = std::shared_ptr<const FextMessageText>;
Q_DECLARE_METATYPE(FextMessageTextPtr)

//! An input of a transaction as its view shows it.
struct FextTxInput {
    COutPoint prevout;
    //! What is known of the coin it spends: KNOWN, PENDING (being looked up), UNAVAILABLE, or NONE (a coinbase).
    opreturn::SpentState state{opreturn::SpentState::PENDING};
    // The coin, when KNOWN:
    CAmount value{0};
    uint32_t coin_height{0};
    bool coinbase_coin{false};
    bool pegout_coin{false};
    //! The coin's script, or empty when it was longer than the view reads (script_size tells its size).
    std::vector<unsigned char> script;
    uint32_t script_size{0};
    //! The address of the coin's script; empty when it has none.
    QString address;
    //! The coin has the script of the coin input 0 spends (input 0 itself excluded). Never in a HogEx, whose input 0
    //! spends the coins inside MWEB and pays for nothing.
    bool same_as_first{false};
};

//! An output of a transaction as its view shows it.
struct FextTxOutput {
    enum class Kind : uint8_t {
        THIS_MESSAGE,       //!< the message the view was opened for
        MESSAGE,            //!< another OP_RETURN output of the transaction
        PAYMENT,            //!< pays a script: a payment or change, which the index cannot tell apart
        WITNESS_COMMITMENT, //!< the coinbase's commitment to the block's witnesses, not a message
        PEGIN,              //!< moves coins into MWEB
        UNSPENDABLE,        //!< a script that can never be spent and is not a message
        MWEB_COINS,         //!< a HogEx's output that holds the coins inside MWEB (its HogAddr): no payment
    };
    Kind kind{Kind::PAYMENT};
    CAmount value{0};
    //! The script, whole, or for an OP_RETURN output its first bytes (TX_ROW_SCRIPT); script_size is the whole's.
    std::vector<unsigned char> script;
    uint32_t script_size{0};
    //! PAYMENT: the address, or empty for a script without one.
    QString address;
    //! THIS_MESSAGE and MESSAGE: the first TX_MESSAGE_CODE_POINTS code points of the message on one line.
    fext::DisplayText text;
    //! PAYMENT: it pays the script of the coin that input 0 spends, as change back to the payer does.
    bool back_to_first{false};
    //! THIS_MESSAGE and MESSAGE: an OP_RETURN output after the transaction's first one (not standard).
    bool another_opreturn{false};
};

//! A transaction as its view shows it.
struct FextTransactionDetails {
    //! Where the transaction is (by the message the view was opened for).
    FextMessageStatus status;
    //! The transaction was found and read; otherwise only `status` says anything.
    bool read{false};
    uint256 txid;
    uint32_t version{0}; //!< as the consensus rules read it
    uint32_t locktime{0};
    uint32_t size{0};
    uint32_t vsize{0};
    uint32_t weight{0};
    uint32_t tx_flags{0}; //!< opreturn::TxFlag bits
    CAmount fee{-1};      //!< -1: not known
    uint32_t n_pegin{0};
    uint32_t n_pegout{0};
    uint32_t n_kernel{0};
    //! The first TX_TABLE_ROWS inputs and outputs, and how many there are.
    std::vector<FextTxInput> inputs;
    size_t inputs_total{0};
    std::vector<FextTxOutput> outputs;
    size_t outputs_total{0};
    //! The value of the coins the inputs spend, when every one is known; -1 otherwise.
    CAmount in_total{-1};
    //! The value of all outputs.
    CAmount out_total{0};
    //! The OP_RETURN outputs of the transaction.
    size_t opreturn_outputs{0};
    //! A coinbase's scriptSig, which its miner chose: shown as bytes, never decoded as text.
    std::vector<unsigned char> coinbase_script_sig;
};
using FextTransactionDetailsPtr = std::shared_ptr<const FextTransactionDetails>;
Q_DECLARE_METATYPE(FextTransactionDetailsPtr)

namespace fext {

//! Registers the types the windows' work posts to the GUI thread. Any thread; may run often.
void RegisterDetailsMetaTypes();

//! Where the message is now, with its block's facts when it is confirmed. One operation (see the top of this file).
FextMessageStatus ReadMessageStatus(interfaces::OpReturnRecord& record, const FextMessageId& id, const std::atomic<bool>& stop);

//! The message, wherever it is now, for the details window. One operation.
FextMessageDetails ReadMessageDetails(interfaces::OpReturnRecord& record, const FextMessageId& id, const std::atomic<bool>& stop);

//! What a copy action copies of the message: its text (at most DETAILS_TEXT_CODE_POINTS code points), or its
//! bytes or its whole script in hexadecimal. One operation.
FextCopyResult ReadMessageForCopy(interfaces::OpReturnRecord& record, const FextMessageId& id, FextCopyKind kind, const std::atomic<bool>& stop);

//! The first `max_code_points` code points of the message's text, on several lines. One operation.
FextMessageText ReadMessageText(interfaces::OpReturnRecord& record, const FextMessageId& id, size_t max_code_points, const std::atomic<bool>& stop);

/**
 * The transaction of the message, wherever it is now, for the transaction view: its facts, its inputs with the
 * coins they spend as far as the index or the mempool knows them, and its outputs. One operation. Costs the reads
 * of the transaction's record (at most about three times the transaction's size) and of its block; the view keeps
 * at most TX_TABLE_ROWS inputs and outputs, about 40 bytes and a script each.
 */
FextTransactionDetails ReadTransactionDetails(interfaces::OpReturnRecord& record, const FextMessageId& id, const std::atomic<bool>& stop);

/**
 * The whole script of an unconfirmed output whose head is all that the unconfirmed list keeps: the index's thread for
 * unconfirmed outputs takes its transaction from the mempool. Waits once, at most MEMPOOL_ANSWER_WAIT, and stops
 * waiting when `stop` is set. FOUND with the script; NOT_FOUND when the mempool no longer holds the transaction;
 * FAILED when no answer came in time (or work was told to stop).
 */
opreturn::ReadResult ReadUnconfirmedScript(interfaces::OpReturnRecord& record, const uint256& txid, uint32_t vout, size_t script_size,
                                           const std::atomic<bool>& stop, std::vector<unsigned char>& script);

//! The text that blocks make: their texts, with a line feed between two of them except before a continuation.
QString JoinedText(const std::vector<DisplayBlock>& blocks);

//! The message's bytes of an OP_RETURN script.
std::vector<unsigned char> MessageBytes(const std::vector<unsigned char>& script);

} // namespace fext

#endif // BITCOIN_QT_FEXT_FEXTMESSAGEDETAILS_H
