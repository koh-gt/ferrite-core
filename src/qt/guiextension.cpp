// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <qt/guiextension.h>

#ifdef ENABLE_WALLET
#include <QMessageBox>
#endif

GuiExtension* g_gui_extension = nullptr;

#ifdef ENABLE_WALLET

void GuiExtension::confirmSend(QMessageBox& confirmation, SendCoinsDialog& dialog, WalletModel& model, WalletModelTransaction& transaction)
{
    const auto review = reviewSend(dialog, model, transaction);
    if (review == Review::DEFAULT) {
        confirmation.exec();
    } else {
        confirmation.setResult(review == Review::ACCEPT ? QMessageBox::Yes : QMessageBox::Cancel);
    }
}

WalletModel::SendCoinsReturn GuiExtension::commitSend(SendCoinsDialog& dialog, WalletModel& model, WalletModelTransaction& transaction)
{
    const auto guard = guardSend(dialog, model, transaction);
    if (!guard) return WalletModel::TransactionCreationFailed;
    return model.sendCoins(transaction);
}
#endif
