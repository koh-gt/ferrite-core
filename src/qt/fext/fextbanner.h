// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QT_FEXT_FEXTBANNER_H
#define BITCOIN_QT_FEXT_FEXTBANNER_H

#include <QFrame>
#include <QString>

QT_BEGIN_NAMESPACE
class QLabel;
class QPushButton;
QT_END_NAMESPACE

/**
 * A banner above the FEXT list: an icon for a warning, one line of program text and buttons, in a frame of its own.
 * Its text is
 * always a translation of the program's own (tr()), with numbers filled in; never a string from the OP_RETURN
 * index or from a message. The label shows plain text and offers no links.
 *
 * GUI thread only.
 */
class FextBanner : public QFrame
{
    Q_OBJECT

public:
    //! With `warning`, the banner shows the warning icon (in its text colour) before its text.
    explicit FextBanner(QWidget* parent = nullptr, bool warning = false);

    //! Program text only.
    void setText(const QString& text);
    QString text() const;
    //! Adds a button at the right end. The banner owns it.
    QPushButton* addButton(const QString& text);

protected:
    void changeEvent(QEvent* event) override;

private:
    //! Draws the icon in the palette's text colour.
    void updateIcon();

    QLabel* m_icon{nullptr};
    QLabel* m_label;
};

#endif // BITCOIN_QT_FEXT_FEXTBANNER_H
