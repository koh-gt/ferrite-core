// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QT_FEXT_FEXTCOMPOSER_H
#define BITCOIN_QT_FEXT_FEXTCOMPOSER_H

#include <amount.h>
#include <qt/fext/fextpublisher.h>

#include <cstddef>
#include <functional>
#include <memory>
#include <vector>

#include <QDialog>
#include <QPlainTextEdit>
#include <QString>
#include <QTimer>
#include <QWidget>

class uint256;

QT_BEGIN_NAMESPACE
class QCheckBox;
class QLabel;
class QPushButton;
QT_END_NAMESPACE

namespace fext {

//! What of a typed text is sent, and whether it may be: ReadMessage.
struct TypedMessage {
    std::vector<unsigned char> bytes; //!< UTF-8, without the white space at its end
    bool blank{true};                 //!< nothing in it that a reader would see
    size_t refused{0};                //!< characters that every FEXT tab would show as a replacement mark
};

/**
 * Reads a typed text by the display rules (fext/text.h). A character that the tab would not show a reader as it was
 * typed (controls, direction overrides, invisible and private-use characters where no script needs them) is refused, so
 * what the user confirms is what readers see. A text of more than `max_bytes` bytes is only measured, not read.
 */
TypedMessage ReadMessage(const QString& typed, size_t max_bytes);
//! The text without the characters ReadMessage refuses. A tab becomes a space.
QString WithoutRefused(const QString& typed);

} // namespace fext

/**
 * The box a message is typed into: plain text only, also what is copied out of it (as FextTextView), and nothing is
 * dropped into it. Tab leaves it.
 */
class FextMessageEdit : public QPlainTextEdit
{
    Q_OBJECT

public:
    explicit FextMessageEdit(QWidget* parent);

protected:
    QMimeData* createMimeDataFromSelection() const override;
};

/**
 * Asks before a message is sent: the message as readers will see it, what it costs, the address that readers will see
 * as Paid by, what comes back, and that it is public for good. A message of more than EVERY_NODE_MAX_BYTES bytes also
 * needs a tick that it may never confirm, and a fee of HIGH_FEE or more, whatever made it so high, one that names it.
 * Send works after DELAY_SECONDS, as on the Send page, and Cancel is the default
 * button, so that neither Enter nor a second click on the composer's button sends.
 */
class FextSendDialog : public QDialog
{
    Q_OBJECT

public:
    static constexpr int DELAY_SECONDS{3};

    FextSendDialog(const std::vector<unsigned char>& message, const fext::PreparedMessage& prepared, const QString& wallet,
                   const std::function<QString(CAmount)>& amount, QWidget* parent);

    //! For tests.
    QPushButton* sendButton() const { return m_send; }
    QPushButton* cancelButton() const { return m_cancel; }
    QCheckBox* mayNeverConfirm() const { return m_may_never_confirm; }
    QCheckBox* highFee() const { return m_high_fee; }

private:
    void updateSend();

    QPushButton* const m_send;
    QPushButton* const m_cancel;
    QCheckBox* m_may_never_confirm{nullptr}; //!< null for a message that every node relays
    QCheckBox* m_high_fee{nullptr};          //!< null for a fee below HIGH_FEE
    int m_seconds_left{DELAY_SECONDS};
    QTimer m_countdown;
};

/**
 * The composer under the message list: a box to write a message in, a line that says what stands in its way or what
 * became of the last one, and Send… (or Ctrl+Enter). Sending goes in three steps: the publisher (fextpublisher.h) makes
 * and signs the transaction, the user confirms it (FextSendDialog), and the publisher gives it to the node. Until the
 * last step nothing leaves the program, and Cancel at any step keeps the text.
 *
 * Under the box the user can choose how the next message is paid for (fext::PaymentChoices): the coins that pay and where
 * the change goes (FextCoinDialog), and its fee rate (FextFeeDialog). A choice is for one message of one wallet: once a message is sent, or another wallet is to pay, the
 * wallet decides again, so that a high fee rate cannot be paid twice by mistake. The buttons name what was chosen.
 *
 * The composer knows the publisher, not the wallet, and gives it nothing but the bytes typed and these choices. The page (fextpage.h) owns
 * it, tells it when the wallet or the node's state may have changed (refresh), and hears of a message that is about to
 * be sent and of one that was. GUI thread only.
 */
class FextComposer : public QWidget
{
    Q_OBJECT

public:
    FextComposer(std::unique_ptr<FextPublisher> publisher, QWidget* parent);
    ~FextComposer();

    //! How the confirmation writes an amount.
    void setAmountFormatter(std::function<QString(CAmount)> formatter);
    //! Where a message shows once it is sent.
    enum class ShownIn {
        LIST_NOW,     //!< at the end of the list, as unconfirmed
        LIST_LATER,   //!< in the list, once a block holds it: the tab keeps no unconfirmed messages
        NOWHERE_YET,  //!< the FEXT record is off
    };
    //! What the page knows: whether the node is still catching up, and where a message shows.
    void setNodeState(bool syncing, ShownIn shown_in);
    //! Asks the publisher again: another wallet may pay now.
    void refresh();
    //! The program quits: nothing is sent any more, also not what waits for a confirmation.
    void stop();
    //! What Send… does.
    void send();

    //! For tests.
    FextMessageEdit* edit() const { return m_edit; }
    QPushButton* sendButton() const { return m_send; }
    QPushButton* removeButton() const { return m_remove; }
    QPushButton* coinsButton() const { return m_coins; }
    QPushButton* feeButton() const { return m_fee; }
    const fext::PaymentChoices& choices() const { return m_choices; }
    QString note() const;

Q_SIGNALS:
    //! The transaction with this txid is about to be given to the node.
    void sending(const uint256& txid);
    //! The node took it.
    void sent();

private:
    //! What the line under the box says, in red when it is a problem.
    void showNote(const QString& text, bool problem = false);
    void textChanged();
    void updateNote();
    //! Asks for the coins that pay for the next message.
    void chooseCoins();
    //! Asks for the fee rate of the next message.
    void chooseFee();
    //! Takes the user's choices of how to pay, and names them on the buttons.
    void setChoices(const fext::PaymentChoices& choices, CAmount chosen_value = 0);

    const std::unique_ptr<FextPublisher> m_publisher;
    std::function<QString(CAmount)> m_amount;
    QLabel* const m_title;
    FextMessageEdit* const m_edit;
    QLabel* const m_note;
    QPushButton* const m_remove;
    QPushButton* const m_coins;
    QPushButton* const m_fee;
    QPushButton* const m_send;

    fext::PublishFacts m_facts;
    fext::PaymentChoices m_choices;
    CAmount m_chosen_value{0}; //!< what the coins in m_choices hold
    fext::TypedMessage m_typed;
    bool m_syncing{false};
    ShownIn m_shown_in{ShownIn::LIST_NOW};
    bool m_sending{false};
    bool m_stopped{false};
    //! The line says what became of the last message, until the user types.
    bool m_outcome_shown{false};
};

#endif // BITCOIN_QT_FEXT_FEXTCOMPOSER_H
