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
#include "test_helpers.hpp"

#include "network/reasoning.hpp"
#include "network/value_store.hpp"

#include <filesystem>
#include <string>

using namespace zelph::test;

// ---------------------------------------------------------------------------
// Predicate slices (.save-predicates) and the class tools built on them.
//
// A slice is what makes a graph that needs hundreds of gigabytes answerable
// on an ordinary machine: it keeps the facts of a few predicates and drops
// everything else. The tests below pin the three properties that decide
// whether the result is usable rather than merely small:
//
//   1. it contains the named facts and NOT the others, including facts of
//      another predicate between two retained nodes;
//   2. it still answers queries -- which depends on the relation-type
//      declaration travelling with it, an invisible prerequisite whose
//      absence turns every query over the slice into "no results";
//   3. the closure engine agrees with the source network, since transitive
//      questions over the class hierarchy are the reason slices exist.
// ---------------------------------------------------------------------------

namespace
{
    namespace fs = std::filesystem;

    fs::path slice_path(const std::string& name)
    {
        return fs::temp_directory_path() / ("zelph_slice_test_" + name + ".bin");
    }

    // Q10 -> Q20 -> Q30 is the class chain; Q40 hangs off Q20 and Q50.
    // P31 and P106 facts share their nodes with the P279 facts, so a slice
    // that leaked them would be visible immediately.
    void build_source(const zelph::console::Interactive& interactive)
    {
        process_lines(interactive, R"(
.lang wikidata
Q10 P279 Q20
Q20 P279 Q30
Q40 P279 Q20
Q40 P279 Q50
Q10 P279 Q50
Q10 P31 Q20
Q11 P106 Q10
)");
        interactive.process(".name Q10 en \"little thing\"");
    }
}

TEST_CASE("slice: keeps the named predicate and drops the rest")
{
    const auto file = slice_path("basic");

    {
        zelph::io::OutputCollector  collector;
        zelph::console::Interactive interactive(collector.sink());
        build_source(interactive);
        interactive.process(".save-predicates \"" + file.string() + "\" P279");
        CHECK(any_event_contains(collector, "Saved 5 fact(s)"));
    }

    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    interactive.process(".load \"" + file.string() + "\"");
    interactive.process(".lang wikidata");

    // Q10 Q20 Q30 Q40 Q50 P279 -- Q11 and P106 were only mentioned by facts
    // of another predicate and are gone with them. Asked BEFORE the queries
    // below: entering a pattern names its variables, which would count.
    collector.clear();
    interactive.process(".stat");
    CHECK(any_output_contains(collector, "wikidata: 6"));

    collector.clear();
    interactive.process("A P279 Q20");
    CHECK(answers_contain(collector, "Q10 P279 Q20"));
    CHECK(answers_contain(collector, "Q40 P279 Q20"));

    // The P31 fact connects two nodes that both survived, and must still be
    // gone -- the slice is defined by its predicates, not by its nodes.
    collector.clear();
    interactive.process("A P31 B");
    CHECK(collect_answers(collector).empty());

    fs::remove(file);
}

// A fact in which the subject equals its predicate, `p p q`, qualifies as
// a fact of p just like any other. The slice told a fact of p from a fact
// about p, such as the declaration `p ~ ->`, through a subject that differs
// from p, thereby omitting `p p q`: alongside `m p n`, it retained a
// single fact, and following the load `S p O`, only `m p n` was returned.
// A statement that holds the fact changed nothing. The structure
// corresponds to the one that self-predicate tests address in queries and
// rules.
TEST_CASE("slice: a fact whose subject is its predicate travels with the predicate")
{
    const auto file  = slice_path("self_predicate");
    const auto slice = [&](const std::string& lines, const std::vector<std::string>& expected = {"m p n", "p p q"})
    {
        {
            zelph::io::OutputCollector  collector;
            zelph::console::Interactive interactive(collector.sink());
            process_lines(interactive, lines);
            interactive.process(".save-predicates \"" + file.string() + "\" p");
            CHECK(any_event_contains(collector, "Saved 2 fact(s)"));
        }

        zelph::io::OutputCollector  collector;
        zelph::console::Interactive interactive(collector.sink());
        interactive.process(".load \"" + file.string() + "\"");
        collector.clear();
        interactive.process("S p O");
        std::vector<std::string> found = collect_answers(collector);
        std::sort(found.begin(), found.end());
        CHECK(found == expected);
        fs::remove(file);
    };

    SUBCASE("on its own") { slice("p p q\nm p n\n"); }
    SUBCASE("held by a statement") { slice("p p q\nm p n\nx says (p p q)\n"); }
    // The identifier corresponds to one hash over all objects, thus the
    // precise test retrieves the complete set of objects via the edges;
    // `S p O` yields a response for each individual object.
    SUBCASE("with two objects") { slice("p p q r\nm p n\n", {"m p n", "p p q", "p p r"}); }
}

TEST_CASE("slice: names of retained nodes survive in every language")
{
    const auto file = slice_path("names");

    {
        zelph::io::OutputCollector  collector;
        zelph::console::Interactive interactive(collector.sink());
        build_source(interactive);
        interactive.process(".save-predicates \"" + file.string() + "\" P279");
    }

    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    interactive.process(".load \"" + file.string() + "\"");

    collector.clear();
    interactive.process(".lang en");
    interactive.process(".node \"little thing\"");
    CHECK(any_event_contains(collector, "Q10"));

    // Q11 took part in no P279 fact, so it and its name went with it.
    collector.clear();
    interactive.process(".lang wikidata");
    CHECK_THROWS(interactive.process(".node Q11"));

    fs::remove(file);
}

TEST_CASE("slice: a slice keeps only the annotations of the nodes it keeps")
{
    // The annotations attached to a node travel with it, and a slice drops
    // nodes: a file that kept the annotation of a node it no longer
    // contains would hand it to whatever a subsequent session generates
    // using that identifier. The nodes a slice preserves maintain their
    // annotations, under the ids they originally held.
    const auto file = slice_path("annotations");

    zelph::network::Node kept_node    = 0;
    zelph::network::Node dropped_node = 0;
    zelph::network::Node kept_fact    = 0;
    zelph::network::Node dropped_fact = 0;
    {
        zelph::io::OutputCollector  collector;
        zelph::console::Interactive interactive(collector.sink());
        build_source(interactive);
        auto* const graph = interactive.graph();
        kept_node         = graph->get_node("Q10", "wikidata");
        dropped_node      = graph->get_node("Q11", "wikidata");
        kept_fact         = graph->fact(kept_node, graph->get_node("P279", "wikidata"), {graph->get_node("Q20", "wikidata")});
        dropped_fact      = graph->fact(kept_node, graph->get_node("P31", "wikidata"), {graph->get_node("Q20", "wikidata")});
        REQUIRE(graph->annotate(kept_node, "source", "a kept node"));
        REQUIRE(graph->annotate(dropped_node, "source", "a dropped node"));
        REQUIRE(graph->annotate(kept_fact, "source", "a kept fact"));
        REQUIRE(graph->annotate(dropped_fact, "source", "a dropped fact"));
        interactive.process(".save-predicates \"" + file.string() + "\" P279");
    }

    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    interactive.process(".load \"" + file.string() + "\"");
    auto* const graph = interactive.graph();

    using annotations = zelph::network::Zelph::node_annotations;
    CHECK(graph->annotations(kept_node) == annotations{{"source", {"a kept node"}}});
    CHECK(graph->annotations(kept_fact) == annotations{{"source", {"a kept fact"}}});
    CHECK(graph->annotations(dropped_node).empty());
    CHECK(graph->annotations(dropped_fact).empty());

    fs::remove(file);
}

// A value node, the node of a literal, travels with a slice exactly when a
// statement that the slice keeps holds it, as its object or as its subject,
// and it travels with its text: the value section of the slice holds the
// values of those nodes and of no other. The ids stay, since the statements
// name the nodes by them, and so does the literal counter of the source: the
// weights travel whole, each under a key made of the ids of its two nodes,
// so a literal that the loaded slice created under the number of a value
// node that stayed behind would take the weight of that node. The last value
// node of the source stays behind here, so that the counter of the source
// and the highest number in the slice are two numbers.
//
// A kept value node keeps the edges to the statements that are kept and
// loses those to the statements that stay behind, as every kept node does:
// an edge to a node that the file does not hold would name nothing after
// the load.
TEST_CASE("slice: a slice keeps the value nodes that its statements hold, with their texts")
{
    const auto        file        = slice_path("values");
    const std::string xsd_string  = "http://www.w3.org/2001/XMLSchema#string";
    const std::string xsd_integer = "http://www.w3.org/2001/XMLSchema#integer";
    const std::string lang_string = "http://www.w3.org/1999/02/22-rdf-syntax-ns#langString";

    zelph::network::Node object = 0, subject = 0, other = 0, unheld = 0, in_rule = 0, last = 0, dropped = 0;
    {
        zelph::io::OutputCollector  collector;
        zelph::console::Interactive interactive(collector.sink());
        auto* const                 graph = interactive.graph();
        object                            = graph->literal("kept", xsd_string);
        subject                           = graph->literal("7", xsd_integer);
        other                             = graph->literal("other", xsd_string);
        unheld                            = graph->literal("unheld", lang_string, "de");
        graph->fact(graph->node("a"), graph->node("p"), {object});
        graph->fact(subject, graph->node("p"), {graph->node("b")});
        graph->fact(graph->node("a"), graph->node("q"), {other});
        // A statement that stays behind holds a value node that is kept.
        dropped = graph->fact(graph->node("c"), graph->node("q"), {object});
        // Every rule travels with a slice, and with it a value node that a
        // statement of its text holds.
        interactive.process("%(def rule-value (zelph/literal \"in a rule\" \"" + xsd_string + "\"))");
        interactive.process("(X r ,rule-value) => (X seen X)");
        in_rule = graph->find_literal("in a rule", xsd_string);
        REQUIRE(in_rule != 0);
        // The value node with the highest number, which stays behind.
        last = graph->literal("8", xsd_integer);
        graph->fact(graph->node("b"), graph->node("q"), {last});
        interactive.process(".save-predicates \"" + file.string() + "\" p");
        CHECK(any_event_contains(collector, "Saved 2 fact(s)"));
    }

    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    auto* const                 graph = interactive.graph();
    interactive.process(".load \"" + file.string() + "\"");

    CHECK(graph->literal_count() == 3);
    REQUIRE(graph->literal_parts(in_rule).has_value());
    CHECK(graph->literal_parts(in_rule)->lexical == "in a rule");
    // Each of them is a node of the slice, with its own adjacency, and not
    // only a text and an id that a statement names.
    for (const zelph::network::Node kept : {object, subject, in_rule})
    {
        CAPTURE(kept);
        CHECK(graph->exists(kept));
    }
    REQUIRE(graph->literal_parts(object).has_value());
    CHECK(graph->literal_parts(object)->lexical == "kept");
    CHECK(graph->literal_parts(object)->datatype == xsd_string);
    REQUIRE(graph->literal_parts(subject).has_value());
    CHECK(graph->literal_parts(subject)->lexical == "7");
    CHECK(graph->literal_parts(subject)->datatype == xsd_integer);

    // The value node of a statement that stayed behind stayed with it, and
    // so did the one that no statement held: neither the node nor its text
    // is in the slice.
    for (const zelph::network::Node left_behind : {other, unheld, last})
    {
        CAPTURE(left_behind);
        CHECK_FALSE(graph->exists(left_behind));
        CHECK_FALSE(graph->literal_parts(left_behind).has_value());
    }
    // Nor is the statement that stayed behind among the edges of the value
    // node it held.
    CHECK_FALSE(graph->exists(dropped));
    CHECK(graph->get_left(object).count(dropped) == 0);
    CHECK(graph->get_right(object).count(dropped) == 0);
    CHECK(graph->find_literal("other", xsd_string) == 0);
    CHECK(graph->find_literal("unheld", lang_string, "de") == 0);

    collector.clear();
    interactive.process("a p X");
    CHECK(answers_contain(collector, "a p \"kept\"^^xsd:string"));
    collector.clear();
    interactive.process("X p b");
    CHECK(answers_contain(collector, "\"7\"^^xsd:integer p b"));
    collector.clear();
    interactive.process("a q X");
    CHECK(collect_answers(collector).empty());

    // A chunk for each datatype that the slice holds a value of, and none
    // for the language-tagged strings.
    collector.clear();
    interactive.process(".stat-file \"" + file.string() + "\"");
    CHECK(any_output_contains(collector, "Value Chunks: 2"));

    // The source gave out six sequence numbers, and the slice numbers on
    // from there. The value node with the highest number in the slice is
    // the one of the rule, with the number 4: a counter read from the
    // values of the file would give the number 5 out again, which the value
    // node that stayed behind has.
    CHECK(graph->literal("other", xsd_string) == (zelph::network::ValueStore::id_class | 6));

    fs::remove(file);
}

// A slice carries the record of the predicates that could hold a fact with
// several objects among the predicates it preserves, and only among those:
// the mark of P279, whose fact with two objects proceeds alongside the
// slice, goes along, and the mark of P106, whose facts stay behind, does
// not. If it had remained behind, the mark of P279 would have lost the
// answers that the fact with two objects gives to a statement within a
// condition; a mark that goes along without its associated facts reads the
// conditions over its predicate through their atoms for no purpose.
TEST_CASE("slice: a slice keeps the record of facts with several objects for the predicates it keeps")
{
    const auto file = slice_path("wider_record");
    {
        zelph::io::OutputCollector  collector;
        zelph::console::Interactive interactive(collector.sink());
        build_source(interactive);
        process_lines(interactive, "Q60 P279 Q20 Q30\nQ11 P106 Q10 Q20");
        REQUIRE(interactive.graph()->wider_statements().predicates == 2);
        interactive.process(".save-predicates \"" + file.string() + "\" P279");
    }

    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    interactive.process(".load \"" + file.string() + "\"");
    auto* const graph = interactive.graph();
    CHECK_FALSE(graph->wider_statements().unknown);
    CHECK(graph->wider_statements().predicates == 1);
    CHECK(graph->may_hold_wider_statements(graph->get_node("P279", "wikidata")));
    collector.clear();
    interactive.process(".stat");
    CHECK(any_output_contains(collector, "Facts with multiple objects: may exist for 1 predicate"));

    fs::remove(file);
}

TEST_CASE("slice: the closure over the slice equals the closure over the source")
{
    const auto file = slice_path("closure");

    std::string from_source;
    {
        zelph::io::OutputCollector  collector;
        zelph::console::Interactive interactive(collector.sink());
        build_source(interactive);
        interactive.process(".import wikidata-classes");
        collector.clear();
        interactive.process("%(class-report \"Q10\")");
        from_source = normalize(last_out_text(collector));
        interactive.process(".save-predicates \"" + file.string() + "\" P279");
    }

    REQUIRE(from_source.find("Subclasses") != std::string::npos);

    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    interactive.process(".load \"" + file.string() + "\"");
    interactive.process(".import wikidata-classes");
    collector.clear();
    interactive.process("%(class-report \"Q10\")");

    CHECK(normalize(last_out_text(collector)) == from_source);

    fs::remove(file);
}

TEST_CASE("slice: a rule that travels with the slice still fires and still explains")
{
    const auto file = slice_path("rule");

    {
        zelph::io::OutputCollector  collector;
        zelph::console::Interactive interactive(collector.sink());
        process_lines(interactive, R"(
.lang wikidata
(R P31 P1, A R B, B R C) => (A R C)
P279 P31 P1
Q10 P279 Q20
Q20 P279 Q30
)");
        // The rule fires on the source: that is the baseline the slice has
        // to reproduce.
        collector.clear();
        interactive.process("Q10 P279 X");
        REQUIRE(answers_contain(collector, "Q10 P279 Q30"));

        interactive.process(".save-predicates \"" + file.string() + "\" P279 P31");
    }

    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    interactive.process(".load \"" + file.string() + "\"");
    interactive.process(".auto-run");
    interactive.process(".lang wikidata"); // .load leaves the language at zelph

    // A rule's condition set is a fresh node, not a content-addressed one, so
    // the structural closure did not expand it and "<set> ~ conjunction" was
    // left behind. The slice then reported the rule, printed it in full and
    // counted it -- and read the whole condition set as ONE condition, so
    // nothing ever matched. Adding a fact that the rule must extend is the
    // only way to tell the two apart from outside.
    collector.clear();
    interactive.process("Q30 P279 Q40");
    interactive.process("Q10 P279 X");
    CHECK(answers_contain(collector, "Q10 P279 Q40"));

    // ...and the derivation is reconstructible, rather than the fact being
    // called an axiom because no rule consequence could unify with it.
    collector.clear();
    interactive.process(".explain (Q10 P279 Q40)");
    CHECK_FALSE(any_output_contains(collector, "[axiom]"));
    CHECK(any_output_contains(collector, "Q20 P279 Q40"));

    fs::remove(file);
}

// A slice is meant to be a function of the network, not of the session that
// wrote it. It was not: asking a question builds a pattern, and a pattern of a
// sliced predicate could be written into the file as though someone had
// asserted it -- so two people slicing the same network got files of different
// size depending on what they had typed first.
TEST_CASE("slice: a question asked before the save does not travel with it")
{
    const auto before_file = slice_path("nopattern_before");
    const auto after_file  = slice_path("nopattern_after");

    // The source session is scoped out before the slice is loaded, and it has to
    // be: the script engine keeps a process-wide instance pointer (`s_instance`
    // in script_engine.cpp), which a second live Interactive re-points, and this
    // test aborted on a corrupted heap until the two stopped overlapping. Every
    // other test in this file scopes the same way.
    std::string report;
    {
        zelph::io::OutputCollector  collector;
        zelph::console::Interactive interactive(collector.sink());
        build_source(interactive);

        interactive.process(".save-predicates \"" + before_file.string() + "\" P279");

        // An ordinary query pattern was already excluded, by the is_var test on
        // the subject. The path condition's inner pattern was not: its `closure`
        // tag fact stands on both sides of it exactly as a subject does, so it
        // passed for the non-variable subject a pattern does not have.
        collector.clear();
        interactive.process("S P279 Q30");
        interactive.process("T P279⁺ Q30");
        CHECK(any_output_contains(collector, "T P279⁺ Q30"));

        collector.clear();
        interactive.process(".save-predicates \"" + after_file.string() + "\" P279");

        for (const auto& event : collector.events())
            if (event.text.find("Saved ") != std::string::npos) report = event.text;
    }

    // Same count as before the questions -- and the same one the source reports
    // for itself, which is the check that says the two readers agree.
    CHECK(report.find("5 fact(s)") != std::string::npos);

    // And nothing of the path condition reached the file: no pattern under
    // P279, and no `closure` predicate that the source does not have either.
    zelph::io::OutputCollector  reloaded;
    zelph::console::Interactive slice(reloaded.sink());
    slice.process(".load \"" + after_file.string() + "\"");
    reloaded.clear();
    slice.process(".list-predicate-usage");
    CHECK(any_output_contains(reloaded, "P279\t5"));
    CHECK_FALSE(any_output_contains(reloaded, "closure"));

    fs::remove(before_file);
    fs::remove(after_file);
}

// Rule patterns accompany the rule, and the slice's header carries the part
// of the template-variable store that describes the nodes it keeps. A load
// enters it, causing readers that enumerate the store to treat the patterns
// as no facts: `.list-predicate-usage` over the loaded slice listed the
// patterns of both rules among the facts, `=> 2`, `zp 2`, `zq 2`, `zr 2`,
// where the source lists `=> 0`, `zp 1`, `zq 1` and the slice holds no `zr`
// fact at all. The second rule's conditions hold its variables while its
// consequence holds none, which the store records independently of the
// variable sets.
TEST_CASE("slice: the patterns of the rules a slice carries are no facts after its load")
{
    const auto file = slice_path("record");
    {
        zelph::io::OutputCollector  collector;
        zelph::console::Interactive interactive(collector.sink());
        process_lines(interactive, "(X zp Y) => (X zq Y)\n(X zr Y, Y zr Z) => (c zs d)\na zp b\ne zr f\nf zr g");
        interactive.process(".save-predicates \"" + file.string() + "\" zp zq");
    }

    zelph::io::OutputCollector  collector;
    zelph::console::Interactive slice(collector.sink());
    slice.process(".load \"" + file.string() + "\"");
    fs::remove(file);
    collector.clear();
    slice.process(".list-predicate-usage");
    CHECK(any_output_contains(collector, "=>\t0"));
    CHECK(any_output_contains(collector, "zp\t1"));
    CHECK(any_output_contains(collector, "zq\t1"));
    CHECK(any_output_contains(collector, "zr\t0"));
}

// Whether a file holds a variable is determined by the nodes the save writes,
// not by the session: a slice that keeps none gets the empty record, leaving
// the store complete at its load (Impl::saveToFile). The session below has
// removed its rules, turning off the stores and leaving the rules' variables
// behind as nodes, so a save of the whole network writes no record, while the
// slice of a predicate of data holds none of them.
TEST_CASE("slice: a slice without a variable carries the empty record of the variable store, whatever else the session holds")
{
    const auto file  = slice_path("datarecord");
    const auto whole = slice_path("datarecord_whole");
    {
        zelph::io::OutputCollector  collector;
        zelph::console::Interactive interactive(collector.sink());
        process_lines(interactive, "(X zp Y) => (X zq Y)\na zp b\nc zt d");
        interactive.process(".remove-rules");
        REQUIRE_FALSE(interactive.graph()->fact_stores_enabled());
        interactive.process(".save-predicates \"" + file.string() + "\" zt");
        interactive.process(".save \"" + whole.string() + "\"");
    }
    CHECK(variable_record_entries(file) == 0);
    CHECK(variable_record_entries(whole) == -1);
    fs::remove(file);
    fs::remove(whole);
}

TEST_CASE("slice: every rule travels, including the ones that report contradictions")
{
    const auto file = slice_path("rulecount");

    std::string report;
    {
        zelph::io::OutputCollector  collector;
        zelph::console::Interactive interactive(collector.sink());
        process_lines(interactive, R"(
.lang wikidata
(A P279 X, A P279 Y, X != Y) => (A P9 yes)
(A P279 Q10, A P279 Q20) => !
Q30 P279 Q10
)");
        collector.clear();
        interactive.process(".save-predicates \"" + file.string() + "\" P279 P9");
        // The summary goes to the Diagnostic channel, like every other
        // progress line of a save.
        for (const auto& event : collector.events())
        {
            if (event.text.find("Saved ") != std::string::npos) report = event.text;
        }
    }

    CHECK(report.find("2 rule(s)") != std::string::npos);

    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    interactive.process(".load \"" + file.string() + "\"");
    interactive.process(".auto-run");
    interactive.process(".lang wikidata");

    collector.clear();
    interactive.process(".stat");
    CHECK(any_output_contains(collector, "Rules: 2"));

    // The contradiction rule is the one that used to stay behind: its
    // consequence is the core "!" node, a fact of no predicate, so nothing
    // the closure retained ever reached it. A slice then stopped reporting a
    // contradiction its source reports -- silently, which is the part that
    // made it worth changing.
    collector.clear();
    interactive.process("Q30 P279 Q20");
    CHECK(has_contradiction(collector));

    fs::remove(file);
}

TEST_CASE("slice: a rule naming a predicate outside the slice stays readable")
{
    // Every rule travels (see the case above), and its patterns bring their
    // nodes along -- but the relation-type DECLARATION of a predicate that is
    // not one of the sliced ones stayed behind, and a fact structure is only
    // reconstructed for a declared predicate. So the rule arrived
    // structurally complete and unreadable:
    //
    //     .list-rules  ->  (a p b) => ??
    //
    // Typing "q ~ ->" into the loaded slice brought the line back in full,
    // which is what identified the missing fact. The promise attached to
    // carrying every rule -- "complete and simply never matches" -- needs it.
    const auto file = slice_path("foreign_predicate");

    {
        zelph::io::OutputCollector  collector;
        zelph::console::Interactive interactive(collector.sink());
        process_lines(interactive, R"(
(a p b) => (c q d)
z p w
)");
        interactive.process(".save-predicates \"" + file.string() + "\" p");
    }

    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    interactive.process(".load \"" + file.string() + "\"");

    collector.clear();
    interactive.process(".list-rules");
    CHECK(any_output_contains(collector, "(a p b) => (c q d)"));
    CHECK_FALSE(any_output_contains(collector, "??"));

    // The consequence is still a rule PATTERN in the slice, not data: the
    // marking travels too, and the index is rebuilt on load.
    collector.clear();
    interactive.process("S q O");
    CHECK(collect_answers(collector).empty());

    // And the rule is not merely printable -- it fires.
    interactive.process(".auto-run");
    interactive.process("a p b");
    collector.clear();
    interactive.process("S q O");
    CHECK(answers_contain(collector, "c q d"));

    fs::remove(file);
}

// A collection of a rule's own text -- the `@{c d}` a consequence names, the
// `@{bug1 bug2}` one writes into -- is neither a fact nor a condition set, so
// the structural closure did not expand it, and its memberships stayed behind.
// Slicing `in` did not bring them either: a membership of a rule's text is a
// rule pattern, which a slice of `in` does not count among its facts. The
// rules came in as `(X p Y) => (X likes ??)` and
// `(X reported Y) => (Y in @{Y})`, a firing wrote the emptied collection
// itself into the data (`e likes ??`), the data term lost the literal's
// members (`bug4 in @{bug4}`), and each rule, after being typed again, turned
// into a second rule beside the one that had lost its text.
TEST_CASE("slice: a rule's own collections travel with the rule")
{
    const auto rules_listed = [](zelph::io::OutputCollector& collector, const zelph::console::Interactive& interactive)
    {
        collector.clear();
        interactive.process(".list-rules");
        std::vector<std::string> rules;
        for (const auto& event : collector.events())
            if (event.text.find("=>") != std::string::npos) rules.push_back(normalize(event.text));
        std::ranges::sort(rules);
        return rules;
    };

    // `term` is how the data term of `@{bug1 bug2}` prints after bug4 has
    // been reported: the literal's members, the portion of the source's
    // data preserved by the slice, and bug4.
    const auto check_slice = [&rules_listed](const std::string& predicates, const std::string& term)
    {
        const auto file = slice_path("own_collections");

        std::vector<std::string> source_rules;
        {
            zelph::io::OutputCollector  collector;
            zelph::console::Interactive interactive(collector.sink());
            process_lines(interactive, R"(
(X p Y) => (X likes @{c d})
(X reported Y) => (Y in @{bug1 bug2})
alice reported bug3
a p b
)");
            source_rules = rules_listed(collector, interactive);
            interactive.process(".save-predicates \"" + file.string() + "\" " + predicates);
        }

        // The output the source prints for each of the two rules must be
        // identical to what the slice prints.
        REQUIRE(source_rules == std::vector<std::string>{"(X p Y) => (X likes @{c d})", "(X reported Y) => (Y in @{bug1 bug2 Y})"});

        zelph::io::OutputCollector  collector;
        zelph::console::Interactive interactive(collector.sink());
        interactive.process(".load \"" + file.string() + "\"");
        fs::remove(file);

        CHECK(rules_listed(collector, interactive) == source_rules);

        interactive.process(".auto-run");
        interactive.process("e p f");
        collector.clear();
        interactive.process("e likes O");
        CHECK(collect_answers(collector) == std::vector<std::string>{"e likes @{c d}"});

        // The printed form is unable to distinguish the rule's collection from
        // a term built from it, as both hold c and d: the id can.
        auto* const          z         = interactive.graph();
        zelph::network::Node term_of_e = 0;
        for (const zelph::network::Node f : z->get_right(z->get_node("e")))
        {
            zelph::network::adjacency_set objects;
            if (z->predicate_of(f) == z->get_node("likes") && z->parse_fact(f, objects) == z->get_node("e") && objects.size() == 1)
                term_of_e = *objects.begin();
        }
        REQUIRE(term_of_e != 0);
        CHECK_FALSE(z->is_rule_template(term_of_e));

        // bug1 is a member of the term that the firing writes into, and
        // of the rule's literal. Solely the first constitutes data: the
        // membership in the literal arrives marked as a rule pattern and
        // answers nothing.
        interactive.process("bob reported bug4");
        collector.clear();
        interactive.process("bug4 in O");
        CHECK(collect_answers(collector) == std::vector<std::string>{"bug4 in " + term});
        collector.clear();
        interactive.process("bug1 in O");
        CHECK(collect_answers(collector) == std::vector<std::string>{"bug1 in " + term});

        // The rules that are re-entered are the rules the slice
        // already holds.
        process_lines(interactive, R"(
(X p Y) => (X likes @{c d})
(X reported Y) => (Y in @{bug1 bug2})
)");
        CHECK(rules_listed(collector, interactive) == source_rules);
    };

    // A `likes` slice contains no membership as data, thus the term is
    // constructed post-load; an `in` slice holds the term with alice's
    // report.
    SUBCASE("sliced by likes")
    {
        check_slice("likes", "@{bug1 bug2 bug4}");
    }
    SUBCASE("sliced by in")
    {
        check_slice("in", "@{bug1 bug2 bug3 bug4}");
    }
}

// A predicate is a NODE, and a fact is a node, so a fact can be a predicate.
// `.list-predicate-usage` lists `a p b` among the predicates and `S (a p b) O`
// answers its facts -- so naming one here has to work, or the listing shows a
// slice that cannot be cut. The parenthesised form is what the renderer prints
// and what `.explain` and `.node` already take.
TEST_CASE("slice: a composite predicate can be named the way it is printed")
{
    const auto file = slice_path("composite");

    {
        zelph::io::OutputCollector  collector;
        zelph::console::Interactive interactive(collector.sink());
        process_lines(interactive, R"(
a p b
x (a p b) y
z (a p b) w
m rel n
)");
        collector.clear();
        interactive.process(".save-predicates \"" + file.string() + "\" (a p b)");
        CHECK(any_event_contains(collector, "2 fact(s)"));
    }

    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    interactive.process(".load \"" + file.string() + "\"");

    collector.clear();
    interactive.process("S (a p b) O");
    const std::vector<std::string> answers = collect_answers(collector);
    CHECK(answers.size() == 2);

    // And nothing of the predicate that was not named.
    collector.clear();
    interactive.process("S rel O");
    CHECK(collect_answers(collector).empty());

    fs::remove(file);
}

TEST_CASE("slice: an unbalanced or unknown composite predicate is refused")
{
    const auto file = slice_path("composite_bad");

    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    build_source(interactive);

    CHECK_THROWS(interactive.process(".save-predicates \"" + file.string() + "\" (a p"));
    CHECK_THROWS(interactive.process(".save-predicates \"" + file.string() + "\" (no such fact)"));
    CHECK_FALSE(fs::exists(file));
}

TEST_CASE("slice: rejects a predicate the network does not know")
{
    const auto file = slice_path("unknown");

    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    build_source(interactive);

    CHECK_THROWS(interactive.process(".save-predicates \"" + file.string() + "\" P9999"));
    CHECK_THROWS(interactive.process(".save-predicates \"" + file.string() + "\""));
    CHECK_THROWS(interactive.process(".save-predicates \"" + file.string() + ".txt\" P279"));

    CHECK_FALSE(fs::exists(file));
}

TEST_CASE("wikidata-classes: culprits are ranked by how many they carry")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());

    // Q30 and Q50 are the disjoint pair. Q10 is below both directly; Q60 and
    // Q70 are below Q10 and therefore culprits only through it -- exactly the
    // situation the ranking exists for: one edit at Q10 removes three
    // entries, one edit at Q40 removes one.
    process_lines(interactive, R"(
.lang wikidata
Q10 P279 Q20
Q20 P279 Q30
Q10 P279 Q50
Q60 P279 Q10
Q70 P279 Q60
Q40 P279 Q20
Q40 P279 Q50
)");
    interactive.process(".import wikidata-classes");
    collector.clear();
    interactive.process("%(culprits \"Q30\" \"Q50\")");

    CHECK(any_output_contains(collector, "3 Q10"));
    CHECK(any_output_contains(collector, "1 Q40"));
    CHECK(any_output_contains(collector, "-- 2 topmost culprit(s) of 4 affected class(es)"));

    // Here every affected class is below one of the two, so the report speaks
    // for all of them and says nothing about coverage.
    CHECK_FALSE(any_output_contains(collector, "sit below no topmost culprit"));

    // The ranking must put the consequential edit first.
    const std::string table = last_out_text(collector);
    const size_t      q10   = table.find("Q10");
    const size_t      q40   = table.find("Q40");
    REQUIRE(q10 != std::string::npos);
    REQUIRE(q40 != std::string::npos);
    CHECK(q10 < q40);
}

TEST_CASE("wikidata-classes: the report says how many classes it cannot speak for")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());

    // Q30 and Q50 are the disjoint pair again. Q40 is an ordinary culprit, but
    // Q10, Q11 and Q12 form a P279 cycle below both, so each of the three has
    // an affected direct superclass -- its own predecessor in the cycle -- and
    // none of them qualifies as topmost. Nothing in the ranked list therefore
    // stands for them, however large the limit is made.
    //
    // The concept of "topmost" establishes this as the ONLY method by which an
    // affected class can exit the report: walking upward from a class that is
    // not topmost results in encountering an affected superclass at each step,
    // and within a finite graph, such a walk culminates at a topmost culprit
    // unless it encounters a previously visited class. A cycle among affected
    // classes is not merely theoretical -- on the pinned 2026-03-09 dump it
    // hides 27 297 of the 467 701 classes affected by the (Q4406616,
    // Q7048977) violation, and a report that fails to mention this appears as
    // though its 1 147 rows covered all of them.
    process_lines(interactive, R"(
.lang wikidata
Q11 P279 Q10
Q12 P279 Q11
Q10 P279 Q12
Q10 P279 Q30
Q10 P279 Q50
Q40 P279 Q30
Q40 P279 Q50
)");
    interactive.process(".import wikidata-classes");
    collector.clear();
    interactive.process("%(culprits \"Q30\" \"Q50\")");

    CHECK(any_output_contains(collector, "-- 1 topmost culprit(s) of 4 affected class(es)"));
    CHECK(any_output_contains(collector, "3 of the 4 affected class(es) (75.0%) sit below no topmost culprit"));
    CHECK(any_output_contains(collector, "P279 cycle"));

    // The count is about coverage, not about the display limit: showing fewer
    // rows does not make more classes unreachable.
    collector.clear();
    interactive.process("%(culprits \"Q30\" \"Q50\" 0)");
    CHECK(any_output_contains(collector, "3 of the 4 affected class(es)"));
}

TEST_CASE("wikidata-classes: a pair that is not a disjoint pair is refused or flagged")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());

    // Q30 and Q80 are unrelated to each other and Q10 sits below both, so
    // (Q30, Q80) is a real disjoint pair; Q30 and Q20 are nested.
    process_lines(interactive, R"(
.lang wikidata
Q10 P279 Q20
Q20 P279 Q30
Q10 P279 Q80
Q60 P279 Q10
)");
    interactive.process(".import wikidata-classes");

    // A class is not disjoint from itself, and the answer for (A, A) is not a
    // culprit report at all: every subclass of A is trivially below both. On
    // real data a mistyped second ID produced a plausible-looking work list of
    // tens of thousands of classes.
    CHECK_THROWS(interactive.process("%(culprits \"Q30\" \"Q30\")"));

    // Same shape, legal input: one class below the other. The numbers are
    // then a subclass count wearing the words of a culprit report, so the
    // report says so -- in either argument order.
    collector.clear();
    interactive.process("%(culprits \"Q30\" \"Q20\")");
    CHECK(any_output_contains(collector, "nested rather than disjoint"));

    collector.clear();
    interactive.process("%(culprits \"Q20\" \"Q30\")");
    CHECK(any_output_contains(collector, "nested rather than disjoint"));

    // A genuinely disjoint pair carries no such note.
    collector.clear();
    interactive.process("%(culprits \"Q30\" \"Q80\")");
    CHECK(any_output_contains(collector, "topmost culprit(s)"));
    CHECK_FALSE(any_output_contains(collector, "nested rather than disjoint"));

    CHECK_THROWS(interactive.process("%(culprits \"Q30\" \"Q80\" -1)"));
}

TEST_CASE("wikidata-classes: the path names the statements to look at")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());

    process_lines(interactive, R"(
.lang wikidata
Q10 P279 Q20
Q20 P279 Q30
Q10 P279 Q99
Q99 P279 Q98
Q98 P279 Q30
)");
    interactive.process(".import wikidata-classes");
    collector.clear();

    // Two chains lead from Q10 to Q30; the shorter one is reported, because
    // a two-step chain is what an editor can check by hand.
    interactive.process("%(culprit-path \"Q10\" \"Q30\")");
    CHECK(any_output_contains(collector, "P279 chain, 3 class(es)"));
    CHECK(any_output_contains(collector, "Q20"));
    CHECK_FALSE(any_output_contains(collector, "Q98"));

    collector.clear();
    interactive.process("%(culprit-path \"Q30\" \"Q10\")");
    CHECK(any_output_contains(collector, "No P279 chain"));
}

TEST_CASE("wikidata-classes: an ID that is in no P279 fact is reported as such")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());

    process_lines(interactive, R"(
.lang wikidata
Q10 P279 Q20
)");
    interactive.process(".import wikidata-classes");
    collector.clear();

    // A mistyped ID would otherwise resolve to a fresh node and answer
    // "no culprits", which reads like a clean result.
    CHECK_THROWS(interactive.process("%(culprits \"Q10\" \"Q4711\")"));
}
