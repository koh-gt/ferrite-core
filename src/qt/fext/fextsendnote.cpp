// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <qt/fext/fextsendnote.h>

#include <fext/text.h>
#include <qt/fext/displaytext.h>
#include <qt/fext/fextstyle.h>
#include <qt/fext/fexttexts.h>
#include <qt/fext/fexttextview.h>
#include <qt/fext/safeconnect.h>

#include <algorithm>
#include <cstdint>
#include <limits>
#include <utility>

#include <QApplication>
#include <QCheckBox>
#include <QDesktopWidget>
#include <QDialog>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QPalette>
#include <QPushButton>
#include <QScrollArea>
#include <QTextDocument>
#include <QTimer>
#include <QVBoxLayout>

namespace {

using fext::GuardPlace;
using fext::PublishState;

QLabel* PlainLabel(QWidget* parent)
{
    QLabel* const label{new QLabel(parent)};
    label->setTextFormat(Qt::PlainText);
    label->setTextInteractionFlags(Qt::NoTextInteraction);
    return label;
}

//! The text as a field of one line shows it: each character of a line break and each tab is a space.
QString OneLine(QString text)
{
    for (QChar& c : text) {
        const ushort unit{c.unicode()};
        if ((unit >= 0x09 && unit <= 0x0D) || unit == 0x85 || unit == QChar::LineSeparator || unit == QChar::ParagraphSeparator) c = QLatin1Char(' ');
    }
    return text;
}

} // namespace

QString FextSendNote::LongNoteWarning()
{
    return tr("The whole payment may never confirm. Nodes that relay only 80 bytes reject it even at a higher fee. "
              "A higher fee can make it more attractive to miners that accept longer notes. "
              "Consider 1 to 100 FEC, or up to 500 FEC for a very large note. Your chosen fee rate stays the same.");
}

bool FextSendNote::Confirm(QWidget* parent, const QString& wallet, const QStringList& recipients,
                           const std::vector<unsigned char>& bytes, CAmount fee, CAmount total, int delay,
                           const std::function<QString(CAmount)>& amount)
{
    QDialog dialog(parent);
    dialog.setObjectName(QStringLiteral("fextPaymentReview"));
    dialog.setWindowTitle(tr("Confirm payment"));
    auto* layout = new QVBoxLayout(&dialog);
    auto* area = new QScrollArea(&dialog);
    area->setWidgetResizable(true);
    auto* details = new QWidget(area);
    auto* contents = new QVBoxLayout(details);
    const auto line = [](QVBoxLayout* box, const QString& text) {
        QLabel* const label{PlainLabel(box->parentWidget())};
        label->setWordWrap(true);
        fext::SetPlain(*label, fext::DataText(text));
        box->addWidget(label);
        return label;
    };
    line(contents, tr("From wallet %1").arg(wallet));
    for (const auto& recipient : recipients) line(contents, recipient);
    if (!bytes.empty()) {
        line(contents, tr("Public note (%1 bytes). Anyone can read it. It cannot be removed.").arg(fext::NumberText(int64_t(bytes.size()))));
        auto* text = new FextTextView(details);
        std::vector<uint32_t> decoded;
        fext::DecodeUtf8(bytes, decoded);
        text->showBlocks(fext::MakeDisplayBlocks(fext::DisplayMap(decoded, fext::DisplayMode::ONE_LINE), std::numeric_limits<size_t>::max(), 2048));
        text->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Ignored);
        text->setMinimumHeight(4 * text->fontMetrics().lineSpacing());
        contents->addWidget(text, 1);
    }
    const bool long_note{bytes.size() > fext::LEGACY_RELAY_BYTES};
    area->setWidget(details);
    layout->addWidget(area, 1);
    QLabel* warning{nullptr};
    if (long_note) {
        // The note and recipients may scroll. Keep the consequence of sending visible beside the ticks.
        warning = line(layout, LongNoteWarning());
        warning->setObjectName(QStringLiteral("paymentWarning"));
        QPalette palette{warning->palette()};
        palette.setColor(QPalette::WindowText, fext::ProblemColour(palette.color(QPalette::Window)));
        warning->setPalette(palette);
    }
    line(layout, tr("Transaction fee %1").arg(amount(fee)));
    auto* debit = line(layout, tr("Total including fee %1").arg(amount(total)));
    QFont font{debit->font()};
    font.setBold(true);
    debit->setFont(font);

    auto* risk = long_note ? new QCheckBox(tr("I understand that the whole payment may never confirm."), &dialog) : nullptr;
    auto* high = fee >= fext::HIGH_FEE ? new QCheckBox(tr("I want to pay a fee of %1 for this payment.").arg(amount(fee)), &dialog) : nullptr;
    auto* send = new QPushButton(&dialog);
    send->setObjectName(QStringLiteral("confirmPayment"));
    send->setAutoDefault(false);
    auto* cancel = new QPushButton(tr("Cancel"), &dialog);
    cancel->setDefault(true);
    QTimer timer;
    const auto ready = [&] { return delay <= 0 && (!risk || risk->isChecked()) && (!high || high->isChecked()); };
    const auto update = [&] {
        send->setEnabled(ready());
        if (delay > 0) send->setText(tr("Send (%1)").arg(delay));
        else send->setText(tr("Send"));
    };
    for (auto* box : {risk, high}) {
        if (!box) continue;
        box->setObjectName(box == risk ? QStringLiteral("longNoteCheck") : QStringLiteral("highFeeCheck"));
        layout->addWidget(box);
        fext::SafeConnect(box, &QCheckBox::toggled, &dialog, GuardPlace::PAGE, [&](bool) { update(); });
    }
    auto* buttons = new QHBoxLayout;
    buttons->addStretch();
    buttons->addWidget(send);
    buttons->addWidget(cancel);
    layout->addLayout(buttons);
    bool approved{false};
    fext::SafeConnect(send, &QPushButton::clicked, &dialog, GuardPlace::PAGE, [&](bool) {
        if (!ready()) return;
        approved = true;
        dialog.accept();
    });
    fext::SafeConnect(cancel, &QPushButton::clicked, &dialog, GuardPlace::PAGE, [&](bool) { dialog.reject(); });
    fext::SafeConnect(&timer, &QTimer::timeout, &dialog, GuardPlace::PAGE, [&] {
        if (--delay <= 0) timer.stop();
        update();
    });
    update();
    if (delay > 0) timer.start(1000);
    cancel->setFocus();
    const QRect screen{QApplication::desktop()->availableGeometry(parent)};
    const int width{std::max(std::min(640, screen.width()), layout->minimumSize().width())};
    if (warning) {
        // On low screens Qt may otherwise shrink a wrapped label below its height for this width.
        const QMargins margins{layout->contentsMargins()};
        warning->setMinimumHeight(warning->heightForWidth(width - margins.left() - margins.right()));
        dialog.setMinimumWidth(width);
        area->setMinimumHeight(2 * warning->fontMetrics().lineSpacing());
    }
    dialog.resize(width, std::min(long_note ? 500 : 320, screen.height() - 40));
    return dialog.exec() == QDialog::Accepted && approved && ready();
}

FextSendNote::FextSendNote(std::function<fext::PublishFacts()> facts, QWidget* parent)
    : QWidget(parent), m_facts_source(std::move(facts)), m_edit(new QLineEdit(this)), m_counter(PlainLabel(this)),
      m_problem(PlainLabel(this)), m_remove(new QPushButton(this))
{
    setObjectName(QStringLiteral("fextSendNote"));
    QVBoxLayout* const layout{new QVBoxLayout(this)};
    layout->setContentsMargins(0, 0, 0, 0);
    QHBoxLayout* const row{new QHBoxLayout};
    QLabel* const name{PlainLabel(this)};
    name->setText(tr("Public &note:"));
    name->setBuddy(m_edit);
    row->addWidget(name);
    m_edit->setObjectName(QStringLiteral("fextSendNoteEdit"));
    // The QLineEdit default truncates a paste at 32,767 UTF-16 units. Let the byte check report overflow.
    m_edit->setMaxLength(std::numeric_limits<int>::max());
    m_edit->setAccessibleName(tr("Public note of this payment"));
    m_edit->setToolTip(tr("Goes into the chain with this payment, in an OP_RETURN output. Everyone can read it beside the addresses and amounts of the payment, "
                          "and nobody can change it or take it back."));
    row->addWidget(m_edit, 1);
    m_counter->setObjectName(QStringLiteral("fextSendNoteCounter"));
    row->addWidget(m_counter);
    layout->addLayout(row);
    QHBoxLayout* const problem_row{new QHBoxLayout};
    m_problem->setObjectName(QStringLiteral("fextSendNoteProblem"));
    m_problem->setAlignment(Qt::AlignLeft | Qt::AlignTop);
    m_problem->setWordWrap(true);
    m_problem->hide();
    problem_row->addWidget(m_problem, 1);
    m_remove->setText(tr("Remove them"));
    m_remove->setAccessibleName(tr("Remove the characters that FEXT does not send from the note"));
    m_remove->setAutoDefault(false);
    m_remove->hide();
    problem_row->addWidget(m_remove, 0, Qt::AlignTop);
    layout->addLayout(problem_row);

    fext::SafeConnect(m_edit, &QLineEdit::textChanged, this, GuardPlace::PAGE, [this](const QString&) { textChanged(); });
    fext::SafeConnect(m_remove, &QPushButton::clicked, this, GuardPlace::PAGE, [this](bool) {
        const QString kept{fext::WithoutRefused(OneLine(m_edit->text()))};
        // Typed over the text, so that Ctrl+Z brings it back.
        m_edit->selectAll();
        m_edit->insert(kept);
        m_edit->setFocus();
    });
    refresh();
}

size_t FextSendNote::maxBytes() const
{
    return m_facts.max_bytes;
}

void FextSendNote::resizeEvent(QResizeEvent* event)
{
    QWidget::resizeEvent(event);
    fext::Guard(GuardPlace::PAGE, [this] { updateProblemHeight(); });
}

void FextSendNote::showEvent(QShowEvent* event)
{
    QWidget::showEvent(event);
    fext::Guard(GuardPlace::PAGE, [this] { refresh(); });
}

void FextSendNote::refresh()
{
    m_facts = m_facts_source();
    m_edit->setEnabled(m_facts.state == PublishState::READY);
    if (m_facts.state == PublishState::WATCH_ONLY) {
        m_edit->setPlaceholderText(tr("Not in a wallet without private keys"));
    } else if (m_facts.state == PublishState::DATA_OFF) {
        m_edit->setPlaceholderText(tr("Off: this node was started with -datacarrier=0 or a -datacarriersize that is too small"));
    } else {
        m_edit->setPlaceholderText(tr("Optional. Everyone can read it, and nobody can take it back."));
    }
    textChanged();
}

void FextSendNote::textChanged()
{
    m_typed = fext::ReadMessage(OneLine(m_edit->text()), maxBytes());
    updateTexts();
}

QString FextSendNote::problem() const
{
    if (isBlank()) return {};
    switch (m_facts.state) {
    case PublishState::WATCH_ONLY:
        return tr("A wallet without private keys sends no note with a payment. Remove the note.");
    case PublishState::DATA_OFF:
        return tr("This node sends no note with a payment. Remove the note.");
    default:
        break;
    }
    if (m_typed.bytes.size() > maxBytes()) {
        return tr("The note has %1 bytes, and at most %2 go with a payment. Shorten it before sending.")
            .arg(fext::NumberText(int64_t(m_typed.bytes.size())), fext::NumberText(int64_t(maxBytes())));
    }
    if (m_typed.refused > 0) {
        return tr("FEXT does not send control characters or invisible characters, and the note holds %1.").arg(fext::NumberText(int64_t(m_typed.refused)));
    }
    return {};
}

void FextSendNote::updateTexts()
{
    m_counter->setVisible(m_facts.state == PublishState::READY);
    const size_t size{isBlank() ? 0 : m_typed.bytes.size()};
    const size_t limit{size <= fext::LEGACY_RELAY_BYTES ? std::min(fext::LEGACY_RELAY_BYTES, maxBytes()) : maxBytes()};
    m_counter->setText(tr("%1 of %2 bytes").arg(fext::NumberText(int64_t(size)), fext::NumberText(int64_t(limit))));
    QString text{problem()};
    if (text.isEmpty() && size > fext::LEGACY_RELAY_BYTES) text = LongNoteWarning();
    QPalette palette{this->palette()};
    palette.setColor(QPalette::WindowText, fext::ProblemColour(palette.color(QPalette::Window)));
    m_problem->setPalette(palette);
    fext::SetPlain(*m_problem, fext::DataText(text));
    m_problem->setVisible(!text.isEmpty());
    m_remove->setVisible(m_facts.state == PublishState::READY && m_typed.refused > 0);
    updateProblemHeight();
}

void FextSendNote::updateProblemHeight()
{
    if (m_problem->isHidden()) {
        m_problem->setMinimumHeight(0);
        return;
    }
    int label_width{width()};
    if (!m_remove->isHidden()) {
        label_width -= m_remove->sizeHint().width() + layout()->spacing();
    }
    if (label_width > 0) {
        m_problem->setMinimumHeight(m_problem->heightForWidth(label_width));
    }
}

void FextSendNote::clear()
{
    m_edit->clear();
}

void FextSendNote::Describe(const std::vector<unsigned char>& note, QString& informative, QString& detailed)
{
    std::vector<uint32_t> decoded;
    fext::DecodeUtf8(note, decoded);
    const QString shown{fext::MakeDisplayText(fext::DisplayMap(decoded, fext::DisplayMode::ONE_LINE)).text()};
    const QString about{tr("A public note of %1 bytes goes with this payment. Everyone can read it, and nobody can take it back:").arg(fext::NumberText(int64_t(note.size())))};
    const auto add = [&](QString& text) {
        if (!text.isEmpty()) text += QStringLiteral("\n\n");
        text += about + QLatin1Char('\n') + shown;
    };
    QString with_note{informative};
    add(with_note);
    if (Qt::mightBeRichText(with_note)) {
        add(detailed);
    } else {
        informative = with_note;
    }
}
