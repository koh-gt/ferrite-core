// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

// The pattern matcher of fext/matcher.h. Compiling runs in five stages, each a function below: the pattern text
// is decoded and checked (DecodePatternText), parsed into a tree with an explicit stack (PatternParser), the
// instructions of each node of the tree are counted against the program limit (CountInstructions), the program is
// written (EmitProgram), and the required literal is taken from the tree (FindRequiredLiteral). Then come the Pike VM
// (Matcher), the Aho-Corasick automaton (PlainSet) and the filter set (FilterSet, FilterRunner). Nothing here
// recurses, so no input can exhaust the stack.

#include <fext/matcher.h>

#include <fext/text.h>
#include <tinyformat.h>
#include <util/memory.h>

#include <algorithm>
#include <cassert>
#include <limits>
#include <map>
#include <numeric>
#include <utility>

namespace fext {
namespace {

using unicode::CodePointRange;
using Op = Pattern::Op;

constexpr uint32_t LF{0x0A};
constexpr uint32_t MAX_VALUE{std::numeric_limits<uint32_t>::max()};
//! Repeat counts and program sizes are 32-bit numbers: a limit above this counts as this.
constexpr uint64_t MAX_COUNT_LIMIT{MAX_VALUE - 1};

//! The simple case folding of a code point; ASCII, which most text is, needs no table search.
uint32_t FoldCase(uint32_t c)
{
    if (c < 0x80) return c >= 'A' && c <= 'Z' ? c + ('a' - 'A') : c;
    return unicode::SimpleCaseFold(c);
}

//! The word characters of `\w` and `\b`: ASCII letters, digits and '_'.
bool IsWordCharacter(uint32_t c)
{
    return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_';
}

bool IsHexDigit(uint32_t c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'); }
uint32_t HexValue(uint32_t c) { return c <= '9' ? c - '0' : (c | 0x20) - 'a' + 10; }

//! What went wrong in a compile stage, and at which code point of the pattern.
struct CompileError {
    std::string text;
    size_t position{0};

    bool Set(std::string error_text, size_t error_position)
    {
        text = std::move(error_text);
        position = error_position;
        return false;
    }
};

// ---------------------------------------------------------------------------------------------------------------
// Classes

//! Sorts ranges and merges those that overlap or touch, in place.
void Normalize(std::vector<CodePointRange>& ranges)
{
    std::sort(ranges.begin(), ranges.end(), [](const CodePointRange& a, const CodePointRange& b) { return a.first < b.first; });
    size_t kept = 0;
    for (size_t i = 0; i < ranges.size(); ++i) {
        const CodePointRange r = ranges[i];
        if (kept > 0 && (ranges[kept - 1].last == MAX_VALUE || r.first <= ranges[kept - 1].last + 1)) {
            ranges[kept - 1].last = std::max(ranges[kept - 1].last, r.last);
        } else {
            ranges[kept++] = r;
        }
    }
    ranges.resize(kept);
}

/**
 * Adds the simple case folding of every member of `ranges`. Since a folded code point folds to itself, a text code
 * point c then has its folding in the class exactly when some member folds as c does. The foldings are sorted by
 * code point, so each range takes one search for its first folding: the cost follows the size of the class.
 */
void AddCaseFoldings(std::vector<CodePointRange>& ranges)
{
    const Span<const unicode::CaseFolding> foldings = unicode::CaseFoldings();
    const size_t members = ranges.size();
    for (size_t i = 0; i < members; ++i) {
        const CodePointRange r = ranges[i];
        auto it = std::lower_bound(foldings.begin(), foldings.end(), r.first, [](const unicode::CaseFolding& f, uint32_t c) { return f.code_point < c; });
        for (; it != foldings.end() && it->code_point <= r.last; ++it) ranges.push_back({it->folded, it->folded});
    }
}

//! Replaces sorted, merged ranges by every 32-bit value not in them.
void Negate(std::vector<CodePointRange>& ranges)
{
    std::vector<CodePointRange> complement;
    complement.reserve(ranges.size() + 1);
    uint64_t next = 0; // the first value not yet covered
    for (const CodePointRange& r : ranges) {
        if (r.first > next) complement.push_back({static_cast<uint32_t>(next), r.first - 1});
        next = uint64_t{r.last} + 1;
    }
    if (next <= MAX_VALUE) complement.push_back({static_cast<uint32_t>(next), MAX_VALUE});
    ranges.swap(complement);
}

//! The sets of code points a class escape names: the general category groups (`\p{L}` ...) and White_Space (`\s`).
enum class NamedSet : uint8_t { LETTER, MARK, NUMBER, PUNCTUATION, SYMBOL, SEPARATOR, WHITE_SPACE };
constexpr int NAMED_SET_COUNT{7};

Span<const CodePointRange> NamedSetRanges(NamedSet set)
{
    switch (set) {
    case NamedSet::LETTER: return unicode::CategoryRanges(unicode::CategoryGroup::LETTER);
    case NamedSet::MARK: return unicode::CategoryRanges(unicode::CategoryGroup::MARK);
    case NamedSet::NUMBER: return unicode::CategoryRanges(unicode::CategoryGroup::NUMBER);
    case NamedSet::PUNCTUATION: return unicode::CategoryRanges(unicode::CategoryGroup::PUNCTUATION);
    case NamedSet::SYMBOL: return unicode::CategoryRanges(unicode::CategoryGroup::SYMBOL);
    case NamedSet::SEPARATOR: return unicode::CategoryRanges(unicode::CategoryGroup::SEPARATOR);
    case NamedSet::WHITE_SPACE: return unicode::WhiteSpaceRanges();
    } // no default case, so the compiler can warn about missing cases
    assert(false);
}

/**
 * A named set closed under case folding, for case-insensitive classes. Folding a union is the union of the
 * foldings, so the closure of a large set is computed once, on first use (a function-local static is initialised
 * once even when several threads compile at the same time), and not again for every class that names it.
 */
Span<const CodePointRange> FoldedNamedSetRanges(NamedSet set)
{
    static const std::vector<std::vector<CodePointRange>> folded = [] {
        std::vector<std::vector<CodePointRange>> sets;
        for (int i = 0; i < NAMED_SET_COUNT; ++i) {
            const Span<const CodePointRange> ranges = NamedSetRanges(static_cast<NamedSet>(i));
            std::vector<CodePointRange> closure(ranges.begin(), ranges.end());
            AddCaseFoldings(closure);
            Normalize(closure);
            sets.push_back(std::move(closure));
        }
        return sets;
    }();
    return folded[static_cast<size_t>(set)];
}

//! Collects the items of a class while it is parsed: ranges, and the named sets by name only, so that a class
//! written again the same way costs nothing more than reading it.
class ClassBuilder
{
public:
    void Add(uint32_t first, uint32_t last) { m_ranges.push_back({first, last}); }
    void AddNamedSet(NamedSet set) { m_named_sets |= 1u << static_cast<int>(set); }

    /**
     * The class: sorted ranges with a gap between any two, closed under case folding when `fold`, then negated when
     * `negate` (so that `(?i)[^a]` matches neither `a` nor `A`), in a vector of exactly its size.
     * @param[out] counted What the class counts against the class limits (see MAX_CLASS_RANGES): the ranges before
     *             the last merge, which is the work of the merge, or after negation if they are more.
     */
    std::vector<CodePointRange> Finish(bool fold, bool negate, size_t& counted)
    {
        std::vector<CodePointRange> ranges = std::move(m_ranges);
        // The written ranges apart first, so that a member written twice adds its folding once.
        Normalize(ranges);
        if (fold) AddCaseFoldings(ranges);
        for (int i = 0; i < NAMED_SET_COUNT; ++i) {
            if (!(m_named_sets >> i & 1)) continue;
            const Span<const CodePointRange> set = fold ? FoldedNamedSetRanges(static_cast<NamedSet>(i)) : NamedSetRanges(static_cast<NamedSet>(i));
            ranges.insert(ranges.end(), set.begin(), set.end());
        }
        counted = ranges.size();
        Normalize(ranges);
        if (negate) {
            Negate(ranges);
            counted = std::max(counted, ranges.size());
        }
        return std::vector<CodePointRange>(ranges.begin(), ranges.end());
    }

private:
    std::vector<CodePointRange> m_ranges;
    //! A bit for each NamedSet.
    uint32_t m_named_sets{0};
};

// ---------------------------------------------------------------------------------------------------------------
// Stage 1: the pattern text

//! The short escape of a character that must be written escaped, for the error text.
std::string EscapeFor(uint32_t c)
{
    if (c == '\n') return "\\n";
    if (c == '\t') return "\\t";
    if (c == '\r') return "\\r";
    return strprintf("\\x{%04X}", c);
}

//! Whether a code point is refused raw whatever stands around it: a line feed, a white space character other than
//! U+0020 (it looks like a space, and the folded text a filter reads has none), or a default-ignorable code point.
bool RefusedRaw(uint32_t c)
{
    const unicode::Properties p = unicode::GetProperties(c);
    return c == LF || (c != ' ' && p.Has(unicode::WHITE_SPACE)) || p.Has(unicode::DEFAULT_IGNORABLE);
}

/**
 * Stage 1: decodes the pattern text into code points. Refuses a text longer than max_pattern_bytes or not valid
 * UTF-8, and a raw character that must be written as an escape: RefusedRaw, or any character the display rules of
 * the FEXT text would change (fext/text.h, DisplayMap): controls, direction controls, private use characters, and
 * clusters past their caps. So the pattern a user sees is the pattern that runs: nothing in it is invisible, looks
 * like something else or moves the text around it. The error names the first such character.
 */
bool DecodePatternText(const std::string& utf8, const PatternLimits& limits, std::vector<uint32_t>& out, CompileError& error)
{
    if (utf8.size() > limits.max_pattern_bytes) return error.Set("pattern too long", 0);
    const Span<const unsigned char> bytes{reinterpret_cast<const unsigned char*>(utf8.data()), utf8.size()};
    std::vector<uint32_t> offsets;
    DecodeUtf8(bytes, out, &offsets);
    for (size_t i = 0; i < out.size(); ++i) {
        // DecodeUtf8 gives U+FFFD for an ill-formed sequence; a U+FFFD that was written is three bytes EF BF BD.
        const size_t at = offsets[i];
        const bool written_fffd = at + 3 <= bytes.size() && bytes[at] == 0xEF && bytes[at + 1] == 0xBF && bytes[at + 2] == 0xBD;
        if (out[i] == REPLACEMENT_CHARACTER && !written_fffd) return error.Set("not valid UTF-8", i);
    }
    // The first code point refused on its own, and the first the display changes (it maps one code point to one,
    // joins CR LF into one LF, and replaces the rest of an overlong cluster or run by one U+FFFD, each of which
    // differs from the text at its first code point): whichever comes first.
    const size_t refused = std::find_if(out.begin(), out.end(), RefusedRaw) - out.begin();
    const Mapped mapped = DisplayMap(out, DisplayMode::MULTI_LINE);
    const std::vector<uint32_t>& shown = mapped.Text();
    const size_t changed = std::mismatch(out.begin(), out.end(), shown.begin(), shown.end()).first - out.begin();
    const size_t first = std::min(refused, changed);
    if (first < out.size()) return error.Set("write it as " + EscapeFor(out[first]), first);
    return true;
}

// ---------------------------------------------------------------------------------------------------------------
// Stage 2: the parse tree

enum class NodeKind : uint8_t {
    CHAR,      //!< a literal code point
    ANY,       //!< `.`
    CLASS,     //!< a class
    ASSERT,    //!< an anchor or word boundary
    CONCAT,    //!< its children one after the other; without children it matches the empty text (`()`, `a|`)
    // Not ALTERNATE: the Windows headers define that name as a macro (wingdi.h).
    ALTERNATION, //!< one of its children
    REPEAT,    //!< its one child, from `min` to `max` times (or more when `unbounded`)
};

struct Node {
    NodeKind kind{NodeKind::CONCAT};
    //! The instruction of a CHAR, ANY, CLASS or ASSERT node.
    Op op{Op::MATCH};
    bool fold{false};
    //! CHAR: the code point (case-folded with `fold`); CLASS: the number of the class.
    uint32_t value{0};
    std::vector<size_t> children;
    uint32_t min{0};
    uint32_t max{0};
    bool unbounded{false};
};

/**
 * The parse tree of a pattern. Every node comes after its children in `nodes`, because a node is made only when its
 * children are complete; so the stages after parsing walk the tree in order instead of recursing.
 */
struct Tree {
    std::vector<Node> nodes;
    //! Each different class of the pattern once.
    std::vector<Pattern::CharClass> classes;
    size_t root{0};
};

//! The flags (?i), (?m) and (?s), in force from where they are set to the end of the enclosing group.
struct Flags {
    bool fold{false};      //!< (?i)
    bool multiline{false}; //!< (?m)
    bool dot_all{false};   //!< (?s)
};

/**
 * What "(?" followed by `c` and then `next` begins in other engines, or null when it can only be a flag setting.
 * Each is refused by its name, so that the user learns what is not supported.
 */
const char* RefusedGroupName(uint32_t c, uint32_t next)
{
    const bool digit = c >= '0' && c <= '9';
    const bool next_digit = next >= '0' && next <= '9';
    switch (c) {
    case '=': case '!': return "lookahead";                          // (?=a) (?!a)
    case '<': return next == '=' || next == '!' ? "lookbehind"       // (?<=a) (?<!a)
                                                : "named group";     // (?<name>a)
    case '\'': return "named group";                                 // (?'name'a)
    case 'P': return next == '<' ? "named group"                     // (?P<name>a)
                   : next == '>' ? "recursion"                       // (?P>name)
                   : next == '=' ? "backreference" : nullptr;        // (?P=name)
    case '>': return "atomic group";                                 // (?>a)
    case '(': return "conditional";                                  // (?(1)a|b)
    case '#': return "comment";                                      // (?#text)
    case 'R': case '&': case '+': return "recursion";                // (?R) (?&name) (?+1)
    case '-': return next_digit ? "recursion" : nullptr;             // (?-1); "(?-i)" sets a flag
    default: return digit ? "recursion" : nullptr;                   // (?1)
    }
}

/**
 * Stage 2: parses a pattern into a Tree. It reads the code points left to right once; groups are kept on an explicit
 * stack of frames, so nesting costs no recursion, and the depth is limited by max_nesting.
 */
class PatternParser
{
public:
    PatternParser(const std::vector<uint32_t>& pattern, const PatternLimits& limits, Tree& tree, CompileError& error)
        : m_pattern(pattern), m_limits(limits), m_max_repeat(std::min<uint64_t>(limits.max_repeat, MAX_COUNT_LIMIT)),
          m_tree(tree), m_error(error) {}

    bool Parse()
    {
        m_frames.emplace_back();
        while (m_pos < m_pattern.size()) {
            if (!ParseNext()) return false;
        }
        if (m_frames.size() > 1) return Fail("missing )", m_frames.back().open_position);
        m_tree.root = FinishGroup(m_frames.back());
        return true;
    }

private:
    enum class Last : uint8_t { NOTHING, ATOM, REPETITION };

    //! A group being parsed. The outermost frame is the whole pattern.
    struct Frame {
        size_t open_position{0};
        Flags flags;
        //! The finished alternatives (CONCAT nodes) and the items of the current one.
        std::vector<size_t> alternatives;
        std::vector<size_t> items;
        //! What was read last, for the repetition operators: they apply to an atom (a character, class, `.` or
        //! group) just read.
        Last last{Last::NOTHING};
    };

    const std::vector<uint32_t>& m_pattern;
    const PatternLimits& m_limits;
    //! max_repeat, at most MAX_COUNT_LIMIT.
    const uint64_t m_max_repeat;
    Tree& m_tree;
    CompileError& m_error;
    size_t m_pos{0};
    std::vector<Frame> m_frames;
    //! The number of each class already stored, by how it is written (its code points in the pattern) and whether it
    //! is case-insensitive: a class written twice the same way means the same, and is stored and folded once.
    std::map<std::pair<std::vector<uint32_t>, bool>, uint32_t> m_class_numbers;
    //! The ranges all the classes stored so far count (ClassBuilder::Finish).
    size_t m_class_ranges{0};

    bool Fail(const std::string& text, size_t position) { return m_error.Set(text, position); }
    Frame& Top() { return m_frames.back(); }
    bool At(size_t pos, uint32_t c) const { return pos < m_pattern.size() && m_pattern[pos] == c; }
    uint32_t CodePointAt(size_t pos) const { return pos < m_pattern.size() ? m_pattern[pos] : 0; }

    size_t AddNode(Node node)
    {
        m_tree.nodes.push_back(std::move(node));
        return m_tree.nodes.size() - 1;
    }

    //! Adds an item to the current alternative; an atom can take a repetition.
    void AddItem(Node node, bool atom)
    {
        Top().items.push_back(AddNode(std::move(node)));
        Top().last = atom ? Last::ATOM : Last::NOTHING;
    }

    void AddChar(uint32_t c)
    {
        Node node;
        node.kind = NodeKind::CHAR;
        node.op = Op::CHAR;
        node.fold = Top().flags.fold;
        node.value = node.fold ? FoldCase(c) : c;
        AddItem(std::move(node), true);
    }

    void AddAssert(Op op)
    {
        Node node;
        node.kind = NodeKind::ASSERT;
        node.op = op;
        AddItem(std::move(node), false);
    }

    /**
     * Adds a class item written at [start, m_pos): the class of an earlier item written the same way, or `builder`'s
     * ranges, folded and negated as asked. False when the class, or all the classes of the pattern, have too many
     * ranges.
     */
    bool AddClass(ClassBuilder& builder, bool negate, size_t start)
    {
        const bool fold = Top().flags.fold;
        std::pair<std::vector<uint32_t>, bool> key{std::vector<uint32_t>(m_pattern.begin() + start, m_pattern.begin() + m_pos), fold};
        const auto known = m_class_numbers.find(key);
        uint32_t number;
        if (known != m_class_numbers.end()) {
            number = known->second;
        } else {
            size_t counted = 0;
            std::vector<CodePointRange> ranges = builder.Finish(fold, negate, counted);
            if (counted > m_limits.max_class_ranges) return Fail("class too large", start);
            m_class_ranges += counted;
            if (m_class_ranges > m_limits.max_pattern_class_ranges) return Fail("classes too large", start);
            number = static_cast<uint32_t>(m_tree.classes.size());
            m_tree.classes.push_back(Pattern::CharClass{std::move(ranges)});
            m_class_numbers.emplace(std::move(key), number);
        }
        Node node;
        node.kind = NodeKind::CLASS;
        node.op = Op::CLASS;
        node.fold = fold;
        node.value = number;
        AddItem(std::move(node), true);
        return true;
    }

    //! The node of a finished group: its alternative, or an ALTERNATION of its alternatives.
    size_t FinishGroup(Frame& frame)
    {
        EndAlternative(frame);
        if (frame.alternatives.size() == 1) return frame.alternatives[0];
        Node node;
        node.kind = NodeKind::ALTERNATION;
        node.children = frame.alternatives;
        return AddNode(std::move(node));
    }

    void EndAlternative(Frame& frame)
    {
        Node node;
        node.kind = NodeKind::CONCAT;
        node.children.swap(frame.items);
        frame.alternatives.push_back(AddNode(std::move(node)));
        frame.last = Last::NOTHING;
    }

    bool ParseNext()
    {
        const size_t start = m_pos;
        const uint32_t c = m_pattern[m_pos];
        switch (c) {
        case '(':
            return ParseGroupStart();
        case ')': {
            if (m_frames.size() == 1) return Fail("unmatched )", start);
            ++m_pos;
            const size_t group = FinishGroup(Top());
            m_frames.pop_back();
            Top().items.push_back(group);
            Top().last = Last::ATOM;
            return true;
        }
        case '|':
            ++m_pos;
            EndAlternative(Top());
            return true;
        case '*':
        case '+':
        case '?':
        case '{':
            return ParseRepetition();
        case '[':
            return ParseBracket();
        case ']':
        case '}':
            return Fail(strprintf("unmatched %c; write it as \\%c", char(c), char(c)), start);
        case '.': {
            ++m_pos;
            Node node;
            node.kind = NodeKind::ANY;
            node.op = Top().flags.dot_all ? Op::ANYNL : Op::ANY;
            AddItem(std::move(node), true);
            return true;
        }
        case '^':
            ++m_pos;
            AddAssert(Top().flags.multiline ? Op::BOL : Op::BEGIN);
            return true;
        case '$':
            ++m_pos;
            AddAssert(Top().flags.multiline ? Op::EOL : Op::END);
            return true;
        case '\\':
            return ParseEscape();
        default:
            ++m_pos;
            AddChar(c);
            return true;
        }
    }

    //! After "(": a group, a flag setting, or one of the refused constructs that start with "(?".
    bool ParseGroupStart()
    {
        const size_t start = m_pos;
        ++m_pos;
        if (At(m_pos, '?')) {
            ++m_pos;
            if (At(m_pos, ':')) {
                ++m_pos;
            } else {
                return ParseFlagsOrRefuse(start);
            }
        }
        if (m_frames.size() > m_limits.max_nesting) return Fail("nesting too deep", start);
        Frame frame;
        frame.open_position = start;
        frame.flags = Top().flags;
        m_frames.push_back(std::move(frame));
        return true;
    }

    //! After "(?" that is not "(?:": flags such as "(?i)" or "(?m-s)", or an error naming the construct.
    bool ParseFlagsOrRefuse(size_t start)
    {
        const char* refused = RefusedGroupName(CodePointAt(m_pos), CodePointAt(m_pos + 1));
        if (refused) return Fail(refused, start);
        Flags flags = Top().flags;
        bool negative = false;
        bool any = false;
        for (; m_pos < m_pattern.size(); ++m_pos) {
            const uint32_t f = m_pattern[m_pos];
            if (f == ')') break;
            if (f == '-' && !negative) {
                negative = true;
                any = false; // "(?i-)" sets nothing after the '-'
                continue;
            }
            if (f == 'i') {
                flags.fold = !negative;
            } else if (f == 'm') {
                flags.multiline = !negative;
            } else if (f == 's') {
                flags.dot_all = !negative;
            } else if (f == ':') {
                return Fail("flags with a group; write (?i) inside the group", start);
            } else {
                return Fail("unsupported flag", m_pos);
            }
            any = true;
        }
        if (!any || !At(m_pos, ')')) return Fail("unsupported group", start);
        ++m_pos;
        Top().flags = flags;
        Top().last = Last::NOTHING;
        return true;
    }

    //! Reads a decimal count of a repetition into `value`, which stays at most max_repeat + 1 however many digits.
    bool ReadCount(uint64_t& value)
    {
        const size_t first = m_pos;
        value = 0;
        while (m_pos < m_pattern.size() && m_pattern[m_pos] >= '0' && m_pattern[m_pos] <= '9') {
            value = std::min<uint64_t>(value * 10 + (m_pattern[m_pos] - '0'), m_max_repeat + 1);
            ++m_pos;
        }
        return m_pos > first;
    }

    //! A repetition operator, applied to the last item: `*`, `+`, `?`, `{n}`, `{n,}` or `{n,m}`, then `?` (lazy).
    bool ParseRepetition()
    {
        const size_t start = m_pos;
        uint64_t min = 0, max = 0;
        bool unbounded = false;
        const uint32_t c = m_pattern[m_pos++];
        if (c == '*') {
            unbounded = true;
        } else if (c == '+') {
            min = 1;
            unbounded = true;
        } else if (c == '?') {
            max = 1;
        } else {
            // '{' opens a counted repetition; anything else after it is an error, so that a '{' meant literally is
            // written escaped and no pattern means one thing here and another elsewhere.
            if (!ReadCount(min)) return Fail("bad repetition; write a { as \\{", start);
            max = min;
            if (At(m_pos, ',')) {
                ++m_pos;
                if (At(m_pos, '}')) {
                    unbounded = true;
                } else if (!ReadCount(max)) {
                    return Fail("bad repetition; write a { as \\{", start);
                }
            }
            if (!At(m_pos, '}')) return Fail("bad repetition; write a { as \\{", start);
            ++m_pos;
            if (min > m_max_repeat || (!unbounded && max > m_max_repeat)) {
                return Fail(strprintf("repeat count above %u", m_max_repeat), start);
            }
            if (!unbounded && max < min) return Fail("repeat range out of order", start);
        }
        if (At(m_pos, '?')) {
            ++m_pos; // lazy: the same answer, since only whether the text matches is computed
        } else if (At(m_pos, '+')) {
            return Fail("possessive repetition", m_pos);
        }
        Frame& frame = Top();
        if (frame.last == Last::REPETITION) return Fail("repetition of a repetition; write a group", start);
        if (frame.last != Last::ATOM) return Fail("nothing to repeat", start);
        Node node;
        node.kind = NodeKind::REPEAT;
        node.children = {frame.items.back()};
        node.min = static_cast<uint32_t>(min);
        node.max = static_cast<uint32_t>(max);
        node.unbounded = unbounded;
        frame.items.back() = AddNode(std::move(node));
        frame.last = Last::REPETITION;
        return true;
    }

    //! After "\x": two hex digits, or one to six in braces, a Unicode scalar value.
    bool ParseHexEscape(uint32_t& value, size_t start)
    {
        value = 0;
        if (At(m_pos, '{')) {
            ++m_pos;
            size_t digits = 0;
            while (m_pos < m_pattern.size() && IsHexDigit(m_pattern[m_pos]) && digits < 7) {
                value = value * 16 + HexValue(m_pattern[m_pos++]);
                ++digits;
            }
            if (digits == 0 || digits > 6 || !At(m_pos, '}')) return Fail("bad \\x{...} escape", start);
            ++m_pos;
            if (value > unicode::MAX_CODE_POINT) return Fail("code point above U+10FFFF", start);
            // No decoded text holds a surrogate (DecodeUtf8 replaces one by U+FFFD), so it could never match.
            if (value >= 0xD800 && value <= 0xDFFF) return Fail("surrogate code point", start);
            return true;
        }
        for (int i = 0; i < 2; ++i) {
            if (m_pos >= m_pattern.size() || !IsHexDigit(m_pattern[m_pos])) return Fail("bad \\x escape", start);
            value = value * 16 + HexValue(m_pattern[m_pos++]);
        }
        return true;
    }

    //! After "\p" or "\P": "{", a property name and "}", added to `builder`.
    bool ParseProperty(ClassBuilder& builder, size_t start)
    {
        if (!At(m_pos, '{')) return Fail("bad property; write \\p{L}", start);
        const size_t name_start = ++m_pos;
        while (m_pos < m_pattern.size() && m_pattern[m_pos] != '}') ++m_pos;
        if (m_pos >= m_pattern.size()) return Fail("bad property; write \\p{L}", start);
        // The names are ASCII. A name is compared as code points, never cut to bytes, so that no other name can
        // read as one of them.
        const auto name_begin = m_pattern.begin() + name_start, name_end = m_pattern.begin() + m_pos;
        ++m_pos;
        if (std::any_of(name_begin, name_end, [](uint32_t c) { return c >= 0x80; })) return Fail("unsupported property", start);
        const std::string name(name_begin, name_end);
        static const std::map<std::string, NamedSet> GROUPS{
            {"L", NamedSet::LETTER},
            {"M", NamedSet::MARK},
            {"N", NamedSet::NUMBER},
            {"P", NamedSet::PUNCTUATION},
            {"S", NamedSet::SYMBOL},
            {"Z", NamedSet::SEPARATOR},
        };
        const auto group = GROUPS.find(name);
        if (group != GROUPS.end()) {
            builder.AddNamedSet(group->second);
        } else if (name == "ASCII") {
            builder.Add(0, 0x7F);
        } else {
            return Fail("unsupported property", start);
        }
        return true;
    }

    /**
     * Reads the escape at m_pos (the backslash) of a class or a code point. A class (`\d`, `\p{L}`, ...) goes into
     * `builder` with `negated` set for `\D` and the like; a code point into `code_point`. Anchors are not read here.
     * @return false with the error set; else `is_class` says which it was.
     */
    bool ParseClassOrCodePointEscape(ClassBuilder& builder, bool& is_class, bool& negated, uint32_t& code_point)
    {
        const size_t start = m_pos++;
        if (m_pos >= m_pattern.size()) return Fail("trailing backslash", start);
        const uint32_t e = m_pattern[m_pos++];
        is_class = true;
        negated = e == 'D' || e == 'W' || e == 'S' || e == 'P';
        switch (e) {
        case 'd':
        case 'D':
            builder.Add('0', '9');
            return true;
        case 'w':
        case 'W':
            builder.Add('0', '9');
            builder.Add('A', 'Z');
            builder.Add('_', '_');
            builder.Add('a', 'z');
            return true;
        case 's':
        case 'S':
            builder.AddNamedSet(NamedSet::WHITE_SPACE);
            return true;
        case 'p':
        case 'P':
            return ParseProperty(builder, start);
        }
        is_class = false;
        negated = false;
        static const std::string ESCAPED_METACHARACTERS{"\\.^$|?*+()[]{}-/"};
        if (e < 0x80 && ESCAPED_METACHARACTERS.find(char(e)) != std::string::npos) {
            code_point = e;
        } else if (e == 'n') {
            code_point = '\n';
        } else if (e == 't') {
            code_point = '\t';
        } else if (e == 'r') {
            code_point = '\r';
        } else if (e == 'x') {
            return ParseHexEscape(code_point, start);
        } else if ((e >= '1' && e <= '9') || e == 'k') {
            return Fail("backreference", start);
        } else {
            return Fail("unsupported escape", start);
        }
        return true;
    }

    //! An escape outside brackets: an anchor, a class or a code point.
    bool ParseEscape()
    {
        const size_t start = m_pos;
        switch (CodePointAt(m_pos + 1)) {
        case 'b': m_pos += 2; AddAssert(Op::WORDB); return true;
        case 'B': m_pos += 2; AddAssert(Op::NWORDB); return true;
        case 'A': m_pos += 2; AddAssert(Op::BEGIN); return true;
        case 'z': m_pos += 2; AddAssert(Op::END); return true;
        }
        ClassBuilder builder;
        bool is_class = false, negated = false;
        uint32_t code_point = 0;
        if (!ParseClassOrCodePointEscape(builder, is_class, negated, code_point)) return false;
        if (is_class) return AddClass(builder, negated, start);
        AddChar(code_point);
        return true;
    }

    //! One item of a bracket expression at m_pos: a class escape into `builder`, or a code point.
    bool ParseBracketItem(ClassBuilder& builder, bool& is_class, uint32_t& code_point)
    {
        const size_t start = m_pos;
        const uint32_t c = m_pattern[m_pos];
        is_class = false;
        if (c == '[') return Fail(At(m_pos + 1, ':') ? "POSIX class; write \\p{L} or a range" : "[ inside brackets; write it as \\[", start);
        if ((c == '&' && At(m_pos + 1, '&')) || (c == '-' && At(m_pos + 1, '-'))) {
            return Fail("class intersection or subtraction", start);
        }
        if (c != '\\') {
            code_point = c;
            ++m_pos;
            return true;
        }
        bool negated = false;
        if (!ParseClassOrCodePointEscape(builder, is_class, negated, code_point)) return false;
        if (negated) return Fail("negated class inside brackets", start);
        return true;
    }

    //! A bracket expression: "[", an optional "^", items and ranges, "]".
    bool ParseBracket()
    {
        const size_t start = m_pos++;
        const bool negate = At(m_pos, '^');
        if (negate) ++m_pos;
        if (At(m_pos, ']')) return Fail("empty class", start);
        ClassBuilder builder;
        while (m_pos < m_pattern.size() && m_pattern[m_pos] != ']') {
            const size_t item_start = m_pos;
            bool is_class = false;
            uint32_t first = 0;
            if (!ParseBracketItem(builder, is_class, first)) return false;
            // A '-' between two items makes a range; first or last in the brackets it is a literal '-'.
            if (At(m_pos, '-') && m_pos + 1 < m_pattern.size() && m_pattern[m_pos + 1] != ']') {
                ++m_pos;
                bool last_is_class = false;
                uint32_t last = 0;
                if (!ParseBracketItem(builder, last_is_class, last)) return false;
                if (is_class || last_is_class) return Fail("range with a class", item_start);
                if (last < first) return Fail("range out of order", item_start);
                builder.Add(first, last);
            } else if (!is_class) {
                builder.Add(first, first);
            }
        }
        if (m_pos >= m_pattern.size()) return Fail("missing ]", start);
        ++m_pos;
        return AddClass(builder, negate, start);
    }
};

// ---------------------------------------------------------------------------------------------------------------
// Stage 3: counting instructions

/**
 * Stage 3: the number of instructions each node emits, in `sizes` (children come before their parents in the tree,
 * so one pass in order suffices). Counted repetition is expanded into copies: x{n,m} is n copies of x and m - n
 * optional ones (a SPLIT and x each), x{n,} is n copies and x* (a SPLIT, x and a JMP back); an alternation of k
 * branches adds a SPLIT and a JMP for each branch but the last. Children that emit nothing are then left out of their
 * sequence, so that writing the program does no work for them. False when the program, with its final MATCH, would
 * have more than max_program instructions.
 */
bool CountInstructions(Tree& tree, size_t max_program, std::vector<uint64_t>& sizes)
{
    // The most instructions a program may have: the caller's limit, and never more than a 32-bit program counter can
    // number. A size is exact up to `limit`; every larger size is kept as `too_large`, so that no sum overflows.
    const uint64_t limit = std::min<uint64_t>(max_program, MAX_COUNT_LIMIT);
    const uint64_t too_large = limit + 1;
    sizes.assign(tree.nodes.size(), 0);
    for (size_t i = 0; i < tree.nodes.size(); ++i) {
        Node& node = tree.nodes[i];
        uint64_t size = 0;
        switch (node.kind) {
        case NodeKind::CHAR:
        case NodeKind::ANY:
        case NodeKind::CLASS:
        case NodeKind::ASSERT:
            size = 1;
            break;
        case NodeKind::CONCAT:
            node.children.erase(std::remove_if(node.children.begin(), node.children.end(), [&](size_t child) { return sizes[child] == 0; }), node.children.end());
            for (const size_t child : node.children) size = std::min(size + sizes[child], too_large);
            break;
        case NodeKind::ALTERNATION:
            for (const size_t child : node.children) size = std::min(size + sizes[child], too_large);
            size += 2 * (node.children.size() - 1);
            break;
        case NodeKind::REPEAT: {
            // x is at most 2^32, because every size is kept at most `too_large` below, and the counts are below
            // 2^32; so neither product overflows 64 bits. Without that saturation an alternation could reach
            // 2^32 + 3, and a count of 2^32 - 2 times it would wrap to a size under the limit.
            const uint64_t x = sizes[node.children[0]];
            const uint64_t copies = uint64_t{node.min} * x;
            const uint64_t optional = node.unbounded ? x + 2 : uint64_t{node.max - node.min} * (x + 1);
            size = std::min(copies, too_large) + std::min(optional, too_large);
            break;
        }
        }
        sizes[i] = std::min(size, too_large);
    }
    const uint64_t program_size = sizes[tree.root] + 1; // the tree's instructions and the final MATCH
    return program_size <= limit;
}

// ---------------------------------------------------------------------------------------------------------------
// Stage 4: writing the program

/**
 * Stage 4: writes the program of the tree, whose sizes stage 3 counted. Since every node's size is known, each node
 * can be written at its final place without patching jumps later, and in any order: a work list of (node, place)
 * pairs replaces recursion. A node of size 0 needs no work, so a repetition of an empty group costs nothing here; and
 * a node that only wraps one child (a group around one item, x{1}) writes what that child writes, so the child is
 * placed in its stead. Then every node placed writes an instruction of its own or places two children or copies, and
 * the work is at most about twice the instructions, however deep the groups.
 */
std::vector<Pattern::Instruction> EmitProgram(const Tree& tree, const std::vector<uint64_t>& sizes)
{
    const uint32_t total = static_cast<uint32_t>(sizes[tree.root] + 1);
    std::vector<Pattern::Instruction> program(total, Pattern::Instruction{Op::MATCH, false, 0, 0});
    // The node each node stands for when it is placed (children come before their parents in the tree).
    std::vector<size_t> inner(tree.nodes.size());
    for (size_t i = 0; i < tree.nodes.size(); ++i) {
        const Node& node = tree.nodes[i];
        const bool wraps = (node.kind == NodeKind::CONCAT && node.children.size() == 1) ||
                           (node.kind == NodeKind::REPEAT && !node.unbounded && node.min == 1 && node.max == 1);
        inner[i] = wraps ? inner[node.children[0]] : i;
    }
    std::vector<std::pair<size_t, uint32_t>> work;
    const auto place = [&](size_t node, uint32_t at) {
        if (sizes[node] > 0) work.emplace_back(inner[node], at);
    };
    place(tree.root, 0);
    while (!work.empty()) {
        const size_t index = work.back().first;
        const uint32_t at = work.back().second;
        work.pop_back();
        const Node& node = tree.nodes[index];
        const uint32_t end = at + static_cast<uint32_t>(sizes[index]);
        switch (node.kind) {
        case NodeKind::CHAR:
        case NodeKind::ANY:
        case NodeKind::CLASS:
        case NodeKind::ASSERT:
            program[at] = Pattern::Instruction{node.op, node.fold, node.value, 0};
            break;
        case NodeKind::CONCAT: {
            uint32_t next = at;
            for (const size_t child : node.children) {
                place(child, next);
                next += static_cast<uint32_t>(sizes[child]);
            }
            break;
        }
        case NodeKind::ALTERNATION: {
            // SPLIT to this branch or the next; the branch; JMP to the end. The last branch has neither.
            uint32_t next = at;
            for (size_t k = 0; k < node.children.size(); ++k) {
                const size_t child = node.children[k];
                if (k + 1 == node.children.size()) {
                    place(child, next);
                    break;
                }
                const uint32_t branch_end = next + 1 + static_cast<uint32_t>(sizes[child]);
                program[next] = Pattern::Instruction{Op::SPLIT, false, next + 1, branch_end + 1};
                place(child, next + 1);
                program[branch_end] = Pattern::Instruction{Op::JMP, false, end, 0};
                next = branch_end + 1;
            }
            break;
        }
        case NodeKind::REPEAT: {
            const size_t child = node.children[0];
            const uint32_t x = static_cast<uint32_t>(sizes[child]);
            uint32_t next = at;
            if (x > 0) {
                for (uint32_t k = 0; k < node.min; ++k, next += x) place(child, next);
            }
            if (node.unbounded) {
                // x*: SPLIT into x or past the loop; x; JMP back to the SPLIT.
                program[next] = Pattern::Instruction{Op::SPLIT, false, next + 1, next + x + 2};
                place(child, next + 1);
                program[next + 1 + x] = Pattern::Instruction{Op::JMP, false, next, 0};
            } else {
                // x? x? ...: each SPLIT goes into its copy or past all of them, as x (x (x)?)? does.
                for (uint32_t k = node.min; k < node.max; ++k, next += x + 1) {
                    program[next] = Pattern::Instruction{Op::SPLIT, false, next + 1, end};
                    place(child, next + 1);
                }
            }
            break;
        }
        }
    }
    return program;
}

// ---------------------------------------------------------------------------------------------------------------
// Stage 5: the required literal

/**
 * Stage 5: the longest run of literal code points in the top-level sequence of the pattern, which every text the
 * pattern matches contains. Only a pattern without top-level alternation has one. A character that may be absent, a
 * class, a group or an anchor ends a run. A character repeated at least once (x+, x{2,5}) ends a run and starts the
 * next, since its last copy stands next to what follows it: `ab+c` has the runs "ab" and "bc". When a
 * case-insensitive character is in the run, the whole run is case-folded, and is looked for in the folded text.
 */
void FindRequiredLiteral(const Tree& tree, std::vector<uint32_t>& literal, bool& folded)
{
    literal.clear();
    folded = false;
    const Node& root = tree.nodes[tree.root];
    if (root.kind != NodeKind::CONCAT) return;
    struct Run {
        std::vector<uint32_t> code_points;
        bool folded{false};
    };
    Run best, current;
    const auto end_run = [&]() {
        if (current.code_points.size() > best.code_points.size()) best = current;
        current = Run{};
    };
    for (const size_t index : root.children) {
        const Node& node = tree.nodes[index];
        if (node.kind == NodeKind::CHAR) {
            current.code_points.push_back(node.value);
            current.folded |= node.fold;
            continue;
        }
        const Node* repeated = node.kind == NodeKind::REPEAT ? &tree.nodes[node.children[0]] : nullptr;
        if (repeated && node.min >= 1 && repeated->kind == NodeKind::CHAR) {
            // The run so far ends with one copy, and the next run begins with one copy (with that copy's fold).
            current.code_points.push_back(repeated->value);
            current.folded |= repeated->fold;
            end_run();
            current.code_points.push_back(repeated->value);
            current.folded = repeated->fold;
            continue;
        }
        end_run();
    }
    end_run();
    literal = std::move(best.code_points);
    folded = best.folded;
    if (folded) {
        for (uint32_t& c : literal) c = FoldCase(c);
    }
}

} // namespace

// The definitions of the constant members that are used by reference (C++14 needs them).
constexpr uint32_t PlainSet::NONE;
constexpr uint32_t PlainSet::ASCII_CODE_POINTS;
constexpr size_t MessageVerdict::NO_HIGHLIGHT;

bool Pattern::CharClass::Contains(uint32_t c) const
{
    const auto it = std::upper_bound(ranges.begin(), ranges.end(), c, [](uint32_t value, const CodePointRange& r) { return value < r.first; });
    return it != ranges.begin() && c <= std::prev(it)->last;
}

//! Fills a Pattern from the compile stages; a friend of Pattern, so that Pattern's fields stay private.
class PatternBuilder
{
public:
    static std::shared_ptr<const Pattern> FromTree(Tree tree, const std::vector<uint64_t>& sizes, bool plain)
    {
        std::shared_ptr<Pattern> pattern(new Pattern());
        pattern->m_program = EmitProgram(tree, sizes);
        pattern->m_classes = std::move(tree.classes);
        pattern->m_plain = plain;
        for (const Pattern::Instruction& instruction : pattern->m_program) pattern->m_folds |= instruction.fold;
        FindRequiredLiteral(tree, pattern->m_literal, pattern->m_literal_folded);
        return pattern;
    }
};

namespace {

//! The tree of a plain text: one CHAR node for each code point, in one CONCAT.
Tree PlainTree(const std::vector<uint32_t>& code_points, bool case_sensitive)
{
    Tree tree;
    Node concat;
    concat.kind = NodeKind::CONCAT;
    for (const uint32_t c : code_points) {
        Node node;
        node.kind = NodeKind::CHAR;
        node.op = Op::CHAR;
        node.fold = !case_sensitive;
        node.value = case_sensitive ? c : FoldCase(c);
        concat.children.push_back(tree.nodes.size());
        tree.nodes.push_back(node);
    }
    tree.nodes.push_back(std::move(concat));
    tree.root = tree.nodes.size() - 1;
    return tree;
}

} // namespace

std::shared_ptr<const Pattern> Pattern::Compile(const std::string& utf8, bool plain, bool case_sensitive,
                                                const PatternLimits& limits, std::string& error, size_t& error_pos)
{
    CompileError failure;
    std::vector<uint32_t> code_points;
    Tree tree;
    std::vector<uint64_t> sizes;
    bool ok = DecodePatternText(utf8, limits, code_points, failure);
    if (ok && plain) {
        tree = PlainTree(code_points, case_sensitive);
    } else if (ok) {
        ok = PatternParser(code_points, limits, tree, failure).Parse();
    }
    if (ok && !CountInstructions(tree, limits.max_program, sizes)) ok = failure.Set("pattern too large", 0);
    if (!ok) {
        error = failure.text;
        error_pos = failure.position;
        return nullptr;
    }
    error.clear();
    error_pos = 0;
    return PatternBuilder::FromTree(std::move(tree), sizes, plain);
}

// ---------------------------------------------------------------------------------------------------------------
// The Pike VM

/**
 * The steps of one search or scan: a copy of the budget's `left`, written back when the search ends, so that the
 * loop works on a local value. Take() charges one step.
 */
class StepCounter
{
public:
    explicit StepCounter(StepBudget& budget) : m_budget(budget), m_left(budget.left) {}
    ~StepCounter() { m_budget.left = m_left; }
    StepCounter(const StepCounter&) = delete;
    StepCounter& operator=(const StepCounter&) = delete;

    //! Takes one step. False when none is left (Reason() is NOT_DECIDED) or when the cancel flag, read whenever the
    //! steps left become a multiple of CANCEL_CHECK_STEPS, is set (Reason() is CANCELLED). The reads follow the
    //! budget, not the search, so they stay CANCEL_CHECK_STEPS apart across the searches and scans of a message.
    bool Take()
    {
        if (m_left == 0) {
            m_reason = MatchResult::NOT_DECIDED;
            m_stopped = true;
            return false;
        }
        --m_left;
        if (m_left % CANCEL_CHECK_STEPS == 0 && m_budget.cancel && m_budget.cancel->load(std::memory_order_relaxed)) {
            m_reason = MatchResult::CANCELLED;
            m_stopped = true;
            return false;
        }
        return true;
    }
    //! Whether Take() has refused a step.
    bool Stopped() const { return m_stopped; }
    //! Why: NOT_DECIDED (no step left) or CANCELLED; only after Take() returned false.
    MatchResult Reason() const
    {
        assert(m_stopped);
        return m_reason;
    }

private:
    StepBudget& m_budget;
    uint64_t m_left;
    bool m_stopped{false};
    MatchResult m_reason{MatchResult::NOT_DECIDED};
};

//! What the instructions that only test the position look at: the code points before and at it, if any.
struct Matcher::Position {
    bool at_start;
    bool at_end;
    uint32_t before;
    uint32_t at;

    Position(Span<const uint32_t> text, size_t i)
        : at_start(i == 0), at_end(i == text.size()), before(i > 0 ? text[i - 1] : 0), at(i < text.size() ? text[i] : 0) {}

    bool Holds(Op op) const
    {
        const bool word_before = !at_start && IsWordCharacter(before);
        const bool word_at = !at_end && IsWordCharacter(at);
        switch (op) {
        case Op::BEGIN: return at_start;
        case Op::END: return at_end;
        case Op::BOL: return at_start || before == LF;
        case Op::EOL: return at_end || at == LF;
        case Op::WORDB: return word_before != word_at;
        case Op::NWORDB: return word_before == word_at;
        default: return false;
        }
    }
};

Matcher::Matcher(std::shared_ptr<const Pattern> pattern)
    : m_pattern(std::move(pattern)), m_current(m_pattern->ProgramSize()), m_next(m_pattern->ProgramSize()),
      m_stack(m_pattern->ProgramSize() + 1)
{
}

/**
 * Adds the thread for pc to `list`, following SPLIT, JMP and the tests that hold at `at`, one step for each
 * instruction added. Instructions already in the list are skipped: the thread that put them there goes the same way
 * from them.
 */
Matcher::Added Matcher::AddThread(ThreadList& list, uint32_t pc, const Position& at, StepCounter& steps)
{
    const std::vector<Pattern::Instruction>& program = m_pattern->m_program;
    size_t depth = 0;
    m_stack[depth++] = pc;
    while (depth > 0) {
        pc = m_stack[--depth];
        if (list.Contains(pc)) continue;
        if (!steps.Take()) return Added::STOPPED;
        list.Insert(pc);
        const Pattern::Instruction& instruction = program[pc];
        switch (instruction.op) {
        case Op::MATCH:
            return Added::MATCHED;
        case Op::JMP:
            m_stack[depth++] = instruction.x;
            break;
        case Op::SPLIT:
            // y below x, so that x is followed first.
            m_stack[depth++] = instruction.y;
            m_stack[depth++] = instruction.x;
            break;
        case Op::BEGIN:
        case Op::END:
        case Op::BOL:
        case Op::EOL:
        case Op::WORDB:
        case Op::NWORDB:
            if (at.Holds(instruction.op)) m_stack[depth++] = pc + 1;
            break;
        case Op::CHAR:
        case Op::ANY:
        case Op::ANYNL:
        case Op::CLASS:
            break; // waits in the list for the code point at this position
        }
    }
    return Added::WAITING;
}

MatchResult Matcher::Search(Span<const uint32_t> text, StepBudget& budget)
{
    const Pattern& pattern = *m_pattern;
    StepCounter steps(budget);
    ThreadList* current = &m_current;
    ThreadList* next = &m_next;
    current->Clear();
    next->Clear();
    for (size_t i = 0;; ++i) {
        // 1. A thread at the start of the program, for a match that starts here.
        switch (AddThread(*current, 0, Position(text, i), steps)) {
        case Added::MATCHED: return MatchResult::MATCH;
        case Added::STOPPED: return steps.Reason();
        case Added::WAITING: break;
        }
        if (i == text.size()) return MatchResult::NO_MATCH;

        // 2. Every thread that consumes text[i] goes on in the list of the next position.
        const uint32_t c = text[i];
        const uint32_t folded = pattern.m_folds ? FoldCase(c) : c;
        const Position after(text, i + 1);
        for (uint32_t t = 0; t < current->Size(); ++t) {
            if (!steps.Take()) return steps.Reason();
            const uint32_t pc = current->At(t);
            const Pattern::Instruction& instruction = pattern.m_program[pc];
            const uint32_t read = instruction.fold ? folded : c;
            bool consumed = false;
            switch (instruction.op) {
            case Op::CHAR: consumed = read == instruction.x; break;
            case Op::ANY: consumed = c != LF; break;
            case Op::ANYNL: consumed = true; break;
            case Op::CLASS: consumed = pattern.m_classes[instruction.x].Contains(read); break;
            default: break;
            }
            if (!consumed) continue;
            switch (AddThread(*next, pc + 1, after, steps)) {
            case Added::MATCHED: return MatchResult::MATCH;
            case Added::STOPPED: return steps.Reason();
            case Added::WAITING: break;
            }
        }
        // 3. The next position's list becomes the current one.
        std::swap(current, next);
        next->Clear();
    }
}

// ---------------------------------------------------------------------------------------------------------------
// PlainSet

std::shared_ptr<const PlainSet> PlainSet::Build(const std::vector<PlainNeedle>& needles, bool case_insensitive, std::string& error)
{
    if (needles.size() > MAX_PLAIN_SET_CODE_POINTS) {
        error = strprintf("%u needles, more than %u", needles.size(), MAX_PLAIN_SET_CODE_POINTS);
        return nullptr;
    }
    size_t total = 0;
    for (const PlainNeedle& needle : needles) total += needle.size();
    if (total > MAX_PLAIN_SET_CODE_POINTS) {
        error = strprintf("the needles have %u code points, more than %u", total, MAX_PLAIN_SET_CODE_POINTS);
        return nullptr;
    }
    error.clear();
    std::shared_ptr<PlainSet> set(new PlainSet());
    set->m_needle_count = needles.size();
    set->m_case_insensitive = case_insensitive;
    set->BuildTrie(needles);
    set->BuildLinks();
    return set;
}

/**
 * The trie of the needles, as flat arrays. The needles are added in lexicographic order, so every state's edges are
 * made in ascending order of code point, and the edge a needle follows, if it exists, is the last one made from its
 * state: no edge is ever searched for or moved while the trie is built.
 */
void PlainSet::BuildTrie(const std::vector<PlainNeedle>& needles)
{
    std::vector<uint32_t> order(needles.size());
    std::iota(order.begin(), order.end(), 0);
    std::sort(order.begin(), order.end(), [&](uint32_t a, uint32_t b) { return needles[a] < needles[b]; });

    struct Edge {
        uint32_t from, code, to;
    };
    std::vector<Edge> edges;
    std::vector<uint32_t> last_edge{NONE}; // for each state, its last edge made so far
    std::vector<uint32_t> end_state(needles.size());
    for (const uint32_t id : order) {
        uint32_t state = 0;
        for (const uint32_t c : needles[id]) {
            const uint32_t e = last_edge[state];
            if (e != NONE && edges[e].code == c) {
                state = edges[e].to;
                continue;
            }
            const uint32_t added = static_cast<uint32_t>(last_edge.size());
            edges.push_back({state, c, added});
            last_edge[state] = static_cast<uint32_t>(edges.size() - 1);
            last_edge.push_back(NONE);
            state = added;
        }
        end_state[id] = state;
    }

    // Edges and needles by state, in the order made (so each state's edges stay sorted).
    const size_t states = last_edge.size();
    m_first_edge.assign(states + 1, 0);
    for (const Edge& e : edges) ++m_first_edge[e.from + 1];
    std::partial_sum(m_first_edge.begin(), m_first_edge.end(), m_first_edge.begin());
    m_edge_code.resize(edges.size());
    m_edge_target.resize(edges.size());
    std::vector<uint32_t> cursor(m_first_edge.begin(), m_first_edge.end() - 1);
    for (const Edge& e : edges) {
        m_edge_code[cursor[e.from]] = e.code;
        m_edge_target[cursor[e.from]++] = e.to;
    }
    m_first_needle.assign(states + 1, 0);
    for (const uint32_t s : end_state) ++m_first_needle[s + 1];
    std::partial_sum(m_first_needle.begin(), m_first_needle.end(), m_first_needle.begin());
    m_needle_ids.resize(needles.size());
    cursor.assign(m_first_needle.begin(), m_first_needle.end() - 1);
    for (uint32_t id = 0; id < end_state.size(); ++id) m_needle_ids[cursor[end_state[id]]++] = id;

    m_start_ascii.fill(NONE);
    for (uint32_t e = m_first_edge[0]; e < m_first_edge[1] && m_edge_code[e] < ASCII_CODE_POINTS; ++e) m_start_ascii[m_edge_code[e]] = m_edge_target[e];
}

//! The failure and report links, breadth first, so that every state's failure state is done before the state.
void PlainSet::BuildLinks()
{
    const size_t states = m_first_edge.size() - 1;
    m_failure.assign(states, 0);
    m_report_link.assign(states, NONE);
    std::vector<uint32_t> queue{0};
    queue.reserve(states);
    for (size_t head = 0; head < queue.size(); ++head) {
        const uint32_t s = queue[head];
        for (uint32_t e = m_first_edge[s]; e < m_first_edge[s + 1]; ++e) {
            const uint32_t child = m_edge_target[e];
            uint32_t failure = 0;
            if (s != 0) {
                uint32_t f = m_failure[s];
                while (f != 0 && Next(f, m_edge_code[e]) == NONE) f = m_failure[f];
                const uint32_t next = Next(f, m_edge_code[e]);
                failure = next == NONE ? 0 : next;
            }
            m_failure[child] = failure;
            m_report_link[child] = HasNeedles(failure) ? failure : m_report_link[failure];
            queue.push_back(child);
        }
    }
}

uint32_t PlainSet::Next(uint32_t state, uint32_t c) const
{
    if (state == 0 && c < ASCII_CODE_POINTS) return m_start_ascii[c];
    const auto first = m_edge_code.begin() + m_first_edge[state];
    const auto last = m_edge_code.begin() + m_first_edge[state + 1];
    const auto it = std::lower_bound(first, last, c);
    return it != last && *it == c ? m_edge_target[it - m_edge_code.begin()] : NONE;
}

MatchResult PlainSet::Scan(Span<const uint32_t> text, StepBudget& budget, std::vector<bool>& found) const
{
    found.assign(m_needle_count, false);
    StepCounter steps(budget);
    bool any = false;
    // A state sets all its needles at once, so its first needle tells whether it has reported in this scan.
    const auto has_reported = [&](uint32_t s) { return found[m_needle_ids[m_first_needle[s]]]; };
    // Reports the needles that end with the text read so far: those of `state` and of the states on its report
    // chain. The walk ends at a state that has reported, since the rest of its chain reported with it then; so a
    // state costs one step in a scan, however often the text reaches it.
    const auto report = [&](uint32_t state) {
        uint32_t s = HasNeedles(state) ? state : m_report_link[state];
        for (; s != NONE && !has_reported(s); s = m_report_link[s]) {
            if (!steps.Take()) return false;
            for (uint32_t k = m_first_needle[s]; k < m_first_needle[s + 1]; ++k) found[m_needle_ids[k]] = true;
            any = true;
        }
        return true;
    };
    uint32_t state = 0;
    if (!report(state)) return steps.Reason();
    for (const uint32_t raw : text) {
        if (!steps.Take()) return steps.Reason();
        const uint32_t c = m_case_insensitive ? FoldCase(raw) : raw;
        // A code point takes the automaton at most one state deeper, and a failure transition at least one state less
        // deep, so a scan makes at most one failure transition for each code point it reads.
        uint32_t next = Next(state, c);
        while (next == NONE && state != 0) {
            if (!steps.Take()) return steps.Reason();
            state = m_failure[state];
            next = Next(state, c);
        }
        state = next == NONE ? 0 : next;
        if (!report(state)) return steps.Reason();
    }
    return any ? MatchResult::MATCH : MatchResult::NO_MATCH;
}

// ---------------------------------------------------------------------------------------------------------------
// FilterSet

std::shared_ptr<const FilterSet> FilterSet::Build(std::vector<FilterEntry> entries, std::string& error)
{
    if (!CheckLimits(entries, error)) return nullptr;
    std::shared_ptr<FilterSet> set(new FilterSet());
    set->m_entries = std::move(entries);
    set->BuildNeedleGroups();
    set->BuildRunOrder();
    error.clear();
    return set;
}

//! Whether the entries keep to the limits of a set; if not, `error` says which they pass.
bool FilterSet::CheckLimits(const std::vector<FilterEntry>& entries, std::string& error)
{
    if (entries.size() > MAX_FILTER_SET_ENTRIES) {
        error = strprintf("more than %u entries: at most %u filters and the search", MAX_FILTER_SET_ENTRIES, MAX_FILTER_SET_ENTRIES - 1);
        return false;
    }
    size_t pattern_filters = 0, searches = 0;
    for (const FilterEntry& entry : entries) {
        if (!entry.pattern) {
            error = "an entry has no pattern";
            return false;
        }
        if (entry.text >= MAX_MESSAGE_TEXTS) {
            error = strprintf("an entry reads text %u; a message has at most %u texts", entry.text, MAX_MESSAGE_TEXTS);
            return false;
        }
        if (entry.role == FilterRole::SEARCH) {
            ++searches;
        } else if (!entry.pattern->IsPlain()) {
            ++pattern_filters;
        }
        if (entry.pattern->IsPlain() && entry.pattern->RequiredLiteral().size() > MAX_PLAIN_FILTER_CODE_POINTS) {
            error = strprintf("a plain filter has more than %u characters", MAX_PLAIN_FILTER_CODE_POINTS);
            return false;
        }
    }
    if (pattern_filters > MAX_ENABLED_PATTERN_FILTERS) {
        error = strprintf("at most %u pattern filters can be on at the same time", MAX_ENABLED_PATTERN_FILTERS);
        return false;
    }
    if (searches > 1) {
        error = "more than one search";
        return false;
    }
    return true;
}

//! One group of needles, and one PlainSet, for each text and folding that plain entries and literals read. A plain
//! entry's needle is its text; a pattern's, the start of its required literal.
void FilterSet::BuildNeedleGroups()
{
    std::map<std::pair<size_t, bool>, std::vector<PlainNeedle>> needles;
    std::map<std::pair<size_t, bool>, std::vector<size_t>> owners;
    for (size_t i = 0; i < m_entries.size(); ++i) {
        const Pattern& pattern = *m_entries[i].pattern;
        m_text_count = std::max(m_text_count, m_entries[i].text + 1);
        const std::vector<uint32_t>& literal = pattern.RequiredLiteral();
        if (!pattern.IsPlain() && literal.empty()) continue;
        const size_t length = pattern.IsPlain() ? literal.size() : std::min(literal.size(), MAX_LITERAL_NEEDLE_CODE_POINTS);
        const std::pair<size_t, bool> key{m_entries[i].text, pattern.RequiredLiteralFolded()};
        needles[key].emplace_back(literal.begin(), literal.begin() + length);
        owners[key].push_back(i);
    }
    for (const auto& group : needles) {
        NeedleGroup g;
        g.text = group.first.first;
        std::string error;
        g.set = PlainSet::Build(group.second, group.first.second, error);
        assert(g.set); // CheckLimits keeps the needles within MAX_PLAIN_SET_CODE_POINTS
        g.entry_of_needle = owners[group.first];
        m_groups.push_back(std::move(g));
    }
}

//! The pattern entries run excluding filters first, then including ones, the search and highlighting ones; each group
//! in ascending program size, so that cheap filters decide before costly ones spend the budget.
void FilterSet::BuildRunOrder()
{
    const auto rank = [](FilterRole role) {
        switch (role) {
        case FilterRole::EXCLUDE: return 0;
        case FilterRole::INCLUDE: return 1;
        case FilterRole::SEARCH: return 2;
        case FilterRole::HIGHLIGHT: return 3;
        } // no default case, so the compiler can warn about missing cases
        assert(false);
    };
    for (size_t i = 0; i < m_entries.size(); ++i) {
        if (m_entries[i].pattern->IsPlain()) continue;
        m_run_order.push_back(i);
        m_pattern_includes += m_entries[i].role == FilterRole::INCLUDE;
    }
    m_has_include = std::any_of(m_entries.begin(), m_entries.end(), [](const FilterEntry& e) { return e.role == FilterRole::INCLUDE; });
    std::stable_sort(m_run_order.begin(), m_run_order.end(), [&](size_t a, size_t b) {
        const int rank_a = rank(m_entries[a].role), rank_b = rank(m_entries[b].role);
        if (rank_a != rank_b) return rank_a < rank_b;
        return m_entries[a].pattern->ProgramSize() < m_entries[b].pattern->ProgramSize();
    });
}

FilterRunner::FilterRunner(std::shared_ptr<const FilterSet> set) : m_set(std::move(set))
{
    for (const FilterEntry& entry : m_set->m_entries) {
        m_matchers.push_back(entry.pattern->IsPlain() ? nullptr : MakeUnique<Matcher>(entry.pattern));
    }
    for (const FilterSet::NeedleGroup& group : m_set->m_groups) m_found.emplace_back(group.set->NeedleCount(), false);
    m_literal.resize(m_set->m_entries.size());
    m_verdict.results.resize(m_set->m_entries.size());
}

const MessageVerdict& FilterRunner::Run(Span<const Span<const uint32_t>> texts, StepBudget& budget)
{
    assert(texts.size() >= m_set->m_text_count);
    std::fill(m_verdict.results.begin(), m_verdict.results.end(), MatchResult::NOT_RUN);
    m_verdict.cancelled = false;
    m_excluded = m_included = m_search_failed = false;
    RunPlainPass(texts, budget);
    RunPatterns(texts, budget);
    Combine();
    return m_verdict;
}

//! The plain pass: one scan per needle group decides the plain entries and learns which literals occur.
void FilterRunner::RunPlainPass(Span<const Span<const uint32_t>> texts, StepBudget& budget)
{
    const std::vector<FilterEntry>& entries = m_set->m_entries;
    std::fill(m_literal.begin(), m_literal.end(), LiteralState::PRESENT); // an entry without a literal must run
    for (size_t g = 0; g < m_set->m_groups.size(); ++g) {
        const FilterSet::NeedleGroup& group = m_set->m_groups[g];
        MatchResult scan = MatchResult::CANCELLED;
        if (m_verdict.cancelled) {
            std::fill(m_found[g].begin(), m_found[g].end(), false);
        } else {
            scan = group.set->Scan(texts[group.text], budget, m_found[g]);
        }
        m_verdict.cancelled |= scan == MatchResult::CANCELLED;
        // A scan that ran to the end knows every needle; a stopped one knows only those it found.
        const bool complete = scan == MatchResult::MATCH || scan == MatchResult::NO_MATCH;
        for (size_t k = 0; k < group.entry_of_needle.size(); ++k) {
            const size_t entry = group.entry_of_needle[k];
            if (m_found[g][k]) {
                m_literal[entry] = LiteralState::PRESENT;
            } else if (complete) {
                m_literal[entry] = LiteralState::ABSENT;
            } else {
                m_literal[entry] = LiteralState::UNKNOWN;
            }
            if (!entries[entry].pattern->IsPlain()) continue;
            if (m_found[g][k]) {
                m_verdict.results[entry] = MatchResult::MATCH;
            } else {
                m_verdict.results[entry] = complete ? MatchResult::NO_MATCH : scan;
            }
            Note(entry);
        }
    }
}

//! Takes the result of a decided entry into what the message's results show so far.
void FilterRunner::Note(size_t entry)
{
    const MatchResult result = m_verdict.results[entry];
    switch (m_set->m_entries[entry].role) {
    case FilterRole::EXCLUDE:
        m_excluded |= result == MatchResult::MATCH;
        break;
    case FilterRole::INCLUDE:
        m_included |= result == MatchResult::MATCH;
        break;
    case FilterRole::SEARCH:
        m_search_failed = result != MatchResult::MATCH;
        break;
    case FilterRole::HIGHLIGHT:
        break;
    }
}

/**
 * Whether the message is already known to be hidden, so that no further entry need run: an EXCLUDE entry matched;
 * or the SEARCH entry has decided without a match; or there are INCLUDE entries, none is still to run, and none
 * matched. A NOT_DECIDED result has decided "no match" here, as in Combine().
 */
bool FilterRunner::KnownHidden(size_t pending_includes) const
{
    return m_excluded || m_search_failed || (m_set->m_has_include && !m_included && pending_includes == 0);
}

//! The pattern entries, in the set's order, until the message is known to be hidden.
void FilterRunner::RunPatterns(Span<const Span<const uint32_t>> texts, StepBudget& budget)
{
    const std::vector<FilterEntry>& entries = m_set->m_entries;
    size_t pending_includes = m_set->m_pattern_includes;
    for (const size_t entry : m_set->m_run_order) {
        MatchResult& result = m_verdict.results[entry];
        if (m_verdict.cancelled) {
            result = MatchResult::CANCELLED;
            continue;
        }
        if (KnownHidden(pending_includes)) break; // the rest stay NOT_RUN
        // An absent literal decides without a run, even when the budget is spent.
        switch (m_literal[entry]) {
        case LiteralState::ABSENT:
            result = MatchResult::NO_MATCH;
            break;
        case LiteralState::UNKNOWN:
            result = MatchResult::NOT_DECIDED;
            break;
        case LiteralState::PRESENT:
            result = m_matchers[entry]->Search(texts[entries[entry].text], budget);
            m_verdict.cancelled = result == MatchResult::CANCELLED;
            break;
        }
        Note(entry);
        if (entries[entry].role == FilterRole::INCLUDE) --pending_includes;
    }
}

//! How the results combine (FilterSet): a result other than MATCH counts as no match.
void FilterRunner::Combine()
{
    const std::vector<FilterEntry>& entries = m_set->m_entries;
    const std::vector<MatchResult>& results = m_verdict.results;
    bool excluded = false, has_include = false, included = false, searched = true;
    size_t highlight = MessageVerdict::NO_HIGHLIGHT;
    m_verdict.not_decided = 0;
    for (size_t i = 0; i < entries.size(); ++i) {
        const bool match = results[i] == MatchResult::MATCH;
        m_verdict.not_decided += results[i] == MatchResult::NOT_DECIDED;
        switch (entries[i].role) {
        case FilterRole::EXCLUDE:
            excluded |= match;
            break;
        case FilterRole::INCLUDE:
            has_include = true;
            included |= match;
            break;
        case FilterRole::SEARCH:
            searched &= match;
            break;
        case FilterRole::HIGHLIGHT:
            if (match && highlight == MessageVerdict::NO_HIGHLIGHT) highlight = i;
            break;
        }
    }
    m_verdict.shown = !m_verdict.cancelled && !excluded && (!has_include || included) && searched;
    m_verdict.highlight = m_verdict.shown ? highlight : MessageVerdict::NO_HIGHLIGHT;
}

} // namespace fext
