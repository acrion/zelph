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
#include "network/reasoning.hpp"
#include "network/value_store.hpp"
#include "string/iri.hpp"
#include "string/node_to_string.hpp"
#include "test_helpers.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

using namespace zelph::test;
using zelph::network::Node;
using zelph::network::ValueStore;
using zelph::network::Zelph;

// ---------------------------------------------------------------------------
// Value nodes: an RDF literal is a node of an id class of its own. It carries
// no name and is located through its content, the lexical form, the datatype,
// and the tag, which a store beside the graph holds. Its id consists of the
// class and a sequence number, ensuring that no two literals ever occupy the
// same node. mkdocs/docs/rdf-spec/literals.md specifies all of this.
// ---------------------------------------------------------------------------

namespace
{
    namespace fs = std::filesystem;

    const std::string xsd         = "http://www.w3.org/2001/XMLSchema#";
    const std::string xsd_string  = xsd + "string";
    const std::string xsd_integer = xsd + "integer";
    const std::string lang_string = "http://www.w3.org/1999/02/22-rdf-syntax-ns#langString";

    // The id class of value nodes: bit 59 alone, and the sequence number
    // located in the 59 bits beneath it.
    constexpr Node value_class = 0x0800000000000000ull;

    // A Janet line that binds `name` to the value node of a literal.
    std::string def_literal(const std::string& name, const std::string& lexical, const std::string& datatype, const std::string& lang = "")
    {
        return "%(def " + name + " (zelph/literal \"" + lexical + "\" \"" + datatype + "\"" + (lang.empty() ? "" : " \"" + lang + "\"") + "))";
    }

    // The only reply to a query, excluding the "Answer: " prefix.
    std::string answer_of(zelph::io::OutputCollector& collector, const zelph::console::Interactive& interactive, const std::string& query)
    {
        collector.clear();
        interactive.process(query);
        const std::vector<std::string> answers = collect_answers(collector);
        REQUIRE(answers.size() == 1);
        return answers.front();
    }

    // What a line echoes: the most recent line written to the
    // output.
    std::string echo_of(zelph::io::OutputCollector& collector, const zelph::console::Interactive& interactive, const std::string& line)
    {
        collector.clear();
        interactive.process(line);
        return last_out_text(collector);
    }

    std::string read_file(const fs::path& path)
    {
        std::ifstream in(path, std::ios::binary);
        return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
    }

    // The literal represented by a value node. For a node lacking one, it
    // fails a check and answers an empty literal, ensuring that a
    // regression in a removal or in a load fails the comparison it
    // participates in and does not end the test program at a read through
    // an empty optional.
    Zelph::LiteralParts parts_of(const Zelph* const graph, const Node node)
    {
        const auto parts = graph->literal_parts(node);
        CHECK_MESSAGE(parts.has_value(), "the graph holds no literal for the node");
        return parts.value_or(Zelph::LiteralParts{});
    }

    // Threads that await a common start, and an owner that starts and
    // joins them on every exit path from its scope. A thread that
    // remains joinable at the moment of destruction terminates the
    // program, which is precisely what a failure occurring between the
    // start of the first thread and the join of the last one would
    // otherwise cause, a thread that cannot be started among them.
    struct StartedThreads
    {
        std::atomic<bool>        go{false};
        std::vector<std::thread> threads;

        void run()
        {
            go.store(true, std::memory_order_release);
            for (std::thread& thread : threads)
                if (thread.joinable()) thread.join();
        }

        ~StartedThreads() { run(); }
    };

    // The way the line starts in which a run says what it left unwritten
    // because a value node would have been a predicate.
    const std::string value_note_start = "Note: statements whose predicate would be a value node were not written, for ";

    // The lines of that kind among what was written, in the order in
    // which they were written.
    std::vector<std::string> value_notes(const zelph::io::OutputCollector& collector)
    {
        std::vector<std::string> notes;
        for (const auto& event : collector.events())
            if (event.text.rfind(value_note_start, 0) == 0) notes.push_back(event.text);
        return notes;
    }
}

// --- the id class --------------------------------------------------------------

// The class takes the identifiers located between blank nodes and set
// patterns. Each test of a different class must interpret such an id as the
// plain atom it is, for the purpose of matching: one that treats it as a
// hash, a variable, or rule text would send a statement over a literal down
// an incorrect path.
TEST_CASE("value nodes: the class is the range from 2^59 to below 2^60")
{
    CHECK(Zelph::is_literal(value_class));
    CHECK(Zelph::is_literal(value_class | 1));
    CHECK(Zelph::is_literal(0x0FFFFFFFFFFFFFFFull));

    CHECK_FALSE(Zelph::is_literal(0));
    CHECK_FALSE(Zelph::is_literal(42));
    CHECK_FALSE(Zelph::is_literal(value_class - 1));
    CHECK_FALSE(Zelph::is_literal(0x1000000000000000ull));
    CHECK_FALSE(Zelph::is_literal(Zelph::blank_id("http://example.org/doc", "b0")));

    SUBCASE("to the tests of the other classes a value node is an atom")
    {
        for (const Node id : {value_class, value_class | 12345, Node{0x0FFFFFFFFFFFFFFFull}})
        {
            CHECK_FALSE(Zelph::is_blank(id));
            CHECK_FALSE(Zelph::is_hash(id));
            CHECK_FALSE(Zelph::is_var(id));
            CHECK_FALSE(Zelph::is_recipe(id));
            CHECK_FALSE(Zelph::is_value_recipe(id));
            CHECK_FALSE(Zelph::is_template_id(id));
        }
    }

    SUBCASE("node_kind answers the class of an id, whether or not the node exists")
    {
        CHECK(Zelph::node_kind(value_class) == Zelph::NodeKind::literal);
        CHECK(Zelph::node_kind(0x0FFFFFFFFFFFFFFFull) == Zelph::NodeKind::literal);
        CHECK(Zelph::node_kind(value_class - 1) == Zelph::NodeKind::blank);
        CHECK(Zelph::node_kind(0x1000000000000000ull) == Zelph::NodeKind::set_pattern);
        CHECK(Zelph::node_kind(42) == Zelph::NodeKind::named);
    }

    SUBCASE("one test tells a blank node or a value node from every other id")
    {
        // The refusal of both as a predicate and the display of both
        // rest on this single test.
        CHECK(Zelph::is_blank_or_literal(0x0400000000000000ull));
        CHECK(Zelph::is_blank_or_literal(value_class - 1));
        CHECK(Zelph::is_blank_or_literal(value_class));
        CHECK(Zelph::is_blank_or_literal(0x0FFFFFFFFFFFFFFFull));
        CHECK_FALSE(Zelph::is_blank_or_literal(0));
        CHECK_FALSE(Zelph::is_blank_or_literal(0x03FFFFFFFFFFFFFFull));
        CHECK_FALSE(Zelph::is_blank_or_literal(0x1000000000000000ull));
        CHECK_FALSE(Zelph::is_blank_or_literal(0x4000000000000001ull));
        CHECK_FALSE(Zelph::is_blank_or_literal(0xFFFFFFFFFFFFFFFFull));
    }
}

// --- identity ------------------------------------------------------------------

// The same content refers to the same node, regardless of who requests it
// or how frequently: a reader encountering a value a million times must
// access a single node, and a program seeking a literal must find the node
// that the graph holds.
TEST_CASE("value nodes: literal() creates the node once and finds it by its content")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    auto* const                 graph = interactive.graph();

    CHECK(graph->literal_count() == 0);
    CHECK(graph->find_literal("1952-03-11", xsd + "date") == 0);

    const Node date = graph->literal("1952-03-11", xsd + "date");
    CHECK(Zelph::is_literal(date));
    CHECK(graph->exists(date));
    CHECK(graph->literal_count() == 1);

    const auto before = graph->count();
    CHECK(graph->literal("1952-03-11", xsd + "date") == date);
    CHECK(graph->find_literal("1952-03-11", xsd + "date") == date);
    CHECK(graph->count() == before);
    CHECK(graph->literal_count() == 1);

    SUBCASE("the ids are the class and the sequence numbers in the order of creation")
    {
        // The id does not hold a hash: hashing the content could
        // give two literals the same node, and it would become fixed
        // across every file.
        CHECK(date == value_class);
        CHECK(graph->literal("1952-03-12", xsd + "date") == (value_class | 1));
        CHECK(graph->literal("x", xsd_string) == (value_class | 2));
        CHECK(graph->literal("1952-03-11", xsd + "date") == value_class);
    }

    SUBCASE("the parts read back as they were given")
    {
        const auto parts = graph->literal_parts(date);
        REQUIRE(parts.has_value());
        CHECK(parts->lexical == "1952-03-11");
        CHECK(parts->datatype == xsd + "date");
        CHECK(parts->lang.empty());
    }

    SUBCASE("the lexical form is compared byte for byte and never brought into a canonical form")
    {
        // Whether "01" and "1" constitute one value depends on the
        // datatype's definition, which a session might or might not
        // have registered; in RDF they are distinct terms.
        const Node one        = graph->literal("1", xsd_integer);
        const Node zero_one   = graph->literal("01", xsd_integer);
        const Node plus_one   = graph->literal("+1", xsd_integer);
        const Node one_space  = graph->literal("1 ", xsd_integer);
        const Node upper      = graph->literal("ABC", xsd_string);
        const Node lower      = graph->literal("abc", xsd_string);
        const Node composed   = graph->literal("\xC3\xA9", xsd_string);  // é as a single character
        const Node decomposed = graph->literal("e\xCC\x81", xsd_string); // e and a combining accent
        CHECK(std::set<Node>{one, zero_one, plus_one, one_space, upper, lower, composed, decomposed}.size() == 8);
        CHECK(parts_of(graph, zero_one).lexical == "01");
        CHECK(parts_of(graph, one_space).lexical == "1 ");
    }

    SUBCASE("the datatype is part of the content, character for character")
    {
        const Node as_integer = graph->literal("1", xsd_integer);
        const Node as_string  = graph->literal("1", xsd_string);
        const Node as_other   = graph->literal("1", "http://www.w3.org/2001/XMLSchema#Integer");
        CHECK(std::set<Node>{as_integer, as_string, as_other}.size() == 3);
        CHECK(parts_of(graph, as_other).datatype == "http://www.w3.org/2001/XMLSchema#Integer");
    }

    SUBCASE("a tag is kept in lowercase, the one normalization there is")
    {
        const Node berlin = graph->literal("Berlin", lang_string, "DE");
        CHECK(graph->literal("Berlin", lang_string, "de") == berlin);
        CHECK(graph->literal("Berlin", lang_string, "De") == berlin);
        CHECK(graph->find_literal("Berlin", lang_string, "dE") == berlin);
        CHECK(parts_of(graph, berlin).lang == "de");
        CHECK(parts_of(graph, berlin).datatype == lang_string);

        const Node swiss = graph->literal("Berlin", lang_string, "de-CH");
        CHECK(swiss != berlin);
        CHECK(parts_of(graph, swiss).lang == "de-ch");

        // The lexical form keeps its case.
        CHECK(graph->literal("berlin", lang_string, "de") != berlin);
        // A plain string of the same text is another term.
        CHECK(graph->literal("Berlin", xsd_string) != berlin);

        // A tag as Turtle writes one: digits stand behind the first hyphen,
        // and several groups follow one another.
        CHECK(parts_of(graph, graph->literal("v", lang_string, "de-1996")).lang == "de-1996");
        CHECK(parts_of(graph, graph->literal("v", lang_string, "zh-Hant-TW")).lang == "zh-hant-tw");
    }

    SUBCASE("each of two literals with one text is found again as itself")
    {
        // One text under two tags and under two datatypes: the index
        // then holds entries with identical lexical forms, and a lookup
        // must distinguish between them using the datatype and the tag
        // once both are present, not merely during the creation of the
        // second one.
        const Node german  = graph->literal("Berlin", lang_string, "de");
        const Node english = graph->literal("Berlin", lang_string, "en");
        const Node integer = graph->literal("1", xsd_integer);
        const Node string  = graph->literal("1", xsd_string);
        CHECK(std::set<Node>{german, english, integer, string}.size() == 4);

        CHECK(graph->find_literal("Berlin", lang_string, "de") == german);
        CHECK(graph->find_literal("Berlin", lang_string, "en") == english);
        CHECK(graph->find_literal("1", xsd_integer) == integer);
        CHECK(graph->find_literal("1", xsd_string) == string);
        CHECK(graph->literal("Berlin", lang_string, "DE") == german);
        CHECK(graph->literal("Berlin", lang_string, "en") == english);
        CHECK(graph->literal("1", xsd_integer) == integer);
        CHECK(graph->literal("1", xsd_string) == string);
        CHECK(graph->literal_count() == 5);
    }

    SUBCASE("the empty lexical form is a literal like any other")
    {
        const Node empty = graph->literal("", xsd_string);
        CHECK(Zelph::is_literal(empty));
        CHECK(graph->literal("", xsd_string) == empty);
        CHECK(graph->literal("", xsd_integer) != empty);
        const auto parts = graph->literal_parts(empty);
        REQUIRE(parts.has_value());
        CHECK(parts->lexical.empty());
        CHECK(parts->datatype == xsd_string);
    }

    SUBCASE("finding the node again leaves the statements it stands in")
    {
        const Node born  = graph->node("born");
        const Node adams = graph->node("adams");
        graph->fact(adams, born, {date});

        CHECK(graph->literal("1952-03-11", xsd + "date") == date);
        CHECK(graph->check_fact(adams, born, {date}).is_correct());
        CHECK(graph->get_fact_objects(adams, born).count(date) == 1);
    }

    SUBCASE("a node that is no value node has no parts")
    {
        CHECK_FALSE(graph->literal_parts(graph->node("adams")).has_value());
        CHECK_FALSE(graph->literal_parts(graph->blank("http://example.org/doc", "b0")).has_value());
        CHECK_FALSE(graph->literal_parts(0).has_value());
        // An id of the class that the graph holds no value for.
        CHECK_FALSE(graph->literal_parts(value_class | 999).has_value());
        CHECK_FALSE(graph->literal_parts(0x0FFFFFFFFFFFFFFFull).has_value());
    }
}

// A lexical form may hold any character, including U+0000, and is handed
// along with its length: if terminated prematurely by a zero byte at any
// point during transit, two different literals would merge into a single
// node, and the resulting text would be cut.
TEST_CASE("value nodes: a lexical form keeps every byte, a zero byte included")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    auto* const                 graph = interactive.graph();

    const std::string with_zero("a\0b", 3);
    const Node        node = graph->literal(with_zero, xsd_string);
    CHECK(parts_of(graph, node).lexical == with_zero);
    CHECK(parts_of(graph, node).lexical.size() == 3);

    // The forms it would be interpreted as when cut at the zero byte, or
    // when the zero byte was dropped.
    CHECK(graph->literal("a", xsd_string) != node);
    CHECK(graph->literal("ab", xsd_string) != node);
    CHECK(graph->literal(std::string("a\0c", 3), xsd_string) != node);
    CHECK(graph->find_literal(with_zero, xsd_string) == node);

    // The last code point there is, and a character consisting of
    // four bytes.
    CHECK(parts_of(graph, graph->literal("\xF4\x8F\xBF\xBF", xsd_string)).lexical == "\xF4\x8F\xBF\xBF");
    CHECK(parts_of(graph, graph->literal("\xF0\x9F\x99\x82", xsd_string)).lexical == "\xF0\x9F\x99\x82");

    SUBCASE("through Janet")
    {
        // A Janet string carries its length, and the functions take the
        // lexical form with it in both directions.
        interactive.process(R"js(%(def z (zelph/literal "a\0b" "http://www.w3.org/2001/XMLSchema#string")))js");
        CHECK(janet_value(collector, interactive, "(= z (zelph/literal (string \"a\" (string/from-bytes 0) \"b\") \"" + xsd_string + "\"))") == "true");
        CHECK(janet_value(collector, interactive, "(length ((zelph/literal-parts z) :lexical))") == "3");
        CHECK(janet_value(collector, interactive, "(= ((zelph/literal-parts z) :lexical) \"a\\0b\")") == "true");
        CHECK(janet_value(collector, interactive, "(= z (zelph/literal \"a\" \"" + xsd_string + "\"))") == "false");

        // One node for the library and for Janet.
        CHECK(graph->literal_count() == 6);
        CHECK(echo_of(collector, interactive, "x p ,z") == "x p \"a\\u0000b\"^^xsd:string");
    }
}

// Sequence numbers are drawn from the value store's counter and never from the
// node counter: a session assigns numbers to its named nodes just as it does
// without value nodes, and the work of a run depends on this numbering. The
// session it is compared to creates no literal, so an id that is taken with
// the first literal of a network alone shows too: that literal wakes the value
// store and brings the module rdf.
TEST_CASE("value nodes: creating one takes no id from the node counter")
{
    Node plain_next = 0;
    {
        zelph::io::OutputCollector  collector;
        zelph::console::Interactive plain(collector.sink());
        plain.process("a p b");
        plain_next = plain.graph()->node("c");
    }

    zelph::io::OutputCollector  collector;
    zelph::console::Interactive with(collector.sink());
    with.process("a p b");
    with.graph()->literal("v", xsd_string);
    with.graph()->literal("w", xsd_string);
    with.graph()->literal("x", xsd_string);
    CHECK(with.graph()->node("c") == plain_next);
}

// The engine makes no node for the datatype of a value node. A value node
// keeps the IRI of its datatype as text, and the node of a datatype is the
// node corresponding to that IRI, which comes into existence when a
// statement, a rule, or iri() names it. A node created with the first value
// of a datatype stood in no statement: `.cleanup` removed it while value
// nodes still carried the datatype, and it did not return with the next of
// them.
TEST_CASE("value nodes: a value node brings no node for its datatype")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    auto* const                 graph = interactive.graph();

    CHECK(graph->find_iri(xsd + "date") == 0);
    const auto before = graph->count();

    const Node first = graph->literal("1952-03-11", xsd + "date");
    CHECK(graph->count() == before + 1);
    CHECK(graph->find_iri(xsd + "date") == 0);

    SUBCASE("nor does a further value, a value of another datatype, or a language-tagged string")
    {
        graph->literal("2001-05-11", xsd + "date");
        graph->literal("42", xsd_integer);
        graph->literal("Berlin", lang_string, "de");
        CHECK(graph->count() == before + 4);
        CHECK(graph->find_iri(xsd + "date") == 0);
        CHECK(graph->find_iri(xsd_integer) == 0);
        CHECK(graph->find_iri(lang_string) == 0);
    }

    SUBCASE("the node of the datatype is the node that its IRI names")
    {
        const Node type = graph->iri(xsd + "date");
        CHECK(Zelph::node_kind(type) == Zelph::NodeKind::named);
        CHECK(graph->iri_of(type) == xsd + "date");
        CHECK(graph->count() == before + 2);

        // The value node remains the one it was, and continues to
        // name its datatype as previously.
        CHECK(graph->find_literal("1952-03-11", xsd + "date") == first);
        CHECK(parts_of(graph, first).datatype == xsd + "date");
    }

    SUBCASE("a datatype is taken exactly when iri() gives its IRI a node")
    {
        // Within the engine's namespace, iri() gives a node to a name from
        // the engine's vocabulary, such as the comparison zelph:lt, and to
        // no other. Such a name is a datatype like any IRI, and the
        // literal creates its own node alone.
        const Node value = graph->literal("v", "https://zelph.org/ns#lt");
        CHECK(Zelph::is_literal(value));
        CHECK(graph->count() == before + 2);
        CHECK_THROWS_WITH_AS(graph->literal("v", "https://zelph.org/ns#unheard-of"), doctest::Contains("names nothing of the engine's vocabulary"), std::runtime_error);
        CHECK(graph->count() == before + 2);
    }
}

// A piece of content that is not an RDF literal gets no node: when printed,
// such a node would represent a form that no reader of the notation
// accepts, and RDF 1.1 defines a literal with a tag as one of the datatype
// rdf:langString and no other.
TEST_CASE("value nodes: a content that is no literal is refused, and nothing is created")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    auto* const                 graph = interactive.graph();

    // The first literal brings the module rdf, ensuring that the counts
    // below see only what remains after a refused call.
    graph->literal("v", xsd_string);
    const auto nodes  = graph->count();
    const auto values = graph->literal_count();

    SUBCASE("a datatype that is no absolute IRI")
    {
        CHECK_THROWS_WITH_AS(graph->literal("v", "string"), doctest::Contains("The datatype of a literal is an absolute IRI, and \"string\" is none"), std::invalid_argument);
        CHECK_THROWS_AS(graph->literal("v", ""), std::invalid_argument);
        CHECK_THROWS_AS(graph->literal("v", "http://example.org/a b"), std::invalid_argument);
        CHECK_THROWS_AS(graph->literal("v", "<" + xsd_string + ">"), std::invalid_argument);
    }

    SUBCASE("a malformed tag")
    {
        for (const char* const tag : {"d e", "-de", "de-", "de--ch", "1de", "de_ch", "d\xC3\xA9", "de-ch!"})
        {
            CAPTURE(tag);
            CHECK_THROWS_WITH_AS(graph->literal("v", lang_string, tag), doctest::Contains("is not a language tag"), std::invalid_argument);
        }

        // The refusal names the tag exactly as it was given. The lookup
        // is performed using the tag in lowercase, and a message built
        // from that form would show a tag the caller never wrote.
        CHECK_THROWS_WITH_AS(graph->literal("v", lang_string, "de_DE"), doctest::Contains("\"de_DE\" is not a language tag"), std::invalid_argument);
        CHECK_THROWS_WITH_AS(graph->find_literal("v", lang_string, "de_DE"), doctest::Contains("\"de_DE\" is not a language tag"), std::invalid_argument);
    }

    SUBCASE("a language-tagged string without a tag")
    {
        CHECK_THROWS_WITH_AS(graph->literal("v", lang_string), doctest::Contains("is a language-tagged string and needs its tag, as \"Berlin\"@de has one: without a tag it is no RDF term."), std::invalid_argument);
        CHECK_THROWS_WITH_AS(graph->literal("v", lang_string, ""), doctest::Contains("without a tag it is no RDF term"), std::invalid_argument);
    }

    SUBCASE("a tag with a datatype other than rdf:langString")
    {
        CHECK_THROWS_WITH_AS(graph->literal("v", xsd_string, "de"),
                             doctest::Contains("A literal with the language tag \"de\" has the datatype <http://www.w3.org/1999/02/22-rdf-syntax-ns#langString>, and <http://www.w3.org/2001/XMLSchema#string> was given: in RDF only a language-tagged string carries a tag."),
                             std::invalid_argument);
        // Here too, the tag is named exactly as it was
        // given.
        CHECK_THROWS_WITH_AS(graph->literal("v", xsd_string, "DE"), doctest::Contains("the language tag \"DE\""), std::invalid_argument);
    }

    SUBCASE("a lexical form that is not UTF-8")
    {
        // A stray byte, a cut sequence, an overlong form of U+0000, a
        // surrogate, and a code point located beyond U+10FFFF.
        for (const std::string& bytes : {std::string("\xFF"), std::string("a\xC3"), std::string("\xC0\x80"), std::string("\xED\xA0\x80"), std::string("\xF4\x90\x80\x80")})
        {
            CAPTURE(bytes);
            CHECK_THROWS_WITH_AS(graph->literal(bytes, xsd_string), doctest::Contains("The lexical form of a literal is text in UTF-8"), std::invalid_argument);
        }
    }

    SUBCASE("a lookup refuses the same content in the same words")
    {
        CHECK_THROWS_WITH_AS(graph->find_literal("v", "string"), doctest::Contains("The datatype of a literal is an absolute IRI"), std::invalid_argument);
        CHECK_THROWS_WITH_AS(graph->find_literal("v", lang_string, "d e"), doctest::Contains("is not a language tag"), std::invalid_argument);
        CHECK_THROWS_WITH_AS(graph->find_literal("v", lang_string), doctest::Contains("without a tag it is no RDF term"), std::invalid_argument);
        CHECK_THROWS_WITH_AS(graph->find_literal("v", xsd_string, "de"), doctest::Contains("in RDF only a language-tagged string carries a tag"), std::invalid_argument);
        CHECK_THROWS_WITH_AS(graph->find_literal("\xFF", xsd_string), doctest::Contains("UTF-8"), std::invalid_argument);
        // A literal that the graph does not hold is not an error, it has no
        // node.
        CHECK(graph->find_literal("unheard-of", xsd_string) == 0);
        CHECK(graph->find_literal("v", "http://example.org/unheard-of") == 0);
    }

    SUBCASE("a datatype in the engine's namespace that names nothing of its vocabulary")
    {
        // A datatype is refused when iri() would assign no node to its
        // IRI, and iri() creates no name of its own inside the engine's
        // namespace.
        CHECK_THROWS_WITH_AS(graph->literal("v", "https://zelph.org/ns#unheard-of"), doctest::Contains("names nothing of the engine's vocabulary"), std::runtime_error);
    }

    CHECK(graph->count() == nodes);
    CHECK(graph->literal_count() == values);
}

// A record names its tag via an index, and the record of a literal lacking
// a tag holds the index 0 at that position, which is also the index of the
// first tag the store acquired. A lookup that pairs a tag with a different
// datatype, or rdf:langString without a tag, thus asks with the indices of
// a literal the store could potentially hold. It is refused, as a content
// that is not a literal is, and must not be answered with the node of that
// other literal.
TEST_CASE("value nodes: a lookup whose tag does not go with its datatype finds no node, also where a record would match it")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    auto* const                 graph = interactive.graph();

    // "de" is the first tag of the store.
    const Node tagged = graph->literal("x", lang_string, "de");
    const Node plain  = graph->literal("x", xsd_string);
    CHECK(tagged != plain);
    const auto nodes = graph->count();

    CHECK_THROWS_AS(graph->literal("x", xsd_string, "de"), std::invalid_argument);
    CHECK_THROWS_AS(graph->literal("x", lang_string), std::invalid_argument);
    CHECK_THROWS_AS(graph->find_literal("x", xsd_string, "de"), std::invalid_argument);
    CHECK_THROWS_AS(graph->find_literal("x", lang_string), std::invalid_argument);

    CHECK(graph->count() == nodes);
    CHECK(graph->literal_count() == 2);
}

// --- in statements ---------------------------------------------------------------

// A value node is an atom: a statement holds it either as a subject or as an
// object, and rules and queries match it as they match any other atom.
TEST_CASE("value nodes: a value node is a subject and an object, and rules match it")
{
    run_both_modes([](auto& collector, auto& interactive)
                   {
        interactive.process(def_literal("date", "1952-03-11", xsd + "date"));
        interactive.process(def_literal("motto", "Tor zur Welt", lang_string, "de"));
        process_lines(interactive, R"(
(X born D) => (D birthday-of X)
(S says T, T means M) => (S means M)
adams born ,date
hamburg says ,motto
,motto means gate
)");

        CHECK(answer_of(collector, interactive, "A birthday-of B") == "\"1952-03-11\"^^xsd:date birthday-of adams");
        CHECK(answer_of(collector, interactive, "hamburg means M") == "hamburg means gate");
        CHECK(answer_of(collector, interactive, "S says T") == "hamburg says \"Tor zur Welt\"@de");
        CHECK(answer_of(collector, interactive, ",motto P gate") == "\"Tor zur Welt\"@de means gate"); });
}

// The line of a deduction holds its statements within parentheses, with
// the consequence positioned before the arrow and the premises located
// behind it. A value node appears within them just as it prints
// everywhere, at the start of a statement too, where a rendering
// containing a blank is otherwise interpreted as a nested statement and
// gets parentheses of its own.
TEST_CASE("value nodes: the line of a deduction prints a value node as its literal")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    interactive.process(def_literal("motto", "Tor zur Welt", lang_string, "de"));
    interactive.process("(X motto M) => (M motto-of X)");

    collector.clear();
    interactive.process("hamburg motto ,motto");
    CHECK(any_output_contains(collector, "(\"Tor zur Welt\"@de motto-of hamburg) \xE2\x87\x90 (hamburg motto \"Tor zur Welt\"@de)"));
}

// A literal relates nothing, and within RDF a predicate is an IRI. As a
// predicate, a value node would be declared a relation type by its first
// statement.
TEST_CASE("value nodes: a statement with a value node as its predicate is refused")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    auto* const                 graph = interactive.graph();
    interactive.process(def_literal("v", "v", xsd_string));
    interactive.process("x q ,v");
    const Node value  = graph->find_literal("v", xsd_string);
    const auto before = graph->count();
    REQUIRE(value != 0);

    CHECK_THROWS_WITH(interactive.process("x ,v y"),
                      doctest::Contains("fact(): \"v\"^^xsd:string is a value node, the node of a literal, and a value node cannot be the predicate of a statement."));

    SUBCASE("nothing of the statement is written, the declaration of the predicate included")
    {
        CHECK(graph->count() == before);
        CHECK_FALSE(graph->check_fact(value, graph->core.IsA, {graph->core.RelationTypeCategory}).is_known());
        CHECK(graph->get_facts_of_predicate(value).empty());
    }

    SUBCASE("with several objects")
    {
        CHECK_THROWS_WITH(interactive.process("x ,v y z"), doctest::Contains("cannot be the predicate of a statement"));

        // The mark of a predicate whose statements may hold more objects
        // than a condition names is set before the statement is looked
        // up: it must not stay behind for a statement that was refused.
        CHECK_FALSE(graph->may_hold_wider_statements(value));
        CHECK_FALSE(graph->may_hold_wider_statements());
    }

    SUBCASE("in a query and in the condition of a rule, which would write the pattern")
    {
        CHECK_THROWS_WITH(interactive.process("X ,v Y"), doctest::Contains("cannot be the predicate of a statement"));
        CHECK_THROWS_WITH(interactive.process("(X ,v Y) => (X r Y)"), doctest::Contains("cannot be the predicate of a statement"));
    }

    SUBCASE("through the library")
    {
        const Node x = graph->node("x");
        CHECK_THROWS_WITH_AS(graph->fact(x, value, {x}), doctest::Contains("cannot be the predicate of a statement"), std::runtime_error);
    }

    SUBCASE("through zelph/fact")
    {
        // The Janet function hands its arguments to the same call as a
        // typed line does, without the parser in front of it.
        CHECK_THROWS_WITH(interactive.process("%(zelph/fact \"x\" v \"x\")"), doctest::Contains("cannot be the predicate of a statement"));
        CHECK(graph->count() == before);
        CHECK(graph->get_facts_of_predicate(value).empty());
    }
}

// A binding may place a value node at the location where a consequence's
// predicate resides, just as it may place a blank node there. Such a
// statement falls within those the graph cannot hold, and a rule operating
// on data whose objects are literals meets it without any flaw in the data:
// the firing leaves the statement unwritten, reports no contradiction, and
// the run names the rule and the value node.
TEST_CASE("value nodes: a firing that would make a value node a predicate leaves the statement unwritten")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    auto* const                 graph = interactive.graph();
    interactive.process(".auto-run");
    interactive.process(def_literal("v", "v", xsd_string));
    collector.clear();
    interactive.process("(X p Y) => (a Y b) (X seen Y)");
    const std::string rule = last_out_text(collector);
    interactive.process("x p ,v");
    const Node value = graph->find_literal("v", xsd_string);
    REQUIRE(value != 0);

    collector.clear();
    interactive.process(".run");

    SUBCASE("it is no contradiction")
    {
        CHECK_FALSE(has_contradiction(collector));
        CHECK_FALSE(any_event_contains(collector, "! ⇐"));
        CHECK_FALSE(any_event_contains(collector, "refused"));
        CHECK(any_event_contains(collector, "Total contradictions found: 0."));
        CHECK(graph->met_contradictions().empty());
    }

    SUBCASE("the other consequences of the same application are written")
    {
        CHECK(answer_of(collector, interactive, "x seen Y") == "x seen \"v\"^^xsd:string");
    }

    SUBCASE("nothing of the statement is in the graph")
    {
        const Node a = graph->get_node("a", "zelph");
        const Node b = graph->get_node("b", "zelph");
        REQUIRE(a != 0);
        REQUIRE(b != 0);
        CHECK_FALSE(graph->check_fact(a, value, {b}).is_known());

        // Neither the record of a contradiction nor the declaration that
        // would make the value node a relation type.
        CHECK(graph->count_contradiction_records() == 0);
        CHECK_FALSE(graph->check_fact(value, graph->core.IsA, {graph->core.RelationTypeCategory}).is_known());
        CHECK(graph->get_facts_of_predicate(value).empty());
    }

    SUBCASE("the run says what it left out, by rule and value node")
    {
        CHECK(value_notes(collector) == std::vector<std::string>{value_note_start + "1 pair of rule and value node: " + rule + " with \"v\"^^xsd:string."});
    }

    SUBCASE("a run names a pair once in a session")
    {
        collector.clear();
        interactive.process(".run");
        CHECK(value_notes(collector).empty());

        // Under the same rule, another value node is a new pair, and
        // only this one is named.
        interactive.process(def_literal("w", "w", xsd_string));
        interactive.process("x p ,w");
        collector.clear();
        interactive.process(".run");
        CHECK(value_notes(collector) == std::vector<std::string>{value_note_start + "1 pair of rule and value node: " + rule + " with \"w\"^^xsd:string."});
    }

    SUBCASE("a binding that makes the predicate a name is written as before")
    {
        interactive.process("x p q");
        interactive.process(".run");
        CHECK(answer_of(collector, interactive, "a q B") == "a q b");
    }
}

// The value node may become a predicate only further down: within a
// statement that the consequence nests, or within a rule that the
// consequence derives. During the construction of the consequence, the
// instantiation meets the refusal of such a statement, and everything it
// constructed before that has to go with it.
TEST_CASE("value nodes: a value node as the predicate of a nested statement or of a derived rule leaves the consequence unwritten")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    auto* const                 graph = interactive.graph();
    interactive.process(".auto-run");
    interactive.process(def_literal("v", "v", xsd_string));

    SUBCASE("a statement nested in the consequence")
    {
        collector.clear();
        interactive.process("(X p Y) => (k says ((X r X) about (a Y b))) (X seen Y)");
        const std::string rule = last_out_text(collector);
        interactive.process("x p ,v");
        const auto before = graph->count();

        collector.clear();
        interactive.process(".run");

        CHECK_FALSE(has_contradiction(collector));
        CHECK(graph->met_contradictions().empty());
        CHECK(value_notes(collector) == std::vector<std::string>{value_note_start + "1 pair of rule and value node: " + rule + " with \"v\"^^xsd:string."});

        // The single node of the run is the consequence that is written,
        // and `x r x`, which the firing constructs before meeting the
        // refused statement, is not included among the nodes.
        CHECK(graph->count() == before + 1);
        CHECK(answer_of(collector, interactive, "x seen Y") == "x seen \"v\"^^xsd:string");
        collector.clear();
        interactive.process("x r Y");
        CHECK(collect_answers(collector).empty());
        collector.clear();
        interactive.process("k says Y");
        CHECK(collect_answers(collector).empty());
    }

    SUBCASE("a rule that the consequence derives")
    {
        collector.clear();
        interactive.process("(R is transitive) => ((X R Y, Y R Z) => (X R Z))");
        const std::string rule = last_out_text(collector);
        interactive.process("knows is transitive");
        interactive.process(".run");
        // The generator and the rule it derived for `knows`.
        const std::size_t rules = graph->rule_count();
        CHECK(rules == 2);
        interactive.process(",v is transitive");

        collector.clear();
        interactive.process(".run");

        CHECK_FALSE(has_contradiction(collector));
        CHECK(value_notes(collector) == std::vector<std::string>{value_note_start + "1 pair of rule and value node: " + rule + " with \"v\"^^xsd:string."});
        CHECK(graph->rule_count() == rules);
        CHECK(graph->get_facts_of_predicate(graph->find_literal("v", xsd_string)).empty());
    }
}

// A fresh variable of a rule gets its witness at the location where a
// written consequence holds it. A consequence that is never written must not
// be requested when a firing seeks the witness from an earlier run, or every
// pass would make a new witness beside the consequence that is written.
TEST_CASE("value nodes: a consequence left unwritten for a value node makes no witness that the next run would make again")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    interactive.process(def_literal("v", "v", xsd_string));

    // The witness Z stands in a consequence that is written and in
    // another that the value node keeps from being written.
    std::string rule;

    SUBCASE("beside a consequence that is written and holds the witness")
    {
        rule = "(X p Y) => (a Y Z) (Z r X)";
    }

    SUBCASE("where the unwritten statement is nested")
    {
        rule = "(X p Y) => (k says (a Y Z)) (Z r X)";
    }

    SUBCASE("where the unwritten statement is the subject of its consequence")
    {
        // No binding interacts with the predicate and the object of
        // this consequence, so only the value node among the bindings
        // says that the statement contained within it must be
        // predicted.
        rule = "(X p Y) => ((a Y Z) noted yes) (Z r X)";
    }

    SUBCASE("where the witness itself would be the subject of the unwritten statement")
    {
        rule = "(X p Y) => (Z Y X) (X seen Y)";
    }

    const std::vector<std::size_t> counts = counts_over_passes(collector, interactive, rule + "\na p ,v\n");
    REQUIRE(counts.size() >= 2);
    for (std::size_t pass = 1; pass < counts.size(); ++pass)
    {
        CAPTURE(pass);
        CHECK(counts[pass] == counts[pass - 1]);
    }
}

// Pairs involving a blank node and pairs involving a value node are two
// kinds of the same finding. Each kind has a line of its own, such that the
// line for blank nodes reads as it does in a run that meets no value node,
// and a quiet run returns both kinds together.
TEST_CASE("value nodes: unwritten pairs with a blank node and with a value node are named in a line each")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    auto* const                 graph = interactive.graph();
    interactive.process(".identity http://example.org/doc");
    interactive.process(".auto-run");
    interactive.process(def_literal("v", "v", xsd_string));
    interactive.process(def_literal("w", "w", xsd_string));
    collector.clear();
    interactive.process("(X p Y) => (a Y b)");
    const std::string rule = last_out_text(collector);
    process_lines(interactive, R"(
x p ,w
x p _:b0
x p ,v
)");

    collector.clear();
    interactive.process(".run");

    std::vector<std::string> notes;
    for (const auto& event : collector.events())
        if (event.text.rfind("Note: statements whose predicate would be a ", 0) == 0) notes.push_back(event.text);
    REQUIRE(notes.size() == 2);
    CHECK(notes[0] == "Note: statements whose predicate would be a blank node were not written, for 1 pair of rule and blank node: " + rule + " with _:@068feb5243a0018d.");
    // The value nodes of a rule, ordered by their ids, which
    // corresponds to the order in which they were created.
    CHECK(notes[1] == value_note_start + "2 pairs of rule and value node: " + rule + " with \"v\"^^xsd:string, \"w\"^^xsd:string.");

    SUBCASE("a quiet run returns the pairs of both kinds, the blank nodes of a rule first")
    {
        CHECK(janet_value(collector, interactive, "(length ((zelph/run :quiet) :unwritten))") == "3");
        CHECK(janet_value(collector, interactive, "(map |(zelph/node-kind ($ :predicate)) ((zelph/run :quiet) :unwritten))") == "@[:blank :literal :literal]");
        CHECK(janet_value(collector, interactive, "(= (get-in (zelph/run :quiet) [:unwritten 1 :predicate]) v)") == "true");
        CHECK(janet_value(collector, interactive, "(= (get-in (zelph/run :quiet) [:unwritten 2 :predicate]) w)") == "true");

        interactive.process(".run quiet");
        const std::vector<std::pair<Node, Node>> pairs = graph->unwritten();
        REQUIRE(pairs.size() == 3);
        CHECK(graph->get_rules().count(pairs[0].first) == 1);
        CHECK(pairs[0].second == Zelph::blank_id("http://example.org/doc", "b0"));
        CHECK(pairs[1].second == graph->find_literal("v", xsd_string));
        CHECK(pairs[2].second == graph->find_literal("w", xsd_string));
    }
}

// --- the adjacency ---------------------------------------------------------------

// The facts a value node takes part in stand in an array of their own,
// indexed by its sequence number, and not in the node map that holds every
// other node: an entry there costs a key and a share of a bucket array that
// doubles in a single step once it is full enough (rdf-spec/costs.md). A
// value node therefore leaves the map as it is, also once statements hold
// it, and the graph counts it all the same.
TEST_CASE("value nodes: a value node has no entry in the node map, and the graph counts it")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    auto* const                 graph = interactive.graph();
    interactive.process("x p y");

    const std::size_t entries = graph->node_map_state().entries;
    const Node        nodes   = graph->count();

    interactive.process(def_literal("v", "v", xsd_string));
    interactive.process(def_literal("w", "w", lang_string, "de"));
    const Node v = graph->find_literal("v", xsd_string);
    const Node w = graph->find_literal("w", lang_string, "de");
    REQUIRE(v != 0);
    REQUIRE(w != 0);
    CHECK(graph->exists(v));
    CHECK(graph->exists(w));
    CHECK(graph->node_map_state().entries == entries);
    CHECK(graph->count() == nodes + 2);

    // Each statement adds its own node to the map, and nothing for the
    // value node it holds, as its object or as its subject.
    interactive.process("x p ,v");
    interactive.process(",w p y");
    CHECK(graph->node_map_state().entries == entries + 2);
    CHECK(graph->count() == nodes + 4);
    CHECK(answer_of(collector, interactive, "X p ,v") == "x p \"v\"^^xsd:string");
    CHECK(answer_of(collector, interactive, ",w p Y") == "\"w\"@de p y");

    collector.clear();
    interactive.process(".stat");
    CHECK(any_output_contains(collector, "Nodes: " + std::to_string(nodes + 4)));
}

// The degree of a node is the size of its adjacency, each side read by
// itself. The edges of a value node stand in the array: sought in the node
// map, they would be missing, and the answer would be 0, as for a node that
// does not exist.
TEST_CASE("value nodes: zelph/degree counts the edges of a value node, on either side")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    interactive.process(def_literal("v", "v", xsd_string));
    CHECK(janet_value(collector, interactive, "[(zelph/degree v :in) (zelph/degree v :out) (zelph/degree v)]") == "(0 0 0)");

    // A node points to each statement whose subject or object it is, and a
    // statement points back to its subject alone.
    interactive.process("x p ,v");
    CHECK(janet_value(collector, interactive, "[(zelph/degree v :in) (zelph/degree v :out) (zelph/degree v)]") == "(0 1 1)");
    interactive.process(",v p a");
    CHECK(janet_value(collector, interactive, "[(zelph/degree v :in) (zelph/degree v :out) (zelph/degree v)]") == "(1 2 3)");
}

// A path condition walks from node to node along the statements that hold
// them, and it reads the statements of a node from that node's adjacency. A
// value node stands in a path like any atom, in its middle and at either
// end: sought in the node map, its statements would be missing, and each
// path would end at the first value node it reaches.
TEST_CASE("value nodes: a path condition walks across a value node, forward and backward")
{
    run_both_modes([](auto& collector, auto& interactive)
                   {
        interactive.process(def_literal("v", "v", xsd_string));
        interactive.process("x p ,v");
        interactive.process(",v p a");

        const auto answers = [&](const std::string& query)
        {
            collector.clear();
            interactive.process(query);
            const std::vector<std::string> all = collect_answers(collector);
            return std::set<std::string>(all.begin(), all.end());
        };
        CHECK(answers("x p⁺ X") == std::set<std::string>{"x p⁺ \"v\"^^xsd:string", "x p⁺ a"});
        CHECK(answers("X p⁺ a") == std::set<std::string>{"\"v\"^^xsd:string p⁺ a", "x p⁺ a"});
        CHECK(answers("X p⁺ ,v") == std::set<std::string>{"x p⁺ \"v\"^^xsd:string"});
        CHECK(answers(",v p⁺ X") == std::set<std::string>{"\"v\"^^xsd:string p⁺ a"}); });
}

// A removal takes the edges of the removed node from each of its
// neighbours, and the edges of a value node among them stand in the array.
// Left there, an edge would point at a statement that is gone: the value
// node would still read as a part of it, and outlive the .cleanup that
// removes a node without facts.
TEST_CASE("value nodes: a removed statement leaves no edge in the value nodes it held")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    auto* const                 graph = interactive.graph();
    interactive.process(def_literal("v", "v", xsd_string));
    interactive.process(def_literal("w", "w", xsd_string));
    interactive.process("x p ,v");
    interactive.process(",w p x");

    const Node v          = graph->find_literal("v", xsd_string);
    const Node w          = graph->find_literal("w", xsd_string);
    const Node x          = graph->get_node("x");
    const Node p          = graph->get_node("p");
    const Node as_object  = Zelph::create_hash(p, x, {v});
    const Node as_subject = Zelph::create_hash(p, w, {x});
    REQUIRE(graph->exists(as_object));
    REQUIRE(graph->exists(as_subject));
    CHECK(graph->get_right(v).count(as_object) == 1);
    CHECK(graph->get_right(w).count(as_subject) == 1);
    CHECK(graph->get_left(w).count(as_subject) == 1);

    interactive.process(".remove " + std::to_string(as_object));
    interactive.process(".remove " + std::to_string(as_subject));
    CHECK_FALSE(graph->exists(as_object));
    CHECK_FALSE(graph->exists(as_subject));

    CHECK(graph->exists(v));
    CHECK(graph->exists(w));
    CHECK(graph->get_right(v).empty());
    CHECK(graph->get_left(v).empty());
    CHECK(graph->get_right(w).empty());
    CHECK(graph->get_left(w).empty());

    interactive.process(".cleanup");
    CHECK_FALSE(graph->exists(v));
    CHECK_FALSE(graph->exists(w));
    CHECK(graph->literal_count() == 0);
}

// The other direction: a value node goes while a statement holds it. Every
// removal of a session takes the statements along with the node, so none
// leaves such a statement behind. A program that works with a Network
// directly removes one node at a time, and a statement that stays then loses
// its edges to the node, whichever kind of node that is. Left there, an edge
// would name a node that is gone.
TEST_CASE("value nodes: a statement loses its edges to a value node that is removed while it holds it")
{
    zelph::network::Network net;
    const Node              x       = net.create();
    const Node              p       = net.create();
    const Node              object  = net.literal("object", xsd_string, "");
    const Node              subject = net.literal("subject", xsd_string, "");

    bool       foreign       = false;
    const Node holds_object  = net.insert_fact_single_object_trusted(x, p, object, foreign);
    const Node holds_subject = net.insert_fact_single_object_trusted(subject, p, x, foreign);

    // A statement points to its subject and its predicate, and its subject
    // and its object point to it.
    const auto edges = [](const zelph::network::adjacency_set& set)
    { return std::set<Node>(set.begin(), set.end()); };
    REQUIRE(edges(net.get_right(holds_object)) == std::set<Node>{x, p});
    REQUIRE(edges(net.get_left(holds_object)) == std::set<Node>{x, object});
    REQUIRE(edges(net.get_right(holds_subject)) == std::set<Node>{subject, p});
    REQUIRE(edges(net.get_left(holds_subject)) == std::set<Node>{subject, x});

    net.remove(object);
    net.remove(subject);
    CHECK_FALSE(net.exists(object));
    CHECK_FALSE(net.exists(subject));

    CHECK(edges(net.get_right(holds_object)) == std::set<Node>{x, p});
    CHECK(edges(net.get_left(holds_object)) == std::set<Node>{x});
    CHECK(edges(net.get_right(holds_subject)) == std::set<Node>{p});
    CHECK(edges(net.get_left(holds_subject)) == std::set<Node>{x});
}

// A name merge folds one node into another and rebuilds every statement
// that holds the folded node, since the id of a statement is the hash of
// its parts. A rebuilt statement over a value node moves the value node's
// edges from the statement that goes to the one that replaces it, and
// none may stay behind with the statement that is gone.
TEST_CASE("value nodes: a statement that a name merge rebuilds takes the edges of its value node along")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    auto* const                 graph = interactive.graph();
    interactive.process(def_literal("v", "v", xsd_string));
    interactive.process(",v p x");
    interactive.process("x q ,v");
    interactive.process("y r z");

    const Node v           = graph->find_literal("v", xsd_string);
    const Node x           = graph->get_node("x");
    const Node y           = graph->get_node("y");
    const Node p           = graph->get_node("p");
    const Node q           = graph->get_node("q");
    const Node old_subject = Zelph::create_hash(p, v, {x});
    const Node old_object  = Zelph::create_hash(q, x, {v});
    REQUIRE(graph->exists(old_subject));
    REQUIRE(graph->exists(old_object));

    // The node named `x` is folded into `y`, which carries the name from
    // then on.
    interactive.process(".name y x");
    REQUIRE(graph->get_node("x") == y);

    const Node new_subject = Zelph::create_hash(p, v, {y});
    const Node new_object  = Zelph::create_hash(q, y, {v});
    CHECK_FALSE(graph->exists(old_subject));
    CHECK_FALSE(graph->exists(old_object));
    CHECK(graph->exists(new_subject));
    CHECK(graph->exists(new_object));

    // The edges leaving the value node lead to the statements that hold it,
    // and an edge arrives from the one whose subject it is.
    const auto edges = [](const zelph::network::adjacency_set& set)
    { return std::set<Node>(set.begin(), set.end()); };
    CHECK(edges(graph->get_right(v)) == std::set<Node>{new_subject, new_object});
    CHECK(edges(graph->get_left(v)) == std::set<Node>{new_subject});
    CHECK(answer_of(collector, interactive, ",v p X") == "\"v\"^^xsd:string p x");
    CHECK(answer_of(collector, interactive, "X q ,v") == "x q \"v\"^^xsd:string");
}

// An edge that leaves a value node leads to a statement that holds it. The
// weight store has an entry only for an edge that was given a weight. Whether
// any other edge is there, which then has the weight 1, is read from the
// adjacency of the node it leaves, here from the array. Sought in the node
// map, the edge would be missing: it would have no weight and take none, and
// a merge would give the edge to the rebuilt statement the probability 0.
TEST_CASE("value nodes: an edge that leaves a value node has a weight, and a rebuilt statement keeps it")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    auto* const                 graph = interactive.graph();
    interactive.process(def_literal("v", "v", xsd_string));
    interactive.process("x p ,v");
    interactive.process("y r z");
    const Node v = graph->find_literal("v", xsd_string);
    const Node y = graph->get_node("y");
    const Node p = graph->get_node("p");

    // `x` names the node of `y` once the merge is done, so the same
    // expression then asks for the edge to the rebuilt statement.
    const std::string weight = "(zelph/weight v (zelph/fact \"x\" \"p\" v))";
    CHECK(janet_value(collector, interactive, weight) == "1");
    CHECK(janet_value(collector, interactive, "(zelph/weight v (zelph/fact \"y\" \"r\" \"z\"))") == "nil");

    std::string expected;
    SUBCASE("an edge that was given no weight")
    {
        expected = "1";
    }
    SUBCASE("an edge that zelph/set-weight gave one")
    {
        CHECK_NOTHROW(interactive.process("%(zelph/set-weight v (zelph/fact \"x\" \"p\" v) 0.75)"));
        expected = "0.75";
        CHECK(janet_value(collector, interactive, weight) == expected);
    }

    interactive.process(".name y x");
    REQUIRE(graph->get_node("x") == y);
    REQUIRE(graph->exists(Zelph::create_hash(p, y, {v})));
    CHECK(janet_value(collector, interactive, weight) == expected);
}

// A synapse needs no edge, only two nodes that exist, and any node can be a
// neuron. A value node is one at either end: sought in the node map, it
// would be refused as a node that does not exist.
TEST_CASE("value nodes: a synapse begins and ends at a value node as at any other")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    interactive.process(def_literal("v", "v", xsd_string));
    CHECK_NOTHROW(interactive.process("%(zelph/nn-connect v \"n\" 0.25)"));
    CHECK_NOTHROW(interactive.process("%(zelph/nn-connect \"n\" v 0.5)"));
    CHECK(janet_value(collector, interactive, "(zelph/weight v \"n\")") == "0.25");
    CHECK(janet_value(collector, interactive, "(zelph/weight \"n\" v)") == "0.5");
}

// `.list` reads every node through the view of all nodes, and a value node
// is one of them although the node map does not hold it. The view gives
// each node once, as many as the graph counts, and no value node that is
// gone. The value nodes come behind all others, in the order in which they
// were created, as the help of `.list` says.
TEST_CASE("value nodes: the view of all nodes holds each value node once, and none that is gone")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    auto* const                 graph = interactive.graph();
    interactive.process(def_literal("held", "held", xsd_string));
    interactive.process(def_literal("unheld", "unheld", xsd_string));
    interactive.process("x p ,held");
    const Node held   = graph->find_literal("held", xsd_string);
    const Node unheld = graph->find_literal("unheld", xsd_string);

    const auto listed = [graph]
    {
        std::vector<Node> nodes;
        const auto        view = graph->get_all_nodes_view();
        for (auto it = view.begin(); it != view.end(); ++it)
            nodes.push_back(*it);
        return nodes;
    };

    std::vector<Node> nodes = listed();
    CHECK(nodes.size() == graph->count());
    CHECK(std::count(nodes.begin(), nodes.end(), held) == 1);
    CHECK(std::count(nodes.begin(), nodes.end(), unheld) == 1);
    CHECK(std::count(nodes.begin(), nodes.end(), graph->get_node("x")) == 1);
    const auto first_value = std::find_if(nodes.begin(), nodes.end(), [](const Node n)
                                          { return Zelph::is_literal(n); });
    CHECK(std::vector<Node>(first_value, nodes.end()) == std::vector<Node>{held, unheld});

    interactive.process(".cleanup");
    REQUIRE_FALSE(graph->exists(unheld));
    nodes = listed();
    CHECK(nodes.size() == graph->count());
    CHECK(std::count(nodes.begin(), nodes.end(), held) == 1);
    CHECK(std::count(nodes.begin(), nodes.end(), unheld) == 0);
}

// The node map receives its entries on four paths, and literal() gives a
// value node its entry in the array. create_entry, load_left and load_right
// take the id they are given and refuse the class of value nodes. The fourth
// path, insert_fact_single_object_trusted, adds the node of the statement it
// writes and no other, and that is a hash. A program that works with a
// Network directly can hand create() any id, a value node's among them: the
// map refuses the class, so a lookup that finds a value node in the array
// never meets another one in the map. A value node that the array holds is
// found as any node is.
TEST_CASE("value nodes: the node map refuses an id of the class of value nodes")
{
    zelph::network::Network net;
    const Node              id = value_class | 7;
    CHECK_THROWS_AS(net.create(id), std::logic_error);
    CHECK_THROWS_AS(net.find_or_create(id), std::logic_error);
    CHECK(net.node_map_state().entries == 0);
    CHECK_FALSE(net.exists(id));

    const Node v = net.literal("v", xsd_string, "");
    CHECK(net.exists(v));
    CHECK(net.find_or_create(v) == v);
    CHECK_THROWS_WITH_AS(net.create(v), doctest::Contains("already in use"), std::runtime_error);
    CHECK(net.node_map_state().entries == 0);
    CHECK(net.count() == 1);
}

// --- refusals --------------------------------------------------------------------

// A value node is located through its content and through nothing else.
// With a name, it might be found by typing that name, and the name might
// conflict with an entity, a core node, or a word within a script, which is
// the flaw inherent in keeping a value as a name that the value node
// removes.
TEST_CASE("value nodes: a value node takes no name")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    auto* const                 graph = interactive.graph();
    const Node                  value = graph->literal("Q5", xsd_string);

    CHECK_THROWS_WITH_AS(graph->set_name(value, "Q5", "wikidata", true),
                         doctest::Contains("Requested name 'Q5' in language 'wikidata' cannot be given to \"Q5\"^^xsd:string: it is a value node, the node of a literal, and a value node carries no name."),
                         std::runtime_error);
    CHECK_THROWS_WITH_AS(graph->set_name(value, "five", "", false), doctest::Contains("a value node carries no name"), std::runtime_error);

    SUBCASE("through .name, which takes the id of a node")
    {
        // No notation writes a value node in a command at this time,
        // and its id is the way `.name` reaches a node lacking a name.
        // A name that is free is refused, and so is one that another
        // node holds, which would cause the two to merge.
        interactive.process("human ~ class");
        const std::string id = std::to_string(value);
        CHECK_THROWS_WITH(interactive.process(".name " + id + " five"), doctest::Contains("a value node carries no name"));
        CHECK_THROWS_WITH(interactive.process(".name " + id + " human"), doctest::Contains("a value node carries no name"));
        CHECK_THROWS_WITH(interactive.process(".name " + id + " en five"), doctest::Contains("a value node carries no name"));

        // Both nodes remain as they originally were.
        CHECK(graph->exists(value));
        CHECK(parts_of(graph, value).lexical == "Q5");
        CHECK(graph->check_fact(graph->get_node("human", graph->lang()), graph->core.IsA, {graph->get_node("class", graph->lang())}).is_correct());
        CHECK(graph->get_node("five", "en") == 0);
    }

    SUBCASE("no label becomes its name")
    {
        // The route through which a label import assigns
        // names.
        CHECK_THROWS_WITH_AS(graph->assign_label_ranked(value, "human", "en"), doctest::Contains("a value node carries no name"), std::runtime_error);
    }

    SUBCASE("nor does an IRI")
    {
        CHECK_THROWS_WITH_AS(graph->set_name(value, "http://example.org/five", std::string(zelph::string::iri_language), true), doctest::Contains("a value node carries no name"), std::runtime_error);
    }

    CHECK_FALSE(graph->is_named_any(value));
    CHECK(graph->get_node("Q5", "wikidata") == 0);
    CHECK(graph->get_node("five", graph->lang()) == 0);
    CHECK(graph->get_node("human", "en") == 0);
}

// --- display ---------------------------------------------------------------------

// A value node prints in the format that Turtle uses to write the literal.
// Every character that would end the quoted text or the line, along with
// every control character, is written as an escape, ensuring the printed term
// refers to the same lexical form. The two guillemets are also escaped: the
// engine marks a name with them inside a rendering, and one within a literal
// would be interpreted as such a mark.
TEST_CASE("value nodes: a value node prints as its literal, with the escapes of the notation")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    auto* const                 graph = interactive.graph();

    const auto printed = [&](const std::string& lexical, const std::string& datatype, const std::string& lang = "")
    { return graph->format(graph->literal(lexical, datatype, lang)); };

    CHECK(printed("1952-03-11", xsd + "date") == "\"1952-03-11\"^^xsd:date");
    CHECK(printed("Berlin", lang_string, "DE") == "\"Berlin\"@de");
    CHECK(printed("Berlin", xsd_string) == "\"Berlin\"^^xsd:string");
    CHECK(printed("", xsd_string) == "\"\"^^xsd:string");

    SUBCASE("the escapes")
    {
        CHECK(printed("a\\b", xsd_string) == R"("a\\b"^^xsd:string)");
        CHECK(printed("a\"b", xsd_string) == R"("a\"b"^^xsd:string)");
        CHECK(printed("a\nb", xsd_string) == R"("a\nb"^^xsd:string)");
        CHECK(printed("a\rb", xsd_string) == R"("a\rb"^^xsd:string)");
        CHECK(printed("a\tb", xsd_string) == R"("a\tb"^^xsd:string)");

        // Every other control character by its number, U+0000 among them.
        CHECK(printed(std::string("a\0b", 3), xsd_string) == "\"a\\u0000b\"^^xsd:string");
        CHECK(printed("\x01\x08\x0B\x0C\x1F", xsd_string) == "\"\\u0001\\u0008\\u000B\\u000C\\u001F\"^^xsd:string");
        CHECK(printed("\x7F", xsd_string) == "\"\\u007F\"^^xsd:string");
        CHECK(printed("\xC2\x80\xC2\x9F", xsd_string) == "\"\\u0080\\u009F\"^^xsd:string");

        // The guillemets.
        CHECK(printed("\xC2\xABLe Monde\xC2\xBB", xsd_string) == "\"\\u00ABLe Monde\\u00BB\"^^xsd:string");

        // What requires no escaping remains unchanged: a blank, an
        // apostrophe, the characters next to the escaped ranges, and text
        // beyond ASCII.
        CHECK(printed("it's a ~ {b} <c>", xsd_string) == "\"it's a ~ {b} <c>\"^^xsd:string");
        CHECK(printed("\xC2\xA0\xC2\xAA\xC2\xAC\xC2\xBA\xC2\xBC", xsd_string) == "\"\xC2\xA0\xC2\xAA\xC2\xAC\xC2\xBA\xC2\xBC\"^^xsd:string");
        CHECK(printed("Z\xC3\xBCrich \xE6\x9D\xB1\xE4\xBA\xAC \xF0\x9F\x99\x82", lang_string, "de") == "\"Z\xC3\xBCrich \xE6\x9D\xB1\xE4\xBA\xAC \xF0\x9F\x99\x82\"@de");
    }

    SUBCASE("the datatype behind ^^")
    {
        // With one of the three predeclared prefixes, when the IRI allows
        // it, and enclosed in angle brackets otherwise.
        CHECK(printed("x", "http://www.w3.org/1999/02/22-rdf-syntax-ns#XMLLiteral") == "\"x\"^^rdf:XMLLiteral");
        CHECK(printed("x", "http://www.w3.org/2000/01/rdf-schema#Literal") == "\"x\"^^rdfs:Literal");
        CHECK(printed("x", "http://example.org/datatype") == "\"x\"^^<http://example.org/datatype>");
        CHECK(printed("x", "http://www.opengis.net/ont/geosparql#wktLiteral") == "\"x\"^^<http://www.opengis.net/ont/geosparql#wktLiteral>");
        // The portion located behind the namespace is not a
        // local name.
        CHECK(printed("x", xsd + "a/b") == "\"x\"^^<http://www.w3.org/2001/XMLSchema#a/b>");
        CHECK(printed("x", xsd) == "\"x\"^^<http://www.w3.org/2001/XMLSchema#>");
        // "xsd:date" as a text is the IRI having the scheme
        // xsd.
        CHECK(printed("x", "xsd:date") == "\"x\"^^<xsd:date>");

        // A guillemet marks a name within a line that is being rendered,
        // so one inside an IRI is written as its escape: printed as the
        // character, it would be taken away with the marks, and the line
        // would show a different datatype.
        const std::string marked_iri = std::string("http://example.org/a\xC2\xAB") + "b\xC2\xBB";
        CHECK(printed("x", marked_iri) == "\"x\"^^<http://example.org/a\\u00ABb\\u00BB>");
        const auto read = zelph::string::read_literal_reference(printed("x", marked_iri), 0);
        CHECK(read.has_value());
        CHECK(read.value_or(zelph::string::LiteralReference{}).datatype == marked_iri);
    }

    SUBCASE("in every session language")
    {
        const Node value = graph->literal("Berlin", lang_string, "de");
        interactive.process(".lang en");
        CHECK(graph->format(value) == "\"Berlin\"@de");
        interactive.process(".lang wikidata");
        CHECK(graph->format(value) == "\"Berlin\"@de");
        CHECK(graph->format(graph->literal("1", xsd_integer)) == "\"1\"^^xsd:integer");
    }

    SUBCASE("the form reads back as the same three parts")
    {
        // The reader of a rendering is the inverse of the display: the
        // information that `.run-export` writes for a value node is
        // based upon it.
        const std::vector<std::pair<std::string, std::string>> cases = {
            {"plain", xsd_string},
            {"", xsd_string},
            {"a\\b\"c\nd\re\tf", xsd_string},
            {std::string("zero\0inside", 11), xsd_string},
            {"\x01\x1F\x7F\xC2\x80\xC2\x9F\xC2\xAB\xC2\xBB", xsd_string},
            {"Z\xC3\xBCrich \xF0\x9F\x99\x82", "http://example.org/datatype"},
            {"\\u0041 stays six characters", xsd_string},
        };
        for (const auto& [lexical, datatype] : cases)
        {
            CAPTURE(lexical);
            const std::string text = zelph::string::literal_reference(lexical, datatype, "");
            const auto        read = zelph::string::read_literal_reference("x p " + text + " y", 4);
            REQUIRE(read.has_value());
            CHECK(read->lexical == lexical);
            CHECK(read->datatype == datatype);
            CHECK(read->lang.empty());
            CHECK(read->length == text.size());
        }

        const auto tagged = zelph::string::read_literal_reference("\"Berlin\"@de-ch)", 0);
        REQUIRE(tagged.has_value());
        CHECK(tagged->lexical == "Berlin");
        CHECK(tagged->datatype == lang_string);
        CHECK(tagged->lang == "de-ch");
        CHECK(tagged->length == 14);

        // A name enclosed in quotation marks, which a rendering holds as
        // well, is not a literal.
        for (const char* const other : {"\"Le Monde\"", "\"Le Monde\" p o", "\"a\"^^", "\"a\"^^?", "\"a\"@", "\"a\"@ b", "\"a\"^^unknown:b", "\"a\"^^<http://example.org/open", "\"a\\q\"^^xsd:string", "\"a\\u00G0\"^^xsd:string", "\"open^^xsd:string", "plain"})
        {
            CAPTURE(other);
            CHECK_FALSE(zelph::string::read_literal_reference(other, 0).has_value());
        }
    }
}

// The help is where a user of the prompt learns what a command does to a
// value node: that .name refuses one, what a run leaves unwritten for one and
// how it communicates that, and which object represents one in the export of
// derivations. Each of the three texts described blank nodes exclusively.
TEST_CASE("value nodes: the help of .name, .run and .run-export names the value node")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());

    interactive.process(".help .name");
    CHECK(any_output_contains(collector, "A value node, the node of a literal, carries no name: given by its numeric"));

    collector.clear();
    interactive.process(".help .run");
    CHECK(any_output_contains(collector, "A rule does not write a statement whose predicate would be a blank node or"));
    CHECK(any_output_contains(collector, "The pairs of a rule and a value node have a line of their"));
    CHECK(any_output_contains(collector, "node or a value node described next."));

    collector.clear();
    interactive.process(".help .run-export");
    CHECK(any_output_contains(collector, R"json({"literal":{"lexical":"<text>","datatype":"<IRI>","lang":"<tag>"}})json"));
    CHECK(any_output_contains(collector, "null for the tag of a literal that has none."));
}

// Two further commands treat a value node differently because the node map
// has no entry for it: `.list` shows it behind all other nodes, and the load
// factor that `.node-map-load-factor` sets does not concern it. The overview
// has a line of its own for `.list`.
TEST_CASE("value nodes: the help of .list and .node-map-load-factor sets the value nodes apart")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());

    interactive.process(".help .list");
    CHECK(any_output_contains(collector, "The value nodes, the nodes of literals, come last"));

    collector.clear();
    interactive.process(".help");
    CHECK(any_output_contains(collector, "List first N existing nodes (internal order, value nodes last, with details)"));

    collector.clear();
    interactive.process(".help .node-map-load-factor");
    CHECK(any_output_contains(collector, "The node map holds one entry per node, except"));
    CHECK(any_output_contains(collector, "for a value node, the node of a literal, which has none."));
}

// A statement, a list, and a set print a value node inside them just as they
// print any atom. Two things would go wrong without care: a rendering
// containing a blank is interpreted as a nested statement and enclosed in
// parentheses, and a list whose single element holds no blank is read back
// as a list of characters.
TEST_CASE("value nodes: statements, lists and sets print a value node as one term")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    interactive.process(def_literal("motto", "Tor zur Welt", lang_string, "de"));
    interactive.process(def_literal("date", "1952-03-11", xsd + "date"));
    interactive.process(def_literal("point", "Point(9.99 53.55)", "http://www.opengis.net/ont/geosparql#wktLiteral"));

    SUBCASE("as an object and as a subject, with blanks in its lexical form")
    {
        CHECK(echo_of(collector, interactive, "hamburg motto ,motto") == "hamburg motto \"Tor zur Welt\"@de");
        CHECK(echo_of(collector, interactive, ",motto means gate") == "\"Tor zur Welt\"@de means gate");
        CHECK(echo_of(collector, interactive, "hamburg at ,point ,date") == "hamburg at \"1952-03-11\"^^xsd:date \"Point(9.99 53.55)\"^^<http://www.opengis.net/ont/geosparql#wktLiteral>");
    }

    SUBCASE("as the subject and the object of one statement, behind the prefix of a self-fact")
    {
        CHECK(echo_of(collector, interactive, ",date marks ,date") == ":marks \"1952-03-11\"^^xsd:date");
        CHECK(echo_of(collector, interactive, ",motto says ,motto") == ":says \"Tor zur Welt\"@de");
    }

    SUBCASE("within a nested statement")
    {
        CHECK(echo_of(collector, interactive, "guide says (hamburg motto ,motto)") == "guide says (hamburg motto \"Tor zur Welt\"@de)");
    }

    SUBCASE("under a focus the line echoes nothing, as with a name and with a blank node")
    {
        // Focusing on a name passes the name onward, which is not a
        // node, and the line prints nothing. A value node carries no
        // name and is forwarded as the node itself, just as a blank node
        // is: if taken as the node of the statement, it would be printed
        // and claimed.
        CHECK(echo_of(collector, interactive, "x says *foo").empty());
        CHECK(echo_of(collector, interactive, "x says *,motto").empty());

        // The statement is written all the same.
        collector.clear();
        interactive.process("x says Z");
        CHECK(answers_contain(collector, "x says foo"));
        CHECK(answers_contain(collector, "x says \"Tor zur Welt\"@de"));

        // Nor is a line containing a variable adjacent to such a focus
        // evaluated as a query.
        collector.clear();
        interactive.process("X says *,motto");
        CHECK(collect_answers(collector).empty());
    }

    SUBCASE("as the element of a list")
    {
        CHECK(echo_of(collector, interactive, "x r < ,motto a ,date >") == "x r <\"Tor zur Welt\"@de a \"1952-03-11\"^^xsd:date>");
        // The sole element lacking a blank: with a space within the
        // brackets, so that it is not a list of characters.
        CHECK(echo_of(collector, interactive, "x r < ,date >") == "x r < \"1952-03-11\"^^xsd:date >");
        // A datatype appears inside angle brackets at the end of
        // the list.
        CHECK(echo_of(collector, interactive, "x r < a ,point >") == "x r < a \"Point(9.99 53.55)\"^^<http://www.opengis.net/ont/geosparql#wktLiteral> >");
    }

    SUBCASE("as the member of a set and of a collection")
    {
        CHECK(echo_of(collector, interactive, "x r { ,motto }") == "x r {\"Tor zur Welt\"@de}");
        CHECK(echo_of(collector, interactive, "x r @{ ,motto ,date }").find("\"Tor zur Welt\"@de") != std::string::npos);
        CHECK(last_out_text(collector).find("(\"Tor zur Welt\"@de)") == std::string::npos);
    }

    SUBCASE("by its class, before a name or a class it is an instance of is asked")
    {
        // An unnamed subject of a `~` statement appears as the class of
        // which it is an instance. A value node does not qualify as an
        // unnamed node.
        CHECK(echo_of(collector, interactive, ",date ~ day") == "\"1952-03-11\"^^xsd:date ~ day");
        CHECK(answer_of(collector, interactive, "X ~ day") == "\"1952-03-11\"^^xsd:date ~ day");
    }

    SUBCASE("a name spelled like the literal is another node and prints as a name")
    {
        interactive.process(R"(x named "\"1952-03-11\"^^xsd:date")");
        interactive.process("x dated ,date");
        CHECK(answer_of(collector, interactive, "x named N") == R"(x named "\"1952-03-11\"^^xsd:date")");
        CHECK(answer_of(collector, interactive, "x dated N") == "x dated \"1952-03-11\"^^xsd:date");
        CHECK(interactive.graph()->literal_count() == 3);
    }
}

// A printed line goes through a step that turns the marks around each name
// into quotes wherever the name needs them. This stage bypasses any quoted
// text it meets outside the marks, and must skip the entire thing: ended at
// the first quote within a literal, the rest of the line kept its marks.
TEST_CASE("value nodes: a literal that holds a quote leaves the names behind it on the line as they print")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    interactive.process(R"js(%(def q (zelph/literal "say \"hi\" and \\" "http://www.w3.org/2001/XMLSchema#string")))js");

    CHECK(echo_of(collector, interactive, ",q before name \"two words\"") == R"("say \"hi\" and \\"^^xsd:string before name "two words")");
    CHECK(echo_of(collector, interactive, "(first p ,q) said-by \"two words\"") == R"((first p "say \"hi\" and \\"^^xsd:string) said-by "two words")");
    CHECK(answer_of(collector, interactive, "(first p A) said-by B") == R"((first p "say \"hi\" and \\"^^xsd:string) said-by "two words")");

    SUBCASE("a lexical form that ends with a quote or with a backslash")
    {
        // The closing quote of the text appears after an escaped quote,
        // or after an escaped backslash, which itself escapes nothing.
        interactive.process(R"js(%(def ends-with-quote (zelph/literal "a\"" "http://www.w3.org/2001/XMLSchema#string")))js");
        interactive.process(R"js(%(def ends-with-backslash (zelph/literal "a\\" "http://www.w3.org/2001/XMLSchema#string")))js");
        CHECK(echo_of(collector, interactive, ",ends-with-quote p \"two words\"") == R"("a\""^^xsd:string p "two words")");
        CHECK(echo_of(collector, interactive, ",ends-with-backslash p \"two words\"") == R"("a\\"^^xsd:string p "two words")");
    }

    SUBCASE("the same holds for a name with a guillemet and a quote, which is written in quotes at once")
    {
        // The identifier marks consist of the two guillemets, so a
        // name that holds one is not marked but written in quotes,
        // with its own quote escaped. The name behind it lost its
        // quotes as well.
        const std::string line = "\"\xC2\xAB"
                                 "a\\\"b\xC2\xBB\" p \"two words\"";
        CHECK(echo_of(collector, interactive, line) == line);
    }
}

// --- Janet -----------------------------------------------------------------------

// zelph/literal and zelph/literal-parts serve as the means by which a script
// reaches a value node while no notation writes one.
TEST_CASE("value nodes: zelph/literal finds or creates a value node, and zelph/literal-parts reads it")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    auto* const                 graph = interactive.graph();

    interactive.process(def_literal("date", "1952-03-11", xsd + "date"));
    interactive.process(def_literal("berlin", "Berlin", lang_string, "DE"));

    CHECK(janet_value(collector, interactive, "(zelph/node-kind date)") == ":literal");
    CHECK(janet_value(collector, interactive, "(= date (zelph/literal \"1952-03-11\" \"" + xsd + "date\"))") == "true");
    CHECK(janet_value(collector, interactive, "(= date (zelph/literal \"1952-03-11\" \"" + xsd + "date\" nil))") == "true");
    CHECK(janet_value(collector, interactive, "(= berlin (zelph/literal \"Berlin\" \"" + lang_string + "\" \"de\"))") == "true");
    CHECK(graph->literal_count() == 2);
    CHECK(graph->find_literal("1952-03-11", xsd + "date") != 0);

    SUBCASE("a prefix in the datatype is not expanded")
    {
        // The datatype is the text of an IRI, and "xsd:date" is an
        // absolute IRI of its own, with the scheme xsd: expanded, it
        // would become the node of a different literal.
        interactive.process("%(def short (zelph/literal \"x\" \"xsd:date\"))");
        interactive.process("%(def full (zelph/literal \"x\" \"" + xsd + "date\"))");
        const Node short_node = graph->find_literal("x", "xsd:date");
        const Node full_node  = graph->find_literal("x", xsd + "date");
        CHECK(short_node != 0);
        CHECK(full_node != 0);
        CHECK(short_node != full_node);
        CHECK(janet_value(collector, interactive, "((zelph/literal-parts short) :datatype)") == "\"xsd:date\"");
        CHECK(graph->format(short_node) == "\"x\"^^<xsd:date>");
        CHECK(graph->format(full_node) == "\"x\"^^xsd:date");
    }

    SUBCASE("the parts are a struct of the lexical form, the datatype IRI and the tag")
    {
        CHECK(janet_value(collector, interactive, "(struct? (zelph/literal-parts date))") == "true");
        CHECK(janet_value(collector, interactive, "((zelph/literal-parts date) :lexical)") == "\"1952-03-11\"");
        CHECK(janet_value(collector, interactive, "((zelph/literal-parts date) :datatype)") == "\"" + xsd + "date\"");
        CHECK(janet_value(collector, interactive, "((zelph/literal-parts date) :lang)") == "nil");
        CHECK(janet_value(collector, interactive, "(length (zelph/literal-parts date))") == "2");

        CHECK(janet_value(collector, interactive, "((zelph/literal-parts berlin) :lexical)") == "\"Berlin\"");
        CHECK(janet_value(collector, interactive, "((zelph/literal-parts berlin) :datatype)") == "\"" + lang_string + "\"");
        CHECK(janet_value(collector, interactive, "((zelph/literal-parts berlin) :lang)") == "\"de\"");
    }

    SUBCASE("the parts give the node again")
    {
        CHECK(janet_value(collector, interactive, "(do (def p (zelph/literal-parts berlin)) (= berlin (zelph/literal (p :lexical) (p :datatype) (p :lang))))") == "true");
        CHECK(janet_value(collector, interactive, "(do (def p (zelph/literal-parts date)) (= date (zelph/literal (p :lexical) (p :datatype) (p :lang))))") == "true");
    }

    SUBCASE("nil for a node that is no value node")
    {
        CHECK(janet_value(collector, interactive, "(zelph/literal-parts (zelph/resolve \"adams\"))") == "nil");
        CHECK(janet_value(collector, interactive, "(zelph/literal-parts (zelph/blank \"http://example.org/doc\" \"b0\"))") == "nil");
        CHECK(janet_value(collector, interactive, "(zelph/literal-parts \"adams\")") == "nil");
    }

    SUBCASE("a value node is printed as its literal where Janet shows a node")
    {
        CHECK(janet_value(collector, interactive, "date") == "<zelph/node \"1952-03-11\"^^xsd:date>");
    }

    SUBCASE("a content that is no literal is an error")
    {
        CHECK_THROWS_WITH(interactive.process("%(zelph/literal \"v\" \"string\")"), doctest::Contains("The datatype of a literal is an absolute IRI"));
        CHECK_THROWS_WITH(interactive.process("%(zelph/literal \"v\" \"" + xsd_string + "\" \"de\")"), doctest::Contains("only a language-tagged string carries a tag"));
        CHECK(graph->literal_count() == 2);
    }
}

// --- the life of a value node ----------------------------------------------------

// That a value has been read is kept by the statements that hold its node. A
// value node that no statement holds goes with `.cleanup`, just as every
// node without facts does, and its text must depart from the store alongside
// it: if left behind, the content would still find an id that no longer
// corresponds to a node.
TEST_CASE("value nodes: .cleanup removes a value node that no statement holds, and the store forgets it")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    auto* const                 graph = interactive.graph();

    const Node held   = graph->literal("held", xsd_string);
    const Node unheld = graph->literal("unheld", xsd_string);
    graph->fact(graph->node("x"), graph->node("p"), {held});

    // A statement holds a value node as its subject too, and no other
    // statement refers to this one.
    const Node subject = graph->literal("subject", xsd_string);
    graph->fact(subject, graph->node("p"), {graph->node("x")});
    CHECK(graph->literal_count() == 3);
    const Node nodes = graph->count();

    interactive.process(".cleanup");

    CHECK(graph->exists(held));
    CHECK(parts_of(graph, held).lexical == "held");
    CHECK(graph->exists(subject));
    CHECK(parts_of(graph, subject).lexical == "subject");
    CHECK(graph->find_literal("subject", xsd_string) == subject);
    CHECK_FALSE(graph->exists(unheld));
    CHECK_FALSE(graph->literal_parts(unheld).has_value());
    CHECK(graph->find_literal("unheld", xsd_string) == 0);
    CHECK(graph->literal_count() == 2);
    // The removed value node is the only node without facts, and the graph
    // no longer counts it.
    CHECK(graph->count() == nodes - 1);

    SUBCASE("the same content gets a new node, and no sequence number is given twice")
    {
        const Node again = graph->literal("unheld", xsd_string);
        CHECK(again != unheld);
        CHECK(again == (value_class | 3));
        CHECK(graph->exists(again));
        CHECK_FALSE(graph->exists(unheld));
        CHECK(parts_of(graph, again).lexical == "unheld");
        CHECK(graph->literal_count() == 3);
        CHECK(graph->count() == nodes);
    }

    SUBCASE("an id whose text is gone prints as a form that is no literal")
    {
        // A program might still hold the id. It belongs to the class of
        // value nodes, thus it prints as one whose text the graph does
        // not hold, and never as the unnamed node it is not. The form
        // writes the two question marks of an unnamed node where the
        // lexical form and the datatype would stand.
        CHECK(graph->format(unheld) == zelph::string::textless_literal_reference());
        CHECK(graph->format(unheld) == "\"??\"^^??");
        CHECK_FALSE(zelph::string::read_literal_reference(graph->format(unheld), 0).has_value());
    }
}

// A cluster records every node that is created during its active period,
// and a drop takes those nodes away. A value node generated within a
// cluster is one such node.
TEST_CASE("value nodes: the drop of a cluster takes the value nodes created in it")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    auto* const                 graph = interactive.graph();

    const Node before = graph->literal("before", xsd_string);
    interactive.process(".cluster trial");
    interactive.process(def_literal("inside", "inside", xsd_string));
    interactive.process("x p ,inside");
    const Node inside = graph->find_literal("inside", xsd_string);
    REQUIRE(inside != 0);
    CHECK(graph->literal_count() == 2);

    interactive.process(".cluster-drop trial");

    CHECK_FALSE(graph->exists(inside));
    CHECK(graph->find_literal("inside", xsd_string) == 0);
    CHECK(graph->exists(before));
    CHECK(graph->find_literal("before", xsd_string) == before);
    CHECK(graph->literal_count() == 1);
}

// --- saving and loading ----------------------------------------------------------

// A .bin stores the nodes and their statements, but not yet the value
// store. When written from a network containing value nodes, the file would
// hold statements about nodes whose texts have disappeared, and nothing
// would indicate that. Every save therefore refuses such a network, before
// modifying the target.
TEST_CASE("value nodes: a network with a value node is refused by every save")
{
    const fs::path target = fs::temp_directory_path() / "zelph_value_nodes_refused.bin";
    fs::remove(target);

    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    auto* const                 graph = interactive.graph();
    interactive.process("a p b");
    interactive.process(def_literal("v", "v", xsd_string));
    interactive.process("a q ,v");

    const std::string refusal = "Refused to save to '" + target.string() + "': the network holds 1 value node (literals), and a .bin does not store the lexical forms, datatypes and language tags of value nodes yet.";

    SUBCASE(".save")
    {
        CHECK_THROWS_WITH(interactive.process(".save " + target.string()), doctest::Contains(refusal.c_str()));
        CHECK_FALSE(fs::exists(target));
    }

    SUBCASE(".save-predicates, also for a predicate whose statements hold no value node")
    {
        CHECK_THROWS_WITH(interactive.process(".save-predicates " + target.string() + " p"), doctest::Contains(refusal.c_str()));
        CHECK_FALSE(fs::exists(target));
    }

    SUBCASE("zelph/save")
    {
        CHECK_THROWS_WITH(interactive.process("%(zelph/save \"" + target.generic_string() + "\")"), doctest::Contains("the network holds 1 value node (literals)"));
        CHECK_FALSE(fs::exists(target));
    }

    SUBCASE("a file that is there keeps its content, whichever save is refused")
    {
        // The refusal occurs before the target is opened for
        // writing, an action that would otherwise empty it.
        for (const std::string& line : {".save " + target.string(), ".save-predicates " + target.string() + " p", "%(zelph/save \"" + target.generic_string() + "\")"})
        {
            CAPTURE(line);
            std::ofstream(target, std::ios::binary) << "an earlier network";
            CHECK_THROWS_WITH(interactive.process(line), doctest::Contains("value node"));
            CHECK(read_file(target) == "an earlier network");
        }
        fs::remove(target);
    }

    SUBCASE("the count names every value node, also one that no statement holds")
    {
        graph->literal("second", xsd_integer);
        CHECK_THROWS_WITH(interactive.process(".save " + target.string()), doctest::Contains("the network holds 2 value nodes (literals)"));
    }
}

// The refusal pertains to the network as it stands at the time of saving, and
// not to what the session accomplished prior: once the last value node has
// disappeared, the network holds nothing that a file would lose.
TEST_CASE("value nodes: a network that holds no value node any more is saved as before")
{
    const fs::path target = fs::temp_directory_path() / "zelph_value_nodes_saved.bin";
    fs::remove(target);

    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    auto* const                 graph = interactive.graph();
    interactive.process("a p b");

    // A cluster records what is created during its active phase, and its
    // drop takes the value node and the statement that holds it away
    // again.
    interactive.process(".cluster trial");
    interactive.process(def_literal("v", "v", xsd_string));
    interactive.process("a q ,v");
    CHECK_THROWS_WITH(interactive.process(".save " + target.string()), doctest::Contains("Refused to save"));
    CHECK_FALSE(fs::exists(target));

    interactive.process(".cluster-drop trial");
    REQUIRE(graph->literal_count() == 0);
    CHECK_NOTHROW(interactive.process(".save " + target.string()));
    REQUIRE(fs::exists(target));

    interactive.process(".load " + target.string());
    fs::remove(target);
    CHECK(answer_of(collector, interactive, "a p X") == "a p b");
}

// A load replaces the graph. The value nodes of the session are not included
// among the nodes in the file, so the store must be cleared alongside the
// graph: if kept, it would answer a content with the id of a node that the
// loaded network does not hold, or that it holds in a different form.
TEST_CASE("value nodes: a load forgets the value nodes of the session")
{
    const fs::path file = fs::temp_directory_path() / "zelph_value_nodes_load.bin";
    fs::remove(file);

    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    auto* const                 graph = interactive.graph();
    interactive.process("a p b");
    interactive.process(".save " + file.string());
    const Node nodes = graph->count();

    // The store learns rdf:langString as its first datatype, and
    // registers the tags en and de in that order.
    const Node first  = graph->literal("first", lang_string, "en");
    const Node second = graph->literal("second", lang_string, "de");
    const Node third  = graph->literal("third", xsd_string);
    graph->fact(graph->node("a"), graph->node("q"), {first});
    CHECK(graph->literal_count() == 3);

    interactive.process(".load " + file.string());
    fs::remove(file);

    CHECK(graph->literal_count() == 0);
    CHECK_FALSE(graph->exists(first));
    CHECK_FALSE(graph->exists(second));
    CHECK_FALSE(graph->exists(third));
    CHECK(graph->find_literal("first", lang_string, "en") == 0);
    CHECK(graph->find_literal("second", lang_string, "de") == 0);
    CHECK(graph->find_literal("third", xsd_string) == 0);
    CHECK_FALSE(graph->literal_parts(first).has_value());
    CHECK(answer_of(collector, interactive, "a p X") == "a p b");
    CHECK(graph->count() == nodes);

    SUBCASE("the loaded network numbers its value nodes from the start, in tables of its own")
    {
        // The literals arrive in a different order than before the load,
        // and behind two datatypes and a tag that the store had not seen: a
        // store that kept a part of its tables, or of the lookup into
        // them, then gives one literal the datatype or the tag of another,
        // which the comparisons below show.
        const Node one     = graph->literal("one", "http://example.org/first");
        const Node two     = graph->literal("two", "http://example.org/second");
        const Node french  = graph->literal("autre", lang_string, "fr");
        const Node plain   = graph->literal("other", xsd_string);
        const Node english = graph->literal("another", lang_string, "en");
        CHECK(one == value_class);
        CHECK(two == (value_class | 1));
        CHECK(french == (value_class | 2));
        CHECK(plain == (value_class | 3));
        CHECK(english == (value_class | 4));
        CHECK(graph->literal_count() == 5);
        CHECK(graph->count() == nodes + 5);

        CHECK(parts_of(graph, one).datatype == "http://example.org/first");
        CHECK(parts_of(graph, one).lang.empty());
        CHECK(parts_of(graph, two).datatype == "http://example.org/second");
        CHECK(parts_of(graph, french).datatype == lang_string);
        CHECK(parts_of(graph, french).lang == "fr");
        CHECK(parts_of(graph, plain).lexical == "other");
        CHECK(parts_of(graph, plain).datatype == xsd_string);
        CHECK(parts_of(graph, plain).lang.empty());
        CHECK(parts_of(graph, english).datatype == lang_string);
        CHECK(parts_of(graph, english).lang == "en");

        CHECK(graph->find_literal("one", "http://example.org/first") == one);
        CHECK(graph->find_literal("autre", lang_string, "fr") == french);
        CHECK(graph->find_literal("other", xsd_string) == plain);
        CHECK(graph->find_literal("another", lang_string, "en") == english);
    }
}

// No file of this engine holds a value node: every save refuses a network
// that holds one. A file whose adjacency holds an id of that class comes
// from another writer, such as an engine that stores the value section,
// whose statements over value nodes stand in the adjacency sections as all
// statements do (rdf-spec/storage.md). The node map takes no value node
// from such a file: the load is refused at the first entry of one. The test
// writes the file from a saved network, with the id of a named node replaced
// by one of the class. Such a node has an entry on both sides, and each side
// refuses it by itself: a complete load meets it on the left side, which it
// reads first, and only a load that leaves this side out meets it on the
// right.
TEST_CASE("value nodes: a load refuses a file whose adjacency holds a value node")
{
    const fs::path saved   = fs::temp_directory_path() / "zelph_value_nodes_saved_for_rewrite.bin";
    const fs::path written = fs::temp_directory_path() / "zelph_value_nodes_in_adjacency.bin";
    fs::remove(saved);
    fs::remove(written);

    constexpr Node value = value_class | 5;
    {
        zelph::io::OutputCollector  collector;
        zelph::console::Interactive interactive(collector.sink());
        interactive.process("a p b");
        interactive.process(".save " + saved.string());
        const Node b = interactive.graph()->get_node("b");
        REQUIRE(b != 0);
        rewrite_adjacency(saved, written, [b](const Node id)
                          { return id == b ? value : id; });
    }
    fs::remove(saved);

    std::string load;
    SUBCASE("on the left side")
    {
        load = ".load " + written.string();
    }
    SUBCASE("on the right side")
    {
        load = ".load-partial " + written.string() + " left=none";
    }

    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    auto* const                 graph = interactive.graph();
    interactive.process("c q d");
    CHECK_THROWS_WITH(interactive.process(load),
                      doctest::Contains("The file holds node " + std::to_string(value) + ", whose id is of the class of value nodes (literals): this engine stores no value node in a .bin and reads none from one. "
                                                                                         "The previous network was already discarded -- use .new to start over"));
    fs::remove(written);

    // The chunks are read once the network of the session is gone, so the
    // refusal comes too late to keep it, as the message says.
    CHECK(graph->get_node("c") == 0);
    CHECK_FALSE(graph->exists(value));
    CHECK(graph->literal_count() == 0);
}

// --- threads ---------------------------------------------------------------------

// A reader creates its values from threads of its own, just as the Wikidata
// importer creates its names. Two threads that request the same new literal
// simultaneously must receive a single node, otherwise the same value would
// be represented as two nodes and a rule joining on it would miss half of
// its statements.
TEST_CASE("value nodes: threads that find and create literals at once get one node per content")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    auto* const                 graph = interactive.graph();

    // The engine's thread brings the module rdf, much as a host does before
    // its threads map IRIs.
    graph->iri("http://example.org/first");

    constexpr std::size_t threads  = 8;
    constexpr std::size_t contents = 20000;

    const auto content = [&](const std::size_t i) -> std::tuple<std::string, std::string, std::string>
    {
        // Every third literal bears a tag, and the casing of these
        // tags differs.
        if (i % 3 == 0) return {"text " + std::to_string(i / 7), lang_string, i % 2 == 0 ? "de" : "DE"};
        return {std::to_string(i / 5), i % 3 == 1 ? xsd_integer : xsd_string, ""};
    };

    std::vector<std::vector<Node>> seen(threads, std::vector<Node>(contents, 0));
    std::atomic<std::size_t>       failures{0};
    StartedThreads                 pool;
    for (std::size_t t = 0; t < threads; ++t)
        pool.threads.emplace_back([&, t]
                                  {
            while (!pool.go.load(std::memory_order_acquire))
                std::this_thread::yield();
            try
            {
                // Each thread walks the contents from a different
                // origin, ensuring that every content is new to one
                // thread and known to another.
                for (std::size_t n = 0; n < contents; ++n)
                {
                    const std::size_t i = (n + t * (contents / threads)) % contents;
                    const auto [lexical, datatype, lang] = content(i);
                    seen[t][i] = graph->literal(lexical, datatype, lang);
                }
            }
            catch (...)
            {
                failures.fetch_add(1);
            } });
    pool.run();

    REQUIRE(failures.load() == 0);

    // One node per content, identical across all threads, and distinct
    // for every other content.
    std::set<Node>                                              nodes;
    std::set<std::tuple<std::string, std::string, std::string>> distinct;
    for (std::size_t i = 0; i < contents; ++i)
    {
        auto [lexical, datatype, lang] = content(i);
        std::transform(lang.begin(), lang.end(), lang.begin(), [](const unsigned char c)
                       { return static_cast<char>(std::tolower(c)); });
        distinct.emplace(lexical, datatype, lang);
        nodes.insert(seen[0][i]);
        for (std::size_t t = 1; t < threads; ++t)
            if (seen[t][i] != seen[0][i]) failures.fetch_add(1);

        const auto parts = graph->literal_parts(seen[0][i]);
        if (!parts || parts->lexical != lexical || parts->datatype != datatype || parts->lang != lang) failures.fetch_add(1);
    }
    CHECK(failures.load() == 0);
    CHECK(nodes.size() == distinct.size());
    CHECK(graph->literal_count() == distinct.size());

    // Each node resides within the graph, and the sequence numbers
    // are the initial ones lacking any gap.
    Node highest = 0;
    for (const Node node : nodes)
    {
        if (!graph->exists(node)) failures.fetch_add(1);
        highest = (std::max)(highest, node);
    }
    CHECK(failures.load() == 0);
    CHECK(highest == (value_class | (distinct.size() - 1)));
}

// --- the value store -------------------------------------------------------------

// The value node's record occupies 16 bytes, and its widths bound what the
// store holds: a lexical form under 2^32 bytes, 2^48 bytes of text, 2^24
// datatypes, and an equal number of tags. A literal beyond a bound is
// refused with a message, as a silent wrap of an index would give it the
// text or datatype of a different value.
TEST_CASE("value store: the bounds are those of the record's widths")
{
    const ValueStore::Limits limits;
    CHECK(limits.lexical_bytes == 0xFFFFFFFFull);
    CHECK(limits.text_bytes == (std::uint64_t{1} << 48));
    CHECK(limits.datatypes == (std::uint32_t{1} << 24));
    CHECK(limits.tags == (std::uint32_t{1} << 24));
}

// The refusals are reached with a store with reduced bounds, which is the
// store as it exists with different numbers: filling one to 2^24 datatypes
// or to a lexical form of four gigabytes is not a test that a suite can run.
TEST_CASE("value store: a literal beyond a bound is refused, and the store stays as it was")
{
    ValueStore::Limits limits;
    limits.lexical_bytes = 8;
    limits.text_bytes    = 20;
    limits.datatypes     = 2;
    limits.tags          = 2;
    ValueStore store(limits);

    const std::string a   = "http://example.org/a";
    const std::string b   = "http://example.org/b";
    const std::string c   = "http://example.org/c";
    const std::string tag = std::string(ValueStore::lang_string);

    const Node first = store.add("12345678", a, "");
    CHECK(first == ValueStore::id_class);
    CHECK(store.size() == 1);

    // What the store holds besides `first` after a subcase has
    // completed.
    std::size_t   further_values = 0;
    std::uint64_t further_bytes  = 0;

    SUBCASE("a lexical form longer than the bound")
    {
        CHECK_THROWS_WITH_AS(store.add("123456789", a, ""), doctest::Contains("a lexical form of 9 bytes is longer than the 8 bytes"), std::length_error);
    }

    SUBCASE("more text than the store has room for")
    {
        store.add("abcdefgh", a, "");
        CHECK(store.text_bytes() == 16);
        CHECK_THROWS_WITH_AS(store.add("ijklm", a, ""), doctest::Contains("the value store holds 16 bytes of lexical forms, and 5 more would pass the 20 bytes"), std::length_error);
        CHECK(store.text_bytes() == 16);
        // What still fits is taken, to the last byte.
        CHECK_NOTHROW(store.add("ijkl", a, ""));
        CHECK(store.text_bytes() == 20);
        // And a form lacking any byte following that point.
        CHECK_NOTHROW(store.add("", a, ""));
        further_values = 3;
        further_bytes  = 12;
    }

    SUBCASE("a datatype beyond the bound")
    {
        store.add("x", b, "");
        CHECK_THROWS_WITH_AS(store.add("x", c, ""), doctest::Contains("the value store holds 2 datatypes and has room for no further one: <http://example.org/c>"), std::length_error);
        CHECK(store.find("x", c, "") == 0);
        // A datatype known to the store takes further
        // values.
        CHECK_NOTHROW(store.add("y", b, ""));
        further_values = 2;
        further_bytes  = 2;
    }

    SUBCASE("a tag beyond the bound")
    {
        store.add("x", tag, "de");
        store.add("x", tag, "en");
        CHECK_THROWS_WITH_AS(store.add("x", tag, "fr"), doctest::Contains("the value store holds 2 language tags and has room for no further one: fr"), std::length_error);
        CHECK(store.find("x", tag, "fr") == 0);
        CHECK_NOTHROW(store.add("y", tag, "en"));
        further_values = 3;
        further_bytes  = 3;
    }

    // A refusal entered nothing: the store holds what was accepted, and the
    // next value takes the sequence number immediately following the
    // accepted ones.
    CHECK(store.size() == 1 + further_values);
    CHECK(store.text_bytes() == 8 + further_bytes);
    CHECK(store.next_id() == (ValueStore::id_class | (1 + further_values)));
    CHECK(store.find("12345678", a, "") == first);
}

// A load empties the store, and a cleared store is a new one: it regains
// its whole room and restarts numbering its values from the start. A
// table, a byte count, or a record that stayed behind would be taken from
// the room of the loaded network, which is visible at the bounds and
// nowhere else.
TEST_CASE("value store: an emptied store has its whole room again")
{
    ValueStore::Limits limits;
    limits.lexical_bytes = 8;
    limits.text_bytes    = 16;
    limits.datatypes     = 2;
    limits.tags          = 2;
    ValueStore store(limits);

    const std::string a      = "http://example.org/a";
    const std::string b      = "http://example.org/b";
    const std::string tagged = std::string(ValueStore::lang_string);

    // Filled to each bound: two datatypes, two tags, sixteen bytes.
    store.add("12345678", tagged, "de");
    store.add("1234", tagged, "en");
    store.add("abcd", a, "");
    CHECK(store.text_bytes() == 16);
    CHECK_THROWS_AS(store.add("", b, ""), std::length_error);

    store.clear();
    CHECK(store.size() == 0);
    CHECK(store.text_bytes() == 0);
    CHECK(store.next_id() == ValueStore::id_class);
    CHECK(store.find("abcd", a, "") == 0);

    // Another datatype and other tags than before, to the same bounds.
    CHECK_NOTHROW(store.add("12345678", tagged, "fr"));
    CHECK_NOTHROW(store.add("1234", tagged, "it"));
    CHECK_NOTHROW(store.add("abcd", b, ""));
    CHECK(store.size() == 3);
    CHECK(store.text_bytes() == 16);

    ValueStore::Parts parts;
    CHECK(store.parts(ValueStore::id_class | 1, parts));
    CHECK(parts.lexical == "1234");
    CHECK(parts.datatype == tagged);
    CHECK(parts.tag == "it");
}

// The store names a tag by an index only for a language-tagged string. A tag
// entered for a different datatype, or omitted for that one, would give a
// record that reads back as a different literal than the one originally
// entered.
TEST_CASE("value store: a tag goes with the datatype of a language-tagged string and with no other")
{
    ValueStore        store;
    const std::string tagged = std::string(ValueStore::lang_string);

    CHECK_THROWS_AS(store.add("x", tagged, ""), std::invalid_argument);
    CHECK_THROWS_AS(store.add("x", "http://example.org/a", "de"), std::invalid_argument);
    CHECK(store.size() == 0);

    const Node de = store.add("x", tagged, "de");
    const Node en = store.add("x", tagged, "en");
    const Node a  = store.add("x", "http://example.org/a", "");
    CHECK(store.find("x", tagged, "de") == de);
    CHECK(store.find("x", tagged, "en") == en);
    CHECK(store.find("x", "http://example.org/a", "") == a);

    // A search using a tag that is incompatible with the datatype finds
    // nothing.
    CHECK(store.find("x", tagged, "") == 0);
    CHECK(store.find("x", "http://example.org/a", "de") == 0);
    CHECK(store.find("x", tagged, "fr") == 0);

    ValueStore::Parts parts;
    REQUIRE(store.parts(de, parts));
    CHECK(parts.tag == "de");
    REQUIRE(store.parts(a, parts));
    CHECK(parts.tag.empty());
    CHECK(parts.datatype == "http://example.org/a");
}

// The texts are positioned consecutively within 64 KiB blocks, and a single
// text might extend across the boundary between two blocks or occupy
// multiple blocks. The index computes hashes and performs comparisons on
// such a text in segments, and an error in this process would make a
// literal unfindable or cause it to be mistaken for another one.
TEST_CASE("value store: a text across the border of two blocks is found and read like any other")
{
    constexpr std::size_t block = 65536;
    ValueStore            store;
    const std::string     type = "http://example.org/a";

    // The first block is filled with 65530 bytes, leaving six bytes
    // before its end.
    const std::string filler(block - 6, 'f');
    const Node        first = store.add(filler, type, "");

    // Twelve bytes: six located in the first block and six
    // situated in the second.
    const Node across = store.add("abcdefGHIJKL", type, "");
    // The same length with a different second half, and with a distinct
    // first half.
    const Node other_tail = store.add("abcdefGHIJKx", type, "");
    const Node other_head = store.add("xbcdefGHIJKL", type, "");
    CHECK(std::set<Node>{first, across, other_tail, other_head}.size() == 4);

    CHECK(store.find("abcdefGHIJKL", type, "") == across);
    CHECK(store.find("abcdefGHIJKx", type, "") == other_tail);
    CHECK(store.find("xbcdefGHIJKL", type, "") == other_head);
    CHECK(store.find("abcdefGHIJK", type, "") == 0);
    CHECK(store.find(filler, type, "") == first);

    ValueStore::Parts parts;
    REQUIRE(store.parts(across, parts));
    CHECK(parts.lexical == "abcdefGHIJKL");
    REQUIRE(store.parts(first, parts));
    CHECK(parts.lexical == filler);

    SUBCASE("a text longer than a block")
    {
        std::string large(3 * block + 17, 'x');
        for (std::size_t i = 0; i < large.size(); i += 4099)
            large[i] = static_cast<char>('a' + i % 26);
        const Node node = store.add(large, type, "");
        CHECK(store.find(large, type, "") == node);
        REQUIRE(store.parts(node, parts));
        CHECK(parts.lexical == large);

        // One that differs in its final byte, beyond the last
        // border.
        std::string differs = large;
        differs.back()      = 'y';
        CHECK(store.find(differs, type, "") == 0);
        CHECK(store.add(differs, type, "") != node);
    }

    SUBCASE("the index grows past its first bucket array with such texts in it")
    {
        // An expansion of the index hashes every entry again, the text
        // across the border among them.
        for (int i = 0; i < 5000; ++i)
            store.add("value " + std::to_string(i), type, "");
        CHECK(store.find("abcdefGHIJKL", type, "") == across);
        CHECK(store.find(filler, type, "") == first);
        CHECK(store.find("value 4999", type, "") != 0);
        CHECK(store.size() == 5004);
    }

    SUBCASE("a removed value leaves the others where they are")
    {
        // The index moves its final entry to the place of the departing
        // one, and hashes it for that location.
        store.erase(across);
        CHECK(store.find("abcdefGHIJKL", type, "") == 0);
        CHECK_FALSE(store.holds(across));
        CHECK(store.find("abcdefGHIJKx", type, "") == other_tail);
        CHECK(store.find("xbcdefGHIJKL", type, "") == other_head);
        CHECK(store.find(filler, type, "") == first);
        CHECK(store.size() == 3);

        // Removing it again, and removing an id that the store never
        // gave.
        store.erase(across);
        store.erase(ValueStore::id_class | 99);
        CHECK(store.size() == 3);
    }
}
