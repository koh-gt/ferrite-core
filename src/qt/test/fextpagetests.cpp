// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <qt/test/fextpagetests.h>

#include <chainparams.h>
#include <opreturn/names.h>
#include <qt/fext/fextbanner.h>
#include <qt/fext/fextbannerarea.h>
#include <qt/fext/fextcarddelegate.h>
#include <qt/fext/fexthistorydialog.h>
#include <qt/fext/fextloader.h>
#include <qt/fext/fextmessagemodel.h>
#include <qt/fext/fextpage.h>
#include <qt/fext/fextpendingswitch.h>
#include <qt/fext/fextsearchbar.h>
#include <qt/fext/fextsettings.h>
#include <qt/fext/fextsettingsdialog.h>
#include <qt/fext/fextstyle.h>
#include <qt/fext/fexttableview.h>
#include <qt/fext/fexttexts.h>
#include <qt/fext/fextunread.h>
#include <qt/fext/safeconnect.h>
#include <qt/guiutil.h>
#include <qt/test/fexttestutil.h>
#include <test/util/opreturn.h>
#include <tinyformat.h>
#include <util/system.h>
#include <validation.h>

#include <algorithm>
#include <atomic>
#include <limits>
#include <map>
#include <memory>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include <QAbstractButton>
#include <QAbstractSpinBox>
#include <QApplication>
#include <QButtonGroup>
#include <QCheckBox>
#include <QDate>
#include <QDateTime>
#include <QElapsedTimer>
#include <QEvent>
#include <QFrame>
#include <QHeaderView>
#include <QImage>
#include <QItemSelectionModel>
#include <QLabel>
#include <QLayout>
#include <QLineEdit>
#include <QListWidget>
#include <QLocale>
#include <QPointer>
#include <QPushButton>
#include <QRadioButton>
#include <QScrollArea>
#include <QScrollBar>
#include <QSettings>
#include <QSpinBox>
#include <QStackedWidget>
#include <QTest>
#include <QToolButton>
#include <QWheelEvent>

using namespace fexttest;
using opreturn::GapReason;
using opreturn::MempoolRemovalReason;
using opreturn::RecordChange;
using Column = FextMessageModel::Column;

namespace {

//! Every case's record of Qt's messages; made by init(), checked and destroyed by cleanup().
std::unique_ptr<QtMessageLog> g_qt_messages;

//! The first row on a view's screen, and the key of a row.
int TopRow(const FextTableView& view) { return view.rowAt(0); }
opreturn::RowKey KeyAt(const FextMessageModel& model, int row)
{
    return model.index(row, 0).data(FextMessageModel::KeyRole).value<FextItemKey>().key;
}

//! The rows a view has selected, in order.
std::set<int> SelectedRows(const FextTableView& view)
{
    std::set<int> rows;
    for (const QModelIndex& index : view.selectionModel()->selectedRows(FextMessageModel::CARD_COLUMN)) rows.insert(index.row());
    for (const QModelIndex& index : view.selectionModel()->selectedRows(FextMessageModel::STATE_COLUMN)) rows.insert(index.row());
    return rows;
}

bool AtBottom(const FextTableView& view)
{
    return view.verticalScrollBar()->value() == view.verticalScrollBar()->maximum();
}

/**
 * A page in the card view with three messages: "first", `middle` and "third", each of transaction 7 at heights 0 to
 * 2, so that every fact the card header shows is the same for any `middle` of one length. `layout` is where the
 * middle card draws its two lines in the returned picture of the view.
 */
QImage RenderCards(const std::string& middle, FextCardDelegate::CardLayout& layout)
{
    PageFixture f(false);
    f.page->showView(fext::ListView::CARDS);
    AddMessage(*f.record, 0, 0, "first", 7);
    AddMessage(*f.record, 1, 0, middle, 7);
    AddMessage(*f.record, 2, 0, "third", 7);
    f.record->Show({{0, 2}});
    // An inactive window paints with other colours: the same colours either way, whichever window has the focus.
    QPalette palette{f.page->palette()};
    for (int role = 0; role < QPalette::NColorRoles; ++role) {
        palette.setColor(QPalette::Inactive, QPalette::ColorRole(role), palette.color(QPalette::Active, QPalette::ColorRole(role)));
    }
    f.page->setPalette(palette);
    f.page->attachRecord(f.record);
    if (f.messages().size() != 3) return {};
    FextTableView& view{*f.page->cardView()};
    layout = FextCardDelegate::Layout(view.visualRect(f.model().index(1, FextMessageModel::CARD_COLUMN)), view.font());
    return Grab(*view.viewport());
}

//! Whether two pictures are the same outside a rectangle (inside it when `inside`).
bool Same(const QImage& a, const QImage& b, const QRect& rect, bool inside)
{
    if (a.size() != b.size()) return false;
    for (int y = 0; y < a.height(); ++y) {
        for (int x = 0; x < a.width(); ++x) {
            if (rect.contains(x, y) == inside && a.pixel(x, y) != b.pixel(x, y)) return false;
        }
    }
    return true;
}

//! The number of different colours in a rectangle of a picture: 1 where only a background is.
int Colors(const QImage& image, const QRect& rect)
{
    std::set<QRgb> colors;
    for (int y = rect.top(); y <= rect.bottom(); ++y) {
        for (int x = rect.left(); x <= rect.right(); ++x) colors.insert(image.pixel(x, y));
    }
    return int(colors.size());
}

//! The width of the end of a card's header that the tests look at: where an unconfirmed card's chip has its frame.
constexpr int HEADER_END_WIDTH{6};

//! Whether a rectangle of a picture holds a dark pixel: text drawn in it.
bool HasInk(const QImage& image, const QRect& rect)
{
    for (int y = rect.top(); y <= rect.bottom(); ++y) {
        for (int x = rect.left(); x <= rect.right(); ++x) {
            if (qGray(image.pixel(x, y)) < 128) return true;
        }
    }
    return false;
}

//! Turns the mouse wheel one notch down over a widget, as a user does who scrolls over it without clicking it.
void WheelDown(QWidget& widget)
{
    // A notch of a mouse wheel, in eighths of a degree.
    constexpr int NOTCH{120};
    const QPointF position{widget.rect().center()};
    const QPointF global{widget.mapToGlobal(widget.rect().center())};
    // The constructor of Qt 5.9 is deprecated from Qt 5.15 on, and the one that replaces it is not in Qt 5.9.
#if QT_VERSION >= QT_VERSION_CHECK(5, 12, 0)
    QWheelEvent wheel(position, global, QPoint(), QPoint(0, -NOTCH), Qt::NoButton, Qt::NoModifier, Qt::NoScrollPhase, false);
#else
    QWheelEvent wheel(position, global, QPoint(), QPoint(0, -NOTCH), -NOTCH, Qt::Vertical, Qt::NoButton, Qt::NoModifier);
#endif
    QApplication::sendEvent(&widget, &wheel);
}

//! The history dialog the page opened, once it shows.
FextHistoryDialog* OpenHistory(FextPage& page)
{
    page.openHistory();
    FextHistoryDialog* dialog{page.findChild<FextHistoryDialog*>()};
    if (!dialog || !WaitFor([&] { return dialog->isVisible(); })) return nullptr;
    return dialog;
}

template <typename Widget>
Widget* Child(QWidget& parent, const char* name)
{
    return parent.findChild<Widget*>(QString::fromLatin1(name));
}

int Requests(const FakeRecord& record, FakeRecord::Request::Kind kind)
{
    const std::vector<FakeRecord::Request> requests{record.Requests()};
    return int(std::count_if(requests.begin(), requests.end(), [&](const FakeRecord::Request& r) { return r.kind == kind; }));
}

FakeRecord::Request LastRequest(const FakeRecord& record)
{
    const std::vector<FakeRecord::Request> requests{record.Requests()};
    return requests.empty() ? FakeRecord::Request{} : requests.back();
}

void NodeKnown(FakeRecord& record)
{
    record.EditStatus([](opreturn::RecordStatus& status) { status.node_known = true; });
    record.Notify(Change(RecordChange::STATUS));
}
//! The banners the page shows, top to bottom.
std::vector<fext::BannerId> ShownBanners(FextPage& page)
{
    return page.findChild<FextBannerArea*>()->shownBanners();
}

QString BannerText(FextPage& page, fext::BannerId id)
{
    return page.findChild<FextBannerArea*>()->banner(id)->text();
}

//! Counts the times the widgets it watches are shown or hidden.
class ShowHideCounter : public QObject
{
public:
    int count{0};
    bool eventFilter(QObject* watched, QEvent* event) override
    {
        if (event->type() == QEvent::Show || event->type() == QEvent::Hide) ++count;
        return QObject::eventFilter(watched, event);
    }
};

//! Waits until the page shows exactly these banners, top to bottom.
bool BannersAre(FextPage& page, const std::vector<fext::BannerId>& banners)
{
    return WaitFor([&] { return ShownBanners(page) == banners; });
}

//! The last count of new messages a page signalled for its button.
class UnreadWatch
{
public:
    explicit UnreadWatch(FextPage& page)
    {
        m_connection = QObject::connect(&page, &FextPage::unreadChanged, [this](int count, bool cut) {
            last_count = count;
            last_cut = cut;
            ++signals;
        });
    }
    ~UnreadWatch() { QObject::disconnect(m_connection); }
    int last_count{0};
    bool last_cut{false};
    int signals{0};

private:
    QMetaObject::Connection m_connection;
};

/**
 * A block of messages at `height`, one per transaction of `txids`, as the index adds it and says so; the snapshot
 * covers `coverage` (which holds the height) above `floor`.
 */
void BlockArrives(FakeRecord& record, int32_t height, const std::vector<uint32_t>& txids, std::vector<opreturn::HeightRange> coverage, int32_t floor = -1)
{
    uint32_t row{0};
    for (const uint32_t txid : txids) AddMessage(record, height, row++, "message of " + std::to_string(txid), txid);
    record.Show(std::move(coverage), floor);
    record.Notify(Change(RecordChange::ROWS_ADDED | RecordChange::STATUS, {height, height}));
}

//! Every key of the GUI settings outside the group "fext/", with its value.
std::map<QString, QVariant> PlainSettings()
{
    QSettings settings;
    std::map<QString, QVariant> plain;
    for (const QString& key : settings.allKeys()) {
        if (!key.startsWith(QStringLiteral("fext/"))) plain.emplace(key, settings.value(key));
    }
    return plain;
}

/**
 * Whether Tab reaches a control. Of the checkable buttons of an exclusive group (Table and Chat, the views of the
 * settings), Qt puts one in the Tab order, the checked or focused one, and the arrow keys move between them: the
 * group is reached when one of them is.
 */
bool ReachedByTab(const QWidget& widget)
{
    const QAbstractButton* const button{qobject_cast<const QAbstractButton*>(&widget)};
    QList<QAbstractButton*> group;
    if (button && button->isCheckable() && button->group() && button->group()->exclusive()) group = button->group()->buttons();
    if (button && button->isCheckable() && button->autoExclusive() && button->parentWidget()) {
        for (QAbstractButton* const sibling : button->parentWidget()->findChildren<QAbstractButton*>(QString(), Qt::FindDirectChildrenOnly)) {
            if (sibling->autoExclusive()) group << sibling;
        }
    }
    if (group.isEmpty()) return widget.focusPolicy() & Qt::TabFocus;
    return std::any_of(group.begin(), group.end(), [](const QAbstractButton* member) { return member->focusPolicy() & Qt::TabFocus; });
}

//! The guard place that the test hook makes throw once; -1: none.
std::atomic<int> g_throw_at{-1};

void ThrowOnce(fext::GuardPlace place)
{
    int expected{int(place)};
    if (g_throw_at.compare_exchange_strong(expected, -1)) throw std::runtime_error("a test makes this place throw");
}
} // namespace

void FextPageTests::initTestCase()
{
    QVERIFY2(FontsDrawText(), "no font draws text: the platform needs fonts (minimal:enable_fonts or offscreen)");
    // Numbers are written as in English, so that the expected texts are fixed.
    QLocale::setDefault(QLocale(QLocale::English, QLocale::UnitedStates));
}

void FextPageTests::init()
{
    // No setting stored but that the introduction was read (its own case removes it).
    QSettings().remove(QStringLiteral("fext"));
    QSettings().setValue(QStringLiteral("fext/introShown"), true);
    g_qt_messages = std::make_unique<QtMessageLog>();
}

void FextPageTests::cleanup()
{
    const QStringList messages{g_qt_messages->messages()};
    g_qt_messages.reset();
    QSettings().remove(QStringLiteral("fext"));
    QVERIFY2(messages.isEmpty(), qPrintable(messages.join(QStringLiteral("\n"))));
}

void FextPageTests::cleanupTestCase()
{
    QLocale::setDefault(QLocale::system());
    fext::GuardTestHookRef() = nullptr;
}

//! The switch between the table and the chat cards keeps the place in the list (the first row on the screen, or the
//! newest end that the view followed), the selection and the current row, in both directions, by the buttons and by
//! Ctrl+Shift+V. Only the view shown holds the model, and a new message that comes while the cards are shown is
//! followed there.
void FextPageTests::switchKeepsPosition()
{
    PageFixture f(false);
    AddMessageRun(*f.record, 0, 1999);
    f.record->Show({{0, 1999}});
    f.page->attachRecord(f.record);
    QVERIFY(f.settle());
    FextTableView& table{*f.page->tableView()};
    FextTableView& cards{*f.page->cardView()};
    QCOMPARE(f.page->shownView(), &table);
    QVERIFY(!cards.model());

    // In the middle of the list, with a selection of two runs and the current row between them.
    table.verticalScrollBar()->setValue(table.verticalScrollBar()->maximum() / 2);
    QVERIFY(f.settle());
    const int top{TopRow(table)};
    const opreturn::RowKey top_key{KeyAt(f.model(), top)};
    QVERIFY(top > 100);
    table.selectionModel()->select(QItemSelection(f.model().index(top + 1, 0), f.model().index(top + 3, Column::COLUMN_COUNT - 1)),
                                   QItemSelectionModel::Select);
    table.selectionModel()->select(QItemSelection(f.model().index(top + 6, 0), f.model().index(top + 6, Column::COLUMN_COUNT - 1)),
                                   QItemSelectionModel::Select);
    table.selectionModel()->setCurrentIndex(f.model().index(top + 2, Column::MESSAGE_COLUMN), QItemSelectionModel::NoUpdate);
    const std::set<int> selected{top + 1, top + 2, top + 3, top + 6};
    QVERIFY(SelectedRows(table) == selected);

    f.page->findChild<QToolButton*>(QStringLiteral("viewCardsButton"))->click();
    QCOMPARE(f.page->shownView(), &cards);
    QVERIFY(!table.model());
    QCOMPARE(cards.model(), &f.model());
    QVERIFY(f.model().cardsShown());
    QVERIFY(WaitFor([&] { return TopRow(cards) == top; }));
    QVERIFY(KeyAt(f.model(), TopRow(cards)) == top_key);
    QVERIFY(SelectedRows(cards) == selected);
    QCOMPARE(cards.currentIndex().row(), top + 2);
    // Only the card column shows, as wide as the view.
    for (int column = 0; column < Column::COLUMN_COUNT; ++column) {
        QCOMPARE(cards.isColumnHidden(column), column != FextMessageModel::CARD_COLUMN);
    }
    QVERIFY(QSettings().value(QStringLiteral("fext/view")).toString() == QStringLiteral("cards"));

    // Scrolled on in the cards and back to the table with the keyboard: the table takes the cards' place.
    cards.verticalScrollBar()->setValue(cards.verticalScrollBar()->value() + 5 * cards.verticalHeader()->defaultSectionSize());
    QVERIFY(f.settle());
    const int card_top{TopRow(cards)};
    QCOMPARE(card_top, top + 5);
    f.page->activateWindow();
    QVERIFY(QTest::qWaitForWindowActive(f.page.get()));
    cards.setFocus();
    QTest::keyClick(&cards, Qt::Key_V, Qt::ControlModifier | Qt::ShiftModifier);
    QCOMPARE(f.page->shownView(), &table);
    QVERIFY(table.hasFocus());
    QVERIFY(!cards.model());
    QVERIFY(!f.model().cardsShown());
    QVERIFY(WaitFor([&] { return TopRow(table) == card_top; }));
    QVERIFY(SelectedRows(table) == selected);
    QCOMPARE(table.currentIndex().row(), top + 2);
    QVERIFY(QSettings().value(QStringLiteral("fext/view")).toString() == QStringLiteral("table"));
    // The table's columns are as they were: the hidden ones hidden, the message stretching.
    QVERIFY(table.isColumnHidden(Column::TRANSACTION_COLUMN));
    QVERIFY(!table.isColumnHidden(Column::TIME_COLUMN));
    QCOMPARE(table.horizontalHeader()->sectionResizeMode(Column::MESSAGE_COLUMN), QHeaderView::Stretch);

    // At the newest end: the cards show it too, and follow a new message.
    table.verticalScrollBar()->setValue(table.verticalScrollBar()->maximum());
    QVERIFY(f.settle());
    f.page->showView(fext::ListView::CARDS);
    QVERIFY(WaitFor([&] { return AtBottom(cards) && cards.verticalScrollBar()->maximum() > 0; }));
    AddMessage(*f.record, 2000, 0, "message 2000", 2001);
    f.record->Show({{0, 2000}});
    f.record->Notify(Change(RecordChange::ROWS_ADDED | RecordChange::STATUS, {2000, 2000}));
    QCOMPARE(f.messages().last(), QStringLiteral("message 2000"));
    QVERIFY(WaitFor([&] { return AtBottom(cards); }));
    QCOMPARE(cards.rowAt(cards.viewport()->height() - 1), f.model().rowCount() - 1);
    f.page->showView(fext::ListView::TABLE);
    QVERIFY(WaitFor([&] { return AtBottom(table) && table.verticalScrollBar()->maximum() > 0; }));
}

//! The view chosen is stored and a new page opens in it; a stored value that is not one of the two views opens the
//! table and is replaced by "table".
void FextPageTests::viewStoredAndChecked()
{
    {
        PageFixture f(false);
        QCOMPARE(f.page->view(), fext::ListView::TABLE);
        f.page->showView(fext::ListView::CARDS);
    }
    PageFixture cards(false);
    QCOMPARE(cards.page->view(), fext::ListView::CARDS);
    QCOMPARE(cards.page->shownView(), cards.page->cardView());
    QVERIFY(cards.page->findChild<QToolButton*>(QStringLiteral("viewCardsButton"))->isChecked());
    QVERIFY(!cards.page->findChild<QToolButton*>(QStringLiteral("viewTableButton"))->isChecked());
    for (const QVariant& bad : {QVariant{7}, QVariant{QStringLiteral("Cards")}, QVariant{QStringList{QStringLiteral("cards")}}, QVariant{true}}) {
        QSettings().setValue(QStringLiteral("fext/view"), bad);
        PageFixture f(false);
        QCOMPARE(f.page->view(), fext::ListView::TABLE);
        QCOMPARE(QSettings().value(QStringLiteral("fext/view")), QVariant{QStringLiteral("table")});
    }
}

//! Every kind of row as a card: a confirmed message, unconfirmed and confirming ones with their chip, a gap in the
//! history, a message with nothing visible, one that is longer than the card, and right-to-left ones. Screen readers
//! get the message as the card's text and its time, size and state (never a part of the message) as its
//! description; in the table, the message cell has no description.
void FextPageTests::cardsShowEveryKindOfRow()
{
    PageFixture f(false);
    FakeRecord& record{*f.record};
    AddMessage(record, 10, 0, "a confirmed message", 11);
    AddMessage(record, 11, 0, std::string(3, ' '), 12);
    AddMessage(record, 20, 0, std::string(300, 'w') + " the end", 21);
    AddMessage(record, 21, 0, "\xd7\xa9\xd7\x9c\xd7\x95\xd7\x9d \xd7\xa2\xd7\x95\xd7\x9c\xd7\x9d", 22);
    record.SetGapReason({12, 19}, GapReason::PRUNED);
    record.Show({{10, 11}, {20, 21}});
    record.SetMempool(true);
    record.PutUnconfirmed(Unconfirmed(500, "waiting for a block"));
    opreturn::MempoolEntry confirming{Unconfirmed(501, "in a block soon")};
    confirming.confirming = true;
    confirming.confirming_height = 22;
    confirming.confirming_hash = BlockId(22);
    record.PutUnconfirmed(confirming);
    record.PublishMempool();
    f.page->showView(fext::ListView::CARDS);
    f.page->attachRecord(f.record);
    QCOMPARE(f.messages().size(), 8);
    QCOMPARE(f.kinds(), QStringLiteral("GMMGMMUU"));
    const FextMessageModel& model{f.model()};
    const auto card = [&](int row, int role) { return model.index(row, FextMessageModel::CARD_COLUMN).data(role).toString(); };
    QCOMPARE(card(0, Qt::DisplayRole), QStringLiteral("History not read yet: blocks 0 to 9"));
    QCOMPARE(card(3, Qt::AccessibleTextRole), QStringLiteral("History missing: blocks 12 to 19 (pruned before FEXT read them)"));
    QCOMPARE(card(1, Qt::DisplayRole), QStringLiteral("a confirmed message"));
    QCOMPARE(card(1, Qt::AccessibleTextRole), card(1, Qt::DisplayRole));
    const QString time{GUIUtil::dateTimeStr(1700000010)};
    QCOMPARE(card(1, Qt::AccessibleDescriptionRole), QStringLiteral("%1, 19 bytes").arg(time));
    const QString payer{model.index(1, 0).data(FextMessageModel::PaidByRole).toString()};
    const QString dot{QStringLiteral(" ") + QChar(0x00B7) + QStringLiteral(" ")};
    QCOMPARE(card(1, FextMessageModel::CardHeaderRole), time + dot + payer.left(12) + QChar(0x2026) + payer.right(8) + dot + QStringLiteral("19 B") + dot +
                                                         QStringLiteral("5.0 atom/vB"));
    QCOMPARE(card(2, Qt::DisplayRole), QStringLiteral("(no visible text, 3 spaces)"));
    QCOMPARE(model.index(6, 0).data(FextMessageModel::StateRole).toInt(), int(fext::MessageState::UNCONFIRMED));
    QCOMPARE(model.index(7, 0).data(FextMessageModel::StateRole).toInt(), int(fext::MessageState::CONFIRMING));
    QCOMPARE(card(6, Qt::AccessibleDescriptionRole), QStringLiteral("%1, 19 bytes, unconfirmed").arg(GUIUtil::dateTimeStr(1800000000)));
    QCOMPARE(card(7, Qt::AccessibleDescriptionRole), QStringLiteral("%1, 15 bytes, confirming").arg(GUIUtil::dateTimeStr(1800000000)));
    // The header of an unconfirmed message whose fee is not known yet has no fee rate.
    QVERIFY(!card(6, FextMessageModel::CardHeaderRole).contains(QStringLiteral("atom/vB")));
    FextTableView& view{*f.page->cardView()};
    // Three lines of the view's font.
    for (int row = 0; row < model.rowCount(); ++row) QCOMPARE(view.rowHeight(row), 3 * QFontMetrics(view.font()).height());
    Shot(*f.page, QStringLiteral("cards-every-kind"));
    // The chip of an unconfirmed card at the end of its header, and none on a confirmed card: the end of the header
    // holds more than its background only there.
    QVERIFY(f.settle());
    const QImage picture{Grab(*view.viewport())};
    const auto header_end = [&](int row) {
        const QRect header{FextCardDelegate::Layout(view.visualRect(model.index(row, FextMessageModel::CARD_COLUMN)), view.font()).header};
        return QRect(header.right() - HEADER_END_WIDTH + 1, header.top(), HEADER_END_WIDTH, header.height());
    };
    QVERIFY(Colors(picture, header_end(6)) > 1);
    QVERIFY(Colors(picture, header_end(7)) > 1);
    QCOMPARE(Colors(picture, header_end(1)), 1);

    // A dark palette and a large font.
    QPalette dark;
    dark.setColor(QPalette::Window, QColor(37, 37, 38));
    dark.setColor(QPalette::WindowText, QColor(230, 230, 230));
    dark.setColor(QPalette::Base, QColor(30, 30, 30));
    dark.setColor(QPalette::AlternateBase, QColor(45, 45, 48));
    dark.setColor(QPalette::Text, QColor(230, 230, 230));
    dark.setColor(QPalette::Button, QColor(50, 50, 52));
    dark.setColor(QPalette::ButtonText, QColor(230, 230, 230));
    dark.setColor(QPalette::Highlight, QColor(38, 79, 120));
    dark.setColor(QPalette::HighlightedText, QColor(255, 255, 255));
    f.page->setPalette(dark);
    // The keyboard moves through the cards and selects them (the keys go to the view itself, focused or not).
    view.setCurrentIndex(model.index(1, FextMessageModel::CARD_COLUMN));
    QTest::keyClick(&view, Qt::Key_Down);
    QCOMPARE(view.currentIndex().row(), 2);
    QVERIFY(view.selectionModel()->isRowSelected(2, QModelIndex()));
    QTest::keyClick(&view, Qt::Key_Up);
    QCOMPARE(view.currentIndex().row(), 1);
    QVERIFY(view.selectionModel()->isRowSelected(1, QModelIndex()));
    Shot(*f.page, QStringLiteral("cards-dark-palette"));
    f.page->setPalette(QApplication::palette());
    // A large font makes every card higher at once, as high as its lines need.
    const int normal_height{view.rowHeight(0)};
    QFont large{f.page->font()};
    large.setPointSizeF(large.pointSizeF() * 1.6);
    f.page->setFont(large);
    QVERIFY(FextCardDelegate::CardHeight(view.font()) > normal_height);
    for (int row = 0; row < model.rowCount(); ++row) QCOMPARE(view.rowHeight(row), FextCardDelegate::CardHeight(view.font()));
    // The picture once the page around the cards is laid out for the font too.
    const QToolButton& chat{*f.page->findChild<QToolButton*>(QStringLiteral("viewCardsButton"))};
    QVERIFY(WaitFor([&] { return chat.width() >= chat.sizeHint().width(); }));
    Shot(*f.page, QStringLiteral("cards-large-font"));
    f.page->setFont(QFont{});

    // In the table the message cell has no description.
    f.page->showView(fext::ListView::TABLE);
    QVERIFY(model.index(1, FextMessageModel::MESSAGE_COLUMN).data(Qt::AccessibleDescriptionRole).toString().isEmpty());
    QVERIFY(model.index(0, FextMessageModel::MESSAGE_COLUMN).data(Qt::DisplayRole).toString().isEmpty());
}

//! The rows that say a read failed show their text in a card too: a height whose rows could not be read across its
//! card, a message whose read failed in its message line. Back in the table, their text spans the row as the model
//! says, also for rows that failed or were read again while the cards were shown (the table held no model then).
void FextPageTests::cardsShowFailedReads()
{
    PageFixture f(false);
    FakeRecord& record{*f.record};
    for (int32_t height = 0; height < 10; ++height) AddMessage(record, height, 0, "a message", uint32_t(height + 1));
    record.Show({{0, 9}});
    f.page->attachRecord(f.record);
    QCOMPARE(f.messages().size(), 10);
    const QString failed{"This message could not be read. Try again."};
    // A message whose read fails (row 5), then a new height whose rows cannot be read (row 10).
    record.FailRow({5, 0});
    RecordChange update{Change(RecordChange::ROWS_UPDATED)};
    update.updated = {5, 5};
    record.Notify(update);
    QVERIFY(WaitFor([&] { return f.model().index(5, Column::PAID_BY_COLUMN).data().toString() == failed; }));
    AddMessage(record, 10, 0, "message 10", 11);
    record.FailRow({10, 0});
    record.Show({{0, 10}});
    record.Notify(Change(RecordChange::ROWS_ADDED | RecordChange::STATUS, {10, 10}));
    QVERIFY(WaitFor([&] { return f.kinds() == QStringLiteral("MMMMMMMMMMF"); }));
    FextTableView& table{*f.page->tableView()};
    QVERIFY(WaitFor([&] { return table.columnSpan(5, Column::PAID_BY_COLUMN) == Column::COLUMN_COUNT - Column::PAID_BY_COLUMN; }));
    QCOMPARE(table.columnSpan(10, 0), int(Column::COLUMN_COUNT));

    f.page->showView(fext::ListView::CARDS);
    for (const int row : {5, 10}) {
        const QModelIndex card{f.model().index(row, FextMessageModel::CARD_COLUMN)};
        QCOMPARE(card.data(Qt::DisplayRole).toString(), row == 5 ? failed : QStringLiteral("The messages of block 10 could not be read. Try again."));
        QVERIFY(card.data(FextMessageModel::ProgramTextRole).toBool());
        QCOMPARE(card.data(Qt::ToolTipRole).toString(), QStringLiteral("Press Enter to read it again"));
    }
    Shot(*f.page, QStringLiteral("cards-failed-reads"));
    // While the cards are shown, row 5 is read again and the read of row 3 fails.
    record.Repair({5, 0});
    f.model().retryRow(5);
    QVERIFY(WaitFor([&] { return f.model().index(5, FextMessageModel::CARD_COLUMN).data().toString() == QStringLiteral("a message"); }));
    record.FailRow({3, 0});
    update.updated = {3, 3};
    record.Notify(update);
    QVERIFY(WaitFor([&] { return f.model().index(3, FextMessageModel::CARD_COLUMN).data().toString() == failed; }));

    f.page->showView(fext::ListView::TABLE);
    QCOMPARE(table.columnSpan(3, Column::PAID_BY_COLUMN), Column::COLUMN_COUNT - Column::PAID_BY_COLUMN);
    QCOMPARE(table.columnSpan(5, Column::PAID_BY_COLUMN), 1);
    QCOMPARE(table.columnSpan(10, 0), int(Column::COLUMN_COUNT));
}

//! A message that holds line breaks and text that looks like the header of a card draws nothing in its card's
//! header, and nothing outside its message line: the card's pixels are those of a plain message of the same size
//! everywhere but in the message line. Run for samples of the hostile corpus too.
void FextPageTests::cardHeaderNotFromText()
{
    const std::string fake_header{"x\n14 Nov 2026 09:12 \xc2\xb7 mfhXeSLceNue\xe2\x80\xa6MmyEM2c5 \xc2\xb7 44 B \xc2\xb7 5.0 atom/vB\nblock 1,094,000"};
    std::vector<std::string> hostile{fake_header, std::string{"\xe2\x80\xae"} + fake_header,
                                     "Z\xcc\xb6\xcc\xb7\xcc\xb8\xcc\xb9\xcd\x81\xcd\x82\xcc\x96\xcc\x97\xcc\x98\xcc\xb6\xcc\xb7\xcc\xb8\xcc\xb9\xcd\x81"};
    for (const opreturn::test::HostileSample& sample : opreturn::test::HostileCorpus()) {
        // Bytes that are not UTF-8 are not listed by default (binary messages are hidden).
        if (sample.utf8) hostile.emplace_back(sample.bytes.begin(), sample.bytes.end());
    }
    for (const std::string& text : hostile) {
        FextCardDelegate::CardLayout plain_layout, layout;
        const QImage plain{RenderCards(std::string(text.size(), 'p'), plain_layout)};
        QVERIFY(!plain.isNull());
        const QImage drawn{RenderCards(text, layout)};
        QVERIFY(!drawn.isNull());
        QCOMPARE(layout.header, plain_layout.header);
        QCOMPARE(layout.message, plain_layout.message);
        QVERIFY(HasInk(plain, layout.header));
        // The same pixels everywhere but in the message line.
        QVERIFY2(Same(plain, drawn, layout.message, false), text.c_str());
    }
    FextCardDelegate::CardLayout layout;
    const QImage drawn{RenderCards(fake_header, layout)};
    QVERIFY(HasInk(drawn, layout.message));

    // A card too narrow for its header: the header is cut to its rectangle, and the card's margin beside it stays
    // empty.
    {
        PageFixture narrow(false);
        AddMessage(*narrow.record, 0, 0, "a message", 7);
        narrow.record->Show({{0, 0}});
        narrow.page->showView(fext::ListView::CARDS);
        narrow.page->attachRecord(narrow.record);
        QVERIFY(narrow.settle());
        FextTableView& view{*narrow.page->cardView()};
        // The search box is at least as wide as an address (its minimum width), which keeps the page, a window of its
        // own, wider than such a card: hidden here, as this part is about the card alone. The layout gives the window
        // its new minimum width when it is done again, before the resize.
        narrow.page->searchBar()->hide();
        narrow.page->layout()->activate();
        narrow.page->resize(240, 680);
        QVERIFY(WaitFor([&] { return view.viewport()->width() < 300; }));
        QVERIFY(narrow.settle());
        const QModelIndex card{narrow.model().index(0, FextMessageModel::CARD_COLUMN)};
        const QRect rect{view.visualRect(card)};
        const QRect header{FextCardDelegate::Layout(rect, view.font()).header};
        QVERIFY(GUIUtil::TextWidth(QFontMetrics(fext::CardHeaderFont(view.font())), card.data(FextMessageModel::CardHeaderRole).toString()) > header.width());
        const QImage picture{Grab(*view.viewport())};
        QVERIFY(HasInk(picture, header));
        QCOMPARE(Colors(picture, QRect(header.right() + 1, header.top(), rect.right() - header.right(), header.height())), 1);
    }

    // A page of them, for the picture: each card's text is its message as the display rules give it.
    PageFixture f(false);
    for (size_t i = 0; i < hostile.size(); ++i) AddMessage(*f.record, int32_t(i), 0, hostile[i], 7);
    f.record->Show({{0, int32_t(hostile.size()) - 1}});
    f.page->showView(fext::ListView::CARDS);
    f.page->attachRecord(f.record);
    QVERIFY(f.settle());
    QCOMPARE(f.messages().size(), int(hostile.size()));
    for (size_t i = 0; i < hostile.size(); ++i) {
        const QModelIndex card{f.model().index(int(i), FextMessageModel::CARD_COLUMN)};
        QCOMPARE(card.data(Qt::AccessibleTextRole), card.data(Qt::DisplayRole));
        QVERIFY(!card.data(FextMessageModel::CardHeaderRole).toString().contains(QStringLiteral("mfhXeSLceNue")));
    }
    f.page->cardView()->scrollToTop();
    Shot(*f.page, QStringLiteral("cards-hostile-samples"));
}

//! The history dialog shows the index's state and reason, its size against its limit, its messages and blocks, and
//! the missing ranges of the history newest first with the text of each reason, at most the newest 100 of them: with
//! the most ranges a snapshot holds (MAX_GAP_RANGES, 12,003) it lists 100 and says how many older ones it leaves
//! out. Under each switch whose option was set at start, a note names the option with its value.
void FextPageTests::historyShowsTheRecord()
{
    FextHistoryDialog dialog{nullptr};
    FextHistoryDialog::Facts facts;
    facts.has_status = true;
    facts.attached = true;
    facts.status.state = opreturn::State::BACKFILLING;
    facts.status.node_known = true;
    facts.status.size_bytes = 412 * (uint64_t{1} << 20);
    facts.status.cap_bytes = uint64_t{1} << 30;
    facts.status.rows = 1234567;
    facts.status.blocks = 1;
    facts.status.live_tip = 30000;
    facts.status.oldest_visible = 25;
    facts.status.oldest_visible_time = 1700000000;
    auto visibility = std::make_shared<opreturn::Visibility>();
    std::vector<opreturn::GapRange> gaps;
    for (int32_t i = 0; i < int32_t(opreturn::MAX_GAP_RANGES); ++i) {
        gaps.push_back({2 * i + 1, 2 * i + 1, i % 2 ? GapReason::PRUNED : GapReason::PENDING});
    }
    visibility->gaps = std::make_shared<const std::vector<opreturn::GapRange>>(std::move(gaps));
    visibility->coverage = std::make_shared<const std::vector<opreturn::HeightRange>>();
    facts.visibility = visibility;
    facts.record_kept = true;
    facts.options.record_setting = QStringLiteral("-opreturnindex=1");
    facts.options.max_size_setting = QStringLiteral("-opreturnmaxsize=1024");
    facts.status.explicit_options = opreturn::EXPLICIT_MAXSIZE;
    dialog.showFacts(facts);
    QCOMPARE(Child<QLabel>(dialog, "stateValue")->text(), QStringLiteral("Reading older blocks"));
    QCOMPARE(Child<QLabel>(dialog, "sizeValue")->text(), QStringLiteral("412 MiB of 1.0 GiB"));
    QCOMPARE(Child<QLabel>(dialog, "messagesValue")->text(), QStringLiteral("1,234,567 (in 1 block)"));
    QCOMPARE(Child<QLabel>(dialog, "historyValue")->text(), QStringLiteral("From block 25 (%1) to block 30,000").arg(fext::DateText(1700000000)));
    const QListWidget& list{*Child<QListWidget>(dialog, "gapList")};
    QCOMPARE(list.count(), FextHistoryDialog::MAX_LISTED_RANGES);
    QCOMPARE(list.item(0)->text(), QStringLiteral("History not read yet: blocks 24,005 to 24,005"));
    QCOMPARE(list.item(1)->text(), QStringLiteral("History missing: blocks 24,003 to 24,003 (pruned before FEXT read them)"));
    QCOMPARE(list.item(99)->text(), QStringLiteral("History missing: blocks 23,807 to 23,807 (pruned before FEXT read them)"));
    QCOMPARE(Child<QLabel>(dialog, "gapsMore")->text(), QStringLiteral("11,903 older ranges are not listed."));
    // One range more than are listed; a size and a limit a byte above a unit, rounded up.
    auto one_more = std::make_shared<opreturn::Visibility>(*visibility);
    one_more->gaps = std::make_shared<const std::vector<opreturn::GapRange>>(visibility->gaps->end() - (FextHistoryDialog::MAX_LISTED_RANGES + 1), visibility->gaps->end());
    facts.visibility = one_more;
    facts.status.size_bytes = (uint64_t{1} << 20) + 1;
    facts.status.cap_bytes = (uint64_t{1} << 30) + 1;
    dialog.showFacts(facts);
    QCOMPARE(Child<QLabel>(dialog, "gapsMore")->text(), QStringLiteral("1 older range is not listed."));
    QCOMPARE(Child<QLabel>(dialog, "sizeValue")->text(), QStringLiteral("2 MiB of 1.1 GiB"));
    facts.visibility = visibility;
    facts.status.size_bytes = 412 * (uint64_t{1} << 20);
    facts.status.cap_bytes = uint64_t{1} << 30;
    dialog.showFacts(facts);
    // The notes: only under the switch whose option is set.
    QVERIFY(Child<QLabel>(dialog, "recordNote")->isHidden());
    QVERIFY(Child<QLabel>(dialog, "mempoolNote")->isHidden());
    QVERIFY(!Child<QLabel>(dialog, "sizeLimitNote")->isHidden());
    QCOMPARE(Child<QLabel>(dialog, "sizeLimitNote")->text(),
             QStringLiteral("Set by -opreturnmaxsize=1024 (in ferrite.conf or on the command line). Your choice here lasts until the program restarts."));
    QCOMPARE(Child<QSpinBox>(dialog, "sizeLimit")->value(), 1024);
    dialog.resize(640, 620);
    Shot(dialog, QStringLiteral("history-12003-ranges"));

    // A trimmed history, few ranges, no limit; the record failed; each note shown.
    auto trimmed = std::make_shared<opreturn::Visibility>(*visibility);
    trimmed->gaps = std::make_shared<const std::vector<opreturn::GapRange>>(std::vector<opreturn::GapRange>{{40, 49, GapReason::UNREADABLE}, {60, 61, GapReason::SKIPPED}});
    trimmed->floor = 20;
    facts.visibility = trimmed;
    facts.status.state = opreturn::State::FAILED;
    facts.status.reason = opreturn::FailReason::WRITE_FAILED;
    facts.status.cap_bytes = 0;
    facts.status.explicit_options = opreturn::EXPLICIT_RECORD | opreturn::EXPLICIT_MEMPOOL | opreturn::EXPLICIT_MAXSIZE;
    facts.options.mempool_setting = QStringLiteral("-opreturnmempool=0");
    dialog.showFacts(facts);
    QCOMPARE(Child<QLabel>(dialog, "stateValue")->text(), QStringLiteral("Failed: it could not be written"));
    QCOMPARE(Child<QLabel>(dialog, "sizeValue")->text(), QStringLiteral("412 MiB (no limit)"));
    QCOMPARE(list.count(), 3);
    QCOMPARE(list.item(0)->text(), QStringLiteral("History not read in this session: blocks 60 to 61 (tried again at the next start)"));
    QCOMPARE(list.item(1)->text(), QStringLiteral("History missing: blocks 40 to 49 (could not be read; tried again at the next start)"));
    QCOMPARE(list.item(2)->text(), QStringLiteral("History missing: blocks 0 to 19 (removed to stay under the size limit)"));
    QVERIFY(Child<QLabel>(dialog, "gapsMore")->isHidden());
    for (const char* note : {"recordNote", "mempoolNote", "sizeLimitNote"}) QVERIFY(!Child<QLabel>(dialog, note)->isHidden());
    QCOMPARE(Child<QLabel>(dialog, "mempoolNote")->text(),
             QStringLiteral("Set by -opreturnmempool=0 (in ferrite.conf or on the command line). Your choice here lasts until the program restarts."));
    Shot(dialog, QStringLiteral("history-failed-with-notes"));
    // Each state's name.
    const std::vector<std::pair<opreturn::State, QString>> states{
        {opreturn::State::OFF, "Off"}, {opreturn::State::OPENING, "Opening"}, {opreturn::State::RUNNING, "Up to date with the node"},
        {opreturn::State::PAUSED_LOW_DISK, "Paused: not enough disk space"}, {opreturn::State::STOPPING, "Stopping"}, {opreturn::State::STOPPED, "Stopped"}};
    for (const auto& state : states) {
        facts.status.state = state.first;
        facts.status.reason = opreturn::FailReason::NONE;
        dialog.showFacts(facts);
        QCOMPARE(Child<QLabel>(dialog, "stateValue")->text(), state.second);
    }
}

//! Sizes are rounded up before their unit is chosen: a size just below a unit is 1 of it. Dates and numbers follow the
//! default locale (the program's language), not the system's.
void FextPageTests::sizeAndDateTexts()
{
    const std::vector<std::pair<uint64_t, QString>> sizes{
        {0, "0 B"}, {1023, "1,023 B"}, {1024, "1 KiB"}, {1025, "2 KiB"}, {(uint64_t{1} << 20) - 1, "1 MiB"}, {(uint64_t{1} << 20) + 1, "2 MiB"},
        {(uint64_t{1} << 30) - 1, "1.0 GiB"}, {(uint64_t{1} << 30) + 1, "1.1 GiB"}, {uint64_t{3} << 29, "1.5 GiB"},
        {(uint64_t{1} << 40) - 1, "1.0 TiB"}, {(uint64_t{1} << 40) + 1, "1.1 TiB"}, {uint64_t{5000} << 40, "5,000.0 TiB"}};
    for (const auto& size : sizes) QCOMPARE(fext::SizeText(size.first), size.second);
    const QDate date{QDateTime::fromMSecsSinceEpoch(qint64{1700000000} * 1000).date()};
    QLocale::setDefault(QLocale(QLocale::German, QLocale::Germany));
    const QString german_date{fext::DateText(1700000000)};
    const QString german_number{fext::NumberText(1234567)};
    QLocale::setDefault(QLocale(QLocale::English, QLocale::UnitedStates));
    QCOMPARE(german_date, QLocale(QLocale::German, QLocale::Germany).toString(date, QLocale::ShortFormat));
    QCOMPARE(german_number, QStringLiteral("1.234.567"));
    QCOMPARE(fext::DateText(1700000000), QLocale(QLocale::English, QLocale::UnitedStates).toString(date, QLocale::ShortFormat));
    QVERIFY(german_date != fext::DateText(1700000000));
}

//! The dialog's switches call the index's only while the index acts on them: not before the node is known, not once
//! the index has stopped, and the record's not while it has failed (Rebuild makes it again). A choice is stored when
//! the user makes it; the switch shows it until the index carries it out, and what the index reports after that or
//! after a while; a notification in between does not turn it back.
void FextPageTests::historySwitchesFollowTheIndex()
{
    PageFixture f(false);
    FakeRecord& record{*f.record};
    AddMessageRun(record, 0, 9);
    record.Show({{0, 9}});
    record.SetMempool(true);
    f.page->attachRecord(f.record);
    QVERIFY(f.settle());
    FextHistoryDialog* const dialog{OpenHistory(*f.page)};
    QVERIFY(dialog);
    QCheckBox& keep{*Child<QCheckBox>(*dialog, "recordSwitch")};
    QCheckBox& unconfirmed{*Child<QCheckBox>(*dialog, "mempoolSwitch")};
    QSpinBox& limit{*Child<QSpinBox>(*dialog, "sizeLimit")};
    QPushButton& rebuild{*Child<QPushButton>(*dialog, "rebuildButton")};
    // Before the node is known the index would ignore every switch.
    QVERIFY(keep.isChecked() && unconfirmed.isChecked());
    for (QWidget* control : std::vector<QWidget*>{&keep, &unconfirmed, &limit, &rebuild}) QVERIFY(!control->isEnabled());
    NodeKnown(record);
    QVERIFY(WaitFor([&] { return keep.isEnabled(); }));
    QVERIFY(unconfirmed.isEnabled() && limit.isEnabled() && rebuild.isEnabled());

    // A choice the index does not carry out, and no notification: once the hold has ended the switch shows what the
    // index reports (the page does not ask while the index runs).
    unconfirmed.click();
    QVERIFY(!unconfirmed.isChecked());
    QVERIFY(LastRequest(record).kind == FakeRecord::Request::Kind::MEMPOOL_ENABLED && !LastRequest(record).enabled);
    QVERIFY(WaitFor([&] { return unconfirmed.isChecked(); }, FextPendingSwitch::HOLD_MS + 1000));

    // Off: asked, stored, shown as asked though the index has not done it and a notification came in between.
    keep.click();
    QCOMPARE(int(Requests(record, FakeRecord::Request::Kind::RECORD_ENABLED)), 1);
    QVERIFY(!LastRequest(record).enabled && !LastRequest(record).ignored);
    QCOMPARE(QSettings().value(QStringLiteral("fext/record")), QVariant{false});
    record.Notify(Change(RecordChange::STATUS));
    QVERIFY(f.settle());
    QVERIFY(!keep.isChecked());
    // The index carries it out: still off, and stays so.
    record.RaiseRemovals();
    record.Show({});
    record.SetState(opreturn::State::OFF);
    record.Notify(Change(RecordChange::STATUS));
    QVERIFY(f.settle());
    QVERIFY(!keep.isChecked());
    QCOMPARE(Child<QLabel>(*dialog, "stateValue")->text(), QStringLiteral("Off"));
    // Off, the record is not rebuilt: the dialog does not offer it, and the page does not do it when asked.
    QVERIFY(!rebuild.isEnabled() && keep.isEnabled());
    {
        MessageBoxAnswerer answer{QStringLiteral("Rebuild")};
        Q_EMIT dialog->rebuildRequested();
        QVERIFY(f.settle());
        QVERIFY(answer.texts.isEmpty());
    }
    QCOMPARE(Requests(record, FakeRecord::Request::Kind::REBUILD), 0);
    // On again, and the index does not do it: after the hold the switch shows what the index reports (the page asks
    // once a second while the index is off).
    keep.click();
    QVERIFY(keep.isChecked());
    QVERIFY(LastRequest(record).enabled);
    QCOMPARE(QSettings().value(QStringLiteral("fext/record")), QVariant{true});
    QTest::qWait(FextPendingSwitch::HOLD_MS + 200);
    QVERIFY(WaitFor([&] { return !keep.isChecked(); }, 3000));

    // Unconfirmed messages off: asked and stored; the list goes off when the index says so.
    unconfirmed.click();
    QVERIFY(LastRequest(record).kind == FakeRecord::Request::Kind::MEMPOOL_ENABLED && !LastRequest(record).enabled);
    QCOMPARE(QSettings().value(QStringLiteral("fext/mempool")), QVariant{false});
    record.SetMempool(false);
    QVERIFY(WaitFor([&] { return !unconfirmed.isChecked(); }));

    // Failed: the record's switch is off-limits, the others stay.
    record.SetState(opreturn::State::FAILED, opreturn::FailReason::READ_FAILED);
    record.Notify(Change(RecordChange::STATUS));
    QVERIFY(WaitFor([&] { return !keep.isEnabled(); }));
    QVERIFY(unconfirmed.isEnabled() && limit.isEnabled() && rebuild.isEnabled());
    // Stopping (a switch is made once the run has ended): offered. Stopped with the node: nothing.
    record.SetState(opreturn::State::STOPPING);
    record.Notify(Change(RecordChange::STATUS));
    QVERIFY(WaitFor([&] { return keep.isEnabled(); }));
    record.SetState(opreturn::State::STOPPED);
    record.Notify(Change(RecordChange::STATUS));
    QVERIFY(WaitFor([&] { return !keep.isEnabled() && !unconfirmed.isEnabled() && !limit.isEnabled() && !rebuild.isEnabled(); }));
    // Every request the page made was one the index acts on.
    for (const FakeRecord::Request& request : record.Requests()) QVERIFY(!request.ignored);
    Shot(*dialog, QStringLiteral("history-index-stopped"));
}

//! The size limit is chosen in MiB and given to the index in bytes, at the limits of the box too; a value the index
//! may not take is refused at once, leaves the index's limit shown and stores nothing. A limit above what may be
//! set (the default of a large pruned node) is shown as it is; one that is not a whole number of MiB is rounded up.
//! A notification that does not change the limit leaves what the user is typing alone.
void FextPageTests::historySizeLimitInBytes()
{
    PageFixture f(false);
    FakeRecord& record{*f.record};
    record.EditStatus([](opreturn::RecordStatus& status) { status.node_known = true; });
    f.page->attachRecord(f.record);
    QVERIFY(f.settle());
    FextHistoryDialog* const dialog{OpenHistory(*f.page)};
    QVERIFY(dialog);
    QSpinBox& limit{*Child<QSpinBox>(*dialog, "sizeLimit")};
    QCOMPARE(limit.value(), 0);
    QCOMPARE(limit.text(), QStringLiteral("No limit"));
    const auto choose = [&](const QString& typed) {
        limit.setFocus();
        limit.selectAll();
        QTest::keyClicks(&limit, typed);
        QTest::keyClick(&limit, Qt::Key_Return);
    };
    for (const int64_t mib : {int64_t{2048}, opreturn::MAX_MAX_SIZE_MIB, opreturn::MIN_MAX_SIZE_MIB, int64_t{0}}) {
        choose(QString::number(mib));
        const FakeRecord::Request request{LastRequest(record)};
        QVERIFY(request.kind == FakeRecord::Request::Kind::MAX_SIZE && !request.ignored);
        QCOMPARE(request.bytes, uint64_t(mib) * 1048576);
        QCOMPARE(QSettings().value(QStringLiteral("fext/maxSize")).toLongLong(), qlonglong(mib));
        QVERIFY(WaitFor([&] { return limit.value() == int(mib); }));
        QCOMPARE(record.getStatus().cap_bytes, uint64_t(mib) * 1048576);
    }
    // 1 to 99 MiB may not be set: refused at once, without a call of the index; the limit shown is the index's,
    // nothing is stored.
    choose(QStringLiteral("2048"));
    for (const QString& refused : {QStringLiteral("99"), QStringLiteral("1")}) {
        const size_t requests{record.Requests().size()};
        choose(refused);
        QCOMPARE(record.Requests().size(), requests);
        QCOMPARE(limit.value(), 2048);
        QCOMPARE(QSettings().value(QStringLiteral("fext/maxSize")).toLongLong(), qlonglong{2048});
    }
    // The limit of a large pruned node, above what may be set, and one that is not a whole number of MiB.
    record.EditStatus([](opreturn::RecordStatus& status) { status.cap_bytes = uint64_t{5000000} << 20; });
    record.Notify(Change(RecordChange::STATUS));
    QVERIFY(WaitFor([&] { return limit.value() == 5000000; }));
    record.EditStatus([](opreturn::RecordStatus& status) { status.cap_bytes = (uint64_t{1} << 30) + 1; });
    record.Notify(Change(RecordChange::STATUS));
    QVERIFY(WaitFor([&] { return limit.value() == 1025; }));
    // Typing, and a notification that does not change the limit: the typed text stays.
    limit.setFocus();
    limit.selectAll();
    QTest::keyClicks(&limit, QStringLiteral("777"));
    record.Notify(Change(RecordChange::STATUS));
    QVERIFY(f.settle());
    QCOMPARE(limit.text(), QStringLiteral("777 MiB"));
}

//! The mouse wheel does not change the size limit while its box does not have the keyboard focus. A limit below the
//! record's size, which removes the oldest messages at once, is asked first: refused, nothing is asked of the index
//! and the box shows the index's limit again; accepted, the limit is set and stored. A limit above the size, and no
//! limit, are set without a question.
void FextPageTests::historySizeLimitAsks()
{
    PageFixture f(false);
    FakeRecord& record{*f.record};
    record.EditStatus([](opreturn::RecordStatus& status) {
        status.node_known = true;
        status.pruned = true;
        status.size_bytes = uint64_t{1900} << 20;
        status.cap_bytes = uint64_t{2048} << 20;
    });
    f.page->attachRecord(f.record);
    QVERIFY(f.settle());
    FextHistoryDialog* const dialog{OpenHistory(*f.page)};
    QVERIFY(dialog);
    dialog->activateWindow();
    QVERIFY(QTest::qWaitForWindowActive(dialog));
    QSpinBox& limit{*Child<QSpinBox>(*dialog, "sizeLimit")};
    QCOMPARE(limit.value(), 2048);
    Child<QPushButton>(*dialog, "closeButton")->setFocus();
    QVERIFY(!limit.hasFocus());
    // Before Qt delivers a wheel event of the window system to a widget whose focus policy takes the wheel
    // (WheelFocus, a spin box's default), it gives that widget the focus, and the box would then step. An event the
    // test sends gives no focus, so the box's policy (StrongFocus, in the form) is checked as such.
    QCOMPARE(limit.focusPolicy(), Qt::StrongFocus);
    // A notch where the pointer over the box is, on its line edit (from which the event goes on to the box), and on
    // the box itself.
    QLineEdit* const edit{limit.findChild<QLineEdit*>()};
    QVERIFY(edit);
    WheelDown(*edit);
    WheelDown(limit);
    QVERIFY(f.settle());
    QCOMPARE(limit.value(), 2048);
    QVERIFY(!limit.hasFocus());
    QCOMPARE(Requests(record, FakeRecord::Request::Kind::MAX_SIZE), 0);
    // With the focus, the wheel steps it: 1,948 MiB, above the size.
    limit.setFocus();
    QVERIFY(limit.hasFocus());
    WheelDown(limit);
    QCOMPARE(Requests(record, FakeRecord::Request::Kind::MAX_SIZE), 1);
    QCOMPARE(LastRequest(record).bytes, uint64_t{1948} << 20);
    QVERIFY(WaitFor([&] { return limit.value() == 1948; }));
    // Below the size: asked, and refused.
    const auto question = [](const QString& limit_text) {
        return QStringLiteral("Lower the size limit of the FEXT record to %1? The record takes 1.9 GiB now: its oldest messages are removed to "
                              "bring it under the limit. A node that keeps only the newest blocks cannot bring them back. Your wallet is not "
                              "affected.")
            .arg(limit_text);
    };
    // A step down to 1,848 MiB: the question names the limit as the box shows it, not as a size rounded up to a tenth
    // of a GiB ("1.9 GiB", which is also the record's size).
    {
        MessageBoxAnswerer answer{QString{}};
        QTest::keyClick(&limit, Qt::Key_Down);
        QCOMPARE(answer.texts, QStringList{question(QStringLiteral("1,848 MiB"))});
    }
    QCOMPARE(Requests(record, FakeRecord::Request::Kind::MAX_SIZE), 1);
    QVERIFY(WaitFor([&] { return limit.value() == 1948; }));
    const auto choose = [&](const QString& typed) {
        limit.setFocus();
        limit.selectAll();
        QTest::keyClicks(&limit, typed);
        QTest::keyClick(&limit, Qt::Key_Return);
    };
    {
        MessageBoxAnswerer answer{QString{}};
        choose(QStringLiteral("1000"));
        QCOMPARE(answer.texts, QStringList{question(QStringLiteral("1,000 MiB"))});
    }
    QCOMPARE(Requests(record, FakeRecord::Request::Kind::MAX_SIZE), 1);
    QCOMPARE(limit.value(), 1948);
    QCOMPARE(QSettings().value(QStringLiteral("fext/maxSize")).toLongLong(), qlonglong{1948});
    // Asked, and accepted.
    {
        MessageBoxAnswerer answer{QStringLiteral("Lower the limit")};
        choose(QStringLiteral("1000"));
        QCOMPARE(answer.texts, QStringList{question(QStringLiteral("1,000 MiB"))});
    }
    QCOMPARE(Requests(record, FakeRecord::Request::Kind::MAX_SIZE), 2);
    QCOMPARE(LastRequest(record).bytes, uint64_t{1000} << 20);
    QCOMPARE(QSettings().value(QStringLiteral("fext/maxSize")).toLongLong(), qlonglong{1000});
    QVERIFY(WaitFor([&] { return limit.value() == 1000; }));
    // A value the index may not take, below the size: refused at once, not asked.
    {
        MessageBoxAnswerer answer{QString{}};
        choose(QStringLiteral("50"));
        QVERIFY(answer.texts.isEmpty());
    }
    QCOMPARE(Requests(record, FakeRecord::Request::Kind::MAX_SIZE), 2);
    QCOMPARE(limit.value(), 1000);
    QCOMPARE(QSettings().value(QStringLiteral("fext/maxSize")).toLongLong(), qlonglong{1000});
    // No limit: nothing is removed, nothing asked.
    {
        MessageBoxAnswerer answer{QString{}};
        choose(QStringLiteral("0"));
        QVERIFY(answer.texts.isEmpty());
    }
    QCOMPARE(Requests(record, FakeRecord::Request::Kind::MAX_SIZE), 3);
    QCOMPARE(LastRequest(record).bytes, uint64_t{0});
}

//! The question names what the page knows. A first limit below the record's size is asked with "Set"; a limit above
//! the present one removes nothing more and is not asked, even while the size measured last is above it. While the
//! record is off since the start nothing has measured it: the dialog says that its size is not known, and a first
//! limit or one below the present limit is asked with a text that names no size. Refused, nothing is asked of the
//! index and nothing is stored; accepted, the limit is set and stored.
void FextPageTests::historySizeLimitQuestions()
{
    PageFixture f(false);
    FakeRecord& record{*f.record};
    record.EditStatus([](opreturn::RecordStatus& status) {
        status.node_known = true;
        status.size_bytes = uint64_t{1900} << 20;
    });
    f.page->attachRecord(f.record);
    QVERIFY(f.settle());
    FextHistoryDialog* const dialog{OpenHistory(*f.page)};
    QVERIFY(dialog);
    QSpinBox& limit{*Child<QSpinBox>(*dialog, "sizeLimit")};
    const QLabel& size{*Child<QLabel>(*dialog, "sizeValue")};
    QCOMPARE(size.text(), QStringLiteral("1.9 GiB (no limit)"));
    const auto choose = [&](const QString& typed) {
        limit.setFocus();
        limit.selectAll();
        QTest::keyClicks(&limit, typed);
        QTest::keyClick(&limit, Qt::Key_Return);
    };
    const auto limit_calls = [&] { return Requests(record, FakeRecord::Request::Kind::MAX_SIZE); };
    const auto stored = [] { return QSettings().value(QStringLiteral("fext/maxSize")).toLongLong(); };
    // A first limit, below the size.
    {
        MessageBoxAnswerer answer{QStringLiteral("Set the limit")};
        choose(QStringLiteral("1000"));
        QCOMPARE(answer.texts, QStringList{QStringLiteral("Set a size limit of 1,000 MiB for the FEXT record? The record takes 1.9 GiB now: its oldest "
                                                          "messages are removed to bring it under the limit. A node that keeps only the newest blocks "
                                                          "cannot bring them back. Your wallet is not affected.")});
    }
    QCOMPARE(limit_calls(), 1);
    QCOMPARE(LastRequest(record).bytes, uint64_t{1000} << 20);
    QVERIFY(WaitFor([&] { return limit.value() == 1000; }));
    // A higher one while the size measured last is still above it.
    {
        MessageBoxAnswerer answer{QString{}};
        choose(QStringLiteral("1500"));
        QVERIFY(answer.texts.isEmpty());
    }
    QCOMPARE(limit_calls(), 2);
    QCOMPARE(LastRequest(record).bytes, uint64_t{1500} << 20);
    QVERIFY(WaitFor([&] { return limit.value() == 1500; }));
    choose(QStringLiteral("0"));
    QCOMPARE(limit_calls(), 3);
    QVERIFY(WaitFor([&] { return limit.value() == 0; }));

    // Off since the start: the record's files were never measured.
    record.SetState(opreturn::State::OFF);
    record.EditStatus([](opreturn::RecordStatus& status) { status.size_bytes = 0; });
    record.Notify(Change(RecordChange::STATUS));
    QVERIFY(WaitFor([&] { return size.text() == QStringLiteral("Not known while the record is off"); }));
    Shot(*dialog, QStringLiteral("history-size-not-known"));
    const auto question = [](const QString& limit_text) {
        return QStringLiteral("Set the size limit of the FEXT record to %1? If the record is larger than that, its oldest messages are removed to "
                              "bring it under the limit, as soon as the record runs. A node that keeps only the newest blocks cannot bring them "
                              "back. Your wallet is not affected.")
            .arg(limit_text);
    };
    {
        MessageBoxAnswerer answer{QString{}};
        choose(QStringLiteral("100"));
        QCOMPARE(answer.texts, QStringList{question(QStringLiteral("100 MiB"))});
    }
    QCOMPARE(limit_calls(), 3);
    QCOMPARE(limit.value(), 0);
    QCOMPARE(stored(), qlonglong{0});
    {
        MessageBoxAnswerer answer{QStringLiteral("Set the limit")};
        choose(QStringLiteral("100"));
        QCOMPARE(answer.texts, QStringList{question(QStringLiteral("100 MiB"))});
    }
    QCOMPARE(limit_calls(), 4);
    QCOMPARE(LastRequest(record).bytes, uint64_t{100} << 20);
    QCOMPARE(stored(), qlonglong{100});
    QVERIFY(WaitFor([&] { return limit.value() == 100; }));
    // Above the present limit: not asked. Below it: asked.
    {
        MessageBoxAnswerer answer{QString{}};
        choose(QStringLiteral("2000"));
        QVERIFY(answer.texts.isEmpty());
    }
    QCOMPARE(limit_calls(), 5);
    QVERIFY(WaitFor([&] { return limit.value() == 2000; }));
    {
        MessageBoxAnswerer answer{QStringLiteral("Set the limit")};
        choose(QStringLiteral("1500"));
        QCOMPARE(answer.texts, QStringList{question(QStringLiteral("1,500 MiB"))});
    }
    QCOMPARE(limit_calls(), 6);
    QCOMPARE(LastRequest(record).bytes, uint64_t{1500} << 20);
    QCOMPARE(stored(), qlonglong{1500});
}

//! An open history dialog follows the index (a new state shows at its next notification) and goes with the page;
//! when the program quits it keeps the last state and offers no switch. Rebuild asks first, then asks the index.
void FextPageTests::historyFollowsAndGoesWithThePage()
{
    PageFixture f(false);
    FakeRecord& record{*f.record};
    record.EditStatus([](opreturn::RecordStatus& status) { status.node_known = true; });
    f.page->attachRecord(f.record);
    QVERIFY(f.settle());
    FextHistoryDialog* dialog{OpenHistory(*f.page)};
    QVERIFY(dialog);
    // Opened again: the same dialog, raised.
    QCOMPARE(OpenHistory(*f.page), dialog);
    QCOMPARE(int(f.page->findChildren<FextHistoryDialog*>().size()), 1);
    record.SetState(opreturn::State::PAUSED_LOW_DISK);
    record.Notify(Change(RecordChange::STATUS));
    QVERIFY(WaitFor([&] { return Child<QLabel>(*dialog, "stateValue")->text() == QStringLiteral("Paused: not enough disk space"); }));
    record.SetState(opreturn::State::RUNNING);
    record.Notify(Change(RecordChange::STATUS));
    {
        MessageBoxAnswerer accept{QStringLiteral("Rebuild")};
        Child<QPushButton>(*dialog, "rebuildButton")->click();
        QCOMPARE(accept.texts.size(), 1);
    }
    QCOMPARE(int(Requests(record, FakeRecord::Request::Kind::REBUILD)), 1);
    // The program quits: the page lets go of the index; the dialog keeps the state and offers nothing.
    QVERIFY(QMetaObject::invokeMethod(QCoreApplication::instance(), "aboutToQuit", Qt::DirectConnection));
    QCOMPARE(Child<QLabel>(*dialog, "stateValue")->text(), QStringLiteral("Up to date with the node"));
    QVERIFY(!Child<QCheckBox>(*dialog, "recordSwitch")->isEnabled());
    QVERIFY(!Child<QPushButton>(*dialog, "rebuildButton")->isEnabled());
    Child<QCheckBox>(*dialog, "mempoolSwitch")->click();
    QCOMPARE(int(Requests(record, FakeRecord::Request::Kind::MEMPOOL_ENABLED)), 0);
    // The page goes, and its dialog with it.
    const QPointer<FextHistoryDialog> watched{dialog};
    f.page.reset();
    QVERIFY(!watched);
    QVERIFY(WaitFor([] { return FextLoader::RunningThreads() == 0; }));
}

//! The choices for the index stored in the GUI settings are read in each form QSettings gives them back in, fext/mempool
//! as fext/record. When a page is made, a stored choice that is bad (of another type, other text, or a size limit
//! that may not be set) is removed, which is the key's default; good ones stay.
void FextPageTests::storedChoicesChecked()
{
    QSettings settings;
    for (const QVariant& value : {QVariant{false}, QVariant{QStringLiteral("false")}}) {
        settings.setValue(QStringLiteral("fext/record"), value);
        settings.setValue(QStringLiteral("fext/mempool"), value);
        settings.setValue(QStringLiteral("fext/maxSize"), QVariant{QStringLiteral("+4096")});
        const opreturn::StoredChoices choices{fext::ReadStoredChoices(settings)};
        QVERIFY(choices.record && !*choices.record);
        QVERIFY(choices.mempool && !*choices.mempool);
        QVERIFY(choices.max_size_mib && *choices.max_size_mib == 4096);
        PageFixture f(false);
        QCOMPARE(settings.value(QStringLiteral("fext/record")), value);
        QCOMPARE(settings.value(QStringLiteral("fext/mempool")), value);
        QCOMPARE(settings.value(QStringLiteral("fext/maxSize")), QVariant{QStringLiteral("+4096")});
    }
    struct Bad {
        const char* key;
        QVariant value;
    };
    for (const Bad& bad : std::vector<Bad>{{"fext/record", QVariant{1}}, {"fext/record", QVariant{QStringLiteral("False")}},
                                          {"fext/mempool", QVariant{QStringLiteral("yes")}}, {"fext/mempool", QVariant{2.0}},
                                          {"fext/maxSize", QVariant{50}}, {"fext/maxSize", QVariant{QStringLiteral("2048 MiB")}},
                                          {"fext/maxSize", QVariant{qlonglong{opreturn::MAX_MAX_SIZE_MIB} + 1}},
                                          {"fext/maxSize", QVariant{std::numeric_limits<qulonglong>::max()}}, {"fext/maxSize", QVariant{-100}}}) {
        settings.setValue(QString::fromLatin1(bad.key), bad.value);
        PageFixture f(false);
        QVERIFY2(!QSettings().contains(QString::fromLatin1(bad.key)), bad.key);
    }
    settings.setValue(QStringLiteral("fext/maxSize"), 0);
    PageFixture f(false);
    QCOMPARE(settings.value(QStringLiteral("fext/maxSize")).toInt(), 0);
}

//! The options the program was started with, as the tab shows them: each switch's option with its value under
//! whichever name was set (-noX is 0, a size limit as the number it reads), its first name alone when not set;
//! -blocksonly, and the rebuild option when it is true under either name.
void FextPageTests::startOptionsRead()
{
    {
        ArgsManager args;
        const fext::StartOptions options{fext::ReadStartOptions(args)};
        QVERIFY(!options.blocks_only && !options.reindex);
        QCOMPARE(options.record_setting, QStringLiteral("-opreturnindex"));
        QCOMPARE(options.mempool_setting, QStringLiteral("-opreturnmempool"));
        QCOMPARE(options.max_size_setting, QStringLiteral("-opreturnmaxsize"));
    }
    using opreturn::Option;
    // The options as ferrite.conf or the command line sets them: (name, value).
    using Settings = std::vector<std::pair<std::string, std::string>>;
    const auto start = [](const Settings& settings) {
        ArgsManager args;
        for (const auto& setting : settings) args.ForceSetArg(setting.first, setting.second);
        return fext::ReadStartOptions(args);
    };
    {
        const fext::StartOptions options{start({{opreturn::OptionAlias(Option::INDEX), "0"},
                                                {opreturn::OptionAlias(Option::MEMPOOL), "1"},
                                                {opreturn::OptionAlias(Option::MAX_SIZE), "+0100"},
                                                {opreturn::OptionAlias(Option::REINDEX), "1"},
                                                {"-blocksonly", "1"}})};
        QVERIFY(options.blocks_only && options.reindex);
        QCOMPARE(options.record_setting, QStringLiteral("-opreturnindex=0"));
        QCOMPARE(options.mempool_setting, QStringLiteral("-opreturnmempool=1"));
        QCOMPARE(options.max_size_setting, QStringLiteral("-opreturnmaxsize=100"));
    }
    const fext::StartOptions options{start({{opreturn::OptionName(Option::INDEX), "1"},
                                            {opreturn::OptionName(Option::MEMPOOL), "0"},
                                            {opreturn::OptionName(Option::MAX_SIZE), "2048"},
                                            {opreturn::OptionName(Option::REINDEX), "0"}})};
    QVERIFY(!options.blocks_only && !options.reindex);
    QCOMPARE(options.record_setting, QStringLiteral("-opreturnindex=1"));
    QCOMPARE(options.mempool_setting, QStringLiteral("-opreturnmempool=0"));
    QCOMPARE(options.max_size_setting, QStringLiteral("-opreturnmaxsize=2048"));
    // The prune target, as init set it from -prune, for the explanation of the history a pruned node misses; 0
    // without pruning.
    const bool prune_mode{fPruneMode};
    const uint64_t prune_target{nPruneTarget};
    fPruneMode = true;
    nPruneTarget = uint64_t{550} << 20;
    const uint64_t pruning{start({}).prune_target_bytes};
    fPruneMode = false;
    const uint64_t not_pruning{start({}).prune_target_bytes};
    fPruneMode = prune_mode;
    nPruneTarget = prune_target;
    QCOMPARE(pruning, uint64_t{550} << 20);
    QCOMPARE(not_pruning, uint64_t{0});
}

//! Each banner shows exactly its program text, with its numbers filled in from the field the banner names: the
//! state and the fail reason, disk_needed_bytes, backfill_height and live_tip and the pending heights of the
//! snapshot, header_tip - node_tip, oldest_visible and its time, the floor and cap_bytes, the dropped count of the
//! unconfirmed list, and the options the program was started with.
void FextPageTests::bannerTextsConstant()
{
    using fext::BannerId;
    {
        PageFixture f(false);
        QVERIFY(BannersAre(*f.page, {BannerId::OPENING}));
        QCOMPARE(BannerText(*f.page, BannerId::OPENING), QStringLiteral("Opening the FEXT record…"));
        Shot(*f.page, QStringLiteral("banner-opening-no-record-yet"));
    }
    PageFixture f(false);
    FakeRecord& record{*f.record};
    AddMessageRun(record, 900, 1000);
    record.Show({{900, 1000}});
    f.page->attachRecord(f.record);
    QVERIFY(f.settle());
    // Reading older blocks: heights 0 to 899 are still to be read, from 899 down.
    QVERIFY(BannersAre(*f.page, {BannerId::BACKFILLING}));
    QCOMPARE(BannerText(*f.page, BannerId::BACKFILLING),
             QStringLiteral("Reading older blocks for messages: block 899 of 1,000 (900 blocks left). Older messages appear at the top."));
    Shot(*f.page, QStringLiteral("banner-reading-older-blocks"));
    record.Show({{899, 1000}}, -1, 1000);
    record.Show({{1, 1000}});
    record.Notify(Change(RecordChange::ROWS_ADDED | RecordChange::STATUS, {1, 899}));
    QVERIFY(WaitFor([&] { return BannerText(*f.page, BannerId::BACKFILLING) ==
                                 QStringLiteral("Reading older blocks for messages: block 0 of 1,000 (1 block left). Older messages appear at the top."); }));
    record.Show({{0, 1000}});
    record.Notify(Change(RecordChange::ROWS_ADDED | RecordChange::STATUS, {0, 0}));
    QVERIFY(BannersAre(*f.page, {}));

    // Failed, by reason.
    const std::vector<std::pair<opreturn::FailReason, QString>> failures{
        {opreturn::FailReason::OPEN_FAILED, "The FEXT record could not be opened. Your wallet is not affected."},
        {opreturn::FailReason::NEWER_FORMAT, "The FEXT record was made by a newer version of this program."},
        {opreturn::FailReason::OTHER_CHAIN, "The FEXT record belongs to another network."},
        {opreturn::FailReason::WRITE_FAILED, "The FEXT record stopped after an error. Messages already stored can still be read."},
        {opreturn::FailReason::READ_FAILED, "The FEXT record stopped after an error. Messages already stored can still be read."},
        {opreturn::FailReason::INTERNAL, "The FEXT record stopped after an error. Messages already stored can still be read."},
    };
    for (const auto& failure : failures) {
        record.SetState(opreturn::State::FAILED, failure.first);
        record.Notify(Change(RecordChange::STATUS));
        QVERIFY(WaitFor([&] { return ShownBanners(*f.page) == std::vector<BannerId>{BannerId::RECORD_FAILED} && BannerText(*f.page, BannerId::RECORD_FAILED) == failure.second; }));
    }
    Shot(*f.page, QStringLiteral("banner-failed"));
    // Low disk space.
    record.SetState(opreturn::State::PAUSED_LOW_DISK);
    record.EditStatus([](opreturn::RecordStatus& status) { status.disk_needed_bytes = uint64_t{3} << 29; });
    record.Notify(Change(RecordChange::STATUS));
    QVERIFY(BannersAre(*f.page, {BannerId::LOW_DISK}));
    QCOMPARE(BannerText(*f.page, BannerId::LOW_DISK), QStringLiteral("Low disk space: FEXT has stopped recording new messages. It continues when 1.5 GiB are free."));
    Shot(*f.page, QStringLiteral("banner-low-disk"));
    // The node catching up, told only once the index knows the node (before init has loaded it, its facts say
    // nothing).
    record.SetState(opreturn::State::RUNNING);
    record.EditStatus([](opreturn::RecordStatus& status) {
        status.node_known = false;
        status.initial_download = true;
        status.node_tip = 100;
        status.header_tip = 1100;
    });
    record.Notify(Change(RecordChange::STATUS));
    QVERIFY(BannersAre(*f.page, {}));
    record.EditStatus([](opreturn::RecordStatus& status) {
        status.node_known = true;
        status.initial_download = true;
        status.node_tip = 100;
        status.header_tip = 1100;
    });
    record.Notify(Change(RecordChange::STATUS));
    QVERIFY(BannersAre(*f.page, {BannerId::CATCHING_UP}));
    QCOMPARE(BannerText(*f.page, BannerId::CATCHING_UP), QStringLiteral("The node is still catching up (1,000 blocks behind). Messages appear as blocks arrive."));
    Shot(*f.page, QStringLiteral("banner-catching-up"));
    record.EditStatus([](opreturn::RecordStatus& status) { status.node_tip = 1099; });
    record.Notify(Change(RecordChange::STATUS));
    QVERIFY(WaitFor([&] { return BannerText(*f.page, BannerId::CATCHING_UP) == QStringLiteral("The node is still catching up (1 block behind). Messages appear as blocks arrive."); }));
    record.EditStatus([](opreturn::RecordStatus& status) { status.initial_download = false; });
    // Pruned, trimmed: a pruned node that misses blocks 0 to 499, and the history below 600 removed for the limit.
    record.SetGapReason({0, 499}, GapReason::PRUNED);
    record.SetBlock(500, BlockId(500), 1700000500);
    AddMessageRun(record, 500, 899);
    record.Show({{500, 1000}});
    record.EditStatus([](opreturn::RecordStatus& status) {
        status.pruned = true;
        status.cap_bytes = uint64_t{2} << 30;
    });
    record.Notify(Change(RecordChange::STATUS));
    QVERIFY(BannersAre(*f.page, {BannerId::PRUNED_HISTORY}));
    QCOMPARE(BannerText(*f.page, BannerId::PRUNED_HISTORY),
             QStringLiteral("Only recent history is available on this computer: messages from block 500 (%1) onward.").arg(fext::DateText(1700000500)));
    Shot(*f.page, QStringLiteral("banner-pruned-history"));
    record.RaiseRemovals();
    record.EraseRows({500, 599});
    record.SetBlock(600, BlockId(600), 1700000600);
    record.Show({{600, 1000}}, 600);
    record.Notify(Change(RecordChange::ROWS_REMOVED | RecordChange::STATUS, {0, -1}, {500, 599}));
    QVERIFY(WaitFor([&] { return BannerText(*f.page, BannerId::TRIMMED) == QStringLiteral("Messages older than block 600 were removed to keep the FEXT record under 2.0 GiB."); }));
    QCOMPARE(BannerText(*f.page, BannerId::PRUNED_HISTORY),
             QStringLiteral("Only recent history is available on this computer: messages from block 600 (%1) onward.").arg(fext::DateText(1700000600)));
    Shot(*f.page, QStringLiteral("banner-pruned-and-trimmed"));
    record.EditStatus([](opreturn::RecordStatus& status) {
        status.pruned = false;
        status.cap_bytes = 0;
    });
    record.Notify(Change(RecordChange::STATUS));
    QVERIFY(BannersAre(*f.page, {}));
    // Unconfirmed messages left out: the transactions the full list left out since it started, many and one.
    record.SetMempool(true);
    record.SetDropped(1234);
    record.PublishMempool();
    QVERIFY(BannersAre(*f.page, {BannerId::UNCONFIRMED_DROPPED}));
    QCOMPARE(BannerText(*f.page, BannerId::UNCONFIRMED_DROPPED),
             QStringLiteral("Some unconfirmed messages are not shown: the list was full, and 1,234 transactions have been left out since the list "
                            "started. They appear once a block holds them."));
    QCOMPARE(f.page->findChild<FextBannerArea*>()->banner(BannerId::UNCONFIRMED_DROPPED)->accessibleName(), QStringLiteral("Unconfirmed messages left out"));
    Shot(*f.page, QStringLiteral("banner-unconfirmed-dropped"));
    record.SetDropped(1);
    record.PublishMempool();
    QVERIFY(WaitFor([&] { return BannerText(*f.page, BannerId::UNCONFIRMED_DROPPED) ==
                                 QStringLiteral("Some unconfirmed messages are not shown: the list was full, and 1 transaction has been left out since the "
                                                "list started. It appears once a block holds it."); }));
    record.SetMempool(false);
    QVERIFY(BannersAre(*f.page, {}));
    // The index off: with the unconfirmed list off too nothing is shown; with it on, only unconfirmed messages.
    record.RaiseRemovals();
    record.Show({});
    record.SetState(opreturn::State::OFF);
    record.Notify(Change(RecordChange::STATUS));
    QVERIFY(BannersAre(*f.page, {BannerId::RECORD_OFF}));
    QCOMPARE(BannerText(*f.page, BannerId::RECORD_OFF), QStringLiteral("The FEXT record is off. Turn it on to see messages from the blocks."));
    Shot(*f.page, QStringLiteral("banner-record-off"));
    record.SetMempool(true);
    QVERIFY(WaitFor([&] { return BannerText(*f.page, BannerId::RECORD_OFF) == QStringLiteral("The FEXT record is off. Only unconfirmed messages are shown."); }));
    Shot(*f.page, QStringLiteral("banner-record-off-unconfirmed-shown"));
    // Unconfirmed messages left out while the record is off, or has failed: no block's messages appear then, and the
    // banner does not say that they will.
    const QString dropped_many{"Some unconfirmed messages are not shown: the list was full, and 1,234 transactions have been left out since the list "
                               "started."};
    const QString dropped_one{"Some unconfirmed messages are not shown: the list was full, and 1 transaction has been left out since the list started."};
    record.SetDropped(1234);
    record.PublishMempool();
    QVERIFY(BannersAre(*f.page, {BannerId::UNCONFIRMED_DROPPED, BannerId::RECORD_OFF}));
    QCOMPARE(BannerText(*f.page, BannerId::UNCONFIRMED_DROPPED), dropped_many);
    Shot(*f.page, QStringLiteral("banner-unconfirmed-dropped-record-off"));
    record.SetDropped(1);
    record.PublishMempool();
    QVERIFY(WaitFor([&] { return BannerText(*f.page, BannerId::UNCONFIRMED_DROPPED) == dropped_one; }));
    record.SetState(opreturn::State::FAILED, opreturn::FailReason::INTERNAL);
    record.Notify(Change(RecordChange::STATUS));
    QVERIFY(WaitFor([&] {
        const std::vector<BannerId> shown{ShownBanners(*f.page)};
        return std::set<BannerId>{BannerId::UNCONFIRMED_DROPPED, BannerId::RECORD_FAILED} == std::set<BannerId>(shown.begin(), shown.end());
    }));
    QCOMPARE(BannerText(*f.page, BannerId::UNCONFIRMED_DROPPED), dropped_one);
    record.SetState(opreturn::State::OFF);
    record.Notify(Change(RecordChange::STATUS));
    QVERIFY(WaitFor([&] {
        const std::vector<BannerId> shown{ShownBanners(*f.page)};
        return std::set<BannerId>{BannerId::UNCONFIRMED_DROPPED, BannerId::RECORD_OFF} == std::set<BannerId>(shown.begin(), shown.end());
    }));
    record.SetMempool(false);
    QVERIFY(WaitFor([&] { return BannerText(*f.page, BannerId::RECORD_OFF) == QStringLiteral("The FEXT record is off. Turn it on to see messages from the blocks."); }));
    // Opening, while the index opens.
    record.SetState(opreturn::State::OPENING);
    record.Notify(Change(RecordChange::STATUS));
    QVERIFY(BannersAre(*f.page, {BannerId::OPENING}));
    // -blocksonly and the rebuild option, from the options the program was started with; the rebuild option's
    // banner only while the option is true.
    fext::StartOptions options;
    options.blocks_only = true;
    options.reindex = true;
    record.SetState(opreturn::State::RUNNING);
    record.Show({{600, 1000}}, 600);
    record.EditStatus([](opreturn::RecordStatus& status) { status.explicit_options = opreturn::EXPLICIT_REINDEX; });
    f.page->setStartOptions(options);
    record.Notify(Change(RecordChange::STATUS));
    QVERIFY(WaitFor([&] {
        const std::vector<BannerId> shown{ShownBanners(*f.page)};
        return std::set<BannerId>{BannerId::BLOCKS_ONLY, BannerId::REINDEX_SET} == std::set<BannerId>(shown.begin(), shown.end());
    }));
    QCOMPARE(BannerText(*f.page, BannerId::BLOCKS_ONLY),
             QStringLiteral("This node does not receive unconfirmed transactions (-blocksonly). Messages appear when they are mined."));
    QCOMPARE(BannerText(*f.page, BannerId::REINDEX_SET),
             QStringLiteral("-opreturnreindex is set (in ferrite.conf or on the command line): the FEXT record is rebuilt at every start while it stays set."));
    Shot(*f.page, QStringLiteral("banner-options"));
    options.reindex = false;
    f.page->setStartOptions(options);
    QVERIFY(BannersAre(*f.page, {BannerId::BLOCKS_ONLY}));
}

//! Of the banners only the failed record's shows an icon, the warning icon before its text (a label of its own).
void FextPageTests::onlyFailedBannerHasIcon()
{
    using fext::BannerId;
    PageFixture f(false);
    const FextBannerArea& area{*f.page->findChild<FextBannerArea*>()};
    for (int i = 0; i < int(fext::BANNER_COUNT); ++i) {
        const BannerId id{BannerId(i)};
        // The text's label, and the icon's when there is one.
        const int labels{area.banner(id)->findChildren<QLabel*>(QString(), Qt::FindDirectChildrenOnly).size()};
        QCOMPARE(labels, id == BannerId::RECORD_FAILED ? 2 : 1);
    }
}

//! The banners follow the index in every state, several at once: the newest on top, those that came together in the
//! order of urgency, at most three, the others waiting below until one goes. Closing one keeps it away for the
//! session. Notifications that only change a banner's numbers hide and show nothing. The pruned-history banner's Why?
//! is offered for blocks deleted before the index read them, and explains them; Turn on…, Details and History on this
//! computer… open the history dialog.
void FextPageTests::bannersFollowTheIndex()
{
    using fext::BannerId;
    PageFixture f(false);
    FakeRecord& record{*f.record};
    AddMessageRun(record, 0, 99);
    record.Show({{0, 99}});
    fext::StartOptions options;
    options.blocks_only = true;
    options.reindex = true;
    options.prune_target_bytes = 550 * (uint64_t{1} << 20);
    f.page->setStartOptions(options);
    // Before the index: it opens (from the start), and -blocksonly came later, on top.
    QVERIFY(BannersAre(*f.page, {BannerId::BLOCKS_ONLY, BannerId::OPENING}));
    record.EditStatus([](opreturn::RecordStatus& status) {
        status.node_known = true;
        status.explicit_options = opreturn::EXPLICIT_REINDEX;
    });
    f.page->attachRecord(f.record);
    QVERIFY(f.settle());
    // The rebuild option's banner came now, on top.
    QVERIFY(BannersAre(*f.page, {BannerId::REINDEX_SET, BannerId::BLOCKS_ONLY}));
    record.SetState(opreturn::State::FAILED, opreturn::FailReason::READ_FAILED);
    record.Notify(Change(RecordChange::STATUS));
    QVERIFY(BannersAre(*f.page, {BannerId::RECORD_FAILED, BannerId::REINDEX_SET, BannerId::BLOCKS_ONLY}));
    // A fourth: the oldest waits.
    record.EditStatus([](opreturn::RecordStatus& status) {
        status.initial_download = true;
        status.node_tip = 10;
        status.header_tip = 30;
    });
    QVERIFY(BannersAre(*f.page, {BannerId::CATCHING_UP, BannerId::RECORD_FAILED, BannerId::REINDEX_SET}));
    Shot(*f.page, QStringLiteral("banners-three-at-once"));
    // Closed: the one waiting comes back, and the closed one stays away.
    FextBannerArea& area{*f.page->findChild<FextBannerArea*>()};
    QPushButton* const close{area.banner(BannerId::REINDEX_SET)->findChild<QPushButton*>()};
    QCOMPARE(close->text(), QStringLiteral("Close"));
    close->click();
    QVERIFY(BannersAre(*f.page, {BannerId::CATCHING_UP, BannerId::RECORD_FAILED, BannerId::BLOCKS_ONLY}));
    // Numbers change at the rate of notifications: nothing is hidden or shown again.
    ShowHideCounter counter;
    for (int i = 0; i < int(fext::BANNER_COUNT); ++i) area.banner(BannerId(i))->installEventFilter(&counter);
    for (int32_t tip = 11; tip < 30; ++tip) {
        record.EditStatus([tip](opreturn::RecordStatus& status) { status.node_tip = tip; });
        record.Notify(Change(RecordChange::STATUS));
    }
    QVERIFY(WaitFor([&] { return BannerText(*f.page, BannerId::CATCHING_UP) == QStringLiteral("The node is still catching up (1 block behind). Messages appear as blocks arrive."); }));
    QCOMPARE(counter.count, 0);
    QVERIFY(ShownBanners(*f.page) == (std::vector<BannerId>{BannerId::CATCHING_UP, BannerId::RECORD_FAILED, BannerId::BLOCKS_ONLY}));
    // Running and caught up: those go; the closed one stays away.
    record.SetState(opreturn::State::RUNNING);
    record.EditStatus([](opreturn::RecordStatus& status) { status.initial_download = false; });
    record.Notify(Change(RecordChange::STATUS));
    QVERIFY(BannersAre(*f.page, {BannerId::BLOCKS_ONLY}));
    for (int i = 0; i < int(fext::BANNER_COUNT); ++i) area.banner(BannerId(i))->removeEventFilter(&counter);

    // A history trimmed for the limit on a pruned node: both banners, and no Why? (nothing was deleted unread).
    record.RaiseRemovals();
    record.EraseRows({0, 49});
    record.Show({{50, 99}}, 50);
    record.EditStatus([](opreturn::RecordStatus& status) {
        status.pruned = true;
        status.cap_bytes = uint64_t{1} << 30;
    });
    record.Notify(Change(RecordChange::ROWS_REMOVED | RecordChange::STATUS, {0, -1}, {0, 49}));
    QVERIFY(BannersAre(*f.page, {BannerId::PRUNED_HISTORY, BannerId::TRIMMED, BannerId::BLOCKS_ONLY}));
    QPushButton* const why{area.banner(BannerId::PRUNED_HISTORY)->findChild<QPushButton*>(QString(), Qt::FindDirectChildrenOnly)};
    QCOMPARE(why->text(), QStringLiteral("Why?"));
    QVERIFY(why->isHidden());
    // The limit gone: the floor stays, but TRIMMED names no limit. Blocks deleted unread below the floor: Why?
    record.SetGapReason({50, 59}, GapReason::PRUNED);
    record.Show({{60, 99}}, 50);
    record.EditStatus([](opreturn::RecordStatus& status) { status.cap_bytes = 0; });
    record.Notify(Change(RecordChange::STATUS));
    QVERIFY(BannersAre(*f.page, {BannerId::PRUNED_HISTORY, BannerId::BLOCKS_ONLY}));
    QVERIFY(!why->isHidden());
    {
        MessageBoxAnswerer answer{QString{}};
        why->click();
        QVERIFY(WaitFor([&] { return !answer.texts.isEmpty(); }));
        QCOMPARE(answer.texts.first(), QStringLiteral("This node keeps only the newest blocks (pruning, 0.6 GB). FEXT can only read messages from blocks that "
                                                      "are on this computer. Blocks 50 to 59 had been deleted before FEXT read them. To get those messages, "
                                                      "the node must download the whole chain again (-reindex, about %1 GB of download), or you can read "
                                                      "them on a node that does not prune.").arg(Params().AssumedBlockchainSize()));
        QCOMPARE(answer.formats.first(), Qt::PlainText);
    }
    // Deleted blocks below the floor with unreadable ones between them: Why? names the lowest deleted range, not
    // their hull, whose middle was not deleted. With manual pruning, which has no target, it names none.
    record.SetGapReason({55, 56}, GapReason::UNREADABLE);
    record.Show({{60, 99}}, 50);
    record.Notify(Change(RecordChange::STATUS));
    options.prune_target_bytes = std::numeric_limits<uint64_t>::max();
    f.page->setStartOptions(options);
    QVERIFY(f.settle());
    {
        MessageBoxAnswerer answer{QString{}};
        why->click();
        QVERIFY(WaitFor([&] { return !answer.texts.isEmpty(); }));
        QCOMPARE(answer.texts.first(), QStringLiteral("This node keeps only the newest blocks (pruning). FEXT can only read messages from blocks that are on "
                                                      "this computer. Blocks 50 to 54 had been deleted before FEXT read them. To get those messages, the node "
                                                      "must download the whole chain again (-reindex, about %1 GB of download), or you can read them on a node "
                                                      "that does not prune.").arg(Params().AssumedBlockchainSize()));
    }
    // Not a pruned node: no pruned-history banner.
    record.EditStatus([](opreturn::RecordStatus& status) { status.pruned = false; });
    record.Notify(Change(RecordChange::STATUS));
    QVERIFY(BannersAre(*f.page, {BannerId::BLOCKS_ONLY}));

    // The buttons that open the history dialog: Turn on… (index off), Details (failed), History on this computer…
    // (low disk space).
    const auto opens_history = [&](BannerId id, opreturn::State state, const QString& button) {
        record.SetState(state, state == opreturn::State::FAILED ? opreturn::FailReason::INTERNAL : opreturn::FailReason::NONE);
        record.Notify(Change(RecordChange::STATUS));
        if (!WaitFor([&] { return !ShownBanners(*f.page).empty() && ShownBanners(*f.page).front() == id; })) return false;
        for (QPushButton* candidate : area.banner(id)->findChildren<QPushButton*>()) {
            if (candidate->text() == button) candidate->click();
        }
        FextHistoryDialog* const dialog{f.page->findChild<FextHistoryDialog*>()};
        const bool shown{dialog && WaitFor([&] { return dialog->isVisible(); })};
        if (dialog) delete dialog;
        return shown;
    };
    QVERIFY(opens_history(BannerId::RECORD_OFF, opreturn::State::OFF, QStringLiteral("Turn on…")));
    QVERIFY(opens_history(BannerId::RECORD_FAILED, opreturn::State::FAILED, QStringLiteral("Details")));
    QVERIFY(opens_history(BannerId::LOW_DISK, opreturn::State::PAUSED_LOW_DISK, QStringLiteral("History on this computer…")));

    // The pruned-history banner needs blocks deleted below the oldest visible height: an unreadable range there
    // does not bring it, nor do deleted blocks above it.
    PageFixture g(false);
    FakeRecord& pruned{*g.record};
    AddMessageRun(pruned, 10, 99);
    pruned.SetGapReason({0, 9}, GapReason::UNREADABLE);
    pruned.Show({{10, 99}});
    pruned.EditStatus([](opreturn::RecordStatus& status) {
        status.node_known = true;
        status.pruned = true;
    });
    g.page->attachRecord(g.record);
    QVERIFY(g.settle());
    QVERIFY(ShownBanners(*g.page).empty());
    pruned.SetGapReason({50, 59}, GapReason::PRUNED);
    pruned.Show({{10, 49}, {60, 99}});
    pruned.Notify(Change(RecordChange::STATUS));
    QVERIFY(g.settle());
    QVERIFY(ShownBanners(*g.page).empty());
    // Deleted below it: the banner, with Why?.
    pruned.SetGapReason({0, 9}, GapReason::PRUNED);
    pruned.Show({{10, 49}, {60, 99}});
    pruned.Notify(Change(RecordChange::STATUS));
    QVERIFY(BannersAre(*g.page, {BannerId::PRUNED_HISTORY}));
}

//! Of the banners at most three show. One without Close (the index failed, off or short of disk space, opening, reading
//! older blocks, the node catching up) keeps its place however many come after it, and the newest of the others take
//! the places left. A banner that was closed stays closed when what it says ends and comes again. The list at its
//! newest end stays there when a banner comes above it. Banners that the unconfirmed list asks for show the index's
//! status of that moment.
void FextPageTests::bannerPlaces()
{
    using fext::BannerId;
    PageFixture f(false);
    FakeRecord& record{*f.record};
    AddMessageRun(record, 0, 99);
    record.Show({{0, 99}});
    record.EditStatus([](opreturn::RecordStatus& status) { status.node_known = true; });
    record.SetMempool(true);
    f.page->attachRecord(f.record);
    QVERIFY(f.settle());
    FextBannerArea& area{*f.page->findChild<FextBannerArea*>()};
    const auto close = [&](BannerId id) {
        for (QPushButton* const button : area.banner(id)->findChildren<QPushButton*>()) {
            if (button->text() == QStringLiteral("Close")) button->click();
        }
    };
    QVERIFY(BannersAre(*f.page, {}));
    FextTableView& view{*f.page->shownView()};
    QVERIFY(AtBottom(view));
    const int height{view.viewport()->height()};
    fext::StartOptions options;
    options.blocks_only = true;
    f.page->setStartOptions(options);
    QVERIFY(BannersAre(*f.page, {BannerId::BLOCKS_ONLY}));
    QVERIFY(WaitFor([&] { return view.viewport()->height() < height; }));
    QVERIFY(f.settle());
    QVERIFY(AtBottom(view));
    // Closed: it stays away when what it says ends and comes again.
    close(BannerId::BLOCKS_ONLY);
    QVERIFY(BannersAre(*f.page, {}));
    f.page->setStartOptions(fext::StartOptions{});
    f.page->setStartOptions(options);
    QVERIFY(f.settle());
    QVERIFY(ShownBanners(*f.page).empty());
    // Asked for by the unconfirmed list, without a notification of the index: the status of that moment.
    record.EditStatus([](opreturn::RecordStatus& status) {
        status.initial_download = true;
        status.node_tip = 10;
        status.header_tip = 30;
    });
    record.PublishMempool();
    QVERIFY(BannersAre(*f.page, {BannerId::CATCHING_UP}));
    record.EditStatus([](opreturn::RecordStatus& status) { status.initial_download = false; });
    record.Notify(Change(RecordChange::STATUS));
    QVERIFY(BannersAre(*f.page, {}));
    // The failed index, then three banners with Close: it keeps its place.
    record.SetState(opreturn::State::FAILED, opreturn::FailReason::INTERNAL);
    record.Notify(Change(RecordChange::STATUS));
    QVERIFY(BannersAre(*f.page, {BannerId::RECORD_FAILED}));
    record.SetDropped(3);
    record.PublishMempool();
    QVERIFY(BannersAre(*f.page, {BannerId::UNCONFIRMED_DROPPED, BannerId::RECORD_FAILED}));
    record.RaiseRemovals();
    record.EraseRows({0, 49});
    record.Show({{50, 99}}, 50);
    record.EditStatus([](opreturn::RecordStatus& status) {
        status.pruned = true;
        status.cap_bytes = uint64_t{1} << 30;
    });
    record.Notify(Change(RecordChange::ROWS_REMOVED | RecordChange::STATUS, {0, -1}, {0, 49}));
    QVERIFY(BannersAre(*f.page, {BannerId::PRUNED_HISTORY, BannerId::TRIMMED, BannerId::RECORD_FAILED}));
    Shot(*f.page, QStringLiteral("banners-failed-keeps-its-place"));
    // One closed makes room for the one that waited.
    close(BannerId::TRIMMED);
    QVERIFY(BannersAre(*f.page, {BannerId::PRUNED_HISTORY, BannerId::UNCONFIRMED_DROPPED, BannerId::RECORD_FAILED}));
}

//! The introduction is shown on the first page until "Got it" closes it for good; on a pruned node with a size limit
//! it says how large the record can grow there. A stored value that is not a boolean shows it again and is replaced.
void FextPageTests::introCardOnce()
{
    QSettings().remove(QStringLiteral("fext/introShown"));
    {
        PageFixture f(false);
        // The fixture shows no introduction: this test asks for the page as a first start makes it.
        QSettings().remove(QStringLiteral("fext/introShown"));
    }
    std::unique_ptr<FextPage> page{std::make_unique<FextPage>()};
    page->resize(1000, 680);
    page->show();
    QFrame& card{*Child<QFrame>(*page, "introCard")};
    QLabel& text{*Child<QLabel>(*page, "introText")};
    QVERIFY(card.isVisibleTo(page.get()));
    QVERIFY(text.text().startsWith(QStringLiteral("FEXT shows the messages that anyone has written into the chain.")));
    QVERIFY(text.text().contains(QStringLiteral("FEXT never pays anything because of what a message says; Ferrite Core never asks you to pay through a message.")));
    QVERIFY(text.text().contains(QStringLiteral("about 700 bytes per message.\n")));
    QCOMPARE(text.textFormat(), Qt::PlainText);
    // Laid out at the page's size: the whole text shows, without a scroll bar and without space under it.
    QScrollArea& area{*Child<QScrollArea>(*page, "introScroll")};
    QVERIFY(WaitFor([&] { return area.viewport()->width() > 900 && card.height() == card.sizeHint().height(); }));
    QVERIFY(!area.verticalScrollBar()->isVisible());
    QVERIFY(area.viewport()->height() < 2 * QFontMetrics(text.font()).lineSpacing() * 9);
    QVERIFY(area.viewport()->height() >= QFontMetrics(text.font()).lineSpacing() * 9);
    Shot(*page, QStringLiteral("intro-card"));
    // On a pruned node with its limit.
    const auto record = std::make_shared<FakeRecord>();
    record->EditStatus([](opreturn::RecordStatus& status) {
        status.pruned = true;
        status.cap_bytes = uint64_t{1} << 30;
    });
    page->attachRecord(record);
    QVERIFY(text.text().contains(QStringLiteral("about 700 bytes per message; on this pruned node at most 1.0 GiB.")));
    {
        // With a large system font, as the page is made.
        const QFont normal{QApplication::font()};
        QFont large{normal};
        large.setPointSizeF(normal.pointSizeF() * 1.6);
        QApplication::setFont(large);
        FextPage big;
        big.resize(1000, 680);
        big.show();
        big.attachRecord(record);
        const QFrame& big_card{*Child<QFrame>(big, "introCard")};
        QVERIFY(WaitFor([&] { return big_card.width() > 900 && big_card.height() == big_card.sizeHint().height(); }));
        // The list keeps at least half the page; the text scrolls.
        QVERIFY(Child<QScrollArea>(big, "introScroll")->verticalScrollBar()->isVisible());
        Shot(big, QStringLiteral("intro-card-large-font"));
        QApplication::setFont(normal);
    }
    Child<QPushButton>(*page, "introDoneButton")->click();
    QVERIFY(card.isHidden());
    QCOMPARE(QSettings().value(QStringLiteral("fext/introShown")), QVariant{true});
    page.reset();
    page = std::make_unique<FextPage>();
    QVERIFY(Child<QFrame>(*page, "introCard")->isHidden());
    QSettings().setValue(QStringLiteral("fext/introShown"), QStringLiteral("maybe"));
    page = std::make_unique<FextPage>();
    QVERIFY(!Child<QFrame>(*page, "introCard")->isHidden());
    QCOMPARE(QSettings().value(QStringLiteral("fext/introShown")), QVariant{false});
}

//! When a guard of the tab catches an exception (its code met an unexpected error), the page says so in one banner
//! of fixed text, with nothing of the error in it, within the second; Close hides it for the session, also when
//! another is caught. A page made afterwards shows nothing for what was caught before it.
void FextPageTests::guardCaughtShowsBanner()
{
    using fext::BannerId;
    PageFixture f(false);
    AddMessageRun(*f.record, 0, 9);
    f.record->Show({{0, 9}});
    f.page->attachRecord(f.record);
    QVERIFY(f.settle());
    QVERIFY(BannersAre(*f.page, {}));
    fext::GuardTestHookRef() = &ThrowOnce;
    g_throw_at = int(fext::GuardPlace::LIST_MODEL);
    QVERIFY(!f.model().index(0, FextMessageModel::MESSAGE_COLUMN).data().isValid());
    QCOMPARE(g_throw_at.load(), -1);
    QVERIFY(BannersAre(*f.page, {BannerId::GUARD_CAUGHT}));
    QCOMPARE(BannerText(*f.page, BannerId::GUARD_CAUGHT),
             QStringLiteral("Something in the FEXT tab went wrong and was stopped; the tab goes on working. The debug log has a line about it. "
                            "Your wallet is not affected."));
    Shot(*f.page, QStringLiteral("banner-guard-caught"));
    f.page->findChild<FextBannerArea*>()->banner(BannerId::GUARD_CAUGHT)->findChild<QPushButton*>()->click();
    QVERIFY(BannersAre(*f.page, {}));
    g_throw_at = int(fext::GuardPlace::LIST_PAINT);
    f.page->shownView()->viewport()->repaint();
    QCOMPARE(g_throw_at.load(), -1);
    QTest::qWait(1500);
    QVERIFY(ShownBanners(*f.page).empty());
    fext::GuardTestHookRef() = nullptr;
    PageFixture g(false);
    QTest::qWait(1500);
    QVERIFY(ShownBanners(*g.page) == std::vector<BannerId>{BannerId::OPENING});
}

//! Each setting of the tab applies at once from the settings dialog, is stored, and is read back by a page made
//! afterwards: the view, the number on the FEXT button, unconfirmed messages (the index's switch, offered only while
//! the index acts on it) and following new messages at the bottom. A stored value of the wrong type is replaced by
//! its default. Nothing outside the group "fext/" of the GUI settings is written.
void FextPageTests::settingsLive()
{
    QSettings().setValue(QStringLiteral("nDisplayUnit"), 2);
    const std::map<QString, QVariant> plain{PlainSettings()};
    {
        PageFixture f(false);
        AddMessageRun(*f.record, 0, 99);
        f.record->Show({{0, 99}});
        f.record->SetMempool(true);
        f.page->attachRecord(f.record);
        QVERIFY(f.settle());
        f.page->openSettings();
        FextSettingsDialog* const dialog{f.page->findChild<FextSettingsDialog*>()};
        QVERIFY(dialog && WaitFor([&] { return dialog->isVisible(); }));
        QRadioButton& cards{*Child<QRadioButton>(*dialog, "viewCards")};
        QCheckBox& unread{*Child<QCheckBox>(*dialog, "showUnread")};
        QCheckBox& unconfirmed{*Child<QCheckBox>(*dialog, "mempoolSwitch")};
        QCheckBox& follow{*Child<QCheckBox>(*dialog, "followNewest")};
        QVERIFY(Child<QRadioButton>(*dialog, "viewTable")->isChecked() && unread.isChecked() && follow.isChecked());
        QVERIFY(unconfirmed.isChecked() && !unconfirmed.isEnabled());
        Shot(*dialog, QStringLiteral("settings-dialog"));
        // The view, at once.
        cards.click();
        QCOMPARE(f.page->view(), fext::ListView::CARDS);
        QCOMPARE(QSettings().value(QStringLiteral("fext/view")), QVariant{QStringLiteral("cards")});
        // The button's number: off at once, also while the page is hidden and counts; a hidden page then counts
        // nothing.
        UnreadWatch watch{*f.page};
        f.page->hide();
        BlockArrives(*f.record, 100, {101}, {{0, 100}});
        QVERIFY(WaitFor([&] { return watch.last_count == 1; }));
        unread.click();
        QVERIFY(!f.page->settings().show_unread);
        QCOMPARE(QSettings().value(QStringLiteral("fext/showUnread")), QVariant{false});
        QVERIFY(!f.model().unread().counting());
        QCOMPARE(watch.last_count, 0);
        BlockArrives(*f.record, 101, {102}, {{0, 101}});
        QVERIFY(f.settle());
        QCOMPARE(watch.last_count, 0);
        QVERIFY(!f.model().unread().counting());
        f.page->show();
        // Unconfirmed messages: offered once the index acts on the switch, asked, stored. The option set at start
        // is named under the switch.
        QVERIFY(Child<QLabel>(*dialog, "mempoolNote")->isHidden());
        fext::StartOptions options;
        options.mempool_setting = QStringLiteral("-opreturnmempool=1");
        f.page->setStartOptions(options);
        f.record->EditStatus([](opreturn::RecordStatus& status) { status.explicit_options = opreturn::EXPLICIT_MEMPOOL; });
        NodeKnown(*f.record);
        QVERIFY(WaitFor([&] { return unconfirmed.isEnabled(); }));
        QVERIFY(!Child<QLabel>(*dialog, "mempoolNote")->isHidden());
        QCOMPARE(Child<QLabel>(*dialog, "mempoolNote")->text(),
                 QStringLiteral("Set by -opreturnmempool=1 (in ferrite.conf or on the command line). Your choice here lasts until the program restarts."));
        unconfirmed.click();
        QVERIFY(LastRequest(*f.record).kind == FakeRecord::Request::Kind::MEMPOOL_ENABLED && !LastRequest(*f.record).enabled);
        QCOMPARE(QSettings().value(QStringLiteral("fext/mempool")), QVariant{false});
        // Following new messages: off, a list at its bottom stays where it is when one comes.
        follow.click();
        QCOMPARE(QSettings().value(QStringLiteral("fext/followNewest")), QVariant{false});
        FextTableView& view{*f.page->shownView()};
        view.verticalScrollBar()->setValue(view.verticalScrollBar()->maximum());
        QVERIFY(f.settle());
        const int top{view.rowAt(0)};
        BlockArrives(*f.record, 102, {103}, {{0, 102}});
        QVERIFY(f.settle());
        QCOMPARE(view.rowAt(0), top);
        QVERIFY(view.verticalScrollBar()->value() < view.verticalScrollBar()->maximum());
        Shot(*dialog, QStringLiteral("settings-dialog-changed"));
    }
    // Read back by a new page, which applies them: the list at its bottom stays where it is when a message comes.
    {
        PageFixture f(false);
        QCOMPARE(f.page->view(), fext::ListView::CARDS);
        QVERIFY(!f.page->settings().show_unread);
        QVERIFY(!f.page->settings().follow_newest);
        QVERIFY(fext::ReadStoredChoices(QSettings()).mempool == Optional<bool>{false});
        AddMessageRun(*f.record, 0, 99);
        f.record->Show({{0, 99}});
        f.page->attachRecord(f.record);
        QVERIFY(f.settle());
        FextTableView& view{*f.page->shownView()};
        view.verticalScrollBar()->setValue(view.verticalScrollBar()->maximum());
        QVERIFY(f.settle());
        const int top{view.rowAt(0)};
        BlockArrives(*f.record, 100, {101}, {{0, 100}});
        QVERIFY(f.settle());
        QCOMPARE(view.rowAt(0), top);
        QVERIFY(!AtBottom(view));
    }
    // Bad values: the defaults, written back.
    QSettings().setValue(QStringLiteral("fext/showUnread"), QStringLiteral("x"));
    QSettings().setValue(QStringLiteral("fext/followNewest"), 3);
    {
        PageFixture f(false);
        QVERIFY(f.page->settings().show_unread);
        QVERIFY(f.page->settings().follow_newest);
        QCOMPARE(QSettings().value(QStringLiteral("fext/showUnread")), QVariant{true});
        QCOMPARE(QSettings().value(QStringLiteral("fext/followNewest")), QVariant{true});
    }
    QVERIFY(PlainSettings() == plain);
    QSettings().remove(QStringLiteral("nDisplayUnit"));
}

//! A new height whose rows cannot be read may hold new messages that the count cannot check: it says that it may be
//! short ("FEXT (1+)").
void FextPageTests::unreadCutByFailedRead()
{
    PageFixture f(false);
    FakeRecord& record{*f.record};
    AddMessageRun(record, 0, 3);
    record.Show({{0, 3}});
    f.page->attachRecord(f.record);
    QVERIFY(f.settle());
    UnreadWatch watch{*f.page};
    f.page->hide();
    QVERIFY(f.model().unread().counting());
    // Block 4 brings a message that is read, block 5 one whose rows cannot be read: the list shows a failed row.
    AddMessage(record, 4, 0, "read", 5);
    AddMessage(record, 5, 0, "not read", 6);
    record.FailRow({5, 0});
    record.Show({{0, 5}});
    record.Notify(Change(RecordChange::ROWS_ADDED | RecordChange::STATUS, {4, 5}));
    QVERIFY(WaitFor([&] { return f.kinds() == QStringLiteral("MMMMMF") && watch.last_count == 1; }));
    QVERIFY(watch.last_cut);
}

//! While the page is not seen (hidden, or its window minimised) the button counts each new message once, by its
//! transaction and output: one that arrives unconfirmed is not counted again when its block arrives, nor when a
//! reorganisation returns it to the list and another block takes it; a trim and older history read later count
//! nothing, and neither does what the page showed before it was hidden. When the page is seen the count is 0. It
//! stops at 100 ("99+"), and says when it may be short. A page made hidden does not count the history it starts
//! with.
void FextPageTests::unreadCounting()
{
    PageFixture f(false);
    FakeRecord& record{*f.record};
    AddMessageRun(record, 0, 3);
    AddMessageRun(record, 6, 9);
    record.Show({{0, 3}, {6, 9}});
    record.SetMempool(true);
    record.PutUnconfirmed(Unconfirmed(400, "seen before"));
    record.PublishMempool();
    f.page->attachRecord(f.record);
    QVERIFY(f.settle());
    UnreadWatch watch{*f.page};
    f.page->hide();
    QVERIFY(f.model().unread().counting());
    // A block with two messages.
    BlockArrives(record, 10, {1010, 1011}, {{0, 3}, {6, 10}});
    QVERIFY(WaitFor([&] { return watch.last_count == 2; }));
    // An unconfirmed message, then its block: once.
    record.PutUnconfirmed(Unconfirmed(500, "hand-over"));
    record.PublishMempool();
    QVERIFY(WaitFor([&] { return watch.last_count == 3; }));
    BlockArrives(record, 11, {500}, {{0, 3}, {6, 11}});
    record.RemoveUnconfirmed(Txid(500), MempoolRemovalReason::CONFIRMED, FakeRecord::BlockHash(11));
    record.PublishMempool();
    QVERIFY(f.settle());
    QCOMPARE(watch.last_count, 3);
    // The message seen while unconfirmed before the page was hidden: its block counts nothing.
    BlockArrives(record, 12, {400}, {{0, 3}, {6, 12}});
    record.RemoveUnconfirmed(Txid(400), MempoolRemovalReason::CONFIRMED, FakeRecord::BlockHash(12));
    record.PublishMempool();
    QVERIFY(f.settle());
    QCOMPARE(watch.last_count, 3);
    // A reorganisation: block 12 and 11 leave; 500 returns to the list; a longer chain takes it again with a new one.
    record.RaiseRemovals();
    record.EraseRows({11, 12});
    record.Show({{0, 3}, {6, 10}});
    record.Notify(Change(RecordChange::ROWS_REMOVED | RecordChange::STATUS, {0, -1}, {11, 12}));
    record.PutUnconfirmed(Unconfirmed(500, "hand-over"));
    record.PublishMempool();
    QVERIFY(f.settle());
    QCOMPARE(watch.last_count, 3);
    AddMessage(record, 11, 0, "replacing block", 1100);
    AddMessage(record, 12, 0, "replacing block", 1200);
    AddMessage(record, 13, 0, "hand-over", 500);
    AddMessage(record, 13, 1, "new on the longer chain", 1300);
    record.Show({{0, 3}, {6, 13}});
    record.Notify(Change(RecordChange::ROWS_ADDED | RecordChange::STATUS, {11, 13}));
    record.RemoveUnconfirmed(Txid(500), MempoolRemovalReason::CONFIRMED, FakeRecord::BlockHash(13));
    record.PublishMempool();
    QVERIFY(f.settle());
    // Blocks 11 and 12 replace blocks already counted: not counted again; 13 brings one new message.
    QCOMPARE(watch.last_count, 4);
    // Older history read later, and a trim: nothing.
    AddMessage(record, 4, 0, "read later", 1004);
    record.Show({{0, 4}, {6, 13}});
    record.Notify(Change(RecordChange::ROWS_ADDED | RecordChange::STATUS, {4, 4}));
    record.RaiseRemovals();
    record.EraseRows({0, 2});
    record.Show({{3, 4}, {6, 13}}, 3);
    record.Notify(Change(RecordChange::ROWS_REMOVED | RecordChange::STATUS, {0, -1}, {0, 2}));
    QVERIFY(f.settle());
    QCOMPARE(watch.last_count, 4);
    QVERIFY(!watch.last_cut);
    // Notifications that change nothing signal nothing: a signal sets the button's text and accessible name again.
    const int signals_before{watch.signals};
    for (int i = 0; i < 10; ++i) record.Notify(Change(RecordChange::STATUS));
    QVERIFY(f.settle());
    QCOMPARE(watch.signals, signals_before);
    // Seen: 0.
    f.page->show();
    QVERIFY(WaitFor([&] { return watch.last_count == 0; }));
    QVERIFY(!f.model().unread().counting());

    // The window minimised counts too.
    f.page->setWindowState(Qt::WindowMinimized);
    QVERIFY(WaitFor([&] { return f.model().unread().counting(); }));
    BlockArrives(record, 14, {1400}, {{3, 4}, {6, 14}}, 3);
    QVERIFY(WaitFor([&] { return watch.last_count == 1; }));
    f.page->setWindowState(Qt::WindowNoState);
    QVERIFY(WaitFor([&] { return watch.last_count == 0; }));

    // 150 messages in one block: 99+.
    f.page->hide();
    std::vector<uint32_t> many;
    for (uint32_t i = 0; i < 150; ++i) many.push_back(2000 + i);
    BlockArrives(record, 15, many, {{3, 4}, {6, 15}}, 3);
    QVERIFY(WaitFor([&] { return watch.last_count == FextUnreadCount::MAX_COUNT; }));
    f.page->show();
    QVERIFY(WaitFor([&] { return watch.last_count == 0; }));

    // A block of 300 messages, of which the 256 newest were seen unconfirmed: the 44 older have no cells in the
    // refresh, so the count says that it may be short.
    std::vector<uint32_t> block;
    for (uint32_t i = 0; i < 300; ++i) block.push_back(3000 + i);
    for (uint32_t i = 44; i < 300; ++i) record.PutUnconfirmed(Unconfirmed(block[i], "seen"));
    record.PublishMempool();
    QVERIFY(f.settle());
    f.page->hide();
    BlockArrives(record, 16, block, {{3, 4}, {6, 16}}, 3);
    QVERIFY(WaitFor([&] { return watch.last_cut; }));
    QCOMPARE(watch.last_count, 0);
    f.page->show();

    // A page made hidden: the history it starts with is not new.
    PageFixture g(false);
    g.page->hide();
    UnreadWatch hidden{*g.page};
    AddMessageRun(*g.record, 0, 49);
    g.record->Show({{0, 49}});
    g.page->attachRecord(g.record);
    QVERIFY(g.settle());
    QCOMPARE(hidden.last_count, 0);
    BlockArrives(*g.record, 50, {5050}, {{0, 50}});
    QVERIFY(WaitFor([&] { return hidden.last_count == 1; }));

    // A reorganisation moves a message the page showed before it was hidden into a block above the tip: it is not new.
    // (The message that only the replacing block at the same height holds is not counted either; see fextunread.h.)
    PageFixture h(false);
    FakeRecord& moved{*h.record};
    AddMessageRun(moved, 0, 9);
    AddMessage(moved, 10, 0, "seen in block 10", 1010);
    moved.Show({{0, 10}});
    h.page->attachRecord(h.record);
    QVERIFY(h.settle());
    UnreadWatch reorganised{*h.page};
    h.page->hide();
    QVERIFY(h.model().unread().counting());
    moved.RaiseRemovals();
    moved.EraseRows({10, 10});
    moved.Show({{0, 9}});
    moved.Notify(Change(RecordChange::ROWS_REMOVED | RecordChange::STATUS, {0, -1}, {10, 10}));
    QVERIFY(h.settle());
    moved.SetBlock(10, BlockId(1100), 1700000010);
    AddMessage(moved, 10, 0, "only in the replacing block", 1100);
    AddMessage(moved, 11, 0, "seen in block 10", 1010);
    moved.Show({{0, 11}});
    moved.Notify(Change(RecordChange::ROWS_ADDED | RecordChange::STATUS, {10, 11}));
    QVERIFY(h.settle());
    QCOMPARE(h.kinds(), QStringLiteral("MMMMMMMMMMMM"));
    QCOMPARE(reorganised.last_count, 0);
    QVERIFY(!reorganised.last_cut);
}

//! The program makes the page as the hidden second page of a stack, and the count runs from the page's first read,
//! before the user has ever opened the tab: what that read brings (the history and the unconfirmed messages) is not
//! new, what comes afterwards is. A window read anew while the page counts (the index switched off and on) counts the
//! blocks above the count's tip only, and older blocks read first after the page is hidden count nothing. While the
//! node is still catching up nothing counts, nor do the blocks it connected meanwhile: the count starts once it has
//! caught up, above the node's tip then, also when it starts later or waits for the index's first tip. Blocks that an
//! index behind a node that is not catching up writes later count. A message of the first read that a
//! reorganisation moves into a newer block is not new.
void FextPageTests::unreadFromTheStart()
{
    {
        PageFixture f(false, PageFixture::Place::HIDDEN_IN_STACK);
        FakeRecord& record{*f.record};
        AddMessageRun(record, 0, 9);
        record.Show({{0, 9}});
        record.SetMempool(true);
        record.PutUnconfirmed(Unconfirmed(400, "there at the start"));
        record.PublishMempool();
        UnreadWatch watch{*f.page};
        f.page->attachRecord(f.record);
        QVERIFY(f.settle());
        QVERIFY(!f.page->isVisible());
        QCOMPARE(f.kinds(), QStringLiteral("MMMMMMMMMMU"));
        QVERIFY(f.model().unread().counting());
        QCOMPARE(watch.last_count, 0);
        // A new unconfirmed message, before any notification of the index; then a block with a message.
        record.PutUnconfirmed(Unconfirmed(500, "new"));
        record.PublishMempool();
        QVERIFY(WaitFor([&] { return watch.last_count == 1; }));
        BlockArrives(record, 10, {1010}, {{0, 10}});
        QVERIFY(WaitFor([&] { return watch.last_count == 2; }));
        // Off and on again with two new blocks: the window is read anew, and only those two count.
        record.RaiseRemovals();
        record.Show({});
        record.SetState(opreturn::State::OFF);
        record.Notify(Change(RecordChange::STATUS));
        QVERIFY(f.settle());
        QCOMPARE(f.kinds(), QStringLiteral("UU"));
        AddMessage(record, 11, 0, "while off", 1011);
        AddMessage(record, 12, 0, "while off", 1012);
        record.Show({{0, 12}});
        record.SetState(opreturn::State::RUNNING);
        record.Notify(Change(RecordChange::STATUS));
        QVERIFY(f.settle());
        QCOMPARE(f.kinds(), QStringLiteral("MMMMMMMMMMMMMUU"));
        QCOMPARE(watch.last_count, 4);
        // Opened: 0.
        f.stack->setCurrentWidget(f.page.get());
        QVERIFY(WaitFor([&] { return watch.last_count == 0; }));
        QVERIFY(!f.model().unread().counting());
    }
    {
        // The index has no block yet when the page first reads it, only unconfirmed messages: they are not new either,
        // nor are they when the first blocks come; a later unconfirmed message is.
        PageFixture f(false, PageFixture::Place::HIDDEN_IN_STACK);
        FakeRecord& record{*f.record};
        record.Show({});
        record.SetMempool(true);
        record.PutUnconfirmed(Unconfirmed(400, "there at the start"));
        record.PublishMempool();
        UnreadWatch watch{*f.page};
        f.page->attachRecord(f.record);
        QVERIFY(f.settle());
        QCOMPARE(f.kinds(), QStringLiteral("U"));
        QCOMPARE(watch.last_count, 0);
        AddMessageRun(record, 0, 9);
        record.Show({{0, 9}});
        record.Notify(Change(RecordChange::ROWS_ADDED | RecordChange::STATUS, {0, 9}));
        QVERIFY(f.settle());
        QCOMPARE(f.kinds(), QStringLiteral("MMMMMMMMMMU"));
        QCOMPARE(watch.last_count, 0);
        record.PutUnconfirmed(Unconfirmed(500, "new"));
        record.PublishMempool();
        QVERIFY(WaitFor([&] { return watch.last_count == 1; }));
    }
    {
        // Older blocks read first after the page is hidden.
        PageFixture f(false);
        FakeRecord& record{*f.record};
        AddMessageRun(record, 5, 9);
        record.Show({{5, 9}});
        f.page->attachRecord(f.record);
        QVERIFY(f.settle());
        UnreadWatch watch{*f.page};
        f.page->hide();
        QVERIFY(f.model().unread().counting());
        AddMessageRun(record, 0, 4);
        record.Show({{0, 9}});
        record.Notify(Change(RecordChange::ROWS_ADDED | RecordChange::STATUS, {0, 4}));
        QVERIFY(f.settle());
        QCOMPARE(f.kinds(), QStringLiteral("MMMMMMMMMM"));
        QCOMPARE(watch.last_count, 0);
        QVERIFY(!watch.last_cut);
    }
    {
        // The index behind a node that is not catching up (paused for low disk space, or busy): the blocks it writes
        // later were never shown, and they count.
        PageFixture f(false, PageFixture::Place::HIDDEN_IN_STACK);
        FakeRecord& record{*f.record};
        AddMessageRun(record, 0, 9);
        record.Show({{0, 9}});
        record.EditStatus([](opreturn::RecordStatus& status) {
            status.node_known = true;
            status.node_tip = 12;
            status.header_tip = 12;
        });
        UnreadWatch watch{*f.page};
        f.page->attachRecord(f.record);
        QVERIFY(f.settle());
        QVERIFY(f.model().unread().counting());
        for (int32_t height = 10; height <= 12; ++height) BlockArrives(record, height, {uint32_t(1000 + height)}, {{0, height}});
        QVERIFY(f.settle());
        QCOMPARE(watch.last_count, 3);
        record.EditStatus([](opreturn::RecordStatus& status) { status.node_tip = 13; });
        BlockArrives(record, 13, {1013}, {{0, 13}});
        QVERIFY(WaitFor([&] { return watch.last_count == 4; }));
    }
    {
        // The node catches up while the page is seen; the count that starts when the user leaves the tab later counts
        // above the node's tip when it had caught up: the blocks connected after that, which the index writes later,
        // count; those connected before do not.
        PageFixture f(false, PageFixture::Place::HIDDEN_IN_STACK);
        FakeRecord& record{*f.record};
        AddMessageRun(record, 0, 9);
        record.Show({{0, 9}});
        record.EditStatus([](opreturn::RecordStatus& status) {
            status.node_known = true;
            status.initial_download = true;
            status.node_tip = 9;
            status.header_tip = 20;
        });
        UnreadWatch watch{*f.page};
        f.page->attachRecord(f.record);
        QVERIFY(f.settle());
        f.stack->setCurrentWidget(f.page.get());
        QVERIFY(WaitFor([&] { return f.page->isVisible(); }));
        record.EditStatus([](opreturn::RecordStatus& status) {
            status.initial_download = false;
            status.node_tip = 11;
        });
        record.Notify(Change(RecordChange::STATUS));
        QVERIFY(f.settle());
        record.EditStatus([](opreturn::RecordStatus& status) { status.node_tip = 13; });
        record.Notify(Change(RecordChange::STATUS));
        QVERIFY(f.settle());
        f.stack->setCurrentIndex(0);
        QVERIFY(WaitFor([&] { return f.model().unread().counting(); }));
        for (int32_t height = 10; height <= 13; ++height) BlockArrives(record, height, {uint32_t(1000 + height)}, {{0, height}});
        QVERIFY(f.settle());
        QCOMPARE(watch.last_count, 2);
    }
    {
        // A message of the tip block that the first read brought, which a reorganisation then moves one block up: it
        // was seen, by its transaction and output.
        PageFixture f(false, PageFixture::Place::HIDDEN_IN_STACK);
        FakeRecord& record{*f.record};
        AddMessageRun(record, 0, 9);
        AddMessage(record, 10, 0, "in the tip block", 1010);
        record.Show({{0, 10}});
        UnreadWatch watch{*f.page};
        f.page->attachRecord(f.record);
        QVERIFY(f.settle());
        QVERIFY(f.model().unread().counting());
        record.RaiseRemovals();
        record.EraseRows({10, 10});
        record.Show({{0, 9}});
        record.Notify(Change(RecordChange::ROWS_REMOVED | RecordChange::STATUS, {0, -1}, {10, 10}));
        QVERIFY(f.settle());
        record.SetBlock(10, BlockId(1100), 1700000010);
        AddMessage(record, 10, 0, "in the replacing block", 1100);
        AddMessage(record, 11, 0, "in the tip block", 1010);
        record.Show({{0, 11}});
        record.Notify(Change(RecordChange::ROWS_ADDED | RecordChange::STATUS, {10, 11}));
        QVERIFY(f.settle());
        QCOMPARE(f.kinds(), QStringLiteral("MMMMMMMMMMMM"));
        QCOMPARE(watch.last_count, 0);
    }
    {
        // The node catches up while the index has no tip yet. Once the node has caught up (tip 12) the count waits for
        // the index's first tip (9), and then starts above the node's tip: blocks 10 to 12, which the index writes
        // later, were connected while the node caught up and are not new; block 13 is.
        PageFixture f(false, PageFixture::Place::HIDDEN_IN_STACK);
        FakeRecord& record{*f.record};
        record.Show({});
        record.EditStatus([](opreturn::RecordStatus& status) {
            status.node_known = true;
            status.initial_download = true;
            status.node_tip = 5;
            status.header_tip = 12;
        });
        UnreadWatch watch{*f.page};
        f.page->attachRecord(f.record);
        QVERIFY(f.settle());
        record.EditStatus([](opreturn::RecordStatus& status) {
            status.initial_download = false;
            status.node_tip = 12;
        });
        record.Notify(Change(RecordChange::STATUS));
        QVERIFY(f.settle());
        QVERIFY(f.model().unread().counting());
        AddMessageRun(record, 0, 9);
        record.Show({{0, 9}});
        record.Notify(Change(RecordChange::ROWS_ADDED | RecordChange::STATUS, {0, 9}));
        QVERIFY(f.settle());
        for (int32_t height = 10; height <= 12; ++height) BlockArrives(record, height, {uint32_t(1000 + height)}, {{0, height}});
        QVERIFY(f.settle());
        QCOMPARE(watch.last_count, 0);
        record.EditStatus([](opreturn::RecordStatus& status) { status.node_tip = 13; });
        BlockArrives(record, 13, {1013}, {{0, 13}});
        QVERIFY(WaitFor([&] { return watch.last_count == 1; }));
    }
    // The node catching up.
    PageFixture f(false, PageFixture::Place::HIDDEN_IN_STACK);
    FakeRecord& record{*f.record};
    AddMessageRun(record, 0, 9);
    record.Show({{0, 9}});
    record.EditStatus([](opreturn::RecordStatus& status) {
        status.node_known = true;
        status.initial_download = true;
        status.node_tip = 9;
        status.header_tip = 20;
    });
    UnreadWatch watch{*f.page};
    f.page->attachRecord(f.record);
    QVERIFY(f.settle());
    QVERIFY(!f.model().unread().counting());
    record.EditStatus([](opreturn::RecordStatus& status) { status.node_tip = 10; });
    BlockArrives(record, 10, {1010}, {{0, 10}});
    QVERIFY(f.settle());
    QCOMPARE(watch.last_count, 0);
    // It has caught up, in the notification of a block it connected while it caught up: that block is not new.
    record.EditStatus([](opreturn::RecordStatus& status) {
        status.initial_download = false;
        status.node_tip = 11;
    });
    BlockArrives(record, 11, {1011}, {{0, 11}});
    QVERIFY(f.settle());
    QVERIFY(f.model().unread().counting());
    QCOMPARE(watch.last_count, 0);
    // The next block is.
    record.EditStatus([](opreturn::RecordStatus& status) { status.node_tip = 12; });
    BlockArrives(record, 12, {1012}, {{0, 12}});
    QVERIFY(WaitFor([&] { return watch.last_count == 1; }));
}

//! Every control of the tab, of its banners and of its two dialogs has an accessible name and is reached by the
//! keyboard (Tab); the views name themselves, and the dialogs' titles say what they are.
void FextPageTests::accessibleNames()
{
    PageFixture f(false);
    f.record->SetState(opreturn::State::FAILED, opreturn::FailReason::INTERNAL);
    f.page->attachRecord(f.record);
    QVERIFY(f.settle());
    f.page->openHistory();
    f.page->openSettings();
    FextHistoryDialog* const history{f.page->findChild<FextHistoryDialog*>()};
    FextSettingsDialog* const settings{f.page->findChild<FextSettingsDialog*>()};
    QVERIFY(history && settings);
    QCOMPARE(history->windowTitle(), QStringLiteral("History on this computer"));
    QCOMPARE(settings->windowTitle(), QStringLiteral("FEXT settings"));
    // The controls a user works (buttons, boxes, views and the table's header), and every other widget that takes the
    // keyboard focus (the introduction's scroll area). A spin box's line edit is the spin box's own. (A button of an
    // exclusive group may take no focus while another of the group does: see ReachedByTab.) What the page never shows
    // (the views' hidden headers and corner buttons, the view that is not shown, the banners that do not apply now;
    // their buttons are checked below) is not reached. The first failure, or nothing.
    const auto check = [](QWidget& root, int& controls) -> QString {
        for (QWidget* const widget : root.findChildren<QWidget*>()) {
            const bool takes_focus{widget->focusPolicy() != Qt::NoFocus && !qobject_cast<QAbstractSpinBox*>(widget->parentWidget())};
            const bool control{qobject_cast<QAbstractButton*>(widget) || qobject_cast<QAbstractSpinBox*>(widget) ||
                               qobject_cast<QAbstractItemView*>(widget) || qobject_cast<QHeaderView*>(widget)};
            if (!takes_focus && !control) continue;
            if (!widget->isVisibleTo(&root)) continue;
            ++controls;
            const QString name{widget->objectName() + QStringLiteral(" (") + QString::fromLatin1(widget->metaObject()->className()) + QStringLiteral(")")};
            if (widget->accessibleName().isEmpty()) return name + QStringLiteral(" has no accessible name");
            if (!ReachedByTab(*widget)) return name + QStringLiteral(" is not reached by Tab");
        }
        return {};
    };
    int controls{0};
    const QString failure{check(*f.page, controls)};
    QVERIFY2(failure.isEmpty(), qPrintable(failure));
    QVERIFY2(controls >= 19, qPrintable(QString::number(controls)));
    // The banners name themselves, and so do their buttons, shown or not.
    for (FextBanner* const banner : f.page->findChildren<FextBanner*>()) {
        QVERIFY(!banner->accessibleName().isEmpty());
        for (QPushButton* const button : banner->findChildren<QPushButton*>()) {
            QVERIFY2(!button->accessibleName().isEmpty(), qPrintable(button->text()));
            QVERIFY(button->focusPolicy() & Qt::TabFocus);
        }
    }
    // Tab goes from the view switch to More and into the list; the arrow keys move within the switch.
    delete history;
    delete settings;
    f.page->activateWindow();
    QVERIFY(QTest::qWaitForWindowActive(f.page.get()));
    QToolButton* const table{Child<QToolButton>(*f.page, "viewTableButton")};
    table->setFocus();
    QTest::keyClick(QApplication::focusWidget(), Qt::Key_Right);
    QCOMPARE(QApplication::focusWidget(), static_cast<QWidget*>(Child<QToolButton>(*f.page, "viewCardsButton")));
    QTest::keyClick(QApplication::focusWidget(), Qt::Key_Space);
    QCOMPARE(f.page->view(), fext::ListView::CARDS);
    QTest::keyClick(QApplication::focusWidget(), Qt::Key_Tab);
    QCOMPARE(QApplication::focusWidget(), static_cast<QWidget*>(Child<QToolButton>(*f.page, "pageMenuButton")));
    QTest::keyClick(QApplication::focusWidget(), Qt::Key_Tab);
    QCOMPARE(QApplication::focusWidget(), static_cast<QWidget*>(f.page->cardView()));

    // The introduction of a first start: its text scrolls with the keys, so its area takes the focus.
    QSettings().remove(QStringLiteral("fext/introShown"));
    FextPage first;
    first.resize(1000, 680);
    first.show();
    QVERIFY(Child<QScrollArea>(first, "introScroll")->isVisibleTo(&first));
    int first_controls{0};
    const QString first_failure{check(first, first_controls)};
    QVERIFY2(first_failure.isEmpty(), qPrintable(first_failure));
}

namespace {
//! Whether every message row on a view's screen shows its text, not a placeholder.
bool ScreenRead(const FextTableView& view)
{
    const int first{view.rowAt(0)};
    int last{view.rowAt(view.viewport()->height() - 1)};
    if (first < 0) return false;
    if (last < 0) last = view.model()->rowCount() - 1;
    for (int row = first; row <= last; ++row) {
        if (view.model()->index(row, FextMessageModel::MESSAGE_COLUMN).data().toString() == QString(QChar(0x2026))) return false;
    }
    return true;
}
} // namespace

//! Measurements of the chat cards with a history of a million messages, every row of it in the window: the switch
//! from the table to the cards and back, the time to paint while scrolling the cards a screen at a time (from the
//! middle, and through the oldest rows, whose messages are the longest), and the memory the switch costs. Run only
//! with FEXT_MEASURE set; it prints what it measured.
void FextPageTests::largeHistoryCards()
{
    if (qEnvironmentVariableIsEmpty("FEXT_MEASURE")) QSKIP("set FEXT_MEASURE to measure");
    const int32_t heights{1000000};
    const auto record = std::make_shared<SyntheticRecord>(heights);
    FextPage page;
    page.resize(1000, 680);
    page.show();
    page.attachRecord(record);
    FextTableView& table{*page.tableView()};
    FextTableView& cards{*page.cardView()};
    // Every row into the window, by growing it at the top; then the middle of the history on the screen.
    QVERIFY(WaitFor([&] {
        table.verticalScrollBar()->setValue(0);
        return page.messageModel()->rowCount() >= heights && page.messageModel()->settled();
    }, 600000));
    table.verticalScrollBar()->setValue(table.verticalScrollBar()->maximum() / 2);
    QVERIFY(WaitFor([&] { table.viewport()->repaint(); return ScreenRead(table); }));
    const long memory_table{ResidentKiB()};

    // The switch: the model set on the cards (and taken from the table), and the first screen of cards painted.
    QElapsedTimer timer;
    timer.start();
    page.showView(fext::ListView::CARDS);
    const qint64 switch_ms{timer.elapsed()};
    QVERIFY(WaitFor([&] { cards.viewport()->repaint(); return ScreenRead(cards); }));
    const qint64 to_cards_ms{timer.elapsed()};
    const long memory_cards{ResidentKiB()};

    // Scrolling up a screen of cards at a time.
    std::vector<double> frames;
    int placeholder_frames{0};
    for (int step = 0; step < 300; ++step) {
        cards.verticalScrollBar()->setValue(cards.verticalScrollBar()->value() - cards.viewport()->height());
        QCoreApplication::processEvents();
        timer.restart();
        cards.viewport()->repaint();
        frames.push_back(timer.nsecsElapsed() / 1e6);
        if (!ScreenRead(cards)) ++placeholder_frames;
    }
    std::sort(frames.begin(), frames.end());

    // Down a screen of cards at a time through the oldest rows, whose messages are long and each its own text (the
    // cards' worst case, as the table's case measures it): the paint of each screen the first time it is drawn, with
    // its cells read before (the view does not paint while they are read).
    cards.verticalScrollBar()->setValue(0);
    QVERIFY(WaitFor([&] { cards.viewport()->repaint(); return ScreenRead(cards); }));
    std::vector<double> long_frames;
    QWidget& viewport{*cards.viewport()};
    for (int step = 0; step < 50; ++step) {
        viewport.setUpdatesEnabled(false);
        cards.verticalScrollBar()->setValue(cards.verticalScrollBar()->value() + viewport.height());
        QVERIFY(WaitFor([&] { return ScreenRead(cards); }));
        QVERIFY(cards.rowAt(viewport.height() - 1) < SyntheticRecord::LONG_ROWS);
        viewport.setUpdatesEnabled(true);
        timer.restart();
        viewport.repaint();
        long_frames.push_back(timer.nsecsElapsed() / 1e6);
    }
    std::sort(long_frames.begin(), long_frames.end());

    // And back to the table.
    timer.restart();
    page.showView(fext::ListView::TABLE);
    const qint64 back_ms{timer.elapsed()};
    QVERIFY(WaitFor([&] { table.viewport()->repaint(); return ScreenRead(table); }));
    const qint64 to_table_ms{timer.elapsed()};
    const std::string line{strprintf("FEXT measurement, cards, %d messages in the window: switch to the cards %d ms (first screen %d ms), memory %d KiB "
                                     "more; frames %d: median %.2f ms, max %.2f ms, with a placeholder %d; frames of 200 code points (marks, emoji, "
                                     "Arabic) %d: median %.2f ms, max %.2f ms; back to the table %d ms (first screen %d ms)",
                                     page.messageModel()->rowCount(), (long long)switch_ms, (long long)to_cards_ms, memory_cards - memory_table,
                                     int(frames.size()), frames[frames.size() / 2], frames.back(), placeholder_frames, int(long_frames.size()),
                                     long_frames[long_frames.size() / 2], long_frames.back(), (long long)back_ms, (long long)to_table_ms)};
    qInfo("%s", line.c_str());
    page.shutdown();
}
