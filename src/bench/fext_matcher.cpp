// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

// The cost of the FEXT pattern matcher (fext/matcher.h): filters over a corpus of made-up messages, single costly
// messages, a whole message's budget, and compiling and building at the limits. Run them with -filter=FextMatcher.*
//
// The corpus benchmarks decode each message from UTF-8 and decide one filter for it, the required literal first and
// the VM only where it occurs; their speed is given in bytes of messages per second. The FEXT tab also folds the text
// of each message for most filters (FoldForSearch), which these numbers leave out, except FextMatcherIncludeAndHighlights.
// The corpus has 100,000 messages (about 10 MB), a tenth of a large record, so a pass over a million messages takes
// ten times a pass here. The single messages show what one message's step budget costs at most.

#include <bench/bench.h>
#include <fext/matcher.h>
#include <fext/text.h>
#include <fext/unicode_data.h>
#include <random.h>
#include <test/util/fext_corpus.h>
#include <util/string.h>

#include <algorithm>
#include <cassert>
#include <memory>
#include <string>
#include <vector>

namespace {

const std::vector<std::string>& Corpus()
{
    static const std::vector<std::string> corpus = fext::test::MakeMessageCorpus(100000, 42);
    return corpus;
}

size_t CorpusBytes()
{
    size_t bytes = 0;
    for (const std::string& message : Corpus()) bytes += message.size();
    return bytes;
}

std::shared_ptr<const fext::Pattern> Compile(const std::string& pattern, bool plain = false, bool case_sensitive = true)
{
    std::string error;
    size_t position = 0;
    const auto compiled = fext::Pattern::Compile(pattern, plain, case_sensitive, fext::PatternLimits{}, error, position);
    assert(compiled);
    return compiled;
}

fext::FilterEntry Entry(fext::FilterRole role, const std::string& pattern, bool plain = false, bool case_sensitive = true)
{
    fext::FilterEntry entry;
    entry.role = role;
    entry.pattern = Compile(pattern, plain, case_sensitive);
    return entry;
}

//! Filters over the whole corpus, each message decoded (and folded, if asked) and decided under its own budget.
void FilterCorpus(benchmark::Bench& bench, std::vector<fext::FilterEntry> entries, bool fold = false)
{
    std::string error;
    fext::FilterRunner runner(fext::FilterSet::Build(std::move(entries), error));
    std::vector<uint32_t> decoded, folded;
    // A pass is long enough to time on its own; five passes an epoch keep the figures steady.
    bench.batch(CorpusBytes()).unit("byte").epochs(3).epochIterations(5).run([&] {
        for (const std::string& message : Corpus()) {
            fext::DecodeUtf8(MakeUCharSpan(message), decoded);
            if (fold) folded = fext::FoldForSearch(decoded, false);
            const Span<const uint32_t> texts[]{fold ? folded : decoded};
            fext::StepBudget budget;
            runner.Run(texts, budget);
        }
    });
}

void FilterCorpus(benchmark::Bench& bench, const std::string& pattern)
{
    FilterCorpus(bench, {Entry(fext::FilterRole::INCLUDE, pattern)});
}

// The shipped example filters, and the simpler forms of some of them.
void FextMatcherPlain(benchmark::Bench& bench) { FilterCorpus(bench, {Entry(fext::FilterRole::INCLUDE, "hello", true)}); }
void FextMatcherPlainCaseInsensitive(benchmark::Bench& bench) { FilterCorpus(bench, {Entry(fext::FilterRole::INCLUDE, "Hello", true, false)}); }
void FextMatcherTags(benchmark::Bench& bench) { FilterCorpus(bench, "#[\\p{L}\\p{N}_]{1,64}"); }
void FextMatcherBech32Address(benchmark::Bench& bench) { FilterCorpus(bench, "\\bfec1[02-9ac-hj-np-z]{8,87}\\b"); }
void FextMatcherBase58Address(benchmark::Bench& bench) { FilterCorpus(bench, "\\b[F3][1-9A-HJ-NP-Za-km-z]{25,34}\\b"); }
void FextMatcherAddresses(benchmark::Bench& bench) { FilterCorpus(bench, "\\b(?:(?:(?i)fec1[02-9ac-hj-np-z]{8,87})|[F3][1-9A-HJ-NP-Za-km-z]{25,34})\\b"); }
void FextMatcherLinks(benchmark::Bench& bench) { FilterCorpus(bench, "(?i)\\b(?:https?|ftp)://\\S+"); }
void FextMatcherIPv4(benchmark::Bench& bench) { FilterCorpus(bench, "\\b(?:(?:25[0-5]|2[0-4]\\d|1?\\d?\\d)\\.){3}(?:25[0-5]|2[0-4]\\d|1?\\d?\\d)(?::\\d{1,5})?\\b"); }
void FextMatcherFec20(benchmark::Bench& bench) { FilterCorpus(bench, "^\\s*\\{\\s*\"p\"\\s*:\\s*\"(?i)fec-(?:20|721|m)\""); }
void FextMatcherAsciiOnly(benchmark::Bench& bench) { FilterCorpus(bench, "^[\\x{20}-\\x{7E}\\n]*$"); }
void FextMatcherCjk(benchmark::Bench& bench) { FilterCorpus(bench, "[\\x{4E00}-\\x{9FFF}\\x{3040}-\\x{30FF}\\x{AC00}-\\x{D7A3}]"); }
void FextMatcherHidden(benchmark::Bench& bench) { FilterCorpus(bench, "[\\x{00AD}\\x{200B}\\x{202A}-\\x{202E}\\x{2060}-\\x{2064}\\x{2066}-\\x{2069}\\x{2800}\\x{FEFF}\\x{E0000}-\\x{E007F}]"); }

//! The include filter "ASCII only" and seven highlight examples, on the folded text: the highlight filters run only on
//! the messages the include filter shows.
void FextMatcherIncludeAndHighlights(benchmark::Bench& bench)
{
    using fext::FilterRole;
    FilterCorpus(bench,
                 {Entry(FilterRole::INCLUDE, "^[\\x{20}-\\x{7E}\\n]*$"),
                  Entry(FilterRole::HIGHLIGHT, "#[\\p{L}\\p{N}_]{1,64}"),
                  Entry(FilterRole::HIGHLIGHT, "@[\\p{L}\\p{N}_]{1,64}"),
                  Entry(FilterRole::HIGHLIGHT, "(?i)\\b(?:https?|ftp)://\\S+"),
                  Entry(FilterRole::HIGHLIGHT, "\\b(?:(?:(?i)fec1[02-9ac-hj-np-z]{8,87})|[F3][1-9A-HJ-NP-Za-km-z]{25,34})\\b"),
                  Entry(FilterRole::HIGHLIGHT, "(?i)\\bfecmweb1[02-9ac-hj-np-z]{8,200}\\b"),
                  Entry(FilterRole::HIGHLIGHT, "\\b(?:(?:25[0-5]|2[0-4]\\d|1?\\d?\\d)\\.){3}(?:25[0-5]|2[0-4]\\d|1?\\d?\\d)(?::\\d{1,5})?\\b"),
                  Entry(FilterRole::HIGHLIGHT, "(?i)\\b(?:[0-9a-f]{1,4}:){2,7}[0-9a-f]{1,4}\\b")},
                 /*fold=*/true);
}

//! One costly message, the VM alone, under one message's budget (or none).
void Costly(benchmark::Bench& bench, const std::string& pattern, const std::vector<uint32_t>& text, uint64_t budget)
{
    fext::Matcher matcher(Compile(pattern));
    bench.run([&] {
        fext::StepBudget b;
        b.left = budget;
        matcher.Search(text, b);
    });
}

const std::vector<uint32_t> A64K(65536, 'a');
constexpr uint64_t NO_LIMIT{~uint64_t{0}};

//! Letters drawn from all of \p{L} (64 Ki of them unless asked), the same every time.
std::vector<uint32_t> RandomLetters(size_t length = 65536)
{
    const Span<const fext::unicode::CodePointRange> letters = fext::unicode::CategoryRanges(fext::unicode::CategoryGroup::LETTER);
    FastRandomContext rng(true);
    std::vector<uint32_t> text(length);
    for (uint32_t& c : text) {
        const fext::unicode::CodePointRange& r = letters[rng.randrange(letters.size())];
        c = r.first + rng.randrange(r.last - r.first + 1);
    }
    return text;
}

void FextMatcherHostileAlternation(benchmark::Bench& bench) { Costly(bench, "(a|aa)*b", A64K, NO_LIMIT); }
void FextMatcherHostileNested(benchmark::Bench& bench)
{
    std::vector<uint32_t> text = A64K;
    text.push_back('b');
    Costly(bench, "(a+)+$", text, NO_LIMIT);
}
void FextMatcherHostileDotStar(benchmark::Bench& bench) { Costly(bench, "(.*a){20}x", A64K, NO_LIMIT); }
void FextMatcherHostileDotStarBudget(benchmark::Bench& bench) { Costly(bench, "(.*a){20}x", A64K, fext::MESSAGE_STEP_BUDGET); }
void FextMatcherHostileLargestBudget(benchmark::Bench& bench) { Costly(bench, "(?:a|b|c|d){999}(?:x|y)", A64K, fext::MESSAGE_STEP_BUDGET); }
void FextMatcherHostileOptionalBudget(benchmark::Bench& bench) { Costly(bench, "(?:a?){1000}a{1000}", A64K, fext::MESSAGE_STEP_BUDGET); }
void FextMatcherHostileOptional(benchmark::Bench& bench) { Costly(bench, "(?:a?){1000}a{1000}", A64K, NO_LIMIT); }
void FextMatcherHostile1MiB(benchmark::Bench& bench) { Costly(bench, "(a|aa)*b", std::vector<uint32_t>(1 << 20, 'a'), NO_LIMIT); }

// Patterns of large classes, on letters of every script: each step that runs a class searches its ranges.
std::string ManyLetterClasses(const std::string& flags)
{
    std::string pattern = flags;
    while (pattern.size() + 5 + 16 <= fext::MAX_PATTERN_BYTES) pattern += "\\p{L}";
    return pattern + "(?:\\x{1}|\\x{2})";
}
void FextMatcherClassesBudget(benchmark::Bench& bench) { Costly(bench, ManyLetterClasses(""), RandomLetters(), fext::MESSAGE_STEP_BUDGET); }
void FextMatcherClassesFoldedBudget(benchmark::Bench& bench) { Costly(bench, ManyLetterClasses("(?i)"), RandomLetters(), fext::MESSAGE_STEP_BUDGET); }
void FextMatcherClassRepeatBudget(benchmark::Bench& bench)
{
    Costly(bench, "\\p{L}{0,1000}\\p{L}{0,1000}\\p{L}{0,1000}\\p{L}{0,1000}(?:\\x{1}|\\x{2})", RandomLetters(), fext::MESSAGE_STEP_BUDGET);
}

//! One message against 32 worst-case pattern filters, 168 plain filters and a worst-case search.
void SharedBudget(benchmark::Bench& bench, size_t length)
{
    const std::string worst = "(?:a|b|c|d){999}(?:x|y)";
    std::vector<fext::FilterEntry> entries;
    for (int i = 0; i < 32; ++i) {
        entries.push_back(Entry(i < 8 ? fext::FilterRole::EXCLUDE : i < 20 ? fext::FilterRole::INCLUDE : fext::FilterRole::HIGHLIGHT, worst));
    }
    for (int i = 0; i < 168; ++i) entries.push_back(Entry(fext::FilterRole::INCLUDE, "needle " + ToString(i), true));
    entries.push_back(Entry(fext::FilterRole::SEARCH, worst));
    std::string error;
    fext::FilterRunner runner(fext::FilterSet::Build(entries, error));
    const std::vector<uint32_t> text(length, 'a');
    bench.run([&] {
        const Span<const uint32_t> texts[]{text};
        fext::StepBudget budget;
        runner.Run(texts, budget);
    });
}
void FextMatcherSharedBudget64KiB(benchmark::Bench& bench) { SharedBudget(bench, 65536); }
void FextMatcherSharedBudget4KiB(benchmark::Bench& bench) { SharedBudget(bench, 4096); }

//! The steps of the plain pass on text that is not ASCII: one scan of 2^19 letters drawn from all of \p{L} for 201
//! needles, given per step; case-insensitive, each code point is first folded by a search of the case foldings.
void ScanLetters(benchmark::Bench& bench, bool case_insensitive)
{
    std::vector<fext::PlainNeedle> needles;
    for (uint32_t i = 0; i < 201; ++i) needles.push_back({0x4E00 + 97 * i, 'x', 'y'});
    std::string error;
    const auto set = fext::PlainSet::Build(needles, case_insensitive, error);
    const std::vector<uint32_t> text = RandomLetters(1 << 19);
    std::vector<bool> found;
    fext::StepBudget counted;
    set->Scan(text, counted, found);
    bench.batch(fext::MESSAGE_STEP_BUDGET - counted.left).unit("step").run([&] {
        fext::StepBudget budget;
        set->Scan(text, budget, found);
    });
}
void FextMatcherScanLetters(benchmark::Bench& bench) { ScanLetters(bench, false); }
void FextMatcherScanLettersCaseInsensitive(benchmark::Bench& bench) { ScanLetters(bench, true); }

//! A whole message that spends its whole budget on text that is not ASCII: two texts of 2^19 letters drawn from all
//! of \p{L}, 200 plain highlight filters, half of them case-insensitive, on the two texts (four
//! scans), and a search of large classes under (?i) that takes the rest of the budget.
void FextMatcherWholeMessage(benchmark::Bench& bench)
{
    std::vector<fext::FilterEntry> entries;
    for (uint32_t i = 0; i < 200; ++i) {
        entries.push_back(Entry(fext::FilterRole::HIGHLIGHT, fext::EncodeUtf8({0x4E00 + 97 * i, 'x', 'y'}), true, i % 4 >= 2));
        entries.back().text = i % 2;
    }
    entries.push_back(Entry(fext::FilterRole::SEARCH, "(?i)(?:\\p{L}{1000}){9}(?:\\x{1}|\\x{2})"));
    std::string error;
    fext::FilterRunner runner(fext::FilterSet::Build(std::move(entries), error));
    const std::vector<uint32_t> letters = RandomLetters(1 << 20);
    const Span<const uint32_t> texts[]{Span<const uint32_t>(letters).first(1 << 19), Span<const uint32_t>(letters).last(1 << 19)};
    bench.run([&] {
        fext::StepBudget budget;
        runner.Run(texts, budget);
        assert(budget.left == 0);
    });
}

// Compiling at the limits, with the costliest patterns known of each kind. Classes: a filter's 1,024 characters of 15
// different large classes under (?i), each closed under case folding and negated (the most the class limits let
// through), then the first again. Nesting: a search of 4,068 bytes, nine times groups 64 deep (the most), a count of
// 1,000 around 63 counts of 1. Alternation: a search of 2,048 branches, the most tree nodes a pattern
// makes. A filter file: 200 filters of the classes pattern.
std::string ClassesPattern()
{
    std::string pattern = "(?i)";
    for (const char extra : std::string("0123456789!#%&+")) pattern += std::string("[^\\p{L}") + extra + "]";
    while (pattern.size() + 9 <= 1024) pattern += "[^\\p{L}0]";
    return pattern;
}
std::string NestingPattern()
{
    std::string nested = "a";
    for (int i = 0; i < 63; ++i) nested = "(?:" + nested + "){1}";
    std::string pattern;
    for (int i = 0; i < 9; ++i) pattern += "(?:" + nested + "){1000}";
    return pattern;
}
void CompileOne(benchmark::Bench& bench, const std::string& pattern)
{
    bench.run([&] { Compile(pattern); });
}
void FextMatcherCompileClasses(benchmark::Bench& bench) { CompileOne(bench, ClassesPattern()); }
void FextMatcherCompileNesting(benchmark::Bench& bench) { CompileOne(bench, NestingPattern()); }
void FextMatcherCompileAlternation(benchmark::Bench& bench)
{
    std::string pattern = "a";
    for (int i = 0; i < 2047; ++i) pattern += "|a";
    CompileOne(bench, pattern);
}
void FextMatcherCompileLargestProgram(benchmark::Bench& bench) { CompileOne(bench, "(?:a|b|c|d){999}(?:x|y)"); }
void FextMatcherCompileFilterFile(benchmark::Bench& bench)
{
    const std::string pattern = ClassesPattern();
    bench.epochs(3).epochIterations(1).run([&] {
        for (int i = 0; i < 200; ++i) Compile(pattern);
    });
}

//! Building the largest FilterSet: 200 plain filters of 1,024 random letters of all scripts (nearly every letter a
//! state of the automaton), case-insensitive, and the search; the patterns are compiled before.
void FextMatcherBuildLargestSet(benchmark::Bench& bench)
{
    // Not the letters a plain filter must escape (the Hangul fillers are default-ignorable).
    std::vector<uint32_t> letters = RandomLetters(201 * fext::MAX_PLAIN_FILTER_CODE_POINTS);
    letters.erase(std::remove_if(letters.begin(), letters.end(), [](uint32_t c) { return fext::unicode::GetProperties(c).Has(fext::unicode::DEFAULT_IGNORABLE); }), letters.end());
    assert(letters.size() >= 200 * fext::MAX_PLAIN_FILTER_CODE_POINTS);
    std::vector<fext::FilterEntry> entries;
    for (size_t i = 0; i < 200; ++i) {
        const auto first = letters.begin() + i * fext::MAX_PLAIN_FILTER_CODE_POINTS;
        entries.push_back(Entry(fext::FilterRole::INCLUDE, fext::EncodeUtf8({first, first + fext::MAX_PLAIN_FILTER_CODE_POINTS}), true, false));
    }
    entries.push_back(Entry(fext::FilterRole::SEARCH, "hello", true, false));
    bench.epochs(3).epochIterations(1).run([&] {
        std::string error;
        const auto set = fext::FilterSet::Build(entries, error);
        assert(set);
    });
}

} // namespace

BENCHMARK(FextMatcherPlain);
BENCHMARK(FextMatcherPlainCaseInsensitive);
BENCHMARK(FextMatcherTags);
BENCHMARK(FextMatcherBech32Address);
BENCHMARK(FextMatcherBase58Address);
BENCHMARK(FextMatcherAddresses);
BENCHMARK(FextMatcherLinks);
BENCHMARK(FextMatcherIPv4);
BENCHMARK(FextMatcherFec20);
BENCHMARK(FextMatcherAsciiOnly);
BENCHMARK(FextMatcherCjk);
BENCHMARK(FextMatcherHidden);
BENCHMARK(FextMatcherIncludeAndHighlights);
BENCHMARK(FextMatcherHostileAlternation);
BENCHMARK(FextMatcherHostileNested);
BENCHMARK(FextMatcherHostileDotStar);
BENCHMARK(FextMatcherHostileDotStarBudget);
BENCHMARK(FextMatcherHostileLargestBudget);
BENCHMARK(FextMatcherHostileOptionalBudget);
BENCHMARK(FextMatcherHostileOptional);
BENCHMARK(FextMatcherHostile1MiB);
BENCHMARK(FextMatcherClassesBudget);
BENCHMARK(FextMatcherClassesFoldedBudget);
BENCHMARK(FextMatcherClassRepeatBudget);
BENCHMARK(FextMatcherSharedBudget64KiB);
BENCHMARK(FextMatcherSharedBudget4KiB);
BENCHMARK(FextMatcherScanLetters);
BENCHMARK(FextMatcherScanLettersCaseInsensitive);
BENCHMARK(FextMatcherWholeMessage);
BENCHMARK(FextMatcherCompileClasses);
BENCHMARK(FextMatcherCompileNesting);
BENCHMARK(FextMatcherCompileAlternation);
BENCHMARK(FextMatcherCompileLargestProgram);
BENCHMARK(FextMatcherCompileFilterFile);
BENCHMARK(FextMatcherBuildLargestSet);
