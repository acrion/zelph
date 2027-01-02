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

#ifndef __EMSCRIPTEN__
    #include "io/zelph.capnp.h"
    #include "manifest_loader.hpp"

    #include <capnp/message.h>
    #include <capnp/serialize-packed.h>
    #include <kj/io.h>
#endif

#include "network.hpp"
#include "zelph.hpp"

#include <ankerl/unordered_dense.h>

#include <array>
#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace zelph::network
{
    // Append-only string pool providing pointer-stable storage.
    // All name strings are interned here exactly once; both name maps
    // store std::string_view pointing into this pool.
    //
    // Thread safety: callers must hold at least one of the name mutexes
    // (_mtx_name_of_node or _mtx_node_of_name) before calling intern().
    // In practice every code path that interns already holds both.
    class StringPool
    {
        // std::unordered_set is node-based => pointers/references to
        // elements are never invalidated by insert or rehash.
        std::unordered_set<std::string> _pool;

    public:
        // Returns a view whose lifetime equals the pool's lifetime
        // (or until clear() is called).
        std::string_view intern(const std::string& s)
        {
            auto [it, _] = _pool.insert(s);
            return std::string_view(*it);
        }

        std::string_view intern(std::string&& s)
        {
            auto [it, _] = _pool.insert(std::move(s));
            return std::string_view(*it);
        }

        void   clear() { _pool.clear(); }
        size_t size() const { return _pool.size(); }
    };

    // Per-predicate adjacency index for transitive closures.
    //
    // The generic traversal (get_fact_objects / get_fact_subjects) scans
    // every relation node touching a visited node, regardless of predicate.
    // At hub nodes (popular Wikidata classes) this means scanning millions
    // of unrelated relations (e.g. all P31 instance facts of a class) just
    // to find its few P279 edges. The index is built in one pass over the
    // relations of a single predicate (its right side) and maps
    // subject -> objects and object -> subjects for exactly that predicate;
    // a BFS over the index touches only true edges.
    struct PredicateIndex
    {
        using adjacency = ankerl::unordered_dense::map<Node, std::vector<Node>>;

        adjacency forward;  // subject -> objects
        adjacency backward; // object  -> subjects
    };

    using IndexPair = std::pair<Node, Node>; // (subject, object)
    static_assert(sizeof(IndexPair) == 2 * sizeof(Node), "IndexPair must be tightly packed");

    class ZELPH_EXPORT Zelph::Impl : public Network
    {
        friend class Zelph;

        explicit Impl(const io::OutputHandler& output)
            : _output(output)
        {
        }

        // --- Implemented in zelph_persistence.cpp ---

#ifndef __EMSCRIPTEN__
        std::string pidx_path(const Node predicate) const;
        bool        try_load_pidx(const Node predicate, std::vector<IndexPair>& out) const;
        void        try_save_pidx(const Node predicate, const std::vector<IndexPair>& pairs) const;
        static void validate_chunk_selector(const detail::chunk_selector& selection, uint32_t chunkCount, const char* label, bool listed_by_manifest = false);
        void        clear_loaded_state();
        void        loadSmallData(const ZelphImpl::Reader& impl);
        void        loadLeftRightChunks(kj::BufferedInputStream& bufferedInput, const ::capnp::ReaderOptions& options, uint32_t leftChunkCount, uint32_t rightChunkCount, const detail::chunk_selector* leftSelection = nullptr, const detail::chunk_selector* rightSelection = nullptr);
        void        loadNameOfNodeChunks(kj::BufferedInputStream& bufferedInput, const ::capnp::ReaderOptions& options, uint32_t nameOfNodeChunkCount, const detail::chunk_selector* selection = nullptr);
        void        loadNodeOfNameChunks(kj::BufferedInputStream& bufferedInput, const ::capnp::ReaderOptions& options, uint32_t nodeOfNameChunkCount, const detail::chunk_selector* selection = nullptr);
        void        loadAnnotationChunks(kj::BufferedInputStream& bufferedInput, const ::capnp::ReaderOptions& options, uint32_t annotationChunkCount);
        static void skipAnnotationChunks(kj::BufferedInputStream& bufferedInput, const ::capnp::ReaderOptions& options, uint32_t annotationChunkCount);
        void        loadValueChunk(const ValueChunk::Reader& chunk);
        void        loadValueChunks(kj::BufferedInputStream& bufferedInput, const ::capnp::ReaderOptions& options, uint32_t valueChunkCount, const detail::chunk_selector* selection = nullptr);
        void        loadValueChunkFromPath(const std::string& source_path, uint64_t source_offset, const detail::chunk_selector* selection);
        void        report_loaded_values() const;
        void        loadLeftRightChunkFromPath(const std::string& source_path, uint64_t source_offset, const detail::chunk_selector* selection, const char* which_name, uint32_t section_count);
        void        loadNameOfNodeChunkFromPath(const std::string& source_path, uint64_t source_offset, const detail::chunk_selector* selection);
        void        loadNodeOfNameChunkFromPath(const std::string& source_path, uint64_t source_offset, const detail::chunk_selector* selection);
        void        loadFromManifest(const std::string& manifest_path, const Zelph::BinChunkSelection& selection, const std::string& shard_root, const std::string& bin_path_hint, const bool skip_payload);
        void        saveToFile(const std::string& filename, const ankerl::unordered_dense::set<Node>* const keep = nullptr) const;

        // Ends a load for the value nodes, however the load ends: their
        // slots are put in the order of the sequence numbers
        // (Network::order_value_nodes), also where the load is refused on
        // its way, since what it had read by then stays in the graph. A
        // load that goes through has done so by itself, ahead of what it
        // says about its value nodes, and the guard finds nothing to do; a
        // failure here, in a load that is failing already, has given the
        // value nodes up and is not reported a second time.
        struct ValueOrderGuard
        {
            Impl& impl;

            ~ValueOrderGuard()
            {
                try
                {
                    impl.order_value_nodes();
                }
                catch (...)
                {
                }
            }
        };

        // What a save writes of the value store: the literal counter for
        // the header, and the layout of the value section.
        struct ValuePlan
        {
            std::uint64_t           counter{0};
            ValueStore::SectionPlan section;
        };
        ValuePlan          plan_value_section(const ankerl::unordered_dense::set<Node>* keep) const;
        void               refuse_textless_save(const std::string& filename, const ankerl::unordered_dense::set<Node>* keep) const;
        static std::string read_error_text(const std::string& filename, const kj::Exception& e, const bool state_discarded);
        static std::string discarded_text(const std::string& message);
        static void        rethrow_load_failure(const bool state_discarded);
        bool               loadFromFile(const std::string& filename, bool& negation_conditions); // if the file was written using template ids
        void               loadFromFile(const std::string& filename, const Zelph::BinChunkSelection& selection, const bool skip_payload);
#endif // __EMSCRIPTEN__

        // --- Implemented in zelph_names.cpp ---

        void   transfer_names_locked(const Node from, const Node into);
        void   transfer_names(const Node from, const Node into);
        void   assign_name_locked(const Node node, const std::string& name, const std::string& lang);
        void   remove_name_locked(const Node node, const std::string& lang);
        size_t cleanup_dangling_names();
        void   remove_names_of(const adjacency_set& dead);
        void   remove_node_names(Node nd);
        void   erase_empty_languages_locked();
        bool   label_precedes_locked(Node a, Node b) const;
        void   assign_label_ranked_locked(Node node, const std::string& label, const std::string& lang);

        bool                     may_carry_label(Node n) const;
        std::vector<Node>*       label_carriers_locked(const std::string& lang, std::string_view label);
        const std::vector<Node>* label_carriers_locked(const std::string& lang, std::string_view label) const;
        Node                     first_carrier_locked(const std::vector<Node>& carriers) const;
        void                     trim_label_locked(const std::string& lang, std::string_view label);
        void                     release_label_locked(const std::string& lang, Node node, std::string_view label);
        void                     settle_labels_locked(const std::string& lang, const std::vector<std::string_view>& labels, const std::function<bool(Node)>& gone);
        size_t                   rebuild_label_index_locked();
        void                     rebuild_label_index();

        // --- Implemented in zelph_index.cpp ---

        static adjacency_set                         fact_objects_of(const adjacency_set& rel_left, const adjacency_set& rel_right);
        static bool                                  is_fact_subject(const Node rel, const Node predicate, const Node cand, const adjacency_set& rel_left, const adjacency_set& rel_right, const adjacency_set& objects);
        std::vector<IndexPair>                       extract_predicate_pairs(const Node predicate, const adjacency_set* skip, const adjacency_set* skip_composite, unsigned threads) const;
        static std::shared_ptr<const PredicateIndex> index_from_pairs(std::vector<IndexPair>& fw, unsigned threads);
        std::shared_ptr<const PredicateIndex>        predicate_index(const Node predicate, const adjacency_set* skip, const adjacency_set* skip_composite, unsigned threads) const;
        bool                                         try_indexed_fact_lookup(Node predicate, Node node, bool forward, adjacency_set& out) const;
        void                                         invalidate_predicate_index() const noexcept;
        void                                         invalidate_relation_type_set() const;

        // For one predicate, its index and its sidecar for the rest of the
        // session; all other predicates keep both.
        void invalidate_predicate_index(Node predicate) const;
        // Whether the `predicate` sidecar can be read or written: the
        // session loaded it from a file and has not changed it since.
        bool pidx_io_allowed(Node predicate) const;
        // Whether a write has anything associated with its predicate to
        // invalidate -- such as a built index or active sidecars. A graph that
        // builds no index and was not loaded from a file does not require any
        // further action.
        bool predicate_index_in_use() const noexcept;

        // `stop_at`: end the walk upon arriving at this node. `via`: for each
        // node that is reached, the fact it was reached by and the node it
        // came from. `skip2`: further facts to bypass during traversal.
        // `scanned`: the count of adjacency entries the walk has read.
        // `skip_composite`: facts to bypass that are asked about only for
        // an edge with an end that is not a counter id (Zelph::closure_skips).
        bool try_transitive_direct(Node start, Node predicate, bool include_start, bool forward, size_t scan_budget, const adjacency_set* skip, adjacency_set& result, Node stop_at = 0, ankerl::unordered_dense::map<Node, std::pair<Node, Node>>* via = nullptr, const adjacency_set* skip2 = nullptr, size_t* scanned = nullptr, const adjacency_set* skip_composite = nullptr) const;

        void emit(io::OutputChannel channel, const std::string& text, bool newline = true, bool finding = false) const
        {
            if (_output)
                _output(io::OutputEvent{channel, text, newline, finding});
        }

        using name_of_node_map = ankerl::unordered_dense::map<Node, std::string_view>;
        using node_of_name_map = ankerl::unordered_dense::map<std::string_view, Node>;

        StringPool _string_pool;

        ankerl::unordered_dense::map<std::string, name_of_node_map> _name_of_node; // key is language identifier
        ankerl::unordered_dense::map<std::string, node_of_name_map> _node_of_name; // key is language identifier

        mutable std::shared_mutex _mtx_node_of_name;
        mutable std::shared_mutex _mtx_name_of_node;

        // How frequently the `_node_of_name` traversal was completed from start
        // to finish. Performing this operation PER NODE is what caused the
        // full-dump pruning process to last two months. A removal reads a
        // node's names from `_name_of_node` instead and performs no traversal;
        // only the fallback following a partial load (below) continues to walk,
        // once per node or batch. Independent of hardware, allowing a test to
        // maintain the shape without requiring a quiet machine -- see
        // Impl::remove_names_of.
        mutable std::atomic<uint64_t> _name_map_scans{0};

        // For each label associated with more than a single node, per
        // language: label → the nodes where the node → name entry matches
        // that label, including the one referenced by the name → node
        // entry. A label carried by only one node lacks an entry, thus a
        // network with uniquely named entities -- every network except an
        // imported Wikidata dump -- keeps this empty, and every hook
        // verifies this condition first. Variables and core nodes never
        // serve as carriers.
        //
        // Purpose: upon a removal that affects the node a label resolves
        // to, the name -> node entry is transferred to the carrier that
        // ranks first in the remaining set (label_precedes), ensuring the
        // label continues to resolve. The publicly available Wikidata
        // networks are derived through pruning, and the original holder of
        // a label was frequently among those removed: "Berlin" kept 56
        // carriers but resolved to none of them.
        //
        // Constructed once a load has read both name sections, sustained by
        // each contributor to the two maps, and guarded by both name locks.
        using label_carriers = ankerl::unordered_dense::map<std::string_view, std::vector<Node>>;
        ankerl::unordered_dense::map<std::string, label_carriers> _label_index;

        // The core nodes of the Zelph that owns this, which are not carriers.
        const std::unordered_map<Node, std::string>* _core_names{nullptr};

        // Set through a load that retrieved only fragments of the name
        // sections (chunk selectors, a manifest, a route), cleared by
        // clear_loaded_state. Every other writer maintains the invariant
        // "node_of_name[l][s] = n implies name_of_node[l][n] = s", enabling
        // a removal to locate a node's reverse entries via its forward
        // ones. A partial load reads the two sections independently, so a
        // reverse entry might be received without its forward counterpart,
        // and removal proceeds by traversing the reverse map as it has
        // always done.
        std::atomic<bool> _names_loaded_partially{false};

        // Bulk-import triples left unwritten (refer to
        // Zelph::fact_import_trusted_single_object), of two kinds: a triple
        // whose node was already present but contained a distinct statement,
        // and a triple whose predicate is also its object. Each kind is
        // counted throughout the engine's lifetime, beside that count at the
        // moment the current import began (Zelph::begin_bulk_import). These
        // four counters do not grow with the size of the graph.
        mutable std::atomic<uint64_t> _import_conflicts{0};
        mutable std::atomic<uint64_t> _import_conflicts_at_begin{0};
        mutable std::atomic<uint64_t> _import_predicate_objects{0};
        mutable std::atomic<uint64_t> _import_predicate_objects_at_begin{0};

        mutable std::recursive_mutex _mtx_print;

        mutable std::shared_mutex                                    _fs_cache_mtx;
        mutable ankerl::unordered_dense::map<Node, FactStructurePtr> _fs_cache;
        mutable std::atomic<bool>                                    _fs_cache_has_entries{false};

        // Memoized set of declared relation types: the exact node set for
        // which check_fact(p, IsA, {RelationTypeCategory}) is_known().
        // nullptr = not built. _rel_types_gen detects invalidations racing
        // a concurrent build (built outside the lock, stored only if the
        // generation is unchanged).
        mutable std::shared_mutex                                         _rel_types_mtx;
        mutable std::shared_ptr<const ankerl::unordered_dense::set<Node>> _rel_types;
        mutable uint64_t                                                  _rel_types_gen{0};

        // Template-variable store: for each node materialized via
        // triple-level construction, the precise set of variables within its
        // genuine structural closure, alongside the variables of each set
        // pattern that a value holds within it (Zelph::set_pattern_variables,
        // read in _set_patterns). Entries are present exclusively for
        // nodes possessing a non-empty set (rule-template nodes), thus,
        // while authoritative, their absence signifies
        // "provably no variables". Absorbs the former _var_closure flag set:
        // an entry var-flags its node; both var_in_closure and
        // collect_variables read this, and var_in_closure reads
        // _rule_text_vars beside it.
        // Maintained eagerly by Zelph::fact in a bottom-up manner (children
        // are established before parents; a node ID is its triple hash,
        // making sets definitive upon creation). Covers every node fact()
        // creates, subject == predicate facts included, and aligns with the
        // reconstruction walk, which also consults these facts. The paths
        // that write hash nodes without invoking fact() keep it complete too:
        // a trusted import enters its triple as fact() would, a name merge
        // enters each rebuilt node with the entry of the node it replaces,
        // and a load enters the record that a save writes to the file
        // (Impl::saveToFile, loadSmallData). Disarmed AND cleared by the
        // wholesale funnel (invalidate_fact_structures_cache) and by
        // `.fact-stores off`.
        mutable std::shared_mutex                                                           _template_vars_mtx;
        ankerl::unordered_dense::map<Node, std::shared_ptr<const std::unordered_set<Node>>> _template_vars;

        // What the absence of an entry in the store above and in
        // _rule_text_vars means, in one word for readers on the hot path, who
        // incur a single load for it:
        //  - stores_complete: every hash node in the graph that holds a
        //    variable has its entry, so absence means "no variable";
        //  - stores_partial: the graph holds hash nodes not recorded by any
        //    store, as occurs after loading a file that carries no record;
        //    absence means "no variable" only for a node the
        //    genuine-structure store holds (recorded_by_stores), while every
        //    other hash node is read via the reconstruction walk;
        //  - stores_disarmed: absence carries no meaning, and every question
        //    is answered by the walk, until `.new` creates a fresh engine.
        // A load that finds the record returns the session to
        // stores_complete, and so does a load that has read the whole of a
        // file that records neither the store nor the kinds of pattern and
        // where no node is a variable, because no node in such a network
        // holds one (Zelph::note_loaded_kinds); any other load leaves it in
        // stores_partial. A session whose stores are disarmed remains so
        // across every load.
        static constexpr std::uint8_t stores_disarmed = 0;
        static constexpr std::uint8_t stores_complete = 1;
        static constexpr std::uint8_t stores_partial  = 2;
        std::atomic<std::uint8_t>     _template_vars_mode{stores_complete};

        // In stores_partial: whether the stores recorded `nd`, such that
        // the absence of a variable entry says "no variable" for it. True
        // for every node that is not a hash node; for a hash node, whether
        // the genuine-structure store holds it, which it does for every
        // fact that fact() wrote since the load. Out of line, in
        // zelph_caches.cpp: only the readers' gated halves call it.
        bool recorded_by_stores(Node nd) const;

        // Facts whose rule text holds a variable invisible to the store above:
        // a `=>` fact where the conditions hold one while the consequence
        // holds none -- the conditions are attached to a container, a
        // collection, or a set constant, and the structural closure does not
        // enter its members --, a `=>` fact whose text states a membership
        // within a rule's own collection where the members hold one, a fact or
        // a set constant over such a collection, and any fact constructed upon
        // such a node (a mention, a membership). var_in_closure examines this
        // beside the store; collect_variables does not, nor does
        // var_in_closure when requested with VariableReading::Instance: a
        // firing keeps a rule's condition set and performs no substitution
        // within it, replacing a rule's own collection with a collection of
        // its own. Zelph::fact and Zelph::set enter a node upon its creation.
        // No member is written into a rule's own collection or conjunction set
        // after its rule has been written (refer to the refusal in
        // Zelph::fact); a tag applied to a container afterwards, and a member
        // written into another rule's collection while the template scope
        // remains open, are observed solely by the reconstruction walk. One
        // entry per such rule and per fact written over one, including entries
        // from a firing, under the protection of _template_vars_mtx, and
        // cleared alongside the store.
        ankerl::unordered_dense::set<Node> _rule_text_vars;
        std::atomic<bool>                  _rule_text_vars_any{false}; // read before acquiring the mutex on the fact path

        // Ground rule patterns, i.e. fact nodes that exist only because a
        // rule was written and that nobody ever claimed. See the block
        // around Zelph::is_rule_pattern. This is an INDEX, not the record:
        // the record is a fact in the graph, so a load can rebuild it and a
        // save carries it. One entry per marked pattern, which is bounded by
        // the number of rules with ground patterns -- it does not grow with
        // the graph, so the memory budget does not apply and there is
        // nothing to switch off.
        mutable std::shared_mutex _rule_patterns_mtx;
        std::unordered_set<Node>  _rule_patterns;
        // Read before the mutex on both hot paths -- the per-candidate test in
        // unification and the per-known-fact revocation in deduce. A graph
        // whose rules all carry variables, which includes every bulk import,
        // never marks anything and therefore never takes a lock at all.
        std::atomic<bool> _has_rule_patterns{false};

        // The number of marks unmark_rule_pattern has revoked
        // (Zelph::rule_patterns_unmarked).
        std::atomic<uint64_t> _rule_patterns_unmarked{0};

        // The set of predicates a claimed `P ~ opaque` has declared since the
        // most recent load (Zelph::is_opaque_predicate), each validated upon
        // reading against its declaration, meaning that a removal or a
        // revoked claim needs no bookkeeping here. One entry per declared
        // predicate: rule-scale, nothing to deactivate.
        mutable std::shared_mutex _opaque_mtx;
        std::unordered_set<Node>  _opaque_predicates;
        std::atomic<bool>         _has_opaque_predicates{false};

        // The variables contained within the set literals constructed by
        // Zelph::set outside the template scope, as a member holds a
        // variable: the `{...}` found in queries, in `zelph/set`, and in
        // `zelph_set`. This kind of collection qualifies as a set pattern
        // through its id class (Network::is_value_set_pattern,
        // Zelph::set_pattern_members), making this map solely a cache of what
        // Zelph::set_pattern_variables reads: the variables of the literal's
        // members, excluding any inside a rule a member mentions, read at the
        // moment the literal is built, or, after a load has cleared the map,
        // the first time they are requested; null if no such variables are
        // present. Removal takes an entry out. Read before the mutex: a
        // session that never writes such a literal never takes the lock.
        mutable std::shared_mutex                                                 _set_patterns_mtx;
        std::unordered_map<Node, std::shared_ptr<const std::unordered_set<Node>>> _set_patterns;
        std::atomic<bool>                                                         _has_set_patterns{false};
        // Whether the graph a load read may hold such a set pattern, which no
        // entry above records until its variables are requested. Zelph::fact
        // then reads the variables of each component of that class, ensuring a
        // statement written over a loaded pattern holds them in the variable
        // store as well. Set from the file's header, or, for a file that
        // carries no such field, from the ids the load read
        // (Zelph::note_loaded_kinds); reset by the next load.
        std::atomic<bool> _loaded_set_patterns{false};
        // Established at the moment a rule's text collection is created,
        // which might constitute a set pattern
        // (Zelph::may_hold_set_patterns), and by a load whose graph could
        // hold one, in the same way as the flag above; reset during a load,
        // which replaces the graph.
        std::atomic<bool> _has_template_collections{false};
        // Set during a load whose file contains no information about the
        // two kinds mentioned above: the load then reads them from the ids
        // of the nodes it read.
        bool _loaded_kinds_unknown{false};
        // Whether the graph is what a load left without reading the file in
        // its entirety: a chunk selection, a manifest, or a load that
        // failed after having discarded the previous graph. A node within
        // such a graph may name a node that the graph does not hold, thus
        // the ids of the nodes it holds do not say that none of them holds
        // a variable, which a load and a save inquire about
        // (Zelph::note_loaded_kinds, saveToFile). Likewise a statement of it
        // may name a value node of which the graph holds neither the
        // adjacency nor the text, and a save reads the statements for such
        // a node (refuse_textless_save). Set when a load discards the graph
        // (clear_loaded_state), and cleared exclusively when a whole-file
        // load concludes.
        bool _loaded_view{false};
        // The predicates for which a ground fact containing multiple objects
        // may exist (Zelph::may_hold_wider_statements). fact() marks the
        // predicate of such a fact, a name merge of two statements marks the
        // predicate of the statement that contains the objects from both, and
        // a merge hands the mark from each node it relocates to the node it
        // moves to (Zelph::carry_out_name_merge_locked). A load reads the
        // record from its file; a file lacking one leaves it unknown, and
        // subsequently every predicate is considered marked. No operation
        // unmarks a predicate before the next load: a mark associated with
        // vanished facts causes a reading to be slower, but never wrong. One
        // entry per marked predicate, bounded by the predicates rather than
        // by the facts, so there is nothing to disable.
        // `_may_hold_wider_statements` is read before the mutex on every hot
        // path, and while no predicate is marked, no lock is taken.
        mutable std::shared_mutex _wider_mtx;
        std::unordered_set<Node>  _wider_predicates;
        std::atomic<bool>         _wider_predicates_unknown{false};
        std::atomic<bool>         _may_hold_wider_statements{false};
        // The first predicates marked, in the order of their marking,
        // accessible without the lock: a statement inside a condition is
        // queried for every statement within it (may_match_wider_statement),
        // and a session marks few predicates, often just one. An entry is
        // written once and never moves before the next reset, so a reader
        // observing the count sees the entries beneath it. Once additional
        // predicates are marked, the count exceeds the entries, and the set
        // answers under the lock.
        static constexpr std::size_t                wider_inline = 4;
        std::array<std::atomic<Node>, wider_inline> _wider_inline{};
        std::atomic<std::size_t>                    _wider_inline_count{0};

        // Under the unique lock of `_wider_mtx`.
        void add_wider_predicate_locked(const Node predicate)
        {
            if (!_wider_predicates.insert(predicate).second) return;
            const std::size_t count = _wider_predicates.size();
            if (count <= wider_inline) _wider_inline[count - 1].store(predicate, std::memory_order_relaxed);
            _wider_inline_count.store(count, std::memory_order_release);
        }

        void mark_wider_predicate(const Node predicate)
        {
            std::unique_lock lock(_wider_mtx);
            add_wider_predicate_locked(predicate);
            _may_hold_wider_statements.store(true, std::memory_order_release);
        }

        bool wider_predicate_marked(const Node predicate) const
        {
            if (!_may_hold_wider_statements.load(std::memory_order_acquire)) return false;
            if (_wider_predicates_unknown.load(std::memory_order_acquire)) return true;
            const std::size_t count = _wider_inline_count.load(std::memory_order_acquire);
            if (count <= wider_inline)
            {
                for (std::size_t i = 0; i < count; ++i)
                    if (_wider_inline[i].load(std::memory_order_relaxed) == predicate) return true;
                return false;
            }
            std::shared_lock lock(_wider_mtx);
            return _wider_predicates.count(predicate) != 0;
        }

        // The state from which a load begins (`unknown`), and the one
        // that a file's record replaces it with.
        void reset_wider_predicates(const bool unknown, const std::unordered_set<Node>& marked = {})
        {
            std::unique_lock lock(_wider_mtx);
            _wider_predicates.clear();
            _wider_inline_count.store(0, std::memory_order_release);
            for (const Node predicate : marked)
                add_wider_predicate_locked(predicate);
            _wider_predicates_unknown.store(unknown, std::memory_order_release);
            _may_hold_wider_statements.store(unknown || !_wider_predicates.empty(), std::memory_order_release);
        }

        // The language currently in use, as observed by any thread other than
        // the one responsible for setting it, is accessed via
        // Zelph::published_lang. The set_lang function retains a single copy of
        // every language it receives and publishes a pointer to that copy; the
        // copy remains unaltered and unreleased throughout the engine's
        // lifetime, ensuring that any reader obtains a string that no entity
        // modifies. Each language that has ever been set corresponds to exactly
        // one entry, not one per node.
        std::mutex                      _langs_mtx;
        std::unordered_set<std::string> _langs;
        std::atomic<const std::string*> _published_lang{nullptr};

        void publish_lang(const std::string& lang)
        {
            std::lock_guard lock(_langs_mtx);
            _published_lang.store(&*_langs.insert(lang).first, std::memory_order_release);
        }

        // The language set_lang published last, as perceived by a reader on
        // any thread: the string is the copy within _langs, unaltered
        // and unreleased by anything, ensuring that a reference to it stays
        // valid.
        const std::string& published_lang() const
        {
            return *_published_lang.load(std::memory_order_acquire);
        }

        // The namespace table via which this network maps IRIs. A table
        // never changes: a registration or a load installs a new one in its
        // place, so a reader maps through the table it took, on any thread,
        // while the engine's thread registers a row. The rows are those the
        // engine holds by itself, those a module registered, and those a
        // loaded file recorded; a small number per session, and none per
        // node.
        mutable std::shared_mutex             _namespaces_mtx;
        std::shared_ptr<const NamespaceTable> _namespaces;

        std::shared_ptr<const NamespaceTable> namespaces() const
        {
            std::shared_lock lock(_namespaces_mtx);
            return _namespaces;
        }

        // The session's preparation of the table
        // (Zelph::set_namespace_preparation), the thread on which it runs,
        // and whether it ran for the table in force. Only that thread sets
        // the flag, and solely before the first question that needs it; a
        // question from a different thread reads it and nothing else.
        std::function<bool()> _prepare_namespaces;
        std::thread::id       _preparing_thread;
        std::atomic<bool>     _namespaces_prepared{false};

        // The table with which a new network begins, and the one from
        // which a load starts before it enters the rows recorded by its
        // file: the row of the engine's own vocabulary and nothing else.
        // The table is prepared again before its first question.
        void reset_namespaces();

        // Enters the rows a file recorded: each takes the place of a row
        // in force for the same namespace and counts as recorded.
        void enter_recorded_namespaces(std::vector<NamespaceRow> rows);

        // The prefixes currently in force, besides the predeclared ones
        // (Zelph::set_declared_prefixes), listed in the order of their
        // names. The flag keeps a session that declares none, meaning any
        // session that writes no RDF, off the lock: whoever prints a name
        // asks the flag first.
        mutable std::shared_mutex              _prefixes_mtx;
        std::shared_ptr<const Zelph::Prefixes> _declared_prefixes;
        std::atomic<bool>                      _any_declared_prefix{false};

        std::shared_ptr<const Zelph::Prefixes> declared_prefixes() const
        {
            if (!_any_declared_prefix.load(std::memory_order_acquire)) return nullptr;
            std::shared_lock lock(_prefixes_mtx);
            return _declared_prefixes;
        }

        // The template scope (see Zelph::enter_template_scope), for each
        // thread holding it open on this network: its depth. The writers of a
        // rule's text open it: zelph/dedup-rule, zelph/build-rule, and
        // zelph/rule-text on the script thread, along with a construction
        // (Reasoning::rebuild_rule) on the thread executing it. A collection
        // created by another thread in parallel -- for instance, a Janet
        // thread writing data while the script thread writes a rule -- does
        // not belong to that rule, so the scope remains tied to the opening
        // thread and the network: two engines within a single process do not
        // share it. An entry persists as long as its depth exceeds zero; the
        // count of entries is read before acquiring the mutex, so a fact
        // written when no rule is being written takes no lock.
        struct TemplateScopeState
        {
            int depth{0};
        };
        mutable std::mutex                                      _template_scopes_mtx;
        std::unordered_map<std::thread::id, TemplateScopeState> _template_scopes;
        std::atomic<int>                                        _template_scopes_open{0};

        // Whether the thread that initiated the call maintains the
        // template scope as open.
        bool template_scope_open() const
        {
            if (_template_scopes_open.load(std::memory_order_acquire) == 0) return false;
            std::lock_guard lock(_template_scopes_mtx);
            return _template_scopes.count(std::this_thread::get_id()) != 0;
        }

        // The same for the pattern scope.
        bool pattern_scope_open() const
        {
            if (_pattern_scopes_open.load(std::memory_order_acquire) == 0) return false;
            std::lock_guard lock(_pattern_scopes_mtx);
            return _pattern_scopes.count(std::this_thread::get_id()) != 0;
        }

        // The pattern scope (refer to Zelph::enter_pattern_scope), kept per
        // thread just as the template scope is, and accessed in identical
        // fashion: a marking written outside any scope pays one atomic load.
        struct PatternScopeState
        {
            int                             depth{0};
            std::vector<std::vector<Node>*> collectors; // one per open scope, innermost last
        };
        mutable std::mutex                                             _pattern_scopes_mtx;
        mutable std::unordered_map<std::thread::id, PatternScopeState> _pattern_scopes;
        mutable std::atomic<int>                                       _pattern_scopes_open{0};

        // The fingerprint index of the rules (see Zelph::find_equivalent_rule):
        // fingerprint -> rule, and rule -> fingerprint. One entry per `=>`
        // fact, thus rule-scale. The queue holds the `=>` facts that were
        // written since the last lookup, which fingerprints them first. Stale:
        // the next lookup clears the index and re-fingerprints each rule.
        std::mutex                                 _rule_index_mtx;
        std::unordered_multimap<std::size_t, Node> _rule_index;
        std::unordered_map<Node, std::size_t>      _rule_fingerprints;
        std::vector<Node>                          _rule_index_queue;
        std::atomic<bool>                          _rule_index_stale{true};

        // The constructions remembered (see Zelph::claimed_rule): the
        // construction's statement and recipe key -> the rule it returned,
        // built, or claimed. One entry for each unique construction, thus
        // rule-scale. Cleared upon detecting the fingerprint index as
        // stale; guarded by _rule_index_mtx.
        std::map<std::pair<Node, Node>, Node> _claims;

        // Facts the graph holds as known-WRONG, which is what `¬(F)` says
        // outside a rule condition. Structurally they are ordinary facts --
        // they have to be, since a fact's probability rides on its edge to its
        // predicate -- so nothing but this set keeps them from answering a
        // positive query as though they held.
        //
        // Same shape and the same reasoning as _rule_patterns beside it: the
        // atomic is read first on the per-candidate path, so a graph that
        // refutes nothing, which is every graph built before this existed and
        // every bulk import, never takes the lock.
        mutable std::shared_mutex _refuted_facts_mtx;
        std::unordered_set<Node>  _refuted_facts;
        std::atomic<bool>         _has_refuted_facts{false};

        // Set while a prune command matches its pattern: the content it
        // matches gets eliminated, and a rule's own text
        // (Zelph::is_rule_text_fact) is no claim to remove, even though
        // queries and conditions access it for reading.
        std::atomic<bool> _prune_scan{false};

        // Genuine-structure store: the exact (subject, predicate, objects)
        // triple of every node materialized through triple-level
        // construction (Zelph::fact), stored at creation as an immutable
        // single-structure list. A node's ID is its triple hash, so an
        // entry can never go stale through graph GROWTH -- unlike walked
        // reconstructions, whose candidate readings evolve with the
        // neighborhood (the reason the fs_cache needs invalidation at
        // all). Every reader takes a missing entry as "walk", so a node
        // written around fact() -- loaded, imported, or rebuilt by a name
        // merge -- is simply read by the walk. A load clears it along with
        // the graph it replaces, and a merge eliminates the entries of the
        // nodes it removes or rebuilds. Disarmed and cleared by the
        // wholesale funnel (invalidate_fact_structures_cache): removals,
        // and merges of two variables or with a set pattern built outside a
        // rule; and by `.fact-stores off`. Growth-only clears never touch
        // it.
        mutable std::shared_mutex                                    _genuine_mtx;
        mutable ankerl::unordered_dense::map<Node, FactStructurePtr> _genuine;
        std::atomic<bool>                                            _genuine_authoritative{true};

        mutable std::shared_mutex                                                         _pred_idx_mtx;
        mutable ankerl::unordered_dense::map<Node, std::shared_ptr<const PredicateIndex>> _pred_idx_cache;
        mutable std::atomic<bool>                                                         _pred_idx_has_entries{false};

        std::string               _pidx_base;
        Node                      _pidx_node_count{0};
        Node                      _pidx_last{0};
        Node                      _pidx_last_var{0};
        std::uint64_t             _pidx_literal_counter{0};
        std::uint64_t             _pidx_value_node_count{0};
        mutable std::atomic<bool> _pidx_io_enabled{false};
        // The predicates written since the whole-file load that enabled the
        // sidecars: their sidecars represent the graph as it existed at load
        // time. One entry per predicate, meaning the set grows with the
        // predicates, not the facts. Guarded by _pred_idx_mtx; cleared each
        // time a load enables the sidecars.
        mutable ankerl::unordered_dense::set<Node> _pidx_changed;

        // The memberships of the literals that an older engine wrote into
        // the rule text, recorded during a whole-file load that detected
        // such rules (Zelph::literals_written_before_template_ids). Their
        // collections are data within this engine, and the printer continues
        // to enumerate these members (Zelph::is_older_rule_literal). As long
        // as any remain, a save keeps their counter collections, thus
        // preserving the template-id field as false, which leads the next
        // load of the file to re-read the rules. Cleared via
        // clear_loaded_state, which discards the network in which they were
        // discovered; the view substituted by a partial or manifest load is
        // not subjected to scanning. Zelph::remove_rules prompts a re-scan;
        // a rule removed by other means leaves its entries until the next
        // load of the saved file reads the rules. Only a network that an
        // older engine saved with such rules has entries, one per member of
        // their literals.
        std::unordered_set<Node> _older_rule_literals;

        // Whether a whole-file load read a file previously saved by an
        // engine that predates negation conditions (its negationConditions
        // field set to false) and which holds a negation fact: the negated
        // conditions of its rules read as positive within this context. A
        // subsequent save sets the field to false, ensuring the next load of
        // the file will say so again. Cleared via clear_loaded_state.
        bool _older_negations{false};

        // The nodes produced by the Zelph constructor, the core nodes and
        // the facts declaring the core relations: what
        // Zelph::holds_only_core compares the graph against.
        std::vector<Node> _core_graph;

        // See Zelph::observe_merges.
        std::function<void(const std::unordered_map<Node, Node>&)> _on_merge;

        int               _max_log_depth{0};
        bool              _logging{false};
        io::OutputHandler _output;
    };
}
