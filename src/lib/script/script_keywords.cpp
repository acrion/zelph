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

#include "script/script_engine_impl.hpp"

#include "network/reasoning.hpp"
#include "string/iri.hpp"
#include "string/string_utils.hpp"

#include <janet.h>

#include <cstddef>
#include <cstdint>
#include <exception>
#include <mutex>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace
{
    // The cluster within which the islands of a statement run
    // (ScriptEngine::Impl::expand_inline_keywords).
    const char* const kIslandScratch = "__island";
}

namespace zelph
{
    // Shared invocation for both keyword kinds: pcall with error wrapping and
    // the :incomplete veto protocol. Under force a veto is an error (EOF in
    // scripts for block keywords; see expand_inline_keywords for islands).
    ScriptEngine::Impl::HandlerCall ScriptEngine::Impl::call_keyword_handler(const std::string& name, const Janet handler, const std::string& text, const bool force, Janet& result)
    {
        JanetFunction* f   = janet_unwrap_function(handler);
        Janet          arg = janet_cstringv(text.c_str());

        const StatementScope outside(_statement, nullptr); // a handler is Janet code of the user's own

        const JanetSignal signal = pcall_rooted(f, 1, &arg, &result);
        if (signal != JANET_SIGNAL_OK)
        {
            std::string message;
            const bool  is_text = janet_checktype(result, JANET_STRING) || janet_checktype(result, JANET_BUFFER);
            if (janet_checktype(result, JANET_STRING))
                message = reinterpret_cast<const char*>(janet_unwrap_string(result));
            else if (janet_checktype(result, JANET_BUFFER))
            {
                JanetBuffer* b = janet_unwrap_buffer(result);
                message        = std::string(reinterpret_cast<const char*>(b->data), b->count);
            }

            // A string the handler raised is its message, while the envelope
            // enclosing this error names the block the handler responded to.
            // The prefix indicated solely that the message came from a
            // handler, using terminology intended for the host's developers
            // rather than for the keyword's end users. An error value
            // different from a string keeps the prefix and is described;
            // previously, it was discarded, so `(error {:msg ...})` printed
            // the prefix alone. A handler concluding in any other way -- such
            // as pausing for the event loop -- is considered a host failure
            // and keeps the prefix.
            if (signal == JANET_SIGNAL_ERROR && is_text) throw std::runtime_error(message);

            std::string err = "Janet error in handler for keyword '" + name + "'";
            if (is_text)
                err += ": " + message;
            else if (signal == JANET_SIGNAL_ERROR && !janet_checktype(result, JANET_NIL))
            {
                janet_gcroot(result);
                const JanetString text = janet_formatc("%n", result);
                err += ": " + std::string(reinterpret_cast<const char*>(text), janet_string_length(text));
                janet_gcunroot(result);
            }
            throw std::runtime_error(err);
        }

        if (janet_checktype(result, JANET_KEYWORD))
        {
            const uint8_t* kw = janet_unwrap_keyword(result);
            if (std::string(reinterpret_cast<const char*>(kw)) == "incomplete")
            {
                if (!force) return HandlerCall::Incomplete;
                throw std::runtime_error("Keyword block for '" + name + "' is incomplete");
            }
        }

        return HandlerCall::Dispatched;
    }

    // Expand inline keywords ("expression islands") within a zelph statement.
    // Executes during parse_zelph_to_janet BEFORE the PEG, ensuring that
    // every consumer of zelph syntax (REPL statements, imported scripts,
    // command patterns) gets the expansion. For each island, the associated
    // handler is passed the content enclosed by the delimiters, with zelph's
    // comments already stripped (see below), and must return a zelph/node;
    // this node is bound to a fresh Janet name and reinserted through the
    // existing unquote mechanism (",$inlineN"), enabling islands to function
    // in any value position.
    //
    // Close-delimiter search is a raw substring scan: the HANDLER owns the
    // island's grammar and arbitrates false splits via the :incomplete veto
    // (a ')' nested inside the island extends it to the next ')'). Handlers
    // must therefore be side-effect-free until they accept their input --
    // the contract sparql.zph already follows.
    //
    // Openers are not matched within quoted atoms (reflecting the
    // scanning logic of is_zelph_complete). Comments have already been
    // removed before execution: statements are delivered via
    // string::strip_comments, while command arguments are processed by
    // the command tokenizer, which stops at a comment.
    std::string ScriptEngine::Impl::expand_inline_keywords(const std::string& input)
    {
        _scoped_vars_preloaded = false;
        _island_created.clear();

        std::vector<std::pair<const std::string*, const KeywordEntry*>> inline_kws;
        for (const auto& [open, entry] : _keyword_handlers)
            if (entry.inline_mode) inline_kws.push_back({&open, &entry});
        if (inline_kws.empty()) return input;

        // The islands operate within the scratch cluster, and the cluster
        // that was active gets restored once the expansion ends -- the
        // recording remains open until the parse determines the status of
        // the line (end_island_recording). An island that fails leaves
        // nothing that the preceding islands had built.
        struct Recording
        {
            Impl&      impl;
            const bool outer      = !impl._island_recording;
            const int  exceptions = std::uncaught_exceptions();
            ~Recording()
            {
                if (!outer || !impl._island_recording) return;
                if (impl._island_previous.empty())
                    impl._n->deactivate_cluster();
                else
                    impl._n->set_active_cluster(impl._island_previous);
                if (std::uncaught_exceptions() > exceptions) impl.end_island_recording(false);
            }
        } recording{*this};

        std::string out;
        out.reserve(input.size());

        bool   in_string = false;
        bool   escape    = false;
        size_t island    = 0;

        size_t i = 0;
        while (i < input.size())
        {
            const char c = input[i];

            if (escape)
            {
                escape = false;
                out += c;
                ++i;
                continue;
            }
            if (in_string)
            {
                if (c == '\\')
                    escape = true;
                else if (c == '"')
                    in_string = false;
                out += c;
                ++i;
                continue;
            }
            if (c == '"')
            {
                in_string = true;
                out += c;
                ++i;
                continue;
            }

            // Longest matching opener at this position wins.
            const std::string*  open  = nullptr;
            const KeywordEntry* entry = nullptr;
            for (const auto& [o, e] : inline_kws)
            {
                if (input.compare(i, o->size(), *o) == 0 && (!open || o->size() > open->size()))
                {
                    open  = o;
                    entry = e;
                }
            }
            if (!open)
            {
                out += c;
                ++i;
                continue;
            }

            // An opener located within an IRI does not open anything: an
            // IRI can contain "$", which serves as the opener of an island.
            // Asked here, where an opener was found, and not at every "<"
            // along the way, so a line lacking such an opener incurs no
            // cost for it. The IRI began at a "<" with nothing -- neither a
            // blank, a ">" nor a quotation mark -- between it and this
            // position, and extends to the next ">". Only a span that is an
            // IRI is passed through, so a list written between the same
            // brackets keeps the islands it holds.
            {
                std::size_t stretch = i;
                while (stretch > 0)
                {
                    const char before = input[stretch - 1];
                    if (before == ' ' || before == '\t' || before == '\r' || before == '\n' || before == '>' || before == '"') break;
                    --stretch;
                }

                std::size_t span_end = 0;
                for (std::size_t at = stretch; at < i && span_end == 0; ++at)
                    if (input[at] == '<')
                        if (const std::size_t span = string::iri_span_length(input, at); span != 0) span_end = at + span;

                if (span_end > i)
                {
                    out.append(input, i, span_end - i);
                    i = span_end;
                    continue;
                }
            }

            if (!_island_recording)
            {
                _island_previous  = _n->active_cluster_name();
                _island_recording = true;
                _n->set_active_cluster(kIslandScratch);
            }

            if (!_scoped_vars_preloaded)
            {
                // One shared variable scope for the whole statement: a variable
                // created inside an island must unify with the same name in the
                // surrounding statement (rule authoring). Cleared here, at the
                // true start of statement processing; process_janet skips its
                // own clear once (_scoped_vars_preloaded).
                {
                    std::lock_guard<std::mutex> lock(_state_mutex);
                    _scoped_variables.clear();
                }
                _scoped_vars_preloaded = true;
            }

            const std::string& close         = entry->close;
            const size_t       content_begin = i + open->size();

            size_t k = input.find(close, content_begin);
            if (k == std::string::npos)
                throw std::runtime_error("Inline keyword '" + *open + "': missing closing delimiter '" + close + "'");

            Janet result = janet_wrap_nil();
            while (true)
            {
                const std::string inner = input.substr(content_begin, k - content_begin);
                if (call_keyword_handler(*open, entry->handler, inner, false, result) == HandlerCall::Dispatched)
                    break;

                k = input.find(close, k + close.size());
                if (k == std::string::npos)
                    throw std::runtime_error("Inline keyword '" + *open + "': handler reports incomplete input and no further '" + close + "' follows");
            }

            const network::Node n = zelph_unwrap_node(result);
            if (!n)
                throw std::runtime_error("Inline keyword '" + *open + "': handler must return a zelph/node");

            const std::string name = "$inline" + std::to_string(island++);
            janet_def(_janet_env, name.c_str(), result, "inline keyword expansion result");
            out += "," + name;

            i = k + close.size();
        }

        return out;
    }

    // The parse has reached its decision about the line for which its
    // islands were expanded. What they built was intended solely for that
    // line: the nodes created by the islands of a rejected line remained
    // within the graph, and a rule applied to them fired even though no
    // statement was accepted. The variables resolved by the islands go with
    // them.
    void ScriptEngine::Impl::end_island_recording(const bool keep)
    {
        if (!_island_recording) return;
        _island_recording = false;

        if (keep)
        {
            // Before the merge, read the accounting records that will be
            // dropped.
            _island_created = _n->cluster_nodes(kIslandScratch);
            _n->merge_cluster(kIslandScratch, _island_previous);
            return;
        }

        _n->drop_scratch_cluster(kIslandScratch);
        _island_created.clear();
        _scoped_vars_preloaded = false;
        std::lock_guard<std::mutex> lock(_state_mutex);
        _scoped_variables.clear();
    }

    Janet ScriptEngine::Impl::janet_cfun_zelph_register_keyword(int32_t argc, Janet* argv)
    {
        janet_arity(argc, 2, 3);
        if (!s_instance) return janet_wrap_nil();
        require_main_thread("zelph/register-keyword");

        const bool inline_mode = argc == 3;

        const uint8_t* str     = janet_getstring(argv, 0);
        std::string    keyword = reinterpret_cast<const char*>(str);

        if (keyword.empty() || keyword[0] == '.' || keyword[0] == '%' || keyword[0] == '#')
            janet_panicf("zelph/register-keyword: invalid keyword '%s'", keyword.c_str());
        if (keyword.find_first_of(" \t\r\n") != std::string::npos)
            janet_panicf("zelph/register-keyword: keyword must not contain whitespace");

        std::string close;
        if (inline_mode)
        {
            close = reinterpret_cast<const char*>(janet_getstring(argv, 1));
            if (close.empty())
                janet_panicf("zelph/register-keyword: closing delimiter must not be empty");
            if (close.find_first_of(" \t\r\n") != std::string::npos)
                janet_panicf("zelph/register-keyword: closing delimiter must not contain whitespace");
        }

        const Janet handler = argv[inline_mode ? 2 : 1];
        if (!janet_checktype(handler, JANET_FUNCTION))
            janet_panicf("zelph/register-keyword: handler must be a function");

        auto it = s_instance->_keyword_handlers.find(keyword);
        if (it != s_instance->_keyword_handlers.end())
            janet_gcunroot(it->second.handler);

        janet_gcroot(handler);
        s_instance->_keyword_handlers[keyword] = KeywordEntry{handler, inline_mode, close};

        // A node whose name matches a keyword must appear in quotes when
        // printed, otherwise the output line will be interpreted as the
        // keyword itself (string::set_keyword_spellings).
        std::vector<std::string> block_keywords;
        std::vector<std::string> inline_openers;
        for (const auto& [spelling, entry] : s_instance->_keyword_handlers)
            (entry.inline_mode ? inline_openers : block_keywords).push_back(spelling);
        string::set_keyword_spellings(std::move(block_keywords), std::move(inline_openers));

        return janet_wrap_nil();
    }
}
