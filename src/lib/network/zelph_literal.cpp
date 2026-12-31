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

#include "zelph.hpp"

#include "string/iri.hpp"
#include "string/turtle_chars.hpp"
#include "zelph_impl.hpp"

#include <stdexcept>
#include <string>
#include <string_view>

using namespace zelph::network;

namespace
{
    // Turtle's LANGTAG minus its "@": letters, followed by any number of
    // groups of letters and digits, each preceded by a hyphen.
    bool is_language_tag(const std::string_view tag) noexcept
    {
        const auto letter = [](const char c)
        { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); };
        const auto digit = [](const char c)
        { return c >= '0' && c <= '9'; };

        std::size_t at = 0;
        while (at < tag.size() && letter(tag[at]))
            ++at;
        if (at == 0) return false;

        while (at < tag.size())
        {
            if (tag[at] != '-') return false;
            const std::size_t group = ++at;
            while (at < tag.size() && (letter(tag[at]) || digit(tag[at])))
                ++at;
            if (at == group) return false;
        }
        return true;
    }

    // A tag in the form in which a value node keeps it: within a tag, only
    // the letters A to Z possess a distinct case.
    std::string lowercase(const std::string_view tag)
    {
        std::string lower(tag);
        for (char& c : lower)
            if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
        return lower;
    }

    // What literal() refuses, upon determining that the lookup found no
    // node: a node that literal() created was created from a content that
    // passed. A load enters the content of a value chunk without these
    // checks, so a node from a file that another program wrote may hold a
    // content that fails them, and a lookup finds it all the same. The tag
    // is the one provided by the caller, in its original casing, which is
    // how a refusal names it.
    void require_literal(const std::string_view lexical, const std::string_view datatype, const std::string_view lang)
    {
        if (!zelph::string::is_absolute_iri(datatype))
            throw std::invalid_argument("The datatype of a literal is an absolute IRI, and \"" + std::string(datatype) + "\" is none: it has to begin with a scheme and a colon, as in "
                                                                                                                         "\"http://www.w3.org/2001/XMLSchema#string\", and cannot hold a blank, a control character or one of < > \" { } | ^ ` \\.");

        const bool tagged = datatype == ValueStore::lang_string;
        if (!lang.empty() && !is_language_tag(lang))
            throw std::invalid_argument("\"" + std::string(lang) + "\" is not a language tag: a tag is letters, followed by any number of groups of letters and digits that each stand behind a hyphen, as in \"de\" or \"en-GB\".");
        if (tagged && lang.empty())
            throw std::invalid_argument("A literal of the datatype <" + std::string(ValueStore::lang_string) + "> is a language-tagged string and needs its tag, as \"Berlin\"@de has one: without a tag it is no RDF term.");
        if (!tagged && !lang.empty())
            throw std::invalid_argument("A literal with the language tag \"" + std::string(lang) + "\" has the datatype <" + std::string(ValueStore::lang_string) + ">, and <" + std::string(datatype)
                                        + "> was given: in RDF only a language-tagged string carries a tag.");

        for (std::size_t at = 0; at < lexical.size();)
        {
            const std::size_t from = at;
            if (zelph::string::turtle::next_code_point(lexical, at) == char32_t{0xFFFFFFFF})
                throw std::invalid_argument("The lexical form of a literal is text in UTF-8, and the " + std::to_string(lexical.size()) + " bytes given are not: byte " + std::to_string(from) + " begins no character.");
        }
    }
}

bool Zelph::is_literal(const Node a)
{
    return Network::is_literal(a);
}

bool Zelph::is_blank_or_literal(const Node a)
{
    return Network::is_blank_or_literal(a);
}

Node Zelph::find_literal(const std::string_view lexical, const std::string_view datatype, const std::string_view lang) const
{
    if (const Node existing = _pImpl->find_literal(lexical, datatype, lowercase(lang))) return existing;
    require_literal(lexical, datatype, lang);
    return 0;
}

Node Zelph::literal(const std::string_view lexical, const std::string_view datatype, const std::string_view lang)
{
    const std::string tag = lowercase(lang);
    if (const Node existing = _pImpl->find_literal(lexical, datatype, tag)) return existing;
    require_literal(lexical, datatype, lang);

    // The node associated with a datatype is the node of its IRI, which
    // comes into existence when a statement, a rule, or iri() names it,
    // and not here: a value node keeps the IRI as text. A datatype has
    // to be an IRI that could get that node, so one that iri() refuses
    // is refused here using identical wording.
    iri_node(datatype, false);

    return _pImpl->literal(lexical, datatype, tag);
}

std::string Zelph::value_node_refusal() const
{
    return _pImpl->value_creation_refusal();
}

std::optional<Zelph::LiteralParts> Zelph::literal_parts(const Node node) const
{
    ValueStore::Parts parts;
    if (!_pImpl->literal_parts(node, parts)) return std::nullopt;
    return LiteralParts{std::move(parts.lexical), std::move(parts.datatype), std::move(parts.tag)};
}

std::size_t Zelph::literal_count() const
{
    return _pImpl->literal_count();
}
