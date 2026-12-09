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

#include "namespace_table.hpp"

#include "string/iri.hpp"

#include <algorithm>
#include <bitset>
#include <map>
#include <stdexcept>
#include <utility>

using namespace zelph::network;

namespace
{
    constexpr std::size_t alphabet = 128;

    using CharSet = std::bitset<alphabet>;

    // The automaton into which a pattern is initially read: every state
    // features at most one transition that consumes a character from
    // `on`, and at most two that consume nothing.
    struct Nfa
    {
        struct State
        {
            CharSet on;
            int     next{-1};
            int     free_a{-1};
            int     free_b{-1};
        };

        std::vector<State> states;

        int add()
        {
            states.emplace_back();
            return static_cast<int>(states.size()) - 1;
        }

        void link(const int from, const int to)
        {
            State& state                                     = states[static_cast<std::size_t>(from)];
            (state.free_a < 0 ? state.free_a : state.free_b) = to;
        }
    };

    // A part of the automaton featuring a single entry state and a
    // single exit state, through which it is left and which possesses
    // no transition of its own yet.
    struct Fragment
    {
        int start;
        int accept;
    };

    // Whether a character may appear within an IRI at all (as in
    // Turtle's IRIREF, restricted to ASCII). A pattern never needs any
    // other character, because no local name holds one.
    bool can_occur(const char c)
    {
        if (c < 0x21 || c > 0x7E) return false;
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

    class Compiler
    {
    public:
        explicit Compiler(const std::string_view pattern) : _pattern(pattern) {}

        Nfa      nfa;
        Fragment compile()
        {
            const Fragment whole = alternation();
            if (_at < _pattern.size()) refuse(_at, "this \")\" closes no group");
            return whole;
        }

    private:
        [[noreturn]] void refuse(const std::size_t at, const std::string& why) const
        {
            throw std::invalid_argument("\"" + std::string(_pattern) + "\" is not a pattern for local names: at character " + std::to_string(at + 1) + ", " + why
                                        + ". A pattern knows single characters, classes such as [A-Za-z0-9_-], the repetitions *, + and ?, groups in parentheses and the alternative |.");
        }

        bool more() const
        {
            return _at < _pattern.size();
        }

        static std::string shown(const char c)
        {
            if (c >= 0x21 && c <= 0x7E) return std::string("\"") + c + "\"";
            static constexpr char digits[] = "0123456789ABCDEF";
            const auto            byte     = static_cast<unsigned char>(c);
            return std::string("the byte 0x") + digits[byte >> 4] + digits[byte & 0xF];
        }

        Fragment alternation()
        {
            Fragment result = sequence();
            while (more() && _pattern[_at] == '|')
            {
                ++_at;
                const Fragment other  = sequence();
                const int      start  = nfa.add();
                const int      accept = nfa.add();
                nfa.link(start, result.start);
                nfa.link(start, other.start);
                nfa.link(result.accept, accept);
                nfa.link(other.accept, accept);
                result = {start, accept};
            }
            return result;
        }

        Fragment sequence()
        {
            const int start  = nfa.add();
            Fragment  result = {start, start};
            while (more() && _pattern[_at] != '|' && _pattern[_at] != ')')
            {
                const Fragment item = repeated(atom());
                nfa.link(result.accept, item.start);
                result.accept = item.accept;
            }
            return result;
        }

        Fragment repeated(const Fragment item)
        {
            if (!more()) return item;

            const char mark = _pattern[_at];
            if (mark != '*' && mark != '+' && mark != '?') return item;
            ++_at;
            if (more() && (_pattern[_at] == '*' || _pattern[_at] == '+' || _pattern[_at] == '?'))
                refuse(_at, "a second repetition follows the first one, and a repetition applies to one character, class or group");

            const int start  = nfa.add();
            const int accept = nfa.add();
            nfa.link(start, item.start);
            nfa.link(item.accept, accept);
            if (mark != '+') nfa.link(start, accept);
            if (mark != '?') nfa.link(item.accept, item.start);
            return {start, accept};
        }

        Fragment atom()
        {
            const std::size_t at = _at;
            const char        c  = _pattern[_at];

            if (c == '(')
            {
                ++_at;
                const Fragment group = alternation();
                if (!more()) refuse(at, "this \"(\" is never closed");
                ++_at;
                return group;
            }

            CharSet set;
            if (c == '[')
            {
                set = char_class();
            }
            else
            {
                if (c == '*' || c == '+' || c == '?') refuse(at, shown(c) + " repeats what stands before it, and nothing does");
                if (c == ']') refuse(at, "this \"]\" closes no class");
                if (c == '.' || c == '$') refuse(at, shown(c) + " is no operator of this notation; write [" + std::string(1, c) + "] for the character itself");
                if (!can_occur(c)) refuse(at, shown(c) + " cannot stand in a local name");
                set.set(static_cast<std::size_t>(c));
                ++_at;
            }

            const int start                                  = nfa.add();
            const int accept                                 = nfa.add();
            nfa.states[static_cast<std::size_t>(start)].on   = set;
            nfa.states[static_cast<std::size_t>(start)].next = accept;
            return {start, accept};
        }

        CharSet char_class()
        {
            const std::size_t open = _at;
            ++_at;

            const auto member = [&](const std::size_t at)
            {
                const char c = _pattern[at];
                if (!can_occur(c)) refuse(at, shown(c) + " cannot stand in a local name");
                return c;
            };

            CharSet set;
            bool    first = true;
            for (;;)
            {
                if (!more()) refuse(open, "this \"[\" is never closed");
                if (_pattern[_at] == ']')
                {
                    if (first) refuse(open, "the class is empty");
                    ++_at;
                    return set;
                }

                const bool last = _at + 1 < _pattern.size() && _pattern[_at + 1] == ']';
                if (_pattern[_at] == '-' && !first && !last)
                {
                    if (_at + 1 == _pattern.size()) refuse(open, "this \"[\" is never closed");
                    refuse(_at, "a \"-\" inside a class stands first, last, or between the two ends of a range");
                }

                const char from = member(_at);
                if (_at + 2 < _pattern.size() && _pattern[_at + 1] == '-' && _pattern[_at + 2] != ']')
                {
                    const char to = member(_at + 2);
                    if (to < from) refuse(_at, "the range " + std::string(1, from) + "-" + std::string(1, to) + " ends before it begins");
                    for (char c = from;; ++c)
                    {
                        set.set(static_cast<std::size_t>(c));
                        if (c == to) break;
                    }
                    _at += 3;
                }
                else
                {
                    set.set(static_cast<std::size_t>(from));
                    ++_at;
                }
                first = false;
            }
        }

        std::string_view _pattern;
        std::size_t      _at{0};
    };

    using StateSet = std::vector<int>;

    // Expands `set` to include every state reachable from it without consuming
    // a character, and leaves it sorted.
    void close(const Nfa& nfa, StateSet& set)
    {
        std::vector<char> seen(nfa.states.size(), 0);
        StateSet          open = set;
        for (const int state : set)
            seen[static_cast<std::size_t>(state)] = 1;

        while (!open.empty())
        {
            const Nfa::State& state = nfa.states[static_cast<std::size_t>(open.back())];
            open.pop_back();
            for (const int next : {state.free_a, state.free_b})
            {
                if (next < 0 || seen[static_cast<std::size_t>(next)]) continue;
                seen[static_cast<std::size_t>(next)] = 1;
                set.push_back(next);
                open.push_back(next);
            }
        }
        std::sort(set.begin(), set.end());
    }
}

LocalNamePattern::LocalNamePattern(const std::string_view pattern)
{
    if (pattern.size() > max_length)
    {
        // Named by its beginning, which tells a module containing numerous
        // rows which of them it is: the whole of it would bury the
        // message. The beginning ends before a character, not within the
        // bytes of one.
        std::size_t shown = 60;
        while (shown > 0 && (static_cast<unsigned char>(pattern[shown]) & 0xC0) == 0x80)
            --shown;
        throw std::invalid_argument("The pattern that begins with \"" + std::string(pattern.substr(0, shown)) + "\" is too long for local names: a pattern holds at most "
                                    + std::to_string(max_length) + " characters, and this one holds " + std::to_string(pattern.size()) + ".");
    }

    Compiler       compiler(pattern);
    const Fragment whole = compiler.compile();
    const Nfa&     nfa   = compiler.nfa;

    // The subset construction: a state within the table corresponds to a
    // set of states from the automaton above. State 0 is the empty set,
    // which accepts nothing and to which every character leads back.
    std::vector<StateSet>             sets;
    std::map<StateSet, std::uint16_t> index;
    const auto                        state_of = [&](StateSet&& set) -> std::uint16_t
    {
        if (set.empty()) return 0;
        close(nfa, set);

        const auto found = index.find(set);
        if (found != index.end()) return found->second;

        if (sets.size() >= max_states)
            throw std::invalid_argument("\"" + std::string(pattern) + "\" is too involved a pattern for local names: its table would need more than " + std::to_string(max_states) + " states.");

        const auto id = static_cast<std::uint16_t>(sets.size());
        index.emplace(set, id);
        sets.push_back(std::move(set));
        return id;
    };

    sets.emplace_back();
    state_of(StateSet{whole.start});

    for (std::size_t current = 1; current < sets.size(); ++current)
    {
        _next.resize((current + 1) * alphabet, 0);

        CharSet consumed;
        for (const int state : sets[current])
            if (nfa.states[static_cast<std::size_t>(state)].next >= 0) consumed |= nfa.states[static_cast<std::size_t>(state)].on;

        for (std::size_t c = 0; c < alphabet; ++c)
        {
            if (!consumed.test(c)) continue;

            StateSet target;
            for (const int state : sets[current])
            {
                const Nfa::State& from = nfa.states[static_cast<std::size_t>(state)];
                if (from.next >= 0 && from.on.test(c)) target.push_back(from.next);
            }
            std::sort(target.begin(), target.end());
            target.erase(std::unique(target.begin(), target.end()), target.end());

            // state_of may grow `sets`, hence its outcome is stored only
            // once the call has returned.
            const std::uint16_t next      = state_of(std::move(target));
            _next[current * alphabet + c] = next;
        }
    }
    _next.resize(sets.size() * alphabet, 0);

    _accepting.resize(sets.size(), 0);
    for (std::size_t state = 1; state < sets.size(); ++state)
        _accepting[state] = std::binary_search(sets[state].begin(), sets[state].end(), whole.accept) ? 1 : 0;
}

bool LocalNamePattern::matches(const std::string_view local_name) const noexcept
{
    std::size_t state = 1;
    for (const char c : local_name)
    {
        const auto byte = static_cast<unsigned char>(c);
        if (byte >= alphabet) return false;
        state = _next[state * alphabet + byte];
        if (state == 0) return false;
    }
    return _accepting[state] != 0;
}

bool LocalNamePattern::matches_beginning(const std::string_view beginning) const noexcept
{
    std::size_t state = 1;
    for (const char c : beginning)
    {
        const auto byte = static_cast<unsigned char>(c);
        if (byte >= alphabet) return false;
        state = _next[state * alphabet + byte];
        if (state == 0) return false;
    }
    return true;
}

NamespaceTable::Entry NamespaceTable::make_entry(NamespaceRow row, const bool recordable)
{
    const auto no_zero_byte = [](const std::string& part, const char* what)
    {
        if (part.find('\0') != std::string::npos) throw std::invalid_argument(std::string("The ") + what + " of a row of the namespace table cannot hold a zero byte.");
    };
    no_zero_byte(row.language, "language");
    no_zero_byte(row.name_prefix, "name prefix");

    if (!string::is_absolute_iri(row.iri_namespace))
        throw std::invalid_argument("\"" + row.iri_namespace + "\" is not a namespace: a row of the namespace table is registered for the beginning of an absolute IRI, which starts with a scheme and a colon, as in \"http://example.org/\".");
    if (row.language.empty()) throw std::invalid_argument("A row of the namespace table needs the naming language in which it forms its names.");
    if (row.language == string::iri_language)
        throw std::invalid_argument("A row of the namespace table cannot form its names in \"" + std::string(string::iri_language) + "\": that language names a node by its full IRI, which is what an IRI without a row gets.");

    Entry entry;
    entry.state = std::make_shared<const RowState>(row.pattern, recordable);
    entry.row   = std::move(row);
    return entry;
}

NamespaceTable NamespaceTable::with_row(Entry entry) const
{
    NamespaceTable result = *this;

    const auto at = std::lower_bound(result._rows.begin(), result._rows.end(), entry.row.iri_namespace, [](const Entry& existing, const std::string& iri_namespace)
                                     { return existing.row.iri_namespace < iri_namespace; });
    if (at != result._rows.end() && at->row.iri_namespace == entry.row.iri_namespace)
        *at = std::move(entry);
    else
        result._rows.insert(at, std::move(entry));
    return result;
}

std::size_t NamespaceTable::find(const std::string_view iri_namespace) const noexcept
{
    const auto at = std::lower_bound(_rows.begin(), _rows.end(), iri_namespace, [](const Entry& existing, const std::string_view wanted)
                                     { return std::string_view(existing.row.iri_namespace) < wanted; });
    if (at == _rows.end() || at->row.iri_namespace != iri_namespace) return no_row;
    return static_cast<std::size_t>(at - _rows.begin());
}

// The namespaces that an IRI begins with are prefixes of one another,
// meaning the longest among them also comes last in the order of the bytes.
// Among all rows, the last one that does not come after the IRI is
// therefore the row sought whenever it is a prefix of the IRI. When it is
// not, it differs from the IRI at some position, and no namespace that the
// IRI begins with extends past that position: such a namespace would come
// after this row yet not after the IRI. The search then repeats with the
// IRI cut at that position, which is shorter each time.
std::size_t NamespaceTable::longest_namespace(const std::string_view iri) const noexcept
{
    std::string_view key = iri;
    for (;;)
    {
        const auto after = std::upper_bound(_rows.begin(), _rows.end(), key, [](const std::string_view wanted, const Entry& existing)
                                            { return wanted < std::string_view(existing.row.iri_namespace); });
        if (after == _rows.begin()) return no_row;

        const std::string_view candidate = (after - 1)->row.iri_namespace;
        if (iri.starts_with(candidate)) return static_cast<std::size_t>(after - 1 - _rows.begin());

        std::size_t common = 0;
        while (common < candidate.size() && common < key.size() && candidate[common] == key[common])
            ++common;
        key = key.substr(0, common);
    }
}

NamespaceTable::Mapping NamespaceTable::map(const std::string_view iri, std::string& buffer) const
{
    const std::size_t index = longest_namespace(iri);
    if (index != no_row)
    {
        const Entry&           entry = _rows[index];
        const std::string_view local = iri.substr(entry.row.iri_namespace.size());
        if (entry.state->compiled.matches(local))
        {
            std::string_view name = local;
            if (!entry.row.name_prefix.empty())
            {
                buffer = entry.row.name_prefix;
                buffer += local;
                name = buffer;
            }
            if (!name.empty()) return {entry.row.language, name, index};
        }
    }
    return {string::iri_language, iri, no_row};
}
