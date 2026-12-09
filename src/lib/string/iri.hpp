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

#include <array>
#include <cstddef>
#include <string>
#include <string_view>

namespace zelph::string
{
    // The naming language of IRIs: a node that no row in the namespace
    // table maps onto another name is named by its full IRI within
    // this language. The angle brackets keep the name from ever being
    // a language tag, as a language tag names a language of labels.
    inline constexpr std::string_view iri_language = "<iri>";

    // The number of bytes that the scheme at the start of `text` occupies,
    // along with its colon, or 0 if `text` does not begin with such a
    // sequence: a letter, followed by letters, digits, "+", "-", and ".",
    // then ":" (RFC 3986).
    ZELPH_EXPORT std::size_t iri_scheme_length(std::string_view text) noexcept;

    // Whether `text` qualifies as an absolute IRI according to the mapping:
    // it begins with a scheme followed by a colon, is valid UTF-8, and
    // holds none of the characters that Turtle's IRIREF excludes (U+0000 to
    // U+0020 and < > " { } | ^ ` \). This is the test a name in the IRI
    // language must satisfy, so that every such name can be printed within
    // angle brackets and read back.
    ZELPH_EXPORT bool is_absolute_iri(std::string_view text) noexcept;

    // The number of bytes in the IRI written by a script at `at`,
    // inclusive of its two angle brackets, or 0 if no such span begins
    // there: "<", a scheme followed by its colon, any characters except
    // ">" and the blanks that end a compact list (space, tab, carriage
    // return, line feed), and ">". Whether the text enclosed by the
    // brackets forms a valid IRI is not asked here (read_iri_reference):
    // this is the test that the grammar and the scanners preceding it use
    // to agree on the location of an IRI, ensuring that neither reads a
    // bracket, a quote, or the opener of an island within one.
    ZELPH_EXPORT std::size_t iri_span_length(std::string_view text, std::size_t at) noexcept;

    // The IRI that a script writes within angle brackets, derived from
    // the text enclosed by them: the escapes \uXXXX and \UXXXXXXXX are
    // substituted with the characters they name, which is the entirety of
    // what Turtle's IRIREF recognizes regarding escapes. Throws with a
    // message that names the text when it is not a valid absolute IRI,
    // including when an escape names a character that an IRI cannot hold.
    ZELPH_EXPORT std::string read_iri_reference(std::string_view text);

    // A prefix that any script or session can write without
    // declaring it, and the IRI it represents.
    struct PredeclaredPrefix
    {
        std::string_view prefix; // without the colon
        std::string_view iri;
    };

    inline constexpr std::array<PredeclaredPrefix, 4> predeclared_prefixes{{
        {"rdf", "http://www.w3.org/1999/02/22-rdf-syntax-ns#"},
        {"rdfs", "http://www.w3.org/2000/01/rdf-schema#"},
        {"xsd", "http://www.w3.org/2001/XMLSchema#"},
        {"zelph", "https://zelph.org/ns#"},
    }};

    // Whether a predeclared prefix begins with the byte: the test that
    // determines whether a token is examined for one.
    inline constexpr std::array<bool, 256> begins_predeclared_prefix = []
    {
        std::array<bool, 256> begins{};
        for (const PredeclaredPrefix& declared : predeclared_prefixes)
            begins[static_cast<unsigned char>(declared.prefix.front())] = true;
        return begins;
    }();

    // Whether `prefix` (without its colon) is eligible for
    // declaration: Turtle's PN_PREFIX, which is never empty.
    ZELPH_EXPORT bool is_prefix_name(std::string_view prefix) noexcept;

    // Whether `local` may follow a declared prefix in a script: Turtle's
    // PN_LOCAL excluding its backslash escapes, or nothing at all. A percent
    // escape is permitted and remains unchanged, just as in Turtle.
    ZELPH_EXPORT bool is_local_name(std::string_view local) noexcept;

    // The way a node named by `iri` in the IRI language is printed: with
    // "rdf:", "rdfs:" or "xsd:" when the IRI lies in that namespace and
    // the following part reads back as a local name, and enclosed in
    // angle brackets otherwise.
    ZELPH_EXPORT std::string iri_reference(std::string_view iri);
}
