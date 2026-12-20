// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QT_FEXT_FEXTMODERATIONDIALOG_H
#define BITCOIN_QT_FEXT_FEXTMODERATIONDIALOG_H

#include <fext/moderation.h>

#include <QAbstractTableModel>
#include <QDialog>
#include <QPointer>
#include <QString>

class FextModeration;

QT_BEGIN_NAMESPACE
class QLabel;
class QPushButton;
class QTabWidget;
class QTableView;
QT_END_NAMESPACE

/**
 * The dialogs of the FEXT tab's local moderation (fextmoderation.h).
 *
 * "Hidden and muted" lists what the user hid and muted, a tab for each list (Messages, Payers, Texts), newest first,
 * each entry with when it was added, and shows the selected entries again (Unhide, Unmute): the list behind follows
 * at once. A hidden text is shown by the start of the text it was hidden from, through the display rules; a message
 * by its transaction and output; a payer by its address. Nothing else of a message is kept or shown.
 *
 * The mute dialog asks before a payer is muted: a program sentence in one label and the payer's address in a label
 * of its own, both plain text (the address in a FextIdLabel, whose copy is plain text only); Cancel is the default
 * button. Not a message box: the address of a stranger stays out of program sentences.
 *
 * GUI thread only.
 */

//! One list of the moderation, as a table: its entries newest first. Its text is program text but for the samples of
//! hidden texts, which come from the display rules.
class FextModerationListModel : public QAbstractTableModel
{
    Q_OBJECT

public:
    FextModerationListModel(const FextModeration& moderation, fext::ListKind kind, QObject* parent);

    int rowCount(const QModelIndex& parent = QModelIndex()) const override;
    int columnCount(const QModelIndex& parent = QModelIndex()) const override;
    QVariant data(const QModelIndex& index, int role = Qt::DisplayRole) const override;
    QVariant headerData(int section, Qt::Orientation orientation, int role = Qt::DisplayRole) const override;

    //! The list changed: the table shows it anew.
    void reload();
    //! The entry shown in `row`: its place in the list (newest first, so the last entry is row 0).
    size_t entryOf(int row) const;

private:
    const FextModeration& m_moderation;
    const fext::ListKind m_kind;
};

class FextModerationDialog : public QDialog
{
    Q_OBJECT

public:
    FextModerationDialog(FextModeration& moderation, QWidget* parent);

    //! For tests: the tabs, the table of a list and the button that shows its selected entries again.
    QTabWidget* tabs() const { return m_tabs; }
    QTableView* table(fext::ListKind kind) const;
    QPushButton* showAgainButton() const { return m_show_again; }

protected:
    void showEvent(QShowEvent* event) override;

private:
    //! The lists changed: the tables, the tabs' names and the notes of full lists follow.
    void reload();
    void showSelectedAgain();
    void updateButton();

    FextModeration& m_moderation;
    QTabWidget* const m_tabs;
    QTableView* m_tables[3]{};
    FextModerationListModel* m_models[3]{};
    QLabel* m_full_notes[3]{};
    QPushButton* const m_show_again;
    //! The dialog was made wide enough for a hidden message's row when it was first shown.
    bool m_width_fitted{false};
};

class FextMuteDialog : public QDialog
{
    Q_OBJECT

public:
    //! `address`: the payer's address, as fext::AddressText made it.
    FextMuteDialog(const QString& address, QWidget* parent);

    //! For tests: the two labels and the buttons.
    QLabel* question() const { return m_question; }
    QLabel* address() const { return m_address; }
    QPushButton* muteButton() const { return m_mute; }
    QPushButton* cancelButton() const { return m_cancel; }

private:
    QLabel* const m_question;
    QLabel* m_address{nullptr};
    QPushButton* const m_mute;
    QPushButton* const m_cancel;
};

#endif // BITCOIN_QT_FEXT_FEXTMODERATIONDIALOG_H
