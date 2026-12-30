// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QT_FEXT_FEXTPUBLISHER_H
#define BITCOIN_QT_FEXT_FEXTPUBLISHER_H

#include <amount.h>
#include <primitives/transaction.h>
#include <qt/fext/displaytext.h>

#include <cstddef>
#include <cstdint>
#include <vector>

#include <QString>

/**
 * How the FEXT tab sends a message of the user: the one door between the tab and a wallet. The composer
 * (fextcomposer.h) holds the text and asks the user; a FextPublisher holds the wallet. What passes through is the
 * message's bytes and the user's choices of how to pay for it (PaymentChoices) in one direction, and facts to show in
 * the other: no address and no amount can be given to it, so nothing the tab shows of a stranger's message can reach a
 * payment.
 *
 * The one implementation is FextWalletPublisher (fextwalletpublisher.h). The tab's tests have one of their own.
 */
namespace fext {

//! The most bytes of a message that every node relays: before v4.0.0 the default of -datacarriersize was a script of 83
//! bytes. Nodes and miners that keep that limit take no longer message, so one may never confirm.
static constexpr size_t EVERY_NODE_MAX_BYTES{80};

//! From this fee on, the user confirms the fee by itself before a message is sent: -maxtxfee leaves room for far more,
//! so that a long message can pay what a full block takes, and with it for a costly slip.
static constexpr CAmount HIGH_FEE{COIN};

//! The virtual bytes of a message's transaction beside the message and the coins that pay for it: the transaction's own
//! fields, the start of the message's output and one change output. For an estimate only.
static constexpr int64_t TRANSACTION_WITHOUT_COINS{57};

//! The same with one coin of a native SegWit address, as most messages have it. A transaction with other coins has more.
static constexpr int64_t TYPICAL_REST_OF_TRANSACTION{TRANSACTION_WITHOUT_COINS + 68};

//! Whether a message can be sent, and what stands in the way.
enum class PublishState {
    READY,
    NO_WALLET,  //!< no wallet is open
    WATCH_ONLY, //!< the wallet holds no private keys
    DATA_OFF,   //!< the node relays no OP_RETURN outputs (-datacarrier=0)
    SYNCING,    //!< the node is still catching up with the chain
};

struct PublishFacts {
    PublishState state{PublishState::NO_WALLET};
    QString wallet;      //!< the name of the wallet that pays, as the window's title has it; empty without one
    size_t max_bytes{0}; //!< the longest message this node sends
};

//! What the user chose about how a message is paid for. As made, the wallet decides everything.
struct PaymentChoices {
    CAmount fee_rate{0};          //!< atoms per 1,000 virtual bytes; 0 for the wallet's own rate
    std::vector<COutPoint> coins; //!< exactly these pay; empty for the wallet to choose
    bool change_to_payer{false};  //!< the change goes back to the address of the one coin in `coins`
};

//! A coin of the wallet that could pay for a message.
struct PayingCoin {
    COutPoint outpoint;
    CAmount value{0};
    QString address;        //!< empty for a script without one
    DisplayText label;      //!< the user's label of the address
    int confirmations{0};
    int64_t time{0};        //!< of the coin's transaction, as the wallet's list has it
    int64_t input_vsize{0}; //!< about the virtual bytes that spending it takes
    bool locked{false};     //!< the user locked it: it cannot be chosen
};

//! What the user chooses the paying coins by.
struct CoinFacts {
    std::vector<PayingCoin> coins;
    int mweb_coins{0};         //!< the wallet's MWEB coins, which never pay for a message and are not among `coins`
    CAmount mweb_amount{0};    //!< what they hold
    bool reuse_avoided{false}; //!< the wallet has avoid_reuse set: it would not spend change on an address used before
};

//! Fee rates in atoms per 1,000 virtual bytes, and the wallet's limit: what the user chooses a fee rate by.
struct FeeFacts {
    CAmount wallet_rate{0}; //!< the wallet's own rate now; 0 when it has none
    CAmount lowest_rate{0}; //!< the least that this node and the wallet take now
    CAmount max_fee{0};     //!< the most the wallet pays for one transaction (-maxtxfee); 0 without a wallet
};

//! A signed transaction that holds one message, and what the user is told before it is sent.
struct PreparedMessage {
    CTransactionRef tx;
    CAmount fee{0};
    int64_t vsize{0};
    CAmount chosen_rate{0}; //!< the fee rate the user chose (PaymentChoices::fee_rate); 0 for the wallet's own
    CAmount wallet_fee{0};  //!< what a transaction of this size costs at the wallet's own rate; 0 when it has none
    CAmount change{0};     //!< what comes back to the wallet
    int coins{1};                //!< how many coins pay
    bool coins_chosen{false};    //!< the user chose them (PaymentChoices::coins)
    bool unconfirmed{false};     //!< one of them is not confirmed yet
    bool change_to_payer{false}; //!< the change goes back to the address of the coin that pays
    QString payer_address; //!< of the coin that the first input spends: Paid by; empty for a script without one
    int payers{1};         //!< the scripts whose coins pay; with more than one, the message links them
    bool wallet_broadcast{true}; //!< false with -walletbroadcast=0, which sending a message does not follow
};

enum class PublishResult {
    DONE,
    CANCELLED, //!< the user did not unlock the wallet
    FAILED,    //!< `reason` says why; nothing was sent
};

} // namespace fext

class FextPublisher
{
public:
    virtual ~FextPublisher() {}

    //! What the composer shows. Waits for no lock of the node, so it cannot say SYNCING: prepare() refuses then.
    virtual fext::PublishFacts facts() const = 0;
    //! What the user chooses a fee rate by. Asks the node's list of unconfirmed transactions, which can be busy for a
    //! moment, as the Send page does: only when the user asks for it.
    virtual fext::FeeFacts feeFacts() const = 0;
    //! What the user chooses the paying coins by, as the wallet has them now.
    virtual fext::CoinFacts coinFacts() const = 0;
    /**
     * Makes and signs the transaction of a message: one OP_RETURN output with these bytes and no value, paid for by
     * coins of the wallet as `choices` says, whose change goes back to the wallet. A choice that cannot be kept fails:
     * nothing else is done in its place. Asks for the passphrase of a locked wallet first, in the wallet's own dialog (a
     * nested event loop: the caller may be gone after it), and locks it again before it returns. Sends nothing and
     * stores nothing.
     */
    virtual fext::PublishResult prepare(const std::vector<unsigned char>& message, const fext::PaymentChoices& choices, fext::PreparedMessage& prepared, fext::DisplayText& reason) = 0;
    //! Gives a prepared transaction to the node, which sends it to its peers. When the node refuses it, nothing is
    //! sent or stored, and its coins stay free.
    virtual fext::PublishResult publish(const fext::PreparedMessage& prepared, fext::DisplayText& reason) = 0;
};

#endif // BITCOIN_QT_FEXT_FEXTPUBLISHER_H
