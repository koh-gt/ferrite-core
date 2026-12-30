// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <qt/fext/fextpage.h>

#include <chainparams.h>
#include <qt/fext/displaytext.h>
#include <qt/fext/fextbanner.h>
#include <qt/fext/fextbannerarea.h>
#include <qt/fext/fextcarddelegate.h>
#include <qt/fext/fextcomposer.h>
#include <qt/fext/fextmessageactions.h>
#include <qt/fext/fextmessagedelegate.h>
#include <qt/fext/fextmessagemodel.h>
#include <qt/fext/fextsortbar.h>
#include <qt/fext/fextstyle.h>
#include <qt/fext/fexttableview.h>
#include <qt/fext/fexttexts.h>
#include <qt/fext/safeconnect.h>
#include <qt/forms/ui_fextpage.h>
#include <qt/guiutil.h>

#include <algorithm>
#include <cassert>
#include <cstdint>
#include <limits>
#include <utility>
#include <vector>

#include <QAction>
#include <QActionGroup>
#include <QButtonGroup>
#include <QComboBox>
#include <QCoreApplication>
#include <QEvent>
#include <QFontMetrics>
#include <QHeaderView>
#include <QItemSelectionModel>
#include <QKeySequence>
#include <QLabel>
#include <QLineEdit>
#include <QLocale>
#include <QMenu>
#include <QPointer>
#include <QPushButton>
#include <QScrollArea>
#include <QScrollBar>
#include <QSettings>
#include <QShortcut>
#include <QThread>
#include <QToolButton>

namespace {

using fext::GuardPlace;
using fext::SortKey;
using fext::SortOrder;
using opreturn::State;

//! How often the page asks the index's state while the index sends no notifications (off or failed).
constexpr int STATUS_POLL_MS{1000};
//! The share of the table's width (in percent) the message column keeps: Size and Fee are hidden, then Paid by is
//! shortened, and then the other columns narrow (unless the user set their widths), while they would leave it less.
constexpr int MESSAGE_SHARE{40};
//! Below this width Paid by is shortened whatever the columns leave.
constexpr int SHORT_PAYER_WIDTH{700};
//! The lines of the introduction shown at least, however small the page.
constexpr int INTRO_MIN_LINES{4};
//! How often the page looks whether a guard of the tab caught an exception (fext::GuardCatches()).
constexpr int GUARD_LOOK_MS{1000};
//! A mebibyte: the size limit is shown and stored in MiB, and the index takes it in bytes.
constexpr uint64_t MIB{uint64_t{1} << 20};
//! How long after a choice of a switch the page shows the facts again: a little after the hold has ended, so that
//! the switch then shows what the index reports.
constexpr int HOLD_LOOK_MS{FextPendingSwitch::HOLD_MS + 100};
//! The GUI settings key of the table's columns: their order, widths and which are hidden (QHeaderView::saveState).
QString TableStateKey()
{
    return QStringLiteral("fext/tableState");
}

//! The default width of each column in pixels, in the order of FextMessageModel::Column; the message stretches.
constexpr int COLUMN_WIDTHS[FextMessageModel::COLUMN_COUNT]{24, 120, 80, 190, 300, 70, 90, 140, 50, 100};
static_assert(FextMessageModel::COLUMN_COUNT == 10, "a width for every column");
//! The room a cell leaves beside its text (the style's margins, 3 pixels on either side), with some to spare.
constexpr int CELL_PADDING{10};

//! A column's default width: that of COLUMN_WIDTHS, which suits the usual desktop font sizes, or more where the fonts
//! are larger, so that neither its header nor the widest texts its cells often show are cut. The message stretches
//! into what is left.
int DefaultWidth(const QTableView& view, const FextMessageModel& model, int column)
{
    // The state column's header is empty and never holds the arrow of a sorted column, for which the hint leaves room.
    if (column == FextMessageModel::STATE_COLUMN) return std::max(COLUMN_WIDTHS[column], view.horizontalHeader()->minimumSectionSize());
    int width{std::max(COLUMN_WIDTHS[column], view.horizontalHeader()->sectionSizeHint(column))};
    if (column == FextMessageModel::MESSAGE_COLUMN) return width;
    // Measured in the font the cells are drawn in: a fixed-pitch column's font takes what it leaves open from the
    // view's, as the delegate's does.
    const QFontMetrics metrics{FextMessageModel::FixedPitchColumn(column) ? fext::FixedPitchFont().resolve(view.font()) : view.font()};
    for (const QString& text : model.widestTexts(column)) width = std::max(width, GUIUtil::TextWidth(metrics, text) + CELL_PADDING);
    return width;
}

QString Number(int64_t number)
{
    return QLocale().toString(qlonglong(number));
}

} // namespace

FextPage::FextPage(QWidget* parent)
    : QWidget(parent), ui(new Ui::FextPage), m_model(new FextMessageModel(this)), m_sorted(new FextSortedModel(m_model, this)), m_delegate(new FextMessageDelegate(this)),
      m_card_delegate(new FextCardDelegate(this)), m_view_buttons(new QButtonGroup(this)), m_page_menu(new QMenu(this)),
      m_guard_catches_at_start(fext::GuardCatches().load()), m_guard_catches_seen(m_guard_catches_at_start),
      m_actions(new FextMessageActions(this, m_model))
{
    ui->setupUi(this);

    FextBannerArea* const banners{ui->bannerArea};
    fext::SafeConnect(banners, &FextBannerArea::rebuildClicked, this, GuardPlace::PAGE, [this] { rebuild(); });
    fext::SafeConnect(banners, &FextBannerArea::historyClicked, this, GuardPlace::PAGE, [this] { openHistory(); });
    fext::SafeConnect(banners, &FextBannerArea::whyClicked, this, GuardPlace::PAGE, [this] { explainMissingHistory(); });

    m_status_timer.setInterval(STATUS_POLL_MS);
    fext::SafeConnect(&m_status_timer, &QTimer::timeout, this, GuardPlace::PAGE, [this] { refreshStatus(); });
    // One atomic read a second, and the banners only when the count grew.
    m_guard_timer.setInterval(GUARD_LOOK_MS);
    fext::SafeConnect(&m_guard_timer, &QTimer::timeout, this, GuardPlace::PAGE, [this] {
        if (fext::GuardCatches().load() != m_guard_catches_seen) updateBanners();
    });
    m_guard_timer.start();

    setUpTable();
    setUpCards();
    for (FextTableView* const list : {ui->tableView, ui->cardView}) m_actions->addView(list);
    m_actions->setTextView(ui->tableView);
    setUpViewSwitch();
    setUpPageMenu();
    m_actions->addToPageMenu(m_page_menu, [this] { return shownView(); });
    // Precise: a coarse timer may fire a little early, while the hold has not ended yet.
    m_hold_timer.setSingleShot(true);
    m_hold_timer.setTimerType(Qt::PreciseTimer);
    m_hold_timer.setInterval(HOLD_LOOK_MS);
    fext::SafeConnect(&m_hold_timer, &QTimer::timeout, this, GuardPlace::PAGE, [this] { refreshStatus(); });
    // The tab's settings, each checked as it is read (a bad stored value is replaced by its default).
    QSettings settings;
    m_settings = fext::ReadTabSettings(settings);
    if (m_settings.view != m_view) showView(m_settings.view);
    for (FextTableView* const list : {ui->tableView, ui->cardView}) list->setFollowNewest(m_settings.follow_newest);
    setUpIntroCard(m_settings.intro_shown);
    setUpSearch();
    setUpModeration();
    setUpSort();
    fext::SafeConnect(m_model, &FextMessageModel::unreadChanged, this, GuardPlace::PAGE, [this] { emitUnread(); });
    updateBanners();
    fext::TestFaultAt(fext::TestFault::PAGE_CONSTRUCTED);
}

FextPage::~FextPage()
{
    shutdown();
    // The dialogs go first, while the page they signal is still whole.
    delete m_history.data();
    delete m_settings_dialog.data();
    delete m_moderation_dialog.data();
    // QWidget's destructor runs after this one and makes the page's widgets signal: it hides a page shown as a window
    // before it deletes them, and the table then lays out its header again (a column just shown or hidden is resized,
    // and its header sends sectionResized). Nothing of theirs may reach the page once its members are gone.
    for (QObject* const child : findChildren<QObject*>()) QObject::disconnect(child, nullptr, this, nullptr);
    delete ui;
}

FextTableView* FextPage::tableView() const
{
    return ui->tableView;
}

FextTableView* FextPage::cardView() const
{
    return ui->cardView;
}

FextTableView* FextPage::listView(fext::ListView view) const
{
    return view == fext::ListView::CARDS ? ui->cardView : ui->tableView;
}

void FextPage::setUpTable()
{
    FextTableView* const view{ui->tableView};
    view->setItemDelegate(m_delegate);
    // The rows that the user expands: the delegate draws them, and its arrow asks for them.
    m_delegate->setExpandedRows(&view->expandedRows());
    fext::SafeConnect(m_delegate, &FextMessageDelegate::expandClicked, this, GuardPlace::PAGE,
                      [view](const QModelIndex& index) { view->setExpanded(index.row(), !view->isExpanded(index.row())); });
    view->setMessageModel(m_model);
    // Every other row is one line high and the same height, which keeps a list of millions of rows cheap for Qt.
    view->verticalHeader()->hide();
    view->verticalHeader()->setSectionResizeMode(QHeaderView::Fixed);
    // Some styles have a header no lower than its own font and wide margins, a little more than such a row is high.
    view->verticalHeader()->setMinimumSectionSize(1);
    view->verticalHeader()->setDefaultSectionSize(fext::RowHeight(view->font()));
    view->setVerticalScrollMode(QAbstractItemView::ScrollPerPixel);
    view->setSelectionBehavior(QAbstractItemView::SelectRows);
    view->setSelectionMode(QAbstractItemView::ExtendedSelection);
    view->setAlternatingRowColors(true);
    view->setShowGrid(false);
    view->setWordWrap(false);
    view->setTextElideMode(Qt::ElideRight);
    view->setTabKeyNavigation(false);
    // Nothing is dragged out of the list and nothing dropped into it.
    view->setDragEnabled(false);
    view->setAcceptDrops(false);
    view->setDragDropMode(QAbstractItemView::NoDragDrop);

    QHeaderView* const header{view->horizontalHeader()};
    header->setAccessibleName(tr("Columns of the message list"));
    header->setHighlightSections(false);
    header->setStretchLastSection(false);
    header->setSectionResizeMode(QHeaderView::Interactive);
    // The style's minimum follows the font's widest glyph, which can be wide indeed: a row's height is enough.
    header->setMinimumSectionSize(fext::RowHeight(view->font()));
    setDefaultWidths();
    header->setSectionResizeMode(FextMessageModel::STATE_COLUMN, QHeaderView::Fixed);
    header->setSectionResizeMode(FextMessageModel::MESSAGE_COLUMN, QHeaderView::Stretch);
    m_hidden_columns = {FextMessageModel::TRANSACTION_COLUMN, FextMessageModel::OUTPUT_COLUMN, FextMessageModel::BURNED_COLUMN};
    restoreTableState();
    m_model->setIconColor(view->palette().color(QPalette::Text));
    view->viewport()->installEventFilter(this);
    applyColumns();
    // The column menu opens on a right click of the header, or with the menu key once Tab has reached it.
    header->setFocusPolicy(Qt::TabFocus);
    header->setContextMenuPolicy(Qt::CustomContextMenu);
    fext::SafeConnect(header, &QHeaderView::customContextMenuRequested, this, GuardPlace::PAGE,
                      [this](const QPoint& position) { showColumnMenu(position); });
    fext::SafeConnect(header, &QHeaderView::sectionResized, this, GuardPlace::PAGE,
                      [this, header](int column, int old_width, int new_width) {
                          // The user widened or narrowed a column. The message column follows the page's width and
                          // the state column the font, by themselves. A width that comes from 0 or goes to it is a
                          // column shown or hidden (by the column menu, which says so itself, by the page for room, or
                          // by the header as it lays its hidden columns out again after the list's rows moved), never
                          // a drag, which stops at the header's minimum.
                          if (old_width == 0 || new_width == 0) return;
                          if (!m_applying_columns && header->sectionResizeMode(column) == QHeaderView::Interactive) m_table_changed = true;
                      });

    // The screen's rows are told to the model once the view has laid itself out and kept its place: a change of the
    // scroll bar's range comes before the view scrolls back to the rows it showed.
    m_viewport_timer.setSingleShot(true);
    m_viewport_timer.setInterval(0);
    fext::SafeConnect(&m_viewport_timer, &QTimer::timeout, this, GuardPlace::PAGE, [this] { updateViewport(); });
    for (FextTableView* const list : {ui->tableView, ui->cardView}) {
        fext::SafeConnect(list->verticalScrollBar(), &QScrollBar::valueChanged, this, GuardPlace::PAGE, [this](int) { m_viewport_timer.start(); });
        fext::SafeConnect(list->verticalScrollBar(), &QScrollBar::rangeChanged, this, GuardPlace::PAGE, [this](int, int) { m_viewport_timer.start(); });
        // Enter or a double click on a row whose read failed reads it again.
        fext::SafeConnect(list, &QAbstractItemView::activated, this, GuardPlace::PAGE,
                          [this](const QModelIndex& index) { if (!m_sorted_shown) m_model->retryRow(index.row()); });
    }
}

void FextPage::setUpCards()
{
    FextTableView* const view{ui->cardView};
    view->setItemDelegate(m_card_delegate);
    view->setSpanRows(false);
    // One card per row, every card of one height, as in the table: a list of millions of cards stays cheap for Qt.
    view->horizontalHeader()->hide();
    view->horizontalHeader()->setStretchLastSection(false);
    view->verticalHeader()->hide();
    view->verticalHeader()->setSectionResizeMode(QHeaderView::Fixed);
    view->setRowHeight(&FextCardDelegate::CardHeight);
    view->setVerticalScrollMode(QAbstractItemView::ScrollPerPixel);
    view->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    view->setSelectionBehavior(QAbstractItemView::SelectRows);
    view->setSelectionMode(QAbstractItemView::ExtendedSelection);
    view->setAlternatingRowColors(true);
    view->setShowGrid(false);
    view->setWordWrap(false);
    view->setTabKeyNavigation(false);
    view->setDragEnabled(false);
    view->setAcceptDrops(false);
    view->setDragDropMode(QAbstractItemView::NoDragDrop);
    // Only the view shown holds the model; the table is shown first.
    view->setMessageModel(nullptr);
}

void FextPage::setUpViewSwitch()
{
    m_view_buttons->setExclusive(true);
    m_view_buttons->addButton(ui->viewTableButton);
    m_view_buttons->addButton(ui->viewCardsButton);
    // The arrow keys move the focus between the two buttons. Qt 5.9, which the releases use, moves it only between
    // buttons that are auto-exclusive (newer Qt also between the buttons of an exclusive group), so both buttons are
    // auto-exclusive too. The group still decides which button is checked.
    ui->viewTableButton->setAutoExclusive(true);
    ui->viewCardsButton->setAutoExclusive(true);
    fext::SafeConnect(ui->viewTableButton, &QToolButton::clicked, this, GuardPlace::PAGE, [this](bool) { showView(fext::ListView::TABLE); });
    fext::SafeConnect(ui->viewCardsButton, &QToolButton::clicked, this, GuardPlace::PAGE, [this](bool) { showView(fext::ListView::CARDS); });
    QShortcut* const toggle{new QShortcut(QKeySequence(Qt::CTRL + Qt::SHIFT + Qt::Key_V), this)};
    toggle->setContext(Qt::WidgetWithChildrenShortcut);
    fext::SafeConnect(toggle, &QShortcut::activated, this, GuardPlace::PAGE, [this] {
        showView(m_view == fext::ListView::TABLE ? fext::ListView::CARDS : fext::ListView::TABLE);
    });
}

void FextPage::setUpPageMenu()
{
    ui->pageMenuButton->setMenu(m_page_menu);
    QAction* const history{m_page_menu->addAction(tr("History on this computer…"))};
    history->setObjectName(QStringLiteral("historyAction"));
    fext::SafeConnect(history, &QAction::triggered, this, GuardPlace::PAGE, [this](bool) { openHistory(); });
    QAction* const settings{m_page_menu->addAction(tr("FEXT settings…"))};
    settings->setObjectName(QStringLiteral("settingsAction"));
    fext::SafeConnect(settings, &QAction::triggered, this, GuardPlace::PAGE, [this](bool) { openSettings(); });
}

void FextPage::showView(fext::ListView view)
{
    QSettings settings;
    fext::WriteView(settings, view);
    m_settings.view = view;
    showSettingsFacts();
    ui->viewTableButton->setChecked(view == fext::ListView::TABLE);
    ui->viewCardsButton->setChecked(view == fext::ListView::CARDS);
    if (view == m_view) return;
    // The cards are always in chain order.
    leaveSorted(true);
    FextTableView* const from{listView(m_view)};
    FextTableView* const to{listView(view)};
    // Where the list is, what is selected and the current row. The model and its rows are the same for both views
    // and nothing changes them during the switch, so the rows keep their numbers.
    const FextTableView::Place place{from->place()};
    const QItemSelection selection{from->selectionModel()->selection()};
    const int current_row{from->currentIndex().row()};
    const bool had_focus{from->hasFocus()};
    // A choice that waits for rows of a list read anew goes on waiting in the other view.
    const bool choice_waits{from->choiceWaits()};
    FextTableView::Choice choice{from->choice()};
    if (m_view == fext::ListView::TABLE) {
        saveTableState();
        m_table_columns = ui->tableView->horizontalHeader()->saveState();
    }
    from->setMessageModel(nullptr);
    m_view = view;
    attachModel(view);
    to->restorePlace(place);
    to->selectionModel()->select(selection, QItemSelectionModel::Select | QItemSelectionModel::Rows);
    const int current_column{view == fext::ListView::CARDS ? FextMessageModel::CARD_COLUMN : FextMessageModel::MESSAGE_COLUMN};
    if (current_row >= 0) {
        // A view scrolls to its current row when it is shown after the row was set (Qt's auto-scroll), which would
        // move the place it is given: the row is set without that.
        to->setAutoScroll(false);
        to->selectionModel()->setCurrentIndex(m_model->index(current_row, current_column), QItemSelectionModel::NoUpdate);
        to->setAutoScroll(true);
    }
    if (choice_waits) {
        choice.current_column = current_column;
        to->restoreChoice(choice);
    }
    ui->listStack->setCurrentWidget(to);
    if (had_focus) to->setFocus();
    m_viewport_timer.start();
}

void FextPage::attachModel(fext::ListView view)
{
    m_model->setCardsShown(view == fext::ListView::CARDS);
    FextTableView* const list{listView(view)};
    list->setMessageModel(m_model);
    QHeaderView* const header{list->horizontalHeader()};
    if (view == fext::ListView::CARDS) {
        // One column, as wide as the view, holds the whole card.
        for (int column = 0; column < FextMessageModel::COLUMN_COUNT; ++column) header->setSectionHidden(column, column != FextMessageModel::CARD_COLUMN);
        header->setSectionResizeMode(FextMessageModel::CARD_COLUMN, QHeaderView::Stretch);
        return;
    }
    // The table's columns as they were before the cards were shown: their widths, order and the user's choice.
    restoreColumns();
}

void FextPage::restoreColumns()
{
    QHeaderView* const header{ui->tableView->horizontalHeader()};
    m_applying_columns = true;
    header->restoreState(m_table_columns);
    header->setSectionResizeMode(FextMessageModel::STATE_COLUMN, QHeaderView::Fixed);
    header->setSectionResizeMode(FextMessageModel::MESSAGE_COLUMN, QHeaderView::Stretch);
    // A state kept before the header had its arrow, or by a version without one, hides it.
    header->setSortIndicatorShown(true);
    m_applying_columns = false;
    showSortArrow();
    // The font may have changed while the cards were shown.
    if (!m_table_changed) setDefaultWidths();
    applyColumns();
}

void FextPage::attachRecord(std::shared_ptr<interfaces::OpReturnRecord> record)
{
    if (!record || m_record || m_shut_down) return;
    fext::RegisterLoaderMetaTypes();
    try {
        m_record = std::move(record);
        // The index calls these on threads of its own, possibly while the page goes: they hold only the relay, which
        // reaches the page as long as it lives, and they only post. The loader first: it is what can fail to start.
        m_relay = std::make_shared<FextRelay>(this);
        const std::shared_ptr<FextRelay> relay{m_relay};
        m_loader = std::make_unique<FextLoader>(m_record, m_relay);
        m_changed_handler = m_record->handleChanged([relay](const opreturn::RecordChange& change) {
            fext::Guard(GuardPlace::NOTIFICATION, [&] { relay->postRecordChange(change); });
        });
        m_mempool_handler = m_record->handleMempoolChanged([relay] {
            fext::Guard(GuardPlace::NOTIFICATION, [&] { relay->postMempoolChange(); });
        });
        // When the program quits, before the node is shut down.
        if (QCoreApplication* const application{QCoreApplication::instance()}) {
            m_quit_connection = fext::SafeConnect(application, &QCoreApplication::aboutToQuit, this, GuardPlace::PAGE, [this] { shutdown(); });
        }
        // Listening first and looking second, so that no change between the two goes unnoticed.
        m_status = m_record->getStatus();
        // The hidden and muted lists before the first read, so that nothing hidden shows for a moment: the model's
        // filter follows them (applyRules, through FextModeration::changed).
        m_moderation->load(m_list_directory);
        m_model->start(m_loader.get(), m_record.get());
        m_actions->attachRecord(m_record);
        m_sorted->start(m_record);
        m_had_record = true;
    } catch (...) {
        // Nothing of a half-made attachment stays: no listener with the index, no loader, the page as it was.
        detach();
        throw;
    }
    updateBanners();
    // The program makes the page as the hidden second page of a stack, and a page that was never shown gets no show
    // or hide event: it begins counting now, from its first read, not when the user first opens the tab (unless the
    // status says that the node is still catching up).
    updateUnreadCounting();
    m_viewport_timer.start();
}

void FextPage::detach()
{
    if (m_relay) m_relay->clear();
    if (m_changed_handler) m_changed_handler->disconnect();
    if (m_mempool_handler) m_mempool_handler->disconnect();
    m_changed_handler.reset();
    m_mempool_handler.reset();
    QObject::disconnect(m_quit_connection);
    m_model->stop();
    m_sorted->stop();
    m_actions->detach();
    if (m_loader) m_loader->stop();
    m_loader.reset();
    m_relay.reset();
    m_record.reset();
}

void FextPage::setAmountFormatter(std::function<QString(CAmount)> formatter)
{
    m_actions->setAmountFormatter(formatter);
    m_model->setAmountFormatter(formatter);
    m_sorted->refreshCells();
    if (m_composer) m_composer->setAmountFormatter(formatter);
    m_amount_formatter = std::move(formatter);
}

void FextPage::setPublisher(std::unique_ptr<FextPublisher> publisher)
{
    if (!publisher || m_composer || m_shut_down) return;
    m_composer = new FextComposer(std::move(publisher), this);
    m_composer->setObjectName(QStringLiteral("composer"));
    m_composer->setAmountFormatter(m_amount_formatter);
    ui->pageLayout->addWidget(m_composer);
    QWidget::setTabOrder(ui->cardView, m_composer->edit());
    QWidget::setTabOrder(m_composer->edit(), m_composer->removeButton());
    QWidget::setTabOrder(m_composer->removeButton(), m_composer->coinsButton());
    QWidget::setTabOrder(m_composer->coinsButton(), m_composer->feeButton());
    QWidget::setTabOrder(m_composer->feeButton(), m_composer->sendButton());
    fext::SafeConnect(m_composer, &FextComposer::sending, this, GuardPlace::PAGE, [this](const uint256& txid) {
        if (m_record && !m_shut_down) m_record->markOwn(txid);
    });
    fext::SafeConnect(m_composer, &FextComposer::sent, this, GuardPlace::PAGE, [this] { showNewest(); });
    updateComposer();
}

void FextPage::walletChanged()
{
    if (m_composer) m_composer->refresh();
}

void FextPage::updateComposer()
{
    if (!m_composer) return;
    const bool unconfirmed_kept{m_record && m_record->getMempoolSnapshot()};
    const State state{m_status.state};
    const bool record_kept{m_record && state != State::OFF && state != State::STOPPING && state != State::STOPPED && state != State::FAILED};
    m_composer->setNodeState(m_status.node_known && m_status.initial_download,
                             unconfirmed_kept ? FextComposer::ShownIn::LIST_NOW : record_kept ? FextComposer::ShownIn::LIST_LATER : FextComposer::ShownIn::NOWHERE_YET);
}

void FextPage::showNewest()
{
    if (m_shut_down) return;
    // A search would hide the message, and a jump to a message found has nothing more to select.
    m_search_bar->typeText({});
    runSearch(false);
    leaveSorted(false);
    m_select_found = false;
    FextTableView* const view{shownView()};
    view->forgetChoice();
    view->restorePlace(FextTableView::Place{});
    // A list read around an older message may end before the newest one.
    if (!m_model->reachesNewestEnd()) m_model->setFilter(rulesFilter());
}

void FextPage::setStartOptions(const fext::StartOptions& options)
{
    m_start_options = options;
    updateBanners();
    showHistoryFacts();
    showSettingsFacts();
}

void FextPage::refreshStatus()
{
    if (!m_record || m_shut_down) return;
    m_status = m_record->getStatus();
    updateBanners();
    showHistoryFacts();
    showSettingsFacts();
    // Whether the node is still catching up.
    updateUnreadCounting();
}

void FextPage::openSettings()
{
    if (!m_settings_dialog) {
        // A child of the page, as the history dialog.
        m_settings_dialog = new FextSettingsDialog(this);
        m_settings_dialog->setAttribute(Qt::WA_DeleteOnClose);
        fext::SafeConnect(m_settings_dialog.data(), &FextSettingsDialog::viewChosen, this, GuardPlace::PAGE, [this](fext::ListView view) { showView(view); });
        fext::SafeConnect(m_settings_dialog.data(), &FextSettingsDialog::showUnreadChosen, this, GuardPlace::PAGE, [this](bool show) { chooseShowUnread(show); });
        fext::SafeConnect(m_settings_dialog.data(), &FextSettingsDialog::mempoolSwitched, this, GuardPlace::PAGE, [this](bool show) { switchMempool(show); });
        fext::SafeConnect(m_settings_dialog.data(), &FextSettingsDialog::followNewestChosen, this, GuardPlace::PAGE, [this](bool follow) { chooseFollowNewest(follow); });
        fext::SafeConnect(m_settings_dialog.data(), &FextSettingsDialog::searchWholeChosen, this, GuardPlace::PAGE, [this](bool whole) { chooseSearchWhole(whole); });
        fext::SafeConnect(m_settings_dialog.data(), &FextSettingsDialog::hideRepeatedChosen, this, GuardPlace::PAGE, [this](bool hide) { chooseHideRepeated(hide); });
        fext::SafeConnect(m_settings_dialog.data(), &FextSettingsDialog::asciiOnlyChosen, this, GuardPlace::PAGE, [this](bool only) { chooseAsciiOnly(only); });
        fext::SafeConnect(m_settings_dialog.data(), &FextSettingsDialog::minFeeRateChosen, this, GuardPlace::PAGE, [this](qint64 rate) { chooseMinFeeRate(rate); });
    }
    if (m_record && !m_shut_down) m_status = m_record->getStatus();
    showSettingsFacts();
    if (m_settings_dialog->isVisible()) m_settings_dialog->raise();
    m_settings_dialog->show();
    m_settings_dialog->activateWindow();
}

void FextPage::showSettingsFacts()
{
    if (!m_settings_dialog) return;
    FextSettingsDialog::Facts facts;
    facts.settings = m_settings;
    const bool mempool_on{m_record && !m_shut_down && m_record->getMempoolSnapshot()};
    facts.mempool_on = m_mempool_switch.shown(mempool_on);
    facts.mempool_switchable = switchesAct();
    facts.mempool_explicit = m_status.explicit_options & opreturn::EXPLICIT_MEMPOOL;
    facts.mempool_setting = m_start_options.mempool_setting;
    m_settings_dialog->showSettings(facts);
}

void FextPage::chooseShowUnread(bool show)
{
    m_settings.show_unread = show;
    QSettings settings;
    fext::WriteShowUnread(settings, show);
    updateUnreadCounting();
    showSettingsFacts();
}

void FextPage::chooseFollowNewest(bool follow)
{
    m_settings.follow_newest = follow;
    QSettings settings;
    fext::WriteFollowNewest(settings, follow);
    for (FextTableView* const list : {ui->tableView, ui->cardView}) list->setFollowNewest(follow);
    showSettingsFacts();
}

void FextPage::chooseSearchWhole(bool whole)
{
    m_settings.search_whole = whole;
    QSettings settings;
    fext::WriteSearchWhole(settings, whole);
    showSettingsFacts();
    // The plain ASCII rule uses the same limit, including in a search by payer.
    if (m_searching && (m_model->filter().text || m_settings.ascii_only)) {
        fext::RowFilter filter{m_model->filter()};
        filter.whole_messages = whole;
        startSearch(filter);
    } else if (m_settings.ascii_only) {
        applyRules();
    }
}

void FextPage::updateUnreadCounting()
{
    // Seen: the page is the stack's current page and its window is not minimised.
    const bool seen{isVisible() && !window()->isMinimized()};
    // The blocks a node connects while it catches up (its initial download, after a long time off) are not new to
    // the user: nothing counts then, and the start of the count that follows counts above the node's tip when it had
    // caught up, which the index may not have reached yet (the block of the notification that ends the catch-up).
    // Every other start counts above the tip the list was last brought up to: what an index behind a node that is not
    // catching up (paused for low disk space, or busy) writes later was never shown, and counts.
    const bool catching_up{m_status.node_known && m_status.initial_download};
    if (m_unread_catching_up && !catching_up) m_unread_catch_up_tip = m_status.node_tip;
    m_unread_catching_up = catching_up;
    const bool counting{!seen && !catching_up && m_settings.show_unread && !m_shut_down};
    const bool starts{counting && !m_model->unread().counting()};
    m_model->setUnreadCounting(counting, m_unread_catch_up_tip);
    if (starts) m_unread_catch_up_tip = -1;
    emitUnread();
}

void FextPage::emitUnread()
{
    if (m_shut_down) return;
    const FextUnreadCount& unread{m_model->unread()};
    // Only a change: each signal sets the button's text and its accessible name, of which a screen reader is told,
    // and the page looks at the count at every notification of the index (up to four a second, NOTIFY_INTERVAL).
    if (unread.count() == m_unread_signalled_count && unread.cut() == m_unread_signalled_cut) return;
    m_unread_signalled_count = unread.count();
    m_unread_signalled_cut = unread.cut();
    Q_EMIT unreadChanged(unread.count(), unread.cut());
}

void FextPage::openHistory()
{
    if (!m_history) {
        // A child of the page: it goes with the page, and calls nothing itself.
        m_history = new FextHistoryDialog(this);
        m_history->setAttribute(Qt::WA_DeleteOnClose);
        fext::SafeConnect(m_history.data(), &FextHistoryDialog::recordSwitched, this, GuardPlace::PAGE, [this](bool keep) { switchRecord(keep); });
        fext::SafeConnect(m_history.data(), &FextHistoryDialog::mempoolSwitched, this, GuardPlace::PAGE, [this](bool show) { switchMempool(show); });
        fext::SafeConnect(m_history.data(), &FextHistoryDialog::sizeLimitChosen, this, GuardPlace::PAGE, [this](qint64 mib) { chooseSizeLimit(mib); });
        fext::SafeConnect(m_history.data(), &FextHistoryDialog::rebuildRequested, this, GuardPlace::PAGE, [this] { rebuild(); });
    }
    if (m_record && !m_shut_down) m_status = m_record->getStatus();
    showHistoryFacts();
    // A dialog shown anew comes on top by itself; one already open is brought there.
    if (m_history->isVisible()) m_history->raise();
    m_history->show();
    m_history->activateWindow();
}

FextHistoryDialog::Facts FextPage::historyFacts()
{
    FextHistoryDialog::Facts facts;
    facts.has_status = m_had_record;
    facts.attached = m_record && !m_shut_down;
    facts.status = m_status;
    facts.options = m_start_options;
    // The current snapshots: pointer copies, which wait for nothing.
    if (facts.attached) {
        facts.visibility = m_record->getVisibility();
        facts.mempool_on = bool(m_record->getMempoolSnapshot());
    }
    const opreturn::State state{m_status.state};
    const bool record_kept{state != State::OFF && state != State::STOPPING && state != State::STOPPED};
    facts.record_kept = m_record_switch.shown(record_kept);
    facts.mempool_on = m_mempool_switch.shown(facts.mempool_on);
    return facts;
}

void FextPage::showHistoryFacts()
{
    if (m_history) m_history->showFacts(historyFacts());
}

bool FextPage::switchesAct() const
{
    // Before init has loaded the index, and once it has stopped, the index ignores its switches.
    return m_record && !m_shut_down && m_status.node_known && m_status.state != State::STOPPED;
}

void FextPage::switchRecord(bool keep)
{
    if (m_record && !m_shut_down) m_status = m_record->getStatus();
    // A failed index is not switched in either direction: Rebuild makes it again.
    if (switchesAct() && m_status.state != State::FAILED) {
        m_record->setRecordEnabled(keep);
        m_record_switch.request(keep);
        m_hold_timer.start();
        // The choice is stored when the user makes it, for the next start, not when the index carries it out.
        QSettings settings;
        fext::WriteRecordChoice(settings, keep);
    }
    showHistoryFacts();
}

void FextPage::switchMempool(bool show)
{
    if (m_record && !m_shut_down) m_status = m_record->getStatus();
    if (switchesAct()) {
        m_record->setMempoolEnabled(show);
        m_mempool_switch.request(show);
        m_hold_timer.start();
        QSettings settings;
        fext::WriteMempoolChoice(settings, show);
    }
    showHistoryFacts();
    showSettingsFacts();
}

void FextPage::chooseSizeLimit(qint64 mib)
{
    if (m_record && !m_shut_down) m_status = m_record->getStatus();
    // The index takes bytes; the dialog's box is in MiB. A value it may not take (1 to 99 MiB, or above the largest)
    // is refused at once, without a question, and then nothing changes and nothing is stored.
    const bool settable{mib == 0 || (mib >= opreturn::MIN_MAX_SIZE_MIB && mib <= opreturn::MAX_MAX_SIZE_MIB)};
    // A limit below the size of the record's files removes its oldest heights, and a higher limit later brings nothing
    // back (on a node that keeps only the newest blocks, nothing does): the user confirms first, as for Rebuild.
    // Refused, the box shows the index's limit again.
    const Question question{switchesAct() && settable ? sizeLimitQuestion(mib) : Question{}};
    if (!question.text.isEmpty()) {
        const QPointer<FextPage> self{this};
        const bool confirmed{fext::AskToConfirm(this, question.text, question.accept)};
        // The box ran an event loop: the program may be quitting by now.
        if (!self) return;
        if (!confirmed || m_shut_down || !m_record) {
            if (m_history) m_history->refuseSizeLimit();
            return;
        }
        m_status = m_record->getStatus();
    }
    const bool taken{switchesAct() && settable && m_record->setMaxSize(uint64_t(mib) * MIB)};
    if (taken) {
        QSettings settings;
        fext::WriteSizeLimitChoice(settings, mib);
        m_status = m_record->getStatus();
        showHistoryFacts();
    } else if (m_history) {
        m_history->refuseSizeLimit();
    }
}

FextPage::Question FextPage::sizeLimitQuestion(qint64 mib) const
{
    const uint64_t limit{uint64_t(mib) * MIB};
    const uint64_t present{m_status.cap_bytes};
    // No limit removes nothing, and neither does a limit above the present one (it only leaves more of the record).
    if (mib == 0 || (present > 0 && limit >= present)) return {};
    // The size is what the record's worker last measured, 0 before its first measurement. A record that runs measures
    // a moment after its start; one that is off since the start, opening or failed has not, although its files are
    // there: the question then names no size, and the limit removes what is above it once the record runs.
    const State state{m_status.state};
    const bool size_known{m_status.size_bytes > 0 || (state != State::OFF && state != State::OPENING && state != State::FAILED)};
    if (!size_known) {
        return {tr("Set the size limit of the FEXT record to %1? If the record is larger than that, its oldest messages are removed to bring it under "
                   "the limit, as soon as the record runs. A node that keeps only the newest blocks cannot bring them back. Your wallet is not "
                   "affected.")
                    .arg(fext::LimitText(mib)),
                tr("Set the limit")};
    }
    if (limit >= m_status.size_bytes) return {};
    const QString size{fext::SizeText(m_status.size_bytes)};
    if (present > 0) {
        return {tr("Lower the size limit of the FEXT record to %1? The record takes %2 now: its oldest messages are removed to bring it under the "
                   "limit. A node that keeps only the newest blocks cannot bring them back. Your wallet is not affected.")
                    .arg(fext::LimitText(mib), size),
                tr("Lower the limit")};
    }
    return {tr("Set a size limit of %1 for the FEXT record? The record takes %2 now: its oldest messages are removed to bring it under the limit. "
               "A node that keeps only the newest blocks cannot bring them back. Your wallet is not affected.")
                .arg(fext::LimitText(mib), size),
            tr("Set the limit")};
}

void FextPage::shutdown()
{
    if (m_shut_down) return;
    m_shut_down = true;
    m_hold_timer.stop();
    m_status_timer.stop();
    m_guard_timer.stop();
    // No notification and no result reaches the page from here on; calls already queued find it shut down.
    detach();
    if (m_composer) m_composer->stop();
    saveTableState();
    // An open dialog keeps the last state it was shown, and offers no switch any more.
    showHistoryFacts();
    showSettingsFacts();
    // Nothing is counted any more; the button keeps what it shows while the program quits.
    m_model->setUnreadCounting(false);
}

void FextPage::onRecordChanged(opreturn::RecordChange change)
{
    // The relay posts here from the index's threads: only as a queued call may it reach the page.
    assert(QThread::currentThread() == thread());
    fext::Guard(GuardPlace::PAGE, [&] {
        if (m_shut_down || !m_record) return;
        m_model->applyRecordChange(change);
        m_sorted->applyRecordChange(change);
        m_actions->recordChanged();
        refreshStatus();
    });
}

void FextPage::onMempoolChanged()
{
    assert(QThread::currentThread() == thread());
    fext::Guard(GuardPlace::PAGE, [&] {
        if (m_shut_down || !m_record) return;
        m_model->applyMempoolChange();
        m_sorted->applyMempoolChange();
        m_actions->mempoolChanged();
        // Whether the list is kept, for the switches, and what it dropped, for a banner.
        updateBanners();
        showHistoryFacts();
        showSettingsFacts();
    });
}

void FextPage::onLoaderResult(FextJobResultPtr result)
{
    assert(QThread::currentThread() == thread());
    fext::Guard(GuardPlace::PAGE, [&] {
        if (!m_shut_down) m_model->applyResult(result);
    });
}

void FextPage::updateBanners()
{
    if (m_shut_down) return;
    fext::BannerFacts facts;
    m_guard_catches_seen = fext::GuardCatches().load();
    facts.guard_caught = m_guard_catches_seen != m_guard_catches_at_start;
    facts.attached = bool(m_record);
    facts.status = m_status;
    facts.options = m_start_options;
    if (m_moderation) {
        using Why = FextModeration::SetAside::Why;
        for (const FextModeration::SetAside& aside : m_moderation->setAside()) {
            switch (aside.why) {
            case Why::SET_ASIDE:
                facts.lists_set_aside << aside.name;
                break;
            case Why::NOT_RENAMED:
                facts.lists_left << aside.name;
                break;
            case Why::NEWER:
                facts.lists_newer << aside.name;
                break;
            case Why::NOT_REGULAR:
                facts.lists_not_regular << aside.name;
                break;
            }
        }
    }
    if (m_record) {
        // Cheap calls, pointer copies of the current snapshots; then one pass over the snapshot's gaps (at most
        // MAX_GAP_RANGES), at most at each notification. The status is asked with the snapshot, so that the facts
        // of both are of one moment also when no notification calls this (the unconfirmed list, a guard).
        m_status = m_record->getStatus();
        facts.status = m_status;
        const opreturn::VisibilityRef visibility{m_record->getVisibility()};
        fext::AddSnapshotFacts(facts, *visibility);
        const opreturn::MempoolSnapshotRef mempool{m_record->getMempoolSnapshot()};
        facts.unconfirmed_dropped = mempool ? mempool->dropped : 0;
        facts.mempool_kept = bool(mempool);
    }
    m_banner_facts = facts;
    FextBannerArea* const banners{ui->bannerArea};
    banners->setBanners(fext::DecideBanners(facts));
    // Before init has loaded the index a rebuild would be ignored, so it is offered only while the index acts on it.
    banners->setRebuildEnabled(m_status.state == State::FAILED && switchesAct());
    // Why? explains blocks deleted before the index read them; trimmed history has a banner of its own.
    banners->setWhyShown(facts.pruned_below_oldest.lo <= facts.pruned_below_oldest.hi);
    updateIntroText();
    updateComposer();

    // While off or failed the index sends no notification when the node's state changes: the page asks.
    const bool silent{m_record && (m_status.state == State::OFF || m_status.state == State::FAILED)};
    if (silent && !m_status_timer.isActive()) m_status_timer.start();
    if (!silent) m_status_timer.stop();
}

void FextPage::explainMissingHistory()
{
    const opreturn::HeightRange missing{m_banner_facts.pruned_below_oldest};
    if (missing.lo > missing.hi) return;
    // The size of the whole chain to download again: the figure the first-run dialog gives, in GB.
    fext::ShowNotice(this, fext::WhyHistoryMissingText(m_start_options.prune_target_bytes, missing, Params().AssumedBlockchainSize()));
}

void FextPage::setUpIntroCard(bool shown_before)
{
    ui->introCard->setVisible(!shown_before);
    ui->introScroll->viewport()->installEventFilter(this);
    fext::SafeConnect(ui->introDoneButton, &QPushButton::clicked, this, GuardPlace::PAGE, [this](bool) {
        ui->introCard->hide();
        QSettings settings;
        fext::WriteIntroShown(settings);
    });
    updateIntroText();
}

void FextPage::updateIntroText()
{
    if (ui->introCard->isHidden()) return;
    // "About 700 bytes per message" was measured: a regtest node with the index on, 3,000 and then 6,000 messages
    // of 40 to 80 bytes of text, one to a transaction, mined 25 to a block; the size of the index's directory after
    // the node had stopped, divided by the messages, was 740 and 731 bytes.
    // A pruned node's index is kept under a size limit by default: the card says how large it can grow.
    const bool limited{m_status.pruned && m_status.cap_bytes > 0};
    if (limited) {
        ui->introText->setText(tr("FEXT shows the messages that anyone has written into the chain. They are public and permanent: everyone can read "
                                  "them, and nobody can take them back.\n\n"
                                  "The messages are written by strangers and are shown as plain text. FEXT never pays anything because of what "
                                  "a message says; Ferrite Core never asks you to pay through a message.\n\n"
                                  "The FEXT record keeps the messages on this computer, about 700 bytes per message; on this pruned node at "
                                  "most %1.\n\n"
                                  "\"Paid by\" names the coin that paid for a message, not a person: it does not tell who wrote the message.\n\n"
                                  "To switch the record or the unconfirmed messages off, or to limit the size of the record, open More, History "
                                  "on this computer.")
                                   .arg(fext::SizeText(m_status.cap_bytes)));
    } else {
        ui->introText->setText(tr("FEXT shows the messages that anyone has written into the chain. They are public and permanent: everyone can read "
                                  "them, and nobody can take them back.\n\n"
                                  "The messages are written by strangers and are shown as plain text. FEXT never pays anything because of what "
                                  "a message says; Ferrite Core never asks you to pay through a message.\n\n"
                                  "The FEXT record keeps the messages on this computer, about 700 bytes per message.\n\n"
                                  "\"Paid by\" names the coin that paid for a message, not a person: it does not tell who wrote the message.\n\n"
                                  "To switch the record or the unconfirmed messages off, or to limit the size of the record, open More, History "
                                  "on this computer."));
    }
    fitIntroCard();
}

void FextPage::fitIntroCard()
{
    if (ui->introCard->isHidden()) return;
    QScrollArea* const area{ui->introScroll};
    // The height of the text wrapped at the area's width (QLabel::heightForWidth gives more than it draws).
    const QLabel& text{*ui->introText};
    const QMargins margins{text.contentsMargins()};
    const int width{std::max(1, area->viewport()->width() - margins.left() - margins.right() - 2 * text.margin())};
    const QRect bounds{text.fontMetrics().boundingRect(QRect(0, 0, width, std::numeric_limits<int>::max() / 2),
                                                       int(Qt::TextWordWrap | Qt::AlignLeft | Qt::AlignTop), text.text())};
    const int needed{bounds.height() + margins.top() + margins.bottom() + 2 * text.margin()};
    // At least a few lines, and the list below keeps at least half the page, with a large font too.
    const int most{std::max(INTRO_MIN_LINES * fontMetrics().lineSpacing(), height() / 2)};
    area->setFixedHeight(std::max(1, std::min(needed, most)));
}

void FextPage::rebuild()
{
    if (!m_record || m_shut_down) return;
    // The state is asked now: the switch is offered only while the index will act on it.
    m_status = m_record->getStatus();
    updateBanners();
    // Not while the record is off: it would run for this session against the stored choice, and be off, and stale,
    // at the next start (the history dialog does not offer it then).
    if (!switchesAct() || m_status.state == State::OFF) return;
    const QString question{m_status.pruned ?
        tr("Rebuild the FEXT record? It is deleted and made again from the blocks on this computer. This node keeps only the newest blocks, so the messages of older blocks are lost for good. Your wallet is not affected.") :
        tr("Rebuild the FEXT record? It is deleted and made again from the blocks on this computer, which can take a while. Your wallet is not affected.")};
    const QPointer<FextPage> self{this};
    if (!fext::AskToConfirm(this, question, tr("Rebuild"))) return;
    // The box ran an event loop: the program may be quitting by now.
    if (!self || m_shut_down || !m_record) return;
    // What the rebuild does is seen when the index tells: nothing is assumed here.
    m_record->requestRebuild();
}

void FextPage::updateViewport()
{
    FextTableView* const view{shownView()};
    // The rows as the view will paint them: a change of the model may have left their layout for later, and the
    // view keeps its place (the newest end, at first) only when it lays them out.
    view->layOutNow();
    // The list in chain order goes on behind a sorted one, with the screen it had.
    if (m_sorted_shown) return;
    const int height{view->viewport()->height()};
    const int row_height{std::max(1, view->verticalHeader()->defaultSectionSize())};
    const int first{view->rowAt(0)};
    int last{view->rowAt(height - 1)};
    if (first >= 0 && last < 0) last = m_model->rowCount() - 1;
    m_model->setViewport(first, last, std::max(1, height / row_height));
}

void FextPage::resizeEvent(QResizeEvent* event)
{
    fext::Guard(GuardPlace::PAGE, [&] {
        QWidget::resizeEvent(event);
        // The intro may take half the page's height (its width is followed through its area's own resizes).
        fitIntroCard();
        m_viewport_timer.start();
    });
}

bool FextPage::eventFilter(QObject* watched, QEvent* event)
{
    return fext::Guard(GuardPlace::PAGE, false, [&] {
        if (watched == m_watched_window && event->type() == QEvent::WindowStateChange) updateUnreadCounting();
        // The table's width is known only once the page's layout has resized it, after the page's own resize.
        if (watched == ui->tableView->viewport() && event->type() == QEvent::Resize) applyColumns();
        // The intro's text wraps anew when the width of its area changes.
        if (watched == ui->introScroll->viewport() && event->type() == QEvent::Resize) fitIntroCard();
        return false;
    });
}

void FextPage::changeEvent(QEvent* event)
{
    fext::Guard(GuardPlace::PAGE, [&] {
        QWidget::changeEvent(event);
        // The page's palette: the table's takes it on after the page hears of the change.
        if (event->type() == QEvent::PaletteChange) {
            m_model->setIconColor(palette().color(QPalette::Text));
            m_sorted->refreshCells();
        }
        // A page that is its own window (in tests) is minimised itself.
        if (event->type() == QEvent::WindowStateChange) updateUnreadCounting();
        if (event->type() == QEvent::FontChange) {
            ui->tableView->verticalHeader()->setDefaultSectionSize(fext::RowHeight(ui->tableView->font()));
            ui->tableView->horizontalHeader()->setMinimumSectionSize(fext::RowHeight(ui->tableView->font()));
            if (!m_table_changed) setDefaultWidths();
            applyColumns();
            // The rows have one height again: the expanded ones get theirs back, in the new font.
            ui->tableView->layOutExpanded();
            fitIntroCard();
        }
    });
}

void FextPage::showEvent(QShowEvent* event)
{
    fext::Guard(GuardPlace::PAGE, [&] {
        QWidget::showEvent(event);
        m_viewport_timer.start();
        // The window is known once the page is shown in it.
        if (window() != m_watched_window) {
            if (m_watched_window) m_watched_window->removeEventFilter(this);
            m_watched_window = window();
            if (m_watched_window != this) m_watched_window->installEventFilter(this);
        }
        updateUnreadCounting();
    });
}

void FextPage::hideEvent(QHideEvent* event)
{
    fext::Guard(GuardPlace::PAGE, [&] {
        QWidget::hideEvent(event);
        updateUnreadCounting();
    });
}

void FextPage::showColumnMenu(const QPoint& position)
{
    QHeaderView* const header{ui->tableView->horizontalHeader()};
    QMenu menu(this);
    for (int column = FextMessageModel::TIME_COLUMN; column < FextMessageModel::COLUMN_COUNT; ++column) {
        QAction* const action{menu.addAction(m_model->headerData(column, Qt::Horizontal).toString())};
        action->setCheckable(true);
        action->setChecked(!m_hidden_columns.count(column));
        action->setData(column);
    }
    const QAction* const chosen{menu.exec(header->viewport()->mapToGlobal(position))};
    if (!chosen) return;
    const int column{chosen->data().toInt()};
    if (m_hidden_columns.count(column)) {
        m_hidden_columns.erase(column);
    } else {
        m_hidden_columns.insert(column);
    }
    m_table_changed = true;
    applyColumns();
    saveTableState();
}

void FextPage::setDefaultWidths()
{
    // While the cards are shown the table has no columns; they are applied when it is shown again.
    if (m_view != fext::ListView::TABLE) return;
    FextTableView* const view{ui->tableView};
    m_applying_columns = true;
    for (int column = 0; column < FextMessageModel::COLUMN_COUNT; ++column) {
        if (column != FextMessageModel::MESSAGE_COLUMN) view->setColumnWidth(column, DefaultWidth(*view, *m_model, column));
    }
    m_applying_columns = false;
}

void FextPage::applyColumns()
{
    // While the cards are shown the table has no columns; they are applied when it is shown again.
    if (m_view != fext::ListView::TABLE) return;
    FextTableView* const view{ui->tableView};
    QHeaderView* const header{view->horizontalHeader()};
    m_applying_columns = true;
    // The column that the table is sorted by shows, also where it is hidden otherwise.
    const int sorted_column{sortedColumn()};
    // The width a column takes: its default width while the user has not set the widths (or while it is Size or Fee
    // and hidden), else its width now; Paid by at its width for the payers' length.
    const auto width_of = [&](int column, bool short_payers) {
        if (column == FextMessageModel::PAID_BY_COLUMN && short_payers != m_model->shortPayers()) {
            const bool was{m_model->shortPayers()};
            m_model->setShortPayers(short_payers);
            const int width{DefaultWidth(*view, *m_model, column)};
            m_model->setShortPayers(was);
            return width;
        }
        const bool size_or_fee{column == FextMessageModel::SIZE_COLUMN || column == FextMessageModel::FEE_RATE_COLUMN};
        return !m_table_changed || ((size_or_fee || column == sorted_column) && header->isSectionHidden(column)) ? DefaultWidth(*view, *m_model, column) : header->sectionSize(column);
    };
    // The width the other shown columns take, with Size and Fee shown or not. Where the user set the widths, a column
    // shown for a while because the table is sorted by it takes its room from the message, and changes none of them.
    const auto others = [&](bool size_and_fee, bool short_payers) {
        int width{0};
        for (int column = 0; column < FextMessageModel::COLUMN_COUNT; ++column) {
            const bool sorted{column == sorted_column && !m_table_changed};
            if (column == FextMessageModel::MESSAGE_COLUMN || (m_hidden_columns.count(column) && !sorted)) continue;
            const bool size_or_fee{column == FextMessageModel::SIZE_COLUMN || column == FextMessageModel::FEE_RATE_COLUMN};
            if (size_or_fee && !size_and_fee && !sorted) continue;
            width += width_of(column, short_payers);
        }
        return width;
    };
    const int room{view->viewport()->width() * (100 - MESSAGE_SHARE) / 100};
    bool short_payers{width() < SHORT_PAYER_WIDTH};
    m_size_fee_hidden = others(true, short_payers) > room;
    if (m_size_fee_hidden && others(false, short_payers) > room) short_payers = true;
    for (int column = FextMessageModel::TIME_COLUMN; column < FextMessageModel::COLUMN_COUNT; ++column) {
        const bool size_or_fee{column == FextMessageModel::SIZE_COLUMN || column == FextMessageModel::FEE_RATE_COLUMN};
        const bool hidden{column != sorted_column && (m_hidden_columns.count(column) || (size_or_fee && m_size_fee_hidden))};
        const bool appears{column == sorted_column && header->isSectionHidden(column)};
        header->setSectionHidden(column, hidden);
        // Its name with the arrow, and its values, whatever width it had when it was last shown.
        if (appears && m_table_changed) view->setColumnWidth(column, std::max(header->sectionSize(column), DefaultWidth(*view, *m_model, column)));
    }
    const bool payers_changed{short_payers != m_model->shortPayers()};
    if (payers_changed) {
        m_model->setShortPayers(short_payers);
        m_sorted->refreshCells();
    }
    if (!m_table_changed) {
        // The last step: while the columns at their default widths still leave the message less than its share,
        // they give up width in proportion (their texts then end in an ellipsis); one that would go below the
        // header's minimum keeps that, and the others give up its part.
        std::vector<std::pair<int, int>> widths;
        int pinned{width_of(FextMessageModel::STATE_COLUMN, short_payers)};
        for (int column = FextMessageModel::TIME_COLUMN; column < FextMessageModel::COLUMN_COUNT; ++column) {
            if (column != FextMessageModel::MESSAGE_COLUMN && !header->isSectionHidden(column)) widths.emplace_back(column, DefaultWidth(*view, *m_model, column));
        }
        std::vector<bool> at_minimum(widths.size(), false);
        for (bool again{true}; again;) {
            again = false;
            int64_t free_wanted{0};
            for (size_t i = 0; i < widths.size(); ++i) {
                if (!at_minimum[i]) free_wanted += widths[i].second;
            }
            const int64_t free_room{std::max(0, room - pinned)};
            if (free_wanted <= free_room) break;
            for (size_t i = 0; i < widths.size(); ++i) {
                if (at_minimum[i] || widths[i].second * free_room / free_wanted >= header->minimumSectionSize()) continue;
                at_minimum[i] = true;
                pinned += header->minimumSectionSize();
                again = true;
            }
            if (again) continue;
            for (size_t i = 0; i < widths.size(); ++i) {
                if (!at_minimum[i]) widths[i].second = int(widths[i].second * free_room / free_wanted);
            }
        }
        for (size_t i = 0; i < widths.size(); ++i) {
            const int width{at_minimum[i] ? header->minimumSectionSize() : widths[i].second};
            if (header->sectionSize(widths[i].first) != width) view->setColumnWidth(widths[i].first, width);
        }
    } else if (payers_changed) {
        view->setColumnWidth(FextMessageModel::PAID_BY_COLUMN, DefaultWidth(*view, *m_model, FextMessageModel::PAID_BY_COLUMN));
    }
    m_applying_columns = false;
}

void FextPage::restoreTableState()
{
    QHeaderView* const header{ui->tableView->horizontalHeader()};
    // Anything but the bytes saveState wrote, or bytes it cannot restore, leaves the defaults.
    const QVariant state{QSettings().value(TableStateKey())};
    if (state.type() != QVariant::ByteArray || !header->restoreState(state.toByteArray())) return;
    // Only a table the user changed is stored: its widths are the user's, and applyColumns keeps them.
    m_table_changed = true;
    m_hidden_columns.clear();
    for (int column = FextMessageModel::TIME_COLUMN; column < FextMessageModel::COLUMN_COUNT; ++column) {
        if (header->isSectionHidden(column)) m_hidden_columns.insert(column);
    }
    // The first column and the message keep their fixed and stretching sizes whatever was saved.
    header->setSectionHidden(FextMessageModel::STATE_COLUMN, false);
    header->setSectionResizeMode(FextMessageModel::STATE_COLUMN, QHeaderView::Fixed);
    header->setSectionResizeMode(FextMessageModel::MESSAGE_COLUMN, QHeaderView::Stretch);
}

void FextPage::saveTableState()
{
    // While the cards are shown the table holds no model: what it had was saved when the cards were shown.
    if (!m_table_changed || m_view != fext::ListView::TABLE) return;
    // The user's choice is saved, not the columns hidden only while the message needs the room, nor the one shown only
    // while the table is sorted by it.
    QHeaderView* const header{ui->tableView->horizontalHeader()};
    m_applying_columns = true;
    for (int column = FextMessageModel::TIME_COLUMN; column < FextMessageModel::COLUMN_COUNT; ++column) {
        header->setSectionHidden(column, m_hidden_columns.count(column) > 0);
    }
    QSettings().setValue(TableStateKey(), header->saveState());
    m_applying_columns = false;
    applyColumns();
}

// ---- the search ----

void FextPage::setUpSearch()
{
    m_search_bar = new FextSearchBar(this);
    m_status_line = new FextStatusLine(this);
    // The box at the left of the row of the view switch, the line under that row, above the list.
    ui->toolRow->insertWidget(0, m_search_bar, 1);
    ui->pageLayout->insertWidget(ui->pageLayout->indexOf(ui->listStack), m_status_line);
    // Tab reaches the search from the top of the page, before the view switch.
    QWidget::setTabOrder(ui->introDoneButton, m_search_bar->modeBox());
    QWidget::setTabOrder(m_search_bar->modeBox(), m_search_bar->edit());
    QWidget::setTabOrder(m_search_bar->edit(), m_search_bar->goToTransactionButton());
    QWidget::setTabOrder(m_search_bar->goToTransactionButton(), m_status_line->stopButton());
    QWidget::setTabOrder(m_status_line->stopButton(), ui->viewTableButton);
    m_model->setFilter(rulesFilter());

    fext::SafeConnect(m_search_bar, &FextSearchBar::searchChanged, this, GuardPlace::PAGE, [this](bool asked) { runSearch(asked); });
    fext::SafeConnect(m_status_line, &FextStatusLine::stopClicked, this, GuardPlace::PAGE, [this] { m_model->stopGrowing(); });
    fext::SafeConnect(m_model, &FextMessageModel::progressChanged, this, GuardPlace::PAGE, [this] { showSearchProgress(); });
    fext::SafeConnect(m_model, &FextMessageModel::findFinished, this, GuardPlace::PAGE, [this] { onFindFinished(); });
    // The row of a jump is selected as soon as the list holds it, and its cell says it is the transaction found.
    fext::SafeConnect(m_model, &QAbstractItemModel::rowsInserted, this, GuardPlace::PAGE, [this](const QModelIndex&, int, int) { selectFoundRow(); });
    fext::SafeConnect(m_model, &QAbstractItemModel::dataChanged, this, GuardPlace::PAGE, [this](const QModelIndex&, const QModelIndex&) { selectFoundRow(); });
    // A search's list, or a list read anew around a jump, can stay shorter than the screen, so that no change of the
    // scroll bar tells the model its screen again (which it needs, to grow): every change of the rows does.
    fext::SafeConnect(m_model, &QAbstractItemModel::rowsInserted, this, GuardPlace::PAGE, [this](const QModelIndex&, int, int) { m_viewport_timer.start(); });
    fext::SafeConnect(m_model, &QAbstractItemModel::rowsRemoved, this, GuardPlace::PAGE, [this](const QModelIndex&, int, int) { m_viewport_timer.start(); });
    fext::SafeConnect(m_model, &FextMessageModel::windowChanged, this, GuardPlace::PAGE, [this] { m_viewport_timer.start(); });
    QShortcut* const find{new QShortcut(QKeySequence::Find, this)};
    find->setContext(Qt::WidgetWithChildrenShortcut);
    fext::SafeConnect(find, &QShortcut::activated, this, GuardPlace::PAGE, [this] { m_search_bar->focusSearch(); });
}

fext::RowFilter FextPage::rulesFilter() const
{
    fext::RowFilter filter;
    filter.whole_messages = m_settings.search_whole;
    filter.min_fee_rate = m_settings.min_fee_rate;
    filter.ascii_only = m_settings.ascii_only;
    filter.hide_repeated = m_settings.hide_repeated;
    if (m_moderation) filter.moderation = m_moderation->set();
    return filter;
}

void FextPage::runSearch(bool asked)
{
    const FextSearchBar::Mode mode{m_search_bar->mode()};
    const QString text{m_search_bar->text()};
    // Typing that leaves the search as it was (a space added and removed) runs nothing.
    if (!asked && mode == m_run_mode && text == m_run_text) return;
    m_run_mode = mode;
    m_run_text = text;
    m_select_found = false;
    // A jump still on its way belongs to the search typed before: it moves the list no more.
    m_model->forgetFind();
    m_status_line->clear();
    const bool empty{text.trimmed().isEmpty()};
    switch (mode) {
    case FextSearchBar::Mode::TEXT: {
        // The typed text in UTF-8, folded as the messages are; a text of nothing but invisible characters searches
        // for nothing.
        const auto needle{std::make_shared<const fext::TextNeedle>(text.toStdString())};
        if (needle->Empty()) {
            endSearch();
            return;
        }
        fext::RowFilter filter{rulesFilter()};
        filter.text = needle;
        startSearch(filter);
        return;
    }
    case FextSearchBar::Mode::PAID_BY: {
        CScript script;
        const fext::PayerText payer{empty ? fext::PayerText::NONE : fext::ParsePayer(text, script)};
        // A script typed in hexadecimal is searched for with Enter only: the first characters of many addresses are
        // hexadecimal digits too, and would search for a script of a byte or two while the address is typed.
        if (payer != fext::PayerText::ADDRESS && !(payer == fext::PayerText::SCRIPT && asked)) {
            endSearch();
            // While the user types, a part of an address is not yet a mistake.
            if (asked && !empty) {
                m_status_line->showProblem(payer == fext::PayerText::MWEB ? FextStatusLine::Problem::PAYER_MWEB : FextStatusLine::Problem::PAYER_FORMAT);
            }
            return;
        }
        fext::RowFilter filter{rulesFilter()};
        filter.paid_by = script;
        startSearch(filter);
        return;
    }
    case FextSearchBar::Mode::TRANSACTION: {
        // A jump shows every message.
        endSearch();
        FextJob::Find find;
        find.what = FextJob::Find::What::TRANSACTION;
        if (empty) return;
        if (!fext::ParseTxid(text, find.txid)) {
            if (asked) m_status_line->showProblem(FextStatusLine::Problem::TXID_FORMAT);
            return;
        }
        findAndJump(find);
        return;
    }
    case FextSearchBar::Mode::BLOCK_OR_DATE: {
        endSearch();
        if (empty) return;
        int32_t height{-1};
        int64_t time{-1};
        if (!fext::ParseHeightOrDate(text, height, time)) {
            if (asked) m_status_line->showProblem(FextStatusLine::Problem::BLOCK_FORMAT);
            return;
        }
        FextJob::Find find;
        find.what = height >= 0 ? FextJob::Find::What::HEIGHT : FextJob::Find::What::TIME;
        find.height = height;
        find.time = time;
        findAndJump(find);
        return;
    }
    }
}

void FextPage::startSearch(const fext::RowFilter& filter)
{
    m_searching = true;
    m_select_found = false;
    // The newest messages found are at the bottom, as in the list without a search; nothing chosen before is chosen
    // again among them.
    if (m_sorted_shown) {
        m_chain_place = {};
        m_chain_choice = {};
    } else {
        shownView()->restorePlace(FextTableView::Place{});
        shownView()->forgetChoice();
    }
    m_model->setFilter(filter);
    sortAgain(filter);
    showSearchProgress();
}

void FextPage::endSearch()
{
    if (!m_searching) return;
    m_searching = false;
    m_status_line->clear();
    sortAgain(rulesFilter());
    if (m_sorted_shown) {
        m_chain_place = {};
        m_chain_choice = {};
        m_model->setFilter(rulesFilter());
        return;
    }
    // The message selected among those found keeps its place: the list is read around it.
    FextTableView* const view{shownView()};
    view->forgetChoice();
    const QModelIndex current{view->currentIndex()};
    if (current.isValid() && m_model->kindAt(current.row()) == FextMessageModel::RowKind::MESSAGE) {
        const FextMessageModel::Anchor anchor{m_model->anchorAt(current.row())};
        FextTableView::Place place;
        place.anchor = anchor;
        place.at_newest_end = false;
        view->restorePlace(place);
        m_model->setFilter(rulesFilter(), anchor.key);
        // Selected again once it is read (rowOfFind of a row found).
        m_model->setJumpTarget(anchor.key);
        m_select_found = true;
        return;
    }
    view->restorePlace(FextTableView::Place{});
    m_model->setFilter(rulesFilter());
}

void FextPage::findAndJump(const FextJob::Find& find)
{
    if (!m_loader) {
        m_status_line->showProblem(FextStatusLine::Problem::NO_RECORD);
        return;
    }
    // A jump goes to a place in the chain.
    leaveSorted(false);
    m_model->find(find);
}

void FextPage::onFindFinished()
{
    using Found = FextJobResult::Found;
    const FextMessageModel::FindOutcome& outcome{m_model->lastFind()};
    const bool transaction{m_run_mode == FextSearchBar::Mode::TRANSACTION};
    // The list went where the jump goes: the row found is chosen, not what was chosen before.
    shownView()->forgetChoice();
    if (outcome.failed) {
        m_status_line->showProblem(FextStatusLine::Problem::READ_FAILED);
        return;
    }
    switch (outcome.found) {
    case Found::ROW:
    case Found::POSITION: {
        m_status_line->clear();
        FextTableView::Place place;
        place.anchor.key = outcome.anchor;
        place.at_newest_end = false;
        shownView()->restorePlace(place);
        m_select_found = true;
        selectFoundRow();
        return;
    }
    case Found::UNCONFIRMED:
        m_status_line->clear();
        shownView()->restorePlace(FextTableView::Place{});
        m_select_found = true;
        selectFoundRow();
        return;
    case Found::HIDDEN:
        m_status_line->showProblem(FextStatusLine::Problem::TXID_HIDDEN);
        return;
    case Found::BEYOND_TIP:
        m_status_line->showProblem(FextStatusLine::Problem::BLOCK_BEYOND, outcome.height);
        return;
    case Found::NONE:
        if (transaction) {
            m_status_line->showProblem(FextStatusLine::Problem::TXID_NOT_FOUND);
        } else if (outcome.height >= 0) {
            // A block, while the index shows no block at all.
            m_status_line->showProblem(FextStatusLine::Problem::BLOCK_BEYOND, outcome.height);
        } else {
            m_status_line->showProblem(FextStatusLine::Problem::DATE_NOT_FOUND);
        }
        return;
    }
}

void FextPage::selectFoundRow()
{
    if (!m_select_found) return;
    const int row{m_model->rowOfFind()};
    if (row < 0) return;
    m_select_found = false;
    FextTableView* const view{shownView()};
    const int column{m_view == fext::ListView::CARDS ? FextMessageModel::CARD_COLUMN : FextMessageModel::MESSAGE_COLUMN};
    const QModelIndex index{m_model->index(row, column)};
    view->selectionModel()->setCurrentIndex(index, QItemSelectionModel::ClearAndSelect | QItemSelectionModel::Rows);
    view->scrollTo(index);
}

void FextPage::showSearchProgress()
{
    // A problem stays until the next search; a notice for its ten seconds.
    if (!m_searching || sorted() || m_status_line->showsProblem() || m_status_line->showsNotice()) return;
    // Older history missing on this computer (pruned before the index read it, or removed for the size limit):
    // a search that reached the oldest end says from which block on it could look.
    const bool missing{m_banner_facts.pruned_below_oldest.lo <= m_banner_facts.pruned_below_oldest.hi || m_status.floor > 0};
    m_status_line->showProgress(m_model->progress(), missing ? m_status.oldest_visible : -1);
}

// ---- the order of the table ----

namespace {
//! The orders of "Sort table by", as the menu lists them.
constexpr SortOrder SORT_ORDERS[]{
    {SortKey::CHAIN, false},
    {SortKey::NEWEST, false},
    {SortKey::SIZE, true},
    {SortKey::SIZE, false},
    {SortKey::FEE_RATE, true},
    {SortKey::FEE_RATE, false},
    {SortKey::BURNED, true},
    {SortKey::BURNED, false},
    {SortKey::PAID_BY, false},
    {SortKey::PAID_BY, true},
};
} // namespace

void FextPage::setUpSort()
{
    m_sort_bar = new FextSortBar(this);
    ui->pageLayout->insertWidget(ui->pageLayout->indexOf(ui->listStack), m_sort_bar);
    QWidget::setTabOrder(m_status_line->undoButton(), m_sort_bar->stopButton());
    QWidget::setTabOrder(m_sort_bar->stopButton(), m_sort_bar->refreshButton());
    QWidget::setTabOrder(m_sort_bar->refreshButton(), m_sort_bar->chainButton());
    QWidget::setTabOrder(m_sort_bar->chainButton(), ui->viewTableButton);

    // From the keyboard, and to name what a click on a header does: the orders in the More menu.
    m_sort_menu = new QMenu(tr("Sort table by"), this);
    m_sort_menu->menuAction()->setObjectName(QStringLiteral("sortMenuAction"));
    QActionGroup* const group{new QActionGroup(m_sort_menu)};
    for (const SortOrder& order : SORT_ORDERS) {
        QAction* const action{new QAction(FextSortBar::OrderText(order), this)};
        action->setCheckable(true);
        group->addAction(action);
        m_sort_menu->addAction(action);
        m_sort_actions.emplace_back(action, order);
        fext::SafeConnect(action, &QAction::triggered, this, GuardPlace::PAGE, [this, order](bool) { sortBy(order); });
    }
    m_page_menu->insertMenu(m_page_menu->findChild<QAction*>(QStringLiteral("historyAction")), m_sort_menu);
    fext::SafeConnect(m_page_menu, &QMenu::aboutToShow, this, GuardPlace::PAGE,
                      [this] { m_sort_menu->menuAction()->setEnabled(m_view == fext::ListView::TABLE && m_record && !m_shut_down); });

    QHeaderView* const header{ui->tableView->horizontalHeader()};
    header->setSectionsClickable(true);
    header->setSortIndicatorShown(true);
    fext::SafeConnect(header, &QHeaderView::sectionClicked, this, GuardPlace::PAGE, [this](int column) { sortByColumn(column); });
    fext::SafeConnect(m_sorted, &FextSortedModel::stateChanged, this, GuardPlace::PAGE, [this] { onSortState(); });
    fext::SafeConnect(m_sorted, &FextSortedModel::readFinished, this, GuardPlace::PAGE, [this] { onSortRead(); });
    fext::SafeConnect(m_sorted, &QAbstractItemModel::modelAboutToBeReset, this, GuardPlace::PAGE, [this] { noteSortedPlace(); });
    fext::SafeConnect(m_sort_bar, &FextSortBar::stopClicked, this, GuardPlace::PAGE, [this] { m_sorted->cancel(); });
    fext::SafeConnect(m_sort_bar, &FextSortBar::refreshClicked, this, GuardPlace::PAGE, [this] {
        m_sorted_place.keep = true;
        m_sorted->refresh();
    });
    fext::SafeConnect(m_sort_bar, &FextSortBar::chainClicked, this, GuardPlace::PAGE, [this] { sortBy({}); });
    onSortState();
}

void FextPage::sortByColumn(int column)
{
    const SortOrder now{m_sorted->order()};
    // The first order of a column, the one the other way round, then chain order again.
    const auto next = [&now](SortKey key, bool first_descending) -> SortOrder {
        if (now.key != key) return {key, first_descending};
        if (now.descending == first_descending) return {key, !first_descending};
        return {};
    };
    switch (column) {
    case FextMessageModel::TIME_COLUMN:
    case FextMessageModel::BLOCK_COLUMN:
        // The chain's order is the one by age, the oldest at the top.
        m_age_column = column;
        sortBy(now.key == SortKey::NEWEST ? SortOrder{} : SortOrder{SortKey::NEWEST, false});
        return;
    case FextMessageModel::PAID_BY_COLUMN:
        sortBy(next(SortKey::PAID_BY, false));
        return;
    case FextMessageModel::SIZE_COLUMN:
        sortBy(next(SortKey::SIZE, true));
        return;
    case FextMessageModel::FEE_RATE_COLUMN:
        sortBy(next(SortKey::FEE_RATE, true));
        return;
    case FextMessageModel::BURNED_COLUMN:
        sortBy(next(SortKey::BURNED, true));
        return;
    }
    // Qt moved the arrow with the click.
    showSortArrow();
}

void FextPage::sortBy(const SortOrder& order)
{
    if (order.key == SortKey::CHAIN) {
        // The line above the list goes, and a button of it that had the keyboard focus with it.
        const bool focused{m_sort_bar->isAncestorOf(focusWidget())};
        leaveSorted(true);
        if (focused) ui->tableView->setFocus();
    } else if (m_record && !m_shut_down && m_view == fext::ListView::TABLE && order != m_sorted->order()) {
        m_sorted_place.keep = false;
        // A jump still on its way goes to a place in the chain, and has no row in the sorted list.
        m_model->forgetFind();
        m_select_found = false;
        // The progress of a search is that of the list in chain order.
        if (!m_status_line->showsProblem() && !m_status_line->showsNotice()) m_status_line->clear();
        m_sorted->sort(order, m_model->filter());
    }
    // Also when nothing changed: a click moved the arrow or the menu's mark.
    onSortState();
}

void FextPage::sortAgain(const fext::RowFilter& filter)
{
    if (!sorted()) return;
    m_sorted_place.keep = false;
    m_sorted->sort(m_sorted->order(), filter);
}

const FextRowSource& FextPage::shownRows() const
{
    if (m_sorted_shown) return *m_sorted;
    return *m_model;
}

void FextPage::showSortedRows()
{
    if (m_sorted_shown) return;
    FextTableView* const view{ui->tableView};
    // A choice of rows, but not the wish for one: a jump that waits for its row has nothing to choose here.
    m_select_found = false;
    m_chain_place = view->place();
    m_chain_choice = view->choice();
    m_table_columns = view->horizontalHeader()->saveState();
    view->setSortedModel(m_sorted);
    m_sorted_shown = true;
    m_actions->setRows(m_sorted);
    restoreColumns();
}

void FextPage::showChainRows()
{
    if (!m_sorted_shown) return;
    FextTableView* const view{ui->tableView};
    m_table_columns = view->horizontalHeader()->saveState();
    view->setMessageModel(m_model);
    m_sorted_shown = false;
    m_actions->setRows(m_model);
    restoreColumns();
    view->restorePlace(m_chain_place);
    if (m_chain_choice.has_current || !m_chain_choice.ranges.empty()) view->restoreChoice(m_chain_choice);
    m_chain_choice = {};
    m_viewport_timer.start();
}

void FextPage::leaveSorted(bool keep_message)
{
    if (!sorted()) return;
    const QModelIndex current{ui->tableView->currentIndex()};
    const bool chosen{keep_message && m_sorted_shown && current.isValid() && m_sorted->keysHold()};
    const FextItemKey message{chosen ? m_sorted->itemKeyAt(current.row()) : FextItemKey{}};
    showChainRows();
    m_sorted->clear();
    if (chosen && message.kind == FextMessageModel::RowKind::MESSAGE && m_record && !m_shut_down) {
        // The list is read around the message chosen, as when a search ends.
        FextTableView::Place place;
        place.anchor.key = message.key;
        place.at_newest_end = false;
        ui->tableView->forgetChoice();
        ui->tableView->restorePlace(place);
        m_model->setFilter(m_model->filter(), message.key);
        m_model->setJumpTarget(message.key);
        m_select_found = true;
    }
    showSearchProgress();
}

void FextPage::onSortState()
{
    const FextSortedModel::State state{m_sorted->state()};
    // Without rows of its own (never read, or a read that failed) the table shows the list in chain order.
    if (!state.ready) showChainRows();
    m_sort_bar->showState(state);
    for (const std::pair<QAction*, SortOrder>& action : m_sort_actions) action.first->setChecked(action.second == state.order);
    showSortArrow();
}

void FextPage::showSortArrow()
{
    const FextSortedModel::State state{m_sorted->state()};
    const SortOrder order{state.failed && !state.ready ? SortOrder{} : state.order};
    int column{m_age_column};
    bool descending{order.descending};
    switch (order.key) {
    case SortKey::CHAIN:
        break;
    case SortKey::NEWEST:
        descending = true;
        break;
    case SortKey::PAID_BY:
        column = FextMessageModel::PAID_BY_COLUMN;
        break;
    case SortKey::SIZE:
        column = FextMessageModel::SIZE_COLUMN;
        break;
    case SortKey::FEE_RATE:
        column = FextMessageModel::FEE_RATE_COLUMN;
        break;
    case SortKey::BURNED:
        column = FextMessageModel::BURNED_COLUMN;
        break;
    }
    QHeaderView* const header{ui->tableView->horizontalHeader()};
    const Qt::SortOrder direction{descending ? Qt::DescendingOrder : Qt::AscendingOrder};
    if (header->sortIndicatorSection() == column && header->sortIndicatorOrder() == direction) return;
    header->setSortIndicator(column, direction);
    // The column that the table is sorted by shows.
    applyColumns();
}

int FextPage::sortedColumn() const
{
    // The arrow says it (showSortArrow).
    const int column{ui->tableView->horizontalHeader()->sortIndicatorSection()};
    return column == FextMessageModel::TIME_COLUMN || column == FextMessageModel::BLOCK_COLUMN ? -1 : column;
}

void FextPage::noteSortedPlace()
{
    if (!m_sorted_shown || !m_sorted_place.keep) return;
    FextTableView* const view{ui->tableView};
    view->layOutNow();
    const auto id = [this](int row) {
        const FextRowData* const data{m_sorted->rowDataAt(row)};
        return data ? COutPoint(data->txid, data->vout) : COutPoint();
    };
    SortedPlace place;
    place.keep = true;
    const int first{view->rowAt(0)};
    place.first = id(first);
    place.offset = first >= 0 ? view->rowViewportPosition(first) : 0;
    place.at_top = view->verticalScrollBar()->value() == 0;
    const QModelIndex current{view->currentIndex()};
    place.has_current = current.isValid();
    place.current = id(current.row());
    place.current_selected = current.isValid() && view->selectionModel()->isRowSelected(current.row(), QModelIndex());
    m_sorted_place = place;
}

void FextPage::onSortRead()
{
    const SortedPlace place{m_sorted_place};
    m_sorted_place = SortedPlace{};
    const FextSortedModel::State state{m_sorted->state()};
    if (!state.ready || state.failed) return;
    const bool kept{m_sorted_shown && place.keep};
    showSortedRows();
    FextTableView* const view{ui->tableView};
    view->layOutNow();
    int first{-1};
    int current{-1};
    for (int row = 0; kept && row < m_sorted->rowsShown(); ++row) {
        const FextRowData& data{*m_sorted->rowDataAt(row)};
        const COutPoint id(data.txid, data.vout);
        if (id == place.first) first = row;
        if (place.has_current && id == place.current) current = row;
    }
    // A list that showed its first row shows its first row again: that is what the user sorted for.
    view->verticalScrollBar()->setValue(first >= 0 && !place.at_top ? view->verticalHeader()->sectionPosition(first) - place.offset : 0);
    if (current >= 0) {
        view->setAutoScroll(false);
        view->selectionModel()->setCurrentIndex(m_sorted->index(current, FextMessageModel::MESSAGE_COLUMN),
                                                place.current_selected ? QItemSelectionModel::ClearAndSelect | QItemSelectionModel::Rows : QItemSelectionModel::NoUpdate);
        view->setAutoScroll(true);
    }
}

// ---- local moderation ----

namespace {
//! Hiding more messages than this at once asks first.
constexpr size_t HIDE_WITHOUT_ASKING{10};
//! The most selected rows one hiding takes: a selection of a whole history is not a list of messages to hide.
constexpr size_t MAX_HIDDEN_AT_ONCE{1000};
} // namespace

void FextPage::setUpModeration()
{
    m_moderation = new FextModeration(this);
    fext::SafeConnect(m_moderation, &FextModeration::changed, this, GuardPlace::PAGE, [this] {
        applyRules();
        updateBanners();
    });
    m_page_hiding = makeHidingEntries();
    m_page_hiding.hide->setObjectName(QStringLiteral("hideAction"));
    m_page_hiding.hide_text->setObjectName(QStringLiteral("hideTextAction"));
    m_page_hiding.mute->setObjectName(QStringLiteral("muteAction"));
    // Delete in the list, not in the search box: the list views take the shortcut.
    m_page_hiding.hide->setShortcut(QKeySequence(QKeySequence::Delete));
    m_page_hiding.hide->setShortcutContext(Qt::WidgetShortcut);
    for (FextTableView* const list : {ui->tableView, ui->cardView}) list->addAction(m_page_hiding.hide);
    m_paid_by_action = new QAction(tr("Messages paid by this payer"), this);
    m_paid_by_action->setObjectName(QStringLiteral("paidByAction"));
    QAction* const lists{new QAction(tr("Hidden and muted…"), this)};
    lists->setObjectName(QStringLiteral("moderationAction"));
    // At the top of the More menu, apart from the entries of the whole tab.
    QAction* const first{m_page_menu->actions().value(0)};
    m_page_menu->insertActions(first, {m_page_hiding.hide, m_page_hiding.hide_text, m_page_hiding.mute, m_paid_by_action});
    m_page_menu->insertSeparator(first);
    m_page_menu->insertAction(first, lists);
    m_page_menu->insertSeparator(first);
    fext::SafeConnect(m_page_hiding.hide, &QAction::triggered, this, GuardPlace::PAGE, [this](bool) { hideChosen(); });
    fext::SafeConnect(m_page_hiding.hide_text, &QAction::triggered, this, GuardPlace::PAGE, [this](bool) { hideCurrentText(); });
    fext::SafeConnect(m_page_hiding.mute, &QAction::triggered, this, GuardPlace::PAGE, [this](bool) { muteCurrentPayer(); });
    fext::SafeConnect(m_paid_by_action, &QAction::triggered, this, GuardPlace::PAGE, [this](bool) { searchCurrentPayer(); });
    fext::SafeConnect(lists, &QAction::triggered, this, GuardPlace::PAGE, [this](bool) { openModeration(); });
    // The entries say what they can do for the current row while the menu shows; otherwise they stay enabled, so
    // that Delete always reaches its handler, which looks at the rows itself.
    fext::SafeConnect(m_page_menu, &QMenu::aboutToShow, this, GuardPlace::PAGE, [this] { updateModerationActions(); });
    fext::SafeConnect(m_page_menu, &QMenu::aboutToHide, this, GuardPlace::PAGE, [this] {
        for (QAction* const action : {m_page_hiding.hide, m_page_hiding.hide_text, m_page_hiding.mute, m_paid_by_action}) action->setEnabled(true);
    });
    // The row menu offers the same entries for the rows it is opened on, decided and copied when it is made ready: it
    // acts on them by their identity, as on its own row, also when the list changes under it. Its hiding takes no
    // key: Delete is the More menu's, for the rows chosen in the list.
    m_row_hiding = makeHidingEntries();
    m_row_hiding.hide->setObjectName(QStringLiteral("rowHideAction"));
    m_row_hiding.hide_text->setObjectName(QStringLiteral("rowHideTextAction"));
    m_row_hiding.mute->setObjectName(QStringLiteral("rowMuteAction"));
    m_actions->addRowEntries({m_row_hiding.hide, m_row_hiding.hide_text, m_row_hiding.mute}, [this](int row) {
        m_row_target = rowMenuTarget(row);
        ShowHidingTarget(m_row_hiding, m_row_target);
    });
    fext::SafeConnect(m_row_hiding.hide, &QAction::triggered, this, GuardPlace::PAGE, [this](bool) { hideMessages(m_row_target); });
    fext::SafeConnect(m_row_hiding.hide_text, &QAction::triggered, this, GuardPlace::PAGE, [this](bool) { hideText(m_row_target); });
    fext::SafeConnect(m_row_hiding.mute, &QAction::triggered, this, GuardPlace::PAGE, [this](bool) { mutePayer(m_row_target); });
    fext::SafeConnect(m_status_line, &FextStatusLine::undoClicked, this, GuardPlace::PAGE, [this] { undoModeration(); });
    fext::SafeConnect(m_status_line, &FextStatusLine::noticeEnded, this, GuardPlace::PAGE, [this] {
        m_undo = Undo{};
        showSearchProgress();
    });
    fext::SafeConnect(m_model, &FextMessageModel::progressChanged, this, GuardPlace::PAGE, [this] {
        m_status_line->setRepeatsUntracked(m_model->repeatsUntracked());
    });
    // Undo from the keyboard: Ctrl+Z while the notice shows (the search box keeps Ctrl+Z for its own text), and Tab
    // reaches Undo right after Stop, before the list.
    QShortcut* const undo{new QShortcut(QKeySequence::Undo, this)};
    undo->setContext(Qt::WidgetWithChildrenShortcut);
    fext::SafeConnect(undo, &QShortcut::activated, this, GuardPlace::PAGE, [this] {
        if (m_status_line->undoButton()->isVisible()) m_status_line->undoButton()->click();
    });
    QWidget::setTabOrder(m_status_line->stopButton(), m_status_line->undoButton());
    QWidget::setTabOrder(m_status_line->undoButton(), ui->viewTableButton);
    // The settings read at the start may hide messages already.
    m_status_line->setRulesHide(rulesHide());
}

bool FextPage::rulesHide() const
{
    const bool lists{m_moderation && (!m_moderation->messages().empty() || !m_moderation->payers().empty() || !m_moderation->texts().empty())};
    return lists || m_settings.min_fee_rate > 0 || m_settings.ascii_only || m_settings.hide_repeated;
}

void FextPage::applyRules()
{
    // Every change of the lists or of the settings that hide comes here.
    m_status_line->setRulesHide(rulesHide());
    fext::RowFilter filter{rulesFilter()};
    // A search that runs goes on, with the new rules.
    if (m_searching) {
        filter.text = m_model->filter().text;
        filter.paid_by = m_model->filter().paid_by;
    }
    if (sorted()) {
        m_sorted_place.keep = m_sorted->shownOrder() == m_sorted->order();
        m_sorted->setFilter(filter);
    }
    if (m_sorted_shown) {
        // The list in chain order follows behind it, around the place it had.
        if (m_model->narrowFilter(filter) || m_model->showAgain(filter)) return;
        if (m_chain_place.at_newest_end || m_chain_place.anchor.unconfirmed || m_model->rowCount() == 0) {
            m_model->setFilter(filter);
        } else {
            m_model->setFilter(filter, m_chain_place.anchor.key);
        }
        return;
    }
    // A change that only hides (a hide, a mute, a stricter rule) takes the hidden rows out where they are: the screen
    // keeps its place, and a current row that goes hands over to the row after it (the model and the view see to it).
    // A choice that waits for the rows of an earlier change gives way to that.
    FextTableView* const view{shownView()};
    if (m_model->narrowFilter(filter)) {
        view->forgetChoice();
        return;
    }
    // Rows hidden before show again. What was current stays current and what was selected stays selected, by the rows'
    // identities: the view chooses them again as the list brings their rows, and selects a row shown again between the
    // first and the last row of a selected range too.
    view->restoreChoice(view->choice());
    // Messages shown again by their ids go back in where they were: nothing is read anew.
    if (m_model->showAgain(filter)) return;
    // Otherwise the list is read anew around the first row on the screen, which keeps its place once it is read again.
    const FextTableView::Place place{view->place()};
    if (!m_record || m_shut_down || place.at_newest_end || place.anchor.unconfirmed || m_model->rowCount() == 0) {
        view->restorePlace(place);
        m_model->setFilter(filter);
        return;
    }
    view->restorePlace(place);
    m_model->setFilter(filter, place.anchor.key);
}

std::vector<const FextRowData*> FextPage::chosenRows() const
{
    std::vector<const FextRowData*> rows;
    FextTableView* const view{shownView()};
    if (!view->selectionModel()) return rows;
    const QItemSelection selection{view->selectionModel()->selection()};
    for (const QItemSelectionRange& range : selection) {
        for (int row = range.top(); row <= range.bottom() && rows.size() < MAX_HIDDEN_AT_ONCE; ++row) {
            if (const FextRowData* const data{shownRows().rowDataAt(row)}) rows.push_back(data);
        }
    }
    if (selection.isEmpty()) {
        if (const FextRowData* const data{currentRowData()}) rows.push_back(data);
    }
    return rows;
}

const FextRowData* FextPage::currentRowData() const
{
    const QModelIndex current{shownView()->currentIndex()};
    return current.isValid() ? shownRows().rowDataAt(current.row()) : nullptr;
}

FextPage::HidingTarget FextPage::TargetOf(const std::vector<const FextRowData*>& rows, const FextRowData* row)
{
    HidingTarget target;
    for (const FextRowData* const chosen : rows) target.messages.push_back({chosen->txid, chosen->vout, chosen->height, 0});
    if (row && row->has_text_hash) {
        target.text = true;
        target.text_hash = row->text_hash;
        // The list shows the user which text it is by the start of the row's line, as the list showed it.
        target.text_sample = row->preview.text().toStdString();
    }
    // The loader gives a payer's script only when it has an address: the list keeps and shows the address.
    if (row && !row->payer_script.empty()) {
        target.payer = row->payer_script;
        target.payer_address = row->paid_by_address;
    }
    return target;
}

FextPage::HidingTarget FextPage::rowMenuTarget(int row) const
{
    // A right click on a selected row keeps the selection, and on another row selects that one alone (Qt's views); the
    // menu key opens the menu on the current row, which may be outside the selection.
    const FextRowData* const data{shownRows().rowDataAt(row)};
    const QItemSelectionModel* const selection{shownView()->selectionModel()};
    std::vector<const FextRowData*> rows;
    if (row >= 0 && selection && selection->isRowSelected(row, QModelIndex())) {
        rows = chosenRows();
    } else if (data) {
        rows.push_back(data);
    }
    return TargetOf(rows, data);
}

void FextPage::SetHideText(QAction& hide, size_t messages)
{
    if (messages > 1) {
        hide.setText(tr("Hide the selected messages"));
    } else {
        hide.setText(tr("Hide this message"));
    }
}

FextPage::HidingEntries FextPage::makeHidingEntries()
{
    HidingEntries entries;
    entries.hide = new QAction(this);
    SetHideText(*entries.hide, 1);
    entries.hide_text = new QAction(tr("Hide messages with this text"), this);
    entries.mute = new QAction(tr("Mute this payer…"), this);
    return entries;
}

void FextPage::ShowHidingTarget(const HidingEntries& entries, const HidingTarget& target)
{
    SetHideText(*entries.hide, target.messages.size());
    entries.hide->setEnabled(!target.messages.empty());
    entries.hide_text->setEnabled(target.text);
    entries.mute->setEnabled(!target.payer.empty());
}

void FextPage::updateModerationActions()
{
    const FextRowData* const current{currentRowData()};
    ShowHidingTarget(m_page_hiding, TargetOf(chosenRows(), current));
    m_paid_by_action->setEnabled(current && !current->paid_by_address.isEmpty());
}

bool FextPage::reportChange(FextModeration::Change change, FextStatusLine::Problem full)
{
    if (change == FextModeration::Change::FULL) {
        m_status_line->showProblem(full);
        return false;
    }
    if (change == FextModeration::Change::ALREADY) return false;
    if (m_moderation->saveFailed()) {
        m_status_line->showProblem(FextStatusLine::Problem::NOT_SAVED);
        return false;
    }
    return true;
}

void FextPage::hideChosen()
{
    hideMessages(TargetOf(chosenRows(), nullptr));
}

void FextPage::hideCurrentText()
{
    hideText(TargetOf({}, currentRowData()));
}

void FextPage::muteCurrentPayer()
{
    mutePayer(TargetOf({}, currentRowData()));
}

void FextPage::hideMessages(HidingTarget target)
{
    // What the rows name was copied first (the target): the list may change while the user is asked.
    const std::vector<fext::HiddenMessage>& messages{target.messages};
    if (messages.empty()) return;
    if (messages.size() > HIDE_WITHOUT_ASKING &&
        !fext::AskToConfirm(this, tr("Hide %1 messages? They are only not shown, on this computer: Hidden and muted shows them again.")
                                      .arg(fext::NumberText(int64_t(messages.size()))),
                            tr("Hide"))) {
        return;
    }
    if (!reportChange(m_moderation->hideMessages(messages), FextStatusLine::Problem::MESSAGES_FULL)) return;
    m_undo = Undo{};
    m_undo.kind = Undo::Kind::MESSAGES;
    for (const fext::HiddenMessage& message : messages) m_undo.messages.emplace_back(message.txid, message.vout);
    m_status_line->showNotice(FextStatusLine::Notice::HIDDEN, int(messages.size()));
}

void FextPage::hideText(HidingTarget target)
{
    if (!target.text) return;
    if (!reportChange(m_moderation->hideText(target.text_hash, target.text_sample), FextStatusLine::Problem::TEXTS_FULL)) return;
    m_undo = Undo{};
    m_undo.kind = Undo::Kind::TEXT;
    m_undo.text = target.text_hash;
    m_status_line->showNotice(FextStatusLine::Notice::TEXT_HIDDEN);
}

void FextPage::mutePayer(HidingTarget target)
{
    if (target.payer.empty()) return;
    FextMuteDialog dialog(target.payer_address, this);
    if (dialog.exec() != QDialog::Accepted) return;
    if (!reportChange(m_moderation->mutePayer(target.payer), FextStatusLine::Problem::PAYERS_FULL)) return;
    m_undo = Undo{};
    m_undo.kind = Undo::Kind::PAYER;
    m_undo.payer = target.payer;
    m_status_line->showNotice(FextStatusLine::Notice::MUTED);
}

void FextPage::searchCurrentPayer()
{
    const FextRowData* const row{currentRowData()};
    if (!row || row->paid_by_address.isEmpty()) return;
    const bool same_mode{m_search_bar->mode() == FextSearchBar::Mode::PAID_BY};
    m_search_bar->typeText(row->paid_by_address);
    m_search_bar->setMode(FextSearchBar::Mode::PAID_BY);
    // A new mode runs the search by itself.
    if (same_mode) runSearch(true);
}

void FextPage::undoModeration()
{
    const Undo undo{std::move(m_undo)};
    m_undo = Undo{};
    switch (undo.kind) {
    case Undo::Kind::MESSAGES:
        m_moderation->unhideMessages(undo.messages);
        break;
    case Undo::Kind::TEXT:
        m_moderation->unhideTexts({undo.text});
        break;
    case Undo::Kind::PAYER:
        m_moderation->unmutePayers({undo.payer});
        break;
    case Undo::Kind::NONE:
        break;
    }
    showSearchProgress();
}

void FextPage::openModeration()
{
    if (!m_moderation_dialog) {
        // A child of the page, as the other dialogs: it changes the lists, and the page follows them.
        m_moderation_dialog = new FextModerationDialog(*m_moderation, this);
        m_moderation_dialog->setAttribute(Qt::WA_DeleteOnClose);
    }
    if (m_moderation_dialog->isVisible()) m_moderation_dialog->raise();
    m_moderation_dialog->show();
    m_moderation_dialog->activateWindow();
}

void FextPage::chooseHideRepeated(bool hide)
{
    m_settings.hide_repeated = hide;
    QSettings settings;
    fext::WriteHideRepeated(settings, hide);
    showSettingsFacts();
    // Switched on, the loader forgets the texts it met before: the first copy it meets from now on is shown.
    if (hide) {
        m_moderation->restartRepeated();
    } else {
        applyRules();
    }
}

void FextPage::chooseAsciiOnly(bool only)
{
    m_settings.ascii_only = only;
    QSettings settings;
    fext::WriteAsciiOnly(settings, only);
    showSettingsFacts();
    applyRules();
}

void FextPage::chooseMinFeeRate(qint64 rate)
{
    m_settings.min_fee_rate = std::max<int64_t>(0, std::min<int64_t>(rate, fext::MAX_MIN_FEE_RATE));
    QSettings settings;
    fext::WriteMinFeeRate(settings, m_settings.min_fee_rate);
    showSettingsFacts();
    applyRules();
}
