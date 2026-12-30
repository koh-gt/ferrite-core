// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <qt/fext/fextfeedialog.h>

#include <qt/fext/fextstyle.h>
#include <qt/fext/fexttexts.h>
#include <qt/fext/safeconnect.h>

#include <algorithm>
#include <cmath>

#include <QDoubleSpinBox>
#include <QHBoxLayout>
#include <QLabel>
#include <QPalette>
#include <QPushButton>
#include <QRadioButton>
#include <QSize>
#include <QVBoxLayout>

namespace {

using fext::GuardPlace;

constexpr int DIALOG_WIDTH{520};
constexpr int DIALOG_LETTERS{68};
//! The lines that the longest text under the box takes: the one of a fee above -maxtxfee.
constexpr int ESTIMATE_LINES{3};
//! The box takes atoms for a virtual byte with three decimals, which is atoms for 1,000 of them.
constexpr int RATE_DECIMALS{3};
//! The highest rate that can be typed, in atoms for a virtual byte: nearly a whole coin for each.
constexpr double MAX_RATE{99999999.0};

QLabel* PlainLabel(QWidget* parent)
{
    QLabel* const label{new QLabel(parent)};
    label->setTextFormat(Qt::PlainText);
    label->setTextInteractionFlags(Qt::NoTextInteraction);
    label->setWordWrap(true);
    return label;
}

//! What `vsize` virtual bytes cost at `rate`, as CFeeRate::GetFee.
CAmount FeeOf(CAmount rate, int64_t vsize)
{
    return rate * vsize / 1000;
}

} // namespace

FextFeeDialog::FextFeeDialog(const fext::FeeFacts& facts, CAmount rate, int64_t message_bytes, const std::function<QString(CAmount)>& amount, QWidget* parent)
    : QDialog(parent), m_facts(facts), m_message_bytes(message_bytes), m_amount(amount), m_wallet_rate(new QRadioButton(this)),
      m_own_rate(new QRadioButton(this)), m_rate(new QDoubleSpinBox(this)), m_per_kvb(PlainLabel(this)), m_estimate(PlainLabel(this)),
      m_ok(new QPushButton(this))
{
    setWindowTitle(tr("The fee of the next message"));
    setAccessibleName(tr("The fee of the next message"));
    QVBoxLayout* const layout{new QVBoxLayout(this)};
    if (m_facts.wallet_rate > 0) {
        m_wallet_rate->setText(tr("The wallet's own fee rate, now %1 atom/vB").arg(fext::RateNumberText(m_facts.wallet_rate)));
    } else {
        m_wallet_rate->setText(tr("The wallet's own fee rate, which it cannot tell now"));
    }
    m_wallet_rate->setAccessibleName(tr("The wallet's own fee rate"));
    layout->addWidget(m_wallet_rate);

    QHBoxLayout* const own{new QHBoxLayout};
    m_own_rate->setText(tr("This fee rate:"));
    m_own_rate->setAccessibleName(tr("A fee rate of your choice"));
    own->addWidget(m_own_rate);
    m_rate->setDecimals(RATE_DECIMALS);
    // Below what the node takes a rate can be typed, so that the line under it can say what is wrong.
    m_rate->setRange(0, MAX_RATE);
    m_rate->setGroupSeparatorShown(true);
    m_rate->setSuffix(tr(" atom/vB"));
    m_rate->setAccessibleName(tr("Fee rate in atoms for a virtual byte"));
    const CAmount start{rate != 0 ? rate : std::max(m_facts.wallet_rate, m_facts.lowest_rate)};
    m_rate->setValue(double(start) / 1000);
    own->addWidget(m_rate);
    m_per_kvb->setObjectName(QStringLiteral("perKvbLabel"));
    own->addWidget(m_per_kvb, 1);
    layout->addLayout(own);

    m_estimate->setObjectName(QStringLiteral("estimateLabel"));
    m_estimate->setAlignment(Qt::AlignLeft | Qt::AlignTop);
    // Room for the longest text it can get, so that the dialog stays as it is while a rate is typed.
    m_estimate->setMinimumHeight(ESTIMATE_LINES * fontMetrics().lineSpacing());
    layout->addWidget(m_estimate);
    QLabel* const hint{PlainLabel(this)};
    hint->setObjectName(QStringLiteral("hintLabel"));
    hint->setText(tr("While blocks are full, miners take the transactions with the highest fee rates first. A higher rate does not help a message that "
                     "nodes or miners refuse for its length.\n\n"
                     "The rate you choose is for one message: the one after it pays the wallet's own rate again."));
    layout->addWidget(hint);
    layout->addStretch(1);

    QHBoxLayout* const buttons{new QHBoxLayout};
    buttons->addStretch(1);
    m_ok->setText(tr("OK"));
    m_ok->setAccessibleName(tr("OK"));
    m_ok->setDefault(true);
    buttons->addWidget(m_ok);
    QPushButton* const cancel{new QPushButton(this)};
    cancel->setText(tr("Cancel"));
    cancel->setAccessibleName(tr("Cancel"));
    cancel->setAutoDefault(false);
    buttons->addWidget(cancel);
    layout->addLayout(buttons);

    (rate != 0 ? m_own_rate : m_wallet_rate)->setChecked(true);
    fext::SafeConnect(m_own_rate, &QRadioButton::toggled, this, GuardPlace::PAGE, [this](bool own_rate) {
        updateEstimate();
        if (own_rate) {
            m_rate->setFocus();
            m_rate->selectAll();
        }
    });
    fext::SafeConnect(m_rate, static_cast<void (QDoubleSpinBox::*)(double)>(&QDoubleSpinBox::valueChanged), this, GuardPlace::PAGE, [this](double) { updateEstimate(); });
    fext::SafeConnect(m_ok, &QPushButton::clicked, this, GuardPlace::PAGE, [this](bool) { accept(); });
    fext::SafeConnect(cancel, &QPushButton::clicked, this, GuardPlace::PAGE, [this](bool) { reject(); });
    updateEstimate();
    (rate != 0 ? static_cast<QWidget*>(m_rate) : m_wallet_rate)->setFocus();
    // As wide as its texts need, which on large fonts is more than usual.
    const int width{std::max(DIALOG_WIDTH, DIALOG_LETTERS * fontMetrics().averageCharWidth())};
    const QSize size_needed{width, layout->totalHeightForWidth(width)};
    setMinimumSize(size_needed);
    resize(size_needed);
}

CAmount FextFeeDialog::rate() const
{
    return m_own_rate->isChecked() ? CAmount(std::llround(m_rate->value() * 1000)) : 0;
}

void FextFeeDialog::updateEstimate()
{
    const bool own{m_own_rate->isChecked()};
    const CAmount typed{CAmount(std::llround(m_rate->value() * 1000))};
    const CAmount rate{own ? typed : m_facts.wallet_rate};
    const int64_t vsize{m_message_bytes + fext::TYPICAL_REST_OF_TRANSACTION};
    const CAmount fee{FeeOf(rate, vsize)};
    m_rate->setEnabled(own);
    m_per_kvb->setEnabled(own);
    m_per_kvb->setText(tr("%1 for 1,000 vB").arg(m_amount(typed)));

    // 0 would mean the wallet's own rate, also with a node that takes transactions without a fee.
    const CAmount lowest_rate{std::max<CAmount>(m_facts.lowest_rate, 1)};
    const bool too_low{own && rate < lowest_rate};
    const bool too_high{own && m_message_bytes > 0 && fee > m_facts.max_fee};
    const bool high{own && m_message_bytes > 0 && fee >= fext::HIGH_FEE};
    QPalette palette{this->palette()};
    if (too_low || too_high || high) palette.setColor(QPalette::WindowText, fext::ProblemColour(palette.color(QPalette::Window)));
    m_estimate->setPalette(palette);
    if (too_low) {
        m_estimate->setText(tr("This node takes %1 atom/vB or more now.").arg(fext::RateNumberText(lowest_rate)));
    } else if (too_high) {
        m_estimate->setText(tr("The message of %1 bytes in the box would cost about %2, and the wallet pays at most %3 for one transaction (-maxtxfee).")
                                .arg(fext::NumberText(m_message_bytes), m_amount(fee), m_amount(m_facts.max_fee)));
    } else if (m_message_bytes == 0) {
        m_estimate->setText(tr("Write the message first to see here what it would cost. The fee is shown before anything is sent."));
    } else if (rate == 0) {
        m_estimate->setText(tr("The fee is shown before anything is sent."));
    } else if (high) {
        m_estimate->setText(tr("That is a high fee: about %1 for the message of %2 bytes in the box. The exact fee is shown before anything is sent.")
                                .arg(m_amount(fee), fext::NumberText(m_message_bytes)));
    } else {
        m_estimate->setText(tr("About %1 for the message of %2 bytes in the box. The exact fee is shown before anything is sent.")
                                .arg(m_amount(fee), fext::NumberText(m_message_bytes)));
    }
    m_ok->setEnabled(!too_low && !too_high);
}
