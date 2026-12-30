// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <qt/fext/fextmessagedetails.h>

#include <interfaces/handler.h>
#include <opreturn/script.h>
#include <qt/fext/fextloader.h>
#include <script/standard.h>
#include <sync.h>

#include <condition_variable>
#include <utility>

namespace {

using opreturn::ReadResult;
using Where = FextMessageStatus::Where;

const char* const DETAILS_TYPE{"FextMessageDetailsPtr"};
const char* const STATUS_TYPE{"FextMessageStatusPtr"};
const char* const COPY_TYPE{"FextCopyResultPtr"};
const char* const TEXT_TYPE{"FextMessageTextPtr"};
const char* const TRANSACTION_TYPE{"FextTransactionDetailsPtr"};

//! Where work found a message, with what it read of it there.
struct Located {
    FextMessageStatus status;
    //! CONFIRMED: the row, with the head of its script.
    opreturn::RowView row;
    //! UNCONFIRMED and CONFIRMING: the transaction's entry in the unconfirmed list, and the message's output in it.
    std::shared_ptr<const opreturn::MempoolEntry> entry;
    size_t output{0};
};

//! The facts of the block at the status's height, for a confirmed message. False when its read failed.
bool ReadBlockFacts(interfaces::OpReturnRecord& record, const opreturn::VisibilityRef& visibility, FextMessageStatus& status)
{
    opreturn::BlockView block;
    if (record.readBlock(status.height, block, visibility) != ReadResult::FOUND) return false;
    status.block_hash = block.hash;
    status.block_time = block.time;
    status.block_txs = block.ntx;
    status.confirmations = visibility->live_tip - status.height + 1;
    return true;
}

//! The message as the row at `key`, when the row is the message's.
bool FoundAt(const opreturn::RowView& row, const FextMessageId& id)
{
    return row.tx.txid == id.txid && row.vout == id.vout;
}

void SetConfirmed(Located& found, const opreturn::RowView& row)
{
    found.status.where = Where::CONFIRMED;
    found.status.key = row.key;
    found.status.height = row.key.height;
    found.status.txpos = row.txpos;
    found.row = row;
}

/**
 * Where the message is, read with the two snapshots: the row the window knows, the index's other rows (a block that
 * came after a reorganisation, or the block that confirmed an unconfirmed message), then the unconfirmed list. The
 * index is asked before the list: a transaction that a block took is shown from the list only while the index does
 * not hold it (the order of the interface). Costs at most four reads.
 */
Located Locate(interfaces::OpReturnRecord& record, const FextMessageId& id, const opreturn::MempoolSnapshotRef& mempool,
               const opreturn::VisibilityRef& visibility, const std::atomic<bool>& stop)
{
    Located found;
    if (id.confirmed) {
        opreturn::RowView row;
        const ReadResult read{record.readRow(id.key, row, visibility)};
        if (read == ReadResult::FAILED) return found;
        if (read == ReadResult::FOUND && FoundAt(row, id)) {
            SetConfirmed(found, row);
            return found;
        }
    }
    if (stop.load()) return found;
    opreturn::TxKey tx_key;
    const ReadResult find{record.findTransaction(id.txid, tx_key, visibility)};
    if (find == ReadResult::FAILED) return found;
    if (find == ReadResult::FOUND) {
        // The row number of the message's output: the transaction's record knows it. Its scripts are not needed.
        // The index keeps a record for every transaction with rows, so a record or a row not found here was
        // removed after the look-up, and nothing is known until the next read (the window keeps what it shows).
        opreturn::TxView view;
        if (record.readTransaction(tx_key, 0, 0, view, visibility) != ReadResult::FOUND) return found;
        if (id.vout >= view.vout.size() || !view.vout[id.vout].is_row) return found;
        opreturn::RowView row;
        if (record.readRow({tx_key.height, view.vout[id.vout].row_n}, row, visibility) != ReadResult::FOUND || !FoundAt(row, id)) return found;
        SetConfirmed(found, row);
        return found;
    }
    if (mempool) {
        for (const std::shared_ptr<const opreturn::MempoolEntry>& entry : mempool->entries) {
            if (entry->tx.txid != id.txid) continue;
            for (size_t i = 0; i < entry->outputs.size(); ++i) {
                if (entry->outputs[i].vout != id.vout) continue;
                found.status.where = entry->confirming ? Where::CONFIRMING : Where::UNCONFIRMED;
                found.status.first_seen = entry->first_seen;
                found.status.height = entry->confirming ? entry->confirming_height : -1;
                found.status.block_hash = entry->confirming ? entry->confirming_hash : uint256();
                found.entry = entry;
                found.output = i;
                return found;
            }
        }
    }
    // In neither list: why, from where the window last saw it.
    if (id.confirmed) {
        if (visibility->live_tip < 0 || !visibility->coverage || visibility->coverage->empty()) {
            found.status.where = Where::NOT_SHOWN;
        } else if (id.key.height < visibility->floor) {
            found.status.where = Where::TRIMMED;
        } else if (!visibility->IsVisible(id.key.height)) {
            found.status.where = Where::NOT_SHOWN;
        } else {
            found.status.where = Where::REORGANISED;
        }
        return found;
    }
    found.status.where = mempool ? Where::LEFT_MEMPOOL : Where::NOT_SHOWN;
    if (mempool && mempool->removals) {
        // The latest removal of the transaction says whether a block took it.
        for (auto it = mempool->removals->rbegin(); it != mempool->removals->rend(); ++it) {
            if (it->txid != id.txid) continue;
            if (it->reason == opreturn::MempoolRemovalReason::MINED) found.status.where = Where::MINED_NOT_READ;
            break;
        }
    }
    return found;
}

//! Locate, and the block's facts of a confirmed message.
Located LocateWithBlock(interfaces::OpReturnRecord& record, const FextMessageId& id, const opreturn::MempoolSnapshotRef& mempool,
                        const opreturn::VisibilityRef& visibility, const std::atomic<bool>& stop)
{
    Located found{Locate(record, id, mempool, visibility, stop)};
    if (found.status.where == Where::CONFIRMED && !ReadBlockFacts(record, visibility, found.status)) found.status = FextMessageStatus{};
    return found;
}

/**
 * An unconfirmed transaction as the index's thread for unconfirmed outputs takes it from the mempool, with the scripts
 * of its OP_RETURN outputs up to `max_row_script` bytes and the long scripts of the coins it spends up to
 * `max_spent_script` bytes in all. Waits for the answer once, at most MEMPOOL_ANSWER_WAIT, and stops waiting when told
 * to stop (the request is then withdrawn). FOUND with the view; NOT_FOUND when the mempool no longer holds the
 * transaction; FAILED when no answer came in time or work was told to stop, which the caller does not ask again.
 */
ReadResult RequestUnconfirmed(interfaces::OpReturnRecord& record, const uint256& txid, size_t max_row_script, size_t max_spent_script,
                              const std::atomic<bool>& stop, opreturn::TxView& view)
{
    // The answer comes on the index's thread, which may call `done` after this function has given up waiting: what
    // it touches is shared.
    struct Answer {
        Mutex mutex;
        std::condition_variable done;
        bool answered GUARDED_BY(mutex){false};
        bool found GUARDED_BY(mutex){false};
        opreturn::TxView view GUARDED_BY(mutex);
    };
    const auto answer = std::make_shared<Answer>();
    const std::unique_ptr<interfaces::Handler> request{record.requestMempoolTransaction(txid, max_row_script, max_spent_script, [answer](bool found, opreturn::TxView answered) {
        {
            LOCK(answer->mutex);
            answer->answered = true;
            answer->found = found;
            answer->view = std::move(answered);
        }
        answer->done.notify_all();
    })};
    const auto deadline{std::chrono::steady_clock::now() + fext::MEMPOOL_ANSWER_WAIT};
    WAIT_LOCK(answer->mutex, lock);
    while (!answer->answered) {
        if (stop.load() || std::chrono::steady_clock::now() >= deadline) return ReadResult::FAILED;
        answer->done.wait_for(lock, fext::STOP_LOOK_INTERVAL);
    }
    if (!answer->found) return ReadResult::NOT_FOUND;
    view = std::move(answer->view);
    return ReadResult::FOUND;
}

//! The whole script of an unconfirmed output whose head is all the list keeps, as RequestUnconfirmed answers. An
//! answer without the output's whole script cannot come for the transaction the list showed: FAILED.
ReadResult RequestUnconfirmedScript(interfaces::OpReturnRecord& record, const uint256& txid, uint32_t vout, size_t script_size,
                                    const std::atomic<bool>& stop, std::vector<unsigned char>& script)
{
    opreturn::TxView view;
    const ReadResult read{RequestUnconfirmed(record, txid, script_size, 0, stop, view)};
    if (read != ReadResult::FOUND) return read;
    if (vout >= view.vout.size() || view.vout[vout].script.size() != view.vout[vout].script_size) return ReadResult::FAILED;
    script.assign(view.vout[vout].script.begin(), view.vout[vout].script.end());
    return ReadResult::FOUND;
}

/**
 * The whole script of a message found by Locate: the head it read and the rest of a longer script, from the index's
 * pieces or, for an unconfirmed one, from the mempool. FAILED when a read failed or the mempool gave no answer in
 * time; NOT_FOUND when the message went meanwhile (the caller reads again with new snapshots).
 */
ReadResult ReadWholeScript(interfaces::OpReturnRecord& record, const Located& found, const FextMessageId& id,
                           const opreturn::VisibilityRef& visibility, const std::atomic<bool>& stop, std::vector<unsigned char>& script)
{
    if (found.status.where == Where::CONFIRMED) {
        script = found.row.script_prefix;
        if (found.row.script_size <= script.size()) return ReadResult::FOUND;
        std::vector<unsigned char> rest;
        const ReadResult read{record.readScript(found.row.key, script.size(), found.row.script_size - script.size(), rest, visibility)};
        if (read != ReadResult::FOUND) return read;
        script.insert(script.end(), rest.begin(), rest.end());
        return script.size() == found.row.script_size ? ReadResult::FOUND : ReadResult::FAILED;
    }
    const opreturn::MempoolOutput& output{found.entry->outputs[found.output]};
    script = output.script_prefix;
    if (output.script_size <= script.size()) return ReadResult::FOUND;
    return RequestUnconfirmedScript(record, id.txid, id.vout, output.script_size, stop, script);
}

//! The facts of the message that the row or the list's entry gives.
void SetFacts(const Located& found, FextMessageDetails& details)
{
    if (found.status.where == Where::CONFIRMED) {
        details.txid = found.row.tx.txid;
        details.vout = found.row.vout;
        details.flags = found.row.flags;
        details.value = found.row.value;
        details.script_size = found.row.script_size;
        details.data_size = found.row.data_size;
        details.tx = found.row.tx;
        return;
    }
    const opreturn::MempoolOutput& output{found.entry->outputs[found.output]};
    details.txid = found.entry->tx.txid;
    details.vout = output.vout;
    details.flags = output.flags;
    details.value = output.value;
    details.script_size = output.script_size;
    details.data_size = output.data_size;
    details.tx = found.entry->tx;
}

/**
 * Runs `attempt` with new snapshots (the unconfirmed list's first, the index's second) until the index removed no
 * rows while it read, at most STALE_TRIES times; `attempt` returns false when it must be made again for another
 * reason (the message went between two reads). Returns whether a try was confirmed. When none was (rows were removed
 * under every try, or work was told to stop), what the last try read is not the state of any snapshot (the
 * interface's rule): the caller uses none of it and answers READ_FAILED, as the list's loader gives up (fextloader.h).
 */
template <typename Attempt>
bool WithSnapshots(interfaces::OpReturnRecord& record, const std::atomic<bool>& stop, Attempt&& attempt)
{
    for (int tries = 0; tries < fext::STALE_TRIES && !stop.load(); ++tries) {
        const opreturn::MempoolSnapshotRef mempool{record.getMempoolSnapshot()};
        const opreturn::VisibilityRef visibility{record.getVisibility()};
        const bool done{attempt(mempool, visibility)};
        if (done && record.getRemovals() == visibility->removals) return true;
    }
    return false;
}

//! The address of a script, or an empty text for one without. Uses the chain's parameters: not after a stop.
QString AddressOf(const CScript& script)
{
    CTxDestination destination;
    return ExtractDestination(script, destination) ? fext::AddressText(destination) : QString{};
}

//! The first characters of an OP_RETURN output's message on one line, from the first bytes of its script.
fext::DisplayText MessagePreview(const opreturn::TxOutView& output)
{
    // A script read whole is parsed as it is; the first bytes of a longer one as the beginning of a push-only
    // script, which they show to be otherwise if they hold anything else.
    const opreturn::ParsedScript parsed{output.script.size() == output.script_size ?
                                            opreturn::ParseOpReturn(output.script, opreturn::PARSE_DATA) :
                                            opreturn::ParseOpReturnPrefix(output.script, opreturn::ROW_PUSH_ONLY, opreturn::PARSE_DATA)};
    std::vector<uint32_t> decoded;
    fext::DecodeUtf8(parsed.data, decoded);
    return fext::MakeDisplayText(fext::DisplayMap(decoded, fext::DisplayMode::ONE_LINE), fext::TX_MESSAGE_CODE_POINTS);
}

//! What the view shows of a transaction that work read: its facts, inputs and outputs.
void SetTransaction(const opreturn::TxView& view, const FextMessageId& id, FextTransactionDetails& details)
{
    details.txid = view.txid;
    details.version = static_cast<uint32_t>(view.version);
    details.locktime = view.locktime;
    details.size = view.size;
    details.vsize = view.vsize;
    details.weight = view.weight;
    details.tx_flags = view.tx_flags;
    details.fee = view.fee;
    details.n_pegin = view.n_pegin;
    details.n_pegout = view.n_pegout;
    details.n_kernel = view.n_kernel;
    details.inputs_total = view.vin.size();
    details.outputs_total = view.vout.size();
    if ((view.tx_flags & opreturn::TX_COINBASE) && !view.vin.empty()) {
        const CScript& script_sig{view.CoinbaseScriptSig()};
        details.coinbase_script_sig.assign(script_sig.begin(), script_sig.end());
    }
    // The script of the coin input 0 spends, when known: the payer, whom the notes compare the others with. A HogEx
    // has none: its input 0 spends the previous HogEx's output, which holds the coins inside MWEB.
    const bool hogex{(view.tx_flags & opreturn::TX_HOGEX) != 0};
    const CScript* first{nullptr};
    if (!hogex && !view.vin.empty() && view.vin[0].spent_state == opreturn::SpentState::KNOWN && view.vin[0].spent.out.scriptPubKey.size() == view.vin[0].spent_script_size) {
        first = &view.vin[0].spent.out.scriptPubKey;
    }
    CAmount in_total{0};
    bool all_known{!view.vin.empty()};
    for (size_t i = 0; i < view.vin.size(); ++i) {
        const opreturn::TxInView& in{view.vin[i]};
        if (in.spent_state == opreturn::SpentState::KNOWN) {
            in_total += in.spent.out.nValue;
        } else {
            all_known = false;
        }
        if (i >= fext::TX_TABLE_ROWS) continue;
        FextTxInput input;
        input.prevout = in.prevout;
        input.state = in.spent_state;
        if (in.spent_state == opreturn::SpentState::KNOWN) {
            const CScript& script{in.spent.out.scriptPubKey};
            input.value = in.spent.out.nValue;
            input.coin_height = in.spent.nHeight;
            input.coinbase_coin = in.spent.IsCoinBase();
            input.pegout_coin = in.spent.IsPegout();
            input.script_size = in.spent_script_size;
            // A long script past the read's budget comes without its bytes.
            if (script.size() == in.spent_script_size) {
                input.script.assign(script.begin(), script.end());
                input.address = AddressOf(script);
            }
            input.same_as_first = i > 0 && first && script.size() == in.spent_script_size && script == *first;
        }
        details.inputs.push_back(std::move(input));
    }
    details.in_total = all_known && MoneyRange(in_total) ? in_total : -1;
    const bool coinbase{(view.tx_flags & opreturn::TX_COINBASE) != 0};
    bool seen_opreturn{false};
    for (size_t i = 0; i < view.vout.size(); ++i) {
        const opreturn::TxOutView& out{view.vout[i]};
        details.out_total += out.value;
        if (out.is_row) ++details.opreturn_outputs;
        if (i >= fext::TX_TABLE_ROWS) continue;
        FextTxOutput output;
        output.value = out.value;
        output.script.assign(out.script.begin(), out.script.end());
        output.script_size = out.script_size;
        if (out.is_row) {
            output.kind = i == id.vout ? FextTxOutput::Kind::THIS_MESSAGE : FextTxOutput::Kind::MESSAGE;
            output.text = MessagePreview(out);
            output.another_opreturn = seen_opreturn;
            seen_opreturn = true;
        } else if (coinbase && opreturn::IsOpReturn(out.script)) {
            // The one OP_RETURN output of a coinbase that is no row is the witness commitment (the index records
            // every other OP_RETURN output as a row).
            output.kind = FextTxOutput::Kind::WITNESS_COMMITMENT;
        } else if (hogex && out.script.IsMWEBHogAddr(nullptr)) {
            // The HogEx's output that the next HogEx spends: MWEB's coins, which the outputs after it peg out of.
            output.kind = FextTxOutput::Kind::MWEB_COINS;
        } else if (out.script.IsMWEBPegin()) {
            output.kind = FextTxOutput::Kind::PEGIN;
        } else if (out.script.IsUnspendable()) {
            output.kind = FextTxOutput::Kind::UNSPENDABLE;
        } else {
            output.kind = FextTxOutput::Kind::PAYMENT;
            output.address = AddressOf(out.script);
            output.back_to_first = first && out.script == *first;
        }
        details.outputs.push_back(std::move(output));
    }
}

//! Reads the message's whole script, wherever the message is now. False: it was not found or not read, or no try was
//! confirmed. One operation.
bool ReadScriptAnywhere(interfaces::OpReturnRecord& record, const FextMessageId& id, const std::atomic<bool>& stop, std::vector<unsigned char>& script)
{
    bool found_whole{false};
    const bool confirmed{WithSnapshots(record, stop, [&](const opreturn::MempoolSnapshotRef& mempool, const opreturn::VisibilityRef& visibility) {
        found_whole = false;
        script.clear();
        // The block's facts are not needed: where the message is does not change what it says.
        const Located found{Locate(record, id, mempool, visibility, stop)};
        if (!found.status.Found()) return true;
        const ReadResult read{ReadWholeScript(record, found, id, visibility, stop, script)};
        if (read == ReadResult::NOT_FOUND) return false;
        found_whole = read == ReadResult::FOUND;
        return true;
    })};
    return confirmed && found_whole && !stop.load();
}

} // namespace

namespace fext {

void RegisterDetailsMetaTypes()
{
    qRegisterMetaType<FextMessageDetailsPtr>(DETAILS_TYPE);
    qRegisterMetaType<FextMessageStatusPtr>(STATUS_TYPE);
    qRegisterMetaType<FextCopyResultPtr>(COPY_TYPE);
    qRegisterMetaType<FextMessageTextPtr>(TEXT_TYPE);
    qRegisterMetaType<FextTransactionDetailsPtr>(TRANSACTION_TYPE);
}

FextMessageStatus ReadMessageStatus(interfaces::OpReturnRecord& record, const FextMessageId& id, const std::atomic<bool>& stop)
{
    FextMessageStatus status;
    const bool confirmed{WithSnapshots(record, stop, [&](const opreturn::MempoolSnapshotRef& mempool, const opreturn::VisibilityRef& visibility) {
        const Located found{LocateWithBlock(record, id, mempool, visibility, stop)};
        status = found.status;
        if (found.status.where == Where::CONFIRMED) status.tx = found.row.tx;
        if (found.entry) status.tx = found.entry->tx;
        return true;
    })};
    // No try was confirmed: where the message is, is not known.
    if (!confirmed) return FextMessageStatus{};
    // The address needs the chain's parameters: not after a stop (the program may be ending).
    if (status.Found() && !stop.load() && status.tx.paid_by_kind == opreturn::PaidByKind::SCRIPT) {
        CTxDestination destination;
        if (ExtractDestination(status.tx.paid_by, destination)) status.paid_by_address = AddressText(destination);
    }
    return status;
}

FextMessageDetails ReadMessageDetails(interfaces::OpReturnRecord& record, const FextMessageId& id, const std::atomic<bool>& stop)
{
    FextMessageDetails details;
    std::vector<unsigned char> script;
    const bool confirmed{WithSnapshots(record, stop, [&](const opreturn::MempoolSnapshotRef& mempool, const opreturn::VisibilityRef& visibility) {
        details = FextMessageDetails{};
        script.clear();
        const Located found{LocateWithBlock(record, id, mempool, visibility, stop)};
        details.status = found.status;
        if (!found.status.Found()) return true;
        const ReadResult read{ReadWholeScript(record, found, id, visibility, stop, script)};
        if (read == ReadResult::FAILED) {
            details.status = FextMessageStatus{};
            return true;
        }
        if (read != ReadResult::FOUND) return false;
        SetFacts(found, details);
        details.status.tx = details.tx;
        details.read = true;
        return true;
    })};
    // No try was confirmed: nothing of what was read counts. A worker that was told to stop makes nothing more: the
    // program may be ending (the address needs the chain's parameters).
    if (!confirmed || stop.load()) return FextMessageDetails{};
    if (!details.read) return details;
    if (details.tx.paid_by_kind == opreturn::PaidByKind::SCRIPT) {
        CTxDestination destination;
        if (ExtractDestination(details.tx.paid_by, destination)) {
            details.paid_by_address = AddressText(destination);
            details.paid_by = DataText(details.paid_by_address);
            details.status.paid_by_address = details.paid_by_address;
        }
    }
    const opreturn::ParsedScript parsed{opreturn::ParseOpReturn(script, opreturn::PARSE_DATA)};
    details.pushes = parsed.pushes;
    std::vector<uint32_t> decoded;
    DecodeUtf8(parsed.data, decoded);
    const Mapped mapped{DisplayMap(decoded, DisplayMode::MULTI_LINE)};
    details.counts = mapped.Counts();
    details.text = MakeDisplayBlocks(mapped, DETAILS_TEXT_CODE_POINTS, DISPLAY_BLOCK_CODE_POINTS, &details.text_cut);
    // The code points shown: each block's UTF-16 units but the second half of each pair, and the line breaks.
    for (size_t i = 0; i < details.text.size(); ++i) {
        if (i > 0 && !details.text[i].continuation) ++details.text_code_points;
        for (const QChar c : details.text[i].text.text()) details.text_code_points += c.isLowSurrogate() ? 0 : 1;
    }
    details.hex = MakeHexLines(parsed.data, DETAILS_HEX_BYTES, &details.hex_cut);
    details.script = std::move(script);
    return details;
}

FextMessageText ReadMessageText(interfaces::OpReturnRecord& record, const FextMessageId& id, size_t max_code_points, const std::atomic<bool>& stop)
{
    FextMessageText result;
    std::vector<unsigned char> script;
    result.read = ReadScriptAnywhere(record, id, stop, script);
    if (!result.read) return result;
    std::vector<uint32_t> decoded;
    DecodeUtf8(MessageBytes(script), decoded);
    // A line of the text is a block, however long it is.
    result.text = MakeDisplayBlocks(DisplayMap(decoded, DisplayMode::MULTI_LINE), max_code_points, max_code_points, &result.cut);
    return result;
}

FextCopyResult ReadMessageForCopy(interfaces::OpReturnRecord& record, const FextMessageId& id, FextCopyKind kind, const std::atomic<bool>& stop)
{
    FextCopyResult result;
    std::vector<unsigned char> script;
    result.read = ReadScriptAnywhere(record, id, stop, script);
    if (!result.read) return result;
    switch (kind) {
    case FextCopyKind::TEXT: {
        std::vector<uint32_t> decoded;
        DecodeUtf8(MessageBytes(script), decoded);
        result.text = JoinedText(MakeDisplayBlocks(DisplayMap(decoded, DisplayMode::MULTI_LINE), DETAILS_TEXT_CODE_POINTS, DISPLAY_BLOCK_CODE_POINTS));
        break;
    }
    case FextCopyKind::MESSAGE_HEX:
        result.text = HexText(MessageBytes(script));
        break;
    case FextCopyKind::SCRIPT_HEX:
        result.text = HexText(script);
        break;
    }
    return result;
}

FextTransactionDetails ReadTransactionDetails(interfaces::OpReturnRecord& record, const FextMessageId& id, const std::atomic<bool>& stop)
{
    FextTransactionDetails details;
    opreturn::TxView view;
    const bool confirmed{WithSnapshots(record, stop, [&](const opreturn::MempoolSnapshotRef& mempool, const opreturn::VisibilityRef& visibility) {
        details = FextTransactionDetails{};
        view = opreturn::TxView{};
        const Located found{LocateWithBlock(record, id, mempool, visibility, stop)};
        details.status = found.status;
        if (found.status.where == Where::CONFIRMED) {
            const ReadResult read{record.readTransaction({found.status.height, found.status.txpos}, TX_ROW_SCRIPT, TX_SPENT_SCRIPTS, view, visibility)};
            if (read == ReadResult::FAILED) details.status = FextMessageStatus{};
            // Not found with the snapshot that showed its row: the transaction went between the two reads.
            if (read == ReadResult::NOT_FOUND) return false;
            details.read = read == ReadResult::FOUND;
            return true;
        }
        if (!found.status.Found()) return true;
        // An unconfirmed transaction comes whole from the mempool. One that left it meanwhile is looked for again
        // with new snapshots (a block may hold it now); no answer in time is READ_FAILED at once, never another wait.
        const ReadResult read{RequestUnconfirmed(record, id.txid, TX_ROW_SCRIPT, TX_SPENT_SCRIPTS, stop, view)};
        if (read == ReadResult::NOT_FOUND) return false;
        if (read == ReadResult::FAILED) {
            details.status = FextMessageStatus{};
            return true;
        }
        details.read = true;
        return true;
    })};
    // No try was confirmed: nothing of what was read counts. A worker that was told to stop makes nothing more: the
    // addresses need the chain's parameters.
    if (!confirmed || stop.load()) return FextTransactionDetails{};
    if (!details.read) return details;
    SetTransaction(view, id, details);
    return details;
}

ReadResult ReadUnconfirmedScript(interfaces::OpReturnRecord& record, const uint256& txid, uint32_t vout, size_t script_size,
                                 const std::atomic<bool>& stop, std::vector<unsigned char>& script)
{
    return RequestUnconfirmedScript(record, txid, vout, script_size, stop, script);
}

QString JoinedText(const std::vector<DisplayBlock>& blocks)
{
    QString text;
    int size{0};
    for (const DisplayBlock& block : blocks) size += block.text.text().size() + 1;
    text.reserve(size);
    for (size_t i = 0; i < blocks.size(); ++i) {
        if (i > 0 && !blocks[i].continuation) text += QChar(QChar::LineFeed);
        text += blocks[i].text.text();
    }
    return text;
}

std::vector<unsigned char> MessageBytes(const std::vector<unsigned char>& script)
{
    return opreturn::ParseOpReturn(script, opreturn::PARSE_DATA).data;
}

} // namespace fext
