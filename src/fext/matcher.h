// Copyright (c) 2026 The Ferrite Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_FEXT_MATCHER_H
#define BITCOIN_FEXT_MATCHER_H

#include <fext/unicode_data.h>
#include <span.h>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

/**
 * The pattern matcher of the FEXT tab: the search box in its "Regular expression" mode and the saved filters. A user
 * writes a filter, or imports one from a file someone shared, and runs it over messages that anyone can write, so
 * both the pattern and the text are hostile input. The matcher is built so that neither can make it slow, deep or
 * large:
 *
 *  - Its time is linear in the length of the text, whatever the pattern: it runs a pattern as a Pike VM (below),
 *    which never backtracks. Nothing in it recurses; its one stack has a fixed size.
 *  - Every unit of its work is a step taken from a StepBudget, one budget per message for every filter and the search
 *    together. When the budget runs out the answer is NOT_DECIDED, never a guess.
 *  - It reads a cancel flag at least every CANCEL_CHECK_STEPS steps, so that another thread can stop it inside a
 *    message.
 *  - It allocates only when a pattern is compiled and when a Matcher, PlainSet, FilterSet or FilterRunner is made,
 *    each bounded by the limits below. Searching allocates nothing.
 *  - Its character tests are its own: ASCII ranges and FEXT's Unicode tables (fext/unicode_data.h), never a function
 *    of the locale and never Qt's tables. It uses no Qt and no lock.
 *
 * The pattern language is a safe subset of RE2's syntax: literals, `.`, bracket expressions, `\d \w \s`, the general
 * categories `\p{L} \p{N} \p{P} \p{S} \p{Z} \p{M}` and `\p{ASCII}`, groups (which only group), alternation,
 * repetition with counts up to 1,000, the anchors `^ $ \A \z \b \B`, and the flags (?i), (?m) and (?s). There are no
 * backreferences and no lookaround: the constructs that force an engine to backtrack. Everything else is a compile
 * error that names the position. Pattern::Compile documents each construct.
 *
 * Changing the language
 * ---------------------
 * Patterns are stored in users' filter files, which people also share. So a pattern that compiles today must compile
 * and mean the same in every later version: a change to what a construct matches (making `\w` or `\b` cover Unicode
 * letters, letting `$` hold before a final line feed, folding more under (?i)) changes the result of every saved
 * filter that uses it, silently. What is refused today may be accepted in a later version; that is why everything
 * that another engine reads differently, or that could be read two ways, is refused rather than guessed (`\#`,
 * `a**`, `(?i:...)`, a `{` that starts no count, a raw `}`). A change of meaning needs a new version of the filter
 * file.
 *
 * A new version of Unicode in the tables (fext/unicode_data.h) is such a change: the named sets, the case foldings and
 * the characters refused raw follow it. The class limits count the ranges of the named sets and the foldings
 * (MAX_CLASS_RANGES), so the version that brings new tables must raise MAX_CLASS_RANGES and
 * MAX_PATTERN_CLASS_RANGES by as much as the counts of the named sets and of the foldings grew, so that a pattern
 * that compiles today compiles in every later version.
 *
 * Which text to give the matcher
 * ------------------------------
 * The text a filter reads, as code points: the decoded text of a message (DecodeUtf8 in fext/text.h), or its folded
 * text without case folding (FoldForSearch(text, false)). Never the case-folded text: the pattern's own (?i)
 * decides, and parts of a pattern may be case-sensitive. The folded text has no invisible or format characters, and
 * every white space character in it, line breaks and tabs included, is U+0020. So on the folded text `\n`, `\t`,
 * (?m) anchors at line breaks and escapes of invisible characters (`\x{200B}`) never match, and `.` and `\p{Z}`
 * match what was a line break; on the decoded text they all work as written.
 *
 * How a pattern runs: the Pike VM
 * -------------------------------
 * Compile turns the pattern into a program, a list of instructions (Pattern::Op): some consume one code point of the
 * text (CHAR, ANY, ANYNL, CLASS), some only test the position (BEGIN, END, BOL, EOL, WORDB, NWORDB), and SPLIT and JMP
 * say where to go on. For `a+b` the program is
 *
 *     0 CHAR 'a'     1 SPLIT 2, 4     2 CHAR 'a'     3 JMP 1     4 CHAR 'b'     5 MATCH
 *
 * (x+ is compiled as x x*, and x* as SPLIT, x, JMP back to the SPLIT). A backtracking engine follows one way through
 * the program at a time and goes back to try the next when it fails, which can take exponential time. The Pike VM
 * follows every way at once instead: it keeps a list of threads, each just an instruction number (a program counter),
 * and walks the text once. At each position it
 *
 *  1. adds a thread at instruction 0, for a match that starts here (so the search is unanchored);
 *  2. runs every thread of the current list: a thread whose instruction consumes the code point at this position
 *     moves on to the next instruction, in the list of the next position; any other thread dies;
 *  3. swaps the lists.
 *
 * Adding a thread follows SPLIT and JMP and the tests that hold at that position, until it reaches instructions that
 * consume (those wait in the list for the code point) or MATCH (then the search is over). For `a+b` and the text
 * "aab" the lists are {0}, then {1, 2, 4, 0}, then {3, 1, 2, 4, 0}: at the third position the thread at 4 consumes
 * 'b' and its next instruction is MATCH. The search takes 20 steps (below), within its bound (2 x 3 + 1) x 6 = 42.
 *
 * The lists are sets: an instruction already in a list is not added again, because what can follow it is the same
 * for both threads. So a list never holds more than the m instructions of the program, and there is no backtracking
 * to do. Each list is a sparse set (Briggs and Torczon) of program counters, which tests membership, adds and empties
 * in constant time. Adding follows the instructions with a stack of program counters, which never holds more than
 * m + 1 of them, since each instruction added pushes at most two and takes one.
 *
 * Steps, and why they are bounded
 * -------------------------------
 * A step is charged each time an instruction is added to a list, and each time a thread of a list is run. A text of
 * n code points has n + 1 positions (the end included, where only tests can hold), and each position's list holds at
 * most m threads, each added once and run once (none runs at the end). So a search takes at most (2n + 1) x m steps:
 * linear in the text, whatever the pattern. An instruction found already in the list costs a look-up but no step;
 * there are at most two such look-ups per step (each instruction added pushes at most two others), so the time is
 * proportional to the steps. A step that runs a class costs a binary search of the class's ranges, so one budget of
 * MESSAGE_STEP_BUDGET steps of the VM costs 9 to 14 ms for patterns of characters, and 20 to 23 ms for patterns
 * made of large classes such as `\p{L}` under (?i). A step of the plain pass (PlainSet::Scan) costs more on text
 * that is not ASCII: 17 ns a step on letters of all scripts, 31 ns when case-insensitive, which first searches the
 * case foldings. So a budget spent wholly in case-insensitive scans of such text takes about 125 ms, and a whole
 * message of two texts of 2^19 letters, with 200 plain filters with and without case folding and a search of large
 * classes, took 70 ms. These figures are from one run of the FextMatcher benchmarks (FextMatcher...Budget...,
 * FextMatcherScanLetters..., FextMatcherWholeMessage) on a 4-core 2.1 GHz Xeon at a load average of about 3.4; the
 * other figures of this file said to be from that run are too.
 *
 * Literals first: PlainSet and FilterSet
 * --------------------------------------
 * Compile also finds a pattern's required literal: code points that every text it matches contains (`://` for a
 * pattern of web links). A filter set looks for the plain filters and the required literals in one pass per text
 * with a PlainSet (an Aho-Corasick automaton), and runs the VM only for the patterns whose literal occurs. FilterSet
 * holds the enabled filters and the search, and FilterRunner decides them for one message in the order that spends
 * the budget where it helps most, and not at all once the message is known to be hidden (FilterSet).
 *
 * Threads: Pattern, PlainSet and FilterSet are immutable once built and may be shared between threads
 * (std::shared_ptr<const ...>). Matcher and FilterRunner hold the working memory of searches: one per thread.
 */
namespace fext {

class StepCounter;

//! The longest pattern text, in bytes of UTF-8: a filter's pattern has at most 1,024 characters (the rule of the
//! filter file), each at most 4 bytes long.
static constexpr size_t MAX_PATTERN_BYTES{4096};
//! The most groups inside groups. Useful patterns nest a few levels; the limit keeps the parse tree shallow.
static constexpr size_t MAX_PATTERN_NESTING{64};
//! The largest n and m in {n}, {n,} and {n,m}; RE2 has the same limit.
static constexpr size_t MAX_REPEAT_COUNT{1000};
//! The most instructions of a program, counted after counted repetition is expanded into copies, MATCH included. A
//! Matcher then needs at most about 200 KB (20 bytes an instruction), and one position of a text costs at most
//! 20,000 steps. A compiled Pattern holds at most about 205 KB: 120 KB of program, 80 KB of classes
//! (MAX_PATTERN_CLASS_RANGES ranges of 8 bytes) and its literal (counted).
static constexpr size_t MAX_PROGRAM_SIZE{10000};
//! The most ranges of code points in one class (a bracket expression or a class escape), counted before the class's
//! last merge: the ranges written in it, once those that overlap or touch are joined; under (?i), one more for each
//! case folding of a code point in them; the ranges of each named set in it (under (?i), of the set closed under
//! case folding); and for a negated class, the ranges of its complement if they are more. So the count bounds the
//! work of compiling the class, however its ranges merge. `(?i)[a-z]` counts 1, `\p{L}` and `(?i)\p{L}` 660,
//! `(?i)[^\x00-\x7F]` 27 (its range and the foldings of A to Z), `(?i)[!-\x{1F600}a]` 1,458 (its range and the
//! 1,457 foldings of the tables), though it holds one range once merged. The six general category groups together
//! have 1,539 ranges.
static constexpr size_t MAX_CLASS_RANGES{10000};
//! The most ranges of all the classes of one pattern together, each different class counted once as MAX_CLASS_RANGES
//! says (a class written twice the same way is stored once). The classes of a shipped example filter count 2 to 798
//! together. Refused: `(?i)[!-\x{1F600}a][!-\x{1F600}b]` and so on to a seventh class, `...[!-\x{1F600}g]`, though
//! each holds one range (7 x 1,458 = 10,206: "classes too large"); the first six compile (8,748). It keeps a
//! pattern's classes within 80 KB, and the time to compile a pattern within the figures at Pattern::Compile.
static constexpr size_t MAX_PATTERN_CLASS_RANGES{10000};
//! The steps one message may take, shared by the plain pass, every filter and the search (what a budget costs: see
//! "Steps" above). It bounds the time of one message, however many filters are on.
static constexpr uint64_t MESSAGE_STEP_BUDGET{4000000};
//! The cancel flag is read whenever the steps left in a budget become a multiple of this, so at most this many steps
//! apart: by the figures of "Steps" above, about every 0.2 ms for patterns of characters, 0.4 ms for patterns of
//! large classes, and 2 ms in a case-insensitive scan of text that is not ASCII.
static constexpr uint64_t CANCEL_CHECK_STEPS{65536};
//! At most this many filters with a pattern of the language can be enabled together (the search not counted). With
//! one budget per message, more would leave the last ones undecided on long messages more often.
static constexpr size_t MAX_ENABLED_PATTERN_FILTERS{32};
//! The most entries of a FilterSet: 200 filters (the limit of the filter file) and the search.
static constexpr size_t MAX_FILTER_SET_ENTRIES{201};
//! The most texts of one message that the entries of a FilterSet may read (FilterEntry::text is below it): the
//! fields of a message and their variants (folded text, decoded text, hex, paid by, txid, ...) are far fewer.
static constexpr size_t MAX_MESSAGE_TEXTS{16};
//! The most code points of a plain filter (or a plain search) in a FilterSet: a filter's pattern has at most 1,024
//! characters (the rule of the filter file).
static constexpr size_t MAX_PLAIN_FILTER_CODE_POINTS{1024};
//! A FilterSet looks for at most the first this many code points of a pattern's required literal: any part of it is
//! in every text the pattern matches, and a short needle keeps the automaton small.
static constexpr size_t MAX_LITERAL_NEEDLE_CODE_POINTS{64};
//! The most code points of all the needles of one PlainSet together: MAX_FILTER_SET_ENTRIES needles of at most
//! MAX_PLAIN_FILTER_CODE_POINTS each (205,824), so a FilterSet never reaches it. A PlainSet also refuses more needles
//! than this. The automaton of a FilterSet's needles then holds at most about 5 MB (24 bytes a state and 4 a needle),
//! and about 11 MB while it is built (counted: PlainSet::Build).
static constexpr size_t MAX_PLAIN_SET_CODE_POINTS{MAX_FILTER_SET_ENTRIES * MAX_PLAIN_FILTER_CODE_POINTS};
static_assert(MAX_LITERAL_NEEDLE_CODE_POINTS <= MAX_PLAIN_FILTER_CODE_POINTS,
              "a pattern's needle may not be longer than a plain filter, or the needles of a set can pass MAX_PLAIN_SET_CODE_POINTS");

/**
 * The limits Pattern::Compile enforces; each refuses a pattern that passes it. The defaults are the limits of filters
 * and of the search; tests set others. Repeat counts and program sizes are 32-bit numbers, so max_repeat and
 * max_program count as at most 2^32 - 2.
 */
struct PatternLimits {
    size_t max_pattern_bytes{MAX_PATTERN_BYTES};
    size_t max_nesting{MAX_PATTERN_NESTING};
    size_t max_repeat{MAX_REPEAT_COUNT};
    size_t max_program{MAX_PROGRAM_SIZE};
    size_t max_class_ranges{MAX_CLASS_RANGES};
    size_t max_pattern_class_ranges{MAX_PATTERN_CLASS_RANGES};
};

//! The answer of a search. The text search of fext/query.h gives it too.
enum class MatchResult : uint8_t {
    NO_MATCH = 0,
    MATCH = 1,
    //! The cancel flag was set before the search could decide.
    CANCELLED = 2,
    //! The step budget ran out before the search could decide: the text may match or not.
    NOT_DECIDED = 3,
    //! Only in MessageVerdict::results: the filter did not look at the message, which was already known to be hidden.
    NOT_RUN = 4,
};

/**
 * The work one message may still cost, shared by everything that matches it: PlainSet::Scan, Matcher::Search and
 * FilterRunner::Run take their steps from `left`.
 */
struct StepBudget {
    //! Steps still allowed. A search or scan subtracts exactly the steps it takes, and ends with NOT_DECIDED when it
    //! needs a step and none is left; so a budget of B steps is never overrun.
    uint64_t left{MESSAGE_STEP_BUDGET};
    /**
     * Set by another thread to stop the work (the Stop button, a newer search). Read with a relaxed load whenever
     * `left` becomes a multiple of CANCEL_CHECK_STEPS (0 included), so at most that many steps after it is set; once
     * it is read set, the search ends with CANCELLED. A search that decides before the next read gives its answer.
     * A fresh budget of MESSAGE_STEP_BUDGET is first read after 2,304 steps, which a short message never takes: whoever
     * gives each message a fresh budget must read the flag between messages too. Null: never cancelled.
     */
    const std::atomic<bool>* cancel{nullptr};
};

/**
 * A compiled pattern: the program the Pike VM runs, and its required literal. Immutable, so one Pattern may be
 * shared by Matchers on several threads.
 */
class Pattern
{
public:
    /**
     * Compiles a pattern of the language, or a plain text. What compiles must keep compiling with the same meaning
     * in every later version (see "Changing the language" at the top of this file).
     *
     * The language (everything not listed is refused, with the position and a short text such as "lookahead"):
     *  - Literals: every character but `\ . ^ $ | ? * + ( ) [ ] { }`, which are written escaped (`\.`), as `\-` and
     *    `\/` may be. Line feeds, every white space character but U+0020, every default-ignorable code point
     *    (invisible characters, joiners, direction marks, variation selectors) and every character that the display
     *    rules of the FEXT text would change are refused raw ("write it as \x{00A0}"), so that the pattern shown is
     *    the pattern that runs; they are written `\n`, `\t`, `\r`, `\xHH` or `\x{H...}` (up to U+10FFFF, surrogates
     *    refused).
     *  - `.` any code point but LF (any at all under (?s)).
     *  - Classes: `[abc]`, `[a-z]`, `[^...]` with escapes inside; `\d` (ASCII digits), `\w` (ASCII letters, digits and
     *    `_`), `\s` (Unicode White_Space), `\p{L}` `\p{N}` `\p{P}` `\p{S}` `\p{Z}` `\p{M}` (general categories) and
     *    `\p{ASCII}`, inside and outside brackets; `\D` `\W` `\S` `\P{...}` outside brackets only. Refused: POSIX
     *    classes (`[:alpha:]`), brackets inside brackets, `&&` and `--` (intersection and subtraction elsewhere),
     *    other property names (scripts such as Han may come in a later version), an empty class.
     *  - Groups `(...)` and `(?:...)`, which only group: nothing is captured. Refused: named groups, lookahead and
     *    lookbehind, atomic groups, conditionals, recursion, comments, `(?i:...)`.
     *  - Alternation `a|b`.
     *  - Repetition `*` `+` `?` `{n}` `{n,}` `{n,m}` with n, m at most max_repeat; the lazy forms (`*?` ...) are taken
     *    and behave as the greedy ones, since only whether the text matches is computed. Refused: possessive forms
     *    (`*+`), a repetition of nothing or of an anchor ("nothing to repeat"), a repetition of a repetition (write
     *    a group).
     *  - Anchors: `^` and `\A` the start of the text, `$` and `\z` its end (under (?m) `^` and `$` also hold after
     *    and before each LF), `\b` and `\B` ASCII word boundaries. Refused: `\G`, `\Z`, `\K`.
     *  - Flags (?i) (case-insensitive by simple case folding), (?m), (?s), combined as (?ims), turned off as (?-i):
     *    they hold from where they stand to the end of the enclosing group, later alternatives included.
     *  - Refused: backreferences (`\1` to `\9`, `\k`, `(?P=`), and every other escape ("unsupported escape").
     *
     * @param utf8 The pattern as the user wrote it, in UTF-8.
     * @param plain True: the text is a literal, every character standing for itself, with no escapes; it must still
     *              hold no character that would have to be escaped. False: a pattern of the language above.
     * @param case_sensitive For a plain text only: false compares by simple case folding. A pattern of the language is
     *              case-sensitive unless it says (?i), whatever this says.
     * @param limits The limits to enforce.
     * @param[out] error Empty on success; else what is wrong, in English, such as "nothing to repeat".
     * @param[out] error_pos The index of the code point of the pattern where the problem is (0 for the first); for a
     *              character that must be escaped, the first such character. 0 on success and for a pattern that is
     *              too long, too large or not UTF-8 as a whole.
     * @return The compiled pattern, or null with the error. Never throws but std::bad_alloc. Time and memory are
     *         linear in the pattern, the program and the classes (as MAX_CLASS_RANGES counts them), all bounded by
     *         the limits. In the run of the benchmarks of "Steps" above: 0.14 ms for the costliest pattern of
     *         classes known (FextMatcherCompileClasses), 0.26 ms for the costliest of nesting, 0.22 ms for an
     *         alternation of 2,048 branches, and 32 ms for a filter file of 200 patterns of classes. The pattern
     *         keeps at most what MAX_PROGRAM_SIZE says, about 205 KB, and needs at most about 0.7 MB while it is
     *         compiled (measured with a counting allocator, for 2,048 branches).
     */
    static std::shared_ptr<const Pattern> Compile(const std::string& utf8, bool plain, bool case_sensitive,
                                                  const PatternLimits& limits, std::string& error, size_t& error_pos);

    //! The number of instructions of the program, the m of the step bound (2n + 1) x m.
    size_t ProgramSize() const { return m_program.size(); }
    //! Whether this is a plain text (Compile with plain): it matches exactly where its literal occurs.
    bool IsPlain() const { return m_plain; }
    /**
     * Code points that every text the pattern matches contains, in this order and next to each other; empty when the
     * pattern has none. It is the longest run of literal characters in the pattern's top-level sequence (a character
     * that may be repeated zero times ends a run). For a plain pattern it is the whole text.
     */
    const std::vector<uint32_t>& RequiredLiteral() const { return m_literal; }
    //! Whether RequiredLiteral is case-folded: it occurs in the simple case folding of every text the pattern
    //! matches, rather than in the text itself.
    bool RequiredLiteralFolded() const { return m_literal_folded; }

    //! The instructions of a program (a Thompson NFA written as code). Only CHAR, ANY, ANYNL and CLASS consume a
    //! code point; the others hold or not at a position.
    enum class Op : uint8_t {
        CHAR,   //!< consumes a code point equal to `x`, or with `fold` one whose simple case folding equals `x`
        ANY,    //!< consumes any code point but LF (`.`)
        ANYNL,  //!< consumes any code point, LF too (`.` under (?s))
        CLASS,  //!< consumes a code point in the class numbered `x`, or with `fold` one whose folding is in it
        SPLIT,  //!< goes on at both `x` and `y` (`x` first)
        JMP,    //!< goes on at `x`
        MATCH,  //!< the pattern has matched
        BEGIN,  //!< holds at the start of the text (`^`, `\A`)
        END,    //!< holds at the end of the text (`$`, `\z`)
        BOL,    //!< holds at the start of the text and after each LF (`^` under (?m))
        EOL,    //!< holds at the end of the text and before each LF (`$` under (?m))
        WORDB,  //!< holds between an ASCII word character (`\w`) and anything else, or the start or end (`\b`)
        NWORDB, //!< holds where WORDB does not (`\B`)
    };
    //! One instruction (12 bytes). An instruction that holds or consumes goes on at the next one.
    struct Instruction {
        Op op;
        bool fold;
        uint32_t x;
        uint32_t y;
    };
    //! The code points of a class, as sorted ranges with a gap between any two; a negated class is stored as its
    //! complement, over every 32-bit value.
    struct CharClass {
        std::vector<unicode::CodePointRange> ranges;
        bool Contains(uint32_t c) const;
    };

private:
    friend class Matcher;
    friend class PatternBuilder;

    Pattern() = default;

    std::vector<Instruction> m_program;
    std::vector<CharClass> m_classes;
    std::vector<uint32_t> m_literal;
    bool m_literal_folded{false};
    bool m_plain{false};
    //! Whether some instruction has `fold`, so that Search must fold the text as it reads it.
    bool m_folds{false};
};

/**
 * Runs one pattern as a Pike VM (see the top of this file). It holds the working memory, sized for the program when it
 * is made (about 20 bytes per instruction), so a search allocates nothing. Not thread-safe: one Matcher per thread
 * and pattern.
 */
class Matcher
{
public:
    //! @param pattern Not null.
    explicit Matcher(std::shared_ptr<const Pattern> pattern);

    /**
     * Whether the pattern matches anywhere in the text: an unanchored search, as if the pattern began with a lazy
     * repetition of any code point.
     *
     * @param text Code points, any 32-bit values (a value that is not a code point matches only `.` and negated
     *             classes): the text a filter reads (see "Which text to give the matcher" at the top of this file).
     *             Case folding is applied as the text is read, where the pattern is case-insensitive.
     * @param budget Its `left` loses exactly the steps the search takes, at most (2 x text.size() + 1) x
     *             ProgramSize(); see StepBudget for the cancel flag.
     * @return MATCH or NO_MATCH; NOT_DECIDED when the budget ran out first (then `left` is 0); CANCELLED when the
     *         cancel flag was read set.
     */
    MatchResult Search(Span<const uint32_t> text, StepBudget& budget);

private:
    /**
     * A set of program counters with constant-time insertion, membership and clearing (Briggs and Torczon): `dense`
     * holds the members in the order they were added, and sparse[pc] the place of pc in `dense` if it is a member.
     */
    class ThreadList
    {
    public:
        explicit ThreadList(size_t capacity) : m_dense(capacity), m_sparse(capacity) {}
        bool Contains(uint32_t pc) const { return m_sparse[pc] < m_size && m_dense[m_sparse[pc]] == pc; }
        void Insert(uint32_t pc)
        {
            m_sparse[pc] = m_size;
            m_dense[m_size++] = pc;
        }
        void Clear() { m_size = 0; }
        uint32_t Size() const { return m_size; }
        uint32_t At(uint32_t i) const { return m_dense[i]; }

    private:
        std::vector<uint32_t> m_dense;
        std::vector<uint32_t> m_sparse;
        uint32_t m_size{0};
    };
    struct Position;
    //! How adding a thread ended.
    enum class Added : uint8_t {
        WAITING, //!< every instruction it led to waits in the list for a code point
        MATCHED, //!< it reached MATCH: the search is over
        STOPPED, //!< no step was left or the cancel flag was read set: StepCounter::Reason() says which
    };

    Added AddThread(ThreadList& list, uint32_t pc, const Position& at, StepCounter& steps);

    std::shared_ptr<const Pattern> m_pattern;
    ThreadList m_current;
    ThreadList m_next;
    //! The stack of AddThread, of m + 1 entries: it never holds more.
    std::vector<uint32_t> m_stack;
};

//! Code points to look for with a PlainSet.
using PlainNeedle = std::vector<uint32_t>;

/**
 * Looks for many needles at once, in one pass over a text: an Aho-Corasick automaton of the needles. A filter set
 * puts every plain filter and the required literal of every pattern into one PlainSet per text they read. Immutable
 * once built, so it may be shared between threads.
 */
class PlainSet
{
public:
    /**
     * Builds the automaton. When case_insensitive, the text is read with simple case folding, and the needles must be
     * case-folded already. Needles may repeat and may be empty (an empty needle occurs in every text).
     * @return The set, or null with `error` when there are more than MAX_PLAIN_SET_CODE_POINTS needles or they hold
     *         more than MAX_PLAIN_SET_CODE_POINTS code points in all. Time linear in those code points after sorting
     *         the needles (O(c log n) for c code points in n needles). Memory kept: 24 bytes a state (at most one a
     *         code point, and the start) and 4 a needle; while it is built, at most about 52 bytes a code point and
     *         12 a needle (counted).
     */
    static std::shared_ptr<const PlainSet> Build(const std::vector<PlainNeedle>& needles, bool case_insensitive,
                                                 std::string& error);

    size_t NeedleCount() const { return m_needle_count; }

    /**
     * Finds which needles occur in the text. One step per code point read, one per failure transition (at most one
     * per code point in all) and one per state that reports needles (each at most once), taken from the budget as by
     * Matcher::Search.
     * @param[out] found Set to NeedleCount() values (it allocates only if it is smaller); found[i] is true for each
     *             needle i that occurs. After NOT_DECIDED or CANCELLED it holds the needles found before the scan
     *             stopped, which do occur.
     * @return MATCH when at least one needle occurs, else NO_MATCH; NOT_DECIDED or CANCELLED as Search.
     */
    MatchResult Scan(Span<const uint32_t> text, StepBudget& budget, std::vector<bool>& found) const;

private:
    static constexpr uint32_t NONE{0xFFFFFFFF};
    //! The code points of ASCII, which the start state finds in a table.
    static constexpr uint32_t ASCII_CODE_POINTS{128};

    PlainSet() = default;
    void BuildTrie(const std::vector<PlainNeedle>& needles);
    void BuildLinks();
    //! The state that state goes to on c, or NONE when it has no such edge.
    uint32_t Next(uint32_t state, uint32_t c) const;
    //! Whether needles end at state s.
    bool HasNeedles(uint32_t s) const { return m_first_needle[s + 1] > m_first_needle[s]; }

    size_t m_needle_count{0};
    bool m_case_insensitive{false};
    //! The edges of state s are m_edge_code[m_first_edge[s]] to m_edge_code[m_first_edge[s + 1] - 1], sorted by code
    //! point, leading to the states m_edge_target[...]. State 0 is the start.
    std::vector<uint32_t> m_first_edge;
    std::vector<uint32_t> m_edge_code;
    std::vector<uint32_t> m_edge_target;
    //! Where the start state goes on each ASCII code point (NONE: nowhere), so that reading ASCII text, which most
    //! messages are, needs no search of the start state's edges.
    std::array<uint32_t, ASCII_CODE_POINTS> m_start_ascii;
    //! Where the automaton goes when state s has no edge for a code point: the state of the longest proper suffix of
    //! s's text that is a prefix of a needle.
    std::vector<uint32_t> m_failure;
    //! The needles that end at state s: m_needle_ids[m_first_needle[s]] to m_needle_ids[m_first_needle[s + 1] - 1].
    std::vector<uint32_t> m_first_needle;
    std::vector<uint32_t> m_needle_ids;
    //! The next state on the failure chain of s at which needles end, or NONE.
    std::vector<uint32_t> m_report_link;
};

//! What an enabled filter, or the search, does with the messages it matches (how they combine: FilterSet).
enum class FilterRole : uint8_t {
    EXCLUDE,   //!< hides the message
    INCLUDE,   //!< when there are include filters, a message is shown only if one of them matches it
    SEARCH,    //!< the search box: a message is shown only if it matches
    HIGHLIGHT, //!< colours the message
};

//! One filter, or the search, of a FilterSet.
struct FilterEntry {
    FilterRole role{FilterRole::INCLUDE};
    std::shared_ptr<const Pattern> pattern;
    //! Which of the texts given to FilterRunner::Run it reads: the caller numbers the texts of a message (its folded
    //! text, its decoded text, its hex, ...) from 0, below MAX_MESSAGE_TEXTS, and gives each entry the number of the
    //! one its field and settings read.
    size_t text{0};
};

/**
 * The enabled filters and the search, built when the user changes them and shared with the thread that matches.
 *
 * How they combine for a message: it is hidden when an EXCLUDE filter matches; when there are INCLUDE filters it is
 * shown only if one of them matches; when there is the SEARCH entry it is shown only if that matches; the first
 * HIGHLIGHT entry that matches gives the colour of a shown message. A NOT_DECIDED result (the budget ran out) counts
 * as no match everywhere: the message is not hidden by an exclude filter that did not decide, and not shown by an
 * include filter or a search that did not. So a message cannot get into a search's result by being costly; it can
 * escape an exclude filter that way, which only means it is shown.
 *
 * The order inside one message, so that cheap and decisive work comes first and a costly message spends the budget
 * where it helps least: first one pass of each PlainSet, which decides every plain entry and finds which required
 * literals occur; then the entries with a pattern of the language whose literal occurred (an entry whose literal does
 * not occur cannot match, and is NO_MATCH without a run): EXCLUDE entries, INCLUDE entries, the SEARCH entry,
 * HIGHLIGHT entries, each group in ascending program size. When the budget is spent, every entry not yet decided is
 * NOT_DECIDED. Once the message is known to be hidden (an EXCLUDE entry matched; or there are INCLUDE entries and all
 * have decided without a match; or the SEARCH entry decided without a match), no further entry runs: each is NOT_RUN,
 * which also tells the statistics of a filter that it did not look at the message.
 */
class FilterSet
{
public:
    /**
     * Builds the set, with one PlainSet for each text that plain entries and literals read, with and without case
     * folding. Time and memory linear in the needles (at most MAX_PLAIN_SET_CODE_POINTS code points), the patterns
     * not counted. At the limits (FextMatcherBuildLargestSet: 200 plain filters of 1,024 random letters and the
     * search): 17 ms in the run of the benchmarks of "Steps" above, and 4.9 MB kept and 9.1 MB at the peak
     * (measured with a counting allocator).
     * @return The set, or null with `error` when it has more than MAX_FILTER_SET_ENTRIES entries, more than
     *         MAX_ENABLED_PATTERN_FILTERS entries with a pattern of the language other than the SEARCH entry, more
     *         than one SEARCH entry, an entry without a pattern, an entry whose text number is not below
     *         MAX_MESSAGE_TEXTS, or a plain entry of more than MAX_PLAIN_FILTER_CODE_POINTS code points.
     */
    static std::shared_ptr<const FilterSet> Build(std::vector<FilterEntry> entries, std::string& error);

    const std::vector<FilterEntry>& Entries() const { return m_entries; }
    //! One more than the highest text number of an entry: the texts FilterRunner::Run needs.
    size_t TextCount() const { return m_text_count; }

private:
    friend class FilterRunner;

    //! The needles of one PlainSet, and the entry each belongs to.
    struct NeedleGroup {
        size_t text;
        std::shared_ptr<const PlainSet> set;
        std::vector<size_t> entry_of_needle;
    };

    FilterSet() = default;
    static bool CheckLimits(const std::vector<FilterEntry>& entries, std::string& error);
    void BuildNeedleGroups();
    void BuildRunOrder();

    std::vector<FilterEntry> m_entries;
    size_t m_text_count{0};
    std::vector<NeedleGroup> m_groups;
    //! The entries with a pattern of the language, in the order they run.
    std::vector<size_t> m_run_order;
    //! How many of those are INCLUDE entries.
    size_t m_pattern_includes{0};
    //! Whether any entry, plain or not, is an INCLUDE entry.
    bool m_has_include{false};
};

//! What the filters and the search decided for one message.
struct MessageVerdict {
    static constexpr size_t NO_HIGHLIGHT{static_cast<size_t>(-1)};

    //! The result of each entry of the set, in the set's order: NO_MATCH, MATCH, NOT_DECIDED, CANCELLED, or NOT_RUN
    //! for an entry that did not run because the message was already known to be hidden.
    std::vector<MatchResult> results;
    //! Whether the message passes the filters and the search (see FilterSet); false when cancelled.
    bool shown{false};
    //! The first HIGHLIGHT entry that matched a shown message, or NO_HIGHLIGHT.
    size_t highlight{NO_HIGHLIGHT};
    //! How many entries are NOT_DECIDED.
    size_t not_decided{0};
    //! Whether the cancel flag stopped the work; then nothing else here counts.
    bool cancelled{false};
};

/**
 * Runs a FilterSet over messages: the working memory of one thread (a Matcher per pattern entry, the found needles,
 * the verdict), sized when it is made: at most about 7 MB (33 Matchers of the largest program: 6.6 MB, counted).
 * Not thread-safe: one per thread and set.
 */
class FilterRunner
{
public:
    //! @param set Not null.
    explicit FilterRunner(std::shared_ptr<const FilterSet> set);

    /**
     * Decides the entries of the set for one message, in the order of FilterSet, under one budget. Allocates nothing.
     * @param texts The message's texts, numbered as the entries' `text`; at least set.TextCount() of them.
     * @param budget The message's budget, shared by everything here; it loses exactly the steps taken.
     * @return The verdict, valid until the next call.
     */
    const MessageVerdict& Run(Span<const Span<const uint32_t>> texts, StepBudget& budget);

private:
    //! What the plain pass learned about the required literal of an entry.
    enum class LiteralState : uint8_t {
        ABSENT,  //!< the scan ran to the end and did not find it: the entry cannot match
        PRESENT, //!< found, or the entry has no literal: the entry must run
        UNKNOWN, //!< the scan was stopped before it found it
    };

    void RunPlainPass(Span<const Span<const uint32_t>> texts, StepBudget& budget);
    void RunPatterns(Span<const Span<const uint32_t>> texts, StepBudget& budget);
    void Note(size_t entry);
    bool KnownHidden(size_t pending_includes) const;
    void Combine();

    std::shared_ptr<const FilterSet> m_set;
    //! For each entry with a pattern of the language, its Matcher; null for plain entries.
    std::vector<std::unique_ptr<Matcher>> m_matchers;
    //! For each needle group, the needles found in the message.
    std::vector<std::vector<bool>> m_found;
    //! For each entry, what the plain pass learned about its required literal.
    std::vector<LiteralState> m_literal;
    //! What the results of the message so far show (Note): an EXCLUDE entry matched; an INCLUDE entry matched; the
    //! SEARCH entry decided without a match.
    bool m_excluded{false};
    bool m_included{false};
    bool m_search_failed{false};
    MessageVerdict m_verdict;
};

} // namespace fext

#endif // BITCOIN_FEXT_MATCHER_H
