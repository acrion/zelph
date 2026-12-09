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

#include "repl_state.hpp"

#include <cstddef>
#include <functional>
#include <memory>
#include <string>
#include <vector>

// Forward declarations to avoid heavy includes in the header
namespace zelph
{
    namespace io
    {
        class DataManager;
    }
    class ScriptEngine;
    namespace network
    {
        class Reasoning;
    }
}

namespace zelph::console
{
    /**
     * @brief Handles the execution of dot-commands (e.g., .help, .load, .run).
     *
     * This class encapsulates the logic for all interactive commands to keep
     * the main Interactive class clean. It uses the Pimpl idiom.
     */
    class CommandExecutor
    {
    public:
        using LineProcessor = std::function<void(const std::string&)>;

        /**
         * @brief Constructs the executor with references to the system components.
         *
         * @param reasoning Pointer to the reasoning network (must remain valid).
         * @param script_engine Pointer to the script engine (must remain valid).
         * @param repl_state Shared REPL state used for mode flags and buffers.
         * @param line_processor Callback to process a raw line (used for .import recursion).
         */
        CommandExecutor(zelph::network::Reasoning* reasoning,
                        zelph::ScriptEngine*       script_engine,
                        std::shared_ptr<ReplState> repl_state,
                        LineProcessor              line_processor);

        ~CommandExecutor();

        /**
         * @brief Executes a command.
         * @param cmd The tokenized command arguments (e.g., {".help", "load"}).
         */
        void execute(const std::vector<std::string>& cmd);

        /// As above, plus each token in the form the PARSER needs -- with
        /// the quotes the tokenizer stripped put back. Only `.explain` and
        /// the prune commands use it: they hand a token back to the parser,
        /// and by then nothing else records what was quoted.
        void execute(const std::vector<std::string>& cmd, const std::vector<std::string>& sources);

        // Dispatch whatever is still half-read: an unterminated keyword
        // block, zelph statement or Janet block. Called at the end of an
        // imported script AND at end of input, because both are the point
        // where "waiting for more lines" turns into "there are none".
        void finish_input();

        // Declares a prefix for the document associated with the line
        // being processed, just as the `.prefix` command does, and hands
        // the engine the prefixes that are in force at that line
        // (publish_prefixes): following a declaration, and each time the
        // line being read belongs to a different document or the engine is
        // a new one.
        void declare_prefix(const std::string& prefix, const std::string& iri);
        void publish_prefixes() const;

        // What a default of the process is a setting of: of the engine, which
        // .new creates afresh, or of the session, which .new keeps.
        enum class DefaultScope
        {
            Engine,
            Session
        };

        // Runs a setting command as a default of the process
        // (`zelph --default`, Interactive::add_default) and says what it is a
        // setting of. The command is drawn from a fixed list of setting
        // commands and carries the value it sets, except in the case of a
        // toggle, which stands alone; it produces no output, as no one entered
        // it. While executing, a command with its own default to set sets that
        // one: .node-map-load-factor and .explain-budget then give the engine
        // the value to which their argument `default` returns henceforth.
        // Throws for a command not in the list, for one missing its value, and
        // whatever the command itself throws.
        DefaultScope apply_default(const std::vector<std::string>& cmd);

        // Throws when the session holds a partial load, naming `name` as
        // what was refused: the check of each command that removes graph
        // content, for a binding that also removes it or tells what a
        // removal would take or leave.
        void require_full_graph_mode(const std::string& name) const;

        /**
         * @brief Imports a zelph script file, processing it line by line.
         *
         * Suspends auto-run for the duration of the import and triggers a silent
         * run afterwards if auto-run was active. Optionally sets script arguments
         * accessible via :args in Janet.
         *
         * @param file UTF-16 path to the .zph file.
         * @param args Optional script arguments (accessible as :args in Janet).
         * @param role Module (a library load, the default) or Session (a file
         *        named on the command line, run as if it had been typed). See
         *        ScriptRole in repl_state.hpp for what the two differ in.
         * @param lines_done Session only: the number of lines at the start of
         *        the file that have already executed, enabling reading to
         *        continue following a `.new` (refer to
         *        ReplState::reading_session_script).
         * @return The number of lines executed, calculated beginning at the
         *         file’s start.
         */
        std::size_t import_file(const std::string&              file,
                                const std::vector<std::string>& args       = {},
                                ScriptRole                      role       = ScriptRole::Module,
                                std::size_t                     lines_done = 0) const;

        // Imports the module rdf for the engine, which asks for it before the
        // namespace table of a network is first asked about an IRI or given a
        // row (Zelph::set_namespace_preparation): as `.import rdf` imports it,
        // without the line that announces the file, but from the standard
        // library alone, and not at all when the module, or one providing its
        // id, has already been imported. Answers whether the table is prepared,
        // which it is not during the import of a module providing the id. The
        // engine asks in the middle of a line -- a statement, a command, a call
        // from Janet, a rule under construction -- so the module's lines run
        // alongside that line: what the line has collected and not yet run, the
        // variables of its statement or block, the reader of an open `%`
        // expression, the arguments of the script, and its input capture are
        // set aside meanwhile and restored, the run that auto-run owes a module
        // is left to the line, and the quiet pass of a `?` line does not
        // silence the module.
        bool import_rdf();

        // Non-copyable due to internal state references
        CommandExecutor(const CommandExecutor&)            = delete;
        CommandExecutor& operator=(const CommandExecutor&) = delete;

    private:
        class Impl;
        std::unique_ptr<Impl> _pImpl;
    };
}
