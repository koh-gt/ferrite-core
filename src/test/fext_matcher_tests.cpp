// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <fext/matcher.h>
#include <fext/text.h>
#include <fext/unicode_data.h>
#include <random.h>
#include <test/util/fext_corpus.h>
#include <test/util/setup_common.h>
#include <tinyformat.h>

#include <boost/test/unit_test.hpp>

#include <algorithm>
#include <atomic>
#include <limits>
#include <map>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using fext::FilterEntry;
using fext::FilterRole;
using fext::FilterRunner;
using fext::FilterSet;
using fext::Matcher;
using fext::MatchResult;
using fext::MessageVerdict;
using fext::Pattern;
using fext::PatternLimits;
using fext::PlainNeedle;
using fext::PlainSet;
using fext::StepBudget;

namespace {

using Text = std::vector<uint32_t>;

//! A budget no search here reaches: the search runs to its answer.
constexpr uint64_t NO_LIMIT{std::numeric_limits<uint64_t>::max()};

Text Decode(const std::string& utf8)
{
    Text out;
    fext::DecodeUtf8(MakeUCharSpan(utf8), out);
    return out;
}

Text Ascii(const std::string& s) { return Text(s.begin(), s.end()); }

std::string Show(const std::string& s)
{
    std::string out;
    for (const unsigned char c : s) out += c >= 0x20 && c < 0x7F ? std::string(1, char(c)) : strprintf("\\x%02x", c);
    return out.size() > 120 ? out.substr(0, 120) + "..." : out;
}

std::shared_ptr<const Pattern> Compile(const std::string& pattern, const PatternLimits& limits = PatternLimits{})
{
    std::string error;
    size_t position = 0;
    std::shared_ptr<const Pattern> compiled = Pattern::Compile(pattern, false, false, limits, error, position);
    BOOST_REQUIRE_MESSAGE(compiled, Show(pattern) + " refused: " + error);
    return compiled;
}

//! The error of a pattern that must not compile, as "text at position".
std::string Refusal(const std::string& pattern, const PatternLimits& limits = PatternLimits{}, bool plain = false)
{
    std::string error;
    size_t position = 0;
    if (Pattern::Compile(pattern, plain, true, limits, error, position)) return "compiled";
    return strprintf("%s at %u", error, position);
}

//! What one search answered, and the steps it took.
struct Outcome {
    MatchResult result;
    uint64_t steps;
};

Outcome Run(const std::shared_ptr<const Pattern>& pattern, const Text& text, uint64_t budget = NO_LIMIT)
{
    Matcher matcher(pattern);
    StepBudget b;
    b.left = budget;
    const MatchResult result = matcher.Search(text, b);
    return {result, budget - b.left};
}

//! Whether a pattern matches a text given in UTF-8, run to its answer.
bool Matches(const std::shared_ptr<const Pattern>& pattern, const std::string& text)
{
    const Outcome outcome = Run(pattern, Decode(text));
    BOOST_REQUIRE(outcome.result == MatchResult::MATCH || outcome.result == MatchResult::NO_MATCH);
    return outcome.result == MatchResult::MATCH;
}

//! An entry of a filter set; plain entries are case-sensitive.
FilterEntry Entry(FilterRole role, const std::string& pattern, bool plain = false, size_t text = 0)
{
    std::string error;
    size_t position = 0;
    FilterEntry entry;
    entry.role = role;
    entry.pattern = Pattern::Compile(pattern, plain, true, PatternLimits{}, error, position);
    BOOST_REQUIRE_MESSAGE(entry.pattern, Show(pattern) + " refused: " + error);
    entry.text = text;
    return entry;
}

std::shared_ptr<const FilterSet> BuildSet(std::vector<FilterEntry> entries)
{
    std::string error;
    std::shared_ptr<const FilterSet> set = FilterSet::Build(std::move(entries), error);
    BOOST_REQUIRE_MESSAGE(set, error);
    return set;
}

//! The texts of one message for a filter set whose entries all read text 0.
std::vector<Span<const uint32_t>> Texts(const Text& text) { return {Span<const uint32_t>(text)}; }

//! The steps one scan of a PlainSet of these needles takes over the text.
uint64_t ScanSteps(const std::vector<PlainNeedle>& needles, bool case_insensitive, const Text& text)
{
    std::string error;
    const auto set = PlainSet::Build(needles, case_insensitive, error);
    BOOST_REQUIRE(set);
    std::vector<bool> found;
    StepBudget budget;
    set->Scan(text, budget, found);
    return fext::MESSAGE_STEP_BUDGET - budget.left;
}

//! Whether `needle` occurs in `text`, by the plainest search there is. An empty needle occurs in every text.
bool Occurs(const Text& text, const Text& needle)
{
    return needle.empty() || std::search(text.begin(), text.end(), needle.begin(), needle.end()) != text.end();
}

Text FoldEach(Text text)
{
    for (uint32_t& c : text) c = fext::unicode::SimpleCaseFold(c);
    return text;
}

// ---------------------------------------------------------------------------------------------------------------
// Random patterns and what they mean, for the tests that must not trust the matcher: a small part of the language,
// generated as a tree, written out as a pattern, and decided for a text by a reference written from the meaning of
// each construct (the set of positions at which a piece can end, starting from a position).

struct RefNode {
    // ALTERNATION, not ALTERNATE: the Windows headers, which this file includes, define ALTERNATE as a macro.
    enum Kind { LITERAL, ANY, CLASS, BEGIN, END, WORD_BOUNDARY, NOT_WORD_BOUNDARY, CONCAT, ALTERNATION, REPEAT };
    Kind kind{LITERAL};
    uint32_t c{0};              //!< LITERAL
    std::string members;        //!< CLASS: its ASCII members
    bool negated{false};        //!< CLASS
    std::vector<RefNode> kids;  //!< CONCAT, ALTERNATION; REPEAT: one
    int min{0};                 //!< REPEAT
    int max{0};                 //!< REPEAT; -1: no upper bound
    std::string op;             //!< REPEAT: how it is written
};

//! The characters random texts are made of, and literals and classes use.
const std::string ALPHABET{"abA1 \n"};

RefNode RandomNode(FastRandomContext& rng, int depth)
{
    RefNode node;
    const uint64_t pick = rng.randrange(depth >= 3 ? 5 : 10);
    if (pick == 0 || pick == 1) {
        node.kind = RefNode::LITERAL;
        node.c = static_cast<unsigned char>(ALPHABET[rng.randrange(ALPHABET.size())]);
    } else if (pick == 2) {
        node.kind = RefNode::ANY;
    } else if (pick == 3) {
        node.kind = RefNode::CLASS;
        for (const char a : ALPHABET) {
            if (rng.randbool()) node.members += a;
        }
        if (node.members.empty()) node.members = "a";
        node.negated = rng.randrange(3) == 0;
    } else if (pick == 4) {
        const RefNode::Kind assertions[] = {RefNode::BEGIN, RefNode::END, RefNode::WORD_BOUNDARY, RefNode::NOT_WORD_BOUNDARY};
        node.kind = assertions[rng.randrange(4)];
    } else if (pick <= 6) {
        node.kind = RefNode::CONCAT;
        for (uint64_t k = rng.randrange(4); k > 0; --k) node.kids.push_back(RandomNode(rng, depth + 1));
    } else if (pick <= 7) {
        node.kind = RefNode::ALTERNATION;
        for (uint64_t k = 2 + rng.randrange(2); k > 0; --k) node.kids.push_back(RandomNode(rng, depth + 1));
    } else {
        node.kind = RefNode::REPEAT;
        node.kids.push_back(RandomNode(rng, depth + 1));
        switch (rng.randrange(6)) {
        case 0: node.min = 0; node.max = -1; node.op = "*"; break;
        case 1: node.min = 1; node.max = -1; node.op = "+"; break;
        case 2: node.min = 0; node.max = 1; node.op = "?"; break;
        case 3: node.min = node.max = int(rng.randrange(4)); node.op = strprintf("{%d}", node.min); break;
        case 4: node.min = int(rng.randrange(3)); node.max = -1; node.op = strprintf("{%d,}", node.min); break;
        default: node.min = int(rng.randrange(3)); node.max = node.min + int(rng.randrange(3)); node.op = strprintf("{%d,%d}", node.min, node.max); break;
        }
        if (rng.randrange(4) == 0) node.op += "?"; // lazy: the same answer
    }
    return node;
}

std::string Render(const RefNode& node)
{
    switch (node.kind) {
    case RefNode::LITERAL: return node.c == '\n' ? "\\n" : std::string(1, char(node.c));
    case RefNode::ANY: return ".";
    case RefNode::CLASS: {
        std::string members;
        for (const char m : node.members) members += m == '\n' ? "\\n" : std::string(1, m);
        return "[" + std::string(node.negated ? "^" : "") + members + "]";
    }
    case RefNode::BEGIN: return "^";
    case RefNode::END: return "$";
    case RefNode::WORD_BOUNDARY: return "\\b";
    case RefNode::NOT_WORD_BOUNDARY: return "\\B";
    case RefNode::CONCAT: {
        std::string out;
        for (const RefNode& kid : node.kids) out += kid.kind == RefNode::ALTERNATION ? "(?:" + Render(kid) + ")" : Render(kid);
        return out;
    }
    case RefNode::ALTERNATION: {
        std::string out;
        for (size_t k = 0; k < node.kids.size(); ++k) out += (k ? "|" : "") + Render(node.kids[k]);
        return out;
    }
    case RefNode::REPEAT: {
        const RefNode& kid = node.kids[0];
        const bool atom = kid.kind == RefNode::LITERAL || kid.kind == RefNode::ANY || kid.kind == RefNode::CLASS;
        return (atom ? Render(kid) : "(?:" + Render(kid) + ")") + node.op;
    }
    }
    assert(false);
}

//! The meaning of a random pattern for one text: from which position each piece can end where.
class Reference
{
public:
    Reference(const Text& text, bool fold, bool multiline) : m_text(text), m_fold(fold), m_multiline(multiline) {}

    //! Whether the pattern matches somewhere in the text.
    bool Matches(const RefNode& root)
    {
        for (size_t i = 0; i <= m_text.size(); ++i) {
            if (Ends(root, i) != 0) return true;
        }
        return false;
    }

private:
    const Text& m_text;
    bool m_fold;
    bool m_multiline;
    std::map<std::pair<const RefNode*, size_t>, uint64_t> m_memo;

    uint32_t Fold(uint32_t c) const { return m_fold ? fext::unicode::SimpleCaseFold(c) : c; }
    static bool Word(uint32_t c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_'; }
    bool WordAt(size_t i) const { return i < m_text.size() && Word(m_text[i]); }

    uint64_t Step(const RefNode& node, uint64_t from)
    {
        uint64_t out = 0;
        for (size_t p = 0; p <= m_text.size(); ++p) {
            if (from >> p & 1) out |= Ends(node, p);
        }
        return out;
    }

    //! The positions (as bits) at which the node, started at position i, can end.
    uint64_t Ends(const RefNode& node, size_t i)
    {
        const auto memo = m_memo.find({&node, i});
        if (memo != m_memo.end()) return memo->second;
        const size_t n = m_text.size();
        const uint64_t here = uint64_t{1} << i, next = uint64_t{1} << (i + 1);
        uint64_t out = 0;
        switch (node.kind) {
        case RefNode::LITERAL:
            if (i < n && Fold(m_text[i]) == Fold(node.c)) out = next;
            break;
        case RefNode::ANY:
            if (i < n && m_text[i] != '\n') out = next;
            break;
        case RefNode::CLASS:
            if (i < n) {
                bool in = false;
                for (const char m : node.members) in |= Fold(m_text[i]) == Fold(static_cast<unsigned char>(m));
                if (in != node.negated) out = next;
            }
            break;
        case RefNode::BEGIN:
            if (i == 0 || (m_multiline && m_text[i - 1] == '\n')) out = here;
            break;
        case RefNode::END:
            if (i == n || (m_multiline && m_text[i] == '\n')) out = here;
            break;
        case RefNode::WORD_BOUNDARY:
            if ((i > 0 && Word(m_text[i - 1])) != WordAt(i)) out = here;
            break;
        case RefNode::NOT_WORD_BOUNDARY:
            if ((i > 0 && Word(m_text[i - 1])) == WordAt(i)) out = here;
            break;
        case RefNode::CONCAT:
            out = here;
            for (const RefNode& kid : node.kids) out = Step(kid, out);
            break;
        case RefNode::ALTERNATION:
            for (const RefNode& kid : node.kids) out |= Ends(kid, i);
            break;
        case RefNode::REPEAT: {
            uint64_t reached = here;
            for (int k = 0; k < node.min; ++k) reached = Step(node.kids[0], reached);
            out = reached;
            if (node.max < 0) {
                for (uint64_t fresh = reached; fresh != 0; out |= fresh) fresh = Step(node.kids[0], fresh) & ~out;
            } else {
                for (int k = node.min; k < node.max; ++k) out |= reached = Step(node.kids[0], reached);
            }
            break;
        }
        }
        m_memo[{&node, i}] = out;
        return out;
    }
};

//! A random pattern with its flags, and a random text.
struct RandomCase {
    RefNode root;
    bool fold{false};
    bool multiline{false};
    std::string pattern;
};

RandomCase RandomPattern(FastRandomContext& rng)
{
    RandomCase c;
    c.root = RandomNode(rng, 0);
    c.fold = rng.randrange(4) == 0;
    c.multiline = rng.randrange(4) == 0;
    c.pattern = std::string(c.fold || c.multiline ? "(?" : "") + (c.fold ? "i" : "") + (c.multiline ? "m" : "") + (c.fold || c.multiline ? ")" : "") + Render(c.root);
    return c;
}

Text RandomText(FastRandomContext& rng, size_t max_length)
{
    Text text(rng.randrange(max_length + 1));
    for (uint32_t& c : text) c = static_cast<unsigned char>(ALPHABET[rng.randrange(ALPHABET.size())]);
    return text;
}

// ---------------------------------------------------------------------------------------------------------------
// The shipped example filters, as their resource file will hold them, with samples they must and must not match.

struct ShippedExample {
    const char* name;
    const char* pattern;
    //! Whether the filter matches the decoded text as it is ("Match invisible characters"), not the folded text.
    bool match_invisible;
    std::vector<std::string> match;
    std::vector<std::string> no_match;
};

const std::vector<ShippedExample>& ShippedExamples()
{
    static const std::vector<ShippedExample> EXAMPLES{
        {"Tags", "#[\\p{L}\\p{N}_]{1,64}", false,
         {"gm #ferrite", "#\xe6\x97\xa5\xe6\x9c\xac\xe8\xaa\x9e", "#\xd1\x82\xd0\xb5\xd0\xb3_1", "a#b"},
         {"no tags here", "# spaced", "#", "price 5#", "#-dash"}},
        {"Mentions", "@[\\p{L}\\p{N}_]{1,64}", false,
         {"hi @alice", "@\xe5\x90\x8d\xe5\x89\x8d"},
         {"mail at example", "@ alone", "@"}},
        {"Links", "(?i)\\b(?:https?|ftp)://\\S+", false,
         {"see https://example.org/x", "HTTP://X.ORG", "ftp://files.example"},
         {"http:/broken", "https://", "xhttps://a.org", "https:// spaced"}},
        {"Ferrite addresses", "\\b(?:(?:(?i)fec1[02-9ac-hj-np-z]{8,87})|[F3][1-9A-HJ-NP-Za-km-z]{25,34})\\b", false,
         {"pay fec1qxy2kgdygjrsqtzq2n0yrf2493p83kkfjhx0wlh now", "FEC1QXY2KGDYGJRSQTZQ2N0YRF2493P83KKFJHX0WLH",
          "to FJ5sNEXT8kGqvZxQbD2dYwHt7RpLmCa3Ve", "3J98t1WpEZ73CNmQviecrnyiWrnqRhWNLy"},
         {"fec1short", "fec1qxy2kgdygjrsqtzq2n0yrf2493p83kkfjhx0wlhb", "fJ5sNEXT8kGqvZxQbD2dYwHt7RpLmCa3Ve",
          "F0J5sNEXT8kGqvZxQbD2dYwHt7RpLmCa3V", "FJ5sNEXT8kGq"}},
        {"MWEB addresses", "(?i)\\bfecmweb1[02-9ac-hj-np-z]{8,200}\\b", false,
         {"fecmweb1qq2vg3ygw0qy4lgn5v7aqsvhtkfqqqqq", "FECMWEB1QQ2VG3YGW0"},
         {"fecmweb1qq2vg3y", "xfecmweb1qq2vg3ygw0qy", "fecmweb1qq2vg3ygw0b"}},
        {"IP addresses", "\\b(?:(?:25[0-5]|2[0-4]\\d|1?\\d?\\d)\\.){3}(?:25[0-5]|2[0-4]\\d|1?\\d?\\d)(?::\\d{1,5})?\\b", false,
         {"node at 192.168.1.20", "10.0.0.1:9573", "255.255.255.255", "0.0.0.0"},
         {"256.1.1.1", "1.2.3", "999.999.999.999", "version 1.2.3.4a"}},
        {"IPv6 addresses", "(?i)\\b(?:[0-9a-f]{1,4}:){2,7}[0-9a-f]{1,4}\\b", false,
         {"2001:db8:0:0:1:0:0:1", "FE80:0:0:1", "at fe80:1:2 now"},
         {"12:34", "time 10:30", "g001:db8:1"}},
        {"FEC-20 inscriptions", "^\\s*\\{\\s*\"p\"\\s*:\\s*\"(?i)fec-(?:20|721|m)\"", false,
         {"{\"p\":\"fec-20\",\"op\":\"mint\"}", " { \"p\" : \"FEC-721\"}", "{\"p\":\"fec-m\""},
         {"{\"p\":\"brc-20\"}", "x{\"p\":\"fec-20\"}", "{\"P\":\"fec-20\"}", "{\"p\":\"fec-2\"}"}},
        {"Hidden or direction characters",
         "[\\x{00AD}\\x{200B}\\x{202A}-\\x{202E}\\x{2060}-\\x{2064}\\x{2066}-\\x{2069}\\x{2800}\\x{FEFF}\\x{E0000}-\\x{E007F}]", true,
         {"a\xe2\x80\x8b" "b", "x\xe2\x80\xae" "y", "\xef\xbb\xbfhi", "soft\xc2\xad" "hyphen", "blank\xe2\xa0\x80",
          "flag \xf0\x9f\x8f\xb4\xf3\xa0\x81\xa7\xf3\xa0\x81\xa2\xf3\xa0\x81\xb3\xf3\xa0\x81\xa3\xf3\xa0\x81\xb4\xf3\xa0\x81\xbf"},
         {"plain", "\xf0\x9f\x91\xa9\xe2\x80\x8d\xf0\x9f\x92\xbb", "a\xe2\x80\x8e" "b", "\xd9\x85\xd8\xb1\xd8\xad\xd8\xa8\xd8\xa7"}},
        // It reads the decoded text: on the folded text, invisible characters are gone and every white space
        // character is U+0020, so it would let through what its name says it keeps out.
        {"ASCII only", "^[\\x{20}-\\x{7E}\\n]*$", true,
         {"hello world", "two\nlines", ""},
         {"caf\xc3\xa9", "\xf0\x9f\x98\x80", "a\xe2\x80\x8b\xc3\xa9", "ab\xe2\x80\xae" "cd", "ab\xe2\x80\x8b" "cd", "ab\xc2\xad" "cd",
          "\xef\xbb\xbf" "abcd", "ab\xf3\xa0\x81\xa1" "cd", "ab\xc2\xa0" "cd", "ab\xe3\x80\x80" "cd", "ab\tcd", "ab\xc2\x85" "cd"}},
        {"JSON objects", "(?s)^\\s*\\{.*\\}\\s*$", false,
         {"{\"a\":1}", " {\n\"a\": [1,2]\n} "},
         {"not json", "{unclosed", "x {}"}},
    };
    return EXAMPLES;
}

//! The text a filter of the text field reads: the folded text, or with "Match invisible characters" the decoded text.
Text FilterText(const std::string& message, bool match_invisible)
{
    const Text decoded = Decode(message);
    return match_invisible ? decoded : fext::FoldForSearch(decoded, false);
}

} // namespace

BOOST_FIXTURE_TEST_SUITE(fext_matcher_tests, BasicTestingSetup)

BOOST_AUTO_TEST_CASE(language_table)
{
    // Every construct of the language matches the texts it should and not the others.
    struct Construct {
        const char* pattern;
        std::vector<std::string> match;
        std::vector<std::string> no_match;
    };
    const std::vector<Construct> constructs{
        // Literals, escaped metacharacters and code points.
        {"abc", {"abc", "xabcx"}, {"ab", "abx", "a bc", ""}},
        {"\\\\\\.\\^\\$\\|\\?\\*\\+\\(\\)\\[\\]\\{\\}\\-\\/", {"\\.^$|?*+()[]{}-/"}, {"\\.^$|?*+()[]{}-"}},
        {"\xe6\x97\xa5\xe6\x9c\xac", {"\xe6\x97\xa5\xe6\x9c\xac\xe8\xaa\x9e"}, {"\xe6\x97\xa5"}},
        {"a\\nb", {"a\nb"}, {"anb", "a b"}},
        {"a\\tb", {"a\tb"}, {"atb"}},
        {"a\\rb", {"a\rb"}, {"arb"}},
        {"\\x41\\x{42}\\x{1F600}", {"AB\xf0\x9f\x98\x80"}, {"AB"}},
        {"\\x{10FFFF}", {"\xf4\x8f\xbf\xbf"}, {"x"}},
        // Any.
        {"a.c", {"abc", "a\xe2\x82\xac" "c"}, {"a\nc", "ac"}},
        {"(?s)a.c", {"a\nc"}, {"ac"}},
        // Classes.
        {"[abc]", {"xbx"}, {"xyz"}},
        {"[a-c]x", {"bx"}, {"dx"}},
        {"[^a-c]", {"d", "\n"}, {"abc", ""}},
        {"[-a]", {"-"}, {"b"}},
        {"[a-]", {"-"}, {"b"}},
        {"[\\]\\[\\\\\\-]", {"]", "[", "\\", "-"}, {"a"}},
        {"[\\n\\t\\x{263A}]", {"\n", "\t", "\xe2\x98\xba"}, {"n", "t"}},
        {"\\d", {"5"}, {"x", "\xd9\xa5"}},
        {"\\w", {"_", "Z", "9"}, {"\xc3\xa9", "-", " "}},
        {"\\s", {" ", "\xc2\xa0", "\xe3\x80\x80", "\n"}, {"x", "\xe2\x80\x8b"}},
        {"\\D", {"x"}, {"5"}},
        {"\\W", {"\xc3\xa9"}, {"a"}},
        {"\\S", {"x"}, {" "}},
        {"\\p{L}", {"\xc3\xa9", "\xe6\x97\xa5", "Z"}, {"1", " ", "\xf0\x9f\x98\x80"}},
        {"\\p{N}", {"7", "\xd9\xa5", "\xe2\x85\xab"}, {"x"}},
        {"\\p{P}", {"\xc2\xbf", "!"}, {"x", "\xe2\x82\xac"}},
        {"\\p{S}", {"\xe2\x82\xac", "\xf0\x9f\x98\x80", "+"}, {"x", "!"}},
        {"\\p{Z}", {" ", "\xe2\x80\x83"}, {"\t", "x"}},
        {"\\p{M}", {"e\xcc\x81"}, {"e", "\xce\xb9"}},
        // Under (?i) a class matches what one of its members folds to: U+0345, a mark, folds to U+03B9 (iota).
        {"(?i)\\p{M}", {"e\xcc\x81", "\xce\xb9", "\xce\x99"}, {"e"}},
        {"\\p{ASCII}", {"~"}, {"\xc3\xa9"}},
        {"\\P{L}", {"1"}, {"a", ""}},
        // The named sets under (?i), each from its own closure.
        {"(?i)\\p{L}", {"A", "\xc3\xa9"}, {"7"}},
        {"(?i)\\P{L}", {"7"}, {"a", "A"}},
        {"(?i)\\p{N}", {"\xe2\x85\xa7", "\xe2\x85\xb7"}, {"x"}},
        {"(?i)\\s", {"\xc2\xa0", " "}, {"x"}},
        // A wide range written twice under (?i) is the same class as written once.
        {"(?i)[!-\\x{1F600}!-\\x{1F600}]", {"k", "\xe2\x84\xaa", "1"}, {" "}},
        {"(?i)[!-\\x{1F600}]", {"k", "\xe2\x84\xaa", "1"}, {" "}},
        {"[\\p{L}\\d_]", {"_", "3", "\xc3\xa9"}, {"-"}},
        // Groups and alternation.
        {"(ab)+c", {"ababc"}, {"ac", "abab"}},
        {"(?:ab)c", {"abc"}, {"ab", "ac"}},
        {"()a", {"a"}, {"b"}},
        {"x(a|)y", {"xy", "xay"}, {"xby"}},
        {"cat|dog", {"hotdog"}, {"cow"}},
        // Repetition, greedy and lazy.
        {"ba*c", {"bc", "baac"}, {"b c"}},
        {"ba+c", {"bac", "baaac"}, {"bc"}},
        {"ba?c", {"bc", "bac"}, {"baac"}},
        {"ba{2}c", {"baac"}, {"bac", "baaac"}},
        {"ba{2,}c", {"baac", "baaaac"}, {"bac"}},
        {"ba{1,2}c", {"bac", "baac"}, {"bc", "baaac"}},
        {"ba{0}c", {"bc"}, {"bac"}},
        {"ba*?c", {"bc", "baac"}, {"b"}},
        {"ba+?c", {"bac"}, {"bc"}},
        {"ba??c", {"bc"}, {"baac"}},
        {"ba{1,2}?c", {"baac"}, {"baaac"}},
        // Anchors.
        {"^ab", {"abc"}, {"cab", "c\nab"}},
        {"ab$", {"cab"}, {"abc", "ab\nc"}},
        {"\\Aab", {"abc"}, {"cab"}},
        {"ab\\z", {"cab"}, {"abc"}},
        {"(?m)^ab", {"c\nab"}, {"cab"}},
        {"(?m)ab$", {"ab\nc"}, {"abc"}},
        {"\\bcat\\b", {"a cat.", "cat"}, {"concat", "cats"}},
        {"\\Bcat", {"concat"}, {"cat", "a cat"}},
        // Flags: simple case folding, scoped to the rest of the enclosing group.
        {"(?i)abc", {"ABC", "aBc"}, {"abd"}},
        {"(?i)\xcf\x83", {"\xce\xa3", "\xcf\x82"}, {"s"}},
        {"(?i)k", {"K", "\xe2\x84\xaa"}, {"x"}},
        {"(?i)[a-c]", {"B"}, {"D"}},
        {"(?i)[^a]", {"b"}, {"a", "A"}},
        {"(?i)\\x{C9}", {"\xc3\xa9"}, {"e"}},
        {"a(?i)b", {"aB"}, {"AB", "Ab"}},
        {"(?:(?i)a)b", {"Ab"}, {"AB"}},
        {"(?:(?i)a|b)", {"B"}, {"c"}},
        {"(?i)a(?-i)b", {"Ab"}, {"AB"}},
        {"(?im)^A", {"x\na"}, {"xa"}},
        {"(?ms)a.^b", {"a\nb"}, {"ab"}},
    };
    for (const Construct& c : constructs) {
        const std::shared_ptr<const Pattern> pattern = Compile(c.pattern);
        for (const std::string& text : c.match) BOOST_CHECK_MESSAGE(Matches(pattern, text), Show(c.pattern) + " should match " + Show(text));
        for (const std::string& text : c.no_match) BOOST_CHECK_MESSAGE(!Matches(pattern, text), Show(c.pattern) + " should not match " + Show(text));
    }

    // Plain patterns: every character stands for itself; case folding only when asked.
    std::string error;
    size_t position = 0;
    const auto plain = Pattern::Compile("a.b(", true, true, PatternLimits{}, error, position);
    BOOST_REQUIRE(plain && plain->IsPlain());
    BOOST_CHECK(Matches(plain, "x a.b( y"));
    BOOST_CHECK(!Matches(plain, "axb("));
    BOOST_CHECK(!Matches(plain, "A.B("));
    const auto plain_folded = Pattern::Compile("A.B(", true, false, PatternLimits{}, error, position);
    BOOST_REQUIRE(plain_folded);
    BOOST_CHECK(Matches(plain_folded, "a.b("));
    BOOST_CHECK_EQUAL(Refusal("a\xe2\x80\x8b", PatternLimits{}, true), "write it as \\x{200B} at 1");
    // A pattern of the language is case-sensitive unless it says (?i), whatever the plain setting says.
    const auto not_folded = Pattern::Compile("abc", false, false, PatternLimits{}, error, position);
    BOOST_REQUIRE(not_folded);
    BOOST_CHECK(!Matches(not_folded, "ABC"));

    // A text may hold values that are not code points (DecodeUtf8 never makes them): a negated class and `.` match
    // every 32-bit value they do not exclude, a named set only code points.
    for (const char* any : {"[^a]", ".", "(?i)[^a]", "\\P{L}"}) BOOST_CHECK(Run(Compile(any), Text{0x110000}).result == MatchResult::MATCH);
    for (const char* none : {"\\p{L}", "(?i)\\p{L}", "[\\x00-\\x{10FFFF}]"}) BOOST_CHECK(Run(Compile(none), Text{0x110000}).result == MatchResult::NO_MATCH);

    // Case folding agrees with the tables for every pair of ASCII characters.
    for (uint32_t p = 0x20; p < 0x7F; ++p) {
        const auto pattern = Compile(strprintf("(?i)\\x{%X}", p));
        for (uint32_t t = 0; t < 0x80; ++t) {
            const bool same = fext::unicode::SimpleCaseFold(p) == fext::unicode::SimpleCaseFold(t);
            BOOST_CHECK_EQUAL(Run(pattern, Text{t}).result == MatchResult::MATCH, same);
        }
    }

    // Everything outside the language is refused, with what and where (the index of the code point).
    const std::vector<std::pair<std::string, std::string>> refused{
        // Characters that are refused raw, and text that is not UTF-8.
        {"a\xe2\x80\x8b" "b", "write it as \\x{200B} at 1"},
        {"a\tb", "write it as \\t at 1"},
        {"a\nb", "write it as \\n at 1"},
        {"a\rb", "write it as \\r at 1"},
        {"\x01", "write it as \\x{0001} at 0"},
        // The first character that must be escaped is named, whichever rule refuses it.
        {"a\tb\xe2\x80\x8b" "c", "write it as \\t at 1"},
        {"a\x01" "b\nc", "write it as \\x{0001} at 1"},
        {"\r\n", "write it as \\r at 0"},
        // White space other than U+0020 looks like a space, and the folded text has none of it.
        {"a\xc2\xa0" "b", "write it as \\x{00A0} at 1"},
        {"a\xe3\x80\x80" "b", "write it as \\x{3000} at 1"},
        {"a\xe2\x80\x83" "b", "write it as \\x{2003} at 1"},
        {"a\xc2\x85" "b", "write it as \\x{0085} at 1"},
        // A joiner or variation selector is refused raw even where the display keeps it.
        {"\xf0\x9f\x91\xa9\xe2\x80\x8d\xf0\x9f\x92\xbb", "write it as \\x{200D} at 1"},
        {"\xe2\x98\xba\xef\xb8\x8f", "write it as \\x{FE0F} at 1"},
        {"x\xe2\x80\xae", "write it as \\x{202E} at 1"},
        {"\xc2\xad", "write it as \\x{00AD} at 0"},
        {"e\xcc\x81\xcc\x81\xcc\x81\xcc\x81\xcc\x81\xcc\x81\xcc\x81\xcc\x81\xcc\x81", "write it as \\x{0301} at 9"},
        {"ab\xff", "not valid UTF-8 at 2"},
        // Escapes.
        {"\\0", "unsupported escape at 0"},
        {"\\u0041", "unsupported escape at 0"},
        {"\\cA", "unsupported escape at 0"},
        {"\\G", "unsupported escape at 0"},
        {"\\Z", "unsupported escape at 0"},
        {"\\K", "unsupported escape at 0"},
        {"\\q", "unsupported escape at 0"},
        {"\\#", "unsupported escape at 0"},
        {"a\\", "trailing backslash at 1"},
        {"(a)\\1", "backreference at 3"},
        {"\\k<a>", "backreference at 0"},
        {"\\x{110000}", "code point above U+10FFFF at 0"},
        {"\\x{D800}", "surrogate code point at 0"},
        {"[\\x{DFFF}]", "surrogate code point at 1"},
        {"\\x{}", "bad \\x{...} escape at 0"},
        {"\\x{1234567}", "bad \\x{...} escape at 0"},
        {"\\xG1", "bad \\x escape at 0"},
        // Classes.
        {"[[:alpha:]]", "POSIX class; write \\p{L} or a range at 1"},
        {"[a[b]]", "[ inside brackets; write it as \\[ at 2"},
        {"[a-z&&b]", "class intersection or subtraction at 4"},
        {"[a-z--b]", "class intersection or subtraction at 4"},
        {"\\p{Han}", "unsupported property at 0"},
        {"\\p{Any}", "unsupported property at 0"},
        // Names with code points above U+007F, whose low bytes spell "L" and "ASCII".
        {"\\p{\xc5\x8c}", "unsupported property at 0"},
        {"\\p{\xf0\x9f\x99\x8c}", "unsupported property at 0"},
        {"\\p{\xc5\x81\xc5\x93\xc5\x83\xc5\x89\xc5\x89}", "unsupported property at 0"},
        {"\\pL", "bad property; write \\p{L} at 0"},
        {"\\p{L", "bad property; write \\p{L} at 0"},
        {"[\\D]", "negated class inside brackets at 1"},
        {"[\\P{L}]", "negated class inside brackets at 1"},
        {"[]", "empty class at 0"},
        {"[^]", "empty class at 0"},
        {"[z-a]", "range out of order at 1"},
        {"[\\d-z]", "range with a class at 1"},
        {"[a", "missing ] at 0"},
        // Groups.
        {"(?<n>a)", "named group at 0"},
        {"(?P<n>a)", "named group at 0"},
        {"(?'n'a)", "named group at 0"},
        {"(a)(?P=n)", "backreference at 3"},
        {"(?=a)", "lookahead at 0"},
        {"(?!a)", "lookahead at 0"},
        {"(?<=a)", "lookbehind at 0"},
        {"(?<!a)", "lookbehind at 0"},
        {"(?>a)", "atomic group at 0"},
        {"(?(1)a|b)", "conditional at 0"},
        {"(?R)", "recursion at 0"},
        {"(?1)", "recursion at 0"},
        {"(?#c)", "comment at 0"},
        {"(?x)a", "unsupported flag at 2"},
        {"(?U)", "unsupported flag at 2"},
        {"(?i:a)", "flags with a group; write (?i) inside the group at 0"},
        {"(?)", "unsupported group at 0"},
        {"(a", "missing ) at 0"},
        {"a)", "unmatched ) at 1"},
        {"a]", "unmatched ]; write it as \\] at 1"},
        {"a}", "unmatched }; write it as \\} at 1"},
        // Repetition.
        {"a*+", "possessive repetition at 2"},
        {"a++", "possessive repetition at 2"},
        {"*a", "nothing to repeat at 0"},
        {"(*a)", "nothing to repeat at 1"},
        {"a|*", "nothing to repeat at 2"},
        {"^*", "nothing to repeat at 1"},
        {"\\b+", "nothing to repeat at 2"},
        {"(?i)*", "nothing to repeat at 4"},
        {"{1}", "nothing to repeat at 0"},
        {"a**", "repetition of a repetition; write a group at 2"},
        {"a{2}{3}", "repetition of a repetition; write a group at 4"},
        {"a{1001}", "repeat count above 1000 at 1"},
        {"a{2,1}", "repeat range out of order at 1"},
        {"a{", "bad repetition; write a { as \\{ at 1"},
        {"a{x}", "bad repetition; write a { as \\{ at 1"},
        {"a{,3}", "bad repetition; write a { as \\{ at 1"},
    };
    for (const auto& r : refused) BOOST_CHECK_EQUAL(Refusal(r.first), r.second);
}

BOOST_AUTO_TEST_CASE(hostile_table)
{
    // Costly patterns and texts, one message each, the VM alone (no literal is looked for first): each answer and the
    // exact steps it takes, without a budget and with the budget of one message, where it stops at exactly
    // MESSAGE_STEP_BUDGET steps. (?:a?){1000}a{1000} is the one row that ends in a match: at the 1,000th `a`, where
    // its count includes the threads run at that position before the one that reaches MATCH. The two largest
    // programs run on 4 KiB of text, to keep the case short; on 64 KiB they take about 10^9 steps without a budget.
    const Text a64(65536, 'a');
    Text a64b = a64;
    a64b.push_back('b');
    const Text a4(4096, 'a');
    const Text a1m(1 << 20, 'a');
    struct Row {
        const char* pattern;
        const Text& text;
        uint64_t steps;
        MatchResult result;
        MatchResult result_with_budget; // with MESSAGE_STEP_BUDGET
    };
    const MatchResult NO = MatchResult::NO_MATCH, YES = MatchResult::MATCH, OPEN = MatchResult::NOT_DECIDED;
    const std::vector<Row> rows{
        {"(a|aa)*b", a64, 1048578, NO, NO},
        {"(a+)+$", a64b, 1441783, NO, NO},
        {"(.*a){20}x", a64, 10615313, NO, OPEN},
        {"(?:a?){1000}a{1000}", a64, 5000003, YES, OPEN},
        {"(?:a|b|c|d){999}(?:x|y)", a4, 57519027, NO, OPEN},
        {"(?:[a-z]|[a-z][a-z]){1000}x", a4, 35972193, NO, OPEN},
        {"(a|aa)*b", a1m, 16777218, NO, OPEN},
    };
    for (const Row& row : rows) {
        const std::shared_ptr<const Pattern> pattern = Compile(row.pattern);
        const Outcome free = Run(pattern, row.text);
        BOOST_CHECK_MESSAGE(free.result == row.result, row.pattern);
        BOOST_CHECK_MESSAGE(free.steps == row.steps, strprintf("%s: %u steps, not %u", row.pattern, free.steps, row.steps));
        const Outcome budgeted = Run(pattern, row.text, fext::MESSAGE_STEP_BUDGET);
        BOOST_CHECK_MESSAGE(budgeted.result == row.result_with_budget, row.pattern);
        BOOST_CHECK_EQUAL(budgeted.steps, budgeted.result == MatchResult::NOT_DECIDED ? fext::MESSAGE_STEP_BUDGET : row.steps);
    }
    // The rows the limits refuse: (?:a|b|c|d){1000}x has 10,002 instructions, two more than MAX_PROGRAM_SIZE.
    std::string nested(100, '(');
    nested += "a" + std::string(100, ')');
    BOOST_CHECK_EQUAL(Refusal("(?:a{1000}){1000}"), "pattern too large at 0");
    BOOST_CHECK_EQUAL(Refusal(nested), "nesting too deep at 64");
    BOOST_CHECK_EQUAL(Refusal("(?:a|b|c|d){1000}x"), "pattern too large at 0");
}

BOOST_AUTO_TEST_CASE(limits)
{
    // The default limits are the matcher's named constants.
    const PatternLimits defaults;
    BOOST_CHECK_EQUAL(defaults.max_pattern_bytes, 4096U);
    BOOST_CHECK_EQUAL(defaults.max_nesting, 64U);
    BOOST_CHECK_EQUAL(defaults.max_repeat, 1000U);
    BOOST_CHECK_EQUAL(defaults.max_program, 10000U);
    BOOST_CHECK_EQUAL(defaults.max_class_ranges, 10000U);
    BOOST_CHECK_EQUAL(defaults.max_pattern_class_ranges, 10000U);

    // Each limit takes its value and refuses one more.
    BOOST_CHECK_EQUAL(Compile(std::string(4096, 'a'))->ProgramSize(), 4097U);
    BOOST_CHECK_EQUAL(Refusal(std::string(4097, 'a')), "pattern too long at 0");
    // The limit counts bytes: 1,024 characters of four bytes each fit, one more byte does not.
    std::string emoji;
    for (int i = 0; i < 1024; ++i) emoji += "\xf0\x9f\x98\x80";
    BOOST_CHECK_EQUAL(Compile(emoji)->ProgramSize(), 1025U);
    BOOST_CHECK_EQUAL(Refusal(emoji + "a"), "pattern too long at 0");
    const auto nest = [](size_t depth) { return std::string(depth, '(') + "a" + std::string(depth, ')'); };
    BOOST_CHECK_EQUAL(Compile(nest(64))->ProgramSize(), 2U);
    BOOST_CHECK_EQUAL(Refusal(nest(65)), "nesting too deep at 64");
    BOOST_CHECK_EQUAL(Compile("a{1000}")->ProgramSize(), 1001U);
    BOOST_CHECK_EQUAL(Compile("a{0,1000}")->ProgramSize(), 2001U);
    BOOST_CHECK_EQUAL(Compile("a{1000,}")->ProgramSize(), 1004U);
    BOOST_CHECK_EQUAL(Refusal("a{1001}"), "repeat count above 1000 at 1");
    BOOST_CHECK_EQUAL(Refusal("a{0,1001}"), "repeat count above 1000 at 1");
    BOOST_CHECK_EQUAL(Refusal("a{1001,}"), "repeat count above 1000 at 1");
    BOOST_CHECK_EQUAL(Refusal("a{99999999999999999999}"), "repeat count above 1000 at 1");
    // 2^64 would read as 0 if the count were not held at max_repeat + 1 as it is read.
    BOOST_CHECK_EQUAL(Refusal("a{18446744073709551616}"), "repeat count above 1000 at 1");
    BOOST_CHECK_EQUAL(Compile("(?:a{1000}){9}a{999}")->ProgramSize(), 10000U);
    BOOST_CHECK_EQUAL(Refusal("(?:a{1000}){9}a{1000}"), "pattern too large at 0");
    // Counts that would overflow are refused like any large count.
    BOOST_CHECK_EQUAL(Refusal("(?:(?:(?:(?:a{1000}){1000}){1000}){1000}){1000}"), "pattern too large at 0");

    // A class of exactly max_class_ranges ranges, and one more (the pattern limit is raised to write them).
    PatternLimits wide;
    wide.max_pattern_bytes = 1000000;
    const auto spaced_class = [](size_t ranges) {
        std::string out = "[";
        for (size_t i = 0; i < ranges; ++i) out += strprintf("\\x{%X}", 0x10000 + 2 * i);
        return out + "]";
    };
    BOOST_CHECK_EQUAL(Compile(spaced_class(10000), wide)->ProgramSize(), 2U);
    BOOST_CHECK_EQUAL(Refusal(spaced_class(10001), wide), "class too large at 0");
    // A negated class counts the ranges of its complement: [^a] is two ranges.
    PatternLimits two_ranges;
    two_ranges.max_class_ranges = 2;
    BOOST_CHECK_EQUAL(Compile("[^a]", two_ranges)->ProgramSize(), 2U);
    BOOST_CHECK_EQUAL(Refusal("[^ac]", two_ranges), "class too large at 0");
    // A lower limit is enforced as given.
    PatternLimits small;
    small.max_program = 5;
    small.max_nesting = 1;
    small.max_repeat = 3;
    small.max_pattern_bytes = 6;
    BOOST_CHECK_EQUAL(Compile("abcd", small)->ProgramSize(), 5U);
    BOOST_CHECK_EQUAL(Refusal("abcde", small), "pattern too large at 0");
    BOOST_CHECK_EQUAL(Refusal("((a))", small), "nesting too deep at 1");
    BOOST_CHECK_EQUAL(Refusal("a{4}", small), "repeat count above 3 at 1");
    BOOST_CHECK_EQUAL(Refusal("abcdefg", small), "pattern too long at 0");

    // Repeat and program limits above 32 bits count as 2^32 - 2, the largest count a program holds: a count or a size
    // is never cut.
    PatternLimits huge;
    huge.max_repeat = std::numeric_limits<size_t>::max();
    huge.max_program = std::numeric_limits<size_t>::max();
    const auto five = Compile("ba{5}c", huge);
    BOOST_CHECK_EQUAL(five->ProgramSize(), 8U);
    BOOST_CHECK(Matches(five, "baaaaac") && !Matches(five, "bc"));
    BOOST_CHECK_EQUAL(Refusal("a{4294967295}", huge), "repeat count above 4294967294 at 1");
    BOOST_CHECK_EQUAL(Refusal("a{4294967294}", huge), "pattern too large at 0");
    // Sizes are cut to just above the limit as they are counted, so a product never wraps: uncut, the alternation
    // would count 2^32 + 3 and 2^32 - 2 copies of it a number under the limit.
    BOOST_CHECK_EQUAL(Refusal("(?:(?:a{65536}){65536}|a|a){4294967294}", huge), "pattern too large at 0");

    // The ranges of all the classes of a pattern together. A class written again the same way is stored once, so
    // `\p{L}` 800 times holds 660 ranges; 15 different classes of 661 ranges fit in 10,000, the 16th does not.
    std::string same, folded_same;
    for (int i = 0; i < 800; ++i) same += "\\p{L}";
    for (int i = 0; i < 680; ++i) folded_same += "\\P{L}";
    BOOST_CHECK_EQUAL(Compile(same)->ProgramSize(), 801U);
    BOOST_CHECK_EQUAL(Compile("(?i)" + folded_same)->ProgramSize(), 681U);
    std::string different;
    for (const char extra : std::string("0123456789!#%&+,")) different += std::string("[\\p{L}") + extra + "]";
    BOOST_CHECK_EQUAL(Compile(different.substr(0, 15 * 8))->ProgramSize(), 16U);
    BOOST_CHECK_EQUAL(Refusal(different), "classes too large at 120");
    PatternLimits two_in_all;
    two_in_all.max_pattern_class_ranges = 2;
    BOOST_CHECK_EQUAL(Compile("[ab][cd][ab][ab]", two_in_all)->ProgramSize(), 5U);
    BOOST_CHECK_EQUAL(Refusal("[ab][cd][ef]", two_in_all), "classes too large at 8");
    // The same writing under another case setting is another class.
    PatternLimits one_in_all;
    one_in_all.max_pattern_class_ranges = 1;
    BOOST_CHECK_EQUAL(Compile("[a][a]", one_in_all)->ProgramSize(), 3U);
    BOOST_CHECK_EQUAL(Refusal("[a](?i)[a]", one_in_all), "classes too large at 7");
    // A class counts its ranges before its last merge: under (?i) a range over every folding counts one and the
    // 1,457 foldings of the tables, written once or twice; so six such classes that differ fit in 10,000 and the
    // seventh does not, though each holds one range.
    PatternLimits folds;
    folds.max_pattern_class_ranges = 1458;
    BOOST_CHECK_EQUAL(Compile("(?i)[!-\\x{1F600}!-\\x{1F600}]", folds)->ProgramSize(), 2U);
    folds.max_pattern_class_ranges = 1457;
    BOOST_CHECK_EQUAL(Refusal("(?i)[!-\\x{1F600}]", folds), "classes too large at 4");
    std::string seven = "(?i)";
    for (const char extra : std::string("abcdefg")) seven += std::string("[!-\\x{1F600}") + extra + "]";
    BOOST_CHECK_EQUAL(Compile(seven.substr(0, 4 + 6 * 14))->ProgramSize(), 7U);
    BOOST_CHECK_EQUAL(Refusal(seven), "classes too large at 88");
    // A class written the natural way counts what it holds: (?i)[a-z] one range, (?i)[^\\x00-\\x7F] 27.
    PatternLimits tight;
    tight.max_pattern_class_ranges = 28;
    BOOST_CHECK_EQUAL(Compile("(?i)[a-z](?i)[^\\x00-\\x7F]", tight)->ProgramSize(), 3U);
}

BOOST_AUTO_TEST_CASE(examples_match_samples)
{
    // Each shipped example filter compiles, matches its samples and none of its counter-samples, as the filter reads
    // the text (the folded text, or the decoded text for the one that matches invisible characters).
    for (const ShippedExample& example : ShippedExamples()) {
        const std::shared_ptr<const Pattern> pattern = Compile(example.pattern);
        for (const std::string& sample : example.match) {
            BOOST_CHECK_MESSAGE(Run(pattern, FilterText(sample, example.match_invisible)).result == MatchResult::MATCH,
                                strprintf("%s should match %s", example.name, Show(sample)));
        }
        for (const std::string& sample : example.no_match) {
            BOOST_CHECK_MESSAGE(Run(pattern, FilterText(sample, example.match_invisible)).result == MatchResult::NO_MATCH,
                                strprintf("%s should not match %s", example.name, Show(sample)));
        }
    }
    // The example for invisible characters needs "Match invisible characters": the folded text has none of them.
    const auto hidden = Compile(ShippedExamples()[8].pattern);
    BOOST_CHECK(Run(hidden, FilterText("a\xe2\x80\x8b" "b", false)).result == MatchResult::NO_MATCH);

    // Over the corpus of made-up messages every example decides every message within one message's budget, and the
    // examples for kinds of text the corpus holds find some.
    const std::vector<std::string> corpus = fext::test::MakeMessageCorpus(5000, 7);
    for (const ShippedExample& example : ShippedExamples()) {
        Matcher matcher(Compile(example.pattern));
        size_t found = 0;
        for (const std::string& message : corpus) {
            StepBudget budget;
            const MatchResult result = matcher.Search(FilterText(message, example.match_invisible), budget);
            BOOST_REQUIRE_MESSAGE(result == MatchResult::MATCH || result == MatchResult::NO_MATCH, example.name);
            found += result == MatchResult::MATCH;
        }
        const std::string name{example.name};
        const bool in_corpus = name == "Tags" || name == "Links" || name == "Ferrite addresses" || name == "IP addresses" ||
                               name == "FEC-20 inscriptions" || name == "ASCII only" || name == "JSON objects";
        BOOST_CHECK_MESSAGE((found > 0) == in_corpus, strprintf("%s found %u messages", example.name, found));
    }
}

BOOST_AUTO_TEST_CASE(prefilter_equivalent)
{
    // A filter set looks for each pattern's required literal first and runs the VM only where it occurs. Over the
    // corpus, texts in other letter cases, and the samples, the answer is the VM's alone for every pattern.
    std::vector<std::string> patterns;
    for (const ShippedExample& example : ShippedExamples()) patterns.push_back(example.pattern);
    patterns.insert(patterns.end(), {"hello", "(?i)HELLO w", "x(?i)tag1", "#T(?i)ag1", "ab+c", "a+b", "fec1q", "(?i)fec1q", "\"fec-",
                                     "p/1\\d+", "(?:https)://", "ba?r", "#tag[0-9]", "\xe4\xbd\xa0\xe5\xa5\xbd \\S", "(?i)\xd0\x9f\xd0\xa0\xd0\x98",
                                     // Runs that begin with a repeated character and mix case-insensitive characters
                                     // with case-sensitive ones: the run is folded as a whole.
                                     "(?i)a+(?-i)bc", "a+(?i)bc", "(?i)ab+(?-i)c"});
    std::vector<std::string> messages = fext::test::MakeMessageCorpus(4000, 11);
    for (const std::string& m : std::vector<std::string>(messages.begin(), messages.begin() + 400)) {
        std::string upper = m;
        std::transform(upper.begin(), upper.end(), upper.begin(), [](char c) { return c >= 'a' && c <= 'z' ? char(c - 32) : c; });
        messages.push_back(upper);
    }
    messages.insert(messages.end(), {"HELLO World", "Https://EXAMPLE.org", "abbbc", "aab", "#TAG1 xTAG1", "\xd0\x9f\xd1\x80\xd0\xb8\xd0\xb2\xd0\xb5\xd1\x82",
                                     "Abc", "aBC", "ABBc", "abBc", "AAbc", "xAbcx", "Abd", "ABC"});
    for (const ShippedExample& example : ShippedExamples()) {
        messages.insert(messages.end(), example.match.begin(), example.match.end());
        messages.insert(messages.end(), example.no_match.begin(), example.no_match.end());
    }
    size_t literal_absent = 0;
    for (const std::string& p : patterns) {
        const std::shared_ptr<const Pattern> pattern = Compile(p);
        FilterEntry entry;
        entry.role = FilterRole::INCLUDE;
        entry.pattern = pattern;
        FilterRunner runner(BuildSet({entry}));
        Matcher matcher(pattern);
        for (const std::string& message : messages) {
            const Text text = FilterText(message, false);
            StepBudget alone, filtered;
            const MatchResult vm = matcher.Search(text, alone);
            const MessageVerdict& verdict = runner.Run(Texts(text), filtered);
            BOOST_CHECK_MESSAGE(verdict.results[0] == vm, strprintf("%s on %s", Show(p), Show(message)));
            // The literal is in every text the pattern matches (folded when the pattern says so).
            const Text& literal = pattern->RequiredLiteral();
            const bool occurs = Occurs(pattern->RequiredLiteralFolded() ? FoldEach(text) : text, literal);
            if (vm == MatchResult::MATCH) BOOST_CHECK_MESSAGE(occurs, strprintf("%s on %s", Show(p), Show(message)));
            literal_absent += !occurs;
        }
    }
    // The literals do keep most messages from the VM.
    BOOST_CHECK_GT(literal_absent, messages.size() * 10);
    // Some literals: `://` for links, folded; "fec1" for the bech32 form; none with top-level |.
    BOOST_CHECK(Compile(ShippedExamples()[2].pattern)->RequiredLiteral() == Ascii("://"));
    BOOST_CHECK(Compile(ShippedExamples()[2].pattern)->RequiredLiteralFolded());
    BOOST_CHECK(Compile("\\bfec1[02-9ac-hj-np-z]{8,87}\\b")->RequiredLiteral() == Ascii("fec1"));
    BOOST_CHECK(Compile(ShippedExamples()[7].pattern)->RequiredLiteral() == Ascii("\"fec-"));
    BOOST_CHECK(Compile("abc|abd")->RequiredLiteral().empty());
    BOOST_CHECK(Compile("ab?c")->RequiredLiteral() == Ascii("a"));
    BOOST_CHECK(Compile("xa+y")->RequiredLiteral() == Ascii("xa"));
    // Pieces that match only the empty text do not end a run.
    BOOST_CHECK(Compile("ab()cd")->RequiredLiteral() == Ascii("abcd"));
    BOOST_CHECK(Compile("ab(?:x){0}cd")->RequiredLiteral() == Ascii("abcd"));

    // The literal spares the VM: on a message without it, the set takes only the steps of its scan; on one with it,
    // the VM's steps too.
    FilterRunner links(BuildSet({Entry(FilterRole::INCLUDE, ShippedExamples()[2].pattern)}));
    const Text without = FilterText("no link here at all", false), with = FilterText("see https://example.org", false);
    StepBudget budget;
    BOOST_CHECK(links.Run(Texts(without), budget).results[0] == MatchResult::NO_MATCH);
    BOOST_CHECK_EQUAL(fext::MESSAGE_STEP_BUDGET - budget.left, ScanSteps({Ascii("://")}, true, without));
    budget = StepBudget{};
    BOOST_CHECK(links.Run(Texts(with), budget).results[0] == MatchResult::MATCH);
    BOOST_CHECK_GT(fext::MESSAGE_STEP_BUDGET - budget.left, ScanSteps({Ascii("://")}, true, with) + 20);
}

BOOST_AUTO_TEST_CASE(not_decided)
{
    // A filter that the budget did not let decide counts as no match: an include filter or a search does not show the
    // message, an exclude filter does not hide it, a highlight filter does not colour it. (?:.*a){20}(?:x|y) has no
    // required literal and needs about 10.6 million steps on 64 KiB of text, so it never decides within one budget.
    const std::string costly = "(?:.*a){20}(?:x|y)";
    const Text text(65536, 'a');
    struct Case {
        FilterRole role;
        bool shown;
    };
    for (const Case& c : {Case{FilterRole::INCLUDE, false}, Case{FilterRole::SEARCH, false}, Case{FilterRole::EXCLUDE, true}, Case{FilterRole::HIGHLIGHT, true}}) {
        FilterRunner runner(BuildSet({Entry(c.role, costly), Entry(FilterRole::HIGHLIGHT, "a", true)}));
        StepBudget budget;
        const MessageVerdict& verdict = runner.Run(Texts(text), budget);
        BOOST_CHECK(verdict.results[0] == MatchResult::NOT_DECIDED);
        BOOST_CHECK_EQUAL(budget.left, 0U);
        BOOST_CHECK_EQUAL(verdict.shown, c.shown);
        BOOST_CHECK_EQUAL(verdict.not_decided, 1U);
        BOOST_CHECK(!verdict.cancelled);
        // The plain highlight decided in the plain pass, before the budget was spent; a costly highlight before it in
        // the file does not take its colour, and a message that is not shown has none.
        BOOST_CHECK(verdict.results[1] == MatchResult::MATCH);
        BOOST_CHECK_EQUAL(verdict.highlight, c.shown ? 1U : MessageVerdict::NO_HIGHLIGHT);
    }
    // Such filters decide on a short message, and then they count: a matching include filter shows it, a matching
    // exclude filter hides it.
    const Text short_text = Ascii("aaay");
    for (const FilterRole role : {FilterRole::INCLUDE, FilterRole::EXCLUDE}) {
        FilterRunner runner(BuildSet({Entry(role, "(?:.*a){2}(?:x|y)")}));
        StepBudget budget;
        const MessageVerdict& verdict = runner.Run(Texts(short_text), budget);
        BOOST_CHECK(verdict.results[0] == MatchResult::MATCH);
        BOOST_CHECK_EQUAL(verdict.shown, role == FilterRole::INCLUDE);
    }
    // An include filter that did not decide does not hide the message when another include filter matches it.
    FilterRunner either(BuildSet({Entry(FilterRole::INCLUDE, costly), Entry(FilterRole::INCLUDE, "aaa", true)}));
    StepBudget budget;
    BOOST_CHECK(either.Run(Texts(text), budget).shown);

    // When the plain pass is stopped by the budget, a pattern whose literal it had not found yet is NOT_DECIDED, not
    // NO_MATCH: the literal may come later in the text. One whose literal it found would run (and here has no step
    // left), and a plain entry not found is NOT_DECIDED too.
    const Text long_text = Ascii(std::string(1000, 'b') + "zz" + std::string(1000, 'b'));
    FilterRunner stopped(BuildSet({Entry(FilterRole::INCLUDE, "zz+y"), Entry(FilterRole::HIGHLIGHT, "b+c"), Entry(FilterRole::HIGHLIGHT, "zz", true)}));
    StepBudget little;
    little.left = 100;
    const MessageVerdict& verdict = stopped.Run(Texts(long_text), little);
    BOOST_CHECK(verdict.results[0] == MatchResult::NOT_DECIDED);
    BOOST_CHECK(verdict.results[2] == MatchResult::NOT_DECIDED);
    BOOST_CHECK(!verdict.shown);
    BOOST_CHECK_EQUAL(little.left, 0U);
}

BOOST_AUTO_TEST_CASE(step_bound)
{
    // Steps never exceed (2n + 1) x m for a text of n code points and a program of m instructions: each position's
    // list holds at most m threads, each charged once when it is added and once when it runs. Checked for random
    // patterns and texts, and for patterns whose lists are nearly full at every position. And the budget is exact:
    // a search given exactly the steps it needs gives the same answer with nothing left, and one step less makes it
    // NOT_DECIDED with every step spent.
    FastRandomContext rng(true);
    const auto check = [](const std::shared_ptr<const Pattern>& pattern, const Text& text, const std::string& name) {
        const Outcome free = Run(pattern, text);
        const uint64_t bound = (2 * text.size() + 1) * pattern->ProgramSize();
        BOOST_CHECK_MESSAGE(free.steps <= bound, strprintf("%s: %u steps over the bound %u", name, free.steps, bound));
        const Outcome exact = Run(pattern, text, free.steps);
        BOOST_CHECK_MESSAGE(exact.result == free.result && exact.steps == free.steps, name);
        if (free.steps > 0) {
            const Outcome short_one = Run(pattern, text, free.steps - 1);
            BOOST_CHECK_MESSAGE(short_one.result == MatchResult::NOT_DECIDED && short_one.steps == free.steps - 1, name);
        }
        const Outcome none = Run(pattern, text, 0);
        BOOST_CHECK(none.result == MatchResult::NOT_DECIDED && none.steps == 0);
    };
    for (int i = 0; i < 2000; ++i) {
        const RandomCase c = RandomPattern(rng);
        const std::shared_ptr<const Pattern> pattern = Compile(c.pattern);
        for (int t = 0; t < 3; ++t) check(pattern, RandomText(rng, 200), c.pattern);
    }
    // Dense lists: almost every instruction is in the list at almost every position.
    for (const char* p : {"(a|aa)*b", "(?:a?){50}(?:b|c)", "(?:a|a|a)*(?:a?a?)*x", "(?:(?:a*)*)*b"}) {
        check(Compile(p), Text(5000, 'a'), p);
    }
}

BOOST_AUTO_TEST_CASE(random_patterns_match_reference)
{
    // Random patterns of literals, classes, `.`, anchors, word boundaries, groups, alternation and every repetition,
    // with and without (?i) and (?m), against a reference that computes, for each piece of the pattern, the positions
    // where it can end: the matcher's answer is the reference's for every text.
    FastRandomContext rng(true);
    for (int i = 0; i < 3000; ++i) {
        const RandomCase c = RandomPattern(rng);
        const std::shared_ptr<const Pattern> pattern = Compile(c.pattern);
        for (int t = 0; t < 8; ++t) {
            const Text text = RandomText(rng, 24);
            Reference reference(text, c.fold, c.multiline);
            const bool expected = reference.Matches(c.root);
            const Outcome outcome = Run(pattern, text);
            BOOST_CHECK_MESSAGE((outcome.result == MatchResult::MATCH) == expected,
                                strprintf("%s on \"%s\": the reference says %s", Show(c.pattern), Show(std::string(text.begin(), text.end())), expected ? "match" : "no match"));
        }
    }
}

BOOST_AUTO_TEST_CASE(shared_budget_max_filters)
{
    // One message against 32 worst-case pattern filters (8 exclude, 12 include, 12 highlight), 168 plain filters and a
    // worst-case search: the message takes at most MESSAGE_STEP_BUDGET + CANCEL_CHECK_STEPS steps in all (in fact
    // exactly the budget, which is never overrun), the plain filters decide in the plain pass, the first exclude filter
    // spends the budget and every pattern entry after it is NOT_DECIDED, until the search has not matched: then the
    // message is hidden and the highlight filters do not run. The worst case has the largest program the limits allow
    // and no required literal, so that nothing spares it a run.
    const std::string worst = "(?:a|b|c|d){999}(?:x|y)";
    BOOST_REQUIRE_EQUAL(Compile(worst)->ProgramSize(), 9995U);
    BOOST_REQUIRE(Compile(worst)->RequiredLiteral().empty());
    std::vector<FilterEntry> entries;
    for (int i = 0; i < 12; ++i) entries.push_back(Entry(FilterRole::HIGHLIGHT, worst));
    for (int i = 0; i < 12; ++i) entries.push_back(Entry(FilterRole::INCLUDE, worst));
    for (int i = 0; i < 8; ++i) entries.push_back(Entry(FilterRole::EXCLUDE, worst));
    for (int i = 0; i < 168; ++i) entries.push_back(Entry(i % 2 ? FilterRole::HIGHLIGHT : FilterRole::INCLUDE, i % 3 ? strprintf("zz%d", i) : std::string(1 + i % 7, 'a'), true));
    entries.push_back(Entry(FilterRole::SEARCH, worst));
    const std::shared_ptr<const FilterSet> set = BuildSet(entries);
    FilterRunner runner(set);
    for (const size_t length : {size_t{65536}, size_t{4096}}) {
        const Text text(length, 'a');
        StepBudget budget;
        const MessageVerdict& verdict = runner.Run(Texts(text), budget);
        const uint64_t used = fext::MESSAGE_STEP_BUDGET - budget.left;
        BOOST_CHECK_LE(used, fext::MESSAGE_STEP_BUDGET + fext::CANCEL_CHECK_STEPS);
        BOOST_CHECK_EQUAL(used, fext::MESSAGE_STEP_BUDGET);
        for (size_t i = 0; i < entries.size(); ++i) {
            if (entries[i].pattern->IsPlain()) {
                const bool found = Occurs(text, entries[i].pattern->RequiredLiteral());
                BOOST_CHECK(verdict.results[i] == (found ? MatchResult::MATCH : MatchResult::NO_MATCH));
            } else if (entries[i].role == FilterRole::HIGHLIGHT) {
                BOOST_CHECK(verdict.results[i] == MatchResult::NOT_RUN);
            } else {
                BOOST_CHECK(verdict.results[i] == MatchResult::NOT_DECIDED);
            }
        }
        BOOST_CHECK_EQUAL(verdict.not_decided, 21U);
        BOOST_CHECK(!verdict.shown);
    }

    // The order of the exclude filters: first, each in ascending program size. Here each pattern decides in about a
    // million steps, so the budget decides the first few in that order and leaves the next NOT_DECIDED. The file lists
    // them in the opposite order. After them the include filter cannot decide either, so the message is hidden and the
    // search and the highlight filter do not run.
    const std::vector<std::pair<FilterRole, std::string>> filters{
        {FilterRole::HIGHLIGHT, "(a|aa)*(?:b|c)"},
        {FilterRole::SEARCH, "(a|aa)*(?:b|c)"},
        {FilterRole::INCLUDE, "(a|aa)*(?:b|c)"},
        {FilterRole::EXCLUDE, "(a|aa)*(?:b|c|d|e|f)"},
        {FilterRole::EXCLUDE, "(a|aa)*(?:b|c|d|e)"},
        {FilterRole::EXCLUDE, "(a|aa)*(?:b|c|d)"},
        {FilterRole::EXCLUDE, "(a|aa)*(?:b|c)"},
    };
    const Text text(65536, 'a');
    std::vector<FilterEntry> ordered;
    std::vector<uint64_t> cost;
    for (const auto& f : filters) {
        ordered.push_back(Entry(f.first, f.second));
        cost.push_back(Run(ordered.back().pattern, text).steps);
    }
    FilterRunner ordered_runner(BuildSet(ordered));
    StepBudget budget;
    const MessageVerdict& verdict = ordered_runner.Run(Texts(text), budget);
    uint64_t spent = 0;
    size_t decided = 0;
    for (const size_t entry : {6, 5, 4, 3, 2}) { // excludes, smallest first, then the include
        spent += cost[entry];
        const bool fits = spent <= fext::MESSAGE_STEP_BUDGET;
        BOOST_CHECK_MESSAGE(verdict.results[entry] == (fits ? MatchResult::NO_MATCH : MatchResult::NOT_DECIDED), strprintf("entry %u", entry));
        decided += fits;
        if (!fits) spent = fext::MESSAGE_STEP_BUDGET;
    }
    BOOST_CHECK(decided >= 1 && decided < 4); // the budget let some decide and not all: the test shows the order
    BOOST_CHECK(verdict.results[1] == MatchResult::NOT_RUN && verdict.results[0] == MatchResult::NOT_RUN);

    // The order after them: include, then the search, then highlight. A cheap exclude filter (its literal does not
    // occur) and three patterns that match the text, listed highlight first, each costing `each` steps; budgets that
    // let one, two and three of them decide.
    const Text matching = Ascii(std::string(65536, 'a') + "b");
    const std::string costly = "(a|aa)*(?:b|c)";
    FilterRunner order(BuildSet({Entry(FilterRole::HIGHLIGHT, costly), Entry(FilterRole::SEARCH, costly), Entry(FilterRole::INCLUDE, costly), Entry(FilterRole::EXCLUDE, "zz+y")}));
    const uint64_t scan = ScanSteps({Ascii("zz")}, false, matching);
    const uint64_t each = Run(Compile(costly), matching).steps;
    const MatchResult YES = MatchResult::MATCH, OPEN = MatchResult::NOT_DECIDED, SKIPPED = MatchResult::NOT_RUN;
    struct Expected {
        uint64_t budget;
        MatchResult highlight, search, include;
        bool shown;
    };
    for (const Expected& e : {Expected{scan + each + each / 2, SKIPPED, OPEN, YES, false},
                              Expected{scan + 2 * each + each / 2, OPEN, YES, YES, true},
                              Expected{scan + 3 * each, YES, YES, YES, true}}) {
        StepBudget b;
        b.left = e.budget;
        const MessageVerdict& v = order.Run(Texts(matching), b);
        BOOST_CHECK(v.results[3] == MatchResult::NO_MATCH);
        BOOST_CHECK_MESSAGE(v.results[2] == e.include && v.results[1] == e.search && v.results[0] == e.highlight, strprintf("budget %u", e.budget));
        BOOST_CHECK_EQUAL(v.shown, e.shown);
        BOOST_CHECK_EQUAL(v.highlight, e.highlight == YES ? 0U : MessageVerdict::NO_HIGHLIGHT);
    }
}

BOOST_AUTO_TEST_CASE(cancel_inside_message)
{
    // The cancel flag is read whenever the steps left in the budget become a multiple of CANCEL_CHECK_STEPS: a
    // search that would take a billion steps stops at the first read after the flag is set, so within that many
    // steps. With 10 steps to the next read, it stops after exactly 10.
    const auto worst = Compile("(?:a|b|c|d){999}(?:x|y)");
    const Text text(65536, 'a');
    Matcher matcher(worst);
    std::atomic<bool> set{true};
    StepBudget budget;
    budget.left = 3 * fext::CANCEL_CHECK_STEPS + 10;
    budget.cancel = &set;
    BOOST_CHECK(matcher.Search(text, budget) == MatchResult::CANCELLED);
    BOOST_CHECK_EQUAL(budget.left, 3 * fext::CANCEL_CHECK_STEPS);
    // A search that decides before the next read gives its answer (3 steps here).
    budget.left = 3 * fext::CANCEL_CHECK_STEPS + 10;
    BOOST_CHECK(Matcher(Compile("a")).Search(Ascii("a"), budget) == MatchResult::MATCH);
    BOOST_CHECK_EQUAL(budget.left, 3 * fext::CANCEL_CHECK_STEPS + 7);
    // The reads follow the budget, not the search: the next search of the same message reads the flag 7 steps on.
    BOOST_CHECK(matcher.Search(text, budget) == MatchResult::CANCELLED);
    BOOST_CHECK_EQUAL(budget.left, 3 * fext::CANCEL_CHECK_STEPS);
    // A scan reads it the same way.
    std::string error;
    const auto needles = PlainSet::Build({Ascii("zz")}, false, error);
    std::vector<bool> found;
    budget.left = 2 * fext::CANCEL_CHECK_STEPS + 5;
    BOOST_CHECK(needles->Scan(text, budget, found) == MatchResult::CANCELLED);
    BOOST_CHECK_EQUAL(budget.left, 2 * fext::CANCEL_CHECK_STEPS);
    // The flag is read when the last step is taken too (0 is a multiple): the answer is then CANCELLED, not
    // NOT_DECIDED.
    budget.left = 5;
    BOOST_CHECK(matcher.Search(text, budget) == MatchResult::CANCELLED);
    BOOST_CHECK_EQUAL(budget.left, 0U);

    // A flag set by another thread while a search runs stops it at a read. The other thread sets it as soon as the
    // search begins; a search lasts seconds without it, and is tried again in the unlikely case that the other thread
    // did not run before it ended.
    std::atomic<bool> flag{false};
    std::atomic<bool> begun{false};
    std::thread setter([&] {
        while (!begun.load()) {
        }
        flag = true;
    });
    StepBudget unlimited;
    unlimited.cancel = &flag;
    begun = true;
    MatchResult result = MatchResult::NO_MATCH;
    for (int attempt = 0; attempt < 10 && result != MatchResult::CANCELLED; ++attempt) {
        unlimited.left = NO_LIMIT;
        result = matcher.Search(text, unlimited);
    }
    setter.join();
    BOOST_CHECK(result == MatchResult::CANCELLED);
    BOOST_CHECK_EQUAL(unlimited.left % fext::CANCEL_CHECK_STEPS, 0U);

    // A filter runner stopped by the flag says so, shows nothing (here it would show the message otherwise: no include
    // filter, no search) and decides nothing more.
    FilterRunner runner(BuildSet({Entry(FilterRole::HIGHLIGHT, "(?:a|b|c|d){999}(?:x|y)"), Entry(FilterRole::HIGHLIGHT, "zz", true)}));
    StepBudget stopped;
    stopped.cancel = &set;
    const MessageVerdict& verdict = runner.Run(Texts(text), stopped);
    BOOST_CHECK(verdict.cancelled);
    BOOST_CHECK(!verdict.shown);
    BOOST_CHECK(verdict.results[0] == MatchResult::CANCELLED && verdict.results[1] == MatchResult::CANCELLED);
}

BOOST_AUTO_TEST_CASE(plainset_equivalent)
{
    // The automaton finds exactly the needles a plain search finds: overlapping needles, needles that are suffixes of
    // others, repeated and empty needles, case folding, and random needles over the corpus.
    const auto found = [](const std::vector<std::string>& needles, const std::string& text, bool case_insensitive) {
        std::vector<PlainNeedle> coded;
        for (const std::string& n : needles) coded.push_back(case_insensitive ? FoldEach(Decode(n)) : Decode(n));
        std::string error;
        const auto set = PlainSet::Build(coded, case_insensitive, error);
        BOOST_REQUIRE(set);
        std::vector<bool> out;
        StepBudget budget;
        const Text decoded = Decode(text);
        const MatchResult result = set->Scan(decoded, budget, out);
        BOOST_CHECK(result == (std::find(out.begin(), out.end(), true) != out.end() ? MatchResult::MATCH : MatchResult::NO_MATCH));
        // One step per code point and per failure transition (at most one per code point), and one per state that
        // reports needles.
        BOOST_CHECK_LE(fext::MESSAGE_STEP_BUDGET - budget.left, 2 * decoded.size() + needles.size() + 1);
        return out;
    };
    BOOST_CHECK(found({"he", "she", "his", "hers"}, "ushers", false) == std::vector<bool>({true, true, false, true}));
    BOOST_CHECK(found({"a", "aa", "aaa", "aaaa"}, "aaa", false) == std::vector<bool>({true, true, true, false}));
    BOOST_CHECK(found({"ab", "ab", "b"}, "xab", false) == std::vector<bool>({true, true, true}));
    BOOST_CHECK(found({"", "x"}, "", false) == std::vector<bool>({true, false}));
    BOOST_CHECK(found({"abcd", "bc", "c"}, "abc", false) == std::vector<bool>({false, true, true}));
    BOOST_CHECK(found({"stra\xc3\x9f" "e", "\xcf\x83\xce\xb1"}, "STRA\xc3\x9f" "E \xce\xa3\xce\x91", true) == std::vector<bool>({true, true}));
    BOOST_CHECK(found({"stra\xc3\x9f" "e"}, "STRA\xc3\x9f" "E", false) == std::vector<bool>({false}));
    BOOST_CHECK(found({}, "anything", false).empty());
    BOOST_CHECK(found({"\xe6\x97\xa5\xe6\x9c\xac", "a"}, "x\xe6\x97\xa5\xe6\x9c\xac", false) == std::vector<bool>({true, false}));
    // The same needles in any order give the same automaton.
    BOOST_CHECK(found({"hers", "his", "she", "he"}, "ushers", false) == std::vector<bool>({true, false, true, true}));
    // The start state reads ASCII from a table and the rest by a search: needles on both sides of the edge.
    BOOST_CHECK(found({"\x7f" "a", "\xc2\x80" "a", "\x7e" "a"}, "x\x7f" "a\xc2\x80" "a\x7e" "a", false) == std::vector<bool>({true, true, true}));

    // The exact steps of two scans. "ushers" with he, she, his, hers: 6 code points, one failure transition (from
    // "she" to "he" before the 'r'), and 3 states that report ("she", then "he" on its report chain, then "hers").
    // "aaaa" with a, aa: 4 code points, 2 failure transitions (from "aa" to "a"), and 2 states that report, once each.
    BOOST_CHECK_EQUAL(ScanSteps({Ascii("he"), Ascii("she"), Ascii("his"), Ascii("hers")}, false, Ascii("ushers")), 10U);
    BOOST_CHECK_EQUAL(ScanSteps({Ascii("a"), Ascii("aa")}, false, Ascii("aaaa")), 8U);

    // Random needles: pieces of the messages and random strings, over the corpus.
    FastRandomContext rng(true);
    const std::vector<std::string> corpus = fext::test::MakeMessageCorpus(3000, 5);
    std::vector<Text> texts;
    for (const std::string& m : corpus) texts.push_back(Decode(m));
    for (int round = 0; round < 20; ++round) {
        std::vector<PlainNeedle> needles;
        for (int k = 0; k < 40; ++k) {
            const Text& source = texts[rng.randrange(texts.size())];
            if (source.empty() || rng.randrange(4) == 0) {
                Text random(1 + rng.randrange(3));
                for (uint32_t& c : random) c = "ab #."[rng.randrange(5)];
                needles.push_back(random);
            } else {
                const size_t start = rng.randrange(source.size());
                needles.push_back(Text(source.begin() + start, source.begin() + std::min(source.size(), start + 1 + rng.randrange(6))));
            }
        }
        std::string error;
        const auto set = PlainSet::Build(needles, false, error);
        BOOST_REQUIRE(set);
        std::vector<bool> out;
        for (const Text& text : texts) {
            StepBudget budget;
            set->Scan(text, budget, out);
            for (size_t k = 0; k < needles.size(); ++k) BOOST_REQUIRE_EQUAL(out[k], Occurs(text, needles[k]));
        }
    }

    // The needles of one set have at most MAX_PLAIN_SET_CODE_POINTS code points in all.
    std::string error;
    std::vector<PlainNeedle> full(201, PlainNeedle(1024, 'a'));
    BOOST_CHECK(PlainSet::Build(full, false, error));
    full.back().push_back('a');
    BOOST_CHECK(!PlainSet::Build(full, false, error));
    BOOST_CHECK_EQUAL(error, "the needles have 205825 code points, more than 205824");
    // And there are at most that many needles, empty ones too.
    std::vector<PlainNeedle> empty(fext::MAX_PLAIN_SET_CODE_POINTS);
    BOOST_CHECK(PlainSet::Build(empty, false, error));
    empty.emplace_back();
    BOOST_CHECK(!PlainSet::Build(empty, false, error));
    BOOST_CHECK_EQUAL(error, "205825 needles, more than 205824");

    // A scan stops when the budget runs out, keeping the needles found so far, which do occur.
    const auto set = PlainSet::Build({Ascii("a"), Ascii("z")}, false, error);
    StepBudget small;
    small.left = 10;
    std::vector<bool> out;
    const Text text = Ascii("a" + std::string(100, 'b') + "z");
    BOOST_CHECK(set->Scan(text, small, out) == MatchResult::NOT_DECIDED);
    BOOST_CHECK(out == std::vector<bool>({true, false}));
    BOOST_CHECK_EQUAL(small.left, 0U);
}

BOOST_AUTO_TEST_CASE(max_pattern_filters)
{
    // At most 32 filters with a pattern of the language can be on at once (the search not counted); a 33rd is
    // refused. A set holds at most 200 filters and the search, one search at most, and plain filters of at most 1,024
    // code points; within these limits a set can always be built.
    std::vector<FilterEntry> entries;
    for (int i = 0; i < 32; ++i) entries.push_back(Entry(FilterRole::INCLUDE, strprintf("a%d+", i)));
    for (int i = 0; i < 168; ++i) entries.push_back(Entry(FilterRole::EXCLUDE, strprintf("plain %d", i), true));
    entries.push_back(Entry(FilterRole::SEARCH, "b+"));
    std::string error;
    BOOST_CHECK(FilterSet::Build(entries, error));
    BOOST_CHECK(error.empty());

    std::vector<FilterEntry> too_many = entries;
    too_many[32] = Entry(FilterRole::HIGHLIGHT, "c+");
    BOOST_CHECK(!FilterSet::Build(too_many, error));
    BOOST_CHECK_EQUAL(error, "at most 32 pattern filters can be on at the same time");

    std::vector<FilterEntry> two_searches = entries;
    two_searches[32] = Entry(FilterRole::SEARCH, "d", true);
    BOOST_CHECK(!FilterSet::Build(two_searches, error));
    BOOST_CHECK_EQUAL(error, "more than one search");

    std::vector<FilterEntry> over = entries;
    over.push_back(Entry(FilterRole::HIGHLIGHT, "e", true));
    BOOST_CHECK(!FilterSet::Build(over, error));
    BOOST_CHECK_EQUAL(error, "more than 201 entries: at most 200 filters and the search");

    std::vector<FilterEntry> plain_only;
    for (int i = 0; i < 201; ++i) plain_only.push_back(Entry(FilterRole::INCLUDE, strprintf("p%d", i), true));
    BOOST_CHECK(FilterSet::Build(plain_only, error));

    // 200 plain filters of 1,024 code points and a search with a required literal of 4,000: a pattern's literal is
    // looked for by its first 64 code points, so the needles stay within one automaton.
    std::vector<FilterEntry> largest;
    for (int i = 0; i < 200; ++i) largest.push_back(Entry(FilterRole::INCLUDE, strprintf("%04d", i) + std::string(1020, 'x'), true));
    largest.push_back(Entry(FilterRole::SEARCH, std::string(4000, 'y')));
    BOOST_CHECK(FilterSet::Build(largest, error));
    std::vector<FilterEntry> too_long{Entry(FilterRole::INCLUDE, std::string(1025, 'x'), true)};
    BOOST_CHECK(!FilterSet::Build(too_long, error));
    BOOST_CHECK_EQUAL(error, "a plain filter has more than 1024 characters");

    FilterEntry missing;
    BOOST_CHECK(!FilterSet::Build({missing}, error));
    BOOST_CHECK_EQUAL(error, "an entry has no pattern");
}

BOOST_AUTO_TEST_CASE(two_texts)
{
    // Entries read the text their number names: a plain and a pattern entry on each of two texts, each with what it
    // looks for in its own text only, and one PlainSet for each text.
    FilterRunner runner(BuildSet({Entry(FilterRole::HIGHLIGHT, "alpha", true, 0), Entry(FilterRole::HIGHLIGHT, "be+ta", false, 0),
                                  Entry(FilterRole::HIGHLIGHT, "gamma", true, 1), Entry(FilterRole::HIGHLIGHT, "de+lta", false, 1)}));
    const Text first = Ascii("alpha beeta"), second = Ascii("gamma deelta");
    StepBudget budget;
    const std::vector<Span<const uint32_t>> both{first, second};
    const MessageVerdict& verdict = runner.Run(both, budget);
    for (size_t i = 0; i < 4; ++i) BOOST_CHECK_MESSAGE(verdict.results[i] == MatchResult::MATCH, strprintf("entry %u", i));
    const std::vector<Span<const uint32_t>> swapped{second, first};
    budget = StepBudget{};
    const MessageVerdict& crossed = runner.Run(swapped, budget);
    for (size_t i = 0; i < 4; ++i) BOOST_CHECK_MESSAGE(crossed.results[i] == MatchResult::NO_MATCH, strprintf("entry %u", i));
    std::string error;
    BOOST_CHECK_EQUAL(FilterSet::Build({Entry(FilterRole::INCLUDE, "x", true, 4)}, error)->TextCount(), 5U);
    // The texts are numbered from 0, below MAX_MESSAGE_TEXTS.
    BOOST_CHECK_EQUAL(FilterSet::Build({Entry(FilterRole::INCLUDE, "x", true, 15)}, error)->TextCount(), 16U);
    BOOST_CHECK(!FilterSet::Build({Entry(FilterRole::INCLUDE, "x", true, 16)}, error));
    BOOST_CHECK_EQUAL(error, "an entry reads text 16; a message has at most 16 texts");
    BOOST_CHECK(!FilterSet::Build({Entry(FilterRole::INCLUDE, "x", true, std::numeric_limits<size_t>::max())}, error));
}

BOOST_AUTO_TEST_CASE(short_cut)
{
    // Once a message is known to be hidden, no further pattern entry runs, and each is NOT_RUN: after an exclude
    // filter matched (also a plain one), after every include filter decided without a match, after the search decided
    // without a match. Otherwise everything runs, and the first matching highlight filter gives the colour.
    const Text text = Ascii("one two three");
    const auto run = [&](std::vector<FilterEntry> entries) {
        FilterRunner runner(BuildSet(std::move(entries)));
        StepBudget budget;
        return runner.Run(Texts(text), budget);
    };
    const FilterEntry match_two = Entry(FilterRole::HIGHLIGHT, "t+wo"), match_three = Entry(FilterRole::HIGHLIGHT, "thre+");
    // An exclude filter matched: the include filter, the search and the highlight filters do not run.
    MessageVerdict v = run({match_two, Entry(FilterRole::INCLUDE, "on+e"), Entry(FilterRole::SEARCH, "o+ne"), Entry(FilterRole::EXCLUDE, "two")});
    BOOST_CHECK(v.results[3] == MatchResult::MATCH);
    BOOST_CHECK(v.results[0] == MatchResult::NOT_RUN && v.results[1] == MatchResult::NOT_RUN && v.results[2] == MatchResult::NOT_RUN);
    BOOST_CHECK(!v.shown && v.highlight == MessageVerdict::NO_HIGHLIGHT);
    v = run({match_two, Entry(FilterRole::EXCLUDE, "three", true), Entry(FilterRole::EXCLUDE, "o+ne")});
    BOOST_CHECK(v.results[1] == MatchResult::MATCH && v.results[2] == MatchResult::NOT_RUN && v.results[0] == MatchResult::NOT_RUN);
    // No include filter matched: the search and the highlight filters do not run.
    v = run({match_two, Entry(FilterRole::SEARCH, "o+ne"), Entry(FilterRole::INCLUDE, "fo+ur"), Entry(FilterRole::INCLUDE, "fi+ve")});
    BOOST_CHECK(v.results[2] == MatchResult::NO_MATCH && v.results[3] == MatchResult::NO_MATCH);
    BOOST_CHECK(v.results[1] == MatchResult::NOT_RUN && v.results[0] == MatchResult::NOT_RUN);
    BOOST_CHECK(!v.shown);
    // The search did not match: the highlight filters do not run.
    v = run({match_two, Entry(FilterRole::SEARCH, "si+x"), Entry(FilterRole::INCLUDE, "on+e")});
    BOOST_CHECK(v.results[2] == MatchResult::MATCH && v.results[1] == MatchResult::NO_MATCH && v.results[0] == MatchResult::NOT_RUN);
    BOOST_CHECK(!v.shown);
    // Shown: everything runs; of two matching highlight filters the first in the set's order gives the colour, the
    // larger program running first or not.
    v = run({Entry(FilterRole::HIGHLIGHT, "fo+ur"), match_three, match_two, Entry(FilterRole::SEARCH, "o+ne"), Entry(FilterRole::INCLUDE, "t+wo")});
    BOOST_CHECK(v.results[0] == MatchResult::NO_MATCH && v.results[1] == MatchResult::MATCH && v.results[2] == MatchResult::MATCH);
    BOOST_CHECK(v.shown);
    BOOST_CHECK_EQUAL(v.highlight, 1U);
    // Hidden by a plain include filter that did not match, or by a plain search that did not match: the pattern
    // entries do not run, and the message costs only the scan.
    for (const FilterRole role : {FilterRole::INCLUDE, FilterRole::SEARCH}) {
        FilterRunner plain(BuildSet({Entry(role, "four", true), Entry(FilterRole::HIGHLIGHT, "t+wo")}));
        StepBudget b;
        const MessageVerdict& p = plain.Run(Texts(text), b);
        BOOST_CHECK(p.results[0] == MatchResult::NO_MATCH && p.results[1] == MatchResult::NOT_RUN);
        BOOST_CHECK_EQUAL(fext::MESSAGE_STEP_BUDGET - b.left, ScanSteps({Ascii("four"), Ascii("two")}, false, text));
    }
    // After an exclude filter matched, a pattern whose literal is not in the text is NOT_RUN too, not NO_MATCH.
    v = run({Entry(FilterRole::EXCLUDE, "one", true), Entry(FilterRole::HIGHLIGHT, "si+x")});
    BOOST_CHECK(v.results[0] == MatchResult::MATCH && v.results[1] == MatchResult::NOT_RUN);
    // A message that is hidden in the plain pass runs no pattern at all.
    FilterRunner hidden(BuildSet({Entry(FilterRole::EXCLUDE, "one", true), Entry(FilterRole::HIGHLIGHT, "(?:a|b|c|d){999}(?:x|y)")}));
    StepBudget budget;
    BOOST_CHECK(hidden.Run(Texts(text), budget).results[1] == MatchResult::NOT_RUN);
    BOOST_CHECK_EQUAL(fext::MESSAGE_STEP_BUDGET - budget.left, ScanSteps({Ascii("one")}, false, text));
}

BOOST_AUTO_TEST_CASE(category_tables)
{
    // The tables behind \p{...}, \s and case-insensitive classes: the range and code point counts of Unicode 15.1.0,
    // ranges sorted and apart, the same code points as the property bits that the text rules read, and a case
    // folding in which a folded code point folds to itself.
    using fext::unicode::CategoryGroup;
    using fext::unicode::CodePointRange;
    struct Count {
        Span<const CodePointRange> ranges;
        size_t range_count, code_points;
    };
    const std::vector<Count> counts{
        {fext::unicode::CategoryRanges(CategoryGroup::LETTER), 660, 136726},
        {fext::unicode::CategoryRanges(CategoryGroup::MARK), 310, 2450},
        {fext::unicode::CategoryRanges(CategoryGroup::NUMBER), 137, 1831},
        {fext::unicode::CategoryRanges(CategoryGroup::PUNCTUATION), 191, 842},
        {fext::unicode::CategoryRanges(CategoryGroup::SYMBOL), 233, 7775},
        {fext::unicode::CategoryRanges(CategoryGroup::SEPARATOR), 8, 19},
        {fext::unicode::WhiteSpaceRanges(), 10, 25},
    };
    for (const Count& count : counts) {
        size_t code_points = 0;
        for (size_t i = 0; i < count.ranges.size(); ++i) {
            BOOST_CHECK(count.ranges[i].first <= count.ranges[i].last);
            if (i > 0) BOOST_CHECK(count.ranges[i].first > count.ranges[i - 1].last + 1);
            code_points += count.ranges[i].last - count.ranges[i].first + 1;
        }
        BOOST_CHECK_EQUAL(count.ranges.size(), count.range_count);
        BOOST_CHECK_EQUAL(code_points, count.code_points);
    }
    const auto in = [](Span<const CodePointRange> ranges, uint32_t c) {
        return std::any_of(ranges.begin(), ranges.end(), [c](const CodePointRange& r) { return c >= r.first && c <= r.last; });
    };
    for (uint32_t c = 0; c <= fext::unicode::MAX_CODE_POINT; c += (c < 0x30000 ? 1 : 97)) {
        const fext::unicode::Properties p = fext::unicode::GetProperties(c);
        BOOST_REQUIRE_EQUAL(in(fext::unicode::CategoryRanges(CategoryGroup::LETTER), c), p.Has(fext::unicode::LETTER));
        BOOST_REQUIRE_EQUAL(in(fext::unicode::CategoryRanges(CategoryGroup::MARK), c), p.Has(fext::unicode::MARK));
        BOOST_REQUIRE_EQUAL(in(fext::unicode::WhiteSpaceRanges(), c), p.Has(fext::unicode::WHITE_SPACE));
    }
    const Span<const fext::unicode::CaseFolding> foldings = fext::unicode::CaseFoldings();
    BOOST_CHECK_EQUAL(foldings.size(), 1457U);
    for (size_t i = 0; i < foldings.size(); ++i) {
        if (i > 0) BOOST_CHECK(foldings[i].code_point > foldings[i - 1].code_point);
        BOOST_CHECK_EQUAL(fext::unicode::SimpleCaseFold(foldings[i].code_point), foldings[i].folded);
        BOOST_CHECK_EQUAL(fext::unicode::SimpleCaseFold(foldings[i].folded), foldings[i].folded);
    }
}

BOOST_AUTO_TEST_SUITE_END()
