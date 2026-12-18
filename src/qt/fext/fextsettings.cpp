// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <qt/fext/fextsettings.h>

#include <fext/query.h>

#include <net.h>
#include <opreturn/names.h>
#include <opreturn/node.h>
#include <util/strencodings.h>
#include <util/system.h>

#include <exception>
#include <limits>
#include <string>

#include <QLatin1String>
#include <QSettings>
#include <QString>
#include <QVariant>

namespace fext {
namespace {

//! The keys, all in the group "fext/" of the GUI settings.
QString ViewKey() { return QStringLiteral("fext/view"); }
QString IntroShownKey() { return QStringLiteral("fext/introShown"); }
QString ShowUnreadKey() { return QStringLiteral("fext/showUnread"); }
QString FollowNewestKey() { return QStringLiteral("fext/followNewest"); }
QString SearchWholeKey() { return QStringLiteral("fext/searchWhole"); }
QString HideRepeatedKey() { return QStringLiteral("fext/hideRepeated"); }
QString AsciiOnlyKey() { return QStringLiteral("fext/asciiOnly"); }
QString MinFeeRateKey() { return QStringLiteral("fext/minFeeRate"); }
QString RecordKey() { return QStringLiteral("fext/record"); }
QString MempoolKey() { return QStringLiteral("fext/mempool"); }
QString MaxSizeKey() { return QStringLiteral("fext/maxSize"); }

//! A stored boolean in the forms QSettings gives back: a boolean, or the text "true" or "false".
Optional<bool> ReadBool(const QVariant& value)
{
    if (value.type() == QVariant::Bool) return value.toBool();
    if (value.type() == QVariant::String) {
        if (value.toString() == QStringLiteral("true")) return true;
        if (value.toString() == QStringLiteral("false")) return false;
    }
    return nullopt;
}

/**
 * A boolean key of the tab: its stored value, or `fallback` when the key is missing; a value that is not a boolean
 * is replaced by `fallback` (the bad-value rule).
 */
bool ReadBoolKey(QSettings& settings, const QString& key, bool fallback)
{
    if (!settings.contains(key)) return fallback;
    const Optional<bool> value{ReadBool(settings.value(key))};
    if (value) return *value;
    settings.setValue(key, fallback);
    return fallback;
}

//! A stored whole number in the forms QSettings gives back, as far as it fits an int64_t.
Optional<int64_t> ReadInt64(const QVariant& value)
{
    bool ok{false};
    qlonglong number{0};
    switch (value.type()) {
    case QVariant::Int:
    case QVariant::LongLong:
    case QVariant::String:
        number = value.toLongLong(&ok);
        break;
    case QVariant::UInt:
    case QVariant::ULongLong: {
        const qulonglong unsigned_number{value.toULongLong(&ok)};
        ok = ok && unsigned_number <= qulonglong(std::numeric_limits<qlonglong>::max());
        number = qlonglong(unsigned_number);
        break;
    }
    default:
        break;
    }
    if (!ok) return nullopt;
    return int64_t(number);
}

/**
 * An option as the note under its switch names it: its first name and its value, read under whichever of its two
 * names is set. `boolean`: the value is 0 or 1 as the option reads it (-noX is 0); otherwise it is the whole number
 * of the option's text.
 */
QString OptionSetting(const ArgsManager& args, const char* name, const char* alias, bool boolean)
{
    const QString shown_name{QLatin1String(name)};
    const char* const read_name{args.IsArgSet(name) ? name : alias};
    if (!args.IsArgSet(read_name)) return shown_name;
    try {
        if (boolean) return shown_name + QStringLiteral("=") + (args.GetBoolArg(read_name, false) ? QStringLiteral("1") : QStringLiteral("0"));
        int64_t number{0};
        if (!ParseInt64(args.GetArg(read_name, ""), &number)) return shown_name;
        return shown_name + QStringLiteral("=") + QString::number(qlonglong(number));
    } catch (const std::exception&) {
        // A value of the settings file of a type the option does not take: start-up stopped on it already.
        return shown_name;
    }
}

//! Whether a boolean option is set to a true value under either of its names. Never throws.
bool OptionTrue(const ArgsManager& args, const char* name, const char* alias)
{
    try {
        return args.GetBoolArg(name, false) || args.GetBoolArg(alias, false);
    } catch (const std::exception&) {
        return false;
    }
}

//! The stored texts of the two views.
QString ViewText(ListView view)
{
    return view == ListView::CARDS ? QStringLiteral("cards") : QStringLiteral("table");
}

} // namespace

TabSettings ReadTabSettings(QSettings& settings)
{
    CheckStoredChoices(settings);
    TabSettings read;
    // fext/view: the text "table" or "cards"; anything else is the default, and is replaced by it. A missing key is
    // the default too, and stays missing.
    if (settings.contains(ViewKey())) {
        const QVariant view{settings.value(ViewKey())};
        if (view.type() == QVariant::String && view.toString() == ViewText(ListView::CARDS)) {
            read.view = ListView::CARDS;
        } else if (view.type() != QVariant::String || view.toString() != ViewText(ListView::TABLE)) {
            WriteView(settings, read.view);
        }
    }
    // The booleans, each with its default.
    read.intro_shown = ReadBoolKey(settings, IntroShownKey(), false);
    read.show_unread = ReadBoolKey(settings, ShowUnreadKey(), true);
    read.follow_newest = ReadBoolKey(settings, FollowNewestKey(), true);
    read.search_whole = ReadBoolKey(settings, SearchWholeKey(), false);
    read.hide_repeated = ReadBoolKey(settings, HideRepeatedKey(), false);
    read.ascii_only = ReadBoolKey(settings, AsciiOnlyKey(), false);
    // fext/minFeeRate: a whole number from 0 to MAX_MIN_FEE_RATE; anything else is the default, and replaces it.
    if (settings.contains(MinFeeRateKey())) {
        const Optional<int64_t> rate{ReadInt64(settings.value(MinFeeRateKey()))};
        if (rate && *rate >= 0 && *rate <= MAX_MIN_FEE_RATE) {
            read.min_fee_rate = *rate;
        } else {
            WriteMinFeeRate(settings, read.min_fee_rate);
        }
    }
    return read;
}

void WriteView(QSettings& settings, ListView view)
{
    settings.setValue(ViewKey(), ViewText(view));
}

void WriteIntroShown(QSettings& settings)
{
    settings.setValue(IntroShownKey(), true);
}

void WriteShowUnread(QSettings& settings, bool show)
{
    settings.setValue(ShowUnreadKey(), show);
}

void WriteFollowNewest(QSettings& settings, bool follow)
{
    settings.setValue(FollowNewestKey(), follow);
}

void WriteSearchWhole(QSettings& settings, bool whole)
{
    settings.setValue(SearchWholeKey(), whole);
}

void WriteHideRepeated(QSettings& settings, bool hide)
{
    settings.setValue(HideRepeatedKey(), hide);
}

void WriteAsciiOnly(QSettings& settings, bool only)
{
    settings.setValue(AsciiOnlyKey(), only);
}

void WriteMinFeeRate(QSettings& settings, int64_t rate)
{
    settings.setValue(MinFeeRateKey(), qlonglong(rate));
}

opreturn::StoredChoices ReadStoredChoices(const QSettings& settings)
{
    opreturn::StoredChoices stored;
    stored.record = ReadBool(settings.value(RecordKey()));
    stored.mempool = ReadBool(settings.value(MempoolKey()));
    stored.max_size_mib = ReadInt64(settings.value(MaxSizeKey()));
    return stored;
}

void CheckStoredChoices(QSettings& settings)
{
    const opreturn::StoredChoices stored{ReadStoredChoices(settings)};
    if (settings.contains(RecordKey()) && !stored.record) settings.remove(RecordKey());
    if (settings.contains(MempoolKey()) && !stored.mempool) settings.remove(MempoolKey());
    if (settings.contains(MaxSizeKey())) {
        const bool settable{stored.max_size_mib && (*stored.max_size_mib == 0 || (*stored.max_size_mib >= opreturn::MIN_MAX_SIZE_MIB &&
                                                                                   *stored.max_size_mib <= opreturn::MAX_MAX_SIZE_MIB))};
        if (!settable) settings.remove(MaxSizeKey());
    }
}

void WriteRecordChoice(QSettings& settings, bool keep)
{
    settings.setValue(RecordKey(), keep);
}

void WriteMempoolChoice(QSettings& settings, bool show)
{
    settings.setValue(MempoolKey(), show);
}

void WriteSizeLimitChoice(QSettings& settings, int64_t mib)
{
    settings.setValue(MaxSizeKey(), qlonglong(mib));
}

StartOptions ReadStartOptions(const ArgsManager& args)
{
    StartOptions options;
    try {
        options.blocks_only = args.GetBoolArg("-blocksonly", DEFAULT_BLOCKSONLY);
    } catch (const std::exception&) {
        options.blocks_only = DEFAULT_BLOCKSONLY;
    }
    using opreturn::Option;
    options.reindex = OptionTrue(args, opreturn::OptionName(Option::REINDEX), opreturn::OptionAlias(Option::REINDEX));
    options.record_setting = OptionSetting(args, opreturn::OptionName(Option::INDEX), opreturn::OptionAlias(Option::INDEX), true);
    options.mempool_setting = OptionSetting(args, opreturn::OptionName(Option::MEMPOOL), opreturn::OptionAlias(Option::MEMPOOL), true);
    options.max_size_setting = OptionSetting(args, opreturn::OptionName(Option::MAX_SIZE), opreturn::OptionAlias(Option::MAX_SIZE), false);
    // As the index's defaults read it: the prune mode and target as init set them.
    const opreturn::NodeFacts facts{opreturn::ReadNodeFacts(args)};
    options.prune_target_bytes = facts.prune_mode ? facts.prune_target_bytes : 0;
    return options;
}

} // namespace fext
