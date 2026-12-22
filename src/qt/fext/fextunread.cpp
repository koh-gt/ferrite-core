// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <qt/fext/fextunread.h>

#include <algorithm>

void FextUnreadCount::start(int32_t seen_tip, const std::vector<MessageId>& seen_unconfirmed)
{
    reset();
    m_counting = true;
    m_seen_tip = seen_tip;
    m_tip = seen_tip;
    m_known.insert(seen_unconfirmed.begin(), seen_unconfirmed.end());
}

void FextUnreadCount::reset()
{
    m_counting = false;
    m_seen_tip = -1;
    m_tip = -1;
    m_known.clear();
    m_count = 0;
    m_cut = false;
}

bool FextUnreadCount::add(const MessageId& id)
{
    // At MAX_COUNT nothing more is counted, and nothing more needs to be remembered.
    if (m_count >= MAX_COUNT || !m_known.insert(id).second) return false;
    ++m_count;
    return true;
}

bool FextUnreadCount::confirmedArrived(const MessageId* id)
{
    if (!m_counting) return false;
    if (id) return add(*id);
    if (m_cut || m_count >= MAX_COUNT) return false;
    m_cut = true;
    return true;
}

void FextUnreadCount::tipRead(int32_t height)
{
    if (m_counting) m_tip = std::max(m_tip, height);
}

bool FextUnreadCount::unconfirmedArrived(const MessageId& id)
{
    return m_counting && add(id);
}
