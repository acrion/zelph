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

#include "iri.hpp"

#include "string/string_utils.hpp"
#include "string/turtle_chars.hpp"

#include <stdexcept>

using namespace zelph::string;

namespace
{
    constexpr char32_t invalid_code_point = 0xFFFFFFFF;

    bool is_letter(const char c)
    {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
    }

    bool is_digit(const char c)
    {
        return c >= '0' && c <= '9';
    }

    int hex_value(const char c)
    {
        return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10
                                          : c >= 'A' && c <= 'F'     ? c - 'A' + 10
                                                                     : -1;
    }

    // Whether Turtle's IRIREF admits the character without escaping.
    bool is_iri_character(const char32_t c)
    {
        if (c <= 0x20) return false;
        switch (c)
        {
        case '<':
        case '>':
        case '"':
        case '{':
        case '}':
        case '|':
        case '^':
        case '`':
        case '\\':
            return false;
        default:
            return true;
        }
    }

    void append_utf8(std::string& out, const char32_t c)
    {
        if (c < 0x80)
        {
            out += static_cast<char>(c);
        }
        else if (c < 0x800)
        {
            out += static_cast<char>(0xC0 | (c >> 6));
            out += static_cast<char>(0x80 | (c & 0x3F));
        }
        else if (c < 0x10000)
        {
            out += static_cast<char>(0xE0 | (c >> 12));
            out += static_cast<char>(0x80 | ((c >> 6) & 0x3F));
            out += static_cast<char>(0x80 | (c & 0x3F));
        }
        else
        {
            out += static_cast<char>(0xF0 | (c >> 18));
            out += static_cast<char>(0x80 | ((c >> 12) & 0x3F));
            out += static_cast<char>(0x80 | ((c >> 6) & 0x3F));
            out += static_cast<char>(0x80 | (c & 0x3F));
        }
    }

    // How a character is named in a message: the character itself
    // enclosed in quotes when visible, and by its code point otherwise.
    std::string character_name(const char32_t c)
    {
        if (c > 0x20 && c < 0x7F) return std::string("\"") + static_cast<char>(c) + "\"";

        static constexpr char digits[] = "0123456789ABCDEF";
        std::string           text;
        for (int shift = c > 0xFFFF ? 20 : 12; shift >= 0; shift -= 4)
            text += digits[(c >> shift) & 0xF];
        return "U+" + text;
    }

    // The two path markers that may follow a predicate, U+207A and U+2217.
    bool ends_with_path_marker(const std::string_view text)
    {
        return text.ends_with("\xE2\x81\xBA") || text.ends_with("\xE2\x88\x97");
    }
}

std::size_t zelph::string::iri_scheme_length(const std::string_view text) noexcept
{
    if (text.empty() || !is_letter(text[0])) return 0;

    for (std::size_t i = 1; i < text.size(); ++i)
    {
        const char c = text[i];
        if (c == ':') return i + 1;
        if (!is_letter(c) && !is_digit(c) && c != '+' && c != '-' && c != '.') return 0;
    }
    return 0;
}

bool zelph::string::is_absolute_iri(const std::string_view text) noexcept
{
    std::size_t at = iri_scheme_length(text);
    if (at == 0) return false;

    while (at < text.size())
    {
        const char32_t c = turtle::next_code_point(text, at);
        if (c == invalid_code_point || !is_iri_character(c)) return false;
    }
    return true;
}

std::size_t zelph::string::iri_span_length(const std::string_view text, const std::size_t at) noexcept
{
    if (at >= text.size() || text[at] != '<') return 0;

    const std::size_t scheme = iri_scheme_length(text.substr(at + 1));
    if (scheme == 0) return 0;

    for (std::size_t i = at + 1 + scheme; i < text.size(); ++i)
    {
        const char c = text[i];
        if (c == '>') return i + 1 - at;
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') return 0;
    }
    return 0;
}

std::string zelph::string::read_iri_reference(const std::string_view text)
{
    const auto refuse = [&](const std::string& why) -> std::runtime_error
    {
        return std::runtime_error("\"<" + std::string(text) + ">\" is not an IRI: " + why
                                  + " Between angle brackets, a text without a blank that begins with a scheme and a colon is an IRI, as in \"<http://example.org/a>\".");
    };

    if (iri_scheme_length(text) == 0) throw refuse("it does not begin with a scheme and a colon.");

    std::string iri;
    iri.reserve(text.size());

    std::size_t at = 0;
    while (at < text.size())
    {
        char32_t c = 0;
        if (text[at] == '\\')
        {
            const std::size_t digits = at + 1 < text.size() && text[at + 1] == 'u' ? 4 : at + 1 < text.size() && text[at + 1] == 'U' ? 8
                                                                                                                                     : 0;
            if (digits == 0) throw refuse(R"(the only escapes of an IRI are "\u" with four and "\U" with eight hexadecimal digits.)");
            if (at + 2 + digits > text.size()) throw refuse("the escape \"" + std::string(text.substr(at)) + "\" lacks hexadecimal digits.");

            for (std::size_t i = 0; i < digits; ++i)
            {
                const int value = hex_value(text[at + 2 + i]);
                if (value < 0) throw refuse("the escape \"" + std::string(text.substr(at, 2 + digits)) + "\" holds a character that is no hexadecimal digit.");
                c = (c << 4) | static_cast<char32_t>(value);
            }
            if (c > 0x10FFFF || (c >= 0xD800 && c <= 0xDFFF))
                throw refuse("the escape \"" + std::string(text.substr(at, 2 + digits)) + "\" names no character.");
            if (!is_iri_character(c))
                throw refuse("the escape \"" + std::string(text.substr(at, 2 + digits)) + "\" names " + character_name(c) + ", which cannot stand in an IRI.");
            at += 2 + digits;
        }
        else
        {
            c = turtle::next_code_point(text, at);
            if (c == invalid_code_point) throw refuse("it is not valid UTF-8.");
            if (!is_iri_character(c)) throw refuse(character_name(c) + " cannot stand in an IRI.");
        }
        append_utf8(iri, c);
    }

    // An escape cannot have completed the scheme, which was read from the
    // text as written, so the outcome is absolute whenever each character
    // passed.
    return iri;
}

bool zelph::string::is_prefix_name(const std::string_view prefix) noexcept
{
    if (prefix.empty()) return false;

    std::size_t at = 0;
    char32_t    c  = turtle::next_code_point(prefix, at);
    if (c == invalid_code_point || c == '_' || !turtle::is_pn_chars_u(c)) return false;

    while (at < prefix.size())
    {
        c = turtle::next_code_point(prefix, at);
        if (c == invalid_code_point || !(turtle::is_pn_chars(c) || c == '.')) return false;
    }
    return c != '.';
}

bool zelph::string::is_local_name(const std::string_view local) noexcept
{
    bool first    = true;
    bool last_dot = false;

    std::size_t at = 0;
    while (at < local.size())
    {
        if (local[at] == '%')
        {
            if (at + 2 >= local.size() || hex_value(local[at + 1]) < 0 || hex_value(local[at + 2]) < 0) return false;
            at += 3;
            last_dot = false;
        }
        else
        {
            const char32_t c = turtle::next_code_point(local, at);
            if (c == invalid_code_point) return false;

            const bool digit = c >= '0' && c <= '9';
            if (first ? !(turtle::is_pn_chars_u(c) || c == ':' || digit) : !(turtle::is_pn_chars(c) || c == ':' || c == '.')) return false;
            last_dot = c == '.';
        }
        first = false;
    }
    return !last_dot;
}

std::string zelph::string::iri_reference(const std::string_view iri)
{
    for (const PredeclaredPrefix& declared : predeclared_prefixes)
    {
        // The engine's own prefix never represents a name in the IRI
        // language. No such name is created within the engine's
        // namespace, and one that a loaded network holds is printed
        // between angle brackets.
        if (declared.prefix == "zelph" || !iri.starts_with(declared.iri)) continue;

        const std::string_view local = iri.substr(declared.iri.size());
        if (local.empty() || !is_local_name(local) || ends_with_path_marker(local)) break;

        std::string token = std::string(declared.prefix) + ":" + std::string(local);
        if (prints_bare(token)) return token;
        break;
    }

    // A guillemet marks a name within a line that is being rendered, and
    // the step that removes such marks would also remove one from an IRI.
    // It is written as its escape sequence, which read_iri_reference
    // turns back into the character, just as the lexical form of a
    // literal writes it (literal_reference). Wherever the two bytes of a
    // guillemet's code point stand in UTF-8, they are that guillemet.
    std::string text = "<";
    text.reserve(iri.size() + 2);
    for (std::size_t at = 0; at < iri.size(); ++at)
    {
        const bool guillemet = iri[at] == '\xC2' && at + 1 < iri.size() && (iri[at + 1] == '\xAB' || iri[at + 1] == '\xBB');
        if (!guillemet)
        {
            text += iri[at];
            continue;
        }
        text += iri[++at] == '\xAB' ? "\\u00AB" : "\\u00BB";
    }
    text += '>';
    return text;
}
