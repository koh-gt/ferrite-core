// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <qt/fext/fextmoderation.h>

#include <random.h>

#include <algorithm>
#include <set>

#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileDevice>
#include <QFileInfo>
#include <QSaveFile>

namespace {

using fext::ListKind;

//! The files' names in the tab's directory.
QString FileName(ListKind kind)
{
    switch (kind) {
    case ListKind::HIDDEN_MESSAGES:
        return QStringLiteral("hidden-messages");
    case ListKind::MUTED_PAYERS:
        return QStringLiteral("muted-payers");
    case ListKind::HIDDEN_TEXTS:
        return QStringLiteral("hidden-texts");
    case ListKind::TEXT_KEY:
        return QStringLiteral("text-key");
    }
    return {};
}

size_t Slot(ListKind kind)
{
    return size_t(kind);
}

//! Read and write for the owner alone: the lists tell what a user does not want to see.
constexpr QFileDevice::Permissions OWNER_ONLY{QFileDevice::ReadOwner | QFileDevice::WriteOwner};
constexpr QFileDevice::Permissions OWNER_ONLY_DIRECTORY{QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner};

Span<const unsigned char> BytesOf(const QByteArray& bytes)
{
    return {reinterpret_cast<const unsigned char*>(bytes.constData()), size_t(bytes.size())};
}

fext::TextKey NewKey()
{
    unsigned char bytes[16];
    GetStrongRandBytes(bytes, sizeof(bytes));
    fext::TextKey key;
    for (int i = 0; i < 8; ++i) {
        key.k0 = (key.k0 << 8) | bytes[i];
        key.k1 = (key.k1 << 8) | bytes[8 + i];
    }
    return key;
}

} // namespace

FextModeration::FextModeration(QObject* parent) : QObject(parent), m_key(NewKey())
{
    rebuildSet();
}

int64_t FextModeration::now() const
{
    return m_clock ? m_clock() : QDateTime::currentSecsSinceEpoch();
}

QString FextModeration::pathOf(ListKind kind) const
{
    return m_directory + QStringLiteral("/") + FileName(kind);
}

FextModeration::FileRead FextModeration::readFile(ListKind kind, QByteArray& bytes) const
{
    bytes.clear();
    const QString path{pathOf(kind)};
    const QFileInfo info{path};
    // A link (also one that leads to a list, or nowhere) is not a file this program wrote; a FIFO or a device would
    // block the read, or never end; a directory is no list. None is opened.
    if (info.isSymLink()) return FileRead::NOT_REGULAR;
    if (!info.exists()) return FileRead::MISSING;
    if (!info.isFile()) return FileRead::NOT_REGULAR;
    QFile file{path};
    if (!file.open(QIODevice::ReadOnly)) return FileRead::FAILED;
    // At most one byte more than such a list can take, whatever the file's size says.
    const qint64 limit{qint64(fext::MaxFileBytes(kind))};
    bytes = file.read(limit + 1);
    return file.error() == QFileDevice::NoError && bytes.size() <= limit ? FileRead::READ : FileRead::FAILED;
}

bool FextModeration::readList(ListKind kind, const std::function<bool(Span<const unsigned char>)>& parse)
{
    QByteArray bytes;
    const FileRead read{readFile(kind, bytes)};
    if (read == FileRead::MISSING) return true;
    if (read == FileRead::READ && parse(BytesOf(bytes))) return true;
    if (read == FileRead::NOT_REGULAR) {
        leaveAlone(kind, SetAside::Why::NOT_REGULAR);
    } else if (fext::MadeByNewerVersion(kind, BytesOf(bytes))) {
        leaveAlone(kind, SetAside::Why::NEWER);
    } else {
        setFileAside(kind);
    }
    return false;
}

void FextModeration::leaveAlone(ListKind kind, SetAside::Why why)
{
    m_kept_as_found[Slot(kind)] = true;
    SetAside aside;
    aside.name = FileName(kind);
    aside.why = why;
    m_set_aside.push_back(aside);
}

void FextModeration::setFileAside(ListKind kind)
{
    const QString path{pathOf(kind)};
    const QString base{path + QStringLiteral(".bad-") + QString::number(now())};
    QString target{base};
    // Never over another file: a second damaged file of the same second gets a number of its own.
    for (int n = 2; QFileInfo(target).exists() || QFileInfo(target).isSymLink(); ++n) target = base + QStringLiteral("-") + QString::number(n);
    if (!QFile::rename(path, target)) {
        // Left as it is, and not overwritten in this run.
        leaveAlone(kind, SetAside::Why::NOT_RENAMED);
        return;
    }
    SetAside aside;
    aside.name = QFileInfo(target).fileName();
    m_set_aside.push_back(aside);
}

void FextModeration::load(const QString& directory)
{
    if (m_loaded) return;
    m_loaded = true;
    m_directory = directory;
    if (!m_directory.isEmpty()) {
        // The key first: the hidden texts' file says which key its hashes were made with.
        QByteArray bytes;
        const FileRead key{readFile(ListKind::TEXT_KEY, bytes)};
        const bool key_read{key == FileRead::READ && fext::ParseTextKey(BytesOf(bytes), m_key)};
        // A key file left alone (a newer version's, or not a regular file) leaves the hidden texts made with it alone
        // too: they are not used, and neither file is written in this run.
        bool key_alone{false};
        SetAside::Why key_why{SetAside::Why::NEWER};
        if (!key_read && key != FileRead::MISSING) {
            key_alone = key == FileRead::NOT_REGULAR || fext::MadeByNewerVersion(ListKind::TEXT_KEY, BytesOf(bytes));
            if (key == FileRead::NOT_REGULAR) key_why = SetAside::Why::NOT_REGULAR;
            if (key_alone) {
                leaveAlone(ListKind::TEXT_KEY, key_why);
            } else {
                setFileAside(ListKind::TEXT_KEY);
            }
        }
        // A new key is written with the first hidden text: nothing is written until the user hides something.
        if (!key_read) {
            m_key = NewKey();
            m_key_unsaved = true;
        }
        readList(ListKind::HIDDEN_MESSAGES, [this](Span<const unsigned char> data) { return fext::ParseHiddenMessages(data, m_messages); });
        readList(ListKind::MUTED_PAYERS, [this](Span<const unsigned char> data) { return fext::ParseMutedPayers(data, m_payers); });
        if (key_alone) {
            const QFileInfo texts{pathOf(ListKind::HIDDEN_TEXTS)};
            if (texts.exists() || texts.isSymLink()) {
                leaveAlone(ListKind::HIDDEN_TEXTS, key_why);
            } else {
                m_kept_as_found[Slot(ListKind::HIDDEN_TEXTS)] = true;
            }
        } else {
            // A list made with another key (the key file was lost or damaged) hides nothing under this one: set aside.
            readList(ListKind::HIDDEN_TEXTS, [this](Span<const unsigned char> data) { return fext::ParseHiddenTexts(data, m_key, m_texts); });
        }
    }
    for (uint64_t& version : m_versions) ++version;
    rebuildSet();
    Q_EMIT changed();
}

bool FextModeration::save(ListKind kind)
{
    if (m_directory.isEmpty()) return true;
    if (m_kept_as_found[Slot(kind)]) return false;
    // The hashes of hidden texts mean something only with their key: it is written first, once.
    if (kind == ListKind::HIDDEN_TEXTS && m_key_unsaved) {
        if (!save(ListKind::TEXT_KEY)) return false;
        m_key_unsaved = false;
    }
    std::string content;
    switch (kind) {
    case ListKind::HIDDEN_MESSAGES:
        content = fext::WriteHiddenMessages(m_messages);
        break;
    case ListKind::MUTED_PAYERS:
        content = fext::WriteMutedPayers(m_payers);
        break;
    case ListKind::HIDDEN_TEXTS:
        content = fext::WriteHiddenTexts(m_texts, m_key);
        break;
    case ListKind::TEXT_KEY:
        content = fext::WriteTextKey(m_key);
        break;
    }
    // The directory, at the first write; when made here, its owner's alone.
    const QDir directory{m_directory};
    if (!directory.exists()) {
        if (!QDir().mkpath(m_directory)) return false;
        QFile::setPermissions(m_directory, OWNER_ONLY_DIRECTORY);
    }
    QSaveFile file{pathOf(kind)};
    if (!file.open(QIODevice::WriteOnly)) return false;
    // Before a byte is written, and whatever the file it replaces allowed.
    file.setPermissions(OWNER_ONLY);
    // flush() too: write() may keep the bytes in a buffer, and commit() does not say when the buffer could not be
    // written (a full disk). It would put a file that is cut off in the place of the good one.
    if (file.write(content.data(), qint64(content.size())) != qint64(content.size()) || !file.flush()) {
        file.cancelWriting();
        return false;
    }
    return file.commit();
}

void FextModeration::rebuildSet()
{
    auto set{std::make_shared<fext::ModerationSet>()};
    for (const fext::HiddenMessage& m : m_messages) set->hidden.emplace(m.txid, m.vout);
    for (const fext::MutedPayer& p : m_payers) set->muted.insert(p.script);
    for (const fext::HiddenText& t : m_texts) set->texts.insert(t.hash);
    set->key = m_key;
    set->repeated_epoch = m_repeated_epoch;
    set->hidden_version = m_versions[0];
    set->muted_version = m_versions[1];
    set->texts_version = m_versions[2];
    m_set = std::move(set);
}

void FextModeration::commit(ListKind kind)
{
    if (size_t(kind) < m_versions.size()) ++m_versions[size_t(kind)];
    m_save_failed = !save(kind);
    rebuildSet();
    Q_EMIT changed();
}

FextModeration::Change FextModeration::hideMessages(const std::vector<fext::HiddenMessage>& messages)
{
    std::vector<fext::HiddenMessage> added;
    std::set<std::pair<uint256, uint32_t>> ids;
    for (const fext::HiddenMessage& m : messages) {
        if (m_set->hidden.count(COutPoint(m.txid, m.vout)) || !ids.emplace(m.txid, m.vout).second) continue;
        added.push_back(m);
        added.back().added = now();
    }
    if (added.empty()) return Change::ALREADY;
    if (m_messages.size() + added.size() > fext::MAX_HIDDEN_MESSAGES) return Change::FULL;
    m_messages.insert(m_messages.end(), added.begin(), added.end());
    commit(ListKind::HIDDEN_MESSAGES);
    return Change::DONE;
}

FextModeration::Change FextModeration::mutePayer(const CScript& script)
{
    if (m_set->muted.count(script)) return Change::ALREADY;
    if (m_payers.size() >= fext::MAX_MUTED_PAYERS) return Change::FULL;
    m_payers.push_back({script, now()});
    commit(ListKind::MUTED_PAYERS);
    return Change::DONE;
}

FextModeration::Change FextModeration::hideText(uint64_t hash, const std::string& sample)
{
    if (m_set->texts.count(hash)) return Change::ALREADY;
    if (m_texts.size() >= fext::MAX_HIDDEN_TEXTS) return Change::FULL;
    m_texts.push_back({hash, now(), fext::CutUtf8(sample, fext::MAX_TEXT_SAMPLE_BYTES)});
    commit(ListKind::HIDDEN_TEXTS);
    return Change::DONE;
}

void FextModeration::unhideMessages(const std::vector<std::pair<uint256, uint32_t>>& ids)
{
    const std::set<std::pair<uint256, uint32_t>> gone{ids.begin(), ids.end()};
    const size_t before{m_messages.size()};
    m_messages.erase(std::remove_if(m_messages.begin(), m_messages.end(), [&](const fext::HiddenMessage& m) { return gone.count({m.txid, m.vout}) > 0; }),
                     m_messages.end());
    if (m_messages.size() != before) commit(ListKind::HIDDEN_MESSAGES);
}

void FextModeration::unmutePayers(const std::vector<CScript>& scripts)
{
    const std::set<CScript> gone{scripts.begin(), scripts.end()};
    const size_t before{m_payers.size()};
    m_payers.erase(std::remove_if(m_payers.begin(), m_payers.end(), [&](const fext::MutedPayer& p) { return gone.count(p.script) > 0; }), m_payers.end());
    if (m_payers.size() != before) commit(ListKind::MUTED_PAYERS);
}

void FextModeration::unhideTexts(const std::vector<uint64_t>& hashes)
{
    const std::set<uint64_t> gone{hashes.begin(), hashes.end()};
    const size_t before{m_texts.size()};
    m_texts.erase(std::remove_if(m_texts.begin(), m_texts.end(), [&](const fext::HiddenText& t) { return gone.count(t.hash) > 0; }), m_texts.end());
    if (m_texts.size() != before) commit(ListKind::HIDDEN_TEXTS);
}

void FextModeration::restartRepeated()
{
    ++m_repeated_epoch;
    rebuildSet();
    Q_EMIT changed();
}
