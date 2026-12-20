// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <fext/matcher.h>
#include <fext/text.h>
#include <fext/unicode_data.h>
#include <test/fuzz/FuzzedDataProvider.h>
#include <test/fuzz/fuzz.h>

#include <algorithm>
#include <cassert>
#include <cstdint>
#include <string>
#include <vector>

using namespace fext;

namespace {

//! Above this bound of a search's steps, the target does not also run the search without a budget, so that an input
//! costs at most a few milliseconds.
constexpr uint64_t MAX_STEPS_WITHOUT_BUDGET{2000000};

//! Whether `needle` occurs in `text`; an empty needle occurs in every text.
bool Occurs(const std::vector<uint32_t>& text, const std::vector<uint32_t>& needle)
{
    return needle.empty() || std::search(text.begin(), text.end(), needle.begin(), needle.end()) != text.end();
}

std::vector<uint32_t> Folded(std::vector<uint32_t> text)
{
    for (uint32_t& c : text) c = unicode::SimpleCaseFold(c);
    return text;
}

struct Outcome {
    MatchResult result;
    uint64_t steps;
};

Outcome Search(Matcher& matcher, const std::vector<uint32_t>& text, uint64_t budget)
{
    StepBudget b;
    b.left = budget;
    const MatchResult result = matcher.Search(text, b);
    assert(b.left <= budget);
    return {result, budget - b.left};
}

} // namespace

void test_one_input(const std::vector<uint8_t>& buffer)
{
    // A pattern, how to compile it, a budget, and a text: any bytes.
    FuzzedDataProvider provider(buffer.data(), buffer.size());
    const bool plain = provider.ConsumeBool();
    const bool case_sensitive = provider.ConsumeBool();
    const uint64_t budget = provider.ConsumeIntegralInRange<uint64_t>(0, MESSAGE_STEP_BUDGET);
    const std::string pattern_text = provider.ConsumeRandomLengthString(MAX_PATTERN_BYTES + 16);
    const std::vector<uint8_t> text_bytes = provider.ConsumeRemainingBytes<uint8_t>();
    std::vector<uint32_t> text;
    DecodeUtf8(text_bytes, text);

    // Compiling gives a pattern or an error, never an exception (the target would end), and keeps to the limits.
    std::string error;
    size_t error_pos = 0;
    const std::shared_ptr<const Pattern> pattern = Pattern::Compile(pattern_text, plain, case_sensitive, PatternLimits{}, error, error_pos);
    if (!pattern) {
        assert(!error.empty() && error_pos <= pattern_text.size());
        return;
    }
    assert(error.empty() && error_pos == 0);
    assert(pattern->ProgramSize() >= 1 && pattern->ProgramSize() <= MAX_PROGRAM_SIZE);
    assert(pattern->IsPlain() == plain);

    // The search under the budget: never more steps than the budget or the bound (2n + 1) x m, and NOT_DECIDED
    // exactly when the budget ran out.
    Matcher matcher(pattern);
    const uint64_t bound = (2 * uint64_t{text.size()} + 1) * pattern->ProgramSize();
    const Outcome limited = Search(matcher, text, budget);
    assert(limited.steps <= budget && limited.steps <= bound);
    assert(limited.result != MatchResult::CANCELLED);
    if (limited.result == MatchResult::NOT_DECIDED) assert(limited.steps == budget);

    if (bound > MAX_STEPS_WITHOUT_BUDGET) return;
    // Without a budget it decides within the bound; with a budget it gives the same answer when the budget covers
    // the steps, and NOT_DECIDED after spending every step when it does not.
    const Outcome free = Search(matcher, text, bound);
    assert(free.result == MatchResult::MATCH || free.result == MatchResult::NO_MATCH);
    assert(free.steps <= bound);
    if (budget >= free.steps) {
        assert(limited.result == free.result && limited.steps == free.steps);
    } else {
        assert(limited.result == MatchResult::NOT_DECIDED && limited.steps == budget);
    }

    // The required literal is in every text the pattern matches; a plain pattern matches exactly where it occurs.
    const std::vector<uint32_t>& literal = pattern->RequiredLiteral();
    const bool occurs = Occurs(pattern->RequiredLiteralFolded() ? Folded(text) : text, literal);
    if (free.result == MatchResult::MATCH) assert(occurs);
    if (plain) assert((free.result == MatchResult::MATCH) == occurs);

    // A filter set of this one pattern, which looks for the literal first, gives the VM's answer.
    FilterEntry entry;
    entry.pattern = pattern;
    std::string set_error;
    const std::shared_ptr<const FilterSet> set = FilterSet::Build({entry}, set_error);
    if (!set) {
        // The only entry a set refuses here is a plain pattern longer than a plain filter may be.
        assert(plain && literal.size() > fext::MAX_PLAIN_FILTER_CODE_POINTS);
        return;
    }
    FilterRunner runner(set);
    StepBudget unlimited;
    unlimited.left = 2 * bound + 2 * text.size() + literal.size() + 2;
    const Span<const uint32_t> texts[]{text};
    const MessageVerdict& verdict = runner.Run(texts, unlimited);
    assert(verdict.results[0] == free.result && verdict.shown == (free.result == MatchResult::MATCH));
}
