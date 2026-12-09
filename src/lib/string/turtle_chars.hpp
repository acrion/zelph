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

#include <cstddef>
#include <string_view>
#include <utility>

namespace zelph::string::turtle
{
    // The code point starting at `at`, which is shifted past it, or 0xFFFFFFFF
    // if the bytes do not constitute the UTF-8 form of one.
    inline char32_t next_code_point(const std::string_view text, std::size_t& at)
    {
        constexpr char32_t invalid = 0xFFFFFFFF;

        const auto byte = [&](const std::size_t i)
        { return static_cast<unsigned char>(text[i]); };

        const unsigned char lead = byte(at);
        if (lead < 0x80)
        {
            ++at;
            return lead;
        }

        const std::size_t length = lead >= 0xF0 ? 4 : lead >= 0xE0 ? 3
                                                : lead >= 0xC0     ? 2
                                                                   : 0;
        if (length == 0 || lead > 0xF4 || at + length > text.size()) return invalid;

        char32_t code = lead & (0xFF >> (length + 1));
        for (std::size_t i = 1; i < length; ++i)
        {
            if ((byte(at + i) & 0xC0) != 0x80) return invalid;
            code = (code << 6) | (byte(at + i) & 0x3F);
        }

        static constexpr char32_t smallest[] = {0, 0, 0x80, 0x800, 0x10000};
        if (code < smallest[length] || code > 0x10FFFF || (code >= 0xD800 && code <= 0xDFFF)) return invalid;

        at += length;
        return code;
    }

    // Turtle's productions PN_CHARS_U and PN_CHARS.
    inline bool is_pn_chars_u(const char32_t c)
    {
        static constexpr std::pair<char32_t, char32_t> ranges[] = {
            {'A', 'Z'}, {'_', '_'}, {'a', 'z'}, {0x00C0, 0x00D6}, {0x00D8, 0x00F6}, {0x00F8, 0x02FF}, {0x0370, 0x037D}, {0x037F, 0x1FFF}, {0x200C, 0x200D}, {0x2070, 0x218F}, {0x2C00, 0x2FEF}, {0x3001, 0xD7FF}, {0xF900, 0xFDCF}, {0xFDF0, 0xFFFD}, {0x10000, 0xEFFFF}};
        for (const auto& [first, last] : ranges)
            if (c >= first && c <= last) return true;
        return false;
    }

    inline bool is_pn_chars(const char32_t c)
    {
        return is_pn_chars_u(c) || c == '-' || (c >= '0' && c <= '9') || c == 0x00B7 || (c >= 0x0300 && c <= 0x036F) || (c >= 0x203F && c <= 0x2040);
    }
}
