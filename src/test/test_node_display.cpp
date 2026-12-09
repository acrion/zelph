/*
Copyright (c) 2025, 2026 acrion innovations GmbH
Authors: Stefan Zipproth, s.zipproth@acrion.ch

This file is part of zelph, see https://github.com/acrion/zelph and https://zelph.org

zelph is offered under a commercial and under the AGPL license.
For commercial licensing, contact us at https://acrion.ch/sales. For AGPL licensing, see below.

AGPL licensing:

zelph is free software: you can redistribute it and/or modify
it under the terms of the GNU Affero General Public License as published by
the Free Software Foundation, either version 3 of the License, or
(at your option) any later version.

zelph is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the
GNU Affero General Public License for more details.

You should have received a copy of the GNU Affero General Public License
along with zelph. If not, see <https://www.gnu.org/licenses/>.
*/

#include <doctest/doctest.h> // provides main()

#include "test_helpers.hpp"

#include <filesystem>
#include <string>

using namespace zelph::test;

// ---------------------------------------------------------------------------
// Node display / reconstruction
//
// Most output checking in this suite is implicit: tests assert the presence
// of expected substrings as a side effect of testing reasoning semantics.
// That style has two systematic blind spots, both of which have produced
// real bugs:
//   1. Structures that only REASONING creates (never parsed input) take
//      reconstruction paths no test script exercises.
//   2. Presence checks don't catch silently DROPPED components -- a '?' or
//      a missing tail passes any contains() assertion aimed elsewhere.
// This file collects cases where the rendered output IS the tested
// semantics: round-trips and reconstruction of node structures. It is not
// the start of a systematic display suite; it grows when a reconstruction
// path breaks.
// ---------------------------------------------------------------------------

TEST_CASE("display: improper cons chains render their tail (rule patterns)")
{
    // A cons chain not ending at nil is not a proper list. The list
    // formatter used to collect the cars and silently drop the tail,
    // rendering the rule pattern (A cons R) as <A>. Improper chains must
    // render in explicit cons input syntax instead.
    run_both_modes([](auto& collector, auto& interactive)
                   {
        collector.clear();
        interactive.process("((A cons R) probe M) => (R probe M)");
        // The echo must contain the full pattern including the tail
        // variable R, in round-trippable input syntax.
        CHECK(any_output_contains(collector, "(A cons R)"));
        CHECK_FALSE(any_output_contains(collector, "<A>")); });
}

TEST_CASE("display: improper cons chain with atomic tail")
{
    // Data-level improper list: (a cons b) where b is a plain atom, not
    // nil. Historically rendered as <a>, hiding both the tail and the
    // fact that the chain is unterminated.
    run_both_modes([](auto& collector, auto& interactive)
                   {
        collector.clear();
        interactive.process("(a cons b) tagged t1");
        CHECK(any_output_contains(collector, "a cons b"));
        CHECK_FALSE(any_output_contains(collector, "<a>")); });
}

TEST_CASE("display: a one-element list does not read back as a compact list")
{
    // "<abc>" without whitespace is the COMPACT list, one node per
    // character. A one-element node list has no separator, so it rendered
    // into exactly that syntax: < item2 > printed as <item2>, which reads
    // back as the five-element list <2 m e t i> -- a different structure,
    // silently, and reachable from any list at all, since every inner cell
    // of <item1 item2> is a one-element list.
    run_both_modes([](auto& collector, auto& interactive)
                   {
        interactive.process("f maps < item2 >");
        collector.clear();
        interactive.process("f maps X");
        CHECK(answers_contain(collector, "f maps < item2 >"));
        CHECK_FALSE(any_output_contains(collector, "m e t i"));

        // Re-entering what was printed must denote the SAME fact.
        interactive.process("f maps < item2 >");
        collector.clear();
        interactive.process("f maps X");
        std::size_t answers = 0;
        for (const auto& e : collector.events())
            if (normalize(e.text).rfind("Answer:", 0) == 0) ++answers;
        CHECK(answers == 1);

        // Unambiguous renderings stay as they were: a single CHARACTER
        // means the same list under either reading, and a separator or a
        // quoted element already stops the compact rule.
        interactive.process("g maps < 7 >");
        collector.clear();
        interactive.process("g maps X");
        CHECK(answers_contain(collector, "g maps <7>"));

        interactive.process("h maps < \"a b\" >");
        collector.clear();
        interactive.process("h maps X");
        CHECK(answers_contain(collector, "h maps <\"a b\">")); });
}

TEST_CASE("display: proper lists keep their compact rendering")
{
    // Guard against over-correction: nil-terminated chains must continue
    // to render as lists (<123>) and, with a registered digit alphabet,
    // as &-literals -- the existing display paths are untouched.
    run_both_modes([](auto& collector, auto& interactive)
                   {
        collector.clear();
        interactive.process("<123> tagged t2");
        CHECK(any_output_contains(collector, "<3 2 1>"));

        interactive.process(".import decimal-arithmetic");
        collector.clear();
        interactive.process("&42 tagged t3");
        CHECK(any_output_starts_with(collector, "&42 tagged t3")); });
}

TEST_CASE("display: a list with an angle bracket at either end prints with a blank inside its brackets")
{
    // A list prints as "<a b>", placing a first element starting with "<"
    // or a last one ending with ">" directly adjacent to the list's
    // bracket: a list composed of two one-element lists printed as
    // "<<a> <b>>", which constitutes no statement whatsoever, and "<a =>>"
    // closes the list one character early. Such a list is printed with a
    // blank positioned inside its brackets, and the line printed reads back
    // as the identical fact.
    run_both_modes([](auto& collector, auto& interactive)
                   {
        const std::vector<std::string> lists = {"< <a> <b> >", "< <http://example.org/a> x >", "< x <http://example.org/a> >", "< a => >"};
        for (std::size_t k = 0; k < lists.size(); ++k)
        {
            CAPTURE(lists[k]);
            const std::string subject = "l" + std::to_string(k);
            interactive.process(subject + " holds " + lists[k]);
            collector.clear();
            interactive.process(subject + " holds X");
            const std::vector<std::string> printed = collect_answers(collector);
            CHECK(printed == std::vector<std::string>{subject + " holds " + lists[k]});
            if (printed.size() != 1) continue;

            interactive.process(printed.front());
            collector.clear();
            interactive.process(subject + " holds X");
            CHECK(collect_answers(collector).size() == 1);
        } });
}

namespace
{
    // A list that holds a node named "<", ">", "<=", ">=" or "<=>", positioned
    // as its first and as its last element, each with a subject of its own.
    struct BracketNamedElement
    {
        std::string subject;
        std::string list;
        std::string quoted;
    };

    std::vector<BracketNamedElement> bracket_named_elements()
    {
        std::vector<BracketNamedElement> elements;
        const std::vector<std::string>   names = {"<", ">", "<=", ">=", "<=>"};
        for (std::size_t k = 0; k < names.size(); ++k)
        {
            const std::string quoted = "\"" + names[k] + "\"";
            elements.push_back({"q" + std::to_string(k) + "first", "< " + quoted + " a >", quoted});
            elements.push_back({"q" + std::to_string(k) + "last", "< a " + quoted + " >", quoted});
        }
        return elements;
    }
}

TEST_CASE("display: a list element named like an angle bracket prints in quotes")
{
    // In a statement, a node named "<", ">", "<=", ">=" or "<=>" prints
    // without quotes, as the grammar reads each of them as a single atom in
    // that context. Within a list, the same characters serve to open and
    // close list boundaries, so in that setting the name appears enclosed in
    // quotes.
    run_both_modes([](auto& collector, auto& interactive)
                   {
        for (const BracketNamedElement& element : bracket_named_elements())
        {
            CAPTURE(element.list);
            interactive.process(element.subject + " holds " + element.list);
            collector.clear();
            interactive.process(element.subject + " holds X");
            const std::vector<std::string> printed = collect_answers(collector);
            REQUIRE(printed.size() == 1);
            CAPTURE(printed.front());
            CHECK(printed.front().find(element.quoted) != std::string::npos);
        } });
}

TEST_CASE("display: a list with an element named like an angle bracket reads back as the same list")
{
    // The quotes make the element a name within the list, no matter where
    // it is positioned, so the line printed reads back as the fact it shows
    // and adds none.
    run_both_modes([](auto& collector, auto& interactive)
                   {
        for (const BracketNamedElement& element : bracket_named_elements())
        {
            CAPTURE(element.list);
            interactive.process(element.subject + " holds " + element.list);
            collector.clear();
            interactive.process(element.subject + " holds X");
            const std::vector<std::string> printed = collect_answers(collector);
            REQUIRE(printed.size() == 1);
            CAPTURE(printed.front());

            CHECK_NOTHROW(interactive.process(printed.front()));
            collector.clear();
            interactive.process(element.subject + " holds X");
            CHECK(collect_answers(collector).size() == 1);
        } });
}

// A list is printed with a blank inside its brackets also when its first
// element holds a ">" before the first blank of the list, as seen in
// the quoted names ">", ">=" and "<=>", a name like "x>y", and the arrow
// (notation.md, "Display"). Printed without the blank, the text up to that
// ">" would read back as a compact list of characters. When the ">" comes
// only after the first blank, the list keeps its compact brackets.
TEST_CASE("display: a list whose first element holds a closing angle bracket before any blank prints with a blank inside its brackets")
{
    run_both_modes([](auto& collector, auto& interactive)
                   {
        const std::vector<std::string> lists = {"< \">\" a >", "< \">=\" a >", "< \"<=>\" a >", "< \"x>y\" a >", "< => a >", "<a \">\">", "<\"x y>z\" a>"};
        for (std::size_t k = 0; k < lists.size(); ++k)
        {
            CAPTURE(lists[k]);
            const std::string subject = "r" + std::to_string(k);
            interactive.process(subject + " holds " + lists[k]);
            collector.clear();
            interactive.process(subject + " holds X");
            CHECK(collect_answers(collector) == std::vector<std::string>{subject + " holds " + lists[k]});
        } });
}

TEST_CASE("display: a list that has no angle bracket at either end keeps its compact brackets")
{
    // The blank inside the brackets serves the lists that need it. A list
    // that holds an IRI between other elements is printed exactly as it was
    // previously.
    run_both_modes([](auto& collector, auto& interactive)
                   {
        interactive.process("m holds <a <http://example.org/b> c>");
        collector.clear();
        interactive.process("m holds X");
        CHECK(collect_answers(collector) == std::vector<std::string>{"m holds <a <http://example.org/b> c>"}); });
}

TEST_CASE("display: self-referential fact as subject of further facts")
{
    // End-to-end companion to the parse_fact pinning test in
    // test_reasoning.cpp: the constellation that division X/X produces
    // systematically. Kept here as the display-level regression anchor.
    run_both_modes([](auto& collector, auto& interactive)
                   {
        process_lines(interactive, R"(
(x foo x) bar a
(x foo x) baz b
)");
        collector.clear();
        interactive.process("(x foo x) qux c");
        CHECK(any_output_contains(collector, "x foo x"));
        CHECK_FALSE(any_output_contains(collector, "foo ?")); });
}

TEST_CASE("node display: non-canonical digit lists render raw, not as &-literals (binary mul)")
{
    run_both_modes([](auto& collector, auto& interactive)
                   {
        // Binary &3 * &0 accumulates <0> + <00>: the prod fact carries the
        // zero-extended raw list <00> (only the user-facing = result is
        // canonicalized via canonnum, see common-arithmetic MC0). The raw
        // node must render structurally, visibly distinct from &0.
        interactive.process(".import binary-arithmetic");
        collector.clear();
        interactive.process("&3 * &0");
        interactive.run(true, false, false);
        CHECK(any_output_contains(collector, "((&3 mul &0) prod <00>)"));
        CHECK_FALSE(any_output_contains(collector, "((&3 mul &0) prod &0)"));
        // The canonicalized user-facing result stays a &-literal.
        CHECK(any_output_contains(collector, "((&3 * &0) = &0)")); });
}

TEST_CASE("node display: non-canonical digit lists render raw, not as &-literals (decimal sub)")
{
    run_both_modes([](auto& collector, auto& interactive)
                   {
        // Decimal &105 - &98 internally yields the raw diff <007> (the
        // SC0 comment's own example); the canonnum bridge line now shows
        // the connection between both renderings explicitly.
        interactive.process(".import decimal-arithmetic");
        collector.clear();
        interactive.process("&105 - &98");
        interactive.run(true, false, false);
        CHECK(any_output_contains(collector, "diff <007>"));
        CHECK(any_output_contains(collector, "(<007> canonnum &7)"));
        CHECK(any_output_contains(collector, "((&105 - &98) = &7)"));
        CHECK_FALSE(any_output_contains(collector, "diff &7")); });
}

TEST_CASE("display: tagging a structured term does not hide it behind the concept")
{
    run_both_modes([](auto& collector, auto& interactive)
                   {
        collector.clear();
        interactive.process("(x + y) ~ t");
        // "is an instance of" is not "is": the term keeps its own structure,
        // so the echo stays re-enterable input.
        CHECK(any_output_contains(collector, "(x + y) ~ t"));
        CHECK_FALSE(any_output_contains(collector, "t ~ t")); });
}

TEST_CASE("display: a compiled term renders in full as a nested subterm" * doctest::test_suite("slow"))
{
    run_both_modes([](auto& collector, auto& interactive)
                   {
        // A term that has been through topoly acquires predicates of its
        // own (aspoly, needstopoly, mul). z->parse_fact's candidate filter
        // discards such a subject, and the fallback walk used to take the
        // first bidirectional neighbour of the fact node -- which includes
        // every fact the node is the SUBJECT of, among them the parent
        // currently being rendered. The history check then printed '?'.
        // Only the nested position was affected: at top level parent == 0,
        // so there was no ancestor to pick wrongly.
        interactive.process(".import topoly");
        process_lines(interactive, R"(
x ~ symvar
y ~ symvar
x pouter y
:topoly (((x * x) * y) + x)
)");
        collector.clear();
        interactive.process("((x * x) * y) foo probe");
        CHECK(any_output_contains(collector, "((x * x) * y) foo probe"));
        // Both failure shapes seen in practice: the ancestor collapsing to
        // '?', and a fallback that finds no candidate at all ('??').
        CHECK_FALSE(any_output_contains(collector, "(? * y)"));
        CHECK_FALSE(any_output_contains(collector, "(?? * y)")); });
}

TEST_CASE("display: a compiled term keeps its structure across several parents" * doctest::test_suite("slow"))
{
    run_both_modes([](auto& collector, auto& interactive)
                   {
        // The wrong subject was picked from an unordered adjacency set, so
        // which foreign fact won depended on how many facts the term was
        // part of. Rendering the same term under several different parents
        // pins that the recorded structure wins every time.
        interactive.process(".import topoly");
        process_lines(interactive, R"(
x ~ symvar
y ~ symvar
x pouter y
:topoly (((x * x) * y) + x)
((x * x) * y) foo probe
)");
        collector.clear();
        interactive.process("((x * x) * y) bar probe2");
        interactive.process("(x * x) qux probe3");
        CHECK(any_output_contains(collector, "((x * x) * y) bar probe2"));
        CHECK(any_output_contains(collector, "(x * x) qux probe3"));
        CHECK_FALSE(any_output_contains(collector, "?")); });
}

TEST_CASE("display: rendering under active logging does not recurse" * doctest::test_suite("slow"))
{
    run_both_modes([](auto& collector, auto& interactive)
                   {
        // Rendering consults get_fact_structures, whose log messages are
        // built with format() -- which renders again. With logging on,
        // that pair recursed without bound and overflowed the stack, so
        // should_log() suppresses log output while a rendering is in
        // progress. Reaching the CHECKs at all is half the assertion here.
        interactive.process(".import topoly");
        process_lines(interactive, R"(
x ~ symvar
y ~ symvar
x pouter y
:topoly (((x * x) * y) + x)
)");
        interactive.process(".log 3");
        collector.clear();
        interactive.process("((x * x) * y) foo probe");
        interactive.process(".log 0");
        CHECK(any_output_contains(collector, "((x * x) * y) foo probe")); });
}

TEST_CASE("display: a name the parser would misread is quoted")
{
    // "Output should round-trip" is a design rule, not a nicety: a printed
    // fact is meant to be re-enterable. Quoting only names containing a
    // SPACE was not enough -- a node named "x>y" printed as `a rel x>y`,
    // where '>' closes a list, so the line reads back as something else.
    run_both_modes([](auto& collector, auto& interactive)
                   {
        interactive.process("a rel b");
        interactive.process(".name b \"x>y\"");

        collector.clear();
        interactive.process("a rel X");
        CHECK(answers_contain(collector, "a rel \"x>y\""));

        // Re-entering what was printed must denote the SAME fact, i.e. no
        // second fact appears for the same subject and predicate.
        interactive.process("a rel \"x>y\"");
        collector.clear();
        interactive.process("a rel X");
        std::size_t answers = 0;
        for (const auto& e : collector.events())
            if (normalize(e.text).rfind("Answer:", 0) == 0) ++answers;
        CHECK(answers == 1); });
}

TEST_CASE("display: a bracket-shaped name is still a name")
{
    // Whether a rendering is a leaf name or a composed structure was guessed
    // from its shape: anything starting with '(' '<' '{' or ending with ')'
    // '>' '}' was taken for a sub-expression and left unmarked, which also
    // took it past the quoting. "Mercury (planet)" -- the shape of every
    // disambiguated Wikidata label -- therefore printed bare, and
    // `Mercury (planet) orbits sun` reads back as four atoms, not as the
    // fact that was printed.
    run_both_modes([](auto& collector, auto& interactive)
                   {
        interactive.process("sun body star");
        interactive.process(".name body \"Mercury (planet)\"");

        collector.clear();
        interactive.process("sun X star");
        CHECK(answers_contain(collector, "sun \"Mercury (planet)\" star"));

        // What was printed must denote the same fact when entered again.
        interactive.process("sun \"Mercury (planet)\" star");
        collector.clear();
        interactive.process("sun X star");
        std::size_t answers = 0;
        for (const auto& e : collector.events())
            if (normalize(e.text).rfind("Answer:", 0) == 0) ++answers;
        CHECK(answers == 1); });
}

TEST_CASE("display: a name the grammar reads by its first character is quoted")
{
    // The quoting rule works from the PEG's reserved character SET, which
    // cannot see the tokens the grammar recognises by their first character:
    // "_x" and a single uppercase letter are variables, "&12" is a number
    // literal, "≈net" opens a neural condition. A node really named that way
    // exists -- Wikidata has single-letter labels -- and the variable case
    // was the damaging one, because it failed SILENTLY: `a rel _foo` read
    // back as a fact about the variable _foo, a different graph with no
    // complaint.
    run_both_modes([](auto& collector, auto& interactive)
                   {
        interactive.process("a rel b");
        interactive.process(".name b \"_foo\"");
        collector.clear();
        interactive.process("a rel Z");
        CHECK(answers_contain(collector, "a rel \"_foo\""));

        // Re-entering the printed form must denote the SAME fact.
        interactive.process("a rel \"_foo\"");
        collector.clear();
        interactive.process("a rel Z");
        std::size_t answers = 0;
        for (const auto& e : collector.events())
            if (normalize(e.text).rfind("Answer:", 0) == 0) ++answers;
        CHECK(answers == 1);

        interactive.process("e rel f");
        interactive.process(".name f \"&12\"");
        collector.clear();
        interactive.process("e rel Z");
        CHECK(answers_contain(collector, "e rel \"&12\""));

        interactive.process("p rel q");
        interactive.process(".name q \"≈net\"");
        collector.clear();
        interactive.process("p rel Z");
        CHECK(answers_contain(collector, "p rel \"≈net\""));

        // A comment begins after whitespace followed by '#', meaning that
        // an unquoted "#tag" would be interpreted as the end of the line
        // when read back.
        interactive.process("h rel i");
        interactive.process(".name i \"#tag\"");
        collector.clear();
        interactive.process("h rel Z");
        CHECK(answers_contain(collector, "h rel \"#tag\"")); });
}

TEST_CASE("display: a name the line classifier reads by its first character is quoted")
{
    // `.`, `%` and `?` are not tokens of the grammar. The REPL
    // reads them off the start of a line -- a command, inline Janet, or
    // the result-query prefix -- before the grammar sees the line at all,
    // thus limiting the impact to the SUBJECT: a node named ".x" printed
    // its answer as `.x p y`, which re-entered as an unrecognized
    // command, `%x p y` as a Janet compile error, `? p y` as a result query
    // that swallowed the next line, and `?$z p y` silently as a fact
    // concerning `$z`. A `#` also initiates a comment in that location; the
    // case above checks it as an object only.
    //
    // The classifier looks for that first character behind the invisible
    // spaces it skips (string::whitespace_length), hence the last three
    // names carry `#`, `.` and `%` after a U+FEFF, a U+2003, and a U+3000.
    // Quoting only names beginning with one of these characters left
    // these three printed bare: the U+FEFF line re-entered as a comment,
    // discarded silently, and the other two as a command and as Janet
    // once more. They are now enclosed in quotes because every name
    // starting with an invisible space is (next case), with `?` after one
    // also included.
    run_both_modes([](auto& collector, auto& interactive)
                   {
        const std::vector<std::string> names = {"#h", ".x", "%x", "?", "?$z",
                                                "\xEF\xBB\xBF#h", "\xE2\x80\x83.x", "\xE3\x80\x80%x"};
        for (const std::string& name : names)
            interactive.process("\"" + name + "\" p y");

        collector.clear();
        interactive.process("A p y");
        const std::vector<std::string> printed = collect_answers(collector);
        for (const std::string& name : names)
            CHECK(std::find(printed.begin(), printed.end(), "\"" + name + "\" p y") != printed.end());

        // Every printed line, upon re-entering, must denote the
        // existing facts: identical answers, and no line read as
        // anything different.
        for (const std::string& answer : printed)
            interactive.process(answer);
        collector.clear();
        interactive.process("A p y");
        CHECK(collect_answers(collector).size() == printed.size());

        // `?` opens a result query solely when a blank space, `(`, or `$`
        // appears immediately after it. Every other name beginning
        // with `?` is interpreted as itself upon reading back, and
        // enclosing it in quotes would merely introduce unnecessary
        // clutter -- just as it would to the renderer's `??` for an
        // unnamed node.
        interactive.process("\"?x\" q y");
        collector.clear();
        interactive.process("A q y");
        CHECK(collect_answers(collector) == std::vector<std::string>{"?x q y"}); });
}

TEST_CASE("display: a name that starts with an invisible space is quoted")
{
    // A line is processed starting from its first visible character: the
    // REPL skips every invisible space whitespace_length knows in front of
    // a statement, ensuring a byte order mark is not glued to the first
    // name of a file. A name that genuinely starts with such whitespace
    // consequently drops it when entered bare at the start of a line. Only
    // a name with `#`, `.` or `%` after the space used to be quoted,
    // meaning the em-space name below printed bare and re-entered as a
    // fact concerning `p`, the U+FEFF name as a fact about `q`, and `?`
    // behind a U+3000 as the result-query prefix.
    run_both_modes([](auto& collector, auto& interactive)
                   {
        const std::vector<std::string> names = {"\xE2\x80\x83p", "\xEF\xBB\xBFq", "\xE3\x80\x80?"};
        for (const std::string& name : names)
            interactive.process("\"" + name + "\" rel y");

        collector.clear();
        interactive.process("A rel y");
        const std::vector<std::string> printed = collect_answers(collector);
        for (const std::string& name : names)
            CHECK(std::find(printed.begin(), printed.end(), "\"" + name + "\" rel y") != printed.end());

        // Re-entering each printed line must denote the facts that are
        // already present, not introduce new facts regarding the
        // names without their associated space.
        for (const std::string& answer : printed)
            interactive.process(answer);
        collector.clear();
        interactive.process("A rel y");
        CHECK(collect_answers(collector).size() == printed.size()); });
}

TEST_CASE("display: a name spelled like a registered keyword is quoted")
{
    // A syntax keyword registered via a script (zelph/register-keyword) is
    // processed before the grammar sees the line, as well. A block keyword
    // -- `sparql`, once .import sparql has executed -- acts as the initial
    // token on a line and opens a block extending to the subsequent blank
    // line; an inline keyword's opener starts an island at its position,
    // provided it is not within a quoted name. A node named like either
    // printed bare: `sparql rel y` re-entered as a SPARQL block that
    // swallowed the lines following it, and a name containing an opener
    // as an island that never closed.
    run_both_modes([](auto& collector, auto& interactive)
                   {
        interactive.process(".import sparql");
        interactive.process(R"js(%(zelph/register-keyword "[[" "]]" (fn [t] (zelph/resolve (string/trim t)))))js");

        interactive.process("\"sparql\" rel y");
        interactive.process("\"a[[b\" rel y");
        interactive.process("x \"sparql\" y");

        collector.clear();
        interactive.process("A rel y");
        const std::vector<std::string> printed = collect_answers(collector);
        CHECK(std::find(printed.begin(), printed.end(), "\"sparql\" rel y") != printed.end());
        CHECK(std::find(printed.begin(), printed.end(), "\"a[[b\" rel y") != printed.end());

        // Quoted in every position, just as the line classifier's prefixes
        // are: the renderer remains unaware of where its output will be
        // located.
        collector.clear();
        interactive.process("x P y");
        CHECK(collect_answers(collector) == std::vector<std::string>{"x \"sparql\" y"});

        // Every line that is printed must denote the existing facts
        // upon re-entering, and result in the subsequent line being a
        // standalone statement.
        for (const std::string& answer : printed)
            interactive.process(answer);
        collector.clear();
        interactive.process("A rel y");
        CHECK(collect_answers(collector).size() == printed.size());

        // Only the keyword itself is claimed: a more extended name that
        // begins with it constitutes a distinct initial token, and
        // prints bare.
        interactive.process("sparqling rel z");
        collector.clear();
        interactive.process("A rel z");
        CHECK(collect_answers(collector) == std::vector<std::string>{"sparqling rel z"}); });
}

TEST_CASE("display: a keyword is quoted only while it is registered")
{
    // The quoting rule acquires its keywords from the script engine, with
    // a single engine existing per process. Upon its removal, its
    // keywords are lost: a later session that has never imported sparql
    // prints a node named sparql without quotes, which is what reads back
    // there.
    {
        zelph::io::OutputCollector  collector;
        zelph::console::Interactive interactive(collector.sink());
        interactive.process(".import sparql");
    }

    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    interactive.process("sparql rel y");
    collector.clear();
    interactive.process("A rel y");
    CHECK(collect_answers(collector) == std::vector<std::string>{"sparql rel y"});
}

TEST_CASE("display: a variable keeps its bare name")
{
    // The counterpart: a VARIABLE is not a node reference and must stay
    // unquoted, or every rule echo would come out as {("A" R "B")}. The
    // difference is not in the string -- it is in the graph, and that is
    // where the renderer now asks.
    run_both_modes([](auto& collector, auto& interactive)
                   {
        collector.clear();
        interactive.process("(R is transitive, A R B, B R C) => (A R C)");
        CHECK(any_output_contains(collector, "(A R C)"));
        CHECK_FALSE(any_output_contains(collector, "\"A\""));
        CHECK_FALSE(any_output_contains(collector, "\"R\"")); });
}

TEST_CASE("display: a sequence element is compared against the marked name")
{
    // The S-P-O formatter wraps an element in parentheses when its rendering
    // differs from its own name, i.e. when it is composite. Inside a
    // sequence that comparison was made against the UNmarked name, so every
    // plain name containing a space looked composite: <"a b" item> came out
    // as <("a b") item>.
    run_both_modes([](auto& collector, auto& interactive)
                   {
        interactive.process("f maps <\"a b\" item2>");
        collector.clear();
        interactive.process("f maps X");
        CHECK(answers_contain(collector, "f maps <\"a b\" item2>"));
        CHECK_FALSE(any_output_contains(collector, "(\"a b\")")); });
}

TEST_CASE("display: a name starting with a colon is quoted")
{
    // A leading colon opens the self-fact sugar, so a node NAMED ":foo"
    // could not be printed bare: as a subject the line failed with an arity
    // error, and inside a multi-object fact the sugar swallowed the next
    // object and produced a nested self-fact instead -- silently.
    //
    // The quoting rule could not say so while the renderer marked
    // ":" + predicate as ONE leaf, because then every self-fact looked like
    // a name beginning with a colon. Splitting the two is what makes the
    // rule expressible.
    run_both_modes([](auto& collector, auto& interactive)
                   {
        interactive.process("sfoo rel x");
        interactive.process(".name sfoo \":foo\"");

        collector.clear();
        interactive.process("S rel x");
        CHECK(answers_contain(collector, "\":foo\" rel x"));

        // Re-entering the printed form denotes the SAME fact.
        interactive.process("\":foo\" rel x");
        collector.clear();
        interactive.process("S rel x");
        std::size_t answers = 0;
        for (const auto& e : collector.events())
            if (normalize(e.text).rfind("Answer:", 0) == 0) ++answers;
        CHECK(answers == 1);

        // The sugar itself is untouched: its colon is not part of a name.
        interactive.process("narc friend narc");
        collector.clear();
        interactive.process("A friend B");
        CHECK(answers_contain(collector, ":friend narc"));
        CHECK_FALSE(any_output_contains(collector, "\":friend\"")); });
}

TEST_CASE("display: the self-fact sugar gives way to a predicate that needs quoting")
{
    // There is no way to quote a name inside ":pred subject", so the sugar
    // is only used where the predicate prints BARE. The gate asks the
    // quoting rules rather than restating them, which is what keeps a
    // predicate named "&12" -- a number literal to the parser -- in the
    // verbose form instead of rendering an unreadable :"&12".
    run_both_modes([](auto& collector, auto& interactive)
                   {
        interactive.process("narc \"&12\" narc");
        collector.clear();
        interactive.process("A \"&12\" B");
        CHECK(answers_contain(collector, "narc \"&12\" narc"));
        CHECK_FALSE(any_output_contains(collector, ":\"&12\"")); });
}

TEST_CASE("display: a self-fact prints as sugar however the matching pattern spells it")
{
    // A premise, a `!` line, and a query answer are rendered from the
    // PATTERN that was matched, according to its bindings. The sugar test
    // applied solely to the variable bindings: a side consisting of a bare
    // variable was substituted with its value, whereas a compound side like
    // (X + Y) was compared as the pattern node directly. Thus, `(T p U)`
    // with T and U bound to (a + b) produced the output `:p (a + b)`,
    // whereas `(T p (X + Y))` and `((X + Y) p T)`, which matched the
    // identical fact, printed `((a + b) p (a + b))`. One fact, two
    // renderings, depending on which rule utilized it -- the sugar is a
    // property of the fact, hence the test now inquires what the pattern
    // DENOTES.
    //
    // any_event_contains and collect_answers, not any_output_contains or
    // answers_contain: these two canonicalize the sugar, and would accept
    // the verbose form this case is designed to exclude.
    run_both_modes([](auto& collector, auto& interactive)
                   {
        interactive.process(".deductions all");
        interactive.process("(T p (X + Y), T q Z) => (T r Z)");
        interactive.process("(T p U, T q Z) => (T s Z)");
        interactive.process("((X + Y) p T) => (T r2 X)");

        collector.clear();
        interactive.process("(a + b) q c");
        interactive.process("(a + b) p (a + b)");
        REQUIRE(any_event_contains(collector, "((a + b) r c) ⇐"));
        REQUIRE(any_event_contains(collector, "((a + b) s c) ⇐"));
        REQUIRE(any_event_contains(collector, "((a + b) r2 a) ⇐"));
        CHECK(any_event_contains(collector, "((a + b) r2 a) ⇐ (:p (a + b))"));
        CHECK_FALSE(any_event_contains(collector, "(a + b) p (a + b)"));

        collector.clear();
        interactive.process("T p (X + Y)");
        CHECK(collect_answers(collector) == std::vector<std::string>{":p (a + b)"});

        collector.clear();
        interactive.process("(T p (X + Y)) => !");
        CHECK(any_event_contains(collector, "! ⇐ (:p (a + b))"));
        CHECK_FALSE(any_event_contains(collector, "(a + b) p (a + b)")); });
}

TEST_CASE("display: a name containing a quote is writable")
{
    // The quoted-atom rule had no escapes, so a name carrying a quote could
    // not be written at all. It was therefore printed BARE, and
    // `subj rel The "Big" One` reads back as a fact with THREE objects --
    // silently. Wikidata values really do carry quotes; the fixture in
    // test_wikidata_qualifiers.cpp is one.
    run_both_modes([](auto& collector, auto& interactive)
                   {
        interactive.process("subj rel obj");
        interactive.process(".name obj \"The \\\"Big\\\" One\"");

        collector.clear();
        interactive.process("subj rel X");
        CHECK(answers_contain(collector, "subj rel \"The \\\"Big\\\" One\""));

        // Re-entering the printed form denotes the SAME fact.
        interactive.process("subj rel \"The \\\"Big\\\" One\"");
        collector.clear();
        interactive.process("subj rel X");
        std::size_t answers = 0;
        for (const auto& e : collector.events())
            if (normalize(e.text).rfind("Answer:", 0) == 0) ++answers;
        CHECK(answers == 1);

        // The name above was quoted solely due to its blanks: a quote
        // within a name without one printed bare, and `subj2 rel a"b`
        // re-entered as a quoted name that remained open and took the
        // following line.
        interactive.process("subj2 rel obj2");
        interactive.process(".name obj2 \"a\\\"b\"");
        collector.clear();
        interactive.process("subj2 rel X");
        CHECK(collect_answers(collector) == std::vector<std::string>{"subj2 rel \"a\\\"b\""});

        interactive.process("subj2 rel \"a\\\"b\"");
        collector.clear();
        interactive.process("subj2 rel X");
        CHECK(collect_answers(collector).size() == 1); });
}

TEST_CASE("display: a backslash in a name is a backslash")
{
    // A quoted atom was handed to Janet verbatim, so JANET's escape set
    // applied to zelph text: a node written `a\b` arrived named
    // `a<backspace>`, and a Windows path lost most of itself. zelph knows
    // exactly two escapes inside a quoted atom, \" and \\; a backslash in
    // front of anything else is an ordinary character.
    run_both_modes([](auto& collector, auto& interactive)
                   {
        interactive.process("x rel a\\b");
        collector.clear();
        interactive.process("x rel X");
        CHECK(answers_contain(collector, "x rel a\\b"));
        CHECK_FALSE(any_output_contains(collector, "a\b"));

        // Quoted, the escape is honoured and the printed form escapes it
        // again, so the line stays re-enterable.
        interactive.process("w rel \"C:\\\\Users\\\\x\"");
        collector.clear();
        interactive.process("w rel X");
        CHECK(answers_contain(collector, "w rel C:\\Users\\x"));

        interactive.process("v rel \"p\\\\b q\"");
        collector.clear();
        interactive.process("v rel X");
        CHECK(answers_contain(collector, "v rel \"p\\\\b q\"")); });
}

TEST_CASE("display: a name containing guillemets survives the identifier marking")
{
    // The renderer marks leaf names with « », in band. A name that contains
    // those characters itself used to be split by its own content:
    // "«Le Monde»" came out as "\"«Le Monde\"»". French and German Wikidata
    // labels make this a real case.
    run_both_modes([](auto& collector, auto& interactive)
                   {
        interactive.process("s rel o");
        interactive.process(".name o \"«Le Monde»\"");

        collector.clear();
        interactive.process("s rel X");
        CHECK(answers_contain(collector, "s rel \"«Le Monde»\"")); });
}

TEST_CASE("display: a name that shares a byte with ¬ prints bare and reads back")
{
    // `¬` consists of the two bytes C2 AC, with both the grammar and the
    // quoting rule examining a byte under the assumption it represented the
    // character. The grammar refused a bare name containing either byte.
    // The quoting rule enclosed in quotes every name with a C2 byte -- all
    // from U+0080 to U+00BF -- yet omitted any with an AC byte, resulting
    // in `€` (E2 82 AC) and 北京 (where 京 is E4 BA AC) printing lines that
    // could not be read back. Of these characters, only `¬`, the no-break
    // space, and the C1 control characters still require quotation, as well
    // as `«` `»`, since the renderer marks a name with them.
    //
    // collect_answers, not answers_contain: the latter accepts a self-fact
    // in either spelling, and the sugar is among the elements verified
    // here.
    run_both_modes([](auto& collector, auto& interactive)
                   {
        interactive.process("\"°C\" \"µ\" \"€\"");
        interactive.process("\"北京\" \"µ\" \"½\"");
        interactive.process("\"a¬b\" \"µ\" \"«LeMonde»\"");
        interactive.process("\"x\xC2\xA0y\" \"µ\" \"x\xC2\x85y\"");

        collector.clear();
        interactive.process("S \"µ\" O");
        std::vector<std::string> printed = collect_answers(collector);
        std::sort(printed.begin(), printed.end());
        CHECK(printed == std::vector<std::string>{"\"a¬b\" µ \"«LeMonde»\"",
                                                  "\"x\xC2\xA0y\" µ \"x\xC2\x85y\"",
                                                  "°C µ €",
                                                  "北京 µ ½"});

        // A predicate constructed from them is free for the self-fact
        // sugar, which possesses no way to quote it.
        interactive.process("\"½\" \"°C\" \"½\"");
        collector.clear();
        interactive.process("S \"°C\" O");
        CHECK(collect_answers(collector) == std::vector<std::string>{":°C ½"});
        printed.push_back(":°C ½");

        // Every printed line that is re-entered must denote the facts
        // that are already present.
        for (const std::string& answer : printed)
            interactive.process(answer);
        collector.clear();
        interactive.process("S \"µ\" O");
        CHECK(collect_answers(collector).size() == 4);
        collector.clear();
        interactive.process("S \"°C\" O");
        CHECK(collect_answers(collector).size() == 1); });
}

TEST_CASE("display: a name the grammar has a token for stays bare")
{
    // The quoting rule keys on "the parser would not read this back as one
    // atom", with reserved characters serving merely as a proxy for that
    // condition. `*`, `<`, `>` and the arrows each have dedicated rules
    // defined in the grammar, making their quoting superfluous --
    // particularly for `*` in all mathematical rendering, which would
    // print as `$( x "*" x )`. That spelling does read back correctly (the
    // math-syntax island accepts a quoted operator), yet no one ever
    // writes a product in such a manner.
    run_both_modes([](auto& collector, auto& interactive)
                   {
        interactive.process("a * b");
        collector.clear();
        interactive.process("a * X");
        CHECK(answers_contain(collector, "a * b"));
        CHECK_FALSE(any_output_contains(collector, "\"*\""));

        interactive.process("c => d");
        collector.clear();
        interactive.process("c => X");
        CHECK(answers_contain(collector, "c => d"));
        CHECK_FALSE(any_output_contains(collector, "\"=>\"")); });
}

namespace
{
    // Run a script in a network of its own and return its answers, sorted.
    // The round-trip test below needs two INDEPENDENT networks, which is
    // also why it does not go through run_both_modes: what a name prints as
    // does not depend on the evaluation strategy.
    std::vector<std::string> answers_of(const std::string& script)
    {
        zelph::io::OutputCollector  collector;
        zelph::console::Interactive interactive(collector.sink());
        interactive.process(".semi-naive check");
        collector.clear();
        process_lines(interactive, script);

        std::vector<std::string> answers = collect_answers(collector);
        std::sort(answers.begin(), answers.end());
        answers.erase(std::unique(answers.begin(), answers.end()), answers.end());
        return answers;
    }

    // Names that encompass the PEG's reserved characters and the tokens it
    // interprets via their initial character, along with the shapes whose
    // RENDERING is composed rather than explicitly named: a sequence
    // element, a self-fact, and a fact used as subject and as object. The
    // s1..s5 names occupy the SUBJECT role, as the line classifier reads its
    // prefixes from the start of a line, and an object never resides in that
    // position. b18..b22 and t1..t3 each share a byte with the two-byte `¬`
    // but are not identical to it.
    const std::string round_trip_network = R"zph(.deductions off
p1 rel b1
.name b1 "Mercury (planet)"
p2 rel b2
.name b2 "_foo"
p3 rel b3
.name b3 "A"
p4 rel b4
.name b4 "&12"
p5 rel b5
.name b5 "«Le Monde»"
p6 rel b6
.name b6 "x>y"
p7 rel b7
.name b7 "[a]"
p8 rel b8
.name b8 "a,b"
p9 rel b9
.name b9 "≈net"
p10 rel b10
.name b10 "*"
p11 rel b11
.name b11 ":foo"
p12 rel b12
.name b12 "¬x"
p13 rel b13
.name b13 "a b"
p14 rel b14
.name b14 "<odd>"
p15 rel b15
.name b15 "{s}"
p16 rel b16
.name b16 "The \"Big\" One"
p17 rel b17
.name b17 "C:\\Users\\x"
p18 rel b18
.name b18 "°C"
p19 rel b19
.name b19 "€"
p20 rel b20
.name b20 "北京"
p21 rel b21
.name b21 "«LeMonde»"
p22 rel b22
.name b22 "a¬b"
p23 rel b23
.name b23 "a\"b"
t1 t2 t3
.name t1 "µg/m³"
.name t2 "½"
.name t3 "ά"
s1 rel e1
.name s1 "#h"
s2 rel e1
.name s2 ".x"
s3 rel e1
.name s3 "%x"
s4 rel e1
.name s4 "?"
s5 rel e1
.name s5 "?$z"
f maps <"a b" item2>
g maps < item2 >
h <item2 "a b"> k
narcissus friend narcissus
(alice friend bob) supports (4 + 5)
)zph";

    const std::string round_trip_queries = R"zph(.deductions off
S rel O
S maps O
S friend O
S supports O
S Q O
)zph";
}

TEST_CASE("display: every printed answer is re-enterable as input")
{
    // "Output should round-trip" is a design rule, and it has been probed
    // one name shape at a time -- each probe finding another shape that did
    // not. This checks the rule as a whole rather than case by case: print
    // a network whose names cover the reserved characters and the
    // first-character tokens, enter the printed lines into a FRESH network,
    // and ask the same questions again. Anything that does not read back as
    // what it was shows up as a missing or an extra answer.
    const std::vector<std::string> printed =
        answers_of(round_trip_network + round_trip_queries);
    REQUIRE(printed.size() >= 18);

    std::string re_entered = ".deductions off\n";
    for (const std::string& answer : printed)
        re_entered += answer + "\n";

    CHECK(answers_of(re_entered + round_trip_queries) == printed);
}

TEST_CASE("display: a fact used as a predicate keeps its structure")
{
    // A predicate that is itself a fact node is not a DECLARED relation
    // type, so z->parse_relation could not name it and the whole line came
    // out as "x ?? y" -- unusable as input, although the identical
    // statement parses and matches perfectly well. Subject and objects
    // already came from the recorded triple; only the predicate was still
    // being reconstructed.
    run_both_modes([](auto& collector, auto& interactive)
                   {
        process_lines(interactive, R"(
a p b
x (a p b) y
)");
        CHECK(any_output_contains(collector, "x (a p b) y"));
        CHECK_FALSE(any_output_contains(collector, "??"));

        // The printed line is input again: re-entering it as a query must
        // find the very fact that was printed.
        collector.clear();
        interactive.process("X (a p b) Y");
        CHECK(answers_contain(collector, "x (a p b) y")); });
}

TEST_CASE("display: a membership used as a predicate keeps its fact")
{
    // A membership lists the fact whose predicate it is alongside its own
    // objects, and the renderer took that fact as a container into which
    // the membership put its subject: "x (a in @{c d}) y" echoed `@{a}`, and
    // the rule "(X p Y) => (z (X in @{c d}) w)" echoed and was listed as
    // "(X p Y) => @{X}", which reads back as a completely different line.
    run_both_modes([](auto& collector, auto& interactive)
                   {
        SUBCASE("in a statement")
        {
            collector.clear();
            interactive.process("x (a in @{c d}) y");
            CHECK(any_output_contains(collector, "x (a in @{"));
            CHECK_FALSE(any_output_contains(collector, "@{a}"));

            collector.clear();
            interactive.process("S (a in O) T");
            const std::vector<std::string> answers = collect_answers(collector);
            REQUIRE(answers.size() == 1);
            CHECK(answers[0].starts_with("x (a in @{"));
        }
        SUBCASE("in a rule's consequence")
        {
            collector.clear();
            interactive.process("(X p Y) => (z (X in @{c d}) w)");
            CHECK(any_output_contains(collector, "(X p Y) => (z (X in @{"));
            CHECK_FALSE(any_output_contains(collector, "@{X}"));

            collector.clear();
            interactive.process(".list-rules");
            const auto listed = std::find_if(collector.events().begin(), collector.events().end(), [](const auto& event)
                                             { return event.text.find("(X p Y) => (z (X in @{") != std::string::npos; });
            REQUIRE(listed != collector.events().end());

            // The rule that is listed, and then input once more, is
            // the rule that the graph possesses.
            const std::size_t before = node_count(collector, interactive);
            std::string       line   = normalize(listed->text);
            line.erase(line.find_last_not_of(" \n") + 1);
            interactive.process(line);
            CHECK(node_count(collector, interactive) == before);
        } });
}

TEST_CASE("display: nested predicates render at every level")
{
    // Each level of this statement puts a fact in predicate position, so
    // the failure was cumulative: the inner levels collapsed to "??" while
    // subject and object of the outermost level still printed.
    run_both_modes([](auto& collector, auto& interactive)
                   {
        interactive.process(R"(deep_nesting ~ ( Level1 ( Level2 ( Level3 predicate "Level3Object" ) Level2Object) Level1Object))");
        CHECK(any_output_contains(collector, "Level3 predicate Level3Object"));
        CHECK(any_output_contains(collector, "Level2Object"));
        CHECK(any_output_contains(collector, "Level1Object"));
        CHECK_FALSE(any_output_contains(collector, "??")); });
}

TEST_CASE("display: a list in predicate position renders as a list")
{
    // "<=>" is read by the grammar as the list <=>, i.e. a cons cell, and a
    // cons cell is no more a declared relation type than a fact node is.
    run_both_modes([](auto& collector, auto& interactive)
                   {
        interactive.process("(a <=> b) is_type equivalence");
        CHECK(any_output_contains(collector, "<=>"));
        CHECK_FALSE(any_output_contains(collector, "??")); });
}

TEST_CASE("display: a list of several elements survives predicate position")
{
    // One element was not enough to see it. A cons cell in predicate position
    // is pointed at by the fact it is the predicate of AND by the `~ ->`
    // declaration that being a predicate creates, and the chain walk read
    // both as part of the cell -- so it left the chain somewhere other than
    // nil, called the list improper and printed the explicit cons form
    // WITHOUT the parentheses that form needs: `x (a cons b cons nil) y`.
    // Re-entering that line is an error ("facts with same relation type and
    // object are not supported"), so the printed line was not input.
    run_both_modes([](auto& collector, auto& interactive)
                   {
        interactive.process("x <a b c> y");

        collector.clear();
        interactive.process("S Q O");
        CHECK(answers_contain(collector, "x <a b c> y"));

        // And it reads back as the very same fact.
        collector.clear();
        interactive.process("X <a b c> Y");
        CHECK(answers_contain(collector, "x <a b c> y")); });
}

TEST_CASE("display: a generated node prints the same way wherever it appears")
{
    // A fresh variable's witness is a node with no name and no structure.
    // It is also the SUBJECT of the fact that was deduced about it -- and
    // that link is symmetric, so asking the node for its own structure
    // hands back the containing fact. The deduction line was rendered with
    // that fact as `parent` and therefore said "??", while the answer to a
    // query had no such parent and built a triple out of it: "(?? ?? ??)".
    // Two renderings of one node, and the second one cannot be entered.
    run_both_modes([](auto& collector, auto& interactive)
                   {
        interactive.process(".deductions all");
        interactive.process("(A is human) => (B nameof A)");
        collector.clear();
        interactive.process("tim is human");
        REQUIRE(any_output_contains(collector, "?? nameof tim"));

        collector.clear();
        interactive.process("X nameof tim");
        CHECK(answers_contain(collector, "?? nameof tim"));
        CHECK_FALSE(any_output_contains(collector, "?? ?? ??")); });
}

TEST_CASE("display: a cons cell reads the same whether some list is a predicate or not")
{
    // The entry test of the list detection asked parse_relation which
    // NEIGHBOUR of the node is a declared relation type. A cons cell whose
    // own list is used as a predicate somewhere has two -- `cons`, and the
    // list head, which being a predicate declared. parse_relation then
    // reported the ambiguity as "no relation", the cell was not recognised,
    // and the very same node printed one way in a graph where some list
    // happens to be a predicate and another way in a graph where none is.
    //
    // Nothing about the cell itself differs between the two networks below,
    // so the two renderings have to agree.
    std::string as_predicate;
    std::string as_object;

    run_both_modes([&as_predicate](auto& collector, auto& interactive)
                   {
        interactive.process("x <a b> y");
        collector.clear();
        interactive.process("S Q O");
        for (const std::string& a : collect_answers(collector))
            if (a.starts_with("a cons")) as_predicate = a; });

    run_both_modes([&as_object](auto& collector, auto& interactive)
                   {
        interactive.process("x p <a b>");
        collector.clear();
        interactive.process("S Q O");
        for (const std::string& a : collect_answers(collector))
            if (a.starts_with("a cons")) as_object = a; });

    REQUIRE_FALSE(as_object.empty());
    CHECK(as_predicate == as_object);
    CHECK(as_object == "a cons <b>");
}

TEST_CASE("display: the negation of a rule condition stays with the rule")
{
    // When "¬" served as a tag on the pattern NODE, a ground pattern that was
    // negated within a single rule carried the tag at every occurrence (it is
    // hash-consed), and the renderer wrote it into the term, causing an
    // ASSERTED fact to print as its own negation:
    //
    //     .explain (a p b)  ->  ¬(a p b)  [axiom]
    //
    // -- neither true nor re-enterable, because a top-level "¬" constitutes a
    // different statement whose meaning remains undecided. `¬(P)` is now the
    // fact `((P) ~ negation)`, thus the pattern P carries no tag: it prints
    // as itself in every context, and neither `.node` nor `.explain` has
    // anything to report beside it. The negated condition prints as `¬(P)`
    // precisely where it is syntactically part of the statement (in a rule's
    // condition slot, or as a member of its conjunction set), and as the fact
    // it is in all other locations.
    run_both_modes([](auto& collector, auto& interactive)
                   {
        interactive.process("a p b");
        interactive.process("¬(a p b) => (c q d)");

        // The rule keeps it -- in both shapes.
        collector.clear();
        interactive.process(".list-rules");
        CHECK(any_output_contains(collector, "(¬(a p b)) => (c q d)"));

        interactive.process("(X p Y, ¬(X q Y)) => (X r Y)");
        collector.clear();
        interactive.process(".list-rules");
        CHECK(any_output_contains(collector, "¬(X q Y)"));

        // The asserted fact does not.
        collector.clear();
        interactive.process("A p B");
        CHECK(answers_contain(collector, "a p b"));

        collector.clear();
        interactive.process(".node a p b");
        CHECK(any_output_contains(collector, "Representation: a p b"));
        CHECK_FALSE(any_output_contains(collector, "Representation: ¬"));
        CHECK_FALSE(any_output_contains(collector, "Negated by a rule"));

        collector.clear();
        interactive.process(".explain (a p b)");
        CHECK(any_output_contains(collector, "a p b  [axiom]"));
        CHECK_FALSE(any_output_contains(collector, "negated by a rule"));

        // Outside a condition slot, the negated condition is the fact it is,
        // and that line re-enters as the same node.
        collector.clear();
        interactive.process(".node (a p b) ~ negation");
        CHECK(any_output_contains(collector, "Representation: (a p b) ~ negation"));

        // The premise a NAF condition failed to find is still printed
        // negated -- there it IS the statement being made.
        interactive.process("u p v");
        interactive.run(true, false, false);
        collector.clear();
        interactive.process(".explain (u r v)");
        CHECK(any_output_contains(collector, "¬(u q v)")); });
}

TEST_CASE("display: the negated condition of a rule a statement mentions prints as the fact it is")
{
    // A rule that a plain statement mentions reads `¬` in its condition,
    // and there `¬(P)` and the fact form re-enter as the same node. A rule
    // that a typed rule holds as an argument accepts solely the fact form,
    // and the printer is unable to distinguish between the two locations,
    // so wherever a statement stands above the rule, its condition prints
    // as the fact it is: the echo of the statement, and every answer naming
    // it, re-enters as the identical node.
    run_both_modes([](auto& collector, auto& interactive)
                   {
        collector.clear();
        interactive.process("bob says (((a p b) ~ negation) => (c q d))");
        const std::string echo = normalize(last_out_text(collector));
        CHECK(echo.find("¬") == std::string::npos);

        const std::size_t before = node_count(collector, interactive);
        CHECK_NOTHROW(interactive.process(echo));
        CHECK(node_count(collector, interactive) == before);

        // A member of the mentioned rule's condition set, too. (Since its
        // variables are fresh with each entry, only the entry itself is
        // asked.)
        collector.clear();
        interactive.process("bob says ((X go Y, ((X p b) ~ negation)) => (X ok Y))");
        const std::string member_echo = normalize(last_out_text(collector));
        CHECK(member_echo.find("¬") == std::string::npos);
        CHECK_NOTHROW(interactive.process(member_echo));

        // When only rules stand above it, `¬` is accepted and printed.
        collector.clear();
        interactive.process("(G is g) => (¬(X p G) => (X q G))");
        CHECK(any_output_contains(collector, "¬(X p G)")); });
}

// A query consisting of a single negation prints its condition exactly as
// entered, appearing both in the echo and in the answer: "¬(X p b)", which
// re-enters as the identical query. The fact form "(X p b) ~ negation" would
// also re-enter as the same query, yet the reader typed "¬" and would be
// presented with an alternative notation for that single condition.
TEST_CASE("display: a negation typed as a query echoes and answers as it was typed")
{
    run_both_modes([](auto& collector, auto& interactive)
                   {
        collector.clear();
        interactive.process("¬(X p b)");
        CHECK(any_output_starts_with(collector, "¬(X p b)"));
        const std::vector<std::string> answers = collect_answers(collector);
        REQUIRE(answers == std::vector<std::string>{"¬(X p b)"});

        collector.clear();
        interactive.process(answers.front());
        CHECK(any_output_starts_with(collector, "¬(X p b)"));
        CHECK(collect_answers(collector) == answers); });
}

namespace
{
    // The initial line printed by a statement: its echo.
    std::string echo_of(const zelph::io::OutputCollector& collector)
    {
        for (const auto& event : collector.events())
            if (event.channel == zelph::io::OutputChannel::Out && !event.text.empty()) return normalize(event.text);
        return {};
    }

    // The conditions within a comma-separated list, sorted. A list prints its
    // conditions following the order of their nodes, and the variables in a
    // query are fresh for each line, thus the order does not constitute part
    // of what a line says.
    std::vector<std::string> conditions_of(const std::string& line)
    {
        std::vector<std::string> conditions;
        int                      depth = 0;
        std::size_t              start = 0;
        for (std::size_t i = 0; i < line.size(); ++i)
        {
            if (line[i] == '(' || line[i] == '{') ++depth;
            if (line[i] == ')' || line[i] == '}') --depth;
            if (line[i] == ',' && depth == 0 && line.compare(i, 2, ", ") == 0)
            {
                conditions.push_back(line.substr(start, i - start));
                start = i + 2;
            }
        }
        conditions.push_back(line.substr(start));
        std::sort(conditions.begin(), conditions.end());
        return conditions;
    }
}

// A `=>` that has a set as its outcome requests what implications are
// present, a query, and its literal is constructed during the rule's build,
// forming the rule's own collection, which a rule outputs using the
// collection marker: "(X p Y) => {(X q Y)}" echoed "(X p Y) => @{(X q Y)}".
// Inside a rule's text the two literals remain identical, so either spelling
// reads back as this query; the query prints the brace it was written with,
// just like every other query does. A set located within a rule's
// consequence keeps the marker that the rule prints.
TEST_CASE("display: a question about implications echoes its set literal with the brace")
{
    run_both_modes([](auto& collector, auto& interactive)
                   {
        std::string line;
        std::string echo;
        SUBCASE("typed on its own line")
        {
            line = "(X p Y) => {(X q Y)}";
            echo = "(X p Y) => {(X q Y)}";
        }
        SUBCASE("held by a statement")
        {
            line = "x says ((X p Y) => {(X q Y)})";
            echo = "x says ((X p Y) => {(X q Y)})";
        }
        SUBCASE("a set inside a rule's consequence")
        {
            line = "(X p Y) => (X s {(X q Y)})";
            echo = "(X p Y) => (X s @{(X q Y)})";
        }

        collector.clear();
        interactive.process(line);
        CHECK(echo_of(collector) == echo); });
}

// A query containing multiple conditions printed its condition list as a set
// in both the echo and every answer: "{(X ~ interval) (¬(X before B))}",
// which reads back as a set literal -- data -- and is refused for the
// negation among its members. It prints as the comma list it was written as:
// lacking the outer parentheses of a rule's list, which would make the line
// into a term awaiting the rest of its statement, and with each condition
// expressed exactly as it would be written on an individual line.
TEST_CASE("display: a query with several conditions echoes and answers as a comma list")
{
    run_both_modes([](auto& collector, auto& interactive)
                   {
        process_lines(interactive, "c ~ interval\nd ~ interval\nc before e");

        collector.clear();
        interactive.process("X ~ interval, ¬(X before B)");
        const std::string echo = echo_of(collector);
        CHECK(conditions_of(echo) == std::vector<std::string>{"X ~ interval", "¬(X before B)"});
        const std::vector<std::string> answers = collect_answers(collector);
        REQUIRE(answers.size() == 1);
        CHECK(conditions_of(answers.front()) == std::vector<std::string>{"d ~ interval", "¬(d before B)"});

        // The echo is the same query.
        collector.clear();
        interactive.process(echo);
        CHECK(conditions_of(echo_of(collector)) == conditions_of(echo));
        const std::vector<std::string> again = collect_answers(collector);
        REQUIRE(again.size() == 1);
        CHECK(conditions_of(again.front()) == conditions_of(answers.front())); });
}

// An answer constitutes an instance of the condition list, and when typed
// back, it conveys the same meaning as any line of that shape. Without a
// condition operator, it becomes a ground comma list, asserting each of its
// members and echoing as the same list. A negation does not bind any
// variable, thus an answer can retain one: that line then functions as a
// query again and answers with itself. Ground, the answer is a statement that
// asserts, and a condition operator holds no significance in that context.
TEST_CASE("display: an answer with several conditions re-enters as the line it reads as")
{
    SUBCASE("without an operator it asserts its members")
    {
        std::string answer;
        {
            zelph::io::OutputCollector  collector;
            zelph::console::Interactive interactive(collector.sink());
            process_lines(interactive, "c ~ interval\nc before e");
            collector.clear();
            interactive.process("X before e, X ~ interval");
            const std::vector<std::string> answers = collect_answers(collector);
            REQUIRE(answers.size() == 1);
            answer = answers.front();
        }
        CHECK(conditions_of(answer) == std::vector<std::string>{"c before e", "c ~ interval"});

        zelph::io::OutputCollector  collector;
        zelph::console::Interactive interactive(collector.sink());
        interactive.process(answer);
        CHECK(conditions_of(echo_of(collector)) == conditions_of(answer));

        collector.clear();
        interactive.process("X before e");
        CHECK(collect_answers(collector) == std::vector<std::string>{"c before e"});
        collector.clear();
        interactive.process("X ~ interval");
        CHECK(collect_answers(collector) == std::vector<std::string>{"c ~ interval"});
    }

    SUBCASE("a negation that keeps a variable makes it a query again")
    {
        zelph::io::OutputCollector  collector;
        zelph::console::Interactive interactive(collector.sink());
        process_lines(interactive, "c ~ interval\nd ~ interval\nc before e");
        collector.clear();
        interactive.process("X ~ interval, ¬(X before B)");
        const std::vector<std::string> answers = collect_answers(collector);
        REQUIRE(answers.size() == 1);

        collector.clear();
        interactive.process(answers.front());
        const std::vector<std::string> again = collect_answers(collector);
        REQUIRE(again.size() == 1);
        CHECK(conditions_of(again.front()) == conditions_of(answers.front()));
    }

    SUBCASE("a ground negation is refused, and nothing is asserted")
    {
        zelph::io::OutputCollector  collector;
        zelph::console::Interactive interactive(collector.sink());
        process_lines(interactive, "c ~ interval\nd ~ interval\nc before e");
        collector.clear();
        interactive.process("X ~ interval, ¬(X before e)");
        const std::vector<std::string> answers = collect_answers(collector);
        REQUIRE(answers.size() == 1);
        CHECK(conditions_of(answers.front()) == std::vector<std::string>{"d ~ interval", "¬(d before e)"});

        const std::size_t before = node_count(collector, interactive);
        CHECK_THROWS_WITH(interactive.process(answers.front()), doctest::Contains("has no meaning in a statement that asserts"));
        CHECK(node_count(collector, interactive) == before);
    }
}

// The path and the neural condition are facts, `((S p O) closure mode)` and
// `((P) nn net)`, and they printed as those facts wherever they were located:
// within the echo of a rule, within `.list-rules`, within the echo and the
// answers of a query -- a notation that nobody types -- in the places that
// hold conditions. A condition prints there as it is typed, and likewise
// within `.node` and inside a statement that refers to the rule; a
// deduction's premises keep the fact, which names what a firing found.
TEST_CASE("display: a path condition prints as it is typed wherever a condition stands")
{
    run_both_modes([](auto& collector, auto& interactive)
                   {
        process_lines(interactive, "a r b\nb r c\nk q k\nt go k");

        SUBCASE("the condition of a rule, and a member of its condition list")
        {
            const std::vector<std::string> typed = {"(a r⁺ c) => (u v w)",
                                                    "(¬(a r∗ c)) => (u v w2)",
                                                    "(:q⁺ k) => (u v w3)",
                                                    "((X go Y), ¬(Y q∗ X)) => (X ok Y)"};
            for (const std::string& rule : typed)
            {
                CAPTURE(rule);
                collector.clear();
                interactive.process(rule);
                CHECK(echo_of(collector).find("closure") == std::string::npos);
            }

            collector.clear();
            interactive.process(".list-rules");
            CHECK(any_output_contains(collector, "(a r⁺ c) => (u v w)"));
            CHECK(any_output_contains(collector, "(¬(a r∗ c)) => (u v w2)"));
            CHECK(any_output_contains(collector, "(:q⁺ k) => (u v w3)"));
            CHECK(any_output_contains(collector, "¬(Y q∗ X)"));
            CHECK_FALSE(any_output_contains(collector, "closure"));

            // Every line listed is the rule that it lists.
            std::vector<std::string> listed;
            for (const auto& event : collector.events())
                if (event.text.find("=>") != std::string::npos) listed.push_back(normalize(event.text));
            REQUIRE(listed.size() == typed.size());
            const std::size_t before = node_count(collector, interactive);
            for (const std::string& rule : listed)
                interactive.process(rule);
            CHECK(node_count(collector, interactive) == before);
        }

        SUBCASE("a query's echo and its answers")
        {
            collector.clear();
            interactive.process("a r⁺ X");
            CHECK(echo_of(collector) == "a r⁺ X");
            std::vector<std::string> answers = collect_answers(collector);
            std::sort(answers.begin(), answers.end());
            CHECK(answers == std::vector<std::string>{"a r⁺ b", "a r⁺ c"});

            // The self-path prints in the same form as the self-fact does.
            collector.clear();
            interactive.process("k q∗ X");
            CHECK(collect_answers(collector) == std::vector<std::string>{":q∗ k"});

            collector.clear();
            interactive.process("X r⁺ Y, Y r c");
            CHECK(conditions_of(echo_of(collector)) == std::vector<std::string>{"X r⁺ Y", "Y r c"});
            REQUIRE(collect_answers(collector).size() == 1);
            CHECK(conditions_of(collect_answers(collector).front()) == std::vector<std::string>{"a r⁺ b", "b r c"});
        }

        SUBCASE("an answer that is a ground path is refused when typed back")
        {
            // It is read as a statement that asserts, and reachability is
            // walked, not asserted.
            const std::size_t before = node_count(collector, interactive);
            CHECK_THROWS_WITH(interactive.process("a r⁺ c"), doctest::Contains("condition operators"));
            CHECK_THROWS_WITH(interactive.process("a r⁺ b, b r c"), doctest::Contains("condition operator"));
            CHECK(node_count(collector, interactive) == before);
        }

        SUBCASE("the fact as a premise, the condition where it is not one")
        {
            // This case pinned the spelling of the fact in all three locations,
            // using the name "the fact where it is not a condition". In
            // `.node`, and within a statement that refers to a rule, that
            // spelling names `closure` and `one-or-more` in the current
            // language; outside the zelph language, the printed line re-entered
            // as a different statement. There, the condition now appears
            // exactly as it is typed.
            // A deduction identifies the facts its firing uncovered.
            interactive.process(".deductions all");
            collector.clear();
            interactive.process("(a r⁺ c) => (u v w)");
            CHECK(any_output_contains(collector, "(u v w) ⇐ ((a r c) closure one-or-more)"));

            collector.clear();
            interactive.process(".node (a r c) closure one-or-more");
            CHECK(any_output_contains(collector, "Representation: a r⁺ c"));

            collector.clear();
            interactive.process("bob says (((a r c) closure one-or-more) => (u v w))");
            CHECK(echo_of(collector) == "bob says ((a r⁺ c) => (u v w))");

            // The echo is the identical statement.
            collector.clear();
            interactive.process("bob says X");
            REQUIRE(collect_answers(collector).size() == 1);
            interactive.process("bob says ((a r⁺ c) => (u v w))");
            collector.clear();
            interactive.process("bob says X");
            CHECK(collect_answers(collector).size() == 1);
        }
        SUBCASE("a contradiction's premises name the fact, as a deduction's do")
        {
            // Pinned together with the modification mentioned earlier, which
            // prints the condition exactly as typed in all locations except
            // within the premises: the `!` line is the other place that names
            // the facts a firing found.
            collector.clear();
            interactive.process("(a r⁺ c) => !");
            CHECK(any_output_contains(collector, "! ⇐ ((a r c) closure one-or-more)"));
        } });
}

// `.node` printed a path or a neural condition as the fact it is,
// `(a r c) closure one-or-more`, and took that spelling back as its argument.
// It now prints the condition exactly as it is typed, `a r⁺ c`, and the
// argument provided to `.node`, `.mermaid`, and `.explain` is read as a pattern
// by the parser, which refused both operators just as it does within a
// statement that asserts: the command was unable to locate the node
// corresponding to what it had printed.
TEST_CASE("display: .node finds a path or a neural condition under the spelling it prints")
{
    for (const std::string lang : {"zelph", "en"})
    {
        CAPTURE(lang);
        zelph::io::OutputCollector  collector;
        zelph::console::Interactive interactive(collector.sink());
        interactive.process(".lang " + lang);
        interactive.process("(X p b, a r⁺ c) => (X ok b)");
        interactive.process("(X p b, ≈gnet(a relG b)) => (X ok b)");
        const std::size_t before = node_count(collector, interactive);

        for (const std::string printed : {"a r⁺ c", "≈gnet(a relG b)"})
        {
            CAPTURE(printed);
            collector.clear();
            CHECK_NOTHROW(interactive.process(".node " + printed));
            CHECK(any_output_contains(collector, "Representation: " + printed));
        }

        // A pattern names a node; it does not create it.
        CHECK_THROWS_WITH(interactive.process(".node a r⁺ d"), doctest::Contains("denoting an existing node"));
        CHECK_THROWS_WITH(interactive.process(".node ≈gnet(a relG d)"), doctest::Contains("denoting an existing node"));

        // The removal commands read their pattern in the same way, and the
        // condition they now find matches no fact, which they say.
        CHECK_THROWS_WITH(interactive.process(".prune-facts a r⁺ c"), doctest::Contains("matches no fact"));
        CHECK_THROWS_WITH(interactive.process(".prune-nodes ≈gnet(a relG b)"), doctest::Contains("matches no fact"));
        CHECK(node_count(collector, interactive) == before);
    }
}

// The syntactic sugar appears in the output for the nodes whose names in the
// zelph language are `closure` and `nn`. In a different language, the
// explicit spelling `((X p Y) nn net)` names a node of that language,
// interpreted by the parser (denotes_zelph_name) as a standard predicate --
// and the printer, which generated both forms identically, caused the rule
// for the neural condition to re-enter as the alternative one.
TEST_CASE("display: a condition operator prints by the node it is, in every language")
{
    for (const char* lang : {"en", "wikidata"})
    {
        CAPTURE(lang);
        zelph::io::OutputCollector  collector;
        zelph::console::Interactive interactive(collector.sink());
        interactive.process(std::string(".lang ") + lang);
        process_lines(interactive, R"(≈net(X p Y) => (X q Y)
(X p⁺ Y) => (X q2 Y)
((X p Y) nn net) => (X r Y)
((X p Y) closure one-or-more) => (X s Y))");

        const auto listing = [&]
        {
            collector.clear();
            interactive.process(".list-rules");
            std::vector<std::string> rules;
            for (const auto& event : collector.events())
                if (event.text.find("=>") != std::string::npos) rules.push_back(normalize(event.text));
            std::sort(rules.begin(), rules.end());
            return rules;
        };
        const std::vector<std::string> rules = listing();
        CHECK(rules == std::vector<std::string>{"((X p Y) closure one-or-more) => (X s Y)", "((X p Y) nn net) => (X r Y)", "(X p⁺ Y) => (X q2 Y)", "≈net(X p Y) => (X q Y)"});

        // Every line is the rule it lists, in the language it was typed in.
        for (const std::string& rule : rules)
            interactive.process(rule);
        CHECK(listing() == rules);
    }

    // In the zelph language, the explicit spelling is the operator.
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    collector.clear();
    interactive.process("((X p Y) nn net) => (X r Y)");
    CHECK(echo_of(collector) == "≈net(X p Y) => (X r Y)");
    collector.clear();
    interactive.process("((X p Y) closure one-or-more) => (X s Y)");
    CHECK(echo_of(collector) == "(X p⁺ Y) => (X s Y)");
}

// .mermaid took a single name or ID while .node took the fact itself, so a
// figure of a derived statement needed its node ID to be looked up first.
// These pin the forms against each other; the file name in the printed link is
// what says which node the command actually resolved.
TEST_CASE("mermaid: the node is named the way .node names it")
{
    run_both_modes([](auto& collector, auto& interactive)
                   {
        interactive.process("a rel b");
        interactive.run(true, false, false);

        SUBCASE("a bare name")
        {
            collector.clear();
            interactive.process(".mermaid a");
            CHECK(any_output_contains(collector, "Mermaid HTML"));
            CHECK(any_output_contains(collector, "/a.html"));
        }

        // The check above reads "/a.html" and therefore says nothing on a
        // platform whose separator is a backslash -- which is where the
        // printed link was not a URL at all. This holds the shape instead
        // of the substring, so both mean the same thing everywhere.
        SUBCASE("the link is a file URL, not a native path")
        {
            collector.clear();
            interactive.process(".mermaid a");

            std::string link;
            for (const auto& event : collector.events())
            {
                if (event.text.find("Mermaid HTML") != std::string::npos) link = event.text;
            }
            REQUIRE_FALSE(link.empty());
            CHECK(link.find("file:///") != std::string::npos);
            CHECK(link.find('\\') == std::string::npos);
        }

        SUBCASE("the link names the absolute temp directory")
        {
            collector.clear();
            interactive.process(".mermaid a");

            std::string link;
            for (const auto& event : collector.events())
            {
                if (event.text.find("Mermaid HTML") != std::string::npos) link = event.text;
            }
            REQUIRE_FALSE(link.empty());
            const std::string dir = std::filesystem::absolute(std::filesystem::temp_directory_path()).generic_string();
            CHECK(link.find(dir) != std::string::npos);
        }
        // The file takes its name from the fact as it PRINTS. The
        // guillemets that mark a name within a rendering are meant
        // for the output stage, which strips them from all printed content;
        // the file name kept them -- `«a» «rel» «b».html`, a name no one
        // would manually enter and not the .node representation shown next
        // to the link.
        SUBCASE("the fact itself, as it prints")
        {
            collector.clear();
            interactive.process(".mermaid a rel b");
            CHECK(any_output_contains(collector, "/a rel b.html"));
            CHECK_FALSE(any_event_contains(collector, "«"));
        }
        SUBCASE("the same fact in parentheses")
        {
            collector.clear();
            interactive.process(".mermaid (a rel b)");
            CHECK(any_output_contains(collector, "/a rel b.html"));
            CHECK_FALSE(any_event_contains(collector, "«"));
        }
        SUBCASE("no argument at all takes the node from the last output")
        {
            // Asserting a fresh fact moves the last output on, which is what
            // makes the no-argument form worth having and worth pinning.
            interactive.process("c rel d");
            collector.clear();
            interactive.process(".mermaid");
            CHECK(any_output_contains(collector, "/c rel d.html"));
            CHECK_FALSE(any_event_contains(collector, "«"));
        }
        SUBCASE(".node names the file after the representation it prints")
        {
            // The identical link, written by .node, for a fact comprising
            // multiple objects. The order of the objects is determined by
            // the renderer's logic, hence the file name is compared
            // against the representation line, rather than a spelling of
            // the fact.
            interactive.process("alice parent_of bob charlie");
            collector.clear();
            interactive.process(".node alice parent_of bob charlie");

            std::string printed;
            for (const auto& event : collector.events())
                printed += event.text + "\n";
            const std::string label = "Representation: ";
            const std::size_t at    = printed.find(label);
            REQUIRE(at != std::string::npos);
            const std::string representation =
                printed.substr(at + label.size(), printed.find('\n', at) - at - label.size());
            CHECK(representation.starts_with("alice parent_of "));
            CHECK(printed.find("/" + representation + ".html") != std::string::npos);
            CHECK(printed.find("«") == std::string::npos);
        }
        SUBCASE("a node's own name is the file name unchanged")
        {
            // Only the rendering carries the marks. A NAME containing
            // guillemets -- French Wikidata labels feature these --
            // would be read as marked if it underwent identical
            // unmarking, and the file would be called `_Le Monde_.html`.
            interactive.process("x rel y");
            interactive.process(".name x \"«Le Monde»\"");
            collector.clear();
            interactive.process(".mermaid \"«Le Monde»\"");
            CHECK(any_output_contains(collector, "/«Le Monde».html"));
        }
        SUBCASE("a name outside ASCII names the page that is written")
        {
            // A name is encoded in UTF-8. On Windows, a path built from a
            // narrow string interprets its contents using the ANSI code
            // page, causing a page whose name lies outside ASCII to be
            // stored under a different name than the one the link
            // displayed, resulting in the link pointing nowhere. The page
            // is looked up here under the UTF-8 name.
            interactive.process("Zürich rel b");
            collector.clear();
            interactive.process(".mermaid Zürich");
            CHECK(any_output_contains(collector, "/Zürich.html"));

            const std::filesystem::path page = std::filesystem::temp_directory_path() / std::filesystem::path(u8"Zürich.html");
            CHECK(std::filesystem::exists(page));
            std::filesystem::remove(page);
        }
        SUBCASE("a rendering too long for a file name is shortened and the file is written")
        {
            // On Linux and macOS, a file name stores no more than 255
            // bytes, and a rendering exceeding that length was never
            // written while its link was displayed. When a label uses three
            // bytes per character, a cut at a set number of bytes would fall
            // within a character.
            std::string label = "a";
            for (int i = 0; i < 90; ++i)
                label += "数";
            interactive.process(label + " rel b");
            collector.clear();
            interactive.process(".node " + label + " rel b");

            std::string printed;
            for (const auto& event : collector.events())
                printed += event.text + "\n";
            const auto line_after = [&printed](const std::string& label_text)
            {
                const std::size_t at = printed.find(label_text);
                REQUIRE(at != std::string::npos);
                return printed.substr(at + label_text.size(), printed.find('\n', at) - at - label_text.size());
            };
            const std::string id             = line_after("Node ID: ");
            const std::string representation = line_after("Representation: ");
            REQUIRE((representation + ".html").size() > 255);

            const std::size_t end = printed.find(".html");
            REQUIRE(end != std::string::npos);
            const std::size_t start     = printed.rfind('/', end) + 1;
            const std::string file_name = printed.substr(start, end + 5 - start);
            CHECK(file_name.size() <= 255);

            const std::string suffix = " (ID " + id + ").html";
            REQUIRE(file_name.ends_with(suffix));
            const std::string cut = file_name.substr(0, file_name.size() - suffix.size());
            CHECK(representation.starts_with(cut));
            CHECK((static_cast<unsigned char>(representation[cut.size()]) & 0xC0) != 0x80);

            const std::filesystem::path page = std::filesystem::temp_directory_path() / std::filesystem::path(std::u8string(file_name.begin(), file_name.end()));
            CHECK(std::filesystem::exists(page));
            std::filesystem::remove(page);
        }
        SUBCASE("a name nothing answers to is refused")
        {
            CHECK_THROWS_AS(interactive.process(".mermaid nosuchnode"), std::runtime_error);
        } });
}

// A page that could not be written was bypassed silently, yet its link still
// appeared in the output. A directory located in the position where the page
// ought to reside halts every user across all platforms -- in contrast to
// permissions, which fail to block root, or a missing temporary directory,
// which causes failure before any page is written.
TEST_CASE("mermaid: a page that cannot be written is reported instead of linked")
{
    const std::filesystem::path blocker = std::filesystem::temp_directory_path() / "zelph_test_unwritable_page.html";
    std::filesystem::remove_all(blocker);
    REQUIRE(std::filesystem::create_directory(blocker));

    run_both_modes([](auto& collector, auto& interactive)
                   {
        interactive.process("zelph_test_unwritable_page rel b");
        interactive.run(true, false, false);

        SUBCASE(".mermaid fails instead of printing a link")
        {
            collector.clear();
            CHECK_THROWS_WITH_AS(interactive.process(".mermaid zelph_test_unwritable_page"),
                                 doctest::Contains("Cannot write the Mermaid page"),
                                 std::runtime_error);
            CHECK_FALSE(any_event_contains(collector, "file://"));
        }
        // The .list, .out, and .in commands display numerous nodes in
        // this way, so a single page that cannot be written must not
        // cost the rest of the listing.
        SUBCASE(".node says so where the link would stand and shows the rest")
        {
            collector.clear();
            interactive.process(".node zelph_test_unwritable_page");
            CHECK(any_output_contains(collector, "Mermaid HTML: not written -- Cannot write the Mermaid page"));
            CHECK_FALSE(any_event_contains(collector, "file://"));
            CHECK(last_out_text(collector) == "------------------------");
        } });

    std::filesystem::remove_all(blocker);
}

// The ambiguity introduced by a second command with trailing counts, and the
// reason the resolution lives in the shared helper: a numeral at the end is
// a count only where dropping it still leaves something that denotes a node.
TEST_CASE("mermaid: a trailing numeral is a count only when the head already denotes a node")
{
    run_both_modes([](auto& collector, auto& interactive)
                   {
        interactive.process("a rel b");
        interactive.run(true, false, false);

        SUBCASE("one trailing numeral is the depth, not part of the fact")
        {
            collector.clear();
            interactive.process(".mermaid a rel b 2");
            CHECK(any_output_contains(collector, "/a rel b.html"));
        }
        SUBCASE("two trailing numerals are depth and neighbour cap")
        {
            collector.clear();
            interactive.process(".mermaid a rel b 2 30");
            CHECK(any_output_contains(collector, "/a rel b.html"));
        }
        SUBCASE("a numeral stays in the fact when the shorter reading denotes nothing")
        {
            // "a rel" is not a node, so nothing is peeled and the whole list is
            // read as the fact "a rel 2" -- which does not exist either, and the
            // command says so rather than silently visualising "a".
            CHECK_THROWS_AS(interactive.process(".mermaid a rel 2"), std::runtime_error);
        }
        SUBCASE("a count that is not a positive number is reported as such")
        {
            CHECK_THROWS_AS(interactive.process(".mermaid a rel b 0"), std::runtime_error);
        } });
}

TEST_CASE("display: a rule prints its conditions in the surface syntax")
{
    // The brace form is the TOPOLOGY, and re-entering it built something
    // else: "{A B}" reads as a set literal, a literal carrying variables
    // builds a COLLECTION, and a collection is not tagged `~ conjunction` --
    // so the printed form of the commonest rule shape there is came back
    // inert. It now prints as it is written.
    run_both_modes([](auto& collector, auto& interactive)
                   {
        collector.clear();
        interactive.process("(X p Y, X q Y) => (X r Y)");
        CHECK(any_output_contains(collector, "((X p Y), (X q Y)) => (X r Y)"));
        CHECK_FALSE(any_output_contains(collector, "{(X p Y) (X q Y)}"));

        // The justification keeps the brace form: a premise set is not a
        // statement being made, and nothing re-enters it.
        collector.clear();
        interactive.process("m p n");
        interactive.process("m q n");
        CHECK(any_output_contains(collector, "⇐ {(m p n) (m q n)}"));

        // The printed rule is a fixpoint of the rendering AND derives.
        collector.clear();
        interactive.process("((X s Y), (X t Y)) => (X u Y)");
        CHECK(any_output_contains(collector, "((X s Y), (X t Y)) => (X u Y)"));

        interactive.process("m s n");
        interactive.process("m t n");
        interactive.run(true, false, false);
        collector.clear();
        interactive.process("M u N");
        CHECK(answers_contain(collector, "m u n"));

        // The verbose spelling stays valid input -- with the conjunction tag
        // it is the same rule, and it prints in the surface syntax too.
        // The member ORDER follows the node ids, so the assertion asks for
        // the syntax rather than for one of the two spellings.
        collector.clear();
        interactive.process("(*{(A v B) (B v C)} ~ conjunction) => (A v C)");
        CHECK(any_output_contains(collector, "), (A v B)) => (A v C)"));
        CHECK_FALSE(any_output_contains(collector, "{(A v B)"));

        // ... and with any OTHER predicate it still builds what it says: the
        // focus operator asserts the inner fact and the set stays the rule's
        // subject, which no longer reads as a conjunction and prints as the
        // container it is.
        collector.clear();
        interactive.process("(*{(A w B) (B w C)} mypred whatever) => (A w C)");
        CHECK(any_output_contains(collector, "@{"));

        collector.clear();
        interactive.process("S mypred O");
        CHECK(any_output_contains(collector, "mypred whatever"));

        // The justification keeps the brace form whichever strategy found the
        // deduction. The premise set is handed to the renderer WITH the rule
        // that fired as its parent, which from inside the renderer looks
        // exactly like the set standing inside that rule -- so a deduction
        // found by a seeded iteration printed the rule's own surface syntax
        // for a statement nobody is making. Only the seeded path keeps the
        // rule node as the parent; the classic pass descends into the
        // conjunction and loses it, which is why the two strategies disagreed
        // on this one line.
        //
        // The CONSUMING rule is defined first, so the classic first pass
        // cannot complete the chain and the delta path is the one that does
        // (see the note at the top of test_seminaive.cpp). The producing
        // fact is entered LAST for the same reason: auto-run means every
        // line is a run of its own, so with (d k e) first the derived
        // (d h e) is already there when (e i f) arrives and the classic
        // pass gets the deduction. The member order inside the braces
        // follows the node ids, so the assertion asks for the notation
        // rather than for one of the two spellings. It stands last in this
        // test case because it creates nodes, and the ids they take decide
        // that order for the checks above.
        collector.clear();
        interactive.process("(X h Y, Y i Z) => (X j Z)");
        interactive.process("(X k Y) => (X h Y)");
        interactive.process("e i f");
        interactive.process("d k e");
        interactive.run(true, false, false);
        CHECK(any_output_contains(collector, "(d j f) ⇐ {("));
        CHECK_FALSE(any_output_contains(collector, "(d j f) ⇐ ((")); });
}

TEST_CASE("display: a comma list a statement holds prints as a comma list")
{
    // A comma list nested in a statement was rendered in the brace form of
    // a set constant, which re-enters as a set constant, another node:
    // "x says (a p b, c q d)" printed "x says {(a p b) (c q d)}". It prints
    // as the comma list it is now.
    run_both_modes([](auto& collector, auto& interactive)
                   {
        const auto answers = [&](const std::string& query)
        {
            collector.clear();
            interactive.process(query);
            return collect_answers(collector);
        };

        SUBCASE("as an object")
        {
            interactive.process("x says (a p b, c q d)");
            const std::vector<std::string> printed = answers("S says O");
            REQUIRE(printed.size() == 1);
            CHECK(printed[0].starts_with("x says (("));
            CHECK(printed[0].find(", ") != std::string::npos);
            CHECK(printed[0].find('{') == std::string::npos);

            // The printed line re-enters as a comma list, which prints the
            // same, and not as a set constant.
            interactive.process(printed[0]);
            CHECK(answers("S says O") == std::vector<std::string>{printed[0], printed[0]});
        }
        SUBCASE("holding a rule")
        {
            interactive.process("x says ((m n o) => (c q d), j r s)");
            const std::vector<std::string> printed = answers("S says O");
            REQUIRE(printed.size() == 1);
            CHECK(printed[0].find("((m n o) => (c q d))") != std::string::npos);
            CHECK(printed[0].find('{') == std::string::npos);
        }
        SUBCASE("as a member of a comma list")
        {
            collector.clear();
            interactive.process("(a p b, j r s), x q y");
            CHECK(any_output_contains(collector, "), x q y"));
            CHECK_FALSE(any_output_contains(collector, "{"));
        }
        // A set constant re-enters as itself, so it keeps its braces.
        SUBCASE("a set constant keeps its braces")
        {
            interactive.process("x says {(a p b) (c q d)}");
            const std::vector<std::string> printed = answers("S says O");
            REQUIRE(printed.size() == 1);
            CHECK(printed[0].starts_with("x says {("));
        }
        // A single-condition list prints in its explicit form, where the
        // brace builds a collection solely from a condition that holds a
        // variable. From a ground condition it builds the set constant of
        // it: "x says (*@{(a p b)} ~ conjunction)" printed as "x says (*{(a
        // p b)} ~ conjunction)", which re-entered as "x says {(a p b)}", a
        // statement concerning another node. The collection keeps its
        // marker, and the printed line re-enters as itself.
        SUBCASE("a list of one ground condition keeps the collection's marker")
        {
            interactive.process("x says (*@{(a p b)} ~ conjunction)");
            const std::vector<std::string> printed = answers("S says O");
            REQUIRE(printed.size() == 1);
            CHECK(printed[0] == "x says (*@{(a p b)} ~ conjunction)");
            interactive.process(printed[0]);
            CHECK(answers("S says O") == std::vector<std::string>{printed[0], printed[0]});
        }
        // The brace enclosing a single-condition list that holds a variable
        // builds a collection, so that list keeps the brace.
        SUBCASE("a list of one condition holding a variable keeps the brace")
        {
            collector.clear();
            interactive.process("(*{(X p Y)} ~ conjunction) says x");
            CHECK(any_output_contains(collector, "(*{(X p Y)} ~ conjunction) says x"));
            CHECK_FALSE(any_output_contains(collector, "@{"));
        }
        // The list's own tag and memberships are about the container, and
        // they print it using braces, even when an answer renders them via
        // the query's pattern and its bindings: "S ~ conjunction" answered
        // "((c q d), (a p b)) ~ conjunction", and "X in Y" answered
        // "(a p b) in ((c q d), (a p b))".
        SUBCASE("its tag in an answer keeps the braces")
        {
            interactive.process("x says (a p b, c q d)");
            const std::vector<std::string> printed = answers("S ~ conjunction");
            REQUIRE(printed.size() == 1);
            CHECK(printed[0].starts_with("{("));
            CHECK(printed[0].ends_with("} ~ conjunction"));
        }
        SUBCASE("its memberships in an answer keep the braces")
        {
            interactive.process("x says (a p b, c q d)");
            const std::vector<std::string> printed = answers("X in Y");
            REQUIRE(printed.size() == 2);
            for (const std::string& line : printed)
                CHECK(line.find(" in {(") != std::string::npos);

            // The expression "(a p b) R L" identifies the same membership
            // via a variable predicate and prints it in the same way.
            const std::vector<std::string> by_predicate = answers("(a p b) R L");
            REQUIRE(by_predicate.size() == 1);
            CHECK(by_predicate[0].find(" in {(") != std::string::npos);
        }
        SUBCASE("its tag in a derivation line keeps the braces")
        {
            process_lines(interactive, ".deductions all\nx says (a p b, c q d)\n(S ~ conjunction) => (S is list)");
            interactive.run(true, false, false);
            CHECK(any_output_contains(collector, "is list) ⇐ ({("));
            CHECK_FALSE(any_output_contains(collector, "⇐ (((")); } });
}

TEST_CASE("display: a rule's conclusion is not printed negated because a condition negates it")
{
    // When the negation appeared as a tag attached to the pattern node, a
    // rule that derives the exact pattern which one of its conditions
    // negates -- the smallest program that .strata reports as
    // non-stratifiable -- displayed its conclusion as (¬(:q A)), since the
    // rule serves as the parent for both its conclusion and that condition.
    // Attempting to input that line again resulted in failure: "¬" holds no
    // significance when used as a conclusion. The negated condition stands
    // as an independent node, and the conclusion corresponds to the pattern
    // being negated.
    run_both_modes([](auto& collector, auto& interactive)
                   {
        collector.clear();
        interactive.process("(:p A, ¬(:q A)) => (:q A)");
        CHECK(any_output_contains(collector, ") => (:q A)"));
        CHECK_FALSE(any_output_contains(collector, "=> (¬"));

        // The line that has been printed re-enters, and as the
        // identical rule: the listing continues to hold precisely
        // one.
        collector.clear();
        interactive.process(".list-rules");
        std::string printed;
        for (const auto& e : collector.events())
            if (e.text.find(") => (:q A)") != std::string::npos) printed = normalize(e.text);
        REQUIRE_FALSE(printed.empty());
        CHECK_NOTHROW(interactive.process(printed));

        collector.clear();
        interactive.process(".list-rules");
        CHECK(count_outputs_containing(collector, ") => (:q A)") == 1); });
}

TEST_CASE("display: the rule-pattern marking is never printed in place of its node")
{
    // The marking is a fact ABOUT a node, and the proxy path of the renderer
    // -- which shows an anonymous, structureless node as the concept it is an
    // instance of -- read it as such a concept. A rule then printed as
    //
    //     (a p b) => ("rule pattern")
    //
    // for a consequence that IS `c q d`: a line that denotes something else
    // than the node it came from, and one nobody can enter again.
    run_both_modes([](auto& collector, auto& interactive)
                   {
        // Using the rule as a predicate declares it a relation type, so the
        // consequence node has TWO declared relation types among its
        // neighbours and parse_relation gives up -- which is what sent the
        // node down the proxy path. The recorded triple still answers.
        interactive.process("(a p b) => (c q d)");
        collector.clear();
        interactive.process("x ((a p b) => (c q d)) y");
        CHECK_FALSE(any_output_contains(collector, "\"rule pattern\""));

        // The marking is still REPORTED, beside the term rather than inside
        // it -- the property that made removing it from the term acceptable.
        collector.clear();
        interactive.process(".node c q d");
        CHECK(any_output_contains(collector, "Representation: c q d"));
        CHECK(any_output_contains(collector, "Rule pattern (not asserted): yes"));

        collector.clear();
        interactive.process(".explain (c q d)");
        CHECK(any_output_contains(collector, "[rule pattern; not asserted]"));

        // ... and it goes when the statement becomes a claim.
        interactive.process("c q d");
        collector.clear();
        interactive.process(".node c q d");
        CHECK_FALSE(any_output_contains(collector, "Rule pattern")); });
}

// The fact of a condition operator that a query wrote remains after the
// query is answered, with nothing holding it, and the label read it as a
// statement written down without being claimed: `.node` said "Mentioned
// (not asserted)" and `.explain` "[mentioned; not asserted]" for `(x says k)
// ~ negation`, whereas its operand read as a rule pattern, as `.help .node`
// describes what a query wrote under an operator. A mention keeps its
// label.
TEST_CASE("display: the fact of a condition operator a query wrote is labelled a rule pattern")
{
    run_both_modes([](auto& collector, auto& interactive)
                   {
        interactive.process("m q n");
        std::string query;
        std::string tag;
        SUBCASE("a negation")
        {
            query = "S q O, ¬(x says k)";
            tag   = "(x says k) ~ negation";
        }
        SUBCASE("a path condition")
        {
            query = "S q O, x says⁺ k";
            tag   = "(x says k) closure one-or-more";
        }
        interactive.process(query);

        collector.clear();
        interactive.process(".node " + tag);
        CHECK(any_output_contains(collector, "Rule pattern (not asserted): yes"));
        CHECK_FALSE(any_output_contains(collector, "Mentioned"));

        collector.clear();
        interactive.process(".explain " + tag);
        CHECK(any_output_contains(collector, "[rule pattern; not asserted]"));

        interactive.process(R"(%(zelph/mention "y" "says" "k"))");
        collector.clear();
        interactive.process(".node y says k");
        CHECK(any_output_contains(collector, "Mentioned (not asserted): yes")); });
}

TEST_CASE("display: a predicate that lost its relation-type declaration stops being one")
{
    // `q ~ ->` is what marks q as a relation type, and fact-structure
    // reconstruction rejects every predicate absent from the memoized set. So
    // removing that one fact means the nodes built with q are no longer facts.
    //
    // This used to be true only after a RELOAD. The set is a cache that the
    // removal paths did not refresh, so the session went on reading q while a
    // reload of its own `.save` did not: `.list-rules` answered with the rule
    // before the round trip and "No rules found" after it -- the same network,
    // two answers. Which of the two is right is a question about meaning, and
    // the reading is that a node stops being a fact when its predicate stops
    // being a predicate. The session now says so immediately.
    //
    // What this must NOT do is substitute the rule-pattern marking for the
    // unreadable node -- the defect the neighbouring test pins. `??` is the
    // honest answer; `("rule pattern")` would be a different wrong one.
    run_both_modes([](auto& collector, auto& interactive)
                   {
        const std::filesystem::path out =
            std::filesystem::temp_directory_path() / "zelph_undeclared_roundtrip.bin";
        std::filesystem::remove(out);

        interactive.process("(a p b) => (c q d)");
        SUBCASE("the ground form") { interactive.process(".prune-facts (q ~ ->)"); }
        // The variable form eliminates what it matched via remove_doomed,
        // triggering a refresh of the relation-type set; previously, it was
        // responsible for eliminating the facts directly and had to
        // independently check whether a declaration was included among them.
        SUBCASE("the variable form") { interactive.process(".prune-facts (q ~ X)"); }
        // In the single-fact form of `.prune-nodes`, a matched relation-type
        // declaration undergoes the cascade as well, and its elimination
        // triggers a refresh of the relation-type set. Previously, the form
        // was required to verify independently whether a declaration belonged
        // to the facts it had matched.
        SUBCASE("the single-fact form of .prune-nodes") { interactive.process(".prune-nodes q ~ X"); }

        collector.clear();
        interactive.process(".list-rules");
        CHECK(any_output_contains(collector, "No rules found"));
        CHECK_FALSE(any_output_contains(collector, "\"rule pattern\""));

        collector.clear();
        interactive.process(".node c q d");
        CHECK(any_output_contains(collector, "Representation: ??"));
        CHECK_FALSE(any_output_contains(collector, "Representation: c q d"));

        // The point of the whole thing: the session and a reload of its own
        // save now agree. They did not.
        interactive.process(".save " + out.string());
        interactive.process(".new");
        interactive.process(".load " + out.string());

        collector.clear();
        interactive.process(".list-rules");
        CHECK(any_output_contains(collector, "No rules found"));

        std::filesystem::remove(out); });
}
