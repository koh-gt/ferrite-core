// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <qt/fext/fextsearchbar.h>

#include <key_io.h>
#include <qt/fext/fexttexts.h>
#include <qt/fext/safeconnect.h>
#include <script/standard.h>
#include <util/strencodings.h>

#include <algorithm>
#include <cmath>
#include <limits>
#include <string>
#include <vector>

#include <QColor>
#include <QComboBox>
#include <QDate>
#include <QDateTime>
#include <QEvent>
#include <QHBoxLayout>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QLocale>
#include <QPalette>
#include <QTime>
#include <QToolButton>

namespace {

using fext::GuardPlace;

//! A transaction id in hexadecimal.
constexpr int TXID_DIGITS{64};
//! The box is wide enough for an address, and for a transaction id in most of its length.
constexpr int SEARCH_BOX_MIN_WIDTH{260};
//! The relative luminance of a colour, as the contrast of text is measured (WCAG 2).
double Luminance(const QColor& colour)
{
    const auto linear = [](double c) { return c <= 0.03928 ? c / 12.92 : std::pow((c + 0.055) / 1.055, 2.4); };
    return 0.2126 * linear(colour.redF()) + 0.7152 * linear(colour.greenF()) + 0.0722 * linear(colour.blueF());
}

double Contrast(const QColor& a, const QColor& b)
{
    const double la{Luminance(a)};
    const double lb{Luminance(b)};
    return (std::max(la, lb) + 0.05) / (std::min(la, lb) + 0.05);
}

/**
 * The red of a problem the line states, on the line's background: of a dark and a light red, the one that stands out
 * more. Each has a contrast of at least 4.5:1 on the backgrounds of the usual light themes (the dark red, 5.9:1 on
 * #efefef) and dark ones (the light red, 6.0:1 on #353535).
 */
QColor ProblemColour(const QColor& background)
{
    const QColor dark{0xb0, 0x20, 0x20};
    const QColor light{0xff, 0x99, 0x99};
    return Contrast(dark, background) >= Contrast(light, background) ? dark : light;
}

bool IsHexDigit(QChar c)
{
    return (c >= QLatin1Char('0') && c <= QLatin1Char('9')) || (c >= QLatin1Char('a') && c <= QLatin1Char('f')) ||
           (c >= QLatin1Char('A') && c <= QLatin1Char('F'));
}

bool AllHex(const QString& text)
{
    for (const QChar c : text) {
        if (!IsHexDigit(c)) return false;
    }
    return !text.isEmpty();
}

//! Whether a character separates groups of digits in a written number: the comma, the full stop, the space, the
//! no-break spaces some locales use, and the locale's own separator.
bool IsGroupSeparator(QChar c)
{
    return c == QLatin1Char(',') || c == QLatin1Char('.') || c == QLatin1Char(' ') || c == QChar(0x00A0) || c == QChar(0x202F) ||
           c == QLocale().groupSeparator();
}

//! A date written as year, month and day, exactly "2026-11-14" (ASCII digits), and nothing more; else an invalid date.
QDate ParseIsoDay(const QString& text)
{
    if (text.size() != 10 || text[4] != QLatin1Char('-') || text[7] != QLatin1Char('-')) return {};
    for (const int i : {0, 1, 2, 3, 5, 6, 8, 9}) {
        if (text[i] < QLatin1Char('0') || text[i] > QLatin1Char('9')) return {};
    }
    // A month or day out of range, and year 0, which the calendar does not have, give an invalid date.
    return QDate(text.mid(0, 4).toInt(), text.mid(5, 2).toInt(), text.mid(8, 2).toInt());
}

//! A quarter of an hour: where the clocks move, they move by a multiple of it.
constexpr int QUARTER_MINUTES{15};

/**
 * The first moment of a day in local time: its midnight, or, where the clocks jump over the start of the day, the
 * first quarter of an hour of it that exists; -1 when the local time zone skips the whole day. At most 96 tries.
 */
int64_t StartOfLocalDay(const QDate& day)
{
    for (int minutes = 0; minutes < 24 * 60; minutes += QUARTER_MINUTES) {
        const QTime time{minutes / 60, minutes % 60};
        const QDateTime moment{day, time, Qt::LocalTime};
        // A time the clocks jump over is invalid, or moved to another time or day, depending on the version of Qt.
        if (moment.isValid() && moment.date() == day && moment.time() == time) return moment.toSecsSinceEpoch();
    }
    return -1;
}

} // namespace

namespace fext {

bool ParseTxid(const QString& typed, uint256& txid)
{
    const QString text{typed.trimmed()};
    if (text.size() != TXID_DIGITS || !AllHex(text)) return false;
    // The digits are ASCII: the conversion cannot change them.
    txid = uint256S(text.toStdString());
    return true;
}

PayerText ParsePayer(const QString& typed, CScript& script)
{
    const QString text{typed.trimmed()};
    if (text.isEmpty()) return PayerText::NONE;
    const std::string chars{text.toStdString()};
    const CTxDestination destination{DecodeDestination(chars)};
    if (boost::get<StealthAddress>(&destination)) return PayerText::MWEB;
    if (IsValidDestination(destination)) {
        const CScript address_script{GetScriptForDestination(destination)};
        // An address without a script of its own would search for the empty script.
        if (address_script.empty()) return PayerText::NONE;
        script = address_script;
        return PayerText::ADDRESS;
    }
    if (text.size() % 2 != 0 || text.size() / 2 > MAX_SCRIPT_SIZE || !AllHex(text)) return PayerText::NONE;
    const std::vector<unsigned char> bytes{ParseHex(chars)};
    script = CScript(bytes.begin(), bytes.end());
    return PayerText::SCRIPT;
}

bool ParseHeightOrDate(const QString& typed, int32_t& height, int64_t& time)
{
    height = -1;
    time = -1;
    const QString text{typed.trimmed()};
    const QDate date{ParseIsoDay(text)};
    if (date.isValid()) {
        // A day the local time zone skips (a date line moved) starts where the next day does.
        time = StartOfLocalDay(date);
        if (time < 0) time = StartOfLocalDay(date.addDays(1));
        return time >= 0;
    }
    // Digits, or a first group of one to three digits and groups of three after it, each after one separator: so a
    // date written another way ("14.11.2026") or a decimal number is no height.
    QString digits;
    int group{0};
    bool grouped{false};
    for (const QChar c : text) {
        if (c.isDigit() && c.unicode() < 0x80) {
            digits.append(c);
            ++group;
        } else if (IsGroupSeparator(c) && group > 0 && (grouped ? group == 3 : group <= 3)) {
            grouped = true;
            group = 0;
        } else {
            return false;
        }
    }
    if (grouped && group != 3) return false;
    bool ok{false};
    const qlonglong value{digits.toLongLong(&ok)};
    if (!ok || value < 0 || value > std::numeric_limits<int32_t>::max()) return false;
    height = int32_t(value);
    return true;
}

} // namespace fext

FextSearchBar::FextSearchBar(QWidget* parent)
    : QWidget(parent), m_mode(new QComboBox(this)), m_edit(new QLineEdit(this)), m_go_to(new QToolButton(this))
{
    QHBoxLayout* const layout{new QHBoxLayout(this)};
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(4);
    // In the order of Mode.
    m_mode->addItem(tr("Text"));
    m_mode->addItem(tr("Transaction ID"));
    m_mode->addItem(tr("Paid by"));
    m_mode->addItem(tr("Block or date"));
    m_mode->setAccessibleName(tr("Search by"));
    m_mode->setToolTip(tr("What the search box looks for"));
    m_edit->setAccessibleName(tr("Search the messages"));
    m_edit->setToolTip(tr("Enter searches at once, Esc empties the box (Ctrl+F comes here)"));
    m_edit->setMinimumWidth(SEARCH_BOX_MIN_WIDTH);
    m_edit->installEventFilter(this);
    m_go_to->setText(tr("Go to transaction"));
    m_go_to->setAccessibleName(tr("Go to the transaction with this ID"));
    m_go_to->setFocusPolicy(Qt::TabFocus);
    m_go_to->hide();
    layout->addWidget(m_mode);
    layout->addWidget(m_edit, 1);
    layout->addWidget(m_go_to);
    updatePlaceholder();

    m_delay.setSingleShot(true);
    m_delay.setInterval(TYPING_DELAY_MS);
    fext::SafeConnect(&m_delay, &QTimer::timeout, this, GuardPlace::PAGE, [this] { Q_EMIT searchChanged(false); });
    fext::SafeConnect(m_edit, &QLineEdit::textChanged, this, GuardPlace::PAGE, [this](const QString&) {
        updateGoTo();
        m_delay.start();
    });
    fext::SafeConnect(m_edit, &QLineEdit::returnPressed, this, GuardPlace::PAGE, [this] {
        m_delay.stop();
        Q_EMIT searchChanged(true);
    });
    fext::SafeConnect(m_mode, static_cast<void (QComboBox::*)(int)>(&QComboBox::currentIndexChanged), this, GuardPlace::PAGE, [this](int) {
        updatePlaceholder();
        updateGoTo();
        m_delay.stop();
        Q_EMIT searchChanged(true);
    });
    fext::SafeConnect(m_go_to, &QToolButton::clicked, this, GuardPlace::PAGE, [this](bool) { setMode(Mode::TRANSACTION); });
}

FextSearchBar::Mode FextSearchBar::mode() const
{
    return Mode(m_mode->currentIndex() < 0 ? 0 : m_mode->currentIndex());
}

void FextSearchBar::setMode(Mode mode)
{
    m_mode->setCurrentIndex(int(mode));
}

QString FextSearchBar::text() const
{
    return m_edit->text();
}

void FextSearchBar::typeText(const QString& text)
{
    // As typed: the box holds what the user typed or chose, never a label's text.
    m_edit->clear();
    m_edit->insert(text);
}

void FextSearchBar::focusSearch()
{
    m_edit->setFocus(Qt::ShortcutFocusReason);
    m_edit->selectAll();
}

bool FextSearchBar::eventFilter(QObject* watched, QEvent* event)
{
    // Only a key pressed in the box is the bar's: every other event passes untouched, before the guard (comparing
    // cannot throw). So the events the box gets while the page goes away (QWidget's destructor hides it) run nothing
    // of the bar's.
    if (watched != m_edit || event->type() != QEvent::KeyPress) return false;
    return fext::Guard(GuardPlace::PAGE, false, [&] {
        if (static_cast<QKeyEvent*>(event)->key() != Qt::Key_Escape || m_edit->text().isEmpty()) return false;
        // Esc empties the box and ends the search at once.
        m_edit->clear();
        m_delay.stop();
        Q_EMIT searchChanged(true);
        return true;
    });
}

void FextSearchBar::updatePlaceholder()
{
    switch (mode()) {
    case Mode::TEXT:
        m_edit->setPlaceholderText(tr("Search the messages' text"));
        return;
    case Mode::TRANSACTION:
        m_edit->setPlaceholderText(tr("Transaction ID (64 hexadecimal digits)"));
        return;
    case Mode::PAID_BY:
        m_edit->setPlaceholderText(tr("Address, or a script in hexadecimal"));
        return;
    case Mode::BLOCK_OR_DATE:
        m_edit->setPlaceholderText(tr("Block height, or a date such as 2026-11-14"));
        return;
    }
}

void FextSearchBar::updateGoTo()
{
    // A transaction ID typed or pasted into the text search: offered, never done by itself.
    uint256 txid;
    m_go_to->setVisible(mode() == Mode::TEXT && fext::ParseTxid(m_edit->text(), txid));
}

FextStatusLine::FextStatusLine(QWidget* parent)
    : QWidget(parent), m_label(new QLabel(this)), m_stop(new QToolButton(this)), m_undo(new QToolButton(this))
{
    QHBoxLayout* const layout{new QHBoxLayout(this)};
    layout->setContentsMargins(4, 0, 4, 0);
    layout->setSpacing(6);
    m_label->setTextFormat(Qt::PlainText);
    m_label->setTextInteractionFlags(Qt::NoTextInteraction);
    // A block, a date and both read counts can be wider than the window.
    m_label->setWordWrap(true);
    // The name is the line's: a label's accessible name would replace its text for a screen reader, and the text is
    // what the line says (program text only).
    setAccessibleName(tr("Search and hiding"));
    m_stop->setText(tr("Stop"));
    m_stop->setAccessibleName(tr("Stop the search"));
    m_stop->setFocusPolicy(Qt::TabFocus);
    m_undo->setText(tr("Undo"));
    m_undo->setAccessibleName(tr("Undo the hiding or muting"));
    m_undo->setFocusPolicy(Qt::TabFocus);
    layout->addWidget(m_label, 1);
    layout->addWidget(m_stop);
    layout->addWidget(m_undo);
    m_notice.setSingleShot(true);
    m_notice.setInterval(NOTICE_MS);
    fext::SafeConnect(m_stop, &QToolButton::clicked, this, GuardPlace::PAGE, [this](bool) { Q_EMIT stopClicked(); });
    fext::SafeConnect(m_undo, &QToolButton::clicked, this, GuardPlace::PAGE, [this](bool) {
        clear();
        Q_EMIT undoClicked();
    });
    fext::SafeConnect(&m_notice, &QTimer::timeout, this, GuardPlace::PAGE, [this] {
        clear();
        Q_EMIT noticeEnded();
    });
    clear();
}

void FextStatusLine::setProblemColour(bool problem)
{
    m_problem = problem;
    QPalette palette{this->palette()};
    if (problem) palette.setColor(QPalette::WindowText, ProblemColour(palette.color(QPalette::Window)));
    m_label->setPalette(palette);
}

void FextStatusLine::setRulesHide(bool hide)
{
    m_rules_hide = hide;
    if (m_cleared) clear();
}

void FextStatusLine::setRepeatsUntracked(bool untracked)
{
    m_repeats_untracked = untracked;
    if (m_cleared) clear();
}

void FextStatusLine::clear()
{
    setProblemColour(false);
    m_stop->hide();
    m_undo->hide();
    m_notice.stop();
    m_cleared = true;
    // Else the repeated copies that show again would show without a word.
    if (m_repeats_untracked) {
        m_label->setText(tr("Hide repeated texts cannot remember more texts, so copies of texts read from now on are shown."));
        show();
        return;
    }
    // Nothing on the page says otherwise that the list is not every message (a rule set long ago and forgotten).
    if (m_rules_hide) {
        m_label->setText(tr("Some messages are hidden on this computer: see Hidden and muted, and FEXT settings, in More."));
        show();
        return;
    }
    m_label->clear();
    hide();
}

void FextStatusLine::showNotice(Notice notice, int count)
{
    m_cleared = false;
    setProblemColour(false);
    m_stop->hide();
    switch (notice) {
    case Notice::HIDDEN:
        if (count == 1) {
            m_label->setText(tr("The message is hidden on this computer."));
        } else {
            m_label->setText(tr("%1 messages are hidden on this computer.").arg(fext::NumberText(count)));
        }
        break;
    case Notice::TEXT_HIDDEN:
        m_label->setText(tr("Messages with this text are hidden on this computer."));
        break;
    case Notice::MUTED:
        m_label->setText(tr("The payer is muted on this computer."));
        break;
    }
    m_undo->show();
    m_notice.start();
    show();
}

QString FextStatusLine::text() const
{
    return isHidden() ? QString{} : m_label->text();
}

void FextStatusLine::showProgress(const FextMessageModel::Progress& progress, int32_t missing_before)
{
    m_cleared = false;
    setProblemColour(false);
    m_undo->hide();
    m_notice.stop();
    const QString found{fext::NumberText(int64_t(progress.found))};
    // The messages the search could not look at in full, in sentences of their own after the main one.
    QString counts;
    if (progress.searched_in_part == 1) counts += tr(" 1 long message was searched only in part.");
    if (progress.searched_in_part > 1) counts += tr(" %1 checks covered only the start of a long message.").arg(fext::NumberText(int64_t(progress.searched_in_part)));
    if (progress.unreadable == 1) counts += tr(" 1 message could not be read.");
    if (progress.unreadable > 1) counts += tr(" %1 message reads failed.").arg(fext::NumberText(int64_t(progress.unreadable)));
    if (progress.oldest_end && progress.searched_in_part > 0) {
        counts += tr(" To check long confirmed messages in full, turn on Search whole messages in FEXT settings.");
    }
    if (progress.unconfirmed_partial) {
        counts += tr(" Long unconfirmed messages can only be searched in part. Search again after confirmation.");
    }
    const QString height{fext::NumberText(progress.oldest_height)};
    // A block time is known once the search decided a row there; until then the line names the block alone.
    const bool dated{progress.oldest_time > 0};
    if (progress.oldest_end && missing_before > 0) {
        m_label->setText(tr("%1 found. No more messages on this computer before block %2.").arg(found, fext::NumberText(missing_before)) + counts);
    } else if (progress.oldest_end && !counts.isEmpty()) {
        m_label->setText(tr("Partial results. %1 found.").arg(found) + counts);
    } else if (progress.oldest_end && m_rules_hide) {
        m_label->setText(tr("Searched every message shown on this computer: %1 found.").arg(found) + counts);
    } else if (progress.oldest_end) {
        m_label->setText(tr("Searched every message on this computer: %1 found.").arg(found) + counts);
    } else if (progress.stopped && progress.oldest_height < 0) {
        m_label->setText(tr("Search stopped. %1 found.").arg(found) + counts);
    } else if (progress.oldest_height < 0) {
        m_label->setText(tr("Searching…") + counts);
    } else if (progress.stopped && dated) {
        m_label->setText(tr("Stopped at %1 (block %2): %3 found.").arg(fext::DateText(progress.oldest_time), height, found) + counts);
    } else if (progress.stopped) {
        m_label->setText(tr("Stopped at block %1: %2 found.").arg(height, found) + counts);
    } else {
        if (!progress.growing) counts += tr(" Scroll up to search older messages.");
        if (dated) {
            m_label->setText(tr("Searched back to %1 (block %2): %3 found.").arg(fext::DateText(progress.oldest_time), height, found) + counts);
        } else {
            m_label->setText(tr("Searched back to block %1: %2 found.").arg(height, found) + counts);
        }
    }
    m_stop->setVisible(progress.growing && !progress.oldest_end && !progress.stopped);
    show();
}

void FextStatusLine::showProblem(Problem problem, int32_t height)
{
    m_cleared = false;
    setProblemColour(true);
    m_stop->hide();
    m_undo->hide();
    m_notice.stop();
    switch (problem) {
    case Problem::TXID_FORMAT:
        m_label->setText(tr("A transaction ID has 64 hexadecimal digits."));
        break;
    case Problem::TXID_NOT_FOUND:
        m_label->setText(tr("No message of this transaction is on this computer."));
        break;
    case Problem::TXID_HIDDEN:
        m_label->setText(tr("This transaction's messages are not shown: they are not text, or the list hides them."));
        break;
    case Problem::PAYER_FORMAT:
        m_label->setText(tr("This is neither an address of this network nor a script in hexadecimal."));
        break;
    case Problem::PAYER_MWEB:
        m_label->setText(tr("An MWEB address pays for no message: the payer shown is an ordinary address."));
        break;
    case Problem::BLOCK_FORMAT:
        m_label->setText(tr("Type a block height, such as 1094000, or a date, such as 2026-11-14."));
        break;
    case Problem::BLOCK_BEYOND:
        m_label->setText(tr("The FEXT record does not have block %1 yet.").arg(fext::NumberText(height)));
        break;
    case Problem::DATE_NOT_FOUND:
        m_label->setText(tr("No message on this computer is from that date or later."));
        break;
    case Problem::READ_FAILED:
        m_label->setText(tr("The FEXT record could not be read. Try again."));
        break;
    case Problem::NO_RECORD:
        m_label->setText(tr("The FEXT record is not open yet."));
        break;
    case Problem::MESSAGES_FULL:
        m_label->setText(tr("The list of hidden messages is full: show some again in Hidden and muted, or hide such messages by their "
                            "text, their payer or a rule of FEXT settings."));
        break;
    case Problem::PAYERS_FULL:
        m_label->setText(tr("The list of muted payers is full: unmute some in Hidden and muted, or hide such messages by their text or "
                            "a rule of FEXT settings."));
        break;
    case Problem::TEXTS_FULL:
        m_label->setText(tr("The list of hidden texts is full: show some again in Hidden and muted, or hide such messages by their "
                            "payer or a rule of FEXT settings."));
        break;
    case Problem::NOT_SAVED:
        m_label->setText(tr("The hidden and muted lists could not be saved on this computer; the change holds until FEXT closes."));
        break;
    }
    show();
}
