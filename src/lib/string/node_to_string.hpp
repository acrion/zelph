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

#pragma once

#include "network/network_types.hpp"

#include <zelph_export.h>

#include <cstddef>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_set>

namespace zelph::network
{
    class Zelph;
    struct DisplayTables;
}

namespace zelph::string
{
    static constexpr int default_display_max_neighbors{5};

    // Per-node state for script-registered display schemes (see
    // network::DisplayScheme). Callers of node_to_string never construct
    // this -- the top-level call creates the root context and the recursion
    // threads it through. The IN fields describe the PARENT; the OUT fields
    // are the child's report back.
    struct SchemeContext
    {
        const network::DisplayTables* tables{nullptr}; // snapshot, fetched once per top-level call

        // IN: the parent operator, when the parent renders under a scheme.
        std::size_t scheme{0};
        int         precedence{0};
        int         assoc{-1};
        bool        right_side{false};
        bool        active{false};

        // IN: the parent supplies delimiters of its own around this operand
        // (an application's argument list), so no parentheses may be added.
        bool enclosed{false};

        // IN: forbid scheme rendering for this node (bail-out re-render).
        bool no_scheme{false};

        // IN: the caller writes the parentheses around this statement
        // directly (`¬(...)`), so it gets none as a value within another
        // one.
        bool bare_statement{false};

        // IN: the node represents a query's condition, typed on its
        // own line (condition_to_string); solely the top-level call
        // reads it.
        bool typed_condition{false};

        // IN: the node resides at the location where a condition is
        // written, and solely rules and condition lists are positioned
        // above it: the condition within a rule, a member of its
        // condition list or of a query's, or the operand within a negation
        // standing there. A path or neural condition then prints as it is
        // typed at that location.
        bool condition_slot{false};

        // IN: the node serves as the operand within a path condition
        // whose representation appears as `S p⁺ O`, and its predicate
        // bears this marker.
        const char* path_marker{nullptr};

        // OUT: this node is writable in the parent's scheme.
        bool expressible{false};
        // OUT: the rendering used forms the default renderer would not have
        // produced (elided parentheses, foreign numeral prefix).
        bool deviated{false};
        // OUT: the result is a self-delimiting token; do not parenthesize it.
        bool self_delimited{false};
        // OUT: the result is a bare identifier -- required in the head
        // position of an application form.
        bool atomic{false};
    };

    // As long as one remains alive, this thread renders the premises of a
    // deduction or of a proof, which name the facts a firing has discovered: a
    // path or a neural condition prints as the fact it is,
    // `(S p O) closure one-or-more` or `(P) nn net`, outside a condition slot.
    // In all other locations, it appears exactly as it is typed, `S p⁺ O` or
    // `≈net(P)`.
    struct PremiseRendering
    {
        PremiseRendering();
        ~PremiseRendering();
        PremiseRendering(const PremiseRendering&)            = delete;
        PremiseRendering& operator=(const PremiseRendering&) = delete;
    };

    network::Node last_node_to_string_node();
    void          reset_last_node();
    void          set_last_node(network::Node node);
    void          node_to_string(const network::Zelph* const z, std::string& result, const std::string& lang, network::Node node, const int max_objects = default_display_max_neighbors, const network::Variables& variables = {}, network::Node parent = 0, std::shared_ptr<std::unordered_set<network::Node>> history = nullptr, SchemeContext* ctx = nullptr);
    bool          is_inside_node_to_wstring();

    ZELPH_EXPORT bool is_var(std::string token);

    // A token starting with "_:" denotes a blank node within a script. It
    // is not a variable, despite beginning with an underscore, nor is it a
    // name: instead, it is either a label, representing the blank node
    // associated with that label in the document the token stands in, or
    // "@" followed by the sixteen hexadecimal digits of an id, which refers
    // to the blank node the graph holds under that id.
    ZELPH_EXPORT bool is_blank_token(std::string_view token);

    struct BlankToken
    {
        bool          reference{false}; // "_:@" and an id, in contrast to a label
        std::string   label;            // for a label
        network::Node id{0};            // for a reference
    };

    // What a blank token says. Throws std::runtime_error, with a message
    // that names the token, for one that is neither form: an empty label, a
    // label that Turtle does not recognize (is_blank_label), or an "@" that
    // is not followed by the sixteen digits of a blank node's id.
    ZELPH_EXPORT BlankToken read_blank_token(std::string_view token);

    // Whether `label` is a blank node label in Turtle, the segment following
    // the "_:", consisting of a letter, a digit, or "_", followed by
    // letters, digits, "_", "-", ".", and additional characters defined by
    // Turtle's production PN_CHARS, with the final character not being a
    // ".". A token of a script is held to this production, ensuring that
    // every label a script writes corresponds to one that a Turtle document
    // can write for the same node.
    ZELPH_EXPORT bool is_blank_label(std::string_view label);

    // The form a blank node is printed and referenced by: "_:@" and the sixteen
    // lowercase hexadecimal digits of its identifier.
    ZELPH_EXPORT std::string blank_reference(network::Node id);

    // The identifier formed by sixteen hexadecimal digits, in either case,
    // or 0 when `digits` is anything other than a valid sequence or the id
    // is not that of a blank node.
    ZELPH_EXPORT network::Node blank_id_of_digits(std::string_view digits);

    // The form a value node is printed in, which is the form Turtle uses when
    // writing a literal: the lexical form enclosed in double quotes, followed by
    // "@" and the tag in lowercase for a language-tagged string, and otherwise by
    // "^^" and the datatype, as iri_reference writes an IRI. Inside the quotes, a
    // backslash, a quote, a line feed, a carriage return, and a tab are written as
    // the escapes \\ \" \n \r \t, and every other control character (U+0000 to
    // U+001F, U+007F to U+009F) as \u followed by its four hexadecimal digits. This
    // also applies to the two guillemets, which serve to mark a name within a
    // rendering (mark_identifier): the form does not carry identifier marks and
    // holds no guillemet that might be taken for one.
    ZELPH_EXPORT std::string literal_reference(std::string_view lexical, std::string_view datatype, std::string_view lang);

    // What a value node is printed as when the graph does not hold its
    // text: a form that begins as a literal does and names no datatype, so
    // that it is read back as no node.
    ZELPH_EXPORT std::string textless_literal_reference();

    // What the form of literal_reference that begins at `at` says, and how
    // many bytes it takes. Nothing where no such form begins: the reader
    // of a rendering asks this at every quote that stands outside the
    // identifier marks, where a name written in quotes also commences.
    struct LiteralReference
    {
        std::string lexical;
        std::string datatype;
        std::string lang;
        std::size_t length{0};
    };
    ZELPH_EXPORT std::optional<LiteralReference> read_literal_reference(std::string_view text, std::size_t at);

    /// A query's condition, expressed exactly as entered: a negated
    /// condition appearing on its own line prints as `¬(P)`, just like in a
    /// rule's condition slot, where node_to_string writes the fact it is,
    /// `(P) ~ negation` -- the echo and response to "¬(X p b)" then re-enter
    /// as the identical query. A path or neural condition prints as `S p⁺ O`
    /// or `≈net(P)`, and a condition list as `A, B`, with its members
    /// formatted identically. Every other node, and any node possessing a
    /// parent, prints as node_to_string prints it.
    void condition_to_string(const network::Zelph* const z, std::string& result, const std::string& lang, network::Node node, const int max_objects = default_display_max_neighbors, const network::Variables& variables = {}, network::Node parent = 0);

    /// Is the self-fact sugar ":pred subject" re-enterable for this
    /// predicate NAME? Display and the test helpers ask the same function,
    /// so the two cannot drift apart.
    ZELPH_EXPORT bool selffact_sugar_safe(const std::string& name);
}
