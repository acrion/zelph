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

#include "network/reasoning.hpp"
#include "test_helpers.hpp"

#include <cstddef>
#include <exception>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

using namespace zelph::test;
using zelph::network::Node;

// ---------------------------------------------------------------------------
// IRI nodes as a script reads them. A text enclosed in angle brackets that
// holds no blank and begins with a scheme followed by a colon is an IRI, and
// so is a bare token whose prefix is predeclared or declared via `.prefix`.
// The IRI constitutes a named node: when no row in the namespace table
// applies, it is the node bearing the full IRI as its name in the language
// <iri>, regardless of the session language. mkdocs/docs/rdf-spec/iris.md and
// the sections "IRIs" and "Prefixes" of mkdocs/docs/rdf-spec/notation.md
// specify it.
// ---------------------------------------------------------------------------

namespace
{
    namespace fs = std::filesystem;

    // The four predeclared prefixes' namespaces.
    const std::string rdf_ns   = "http://www.w3.org/1999/02/22-rdf-syntax-ns#";
    const std::string rdfs_ns  = "http://www.w3.org/2000/01/rdf-schema#";
    const std::string xsd_ns   = "http://www.w3.org/2001/XMLSchema#";
    const std::string zelph_ns = "https://zelph.org/ns#";

    // The backslash in an escape, separated from the letter that follows
    // it: a tool that writes this file could decode a backslash, a "u",
    // and four hexadecimal digits into the character they name, and the
    // test would then read that character rather than the escape.
    const std::string backslash = "\\";

    fs::path write_script(const std::string& name, const std::string& body)
    {
        const auto path = fs::temp_directory_path() / ("zelph_iri_nodes_" + name);
        std::ofstream(path) << body;
        return path;
    }

    // The line that a statement echoes.
    std::string echo(zelph::io::OutputCollector& collector, const zelph::console::Interactive& interactive, const std::string& line)
    {
        collector.clear();
        interactive.process(line);
        return last_out_text(collector);
    }

    // Each line written to the output channel, in order.
    std::vector<std::string> out_lines(const zelph::io::OutputCollector& collector)
    {
        std::vector<std::string> lines;
        for (const auto& event : collector.events())
            if (event.channel == zelph::io::OutputChannel::Out && !event.text.empty()) lines.push_back(event.text);
        return lines;
    }

    // Whether the graph holds the statement `subject predicate object`. False
    // if any of the three components is not a node.
    bool holds(const zelph::console::Interactive& interactive, const Node subject, const Node predicate, const Node object)
    {
        return subject != 0 && predicate != 0 && object != 0
            && interactive.graph()->get_fact_objects(subject, predicate).count(object) == 1;
    }

    // The node associated with a name in a language, `zelph` unless otherwise
    // specified: the session language established for a new session.
    Node named(const zelph::console::Interactive& interactive, const std::string& name, const std::string& lang = "zelph")
    {
        return interactive.graph()->get_node(name, lang);
    }

    // The node associated with an IRI, or 0 if the graph holds none.
    Node iri_node(const zelph::console::Interactive& interactive, const std::string& iri)
    {
        return interactive.graph()->find_iri(iri);
    }

    // The message of the error raised by a line, or "(no error)".
    std::string error_of(const zelph::console::Interactive& interactive, const std::string& line)
    {
        try
        {
            interactive.process(line);
        }
        catch (const std::exception& e)
        {
            return e.what();
        }
        return "(no error)";
    }

    // The prefixes that `.prefix` lists in a session that has declared
    // none of its own.
    const std::vector<std::string> predeclared_listing = {
        "rdf: <" + rdf_ns + ">",
        "rdfs: <" + rdfs_ns + ">",
        "xsd: <" + xsd_ns + ">",
        "zelph: <" + zelph_ns + ">",
    };
}

// --- an IRI between angle brackets -------------------------------------------

// Before IRIs were read, `<http://example.org/alice>` was a list of the
// characters enclosed in brackets. Now it is the node that carries the full
// IRI as its name within the language <iri>, and each IRI appearing in a
// statement -- whether as subject, predicate, or object -- is such a node.
TEST_CASE("iri nodes: <IRI> is the node named by the full IRI in the language <iri>")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    auto* const                 graph = interactive.graph();

    interactive.process("<http://example.org/alice> <http://example.org/knows> <http://example.org/bob>");

    const Node alice = iri_node(interactive, "http://example.org/alice");
    const Node knows = iri_node(interactive, "http://example.org/knows");
    const Node bob   = iri_node(interactive, "http://example.org/bob");
    CHECK(alice != 0);
    CHECK(knows != 0);
    CHECK(bob != 0);
    CHECK(holds(interactive, alice, knows, bob));

    CHECK(graph->get_node("http://example.org/alice", "<iri>") == alice);
    CHECK(graph->get_name(alice, "<iri>", false) == "http://example.org/alice");
    CHECK(graph->get_name(knows, "<iri>", false) == "http://example.org/knows");

    // The IRI is not a name in the session language, and none of its
    // characters became an element of a list.
    CHECK(named(interactive, "http://example.org/alice") == 0);
    CHECK(named(interactive, "h") == 0);
    CHECK(graph->get_name_of_node_size("<iri>") == 3);
}

// An IRI identifies a single resource, so writing it again, in a different
// statement or within another session language, must reach the same node.
// Named in the session language, the same IRI would correspond to one node
// under `.lang en` and a different node under `.lang de`.
TEST_CASE("iri nodes: an IRI is one node however often and under whichever session language it is written")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());

    interactive.process(".lang en");
    interactive.process("<http://example.org/alice> likes tea");
    const Node alice = iri_node(interactive, "http://example.org/alice");
    REQUIRE(alice != 0);

    interactive.process(".lang de");
    interactive.process("<http://example.org/alice> mag tee");
    interactive.process(".lang zelph");
    interactive.process("bob knows <http://example.org/alice>");

    CHECK(iri_node(interactive, "http://example.org/alice") == alice);
    CHECK(holds(interactive, alice, named(interactive, "likes", "en"), named(interactive, "tea", "en")));
    CHECK(holds(interactive, alice, named(interactive, "mag", "de"), named(interactive, "tee", "de")));
    CHECK(holds(interactive, named(interactive, "bob"), named(interactive, "knows"), alice));

    CHECK(named(interactive, "http://example.org/alice", "en") == 0);
    CHECK(named(interactive, "http://example.org/alice", "de") == 0);
    CHECK(interactive.graph()->get_name_of_node_size("<iri>") == 1);
}

// Each location within a statement that takes a value takes an IRI: the parts
// of a nested statement, a set, a collection, the condition and the
// consequence of a rule, the fixed part of a query and its answers, and the
// value under a focus.
TEST_CASE("iri nodes: an IRI stands wherever a value stands")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());

    SUBCASE("in a set, a collection and a nested statement")
    {
        CHECK(echo(collector, interactive, "x p {<http://example.org/a>}") == "x p {<http://example.org/a>}");
        CHECK(echo(collector, interactive, "x q @{<http://example.org/b>}") == "x q @{<http://example.org/b>}");
        CHECK(echo(collector, interactive, "(<http://example.org/c> likes tea) source x") == "(<http://example.org/c> likes tea) source x");
        CHECK(iri_node(interactive, "http://example.org/a") != 0);
        CHECK(iri_node(interactive, "http://example.org/b") != 0);
        CHECK(holds(interactive, iri_node(interactive, "http://example.org/c"), named(interactive, "likes"), named(interactive, "tea")));
    }

    SUBCASE("in the condition and in the consequence of a rule")
    {
        interactive.process("(X <http://example.org/p> Y) => (Y <http://example.org/q> X)");
        interactive.process("a <http://example.org/p> b");
        CHECK(holds(interactive, named(interactive, "b"), iri_node(interactive, "http://example.org/q"), named(interactive, "a")));
    }

    SUBCASE("a rule fires over IRI nodes, which its variables bind")
    {
        interactive.process("(X knows Y) => (Y knows X)");
        interactive.process("<http://example.org/a> knows <http://example.org/b>");
        CHECK(holds(interactive, iri_node(interactive, "http://example.org/b"), named(interactive, "knows"), iri_node(interactive, "http://example.org/a")));
    }

    SUBCASE("in a query, as its fixed part and as an answer")
    {
        interactive.process("<http://example.org/a> knows bob");
        interactive.process("carol knows bob");

        collector.clear();
        interactive.process("<http://example.org/a> knows X");
        CHECK(collect_answers(collector) == std::vector<std::string>{"<http://example.org/a> knows bob"});

        collector.clear();
        interactive.process("X knows bob");
        CHECK(collect_answers(collector).size() == 2);
        CHECK(answers_contain(collector, "<http://example.org/a> knows bob"));
    }

    SUBCASE("under a focus, where the statement evaluates to it")
    {
        CHECK(echo(collector, interactive, "x says (bob trusts *<http://example.org/z>)") == "x says <http://example.org/z>");
        const Node z = iri_node(interactive, "http://example.org/z");
        CHECK(holds(interactive, named(interactive, "bob"), named(interactive, "trusts"), z));
        CHECK(holds(interactive, named(interactive, "x"), named(interactive, "says"), z));
    }

    // A line that evaluates to a focused name produces no echo, because the
    // name is not a statement, and a focused IRI is passed along in the same
    // manner. Passed along as its node, it would be echoed, whereas the name
    // is not.
    SUBCASE("a line that evaluates to a focused IRI echoes nothing, as one that evaluates to a focused name")
    {
        collector.clear();
        interactive.process("x likes *carol");
        const std::vector<std::string> for_name = out_lines(collector);

        collector.clear();
        interactive.process("x likes *<http://example.org/w>");
        CHECK(out_lines(collector) == for_name);
        CHECK(for_name.empty());
        CHECK(holds(interactive, named(interactive, "x"), named(interactive, "likes"), iri_node(interactive, "http://example.org/w")));
    }
}

// A list takes IRIs as its elements, present at its edges as well as
// interspersed among other elements, and a list of IRIs alone is written with a
// blank within its brackets, which maintains the separation between its first
// "<" and the "<" of the first IRI.
TEST_CASE("iri nodes: a list holds IRIs as its elements")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());

    CHECK(echo(collector, interactive, "recipe ingredients < flour <http://example.org/sugar> eggs >") == "recipe ingredients <flour <http://example.org/sugar> eggs>");
    CHECK(iri_node(interactive, "http://example.org/sugar") != 0);

    CHECK(echo(collector, interactive, "x p < <http://example.org/a> <http://example.org/b> >") == "x p < <http://example.org/a> <http://example.org/b> >");
    CHECK(iri_node(interactive, "http://example.org/a") != 0);
    CHECK(iri_node(interactive, "http://example.org/b") != 0);
}

// Only a text that holds no blank and begins with a scheme followed by a
// colon is an IRI. Everything else enclosed in angle brackets remains as it
// was before IRIs were read: with blanks, a node list; without them, a
// compact list of characters. Treated as IRIs, these lists would constitute
// errors, as none of them qualifies as a valid IRI.
TEST_CASE("iri nodes: between angle brackets, a text with a blank or without a scheme keeps its meaning")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());

    CHECK(echo(collector, interactive, "x p <a b c>") == "x p <a b c>");

    // A scheme followed by its colon, yet a blank after them: a node
    // list, with its first element being the name it has always been.
    CHECK(echo(collector, interactive, "x p <a:b c>") == "x p <a:b c>");
    CHECK(named(interactive, "a:b") != 0);

    // No colon, a digit appearing first, a quotation mark appearing first,
    // a digit positioned before the colon: compact lists.
    CHECK(echo(collector, interactive, "x p <foo>") == "x p <o o f>");
    CHECK(echo(collector, interactive, "x p <12>") == "x p <2 1>");
    CHECK(echo(collector, interactive, "x p <\"v\"@en>") == "x p <n e @ \"\\\"\" v \"\\\"\">");
    CHECK(echo(collector, interactive, "x p <1:a>") == "x p <a \":\" 1>");

    CHECK(interactive.graph()->get_name_of_node_size("<iri>") == 0);
}

// The scheme is that defined by RFC 3986, a letter followed by letters,
// digits, "+", "-" and ".", with no further requirements imposed: `<a:b>` is
// the IRI with the scheme `a`, and `<wd:Q42>` the IRI with the scheme `wd`,
// as Turtle reads them. `<wd:Q42>` is not the Wikidata item, which is `Q42`
// under `.lang wikidata`.
TEST_CASE("iri nodes: <a:b> and <wd:Q42> are IRIs whatever their scheme")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());

    interactive.process("x p <a:b>");
    const Node ab = iri_node(interactive, "a:b");
    CHECK(ab != 0);
    CHECK(holds(interactive, named(interactive, "x"), named(interactive, "p"), ab));

    interactive.process("x p <q+1.v-2:c>");
    CHECK(iri_node(interactive, "q+1.v-2:c") != 0);

    interactive.process(".lang wikidata");
    interactive.process("y p <wd:Q42>");
    const Node wd = iri_node(interactive, "wd:Q42");
    CHECK(wd != 0);
    CHECK(interactive.graph()->get_name(wd, "<iri>", false) == "wd:Q42");
    CHECK(named(interactive, "Q42", "wikidata") == 0);
    CHECK(named(interactive, "wd:Q42", "wikidata") == 0);
}

// A text that begins as an IRI commits to being one: when it is none, the line
// is an error that names the text and explains the reason, and it is never
// read as the list of its characters it previously was. The error comes from
// reading the line, before any construction, so the names written in front of
// the IRI leave no node behind either.
TEST_CASE("iri nodes: a text that begins as an IRI and is none is an error that names it")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    auto* const                 graph  = interactive.graph();
    const auto                  before = graph->count();

    const auto refused = [&](const std::string& line, const std::string& text, const std::string& why)
    {
        CAPTURE(line);
        const std::string message = error_of(interactive, line);
        CHECK(message.find("\"" + text + "\" is not an IRI: " + why) != std::string::npos);
    };

    SUBCASE("a character that Turtle excludes from an IRI")
    {
        refused("fresh1 p <http://example.org/a{b>", "<http://example.org/a{b>", "\"{\" cannot stand in an IRI.");
        refused("<http://example.org/a}b> p fresh2", "<http://example.org/a}b>", "\"}\" cannot stand in an IRI.");
        refused("fresh3 <http://example.org/a|b> y", "<http://example.org/a|b>", "\"|\" cannot stand in an IRI.");
        refused("fresh4 p <http://example.org/a^b>", "<http://example.org/a^b>", "\"^\" cannot stand in an IRI.");
        refused("fresh5 p <http://example.org/a`b>", "<http://example.org/a`b>", "\"`\" cannot stand in an IRI.");
        refused("fresh6 p <http://example.org/a<b>", "<http://example.org/a<b>", "\"<\" cannot stand in an IRI.");
        refused("fresh7 p <http://example.org/a\"b>", "<http://example.org/a\"b>", "\"\"\" cannot stand in an IRI.");
    }

    SUBCASE("a backslash escape other than the two that an IRI knows")
    {
        refused("fresh1 p <http://example.org/a" + backslash + "nb>", "<http://example.org/a" + backslash + "nb>", "the only escapes of an IRI are");
        refused("fresh2 p <http://example.org/a" + backslash + backslash + "b>", "<http://example.org/a" + backslash + backslash + "b>", "the only escapes of an IRI are");
    }

    SUBCASE("an escape without its hexadecimal digits")
    {
        refused("fresh1 p <http://example.org/a" + backslash + "u12>", "<http://example.org/a" + backslash + "u12>", "the escape \"" + backslash + "u12\" lacks hexadecimal digits.");
        refused("fresh2 p <http://example.org/a" + backslash + "U0001F60>", "<http://example.org/a" + backslash + "U0001F60>", "the escape \"" + backslash + "U0001F60\" lacks hexadecimal digits.");
        refused("fresh3 p <http://example.org/a" + backslash + "u00g9>", "<http://example.org/a" + backslash + "u00g9>", "the escape \"" + backslash + "u00g9\" holds a character that is no hexadecimal digit.");
    }

    SUBCASE("an escape that names a character an IRI cannot hold")
    {
        refused("fresh1 p <http://example.org/a" + backslash + "u0020>", "<http://example.org/a" + backslash + "u0020>", "the escape \"" + backslash + "u0020\" names U+0020, which cannot stand in an IRI.");
        refused("fresh2 p <http://example.org/a" + backslash + "u003C>", "<http://example.org/a" + backslash + "u003C>", "the escape \"" + backslash + "u003C\" names \"<\", which cannot stand in an IRI.");
        refused("fresh3 p <http://example.org/a" + backslash + "U0000007B>", "<http://example.org/a" + backslash + "U0000007B>", "the escape \"" + backslash + "U0000007B\" names \"{\", which cannot stand in an IRI.");
    }

    SUBCASE("an escape that names no character: a surrogate, or a value above U+10FFFF")
    {
        refused("fresh1 p <http://example.org/a" + backslash + "uD800>", "<http://example.org/a" + backslash + "uD800>", "the escape \"" + backslash + "uD800\" names no character.");
        refused("fresh2 p <http://example.org/a" + backslash + "uDFFF>", "<http://example.org/a" + backslash + "uDFFF>", "the escape \"" + backslash + "uDFFF\" names no character.");
        refused("fresh3 p <http://example.org/a" + backslash + "U00110000>", "<http://example.org/a" + backslash + "U00110000>", "the escape \"" + backslash + "U00110000\" names no character.");
    }

    SUBCASE("a text that is no valid UTF-8")
    {
        // A sequence that concludes prematurely, a byte that never begins
        // one, and an overlong form of "A".
        refused("fresh1 p <http://example.org/a\xC3>", "<http://example.org/a\xC3>", "it is not valid UTF-8.");
        refused("fresh2 p <http://example.org/a\xFF"
                "b>",
                "<http://example.org/a\xFF"
                "b>",
                "it is not valid UTF-8.");
        refused("fresh3 p <http://example.org/a\xC1\x81>", "<http://example.org/a\xC1\x81>", "it is not valid UTF-8.");
    }

    CHECK(graph->count() == before);
    CHECK(graph->get_name_of_node_size("<iri>") == 0);
}

// Turtle's IRIREF recognizes two types of escapes: a "u" followed by four
// hexadecimal digits, and a "U" followed by eight hexadecimal digits, each
// representing the character it denotes. The IRI constructed from either form
// is the one with that character written directly, meaning both
// representations reach the same node, and the node's name holds the
// character, not the escape sequence.
TEST_CASE("iri nodes: the two escapes give the node of the character they name")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());

    const std::string cafe    = "http://example.org/caf\xC3\xA9";
    const std::string smiling = "http://example.org/\xF0\x9F\x98\x80";

    interactive.process("<" + cafe + "> p x");
    interactive.process("<" + smiling + "> p x");
    interactive.process("<http://example.org/A> p x");
    const Node e_acute = iri_node(interactive, cafe);
    const Node emoji   = iri_node(interactive, smiling);
    const Node letter  = iri_node(interactive, "http://example.org/A");
    REQUIRE(e_acute != 0);
    REQUIRE(emoji != 0);
    REQUIRE(letter != 0);

    interactive.process("<http://example.org/caf" + backslash + "u00E9> q y");
    interactive.process("<http://example.org/caf" + backslash + "u00e9> r y");
    interactive.process("<http://example.org/" + backslash + "U0001F600> q y");
    interactive.process("<http://example.org/" + backslash + "u0041> q y");

    const Node q = named(interactive, "q");
    const Node y = named(interactive, "y");
    CHECK(holds(interactive, e_acute, q, y));
    CHECK(holds(interactive, e_acute, named(interactive, "r"), y));
    CHECK(holds(interactive, emoji, q, y));
    CHECK(holds(interactive, letter, q, y));

    CHECK(interactive.graph()->get_name(e_acute, "<iri>", false) == cafe);
    CHECK(interactive.graph()->get_name_of_node_size("<iri>") == 3);
}

// --- prefixed names ----------------------------------------------------------

// Four prefixes are predeclared in every session and every script: `rdf:`,
// `rdfs:` and `xsd:` with the IRIs assigned to them by the W3C, and `zelph:`
// for the vocabulary of the engine. Under `.lang en` each such token
// formerly served as an English name; now it is the node corresponding to
// its IRI, and none of them functions as a name in the session language.
TEST_CASE("iri nodes: each predeclared prefix stands for its namespace")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    interactive.process(".lang en");

    interactive.process("s rdf:type c");
    interactive.process("s rdfs:label o");
    interactive.process("s p xsd:integer");
    interactive.process("a zelph:lt b");

    const Node s = named(interactive, "s", "en");
    CHECK(holds(interactive, s, iri_node(interactive, rdf_ns + "type"), named(interactive, "c", "en")));
    CHECK(holds(interactive, s, iri_node(interactive, rdfs_ns + "label"), named(interactive, "o", "en")));
    CHECK(holds(interactive, s, named(interactive, "p", "en"), iri_node(interactive, xsd_ns + "integer")));

    // The namespace of `zelph:` possesses a row in the namespace table from
    // the start, which maps it to the names within the engine's vocabulary.
    const Node lt = iri_node(interactive, zelph_ns + "lt");
    CHECK(lt != 0);
    CHECK(lt == named(interactive, "zelph:lt", "zelph"));
    CHECK(holds(interactive, named(interactive, "a", "en"), lt, named(interactive, "b", "en")));

    for (const char* token : {"rdf:type", "rdfs:label", "xsd:integer", "zelph:lt"})
    {
        CAPTURE(token);
        CHECK(named(interactive, token, "en") == 0);
    }
}

// A prefixed name reaches the same node in every session language, and that
// node is the one corresponding to the full IRI written within angle brackets.
TEST_CASE("iri nodes: rdfs:label is the node of its full IRI under every session language")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());

    interactive.process("s0 <" + rdfs_ns + "label> o0");
    const Node label = iri_node(interactive, rdfs_ns + "label");
    REQUIRE(label != 0);

    for (const char* lang : {"zelph", "en", "de", "wikidata"})
    {
        CAPTURE(lang);
        interactive.process(std::string(".lang ") + lang);
        interactive.process("s rdfs:label o");
        CHECK(holds(interactive, named(interactive, "s", lang), label, named(interactive, "o", lang)));
        CHECK(named(interactive, "rdfs:label", lang) == 0);
    }
    CHECK(iri_node(interactive, rdfs_ns + "label") == label);
}

// The comparison `zelph:lt` is recognized through its node, which bears a name
// within the `zelph` language. When typed under `.lang en` before the prefix
// `zelph:` was predeclared, the token served as an English name for a node of
// its own, and a rule written with it silently never fired: the flaw that the
// specification names and the predeclared prefix removes. A session that
// compares numbers writes it without any additional IRI, and its IRI lies
// within the engine's own namespace, so it brings no module: the namespace
// table holds the engine's row exclusively thereafter.
TEST_CASE("iri nodes: zelph:lt typed under .lang en is the engine's comparison, and a rule written with it fires")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    interactive.process(".import decimal-arithmetic");
    interactive.process(".lang en");

    process_lines(interactive, R"(
a v &3
b v &5
(X v A, Y v B, A zelph:lt B) => (X below Y)
)");
    CHECK(janet_value(collector, interactive, R"((zelph/exists "a" "below" "b"))") == "true");
    CHECK(janet_value(collector, interactive, R"((zelph/exists "b" "below" "a"))") == "false");
    CHECK(named(interactive, "zelph:lt", "en") == 0);
    CHECK(named(interactive, "zelph:lt", "zelph") != 0);
    CHECK(interactive.graph()->namespace_rows().size() == 1);
}

// The prefix `zelph:` belongs to the engine, and a script does not introduce
// any name of its own beneath it, regardless of how the name is written:
// either as a token with the prefix or as the IRI within angle brackets,
// under any session language, in a statement, in a rule, or via `zelph/iri`.
// Two scenarios illustrate what the refusal prevents. A rule over
// `zelph:lexical` would create the node that a later engine reads as the
// name of its own condition. And `zelph:closure` would not refer to the
// engine's `closure`, which carries no prefix, but instead to a distinct
// node alongside it that no path condition reads.
TEST_CASE("iri nodes: a script introduces no name of its own under the prefix zelph:")
{
    const std::string belongs = "names nothing of the engine's vocabulary: the namespace <https://zelph.org/ns#> and its prefix \"zelph:\" belong to the engine, and no script, module or "
                                "program introduces a name of its own there.";

    for (const std::string lang : {"zelph", "en"})
    {
        CAPTURE(lang);
        zelph::io::OutputCollector  collector;
        zelph::console::Interactive interactive(collector.sink());
        interactive.process(".lang " + lang);

        CHECK_THROWS_WITH(interactive.process("x zelph:foo y"), doctest::Contains(("<" + zelph_ns + "foo> " + belongs).c_str()));
        CHECK_THROWS_WITH(interactive.process("zelph:foo p y"), doctest::Contains(("<" + zelph_ns + "foo> " + belongs).c_str()));
        CHECK_THROWS_WITH(interactive.process("x p zelph:closure"), doctest::Contains(("<" + zelph_ns + "closure> " + belongs).c_str()));
        CHECK_THROWS_WITH(interactive.process("(X zelph:lexical L) => (X has L)"), doctest::Contains(("<" + zelph_ns + "lexical> " + belongs).c_str()));
        CHECK_THROWS_WITH(interactive.process("x p <" + zelph_ns + "foo>"), doctest::Contains(("<" + zelph_ns + "foo> " + belongs).c_str()));
        CHECK_THROWS_WITH(interactive.process("x p <" + zelph_ns + "a_b>"), doctest::Contains(("<" + zelph_ns + "a_b> " + belongs).c_str()));
        CHECK_THROWS_WITH(interactive.process("%(zelph/iri \"" + zelph_ns + "foo\")"), doctest::Contains(("<" + zelph_ns + "foo> " + belongs).c_str()));

        for (const char* const name : {"zelph:foo", "zelph:closure", "zelph:lexical"})
        {
            CAPTURE(name);
            CHECK(named(interactive, name, "zelph") == 0);
            CHECK(named(interactive, name, lang) == 0);
        }
        CHECK(iri_node(interactive, zelph_ns + "foo") == 0);
        CHECK(iri_node(interactive, zelph_ns + "a_b") == 0);
        CHECK(named(interactive, zelph_ns + "a_b", "<iri>") == 0);

        // The names known to the engine remain unchanged.
        CHECK_NOTHROW(interactive.process("a zelph:lt b"));
        CHECK(holds(interactive, named(interactive, "a", lang), named(interactive, "zelph:lt", "zelph"), named(interactive, "b", lang)));
    }
}

// A text enclosed in quotation marks serves as a name within the session
// language. When operating under `.lang zelph`, that language is the one
// whose prefix the engine reserves, so a quoted name under that prefix is
// refused there just as the token is, and likewise the string that a
// function for Janet takes as a name. In any other session language, the
// same quoted text functions as a standard name of that language, which
// does not reserve anything.
TEST_CASE("iri nodes: a quoted name under the prefix zelph: is refused in the language zelph and a name in every other")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());

    const std::string belongs = "\"zelph:foo\" names nothing of the engine's vocabulary: in the language \"zelph\" the prefix \"zelph:\" belongs to the engine, and no script, module or "
                                "program introduces a name of its own under it.";

    SUBCASE("under .lang zelph")
    {
        CHECK_THROWS_WITH(interactive.process("x \"zelph:foo\" y"), doctest::Contains(belongs.c_str()));
        CHECK_THROWS_WITH(interactive.process("x p \"zelph:foo\""), doctest::Contains(belongs.c_str()));
        CHECK_THROWS_WITH(interactive.process(R"(%(zelph/fact "x" "zelph:foo" "y"))"), doctest::Contains(belongs.c_str()));
        CHECK_THROWS_WITH(interactive.process(R"(%(zelph/resolve "zelph:foo"))"), doctest::Contains(belongs.c_str()));
        CHECK(named(interactive, "zelph:foo") == 0);

        // The engine's name, enclosed in quotation marks, is the engine's node.
        CHECK_NOTHROW(interactive.process("a \"zelph:lt\" b"));
        CHECK(named(interactive, "zelph:lt") == iri_node(interactive, zelph_ns + "lt"));
    }

    SUBCASE("under .lang en")
    {
        interactive.process(".lang en");
        CHECK_NOTHROW(interactive.process("x \"zelph:foo\" y"));
        CHECK(named(interactive, "zelph:foo", "en") != 0);
        CHECK(named(interactive, "zelph:foo", "zelph") == 0);
        CHECK(iri_node(interactive, zelph_ns + "foo") == 0);

        // Naming the language zelph from there is refused regardless.
        CHECK_THROWS_WITH(interactive.process(R"(%(zelph/resolve "zelph:foo" "zelph"))"), doctest::Contains(belongs.c_str()));
        CHECK(named(interactive, "zelph:foo", "zelph") == 0);
    }
}

// `.name` gives no name under the prefix either, and it refuses before creating
// the node that would have carried the name: a refusal occurring after the
// creation left that node behind under its name in the session language.
TEST_CASE("iri nodes: .name gives no name under the prefix zelph: and creates no node for one")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());

    const std::string name_belongs = "\"zelph:foo\" names nothing of the engine's vocabulary: in the language \"zelph\" the prefix \"zelph:\" belongs to the engine";
    const std::string iri_belongs  = "<" + zelph_ns + "foo> names nothing of the engine's vocabulary: the namespace <" + zelph_ns + "> and its prefix \"zelph:\" belong to the engine";

    SUBCASE("as the new name of a node, under .lang zelph")
    {
        interactive.process("x p y");
        CHECK_THROWS_WITH(interactive.process(".name x zelph:foo"), doctest::Contains(name_belongs.c_str()));
        CHECK(named(interactive, "x") != 0);
        CHECK(named(interactive, "zelph:foo") == 0);
    }

    SUBCASE("as a name in the language zelph, from another session language")
    {
        process_lines(interactive, ".lang en\nx p y");
        CHECK_THROWS_WITH(interactive.process(".name x zelph zelph:foo"), doctest::Contains(name_belongs.c_str()));
        CHECK_THROWS_WITH(interactive.process(".name fresh zelph zelph:foo"), doctest::Contains(name_belongs.c_str()));
        CHECK(named(interactive, "fresh", "en") == 0);
        CHECK(named(interactive, "zelph:foo", "zelph") == 0);
    }

    SUBCASE("as the node, written with the prefix")
    {
        process_lines(interactive, ".lang de\nfoo p y\n.lang en");
        const Node foo = named(interactive, "foo", "de");
        CHECK_THROWS_WITH(interactive.process(".name zelph:foo de fresh"), doctest::Contains(iri_belongs.c_str()));
        CHECK(named(interactive, "fresh", "de") == 0);
        CHECK_THROWS_WITH(interactive.process(".name zelph:foo de foo"), doctest::Contains(name_belongs.c_str()));
        CHECK(named(interactive, "foo", "de") == foo);
        CHECK(named(interactive, "zelph:foo", "zelph") == 0);
    }
}

// A token counts as a prefixed name solely when its prefix is in force. Every
// other token containing a colon stays the name it has always been, so
// `wd:Q42` and `p:P2738` typed under `.lang wikidata` continue to refer to the
// nodes they currently name, and a prefix that merely begins like a
// predeclared one, or differs from it in case, does not declare anything.
TEST_CASE("iri nodes: a token whose prefix is not in force stays the name it was")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    interactive.process(".lang wikidata");

    process_lines(interactive, R"(
wd:Q42 P31 Q5
p:P2738 q x
ex:alice knows bob
rdfx:a s t
RDF:type s t
xsd2:b s t
)");

    for (const char* token : {"wd:Q42", "p:P2738", "ex:alice", "rdfx:a", "RDF:type", "xsd2:b"})
    {
        CAPTURE(token);
        CHECK(named(interactive, token, "wikidata") != 0);
    }
    CHECK(iri_node(interactive, "wd:Q42") == 0);
    CHECK(interactive.graph()->get_name_of_node_size("<iri>") == 0);
}

// A text enclosed in quotation marks constitutes a name, as every such text
// does, even when it begins with a prefix in force. This is the method for
// writing a name like "rdf:type" in the session language, and this is also how
// such a name appears when printed.
TEST_CASE("iri nodes: in quotes a prefixed name is a name")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());

    interactive.process("\"rdf:type\" p x");
    interactive.process("x \"rdfs:label\" y");
    CHECK(holds(interactive, named(interactive, "rdf:type"), named(interactive, "p"), named(interactive, "x")));
    CHECK(holds(interactive, named(interactive, "x"), named(interactive, "rdfs:label"), named(interactive, "y")));

    interactive.process(".prefix ex: <http://example.org/>");
    interactive.process("\"ex:a\" q z");
    CHECK(holds(interactive, named(interactive, "ex:a"), named(interactive, "q"), named(interactive, "z")));

    interactive.process(".lang en");
    interactive.process("m \"zelph:lt\" n");
    CHECK(named(interactive, "zelph:lt", "en") != 0);
    CHECK(named(interactive, "zelph:lt", "zelph") == 0);

    CHECK(interactive.graph()->get_name_of_node_size("<iri>") == 0);
}

// After a prefix in force, what comes must be a local name as Turtle defines it
// following a prefix. A token starting with such a prefix and then continuing
// with anything else is an error that names the token, before any part of its
// line is built: read as a name, it would silently transform into a node of the
// session language for a token the author meant as an IRI.
TEST_CASE("iri nodes: a prefixed name whose rest is no local name is an error that names the token")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    auto* const                 graph = interactive.graph();
    interactive.process(".prefix ex: <http://example.org/>");
    const auto before = graph->count();

    CHECK(error_of(interactive, "fresh1 rdf:a/b fresh2").find("\"rdf:a/b\" is not a prefixed name: the prefix \"rdf:\" stands for <" + rdf_ns + ">, and \"a/b\" is no local name") != std::string::npos);
    CHECK(error_of(interactive, "rdfs:.a p fresh3").find("\"rdfs:.a\" is not a prefixed name") != std::string::npos);
    CHECK(error_of(interactive, "fresh4 p xsd:a.").find("\"xsd:a.\" is not a prefixed name") != std::string::npos);
    CHECK(error_of(interactive, "fresh5 p ex:a~b").find("\"ex:a~b\" is not a prefixed name: the prefix \"ex:\" stands for <http://example.org/>") != std::string::npos);

    CHECK(graph->count() == before);
}

// A prefix followed by nothing is the IRI that the prefix stands for, as in
// Turtle, where `ex:` is a prefixed name with an empty local name.
TEST_CASE("iri nodes: an empty local name is the namespace IRI itself")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());

    interactive.process(".prefix ex: <http://example.org/>");
    interactive.process("ex: p x");
    interactive.process("x q rdf:");
    CHECK(holds(interactive, iri_node(interactive, "http://example.org/"), named(interactive, "p"), named(interactive, "x")));
    CHECK(holds(interactive, named(interactive, "x"), named(interactive, "q"), iri_node(interactive, rdf_ns)));
}

// A transitive path marker follows a predicate written as an IRI just as it
// follows a name: after the closing bracket of an IRI, or after a prefixed
// name, where it is separated before the prefix is expanded. Both conditions
// walk the predicate that the IRI represents, in a query and in a rule.
TEST_CASE("iri nodes: a path marker behind a predicate that is an IRI makes a path condition")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    process_lines(interactive, R"(
.prefix ex: <http://example.org/>
a <http://example.org/part> b
b ex:part c
)");

    SUBCASE("behind an IRI between angle brackets")
    {
        collector.clear();
        interactive.process("a <http://example.org/part>⁺ X");
        CHECK(collect_answers(collector).size() == 2);
        CHECK(answers_contain(collector, "a <http://example.org/part>⁺ c"));

        collector.clear();
        interactive.process("a <http://example.org/part>∗ X");
        CHECK(collect_answers(collector).size() == 3);
    }

    SUBCASE("behind a prefixed name")
    {
        collector.clear();
        interactive.process("a ex:part⁺ X");
        CHECK(collect_answers(collector).size() == 2);
        CHECK(answers_contain(collector, "a <http://example.org/part>⁺ c"));

        collector.clear();
        interactive.process("X ex:part∗ c");
        CHECK(collect_answers(collector).size() == 3);
    }

    SUBCASE("in the condition of a rule")
    {
        interactive.process("(X ~ start, X <http://example.org/part>⁺ Y) => (X reaches Y)");
        interactive.process("(X ~ start, X ex:part⁺ Y) => (X arrives Y)");
        interactive.process("a ~ start");
        CHECK(holds(interactive, named(interactive, "a"), named(interactive, "reaches"), named(interactive, "c")));
        CHECK(holds(interactive, named(interactive, "a"), named(interactive, "arrives"), named(interactive, "c")));
    }
}

// Behind a predicate, a path marker turns the statement into a path condition.
// Behind an IRI located elsewhere, it would mean nothing, and ignored when the
// line is read, it would silently convey a meaning different from what was
// written, so it is an error that names the IRI with its marker.
TEST_CASE("iri nodes: a path marker behind an IRI that is no predicate is an error")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    auto* const                 graph  = interactive.graph();
    const auto                  before = graph->count();

    const std::string where = "carries a path marker, and a path marker follows the predicate of a statement only.";
    CHECK(error_of(interactive, "<http://example.org/a>⁺ p fresh1").find("\"<http://example.org/a>⁺\" " + where) != std::string::npos);
    CHECK(error_of(interactive, "fresh2 p <http://example.org/a>∗").find("\"<http://example.org/a>∗\" " + where) != std::string::npos);
    CHECK(error_of(interactive, "fresh3 p < y <http://example.org/a>⁺ >").find("\"<http://example.org/a>⁺\" " + where) != std::string::npos);

    CHECK(graph->count() == before);
    CHECK(graph->get_name_of_node_size("<iri>") == 0);
}

// The self-fact sugar `:pred x` represents the statement `x pred x`, and a
// predicate that is a prefixed name is the IRI there, just as it is in every
// other context. Interpreted as a name, `:ex:p x` would assert something
// regarding a node named "ex:p" that no other line of the script reaches.
TEST_CASE("iri nodes: the self-fact sugar with a prefixed predicate states x pred x over the IRI node")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());

    interactive.process(".prefix ex: <http://example.org/>");
    interactive.process(":ex:p x");
    interactive.process(":rdfs:seeAlso y");

    const Node x = named(interactive, "x");
    const Node y = named(interactive, "y");
    CHECK(holds(interactive, x, iri_node(interactive, "http://example.org/p"), x));
    CHECK(holds(interactive, y, iri_node(interactive, rdfs_ns + "seeAlso"), y));
    CHECK(named(interactive, "ex:p") == 0);
    CHECK(named(interactive, "rdfs:seeAlso") == 0);
}

// --- .prefix -----------------------------------------------------------------

// `.prefix ex: <IRI>` declares a prefix, and the lines behind it read every
// token that begins with it as the IRI it stands for.
TEST_CASE("iri nodes: .prefix declares a prefix that the lines behind it read")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());

    interactive.process("ex:before p x");
    interactive.process(".prefix ex: <http://example.org/>");
    interactive.process("ex:alice ex:knows ex:bob");

    CHECK(holds(interactive, iri_node(interactive, "http://example.org/alice"), iri_node(interactive, "http://example.org/knows"), iri_node(interactive, "http://example.org/bob")));
    CHECK(named(interactive, "ex:alice") == 0);

    // The line in front of the declaration wrote a name.
    CHECK(named(interactive, "ex:before") != 0);
    CHECK(iri_node(interactive, "http://example.org/before") == 0);
}

// `.prefix ex:` shows what a prefix stands for, and `.prefix` by itself
// outputs every prefix in force for its line, the predeclared ones first
// followed by those of the session in the order of their names, each appearing
// in the form in which it is declared.
TEST_CASE("iri nodes: .prefix shows a prefix, and alone lists all in force, the predeclared first")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());

    collector.clear();
    interactive.process(".prefix");
    CHECK(out_lines(collector) == predeclared_listing);

    interactive.process(".prefix ex: <http://example.org/>");
    interactive.process(".prefix ab: <http://ab.example/>");
    collector.clear();
    interactive.process(".prefix");
    std::vector<std::string> expected = predeclared_listing;
    expected.push_back("ab: <http://ab.example/>");
    expected.push_back("ex: <http://example.org/>");
    CHECK(out_lines(collector) == expected);

    collector.clear();
    interactive.process(".prefix ex:");
    CHECK(out_lines(collector) == std::vector<std::string>{"ex: <http://example.org/>"});

    collector.clear();
    interactive.process(".prefix xsd:");
    CHECK(out_lines(collector) == std::vector<std::string>{"xsd: <" + xsd_ns + ">"});
}

// What `.prefix` cannot declare is refused with a message explaining the
// reason, and the prefixes in force remain unchanged. A predeclared prefix
// keeps its IRI, since what zelph prints using it must read back as the same
// node in every script. The empty prefix applies only behind "^^", within
// the datatype of a literal, and is refused for that reason as long as the
// engine reads no literals: a refusal that named the self-fact prefix
// instead would have informed the reader that the empty prefix can never be
// declared.
TEST_CASE("iri nodes: .prefix refuses what it cannot declare, and the prefixes in force stay")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());

    SUBCASE("a predeclared prefix for another IRI")
    {
        CHECK_THROWS_WITH(interactive.process(".prefix rdf: <http://example.org/>"),
                          doctest::Contains("The prefix \"rdf:\" is predeclared in every script and stands for <" + rdf_ns + ">; it cannot be declared for another IRI."));
        CHECK_THROWS_WITH(interactive.process(".prefix zelph: <http://example.org/>"), doctest::Contains("The prefix \"zelph:\" is predeclared"));

        interactive.process("s rdf:type c");
        CHECK(holds(interactive, named(interactive, "s"), iri_node(interactive, rdf_ns + "type"), named(interactive, "c")));
        CHECK(iri_node(interactive, "http://example.org/type") == 0);
    }

    SUBCASE("the empty prefix, and a prefix that Turtle does not accept")
    {
        CHECK_THROWS_WITH(interactive.process(".prefix : <http://example.org/>"),
                          doctest::Contains("The empty prefix cannot be declared: it applies behind \"^^\" only, in the datatype of a literal, and this engine does not read literals yet."));
        CHECK_THROWS_WITH(interactive.process(".prefix 1x: <http://example.org/>"), doctest::Contains("\"1x\" cannot be a prefix"));
        CHECK_THROWS_WITH(interactive.process(".prefix _x: <http://example.org/>"), doctest::Contains("\"_x\" cannot be a prefix"));
        CHECK_THROWS_WITH(interactive.process(".prefix x.: <http://example.org/>"), doctest::Contains("\"x.\" cannot be a prefix"));
    }

    SUBCASE("an IRI that is not written between angle brackets, or is no absolute IRI")
    {
        CHECK_THROWS_WITH(interactive.process(".prefix ex: http://example.org/"), doctest::Contains("Command .prefix: the IRI is written between angle brackets."));
        CHECK_THROWS_WITH(interactive.process(".prefix ex: <example.org/>"), doctest::Contains("\"<example.org/>\" is not an IRI: it does not begin with a scheme and a colon."));
        CHECK_THROWS_WITH(interactive.process(".prefix ex: <http://example.org/{x}/>"), doctest::Contains("\"<http://example.org/{x}/>\" is not an IRI: \"{\" cannot stand in an IRI."));

        interactive.process("ex:a p x");
        CHECK(named(interactive, "ex:a") != 0);
    }

    SUBCASE("a prefix that is not declared, asked for")
    {
        CHECK_THROWS_WITH(interactive.process(".prefix ex:"), doctest::Contains("Command .prefix: the prefix \"ex:\" is not declared."));
    }

    SUBCASE("a prefix without its colon, and more than two arguments")
    {
        CHECK_THROWS_WITH(interactive.process(".prefix ex <http://example.org/>"), doctest::Contains("Command .prefix: a prefix is written with its colon"));
        CHECK_THROWS_WITH(interactive.process(".prefix ex: <http://example.org/> more"), doctest::Contains("Command .prefix: expected at most two arguments."));

        interactive.process("ex:a p x");
        CHECK(named(interactive, "ex:a") != 0);
    }

    collector.clear();
    interactive.process(".prefix");
    CHECK(out_lines(collector) == predeclared_listing);
}

// A script may declare a predeclared prefix for the IRI it stands for, just
// as a Turtle document it was copied from does. That changes nothing and
// constitutes no error, and the prefix remains listed only once.
TEST_CASE("iri nodes: a predeclared prefix declared for its own IRI is accepted")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());

    CHECK_NOTHROW(interactive.process(".prefix rdf: <" + rdf_ns + ">"));
    CHECK_NOTHROW(interactive.process(".prefix zelph: <" + zelph_ns + ">"));

    collector.clear();
    interactive.process(".prefix");
    CHECK(out_lines(collector) == predeclared_listing);
}

// A prefix may be declared again for a different IRI, and from that line onward
// it stands for the new one. The statements written prior retain the nodes they
// originally wrote.
TEST_CASE("iri nodes: a prefix declared again stands for the new IRI from that line on")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());

    interactive.process(".prefix ex: <http://a.example/>");
    interactive.process("ex:x p y");
    interactive.process(".prefix ex: <http://b.example/>");
    interactive.process("ex:x q y");

    const Node first  = iri_node(interactive, "http://a.example/x");
    const Node second = iri_node(interactive, "http://b.example/x");
    CHECK(first != second);
    CHECK(holds(interactive, first, named(interactive, "p"), named(interactive, "y")));
    CHECK(holds(interactive, second, named(interactive, "q"), named(interactive, "y")));
    CHECK_FALSE(holds(interactive, first, named(interactive, "q"), named(interactive, "y")));

    collector.clear();
    interactive.process(".prefix ex:");
    CHECK(out_lines(collector) == std::vector<std::string>{"ex: <http://b.example/>"});
}

// zelph/prefix is the Janet form of `.prefix`: it declares for the document
// associated with the line that calls it, and refuses what `.prefix` refuses.
TEST_CASE("iri nodes: zelph/prefix declares a prefix as .prefix does")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());

    interactive.process(R"(%(zelph/prefix "ex" "http://example.org/"))");
    interactive.process("ex:a p b");
    CHECK(iri_node(interactive, "http://example.org/a") != 0);
    CHECK(named(interactive, "ex:a") == 0);

    CHECK_THROWS_WITH(interactive.process(R"(%(zelph/prefix "rdf" "http://example.org/"))"), doctest::Contains("The prefix \"rdf:\" is predeclared"));

    SUBCASE("called in a module, it declares for the module alone")
    {
        const auto module = write_script("janet_prefix.zph", "%(zelph/prefix \"ey\" \"http://example.org/y/\")\ney:in p x\n");
        interactive.process(".import " + module.string());
        CHECK(iri_node(interactive, "http://example.org/y/in") != 0);

        interactive.process("ey:out p x");
        CHECK(named(interactive, "ey:out") != 0);
        CHECK(iri_node(interactive, "http://example.org/y/out") == 0);
        fs::remove(module);
    }
}

// zelph/prefix refuses an IRI that is not absolute, just as `.prefix`
// does. A prefix represents the beginning of an absolute IRI, so a prefix
// declared for "foo" would make every token written with it into a text
// that is not an IRI, and the error would only become apparent at the
// lines using the prefix, far from the declaration that caused it. The
// declaration is refused at the point it is made, and the token remains
// the name it was.
TEST_CASE("iri nodes: zelph/prefix refuses a text that is no absolute IRI")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());

    // The message gives both conditions, as either might be the one that
    // fails: a text with a scheme can still hold a character that no IRI
    // holds.
    const std::string reason = " is not an absolute IRI: a prefix stands for the beginning of one, which starts with a scheme and a colon, as in \"http://example.org/\", and holds no "
                               "blank, no control character and none of < > \" { } | ^ ` \\.";
    CHECK_THROWS_WITH(interactive.process(R"(%(zelph/prefix "ex" "foo"))"), doctest::Contains(("\"foo\"" + reason).c_str()));
    CHECK_THROWS_WITH(interactive.process(R"(%(zelph/prefix "ex" "http://example.org/{x}/"))"), doctest::Contains(("\"http://example.org/{x}/\"" + reason).c_str()));

    CHECK_NOTHROW(interactive.process("ex:a p b"));
    CHECK(named(interactive, "ex:a") != 0);

    collector.clear();
    interactive.process(".prefix");
    CHECK(out_lines(collector) == predeclared_listing);
}

// A prefix declared at the prompt, or on a line piped into it, remains in
// effect for the rest of the session. `.new` keeps it, just as it keeps the
// session's identity: a prefix is tied to the text being read, not to the
// network.
TEST_CASE("iri nodes: a prefix declared at the prompt holds for the session, and .new keeps it")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());

    interactive.process(".prefix ex: <http://example.org/>");
    interactive.process("x p y");
    interactive.process("ex:a p b");
    CHECK(iri_node(interactive, "http://example.org/a") != 0);

    interactive.process(".new");
    interactive.process("ex:c p d");
    CHECK(iri_node(interactive, "http://example.org/c") != 0);
    CHECK(named(interactive, "ex:c") == 0);
    CHECK(iri_node(interactive, "http://example.org/a") == 0);

    collector.clear();
    interactive.process(".prefix ex:");
    CHECK(out_lines(collector) == std::vector<std::string>{"ex: <http://example.org/>"});
}

// A `.load` replaces the network and leaves the prefixes in force within
// the session, just as `.new` does: a prefix belongs to the text being
// read. The lines typed after the load read a token with the prefix as the
// IRI it represents. Lost alongside the old network, the prefix would let
// the same token write a name in the session language, without any message.
TEST_CASE("iri nodes: a prefix declared at the prompt holds across .load")
{
    const auto file = fs::temp_directory_path() / "zelph_iri_nodes_load.bin";

    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());

    interactive.process(".prefix ex: <http://example.org/>");
    interactive.process("x p y");
    interactive.process(".save " + file.string());
    interactive.process(".load " + file.string());

    interactive.process("ex:a p b");
    CHECK(iri_node(interactive, "http://example.org/a") != 0);
    CHECK(named(interactive, "ex:a") == 0);

    collector.clear();
    interactive.process(".prefix ex:");
    CHECK(out_lines(collector) == std::vector<std::string>{"ex: <http://example.org/>"});

    fs::remove(file);
}

// A script file constitutes a standalone document: a prefix it declares holds
// from the line of its declaration to the end of that file, and applies
// exclusively to the lines within that file. Neither does a module see the
// prefixes declared by the script or session that imports it, nor does the
// importer see those of the module. A script written for one context reads the
// same in every other context.
TEST_CASE("iri nodes: a prefix declared in a script file holds from its line to the end of that file")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());

    const std::string body = "ex:before p x\n.prefix ex: <http://example.org/>\nex:after p x\n";

    // The token positioned ahead of the declaration is a name, the one located
    // behind it an IRI, and the line typed after the file is read is a name
    // once more.
    const auto from_its_line_to_the_end = [&]
    {
        CHECK(named(interactive, "ex:before") != 0);
        CHECK(iri_node(interactive, "http://example.org/before") == 0);
        CHECK(iri_node(interactive, "http://example.org/after") != 0);

        interactive.process("ex:later p x");
        CHECK(named(interactive, "ex:later") != 0);
        CHECK(iri_node(interactive, "http://example.org/later") == 0);
    };

    SUBCASE("imported as a module")
    {
        const auto module = write_script("module.zph", body);
        interactive.process(".import " + module.string());
        from_its_line_to_the_end();
        fs::remove(module);
    }

    SUBCASE("run as a session script, as zelph script.zph runs it")
    {
        const auto script = write_script("session.zph", body);
        interactive.process_file(script.string());
        from_its_line_to_the_end();
        fs::remove(script);
    }

    SUBCASE("a module does not see the prefixes of the session that imports it")
    {
        interactive.process(".prefix ex: <http://example.org/>");
        const auto module = write_script("outside_in.zph", "ex:inside p x\n");
        interactive.process(".import " + module.string());
        CHECK(named(interactive, "ex:inside") != 0);
        CHECK(iri_node(interactive, "http://example.org/inside") == 0);

        // The session reads its own prefix once more after the import.
        interactive.process("ex:outside p x");
        CHECK(iri_node(interactive, "http://example.org/outside") != 0);
        fs::remove(module);
    }

    SUBCASE("a file keeps its prefixes across the import of another file")
    {
        const auto inner = write_script("inner_plain.zph", "ex:inner p x\n");
        const auto outer = write_script("outer_declaring.zph", ".prefix ex: <http://example.org/>\n.import " + inner.string() + "\nex:back p x\n");
        interactive.process(".import " + outer.string());
        CHECK(named(interactive, "ex:inner") != 0);
        CHECK(iri_node(interactive, "http://example.org/back") != 0);
        fs::remove(inner);
        fs::remove(outer);
    }

    SUBCASE("the declaration of a module does not reach the file that imports it")
    {
        const auto inner = write_script("inner_declaring.zph", ".prefix ex: <http://example.org/>\nex:inner p x\n");
        const auto outer = write_script("outer_plain.zph", ".import " + inner.string() + "\nex:outer p x\n");
        interactive.process(".import " + outer.string());
        CHECK(iri_node(interactive, "http://example.org/inner") != 0);
        CHECK(named(interactive, "ex:outer") != 0);
        CHECK(iri_node(interactive, "http://example.org/outer") == 0);
        fs::remove(inner);
        fs::remove(outer);
    }

    SUBCASE("a .new in a session script keeps the prefixes that the file declared")
    {
        // A session script is re-read starting from the line behind its
        // `.new`, with the lines in that position belonging to the same
        // file.
        const auto script = write_script("with_new.zph", ".prefix ex: <http://example.org/>\nex:a p x\n.new\nex:b p x\n");
        interactive.process_file(script.string());
        CHECK(iri_node(interactive, "http://example.org/b") != 0);
        CHECK(named(interactive, "ex:b") == 0);
        fs::remove(script);
    }
}

// --- a line of its own -------------------------------------------------------

// A line containing solely an IRI begins a statement and waits for the rest of
// it, just as a line containing only a name does. If taken as a fully formed
// statement, it would evaluate to the node and state nothing, with the next
// line then commencing a new statement.
TEST_CASE("iri nodes: a line that holds only an IRI waits for the rest of its statement")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());

    SUBCASE("an IRI alone")
    {
        collector.clear();
        interactive.process("<http://example.org/a>");
        CHECK(interactive.is_accumulating());
        CHECK(collector.events().empty());

        interactive.process("knows bob");
        CHECK_FALSE(interactive.is_accumulating());
        CHECK(holds(interactive, iri_node(interactive, "http://example.org/a"), named(interactive, "knows"), named(interactive, "bob")));
    }

    SUBCASE("an IRI with a path marker behind it")
    {
        // The statement, once completed, is read as a single unit: its
        // marker is positioned after the subject, and the error names the
        // statement in its entirety.
        interactive.process("<http://example.org/p>⁺");
        CHECK(interactive.is_accumulating());

        const std::string message = error_of(interactive, "q r");
        CHECK(message.find("Error in statement \"<http://example.org/p>⁺ q r\"") != std::string::npos);
        CHECK(message.find("\"<http://example.org/p>⁺\" carries a path marker") != std::string::npos);
    }

    SUBCASE("an IRI behind the \"?\" of a result query")
    {
        interactive.process("? <http://example.org/a>");
        CHECK(interactive.is_accumulating());

        interactive.process("knows carol");
        CHECK_FALSE(interactive.is_accumulating());
        CHECK(holds(interactive, iri_node(interactive, "http://example.org/a"), named(interactive, "knows"), named(interactive, "carol")));
    }
}

// An IRI glued to a name is not a token recognized by the grammar, and
// the line is an immediate syntax error. Interpreted as an IRI awaiting
// the rest of its statement, the line would be kept, and it would swallow
// the next line, which the user typed as a statement of its own.
TEST_CASE("iri nodes: an IRI glued to a name is a syntax error, and the line is not kept for the next one")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    auto* const                 graph  = interactive.graph();
    const auto                  before = graph->count();

    CHECK(error_of(interactive, "<http://example.org/a>x").find("Could not parse statement") != std::string::npos);
    CHECK_FALSE(interactive.is_accumulating());
    CHECK(graph->count() == before);

    CHECK(echo(collector, interactive, "y p z") == "y p z");
}

// A "<" contained within a quoted name does not begin an IRI. The scan
// determining whether a line is complete skips the inside of an IRI, and if
// the "<" of the name were interpreted as the beginning of one, the closing
// quotation mark of the name would lie within it: the name would never end,
// and the line would wait for a next one, which the user typed as a separate
// statement.
TEST_CASE("iri nodes: a quoted name that holds the beginning of an IRI ends where its quotation mark stands")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());

    CHECK(echo(collector, interactive, "x r {\"<a:b\"c>}") == "x r {\"<a:b\" c >}");
    CHECK_FALSE(interactive.is_accumulating());
    CHECK(named(interactive, "<a:b") != 0);

    CHECK(echo(collector, interactive, "y p z") == "y p z");
}

// A round parenthesis may appear within an IRI. The scan determining whether
// a line is complete reads an IRI as a single stretch of its token, so a
// solitary "(" or ")" inside it opens or closes nothing: the statement is
// complete at the end of its line and is processed. If counted as a bracket,
// the "(" would leave the line awaiting a ")" that never comes, and the next
// line, typed as a standalone statement, would instead become part of it.
TEST_CASE("iri nodes: an IRI that holds a single round parenthesis ends its line")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());

    std::string iri;
    SUBCASE("an opening parenthesis")
    {
        iri = "http://example.org/a(b";
    }
    SUBCASE("a closing parenthesis")
    {
        iri = "http://example.org/a)b";
    }

    CHECK(echo(collector, interactive, "x p <" + iri + ">") == "x p <" + iri + ">");
    CHECK_FALSE(interactive.is_accumulating());
    CHECK(holds(interactive, named(interactive, "x"), named(interactive, "p"), iri_node(interactive, iri)));

    CHECK(echo(collector, interactive, "y p z") == "y p z");
}

// --- what a session without RDF keeps ----------------------------------------

// An IRI arrives at the function that writes the statement as a reference
// which the function resolves when it resolves a name, so a statement
// creates its nodes in the order it followed when the prefixed token
// functioned as a name. Resolved as an argument instead, `zelph:lt` would be
// created before the nodes of the object term built in front of it, and each
// node located behind it would be renumbered: the work of a run depends on
// the numbering.
TEST_CASE("iri nodes: a statement creates its nodes in the order it did when the prefixed token was a name")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    interactive.process(".lang zelph");

    interactive.process("x zelph:lt (a b c)");

    const Node lt = named(interactive, "zelph:lt");
    REQUIRE(lt != 0);
    CHECK(lt == iri_node(interactive, zelph_ns + "lt"));
    for (const char* name : {"a", "b", "c", "x"})
    {
        CAPTURE(name);
        const Node node = named(interactive, name);
        CHECK(node != 0);
        CHECK(node < lt);
    }
}

namespace
{
    // A script that writes no IRI and no prefixed name and imports nothing,
    // but holds the tokens that the reading of IRIs examines: names with a
    // colon that begin like a predeclared prefix, quoted prefixed names,
    // angle brackets around lists, a rule, queries, a path, a focus, the
    // self-fact sugar and several session languages.
    const std::string script_without_rdf = R"(
alice knows bob
bob knows carol
(X knows Y) => (Y known-by X)
X known-by Y
x:y p rdfx:a
zz:top q "rdf:type"
"zelph:lt" r xsd2:b
RDF:type s <a b c>
x p <foo>
x p <1:a>
x p < <a> <b> >
x p {m n}
x p @{o}
(a b c) source note
:x:y w
x says (bob trusts *carol)
a part b
b part c
a part⁺ X
.lang en
"rdfs:label" t u
.lang wikidata
wd:Q42 P31 Q5
p:P2738 q x
)";

    // The number of nodes generated for this script by the engine before IRI
    // nodes, and the identifiers assigned to the first and last node that the
    // script creates, counted by executing it on that engine.
    constexpr std::size_t nodes_without_rdf         = 121;
    constexpr Node        alice_without_rdf         = 11;
    constexpr Node        x_in_wikidata_without_rdf = 54;
}

// A session that uses no feature of RDF produces exactly the nodes it produced
// before IRI nodes existed: a node more would renumber every node behind it.
// Declaring a prefix and registering the rows of the namespace table do not
// generate any node either, so a session that carries out both actions and
// subsequently writes no IRI still counts the same. The count alone does not
// notice a node that is created too early, at the start of the session, when
// the script later creates that node anyway; the ids of the first and the last
// node of the script do. Printing the quoted names that begin like a prefixed
// name asks the table whether they would read back, which imports nothing:
// the script alone leaves the engine's row as the sole one.
TEST_CASE("iri nodes: a session without RDF creates the nodes it created before, and declaring prefixes adds none")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    auto* const                 graph = interactive.graph();
    const auto                  start = graph->count();

    const auto as_before = [&]
    {
        CHECK(graph->count() == nodes_without_rdf);
        CHECK(graph->get_node("alice", "zelph") == alice_without_rdf);
        CHECK(graph->get_node("x", "wikidata") == x_in_wikidata_without_rdf);
    };

    SUBCASE("the script alone")
    {
        process_lines(interactive, script_without_rdf);
        as_before();
        CHECK(any_output_contains(collector, "zz:top q \"rdf:type\""));
        CHECK(graph->namespace_rows().size() == 1);
    }

    SUBCASE("behind .prefix, zelph/prefix and .import rdf")
    {
        interactive.process(".prefix ex: <http://example.org/>");
        interactive.process(R"(%(zelph/prefix "ey" "http://example.org/y/"))");
        interactive.process(".import rdf");
        CHECK(graph->count() == start);

        process_lines(interactive, script_without_rdf);
        as_before();
    }

    CHECK(graph->get_name_of_node_size("<iri>") == 0);
}
