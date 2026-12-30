// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QT_FEXT_FEXTSORTBAR_H
#define BITCOIN_QT_FEXT_FEXTSORTBAR_H

#include <qt/fext/fextsortedlist.h>

#include <QString>
#include <QWidget>

QT_BEGIN_NAMESPACE
class QLabel;
class QToolButton;
QT_END_NAMESPACE

/**
 * The line above the table while the list is in an order the user chose: which order, how many messages, how far a
 * read is, and that messages arrived since ("New messages arrived"), with the buttons Stop, Refresh and "Back to chain
 * order". Hidden in chain order. Its text is program text only; it reaches a screen reader as the label's text.
 *
 * GUI thread only.
 */
class FextSortBar : public QWidget
{
    Q_OBJECT

public:
    explicit FextSortBar(QWidget* parent = nullptr);

    //! The name of an order, as the menu "Sort table by" and this line give it: "Largest first".
    static QString OrderText(const fext::SortOrder& order);

    //! Shows what the list says of itself; in chain order the line is hidden.
    void showState(const FextSortedModel::State& state);

    //! For tests: the text shown (empty while hidden) and the buttons.
    QString text() const;
    QToolButton* stopButton() const { return m_stop; }
    QToolButton* refreshButton() const { return m_refresh; }
    QToolButton* chainButton() const { return m_chain; }

Q_SIGNALS:
    void stopClicked();
    void refreshClicked();
    //! The list is to be in chain order again.
    void chainClicked();

private:
    QLabel* const m_label;
    QToolButton* const m_stop;
    QToolButton* const m_refresh;
    QToolButton* const m_chain;
};

#endif // BITCOIN_QT_FEXT_FEXTSORTBAR_H
