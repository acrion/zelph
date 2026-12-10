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
#include "string/iri.hpp"
#include "test_helpers.hpp"

#include <algorithm>
#include <cstddef>
#include <exception>
#include <filesystem>
#include <fstream>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <tuple>
#include <vector>

using namespace zelph::test;
using zelph::network::NamespaceRow;
using zelph::network::Node;

// ---------------------------------------------------------------------------
// IRI nodes: the way a node named by an IRI is printed, how commands and Janet
// functions take one, and the rows of the namespace table that the
// standard-library module `rdf` registers. mkdocs/docs/rdf-spec/iris.md
// specifies the nodes and the table, notation.md the forms in which they are
// written and printed.
// ---------------------------------------------------------------------------

namespace
{
    namespace fs = std::filesystem;

    const std::string iri_language(zelph::string::iri_language);

    // The initial line produced by the processing of `line`, which for a
    // statement is its echo.
    std::string echo(zelph::io::OutputCollector& collector, const zelph::console::Interactive& interactive, const std::string& line)
    {
        collector.clear();
        interactive.process(line);
        for (const auto& event : collector.events())
            if (event.channel == zelph::io::OutputChannel::Out && !event.text.empty()) return normalize(event.text);
        return {};
    }

    // The query's responses, sorted, excluding the "Answer: " prefix.
    std::vector<std::string> answers(zelph::io::OutputCollector& collector, const zelph::console::Interactive& interactive, const std::string& query)
    {
        collector.clear();
        interactive.process(query);
        std::vector<std::string> found = collect_answers(collector);
        std::sort(found.begin(), found.end());
        return found;
    }

    // Processes `line`. A line that is refused causes the check to fail
    // without ending the test case, allowing a loop over terms to proceed
    // to the next term and report each one that fails.
    bool processed(const zelph::console::Interactive& interactive, const std::string& line)
    {
        try
        {
            interactive.process(line);
            return true;
        }
        catch (const std::exception& e)
        {
            FAIL_CHECK("\"" << line << "\" was refused: " << e.what());
            return false;
        }
    }

    // What the statement `subject holds <term>` prints for its object,
    // taken from the sole response to `subject holds X`, or nothing when
    // that answer is missing, which fails the check without ending the
    // test case.
    std::optional<std::string> printed_object(zelph::io::OutputCollector& collector, const zelph::console::Interactive& interactive, const std::string& subject)
    {
        const std::string beginning = subject + " holds ";

        std::vector<std::string> found;
        try
        {
            found = answers(collector, interactive, beginning + "X");
        }
        catch (const std::exception& e)
        {
            FAIL_CHECK("the query for the object of " << subject << " was refused: " << e.what());
            return std::nullopt;
        }

        CHECK(found.size() == 1);
        if (found.size() != 1) return std::nullopt;
        CHECK(found.front().rfind(beginning, 0) == 0);
        if (found.front().rfind(beginning, 0) != 0) return std::nullopt;
        return found.front().substr(beginning.size());
    }

    // The objects of the statements sharing this subject and predicate,
    // arranged in sorted order.
    std::vector<Node> objects_of(const zelph::network::Zelph& graph, const Node subject, const Node predicate)
    {
        std::vector<Node> objects;
        for (const Node object : graph.get_fact_objects(subject, predicate))
            objects.push_back(object);
        std::sort(objects.begin(), objects.end());
        return objects;
    }
}

// --- display -----------------------------------------------------------------

// A node that no row of the namespace table maps onto a name is named using
// its full IRI in the IRI language, and it is printed as that IRI enclosed
// in angle brackets: the format a script uses when writing it, so the line
// that is printed reads back as the same node. A name of that language
// printed as a name would be enclosed in quotes and read back as a name of
// the session language. The form remains identical across every session
// language and in every place where a node is printed.
TEST_CASE("iri display: a node named only in <iri> prints as its IRI between angle brackets, under every session language")
{
    for (const std::string lang : {"zelph", "en"})
    {
        CAPTURE(lang);
        zelph::io::OutputCollector  collector;
        zelph::console::Interactive interactive(collector.sink());
        interactive.process(".lang " + lang);

        CHECK(echo(collector, interactive, "alice <http://example.org/knows> <http://example.org/bob>") == "alice <http://example.org/knows> <http://example.org/bob>");
        CHECK(answers(collector, interactive, "alice <http://example.org/knows> X") == std::vector<std::string>{"alice <http://example.org/knows> <http://example.org/bob>"});
        CHECK(answers(collector, interactive, "X <http://example.org/knows> <http://example.org/bob>") == std::vector<std::string>{"alice <http://example.org/knows> <http://example.org/bob>"});

        interactive.process("(X <http://example.org/knows> Y) => (Y <http://example.org/knownBy> X)");
        collector.clear();
        interactive.process("carol <http://example.org/knows> <http://example.org/dave>");
        CHECK(any_event_contains(collector, "(<http://example.org/dave> <http://example.org/knownBy> carol) ⇐ (carol <http://example.org/knows> <http://example.org/dave>)"));
    }
}

// An IRI within the namespace of rdf, rdfs, or xsd is displayed using the
// prefix that each script and session declares for it: the form that
// notation.md specifies for presenting such an IRI, shorter than the IRI
// itself and read back as the identical IRI in every session language.
TEST_CASE("iri display: an IRI of rdf, rdfs or xsd prints with the predeclared prefix")
{
    for (const std::string lang : {"zelph", "en"})
    {
        CAPTURE(lang);
        zelph::io::OutputCollector  collector;
        zelph::console::Interactive interactive(collector.sink());
        interactive.process(".lang " + lang);

        CHECK(echo(collector, interactive, "x <http://www.w3.org/1999/02/22-rdf-syntax-ns#type> <http://www.w3.org/2000/01/rdf-schema#Class>") == "x rdf:type rdfs:Class");
        CHECK(echo(collector, interactive, "x <http://www.w3.org/2000/01/rdf-schema#label> <http://www.w3.org/2001/XMLSchema#date>") == "x rdfs:label xsd:date");
        CHECK(answers(collector, interactive, "x rdf:type X") == std::vector<std::string>{"x rdf:type rdfs:Class"});
    }
}

// The prefix is employed solely when the rest of the IRI constitutes a local
// name that reads back behind it. A local name that is empty or holds a slash
// is not such a local name, and a path marker at its end would be read as the
// marker that comes after a predicate.
TEST_CASE("iri display: an IRI whose local name would not read back behind a prefix prints between angle brackets")
{
    for (const std::string lang : {"zelph", "en"})
    {
        CAPTURE(lang);
        zelph::io::OutputCollector  collector;
        zelph::console::Interactive interactive(collector.sink());
        interactive.process(".lang " + lang);

        CHECK(echo(collector, interactive, "x p <http://www.w3.org/1999/02/22-rdf-syntax-ns#>") == "x p <http://www.w3.org/1999/02/22-rdf-syntax-ns#>");
        CHECK(echo(collector, interactive, "x p <http://www.w3.org/2000/01/rdf-schema#a/b>") == "x p <http://www.w3.org/2000/01/rdf-schema#a/b>");
        CHECK(echo(collector, interactive, "x p <http://www.w3.org/2001/XMLSchema#part⁺>") == "x p <http://www.w3.org/2001/XMLSchema#part⁺>");
    }
}

// A guillemet marks a name inside a line being rendered, and the step that
// takes the marks away also took one out of an IRI: the line then showed an
// IRI lacking the character, which reads back as the node associated with a
// different IRI. Within its angle brackets, an IRI writes a guillemet as
// the escape that the reader of an IRI turns back into it.
TEST_CASE("iri display: an IRI that holds a guillemet prints it as an escape and reads back as its node")
{
    for (const std::string lang : {"zelph", "en"})
    {
        CAPTURE(lang);
        zelph::io::OutputCollector  collector;
        zelph::console::Interactive interactive(collector.sink());
        auto* const                 graph = interactive.graph();
        interactive.process(".lang " + lang);

        CHECK(echo(collector, interactive, "x p <http://example.org/c«d»>") == "x p <http://example.org/c\\u00ABd\\u00BB>");
        const Node node = graph->find_iri("http://example.org/c«d»");
        CHECK(node != 0);
        CHECK(graph->iri_of(node) == "http://example.org/c«d»");
        CHECK(graph->find_iri("http://example.org/cd") == 0);

        // The term as printed names the node once more.
        CHECK(echo(collector, interactive, "x q <http://example.org/c\\u00ABd\\u00BB>") == "x q <http://example.org/c\\u00ABd\\u00BB>");
        CHECK(graph->find_iri("http://example.org/c«d»") == node);
        CHECK(objects_of(*graph, graph->get_node("x", lang), graph->get_node("q", lang)) == objects_of(*graph, graph->get_node("x", lang), graph->get_node("p", lang)));

        // As a subject and as a predicate, it prints the same
        // way.
        CHECK(echo(collector, interactive, "<http://example.org/c«d»> <http://example.org/»> y") == "<http://example.org/c\\u00ABd\\u00BB> <http://example.org/\\u00BB> y");
    }
}

// The IRI language comes last in the order in which a node's names are
// shown: a node that also carries a name in a different language is
// rendered using that name, regardless of the session language, and only a
// node named exclusively by its IRI is printed as the IRI.
TEST_CASE("iri display: a name in another language is shown before the IRI")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    interactive.process("<http://example.org/x> <http://example.org/p> <http://example.org/bob>");
    interactive.process(".name <http://example.org/bob> de Robert");

    for (const std::string lang : {"zelph", "en", "de"})
    {
        CAPTURE(lang);
        interactive.process(".lang " + lang);
        CHECK(answers(collector, interactive, "<http://example.org/x> <http://example.org/p> X") == std::vector<std::string>{"<http://example.org/x> <http://example.org/p> Robert"});
    }
}

// An IRI that a row of the namespace table maps to a name is the node
// associated with that name, and it prints as named nodes do: the engine's
// own row gives its vocabulary an IRI, and the rows of `rdf` map Wikidata's
// IRIs onto the names that a network built from the JSON dump holds.
TEST_CASE("iri display: a node that the namespace table maps onto a name prints as that name")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());

    SUBCASE("the engine's row")
    {
        for (const std::string lang : {"zelph", "en"})
        {
            CAPTURE(lang);
            interactive.process(".lang " + lang);
            CHECK(echo(collector, interactive, "x p <https://zelph.org/ns#lt>") == "x p zelph:lt");
        }
    }

    SUBCASE("the rows of rdf")
    {
        interactive.process(".import rdf");
        interactive.process(".lang wikidata");
        CHECK(echo(collector, interactive, "<http://www.wikidata.org/entity/Q42> <http://www.wikidata.org/prop/P2738> <http://www.wikidata.org/entity/statement/Q42-F078E5B3>")
              == "Q42 p:P2738 wds:Q42-F078E5B3");
    }
}

// A name starting with a prefix currently in force would be read back as a
// prefixed name, which corresponds to the node of an IRI. If that IRI refers
// to another node, or to no node at all, the name is printed within quotes,
// because when enclosed in quotes it functions as a name regardless of
// position. The engine's `zelph:lt` is the node that its IRI denotes, and it
// prints bare.
TEST_CASE("iri display: a name that begins with a prefix in force prints in quotes where the bare token is another node")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());

    SUBCASE("a node named rdf:type in zelph")
    {
        CHECK(echo(collector, interactive, "x p \"rdf:type\"") == "x p \"rdf:type\"");
        CHECK(echo(collector, interactive, "x p rdf:type") == "x p rdf:type");
        const std::vector<std::string> expected = {"x p \"rdf:type\"", "x p rdf:type"};
        const std::vector<std::string> printed  = answers(collector, interactive, "x p X");
        CHECK(printed == expected);

        // The output produced reads back as the two nodes it shows: each
        // printed object, typed as the object of another subject, is the
        // node that the first subject holds. Typing the two input lines
        // again would show nothing, since a statement that exists is
        // echoed regardless of what its terms print as.
        auto* const graph = interactive.graph();
        for (const std::string& line : printed)
        {
            CAPTURE(line);
            if (line.rfind("x p ", 0) != 0) continue;
            processed(interactive, "y p " + line.substr(4));
        }
        const Node p = graph->get_node("p", "zelph");
        const Node y = graph->get_node("y", "zelph");
        REQUIRE(y != 0);
        CHECK(objects_of(*graph, y, p).size() == 2);
        CHECK(objects_of(*graph, y, p) == objects_of(*graph, graph->get_node("x", "zelph"), p));
    }

    SUBCASE("a node named zelph:lt in en")
    {
        interactive.process(".lang en");
        CHECK(echo(collector, interactive, "y p \"zelph:lt\"") == "y p \"zelph:lt\"");
        CHECK(echo(collector, interactive, "y p zelph:lt") == "y p zelph:lt");
    }

    SUBCASE("the engine's zelph:lt, written as a name in zelph")
    {
        CHECK(echo(collector, interactive, "y p \"zelph:lt\"") == "y p zelph:lt");
    }
}

// A prefix declared by a session performs the same test for a name it
// begins: `p:P2738` of `wikidata`, the name of a node a network of Wikidata
// holds, is read back as the IRI <http://www.wikidata.org/prop/P2738>. That
// IRI serves as the node of the name solely through the row that the module
// `rdf` registers for the namespace, so the name prints bare with the row
// and in quotes without it.
TEST_CASE("iri display: a name with a declared prefix prints bare exactly where it reads back as its node")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    interactive.process(".lang wikidata");
    interactive.process(".prefix p: <http://www.wikidata.org/prop/>");

    CHECK(echo(collector, interactive, "Q42 \"p:P2738\" Q5") == "Q42 \"p:P2738\" Q5");

    interactive.process(".import rdf");
    CHECK(echo(collector, interactive, "Q42 \"p:P2738\" Q5") == "Q42 p:P2738 Q5");
    CHECK(answers(collector, interactive, "Q42 p:P2738 X") == std::vector<std::string>{"Q42 p:P2738 Q5"});
}

// A statement where the subject equals the object is printed as `:p o` when
// its predicate prints as a bare name. The sugar lacks a form for a
// predicate written as an IRI: behind its colon, an IRI would put an angle
// bracket, and a prefixed name would put a second colon, neither of which
// reads back as the predicate, so such a statement is printed in full. The
// answers are compared as they are printed, since the helpers that accept
// either form would also accept the sugar.
TEST_CASE("iri display: a statement whose subject is its object prints in full when its predicate is written as an IRI")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());

    SUBCASE("a predicate between angle brackets")
    {
        CHECK(echo(collector, interactive, "x <http://example.org/sees> x") == "x <http://example.org/sees> x");
        CHECK(answers(collector, interactive, "x <http://example.org/sees> X") == std::vector<std::string>{"x <http://example.org/sees> x"});
    }

    SUBCASE("a predicate with a predeclared prefix")
    {
        CHECK(echo(collector, interactive, "x <http://www.w3.org/2000/01/rdf-schema#seeAlso> x") == "x rdfs:seeAlso x");
    }

    SUBCASE("a predicate named with a declared prefix")
    {
        process_lines(interactive, ".lang wikidata\n.prefix p: <http://www.wikidata.org/prop/>\n.import rdf");
        CHECK(echo(collector, interactive, "Q42 p:P2738 Q42") == "Q42 p:P2738 Q42");
    }

    SUBCASE("an ordinary predicate keeps the sugar")
    {
        CHECK(echo(collector, interactive, "x friend x") == ":friend x");
    }
}

// A path condition appears exactly as it was typed, with its marker
// positioned after the predicate: behind the closing bracket of an IRI, or
// after the local name of a prefixed name. Otherwise, it would print as the
// fact that stores it, `(...) closure one-or-more`, which is not the
// condition that was originally entered. The echo of the query reads back
// as the query it shows.
TEST_CASE("iri display: a path condition over an IRI predicate prints with its marker and reads back")
{
    for (const std::string lang : {"zelph", "en"})
    {
        CAPTURE(lang);
        zelph::io::OutputCollector  collector;
        zelph::console::Interactive interactive(collector.sink());
        auto* const                 graph = interactive.graph();
        interactive.process(".lang " + lang);
        process_lines(interactive, R"(
<http://example.org/a> <http://example.org/partOf> <http://example.org/b>
<http://example.org/b> <http://example.org/partOf> <http://example.org/c>
<http://example.org/C1> <http://www.w3.org/2000/01/rdf-schema#subClassOf> <http://example.org/C2>
<http://example.org/C2> <http://www.w3.org/2000/01/rdf-schema#subClassOf> <http://example.org/C3>
)");

        const std::vector<std::pair<std::string, std::vector<std::string>>> queries = {
            {"<http://example.org/a> <http://example.org/partOf>⁺ X",
             {"<http://example.org/a> <http://example.org/partOf>⁺ <http://example.org/b>", "<http://example.org/a> <http://example.org/partOf>⁺ <http://example.org/c>"}},
            {"<http://example.org/C1> rdfs:subClassOf⁺ X",
             {"<http://example.org/C1> rdfs:subClassOf⁺ <http://example.org/C2>", "<http://example.org/C1> rdfs:subClassOf⁺ <http://example.org/C3>"}},
        };
        for (const auto& [query, expected] : queries)
        {
            CAPTURE(query);
            const std::string printed = echo(collector, interactive, query);
            CHECK(printed == query);
            CHECK(collect_answers(collector).size() == expected.size());

            const auto before = graph->count();
            CHECK(answers(collector, interactive, printed) == expected);
            CHECK(graph->count() == before);
        }
    }
}

// --- display, then read --------------------------------------------------------

// What zelph prints for an IRI node reads back as the identical node, which
// is the assurance provided by notation.md ("The Re-Read Guarantee") for
// IRIs: enclosed in angle brackets, using a predeclared prefix, appearing
// within lists and nested statements, and identified by a name of the table
// in the language that holds it. Each term is written as the object of a
// statement, taken from the answer that prints it, and typed as the object
// of a different subject; the two subjects must hold the same object node. A
// predicate marked with a path marker is read back in the test case on path
// conditions.
TEST_CASE("iri display: each term printed for an IRI node reads back as that node, under two session languages")
{
    const std::vector<std::string> written = {
        "<http://example.org/a>",
        "<http://www.w3.org/1999/02/22-rdf-syntax-ns#type>",
        "<https://zelph.org/ns#lt>",
        "< <http://example.org/a> <http://www.w3.org/2000/01/rdf-schema#label> >",
        "< x <http://example.org/a> >",
        "<http://example.org/c«d»>",
        "< x <http://example.org/«> >",
        "(<http://example.org/a> <http://example.org/p> <http://www.w3.org/2001/XMLSchema#date>)",
        "((<http://example.org/a> <http://example.org/p> x) <http://example.org/q> < <http://example.org/b> >)",
    };

    for (const std::string lang : {"zelph", "en"})
    {
        CAPTURE(lang);
        zelph::io::OutputCollector  collector;
        zelph::console::Interactive interactive(collector.sink());
        auto* const                 graph = interactive.graph();
        interactive.process(".lang " + lang);

        // A term that fails is reported, and the loop continues: every
        // term is held under both languages, whichever of them fails.
        for (std::size_t k = 0; k < written.size(); ++k)
        {
            CAPTURE(written[k]);
            const std::string source = "source" + std::to_string(k);
            const std::string copy   = "copy" + std::to_string(k);
            if (!processed(interactive, source + " holds " + written[k])) continue;

            const std::optional<std::string> printed = printed_object(collector, interactive, source);
            if (!printed) continue;
            CAPTURE(*printed);

            if (!processed(interactive, copy + " holds " + *printed)) continue;
            const Node holds = graph->get_node("holds", lang);
            CHECK(objects_of(*graph, graph->get_node(copy, lang), holds) == objects_of(*graph, graph->get_node(source, lang), holds));
        }
    }
}

// A name generated by a row of the table is read back within the language that
// holds it: each Wikidata name under `.lang wikidata`, and the name of the
// engine's row, via its predeclared prefix, within that language too.
TEST_CASE("iri display: a name of the namespace table printed for an IRI reads back within its language")
{
    const std::vector<std::string> written = {
        "<http://www.wikidata.org/entity/Q42>",
        "<http://www.wikidata.org/prop/direct/P31>",
        "<http://www.wikidata.org/prop/P2738>",
        "<http://www.wikidata.org/entity/statement/q42-F078E5B3>",
        "<http://wikiba.se/ontology#rank>",
        "<https://zelph.org/ns#lt>",
    };

    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    auto* const                 graph = interactive.graph();
    process_lines(interactive, ".import rdf\n.lang wikidata");

    // As in the case above, a term that fails does not hide the terms
    // located behind it.
    for (std::size_t k = 0; k < written.size(); ++k)
    {
        CAPTURE(written[k]);
        const std::string source = "source" + std::to_string(k);
        const std::string copy   = "copy" + std::to_string(k);
        if (!processed(interactive, source + " holds " + written[k])) continue;

        const std::optional<std::string> printed = printed_object(collector, interactive, source);
        if (!printed) continue;
        CAPTURE(*printed);

        if (!processed(interactive, copy + " holds " + *printed)) continue;
        const Node holds = graph->get_node("holds", "wikidata");
        CHECK(objects_of(*graph, graph->get_node(copy, "wikidata"), holds) == objects_of(*graph, graph->get_node(source, "wikidata"), holds));
    }
}

// --- the rows of the module rdf ------------------------------------------------

namespace
{
    // The table in rdf-spec/iris.md, "The Rows": namespace, naming
    // language, and name prefix for each row.
    const std::set<std::tuple<std::string, std::string, std::string>> specified_rows = {
        {"http://www.wikidata.org/entity/", "wikidata", ""},
        {"http://www.wikidata.org/prop/direct/", "wikidata", ""},
        {"http://www.wikidata.org/prop/direct-normalized/", "wikidata", "wdtn:"},
        {"http://www.wikidata.org/prop/", "wikidata", "p:"},
        {"http://www.wikidata.org/prop/statement/", "wikidata", "ps:"},
        {"http://www.wikidata.org/prop/statement/value/", "wikidata", "psv:"},
        {"http://www.wikidata.org/prop/statement/value-normalized/", "wikidata", "psn:"},
        {"http://www.wikidata.org/prop/qualifier/", "wikidata", "pq:"},
        {"http://www.wikidata.org/prop/qualifier/value/", "wikidata", "pqv:"},
        {"http://www.wikidata.org/prop/qualifier/value-normalized/", "wikidata", "pqn:"},
        {"http://www.wikidata.org/prop/reference/", "wikidata", "pr:"},
        {"http://www.wikidata.org/prop/reference/value/", "wikidata", "prv:"},
        {"http://www.wikidata.org/prop/reference/value-normalized/", "wikidata", "prn:"},
        {"http://www.wikidata.org/prop/novalue/", "wikidata", "wdno:"},
        {"http://www.wikidata.org/entity/statement/", "wikidata", "wds:"},
        {"http://www.wikidata.org/reference/", "wikidata", "wdref:"},
        {"http://www.wikidata.org/value/", "wikidata", "wdv:"},
        {"http://wikiba.se/ontology#", "wikidata", "wikibase:"},
        {"https://www.wikidata.org/wiki/Special:EntityData/", "wikidata", "data:"},
        {"https://zelph.org/ns/wikidata/full-value/", "wikidata", "fv:"},
        {"https://zelph.org/ns#", "zelph", "zelph:"},
    };

    // The pattern of each row within the same table, by the namespace of
    // its row, as the page writes it. The page names two patterns that
    // several rows share: an entity id and a property id.
    const std::string                        entity_id          = "[QPE][1-9][0-9]*|L[1-9][0-9]*(-[FS][1-9][0-9]*)?";
    const std::string                        property_id        = "P[1-9][0-9]*";
    const std::map<std::string, std::string> specified_patterns = {
        {"http://www.wikidata.org/entity/", entity_id},
        {"http://www.wikidata.org/prop/direct/", property_id},
        {"http://www.wikidata.org/prop/direct-normalized/", property_id},
        {"http://www.wikidata.org/prop/", property_id},
        {"http://www.wikidata.org/prop/statement/", property_id},
        {"http://www.wikidata.org/prop/statement/value/", property_id},
        {"http://www.wikidata.org/prop/statement/value-normalized/", property_id},
        {"http://www.wikidata.org/prop/qualifier/", property_id},
        {"http://www.wikidata.org/prop/qualifier/value/", property_id},
        {"http://www.wikidata.org/prop/qualifier/value-normalized/", property_id},
        {"http://www.wikidata.org/prop/reference/", property_id},
        {"http://www.wikidata.org/prop/reference/value/", property_id},
        {"http://www.wikidata.org/prop/reference/value-normalized/", property_id},
        {"http://www.wikidata.org/prop/novalue/", property_id},
        {"http://www.wikidata.org/entity/statement/", "[A-Za-z0-9_-]+"},
        {"http://www.wikidata.org/reference/", "[0-9a-f]+"},
        {"http://www.wikidata.org/value/", "[0-9a-f]+"},
        {"http://wikiba.se/ontology#", "[A-Za-z0-9]+"},
        {"https://www.wikidata.org/wiki/Special:EntityData/", entity_id},
        {"https://zelph.org/ns/wikidata/full-value/", property_id},
        {"https://zelph.org/ns#", "[A-Za-z0-9-]+"},
    };

    // A local name for each namespace within the table, one that the
    // pattern of its row accepts.
    const std::map<std::string, std::string> example_local_names = {
        {"http://www.wikidata.org/entity/", "Q42"},
        {"http://www.wikidata.org/prop/direct/", "P31"},
        {"http://www.wikidata.org/prop/direct-normalized/", "P2048"},
        {"http://www.wikidata.org/prop/", "P2738"},
        {"http://www.wikidata.org/prop/statement/", "P580"},
        {"http://www.wikidata.org/prop/statement/value/", "P580"},
        {"http://www.wikidata.org/prop/statement/value-normalized/", "P2048"},
        {"http://www.wikidata.org/prop/qualifier/", "P585"},
        {"http://www.wikidata.org/prop/qualifier/value/", "P585"},
        {"http://www.wikidata.org/prop/qualifier/value-normalized/", "P2048"},
        {"http://www.wikidata.org/prop/reference/", "P854"},
        {"http://www.wikidata.org/prop/reference/value/", "P813"},
        {"http://www.wikidata.org/prop/reference/value-normalized/", "P2048"},
        {"http://www.wikidata.org/prop/novalue/", "P40"},
        {"http://www.wikidata.org/entity/statement/", "Q42-F078E5B3-F9A8-480E-B7AC-D97778CBBEF9"},
        {"http://www.wikidata.org/reference/", "355b56329b78db22be549dec34f2570ca61ca056"},
        {"http://www.wikidata.org/value/", "3ec3ee5e2b8b5b4b3fd9b5c3dbb0e4f8"},
        {"http://wikiba.se/ontology#", "rank"},
        {"https://www.wikidata.org/wiki/Special:EntityData/", "Q42"},
        {"https://zelph.org/ns/wikidata/full-value/", "P2048"},
        {"https://zelph.org/ns#", "lt"},
    };

    // A file written for the case, under the directory of temporary files.
    fs::path write_file(const std::string& name, const std::string& body)
    {
        const auto path = fs::temp_directory_path() / ("zelph_iri_display_" + name);
        std::ofstream(path) << body;
        return path;
    }

    // A network saved by a session in which a module that provides the id rdf
    // took the place of rdf, as an engine whose module lacked the rows of rdf
    // would build it: its IRIs of Wikidata are nodes of the IRI language,
    // which the rows of rdf would map onto other names.
    fs::path network_without_rows(const std::string& name)
    {
        const auto provider = write_file(name + "_provider.zph", ".provides rdf\n");
        const auto file     = fs::temp_directory_path() / ("zelph_iri_display_" + name + ".bin");
        {
            zelph::io::OutputCollector  collector;
            zelph::console::Interactive interactive(collector.sink());
            process_lines(interactive, ".import " + provider.string() + "\n<http://www.wikidata.org/entity/Q42> <http://www.wikidata.org/prop/direct/P31> <http://www.wikidata.org/entity/Q5>\n.save " + file.string());
        }
        fs::remove(provider);
        return file;
    }

    // The rows in force, each as its namespace, language, and name prefix.
    std::set<std::tuple<std::string, std::string, std::string>> rows_in_force(const zelph::network::Zelph& graph)
    {
        std::set<std::tuple<std::string, std::string, std::string>> rows;
        for (const NamespaceRow& row : graph.namespace_rows())
            rows.emplace(row.iri_namespace, row.language, row.name_prefix);
        return rows;
    }
}

// The module registers the rows specified, neither more nor fewer, each
// accompanied by its language, name prefix, and pattern. The pattern
// decides which IRIs of a namespace become names: a pattern that took more
// or fewer IRIs than the page's would map other IRIs onto names than the
// page specifies, and a network that recorded the row keeps that pattern in
// its file.
TEST_CASE("iri rows: the module rdf registers the rows of the specification's table")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    interactive.process(".import rdf");
    CHECK(rows_in_force(*interactive.graph()) == specified_rows);

    std::map<std::string, std::string> patterns;
    for (const NamespaceRow& row : interactive.graph()->namespace_rows())
        patterns.emplace(row.iri_namespace, row.pattern);
    for (const auto& [iri_namespace, pattern] : specified_patterns)
    {
        CAPTURE(iri_namespace);
        CHECK(patterns[iri_namespace] == pattern);
    }
}

// For every row in force, the full IRI of a local name accepted by the row
// is the node named by the row's prefix and that local name in the row's
// language: the node that a network built from Wikidata's JSON dump holds
// under that name. The rows are taken from the engine, and each needs an
// example here, so a row added to the module fails this case unless it gets
// one; an example lacking a row fails it too.
TEST_CASE("iri rows: for every row, a full IRI is the node of the name that the row forms")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    auto* const                 graph = interactive.graph();
    interactive.process(".import rdf");

    const std::vector<NamespaceRow> rows = graph->namespace_rows();
    for (const NamespaceRow& row : rows)
    {
        CAPTURE(row.iri_namespace);
        const auto example = example_local_names.find(row.iri_namespace);
        REQUIRE_MESSAGE(example != example_local_names.end(), "a row without an example local name");

        const std::string name  = row.name_prefix + example->second;
        const Node        named = graph->node(name, row.language);

        const auto before = graph->count();
        CHECK(graph->iri(row.iri_namespace + example->second) == named);
        CHECK(graph->count() == before);
    }

    for (const auto& [iri_namespace, local_name] : example_local_names)
    {
        CAPTURE(iri_namespace);
        CHECK(std::any_of(rows.begin(), rows.end(), [&](const NamespaceRow& row)
                          { return row.iri_namespace == iri_namespace; }));
    }
}

// When two rows have namespaces that an IRI begins with, the namespace
// with the greater length determines the choice. A statement node of
// Wikidata thus gets its name from the row of statements, and its local
// name keeps the case it originally had: Wikibase writes both `Q42-...`
// and `q42-...`.
TEST_CASE("iri rows: a statement IRI belongs to the row of statements and keeps its case")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    auto* const                 graph = interactive.graph();
    interactive.process(".import rdf");

    const Node upper = graph->iri("http://www.wikidata.org/entity/statement/Q42-F078E5B3");
    const Node lower = graph->iri("http://www.wikidata.org/entity/statement/q42-F078E5B3");
    CHECK(upper == graph->get_node("wds:Q42-F078E5B3", "wikidata"));
    CHECK(lower == graph->get_node("wds:q42-F078E5B3", "wikidata"));
    CHECK(upper != lower);
}

// The pattern of a row keeps IRIs distinct: `p:P2738` serves as the name of
// <http://www.wikidata.org/prop/P2738>, and the entity namespace combined
// with identical text does not constitute an entity id, thus it stays a node in
// the IRI language.
TEST_CASE("iri rows: a local name that the row refuses keeps its IRI as its name")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    auto* const                 graph = interactive.graph();
    interactive.process(".import rdf");

    const Node property = graph->iri("http://www.wikidata.org/prop/P2738");
    const Node refused  = graph->iri("http://www.wikidata.org/entity/p:P2738");
    CHECK(property == graph->get_node("p:P2738", "wikidata"));
    CHECK(refused == graph->get_node("http://www.wikidata.org/entity/p:P2738", iri_language));
    CHECK(refused != property);

    interactive.process(".lang wikidata");
    CHECK(echo(collector, interactive, "x p <http://www.wikidata.org/entity/p:P2738>") == "x p <http://www.wikidata.org/entity/p:P2738>");
}

// An IRI refers to a single node throughout the duration of its network. A
// network built without a row of the module rdf holds nodes named by IRIs that
// the row would map onto other names (network_without_rows). Loaded into a
// session, it meets the module at its first IRI. The module leaves such a row
// out, the IRIs continue to name their nodes, its other rows are taken, and a
// note names each row left out with its first node and their count, once per
// network: the line that brought the first IRI runs on rather than failing, and
// the IRIs of the network keep the nodes they had.
TEST_CASE("iri rows: rdf leaves out a row that a loaded network stands against, with one note, and the line runs on")
{
    const auto file = network_without_rows("without_rows");

    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    auto* const                 graph = interactive.graph();
    interactive.process(".load " + file.string());
    const Node q42 = graph->get_node("http://www.wikidata.org/entity/Q42", iri_language);
    REQUIRE(q42 != 0);

    const std::string note = "Note: this network holds nodes whose IRIs the rows of the module rdf for <http://www.wikidata.org/entity/> (2 nodes, the first "
                             "<http://www.wikidata.org/entity/Q42>), <http://www.wikidata.org/prop/direct/> (1 node, the first <http://www.wikidata.org/prop/direct/P31>) "
                             "would map onto other names, so these rows are left out and those IRIs keep naming the nodes they name.";
    collector.clear();
    CHECK_NOTHROW(interactive.process("<http://www.wikidata.org/entity/Q42> <http://www.wikidata.org/prop/direct/P31> <http://www.wikidata.org/entity/Q7>"));
    CHECK(count_outputs_containing(collector, "Note:") == 1);
    CHECK(any_output_contains(collector, note));
    CHECK(answers(collector, interactive, "<http://www.wikidata.org/entity/Q42> <http://www.wikidata.org/prop/direct/P31> X")
          == std::vector<std::string>{"<http://www.wikidata.org/entity/Q42> <http://www.wikidata.org/prop/direct/P31> <http://www.wikidata.org/entity/Q5>",
                                      "<http://www.wikidata.org/entity/Q42> <http://www.wikidata.org/prop/direct/P31> <http://www.wikidata.org/entity/Q7>"});
    CHECK(graph->find_iri("http://www.wikidata.org/entity/Q42") == q42);
    CHECK(graph->get_node("Q42", "wikidata") == 0);
    CHECK(graph->iri("http://www.wikidata.org/prop/P2738") == graph->get_node("p:P2738", "wikidata"));

    collector.clear();
    interactive.process("<http://www.wikidata.org/entity/Q1> <http://www.wikidata.org/prop/direct/P31> <http://www.wikidata.org/entity/Q5>");
    interactive.process(".import rdf");
    CHECK_FALSE(any_output_contains(collector, "Note:"));

    // Another load is another network, which meets the module anew.
    interactive.process(".load " + file.string());
    collector.clear();
    interactive.process("<http://www.wikidata.org/entity/Q42> <http://www.wikidata.org/prop/direct/P31> <http://www.wikidata.org/entity/Q5>");
    CHECK(count_outputs_containing(collector, note) == 1);
    fs::remove(file);
}

// A `?` line asserts its request in a quiet first pass, which drops what the
// output says. When the request brings the first IRI of a loaded network, the
// module rdf is imported within that pass, and its note on the rows it leaves
// out belongs to the session rather than to the pass: it is printed, once,
// as it is behind any other line.
TEST_CASE("iri rows: the note of rdf comes when a ? line brings the first IRI of a loaded network")
{
    const auto                  file = network_without_rows("question");
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    interactive.process(".load " + file.string());
    fs::remove(file);

    collector.clear();
    interactive.process("? <http://www.wikidata.org/entity/Q1> <http://www.wikidata.org/prop/direct/P31> <http://www.wikidata.org/entity/Q5>");
    CHECK(count_outputs_containing(collector, "Note: this network holds nodes whose IRIs the rows of the module rdf for <http://www.wikidata.org/entity/> (2 nodes") == 1);
    CHECK(interactive.graph()->find_iri("http://www.wikidata.org/entity/Q1") == interactive.graph()->get_node("http://www.wikidata.org/entity/Q1", iri_language));
}

// The longest namespace decides, so a row registered beneath a row
// belonging to the module claims the IRIs underneath it. Once a
// statement has been written over such an IRI, the node named by the id
// becomes the node associated with the IRI, and `zelph/namespace`
// refuses a row that would give the IRI a different name. Before any IRI
// within the namespace was written, the same row is taken.
TEST_CASE("iri rows: zelph/namespace refuses a row below a row of rdf once a node was mapped through that row")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    auto* const                 graph = interactive.graph();
    interactive.process(".import rdf");

    const std::string below = R"(%(zelph/namespace "http://www.wikidata.org/entity/Q" "mine" "" "[0-9]+"))";

    SUBCASE("behind a statement over an IRI of the namespace")
    {
        interactive.process("<http://www.wikidata.org/entity/Q42> p x");
        const Node q42 = graph->get_node("Q42", "wikidata");
        REQUIRE(q42 != 0);

        CHECK_THROWS_WITH(interactive.process(below),
                          doctest::Contains("(language 'mine', name prefix '', pattern '[0-9]+') is not registered: this network holds a node whose IRI the row would map onto "
                                            "another name. It is <http://www.wikidata.org/entity/Q42>, which carries the name \"Q42\" in the language \"wikidata\" and would get the "
                                            "name \"42\" in the language \"mine\"."));
        CHECK(graph->find_iri("http://www.wikidata.org/entity/Q42") == q42);
        CHECK(graph->get_node("42", "mine") == 0);
        CHECK(echo(collector, interactive, "<http://www.wikidata.org/entity/Q42> q y") == "Q42 q y");
    }

    SUBCASE("before any IRI of the namespace")
    {
        CHECK_NOTHROW(interactive.process(below));
        interactive.process("<http://www.wikidata.org/entity/Q42> p x");
        CHECK(graph->get_node("42", "mine") != 0);
        CHECK(graph->get_node("Q42", "wikidata") == 0);
    }
}

// Two rows map onto the bare id: the entity P31 and the direct property P31
// represent the single node that a network built from the JSON dump holds
// for the property. Among the two IRIs, the canonical one is the entity,
// which comes first in the sequence determined by the byte order.
TEST_CASE("iri rows: wd:P31 and wdt:P31 are the one node P31, whose IRI is the entity")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    auto* const                 graph = interactive.graph();
    interactive.process(".import rdf");

    const Node entity = graph->iri("http://www.wikidata.org/entity/P31");
    CHECK(graph->iri("http://www.wikidata.org/prop/direct/P31") == entity);
    CHECK(entity == graph->get_node("P31", "wikidata"));
    CHECK(janet_value(collector, interactive, "(zelph/iri-of (zelph/iri \"http://www.wikidata.org/prop/direct/P31\"))") == "\"http://www.wikidata.org/entity/P31\"");
}

// The patterns of the Wikidata rows, at their edges: an identifier contains
// no leading zero, a lexeme's form and sense follow behind `-F` and `-S`,
// and the hashes for references and values are written in lowercase. What a
// pattern excludes remains a node in the IRI language.
TEST_CASE("iri rows: the patterns of the Wikidata rows accept ids, forms and senses, and lowercase hashes")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    auto* const                 graph = interactive.graph();
    interactive.process(".import rdf");

    const auto named = [&](const std::string& iri, const std::string& name)
    { return graph->iri(iri) == graph->get_node(name, "wikidata"); };
    const auto unmapped = [&](const std::string& iri)
    { return graph->iri(iri) == graph->get_node(iri, iri_language); };

    CHECK(named("http://www.wikidata.org/entity/L1-F2", "L1-F2"));
    CHECK(named("http://www.wikidata.org/entity/L1-S3", "L1-S3"));
    CHECK(named("http://www.wikidata.org/entity/E10", "E10"));
    CHECK(unmapped("http://www.wikidata.org/entity/Q042"));
    CHECK(unmapped("http://www.wikidata.org/entity/L1-F02"));
    CHECK(unmapped("http://www.wikidata.org/prop/direct/Q42"));

    CHECK(named("http://www.wikidata.org/value/3ec3ee5e", "wdv:3ec3ee5e"));
    CHECK(unmapped("http://www.wikidata.org/value/3EC3EE5E"));
    CHECK(named("http://www.wikidata.org/reference/355b5632", "wdref:355b5632"));
    CHECK(unmapped("http://www.wikidata.org/reference/355B5632"));
}

// A vocabulary lacking a row keeps its full IRIs: the nodes from rdf,
// rdfs, owl and schema.org are nodes in the IRI language, both with and
// without the module.
TEST_CASE("iri rows: a vocabulary without a row keeps its full IRIs")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    auto* const                 graph = interactive.graph();
    interactive.process(".import rdf");

    for (const std::string iri : {"http://www.w3.org/1999/02/22-rdf-syntax-ns#type", "http://www.w3.org/2000/01/rdf-schema#label", "http://www.w3.org/2002/07/owl#sameAs", "http://schema.org/name"})
    {
        CAPTURE(iri);
        CHECK(graph->iri(iri) == graph->get_node(iri, iri_language));
    }
}

// An IRI names the same node across every script. The engine knows no
// Wikidata of its own; the session imports the module rdf before the
// namespace table is first asked about an IRI, so
// <http://www.wikidata.org/entity/Q42> is the item Q42 regardless of whether
// a script imported the module, and of which path brought the first IRI: a
// statement, a command, the functions for Janet, the guard of the IRI
// language, or a row of the script's own. The import announces no file, as
// nobody typed it. The engine's row is active from the start, so its
// vocabulary has its IRIs before any import occurs.
TEST_CASE("iri rows: the first IRI of a session imports the module rdf, whichever path brings it")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    auto* const                 graph = interactive.graph();
    REQUIRE(rows_in_force(*graph) == std::set<std::tuple<std::string, std::string, std::string>>{{"https://zelph.org/ns#", "zelph", "zelph:"}});
    CHECK(graph->iri("https://zelph.org/ns#lt") == graph->get_node("zelph:lt", "zelph"));

    SUBCASE("a statement")
    {
        interactive.process("<http://www.wikidata.org/entity/Q42> p x");
    }
    SUBCASE("a command")
    {
        interactive.process(".name <http://www.wikidata.org/entity/Q42> en douglas");
    }
    SUBCASE("zelph/iri")
    {
        interactive.process(R"(%(zelph/iri "http://www.wikidata.org/entity/Q42"))");
    }
    SUBCASE("zelph/iri-of")
    {
        interactive.process(R"(%(zelph/iri-of (zelph/resolve "x")))");
    }
    SUBCASE("zelph/literal")
    {
        // A new value node asks the table about the IRI of its datatype,
        // just as zelph/iri asks about its IRI.
        interactive.process(R"(%(zelph/literal "v" "http://www.w3.org/2001/XMLSchema#string"))");
    }
    SUBCASE("the guard of the IRI language")
    {
        interactive.process(".name x <iri> http://example.org/x");
    }
    SUBCASE("zelph/namespace")
    {
        interactive.process(R"(%(zelph/namespace "http://example.org/" "ex" "ex:" "[a-z]+"))");
    }

    const auto rows = rows_in_force(*graph);
    CHECK(std::includes(rows.begin(), rows.end(), specified_rows.begin(), specified_rows.end()));
    CHECK(graph->iri("http://www.wikidata.org/entity/Q42") == graph->get_node("Q42", "wikidata"));
    CHECK_FALSE(any_event_contains(collector, "Importing file"));
}

// Importing a module a second time does not alter a registered row, so a
// script can import rdf regardless of the import brought by its first IRI.
// When the module is imported by hand before that IRI, its own registration
// is the first question to the table, and it finds the module imported: it
// imports nothing a second time and makes no mention of it, and neither does
// the IRI. Following that IRI, the import is skipped as a second import is.
// The rows remain unaltered, no note is printed, and no node is made.
TEST_CASE("iri rows: importing rdf by hand, before or after the first IRI, changes nothing")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    auto* const                 graph = interactive.graph();

    SUBCASE("before the first IRI")
    {
        interactive.process(".import rdf");
        CHECK(any_event_contains(collector, "Importing file"));
        CHECK_FALSE(any_event_contains(collector, "Skipping"));
        const auto rows = graph->namespace_rows();
        collector.clear();
        interactive.process("x p <http://www.wikidata.org/entity/Q42>");
        CHECK_FALSE(any_event_contains(collector, "Skipping"));
        CHECK(graph->namespace_rows() == rows);
    }

    SUBCASE("after the first IRI")
    {
        interactive.process("x p <http://www.wikidata.org/entity/Q42>");
        const auto rows   = graph->namespace_rows();
        const auto before = graph->count();
        collector.clear();
        interactive.process(".import rdf");
        CHECK(any_event_contains(collector, "Skipping already imported"));
        CHECK(graph->namespace_rows() == rows);
        CHECK(graph->count() == before);
        CHECK_FALSE(any_event_contains(collector, "Note:"));
    }

    CHECK(graph->find_iri("http://www.wikidata.org/entity/Q42") == graph->get_node("Q42", "wikidata"));
}

// A module that provides the id rdf takes the place of rdf, just as it does
// for `.import rdf`: where such a module was imported, the first IRI imports
// nothing further and says nothing about it, and the rows in force belong to
// the module. A module with rows of its own meets the first question with
// its own registration while being imported; a module lacking rows meets it
// at the first IRI, at the top level of the session, where importing rdf in
// its place would cause the session to fail with the warning about a module
// id that another module provides.
TEST_CASE("iri rows: a module that provides the id rdf takes its place at the first IRI")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    auto* const                 graph            = interactive.graph();
    const auto                  only_the_engines = std::set<std::tuple<std::string, std::string, std::string>>{{"https://zelph.org/ns#", "zelph", "zelph:"}};

    SUBCASE("a module with rows of its own")
    {
        const auto provider = write_file("own_rows.zph", ".provides rdf\n%(zelph/namespace \"http://www.wikidata.org/entity/\" \"mine\" \"wd:\" \"Q[0-9]+\")\n");
        interactive.process(".import " + provider.string());
        fs::remove(provider);
        CHECK_FALSE(any_event_contains(collector, "kipping"));

        collector.clear();
        interactive.process("<http://www.wikidata.org/entity/Q42> p x");
        auto expected = only_the_engines;
        expected.insert({"http://www.wikidata.org/entity/", "mine", "wd:"});
        CHECK(rows_in_force(*graph) == expected);
        CHECK(graph->find_iri("http://www.wikidata.org/entity/Q42") == graph->get_node("wd:Q42", "mine"));
    }

    SUBCASE("a module without rows")
    {
        const auto provider = write_file("no_rows.zph", ".provides rdf\n");
        interactive.process(".import " + provider.string());
        fs::remove(provider);

        collector.clear();
        interactive.process("<http://www.wikidata.org/entity/Q42> p x");
        CHECK(rows_in_force(*graph) == only_the_engines);
        CHECK(graph->find_iri("http://www.wikidata.org/entity/Q42") == graph->get_node("http://www.wikidata.org/entity/Q42", iri_language));
    }

    CHECK_FALSE(any_event_contains(collector, "kipping"));
    CHECK_FALSE(interactive.had_failure());
}

// A module that provides the id rdf takes the place of rdf once it is
// imported in full. Its lines may bring the first IRI of the network before
// its rows come, and a module that fails after that releases the id: the
// next IRI imports rdf. The IRI of the failed module did not count as the
// first one, which would have left the network without the rows of either
// module.
TEST_CASE("iri rows: after a module that provides the id rdf fails, the next IRI imports rdf")
{
    const auto                  provider = write_file("failing_provider.zph", ".provides rdf\n<http://example.org/x> <http://example.org/p> <http://example.org/o>\n%(error \"the provider fails\")\n");
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    auto* const                 graph = interactive.graph();
    CHECK_THROWS_WITH(interactive.process(".import " + provider.string()), doctest::Contains("the provider fails"));
    fs::remove(provider);
    CHECK(rows_in_force(*graph) == std::set<std::tuple<std::string, std::string, std::string>>{{"https://zelph.org/ns#", "zelph", "zelph:"}});

    interactive.process("<http://www.wikidata.org/entity/Q42> <http://www.wikidata.org/prop/direct/P31> <http://www.wikidata.org/entity/Q5>");
    CHECK(rows_in_force(*graph) == specified_rows);
    CHECK(graph->find_iri("http://www.wikidata.org/entity/Q42") == graph->get_node("Q42", "wikidata"));
}

// A script can register a row of its own for a namespace that rdf also maps.
// Registered before the first IRI of the script, the row is the first question
// to the table, so rdf comes before it, and the row takes the place of the row
// of rdf, through which no node has yet been mapped. Had rdf come after it, at
// the first IRI, the row of rdf would have taken the place of the script's row
// in turn. The other rows of rdf remain in force.
TEST_CASE("iri rows: a row that a script registers before its first IRI stays in force over the row of rdf")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    auto* const                 graph = interactive.graph();
    interactive.process(R"(%(zelph/namespace "http://www.wikidata.org/entity/" "mine" "my:" "Q[1-9][0-9]*"))");
    interactive.process("<http://www.wikidata.org/entity/Q42> <http://www.wikidata.org/prop/direct/P31> <http://www.wikidata.org/entity/Q5>");

    const auto rows = rows_in_force(*graph);
    CHECK(rows.count({"http://www.wikidata.org/entity/", "mine", "my:"}) == 1);
    CHECK(rows.count({"http://www.wikidata.org/entity/", "wikidata", ""}) == 0);
    CHECK(rows.count({"http://www.wikidata.org/prop/direct/", "wikidata", ""}) == 1);
    CHECK(graph->find_iri("http://www.wikidata.org/entity/Q42") == graph->get_node("my:Q42", "mine"));
    CHECK(graph->get_node("Q42", "wikidata") == 0);
}

// The first IRI imports rdf from the standard library alone, where .import
// looks after the working directory. A file named rdf.zph in the working
// directory is no module that the script asked for, and it does not run at
// the first IRI; an `.import rdf` typed by hand still finds it first, as an
// `.import` finds any file there.
TEST_CASE("iri rows: the first IRI imports rdf from the standard library, not from the working directory")
{
    const auto directory = fs::temp_directory_path() / "zelph_iri_display_working_directory";
    fs::create_directories(directory);
    std::ofstream(directory / "rdf.zph") << "%(zelph/out \"the rdf of the working directory\")\n";
    {
        const WorkingDirectory      working_directory;
        zelph::io::OutputCollector  collector;
        zelph::console::Interactive interactive(collector.sink());
        interactive.process("%(os/cd \"" + directory.generic_string() + "\")");

        SUBCASE("the first IRI")
        {
            interactive.process("<http://www.wikidata.org/entity/Q42> p x");
            CHECK_FALSE(any_output_contains(collector, "the rdf of the working directory"));
            CHECK(rows_in_force(*interactive.graph()) == specified_rows);
        }

        SUBCASE("an .import rdf typed by hand")
        {
            interactive.process(".import rdf");
            CHECK(any_output_contains(collector, "the rdf of the working directory"));
        }
    }
    fs::remove_all(directory);
}

// The rows of rdf belong to the network they were registered for. `.new`
// makes a new engine, and a load sets the table to the engine's row and the
// rows from its file; in both cases, the next IRI imports the module anew,
// ensuring the IRIs of the new network are mapped just as they are in every
// other network.
TEST_CASE("iri rows: after .new and after .load the next IRI imports rdf again")
{
    const auto                  file = fs::temp_directory_path() / "zelph_iri_display_again.bin";
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    const auto                  only_the_engines = std::set<std::tuple<std::string, std::string, std::string>>{{"https://zelph.org/ns#", "zelph", "zelph:"}};

    interactive.process("x p <http://www.wikidata.org/entity/Q42>");
    REQUIRE(rows_in_force(*interactive.graph()) == specified_rows);

    interactive.process(".new");
    CHECK(rows_in_force(*interactive.graph()) == only_the_engines);
    interactive.process("x p <http://www.wikidata.org/entity/Q42>");
    CHECK(rows_in_force(*interactive.graph()) == specified_rows);

    interactive.process(".save " + file.string());
    interactive.process(".load " + file.string());
    fs::remove(file);
    CHECK(rows_in_force(*interactive.graph()).size() < specified_rows.size());
    interactive.process("y q <http://www.wikidata.org/prop/P2738>");
    CHECK(rows_in_force(*interactive.graph()) == specified_rows);
    CHECK(interactive.graph()->find_iri("http://www.wikidata.org/prop/P2738") == interactive.graph()->get_node("p:P2738", "wikidata"));
}

// --- the import of rdf in the middle of a line --------------------------------
//
// The first IRI of a network may come in the middle of a line, and the import
// of rdf runs there, alongside whatever the line holds: in a rule under
// construction, in a Janet block, in a command, in a statement. Each case
// holds one thing that the line keeps throughout.

// The parser asks the namespace table as it walks the tree of a line:
// whether the predicate of a statement about a statement is the relation ~,
// among others, and for a `?` line first whether the line carries a
// condition operator, which a walk of its own answers. The first such
// question of a network imports rdf right there, and the import runs Janet
// code, which may collect garbage while the tree is reachable only through
// the walk. A module rdf that collects garbage upon import, here from a
// library that ZELPH_STDLIB names, where a user keeps a library of their own,
// reaches the collection that a larger module reaches by chance: the tree
// outlives it, and the line conveys what it says.
TEST_CASE("iri rows: rdf imported while the parser walks a line leaves the line intact")
{
    const auto library = fs::temp_directory_path() / "zelph_iri_display_library";
    fs::create_directories(library);
    std::ofstream(library / "rdf.zph") << ".provides rdf\n%\n(gccollect)\n(def- junk @[])\n(loop [i :range [0 100000]] (array/push junk (string \"junk\" i)))\n"
                                          "(gccollect)\n(zelph/out \"the library's own rdf\")\n%\n";
    {
        const ScopedEnvironment     environment({{"ZELPH_STDLIB", library.string()}});
        zelph::io::OutputCollector  collector;
        zelph::console::Interactive interactive(collector.sink());

        SUBCASE("a statement")
        {
            CHECK_NOTHROW(interactive.process("(a b c) <http://example.org/p> d"));
            CHECK(any_output_contains(collector, "the library's own rdf"));
            CHECK(answers(collector, interactive, "(a b c) <http://example.org/p> X") == std::vector<std::string>{"(a b c) <http://example.org/p> d"});
        }

        // The walk meets rdfs:comment, whose question imports the module,
        // before it reaches the negation written out, which it refuses.
        SUBCASE("a ? line")
        {
            CHECK_THROWS_WITH(interactive.process("? ((a b c) rdfs:comment d) and ((e f g) ~ negation)"), doctest::Contains("a condition operator (¬, ≈, ⁺, ∗) has neither"));
            CHECK(any_output_contains(collector, "the library's own rdf"));
        }
    }
    fs::remove_all(library);
}

// A Janet block names its variables as symbols, and a rule built from them
// needs the same variable for each symbol. The import's own block began with
// no variable and cleared the map of the block it executed within, so when
// the first IRI came in the consequence of a rule, the symbols that the
// consequence repeats from the condition named new variables. The parser
// builds the rule of the module rdf-types in the same way, which the case on
// that module holds.
TEST_CASE("iri rows: rdf imported inside a Janet block leaves the block its variables")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    process_lines(interactive, R"(%
(zelph/fact (zelph/fact 'X "p" 'Y) "=>" (zelph/fact 'Y (zelph/iri "http://example.org/q") 'X))
%
a p b
)");
    CHECK(rows_in_force(*interactive.graph()) == specified_rows);
    CHECK(answers(collector, interactive, "b <http://example.org/q> X") == std::vector<std::string>{"b <http://example.org/q> a"});
}

// A command runs in every state of the reader, even within an open `%` block,
// where the reader gathers code until the closing `%`. The module's own `%`
// would have closed that block and run the collected code, and the module's
// code would have been read as statements: the block remains open throughout
// the import, and its code runs when the block concludes.
TEST_CASE("iri rows: rdf imported by a command inside an open Janet block leaves the block open")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    process_lines(interactive, R"(%
(def answer 41)
.name <http://www.wikidata.org/entity/Q42> en douglas
(zelph/out (string "the answer is " (+ answer 1)))
%
)");
    CHECK(any_output_contains(collector, "the answer is 42"));
    CHECK(rows_in_force(*interactive.graph()) == specified_rows);
    CHECK(interactive.graph()->get_node("douglas", "en") == interactive.graph()->get_node("Q42", "wikidata"));
}

// A `%(` expression may extend across lines, and Janet's reader keeps what it
// has read of them until the expression closes. A command between those
// lines runs alongside the expression, and the end of the module that its
// first IRI imported dropped the reader: the next line of the expression went
// to no reader, and the session crashed. A module whose own `%(` expression
// extends across lines, as one from a library that ZELPH_STDLIB names may,
// replaced the reader as well. The expression remains open across the import,
// and its code runs once it closes.
TEST_CASE("iri rows: rdf imported by a command between the lines of a % expression leaves the expression open")
{
    const auto library = fs::temp_directory_path() / "zelph_iri_display_expression";
    fs::create_directories(library);
    std::ofstream(library / "rdf.zph") << ".provides rdf\n%(zelph/out\n  \"the library's own rdf\")\n";
    {
        zelph::io::OutputCollector  collector;
        zelph::console::Interactive interactive(collector.sink());
        const std::string           lines = "%(zelph/out (string \"the answer is \" (+ 1\n.name <http://www.wikidata.org/entity/Q42> en douglas\n41)))";

        SUBCASE("rdf of the standard library")
        {
            process_lines(interactive, lines);
            CHECK(rows_in_force(*interactive.graph()) == specified_rows);
        }

        SUBCASE("rdf with an expression of its own across lines")
        {
            const ScopedEnvironment environment({{"ZELPH_STDLIB", library.string()}});
            process_lines(interactive, lines);
            CHECK(any_output_contains(collector, "the library's own rdf"));
        }

        CHECK(any_output_contains(collector, "the answer is 42"));
        CHECK_FALSE(interactive.is_accumulating());
    }
    fs::remove_all(library);
}

// A statement can extend across multiple lines, and a command between them
// leaves it unfinished. The module's lines are read beside the statement
// rather than being added to its end, and the end of the module leaves the
// statement to the line instead of dispatching it as an input that ends
// unfinished.
TEST_CASE("iri rows: rdf imported by a command inside an unfinished statement leaves the statement unfinished")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    process_lines(interactive, "(a p\n.name <http://www.wikidata.org/entity/Q42> en douglas\nb) q c");
    CHECK(rows_in_force(*interactive.graph()) == specified_rows);
    CHECK(interactive.graph()->get_node("douglas", "en") == interactive.graph()->get_node("Q42", "wikidata"));
    CHECK(answers(collector, interactive, "(a p b) q X") == std::vector<std::string>{"(a p b) q c"});
}

// The Janet blocks of a session share one environment, and the names that a
// script defines there are its own. The module rdf, imported in the middle of
// the script by its first IRI, defined the names of its block there too, so a
// script that had defined `rows` found the rows of the module in it after its
// first IRI, and the import set the arguments of the module, (dyn :args), in
// the environment as well. No existing name in the environment is altered, and
// no new name is added.
TEST_CASE("iri rows: rdf imported by the first IRI leaves the Janet environment of the session as it was")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    process_lines(interactive, R"(%(def rows @[1 2 3])
%(def entity-id "mine")
%(def names-before (keys (curenv)))
<http://www.wikidata.org/entity/Q42> <http://www.wikidata.org/prop/direct/P31> <http://www.wikidata.org/entity/Q5>
)");
    REQUIRE(rows_in_force(*interactive.graph()) == specified_rows);
    CHECK(janet_value(collector, interactive, "rows") == "@[1 2 3]");
    CHECK(janet_value(collector, interactive, "entity-id") == "\"mine\"");
    CHECK(janet_value(collector, interactive, "(filter |(not (index-of $ names-before)) (keys (curenv)))") == "@[]");
}

// A script named on the command line reads its arguments as (dyn :args). The
// import of a module hands the module arguments of its own, and the module that
// the first IRI of the script imported left the script without its arguments
// from that line onward: those arguments remain the script's.
TEST_CASE("iri rows: rdf imported by the first IRI of a script leaves the script its arguments")
{
    const auto                  script = write_file("arguments.zph", "%(zelph/out (string \"before: \" (string/join (dyn :args) \" \")))\n"
                                                                     "<http://example.org/x> p o\n"
                                                                     "%(zelph/out (string \"after: \" (string/join (dyn :args) \" \")))\n");
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    interactive.process_file(script.string(), {"first", "second"});
    fs::remove(script);
    CHECK(rows_in_force(*interactive.graph()) == specified_rows);
    CHECK(any_output_contains(collector, "before: first second"));
    CHECK(any_output_contains(collector, "after: first second"));
}

// What a line asserts is the input whose deductions a session shows. The
// import of a module drops the input that its own line captured, which for
// `.import` is command syntax: here it would have dropped the statement that
// brought the first IRI, and the deduction that follows from it would have
// been withheld.
TEST_CASE("iri rows: rdf imported in the middle of a statement keeps the statement's input, and its deductions show")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    interactive.process("(X p Y) => (Y r X)");

    collector.clear();
    interactive.process("a p <http://example.org/b>");
    CHECK(rows_in_force(*interactive.graph()) == specified_rows);
    CHECK(any_deduction_of(collector, "<http://example.org/b> r a"));
}

// A module that an `.import` brings while auto-run is on owes the session the
// run it postponed, which it performs upon completion. Imported in the middle
// of a line, it would run inference there, before the line had written what
// it writes: the line runs once, at its own end.
TEST_CASE("iri rows: rdf imported in the middle of a line runs no inference of its own")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    REQUIRE(interactive.is_auto_run_active());

    const auto runs = interactive.graph()->completed_runs();
    interactive.process("a p <http://example.org/b>");
    CHECK(rows_in_force(*interactive.graph()) == specified_rows);
    CHECK(interactive.graph()->completed_runs() == runs + 1);
}

// A `?` line asserts its request, infers in a quiet pass, and then asks for
// the value of the request. When it brings the first IRI of a session, rdf
// is imported within the first pass, and both passes map the IRIs through
// its rows: the line answers as it does after an `.import rdf`.
TEST_CASE("iri rows: a ? line that brings the first IRI of a session answers as after .import rdf")
{
    const std::string rule     = "(X is-a Y) => ((X is-a Y) = Y)";
    const std::string question = "? <http://www.wikidata.org/entity/Q42> is-a <http://www.wikidata.org/entity/Q5>";

    std::vector<std::string> expected;
    {
        zelph::io::OutputCollector  collector;
        zelph::console::Interactive imported(collector.sink());
        imported.process(".import rdf");
        imported.process(rule);
        collector.clear();
        imported.process(question);
        expected = collect_answers(collector);
    }
    REQUIRE_FALSE(expected.empty());

    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    interactive.process(rule);
    collector.clear();
    interactive.process(question);
    CHECK(rows_in_force(*interactive.graph()) == specified_rows);
    CHECK(collect_answers(collector) == expected);
    CHECK(interactive.graph()->find_iri("http://www.wikidata.org/entity/Q42") == interactive.graph()->get_node("Q42", "wikidata"));
}

// The SPARQL front end keeps its own pair of lists and refrains from importing
// `rdf`, thus registering no row when it is imported.
TEST_CASE("iri rows: importing sparql registers no row")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    interactive.process(".import sparql");
    CHECK(rows_in_force(*interactive.graph()) == std::set<std::tuple<std::string, std::string, std::string>>{{"https://zelph.org/ns#", "zelph", "zelph:"}});
}

// `rdf:type` is an IRI node, just like any other, and not zelph's own `~`,
// which also carries the declarations of the engine. The module
// `rdf-types` serves as the connection that the specification names for a
// session wishing to incorporate the classes of RDF data into its rules
// over `~`: one rule, which transforms anything having that class as its
// `rdf:type` into an instance of the class. Without this module, the two
// relations remain separate. The rule is expressed using a predeclared
// prefix, ensuring it refers to the same node across every session
// language, and the module leaves the session language alone. Its rule
// writes the first IRI of the session, so the rows of rdf come in the
// middle of building the rule, whose variables stay its own: a variable
// that the consequence named anew would leave the rule with nothing to
// derive.
TEST_CASE("iri rows: the module rdf-types makes an rdf:type statement a statement over ~")
{
    const std::string type = "http://www.w3.org/1999/02/22-rdf-syntax-ns#type";

    for (const std::string lang : {"zelph", "en"})
    {
        CAPTURE(lang);
        zelph::io::OutputCollector  collector;
        zelph::console::Interactive interactive(collector.sink());
        auto* const                 graph = interactive.graph();
        interactive.process(".lang " + lang);

        SUBCASE("without the module")
        {
            process_lines(interactive, "alice rdf:type Person\n.run");
            CHECK(answers(collector, interactive, "alice ~ X").empty());
        }

        SUBCASE("with the module")
        {
            interactive.process(".import rdf-types");
            CHECK(graph->get_lang() == lang);
            CHECK(rows_in_force(*graph) == specified_rows);

            process_lines(interactive, "alice rdf:type Person\n<http://example.org/bob> <" + type + "> <http://example.org/Agent>\n.run");
            CHECK(answers(collector, interactive, "alice ~ X") == std::vector<std::string>{"alice ~ Person"});
            CHECK(answers(collector, interactive, "X ~ <http://example.org/Agent>") == std::vector<std::string>{"<http://example.org/bob> ~ <http://example.org/Agent>"});

            // The statement over rdf:type remains what it is, beside the
            // one it gave rise to.
            CHECK(answers(collector, interactive, "alice rdf:type X") == std::vector<std::string>{"alice rdf:type Person"});
        }
    }
}

// A network records the rows via which its nodes were mapped and stores
// them alongside itself, enabling a session that loads it to map the same
// IRIs to the same nodes without importing the module. A module that later
// registers a different row for such a namespace is told once that the
// recorded row remains in place.
TEST_CASE("iri rows: a loaded network maps the same IRIs to the same nodes without the module")
{
    const auto file = fs::temp_directory_path() / "zelph_iri_display_rows.bin";

    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    process_lines(interactive, R"(
.import rdf
<http://www.wikidata.org/entity/Q42> <http://www.wikidata.org/prop/direct/P31> <http://www.wikidata.org/entity/Q5>
<http://www.wikidata.org/entity/Q42> <http://www.wikidata.org/prop/P2738> <http://www.wikidata.org/entity/statement/Q42-F078E5B3>
)");

    const std::vector<std::string> iris = {"http://www.wikidata.org/entity/Q42", "http://www.wikidata.org/prop/direct/P31", "http://www.wikidata.org/entity/Q5", "http://www.wikidata.org/prop/P2738", "http://www.wikidata.org/entity/statement/Q42-F078E5B3"};
    std::vector<Node>              saved;
    for (const std::string& iri : iris)
        saved.push_back(interactive.graph()->find_iri(iri));
    const std::vector<std::string> answered = answers(collector, interactive, "<http://www.wikidata.org/entity/Q42> X Y");
    REQUIRE(answered.size() == 2);

    interactive.process(".save " + file.string());
    interactive.process(".new");
    interactive.process(".load " + file.string());

    // .new made the engine anew, so the graph is requested after it.
    auto* const graph = interactive.graph();
    for (std::size_t k = 0; k < iris.size(); ++k)
    {
        CAPTURE(iris[k]);
        CHECK(graph->find_iri(iris[k]) == saved[k]);
    }
    CHECK(answers(collector, interactive, "<http://www.wikidata.org/entity/Q42> X Y") == answered);

    collector.clear();
    interactive.process("%(zelph/namespace \"http://www.wikidata.org/entity/\" \"wikidata\" \"wd:\" \"Q[0-9]+\")");
    CHECK(count_outputs_containing(collector, "Note: nodes of this network were mapped through the row") == 1);
    collector.clear();
    interactive.process("%(zelph/namespace \"http://www.wikidata.org/entity/\" \"wikidata\" \"wd:\" \"Q[0-9]+\")");
    CHECK_FALSE(any_event_contains(collector, "Note:"));
    CHECK(graph->find_iri("http://www.wikidata.org/entity/Q42") == saved[0]);

    fs::remove(file);
}

// `.save-predicates` writes the rows that the network has recorded, just
// as `.save` does: a slice of a Wikidata network, loaded into a session
// without the module, maps the same IRIs to the same nodes. Absent the
// rows, the loaded slice would hold the item Q42 under its name, and its
// IRI would make a second node, named by the full IRI in "<iri>".
TEST_CASE("iri rows: a network saved by .save-predicates maps the same IRIs to the same nodes without the module")
{
    const auto file = fs::temp_directory_path() / "zelph_iri_display_slice.bin";

    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    interactive.process(".import rdf");
    interactive.process("<http://www.wikidata.org/entity/Q42> <http://www.wikidata.org/prop/direct/P31> <http://www.wikidata.org/entity/Q5>");

    const std::vector<std::string> iris = {"http://www.wikidata.org/entity/Q42", "http://www.wikidata.org/prop/direct/P31", "http://www.wikidata.org/entity/Q5"};
    std::vector<Node>              saved;
    for (const std::string& iri : iris)
        saved.push_back(interactive.graph()->find_iri(iri));

    interactive.process(".save-predicates " + file.string() + " <http://www.wikidata.org/prop/direct/P31>");
    interactive.process(".new");
    interactive.process(".load " + file.string());

    // .new made the engine anew, so the graph is requested after it.
    auto* const graph = interactive.graph();
    for (std::size_t k = 0; k < iris.size(); ++k)
    {
        CAPTURE(iris[k]);
        CHECK(saved[k] != 0);
        CHECK(graph->find_iri(iris[k]) == saved[k]);
    }
    CHECK(answers(collector, interactive, "<http://www.wikidata.org/entity/Q42> X Y") == std::vector<std::string>{"Q42 P31 Q5"});

    fs::remove(file);
}

// `.name` with an IRI maps a node via a row, just as a statement does: it
// creates the node of the IRI under the row's name, or gives that name to
// the node that holds the new name. Either way, the network must record the
// row. Absent the record, the saved network loads into a session without
// the module as one where the node Q42 lacks an IRI: the IRI that the user
// named would become a second node, named within "<iri>".
TEST_CASE("iri rows: a node that .name creates or names for an IRI brings its row along in a saved network")
{
    const auto        file = fs::temp_directory_path() / "zelph_iri_display_named.bin";
    const std::string iri  = "http://www.wikidata.org/entity/Q42";

    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    interactive.process(".import rdf");

    SUBCASE("the node is created")
    {
        interactive.process(".name <" + iri + "> en Douglas");
    }

    SUBCASE("the node that holds the new name gets the name of the row")
    {
        interactive.process(".lang en");
        interactive.process("Douglas wrote Hitchhiker");
        interactive.process(".lang zelph");
        collector.clear();
        interactive.process(".name <" + iri + "> en Douglas");
        REQUIRE(any_output_contains(collector, "Node 'Douglas' ('en') exists, assigned name 'Q42' in 'wikidata'."));
    }

    const Node named = interactive.graph()->get_node("Q42", "wikidata");
    REQUIRE(named != 0);
    REQUIRE(named == interactive.graph()->get_node("Douglas", "en"));

    interactive.process(".save " + file.string());
    interactive.process(".new");
    interactive.process(".load " + file.string());

    // .new made the engine anew, so the graph is requested after it.
    auto* const graph = interactive.graph();
    CHECK(graph->find_iri(iri) == named);
    CHECK(graph->iri_of(named) == iri);

    fs::remove(file);
}

// --- commands ------------------------------------------------------------------

// A command that takes a node takes an IRI in the two forms a statement writes
// it: enclosed in angle brackets or as a prefixed name, since what zelph
// prints for an IRI node is what a user holds to refer to it. A command does
// not create a node, so an IRI for which the graph holds no node is
// unrecognized. Within quotes, the same text functions as a name.
TEST_CASE("iri commands: a command takes an IRI as its node argument")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    auto* const                 graph = interactive.graph();
    process_lines(interactive, R"(
<http://example.org/alice> knows <http://example.org/bob>
<http://example.org/bob> <http://www.w3.org/1999/02/22-rdf-syntax-ns#type> person
)");
    const Node alice = graph->find_iri("http://example.org/alice");
    const Node type  = graph->find_iri("http://www.w3.org/1999/02/22-rdf-syntax-ns#type");
    REQUIRE(alice != 0);
    REQUIRE(type != 0);

    SUBCASE(".node by the IRI and by a prefixed name")
    {
        collector.clear();
        interactive.process(".node <http://example.org/alice>");
        CHECK(any_event_contains(collector, "Node ID: " + std::to_string(alice)));
        CHECK(any_event_contains(collector, "Representation: <http://example.org/alice>"));

        collector.clear();
        interactive.process(".node rdf:type");
        CHECK(any_event_contains(collector, "Node ID: " + std::to_string(type)));
    }

    SUBCASE("a prefix that the session declares")
    {
        interactive.process(".prefix ex: <http://example.org/>");
        collector.clear();
        interactive.process(".node ex:alice");
        CHECK(any_event_contains(collector, "Node ID: " + std::to_string(alice)));
    }

    SUBCASE(".out and .in")
    {
        collector.clear();
        interactive.process(".out <http://example.org/alice>");
        CHECK(any_event_contains(collector, "<http://example.org/alice> knows <http://example.org/bob>"));
        collector.clear();
        interactive.process(".in rdf:type");
        CHECK(any_event_contains(collector, "<http://example.org/bob> rdf:type person"));
    }

    SUBCASE(".explain says that it is a node and no fact")
    {
        CHECK_THROWS_WITH(interactive.process(".explain <http://example.org/alice>"), doctest::Contains("is a node, not a fact"));
        CHECK_THROWS_WITH(interactive.process(".explain rdf:type"), doctest::Contains("is a node, not a fact"));
    }

    SUBCASE("an IRI the graph has no node for is unknown, and the command creates none")
    {
        const auto before = graph->count();
        CHECK_THROWS_WITH(interactive.process(".node <http://example.org/nobody>"), doctest::Contains("Unknown node '<http://example.org/nobody>'"));
        CHECK_THROWS_WITH(interactive.process(".node rdf:nothing"), doctest::Contains("Unknown node 'rdf:nothing'"));
        CHECK_THROWS_WITH(interactive.process(".out rdf:nothing"), doctest::Contains("Unknown node"));
        CHECK_THROWS_WITH(interactive.process(".in <http://example.org/nobody>"), doctest::Contains("Unknown node"));
        CHECK_THROWS_WITH(interactive.process(".remove <http://example.org/nobody>"), doctest::Contains("Unknown node"));
        CHECK(graph->count() == before);
        CHECK(graph->find_iri("http://example.org/nobody") == 0);
    }

    SUBCASE("in quotes the argument is a name")
    {
        interactive.process("\"rdf:type\" knows carol");
        const Node name = graph->get_node("rdf:type", "zelph");
        REQUIRE(name != 0);
        REQUIRE(name != type);
        collector.clear();
        interactive.process(".node \"rdf:type\"");
        CHECK(any_event_contains(collector, "Node ID: " + std::to_string(name)));
    }
}

// Within quotes, a text written like an IRI is a name, in `.name` just as
// in a statement: `.name x "<http://example.org/x>"` assigns that name to
// the node x in the session language, or in the language named, and does
// not create a node for the IRI. The hint towards the language "<iri>" is
// intended for the bracketed IRI written bare, which a statement reads as
// the node of the IRI. Given for the quoted text as well, it would
// eliminate any way to assign such a name to a node via `.name`, even
// though a statement writes one.
TEST_CASE("iri commands: .name gives a node a quoted name that is written like an IRI")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    auto* const                 graph = interactive.graph();
    interactive.process("x p y");
    const Node x = graph->get_node("x", "zelph");
    REQUIRE(x != 0);

    SUBCASE("in the session language")
    {
        CHECK_NOTHROW(interactive.process(".name x \"<http://example.org/x>\""));
        CHECK(graph->get_node("<http://example.org/x>", "zelph") == x);
        CHECK(answers(collector, interactive, "\"<http://example.org/x>\" p X") == std::vector<std::string>{"\"<http://example.org/x>\" p y"});
    }

    SUBCASE("in a language named with it")
    {
        CHECK_NOTHROW(interactive.process(".name x de \"<http://example.org/x>\""));
        CHECK(graph->get_node("<http://example.org/x>", "de") == x);
    }

    CHECK(graph->find_iri("http://example.org/x") == 0);
}

// `.name` takes an IRI as the node it names, and creates the node corresponding
// to the IRI where it creates the node associated with a name. The new name is
// always a name: a node gets an IRI as its name in the language "<iri>", where
// the name is the IRI stripped of brackets, and a bracketed IRI as the new name
// is refused with that hint. A token with a prefix is the text it spells.
TEST_CASE("iri commands: .name names the node of an IRI and gives a node an IRI only in <iri>")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    auto* const                 graph = interactive.graph();
    interactive.process("<http://example.org/bob> knows x");
    const Node bob = graph->find_iri("http://example.org/bob");
    const Node x   = graph->get_node("x", "zelph");
    REQUIRE(bob != 0);

    SUBCASE("an IRI as the node argument names the node of the IRI")
    {
        interactive.process(".name <http://example.org/bob> en Robert");
        CHECK(graph->get_node("Robert", "en") == bob);
    }

    SUBCASE("the node of an IRI that the graph does not hold is created, as a node of a name is")
    {
        interactive.process(".name rdf:type en type");
        CHECK(graph->get_node("type", "en") != 0);
        CHECK(graph->get_node("type", "en") == graph->find_iri("http://www.w3.org/1999/02/22-rdf-syntax-ns#type"));
    }

    SUBCASE("a node gets an IRI as its name in <iri>")
    {
        interactive.process(".name x <iri> http://example.org/x");
        CHECK(graph->find_iri("http://example.org/x") == x);
        CHECK(echo(collector, interactive, "y knows <http://example.org/x>") == "y knows x");
    }

    SUBCASE("a name in <iri> that is no IRI is refused")
    {
        CHECK_THROWS_WITH(interactive.process(".name x <iri> foo"), doctest::Contains("cannot be a name in the language \"<iri>\""));
        CHECK(graph->get_node("foo", iri_language) == 0);
    }

    SUBCASE("a bracketed IRI as the new name is refused with the hint")
    {
        CHECK_THROWS_WITH(interactive.process(".name x <http://example.org/x>"), doctest::Contains(".name x <iri> http://example.org/x"));
        CHECK(graph->find_iri("http://example.org/x") == 0);
    }

    SUBCASE("a prefixed token as the new name is the name it spells")
    {
        interactive.process("z p rdf:foo");
        const Node foo = graph->find_iri("http://www.w3.org/1999/02/22-rdf-syntax-ns#foo");
        REQUIRE(foo != 0);

        interactive.process(".name x de rdf:foo");
        CHECK(graph->get_node("rdf:foo", "de") == x);
        interactive.process(".name x rdf:foo");
        CHECK(graph->get_node("rdf:foo", "zelph") == x);
        CHECK(graph->find_iri("http://www.w3.org/1999/02/22-rdf-syntax-ns#foo") == foo);
    }
}

// `.name zelph:eq de gleich` names the engine's comparison in German. The
// prefixed name is the IRI of the engine's row, which corresponds to the node
// named `zelph:eq` in `zelph` across every session language; read as a name in
// the session language, it would make a node of its own under `.lang en`.
TEST_CASE("iri commands: .name with a name of the engine's row creates and names the engine's node")
{
    for (const std::string lang : {"zelph", "en"})
    {
        CAPTURE(lang);
        zelph::io::OutputCollector  collector;
        zelph::console::Interactive interactive(collector.sink());
        auto* const                 graph = interactive.graph();
        interactive.process(".lang " + lang);
        collector.clear();
        interactive.process(".name zelph:eq de gleich");

        const Node gleich = graph->get_node("gleich", "de");
        CHECK(gleich != 0);
        CHECK(gleich == graph->get_node("zelph:eq", "zelph"));
        CHECK(gleich == graph->find_iri("https://zelph.org/ns#eq"));

        // The message names the node through the name and language assigned
        // to it by the table. Under `.lang en`, it would otherwise say that
        // the node it created is distinct from the node named `zelph:eq` in
        // `zelph`, which is precisely the node it created.
        CHECK(any_output_contains(collector, "Node 'zelph:eq' ('zelph') / 'gleich' ('de') does not exist yet in either language => created it."));
        CHECK_FALSE(any_output_contains(collector, "is a different one"));
    }
}

// A node that `.name` accesses via an IRI is named in its messages by the
// name and language assigned to it by the namespace table, even when the
// node already exists. The token as originally entered serves as a name for
// that node in no language: "Node 'ex:x' ('zelph') exists" and, under
// `.lang en`, "Node 'zelph:lt' ('en') exists" each named a node that the
// graph does not hold under that name.
TEST_CASE("iri commands: .name names a node it reached through an IRI by the name and the language of the table")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    auto* const                 graph = interactive.graph();

    SUBCASE("a node of the IRI language that exists gets a name")
    {
        process_lines(interactive, ".prefix ex: <http://example.org/>\nex:x p q");
        collector.clear();
        interactive.process(".name ex:x en ex-x");
        CHECK(any_output_contains(collector, "Node 'http://example.org/x' ('<iri>') exists, assigned name 'ex-x' in 'en'."));
        CHECK(graph->get_node("ex-x", "en") == graph->find_iri("http://example.org/x"));

        collector.clear();
        interactive.process(".name <http://example.org/x> en ex-x");
        CHECK(any_output_contains(collector, "Node 'http://example.org/x' ('<iri>') is already the node named 'ex-x' in 'en'."));
        CHECK_FALSE(any_output_contains(collector, "'ex:x'"));
    }

    SUBCASE("the engine's comparison that exists gets a name, under another session language")
    {
        process_lines(interactive, ".lang en\na zelph:lt b");
        collector.clear();
        interactive.process(".name zelph:lt de kleiner");
        CHECK(any_output_contains(collector, "Node 'zelph:lt' ('zelph') exists, assigned name 'kleiner' in 'de'."));
        CHECK_FALSE(any_output_contains(collector, "('en')"));
        CHECK(graph->get_node("kleiner", "de") == graph->get_node("zelph:lt", "zelph"));
    }

    SUBCASE("a node that a row names")
    {
        process_lines(interactive, ".import rdf\n<http://www.wikidata.org/entity/Q42> p q");
        collector.clear();
        interactive.process(".name <http://www.wikidata.org/entity/Q42> en Douglas");
        CHECK(any_output_contains(collector, "Node 'Q42' ('wikidata') exists, assigned name 'Douglas' in 'en'."));
    }
}

// `.name <IRI> <lang> <name>` where the node associated with the IRI and a
// node corresponding to that name both exist says that the two are one
// thing, and the two merge, just as they do when the node is provided via
// a name. The node of the IRI is not named by the typed token in the
// session language, so a test examining the names that left the IRI out
// refused the line with "exists in both languages as different nodes".
TEST_CASE("iri commands: .name with an IRI merges the node of the IRI with the node that holds the name")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    auto* const                 graph = interactive.graph();
    process_lines(interactive, R"(
.import rdf
<http://www.wikidata.org/entity/Q42> p q
<http://example.org/x> p q
.lang en
Douglas wrote book
ex wrote book
.lang zelph
)");
    const Node q42 = graph->get_node("Q42", "wikidata");
    const Node x   = graph->find_iri("http://example.org/x");
    REQUIRE(q42 != 0);
    REQUIRE(x != 0);
    REQUIRE(graph->get_node("Douglas", "en") != q42);
    REQUIRE(graph->get_node("ex", "en") != x);
    const Node wrote = graph->get_node("wrote", "en");
    const Node book  = graph->get_node("book", "en");

    SUBCASE("a node that a row names")
    {
        collector.clear();
        interactive.process(".name <http://www.wikidata.org/entity/Q42> en Douglas");
        CHECK(any_output_contains(collector, "Node 'Q42' ('wikidata') / 'Douglas' ('en') have the requested names, but are different nodes => Merging them."));

        const Node merged = graph->get_node("Douglas", "en");
        CHECK(merged == graph->get_node("Q42", "wikidata"));
        CHECK(merged == graph->find_iri("http://www.wikidata.org/entity/Q42"));
        CHECK(graph->get_fact_objects(merged, wrote).count(book) == 1);
        CHECK(graph->get_fact_objects(merged, graph->get_node("p", "zelph")).count(graph->get_node("q", "zelph")) == 1);
    }

    SUBCASE("a node of the IRI language")
    {
        collector.clear();
        interactive.process(".name <http://example.org/x> en ex");
        CHECK(any_output_contains(collector, "Node 'http://example.org/x' ('<iri>') / 'ex' ('en') have the requested names, but are different nodes => Merging them."));

        const Node merged = graph->get_node("ex", "en");
        CHECK(merged == graph->find_iri("http://example.org/x"));
        CHECK(graph->get_fact_objects(merged, wrote).count(book) == 1);
    }
}

// The IRI language assigns names to named nodes, and `.name` cannot give
// an IRI to a blank node or to a statement. With the name, the IRI became
// the blank node: a statement over the IRI was written upon it, and the
// IRI as a predicate was refused as a blank node. A statement named in
// this way printed as the IRI rather than as its statement. Both keep
// printing as what they are, and the IRI stays the node that a statement
// over it creates.
TEST_CASE("iri commands: .name gives no IRI to a blank node or to a statement")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    auto* const                 graph = interactive.graph();
    process_lines(interactive, ".identity http://example.org/doc\n_:b0 p q\na likes b");

    SUBCASE("a blank node")
    {
        const Node blank = zelph::network::Zelph::blank_id("http://example.org/doc", "b0");
        REQUIRE(graph->exists(blank));
        CHECK_THROWS_WITH(interactive.process(".name _:b0 <iri> http://example.org/b"),
                          doctest::Contains("\"http://example.org/b\" cannot be a name in the language \"<iri>\": an IRI names a named node, and the node that would get this name is a "
                                            "blank node."));
        CHECK(graph->find_iri("http://example.org/b") == 0);

        interactive.process("<http://example.org/b> p r");
        const Node b = graph->find_iri("http://example.org/b");
        CHECK(b != 0);
        CHECK(b != blank);
        CHECK(zelph::network::Zelph::node_kind(b) == zelph::network::Zelph::NodeKind::named);
    }

    SUBCASE("a statement")
    {
        const Node statement = graph->check_fact(graph->get_node("a", "zelph"), graph->get_node("likes", "zelph"), {graph->get_node("b", "zelph")}).relation();
        REQUIRE(statement != 0);
        CHECK_THROWS_WITH(interactive.process(".name " + std::to_string(statement) + " <iri> http://example.org/f"),
                          doctest::Contains("an IRI names a named node, and the node that would get this name is a statement or a set constant."));
        CHECK(graph->find_iri("http://example.org/f") == 0);
        CHECK(echo(collector, interactive, "x says (a likes b)") == "x says (a likes b)");
    }
}

// `.name` creates the node of an IRI wherever it creates the node of a
// name, and its help states this explicitly: a help that referred to an
// IRI without a node as unknown sent the reader away from a line that
// functions correctly.
TEST_CASE("iri commands: the help of .name says that the node of an IRI is created")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    interactive.process(".help .name");
    CHECK(any_output_contains(collector, "it creates the node of an IRI as well"));
    CHECK_FALSE(any_output_contains(collector, "unknown here as well"));
    CHECK(any_output_contains(collector, "a blank node, a value node, a statement, a variable and"));
}

// The help of `.prefix` is where a reader learns what the prefix `zelph:`
// represents: the engine's, with the names that exist under it, and
// refused for any other. It also gives the rule for the text behind a
// prefix in full, specifying the two characters that cannot begin it, and
// states what a token is when its prefix is not in force, rather than
// what it was. It says that the session automatically imports the module
// rdf, ensuring that a reader does not interpret `.import rdf` as a line that
// every script must start with.
TEST_CASE("iri commands: the help of .prefix says whom the prefix zelph: belongs to and what a local name is")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    interactive.process(".help .prefix");
    CHECK(any_output_contains(collector, "The prefix zelph: belongs to the engine."));
    CHECK(any_output_contains(collector, "zelph:gt, zelph:ge, zelph:eq and zelph:ne. Any other one is refused,"));
    CHECK(any_output_contains(collector, "with '-' or '.' and not ending with '.'."));
    CHECK(any_output_contains(collector, "A token whose prefix is not in force is a name"));
    CHECK_FALSE(any_output_contains(collector, "always named"));
    CHECK_FALSE(any_output_contains(collector, "Every other IRI is a node named by the full IRI"));
    CHECK(any_output_contains(collector, "also behind a .new or"));
    CHECK(any_output_contains(collector, "imports rdf by itself before the first IRI of a network, so a script"));
    CHECK(any_output_contains(collector, "another name is refused, and rdf leaves such a row out, with a note."));
    CHECK_FALSE(any_output_contains(collector, "(.import rdf)"));
}

// An IRI is expressed within angle brackets in each session language, and
// the language "<iri>" refers to a node via its full IRI. It cannot be
// the language of a session, since under that language the same IRI would
// name two nodes.
TEST_CASE("iri commands: .lang refuses <iri>")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    interactive.process(".lang en");
    CHECK_THROWS_WITH(interactive.process(".lang <iri>"), doctest::Contains("cannot be the session language"));
    CHECK(interactive.graph()->get_lang() == "en");
}

// --- Janet -----------------------------------------------------------------------

// zelph/iri is what `<...>` is in a statement: the node that the namespace
// table maps the IRI to, instantiated when the graph does not hold it. A
// text that is not an IRI is an error, and no node is made for it.
TEST_CASE("iri interfaces: zelph/iri finds or creates the node of an IRI")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    auto* const                 graph = interactive.graph();
    interactive.process("x p <http://example.org/a>");

    const auto before = graph->count();
    CHECK(janet_value(collector, interactive, "(zelph/iri \"http://example.org/a\")") == "<zelph/node <http://example.org/a>>");
    CHECK(graph->count() == before);

    CHECK(janet_value(collector, interactive, "(zelph/iri \"http://example.org/b\")") == "<zelph/node <http://example.org/b>>");
    CHECK(graph->count() == before + 1);
    CHECK(graph->find_iri("http://example.org/b") != 0);

    SUBCASE("the node is the one a statement writes")
    {
        interactive.process("%(zelph/fact (zelph/iri \"http://example.org/b\") \"p\" \"o\")");
        CHECK(answers(collector, interactive, "<http://example.org/b> p X") == std::vector<std::string>{"<http://example.org/b> p o"});
    }

    SUBCASE("through the table")
    {
        CHECK(janet_value(collector, interactive, "(zelph/iri \"https://zelph.org/ns#lt\")") == "<zelph/node zelph:lt>");
        interactive.process(".import rdf");
        CHECK(janet_value(collector, interactive, "(zelph/iri \"http://www.wikidata.org/entity/Q42\")") == "<zelph/node Q42>");
    }

    SUBCASE("a text that is no IRI is refused")
    {
        const auto count = graph->count();
        CHECK_THROWS_WITH(interactive.process("%(zelph/iri \"foo\")"), doctest::Contains("is not an absolute IRI"));
        CHECK_THROWS_WITH(interactive.process("%(zelph/iri \"http://example.org/a b\")"), doctest::Contains("is not an absolute IRI"));
        CHECK(graph->count() == count);
    }
}

// zelph/iri-of answers the canonical IRI of a node, which zelph/iri maps
// back to it, and nil when the node has no such IRI. The node may be given
// as a node, an id, or a name, as in other contexts.
TEST_CASE("iri interfaces: zelph/iri-of answers the IRI of a node, an id and a name")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    auto* const                 graph = interactive.graph();
    process_lines(interactive, "x p <http://example.org/a>\nx p zelph:lt\nbob knows x");

    CHECK(janet_value(collector, interactive, "(zelph/iri-of (zelph/iri \"http://example.org/a\"))") == "\"http://example.org/a\"");
    CHECK(janet_value(collector, interactive, "(zelph/iri-of " + std::to_string(graph->find_iri("http://example.org/a")) + ")") == "\"http://example.org/a\"");
    CHECK(janet_value(collector, interactive, "(zelph/iri-of \"zelph:lt\")") == "\"https://zelph.org/ns#lt\"");

    CHECK(janet_value(collector, interactive, "(zelph/iri-of \"bob\")") == "nil");
    CHECK(janet_value(collector, interactive, "(zelph/iri-of (zelph/fact \"bob\" \"knows\" \"x\"))") == "nil");
    CHECK(janet_value(collector, interactive, "(zelph/iri-of \"nobody-has-this-name\")") == "nil");
}

// zelph/exists and zelph/iri-of look a node up and never create one, even
// when the node is specified via an IRI. A program hands an IRI over as the
// value of zelph/iri-ref, just as a statement does, and a function that only
// looks up resolves that value without creating the node associated with the
// IRI. When queried about an IRI for which the graph does not hold a node, in
// each position of the statement it examines, they answer false and nil, and
// the graph keeps its count: a question that created the node of the IRI it
// inquired about would leave a node behind and renumber every node created
// afterwards.
TEST_CASE("iri interfaces: zelph/exists and zelph/iri-of look an IRI up without creating its node")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    auto* const                 graph = interactive.graph();
    interactive.process("<http://example.org/a> p y");

    const auto creates_nothing = [&](const std::string& expression, const std::string& answer, const std::string& unknown)
    {
        CAPTURE(expression);
        const auto before = graph->count();
        CHECK(janet_value(collector, interactive, expression) == answer);
        CHECK(graph->count() == before);
        CHECK(graph->find_iri(unknown) == 0);
    };

    creates_nothing(R"((zelph/exists (zelph/iri-ref "http://example.org/unknown-subject") "p" "y"))", "false", "http://example.org/unknown-subject");
    creates_nothing(R"((zelph/exists (zelph/iri-ref "http://example.org/a") (zelph/iri-ref "http://example.org/unknown-predicate") "y"))", "false", "http://example.org/unknown-predicate");
    creates_nothing(R"((zelph/exists (zelph/iri-ref "http://example.org/a") "p" (zelph/iri-ref "http://example.org/unknown-object")))", "false", "http://example.org/unknown-object");
    creates_nothing(R"((zelph/iri-of (zelph/iri-ref "http://example.org/unknown")))", "nil", "http://example.org/unknown");

    // The node of an IRI that the graph holds is found.
    CHECK(janet_value(collector, interactive, R"((zelph/exists (zelph/iri-ref "http://example.org/a") "p" "y"))") == "true");
    CHECK(janet_value(collector, interactive, R"((zelph/iri-of (zelph/iri-ref "http://example.org/a")))") == "\"http://example.org/a\"");
}

// zelph/namespace registers a row within the table, through which IRIs are
// subsequently mapped. A row that cannot be registered is refused with a
// message explaining the reason, and registration does not create a node in
// either way.
TEST_CASE("iri interfaces: zelph/namespace registers a row that maps from then on")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    auto* const                 graph = interactive.graph();

    const auto before = graph->count();
    interactive.process("%(zelph/namespace \"http://example.org/people/\" \"en\" \"person:\" \"[a-z]+\")");
    CHECK(graph->count() == before);
    CHECK(rows_in_force(*graph).count({"http://example.org/people/", "en", "person:"}) == 1);

    interactive.process("x knows <http://example.org/people/alice>");
    CHECK(graph->find_iri("http://example.org/people/alice") == graph->get_node("person:alice", "en"));
    CHECK(graph->get_node("person:alice", "en") != 0);

    SUBCASE("each invalid row is refused with a message")
    {
        const auto rows  = graph->namespace_rows();
        const auto count = graph->count();
        CHECK_THROWS_WITH(interactive.process("%(zelph/namespace \"people/\" \"en\" \"person:\" \"[a-z]+\")"), doctest::Contains("is not a namespace"));
        CHECK_THROWS_WITH(interactive.process("%(zelph/namespace \"http://example.org/other/\" \"\" \"o:\" \"[a-z]+\")"), doctest::Contains("needs the naming language"));
        CHECK_THROWS_WITH(interactive.process("%(zelph/namespace \"http://example.org/other/\" \"<iri>\" \"o:\" \"[a-z]+\")"), doctest::Contains("cannot form its names in \"<iri>\""));
        CHECK_THROWS_WITH(interactive.process("%(zelph/namespace \"http://example.org/other/\" \"e\\0n\" \"o:\" \"[a-z]+\")"), doctest::Contains("language of a row of the namespace table cannot hold a zero byte"));
        CHECK_THROWS_WITH(interactive.process("%(zelph/namespace \"http://example.org/other/\" \"en\" \"o\\0:\" \"[a-z]+\")"), doctest::Contains("name prefix of a row of the namespace table cannot hold a zero byte"));
        CHECK_THROWS_WITH(interactive.process("%(zelph/namespace \"http://example.org/other/\" \"en\" \"o:\" \"[a-\")"), doctest::Contains("is not a pattern for local names"));
        CHECK_THROWS_WITH(interactive.process("%(zelph/namespace \"https://zelph.org/ns#\" \"en\" \"z:\" \"[a-z]+\")"), doctest::Contains("engine's own vocabulary"));
        CHECK(graph->namespace_rows() == rows);
        CHECK(graph->count() == count);
    }
}

// A module registers its rows as a list, just as rdf does, and a loaded
// network may stand against some of them. The list leaves those out and
// returns them, each with its parts, the number of nodes it would have
// renamed and the first of their IRIs, so that the module can name them;
// the single form refuses such a row with its error. A list whose rows are
// not lists of four texts is refused as a whole, before any row enters the
// table.
TEST_CASE("iri interfaces: zelph/namespace takes a list of rows and returns those it leaves out")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    auto* const                 graph = interactive.graph();
    interactive.process("x p <http://example.org/people/alice>");

    interactive.process(R"(%(def left-out (zelph/namespace [["http://example.org/people/" "en" "person:" "[a-z]+"] ["http://example.org/things/" "en" "thing:" "[a-z]+"]])))");
    CHECK(janet_value(collector, interactive, "(length left-out)") == "1");
    CHECK(janet_value(collector, interactive, "(get-in left-out [0 :namespace])") == "\"http://example.org/people/\"");
    CHECK(janet_value(collector, interactive, "(get-in left-out [0 :language])") == "\"en\"");
    CHECK(janet_value(collector, interactive, "(get-in left-out [0 :name-prefix])") == "\"person:\"");
    CHECK(janet_value(collector, interactive, "(get-in left-out [0 :pattern])") == "\"[a-z]+\"");
    CHECK(janet_value(collector, interactive, "(get-in left-out [0 :count])") == "1");
    CHECK(janet_value(collector, interactive, "(get-in left-out [0 :first])") == "\"http://example.org/people/alice\"");
    CHECK(rows_in_force(*graph).count({"http://example.org/things/", "en", "thing:"}) == 1);
    CHECK(rows_in_force(*graph).count({"http://example.org/people/", "en", "person:"}) == 0);

    CHECK_THROWS_WITH(interactive.process(R"(%(zelph/namespace "http://example.org/people/" "en" "person:" "[a-z]+"))"),
                      doctest::Contains("is not registered: this network holds a node whose IRI the row would map onto another name."));
    CHECK_THROWS_WITH(interactive.process(R"(%(zelph/namespace [["http://example.org/other/" "en" "o:" "[a-z]+"] ["http://example.org/more/" "en"]]))"),
                      doctest::Contains("row 1 of the list is not a list of four texts"));
    CHECK_THROWS_WITH(interactive.process(R"(%(zelph/namespace "http://example.org/other/"))"), doctest::Contains("a single argument is a list of rows"));
    CHECK(rows_in_force(*graph).count({"http://example.org/other/", "en", "o:"}) == 0);
}

// A statement hands an IRI to zelph/fact and the other functions of a
// statement as the value of zelph/iri-ref, which they resolve to the node
// corresponding to the IRI where they resolve a name, thereby ensuring that
// a statement creates its nodes in the order in which it creates them for
// names.
TEST_CASE("iri interfaces: zelph/fact, zelph/list and zelph/set resolve an IRI reference to the node of the IRI")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    auto* const                 graph = interactive.graph();

    interactive.process("%(zelph/fact (zelph/iri-ref \"http://example.org/s\") \"p\" (zelph/iri-ref \"http://example.org/o\"))");
    CHECK(answers(collector, interactive, "<http://example.org/s> p X") == std::vector<std::string>{"<http://example.org/s> p <http://example.org/o>"});
    CHECK(graph->find_iri("http://example.org/s") != 0);

    interactive.process("%(zelph/fact \"x\" \"has\" (zelph/list (zelph/iri-ref \"http://example.org/a\") \"b\"))");
    interactive.process("x has < <http://example.org/a> b >");
    CHECK(answers(collector, interactive, "x has X") == std::vector<std::string>{"x has < <http://example.org/a> b >"});

    interactive.process("%(zelph/fact \"x\" \"meets\" (zelph/set (zelph/iri-ref \"http://example.org/a\") \"b\"))");
    interactive.process("x meets {<http://example.org/a> b}");
    CHECK(answers(collector, interactive, "x meets X") == std::vector<std::string>{"x meets {<http://example.org/a> b}"});

    interactive.process(".import rdf");
    interactive.process("%(zelph/fact \"x\" \"is\" (zelph/iri-ref \"http://www.wikidata.org/entity/Q42\"))");
    CHECK(answers(collector, interactive, "x is X") == std::vector<std::string>{"x is Q42"});
}
