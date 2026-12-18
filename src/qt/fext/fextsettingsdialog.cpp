// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <qt/fext/fextsettingsdialog.h>

#include <qt/fext/fexttexts.h>
#include <qt/fext/safeconnect.h>
#include <qt/forms/ui_fextsettingsdialog.h>

#include <QCheckBox>
#include <QLabel>
#include <QPushButton>
#include <QRadioButton>

using fext::GuardPlace;

FextSettingsDialog::FextSettingsDialog(QWidget* parent) : QDialog(parent), ui(new Ui::FextSettingsDialog)
{
    ui->setupUi(this);
    // Every choice applies at once: the page carries it out and stores it. A control changed by showSettings sends
    // nothing (the signals below are those of the user's clicks).
    fext::SafeConnect(ui->viewTable, &QRadioButton::clicked, this, GuardPlace::PAGE, [this](bool) { Q_EMIT viewChosen(fext::ListView::TABLE); });
    fext::SafeConnect(ui->viewCards, &QRadioButton::clicked, this, GuardPlace::PAGE, [this](bool) { Q_EMIT viewChosen(fext::ListView::CARDS); });
    fext::SafeConnect(ui->showUnread, &QCheckBox::clicked, this, GuardPlace::PAGE, [this](bool checked) { Q_EMIT showUnreadChosen(checked); });
    fext::SafeConnect(ui->mempoolSwitch, &QCheckBox::clicked, this, GuardPlace::PAGE, [this](bool checked) { Q_EMIT mempoolSwitched(checked); });
    fext::SafeConnect(ui->followNewest, &QCheckBox::clicked, this, GuardPlace::PAGE, [this](bool checked) { Q_EMIT followNewestChosen(checked); });
    fext::SafeConnect(ui->searchWhole, &QCheckBox::clicked, this, GuardPlace::PAGE, [this](bool checked) { Q_EMIT searchWholeChosen(checked); });
    fext::SafeConnect(ui->closeButton, &QPushButton::clicked, this, GuardPlace::PAGE, [this](bool) { close(); });
    showSettings(Facts{});
}

FextSettingsDialog::~FextSettingsDialog()
{
    delete ui;
}

void FextSettingsDialog::showSettings(const Facts& facts)
{
    ui->viewTable->setChecked(facts.settings.view == fext::ListView::TABLE);
    ui->viewCards->setChecked(facts.settings.view == fext::ListView::CARDS);
    ui->showUnread->setChecked(facts.settings.show_unread);
    ui->followNewest->setChecked(facts.settings.follow_newest);
    ui->searchWhole->setChecked(facts.settings.search_whole);
    ui->mempoolSwitch->setChecked(facts.mempool_on);
    ui->mempoolSwitch->setEnabled(facts.mempool_switchable);
    ui->mempoolNote->setVisible(facts.mempool_explicit);
    ui->mempoolNote->setText(fext::ExplicitOptionNote(facts.mempool_setting));
}
