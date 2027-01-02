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
#include "network/serialization_layout.hpp"
#include "network/value_store.hpp"
#include "string/iri.hpp"
#include "string/node_to_string.hpp"
#include "test_helpers.hpp"
#include "wikidata_dump.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <map>
#include <random>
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

namespace zelph::test
{
    // Binary files from older_networks/*.bin, compiled into this
    // executable by embed_files.cmake.
    const std::map<std::string, std::vector<unsigned char>>& older_networks();
}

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

// The node map receives its entries on four paths, and none of them adds one
// for a value node, whose two sides stand in the array: literal() gives a
// value node its entry there, and load_left and load_right put the side of a
// value node that a file holds there as well. create_entry takes the id it
// is given and refuses the class of value nodes. The fourth path,
// insert_fact_single_object_trusted, adds the node of the statement it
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

// A slice and a view hold a few value nodes of a network that may hold many
// more, under the ids they had there. What the others cost the network that
// loads the slice or the view decides whether a part of a large graph fits a
// small machine, so the two commands say it: the memory of the value nodes
// that are held, and next to nothing for the ones that are not.
TEST_CASE("value nodes: the help of .save-predicates and .load-partial says what the value nodes cost the network that loads them")
{
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());

    interactive.process(".help .save-predicates");
    CHECK(any_output_contains(collector, "that network memory: it holds 48 bytes for each value node of the"));
    CHECK(any_output_contains(collector, "slice, and for the value nodes that stayed behind under two bits each,"));
    CHECK(any_output_contains(collector, "loads in the memory of the same two in a network of their own."));

    collector.clear();
    interactive.process(".help .load-partial");
    CHECK(any_output_contains(collector, "not know every literal of the file. A view holds 48 bytes at most for a"));
    CHECK(any_output_contains(collector, "out under two bits each, or nothing where a block of 512 sequence"));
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

namespace
{
    // A literal that a session creates and a later session, which loads the
    // file of the first, is asked for.
    struct Held
    {
        Node        node;
        std::string lexical;
        std::string datatype;
        std::string lang;
    };

    // Whether the graph holds the value node with the content it was created
    // with. Each part is checked for itself, so a failure names the part.
    void check_held(const Zelph* const graph, const Held& value)
    {
        CAPTURE(value.node);
        CAPTURE(value.datatype);
        CHECK(graph->exists(value.node));
        const Zelph::LiteralParts parts = parts_of(graph, value.node);
        CHECK(parts.lexical == value.lexical);
        CHECK(parts.datatype == value.datatype);
        CHECK(parts.lang == value.lang);
    }

    // A text longer than a block of the store's arena, which thus lies across
    // the border of two blocks, with bytes that differ along its length.
    std::string long_text()
    {
        std::string text;
        for (int i = 0; text.size() < 70000; ++i)
            text += std::to_string(i) + ' ';
        return text;
    }

    // What refuses the creation of a value node after a load that was
    // refused once it had discarded the network of the session.
    const std::string refused_load_refusal =
        "Refused to create a value node: the last load was refused after it had discarded the network of the session, so the graph holds only what that load had read "
        "and does not know every literal that has a node in its file, and the new node could be a second node for its literal. Use .new, or a load that goes through, to "
        "create value nodes.";

    // The network that the cases on a saved file start from: value nodes of
    // three datatypes, one of them the language-tagged strings, held by
    // statements as an object and as a subject. The store meets xsd:string
    // first, xsd:integer second and rdf:langString third, which is the order
    // of the three chunks of the value section.
    std::vector<Held> build_values(const zelph::console::Interactive& interactive)
    {
        auto* const       graph = interactive.graph();
        std::vector<Held> held;
        const auto        make = [&](const std::string& lexical, const std::string& datatype, const std::string& lang = "")
        {
            held.push_back({graph->literal(lexical, datatype, lang), lexical, datatype, lang});
            return held.back().node;
        };
        const Node plain  = make("plain", xsd_string);
        const Node number = make("42", xsd_integer);
        const Node german = make("Tor zur Welt", lang_string, "de");
        const Node other  = make("other", xsd_string);
        graph->fact(graph->node("a"), graph->node("p"), {plain});
        graph->fact(graph->node("a"), graph->node("count"), {number});
        graph->fact(graph->node("hamburg"), graph->node("motto"), {german});
        graph->fact(other, graph->node("q"), {graph->node("a")});
        return held;
    }
}

// The value section of a .bin: a save writes the value store behind the
// other sections, and a load reads it back, so that every value node of the
// file is the node it was, with its id, its literal and its statements. The
// statements name a value node by its id, in the adjacency sections, where
// all statements are; a load that gave a literal another id would attach its
// statements to another literal. The lexical forms cover what a text can
// be: empty, with U+0000 in it, longer than a block of the store's arena,
// and the same text under two datatypes and under two tags, each of which is
// a literal of its own.
TEST_CASE("value nodes: a saved network gives each value node back with its id, its literal and its statements")
{
    const fs::path file = fs::temp_directory_path() / "zelph_value_nodes_round_trip.bin";
    fs::remove(file);

    std::vector<Held> held;
    Node              nodes = 0;
    {
        zelph::io::OutputCollector  collector;
        zelph::console::Interactive interactive(collector.sink());
        auto* const                 graph = interactive.graph();
        const auto                  make  = [&](const std::string& lexical, const std::string& datatype, const std::string& lang = "")
        {
            held.push_back({graph->literal(lexical, datatype, lang), lexical, datatype, lang});
            return held.back().node;
        };
        const Node plain = make("plain", xsd_string);
        const Node zero  = make(std::string("a\0b", 3), xsd_string);
        make("", xsd_string);
        make("42", xsd_integer);
        make("42", xsd_string);
        const Node german = make("Tor zur Welt", lang_string, "de");
        make("Tor zur Welt", lang_string, "en");
        make("x", "http://example.org/datatype");
        make(long_text(), xsd_string);
        // No statement holds this one: the file keeps a value node that the
        // session holds, whether or not a fact does.
        make("unheld", xsd_string);

        graph->fact(graph->node("a"), graph->node("p"), {plain});
        graph->fact(graph->node("hamburg"), graph->node("motto"), {german});
        // A value node is the subject of a statement as well.
        graph->fact(zero, graph->node("q"), {graph->node("a")});
        nodes = graph->count();
        interactive.process(".save \"" + file.string() + "\"");
    }
    REQUIRE(fs::exists(file));

    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    auto* const                 graph = interactive.graph();
    interactive.process(".load \"" + file.string() + "\"");

    CHECK(graph->count() == nodes);
    CHECK(graph->literal_count() == held.size());
    for (const Held& value : held)
        check_held(graph, value);

    SUBCASE("a lexical form keeps its zero byte through the file")
    {
        // The text of a chunk is bytes with the end of each lexical form
        // beside it. Written as a text that a zero byte ends, the form
        // would come back as "a".
        const Zelph::LiteralParts parts = parts_of(graph, held[1].node);
        CHECK(parts.lexical.size() == 3);
        CHECK(parts.lexical == std::string("a\0b", 3));
        CHECK(graph->format(held[1].node) == "\"a\\u0000b\"^^xsd:string");
    }

    SUBCASE("the statements over the value nodes answer as before the save")
    {
        CHECK(answer_of(collector, interactive, "a p X") == "a p \"plain\"^^xsd:string");
        CHECK(answer_of(collector, interactive, "hamburg motto X") == "hamburg motto \"Tor zur Welt\"@de");
        CHECK(answer_of(collector, interactive, "X q a") == "\"a\\u0000b\"^^xsd:string q a");
    }

    SUBCASE("the content index finds each literal again, as the node it was")
    {
        // The index is not in the file: the load builds it from the values
        // it reads. Without it, a literal that the file holds would be
        // found by no lookup, and literal() would make a second node for
        // it.
        for (const Held& value : held)
        {
            CAPTURE(value.node);
            CHECK(graph->find_literal(value.lexical, value.datatype, value.lang) == value.node);
            CHECK(graph->literal(value.lexical, value.datatype, value.lang) == value.node);
        }
        CHECK(graph->literal_count() == held.size());
        CHECK(graph->count() == nodes);

        // A tag is looked up in lowercase, as before the save.
        CHECK(graph->find_literal("Tor zur Welt", lang_string, "DE") == held[5].node);
        // A content that the file does not hold is still no node.
        CHECK(graph->find_literal("plain", xsd_integer) == 0);
    }

    SUBCASE("the loaded network numbers its value nodes on from the literal counter")
    {
        const Node next = graph->literal("new", xsd_string);
        CHECK(next == (value_class | held.size()));
        CHECK(parts_of(graph, next).lexical == "new");
        CHECK(graph->literal_count() == held.size() + 1);
    }

    SUBCASE("a second save of the loaded network holds the same value nodes")
    {
        // What the load put into the store is what the next save writes:
        // its tables, its records, and the counter. The session loads its
        // own second file, which replaces its graph.
        const fs::path second = fs::temp_directory_path() / "zelph_value_nodes_round_trip_second.bin";
        fs::remove(second);
        interactive.process(".save \"" + second.string() + "\"");
        fs::remove(file);
        interactive.process(".load \"" + second.string() + "\"");
        fs::remove(second);

        CHECK(graph->count() == nodes);
        CHECK(graph->literal_count() == held.size());
        for (const Held& value : held)
            check_held(graph, value);
        CHECK(graph->literal("new", xsd_string) == (value_class | held.size()));
    }

    SUBCASE("zelph/save writes the same file as .save")
    {
        const fs::path by_janet = fs::temp_directory_path() / "zelph_value_nodes_round_trip_janet.bin";
        fs::remove(by_janet);
        interactive.process("%(zelph/save \"" + by_janet.generic_string() + "\")");
        REQUIRE(fs::exists(by_janet));
        CHECK(read_file(by_janet) == read_file(file));
        fs::remove(by_janet);
    }
    fs::remove(file);
}

// The fields of a chunk of the value section, as rdf-spec/storage.md names
// them, read from a saved file through the schema: the chunks in the order
// in which the network met the datatypes, each with its index, the IRI of
// its datatype, the ids of its nodes in ascending order, the end of each
// lexical form within the text of the chunk, and, for the language-tagged
// strings alone, the tags of the chunk and the place of each node's tag
// among them. No byte ends a lexical form: a zero byte is one of its bytes.
TEST_CASE("value nodes: a chunk of the value section holds the fields of the specification")
{
    const fs::path file    = fs::temp_directory_path() / "zelph_value_nodes_fields.bin";
    const fs::path scratch = fs::temp_directory_path() / "zelph_value_nodes_fields_copy.bin";
    fs::remove(file);
    {
        zelph::io::OutputCollector  collector;
        zelph::console::Interactive interactive(collector.sink());
        auto* const                 graph = interactive.graph();
        graph->literal("eins", lang_string, "de");          // 0
        graph->literal("7", xsd_integer);                   // 1
        graph->literal("one", lang_string, "en");           // 2
        graph->literal(std::string("a\0b", 3), xsd_string); // 3
        graph->literal("zwei", lang_string, "de");          // 4
        graph->literal("", xsd_string);                     // 5
        graph->literal("42", xsd_integer);                  // 6
        interactive.process(".save \"" + file.string() + "\"");
    }

    struct Read
    {
        std::uint32_t              index;
        std::string                datatype;
        std::vector<std::string>   tags;
        std::vector<Node>          nodes;
        std::vector<std::uint32_t> tag_index;
        std::vector<std::uint32_t> ends;
        std::string                text;
    };
    std::vector<Read> chunks;
    rewrite_values(file, scratch, [&](zelph::network::ValueChunk::Builder chunk)
                   {
        Read read;
        read.index    = chunk.getChunkIndex();
        read.datatype = chunk.getDatatype().cStr();
        for (const auto tag : chunk.getTags())
            read.tags.emplace_back(tag.cStr());
        for (const Node node : chunk.getNodes())
            read.nodes.push_back(node);
        for (const std::uint32_t at : chunk.getTagIndex())
            read.tag_index.push_back(at);
        for (const std::uint32_t end : chunk.getEnds())
            read.ends.push_back(end);
        read.text.assign(reinterpret_cast<const char*>(chunk.getText().begin()), chunk.getText().size());
        chunks.push_back(std::move(read)); });
    fs::remove(file);
    fs::remove(scratch);

    using Nodes   = std::vector<Node>;
    using Numbers = std::vector<std::uint32_t>;
    REQUIRE(chunks.size() == 3);

    CHECK(chunks[0].index == 0);
    CHECK(chunks[0].datatype == lang_string);
    CHECK(chunks[0].tags == std::vector<std::string>{"de", "en"});
    CHECK(chunks[0].nodes == Nodes{value_class, value_class | 2, value_class | 4});
    CHECK(chunks[0].tag_index == Numbers{0, 1, 0});
    CHECK(chunks[0].ends == Numbers{4, 7, 11});
    CHECK(chunks[0].text == "einsonezwei");

    CHECK(chunks[1].index == 1);
    CHECK(chunks[1].datatype == xsd_integer);
    CHECK(chunks[1].tags.empty());
    CHECK(chunks[1].nodes == Nodes{value_class | 1, value_class | 6});
    CHECK(chunks[1].tag_index.empty());
    CHECK(chunks[1].ends == Numbers{1, 3});
    CHECK(chunks[1].text == "742");

    CHECK(chunks[2].index == 2);
    CHECK(chunks[2].datatype == xsd_string);
    CHECK(chunks[2].tags.empty());
    CHECK(chunks[2].nodes == Nodes{value_class | 3, value_class | 5});
    CHECK(chunks[2].tag_index.empty());
    // The empty lexical form ends where it begins.
    CHECK(chunks[2].ends == Numbers{3, 3});
    CHECK(chunks[2].text == std::string("a\0b", 3));
}

// The value nodes stand last in both adjacency sections, behind the nodes of
// the node map, in the order of their sequence numbers. A load relies on the
// place: it takes as many entries as the value section holds values from the
// end of each section out of what it reserves the node map for
// (node_map_sizing::without_value_nodes), and a file with the value nodes
// ahead of the others would make it reserve for the wrong chunks. The
// statements here are written so that the node map holds nodes that were
// created after the value nodes, too.
TEST_CASE("value nodes: the value nodes stand last in both adjacency sections, in the order of their sequence numbers")
{
    const fs::path file    = fs::temp_directory_path() / "zelph_value_nodes_adjacency_order.bin";
    const fs::path scratch = fs::temp_directory_path() / "zelph_value_nodes_adjacency_order_flat.bin";
    fs::remove(file);
    fs::remove(scratch);
    {
        zelph::io::OutputCollector  collector;
        zelph::console::Interactive interactive(collector.sink());
        auto* const                 graph = interactive.graph();
        for (int i = 0; i < 5; ++i)
            graph->fact(graph->node("a" + std::to_string(i)), graph->node("p"), {graph->literal(std::to_string(i), xsd_integer)});
        interactive.process(".save \"" + file.string() + "\"");
    }

    // The node of each entry of the two sections, chunk by chunk, read from
    // the file without its directory through the schema.
    std::vector<std::vector<Node>> sides;
    {
        write_without_directory(file, scratch);
        std::ifstream         in(scratch, std::ios::binary);
        std::vector<kj::byte> bytes{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
        kj::ArrayInputStream  input(kj::arrayPtr(bytes.data(), bytes.size()));
        std::uint32_t         chunks = 0;
        {
            ::capnp::PackedMessageReader read(input);
            const auto                   impl = read.getRoot<zelph::network::ZelphImpl>();
            chunks                            = impl.getLeftChunkCount() + impl.getRightChunkCount();
        }
        for (std::uint32_t i = 0; i < chunks; ++i)
        {
            ::capnp::PackedMessageReader read(input);
            sides.emplace_back();
            for (const auto pair : read.getRoot<zelph::network::AdjChunk>().getPairs())
                sides.back().push_back(pair.getNode());
        }
    }
    fs::remove(file);
    fs::remove(scratch);

    REQUIRE(sides.size() == 2);
    for (const auto& side : sides)
    {
        REQUIRE(side.size() > 5);
        CHECK(std::vector<Node>(side.end() - 5, side.end()) == std::vector<Node>{value_class, value_class | 1, value_class | 2, value_class | 3, value_class | 4});
        CHECK(std::none_of(side.begin(), side.end() - 5, [](const Node n)
                           { return Zelph::is_literal(n); }));
    }
}

// The tags of a chunk are those that its own values name, in the order in
// which they first name them, and not the table of tags of the store: the
// store keeps the tag of a value node that is gone, and a save of selected
// predicates leaves value nodes behind. A chunk with the whole table would
// name tags that no value of it carries, and each load of such a file would
// enter them into its own table for good.
TEST_CASE("value nodes: a chunk of the value section names the tags of its own values and no other")
{
    const fs::path file    = fs::temp_directory_path() / "zelph_value_nodes_chunk_tags.bin";
    const fs::path scratch = fs::temp_directory_path() / "zelph_value_nodes_chunk_tags_flat.bin";
    fs::remove(file);
    fs::remove(scratch);
    {
        zelph::io::OutputCollector  collector;
        zelph::console::Interactive interactive(collector.sink());
        auto* const                 graph = interactive.graph();
        // The store meets the tags in the order fr, en, de.
        const Node french = graph->literal("un", lang_string, "fr");
        graph->fact(graph->node("a"), graph->node("p"), {graph->literal("one", lang_string, "en")});
        graph->fact(graph->node("a"), graph->node("p"), {graph->literal("eins", lang_string, "de")});

        SUBCASE("after a value node is gone")
        {
            // No statement holds the French one, and .cleanup removes it.
            interactive.process(".cleanup");
            REQUIRE_FALSE(graph->exists(french));
            interactive.process(".save \"" + file.string() + "\"");
        }
        SUBCASE("in a save of selected predicates that leaves a value node behind")
        {
            graph->fact(graph->node("a"), graph->node("q"), {french});
            interactive.process(".save-predicates \"" + file.string() + "\" p");
        }
    }

    std::vector<std::string>   tags;
    std::vector<std::uint32_t> tag_index;
    rewrite_values(file, scratch, [&](zelph::network::ValueChunk::Builder chunk)
                   {
        for (const auto tag : chunk.getTags())
            tags.emplace_back(tag.cStr());
        for (const std::uint32_t index : chunk.getTagIndex())
            tag_index.push_back(index); });
    fs::remove(file);
    fs::remove(scratch);
    CHECK(tags == std::vector<std::string>{"en", "de"});
    CHECK(tag_index == std::vector<std::uint32_t>{0, 1});
}

// The text of a chunk holds at most 256 MiB, and a lexical form is not
// divided between chunks, so the value store takes no lexical form above
// that bound: the node of a longer one could be written by no save, and the
// refusal comes where the node would be created, which is where an import
// meets the literal, and not at the save behind the import. The graph stays
// as it was, and a save of it writes.
TEST_CASE("value nodes: a lexical form above the text of a chunk is refused where its node would be created" * doctest::test_suite("slow"))
{
    const fs::path target = fs::temp_directory_path() / "zelph_value_nodes_too_long.bin";
    fs::remove(target);

    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    auto* const                 graph  = interactive.graph();
    const Node                  short_ = graph->literal("short", xsd_string);
    const std::uint64_t         bytes  = zelph::network::serialization::value_chunk_text_bytes + 1;
    CHECK(ValueStore::Limits().lexical_bytes == zelph::network::serialization::value_chunk_text_bytes);

    const std::string too_long(static_cast<std::size_t>(bytes), 'x');
    CHECK_THROWS_WITH_AS(graph->literal(too_long, xsd_string),
                         ("a lexical form of " + std::to_string(bytes) + " bytes is longer than the 268435456 bytes that the value store holds for one literal").c_str(),
                         std::length_error);
    CHECK(graph->find_literal(too_long, xsd_string) == 0);
    CHECK(graph->literal_count() == 1);

    // The refusal took no sequence number, and the network is saved.
    CHECK(graph->literal("next", xsd_string) == short_ + 1);
    graph->fact(graph->node("a"), graph->node("q"), {short_});
    CHECK_NOTHROW(interactive.process(".save \"" + target.string() + "\""));
    fs::remove(target);
}

// A value node that is removed leaves its sequence number behind: the
// statements of a network may still name it, a statement that held the node
// among them, and a later literal under the same id would stand in them.
// The header of a file therefore records the literal counter, and not the
// number of values the file holds, and the loaded network numbers on from
// it.
TEST_CASE("value nodes: a sequence number that a removed value node had is not given out after a load")
{
    const fs::path file = fs::temp_directory_path() / "zelph_value_nodes_counter.bin";
    fs::remove(file);

    Node first = 0, middle = 0, last = 0;
    {
        zelph::io::OutputCollector  collector;
        zelph::console::Interactive interactive(collector.sink());
        auto* const                 graph = interactive.graph();
        first                             = graph->literal("first", xsd_string);
        middle                            = graph->literal("middle", xsd_string);
        last                              = graph->literal("last", xsd_integer);
        graph->fact(graph->node("a"), graph->node("p"), {first});

        // .cleanup removes the two that no statement holds, the one with the
        // highest sequence number among them.
        interactive.process(".cleanup");
        REQUIRE(graph->literal_count() == 1);
        interactive.process(".save \"" + file.string() + "\"");
    }

    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    auto* const                 graph = interactive.graph();
    interactive.process(".load \"" + file.string() + "\"");
    fs::remove(file);

    CHECK(graph->literal_count() == 1);
    CHECK(parts_of(graph, first).lexical == "first");
    CHECK_FALSE(graph->exists(middle));
    CHECK_FALSE(graph->exists(last));
    CHECK_FALSE(graph->literal_parts(middle).has_value());
    CHECK(graph->find_literal("last", xsd_integer) == 0);

    // The next value node takes the number behind the three that were given
    // out, whatever its content, the content of a removed one included.
    CHECK(graph->literal("last", xsd_integer) == (value_class | 3));
    CHECK(graph->literal("fresh", xsd_string) == (value_class | 4));
    CHECK_FALSE(graph->exists(middle));
    CHECK_FALSE(graph->exists(last));
}

// A save of selected predicates keeps the value nodes of the statements it
// keeps, under their ids, and the literal counter of the network it was cut
// from; a network that is saved after value nodes were removed keeps the
// ones that are left. Either file holds a few of the numbers below its
// counter. The network that loads it keeps a record and an entry for each
// value node of the file and for no number between them, and its next value
// node stands behind them, at the counter. With arrays over the sequence
// numbers, the two value nodes of such a slice took the memory of every
// value node of the network they came from, during the load or with the
// first value node created after it.
TEST_CASE("value nodes: a loaded network keeps a slot for each value node of its file, and none for the numbers between them")
{
    const fs::path file  = fs::temp_directory_path() / "zelph_value_nodes_slots.bin";
    const fs::path again = fs::temp_directory_path() / "zelph_value_nodes_slots_again.bin";
    fs::remove(file);
    fs::remove(again);

    constexpr std::size_t values = 3000;
    Node                  first = 0, last = 0;
    std::size_t           kept = 0; // the value nodes of the file

    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    auto* const                 graph = interactive.graph();
    {
        const Node x = graph->node("x"), q = graph->node("q"), s = graph->node("s"), keeps = graph->node("keeps");
        for (std::size_t i = 0; i < values; ++i)
        {
            const Node value = graph->literal("v" + std::to_string(i), i % 2 == 0 ? xsd_string : xsd_integer);
            graph->fact(x, q, {value});
            if (i == 0 || i == values - 1) graph->fact(s, keeps, {value});
            (i == 0 ? first : last) = value;
        }
    }
    REQUIRE(first == value_class);
    REQUIRE(last == (value_class | (values - 1)));

    // The network that created them has no gap: every number stands at its
    // own slot, and no bitmap is kept.
    const auto created = graph->value_node_state();
    CHECK(created.slots == values);
    CHECK(created.direct == values);
    CHECK(created.blocks == 0);
    CHECK(created.records == values);
    CHECK(created.entries == values);

    SUBCASE("a save of selected predicates")
    {
        interactive.process(".save-predicates \"" + file.string() + "\" keeps");
        kept = 2;
    }
    SUBCASE("a save after the other value nodes were removed")
    {
        interactive.process(".prune-facts x q O");
        interactive.process(".cleanup");
        REQUIRE(graph->literal_count() == 2);

        // The session that removed them keeps their records and their
        // entries until a load or .new gives them up, and its next value
        // node takes the slot behind the last one, not one of theirs.
        const auto removed = graph->value_node_state();
        CHECK(removed.slots == values);
        CHECK(removed.records == values);
        CHECK(removed.entries == values);
        const Node another = graph->literal("another", xsd_string);
        CHECK(another == (value_class | values));
        graph->fact(graph->node("s"), graph->node("keeps"), {another});
        const auto grown = graph->value_node_state();
        CHECK(grown.slots == values + 1);
        CHECK(grown.records == values + 1);
        CHECK(grown.entries == values + 1);

        interactive.process(".save \"" + file.string() + "\"");
        kept = 3;
    }

    interactive.process(".load \"" + file.string() + "\"");
    fs::remove(file);

    // The number 0 stands at its own slot, and the others behind it, found
    // through one block of the bitmap for each stretch of 512 numbers that
    // holds one of them.
    const auto loaded = graph->value_node_state();
    CHECK(loaded.slots == kept);
    CHECK(loaded.records == kept);
    CHECK(loaded.entries == kept);
    CHECK(loaded.direct == 1);
    CHECK(loaded.blocks == 1);
    CHECK(graph->literal_count() == kept);

    CHECK(graph->exists(first));
    CHECK(graph->exists(last));
    CHECK(parts_of(graph, first).lexical == "v0");
    CHECK(parts_of(graph, last).lexical == "v" + std::to_string(values - 1));
    CHECK(parts_of(graph, last).datatype == xsd_integer);
    CHECK(graph->find_literal("v0", xsd_string) == first);
    CHECK(graph->find_literal("v" + std::to_string(values - 1), xsd_integer) == last);
    CHECK_FALSE(graph->exists(value_class | 1));
    CHECK_FALSE(graph->exists(value_class | (values - 2)));
    CHECK_FALSE(graph->literal_parts(value_class | 1).has_value());
    CHECK(graph->find_literal("v1", xsd_integer) == 0);

    collector.clear();
    interactive.process("s keeps X");
    CHECK(collect_answers(collector).size() == kept);
    CHECK(answers_contain(collector, "s keeps \"v0\"^^xsd:string"));
    CHECK(answers_contain(collector, "s keeps \"v" + std::to_string(values - 1) + "\"^^xsd:integer"));

    // The next value node takes the number at the counter, behind every
    // number of the network the file came from, and the slot behind the
    // loaded ones.
    const Node next = graph->literal("new", xsd_string);
    CHECK(next == (value_class | (values + kept - 2)));
    graph->fact(graph->node("s"), graph->node("keeps"), {next});
    const auto grown = graph->value_node_state();
    CHECK(grown.slots == kept + 1);
    CHECK(grown.records == kept + 1);
    CHECK(grown.entries == kept + 1);

    // The file of that network gives every value node back under its id.
    interactive.process(".save \"" + again.string() + "\"");
    interactive.process(".load \"" + again.string() + "\"");
    fs::remove(again);
    CHECK(graph->value_node_state().slots == kept + 1);
    CHECK(parts_of(graph, first).lexical == "v0");
    CHECK(parts_of(graph, last).lexical == "v" + std::to_string(values - 1));
    CHECK(parts_of(graph, next).lexical == "new");
    CHECK(graph->literal("after", xsd_string) == (next + 1));
}

// The literal counter of a file is taken as its header gives it, since
// nothing else in the file says what it ought to be (rdf-spec/storage.md,
// "What a load refuses"). A counter far above the value nodes of the file is
// what a damaged header holds, or the file of another writer, and the engine
// itself writes one into every slice of a large network. The test writes the
// header of a saved network with the counter 2^41, which the engine would
// write once a network had given out that many numbers. To the loaded network
// the counter is a number: its value nodes take the memory of their own
// count, and the next one is created at the counter, behind them. With
// arrays over the sequence numbers, that creation asked for 48 bytes for
// each number below 2^41.
TEST_CASE("value nodes: a file whose header gives a literal counter of 2^41 loads, and the network creates a value node at it")
{
    const fs::path file  = fs::temp_directory_path() / "zelph_value_nodes_high_counter.bin";
    const fs::path again = fs::temp_directory_path() / "zelph_value_nodes_high_counter_again.bin";
    fs::remove(file);
    fs::remove(again);

    constexpr std::uint64_t counter = std::uint64_t{1} << 41;
    std::vector<Held>       held;
    {
        zelph::io::OutputCollector  collector;
        zelph::console::Interactive interactive(collector.sink());
        held = build_values(interactive);
        interactive.process(".save \"" + file.string() + "\"");
    }
    rewrite_header(file, [](zelph::network::ZelphImpl::Builder header)
                   {
        REQUIRE(header.getLiteralCounter() == 4);
        header.setLiteralCounter(std::uint64_t{1} << 41); });

    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    auto* const                 graph = interactive.graph();
    interactive.process(".load \"" + file.string() + "\"");
    fs::remove(file);

    CHECK(graph->literal_count() == held.size());
    for (const Held& value : held)
        check_held(graph, value);
    const auto loaded = graph->value_node_state();
    CHECK(loaded.slots == held.size());
    CHECK(loaded.direct == held.size());
    CHECK(loaded.blocks == 0);
    CHECK(loaded.records == held.size());
    CHECK(loaded.entries == held.size());

    const Node next = graph->literal("new", xsd_string);
    CHECK(next == (value_class | counter));
    CHECK(parts_of(graph, next).lexical == "new");
    graph->fact(graph->node("a"), graph->node("p"), {next});
    collector.clear();
    interactive.process("a p X");
    CHECK(answers_contain(collector, "a p \"plain\"^^xsd:string"));
    CHECK(answers_contain(collector, "a p \"new\"^^xsd:string"));
    const auto grown = graph->value_node_state();
    CHECK(grown.slots == held.size() + 1);
    CHECK(grown.records == held.size() + 1);
    CHECK(grown.entries == held.size() + 1);
    CHECK(grown.blocks == 1);
    CHECK(graph->literal("more", xsd_string) == (value_class | (counter + 1)));

    // The file of the network holds the new value nodes under their ids, and
    // the network that loads it numbers on behind them.
    interactive.process(".cleanup");
    interactive.process(".save \"" + again.string() + "\"");
    interactive.process(".load \"" + again.string() + "\"");
    fs::remove(again);
    for (const Held& value : held)
        check_held(graph, value);
    CHECK(graph->find_literal("new", xsd_string) == next);
    CHECK(graph->exists(next));
    CHECK(graph->find_literal("more", xsd_string) == 0);
    CHECK(graph->literal("after", xsd_string) == (value_class | (counter + 2)));
}

// A network whose value nodes are all gone writes a header with its literal
// counter and no chunk of the value section. Such a file has no text that a
// load could leave out, so the loaded network creates value nodes, and it
// numbers them on from the counter: a load that took a file without a chunk
// for one without a counter would give the first new value node the number
// of one that is gone, and a load that took a counter for a sign of missing
// texts would create none.
TEST_CASE("value nodes: a file with a literal counter and no value chunk loads as a network that numbers on from the counter")
{
    const fs::path file = fs::temp_directory_path() / "zelph_value_nodes_all_gone.bin";
    fs::remove(file);
    {
        zelph::io::OutputCollector  collector;
        zelph::console::Interactive interactive(collector.sink());
        auto* const                 graph = interactive.graph();
        graph->literal("one", xsd_string);
        graph->literal("two", xsd_string);
        interactive.process("a p b");
        // No statement holds either of the two.
        interactive.process(".cleanup");
        REQUIRE(graph->literal_count() == 0);
        interactive.process(".save \"" + file.string() + "\"");
        collector.clear();
        interactive.process(".stat-file \"" + file.string() + "\"");
        CHECK_FALSE(any_output_contains(collector, "Value Chunks"));
    }

    std::string load;
    SUBCASE("a whole load")
    {
        load = ".load";
    }
    SUBCASE("a partial load")
    {
        load = ".load-partial";
    }
    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    interactive.process(load + " \"" + file.string() + "\"");
    fs::remove(file);
    CHECK(interactive.graph()->literal_count() == 0);
    CHECK_FALSE(any_event_contains(collector, "Value nodes without their texts"));
    CHECK(interactive.graph()->literal("three", xsd_string) == (value_class | 2));
    CHECK(interactive.graph()->literal("four", xsd_string) == (value_class | 3));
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
    interactive.process(".save \"" + file.string() + "\"");
    const Node nodes = graph->count();

    // The store learns rdf:langString as its first datatype, and
    // registers the tags en and de in that order.
    const Node first  = graph->literal("first", lang_string, "en");
    const Node second = graph->literal("second", lang_string, "de");
    const Node third  = graph->literal("third", xsd_string);
    graph->fact(graph->node("a"), graph->node("q"), {first});
    CHECK(graph->literal_count() == 3);

    interactive.process(".load \"" + file.string() + "\"");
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

// A file written before the value section holds none, and its header
// records no literal counter. It loads as it always did, as a network
// without literals that numbers its value nodes from the start. The file is
// one that an engine before the value nodes saved, compiled into the test
// program.
TEST_CASE("value nodes: a file from an engine without value nodes loads as a network without literals")
{
    const fs::path file = fs::temp_directory_path() / "zelph_value_nodes_older_file.bin";
    {
        const std::vector<unsigned char>& bytes = zelph::test::older_networks().at("data_collections");
        std::ofstream(file, std::ios::binary).write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    }

    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    auto* const                 graph = interactive.graph();
    // The session's own value node goes with its graph.
    graph->literal("of the session", xsd_string);
    interactive.process(".load \"" + file.string() + "\"");
    fs::remove(file);

    CHECK(graph->literal_count() == 0);
    CHECK_FALSE(any_event_contains(collector, "Value nodes without their texts"));
    CHECK_FALSE(any_event_contains(collector, "value chunks="));
    CHECK(graph->literal("first", xsd_string) == value_class);
    CHECK(graph->literal_count() == 1);
}

// --- partial views -----------------------------------------------------------------

// A partial load may leave out the value section, or a part of it. The
// statements of the view still name its value nodes, whose adjacency the
// load read into the array of value nodes, but the view does not hold their
// texts: such a node prints as a form that reads back as nothing, the load
// says how many there are, and the store answers nothing for it.
//
// No value node is created in such a view. The content index knows only the
// literals whose chunks were read, so a literal of a chunk that was left out
// would be given a second node, and the same value would stand in the graph
// twice.
TEST_CASE("value nodes: a partial view without the value section holds the value nodes without their texts")
{
    const fs::path file = fs::temp_directory_path() / "zelph_value_nodes_partial.bin";
    fs::remove(file);

    std::vector<Held> held;
    Node              nodes = 0;
    {
        zelph::io::OutputCollector  collector;
        zelph::console::Interactive interactive(collector.sink());
        held  = build_values(interactive);
        nodes = interactive.graph()->count();
        interactive.process(".save \"" + file.string() + "\"");
    }
    const Held& plain  = held[0];
    const Held& number = held[1];
    const Held& german = held[2];
    const Held& other  = held[3];

    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    auto* const                 graph = interactive.graph();

    const std::string refusal_start = "Refused to create a value node: the network was loaded with ";
    const std::string refusal_end   = " of the value section of its file, so the graph does not know every literal that has a node in that file, and the new node could be a "
                                      "second node for its literal. Load the file with every chunk of its value section to create value nodes.";

    SUBCASE("without any chunk of the section")
    {
        interactive.process(".load-partial \"" + file.string() + "\" values=none");

        // The nodes are there, with their statements.
        CHECK(graph->count() == nodes);
        for (const Held& value : held)
        {
            CAPTURE(value.lexical);
            CHECK(graph->exists(value.node));
            CHECK_FALSE(graph->literal_parts(value.node).has_value());
            CHECK(graph->format(value.node) == "\"??\"^^??");
            CHECK(graph->find_literal(value.lexical, value.datatype, value.lang) == 0);
        }
        CHECK(graph->literal_count() == 0);

        // The load counts them, beside the chunks it read.
        CHECK(any_event_contains(collector, "Partial loading: left chunks=1/1, right chunks=1/1, nameOfNode chunks=1/1, nodeOfName chunks=1/1, value chunks=0/3, skip_payload=false"));
        CHECK(any_event_contains(collector, "Value nodes without their texts: 4 (the load read 0 of the 3 chunks of the value section)"));

        // A statement prints its value node as the form that reads back as
        // nothing, on either side.
        CHECK(answer_of(collector, interactive, "a p X") == "a p \"??\"^^??");
        CHECK(answer_of(collector, interactive, "hamburg motto X") == "hamburg motto \"??\"^^??");
        CHECK(answer_of(collector, interactive, "X q a") == "\"??\"^^?? q a");
        CHECK_FALSE(zelph::string::read_literal_reference("\"??\"^^??", 0).has_value());

        // Not even a literal that the file holds is found, so none is
        // created. The first of the two would be a second node for its
        // literal; the second is held by no chunk of the file, and the view
        // cannot tell it from one that is.
        CHECK_THROWS_WITH_AS(graph->literal(plain.lexical, plain.datatype), (refusal_start + "0 of the 3 chunks" + refusal_end).c_str(), std::runtime_error);
        CHECK_THROWS_WITH_AS(graph->literal("new", xsd_string), (refusal_start + "0 of the 3 chunks" + refusal_end).c_str(), std::runtime_error);
        CHECK_THROWS_WITH(interactive.process(def_literal("v", "new", xsd_string)), doctest::Contains(refusal_start + "0 of the 3 chunks"));
        CHECK(graph->literal_count() == 0);
        CHECK(graph->count() == nodes);
    }

    SUBCASE("with one chunk of the section")
    {
        // The second chunk holds the values of xsd:integer.
        interactive.process(".load-partial \"" + file.string() + "\" values=1");

        CHECK(graph->count() == nodes);
        CHECK(graph->literal_count() == 1);
        check_held(graph, number);
        CHECK(graph->find_literal("42", xsd_integer) == number.node);
        for (const Held* const value : {&plain, &german, &other})
        {
            CAPTURE(value->lexical);
            CHECK(graph->exists(value->node));
            CHECK_FALSE(graph->literal_parts(value->node).has_value());
            CHECK(graph->format(value->node) == "\"??\"^^??");
        }
        CHECK(any_event_contains(collector, "value chunks=1/3, skip_payload=false"));
        CHECK(any_event_contains(collector, "Value nodes without their texts: 3 (the load read 1 of the 3 chunks of the value section)"));
        CHECK(answer_of(collector, interactive, "a count X") == "a count \"42\"^^xsd:integer");
        CHECK(answer_of(collector, interactive, "a p X") == "a p \"??\"^^??");

        // A literal whose chunk is loaded is found, by the library and by
        // zelph/literal. Any other is refused: a text among the two chunks
        // that are missing might be it.
        CHECK(graph->literal("42", xsd_integer) == number.node);
        CHECK_NOTHROW(interactive.process(def_literal("found", "42", xsd_integer)));
        CHECK_THROWS_WITH_AS(graph->literal("43", xsd_integer), (refusal_start + "1 of the 3 chunks" + refusal_end).c_str(), std::runtime_error);
        CHECK_THROWS_WITH_AS(graph->literal(plain.lexical, plain.datatype), (refusal_start + "1 of the 3 chunks" + refusal_end).c_str(), std::runtime_error);
        CHECK(graph->literal_count() == 1);
    }

    SUBCASE("with every chunk of the section a value node is created")
    {
        // A partial load that names no chunk of the section reads all of it,
        // as it does for every section, and the view knows each literal of
        // the file.
        interactive.process(".load-partial \"" + file.string() + "\"");

        CHECK(any_event_contains(collector, "value chunks=3/3, skip_payload=false"));
        CHECK_FALSE(any_event_contains(collector, "Value nodes without their texts"));
        CHECK(graph->literal_count() == held.size());
        for (const Held& value : held)
            check_held(graph, value);
        CHECK(graph->literal("new", xsd_string) == (value_class | held.size()));
        CHECK(graph->literal_count() == held.size() + 1);
    }

    SUBCASE("naming every chunk of the section reads all of it as well")
    {
        interactive.process(".load-partial \"" + file.string() + "\" values=0,1,2");
        CHECK(graph->literal_count() == held.size());
        CHECK(graph->literal("new", xsd_string) == (value_class | held.size()));
    }

    SUBCASE("a load of the header alone reads no chunk of the section")
    {
        // The line of the load names, for every section, the chunks that are
        // selected beside those of the file, and says that the payload is
        // left out: the value section reads like the four others there, and
        // not as the one section that counts what was read. The refusal
        // says what the load read.
        interactive.process(".load-partial \"" + file.string() + "\" meta-only");
        CHECK(any_event_contains(collector, "Partial loading: left chunks=1/1, right chunks=1/1, nameOfNode chunks=1/1, nodeOfName chunks=1/1, value chunks=3/3, skip_payload=true"));
        CHECK_THROWS_WITH_AS(graph->literal("new", xsd_string), (refusal_start + "0 of the 3 chunks" + refusal_end).c_str(), std::runtime_error);
    }

    SUBCASE("the texts without the adjacency are found, and the nodes are not there")
    {
        // The reverse view: the section in full and neither side of the
        // adjacency. A literal is found by its content, as a name is found
        // in a view that holds the names alone, and the node it names is
        // not in the view.
        interactive.process(".load-partial \"" + file.string() + "\" left=none right=none");
        CHECK(graph->literal_count() == held.size());
        CHECK(graph->find_literal("plain", xsd_string) == plain.node);
        CHECK(parts_of(graph, plain.node).lexical == "plain");
        CHECK_FALSE(graph->exists(plain.node));
        CHECK_FALSE(any_event_contains(collector, "Value nodes without their texts"));
    }

    SUBCASE("a side that the load leaves out is absent for a value node as for any other")
    {
        // A node exists by its left side. A view of the right sides alone
        // holds no node, the value nodes included, and one of the left
        // sides alone holds each.
        SUBCASE("the left side")
        {
            interactive.process(".load-partial \"" + file.string() + "\" left=none");
            CHECK(graph->count() == 0);
            for (const Held& value : held)
                CHECK_FALSE(graph->exists(value.node));
            // The view holds the right side of each value node and its
            // text, so none of them is without its text.
            CHECK(graph->literal_count() == held.size());
            CHECK_FALSE(any_event_contains(collector, "Value nodes without their texts"));
        }
        SUBCASE("the right side")
        {
            interactive.process(".load-partial \"" + file.string() + "\" right=none");
            CHECK(graph->count() == nodes);
            for (const Held& value : held)
                CHECK(graph->exists(value.node));
            CHECK_FALSE(any_event_contains(collector, "Value nodes without their texts"));
        }
        SUBCASE("the right side alone, without the section")
        {
            // The load counts a value node of which it read one side.
            interactive.process(".load-partial \"" + file.string() + "\" left=none values=none");
            CHECK(graph->count() == 0);
            CHECK(any_event_contains(collector, "Value nodes without their texts: 4 (the load read 0 of the 3 chunks of the value section)"));
        }
    }

    SUBCASE("a chunk that the file does not have is refused before the session's network is discarded")
    {
        interactive.process("c d e");
        CHECK_THROWS_WITH(interactive.process(".load-partial \"" + file.string() + "\" values=3"), doctest::Contains("Requested values chunk 3 but the file only has 3 chunks"));
        CHECK(graph->get_node("c") != 0);
    }
    fs::remove(file);
}

// The value section stands behind the annotations, which a partial load
// leaves out, and a .bin is read from its start: a partial load that wants
// the value section reads past the annotation chunks to reach it. Left
// standing in the stream, they would be read as the chunks of the value
// section.
TEST_CASE("value nodes: a partial load reads the value section behind the annotations it leaves out")
{
    const fs::path file = fs::temp_directory_path() / "zelph_value_nodes_annotated.bin";
    fs::remove(file);

    std::vector<Held> held;
    {
        zelph::io::OutputCollector  collector;
        zelph::console::Interactive interactive(collector.sink());
        held = build_values(interactive);
        interactive.process("%(zelph/annotate (zelph/fact \"a\" \"p\" \"b\") \"source\" \"a sentence\")");
        interactive.process(".save \"" + file.string() + "\"");
        collector.clear();
        interactive.process(".stat-file \"" + file.string() + "\"");
        REQUIRE(any_output_contains(collector, "Annotation Chunks: 1"));
        REQUIRE(any_output_contains(collector, "Value Chunks: 3"));
    }

    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    interactive.process(".load-partial \"" + file.string() + "\"");
    fs::remove(file);

    CHECK(interactive.graph()->literal_count() == held.size());
    for (const Held& value : held)
        check_held(interactive.graph(), value);
}

// The names stand between the adjacency and the value section, and a .bin
// is read from its start: a partial load that leaves the names out and wants
// the value section reads past their chunks, as it reads past the adjacency
// where that is left out as well. A section that was left standing in the
// stream would be read as the next one, so each of the three selections here
// would end in a refusal, or without the values.
TEST_CASE("value nodes: a partial load that leaves the names out reads the value section behind them")
{
    const fs::path file = fs::temp_directory_path() / "zelph_value_nodes_without_names.bin";
    fs::remove(file);

    std::vector<Held> held;
    {
        zelph::io::OutputCollector  collector;
        zelph::console::Interactive interactive(collector.sink());
        held = build_values(interactive);
        interactive.process(".save \"" + file.string() + "\"");
    }

    std::string selectors;
    bool        adjacency = true;
    SUBCASE("without the names by which a node is found")
    {
        selectors = " nodeOfName=none";
    }
    SUBCASE("without the names in either direction")
    {
        selectors = " nameOfNode=none nodeOfName=none";
    }
    SUBCASE("the value section alone")
    {
        selectors = " left=none right=none nameOfNode=none nodeOfName=none";
        adjacency = false;
    }

    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    auto* const                 graph = interactive.graph();
    CHECK_NOTHROW(interactive.process(".load-partial \"" + file.string() + "\"" + selectors));
    fs::remove(file);

    CHECK(graph->literal_count() == held.size());
    for (const Held& value : held)
    {
        CAPTURE(value.lexical);
        CHECK(graph->find_literal(value.lexical, value.datatype, value.lang) == value.node);
        CHECK(parts_of(graph, value.node).lexical == value.lexical);
        CHECK(graph->exists(value.node) == adjacency);
    }
    CHECK_FALSE(any_event_contains(collector, "Value nodes without their texts"));
}

// A view of the value section without the adjacency meets the value nodes in
// the order of the chunks, which is by datatype: the values of the second
// chunk lie between those of the first. Each literal is found under the id
// of its file all the same, and once the load is through, the records stand
// in the order of the numbers and are as many as the texts the view holds,
// with no entry of the adjacency beside them. The file here lacks two of the
// numbers below its counter, so the view keeps a bitmap behind the first of
// them.
TEST_CASE("value nodes: a view of the texts of two datatypes holds each literal under its id, at the slot of its number")
{
    const fs::path file = fs::temp_directory_path() / "zelph_value_nodes_texts_alone.bin";
    fs::remove(file);

    // Eight literals of two datatypes that take turns, of which the ones with
    // the numbers 2 and 5 are held by no statement and removed.
    std::vector<Held> held;
    {
        zelph::io::OutputCollector  collector;
        zelph::console::Interactive interactive(collector.sink());
        auto* const                 graph = interactive.graph();
        for (std::size_t i = 0; i < 8; ++i)
        {
            const std::string& datatype = i % 2 == 0 ? xsd_string : xsd_integer;
            const Node         value    = graph->literal("v" + std::to_string(i), datatype);
            if (i == 2 || i == 5) continue;
            graph->fact(graph->node("s"), graph->node("p"), {value});
            held.push_back({value, "v" + std::to_string(i), datatype, ""});
        }
        interactive.process(".cleanup");
        REQUIRE(graph->literal_count() == held.size());
        interactive.process(".save \"" + file.string() + "\"");
    }

    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    auto* const                 graph = interactive.graph();

    SUBCASE("the texts alone")
    {
        interactive.process(".load-partial \"" + file.string() + "\" left=none right=none");
        CHECK(graph->literal_count() == held.size());
        for (const Held& value : held)
        {
            CAPTURE(value.lexical);
            CHECK(graph->find_literal(value.lexical, value.datatype) == value.node);
            const Zelph::LiteralParts parts = parts_of(graph, value.node);
            CHECK(parts.lexical == value.lexical);
            CHECK(parts.datatype == value.datatype);
            // The node itself is not in the view.
            CHECK_FALSE(graph->exists(value.node));
        }
        CHECK(graph->find_literal("v2", xsd_string) == 0);
        CHECK_FALSE(graph->literal_parts(value_class | 5).has_value());

        // The numbers 0 and 1 at their own slots, and 3, 4, 6 and 7 behind
        // them.
        const auto state = graph->value_node_state();
        CHECK(state.slots == held.size());
        CHECK(state.records == held.size());
        CHECK(state.entries == 0);
        CHECK(state.direct == 2);
        CHECK(state.blocks == 1);
    }

    SUBCASE("the texts of the second datatype alone, and then the adjacency of every value node beside them")
    {
        // The chunk of xsd:integer holds the numbers 1, 3 and 7.
        interactive.process(".load-partial \"" + file.string() + "\" left=none right=none values=1");
        const auto texts = graph->value_node_state();
        CHECK(texts.slots == 3);
        CHECK(texts.records == 3);
        CHECK(texts.entries == 0);
        CHECK(texts.direct == 0);

        // The adjacency comes first in a file, and its value nodes in the
        // order of their numbers: the values find the slots it left.
        interactive.process(".load-partial \"" + file.string() + "\" values=1");
        const auto view = graph->value_node_state();
        CHECK(view.slots == held.size());
        CHECK(view.entries == held.size());
        CHECK(view.records == held.size());
        for (const Held& value : held)
        {
            CAPTURE(value.lexical);
            CHECK(graph->exists(value.node));
            CHECK(graph->literal_parts(value.node).has_value() == (value.datatype == xsd_integer));
        }
    }

    SUBCASE("the whole file")
    {
        interactive.process(".load \"" + file.string() + "\"");
        for (const Held& value : held)
            check_held(graph, value);
        const auto state = graph->value_node_state();
        CHECK(state.slots == held.size());
        CHECK(state.records == held.size());
        CHECK(state.entries == held.size());
        CHECK(state.direct == 2);
        CHECK(state.blocks == 1);
    }

    SUBCASE("a file of the texts alone, as a program saves it from such a view, loads whole")
    {
        // A program that loads the view through the library is in no partial
        // mode and may save it: the file holds the value section and no
        // adjacency of a value node, so the load of the whole file meets the
        // values in the order of the datatypes, with no slot given ahead of
        // them.
        const fs::path texts = fs::temp_directory_path() / "zelph_value_nodes_texts_alone_saved.bin";
        fs::remove(texts);
        {
            Zelph                    z([](const zelph::io::OutputEvent&) {});
            Zelph::BinChunkSelection selection;
            selection.left_explicit  = true;
            selection.right_explicit = true;
            z.load_from_file(file.string(), selection, false);
            REQUIRE_NOTHROW(z.save_to_file(texts.string()));
        }
        interactive.process(".load \"" + texts.string() + "\"");
        fs::remove(texts);
        CHECK(graph->literal_count() == held.size());
        for (const Held& value : held)
        {
            CAPTURE(value.lexical);
            CHECK(graph->find_literal(value.lexical, value.datatype) == value.node);
            CHECK(parts_of(graph, value.node).lexical == value.lexical);
        }
        const auto state = graph->value_node_state();
        CHECK(state.slots == held.size());
        CHECK(state.records == held.size());
        CHECK(state.entries == 0);
        CHECK(state.direct == 2);
        CHECK(state.blocks == 1);

        // The network knows every literal of its file and numbers on from
        // its counter.
        CHECK(graph->literal("new", xsd_string) == (value_class | 8));
    }
    fs::remove(file);
}

// A whole-file load that reads every chunk is no view: the next load of a
// file without value nodes leaves a network in which value nodes are created
// again, and so does `.new`. The state that refuses the creation belongs to
// the graph that a load left, and goes with it.
TEST_CASE("value nodes: the refusal to create one ends with the view")
{
    const fs::path with_values = fs::temp_directory_path() / "zelph_value_nodes_view_with.bin";
    const fs::path without     = fs::temp_directory_path() / "zelph_value_nodes_view_without.bin";
    fs::remove(with_values);
    fs::remove(without);
    {
        zelph::io::OutputCollector  collector;
        zelph::console::Interactive interactive(collector.sink());
        interactive.process("a p b");
        interactive.process(".save \"" + without.string() + "\"");
        build_values(interactive);
        interactive.process(".save \"" + with_values.string() + "\"");
    }

    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    interactive.process(".load-partial \"" + with_values.string() + "\" values=none");
    REQUIRE_THROWS(interactive.graph()->literal("new", xsd_string));

    SUBCASE("a load of the whole file")
    {
        interactive.process(".load \"" + with_values.string() + "\"");
        CHECK(interactive.graph()->literal("new", xsd_string) == (value_class | 4));
    }
    SUBCASE("a load of a file without value nodes")
    {
        interactive.process(".load \"" + without.string() + "\"");
        CHECK(interactive.graph()->literal("new", xsd_string) == value_class);
    }
    SUBCASE("a partial load of a file without value nodes")
    {
        interactive.process(".load-partial \"" + without.string() + "\"");
        CHECK(interactive.graph()->literal("new", xsd_string) == value_class);
    }
    SUBCASE(".new")
    {
        interactive.process(".new");
        CHECK(interactive.graph()->literal("new", xsd_string) == value_class);
    }
    fs::remove(with_values);
    fs::remove(without);
}

// A load that is refused after it has discarded the network of the session
// leaves what it had read by then, which is a part of its file. The graph
// does not know which literals have a node in that file, whether or not the
// header declares a chunk of the value section, so no value node is created
// in it until `.new` or a load that goes through. The file here is what an
// engine without value nodes saves from a network with value nodes: ids of
// the class, no counter and no chunk. A value node created after its refusal
// took the sequence number 0, which a node of that file may have.
TEST_CASE("value nodes: no value node is created after a refused load, until .new or a load that goes through")
{
    const fs::path saved   = fs::temp_directory_path() / "zelph_value_nodes_refused_saved.bin";
    const fs::path written = fs::temp_directory_path() / "zelph_value_nodes_refused.bin";
    fs::remove(saved);
    fs::remove(written);
    {
        zelph::io::OutputCollector  collector;
        zelph::console::Interactive interactive(collector.sink());
        interactive.process("a p b");
        interactive.process(".save \"" + saved.string() + "\"");
        const Node b = interactive.graph()->get_node("b");
        REQUIRE(b != 0);
        rewrite_adjacency(saved, written, [&](const Node id)
                          { return id == b ? (value_class | 5) : id; });
    }

    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    interactive.process("c q d");
    CHECK(interactive.graph()->literal("before", xsd_string) == value_class);

    SUBCASE("a load that is refused before it discards the network leaves it a network that creates value nodes")
    {
        // The selector names a chunk that the file does not have, which the
        // load finds before it touches the graph.
        CHECK_THROWS_WITH(interactive.process(".load-partial \"" + saved.string() + "\" left=7"), doctest::Contains("Requested left chunk 7 but the file only has 1 chunks"));
        CHECK(interactive.graph()->get_node("c") != 0);
        CHECK(interactive.graph()->literal("after", xsd_string) == (value_class | 1));
    }
    SUBCASE("a load that is refused after it has discarded the network")
    {
        CHECK_THROWS_WITH(interactive.process(".load \"" + written.string() + "\""), doctest::Contains("The previous network was already discarded -- use .new to start over"));
        CHECK(interactive.graph()->get_node("c") == 0);
        CHECK_THROWS_WITH_AS(interactive.graph()->literal("new", xsd_string), refused_load_refusal.c_str(), std::runtime_error);
        CHECK_THROWS_WITH(interactive.process(def_literal("v", "new", xsd_string)), doctest::Contains(refused_load_refusal));
        CHECK(interactive.graph()->literal_count() == 0);

        SUBCASE(".new starts a network that creates value nodes")
        {
            interactive.process(".new");
            CHECK(interactive.graph()->literal("new", xsd_string) == value_class);
        }
        SUBCASE("so does a load that goes through")
        {
            interactive.process(".load \"" + saved.string() + "\"");
            CHECK(interactive.graph()->literal("new", xsd_string) == value_class);
        }
        SUBCASE("and a partial load that goes through")
        {
            interactive.process(".load-partial \"" + saved.string() + "\"");
            CHECK(interactive.graph()->literal("new", xsd_string) == value_class);
        }
        SUBCASE("a second refused load leaves none either")
        {
            CHECK_THROWS(interactive.process(".load-partial \"" + written.string() + "\""));
            CHECK_THROWS_WITH_AS(interactive.graph()->literal("new", xsd_string), refused_load_refusal.c_str(), std::runtime_error);
        }
    }
    fs::remove(saved);
    fs::remove(written);
}

// A file may hold a value node in its adjacency and no value for it in its
// value section: a writer other than the engine left the value out, as the
// test does, which takes one value out of a chunk of a saved file. A whole
// load reads such a file as a whole network, which is no view, and says how
// many value nodes it left without their text and that the file holds no
// value for them. No value node is created while the network holds such a
// node, since the literal asked for may be the one whose text is missing,
// and no save writes the node: its file would say as little as this one.
TEST_CASE("value nodes: a whole load of a file that lacks the value of a value node says so, and the network creates and saves none")
{
    const fs::path saved   = fs::temp_directory_path() / "zelph_value_nodes_textless_saved.bin";
    const fs::path written = fs::temp_directory_path() / "zelph_value_nodes_textless.bin";
    const fs::path target  = fs::temp_directory_path() / "zelph_value_nodes_textless_target.bin";
    fs::remove(saved);
    fs::remove(written);

    std::vector<Held> held;
    {
        zelph::io::OutputCollector  collector;
        zelph::console::Interactive interactive(collector.sink());
        held = build_values(interactive);
        interactive.process(".save \"" + saved.string() + "\"");
    }
    // The chunk of xsd:string holds "plain" and "other", and the rewritten
    // one "plain" alone. The node of "other" stays in the adjacency, as the
    // subject of `other q a`.
    rewrite_values(saved, written, [](zelph::network::ValueChunk::Builder chunk)
                   {
        if (chunk.getChunkIndex() != 0) return;
        const std::string plain = "plain";
        chunk.initNodes(1).set(0, value_class);
        chunk.initEnds(1).set(0, static_cast<std::uint32_t>(plain.size()));
        chunk.setText(kj::arrayPtr(reinterpret_cast<const kj::byte*>(plain.data()), plain.size())); });
    fs::remove(saved);
    std::ofstream(target, std::ios::binary) << "an earlier network";

    const Held& plain = held[0];
    const Held& other = held[3];

    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    auto* const                 graph = interactive.graph();
    interactive.process(".load \"" + written.string() + "\"");
    fs::remove(written);

    CHECK(any_event_contains(collector, "Value nodes without their texts: 1 (the value section of the file holds no value for them)"));
    CHECK(graph->exists(other.node));
    CHECK_FALSE(graph->literal_parts(other.node).has_value());
    CHECK(graph->format(other.node) == "\"??\"^^??");
    CHECK(graph->literal_count() == held.size() - 1);

    const std::string no_creation =
        "Refused to create a value node: the network holds 1 value node without its text (the file that the network was loaded from holds no value for it), so the graph "
        "does not know the literal of every value node it holds, and the new node could be a second node for one of those literals. No value node is created while the "
        "network holds one without its text.";
    const std::string no_save = "the save would write 1 value node without its text, since the file that the network was loaded from holds no value for it. A file holds the text "
                                "of each of its value nodes: one that lacked a text would load as a whole network, in which the literal of that node could get a second node.";

    SUBCASE("a literal with its text is found, and no value node is created")
    {
        CHECK(graph->literal(plain.lexical, plain.datatype) == plain.node);
        // The literal whose text is missing would get a second node.
        CHECK_THROWS_WITH_AS(graph->literal(other.lexical, other.datatype), no_creation.c_str(), std::runtime_error);
        CHECK_THROWS_WITH_AS(graph->literal("new", xsd_string), no_creation.c_str(), std::runtime_error);
        CHECK_THROWS_WITH(interactive.process(def_literal("v", "new", xsd_string)), doctest::Contains(no_creation));
        CHECK(graph->literal_count() == held.size() - 1);
    }
    SUBCASE("a save is refused before its target is opened, with the number of such nodes")
    {
        CHECK_THROWS_WITH(interactive.process(".save \"" + target.string() + "\""), doctest::Contains("Refused to save to '" + target.string() + "': " + no_save));
        CHECK(read_file(target) == "an earlier network");
        CHECK_THROWS_WITH(interactive.process("%(zelph/save \"" + target.generic_string() + "\")"), doctest::Contains(no_save));
        CHECK(read_file(target) == "an earlier network");
    }
    SUBCASE("a save of selected predicates is refused for the nodes it keeps, and writes without them")
    {
        // The statement `other q a` holds the node without its text.
        CHECK_THROWS_WITH(interactive.process(".save-predicates \"" + target.string() + "\" q"), doctest::Contains("Refused to save to '" + target.string() + "': " + no_save));
        CHECK(read_file(target) == "an earlier network");

        // A slice of `p` keeps "plain" and leaves that node behind: it is
        // written, and its file loads as a network that creates value nodes.
        CHECK_NOTHROW(interactive.process(".save-predicates \"" + target.string() + "\" p"));
        collector.clear();
        interactive.process(".load \"" + target.string() + "\"");
        CHECK_FALSE(any_event_contains(collector, "Value nodes without their texts"));
        CHECK(graph->find_literal(plain.lexical, plain.datatype) == plain.node);
        CHECK(graph->literal("new", xsd_string) == (value_class | held.size()));
    }
    SUBCASE("once the node is gone, a value node is created and the network is saved")
    {
        interactive.process(".remove " + std::to_string(other.node));
        REQUIRE_FALSE(graph->exists(other.node));
        CHECK(graph->literal("new", xsd_string) == (value_class | held.size()));
        CHECK_NOTHROW(interactive.process(".save \"" + target.string() + "\""));
        CHECK(read_file(target) != "an earlier network");
    }
    fs::remove(target);
}

// A graph that holds value nodes without their texts is written by no save:
// its file would hold the nodes in its adjacency and no value for them, and
// would load as a whole network, in which nothing says that literals of the
// first file are missing and each of them would get a second node. The
// partial mode of a session keeps it from saving a view, and such a graph is
// reached beside it: after a load that was refused within the value section,
// which leaves the adjacency and a part of the texts, and by a program that
// loads a view through the library. The refusal comes before the target is
// opened, with the number of such nodes and the reason they have no text.
TEST_CASE("value nodes: a save refuses a network that holds a value node without its text")
{
    const fs::path saved   = fs::temp_directory_path() / "zelph_value_nodes_unsaved_saved.bin";
    const fs::path written = fs::temp_directory_path() / "zelph_value_nodes_unsaved_rewritten.bin";
    const fs::path target  = fs::temp_directory_path() / "zelph_value_nodes_unsaved_target.bin";
    fs::remove(saved);
    fs::remove(written);
    {
        zelph::io::OutputCollector  collector;
        zelph::console::Interactive interactive(collector.sink());
        build_values(interactive);
        interactive.process(".save \"" + saved.string() + "\"");
    }
    std::ofstream(target, std::ios::binary) << "an earlier network";
    const std::string consequence = ". A file holds the text of each of its value nodes: one that lacked a text would load as a whole network, in which the literal of that node "
                                    "could get a second node.";

    SUBCASE("after a load that was refused within the value section")
    {
        // The third chunk, the language-tagged strings, is refused, and the
        // load has read the adjacency and the two chunks ahead of it by
        // then: one value node is left without its text.
        rewrite_values(saved, written, [](zelph::network::ValueChunk::Builder chunk)
                       {
            if (chunk.getChunkIndex() == 2) chunk.getTags().set(0, "DE"); });

        zelph::io::OutputCollector  collector;
        zelph::console::Interactive interactive(collector.sink());
        CHECK_THROWS(interactive.process(".load \"" + written.string() + "\""));
        CHECK(interactive.graph()->literal_count() == 3);

        const std::string refusal = "Refused to save to '" + target.string() + "': the save would write 1 value node without its text, since the last load was refused after it "
                                                                               "had discarded the network of the session, and the graph holds only what that load had read"
                                  + consequence;
        CHECK_THROWS_WITH(interactive.process(".save \"" + target.string() + "\""), doctest::Contains(refusal.c_str()));
        CHECK(read_file(target) == "an earlier network");
    }
    SUBCASE("a view that a program loads through the library")
    {
        Zelph                    z([](const zelph::io::OutputEvent&) {});
        Zelph::BinChunkSelection selection;
        selection.values_explicit = true;
        std::string texts;
        std::size_t textless = 0;
        SUBCASE("without the value section")
        {
            texts    = "the save would write 4 value nodes without their texts, since the network was loaded with 0 of the 3 chunks of the value section of its file";
            textless = 4;
        }
        SUBCASE("with one chunk of it")
        {
            selection.values = {1};
            texts            = "the save would write 3 value nodes without their texts, since the network was loaded with 1 of the 3 chunks of the value section of its file";
            textless         = 3;
        }
        z.load_from_file(saved.string(), selection, false);
        CHECK(z.literal_count() == 4 - textless);
        CHECK_THROWS_WITH_AS(z.save_to_file(target.string()), ("Refused to save to '" + target.string() + "': " + texts + consequence).c_str(), std::runtime_error);
        CHECK(read_file(target) == "an earlier network");
    }
    SUBCASE("a view with every text is saved, and its file is the network")
    {
        {
            Zelph                    z([](const zelph::io::OutputEvent&) {});
            Zelph::BinChunkSelection selection;
            z.load_from_file(saved.string(), selection, false);
            CHECK_NOTHROW(z.save_to_file(target.string()));
        }
        CHECK(read_file(target) == read_file(saved));
    }
    fs::remove(saved);
    fs::remove(written);
    fs::remove(target);
}

// The one way from a view to a save that a session has by its own commands:
// `.save` is blocked in a partial view, and a dump that is imported into the
// view adds to the graph and ends the partial mode of the session. The value
// nodes of the view stay without their texts through the import, so the save
// that follows is refused for them, with the chunks that the load of the
// view read as the reason.
TEST_CASE("value nodes: a dump imported into a view without the value section leaves a network that is not saved")
{
    namespace dump_lines  = zelph::test::wikidata_dump;
    const fs::path saved  = fs::temp_directory_path() / "zelph_value_nodes_dump_view_saved.bin";
    const fs::path target = fs::temp_directory_path() / "zelph_value_nodes_dump_view_target.bin";
    const fs::path dump   = dump_lines::write_lines("zelph_value_nodes_dump_view", {dump_lines::entity("Q1", dump_lines::text("en", "one"), dump_lines::claim("P31", "Q2"))});
    fs::remove(saved);
    {
        zelph::io::OutputCollector  collector;
        zelph::console::Interactive interactive(collector.sink());
        build_values(interactive);
        interactive.process(".save \"" + saved.string() + "\"");
    }
    std::ofstream(target, std::ios::binary) << "an earlier network";

    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    interactive.process(".load-partial \"" + saved.string() + "\" values=none");
    CHECK_THROWS_WITH(interactive.process(".save \"" + target.string() + "\""), doctest::Contains("Blocked in partial load mode"));

    interactive.process(".load \"" + dump.string() + "\"");
    CHECK(dump_lines::entity_node(interactive, "Q1") != 0);
    const std::string refusal = "Refused to save to '" + target.string() + "': the save would write 4 value nodes without their texts, since the network was loaded with 0 of the 3 chunks "
                                                                           "of the value section of its file. A file holds the text of each of its value nodes";
    CHECK_THROWS_WITH(interactive.process(".save \"" + target.string() + "\""), doctest::Contains(refusal.c_str()));
    CHECK(read_file(target) == "an earlier network");
    // Nor is a value node created in it.
    CHECK_THROWS_WITH(interactive.graph()->literal("new", xsd_string), doctest::Contains("the network was loaded with 0 of the 3 chunks of the value section of its file"));

    fs::remove(saved);
    fs::remove(target);
    dump_lines::remove_dump(dump);
}

namespace
{
    // The network of the three cases below: more nodes than a chunk holds, so
    // that each side of the adjacency takes two chunks, and behind them all,
    // where a save puts the value nodes, three of them. The statements over
    // the three stand in the first chunk. The nodes that fill it are created
    // through the library, as in the other cases that need a second chunk.
    struct StatementsAhead
    {
        Node population{0}; // the object of one statement
        Node founded{0};    // the object of two statements
        Node motto{0};      // the subject of a statement
    };

    // Saves that network to `file`, with the first `in_first_chunk` of the
    // value nodes at the end of the first chunk of each side.
    StatementsAhead save_statements_ahead(const fs::path& file, const std::size_t in_first_chunk)
    {
        zelph::io::OutputCollector  collector;
        zelph::console::Interactive interactive(collector.sink());
        auto* const                 graph = interactive.graph();
        const StatementsAhead       values{graph->literal("1910683", xsd_integer), graph->literal("0808", xsd + "gYear"), graph->literal("Tor zur Welt", lang_string, "de")};

        const Node hamburg = graph->node("hamburg");
        graph->fact(hamburg, graph->node("population"), {values.population});
        graph->fact(hamburg, graph->node("founded"), {values.founded});
        graph->fact(graph->node("altona"), graph->node("founded"), {values.founded});
        graph->fact(values.motto, graph->node("motto-of"), {hamburg});
        graph->fact(hamburg, graph->node("twin"), {graph->node("chicago")});

        while (graph->node_map_state().entries + in_first_chunk < zelph::network::serialization::chunk_entries)
            graph->var();
        interactive.process(".save \"" + file.string() + "\"");
        collector.clear();
        interactive.process(".stat-file \"" + file.string() + "\"");
        REQUIRE(any_output_contains(collector, "Left Chunks: 2"));
        REQUIRE(any_output_contains(collector, "Right Chunks: 2"));
        REQUIRE(any_output_contains(collector, "Value Chunks: 3"));
        return values;
    }

    // What refuses the save of a network to `target`; `texts` says how many
    // value nodes lack their texts, and why.
    std::string textless_save_refusal(const fs::path& target, const std::string& texts)
    {
        return "Refused to save to '" + target.string() + "': the save would write " + texts
             + ". A file holds the text of each of its value nodes: one that lacked a text would load as a whole network, in which the literal of that node could get a "
               "second node.";
    }
}

// The value nodes stand last in both sections of the adjacency, so in a file
// of more than a million nodes they stand in the last chunk of each, and a
// view of the first chunks holds the statements over them without the nodes:
// an id among the neighbours of a statement is all that the view has of such
// a value node, neither its adjacency nor its text. The load counts the value
// nodes whose adjacency it read, and that count does not see the others. A
// save that went by the count alone wrote their statements, and the file
// loaded as a whole network without a word about a missing text, in which the
// statements answered `"??"^^??` and literal() made a second node for a
// literal of the first file. A save therefore refuses for each value node
// without its text whose id it would write, wherever the id stands, and names
// their number, each of them counted once.
//
// The way of a session from the view to the save is the one of the case
// above. Here the first chunk of each side ends with the first value node, so
// that the view holds one of the three itself and statements over all.
TEST_CASE("value nodes: a save refuses statements over value nodes that the network does not hold" * doctest::test_suite("slow"))
{
    namespace dump_lines  = zelph::test::wikidata_dump;
    const fs::path saved  = fs::temp_directory_path() / "zelph_value_nodes_ahead_saved.bin";
    const fs::path target = fs::temp_directory_path() / "zelph_value_nodes_ahead_target.bin";
    const fs::path dump   = dump_lines::write_lines("zelph_value_nodes_ahead", {dump_lines::entity("Q1", dump_lines::text("en", "one"), dump_lines::claim("P31", "Q2"))});
    const auto     values = save_statements_ahead(saved, 1);
    std::ofstream(target, std::ios::binary) << "an earlier network";

    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    auto* const                 graph = interactive.graph();
    interactive.process(".load-partial \"" + saved.string() + "\" left=0 right=0 values=none");
    fs::remove(saved);

    // The load counts the one value node it holds, and an answer shows the
    // others in the same form.
    CHECK(graph->exists(values.population));
    CHECK_FALSE(graph->exists(values.founded));
    CHECK_FALSE(graph->exists(values.motto));
    CHECK(any_event_contains(collector, "Value nodes without their texts: 1 (the load read 0 of the 3 chunks of the value section)"));
    CHECK(answer_of(collector, interactive, "hamburg population X") == "hamburg population \"??\"^^??");
    CHECK(answer_of(collector, interactive, "hamburg founded X") == "hamburg founded \"??\"^^??");
    CHECK(answer_of(collector, interactive, "X motto-of hamburg") == "\"??\"^^?? motto-of hamburg");

    interactive.process(".load \"" + dump.string() + "\"");
    const std::string reason = ", since the network was loaded with 0 of the 3 chunks of the value section of its file";
    CHECK_THROWS_WITH(interactive.process(".save \"" + target.string() + "\""),
                      doctest::Contains(textless_save_refusal(target, "3 value nodes without their texts" + reason).c_str()));
    CHECK(read_file(target) == "an earlier network");

    // A save of selected predicates is refused for the value nodes it keeps,
    // here the one that both statements of `founded` name, and writes where
    // it keeps none.
    CHECK_THROWS_WITH(interactive.process(".save-predicates \"" + target.string() + "\" founded"),
                      doctest::Contains(textless_save_refusal(target, "1 value node without its text" + reason).c_str()));
    CHECK(read_file(target) == "an earlier network");
    CHECK_NOTHROW(interactive.process(".save-predicates \"" + target.string() + "\" twin"));
    interactive.process(".load \"" + target.string() + "\"");
    CHECK(answer_of(collector, interactive, "hamburg P X") == "hamburg twin chicago");

    fs::remove(target);
    dump_lines::remove_dump(dump);
}

// A program that loads such a view through the library is in no partial mode,
// and it may load one side of the adjacency alone. The left side of a
// statement names its subject, and the right side its subject and its
// objects, so each side names value nodes by itself. And a value node whose
// text was read has it for a statement as well, although the view does not
// hold the node: what the save asks for is the text.
TEST_CASE("value nodes: a save reads both sides of a statement for value nodes without their texts" * doctest::test_suite("slow"))
{
    const fs::path saved  = fs::temp_directory_path() / "zelph_value_nodes_ahead_sides.bin";
    const fs::path target = fs::temp_directory_path() / "zelph_value_nodes_ahead_sides_target.bin";
    save_statements_ahead(saved, 1);
    std::ofstream(target, std::ios::binary) << "an earlier network";

    const auto refused = [&](const std::vector<std::uint32_t>& left, const std::vector<std::uint32_t>& right, const std::vector<std::uint32_t>& values, const std::string& texts)
    {
        CAPTURE(texts);
        Zelph::BinChunkSelection selection;
        selection.left            = left;
        selection.right           = right;
        selection.values          = values;
        selection.left_explicit   = true;
        selection.right_explicit  = true;
        selection.values_explicit = true;
        Zelph z([](const zelph::io::OutputEvent&) {});
        z.load_from_file(saved.string(), selection, false);
        CHECK_THROWS_WITH_AS(z.save_to_file(target.string()), textless_save_refusal(target, texts).c_str(), std::runtime_error);
        CHECK(read_file(target) == "an earlier network");
    };
    const std::string none = ", since the network was loaded with 0 of the 3 chunks of the value section of its file";
    const std::string one  = ", since the network was loaded with 1 of the 3 chunks of the value section of its file";

    // Both sides with the chunk of xsd:gYear, which holds the text of the
    // value node that two statements name.
    refused({0}, {0}, {1}, "2 value nodes without their texts" + one);
    // The view of one side holds the first value node by that side.
    refused({0}, {}, {}, "2 value nodes without their texts" + none);
    refused({}, {0}, {}, "3 value nodes without their texts" + none);

    fs::remove(saved);
    fs::remove(target);
}

// An engine without value nodes loads a file with a value section and saves
// it without the section and without the literal counter, with the value
// nodes in the adjacency. A load refuses such a file at the first of them,
// and a view that leaves out the chunks in which they stand is loaded. By its
// header the file lacks nothing, and the value store of the view has never
// held a value, so neither says that a text is missing: the statements do.
TEST_CASE("value nodes: a save refuses the statements over value nodes in a view of an older engine's file" * doctest::test_suite("slow"))
{
    const fs::path saved  = fs::temp_directory_path() / "zelph_value_nodes_ahead_newer.bin";
    const fs::path older  = fs::temp_directory_path() / "zelph_value_nodes_ahead_older.bin";
    const fs::path target = fs::temp_directory_path() / "zelph_value_nodes_ahead_older_target.bin";
    save_statements_ahead(saved, 0);
    rewrite_values(saved, older, [](zelph::network::ValueChunk::Builder) {}, [](zelph::network::ZelphImpl::Builder header)
                   {
        header.setLiteralCounter(0);
        header.setValueChunkCount(0); });
    fs::remove(saved);
    std::ofstream(target, std::ios::binary) << "an earlier network";

    Zelph::BinChunkSelection selection;
    selection.left           = {0};
    selection.right          = {0};
    selection.left_explicit  = true;
    selection.right_explicit = true;
    Zelph z([](const zelph::io::OutputEvent&) {});
    z.load_from_file(older.string(), selection, false);
    fs::remove(older);
    CHECK_THROWS_WITH_AS(z.save_to_file(target.string()),
                         textless_save_refusal(target, "3 value nodes without their texts, since the file that the network was loaded from holds no value for them").c_str(),
                         std::runtime_error);
    CHECK(read_file(target) == "an earlier network");
    fs::remove(target);
}

// A view may take the two sides of the adjacency from different chunks, and
// then the right side names a value node below the ones that the left side
// named before it: the slots that the left side gave stand in the order of
// their numbers, and the one of the late node behind them. The load puts
// them in order once it has read its chunks. Each side has to stay with the
// node it was read for, and each text with its node, or the view would show
// the statements of one literal under another.
//
// The network is the one of the cases above, with the first of its three
// value nodes at the end of the first chunk of each side and the other two
// in the second.
TEST_CASE("value nodes: a view that reads the sides of the adjacency from different chunks holds each value node at the slot of its number" * doctest::test_suite("slow"))
{
    const fs::path saved  = fs::temp_directory_path() / "zelph_value_nodes_sides_apart.bin";
    const auto     values = save_statements_ahead(saved, 1);

    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    auto* const                 graph = interactive.graph();
    // The left sides of the second chunk, which holds the value nodes with
    // the numbers 1 and 2, and then the right sides of the first, which ends
    // with the value node of the number 0.
    interactive.process(".load-partial \"" + saved.string() + "\" left=1 right=0");
    fs::remove(saved);

    const auto state = graph->value_node_state();
    CHECK(state.slots == 3);
    CHECK(state.direct == 3);
    CHECK(state.blocks == 0);
    CHECK(state.entries == 3);
    CHECK(state.records == 3);

    // A node exists by its left side.
    CHECK_FALSE(graph->exists(values.population));
    CHECK(graph->exists(values.founded));
    CHECK(graph->exists(values.motto));

    // The left side of each of the two is the one it had: `founded` is the
    // object of two statements, and `motto` the subject of one.
    CHECK(graph->right_count(values.founded) == 2);
    CHECK(graph->right_count(values.motto) == 1);
    CHECK(graph->left_count(values.founded) == 0);
    CHECK(graph->right_count(values.population) == 0);

    CHECK(parts_of(graph, values.population).lexical == "1910683");
    CHECK(parts_of(graph, values.founded).lexical == "0808");
    CHECK(parts_of(graph, values.motto).lexical == "Tor zur Welt");
    CHECK(parts_of(graph, values.motto).lang == "de");
    CHECK(graph->find_literal("0808", xsd + "gYear") == values.founded);
    CHECK_FALSE(any_event_contains(collector, "Value nodes without their texts"));

    // The walk over all nodes gives the two that exist, once each.
    std::size_t listed = 0;
    for (const Node node : graph->get_all_nodes_view())
        if (Zelph::is_literal(node))
        {
            CHECK((node == values.founded || node == values.motto));
            ++listed;
        }
    CHECK(listed == 2);
}

namespace
{
    // A value node of the network of the cases below, with the two
    // statements that hold it.
    struct Spanned
    {
        Held value;
        Node as_object{0};  // the statement `sN p value`
        Node as_subject{0}; // the statement `value r t`
    };

    // The network of the cases below: `numbers` literals "v0", "v1", ... of
    // two datatypes that take turns, each the object of a statement of its
    // own and the subject of another, apart from those whose numbers
    // `removed` names, which no statement holds and which .cleanup removes
    // ahead of the save; and as many further nodes as put the first `low`
    // value nodes of the file at the end of the first chunk of each side of
    // the adjacency and the others into the second. The nodes that fill the
    // first chunk are created through the library, as in the cases above.
    // Returns the value nodes of the file in the order of their numbers.
    std::vector<Spanned> save_values_across_chunks(const fs::path& file, const std::size_t numbers, const std::set<std::size_t>& removed, const std::size_t low)
    {
        zelph::io::OutputCollector  collector;
        zelph::console::Interactive interactive(collector.sink());
        auto* const                 graph = interactive.graph();
        std::vector<Spanned>        held;
        for (std::size_t i = 0; i < numbers; ++i)
        {
            const std::string& datatype = i % 2 == 0 ? xsd_string : xsd_integer;
            const Node         value    = graph->literal("v" + std::to_string(i), datatype);
            REQUIRE(value == (value_class | i));
            if (removed.count(i) != 0) continue;
            const Node as_object  = graph->fact(graph->node("s" + std::to_string(i)), graph->node("p"), {value});
            const Node as_subject = graph->fact(value, graph->node("r"), {graph->node("t")});
            held.push_back({{value, "v" + std::to_string(i), datatype, ""}, as_object, as_subject});
        }
        interactive.process(".cleanup");
        REQUIRE(graph->literal_count() == held.size());
        while (graph->node_map_state().entries + low < zelph::network::serialization::chunk_entries)
            graph->var();
        interactive.process(".save \"" + file.string() + "\"");
        collector.clear();
        interactive.process(".stat-file \"" + file.string() + "\"");
        REQUIRE(any_output_contains(collector, "Left Chunks: 2"));
        REQUIRE(any_output_contains(collector, "Right Chunks: 2"));
        REQUIRE(any_output_contains(collector, "Value Chunks: 2"));
        return held;
    }

    std::set<Node> nodes_of(const zelph::network::adjacency_set& adjacency)
    {
        return std::set<Node>(adjacency.begin(), adjacency.end());
    }

    // What a network holds of the value nodes `held` of such a file after a
    // load that read every text, the left sides of those from `left_first`
    // up to `left_last` in the order of their numbers, and the right sides
    // of those from `right_first` up to `right_last`: the text of each,
    // found by its content under its id; each side that was read, with the
    // statements of this very value node on it, and no edge on a side that
    // was not; and the node itself exactly where its left side was read.
    // Every other one is no node: it is not counted, and no walk over the
    // nodes meets it.
    void check_texts_beyond_adjacency(const Zelph* const graph, const std::vector<Spanned>& held, const std::size_t left_first, const std::size_t left_last, const std::size_t right_first, const std::size_t right_last, const bool texts = true)
    {
        CHECK(graph->literal_count() == (texts ? held.size() : 0));
        std::set<Node> existing;
        for (std::size_t i = 0; i < held.size(); ++i)
        {
            const Held& value = held[i].value;
            CAPTURE(value.lexical);
            const bool left  = i >= left_first && i < left_last;
            const bool right = i >= right_first && i < right_last;
            CHECK(graph->exists(value.node) == left);
            if (texts)
            {
                CHECK(graph->find_literal(value.lexical, value.datatype) == value.node);
                CHECK(parts_of(graph, value.node).lexical == value.lexical);
                CHECK(parts_of(graph, value.node).datatype == value.datatype);
            }
            else
            {
                // A load that left the value section out holds no text.
                CHECK(graph->find_literal(value.lexical, value.datatype) == 0);
                CHECK_FALSE(graph->literal_parts(value.node).has_value());
            }
            // The left side of a value node holds both of its statements,
            // and the right side the one it is the subject of.
            CHECK(nodes_of(graph->get_right(value.node)) == (left ? std::set<Node>{held[i].as_object, held[i].as_subject} : std::set<Node>{}));
            CHECK(nodes_of(graph->get_left(value.node)) == (right ? std::set<Node>{held[i].as_subject} : std::set<Node>{}));
            if (left) existing.insert(value.node);
        }
        std::set<Node> listed;
        std::size_t    all = 0;
        for (const Node node : graph->get_all_nodes_view())
        {
            ++all;
            if (Zelph::is_literal(node)) CHECK(listed.insert(node).second);
        }
        CHECK(listed == existing);
        CHECK(all == graph->count());
    }

    // The cases themselves, for a file of `numbers` literals without those
    // of `removed`, with the first `low` value nodes in the first chunk of
    // each side: `direct` and `blocks` are what the slots of such a network
    // keep (Network::value_node_state).
    void check_views_of_texts_beyond_adjacency(const std::string& name, const std::size_t numbers, const std::set<std::size_t>& removed, const std::size_t low, const std::uint64_t direct, const std::size_t blocks)
    {
        namespace dump_lines = zelph::test::wikidata_dump;
        const fs::path file  = fs::temp_directory_path() / ("zelph_value_nodes_" + name + ".bin");
        const fs::path saved = fs::temp_directory_path() / ("zelph_value_nodes_" + name + "_saved.bin");
        const fs::path again = fs::temp_directory_path() / ("zelph_value_nodes_" + name + "_again.bin");
        const fs::path dump  = dump_lines::write_lines("zelph_value_nodes_" + name, {dump_lines::entity("Q1", dump_lines::text("en", "one"), dump_lines::claim("P31", "Q2"))});
        fs::remove(saved);
        fs::remove(again);
        const std::vector<Spanned> held = save_values_across_chunks(file, numbers, removed, low);
        const std::size_t          all  = held.size();
        REQUIRE(low < all);

        const auto check_state = [&](const Zelph* const graph, const std::size_t entries, const bool texts = true)
        {
            const auto state = graph->value_node_state();
            CHECK(state.slots == all);
            CHECK(state.records == (texts ? all : 0));
            CHECK(state.entries == entries);
            CHECK(state.direct == direct);
            CHECK(state.blocks == blocks);
        };

        // The view of the first chunk of each side: the adjacency of the
        // first value nodes, and every text.
        {
            zelph::io::OutputCollector  collector;
            zelph::console::Interactive interactive(collector.sink());
            auto* const                 graph = interactive.graph();
            interactive.process(".load-partial \"" + file.string() + "\" left=0 right=0");
            check_texts_beyond_adjacency(graph, held, 0, low, 0, low);
            // The array of the adjacency ends behind the last value node
            // whose adjacency the view read.
            check_state(graph, low);
            CHECK_FALSE(any_event_contains(collector, "Value nodes without their texts"));

            // A statement over a literal whose node the view does not hold
            // is refused, as before the text of the node was read.
            const Node outside = held.back().value.node;
            CHECK_THROWS_WITH(graph->fact(graph->node("x"), graph->node("q"), {outside}), doctest::Contains(("requested left node " + std::to_string(outside) + " does not exist").c_str()));
            CHECK_FALSE(graph->exists(outside));
        }

        // The same view, a dump imported into it, which ends the partial
        // mode of the session, and a save: the file holds every text and
        // the adjacency of the first value nodes.
        {
            zelph::io::OutputCollector  collector;
            zelph::console::Interactive interactive(collector.sink());
            interactive.process(".load-partial \"" + file.string() + "\" left=0 right=0");
            interactive.process(".load \"" + dump.string() + "\"");
            REQUIRE(dump_lines::entity_node(interactive, "Q1") != 0);
            CHECK_NOTHROW(interactive.process(".save \"" + saved.string() + "\""));
        }
        // The load of that whole file holds what the view held, and is no
        // view: .cleanup removes the nodes without a statement, which are
        // the ones that fill the first chunk, and the network is saved.
        Node kept = 0;
        {
            zelph::io::OutputCollector  collector;
            zelph::console::Interactive interactive(collector.sink());
            auto* const                 graph = interactive.graph();
            interactive.process(".load \"" + saved.string() + "\"");
            check_texts_beyond_adjacency(graph, held, 0, low, 0, low);
            check_state(graph, low);
            const Node before = graph->count();

            CHECK_NOTHROW(interactive.process(".cleanup"));
            check_texts_beyond_adjacency(graph, held, 0, low, 0, low);
            CHECK(graph->count() < before);
            // The subject, the statement and the value node of each of the
            // first statements are still there.
            CHECK(graph->count() > 3 * low);
            CHECK(answer_of(collector, interactive, "s0 p X") == "s0 p \"v0\"^^xsd:string");

            collector.clear();
            CHECK_NOTHROW(interactive.process(".save \"" + again.string() + "\""));
            kept = graph->count();
            CHECK(any_event_contains(collector, "left size=" + std::to_string(kept) + ", right size=" + std::to_string(kept)));
        }
        // The file of that save is the network: the nodes it counted, and
        // the first statement with its literal.
        {
            zelph::io::OutputCollector  collector;
            zelph::console::Interactive interactive(collector.sink());
            interactive.process(".load \"" + again.string() + "\"");
            CHECK(interactive.graph()->count() == kept);
            check_texts_beyond_adjacency(interactive.graph(), held, 0, low, 0, low);
            CHECK(answer_of(collector, interactive, "s0 p X") == "s0 p \"v0\"^^xsd:string");
        }
        fs::remove(saved);
        fs::remove(again);

        // The view of the second chunk of each side: the adjacency of the
        // last value nodes, which the load reads ahead of every text. The
        // value nodes below them come behind them, and the array of the
        // adjacency reaches up to the last slot, with an entry without
        // sides for each of the first value nodes.
        {
            zelph::io::OutputCollector  collector;
            zelph::console::Interactive interactive(collector.sink());
            auto* const                 graph = interactive.graph();
            interactive.process(".load-partial \"" + file.string() + "\" left=1 right=1");
            check_texts_beyond_adjacency(graph, held, low, all, low, all);
            check_state(graph, all);
            CHECK(graph->count() == all - low);
            CHECK_THROWS(graph->fact(held.back().value.node, held.back().value.node, {held.front().value.node}));
            CHECK_FALSE(graph->exists(held.front().value.node));
        }
        // The left sides of the second chunk and then the right sides of
        // the first: the value nodes of the first chunk come behind those
        // of the second, with one side each. Each of them stands at the
        // slot of its number with the side that was read for it and with
        // its text, so the view holds no value node without its text; the
        // last value nodes exist, by their left sides, and the first do
        // not.
        {
            zelph::io::OutputCollector  collector;
            zelph::console::Interactive interactive(collector.sink());
            auto* const                 graph = interactive.graph();
            interactive.process(".load-partial \"" + file.string() + "\" left=1 right=0");
            check_texts_beyond_adjacency(graph, held, low, all, 0, low);
            check_state(graph, all);
            CHECK_FALSE(any_event_contains(collector, "Value nodes without their texts"));
        }
        // The same two sides without the value section: a load that is told
        // of no value assumes no slot, so the right sides of the first
        // value nodes are late entries in each of the three files, and the
        // only late thing of the load. The end of the load gives them their
        // slots below the entries of the last value nodes, which move up,
        // and the store keeps no record.
        {
            zelph::io::OutputCollector  collector;
            zelph::console::Interactive interactive(collector.sink());
            auto* const                 graph = interactive.graph();
            interactive.process(".load-partial \"" + file.string() + "\" left=1 right=0 values=none");
            check_texts_beyond_adjacency(graph, held, low, all, 0, low, false);
            check_state(graph, all, false);
            CHECK(any_event_contains(collector, "Value nodes without their texts: " + std::to_string(all) + " (the load read 0 of the 2 chunks of the value section)"));
        }
        // A program that loads the view of the second chunks through the
        // library is in no partial mode and saves it: the file holds the
        // adjacency of the last value nodes and every text, and its whole
        // load the same nodes.
        {
            Zelph                    z([](const zelph::io::OutputEvent&) {});
            Zelph::BinChunkSelection selection;
            selection.left           = {1};
            selection.right          = {1};
            selection.left_explicit  = true;
            selection.right_explicit = true;
            z.load_from_file(file.string(), selection, false);
            check_texts_beyond_adjacency(&z, held, low, all, low, all);
            REQUIRE_NOTHROW(z.save_to_file(saved.string()));
        }
        {
            zelph::io::OutputCollector  collector;
            zelph::console::Interactive interactive(collector.sink());
            auto* const                 graph = interactive.graph();
            interactive.process(".load \"" + saved.string() + "\"");
            check_texts_beyond_adjacency(graph, held, low, all, low, all);
            check_state(graph, all);
            CHECK(graph->count() == all - low);
        }
        fs::remove(saved);
        fs::remove(file);
        dump_lines::remove_dump(dump);
    }
}

// A view holds the text of every value node of its file, unless it leaves
// chunks of the value section out, and the adjacency of those alone whose
// chunks it reads. The two stand at the same slots, in two arrays, so a view
// that holds the texts of many value nodes and the adjacency of a few has
// slots without an entry of the adjacency: those behind the end of that
// array, and those that an entry without sides fills below its end. A value
// node of such a slot does not exist. Were the entry of one of these slots
// an entry with two empty sides, the network would hold a value node that it
// does not count: a statement over it would be written, .cleanup of the
// network loaded from the saved view would remove it and count the nodes
// below zero, and the save behind that would write an empty file and say
// that it saved the network.
//
// A load reaches the slots in three ways, and the cases below take each of
// them through the view of the first chunks, the session from that view to a
// saved file, its load, .cleanup and a second save, and through the view of
// the last chunks, which reads the adjacency of the last value nodes ahead of
// every text. Here the file holds a value for every number below its literal
// counter, so the load gives each number the slot that equals it before it
// reads a chunk.
TEST_CASE("value nodes: a value node whose text a view holds without its adjacency is no node, in a file with every number" * doctest::test_suite("slow"))
{
    check_views_of_texts_beyond_adjacency("texts_beyond_all", 16, {}, 6, 16, 0);
}

// The same for a file that lacks four of its sixteen numbers: the load gives
// a slot to each value node as it meets it, and the values of the second
// datatype come below those of the first, so they are late numbers that the
// end of the load puts in their place. In the view of the last chunks, the
// entries of the adjacency move up with that, past a slot each for the value
// nodes below them.
TEST_CASE("value nodes: a value node whose text a view holds without its adjacency is no node, in a file that lacks numbers" * doctest::test_suite("slow"))
{
    check_views_of_texts_beyond_adjacency("texts_beyond_gaps", 16, {2, 5, 8, 11}, 6, 2, 1);
}

// And for a file that lacks two of its 64 numbers: the load gives each
// number the slot that equals it, as for a file with every number, and
// closes the slots of the two at its end, which moves the entries and the
// records above them down.
TEST_CASE("value nodes: a value node whose text a view holds without its adjacency is no node, in a file that lacks a few numbers" * doctest::test_suite("slow"))
{
    check_views_of_texts_beyond_adjacency("texts_beyond_few", 64, {20, 41}, 30, 20, 1);
}

// A view may hold one side of the adjacency alone, and a program that loads
// such a view through the library and saves it writes a file with that side
// alone. A whole load of the file is no partial load, so every command is
// open on the network it leaves, whose value nodes hold one side like every
// node of it. The counts of absent sides cover the array of value nodes as
// they cover the node map: a value node that is removed takes its absent
// side out of them, or the network would count a node less than it holds
// and a save would lay out a section with an entry too few. And a node
// exists by its left side: the walk over the value nodes gives those with a
// left side and no other, or .cleanup would remove nodes that the view of
// the right sides does not hold.
TEST_CASE("value nodes: a file of one side of the adjacency loads whole, and its value nodes are removed and saved like the others")
{
    const fs::path whole = fs::temp_directory_path() / "zelph_value_nodes_sides_whole.bin";
    const fs::path view  = fs::temp_directory_path() / "zelph_value_nodes_sides_view.bin";
    const fs::path again = fs::temp_directory_path() / "zelph_value_nodes_sides_again.bin";
    fs::remove(whole);
    fs::remove(view);
    fs::remove(again);

    Node        held = 0, loose = 0;
    std::size_t nodes = 0;
    {
        zelph::io::OutputCollector  collector;
        zelph::console::Interactive interactive(collector.sink());
        auto* const                 graph = interactive.graph();
        held                              = graph->literal("held", xsd_string);
        // No statement holds this one, so .cleanup removes it.
        loose = graph->literal("loose", xsd_string);
        graph->fact(graph->node("a"), graph->node("p"), {held});
        nodes = graph->count();
        interactive.process(".save \"" + whole.string() + "\"");
    }

    bool left = false;
    SUBCASE("the left sides")
    {
        left = true;
    }
    SUBCASE("the right sides")
    {
        left = false;
    }
    {
        // The view holds every text, so it is saved.
        Zelph                    z([](const zelph::io::OutputEvent&) {});
        Zelph::BinChunkSelection selection;
        (left ? selection.right_explicit : selection.left_explicit) = true;
        z.load_from_file(whole.string(), selection, false);
        z.save_to_file(view.string());
    }
    fs::remove(whole);

    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    auto* const                 graph = interactive.graph();
    interactive.process(".load \"" + view.string() + "\"");
    fs::remove(view);

    // A node exists by its left side: the file of the right sides holds
    // none, and that of the left sides each.
    const auto listed = [&]
    {
        std::vector<Node> all;
        for (const Node n : graph->get_all_nodes_view())
            all.push_back(n);
        return all;
    };
    CHECK(graph->count() == (left ? nodes : 0));
    CHECK(listed().size() == graph->count());
    CHECK(graph->exists(held) == left);
    CHECK(graph->exists(loose) == left);
    CHECK(graph->literal_count() == 2);

    // .cleanup removes the value node that nothing holds from the left
    // sides, and finds no node in the right sides.
    CHECK_NOTHROW(interactive.process(".cleanup"));
    CHECK_FALSE(graph->exists(loose));
    CHECK(graph->literal_count() == (left ? 1 : 2));
    CHECK(graph->find_literal("loose", xsd_string) == (left ? Node{0} : loose));
    CHECK(listed().size() == graph->count());

    // The save lays out both sections from the counts: one side holds every
    // entry that is left, and the other none.
    collector.clear();
    CHECK_NOTHROW(interactive.process(".save \"" + again.string() + "\""));
    const std::size_t entries = left ? graph->count() : nodes;
    CHECK(any_event_contains(collector, left ? "left size=" + std::to_string(entries) + ", right size=0" : "left size=0, right size=" + std::to_string(entries)));
    collector.clear();
    interactive.process(".stat-file \"" + again.string() + "\"");
    CHECK(any_output_contains(collector, "Chunk Directory: matches the file"));
    fs::remove(again);
}

// --- what a load refuses -----------------------------------------------------------

// The literal counter of a file bounds the ids of its value nodes: the
// loaded network numbers its value nodes on from the counter, so a value node
// of the file from the counter upward would share its id with one that is
// created later. An id from the counter upward is refused, and so is every
// id of the class in a file whose header records no counter. A network without value nodes
// writes such a header, and its file holds no id of the class. The file
// that holds one beside it is what an engine without value nodes saves from
// a network that it loaded with value nodes: it writes them without their
// texts and without the counter, and the refusal names that engine.
//
// The tests write the file from a saved network, with the id of a named node
// replaced by one of the class of value nodes. Such a node has an entry on
// both sides, and each side refuses it by itself: a complete load meets it
// on the left side, which it reads first, and only a load that leaves this
// side out meets it on the right.
TEST_CASE("value nodes: a load refuses an id of the class of value nodes that is not below the literal counter")
{
    const fs::path saved   = fs::temp_directory_path() / "zelph_value_nodes_saved_for_rewrite.bin";
    const fs::path written = fs::temp_directory_path() / "zelph_value_nodes_in_adjacency.bin";
    fs::remove(saved);
    fs::remove(written);

    Node        value = 0;
    std::string refusal;
    SUBCASE("in a file without a counter")
    {
        value = value_class | 5;
        {
            zelph::io::OutputCollector  collector;
            zelph::console::Interactive interactive(collector.sink());
            interactive.process("a p b");
            interactive.process(".save \"" + saved.string() + "\"");
            const Node b = interactive.graph()->get_node("b");
            REQUIRE(b != 0);
            rewrite_adjacency(saved, written, [&](const Node id)
                              { return id == b ? value : id; });
        }
        refusal = "The file holds node " + std::to_string(value) + ", whose id is of the class of value nodes (literals), but its header records no literal counter, "
                                                                   "below which every value node of a file lies. An engine without value nodes writes such a file when it "
                                                                   "saves a network that it loaded from a file with a value section: it writes the value nodes without "
                                                                   "their texts and without the counter. ";
    }
    SUBCASE("at the counter of the file")
    {
        // The file holds four value nodes, with the sequence numbers 0 to 3,
        // and the counter 4: the first id that is none of its nodes.
        value = value_class | 4;
        {
            zelph::io::OutputCollector  collector;
            zelph::console::Interactive interactive(collector.sink());
            build_values(interactive);
            interactive.process(".save \"" + saved.string() + "\"");
            const Node a = interactive.graph()->get_node("a");
            REQUIRE(a != 0);
            rewrite_adjacency(saved, written, [&](const Node id)
                              { return id == a ? value : id; });
        }
        refusal = "The file holds node " + std::to_string(value) + ", whose id is of the class of value nodes (literals) with the sequence number 4, but its header gives 4 "
                                                                   "as the literal counter, below which every value node of a file lies. ";
    }
    fs::remove(saved);
    refusal += "The previous network was already discarded -- use .new to start over";

    // The left side, which a complete load reads first, and the right side,
    // which a load without the left side meets.
    for (const std::string& load : {".load \"" + written.string() + "\"", ".load-partial \"" + written.string() + "\" left=none"})
    {
        CAPTURE(load);
        zelph::io::OutputCollector  collector;
        zelph::console::Interactive interactive(collector.sink());
        auto* const                 graph = interactive.graph();
        interactive.process("c q d");
        CHECK_THROWS_WITH(interactive.process(load), doctest::Contains(refusal.c_str()));

        // The chunks are read once the network of the session is gone, so
        // the refusal comes too late to keep it, as the message says.
        CHECK(graph->get_node("c") == 0);
        CHECK_FALSE(graph->exists(value));
    }
    fs::remove(written);
}

// A chunk of the value section gives positions: the end of each lexical form
// in its text, the place of a tag among its tags, and, through the sequence
// number of a node, a record of the store. A load holds a chunk to what a
// save writes before it follows any of them, and to what the store relies
// on: one value for a node, one node for a literal, a tag in the lowercase a
// value node keeps it in. The tests rewrite the chunks of a saved file into
// what a damaged file, or a writer other than the engine, might hold.
TEST_CASE("value nodes: a load refuses a chunk of the value section that is not what a save writes")
{
    const fs::path saved   = fs::temp_directory_path() / "zelph_value_nodes_saved_chunks.bin";
    const fs::path written = fs::temp_directory_path() / "zelph_value_nodes_rewritten_chunks.bin";
    fs::remove(saved);
    fs::remove(written);
    {
        zelph::io::OutputCollector  collector;
        zelph::console::Interactive interactive(collector.sink());
        build_values(interactive);
        interactive.process(".save \"" + saved.string() + "\"");
    }

    // The three chunks: xsd:string with two values, xsd:integer and
    // rdf:langString with one each.
    using Chunk = zelph::network::ValueChunk::Builder;
    std::function<void(Chunk)>                              change;
    std::function<void(zelph::network::ZelphImpl::Builder)> header_change;
    std::string                                             reason;
    std::string                                             load = ".load";
    // The chunk that the load refuses, and how many of its values the store
    // took before the refusal: none, unless the refusal is the store's.
    std::size_t refused_chunk = 0;
    std::size_t entered_of_it = 0;

    SUBCASE("the end of a lexical form behind the text")
    {
        change = [](Chunk chunk)
        {
            if (chunk.getChunkIndex() == 0) chunk.getEnds().set(1, 11);
        };
        reason = "The file holds values chunk 0 in a form that cannot be loaded: the lexical form of node " + std::to_string(value_class | 3)
               + " ends at byte 11 of a text of 10 bytes, and the one before it at byte 5.";
    }
    SUBCASE("the end of a lexical form ahead of the one before it")
    {
        change = [](Chunk chunk)
        {
            if (chunk.getChunkIndex() == 0) chunk.getEnds().set(1, 4);
        };
        reason = "ends at byte 4 of a text of 10 bytes, and the one before it at byte 5.";
    }
    SUBCASE("a text longer than its lexical forms")
    {
        // The last end lies a byte too early, which only the end of the
        // chunk shows: every value before it passes.
        change = [](Chunk chunk)
        {
            if (chunk.getChunkIndex() == 0) chunk.getEnds().set(1, 9);
        };
        reason = "The file holds values chunk 0 in a form that cannot be loaded: its text has 10 bytes, and its lexical forms end at byte 9.";
    }
    SUBCASE("fewer ends than nodes")
    {
        change = [](Chunk chunk)
        {
            if (chunk.getChunkIndex() == 0) chunk.initEnds(1).set(0, 10);
        };
        reason = "The file holds values chunk 0 in a form that cannot be loaded: it holds 2 nodes and the ends of 1 lexical forms.";
    }
    SUBCASE("nodes that are not in ascending order")
    {
        change = [](Chunk chunk)
        {
            if (chunk.getChunkIndex() != 0) return;
            chunk.getNodes().set(0, value_class | 3);
            chunk.getNodes().set(1, value_class);
        };
        reason = "The file holds values chunk 0 in a form that cannot be loaded: node " + std::to_string(value_class) + " does not follow node "
               + std::to_string(value_class | 3) + " in ascending order.";
    }
    SUBCASE("a node that is no value node")
    {
        change = [](Chunk chunk)
        {
            if (chunk.getChunkIndex() == 0) chunk.getNodes().set(0, 7);
        };
        reason = "The file holds values chunk 0 in a form that cannot be loaded: it holds node 7, whose id is not of the class of value nodes.";
    }
    SUBCASE("a node from the literal counter upward")
    {
        // The adjacency of the file holds no such node, so the load meets
        // it in the value section.
        change = [](Chunk chunk)
        {
            if (chunk.getChunkIndex() == 1) chunk.getNodes().set(0, value_class | 4);
        };
        reason        = "The file holds values chunk 1 in a form that cannot be loaded: it holds node " + std::to_string(value_class | 4)
                      + " with the sequence number 4, but the header gives 4 as the literal counter, below which every value node of a file lies.";
        refused_chunk = 1;
    }
    SUBCASE("a node that an earlier chunk gave a value")
    {
        change = [](Chunk chunk)
        {
            if (chunk.getChunkIndex() == 1) chunk.getNodes().set(0, value_class);
        };
        reason        = "The file holds values chunk 1 in a form that cannot be loaded: value node " + std::to_string(value_class) + " stands in the value section twice.";
        refused_chunk = 1;
    }
    SUBCASE("a literal that two nodes hold")
    {
        // The second value of the first chunk gets the text of the first,
        // under the same datatype: "plain" twice.
        change = [](Chunk chunk)
        {
            if (chunk.getChunkIndex() != 0) return;
            const std::string twice = "plainplain";
            chunk.setText(kj::arrayPtr(reinterpret_cast<const kj::byte*>(twice.data()), twice.size()));
        };
        reason = "The file holds values chunk 0 in a form that cannot be loaded: value nodes " + std::to_string(value_class) + " and " + std::to_string(value_class | 3)
               + " hold the same literal, and a literal has a single node.";
        // That two nodes hold one literal is what the content index finds
        // when it takes the second of them: the first is in the store.
        entered_of_it = 1;
    }
    SUBCASE("a tag index beyond the tags of the chunk")
    {
        change = [](Chunk chunk)
        {
            if (chunk.getChunkIndex() == 2) chunk.getTagIndex().set(0, 1);
        };
        reason        = "The file holds values chunk 2 in a form that cannot be loaded: node " + std::to_string(value_class | 2) + " names tag 1 of the 1 the chunk holds.";
        refused_chunk = 2;
    }
    SUBCASE("a tag that is not in lowercase")
    {
        // literal() keeps a tag in lowercase and looks one up in lowercase:
        // under "DE", the node would be found by no lookup, and its literal
        // would get a second node.
        change = [](Chunk chunk)
        {
            if (chunk.getChunkIndex() == 2) chunk.getTags().set(0, "DE");
        };
        reason        = "The file holds values chunk 2 in a form that cannot be loaded: the language tag \"DE\" is not one a value node keeps, which is in lowercase and not empty.";
        refused_chunk = 2;
    }
    SUBCASE("an empty tag")
    {
        change = [](Chunk chunk)
        {
            if (chunk.getChunkIndex() == 2) chunk.getTags().set(0, "");
        };
        reason        = "the language tag \"\" is not one a value node keeps, which is in lowercase and not empty.";
        refused_chunk = 2;
    }
    SUBCASE("a language-tagged string without the index of its tag")
    {
        change = [](Chunk chunk)
        {
            if (chunk.getChunkIndex() == 2) chunk.initTagIndex(0);
        };
        reason        = "The file holds values chunk 2 in a form that cannot be loaded: its values are language-tagged strings, and it names the tags of 0 of its 1 nodes.";
        refused_chunk = 2;
    }
    SUBCASE("tags in a chunk of another datatype")
    {
        change = [](Chunk chunk)
        {
            if (chunk.getChunkIndex() == 1) chunk.initTags(1).set(0, "de");
        };
        reason        = "The file holds values chunk 1 in a form that cannot be loaded: it holds language tags, which only a chunk of the datatype <" + lang_string + "> does.";
        refused_chunk = 1;
    }
    SUBCASE("the index of a tag in a chunk of another datatype")
    {
        // No tag is there for the index to name: a chunk of another
        // datatype holds neither tags nor a tag index.
        change = [](Chunk chunk)
        {
            if (chunk.getChunkIndex() == 1) chunk.initTagIndex(1).set(0, 0);
        };
        reason        = "The file holds values chunk 1 in a form that cannot be loaded: it holds language tags, which only a chunk of the datatype <" + lang_string + "> does.";
        refused_chunk = 1;
    }
    SUBCASE("a chunk without a datatype")
    {
        change = [](Chunk chunk)
        {
            if (chunk.getChunkIndex() == 1) chunk.setDatatype("");
        };
        reason        = "The file holds values chunk 1 in a form that cannot be loaded: it names no datatype.";
        refused_chunk = 1;
    }
    SUBCASE("chunks that are not in the order of the section")
    {
        // The message names the chunk by its place in the section, and the
        // index that the chunk at that place gives.
        change = [](Chunk chunk)
        {
            if (chunk.getChunkIndex() == 1) chunk.setChunkIndex(2);
        };
        reason        = "The file holds values chunk 1 in a form that cannot be loaded: it gives 2 as its index, and the chunks of a section stand in the order of their indices.";
        refused_chunk = 1;
    }

    rewrite_values(saved, written, change, header_change);
    fs::remove(saved);

    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    interactive.process("c q d");
    CHECK_THROWS_WITH(interactive.process(load + " \"" + written.string() + "\""), doctest::Contains((reason + " The previous network was already discarded -- use .new to start over").c_str()));
    fs::remove(written);

    // The value chunks come last, behind every other section, so the file
    // has replaced the network of the session by then, and what the refused
    // load leaves lacks texts: no value node is created in it.
    CHECK(interactive.graph()->get_node("c") == 0);
    CHECK_THROWS_WITH_AS(interactive.graph()->literal("new", xsd_string), refused_load_refusal.c_str(), std::runtime_error);

    // A chunk is refused before its first value is entered: the store holds
    // the values of the chunks ahead of it and none of its own. A value that
    // was entered ahead of the check stood in the store under the text that
    // the wrong number gave it, "othe" for "other" where the last end lies a
    // byte too early. What only the store finds comes while the values are
    // entered, and leaves those before it.
    const std::size_t values_ahead[] = {0, 2, 3};
    CHECK(interactive.graph()->literal_count() == values_ahead[refused_chunk] + entered_of_it);
    CHECK(interactive.graph()->find_literal("othe", xsd_string) == 0);
}

// The second bound of a chunk, 256 MiB of lexical forms: a load refuses a
// chunk with a byte more, which no save writes, before it enters a value of
// it. The value store takes no lexical form above the same bound, so a
// chunk beyond it holds a literal that the network could not have created.
// The text is zero bytes, which the packing of the file reduces to a few
// hundred kilobytes; the test holds the 256 MiB twice while it runs, as the
// message it writes and as the one the load reads.
TEST_CASE("value nodes: a load refuses a chunk with more text than a chunk holds" * doctest::test_suite("slow"))
{
    const fs::path saved   = fs::temp_directory_path() / "zelph_value_nodes_text_bound_saved.bin";
    const fs::path written = fs::temp_directory_path() / "zelph_value_nodes_text_bound.bin";
    fs::remove(saved);
    fs::remove(written);
    {
        zelph::io::OutputCollector  collector;
        zelph::console::Interactive interactive(collector.sink());
        interactive.graph()->literal("42", xsd_integer);
        interactive.process(".save \"" + saved.string() + "\"");
    }
    rewrite_values(saved, written, [](zelph::network::ValueChunk::Builder chunk)
                   {
        const auto bytes = static_cast<unsigned>(zelph::network::serialization::value_chunk_text_bytes + 1);
        chunk.initText(bytes);
        chunk.getEnds().set(0, bytes); });
    fs::remove(saved);

    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    CHECK_THROWS_WITH(interactive.process(".load \"" + written.string() + "\""),
                      doctest::Contains("The file holds values chunk 0 in a form that cannot be loaded: it holds 268435457 bytes of lexical forms, more than a chunk holds (268435456)."));
    fs::remove(written);
    CHECK(interactive.graph()->literal_count() == 0);
}

// A chunk holds at most a million values and 256 MiB of lexical forms, and a
// load holds a chunk to both: the text of a chunk is one blob, which a load
// reads whole.
TEST_CASE("value nodes: the bounds of a chunk of the value section" * doctest::test_suite("slow"))
{
    const fs::path file = fs::temp_directory_path() / "zelph_value_nodes_two_chunks.bin";
    fs::remove(file);

    // One value more than a chunk holds, all of one datatype.
    constexpr std::size_t values = zelph::network::serialization::chunk_entries + 1;
    {
        zelph::io::OutputCollector  collector;
        zelph::console::Interactive interactive(collector.sink());
        auto* const                 graph = interactive.graph();
        for (std::size_t i = 0; i < values; ++i)
            graph->literal(std::to_string(i), xsd_integer);
        interactive.process(".save \"" + file.string() + "\"");
        collector.clear();
        interactive.process(".stat-file \"" + file.string() + "\"");
        CHECK(any_output_contains(collector, "Value Chunks: 2"));
        CHECK(any_output_contains(collector, "Chunk Directory: matches the file"));
    }

    zelph::io::OutputCollector  collector;
    zelph::console::Interactive interactive(collector.sink());
    auto* const                 graph = interactive.graph();
    interactive.process(".load \"" + file.string() + "\"");
    CHECK(graph->literal_count() == values);
    CHECK(parts_of(graph, value_class).lexical == "0");
    CHECK(parts_of(graph, value_class | (values - 1)).lexical == std::to_string(values - 1));
    CHECK(graph->find_literal(std::to_string(values - 1), xsd_integer) == (value_class | (values - 1)));

    SUBCASE("a chunk with more values than a chunk holds is refused")
    {
        // The two chunks of the file as one, which no save writes: the
        // second is emptied into the first.
        const fs::path             written = fs::temp_directory_path() / "zelph_value_nodes_one_chunk.bin";
        std::vector<std::uint64_t> nodes;
        std::vector<std::uint32_t> ends;
        std::string                text;
        rewrite_values(file, written, [&](zelph::network::ValueChunk::Builder chunk)
                       {
            const std::uint32_t before = static_cast<std::uint32_t>(text.size());
            for (const std::uint64_t node : chunk.getNodes())
                nodes.push_back(node);
            for (const std::uint32_t end : chunk.getEnds())
                ends.push_back(before + end);
            text.append(reinterpret_cast<const char*>(chunk.getText().begin()), chunk.getText().size());
            if (chunk.getChunkIndex() == 0) return;

            auto all_nodes = chunk.initNodes(static_cast<unsigned>(nodes.size()));
            auto all_ends  = chunk.initEnds(static_cast<unsigned>(ends.size()));
            for (unsigned i = 0; i < nodes.size(); ++i)
            {
                all_nodes.set(i, nodes[i]);
                all_ends.set(i, ends[i]);
            }
            chunk.setText(kj::arrayPtr(reinterpret_cast<const kj::byte*>(text.data()), text.size())); });

        CHECK_THROWS_WITH(interactive.process(".load-partial \"" + written.string() + "\" values=1"),
                          doctest::Contains("The file holds values chunk 1 in a form that cannot be loaded: it holds " + std::to_string(values) + " values, more than a chunk holds (1000000)."));
        fs::remove(written);
    }
    fs::remove(file);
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

// --- the slots of the value nodes ------------------------------------------------

// The records of the value store and the adjacency of the value nodes stand
// in arrays that are dense over the value nodes a network holds, and both
// hold a value node at its slot, to which its sequence number leads
// (ValueSlots). A file keeps the ids of its value nodes, and a network that
// was cut from another, or that removed value nodes before it was saved,
// holds a few of the numbers below its literal counter: in arrays over the
// sequence numbers, each of the other numbers took an entry as well.

namespace
{
    using zelph::network::ValueSlots;

    using NumberAtSlot = std::vector<std::pair<std::uint64_t, std::uint64_t>>;

    // The numbers that have a slot, each with its slot, as a walk from `from`
    // gives them: number by number, and run by run, which is to give the
    // same.
    NumberAtSlot walk(const ValueSlots& slots, const std::uint64_t from = 0)
    {
        NumberAtSlot seen;
        for (ValueSlots::Cursor at(slots, from); !at.done(); at.next())
            seen.emplace_back(at.sequence(), at.slot());

        NumberAtSlot in_runs;
        for (ValueSlots::Cursor at(slots, from); !at.done() && in_runs.size() <= seen.size(); at.skip_run())
        {
            for (std::uint64_t i = 0; i < at.run(); ++i)
                in_runs.emplace_back(at.sequence() + i, at.slot() + i);
        }
        CHECK(in_runs == seen);
        return seen;
    }

    // The numbers of `sorted` from `from` upward, each with its rank among
    // all of them: what a walk is to give.
    NumberAtSlot ranked(const std::vector<std::uint64_t>& sorted, const std::uint64_t from = 0)
    {
        NumberAtSlot expected;
        for (std::size_t rank = 0; rank < sorted.size(); ++rank)
            if (sorted[rank] >= from) expected.emplace_back(sorted[rank], rank);
        return expected;
    }
}

// A network that removed no value node and was cut from no other has the
// numbers from 0 onward without a gap. For it the slots are to cost what
// arrays over the sequence numbers cost: the slot of a number is the number,
// found by one comparison, and no bitmap is kept.
TEST_CASE("value slots: numbers without a gap stand at the slot that equals them, and keep no bitmap")
{
    ValueSlots slots;
    CHECK(slots.slot_of(0) == ValueSlots::none);
    for (std::uint64_t number = 0; number < 2000; ++number)
        REQUIRE(slots.take(number) == number);
    CHECK(slots.count() == 2000);
    CHECK(slots.direct() == 2000);
    CHECK(slots.blocks() == 0);
    CHECK(slots.slot_of(1999) == 1999);
    CHECK(slots.slot_of(2000) == ValueSlots::none);

    // A number that has its slot takes no second one.
    CHECK(slots.take(7) == 7);
    CHECK(slots.count() == 2000);

    slots.clear();
    CHECK(slots.count() == 0);
    CHECK(slots.direct() == 0);
    CHECK(slots.slot_of(0) == ValueSlots::none);
}

// Behind the first number that is missing, a number stands at its rank, the
// count of the numbers below it that have a slot. The numbers here lie in
// every word of a block and in several blocks, behind five numbers without a
// gap: a rank that counted the words of a block wrongly, or took the slot of
// the first number of a block from the wrong place, would give two numbers
// one slot, and with it the record of one literal to the node of another.
TEST_CASE("value slots: behind a gap the slot of a number is its rank among the numbers that have one")
{
    std::vector<std::uint64_t> numbers{0, 1, 2, 3, 4};
    for (std::uint64_t number = 7; number < 3000; number += 3)
        numbers.push_back(number);
    // Every number of a word, the last number of a block beside the first of
    // the next, and two numbers far above, the highest that a value node has
    // among them.
    for (std::uint64_t number = 3072; number < 3136; ++number)
        numbers.push_back(number);
    numbers.push_back(3583);
    numbers.push_back(3584);
    const std::size_t   near = numbers.size();
    const std::uint64_t far  = (std::uint64_t{1} << 40) + 3;
    numbers.push_back(far);
    numbers.push_back(ValueStore::id_payload);

    ValueSlots slots;
    // Each number up to 3699 has its rank as its slot, or none.
    const auto check_near = [&]
    {
        std::size_t next = 0;
        for (std::uint64_t number = 0; number < 3700; ++number)
        {
            const bool held = next < near && numbers[next] == number;
            REQUIRE(slots.slot_of(number) == (held ? next : ValueSlots::none));
            if (held) ++next;
        }
    };

    // The blocks of the numbers up to 3584 follow one another, and each is
    // found by its place among them. The two numbers far above leave
    // stretches without a block, and from then on a block is found through
    // the hash map: the ranks are the same either way.
    for (std::size_t rank = 0; rank < near; ++rank)
        REQUIRE(slots.take(numbers[rank]) == rank);
    check_near();
    CHECK(slots.slot_of(far) == ValueSlots::none);
    for (std::size_t rank = near; rank < numbers.size(); ++rank)
        REQUIRE(slots.take(numbers[rank]) == rank);
    check_near();
    CHECK(slots.count() == numbers.size());
    CHECK(slots.direct() == 5);

    CHECK(slots.slot_of(far) == numbers.size() - 2);
    CHECK(slots.slot_of(far - 1) == ValueSlots::none);
    CHECK(slots.slot_of(far + 1) == ValueSlots::none);
    CHECK(slots.slot_of(ValueStore::id_payload) == numbers.size() - 1);
    CHECK(slots.slot_of(ValueStore::id_payload - 1) == ValueSlots::none);

    // A number that has its slot takes no second one.
    CHECK(slots.take(7) == 5);
    CHECK(slots.take(far) == numbers.size() - 2);
    CHECK(slots.count() == numbers.size());

    // A load asks for the numbers of its file in runs that ascend, and each
    // run begins anew below the number asked for last, as the values of the
    // next datatype do: a number is led to its slot from wherever the one
    // before it led, forward by a block or by many, and back.
    for (const std::size_t rank : std::vector<std::size_t>{near - 1, 7, 6, 300, 5, near, near + 1, 40, 900, 0, near - 2, near + 1, 170})
    {
        CAPTURE(rank);
        CHECK(slots.take(numbers[rank]) == rank);
    }
    CHECK(slots.take(6) == ValueSlots::none);
    CHECK(slots.take(far - 1) == ValueSlots::none);
    CHECK(slots.take(5000) == ValueSlots::none);
    CHECK(slots.take(numbers[near - 1]) == near - 1);
    CHECK(slots.count() == numbers.size());

    SUBCASE("a block exists only where one of its numbers has a slot")
    {
        std::set<std::uint64_t> blocks;
        for (const std::uint64_t number : numbers)
            if (number >= slots.direct()) blocks.insert(number / ValueSlots::block_size);
        // Eight blocks up to the number 3584, and one for each of the two
        // numbers far above.
        CHECK(blocks.size() == 10);
        CHECK(slots.blocks() == blocks.size());
    }

    SUBCASE("a walk gives the numbers in ascending order, each with its slot")
    {
        CHECK(walk(slots) == ranked(numbers));
    }

    SUBCASE("a walk begins at the first number that is not below the one it is given")
    {
        for (const std::uint64_t from : std::vector<std::uint64_t>{1, 4, 5, 6, 7, 8, 511, 512, 513, 2998, 2999, 3000, 3071, 3072, 3100, 3135, 3136, 3583, 3584, 3585, far - 1, far, far + 1, ValueStore::id_payload})
        {
            CAPTURE(from);
            CHECK(walk(slots, from) == ranked(numbers, from));
        }
        CHECK(walk(slots, ValueSlots::none).empty());
    }

    // A finger leads the same numbers to their slots, asked for as the
    // chunks of a save ask: in ascending order with numbers left out
    // between, and over again from a number below the last one. The blocks
    // of these numbers do not stand in a row, so the finger finds each
    // block from the one before it, forward and back.
    {
        ValueSlots::Finger finger(slots);
        std::size_t        wrong = 0;
        for (std::size_t start = 0; start < 7; ++start)
            for (std::size_t rank = start; rank < numbers.size(); rank += 7)
                if (finger.slot_of(numbers[rank]) != rank) ++wrong;
        CHECK(wrong == 0);
    }
}

// A save asks for the slot of each value it writes, and the values of a
// chunk, which are those of one datatype, lie as far apart as the datatypes
// of the network take turns. Where the blocks of the bitmap stand in a row,
// a finger answers for a number in a block that lacks no number from the
// slot of the block's first number alone, and for a number in any other
// block from the block, as a lookup does: both are to give the rank.
TEST_CASE("value slots: a finger leads each number to its slot, in blocks that lack no number as in those that lack some")
{
    // 0 and 1 stand at their own slot, 2 is missing, and of the numbers from
    // 3 to 2999 all have a slot but 1700: the blocks of the 512 numbers from
    // 512, from 1024 and from 2048 lack no number, and the three around
    // them do.
    std::vector<std::uint64_t> numbers{0, 1};
    for (std::uint64_t number = 3; number < 3000; ++number)
        if (number != 1700) numbers.push_back(number);

    ValueSlots slots;
    for (const std::uint64_t number : numbers)
        slots.take(number);
    REQUIRE(slots.direct() == 2);
    REQUIRE(slots.count() == numbers.size());

    // Each stride is what a number of datatypes that take turns gives: the
    // numbers of a chunk one after the other, a few to a block, or a block
    // and more apart; and each chunk begins below the end of the one before.
    for (const std::size_t stride : std::vector<std::size_t>{1, 7, 211, 701})
    {
        CAPTURE(stride);
        ValueSlots::Finger finger(slots);
        std::size_t        wrong = 0;
        for (std::size_t start = 0; start < stride && start < 40; ++start)
            for (std::size_t rank = start; rank < numbers.size(); rank += stride)
                if (finger.slot_of(numbers[rank]) != rank) ++wrong;
        CHECK(wrong == 0);
    }
}

// A save reads every value node of a network several times, in the order of
// the numbers: for each side of the adjacency, for the plan of the value
// section and for each filling of its buffer. Arrays over the sequence
// numbers allow a loop that counts; a walk that is asked for each number by
// itself costs several times that for each of them. So a walk hands out the
// numbers that follow one another in one piece, a run, which a loop passes by
// counting: the numbers that stand at their own slot are one run, and behind
// them each stretch of numbers within a word of the bitmap.
TEST_CASE("value slots: a walk hands out the numbers that follow one another as one run")
{
    // Three numbers at their own slot; behind the gap two stretches and a
    // single number within a word, the last number of a word beside the first
    // two of the next, a word of which every number has a slot, and a number
    // far behind.
    std::vector<std::uint64_t> numbers{0, 1, 2, 5, 6, 8, 10, 11, 12, 63, 64, 65};
    for (std::uint64_t number = 128; number < 192; ++number)
        numbers.push_back(number);
    numbers.push_back(100000);

    ValueSlots slots;
    for (const std::uint64_t number : numbers)
        slots.take(number);
    REQUIRE(slots.direct() == 3);
    REQUIRE(slots.count() == numbers.size());

    // Each run as its first slot, its first number and its length.
    using Runs      = std::vector<std::array<std::uint64_t, 3>>;
    const auto runs = [&](const std::uint64_t from)
    {
        Runs seen;
        for (ValueSlots::Cursor at(slots, from); !at.done() && seen.size() < 100; at.skip_run())
            seen.push_back({at.slot(), at.sequence(), at.run()});
        return seen;
    };
    CHECK(runs(0) == Runs{{0, 0, 3}, {3, 5, 2}, {5, 8, 1}, {6, 10, 3}, {9, 63, 1}, {10, 64, 2}, {12, 128, 64}, {76, 100000, 1}});

    // A walk that begins within a run hands out the rest of it, at the
    // numbers that stand at their own slot as behind them.
    CHECK(runs(1) == Runs{{1, 1, 2}, {3, 5, 2}, {5, 8, 1}, {6, 10, 3}, {9, 63, 1}, {10, 64, 2}, {12, 128, 64}, {76, 100000, 1}});
    CHECK(runs(3) == Runs{{3, 5, 2}, {5, 8, 1}, {6, 10, 3}, {9, 63, 1}, {10, 64, 2}, {12, 128, 64}, {76, 100000, 1}});
    CHECK(runs(11) == Runs{{7, 11, 2}, {9, 63, 1}, {10, 64, 2}, {12, 128, 64}, {76, 100000, 1}});
    CHECK(runs(150) == Runs{{34, 150, 42}, {76, 100000, 1}});
    CHECK(runs(191) == Runs{{75, 191, 1}, {76, 100000, 1}});
    CHECK(runs(100001).empty());

    // An array that ends within a run bounds what a loop reads of it.
    const ValueSlots::Cursor whole_word(slots, 128);
    CHECK(whole_word.run_end(1000) == 76);
    CHECK(whole_word.run_end(20) == 20);
    const ValueSlots::Cursor own_slots(slots);
    CHECK(own_slots.run_end(1000) == 3);
    CHECK(own_slots.run_end(2) == 2);

    CHECK(walk(slots) == ranked(numbers));
}

// A slice keeps a few value nodes of a network that may have a billion of
// them, and the header of a file may give any counter. What the slots cost
// follows the numbers that have one and not the numbers between them: two
// numbers take a block each, however far apart they lie.
TEST_CASE("value slots: a range of numbers without a slot costs no block, however long it is")
{
    for (const std::uint64_t distance : std::vector<std::uint64_t>{600, std::uint64_t{1} << 20, std::uint64_t{1} << 41, ValueStore::id_payload - 3})
    {
        CAPTURE(distance);
        ValueSlots slots;
        CHECK(slots.take(3) == 0);
        CHECK(slots.take(3 + distance) == 1);
        CHECK(slots.count() == 2);
        CHECK(slots.blocks() == 2);
        // Each of the two is found through its own block, although no block
        // stands for the numbers between them.
        CHECK(slots.slot_of(3) == 0);
        CHECK(slots.slot_of(3 + distance) == 1);
        CHECK(slots.slot_of(3 + distance / 2) == ValueSlots::none);
        CHECK(walk(slots) == NumberAtSlot{{3, 0}, {3 + distance, 1}});
    }
}

namespace
{
    // An array over the slots with the late elements of a load beside it, as
    // ValueSlots::order() moves them: the column it asks for. The elements
    // are texts, and an empty one is gone, as a dead record is in the records
    // of the value store and an entry without sides in the array of the
    // adjacency.
    struct TextColumn
    {
        std::vector<std::string>      array;
        ValueSlots::Late<std::string> kept;

        std::size_t size() const { return array.size(); }
        bool        live(const std::size_t slot) const { return slot < array.size() && !array[slot].empty(); }
        static bool gone(const std::string& text) { return text.empty(); }
        void        extend(const std::size_t size) { array.resize(size); }
        void        truncate(const std::size_t size) { array.resize(size); }
        void        move(const std::size_t from, const std::size_t to)
        {
            array[to] = array[from];
            // What a move leaves behind is the entry of a value node that
            // exists, in the array of the adjacency, and a second copy of a
            // record in the records: it is to be written again or cut off,
            // and the mark shows where it is not.
            array[from] = "left behind";
        }
        void                           put(const std::size_t slot, const std::string& text) { array[slot] = text; }
        void                           vacate(const std::size_t slot) { array[slot].clear(); }
        ValueSlots::Late<std::string>& late() { return kept; }

        // What a load does with the element it reads for a number: at the
        // slot of the number, behind elements that are gone where the array
        // ends ahead of it, or kept under the number where that has no slot
        // yet. Returns whether the number is a late one.
        bool enter(ValueSlots& slots, const std::uint64_t number, const std::string& text)
        {
            const std::uint64_t slot = slots.take(number);
            if (slot == ValueSlots::none)
            {
                kept.obtain(number, []
                            { return std::string(); }) = text;
                return true;
            }
            if (array.size() <= slot) array.resize(static_cast<std::size_t>(slot) + 1);
            array[static_cast<std::size_t>(slot)] = text;
            return false;
        }
    };

    std::vector<std::string> texts_of(const std::vector<std::uint64_t>& numbers)
    {
        std::vector<std::string> texts;
        for (const std::uint64_t number : numbers)
            texts.push_back(std::to_string(number));
        return texts;
    }
}

// A load names the value nodes in the order of its file: the values of a
// chunk are those of one datatype, and a view may read them without the
// adjacency, which would have given every slot in the order of the numbers
// ahead of them. A number that comes below one with a slot takes none: a slot
// in the order of the file would have to move with everything the load has
// entered, and one at its rank would move every slot above it. What the load
// reads for such a number is kept under the number, where every lookup of
// the load finds it, and order() gives the number its slot and puts the
// element in its place. A walk over the slots, which a save and every list of
// the nodes make, meets the value nodes in the order of their numbers from
// then on.
TEST_CASE("value slots: a number that comes below one with a slot has none until order() puts it in its place")
{
    // Two runs of ascending numbers, as two datatypes bring them. The number
    // 5000 lies above every number with a slot, and takes the next one.
    const std::vector<std::uint64_t> arrival{10, 20, 700, 5, 15, 30, 5000};
    ValueSlots                       slots;
    TextColumn                       texts;
    ValueSlots::Absent               absent;
    std::vector<bool>                late;
    for (const std::uint64_t number : arrival)
        late.push_back(texts.enter(slots, number, std::to_string(number)));
    CHECK(late == std::vector<bool>{false, false, false, true, true, true, false});

    CHECK(slots.count() == 4);
    CHECK(walk(slots) == NumberAtSlot{{10, 0}, {20, 1}, {700, 2}, {5000, 3}});
    CHECK(texts.array == texts_of({10, 20, 700, 5000}));

    // A late number has no slot, however often it is asked for, and its
    // element is found under it.
    CHECK(texts.kept.size() == 3);
    for (const std::uint64_t number : std::vector<std::uint64_t>{5, 15, 30})
    {
        CAPTURE(number);
        CHECK(slots.slot_of(number) == ValueSlots::none);
        CHECK(slots.take(number) == ValueSlots::none);
        REQUIRE(texts.kept.find(number) != nullptr);
        CHECK(*texts.kept.find(number) == std::to_string(number));
        CHECK(*std::as_const(texts.kept).find(number) == std::to_string(number));
    }
    CHECK(slots.count() == 4);
    CHECK(texts.kept.size() == 3);
    CHECK(texts.kept.find(6) == nullptr);
    CHECK(texts.kept.find(700) == nullptr);
    CHECK(std::as_const(texts.kept).find(14) == nullptr);

    const std::vector<std::uint64_t> sorted{5, 10, 15, 20, 30, 700, 5000};

    SUBCASE("order() gives each late number its rank, and the elements move with the slots")
    {
        slots.order(texts, absent);
        CHECK(slots.count() == sorted.size());
        CHECK(walk(slots) == ranked(sorted));
        for (std::size_t rank = 0; rank < sorted.size(); ++rank)
            CHECK(slots.slot_of(sorted[rank]) == rank);
        CHECK(slots.slot_of(6) == ValueSlots::none);
        CHECK(texts.array == texts_of(sorted));
        CHECK(texts.kept.empty());

        // A second order() finds nothing to do.
        slots.order(texts, absent);
        CHECK(walk(slots) == ranked(sorted));
        CHECK(texts.array == texts_of(sorted));

        // A number above them all is appended again, and one below them is a
        // late one again, which the next order() puts in its place.
        CHECK_FALSE(texts.enter(slots, 6000, "6000"));
        CHECK(slots.slot_of(6000) == 7);
        CHECK(texts.enter(slots, 6, "6"));
        slots.order(texts, absent);
        CHECK(walk(slots) == ranked({5, 6, 10, 15, 20, 30, 700, 5000, 6000}));
        CHECK(texts.array == texts_of({5, 6, 10, 15, 20, 30, 700, 5000, 6000}));
    }

    SUBCASE("either array may come first")
    {
        slots.order(absent, texts);
        CHECK(walk(slots) == ranked(sorted));
        CHECK(texts.array == texts_of(sorted));
    }

    // The two arrays of a network stand at the same slots and need not hold
    // the same value nodes: a view reads the adjacency of some and the texts
    // of others. An array is extended as far as its last element moves, and
    // a slot that it is extended by, or that a number without an element in
    // this array takes, holds an element that is gone: in the array of the
    // adjacency, anything else there is a value node that the network does
    // not hold.
    SUBCASE("an array that ends ahead of the last slot is extended by elements that are gone, as far as its own last element moves")
    {
        // Elements for the numbers 10 and 20 alone, which stand at the slots
        // 0 and 1 and move to the slots 1 and 3.
        TextColumn other;
        other.array = {"ten", "twenty"};
        slots.order(texts, other);
        CHECK(texts.array == texts_of(sorted));
        CHECK(other.array == std::vector<std::string>{"", "ten", "", "twenty"});
    }

    SUBCASE("a late element above the array extends it to its own slot")
    {
        // An element for the number 10, and a late one for the number 30,
        // which takes the slot 4.
        TextColumn other;
        other.array                                  = {"ten"};
        other.kept.obtain(30, []
                          { return std::string(); }) = "thirty";
        slots.order(texts, other);
        CHECK(texts.array == texts_of(sorted));
        CHECK(other.array == std::vector<std::string>{"", "ten", "", "", "thirty"});
        CHECK(other.kept.empty());
    }

    SUBCASE("an array ends behind its last element that is not gone")
    {
        // The elements of the numbers 700 and 5000 are gone, and so is the
        // late one of the number 30: nothing stands behind the number 20.
        TextColumn other;
        other.array = {"ten", "twenty", "", ""};
        other.kept.obtain(30, []
                          { return std::string(); });
        slots.order(texts, other);
        CHECK(other.array == std::vector<std::string>{"", "ten", "", "twenty"});
    }

    SUBCASE("an array gives up the elements at its end that are gone")
    {
        // An element for the number 10, and elements that are gone for 20
        // and 700: the one moves behind the late number 5, and the array
        // ends behind it.
        TextColumn other;
        other.array = {"ten", "", ""};
        slots.order(texts, other);
        CHECK(texts.array == texts_of(sorted));
        CHECK(other.array == std::vector<std::string>{"", "ten"});

        // An array that holds nothing but elements that are gone from the
        // lowest late number upward moves nothing, and ends behind its last
        // element below that number which is not gone.
        ValueSlots fresh;
        TextColumn moved, kept;
        for (const std::uint64_t number : std::vector<std::uint64_t>{1, 2, 3, 40, 50, 60, 45})
            moved.enter(fresh, number, std::to_string(number));
        kept.array = {"one", "", "", "", ""};
        fresh.order(moved, kept);
        CHECK(moved.array == texts_of({1, 2, 3, 40, 45, 50, 60}));
        CHECK(kept.array == std::vector<std::string>{"one"});
    }

    SUBCASE("an array without an element stays empty")
    {
        TextColumn other;
        slots.order(texts, other);
        CHECK(texts.array == texts_of(sorted));
        CHECK(other.array.empty());
    }

    SUBCASE("the elements below the lowest late number stay where they are")
    {
        // A further late number above the three, and elements for every
        // slot: the one of the number 5 alone stands below them.
        ValueSlots fresh;
        TextColumn array;
        for (const std::uint64_t number : std::vector<std::uint64_t>{1, 2, 3, 40, 50, 60, 45})
            array.enter(fresh, number, std::to_string(number));
        fresh.order(array, absent);
        CHECK(walk(fresh) == ranked({1, 2, 3, 40, 45, 50, 60}));
        CHECK(array.array == texts_of({1, 2, 3, 40, 45, 50, 60}));
    }
}

// A file of another writer may name its value nodes in any order, and a
// manifest lists its chunks in the order of its author. Numbers that come in
// descending order are late ones all but the first: each of them stands below
// the one before it in the numbering, and several of them in one group of
// the late numbers, where each new element comes ahead of the others.
TEST_CASE("value slots: numbers that come in descending order stand in ascending order after order()")
{
    ValueSlots                 slots;
    TextColumn                 texts;
    ValueSlots::Absent         absent;
    std::vector<std::uint64_t> sorted;
    for (std::uint64_t i = 0; i < 300; ++i)
    {
        // Steps of 100 and of 1 by turns, so that some groups of 64 numbers
        // hold one late number and others many.
        const std::uint64_t number = i % 3 == 0 ? (300 - i) * 100 : (300 - i) * 100 + (i % 3) * 7;
        CHECK(texts.enter(slots, number, std::to_string(number)) == (i != 0));
        sorted.push_back(number);
    }
    std::sort(sorted.begin(), sorted.end());
    CHECK(slots.count() == 1);
    CHECK(texts.kept.size() == 299);

    slots.order(texts, absent);
    CHECK(walk(slots) == ranked(sorted));
    CHECK(texts.array == texts_of(sorted));
    for (std::size_t rank = 0; rank < sorted.size(); ++rank)
        CHECK(slots.slot_of(sorted[rank]) == rank);
}

// The values of two datatypes that take turns leave no number out between
// them. Once both are read, the network is one without a gap, and it is to
// have the lookup of one: the bitmap that the first datatype left is given
// up, and each number stands at the slot that equals it.
TEST_CASE("value slots: numbers that fill every gap leave the slots without a bitmap")
{
    ValueSlots         slots;
    TextColumn         texts;
    ValueSlots::Absent absent;
    for (std::uint64_t number = 0; number < 2000; number += 2)
        REQUIRE_FALSE(texts.enter(slots, number, std::to_string(number)));
    CHECK(slots.blocks() != 0);
    CHECK(slots.direct() == 1);
    for (std::uint64_t number = 1; number < 2000; number += 2)
        REQUIRE(texts.enter(slots, number, std::to_string(number)) == (number != 1999));
    // The number 1999 lies above every number with a slot.
    CHECK(slots.count() == 1001);

    slots.order(texts, absent);
    CHECK(slots.count() == 2000);
    CHECK(slots.direct() == 2000);
    CHECK(slots.blocks() == 0);
    REQUIRE(texts.array.size() == 2000);
    for (std::uint64_t number = 0; number < 2000; ++number)
        REQUIRE(texts.array[static_cast<std::size_t>(number)] == std::to_string(number));
}

// The elements of the late numbers stand in groups of 64 numbers, each group
// with a slab of its own that holds them in the order of the numbers and
// grows in steps. An element that comes between two others moves the ones
// above it, and a slab that is full moves into a larger one: each element is
// to arrive there once, and to be given up once, whatever it owns. The
// entries of the adjacency own their sets.
TEST_CASE("value slots: the late elements of a group stand in the order of their numbers, each of them once")
{
    struct Counted
    {
        explicit Counted(const std::uint64_t n, std::size_t& alive)
            : number(n), live(&alive)
        {
            ++*live;
        }
        Counted(Counted&& other) noexcept
            : number(other.number), live(other.live)
        {
            ++*live;
        }
        Counted(const Counted&)            = delete;
        Counted& operator=(const Counted&) = delete;
        Counted& operator=(Counted&&)      = delete;
        ~Counted() { --*live; }

        std::uint64_t number;
        std::size_t*  live;
    };

    std::size_t alive = 0;
    {
        ValueSlots::Late<Counted> late;
        CHECK(late.empty());
        CHECK(late.find(3) == nullptr);

        // Every number of three groups, and a number each of two others far
        // away, in a shuffled order.
        std::vector<std::uint64_t> numbers;
        for (std::uint64_t number = 128; number < 320; ++number)
            numbers.push_back(number);
        numbers.push_back(5);
        numbers.push_back((std::uint64_t{1} << 50) + 63);
        std::mt19937_64 random(20270101);
        std::shuffle(numbers.begin(), numbers.end(), random);

        for (std::size_t entered = 0; entered < numbers.size(); ++entered)
        {
            const std::uint64_t number = numbers[entered];
            Counted&            made   = late.obtain(number, [&]
                                                     { return Counted(number, alive); });
            REQUIRE(made.number == number);
            REQUIRE(late.size() == entered + 1);
            REQUIRE(alive == entered + 1);
            // Each one entered so far is found as itself.
            if (entered % 16 == 0 || entered + 1 == numbers.size())
            {
                for (std::size_t i = 0; i <= entered; ++i)
                {
                    const Counted* const found = late.find(numbers[i]);
                    REQUIRE(found != nullptr);
                    REQUIRE(found->number == numbers[i]);
                }
            }
        }
        // A number that has its element gets that one again.
        CHECK(late.obtain(200, [&]
                          { return Counted(0, alive); })
                  .number
              == 200);
        CHECK(late.size() == numbers.size());
        CHECK(alive == numbers.size());
        CHECK(late.find(127) == nullptr);
        CHECK(late.find(320) == nullptr);
        CHECK(late.find(6) == nullptr);

        // The groups in the order of their keys, each with its numbers as
        // bits and its elements in the order of the numbers.
        std::sort(numbers.begin(), numbers.end());
        std::vector<std::uint64_t> listed;
        std::uint64_t              last_key = 0;
        bool                       first    = true;
        for (const auto& [key, group] : late.in_order())
        {
            CHECK((first || key > last_key));
            first          = false;
            last_key       = key;
            std::size_t at = 0;
            for (std::uint64_t bits = group->bits; bits != 0; bits &= bits - 1, ++at)
            {
                const std::uint64_t number = (key << 6) | static_cast<std::uint64_t>(std::countr_zero(bits));
                CHECK(group->slab[at].number == number);
                listed.push_back(number);
            }
        }
        CHECK(listed == numbers);

        std::size_t seen = 0;
        late.for_each([&seen](const Counted&)
                      { ++seen; });
        CHECK(seen == numbers.size());

        SUBCASE("a group that is released gives up its elements")
        {
            const auto groups = late.in_order();
            REQUIRE(groups.size() == 5);
            late.release(*groups[1].second);
            CHECK(late.size() == numbers.size() - 64);
            CHECK(alive == numbers.size() - 64);
            CHECK(late.find(130) == nullptr);
            CHECK(late.find(192) != nullptr);
        }

        SUBCASE("an emptied table holds nothing, and takes elements again")
        {
            late.clear();
            CHECK(late.empty());
            CHECK(alive == 0);
            CHECK(late.find(200) == nullptr);
            CHECK(late.obtain(200, [&]
                              { return Counted(200, alive); })
                      .number
                  == 200);
            CHECK(alive == 1);
        }

        SUBCASE("an element that cannot be made leaves the others as they were")
        {
            for (const std::uint64_t number : std::vector<std::uint64_t>{127, 320, 4, 70000})
            {
                CAPTURE(number);
                CHECK_THROWS_AS(late.obtain(number, [&]() -> Counted
                                            { throw std::runtime_error("no element"); }),
                                std::runtime_error);
                CHECK(late.find(number) == nullptr);
            }
            CHECK(late.size() == numbers.size());
            CHECK(alive == numbers.size());
            for (const std::uint64_t number : numbers)
                REQUIRE(late.find(number)->number == number);
        }
    }
    // The table gives up what it holds when it goes.
    CHECK(alive == 0);
}

// A load that reads a value for every number below its literal counter knows
// the slot of each number ahead of its first chunk: the number itself. With
// the slots assumed, each element is written where it stays, in whatever
// order the file names the numbers, and nothing is late. A load that met
// every number confirms the slots, and one that did not closes those of the
// numbers it left out, as a load does that was refused on its way or whose
// file lacks a few numbers: the numbers that have an element in one of the
// two arrays keep a slot, in the order of the numbers.
TEST_CASE("value slots: slots that are assumed for every number below a count are found in any order, and closed where the load left numbers out")
{
    ValueSlots slots;
    slots.assume(0);
    CHECK_FALSE(slots.assumed());

    slots.assume(1000);
    CHECK(slots.assumed());
    CHECK(slots.count() == 1000);
    CHECK(slots.direct() == 1000);
    CHECK(slots.blocks() == 0);
    for (const std::uint64_t number : std::vector<std::uint64_t>{999, 0, 500, 1, 998})
        CHECK(slots.take(number) == number);
    CHECK(slots.count() == 1000);

    SUBCASE("a load that met every number confirms them")
    {
        slots.confirm();
        CHECK_FALSE(slots.assumed());
        CHECK(slots.count() == 1000);
        CHECK(slots.direct() == 1000);
        // The next number is appended behind them.
        CHECK(slots.take(1000) == 1000);
        CHECK(slots.direct() == 1001);
    }

    SUBCASE("a load that left numbers out closes their slots, and the elements move down")
    {
        // The first array holds an element for the even numbers below 900
        // without the number 0, the second for every third number: the
        // numbers that neither holds lose their slot.
        TextColumn first, second;
        first.array.resize(900);
        second.array.resize(1000);
        std::vector<std::uint64_t> kept;
        for (std::uint64_t number = 0; number < 1000; ++number)
        {
            const bool in_first  = number != 0 && number < 900 && number % 2 == 0;
            const bool in_second = number % 3 == 0;
            if (in_first) first.array[static_cast<std::size_t>(number)] = "a" + std::to_string(number);
            if (in_second) second.array[static_cast<std::size_t>(number)] = "b" + std::to_string(number);
            if (in_first || in_second) kept.push_back(number);
        }
        slots.order(first, second);
        CHECK_FALSE(slots.assumed());
        CHECK(slots.count() == kept.size());
        CHECK(slots.direct() == 1);
        CHECK(walk(slots) == ranked(kept));
        CHECK(slots.slot_of(1) == ValueSlots::none);

        std::vector<std::string> expected_first, expected_second;
        for (const std::uint64_t number : kept)
        {
            expected_first.push_back(number != 0 && number < 900 && number % 2 == 0 ? "a" + std::to_string(number) : "");
            expected_second.push_back(number % 3 == 0 ? "b" + std::to_string(number) : "");
        }
        // Each array ends behind its last element: the numbers 898 and 999.
        while (!expected_first.empty() && expected_first.back().empty())
            expected_first.pop_back();
        CHECK(first.array == expected_first);
        CHECK(second.array == expected_second);
    }

    SUBCASE("a load that read nothing leaves no slot")
    {
        TextColumn         texts;
        ValueSlots::Absent absent;
        slots.order(texts, absent);
        CHECK(slots.count() == 0);
        CHECK(slots.direct() == 0);
        CHECK(slots.take(7) == 0);
    }

    SUBCASE("an emptied instance assumes nothing")
    {
        slots.clear();
        CHECK_FALSE(slots.assumed());
        CHECK(slots.count() == 0);
        CHECK(slots.slot_of(3) == ValueSlots::none);
    }
}

// The same against a reference, for sets of numbers that no case above
// names: runs without a gap, single numbers, and numbers far apart, coming in
// the order of the numbers, in a shuffled one, and in runs that lie across one
// another as the values of several datatypes do. Each number brings an
// element for one of two arrays or for both, some of them gone, as a view
// reads the adjacency of some value nodes and the texts of others; in every
// fourth round the slots are assumed ahead of the numbers. The seed is
// fixed, and the claims hold for whatever order a shuffle makes of it.
TEST_CASE("value slots: every set of numbers is led to its ranks, in whatever order the numbers come, and the two arrays follow" * doctest::test_suite("slow"))
{
    std::mt19937_64 random(20261231);
    for (int round = 0; round < 240; ++round)
    {
        CAPTURE(round);
        std::set<std::uint64_t> chosen;
        std::uint64_t           number  = random() % 3;
        const std::uint64_t     pieces  = 1 + random() % 30;
        const bool              assumed = round % 4 == 3;
        for (std::uint64_t piece = 0; piece < pieces; ++piece)
        {
            const std::uint64_t run = 1 + random() % (round % 2 == 0 ? 3 : 700);
            for (std::uint64_t i = 0; i < run; ++i)
                chosen.insert(number++);
            // Assumed slots are those of a load that reads nearly every
            // number: the numbers lie close together there.
            number += !assumed && random() % 4 == 0 ? random() % (std::uint64_t{1} << 30) : random() % (assumed ? 5 : 900);
        }
        const std::vector<std::uint64_t> sorted(chosen.begin(), chosen.end());

        // The order in which the numbers come.
        std::vector<std::uint64_t> arrival = sorted;
        if (round % 3 == 1)
        {
            std::shuffle(arrival.begin(), arrival.end(), random);
        }
        else if (round % 3 == 2)
        {
            const std::size_t                       runs = 2 + random() % 6;
            std::vector<std::vector<std::uint64_t>> dealt(runs);
            for (const std::uint64_t taken : sorted)
                dealt[random() % runs].push_back(taken);
            arrival.clear();
            for (const auto& run : dealt)
                arrival.insert(arrival.end(), run.begin(), run.end());
        }

        // What each number brings: an element, one that is gone, or none,
        // for each of the two arrays, and something for one of them at
        // least. In some rounds the second array gets nothing at all, or
        // elements for the highest numbers alone.
        const int                                                    second_kind = round % 5;
        std::map<std::uint64_t, std::pair<std::string, std::string>> given;
        std::map<std::uint64_t, std::pair<bool, bool>>               entered;
        ValueSlots                                                   slots;
        TextColumn                                                   first, second;
        if (assumed) slots.assume(sorted.back() + 1 + random() % 3);
        bool any_late = false;
        for (const std::uint64_t taken : arrival)
        {
            bool in_first  = random() % 4 != 0;
            bool in_second = second_kind == 0 ? false : second_kind == 1 ? taken * 2 > sorted.back()
                                                                         : random() % 3 != 0;
            if (!in_first && !in_second) in_first = true;
            const std::string text_first  = in_first && random() % 8 != 0 ? "a" + std::to_string(taken) : "";
            const std::string text_second = in_second && random() % 8 != 0 ? "b" + std::to_string(taken) : "";
            // The second array first for every other number: either of the
            // two may be the one that gives a number its slot.
            if (taken % 2 == 0)
            {
                if (in_first) any_late = first.enter(slots, taken, text_first) || any_late;
                if (in_second) any_late = second.enter(slots, taken, text_second) || any_late;
            }
            else
            {
                if (in_second) any_late = second.enter(slots, taken, text_second) || any_late;
                if (in_first) any_late = first.enter(slots, taken, text_first) || any_late;
            }
            given[taken]   = {text_first, text_second};
            entered[taken] = {in_first, in_second};
        }
        REQUIRE((!assumed || !any_late));

        // Each element is found where the load put it.
        for (const auto& [taken, texts] : given)
        {
            const std::uint64_t slot = slots.slot_of(taken);
            if (slot != ValueSlots::none)
            {
                if (entered[taken].first) REQUIRE(first.array[static_cast<std::size_t>(slot)] == texts.first);
                if (entered[taken].second) REQUIRE(second.array[static_cast<std::size_t>(slot)] == texts.second);
            }
            else
            {
                if (entered[taken].first) REQUIRE(*first.kept.find(taken) == texts.first);
                if (entered[taken].second) REQUIRE(*second.kept.find(taken) == texts.second);
            }
        }

        const std::size_t first_before  = first.array.size();
        const std::size_t second_before = second.array.size();
        slots.order(first, second);

        // The numbers that keep a slot: every number of a load without
        // assumed slots, and with them the numbers that have an element in
        // one of the arrays.
        std::vector<std::uint64_t> kept;
        for (const std::uint64_t taken : sorted)
            if (!assumed || !given[taken].first.empty() || !given[taken].second.empty()) kept.push_back(taken);

        REQUIRE_FALSE(slots.assumed());
        REQUIRE(first.kept.empty());
        REQUIRE(second.kept.empty());
        REQUIRE(slots.count() == kept.size());
        REQUIRE(walk(slots) == ranked(kept));
        for (std::size_t rank = 0; rank < kept.size(); ++rank)
        {
            REQUIRE(slots.slot_of(kept[rank]) == rank);
            if (chosen.count(kept[rank] + 1) == 0) REQUIRE(slots.slot_of(kept[rank] + 1) == ValueSlots::none);
        }

        // Each array holds the element of each number at the slot of the
        // number, and ends behind its last element that is not gone, where
        // anything moved; an array of a load that met its numbers in
        // ascending order stands as the load left it.
        std::vector<std::string> expected_first, expected_second;
        for (const std::uint64_t taken : kept)
        {
            expected_first.push_back(given[taken].first);
            expected_second.push_back(given[taken].second);
        }
        if (assumed || any_late)
        {
            while (!expected_first.empty() && expected_first.back().empty())
                expected_first.pop_back();
            while (!expected_second.empty() && expected_second.back().empty())
                expected_second.pop_back();
        }
        else
        {
            expected_first.resize(first_before);
            expected_second.resize(second_before);
        }
        REQUIRE(first.array == expected_first);
        REQUIRE(second.array == expected_second);

        // The numbers below which none is missing.
        std::uint64_t direct = 0;
        while (direct < kept.size() && kept[static_cast<std::size_t>(direct)] == direct)
            ++direct;
        REQUIRE(slots.direct() == direct);
        if (direct == kept.size()) REQUIRE(slots.blocks() == 0);

        // The words of the numbers, as the walk that ends a load asks for
        // them: the bits of the numbers with a slot, and the slots ahead.
        for (int probe = 0; probe < 12; ++probe)
        {
            const std::uint64_t index = kept.empty() ? 0 : kept[random() % kept.size()] / 64 + random() % 3;
            std::uint64_t       bits  = 0;
            std::uint64_t       ahead = 0;
            for (const std::uint64_t taken : kept)
            {
                if (taken < index * 64)
                    ++ahead;
                else if (taken < index * 64 + 64)
                    bits |= std::uint64_t{1} << (taken - index * 64);
            }
            const ValueSlots::Word word = slots.word(index);
            REQUIRE(word.bits == bits);
            REQUIRE(word.ahead == ahead);
        }
    }
}

// --- the value store -------------------------------------------------------------

// The value node's record occupies 16 bytes, and its widths bound what the
// store holds: 2^48 bytes of text, 2^24 datatypes, and an equal number of
// tags. A literal beyond a bound is refused with a message, as a silent
// wrap of an index would give it the text or datatype of a different value.
// A lexical form is bounded below the 2^32 - 1 bytes that the record could
// name, by the text that a chunk of the value section of a file holds: with
// the same number for both, every value the store takes fits a chunk, and
// the layout of the section (ValueStore::plan_section) has nothing to
// refuse.
TEST_CASE("value store: the bounds are those of the record's widths, and of a chunk for a lexical form")
{
    const ValueStore::Limits limits;
    CHECK(limits.lexical_bytes == zelph::network::serialization::value_chunk_text_bytes);
    CHECK(limits.lexical_bytes == 256ull * 1024 * 1024);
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

// A file holds each value under the id it had in the session that saved it,
// and the statements of the file name the node by that id. A load therefore
// enters a value under the sequence number of its id, in the order of the
// chunks, which is by datatype and not by id, and it sets the counter to that
// of the file, so that the numbers between the values and the counter, which
// took no value, are not given out again.
TEST_CASE("value store: a load enters each value under the id of its file")
{
    ValueStore        store;
    const std::string a      = "http://example.org/a";
    const std::string tagged = std::string(ValueStore::lang_string);
    const Node        id     = ValueStore::id_class;

    store.set_counter(6);
    CHECK(store.counter() == 6);
    CHECK(store.next_id() == (id | 6));

    const std::uint32_t datatype = store.datatype_index(a);
    const std::uint32_t strings  = store.datatype_index(tagged);
    const std::uint32_t de       = store.tag_index("de");
    // A datatype and a tag are entered once, and found from then on.
    CHECK(store.datatype_index(a) == datatype);
    CHECK(store.tag_index("de") == de);
    CHECK(store.tagged(strings));
    CHECK_FALSE(store.tagged(datatype));

    store.load(id | 4, datatype, 0, "four");
    store.load(id | 1, datatype, 0, std::string_view("o\0e", 3));
    store.load(id | 3, strings, de, "drei");
    CHECK(store.size() == 3);
    CHECK(store.counter() == 6);

    ValueStore::Parts parts;
    REQUIRE(store.parts(id | 4, parts));
    CHECK(parts.lexical == "four");
    CHECK(parts.datatype == a);
    CHECK(parts.tag.empty());
    REQUIRE(store.parts(id | 1, parts));
    CHECK(parts.lexical == std::string("o\0e", 3));
    REQUIRE(store.parts(id | 3, parts));
    CHECK(parts.lexical == "drei");
    CHECK(parts.datatype == tagged);
    CHECK(parts.tag == "de");

    // The content index holds each of them.
    CHECK(store.find("four", a, "") == (id | 4));
    CHECK(store.find(std::string_view("o\0e", 3), a, "") == (id | 1));
    CHECK(store.find("drei", tagged, "de") == (id | 3));
    CHECK(store.find("drei", a, "") == 0);

    // The numbers that the file gave no value hold none.
    CHECK_FALSE(store.holds(id));
    CHECK_FALSE(store.holds(id | 2));
    CHECK_FALSE(store.holds(id | 5));

    SUBCASE("the next value node takes the counter, behind the numbers that took no value")
    {
        CHECK(store.add("new", a, "") == (id | 6));
        CHECK(store.counter() == 7);
        CHECK_FALSE(store.holds(id | 5));
        REQUIRE(store.parts(id | 6, parts));
        CHECK(parts.lexical == "new");
        CHECK(store.find("new", a, "") == (id | 6));
        CHECK(store.add("next", a, "") == (id | 7));
        CHECK(store.size() == 5);
    }

    SUBCASE("an id that is no value node below the counter is refused")
    {
        CHECK_THROWS_AS(store.load(id | 6, datatype, 0, "x"), std::invalid_argument);
        CHECK_THROWS_AS(store.load(7, datatype, 0, "x"), std::invalid_argument);
        CHECK(store.size() == 3);
        CHECK(store.find("x", a, "") == 0);
    }

    SUBCASE("a node that holds a value is refused")
    {
        const std::uint64_t bytes = store.text_bytes();
        CHECK_THROWS_WITH_AS(store.load(id | 4, datatype, 0, "again"), ("value node " + std::to_string(id | 4) + " stands in the value section twice").c_str(), std::invalid_argument);
        REQUIRE(store.parts(id | 4, parts));
        CHECK(parts.lexical == "four");
        CHECK(store.find("again", a, "") == 0);
        CHECK(store.size() == 3);
        CHECK(store.text_bytes() == bytes);
    }

    SUBCASE("a literal that another node holds is refused, and the store stays as it was")
    {
        const std::uint64_t bytes = store.text_bytes();
        CHECK_THROWS_WITH_AS(store.load(id | 2, datatype, 0, "four"),
                             ("value nodes " + std::to_string(id | 4) + " and " + std::to_string(id | 2) + " hold the same literal, and a literal has a single node").c_str(),
                             std::invalid_argument);
        CHECK_FALSE(store.holds(id | 2));
        CHECK(store.size() == 3);
        CHECK(store.text_bytes() == bytes);
        CHECK(store.find("four", a, "") == (id | 4));

        // The same text under another datatype, and under another tag, is
        // another literal.
        CHECK_NOTHROW(store.load(id | 2, strings, de, "four"));
        CHECK_NOTHROW(store.load(id, strings, store.tag_index("en"), "drei"));
        CHECK(store.size() == 5);
        CHECK(store.find("drei", tagged, "en") == id);
    }

    SUBCASE("an emptied store has no counter")
    {
        store.clear();
        CHECK(store.counter() == 0);
        CHECK(store.next_id() == id);
        CHECK(store.add("first", a, "") == id);
    }
}

// The chunks of the value section hold the values of one datatype each, so a
// load that reads them without the adjacency of their nodes meets the
// sequence numbers in runs that lie across one another. Each value is found
// from the moment it is entered, also one whose number has no slot yet
// because it came below one that has. Once the load has read its chunks, the
// records are put in the order of the numbers (ValueStore::order): the layout
// of the value section, which a save makes in one pass over the records,
// takes the values of a datatype in the order of their ids, and a file with
// them in the order of the load would be another file.
TEST_CASE("value store: values that come in the order of their datatypes are put in the order of their numbers")
{
    ValueStore        store;
    const std::string a  = "http://example.org/a";
    const std::string b  = "http://example.org/b";
    const Node        id = ValueStore::id_class;

    store.set_counter(1000);
    const std::uint32_t first  = store.datatype_index(a);
    const std::uint32_t second = store.datatype_index(b);

    // The numbers 2, 7 and 600 of one datatype, then 0, 5, 9 and 900 of the
    // other.
    const std::vector<std::pair<std::uint64_t, std::uint32_t>> file{{2, first}, {7, first}, {600, first}, {0, second}, {5, second}, {9, second}, {900, second}};
    // The numbers 2, 7, 600 and 900 come above every number before them and
    // take a slot each; 0, 5 and 9 come below the number 600 and take none.
    std::vector<std::uint64_t> taken;
    for (const auto& [number, datatype] : file)
        taken.push_back(store.load(id | number, datatype, 0, "v" + std::to_string(number)));
    CHECK(taken == std::vector<std::uint64_t>{0, 1, 2, ValueSlots::none, ValueSlots::none, ValueSlots::none, 3});
    CHECK(store.unsettled());
    CHECK(store.slots().count() == 4);
    CHECK(store.records() == 4);
    CHECK(store.slot_of(id | 5) == ValueSlots::none);

    const auto check_values = [&]
    {
        for (const auto& [number, datatype] : file)
        {
            CAPTURE(number);
            const std::string& iri = datatype == first ? a : b;
            ValueStore::Parts  parts;
            REQUIRE(store.parts(id | number, parts));
            CHECK(parts.lexical == "v" + std::to_string(number));
            CHECK(parts.datatype == iri);
            CHECK(store.find("v" + std::to_string(number), iri, "") == (id | number));
        }
        CHECK_FALSE(store.holds(id | 3));
        CHECK_FALSE(store.holds(id | 601));
        CHECK(store.size() == file.size());
    };
    check_values();

    SUBCASE("a value whose number has no slot yet is refused a second time as any other")
    {
        const std::uint64_t bytes = store.text_bytes();
        CHECK_THROWS_WITH_AS(store.load(id | 5, first, 0, "again"), ("value node " + std::to_string(id | 5) + " stands in the value section twice").c_str(), std::invalid_argument);
        CHECK(store.find("again", a, "") == 0);
        CHECK(store.text_bytes() == bytes);
        check_values();
    }

    SUBCASE("a literal that another node holds is refused for such a number, and the store stays as it was")
    {
        const std::uint64_t bytes = store.text_bytes();
        CHECK_THROWS_WITH_AS(store.load(id | 3, first, 0, "v7"),
                             ("value nodes " + std::to_string(id | 7) + " and " + std::to_string(id | 3) + " hold the same literal, and a literal has a single node").c_str(),
                             std::invalid_argument);
        CHECK(store.text_bytes() == bytes);
        check_values();
        // The number holds no value, and takes one.
        CHECK_NOTHROW(store.load(id | 3, second, 0, "v7"));
        CHECK(store.find("v7", b, "") == (id | 3));
        CHECK(store.size() == file.size() + 1);
        store.order();
        CHECK(store.records() == file.size() + 1);
        CHECK(store.slot_of(id | 3) == 2);
        CHECK(store.find("v7", b, "") == (id | 3));
        CHECK(store.find("v7", a, "") == (id | 7));
    }

    SUBCASE("order() puts the records in the order of the numbers")
    {
        // The slots in the order of the numbers 0, 2, 5, 7, 9, 600 and 900.
        store.order();
        CHECK_FALSE(store.unsettled());
        CHECK(store.slots().count() == file.size());
        CHECK(store.records() == file.size());
        {
            const std::vector<std::uint64_t> sorted{0, 2, 5, 7, 9, 600, 900};
            for (std::size_t rank = 0; rank < sorted.size(); ++rank)
                CHECK(store.slot_of(id | sorted[rank]) == rank);
        }
        check_values();

        // The section as a save lays it out and reads it: the values of each
        // datatype in the order of their ids.
        const auto all = [](const std::uint64_t)
        { return true; };
        const auto plan = store.plan_section(100, ValueStore::Limits{}.lexical_bytes, all);
        REQUIRE(plan.chunks.size() == 2);
        CHECK(plan.chunks[0].first == 2);
        CHECK(plan.chunks[0].values == 3);
        CHECK(plan.chunks[1].first == 0);
        CHECK(plan.chunks[1].values == 4);
        auto                       walk = store.walk_section(plan, 100, all);
        std::vector<std::uint64_t> of_first, of_second;
        // The walk hands each value out with its number: the text is the
        // one of that number, now that the records have moved.
        const auto text_of = [](const auto& value)
        {
            std::string text;
            value.lexical_pieces([&text](const std::string_view piece)
                                 { text.append(piece); });
            return text;
        };
        walk.values(0, [&](const std::uint64_t sequence, const auto& value)
                    {
            of_first.push_back(sequence);
            CHECK(text_of(value) == "v" + std::to_string(sequence)); });
        walk.values(1, [&](const std::uint64_t sequence, const auto& value)
                    {
            of_second.push_back(sequence);
            CHECK(text_of(value) == "v" + std::to_string(sequence)); });
        CHECK(of_first == std::vector<std::uint64_t>{2, 7, 600});
        CHECK(of_second == std::vector<std::uint64_t>{0, 5, 9, 900});

        // A value created afterwards takes the counter, and the slot behind the
        // seven.
        CHECK(store.add("new", a, "") == (id | 1000));
        CHECK(store.slots().slot_of(1000) == 7);
        CHECK(store.records() == 8);
    }
}

// A load knows, from the chunk directory of its file, how many values the
// chunks hold that it is about to read. Where they are the values of every
// number below the literal counter, or of all but one in 32, the store gives
// each number the slot that equals it before the first value comes: the
// records are then written where they stay, in whatever order the chunks
// bring the numbers, and no number is a late one. That is the load of a
// network without a gap, whole or as a view, which is to cost what it costs
// with records over the sequence numbers. The end of the load confirms the
// slots where every number got its value, and closes those of the numbers
// that got none.
TEST_CASE("value store: a load that reads a value for nearly every number below the counter writes each record where it stays")
{
    const std::string a  = "http://example.org/a";
    const std::string b  = "http://example.org/b";
    const Node        id = ValueStore::id_class;

    // The values of 1000 numbers, without those that `missing` names, in the
    // order of a file: the even numbers of one datatype, then the odd ones
    // of the other.
    const auto load = [&](ValueStore& store, const std::set<std::uint64_t>& missing)
    {
        store.set_counter(1000);
        store.reserve(1000 - missing.size());
        const std::uint32_t        first  = store.datatype_index(a);
        const std::uint32_t        second = store.datatype_index(b);
        std::vector<std::uint64_t> slots;
        for (const std::uint64_t parity : {0, 1})
            for (std::uint64_t number = parity; number < 1000; number += 2)
                if (missing.count(number) == 0) slots.push_back(store.load(id | number, parity == 0 ? first : second, 0, "v" + std::to_string(number)));
        return slots;
    };
    // Each value is found under its id and by its content, and the numbers
    // without one hold none.
    const auto check_values = [&](const ValueStore& store, const std::set<std::uint64_t>& missing)
    {
        for (std::uint64_t number = 0; number < 1000; ++number)
        {
            CAPTURE(number);
            const std::string& datatype = number % 2 == 0 ? a : b;
            ValueStore::Parts  parts;
            if (missing.count(number) != 0)
            {
                REQUIRE_FALSE(store.holds(id | number));
                REQUIRE(store.find("v" + std::to_string(number), datatype, "") == 0);
                continue;
            }
            REQUIRE(store.parts(id | number, parts));
            REQUIRE(parts.lexical == "v" + std::to_string(number));
            REQUIRE(parts.datatype == datatype);
            REQUIRE(store.find("v" + std::to_string(number), datatype, "") == (id | number));
        }
        CHECK(store.size() == 1000 - missing.size());
    };
    // The section as a save lays it out: the values of each datatype in the
    // order of their ids.
    const auto check_section = [&](const ValueStore& store, const std::set<std::uint64_t>& missing)
    {
        const auto all = [](const std::uint64_t)
        { return true; };
        const auto plan = store.plan_section(100000, ValueStore::Limits{}.lexical_bytes, all);
        REQUIRE(plan.chunks.size() == 2);
        auto walked = store.walk_section(plan, 100000, all);
        for (std::size_t chunk = 0; chunk < 2; ++chunk)
        {
            std::vector<std::uint64_t> expected, written;
            for (std::uint64_t number = chunk; number < 1000; number += 2)
                if (missing.count(number) == 0) expected.push_back(number);
            walked.values(chunk, [&](const std::uint64_t sequence, const auto& value)
                          {
                written.push_back(sequence);
                std::string text;
                value.lexical_pieces([&text](const std::string_view piece)
                                     { text.append(piece); });
                CHECK(text == "v" + std::to_string(sequence)); });
            CHECK(written == expected);
        }
    };

    SUBCASE("every number: the slot of each is the number, and nothing moves")
    {
        ValueStore                       store;
        const std::vector<std::uint64_t> slots = load(store, {});
        // The odd numbers come below the even ones, and each stands at its
        // own slot all the same.
        std::vector<std::uint64_t> expected;
        for (const std::uint64_t parity : {0, 1})
            for (std::uint64_t number = parity; number < 1000; number += 2)
                expected.push_back(number);
        CHECK(slots == expected);
        CHECK(store.unsettled());
        CHECK(store.slots().direct() == 1000);
        check_values(store, {});

        store.order();
        CHECK_FALSE(store.unsettled());
        CHECK(store.slots().count() == 1000);
        CHECK(store.slots().direct() == 1000);
        CHECK(store.slots().blocks() == 0);
        CHECK(store.records() == 1000);
        check_values(store, {});
        check_section(store, {});
        // The next value takes the counter, and the slot behind them.
        CHECK(store.add("new", a, "") == (id | 1000));
        CHECK(store.slot_of(id | 1000) == 1000);
    }

    SUBCASE("a few numbers without a value: their slots are closed, and the records above them move down")
    {
        // Three of a thousand, which is within one in 32: the first number,
        // one in the middle of a segment of records, and the last. The
        // records lie in several segments of 256.
        const std::set<std::uint64_t>    missing{0, 300, 999};
        ValueStore                       store;
        const std::vector<std::uint64_t> slots = load(store, missing);
        CHECK(slots.front() == 2);
        CHECK(store.slots().direct() == 1000);
        check_values(store, missing);

        store.order();
        CHECK_FALSE(store.unsettled());
        CHECK(store.slots().count() == 997);
        CHECK(store.slots().direct() == 0);
        CHECK(store.slots().blocks() == 2);
        CHECK(store.records() == 997);
        CHECK(store.slot_of(id | 1) == 0);
        CHECK(store.slot_of(id | 299) == 298);
        CHECK(store.slot_of(id | 301) == 299);
        CHECK(store.slot_of(id | 998) == 996);
        CHECK(store.slot_of(id | 300) == ValueSlots::none);
        check_values(store, missing);
        check_section(store, missing);
        CHECK(store.add("new", a, "") == (id | 1000));
        CHECK(store.slot_of(id | 1000) == 997);
        CHECK(store.records() == 998);
    }

    SUBCASE("more numbers without a value than one in 32: no slot is assumed")
    {
        // 32 of a thousand: the odd numbers come below the even ones and are
        // late numbers, which the end of the load puts in their place.
        std::set<std::uint64_t> missing;
        for (std::uint64_t number = 7; missing.size() < 32; number += 31)
            missing.insert(number);
        ValueStore                       store;
        const std::vector<std::uint64_t> slots = load(store, missing);
        CHECK(store.slots().direct() == 1);
        CHECK(slots[1] == 1);
        // Every odd number but the last, which lies above every number with
        // a slot: 16 of the 500 are among the missing ones.
        CHECK(std::count(slots.begin(), slots.end(), ValueSlots::none) == 483);
        CHECK(slots.back() != ValueSlots::none);
        CHECK(store.unsettled());
        check_values(store, missing);

        store.order();
        CHECK(store.slots().count() == 968);
        CHECK(store.slots().direct() == 7);
        CHECK(store.records() == 968);
        check_values(store, missing);
        check_section(store, missing);
    }

    SUBCASE("a count that the values do not keep: the slots of the numbers that got none are closed")
    {
        // The load was told of a thousand values and is refused on its way,
        // at the second value of a node: it leaves the 500 even numbers.
        ValueStore store;
        store.set_counter(1000);
        store.reserve(1000);
        const std::uint32_t datatype = store.datatype_index(a);
        for (std::uint64_t number = 0; number < 1000; number += 2)
            store.load(id | number, datatype, 0, "v" + std::to_string(number));
        CHECK_THROWS_AS(store.load(id | 4, datatype, 0, "again"), std::invalid_argument);
        CHECK(store.slots().count() == 1000);

        store.order();
        CHECK(store.slots().count() == 500);
        CHECK(store.slots().direct() == 1);
        CHECK(store.records() == 500);
        for (std::uint64_t number = 0; number < 1000; ++number)
        {
            REQUIRE(store.holds(id | number) == (number % 2 == 0));
            REQUIRE(store.slot_of(id | number) == (number % 2 == 0 ? number / 2 : ValueSlots::none));
        }
        CHECK(store.find("v998", a, "") == (id | 998));
    }

    SUBCASE("a load that is told of no value, or of more than the counter allows, assumes nothing")
    {
        ValueStore store;
        store.set_counter(1000);
        store.reserve(0);
        CHECK_FALSE(store.unsettled());
        store.reserve(1001);
        CHECK_FALSE(store.unsettled());
        CHECK(store.slots().count() == 0);
    }
}

// The header of a file gives the literal counter, and a network numbers its
// value nodes on from it, also where it lies far above the value nodes of
// the file: a slice keeps the counter of the network it was cut from, and a
// header may hold any number. The counter is a number and nothing else. The
// value created at it stands directly behind the loaded ones, where records
// over the sequence numbers took one for each number below the counter.
TEST_CASE("value store: a value created after a load stands behind the loaded ones, wherever the counter is")
{
    const std::string a  = "http://example.org/a";
    const Node        id = ValueStore::id_class;
    for (const std::uint64_t counter : std::vector<std::uint64_t>{6, std::uint64_t{1} << 41, ValueStore::id_payload})
    {
        CAPTURE(counter);
        ValueStore store;
        store.set_counter(counter);
        const std::uint32_t datatype = store.datatype_index(a);
        store.load(id | 1, datatype, 0, "one");
        store.load(id | 4, datatype, 0, "four");
        CHECK(store.records() == 2);

        CHECK(store.add("new", a, "") == (id | counter));
        CHECK(store.counter() == counter + 1);
        CHECK(store.records() == 3);
        CHECK(store.slots().count() == 3);
        CHECK(store.slots().slot_of(counter) == 2);
        CHECK(store.find("new", a, "") == (id | counter));
        ValueStore::Parts parts;
        REQUIRE(store.parts(id | counter, parts));
        CHECK(parts.lexical == "new");
        CHECK_FALSE(store.holds(id | (counter - 1)));
        REQUIRE(store.parts(id | 4, parts));
        CHECK(parts.lexical == "four");

        if (counter == ValueStore::id_payload)
        {
            // The value took the last sequence number that an id holds.
            CHECK_THROWS_WITH_AS(store.add("more", a, ""), "the value store has given out every sequence number of a value node", std::length_error);
            CHECK(store.size() == 3);
        }
        else
        {
            CHECK(store.add("more", a, "") == (id | (counter + 1)));
            CHECK(store.records() == 4);
        }
    }
}

// A value node that is removed in a session leaves its record in place as a
// dead one, and its slot with it: the arrays move no entry while a session
// reads them. The value created next takes the slot behind the last one and
// not the one that became free, and an emptied store gives all of them up.
TEST_CASE("value store: a removed value keeps its slot, and the next value takes the one behind the last")
{
    ValueStore        store;
    const std::string a  = "http://example.org/a";
    const Node        id = ValueStore::id_class;
    CHECK(store.add("zero", a, "") == id);
    CHECK(store.add("one", a, "") == (id | 1));
    CHECK(store.add("two", a, "") == (id | 2));

    store.erase(id | 1);
    CHECK(store.size() == 2);
    CHECK(store.records() == 3);
    CHECK(store.slots().count() == 3);
    CHECK(store.slots().slot_of(1) == 1);
    CHECK_FALSE(store.holds(id | 1));

    CHECK(store.add("three", a, "") == (id | 3));
    CHECK(store.records() == 4);
    CHECK(store.slots().slot_of(3) == 3);
    CHECK(store.slots().direct() == 4);
    CHECK(store.slots().blocks() == 0);

    store.clear();
    CHECK(store.records() == 0);
    CHECK(store.slots().count() == 0);
}

// The bounds of the store hold for a value that a file brings as for one
// that a session creates: the record of a value has the same widths.
TEST_CASE("value store: a load is held to the bounds of the store")
{
    ValueStore::Limits limits;
    limits.lexical_bytes = 8;
    limits.text_bytes    = 12;
    limits.datatypes     = 1;
    limits.tags          = 1;
    ValueStore store(limits);
    const Node id = ValueStore::id_class;

    store.set_counter(4);
    const std::uint32_t strings = store.datatype_index(std::string(ValueStore::lang_string));
    const std::uint32_t de      = store.tag_index("de");
    CHECK_THROWS_AS(store.datatype_index("http://example.org/a"), std::length_error);
    CHECK_THROWS_AS(store.tag_index("en"), std::length_error);

    CHECK_THROWS_AS(store.load(id, strings, de, "123456789"), std::length_error);
    CHECK_NOTHROW(store.load(id, strings, de, "12345678"));
    // Eight bytes are in the arena, and five more would pass its twelve.
    CHECK_THROWS_AS(store.load(id | 1, strings, de, "12345"), std::length_error);
    CHECK_NOTHROW(store.load(id | 1, strings, de, "1234"));
    CHECK(store.size() == 2);
    CHECK(store.text_bytes() == 12);
    CHECK_FALSE(store.holds(id | 2));
}

// What a save writes of the store: the values of one datatype in a chunk,
// in the order of their ids, and a new chunk wherever the next value would
// pass one of the two bounds of a chunk. The bounds of a file are a million
// values and 256 MiB of lexical forms; the tests give the layout bounds that
// seven values reach.
//
// The layout names a chunk by its first value and the number of its values,
// and holds nothing for a single value: a layout that listed the values
// would take eight bytes for each of them for as long as a save writes,
// which is 8 GB for 10^9 values, where every other section of a file needs
// the message of one chunk. The values of the chunks are read from the
// records (walk_section), through a buffer of a fixed number of sequence
// numbers, which the tests give sizes from one value upward: whatever the
// buffer holds, each chunk gets its own values, in ascending order.
TEST_CASE("value store: the value section is laid out by datatype, in the order of the ids, and cut at the bounds of a chunk")
{
    ValueStore        store;
    const std::string a  = "http://example.org/a";
    const std::string b  = "http://example.org/b";
    const Node        id = ValueStore::id_class;

    store.add("aa", a, "");   // 0
    store.add("b", b, "");    // 1
    store.add("aaa", a, "");  // 2
    store.add("", a, "");     // 3
    store.add("bb", b, "");   // 4
    store.add("aaaa", a, ""); // 5
    store.add("a", a, "");    // 6

    const std::function<bool(std::uint64_t)> all = [](const std::uint64_t)
    { return true; };
    using Sequences = std::vector<std::uint64_t>;
    using Chunks    = std::vector<Sequences>;

    // The values of each chunk of a layout, as a save reads them from the
    // records through a buffer of `buffer_values` sequence numbers.
    const auto values_of = [](const ValueStore& from, const ValueStore::SectionPlan& plan, const std::size_t buffer_values, const std::function<bool(std::uint64_t)>& kept)
    {
        Chunks chunks(plan.chunks.size());
        auto   walk = from.walk_section(plan, buffer_values, kept);
        for (std::size_t chunk = 0; chunk < plan.chunks.size(); ++chunk)
            walk.values(chunk, [&](const std::uint64_t sequence, const auto& value)
                        {
                chunks[chunk].push_back(sequence);
                // The value that comes with a number is the one of that
                // number: its text and its tag.
                ValueStore::Parts parts;
                REQUIRE(from.parts(ValueStore::id_class | sequence, parts));
                std::string text;
                value.lexical_pieces([&text](const std::string_view piece)
                                     { text.append(piece); });
                CHECK(text == parts.lexical);
                CHECK(value.tag() == from.tag_of(sequence)); });
        return chunks;
    };
    // The same for every size of the buffer up to one that holds the whole
    // section, which all have to agree.
    const auto read = [&](const ValueStore& from, const ValueStore::SectionPlan& plan, const std::function<bool(std::uint64_t)>& kept)
    {
        const Chunks chunks = values_of(from, plan, 1, kept);
        for (std::size_t buffer_values = 2; buffer_values <= 9; ++buffer_values)
        {
            CAPTURE(buffer_values);
            CHECK(values_of(from, plan, buffer_values, kept) == chunks);
        }
        return chunks;
    };

    // A chunk as its first value, the number of its values, and the bytes
    // of their lexical forms.
    const auto shape = [](const ValueStore::SectionPlan::Chunk& chunk)
    { return std::tuple<std::uint64_t, std::size_t, std::uint64_t>(chunk.first, chunk.values, chunk.text_bytes); };
    using Shape = std::tuple<std::uint64_t, std::size_t, std::uint64_t>;

    SUBCASE("a chunk for each datatype, in the order in which the store met the datatypes")
    {
        const ValueStore::SectionPlan plan = store.plan_section(100, 100, all);
        REQUIRE(plan.chunks.size() == 2);
        CHECK(store.datatype_at(plan.chunks[0].datatype) == a);
        CHECK(shape(plan.chunks[0]) == Shape(0, 5, 10));
        CHECK(store.datatype_at(plan.chunks[1].datatype) == b);
        CHECK(shape(plan.chunks[1]) == Shape(1, 2, 3));
        CHECK(read(store, plan, all) == Chunks{{0, 2, 3, 5, 6}, {1, 4}});
    }

    SUBCASE("a chunk holds no more values than its bound")
    {
        // The chunks of a datatype follow one another, also where a chunk
        // of the other datatype begins at a lower sequence number.
        const ValueStore::SectionPlan plan = store.plan_section(2, 100, all);
        REQUIRE(plan.chunks.size() == 4);
        CHECK(shape(plan.chunks[0]) == Shape(0, 2, 5));
        CHECK(shape(plan.chunks[1]) == Shape(3, 2, 4));
        CHECK(shape(plan.chunks[2]) == Shape(6, 1, 1));
        CHECK(store.datatype_at(plan.chunks[2].datatype) == a);
        CHECK(shape(plan.chunks[3]) == Shape(1, 2, 3));
        CHECK(store.datatype_at(plan.chunks[3].datatype) == b);
        CHECK(read(store, plan, all) == Chunks{{0, 2}, {3, 5}, {6}, {1, 4}});
    }

    SUBCASE("a chunk holds no more bytes of lexical forms than its bound")
    {
        // Two and three bytes fill the first chunk to its five, and the
        // empty form still goes into it; four bytes open the next chunk,
        // which the last byte fills.
        const ValueStore::SectionPlan plan = store.plan_section(100, 5, all);
        REQUIRE(plan.chunks.size() == 3);
        CHECK(shape(plan.chunks[0]) == Shape(0, 3, 5));
        CHECK(shape(plan.chunks[1]) == Shape(5, 2, 5));
        CHECK(shape(plan.chunks[2]) == Shape(1, 2, 3));
        CHECK(read(store, plan, all) == Chunks{{0, 2, 3}, {5, 6}, {1, 4}});
    }

    SUBCASE("a value that is gone has no place in the section, and neither has one that the filter drops")
    {
        store.erase(id | 2);
        const std::function<bool(std::uint64_t)> kept = [](const std::uint64_t sequence)
        { return sequence != 4; };
        const ValueStore::SectionPlan plan = store.plan_section(100, 100, kept);
        REQUIRE(plan.chunks.size() == 2);
        CHECK(shape(plan.chunks[0]) == Shape(0, 4, 7));
        CHECK(shape(plan.chunks[1]) == Shape(1, 1, 1));
        CHECK(read(store, plan, kept) == Chunks{{0, 3, 5, 6}, {1}});
    }

    SUBCASE("a chunk begins at the first value that is kept")
    {
        // The first value of each datatype is gone or dropped, so each
        // chunk begins behind it.
        store.erase(id | 0);
        const std::function<bool(std::uint64_t)> kept = [](const std::uint64_t sequence)
        { return sequence != 1; };
        const ValueStore::SectionPlan plan = store.plan_section(2, 100, kept);
        REQUIRE(plan.chunks.size() == 3);
        CHECK(shape(plan.chunks[0]) == Shape(2, 2, 3));
        CHECK(shape(plan.chunks[1]) == Shape(5, 2, 5));
        CHECK(shape(plan.chunks[2]) == Shape(4, 1, 2));
        CHECK(read(store, plan, kept) == Chunks{{2, 3}, {5, 6}, {4}});
    }

    SUBCASE("a datatype without a value gets no chunk")
    {
        store.erase(id | 1);
        store.erase(id | 4);
        const ValueStore::SectionPlan plan = store.plan_section(100, 100, all);
        REQUIRE(plan.chunks.size() == 1);
        CHECK(store.datatype_at(plan.chunks[0].datatype) == a);
        CHECK(shape(plan.chunks[0]) == Shape(0, 5, 10));
        CHECK(read(store, plan, all) == Chunks{{0, 2, 3, 5, 6}});
    }

    SUBCASE("an empty store has an empty section")
    {
        const ValueStore              empty;
        const ValueStore::SectionPlan plan = empty.plan_section(100, 100, all);
        CHECK(plan.chunks.empty());
        CHECK(read(empty, plan, all).empty());
    }

    SUBCASE("the chunks of many datatypes share a walk and each gets its own values")
    {
        // Five datatypes in turn, with values that are gone and values that
        // the filter drops among them, in chunks of up to three values:
        // a datatype has several chunks, and a buffer holds the chunks of
        // several datatypes, a part of the chunks of one, or a single
        // chunk. Each chunk is held against the values that a walk for the
        // datatype alone finds.
        ValueStore many;
        for (int i = 0; i < 57; ++i)
            many.add(std::to_string(i), "http://example.org/datatype/" + std::to_string(i % 5), "");
        for (const int gone : {0, 6, 7, 30, 56})
            many.erase(id | static_cast<Node>(gone));
        const std::function<bool(std::uint64_t)> kept = [](const std::uint64_t sequence)
        { return sequence % 11 != 3; };

        const ValueStore::SectionPlan plan = many.plan_section(3, 100, kept);
        Chunks                        expected;
        for (int datatype = 0; datatype < 5; ++datatype)
        {
            Sequences of_datatype;
            for (std::uint64_t sequence = 0; sequence < 57; ++sequence)
                if (sequence % 5 == static_cast<std::uint64_t>(datatype) && many.holds(id | sequence) && kept(sequence)) of_datatype.push_back(sequence);
            for (std::size_t at = 0; at < of_datatype.size(); at += 3)
                expected.emplace_back(of_datatype.begin() + static_cast<std::ptrdiff_t>(at), of_datatype.begin() + static_cast<std::ptrdiff_t>((std::min)(at + 3, of_datatype.size())));
        }
        REQUIRE(plan.chunks.size() == expected.size());
        CHECK(plan.chunks.size() > 15);
        for (std::size_t chunk = 0; chunk < expected.size(); ++chunk)
        {
            CAPTURE(chunk);
            CHECK(plan.chunks[chunk].first == expected[chunk].front());
            CHECK(plan.chunks[chunk].values == expected[chunk].size());
        }
        CHECK(read(many, plan, kept) == expected);
    }

    // Behind a gap, a value is led from its number to its record once more
    // when its chunk is written, by the finger that a walk keeps for all of
    // its chunks. Each value that a walk hands out is held against the value
    // that a lookup finds under its number (values_of).
    SUBCASE("the values behind a gap are the ones of their numbers, in blocks that lack no number and in blocks that lack some")
    {
        // The numbers below 3000 without 2 and 1700, as a load enters them:
        // 0 and 1 stand at their own slot, and the blocks of the 512
        // numbers from 512, from 1024 and from 2048 lack none. The values
        // of 211 datatypes take turns, so those of a chunk lie 211 numbers
        // apart, two or three to a block, and each chunk begins below the
        // end of the one before it.
        ValueStore gapped;
        gapped.set_counter(3000);
        gapped.reserve(2998);
        std::vector<std::uint32_t> datatypes;
        for (int datatype = 0; datatype < 211; ++datatype)
            datatypes.push_back(gapped.datatype_index("http://example.org/datatype/" + std::to_string(datatype)));
        Chunks expected(211);
        for (std::uint64_t datatype = 0; datatype < 211; ++datatype)
        {
            for (std::uint64_t number = datatype; number < 3000; number += 211)
            {
                if (number == 2 || number == 1700) continue;
                gapped.load(id | number, datatypes[datatype], 0, "v" + std::to_string(number));
                expected[datatype].push_back(number);
            }
        }
        gapped.order();
        REQUIRE(gapped.size() == 2998);

        const ValueStore::SectionPlan plan = gapped.plan_section(100000, ValueStore::Limits{}.lexical_bytes, all);
        REQUIRE(plan.chunks.size() == 211);
        CHECK(values_of(gapped, plan, 100000, all) == expected);
        // A buffer that holds a few chunks at a time gathers them in as many
        // walks.
        CHECK(values_of(gapped, plan, 64, all) == expected);
    }

    SUBCASE("the values of blocks far apart are the ones of their numbers, in each chunk from the lowest number on")
    {
        // Six values of two datatypes in turn, 70,000 numbers apart: each
        // has a block of its own, with none between them, and the second
        // chunk begins below the last value of the first.
        ValueStore sparse;
        sparse.set_counter(400000);
        sparse.reserve(6);
        const std::uint32_t first  = sparse.datatype_index(a);
        const std::uint32_t second = sparse.datatype_index(b);
        for (const std::uint64_t number : {5, 140000, 280000})
            sparse.load(id | number, first, 0, "v" + std::to_string(number));
        for (const std::uint64_t number : {70000, 210000, 350000})
            sparse.load(id | number, second, 0, "v" + std::to_string(number));
        sparse.order();
        REQUIRE(sparse.size() == 6);

        const ValueStore::SectionPlan plan = sparse.plan_section(100000, ValueStore::Limits{}.lexical_bytes, all);
        REQUIRE(plan.chunks.size() == 2);
        CHECK(read(sparse, plan, all) == Chunks{{5, 140000, 280000}, {70000, 210000, 350000}});
    }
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
