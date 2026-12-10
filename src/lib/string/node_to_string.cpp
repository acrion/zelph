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

#include "node_to_string.hpp"

#include "network/container_reading.hpp"
#include "network/fact_structure.hpp"
#include "network/rule_identity.hpp"
#include "network/zelph.hpp"
#include "string/iri.hpp"
#include "string/string_utils.hpp"
#include "string/turtle_chars.hpp"

#include <atomic>
#include <cstddef>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

// #define DEBUG_FORMAT_FACT

namespace zelph::string
{
    int                  format_fact_level = 0;
    std::recursive_mutex mtx;

    namespace
    {
        thread_local int premise_renderings = 0;
    }

    PremiseRendering::PremiseRendering()
    {
        ++premise_renderings;
    }

    PremiseRendering::~PremiseRendering()
    {
        --premise_renderings;
    }
}

using namespace zelph::string;

bool zelph::string::is_var(std::string token)
{
    // Legacy helper, might still be useful outside of PEG context
    static const std::string variable_names("ABCDEFGHIJKLMNOPQRSTUVWXYZ_");
    if (token.empty()) return false;
    if (token.size() == 1) return variable_names.find(*token.begin()) != std::string::npos;
    return *token.begin() == '_' && !is_blank_token(token);
}

bool zelph::string::is_blank_token(const std::string_view token)
{
    return token.size() >= 2 && token[0] == '_' && token[1] == ':';
}

using zelph::string::turtle::is_pn_chars;
using zelph::string::turtle::is_pn_chars_u;
using zelph::string::turtle::next_code_point;

bool zelph::string::is_blank_label(const std::string_view label)
{
    if (label.empty()) return false;

    std::size_t at    = 0;
    char32_t    c     = next_code_point(label, at);
    bool        first = true;
    for (;;)
    {
        const bool digit = c >= '0' && c <= '9';
        if (first ? !(is_pn_chars_u(c) || digit) : !(is_pn_chars(c) || c == '.')) return false;
        if (at == label.size()) return c != '.';
        c     = next_code_point(label, at);
        first = false;
    }
}

std::string zelph::string::blank_reference(const network::Node id)
{
    static constexpr char digits[] = "0123456789abcdef";

    std::string text = "_:@";
    for (int shift = 60; shift >= 0; shift -= 4)
        text += digits[(id >> shift) & 0xF];
    return text;
}

zelph::network::Node zelph::string::blank_id_of_digits(const std::string_view digits)
{
    if (digits.size() != 16) return 0;

    network::Node id = 0;
    for (const char c : digits)
    {
        const int value = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10
                                                     : c >= 'A' && c <= 'F'     ? c - 'A' + 10
                                                                                : -1;
        if (value < 0) return 0;
        id = (id << 4) | static_cast<network::Node>(value);
    }
    return network::Zelph::is_blank(id) ? id : 0;
}

std::string zelph::string::literal_reference(const std::string_view lexical, const std::string_view datatype, const std::string_view lang)
{
    static constexpr char digits[] = "0123456789ABCDEF";

    std::string text = "\"";
    text.reserve(lexical.size() + datatype.size() + lang.size() + 6);
    for (std::size_t at = 0; at < lexical.size();)
    {
        const std::size_t from = at;
        const char32_t    c    = turtle::next_code_point(lexical, at);
        if (c == char32_t{0xFFFFFFFF})
        {
            // No stored lexical form holds such a byte (Zelph::literal).
            text += lexical[from];
            at = from + 1;
            continue;
        }

        switch (c)
        {
        case U'\\':
            text += "\\\\";
            break;
        case U'"':
            text += "\\\"";
            break;
        case U'\n':
            text += "\\n";
            break;
        case U'\r':
            text += "\\r";
            break;
        case U'\t':
            text += "\\t";
            break;
        default:
            if (c < 0x20 || (c >= 0x7F && c <= 0x9F) || c == 0xAB || c == 0xBB)
            {
                text += "\\u00";
                text += digits[(c >> 4) & 0xF];
                text += digits[c & 0xF];
            }
            else
            {
                text.append(lexical, from, at - from);
            }
        }
    }
    text += '"';

    if (!lang.empty())
    {
        // In lowercase, as a value node keeps its tag: a caller that names
        // a literal the graph does not hold gives the tag as it got it.
        text += '@';
        for (const char c : lang)
            text += c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
    }
    else
    {
        text += "^^";
        text += iri_reference(datatype);
    }
    return text;
}

std::string zelph::string::textless_literal_reference()
{
    return "\"??\"^^??";
}

std::optional<LiteralReference> zelph::string::read_literal_reference(const std::string_view text, const std::size_t at)
{
    if (at >= text.size() || text[at] != '"') return std::nullopt;
    const std::size_t close = closing_quote(text, at);
    if (close == std::string_view::npos) return std::nullopt;

    LiteralReference literal;
    for (std::size_t i = at + 1; i < close; ++i)
    {
        if (text[i] != '\\')
        {
            literal.lexical += text[i];
            continue;
        }

        // closing_quote has processed every backslash along with the byte
        // that follows it.
        switch (text[++i])
        {
        case 'n':
            literal.lexical += '\n';
            break;
        case 'r':
            literal.lexical += '\r';
            break;
        case 't':
            literal.lexical += '\t';
            break;
        case '\\':
        case '"':
            literal.lexical += text[i];
            break;
        case 'u':
        {
            if (close - i <= 4) return std::nullopt;
            char32_t code = 0;
            for (std::size_t digit = 1; digit <= 4; ++digit)
            {
                const char c     = text[i + digit];
                const int  value = c >= '0' && c <= '9' ? c - '0' : c >= 'A' && c <= 'F' ? c - 'A' + 10
                                                              : c >= 'a' && c <= 'f'     ? c - 'a' + 10
                                                                                         : -1;
                if (value < 0) return std::nullopt;
                code = (code << 4) | static_cast<char32_t>(value);
            }
            if (code >= 0xD800 && code <= 0xDFFF) return std::nullopt;
            utf8::append(literal.lexical, code);
            i += 4;
            break;
        }
        default:
            return std::nullopt;
        }
    }

    std::size_t end = close + 1;
    if (end < text.size() && text[end] == '@')
    {
        const std::size_t tag = ++end;
        while (end < text.size() && ((text[end] >= 'a' && text[end] <= 'z') || (text[end] >= 'A' && text[end] <= 'Z') || (text[end] >= '0' && text[end] <= '9') || text[end] == '-'))
            ++end;
        if (end == tag) return std::nullopt;
        literal.lang     = text.substr(tag, end - tag);
        literal.datatype = "http://www.w3.org/1999/02/22-rdf-syntax-ns#langString";
    }
    else if (text.substr(end, 2) == "^^")
    {
        end += 2;
        if (end < text.size() && text[end] == '<')
        {
            const std::size_t bracket = text.find('>', end);
            if (bracket == std::string_view::npos) return std::nullopt;

            // Within the brackets, an IRI stands as iri_reference writes
            // it, with an escape for every guillemet it holds.
            try
            {
                literal.datatype = read_iri_reference(text.substr(end + 1, bracket - end - 1));
            }
            catch (const std::runtime_error&)
            {
                return std::nullopt;
            }
            end = bracket + 1;
        }
        else
        {
            // A prefixed name, which iri_reference outputs solely when it
            // prints bare: it terminates just before the first character
            // that ends a bare name.
            const std::size_t name = end;
            while (end < text.size() && static_cast<unsigned char>(text[end]) > ' ' && std::string_view("<>(){}*,\"").find(text[end]) == std::string_view::npos)
                ++end;

            const std::string_view token = text.substr(name, end - name);
            const std::size_t      colon = token.find(':');
            for (const PredeclaredPrefix& declared : predeclared_prefixes)
                if (colon != std::string_view::npos && token.substr(0, colon) == declared.prefix && declared.prefix != "zelph")
                {
                    literal.datatype = declared.iri;
                    literal.datatype += token.substr(colon + 1);
                }
        }
        if (!is_absolute_iri(literal.datatype)) return std::nullopt;
    }
    else
    {
        return std::nullopt;
    }

    literal.length = end - at;
    return literal;
}

BlankToken zelph::string::read_blank_token(const std::string_view token)
{
    const std::string quoted = "\"" + std::string(token) + "\"";
    if (!is_blank_token(token)) throw std::runtime_error(quoted + " is not a blank node: a blank node begins with \"_:\".");

    const std::string_view rest = token.substr(2);
    BlankToken             result;

    if (!rest.empty() && rest.front() == '@')
    {
        result.reference = true;
        result.id        = blank_id_of_digits(rest.substr(1));
        if (result.id == 0)
            throw std::runtime_error(quoted + " does not refer to a blank node: \"_:@\" is followed by the sixteen hexadecimal digits of a blank node's id, "
                                              "as zelph prints it, for example \"_:@06c41f6e9a3b7d15\".");
        return result;
    }

    if (rest.empty()) throw std::runtime_error(quoted + " is not a blank node: a label has to follow the \"_:\", as in \"_:b0\".");

    if (!is_blank_label(rest))
        throw std::runtime_error(quoted + " is not a blank node: the label behind \"_:\" has to be one that Turtle accepts. It begins with a letter, a digit "
                                          "or \"_\", continues with letters, digits, \"_\", \"-\" and \".\", and does not end with \".\".");

    result.label = std::string(rest);
    return result;
}

// The self-fact sugar ":pred subject" is only used where it reads back
// as the fact it renders, and that is a property of the PREDICATE's
// name. Two conditions, each for its own reason:
//
//   - the sugar's own rule captures the predicate as `(some :symchars)`,
//     so a name carrying a reserved character ends it early -- and that
//     rules out the bare atoms `>` or `=>`, which needs_quotes exempts;
//   - the name has to print BARE, since there is no way to quote it
//     inside the sugar. That is exactly !needs_quotes, so the sugar
//     follows the quoting rules instead of restating them: a predicate
//     named "&12" or "≈net" keeps the verbose form.
//
// Whether a predicate is suppressed by a module is graph state and stays
// with the caller.
bool zelph::string::selffact_sugar_safe(const std::string& name)
{
    if (name.empty() || is_var(name)) return false;

    for (const char ch : name)
    {
        const unsigned char c = static_cast<unsigned char>(ch);
        if (c <= ' ') return false; // whitespace and ASCII control characters
        switch (c)
        {
        case '<':
        case '>':
        case '(':
        case ')':
        case '{':
        case '}':
        case '*':
        case ',':
        case '"':
            return false; // PEG-reserved structure characters
        default:
            break;
        }
    }

    // The two reserved characters beyond ASCII, matched whole: testing their
    // common lead byte C2 refused `°` and `µ` as well.
    if (name.find("¬") != std::string::npos || name.find("\xC2\xA0") != std::string::npos) return false;

    return prints_bare(name);
}

bool zelph::string::is_inside_node_to_wstring()
{
    return format_fact_level > 0;
}

namespace zelph::string
{
    namespace
    {
        std::atomic<network::Node> _last_node_to_string_node{};
    }

    network::Node last_node_to_string_node()
    {
        return _last_node_to_string_node.load(std::memory_order_relaxed);
    }

    void reset_last_node()
    {
        _last_node_to_string_node.store(network::Node{}, std::memory_order_relaxed);
    }

    void set_last_node(const network::Node node)
    {
        _last_node_to_string_node.store(node, std::memory_order_relaxed);
    }
}

namespace
{
    // Mark the NAME of a node as a leaf, so that quoting and the derivation
    // export can tell it from the structure around it -- unless the node is
    // a VARIABLE, whose name is meant to be read back as a variable and
    // therefore has to stay bare. Which of the two it is cannot be seen in
    // the string: a node can genuinely be named "A" or "_x", and printing
    // that bare made the line read back as a variable instead.
    //
    // A name starting with a prefix in force would be read back as a
    // prefixed name, which is the node of an IRI. If that is a different
    // node than this one, the name is immediately written within quotes,
    // just as mark_identifier writes a name that holds a guillemet: a name
    // enclosed in quotes is a name regardless of its position. Asked behind
    // a test of the first character of the name, so a name beginning with
    // no such prefix incurs that test alone.
    std::string mark_leaf(const zelph::network::Zelph* const z, const zelph::network::Node node, const std::string& name)
    {
        if (zelph::network::Zelph::is_var(node)) return name;
        if (z->prefix_misreads(name, node) && zelph::string::prints_bare(name)) return "\"" + zelph::string::escape_atom(name) + "\"";
        return zelph::string::mark_identifier(name);
    }

    // What a node prints as through a name it carries: `text` is empty for
    // a node lacking a name. A node shown by its name in the IRI language
    // is written as the IRI it is, enclosed in angle brackets or using one
    // of the predeclared prefixes, and without identifier marks: that form
    // is not a name, and the marks would enclose it in quotes.
    struct NamedLeaf
    {
        std::string name;
        std::string text;
        bool        iri{false};
    };

    NamedLeaf named_leaf(const zelph::network::Zelph* const z, const zelph::network::Node node, const std::string& lang)
    {
        NamedLeaf leaf;
        leaf.name = z->get_formatted_name(node, lang, &leaf.iri);
        if (!leaf.name.empty()) leaf.text = leaf.iri ? zelph::string::iri_reference(leaf.name) : mark_leaf(z, node, leaf.name);
        return leaf;
    }

    // What a part prints as when nothing could be rendered for it. It is
    // not the name of a node, thus it carries no identifier marks: if
    // marked, it would be judged as the NAME "?" -- the result-query prefix
    // at the start of a line, which needs_quotes quotes -- and each absent
    // part would print as `"?"`. The "?" used in the history check is
    // formatted identically. The "??" for a node lacking any content to
    // render stays marked: needs_quotes leaves it bare, so it displays
    // exactly as it has historically, whereas .node, which compares its
    // rendering against the UNmarked "??", would cease displaying
    // "Representation: ??" for such a node.
    const std::string missing_part = "?";

    // In-place: dec (MSB-first decimal digit string) := dec * base + add.
    // Pure string arithmetic, so arbitrarily large numbers work. Used to
    // convert a registered-digit cons list (any base) to its decimal
    // &-literal display.
    void mul_add_decimal(std::string& dec, const uint64_t base, const uint64_t add)
    {
        uint64_t carry = add;
        for (auto it = dec.rbegin(); it != dec.rend(); ++it)
        {
            const uint64_t v = static_cast<uint64_t>(*it - '0') * base + carry;
            *it              = static_cast<char>('0' + v % 10);
            carry            = v / 10;
        }
        while (carry != 0)
        {
            dec.insert(dec.begin(), static_cast<char>('0' + carry % 10));
            carry /= 10;
        }
    }

    // A leaf name is writable in the scheme iff it matches the declared
    // identifier grammar. A scheme that declares no grammar can never
    // deviate -- which is the safe default, not a limitation.
    bool scheme_name_ok(const zelph::network::DisplayScheme& scheme, const std::string& name)
    {
        if (name.empty() || scheme.name_first.empty() || scheme.name_chars.empty()) return false;
        if (scheme.name_first.find(name.front()) == std::string::npos) return false;
        for (std::size_t i = 1; i < name.size(); ++i)
            if (scheme.name_chars.find(name[i]) == std::string::npos) return false;
        return true;
    }

    // A path condition `((S p O) closure mode)` or a neural condition
    // `((P) nn net)` that its sugar can write: `S p⁺ O`, `S p∗ O`,
    // `≈net(P)`. The tags are recognized by the nodes that the zelph
    // language names `closure` and `nn`, never by their spelling in the
    // current language, where a node bearing that name is an ordinary
    // predicate and its fact an ordinary condition. A name that the sugar
    // would need to quote lacks a sugar form, and the fact keeps the form
    // it is.
    struct ConditionSugar
    {
        zelph::network::Node operand{0};
        const char*          path_marker{nullptr}; // a path condition
        zelph::network::Node net{0};               // a neural condition
        std::string          net_name;
    };

    bool condition_sugar(const zelph::network::Zelph* const z, const zelph::network::Node node, const std::string& lang, ConditionSugar& out)
    {
        using zelph::network::Zelph;
        if (node == 0 || !Zelph::is_hash(node) || Zelph::is_var(node) || !z->exists(node)) return false;

        const zelph::network::FactStructure fs = zelph::network::get_preferred_structure(z, node, 3);
        if (fs.predicate == 0 || fs.subject == 0 || Zelph::is_var(fs.subject) || fs.objects.size() != 1) return false;
        if (z->predicate_of(fs.subject) == 0) return false;

        const zelph::network::Node object = *fs.objects.begin();
        if (fs.predicate == z->get_node("closure", "zelph"))
        {
            const char* marker = nullptr;
            if (object == z->get_node("one-or-more", "zelph"))
                marker = "\xE2\x81\xBA"; // ⁺
            else if (object == z->get_node("zero-or-more", "zelph"))
                marker = "\xE2\x88\x97"; // ∗
            if (!marker) return false;

            const zelph::network::FactStructure step = zelph::network::get_preferred_structure(z, fs.subject, 3);
            if (step.predicate == 0 || Zelph::is_var(step.predicate) || step.objects.size() != 1) return false;
            // A predicate shown as an IRI takes the marker in either of
            // its two forms: positioned behind the closing bracket, or
            // located behind a local name, which iri_reference writes
            // exclusively where it does not conclude with a marker.
            bool              iri  = false;
            const std::string name = z->get_formatted_name(step.predicate, lang, &iri);
            if (name.empty()) return false;
            if (!iri && (!zelph::string::prints_bare(name) || !zelph::string::prints_bare(name + marker) || z->prefix_misreads(name, step.predicate))) return false;

            out.operand     = fs.subject;
            out.path_marker = marker;
            return true;
        }

        if (fs.predicate == z->get_node("nn", "zelph"))
        {
            bool              iri  = false;
            const std::string name = z->get_formatted_name(object, lang, &iri);
            if (name.empty() || iri || Zelph::is_var(object) || !zelph::string::prints_bare(name) || z->prefix_misreads(name, object)) return false;

            out.operand  = fs.subject;
            out.net      = object;
            out.net_name = name;
            return true;
        }

        return false;
    }
}

void zelph::string::node_to_string(const network::Zelph* const z, std::string& result, const std::string& lang, network::Node node, const int max_objects, const network::Variables& variables, network::Node parent, std::shared_ptr<std::unordered_set<network::Node>> history, SchemeContext* ctx)
{
    // Formats a node into a string representation.

    struct IncDec
    {
        explicit IncDec(int& n)
            : _n(n) { ++_n; }
        ~IncDec() { --_n; }
        int& _n;
    };

    std::lock_guard lock(mtx);

    IncDec incDec(format_fact_level);

    // One table snapshot per top-level rendering: the recursion reads it
    // through a raw pointer, so nested nodes pay neither a lock nor an
    // atomic refcount. Without a registered scheme the tables are empty and
    // every check below is a single empty() test.
    std::shared_ptr<const network::DisplayTables> tables_owner;
    SchemeContext                                 root_ctx;
    if (!ctx)
    {
        tables_owner    = z->display_tables();
        root_ctx.tables = tables_owner.get();
        ctx             = &root_ctx;
    }
    const bool scheme_enabled = ctx->tables && !ctx->tables->operators.empty() && !ctx->no_scheme;

    if (!history)
    {
        // Record what this rendering is ABOUT (consumed by ".node" and
        // ".explain" without an argument). A query answer renders a
        // PATTERN plus its bindings -- "(&6 + &7) = _Result" with
        // _Result = &13 -- so the pattern node is NOT what the user just
        // read; resolve the bindings to the fact it denotes. Pure hash
        // lookups, and skipped entirely when there are no bindings, which
        // is every plain fact and every deduced consequence.
        _last_node_to_string_node.store(network::resolve_pattern_node(z, node, variables), std::memory_order_relaxed);
    }

#ifdef DEBUG_FORMAT_FACT
    std::string indent(format_fact_level * 2, ' ');
    z->diagnostic_stream() << indent << "[DEBUG node_to_string] ENTRY node=" << node << " parent=" << parent << std::endl;
#endif

    // Whether this call renders the node the CALLER requested, or one accessed
    // from within another node's rendering. Only the recursion can say that a
    // node stands inside a statement, and a rule's condition set is written in
    // the surface syntax "(A, B) => C" exactly there -- see as_rule_conditions
    // below.
    const bool rendered_as_top = !history;

    // A query typed on its own line is also a condition
    // (condition_to_string).
    const bool typed_condition   = parent == 0 && ctx->typed_condition;
    const bool in_condition_slot = typed_condition || ctx->condition_slot;

    if (!history) history = std::make_shared<std::unordered_set<network::Node>>();

    // Helper to resolve variables
    auto resolve_var = [&](network::Node n) -> network::Node
    {
        int           limit = 0;
        network::Node curr  = n;
        while (network::Zelph::is_var(curr) && limit++ < 100)
        {
            auto it = variables.find(curr);
            if (it == variables.end() || it->second == 0 || it->second == curr) break;
            curr = it->second;
        }
        return curr;
    };

    // 1. Variable Substitution
    network::Node resolved = resolve_var(node);

    if (history->find(resolved) != history->end())
    {
#ifdef DEBUG_FORMAT_FACT
        z->diagnostic_stream() << indent << "[DEBUG node_to_string] HIT HISTORY for node=" << resolved << " -> returning '?'" << std::endl;
#endif
        result = "?";
        return;
    }

    auto is_statement_node = [&](network::Node nd) -> bool
    {
        if (nd == 0 || !z->exists(nd)) return false;

        network::Node pred = z->parse_relation(nd);
        if (pred == 0) return false;

        // Cons cells are formatted earlier as lists; still a statement node structurally,
        // but we don't want to force "(...)" around list syntax.
        if (pred == z->core.Cons) return true;

        // Predicate must be a relation type
        if (!z->check_fact(pred, z->core.IsA, {z->core.RelationTypeCategory}).is_correct())
            return false;

        const auto& r = z->get_right(nd);
        const auto& l = z->get_left(nd);

        // Must actually link to its predicate
        if (r.count(pred) == 0) return false;

        // Must have at least one bidirectional neighbor besides the predicate (= subject candidate)
        for (network::Node x : r)
            if (x != pred && l.count(x) != 0)
                return true;

        // A fact in which the subject coincides with its predicate has no
        // other subject: its identifier is the hash of that reading
        // (Network::ReadScope::subject_is_predicate), and without this check
        // the derivation line printed "sleeps sleeps nil ⇐ (ann waits nil)"
        // bare, beside "(sleeps p nil) ⇐ (ann waits nil)".
        if (l.count(pred) == 0) return false;
        network::adjacency_set objects;
        for (const network::Node o : l)
            if (o != pred && r.count(o) == 0) objects.insert(o);
        return !objects.empty() && network::Zelph::create_hash(pred, pred, objects) == nd;
    };

    // A blank node prints using its identifier, before any name is
    // considered and irrespective of what the node carries: its label is
    // not stored, and the identifier is the form that reads back as this
    // node. Neither a name nor a variable, it carries no identifier marks,
    // under which the leading underscore would enclose it in quotes.
    //
    // A value node prints as the literal it stands for, read from the
    // value store, likewise before any name and without any marks. The
    // form defines its own boundaries, regardless of the whitespace its
    // lexical form holds, so no surrounding statement adds parentheses.
    // Both are identified by a single test of the id class.
    if (network::Zelph::is_blank_or_literal(resolved))
    {
        if (network::Zelph::is_blank(resolved))
        {
            result = blank_reference(resolved);
            return;
        }

        const auto parts    = z->literal_parts(resolved);
        result              = parts ? literal_reference(parts->lexical, parts->datatype, parts->lang) : textless_literal_reference();
        ctx->self_delimited = true;
        return;
    }

    const bool resolved_is_stmt = is_statement_node(resolved);

    // 2. Name Check
    // If the node has a direct name, use it.
    bool        iri_name = false;
    std::string name     = z->get_formatted_name(resolved, lang, &iri_name);
    if (!name.empty())
    {
#ifdef DEBUG_FORMAT_FACT
        z->diagnostic_stream() << indent << "[DEBUG node_to_string] Found name '" << name << "' for node " << resolved << std::endl;
#endif
        // A node named solely by its IRI prints as that IRI, in every
        // session language. A display scheme lacks the means to write it.
        if (iri_name)
        {
            result = iri_reference(name);
            return;
        }

        if (ctx->active && scheme_name_ok(ctx->tables->schemes[ctx->scheme], name))
        {
            ctx->expressible = true;
            ctx->atomic      = true;
        }

        result = mark_leaf(z, resolved, name);
        return;
    }

    // 2b. Unnamed variables must never be expanded structurally: a
    // variable node's edges only reflect the rule patterns it occurs
    // in, so the structural formatting below would dump rule topology
    // instead of a value.
    if (network::Zelph::is_var(resolved))
    {
        result = string::mark_identifier("??");
        return;
    }

    // 3. Cons List Detection (Sequence)
    // Check if 'resolved' is a cons cell (relation node whose predicate is Cons).
    // If so, walk the cons chain and format as < e1 e2 ... en >.
    if (z->exists(resolved))
    {
        // parse_relation asks which NEIGHBOUR of the node is a declared
        // relation type, and a cons cell whose own list is used as a PREDICATE
        // somewhere has two -- `cons`, and the list head, which being a
        // predicate declared. It then reports the ambiguity as "no relation",
        // and the very same node printed `<b>` in a graph where no list
        // happens to be a predicate and `b cons nil` in one where some list
        // is. The exact structure settles it, but only where it has to: on the
        // ambiguity, and only for a node that could be a cell at all. Asking
        // it FIRST costs 2 % of the Jacobian import, because every atom the
        // renderer passes then pays for a lookup that parse_relation answers
        // by failing fast.
        network::Node rel_type = z->parse_relation(resolved);
        if (rel_type == 0 && network::Zelph::is_hash(resolved))
            rel_type = network::get_preferred_structure(z, resolved, 3).predicate;

        if (rel_type == z->core.Cons)
        {
#ifdef DEBUG_FORMAT_FACT
            z->diagnostic_stream() << indent << "[DEBUG node_to_string] DETECTED CONS LIST starting at " << resolved << std::endl;
#endif
            auto child_history = std::make_shared<std::unordered_set<network::Node>>(*history);
            child_history->insert(resolved);

            std::vector<network::Node>        list_elements;
            network::Node                     current = resolved;
            std::unordered_set<network::Node> visited_cells;

            while (current != 0 && current != z->core.Nil && z->exists(current))
            {
                if (visited_cells.count(current)) break; // cycle protection
                visited_cells.insert(current);

                // The EXACT decomposition, not the adjacency reading. A cell's
                // object set as parse_fact returns it is polluted by every
                // fact that merely USES the cell, and a list in PREDICATE
                // position collects two of those: the fact it is the predicate
                // of, and the `~ ->` declaration that being a predicate
                // creates. The walk then left the chain at one of them instead
                // of at nil, the list was reported improper, and `x <a b> y`
                // printed as `x (a cons b cons nil) y` -- which the parser
                // rejects, so the printed line did not read back as input.
                const network::FactStructure cell = network::get_preferred_structure(z, current, 3);
                if (cell.predicate != z->core.Cons || cell.subject == 0) break; // not a cons cell

                network::Node car = resolve_var(cell.subject);
                if (car != 0)
                    list_elements.push_back(car);

                // Get cdr (rest of list) — the single object of this cons cell
                network::Node cdr = z->core.Nil;
                for (network::Node o : cell.objects)
                {
                    cdr = resolve_var(o);
                    break;
                }
                current = cdr;
            }

            // Terminated chains (ending at nil) render as lists below.
            // A chain ending anywhere else -- a variable (rule patterns
            // like (A cons R)), an atom, or a fact node -- is NOT a proper
            // list: rendering only the collected cars would silently drop
            // the tail (the historical behavior turned the rule pattern
            // (A cons R) into <A>). Such chains render in explicit cons
            // input syntax instead, which round-trips through the parser
            // and shows rule patterns exactly as their author wrote them.
            const bool proper_list = (current == z->core.Nil);

            if (!list_elements.empty() && !proper_list)
            {
                auto child_history = std::make_shared<std::unordered_set<network::Node>>(*history);
                child_history->insert(resolved);

                // Render right-associatively: (a cons (b cons tail)).
                std::string tail_str;
                node_to_string(z, tail_str, lang, current, max_objects, variables, resolved, child_history);
                if (tail_str.empty()) tail_str = missing_part;

                const std::string cons_name = string::mark_identifier(z->get_formatted_name(z->core.Cons, lang));

                for (auto it = list_elements.rbegin(); it != list_elements.rend(); ++it)
                {
                    std::string car_str;
                    node_to_string(z, car_str, lang, *it, max_objects, variables, resolved, child_history);
                    if (car_str.empty()) car_str = missing_part;

                    tail_str = "(" + car_str + " " + cons_name + " " + tail_str + ")";
                }

                result = tail_str;

                // The outermost wrap is already provided by the loop above;
                // strip it when this node is NOT embedded in a parent, to
                // match the top-level convention of the S-P-O formatter.
                if (parent == 0 && result.size() >= 2 && result.front() == '(' && result.back() == ')')
                    result = result.substr(1, result.size() - 2);

                return;
            }

            if (!list_elements.empty())
            {
                // Number display: if a digit alphabet is registered via
                // zelph/set-number-digits (see stdlib/decimal-arithmetic.zph), a
                // properly nil-terminated cons list consisting solely of
                // registered digit nodes is rendered as a decimal &-literal
                // -- the exact inverse of the &-input syntax (zelph/number).
                // Any other cons list (unterminated chains, variables,
                // unregistered elements) falls through to the generic <...>
                // display below, so cons lists remain general-purpose.
                if (const auto digit_values = z->number_digit_values())
                {
                    if (current == z->core.Nil) // walk must have ended at the nil terminator
                    {
                        // Canonicity gate: a multi-cell list whose most
                        // significant cell (the LAST element in LSB-first
                        // storage) holds the zero digit is value-correct but
                        // non-canonical -- e.g. the zero-extended raw product
                        // <00> or the raw difference <007>. Rendering such
                        // nodes as &-literals made them indistinguishable
                        // from the canonical node of the same value, which is
                        // exactly how the &3 * &0 zero-extension bug stayed
                        // invisible in REPL traces. They fall through to the
                        // raw <...> display instead. The single-cell zero <0>
                        // IS the canonical zero and keeps its &0 rendering.
                        bool canonical = true;
                        if (list_elements.size() > 1)
                        {
                            const auto msb = digit_values->find(resolve_var(list_elements.back()));
                            if (msb != digit_values->end() && msb->second == 0)
                                canonical = false;
                        }

                        if (canonical)
                        {
                            bool           all_digits = true;
                            std::string    dec        = "0";
                            const uint64_t base       = static_cast<uint64_t>(digit_values->size());

                            // list_elements is LSB-first; iterate MSB-first and
                            // accumulate dec = dec * base + digit_value.
                            for (auto it = list_elements.rbegin(); it != list_elements.rend(); ++it)
                            {
                                const network::Node eff = resolve_var(*it);
                                const auto          dv  = digit_values->find(eff);
                                if (network::Zelph::is_var(eff) || dv == digit_values->end())
                                {
                                    all_digits = false;
                                    break;
                                }
                                mul_add_decimal(dec, base, dv->second);
                            }

                            if (all_digits)
                            {
                                if (ctx->active)
                                {
                                    // The scheme declares how it writes numbers.
                                    const network::DisplayScheme& sch = ctx->tables->schemes[ctx->scheme];
                                    result                            = sch.numeral_prefix + dec;
                                    ctx->expressible                  = true;
                                    if (sch.numeral_prefix != "&") ctx->deviated = true;
                                }
                                else
                                {
                                    result = "&" + dec;
                                }
                                return;
                            }
                        }
                    }
                }

                // The reversal below is the NUMERAL convention (LSB-first
                // storage, MSB-first display) and is correct only for
                // numerals. A list of single-character nodes that are not
                // registered digits is an ordinary node list and must echo
                // in storage order, like every other one.
                bool       all_single_char = true;
                bool       has_var         = false;
                bool       all_digits      = true;
                const auto digit_values    = z->number_digit_values();

                for (network::Node e : list_elements)
                {
                    network::Node eff = resolve_var(e);
                    std::string   nm  = z->get_formatted_name(eff, lang);
                    if (nm.length() != 1)
                    {
                        all_single_char = false;
                    }
                    if (network::Zelph::is_var(eff) || string::is_var(nm))
                    {
                        has_var = true;
                    }
                    if (!digit_values || digit_values->find(eff) == digit_values->end())
                    {
                        all_digits = false;
                    }
                }

                if (all_single_char && all_digits && !has_var)
                {
                    // Reverse for display: stored order is LSB-first (e.g.[3,2,1] for 123),
                    // conventional display is MSB-first. Omit spaces to match input syntax.
                    std::vector<network::Node> display_elements(list_elements.rbegin(), list_elements.rend());

                    result = "<";
                    for (network::Node e : display_elements)
                    {
                        std::string elem_str;
                        string::node_to_string(z, elem_str, lang, resolve_var(e), max_objects, variables, resolved, child_history);
                        result += zelph::string::trim_any_of(elem_str, {"«", "»"});
                    }
                    result += ">";
                }
                else
                {
                    std::string content;
                    bool        first = true;
                    for (network::Node e : list_elements)
                    {
                        if (!first) content += " ";
                        std::string elem_str;
                        string::node_to_string(z, elem_str, lang, e, max_objects, variables, resolved, child_history);

                        // Wrap in parentheses if it's a composite expression (not a simple name).
                        // A value node is neither: a blank within its rendering is part of its
                        // lexical form.
                        if (!elem_str.empty()
                            && elem_str.find(' ') != std::string::npos
                            && elem_str.front() != '('
                            && elem_str.front() != '<'
                            && elem_str.front() != '{'
                            && !elem_str.starts_with("@{")
                            && !network::Zelph::is_literal(resolve_var(e)))
                        {
                            network::Node eff_e = resolve_var(e);
                            // The rendering is marked, so the name it is
                            // compared against has to be marked too -- else a
                            // plain name with a space came out as ("a b").
                            if (elem_str != mark_leaf(z, eff_e, z->get_formatted_name(eff_e, lang)))
                                elem_str = "(" + elem_str + ")";
                        }

                        // An element named `<`, `>`, `<=`, `>=` or `<=>`
                        // prints without quotes in a statement, as the
                        // grammar reads each as a single atom. Within a
                        // list, those same characters serve to open and
                        // close list structures, so in that context the
                        // name appears enclosed in quotes. The longest
                        // such element requires seven bytes including
                        // its enclosing marks, and any rendering
                        // exceeding that length is not considered.
                        if (elem_str.size() <= 7)
                        {
                            const std::string bare = string::unmark_identifiers(elem_str);
                            if (bare == "<" || bare == ">" || bare == "<=" || bare == ">=" || bare == "<=>") elem_str = "\"" + bare + "\"";
                        }

                        content += elem_str;
                        first = false;
                    }

                    // A list whose content carries no whitespace is read
                    // back by the COMPACT rule, which makes one node per
                    // CHARACTER: <item2> re-reads as <2 m e t i>, silently.
                    // Only a one-element list can get there -- a separator
                    // is whitespace -- and only when its element is longer
                    // than one character, since for a single character both
                    // readings mean the same list. That is what keeps <7>
                    // and the digit lists untouched. The ambiguous case is
                    // padded out to the input form that produces it.
                    //
                    // Judged on the PRINTED form, because the identifier
                    // markers are still in `content` and would count as
                    // characters of their own -- which made even <7> look
                    // ambiguous.
                    //
                    // A list where the first element begins with "<", or
                    // the final one ends with ">", is padded in the same
                    // way: an IRI or a list at either end would otherwise
                    // touch the bracket of the list, and "<<a> <b>>" is not
                    // read back at all.
                    //
                    // The same goes for a list whose first element holds
                    // a ">" before any blank, as the quoted name ">"
                    // does, a name such as "x>y", and an arrow: the
                    // compact rule would take the text up to that ">" as
                    // a list of characters.
                    const std::string printed = string::unmark_identifiers(content);
                    const bool        compact = printed.size() > 1
                                             && printed.find_first_of(" \t\r\n>") == std::string::npos;
                    const bool        angled  = !printed.empty() && (printed.front() == '<' || printed.back() == '>');
                    const bool        claimed = printed.find('>') < printed.find_first_of(" \t\r\n");

                    result = compact || angled || claimed ? "< " + content + " >" : "<" + content + ">";
                }
                return;
            }
        }
    }

    // 4. Container Detection (Set)
    // Check if 'resolved' acts as a container (Object in a PartOf relation).
    std::unordered_set<network::Node> elements;
    std::unordered_set<network::Node> variable_elements;

    // A set pattern under bindings that resolve each member becomes the
    // set constant it matched (Zelph::set_pattern_members), and it prints
    // as that specific set. Printed as the collection with the bindings
    // applied, a justification or an answer named a collection the graph
    // does not hold, and when parsed again, the line built one.
    if (!variables.empty() && !network::Zelph::is_hash(resolved))
    {
        network::adjacency_set members;
        if (z->set_pattern_members(resolved, members))
        {
            network::Node              denoted = 0;
            std::vector<network::Node> resolve_history;
            if (network::resolve_set_pattern(z, members, variables, denoted, resolve_history) == network::Resolve::Ok) resolved = denoted;
        }
    }

    // A ground member of a data collection qualifies as an element when its
    // membership holds as data, via the two criteria a query enforces on every
    // candidate fact (Unification) and `.explain` evaluates for each premise
    // (premise_holds): a rule pattern exists only because a rule was authored
    // using it, provided nothing derives it, and a refuted fact is held as
    // known to not be true. Printing either listed a member that no query
    // answers: `d in @{d m}` for the data collection `@{d}` that
    // `(box has C) => ((X r Y) => ((m in C) noted X))` binds, whose generated
    // rule states `m in @{d}` as a ground pattern within its text.
    //
    // Rule text keeps its literal: a template or a conjunction set prints
    // every member its text wrote, and a set constant equals its members.
    // Every other collection hides every pattern membership. Within this
    // engine, a ground pattern was written as part of a rule's text:
    // mark_rule_patterns marks only what a rule holds, and asserting or
    // deriving the statement revokes the mark. This behaviour applies
    // regardless of where the membership sits in the rule, even inside a
    // membership of another data collection, and the membership stays a
    // pattern when .remove-rules takes the rule away. The sole exception is a
    // literal that an engine before template ids inserted into a rule under a
    // counter id: its members are patterns, its collection is data in this
    // engine, and a load records them (Zelph::is_older_rule_literal), so
    // `a likes @{c d}` renders exactly as it did when the network was saved.
    //
    // Each test performs a hash probe or examines an id, except for
    // is_set_constant, which reads the members of a set constant. None of
    // these operations accesses the facts that hold the membership, and a
    // generated rule's pattern is held by one such fact for every firing.
    const auto holds_as_member = [&](const network::Node rel)
    {
        if (!z->is_rule_pattern(rel) && !z->is_refuted_fact(rel)) return true;
        if (network::Zelph::is_value_recipe(resolved)) return false;
        if (z->holds_rule_text(resolved) || z->is_set_constant(resolved)) return true;
        return !z->is_refuted_fact(rel) && z->is_older_rule_literal(rel);
    };

    if (z->exists(resolved))
    {
        for (network::Node rel : z->get_right(resolved))
        {
            // The membership fact being rendered is NOT skipped. It is the one
            // that establishes the very element the reader is looking at, so
            // leaving it out printed `b in {a}` for the fact `b in {a b}` --
            // and a set constant IS its members, so `{a}` is a different node.
            // Recursion is not a concern here: an element is rendered with
            // `resolved` as its parent and inside `child_history`, and a member
            // never reaches back into the container through this branch.
            network::Node p = z->parse_relation(rel);
            if (p == z->core.PartOf)
            {
                network::adjacency_set objs;
                network::Node          s = z->parse_fact(rel, objs, 0);
                if (s != 0) s = resolve_var(s);

                // An UNBOUND variable is not an element of the container:
                // it is there because a rule pattern named it, since
                // `(X in @{...})` makes X a member by construction. Printing
                // it made a DERIVED fact read `a in @{a c Y X}`, with the
                // rule's own template variables among the elements.
                // resolve_var above has already substituted every variable
                // that HAS a binding.
                //
                // Set apart instead of discarded: within the rule's text, a
                // rule's own collection prints them with its other members,
                // and a collection lacking a ground member that no firing
                // built prints them alone -- the `@{Y}` in
                // `(X p Y) => (X likes @{Y})` is exactly what that rule says.
                //
                // A ground member whose membership does not hold
                // (holds_as_member, above) is not an element either, and
                // this remains true even when that very membership is the
                // fact being rendered: a collection remains the same node
                // regardless of what it holds, in contrast to a set constant.
                //
                // A fact whose predicate is the membership contains no
                // member: the adjacency of that membership lists the fact
                // beside its objects, and the renderer interpreted it as a
                // container. The consequence of "(X p Y) => (z (X in @{c d})
                // w)" printed as `@{X}`, and the rule as "(X p Y) => @{X}".
                //
                // A statement that holds a variable does not constitute an
                // element of a set constant, just as a variable itself does
                // not (Zelph::is_pattern_member): `(X p z) in {(x p z) c}`
                // echoed the set it references as `@{c (x p z) (X p z)}`. The
                // identifier test occurs first, so a collection, which is
                // never a set constant, reads nothing further.
                if (s != 0 && objs.count(resolved) > 0 && z->predicate_of(resolved) != rel)
                {
                    if (network::Zelph::is_var(s))
                        variable_elements.insert(s);
                    else if (network::Zelph::is_hash(resolved) && network::Zelph::is_hash(s) && z->is_pattern_member(s) && z->is_set_constant(resolved))
                        continue;
                    else if (holds_as_member(rel))
                        elements.insert(s);
                }
            }
        }
    }

    // A rule's own collection -- a template, as indicated by its id -- holds
    // what the rule's text has written into it: the members its literal
    // lists, whether ground or variable, and the subject of each membership
    // the rule asserts within it, the Y in `(X p Y) => (Y in @{X})`. A firing
    // writes the collection's term, never the collection itself. Within the
    // rule's text, those members constitute the statement, and the collection
    // prints all of them: `(X p Y) => (X likes @{Y k})` prints as `@{k Y}`
    // and re-enters as the identical rule, where the variables alone, `@{Y}`,
    // re-entered as another. A statement that binds the collection via rule
    // structure, as `(G => (S in C)) => (zz in C)` does, writes into the
    // collection's data term (instantiate_fact), while the rule's text
    // remains unchanged as originally written. Only a rule authored within
    // the template scope can still write a member to another rule's
    // collection -- a Janet program that holds the node and writes `X in`
    // into it while constructing a rule -- and then the other rule
    // subsequently prints that member too: `(a p b) => (c in @{d c X})`.
    //
    // Within the rule's text refers to a `=>` fact among the nodes this
    // rendering descended from, or a parent that is a pattern itself: a
    // condition or consequence rendered independently. The parent is queried
    // SYNTACTICALLY -- based on its subject, predicate, and objects -- rather
    // than through its closure, which reaches variables via any collection
    // named by a rule. A consequence lacking any variable in any slot, such
    // as `(P q R) => (a in @{R})`, thus fails to constitute a pattern when
    // rendered in isolation: it prints like data, as `a in @{a}`, which
    // mirrors the output of the fact derived by its firings. Within the rule,
    // it is `a in @{a R}`.
    //
    // Only evaluated for a collection possessing a variable
    // member.
    const auto parent_is_pattern = [&]
    {
        if (parent == 0) return false;
        const network::FactStructure pfs = network::get_preferred_structure(z, parent, 1);

        const auto unbound_var = [&](const network::Node nd)
        { return nd != 0 && network::Zelph::is_var(resolve_var(nd)); };

        if (unbound_var(pfs.subject) || unbound_var(pfs.predicate)) return true;
        return std::any_of(pfs.objects.begin(), pfs.objects.end(), unbound_var);
    };

    const auto in_rule_text = [&]
    {
        for (const network::Node h : *history)
            if (network::Zelph::is_hash(h) && z->predicate_of(h) == z->core.Causes) return true;
        return parent_is_pattern();
    };

    // Only asked of a node that contains members: each unnamed node that
    // has been rendered, each fact included, arrives at this point.
    const bool is_conjunction = (!elements.empty() || !variable_elements.empty())
                             && z->check_fact(resolved, z->core.IsA, {z->core.Conjunction}).is_known();

    // A rule's conjunction set constitutes rule structure, and within a
    // pattern it prints its variable members alone. A rule over rules that
    // binds the set and asserts membership within it, such as
    // `(G => H) => ((X s y) => (X in G))`, names the data term of the set,
    // and a firing also writes into that term (via instantiate_fact,
    // container_plan), so the set keeps the conditions with which it was
    // written. Only a rule authored within the template scope can still write
    // a variable member into another rule's set -- a Janet program that holds
    // the set's node and writes `X in` it while constructing a rule -- and
    // that rule subsequently prints the set as `(X in {X})`, where its ground
    // members would put the other rule's conditions into its text. As the
    // subject of a rule, the set is not an object of any pattern, and prints
    // the conditions. A conjunction set that is a set constant -- what the
    // explicit form `(*{(a p b) (c q d)} ~ conjunction)` builds from ground
    // conditions, and what an older engine wrote as the conditions of a rule
    // it constructed -- prints its ground members everywhere, just as every
    // set constant does (below).
    //
    // Every other collection constitutes data, regardless of placement,
    // including a rule's text. It prints the ground members whose
    // membership holds (as defined by holds_as_member, above), and displays
    // its variables solely when no such member exists -- except in the case
    // of a collection a firing built, which prints its data (see below). A
    // data collection D that a rule reads and writes, as in
    // `((X p Y), (X in D)) => (Y in D)`, holds the rule's X and Y beside its
    // data, and these are no members of the data: printing them made the
    // rule name a collection of two variables, `@{Y X}`, where it names D.
    // A SET CONSTANT is read identically: its identity equals its members,
    // and `(X in {a b})` is the exact way a rule quantifies over them -- the
    // X that the condition adds to the set is the artefact there, not the a
    // and b.
    //
    // A collection a firing built (a value recipe) constitutes data in any
    // context, and prints all contents it holds: a variable member is one
    // that the instantiation left unbound -- `b hates @{k Z}` -- and
    // omitting it printed a collection that holds less than it does. The
    // sole exception occurs when a variable is written into the collection
    // by a rule's statement, as a rule that binds the collection does via
    // `(X p Y) => (X in C)` or, nested within its consequence, through
    // `(X p Y) => ((X in C) noted yes)`: in such cases, that X is the other
    // rule's, not a member of this data, and is excluded even when the
    // collection contains no other elements. An empty term prints as `@{}`
    // (as shown below), in that rule as well: printed as `@{X}`, the rule
    // would name a collection holding its X. Asked solely for a variable
    // member of such a collection.
    if (network::Zelph::is_value_recipe(resolved))
    {
        if (!variable_elements.empty())
        {
            for (const network::Node rel : z->get_right(resolved))
            {
                if (z->predicate_of(rel) != z->core.PartOf) continue;
                network::adjacency_set objs;
                network::Node          s = z->parse_fact(rel, objs, 0);
                if (s != 0) s = resolve_var(s);
                if (s != 0 && objs.count(resolved) > 0 && variable_elements.count(s) != 0 && !network::is_rule_statement(z, rel))
                    elements.insert(s);
            }
        }
    }
    // A set pattern -- the literal of a query or a program, a member of which
    // holds a variable -- outputs each member that its literal wrote, whether
    // ground or variable: the echo corresponds to the line that re-enters as
    // the identical query. When printed as data, it lost a member either way:
    // `{a X} can nil` echoed `{a} can nil`, which re-entered as an assertion,
    // and under a `¬`, whose operand is a pattern, `{Y a}` lost its ground
    // member.
    else if (network::adjacency_set written;
             (!elements.empty() || !variable_elements.empty()) && !network::Zelph::is_hash(resolved)
             && !z->is_rule_template(resolved) && z->set_pattern_members(resolved, written))
    {
        elements.clear();
        for (const network::Node member : written)
            elements.insert(resolve_var(member));
    }
    else if (!variable_elements.empty())
    {
        if (elements.empty())
            elements = variable_elements;
        else if (is_conjunction)
        {
            if (parent_is_pattern() && !z->is_set_constant(resolved)) elements = variable_elements;
        }
        else if (z->is_rule_template(resolved) && in_rule_text())
            elements.insert(variable_elements.begin(), variable_elements.end());
    }

    if (!elements.empty())
    {
#ifdef DEBUG_FORMAT_FACT
        z->diagnostic_stream() << indent << "[DEBUG node_to_string] DETECTED SET with " << elements.size() << " elements." << std::endl;
#endif
        auto child_history = std::make_shared<std::unordered_set<network::Node>>(*history);
        child_history->insert(resolved);

        std::vector<network::Node> sorted_elements(elements.begin(), elements.end());
        std::sort(sorted_elements.begin(), sorted_elements.end());

        // A rule's condition set is printed in the SURFACE SYNTAX the parser
        // accepts -- "(A, B) => C" -- whenever it is rendered as that rule's
        // subject. The brace form is the topology, and re-entering it built
        // something else: "{A B}" reads as a set literal, a literal carrying
        // variables builds a COLLECTION, and a collection is not tagged
        // `~ conjunction`, so the rule came back inert. That is the round
        // trip failing for the commonest rule shape there is.
        //
        // Only as a rule's subject: elsewhere the node is a container being
        // dumped (`.node`) or the premise set of a justification, and a comma
        // list would claim a statement that is not being made.
        //
        // "Inside the rule" is what `rendered_as_top` decides, and the parent
        // alone cannot: a justification is printed by handing the renderer the
        // condition set with the rule that fired as context, which looks from
        // here exactly like the set being reached from inside that rule. The
        // two evaluation strategies then disagreed on one line -- the same
        // deduction printed "<= {(a p b) (b p c)}" when the classic pass found
        // it and "<= ((a p b), (b p c))" when a seeded iteration did, because
        // only the seeded path keeps the rule node as the parent.
        const bool as_rule_conditions = is_conjunction && !rendered_as_top && parent != 0
                                     && z->parse_relation(parent) == z->core.Causes;

        // A comma list that a statement or another comma list holds prints
        // as the exact comma list it was written as. The brace notation, when
        // read back, becomes a set constant, another node:
        // "x says (a p b, c q d)" printed "x says {(a p b) (c q d)}". A rule's
        // condition set named as data keeps the brace form, just like a set
        // constant does, which re-enters as itself, and the list's own
        // memberships and tag print it as the container they are about.
        const bool as_written_list = is_conjunction && !rendered_as_top && parent != 0 && !as_rule_conditions && !z->is_set_constant(resolved) && [&]
        {
            for (const network::Node holder : z->get_right(resolved))
            {
                network::adjacency_set consequences;
                if (z->predicate_of(holder) == z->core.Causes && z->parse_fact(holder, consequences) == resolved) return false;
            }
            if (z->check_fact(parent, z->core.IsA, {z->core.Conjunction}).is_known()) return true;
            // An answer and a derivation line render a pattern along with
            // its bindings, so the parts of the holder are read via them:
            // "S ~ conjunction" printed the list's own tag as a comma list.
            network::adjacency_set holder_objects;
            const network::Node    holder_subject   = resolve_var(z->parse_fact(parent, holder_objects));
            const network::Node    holder_predicate = resolve_var(z->predicate_of(parent));
            if (holder_predicate == 0) return false;
            if (holder_predicate == z->core.PartOf && std::any_of(holder_objects.begin(), holder_objects.end(), [&](const network::Node o)
                                                                  { return resolve_var(o) == resolved; }))
                return false;
            return holder_predicate != z->core.IsA || holder_subject != resolved;
        }();
        const bool as_list = as_rule_conditions || as_written_list;

        // A query's condition list, typed on a separate line, displays the
        // way it is typed: "A, B", with the members bare. Enclosing the
        // line in outer parentheses transforms it into a term awaiting
        // completion of its statement, while the brace form reads back as a
        // set literal, which constitutes data.
        const bool as_typed_conditions = is_conjunction && typed_condition;
        const bool comma_list          = as_list || as_typed_conditions;

        // A single condition presented as a comma-separated list is not a comma
        // list: `((X p Y)) => !` read back as a rule with a solitary condition
        // not enclosed in a set, a different rule, and one where contradictions
        // are never recorded. The set is displayed in its explicit form,
        // `(*{(X p Y)} ~ conjunction)`, which builds that set again.
        //
        // So is a set of conditions that is a set constant, which the explicit
        // form builds from ground conditions: the comma list read back builds a
        // collection, a distinct node, and the rule over it is a rule in its
        // own right (rule_identity.cpp reads the set constant via its node,
        // just as a variable bound at the subject of a ground rule does).
        // `(*{(c q d) (a p b)} ~ conjunction) => (e f g)` builds the identical
        // set constant, which is hash-consed, and the identical rule.
        const bool explicit_set = as_list && (sorted_elements.size() == 1 || z->is_set_constant(resolved));

        // The explicit form names the set through the literal that builds it,
        // and the brace builds a collection solely when a member holds a
        // variable (Zelph::set). A collection consisting of a single ground
        // condition, which a program builds for a rule with one condition,
        // printed as `(*{(a p b)} ~ conjunction)`, and that line, when read
        // back, built the set constant of the condition, a distinct node: the
        // rule over it stood beside the rule that was printed, functioning as
        // a second rule that fires alike. Such a collection prints with its
        // marker, `(*@{(a p b)} ~ conjunction)`, which builds a collection
        // once more, and the line read back is the rule that was printed. The
        // members asked are those the collection holds, not the ones a binding
        // resolves them to: a premise prints a pattern using its bindings, and
        // that pattern matched a set of conditions of either kind via its
        // members.
        const bool marked_collection = explicit_set && !network::Zelph::is_hash(resolved) && [&]
        {
            const std::vector<network::Node>        held = network::container_members(z, resolved);
            const std::unordered_set<network::Node> members(held.begin(), held.end());
            return !z->kind_unknowable(members)
                && std::none_of(members.begin(), members.end(), [&](const network::Node m)
                                { return z->set_pattern_variables(m) != nullptr; });
        }();

        // A COLLECTION prints with its own marker, because that is what it
        // is: a container with an identity, which `{...}` re-entered would
        // not rebuild. A rule's conjunction set keeps the bare brace -- it
        // is rule structure rather than a value, and the rule renders around
        // it.
        //
        // A set pattern -- the literal of a query or a Janet program whose
        // member holds a variable -- keeps the bare brace as well: it is the
        // construct that `{...}` builds, and `@{...}` re-entered built a
        // collection, which matches by its identity.
        //
        // A rule's collection is rendered with the marker, which a rule
        // interprets akin to the brace, except as a consequence of a `=>`
        // itself: a rule cannot have a set as its consequence, and `(X p Y)
        // => {(X q Y)}` constitutes a query, which echoed as `(X p Y) =>
        // @{(X q Y)}`. There, it prints the brace, the literal form of a
        // query.
        const auto as_consequence = [&]
        {
            if (parent == 0 || z->predicate_of(parent) != z->core.Causes) return false;
            network::adjacency_set consequences;
            return z->parse_fact(parent, consequences) != resolved && consequences.count(resolved) != 0;
        };
        const bool bare_brace = z->is_set_constant(resolved) || is_conjunction
                             || (z->is_rule_template(resolved) ? as_consequence() && z->is_set_pattern(resolved) : z->is_set_pattern(resolved));

        result     = as_typed_conditions ? "" : (explicit_set ? (marked_collection ? "(*@{" : "(*{") : (as_list ? "(" : (bare_brace ? "{" : "@{")));
        bool first = true;

        // A rendering that already carries a scheme's own delimiters is
        // self-delimiting; wrapping it again would produce "($( ... ))".
        SchemeContext elem_ctx;
        elem_ctx.tables         = ctx->tables;
        elem_ctx.condition_slot = comma_list && in_condition_slot;
        elem_ctx.bare_statement = as_typed_conditions;

        for (network::Node e : sorted_elements)
        {
            if (!first) result += comma_list && !explicit_set ? ", " : " ";
            std::string elem_str;
            elem_ctx.self_delimited = false;
            node_to_string(z, elem_str, lang, e, max_objects, variables, resolved, child_history, &elem_ctx);

            // The comma already separates the conditions, so a member keeps
            // the bare S-P-O shape the surface syntax is written in. Inside
            // braces the space is the separator and a member carrying one
            // has to be bracketed.
            if ((!comma_list || explicit_set)
                && !elem_ctx.self_delimited
                && !elem_str.empty()
                && elem_str.find(' ') != std::string::npos
                && elem_str.front() != '('
                && elem_str.front() != '<'
                && elem_str.front() != '{'
                && !elem_str.starts_with("@{"))
            {
                network::Node eff_e = resolve_var(e);
                // Compare against the MARKED name, as the S-P-O formatter
                // does: the rendering of a plain name is marked.
                if (elem_str != mark_leaf(z, eff_e, z->get_formatted_name(eff_e, lang)))
                {
                    elem_str = "(" + elem_str + ")";
                }
            }

            result += elem_str;
            first = false;
        }
        if (explicit_set)
            result += "} " + string::mark_identifier(z->get_formatted_name(z->core.IsA, lang)) + " "
                    + string::mark_identifier(z->get_formatted_name(z->core.Conjunction, lang)) + ")";
        else
            result += as_typed_conditions ? "" : (as_list ? ")" : "}");

        return;
    }

    // A term into which nothing has yet been derived holds no member:
    // the data term of a rule's own collection that a statement binding
    // the collection names before that rule has fired. It is an empty
    // collection, not a node lacking a reading, which "??" would claim.
    if (network::Zelph::is_value_recipe(resolved) && z->exists(resolved))
    {
        result = "@{}";
        return;
    }

    // A negated condition is the fact `((P) ~ negation)` (see
    // Zelph::negation_operand), and when it stands as a condition --
    // specifically, as the condition of a rule, the parent is then the rule,
    // or as a member within a rule's conjunction set -- it is written the
    // way it is typed there, `¬(P)`. In all other contexts, it prints as the
    // fact it is, `(P) ~ negation`, which re-enters as the same node. The
    // rule also acts as the parent of its conclusion, so merely being placed
    // under a rule is insufficient: the node must be the rule's condition
    // part -- likewise where a variable in a pattern stands for it, as in
    // the premise `G => H` of a rule over rules.
    const auto is_condition_of_rule = [&]
    {
        if (z->parse_relation(parent) != z->core.Causes) return false;
        network::adjacency_set conclusions;
        return resolve_var(z->parse_fact(parent, conclusions)) == resolved;
    };
    // The parser reads `¬` within rule slots: whether in the condition
    // or consequence of a rule, as a member of its condition set, or within
    // a rule nested therein. A rule that a plain statement mentions reads
    // it as well, and there both spellings re-enter as the identical node;
    // a rule that a typed rule holds as an argument accepts solely the fact
    // form. The history is unordered and cannot distinguish between those
    // two positions, thus above a rule whose condition prints as `¬(P)`
    // only rules and condition sets may stand, and wherever a statement
    // stands above it, the fact form is the one that re-enters in both
    // cases.
    const auto only_rules_above = [&]
    {
        for (const network::Node h : *history)
            if (z->parse_relation(h) != z->core.Causes && !z->check_fact(h, z->core.IsA, {z->core.Conjunction}).is_known())
                return false;
        return true;
    };
    if (parent != 0 || typed_condition)
    {
        const network::Node negated_pattern = z->negation_operand(resolved);
        if (negated_pattern != 0
            && (typed_condition
                || ((is_condition_of_rule() || z->check_fact(parent, z->core.IsA, {z->core.Conjunction}).is_known())
                    && only_rules_above())))
        {
            auto pattern_history = history ? std::make_shared<std::unordered_set<network::Node>>(*history)
                                           : std::make_shared<std::unordered_set<network::Node>>();
            pattern_history->insert(resolved);

            // The pattern does not appear within a display scheme, just as
            // no negated condition ever has: the `¬` symbol does not
            // initiate a scheme region.
            SchemeContext plain;
            plain.tables         = ctx->tables;
            plain.no_scheme      = true;
            plain.bare_statement = true;
            plain.condition_slot = in_condition_slot;

            // The expression `¬≈net(P)` is typed in a form that lacks
            // parentheses enclosing the neural condition, which
            // inherently defines its own boundaries.
            std::string pattern;
            node_to_string(z, pattern, lang, negated_pattern, max_objects, variables, resolved, pattern_history, &plain);
            result = plain.self_delimited ? "¬" + pattern : "¬(" + pattern + ")";
            return;
        }
    }

    // A path condition and a neural condition are also considered facts,
    // expressed as `((S p O) closure mode)` and `((P) nn net)`, and are
    // displayed exactly as input: `S p⁺ O`, `S p∗ O`, `≈net(P)`. When outside a
    // condition slot -- that is, when the node appears independently, or when a
    // statement holds it, or when it stands in a rule that statement mentions
    // -- the fact's spelling uses the names `closure` and `nn` in the current
    // language, whereas outside the zelph language these are distinct nodes,
    // causing the printed line to be re-entered as a different statement. The
    // premises of a deduction or a proof are not treated as conditions;
    // instead, they name the facts that a firing has uncovered
    // (PremiseRendering).
    ConditionSugar sugar;
    if ((in_condition_slot || premise_renderings == 0) && condition_sugar(z, resolved, lang, sugar))
    {
        auto operand_history = std::make_shared<std::unordered_set<network::Node>>(*history);
        operand_history->insert(resolved);

        SchemeContext plain;
        plain.tables         = ctx->tables;
        plain.no_scheme      = true;
        plain.bare_statement = true;
        plain.path_marker    = sugar.path_marker;

        std::string operand;
        node_to_string(z, operand, lang, sugar.operand, max_objects, variables, resolved, operand_history, &plain);
        if (sugar.path_marker)
        {
            result = parent != 0 && !ctx->bare_statement ? "(" + operand + ")" : operand;
        }
        else
        {
            result              = "≈" + mark_leaf(z, sugar.net, sugar.net_name) + "(" + operand + ")";
            ctx->self_delimited = true;
        }
        return;
    }

    // 5. Proxy / Instance Detection
    // An ANONYMOUS, STRUCTURELESS node that is an instance of a concept is
    // shown as that concept -- a node a rule created for a fresh variable
    // has nothing else to show.
    //
    // A node with a structure of its OWN is never substituted: (x + y)
    // stays (x + y) after (x + y) ~ t, because "is an instance of" is not
    // "is". Substituting it hid every tagged term behind its concept and
    // echoed the statement as "t ~ t", which is not re-enterable input.

    // A REFUTED fact is the other way round from a rule-pattern marking, and
    // the distinction is the one CLAUDE.md draws under "What the mathematics
    // audience will not forgive": that marking is a statement ABOUT a term and
    // belongs beside it, but a refutation is the claim the graph actually
    // holds -- the fact does not hold -- and `¬` is syntactically part of the
    // line that said so. Printing `a p b` for it broke the round trip in the
    // direction that matters most: what came back re-entered as the opposite
    // of what was typed.
    const bool refuted = z->is_refuted_fact(resolved);

    if (z->exists(resolved))
    {
        // Exactly the condition under which the structural path below can
        // produce a rendering (it falls back on parse_relation too).
        const bool has_own_structure = z->parse_relation(resolved) != 0;

        // The rule-pattern marking is a fact ABOUT the node, not a concept the
        // node is an instance of, so it must never be substituted FOR the
        // node: `(a p b) => (c q d)` printed as `(a p b) => ("rule pattern")`
        // once the consequence lost its own reading -- because the rule was
        // used as a predicate (two declared relation types among the node's
        // neighbours, so parse_relation gives up), or because a predicate
        // slice kept the marking while dropping the triple. `.node` and
        // `.explain` report the marking BESIDE the term, never inside it.
        // The lookup is paid only for a node that carries the marking, and
        // is_rule_pattern is one atomic load in a graph that has none.
        const network::Node rule_pattern_concept = z->is_rule_pattern(resolved) ? z->rule_pattern_predicate(false) : 0;

        for (network::Node rel : z->get_right(resolved))
        {
            if (z->parse_relation(rel) == z->core.IsA)
            {
                network::adjacency_set type_objs;
                network::Node          type_subj = z->parse_fact(rel, type_objs, 0);

                // Ensure 'resolved' is the subject (The Instance)
                if (type_subj == resolved && !type_objs.empty())
                {
                    network::Node concept_node = *type_objs.begin();

                    // Avoid self-reference loops
                    if (concept_node != resolved)
                    {
                        if (rule_pattern_concept != 0 && concept_node == rule_pattern_concept)
                            continue; // metadata as well -- see above

                        if (has_own_structure) continue; // structure wins over the concept

                        string::node_to_string(z, result, lang, concept_node, max_objects, variables, parent, history);

                        if (!result.empty() && result != "?")
                        {
                            return;
                        }
                    }
                }
            }
        }
    }

    // 6. Standard Fact Formatting (S P O)
    // Only if it wasn't a container or a simple proxy do we treat it as a structural fact.

#ifdef DEBUG_FORMAT_FACT
    z->diagnostic_stream() << indent << "[DEBUG node_to_string] Standard path (Statement/Fact)." << std::endl;
#endif

    network::adjacency_set objects;
    network::Node          subject            = 0;
    network::Node          recorded_predicate = 0;

    // Prefer the RECORDED structure over any reconstruction: the genuine-
    // structure store holds the exact triple fact() was called with, so
    // there is no ambiguity from the facts this node is merely PART of.
    // Without it, z->parse_fact's candidate filter discards a structured
    // subject as soon as it carries predicates of its own (a term that
    // topoly has compiled acquires aspoly/needstopoly/mul), and the
    // hand-rolled walk below then picks an arbitrary bidirectional
    // neighbour -- including the very parent being rendered, which the
    // history check turns into "?".
    {
        const network::FactStructure fs = network::get_preferred_structure(z, resolved, 3);
        if (fs.predicate != 0 && fs.subject != 0 && fs.subject != parent && !fs.objects.empty())
        {
            subject            = fs.subject;
            objects            = fs.objects;
            recorded_predicate = fs.predicate;
        }
    }

    // The predicate comes from the same recorded triple as subject and
    // objects. z->parse_relation only recognises a predicate that is a
    // DECLARED relation type, so a fact or cons node used as a predicate
    // ("x (a p b) y", "deep_nesting ~ (Level1 (Level2 ...) Level1Object)")
    // resolved to 0 and rendered as "??" -- a line that cannot be entered
    // again, although the very same statement parses and matches as input.
    // When parse_relation succeeds, it yields precisely fs.predicate,
    // leaving all else unaltered; when no triple has been recorded (a
    // subject == predicate fact, a node a .load read, or a network whose
    // stores a removal has disarmed), the reconstruction remains the sole
    // source.
    const auto fact_predicate = [&]() -> network::Node
    {
        return recorded_predicate != 0 ? recorded_predicate : z->parse_relation(resolved);
    };

    if (subject == 0) subject = z->parse_fact(resolved, objects, parent);

    // A node is only readable as a fact if it points at a PREDICATE. The
    // subject <-> fact link is symmetric, so parse_fact run on a node that
    // merely IS some fact's subject hands back that very fact as the node's
    // own "subject", and the triple built from it came out as "(?? ?? ??)" --
    // an answer line nobody can enter again. The `parent` argument suppresses
    // it while the containing fact is being rendered, which is why the same
    // node printed as "??" in a deduction line and as "(?? ?? ??)" in the
    // answer to a query. A generated node (a fresh variable's witness) hits
    // this whenever it is the subject of anything, i.e. as a rule.
    if (subject != 0 && fact_predicate() == 0)
    {
        result = string::mark_identifier("??");
        return;
    }

    bool is_condition = false;

#ifdef DEBUG_FORMAT_FACT
    z->diagnostic_stream() << indent << "[DEBUG node_to_string] z->parse_fact result: subject=" << subject << ", objects_count=" << objects.size() << ", is_condition=" << is_condition << std::endl;
#endif

    if (subject == 0 && !is_condition)
    {
        // z->parse_fact failed to identify the subject. This happens when the subject is itself
        // a hash node (e.g. a cons cell) whose outgoing edges contain structural predicates,
        // causing z->parse_fact's candidate filter to discard it. We fall back to direct graph
        // inspection: the subject is the unique node that is bidirectionally connected to
        // `resolved` (i.e. present in both get_right and get_left), which is the defining
        // invariant established by fact() via connect(subject, relation) + connect(relation, subject).
        network::Node fallback_pred = z->parse_relation(resolved);
        network::Node fallback_subj = 0;

        if (fallback_pred != 0)
        {
            for (network::Node nd : z->get_right(resolved))
            {
                // nd is the subject iff it is bidirectional with resolved (in both left and right)
                // and is neither the predicate itself nor the fact currently being rendered.
                // The parent exclusion mirrors z->parse_fact: `resolved` is bidirectional with
                // EVERY fact it is the subject of, including its own parent, so without this
                // guard the walk can pick the ancestor -- which the history check then renders
                // as '?'.
                if (nd != fallback_pred && nd != parent && z->has_left_edge(resolved, nd))
                {
                    fallback_subj = nd;
                    break;
                }
            }
        }

        if (fallback_subj == 0)
        {
#ifdef DEBUG_FORMAT_FACT
            z->diagnostic_stream() << indent << "[DEBUG node_to_string] INVALID: Subject is 0 after fallback. Returning '??'" << std::endl;
#endif
            result = string::mark_identifier("??");
            return;
        }

#ifdef DEBUG_FORMAT_FACT
        z->diagnostic_stream() << indent << "[DEBUG node_to_string] Fallback subject found: " << fallback_subj << std::endl;
#endif

        // Reconstruct objects: nodes in get_left(resolved) that are neither the subject
        // nor bidirectionally connected (predicates and parents appear in get_right too).
        subject = fallback_subj;
        objects.clear();
        for (network::Node nd : z->get_left(resolved))
        {
            if (nd != fallback_subj && !z->has_right_edge(resolved, nd))
            {
                objects.insert(nd);
            }
        }
        if (objects.empty())
        {
            // Self-referential fact: subject is its own object.
            objects.insert(fallback_subj);
        }
    }

    // Self-fact display sugar: a fact whose subject and object are the same
    // node renders as ":pred subject" -- the display inverse of the ":pred X"
    // input sugar. Restricted to predicate names for which the sugar form
    // ROUND-TRIPS through the parser: only PEG symchars (no whitespace, no
    // reserved structure characters such as '*', '<', '>', ',', quotes, or
    // '¬'), and not shaped like a variable (":A x" would re-parse with
    // variable semantics). Everything else -- including hash-consed numeric
    // self-facts on '*' such as (&9 * &9) -- keeps the verbose "S P S" form.
    //
    // Whether the subject and object are identical is determined by
    // examining the nodes they DENOTE. A premise, a `!` line, or a query
    // answer is the pattern that was matched, rendered according to its
    // bindings, and `(T p (X + Y))` where T is bound to (a + b) is the
    // self-fact (a + b) p (a + b), even though the two pattern nodes differ.
    // Following the variable bindings (resolve_var) substitutes a side that
    // is a bare variable with its value, yet preserves a compound side like
    // (X + Y) as the pattern node it is. By itself, this recognized
    // `(T p U)` when both T and U are bound to (a + b), but did not
    // recognize `(T p (X + Y))` or `((X + Y) p T)`, so the same fact printed
    // in verbose form or as sugar depending on which rule had used it.
    // Without bindings -- a rule, a plain fact, .list-rules --
    // resolve_pattern_node returns the pattern itself, and the comparison
    // remains the one it has always been. A pattern whose instance is absent
    // (a negated condition that held) denotes nothing and keeps the verbose
    // form.
    const auto denotes_self_fact = [&]
    {
        if (subject == 0 || objects.size() != 1) return false;
        const network::Node s_eff = resolve_var(subject);
        const network::Node o_eff = resolve_var(*objects.begin());
        if (o_eff == s_eff) return true;
        return network::resolve_pattern_node(z, o_eff, variables) == network::resolve_pattern_node(z, s_eff, variables);
    };

    bool          self_fact_sugar = false;
    std::string   self_fact_pred;
    network::Node self_fact_rel = 0;
    if (denotes_self_fact())
    {
        const network::Node rel_node = resolve_var(fact_predicate());
        bool                rel_iri  = false;
        const std::string   rel_name = z->get_formatted_name(rel_node, lang, &rel_iri);
        // A numeric comparison of a number against itself, `&5 zelph:eq &5`,
        // constitutes a coincidence of value and no marker, just as
        // `&5 == &5` does, which arithmetic modules register verbose
        // (zelph/no-selffact-sugar). The engine's comparisons lack a module
        // responsible for this. Determined by the node, via its name within
        // `zelph`: a name it holds in a different language refers to the
        // identical comparison.
        //
        // A predicate that prints as an IRI or with a prefix keeps the
        // statement in full as well: the sugar would put a second colon,
        // or an angle bracket, right behind its own.
        if (!rel_iri && !z->reads_as_prefixed_name(rel_name) && string::selffact_sugar_safe(rel_name) && !z->selffact_sugar_suppressed(rel_node)
            && network::numeric_relation_named(z->get_name(rel_node, "zelph", false)) == network::NumericRelation::none)
        {
            self_fact_sugar = true;
            self_fact_pred  = rel_name;
            self_fact_rel   = rel_node;
        }
    }

    // --- Script-registered display scheme -------------------------------
    // An operator fact renders under its scheme only if the WHOLE subtree
    // is writable in that scheme; otherwise the default form is produced
    // unchanged. The check is not a separate traversal: children report
    // back through the context, and a boundary node that learns its subtree
    // is not writable re-renders itself once with the scheme disabled.
    const network::OperatorDisplay* op = nullptr;
    if (scheme_enabled && subject != 0 && objects.size() == 1 && !self_fact_sugar)
    {
        const network::Node pred = resolve_var(fact_predicate());
        const auto          it   = ctx->tables->operators.find(pred);
        if (it != ctx->tables->operators.end()) op = &it->second;
    }

    const bool in_scheme     = op && ctx->active && ctx->scheme == op->scheme;
    const bool scheme_render = op != nullptr;
    const bool application   = op && op->form == network::OperatorDisplay::Form::Application;

    auto child_history = std::make_shared<std::unordered_set<network::Node>>(*history);
    child_history->insert(resolved);

    SchemeContext child_ctx;
    child_ctx.tables     = ctx->tables;
    child_ctx.scheme     = op ? op->scheme : 0;
    child_ctx.precedence = op ? op->precedence : 0;
    child_ctx.assoc      = op ? op->assoc : -1;
    child_ctx.active     = scheme_render;
    child_ctx.enclosed   = application; // the call notation brings its own
    bool children_ok     = true;
    bool subject_atomic  = false;

    std::string subject_name, relation_name;

    if (!is_condition || subject)
    {
        std::string s_str;
        child_ctx.expressible    = false;
        child_ctx.self_delimited = false;
        child_ctx.right_side     = false;
        child_ctx.atomic         = false;

        // The subject of a rule serves as its condition, provided that
        // solely rules and condition lists are positioned above the rule
        // (only_rules_above).
        child_ctx.condition_slot = resolve_var(fact_predicate()) == z->core.Causes && only_rules_above();
        node_to_string(z, s_str, lang, subject, max_objects, variables, resolved, child_history, &child_ctx);
        child_ctx.condition_slot = false;
        children_ok              = children_ok && child_ctx.expressible;
        subject_atomic           = child_ctx.atomic;
        const bool s_delimited   = child_ctx.self_delimited;

        bool needs_parens = false;
        if (!scheme_render && !s_delimited
            && !s_str.empty()
            && s_str.find(' ') != std::string::npos
            && s_str.front() != '('
            && s_str.front() != '<'
            && s_str.front() != '{'
            && !s_str.starts_with("@{")) // the collection literal delimits itself too
        {
            network::Node eff_subj = resolve_var(subject);
            std::string   raw_name = z->get_formatted_name(eff_subj, lang);
            // Compare the formatted string with the MARKED raw name
            if (s_str != mark_leaf(z, eff_subj, raw_name))
            {
                needs_parens = true;
            }
        }

        if (needs_parens)
            subject_name = "(" + s_str + ")";
        else
            subject_name = s_str.empty() ? (is_condition ? "" : missing_part) : s_str;

        network::Node relation = fact_predicate();
        // Recursion for Relation (usually just get name, but handle complex relations)
        // Here we can assume relations are mostly named or simple, preventing deep noise
        relation = resolve_var(relation);

        if (NamedLeaf leaf = named_leaf(z, relation, lang); !leaf.text.empty())
        {
            // Relation has a name -> mark it manually, as we didn't recurse
            relation_name = std::move(leaf.text);
            if (ctx->path_marker) relation_name += ctx->path_marker;
        }
        else
        {
            // Recurse -> returns marked string
            std::string r_str;
            node_to_string(z, r_str, lang, relation, max_objects, variables, resolved, child_history);
            relation_name = r_str.empty() ? missing_part : r_str;

            // Wrap complex unnamed relations in parens too.
            // For consistency with subject/object, we usually assume relations are simple,
            // but if r_str has spaces and isn't a container, wrap it.
            if (relation_name.find(' ') != std::string::npos
                && relation_name.front() != '('
                && relation_name.front() != '<'
                && relation_name.front() != '{')
                relation_name = "(" + relation_name + ")";
        }
    }

    std::string objects_name;

    if (self_fact_sugar)
    {
        // The object equals the subject; the sugar form renders it only once.
    }
    else if (objects.size() > max_objects)
    {
        // Not a name but an elision, so it stays unmarked: a reader of the
        // rendering must not mistake it for a node it could look up.
        objects_name = "(... " + std::to_string(objects.size()) + " objects ...)";
    }
    else
    {
        child_ctx.right_side = true;
        for (network::Node object : objects)
        {
            std::string o_str;
            child_ctx.expressible    = false;
            child_ctx.self_delimited = false;
            child_ctx.atomic         = false;
            node_to_string(z, o_str, lang, object, max_objects, variables, resolved, child_history, &child_ctx);
            children_ok            = children_ok && child_ctx.expressible;
            const bool o_delimited = child_ctx.self_delimited;

            // Wrap object only if it's a composite fact, not a named atom
            if (!scheme_render && !o_delimited
                && !o_str.empty()
                && o_str.find(' ') != std::string::npos
                && o_str.front() != '('
                && o_str.front() != '<'
                && o_str.front() != '{'
                && !o_str.starts_with("@{")) // the collection literal delimits itself too
            {
                network::Node eff_obj  = resolve_var(object);
                std::string   raw_name = z->get_formatted_name(eff_obj, lang);
                // Compare formatted string with MARKED raw name
                if (o_str != mark_leaf(z, eff_obj, raw_name))
                {
                    o_str = "(" + o_str + ")";
                }
            }

            if (o_str.empty()) o_str = missing_part;

            if (!objects_name.empty()) objects_name += " ";
            objects_name += o_str;
        }
        if (objects_name.empty()) objects_name = missing_part;
    }

    // An application's head must be a bare name: "f(u)" is readable, a
    // composite head is not. Falling back is the honest outcome -- the term
    // simply is not writable in this scheme.
    if (application && !subject_atomic) children_ok = false;

    // The components (subject_name, relation_name, objects_name) are already marked.
    if (self_fact_sugar)
        // The colon is the SUGAR, the predicate is a NAME -- marking them
        // as one leaf made the two indistinguishable downstream. The
        // derivation export had to split the colon off again by hand to
        // keep the predicate a node reference, and the quoting rules could
        // not say anything about a name that starts with a colon, since
        // every self-fact looked like one.
        result = ":" + mark_leaf(z, self_fact_rel, self_fact_pred) + (ctx->path_marker ? ctx->path_marker : "") + " " + subject_name;
    else if (application)
        result = subject_name + "(" + objects_name + ")";
    else
        result = subject_name + " " + relation_name + " " + objects_name;

    if (refuted && parent == 0)
    {
        // A refutation is the claim this node stands for, not a condition
        // within a rule, thus requiring no test of WHICH parent -- yet it
        // does require a test of whether there is one. `¬` is a statement
        // spelling and reads as one only where the node IS the statement: on
        // an answer line, in a `.explain` step, in the echo of the line that
        // wrote it. Inside a composed term it is a different operator -- the
        // negation-as-failure prefix, which a plain statement refuses -- so
        // the marking fact printed itself as "(¬(a p b)) ~ refuted", and that
        // line came back carrying a negation nobody had written. It prints
        // "(a p b) ~ refuted" now, where the predicate already says it.
        result = "¬(" + result + ")";
    }
    else if (scheme_render && !children_ok)
    {
        // Something in the subtree is not writable in this scheme. Render
        // the node exactly as an unregistered engine would; children that
        // open a scheme region of their own are unaffected (no_scheme is a
        // one-shot flag for this node).
        SchemeContext plain;
        plain.tables    = ctx->tables;
        plain.no_scheme = true;
        node_to_string(z, result, lang, resolved, max_objects, variables, parent, history, &plain);
        return;
    }
    else if (scheme_render && in_scheme)
    {
        if (application)
        {
            // "f(u)" is self-delimiting at every precedence, and the default
            // renderer would have printed parentheses -- a deviation by
            // construction.
            ctx->deviated = true;
        }
        else
        {
            const bool need = !ctx->enclosed
                           && (op->precedence < ctx->precedence
                               || (op->precedence == ctx->precedence
                                   && (ctx->assoc == 0
                                       || (ctx->assoc < 0 && ctx->right_side)
                                       || (ctx->assoc > 0 && !ctx->right_side))));
            if (need)
                result = "(" + result + ")";
            else
                ctx->deviated = true; // the default renderer would have printed them
        }

        if (child_ctx.deviated) ctx->deviated = true;
        ctx->expressible = true;
    }
    else if (scheme_render)
    {
        // Scheme boundary: seal a deviating rendering with the scheme's own
        // delimiters, so it stays readable by the scheme's parser. Without a
        // deviation the result IS the default form and keeps its rules.
        //
        // An application deviates by construction: call notation is never
        // what the default renderer produces. Its own deviation is reported
        // upwards through ctx, which has no scheme parent here -- so it must
        // be accounted for separately from the children's.
        if (child_ctx.deviated || application)
        {
            const network::DisplayScheme& sch = ctx->tables->schemes[op->scheme];
            result                            = sch.open + result + sch.close;
            ctx->self_delimited               = true;
        }
        else if (parent != 0 && resolved_is_stmt)
        {
            result = "(" + result + ")";
        }
    }
    // If this is a statement node used as a value inside another structure,
    // wrap the whole triple in parentheses to make it valid input syntax.
    else if (parent != 0 && resolved_is_stmt && !ctx->bare_statement)
    {
        network::Node pred = fact_predicate();
        if (pred != z->core.Cons) // lists are handled earlier; don't wrap "<...>"
            result = "(" + result + ")";
    }

    string::replace_all(result, "\r\n", " --- ");
    string::replace_all(result, "\n", " --- ");
    string::trim_in_place(result);
#ifdef DEBUG_FORMAT_FACT
    z->diagnostic_stream() << indent << "[DEBUG node_to_string] EXIT result='" << result << "'" << std::endl;
#endif
}

void zelph::string::condition_to_string(const network::Zelph* const z, std::string& result, const std::string& lang, const network::Node node, const int max_objects, const network::Variables& variables, const network::Node parent)
{
    // A condition list is evaluated in lieu of a rule, under its own node,
    // so an answer to a query with several conditions names that list as
    // its parent.
    if (parent != 0 && parent != node)
    {
        node_to_string(z, result, lang, node, max_objects, variables, parent);
        return;
    }

    const std::shared_ptr<const network::DisplayTables> tables = z->display_tables();
    SchemeContext                                       ctx;
    ctx.tables          = tables.get();
    ctx.typed_condition = true;
    node_to_string(z, result, lang, node, max_objects, variables, 0, nullptr, &ctx);
}
