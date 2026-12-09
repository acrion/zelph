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

#include "interactive.hpp"

#include "network/reasoning.hpp"
#include "repl_state.hpp"
#include "script/command_executor.hpp"
#include "script/script_engine.hpp"
#include "script/syntax_errors.hpp"
#include "string/node_to_string.hpp"
#include "string/string_utils.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <memory>
#include <stdexcept>
#include <string>
#include <utility>

using namespace zelph;

namespace
{
    // Within `.timer auto`, a timing line is assigned to an input solely upon
    // the occurrence of noticeable time taken. A script import (.import file)
    // arrives as a single REPL line, so it yields exactly one timing - never
    // one per script line.
    constexpr std::chrono::milliseconds kReplTimingThreshold{10};

    std::string format_duration(const std::chrono::nanoseconds d)
    {
        using namespace std::chrono;
        const long long ms = duration_cast<milliseconds>(d).count();
        if (ms < 1000) return std::to_string(ms) + " ms";

        const long long s = ms / 1000;
        char            buf[64];
        if (s < 60)
            std::snprintf(buf, sizeof(buf), "%lld.%03lld s", s, ms % 1000);
        else
            std::snprintf(buf, sizeof(buf), "%lldm%lld.%03llds", s / 60, s % 60, ms % 1000);
        return buf;
    }
}

class console::Interactive::Impl
{
public:
    explicit Impl(Interactive* enclosing, io::OutputHandler output)
        : _repl_state(std::make_shared<ReplState>())
        , _interactive(enclosing)
    {
        init(output);
    }

    void init(io::OutputHandler output)
    {
        _n             = std::make_unique<network::Reasoning>(output);
        _script_engine = std::make_unique<ScriptEngine>(_n.get());

        _n->set_lang("zelph");

        _n->register_core_node(_n->core.RelationTypeCategory, "->");
        _n->register_core_node(_n->core.Causes, "=>");
        _n->register_core_node(_n->core.IsA, "~");
        _n->register_core_node(_n->core.Unequal, "!=");
        _n->register_core_node(_n->core.Contradiction, "!");
        _n->register_core_node(_n->core.Cons, "cons");
        _n->register_core_node(_n->core.Nil, "nil");
        _n->register_core_node(_n->core.PartOf, "in");
        _n->register_core_node(_n->core.Conjunction, "conjunction");
        _n->register_core_node(_n->core.Negation, "negation");

        _script_engine->initialize();

        // Initialize CommandExecutor with references to our state
        _command_executor = std::make_unique<CommandExecutor>(
            _n.get(),
            _script_engine.get(),
            _repl_state,
            [this](const std::string& line)
            { _interactive->process(line); });

        // zelph/import delegates to the same implementation as the .import
        // command (path resolution including the standard library, argument
        // passing, auto-run handling).
        _script_engine->set_import_handler(
            [this](const std::string& path, const std::vector<std::string>& args)
            { _command_executor->import_file(path, args); });

        // The rows of the module rdf come with the first IRI of a network:
        // before the namespace table is first asked about an IRI, or given a
        // row, the session imports the module, ensuring that an IRI names the
        // same node in every script without an `.import rdf`
        // (Zelph::set_namespace_preparation).
        _n->set_namespace_preparation(
            [this]
            { return _command_executor->import_rdf(); });

        // zelph/save and zelph/load delegate to the same implementation as
        // the .save/.load commands (including all checks and side effects).
        // Passing a pre-tokenized command vector (instead of a raw line
        // through process) keeps filenames with spaces intact.
        _script_engine->set_command_handler(
            [this](const std::vector<std::string>& cmd)
            { _command_executor->execute(cmd); });

        // Suppress the input echo (parsed statements, inline Janet results)
        // inside a MODULE; the session keeps it -- typed, piped, or a script
        // named on the command line (see ScriptRole). Reasoning output, query
        // answers and import diagnostics are unaffected.
        _script_engine->set_echo_predicate(
            [this]
            { return _repl_state->import_depth == 0 && _repl_state->quiet_depth == 0; });

        // `zelph/auto-run?` reads the switch that the host checks following an
        // input line, so during a module import, which suspends it, the
        // binding answers false.
        _script_engine->set_auto_run_predicate(
            [this]
            { return _repl_state->auto_run; });

        // `zelph/prune-fact` eliminates the same content that
        // `.prune-facts` removes, hence it is rejected wherever the
        // command is blocked.
        _script_engine->set_full_graph_guard(
            [this](const std::string& name)
            { _command_executor->require_full_graph_mode(name); });

        // A label for a blank node in a statement is tied to the document from
        // which its line originates: the script file being read, otherwise the
        // session.
        _script_engine->set_document_identity(
            [this]
            { return document_identity(*_repl_state); });

        // A prefix that a statement might employ is declared for the same
        // document, through `.prefix` and through zelph/prefix alike. An
        // engine that a .new has just created is handed the prefixes in
        // force, which the session keeps.
        _script_engine->set_prefix_declarer(
            [this](const std::string& prefix, const std::string& iri)
            { _command_executor->declare_prefix(prefix, iri); });
        _command_executor->publish_prefixes();

        _n->set_deduction_filter(filters_deductions(_repl_state->deduction_mode));
        _n->set_deduction_notice(announces_withheld(*_repl_state));

        // The defaults of the process, for the engine that a .new has just
        // made. The first engine is created before any default is known and
        // acquires each via add_default.
        for (const auto& cmd : _engine_defaults)
            _command_executor->apply_default(cmd);
    }

    void reset_reasoning()
    {
        _command_executor.reset();              // destroy first (depends on both)
        _script_engine.reset();                 // destroy second (depends on _n)
        auto output = _n->get_output_handler(); // save what's needed
        _n.reset();                             // destroy last

#ifndef __EMSCRIPTEN__
        _repl_state->partial_load_mode = false;
        _repl_state->partial_load_source.clear();
#endif
        _repl_state->janet_buffer.clear();
        _repl_state->zelph_buffer.clear();
        _repl_state->accumulating_inline_janet = false;
        _repl_state->accumulating_zelph        = false;
        _repl_state->script_mode               = ScriptMode::Zelph;
        _repl_state->reset_requested           = false;
        _repl_state->accumulating_keyword      = false;
        _repl_state->active_keyword.clear();
        _repl_state->keyword_buffer.clear();
        _repl_state->last_graph_html_path.clear();
        _repl_state->imported_module_ids.clear();

        zelph::string::reset_last_node();

        init(output);
        _n->out("Cleared network and re-initialized core nodes.");
    }

    // Member function to delegate to CommandExecutor
    void process_command(const std::vector<std::string>& cmd, const std::vector<std::string>& sources);

    // The prompt as it reads when nothing is currently being accumulated.
    std::string full_prompt() const;

    // The setting lines that add_default made defaults of the process, as
    // the tokens of their commands and in the order given: init() runs them
    // for every engine it makes. The settings of the session are not
    // included among them, since .new keeps those.
    std::vector<std::vector<std::string>> _engine_defaults;

    std::unique_ptr<network::Reasoning> _n;
    std::unique_ptr<ScriptEngine>       _script_engine;
    std::unique_ptr<CommandExecutor>    _command_executor;
    std::shared_ptr<ReplState>          _repl_state;

    Impl(const Impl&)            = delete;
    Impl& operator=(const Impl&) = delete;

private:
    const Interactive* _interactive;
};

console::Interactive::Interactive(io::OutputHandler output)
    : _pImpl(new Impl(this, std::move(output)))
{
}

console::Interactive::~Interactive()
{
    delete _pImpl;
}

void console::Interactive::process_file(const std::string& file, const std::vector<std::string>& args) const
{
    // A `.new` in the script stops the reading loop following its line, since
    // that loop is tied to the executor being replaced by the reset. The
    // reset occurs at this point, when no part of the old engine remains
    // active, and the fresh executor proceeds with the next line.
    std::size_t lines_done = 0;
    for (;;)
    {
        lines_done = _pImpl->_command_executor->import_file(file, args, ScriptRole::Session, lines_done);
        if (!_pImpl->_repl_state->reset_requested) return;
        _pImpl->_repl_state->reset_requested = false;
        _pImpl->reset_reasoning();
    }
}

bool console::Interactive::quit_requested() const
{
    return _pImpl->_repl_state->quit_requested;
}

bool console::Interactive::had_failure() const
{
    return _pImpl->_repl_state->failed;
}

void console::Interactive::note_failure() const
{
    _pImpl->_repl_state->failed = true;
}

zelph::network::Reasoning* console::Interactive::graph() const
{
    return _pImpl->_n.get();
}

void console::Interactive::execute_command(const std::vector<std::string>& cmd) const
{
    _pImpl->_command_executor->execute(cmd);
}

std::string console::Interactive::get_version()
{
    return network::Zelph::get_version();
}

bool console::Interactive::is_auto_run_active() const
{
    return _pImpl->_repl_state->auto_run;
}

void console::Interactive::finish_input() const
{
    _pImpl->_command_executor->finish_input();
}

bool console::Interactive::is_accumulating() const
{
    const auto& s = _pImpl->_repl_state;
    return s->accumulating_zelph
        || s->accumulating_inline_janet
        || s->accumulating_keyword
        || s->script_mode == ScriptMode::Janet;
}

void console::Interactive::process(std::string line) const
{
    // What a failure NAMES. For a statement that spans several lines this is
    // the whole statement rather than the line that happened to complete it:
    // a rule written over two lines was reported as
    //   Error in line "=> (((G zint N) pmul (V poly L)) = (V poly S))"
    // -- a fragment that is perfectly correct on its own, and not where
    // anything is wrong. Someone reading that of a standard-library import
    // was pointed at the wrong place entirely.
    std::string reported   = line;
    bool        whole_stmt = false;

    try
    {
        _pImpl->_n->begin_input_capture();
        auto& state = _pImpl->_repl_state;

        // --- 0. Keyword block accumulation ---
        if (state->accumulating_keyword)
        {
            if (line.find_first_not_of(" \t\r") == std::string::npos)
            {
                const bool force = state->keyword_prev_blank;

                _pImpl->_n->profiler_reset_epoch();

                // The block leaves the keyword state BEFORE its handler
                // runs, just as finish_input's block does. While the
                // handler had not returned, the state continued to gather
                // input, so when a handler imported a file, the file's lines
                // were directed into the keyword buffer rather than being
                // read, and the import's conclusion dispatched the handler a
                // second time with those lines appended. An error leaves the
                // state cleared, ensuring the REPL does not remain trapped in
                // keyword mode.
                const std::string keyword   = std::move(state->active_keyword);
                const std::string text      = std::move(state->keyword_buffer);
                state->accumulating_keyword = false;
                state->active_keyword.clear();
                state->keyword_buffer.clear();
                state->keyword_prev_blank = false;

                // An error names the block, not the blank line that ends it.
                reported = keyword_block_label(keyword, text);

                // A handler that ran the engine following its last write has
                // left the graph at a fixpoint, and the host's run would
                // derive nothing: it would merely display once more, in zelph
                // syntax, each contradiction lacking a record, which a handler
                // that ran quietly has just returned as data. The end of input
                // applies the same test (CommandExecutor::Impl::finish_input).
                const size_t runs_before = _pImpl->_n->completed_runs();
                if (_pImpl->_script_engine->invoke_keyword(keyword, text, force))
                {
                    const bool handler_ran_last = _pImpl->_n->completed_runs() != runs_before && _pImpl->_n->unchanged_since_last_run();
                    if (state->auto_run && !handler_ran_last)
                        _pImpl->_n->run(state->deduction_mode != DeductionMode::Off, false, false, true);
                }
                else
                {
                    // Handler vetoed (:incomplete): the blank line belongs to the
                    // text; a second consecutive blank line forces dispatch.
                    state->accumulating_keyword = true;
                    state->active_keyword       = keyword;
                    state->keyword_buffer       = text + "\n";
                    state->keyword_prev_blank   = true;
                }
            }
            else
            {
                state->keyword_buffer += line + "\n";
                state->keyword_prev_blank = false;
            }
            return;
        }

        // What a line IS -- comment, command, statement -- is decided by its
        // first character, so the scan for it has to know every character
        // that can stand invisibly in front of one. It used to know space
        // and tab only, which is why a file saved with a byte order mark
        // lost its first line without a word: `.import x` behind U+FEFF is
        // neither a comment nor a command, so it was read as the start of a
        // statement, stayed incomplete, and the next line was appended to
        // it. See zelph::string::whitespace_length.
        const size_t first_char_pos = zelph::string::first_non_whitespace(line);

        // --- 1. Comments (work in all modes) ---
        if (first_char_pos != std::string::npos && line[first_char_pos] == '#') return;

        // --- 2. Commands starting with '.' (work in all modes) ---
        if (first_char_pos != std::string::npos && line[first_char_pos] == '.')
        {
            // From the first real character, not from byte 0: the tokenizer
            // splits on ASCII whitespace, so a U+FEFF or a no-break space in
            // front would stay glued to the command and ".import" would not
            // be recognized as one. Leading ASCII blanks are unaffected --
            // they never produced a token.
            const std::vector<zelph::string::QuotedToken> marked = zelph::string::tokenize_quoted_marked(line.substr(first_char_pos));

            std::vector<std::string> parts;
            std::vector<std::string> sources;
            parts.reserve(marked.size());
            sources.reserve(marked.size());
            for (const auto& token : marked)
            {
                parts.push_back(token.text);
                sources.push_back(token.source);
            }

            if (!parts.empty() && !parts[0].empty() && parts[0][0] == '.')
            {
                // A statement may span lines, and a command in the middle of
                // one is almost certainly a user who believes the previous
                // line was finished. It is not: the buffer waits, and the
                // NEXT statement is appended to it -- so "(a p b)" followed
                // by "c q d" asserts "(a p b) c q d" and neither line does
                // what it says. The command still runs; what was missing is
                // any sign of the state it runs in.
                if (state->accumulating_zelph && !state->zelph_buffer.empty())
                {
                    _pImpl->_n->diagnostic("Note: still inside an unfinished statement ('"
                                               + zelph::string::trim(state->zelph_buffer)
                                               + "'). The next statement line will be appended to it.",
                                           true);
                }

                _pImpl->_n->profiler_reset_epoch();
                _pImpl->process_command(parts, sources);
                return;
            }
        }

        // --- 3. Empty lines ---
        if (first_char_pos == std::string::npos) return;

        // --- 4. Accumulating an incomplete inline Janet expression ---
        if (state->accumulating_inline_janet)
        {
            state->janet_buffer += line + "\n";

            if (_pImpl->_script_engine->continue_inline_janet(line))
            {
                // The state is left BEFORE the code runs, just as in step 5.
                // Left after it, the code that triggered an exception kept
                // the REPL collecting: the next line was appended to the
                // failed code, and the entirety was executed once more,
                // including a zelph statement. And while the code ran, the
                // lines from a .zph module that it imported were collected
                // as Janet code, rather than being read as the module's own
                // statements.
                const std::string code = std::move(state->janet_buffer);
                state->janet_buffer.clear();
                state->accumulating_inline_janet = false;

                _pImpl->_script_engine->process_janet(code, false);

                if (state->auto_run)
                    _pImpl->_n->run(state->deduction_mode != DeductionMode::Off, false, false, true);
            }
            return;
        }

        std::string trimmed_utf8 = zelph::string::trim(line);

        // --- 5. Mode toggle: bare '%' on a line, a comment behind it allowed ---
        if (trimmed_utf8 == "%" || zelph::string::trim(zelph::string::strip_comments(trimmed_utf8)) == "%")
        {
            if (state->script_mode == ScriptMode::Janet)
            {
                // Leaving Janet block mode: execute accumulated code
                if (!state->janet_buffer.empty())
                {
                    _pImpl->_n->profiler_reset_epoch();

                    // Reset block state BEFORE executing: if the code throws, the REPL
                    // must not stay stuck in Janet block mode (empty prompt, stale
                    // buffer re-executed on every subsequent '%').
                    const std::string code = state->janet_buffer;
                    state->janet_buffer.clear();
                    state->script_mode = ScriptMode::Zelph;

                    _pImpl->_script_engine->process_janet(code, false);

                    if (state->auto_run)
                        _pImpl->_n->run(state->deduction_mode != DeductionMode::Off, false, false, true);
                }
                else
                {
                    state->script_mode = ScriptMode::Zelph;
                }
            }
            else
            {
                state->script_mode = ScriptMode::Janet;
            }
            return;
        }

        // --- 6. Inline Janet: '%' followed by code ---
        if (trimmed_utf8[0] == '%')
        {
            std::string janet_code = trimmed_utf8.substr(1);
            janet_code             = zelph::string::trim_left(janet_code);

            if (janet_code.empty()) return;

            if (_pImpl->_script_engine->start_inline_janet(janet_code))
            {
                _pImpl->_n->profiler_reset_epoch();
                _pImpl->_script_engine->process_janet(janet_code, false);

                if (state->auto_run)
                    _pImpl->_n->run(state->deduction_mode != DeductionMode::Off, false, false, true);
            }
            else
            {
                state->janet_buffer              = janet_code + "\n";
                state->accumulating_inline_janet = true;
            }
            return;
        }

        // --- 7. Janet block mode: accumulate lines ---
        if (state->script_mode == ScriptMode::Janet)
        {
            state->janet_buffer += line + "\n";
            return;
        }

        // --- 8. Registered syntax keywords (e.g. "sparql")
        if (!state->accumulating_zelph) // Only when not already accumulating a zelph statement.
        {
            size_t      end_of_token = trimmed_utf8.find_first_of(" \t");
            std::string first_token  = trimmed_utf8.substr(0, end_of_token);
            if (_pImpl->_script_engine->has_keyword(first_token))
            {
                state->active_keyword       = first_token;
                state->accumulating_keyword = true;

                // Allow content on the same line after the keyword
                if (end_of_token != std::string::npos)
                {
                    std::string rest = zelph::string::trim_left(trimmed_utf8.substr(end_of_token));
                    if (!rest.empty())
                        state->keyword_buffer = rest + "\n";
                }
                return;
            }
        }

        // --- 9. zelph mode: accumulate until statement is complete, then parse ---
        //
        // A statement commences at the position where the preceding scan
        // identified the line's first character. Started at byte 0, an
        // invisible space located before it -- such as a byte order mark --
        // was incorporated into the first name, meaning the first fact in a
        // file saved with such a mark referred to a node that no query
        // seeking its subject could find; a no-break space, which cannot be
        // present in a bare name, caused the line to be treated as a syntax
        // error instead. 9a also reads the statement from this point, so a
        // '?' behind such a space serves as the result-query prefix. The
        // price: a name that starts with an invisible space retains that
        // space as the first name of a statement only when enclosed in
        // quotes; when written bare, it discards the space and refers to a
        // different node. A continuation line is appended exactly as it
        // appears, since it might extend a quoted name.
        if (state->accumulating_zelph)
            state->zelph_buffer += "\n" + line;
        else
            state->zelph_buffer = line.substr(first_char_pos);

        // Before anything counts the statement's components, the entire
        // buffer undergoes removal of comments in one go, rather than
        // processing each line individually: a quoted name can span multiple
        // lines, and a '#' within such a name is treated as literal text.
        // Despite this, a continuation line remains categorized by its first
        // character: a line starting with '#' is never included in this
        // buffer, while one beginning with '.' runs as a command (steps 1
        // and 2), even when located within an open quoted name.
        std::string complete_stmt = zelph::string::strip_comments(state->zelph_buffer);
        if (!_pImpl->_script_engine->is_zelph_complete(complete_stmt))
        {
            state->accumulating_zelph = true;
            return;
        }

        const bool several_lines = state->zelph_buffer.find('\n') != std::string::npos;
        state->zelph_buffer.clear();
        state->accumulating_zelph = false;

        if (several_lines)
        {
            // Written as one logical line, which is how the same statement
            // would have been typed without the line breaks.
            reported = complete_stmt;
            std::replace(reported.begin(), reported.end(), '\n', ' ');
            whole_stmt = true;
        }

        // --- 9a. Result-query prefix '?': assert, infer quietly, then query ---
        //
        // "? <statement>" rewrites to the query "(<statement>) = _Result" and
        // processes it TWICE. Entering a query materializes its subject as a
        // side effect, so pass 1 seeds the request and runs inference to the
        // fixpoint; pass 2 evaluates the same query against the saturated graph
        // and prints the answers. No answer means no result was derivable:
        // partiality by absence, as everywhere in the stdlib.
        //
        // On the OUTPUT layer, silence is enforced without relying on run()
        // flags: during pass 1, a handler is substituted that drops the Out and
        // Diagnostic channels (echo, premature answers, deduction traces,
        // skipped summaries) and routes all other content onward, ensuring that
        // errors and warnings stay visible -- and likewise, the lines marked as
        // findings: a contradiction pass 1 derives prints just as it would after
        // any other line in this deduction mode, and so does check mode's list
        // of facts that lost their justification. Before being marked, both
        // entries vanished into the void along with the trace: a `?` over a
        // declaration assigning a term a second normal form answered with both
        // forms without a "!", although the simplifier's rule that simp is
        // single-valued had fired. The echo of the internal rewritten query is
        // suppressed in both passes through quiet_depth -- the user observes
        // only the Answer lines and the findings. The module rdf, which the
        // first IRI of a network imports, reports through the handler that
        // pass 1 replaced (CommandExecutor::import_rdf): the note on the rows
        // it leaves out is for the session to read.
        {
            const size_t q = complete_stmt.find_first_not_of(" \t\r\n");
            if (q != std::string::npos && complete_stmt[q] == '?'
                && (q + 1 == complete_stmt.size()
                    || complete_stmt[q + 1] == ' ' || complete_stmt[q + 1] == '\t'
                    || complete_stmt[q + 1] == '\n' || complete_stmt[q + 1] == '('
                    || complete_stmt[q + 1] == '$'))
            {
                const std::string request = zelph::string::trim(complete_stmt.substr(q + 1));
                if (request.empty())
                    throw std::runtime_error("'?' needs a statement: ? <subject> <predicate> <object>");

                // The request is asserted and subsequently queried for its
                // value, and a condition operator has neither: "? ¬(a p b)"
                // refuted `a p b` in pass 1 and only afterwards failed.
                // Rejected before either pass. A rule's operators occupy its
                // own slots, so a rule is asserted just as a typed one is, and
                // pass 2 reads it as a rule mentioned within "(...) =
                // _Result".
                if (_pImpl->_script_engine->carries_condition_operator(request))
                    throw std::runtime_error("'?' asserts the statement it asks about and answers with its value, and a "
                                             "condition operator (¬, ≈, ⁺, ∗) has neither. To ask a condition, write it in "
                                             "a query -- a line with a variable, such as \"X go Y, ¬(X p b)\".");

                // Idempotent wrapping: "((S P O))" is plain grouping, so
                // "? (S P O)" and "? S P O" are equivalent.
                const std::string query = "(" + request + ") = _Result";

                auto process_stmt = [this](const std::string& stmt)
                {
                    const std::string transformed = _pImpl->_script_engine->parse_zelph_to_janet(stmt);
                    if (transformed.empty())
                        throw std::runtime_error("Syntax error: Could not parse statement."
                                                 + script::diagnose_unparsable(stmt));
                    _pImpl->_n->profiler_reset_epoch();
                    _pImpl->_script_engine->process_janet(transformed, true);
                };

                // Same, but for input that need not be a statement at all:
                // "? (&17 mod &5)" asks for the value of a TERM, which the
                // statement grammar rejects by design. Only the request that
                // IS a statement is asserted.
                auto try_process_stmt = [this](const std::string& stmt)
                {
                    const std::string transformed = _pImpl->_script_engine->parse_zelph_to_janet(stmt);
                    if (transformed.empty()) return;
                    _pImpl->_n->profiler_reset_epoch();
                    _pImpl->_script_engine->process_janet(transformed, true);
                };

                struct QuietEcho
                {
                    ReplState& s;
                    explicit QuietEcho(ReplState& st) : s(st) { ++s.quiet_depth; }
                    ~QuietEcho() { --s.quiet_depth; }
                } quiet_echo{*state};

                // Pass 1: quiet (output-layer suppression, see above).
                {
                    struct QuietOutput
                    {
                        network::Reasoning* n;
                        ReplState&          s;
                        io::OutputHandler   original;
                        io::OutputHandler   outer;
                        QuietOutput(network::Reasoning* r, ReplState& st, const bool contradictions)
                            : n(r)
                            , s(st)
                            , original(r->get_output_handler())
                            , outer(std::exchange(st.quieted_output, original))
                        {
                            n->set_output_handler(
                                [orig = original](const io::OutputEvent& event)
                                {
                                    if (!orig) return;
                                    if ((event.channel == io::OutputChannel::Out
                                         || event.channel == io::OutputChannel::Diagnostic)
                                        && !event.finding)
                                        return;
                                    orig(event);
                                });
                            n->set_contradictions_printed(contradictions);
                        }
                        ~QuietOutput()
                        {
                            n->set_contradictions_printed(false);
                            n->set_output_handler(std::move(original));
                            s.quieted_output = std::move(outer);
                        }
                    } quiet_out{_pImpl->_n.get(), *state, state->deduction_mode != DeductionMode::Off};

                    // The REQUEST itself is asserted first, not merely
                    // materialized as the subject of the rewritten query.
                    // The demand-driven subsystems of the standard library
                    // (diff, topoly, the primality test) trigger on the
                    // CLAIM `T diffby x`, and a node that some rule happens
                    // to name in a condition is a rule pattern rather than a
                    // claim -- so writing
                    //
                    //     (($( x^3 ) diffby x) = Y) => (marker found Y)
                    //
                    // BEFORE asking `? $( x^3 ) diffby x` made the question
                    // unaskable: .explain answered `[rule pattern; not
                    // asserted]`, nothing computed the derivative, and the
                    // rule that was waiting for it never fired. The same two
                    // lines in the other order worked, which is the tell.
                    // Asking IS asserting the statement one asks about.
                    try_process_stmt(request);
                    process_stmt(query);
                    _pImpl->_n->run(false, false, false, true);
                }

                // Pass 2: answers.
                process_stmt(query);
                return;
            }
        }

        std::string transformed = _pImpl->_script_engine->parse_zelph_to_janet(complete_stmt);

        if (!transformed.empty())
        {
            _pImpl->_n->profiler_reset_epoch();
            _pImpl->_script_engine->process_janet(transformed, true);
        }
        else
        {
            size_t u_first = complete_stmt.find_first_not_of(" \t\n");
            if (u_first != std::string::npos)
            {
                throw std::runtime_error("Syntax error: Could not parse statement."
                                         + script::diagnose_unparsable(complete_stmt));
            }
        }

        if (state->auto_run)
        {
            _pImpl->_n->run(state->deduction_mode != DeductionMode::Off, false, false, true);
        }
    }
    catch (std::exception& ex)
    {
        throw std::runtime_error("Error in " + std::string(whole_stmt ? "statement" : "line")
                                 + " \"" + reported + "\": " + ex.what());
    }
}

void console::Interactive::import_file(const std::string& file) const
{
    _pImpl->_command_executor->import_file(file);
}

// Delegation method
void console::Interactive::Impl::process_command(const std::vector<std::string>& cmd, const std::vector<std::string>& sources)
{
    _command_executor->execute(cmd, sources);

    // During the execution of a session script, the reset operation
    // remains pending until the loop responsible for reading it has
    // stopped (see ReplState::reading_session_script).
    if (_repl_state->reset_requested && !_repl_state->reading_session_script)
    {
        _repl_state->reset_requested = false;
        reset_reasoning();
    }
}

void console::Interactive::run(const bool print_deductions, const bool export_derivations, const bool suppress_repetition) const
{
    _pImpl->_n->run(print_deductions, export_derivations, suppress_repetition);
}

std::string console::Interactive::get_lang() const
{
    return _pImpl->_n->get_lang();
}

void console::Interactive::add_default(const std::string& line) const
{
    // Read as process() reads a command line: starting at its initial
    // non-whitespace character, which must be the dot belonging to a command.
    std::vector<std::string> cmd;
    const std::size_t        first = zelph::string::first_non_whitespace(line);
    if (first != std::string::npos && line[first] == '.') cmd = zelph::string::tokenize_quoted(line.substr(first));

    try
    {
        if (_pImpl->_command_executor->apply_default(cmd) == CommandExecutor::DefaultScope::Engine)
            _pImpl->_engine_defaults.push_back(cmd);
    }
    catch (const std::exception& e)
    {
        throw std::invalid_argument("'" + line + "' cannot be a default: " + e.what());
    }
}

void console::Interactive::set_prompt_available(const bool available) const
{
    _pImpl->_repl_state->prompt_available = available;
    _pImpl->_n->set_deduction_notice(announces_withheld(*_pImpl->_repl_state));
}

std::string console::Interactive::prompt_text() const
{
    if (is_accumulating()) return {};
    return _pImpl->full_prompt();
}

std::string console::Interactive::continuation_prompt_text() const
{
    if (!is_accumulating()) return {};

    // Nothing that alters the prompt can run while a statement remains in the
    // process of being read, thus the prompt that would be displayed at this
    // moment is the one the statement initially started under.
    const std::size_t width = string::utf8::codepoint_count(_pImpl->full_prompt());
    return std::string(width > 2 ? width - 2 : 0, '.') + "> ";
}

void console::Interactive::report_timing(const std::chrono::nanoseconds elapsed) const
{
    switch (_pImpl->_repl_state->timer_mode)
    {
    case TimerMode::Off:
        return;
    case TimerMode::Auto:
        if (elapsed < kReplTimingThreshold) return;
        break;
    case TimerMode::On:
        break;
    }
    log("-- " + format_duration(elapsed) + " --");
}

std::string console::Interactive::Impl::full_prompt() const
{
    const auto& state = _repl_state;

    std::string prompt = _n->get_lang();

    // Only where something was ACTUALLY withheld, and by the most recent run:
    // a mark that is always on says no more than the mode does, and the mode
    // is what the user just typed. `.deductions focus` is deliberately not
    // marked -- there the notice already says it, in words.
    if (marks_withheld_in_prompt(state->deduction_mode)
        && _n->deductions_withheld() > 0)
        prompt += "+";

    prompt += state->auto_run ? "> " : "-> ";
    return prompt;
}

void console::Interactive::set_output_handler(io::OutputHandler output) const
{
    _pImpl->_n->set_output_handler(std::move(output));
}

void console::Interactive::out(const std::string& text, bool newline) const
{
    _pImpl->_n->emit(io::OutputChannel::Out, text, newline);
}

void console::Interactive::err(const std::string& text, bool newline) const
{
    _pImpl->_n->emit(io::OutputChannel::Error, text, newline);
}

void console::Interactive::log(const std::string& text, bool newline) const
{
    _pImpl->_n->emit(io::OutputChannel::Diagnostic, text, newline);
}

void console::Interactive::prompt(const std::string& text, bool newline) const
{
    _pImpl->_n->emit(io::OutputChannel::Prompt, text, newline);
}

std::string console::Interactive::take_last_graph_html() const
{
    return std::exchange(_pImpl->_repl_state->last_graph_html_path, std::string{});
}

#ifdef PROVIDE_C_INTERFACE
console::Interactive interactive;

extern "C" void zelph_process_c(const char* line, size_t len)
{
    if (len > 0)
    {
        std::string l(line, 0, len);
        interactive.process(l);
    }
}

extern "C" void zelph_run()
{
    interactive.run(true, false, false);
}
#endif
