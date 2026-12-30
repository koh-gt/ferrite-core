// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <qt/fext/fextwalletpublisher.h>

#include <chain.h>
#include <fext/text.h>
#include <interfaces/chain.h>
#include <interfaces/node.h>
#include <interfaces/wallet.h>
#include <key_io.h>
#include <node/context.h>
#include <node/transaction.h>
#include <node/ui_interface.h>
#include <policy/feerate.h>
#include <policy/policy.h>
#include <qt/fext/fexttexts.h>
#include <qt/fext/safeconnect.h>
#include <qt/walletframe.h>
#include <qt/walletmodel.h>
#include <qt/walletmodeltransaction.h>
#include <script/standard.h>
#include <txmempool.h>
#include <util/error.h>
#include <util/system.h>
#include <util/translation.h>
#include <validation.h>
#include <validationinterface.h>
#include <wallet/coincontrol.h>
#include <wallet/wallet.h>

#include <algorithm>
#include <chrono>
#include <future>
#include <memory>
#include <set>
#include <string>

namespace {

using fext::PublishResult;
using fext::PublishState;

//! Room for the rest of a message's transaction, in virtual bytes: one input of the largest kind the wallet spends by
//! itself (148), one change output (34) and the transaction's own fields.
constexpr size_t REST_OF_TRANSACTION{250};

//! The virtual bytes a fee rate is given for (CFeeRate).
constexpr unsigned int RATE_BYTES{1000};

//! How long the window waits until the wallet knows a message that was sent. Mostly that takes no time.
constexpr std::chrono::seconds LONGEST_WAIT{1};

//! The script of a message's output.
CScript MessageScript(const std::vector<unsigned char>& message)
{
    return CScript() << OP_RETURN << message;
}

//! Whether a payment note obeys the same UTF-8, single-line and character rules as FextSendNote.
bool ValidNote(const std::vector<unsigned char>& note)
{
    std::vector<uint32_t> decoded;
    fext::DecodeUtf8(note, decoded);
    const std::string roundtrip{fext::EncodeUtf8(decoded)};
    if (roundtrip.size() != note.size() || !std::equal(note.begin(), note.end(), reinterpret_cast<const unsigned char*>(roundtrip.data()))) {
        return false;
    }
    for (const uint32_t c : decoded) {
        if ((c >= 0x09 && c <= 0x0D) || c == 0x85 || c == 0x2028 || c == 0x2029) return false;
    }
    const fext::Mapped shown{fext::DisplayMap(decoded, fext::DisplayMode::MULTI_LINE)};
    return !fext::IsBlank(shown) && shown.Counts().Total() == 0;
}

//! The longest message that this node relays, and that fits into a standard transaction.
size_t MaxMessageBytes()
{
    if (!fAcceptDatacarrier) return 0;
    // OP_RETURN and the opcode that pushes this many bytes, with their number.
    const auto script_size = [](size_t bytes) {
        return bytes + 1 + (bytes < OP_PUSHDATA1 ? 1 : bytes <= 0xff ? 2 : bytes <= 0xffff ? 3 : 5);
    };
    size_t bytes{std::min<size_t>(nMaxDatacarrierBytes, MAX_STANDARD_TX_WEIGHT / WITNESS_SCALE_FACTOR - REST_OF_TRANSACTION)};
    while (bytes > 0 && script_size(bytes) > nMaxDatacarrierBytes) --bytes;
    return bytes;
}

//! A text of the node or the wallet (an error, a label), through the display rules like any other.
fext::DisplayText NodeText(const std::string& text)
{
    std::vector<uint32_t> decoded;
    fext::DecodeUtf8(MakeUCharSpan(text), decoded);
    return fext::MakeDisplayText(fext::DisplayMap(decoded, fext::DisplayMode::ONE_LINE));
}

//! Whether the transaction holds the message's output once, without value, and otherwise pays only this wallet.
bool PaysOnlyFor(interfaces::Wallet& wallet, const CTransaction& tx, const CScript& message)
{
    if (tx.HasMWEBTx()) return false;
    int messages{0};
    for (size_t i = 0; i < tx.vout.size(); ++i) {
        if (tx.vout[i].scriptPubKey == message && tx.vout[i].nValue == 0) {
            ++messages;
        } else if (wallet.txoutIsMine(tx.GetOutput(i)) != ISMINE_SPENDABLE) {
            return false;
        }
    }
    return messages == 1;
}

//! The smallest confirmed coin of the wallet that is worth `amount` or more, of those that are not locked and not
//! MWEB coins. A null outpoint when there is none.
COutPoint SmallestCoin(interfaces::Wallet& wallet, CAmount amount)
{
    COutPoint smallest;
    CAmount value{0};
    for (const auto& group : wallet.listCoins()) {
        for (const auto& coin : group.second) {
            const OutputIndex& index{std::get<0>(coin)};
            const interfaces::WalletTxOut& out{std::get<1>(coin)};
            if (index.type() != typeid(COutPoint) || out.depth_in_main_chain < 1 || out.is_spent) continue;
            if (out.nValue < amount || (!smallest.IsNull() && out.nValue >= value) || wallet.isLockedCoin(index)) continue;
            smallest = boost::get<COutPoint>(index);
            value = out.nValue;
        }
    }
    return smallest;
}

//! About the virtual bytes that spending a coin of this script takes, as the wallet spends its own: with one key.
int64_t InputBytes(const CScript& script)
{
    int version;
    std::vector<unsigned char> program;
    if (script.IsWitnessProgram(version, program)) return 68;
    return script.IsPayToScriptHash() ? 91 : 148;
}

//! Whether each of these coins is one that the wallet would spend by itself: confirmed or its own change, neither spent
//! nor locked, and no MWEB coin.
bool AreFree(interfaces::Wallet& wallet, const std::vector<COutPoint>& coins)
{
    std::set<COutPoint> free;
    for (const auto& group : wallet.listCoins()) {
        for (const auto& coin : group.second) {
            const OutputIndex& index{std::get<0>(coin)};
            const interfaces::WalletTxOut& out{std::get<1>(coin)};
            if (index.type() != typeid(COutPoint) || out.depth_in_main_chain < 0 || out.is_spent || wallet.isLockedCoin(index)) continue;
            free.insert(boost::get<COutPoint>(index));
        }
    }
    return std::all_of(coins.begin(), coins.end(), [&](const COutPoint& coin) { return free.count(coin) > 0; });
}

//! The wallet can know of an unbroadcast spend, and the mempool can know of a spend before the wallet does.
bool Spent(interfaces::Wallet& wallet, const CTxMemPool& pool, const COutPoint& outpoint) EXCLUSIVE_LOCKS_REQUIRED(cs_main)
{
    const auto coin = wallet.getCoins({outpoint});
    return coin.empty() || coin[0].depth_in_main_chain < 0 || coin[0].is_spent || pool.isSpent(outpoint);
}

//! Whether the transaction spends these coins and no others.
bool Spends(const CTransaction& tx, const std::vector<COutPoint>& coins)
{
    std::set<COutPoint> spent;
    for (const CTxIn& input : tx.vin) spent.insert(input.prevout);
    return spent == std::set<COutPoint>(coins.begin(), coins.end());
}

//! The least fee for 1,000 virtual bytes that the wallet and this node take now. The wallet does not hold a rate that the
//! user chose to what the node's list of unconfirmed transactions asks while it is full.
CAmount LowestFeeRate(WalletModel& model)
{
    const CAmount required{model.wallet().getRequiredFee(RATE_BYTES, 0 /* mweb_weight */)};
    const NodeContext* const node{model.node().context()};
    return node && node->chain ? std::max(required, node->chain->mempoolMinFee().GetFeePerK()) : required;
}

//! Whether the wallet could not find enough coins to pay for a message, as txassembler.cpp says it.
bool LacksCoins(const bilingual_str& error)
{
    return error.original == "Insufficient funds" || error.original.rfind("This call cannot spend MWEB coins", 0) == 0;
}

//! Whether the wallet has MWEB coins, which never pay for a message.
bool HasMwebCoins(interfaces::Wallet& wallet)
{
    for (const auto& group : wallet.listCoins()) {
        for (const auto& coin : group.second) {
            if (std::get<0>(coin).type() != typeid(COutPoint)) return true;
        }
    }
    return false;
}

} // namespace

FextWalletPublisher::FextWalletPublisher(WalletFrame& frame) : m_frame(&frame) {}

FextWalletPublisher::~FextWalletPublisher() = default;

WalletModel* FextWalletPublisher::currentWallet() const
{
    return m_frame ? m_frame->currentWalletModel() : nullptr;
}

fext::PublishFacts FextWalletPublisher::FactsOf(WalletModel& model)
{
    fext::PublishFacts facts;
    facts.wallet = model.getDisplayName();
    facts.max_bytes = MaxMessageBytes();
    facts.state = model.wallet().privateKeysDisabled() ? PublishState::WATCH_ONLY :
                  facts.max_bytes == 0 ? PublishState::DATA_OFF :
                                         PublishState::READY;
    return facts;
}

fext::PublishFacts FextWalletPublisher::facts() const
{
    WalletModel* const model{currentWallet()};
    if (m_current != model) {
        m_current = model;
        ++m_wallet_id;
    }
    auto result = model ? FactsOf(*model) : fext::PublishFacts{};
    result.wallet_id = m_wallet_id;
    return result;
}

fext::FeeFacts FextWalletPublisher::feeFacts() const
{
    fext::FeeFacts facts;
    WalletModel* const model{currentWallet()};
    if (!model) return facts;
    interfaces::Wallet& wallet{model->wallet()};
    facts.wallet_rate = wallet.getMinimumFee(RATE_BYTES, 0 /* mweb_weight */, CCoinControl{}, nullptr, nullptr);
    facts.lowest_rate = LowestFeeRate(*model);
    facts.max_fee = wallet.getDefaultMaxTxFee();
    return facts;
}

fext::CoinFacts FextWalletPublisher::coinFacts() const
{
    fext::CoinFacts facts;
    WalletModel* const model{currentWallet()};
    if (!model) return facts;
    interfaces::Wallet& wallet{model->wallet()};
    facts.reuse_avoided = wallet.wallet()->IsWalletFlagSet(WALLET_FLAG_AVOID_REUSE);
    for (const auto& group : wallet.listCoins()) {
        for (const auto& listed : group.second) {
            const OutputIndex& index{std::get<0>(listed)};
            const interfaces::WalletTxOut& out{std::get<1>(listed)};
            if (out.is_spent) continue;
            if (index.type() != typeid(COutPoint)) {
                ++facts.mweb_coins;
                facts.mweb_amount += out.nValue;
                continue;
            }
            fext::PayingCoin coin;
            coin.outpoint = boost::get<COutPoint>(index);
            coin.value = out.nValue;
            coin.confirmations = out.depth_in_main_chain;
            coin.time = out.time;
            coin.locked = wallet.isLockedCoin(index);
            // Not the address of the list's group, which for change is the one of the payment it comes from.
            const CScript& script{out.txout.GetScriptPubKey()};
            coin.input_vsize = InputBytes(script);
            CTxDestination address;
            if (ExtractDestination(script, address)) {
                coin.address = fext::AddressText(address);
                std::string label;
                if (wallet.getAddress(address, &label, nullptr /* is_mine */, nullptr /* purpose */)) coin.label = NodeText(label);
            }
            facts.coins.push_back(std::move(coin));
        }
    }
    return facts;
}

PublishResult FextWalletPublisher::prepare(const std::vector<unsigned char>& message, const fext::PaymentChoices& choices, fext::PreparedMessage& prepared, fext::DisplayText& reason)
{
    prepared = {};
    m_signer = nullptr;
    const QPointer<WalletModel> model{currentWallet()};
    const fext::PublishFacts now{facts()};
    if (!model || now.state != PublishState::READY || message.empty() || message.size() > now.max_bytes) return PublishResult::FAILED;
    // The coins of a node that is still catching up may be spent already in blocks it has not seen.
    if (model->node().isInitialBlockDownload()) {
        reason = fext::DataText(tr("the node is still catching up with the chain"));
        return PublishResult::FAILED;
    }
    if (m_wallet_told.valid() && m_wallet_told.wait_for(std::chrono::seconds{0}) != std::future_status::ready) {
        reason = fext::DataText(tr("the wallet does not know your last message yet; try again in a moment"));
        return PublishResult::FAILED;
    }
    // The node would refuse the transaction only after the user has confirmed it.
    const CAmount lowest_rate{choices.fee_rate != 0 ? LowestFeeRate(*model) : 0};
    if (choices.fee_rate < lowest_rate) {
        reason = fext::DataText(tr("the fee rate you chose is too low: this node takes %1 atom/vB or more now").arg(fext::RateNumberText(lowest_rate)));
        return PublishResult::FAILED;
    }

    const CScript script{MessageScript(message)};
    const std::vector<CRecipient> recipients{{script, 0 /* nAmount */, false /* fSubtractFeeFromAmount */}};
    CCoinControl coins;
    // As for listCoins(), respect the wallet's avoid_reuse flag even on automatic coin selection.
    coins.m_avoid_address_reuse = true;
    // Named for peg-ins, which take no MWEB coins: neither does a message. And no MWEB part at all.
    coins.fPegIn = true;
    coins.m_allow_mweb_tx = false;
    if (choices.fee_rate != 0) coins.m_feerate = CFeeRate{choices.fee_rate};

    // An RPC unload removes the wallet from the node before Qt can destroy its model.
    // The controller defers destruction while the passphrase or confirmation dialog is open.
    m_signer = model;
    m_signer_id = now.wallet_id;
    m_unload_watch.reset(new QObject);
    const QPointer<QObject> watch{m_unload_watch.get()};
    fext::SafeConnect(model.data(), &WalletModel::unload, watch.data(), fext::GuardPlace::PAGE, [this] { m_signer = nullptr; });

    int change_position{-1};
    CAmount fee{0};
    bilingual_str error;
    CTransactionRef tx;
    CScript change_script; // where the user wants the change to go; empty for a new address
    {
        // Asks for the passphrase when the wallet is locked, and locks it again at the end of this block.
        const WalletModel::UnlockContext unlocked{model->requestUnlock()};
        if (!unlocked.isValid() || !watch || !m_signer) return PublishResult::CANCELLED;
        interfaces::Wallet& wallet{model->wallet()};
        if (!choices.coins.empty()) {
            if (!AreFree(wallet, choices.coins)) {
                reason = fext::DataText(tr("a coin you chose was spent or locked since; choose the coins again"));
                return PublishResult::FAILED;
            }
            for (const COutPoint& coin : choices.coins) coins.Select(coin);
            if (choices.change_to_payer) {
                const std::vector<interfaces::WalletTxOut> payer{wallet.getCoins({choices.coins[0]})};
                if (choices.coins.size() != 1 || wallet.wallet()->IsWalletFlagSet(WALLET_FLAG_AVOID_REUSE) || !ExtractDestination(payer.at(0).txout.GetScriptPubKey(), coins.destChange)) {
                    reason = fext::DataText(tr("the change cannot go back to the address of the coin you chose; choose the coins again"));
                    return PublishResult::FAILED;
                }
                change_script = GetScriptForDestination(coins.destChange);
            }
            tx = wallet.createTransaction(recipients, coins, true /* sign */, change_position, fee, error);
            if (!tx && LacksCoins(error)) {
                reason = fext::DataText(tr("the coins you chose do not cover the fee"));
                return PublishResult::FAILED;
            }
        } else {
            const CAmount likely_fee{wallet.getMinimumFee(message.size() + REST_OF_TRANSACTION, 0 /* mweb_weight */, coins, nullptr, nullptr)};
            const COutPoint one{SmallestCoin(wallet, likely_fee)};
            if (!one.IsNull()) {
                CCoinControl one_coin{coins};
                one_coin.Select(one);
                tx = wallet.createTransaction(recipients, one_coin, true /* sign */, change_position, fee, error);
            }
            if (!tx) {
                change_position = -1;
                tx = wallet.createTransaction(recipients, coins, true /* sign */, change_position, fee, error);
            }
        }
        if (!tx) {
            // The wallet's own reason would be that it has no funds, beside a balance that says otherwise.
            reason = LacksCoins(error) && HasMwebCoins(wallet) ? fext::DataText(tr("MWEB coins do not pay for a message, and the wallet's other coins do not cover the fee")) : NodeText(error.translated);
            return PublishResult::FAILED;
        }
        const bool change_as_chosen{change_script.empty() || std::all_of(tx->vout.begin(), tx->vout.end(), [&](const CTxOut& out) { return out.scriptPubKey == script || out.scriptPubKey == change_script; })};
        if (!PaysOnlyFor(wallet, *tx, script) || !change_as_chosen || (!choices.coins.empty() && !Spends(*tx, choices.coins))) {
            reason = fext::DataText(tr("the wallet made another transaction than the message's"));
            return PublishResult::FAILED;
        }
        const std::vector<interfaces::WalletTxOut> first{wallet.getCoins({tx->vin.at(0).prevout})};
        CTxDestination payer;
        if (!first.empty() && first[0].depth_in_main_chain >= 0 && ExtractDestination(first[0].txout.GetScriptPubKey(), payer)) {
            prepared.payer_address = fext::AddressText(payer);
        }
        std::vector<OutputIndex> spent;
        for (const CTxIn& input : tx->vin) spent.push_back(input.prevout);
        std::set<CScript> payers;
        for (const interfaces::WalletTxOut& coin : wallet.getCoins(spent)) {
            payers.insert(coin.txout.GetScriptPubKey());
            prepared.unconfirmed |= coin.depth_in_main_chain < 1;
        }
        prepared.payers = int(payers.size());
        prepared.wallet_fee = wallet.getMinimumFee(GetVirtualTransactionSize(*tx), 0 /* mweb_weight */, CCoinControl{}, nullptr, nullptr);
    }
    prepared.tx = tx;
    prepared.fee = fee;
    prepared.vsize = GetVirtualTransactionSize(*tx);
    prepared.chosen_rate = choices.fee_rate;
    prepared.change = tx->GetValueOut();
    prepared.coins = int(tx->vin.size());
    prepared.coins_chosen = !choices.coins.empty();
    prepared.change_to_payer = !change_script.empty();
    prepared.wallet_broadcast = gArgs.GetBoolArg("-walletbroadcast", DEFAULT_WALLETBROADCAST);
    return PublishResult::DONE;
}

PublishResult FextWalletPublisher::publish(const fext::PreparedMessage& prepared, fext::DisplayText& reason)
{
    NodeContext* const node{m_signer ? m_signer->node().context() : nullptr};
    if (!prepared.tx || !node || !node->connman || !node->mempool) {
        reason = fext::DataText(tr("the wallet was closed"));
        return PublishResult::FAILED;
    }
    if (currentWallet() != m_signer || m_signer_id != m_wallet_id) {
        reason = fext::DataText(tr("the selected wallet changed. Review the message again"));
        return PublishResult::FAILED;
    }

    std::string error_text;
    TransactionError error;
    {
        // Take the locks in the wallet's commit order. Hold cs_main from checking for another
        // spender through mempool admission. Wallet notifications can still be in the queue.
        interfaces::Wallet& wallet{m_signer->wallet()};
        LOCK(wallet.wallet()->cs_wallet);
        LOCK(cs_main);
        for (const auto& input : prepared.tx->vin) {
            if (wallet.isLockedCoin(input.prevout)) {
                reason = fext::DataText(tr("a coin was locked while you were reviewing the message"));
                return PublishResult::FAILED;
            }
            if (Spent(wallet, *node->mempool, input.prevout)) {
                reason = fext::DataText(tr("a coin was spent while you were reviewing the message"));
                return PublishResult::FAILED;
            }
        }
        for (size_t i = 0; i < prepared.tx->vout.size(); ++i) {
            if (prepared.tx->vout[i].nValue > 0 && wallet.txoutIsMine(prepared.tx->GetOutput(i)) != ISMINE_SPENDABLE) {
                reason = fext::DataText(tr("the change address is no longer available"));
                return PublishResult::FAILED;
            }
        }
        error = BroadcastTransaction(*node, prepared.tx, error_text, wallet.getDefaultMaxTxFee(), true /* relay */, false /* wait_callback */);
    }
    // A wallet callback can need both locks. Never wait for it above.
    if (error == TransactionError::OK) {
        // The wallet should know the transaction before this returns. Another thread tells it, and that thread can be
        // waiting for this one, to show a message box: so do not wait for good. Until the wallet knows, prepare()
        // makes no other message, which could spend the same coins.
        const auto told{std::make_shared<std::promise<void>>()};
        m_wallet_told = told->get_future();
        CallFunctionInValidationInterfaceQueue([told] { told->set_value(); });
        m_wallet_told.wait_for(LONGEST_WAIT);
        return PublishResult::DONE;
    }
    const std::string known{TransactionErrorString(error).translated};
    reason = NodeText(error_text.empty() ? known : known + " (" + error_text + ")");
    return PublishResult::FAILED;
}

WalletModel::SendCoinsReturn FextWalletPublisher::PreparePayment(WalletModel& model, WalletModelTransaction& transaction, const CCoinControl& coin_control, const std::vector<unsigned char>& note)
{
    interfaces::Wallet& wallet{model.wallet()};
    // As WalletModel::prepareTransaction tells its reasons: the page then says that nothing was made.
    const auto refuse = [&model](const QString& reason) {
        Q_EMIT model.message(tr("Send Coins"), reason, CClientUIInterface::MSG_ERROR);
        return WalletModel::SendCoinsReturn{WalletModel::TransactionCreationFailed};
    };
    const fext::PublishFacts now{FactsOf(model)};
    if (now.state != PublishState::READY || note.empty() || note.size() > now.max_bytes) {
        return refuse(tr("This wallet or this node cannot send the note of this payment. Remove the note."));
    }
    if (!ValidNote(note)) {
        return refuse(tr("This payment note contains characters that FEXT does not send. Edit or remove the note."));
    }

    const QList<SendCoinsRecipient> payees{transaction.getRecipients()};
    std::vector<CRecipient> outputs;
    std::set<QString> addresses;
    CAmount total{0};
    bool fee_from_amount{false};
    for (const SendCoinsRecipient& payee : payees) {
        if (!model.validateAddress(payee.address)) return WalletModel::InvalidAddress;
        if (payee.amount <= 0) return WalletModel::InvalidAmount;
        if (!addresses.insert(payee.address).second) return WalletModel::DuplicateAddress;
        const DestinationAddr address{DecodeDestination(payee.address.toStdString())};
        if (payee.type != SendCoinsRecipient::REGULAR || address.IsMWEB()) {
            return refuse(tr("A payment into or out of the MWEB carries no public note. Remove the note."));
        }
        outputs.push_back({address, payee.amount, payee.fSubtractFeeFromAmount});
        total += payee.amount;
        fee_from_amount |= payee.fSubtractFeeFromAmount;
    }
    if (outputs.empty()) return WalletModel::TransactionCreationFailed;
    // After the recipients: WalletModelTransaction::reassignAmounts takes the first outputs for theirs.
    const CScript script{MessageScript(note)};
    outputs.push_back({script, 0 /* nAmount */, false /* fSubtractFeeFromAmount */});

    CCoinControl coins{coin_control};
    // As for a message: named for peg-ins, which take no MWEB coins.
    coins.fPegIn = true;
    coins.m_allow_mweb_tx = false;
    std::vector<OutputIndex> chosen;
    coins.ListSelected(chosen);
    if (std::any_of(chosen.begin(), chosen.end(), [](const OutputIndex& coin) { return coin.type() != typeid(COutPoint); })) {
        return refuse(tr("A coin you chose is an MWEB coin, and those pay for no payment with a public note. Choose other coins, or remove the note."));
    }
    const CAmount balance{wallet.getAvailableBalance(coins)};
    // The wallet's balance on the page includes the MWEB coins.
    const bool without_mweb{chosen.empty() && HasMwebCoins(wallet)};
    const QString mweb_text{tr("MWEB coins pay for no payment with a public note, and the wallet's other coins do not cover this one. Remove the note, or pay less.")};
    if (total > balance) return without_mweb ? refuse(mweb_text) : WalletModel::SendCoinsReturn{WalletModel::AmountExceedsBalance};

    int change_position{-1};
    CAmount fee{0};
    bilingual_str error;
    const CTransactionRef tx{wallet.createTransaction(outputs, coins, true /* sign */, change_position, fee, error)};
    transaction.setTransactionFee(fee);
    if (!tx) {
        // The wallet names no fee for a payment that it could not make, so the page has none to name either.
        return LacksCoins(error) && without_mweb ? refuse(mweb_text) : refuse(NodeText(error.translated).text());
    }
    // The wallet leaves out a chosen coin that is not free any more.
    std::vector<COutPoint> payers;
    for (const OutputIndex& coin : chosen) payers.push_back(boost::get<COutPoint>(coin));
    if (!payers.empty() && !Spends(*tx, payers)) return refuse(tr("A coin you chose was spent or locked in the meantime. Choose the coins again."));
    // The recipients in their order with their amounts, less a share of the fee where the user wanted that, then the note,
    // and the change somewhere among them.
    bool as_asked{!tx->HasMWEBTx() && tx->vout.size() == outputs.size() + (change_position >= 0 ? 1 : 0)};
    for (size_t i = 0, out = 0; as_asked && i < outputs.size(); ++i, ++out) {
        if (int(out) == change_position) ++out;
        const CTxOut& paid{tx->vout.at(out)};
        as_asked = DestinationAddr{paid.scriptPubKey} == outputs[i].receiver && (paid.nValue == outputs[i].nAmount || (outputs[i].fSubtractFeeFromAmount && paid.nValue < outputs[i].nAmount));
    }
    if (!as_asked) return refuse(tr("The wallet made another transaction than this payment's."));
    transaction.getWtx() = tx;
    if (fee_from_amount) transaction.reassignAmounts(wallet, change_position);
    if (fee > wallet.getDefaultMaxTxFee()) return WalletModel::AbsurdFee;
    return WalletModel::OK;
}

std::unique_ptr<GuiExtension::SendGuard> FextWalletPublisher::GuardPayment(WalletModel& model, const CTransaction& tx)
{
    NodeContext* const node{model.node().context()};
    interfaces::Wallet& wallet{model.wallet()};
    if (!node || !node->mempool || !wallet.wallet() || tx.vin.empty()) return nullptr;

    // A payment can have been signed seconds ago. Keep the wallet and chain locks in commit order
    // until the Send page has committed it. Drop both before reporting any error to the user.
    struct Guard final : GuiExtension::SendGuard {
        explicit Guard(CWallet& owner) : wallet_lock(owner.cs_wallet, "cs_wallet", __FILE__, __LINE__) {}
        DebugLock<RecursiveMutex> wallet_lock;
        DebugLock<RecursiveMutex> chain_lock{cs_main, "cs_main", __FILE__, __LINE__};
    };
    auto guard = std::make_unique<Guard>(*wallet.wallet());
    AssertLockHeld(cs_main);
    const CCoinsViewMemPool view{&::ChainstateActive().CoinsTip(), *node->mempool};
    for (const auto& input : tx.vin) {
        Coin coin;
        if (wallet.isLockedCoin(input.prevout) || Spent(wallet, *node->mempool, input.prevout) || !view.GetCoin(input.prevout, coin)) {
            guard.reset();
            Q_EMIT model.message(tr("Send Coins"), tr("A payment input was locked, spent or removed during confirmation. Review the payment again."), CClientUIInterface::MSG_ERROR);
            return nullptr;
        }
    }
    return guard;
}

std::vector<unsigned char> FextWalletPublisher::NoteOf(const CTransaction& tx)
{
    for (const CTxOut& out : tx.vout) {
        CScript::const_iterator position{out.scriptPubKey.begin()};
        opcodetype opcode;
        std::vector<unsigned char> bytes;
        if (!out.scriptPubKey.GetOp(position, opcode) || opcode != OP_RETURN) continue;
        if (out.scriptPubKey.GetOp(position, opcode, bytes)) return bytes;
    }
    return {};
}
