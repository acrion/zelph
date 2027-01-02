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

#include "adjacency_set.hpp"
#include "node_map_sizing.hpp"
#include "value_store.hpp"

#include <ankerl/unordered_dense.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

// Keeps a reader of the graph inline wherever it is called. Once the node map
// has missed, a lookup (Network::entry_of) tests whether the node is a value
// node and calls into the array of value nodes, and that call weighs enough
// in a compiler's estimate of a reader's size to keep the reader out of line:
// left to itself, Clang does so with seven of them, which costs a session
// without value nodes about 1 % of its instructions, and a GCC build needs
// 0.6 % more. The macro marks the lookup and the functions that take one side
// from it, these seven readers, and the five functions of Zelph that hand one
// of them on (zelph.cpp). The five are not declared inline, and GCC warns
// about the attribute on each (-Wattributes); the warnings are accepted,
// since the attribute takes effect all the same.
#if defined(_MSC_VER) && !defined(__clang__)
    #define ZELPH_FORCE_INLINE __forceinline
#else
    #define ZELPH_FORCE_INLINE [[gnu::always_inline]]
#endif

namespace zelph::network
{
    // The two sides of a node's adjacency, captured in a single entry within
    // one map: `left` holds the edges departing from the node (read by
    // get_right), `right` contains the edges arriving at it (read by
    // get_left). Every node includes both sides, hence one map stores each
    // key alongside its bucket just once: 40 bytes per entry, whereas
    // maintaining a map per side would have required 24 bytes per entry twice
    // and a second bucket array.
    //
    // A partial load reads the two sides from separate chunks and can read
    // one side of a node without accessing the other. The side it omitted is
    // adjacency_set::absent(), appearing as an empty set to every reader, so
    // a lookup that reads edges needs no test. When the existence of a side
    // determines an outcome, is_absent() tells it apart: find_left() and
    // find_right() return null for it, just as a lookup in a map restricted
    // to that side would find no entry; exists(), count(), and traversal
    // across all nodes proceed according to the left side, and a save writes
    // each side of the entries that hold it.
    //
    // A value node (Network::is_literal) has no entry in the map: its two
    // sides stand in a value_node_array, at its slot.
    struct node_entry
    {
        adjacency_set left;
        adjacency_set right;
    };
    using node_map = ankerl::unordered_dense::segmented_map<Node, node_entry>;

    // The adjacency of the value nodes, kept apart from the node map: one
    // entry for each value node that the network holds, at the slot of the
    // node, so the entry carries no key and costs no bucket (32 bytes, where
    // a node map entry takes 40 and a share of the bucket array). The slots
    // are dense over the value nodes of the network and follow the order of
    // their sequence numbers (ValueSlots): the slot of a value node is its
    // sequence number where no number below it is missing, and its rank
    // among the numbers that have a slot otherwise, so a sequence number
    // that no value node of the network has costs no entry. The record of
    // the value store stands at the same slot (ValueStore).
    //
    // The array grows by segments of a fixed size and moves no entry, except
    // at the end of a load that met a value node below one with a slot, or
    // that leaves numbers without a value node whose slots it had assumed
    // (Network::order_value_nodes). The entry of a value node that is gone
    // holds two absent sides (adjacency_set::absent()) and stays in place
    // until the store is emptied, as its record does (ValueStore::erase),
    // and so does the entry of a value node of which a load read the text
    // alone. An entry with one absent side is that of a value node of which
    // a partial load read the other side alone, as in the node map. The
    // array ends behind the last slot that was given an entry: the slots
    // behind its end are those of value nodes whose adjacency the network
    // was not given.
    //
    // An entry that is gone is made as one and moved into its place
    // (absent_value_entry). A copy of it would be another thing: the copy of
    // an absent side is an empty set like any other (adjacency_set::absent),
    // so the copy of an entry that is gone is the entry of a value node that
    // exists, with no edge on either side.
    using value_node_array = ankerl::unordered_dense::segmented_vector<node_entry>;

    class Network
    {
    public:
        void connect(Node a, Node b, long double probability = 1)
        {
            std::unique_lock<std::shared_mutex> lock_left(_smtx_left);
            std::unique_lock<std::shared_mutex> lock_right(_smtx_right);
            adjacency_set* const                leftIt  = find_left(a);
            adjacency_set* const                rightIt = find_right(b);

            if (leftIt == nullptr)
            {
                throw std::runtime_error("Network::connect: requested left node " + std::to_string(a) + " does not exist");
            }

            if (rightIt == nullptr)
            {
                throw std::runtime_error("Network::connect: requested right node " + std::to_string(b) + " does not exist");
            }

            if (probability < 1)
            {
                if (is_var(a | b))
                {
                    throw std::runtime_error("Network::connect: setting probabilities for connection that include variables");
                }

                // Probability semantics (constrained view of the weight store):
                // range checks and contradiction handling apply only on this path.
                Node             hash;
                std::unique_lock lock3(_mtx_weights);
                auto             it = find_weight(a, b, hash);

                if (it == _weights.end())
                {
                    _weights[hash] = static_cast<double>(probability);
                }
                else if (it->second >= 0.5 && probability >= 0.5L)
                {
                    it->second = std::max(it->second, static_cast<double>(probability));
                }
                else if (it->second <= 0.5 && probability <= 0.5L)
                {
                    it->second = std::min(it->second, static_cast<double>(probability));
                }
                else
                {
                    throw std::runtime_error("Network::connect: nodes have contradicting probabilities");
                }
            }

            leftIt->insert(b);
            rightIt->insert(a);
        }

        // The `foreign` flag is set when the node associated with the triple
        // is already present in the system yet does not hold the triple;
        // refer to the comment accompanying the check.
        Node insert_fact_single_object_trusted(Node subject, Node predicate, Node object, bool& foreign)
        {
            foreign = false;

            if (subject == 0 || predicate == 0 || object == 0)
            {
                throw std::invalid_argument("Network::insert_fact_single_object_trusted: subject/predicate/object must be non-zero");
            }

            const Node relation = create_hash(predicate, subject, object);

            std::unique_lock<std::shared_mutex> lock_left(_smtx_left);
            std::unique_lock<std::shared_mutex> lock_right(_smtx_right);

            // The entries remain in place as the relation's entry is
            // inserted below: a segmented map never moves its values.
            adjacency_set* const subj_left = find_left(subject);
            if (subj_left == nullptr)
                throw std::runtime_error("Network::insert_fact_single_object_trusted: subject does not exist");
            adjacency_set* const obj_left = find_left(object);
            if (obj_left == nullptr)
                throw std::runtime_error("Network::insert_fact_single_object_trusted: object does not exist");
            adjacency_set* const subj_right = find_right(subject);
            if (subj_right == nullptr)
                throw std::runtime_error("Network::insert_fact_single_object_trusted: subject right-side entry does not exist");
            adjacency_set* const pred_right = find_right(predicate);
            if (pred_right == nullptr)
                throw std::runtime_error("Network::insert_fact_single_object_trusted: predicate right-side entry does not exist");

            auto [rel_it, inserted] = _nodes.try_emplace(relation);
            node_entry& rel         = rel_it->second;
            if (inserted) note_inserted();

            if (!inserted && !rel.left.is_absent())
            {
                // The node is present. Typically, it is precisely this same
                // triple once more: the Wikidata importer types a property
                // once per thread, and a dump might duplicate a claim. Any
                // other case is a node that merely shares the triple's
                // identifier -- a partially loaded view, a damaged file, or a
                // collision arising from the 62-bit hash -- and modifying it
                // would merge two statements. It is not altered, and the
                // caller is informed, enabling a prolonged import to tally
                // such nodes rather than terminate upon encountering one.
                //
                // The test functions as a superset test, similar to
                // check_fact: the node's adjacency also holds the facts that
                // mention it, meaning the subject and predicate edges, along
                // with the object edge, are looked up individually, rather
                // than being compared as whole sets.
                foreign = rel.left.count(subject) == 0
                       || rel.left.count(predicate) == 0
                       || rel.right.count(object) == 0;
                return relation;
            }

            // An entry that was already there has only a right side, read
            // by a partial load: the left side is written, and the
            // statement is subsequently rejected due to inconsistency.
            if (!inserted) --_absent_left;
            rel.left = adjacency_set{subject, predicate};

            note_created(relation);

            if (!inserted)
            {
                throw std::runtime_error("Network::insert_fact_single_object_trusted: inconsistent state, relation exists only on right side");
            }

            rel.right = (subject == object) ? adjacency_set{subject} : adjacency_set{subject, object};

            subj_left->insert(relation);
            subj_right->insert(relation);
            pred_right->insert(relation);

            if (subject != object)
            {
                obj_left->insert(relation);
            }

            return relation;
        }

        void disconnect(Node a, Node b)
        {
            std::unique_lock<std::shared_mutex> lock_left(_smtx_left);
            std::unique_lock<std::shared_mutex> lock_right(_smtx_right);
            if (_watched)
            {
                note_removal(a);
                note_removal(b);
            }

            if (node_entry* const from = entry_of(a))
            {
                from->left.erase(b);
            }

            if (node_entry* const to = entry_of(b))
            {
                to->right.erase(a);
            }

            // Remove probability if exists
            {
                std::unique_lock lock_weights(_mtx_weights);
                Node             hash;
                auto             it = find_weight(a, b, hash);
                if (it != _weights.end())
                {
                    _weights.erase(it);
                }
            }
        }

        // ONE exclusive lock triple for the whole removal, and no copies.
        //
        // This called disconnect() per edge, and disconnect takes both
        // adjacency locks plus the weight lock every time -- so a node of
        // degree D cost 2D+2 exclusive acquisitions where two suffice. It also
        // COPIED both adjacency sets first, and had to: disconnect erases from
        // the very set the loop walks. On a graph that lives in swap a copy is
        // the worst thing there is, since it touches every byte of the source
        // and then writes a second one.
        //
        // Walking the live sets is safe because neither loop writes the side
        // it reads: erasing `node` from a NEIGHBOUR's entry touches the OTHER
        // side, and no entry is erased from the map until both loops are done.
        // A self-loop needs no special case for the same reason -- `node`'s
        // entry is removed in full at the end.
        //
        // The lock order is disconnect's own (left, right, weights), so the
        // two remain interchangeable for any caller holding neither.
        void remove(Node node)
        {
            std::unique_lock<std::shared_mutex> lock_left(_smtx_left);
            std::unique_lock<std::shared_mutex> lock_right(_smtx_right);
            std::unique_lock                    lock_weights(_mtx_weights);
            const bool                          watching = _watched != nullptr;
            if (watching) note_removal(node);

            Node hash = 0;

            const auto drop_weight = [&](const Node a, const Node b)
            {
                const auto it = find_weight(a, b, hash);
                if (it != _weights.end()) _weights.erase(it);
            };

            // The edges of `node` taken from its neighbours. A neighbour may
            // be a value node, whose sides stand in the array.
            const auto detach = [&](const node_entry& sides)
            {
                // Incoming: every `from` that has `node` among its outgoing edges.
                for (const Node from : sides.right)
                {
                    if (node_entry* const it = entry_of(from)) it->left.erase(node);
                    drop_weight(from, node);
                    if (watching) note_removal(from);
                }

                // Outgoing: every `to` that has `node` among its incoming edges.
                for (const Node to : sides.left)
                {
                    if (node_entry* const it = entry_of(to)) it->right.erase(node);
                    drop_weight(node, to);
                    if (watching) note_removal(to);
                }
            };

            const auto entry = _nodes.find(node);
            if (entry != _nodes.end())
            {
                detach(entry->second);
                if (entry->second.left.is_absent()) --_absent_left;
                if (entry->second.right.is_absent()) --_absent_right;
                _nodes.erase(entry);
            }
            else if (is_literal(node))
            {
                // The entry of a value node stays in the array, with both
                // sides absent: the sequence number is not given out again
                // (value_node_array).
                if (node_entry* const value = value_entry(node))
                {
                    detach(*value);
                    if (value->left.is_absent()) --_absent_left;
                    if (value->right.is_absent()) --_absent_right;
                    value->left  = adjacency_set::absent();
                    value->right = adjacency_set::absent();
                    --_value_nodes_live;
                    if (_values.holds(node)) --_value_nodes_with_text;
                }
            }

            // Each deletion of a node goes through this point, making it
            // the sole location that prevents annotations from surviving
            // beyond their associated node.
            erase_annotations(node);

            // Due to the same reason, it is where a value node leaves the
            // value store: its record turns dead, and its text stays in the
            // arena (ValueStore::erase). Every other node pays the test of
            // its id class.
            if (is_literal(node))
            {
                std::unique_lock<std::shared_mutex> lock_values(_smtx_values);
                _values.erase(node);
            }
        }

        void merge(Node from, Node into)
        {
            if (from == into)
            {
                return; // Nothing to do if merging a node into itself
            }

            if (!exists(from) || !exists(into))
            {
                throw std::runtime_error("Network::merge: One or both nodes do not exist");
            }

            // Transfer outgoing connections from 'from' to 'into'
            adjacency_set outgoing = get_right(from);
            for (Node to : outgoing)
            {
                long double prob = probability(from, to);
                disconnect(from, to);
                // Connect only if not already connected to avoid duplicates
                if (!has_right_edge(into, to))
                {
                    connect(into, to, prob);
                }
                else
                {
                    // If already connected, update probability if necessary
                    long double existing_prob = probability(into, to);
                    if (existing_prob != prob)
                    {
                        // Resolve conflicting probabilities; here we take the max/min based on sign
                        if (existing_prob >= 0.5L && prob >= 0.5L)
                        {
                            connect(into, to, std::max(existing_prob, prob));
                        }
                        else if (existing_prob <= 0.5L && prob <= 0.5L)
                        {
                            connect(into, to, std::min(existing_prob, prob));
                        }
                        else
                        {
                            throw std::runtime_error("Network::merge: Conflicting probabilities between existing and transferred connection");
                        }
                    }
                }
            }

            // Transfer incoming connections from 'from' to 'into'
            adjacency_set incoming = get_left(from);
            for (Node fr : incoming)
            {
                long double prob = probability(fr, from);
                disconnect(fr, from);
                // Connect only if not already connected to avoid duplicates
                if (!has_left_edge(into, fr))
                {
                    connect(fr, into, prob);
                }
                else
                {
                    // If already connected, update probability if necessary
                    long double existing_prob = probability(fr, into);
                    if (existing_prob != prob)
                    {
                        // Resolve conflicting probabilities; here we take the max/min based on sign
                        if (existing_prob >= 0.5L && prob >= 0.5L)
                        {
                            connect(fr, into, std::max(existing_prob, prob));
                        }
                        else if (existing_prob <= 0.5L && prob <= 0.5L)
                        {
                            connect(fr, into, std::min(existing_prob, prob));
                        }
                        else
                        {
                            throw std::runtime_error("Network::merge: Conflicting probabilities between existing and transferred connection");
                        }
                    }
                }
            }

            // Before the deletion below, which would erase them.
            transfer_annotations(from, into);

            // Remove the 'from' node after transferring connections
            remove(from);
        }

        // `is_protected` marks nodes that stay even when nothing points at
        // them. The engine's own core nodes are such nodes: several of them
        // (the contradiction marker, nil, the conjunction and negation tags)
        // carry no edges in a fresh network, so a cleanup deleted them and
        // the next rule using "!" failed with "requested node does not
        // exist". Network itself does not know which nodes those are -- that
        // is a Zelph concept, hence the predicate.
        void remove_isolated_nodes(size_t& removed_count, const std::function<bool(Node)>& is_protected = {})
        {
            removed_count = 0;

            std::vector<Node> all_nodes;
            {
                std::shared_lock<std::shared_mutex> lock_left(_smtx_left);
                all_nodes.reserve(_nodes.size() - _absent_left + _value_nodes_live);
                for (const auto& p : _nodes)
                {
                    if (!p.second.left.is_absent()) all_nodes.push_back(p.first);
                }
                for_each_value_node([&all_nodes](const Node n)
                                    { all_nodes.push_back(n); });
            }

            std::vector<Node> isolated;
            isolated.reserve(all_nodes.size() / 10); // grobe Schätzung

            for (Node n : all_nodes)
            {
                adjacency_set outgoing = get_right(n);
                adjacency_set incoming = get_left(n);

                if (outgoing.empty() && incoming.empty()
                    && !(is_protected && is_protected(n)))
                {
                    isolated.push_back(n);
                }
            }

            for (Node n : isolated)
            {
                remove(n);
                ++removed_count;
            }
        }

        // The set of a few nodes touched by a removal. An addition never
        // reduces the edge count of a node, so a node maintaining its prior
        // edge count and untouched by any removal since remains unchanged;
        // following a removal, an addition may reestablish the edge count of a
        // node that was altered. A reader names the nodes it preserves
        // information about (watch_removals), which also discards prior touch
        // records; a removal records only those of them it touches, and
        // nothing more. Absent a reader, a removal pays one pointer test.
        // `graph_epoch` tracks the number of loads, which touch nodes without
        // noting a removal (note_load).
        using WatchedNodes = ankerl::unordered_dense::set<Node>;
        void watch_removals(std::shared_ptr<const WatchedNodes> nodes)
        {
            std::unique_lock<std::shared_mutex> lock_left(_smtx_left);
            std::unique_lock<std::shared_mutex> lock_right(_smtx_right);
            _watched = std::move(nodes);
            _touched.clear();
        }

        // Called by every load before it writes. Each load supersedes the
        // graph, causing edges to disappear without any trace of their
        // removal, and requiring every reader to re-fetch the data it keeps;
        // the epoch serves as the signal for this necessity.
        void note_load()
        {
            std::unique_lock<std::shared_mutex> lock_left(_smtx_left);
            std::unique_lock<std::shared_mutex> lock_right(_smtx_right);
            _touched.clear();
            _graph_epoch.fetch_add(1, std::memory_order_acq_rel);
        }
        bool touched_by_removal(const Node n) const
        {
            std::shared_lock<std::shared_mutex> lock(_smtx_left);
            return _touched.count(n) != 0;
        }
        std::uint64_t graph_epoch() const { return _graph_epoch.load(std::memory_order_acquire); }

        ZELPH_FORCE_INLINE bool exists(Node a) const
        {
            std::shared_lock<std::shared_mutex> lock(_smtx_left);
            return find_left(a) != nullptr;
        }

        long double probability(Node a, Node b)
        {
            if (is_var(a | b))
            {
                return 1;
            }

            std::shared_lock<std::shared_mutex> lock(_smtx_left);
            const adjacency_set* const          outgoing = left_of(a);
            if (outgoing != nullptr && outgoing->count(b) == 1)
            {
                Node             hash;
                std::shared_lock lock3(_mtx_weights);
                auto             it = find_weight(a, b, hash);
                return it == _weights.end() ? 1 : static_cast<long double>(it->second);
            }
            else
            {
                return 0;
            }
        }

        // Whether the active cluster records the new node. Zelph::node creates
        // the engine's internal vocabulary without a record
        // (Zelph::engine_vocabulary).
        enum class Record
        {
            yes,
            no
        };

        Node create(const Record record = Record::yes)
        {
            std::unique_lock<std::shared_mutex> lock_left(_smtx_left);
            std::unique_lock<std::shared_mutex> lock_right(_smtx_right);

            while (find_left(++_last) != nullptr)
                ;

            // The identifiers from blank_class onward are blank nodes (see
            // is_blank), above them the value nodes (see is_literal), which
            // take their sequence numbers from a counter of their own, then
            // set patterns (see is_value_set_pattern) and, starting from
            // recipe_floor upward, parts of rule-built collections (see
            // is_recipe); a counter positioned there would be read as one
            // of these. In practice, 2^58 creates are unattainable.
            if (_last >= counter_limit)
            {
                throw std::logic_error("Network::create: the node counter reached the ids reserved for blank nodes, literal values, set patterns and rule-built collections");
            }

            if (is_var(_last))
            {
                throw std::logic_error("Network::var: Exceeded maximum number of " + std::to_string(_last - 1) + " nodes.");
            }

            create_entry(_last);
            if (record == Record::yes) note_created(_last);
            return _last;
        }

        // A collection written while a rule is being written: the next counter
        // value serves as its payload, encapsulated within the
        // written-template class (see is_written_template). The identifier is
        // distinct due to the uniqueness of the counter; the counter slot
        // remains unutilized, and no assumption is made about the counters
        // being consecutive. A load writes identifiers exactly as they appear
        // and takes the counter from the file, meaning that after a load
        // operation merging a file into a session, the counter may fall below
        // a template currently held by the session: a payload whose template
        // id exists is skipped.
        Node create_written_template()
        {
            std::unique_lock<std::shared_mutex> lock_left(_smtx_left);
            std::unique_lock<std::shared_mutex> lock_right(_smtx_right);

            Node id = 0;
            do
            {
                while (find_left(++_last) != nullptr)
                    ;

                // The payload represents a value from the node counter,
                // which ends at counter_limit for each node it numbers (see
                // create()), far beneath construction_bit, which would make
                // the id a construction's recipe.
                if (_last >= counter_limit)
                {
                    throw std::logic_error("Network::create_written_template: the node counter outgrew the payload of a written template");
                }

                id = recipe_floor | template_class | _last;
            } while (find_left(id) != nullptr);

            create_entry(id);
            note_created(id);
            return id;
        }

        // A set pattern that set() builds outside the template scope: the
        // next counter value serves as its payload, belonging to the class of
        // set patterns (see is_value_set_pattern), similar to how
        // create_written_template operates. The class is what makes the
        // collection a pattern. A save writes it with the node, and a load
        // reads it back, while the record on the side that previously named
        // such a collection was lost by every load, so that a statement over
        // the pattern answered as data afterwards.
        Node create_value_set_pattern()
        {
            std::unique_lock<std::shared_mutex> lock_left(_smtx_left);
            std::unique_lock<std::shared_mutex> lock_right(_smtx_right);

            Node id = 0;
            do
            {
                while (find_left(++_last) != nullptr)
                    ;

                if (_last >= counter_limit)
                {
                    throw std::logic_error("Network::create_value_set_pattern: the node counter outgrew the payload of a set pattern");
                }

                id = value_set_pattern_class | _last;
            } while (find_left(id) != nullptr);

            create_entry(id);
            note_created(id);
            return id;
        }

        // The nodes of the node map and the value nodes.
        Node count() const
        {
            std::shared_lock<std::shared_mutex> lock_left(_smtx_left);
            return _nodes.size() - _absent_left + _value_nodes_live;
        }

        // The load factor the node map uses once its bucket array reaches
        // node_map_sizing::large_buckets; otherwise, it uses
        // node_map_sizing::default_load_factor. A
        // map that already has them adopts a new factor immediately, while
        // any other map does so when it grows there or when a load reserves
        // them.
        float large_load_factor() const { return _large_load_factor; }
        void  set_large_load_factor(const float factor)
        {
            std::unique_lock<std::shared_mutex> lock_left(_smtx_left);
            std::unique_lock<std::shared_mutex> lock_right(_smtx_right);
            _large_load_factor = factor;
            apply_load_factor();
        }

        // The factor that `default` names for this engine: the one it was made
        // with, which is node_map_sizing::default_load_factor unless the host
        // gave it a different one. Setting it also sets the factor.
        float default_large_load_factor() const { return _default_large_load_factor; }
        void  set_default_large_load_factor(const float factor)
        {
            _default_large_load_factor = factor;
            set_large_load_factor(factor);
        }

        // The size and factor of the node map, along with what the last load
        // did with it: the entries it reserved before inserting any, and how
        // often the bucket array doubled during insertion, which a reserve
        // for the nodes recorded by the chunk directory of the file leaves
        // at none.
        struct NodeMapState
        {
            std::size_t entries     = 0;
            std::size_t buckets     = 0;
            float       load_factor = node_map_sizing::default_load_factor;
            std::size_t reserved    = 0;
            std::size_t growths     = 0;
        };
        NodeMapState node_map_state() const
        {
            std::shared_lock<std::shared_mutex> lock_left(_smtx_left);
            return {_nodes.size(), _nodes.bucket_count(), _nodes.max_load_factor(), _load_reserved, _load_growths};
        }

        // What the network keeps for its value nodes (ValueSlots): the slots
        // it has given out, one for each value node it holds or held; the
        // sequence numbers that stand at the slot that equals them, below
        // which no number is missing; the blocks of the bitmap that leads
        // every other number to its slot; and the lengths of the two arrays
        // over the slots, the records of the value store and the entries of
        // the adjacency. A network whose value nodes have every number from
        // 0 onward has no block, and as many direct numbers as slots.
        struct ValueNodeState
        {
            std::uint64_t slots   = 0;
            std::uint64_t direct  = 0;
            std::size_t   blocks  = 0;
            std::size_t   records = 0;
            std::size_t   entries = 0;
        };
        ValueNodeState value_node_state() const
        {
            if (!_values_awake.load(std::memory_order_acquire)) return {};
            std::shared_lock<std::shared_mutex> lock_left(_smtx_left);
            std::shared_lock<std::shared_mutex> lock_values(_smtx_values);
            return {_values.slots().count(), _values.slots().direct(), _values.slots().blocks(), _values.records(), _value_nodes.size()};
        }

        Node var()
        {
            std::unique_lock<std::shared_mutex> lock_left(_smtx_left);
            std::unique_lock<std::shared_mutex> lock_right(_smtx_right);

            if (find_left(--_last_var) != nullptr)
            {
                throw std::runtime_error("Network::var: Node " + std::to_string(_last_var) + " already in use");
            }

            if (!is_var(_last_var))
            {
                throw std::logic_error("Network::var: Exceeded maximum number of " + std::to_string(std::numeric_limits<Node>::max() - _last_var) + " variables.");
            }

            create_entry(_last_var);
            note_created(_last_var);

            return _last_var;
        }

        static bool is_var(Node a)
        {
            return a > mask_node;
        }

        static bool is_hash(Node a)
        {
            return (a & mark_hash) == mark_hash;
        }

        // The classes associated with a node id, determined by
        // extracting bits 63..60:
        //   0000  the class of atoms, which three ranges share: below
        //         counter_limit a counter (create): named nodes, witnesses,
        //         the core nodes, and every collection that is in no class
        //         below; with bits 63..58 equal to 000001 a blank node
        //         (is_blank), whose 58 payload bits come from a hash and
        //         from no counter; with bits 63..59 equal to 00001 a value
        //         node (is_literal), the node of an RDF literal, whose 59
        //         payload bits are a sequence number of the value store
        //   0001  a set pattern that set() built outside the template scope
        //         (create_value_set_pattern)
        //   0010  a value recipe: the term a firing builds for a template
        //   0011  the template class, a rule's own collection: bit 59 set a
        //         construction's recipe, bit 59 clear a written template
        //         (create_written_template)
        //   01xx  a hash: facts and set constants
        //   1xxx  a variable
        // A recipe is not a hash, so every reader that takes a non-hash as
        // an atom or a collection interprets it as a collection, and
        // neither a fact nor a set constant can land on one.
        static bool is_recipe(Node a)
        {
            return (a & 0xE000000000000000ull) == recipe_floor;
        }

        // Class 0000: a counter identifier, which is neither a variable
        // nor a hash nor any of the recipe classes. A blank node is also
        // one of these: it is an atom to every reader of a statement.
        static bool is_counter_id(Node a)
        {
            return (a & 0xF000000000000000ull) == 0;
        }

        // A blank node: bits 63..58 equal 000001. The identifier conveys
        // this directly, without reference to any name, fact, or counter.
        static bool is_blank(Node a)
        {
            return (a & blank_class_mask) == blank_class;
        }

        // The identifier for the blank node having this digest: the class
        // together with the low 58 bits of the digest.
        static Node blank_id(const std::uint64_t digest)
        {
            return blank_class | (digest & blank_payload);
        }

        // A value node, the node representing an RDF literal: bits
        // 63..59 are equal to 00001. Much like a blank node, it is an
        // atom to any reader of a statement, and its identifier says
        // what it is by itself.
        static bool is_literal(Node a)
        {
            return ValueStore::is_value_id(a);
        }

        // A blank node or a value node: the atoms located above the node
        // counter, within a single test. Neither serves as the predicate
        // of a statement.
        static bool is_blank_or_literal(Node a)
        {
            return a >= counter_limit && a < value_set_pattern_class;
        }

        // Whether the subject of a statement and each of its objects is a
        // counter id. Under a predicate of that class other than `=>`, such
        // a statement holds neither a variable nor rule text, so the
        // variable store contains no entry for it
        // (Zelph::enter_template_vars), and a traversal does not need to
        // ask the store's snapshot regarding it (Zelph::closure_skips).
        static bool counter_ids_alone(const Node subject, const adjacency_set& objects)
        {
            return is_counter_id(subject) && std::all_of(objects.begin(), objects.end(), [](const Node t)
                                                         { return is_counter_id(t); });
        }

        static bool is_value_set_pattern(Node a)
        {
            return (a & 0xF000000000000000ull) == value_set_pattern_class;
        }

        static bool is_value_recipe(Node a)
        {
            return (a & 0xF000000000000000ull) == recipe_floor;
        }

        static bool is_template_id(Node a)
        {
            return (a & 0xF000000000000000ull) == (recipe_floor | template_class);
        }

        static bool is_written_template(Node a)
        {
            return (a & 0xF800000000000000ull) == (recipe_floor | template_class);
        }

        // Whether the graph holds a node that belongs to the template class
        // (a rule's own collection, a construction's recipe), whether it
        // holds a set pattern constructed by set() outside the template
        // scope, and whether it holds a variable: a single traversal of the
        // node ids, for a load whose file does not record the first two
        // (Zelph::note_loaded_kinds). The traversal examines each node: a
        // network of data, which is the large case, holds none of the three.
        struct IdKinds
        {
            bool templates{false};
            bool set_patterns{false};
            bool variables{false};
        };
        IdKinds id_kinds() const
        {
            IdKinds                             kinds;
            std::shared_lock<std::shared_mutex> lock_left(_smtx_left);
            for (const auto& entry : _nodes)
            {
                kinds.templates    = kinds.templates || is_template_id(entry.first);
                kinds.set_patterns = kinds.set_patterns || is_value_set_pattern(entry.first);
                kinds.variables    = kinds.variables || is_var(entry.first);
            }
            return kinds;
        }

        // The key of a recipe: the binding of the variables the instantiated
        // statement meets, as (variable, value) pairs arranged in ascending
        // order by variable. An absence of pairs results in the fixed empty
        // key.
        static Node recipe_key(const std::vector<std::pair<Node, Node>>& sorted_pairs)
        {
            Node h = mix_bits(recipe_key_seed, sorted_pairs.size());
            for (const auto& [v, x] : sorted_pairs)
            {
                h = mix_bits(h, mod(v));
                h = mix_bits(h, mod(x));
            }
            return h;
        }

        // The identifier for what an instantiation produces for the template
        // collection `tmpl` at `key`: either a construction's recipe (59 hash
        // bits) or, in the case of a firing, a value recipe (60 hash bits).
        // When two recipes collide, they share a single node; no comparison
        // occurs between their members.
        static Node recipe_id(const Node tmpl, const Node key, const bool construction)
        {
            const Node h = mix_bits(mix_bits(recipe_id_seed, mod(tmpl)), key);
            return construction ? (h & construct_payload) | recipe_floor | template_class | construction_bit
                                : (h & value_payload) | recipe_floor;
        }

        void create(const Node a, const Record record = Record::yes)
        {
            std::unique_lock<std::shared_mutex> lock_left(_smtx_left);
            std::unique_lock<std::shared_mutex> lock_right(_smtx_right);

            if (find_left(a) != nullptr)
            {
                throw std::runtime_error("Network::create: requested node " + std::to_string(a) + " already in use");
            }

            if (is_var(a))
            {
                throw std::runtime_error("Network::create: requested node " + std::to_string(a) + " conflicts with variable values");
            }

            create_entry(a);
            if (record == Record::yes) note_created(a);
        }

        // The node `a`, given an entry when the node map contains no entry
        // for it: for a node whose identifier says by itself which node it
        // is (a blank node), so whoever arrives at the identifier means the
        // node present in the graph. An entry of which a partial load read
        // one side remains unchanged, and a write requiring the other side
        // is rejected, just as it is for every node within such a view (see
        // connect). A value node is found and never created here
        // (create_entry).
        Node find_or_create(const Node a)
        {
            std::unique_lock<std::shared_mutex> lock_left(_smtx_left);
            std::unique_lock<std::shared_mutex> lock_right(_smtx_right);

            if (entry_of(a) == nullptr)
            {
                create_entry(a);
                note_created(a);
            }
            return a;
        }

        // --- Value nodes ---
        //
        // The node of an RDF literal is located via its content, just as a
        // named node is located via its name: the lexical form byte for
        // byte, the IRI of the datatype, and the tag of a language-tagged
        // string, which the caller gives in lowercase. The value store
        // holds the three and the index over them (ValueStore). Whether
        // the content constitutes a literal at all -- the IRI absolute,
        // the tag well-formed and present exactly for a language-tagged
        // string -- is the caller's responsibility to judge
        // (Zelph::literal).
        //
        // Any number of threads may find and create value nodes
        // simultaneously. A lookup takes the store's lock in shared mode
        // and nothing else. A creation takes both adjacency locks and
        // subsequently the store's lock, all three in exclusive mode, and
        // performs one final check before it creates, ensuring that two
        // threads requesting the same new literal result in a single node.
        // The order of lock acquisition follows that of a removal, which
        // holds the adjacency locks when it reaches the store.
        //
        // The adjacency of a value node lies in the array at its slot
        // (value_node_array) and never in the node map: literal()
        // gives a value node that it creates its entry there, a load gives
        // one to each value node whose adjacency it reads (load_left,
        // load_right), and none of the four functions that add an entry to
        // the map adds one for a value node. create_entry takes the id it
        // is given and refuses the class; insert_fact_single_object_trusted
        // adds the node of the statement alone, whose id is a hash. A
        // lookup of a node probes the map first and tests the id class
        // only when the map holds no entry (entry_of).
        //
        // A network that has created no value node and loaded none leaves
        // the store untouched (_values_awake): a lookup, the count, and the
        // clearing before a load answer without the lock.
        //
        // A load may leave a graph that does not know every literal that
        // has a node in its file (ValueGap): a `.load-partial` that leaves
        // out chunks of the value section, a manifest that does not list
        // them, a load that was refused on the way, a file that holds no
        // value for a value node of its adjacency. A value node whose
        // chunk was not read has its adjacency and no text (literal_parts
        // answers false for it), and the content index does not know the
        // literals that were not read, so no value node is created in
        // such a graph (require_known_literals): the literal asked for
        // might be one of them, and would then have two nodes. For the
        // same reason no save writes a value node without its text
        // (textless_reason): its file would load as a whole network.

        // The literal's node, or 0 if the graph holds none.
        Node find_literal(const std::string_view lexical, const std::string_view datatype, const std::string_view tag) const
        {
            if (!_values_awake.load(std::memory_order_acquire)) return 0;
            std::shared_lock<std::shared_mutex> lock_values(_smtx_values);
            return _values.find(lexical, datatype, tag);
        }

        // The node corresponding to a literal, created when the graph
        // holds none; `created` says which. A new node gets an empty entry
        // in the array of value nodes and is recorded by the active
        // cluster, as every created node is. Throws std::length_error for
        // a literal the value store cannot accommodate
        // (ValueStore::Limits), and std::runtime_error for one that would
        // have to be created in a graph that does not know every literal
        // of its file (require_known_literals).
        Node literal(const std::string_view lexical, const std::string_view datatype, const std::string_view tag, bool* const created = nullptr)
        {
            if (created != nullptr) *created = false;
            if (const Node existing = find_literal(lexical, datatype, tag)) return existing;

            std::unique_lock<std::shared_mutex> lock_left(_smtx_left);
            std::unique_lock<std::shared_mutex> lock_right(_smtx_right);
            std::unique_lock<std::shared_mutex> lock_values(_smtx_values);

            if (const Node existing = _values.find(lexical, datatype, tag)) return existing;
            require_known_literals();

            // From this point onward, the store is no longer the one
            // that a network devoid of a value node leaves untouched,
            // even when the creation fails after the store has taken a
            // part of the literal.
            const Node id = _values.next_id();
            _values_awake.store(true, std::memory_order_release);
            _values.add(lexical, datatype, tag);
            try
            {
                create_value_entry(id);
            }
            catch (...)
            {
                _values.erase(id);
                throw;
            }
            note_created(id);
            if (created != nullptr) *created = true;
            return id;
        }

        // The lexical form, the datatype, and the tag associated with a
        // value node. Returns false for an id that is none, and for one
        // whose text the store does not hold.
        bool literal_parts(const Node a, ValueStore::Parts& out) const
        {
            if (!is_literal(a) || !_values_awake.load(std::memory_order_acquire)) return false;
            std::shared_lock<std::shared_mutex> lock_values(_smtx_values);
            return _values.parts(a, out);
        }

        // The number of value nodes whose literal the graph holds: every
        // value node, unless the graph holds value nodes without their
        // texts (value_section).
        std::size_t literal_count() const
        {
            if (!_values_awake.load(std::memory_order_acquire)) return 0;
            std::shared_lock<std::shared_mutex> lock_values(_smtx_values);
            return _values.size();
        }

        // What the load that brought the graph read of the value section
        // of its file: how many of its chunks, and how many value nodes the
        // graph holds without their text, which are those whose adjacency
        // a load read and whose value it did not. All three are 0 for a
        // graph that no load brought, and the first two for one from a
        // file without a value section.
        struct ValueSection
        {
            std::uint32_t chunks_in_file{0};
            std::uint32_t chunks_read{0};
            std::uint64_t textless{0};
        };
        ValueSection value_section() const
        {
            std::shared_lock<std::shared_mutex> lock_left(_smtx_left);
            ValueSection                        section = _value_section;
            section.textless                            = _value_nodes_live - _value_nodes_with_text;
            return section;
        }

        // What keeps the graph from knowing every literal that has a node
        // in the file it was loaded from, the first that applies: a load
        // that was refused after it had discarded the graph before it, and
        // left what it had read by then; a load that did not read every
        // chunk of the value section; a value node whose adjacency a load
        // read and for which no chunk it read holds a value.
        enum class ValueGap
        {
            none,
            refused_load,
            unread_chunks,
            textless_nodes
        };

        // What refuses the creation of a value node in this graph, as the
        // message of the refusal, or an empty text where a value node is
        // created. literal() refuses with it, and a caller on a thread
        // that only looks a literal up says the same where the graph
        // would not create the node on any thread.
        std::string value_creation_refusal() const
        {
            std::shared_lock<std::shared_mutex> lock_left(_smtx_left);
            return value_creation_refusal_locked();
        }

        // Records that a load was refused after it had discarded the graph
        // before it: what it left holds a part of its file, and no value
        // node is created in it until the next load has cleared the graph
        // once more (begin_value_load).
        void note_refused_load()
        {
            _load_refused.store(true, std::memory_order_release);
        }

        static inline Node mix_bits(Node seed, Node value)
        {
            // Scramble value to avoid collisions of sequential IDs
            // (MurmurHash3 64-bit finalizer)
            value ^= value >> 33;
            value *= 0xff51afd7ed558ccdULL;
            value ^= value >> 33;
            value *= 0xc4ceb9fe1a85ec53ULL;
            value ^= value >> 33;

            // Boost hash_combine 64-bit (using standard shifts 6 and 2)
            seed ^= value + 0x9e3779b97f4a7c15ull + (seed << 6) + (seed >> 2);
            return seed;
        }

        static Node create_hash(const Node a, const Node b)
        {
            Node h = 0;
            h      = mix_bits(h, mod(a));
            h      = mix_bits(h, mod(b));

            return (h & mask_node) | mark_hash;
        }

        static Node create_hash(const Node predicate, const Node subject, const Node object)
        {
            Node h = 0;
            h      = mix_bits(h, 1);              // size of object set
            h      = mix_bits(h, mod(object));    // only object
            h      = (h & mask_node) | mark_hash; // match create_hash(adjacency_set) return value
            h      = mix_bits(h, mod(predicate)); // head1
            h      = mix_bits(h, mod(subject));   // head2
            return (h & mask_node) | mark_hash;
        }

        static Node create_hash(const adjacency_set& vec)
        {
            Node h = 0;
            h      = mix_bits(h, vec.size());

            if (vec.iterates_sorted())
            {
                // Empty/Single/Vector storage already iterates ascending --
                // exactly the sequence the sorted copy below would produce.
                // Object sets are almost always tiny, so this path removes
                // a heap allocation plus a sort from nearly every hash.
                for (const Node node : vec)
                    h = mix_bits(h, mod(node));
                return (h & mask_node) | mark_hash;
            }

            // Set storage (>64 elements): unspecified iteration order --
            // keep the order-normalizing copy+sort so the hash stays a pure
            // function of the element SET.
            std::vector<Node> sorted_vec(vec.begin(), vec.end());
            std::sort(sorted_vec.begin(), sorted_vec.end());
            for (const Node node : sorted_vec)
                h = mix_bits(h, mod(node));
            return (h & mask_node) | mark_hash;
        }

        static Node create_hash(const Node head, const adjacency_set& vec)
        {
            Node vec_hash = create_hash(vec);
            Node h        = mix_bits(vec_hash, mod(head));

            return (h & mask_node) | mark_hash;
        }

        static Node create_hash(const Node head1, const Node head2, const adjacency_set& vec)
        {
            Node current_hash = create_hash(vec);
            current_hash      = mix_bits(current_hash, mod(head1));
            current_hash      = mix_bits(current_hash, mod(head2));
            return (current_hash & mask_node) | mark_hash;
        }

        // ReadScope::subject_is_predicate applied to the two adjacency sets of
        // `fact`, as its map entry holds them (`to` = its right side, `from` =
        // its left side), for a caller that already holds both locks.
        static bool subject_is_predicate(const Node fact, const Node relation, const adjacency_set& to, const adjacency_set& from)
        {
            adjacency_set objects;
            for (const Node o : to)
                if (o != relation && from.count(o) == 0) objects.insert(o);
            return !objects.empty() && create_hash(relation, relation, objects) == fact;
        }

        // Exact-triple edge probe for a fact node: all membership checks of
        // check_fact under ONE lock scope, on references. The former
        // implementation bound const& to the BY-VALUE returns of
        // get_right/get_left -- two full adjacency copies (allocation +
        // element copy) and several rwlock pairs per call, on one of the
        // hottest engine paths.
        bool fact_edges_hold(const Node relation, const Node subject, const adjacency_set& objects) const
        {
            // Same lock order as writers (connect): left before right.
            std::shared_lock<std::shared_mutex> lock_left(_smtx_left);
            std::shared_lock<std::shared_mutex> lock_right(_smtx_right);

            // A side that a partial load did not read is empty, and the
            // subject test below fails on it. The node of a fact is a hash,
            // never a value node, so the map alone holds it.
            const auto rel = _nodes.find(relation);
            if (rel == _nodes.end()) return false; // relation node does not exist

            // Naming follows check_fact: "from" = edges out of the relation
            // node (its left side), "to" = edges into it (its right side).
            const adjacency_set& from = rel->second.left;
            const adjacency_set& to   = rel->second.right;

            if (from.count(subject) != 1 || to.count(subject) != 1) return false; // subject must be bidirectional

            for (const Node t : objects)
            {
                if (to.count(t) == 0) return false;                   // object must point to the relation
                if (t != subject && from.count(t) != 0) return false; // and must not be pointed AT (that marks subjects/predicates)
            }
            return true;
        }

        ZELPH_FORCE_INLINE bool has_left_edge(Node b, Node a) const
        {
            std::shared_lock<std::shared_mutex> lock(_smtx_right);
            const adjacency_set* const          incoming = right_of(b);
            return incoming != nullptr && incoming->count(a) == 1;
        }

        ZELPH_FORCE_INLINE bool has_right_edge(Node a, Node b) const
        {
            std::shared_lock<std::shared_mutex> lock(_smtx_left);
            const adjacency_set* const          outgoing = left_of(a);
            return outgoing != nullptr && outgoing->count(b) == 1;
        }

        bool snapshot_left_of(Node b, adjacency_set& out) const
        {
            std::shared_lock<std::shared_mutex> lock(_smtx_right);
            const adjacency_set* const          in = find_right(b);
            if (in == nullptr) return false;
            out = *in;
            return true;
        }

        // The same into a list, containing nodes whose identifiers exceed
        // `after` exclusively, arranged according to adjacency order; returns
        // how many incoming edges b has. For a reader that processes nodes in
        // a sequence of its own choosing (Unification::enumerate_by_id): a
        // copy of a set comprising over 128 items replicates its hash index,
        // which such a reader has no use for.
        size_t list_left_of(Node b, std::vector<Node>& out, Node after = 0) const
        {
            out.clear();
            std::shared_lock<std::shared_mutex> lock(_smtx_right);
            const adjacency_set* const          incoming = right_of(b);
            if (incoming == nullptr) return 0;
            for (const Node n : *incoming)
                if (n > after) out.push_back(n);
            return incoming->size();
        }

        // Size-only counterpart of snapshot_left_of: the number of incoming
        // edges of b (for a predicate node: the number of facts using it as
        // relation type) WITHOUT copying the adjacency set. Used for
        // cardinality heuristics such as condition ordering.
        ZELPH_FORCE_INLINE size_t left_count_of(Node b) const
        {
            std::shared_lock<std::shared_mutex> lock(_smtx_right);
            const adjacency_set* const          incoming = right_of(b);
            return incoming == nullptr ? 0 : incoming->size();
        }

        ZELPH_FORCE_INLINE size_t right_count_of(Node b) const
        {
            std::shared_lock<std::shared_mutex> lock(_smtx_left);
            const adjacency_set* const          outgoing = left_of(b);
            return outgoing == nullptr ? 0 : outgoing->size();
        }

        // get predecessors / incoming edges
        adjacency_set get_left(const Node b) const
        {
            std::shared_lock<std::shared_mutex> lock(_smtx_right);
            const adjacency_set* const          incoming = right_of(b);
            if (incoming == nullptr)
            {
                return {};
            }
            return *incoming;
        }

        // get successors / outgoing edges
        adjacency_set get_right(const Node b) const
        {
            std::shared_lock<std::shared_mutex> lock(_smtx_left);
            const adjacency_set* const          outgoing = left_of(b);
            if (outgoing == nullptr)
            {
                return {};
            }
            return *outgoing;
        }

        // --- ReadScope: one shared lock pair for a whole read-only region ---
        //
        // Acquires BOTH adjacency locks in shared mode (left before right --
        // the writer order of connect()) and hands out REFERENCES into the
        // node map and the array of value nodes for its lifetime. Replaces
        // sequences of get_right/get_left calls that each paid a rwlock pair
        // plus a full adjacency_set copy.
        //
        // HARD RULES for code running under a live scope:
        //  - never write to the network,
        //  - never take another network lock (no nested ReadScope),
        //  - never call the locking API: get_right/get_left/exists/
        //    check_fact/parse_relation/format/log or any output stream.
        //    std::shared_mutex shared-locking is not guaranteed reentrant,
        //    and a writer queued between two shared acquisitions deadlocks
        //    the process.
        // Pure hash arithmetic (create_hash, is_hash, is_var) and reads
        // through the scope itself are the only permitted operations.
        class ReadScope
        {
        public:
            explicit ReadScope(const Network& n)
                : _n(&n)
                , _lock_left(n._smtx_left)
                , _lock_right(n._smtx_right)
            {
            }

            ReadScope(ReadScope&&) noexcept        = default;
            ReadScope(const ReadScope&)            = delete;
            ReadScope& operator=(const ReadScope&) = delete;
            ReadScope& operator=(ReadScope&&)      = delete;

            // Successors / outgoing edges of b -- the reference counterpart
            // of Network::get_right (which reads the left side; see there).
            ZELPH_FORCE_INLINE const adjacency_set& right(const Node b) const
            {
                const adjacency_set* const outgoing = _n->left_of(b);
                return outgoing == nullptr ? empty_set() : *outgoing;
            }

            // right() and exists() in ONE probe, for callers that ask both of
            // the same node -- nullptr IS "does not exist", since create()
            // gives every node a left side and only removal takes it away.
            // The removal cascade asked three times per candidate (exists,
            // right, and right again inside parse_relation_scoped) while
            // do_find on these maps was 54 % of its profile.
            const adjacency_set* try_right(const Node b) const
            {
                return _n->find_left(b);
            }

            // Predecessors / incoming edges of b (counterpart of get_left).
            ZELPH_FORCE_INLINE const adjacency_set& left(const Node b) const
            {
                const adjacency_set* const incoming = _n->right_of(b);
                return incoming == nullptr ? empty_set() : *incoming;
            }

            bool exists(const Node a) const
            {
                return _n->find_left(a) != nullptr;
            }

            // Whether `fact`, which `relation` points to and which points
            // back to it, is the fact whose subject is that relation as well
            // as its predicate: `p p q`. The two roles share a single edge
            // there, hence the edge pair cannot tell it from a fact that has
            // only `relation` as its subject, like the declaration `p ~ ->`.
            // The distinction was only possible through the count of the
            // fact's outgoing edges, but that changed once something held
            // the fact: a rule it is part of, or a statement concerning it,
            // adds an additional edge. Its identifier is the hash of its
            // triple, and that determines the difference.
            bool subject_is_predicate(const Node fact, const Node relation) const
            {
                return Network::subject_is_predicate(fact, relation, left(fact), right(fact));
            }

        private:
            static const adjacency_set& empty_set()
            {
                static const adjacency_set empty;
                return empty;
            }

            // Pointer, not reference: keeps the defaulted move constructor.
            const Network*                      _n;
            std::shared_lock<std::shared_mutex> _lock_left; // declaration order IS lock order
            std::shared_lock<std::shared_mutex> _lock_right;
        };

        // --- Synapses (neural substrate) ---
        // A synapse is an entry in the weight store for a directed node
        // pair -- and nothing else. Creating one inserts NOTHING into the
        // adjacency maps. This makes synapses invisible to the reasoning
        // engine by construction rather than by filtering: the adjacency
        // of relation nodes (fact nodes, including every cons cell of a
        // structural number) IS their fact structure -- an edge into a
        // relation node carries the signature of an additional object, an
        // edge out of it the signature of a predicate link -- so an
        // extraneous adjacency entry on such a node corrupts its structure
        // and breaks the hash-consing identity guarantee (check_fact).
        // With synapses confined to the weight store, any node is a safe
        // neuron, including fact nodes and structural numbers.
        //
        // Shared-store caveat (deliberate): a synapse on a node pair that
        // also carries a real edge occupies the same store entry as that
        // edge's probability. The case that matters is a synapse from a
        // fact node to that fact's own predicate node, which aliases the
        // fact's probability.

        // True if a synapse (or an explicitly stored edge probability)
        // exists for the directed pair a -> b.
        bool has_synapse(Node a, Node b) const
        {
            std::shared_lock lock(_mtx_weights);
            return _weights.find(create_hash(a, b)) != _weights.end();
        }

        // Create or overwrite the synapse a -> b. Both nodes must exist.
        void set_synapse(Node a, Node b, double w)
        {
            {
                std::shared_lock<std::shared_mutex> lock_left(_smtx_left);
                if (find_left(a) == nullptr)
                {
                    throw std::runtime_error("Network::set_synapse: node " + std::to_string(a) + " does not exist");
                }
            }
            {
                std::shared_lock<std::shared_mutex> lock_right(_smtx_right);
                if (find_right(b) == nullptr)
                {
                    throw std::runtime_error("Network::set_synapse: node " + std::to_string(b) + " does not exist");
                }
            }

            std::unique_lock lock(_mtx_weights);
            _weights[create_hash(a, b)] = w;
        }

        // --- Raw edge weights (neural substrate) ---

        // Set the weight of the directed pair a -> b. Accepts existing
        // synapse entries (weight store) as well as real adjacency edges
        // (fact probabilities); rejects pairs that are neither.
        void set_edge_weight(Node a, Node b, double w)
        {
            const Node hash = create_hash(a, b);

            {
                std::unique_lock lock(_mtx_weights);
                auto             it = _weights.find(hash);
                if (it != _weights.end())
                {
                    it->second = w;
                    return;
                }
            }

            {
                std::shared_lock<std::shared_mutex> lock(_smtx_left);
                const adjacency_set* const          outgoing = left_of(a);
                if (outgoing == nullptr || outgoing->count(b) == 0)
                {
                    throw std::runtime_error("Network::set_edge_weight: no synapse and no edge " + std::to_string(a) + " -> " + std::to_string(b));
                }
            }

            // Benign race between the two lock scopes: a concurrent
            // disconnect could remove the edge here; the write below then
            // creates a value-only entry, which nothing ever reads.
            std::unique_lock lock(_mtx_weights);
            _weights[hash] = w;
        }

        // Weight of the directed edge a -> b; `fallback` if no entry exists.
        // The canonical fallback is 1 (mirroring probability semantics).
        double edge_weight(Node a, Node b, double fallback = 1.0) const
        {
            std::shared_lock lock(_mtx_weights);
            auto             it = _weights.find(create_hash(a, b));
            return it == _weights.end() ? fallback : it->second;
        }

        // --- Node annotations ---
        //
        // Values associated with a node via a key: the origin of a statement,
        // the sentence that asserted it. They are not included in the graph:
        // they do not generate a node, an edge, or a name, thus remaining
        // invisible to queries and rules, and annotating a rule's node does not
        // constitute a mention of the rule. Within each key, the values
        // maintain the sequence of their insertion, each appearing at most
        // once.
        //
        // An annotation travels with its node. A node identifier comes back -- a
        // fact that gets deleted and asserted again hashes to the same
        // identifier -- thus remove() clears the content a node carries, and
        // merge() hands it to the surviving node. A network lacking
        // annotations incurs a single atomic load in each of them. Writes occur
        // exclusively on the main thread. The annotation lock is consistently
        // the last one taken: remove() takes it while holding the adjacency
        // locks, a name merge while holding the name locks.
        using node_annotations = std::map<std::string, std::vector<std::string>, std::less<>>;

        bool has_annotations() const
        {
            return _has_annotations.load(std::memory_order_acquire);
        }

        // Adds `value` beneath `key`; returns false if it is already
        // present.
        bool annotate(const Node node, const std::string& key, const std::string& value)
        {
            if (!exists(node))
            {
                throw std::runtime_error("Network::annotate: node " + std::to_string(node) + " does not exist");
            }

            std::unique_lock lock(_mtx_annotations);
            auto&            values = _annotations[node][key];
            if (std::find(values.begin(), values.end(), value) != values.end()) return false;
            values.push_back(value);
            _has_annotations.store(true, std::memory_order_release);
            return true;
        }

        node_annotations annotations_of(const Node node) const
        {
            if (!has_annotations()) return {};
            std::shared_lock lock(_mtx_annotations);
            const auto       it = _annotations.find(node);
            return it == _annotations.end() ? node_annotations{} : it->second;
        }

        // Removes `value` from `key`, or eliminates the whole key if `value`
        // is null. Returns the count of values that were removed.
        std::size_t unannotate(const Node node, const std::string_view key, const std::string* const value)
        {
            if (!has_annotations()) return 0;
            std::unique_lock lock(_mtx_annotations);
            const auto       it = _annotations.find(node);
            if (it == _annotations.end()) return 0;
            const auto key_it = it->second.find(key);
            if (key_it == it->second.end()) return 0;

            std::size_t removed = 0;
            if (value == nullptr)
            {
                removed = key_it->second.size();
                it->second.erase(key_it);
            }
            else
            {
                auto&      values = key_it->second;
                const auto found  = std::find(values.begin(), values.end(), *value);
                if (found == values.end()) return 0;
                values.erase(found);
                removed = 1;
                if (values.empty()) it->second.erase(key_it);
            }

            if (it->second.empty()) _annotations.erase(it);
            _has_annotations.store(!_annotations.empty(), std::memory_order_release);
            return removed;
        }

        // --- Node clusters (named workspaces) ---
        //
        // A cluster records the IDs of nodes created while it is active:
        // sequential nodes (create), relation/hash nodes materialized by
        // fact() (create(Node)), trusted-import relations, and variables
        // (var). Facts that already existed are NOT recorded, so dropping a
        // cluster can never destroy pre-existing knowledge. Node IDs are
        // never altered; membership is a side table, so nodes outside any
        // cluster cost nothing. Clusters are not yet persisted by
        // save_to_file.
        //
        // Variables are tracked because a rule built inside a cluster is
        // otherwise only PARTLY rolled back: its patterns disappear while
        // the variables they were made of stay behind as isolated,
        // still-named nodes. They are exactly as "created while active" as
        // any other node.

        // The engine's own scratch clusters (Zelph::is_scratch_cluster_name).
        static bool is_scratch_cluster_name(const std::string& name) { return name.starts_with("__"); }

        void set_active_cluster(const std::string& name)
        {
            std::lock_guard lock(_mtx_clusters);
            _active_cluster.store(&_clusters[name], std::memory_order_release);
            _active_unmarked.store(&_cluster_unmarked[name], std::memory_order_release);
            _active_derived.store(&_cluster_derived[name], std::memory_order_release);
            _active_cluster_name = name;
        }

        void deactivate_cluster()
        {
            std::lock_guard lock(_mtx_clusters);
            _active_cluster.store(nullptr, std::memory_order_release);
            _active_unmarked.store(nullptr, std::memory_order_release);
            _active_derived.store(nullptr, std::memory_order_release);
            _active_cluster_name.clear();
        }

        // The scratch cluster in which a firing writes a consequence
        // (Reasoning::deduce), held outside the named clusters. It is opened
        // once per such consequence, and as an entry within the named
        // clusters, each opening allocated three map nodes and freed them upon
        // merging, along with a lock for each of the activation, the
        // restoration, and the merge. While open, it functions as the active
        // cluster under its name, recording what set_active_cluster would
        // cause it to record; keep_firing_journal merges it into the cluster
        // that was previously active, just as merge_cluster does, and
        // close_firing_journal hands it to the named clusters, where
        // drop_cluster takes it. A refutation it records is directed to
        // `_cluster_refuted` under its name, as previously. It is never
        // included in any listing.
        //
        // When a cluster with that name is active, no opening occurs and the
        // result is false.
        bool open_firing_journal(const char* const name)
        {
            std::lock_guard lock(_mtx_clusters);
            if (_active_cluster_name == name) return false;
            _firing.previous          = _active_cluster.load(std::memory_order_acquire);
            _firing.previous_unmarked = _active_unmarked.load(std::memory_order_acquire);
            _firing.previous_derived  = _active_derived.load(std::memory_order_acquire);
            _firing.previous_name     = _active_cluster_name;
            _firing.name              = name;
            _active_cluster.store(&_firing.created, std::memory_order_release);
            _active_unmarked.store(&_firing.unmarked, std::memory_order_release);
            _active_derived.store(&_firing.derived, std::memory_order_release);
            _active_cluster_name = name;
            return true;
        }

        // The previously active cluster resumes its active state and takes in
        // what the journal recorded. Returns its name, "" in the case of the
        // default cluster.
        std::string keep_firing_journal()
        {
            std::lock_guard lock(_mtx_clusters);
            restore_from_firing_journal();
            const std::string& to = _firing.previous_name;
            if (!to.empty())
            {
                for (const Node n : _firing.created)
                    _firing.previous->insert(n);
                for (const Node n : _firing.unmarked)
                    _firing.previous_unmarked->insert(n);
                keep_declarations_locked(_firing.declared, to, *_firing.previous);
                if (const auto r = _cluster_refuted.find(_firing.name); r != _cluster_refuted.end())
                {
                    auto& target_refuted = _cluster_refuted[to];
                    for (const auto& [fact, prior] : r->second)
                        target_refuted.try_emplace(fact, prior);
                }
                if (_firing.derived) *_firing.previous_derived = true;
            }
            if (!_cluster_refuted.empty()) _cluster_refuted.erase(_firing.name);
            clear_firing_journal();
            return to;
        }

        // The previously active cluster resumes its active state, and what the
        // journal recorded becomes the named cluster under its name, for
        // drop_cluster.
        void close_firing_journal()
        {
            std::lock_guard lock(_mtx_clusters);
            restore_from_firing_journal();
            auto& created = _clusters[_firing.name];
            for (const Node n : _firing.created)
                created.insert(n);
            auto& unmarked = _cluster_unmarked[_firing.name];
            for (const Node n : _firing.unmarked)
                unmarked.insert(n);
            if (!_firing.declared.empty())
            {
                auto& declared = _cluster_declared[_firing.name];
                for (const auto& [declaration, predicate] : _firing.declared)
                    declared.insert_or_assign(declaration, predicate);
            }
            bool& derived = _cluster_derived[_firing.name];
            derived       = derived || _firing.derived;
            clear_firing_journal();
        }

        std::vector<Node> firing_journal_nodes() const
        {
            std::lock_guard lock(_mtx_clusters);
            return {_firing.created.begin(), _firing.created.end()};
        }

        // move_into_cluster, using the journal as the target.
        void move_into_firing_journal(const std::vector<Node>& nodes)
        {
            std::lock_guard lock(_mtx_clusters);
            for (auto& [other, recorded] : _clusters)
                for (const Node n : nodes)
                    recorded.erase(n);
            for (const Node n : nodes)
                _firing.created.insert(n);
        }

        // Every cluster forgotten and none active, much like a new engine:
        // what a load that replaces the graph leaves behind. A cluster lists
        // node ids, and following the load, those ids name the nodes from the
        // file, which a drop of the cluster would remove.
        void forget_clusters()
        {
            std::lock_guard lock(_mtx_clusters);
            _active_cluster.store(nullptr, std::memory_order_release);
            _active_unmarked.store(nullptr, std::memory_order_release);
            _active_derived.store(nullptr, std::memory_order_release);
            _active_cluster_name.clear();
            _clusters.clear();
            _cluster_unmarked.clear();
            _cluster_refuted.clear();
            _cluster_derived.clear();
            _cluster_declared.clear();
        }

        // A cluster records what it CREATED, which is what lets a drop promise
        // never to destroy pre-existing knowledge. One change it makes to a
        // PRE-EXISTING node has to be undone all the same: asserting a
        // statement that was only a rule's ground pattern revokes that
        // marking, and the node existed, so nothing was recorded and the drop
        // undid nothing. An experiment could turn a rule's patterns into data
        // permanently -- both of them, since the ground consequence is
        // materialized with the rule.
        //
        // The line the contract draws: a marking is the ENGINE's own
        // bookkeeping about a node, not a claim anybody made. Names, merges
        // and other statements about pre-existing nodes stay outside, as
        // before.
        void note_unmarked(Node n)
        {
            if (_active_unmarked.load(std::memory_order_acquire) == nullptr) return; // fast path
            std::lock_guard lock(_mtx_clusters);
            if (_recording_paused != 0) return;
            if (auto* u = _active_unmarked.load(std::memory_order_acquire))
            {
                u->insert(n);

                // A run that claims a pattern derives it with the same
                // certainty as a run that creates a fact, and the drop takes
                // the claim back.
                if (deriving())
                    if (bool* const d = _active_derived.load(std::memory_order_acquire)) *d = true;
            }
        }

        // The revocation of `n`'s marking was undone through methods other
        // than a drop, thus no journal can reinstate it once more
        // (Zelph::restore_mention).
        void forget_unmarked(const Node n)
        {
            std::lock_guard lock(_mtx_clusters);
            for (auto& [name, unmarked] : _cluster_unmarked)
                unmarked.erase(n);
            _firing.unmarked.erase(n);
        }

        // Applying a refutation to a pre-existing fact constitutes the other
        // change of that kind: the fact is placed into the refuted index and
        // 0 is written on the edge leading to its predicate. Neither is a
        // node, so nothing was recorded, and after a drop the fact stayed
        // refuted while the marking that had refuted it was gone or a pattern
        // again. The state that the cluster found is journaled, one time per
        // fact, so that the drop can put it back. A neural weight set via the
        // same store stays outside, just as names and merges do.
        struct RefutationPrior
        {
            bool   refuted  = false; // the refuted index held the fact
            bool   weighted = false; // the weight store held an entry for its edge
            double weight   = 1.0;   // that entry
        };

        // `predicate` equals 0 for a node whose refutation writes no weight.
        void note_refutation(const Node fact, const Node predicate, const bool refuted)
        {
            if (_active_cluster.load(std::memory_order_acquire) == nullptr) return; // fast path

            RefutationPrior prior{refuted, false, 1.0};
            if (predicate != 0)
            {
                std::shared_lock lock(_mtx_weights);
                if (const auto it = _weights.find(create_hash(fact, predicate)); it != _weights.end())
                {
                    prior.weighted = true;
                    prior.weight   = it->second;
                }
            }

            std::lock_guard lock(_mtx_clusters);
            if (_recording_paused != 0) return;
            const auto* const created = _active_cluster.load(std::memory_order_acquire);
            if (created == nullptr || created->count(fact) != 0) return; // the drop removes it
            _cluster_refuted[_active_cluster_name].try_emplace(fact, prior);
        }

        // What note_refutation journaled while `name` remained active. Read
        // it BEFORE invoking take_cluster, which drops it.
        std::vector<std::pair<Node, RefutationPrior>> cluster_refutations(const std::string& name) const
        {
            std::lock_guard lock(_mtx_clusters);
            const auto      it = _cluster_refuted.find(name);
            if (it == _cluster_refuted.end()) return {};
            return {it->second.begin(), it->second.end()};
        }

        // The entry for weight from a -> b has been eliminated: the edge
        // now reads as 1 again.
        void erase_weight(const Node a, const Node b)
        {
            std::unique_lock lock(_mtx_weights);
            _weights.erase(create_hash(a, b));
        }

        // The pattern markings revoked while `name` was active, without
        // touching the bookkeeping -- cluster_nodes' sibling. Read it BEFORE
        // take_cluster, which drops both sets.
        std::vector<Node> cluster_unmarked(const std::string& name) const
        {
            std::lock_guard lock(_mtx_clusters);
            const auto      it = _cluster_unmarked.find(name);
            if (it == _cluster_unmarked.end()) return {};
            return {it->second.begin(), it->second.end()};
        }

        // Whether a run derived facts into the cluster: a node was recorded
        // within it while a derivation scope was open. A drop of such a
        // cluster takes consequences whose premises might reside outside it,
        // which a seeded run does not derive again (Reasoning::note_removal).
        // Read it BEFORE take_cluster, which drops it.
        bool cluster_derived(const std::string& name) const
        {
            std::lock_guard lock(_mtx_clusters);
            const auto      it = _cluster_derived.find(name);
            return it != _cluster_derived.end() && it->second;
        }

        // The provisional relation-type declarations that `name` recorded
        // (note_declaration), each paired with its predicate. Read it BEFORE
        // take_cluster or merge_cluster, which drop it.
        std::vector<std::pair<Node, Node>> cluster_declarations(const std::string& name) const
        {
            std::lock_guard lock(_mtx_clusters);
            const auto      it = _cluster_declared.find(name);
            if (it == _cluster_declared.end()) return {};
            return {it->second.begin(), it->second.end()};
        }

        // The recording has been suspended: within the active cluster,
        // neither a newly created node nor a revoked marking is recorded.
        // Nested pauses are accounted for; see Zelph::ClusterRecordingPause.
        void pause_cluster_recording()
        {
            std::lock_guard lock(_mtx_clusters);
            ++_recording_paused;
        }
        void resume_cluster_recording()
        {
            std::lock_guard lock(_mtx_clusters);
            --_recording_paused;
        }

        // The scope of a run, opened by Reasoning::run; scopes are nested
        // within one another.
        void enter_derivation() { _derivations.fetch_add(1, std::memory_order_acq_rel); }
        void leave_derivation() { _derivations.fetch_sub(1, std::memory_order_acq_rel); }
        bool deriving() const { return _derivations.load(std::memory_order_acquire) != 0; }

        std::string active_cluster_name() const
        {
            std::lock_guard lock(_mtx_clusters);
            return _active_cluster_name;
        }

        std::vector<std::pair<std::string, size_t>> list_clusters() const
        {
            std::lock_guard                             lock(_mtx_clusters);
            std::vector<std::pair<std::string, size_t>> out;
            out.reserve(_clusters.size());
            for (const auto& [name, nodes] : _clusters)
                out.emplace_back(name, nodes.size());
            return out;
        }

        // The nodes a cluster has recorded so far, WITHOUT touching the
        // bookkeeping -- take_cluster's read-only sibling. What it answers is
        // "which of these nodes are new", because a cluster records exactly
        // what was created while it was active.
        std::vector<Node> cluster_nodes(const std::string& name) const
        {
            std::lock_guard lock(_mtx_clusters);
            const auto      it = _clusters.find(name);
            if (it == _clusters.end()) return {};
            return {it->second.begin(), it->second.end()};
        }

        // Bookkeeping only: wherever `from` was recorded, record `into`
        // instead -- or nothing at all when `into` is 0. A node that is
        // RE-CREATED under a different id is the same knowledge under a new
        // name, so it has to inherit the answer to "was this new?"; recording
        // it afresh instead would put a repaired PRE-EXISTING fact into the
        // active cluster, and dropping that cluster would then destroy it.
        void retag_cluster_member(const Node from, const Node into)
        {
            std::lock_guard lock(_mtx_clusters);
            for (auto& [name, nodes] : _clusters)
            {
                if (nodes.erase(from) != 0) nodes.insert(into);
            }

            // The journals of the drop also follow the node: a pattern marking
            // that the cluster revoked, and the state that a refutation within
            // the cluster found. Indexed by the prior identifier, they
            // restored nothing once a name merge had re-created the fact, and
            // the fact remained either claimed or refuted. A node that is folded
            // into an existing one goes through fold_cluster_member.
            for (auto& [name, unmarked] : _cluster_unmarked)
            {
                if (unmarked.erase(from) != 0) unmarked.insert(into);
            }
            for (auto& [name, declared] : _cluster_declared)
            {
                const auto it = declared.find(from);
                if (it == declared.end()) continue;
                const Node predicate = it->second;
                declared.erase(it);
                declared.insert_or_assign(into, predicate);
            }
            for (auto& [name, refuted] : _cluster_refuted)
            {
                const auto it = refuted.find(from);
                if (it == refuted.end()) continue;
                const RefutationPrior prior = it->second;
                refuted.erase(it);
                refuted.try_emplace(into, prior);
            }
        }

        // A node, in relation to the drop of a cluster, is either a
        // claim -- specifically an asserted fact -- or not, and either
        // refuted or not.
        struct FoldState
        {
            bool claimed = false;
            bool refuted = false;
        };

        // Bookkeeping only, for a name merge that folds `from` into `into`, a
        // node that was already present. The two become a single node
        // henceforth, and what a drop takes back from it depends on what its
        // two components were before the cluster: a part the cluster created
        // was absent, a part whose state the cluster changed was in the state
        // recorded in its journal, and any other part was in the state
        // `*_state` gives, the one it held immediately before the fold.
        //
        // The survivor remains a member of the cluster that created `into`
        // precisely when every component was created by some cluster. A
        // component not created by any cluster represents knowledge
        // originating from outside every cluster, which a drop never
        // eliminates: if the cluster had created `into` and `from` arrived from
        // outside, the drop removed the survivor along with everything built on
        // the older node, including a rule written before the cluster.
        //
        // Two clusters, each having created a single component, cannot
        // simultaneously own the survivor, because dropping either would take
        // it, thus the cluster of `into` holds the survivor: `.name jim jon`
        // folds the node that held the name `jon` into `jim`, and the survivor
        // stays with the cluster that created `jim`. Dropping the other cluster
        // keeps it, while dropping the owner also takes the other cluster's
        // share. Previously, each cluster read the other's component as
        // knowledge from outside, and the survivor outlived both drops.
        //
        // The journals subsequently contain what the drop must reverse on the
        // survivor: a claim made by a cluster, provided no component was
        // claimed outside every cluster, and a refutation made by a cluster,
        // provided no component was refuted outside every cluster. Among two
        // clusters, the one that made the claim or the refutation of `into`
        // owns it, and otherwise the one that made that of `from`. A claim
        // that the cluster keeping the survivor made of either part stays
        // with that cluster, regardless of which of the two nodes the name was
        // given to.
        // A refutation that the keeping cluster made of either part stays with
        // that cluster in the same way. The return value names the cluster whose drop
        // takes the survivor's refutation back, being empty if no drop performs this,
        // and nothing if neither part was refuted. `rehash_dependents` forwards it as
        // `keeper` to the fold of the two refutation markings, which records the
        // marking's survivor within that cluster exclusively, ensuring the marking
        // goes exactly when the refutation ceases. According to the rule for nodes,
        // the marking stayed with the cluster that created the marking of `into`, and
        // after `.name jim jon`, the drop of a cluster that had refuted only
        // `jim sleeps nil` took the refutation that the keeping cluster had
        // established for `jon sleeps nil`.
        // Previously, the journal entry of a refuted fact remained in place
        // when a fact refuted outside the cluster was folded into it, and the
        // drop then undid the outside refutation as well.
        std::optional<std::string> fold_cluster_member(const Node from, const Node into, const FoldState from_state, const FoldState into_state, const std::optional<std::string>& keeper = std::nullopt)
        {
            // The impact of clusters on each component: the cluster responsible
            // for its creation, the one that revoked its pattern marking, and
            // the one that journaled a refutation of it, along with the state
            // that refutation found.
            struct Part
            {
                const std::string* created = nullptr;
                const std::string* revoked = nullptr;
                const std::string* refuted = nullptr;
                RefutationPrior    prior;
            };

            std::lock_guard lock(_mtx_clusters);
            Part            of_from;
            Part            of_into;
            for (auto& [name, nodes] : _clusters)
            {
                if (nodes.erase(from) != 0) of_from.created = &name;
                if (nodes.count(into) != 0) of_into.created = &name;

                auto& unmarked = _cluster_unmarked[name];
                if (unmarked.erase(from) != 0) of_from.revoked = &name;
                if (unmarked.erase(into) != 0) of_into.revoked = &name;

                if (const auto declared = _cluster_declared.find(name); declared != _cluster_declared.end()) declared->second.erase(from);

                auto& refuted = _cluster_refuted[name];
                for (auto [n, part] : {std::pair{from, &of_from}, std::pair{into, &of_into}})
                {
                    if (const auto it = refuted.find(n); it != refuted.end())
                    {
                        part->refuted = &name;
                        part->prior   = it->second;
                        refuted.erase(it);
                    }
                }
            }

            const std::string* member = of_from.created != nullptr && of_into.created != nullptr ? of_into.created : nullptr;
            if (keeper)
            {
                const auto kept = keeper->empty() ? _clusters.end() : _clusters.find(*keeper);
                member          = kept != _clusters.end() ? &kept->first : nullptr;
                for (auto& [name, nodes] : _clusters)
                    if (&name != member) nodes.erase(into);
                if (member != nullptr) kept->second.insert(into);
            }
            else if (member == nullptr)
                for (auto& [name, nodes] : _clusters)
                    nodes.erase(into);

            const bool claimed_outside = (from_state.claimed && of_from.created == nullptr && of_from.revoked == nullptr)
                                      || (into_state.claimed && of_into.created == nullptr && of_into.revoked == nullptr);
            if ((from_state.claimed || into_state.claimed) && !claimed_outside)
            {
                const Part&              made  = into_state.claimed ? of_into : of_from;
                const std::string* const owner = made.revoked != nullptr ? made.revoked : made.created;

                // No entry is needed for a claim that the cluster keeping the
                // survivor made of either part: the claim persists for as long
                // as the survivor exists, and that cluster's drop removes the
                // survivor. When `into` alone determined the owner, the claim
                // went to the other cluster if that cluster had claimed
                // `into`, and its drop revoked the claim that the keeping
                // cluster had made itself.
                const auto claimed_by_member = [member](const Part& part, const FoldState state)
                { return state.claimed && (part.revoked != nullptr ? part.revoked : part.created) == member; };
                if (member == nullptr || (!claimed_by_member(of_from, from_state) && !claimed_by_member(of_into, into_state)))
                    _cluster_unmarked[*owner].insert(into);
            }

            const auto refuted_before = [](const Part& part, const FoldState state)
            { return part.created == nullptr && (part.refuted != nullptr ? part.prior.refuted : state.refuted); };
            if (!from_state.refuted && !into_state.refuted) return std::nullopt;
            if (refuted_before(of_from, from_state) || refuted_before(of_into, into_state)) return std::string{};

            const auto refuted_by_member = [member](const Part& part, const FoldState state)
            { return state.refuted && (part.refuted != nullptr ? part.refuted : part.created) == member; };
            if (member != nullptr && (refuted_by_member(of_from, from_state) || refuted_by_member(of_into, into_state))) return *member;

            const Part&              made  = into_state.refuted ? of_into : of_from;
            const std::string* const owner = made.refuted != nullptr ? made.refuted : made.created;
            if (owner != member) _cluster_refuted[*owner].emplace(into, of_into.refuted != nullptr ? of_into.prior : of_from.prior);
            return *owner;
        }

        // The relation-type `declaration` of `predicate`, which is implicitly
        // created by fact() for the first fact of a predicate and stored in
        // the active cluster as provisional, is removed along with that fact
        // by a drop unless something outside the record still uses it
        // (Zelph::keep_shared_declarations), and is passed onward as
        // specified by keep_declarations_locked. A firing's journal records
        // it in the identical manner.
        void note_declaration(const Node declaration, const Node predicate)
        {
            if (_active_cluster.load(std::memory_order_acquire) == nullptr) return; // fast path
            std::lock_guard lock(_mtx_clusters);
            if (_recording_paused != 0) return;
            auto* const created = _active_cluster.load(std::memory_order_acquire);
            if (created == nullptr) return;

            auto* const declared = created == &_firing.created ? &_firing.declared : &_cluster_declared[_active_cluster_name];
            created->insert(declaration);
            declared->insert_or_assign(declaration, predicate);
            if (deriving())
                if (bool* const d = _active_derived.load(std::memory_order_acquire)) *d = true;
        }

        // Bookkeeping exclusively: `nodes` exit the cluster that originally
        // recorded them and are recorded solely in `name`, so that a drop of
        // `name` removes precisely those nodes (Zelph::drop_query_text).
        // An empty `name` is the default cluster: the nodes are then
        // recorded in none (zelph/dedup-rule). `provisional` names the
        // provisional declarations among `nodes` whose record has already
        // been removed (cluster_declarations).
        void move_into_cluster(const std::string& name, const std::vector<Node>& nodes, const std::vector<std::pair<Node, Node>>& provisional = {})
        {
            std::lock_guard lock(_mtx_clusters);
            for (auto& [other, recorded] : _clusters)
                for (const Node n : nodes)
                    recorded.erase(n);

            // A provisional declaration is placed in the location where
            // keeping the cluster that recorded it would put it.
            ankerl::unordered_dense::map<Node, Node> moved(provisional.begin(), provisional.end());
            for (auto& [other, declared] : _cluster_declared)
                for (const Node n : nodes)
                    if (const auto it = declared.find(n); it != declared.end())
                    {
                        moved.insert_or_assign(it->first, it->second);
                        declared.erase(it);
                    }

            if (name.empty()) return;
            auto& target = _clusters[name];
            for (const Node n : nodes)
                target.insert(n);
            keep_declarations_locked(moved, name, target);
        }

        // Removes the bookkeeping and hands the node list to the caller
        // (Zelph::drop_cluster removes the nodes themselves). Deactivates
        // the cluster if it was active. Empty result if the name is unknown.
        std::vector<Node> take_cluster(const std::string& name)
        {
            std::lock_guard lock(_mtx_clusters);
            auto            it = _clusters.find(name);
            if (it == _clusters.end()) return {};
            std::vector<Node> nodes(it->second.begin(), it->second.end());
            if (_active_cluster.load(std::memory_order_acquire) == &it->second)
            {
                _active_cluster.store(nullptr, std::memory_order_release);
                _active_unmarked.store(nullptr, std::memory_order_release);
                _active_derived.store(nullptr, std::memory_order_release);
                _active_cluster_name.clear();
            }
            _clusters.erase(it);
            _cluster_unmarked.erase(name);
            _cluster_refuted.erase(name);
            _cluster_derived.erase(name);
            _cluster_declared.erase(name);
            return nodes;
        }

        // Set union, then erases `from`. to == "" merges into the default
        // cluster: the bookkeeping is dropped, the nodes become ordinary
        // nodes. No edges are touched in either case.
        bool merge_cluster(const std::string& from, const std::string& to)
        {
            std::lock_guard lock(_mtx_clusters);
            auto            it = _clusters.find(from);
            if (it == _clusters.end() || from == to) return it != _clusters.end() && from == to;
            if (!to.empty())
            {
                auto& target = _clusters[to];
                for (Node n : it->second)
                    target.insert(n);

                // A merge commits the bookkeeping, so the revocations travel
                // with the nodes: merging into `default` (to == "") drops both
                // and turns everything into ordinary state, which is what
                // committing an experiment means.
                if (const auto u = _cluster_unmarked.find(from); u != _cluster_unmarked.end())
                {
                    auto& target_unmarked = _cluster_unmarked[to];
                    for (Node n : u->second)
                        target_unmarked.insert(n);
                }

                // And the refutations: the prior state of the fact
                // belonging to the target is the older one, thus it is
                // kept.
                if (const auto r = _cluster_refuted.find(from); r != _cluster_refuted.end())
                {
                    auto& target_refuted = _cluster_refuted[to];
                    for (const auto& [fact, prior] : r->second)
                        target_refuted.try_emplace(fact, prior);
                }

                // So does the flag indicating that a run derived into it: the
                // target now holds those derivations.
                if (const auto d = _cluster_derived.find(from); d != _cluster_derived.end() && d->second)
                    _cluster_derived[to] = true;

                if (const auto dcl = _cluster_declared.find(from); dcl != _cluster_declared.end())
                    keep_declarations_locked(dcl->second, to, target);
            }
            if (_active_cluster.load(std::memory_order_acquire) == &it->second)
            {
                _active_cluster.store(nullptr, std::memory_order_release);
                _active_unmarked.store(nullptr, std::memory_order_release);
                _active_derived.store(nullptr, std::memory_order_release);
                _active_cluster_name.clear();
            }
            _clusters.erase(it);
            _cluster_unmarked.erase(from);
            _cluster_refuted.erase(from);
            _cluster_derived.erase(from);
            _cluster_declared.erase(from);
            return true;
        }

#ifdef NDEBUG
    protected:
#endif
        // See node_entry. The map's keys and its load factor are modified
        // solely when both adjacency locks are held exclusively, and a side's
        // sets are updated under that side's lock -- `left` under _smtx_left
        // and `right` under _smtx_right. A load fills the map without those
        // locks (load_left, load_right, finish_load): no reads occur while a
        // load is in progress.
        node_map _nodes;

        // The entries where either the left or right side is absent (see
        // node_entry), written with the map and with the array of value
        // nodes, whose entries they count as well: both stay 0 unless a
        // partial load read one side of a node without the other.
        std::size_t _absent_left{0};
        std::size_t _absent_right{0};

        // See set_large_load_factor and apply_load_factor.
        float       _large_load_factor{node_map_sizing::default_load_factor};
        float       _default_large_load_factor{node_map_sizing::default_load_factor};
        std::size_t _large_factor_from{std::numeric_limits<std::size_t>::max()};

        // See reserve_for_load and NodeMapState: the number of buckets the
        // most recent load started inserting into, following its reserve if
        // any was made, the entries it reserved, and the doublings that
        // occurred during insertion.
        std::size_t _load_buckets{0};
        std::size_t _load_reserved{0};
        std::size_t _load_growths{0};

        // See value_node_array. The array's size, the entries it marks as
        // gone, and the slots of the value nodes, which the value store
        // keeps (ValueStore::slots), change solely when both adjacency
        // locks are held exclusively, and a side's sets are updated under
        // that side's lock, as for the node map. `_value_direct` is the
        // number of leading entries that stand at the sequence number of
        // their node: the numbers below which none is missing, as far as
        // the array reaches (note_value_slots). In a network whose value
        // nodes have every number from 0 onward, that is every entry, and a
        // lookup compares the number of a node with it and with nothing
        // else. `_value_nodes_live` counts the entries
        // that are not gone, those with one side among them, which
        // _absent_left and _absent_right count beside those of the map, and
        // `_value_nodes_with_text` those among them whose literal the store
        // holds: every one of them, unless a load left texts of its file
        // unread (value_section).
        value_node_array _value_nodes;
        std::uint64_t    _value_direct{0};
        std::size_t      _value_nodes_live{0};
        std::size_t      _value_nodes_with_text{0};

        // The entries of the value nodes that a load met below one with a
        // slot, each under the number of its node, until the end of the
        // load puts them into the array (ValueSlots::Late,
        // order_value_nodes). Empty outside a load.
        ValueSlots::Late<node_entry> _late_value_nodes;

        // The entry of `n`: the node map's, or, for a value node, the one in
        // the array at its slot, or null if neither holds it,
        // which is the case for a value node that is gone. Under the lock of
        // one side at least: every writer of the array holds both locks.
        //
        // The map is probed first, and the id class is tested only once it
        // has missed. No value node stands in the map, so a lookup of one
        // costs a probe that misses, and a lookup of any other node costs
        // the probe alone, with the test added only where the id is no
        // node. What follows the test stays out of line (value_entry). The
        // lookup is inline in every reader that makes it
        // (ZELPH_FORCE_INLINE). A reader marked the same way is itself
        // inline wherever it is called; any other, get_left, get_right,
        // and probability among them, is inline where the compiler
        // decides so.
        ZELPH_FORCE_INLINE const node_entry* entry_of(const Node n) const
        {
            const auto it = _nodes.find(n);
            if (it != _nodes.end()) return &it->second;
            return is_literal(n) ? value_entry(n) : nullptr;
        }
        ZELPH_FORCE_INLINE node_entry* entry_of(const Node n)
        {
            return const_cast<node_entry*>(std::as_const(*this).entry_of(n));
        }

        // The entry of the value node `n` in the array, or null if its
        // sequence number has no slot, if the array holds no entry at its
        // slot, or if it holds that of a node that is gone, which has two
        // absent sides. An entry of which a partial load read one side is an
        // entry, as in the node map. A number below `_value_direct` is the
        // slot itself; any other is led to its slot by the rank of the
        // number (ValueSlots::slot_of), which answers none for a number
        // that no value node of the network has.
        ZELPH_NOINLINE const node_entry* value_entry(const Node n) const
        {
            const std::uint64_t sequence = n & ValueStore::id_payload;
            if (sequence >= _value_direct) return value_entry_behind_gap(sequence);
            const node_entry& entry = _value_nodes[static_cast<std::size_t>(sequence)];
            return entry.left.is_absent() && entry.right.is_absent() ? nullptr : &entry;
        }

        // The same for a sequence number that is not below `_value_direct`,
        // out of line: the lookup of a network without a gap pays for the
        // comparison above and for nothing of the rank.
        ZELPH_NOINLINE const node_entry* value_entry_behind_gap(const std::uint64_t sequence) const
        {
            const std::uint64_t slot = _values.slots().slot_of(sequence);
            if (slot >= _value_nodes.size()) return nullptr;
            const node_entry& entry = _value_nodes[static_cast<std::size_t>(slot)];
            return entry.left.is_absent() && entry.right.is_absent() ? nullptr : &entry;
        }
        node_entry* value_entry(const Node n)
        {
            return const_cast<node_entry*>(std::as_const(*this).value_entry(n));
        }

        // The left or the right side of `n`, or null if it lacks that side:
        // `n` does not exist, or a partial load did not read that side. Under
        // the lock of that side.
        //
        // The side itself is tested only while at least one entry lacks a
        // side, ensuring that exists() reads no more than the key in each
        // session that does not have a one-sided partial load.
        ZELPH_FORCE_INLINE adjacency_set* find_left(const Node n)
        {
            node_entry* const entry = entry_of(n);
            return entry == nullptr || (_absent_left != 0 && entry->left.is_absent()) ? nullptr : &entry->left;
        }
        ZELPH_FORCE_INLINE const adjacency_set* find_left(const Node n) const
        {
            const node_entry* const entry = entry_of(n);
            return entry == nullptr || (_absent_left != 0 && entry->left.is_absent()) ? nullptr : &entry->left;
        }
        ZELPH_FORCE_INLINE adjacency_set* find_right(const Node n)
        {
            node_entry* const entry = entry_of(n);
            return entry == nullptr || (_absent_right != 0 && entry->right.is_absent()) ? nullptr : &entry->right;
        }
        ZELPH_FORCE_INLINE const adjacency_set* find_right(const Node n) const
        {
            const node_entry* const entry = entry_of(n);
            return entry == nullptr || (_absent_right != 0 && entry->right.is_absent()) ? nullptr : &entry->right;
        }

        // The left or the right side of `n` as its entry holds it, also
        // where a partial load did not read it, or null if no entry holds
        // `n`: for a reader to whom an absent side reads as the empty set
        // it is. Under the lock of that side.
        ZELPH_FORCE_INLINE const adjacency_set* left_of(const Node n) const
        {
            const node_entry* const entry = entry_of(n);
            return entry == nullptr ? nullptr : &entry->left;
        }
        ZELPH_FORCE_INLINE const adjacency_set* right_of(const Node n) const
        {
            const node_entry* const entry = entry_of(n);
            return entry == nullptr ? nullptr : &entry->right;
        }

        // Calls `f` with each value node, in the order of the sequence
        // numbers, which is that of the slots: each entry with a left side,
        // as exists() says. Under the left lock at least.
        template <typename F>
        void for_each_value_node(F&& f) const
        {
            for (ValueSlots::Cursor value(_values.slots()); !value.done() && value.slot() < _value_nodes.size(); value.next())
                if (!_value_nodes[static_cast<std::size_t>(value.slot())].left.is_absent()) f(ValueStore::id_class | static_cast<Node>(value.sequence()));
        }

        // The entry at `slot`, which the array is extended to hold: the
        // slots between its end and this one get entries that are gone,
        // being those of value nodes whose adjacency the network was not
        // given. Under both locks, held exclusively, or within a load.
        node_entry& value_slot(const std::size_t slot)
        {
            if (_value_nodes.size() <= slot)
            {
                do
                    _value_nodes.emplace_back(absent_value_entry());
                while (_value_nodes.size() <= slot);
                note_value_slots();
            }
            return _value_nodes[slot];
        }

        // An entry that is gone: two absent sides. It is to be moved into
        // the place it takes, since a copy of it is the entry of a value
        // node that exists (value_node_array).
        static node_entry absent_value_entry()
        {
            return node_entry{adjacency_set::absent(), adjacency_set::absent()};
        }

        static bool is_absent_value_entry(const node_entry& entry)
        {
            return entry.left.is_absent() && entry.right.is_absent();
        }

        // Brings `_value_direct` up to date with the slots and with the
        // size of the array, once the array has grown or the slots were put
        // in order: the numbers below which none is missing grow only with
        // a slot behind the end of the array. A count that lags behind
        // sends a lookup the long way round, which answers the same.
        void note_value_slots()
        {
            _value_direct = (std::min<std::uint64_t>)(_values.slots().direct(), _value_nodes.size());
        }

        // Gives the value node `id`, which the store has just taken, its
        // entry in the array, present and empty, at the slot the store gave
        // it: the one behind the last. Under both locks, held exclusively.
        void create_value_entry(const Node id)
        {
            node_entry& entry = value_slot(static_cast<std::size_t>(_values.slot_of(id)));
            entry.left        = adjacency_set{};
            entry.right       = adjacency_set{};
            ++_value_nodes_live;
            ++_value_nodes_with_text;
        }

        // Gives `n` both sides, present and empty. The callers have ensured
        // that `n` lacks a left side; a right side that a partial load read
        // is emptied, so the node begins with no edges, just like every node
        // created. Under both locks, held exclusively. A value node has its
        // entry in the array, which literal() alone gives it: an id of that
        // class reaching this point is refused, and the map stays without
        // it.
        void create_entry(const Node n)
        {
            if (is_literal(n)) refuse_value_node_in_map(n);
            const auto [it, inserted] = _nodes.try_emplace(n);
            if (inserted)
            {
                note_inserted();
                return;
            }
            if (it->second.left.is_absent()) --_absent_left;
            if (it->second.right.is_absent()) --_absent_right;
            it->second.left  = adjacency_set{};
            it->second.right = adjacency_set{};
        }

        // A side as a load reads it from the file, for a node whose entry
        // might already hold the opposite side: a new entry holds the
        // opposite side as absent until it is read too. A side read twice
        // keeps the second reading.
        //
        // A side of a value node goes into the array of value nodes, at the
        // slot of the node, and the node map stays without it
        // (loaded_value_entry). The two counts of absent sides cover the
        // entries of the array as they cover those of the map.
        void load_left(const Node n, adjacency_set&& adj)
        {
            if (is_literal(n))
            {
                node_entry& entry = loaded_value_entry(n);
                if (entry.left.is_absent() && entry.right.is_absent())
                {
                    note_loaded_value_node(n);
                    ++_absent_right;
                }
                else if (entry.left.is_absent())
                {
                    --_absent_left;
                }
                entry.left = std::move(adj);
                return;
            }
            const auto [it, inserted] = _nodes.try_emplace(n);
            if (inserted)
            {
                it->second.right = adjacency_set::absent();
                ++_absent_right;
            }
            else if (it->second.left.is_absent())
            {
                --_absent_left;
            }
            it->second.left = std::move(adj);
        }
        void load_right(const Node n, adjacency_set&& adj)
        {
            if (is_literal(n))
            {
                node_entry& entry = loaded_value_entry(n);
                if (entry.left.is_absent() && entry.right.is_absent())
                {
                    note_loaded_value_node(n);
                    ++_absent_left;
                }
                else if (entry.right.is_absent())
                {
                    --_absent_right;
                }
                entry.right = std::move(adj);
                return;
            }
            const auto [it, inserted] = _nodes.try_emplace(n);
            if (inserted)
            {
                it->second.left = adjacency_set::absent();
                ++_absent_left;
            }
            else if (it->second.right.is_absent())
            {
                --_absent_right;
            }
            it->second.right = std::move(adj);
        }

        // The entry for the value node `n` of a file: the one in the array
        // at the slot of the node, which is the one its value took, where
        // the load read the value first, and the next one for a node above
        // every other (ValueStore::take_slot); or, for a node that comes
        // below one with a slot and has none, the entry that the load keeps
        // under its number until its end (_late_value_nodes), which stays
        // where it is until the next such node is entered.
        // The literal counter of the file bounds the ids of its value nodes
        // (begin_value_load): an id of the class from the counter upward is
        // refused, and so is every id of the class in a file whose header
        // records no counter, which holds no value node. The network numbers
        // its value nodes on from the counter, so a node of the file from
        // the counter upward would share its id with one created later.
        ZELPH_NOINLINE node_entry& loaded_value_entry(const Node n)
        {
            const std::uint64_t sequence = n & ValueStore::id_payload;
            const std::uint64_t counter  = _values.counter();
            if (counter == 0)
                throw std::runtime_error("The file holds node " + std::to_string(n) + ", whose id is of the class of value nodes (literals), but its header records no literal "
                                                                                      "counter, below which every value node of a file lies. An engine without value nodes "
                                                                                      "writes such a file when it saves a network that it loaded from a file with a value "
                                                                                      "section: it writes the value nodes without their texts and without the counter.");
            if (sequence >= counter)
                throw std::runtime_error("The file holds node " + std::to_string(n) + ", whose id is of the class of value nodes (literals) with the sequence number "
                                         + std::to_string(sequence) + ", but its header gives " + std::to_string(counter)
                                         + " as the literal counter, below which every value node of a file lies.");
            const std::uint64_t slot = _values.take_slot(sequence);
            if (slot != ValueSlots::none) return value_slot(static_cast<std::size_t>(slot));
            return _late_value_nodes.obtain(sequence, []
                                            { return absent_value_entry(); });
        }

        // Counts a value node whose entry a load has just made, and counts
        // it among those with a text if the store holds its literal already.
        void note_loaded_value_node(const Node n)
        {
            ++_value_nodes_live;
            if (_values.holds(n)) ++_value_nodes_with_text;
        }

        // The refusal of create_entry, out of its way.
        [[noreturn]] static void refuse_value_node_in_map(const Node n)
        {
            throw std::logic_error("Network: node " + std::to_string(n) + " is of the class of value nodes, whose adjacency lies in the array of value nodes, and only Network::literal creates one");
        }

        // What a load does for the value nodes of its file: begin_value_load
        // with what the header says, once the graph is cleared; the
        // adjacency chunks (load_left, load_right); and, for each chunk of
        // the value section it reads, the values of the chunk (load_value)
        // and value_chunk_read. Without the adjacency locks, as the load
        // fills the node map.
        //
        // `counter` is the literal counter of the file and `chunks` the
        // number of chunks of its value section. Until each of them has
        // been read, the graph lacks texts of its file, and no value node
        // is created in it (require_known_literals). What an earlier load
        // left is gone with the graph it left, a refused one included.
        void begin_value_load(const std::uint64_t counter, const std::uint32_t chunks)
        {
            _load_refused.store(false, std::memory_order_release);
            _value_section                = {};
            _value_section.chunks_in_file = chunks;
            _values_partial.store(chunks != 0, std::memory_order_release);
            if (counter == 0 && chunks == 0) return;

            std::unique_lock<std::shared_mutex> lock_values(_smtx_values);
            _values.set_counter(counter);
            _values_awake.store(true, std::memory_order_release);
        }

        // Enters the literal of the value node `id` of a chunk into the
        // store (ValueStore::load), and counts the node among those with a
        // text if the graph holds its adjacency. Under the store's lock.
        void load_value(const Node id, const std::uint32_t datatype, const std::uint32_t tag, const std::string_view lexical)
        {
            const std::uint64_t     slot  = _values.load(id, datatype, tag, lexical);
            const node_entry* const entry = slot != ValueSlots::none ? (slot < _value_nodes.size() ? &_value_nodes[static_cast<std::size_t>(slot)] : nullptr)
                                                                     : std::as_const(_late_value_nodes).find(id & ValueStore::id_payload);
            if (entry != nullptr && !is_absent_value_entry(*entry)) ++_value_nodes_with_text;
        }

        // The array of the value nodes as the end of a load moves it
        // (ValueSlots::order), with the entries of the late value nodes
        // beside it. The array is extended as a load extends it, by entries
        // that are gone (value_slot), and a slot that a value node without
        // an entry takes gets two absent sides, made for it and not copied
        // (value_node_array).
        struct ValueNodeColumn
        {
            Network& network;

            std::size_t size() const { return network._value_nodes.size(); }
            bool        live(const std::size_t slot) const { return slot < network._value_nodes.size() && !is_absent_value_entry(network._value_nodes[slot]); }
            static bool gone(const node_entry& entry) { return is_absent_value_entry(entry); }

            // live() of the 64 slots from `first` onward, as bits.
            std::uint64_t live_word(const std::size_t first) const
            {
                const std::size_t size = network._value_nodes.size();
                if (first >= size) return 0;
                const std::size_t here = (std::min<std::size_t>)(64, size - first);
                std::uint64_t     bits = 0;
                for (std::size_t i = 0; i < here; ++i)
                    bits |= std::uint64_t{!is_absent_value_entry(network._value_nodes[first + i])} << i;
                return bits;
            }
            void extend(const std::size_t size)
            {
                if (size != 0) network.value_slot(size - 1);
            }
            void truncate(const std::size_t size)
            {
                while (network._value_nodes.size() > size)
                    network._value_nodes.pop_back();
                network._value_nodes.shrink_to_fit();
            }
            void move(const std::size_t from, const std::size_t to) { network._value_nodes[to] = std::move(network._value_nodes[from]); }
            void put(const std::size_t slot, node_entry& entry) { network._value_nodes[slot] = std::move(entry); }
            void vacate(const std::size_t slot)
            {
                node_entry& entry = network._value_nodes[slot];
                entry.left        = adjacency_set::absent();
                entry.right       = adjacency_set::absent();
            }
            ValueSlots::Late<node_entry>& late() { return network._late_value_nodes; }
        };

        // Ends a load for the slots of the value nodes, once it has read
        // what it reads (ValueSlots::order): the value nodes that came
        // below one with a slot get theirs, in the order of the sequence
        // numbers, or the slots that the load assumed for numbers it did
        // not meet are closed, and the records of the store and the entries
        // of the array move accordingly. Nothing moves after a load that
        // was given its value nodes in ascending order, as the adjacency of
        // a file and the values of a datatype give them, or that read a
        // value for every number whose slot it assumed: such a load passes
        // after one test. Called by a load, as the load fills the array,
        // before anything walks the value nodes in the order of their
        // numbers.
        //
        // An exception, which a lack of memory alone raises here, leaves the
        // records or the entries at other slots than their nodes: the value
        // nodes of the load are given up then, as after a load that was
        // refused on its way.
        void order_value_nodes()
        {
            if (!_values.unsettled() && _late_value_nodes.empty()) return;
            try
            {
                std::unique_lock<std::shared_mutex> lock_values(_smtx_values);
                ValueNodeColumn                     entries{*this};
                _values.order(entries);
                note_value_slots();
            }
            catch (...)
            {
                // The value nodes go, and the sides that a partial load
                // left absent in their entries leave the two counts with
                // them: an entry with one side is counted there, wherever
                // it stands by now.
                const auto uncount = [this](const node_entry& entry)
                {
                    if (entry.left.is_absent() && !entry.right.is_absent()) --_absent_left;
                    if (entry.right.is_absent() && !entry.left.is_absent()) --_absent_right;
                };
                for (const node_entry& entry : _value_nodes)
                    uncount(entry);
                _late_value_nodes.for_each(uncount);
                clear_values();
                note_refused_load();
                throw;
            }
        }

        // Called once a chunk of the value section has been read whole.
        void value_chunk_read()
        {
            if (++_value_section.chunks_read == _value_section.chunks_in_file) _values_partial.store(false, std::memory_order_release);
        }

        // Sizes the node map before a load inserts `requested` entries
        // (node_map_sizing::load_reserve), ensuring that the load fills the
        // map without a growth: each doubling of the bucket array re-places
        // every entry inserted so far. A request beyond
        // node_map_sizing::reserve_limit is clamped to that limit, and the
        // map grows from that point onward.
        void reserve_for_load(const std::uint64_t requested)
        {
            namespace sizing = node_map_sizing;
            std::unique_lock<std::shared_mutex> lock_left(_smtx_left);
            std::unique_lock<std::shared_mutex> lock_right(_smtx_right);

            const auto entries = static_cast<std::size_t>((std::min)(requested, sizing::reserve_limit(_large_load_factor)));

            // ankerl sizes a reserve at one factor for every array size,
            // thus requiring the factor of the array it is to select to be
            // in force first: the default, unless the entries exceed what
            // large_buckets hold at the default, in which case no smaller
            // array holds them at the large factor either.
            const bool large = entries > sizing::capacity(sizing::large_buckets, sizing::default_load_factor);
            _nodes.max_load_factor(large ? _large_load_factor : sizing::default_load_factor);
            _nodes.reserve(entries);
            apply_load_factor();

            _load_reserved = entries;
            _load_buckets  = _nodes.bucket_count();
        }

        // Called once a load has inserted its entries: the array grows
        // solely through doubling, and nothing is erased while a load
        // inserts. The load gives the map the factor for the bucket count it
        // attained at this point, rather than with every entry: its reserve
        // gave the large factor to every map it sized for large_buckets, and
        // a map that outgrew its reserve -- where the file lacks a chunk
        // directory, or its two sections hold different nodes under a single
        // chunk number -- has grown at the default until this moment.
        void finish_load()
        {
            _load_growths = 0;
            for (std::size_t buckets = _load_buckets; buckets != 0 && buckets < _nodes.bucket_count(); buckets *= 2)
                ++_load_growths;
            apply_load_factor();
        }

        // Gives the node map the factor corresponding to its bucket count
        // (node_map_sizing::factor_at), and notes the size beyond which it
        // has to be given again: a map below large_buckets grows to them
        // when it holds more than half as many buckets hold at the default
        // factor, and only at that point does a factor different from the
        // default take over.
        void apply_load_factor()
        {
            namespace sizing   = node_map_sizing;
            const float factor = sizing::factor_at(_nodes.bucket_count(), _large_load_factor);
            if (_nodes.max_load_factor() != factor) _nodes.max_load_factor(factor);
            _large_factor_from = _nodes.bucket_count() < sizing::large_buckets && _large_load_factor != sizing::default_load_factor
                                   ? static_cast<std::size_t>(sizing::capacity(sizing::large_buckets / 2, sizing::default_load_factor))
                                   : std::numeric_limits<std::size_t>::max();
        }

        // Following each entry added by a created node or a bulk import (a
        // load performs a single check, during finish_load): one comparison
        // against a size that no map reaches unless a factor other than the
        // default is awaiting its growth to large_buckets.
        void note_inserted()
        {
            if (_nodes.size() > _large_factor_from) apply_load_factor();
        }

        // Sparse edge-weight store, keyed by create_hash(a, b) of a directed edge.
        // Two interpretations share this store:
        //   - fact probabilities (edge: relation -> predicate), range [0, 1],
        //     absent entry == 1. This is the historical "probability" semantics;
        //     it is enforced by connect() / probability(), not by the store itself.
        //   - neural synapse weights (edge: neuron -> neuron), unconstrained,
        //     absent entry == 1. Accessed via set_edge_weight() / edge_weight().
        // Nodes and edges that carry no weight cost nothing here.
        ankerl::unordered_dense::map<Node, double> _weights;

        // See "Node annotations". An entry exists only for annotated nodes,
        // and every key within an entry must be associated with at least one
        // value.
        ankerl::unordered_dense::map<Node, node_annotations> _annotations;
        mutable std::shared_mutex                            _mtx_annotations;
        std::atomic<bool>                                    _has_annotations{false};

        Node                                                      _last{Node()};
        Node                                                      _last_var{Node()};
        std::map<std::string, ankerl::unordered_dense::set<Node>> _clusters;
        std::map<std::string, ankerl::unordered_dense::set<Node>> _cluster_unmarked;
        std::map<std::string, bool>                               _cluster_derived;

        // See note_declaration: each cluster maintains a link from
        // every provisional declaration it has recorded to its
        // corresponding predicate.
        std::map<std::string, ankerl::unordered_dense::map<Node, Node>> _cluster_declared;
        std::atomic<ankerl::unordered_dense::set<Node>*>                _active_cluster{nullptr};
        std::atomic<ankerl::unordered_dense::set<Node>*>                _active_unmarked{nullptr};
        std::atomic<bool*>                                              _active_derived{nullptr};
        std::atomic<int>                                                _derivations{0};
        int                                                             _recording_paused{0}; // guarded by _mtx_clusters
        std::string                                                     _active_cluster_name;

        std::map<std::string, ankerl::unordered_dense::map<Node, RefutationPrior>> _cluster_refuted;

        // See open_firing_journal. Guarded by _mtx_clusters; the containers
        // keep their capacity across each successive consequence.
        struct FiringJournal
        {
            ankerl::unordered_dense::set<Node>       created;
            ankerl::unordered_dense::set<Node>       unmarked;
            ankerl::unordered_dense::map<Node, Node> declared; // see note_declaration
            bool                                     derived{false};
            ankerl::unordered_dense::set<Node>*      previous{nullptr}; // the cluster active upon its opening
            ankerl::unordered_dense::set<Node>*      previous_unmarked{nullptr};
            bool*                                    previous_derived{nullptr};
            std::string                              previous_name;
            std::string                              name;
        };
        FiringJournal _firing;

        // What the restoration of the scratch's ConstructionScratch did: the
        // default cluster is turned off, and a named cluster is turned on once
        // more.
        void restore_from_firing_journal()
        {
            const bool named = !_firing.previous_name.empty();
            _active_cluster.store(named ? _firing.previous : nullptr, std::memory_order_release);
            _active_unmarked.store(named ? _firing.previous_unmarked : nullptr, std::memory_order_release);
            _active_derived.store(named ? _firing.previous_derived : nullptr, std::memory_order_release);
            _active_cluster_name = _firing.previous_name;
        }

        // The provisional declarations of a cluster kept into `to`, whose
        // record `target` already holds them. The cluster that created the
        // predicate keeps the declaration as part of its own written content,
        // an ordinary part of what it wrote -- it goes alongside the
        // predicate. Any other cluster keeps it as provisional, just as the
        // originating cluster did. `to` is empty for the default cluster,
        // where no records are kept under any circumstances.
        //
        // A typed rule, a zelph/mention thunk, and a zelph/rule-text thunk
        // execute within the scratch `__rule`, while a construction or a
        // firing that writes a nested consequence runs in an independent
        // scratch. When one of them gave a predicate that the user's cluster
        // had created its first fact, the declaration remained unrecorded, and
        // a drop of the cluster met it as something constructed upon the
        // predicate: the drop took the cascading path, thereby disarming the
        // fact stores.
        void keep_declarations_locked(const ankerl::unordered_dense::map<Node, Node>& declared, const std::string& to, const ankerl::unordered_dense::set<Node>& target)
        {
            if (declared.empty() || to.empty()) return;
            for (const auto& [declaration, predicate] : declared)
                if (target.count(predicate) == 0) _cluster_declared[to].insert_or_assign(declaration, predicate);
        }

        // A large journal is released instead of being cleared: clearing keeps
        // the buckets, and each subsequent consequence would clear them once
        // more.
        void clear_firing_journal()
        {
            constexpr std::size_t kept = 64;
            if (_firing.created.bucket_count() > kept)
                decltype(_firing.created)().swap(_firing.created);
            else if (!_firing.created.empty())
                _firing.created.clear();
            if (_firing.unmarked.bucket_count() > kept)
                decltype(_firing.unmarked)().swap(_firing.unmarked);
            else if (!_firing.unmarked.empty())
                _firing.unmarked.clear();
            if (!_firing.declared.empty()) decltype(_firing.declared)().swap(_firing.declared);
            _firing.derived = false;
        }

        mutable std::mutex        _mtx_clusters;
        mutable std::shared_mutex _mtx_weights;
        mutable std::shared_mutex _smtx_left;
        mutable std::shared_mutex _smtx_right;

        // See "Value nodes". The lock is taken after the adjacency locks by
        // whoever holds them, and never before them.
        ValueStore                _values;
        mutable std::shared_mutex _smtx_values;

        // Whether the store has taken a value node since the network's
        // inception or since its most recent clearing. Set under the
        // store's lock upon the creation of a value node, and read without
        // it: while it remains unset, nothing takes the lock or reaches the
        // store.
        std::atomic<bool> _values_awake{false};

        // What the most recent load read of the value section of its file
        // (value_section), whether it left chunks of the section unread,
        // and whether it was refused after it had cleared the graph
        // (ValueGap). Written by a load alone, which sets all three anew
        // once it has cleared the graph (begin_value_load), and by what
        // handles its refusal (note_refused_load).
        ValueSection      _value_section;
        std::atomic<bool> _values_partial{false};
        std::atomic<bool> _load_refused{false};

        // See ValueGap. Under the left lock at least, which every writer of
        // the two counts of value nodes holds.
        ValueGap value_gap_locked() const
        {
            if (_load_refused.load(std::memory_order_acquire)) return ValueGap::refused_load;
            if (_values_partial.load(std::memory_order_acquire)) return ValueGap::unread_chunks;
            return _value_nodes_live != _value_nodes_with_text ? ValueGap::textless_nodes : ValueGap::none;
        }

        // Refuses the creation of a value node in a graph that does not
        // know every literal of its file. On the path that would create
        // the node, under both adjacency locks: two flags that only a load
        // sets, and the two counts of value nodes.
        void require_known_literals() const
        {
            if (value_gap_locked() != ValueGap::none) throw std::runtime_error(value_creation_refusal_locked());
        }

        // The chunks of the value section that the load read, as a clause.
        std::string chunks_read_text() const
        {
            return std::to_string(_value_section.chunks_read) + " of the " + std::to_string(_value_section.chunks_in_file)
                 + (_value_section.chunks_in_file == 1 ? " chunk" : " chunks") + " of the value section of its file";
        }

        // See value_creation_refusal. Under the left lock at least.
        ZELPH_NOINLINE std::string value_creation_refusal_locked() const
        {
            switch (value_gap_locked())
            {
            case ValueGap::none:
                break;
            case ValueGap::refused_load:
                return "Refused to create a value node: the last load was refused after it had discarded the network of the session, so the graph holds only what "
                       "that load had read and does not know every literal that has a node in its file, and the new node could be a second node for its literal. "
                       "Use .new, or a load that goes through, to create value nodes.";
            case ValueGap::unread_chunks:
                return "Refused to create a value node: the network was loaded with " + chunks_read_text()
                     + ", so the graph does not know every literal that has a node in that file, and the new node could be a second node for its literal. Load "
                       "the file with every chunk of its value section to create value nodes.";
            case ValueGap::textless_nodes:
            {
                const std::size_t textless = _value_nodes_live - _value_nodes_with_text;
                return "Refused to create a value node: the network holds " + std::to_string(textless) + (textless == 1 ? " value node without its text (" : " value nodes without their texts (")
                     + textless_reason_locked(textless)
                     + "), so the graph does not know the literal of every value node it holds, and the new node could be a second node for one of those "
                       "literals. No value node is created while the network holds one without its text.";
            }
            }
            return {};
        }

        // Why `count` value nodes of the graph have no text, as a clause
        // for the message of a refusal: of the creation of a value node
        // (value_creation_refusal), and of a save that would write such a
        // node. Under the left lock at least.
        std::string textless_reason_locked(const std::size_t count) const
        {
            switch (value_gap_locked())
            {
            case ValueGap::refused_load:
                return "the last load was refused after it had discarded the network of the session, and the graph holds only what that load had read";
            case ValueGap::unread_chunks:
                return "the network was loaded with " + chunks_read_text();
            case ValueGap::none:
            case ValueGap::textless_nodes:
                break;
            }
            return std::string("the file that the network was loaded from holds no value for ") + (count == 1 ? "it" : "them");
        }

        // Every value node forgotten during a load that replaces the
        // graph, its entry in the array of value nodes included: the nodes
        // from the file are not the ones the store described. Under both
        // adjacency locks, held exclusively. A store that took no value
        // node remains unchanged, and so does the array, which holds an
        // entry only once the store has taken a value or a load has read
        // the adjacency of a value node.
        void clear_values()
        {
            if (!_values_awake.load(std::memory_order_acquire)) return;
            std::unique_lock<std::shared_mutex> lock_values(_smtx_values);
            _values.clear();
            _value_nodes = value_node_array();
            _late_value_nodes.clear();
            _value_direct          = 0;
            _value_nodes_live      = 0;
            _value_nodes_with_text = 0;
            _values_awake.store(false, std::memory_order_release);
        }

        // See watch_removals(). Written while exclusively holding the
        // adjacency locks; `_touched` contains only watched nodes, so
        // neither grows with the graph.
        std::shared_ptr<const WatchedNodes> _watched;
        WatchedNodes                        _touched;
        std::atomic<std::uint64_t>          _graph_epoch{0};
        void                                note_removal(const Node n)
        {
            if (_watched->count(n) != 0) _touched.insert(n);
        }

        void erase_annotations(const Node node)
        {
            if (!_has_annotations.load(std::memory_order_acquire)) return;
            std::unique_lock lock(_mtx_annotations);
            if (_annotations.erase(node) != 0) _has_annotations.store(!_annotations.empty(), std::memory_order_release);
        }

        // For each key, the entries listed under `from` that differ from
        // those under `into` follow them.
        void transfer_annotations(const Node from, const Node into)
        {
            if (!_has_annotations.load(std::memory_order_acquire)) return;
            std::unique_lock lock(_mtx_annotations);
            const auto       it = _annotations.find(from);
            if (it == _annotations.end()) return;

            node_annotations moved = std::move(it->second);
            _annotations.erase(it);

            node_annotations& target = _annotations[into];
            for (auto& [key, values] : moved)
            {
                auto& kept = target[key];
                for (auto& value : values)
                {
                    if (std::find(kept.begin(), kept.end(), value) == kept.end()) kept.push_back(std::move(value));
                }
            }
        }

#ifdef NDEBUG
    private:
#endif
        static constexpr Node shift_inc           = 5;
        static constexpr Node mark_hash           = 0x4000000000000000ull;
        static constexpr Node mask_node           = 0x7FFFFFFFFFFFFFFFull; // mask highest bit
        static constexpr Node mask_highest_2_bits = 0x3fffffffffffffffull;

        // The identifier classes of collections built by rules, the top of
        // the counter range (see is_recipe).
        static constexpr Node recipe_floor      = 0x2000000000000000ull; // bit 61: the recipe classes
        static constexpr Node template_class    = 0x1000000000000000ull; // bit 60: a rule's own collection
        static constexpr Node construction_bit  = 0x0800000000000000ull; // bit 59: created by a construction
        static constexpr Node value_payload     = 0x0FFFFFFFFFFFFFFFull; // the 60 hash bits of a value recipe
        static constexpr Node construct_payload = 0x07FFFFFFFFFFFFFFull; // the 59 hash bits of a construction's recipe
        static constexpr Node recipe_key_seed   = 0x6b65793a72656369ull;
        static constexpr Node recipe_id_seed    = 0x7265636970653a31ull;

        static constexpr Node value_set_pattern_class = 0x1000000000000000ull; // bit 60 by itself: a set pattern built as a value

        // The ranges within class 0000 (see is_recipe). The node counter
        // assigns numbers to ids beneath counter_limit and is refused there.
        static constexpr Node blank_class      = 0x0400000000000000ull; // bit 58 by itself: a blank node
        static constexpr Node blank_class_mask = 0xFC00000000000000ull; // bits 63..58
        static constexpr Node blank_payload    = 0x03FFFFFFFFFFFFFFull; // the 58 hash bits that identify a blank node
        static constexpr Node counter_limit    = blank_class;
        static_assert(ValueStore::id_class == 2 * blank_class && ValueStore::id_class + ValueStore::id_payload + 1 == value_set_pattern_class,
                      "the value nodes take the ids between the blank nodes and the set patterns");

        // Called from all three node-materialization paths. Lock order is
        // always adjacency locks -> _mtx_clusters, never the reverse.
        void note_created(Node n)
        {
            if (_active_cluster.load(std::memory_order_acquire) == nullptr) return; // fast path
            std::lock_guard lock(_mtx_clusters);
            if (_recording_paused != 0) return;
            if (auto* c = _active_cluster.load(std::memory_order_acquire))
            {
                c->insert(n);
                if (deriving())
                    if (bool* const d = _active_derived.load(std::memory_order_acquire)) *d = true;
            }
        }

        typename decltype(_weights)::iterator find_weight(Node a, Node b, Node& hash)
        {
            hash = create_hash(a, b);
            return _weights.find(hash);
        }

#ifdef _MSC_VER
    #pragma warning(push)
    #pragma warning(disable : 4146)
#endif
        static inline Node rol(const Node n, Node c = 1)
        {
            constexpr Node mask = 8 * sizeof(n) - 1;
            c &= mask;
            // Node wrapped = n >> ((-c)&mask);
            // Wrap below the two reserved top bits (mask_node clears the var
            // bit, mark_hash occupies the bit below): the rotation wraps at
            // bit 61.
            Node wrapped = (n & mask_highest_2_bits) >> (((-c) & mask) - 2);
            return ((n << c) | wrapped) & mask_highest_2_bits;
        }

        static inline Node ror(const Node n, Node c = 1)
        {
            constexpr Node mask = 8 * sizeof(n) - 1;
            c &= mask;
            return (n >> c) | (n << ((-c) & mask));
        }
#ifdef _MSC_VER
    #pragma warning(pop)
#endif

        static Node mod(Node n)
        {
            // We generate nodes both by counting up and down (for vars) from 0, which increases probability of hash collisions.
            // So, make a clear difference between those two categories.
            // Rotate by half the node width, i.e. by 32.
            return n > mask_node ? ror(n, 4 * sizeof(Node)) : n;
        }
    };
}
