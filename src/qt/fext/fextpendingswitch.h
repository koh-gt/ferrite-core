// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QT_FEXT_FEXTPENDINGSWITCH_H
#define BITCOIN_QT_FEXT_FEXTPENDINGSWITCH_H

#include <QElapsedTimer>

/**
 * What a switch of the OP_RETURN index shows (keep the record; show unconfirmed messages) while the index has not
 * carried out the user's choice yet. A switch of the index never acts inside its call: a thread of the index does
 * the work later, and the page hears of it through a notification. Until then the switch shows the user's choice;
 * once the index reports the same, or after HOLD_MS whatever it reports, it shows what the index reports. So the
 * switch neither jumps back while the index works nor claims for long what the index did not do (the index
 * ignores a switch it cannot make, and then nothing is reported: the page shows the facts again when the hold has
 * ended).
 *
 * A value; GUI thread only.
 */
class FextPendingSwitch
{
public:
    //! How long the user's choice is shown while the index reports otherwise.
    static constexpr int HOLD_MS{3000};

    //! The user chose `value`.
    void request(bool value)
    {
        m_waiting = true;
        m_value = value;
        m_since.start();
    }

    //! What the switch shows, given what the index reports now.
    bool shown(bool reported)
    {
        if (m_waiting && (reported == m_value || m_since.elapsed() > HOLD_MS)) m_waiting = false;
        return m_waiting ? m_value : reported;
    }

private:
    bool m_waiting{false};
    bool m_value{false};
    QElapsedTimer m_since;
};

#endif // BITCOIN_QT_FEXT_FEXTPENDINGSWITCH_H
