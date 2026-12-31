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

#include "script/command_executor_impl.hpp"

#include "chrono/stopwatch.hpp"
#include "io/bin_inspect.hpp"
#include "io/data_manager.hpp"
#include "network/reasoning.hpp"
#include "platform/platform_utils.hpp"
#include "repl_state.hpp"
#include "script/script_engine.hpp"
#include "string/iri.hpp"
#include "string/node_to_string.hpp"
#include "string/string_utils.hpp"
#include "versions.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <limits>
#include <map>
#include <optional>
#include <ostream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

using namespace zelph;

// The first of `variants` in the first directory of the zelph standard
// library that holds one of them (platform::get_standard_library_paths), or
// an empty text.
static std::string find_in_standard_library(const std::vector<std::filesystem::path>& variants)
{
    for (const auto& base : platform::get_standard_library_paths())
    {
        for (const auto& v : variants)
        {
            std::error_code             ec;
            const std::filesystem::path candidate = base / v;
            if (std::filesystem::is_regular_file(candidate, ec)) return candidate.string();
        }
    }
    return {};
}

// Resolve a script reference for .import and command-line scripts.
// Resolution order:
//   1. the path as given (absolute, or relative to the current working
//      directory), with the ".zph" extension being optional
//   2. the zelph standard library directories (see
//      platform::get_standard_library_paths), same extension rule
// ".zph" scripts are fed line by line through the REPL pipeline; ".janet"
// scripts are executed as whole Janet programs (see
// ScriptEngine::run_janet_script). The ".janet" extension must be spelled
// out; a bare name still resolves to ".zph".
//
// What the two roles differ in is what an unknown EXTENSION means.
// `.import` names a MODULE, and there the name is the whole interface: a
// ".json" behind it is a mistake worth refusing before the file is fed to the
// parser line by line. A script named on the COMMAND LINE is a file the user
// pointed at, and by the conventions of every other interpreter its name is
// none of our business -- a `#!/usr/bin/env zelph` script is normally called
// `report` or `check-facts`, not `check-facts.zph`, and refusing `zelph
// build.tool` while accepting `zelph build` helped nobody. So a session
// script that EXISTS runs, whatever it is called; the extension then only
// picks the runner.
static std::string resolve_script_path(const std::string& raw, const zelph::console::ScriptRole role)
{
    namespace fs = std::filesystem;

    if (role == zelph::console::ScriptRole::Session)
    {
        std::error_code ec;
        if (fs::is_regular_file(raw, ec)) return raw;
    }

    const std::string ext = fs::path(raw).extension().string();
    if (!ext.empty() && ext != ".zph" && ext != ".janet")
        throw std::runtime_error("Script '" + raw + "': only '.zph' and '.janet' scripts can be imported (the '.zph' extension may be omitted)");

    std::vector<fs::path> variants;
    variants.emplace_back(raw);
    if (ext.empty())
        variants.emplace_back(raw + ".zph");

    for (const auto& v : variants)
    {
        std::error_code ec;
        if (fs::is_regular_file(v, ec)) return v.string();
    }

    if (!fs::path(raw).is_absolute())
    {
        if (std::string found = find_in_standard_library(variants); !found.empty()) return found;
    }

    throw std::runtime_error("Script '" + raw + "' not found (searched the given path and the zelph standard library; see '.help .import')");
}

// Default module ID of a script: the lowercase filename stem, e.g.
// "binary-arithmetic" for /path/binary-arithmetic.zph. ASCII lowercasing
// is sufficient -- module IDs are file names under the script author's
// control.
static std::string default_module_id(const std::string& resolved_path)
{
    return string::to_lower_ascii(std::filesystem::path(resolved_path).stem().string());
}

// Collect the module IDs a .zph script registers: its default ID plus
// every ID declared by a ".provides" line. The pre-scan runs BEFORE the
// script is executed, so substitutability works in both directions: a
// script whose .provides alias is already claimed by an alternative
// implementation is skipped without loading anything. Convention:
// .provides belongs at the top of a script (the scan is line-based and
// would also pick up a ".provides" line inside a Janet block).
static std::vector<std::string> scan_module_ids(const std::string& resolved)
{
    std::vector<std::string> ids;
    ids.push_back(default_module_id(resolved));

    std::ifstream stream(resolved);
    for (std::string line; std::getline(stream, line);)
    {
        const std::vector<std::string> parts = zelph::string::tokenize_quoted(line);
        if (parts.size() >= 2 && parts[0] == ".provides")
        {
            for (size_t i = 1; i < parts.size(); ++i)
                ids.push_back(string::to_lower_ascii(parts[i]));
        }
    }
    return ids;
}

namespace zelph::console
{
#ifndef __EMSCRIPTEN__
    std::vector<uint32_t> CommandExecutor::Impl::parse_chunk_index_list(const std::string& value, const std::string& label)
    {
        std::vector<uint32_t> indices;
        if (value.empty() || value == "-" || value == "none")
        {
            return indices;
        }

        std::stringstream stream(value);
        std::string       token;
        while (std::getline(stream, token, ','))
        {
            if (token.empty())
            {
                continue;
            }
            const auto first_non_space = token.find_first_not_of(" \t");
            if (first_non_space != std::string::npos)
            {
                const auto last_non_space = token.find_last_not_of(" \t");
                token                     = token.substr(first_non_space, last_non_space - first_non_space + 1);
            }
            if (token.empty())
            {
                continue;
            }
            if (token == "-" || token == "none")
            {
                throw std::runtime_error("Invalid chunk selector '" + token + "' in " + label);
            }

            try
            {
                size_t pos = 0;
                if (token[0] == '-')
                {
                    throw std::runtime_error("");
                }
                uint64_t parsed = std::stoull(token, &pos, 10);
                if (pos != token.size())
                {
                    throw std::runtime_error("");
                }
                if (parsed > std::numeric_limits<uint32_t>::max())
                {
                    throw std::runtime_error("");
                }
                uint32_t index = static_cast<uint32_t>(parsed);
                indices.push_back(index);
            }
            catch (...)
            {
                throw std::runtime_error("Invalid chunk index '" + token + "' in " + label);
            }
        }

        return indices;
    }
#endif

#ifndef __EMSCRIPTEN__
    std::vector<uint64_t> CommandExecutor::Impl::parse_node_id_list(const std::string& value, const std::string& label)
    {
        std::vector<uint64_t> ids;
        if (value.empty() || value == "-" || value == "none")
        {
            return ids;
        }

        std::stringstream stream(value);
        std::string       token;
        while (std::getline(stream, token, ','))
        {
            if (token.empty())
            {
                continue;
            }
            const auto first_non_space = token.find_first_not_of(" \t");
            if (first_non_space != std::string::npos)
            {
                const auto last_non_space = token.find_last_not_of(" \t");
                token                     = token.substr(first_non_space, last_non_space - first_non_space + 1);
            }
            if (token.empty())
            {
                continue;
            }
            if (token == "-" || token == "none")
            {
                throw std::runtime_error("Invalid node-route selector '" + token + "' in " + label);
            }

            try
            {
                size_t pos = 0;
                if (token[0] == '-')
                {
                    throw std::runtime_error("");
                }
                uint64_t id = std::stoull(token, &pos, 10);
                if (pos != token.size())
                {
                    throw std::runtime_error("");
                }
                ids.push_back(id);
            }
            catch (...)
            {
                throw std::runtime_error("Invalid node ID '" + token + "' in " + label);
            }
        }

        return ids;
    }
#endif

    std::size_t CommandExecutor::Impl::import_file(const std::string& file, const std::vector<std::string>& args, const ScriptRole role, const std::size_t lines_done, const bool announced) const
    {
        // Resolve against the working directory first, then the standard
        // library ('.zph' extension optional). This also covers scripts
        // passed on the command line (Interactive::process_file ends up
        // here), so `zelph examples/english` works like `.import`.
        const std::string resolved = resolve_script_path(file, role);

        // A file named on the command line is a SESSION: it runs the way the
        // same lines would run if they were typed or piped in. Everything
        // this function does to find and prepare the file is shared; what is
        // skipped below are the three suppressions that make a MODULE a
        // library load rather than a session. See ScriptRole.
        const bool as_module = role == ScriptRole::Module;

        // A partial view is incomplete, so a script that ADDS to it deserves a
        // word -- but most scripts only define things. Which of the two it is
        // shows in the node count, and that is also the honest measure: it
        // counts what actually reached the graph, not what the file looks
        // like. Blocking .import outright instead made the layered query
        // languages unusable on a partial view (`.import sparql` after
        // `.load-partial`), while protecting nothing: every operation that
        // would be wrong on an incomplete graph -- inference, pruning,
        // cleanup, renaming, saving -- is refused on its own, from Janet as
        // well, and a plain typed statement was always allowed.
#ifndef __EMSCRIPTEN__
        const bool warn_about_writes = _repl_state && _repl_state->partial_load_mode
                                    && _repl_state->import_depth == 0;
#else
        const bool warn_about_writes = false; // no partial loading in the wasm build
#endif
        const network::Node nodes_before = warn_about_writes ? _n->count() : 0;

        std::vector<std::string> module_ids;

        // Import guard for .zph scripts (Janet scripts are runnable programs
        // that may legitimately be executed repeatedly, e.g. with different
        // arguments -- they are exempt).
        if (std::filesystem::path(resolved).extension() != ".janet")
        {
            module_ids              = scan_module_ids(resolved);
            const std::string& self = module_ids.front(); // default ID

            for (const auto& id : module_ids)
            {
                const auto it = _repl_state->imported_module_ids.find(id);
                if (it == _repl_state->imported_module_ids.end()) continue;

                if (it->second == self)
                {
                    // Plain re-import of the same script.
                    _n->diagnostic_stream() << "Skipping already imported " << resolved << std::endl;
                }
                else if (_repl_state->import_depth == 0)
                {
                    // The user explicitly asked for THIS script, but an
                    // alternative implementation already claimed the ID. The
                    // request is not carried out, so the session that follows
                    // is not the one that was asked for -- and this path
                    // throws nothing, which is why the failure has to be
                    // recorded here rather than left to a catch.
                    _repl_state->failed = true;
                    _n->error("Warning: skipping import of '" + file + "': module ID '" + id
                                  + "' is already provided by '" + it->second + "'",
                              true);
                }
                else
                {
                    // Nested import: an alternative provider being present is
                    // the intended substitution mechanism -- inform, don't warn.
                    _n->diagnostic_stream() << "Skipping " << resolved << ": module ID '" << id
                                            << "' is already provided by '" << it->second << "'" << std::endl;
                }
                return 0;
            }

            // Register BEFORE executing: a second import request -- including an
            // import cycle -- terminates immediately.
            for (const auto& id : module_ids)
                _repl_state->imported_module_ids.emplace(id, self);
        }

        // ... and release the claim again unless the import runs to
        // completion. A script that threw halfway used to keep its IDs, so
        // importing it again after the fix reported "Skipping already
        // imported" and did nothing: the only way out was .new. What is left
        // behind now is what the lines before the error did, and the next
        // attempt runs.
        //
        // During the execution of the import, the default ID is listed as
        // under way, which a load that replaces the graph reads (see
        // load_into_session).
        struct ModuleIdClaim
        {
            ReplState&                      state;
            const std::vector<std::string>& ids;
            bool                            committed = false;

            ModuleIdClaim(ReplState& s, const std::vector<std::string>& i)
                : state(s)
                , ids(i)
            {
                if (!ids.empty()) state.modules_importing.push_back(ids.front());
            }

            ~ModuleIdClaim()
            {
                if (!ids.empty()) state.modules_importing.pop_back();
                if (committed) return;
                for (const auto& id : ids)
                    state.imported_module_ids.erase(id);
            }
        } module_id_claim{*_repl_state, module_ids};

        // A script file constitutes a standalone document: a blank node
        // label appearing on one of its lines represents the node
        // associated with that label inside the file, regardless of whether
        // the file serves as a module or a session script, and of which
        // file or session imports it. Its identity is the file IRI
        // corresponding to its canonical path, ensuring that the same file
        // produces identical nodes across every run, unless a line of the
        // file sets another with `.identity`.
        //
        // The IRI is generated upon the first label requesting it, and by
        // then, a line within the file may have already altered the working
        // directory: a path specified relatively is converted to absolute
        // at this point, while it still leads to the file being opened.
        // Converted to absolute at the first label, a script that had
        // changed the directory beforehand assigned its labels the identity
        // of a file located elsewhere, resulting in nodes different from
        // those of the same script named by its absolute path.
        //
        // The file also brings its own prefixes: the ones in force for
        // its lines are the ones it declares, and the engine receives
        // them when the reading enters the file, and again those of the
        // document around it when the reading leaves.
        struct DocumentScope
        {
            ReplState&  state;
            const Impl& executor;
            std::string absolute;
            DocumentScope(ReplState& s, const Impl& e, const std::string& file, const bool resumed)
                : state(s)
                , executor(e)
            {
                const std::filesystem::path path = platform::path_from_utf8(file);
                if (path.is_relative())
                {
                    std::error_code             ec;
                    const std::filesystem::path made = std::filesystem::absolute(path, ec);
                    if (!ec) absolute = platform::to_utf8(made.u8string());
                }

                // The lines behind a `.new` in a session script keep the
                // identity the file possessed before it
                // (ReplState::resumed_identity).
                state.documents.push_back({absolute.empty() ? std::string_view(file) : std::string_view(absolute),
                                           resumed ? std::move(state.resumed_identity) : std::string(),
                                           resumed ? std::move(state.resumed_prefixes) : std::map<std::string, std::string>()});
                state.resumed_identity.clear();
                state.resumed_prefixes.clear();
                executor.publish_prefixes();
            }
            ~DocumentScope()
            {
                if (state.reset_requested)
                {
                    state.resumed_identity = std::move(state.documents.back().identity);
                    state.resumed_prefixes = std::move(state.documents.back().prefixes);
                }
                state.documents.pop_back();
                executor.publish_prefixes();
            }
        } document_scope{*_repl_state, *this, resolved, !as_module && lines_done != 0};

        // The three suppressions that make a module a LIBRARY LOAD, each held
        // by an optional guard so that a session script simply does not take
        // it. What each of them costs a session is written where it is built.
        //
        // Nesting depth: suppresses the input echo inside imported scripts and
        // distinguishes direct from nested import requests (see the guard
        // above). For a session it would remove the echo -- and the echo is
        // also what records the node a bare `.node`, `.mermaid` or `.explain`
        // falls back to, which is why those answered "no previous output node
        // available" for `zelph script.zph` and worked for `zelph < script.zph`.
        struct ImportDepthGuard
        {
            ReplState* state;
            explicit ImportDepthGuard(ReplState* s) : state(s)
            {
                if (state) ++state->import_depth;
            }
            ~ImportDepthGuard()
            {
                if (state) --state->import_depth;
            }
        } depth_guard{as_module ? _repl_state.get() : nullptr};

        // Auto-run: a module is run once when it has been read in full, a
        // session after every line, exactly as when the lines are typed.
        std::optional<AutoRunSuspender> suspend;
        if (as_module) suspend.emplace(_repl_state);

        // Input capture: what a statement mentions becomes an anchor of the
        // deduction focus. Suppressed for a module, because a library's own
        // definitions are not what the user is looking at. Suppressing it for
        // a session left the default filter without a single anchor, so it
        // removed EVERY deduction: `zelph script.zph > log` wrote an empty
        // file for a script whose piped twin printed its whole derivation.
        //
        // RAII so the exception path releases suppression too; the depth
        // counter in suppress_input_capture keeps nested imports correct.
        struct CaptureSuppressor
        {
            network::Reasoning* n;
            explicit CaptureSuppressor(network::Reasoning* r) : n(r)
            {
                if (n) n->suppress_input_capture(true);
            }
            ~CaptureSuppressor()
            {
                if (n) n->suppress_input_capture(false);
            }
        } capture_guard{as_module ? _n : nullptr};

        // Language: the .lang of a module governs its own lines and ends
        // with them. Previously, it remained active past the import, meaning
        // a module could not name its vocabulary in a fixed language
        // without also shifting the importer into that language. A session
        // keeps its .lang, just as typed lines do. RAII once more, ensuring
        // that a module terminating due to an error gives the language back
        // as well.
        struct ModuleLanguage
        {
            network::Reasoning* n;
            std::string         importer;
            bool                restored = false;
            explicit ModuleLanguage(network::Reasoning* r)
                : n(r)
                , importer(r ? r->get_lang() : std::string())
            {
            }
            void restore()
            {
                if (n && !restored) n->set_lang(importer);
                restored = true;
            }
            ~ModuleLanguage() { restore(); }
        } module_language{as_module ? _n : nullptr};

        // A session announces itself only where the name it was given is not
        // the file it found -- `zelph english` running the standard library's
        // example, `zelph report` running `report.zph`. A piped session prints
        // no such line, and the point of a session script is that it reads
        // like one; but which file a resolved NAME turned into is the one
        // thing the log could not otherwise be asked afterwards.
        if (as_module)
        {
            if (announced) _n->diagnostic_stream() << "Importing file " << resolved << "..." << std::endl;
        }
        else if (resolved != file && lines_done == 0)
            _n->diagnostic_stream() << "Running " << resolved << "..." << std::endl;

        std::size_t lines_run = lines_done;

        if (std::filesystem::path(resolved).extension() == ".janet")
        {
            // Janet scripts are executed as whole programs with janet CLI
            // semantics: fresh environment, relative imports like (use ./foo)
            // resolve against the script's directory, and a main function -
            // if defined - is called with the script path followed by args.
            // Runs inside the Janet event loop, so ev/... (threads, channels,
            // timers) is fully supported. set_script_args is not needed here:
            // the runner injects the args into the script's environment.
            _script_engine->run_janet_script(resolved, args);
        }
        else
        {
            _script_engine->set_script_args(args);

            std::ifstream stream(resolved);
            if (stream.fail()) throw std::runtime_error("Could not open file '" + resolved + "'");

            struct SessionReading
            {
                ReplState* state;
                explicit SessionReading(ReplState* s) : state(s)
                {
                    if (state) state->reading_session_script = true;
                }
                ~SessionReading()
                {
                    if (state) state->reading_session_script = false;
                }
            } session_reading{as_module ? nullptr : _repl_state.get()};

            bool        reset_pending = false;
            std::size_t line_number   = 0;
            for (std::string line_utf8; std::getline(stream, line_utf8);)
            {
                if (line_number++ < lines_done) continue;

                _process_line_callback(line_utf8);
                ++lines_run;

                // `.quit` ends a session script where it stands, the way it
                // ends a piped one. It used to be a silent no-op in a file:
                // the command table registers it as an empty handler because
                // the REPL loop intercepts the line itself, and no other loop
                // was looking. A module ignores it -- a library that stops the
                // session it is being loaded into would be a surprising thing.
                if (_repl_state->quit_requested)
                {
                    if (!as_module) break;
                    _repl_state->quit_requested = false;
                }

                // A `.new` pertaining to the session: this loop operates
                // within the executor that the reset supersedes, thus the
                // caller performs it and calls again for the remaining lines
                // (see ReplState::reading_session_script). Within a module,
                // a `.new` is disallowed, hence only a session reaches this
                // point.
                if (!as_module && _repl_state->reset_requested)
                {
                    reset_pending = true;
                    break;
                }
            }

            // Whatever is still being read gets removed upon reset, just as it
            // is when `.new` is received through standard input.
            if (!reset_pending) finish_input();
        }

        module_id_claim.committed = true;

        // The module postponed the session's inference run until its own
        // end. Since that run and its output belong to the importer, the
        // language is restored before it.
        module_language.restore();

        if (warn_about_writes && _n->count() > nodes_before)
        {
            _n->error("WARNING: '" + file + "' added " + std::to_string(_n->count() - nodes_before)
                          + " node(s) to a partial view.\n"
                            "  Inference over them is blocked (.run), and the adjacency-index cache is\n"
                            "  disabled for this session because the graph no longer matches its file.",
                      true);
        }

        // A module that suspended an active auto-run owes the session the one
        // run it postponed. A session ran after every line already.
        if (suspend && suspend->was_active())
        {
            _n->run(_repl_state->deduction_mode != DeductionMode::Off, false, false, true);
        }

        return lines_run;
    }

    bool CommandExecutor::Impl::import_rdf()
    {
        // A module that provides the id rdf takes the place of rdf, and the
        // table counts as prepared once that module is fully imported: while it
        // is being imported, it may register its rows after the IRI that asks,
        // and a module that fails releases its claim on the id, so the next IRI
        // imports rdf.
        if (const auto claim = _repl_state->imported_module_ids.find("rdf"); claim != _repl_state->imported_module_ids.end())
            return std::find(_repl_state->modules_importing.begin(), _repl_state->modules_importing.end(), claim->second) == _repl_state->modules_importing.end();

        // The module comes from the standard library alone, where .import
        // looks after the working directory: a file named rdf.zph in the
        // working directory would otherwise run without anyone importing it.
        // A script that replaces the module imports one that provides the id
        // rdf before its first IRI.
        const std::string module = find_in_standard_library({"rdf", "rdf.zph"});
        if (module.empty())
        {
            std::string searched;
            for (const auto& directory : platform::get_standard_library_paths())
                searched += (searched.empty() ? "" : ", ") + platform::to_utf8(directory.u8string());
            throw std::runtime_error("The first IRI of a network imports the module rdf from the zelph standard library, and no directory of the library holds it: searched "
                                     + searched + ". ZELPH_STDLIB names a directory that is searched first.");
        }

        // What the line has collected and not yet run would otherwise be
        // taken up by the module's lines: a command that brings the first IRI
        // can stand inside an open `%` block or an unfinished statement, and
        // the module's `%` would then close that block and run what it holds.
        // The switch of auto-run is off meanwhile, so that the module owes no
        // run in the middle of the line; the line runs at its end, as usual.
        struct LineAside
        {
            ReplState&  state;
            ScriptMode  script_mode;
            std::string janet_buffer;
            bool        accumulating_inline_janet;
            std::string zelph_buffer;
            bool        accumulating_zelph;
            bool        accumulating_keyword;
            std::string active_keyword;
            std::string keyword_buffer;
            bool        keyword_prev_blank;
            bool        auto_run;

            explicit LineAside(ReplState& s)
                : state(s)
                , script_mode(std::exchange(s.script_mode, ScriptMode::Zelph))
                , janet_buffer(std::exchange(s.janet_buffer, {}))
                , accumulating_inline_janet(std::exchange(s.accumulating_inline_janet, false))
                , zelph_buffer(std::exchange(s.zelph_buffer, {}))
                , accumulating_zelph(std::exchange(s.accumulating_zelph, false))
                , accumulating_keyword(std::exchange(s.accumulating_keyword, false))
                , active_keyword(std::exchange(s.active_keyword, {}))
                , keyword_buffer(std::exchange(s.keyword_buffer, {}))
                , keyword_prev_blank(std::exchange(s.keyword_prev_blank, false))
                , auto_run(std::exchange(s.auto_run, false))
            {
            }
            ~LineAside()
            {
                state.script_mode               = script_mode;
                state.janet_buffer              = std::move(janet_buffer);
                state.accumulating_inline_janet = accumulating_inline_janet;
                state.zelph_buffer              = std::move(zelph_buffer);
                state.accumulating_zelph        = accumulating_zelph;
                state.accumulating_keyword      = accumulating_keyword;
                state.active_keyword            = std::move(active_keyword);
                state.keyword_buffer            = std::move(keyword_buffer);
                state.keyword_prev_blank        = keyword_prev_blank;
                state.auto_run                  = auto_run;
            }
            LineAside(const LineAside&)            = delete;
            LineAside& operator=(const LineAside&) = delete;
        } const line{*_repl_state};

        // What the line captured as input before the IRI stays its own: the
        // import of a module would discard it (suppress_input_capture), and
        // the deductions derived from the line would no longer be shown.
        struct CaptureHeld
        {
            network::Reasoning* n;
            bool                capturing;
            ~CaptureHeld() { n->resume_input_capture(capturing); }
        } const capture{_n, _n->hold_input_capture()};

        // The quiet pass of a `?` line drops what the output says, and what
        // the module says belongs to the session: the note on the rows it
        // leaves out reaches the handler that the pass replaced.
        struct OutputHeard
        {
            network::Reasoning* n;
            io::OutputHandler   quiet;
            bool                heard = false;
            OutputHeard(network::Reasoning* r, const io::OutputHandler& replaced) : n(r)
            {
                if (!replaced) return;
                quiet = n->get_output_handler();
                n->set_output_handler(replaced);
                heard = true;
            }
            ~OutputHeard()
            {
                if (heard) n->set_output_handler(std::move(quiet));
            }
            OutputHeard(const OutputHeard&)            = delete;
            OutputHeard& operator=(const OutputHeard&) = delete;
        } const output{_n, _repl_state->quieted_output};

        _script_engine->set_line_aside([&]
                                       { import_file(module, {}, ScriptRole::Module, 0, false); });
        return true;
    }

#ifndef __EMSCRIPTEN__
    // Runs a load operation, and when substituting the graph -- also
    // partially, before a failure -- fails to maintain awareness of what the
    // session layer preserves from the old graph: the variables currently
    // named by the Janet block, whose ids the newly loaded graph might
    // reassign to different nodes, which a later symbol could then claim;
    // the compiled nets, whose constituent neurons are identified by node
    // IDs; the node that was last printed, to which .node and .explain
    // revert; and the import registry, whose modules had written into the
    // vanished graph, causing the next .import to execute them again. A
    // module currently undergoing import retains its claim: its lines
    // following the load are integrated into the loaded graph, and the claim
    // serves to terminate an import cycle. A dump imported instead of being
    // read from the cache extends the graph and leaves all of this
    // alone.
    void CommandExecutor::Impl::load_into_session(const std::function<void()>& load)
    {
        const std::uint64_t epoch      = _n->graph_epoch();
        const auto          forget_old = [&]
        {
            if (_n->graph_epoch() == epoch) return;
            _script_engine->clear_scoped_variables();
            _script_engine->discard_compiled_nets();
            string::reset_last_node();

            const auto& importing = _repl_state->modules_importing;
            std::erase_if(_repl_state->imported_module_ids, [&importing](const auto& entry)
                          { return std::find(importing.begin(), importing.end(), entry.second) == importing.end(); });
        };

        try
        {
            load();
        }
        catch (...)
        {
            forget_old();
            throw;
        }
        forget_old();
    }

    void CommandExecutor::Impl::cmd_load(const std::vector<std::string>& cmd)
    {
        if (cmd.size() < 2) throw std::runtime_error("Command .load: Missing bin or json file name");
        if (cmd.size() > 2) throw std::runtime_error("Command .load: Unknown argument after file name");

        if (_repl_state->auto_run)
        {
            _repl_state->auto_run = false;
            _n->out("Auto-run has been disabled, as every .load disables it: inference after each input line can be slow on a loaded network. Use .auto-run to enable it again.", true);
        }

        if (cmd.size() == 2)
        {
            chrono::StopWatch watch;
            watch.start();

            // This detects if it's Wikidata (json/bz2 OR bin with source) or Generic (bin only)
            _data_manager = io::DataManager::create(_n, cmd[1]);
            load_into_session([this]
                              { _data_manager->load(); });
            _repl_state->partial_load_mode   = false;
            _repl_state->partial_load_source = "";

            // The import completed successfully, so the session continues
            // using the network that was requested. What is missing is the
            // `.bin` file that `.load` of a dump generates alongside it, and a
            // caller that reads solely the exit status -- a Makefile rule
            // whose target is that file -- received 0 even though the file was
            // never written.
            if (_data_manager->cache_save_failed()) _repl_state->failed = true;

            // A cache that failed after its header left a portion of itself in
            // the graph, with the dump subsequently integrated into the
            // remaining segment: the session continues with a graph that is
            // neither the original cache nor the imported dump.
            if (_data_manager->cache_read_incomplete()) _repl_state->failed = true;

            watch.stop();
            _n->diagnostic(" Time needed for loading/importing: " + watch.format(), true);
        }
        else
        {
            throw std::runtime_error("Command .load: You need to specify one argument: the *.bin or *.json file to import");
        }
    }
#endif

#ifndef __EMSCRIPTEN__
    void CommandExecutor::Impl::cmd_load_partial(const std::vector<std::string>& cmd)
    {
        if (cmd.size() < 2)
            throw std::runtime_error("Command .load-partial: Missing .bin file name or manifest");

        const std::string& first_arg          = cmd[1];
        bool               use_manifest       = !first_arg.ends_with(".bin");
        std::string        source_or_manifest = first_arg;
        std::string        source_bin_override;
        std::string        shard_root;

        if (!use_manifest && !std::filesystem::exists(first_arg))
        {
            throw std::runtime_error("Command .load-partial: Cannot open input file '" + first_arg + "'");
        }

        network::Zelph::BinChunkSelection selection;
        bool                              meta_only = false;

        for (size_t i = 2; i < cmd.size(); ++i)
        {
            const std::string& arg = cmd[i];
            if (arg == "meta-only")
            {
                meta_only = true;
                continue;
            }

            auto eq = arg.find('=');
            if (eq == std::string::npos)
            {
                throw std::runtime_error("Command .load-partial: Unknown argument '" + arg + "'");
            }

            std::string key   = arg.substr(0, eq);
            std::string value = arg.substr(eq + 1);

            if (key == "left")
            {
                selection.left          = parse_chunk_index_list(value, "left");
                selection.left_explicit = true;
            }
            else if (key == "right")
            {
                selection.right          = parse_chunk_index_list(value, "right");
                selection.right_explicit = true;
            }
            else if (key == "nameOfNode" || key == "name")
            {
                selection.nameOfNode            = parse_chunk_index_list(value, "nameOfNode");
                selection.name_of_node_explicit = true;
            }
            else if (key == "nodeOfName" || key == "node-name")
            {
                selection.nodeOfName            = parse_chunk_index_list(value, "nodeOfName");
                selection.node_of_name_explicit = true;
            }
            else if (key == "values")
            {
                selection.values          = parse_chunk_index_list(value, "values");
                selection.values_explicit = true;
            }
            else if (key == "route-node" || key == "route_node")
            {
                selection.route_nodes          = parse_node_id_list(value, "route-node");
                selection.route_nodes_explicit = true;
            }
            else if (key == "route-name" || key == "route_name")
            {
                selection.route_name          = value;
                selection.route_name_explicit = true;
            }
            else if (key == "route-lang" || key == "route_lang")
            {
                selection.route_lang = value;
            }
            else if (key == "manifest")
            {
                use_manifest       = true;
                source_or_manifest = value;
            }
            else if (key == "source-bin" || key == "source_bin")
            {
                source_bin_override = value;
            }
            else if (key == "shard-root" || key == "shard_root")
            {
                shard_root = value;
            }
            else
            {
                throw std::runtime_error("Command .load-partial: Unknown selector '" + key + "'");
            }
        }

        if (use_manifest && source_bin_override.empty() && first_arg.ends_with(".bin"))
        {
            source_bin_override = first_arg;
        }

        if ((selection.route_nodes_explicit || selection.route_name_explicit) && !use_manifest)
        {
            throw std::runtime_error("Command .load-partial: route selectors require manifest mode");
        }

        if (selection.route_name_explicit && selection.route_lang.empty())
        {
            throw std::runtime_error("Command .load-partial: route-name requires route-lang=<lang>");
        }

        if (meta_only)
        {
            selection = {};
        }

        if (_repl_state->auto_run)
        {
            _repl_state->auto_run = false;
            _n->out("Auto-run has been disabled due to partial loading.", true);
        }

        chrono::StopWatch watch;
        watch.start();
        load_into_session([&]
                          {
            if (use_manifest)
            {
                _n->load_from_manifest(source_or_manifest, selection, shard_root, source_bin_override, meta_only);
            }
            else
            {
                _n->load_from_file(source_or_manifest, selection, meta_only);
            } });
        watch.stop();

        _data_manager                    = nullptr;
        _repl_state->partial_load_mode   = true;
        _repl_state->partial_load_source = source_or_manifest;
        _n->out("WARNING: partial/incomplete graph loaded; reasoning, pruning, cleanup, and destructive edits are blocked.", true);
        _n->diagnostic(" Time needed for partial loading: " + watch.format(), true);
    }
#endif

#ifndef __EMSCRIPTEN__
    void CommandExecutor::Impl::cmd_stat_file(const std::vector<std::string>& cmd)
    {
        if (cmd.size() != 2) throw std::runtime_error("Command .stat-file requires exactly one argument: the input .bin file");

        const std::string& filename     = cmd[1];
        io::BinHeaderStats stats        = io::read_bin_header_stats(".stat-file", filename);
        uint64_t           total_chunks = static_cast<uint64_t>(stats.left_chunk_count)
                                        + static_cast<uint64_t>(stats.right_chunk_count)
                                        + static_cast<uint64_t>(stats.name_of_node_count)
                                        + static_cast<uint64_t>(stats.node_of_name_count)
                                        + static_cast<uint64_t>(stats.annotation_count)
                                        + static_cast<uint64_t>(stats.value_count);

        _n->out_stream() << "Serialized File Statistics:" << std::endl;
        _n->out_stream() << "------------------------" << std::endl;
        _n->out_stream() << "File: " << filename << std::endl;
        _n->out_stream() << "File Size: " << stats.file_size_bytes << " bytes" << std::endl;
        _n->out_stream() << "Left Chunks: " << stats.left_chunk_count << std::endl;
        _n->out_stream() << "Right Chunks: " << stats.right_chunk_count << std::endl;
        _n->out_stream() << "Name-of-Node Chunks: " << stats.name_of_node_count << std::endl;
        _n->out_stream() << "Node-of-Name Chunks: " << stats.node_of_name_count << std::endl;
        // Only a file that includes the section reports it, as .index-file
        // does.
        if (stats.annotation_count != 0) _n->out_stream() << "Annotation Chunks: " << stats.annotation_count << std::endl;
        if (stats.value_count != 0) _n->out_stream() << "Value Chunks: " << stats.value_count << std::endl;
        _n->out_stream() << "Total Chunks: " << total_chunks << std::endl;
        // Below the lines that scripts read, ensuring they remain unchanged.
        // A load sizes the node map from a directory that matches, refuses a
        // file whose directory does not match, and reserves nothing for a
        // file lacking one.
        if (!stats.has_directory)
        {
            _n->out_stream() << "Chunk Directory: none" << std::endl;
        }
        else if (stats.directory_deviations.empty())
        {
            _n->out_stream() << "Chunk Directory: matches the file" << std::endl;
        }
        else
        {
            constexpr std::size_t shown = 8;
            _n->out_stream() << "Chunk Directory: does not match the file" << std::endl;
            for (std::size_t i = 0; i < stats.directory_deviations.size() && i < shown; ++i)
                _n->out_stream() << "  " << stats.directory_deviations[i] << std::endl;
            if (stats.directory_deviations.size() > shown)
                _n->out_stream() << "  and " << stats.directory_deviations.size() - shown << " more" << std::endl;
        }
        _n->out_stream() << "------------------------" << std::endl;
        // The counts come from the header; nothing here read a chunk. That is
        // the point on an 88 GB file, but it also means a file lacking a
        // chunk directory that stops after the header still reports them.
        // .index-file walks the chunks and is what fails on such a file.
        _n->out_stream() << "(declared by the header; use .index-file to verify the chunks)" << std::endl;
    }
#endif

#ifndef __EMSCRIPTEN__
    void CommandExecutor::Impl::cmd_index_file(const std::vector<std::string>& cmd)
    {
        if (cmd.size() != 3) throw std::runtime_error("Command .index-file requires exactly two arguments: the input .bin file and output .json file");

        io::BinIndexData data = io::read_bin_index_data(".index-file", cmd[1]);
        io::write_bin_index_json(data, cmd[2]);
        _n->out("Wrote byte-offset index to " + cmd[2], true);
    }
#endif

    void CommandExecutor::Impl::cmd_licenses(const std::vector<std::string>& cmd)
    {
        if (cmd.size() != 1) throw std::runtime_error("Command .licenses takes no arguments");

        std::istringstream stream(zelph::get_version_description());
        std::string        line;

        while (std::getline(stream, line))
        {
            // Wir überspringen leere Zeilen am Ende nicht,
            // aber std::getline verwirft das '\n'.
            _n->out(line, true);
        }
    }

    void CommandExecutor::Impl::cmd_timer(const std::vector<std::string>& cmd)
    {
        if (cmd.size() > 2) throw std::runtime_error("Usage: .timer [on|off|auto]");

        if (cmd.size() == 2)
        {
            if (cmd[1] == "auto")
                _repl_state->timer_mode = TimerMode::Auto;
            else if (cmd[1] == "on")
                _repl_state->timer_mode = TimerMode::On;
            else if (cmd[1] == "off")
                _repl_state->timer_mode = TimerMode::Off;
            else
                throw std::runtime_error("Usage: .timer [on|off|auto]");
        }

        const TimerMode mode = _repl_state->timer_mode;
        _n->out(std::string("Timer: ") + (mode == TimerMode::Auto ? "auto" : mode == TimerMode::On ? "on"
                                                                                                   : "off"),
                true);
    }

#ifndef __EMSCRIPTEN__
    void CommandExecutor::Impl::cmd_save(const std::vector<std::string>& cmd)
    {
        require_full_graph_mode(".save");
        if (cmd.size() != 2)
            throw std::runtime_error("Command .save requires exactly one argument: the output file (must end with .bin)");

        const std::string& file = cmd[1];
        if (!file.ends_with(".bin"))
            throw std::runtime_error("Command .save: filename must end with '.bin'");

        // A `=>` fact written by zelph/fact or zelph_fact undergoes
        // verification prior to a save, just as it does before a run
        // (Reasoning::settle_fact_rules): a save within the block that wrote
        // it, or a zelph_save before the next run, wrote a rule still in force
        // to the file unchecked, and a load read it back as a rule already
        // present in the graph, which no subsequent validation eliminates. A
        // refusal is the error of the save, and nothing is written.
        if (const std::string refused = _n->settle_fact_rules(); !refused.empty()) throw std::runtime_error(refused);

        _n->save_to_file(file);
        _n->diagnostic("Saved network to " + file, true);
    }
#endif

#ifndef __EMSCRIPTEN__
    void CommandExecutor::Impl::cmd_save_predicates(const std::vector<std::string>& cmd)
    {
        require_full_graph_mode(".save-predicates");
        if (cmd.size() < 3)
            throw std::runtime_error("Command .save-predicates requires an output file (.bin) and at least one predicate");

        const std::string& file = cmd[1];
        if (!file.ends_with(".bin"))
            throw std::runtime_error("Command .save-predicates: filename must end with '.bin'");

        // A slice carries the rules over its predicates, so the raw `=>` facts
        // are validated first, just as with .save: a .save-predicates line in
        // a module that the block imports wrote a rule still in force and
        // stored it in the file without verification, and a load retrieved it
        // as a rule the graph already held.
        if (const std::string refused = _n->settle_fact_rules(); !refused.empty()) throw std::runtime_error(refused);

        // A predicate is a NODE, and a fact is a node, so a fact can be a
        // predicate -- `.list-predicate-usage` lists `a p b` among the
        // predicates and `S (a p b) O` answers its facts. Naming one here has
        // to work too, or the listing shows a slice you cannot cut. The
        // parenthesised form is what the renderer prints and what `.explain`,
        // `.node` and the prune commands already take; the tokenizer splits it
        // on whitespace, so the run from "(" to its closing ")" is regrouped
        // and resolved as one pattern.
        std::vector<network::Node> predicates;
        for (size_t i = 2; i < cmd.size(); ++i)
        {
            if (!cmd[i].empty() && cmd[i].front() == '(')
            {
                int    depth = 0;
                size_t end   = i;
                for (; end < cmd.size(); ++end)
                {
                    for (const char c : cmd[end])
                    {
                        if (c == '(')
                            ++depth;
                        else if (c == ')')
                            --depth;
                    }
                    if (depth <= 0) break;
                }

                if (depth != 0 || end >= cmd.size())
                    throw std::runtime_error("Command .save-predicates: unbalanced parentheses in the predicate pattern");

                const std::vector<std::string> group(cmd.begin() + static_cast<long>(i), cmd.begin() + static_cast<long>(end) + 1);

                // The offset has to travel with the group. pattern_code reads
                // the ORIGINAL tokens out of _sources to recover what the
                // tokenizer quoted, indexing them by `first + i` -- and
                // resolve_node_or_fact hardcodes first = 1, which is right for
                // a command whose pattern starts immediately after its name
                // and wrong here, where the file path stands between them. It
                // built a pattern out of the path and the first two tokens.
                const network::Node nd = resolve_explain_pattern(group, i);
                if (nd == 0 || !_n->exists(nd))
                {
                    std::string shown;
                    for (const auto& token : group)
                        shown += (shown.empty() ? "" : " ") + token;
                    throw std::runtime_error("Command .save-predicates: '" + shown
                                             + "' denotes no node of this network");
                }
                predicates.push_back(nd);
                i = end;
                continue;
            }

            const network::Node nd = resolve_node(cmd[i], _n->lang(), i);
            if (nd == 0)
                throw std::runtime_error("Command .save-predicates: unknown predicate '" + cmd[i]
                                         + "' in language '" + _n->lang() + "'");
            predicates.push_back(nd);
        }

        size_t       rules = 0;
        const size_t facts = _n->save_predicate_slice(file, predicates, &rules);

        std::string message = "Saved " + std::to_string(facts) + " fact(s) of "
                            + std::to_string(predicates.size()) + " predicate(s)";
        if (rules != 0) message += " and " + std::to_string(rules) + " rule(s)";
        message += " to " + file;
        _n->diagnostic(message, true);
    }
#endif

    void CommandExecutor::Impl::cmd_import(const std::vector<std::string>& cmd) const
    {
        // Deliberately NOT gated by require_full_graph_mode: see import_file.
        if (cmd.size() < 2) throw std::runtime_error("Command .import: Missing script path");
        // Tokens after the script path are passed to the script as arguments.
        import_file(cmd[1], std::vector<std::string>(cmd.begin() + 2, cmd.end()));
    }

    // The identity of the document to which the line of the command
    // belongs, considered as a document of blank nodes: within a script
    // file, that of the file itself, from this line onward to the end,
    // and otherwise that of the session (ReplState::documents,
    // ReplState::session_identity). A module thus names its blank nodes
    // independently of its storage location, and leaves the identity of
    // the session that imports it as it was, just as its `.lang` leaves
    // the language of that session. Without an argument, the command
    // shows the identity currently in force for its line.
    void CommandExecutor::Impl::cmd_identity(const std::vector<std::string>& cmd)
    {
        if (cmd.size() > 2) throw std::runtime_error("Command .identity: expected at most one argument. Usage: .identity [iri]");

        if (cmd.size() < 2)
        {
            _n->out_stream() << "The current identity is '" << document_identity(*_repl_state) << "'" << std::endl;
            return;
        }

        if (_repl_state->documents.empty())
            _repl_state->session_identity = cmd[1];
        else
            _repl_state->documents.back().identity = cmd[1];
    }

    // The prefixes currently in force for the line being read are handed
    // to the engine, which expands a prefixed name through them and prints
    // a name in quotes that would otherwise be read as a prefixed name.
    void CommandExecutor::Impl::publish_prefixes() const
    {
        const std::map<std::string, std::string>& declared = prefixes_in_force(*_repl_state);
        _n->set_declared_prefixes(network::Zelph::Prefixes(declared.begin(), declared.end()));
    }

    // A declaration belongs to the document corresponding to its line:
    // inside a script file it is active from that line onward until the
    // file's end, and on a line of the session for the rest of the
    // session (ReplState::documents, ReplState::session_prefixes). A
    // prefix may be declared again, and thereafter refers to the new IRI
    // starting from that line. The four predeclared prefixes keep their
    // IRIs: whatever zelph prints using one of them must be read back as
    // the identical node in every script.
    void CommandExecutor::Impl::declare_prefix(const std::string& prefix, const std::string& iri)
    {
        if (prefix.empty())
            throw std::runtime_error("The empty prefix cannot be declared: it applies behind \"^^\" only, in the datatype of a literal, and this engine does not read literals yet.");
        if (!string::is_prefix_name(prefix))
            throw std::runtime_error("\"" + prefix + "\" cannot be a prefix: a prefix begins with a letter, continues with letters, digits, \"_\", \"-\" and \".\", "
                                                     "and does not end with \".\", as Turtle writes one.");
        if (!string::is_absolute_iri(iri))
            throw std::runtime_error("\"" + iri + "\" is not an absolute IRI: a prefix stands for the beginning of one, which starts with a scheme and a colon, as in \"http://example.org/\", "
                                                  "and holds no blank, no control character and none of < > \" { } | ^ ` \\.");

        for (const string::PredeclaredPrefix& known : string::predeclared_prefixes)
        {
            if (known.prefix != prefix) continue;
            if (known.iri == iri) return;
            throw std::runtime_error("The prefix \"" + prefix + ":\" is predeclared in every script and stands for <" + std::string(known.iri) + ">; it cannot be declared for another IRI.");
        }

        prefixes_in_force(*_repl_state)[prefix] = iri;
        publish_prefixes();
    }

    // `.prefix ex: <http://example.org/>` declares a prefix, `.prefix ex:`
    // shows what one represents, and `.prefix` by itself displays all prefixes
    // in force for its line, with the predeclared ones appearing first.
    void CommandExecutor::Impl::cmd_prefix(const std::vector<std::string>& cmd)
    {
        static const std::string usage = "Usage: .prefix [<prefix>: [<IRI>]], for example .prefix ex: <http://example.org/>";
        if (cmd.size() > 3) throw std::runtime_error("Command .prefix: expected at most two arguments. " + usage);

        const std::map<std::string, std::string>& declared = prefixes_in_force(*_repl_state);
        if (cmd.size() == 1)
        {
            for (const string::PredeclaredPrefix& known : string::predeclared_prefixes)
                _n->out_stream() << known.prefix << ": <" << known.iri << ">" << std::endl;
            for (const auto& [prefix, iri] : declared)
                _n->out_stream() << prefix << ": <" << iri << ">" << std::endl;
            return;
        }

        if (cmd[1].empty() || cmd[1].back() != ':') throw std::runtime_error("Command .prefix: a prefix is written with its colon, as in \"ex:\". " + usage);
        const std::string prefix = cmd[1].substr(0, cmd[1].size() - 1);

        if (cmd.size() == 2)
        {
            for (const string::PredeclaredPrefix& known : string::predeclared_prefixes)
            {
                if (known.prefix != prefix) continue;
                _n->out_stream() << known.prefix << ": <" << known.iri << ">" << std::endl;
                return;
            }
            const auto found = declared.find(prefix);
            if (found == declared.end()) throw std::runtime_error("Command .prefix: the prefix \"" + cmd[1] + "\" is not declared. " + usage);
            _n->out_stream() << found->first << ": <" << found->second << ">" << std::endl;
            return;
        }

        const std::string& written = cmd[2];
        if (written.size() < 2 || written.front() != '<' || written.back() != '>')
            throw std::runtime_error("Command .prefix: the IRI is written between angle brackets. " + usage);
        declare_prefix(prefix, string::read_iri_reference(std::string_view(written).substr(1, written.size() - 2)));
    }

    void CommandExecutor::Impl::cmd_provides(const std::vector<std::string>& cmd)
    {
        if (cmd.size() < 2) throw std::runtime_error("Command .provides: missing module ID");

        // Inside an imported script this is effectively a no-op: import_file
        // pre-scans .provides lines and registers the IDs before execution
        // (attributed to the script's default ID). The command still needs a
        // handler so the line is not rejected -- and interactively it claims
        // an ID directly, which blocks all scripts providing that ID.
        for (size_t i = 1; i < cmd.size(); ++i)
        {
            const std::string id = string::to_lower_ascii(cmd[i]);
            _repl_state->imported_module_ids.emplace(id, id);
        }
    }
}
