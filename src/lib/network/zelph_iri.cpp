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
#include "zelph_impl.hpp"

#include <algorithm>
#include <mutex>
#include <shared_mutex>
#include <stdexcept>
#include <thread>
#include <utility>

using namespace zelph::network;

namespace
{
    // The namespace of the engine's own vocabulary, which is what the
    // predeclared prefix "zelph:" denotes.
    std::string_view engine_namespace()
    {
        for (const zelph::string::PredeclaredPrefix& declared : zelph::string::predeclared_prefixes)
            if (declared.prefix == "zelph") return declared.iri;
        return {};
    }

    // Each network holds from the outset a row that assigns to every name
    // in the engine's vocabulary -- such as the comparison `zelph:lt` --
    // an IRI, ensuring that the prefix "zelph:" always points to the same
    // node regardless of the session language. The engine requires this,
    // even without any module, because the prefix is predeclared.
    NamespaceRow engine_row()
    {
        return {std::string(engine_namespace()), "zelph", "zelph:", "[A-Za-z0-9-]+"};
    }

    // Whether a namespace lies within the namespace of the engine's
    // vocabulary, which holds the engine's row and no other: a row with a
    // longer namespace would take IRIs away from the engine's row.
    bool within_engine_namespace(const std::string_view iri_namespace)
    {
        return iri_namespace.starts_with(engine_namespace());
    }

    std::string described(const NamespaceRow& row)
    {
        return "language '" + row.language + "', name prefix '" + row.name_prefix + "', pattern '" + row.pattern + "'";
    }

    // The engine's row is never noted (RowState::recordable): every
    // network holds it, so no file needs to carry it along.
    void note_mapped(const NamespaceTable::Entry& entry)
    {
        if (entry.state->recordable && !entry.state->recorded.load(std::memory_order_relaxed)) entry.state->recorded.store(true, std::memory_order_relaxed);
    }

    // The message associated with a name that the engine's prefix
    // reserves, and the message linked to an IRI from the engine's
    // namespace that stands for no name within the engine's vocabulary.
    std::string reserved_name_refusal(const std::string_view name)
    {
        return "\"" + std::string(name)
             + "\" names nothing of the engine's vocabulary: in the language \"zelph\" the prefix \"zelph:\" belongs to the engine, and no script, module or program introduces a name of its own under it.";
    }

    std::string reserved_iri_refusal(const std::string_view iri)
    {
        return "<" + std::string(iri) + "> names nothing of the engine's vocabulary: the namespace <" + std::string(engine_namespace())
             + "> and its prefix \"zelph:\" belong to the engine, and no script, module or program introduces a name of its own there.";
    }

    const char* kind_described(const Zelph::NodeKind kind)
    {
        switch (kind)
        {
        case Zelph::NodeKind::named:
            return "a named node";
        case Zelph::NodeKind::blank:
            return "a blank node";
        case Zelph::NodeKind::literal:
            return "a value node";
        case Zelph::NodeKind::fact:
            return "a statement or a set constant";
        case Zelph::NodeKind::variable:
            return "a variable";
        case Zelph::NodeKind::set_pattern:
        case Zelph::NodeKind::recipe:
        case Zelph::NodeKind::rule_template:
            break;
        }
        return "part of the text of a rule";
    }
}

void Zelph::Impl::reset_namespaces()
{
    auto table = std::make_shared<const NamespaceTable>(NamespaceTable().with_row(NamespaceTable::make_entry(engine_row(), false)));

    std::unique_lock lock(_namespaces_mtx);
    _namespaces = std::move(table);
    _namespaces_prepared.store(false, std::memory_order_relaxed);
}

void Zelph::Impl::enter_recorded_namespaces(std::vector<NamespaceRow> rows)
{
    std::unique_lock lock(_namespaces_mtx);

    NamespaceTable table = *_namespaces;
    for (NamespaceRow& row : rows)
    {
        // The engine's row is the one this engine builds in, regardless
        // of what a file holds for its namespace: a row from a file
        // would lock in the names of the engine's vocabulary for that
        // network.
        if (within_engine_namespace(row.iri_namespace)) continue;

        NamespaceTable::Entry entry;
        try
        {
            entry = NamespaceTable::make_entry(std::move(row));
        }
        catch (const std::invalid_argument& e)
        {
            throw std::runtime_error(std::string("The file records a row of the namespace table that this engine cannot read: ") + e.what());
        }
        entry.state->recorded.store(true, std::memory_order_relaxed);
        table = table.with_row(std::move(entry));
    }
    _namespaces = std::make_shared<const NamespaceTable>(std::move(table));
}

std::shared_ptr<const NamespaceTable> Zelph::namespace_table() const
{
    prepare_namespaces();
    return _pImpl->namespaces();
}

void Zelph::set_namespace_preparation(std::function<bool()> prepare)
{
    _pImpl->_prepare_namespaces = std::move(prepare);
    _pImpl->_preparing_thread   = std::this_thread::get_id();
}

void Zelph::prepare_namespaces() const
{
    Impl& impl = *_pImpl;
    if (impl._namespaces_prepared.load(std::memory_order_relaxed)) return;
    if (!impl._prepare_namespaces || std::this_thread::get_id() != impl._preparing_thread) return;

    // Set before the call, ensuring that the rows the preparation registers
    // and any IRI its module writes ask the table as it stands, rather than
    // calling the preparation once more.
    impl._namespaces_prepared.store(true, std::memory_order_relaxed);
    bool prepared = false;
    try
    {
        prepared = impl._prepare_namespaces();
    }
    catch (...)
    {
        impl._namespaces_prepared.store(false, std::memory_order_relaxed);
        throw;
    }
    if (!prepared) impl._namespaces_prepared.store(false, std::memory_order_relaxed);
}

std::shared_ptr<const NamespaceTable> Zelph::table_for(const std::string_view iri) const
{
    if (!within_engine_namespace(iri)) prepare_namespaces();
    return _pImpl->namespaces();
}

NamespaceTable::Mapping Zelph::map_through(const NamespaceTable& table, const std::string_view iri, std::string& buffer, Node& carrier) const
{
    carrier = 0;

    const NamespaceTable::Mapping mapping = table.map(iri, buffer);
    if (mapping.row == NamespaceTable::no_row) return mapping;

    // An IRI never functions as a core node. The lookup answers a core
    // node for its spelling, which identifies it across every language,
    // and for a name that it carries in the language of the row; in
    // both cases the IRI is named in the IRI language.
    const Node holder = get_node(std::string(mapping.name), std::string(mapping.language), true);
    if (holder != 0 && _core_names_by_node.count(holder) != 0) return {string::iri_language, iri, NamespaceTable::no_row};

    carrier = holder;
    return mapping;
}

Zelph::IriName Zelph::map_iri(const std::string_view iri) const
{
    const auto                    table = table_for(iri);
    std::string                   buffer;
    Node                          carrier = 0;
    const NamespaceTable::Mapping mapping = map_through(*table, iri, buffer, carrier);
    return {std::string(mapping.language), std::string(mapping.name), mapping.row != NamespaceTable::no_row};
}

void Zelph::require_absolute_iri(const std::string_view iri)
{
    if (!string::is_absolute_iri(iri))
        throw std::invalid_argument("\"" + std::string(iri) + "\" is not an absolute IRI: it has to begin with a scheme and a colon, as in \"http://example.org/a\", "
                                                              "and cannot hold a blank, a control character or one of < > \" { } | ^ ` \\.");
}

Node Zelph::iri(const std::string_view iri)
{
    return iri_node(iri, true);
}

Node Zelph::iri_node(const std::string_view iri, const bool create)
{
    require_absolute_iri(iri);

    const auto                    table = table_for(iri);
    std::string                   buffer;
    Node                          carrier = 0;
    const NamespaceTable::Mapping mapping = map_through(*table, iri, buffer, carrier);

    // An IRI from the engine's namespace is either a name from the
    // engine's vocabulary or nothing: neither the name that its row
    // gives it nor, when the row does not take its local name, the IRI
    // itself becomes a name. A node that a loaded network holds for such
    // an IRI is found.
    if (mapping.row == NamespaceTable::no_row)
    {
        if (!within_engine_namespace(iri)) return create ? node_of_name(std::string(iri), std::string(string::iri_language)) : 0;
        if (const Node existing = get_node(std::string(iri), std::string(string::iri_language), true)) return create ? existing : 0;
        throw std::runtime_error(reserved_iri_refusal(iri));
    }
    if (carrier == 0 && within_engine_namespace(iri) && is_reserved_name(mapping.name, mapping.language)) throw std::runtime_error(reserved_iri_refusal(iri));

    if (!create)
    {
        // What node_of_name refuses for a name it would need to
        // create.
        if (carrier == 0)
        {
            check_node_name(std::string(mapping.name));
            refuse_reserved_name(0, std::string(mapping.name), std::string(mapping.language));
        }
        return 0;
    }

    const Node node = carrier != 0 ? carrier : node_of_name(std::string(mapping.name), std::string(mapping.language));
    note_mapped(table->rows()[mapping.row]);
    return node;
}

bool Zelph::is_reserved_name(const std::string_view name, const std::string_view lang)
{
    return lang == "zelph" && name.starts_with("zelph:") && engine_vocabulary(std::string(name), std::string(lang)) == Vocabulary::none;
}

void Zelph::refuse_reserved_name(const Node node, const std::string& name, const std::string& lang) const
{
    if (!is_reserved_name(name, lang)) return;
    if (node != 0 && get_node(name, lang, true) == node) return;
    throw std::runtime_error(reserved_name_refusal(name));
}

Node Zelph::lookup_iri(const std::string_view iri, const bool note) const
{
    if (!string::is_absolute_iri(iri)) return 0;

    const auto                    table = note ? table_for(iri) : _pImpl->namespaces();
    std::string                   buffer;
    Node                          carrier = 0;
    const NamespaceTable::Mapping mapping = map_through(*table, iri, buffer, carrier);
    if (mapping.row == NamespaceTable::no_row) return get_node(std::string(iri), std::string(string::iri_language), true);

    if (carrier != 0 && note) note_mapped(table->rows()[mapping.row]);
    return carrier;
}

Node Zelph::find_iri(const std::string_view iri) const
{
    return lookup_iri(iri, true);
}

std::string Zelph::iri_of(const Node node) const
{
    if (node_kind(node) != NodeKind::named || _core_names_by_node.count(node) != 0) return {};

    // The IRI of a node depends on every row, so the question is not about
    // a single IRI that could lie within the engine's namespace.
    prepare_namespaces();
    const auto  table = _pImpl->namespaces();
    std::string best;
    const auto  consider = [&](std::string candidate)
    {
        if (best.empty() || candidate < best) best = std::move(candidate);
    };

    // An IRI of the node is one for which the lookup returns the node.
    // Its name in the IRI language is such an IRI unless a row maps the
    // IRI to a name not carried by any core node. Neither the guard of
    // the language nor the registration of a row permits this to occur,
    // but a core node for which this node stood in may give up the name
    // of the row, and the row then maps the IRI to that name once more.
    if (std::string own = get_name(node, std::string(string::iri_language), false); !own.empty())
        if (lookup_iri(own, false) == node) consider(std::move(own));

    // The opposite direction of each row: a name in its language that
    // begins with its prefix and continues with a local name it accepts is
    // the namespace concatenated with that local name, provided that the
    // lookup answers this IRI with the node. A row with a longer namespace
    // may instead take the IRI, and a name containing a character not held
    // by any IRI yields none, whatever the pattern accepts.
    std::vector<std::pair<std::string_view, std::string>> names;
    const auto&                                           rows = table->rows();
    for (std::size_t index = 0; index < rows.size(); ++index)
    {
        const NamespaceRow& row = rows[index].row;

        auto known = std::find_if(names.begin(), names.end(), [&](const auto& entry)
                                  { return entry.first == row.language; });
        if (known == names.end())
        {
            names.emplace_back(row.language, get_name(node, row.language, false));
            known = names.end() - 1;
        }

        const std::string_view name = known->second;
        if (name.empty() || !name.starts_with(row.name_prefix)) continue;

        const std::string_view local = name.substr(row.name_prefix.size());
        if (!rows[index].state->compiled.matches(local)) continue;

        std::string candidate = row.iri_namespace;
        candidate += local;
        if (lookup_iri(candidate, false) == node) consider(std::move(candidate));
    }
    return best;
}

void Zelph::check_iri_name(const std::string& name, const Node node) const
{
    const std::string refusal = "\"" + name + "\" cannot be a name in the language \"" + std::string(string::iri_language) + "\": ";

    if (!string::is_absolute_iri(name)) throw std::runtime_error(refusal + "a name in that language is an absolute IRI, which begins with a scheme and a colon, as in \"http://example.org/a\".");
    if (node != 0 && _core_names_by_node.count(node) != 0) throw std::runtime_error(refusal + "an IRI never names a core node.");
    if (node != 0 && node_kind(node) != NodeKind::named)
        throw std::runtime_error(refusal + "an IRI names a named node, and the node that would get this name is " + kind_described(node_kind(node)) + ".");

    const IriName mapped = map_iri(name);
    if (mapped.through_row)
        throw std::runtime_error(refusal + "the namespace table maps this IRI onto the name \"" + mapped.name + "\" in the language \"" + mapped.language + "\".");
    if (within_engine_namespace(name))
        throw std::runtime_error(refusal + "the namespace <" + std::string(engine_namespace()) + "> and its prefix \"zelph:\" belong to the engine, and no script, module or program introduces a name of its own there.");
}

std::vector<Zelph::SkippedRow> Zelph::displacing_rows(const NamespaceTable& current, const std::vector<NamespaceTable::Entry>& pending, std::vector<bool>& taken) const
{
    // An IRI that a node within the network may possess, with the name
    // through which the node would have it.
    struct Candidate
    {
        std::string iri;
        std::string language;
        std::string name;
        Node        node;
    };
    std::vector<Candidate> candidates;

    // The tables vary only in their pending rows, so they map an IRI
    // differently only if it begins with the namespace of one of them. A
    // node holds such an IRI as its name in the IRI language, or as a name in
    // the language of a recorded row possessing a shorter namespace; a row
    // through which no node was mapped gave the network none. The names are
    // read once for all the pending rows, under their lock, and judged
    // without it, since judging involves looking up names. For a network
    // lacking a name in the IRI language and lacking a recorded row above
    // one of the namespaces, no name is read here.
    {
        // The local names of a recorded row situated beneath a new namespace
        // begin with what the new namespace adds to the recorded one. When
        // the pattern of the recorded row accepts no such local name, as
        // occurs with rows from a single vocabulary, no name from its
        // language is read for that namespace. The recorded rows are grouped
        // by their language, whose names are read only once.
        struct Beneath
        {
            const NamespaceRow*      recorded;
            std::vector<std::string> beginnings;
        };
        std::vector<std::pair<std::string_view, std::vector<Beneath>>> languages;
        for (const NamespaceTable::Entry& entry : current.rows())
        {
            if (!entry.state->recorded.load(std::memory_order_relaxed)) continue;

            const NamespaceRow& recorded = entry.row;
            Beneath             beneath{&recorded, {}};
            for (const NamespaceTable::Entry& row : pending)
            {
                const std::string& iri_namespace = row.row.iri_namespace;
                if (recorded.iri_namespace.size() >= iri_namespace.size() || !iri_namespace.starts_with(recorded.iri_namespace)) continue;

                const std::string_view added = std::string_view(iri_namespace).substr(recorded.iri_namespace.size());
                if (entry.state->compiled.matches_beginning(added)) beneath.beginnings.push_back(recorded.name_prefix + std::string(added));
            }
            if (beneath.beginnings.empty()) continue;

            auto language = std::find_if(languages.begin(), languages.end(), [&](const auto& known)
                                         { return known.first == recorded.language; });
            if (language == languages.end()) language = languages.insert(languages.end(), {recorded.language, {}});
            language->second.push_back(std::move(beneath));
        }

        std::shared_lock lock(_pImpl->_mtx_node_of_name);

        if (const auto names = _pImpl->_node_of_name.find(std::string(string::iri_language)); names != _pImpl->_node_of_name.end())
            for (const auto& [name, node] : names->second)
                for (const NamespaceTable::Entry& row : pending)
                    if (name.starts_with(row.row.iri_namespace))
                    {
                        candidates.push_back({std::string(name), std::string(string::iri_language), std::string(name), node});
                        break;
                    }

        for (const auto& [language, rows] : languages)
        {
            const auto names = _pImpl->_node_of_name.find(std::string(language));
            if (names == _pImpl->_node_of_name.end()) continue;

            for (const auto& [name, node] : names->second)
                for (const Beneath& beneath : rows)
                    if (std::any_of(beneath.beginnings.begin(), beneath.beginnings.end(), [&](const std::string& beginning)
                                    { return name.starts_with(beginning); }))
                        candidates.push_back({beneath.recorded->iri_namespace + std::string(name.substr(beneath.recorded->name_prefix.size())), std::string(language), std::string(name), node});
        }
    }

    // The IRI is associated with a node only when the active table maps it
    // to the name that the node carries.
    std::erase_if(candidates, [&](const Candidate& candidate)
                  {
        std::string                   buffer;
        Node                          carrier = 0;
        const NamespaceTable::Mapping before  = map_through(current, candidate.iri, buffer, carrier);
        return before.language != candidate.language || before.name != candidate.name; });

    // A pending row maps an IRI onto another name when it is the row with
    // the longest namespace that the IRI begins with in the table holding
    // the taken rows. Such a row is left out, following which a shorter
    // pending row may map the same IRI and is judged in the next round,
    // until a round leaves out nothing.
    taken.assign(pending.size(), true);
    NamespaceTable next = current;
    for (bool again = true; again;)
    {
        again = false;

        next = current;
        for (std::size_t index = 0; index < pending.size(); ++index)
            if (taken[index]) next = next.with_row(pending[index]);

        std::vector<bool> displacing(pending.size(), false);
        for (const Candidate& candidate : candidates)
        {
            std::string                   buffer;
            Node                          carrier = 0;
            const NamespaceTable::Mapping after   = map_through(next, candidate.iri, buffer, carrier);
            if (after.language == candidate.language && after.name == candidate.name) continue;

            std::size_t row = pending.size();
            for (std::size_t index = 0; index < pending.size(); ++index)
                if (taken[index] && candidate.iri.starts_with(pending[index].row.iri_namespace)
                    && (row == pending.size() || pending[index].row.iri_namespace.size() > pending[row].row.iri_namespace.size()))
                    row = index;
            if (row != pending.size()) displacing[row] = true;
        }

        for (std::size_t index = 0; index < pending.size(); ++index)
        {
            if (!displacing[index]) continue;
            taken[index] = false;
            again        = true;
        }
    }

    // A row left out stands against every node whose IRI it would map onto
    // another name within the table that holds the rows taken, just as a single
    // row stands against the network (register_namespace). A round charges an
    // IRI exclusively to the longest row, so the nodes of a shorter row are
    // counted here, among them those of a longer row left out as well.
    std::vector<SkippedRow> skipped;
    for (std::size_t index = 0; index < pending.size(); ++index)
    {
        if (taken[index]) continue;

        const NamespaceTable with = next.with_row(pending[index]);
        SkippedRow           row;
        row.row = pending[index].row;
        for (const Candidate& candidate : candidates)
        {
            if (!candidate.iri.starts_with(row.row.iri_namespace)) continue;

            std::string                   buffer;
            Node                          carrier = 0;
            const NamespaceTable::Mapping after   = map_through(with, candidate.iri, buffer, carrier);
            if (after.language == candidate.language && after.name == candidate.name) continue;

            if (++row.nodes == 1 || candidate.iri < row.first_iri)
            {
                row.first            = candidate.node;
                row.first_iri        = candidate.iri;
                row.carried_language = candidate.language;
                row.carried_name     = candidate.name;
                row.mapped_language  = std::string(after.language);
                row.mapped_name      = std::string(after.name);
            }
        }
        skipped.push_back(std::move(row));
    }
    return skipped;
}

void Zelph::register_namespace(NamespaceRow row)
{
    std::vector<NamespaceRow> rows;
    rows.push_back(std::move(row));
    const std::vector<SkippedRow> skipped = register_namespaces(std::move(rows));
    if (skipped.empty()) return;

    const SkippedRow& refused = skipped.front();
    const auto        named   = [](const std::string& language, const std::string& name)
    {
        return language == string::iri_language ? "the name of the IRI itself in the language \"" + language + "\"" : "the name \"" + name + "\" in the language \"" + language + "\"";
    };
    throw std::runtime_error("The row for the namespace \"" + refused.row.iri_namespace + "\" (" + described(refused.row) + ") is not registered: this network holds "
                             + (refused.nodes == 1 ? "a node whose IRI" : std::to_string(refused.nodes) + " nodes whose IRIs") + " the row would map onto another name. "
                             + (refused.nodes == 1 ? "It is" : "The first of them is") + " <" + refused.first_iri + ">, which carries " + named(refused.carried_language, refused.carried_name)
                             + " and would get " + named(refused.mapped_language, refused.mapped_name)
                             + ". A row has to be registered before the first IRI of its namespace reaches the network: the rows of the module rdf come before the first IRI of a network, "
                               "and a module with rows of its own is imported before the first IRI of its namespaces. Given a list of rows, zelph/namespace leaves out such a row and returns it.");
}

std::vector<Zelph::SkippedRow> Zelph::register_namespaces(std::vector<NamespaceRow> rows)
{
    std::vector<NamespaceTable::Entry> entries;
    entries.reserve(rows.size());
    for (NamespaceRow& row : rows)
    {
        NamespaceTable::Entry entry = NamespaceTable::make_entry(std::move(row));

        if (within_engine_namespace(entry.row.iri_namespace))
        {
            if (entry.row == engine_row()) continue;
            if (entry.row.iri_namespace == engine_namespace())
                throw std::invalid_argument("The namespace \"" + entry.row.iri_namespace + "\" holds the engine's own vocabulary, and its row cannot be replaced.");
            throw std::invalid_argument("The namespace \"" + entry.row.iri_namespace + "\" lies within \"" + std::string(engine_namespace())
                                        + "\", which holds the engine's own vocabulary, and no row is registered within it.");
        }

        for (const NamespaceTable::Entry& earlier : entries)
            if (earlier.row.iri_namespace == entry.row.iri_namespace)
                throw std::invalid_argument("The list holds two rows for the namespace \"" + entry.row.iri_namespace + "\", which has one row in the namespace table.");

        entries.push_back(std::move(entry));
    }
    if (entries.empty()) return {};

    // The session's rows come first, so that a row given here takes the
    // place of an unused one among them, rather than the reverse.
    prepare_namespaces();

    // The names of the network are read without holding the table's lock,
    // ensuring the two locks are never held together. If another
    // registration has replaced the table in the meantime, the rows are
    // judged once more against the new table.
    for (;;)
    {
        const std::shared_ptr<const NamespaceTable> table = _pImpl->namespaces();

        std::vector<NamespaceTable::Entry> pending;
        for (const NamespaceTable::Entry& entry : entries)
        {
            if (const std::size_t at = table->find(entry.row.iri_namespace); at != NamespaceTable::no_row)
            {
                const NamespaceTable::Entry& existing = table->rows()[at];
                if (existing.row == entry.row) continue;

                if (existing.state->recorded.load(std::memory_order_relaxed))
                {
                    if (!existing.state->conflict_noted.exchange(true, std::memory_order_relaxed))
                        out_stream() << "Note: nodes of this network were mapped through the row that it holds for the namespace '" << existing.row.iri_namespace << "' (" << described(existing.row)
                                     << "). That row stays in force, so that an IRI keeps naming the node it named, and the row registered now (" << described(entry.row) << ") is not taken." << std::endl;
                    continue;
                }
            }
            pending.push_back(entry);
        }
        if (pending.empty()) return {};

        std::vector<bool>       taken;
        std::vector<SkippedRow> skipped = displacing_rows(*table, pending, taken);
        NamespaceTable          next    = *table;
        for (std::size_t index = 0; index < pending.size(); ++index)
            if (taken[index]) next = next.with_row(pending[index]);
        auto installed = std::make_shared<const NamespaceTable>(std::move(next));

        std::unique_lock lock(_pImpl->_namespaces_mtx);
        if (_pImpl->_namespaces != table) continue;
        _pImpl->_namespaces = std::move(installed);
        return skipped;
    }
}

std::vector<NamespaceRow> Zelph::namespace_rows() const
{
    const auto                table = _pImpl->namespaces();
    std::vector<NamespaceRow> rows;
    rows.reserve(table->rows().size());
    for (const NamespaceTable::Entry& entry : table->rows())
        rows.push_back(entry.row);
    return rows;
}

std::vector<NamespaceRow> Zelph::recorded_namespace_rows() const
{
    const auto                table = _pImpl->namespaces();
    std::vector<NamespaceRow> rows;
    for (const NamespaceTable::Entry& entry : table->rows())
        if (entry.state->recorded.load(std::memory_order_relaxed)) rows.push_back(entry.row);
    return rows;
}

void Zelph::set_declared_prefixes(Prefixes declared) const
{
    // The reading enters and leaves a file without any prefix far more
    // frequently than a prefix is declared, and then nothing changes.
    if (declared.empty() && !_pImpl->_any_declared_prefix.load(std::memory_order_acquire)) return;

    std::sort(declared.begin(), declared.end());

    std::unique_lock lock(_pImpl->_prefixes_mtx);
    _pImpl->_any_declared_prefix.store(!declared.empty(), std::memory_order_release);
    _pImpl->_declared_prefixes = std::make_shared<const Prefixes>(std::move(declared));
}

bool Zelph::prefix_in_force(const std::string_view token, std::string& iri_namespace, std::size_t& colon) const
{
    if (token.empty()) return false;

    // The predeclared prefixes begin with one of a limited set of
    // letters, and a session that declares no prefix of its own does
    // not examine further for a token beginning with any character
    // outside that set.
    const bool predefined = string::begins_predeclared_prefix[static_cast<unsigned char>(token.front())];
    const auto declared   = _pImpl->declared_prefixes();
    if (!predefined && !declared) return false;

    colon = token.find(':');
    if (colon == std::string_view::npos || colon == 0) return false;
    const std::string_view prefix = token.substr(0, colon);

    if (predefined)
    {
        for (const string::PredeclaredPrefix& known : string::predeclared_prefixes)
        {
            if (known.prefix == prefix)
            {
                iri_namespace = known.iri;
                return true;
            }
        }
    }

    if (declared)
    {
        const auto at = std::lower_bound(declared->begin(), declared->end(), prefix, [](const auto& entry, const std::string_view wanted)
                                         { return std::string_view(entry.first) < wanted; });
        if (at != declared->end() && at->first == prefix)
        {
            iri_namespace = at->second;
            return true;
        }
    }
    return false;
}

bool Zelph::may_be_prefixed_name(const std::string_view token) const noexcept
{
    return !token.empty()
        && (string::begins_predeclared_prefix[static_cast<unsigned char>(token.front())] || _pImpl->_any_declared_prefix.load(std::memory_order_acquire));
}

bool Zelph::reads_as_prefixed_name(const std::string_view token) const
{
    std::string iri_namespace;
    std::size_t colon = 0;
    return prefix_in_force(token, iri_namespace, colon);
}

std::optional<std::string> Zelph::expand_prefixed_name(const std::string_view token) const
{
    std::string iri;
    std::size_t colon = 0;
    if (!prefix_in_force(token, iri, colon)) return std::nullopt;

    const std::string_view local = token.substr(colon + 1);
    if (!string::is_local_name(local))
        throw std::runtime_error("\"" + std::string(token) + "\" is not a prefixed name: the prefix \"" + std::string(token.substr(0, colon + 1)) + "\" stands for <" + iri + ">, and \""
                                 + std::string(local) + "\" is no local name as Turtle writes one after a prefix. A name of this spelling is written in quotes, and any IRI between angle brackets.");

    iri += local;
    return iri;
}

bool Zelph::prefix_misreads(const std::string_view name, const Node node) const
{
    std::string iri;
    std::size_t colon = 0;
    if (!prefix_in_force(name, iri, colon)) return false;

    const std::string_view local = name.substr(colon + 1);
    if (!string::is_local_name(local)) return true;

    iri += local;
    return lookup_iri(iri, false) != node;
}
