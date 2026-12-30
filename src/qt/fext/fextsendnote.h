// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QT_FEXT_FEXTSENDNOTE_H
#define BITCOIN_QT_FEXT_FEXTSENDNOTE_H

#include <qt/fext/fextcomposer.h>
#include <qt/fext/fextpublisher.h>

#include <cstddef>
#include <functional>
#include <vector>

#include <QString>
#include <QStringList>
#include <QWidget>

QT_BEGIN_NAMESPACE
class QLabel;
class QLineEdit;
class QPushButton;
class QResizeEvent;
class QShowEvent;
QT_END_NAMESPACE

/**
 * The public note of a payment, on the Send page above its fee: one line within the node’s limit, which goes into an
 * OP_RETURN output of the payment's transaction. Notes above the former relay limit require an explicit acknowledgement.
 *
 * Only what the user types here is ever a note. The message of a payment link, which the Send page shows beside its
 * recipient and keeps in the wallet, never comes here.
 *
 * What is typed is read as a message of the FEXT tab (fext::ReadMessage): the characters that a FEXT tab would not show
 * a reader as they are typed are refused, and the field says so. A line break or a tab in a pasted text goes as a space,
 * as the field shows it.
 *
 * The page's wallet can have no private keys, or the node relay no messages: the field then takes no text and says why.
 * That is asked each time the page shows. Whoever builds the transaction asks again (FextWalletPublisher::PreparePayment).
 *
 * GUI thread only.
 */
class FextSendNote : public QWidget
{
    Q_OBJECT

public:
    //! The facts and note come from the signed transaction. Each applicable risk needs a separate tick.
    static bool Confirm(QWidget* parent, const QString& wallet, const QStringList& recipients,
                        const std::vector<unsigned char>& bytes, CAmount fee, CAmount total, int delay,
                        const std::function<QString(CAmount)>& amount);

    //! `facts` says what the wallet of the page can send.
    FextSendNote(std::function<fext::PublishFacts()> facts, QWidget* parent);

    //! Whether the payment goes without a note: nothing is typed that a reader would see.
    bool isBlank() const { return m_typed.blank && m_typed.refused == 0; }
    //! What the payment carries: UTF-8, without the white space at its end.
    const std::vector<unsigned char>& bytes() const { return m_typed.bytes; }
    //! Why the note cannot be sent as it is typed; empty when it can.
    QString problem() const;
    void clear();

    /**
     * Adds the note that a transaction carries to the texts of the Send page's confirmation. It goes into the
     * informative text, on a line of its own after one of the program: Qt takes a text with markup in its first line for
     * rich text, and any other for plain text. Were the first line ever such a text, the note goes into the details,
     * which are always plain.
     */
    static void Describe(const std::vector<unsigned char>& note, QString& informative, QString& detailed);

    //! For tests.
    QLineEdit* edit() const { return m_edit; }
    QLabel* counter() const { return m_counter; }
    QLabel* problemLabel() const { return m_problem; }
    QPushButton* removeButton() const { return m_remove; }

protected:
    void resizeEvent(QResizeEvent* event) override;
    void showEvent(QShowEvent* event) override;

private:
    //! Asks what the wallet can send, and shows it.
    void refresh();
    void textChanged();
    void updateTexts();
    void updateProblemHeight();
    size_t maxBytes() const;
    static QString LongNoteWarning();

    const std::function<fext::PublishFacts()> m_facts_source;
    fext::PublishFacts m_facts;
    fext::TypedMessage m_typed;
    QLineEdit* const m_edit;
    QLabel* const m_counter;
    QLabel* const m_problem;
    QPushButton* const m_remove;
};

#endif // BITCOIN_QT_FEXT_FEXTSENDNOTE_H
