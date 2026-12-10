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

#include "test_helpers.hpp"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <sstream>

using namespace zelph::test;

// ---------------------------------------------------------------------------
// .run-export writes what a run DERIVED, in a form that says nothing about
// who is going to read it. The engine used to write MkDocs markdown with
// Wikidata URLs directly, which put a specific consumer -- two, in fact --
// inside an engine whose whole claim is that it knows no application domain.
//
// These tests pin the properties a converter depends on: one JSON object per
// derivation, premises kept apart rather than glued into a printed set,
// identifiers as node references with every name the node has, and zelph's
// own vocabulary marked as such so nobody looks "!" up in Wikidata.
// ---------------------------------------------------------------------------

namespace
{
    std::vector<std::string> lines_of(const std::filesystem::path& p)
    {
        std::vector<std::string> out;
        std::ifstream            in(p);
        std::string              line;
        while (std::getline(in, line))
            if (!line.empty()) out.push_back(line);
        return out;
    }

    bool any_contains(const std::vector<std::string>& lines, const std::string& needle)
    {
        return std::any_of(lines.begin(), lines.end(), [&](const std::string& l)
                           { return l.find(needle) != std::string::npos; });
    }
}

TEST_CASE("run-export: a deduction becomes one record with separated premises")
{
    run_both_modes([](auto& collector, auto& interactive)
                   {
        (void)collector;
        const std::filesystem::path out =
            std::filesystem::temp_directory_path() / "zelph_test_export_deduction.jsonl";
        std::filesystem::remove(out);

        // Auto-run would derive the consequence before .run-export exists.
        interactive.process(".auto-run");
        interactive.process("(*{(A rel B) (B rel C)} ~ conjunction) => (A rel C)");
        interactive.process("a rel b");
        interactive.process("b rel c");
        interactive.process(".run-export " + out.string());

        REQUIRE(std::filesystem::exists(out));
        const auto lines = lines_of(out);
        std::filesystem::remove(out);

        REQUIRE(lines.size() == 1);
        CHECK(lines[0].find("\"kind\":\"deduction\"") != std::string::npos);

        // The printed line shows the condition SET; the export shows its
        // elements, so a reader never has to take braces apart.
        CHECK(lines[0].find("\"premises\":[[") != std::string::npos);
        CHECK(lines[0].find("\"names\":{\"zelph\":\"rel\"}") != std::string::npos);
        CHECK(lines[0].find("\"names\":{\"zelph\":\"a\"}") != std::string::npos);
        CHECK(lines[0].find("\"names\":{\"zelph\":\"c\"}") != std::string::npos); });
}

// A set within a rule's conditions serves as text of the rule and is not a premise.
// It emerged as a single `{...}` premise beside the outer facts, requiring a consumer
// to take the braces apart, which is what the separated premises exist to spare it.
TEST_CASE("run-export: a set among the conditions gives its members as premises")
{
    run_both_modes([](auto& collector, auto& interactive)
                   {
        (void)collector;
        const std::filesystem::path out =
            std::filesystem::temp_directory_path() / "zelph_test_export_nested_set.jsonl";
        std::filesystem::remove(out);

        // Auto-run would derive the consequence before .run-export exists.
        interactive.process(".auto-run");
        interactive.process("(X v A, (X w B, X u C)) => (X h C)");
        interactive.process("a v n1");
        interactive.process("a w n2");
        interactive.process("a u n3");
        interactive.process(".run-export " + out.string());

        REQUIRE(std::filesystem::exists(out));
        const auto lines = lines_of(out);
        std::filesystem::remove(out);

        REQUIRE(lines.size() == 1);
        const std::string premises = lines[0].substr(lines[0].find("\"premises\":"));

        // Three premises, two separators positioned between them, each naming its own
        // predicate.
        std::size_t separators = 0;
        for (auto at = premises.find("],["); at != std::string::npos; at = premises.find("],[", at + 1))
            ++separators;
        CHECK(separators == 2);
        CHECK(premises.find("\"names\":{\"zelph\":\"v\"}") != std::string::npos);
        CHECK(premises.find("\"names\":{\"zelph\":\"w\"}") != std::string::npos);
        CHECK(premises.find("\"names\":{\"zelph\":\"u\"}") != std::string::npos);
        // The premises within the set are the facts that matched, with their objects
        // bound.
        CHECK(premises.find("\"names\":{\"zelph\":\"n1\"}") != std::string::npos);
        CHECK(premises.find("\"names\":{\"zelph\":\"n2\"}") != std::string::npos);
        CHECK(premises.find("\"names\":{\"zelph\":\"n3\"}") != std::string::npos); });
}

TEST_CASE("run-export: two runs of the same input write the same file")
{
    // Across the chain a..g, the fact (a before g) can be derived from (a
    // before c) and (c before g), or from (a before e) and (e before g), and
    // similarly for other intermediate steps, all in one run. Only the first
    // derivation of a given fact is written, and which derivation that is is
    // independent of the run: rules.md promises that two runs of the same
    // input write the same file, which is what this case pins, with .parallel
    // off and with the default configuration. While the scan of a relation
    // handed its matches on in the order in which its threads happened to end,
    // the premises of a record varied across runs under the default setting,
    // and only the set of conclusions remained consistent.
    auto export_chain = [](bool parallel, const std::string& file_name)
    {
        const std::filesystem::path out = std::filesystem::temp_directory_path() / file_name;
        std::filesystem::remove(out);
        {
            // Only one session at a time: launching a second live
            // Interactive within the same process results in it sharing
            // the script engine of the first.
            zelph::io::OutputCollector  collector;
            zelph::console::Interactive interactive(collector.sink());
            if (!parallel) interactive.process(".parallel");
            interactive.process(".semi-naive check");
            interactive.process(".auto-run");
            interactive.process("(X before Y, Y before Z) => (X before Z)");
            process_lines(interactive, R"(
a before b
b before c
c before d
d before e
e before f
f before g
)");
            interactive.process(".run-export " + out.string());
        }
        REQUIRE(std::filesystem::exists(out));
        std::ifstream      in(out, std::ios::binary);
        std::ostringstream content;
        content << in.rdbuf();
        in.close();
        std::filesystem::remove(out);
        return content.str();
    };

    auto sorted_conclusions = [](const std::string& file)
    {
        std::vector<std::string> conclusions;
        std::istringstream       in(file);
        std::string              line;
        while (std::getline(in, line))
        {
            if (line.empty()) continue;
            const auto from = line.find("\"conclusion\":");
            const auto to   = line.find(",\"premises\":");
            REQUIRE(from != std::string::npos);
            REQUIRE(to != std::string::npos);
            conclusions.push_back(line.substr(from, to - from));
        }
        std::sort(conclusions.begin(), conclusions.end());
        return conclusions;
    };

    SUBCASE("the default setting: byte-identical files, the ones .parallel off writes")
    {
        const auto first  = export_chain(true, "zelph_test_export_stable_par1.jsonl");
        const auto second = export_chain(true, "zelph_test_export_stable_par2.jsonl");
        // A chain composed of seven elements contains 21 ordered pairs, six
        // of which are specified.
        CHECK(sorted_conclusions(first).size() == 15);
        CHECK(first == second);
        CHECK(first == export_chain(false, "zelph_test_export_stable_par3.jsonl"));
    }
    SUBCASE(".parallel off: byte-identical files")
    {
        const auto first  = export_chain(false, "zelph_test_export_stable_seq1.jsonl");
        const auto second = export_chain(false, "zelph_test_export_stable_seq2.jsonl");
        CHECK(sorted_conclusions(first).size() == 15);
        CHECK(first == second);
    }
}

TEST_CASE("run-export: an exported deduction is not one that was withheld")
{
    // .run-export runs with printing off, and everything not printed used to
    // be counted as withheld -- so a run that wrote every one of its
    // derivations to the file also reported "(skipped 1 deductions)" once per
    // derivation. Nothing had been skipped: the caller asked for a file, not
    // for lines, and the notice contradicted the file sitting next to it.
    //
    // What the count means is "derived, and you did not get to see it", and a
    // record in the export is seeing it.
    run_both_modes([](auto& collector, auto& interactive)
                   {
        const std::filesystem::path out =
            std::filesystem::temp_directory_path() / "zelph_test_export_not_withheld.jsonl";
        std::filesystem::remove(out);

        interactive.process(".auto-run");
        interactive.process("(*{(A rel B) (B rel C)} ~ conjunction) => (A rel C)");
        interactive.process("a rel b");
        interactive.process("b rel c");
        collector.clear();
        interactive.process(".run-export " + out.string());

        REQUIRE(std::filesystem::exists(out));
        const auto lines = lines_of(out);
        std::filesystem::remove(out);

        REQUIRE(lines.size() == 1);
        CHECK_FALSE(any_event_contains(collector, "not shown"));
        CHECK_FALSE(any_event_contains(collector, "skipped")); });
}

TEST_CASE("run-export: a contradiction names zelph's own vocabulary as core")
{
    run_both_modes([](auto& collector, auto& interactive)
                   {
        (void)collector;
        const std::filesystem::path out =
            std::filesystem::temp_directory_path() / "zelph_test_export_contradiction.jsonl";
        std::filesystem::remove(out);

        interactive.process(".auto-run");
        interactive.process("(X opp Y, A ~ X, A ~ Y, X != Y) => !");
        interactive.process("bright opp dark");
        interactive.process("yellow ~ bright");
        interactive.process("yellow ~ dark");
        interactive.process(".run-export " + out.string());

        REQUIRE(std::filesystem::exists(out));
        const auto lines = lines_of(out);
        std::filesystem::remove(out);

        REQUIRE_FALSE(lines.empty());
        CHECK(any_contains(lines, "\"kind\":\"contradiction\""));
        // "!" is a node of the engine, not an entity of the data. A
        // converter that mistook it for one would link it somewhere.
        CHECK(any_contains(lines, "\"conclusion\":[{\"core\":\"!\"}]"));
        CHECK(any_contains(lines, "\"names\":{\"zelph\":\"yellow\"}")); });
}

TEST_CASE("run-export: a node reports every name it has")
{
    // What a report should DISPLAY and what it should LINK to are decisions
    // about a target format. The export therefore hands over all the names
    // and takes none of those decisions -- which is the whole reason the
    // Wikidata/MkDocs knowledge could leave the engine.
    run_both_modes([](auto& collector, auto& interactive)
                   {
        (void)collector;
        const std::filesystem::path out =
            std::filesystem::temp_directory_path() / "zelph_test_export_names.jsonl";
        std::filesystem::remove(out);

        interactive.process(".lang wikidata");
        interactive.process(".auto-run");
        interactive.process("Q1 P279 Q2");
        interactive.process("Q2 P279 Q3");
        interactive.process(".lang en");
        interactive.process(".name Q1 wikidata Q1");
        interactive.process(".name Q1 en universe");
        interactive.process(".lang wikidata");
        interactive.process("(*{(A P279 B) (B P279 C)} ~ conjunction) => (A P279 C)");
        interactive.process(".run-export " + out.string());

        REQUIRE(std::filesystem::exists(out));
        const auto lines = lines_of(out);
        std::filesystem::remove(out);

        REQUIRE_FALSE(lines.empty());
        CHECK(any_contains(lines, "\"wikidata\":\"Q1\""));
        CHECK(any_contains(lines, "\"en\":\"universe\"")); });
}

TEST_CASE("run-export: a name that would break the format is escaped, not lost")
{
    // The identifiers reach the file as JSON strings, so a name carrying
    // quotes, backslashes or the guillemets the renderer marks names with
    // cannot corrupt the record -- which an in-band text format could not
    // promise. French and German Wikidata labels really do contain « ».
    run_both_modes([](auto& collector, auto& interactive)
                   {
        (void)collector;
        const std::filesystem::path out =
            std::filesystem::temp_directory_path() / "zelph_test_export_escaping.jsonl";
        std::filesystem::remove(out);

        interactive.process(".auto-run");
        interactive.process("(X rel Y) => (X rel2 Y)");
        interactive.process("src rel dst");
        interactive.process(".name dst \"«Le Monde»\"");
        interactive.process(".run-export " + out.string());

        REQUIRE(std::filesystem::exists(out));
        const auto lines = lines_of(out);
        std::filesystem::remove(out);

        REQUIRE_FALSE(lines.empty());
        CHECK(any_contains(lines, "«Le Monde»")); });
}

TEST_CASE("run-export: the predicate of a self-fact stays a node reference")
{
    // A self-fact renders as ":pred subject". The colon is sugar, the
    // predicate is a NAME, and the export needs the second as a node the
    // converter can look up. The renderer used to mark the two as one leaf,
    // which this file then had to take apart again by hand -- a heuristic
    // that could not tell that pair from a node genuinely named ":pred".
    // The renderer now emits the colon beside the marked name. This case
    // passed under the heuristic too -- it guards the property now that the
    // heuristic is gone, rather than proving the change.
    run_both_modes([](auto& collector, auto& interactive)
                   {
        (void)collector;
        const std::filesystem::path out =
            std::filesystem::temp_directory_path() / "zelph_test_export_selffact.jsonl";
        std::filesystem::remove(out);

        interactive.process(".auto-run");
        interactive.process("(A parent_of B) => (B child_of A)");
        interactive.process("narc parent_of narc");
        interactive.process(".run-export " + out.string());

        REQUIRE(std::filesystem::exists(out));
        const auto lines = lines_of(out);
        std::filesystem::remove(out);

        REQUIRE_FALSE(lines.empty());
        CHECK(any_contains(lines, "\"names\":{\"zelph\":\"child_of\"}"));
        CHECK(any_contains(lines, "\"names\":{\"zelph\":\"parent_of\"}"));
        // Not glued into the literal text around it.
        CHECK_FALSE(any_contains(lines, "\":child_of\"")); });
}

TEST_CASE("run-export: a bracket-shaped name stays a node reference")
{
    // The export splits the rendering at the markers the renderer puts
    // around leaf names; whatever is not marked can only become literal
    // text. A name that merely LOOKS structural -- ">" as a predicate, or a
    // label ending in ")" -- used to go unmarked and reached the file as
    // text, so a converter could neither link it nor show a different
    // language for it. Which name to show is the converter's decision, and
    // it needs the node to make it.
    run_both_modes([](auto& collector, auto& interactive)
                   {
        (void)collector;
        const std::filesystem::path out =
            std::filesystem::temp_directory_path() / "zelph_test_export_bracket_name.jsonl";
        std::filesystem::remove(out);

        interactive.process(".auto-run");
        interactive.process("(R is transitive, A R B, B R C) => (A R C)");
        interactive.process("> is transitive");
        interactive.process("6 > 5");
        interactive.process("5 > 4");
        interactive.process(".name 4 \"Mercury (planet)\"");
        interactive.process(".run-export " + out.string());

        REQUIRE(std::filesystem::exists(out));
        const auto lines = lines_of(out);
        std::filesystem::remove(out);

        REQUIRE_FALSE(lines.empty());
        CHECK(any_contains(lines, "\"names\":{\"zelph\":\">\"}"));
        CHECK(any_contains(lines, "\"names\":{\"zelph\":\"Mercury (planet)\"}"));
        // The forms the bug produced: the name glued into the surrounding
        // literal text instead of standing on its own.
        CHECK_FALSE(any_contains(lines, "\"(> "));
        CHECK_FALSE(any_contains(lines, " > ")); });
}

TEST_CASE("run-export: a refused deduction is marked as refused, a real contradiction is not")
{
    // deduce turns every refusal from fact() into a contradiction_error, so a
    // shape the engine cannot represent stops a rule exactly as a
    // contradiction in the data does -- and the console says which of the two
    // it was since the reason rides along. The export did not: a consumer
    // counting contradictions OF THE DATA, which is what the training-data
    // pipeline does, could not tell them apart.
    //
    // The field is optional, so a reader that does not know it is unaffected;
    // that is why the record keeps its kind.
    run_both_modes([](auto& collector, auto& interactive)
                   {
        (void)collector;
        const std::filesystem::path refused_out =
            std::filesystem::temp_directory_path() / "zelph_test_export_refused.jsonl";
        std::filesystem::remove(refused_out);

        interactive.process(".auto-run");
        interactive.process("z rel {a b}");
        interactive.process("q p r");
        interactive.process("(X p Y) => (X in {a b})");
        interactive.process(".run-export " + refused_out.string());

        REQUIRE(std::filesystem::exists(refused_out));
        const auto refused_lines = lines_of(refused_out);
        std::filesystem::remove(refused_out);

        REQUIRE_FALSE(refused_lines.empty());
        CHECK(any_contains(refused_lines, "\"kind\":\"contradiction\""));
        CHECK(any_contains(refused_lines, "\"refused\":\"a set constant cannot be extended"));
        CHECK(any_contains(refused_lines, "@{...}")); });

    run_both_modes([](auto& collector, auto& interactive)
                   {
        (void)collector;
        const std::filesystem::path genuine_out =
            std::filesystem::temp_directory_path() / "zelph_test_export_genuine.jsonl";
        std::filesystem::remove(genuine_out);

        interactive.process(".auto-run");
        interactive.process("(X opp Y, A ~ X, A ~ Y, X != Y) => !");
        interactive.process("bright opp dark");
        interactive.process("yellow ~ bright");
        interactive.process("yellow ~ dark");
        interactive.process(".run-export " + genuine_out.string());

        REQUIRE(std::filesystem::exists(genuine_out));
        const auto genuine_lines = lines_of(genuine_out);
        std::filesystem::remove(genuine_out);

        // A contradiction of the DATA carries no reason at all.
        CHECK(any_contains(genuine_lines, "\"kind\":\"contradiction\""));
        CHECK_FALSE(any_contains(genuine_lines, "\"refused\"")); });
}

// A consequence that a firing leaves unwritten because a blank node would
// function as its predicate is neither of the two: no derivation took place,
// and no contradiction exists. Reported as a refusal, it was a "contradiction"
// record in the file, among those a consumer must set apart via their "refused"
// field.
TEST_CASE("run-export: a consequence left unwritten for its blank predicate writes no record")
{
    run_both_modes([](auto& collector, auto& interactive)
                   {
        (void)collector;
        const std::filesystem::path out =
            std::filesystem::temp_directory_path() / "zelph_test_export_unwritten.jsonl";
        std::filesystem::remove(out);

        interactive.process(".auto-run");
        interactive.process(".identity http://example.org/doc");
        interactive.process("(X p Y) => (a Y b) (X seen Y)");
        interactive.process("x p _:b0");
        interactive.process(".run-export " + out.string());

        REQUIRE(std::filesystem::exists(out));
        const auto lines = lines_of(out);
        std::filesystem::remove(out);

        // The sole record is the one belonging to the consequence that was
        // written.
        REQUIRE(lines.size() == 1);
        CHECK(lines[0].find("\"kind\":\"deduction\"") != std::string::npos);
        CHECK(lines[0].find("\"names\":{\"zelph\":\"seen\"}") != std::string::npos);
        CHECK_FALSE(any_contains(lines, "\"kind\":\"contradiction\""));
        CHECK_FALSE(any_contains(lines, "\"refused\"")); });
}

// A blank node appears as "_:@" followed by the digits of its id. That is
// not a name and carries no marks, so the export treated it as part of the
// rendering text and merged it with the brackets and blanks around it: "
// _:@068f...)" became a single string, in which a converter could not see
// that a node is present.
TEST_CASE("run-export: a blank node is an object of its own")
{
    run_both_modes([](auto& collector, auto& interactive)
                   {
        (void)collector;
        const std::filesystem::path out =
            std::filesystem::temp_directory_path() / "zelph_test_export_blank.jsonl";
        std::filesystem::remove(out);

        interactive.process(".auto-run");
        interactive.process(".identity http://example.org/doc");
        interactive.process("(X knows Y) => (Y knownby X)");
        interactive.process("_:b0 knows bob");

        // A name does not change how the node is written: it is printed
        // by its id regardless of what it carries.
        interactive.process(".name _:b0 Ada");
        interactive.process(".run-export " + out.string());

        REQUIRE(std::filesystem::exists(out));
        const auto lines = lines_of(out);
        std::filesystem::remove(out);

        REQUIRE(lines.size() == 1);
        CHECK(lines[0].find("\"conclusion\":[\"(\",{\"names\":{\"zelph\":\"bob\"}},\" \",{\"names\":{\"zelph\":\"knownby\"}},\" \",{\"blank\":\"068feb5243a0018d\"},\")\"]") != std::string::npos);
        CHECK(lines[0].find("\"premises\":[[\"(\",{\"blank\":\"068feb5243a0018d\"},\" \",{\"names\":{\"zelph\":\"knows\"}}") != std::string::npos);
        CHECK(lines[0].find("_:@") == std::string::npos);
        CHECK(lines[0].find("Ada") == std::string::npos); });
}

// A value node prints as its literal, enclosed in quotes and free of marks.
// Read as the quoted name that a rendering holds in the same place, it was
// sought as a name, found none, and turned into text with its escapes, cut
// at the first quote inside it. It is a node and is written as an
// independent object, using the lexical form as the store holds it rather
// than as it is printed.
TEST_CASE("run-export: a value node is an object of its own")
{
    run_both_modes([](auto& collector, auto& interactive)
                   {
        (void)collector;
        const std::filesystem::path out =
            std::filesystem::temp_directory_path() / "zelph_test_export_literal.jsonl";
        std::filesystem::remove(out);

        interactive.process(".auto-run");
        interactive.process("(X said Y) => (Y said-by X)");
        interactive.process(R"js(%(def quote (zelph/literal "say \"hi\"\n\0" "http://www.w3.org/2001/XMLSchema#string")))js");
        interactive.process(R"js(%(def motto (zelph/literal "Tor zur Welt" "http://www.w3.org/1999/02/22-rdf-syntax-ns#langString" "DE")))js");
        interactive.process(R"js(%(def point (zelph/literal "Point(9.99 53.55)" "http://www.opengis.net/ont/geosparql#wktLiteral")))js");
        interactive.process("bob said ,quote");
        interactive.process("bob said ,motto");
        interactive.process("bob said ,point");
        interactive.process(".run-export " + out.string());

        REQUIRE(std::filesystem::exists(out));
        const auto lines = lines_of(out);
        std::filesystem::remove(out);

        REQUIRE(lines.size() == 3);

        // The lexical form using JSON's escape sequences for the quote,
        // the line feed, and the zero byte, the full IRI of the
        // datatype, and null for the tag of a literal that has none.
        const std::string quote = "{\"literal\":{\"lexical\":\"say \\\"hi\\\"\\n\\u0000\",\"datatype\":\"http://www.w3.org/2001/XMLSchema#string\",\"lang\":null}}";
        const std::string motto = R"json({"literal":{"lexical":"Tor zur Welt","datatype":"http://www.w3.org/1999/02/22-rdf-syntax-ns#langString","lang":"de"}})json";
        const std::string point = R"json({"literal":{"lexical":"Point(9.99 53.55)","datatype":"http://www.opengis.net/ont/geosparql#wktLiteral","lang":null}})json";

        const auto line_with = [&](const std::string& literal)
        {
            const auto it = std::find_if(lines.begin(), lines.end(), [&](const std::string& line)
                                         { return line.find(literal) != std::string::npos; });
            REQUIRE(it != lines.end());
            return *it;
        };

        for (const std::string& literal : {quote, motto, point})
        {
            const std::string line = line_with(literal);
            CHECK(line.find("\"conclusion\":[\"(\"," + literal + ",\" \",{\"names\":{\"zelph\":\"said-by\"}},\" \",{\"names\":{\"zelph\":\"bob\"}},\")\"]") != std::string::npos);
            CHECK(line.find("\"premises\":[[\"(\",{\"names\":{\"zelph\":\"bob\"}},\" \",{\"names\":{\"zelph\":\"said\"}},\" \"," + literal + ",\")\"]]") != std::string::npos);
            // Nothing of the printed form is left as text.
            CHECK(line.find("^^") == std::string::npos);
            CHECK(line.find("xsd:") == std::string::npos);
            CHECK(line.find("\"@") == std::string::npos);
        } });
}

// A list and a set print their members between their brackets, and a value
// node among them reaches the export as it prints, without marks: it has to
// become its object there just as it does elsewhere on the line. Its
// datatype is the IRI itself, even in cases where the printed form holds an
// escape for a guillemet, which is the method by which an IRI within angle
// brackets writes that character.
TEST_CASE("run-export: a value node inside a list or a set is an object, and its datatype is the IRI itself")
{
    run_both_modes([](auto& collector, auto& interactive)
                   {
        (void)collector;
        const std::filesystem::path out =
            std::filesystem::temp_directory_path() / "zelph_test_export_literal_nested.jsonl";
        std::filesystem::remove(out);

        const std::string marked_iri = std::string("http://example.org/a\xC2\xAB") + "b\xC2\xBB";

        interactive.process(".auto-run");
        interactive.process("(X lists Y) => (Y listed-by X)");
        interactive.process(R"js(%(def motto (zelph/literal "Tor zur Welt" "http://www.w3.org/1999/02/22-rdf-syntax-ns#langString" "de")))js");
        interactive.process("%(def odd (zelph/literal \"g\" \"" + marked_iri + "\"))");
        interactive.process("bob lists < ,motto x >");
        interactive.process("bob lists { ,motto }");
        interactive.process("bob lists ,odd");
        interactive.process(".run-export " + out.string());

        REQUIRE(std::filesystem::exists(out));
        const auto lines = lines_of(out);
        std::filesystem::remove(out);

        CHECK(lines.size() == 3);

        const std::string motto     = R"json({"literal":{"lexical":"Tor zur Welt","datatype":"http://www.w3.org/1999/02/22-rdf-syntax-ns#langString","lang":"de"}})json";
        const std::string odd       = "{\"literal\":{\"lexical\":\"g\",\"datatype\":\"" + marked_iri + "\",\"lang\":null}}";
        const std::string listed_by = R"json(,{"names":{"zelph":"listed-by"}}," ",{"names":{"zelph":"bob"}},")"])json";

        const auto holds = [&](const std::string& piece)
        {
            return std::any_of(lines.begin(), lines.end(), [&](const std::string& line)
                               { return line.find(piece) != std::string::npos; });
        };

        // The brackets of the list and of the set are text, and the value
        // node located between them is the object.
        CHECK(holds("\"conclusion\":[\"(<\"," + motto + ",\" \",{\"names\":{\"zelph\":\"x\"}},\"> \"" + listed_by));
        CHECK(holds("\"conclusion\":[\"({\"," + motto + ",\"} \"" + listed_by));
        CHECK(holds("\"conclusion\":[\"(\"," + odd + ",\" \"" + listed_by));
        for (const std::string& line : lines)
        {
            CHECK(line.find("^^") == std::string::npos);
            CHECK(line.find("\\u00AB") == std::string::npos);
        } });
}

// A node printed as an IRI stays in the text of a line, in the form the
// line prints it. The export splits a rendering at the guillemets that mark
// a name, so an IRI that holds a guillemet keeps the escape its angle
// brackets write for that character, and the line does not split at that
// point. The datatype of a value node differs: it has a field of its own,
// which holds the IRI itself.
TEST_CASE("run-export: an IRI node that holds a guillemet stays whole in the text, with its escape")
{
    run_both_modes([](auto& collector, auto& interactive)
                   {
        (void)collector;
        const std::filesystem::path out =
            std::filesystem::temp_directory_path() / "zelph_test_export_iri_guillemet.jsonl";
        std::filesystem::remove(out);

        interactive.process(".auto-run");
        interactive.process("(X lists Y) => (Y listed-by X)");
        interactive.process("<http://example.org/c«d»> lists y");
        interactive.process(".run-export " + out.string());

        REQUIRE(std::filesystem::exists(out));
        const auto lines = lines_of(out);
        std::filesystem::remove(out);

        CHECK(lines.size() == 1);
        CHECK(any_contains(lines, R"json(,{"names":{"zelph":"listed-by"}}," <http://example.org/c\\u00ABd\\u00BB>)"])json"));
        CHECK(any_contains(lines, R"json("premises":[["(<http://example.org/c\\u00ABd\\u00BB> ",{"names":{"zelph":"lists"}})json"));
        CHECK_FALSE(any_contains(lines, "«"));
        CHECK_FALSE(any_contains(lines, "»")); });
}

// Reversed: a node whose NAME is spelled like the printed form of a value
// node is a named node, printed in quotes with its own quotes escaped, and
// stays the reference to a named node. So does a name that holds a guillemet
// and a quote, which is written in quotes at once and was cut at that quote.
TEST_CASE("run-export: a name spelled like a value node stays a named node")
{
    run_both_modes([](auto& collector, auto& interactive)
                   {
        (void)collector;
        const std::filesystem::path out =
            std::filesystem::temp_directory_path() / "zelph_test_export_literal_name.jsonl";
        std::filesystem::remove(out);

        interactive.process(".auto-run");
        interactive.process("(X said Y) => (Y said-by X)");
        interactive.process(R"(bob said "\"v\"^^xsd:string")");
        interactive.process("ann said \"\xC2\xAB" "a\\\"b\xC2\xBB\"");
        interactive.process(".run-export " + out.string());

        REQUIRE(std::filesystem::exists(out));
        const auto lines = lines_of(out);
        std::filesystem::remove(out);

        REQUIRE(lines.size() == 2);
        CHECK(any_contains(lines, R"({"names":{"zelph":"\"v\"^^xsd:string"}})"));
        CHECK(any_contains(lines, "{\"names\":{\"zelph\":\"\xC2\xAB" "a\\\"b\xC2\xBB\"}}"));
        CHECK_FALSE(any_contains(lines, "\"literal\"")); });
}

// Reversed: a node whose NAME is spelled like the printed form of a blank
// node is a named node, printed in quotes, and stays the reference to a
// named node.
TEST_CASE("run-export: a name spelled like a blank node stays a named node")
{
    run_both_modes([](auto& collector, auto& interactive)
                   {
        (void)collector;
        const std::filesystem::path out =
            std::filesystem::temp_directory_path() / "zelph_test_export_blank_name.jsonl";
        std::filesystem::remove(out);

        interactive.process(".auto-run");
        interactive.process("(X knows Y) => (Y knownby X)");
        interactive.process("\"_:@068feb5243a0018d\" knows bob");
        interactive.process(".run-export " + out.string());

        REQUIRE(std::filesystem::exists(out));
        const auto lines = lines_of(out);
        std::filesystem::remove(out);

        REQUIRE(lines.size() == 1);
        CHECK(lines[0].find("{\"names\":{\"zelph\":\"_:@068feb5243a0018d\"}}") != std::string::npos);
        CHECK(lines[0].find("\"blank\"") == std::string::npos); });
}
