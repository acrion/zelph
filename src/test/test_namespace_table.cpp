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

#include <doctest/doctest.h>

#include "directory_rewrite.hpp"
#include "io/output.hpp"
#include "network/namespace_table.hpp"
#include "network/reasoning.hpp"
#include "network/zelph.hpp"
#include "string/iri.hpp"
#include "test_helpers.hpp"

#include <algorithm>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <map>
#include <numeric>
#include <regex>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

using namespace zelph::test;
using zelph::network::LocalNamePattern;
using zelph::network::NamespaceRow;
using zelph::network::NamespaceTable;
using zelph::network::Node;
using zelph::network::Zelph;

// ---------------------------------------------------------------------------
// IRIs and the namespace table: which node an IRI is. A row in the table
// maps the IRIs of a single namespace to names in a naming language when the
// rest of the IRI, its local name, matches the pattern of the row; every
// other IRI is the node named by the full IRI in the language "<iri>".
// mkdocs/docs/rdf-spec/iris.md specifies it. The cases below test the
// engine's part through its C++ interface: the pattern, the text functions
// that decide what constitutes an IRI and how one is written, the table, the
// engine's functions and guards, and the rows that a saved network records.
// ---------------------------------------------------------------------------

namespace zelph::test
{
    // The files located in older_networks/*.bin, which are compiled into
    // the test binary by embed_files.cmake.
    const std::map<std::string, std::vector<unsigned char>>& older_networks();
}

namespace
{
    namespace fs = std::filesystem;

    const std::string iri_language(zelph::string::iri_language);

    // The row that each engine holds for its own vocabulary.
    const NamespaceRow engine_row{"https://zelph.org/ns#", "zelph", "zelph:", "[A-Za-z0-9-]+"};

    const NamespaceRow example_row{"http://example.org/", "ex", "ex:", "[a-z]+"};

    const std::string conflict_note = "Note: nodes of this network were mapped through the row";

    std::string refusal_of(const std::string& pattern)
    {
        try
        {
            const LocalNamePattern compiled(pattern);
        }
        catch (const std::invalid_argument& e)
        {
            return e.what();
        }
        return {};
    }

    bool matches(const std::string& pattern, const std::string& local_name)
    {
        return LocalNamePattern(pattern).matches(local_name);
    }

    void check_refused(const std::string& pattern, const std::size_t at, const std::string& reason)
    {
        CAPTURE(pattern);
        const std::string message = refusal_of(pattern);
        CHECK(message.starts_with("\"" + pattern + "\" is not a pattern for local names: at character " + std::to_string(at) + ", "));
        CHECK(message.find(reason) != std::string::npos);
    }

    NamespaceTable table_of(const std::vector<NamespaceRow>& rows)
    {
        NamespaceTable table;
        for (const NamespaceRow& row : rows)
            table = table.with_row(NamespaceTable::make_entry(row));
        return table;
    }

    // The text formed by combining the language and the name that the table
    // maps an IRI onto, presented as a single unit, so that a failed check
    // shows both.
    std::string mapped(const NamespaceTable& table, const std::string_view iri)
    {
        std::string                   buffer;
        const NamespaceTable::Mapping mapping = table.map(iri, buffer);
        return std::string(mapping.language) + " " + std::string(mapping.name);
    }

    std::string text_of(const std::vector<NamespaceRow>& rows)
    {
        std::string text;
        for (const NamespaceRow& row : rows)
            text += row.iri_namespace + " " + row.language + " " + row.name_prefix + " " + row.pattern + "\n";
        return text;
    }

    fs::path temp_file(const std::string& name)
    {
        return fs::temp_directory_path() / ("zelph_namespace_table_" + name);
    }

    // The graph of a session whose namespace table holds the engine's row and
    // the rows a case registers, and nothing else. The cases that use it hold
    // the engine's rules for the rows it is given, and those rules are the
    // engine's own, as an engine without a session has them: a C++ program that
    // uses Zelph directly sets no preparation of the table, which a session
    // always sets (Zelph::set_namespace_preparation), and its table holds only
    // what the program registers. With the preparation switched off here, the
    // table remains in that state, and the rows of the module rdf do not stand
    // among those of the case.
    Zelph* without_preparation(const zelph::console::Interactive& interactive)
    {
        Zelph* const graph = interactive.graph();
        graph->set_namespace_preparation({});
        return graph;
    }
}

// A row accepts an IRI through its whole local name. Should a match at the
// beginning be enough, the entity row of Wikidata, whose pattern takes "Q"
// followed by a number, would also take http://www.wikidata.org/entity/Q42abc
// and assign the node the name "Q42abc" in the language wikidata, a name that
// no item possesses.
TEST_CASE("namespace table: a pattern matches the whole local name and nothing less")
{
    const LocalNamePattern letters("[a-z]+");
    CHECK(letters.matches("abc"));
    CHECK_FALSE(letters.matches("abc1"));
    CHECK_FALSE(letters.matches("1abc"));
    CHECK_FALSE(letters.matches("ab-c"));
    CHECK_FALSE(letters.matches(""));

    const LocalNamePattern word("ab");
    CHECK(word.matches("ab"));
    CHECK_FALSE(word.matches("a"));
    CHECK_FALSE(word.matches("abab"));
    CHECK_FALSE(word.matches("xab"));
}

// The rows within the rdf module describe the identifiers of Wikidata with
// classes and ranges, as exemplified by "[QPE][1-9][0-9]*": a class takes one
// of its characters, and a range includes each character from its first end
// to its last. A dot and a dollar sign, which serve as operators outside a
// class, represent the characters themselves within a class, as occurs in
// every common notation.
TEST_CASE("namespace table: a class takes single characters and ranges")
{
    const LocalNamePattern id("[QP][1-9][0-9]*");
    CHECK(id.matches("Q42"));
    CHECK(id.matches("P31"));
    CHECK(id.matches("Q1"));
    CHECK_FALSE(id.matches("Q042"));
    CHECK_FALSE(id.matches("L42"));
    CHECK_FALSE(id.matches("Q"));

    for (const char* inside : {"b", "c", "d"})
    {
        CAPTURE(inside);
        CHECK(matches("[b-d]", inside));
    }
    for (const char* outside : {"a", "e", "B", "bc"})
    {
        CAPTURE(outside);
        CHECK_FALSE(matches("[b-d]", outside));
    }

    CHECK(matches("[.$]", "."));
    CHECK(matches("[.$]", "$"));
    CHECK_FALSE(matches("[.$]", "a"));
}

// The row for statements in the rdf module takes "[A-Za-z0-9_-]+", the
// characters used by Wikibase to write a statement's id. Its hyphen is
// positioned last within the class and functions as a character of the class,
// not as the end of a range.
TEST_CASE("namespace table: a hyphen first or last in a class stands for itself")
{
    CHECK(matches("[-a]", "-"));
    CHECK(matches("[-a]", "a"));
    CHECK(matches("[a-]", "-"));
    CHECK(matches("[a-]", "a"));
    CHECK(matches("[-]", "-"));
    CHECK_FALSE(matches("[a-]", "b"));

    const LocalNamePattern statement("[A-Za-z0-9_-]+");
    CHECK(statement.matches("Q42-F078E5B3-abc_1"));
    CHECK(statement.matches("q42-f078"));
    CHECK_FALSE(statement.matches("Q42$F078"));
}

// A repetition affects the single character, class, or group immediately
// preceding it. If "*" took nothing more than "?", the entity pattern
// "[QPE][1-9][0-9]*" would refuse every id containing more than two digits.
TEST_CASE("namespace table: *, + and ? repeat the item in front of them")
{
    CHECK(matches("a*", ""));
    CHECK(matches("a*", "a"));
    CHECK(matches("a*", "aaa"));
    CHECK_FALSE(matches("a+", ""));
    CHECK(matches("a+", "a"));
    CHECK(matches("a+", "aaa"));
    CHECK(matches("a?", ""));
    CHECK(matches("a?", "a"));
    CHECK_FALSE(matches("a?", "aa"));

    CHECK(matches("ab*", "abbb"));
    CHECK_FALSE(matches("ab*", "abab"));
    CHECK(matches("[ab]+", "abba"));
    CHECK(matches("(ab)+", "abab"));
    CHECK_FALSE(matches("(ab)+", "aba"));
    CHECK(matches("(ab)?c", "c"));
    CHECK(matches("(ab)?c", "abc"));
}

// The pattern for entities in the rdf module combines both: on one side of
// "|", an item, a property, or an entity schema, and on the other, a lexeme
// along with its form or sense within a group. An alternative that took less
// than an entire side, or a group that failed to enclose it, would either
// take ids that Wikidata does not have, such as Q42-F2, or refuse L7-F2.
TEST_CASE("namespace table: an alternative takes either side, and a group encloses it")
{
    CHECK(matches("ab|cd", "ab"));
    CHECK(matches("ab|cd", "cd"));
    CHECK_FALSE(matches("ab|cd", "abd"));
    CHECK_FALSE(matches("ab|cd", "acd"));
    CHECK(matches("a(b|c)d", "abd"));
    CHECK(matches("a(b|c)d", "acd"));
    CHECK_FALSE(matches("a(b|c)d", "ab"));
    CHECK(matches("a|b|c", "c"));

    const LocalNamePattern entity("[QPE][1-9][0-9]*|L[1-9][0-9]*(-[FS][1-9][0-9]*)?");
    CHECK(entity.matches("Q42"));
    CHECK(entity.matches("E1"));
    CHECK(entity.matches("L7"));
    CHECK(entity.matches("L7-F2"));
    CHECK(entity.matches("L7-S12"));
    CHECK_FALSE(entity.matches("Q42-F2"));
    CHECK_FALSE(entity.matches("L7-F"));
    CHECK_FALSE(entity.matches("L7-X2"));
}

// A row whose pattern is empty maps only its namespace itself to its name
// prefix, and an empty alternative makes a part of a local name optional.
// Neither situation constitutes an error, and the empty local name is a text
// just like any other: it matches wherever the pattern allows it, and
// nowhere else.
TEST_CASE("namespace table: the empty pattern and an empty alternative match the empty local name")
{
    CHECK(matches("", ""));
    CHECK_FALSE(matches("", "a"));
    CHECK(matches("()", ""));
    CHECK(matches("a|", ""));
    CHECK(matches("a|", "a"));
    CHECK(matches("|a", ""));
    CHECK(matches("(|b)c", "c"));
    CHECK(matches("(|b)c", "bc"));
    CHECK_FALSE(matches("(|b)c", "b"));
}

// A pattern is compiled into a table containing 128 entries per state,
// meaning a byte beyond ASCII lacks an entry. It must end the match instead
// of indexing the table: 0xE1 represents the letter "a" incremented by 128,
// and if read as an entry, it falls within the entries of the next state,
// where "a+" accepts.
TEST_CASE("namespace table: a local name with a byte beyond ASCII matches no pattern")
{
    CHECK_FALSE(matches("a+", "\xE1"));
    CHECK_FALSE(matches("[QPE][1-9][0-9]*", "Q4\xC2\xB2"));
    CHECK_FALSE(matches("[a-z]+", "caf\xC3\xA9"));
}

// Before a registration reads the names of an entire language, it asks the
// pattern of a row whether any local name starting with a given beginning
// can match (Zelph::register_namespace). The response must be exact in both
// directions: a "no" that is incorrect allows a row to pass that moves the
// IRI of a node, and a "yes" that is incorrect causes every name of a
// language to be read in vain. It is checked here against matches() over
// every short text: a beginning survives exactly when some continuation of
// it matches.
TEST_CASE("namespace table: a pattern tells whether a local name with a given beginning can match")
{
    const LocalNamePattern entity("[QPE][1-9][0-9]*|L[1-9][0-9]*(-[FS][1-9][0-9]*)?");
    CHECK(entity.matches_beginning(""));
    CHECK(entity.matches_beginning("Q"));
    CHECK(entity.matches_beginning("Q42"));
    CHECK(entity.matches_beginning("L7-"));
    CHECK(entity.matches_beginning("L7-F"));
    CHECK_FALSE(entity.matches_beginning("statement/"));
    CHECK_FALSE(entity.matches_beginning("Q0"));
    CHECK_FALSE(entity.matches_beginning("L7-X"));
    CHECK_FALSE(entity.matches_beginning("Q4\xC3\xA4"));

    // A text that the pattern matches in its entirety is such a
    // beginning, even where nothing can follow it.
    CHECK(LocalNamePattern("abc").matches_beginning("abc"));
    CHECK_FALSE(LocalNamePattern("abc").matches_beginning("abcd"));
    CHECK(LocalNamePattern("").matches_beginning(""));
    CHECK_FALSE(LocalNamePattern("").matches_beginning("a"));

    const std::string        letters = "ab1-";
    std::vector<std::string> texts{""};
    for (std::size_t from = 0, length = 0; length < 3; ++length)
    {
        const std::size_t until = texts.size();
        for (std::size_t i = from; i < until; ++i)
            for (const char c : letters)
                texts.push_back(texts[i] + c);
        from = until;
    }

    for (const char* const pattern : {"a", "ab", "a*b", "a+b?", "(a|b1)*-", "a(b|1)+", "[ab]+1?", "(ab|a)(1|-)", "(a|)b", "a?a?a?b", "(a*)*1", "[a-b]-[1-1]*"})
    {
        CAPTURE(pattern);
        const LocalNamePattern compiled(pattern);
        for (const std::string& beginning : texts)
        {
            if (beginning.size() > 2) break;

            bool continued = false;
            for (const std::string& rest : texts)
            {
                if (rest.size() > 3) break;
                if (compiled.matches(beginning + rest))
                {
                    continued = true;
                    break;
                }
            }
            CAPTURE(beginning);
            CHECK(compiled.matches_beginning(beginning) == continued);
        }
    }
}

// Most patterns require only a few states, and none of them would show a
// fault in how a large table assigns state numbers. "The ninth character from
// the end is an a" needs a state for each combination of the last nine
// characters, exceeding 256, so a state number stored in a single byte would
// lead to another state. Every text of up to twelve characters composed of a
// and b is compared with the answer provided by the definition.
TEST_CASE("namespace table: a pattern that needs several hundred states matches like a small one")
{
    const LocalNamePattern compiled("(a|b)*a(a|b)(a|b)(a|b)(a|b)(a|b)(a|b)(a|b)(a|b)");
    REQUIRE(compiled.states() > 256);
    REQUIRE(compiled.states() <= LocalNamePattern::max_states);

    std::size_t wrong = 0;
    for (std::size_t length = 0; length <= 12; ++length)
    {
        for (std::size_t bits = 0; bits < (std::size_t{1} << length); ++bits)
        {
            std::string text;
            for (std::size_t i = 0; i < length; ++i)
                text += ((bits >> i) & 1) != 0 ? 'a' : 'b';

            const bool expected = length >= 9 && text[length - 9] == 'a';
            if (compiled.matches(text) != expected && ++wrong <= 3)
            {
                CAPTURE(text);
                CHECK(compiled.matches(text) == expected);
            }
        }
    }
    CHECK(wrong == 0);
}

// The notation constitutes a subset of ECMAScript's regular expressions, and
// within it both read an expression identically: single characters,
// character classes featuring ranges and a hyphen placed first or last, the
// three forms of repetition, groups including empty and nested ones, and
// alternatives, even empty ones. std::regex_match therefore decides for each
// expression below what the pattern must determine, and both are queried
// regarding every text of up to five characters drawn from "a", "b", "c" and
// "-", encompassing characters that an expression does not name.
TEST_CASE("namespace table: a pattern matches exactly what std::regex_match matches for the same expression")
{
    const std::vector<std::string> patterns = {
        "",
        "a",
        "ab",
        "a*",
        "a+",
        "a?",
        "ab*",
        "a*b*",
        "[ab]",
        "[a-c]+",
        "[-a]",
        "[a-]",
        "[-ab-]*",
        "(ab)*",
        "(a|b)+",
        "(a|-)?b",
        "a|b|-",
        "a|",
        "|a",
        "()",
        "(|a)b",
        "((a))",
        "(a*)*",
        "(a?b?)+",
        "(a|b)*a(a|b)",
        "-+",
        "(-a|b-)*",
        "(a+|b)*-?",
        "a(b|)c",
        "c(ab|ba)*c",
    };

    std::vector<std::string> texts{""};
    for (std::size_t first = 0, length = 1; length <= 5; ++length)
    {
        const std::size_t end = texts.size();
        for (std::size_t i = first; i < end; ++i)
            for (const char c : std::string_view("abc-"))
                texts.push_back(texts[i] + c);
        first = end;
    }

    for (const std::string& pattern : patterns)
    {
        CAPTURE(pattern);
        const LocalNamePattern compiled(pattern);
        const std::regex       oracle(pattern, std::regex::ECMAScript);

        std::size_t wrong = 0;
        for (const std::string& text : texts)
        {
            const bool expected = std::regex_match(text, oracle);
            if (compiled.matches(text) != expected && ++wrong <= 3)
            {
                CAPTURE(text);
                CHECK(compiled.matches(text) == expected);
            }
        }
        CHECK(wrong == 0);
    }
}

// A local name constitutes a portion of an IRI, so a character that no IRI
// holds can never be matched, and a pattern that names one is an error by
// its author: a backslash or a caret is typically intended to represent the
// escape or the negation of a more elaborate notation, which this one does
// not recognize. "|" serves as the alternative outside a class and is
// refused inside one. The message names the pattern and the location,
// enabling a module whose registration fails to determine which pattern to
// correct and where.
TEST_CASE("namespace table: a pattern refuses a character that no local name holds")
{
    for (const char c : std::string_view("\\^{}\"<>`"))
    {
        check_refused(std::string("a") + c, 2, std::string("\"") + c + "\" cannot stand in a local name");
        check_refused(std::string("[a") + c + "]", 3, std::string("\"") + c + "\" cannot stand in a local name");
    }
    check_refused("[a|b]", 3, "\"|\" cannot stand in a local name");
    check_refused("a b", 2, "the byte 0x20 cannot stand in a local name");
    check_refused("a\tb", 2, "the byte 0x09 cannot stand in a local name");
    check_refused("a\x01", 2, "the byte 0x01 cannot stand in a local name");
    check_refused("[\x7F]", 2, "the byte 0x7F cannot stand in a local name");
    check_refused("caf\xC3\xA9", 4, "the byte 0xC3 cannot stand in a local name");
}

// "." and "$" mean any character and the end of the text in the notations
// from which a pattern is typically copied. Read literally, ".*" would take
// dots and nothing else, so both are refused, accompanied by a hint on how
// the character itself is written.
TEST_CASE("namespace table: a pattern refuses \".\" and \"$\" outside a class")
{
    check_refused("a.b", 2, "\".\" is no operator of this notation; write [.] for the character itself");
    check_refused(".*", 1, "\".\" is no operator of this notation");
    check_refused("a$", 2, "\"$\" is no operator of this notation; write [$] for the character itself");
}

// A repetition needs the single item it repeats, and a second one
// immediately following the first ("a+?", "a*+") is a lazy or possessive
// quantifier in other notations, which this one does not recognize.
TEST_CASE("namespace table: a pattern refuses a repetition without an operand and two repetitions in a row")
{
    check_refused("*a", 1, "\"*\" repeats what stands before it, and nothing does");
    check_refused("+", 1, "\"+\" repeats what stands before it");
    check_refused("?", 1, "\"?\" repeats what stands before it");
    check_refused("(*a)", 2, "\"*\" repeats what stands before it");
    check_refused("a|*b", 3, "\"*\" repeats what stands before it");
    check_refused("a**", 3, "a second repetition follows the first one");
    check_refused("a+?", 3, "a second repetition follows the first one");
    check_refused("(ab)?*", 6, "a second repetition follows the first one");
}

// Unmatched brackets leave unspecified the author's intended meaning,
// so the pattern is refused rather than being read in one of the
// possible ways.
TEST_CASE("namespace table: a pattern refuses parentheses that do not pair up and a \"]\" without \"[\"")
{
    check_refused("(a", 1, "this \"(\" is never closed");
    check_refused("((a)", 1, "this \"(\" is never closed");
    check_refused("a)", 2, "this \")\" closes no group");
    check_refused("(a))", 4, "this \")\" closes no group");
    check_refused(")", 1, "this \")\" closes no group");
    check_refused("a]", 2, "this \"]\" closes no class");
}

// A class must be closed and must contain a character. A range that
// concludes before its start takes nothing, and a hyphen situated between
// two members that is not the middle of a range ("[a-b-c]") can be read in
// two ways.
TEST_CASE("namespace table: a pattern refuses an unclosed or empty class, a reversed range and a hyphen that is no range")
{
    check_refused("[a", 1, "this \"[\" is never closed");
    check_refused("[a-", 1, "this \"[\" is never closed");
    check_refused("[", 1, "this \"[\" is never closed");
    check_refused("[]", 1, "the class is empty");
    check_refused("[z-a]", 2, "the range z-a ends before it begins");
    check_refused("[a-b-c]", 5, "a \"-\" inside a class stands first, last, or between the two ends of a range");
}

// The length is constrained such that registering a row cannot be made to
// compile over an extended duration. A long class compiles into a small
// number of states, so the pattern consisting of 4096 characters fails
// exclusively due to its length when it fails, and the refusal says both
// the limit and the length.
TEST_CASE("namespace table: a pattern of 4096 characters is compiled, and one of 4097 is refused")
{
    CHECK(LocalNamePattern::max_length == 4096);

    const std::string inside = "[" + std::string(4094, 'a') + "]";
    REQUIRE(inside.size() == 4096);
    CHECK(refusal_of(inside).empty());
    CHECK(matches(inside, "a"));

    const std::string beyond  = "[" + std::string(4095, 'a') + "]";
    const std::string message = refusal_of(beyond);
    CHECK(message.find("at most 4096 characters") != std::string::npos);
    CHECK(message.find("this one holds 4097") != std::string::npos);
}

// The refusal of a pattern surpassing the allowed length names the pattern
// by its beginning, allowing a module that registers numerous rows to
// pinpoint which of them failed; the whole of it would bury the message. The
// beginning ends before a character: slicing within the bytes of one would
// render the message invalid UTF-8.
TEST_CASE("namespace table: the refusal of a pattern that is too long names the beginning of the pattern")
{
    const std::string beyond = "[" + std::string(4095, 'a') + "]";
    CHECK(refusal_of(beyond).starts_with("The pattern that begins with \"" + beyond.substr(0, 60) + "\" is too long for local names"));

    // "\xC3\xA9" represents a single character composed of two bytes,
    // with the second byte being the sixty-first byte in this pattern.
    const std::string split = std::string(59, 'a') + "\xC3\xA9" + std::string(4096, 'a');
    CHECK(refusal_of(split).starts_with("The pattern that begins with \"" + std::string(59, 'a') + "\" is too long for local names"));
}

// The number of states is limited to ensure the row's table remains compact:
// 1024 states, each with 128 entries of two bytes, total 256 KiB. A
// sequence of n letters needs n + 2 states, including the one that accepts
// nothing and the start.
TEST_CASE("namespace table: a pattern of 1024 states is compiled, and one of 1025 is refused")
{
    CHECK(LocalNamePattern::max_states == 1024);

    const std::string inside(1022, 'a');
    REQUIRE(refusal_of(inside).empty());
    CHECK(LocalNamePattern(inside).states() == 1024);
    CHECK(matches(inside, inside));
    CHECK_FALSE(matches(inside, inside + "a"));

    const std::string beyond(1023, 'a');
    const std::string message = refusal_of(beyond);
    CHECK(message.starts_with("\"" + beyond + "\" is too involved a pattern for local names"));
    CHECK(message.find("more than 1024 states") != std::string::npos);
}

// A scheme consists of a letter followed by letters, digits, "+", "-" and ".",
// as specified in RFC 3986. The grammar relies on it immediately after
// every "<", and its response determines whether "<1:a>" is interpreted as an
// IRI or as a compact list of characters.
TEST_CASE("namespace table: iri_scheme_length counts a scheme and its colon")
{
    using zelph::string::iri_scheme_length;
    CHECK(iri_scheme_length("http://example.org/a") == 5);
    CHECK(iri_scheme_length("a:") == 2);
    CHECK(iri_scheme_length("A:b") == 2);
    CHECK(iri_scheme_length("a+b-c.9:x") == 8);
    CHECK(iri_scheme_length("urn:isbn:0451450523") == 4);
    CHECK(iri_scheme_length("wd:Q42") == 3);
    for (const char* none : {"", ":x", "1a:b", "+a:b", "a_b:c", "a b:c", "a/b:c", "http", "\xC3\xA9:x"})
    {
        CAPTURE(none);
        CHECK(iri_scheme_length(none) == 0);
    }
}

// The name of a node in the IRI language must be expressible within angle
// brackets and capable of being read back, so it has to be an IRI as
// Turtle's IRIREF admits one: no character up to U+0020 and none of the
// nine that IRIREF excludes. "!", positioned directly above the blank, and
// U+007F are admitted, as IRIREF admits them.
TEST_CASE("namespace table: is_absolute_iri refuses each character that Turtle's IRIREF excludes")
{
    using zelph::string::is_absolute_iri;
    CHECK(is_absolute_iri("http://example.org/a"));
    CHECK(is_absolute_iri("a:"));
    CHECK(is_absolute_iri("urn:x-y:z!$&'()*+,;=~%41"));
    CHECK(is_absolute_iri("http://example.org/caf\xC3\xA9"));
    CHECK(is_absolute_iri("http://example.org/\xF0\x9F\x98\x80"));
    CHECK(is_absolute_iri("http://example.org/\x7F"));
    CHECK_FALSE(is_absolute_iri("example.org/a"));
    CHECK_FALSE(is_absolute_iri(""));

    for (int c = 0; c <= 0x20; ++c)
    {
        std::string iri = "http://example.org/a";
        iri += static_cast<char>(c);
        iri += "b";
        CAPTURE(c);
        CHECK_FALSE(is_absolute_iri(iri));
    }
    for (const char c : std::string_view("<>\"{}|^`\\"))
    {
        CAPTURE(c);
        CHECK_FALSE(is_absolute_iri(std::string("http://example.org/a") + c + "b"));
    }
}

// A name is encoded in bytes, and an IRI that fails to be valid UTF-8 cannot be
// expressed in Turtle or compared as characters. A surrogate encoded in UTF-8
// (U+D800 to U+DFFF represented in three bytes) is not a character either; the
// code points adjacent to that range and the last one are.
TEST_CASE("namespace table: is_absolute_iri refuses a text that is not valid UTF-8, also an encoded surrogate")
{
    using zelph::string::is_absolute_iri;
    for (const char* invalid : {"http://e.org/\xC3",
                                "http://e.org/\xC3(",
                                "http://e.org/\x80",
                                "http://e.org/\xC0\xAF",
                                "http://e.org/\xE0\x80\xAF",
                                "http://e.org/\xF4\x90\x80\x80",
                                "http://e.org/\xF5\x80\x80\x80",
                                "http://e.org/\xFF",
                                "http://e.org/\xED\xA0\x80",
                                "http://e.org/\xED\xBF\xBF"})
    {
        CAPTURE(invalid);
        CHECK_FALSE(is_absolute_iri(invalid));
    }
    CHECK(is_absolute_iri("http://e.org/\xED\x9F\xBF"));
    CHECK(is_absolute_iri("http://e.org/\xEE\x80\x80"));
    CHECK(is_absolute_iri("http://e.org/\xF4\x8F\xBF\xBF"));
}

// The grammar and the scanners positioned before it concur on the location
// of an IRI via this single function: a scheme behind "<", no blank,
// extending to the first ">". Within the span, a quote, a parenthesis, or a
// second "<" counts as a character of the IRI and opens nothing, and whether
// the text constitutes a valid IRI is asked afterwards, so that "<a:<b>" is
// refused as an IRI rather than being read as something different.
TEST_CASE("namespace table: iri_span_length is the IRI that a script writes between angle brackets")
{
    using zelph::string::iri_span_length;
    CHECK(iri_span_length("<http://example.org/a>", 0) == 22);
    CHECK(iri_span_length("x <a:b> y", 2) == 5);
    CHECK(iri_span_length("<wd:Q42>", 0) == 8);
    CHECK(iri_span_length("<a:>", 0) == 4);
    CHECK(iri_span_length("<a:b>c>", 0) == 5);
    CHECK(iri_span_length("<a:\"b>", 0) == 6);
    CHECK(iri_span_length("<a:(b>", 0) == 6);
    CHECK(iri_span_length("<a:<b>", 0) == 6);
}

// Every text other than an IRI between angle brackets is a list, as in a
// script that writes no IRI: a list of nodes with blanks, a compact list of
// characters lacking a scheme, a list of digits. Treated as an IRI, each of
// these would make a working script fail.
TEST_CASE("namespace table: iri_span_length finds no IRI in angle brackets that a script reads otherwise")
{
    using zelph::string::iri_span_length;
    for (const char* text : {"<foo>",
                             "<a b>",
                             "<a b c>",
                             "<1:a>",
                             "<:a>",
                             "<\"v\"@en>",
                             "<12>",
                             "<http://example.org/a",
                             "<http://example.org/a b>",
                             "<a:b\tc>",
                             "<a:b\rc>",
                             "<a:b\nc>",
                             "< a:b>",
                             "a:b>",
                             ""})
    {
        CAPTURE(text);
        CHECK(iri_span_length(text, 0) == 0);
    }
    CHECK(iri_span_length("x<a:b>", 0) == 0);
    CHECK(iri_span_length("<a:b>", 5) == 0);
    CHECK(iri_span_length("<a:b>", 99) == 0);
}

// Turtle's IRIREF recognizes two escapes and no others, and a script writes
// an IRI in the manner Turtle does. The decoded character becomes part of
// the IRI, whereas a percent escape remains part of the IRI as it is written
// and stays.
TEST_CASE("namespace table: read_iri_reference decodes the two escapes and keeps every other character")
{
    using zelph::string::read_iri_reference;
    CHECK(read_iri_reference("http://example.org/a") == "http://example.org/a");
    CHECK(read_iri_reference("http://example.org/\\u0041") == "http://example.org/A");
    CHECK(read_iri_reference("http://example.org/\\u00e9\\u00E9") == "http://example.org/\xC3\xA9\xC3\xA9");
    CHECK(read_iri_reference("http://example.org/\\U0001F600") == "http://example.org/\xF0\x9F\x98\x80");
    CHECK(read_iri_reference("http://example.org/\\U0010FFFF") == "http://example.org/\xF4\x8F\xBF\xBF");
    CHECK(read_iri_reference("http://example.org/caf\xC3\xA9") == "http://example.org/caf\xC3\xA9");
    CHECK(read_iri_reference("http://example.org/%41") == "http://example.org/%41");
}

// A line that writes an IRI incorrectly constitutes an error that names what
// was written, not a list or a name: each refusal below carries the text
// enclosed in brackets. An escape that decodes to a character that an IRI
// cannot hold, or to no character whatsoever, is refused just as that character
// would be. A scheme is read exactly as written, so an escape cannot make one.
TEST_CASE("namespace table: read_iri_reference refuses a text that is no IRI, and the message names the text")
{
    const auto check_refused_iri = [](const std::string& text, const std::string& reason)
    {
        CAPTURE(text);
        std::string message;
        try
        {
            zelph::string::read_iri_reference(text);
        }
        catch (const std::runtime_error& e)
        {
            message = e.what();
        }
        CHECK(message.starts_with("\"<" + text + ">\" is not an IRI: "));
        CHECK(message.find(reason) != std::string::npos);
    };

    check_refused_iri("example.org/a", "it does not begin with a scheme and a colon");
    check_refused_iri("\\u0068ttp://example.org/a", "it does not begin with a scheme and a colon");
    check_refused_iri("a:b\\n", "the only escapes of an IRI are");
    check_refused_iri("a:b\\", "the only escapes of an IRI are");
    check_refused_iri("a:\\u004", "the escape \"\\u004\" lacks hexadecimal digits");
    check_refused_iri("a:\\U0001F60", "lacks hexadecimal digits");
    check_refused_iri("a:\\u00G1", "the escape \"\\u00G1\" holds a character that is no hexadecimal digit");
    check_refused_iri("a:\\uD800", "the escape \"\\uD800\" names no character");
    check_refused_iri("a:\\U0000DFFF", "names no character");
    check_refused_iri("a:\\U00110000", "names no character");
    check_refused_iri("a:\\u0020", "names U+0020, which cannot stand in an IRI");
    check_refused_iri("a:\\u003E", "names \">\", which cannot stand in an IRI");
    check_refused_iri("a:\\u0000", "names U+0000, which cannot stand in an IRI");
    check_refused_iri("a:b<c", "\"<\" cannot stand in an IRI");
    check_refused_iri("a:b c", "U+0020 cannot stand in an IRI");
    check_refused_iri("a:b\xC3", "it is not valid UTF-8");
    check_refused_iri("a:\xED\xA0\x80", "it is not valid UTF-8");
}

// `.prefix` declares only what Turtle's PN_PREFIX admits, ensuring that a
// declared prefix can be expressed within a Turtle document as well. It
// begins with a letter, never with "_" or a digit, may hold dots inside, and
// does not end with one.
TEST_CASE("namespace table: is_prefix_name is Turtle's PN_PREFIX")
{
    using zelph::string::is_prefix_name;
    for (const char* prefix : {"ex", "rdf", "a.b", "a-b", "a_b", "a1", "\xC3\xA9t\xC3\xA9", "a\xC2\xB7"
                                                                                            "b"})
    {
        CAPTURE(prefix);
        CHECK(is_prefix_name(prefix));
    }
    for (const char* other : {"", "_a", "1a", "-a", ".a", "a.", "a:b", "a b", "a/b", "\xC2\xB7"
                                                                                     "a",
                              "a\xC3"})
    {
        CAPTURE(other);
        CHECK_FALSE(is_prefix_name(other));
    }
}

// What comes after a prefix in force must be a local name as Turtle writes
// it; any other form constitutes an error that names the token. Unlike a
// prefix, a local name may begin with a digit, as in ex:42, may begin with
// ":" and hold it inside, and keeps a percent escape exactly as written.
// Turtle's backslash escapes are not included in this: a token containing one
// is refused.
TEST_CASE("namespace table: is_local_name is Turtle's PN_LOCAL without backslash escapes")
{
    using zelph::string::is_local_name;
    for (const char* local : {"",
                              "a",
                              "Q42",
                              "42",
                              "1a",
                              "_a",
                              ":",
                              ":a",
                              "a:",
                              "a:b",
                              "a.b",
                              "a..b",
                              "a-b",
                              "%41",
                              "a%2fb",
                              "\xC3\xA9",
                              "a\xC2\xB7"
                              "b"})
    {
        CAPTURE(local);
        CHECK(is_local_name(local));
    }
    for (const char* other : {".",
                              "a.",
                              ".a",
                              "-a",
                              "\xC2\xB7"
                              "a",
                              "a/b",
                              "a#b",
                              "a~b",
                              "a b",
                              "a\\-b",
                              "%",
                              "%4",
                              "a%4",
                              "a%G1",
                              "a%41.",
                              "a*",
                              "a\xC3"})
    {
        CAPTURE(other);
        CHECK_FALSE(is_local_name(other));
    }
}

// A node of the IRI language whose IRI lies within the namespaces of rdf,
// rdfs, and xsd prints using the predeclared prefix, as a Turtle writer would
// print it, wherever the token reads back as the identical IRI.
TEST_CASE("namespace table: iri_reference writes rdf:, rdfs: and xsd: where the local name reads back")
{
    using zelph::string::iri_reference;
    CHECK(iri_reference("http://www.w3.org/1999/02/22-rdf-syntax-ns#type") == "rdf:type");
    CHECK(iri_reference("http://www.w3.org/1999/02/22-rdf-syntax-ns#_1") == "rdf:_1");
    CHECK(iri_reference("http://www.w3.org/2000/01/rdf-schema#label") == "rdfs:label");
    CHECK(iri_reference("http://www.w3.org/2001/XMLSchema#integer") == "xsd:integer");
}

// Every other IRI prints enclosed in angle brackets: one outside the three
// namespaces, one whose local name is empty or none that Turtle writes, and
// one whose local name ends with a path marker, as "rdf:type" followed by the
// marker would be interpreted as a path traversal over rdf:type. The prefix
// "zelph:" never prints such a name: what it produces corresponds to the
// engine's vocabulary, and an IRI from that namespace is in the IRI language
// only when the engine's row refuses the local name.
TEST_CASE("namespace table: iri_reference writes angle brackets for every other IRI")
{
    using zelph::string::iri_reference;
    CHECK(iri_reference("http://example.org/a") == "<http://example.org/a>");
    CHECK(iri_reference("http://www.w3.org/2001/XMLSchema#") == "<http://www.w3.org/2001/XMLSchema#>");
    CHECK(iri_reference("http://www.w3.org/2001/XMLSchema#a/b") == "<http://www.w3.org/2001/XMLSchema#a/b>");
    CHECK(iri_reference("http://www.w3.org/2001/XMLSchema#a.") == "<http://www.w3.org/2001/XMLSchema#a.>");
    CHECK(iri_reference("http://www.w3.org/1999/02/22-rdf-syntax-ns#type\xE2\x81\xBA") == "<http://www.w3.org/1999/02/22-rdf-syntax-ns#type\xE2\x81\xBA>");
    CHECK(iri_reference("http://www.w3.org/2000/01/rdf-schema#sub\xE2\x88\x97") == "<http://www.w3.org/2000/01/rdf-schema#sub\xE2\x88\x97>");
    CHECK(iri_reference("https://zelph.org/ns#lt") == "<https://zelph.org/ns#lt>");
    CHECK(iri_reference("https://zelph.org/ns#a_b") == "<https://zelph.org/ns#a_b>");
}

// The second and third step of the mapping: a local name that the row accepts
// gives the name prefix combined with the local name, in the language of the
// row, and an IRI that no row takes is its own name in the IRI language.
TEST_CASE("namespace table: an IRI whose local name the row accepts is named by name prefix and local name")
{
    const NamespaceTable table = table_of({example_row, {"http://example.org/bare/", "ex", "", "[a-z]+"}});
    CHECK(mapped(table, "http://example.org/alice") == "ex ex:alice");
    CHECK(mapped(table, "http://example.org/bare/bob") == "ex bob");
    CHECK(mapped(table, "http://example.org/Alice") == "<iri> http://example.org/Alice");
    CHECK(mapped(table, "http://other.org/alice") == "<iri> http://other.org/alice");

    std::string buffer;
    CHECK(table.map("http://example.org/alice", buffer).row == table.find("http://example.org/"));
    CHECK(table.map("http://other.org/alice", buffer).row == NamespaceTable::no_row);
}

// The first step: among the rows whose namespace begins the IRI, the
// longest determines the outcome, regardless of the sequence in which the
// rows were registered. The table keeps its rows in the order of their bytes
// and performs searches accordingly, so the rows below are added in each of
// their 720 arrangements: namespaces nested within one another, one that does
// not end with "/", two that share their beginning without one containing the
// other ("http://e.org/a/" and "http://e.org/ab/"), and IRIs that terminate
// before a longer namespace or lie before, between, and after all of them.
TEST_CASE("namespace table: the row with the longest namespace maps an IRI, in whatever order the rows were added")
{
    const std::vector<NamespaceRow> rows = {
        {"http://e.org/", "x", "e:", "[a-z/]+"},
        {"http://e.org/a/", "x", "a:", "[a-z/]+"},
        {"http://e.org/a/b/", "x", "b:", "[a-z/]+"},
        {"http://e.org/a/c", "x", "c:", "[a-z/]+"},
        {"http://e.org/ab/", "x", "ab:", "[a-z/]+"},
        {"http://f.org/", "x", "f:", "[a-z/]+"},
    };
    const std::vector<std::pair<std::string, std::string>> expected = {
        {"http://e.org/x", "x e:x"},
        {"http://e.org/a/x", "x a:x"},
        {"http://e.org/a/b/x", "x b:x"},
        {"http://e.org/a/cx", "x c:x"},
        {"http://e.org/a/bx", "x a:bx"},
        {"http://e.org/a/b", "x a:b"},
        {"http://e.org/ab/x", "x ab:x"},
        {"http://e.org/ab", "x e:ab"},
        {"http://e.org/b/x", "x e:b/x"},
        {"http://f.org/x", "x f:x"},
        {"http://g.org/x", "<iri> http://g.org/x"},
        {"http://d.org/x", "<iri> http://d.org/x"},
        {"http://e.org", "<iri> http://e.org"},
    };

    std::vector<NamespaceTable::Entry> entries;
    for (const NamespaceRow& row : rows)
        entries.push_back(NamespaceTable::make_entry(row));

    std::vector<std::size_t> order(rows.size());
    std::iota(order.begin(), order.end(), std::size_t{0});
    std::size_t orders = 0;
    std::size_t wrong  = 0;
    do
    {
        NamespaceTable table;
        std::string    order_text;
        for (const std::size_t index : order)
        {
            table = table.with_row(entries[index]);
            order_text += std::to_string(index);
        }
        for (const auto& [iri, name] : expected)
        {
            if (mapped(table, iri) != name && ++wrong <= 3)
            {
                CAPTURE(order_text);
                CAPTURE(iri);
                CHECK(mapped(table, iri) == name);
            }
        }
        ++orders;
    } while (std::next_permutation(order.begin(), order.end()));
    CHECK(orders == 720);
    CHECK(wrong == 0);
}

// The row possessing the longest namespace makes the determination
// independently. If it refuses the local name, a shorter namespace whose
// pattern could otherwise take the rest does not intervene, and the IRI is
// named within the IRI language: http://e.org/n/abc does not become the name
// "e:n/abc" because the row for http://e.org/n/ takes only digits.
TEST_CASE("namespace table: a row that refuses the local name leaves the IRI to the IRI language, not to a shorter namespace")
{
    const NamespaceTable table = table_of({{"http://e.org/", "x", "e:", "[a-z/]+"}, {"http://e.org/n/", "x", "n:", "[0-9]+"}});
    CHECK(mapped(table, "http://e.org/n/42") == "x n:42");
    CHECK(mapped(table, "http://e.org/n/abc") == "<iri> http://e.org/n/abc");
    CHECK(mapped(table, "http://e.org/abc") == "x e:abc");
}

// A name cannot be empty. A row lacking a name prefix whose pattern takes the
// empty local name would result in the namespace itself having an empty name,
// so that IRI stays in the IRI language; with a name prefix, the same local
// name gives the prefix as the name.
TEST_CASE("namespace table: a name that would be empty is the IRI in the IRI language")
{
    const NamespaceTable bare = table_of({{"http://e.org/", "x", "", "[a-z]*"}});
    CHECK(mapped(bare, "http://e.org/") == "<iri> http://e.org/");
    CHECK(mapped(bare, "http://e.org/a") == "x a");

    const NamespaceTable prefixed = table_of({{"http://e.org/", "x", "e:", "[a-z]*"}});
    CHECK(mapped(prefixed, "http://e.org/") == "x e:");
}

// find is what a registration asks to determine if a namespace already has
// a row. It answers the row corresponding precisely to that namespace: an IRI
// located within a namespace, or the beginning of one, has no row of its own.
TEST_CASE("namespace table: find answers the row of exactly the namespace it is given")
{
    const NamespaceTable table = table_of({{"http://e.org/", "x", "", "[a-z]+"}, {"http://e.org/a/", "x", "", "[a-z]+"}, {"http://f.org/", "x", "", "[a-z]+"}});
    for (const char* iri_namespace : {"http://e.org/", "http://e.org/a/", "http://f.org/"})
    {
        CAPTURE(iri_namespace);
        const std::size_t at = table.find(iri_namespace);
        REQUIRE(at != NamespaceTable::no_row);
        CHECK(table.rows()[at].row.iri_namespace == iri_namespace);
    }
    for (const char* other : {"http://e.org/a", "http://e.org/a/b", "http://e.org", "http://g.org/", ""})
    {
        CAPTURE(other);
        CHECK(table.find(other) == NamespaceTable::no_row);
    }
    CHECK(NamespaceTable().find("http://e.org/") == NamespaceTable::no_row);
}

// A table remains unaltered once it is built: a reader on a different
// thread maps through the table it took while a row is being registered.
// with_row therefore makes a new table, in which a row for a namespace
// that already has one takes its place, and the table it was made from
// keeps its rows.
TEST_CASE("namespace table: with_row puts a row in the place of the row of its namespace and leaves its source unchanged")
{
    const NamespaceTable first  = table_of({{"http://e.org/", "x", "e:", "[a-z]+"}});
    const NamespaceTable second = first.with_row(NamespaceTable::make_entry({"http://e.org/", "y", "y:", "[a-z]+"}));
    REQUIRE(second.rows().size() == 1);
    CHECK(second.rows().front().row.language == "y");
    CHECK(mapped(second, "http://e.org/a") == "y y:a");
    CHECK(first.rows().size() == 1);
    CHECK(mapped(first, "http://e.org/a") == "x e:a");

    const NamespaceTable third = second.with_row(NamespaceTable::make_entry({"http://f.org/", "x", "f:", "[a-z]+"}));
    CHECK(third.rows().size() == 2);
    CHECK(second.rows().size() == 1);
    CHECK(mapped(second, "http://f.org/a") == "<iri> http://f.org/a");
}

// A row maps IRIs starting with its namespace to names in its language.
// A namespace that is not an absolute IRI would take IRIs that cannot exist,
// a row needs a language to name within, and the IRI language contains IRIs
// but holds no names of a row. A zero byte would cut the language or the name
// prefix short in the layers between a script and the graph. Each of these is
// refused before the row exists, with a message that says what is wrong.
TEST_CASE("namespace table: make_entry refuses a row that cannot be registered")
{
    const auto check_refused_row = [](const NamespaceRow& row, const std::string& reason)
    {
        CAPTURE(row.iri_namespace);
        CAPTURE(row.language);
        CAPTURE(row.name_prefix);
        CAPTURE(row.pattern);
        std::string message;
        try
        {
            NamespaceTable::make_entry(row);
        }
        catch (const std::invalid_argument& e)
        {
            message = e.what();
        }
        CHECK(message.find(reason) != std::string::npos);
    };

    check_refused_row({"example.org/", "x", "", "[a-z]+"}, "\"example.org/\" is not a namespace");
    check_refused_row({"", "x", "", "[a-z]+"}, "\"\" is not a namespace");
    check_refused_row({"http://e.org/a b/", "x", "", "[a-z]+"}, "\"http://e.org/a b/\" is not a namespace");
    check_refused_row({"http://e.org/", "", "", "[a-z]+"}, "needs the naming language");
    check_refused_row({"http://e.org/", iri_language, "", "[a-z]+"}, "cannot form its names in \"<iri>\"");
    check_refused_row({"http://e.org/", std::string("x\0y", 3), "", "[a-z]+"}, "The language of a row of the namespace table cannot hold a zero byte");
    check_refused_row({"http://e.org/", "x", std::string("e\0", 2), "[a-z]+"}, "The name prefix of a row of the namespace table cannot hold a zero byte");
    check_refused_row({"http://e.org/", "x", "", "[a-z"}, "\"[a-z\" is not a pattern for local names");

    CHECK_NOTHROW(NamespaceTable::make_entry({"http://e.org/", "x", "", ""}));
}

// An IRI that no row maps is the node named by the IRI in the IRI
// language, in every session language, and asking again answers that node
// without creating any new one: an IRI node possesses no id class of its own,
// and its identity is defined by its name.
TEST_CASE("namespace table: iri() names an IRI without a row by the full IRI in the IRI language, once")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    Zelph* const                graph = interactive.graph();

    const auto before = graph->count();
    const Node alice  = graph->iri("http://example.org/alice");
    CHECK(graph->count() == before + 1);
    CHECK(Zelph::node_kind(alice) == Zelph::NodeKind::named);
    CHECK(graph->get_name(alice, iri_language) == "http://example.org/alice");
    CHECK(graph->get_name(alice, "zelph").empty());

    CHECK(graph->iri("http://example.org/alice") == alice);
    CHECK(graph->find_iri("http://example.org/alice") == alice);
    CHECK(graph->count() == before + 1);

    graph->set_lang("en");
    CHECK(graph->iri("http://example.org/alice") == alice);
    CHECK(graph->iri("http://example.org/Alice") != alice);
    CHECK(graph->iri("http://example.org/alice/") != alice);
}

// Through a row, the IRI is the node that carries the mapped name in the
// row's language: the node that a script or the JSON import of Wikidata made
// by that name beforehand, or a new one that is found by the name
// afterwards.
TEST_CASE("namespace table: iri() maps an IRI through a row onto the node named so in the row's language")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    Zelph* const                graph = interactive.graph();
    graph->register_namespace(example_row);

    const Node bob = graph->node("ex:bob", "ex");
    CHECK(graph->iri("http://example.org/bob") == bob);

    const Node alice = graph->iri("http://example.org/alice");
    CHECK(graph->get_name(alice, "ex") == "ex:alice");
    CHECK(graph->get_name(alice, iri_language).empty());
    CHECK(graph->iri("http://example.org/alice") == alice);
    CHECK(graph->node("ex:alice", "ex") == alice);

    const Zelph::IriName name = graph->map_iri("http://example.org/alice");
    CHECK(name.language == "ex");
    CHECK(name.name == "ex:alice");
    CHECK(name.through_row);
}

// An IRI never arrives at a core node. When a row gives a name that spells
// one, the IRI stays in the IRI language, and the engine states this in
// every location that inquires about the destination of an IRI: map_iri,
// the name in the IRI language that iri() gives, and iri_of, which
// must locate that name once more.
TEST_CASE("namespace table: an IRI whose name would spell a core node is named in the IRI language")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    Zelph* const                graph = interactive.graph();
    graph->register_namespace({"http://example.org/", "x", "", "[a-z!=~]+"});

    for (const std::string spelling : {"in", "cons", "nil", "~", "!=", "!", "conjunction", "negation"})
    {
        const std::string iri = "http://example.org/" + spelling;
        CAPTURE(iri);
        const Node core = graph->get_core_node(spelling);
        REQUIRE(core != 0);

        const Zelph::IriName name = graph->map_iri(iri);
        CHECK_FALSE(name.through_row);
        CHECK(name.language == iri_language);
        CHECK(name.name == iri);

        const Node node = graph->iri(iri);
        CHECK(node != core);
        CHECK(graph->get_name(node, iri_language) == iri);
        CHECK(graph->iri_of(node) == iri);
    }
    CHECK(graph->map_iri("http://example.org/inn").through_row);
}

// A core node can hold a name within a row's language: the script that
// brings Wikidata's properties into a session names "~" P31 in the
// language wikidata. The IRI of that property remains distinct from the
// core node, whose meaning is intrinsic to the engine; it is the IRI node,
// identical across every call and every lookup.
TEST_CASE("namespace table: an IRI never answers a core node that carries its name in the row's language")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    Zelph* const                graph = interactive.graph();
    interactive.process(".name ~ wikidata P31");
    graph->register_namespace({"http://www.wikidata.org/prop/direct/", "wikidata", "", "P[1-9][0-9]*"});
    REQUIRE(graph->get_node("P31", "wikidata") == graph->core.IsA);

    const std::string iri  = "http://www.wikidata.org/prop/direct/P31";
    const Node        node = graph->iri(iri);
    CHECK(node != graph->core.IsA);
    CHECK(graph->get_name(node, iri_language) == iri);
    CHECK(graph->iri(iri) == node);
    CHECK(graph->find_iri(iri) == node);

    CHECK(graph->get_name(graph->iri("http://www.wikidata.org/prop/direct/P279"), "wikidata") == "P279");

    // map_iri answers where iri() goes, and the guard of the IRI language
    // adheres to it: the name that iri() assigned to this node is a name a
    // node can possess. If the table alone were asked, both would say that
    // the row maps the IRI onto P31, and `.name x <iri>` with this IRI
    // would be rejected for a name that the engine itself had just
    // assigned.
    CHECK_FALSE(graph->map_iri(iri).through_row);
    CHECK(graph->map_iri(iri).language == iri_language);
    CHECK(graph->map_iri(iri).name == iri);
    CHECK_NOTHROW(graph->check_iri_name(iri, 0));
    CHECK(graph->map_iri("http://www.wikidata.org/prop/direct/P279").through_row);
}

// iri() makes the node associated with an IRI from a text, so it refuses a
// text that is not an absolute IRI, issuing a message that names it, and
// creates nothing for it. find_iri merely examines, and for such a text
// it finds no node.
TEST_CASE("namespace table: iri() refuses a text that is no absolute IRI, and find_iri answers 0 for it")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    Zelph* const                graph = interactive.graph();

    const auto before = graph->count();
    for (const std::string text : {"", "alice", "example.org/a", "1:a", "http://example.org/a b", "http://example.org/<a>"})
    {
        CAPTURE(text);
        CHECK_THROWS_WITH_AS(graph->iri(text), doctest::Contains(("\"" + text + "\" is not an absolute IRI").c_str()), std::invalid_argument);
        CHECK(graph->find_iri(text) == 0);
    }
    CHECK(graph->count() == before);
}

// A lookup and the inquiry into where an IRI goes are made during a session
// that prints, reads commands, and checks names, and none of these
// operations may add a node.
TEST_CASE("namespace table: find_iri and map_iri create nothing")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    Zelph* const                graph = interactive.graph();
    graph->register_namespace(example_row);

    const auto before = graph->count();
    CHECK(graph->find_iri("http://example.org/alice") == 0);
    CHECK(graph->find_iri("http://other.org/alice") == 0);
    CHECK(graph->map_iri("http://example.org/alice").through_row);
    CHECK_FALSE(graph->map_iri("http://other.org/alice").through_row);
    CHECK(graph->count() == before);
    CHECK(graph->get_node("ex:alice", "ex") == 0);
}

// The prefix "zelph:" is predeclared, meaning its row cannot wait for a
// module: <https://zelph.org/ns#lt> and zelph:lt are the node named
// zelph:lt in the language zelph from the outset and across every session
// language. Its pattern takes letters, digits, and "-", and nothing beyond
// that.
TEST_CASE("namespace table: the engine's own row is there without any registration")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    Zelph* const                graph = interactive.graph();

    CHECK(text_of(graph->namespace_rows()) == text_of({engine_row}));

    const Node lt = graph->iri("https://zelph.org/ns#lt");
    CHECK(graph->get_name(lt, "zelph") == "zelph:lt");
    CHECK(graph->get_name(lt, iri_language).empty());
    graph->set_lang("en");
    CHECK(graph->iri("https://zelph.org/ns#lt") == lt);
    CHECK(graph->get_node("zelph:lt", "zelph") == lt);

    CHECK(graph->map_iri("https://zelph.org/ns#a_b").language == iri_language);
    CHECK(graph->map_iri("https://zelph.org/ns#").language == iri_language);
}

// The prefix "zelph:" of the language zelph belongs to the engine. A name
// under it that a script introduced would be taken as the engine's own as
// soon as a later engine gives that name a meaning: a rule over
// `zelph:lexical` written today would create the node that names the
// engine's condition tomorrow. Such a name therefore comes into existence
// solely where the engine knows it, on every path that creates a node or
// gives a name, and each refusal indicates to whom the prefix belongs.
TEST_CASE("namespace table: a name under the engine's prefix comes into existence only where the engine knows it")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    Zelph* const                graph = interactive.graph();

    const std::string refusal = "\"zelph:foo\" names nothing of the engine's vocabulary: in the language \"zelph\" the prefix \"zelph:\" belongs to the engine, and no script, module or "
                                "program introduces a name of its own under it.";
    const Node        x       = graph->node("x", "zelph");
    const auto        nodes   = graph->count();

    // Whether the subcase leaves the number of nodes as it found it. Two
    // of them intentionally create nodes, in a different language.
    bool creates_nothing = true;

    SUBCASE("node() creates none")
    {
        CHECK_THROWS_WITH_AS(graph->node("zelph:foo", "zelph"), refusal.c_str(), std::runtime_error);
        graph->set_lang("zelph");
        CHECK_THROWS_WITH_AS(graph->node("zelph:foo"), refusal.c_str(), std::runtime_error);
        CHECK(graph->get_node("zelph:foo", "zelph") == 0);
    }

    SUBCASE("set_name and a label give none")
    {
        CHECK_THROWS_WITH_AS(graph->set_name(x, "zelph:foo", "zelph", true), refusal.c_str(), std::runtime_error);
        CHECK_THROWS_WITH_AS(graph->set_name(x, "zelph:foo", "zelph", false), refusal.c_str(), std::runtime_error);
        CHECK_THROWS_WITH_AS(graph->assign_label_ranked(x, "zelph:foo", "zelph"), refusal.c_str(), std::runtime_error);
        CHECK(graph->get_name(x, "zelph") == "x");
    }

    SUBCASE("set_name from the session language gives none, in either of its two names")
    {
        graph->set_lang("en");
        graph->node("x", "en");
        const auto with_en = graph->count();
        CHECK_THROWS_WITH_AS(graph->set_name("x", "zelph:foo", "zelph"), refusal.c_str(), std::runtime_error);
        CHECK_THROWS_WITH_AS(graph->set_name("fresh", "zelph:foo", "zelph"), refusal.c_str(), std::runtime_error);
        CHECK(graph->get_node("fresh", "en") == 0);

        graph->set_lang("zelph");
        CHECK_THROWS_WITH_AS(graph->set_name("zelph:foo", "foo", "en"), refusal.c_str(), std::runtime_error);
        CHECK(graph->get_node("foo", "en") == 0);
        CHECK(graph->count() == with_en);
        creates_nothing = false;
    }

    SUBCASE("the same spelling is an ordinary name in every other language")
    {
        const Node english = graph->node("zelph:foo", "en");
        CHECK(graph->get_name(english, "en") == "zelph:foo");
        CHECK_NOTHROW(graph->set_name(x, "zelph:bar", "en", false));
        CHECK(graph->get_name(x, "en") == "zelph:bar");
        creates_nothing = false;
    }

    if (creates_nothing) CHECK(graph->count() == nodes);
}

// The six comparisons are the names beneath the prefix the engine knows,
// and each is created by its name and by its IRI alike, as the single node
// the engine reads.
TEST_CASE("namespace table: each name of the engine's vocabulary under its prefix is created by its name and by its IRI")
{
    for (const char* const local : {"lt", "le", "gt", "ge", "eq", "ne"})
    {
        CAPTURE(local);
        zelph::io::OutputCollector  collector;
        zelph::console::Interactive interactive(collector.sink());
        Zelph* const                graph = interactive.graph();

        SUBCASE("by its IRI first")
        {
            const Node node = graph->iri(std::string("https://zelph.org/ns#") + local);
            CHECK(graph->get_name(node, "zelph") == std::string("zelph:") + local);
            CHECK(graph->node(std::string("zelph:") + local, "zelph") == node);
        }

        SUBCASE("by its name first")
        {
            const Node node = graph->node(std::string("zelph:") + local, "zelph");
            CHECK(graph->iri(std::string("https://zelph.org/ns#") + local) == node);
        }
    }
}

// An IRI belonging to the engine's namespace is either a name within the
// engine's vocabulary or nothing at all. When the engine's row takes the
// local name, the IRI would transform into a name under the prefix; when
// the row does not take it, the IRI would become its own name in the IRI
// language, yet still constitute a node in the engine's namespace. Neither
// is created, and neither may be given as a name in the IRI language. A
// lookup refuses nothing: it returns the answer that the graph holds no
// such node.
TEST_CASE("namespace table: an IRI of the engine's namespace that is no name of its vocabulary is refused")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    Zelph* const                graph = interactive.graph();
    const Node                  x     = graph->node("x", "zelph");
    const auto                  nodes = graph->count();

    for (const char* const iri : {"https://zelph.org/ns#foo", "https://zelph.org/ns#lexical", "https://zelph.org/ns#closure", "https://zelph.org/ns#a_b", "https://zelph.org/ns#", "https://zelph.org/ns#lt/x"})
    {
        CAPTURE(iri);
        CHECK_THROWS_WITH_AS(graph->iri(iri),
                             (std::string("<") + iri
                              + "> names nothing of the engine's vocabulary: the namespace <https://zelph.org/ns#> and its prefix \"zelph:\" belong to the engine, and no script, "
                                "module or program introduces a name of its own there.")
                                 .c_str(),
                             std::runtime_error);
        CHECK(graph->find_iri(iri) == 0);
    }

    // The two that the engine's row does not take would be names in the
    // IRI language, and that language refuses them as well.
    for (const char* const iri : {"https://zelph.org/ns#a_b", "https://zelph.org/ns#"})
    {
        CAPTURE(iri);
        REQUIRE_FALSE(graph->map_iri(iri).through_row);
        const std::string refusal = "the namespace <https://zelph.org/ns#> and its prefix \"zelph:\" belong to the engine";
        CHECK_THROWS_WITH(graph->node(iri, iri_language), doctest::Contains(refusal.c_str()));
        CHECK_THROWS_WITH(graph->set_name(x, iri, iri_language, false), doctest::Contains(refusal.c_str()));
    }

    CHECK(graph->count() == nodes);
    CHECK(graph->recorded_namespace_rows().empty());
}

// A network saved by an engine that did not reserve the prefix may hold a
// node named under it: the file older_networks/engine_prefix_names.bin was
// written by the engine in its prior state, before IRI nodes, from the
// single line `x zelph:foo y`, when `zelph:foo` functioned as a name just
// like any other. Such a node remains accessible, by its name, by the
// token, and by its IRI, and a statement can still be composed using it. It
// keeps the name it bears, and the name is assigned to no other node.
TEST_CASE("namespace table: a node that a loaded network names under the engine's prefix is found")
{
    const auto& networks = zelph::test::older_networks();
    const auto  network  = networks.find("engine_prefix_names");
    REQUIRE(network != networks.end());

    const fs::path file = temp_file("engine_prefix_names.bin");
    {
        std::ofstream out(file, std::ios::binary | std::ios::trunc);
        out.write(reinterpret_cast<const char*>(network->second.data()), static_cast<std::streamsize>(network->second.size()));
    }

    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    interactive.process(".load \"" + file.string() + "\"");
    fs::remove(file);
    Zelph* const graph = interactive.graph();

    const Node foo = graph->get_node("zelph:foo", "zelph");
    REQUIRE(foo != 0);
    const auto nodes = graph->count();

    CHECK(graph->node("zelph:foo", "zelph") == foo);
    CHECK(graph->find_iri("https://zelph.org/ns#foo") == foo);
    CHECK(graph->iri("https://zelph.org/ns#foo") == foo);
    CHECK(graph->iri_of(foo) == "https://zelph.org/ns#foo");
    CHECK(graph->count() == nodes);

    collector.clear();
    interactive.process("X zelph:foo Y");
    CHECK(collect_answers(collector) == std::vector<std::string>{"x zelph:foo y"});
    CHECK_NOTHROW(interactive.process("w zelph:foo y"));
    CHECK(graph->check_fact(graph->get_node("w", "zelph"), foo, {graph->get_node("y", "zelph")}).is_known());

    CHECK_NOTHROW(graph->set_name(foo, "zelph:foo", "zelph", true));
    CHECK_THROWS_WITH(graph->set_name(graph->get_node("w", "zelph"), "zelph:foo", "zelph", true), doctest::Contains("the prefix \"zelph:\" belongs to the engine"));
    CHECK(graph->get_node("zelph:foo", "zelph") == foo);

    // No additional name under the prefix emerges within that network.
    CHECK_THROWS_WITH(interactive.process("x zelph:bar y"), doctest::Contains("<https://zelph.org/ns#bar> names nothing of the engine's vocabulary"));
    CHECK(graph->recorded_namespace_rows().empty());
}

// iri_of is the reverse of iri(), so every IRI it returns must point back to
// the node, regardless of whether the node received it via a row, through
// the engine's row, or as its name in the IRI language because no row
// applied or the row refused the local name.
TEST_CASE("namespace table: iri_of answers an IRI that iri() maps back onto the node")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    Zelph* const                graph = interactive.graph();
    graph->register_namespace(example_row);
    graph->register_namespace({"http://example.org/n/", "ex", "n", "[0-9]+"});

    for (const char* iri : {"http://example.org/alice",
                            "http://example.org/n/42",
                            "http://example.org/n/x",
                            "http://example.org/Alice",
                            "http://other.org/a",
                            "https://zelph.org/ns#lt"})
    {
        CAPTURE(iri);
        const Node node = graph->iri(iri);
        CHECK(graph->iri_of(node) == iri);
        CHECK(graph->iri(graph->iri_of(node)) == node);
    }
}

// When a core node carries the name that a row assigns to an IRI, iri()
// names the IRI in the IRI language instead. That name constitutes the IRI
// of its node: iri() answers the node for it, so iri_of must provide the
// IRI as well, or the node would lack an IRI at all.
TEST_CASE("namespace table: iri_of answers the IRI of the node that stands in for a core node")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    Zelph* const                graph = interactive.graph();
    interactive.process(".name ~ wikidata P31");
    graph->register_namespace({"http://www.wikidata.org/prop/direct/", "wikidata", "", "P[1-9][0-9]*"});

    const std::string iri  = "http://www.wikidata.org/prop/direct/P31";
    const Node        node = graph->iri(iri);
    REQUIRE(node != graph->core.IsA);
    CHECK(graph->iri_of(node) == iri);
}

// A range may extend across characters that no IRI holds: "[A-z]" takes the
// backslash, the caret, and the backtick between the two letter cases, and
// "[!-~]" takes all nine that IRIREF excludes apart from the blank and control
// characters. A name of the row's language may hold such a character, and the
// namespace followed by that name is not an IRI: iri() refuses it, so iri_of
// must not answer it.
TEST_CASE("namespace table: iri_of answers nothing that is no IRI")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    Zelph* const                graph = interactive.graph();
    graph->register_namespace({"http://example.org/", "x", "", "[!-~]+"});

    const Node node = graph->node("a<b", "x");
    CHECK(graph->iri_of(node) == "");
    CHECK_THROWS_AS(graph->iri("http://example.org/a<b"), std::invalid_argument);
}

// Two rows may map onto a single name, as illustrated in "Two
// Namespaces, One Name" of the specification, where wd:P31 and wdt:P31 both
// refer to the node P31. The answer is the IRI that appears first in the
// sequence defined by its byte order, not the IRI from the first row: the
// table keeps the rows beneath in the order of their namespaces, and the
// row that comes first gives the IRI that comes last.
TEST_CASE("namespace table: iri_of of a node that two rows map onto is the IRI that comes first in the order of its bytes")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    Zelph* const                graph = interactive.graph();
    graph->register_namespace({"http://a.org/", "x", "", "[a-z]+"});
    graph->register_namespace({"http://a.org/b/", "x", "", "[a-z]+"});

    const Node node = graph->iri("http://a.org/zzz");
    REQUIRE(graph->iri("http://a.org/b/zzz") == node);
    CHECK(graph->iri_of(node) == "http://a.org/b/zzz");
}

// The illustration from the specification featuring the rows of the rdf
// module: P31 corresponds to both http://www.wikidata.org/entity/P31 and
// .../prop/direct/P31, and its IRI is the first of the two.
TEST_CASE("namespace table: iri_of answers the entity IRI for the node P31 that wd: and wdt: share")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    Zelph* const                graph = interactive.graph();
    interactive.process(".import rdf");

    const Node p31 = graph->iri("http://www.wikidata.org/prop/direct/P31");
    REQUIRE(graph->iri("http://www.wikidata.org/entity/P31") == p31);
    CHECK(graph->get_name(p31, "wikidata") == "P31");
    CHECK(graph->iri_of(p31) == "http://www.wikidata.org/entity/P31");
}

// A node possesses an IRI solely as a named node outside the core: a blank
// node, a statement, and a core node possess none, even when they carry a
// name that a row might map. Nor does a variable have one, nor a node whose
// name is in no language of a row, lacks the prefix of the row, or has a
// rest that the row's pattern refuses.
TEST_CASE("namespace table: iri_of answers nothing for a node that no IRI names")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    Zelph* const                graph = interactive.graph();
    graph->register_namespace(example_row);

    const Node blank = graph->blank("http://example.org/doc", "b0");
    graph->set_name(blank, "ex:blank", "ex", false);
    CHECK(graph->iri_of(blank) == "");

    const Node statement = graph->fact(graph->iri("http://example.org/alice"), graph->iri("http://example.org/knows"), {graph->iri("http://example.org/bob")});
    graph->set_name(statement, "ex:statement", "ex", false);
    CHECK(graph->iri_of(statement) == "");

    interactive.process(".name ~ ex ex:isa");
    REQUIRE(graph->get_node("ex:isa", "ex") == graph->core.IsA);
    CHECK(graph->iri_of(graph->core.IsA) == "");
    CHECK(graph->iri_of(graph->core.Nil) == "");

    CHECK(graph->iri_of(graph->var()) == "");
    CHECK(graph->iri_of(graph->node("alice", "en")) == "");
    CHECK(graph->iri_of(graph->node("bob", "ex")) == "");
    CHECK(graph->iri_of(graph->node("ex:Bob", "ex")) == "");
}

// The node that stands in for a core node is the node of its IRI solely
// while the core node carries the name from the row. Once the core node
// gives that name up, the row maps the IRI to the name once more, and the
// next statement over the IRI creates the node corresponding to that name.
// The name in the IRI language then is not an IRI of the node that stood
// in: iri_of answers only what iri() answers with the node.
TEST_CASE("namespace table: iri_of answers nothing for the node that stood in once its core node gave the name up")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    Zelph* const                graph = interactive.graph();
    graph->register_namespace(example_row);
    interactive.process(".name ~ ex ex:isa");

    const Node stand_in = graph->iri("http://example.org/isa");
    REQUIRE(graph->get_name(stand_in, iri_language) == "http://example.org/isa");
    REQUIRE(graph->iri_of(stand_in) == "http://example.org/isa");

    interactive.process(".delname ~ ex");
    CHECK(graph->iri_of(stand_in) == "");
    const Node named = graph->iri("http://example.org/isa");
    CHECK(named != stand_in);
    CHECK(graph->iri_of(named) == "http://example.org/isa");
}

// A name in a row's language that begins with the row's prefix still lacks
// an IRI via that row when a row with a longer namespace takes the IRI it
// would give: http://e.org/a/b is directed to the row of http://e.org/a/,
// which names it b, so the node named a/b has no IRI, and b holds that one.
TEST_CASE("namespace table: iri_of leaves out an IRI that a row with a longer namespace takes")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    Zelph* const                graph = interactive.graph();
    graph->register_namespace({"http://e.org/", "x", "", "[a-z/]+"});
    graph->register_namespace({"http://e.org/a/", "x", "", "[a-z]+"});

    const Node slashed = graph->node("a/b", "x");
    CHECK(graph->iri_of(slashed) == "");

    const Node b = graph->iri("http://e.org/a/b");
    CHECK(b != slashed);
    CHECK(graph->get_name(b, "x") == "b");
    CHECK(graph->iri_of(b) == "http://e.org/a/b");
}

// The engine calls the session's preparation of the namespace table, in
// which the session imports the module rdf, before the table is first asked
// about an IRI. An IRI from the engine's own namespace, which a session
// that compares numbers writes as zelph:lt, needs no row from a module, and
// a session without RDF must not import one for it; neither does a text
// that is not an IRI, nor printing, which asks the table whether a name
// starting with a prefix would read back as its node. The preparation
// executes once per network, regardless of how many IRIs follow.
TEST_CASE("namespace table: the preparation runs once, before the first question about an IRI outside the engine's namespace")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    Zelph* const                graph = interactive.graph();
    int                         calls = 0;
    graph->set_namespace_preparation([&calls]
                                     {
        ++calls;
        return true; });

    graph->iri("https://zelph.org/ns#lt");
    CHECK(graph->find_iri("https://zelph.org/ns#lt") != 0);
    CHECK(graph->map_iri("https://zelph.org/ns#ge").name == "zelph:ge");
    CHECK(graph->find_iri("alice") == 0);
    const Node quoted = graph->node("rdf:type", "en");
    CHECK(graph->prefix_misreads("rdf:type", quoted));
    CHECK(calls == 0);

    CHECK(graph->find_iri("http://example.org/alice") == 0);
    CHECK(calls == 1);
    graph->iri("http://example.org/bob");
    graph->map_iri("http://example.org/carol");
    CHECK(calls == 1);
}

// Every path to the table goes through the single point where preparation
// occurs: a statement and a command reach the table via iri() and
// find_iri(), .name via map_iri(), a name in the IRI language via its
// guard, zelph/iri-of via iri_of(), a module through the registration of a
// row, and a reader of many IRIs via namespace_table(). A path that
// bypassed this point would map an IRI through a table lacking the rows of
// rdf if it came first, and the same IRI would designate a different node
// than in a session where a different path came first. A row is also
// prepared for, so that the rows of the session precede it and it takes
// the place of one of them rather than relinquishing it.
TEST_CASE("namespace table: every question to the table, and every registration, prepares it")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    Zelph* const                graph = interactive.graph();
    const Node                  plain = graph->node("plain", "en");
    int                         calls = 0;
    graph->set_namespace_preparation([&calls]
                                     {
        ++calls;
        return true; });

    SUBCASE("iri")
    {
        graph->iri("http://example.org/a");
    }
    SUBCASE("find_iri")
    {
        graph->find_iri("http://example.org/a");
    }
    SUBCASE("map_iri")
    {
        graph->map_iri("http://example.org/a");
    }
    SUBCASE("iri_of")
    {
        graph->iri_of(plain);
    }
    SUBCASE("the guard of the IRI language")
    {
        graph->node("http://example.org/a", iri_language);
    }
    SUBCASE("register_namespace")
    {
        graph->register_namespace(example_row);
    }
    SUBCASE("register_namespaces")
    {
        graph->register_namespaces({example_row});
    }
    SUBCASE("namespace_table")
    {
        graph->namespace_table();
    }
    CHECK(calls == 1);
}

// The rows registered during preparation belong to the network for which
// they were registered. A load sets the table to the engine's row along
// with the rows from its file, so the next question prepares the table of
// the loaded network once more; .new also prepares a new one, as it creates
// a distinct engine.
TEST_CASE("namespace table: a load prepares the table again")
{
    const fs::path              file = temp_file("prepared.bin");
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    Zelph* const                graph = interactive.graph();
    int                         calls = 0;
    graph->set_namespace_preparation([&calls]
                                     {
        ++calls;
        return true; });

    graph->iri("http://example.org/a");
    interactive.process(".save \"" + file.string() + "\"");
    interactive.process(".load \"" + file.string() + "\"");
    fs::remove(file);
    CHECK(calls == 1);

    graph->iri("http://example.org/a");
    CHECK(calls == 2);
}

// The session imports a module on the engine's thread, where the graph is
// written and its Janet code runs. A host that looks an IRI up from a
// different thread gets the table as it currently stands, and the engine's
// thread continues to prepare it at its own first question.
TEST_CASE("namespace table: another thread never prepares the table and reads it as it stands")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    Zelph* const                graph = interactive.graph();
    int                         calls = 0;
    graph->set_namespace_preparation([&calls]
                                     {
        ++calls;
        return true; });

    Node found = 1;
    std::thread([&]
                { found = graph->find_iri("http://example.org/a"); })
        .join();
    CHECK(found == 0);
    CHECK(calls == 0);

    graph->find_iri("http://example.org/a");
    CHECK(calls == 1);
}

// The preparation registers rows, and the module responsible for
// registering them may write an IRI of its own: those questions read the
// table as it currently stands rather than invoking the preparation again
// from within it. The question that called the preparation reads the table
// it left behind, ensuring the IRI that came first is mapped through the
// rows registered for it.
TEST_CASE("namespace table: a question asked while the preparation runs reads the table as it stands")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    Zelph* const                graph = interactive.graph();
    int                         calls = 0;
    graph->set_namespace_preparation([&]
                                     {
        ++calls;
        graph->register_namespace(example_row);
        graph->iri("http://example.org/inner");
        return true; });

    const Node alice = graph->iri("http://example.org/alice");
    CHECK(calls == 1);
    CHECK(graph->get_name(alice, "ex") == "ex:alice");
    CHECK(graph->get_node("ex:inner", "ex") != 0);
}

// A module that cannot be imported, such as a standard library that is not
// found, fails the line that brought the first IRI, as `.import rdf` fails
// at that point. The table is not prepared in that case, and the next
// question tries again rather than mapping through a table without the rows
// of the module.
TEST_CASE("namespace table: a preparation that fails reaches the caller, and the next question calls it again")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    Zelph* const                graph = interactive.graph();
    int                         calls = 0;
    graph->set_namespace_preparation([&calls]
                                     {
        if (++calls == 1) throw std::runtime_error("the module is not there");
        return true; });

    CHECK_THROWS_WITH(graph->iri("http://example.org/a"), "the module is not there");
    CHECK(graph->find_iri("http://example.org/a") == 0);
    CHECK(calls == 2);
    graph->iri("http://example.org/b");
    CHECK(calls == 2);
}

// The session answers that the table is not prepared while a module that
// takes the place of rdf is still being imported: its rows may come after
// the IRI that asked, and a module that fails gives the id back, so the next
// IRI imports rdf. Until the preparation answers that the table is prepared,
// a question maps through the table as it stands, and the next question
// calls the preparation again.
TEST_CASE("namespace table: a preparation that answers that the table is not prepared is called again at the next question")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    Zelph* const                graph    = interactive.graph();
    int                         calls    = 0;
    bool                        prepared = false;
    graph->set_namespace_preparation([&]
                                     {
        ++calls;
        return prepared; });

    const Node alice = graph->iri("http://example.org/alice");
    CHECK(alice == graph->get_node("http://example.org/alice", iri_language));
    CHECK(graph->find_iri("http://example.org/alice") == alice);
    CHECK(calls == 2);

    prepared = true;
    graph->iri("http://example.org/bob");
    graph->iri("http://example.org/carol");
    CHECK(calls == 3);
}

// The rdf module registers the engine's own row again, and a module may be
// imported twice. An equal row changes nothing, and above all it keeps what
// the row in force knows: that nodes were mapped via it, which a save
// writes into the file. Replacing the row would lose that, and the engine's
// row cannot be replaced at all.
TEST_CASE("namespace table: registering a row equal to one in force changes nothing")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    Zelph* const                graph = without_preparation(interactive);
    graph->register_namespace(example_row);
    graph->iri("http://example.org/alice");
    REQUIRE(text_of(graph->recorded_namespace_rows()) == text_of({example_row}));

    collector.clear();
    graph->register_namespace(example_row);
    CHECK(text_of(graph->namespace_rows()) == text_of({example_row, engine_row}));
    CHECK(text_of(graph->recorded_namespace_rows()) == text_of({example_row}));
    CHECK_FALSE(any_output_contains(collector, conflict_note));

    CHECK_NOTHROW(graph->register_namespace(engine_row));
    CHECK(text_of(graph->namespace_rows()) == text_of({example_row, engine_row}));
}

// As long as no node has been mapped via a row, no IRI of the network
// depends on it, and a module may put another row in its place without a
// word.
TEST_CASE("namespace table: a different row replaces a row through which no node was mapped, silently")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    Zelph* const                graph = without_preparation(interactive);
    graph->register_namespace(example_row);
    REQUIRE(graph->find_iri("http://example.org/alice") == 0);

    const NamespaceRow other{"http://example.org/", "other", "o:", "[a-z]+"};
    collector.clear();
    graph->register_namespace(other);
    CHECK(text_of(graph->namespace_rows()) == text_of({other, engine_row}));
    CHECK_FALSE(any_output_contains(collector, conflict_note));
    CHECK(graph->get_name(graph->iri("http://example.org/alice"), "other") == "o:alice");
}

// A row that differs from the unused row in force solely in its
// pattern is a different row and takes its place. Were it mistaken for
// the row in force, it would cause no change, and an IRI that only the
// new pattern accepts would stay a node of the IRI language.
TEST_CASE("namespace table: a row that differs from an unused row in its pattern alone replaces it")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    Zelph* const                graph = without_preparation(interactive);
    graph->register_namespace(example_row);
    REQUIRE(graph->map_iri("http://example.org/a1").language == iri_language);

    const NamespaceRow wider{"http://example.org/", "ex", "ex:", "[a-z0-9]+"};
    graph->register_namespace(wider);
    CHECK(text_of(graph->namespace_rows()) == text_of({wider, engine_row}));
    CHECK(graph->get_name(graph->iri("http://example.org/a1"), "ex") == "ex:a1");
}

// The same IRI must continue to denote the same node. A node named by an IRI
// in the IRI language is the node associated with that IRI, and a row
// registered afterwards that maps the IRI to a name would hand the IRI to a
// different node: the old node continued printing as the IRI and read back
// as the other one. Such a row is refused before entering the table, and the
// refusal names the node, specifies how it is named, and indicates how the
// row would name it, ensuring the session learns that the row must come
// first.
TEST_CASE("namespace table: a row is refused when the network holds a node named by an IRI that the row would map onto a name")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    Zelph* const                graph = without_preparation(interactive);
    const Node                  alice = graph->iri("http://example.org/alice");
    const auto                  nodes = graph->count();

    std::string refusal;
    try
    {
        graph->register_namespace(example_row);
    }
    catch (const std::runtime_error& e)
    {
        refusal = e.what();
    }
    CHECK(refusal
          == "The row for the namespace \"http://example.org/\" (language 'ex', name prefix 'ex:', pattern '[a-z]+') is not registered: this network holds a node whose IRI the row "
             "would map onto another name. It is <http://example.org/alice>, which carries the name of the IRI itself in the language \"<iri>\" and would get the name \"ex:alice\" in "
             "the language \"ex\". A row has to be registered before the first IRI of its namespace reaches the network: the rows of the module rdf come before the first IRI of a "
             "network, and a module with rows of its own is imported before the first IRI of its namespaces. Given a list of rows, zelph/namespace leaves out such a row and returns it.");

    CHECK(text_of(graph->namespace_rows()) == text_of({engine_row}));
    CHECK(graph->count() == nodes);
    CHECK(graph->iri("http://example.org/alice") == alice);
    CHECK(graph->iri_of(alice) == "http://example.org/alice");
    CHECK(graph->get_node("ex:alice", "ex") == 0);
}

// Only a node whose IRI the row would move stands in its way. An IRI from
// a different namespace, and an IRI from the namespace whose local name
// the pattern refuses, are mapped by the new table just as they were by
// the old one, and the row is taken.
TEST_CASE("namespace table: a row is taken when no IRI of the network would get another name through it")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    Zelph* const                graph = without_preparation(interactive);
    const Node                  other = graph->iri("http://other.org/alice");
    const Node                  upper = graph->iri("http://example.org/Alice");

    CHECK_NOTHROW(graph->register_namespace(example_row));
    CHECK(text_of(graph->namespace_rows()) == text_of({example_row, engine_row}));
    CHECK(graph->iri("http://other.org/alice") == other);
    CHECK(graph->iri("http://example.org/Alice") == upper);
    CHECK(graph->iri_of(upper) == "http://example.org/Alice");
}

// The refusal names the node whose IRI comes first in byte order,
// regardless of the order in which the nodes were created, and it names the
// number of the nodes: the message remains identical across all runs, and
// it indicates how much of the network the row would touch.
TEST_CASE("namespace table: the refusal of a row names the first node in the order of the IRIs and how many there are")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    Zelph* const                graph = without_preparation(interactive);
    graph->iri("http://example.org/carol");
    graph->iri("http://example.org/bob");
    graph->iri("http://example.org/Dave");
    graph->iri("http://other.org/alice");
    graph->iri("http://example.org/dora");

    CHECK_THROWS_WITH_AS(graph->register_namespace(example_row),
                         doctest::Contains("this network holds 3 nodes whose IRIs the row would map onto another name. The first of them is <http://example.org/bob>, which carries the "
                                           "name of the IRI itself in the language \"<iri>\" and would get the name \"ex:bob\" in the language \"ex\"."),
                         std::runtime_error);
    CHECK(text_of(graph->namespace_rows()) == text_of({engine_row}));
}

// The longest namespace decides, so a row with a longer namespace takes the
// IRIs beneath it from the row above. Once a node was mapped via the row
// above, the names of its language correspond to the IRIs of nodes in the
// network, as well as any name that entered that language directly: the
// lookup answers its node for the IRI. A row beneath that attempts to
// assign another name to such an IRI is refused, whether it forms a name of
// its own for it or refuses the local name and thus leaves the IRI to the
// IRI language.
TEST_CASE("namespace table: a row with a longer namespace is refused where it would take the IRI of a node from a recorded row")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    Zelph* const                graph = without_preparation(interactive);
    graph->register_namespace(example_row);
    const Node alice = graph->iri("http://example.org/alice");
    const Node anna  = graph->node("ex:anna", "ex");
    graph->node("ex:bob", "ex");

    SUBCASE("a row that forms another name")
    {
        CHECK_THROWS_WITH_AS(graph->register_namespace({"http://example.org/a", "mine", "", "[a-z]+"}),
                             doctest::Contains("(language 'mine', name prefix '', pattern '[a-z]+') is not registered: this network holds 2 nodes whose IRIs the row would map onto "
                                               "another name. The first of them is <http://example.org/alice>, which carries the name \"ex:alice\" in the language \"ex\" and would get "
                                               "the name \"lice\" in the language \"mine\"."),
                             std::runtime_error);
    }

    SUBCASE("a row that refuses the local name")
    {
        CHECK_THROWS_WITH_AS(graph->register_namespace({"http://example.org/a", "mine", "", "[0-9]+"}),
                             doctest::Contains("The first of them is <http://example.org/alice>, which carries the name \"ex:alice\" in the language \"ex\" and would get the name of the "
                                               "IRI itself in the language \"<iri>\"."),
                             std::runtime_error);
    }

    CHECK(text_of(graph->namespace_rows()) == text_of({example_row, engine_row}));
    CHECK(graph->iri("http://example.org/alice") == alice);
    CHECK(graph->find_iri("http://example.org/anna") == anna);
}

// A row situated beneath a recorded row moves no IRI when it forms the
// names that the row above formed, or when no local name of the row above
// is situated under its namespace, and then it is taken.
TEST_CASE("namespace table: a row with a longer namespace is taken below a recorded row where every IRI keeps its name")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    Zelph* const                graph = without_preparation(interactive);
    graph->register_namespace(example_row);
    const Node alice = graph->iri("http://example.org/alice");

    const NamespaceRow same_names{"http://example.org/a", "ex", "ex:a", "[a-z]*"};
    const NamespaceRow elsewhere{"http://example.org/X/", "mine", "", "[a-z]+"};
    CHECK_NOTHROW(graph->register_namespace(same_names));
    CHECK_NOTHROW(graph->register_namespace(elsewhere));
    CHECK(text_of(graph->namespace_rows()) == text_of({example_row, elsewhere, same_names, engine_row}));
    CHECK(graph->iri("http://example.org/alice") == alice);
    CHECK(graph->get_name(graph->iri("http://example.org/X/y"), "mine") == "y");

    // A name in the language of the recorded row that the pattern of that
    // row refuses is not an IRI of its node, so a row beneath may accept
    // the IRI that the name would otherwise represent.
    const Node odd = graph->node("ex:bX", "ex");
    CHECK_NOTHROW(graph->register_namespace({"http://example.org/b", "mine", "", "[A-Z]+"}));
    const Node capital = graph->iri("http://example.org/bX");
    CHECK(capital != odd);
    CHECK(graph->get_name(capital, "mine") == "X");
}

// As long as no node has been mapped via a row, the network depends on none
// of its IRIs: a row beneath it is taken as if it were a row in its place,
// also in cases where a node carries a name in its language that it got
// directly.
TEST_CASE("namespace table: a row with a longer namespace is taken below a row through which no node was mapped")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    Zelph* const                graph = without_preparation(interactive);
    graph->register_namespace(example_row);
    const Node alice = graph->node("ex:alice", "ex");
    REQUIRE(graph->recorded_namespace_rows().empty());

    CHECK_NOTHROW(graph->register_namespace({"http://example.org/a", "mine", "", "[a-z]+"}));
    const Node lice = graph->iri("http://example.org/alice");
    CHECK(lice != alice);
    CHECK(graph->get_name(lice, "mine") == "lice");
}

// A row that replaces an unused row is held to the same test. The unused row
// gave the network no name, yet an IRI from its namespace that it refused is a
// node in the IRI language, and the new row may accept it.
TEST_CASE("namespace table: a row that replaces an unused row is refused where it would map a name of the IRI language")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    Zelph* const                graph = without_preparation(interactive);

    const NamespaceRow digits{"http://example.org/", "ex", "ex:", "[0-9]+"};
    graph->register_namespace(digits);
    const Node alice = graph->iri("http://example.org/alice");
    REQUIRE(graph->get_name(alice, iri_language) == "http://example.org/alice");
    REQUIRE(graph->recorded_namespace_rows().empty());

    CHECK_THROWS_WITH_AS(graph->register_namespace(example_row),
                         doctest::Contains("this network holds a node whose IRI the row would map onto another name. It is <http://example.org/alice>"),
                         std::runtime_error);
    CHECK(text_of(graph->namespace_rows()) == text_of({digits, engine_row}));
    CHECK(graph->iri("http://example.org/alice") == alice);
}

// A list of rows is registered as its rows are registered one by one: a row
// equal to one already in force causes no change, the engine's row has no
// effect, another row for a namespace through which a node was mapped stays
// out with the note, and the remaining rows are taken. The module rdf
// registers its rows in this way, the engine's row included.
TEST_CASE("namespace table: a list of rows is registered as its rows are one by one")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    Zelph* const                graph = without_preparation(interactive);
    graph->register_namespace(example_row);
    graph->iri("http://example.org/alice");
    const NamespaceRow com{"http://example.com/", "com", "c:", "[a-z]+"};
    graph->register_namespace(com);

    const NamespaceRow net{"http://example.net/", "net", "n:", "[a-z]+"};
    collector.clear();
    const auto skipped = graph->register_namespaces({com, engine_row, {"http://example.org/", "other", "o:", "[a-z]+"}, net});
    CHECK(skipped.empty());
    CHECK(count_outputs_containing(collector, conflict_note) == 1);
    CHECK(text_of(graph->namespace_rows()) == text_of({com, net, example_row, engine_row}));
    CHECK(graph->get_name(graph->iri("http://example.net/bob"), "net") == "n:bob");
}

// A loaded network can hold nodes named by IRIs that a row of a module
// would otherwise map onto other names, because it was built without that
// row. A list leaves such a row out instead of refusing it: the IRIs of its
// namespace continue to name the same nodes, the other rows of the list are
// taken, and the list says which rows it left out, specifying the number of
// such nodes and the first of them in the order of the IRIs, so that a
// module can name them. The line that brought the first IRI of the network
// then runs on.
TEST_CASE("namespace table: a list leaves out a row that the network stands against and registers the others")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    Zelph* const                graph = without_preparation(interactive);
    const Node                  bob   = graph->iri("http://example.org/bob");
    const Node                  alice = graph->iri("http://example.org/alice");

    const NamespaceRow             net{"http://example.net/", "net", "n:", "[a-z]+"};
    std::vector<Zelph::SkippedRow> skipped;
    CHECK_NOTHROW(skipped = graph->register_namespaces({example_row, net}));
    REQUIRE(skipped.size() == 1);
    CHECK(skipped[0].row == example_row);
    CHECK(skipped[0].nodes == 2);
    CHECK(skipped[0].first == alice);
    CHECK(skipped[0].first_iri == "http://example.org/alice");
    CHECK(skipped[0].carried_language == iri_language);
    CHECK(skipped[0].carried_name == "http://example.org/alice");
    CHECK(skipped[0].mapped_language == "ex");
    CHECK(skipped[0].mapped_name == "ex:alice");

    CHECK(text_of(graph->namespace_rows()) == text_of({net, engine_row}));
    CHECK(graph->iri("http://example.org/bob") == bob);
    CHECK(graph->get_name(graph->iri("http://example.org/carol"), iri_language) == "http://example.org/carol");
    CHECK(graph->get_node("ex:alice", "ex") == 0);
}

// The rows of a list are judged against the table that holds the others
// that are taken. Of two rows whose namespaces an IRI begins with, the
// longer one maps it; once that row is left out, the shorter one maps the
// same IRI and must be judged for it too, or it would hand the IRI to
// another node after all.
TEST_CASE("namespace table: a row of a list is judged against the table with the other rows that are taken")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    Zelph* const                graph = without_preparation(interactive);
    const Node                  deep  = graph->iri("http://example.org/a/b");

    const NamespaceRow longer{"http://example.org/a/", "ex", "a:", "[a-z]+"};
    const NamespaceRow shorter{"http://example.org/", "ex", "ex:", "[a-z/]+"};
    const auto         skipped = graph->register_namespaces({shorter, longer});
    CHECK(skipped.size() == 2);
    CHECK(text_of(graph->namespace_rows()) == text_of({engine_row}));
    CHECK(graph->iri("http://example.org/a/b") == deep);
}

// A row left out of a list stands against every node whose IRI it would map
// onto another name, including the nodes of a longer row of the same list
// that is left out as well: it reports them as the single row reports them
// when it is refused, with their number and the first of them, which a
// module passes on in its note. A round of the judgement charges an IRI to
// the longest row alone, and the shorter row used to count only the rest,
// with a different first node.
TEST_CASE("namespace table: a row left out of a list counts every node it stands against, as the single row does")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    Zelph* const                graph = without_preparation(interactive);
    const Node                  deep  = graph->iri("http://example.org/a/b");
    graph->iri("http://example.org/c");

    const NamespaceRow longer{"http://example.org/a/", "ex", "a:", "[a-z]+"};
    const NamespaceRow shorter{"http://example.org/", "ex", "ex:", "[a-z/]+"};
    CHECK_THROWS_WITH(graph->register_namespace(shorter),
                      doctest::Contains("this network holds 2 nodes whose IRIs the row would map onto another name. The first of them is <http://example.org/a/b>, "
                                        "which carries the name of the IRI itself in the language \"<iri>\" and would get the name \"ex:a/b\" in the language \"ex\"."));

    const auto skipped = graph->register_namespaces({shorter, longer});
    REQUIRE(skipped.size() == 2);
    CHECK(skipped[0].row == shorter);
    CHECK(skipped[0].nodes == 2);
    CHECK(skipped[0].first == deep);
    CHECK(skipped[0].first_iri == "http://example.org/a/b");
    CHECK(skipped[0].mapped_name == "ex:a/b");
    CHECK(skipped[1].row == longer);
    CHECK(skipped[1].nodes == 1);
    CHECK(skipped[1].first == deep);
}

// A list is refused in its entirety when one of its rows cannot be
// registered, or when two of its rows pertain to the same namespace, which
// holds only one row: no row from it is added to the table, so a module
// that holds such a list leaves the table unchanged.
TEST_CASE("namespace table: a list with a row that cannot be registered registers none of its rows")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    Zelph* const                graph = without_preparation(interactive);

    const NamespaceRow net{"http://example.net/", "net", "n:", "[a-z]+"};
    CHECK_THROWS_AS(graph->register_namespaces({net, {"http://e.org/", "x", "", "[a-z"}}), std::invalid_argument);
    CHECK_THROWS_WITH_AS(graph->register_namespaces({net, example_row, {"http://example.org/", "other", "o:", "[a-z]+"}}),
                         doctest::Contains("The list holds two rows for the namespace \"http://example.org/\""),
                         std::invalid_argument);
    CHECK(text_of(graph->namespace_rows()) == text_of({engine_row}));
}

// Once a node has been mapped via a row, the same IRI must continue to
// name the same node, so another row for that namespace is not taken. The
// session is informed once per namespace, not on every import of a module
// that registers the other row again, and the note names both rows: the
// one that stays in force and the one that is not taken, without which a
// reader could not tell which of two modules the session follows.
TEST_CASE("namespace table: a different row for a namespace through which a node was mapped is not taken, and the note comes once")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    Zelph* const                graph = without_preparation(interactive);
    graph->register_namespace(example_row);
    const Node alice = graph->iri("http://example.org/alice");

    collector.clear();
    graph->register_namespace({"http://example.org/", "other", "o:", "[a-z]+"});
    CHECK(count_outputs_containing(collector, conflict_note) == 1);
    CHECK(any_output_contains(collector, "'http://example.org/'"));
    CHECK(any_output_contains(collector, "that it holds for the namespace 'http://example.org/' (language 'ex', name prefix 'ex:', pattern '[a-z]+'). That row stays in force"));
    CHECK(any_output_contains(collector, "and the row registered now (language 'other', name prefix 'o:', pattern '[a-z]+') is not taken."));
    CHECK(text_of(graph->namespace_rows()) == text_of({example_row, engine_row}));
    CHECK(graph->iri("http://example.org/alice") == alice);

    collector.clear();
    graph->register_namespace({"http://example.org/", "third", "t:", "[a-z]+"});
    graph->register_namespace({"http://example.org/", "other", "o:", "[a-z]+"});
    CHECK(count_outputs_containing(collector, conflict_note) == 0);
    CHECK(text_of(graph->namespace_rows()) == text_of({example_row, engine_row}));

    graph->register_namespace({"http://example.net/", "net", "n:", "[a-z]+"});
    graph->iri("http://example.net/bob");
    collector.clear();
    graph->register_namespace({"http://example.net/", "other", "o:", "[a-z]+"});
    CHECK(count_outputs_containing(collector, conflict_note) == 1);
    CHECK(any_output_contains(collector, "'http://example.net/'"));
}

// The prefix "zelph:" represents the engine's vocabulary in every session, so
// its row is not subject to modification by a module, even before any node
// was mapped via it, when another row would otherwise be taken without
// notice.
TEST_CASE("namespace table: the row of the engine's vocabulary cannot be replaced")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    Zelph* const                graph = interactive.graph();

    CHECK_THROWS_WITH_AS(graph->register_namespace({"https://zelph.org/ns#", "zelph", "z:", "[a-z]+"}),
                         doctest::Contains("\"https://zelph.org/ns#\" holds the engine's own vocabulary"),
                         std::invalid_argument);
    CHECK_THROWS_AS(graph->register_namespace({"https://zelph.org/ns#", "en", "zelph:", "[A-Za-z0-9-]+"}), std::invalid_argument);
    CHECK(text_of(graph->namespace_rows()) == text_of({engine_row}));
}

// A row featuring a longer namespace would claim IRIs from the engine's
// row, because the longest namespace determines the outcome: with a row for
// https://zelph.org/ns#l, zelph:lt would no longer serve as the engine's
// comparison. Therefore, no row is registered within the engine's
// namespace, while a namespace that merely holds it is treated like any
// other, since the engine's row is the longer one.
TEST_CASE("namespace table: no row is registered within the namespace of the engine's vocabulary")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    Zelph* const                graph = without_preparation(interactive);

    CHECK_THROWS_WITH_AS(graph->register_namespace({"https://zelph.org/ns#l", "mine", "", "[a-z]+"}),
                         doctest::Contains("The namespace \"https://zelph.org/ns#l\" lies within \"https://zelph.org/ns#\", which holds the engine's own vocabulary, and no row is "
                                           "registered within it."),
                         std::invalid_argument);
    CHECK(text_of(graph->namespace_rows()) == text_of({engine_row}));

    const NamespaceRow around{"https://zelph.org/", "site", "", "[a-z]+"};
    CHECK_NOTHROW(graph->register_namespace(around));
    CHECK(text_of(graph->namespace_rows()) == text_of({around, engine_row}));
    CHECK(graph->get_name(graph->iri("https://zelph.org/ns#lt"), "zelph") == "zelph:lt");
    CHECK(graph->get_name(graph->iri("https://zelph.org/about"), "site") == "about");
}

// A row that make_entry refuses is also refused by the registration, and
// the table in force remains unchanged.
TEST_CASE("namespace table: register_namespace refuses a row that cannot be registered, and the table stays as it was")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    Zelph* const                graph = interactive.graph();
    graph->register_namespace(example_row);

    const std::string rows_before = text_of(graph->namespace_rows());
    for (const NamespaceRow& row : std::vector<NamespaceRow>{{"example.org/", "x", "", "[a-z]+"},
                                                             {"http://e.org/", "", "", "[a-z]+"},
                                                             {"http://e.org/", iri_language, "", "[a-z]+"},
                                                             {"http://e.org/", std::string("x\0", 2), "", "[a-z]+"},
                                                             {"http://e.org/", "x", "", "[a-z"},
                                                             {"http://example.org/", "ex", "ex:", "."}})
    {
        CAPTURE(row.iri_namespace);
        CAPTURE(row.language);
        CAPTURE(row.pattern);
        CHECK_THROWS_AS(graph->register_namespace(row), std::invalid_argument);
    }
    CHECK(text_of(graph->namespace_rows()) == rows_before);
}

// A node that a registration created would renumber every node created
// afterwards, and the work of a run depends on that numbering; the rdf module
// registers its rows in every session that imports it. A registration is kept
// by its text and creates no node.
TEST_CASE("namespace table: registering a row creates no node")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    Zelph* const                graph = interactive.graph();
    REQUIRE(graph->holds_only_core());

    const auto before = graph->count();
    graph->register_namespace(example_row);
    graph->register_namespace({"http://example.org/", "other", "o:", "[a-z]+"});
    graph->register_namespace({"http://example.net/", "net", "", ""});
    graph->register_namespace(engine_row);
    CHECK(graph->count() == before);
    CHECK(graph->holds_only_core());
}

// Every name in the IRI language is an IRI that iri() would answer with its
// node. node() is one of the paths that give a name, and it
// refuses a text that is not an IRI and an IRI that a row maps to a
// different name, because that name in the IRI language would make a second
// node for the same IRI.
TEST_CASE("namespace table: node() refuses a name in the IRI language that is no IRI of its own")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    Zelph* const                graph = interactive.graph();
    graph->register_namespace(example_row);

    const auto before = graph->count();
    CHECK_THROWS_WITH_AS(graph->node("alice", iri_language), doctest::Contains("\"alice\" cannot be a name in the language \"<iri>\""), std::runtime_error);
    CHECK_THROWS_WITH_AS(graph->node("https://zelph.org/ns#lt", iri_language), doctest::Contains("maps this IRI onto the name \"zelph:lt\""), std::runtime_error);
    CHECK_THROWS_AS(graph->node("http://example.org/alice", iri_language), std::runtime_error);
    CHECK(graph->count() == before);

    const Node node = graph->node("http://other.org/a", iri_language);
    CHECK(graph->iri("http://other.org/a") == node);
}

// The identical rule applies to set_name on a node, the path that `.name`
// takes, which also refuses an IRI for a core node: an IRI never names one.
TEST_CASE("namespace table: set_name refuses a name in the IRI language that is no IRI of its own")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    Zelph* const                graph = interactive.graph();
    const Node                  x     = graph->node("x", "zelph");

    CHECK_THROWS_AS(graph->set_name(x, "foo", iri_language, false), std::runtime_error);
    CHECK_THROWS_AS(graph->set_name(x, "https://zelph.org/ns#lt", iri_language, false), std::runtime_error);
    CHECK_THROWS_WITH_AS(graph->set_name(graph->core.IsA, "http://example.org/isa", iri_language, false), doctest::Contains("an IRI never names a core node"), std::runtime_error);
    CHECK(graph->get_name(x, iri_language).empty());
    CHECK(graph->get_node("http://example.org/isa", iri_language) == 0);

    graph->set_name(x, "http://example.org/x", iri_language, false);
    CHECK(graph->iri("http://example.org/x") == x);
}

// The identical rule for the overload of set_name that finds the node via
// its name in the session language.
TEST_CASE("namespace table: set_name from the session language refuses a name in the IRI language that is no IRI of its own")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    Zelph* const                graph = interactive.graph();
    const Node                  x     = graph->node("x", "zelph");

    CHECK_THROWS_AS(graph->set_name("x", "foo", iri_language), std::runtime_error);
    CHECK_THROWS_AS(graph->set_name("x", "https://zelph.org/ns#lt", iri_language), std::runtime_error);
    CHECK_THROWS_WITH_AS(graph->set_name("~", "http://example.org/isa", iri_language), doctest::Contains("an IRI never names a core node"), std::runtime_error);
    CHECK(graph->get_name(x, iri_language).empty());
    CHECK(graph->get_node("http://example.org/isa", iri_language) == 0);

    CHECK(graph->set_name("x", "http://example.org/x", iri_language) == x);
    CHECK(graph->iri("http://example.org/x") == x);
}

// The identical rule governs the path through which an import gives a label.
TEST_CASE("namespace table: assign_label_ranked refuses a label in the IRI language that is no IRI of its own")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    Zelph* const                graph = interactive.graph();
    const Node                  x     = graph->node("x", "zelph");

    CHECK_THROWS_AS(graph->assign_label_ranked(x, "foo", iri_language), std::runtime_error);
    CHECK_THROWS_AS(graph->assign_label_ranked(x, "https://zelph.org/ns#lt", iri_language), std::runtime_error);
    CHECK_THROWS_AS(graph->assign_label_ranked(graph->core.IsA, "http://example.org/isa", iri_language), std::runtime_error);
    CHECK(graph->get_name(x, iri_language).empty());
    CHECK(graph->get_node("http://example.org/isa", iri_language) == 0);
}

// An IRI node is a named node: an atom that takes its id from the counter.
// A name in the IRI language on a node of a different kind made the IRI
// that node. A statement concerning the IRI was subsequently written onto a
// blank node, and a statement bearing such a name was displayed as the IRI
// rather than as its statement. The guard refuses the name for every node
// that is not a named node, on each path that gives a name, and the IRI
// remains available for the node that iri() creates.
TEST_CASE("namespace table: a name in the IRI language is refused for a node that is no named node")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    Zelph* const                graph = interactive.graph();

    const Node named     = graph->node("x", "zelph");
    const Node blank     = graph->blank("http://example.org/doc", "b0");
    const Node statement = graph->fact(named, graph->node("p", "zelph"), {graph->node("y", "zelph")});
    const Node variable  = graph->var();
    const Node pattern   = graph->set({graph->var()});
    Node       rule_text = 0;
    {
        const Zelph::TemplateScope writing(*graph);
        rule_text = graph->collection({named});
    }
    REQUIRE(Zelph::node_kind(blank) == Zelph::NodeKind::blank);
    REQUIRE(Zelph::node_kind(statement) == Zelph::NodeKind::fact);
    REQUIRE(Zelph::node_kind(variable) == Zelph::NodeKind::variable);
    REQUIRE(Zelph::node_kind(pattern) == Zelph::NodeKind::set_pattern);
    REQUIRE(Zelph::node_kind(rule_text) == Zelph::NodeKind::rule_template);

    const std::string                               refusal = "\"http://example.org/n\" cannot be a name in the language \"<iri>\": an IRI names a named node, and the node that would get this name is ";
    const std::vector<std::pair<Node, std::string>> refused = {
        {blank, "a blank node."},
        {statement, "a statement or a set constant."},
        {variable, "a variable."},
        {pattern, "part of the text of a rule."},
        {rule_text, "part of the text of a rule."},
    };
    for (const auto& [node, kind] : refused)
    {
        CAPTURE(kind);
        CHECK_THROWS_WITH(graph->set_name(node, "http://example.org/n", iri_language, false), doctest::Contains(refusal + kind));
        CHECK_THROWS_WITH(graph->set_name(node, "http://example.org/n", iri_language, true), doctest::Contains(refusal + kind));
        CHECK_THROWS_WITH(graph->assign_label_ranked(node, "http://example.org/n", iri_language), doctest::Contains(refusal + kind));
        CHECK(graph->get_name(node, iri_language).empty());
    }
    CHECK(graph->find_iri("http://example.org/n") == 0);

    SUBCASE("the name of a variable in the session language leads to the variable")
    {
        // set_name with a name from the session language finds a variable
        // by the name it is displayed under, and refuses the IRI for it.
        graph->set_name(variable, "V", "zelph", false);
        CHECK_THROWS_WITH(graph->set_name("V", "http://example.org/n", iri_language), doctest::Contains(refusal + "a variable."));
    }

    SUBCASE("a named node takes the name")
    {
        CHECK_NOTHROW(graph->set_name(named, "http://example.org/n", iri_language, false));
        CHECK(graph->find_iri("http://example.org/n") == named);
    }
}

// A token in the session language is read as a name, and an IRI is
// read through the table. Under the IRI language both would refer to the
// same text, and a single IRI could represent two nodes.
TEST_CASE("namespace table: the IRI language cannot be the session language")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    Zelph* const                graph = interactive.graph();

    CHECK_THROWS_WITH_AS(graph->set_lang(iri_language), doctest::Contains("cannot be the session language"), std::runtime_error);
    CHECK(graph->lang() == "zelph");
}

// A node that carries a name in any language other than the IRI language is
// displayed using that name, and only a node named exclusively by its IRI and
// nothing else is displayed using the IRI. The languages are kept in the order
// in which a network initially employed them, so here the IRI language comes
// first and continues to be bypassed.
TEST_CASE("namespace table: a node is shown by its name in the IRI language only when it has no other")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    Zelph* const                graph = interactive.graph();

    const Node a = graph->iri("http://example.org/a");
    graph->set_name(a, "A-de", "de", false);
    CHECK(graph->get_name(a, "fr", true) == "A-de");

    const Node b = graph->iri("http://example.org/b");
    CHECK(graph->get_name(b, "fr", true) == "http://example.org/b");
}

// A name in the IRI language is printed as an IRI, enclosed in angle
// brackets or prefixed, while any other name is shown as a name. The flag
// indicates which of the two get_name answered, and it must be cleared when
// the answer is a different name, because the caller might supply a flag
// that is already set.
TEST_CASE("namespace table: get_name sets the iri flag exactly when it answers the name in the IRI language")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    Zelph* const                graph = interactive.graph();

    const Node b    = graph->iri("http://example.org/b");
    bool       flag = false;
    CHECK(graph->get_name(b, "fr", true, &flag) == "http://example.org/b");
    CHECK(flag);
    flag = false;
    CHECK(graph->get_name(b, iri_language, false, &flag) == "http://example.org/b");
    CHECK(flag);

    const Node a = graph->iri("http://example.org/a");
    graph->set_name(a, "A-de", "de", false);
    flag = true;
    CHECK(graph->get_name(a, "fr", true, &flag) == "A-de");
    CHECK_FALSE(flag);

    const Node x = graph->node("x", "zelph");
    flag         = true;
    CHECK(graph->get_name(x, "zelph", true, &flag) == "x");
    CHECK_FALSE(flag);
    flag = true;
    CHECK(graph->get_name(x, "fr", false, &flag).empty());
    CHECK_FALSE(flag);
}

// get_formatted_name is responsible for printing a node, and it responds
// via get_name across multiple routes: the direct path, and the path
// associated with a network that holds the language wikidata, which
// prefixes item names with their ids. The flag must be received on both.
TEST_CASE("namespace table: get_formatted_name passes the iri flag on, also in a network with Wikidata ids")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    Zelph* const                graph = interactive.graph();

    const Node b    = graph->iri("http://example.org/b");
    bool       flag = false;
    CHECK(graph->get_formatted_name(b, "fr", &flag) == "http://example.org/b");
    CHECK(flag);

    const Node q42 = graph->node("Q42", "wikidata");
    REQUIRE(graph->has_language("wikidata"));
    for (const char* lang : {"fr", "zelph"})
    {
        CAPTURE(lang);
        flag = false;
        CHECK(graph->get_formatted_name(b, lang, &flag) == "http://example.org/b");
        CHECK(flag);
        flag = true;
        CHECK(graph->get_formatted_name(q42, lang, &flag) == "Q42");
        CHECK_FALSE(flag);
    }
}

// A save writes the rows via which nodes of the network were mapped, and a
// row is counted once iri() named a node through it. Neither an IRI that no
// row maps nor one that a row refuses makes its row count, and the engine's
// row never counts, however many nodes are mapped through it: every network
// holds that row by itself.
TEST_CASE("namespace table: a row is recorded once iri() mapped a node through it")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    Zelph* const                graph = interactive.graph();
    CHECK(graph->recorded_namespace_rows().empty());

    graph->register_namespace(example_row);
    CHECK(graph->recorded_namespace_rows().empty());
    graph->iri("http://other.org/a");
    graph->iri("http://example.org/Alice");
    CHECK(graph->recorded_namespace_rows().empty());

    graph->iri("http://example.org/alice");
    CHECK(text_of(graph->recorded_namespace_rows()) == text_of({example_row}));
    graph->iri("https://zelph.org/ns#lt");
    CHECK(graph->find_iri("https://zelph.org/ns#lt") != 0);
    CHECK(text_of(graph->recorded_namespace_rows()) == text_of({example_row}));
}

// A node that a lookup retrieves via a row is as reliant on that row as a
// node that iri() produced, so the lookup counts as well. Inquiring about
// the destination of an IRI, and a lookup that finds no node, depend on
// nothing.
TEST_CASE("namespace table: a row is recorded once find_iri() found a node through it, not by map_iri or a lookup that finds none")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    Zelph* const                graph = interactive.graph();
    graph->register_namespace(example_row);
    const Node alice = graph->node("ex:alice", "ex");

    graph->map_iri("http://example.org/alice");
    CHECK(graph->recorded_namespace_rows().empty());
    CHECK(graph->find_iri("http://example.org/bob") == 0);
    CHECK(graph->recorded_namespace_rows().empty());

    CHECK(graph->find_iri("http://example.org/alice") == alice);
    CHECK(text_of(graph->recorded_namespace_rows()) == text_of({example_row}));
}

// Printing a name that begins with a prefix in force performs an IRI
// lookup, to learn whether the bare name would read back to the same node.
// That lookup leaves the row unchanged: what a session prints does not
// change what its file records. The node here gets its name directly, in
// quotes, so nothing but the printing asks the table about it.
TEST_CASE("namespace table: printing a node does not record the row it is looked up through")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    Zelph* const                graph = interactive.graph();
    graph->register_namespace(example_row);
    process_lines(interactive, ".lang ex\n.prefix ex: <http://example.org/>");

    interactive.process("\"ex:foo\" p q");
    REQUIRE(any_output_contains(collector, "ex:foo p q"));
    CHECK_FALSE(any_output_contains(collector, "\"ex:foo\" p q"));
    CHECK(graph->recorded_namespace_rows().empty());
}

// A network loaded from a file maps the same IRI to the same node without
// registering anything: the file brings the rows through which its nodes
// were mapped, and a new IRI of such a namespace proceeds via the loaded
// row.
TEST_CASE("namespace table: a saved network brings the rows its nodes were mapped through")
{
    const fs::path file  = temp_file("saved.bin");
    Node           alice = 0, unmapped = 0, lt = 0;
    {
        zelph::io::OutputCollector  collector;
        zelph::console::Interactive interactive(collector.sink());
        Zelph* const                graph = interactive.graph();
        graph->register_namespace(example_row);
        alice    = graph->iri("http://example.org/alice");
        unmapped = graph->iri("http://other.org/a");
        lt       = graph->iri("https://zelph.org/ns#lt");
        interactive.process(".save \"" + file.string() + "\"");
    }

    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    interactive.process(".load \"" + file.string() + "\"");
    fs::remove(file);
    Zelph* const graph = interactive.graph();

    CHECK(text_of(graph->namespace_rows()) == text_of({example_row, engine_row}));
    CHECK(text_of(graph->recorded_namespace_rows()) == text_of({example_row}));
    CHECK(graph->find_iri("http://example.org/alice") == alice);
    CHECK(graph->iri("http://example.org/alice") == alice);
    CHECK(graph->iri_of(alice) == "http://example.org/alice");
    CHECK(graph->find_iri("http://other.org/a") == unmapped);
    CHECK(graph->find_iri("https://zelph.org/ns#lt") == lt);
    CHECK(graph->get_name(graph->iri("http://example.org/bob"), "ex") == "ex:bob");
}

// A load replaces the graph, and the rows are replaced along with it, just as
// the registry of imported modules is: the table is the engine's row plus the
// rows the file brings. A row that the saving session registered but did not
// map any node through is absent from the file, and a row that the loading
// session registered before the load is lost afterwards, until a module
// registers it once more.
TEST_CASE("namespace table: a load leaves the rows that mapped no node of the file behind")
{
    const fs::path     file = temp_file("dropped.bin");
    const NamespaceRow unused{"http://unused.org/", "u", "u:", "[a-z]+"};
    {
        zelph::io::OutputCollector  collector;
        zelph::console::Interactive interactive(collector.sink());
        interactive.graph()->register_namespace(example_row);
        interactive.graph()->register_namespace(unused);
        interactive.graph()->iri("http://example.org/alice");
        interactive.process(".save \"" + file.string() + "\"");
    }

    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    const NamespaceRow          before_load{"http://session.org/", "s", "s:", "[a-z]+"};
    interactive.graph()->register_namespace(before_load);
    interactive.process(".load \"" + file.string() + "\"");
    fs::remove(file);
    Zelph* const graph = interactive.graph();

    CHECK(text_of(graph->namespace_rows()) == text_of({example_row, engine_row}));
    CHECK(graph->map_iri("http://session.org/a").language == iri_language);
    CHECK(graph->map_iri("http://unused.org/a").language == iri_language);
}

// A row introduced by a loaded file is recorded in the loading session
// exactly as it was in the saving session: a module that registers a
// different row for its namespace gets the note and leaves the loaded row
// in force. The session prepares the table, so the registration brings the
// rows of rdf first, and they stand beside the loaded row.
TEST_CASE("namespace table: a registration that conflicts with a row of a loaded file is not taken, with the note")
{
    const fs::path file  = temp_file("conflict.bin");
    Node           alice = 0;
    {
        zelph::io::OutputCollector  collector;
        zelph::console::Interactive interactive(collector.sink());
        interactive.graph()->register_namespace(example_row);
        alice = interactive.graph()->iri("http://example.org/alice");
        interactive.process(".save \"" + file.string() + "\"");
    }

    std::vector<NamespaceRow> expected;
    {
        zelph::io::OutputCollector  collector;
        zelph::console::Interactive interactive(collector.sink());
        interactive.process(".import rdf");
        expected = interactive.graph()->namespace_rows();
    }
    expected.push_back(example_row);
    std::sort(expected.begin(), expected.end(), [](const NamespaceRow& a, const NamespaceRow& b)
              { return a.iri_namespace < b.iri_namespace; });

    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    interactive.process(".load \"" + file.string() + "\"");
    fs::remove(file);
    Zelph* const graph = interactive.graph();

    collector.clear();
    graph->register_namespace({"http://example.org/", "other", "o:", "[a-z]+"});
    CHECK(count_outputs_containing(collector, conflict_note) == 1);
    CHECK(text_of(graph->namespace_rows()) == text_of(expected));
    CHECK(graph->iri("http://example.org/alice") == alice);
}

// A file saved by an engine without the record lacks the field, and it loads
// as a network devoid of recorded rows: the table consists of the engine's
// row exclusively, regardless of what the session had registered before the
// load.
TEST_CASE("namespace table: a file of an older engine, without the record, loads with the engine's row alone")
{
    const auto& networks = zelph::test::older_networks();
    const auto  network  = networks.find("data_collections");
    REQUIRE(network != networks.end());

    const fs::path file = temp_file("older.bin");
    {
        std::ofstream out(file, std::ios::binary | std::ios::trunc);
        out.write(reinterpret_cast<const char*>(network->second.data()), static_cast<std::streamsize>(network->second.size()));
    }

    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    interactive.graph()->register_namespace(example_row);
    interactive.process(".load \"" + file.string() + "\"");
    fs::remove(file);
    Zelph* const graph = interactive.graph();

    CHECK(text_of(graph->namespace_rows()) == text_of({engine_row}));
    CHECK(graph->recorded_namespace_rows().empty());
    CHECK(graph->get_name(graph->iri("https://zelph.org/ns#lt"), "zelph") == "zelph:lt");
}

// Each network holds the engine's row independently, so no file needs to
// carry it, and a file that held it would lock the engine's vocabulary
// names for its network: a later engine that builds in a different row
// would find its own row replaced during the load. The row is therefore
// never counted as one through which a node was mapped, and a save
// operation writes no row for it, regardless of how the comparison was
// written. The file's header is read here exactly as the engine reads it.
TEST_CASE("namespace table: a save writes no row for the engine's namespace")
{
    const fs::path           file = temp_file("engine_row.bin");
    std::vector<std::string> expected;
    {
        zelph::io::OutputCollector  collector;
        zelph::console::Interactive interactive(collector.sink());
        Zelph* const                graph = interactive.graph();
        graph->register_namespace(example_row);
        process_lines(interactive, R"(
a zelph:lt b
c <https://zelph.org/ns#ge> d
%(zelph/iri "https://zelph.org/ns#eq")
)");
        CHECK(graph->recorded_namespace_rows().empty());

        SUBCASE("a network that mapped nodes through the engine's row alone") {}
        SUBCASE("a network that also mapped a node through another row")
        {
            interactive.process("<http://example.org/alice> p q");
            expected.emplace_back("http://example.org/");
        }
        interactive.process(".save \"" + file.string() + "\"");
    }

    std::vector<kj::byte> bytes;
    {
        std::ifstream in(file, std::ios::binary);
        bytes.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    }
    fs::remove(file);
    kj::ArrayInputStream         input(kj::arrayPtr(bytes.data(), bytes.size()));
    ::capnp::PackedMessageReader read(input);
    const auto                   header = read.getRoot<zelph::network::ZelphImpl>();

    std::vector<std::string> namespaces;
    if (header.hasNamespaceRows())
        for (const auto row : header.getNamespaceRows())
            namespaces.emplace_back(row.getNamespace().cStr());
    CHECK(namespaces == expected);
}

// The engine's row is the one this engine builds in, regardless of what a
// file holds for its namespace. older_networks/recorded_engine_row.bin was
// written from the single line `a zelph:lt b` by a build of the engine that
// still recorded its own row, and whose built-in row had the pattern
// `[a-z]+`; it stands for the file of an engine that builds in a different
// row than this one. Entered like the other rows of a file, that row would
// take the place of the built-in one and decide which names the engine's
// vocabulary has in the loaded network. It is passed over: the built-in row
// stays, it is not recorded, and the node of the file is the engine's
// comparison.
TEST_CASE("namespace table: a row that a file holds for the engine's namespace is passed over at load")
{
    const auto& networks = zelph::test::older_networks();
    const auto  network  = networks.find("recorded_engine_row");
    REQUIRE(network != networks.end());

    const fs::path file = temp_file("recorded_engine_row.bin");
    {
        std::ofstream out(file, std::ios::binary | std::ios::trunc);
        out.write(reinterpret_cast<const char*>(network->second.data()), static_cast<std::streamsize>(network->second.size()));
    }

    // The file does hold the row: without it, this case would show nothing.
    {
        kj::ArrayInputStream         input(kj::arrayPtr(network->second.data(), network->second.size()));
        ::capnp::PackedMessageReader read(input);
        const auto                   header = read.getRoot<zelph::network::ZelphImpl>();
        REQUIRE(header.hasNamespaceRows());
        REQUIRE(header.getNamespaceRows().size() == 1);
        REQUIRE(std::string(header.getNamespaceRows()[0].getNamespace().cStr()) == "https://zelph.org/ns#");
        REQUIRE(std::string(header.getNamespaceRows()[0].getPattern().cStr()) == "[a-z]+");
    }

    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    interactive.process(".load \"" + file.string() + "\"");
    fs::remove(file);
    Zelph* const graph = interactive.graph();

    CHECK(text_of(graph->namespace_rows()) == text_of({engine_row}));
    CHECK(graph->recorded_namespace_rows().empty());
    CHECK(graph->map_iri("https://zelph.org/ns#Lt-9").through_row);

    const Node lt = graph->find_iri("https://zelph.org/ns#lt");
    CHECK(lt != 0);
    CHECK(graph->get_name(lt, "zelph") == "zelph:lt");
    CHECK(graph->recorded_namespace_rows().empty());
}
