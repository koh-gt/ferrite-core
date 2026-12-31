// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <qt/fext/fextextension.h>

#include <fext/log.h>
#include <interfaces/opreturn.h>
#include <interfaces/wallet.h>
#include <node/context.h>
#include <node/ui_interface.h>
#include <opreturn/node.h>
#include <opreturn/registry.h>
#include <qt/bitcoingui.h>
#include <qt/fext/fextloader.h>
#include <qt/fext/fextpage.h>
#include <qt/fext/fextsendnote.h>
#include <qt/fext/fextsettings.h>
#include <qt/fext/fextunits.h>
#include <qt/fext/fextunread.h>
#include <qt/fext/fextwalletpublisher.h>
#include <qt/fext/safeconnect.h>
#include <qt/guiutil.h>
#include <qt/optionsmodel.h>
#include <qt/platformstyle.h>
#include <qt/sendcoinsdialog.h>
#include <qt/walletframe.h>
#include <qt/walletmodel.h>
#include <qt/walletmodeltransaction.h>
#include <qt/walletview.h>
#include <util/system.h>

#include <algorithm>
#include <limits>
#include <memory>
#include <string>
#include <vector>

#include <QAction>
#include <QActionGroup>
#include <QBoxLayout>
#include <QKeySequence>
#include <QSettings>
#include <QStackedWidget>
#include <QString>
#include <QTimer>
#include <QToolBar>
#include <QToolButton>
#include <QVBoxLayout>
#include <QVariant>

static_assert(static_cast<size_t>(FextExtension::Hook::COUNT) == fext::HOOK_COUNT,
    "fext/log.cpp must name each hook of FextExtension::Hook, in its order");

namespace {
//! Writes the one log line of a hook whose body threw. Never throws itself.
void LogHookError(FextExtension::Hook hook) noexcept
{
    fext::Log(fext::LogEvent::HOOK_CAUGHT, static_cast<int64_t>(hook));
}

/**
 * Takes the wallet frame back out of a half-made FEXT container if the hook that makes it throws, so that the
 * fallback can return the bare frame and nothing of the FEXT tab is left behind.
 */
class ContainerUndo
{
public:
    ContainerUndo(QWidget* container, WalletFrame& frame) : m_container(container), m_frame(frame) {}
    ~ContainerUndo()
    {
        if (!m_container) return;
        m_frame.setParent(nullptr);
        delete m_container;
    }
    //! The container is complete: nothing is undone.
    void keep() { m_container = nullptr; }

private:
    QWidget* m_container;
    WalletFrame& m_frame;
};

//! The Send page's field for a public note, or null when it was not made.
FextSendNote* NoteField(const SendCoinsDialog& dialog)
{
    return dialog.findChild<FextSendNote*>(QString{}, Qt::FindDirectChildrenOnly);
}
} // namespace

void FextExtension::ShowUnread(QAction& action, int count, bool cut)
{
    // "FEXT (3)", "FEXT (12+)" when the count may be short, "FEXT (99+)" from FextUnreadCount::MAX_COUNT on, and
    // "FEXT (+)" when nothing was counted but messages may have come that could not be counted. Only the text changes
    // (no badge is painted, and no "&", so the shortcut stays Alt+5).
    const bool full{count >= FextUnreadCount::MAX_COUNT};
    const QString number{full ? QString::number(FextUnreadCount::MAX_COUNT - 1) + QStringLiteral("+") :
                         count == 0 ? QStringLiteral("+") :
                                      QString::number(count) + (cut ? QStringLiteral("+") : QString{})};
    const bool none{count == 0 && !cut};
    if (none) {
        action.setText(tr("FEXT"));
    } else {
        action.setText(tr("FEXT (%1)").arg(number));
    }
    // What a screen reader says of the toolbar button: "FEXT, 3 new messages", not the text with its brackets.
    for (QWidget* const widget : action.associatedWidgets()) {
        QToolButton* const button{qobject_cast<QToolButton*>(widget)};
        if (!button) continue;
        if (none) {
            button->setAccessibleName(tr("FEXT"));
        } else if (count == 0) {
            button->setAccessibleName(tr("FEXT, there may be new messages"));
        } else if (count == 1 && !cut) {
            button->setAccessibleName(tr("FEXT, 1 new message"));
        } else {
            button->setAccessibleName(tr("FEXT, %1 new messages").arg(number));
        }
    }
}

FextExtension::FextExtension() = default;
FextExtension::~FextExtension() = default;

template <typename Result, typename Body>
Result FextExtension::guarded(Hook hook, Result fallback, Body body)
{
    try {
        enterHook(hook);
        return body();
    } catch (...) {
        LogHookError(hook);
        return fallback;
    }
}

template <typename Body>
void FextExtension::guarded(Hook hook, Body body)
{
    try {
        enterHook(hook);
        body();
    } catch (...) {
        LogHookError(hook);
    }
}

opreturn::StoredChoices FextExtension::ReadStoredChoices(const QSettings& settings)
{
    // The tab's settings are read in one place.
    return fext::ReadStoredChoices(settings);
}

void FextExtension::attachNode(NodeContext& node)
{
    guarded(Hook::ATTACH_NODE, [this, &node] {
        // The node's base initialization has made the index (opreturn::Construct, from init), unless that failed. It
        // starts with the options set explicitly and, where none is set, the tab's stored choices.
        const std::shared_ptr<interfaces::OpReturnRecord> record{opreturn::GetRecord()};
        if (!record || !node.args) {
            fext::Log(fext::LogEvent::RECORD_NOT_MADE);
            return;
        }
        opreturn::Options options;
        std::string error;
        if (opreturn::ResolveOptions(*node.args, ReadStoredChoices(QSettings{}), opreturn::ReadNodeFacts(*node.args),
                                     /*gui_host=*/true, options, error)) {
            record->setStartOptions(options);
        }
        // Otherwise an option has a value that may not be set: the index's chain client works the options out from
        // the arguments at verify(), which init calls next, and stops start-up with the error.

        // The types the index's notifications and the loader's results cross threads with, then the options the
        // program was started with and the index to the pages, which start their loader threads now.
        fext::RegisterLoaderMetaTypes();
        m_start_options = fext::ReadStartOptions(*node.args);
        // The tab's own directory in the network's data directory, for the hidden and muted lists.
        m_list_directory = GUIUtil::boostPathToQString(GetDataDir() / "fext");
        m_node_attached = true;
        for (Tab& tab : m_tabs) {
            if (!tab.page) continue;
            tab.page->setStartOptions(m_start_options);
            tab.page->setListDirectory(m_list_directory);
            tab.page->attachRecord(record);
        }
    });
}

FextExtension::Tab* FextExtension::tabOf(const BitcoinGUI& gui)
{
    for (Tab& tab : m_tabs) {
        if (tab.page && tab.page->window() == &gui) return &tab;
    }
    return nullptr;
}

QWidget* FextExtension::wrapCentralWidget(BitcoinGUI& gui, WalletFrame& frame)
{
    QWidget* const bare_frame{&frame};
    return guarded(Hook::WRAP_CENTRAL_WIDGET, bare_frame, [this, &frame]() -> QWidget* {
        // The container is the central widget, and holds the stack of the two pages. The main window puts its sync
        // overlay on its central widget, so the overlay lies over the stack and over both pages, whichever shows.
        QWidget* const container{new QWidget};
        ContainerUndo undo{container, frame};
        container->setObjectName(QStringLiteral("fextContainer"));
        QVBoxLayout* const layout{new QVBoxLayout(container)};
        layout->setContentsMargins(0, 0, 0, 0);
        QStackedWidget* const stack{new QStackedWidget(container)};
        stack->setObjectName(QStringLiteral("fextStack"));
        layout->addWidget(stack);
        stack->addWidget(&frame);
        FextPage* const page{new FextPage(stack)};
        page->setObjectName(QStringLiteral("fextPage"));
        page->setAmountFormatter(fext::AmountFormatter(fext::DefaultUnit()));
        page->setPublisher(std::make_unique<FextWalletPublisher>(frame));
        stack->addWidget(page);
        stack->setCurrentWidget(&frame);
        // Windows that went leave their entries empty; they are dropped here.
        m_tabs.erase(std::remove_if(m_tabs.begin(), m_tabs.end(), [](const Tab& tab) { return !tab.page; }), m_tabs.end());
        m_tabs.push_back(Tab{page, stack, &frame, nullptr, nullptr});
        // In the program the page is made before the node is set up; a page made later gets the index at once.
        if (m_node_attached) {
            page->setStartOptions(m_start_options);
            page->setListDirectory(m_list_directory);
            page->attachRecord(opreturn::GetRecord());
        }
        undo.keep();
        return container;
    });
}

void FextExtension::addTabActions(BitcoinGUI& gui, QActionGroup& tabs)
{
    guarded(Hook::ADD_TAB_ACTIONS, [this, &gui, &tabs] {
        // A window without a wallet frame (-disablewallet) has no FEXT page, and so no FEXT tab.
        Tab* const tab{tabOf(gui)};
        if (!tab) return;
        if (!m_platform_style) {
            // The style the application chose for the main window's icons: -uiplatform, "other" for a name it does
            // not know.
            const std::string platform{gArgs.GetArg("-uiplatform", BitcoinGUI::DEFAULT_UIPLATFORM)};
            m_platform_style.reset(PlatformStyle::instantiate(platform == "macosx" ? QStringLiteral("macosx") :
                                                              platform == "windows" ? QStringLiteral("windows") :
                                                                                      QStringLiteral("other")));
        }
        QAction* const action{new QAction(m_platform_style->SingleColorIcon(QStringLiteral(":/icons/fext_letter")), tr("FEXT"), &gui)};
        action->setObjectName(QStringLiteral("fextAction"));
        action->setStatusTip(tr("Browse the messages written into the chain"));
        action->setToolTip(tr("Browse the messages written into the chain"));
        action->setCheckable(true);
        action->setShortcut(QKeySequence(Qt::ALT + Qt::Key_5));
        tabs.addAction(action);
        tab->action = action;
        // The number of new messages while the page is not seen, on the action and its toolbar button.
        fext::SafeConnect(tab->page.data(), &FextPage::unreadChanged, action, fext::GuardPlace::TAB_SWITCH,
                          [action](int count, bool cut) { ShowUnread(*action, count, cut); });

        // Whichever tab is chosen, the stack shows its page: the FEXT page for the FEXT action, the wallet frame
        // (which shows the right wallet page itself) for the others.
        const QPointer<QStackedWidget> stack{tab->stack};
        const QPointer<FextPage> page{tab->page};
        const QPointer<WalletFrame> frame{tab->frame};
        for (QAction* const other : tabs.actions()) {
            fext::SafeConnect(other, &QAction::toggled, action, fext::GuardPlace::TAB_SWITCH, [=](bool checked) {
                if (!checked || !stack || !page || !frame) return;
                if (other == action) {
                    stack->setCurrentWidget(page);
                    return;
                }
                if (!other->isEnabled() && stack->currentWidget() == page) {
                    // The last wallet was closed: the main window checks its Overview action, which it has just
                    // disabled. The FEXT page needs no wallet, so it stays, and its action is checked again.
                    QTimer::singleShot(0, action, [action] {
                        fext::Guard(fext::GuardPlace::TAB_SWITCH, [&] { action->setChecked(true); });
                    });
                    return;
                }
                stack->setCurrentWidget(frame);
            });
        }

        // With no wallet open, the main window disables every tab but this one. Its Overview tab leads to the page
        // where a wallet is created or opened, so it is made available again: without it the FEXT page has no way
        // back. This happens once the main window is done, since the lines above tell the closing of the last wallet
        // from a click by the disabled action. While the sync overlay disables all the tabs, Overview stays disabled
        // with them and comes back with them.
        QAction* const overview{tabs.actions().first()};
        fext::SafeConnect(overview, &QAction::changed, action, fext::GuardPlace::TAB_SWITCH, [overview, action] {
            if (overview->isEnabled()) return;
            QTimer::singleShot(0, action, [overview] {
                fext::Guard(fext::GuardPlace::TAB_SWITCH, [&] { overview->setEnabled(true); });
            });
        });
    });
}

void FextExtension::addToolBarActions(BitcoinGUI& gui, QToolBar& toolbar)
{
    guarded(Hook::ADD_TOOL_BAR_ACTIONS, [this, &gui, &toolbar] {
        Tab* const tab{tabOf(gui)};
        if (tab && tab->action) toolbar.addAction(tab->action);
    });
}

void FextExtension::followWallets()
{
    for (Tab& tab : m_tabs) {
        if (!tab.page || !tab.frame) continue;
        tab.page->walletChanged();
        WalletModel* const wallet{tab.frame->currentWalletModel()};
        OptionsModel* const options{wallet ? wallet->getOptionsModel() : nullptr};
        if (options && options != tab.unit_source) {
            // Every wallet shows amounts in the one unit of the GUI's options; a change of it reaches the page.
            const QPointer<FextPage> page{tab.page};
            const QPointer<WalletFrame> frame{tab.frame};
            fext::SafeConnect(options, &OptionsModel::displayUnitChanged, tab.page.data(), fext::GuardPlace::TAB_SWITCH, [page, frame](int unit) {
                if (page && frame) page->setAmountFormatter(fext::AmountFormatter(frame->currentWalletModel() ? unit : fext::DefaultUnit()));
            });
            tab.unit_source = options;
        }
        tab.page->setAmountFormatter(fext::AmountFormatter(options ? options->getDisplayUnit() : fext::DefaultUnit()));
    }
}

QString FextExtension::windowTitle(const QString& plain_title)
{
    return guarded(Hook::WINDOW_TITLE, plain_title, [this, &plain_title] {
        // The main window updates its title whenever its current wallet changes: the pages follow that wallet, which
        // pays for messages, and its display unit.
        followWallets();
        // "Ferrite Core - wallet - [testnet]" becomes "Ferrite Core FEXT - wallet - [testnet]".
        const QString name{QStringLiteral(PACKAGE_NAME)};
        if (!plain_title.startsWith(name)) return plain_title;
        return QString{name + QStringLiteral(" FEXT") + plain_title.mid(name.size())};
    });
}

QString FextExtension::usageHeader(const QString& plain_header)
{
    return guarded(Hook::USAGE_HEADER, plain_header, [&plain_header] {
        // "Usage:  ferrite-qt [command-line options]" names this program instead.
        QString header{plain_header};
        header.replace(QStringLiteral("ferrite-qt "), QStringLiteral("ferrite-qt-fext "));
        return header;
    });
}

void FextExtension::extendSendPage(SendCoinsDialog& dialog, QBoxLayout& layout, int index)
{
    guarded(Hook::EXTEND_SEND_PAGE, [&] {
        // The page is given its wallet, and put into the wallet's view, after this.
        const auto facts = [&dialog] {
            for (QWidget* widget{&dialog}; widget; widget = widget->parentWidget()) {
                WalletView* const view{qobject_cast<WalletView*>(widget)};
                if (view && view->getWalletModel()) return FextWalletPublisher::FactsOf(*view->getWalletModel());
            }
            // Not known yet: prepareSend asks the wallet that pays.
            fext::PublishFacts unknown;
            unknown.state = fext::PublishState::READY;
            unknown.max_bytes = fext::LEGACY_RELAY_BYTES;
            return unknown;
        };
        layout.insertWidget(index, new FextSendNote(facts, &dialog));
    });
}

WalletModel::SendCoinsReturn FextExtension::prepareSend(SendCoinsDialog& dialog, WalletModel& model,
    WalletModelTransaction& transaction, const CCoinControl& coin_control)
{
    // On an error nothing may be sent, so the fallback is a failure, never OK.
    return guarded(Hook::PREPARE_SEND, WalletModel::SendCoinsReturn{WalletModel::TransactionCreationFailed}, [&] {
        const FextSendNote* const note{NoteField(dialog)};
        // Without a note, exactly the call the Send page makes without an extension.
        if (!note || note->isBlank()) return model.prepareTransaction(transaction, coin_control);
        const QString problem{note->problem()};
        if (!problem.isEmpty()) {
            Q_EMIT model.message(tr("Send Coins"), problem, CClientUIInterface::MSG_ERROR);
            return WalletModel::SendCoinsReturn{WalletModel::TransactionCreationFailed};
        }
        return FextWalletPublisher::PreparePayment(model, transaction, coin_control, note->bytes());
    });
}

void FextExtension::describeSend(SendCoinsDialog& dialog, WalletModelTransaction& transaction,
    QString& question, QString& informative, QString& detailed)
{
    guarded(Hook::DESCRIBE_SEND, [&] {
        // What the transaction holds, not what the field does.
        if (!transaction.getWtx()) return;
        const std::vector<unsigned char> note{FextWalletPublisher::NoteOf(*transaction.getWtx())};
        // Longer notes have their own bounded, plain-text view in the payment confirmation.
        if (!note.empty() && note.size() <= fext::LEGACY_RELAY_BYTES) FextSendNote::Describe(note, informative, detailed);
    });
}

GuiExtension::Review FextExtension::reviewSend(SendCoinsDialog& dialog, WalletModel& model, WalletModelTransaction& transaction)
{
    return guarded(Hook::REVIEW_SEND, Review::CANCEL, [&] {
        if (!transaction.getWtx()) return Review::CANCEL;
        const auto bytes = FextWalletPublisher::NoteOf(*transaction.getWtx());
        const CAmount fee{transaction.getTransactionFee()};
        // Unsigned proposals keep the PSBT review. A note cannot accompany such a proposal.
        if (model.wallet().privateKeysDisabled() || (bytes.size() <= fext::LEGACY_RELAY_BYTES && fee < fext::HIGH_FEE)) return Review::DEFAULT;

        const OptionsModel* const options{model.getOptionsModel()};
        const auto amount = fext::AmountFormatter(options ? options->getDisplayUnit() : fext::DefaultUnit());
        QStringList recipients;
        for (const auto& payee : transaction.getRecipients()) {
            recipients << tr("%1 to %2").arg(amount(payee.amount), payee.address);
        }
        const bool accepted = FextSendNote::Confirm(&dialog, model.getDisplayName(), recipients, bytes,
                                                    fee, transaction.getTotalTransactionAmount() + fee, SEND_CONFIRM_DELAY, amount);
        return accepted ? Review::ACCEPT : Review::CANCEL;
    });
}

std::unique_ptr<GuiExtension::SendGuard> FextExtension::guardSend(SendCoinsDialog& dialog, WalletModel& model, WalletModelTransaction& transaction)
{
    return guarded(Hook::GUARD_SEND, std::unique_ptr<SendGuard>{}, [&]() -> std::unique_ptr<SendGuard> {
        if (!transaction.getWtx()) return nullptr;
        const auto bytes = FextWalletPublisher::NoteOf(*transaction.getWtx());
        const FextSendNote* const note{NoteField(dialog)};
        const bool note_active{!bytes.empty() || (note && !note->isBlank())};
        const bool high_fee{transaction.getTransactionFee() >= fext::HIGH_FEE};
        if (!note_active && !high_fee) return std::make_unique<SendGuard>();
        if (note_active && (!note || !note->problem().isEmpty() || note->bytes() != bytes)) {
            Q_EMIT model.message(tr("Send Coins"), tr("The public note changed. Review the payment again."), CClientUIInterface::MSG_ERROR);
            return nullptr;
        }
        // A queued wallet switch can hide the originating page while a modal review runs.
        for (QWidget* widget{&dialog}; widget; widget = widget->parentWidget()) {
            auto* frame = qobject_cast<WalletFrame*>(widget);
            if (!frame) continue;
            auto* current = frame->currentWalletView();
            if (!current || current->getWalletModel() != &model) {
                Q_EMIT model.message(tr("Send Coins"), tr("The selected wallet changed. Review the payment again."), CClientUIInterface::MSG_ERROR);
                return nullptr;
            }
            break;
        }
        if (!note_active) return std::make_unique<SendGuard>();
        return FextWalletPublisher::GuardPayment(model, *transaction.getWtx());
    });
}

void FextExtension::clearSendPage(SendCoinsDialog& dialog)
{
    guarded(Hook::CLEAR_SEND_PAGE, [&dialog] {
        if (FextSendNote* const note{NoteField(dialog)}) note->clear();
    });
}
