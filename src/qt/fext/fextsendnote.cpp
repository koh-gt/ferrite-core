// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <qt/fext/fextsendnote.h>

#include <fext/text.h>
#include <qt/fext/displaytext.h>
#include <qt/fext/fextstyle.h>
#include <qt/fext/fexttexts.h>
#include <qt/fext/safeconnect.h>

#include <algorithm>
#include <cstdint>
#include <utility>

#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QPalette>
#include <QPushButton>
#include <QTextDocument>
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

constexpr size_t FextSendNote::MAX_BYTES;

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
    m_edit->setAccessibleName(tr("Public note of this payment"));
    m_edit->setToolTip(tr("Goes into the chain with this payment, in an OP_RETURN output. Everyone can read it beside the addresses and amounts of the payment, "
                          "and nobody can change it or take it back."));
    row->addWidget(m_edit, 1);
    m_counter->setObjectName(QStringLiteral("fextSendNoteCounter"));
    row->addWidget(m_counter);
    layout->addLayout(row);
    QHBoxLayout* const problem_row{new QHBoxLayout};
    m_problem->setObjectName(QStringLiteral("fextSendNoteProblem"));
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
    return std::min(MAX_BYTES, m_facts.max_bytes);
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
        return tr("The note has %1 bytes, and at most %2 go with a payment. The FEXT tab sends longer messages.")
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
    m_counter->setText(tr("%1 of %2 bytes").arg(fext::NumberText(int64_t(isBlank() ? 0 : m_typed.bytes.size())), fext::NumberText(int64_t(maxBytes()))));
    const QString text{problem()};
    QPalette palette{this->palette()};
    palette.setColor(QPalette::WindowText, fext::ProblemColour(palette.color(QPalette::Window)));
    m_problem->setPalette(palette);
    fext::SetPlain(*m_problem, fext::DataText(text));
    m_problem->setVisible(!text.isEmpty());
    m_remove->setVisible(m_facts.state == PublishState::READY && m_typed.refused > 0);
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
