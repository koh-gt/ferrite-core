// Copyright (c) 2011-2019 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <wallet/wallet.h>

#include <qt/receivecoinsdialog.h>
#include <qt/forms/ui_receivecoinsdialog.h>

#include <chainparams.h>
#include <interfaces/chain.h>
#include <outputtype.h>
#include <qt/addresstablemodel.h>
#include <qt/optionsmodel.h>
#include <qt/platformstyle.h>
#include <qt/receiverequestdialog.h>
#include <qt/recentrequeststablemodel.h>
#include <qt/walletmodel.h>

#include <algorithm>

#include <QAction>
#include <QCursor>
#include <QLocale>
#include <QMessageBox>
#include <QScrollBar>
#include <QStandardItemModel>
#include <QTextDocument>

ReceiveCoinsDialog::ReceiveCoinsDialog(const PlatformStyle *_platformStyle, QWidget *parent) :
    QDialog(parent),
    ui(new Ui::ReceiveCoinsDialog),
    columnResizingFixer(nullptr),
    model(nullptr),
    platformStyle(_platformStyle)
{
    ui->setupUi(this);

    if (!_platformStyle->getImagesOnButtons()) {
        ui->clearButton->setIcon(QIcon());
        ui->receiveButton->setIcon(QIcon());
        ui->showRequestButton->setIcon(QIcon());
        ui->removeRequestButton->setIcon(QIcon());
    } else {
        ui->clearButton->setIcon(_platformStyle->SingleColorIcon(":/icons/remove"));
        ui->receiveButton->setIcon(_platformStyle->SingleColorIcon(":/icons/receiving_addresses"));
        ui->showRequestButton->setIcon(_platformStyle->SingleColorIcon(":/icons/edit"));
        ui->removeRequestButton->setIcon(_platformStyle->SingleColorIcon(":/icons/remove"));
    }

    // context menu actions
    copyURIAction = new QAction(tr("Copy URI"), this);
    QAction *copyLabelAction = new QAction(tr("Copy label"), this);
    QAction *copyMessageAction = new QAction(tr("Copy message"), this);
    QAction *copyAmountAction = new QAction(tr("Copy amount"), this);

    // context menu
    contextMenu = new QMenu(this);
    contextMenu->addAction(copyURIAction);
    contextMenu->addAction(copyLabelAction);
    contextMenu->addAction(copyMessageAction);
    contextMenu->addAction(copyAmountAction);

    // context menu signals
    connect(ui->recentRequestsView, &QWidget::customContextMenuRequested, this, &ReceiveCoinsDialog::showMenu);
    connect(copyURIAction, &QAction::triggered, this, &ReceiveCoinsDialog::copyURI);
    connect(copyLabelAction, &QAction::triggered, this, &ReceiveCoinsDialog::copyLabel);
    connect(copyMessageAction, &QAction::triggered, this, &ReceiveCoinsDialog::copyMessage);
    connect(copyAmountAction, &QAction::triggered, this, &ReceiveCoinsDialog::copyAmount);

    connect(ui->clearButton, &QPushButton::clicked, this, &ReceiveCoinsDialog::clear);

    addAddressType(OutputType::BECH32, tr("Native SegWit (%1) - recommended").arg(QString::fromStdString(Params().Bech32HRP()) + "1q"),
        tr("Reduces your transaction fees later on and offers better protection against typos. Some old wallets cannot pay to it."));
    addAddressType(OutputType::P2SH_SEGWIT, tr("Compatibility (P2SH-SegWit)"),
        tr("For payers whose wallet does not support native SegWit addresses."));
    addAddressType(OutputType::LEGACY, tr("Legacy (P2PKH) - advanced"),
        tr("The oldest type of address. Spending what it receives costs the highest fees. Use it only where nothing else is accepted."));
    addAddressType(OutputType::MWEB, tr("MWEB - privacy"),
        tr("Receives coins inside the MimbleWimble Extension Block, which does not show their amounts. The payer's wallet must support MWEB."));
    addAddressType(OutputType::P2MR, "",
        tr("Pay-to-Merkle-Root (BIP 360): the public key stays hidden until the coins are spent. Spending them takes a Schnorr signature, which is not a post-quantum signature."));
}

void ReceiveCoinsDialog::addAddressType(OutputType type, const QString& name, const QString& tooltip)
{
    ui->addressType->addItem(name, static_cast<int>(type));
    ui->addressType->setItemData(ui->addressType->count() - 1, tooltip, Qt::ToolTipRole);
}

void ReceiveCoinsDialog::selectAddressType(OutputType type)
{
    const int index = ui->addressType->findData(static_cast<int>(type));
    if (index != -1) ui->addressType->setCurrentIndex(index);
}

//! Change the name of an entry, and whether it can be chosen. If it was chosen and cannot be any more, native SegWit is.
void ReceiveCoinsDialog::updateAddressType(OutputType type, const QString& name, bool enabled)
{
    const int index = ui->addressType->findData(static_cast<int>(type));
    ui->addressType->setItemText(index, name);
    qobject_cast<QStandardItemModel*>(ui->addressType->model())->item(index)->setEnabled(enabled);
    if (!enabled && ui->addressType->currentIndex() == index) selectAddressType(OutputType::BECH32);
}

//! The entry for P2MR addresses can be chosen from the moment the wallet can make them. Until then it is disabled, and a
//! notice says when that will be.
void ReceiveCoinsDialog::updateP2MRState()
{
    if (!model) return;
    const bool available = model->wallet().isP2MRSettled() && !model->wallet().privateKeysDisabled();
    const QString name = tr("P2MR (%1)").arg(QString::fromStdString(Params().Bech32HRP()) + "1z");

    QString text = name;
    QString notice;
    if (!available) {
        const Optional<int> height = model->wallet().getP2MRActivationHeight();
        text = tr("%1 - not available").arg(name);
        if (model->wallet().privateKeysDisabled()) {
            notice = tr("P2MR addresses are not available in a wallet without private keys.");
        } else if (height) {
            text = tr("%1 - pending activation").arg(name);
            // The activation block itself is the first of the required blocks.
            const qlonglong first_tip = qlonglong(*height) + interfaces::P2MR_WALLET_DEPTH - 1;
            notice = tr("P2MR addresses become available after %1 blocks with the new rules, no earlier than block %2.")
                         .arg(interfaces::P2MR_WALLET_DEPTH).arg(QLocale().toString(first_tip));
        } else {
            notice = tr("P2MR addresses are not available on this network.");
        }
    }
    // This also takes the choice back when a reorganisation takes the soft fork back
    updateAddressType(OutputType::P2MR, text, available);

    ui->p2mrNotice->setText(notice);
    ui->p2mrNotice->setVisible(!notice.isEmpty());
    updateRequestActions();
}

void ReceiveCoinsDialog::setModel(WalletModel *_model)
{
    this->model = _model;

    if(_model && _model->getOptionsModel())
    {
        _model->getRecentRequestsTableModel()->sort(RecentRequestsTableModel::Date, Qt::DescendingOrder);
        connect(_model->getOptionsModel(), &OptionsModel::displayUnitChanged, this, &ReceiveCoinsDialog::updateDisplayUnit);
        updateDisplayUnit();

        QTableView* tableView = ui->recentRequestsView;

        tableView->verticalHeader()->hide();
        tableView->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
        tableView->setModel(_model->getRecentRequestsTableModel());
        tableView->setAlternatingRowColors(true);
        tableView->setSelectionBehavior(QAbstractItemView::SelectRows);
        tableView->setSelectionMode(QAbstractItemView::ContiguousSelection);
        tableView->setColumnWidth(RecentRequestsTableModel::Date, DATE_COLUMN_WIDTH);
        tableView->setColumnWidth(RecentRequestsTableModel::Label, LABEL_COLUMN_WIDTH);
        tableView->setColumnWidth(RecentRequestsTableModel::Amount, AMOUNT_MINIMUM_COLUMN_WIDTH);

        connect(tableView->selectionModel(),
            &QItemSelectionModel::selectionChanged, this,
            &ReceiveCoinsDialog::recentRequestsView_selectionChanged);
        // Last 2 columns are set by the columnResizingFixer, when the table geometry is ready.
        columnResizingFixer = new GUIUtil::TableViewLastColumnResizingFixer(tableView, AMOUNT_MINIMUM_COLUMN_WIDTH, DATE_COLUMN_WIDTH, this);

        // Begin with the type that -addresstype sets, which is native SegWit unless the user chose another one.
        selectAddressType(model->wallet().getDefaultAddressType());
        updateP2MRState();

        // A wallet without private keys watches only what was imported into it. Where that is not the P2PKH address of a
        // key as well, the wallet would never show what such an address receives.
        if (model->wallet().privateKeysDisabled()) {
            updateAddressType(OutputType::LEGACY, tr("Legacy (P2PKH) - not available without private keys"), /* enabled */ false);
        }

        // Set the button to be enabled or disabled based on whether the wallet can give out new addresses.
        ui->receiveButton->setEnabled(model->wallet().canGetAddresses());

        // Enable/disable the receive button if the wallet is now able/unable to give out new addresses.
        connect(model, &WalletModel::canGetAddressesChanged, this, [this] {
            ui->receiveButton->setEnabled(model->wallet().canGetAddresses());
            updateP2MRState();
        });
    }
}

ReceiveCoinsDialog::~ReceiveCoinsDialog()
{
    delete ui;
}

void ReceiveCoinsDialog::clear()
{
    ui->reqAmount->clear();
    ui->reqLabel->setText("");
    ui->reqMessage->setText("");
    updateDisplayUnit();
}

void ReceiveCoinsDialog::reject()
{
    clear();
}

void ReceiveCoinsDialog::accept()
{
    clear();
}

void ReceiveCoinsDialog::updateDisplayUnit()
{
    if(model && model->getOptionsModel())
    {
        ui->reqAmount->setDisplayUnit(model->getOptionsModel()->getDisplayUnit());
    }
}

void ReceiveCoinsDialog::on_receiveButton_clicked()
{
    if(!model || !model->getOptionsModel() || !model->getAddressTableModel() || !model->getRecentRequestsTableModel())
        return;

    QString address;
    QString label = ui->reqLabel->text();
    /* Generate new receiving address */
    const OutputType address_type = static_cast<OutputType>(ui->addressType->currentData().toInt());
    address = model->getAddressTableModel()->addRow(AddressTableModel::Receive, label, "", address_type);

    switch(model->getAddressTableModel()->getEditStatus())
    {
    case AddressTableModel::EditStatus::OK: {
        // Success
        SendCoinsRecipient info(address, label,
            ui->reqAmount->value(), ui->reqMessage->text());
        showRequest(info);

        /* Store request for later reference */
        model->getRecentRequestsTableModel()->addNewRequest(info);
        break;
    }
    case AddressTableModel::EditStatus::WALLET_UNLOCK_FAILURE:
        QMessageBox::critical(this, windowTitle(),
            tr("Could not unlock wallet."),
            QMessageBox::Ok, QMessageBox::Ok);
        break;
    case AddressTableModel::EditStatus::KEY_GENERATION_FAILURE: {
        QString message = tr("Could not generate new %1 address.").arg(QString::fromStdString(FormatOutputType(address_type)));
        if (address_type == OutputType::MWEB) {
            message += tr("\nTry upgrading your wallet.");
        } else if (model->wallet().privateKeysDisabled()) {
            message += tr("\nChoose the address type you imported for the next key in this watch-only wallet.");
        }

        QMessageBox::critical(this, windowTitle(), message, QMessageBox::Ok, QMessageBox::Ok);
        break;
    }
    // These aren't valid return values for our action
    case AddressTableModel::EditStatus::INVALID_ADDRESS:
    case AddressTableModel::EditStatus::DUPLICATE_ADDRESS:
    case AddressTableModel::EditStatus::NO_CHANGES:
        assert(false);
    }
    clear();
}

void ReceiveCoinsDialog::on_recentRequestsView_doubleClicked(const QModelIndex &index)
{
    if (index.isValid()) showRequest(model->getRecentRequestsTableModel()->entry(index.row()).recipient);
}

void ReceiveCoinsDialog::showRequest(const SendCoinsRecipient& info)
{
    if (!ReceiveRequestDialog::canPresent(*model, info)) return;
    ReceiveRequestDialog *dialog = new ReceiveRequestDialog(this);
    dialog->setModel(model);
    dialog->setInfo(info);
    dialog->setAttribute(Qt::WA_DeleteOnClose);
    dialog->show();
}

void ReceiveCoinsDialog::recentRequestsView_selectionChanged(const QItemSelection &selected, const QItemSelection &deselected)
{
    updateRequestActions();
}

void ReceiveCoinsDialog::updateRequestActions()
{
    if (!model || !ui->recentRequestsView->selectionModel()) return;
    const QModelIndexList rows = ui->recentRequestsView->selectionModel()->selectedRows();
    const auto allowed = [this](const QModelIndex& row) {
        return ReceiveRequestDialog::canPresent(*model, model->getRecentRequestsTableModel()->entry(row.row()).recipient);
    };
    ui->showRequestButton->setEnabled(std::any_of(rows.begin(), rows.end(), allowed));
    copyURIAction->setEnabled(!rows.isEmpty() && allowed(rows.first()));
    ui->removeRequestButton->setEnabled(!rows.isEmpty());
}

void ReceiveCoinsDialog::on_showRequestButton_clicked()
{
    if(!model || !model->getRecentRequestsTableModel() || !ui->recentRequestsView->selectionModel())
        return;
    QModelIndexList selection = ui->recentRequestsView->selectionModel()->selectedRows();

    for (const QModelIndex& index : selection) {
        on_recentRequestsView_doubleClicked(index);
    }
}

void ReceiveCoinsDialog::on_removeRequestButton_clicked()
{
    if(!model || !model->getRecentRequestsTableModel() || !ui->recentRequestsView->selectionModel())
        return;
    QModelIndexList selection = ui->recentRequestsView->selectionModel()->selectedRows();
    if(selection.empty())
        return;
    // correct for selection mode ContiguousSelection
    QModelIndex firstIndex = selection.at(0);
    model->getRecentRequestsTableModel()->removeRows(firstIndex.row(), selection.length(), firstIndex.parent());
}

// We override the virtual resizeEvent of the QWidget to adjust tables column
// sizes as the tables width is proportional to the dialogs width.
void ReceiveCoinsDialog::resizeEvent(QResizeEvent *event)
{
    QWidget::resizeEvent(event);
    columnResizingFixer->stretchColumnWidth(RecentRequestsTableModel::Message);
}

void ReceiveCoinsDialog::showEvent(QShowEvent *event)
{
    QDialog::showEvent(event);
    // The height in the notice rises as long as the network does not activate the soft fork
    updateP2MRState();
}

QModelIndex ReceiveCoinsDialog::selectedRow()
{
    if(!model || !model->getRecentRequestsTableModel() || !ui->recentRequestsView->selectionModel())
        return QModelIndex();
    QModelIndexList selection = ui->recentRequestsView->selectionModel()->selectedRows();
    if(selection.empty())
        return QModelIndex();
    // correct for selection mode ContiguousSelection
    QModelIndex firstIndex = selection.at(0);
    return firstIndex;
}

// copy column of selected row to clipboard
void ReceiveCoinsDialog::copyColumnToClipboard(int column)
{
    QModelIndex firstIndex = selectedRow();
    if (!firstIndex.isValid()) {
        return;
    }
    GUIUtil::setClipboard(model->getRecentRequestsTableModel()->index(firstIndex.row(), column).data(Qt::EditRole).toString());
}

// context menu
void ReceiveCoinsDialog::showMenu(const QPoint &point)
{
    if (!selectedRow().isValid()) {
        return;
    }
    contextMenu->exec(QCursor::pos());
}

// context menu action: copy URI
void ReceiveCoinsDialog::copyURI()
{
    QModelIndex sel = selectedRow();
    if (!sel.isValid()) {
        return;
    }

    const RecentRequestsTableModel * const submodel = model->getRecentRequestsTableModel();
    const auto& recipient = submodel->entry(sel.row()).recipient;
    if (!ReceiveRequestDialog::canPresent(*model, recipient)) return;
    const QString uri = GUIUtil::formatBitcoinURI(recipient);
    GUIUtil::setClipboard(uri);
}

// context menu action: copy label
void ReceiveCoinsDialog::copyLabel()
{
    copyColumnToClipboard(RecentRequestsTableModel::Label);
}

// context menu action: copy message
void ReceiveCoinsDialog::copyMessage()
{
    copyColumnToClipboard(RecentRequestsTableModel::Message);
}

// context menu action: copy amount
void ReceiveCoinsDialog::copyAmount()
{
    copyColumnToClipboard(RecentRequestsTableModel::Amount);
}
