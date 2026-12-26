// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <qt/test/fextmoderationtests.h>

#include <fext/moderation.h>
#include <key_io.h>
#include <qt/fext/fextbanner.h>
#include <qt/fext/fextbannerarea.h>
#include <qt/fext/fextmessageactions.h>
#include <qt/fext/fextmessagemodel.h>
#include <qt/fext/fextmoderation.h>
#include <qt/fext/fextmoderationdialog.h>
#include <qt/fext/fextpage.h>
#include <qt/fext/fextsearchbar.h>
#include <qt/fext/fextsettings.h>
#include <qt/fext/fextsettingsdialog.h>
#include <qt/fext/fextstyle.h>
#include <qt/fext/fexttableview.h>
#include <qt/fext/fexttexts.h>
#include <qt/guiutil.h>
#include <qt/test/fexttestutil.h>
#include <script/standard.h>
#include <test/util/opreturn.h>
#include <tinyformat.h>

#include <algorithm>
#include <atomic>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include <QAbstractButton>
#include <QAccessible>
#include <QElapsedTimer>
#include <QAbstractItemView>
#include <QAction>
#include <QApplication>
#include <QCheckBox>
#include <QClipboard>
#include <QCoreApplication>
#include <QDir>
#include <QDoubleSpinBox>
#include <QFile>
#include <QFontMetrics>
#include <QFileInfo>
#include <QItemSelectionModel>
#include <QLabel>
#include <QLineEdit>
#include <QMenu>
#include <QMimeData>
#include <QPushButton>
#include <QScrollBar>
#include <QSettings>
#include <QSignalSpy>
#include <QTabWidget>
#include <QTableView>
#include <QTemporaryDir>
#include <QTest>
#include <QThread>
#include <QTimer>
#include <QToolButton>

#ifndef WIN32
#include <sys/stat.h>
#include <sys/types.h>
#endif

using namespace fexttest;
using opreturn::MempoolRemovalReason;
using opreturn::RecordChange;
using opreturn::RowKey;

namespace {

std::unique_ptr<QtMessageLog> g_qt_messages;

//! A page on a FakeRecord whose lists are kept in a directory of the case's own.
struct ListsFixture {
    QTemporaryDir dir;
    PageFixture f{false};
    QString lists() const { return dir.path() + QStringLiteral("/fext"); }
    QString file(const char* name) const { return lists() + QStringLiteral("/") + QString::fromLatin1(name); }
    void attach()
    {
        f.page->setListDirectory(lists());
        f.page->attachRecord(f.record);
    }
};

void AddTexts(FakeRecord& record, const std::vector<std::string>& texts, int32_t first = 0)
{
    for (size_t i = 0; i < texts.size(); ++i) AddMessage(record, first + int32_t(i), 0, texts[i], uint32_t(first + i + 1));
}

QAction* Action(FextPage& page, const char* name)
{
    return page.findChild<QAction*>(QString::fromLatin1(name));
}

//! Makes `row` the current and only selected row of the view shown.
void Choose(FextPage& page, int row)
{
    FextTableView& view{*page.shownView()};
    view.selectionModel()->setCurrentIndex(view.model()->index(row, FextMessageModel::MESSAGE_COLUMN),
                                           QItemSelectionModel::ClearAndSelect | QItemSelectionModel::Rows);
}

/**
 * Makes the page the active window, so that its shortcuts (Delete, Ctrl+Z) reach it, and waits until it is (at most
 * WaitFor's ten seconds). Not QTest::qWaitForWindowActive: Qt 5.9's then waits five seconds more for a window at 0,0
 * to be placed elsewhere, which no window of the minimal platform the tests run on ever is.
 */
bool ActivatePage(FextPage& page)
{
    page.activateWindow();
    return WaitFor([&] { return page.isActiveWindow(); });
}

//! The row whose message shows `text`, or -1.
int RowOf(PageFixture& f, const QString& text)
{
    return f.messages().indexOf(text);
}

//! What a screen reader is told of a widget: the name or the description its accessible interface gives.
QString AccessibleText(QWidget* widget, QAccessible::Text text = QAccessible::Name)
{
    QAccessibleInterface* const accessible{QAccessible::queryAccessibleInterface(widget)};
    return accessible ? accessible->text(text) : QString{};
}

QByteArray Contents(const QString& path)
{
    QFile file{path};
    if (!file.open(QIODevice::ReadOnly)) return {};
    return file.readAll();
}

bool WriteBytes(const QString& path, const QByteArray& bytes)
{
    QDir().mkpath(QFileInfo(path).path());
    QFile file{path};
    return file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size();
}

//! The names of a directory's entries that begin with `prefix`.
QStringList Entries(const QString& directory, const QString& prefix)
{
    return QDir(directory).entryList({prefix + QStringLiteral("*")}, QDir::Files | QDir::System | QDir::Dirs | QDir::NoDotAndDotDot, QDir::Name);
}

QString BannerText(FextPage& page)
{
    FextBannerArea* const area{page.findChild<FextBannerArea*>()};
    FextBanner* const banner{area->banner(fext::BannerId::LISTS_SET_ASIDE)};
    const std::vector<fext::BannerId> shown{area->shownBanners()};
    if (std::find(shown.begin(), shown.end(), fext::BannerId::LISTS_SET_ASIDE) == shown.end()) return {};
    return banner->text();
}

/**
 * Makes a change, then handles the events until the page has settled (three times in a row with nothing asked and no
 * screen to tell), at most `timeout_ms`; returns the longest time one pass of the event loop took meanwhile, in
 * milliseconds (the longest the GUI thread could not paint), and sets `total_ms` to how long it took to settle.
 */
double LongestPass(FextPage& page, const std::function<void()>& change, qint64& total_ms, int timeout_ms = 3600000)
{
    QElapsedTimer total;
    total.start();
    QElapsedTimer first;
    first.start();
    change();
    double longest{first.nsecsElapsed() / 1e6};
    int calm{0};
    while (calm < 3 && total.elapsed() < timeout_ms) {
        QElapsedTimer one;
        one.start();
        QCoreApplication::processEvents(QEventLoop::AllEvents);
        longest = std::max(longest, one.nsecsElapsed() / 1e6);
        calm = page.messageModel()->settled() && !page.viewportPending() ? calm + 1 : 0;
        QThread::msleep(1);
    }
    total_ms = total.elapsed();
    return longest;
}

//! The messages of AddPlaceRows, and the payer of every third one.
constexpr int32_t PLACE_ROWS{6000};
constexpr uint32_t SHARED_PAYER{900001};

/**
 * `count` messages "message h", one a block, for the cases of where the list is: those of the heights divisible by
 * three are paid by one payer (SHARED_PAYER); those of odd heights paid a high fee, so that a minimum fee rate of 10
 * atoms per virtual byte hides the others; and those of the heights that end in 5 or 7 have the same text, so that
 * with "Hide repeated texts" the copy at 5 is hidden when the one at 7 is decided first (the newer one).
 */
void AddPlaceRows(FakeRecord& record, int32_t count)
{
    for (int32_t h = 0; h < count; ++h) {
        opreturn::TxBrief tx{Brief(h % 3 == 0 ? SHARED_PAYER : uint32_t(h + 1), 1700000000 + uint32_t(h))};
        tx.txid = Txid(uint32_t(h + 1));
        if (h % 2 == 1) tx.fee = 10000;
        const bool repeated{h % 10 == 5 || h % 10 == 7};
        record.AddRow({h, 0}, Script(repeated ? std::string{"a repeated text"} : "message " + std::to_string(h)), tx);
    }
    record.Show({{0, count - 1}});
}

//! Answers the mute dialog when it shows: checks it, then clicks Mute or Cancel.
struct MuteAnswer {
    bool mute{false};
    bool seen{false};
    QString question;
    QString address;
    bool plain{false};
    bool cancel_default{false};
    void Arm()
    {
        QTimer::singleShot(0, [this] {
            for (QWidget* const widget : QApplication::topLevelWidgets()) {
                FextMuteDialog* const dialog{qobject_cast<FextMuteDialog*>(widget)};
                if (!dialog || !dialog->isVisible()) continue;
                seen = true;
                question = dialog->question()->text();
                address = dialog->address()->text();
                plain = dialog->question()->textFormat() == Qt::PlainText && dialog->address()->textFormat() == Qt::PlainText &&
                        !(dialog->address()->textInteractionFlags() & (Qt::LinksAccessibleByMouse | Qt::LinksAccessibleByKeyboard)) &&
                        !dialog->question()->openExternalLinks() && !dialog->address()->openExternalLinks();
                cancel_default = dialog->cancelButton()->isDefault() && !dialog->muteButton()->isDefault();
                Shot(*dialog, "moderation-mute-dialog");
                (mute ? dialog->muteButton() : dialog->cancelButton())->click();
                return;
            }
            Arm();
        });
    }
};

} // namespace

void FextModerationTests::init()
{
    QSettings().remove(QStringLiteral("fext"));
    QSettings().setValue(QStringLiteral("fext/introShown"), true);
    g_qt_messages = std::make_unique<QtMessageLog>();
}

void FextModerationTests::cleanup()
{
    fext::MetTexts::SetSlotsForTest(0);
    const QStringList messages{g_qt_messages->messages()};
    g_qt_messages.reset();
    QSettings().remove(QStringLiteral("fext"));
    QVERIFY2(messages.isEmpty(), qPrintable(messages.join(QStringLiteral("\n"))));
}

//! Delete hides the selected message (its transaction and output are written to the list), the line says so with
//! Undo, and Undo shows it again; a hidden unconfirmed message is hidden in its block too.
void FextModerationTests::hideAndUndo()
{
    ListsFixture l;
    FakeRecord& record{*l.f.record};
    AddMessageRun(record, 0, 29);
    record.Show({{0, 29}});
    record.SetMempool(true);
    record.PutUnconfirmed(Unconfirmed(500, "an unconfirmed one"));
    record.PublishMempool();
    l.attach();
    QVERIFY(l.f.settle());
    FextPage& page{*l.f.page};
    QVERIFY(ActivatePage(page));
    const int row{RowOf(l.f, QStringLiteral("message 20"))};
    QVERIFY(row >= 0);
    page.shownView()->setFocus();
    Choose(page, row);
    QTest::keyClick(page.shownView(), Qt::Key_Delete);
    QVERIFY(l.f.settle());
    QCOMPARE(RowOf(l.f, QStringLiteral("message 20")), -1);
    QCOMPARE(l.f.messages().size(), 30);
    QCOMPARE(page.statusLine()->text(), QStringLiteral("The message is hidden on this computer."));
    QCOMPARE(AccessibleText(page.statusLine()->findChild<QLabel*>()), QStringLiteral("The message is hidden on this computer."));
    QVERIFY(page.statusLine()->undoButton()->isVisible());
    QVERIFY(Contents(l.file("hidden-messages")).contains(Txid(21).GetHex().c_str()));
    Shot(page, "moderation-hidden-undo");
    QTest::mouseClick(page.statusLine()->undoButton(), Qt::LeftButton);
    QVERIFY(l.f.settle());
    QVERIFY(RowOf(l.f, QStringLiteral("message 20")) >= 0);
    QVERIFY(!Contents(l.file("hidden-messages")).contains(Txid(21).GetHex().c_str()));
    QCOMPARE(page.statusLine()->text(), QString{});

    // The unconfirmed message, hidden; when its block comes, it stays hidden there.
    Choose(page, RowOf(l.f, QStringLiteral("an unconfirmed one")));
    Action(page, "hideAction")->trigger();
    QVERIFY(l.f.settle());
    QCOMPARE(RowOf(l.f, QStringLiteral("an unconfirmed one")), -1);
    AddMessage(record, 30, 0, "an unconfirmed one", 500);
    record.Show({{0, 30}});
    record.Notify(Change(RecordChange::ROWS_ADDED | RecordChange::STATUS, {30, 30}));
    record.RemoveUnconfirmed(Txid(500), opreturn::MempoolRemovalReason::CONFIRMED, FakeRecord::BlockHash(30));
    record.PublishMempool();
    QVERIFY(l.f.settle());
    QCOMPARE(RowOf(l.f, QStringLiteral("an unconfirmed one")), -1);
    // Hidden and muted says where it was when hidden, also now that it is in a block.
    page.openModeration();
    FextModerationDialog* const dialog{page.findChild<FextModerationDialog*>()};
    QVERIFY(dialog);
    QCOMPARE(dialog->table(fext::ListKind::HIDDEN_MESSAGES)->model()->index(0, 1).data().toString(), QStringLiteral("not in a block when hidden"));
    delete dialog;
}

/**
 * Hiding more than ten messages at once asks first, in plain text: Cancel (the default) hides nothing, Hide hides them
 * all and says how many. Ten are hidden without a question. A selection of more than a thousand messages hides the
 * first thousand, and the question says so.
 */
void FextModerationTests::hidingManyAsksFirst()
{
    ListsFixture l;
    AddMessageRun(*l.f.record, 0, 1199);
    l.f.record->Show({{0, 1199}});
    l.attach();
    QVERIFY(l.f.settle());
    FextPage& page{*l.f.page};
    FextTableView& view{*page.shownView()};
    // The cells of every row are read (a selection takes the rows the list has read).
    QCOMPARE(l.f.messages().size(), 1200);
    const auto select = [&](int first, int last) {
        view.selectionModel()->select(QItemSelection(view.model()->index(first, 0), view.model()->index(last, FextMessageModel::COLUMN_COUNT - 1)),
                                      QItemSelectionModel::ClearAndSelect | QItemSelectionModel::Rows);
    };
    const auto question = [](int count) {
        return QStringLiteral("Hide %1 messages? They are only not shown, on this computer: Hidden and muted shows them again.").arg(fext::NumberText(count));
    };
    {
        MessageBoxAnswerer none{QString{}};
        select(0, 9);
        Action(page, "hideAction")->trigger();
        QVERIFY(l.f.settle());
        QVERIFY(none.texts.isEmpty());
    }
    QCOMPARE(page.moderation()->messages().size(), size_t{10});
    QCOMPARE(page.statusLine()->text(), QStringLiteral("10 messages are hidden on this computer."));
    {
        MessageBoxAnswerer cancel{QString{}};
        select(0, 10);
        Action(page, "hideAction")->trigger();
        QVERIFY(l.f.settle());
        QCOMPARE(cancel.texts, QStringList{question(11)});
        QCOMPARE(cancel.formats, QList<Qt::TextFormat>{Qt::PlainText});
    }
    QCOMPARE(page.moderation()->messages().size(), size_t{10});
    {
        MessageBoxAnswerer hide{QStringLiteral("Hide")};
        select(0, 10);
        Action(page, "hideAction")->trigger();
        QVERIFY(l.f.settle());
        QCOMPARE(hide.texts, QStringList{question(11)});
    }
    QCOMPARE(page.moderation()->messages().size(), size_t{21});
    QCOMPARE(page.statusLine()->text(), QStringLiteral("11 messages are hidden on this computer."));
    {
        MessageBoxAnswerer hide{QStringLiteral("Hide")};
        view.selectAll();
        Action(page, "hideAction")->trigger();
        QVERIFY(l.f.settle());
        QCOMPARE(hide.texts, QStringList{question(1000)});
    }
    QCOMPARE(page.moderation()->messages().size(), size_t{1021});
    QCOMPARE(l.f.messages().size(), 1200 - 1021);
}

/**
 * With "Hide repeated texts" on, the copy of a text shown hidden by hand hands the text over to the next copy once the
 * copies are read again (here by a search for the text): the text is not left without a copy.
 */
void FextModerationTests::hiddenCopyHandsItsTextOver()
{
    ListsFixture l;
    AddTexts(*l.f.record, {"the same words", "the same words", "the same words", "something else"});
    l.f.record->Show({{0, 3}});
    l.attach();
    QVERIFY(l.f.settle());
    FextPage& page{*l.f.page};
    page.openSettings();
    FextSettingsDialog* const settings{page.findChild<FextSettingsDialog*>()};
    settings->findChild<QCheckBox*>(QStringLiteral("hideRepeated"))->click();
    delete settings;
    QCOMPARE(l.f.messages(), (QStringList{QStringLiteral("the same words"), QStringLiteral("something else")}));
    // The copy shown, the newest (height 2), hidden by hand.
    Choose(page, RowOf(l.f, QStringLiteral("the same words")));
    QCOMPARE(page.messageModel()->anchorAt(page.shownView()->currentIndex().row()).key, (RowKey{2, 0}));
    Action(page, "hideAction")->trigger();
    QVERIFY(l.f.settle());
    QCOMPARE(l.f.messages(), QStringList{QStringLiteral("something else")});
    FextSearchBar& bar{*page.searchBar()};
    bar.setMode(FextSearchBar::Mode::TEXT);
    bar.edit()->setText(QStringLiteral("same words"));
    QTest::keyClick(bar.edit(), Qt::Key_Return);
    QVERIFY(l.f.settle());
    QCOMPARE(l.f.messages(), QStringList{QStringLiteral("the same words")});
    QCOMPARE(page.messageModel()->anchorAt(0).key, (RowKey{1, 0}));
}

/**
 * A hide inside a stopped search leaves it stopped, and the count of what it found goes down by the message hidden
 * (the search's rows stay where they are).
 */
void FextModerationTests::hideInAStoppedSearch()
{
    ListsFixture l;
    AddMessageRun(*l.f.record, 0, 5999);
    l.f.record->Show({{0, 5999}});
    l.attach();
    QVERIFY(l.f.settle());
    FextPage& page{*l.f.page};
    FextSearchBar& bar{*page.searchBar()};
    bar.setMode(FextSearchBar::Mode::TEXT);
    bar.edit()->setText(QStringLiteral("message"));
    QTest::keyClick(bar.edit(), Qt::Key_Return);
    QVERIFY(l.f.settle());
    FextMessageModel& model{l.f.model()};
    model.stopGrowing();
    QVERIFY(l.f.settle());
    const FextMessageModel::Progress before{model.progress()};
    QVERIFY(before.stopped && !before.oldest_end && before.found > 0);
    Choose(page, model.rowCount() - 1);
    Action(page, "hideAction")->trigger();
    QVERIFY(l.f.settle());
    const FextMessageModel::Progress after{model.progress()};
    QVERIFY(after.stopped);
    QCOMPARE(after.found, before.found - 1);
    QCOMPARE(after.oldest_height, before.oldest_height);
}

/**
 * Without the mouse: Ctrl+Z undoes a hide while its notice shows, Tab reaches Undo right after Stop, and Esc in the
 * list lets go of the selected rows.
 */
void FextModerationTests::keysOfHiding()
{
    ListsFixture l;
    AddMessageRun(*l.f.record, 0, 9);
    l.f.record->Show({{0, 9}});
    l.attach();
    QVERIFY(l.f.settle());
    FextPage& page{*l.f.page};
    QVERIFY(ActivatePage(page));
    FextTableView& view{*page.shownView()};
    view.setFocus();
    QCOMPARE(page.statusLine()->stopButton()->nextInFocusChain(), static_cast<QWidget*>(page.statusLine()->undoButton()));
    Choose(page, RowOf(l.f, QStringLiteral("message 4")));
    QTest::keyClick(&view, Qt::Key_Delete);
    QVERIFY(l.f.settle());
    QCOMPARE(RowOf(l.f, QStringLiteral("message 4")), -1);
    QTest::keyClick(&view, Qt::Key_Z, Qt::ControlModifier);
    QVERIFY(l.f.settle());
    QVERIFY(RowOf(l.f, QStringLiteral("message 4")) >= 0);
    QVERIFY(page.moderation()->messages().empty());
    view.selectionModel()->select(QItemSelection(view.model()->index(2, 0), view.model()->index(5, 0)), QItemSelectionModel::ClearAndSelect | QItemSelectionModel::Rows);
    QVERIFY(view.selectionModel()->hasSelection());
    QTest::keyClick(&view, Qt::Key_Escape);
    QVERIFY(!view.selectionModel()->hasSelection());
}

/**
 * A hide takes the hidden rows out where they are, with following the newest end on (the default) and the screen a
 * few rows above the newest message, as a reader of recent messages has it: the first row of the screen stays, and
 * the row after the hidden one becomes the current row and the selected one, so that Delete, Delete hides a run of
 * messages. Hiding a text (a hide the loader decides) keeps the place and moves the current row in the same way. Undo
 * reads the list anew around the first row of the screen, which stays the first row once it is read again.
 */
void FextModerationTests::hideKeepsThePlace()
{
    for (const int above : {5, 100}) {
        ListsFixture l;
        FakeRecord& record{*l.f.record};
        AddMessageRun(record, 0, 5999);
        record.Show({{0, 5999}});
        l.attach();
        QVERIFY(l.f.settle());
        FextPage& page{*l.f.page};
        QVERIFY(ActivatePage(page));
        FextMessageModel& model{l.f.model()};
        FextTableView& view{*page.shownView()};
        const auto height_at = [&](int row) { return row < 0 ? -1 : model.anchorAt(row).key.height; };
        const auto row_of = [&](int32_t height) {
            FextMessageModel::Anchor anchor;
            anchor.key = {height, 0};
            return model.rowOf(anchor);
        };
        const auto current = [&] { return height_at(view.currentIndex().row()); };
        const auto current_selected = [&] {
            const QModelIndexList rows{view.selectionModel()->selectedRows()};
            return rows.size() == 1 && rows[0].row() == view.currentIndex().row();
        };
        // The screen's last row `above` rows above the newest message.
        const int screen{view.rowAt(view.viewport()->height() - 1) - view.rowAt(0) + 1};
        const int32_t top{5999 - above - screen + 1};
        view.scrollTo(model.index(row_of(top), FextMessageModel::MESSAGE_COLUMN), QAbstractItemView::PositionAtTop);
        QVERIFY(l.f.settle());
        QCOMPARE(height_at(view.rowAt(0)), top);
        view.setFocus();
        Choose(page, row_of(top + 5));

        QTest::keyClick(&view, Qt::Key_Delete);
        QVERIFY(l.f.settle());
        QCOMPARE(row_of(top + 5), row_of(top + 6));
        QCOMPARE(height_at(view.rowAt(0)), top);
        QCOMPARE(current(), top + 6);
        QVERIFY(current_selected());
        QTest::keyClick(&view, Qt::Key_Delete);
        QVERIFY(l.f.settle());
        QCOMPARE(page.moderation()->messages().size(), size_t{2});
        QCOMPARE(height_at(view.rowAt(0)), top);
        QCOMPARE(current(), top + 7);
        QVERIFY(current_selected());

        // A text, hidden with the current row: the loader finds its copies; the place and the next row as before.
        Choose(page, row_of(top + 3));
        Action(page, "hideTextAction")->trigger();
        QVERIFY(l.f.settle());
        QCOMPARE(row_of(top + 3), row_of(top + 4));
        QCOMPARE(height_at(view.rowAt(0)), top);
        QCOMPARE(current(), top + 4);
        QVERIFY(current_selected());

        // Undo shows the text again: the list is read anew around the first row of the screen, which stays.
        QTest::mouseClick(page.statusLine()->undoButton(), Qt::LeftButton);
        QVERIFY(l.f.settle());
        QVERIFY(row_of(top + 3) != row_of(top + 4));
        QCOMPARE(height_at(view.rowAt(0)), top);
        QCOMPARE(row_of(top + 5), row_of(top + 7));
    }
}

//! Delete on the first of two unconfirmed messages hides it, and the second becomes the current row and the selected
//! one, as after a confirmed message.
void FextModerationTests::hiddenUnconfirmedHandsOver()
{
    ListsFixture l;
    FakeRecord& record{*l.f.record};
    AddMessageRun(record, 0, 9);
    record.Show({{0, 9}});
    record.SetMempool(true);
    record.PutUnconfirmed(Unconfirmed(500, "unconfirmed one"));
    record.PutUnconfirmed(Unconfirmed(501, "unconfirmed two"));
    record.PublishMempool();
    l.attach();
    QVERIFY(l.f.settle());
    FextPage& page{*l.f.page};
    QVERIFY(ActivatePage(page));
    FextTableView& view{*page.shownView()};
    view.setFocus();
    Choose(page, RowOf(l.f, QStringLiteral("unconfirmed one")));
    QTest::keyClick(&view, Qt::Key_Delete);
    QVERIFY(l.f.settle());
    QCOMPARE(RowOf(l.f, QStringLiteral("unconfirmed one")), -1);
    const int second{RowOf(l.f, QStringLiteral("unconfirmed two"))};
    QCOMPARE(view.currentIndex().row(), second);
    const QModelIndexList selected{view.selectionModel()->selectedRows()};
    QCOMPARE(selected.size(), 1);
    QCOMPARE(selected[0].row(), second);
}

/**
 * An unconfirmed message hidden, then mined, and shown again (by Undo, and by Show again in Hidden and muted) shows in
 * its block: the list read the block while the message was hidden, so it is not put back where it was but read anew.
 */
void FextModerationTests::shownAgainAfterItsBlock()
{
    for (const bool undo : {true, false}) {
        const char* const what{undo ? "Undo" : "Show again"};
        ListsFixture l;
        FakeRecord& record{*l.f.record};
        AddMessageRun(record, 0, 29);
        record.Show({{0, 29}});
        record.SetMempool(true);
        record.PutUnconfirmed(Unconfirmed(500, "an unconfirmed one"));
        record.PublishMempool();
        l.attach();
        QVERIFY(l.f.settle());
        FextPage& page{*l.f.page};
        QVERIFY(ActivatePage(page));
        FextMessageModel& model{l.f.model()};
        FextTableView& view{*page.shownView()};
        view.setFocus();
        Choose(page, RowOf(l.f, QStringLiteral("an unconfirmed one")));
        QTest::keyClick(&view, Qt::Key_Delete);
        QVERIFY(l.f.settle());
        QVERIFY2(RowOf(l.f, QStringLiteral("an unconfirmed one")) == -1, what);

        // Its block comes, and the list reads it with the message hidden.
        AddMessage(record, 30, 0, "an unconfirmed one", 500);
        record.Show({{0, 30}});
        record.Notify(Change(RecordChange::ROWS_ADDED | RecordChange::STATUS, {30, 30}));
        record.RemoveUnconfirmed(Txid(500), opreturn::MempoolRemovalReason::CONFIRMED, FakeRecord::BlockHash(30));
        record.PublishMempool();
        QVERIFY(l.f.settle());
        QVERIFY2(RowOf(l.f, QStringLiteral("an unconfirmed one")) == -1 && l.f.kinds() == QString(30, QLatin1Char('M')), what);

        if (undo) {
            QTest::keyClick(&view, Qt::Key_Z, Qt::ControlModifier);
        } else {
            page.openModeration();
            std::unique_ptr<FextModerationDialog> dialog{page.findChild<FextModerationDialog*>()};
            QVERIFY(dialog);
            dialog->table(fext::ListKind::HIDDEN_MESSAGES)->selectAll();
            QTest::mouseClick(dialog->showAgainButton(), Qt::LeftButton);
        }
        QVERIFY(l.f.settle());
        QVERIFY2(page.moderation()->messages().empty(), what);
        const int row{RowOf(l.f, QStringLiteral("an unconfirmed one"))};
        QVERIFY2(row >= 0 && model.kindAt(row) == FextMessageModel::RowKind::MESSAGE && model.anchorAt(row).key.height == 30, what);
        QVERIFY2(l.f.kinds() == QString(31, QLatin1Char('M')), what);
    }
}

namespace {
//! The changes of showingAgainKeepsThePlace: each hides rows, and its undoing shows them again.
//! (DELETE_KEY, not DELETE: the Windows headers, which this file includes, define DELETE as a macro.)
enum class PlaceChange { DELETE_KEY, SHOW_AGAIN, TEXT, MUTE, RULE, REPEATED };

//! Whether the change hides the message of `height` (AddPlaceRows), and no other change does.
bool HiddenBy(PlaceChange change, int32_t height)
{
    const bool shared{height % 3 == 0};
    const bool repeated{height % 10 == 5 || height % 10 == 7};
    switch (change) {
    case PlaceChange::DELETE_KEY:
    case PlaceChange::SHOW_AGAIN:
        return !shared && !repeated;
    case PlaceChange::TEXT:
    case PlaceChange::REPEATED:
        // The older copy of the pair: Hide repeated texts decides the newer one first and keeps it.
        return height % 10 == 5;
    case PlaceChange::MUTE:
        return shared && !repeated;
    case PlaceChange::RULE:
        return height % 2 == 0 && !shared && !repeated;
    }
    return false;
}
} // namespace

/**
 * A change that shows rows again keeps the list where it was, in the table and in the cards, with and without
 * unconfirmed messages: the first row on the screen stays first, the row that was current stays current and is the
 * only one selected, and Down moves one row from it. Each change undoes a hide that made the row after the hidden one
 * current: Undo of a Delete and Show again in Hidden and muted put the message back where it was and read nothing
 * anew (no row goes meanwhile); Undo of a hidden text and of a mute, a lower minimum fee rate and Hide repeated texts
 * turned off read the list anew around the first row of the screen.
 */
void FextModerationTests::showingAgainKeepsThePlace()
{
    for (const fext::ListView shown : {fext::ListView::TABLE, fext::ListView::CARDS}) {
        for (const int unconfirmed : {0, 2}) {
            for (const PlaceChange change : {PlaceChange::DELETE_KEY, PlaceChange::SHOW_AGAIN, PlaceChange::TEXT, PlaceChange::MUTE,
                                             PlaceChange::RULE, PlaceChange::REPEATED}) {
                const QByteArray what{QStringLiteral("%1, %2 unconfirmed, change %3")
                                          .arg(shown == fext::ListView::CARDS ? QStringLiteral("cards") : QStringLiteral("table"))
                                          .arg(unconfirmed)
                                          .arg(int(change))
                                          .toUtf8()};
                ListsFixture l;
                FakeRecord& record{*l.f.record};
                AddPlaceRows(record, PLACE_ROWS);
                if (unconfirmed > 0) {
                    record.SetMempool(true);
                    record.PutUnconfirmed(Unconfirmed(700001, "unconfirmed one"));
                    record.PutUnconfirmed(Unconfirmed(700002, "unconfirmed two"));
                    record.PublishMempool();
                }
                l.attach();
                QVERIFY(l.f.settle());
                FextPage& page{*l.f.page};
                if (shown == fext::ListView::CARDS) {
                    page.showView(shown);
                    QVERIFY(l.f.settle());
                }
                QVERIFY(ActivatePage(page));
                FextMessageModel& model{l.f.model()};
                FextTableView& view{*page.shownView()};
                const auto height_at = [&](int row) { return row < 0 || model.anchorAt(row).unconfirmed ? -1 : model.anchorAt(row).key.height; };
                const auto row_of = [&](int32_t height) {
                    FextMessageModel::Anchor anchor;
                    anchor.key = {height, 0};
                    return model.rowOf(anchor);
                };
                const auto current = [&] { return height_at(view.currentIndex().row()); };
                const auto only_current_selected = [&] {
                    const QModelIndexList rows{view.selectionModel()->selectedRows()};
                    return rows.size() == 1 && rows[0].row() == view.currentIndex().row();
                };
                // The screen's last row about 100 rows above the newest message, its first row one that no change
                // hides, at a height that ends in 1, so that each change's row lies on the screen, at most five rows
                // below the first.
                const int screen{view.rowAt(view.viewport()->height() - 1) - view.rowAt(0) + 1};
                int32_t top{PLACE_ROWS - 100 - screen};
                while (top % 10 != 1 || top % 3 == 0) --top;
                view.scrollTo(model.index(row_of(top), FextMessageModel::MESSAGE_COLUMN), QAbstractItemView::PositionAtTop);
                QVERIFY(l.f.settle());
                QVERIFY2(height_at(view.rowAt(0)) == top, what.constData());
                view.setFocus();
                int32_t pick{top + 1};
                while (!HiddenBy(change, pick)) ++pick;
                QVERIFY2(pick <= top + 5 && pick + 2 < top + screen, what.constData());
                Choose(page, row_of(pick));

                // The hide: the row after the hidden one is current and selected, the first row stays.
                std::unique_ptr<FextSettingsDialog> settings;
                const auto open_settings = [&] {
                    page.openSettings();
                    settings.reset(page.findChild<FextSettingsDialog*>());
                    return settings != nullptr;
                };
                switch (change) {
                case PlaceChange::DELETE_KEY:
                case PlaceChange::SHOW_AGAIN:
                    QTest::keyClick(&view, Qt::Key_Delete);
                    break;
                case PlaceChange::TEXT:
                    Action(page, "hideTextAction")->trigger();
                    break;
                case PlaceChange::MUTE: {
                    MuteAnswer answer;
                    answer.mute = true;
                    answer.Arm();
                    Action(page, "muteAction")->trigger();
                    QVERIFY2(answer.seen, what.constData());
                    break;
                }
                case PlaceChange::RULE:
                    QVERIFY(open_settings());
                    settings->findChild<QDoubleSpinBox*>(QStringLiteral("minFeeRate"))->setValue(10.0);
                    break;
                case PlaceChange::REPEATED:
                    QVERIFY(open_settings());
                    settings->findChild<QCheckBox*>(QStringLiteral("hideRepeated"))->click();
                    break;
                }
                QVERIFY(l.f.settle());
                QVERIFY2(row_of(pick) == row_of(pick + 1), what.constData());
                QVERIFY2(height_at(view.rowAt(0)) == top, what.constData());
                QVERIFY2(current() == pick + 1, what.constData());
                QVERIFY2(only_current_selected(), what.constData());

                // The undoing: the hidden row is back, the first row and the current row as they were.
                QSignalSpy removed{&model, &QAbstractItemModel::rowsRemoved};
                switch (change) {
                case PlaceChange::DELETE_KEY:
                case PlaceChange::TEXT:
                case PlaceChange::MUTE:
                    QTest::mouseClick(page.statusLine()->undoButton(), Qt::LeftButton);
                    break;
                case PlaceChange::SHOW_AGAIN: {
                    page.openModeration();
                    std::unique_ptr<FextModerationDialog> dialog{page.findChild<FextModerationDialog*>()};
                    QVERIFY(dialog);
                    dialog->table(fext::ListKind::HIDDEN_MESSAGES)->selectRow(0);
                    QTest::mouseClick(dialog->showAgainButton(), Qt::LeftButton);
                    break;
                }
                case PlaceChange::RULE:
                    settings->findChild<QDoubleSpinBox*>(QStringLiteral("minFeeRate"))->setValue(0.0);
                    break;
                case PlaceChange::REPEATED:
                    settings->findChild<QCheckBox*>(QStringLiteral("hideRepeated"))->click();
                    break;
                }
                settings.reset();
                QVERIFY(l.f.settle());
                QVERIFY2(row_of(pick) + 1 == row_of(pick + 1), what.constData());
                QVERIFY2(height_at(view.rowAt(0)) == top, what.constData());
                QVERIFY2(current() == pick + 1, what.constData());
                QVERIFY2(only_current_selected(), what.constData());
                if (change == PlaceChange::DELETE_KEY || change == PlaceChange::SHOW_AGAIN) QVERIFY2(removed.isEmpty(), what.constData());
                QVERIFY(ActivatePage(page));
                view.setFocus();
                QTest::keyClick(&view, Qt::Key_Down);
                QVERIFY(l.f.settle());
                QVERIFY2(current() == pick + 2, what.constData());
                QVERIFY2(only_current_selected(), what.constData());
            }
        }
    }
}

//! At the newest end, with and without unconfirmed messages: Delete, Undo and Delete again hide first the chosen
//! message and then the one after it, which the first Delete made current and Undo left current.
void FextModerationTests::undoAtTheNewestEnd()
{
    for (const int unconfirmed : {0, 2}) {
        ListsFixture l;
        FakeRecord& record{*l.f.record};
        AddPlaceRows(record, PLACE_ROWS);
        if (unconfirmed > 0) {
            record.SetMempool(true);
            record.PutUnconfirmed(Unconfirmed(700001, "unconfirmed one"));
            record.PutUnconfirmed(Unconfirmed(700002, "unconfirmed two"));
            record.PublishMempool();
        }
        l.attach();
        QVERIFY(l.f.settle());
        FextPage& page{*l.f.page};
        QVERIFY(ActivatePage(page));
        FextMessageModel& model{l.f.model()};
        FextTableView& view{*page.shownView()};
        view.setFocus();
        const auto hidden = [&] {
            std::vector<uint256> txids;
            for (const fext::HiddenMessage& message : page.moderation()->messages()) txids.push_back(message.txid);
            return txids;
        };
        // The message of height 5990 (its transaction is number 5991), below the first row of the screen.
        FextMessageModel::Anchor anchor;
        anchor.key = {PLACE_ROWS - 10, 0};
        const int row{model.rowOf(anchor)};
        QVERIFY(row > view.rowAt(0));
        Choose(page, row);
        QTest::keyClick(&view, Qt::Key_Delete);
        QVERIFY(l.f.settle());
        QCOMPARE(hidden(), std::vector<uint256>{Txid(PLACE_ROWS - 9)});
        QTest::keyClick(&view, Qt::Key_Z, Qt::ControlModifier);
        QVERIFY(l.f.settle());
        QVERIFY(hidden().empty());
        QCOMPARE(view.currentIndex().row(), row + 1);
        QVERIFY(view.selectionModel()->isRowSelected(row + 1, QModelIndex()));
        QTest::keyClick(&view, Qt::Key_Delete);
        QVERIFY(l.f.settle());
        QCOMPARE(hidden(), std::vector<uint256>{Txid(PLACE_ROWS - 8)});
    }
}

/**
 * Two messages hidden apart near the newest end and put back at once, by Undo and by Show again in Hidden and muted,
 * with and without unconfirmed messages after them. The rows put back move the list's last rows past the number of
 * rows the list had, and those keep the choice too: the last row stays current, it and another selected row stay
 * selected, the rows put back come back unselected, and Up moves one row, with the newest end still on the screen.
 */
void FextModerationTests::shownAgainAmongTheLastRows()
{
    for (const int unconfirmed : {0, 2}) {
        for (const bool undo : {true, false}) {
            const QString what{QStringLiteral("%1 unconfirmed, %2").arg(unconfirmed).arg(undo ? QStringLiteral("Undo") : QStringLiteral("Show again"))};
            // The model's changes counted (declared before the page, which they outlive).
            int layouts{0};
            int changed_rows{0};
            ListsFixture l;
            FakeRecord& record{*l.f.record};
            AddPlaceRows(record, PLACE_ROWS);
            if (unconfirmed > 0) {
                record.SetMempool(true);
                record.PutUnconfirmed(Unconfirmed(700001, "unconfirmed one"));
                record.PutUnconfirmed(Unconfirmed(700002, "unconfirmed two"));
                record.PublishMempool();
            }
            l.attach();
            QVERIFY(l.f.settle());
            FextPage& page{*l.f.page};
            QVERIFY(ActivatePage(page));
            FextMessageModel& model{l.f.model()};
            FextTableView& view{*page.shownView()};
            const QScrollBar& bar{*view.verticalScrollBar()};
            // A row by its message: its height, or U and its place among the unconfirmed rows.
            const auto name = [&](int row) {
                if (row < 0) return QStringLiteral("none");
                const FextMessageModel::Anchor anchor{model.anchorAt(row)};
                return anchor.unconfirmed ? QStringLiteral("U%1").arg(anchor.unconfirmed_index) : QString::number(anchor.key.height);
            };
            const auto row_of = [&](int32_t height) {
                FextMessageModel::Anchor anchor;
                anchor.key = {height, 0};
                return model.rowOf(anchor);
            };
            const auto also_select = [&](int row) {
                view.selectionModel()->select(QItemSelection(model.index(row, 0), model.index(row, FextMessageModel::COLUMN_COUNT - 1)),
                                              QItemSelectionModel::Select);
            };
            const auto selected = [&] {
                std::vector<int> rows;
                for (const QModelIndex& index : view.selectionModel()->selectedRows()) rows.push_back(index.row());
                std::sort(rows.begin(), rows.end());
                QStringList names;
                for (const int row : rows) names << name(row);
                return names;
            };
            const auto state = [&] {
                return what + QStringLiteral(": current %1, selected %2").arg(name(view.currentIndex().row()), selected().join(QLatin1Char(',')));
            };

            // The messages of heights 5996 and 5998 hidden with Delete.
            view.setFocus();
            Choose(page, row_of(PLACE_ROWS - 2));
            also_select(row_of(PLACE_ROWS - 4));
            QTest::keyClick(&view, Qt::Key_Delete);
            QVERIFY(l.f.settle());
            QVERIFY2(page.moderation()->messages().size() == 2 && row_of(PLACE_ROWS - 4) == row_of(PLACE_ROWS - 3), qPrintable(what));
            // The last row chosen, and the message of height 5995 selected too.
            const QString last{name(model.rowCount() - 1)};
            Choose(page, model.rowCount() - 1);
            also_select(row_of(PLACE_ROWS - 5));
            const QStringList chosen{QString::number(PLACE_ROWS - 5), last};
            QVERIFY2(selected() == chosen, qPrintable(state()));

            // Put back in their places at once: one layout change, no row read anew.
            QObject::connect(&model, &QAbstractItemModel::layoutChanged, &view, [&] { ++layouts; });
            QObject::connect(&model, &QAbstractItemModel::rowsInserted, &view, [&] { ++changed_rows; });
            QObject::connect(&model, &QAbstractItemModel::rowsRemoved, &view, [&] { ++changed_rows; });
            if (undo) {
                QTest::keyClick(&view, Qt::Key_Z, Qt::ControlModifier);
            } else {
                page.openModeration();
                std::unique_ptr<FextModerationDialog> dialog{page.findChild<FextModerationDialog*>()};
                QVERIFY(dialog);
                dialog->table(fext::ListKind::HIDDEN_MESSAGES)->selectAll();
                QTest::mouseClick(dialog->showAgainButton(), Qt::LeftButton);
            }
            QVERIFY(l.f.settle());
            QVERIFY2(page.moderation()->messages().empty(), qPrintable(what));
            QVERIFY2(row_of(PLACE_ROWS - 4) + 1 == row_of(PLACE_ROWS - 3) && row_of(PLACE_ROWS - 2) + 1 == row_of(PLACE_ROWS - 1), qPrintable(what));
            QVERIFY2(layouts == 1 && changed_rows == 0, qPrintable(what));
            QVERIFY2(name(view.currentIndex().row()) == last && selected() == chosen, qPrintable(state()));

            // Up: the row above the last one, current and the only one selected; the screen did not move.
            const QString above{unconfirmed > 0 ? QStringLiteral("U0") : QString::number(PLACE_ROWS - 2)};
            QVERIFY(ActivatePage(page));
            view.setFocus();
            QTest::keyClick(&view, Qt::Key_Up);
            QVERIFY(l.f.settle());
            QVERIFY2(name(view.currentIndex().row()) == above && selected() == QStringList{above}, qPrintable(state()));
            QVERIFY2(bar.value() == bar.maximum(), qPrintable(what));
        }
    }
}

/**
 * Rows shown again come back unselected, but those that come back inside a selected range, between its first and its
 * last row, which come back selected: after a payer muted and unmuted (the list read anew) and after messages hidden
 * and shown again by their ids (put back in place). The current row stays current.
 */
void FextModerationTests::shownAgainInsideTheSelection()
{
    ListsFixture l;
    FakeRecord& record{*l.f.record};
    AddPlaceRows(record, 300);
    l.attach();
    QVERIFY(l.f.settle());
    FextPage& page{*l.f.page};
    FextMessageModel& model{l.f.model()};
    FextTableView& view{*page.shownView()};
    const auto row_of = [&](int32_t height) {
        FextMessageModel::Anchor anchor;
        anchor.key = {height, 0};
        return model.rowOf(anchor);
    };
    // The messages of heights 280 to 290 selected, 290 current.
    const auto choose_range = [&] {
        view.selectionModel()->select(QItemSelection(model.index(row_of(280), 0), model.index(row_of(290), FextMessageModel::COLUMN_COUNT - 1)),
                                      QItemSelectionModel::ClearAndSelect);
        view.selectionModel()->setCurrentIndex(model.index(row_of(290), FextMessageModel::MESSAGE_COLUMN), QItemSelectionModel::NoUpdate);
    };
    const auto selected_heights = [&] {
        std::vector<int32_t> heights;
        for (const QModelIndex& index : view.selectionModel()->selectedRows()) heights.push_back(model.anchorAt(index.row()).key.height);
        std::sort(heights.begin(), heights.end());
        return heights;
    };
    std::vector<int32_t> range;
    for (int32_t h = 280; h <= 290; ++h) range.push_back(h);
    choose_range();
    QCOMPARE(selected_heights(), range);

    // The payer of every third message, muted and unmuted: 279 and 291 come back unselected, 282 to 288 selected.
    const CScript payer{Brief(SHARED_PAYER, 0).paid_by};
    page.moderation()->mutePayer(payer);
    QVERIFY(l.f.settle());
    QCOMPARE(row_of(282), row_of(283));
    QCOMPARE(selected_heights(), (std::vector<int32_t>{280, 281, 283, 284, 286, 287, 289, 290}));
    page.moderation()->unmutePayers({payer});
    QVERIFY(l.f.settle());
    QCOMPARE(selected_heights(), range);
    QCOMPARE(model.anchorAt(view.currentIndex().row()).key.height, 290);

    // Three messages hidden by their ids, one outside the range, and shown again: put back where they were.
    page.moderation()->hideMessages({{Txid(279), 0, 278, 0}, {Txid(283), 0, 282, 0}, {Txid(285), 0, 284, 0}});
    QVERIFY(l.f.settle());
    QCOMPARE(selected_heights(), (std::vector<int32_t>{280, 281, 283, 285, 286, 287, 288, 289, 290}));
    QSignalSpy removed{&model, &QAbstractItemModel::rowsRemoved};
    page.moderation()->unhideMessages({{Txid(279), 0}, {Txid(283), 0}, {Txid(285), 0}});
    QVERIFY(l.f.settle());
    QVERIFY(removed.isEmpty());
    QVERIFY(row_of(278) >= 0 && row_of(282) >= 0 && row_of(284) >= 0);
    QCOMPARE(selected_heights(), range);
    QCOMPARE(model.anchorAt(view.currentIndex().row()).key.height, 290);
}

/**
 * A selection of separate ranges comes back whole after the list is read anew (a payer muted and unmuted): each range
 * is selected again, with the rows shown again inside it, and the rows between the ranges are not. A choice keeps the
 * first FextTableView::MAX_CHOICE_RANGES ranges in the list's order: of a selection of one range more, the last range
 * is not selected again.
 */
void FextModerationTests::everyRangeChosenAgain()
{
    ListsFixture l;
    FakeRecord& record{*l.f.record};
    AddPlaceRows(record, 1000);
    l.attach();
    QVERIFY(l.f.settle());
    FextPage& page{*l.f.page};
    FextMessageModel& model{l.f.model()};
    FextTableView& view{*page.shownView()};
    const auto row_of = [&](int32_t height) {
        FextMessageModel::Anchor anchor;
        anchor.key = {height, 0};
        return model.rowOf(anchor);
    };
    // Selects the rows of these heights, each a range of its own, unless it touches the one before.
    const auto select_heights = [&](const std::vector<int32_t>& heights) {
        QItemSelection selection;
        for (const int32_t height : heights) {
            selection.append(QItemSelectionRange(model.index(row_of(height), 0), model.index(row_of(height), FextMessageModel::COLUMN_COUNT - 1)));
        }
        view.selectionModel()->select(selection, QItemSelectionModel::ClearAndSelect);
    };
    const auto selected_heights = [&] {
        std::vector<int32_t> heights;
        for (const QModelIndex& index : view.selectionModel()->selectedRows()) heights.push_back(model.anchorAt(index.row()).key.height);
        std::sort(heights.begin(), heights.end());
        return heights;
    };
    const CScript payer{Brief(SHARED_PAYER, 0).paid_by};

    // Two ranges, 271 to 275 and 280 to 284 (284 current): the payer of every third message muted takes 273 and 282 out
    // of them, and 276 and 279 between them; unmuted, the list is read anew.
    const std::vector<int32_t> two_ranges{271, 272, 273, 274, 275, 280, 281, 282, 283, 284};
    select_heights(two_ranges);
    view.selectionModel()->setCurrentIndex(model.index(row_of(284), FextMessageModel::MESSAGE_COLUMN), QItemSelectionModel::NoUpdate);
    page.moderation()->mutePayer(payer);
    QVERIFY(l.f.settle());
    QCOMPARE(selected_heights(), (std::vector<int32_t>{271, 272, 274, 275, 280, 281, 283, 284}));
    page.moderation()->unmutePayers({payer});
    QVERIFY(l.f.settle());
    QVERIFY(row_of(276) + 1 == row_of(277) && row_of(279) + 1 == row_of(280));
    QCOMPARE(selected_heights(), two_ranges);
    QCOMPARE(model.anchorAt(view.currentIndex().row()).key.height, 284);

    // One range more than a choice keeps: the messages of heights 1, 4, 7, ..., each alone, as the mute leaves them.
    const size_t kept{FextTableView::MAX_CHOICE_RANGES};
    std::vector<int32_t> ranges;
    for (size_t i = 0; i <= kept; ++i) ranges.push_back(int32_t(1 + 3 * i));
    select_heights(ranges);
    page.moderation()->mutePayer(payer);
    QVERIFY(l.f.settle());
    QCOMPARE(selected_heights(), ranges);
    page.moderation()->unmutePayers({payer});
    QVERIFY(l.f.settle());
    QVERIFY(row_of(ranges.back()) >= 0);
    ranges.pop_back();
    QCOMPARE(selected_heights(), ranges);
}

namespace {
//! What comes between the list read anew and the scroll up to the chosen rows in choiceWaitsForItsRows.
enum class Meanwhile { NOTHING, USER_CHOOSES, CARDS_SHOWN };
} // namespace

/**
 * A list read anew around the newest end does not read rows far above the screen until the user scrolls there: the
 * current row and the selected rows among them are chosen again when they come, also those shown again between them,
 * and in the cards too when the user shows them meanwhile; but once the user has chosen another row meanwhile,
 * nothing of the old choice is chosen again.
 */
void FextModerationTests::choiceWaitsForItsRows()
{
    for (const Meanwhile meanwhile : {Meanwhile::NOTHING, Meanwhile::USER_CHOOSES, Meanwhile::CARDS_SHOWN}) {
        ListsFixture l;
        FakeRecord& record{*l.f.record};
        AddPlaceRows(record, PLACE_ROWS);
        l.attach();
        QVERIFY(l.f.settle());
        FextPage& page{*l.f.page};
        FextMessageModel& model{l.f.model()};
        FextTableView& view{*page.shownView()};
        QScrollBar& bar{*view.verticalScrollBar()};
        const auto height_at = [&](int row) { return row < 0 ? -1 : model.anchorAt(row).key.height; };
        const auto holds = [&](int32_t height) {
            FextMessageModel::Anchor anchor;
            anchor.key = {height, 0};
            return height_at(model.rowOf(anchor)) == height;
        };
        const auto row_of = [&](int32_t height) {
            FextMessageModel::Anchor anchor;
            anchor.key = {height, 0};
            return model.rowOf(anchor);
        };
        // The selected rows of the view shown (the table, or the cards once shown).
        const auto selected_heights = [&] {
            std::vector<int32_t> heights;
            for (const QModelIndex& index : page.shownView()->selectionModel()->selectedRows()) heights.push_back(height_at(index.row()));
            std::sort(heights.begin(), heights.end());
            return heights;
        };
        // The window grown up to the messages of heights 1501 to 1510, which are chosen (1504 current); then the newest
        // end on the screen.
        QVERIFY(WaitFor([&] {
            bar.setValue(0);
            return holds(1501) && model.settled();
        }));
        view.selectionModel()->select(QItemSelection(model.index(row_of(1501), 0), model.index(row_of(1510), FextMessageModel::COLUMN_COUNT - 1)),
                                      QItemSelectionModel::ClearAndSelect);
        view.selectionModel()->setCurrentIndex(model.index(row_of(1504), FextMessageModel::MESSAGE_COLUMN), QItemSelectionModel::NoUpdate);
        view.scrollToBottom();
        QVERIFY(l.f.settle());
        std::vector<int32_t> range;
        for (int32_t h = 1501; h <= 1510; ++h) range.push_back(h);
        QCOMPARE(selected_heights(), range);

        // A payer muted (1503, 1506 and 1509 go) and unmuted: the list is read anew from the newest end, and the rows
        // of the choice are not read.
        const CScript payer{Brief(SHARED_PAYER, 0).paid_by};
        page.moderation()->mutePayer(payer);
        QVERIFY(l.f.settle());
        page.moderation()->unmutePayers({payer});
        QVERIFY(l.f.settle());
        QVERIFY(!holds(1510));
        QVERIFY(selected_heights().empty());
        int32_t chosen{-1};
        if (meanwhile == Meanwhile::USER_CHOOSES) {
            chosen = height_at(model.rowCount() - 1);
            Choose(page, model.rowCount() - 1);
        } else if (meanwhile == Meanwhile::CARDS_SHOWN) {
            page.showView(fext::ListView::CARDS);
            QVERIFY(l.f.settle());
            QVERIFY(page.shownView() != &view);
        }
        // Up to them, in the view shown: the shown again 1503, 1506 and 1509 are selected too, not 1500 before the
        // range.
        FextTableView& shown{*page.shownView()};
        QVERIFY(WaitFor([&] {
            shown.verticalScrollBar()->setValue(0);
            return holds(1500) && model.settled();
        }));
        QVERIFY(l.f.settle());
        if (meanwhile == Meanwhile::USER_CHOOSES) {
            QCOMPARE(selected_heights(), std::vector<int32_t>{chosen});
            QCOMPARE(height_at(shown.currentIndex().row()), chosen);
        } else {
            QCOMPARE(selected_heights(), range);
            QCOMPARE(height_at(shown.currentIndex().row()), 1504);
        }
    }
}

/**
 * Rows hidden in many places at once go in one layout change of the list, not one removal per run of neighbouring rows
 * (each costs a pass over the window, in the model and in Qt's views): a rule that hides every other row, decided by
 * the loader, changes the layout once per result (a result that hides one row removes it); Delete of three rows apart,
 * and Undo, once each. The first row on the
 * screen, the current row and the selection are kept as a removal keeps them, a gap row still spans the table, every
 * row stays selected when every row was, and the table's columns are not taken for the user's (nothing is stored).
 */
void FextModerationTests::hidingInOnePass()
{
    ListsFixture l;
    FakeRecord& record{*l.f.record};
    AddPlaceRows(record, 300);
    // A gap of the index between heights 149 and 160: a gap row that spans every column.
    record.Show({{0, 149}, {160, 299}});
    l.attach();
    QVERIFY(l.f.settle());
    FextPage& page{*l.f.page};
    QVERIFY(ActivatePage(page));
    FextMessageModel& model{l.f.model()};
    FextTableView& view{*page.shownView()};
    const auto height_at = [&](int row) { return row < 0 ? -1 : model.anchorAt(row).key.height; };
    const auto row_of = [&](int32_t height) {
        FextMessageModel::Anchor anchor;
        anchor.key = {height, 0};
        return model.rowOf(anchor);
    };
    const auto selected_heights = [&] {
        std::vector<int32_t> heights;
        for (const QModelIndex& index : view.selectionModel()->selectedRows()) heights.push_back(height_at(index.row()));
        std::sort(heights.begin(), heights.end());
        return heights;
    };
    const auto gap_row = [&] {
        for (int row = 0; row < model.rowCount(); ++row) {
            if (model.kindAt(row) == FextMessageModel::RowKind::GAP) return row;
        }
        return -1;
    };
    // The screen's first row the message of height 141, the gap row on the screen; 161 to 169 selected, 165 current.
    view.scrollTo(model.index(row_of(141), FextMessageModel::MESSAGE_COLUMN), QAbstractItemView::PositionAtTop);
    QVERIFY(l.f.settle());
    view.selectionModel()->select(QItemSelection(model.index(row_of(161), 0), model.index(row_of(169), FextMessageModel::COLUMN_COUNT - 1)),
                                  QItemSelectionModel::ClearAndSelect);
    view.selectionModel()->setCurrentIndex(model.index(row_of(165), FextMessageModel::MESSAGE_COLUMN), QItemSelectionModel::NoUpdate);
    view.setFocus();
    QVERIFY(l.f.settle());
    QCOMPARE(height_at(view.rowAt(0)), 141);
    // The model's signals counted (QSignalSpy cannot hold layoutChanged's arguments without registering their types),
    // and the most rows one removal took out.
    int layouts{0};
    int removed{0};
    int inserted{0};
    int widest_removal{0};
    QObject::connect(&model, &QAbstractItemModel::layoutChanged, &view, [&] { ++layouts; });
    QObject::connect(&model, &QAbstractItemModel::rowsRemoved, &view, [&](const QModelIndex&, int first, int last) {
        ++removed;
        widest_removal = std::max(widest_removal, last - first + 1);
    });
    QObject::connect(&model, &QAbstractItemModel::rowsInserted, &view, [&] { ++inserted; });

    // A minimum fee rate that hides every row of an even height, which no two neighbouring rows have: the rows of the
    // screen first, then the rest, each result of the loader a layout change. How many results there are depends on
    // the machine: a slice of the loader ends after fext::SCAN_SLICE, so a busy machine may cut one short, and a result
    // that hides a single row takes it out as a removal of that row. So: at least one layout change, and no removal of
    // more than one row.
    page.openSettings();
    std::unique_ptr<FextSettingsDialog> settings{page.findChild<FextSettingsDialog*>()};
    QVERIFY(settings);
    settings->findChild<QDoubleSpinBox*>(QStringLiteral("minFeeRate"))->setValue(10.0);
    QVERIFY(l.f.settle());
    QVERIFY(layouts >= 1);
    QVERIFY(widest_removal <= 1);
    QCOMPARE(row_of(162), row_of(163));
    QCOMPARE(height_at(view.rowAt(0)), 141);
    QCOMPARE(height_at(view.currentIndex().row()), 165);
    QCOMPARE(selected_heights(), (std::vector<int32_t>{161, 163, 165, 167, 169}));
    QVERIFY(gap_row() >= 0);
    QCOMPARE(view.columnSpan(gap_row(), 0), int(FextMessageModel::COLUMN_COUNT));
    QCOMPARE(view.columnSpan(row_of(161), 0), 1);
    // Closed, so that the page's window takes Delete.
    settings.reset();

    // Delete of three rows apart (Ctrl and a click each), then Undo: one layout change each.
    QVERIFY(ActivatePage(page));
    view.setFocus();
    view.selectionModel()->select(QItemSelection(model.index(row_of(173), 0), model.index(row_of(173), FextMessageModel::COLUMN_COUNT - 1)),
                                  QItemSelectionModel::ClearAndSelect);
    for (const int32_t height : {177, 181}) {
        view.selectionModel()->select(QItemSelection(model.index(row_of(height), 0), model.index(row_of(height), FextMessageModel::COLUMN_COUNT - 1)),
                                      QItemSelectionModel::Select);
    }
    view.selectionModel()->setCurrentIndex(model.index(row_of(181), FextMessageModel::MESSAGE_COLUMN), QItemSelectionModel::NoUpdate);
    layouts = 0;
    removed = 0;
    QTest::keyClick(&view, Qt::Key_Delete);
    QVERIFY(l.f.settle());
    QCOMPARE(layouts, 1);
    QCOMPARE(removed, 0);
    QCOMPARE(page.moderation()->messages().size(), size_t{3});
    QCOMPARE(height_at(view.currentIndex().row()), 183);
    QCOMPARE(selected_heights(), std::vector<int32_t>{183});
    QCOMPARE(height_at(view.rowAt(0)), 141);
    layouts = 0;
    QTest::mouseClick(page.statusLine()->undoButton(), Qt::LeftButton);
    QVERIFY(l.f.settle());
    QCOMPARE(layouts, 1);
    QCOMPARE(inserted, 0);
    QVERIFY(row_of(173) != row_of(175) && row_of(177) != row_of(179) && row_of(181) != row_of(183));
    QCOMPARE(height_at(view.currentIndex().row()), 183);
    QCOMPARE(selected_heights(), std::vector<int32_t>{183});
    QCOMPARE(view.columnSpan(gap_row(), 0), int(FextMessageModel::COLUMN_COUNT));

    // Every row selected, the first row hidden with two others apart: every row that stays is still selected. They
    // are hidden by their ids, which the list has read, so they go in one layout change, however the loader's slices
    // fall.
    page.openSettings();
    settings.reset(page.findChild<FextSettingsDialog*>());
    QVERIFY(settings);
    settings->findChild<QDoubleSpinBox*>(QStringLiteral("minFeeRate"))->setValue(0.0);
    QVERIFY(l.f.settle());
    view.scrollToTop();
    QVERIFY(l.f.settle());
    view.selectionModel()->setCurrentIndex(model.index(row_of(1), FextMessageModel::MESSAGE_COLUMN), QItemSelectionModel::NoUpdate);
    view.selectAll();
    layouts = 0;
    removed = 0;
    page.moderation()->hideMessages({{Txid(1), 0, 0, 0}, {Txid(4), 0, 3, 0}, {Txid(7), 0, 6, 0}});
    QVERIFY(l.f.settle());
    QCOMPARE(layouts, 1);
    QCOMPARE(removed, 0);
    QCOMPARE(row_of(0), row_of(1));
    QCOMPARE(view.selectionModel()->selectedRows().size(), model.rowCount());
    settings.reset();

    // The columns as they were: switching to the cards stores no table of the user's.
    page.showView(fext::ListView::CARDS);
    QVERIFY(!QSettings().contains(QStringLiteral("fext/tableState")));
}

/**
 * Cells asked for before a hide and still on their way when it comes are asked for again with the new filter, whose
 * answers alone count: the rows on the screen show their messages, not placeholders.
 */
void FextModerationTests::cellsAskedAgainAfterAHide()
{
    // Declared before the page, whose loader may still read while it goes.
    std::atomic<bool> hold{true};
    std::atomic<bool> holding{false};
    ListsFixture l;
    FakeRecord& record{*l.f.record};
    AddPlaceRows(record, 300);
    l.attach();
    QVERIFY(l.f.settle());
    FextPage& page{*l.f.page};
    FextTableView& view{*page.shownView()};
    // The top of the list, whose cells were never read (a refresh reads those of the newest rows only), shown while
    // the reads are held: its cells are asked for and wait in the loader.
    record.BeforeRead([&](const opreturn::VisibilityRef&) {
        holding = true;
        while (hold) QThread::msleep(1);
    });
    view.scrollToTop();
    QVERIFY(WaitFor([&] { return holding.load(); }));
    // The newest message, which the list has read, hidden by its id meanwhile; then the reads go on.
    page.moderation()->hideMessages({{Txid(300), 0, 299, 0}});
    hold = false;
    QVERIFY(l.f.settle());
    record.BeforeRead(nullptr);
    QCOMPARE(page.moderation()->messages().size(), size_t{1});
    // AddPlaceRows' texts: no message above them is hidden, so the row is the height.
    const QStringList held{l.f.heldMessages()};
    const int first{view.rowAt(0)};
    const int last{view.rowAt(view.viewport()->height() - 1)};
    QVERIFY(first == 0 && last > first);
    for (int row = first; row <= last; ++row) {
        const bool repeated{row % 10 == 5 || row % 10 == 7};
        QCOMPARE(held.value(row), repeated ? QStringLiteral("a repeated text") : QStringLiteral("message %1").arg(row));
    }
}

//! "Hide messages with this text" hides every copy of the text, whatever letter case, white space, invisible or
//! direction characters a copy holds, confirmed or unconfirmed, also copies that come later; another text stays.
void FextModerationTests::hideTextCatchesLookAlikes()
{
    ListsFixture l;
    FakeRecord& record{*l.f.record};
    AddTexts(record, {"Buy cheap coins now", "something else",
                      "BUY  cheap\xE2\x80\x8B coins\xC2\xA0now",          // two spaces, a zero width space, a no-break space
                      "Bu\xC2\xAD" "y ch\xE2\x80\xAE" "eap co\xF3\xA0\x81\xA9ins now", // soft hyphen, override, tag
                      "Buy cheap coins later"});
    record.Show({{0, 4}});
    record.SetMempool(true);
    record.PutUnconfirmed(Unconfirmed(500, "buy CHEAP coins \xE2\x81\xA0now"));
    record.PublishMempool();
    l.attach();
    QVERIFY(l.f.settle());
    FextPage& page{*l.f.page};
    Choose(page, RowOf(l.f, QStringLiteral("Buy cheap coins now")));
    Action(page, "hideTextAction")->trigger();
    QCOMPARE(l.f.messages(), (QStringList{QStringLiteral("something else"), QStringLiteral("Buy cheap coins later")}));
    QCOMPARE(page.statusLine()->text(), QStringLiteral("Messages with this text are hidden on this computer."));
    // A copy that comes later.
    AddMessage(record, 5, 0, "buycheapcoinsnow", 6);
    record.Show({{0, 5}});
    record.Notify(Change(RecordChange::ROWS_ADDED | RecordChange::STATUS, {5, 5}));
    QVERIFY(l.f.settle());
    QCOMPARE(l.f.messages().size(), 2);
    // The list keeps the start of the text, which the dialog shows through the display rules.
    QCOMPARE(page.moderation()->texts().size(), size_t{1});
    QCOMPARE(page.moderation()->texts()[0].sample, std::string{"Buy cheap coins now"});
}

//! The mute dialog: the question in one plain label, the address in a plain label of its own, Cancel the default.
//! Cancel mutes nothing; Mute hides every message of the payer, also later ones.
void FextModerationTests::muteDialogPlain()
{
    ListsFixture l;
    FakeRecord& record{*l.f.record};
    for (int32_t h = 0; h < 6; ++h) {
        opreturn::TxBrief tx{Brief(uint32_t(h + 1), 1700000000 + uint32_t(h))};
        // Heights 1, 3 and 5 are paid by one payer.
        if (h % 2 == 1) tx.paid_by = Brief(777, 0).paid_by;
        record.AddRow({h, 0}, Script(strprintf("message %d", h)), tx);
    }
    record.Show({{0, 5}});
    l.attach();
    QVERIFY(l.f.settle());
    FextPage& page{*l.f.page};
    Choose(page, RowOf(l.f, QStringLiteral("message 3")));
    CTxDestination destination;
    QVERIFY(ExtractDestination(Brief(777, 0).paid_by, destination));
    const QString address{QString::fromStdString(EncodeDestination(destination))};

    MuteAnswer cancel;
    cancel.Arm();
    Action(page, "muteAction")->trigger();
    QVERIFY(cancel.seen);
    QVERIFY(cancel.plain);
    QVERIFY(cancel.cancel_default);
    QCOMPARE(cancel.address, address);
    QVERIFY(!cancel.question.contains(address));
    QCOMPARE(cancel.question, QStringLiteral("Mute this payer? Every message that a coin of this address pays for will be hidden, on this computer only. "
                                             "You can unmute it in Hidden and muted."));
    QCOMPARE(l.f.messages().size(), 6);
    QVERIFY(page.moderation()->payers().empty());

    MuteAnswer mute;
    mute.mute = true;
    mute.Arm();
    Action(page, "muteAction")->trigger();
    QVERIFY(mute.seen);
    QCOMPARE(l.f.messages(), (QStringList{QStringLiteral("message 0"), QStringLiteral("message 2"), QStringLiteral("message 4")}));
    QCOMPARE(page.statusLine()->text(), QStringLiteral("The payer is muted on this computer."));
    opreturn::TxBrief later{Brief(900, 1700000006)};
    later.paid_by = Brief(777, 0).paid_by;
    record.AddRow({6, 0}, Script("message 6"), later);
    record.Show({{0, 6}});
    record.Notify(Change(RecordChange::ROWS_ADDED | RecordChange::STATUS, {6, 6}));
    QCOMPARE(l.f.messages().size(), 3);
}

/**
 * The index shows the messages of a new block a moment before it has looked up who paid for them. While a payer is
 * muted, such a message neither shows nor counts as new until then: one that the muted payer paid for never does, and
 * any other one does once, with its text, when its payer is known. The rule holds back also the messages that the list
 * showed when the payer was muted, while it does not know who paid for them.
 */
void FextModerationTests::mutedPayerNeverShows()
{
    ListsFixture l;
    FakeRecord& record{*l.f.record};
    const CScript muted{Brief(777, 0).paid_by};
    // A block with a message of the payer to be muted and one of another payer.
    const auto put_block = [&](int32_t height, bool coins_known) {
        const uint32_t time{1700000000 + uint32_t(height)};
        opreturn::TxBrief spam{Brief(uint32_t(10 * height + 1), time)};
        spam.paid_by = muted;
        const opreturn::TxBrief other{Brief(uint32_t(10 * height + 2), time)};
        record.AddRow({height, 0}, Script(strprintf("spam %d", height)), coins_known ? spam : CoinsToCome(spam));
        record.AddRow({height, 1}, Script(strprintf("message %d", height)), coins_known ? other : CoinsToCome(other));
        record.Show({{0, height}});
    };
    const auto notify_block = [&](int32_t height) {
        record.Notify(Change(RecordChange::ROWS_ADDED | RecordChange::STATUS, {height, height}));
    };
    put_block(0, false);
    l.attach();
    QCOMPARE(l.f.messages(), (QStringList{"spam 0", "message 0"}));
    FextPage& page{*l.f.page};
    QVERIFY(page.moderation()->mutePayer(muted) == FextModeration::Change::DONE);
    QCOMPARE(l.f.messages(), QStringList{});
    put_block(0, true);

    // From here on, no signal of the model may leave it with the muted payer's text, or with a row without its text.
    QObject context;
    QStringList held;
    const auto note = [&] { held << l.f.heldMessages(); };
    QObject::connect(&l.f.model(), &QAbstractItemModel::rowsInserted, &context, note);
    QObject::connect(&l.f.model(), &QAbstractItemModel::dataChanged, &context, note);
    NotifyCoinsFound(record, {0, 0});
    QCOMPARE(l.f.messages(), QStringList{"message 0"});
    put_block(1, false);
    notify_block(1);
    QCOMPARE(l.f.messages(), QStringList{"message 0"});
    put_block(1, true);
    NotifyCoinsFound(record, {1, 1});
    QCOMPARE(l.f.messages(), (QStringList{"message 0", "message 1"}));

    // The count of new messages, while the tab does not show.
    int count{0};
    QObject::connect(&page, &FextPage::unreadChanged, &context, [&](int n, bool) { count = n; });
    page.hide();
    QVERIFY(l.f.model().unread().counting());
    put_block(2, false);
    notify_block(2);
    QVERIFY(l.f.settle());
    QCOMPARE(count, 0);
    put_block(2, true);
    NotifyCoinsFound(record, {2, 2});
    QVERIFY(l.f.settle());
    QCOMPARE(count, 1);
    // Neither the messages counted nor those seen before the tab was left count when their heights are read again.
    NotifyCoinsFound(record, {0, 2});
    QVERIFY(l.f.settle());
    QCOMPARE(count, 1);
    // A block whose payers are known when the list reads it.
    put_block(3, true);
    notify_block(3);
    QVERIFY(l.f.settle());
    QCOMPARE(count, 2);
    page.show();
    QCOMPARE(l.f.messages(), (QStringList{"message 0", "message 1", "message 2", "message 3"}));
    QVERIFY(held.contains(QStringLiteral("message 3")));
    QVERIFY2(held.filter(QStringLiteral("spam")).isEmpty(), "the list held a message of the muted payer");
    QVERIFY2(!held.contains(QString(QChar(0x2026))), "the list held a row without its text");
}

/**
 * While a payer is muted, an unconfirmed message whose payer is known passes to the confirmed rows without going
 * missing or showing twice: until the index has looked up the coins of the new block's rows, the list goes by what
 * the list of unconfirmed outputs knew of the transaction. A message whose payer that list did not know either waits
 * for the index, and the muted payer's shows in neither place.
 */
void FextModerationTests::handOverWhileAPayerIsMuted()
{
    ListsFixture l;
    FakeRecord& record{*l.f.record};
    const CScript muted{Brief(777, 0).paid_by};
    AddTexts(record, {"before"});
    record.Show({{0, 0}});
    record.SetMempool(true);
    l.attach();
    QVERIFY(l.f.settle());
    QVERIFY(l.f.page->moderation()->mutePayer(muted) == FextModeration::Change::DONE);
    const auto arrive = [&](uint32_t txid_n, const std::string& text, bool coins_known, bool of_muted = false) {
        opreturn::MempoolEntry entry{Unconfirmed(txid_n, text)};
        if (coins_known) entry.tx = Brief(txid_n, 0);
        if (coins_known && of_muted) entry.tx.paid_by = muted;
        record.PutUnconfirmed(entry);
        record.PublishMempool();
    };
    arrive(500, "from another payer", false);
    arrive(501, "spam", false);
    arrive(502, "looked up late", false);
    QCOMPARE(l.f.messages(), QStringList{"before"});
    arrive(500, "from another payer", true);
    arrive(501, "spam", true, true);
    QCOMPARE(l.f.messages(), (QStringList{"before", "from another payer"}));
    QCOMPARE(l.f.kinds(), QStringLiteral("MU"));

    // The index writes the block; the list of unconfirmed outputs still holds the transactions, then lets them go.
    opreturn::TxBrief spam{Brief(501, 1700000001)};
    spam.paid_by = muted;
    record.AddRow({1, 0}, Script("from another payer"), CoinsToCome(Brief(500, 1700000001)));
    record.AddRow({1, 1}, Script("spam"), CoinsToCome(spam));
    record.AddRow({1, 2}, Script("looked up late"), CoinsToCome(Brief(502, 1700000001)));
    record.Show({{0, 1}});
    record.Notify(Change(RecordChange::ROWS_ADDED | RecordChange::STATUS, {1, 1}));
    QCOMPARE(l.f.messages(), (QStringList{"before", "from another payer"}));
    QCOMPARE(l.f.kinds(), QStringLiteral("MM"));
    for (const uint32_t txid_n : {500, 501, 502}) record.RemoveUnconfirmed(Txid(txid_n), MempoolRemovalReason::CONFIRMED, FakeRecord::BlockHash(1));
    record.PublishMempool();
    QCOMPARE(l.f.messages(), (QStringList{"before", "from another payer"}));
    record.AddRow({1, 0}, Script("from another payer"), Brief(500, 1700000001));
    record.AddRow({1, 1}, Script("spam"), spam);
    record.AddRow({1, 2}, Script("looked up late"), Brief(502, 1700000001));
    NotifyCoinsFound(record, {1, 1});
    QCOMPARE(l.f.messages(), (QStringList{"before", "from another payer", "looked up late"}));
    QCOMPARE(l.f.kinds(), QStringLiteral("MMM"));

    // The transaction leaves the list of unconfirmed outputs before the tab hears of its block.
    arrive(510, "gone at once", true);
    QCOMPARE(l.f.messages(), (QStringList{"before", "from another payer", "looked up late", "gone at once"}));
    QCOMPARE(l.f.kinds(), QStringLiteral("MMMU"));
    record.AddRow({2, 0}, Script("gone at once"), CoinsToCome(Brief(510, 1700000002)));
    record.Show({{0, 2}});
    record.RemoveUnconfirmed(Txid(510), MempoolRemovalReason::CONFIRMED, FakeRecord::BlockHash(2));
    record.PublishMempool();
    QCOMPARE(l.f.messages(), (QStringList{"before", "from another payer", "looked up late", "gone at once"}));
    QCOMPARE(l.f.kinds(), QStringLiteral("MMMM"));
}

//! "Hide messages that paid a fee rate below" holds the messages of a new block back until the index knows what they
//! paid, and then shows those that paid enough and those whose fee cannot be known.
void FextModerationTests::feeRateWaitsForTheFee()
{
    QSettings().setValue(QStringLiteral("fext/minFeeRate"), 10000);
    ListsFixture l;
    FakeRecord& record{*l.f.record};
    opreturn::TxBrief rich{Brief(1, 1700000000)};
    rich.fee = 10000;
    const opreturn::TxBrief cheap{Brief(2, 1700000001)};
    rich.block_time = cheap.block_time;
    opreturn::TxBrief unknown{Brief(3, 1700000001)};
    unknown.paid_by_kind = opreturn::PaidByKind::UNAVAILABLE;
    unknown.paid_by.clear();
    unknown.fee = -1;
    const auto put_block = [&](bool coins_known) {
        record.AddRow({1, 0}, Script("cheap"), coins_known ? cheap : CoinsToCome(cheap));
        record.AddRow({1, 1}, Script("rich"), coins_known ? rich : CoinsToCome(rich));
        record.AddRow({1, 2}, Script("fee not known"), coins_known ? unknown : CoinsToCome(unknown));
    };
    record.Show({{0, 0}});
    l.attach();
    QVERIFY(l.f.settle());
    put_block(false);
    record.Show({{0, 1}});
    record.Notify(Change(RecordChange::ROWS_ADDED | RecordChange::STATUS, {1, 1}));
    QCOMPARE(l.f.messages(), QStringList{});
    put_block(true);
    NotifyCoinsFound(record, {1, 1});
    QCOMPARE(l.f.messages(), (QStringList{"rich", "fee not known"}));
}

/**
 * The row menu's "Hide this message" hides the rows the menu is opened on, as Delete hides the rows chosen: the row
 * under the pointer, or every selected row when it is opened on one of them, asking first when there are more than
 * ten. It hides the rows it was opened on also when the list changes under the open menu, and is not enabled on a
 * gap row.
 */
void FextModerationTests::rowMenuHides()
{
    ListsFixture l;
    FakeRecord& record{*l.f.record};
    AddMessageRun(record, 0, 14);
    AddMessageRun(record, 20, 29);
    record.Show({{0, 14}, {20, 29}});
    l.attach();
    QVERIFY(l.f.settle());
    FextPage& page{*l.f.page};
    FextMessageActions& actions{*page.messageActions()};
    QAction* const hide{Action(page, "rowHideAction")};
    QVERIFY(hide);
    // A group of its own in the row menu, after the copy actions and before Export….
    QStringList entries;
    for (const QAction* const action : actions.rowMenu()->actions()) entries << (action->isSeparator() ? QStringLiteral("-") : action->text());
    QCOMPARE(QStringList(entries.mid(entries.indexOf(QStringLiteral("Copy block height")))),
             (QStringList{QStringLiteral("Copy block height"), QStringLiteral("-"), QStringLiteral("Hide this message"),
                          QStringLiteral("Hide messages with this text"), QStringLiteral("Mute this payer…"), QStringLiteral("-"),
                          QStringLiteral("Export…")}));
    QCOMPARE(l.f.kinds(), QString(15, QLatin1Char('M')) + QStringLiteral("G") + QString(10, QLatin1Char('M')));
    actions.prepareRowMenu(15);
    QVERIFY(!hide->isEnabled());

    // The row under the pointer, not the current row, which is another one, selected alone.
    Choose(page, RowOf(l.f, QStringLiteral("message 3")));
    actions.prepareRowMenu(RowOf(l.f, QStringLiteral("message 5")));
    QVERIFY(hide->isEnabled());
    QCOMPARE(hide->text(), QStringLiteral("Hide this message"));
    hide->trigger();
    QVERIFY(l.f.settle());
    QCOMPARE(RowOf(l.f, QStringLiteral("message 5")), -1);
    QVERIFY(RowOf(l.f, QStringLiteral("message 3")) >= 0);
    QCOMPARE(page.statusLine()->text(), QStringLiteral("The message is hidden on this computer."));
    QVERIFY(Contents(l.file("hidden-messages")).contains(Txid(6).GetHex().c_str()));

    // Opened on one of the selected rows: every selected message (the gap row among them is none), after the question.
    FextTableView& view{*page.shownView()};
    view.selectionModel()->select(QItemSelection(view.model()->index(RowOf(l.f, QStringLiteral("message 8")), 0),
                                                 view.model()->index(RowOf(l.f, QStringLiteral("message 24")), FextMessageModel::COLUMN_COUNT - 1)),
                                  QItemSelectionModel::ClearAndSelect | QItemSelectionModel::Rows);
    actions.prepareRowMenu(RowOf(l.f, QStringLiteral("message 20")));
    QCOMPARE(hide->text(), QStringLiteral("Hide the selected messages"));
    const QStringList question{QStringLiteral("Hide 12 messages? They are only not shown, on this computer: Hidden and muted shows them again.")};
    {
        MessageBoxAnswerer cancel{QString{}};
        hide->trigger();
        QVERIFY(l.f.settle());
        QCOMPARE(cancel.texts, question);
    }
    QCOMPARE(page.moderation()->messages().size(), size_t{1});
    {
        MessageBoxAnswerer yes{QStringLiteral("Hide")};
        hide->trigger();
        QVERIFY(l.f.settle());
        QCOMPARE(yes.texts, question);
    }
    QCOMPARE(page.moderation()->messages().size(), size_t{13});
    QCOMPARE(page.statusLine()->text(), QStringLiteral("12 messages are hidden on this computer."));
    QCOMPARE(l.f.kinds(), QStringLiteral("MMMMMMMGMMMMM"));

    // The menu is opened on "message 27"; then a block replaced below the menu's row takes a row out of the list, and
    // the rows after it move up. The menu still hides "message 27".
    Choose(page, RowOf(l.f, QStringLiteral("message 27")));
    actions.prepareRowMenu(RowOf(l.f, QStringLiteral("message 27")));
    record.RaiseRemovals();
    record.EraseRows({25, 25});
    record.Show({{0, 14}, {20, 29}});
    record.Notify(Change(RecordChange::ROWS_REMOVED | RecordChange::ROWS_ADDED, {25, 25}, {25, 25}));
    QVERIFY(l.f.settle());
    QCOMPARE(RowOf(l.f, QStringLiteral("message 25")), -1);
    hide->trigger();
    QVERIFY(l.f.settle());
    QCOMPARE(RowOf(l.f, QStringLiteral("message 27")), -1);
    QVERIFY(RowOf(l.f, QStringLiteral("message 26")) >= 0);
    QVERIFY(RowOf(l.f, QStringLiteral("message 28")) >= 0);
}

/**
 * The row menu's "Hide messages with this text" hides every copy of the text of the row it is opened on, as the More
 * menu's entry does for the current row; it is not enabled on a gap row, nor on a message with nothing visible (whose
 * message itself can be hidden).
 */
void FextModerationTests::rowMenuHidesTheText()
{
    ListsFixture l;
    FakeRecord& record{*l.f.record};
    AddTexts(record, {"Buy cheap coins now", "something else", "BUY  cheap\xE2\x80\x8B coins\xC2\xA0now", "   ", "another text"});
    AddMessage(record, 9, 0, "after a gap", 10);
    record.Show({{0, 4}, {9, 9}});
    l.attach();
    QVERIFY(l.f.settle());
    FextPage& page{*l.f.page};
    FextMessageActions& actions{*page.messageActions()};
    QAction* const hide_text{Action(page, "rowHideTextAction")};
    QVERIFY(hide_text);
    QCOMPARE(l.f.kinds(), QStringLiteral("MMMMMGM"));
    actions.prepareRowMenu(5);
    QVERIFY(!hide_text->isEnabled());
    actions.prepareRowMenu(3);
    QVERIFY(!hide_text->isEnabled());
    QVERIFY(Action(page, "rowHideAction")->isEnabled());

    // The text of the row under the pointer, not of the current row.
    Choose(page, RowOf(l.f, QStringLiteral("another text")));
    actions.prepareRowMenu(RowOf(l.f, QStringLiteral("Buy cheap coins now")));
    QVERIFY(hide_text->isEnabled());
    hide_text->trigger();
    QVERIFY(l.f.settle());
    QCOMPARE(RowOf(l.f, QStringLiteral("Buy cheap coins now")), -1);
    QVERIFY(l.f.messages().filter(QStringLiteral("cheap"), Qt::CaseInsensitive).isEmpty());
    QVERIFY(RowOf(l.f, QStringLiteral("something else")) >= 0);
    QVERIFY(RowOf(l.f, QStringLiteral("another text")) >= 0);
    QCOMPARE(page.statusLine()->text(), QStringLiteral("Messages with this text are hidden on this computer."));
    QCOMPARE(page.moderation()->texts().size(), size_t{1});
    QCOMPARE(page.moderation()->texts()[0].sample, std::string{"Buy cheap coins now"});
}

/**
 * The row menu's "Mute this payer…" asks with the mute dialog, as the More menu's entry does, and mutes the payer of
 * the row it is opened on; it is not enabled for a payer whose script has no address, nor on a gap row.
 */
void FextModerationTests::rowMenuMutesThePayer()
{
    ListsFixture l;
    FakeRecord& record{*l.f.record};
    for (int32_t h = 0; h < 6; ++h) {
        opreturn::TxBrief tx{Brief(uint32_t(h + 1), 1700000000 + uint32_t(h))};
        // Heights 1, 3 and 5 are paid by one payer, height 4 by a script without an address.
        if (h % 2 == 1) tx.paid_by = Brief(777, 0).paid_by;
        if (h == 4) tx.paid_by = CScript() << OP_TRUE;
        record.AddRow({h, 0}, Script(strprintf("message %d", h)), tx);
    }
    AddMessage(record, 9, 0, "after a gap", 10);
    record.Show({{0, 5}, {9, 9}});
    l.attach();
    QVERIFY(l.f.settle());
    FextPage& page{*l.f.page};
    FextMessageActions& actions{*page.messageActions()};
    QAction* const mute{Action(page, "rowMuteAction")};
    QVERIFY(mute);
    QCOMPARE(l.f.kinds(), QStringLiteral("MMMMMMGM"));
    actions.prepareRowMenu(6);
    QVERIFY(!mute->isEnabled());
    actions.prepareRowMenu(RowOf(l.f, QStringLiteral("message 4")));
    QVERIFY(!mute->isEnabled());
    QVERIFY(Action(page, "rowHideAction")->isEnabled());

    // The payer of the row under the pointer, not of the current row; the dialog asks first, and Cancel mutes nothing.
    Choose(page, RowOf(l.f, QStringLiteral("message 0")));
    actions.prepareRowMenu(RowOf(l.f, QStringLiteral("message 3")));
    QVERIFY(mute->isEnabled());
    CTxDestination destination;
    QVERIFY(ExtractDestination(Brief(777, 0).paid_by, destination));
    const QString address{QString::fromStdString(EncodeDestination(destination))};
    MuteAnswer cancel;
    cancel.Arm();
    mute->trigger();
    QVERIFY(cancel.seen);
    QVERIFY(cancel.plain);
    QVERIFY(cancel.cancel_default);
    QCOMPARE(cancel.address, address);
    QVERIFY(page.moderation()->payers().empty());
    QCOMPARE(l.f.messages().size(), 8);

    MuteAnswer yes;
    yes.mute = true;
    yes.Arm();
    mute->trigger();
    QVERIFY(yes.seen);
    QCOMPARE(yes.address, address);
    QVERIFY(l.f.settle());
    for (const char* text : {"message 1", "message 3", "message 5"}) QCOMPARE(RowOf(l.f, QString::fromLatin1(text)), -1);
    for (const char* text : {"message 0", "message 2", "message 4"}) QVERIFY(RowOf(l.f, QString::fromLatin1(text)) >= 0);
    QCOMPARE(page.statusLine()->text(), QStringLiteral("The payer is muted on this computer."));
}

//! With "Hide repeated texts" on, the first copy the list reads (the newest) is shown and stays shown when older
//! copies are read later and when newer copies arrive; the others are hidden. Off, every copy shows again.
void FextModerationTests::repeatedTextsStable()
{
    ListsFixture l;
    FakeRecord& record{*l.f.record};
    // A copy of the text at every tenth height of a history longer than the list's first read.
    for (int32_t h = 0; h < 6000; ++h) AddMessage(record, h, 0, h % 10 == 0 ? std::string{"same spam"} : strprintf("message %d", h), uint32_t(h + 1));
    record.Show({{0, 5999}});
    l.attach();
    QVERIFY(l.f.settle());
    FextPage& page{*l.f.page};
    QSettings().setValue(QStringLiteral("fext/hideRepeated"), false);
    page.openSettings();
    FextSettingsDialog* const settings{page.findChild<FextSettingsDialog*>()};
    QCheckBox* const repeated{settings->findChild<QCheckBox*>(QStringLiteral("hideRepeated"))};
    repeated->click();
    QVERIFY(QSettings().value(QStringLiteral("fext/hideRepeated")).toBool());
    QVERIFY(l.f.settle());
    FextMessageModel& model{l.f.model()};
    // The newest copy, at 5990, is the one shown. Every height has one message, and the copies are those of the
    // heights a multiple of ten: the keys tell them, whatever cells the list has read.
    const auto shown_copies = [&] {
        std::vector<RowKey> keys;
        for (int row = 0; row < model.rowCount(); ++row) {
            const RowKey key{model.anchorAt(row).key};
            if (model.kindAt(row) == FextMessageModel::RowKind::MESSAGE && key.height % 10 == 0) keys.push_back(key);
        }
        return keys;
    };
    l.f.messages();
    QCOMPARE(shown_copies().size(), size_t{1});
    QVERIFY(shown_copies()[0] == (RowKey{5990, 0}));
    // The whole history read, older copies with it: still that one.
    QVERIFY(WaitFor([&] {
        page.shownView()->scrollToTop();
        return model.progress().oldest_end && model.settled();
    }, 60000));
    l.f.messages();
    QCOMPARE(shown_copies().size(), size_t{1});
    QVERIFY(shown_copies()[0] == (RowKey{5990, 0}));
    // A newer copy arrives: hidden, the one shown stays.
    AddMessage(record, 6000, 0, "same spam", 6001);
    record.Show({{0, 6000}});
    record.Notify(Change(RecordChange::ROWS_ADDED | RecordChange::STATUS, {6000, 6000}));
    QVERIFY(l.f.settle());
    l.f.messages();
    QCOMPARE(shown_copies().size(), size_t{1});
    QVERIFY(shown_copies()[0] == (RowKey{5990, 0}));
    // The list read anew (another message hidden): the copy it decides again is the one it showed.
    Choose(page, RowOf(l.f, QStringLiteral("message 5999")));
    Action(page, "hideAction")->trigger();
    QVERIFY(l.f.settle());
    page.shownView()->scrollToBottom();
    l.f.messages();
    QCOMPARE(shown_copies().size(), size_t{1});
    QVERIFY(shown_copies()[0] == (RowKey{5990, 0}));
    // Off: every copy the list holds shows again.
    repeated->click();
    QVERIFY(l.f.settle());
    l.f.messages();
    QVERIFY(shown_copies().size() > 1);
    delete settings;
}

//! With "Hide repeated texts" and "Show only messages of plain ASCII text" both on, a copy of a text that is not
//! plain ASCII and that the list reads first is not the copy that counts: the list never shows it, so the plain copy
//! read after it is shown. A zero width space is enough to make such a copy, and anyone can write one after another
//! person's message. The same holds for an unconfirmed copy, which the list reads before every confirmed message.
void FextModerationTests::repeatedTextKeepsACopy()
{
    const QStringList plain{QStringLiteral("the same words"), QStringLiteral("something else"), QStringLiteral("other words")};
    {
        // Both rules are on when the program starts. The newer copy (height 2) has a zero width space.
        QSettings().setValue(QStringLiteral("fext/asciiOnly"), true);
        QSettings().setValue(QStringLiteral("fext/hideRepeated"), true);
        ListsFixture l;
        AddTexts(*l.f.record, {"the same words", "something else", "The same\xE2\x80\x8B words", "other words"});
        l.f.record->Show({{0, 3}});
        l.attach();
        QVERIFY(l.f.settle());
        QCOMPARE(l.f.messages(), plain);
        // The plain copy stays the one shown when "ASCII only" no longer hides the other: a row shown never goes.
        FextPage& page{*l.f.page};
        page.openSettings();
        FextSettingsDialog* const settings{page.findChild<FextSettingsDialog*>()};
        settings->findChild<QCheckBox*>(QStringLiteral("asciiOnly"))->click();
        delete settings;
        QVERIFY(!QSettings().value(QStringLiteral("fext/asciiOnly")).toBool());
        QCOMPARE(l.f.messages(), plain);
    }
    {
        // "ASCII only" is on, and an unconfirmed copy of a confirmed message has a zero width space. Then "Hide
        // repeated texts" is switched on: the list reads the unconfirmed messages first.
        QSettings().setValue(QStringLiteral("fext/asciiOnly"), true);
        QSettings().setValue(QStringLiteral("fext/hideRepeated"), false);
        ListsFixture l;
        FakeRecord& record{*l.f.record};
        AddTexts(record, {"the same words", "something else", "other words"});
        record.Show({{0, 2}});
        record.SetMempool(true);
        record.PutUnconfirmed(Unconfirmed(500, "Other\xE2\x80\x8B words"));
        record.PublishMempool();
        l.attach();
        QVERIFY(l.f.settle());
        QCOMPARE(l.f.messages(), plain);
        FextPage& page{*l.f.page};
        page.openSettings();
        FextSettingsDialog* const settings{page.findChild<FextSettingsDialog*>()};
        settings->findChild<QCheckBox*>(QStringLiteral("hideRepeated"))->click();
        delete settings;
        QVERIFY(QSettings().value(QStringLiteral("fext/hideRepeated")).toBool());
        QVERIFY(l.f.settle());
        QCOMPARE(l.f.messages(), plain);
    }
}

//! "Hidden and muted" lists each list, newest first, and shows any entry again: the list behind follows at once.
void FextModerationTests::everythingShownAgain()
{
    ListsFixture l;
    FakeRecord& record{*l.f.record};
    for (int32_t h = 0; h < 6; ++h) {
        opreturn::TxBrief tx{Brief(uint32_t(h + 1), 1700000000 + uint32_t(h))};
        if (h == 5) tx.paid_by = Brief(777, 0).paid_by;
        record.AddRow({h, 0}, Script(h == 4 ? std::string{"a text to hide"} : strprintf("message %d", h)), tx);
    }
    record.Show({{0, 5}});
    l.attach();
    QVERIFY(l.f.settle());
    FextPage& page{*l.f.page};
    Choose(page, RowOf(l.f, QStringLiteral("message 1")));
    Action(page, "hideAction")->trigger();
    Choose(page, RowOf(l.f, QStringLiteral("message 2")));
    Action(page, "hideAction")->trigger();
    Choose(page, RowOf(l.f, QStringLiteral("a text to hide")));
    Action(page, "hideTextAction")->trigger();
    MuteAnswer mute;
    mute.mute = true;
    mute.Arm();
    Choose(page, RowOf(l.f, QStringLiteral("message 5")));
    Action(page, "muteAction")->trigger();
    QCOMPARE(l.f.messages(), (QStringList{QStringLiteral("message 0"), QStringLiteral("message 3")}));

    Action(page, "moderationAction")->trigger();
    FextModerationDialog* const dialog{page.findChild<FextModerationDialog*>()};
    QVERIFY(dialog && dialog->isVisible());
    QCOMPARE(dialog->windowTitle(), QStringLiteral("Hidden and muted"));
    QCOMPARE(dialog->tabs()->tabText(0), QStringLiteral("Messages (2)"));
    QCOMPARE(dialog->tabs()->tabText(1), QStringLiteral("Payers (1)"));
    QCOMPARE(dialog->tabs()->tabText(2), QStringLiteral("Texts (1)"));
    QTableView* const messages{dialog->table(fext::ListKind::HIDDEN_MESSAGES)};
    // Newest first.
    QCOMPARE(messages->model()->index(0, 0).data().toString(), QString::fromStdString(Txid(3).GetHex()) + QStringLiteral(":0"));
    QCOMPARE(dialog->table(fext::ListKind::HIDDEN_TEXTS)->model()->index(0, 0).data().toString(), QStringLiteral("a text to hide"));
    // Opened, the dialog is wide enough for a hidden message's whole row, at least as wide as it is made; narrowed by
    // hand, the whole id and its output keep their column (the list scrolls sideways), in the font they are drawn in.
    QVERIFY(dialog->width() >= 720);
    QVERIFY(messages->horizontalHeader()->length() <= messages->viewport()->width());
    Shot(*dialog, "moderation-dialog");
    dialog->resize(720, dialog->height());
    QCoreApplication::processEvents();
    const QFontMetrics fixed{fext::FixedPitchFont().resolve(messages->font())};
    QVERIFY(messages->columnWidth(0) >= GUIUtil::TextWidth(fixed, QString(64 + 4, QLatin1Char('0'))));
    QVERIFY(messages->columnWidth(0) >= GUIUtil::TextWidth(fixed, messages->model()->index(0, 0).data().toString()));
    QVERIFY(!dialog->showAgainButton()->isEnabled());
    messages->selectAll();
    QVERIFY(dialog->showAgainButton()->isEnabled());
    QTest::mouseClick(dialog->showAgainButton(), Qt::LeftButton);
    QCOMPARE(dialog->tabs()->tabText(0), QStringLiteral("Messages (0)"));
    QCOMPARE(l.f.messages().size(), 4);
    for (const fext::ListKind kind : {fext::ListKind::MUTED_PAYERS, fext::ListKind::HIDDEN_TEXTS}) {
        dialog->tabs()->setCurrentIndex(kind == fext::ListKind::MUTED_PAYERS ? 1 : 2);
        dialog->table(kind)->selectAll();
        QCOMPARE(dialog->showAgainButton()->text(), kind == fext::ListKind::MUTED_PAYERS ? QStringLiteral("Unmute") : QStringLiteral("Show again"));
        QTest::mouseClick(dialog->showAgainButton(), Qt::LeftButton);
    }
    QCOMPARE(l.f.messages().size(), 6);
    QVERIFY(page.moderation()->messages().empty() && page.moderation()->payers().empty() && page.moderation()->texts().empty());
    delete dialog;
}

//! The switches of the settings apply at once and are read back by a new page: ASCII only hides every message with
//! another character (an invisible one too); a minimum fee rate hides those that paid less (an unknown fee shows);
//! a bad stored value is replaced by the default.
void FextModerationTests::rulesOfTheSettings()
{
    ListsFixture l;
    FakeRecord& record{*l.f.record};
    AddTexts(record, {"plain text", "caf\xC3\xA9", "zero\xE2\x80\x8Bwidth", "two\r\nlines", "tab\there"});
    // A transaction that paid a high fee rate: 50 atoms per virtual byte.
    opreturn::TxBrief rich{Brief(100, 1700000005)};
    rich.fee = 10000;
    rich.vsize = 200;
    record.AddRow({5, 0}, Script("paid well"), rich);
    opreturn::TxBrief unknown{Brief(101, 1700000006)};
    unknown.fee = -1;
    record.AddRow({6, 0}, Script("fee not known"), unknown);
    record.Show({{0, 6}});
    l.attach();
    QVERIFY(l.f.settle());
    FextPage& page{*l.f.page};
    page.openSettings();
    FextSettingsDialog* const settings{page.findChild<FextSettingsDialog*>()};
    settings->findChild<QCheckBox*>(QStringLiteral("asciiOnly"))->click();
    // Plain ASCII text has tabs and line ends too.
    QCOMPARE(l.f.messages(), (QStringList{QStringLiteral("plain text"), QStringLiteral("two") + QChar(0x21B5) + QStringLiteral("lines"),
                                          QStringLiteral("tab") + QChar(0x2409) + QStringLiteral("here"), QStringLiteral("paid well"),
                                          QStringLiteral("fee not known")}));
    QVERIFY(QSettings().value(QStringLiteral("fext/asciiOnly")).toBool());
    settings->findChild<QCheckBox*>(QStringLiteral("asciiOnly"))->click();
    QCOMPARE(l.f.messages().size(), 7);
    // 10 atoms per virtual byte: Brief's 1,000 atoms on 200 virtual bytes (5 atoms per byte) are below it.
    QDoubleSpinBox* const rate{settings->findChild<QDoubleSpinBox*>(QStringLiteral("minFeeRate"))};
    rate->setValue(10.0);
    QCOMPARE(l.f.messages(), (QStringList{QStringLiteral("paid well"), QStringLiteral("fee not known")}));
    QCOMPARE(QSettings().value(QStringLiteral("fext/minFeeRate")).toLongLong(), 10000LL);
    delete settings;
    // Read back by a new page, and bad values replaced.
    QSettings stored;
    QCOMPARE(fext::ReadTabSettings(stored).min_fee_rate, int64_t{10000});
    stored.setValue(QStringLiteral("fext/minFeeRate"), QStringLiteral("a lot"));
    stored.setValue(QStringLiteral("fext/asciiOnly"), 7);
    stored.setValue(QStringLiteral("fext/hideRepeated"), QStringLiteral("maybe"));
    const fext::TabSettings read{fext::ReadTabSettings(stored)};
    QCOMPARE(read.min_fee_rate, int64_t{0});
    QVERIFY(!read.ascii_only && !read.hide_repeated);
    QCOMPARE(stored.value(QStringLiteral("fext/minFeeRate")).toLongLong(), 0LL);
    stored.setValue(QStringLiteral("fext/minFeeRate"), 100000001LL);
    QCOMPARE(fext::ReadTabSettings(stored).min_fee_rate, int64_t{0});
}

/**
 * While the user's lists or settings hide messages, the line under the search box says so whenever it has nothing
 * else to say, and a search that read everything says it read every message shown; without them the line is empty, and
 * a search says it read every message. A list read at the start counts too.
 */
void FextModerationTests::lineSaysMessagesAreHidden()
{
    const QString note{QStringLiteral("Some messages are hidden on this computer: see Hidden and muted, and FEXT settings, in More.")};
    {
        ListsFixture l;
        AddMessageRun(*l.f.record, 0, 9);
        l.f.record->Show({{0, 9}});
        l.attach();
        QVERIFY(l.f.settle());
        FextPage& page{*l.f.page};
        QCOMPARE(page.statusLine()->text(), QString{});
        page.openSettings();
        FextSettingsDialog* const settings{page.findChild<FextSettingsDialog*>()};
        // 1 atom per virtual byte: every message of the case paid 5.
        QDoubleSpinBox* const rate{settings->findChild<QDoubleSpinBox*>(QStringLiteral("minFeeRate"))};
        rate->setValue(1.0);
        QVERIFY(l.f.settle());
        QCOMPARE(page.statusLine()->text(), note);
        QVERIFY(!page.statusLine()->showsProblem());
        FextSearchBar& bar{*page.searchBar()};
        bar.setMode(FextSearchBar::Mode::TEXT);
        bar.edit()->setText(QStringLiteral("message 3"));
        QTest::keyClick(bar.edit(), Qt::Key_Return);
        QVERIFY(l.f.settle());
        QCOMPARE(page.statusLine()->text(), QStringLiteral("Searched every message shown on this computer: 1 found."));
        rate->setValue(0.0);
        QVERIFY(l.f.settle());
        QCOMPARE(page.statusLine()->text(), QStringLiteral("Searched every message on this computer: 1 found."));
        QTest::keyClick(bar.edit(), Qt::Key_Escape);
        QVERIFY(l.f.settle());
        QCOMPARE(page.statusLine()->text(), QString{});
        delete settings;
    }
    ListsFixture l;
    AddMessageRun(*l.f.record, 0, 9);
    l.f.record->Show({{0, 9}});
    QVERIFY(WriteBytes(l.file("hidden-messages"), QByteArray::fromStdString(fext::WriteHiddenMessages({{Txid(4), 0, 3, 1700000000}}))));
    l.attach();
    QVERIFY(l.f.settle());
    QCOMPARE(l.f.messages().size(), 9);
    QCOMPARE(l.f.page->statusLine()->text(), note);
}

/**
 * When "Hide repeated texts" cannot remember more texts (its table made small for the case: 8 slots hold 6 texts), the
 * copies of the texts it could not keep show, and the line under the search box says so; switched off, it says it no
 * more.
 */
void FextModerationTests::fullTableOfRepeatsSaysSo()
{
    fext::MetTexts::SetSlotsForTest(8);
    ListsFixture l;
    AddTexts(*l.f.record, {"one", "one", "two", "three", "four", "five", "six", "seven", "seven"});
    l.f.record->Show({{0, 8}});
    l.attach();
    QVERIFY(l.f.settle());
    FextPage& page{*l.f.page};
    page.openSettings();
    FextSettingsDialog* const settings{page.findChild<FextSettingsDialog*>()};
    QCheckBox* const repeated{settings->findChild<QCheckBox*>(QStringLiteral("hideRepeated"))};
    repeated->click();
    // Newest first: "seven" twice (the newest copy shown), then "six" down to "two": the table keeps these six texts,
    // so "one" is not kept, and both its copies show.
    QCOMPARE(l.f.messages(), (QStringList{QStringLiteral("one"), QStringLiteral("one"), QStringLiteral("two"), QStringLiteral("three"),
                                          QStringLiteral("four"), QStringLiteral("five"), QStringLiteral("six"), QStringLiteral("seven")}));
    QCOMPARE(page.statusLine()->text(), QStringLiteral("Hide repeated texts cannot remember more texts, so copies of texts read from now on are shown."));
    repeated->click();
    QCOMPARE(l.f.messages().size(), 9);
    QCOMPARE(page.statusLine()->text(), QString{});
    delete settings;
    fext::MetTexts::SetSlotsForTest(0);
}

//! While the page is not seen, the count of new messages counts only those the list shows: a muted payer's and a
//! hidden text's new messages are not new to the user.
void FextModerationTests::unreadCountsOnlyShown()
{
    ListsFixture l;
    FakeRecord& record{*l.f.record};
    AddTexts(record, {"spam text", "message 1"});
    record.Show({{0, 1}});
    l.attach();
    QVERIFY(l.f.settle());
    FextPage& page{*l.f.page};
    Choose(page, RowOf(l.f, QStringLiteral("spam text")));
    Action(page, "hideTextAction")->trigger();
    QVERIFY(l.f.settle());
    int count{0};
    QObject::connect(&page, &FextPage::unreadChanged, [&](int n, bool) { count = n; });
    page.hide();
    QVERIFY(l.f.model().unread().counting());
    AddMessage(record, 2, 0, "SPAM \xE2\x80\x8Btext", 3);
    AddMessage(record, 2, 1, "a real one", 4);
    record.Show({{0, 2}});
    record.Notify(Change(RecordChange::ROWS_ADDED | RecordChange::STATUS, {2, 2}));
    QVERIFY(l.f.settle());
    QCOMPARE(count, 1);
    page.show();
}

//! Nothing is written before the user hides or mutes something; then the lists' files and their directory are their
//! owner's alone, and each is written whole: no file of a write stays behind.
void FextModerationTests::filesOwnerOnly()
{
    ListsFixture l;
    AddMessageRun(*l.f.record, 0, 4);
    l.f.record->Show({{0, 4}});
    l.attach();
    QVERIFY(l.f.settle());
    QVERIFY(!QFileInfo(l.lists()).exists());
    FextPage& page{*l.f.page};
    Choose(page, RowOf(l.f, QStringLiteral("message 2")));
    Action(page, "hideAction")->trigger();
    Choose(page, RowOf(l.f, QStringLiteral("message 1")));
    Action(page, "hideTextAction")->trigger();
    for (const char* name : {"hidden-messages", "hidden-texts", "text-key"}) {
        const QFileInfo info{l.file(name)};
        QVERIFY2(info.isFile(), name);
#ifndef WIN32
        struct stat st;
        QCOMPARE(::stat(QFile::encodeName(info.filePath()).constData(), &st), 0);
        QCOMPARE(int(st.st_mode & 0777), 0600);
#endif
    }
#ifndef WIN32
    struct stat st;
    QCOMPARE(::stat(QFile::encodeName(l.lists()).constData(), &st), 0);
    QCOMPARE(int(st.st_mode & 0777), 0700);
    // A file that was readable by others is rewritten as its owner's alone.
    QVERIFY(QFile::setPermissions(l.file("hidden-messages"), QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ReadOther));
    Choose(page, RowOf(l.f, QStringLiteral("message 0")));
    Action(page, "hideAction")->trigger();
    QCOMPARE(::stat(QFile::encodeName(l.file("hidden-messages")).constData(), &st), 0);
    QCOMPARE(int(st.st_mode & 0777), 0600);
#endif
    QCOMPARE(QDir(l.lists()).entryList(QDir::Files | QDir::Hidden | QDir::System).size(), 3);
}

//! A damaged, oversized or special file is set aside, never deleted or overwritten, its list starts empty, and a
//! banner names it; the next change writes a good file.
void FextModerationTests::damagedListsSetAside()
{
    ListsFixture l;
    const QByteArray damaged{"fext-hidden-messages 1\nwhatever\n"};
    QVERIFY(WriteBytes(l.file("hidden-messages"), damaged));
    // Larger than a full list of payers can be.
    QVERIFY(WriteBytes(l.file("muted-payers"), QByteArray("fext-muted-payers 1\n") + QByteArray(int(fext::MaxFileBytes(fext::ListKind::MUTED_PAYERS)), 'a')));
#ifndef WIN32
    // A FIFO would block a read that opened it: it is not opened, and left as it is.
    QVERIFY(::mkfifo(QFile::encodeName(l.file("hidden-texts")).constData(), 0600) == 0);
#endif
    AddMessageRun(*l.f.record, 0, 4);
    l.f.record->Show({{0, 4}});
    l.attach();
    QVERIFY(l.f.settle());
    FextPage& page{*l.f.page};
    const QStringList messages_aside{Entries(l.lists(), QStringLiteral("hidden-messages.bad-"))};
    QCOMPARE(messages_aside.size(), 1);
    QCOMPARE(Contents(l.lists() + QStringLiteral("/") + messages_aside[0]), damaged);
    QCOMPARE(Entries(l.lists(), QStringLiteral("muted-payers.bad-")).size(), 1);
    QVERIFY(page.moderation()->messages().empty() && page.moderation()->payers().empty());
    // Every list not used is named, each in the sentence of why.
    const QString banner{BannerText(page)};
    QVERIFY2(banner.startsWith(QStringLiteral("2 lists of hidden or muted messages could not be read and were set aside as ")), qPrintable(banner));
    QVERIFY(banner.contains(messages_aside[0]));
#ifndef WIN32
    QCOMPARE(Entries(l.lists(), QStringLiteral("hidden-texts.bad-")).size(), 0);
    QVERIFY(QFileInfo(l.file("hidden-texts")).exists());
    QVERIFY2(banner.endsWith(QStringLiteral(". FEXT started without them. Hidden or muted lists that are not regular files are not used (hidden-texts): "
                                            "FEXT started without them and does not change these files.")),
             qPrintable(banner));
#else
    QVERIFY(banner.endsWith(QStringLiteral(". FEXT started without them.")));
#endif
    Shot(page, "moderation-lists-set-aside");
    Choose(page, 1);
    Action(page, "hideAction")->trigger();
    std::vector<fext::HiddenMessage> read;
    const QByteArray written{Contents(l.file("hidden-messages"))};
    QVERIFY(fext::ParseHiddenMessages(MakeUCharSpan(std::string{written.constData(), size_t(written.size())}), read));
    QCOMPARE(read.size(), size_t{1});
    // One damaged list: the banner's text for one.
    ListsFixture m;
    QVERIFY(WriteBytes(m.file("hidden-messages"), damaged));
    m.attach();
    QVERIFY(m.f.settle());
    const QString one{BannerText(*m.f.page)};
    QCOMPARE(one, QStringLiteral("A list of hidden or muted messages could not be read and was set aside as %1. FEXT started without it.")
                      .arg(Entries(m.lists(), QStringLiteral("hidden-messages.bad-")).value(0)));
}

/**
 * Lists left as they are: one made by a newer version (its first line says so) and, where links exist, one that is a
 * symbolic link to a good list elsewhere. Neither is read, renamed or written in this run (a hide is not saved, and
 * says so); the banner names each, with why; the link's target is not changed.
 */
void FextModerationTests::listsLeftAlone()
{
    ListsFixture l;
    const QByteArray newer{"fext-hidden-messages 2\na line this version does not know\n"};
    QVERIFY(WriteBytes(l.file("hidden-messages"), newer));
#ifndef WIN32
    const QString elsewhere{l.dir.path() + QStringLiteral("/payers-elsewhere")};
    const QByteArray payers{QByteArray::fromStdString(fext::WriteMutedPayers({{Brief(1, 0).paid_by, 1700000000}}))};
    QVERIFY(WriteBytes(elsewhere, payers));
    QVERIFY(QFile::link(elsewhere, l.file("muted-payers")));
#endif
    AddMessageRun(*l.f.record, 0, 4);
    l.f.record->Show({{0, 4}});
    l.attach();
    QVERIFY(l.f.settle());
    FextPage& page{*l.f.page};
    QVERIFY(page.moderation()->messages().empty() && page.moderation()->payers().empty());
    QCOMPARE(l.f.messages().size(), 5);
    QCOMPARE(Entries(l.lists(), QStringLiteral("hidden-messages.bad-")).size(), 0);
    QString expected{QStringLiteral("Hidden or muted lists made by a newer version are not used (hidden-messages): FEXT started without them and "
                                    "does not change these files.")};
#ifndef WIN32
    QCOMPARE(Entries(l.lists(), QStringLiteral("muted-payers.bad-")).size(), 0);
    QVERIFY(QFileInfo(l.file("muted-payers")).isSymLink());
    expected += QStringLiteral(" Hidden or muted lists that are not regular files are not used (muted-payers): FEXT started without them and does "
                               "not change these files.");
#endif
    QCOMPARE(BannerText(page), expected);
    Choose(page, 1);
    Action(page, "hideAction")->trigger();
    QVERIFY(l.f.settle());
    QCOMPARE(page.statusLine()->text(), QStringLiteral("The hidden and muted lists could not be saved on this computer; the change holds until FEXT closes."));
    QCOMPARE(Contents(l.file("hidden-messages")), newer);
#ifndef WIN32
    QCOMPARE(Contents(elsewhere), payers);
#endif
}

/**
 * On a full disk the file of a list keeps what it held, and the page says that the change was not saved. The next
 * change after there is room again saves the whole list, the change that was not saved included.
 */
void FextModerationTests::fullDiskKeepsTheLists()
{
#ifdef WIN32
    QSKIP("The test makes a write fail with a limit that Windows does not have.");
#else
    ListsFixture l;
    AddMessageRun(*l.f.record, 0, 4);
    l.f.record->Show({{0, 4}});
    l.attach();
    QVERIFY(l.f.settle());
    FextPage& page{*l.f.page};
    const auto hide = [&](const char* text) {
        Choose(page, RowOf(l.f, QString::fromLatin1(text)));
        Action(page, "hideAction")->trigger();
        return l.f.settle();
    };
    const auto files = [&] { return QDir(l.lists()).entryList(QDir::Files | QDir::Hidden | QDir::System); };
    QVERIFY(hide("message 0"));
    const QByteArray before{Contents(l.file("hidden-messages"))};
    QVERIFY(!before.isEmpty() && !page.moderation()->saveFailed());
    for (const rlim_t room : {rlim_t(0), rlim_t(before.size())}) {
        bool settled{false};
        {
            // No check in here: the limit holds for the log of the test program too.
            const FileSizeLimit full{room};
            settled = hide(room == 0 ? "message 1" : "message 2");
        }
        QVERIFY(settled);
        QVERIFY(page.moderation()->saveFailed());
        QCOMPARE(page.statusLine()->text(), QStringLiteral("The hidden and muted lists could not be saved on this computer; the change holds until FEXT closes."));
        QCOMPARE(Contents(l.file("hidden-messages")), before);
        QCOMPARE(files(), QStringList{"hidden-messages"});
    }
    QVERIFY(hide("message 3"));
    QVERIFY(!page.moderation()->saveFailed());
    std::vector<fext::HiddenMessage> saved;
    const std::string after{Contents(l.file("hidden-messages")).toStdString()};
    QVERIFY(fext::ParseHiddenMessages(MakeUCharSpan(after), saved));
    QCOMPARE(saved.size(), size_t{4});
    QCOMPARE(files(), QStringList{"hidden-messages"});
#endif
}

//! The key of the text hashes is made once and kept: a page made later hides the same texts. Hidden texts made with
//! another key (the key file lost) are set aside, not used.
void FextModerationTests::keyKeptAndChecked()
{
    QTemporaryDir dir;
    const QString lists{dir.path() + QStringLiteral("/fext")};
    QByteArray key;
    {
        PageFixture f(false);
        AddTexts(*f.record, {"hide me", "keep me"});
        f.record->Show({{0, 1}});
        f.page->setListDirectory(lists);
        f.page->attachRecord(f.record);
        QVERIFY(f.settle());
        Choose(*f.page, RowOf(f, QStringLiteral("hide me")));
        Action(*f.page, "hideTextAction")->trigger();
        QCOMPARE(f.messages(), QStringList{QStringLiteral("keep me")});
        key = Contents(lists + QStringLiteral("/text-key"));
        QVERIFY(key.startsWith("fext-text-key 1\n"));
    }
    {
        PageFixture f(false);
        AddTexts(*f.record, {"HIDE me", "keep me"});
        f.record->Show({{0, 1}});
        f.page->setListDirectory(lists);
        f.page->attachRecord(f.record);
        QCOMPARE(f.messages(), QStringList{QStringLiteral("keep me")});
        QCOMPARE(Contents(lists + QStringLiteral("/text-key")), key);
    }
    // The key file lost: a new key, and the hidden texts made with the old one set aside.
    QVERIFY(QFile::remove(lists + QStringLiteral("/text-key")));
    {
        PageFixture f(false);
        AddTexts(*f.record, {"hide me", "keep me"});
        f.record->Show({{0, 1}});
        f.page->setListDirectory(lists);
        f.page->attachRecord(f.record);
        QCOMPARE(f.messages().size(), 2);
        QCOMPARE(Entries(lists, QStringLiteral("hidden-texts.bad-")).size(), 1);
        QVERIFY(Contents(lists + QStringLiteral("/text-key")) != key);
        QVERIFY(BannerText(*f.page).contains(QStringLiteral("hidden-texts.bad-")));
    }
}

//! A list that holds its bound refuses more, and says so; nothing is dropped.
void FextModerationTests::fullListRefuses()
{
    ListsFixture l;
    std::vector<fext::MutedPayer> payers;
    for (uint32_t n = 0; n < fext::MAX_MUTED_PAYERS; ++n) payers.push_back({Brief(100000 + n, 0).paid_by, 1});
    const std::string full{fext::WriteMutedPayers(payers)};
    QVERIFY(WriteBytes(l.file("muted-payers"), QByteArray(full.data(), int(full.size()))));
    AddMessageRun(*l.f.record, 0, 4);
    l.f.record->Show({{0, 4}});
    l.attach();
    QVERIFY(l.f.settle());
    FextPage& page{*l.f.page};
    QCOMPARE(page.moderation()->payers().size(), fext::MAX_MUTED_PAYERS);
    MuteAnswer mute;
    mute.mute = true;
    mute.Arm();
    Choose(page, 0);
    Action(page, "muteAction")->trigger();
    QVERIFY(mute.seen);
    QCOMPARE(page.statusLine()->text(), QStringLiteral("The list of muted payers is full: unmute some in Hidden and muted, or hide such messages by "
                                                       "their text or a rule of FEXT settings."));
    QVERIFY(page.statusLine()->showsProblem());
    QCOMPARE(page.moderation()->payers().size(), fext::MAX_MUTED_PAYERS);
    QCOMPARE(l.f.messages().size(), 5);
    page.openModeration();
    FextModerationDialog* const dialog{page.findChild<FextModerationDialog*>()};
    QVERIFY(dialog);
    dialog->tabs()->setCurrentIndex(1);
    bool note{false};
    const QString full_text{QStringLiteral("This list holds %1 payers, as many as it can: unmute some to mute others.").arg(fext::NumberText(10000))};
    for (QLabel* const label : dialog->findChildren<QLabel*>()) {
        if (label->isVisibleTo(dialog) && label->text() == full_text) note = true;
    }
    QVERIFY(note);
    delete dialog;
}

//! Every label of the moderation's dialogs is plain text and opens no link, the mute dialog's address is copied as
//! plain text only, and every control has a name for screen readers that holds no message text.
void FextModerationTests::dialogsArePlain()
{
    ListsFixture l;
    AddTexts(*l.f.record, {"<b>bold</b> \xE2\x80\xAE text https://example.com"});
    l.f.record->Show({{0, 0}});
    l.attach();
    QVERIFY(l.f.settle());
    FextPage& page{*l.f.page};
    Choose(page, 0);
    Action(page, "hideTextAction")->trigger();
    page.openModeration();
    FextModerationDialog* const dialog{page.findChild<FextModerationDialog*>()};
    QVERIFY(dialog);
    FextMuteDialog mute{QStringLiteral("mfnpKdTw4Z9M"), &page};
    // A screen reader is told the address, and what it is.
    QCOMPARE(AccessibleText(mute.address()), mute.address()->text());
    QVERIFY(mute.address()->text().contains(QStringLiteral("mfnpKdTw4Z9M")));
    QCOMPARE(AccessibleText(mute.address(), QAccessible::Description), QStringLiteral("The payer's address"));
    // Its copy (Ctrl+C) puts the address on the clipboard as plain text only.
    QApplication::clipboard()->setText(QStringLiteral("before"));
    QTest::keyClick(mute.address(), Qt::Key_C, Qt::ControlModifier);
    QCOMPARE(QApplication::clipboard()->text(), mute.address()->text());
    QCOMPARE(QApplication::clipboard()->mimeData()->formats(), QStringList{QStringLiteral("text/plain")});
    for (QWidget* const top : {static_cast<QWidget*>(dialog), static_cast<QWidget*>(&mute)}) {
        for (QLabel* const label : top->findChildren<QLabel*>()) {
            QCOMPARE(label->textFormat(), Qt::PlainText);
            QVERIFY(!label->openExternalLinks());
            QVERIFY(!(label->textInteractionFlags() & (Qt::LinksAccessibleByMouse | Qt::LinksAccessibleByKeyboard)));
        }
        for (QWidget* const widget : top->findChildren<QWidget*>()) {
            const bool control{qobject_cast<QAbstractButton*>(widget) || qobject_cast<QAbstractItemView*>(widget) || qobject_cast<QTabWidget*>(widget)};
            if (!control || !widget->isVisibleTo(top)) continue;
            QVERIFY2(!widget->accessibleName().isEmpty(), qPrintable(widget->metaObject()->className()));
            QVERIFY(!widget->accessibleName().contains(QStringLiteral("bold")));
        }
    }
    // The sample shows through the display rules: the override is replaced, the markup is text.
    const QString sample{dialog->table(fext::ListKind::HIDDEN_TEXTS)->model()->index(0, 0).data().toString()};
    QVERIFY(sample.contains(QStringLiteral("<b>bold</b>")));
    QVERIFY(!sample.contains(QChar(0x202E)));
    delete dialog;
}

/**
 * A measurement, not a test (FEXT_MEASURE): the lists one entry below their bounds, and what they cost the GUI thread:
 * read when the page is handed the index, and each single change (the store writes the list's file and makes its sets
 * anew, the page compares the rules and drops the hidden rows, or asks for the list anew): a message hidden with Delete
 * and shown again, a payer muted and unmuted, a text hidden and shown again, and a message shown again in Hidden and
 * muted while it is open (its tables are made anew too).
 */
void FextModerationTests::largeLists()
{
    if (qEnvironmentVariableIsEmpty("FEXT_MEASURE")) QSKIP("set FEXT_MEASURE to measure");
    ListsFixture l;
    std::vector<fext::HiddenMessage> messages;
    for (uint32_t n = 0; n + 1 < fext::MAX_HIDDEN_MESSAGES; ++n) messages.push_back({Txid(1000000 + n), n % 7, int32_t(n), 1700000000});
    std::vector<fext::MutedPayer> payers;
    for (uint32_t n = 0; n + 1 < fext::MAX_MUTED_PAYERS; ++n) payers.push_back({Brief(2000000 + n, 0).paid_by, 1700000000});
    const fext::TextKey key{0x0123456789abcdefULL, 0x1122334455667788ULL};
    std::vector<fext::HiddenText> texts;
    for (uint32_t n = 0; n + 1 < fext::MAX_HIDDEN_TEXTS; ++n) texts.push_back({uint64_t{n} * 7919 + 1, 1700000000, std::string(fext::MAX_TEXT_SAMPLE_BYTES, 'x')});
    QVERIFY(WriteBytes(l.file("hidden-messages"), QByteArray::fromStdString(fext::WriteHiddenMessages(messages))));
    QVERIFY(WriteBytes(l.file("muted-payers"), QByteArray::fromStdString(fext::WriteMutedPayers(payers))));
    QVERIFY(WriteBytes(l.file("hidden-texts"), QByteArray::fromStdString(fext::WriteHiddenTexts(texts, key))));
    QVERIFY(WriteBytes(l.file("text-key"), QByteArray::fromStdString(fext::WriteTextKey(key))));
    AddMessageRun(*l.f.record, 0, 2999);
    l.f.record->Show({{0, 2999}});
    QElapsedTimer timer;
    timer.start();
    l.attach();
    const qint64 read_us{timer.nsecsElapsed() / 1000};
    QVERIFY(l.f.settle());
    FextPage& page{*l.f.page};
    FextModeration& moderation{*page.moderation()};
    QCOMPARE(moderation.messages().size(), fext::MAX_HIDDEN_MESSAGES - 1);
    QCOMPARE(moderation.payers().size(), fext::MAX_MUTED_PAYERS - 1);
    QCOMPARE(moderation.texts().size(), fext::MAX_HIDDEN_TEXTS - 1);
    qint64 us[7]{};
    const std::function<void()> changes[7]{
        [&] {
            Choose(page, RowOf(l.f, QStringLiteral("message 2990")));
            timer.restart();
            Action(page, "hideAction")->trigger();
        },
        [&] {
            timer.restart();
            moderation.unhideMessages({{Txid(2991), 0}});
        },
        [&] {
            timer.restart();
            moderation.mutePayer(Brief(5000000, 0).paid_by);
        },
        [&] {
            timer.restart();
            moderation.unmutePayers({Brief(5000000, 0).paid_by});
        },
        [&] {
            timer.restart();
            moderation.hideText(42, "a text");
        },
        [&] {
            timer.restart();
            moderation.unhideTexts({42});
        },
        [&] {
            Choose(page, RowOf(l.f, QStringLiteral("message 2990")));
            Action(page, "hideAction")->trigger();
            QVERIFY(l.f.settle());
            page.openModeration();
            FextModerationDialog* const dialog{page.findChild<FextModerationDialog*>()};
            QVERIFY(dialog);
            dialog->table(fext::ListKind::HIDDEN_MESSAGES)->selectRow(0);
            timer.restart();
            QTest::mouseClick(dialog->showAgainButton(), Qt::LeftButton);
        },
    };
    for (size_t i = 0; i < 7; ++i) {
        changes[i]();
        us[i] = timer.nsecsElapsed() / 1000;
        QVERIFY(l.f.settle());
    }
    qInfo("FEXT measurement: lists one below their bounds (%zu hidden messages, %zu muted payers, %zu hidden texts), on the GUI thread: "
          "read with the page handed the index %lld us; a message hidden (Delete) %lld us, shown again %lld us; a payer muted %lld us, "
          "unmuted %lld us; a text hidden %lld us, shown again %lld us; a message shown again in Hidden and muted %lld us",
          messages.size(), payers.size(), texts.size(), read_us, us[0], us[1], us[2], us[3], us[4], us[5], us[6]);
    delete page.findChild<FextModerationDialog*>();
}

/**
 * A measurement, not a test (FEXT_MEASURE): what a hide that the loader decides costs the GUI thread with a window of
 * many rows (FEXT_MEASURE_ROWS of them, 100,000 by default; the window holds at most FextMessageModel::WINDOW_CAP),
 * the screen in its middle: the longest pass of the event loop, and how long the page took to settle, while a payer
 * of every third row is muted, and then while a minimum fee rate hides every second row of the rest. Each result of
 * the loader takes its rows out in one layout change; the line says how many there were.
 */
void FextModerationTests::largeWindowHides()
{
    if (qEnvironmentVariableIsEmpty("FEXT_MEASURE")) QSKIP("set FEXT_MEASURE to measure");
    const int32_t rows{qEnvironmentVariableIsEmpty("FEXT_MEASURE_ROWS") ? 100000 : qEnvironmentVariableIntValue("FEXT_MEASURE_ROWS")};
    QVERIFY(rows > 0 && size_t(rows) <= FextMessageModel::WINDOW_CAP);
    QTemporaryDir dir;
    const auto record = std::make_shared<FakeRecord>();
    AddPlaceRows(*record, rows);
    FextPage page;
    page.resize(1000, 680);
    page.show();
    page.setListDirectory(dir.path() + QStringLiteral("/fext"));
    page.attachRecord(record);
    FextMessageModel& model{*page.messageModel()};
    FextTableView& view{*page.shownView()};
    QScrollBar& bar{*view.verticalScrollBar()};
    QElapsedTimer timer;
    timer.start();
    QVERIFY(WaitFor([&] {
        bar.setValue(0);
        return model.rowCount() >= rows && model.settled();
    }, 3600000));
    const qint64 grown_ms{timer.elapsed()};
    view.scrollTo(model.index(rows / 2, FextMessageModel::MESSAGE_COLUMN), QAbstractItemView::PositionAtTop);
    qint64 settle_ms{0};
    LongestPass(page, [] {}, settle_ms);
    int layouts{0};
    QObject::connect(&model, &QAbstractItemModel::layoutChanged, &page, [&] { ++layouts; });

    const int before_mute{model.rowCount()};
    qint64 mute_ms{0};
    const double mute{LongestPass(page, [&] { page.moderation()->mutePayer(Brief(SHARED_PAYER, 0).paid_by); }, mute_ms)};
    const int mute_layouts{layouts};
    const int before_rule{model.rowCount()};
    page.openSettings();
    std::unique_ptr<FextSettingsDialog> settings{page.findChild<FextSettingsDialog*>()};
    QVERIFY(settings);
    layouts = 0;
    qint64 rule_ms{0};
    const double rule{LongestPass(page, [&] { settings->findChild<QDoubleSpinBox*>(QStringLiteral("minFeeRate"))->setValue(10.0); }, rule_ms)};
    QVERIFY(model.rowCount() < before_rule && before_rule < before_mute);
    // Formatted in the classic locale, whatever the test's locale.
    qInfo("%s", strprintf("FEXT measurement, hides in a window of %d rows (grown in %d ms), the longest pass of the GUI thread's event loop: "
                          "a payer of every third row muted %.1f ms (%d rows taken out in %d layout changes, settled after %d ms); "
                          "a minimum fee rate that hides every second row of the rest %.1f ms (%d rows in %d layout changes, settled after %d ms)",
                          rows, (long long)grown_ms, mute, before_mute - before_rule, mute_layouts, (long long)mute_ms, rule,
                          before_rule - model.rowCount(), layouts, (long long)rule_ms).c_str());
    settings.reset();
    page.shutdown();
}
