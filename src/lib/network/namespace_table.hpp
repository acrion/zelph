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

#include <zelph_export.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace zelph::network
{
    // The pattern of a row in the namespace table: a small regular
    // expression over ASCII that the local name of an IRI has to match as
    // a whole. It recognizes single characters, classes enclosed in
    // square brackets (including ranges), the repetitions "*", "+" and
    // "?", groups within parentheses, and the alternative "|", and
    // nothing beyond that: a pattern employing anything else is refused
    // when it is compiled, ensuring that no construct of a more extensive
    // notation is silently read as something it does not mean.
    //
    // A pattern is compiled just once into a table of states, which a
    // match then follows with a single step per byte and without any
    // allocation. The table remains immutable, allowing any number of
    // threads to match against a single pattern simultaneously.
    class ZELPH_EXPORT LocalNamePattern
    {
    public:
        // Throws std::invalid_argument, with a message that names the
        // pattern, the position and the reason, for a text that is not a
        // pattern.
        explicit LocalNamePattern(std::string_view pattern);

        bool matches(std::string_view local_name) const noexcept;

        // Whether the pattern matches some local name starting with
        // `beginning`. No part of a pattern is unsatisfiable, as an
        // empty class is refused, thus every state in the table except
        // the one that accepts nothing leads on to an accepting state:
        // the answer is whether the table survives `beginning`.
        bool matches_beginning(std::string_view beginning) const noexcept;

        // The number of states in the compiled table, including the
        // state that accepts nothing.
        std::size_t states() const noexcept
        {
            return _accepting.size();
        }

        // A pattern requiring a table with more states than this is
        // refused, thereby limiting the memory of a row to 256 KiB.
        static constexpr std::size_t max_states = 1024;

        // A longer pattern is refused, which limits the work of compiling one.
        static constexpr std::size_t max_length = 4096;

    private:
        static constexpr std::size_t alphabet = 128;

        // _next[state * alphabet + byte] denotes the subsequent state; state 0
        // accepts nothing and transitions solely to itself, state 1 serves as
        // the starting point.
        std::vector<std::uint16_t> _next;
        std::vector<std::uint8_t>  _accepting;
    };

    // One row within the namespace table: the IRIs that begin with
    // `iri_namespace` and whose remainder, the local name, matches
    // `pattern` are the nodes named `name_prefix` followed by the local
    // name in `language`.
    struct NamespaceRow
    {
        std::string iri_namespace;
        std::string language;
        std::string name_prefix;
        std::string pattern;

        bool operator==(const NamespaceRow&) const = default;
    };

    // The namespace table in a given state: a set of rows, at most one per
    // namespace, that remains unaltered once constructed. A registration
    // makes a new table from the prior one (with_row), enabling a reader
    // that holds a table to map through it from any thread while another
    // row is being registered.
    class ZELPH_EXPORT NamespaceTable
    {
    public:
        static constexpr std::size_t no_row = static_cast<std::size_t>(-1);

        // What a row shares among the tables that hold it: its compiled
        // pattern, whether a node within the network was mapped through
        // it, and whether the session was told that a registration for
        // its namespace was not taken. `recordable` is false for a row
        // that every network holds independently and that is therefore
        // never marked as recorded, regardless of how many nodes are
        // mapped through it.
        struct RowState
        {
            explicit RowState(std::string_view pattern, const bool recordable = true) : compiled(pattern), recordable(recordable) {}

            const LocalNamePattern    compiled;
            const bool                recordable;
            mutable std::atomic<bool> recorded{false};
            mutable std::atomic<bool> conflict_noted{false};
        };

        struct Entry
        {
            NamespaceRow                    row;
            std::shared_ptr<const RowState> state;
        };

        // The name that an IRI is mapped onto. `name` refers either to
        // the IRI itself or to the buffer handed to map(), and `language`
        // refers to the table.
        struct Mapping
        {
            std::string_view language;
            std::string_view name;
            std::size_t      row{no_row}; // the row that applied, or no_row for the IRI language
        };

        // Checks the four parts of a row and compiles its pattern. Throws
        // std::invalid_argument when a row cannot be registered.
        // `recordable` is RowState::recordable.
        static Entry make_entry(NamespaceRow row, bool recordable = true);

        // The table with `entry` added, or put in place of the row
        // sharing the same namespace.
        NamespaceTable with_row(Entry entry) const;

        // The three steps through which an IRI is mapped: the row with the
        // longest namespace that the IRI begins with is chosen; if the
        // local name matches the row's pattern, the name becomes the row's
        // prefix followed by the local name, in the row's language;
        // otherwise, and when no row applies or the resulting name would
        // be empty, the name is the IRI itself in the IRI language. A name
        // that spells a core node is the caller's to refuse
        // (Zelph::map_iri), as the table does not know those spellings.
        // `buffer` holds the name where it had to be composed.
        Mapping map(std::string_view iri, std::string& buffer) const;

        // The index of the row whose namespace is `iri_namespace`, or no_row.
        std::size_t find(std::string_view iri_namespace) const noexcept;

        const std::vector<Entry>& rows() const noexcept
        {
            return _rows;
        }

    private:
        // The index of the row with the longest namespace that `iri`
        // begins with, or no_row.
        std::size_t longest_namespace(std::string_view iri) const noexcept;

        std::vector<Entry> _rows; // in the order of the bytes comprising their namespaces
    };
}
