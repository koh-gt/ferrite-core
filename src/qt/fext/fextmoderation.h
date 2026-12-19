// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QT_FEXT_FEXTMODERATION_H
#define BITCOIN_QT_FEXT_FEXTMODERATION_H

#include <fext/moderation.h>
#include <script/script.h>
#include <span.h>
#include <uint256.h>

#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include <QObject>
#include <QString>

/**
 * The FEXT tab's hidden and muted lists, as the page keeps them and as they are stored (fext/moderation.h tells what
 * they are and the format of their files).
 *
 * The files are in the tab's own directory (the data directory's "fext"): hidden-messages, muted-payers,
 * hidden-texts, and text-key, the key of the hidden texts' hashes. They are the user's: each is written whole at
 * every change, atomically (QSaveFile writes a file beside it and renames it over the old one, so a crash leaves the
 * old file or the new one, never a part), readable and writable by its owner alone; the directory, when made here, is
 * its owner's alone too. With Qt before 5.10 (and where the system has no unnamed temporary files) the file QSaveFile
 * writes beside a list has a name, "<list>.XXXXXX" with six random letters and digits, and a program killed inside a
 * write leaves it there: a part of a list, never read. It is not deleted: nothing tells it from a copy the user made
 * under such a name, and the store deletes no file; it may be deleted by hand. Only one program holds a data
 * directory at a time (the node's lock of it), so no other program writes them meanwhile.
 *
 * Reading, when the page is handed the index. A file is read only when it is a regular file: a symbolic link, a FIFO,
 * a device or a directory is not opened (a read could block, or reach another file), not renamed and not written in
 * this run, and its list is not used. At most its list's bound (fext::MaxFileBytes) plus one byte is read, whatever its
 * size says. A file made by a newer version of the format (fext::MadeByNewerVersion) is left as it is too, for that
 * version. Any other file that cannot be read whole or is not exactly the format is set aside: renamed to
 * "<name>.bad-<seconds since 1970>", never deleted, and the list starts empty. When it cannot even be renamed, it is
 * left as it is. A list left as it is is not written for the rest of the run, so that nothing the user had is
 * overwritten; setAside() names every such file, and why, for the page's banner. The key is made once, from the
 * strong random source, when there is none (a damaged one is set aside, and with it the hidden texts made with it), and
 * written with the first hidden text: nothing is written, and the directory is not made, before the user hides or
 * mutes something.
 *
 * Changes. Hiding and muting add to the end of a list, unhiding removes entries; a list that holds its bound refuses
 * more (FULL). Every change writes its file, rebuilds the sets the loader uses (set()), with the version of the list
 * changed grown (ModerationSet), and signals changed(). Costs per change, on the GUI thread: time linear in the list
 * changed (the write, and the page's comparison of the rules, which skips the lists of the same version) and in all
 * the lists (their sets), at most MAX_HIDDEN_MESSAGES entries each; moderation.h states the figures at the bounds.
 *
 * GUI thread only.
 */
class FextModeration : public QObject
{
    Q_OBJECT

public:
    explicit FextModeration(QObject* parent = nullptr);

    /**
     * Reads the lists from `directory`, once, as the top of this file says; an empty directory keeps them in memory
     * only (and the key is made for this run). Signals changed().
     */
    void load(const QString& directory);

    //! A file whose list is not used in this run, and why: the name it was set aside as, or its own name.
    struct SetAside {
        enum class Why : uint8_t {
            SET_ASIDE,   //!< damaged: renamed "<name>.bad-<seconds since 1970>"
            NOT_RENAMED, //!< damaged, and could not be renamed: left as it is
            NEWER,       //!< made by a newer version of the format: left as it is
            NOT_REGULAR, //!< a symbolic link, a directory, a FIFO or a device: left as it is, unopened
        };
        QString name;
        Why why{Why::SET_ASIDE};
    };
    const std::vector<SetAside>& setAside() const { return m_set_aside; }

    const std::vector<fext::HiddenMessage>& messages() const { return m_messages; }
    const std::vector<fext::MutedPayer>& payers() const { return m_payers; }
    const std::vector<fext::HiddenText>& texts() const { return m_texts; }
    //! The lists as the loader uses them; never null.
    std::shared_ptr<const fext::ModerationSet> set() const { return m_set; }

    enum class Change {
        DONE,    //!< the list changed
        ALREADY, //!< it held every entry already
        FULL,    //!< it holds its bound: nothing was added
    };
    //! Hides messages: all of them, or none when the list would hold more than its bound.
    Change hideMessages(const std::vector<fext::HiddenMessage>& messages);
    Change mutePayer(const CScript& script);
    Change hideText(uint64_t hash, const std::string& sample);
    //! Show again: the entries named; those not in the list are left alone.
    void unhideMessages(const std::vector<std::pair<uint256, uint32_t>>& ids);
    void unmutePayers(const std::vector<CScript>& scripts);
    void unhideTexts(const std::vector<uint64_t>& hashes);
    /**
     * "Hide repeated texts" was switched on: the loader is to forget the texts it met (ModerationSet::
     * repeated_epoch), so that the copies it shows are those it meets first from now on. Signals changed().
     */
    void restartRepeated();

    //! Whether the last write of a list failed: the change holds in memory until the program ends.
    bool saveFailed() const { return m_save_failed; }

    //! For tests: the clock the "added" times come from.
    void setClockForTest(std::function<int64_t()> clock) { m_clock = std::move(clock); }

Q_SIGNALS:
    //! A list, or the key, changed (also when load() read them).
    void changed();

private:
    //! The file of a list.
    QString pathOf(fext::ListKind kind) const;
    //! What reading a list's file found.
    enum class FileRead {
        MISSING,     //!< no file (a list not made yet)
        READ,        //!< `bytes` holds the whole file
        NOT_REGULAR, //!< not a regular file: not opened
        FAILED,      //!< it could not be read whole, or holds more than such a list can take (`bytes` holds the start)
    };
    //! Reads a file into `bytes` as the top of this file says.
    FileRead readFile(fext::ListKind kind, QByteArray& bytes) const;
    //! Reads a list with `parse`: a missing file is an empty list; a file made by a newer version, or not a regular
    //! file, is left alone; another that cannot be parsed is set aside. Whether the list was read.
    bool readList(fext::ListKind kind, const std::function<bool(Span<const unsigned char>)>& parse);
    //! Sets a damaged file aside, as the top of this file says, and notes it for setAside().
    void setFileAside(fext::ListKind kind);
    //! Leaves a file as it is, its list unused and not written in this run, and notes it for setAside().
    void leaveAlone(fext::ListKind kind, SetAside::Why why);
    //! Writes a list's file (nothing without a directory, or for a list that stays as it was found); false when it
    //! could not be written.
    bool save(fext::ListKind kind);
    //! Builds the sets of set() from the lists, signals changed() and writes `kind`.
    void commit(fext::ListKind kind);
    void rebuildSet();
    int64_t now() const;

    QString m_directory;
    bool m_loaded{false};
    std::vector<fext::HiddenMessage> m_messages;
    std::vector<fext::MutedPayer> m_payers;
    std::vector<fext::HiddenText> m_texts;
    fext::TextKey m_key;
    uint64_t m_repeated_epoch{1};
    //! The version of each list (ListKind order: hidden messages, muted payers, hidden texts), ModerationSet's.
    std::array<uint64_t, 3> m_versions{};
    std::shared_ptr<const fext::ModerationSet> m_set;
    std::vector<SetAside> m_set_aside;
    //! The lists whose damaged file could not be set aside: never written in this run.
    std::array<bool, 4> m_kept_as_found{};
    //! The key was made in this run and is not written yet (it is, with the first hidden text).
    bool m_key_unsaved{false};
    bool m_save_failed{false};
    std::function<int64_t()> m_clock;
};

#endif // BITCOIN_QT_FEXT_FEXTMODERATION_H
