// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QT_FEXT_FEXTEXTENSION_H
#define BITCOIN_QT_FEXT_FEXTEXTENSION_H

#include <opreturn/options.h>
#include <qt/fext/fextsettings.h>
#include <qt/guiextension.h>

#include <memory>
#include <vector>

#include <QCoreApplication>
#include <QPointer>
#include <QString>

#ifndef ENABLE_WALLET
#error "ferrite-qt-fext is built only with the wallet"
#endif

class FextPage;
class OptionsModel;
class PlatformStyle;

QT_BEGIN_NAMESPACE
class QAction;
class QSettings;
class QStackedWidget;
QT_END_NAMESPACE

/**
 * What ferrite-qt-fext adds to the GUI of ferrite-qt:
 *  - the FEXT tab: wrapCentralWidget puts the wallet frame and the FEXT page (fextpage.h) in a stack in the middle
 *    of the main window, addTabActions adds the FEXT tab action, which switches the stack, and addToolBarActions
 *    puts it on the toolbar, right of Transactions;
 *  - the start options of the OP_RETURN index, which attachNode works out with the FEXT tab's stored choices and
 *    hands to the index that init has made, before it hands the index to the page;
 *  - the program's name, in the window title and in the usage line of the command-line help;
 *  - a field for a public note on the Send page (fextsendnote.h).
 * The page gets a publisher (fextwalletpublisher.h), with which it sends messages from the window's current wallet. The
 * Send page is ferrite-qt's but for the note: a payment without one is built with WalletModel::prepareTransaction, as
 * there, and one with a note by FextWalletPublisher::PreparePayment.
 *
 * Who owns what. Each main window owns its FEXT page; the extension keeps only weak pointers to the pages and to
 * the widgets around them, so that a window can go at any time. The index belongs to the node's chain client,
 * which init starts and stops; the extension holds no reference to it, and the page lets go of it when the
 * program quits (QCoreApplication::aboutToQuit) or when the page goes. The extension is a static of the
 * program's main, destroyed after the windows and the application, so it stops no thread and touches no widget
 * when it goes.
 *
 * No exception leaves a hook: each body runs inside a guard that catches every exception, writes one line to the
 * log and then gives what ferrite-qt would have: the bare wallet frame (with nothing of the FEXT tab left behind),
 * the title or usage line it was given, TransactionCreationFailed for the Send page's transaction, and nothing for
 * the other hooks.
 *
 * Every hook runs on the GUI thread.
 */
class FextExtension : public GuiExtension
{
    Q_DECLARE_TR_FUNCTIONS(FextExtension)

public:
    //! The hooks, in the order of GuiExtension. A hook's name in the log comes from this order.
    enum class Hook {
        ATTACH_NODE,
        WRAP_CENTRAL_WIDGET,
        ADD_TAB_ACTIONS,
        ADD_TOOL_BAR_ACTIONS,
        WINDOW_TITLE,
        USAGE_HEADER,
        EXTEND_SEND_PAGE,
        PREPARE_SEND,
        DESCRIBE_SEND,
        CLEAR_SEND_PAGE,
        GUARD_SEND,
        REVIEW_SEND,
        //! Not a hook: the number of hooks. It stays last.
        COUNT,
    };

    void attachNode(NodeContext& node) override;
    QWidget* wrapCentralWidget(BitcoinGUI& gui, WalletFrame& frame) override;
    void addTabActions(BitcoinGUI& gui, QActionGroup& tabs) override;
    void addToolBarActions(BitcoinGUI& gui, QToolBar& toolbar) override;
    QString windowTitle(const QString& plain_title) override;
    QString usageHeader(const QString& plain_header) override;
    void extendSendPage(SendCoinsDialog& dialog, QBoxLayout& layout, int index) override;
    WalletModel::SendCoinsReturn prepareSend(SendCoinsDialog& dialog, WalletModel& model,
        WalletModelTransaction& transaction, const CCoinControl& coin_control) override;
    void describeSend(SendCoinsDialog& dialog, WalletModelTransaction& transaction,
        QString& question, QString& informative, QString& detailed) override;
    Review reviewSend(SendCoinsDialog& dialog, WalletModel& model, WalletModelTransaction& transaction) override;
    std::unique_ptr<SendGuard> guardSend(SendCoinsDialog& dialog, WalletModel& model, WalletModelTransaction& transaction) override;
    void clearSendPage(SendCoinsDialog& dialog) override;

    /**
     * The FEXT tab's choices for the OP_RETURN record stored in the GUI settings: whether to keep it (fext/record,
     * a boolean), whether to keep its list of unconfirmed outputs (fext/mempool, a boolean) and its size limit in
     * MiB (fext/maxSize, a whole number), each read in the form QSettings stores it in (fext::ReadStoredChoices). A
     * value of another type counts as no choice; whether a size limit may be set is for the record's options to say
     * (opreturn::ResolveOptions).
     */
    static opreturn::StoredChoices ReadStoredChoices(const QSettings& settings);

    //! Shows the number of new messages of the FEXT page on its tab action and its toolbar button (FextPage::unreadChanged).
    static void ShowUnread(QAction& action, int count, bool cut);

    FextExtension();
    ~FextExtension();

protected:
    //! Called first inside each hook's guard. It does nothing; a test overrides it to make a hook throw.
    virtual void enterHook(Hook hook) {}

private:
    template <typename Result, typename Body>
    Result guarded(Hook hook, Result fallback, Body body);
    template <typename Body>
    void guarded(Hook hook, Body body);

    //! The FEXT tab of one main window: its page, the stack it is in, the wallet frame beside it, its tab action
    //! and the options model whose display unit the page follows. Null once the window has gone.
    struct Tab {
        QPointer<FextPage> page;
        QPointer<QStackedWidget> stack;
        QPointer<WalletFrame> frame;
        QPointer<QAction> action;
        QPointer<OptionsModel> unit_source;
    };
    //! The tab of a main window, or null.
    Tab* tabOf(const BitcoinGUI& gui);
    //! The page of each live tab follows its window's current wallet: it pays for messages, and its display unit is the
    //! page's, or FEC with none.
    void followWallets();

    std::vector<Tab> m_tabs;
    //! attachNode has run: a page made after it gets the index at once, and the options the program started with.
    bool m_node_attached{false};
    fext::StartOptions m_start_options;
    //! The directory of the hidden and muted lists, which pages read when they are handed the index.
    QString m_list_directory;
    //! The style of the tab action's icon, as the main window makes its own (made at the first tab action).
    std::unique_ptr<const PlatformStyle> m_platform_style;
};

#endif // BITCOIN_QT_FEXT_FEXTEXTENSION_H
