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

#include "network/reasoning.hpp"
#include "string/iri.hpp"

#include <algorithm>
#include <optional>
#include <ostream>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

using namespace zelph;

namespace
{
    // The nodes that a name represents within languages other than `lang`,
    // arranged in sequence by language to ensure a message listing them
    // appears identically each time.
    std::vector<std::pair<std::string, network::Node>> named_elsewhere(const network::Zelph& z, const std::string& name, const std::string& lang)
    {
        std::vector<std::string> languages = z.get_languages();
        std::sort(languages.begin(), languages.end());

        std::vector<std::pair<std::string, network::Node>> found;
        for (const std::string& other : languages)
        {
            if (other == lang) continue;
            if (const network::Node nd = z.get_node(name, other); nd != 0) found.emplace_back(other, nd);
        }
        return found;
    }

    // "node 13 in 'zelph'", "node 20 in 'de' and node 13 in 'zelph'".
    std::string list_holders(const std::vector<std::pair<std::string, network::Node>>& holders)
    {
        std::string s;
        for (std::size_t i = 0; i < holders.size(); ++i)
        {
            if (i > 0) s += i + 1 == holders.size() ? " and " : ", ";
            s += "node " + std::to_string(holders[i].second) + " in '" + holders[i].first + "'";
        }
        return s;
    }
}

namespace zelph::console
{
    void CommandExecutor::Impl::cmd_lang(const std::vector<std::string>& cmd)
    {
        if (cmd.size() > 2) throw std::runtime_error("Usage: .lang [code]");

        if (cmd.size() < 2)
        {
            _n->out_stream() << "The current language is '" << _n->get_lang() << "'" << std::endl;
        }
        else
        {
            _n->set_lang(cmd[1]);
        }
    }

    void CommandExecutor::Impl::cmd_name(const std::vector<std::string>& cmd)
    {
        require_full_graph_mode(".name");
        if (cmd.size() < 3 || cmd.size() > 4)
            throw std::runtime_error("Command .name: Invalid arguments. Usage: .name <node> <new_name>  or  .name <node> <lang> <new_name>");

        const std::string& name_in_current_lang = cmd[1];
        const std::string& name_in_target_lang  = cmd.size() == 3 ? cmd[2] : cmd[3];
        std::string        current_lang         = _n->get_lang();
        std::string        target_lang          = cmd.size() == 3 ? _n->lang() : cmd[2];

        // The node might be a blank node, represented in the same way a
        // statement writes one. The new name cannot be: a token starting
        // with "_:" denotes a blank node wherever it stands bare, and a
        // name with that spelling must be enclosed in quotes. Without these
        // two refusals, the subsequent branches would create a name or a
        // named node from a blank token for which the graph holds no
        // corresponding node.
        const std::size_t new_name = cmd.size() - 1;
        if (network::Node blank = 0; blank_argument(name_in_current_lang, 1, blank) && blank == 0)
            throw std::runtime_error("Unknown node '" + name_in_current_lang + "'");
        if (network::Node blank = 0; blank_argument(name_in_target_lang, new_name, blank))
            throw std::runtime_error("Command .name: '" + name_in_target_lang + "' is a blank node and not a name. A name of this spelling is written in quotes.");

        // The node may also be written as an IRI, enclosed in angle
        // brackets or prefixed with a prefix in force, and then refers to
        // the node that the namespace table maps that IRI to. Where the
        // branches below would create a node with that name, or assign
        // that name to the node that holds the new one, they do so using
        // what the table produces from the IRI: for `zelph:lt` under
        // `.lang zelph` that is the name the token always was, and under
        // any other language it remains the engine's node.
        //
        // The new name is a name in every case. With a prefix, it is the
        // text it is; enclosed in angle brackets, it is rejected, because
        // a node gets an IRI as its name in the language "<iri>", where
        // the name is the IRI excluding the brackets.
        std::optional<network::Zelph::IriName> node_iri;
        std::string                            node_iri_text;
        if (network::Node found = 0; iri_argument(name_in_current_lang, 1, found, &node_iri_text)) node_iri = _n->map_iri(node_iri_text);

        // A message that pairs the node with a language names a node
        // accessed via an IRI using the name and the language assigned to
        // it by the table: the token as it was entered serves as a name
        // for that node in no language.
        const std::string& shown_name = node_iri ? node_iri->name : name_in_current_lang;
        const std::string& shown_lang = node_iri ? node_iri->language : current_lang;
        if (new_name >= _sources.size() || _sources[new_name] == name_in_target_lang)
            if (!name_in_target_lang.empty() && name_in_target_lang.front() == '<' && string::iri_span_length(name_in_target_lang, 0) == name_in_target_lang.size())
                throw std::runtime_error("Command .name: '" + name_in_target_lang + "' is an IRI and not a name. A node gets an IRI as its name in the language \"<iri>\", without the brackets: .name "
                                         + name_in_current_lang + " <iri> " + name_in_target_lang.substr(1, name_in_target_lang.size() - 2));

        network::Node node_in_current_lang = resolve_node(name_in_current_lang, current_lang);
        network::Node node_in_target_lang  = resolve_node(name_in_target_lang, target_lang, new_name, true);

        if (current_lang == target_lang)
        {
            // In this case, name_in_current_lang is strictly interpreted as the old name that we use to reference
            // the existing node. It does not make sense to support creating a new node in this mode.
            if (node_in_current_lang == 0)
            {
                // A node bearing a name in a different language still
                // exists, yet the message "does not exist" sent the user to
                // check for a spelling mistake. The name is searched for
                // solely in the current language, meaning access to that
                // node is via its id or the specific language in question.
                const auto elsewhere = named_elsewhere(*_n, name_in_current_lang, current_lang);
                if (elsewhere.empty()) throw std::runtime_error("Node '" + name_in_current_lang + "' does not exist");

                const std::string& lang = elsewhere.front().first;
                const std::string  id   = std::to_string(elsewhere.front().second);
                throw std::runtime_error("No node is named '" + name_in_current_lang + "' in the current language '" + current_lang
                                         + "'; the name belongs to " + list_holders(elsewhere) + ". Refer to "
                                         + (elsewhere.size() == 1 ? "that node" : "one of them") + " by its id -- \".name " + id + " "
                                         + name_in_target_lang + "\" names it in '" + current_lang + "', \".name " + id + " " + lang + " "
                                         + name_in_target_lang + "\" renames it in '" + lang + "' -- or switch with \".lang " + lang + "\".");
            }

            // Which node holds the new name is a matter concerning names.
            // Resolved in the same manner as the node parameter, the string
            // "14" represented node 14 when no node bore the label "14", and
            // a name unclaimed by anyone was considered occupied.
            const network::Node holder = _n->get_node(name_in_target_lang, target_lang);

            if (holder == node_in_current_lang)
            {
                // Renaming a node to the name it already carries. Refusing
                // it complained about the node itself -- "Name 'a' is
                // already in use by node 11" where 11 IS 'a'.
                _n->out("Node '" + name_in_current_lang + "' already has this name in language '" + target_lang + "'.", true);
            }
            else if (holder != 0 && network::Zelph::is_var(holder) && !network::Zelph::is_var(node_in_current_lang))
            {
                // A rule's VARIABLE holds the name. Refusing here told the
                // user something the engine does not believe -- names are
                // not unique per language among variables, every statement
                // makes a fresh one -- and the advice ("remove the other
                // node") named a node whose removal damages the rule.
                //
                // What the parser does with the same collision is the
                // answer: the atom takes the lookup over, the variable keeps
                // its own display name, and nothing merges (a variable and a
                // non-variable cannot). merge_on_conflict is therefore off;
                // with it on, the merge machinery would refuse the merge it
                // is not being asked for.
                _n->set_name(node_in_current_lang, name_in_target_lang, target_lang, false);
                _n->out("Name '" + name_in_target_lang + "' was the display name of a variable. Node '"
                            + name_in_current_lang + "' carries it now; the variable keeps rendering under it.",
                        true);
            }
            else if (holder != 0 && network::Zelph::is_var(holder))
            {
                // Both serve as variables. A variable is associated with
                // the statement that quantifies it, meaning that merging
                // two would result in one rule's variable being another
                // rule's, and the name remains purely for display purposes
                // on both.
                throw std::runtime_error("Name '" + name_in_target_lang + "' is the display name of a variable, and '" + name_in_current_lang
                                         + "' is a variable as well. Merging them would make the variable of one statement the "
                                           "variable of another, so nothing was changed.");
            }
            else
            {
                // Another node holding the name is the same thing under a
                // second name, and the pair merges -- the pathway between
                // languages has always done this, yet this one refused with
                // "Names are unique per language", guidance that neither a
                // core node nor a user intending the merge could follow.
                // set_name refuses what cannot be merged and explains the
                // reason: a core node's spelling, two core nodes, a variable
                // alongside a non-variable, a collection of a rule's text.
                _n->set_name(node_in_current_lang, name_in_target_lang, target_lang, true);
            }
        }
        else if (node_in_current_lang == 0)
        {
            if (node_in_target_lang == 0)
            {
                // Rejected before any creation. The refusal in set_name came
                // only after the node had been created, and the node remained
                // under its name in the current language, subsequently
                // obstructing the process of assigning a name to the
                // vocabulary node.
                _n->refuse_vocabulary_rename(0, name_in_target_lang, target_lang);
                _n->refuse_reserved_name(0, name_in_target_lang, target_lang);
                node_in_current_lang = node_iri ? _n->iri(node_iri_text) : _n->node(name_in_current_lang);
                _n->set_name(node_in_current_lang, name_in_target_lang, target_lang, true);

                // The newly created node has the same name as a node from a
                // different language, a fact that the user who intended the
                // other node must be aware of: the message alone read as
                // though the name were free.
                //
                // A node written as an IRI is created under the name and in
                // the language assigned by the namespace table, and the
                // message names both; no other node is that IRI.
                std::string note;
                if (node_iri)
                {
                    _n->out("Node '" + node_iri->name + "' ('" + node_iri->language + "') / '" + name_in_target_lang + "' ('" + target_lang + "') does not exist yet in either language => created it.", true);
                    return;
                }
                if (const auto elsewhere = named_elsewhere(*_n, name_in_current_lang, current_lang); !elsewhere.empty())
                    note = " Note: '" + name_in_current_lang + "' also names " + list_holders(elsewhere) + "; the node created here is a different one.";
                _n->out("Node '" + name_in_current_lang + "' ('" + current_lang + "') / '" + name_in_target_lang + "' ('" + target_lang + "') does not exist yet in either language => created it." + note, true);
            }
            else if (node_iri)
            {
                _n->set_name(node_in_target_lang, node_iri->name, node_iri->language, true);

                // The node is now the one that the table maps the IRI onto,
                // and looking the IRI up records the row through which the
                // mapping occurs, just as creating the node via the table
                // does: a saved network then brings that row along.
                (void)_n->find_iri(node_iri_text);
                _n->out("Node '" + name_in_target_lang + "' ('" + target_lang + "') exists, assigned name '" + node_iri->name + "' in '" + node_iri->language + "'.", true);
            }
            else
            {
                _n->set_name(node_in_target_lang, name_in_current_lang, current_lang, true);
                _n->out("Node '" + name_in_target_lang + "' ('" + target_lang + "') exists, assigned name '" + name_in_current_lang + "' in '" + current_lang + "'.", true);
            }
        }
        else if (node_in_target_lang == 0)
        {
            _n->set_name(node_in_current_lang, name_in_target_lang, target_lang, true);
            _n->out("Node '" + shown_name + "' ('" + shown_lang + "') exists, assigned name '" + name_in_target_lang + "' in '" + target_lang + "'.", true);
        }
        else if (node_in_current_lang == node_in_target_lang)
        {
            // The alias is already in place, which is what running the same
            // script a second time looks like: a .name line that established
            // the alias once resolves to the SAME node from both sides now.
            // The merge branch below then announced "are different nodes =>
            // Merging them" about one node merging with itself -- a script
            // re-imported into a live session reported a structural repair
            // that never happened. The same mistake the same-language branch
            // above already answers for a plain rename.
            _n->out("Node '" + shown_name + "' ('" + shown_lang + "') is already the node named '"
                        + name_in_target_lang + "' in '" + target_lang + "'.",
                    true);
        }
        else if ((node_iri || name_in_current_lang == _n->get_name(node_in_current_lang, current_lang, false)) && name_in_target_lang == _n->get_name(node_in_target_lang, target_lang, false))
        {
            // Announced once it has happened: set_name refuses the merges it
            // is unable to perform, and a prior announcement had been
            // displayed above the refusal, as though the merge had already
            // been executed.
            _n->set_name(node_in_current_lang, name_in_target_lang, target_lang, true);
            _n->out("Node '" + shown_name + "' ('" + shown_lang + "') / '" + name_in_target_lang + "' ('" + target_lang + "') have the requested names, but are different nodes => Merging them.", true);
        }
        else
        {
            throw std::runtime_error("Node '" + shown_name + "' ('" + shown_lang + "') / '" + name_in_target_lang + "' ('" + target_lang + "') exists in both languages as different nodes => did not do anything)");
        }
    }

    void CommandExecutor::Impl::cmd_delname(const std::vector<std::string>& cmd)
    {
        require_full_graph_mode(".delname");
        if (cmd.size() < 2 || cmd.size() > 3)
            throw std::runtime_error("Command .delname: Invalid arguments. Usage: .delname <node|id> [lang]");

        network::Node nd = resolve_single_node(cmd[1], true); // prioritize ID

        std::string target_lang = _n->lang();
        if (cmd.size() == 3)
        {
            target_lang = cmd[2];
        }

        _n->remove_name(nd, target_lang);

        _n->out("Removed name of node " + std::to_string(nd) + " in language '" + target_lang + "' (if it existed).", true);
    }
}
