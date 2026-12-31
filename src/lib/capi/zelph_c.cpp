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

#include "capi/zelph_c.h"

#include "concurrency/thread_count.hpp"
#include "interactive.hpp"
#include "network/adjacency_set.hpp"
#include "network/answer.hpp"
#include "network/fact_structure.hpp"
#include "network/net_registry.hpp"
#include "network/neural.hpp"
#include "network/reasoning.hpp"
#include "network/rule_identity.hpp"
#include "string/iri.hpp"
#include "string/node_to_string.hpp"

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

// The engine is the whole zelph stack, which is what Interactive composes:
// the graph, the Janet script engine (needed because rules and stdlib
// modules are Janet-driven) and the command executor. Building on it rather
// than on Reasoning alone is what lets zelph_load and zelph_save BE the
// .load and .save commands instead of a second implementation of them.
struct zelph_engine
{
    explicit zelph_engine(zelph::io::OutputHandler handler)
        : interactive(std::move(handler))
    {
    }

    zelph::console::Interactive interactive;

    // The thread that called zelph_engine_create. The graph, the rules, the
    // reasoning, and the engine's additional state are tied to it; refer to
    // require_owner.
    const std::thread::id owner = std::this_thread::get_id();

    // Variables are remembered by name, as the Janet bindings remember them
    // for the duration of a statement: a pattern built in one call has to be
    // queryable in another, and that only works if "A" is the same node both
    // times.
    std::map<std::string, zelph::network::Node> variables;

    // The compiled networks, accessed via handle. A lookup takes no lock and
    // produces no writes, from any thread; the networks synchronize their
    // own weights (see NeuralNet). A load that replaces the graph retires every
    // handle while preserving the networks, ensuring that a thread still
    // evaluating one remains safe and no handle is ever repurposed (see
    // NetRegistry).
    zelph::network::NetRegistry nets;

    zelph_engine(const zelph_engine&)            = delete;
    zelph_engine& operator=(const zelph_engine&) = delete;
};

namespace
{
    // Per thread, so two threads evaluating concurrently cannot overwrite
    // each other's diagnosis.
    thread_local std::string t_last_error;

    // Exactly one engine at a time: ScriptEngine keeps a process-wide
    // instance pointer for its Janet C functions, so a second engine would
    // silently redirect every zelph/... call of the first one.
    std::atomic<bool> g_engine_alive{false};

    int32_t fail(const int32_t code, std::string message)
    {
        t_last_error = std::move(message);
        return code;
    }

    int32_t succeed()
    {
        t_last_error.clear();
        return ZELPH_OK;
    }

    // No exception crosses the boundary: a C caller has no way to catch one,
    // and unwinding through a foreign frame is undefined.
    template <typename F>
    int32_t guarded(F&& body)
    {
        try
        {
            return body();
        }
        catch (const std::exception& e)
        {
            return fail(ZELPH_RUNTIME_ERROR, e.what());
        }
        catch (...)
        {
            return fail(ZELPH_RUNTIME_ERROR, "unknown error");
        }
    }

    // The in/out count convention of every array-returning function here:
    // report the size when the buffer is too small, so a caller can ask with
    // capacity 0 and then allocate exactly once.
    template <typename T>
    int32_t write_array(const std::vector<T>& values, T* buffer, size_t* count)
    {
        const size_t capacity = *count;
        *count                = values.size();

        if (values.size() > capacity || (!buffer && !values.empty()))
            return fail(ZELPH_BUFFER_TOO_SMALL,
                        "buffer holds " + std::to_string(capacity) + " elements, " + std::to_string(values.size()) + " needed");

        std::copy(values.begin(), values.end(), buffer);
        return succeed();
    }

    // Writing the graph, building a rule, running the engine, and changing
    // the engine's state are refused on every thread except the one
    // responsible for initializing the engine. The script engine beneath the
    // graph keeps the state that a statement, a rule build, and the scratch
    // clusters rely on, once per process: facts written by another thread
    // while the owner was active were discarded upon the owner's next scratch
    // drop, and no indication of this loss was provided. Reading the graph
    // and performing evaluation or training on a compiled net are not refused.
    // Returns ZELPH_OK when on the owner's thread, otherwise the refusal.
    int32_t require_owner(const zelph_engine* engine, const char* const function)
    {
        if (std::this_thread::get_id() == engine->owner) return ZELPH_OK;
        return fail(ZELPH_RUNTIME_ERROR,
                    std::string(function) + ": main thread only. The graph belongs to the thread that created the engine "
                                            "(zelph_engine_create), and this call came from another thread.");
    }

    zelph::network::NeuralNet* find_net(zelph_engine* engine, const zelph_net handle)
    {
        return engine->nets.find(handle);
    }

    // The output of a forward pass, in the order zelph/nn-eval-nodes
    // yields: descending by score, ties broken by ascending node, thus a
    // top-k from either is the identical set in the identical sequence.
    // Common to both the node-addressed and the slot-addressed entry point.
    int32_t write_ranked(std::vector<std::pair<zelph::network::Node, double>> scored,
                         const int32_t                                        top_k,
                         zelph_node*                                          out_nodes,
                         double*                                              out_scores,
                         size_t*                                              count)
    {
        std::sort(scored.begin(), scored.end(), [](const auto& a, const auto& b)
                  { return a.second != b.second ? a.second > b.second : a.first < b.first; });

        const size_t wanted = top_k < 0 ? scored.size() : std::min(static_cast<size_t>(top_k), scored.size());

        const size_t capacity = *count;
        *count                = wanted;
        if (wanted > capacity || (!out_nodes && wanted > 0))
            return fail(ZELPH_BUFFER_TOO_SMALL,
                        "buffer holds " + std::to_string(capacity) + " elements, " + std::to_string(wanted) + " needed");

        for (size_t i = 0; i < wanted; ++i)
        {
            out_nodes[i] = scored[i].first;
            if (out_scores) out_scores[i] = scored[i].second;
        }
        return succeed();
    }

    // Node-addressed activations, the shape NeuralNet's node API takes. A
    // null activation array means "every listed neuron is 1.0", which is the
    // multi-hot case and the only one a sparse feature vector needs.
    std::vector<std::pair<zelph::network::Node, double>> activations(const zelph_node* nodes,
                                                                     const double*     values,
                                                                     const size_t      count)
    {
        std::vector<std::pair<zelph::network::Node, double>> out;
        out.reserve(count);
        for (size_t i = 0; i < count; ++i)
            out.emplace_back(nodes[i], values ? values[i] : 1.0);
        return out;
    }

    std::string language(const zelph_engine* engine, const char* lang)
    {
        return lang ? std::string(lang) : engine->interactive.graph()->lang();
    }
}

const char* zelph_last_error(void)
{
    return t_last_error.c_str();
}

void zelph_string_free(char* text)
{
    std::free(text);
}

int32_t zelph_engine_create(const zelph_output_fn output, void* user_data, zelph_engine** out_engine)
{
    if (!out_engine) return fail(ZELPH_INVALID_ARGUMENT, "out_engine is null");
    *out_engine = nullptr;

    bool expected = false;
    if (!g_engine_alive.compare_exchange_strong(expected, true))
        return fail(ZELPH_RUNTIME_ERROR, "an engine already exists in this process (the script engine is a singleton)");

    const int32_t status = guarded([&]
                                   {
        zelph::io::OutputHandler handler = zelph::io::default_output_handler;
        if (output)
            handler = [output, user_data](const zelph::io::OutputEvent& event)
            { output(user_data, static_cast<int32_t>(event.channel), event.text.c_str(), event.newline ? 1 : 0); };

        *out_engine = new zelph_engine(std::move(handler));
        return succeed(); });

    if (status != ZELPH_OK)
        g_engine_alive.store(false);

    return status;
}

void zelph_engine_destroy(zelph_engine* engine)
{
    if (!engine) return;
    delete engine;
    g_engine_alive.store(false);
}

int32_t zelph_resolve(zelph_engine* engine, const char* name, const char* lang, zelph_node* out_node)
{
    if (!engine || !name || !out_node) return fail(ZELPH_INVALID_ARGUMENT, "engine, name and out_node are required");

    return guarded([&]
                   {
        // On a different thread, a name is merely looked up, just as
        // `zelph/resolve` does within a Janet thread: the node already
        // provides the response, and a name requiring a new one is rejected,
        // since generating it constitutes a write operation. The name that is
        // empty receives the error issued by the engine's own thread.
        if (std::this_thread::get_id() != engine->owner)
        {
            zelph::network::Zelph::check_node_name(name);
            const zelph::network::Node existing = engine->interactive.graph()->get_node(name, language(engine, lang), true);
            if (existing == 0)
                return fail(ZELPH_RUNTIME_ERROR,
                            std::string("zelph_resolve: '") + name + "' has no node, and creating one is main thread only.");
            *out_node = existing;
            return succeed();
        }

        *out_node = engine->interactive.graph()->node(name, language(engine, lang));
        return succeed(); });
}

namespace
{
    // zelph_blank and zelph_blank_at: the node for `id`, created on the
    // engine's own thread, and only looked up on any other thread, where
    // its creation would count as a write.
    int32_t blank_node(zelph_engine* const engine, const char* const function, const zelph::network::Node id, zelph_node* const out_node)
    {
        if (std::this_thread::get_id() == engine->owner)
            engine->interactive.graph()->blank(id);
        else if (!engine->interactive.graph()->exists(id))
            return fail(ZELPH_RUNTIME_ERROR,
                        std::string(function) + ": the graph does not hold the blank node " + zelph::string::blank_reference(id) + ", and creating one is main thread only.");

        *out_node = id;
        return succeed();
    }
}

int32_t zelph_blank(zelph_engine* engine, const char* identity, const char* label, zelph_node* out_node)
{
    if (!engine || !identity || !label || !out_node) return fail(ZELPH_INVALID_ARGUMENT, "engine, identity, label and out_node are required");

    return guarded([&]
                   { return blank_node(engine, "zelph_blank", zelph::network::Zelph::blank_id(identity, label), out_node); });
}

int32_t zelph_blank_at(zelph_engine* engine, const char* identity, const uint64_t ordinal, zelph_node* out_node)
{
    if (!engine || !identity || !out_node) return fail(ZELPH_INVALID_ARGUMENT, "engine, identity and out_node are required");

    return guarded([&]
                   { return blank_node(engine, "zelph_blank_at", zelph::network::Zelph::blank_id(identity, zelph::network::Zelph::BlankSource::anonymous, ordinal), out_node); });
}

int32_t zelph_iri(zelph_engine* engine, const char* iri, zelph_node* out_node)
{
    if (!engine || !iri || !out_node) return fail(ZELPH_INVALID_ARGUMENT, "engine, iri and out_node are required");

    return guarded([&]
                   {
        // On a thread distinct from the engine's, the node is merely
        // looked up, just as zelph_resolve looks up a name there:
        // creating it is a write.
        if (std::this_thread::get_id() != engine->owner)
        {
            zelph::network::Zelph::require_absolute_iri(iri);
            const zelph::network::Node existing = engine->interactive.graph()->find_iri(iri);
            if (existing == 0)
                return fail(ZELPH_RUNTIME_ERROR, std::string("zelph_iri: <") + iri + "> has no node, and creating one is main thread only.");
            *out_node = existing;
            return succeed();
        }

        *out_node = engine->interactive.graph()->iri(iri);
        return succeed(); });
}

int32_t zelph_iri_of(zelph_engine* engine, const zelph_node node, char** out_iri)
{
    if (!engine || !out_iri) return fail(ZELPH_INVALID_ARGUMENT, "engine and out_iri are required");
    *out_iri = nullptr;
    if (!node) return fail(ZELPH_INVALID_ARGUMENT, "node is 0");

    return guarded([&]
                   {
        const std::string iri = engine->interactive.graph()->iri_of(node);
        if (iri.empty())
            return succeed(); // a node lacking an IRI is not an error, it is an answer

        char* copy = static_cast<char*>(std::malloc(iri.size() + 1));
        if (!copy) return fail(ZELPH_RUNTIME_ERROR, "out of memory");
        std::memcpy(copy, iri.c_str(), iri.size() + 1);
        *out_iri = copy;
        return succeed(); });
}

int32_t zelph_node_kind(zelph_engine* engine, const zelph_node node, int32_t* out_kind)
{
    if (!engine || !out_kind) return fail(ZELPH_INVALID_ARGUMENT, "engine and out_kind are required");
    if (!node) return fail(ZELPH_INVALID_ARGUMENT, "node is 0");

    using Kind = zelph::network::Zelph::NodeKind;
    switch (zelph::network::Zelph::node_kind(node))
    {
    case Kind::named:
        *out_kind = ZELPH_KIND_NAMED;
        break;
    case Kind::blank:
        *out_kind = ZELPH_KIND_BLANK;
        break;
    case Kind::literal:
        *out_kind = ZELPH_KIND_LITERAL;
        break;
    case Kind::fact:
        *out_kind = ZELPH_KIND_FACT;
        break;
    case Kind::variable:
        *out_kind = ZELPH_KIND_VARIABLE;
        break;
    case Kind::set_pattern:
        *out_kind = ZELPH_KIND_SET_PATTERN;
        break;
    case Kind::recipe:
        *out_kind = ZELPH_KIND_RECIPE;
        break;
    case Kind::rule_template:
        *out_kind = ZELPH_KIND_TEMPLATE;
        break;
    }
    return succeed();
}

int32_t zelph_literal(zelph_engine* engine, const char* lexical, const size_t lexical_length, const char* datatype, const char* lang, zelph_node* out_node)
{
    if (!engine || !datatype || !out_node) return fail(ZELPH_INVALID_ARGUMENT, "engine, datatype and out_node are required");
    if (!lexical && lexical_length != 0) return fail(ZELPH_INVALID_ARGUMENT, "lexical is null and lexical_length is not 0");

    return guarded([&]
                   {
        // The lexical form accompanied by the length it was given in:
        // it does not end at a zero byte.
        const std::string_view form = lexical ? std::string_view(lexical, lexical_length) : std::string_view();
        const std::string_view tag  = lang ? std::string_view(lang) : std::string_view();

        // On a thread distinct from the engine's, the node is merely
        // looked up, just as zelph_resolve looks up a name there:
        // creating it is a write. Where the graph creates no value node
        // at all, the engine's thread refuses the literal as well, and
        // the refusal is the same on every thread.
        if (std::this_thread::get_id() != engine->owner)
        {
            const zelph::network::Node existing = engine->interactive.graph()->find_literal(form, datatype, tag);
            if (existing == 0)
            {
                if (const std::string refusal = engine->interactive.graph()->value_node_refusal(); !refusal.empty()) return fail(ZELPH_RUNTIME_ERROR, refusal);
                return fail(ZELPH_RUNTIME_ERROR,
                            "zelph_literal: the graph does not hold the value node " + zelph::string::literal_reference(form, datatype, tag) + ", and creating one is main thread only.");
            }
            *out_node = existing;
            return succeed();
        }

        *out_node = engine->interactive.graph()->literal(form, datatype, tag);
        return succeed(); });
}

int32_t zelph_literal_parts(zelph_engine* engine, const zelph_node node, char** out_lexical, size_t* out_lexical_length, char** out_datatype, char** out_lang)
{
    if (!engine || !out_lexical || !out_lexical_length || !out_datatype || !out_lang)
        return fail(ZELPH_INVALID_ARGUMENT, "engine, out_lexical, out_lexical_length, out_datatype and out_lang are required");
    *out_lexical        = nullptr;
    *out_lexical_length = 0;
    *out_datatype       = nullptr;
    *out_lang           = nullptr;
    if (!node) return fail(ZELPH_INVALID_ARGUMENT, "node is 0");

    return guarded([&]
                   {
        const auto parts = engine->interactive.graph()->literal_parts(node);
        if (!parts) return succeed(); // a node that is not a value node is not an error, it is an answer

        // Each text is followed by a single zero byte; the lexical
        // form may hold further ones, and its length says where it
        // ends.
        const auto copy = [](const std::string& text) -> char*
        {
            char* const bytes = static_cast<char*>(std::malloc(text.size() + 1));
            if (bytes) std::memcpy(bytes, text.c_str(), text.size() + 1);
            return bytes;
        };

        char* const lexical  = copy(parts->lexical);
        char* const datatype = copy(parts->datatype);
        char* const lang     = parts->lang.empty() ? nullptr : copy(parts->lang);
        if (!lexical || !datatype || (!lang && !parts->lang.empty()))
        {
            std::free(lexical);
            std::free(datatype);
            std::free(lang);
            return fail(ZELPH_RUNTIME_ERROR, "out of memory");
        }

        *out_lexical        = lexical;
        *out_lexical_length = parts->lexical.size();
        *out_datatype       = datatype;
        *out_lang           = lang;
        return succeed(); });
}

int32_t zelph_fact(zelph_engine*     engine,
                   const zelph_node  subject,
                   const zelph_node  predicate,
                   const zelph_node* objects,
                   const size_t      object_count,
                   zelph_node*       out_fact)
{
    if (!engine || !objects || !out_fact) return fail(ZELPH_INVALID_ARGUMENT, "engine, objects and out_fact are required");
    if (!subject || !predicate) return fail(ZELPH_INVALID_ARGUMENT, "subject and predicate must be nodes");
    if (object_count == 0) return fail(ZELPH_INVALID_ARGUMENT, "a fact needs at least one object");

    if (const int32_t refused = require_owner(engine, "zelph_fact"); refused != ZELPH_OK) return refused;

    return guarded([&]
                   {
        zelph::network::adjacency_set set;
        for (size_t i = 0; i < object_count; ++i)
        {
            if (!objects[i]) return fail(ZELPH_INVALID_ARGUMENT, "object " + std::to_string(i) + " is not a node");
            set.insert(objects[i]);
        }

        auto* graph = engine->interactive.graph();

        // A refuted marking of a ground fact constitutes a refutation,
        // which possesses its own call, just as it does in Janet: written
        // here, the marking took a claimed fact out of every query without a
        // word. A marking whose fact holds a variable is a pattern, and this
        // is the mechanism by which a caller requests refutations.
        if (const zelph::network::Node refuted = graph->get_node(zelph::network::Zelph::refuted_fact_name(), "zelph");
            refuted != 0 && predicate == graph->core.IsA && set.size() == 1 && *set.begin() == refuted
            && graph->predicate_of(subject) != 0 && !graph->var_in_closure(subject))
            throw std::runtime_error("zelph_fact: \"(" + graph->format(subject) + ") ~ refuted\" claims that the fact does not hold, "
                                     "and that claim is written zelph_refute(engine, subject, predicate, objects, ...), which refuses it "
                                     "for a fact the graph claims. A marking whose fact holds a variable is a pattern and may be built "
                                     "to query refutations.");

        // The claim below may be refused, and the statement will likewise not
        // be written (Zelph::refuse_claim_of_marked_parts).
        graph->refuse_claim_of_marked_parts(subject, predicate, set);

        // A `=>` fact whose consequence features a predicate that no condition
        // binds is checked by the next run, as zelph/fact notes one
        // (Reasoning::note_fact_rule): an inner rule of a generator maintains
        // this structure until the call that holds it. Likewise checked is a
        // mention of the rule authored by zelph_mention, which the claim below
        // puts in force, and a refusal retracts the claim alone.
        const bool unbound_rule = predicate == graph->core.Causes && !zelph::network::unbound_predicate(graph, {subject}, set).empty();
        const zelph::network::Answer known_rule   = unbound_rule ? graph->check_fact(subject, predicate, set) : zelph::network::Answer(zelph::network::Node{0});
        const bool                   note_rule    = unbound_rule && !known_rule.is_known();
        const bool                   out_of_force = unbound_rule && known_rule.is_known() && !graph->is_rule_in_force(known_rule.relation());
        *out_fact = graph->fact(subject, predicate, set);
        if (*out_fact && note_rule) graph->note_fact_rule(*out_fact, "zelph_fact");

        // `zelph_fact` is an assertion, thus it claims the statement and the
        // facts nested in it, just as `zelph/fact` does within a
        // Janet block. The ground condition of a loaded rule, asserted here,
        // otherwise stayed a pattern, and the rule never fired.
        if (*out_fact)
        {
            graph->unmark_rule_pattern(*out_fact);
            graph->claim_marked_parts(*out_fact, subject, predicate, set);
        }
        if (*out_fact && out_of_force && graph->is_rule_in_force(*out_fact)) graph->note_fact_rule(*out_fact, "zelph_fact", true);
        return succeed(); });
}

int32_t zelph_refute(zelph_engine*     engine,
                     const zelph_node  subject,
                     const zelph_node  predicate,
                     const zelph_node* objects,
                     const size_t      object_count,
                     zelph_node*       out_fact)
{
    if (!engine || !objects || !out_fact) return fail(ZELPH_INVALID_ARGUMENT, "engine, objects and out_fact are required");
    if (!subject || !predicate) return fail(ZELPH_INVALID_ARGUMENT, "subject and predicate must be nodes");
    if (object_count == 0) return fail(ZELPH_INVALID_ARGUMENT, "a fact needs at least one object");

    if (const int32_t refused = require_owner(engine, "zelph_refute"); refused != ZELPH_OK) return refused;

    return guarded([&]
                   {
        zelph::network::adjacency_set set;
        for (size_t i = 0; i < object_count; ++i)
        {
            if (!objects[i]) return fail(ZELPH_INVALID_ARGUMENT, "object " + std::to_string(i) + " is not a node");
            set.insert(objects[i]);
        }

        // Within a Janet block, `zelph/refute` operates identically: the fact
        // assigned a probability of 0, which Zelph::fact refuses for a fact
        // that the graph claims, and the claimed marking, while the fact keeps
        // its original status.
        *out_fact = engine->interactive.graph()->refute(subject, predicate, set);
        return succeed(); });
}

int32_t zelph_mention(zelph_engine*     engine,
                      const zelph_node  subject,
                      const zelph_node  predicate,
                      const zelph_node* objects,
                      const size_t      object_count,
                      zelph_node*       out_fact)
{
    if (!engine || !objects || !out_fact) return fail(ZELPH_INVALID_ARGUMENT, "engine, objects and out_fact are required");
    if (!subject || !predicate) return fail(ZELPH_INVALID_ARGUMENT, "subject and predicate must be nodes");
    if (object_count == 0) return fail(ZELPH_INVALID_ARGUMENT, "a fact needs at least one object");

    if (const int32_t refused = require_owner(engine, "zelph_mention"); refused != ZELPH_OK) return refused;

    return guarded([&]
                   {
        zelph::network::adjacency_set set;
        for (size_t i = 0; i < object_count; ++i)
        {
            if (!objects[i]) return fail(ZELPH_INVALID_ARGUMENT, "object " + std::to_string(i) + " is not a node");
            set.insert(objects[i]);
        }

        *out_fact = engine->interactive.graph()->mention(subject, predicate, set);
        return succeed(); });
}

int32_t zelph_fact_parts(zelph_engine*    engine,
                         const zelph_node fact,
                         zelph_node*      out_subject,
                         zelph_node*      out_predicate,
                         zelph_node*      out_objects,
                         size_t*          count)
{
    if (!engine || !count) return fail(ZELPH_INVALID_ARGUMENT, "engine and count are required");
    if (!fact)
    {
        *count = 0;
        return fail(ZELPH_INVALID_ARGUMENT, "fact is 0");
    }

    return guarded([&]
                   {
        auto* graph = engine->interactive.graph();

        const zelph::network::Node predicate = graph->exists(fact) ? graph->parse_relation(fact) : 0;
        if (!predicate)
        {
            *count = 0;
            return fail(ZELPH_INVALID_ARGUMENT, "node is not a fact");
        }

        zelph::network::adjacency_set objects;
        const zelph::network::Node    subject = graph->parse_fact(fact, objects, 0);
        if (!subject)
        {
            *count = 0;
            return fail(ZELPH_INVALID_ARGUMENT, "node is not a fact");
        }

        std::vector<zelph_node> values;
        values.reserve(objects.size());
        for (const zelph::network::Node object : objects)
            values.push_back(object);

        const int32_t status = write_array(values, out_objects, count);
        if (status != ZELPH_OK) return status;

        // Written only once the objects are, so that a caller which asked for
        // the size first never reads a subject it has no objects to go with.
        if (out_subject) *out_subject = subject;
        if (out_predicate) *out_predicate = predicate;

        return succeed(); });
}

int32_t zelph_list(zelph_engine* engine, const zelph_node* elements, const size_t count, zelph_node* out_node)
{
    if (!engine || !out_node) return fail(ZELPH_INVALID_ARGUMENT, "engine and out_node are required");
    if (count > 0 && !elements) return fail(ZELPH_INVALID_ARGUMENT, "elements is null");

    if (const int32_t refused = require_owner(engine, "zelph_list"); refused != ZELPH_OK) return refused;

    return guarded([&]
                   {
        auto* graph = engine->interactive.graph();

        // The empty cons list IS nil - the node every non-empty list ends
        // at - which is what zelph/list returns for no arguments too.
        if (count == 0)
        {
            *out_node = graph->core.Nil;
            return succeed();
        }

        std::vector<zelph::network::Node> nodes;
        nodes.reserve(count);
        for (size_t i = 0; i < count; ++i)
        {
            if (!elements[i]) return fail(ZELPH_INVALID_ARGUMENT, "element " + std::to_string(i) + " is not a node");
            nodes.push_back(elements[i]);
        }

        *out_node = graph->list(nodes);
        return succeed(); });
}

int32_t zelph_list_elements(zelph_engine* engine, const zelph_node list, zelph_node* out_nodes, size_t* count)
{
    if (!engine || !count) return fail(ZELPH_INVALID_ARGUMENT, "engine and count are required");
    if (!list)
    {
        *count = 0;
        return fail(ZELPH_INVALID_ARGUMENT, "list is 0");
    }

    return guarded([&]
                   {
        auto* graph = engine->interactive.graph();

        std::vector<zelph_node> values;

        // A cons cell is the fact (car cons cdr): the car is its subject and
        // the cdr its single object. Traversing it is therefore parse_fact,
        // not a list operation - which is why a caller outside the library
        // could not do this with the calls that existed.
        zelph::network::Node cell = list;
        while (cell != graph->core.Nil)
        {
            if (!graph->exists(cell) || graph->parse_relation(cell) != graph->core.Cons)
            {
                *count = 0;
                return fail(ZELPH_INVALID_ARGUMENT, "node is not a cons list");
            }

            zelph::network::adjacency_set objects;
            const zelph::network::Node    car = graph->parse_fact(cell, objects, 0);
            if (!car || objects.empty())
            {
                *count = 0;
                return fail(ZELPH_INVALID_ARGUMENT, "cons cell is malformed");
            }

            values.push_back(car);
            cell = *objects.begin();
        }

        return write_array(values, out_nodes, count); });
}

int32_t zelph_name(zelph_engine* engine, const zelph_node node, const char* lang, char** out_name)
{
    if (!engine || !out_name) return fail(ZELPH_INVALID_ARGUMENT, "engine and out_name are required");
    *out_name = nullptr;
    if (!node) return fail(ZELPH_INVALID_ARGUMENT, "node is 0");

    return guarded([&]
                   {
        const std::string name = engine->interactive.graph()->get_name(node, language(engine, lang), true);
        if (name.empty())
            return succeed(); // unnamed is not an error, it is an answer

        char* copy = static_cast<char*>(std::malloc(name.size() + 1));
        if (!copy) return fail(ZELPH_RUNTIME_ERROR, "out of memory");
        std::memcpy(copy, name.c_str(), name.size() + 1);
        *out_name = copy;
        return succeed(); });
}

int32_t zelph_sources(zelph_engine*    engine,
                      const zelph_node predicate,
                      const zelph_node target,
                      zelph_node*      out_nodes,
                      size_t*          count)
{
    if (!engine || !count) return fail(ZELPH_INVALID_ARGUMENT, "engine and count are required");
    if (!predicate || !target)
    {
        *count = 0;
        return fail(ZELPH_INVALID_ARGUMENT, "predicate and target must be nodes");
    }

    return guarded([&]
                   {
        const zelph::network::adjacency_set sources = engine->interactive.graph()->get_fact_subjects(predicate, target);

        std::vector<zelph_node> values;
        values.reserve(sources.size());
        for (const zelph::network::Node source : sources)
            values.push_back(source);

        return write_array(values, out_nodes, count); });
}

int32_t zelph_load(zelph_engine* engine, const char* path)
{
    if (!engine || !path) return fail(ZELPH_INVALID_ARGUMENT, "engine and path are required");

    if (const int32_t refused = require_owner(engine, "zelph_load"); refused != ZELPH_OK) return refused;

    // A network file replaces the graph, and the identifier of a variable
    // remembered by name afterwards belongs to the graph that was loaded:
    // the variable counter from the file reassigns it, resulting in two
    // names pointing to the same variable. The neurons of a compiled net
    // are node identifiers from the old graph as well, and its write-back
    // would set weights between whatever nodes carry them afterwards, so
    // its handle is rejected from that point forward. A dump imported
    // instead of retrieved from its cache extends the graph, so only a load
    // that advanced the epoch forgets them.
    const std::uint64_t epoch  = engine->interactive.graph()->graph_epoch();
    const int32_t       status = guarded([&]
                                         {
        engine->interactive.execute_command({".load", path});
        return succeed(); });
    if (engine->interactive.graph()->graph_epoch() != epoch)
    {
        engine->variables.clear();
        engine->nets.retire_all();
    }
    return status;
}

int32_t zelph_save(zelph_engine* engine, const char* path)
{
    if (!engine || !path) return fail(ZELPH_INVALID_ARGUMENT, "engine and path are required");

    if (const int32_t refused = require_owner(engine, "zelph_save"); refused != ZELPH_OK) return refused;

    return guarded([&]
                   {
        engine->interactive.execute_command({".save", path});
        return succeed(); });
}

int32_t zelph_nn_compile(zelph_engine*     engine,
                         const zelph_node* layers,
                         const size_t      layer_count,
                         const int32_t     activation,
                         zelph_net*        out_handle)
{
    if (!engine || !layers || !out_handle) return fail(ZELPH_INVALID_ARGUMENT, "engine, layers and out_handle are required");
    if (layer_count < 2) return fail(ZELPH_INVALID_ARGUMENT, "a network needs at least 2 layers");
    if (activation != ZELPH_ACTIVATION_RELU && activation != ZELPH_ACTIVATION_LEAKY_RELU)
        return fail(ZELPH_INVALID_ARGUMENT, "unknown activation " + std::to_string(activation));

    if (const int32_t refused = require_owner(engine, "zelph_nn_compile"); refused != ZELPH_OK) return refused;

    return guarded([&]
                   {
        std::vector<zelph::network::Node> nodes;
        nodes.reserve(layer_count);
        for (size_t i = 0; i < layer_count; ++i)
        {
            if (!layers[i]) return fail(ZELPH_INVALID_ARGUMENT, "layer " + std::to_string(i) + " is not a node");
            nodes.push_back(layers[i]);
        }

        auto net = zelph::network::NeuralNet::compile(
            *engine->interactive.graph(),
            nodes,
            activation == ZELPH_ACTIVATION_LEAKY_RELU
                ? zelph::network::Activation::LeakyRelu
                : zelph::network::Activation::Relu);

        *out_handle = engine->nets.add(std::move(net));
        return succeed(); });
}

int32_t zelph_nn_connect_layers(zelph_engine*    engine,
                                const zelph_node from_layer,
                                const zelph_node to_layer,
                                const double     scale,
                                const uint64_t   seed,
                                int64_t*         out_created)
{
    if (!engine) return fail(ZELPH_INVALID_ARGUMENT, "engine is required");
    if (!from_layer || !to_layer) return fail(ZELPH_INVALID_ARGUMENT, "both layers must be nodes");

    if (const int32_t refused = require_owner(engine, "zelph_nn_connect_layers"); refused != ZELPH_OK) return refused;

    return guarded([&]
                   {
        const int64_t created = zelph::network::connect_layers(*engine->interactive.graph(), from_layer, to_layer, scale, seed);
        if (out_created) *out_created = created;
        return succeed(); });
}

int32_t zelph_nn_eval_nodes(zelph_engine*     engine,
                            const zelph_net   handle,
                            const zelph_node* input_nodes,
                            const double*     input_activations,
                            const size_t      input_count,
                            const int32_t     top_k,
                            zelph_node*       out_nodes,
                            double*           out_scores,
                            size_t*           count)
{
    if (!engine || !count) return fail(ZELPH_INVALID_ARGUMENT, "engine and count are required");
    if (input_count > 0 && !input_nodes) return fail(ZELPH_INVALID_ARGUMENT, "input_nodes is null");

    const auto net = find_net(engine, handle);
    if (!net)
    {
        *count = 0;
        return fail(ZELPH_INVALID_ARGUMENT, "invalid network handle");
    }

    return guarded([&]
                   { return write_ranked(net->eval_nodes(activations(input_nodes, input_activations, input_count)),
                                         top_k,
                                         out_nodes,
                                         out_scores,
                                         count); });
}

int32_t zelph_nn_layer_nodes(zelph_engine*   engine,
                             const zelph_net handle,
                             const size_t    layer,
                             zelph_node*     out_nodes,
                             size_t*         count)
{
    if (!engine || !count) return fail(ZELPH_INVALID_ARGUMENT, "engine and count are required");

    const auto net = find_net(engine, handle);
    if (!net)
    {
        *count = 0;
        return fail(ZELPH_INVALID_ARGUMENT, "invalid network handle");
    }

    return guarded([&]
                   {
        if (layer >= net->layer_count())
        {
            *count = 0;
            return fail(ZELPH_INVALID_ARGUMENT,
                        "layer " + std::to_string(layer) + " of a network with " + std::to_string(net->layer_count()));
        }
        return write_array(net->layer_nodes(layer), out_nodes, count); });
}

int32_t zelph_nn_eval_slots(zelph_engine*   engine,
                            const zelph_net handle,
                            const size_t*   input_slots,
                            const double*   input_activations,
                            const size_t    input_count,
                            const int32_t   top_k,
                            zelph_node*     out_nodes,
                            double*         out_scores,
                            size_t*         count)
{
    if (!engine || !count) return fail(ZELPH_INVALID_ARGUMENT, "engine and count are required");
    if (input_count > 0 && !input_slots) return fail(ZELPH_INVALID_ARGUMENT, "input_slots is null");

    const auto net = find_net(engine, handle);
    if (!net)
    {
        *count = 0;
        return fail(ZELPH_INVALID_ARGUMENT, "invalid network handle");
    }

    return guarded([&]
                   { return write_ranked(net->eval_slots(input_slots, input_activations, input_count),
                                         top_k,
                                         out_nodes,
                                         out_scores,
                                         count); });
}

int32_t zelph_nn_train_nodes(zelph_engine*     engine,
                             const zelph_net   handle,
                             const zelph_node* input_nodes,
                             const double*     input_activations,
                             const size_t      input_count,
                             const zelph_node* target_nodes,
                             const double*     target_activations,
                             const size_t      target_count,
                             const double      learning_rate,
                             double*           out_loss)
{
    if (!engine) return fail(ZELPH_INVALID_ARGUMENT, "engine is required");
    if (input_count > 0 && !input_nodes) return fail(ZELPH_INVALID_ARGUMENT, "input_nodes is null");
    if (target_count > 0 && !target_nodes) return fail(ZELPH_INVALID_ARGUMENT, "target_nodes is null");

    const auto net = find_net(engine, handle);
    if (!net) return fail(ZELPH_INVALID_ARGUMENT, "invalid network handle");

    return guarded([&]
                   {
        const double loss = net->train_nodes(activations(input_nodes, input_activations, input_count),
                                             activations(target_nodes, target_activations, target_count),
                                             learning_rate);
        if (out_loss) *out_loss = loss;
        return succeed(); });
}

int32_t zelph_nn_train_slots(zelph_engine*     engine,
                             const zelph_net   handle,
                             const size_t*     input_slots,
                             const double*     input_activations,
                             const size_t      input_count,
                             const zelph_node* target_nodes,
                             const double*     target_activations,
                             const size_t      target_count,
                             const double      learning_rate,
                             double*           out_loss)
{
    if (!engine) return fail(ZELPH_INVALID_ARGUMENT, "engine is required");
    if (input_count > 0 && !input_slots) return fail(ZELPH_INVALID_ARGUMENT, "input_slots is null");
    if (target_count > 0 && !target_nodes) return fail(ZELPH_INVALID_ARGUMENT, "target_nodes is null");

    const auto net = find_net(engine, handle);
    if (!net) return fail(ZELPH_INVALID_ARGUMENT, "invalid network handle");

    return guarded([&]
                   {
        const double loss = net->train_slots(input_slots, input_activations, input_count,
                                             activations(target_nodes, target_activations, target_count),
                                             learning_rate);
        if (out_loss) *out_loss = loss;
        return succeed(); });
}

int32_t zelph_nn_accumulator_size(zelph_engine* engine, const zelph_net handle, size_t* out_size)
{
    if (!engine || !out_size) return fail(ZELPH_INVALID_ARGUMENT, "engine and out_size are required");

    const auto net = find_net(engine, handle);
    if (!net) return fail(ZELPH_INVALID_ARGUMENT, "invalid network handle");

    return guarded([&]
                   {
        *out_size = net->accumulator_size();
        return succeed(); });
}

int32_t zelph_nn_accumulator_set(zelph_engine*   engine,
                                 const zelph_net handle,
                                 const size_t*   slots,
                                 const double*   activations,
                                 const size_t    count,
                                 double*         accumulator,
                                 const size_t    accumulator_size)
{
    if (!engine || !accumulator) return fail(ZELPH_INVALID_ARGUMENT, "engine and accumulator are required");
    if (count > 0 && !slots) return fail(ZELPH_INVALID_ARGUMENT, "slots is null");

    const auto net = find_net(engine, handle);
    if (!net) return fail(ZELPH_INVALID_ARGUMENT, "invalid network handle");

    return guarded([&]
                   {
        net->accumulator_set(slots, activations, count, accumulator, accumulator_size);
        return succeed(); });
}

int32_t zelph_nn_accumulator_update(zelph_engine*   engine,
                                    const zelph_net handle,
                                    const size_t*   added,
                                    const double*   added_activations,
                                    const size_t    added_count,
                                    const size_t*   removed,
                                    const double*   removed_activations,
                                    const size_t    removed_count,
                                    double*         accumulator,
                                    const size_t    accumulator_size)
{
    if (!engine || !accumulator) return fail(ZELPH_INVALID_ARGUMENT, "engine and accumulator are required");
    if (added_count > 0 && !added) return fail(ZELPH_INVALID_ARGUMENT, "added is null");
    if (removed_count > 0 && !removed) return fail(ZELPH_INVALID_ARGUMENT, "removed is null");

    const auto net = find_net(engine, handle);
    if (!net) return fail(ZELPH_INVALID_ARGUMENT, "invalid network handle");

    return guarded([&]
                   {
        net->accumulator_update(added, added_activations, added_count,
                                removed, removed_activations, removed_count,
                                accumulator, accumulator_size);
        return succeed(); });
}

int32_t zelph_nn_accumulator_eval(zelph_engine*   engine,
                                  const zelph_net handle,
                                  const double*   accumulator,
                                  const size_t    accumulator_size,
                                  const int32_t   top_k,
                                  zelph_node*     out_nodes,
                                  double*         out_scores,
                                  size_t*         count)
{
    if (!engine || !count) return fail(ZELPH_INVALID_ARGUMENT, "engine and count are required");
    if (!accumulator) return fail(ZELPH_INVALID_ARGUMENT, "accumulator is null");

    const auto net = find_net(engine, handle);
    if (!net)
    {
        *count = 0;
        return fail(ZELPH_INVALID_ARGUMENT, "invalid network handle");
    }

    return guarded([&]
                   { return write_ranked(net->accumulator_eval(accumulator, accumulator_size),
                                         top_k,
                                         out_nodes,
                                         out_scores,
                                         count); });
}

int32_t zelph_nn_write_back(zelph_engine* engine, const zelph_net handle)
{
    if (!engine) return fail(ZELPH_INVALID_ARGUMENT, "engine is required");

    const auto net = find_net(engine, handle);
    if (!net) return fail(ZELPH_INVALID_ARGUMENT, "invalid network handle");

    return guarded([&]
                   {
        net->write_back(*engine->interactive.graph());
        return succeed(); });
}

int32_t zelph_nn_snapshot_shape(zelph_engine* engine, const zelph_net handle, size_t* out_sizes, size_t* count)
{
    if (!engine || !count) return fail(ZELPH_INVALID_ARGUMENT, "engine and count are required");

    const auto net = find_net(engine, handle);
    if (!net)
    {
        *count = 0;
        return fail(ZELPH_INVALID_ARGUMENT, "invalid network handle");
    }

    return guarded([&]
                   {
        // The shapes remain unchanged once the net is compiled, so they
        // come from its layers rather than from a copy of each weight.
        std::vector<size_t> sizes;
        for (size_t k = 0; k + 1 < net->layer_count(); ++k)
            sizes.push_back(net->layer_nodes(k).size() * net->layer_nodes(k + 1).size());

        return write_array(sizes, out_sizes, count); });
}

int32_t zelph_nn_snapshot(zelph_engine* engine, const zelph_net handle, double* out_weights, size_t* count)
{
    if (!engine || !count) return fail(ZELPH_INVALID_ARGUMENT, "engine and count are required");

    const auto net = find_net(engine, handle);
    if (!net)
    {
        *count = 0;
        return fail(ZELPH_INVALID_ARGUMENT, "invalid network handle");
    }

    return guarded([&]
                   {
        const auto          weights = net->weights();
        std::vector<double> flat;
        for (const auto& matrix : weights)
            flat.insert(flat.end(), matrix.begin(), matrix.end());

        return write_array(flat, out_weights, count); });
}

int32_t zelph_nn_restore(zelph_engine*   engine,
                         const zelph_net handle,
                         const double*   weights,
                         const size_t    weight_count,
                         const size_t*   sizes,
                         const size_t    size_count)
{
    if (!engine || !sizes) return fail(ZELPH_INVALID_ARGUMENT, "engine and sizes are required");
    if (weight_count > 0 && !weights) return fail(ZELPH_INVALID_ARGUMENT, "weights is null");

    const auto net = find_net(engine, handle);
    if (!net) return fail(ZELPH_INVALID_ARGUMENT, "invalid network handle");

    size_t total = 0;
    for (size_t i = 0; i < size_count; ++i)
        total += sizes[i];
    if (total != weight_count)
        return fail(ZELPH_INVALID_ARGUMENT,
                    "sizes sum to " + std::to_string(total) + ", weight_count is " + std::to_string(weight_count));

    return guarded([&]
                   {
        std::vector<std::vector<double>> matrices;
        matrices.reserve(size_count);
        size_t offset = 0;
        for (size_t i = 0; i < size_count; ++i)
        {
            matrices.emplace_back(weights + offset, weights + offset + sizes[i]);
            offset += sizes[i];
        }

        net->set_weights(matrices);
        return succeed(); });
}

/* --------------------------------------------------------------- reasoning */

int32_t zelph_variable(zelph_engine* engine, const char* name, zelph_node* out_node)
{
    if (!engine || !name || !out_node) return fail(ZELPH_INVALID_ARGUMENT, "engine, name and out_node are required");

    if (const int32_t refused = require_owner(engine, "zelph_variable"); refused != ZELPH_OK) return refused;

    return guarded([&]
                   {
        auto it = engine->variables.find(name);
        if (it != engine->variables.end())
        {
            *out_node = it->second;
            return succeed();
        }

        auto* graph = engine->interactive.graph();
        const zelph::network::Node variable = graph->var();
        graph->set_name(variable, name, graph->lang(), false);
        engine->variables[name] = variable;

        *out_node = variable;
        return succeed(); });
}

int32_t zelph_clear_variables(zelph_engine* engine)
{
    if (!engine) return fail(ZELPH_INVALID_ARGUMENT, "engine is required");
    if (const int32_t refused = require_owner(engine, "zelph_clear_variables"); refused != ZELPH_OK) return refused;

    engine->variables.clear();
    return succeed();
}

namespace
{
    // Shared by zelph_set and zelph_collection: both take a set of nodes and
    // differ only in whether the result has an identity of its own.
    template <typename F>
    int32_t node_set(const zelph_node* elements, size_t count, zelph_node* out_node, F&& build)
    {
        std::unordered_set<zelph::network::Node> set;
        for (size_t i = 0; i < count; ++i)
        {
            if (!elements[i]) return fail(ZELPH_INVALID_ARGUMENT, "element " + std::to_string(i) + " is not a node");
            set.insert(elements[i]);
        }

        *out_node = build(set);
        return succeed();
    }
}

int32_t zelph_set(zelph_engine* engine, const zelph_node* elements, const size_t count, zelph_node* out_node)
{
    if (!engine || !out_node) return fail(ZELPH_INVALID_ARGUMENT, "engine and out_node are required");
    if (count > 0 && !elements) return fail(ZELPH_INVALID_ARGUMENT, "elements is null");

    if (const int32_t refused = require_owner(engine, "zelph_set"); refused != ZELPH_OK) return refused;

    return guarded([&]
                   { return node_set(elements, count, out_node, [&](const auto& set)
                                     { return engine->interactive.graph()->set(set); }); });
}

int32_t zelph_collection(zelph_engine* engine, const zelph_node* elements, const size_t count, zelph_node* out_node)
{
    if (!engine || !out_node) return fail(ZELPH_INVALID_ARGUMENT, "engine and out_node are required");
    if (count > 0 && !elements) return fail(ZELPH_INVALID_ARGUMENT, "elements is null");

    if (const int32_t refused = require_owner(engine, "zelph_collection"); refused != ZELPH_OK) return refused;

    return guarded([&]
                   { return node_set(elements, count, out_node, [&](const auto& set)
                                     { return engine->interactive.graph()->collection(set); }); });
}

int32_t zelph_negate(zelph_engine* engine, const zelph_node pattern, zelph_node* out_node)
{
    if (!engine || !out_node) return fail(ZELPH_INVALID_ARGUMENT, "engine and out_node are required");
    if (!pattern) return fail(ZELPH_INVALID_ARGUMENT, "pattern is not a node");

    if (const int32_t refused = require_owner(engine, "zelph_negate"); refused != ZELPH_OK) return refused;

    return guarded([&]
                   {
        *out_node = engine->interactive.graph()->negate(pattern);
        return succeed(); });
}

int32_t zelph_exists(zelph_engine*     engine,
                     const zelph_node  subject,
                     const zelph_node  predicate,
                     const zelph_node* objects,
                     const size_t      object_count,
                     int32_t*          out_exists)
{
    if (!engine || !objects || !out_exists) return fail(ZELPH_INVALID_ARGUMENT, "engine, objects and out_exists are required");
    if (!subject || !predicate) return fail(ZELPH_INVALID_ARGUMENT, "subject and predicate must be nodes");
    if (object_count == 0) return fail(ZELPH_INVALID_ARGUMENT, "a fact needs at least one object");

    return guarded([&]
                   {
        zelph::network::adjacency_set set;
        for (size_t i = 0; i < object_count; ++i)
        {
            if (!objects[i]) return fail(ZELPH_INVALID_ARGUMENT, "object " + std::to_string(i) + " is not a node");
            set.insert(objects[i]);
        }

        // The same question zelph/exists answers, and it has to be answered
        // the same way: a fact carrying FURTHER objects satisfies this one,
        // because that is what unification matches. The exact hash alone said
        // "no" to a triple the engine's own rules fire on -- ask about
        // "a p b" while the graph holds "a p b c" and a rule with exactly
        // that condition derives from it, so the ABI contradicted the engine
        // it speaks for. The Janet side was corrected for this; the C side is
        // the other reader of it.
        //
        // is_asserted_fact is the second half, and the one a caller cannot
        // reach through this header alone: a network LOADED here carries the
        // rule-pattern and refutation markings it was saved with, and neither
        // is a claim. "Does this fact exist" means "did anyone claim it".
        //
        // The engine's bookkeeping is not there either, just as with
        // zelph/exists: a ground rule condition does not see it either.
        zelph::network::Reasoning* const graph = engine->interactive.graph();

        const zelph::network::Answer exact = graph->check_fact(subject, predicate, set);
        const zelph::network::Node   found = exact.relation();
        bool                         holds = exact.is_known() && graph->check_fact(found).is_correct() && graph->is_asserted_fact(found) && !((predicate == graph->core.IsA || predicate == graph->core.PartOf) && graph->is_bookkeeping(found));

        // Past the exact fact, the two sides ask a single matcher -- the one
        // that matches a ground rule condition (ground_condition_matches): a
        // statement within the arguments is stated by a fact containing
        // additional objects, and a claimed wider fact counts also where the
        // exact node exists solely as a rule's pattern.
        if (!holds && graph->may_hold_wider_statements())
            holds = zelph::network::ground_condition_matches(graph, subject, predicate, set);

        *out_exists = holds ? 1 : 0;
        return succeed(); });
}

int32_t zelph_targets(zelph_engine*    engine,
                      const zelph_node subject,
                      const zelph_node predicate,
                      zelph_node*      out_nodes,
                      size_t*          count)
{
    if (!engine || !count) return fail(ZELPH_INVALID_ARGUMENT, "engine and count are required");
    if (!subject || !predicate)
    {
        *count = 0;
        return fail(ZELPH_INVALID_ARGUMENT, "subject and predicate must be nodes");
    }

    return guarded([&]
                   {
        const zelph::network::adjacency_set targets = engine->interactive.graph()->get_fact_objects(subject, predicate);

        std::vector<zelph_node> values;
        values.reserve(targets.size());
        for (const zelph::network::Node target : targets)
            values.push_back(target);

        return write_array(values, out_nodes, count); });
}

int32_t zelph_rule(zelph_engine*     engine,
                   const zelph_node* conditions,
                   const size_t      condition_count,
                   const zelph_node* consequences,
                   const size_t      consequence_count,
                   zelph_node*       out_condition_set)
{
    if (!engine || !conditions || !consequences || !out_condition_set)
        return fail(ZELPH_INVALID_ARGUMENT, "engine, conditions, consequences and out_condition_set are required");
    if (condition_count == 0) return fail(ZELPH_INVALID_ARGUMENT, "a rule needs at least one condition");
    if (consequence_count == 0) return fail(ZELPH_INVALID_ARGUMENT, "a rule needs at least one consequence");

    if (const int32_t refused = require_owner(engine, "zelph_rule"); refused != ZELPH_OK) return refused;

    return guarded([&]
                   {
        auto* graph = engine->interactive.graph();

        std::unordered_set<zelph::network::Node> set;
        for (size_t i = 0; i < condition_count; ++i)
        {
            if (!conditions[i]) return fail(ZELPH_INVALID_ARGUMENT, "condition " + std::to_string(i) + " is not a node");
            set.insert(conditions[i]);
        }

        zelph::network::adjacency_set heads;
        for (size_t i = 0; i < consequence_count; ++i)
        {
            if (!consequences[i]) return fail(ZELPH_INVALID_ARGUMENT, "consequence " + std::to_string(i) + " is not a node");
            heads.insert(consequences[i]);
        }

        // A consequence that writes a fact with a predicate not bound by any
        // condition is rejected before anything is written, as each rule
        // builder in Janet refuses it (unbound_predicate): the rule triggered
        // without a predicate to write, and a variable that also stood as a
        // subject or an object got a new node, displayed as "->".
        if (const std::string why = zelph::network::unbound_predicate(graph, {set.begin(), set.end()}, heads); !why.empty())
            throw std::runtime_error("zelph_rule: " + why);

        // The conditions become a collection marked as a conjunction, while
        // the consequences serve as the objects of a single causation fact
        // applied to it, as expressed in the notation `(A) => (B) (C)`. That
        // IS the rule - there is no rule object beyond the graph. Each
        // consequence corresponded to a causation fact, meaning one rule per
        // consequence, and a fresh variable shared by two consequences
        // received a witness in each instance.
        const zelph::network::Node condition_set = graph->collection(set);
        graph->fact(condition_set, graph->core.IsA, {graph->core.Conjunction});
        graph->fact(condition_set, graph->core.Causes, heads);

        *out_condition_set = condition_set;
        return succeed(); });
}

namespace
{
    int32_t run_command(zelph_engine* engine, const char* const function, const char* command)
    {
        if (!engine) return fail(ZELPH_INVALID_ARGUMENT, "engine is required");
        if (const int32_t refused = require_owner(engine, function); refused != ZELPH_OK) return refused;

        return guarded([&]
                       {
            engine->interactive.execute_command({command});
            return succeed(); });
    }
}

int32_t zelph_run(zelph_engine* engine)
{
    return run_command(engine, "zelph_run", ".run");
}

int32_t zelph_run_once(zelph_engine* engine)
{
    return run_command(engine, "zelph_run_once", ".run-once");
}

int32_t zelph_run_delta(zelph_engine* engine)
{
    return run_command(engine, "zelph_run_delta", ".run-delta");
}

int32_t zelph_set_parallel(zelph_engine* engine, int32_t enabled, int32_t* out_previous)
{
    if (!engine) return fail(ZELPH_INVALID_ARGUMENT, "engine is required");

    if (const int32_t refused = require_owner(engine, "zelph_set_parallel"); refused != ZELPH_OK) return refused;

    return guarded([&]
                   {
        auto* graph = engine->interactive.graph();
        const bool previous = graph->use_parallel();
        if (out_previous) *out_previous = previous ? 1 : 0;
        if (previous != (enabled != 0)) graph->toggle_parallel();
        return succeed(); });
}

int32_t zelph_set_threads(zelph_engine* engine, int32_t threads, int32_t* out_previous)
{
    if (!engine) return fail(ZELPH_INVALID_ARGUMENT, "engine is required");
    if (threads < 0 || static_cast<uint32_t>(threads) > zelph::concurrency::thread_count::max_threads)
        return fail(ZELPH_INVALID_ARGUMENT, "threads is a number from 1 to " + std::to_string(zelph::concurrency::thread_count::max_threads) + ", or 0 for the count of the process");

    if (const int32_t refused = require_owner(engine, "zelph_set_threads"); refused != ZELPH_OK) return refused;

    return guarded([&]
                   {
        auto* graph = engine->interactive.graph();
        if (out_previous) *out_previous = static_cast<int32_t>(graph->threads_setting());
        graph->set_threads(static_cast<unsigned>(threads));
        return succeed(); });
}

int32_t zelph_threads(zelph_engine* engine, int32_t* out_threads)
{
    if (!engine || !out_threads) return fail(ZELPH_INVALID_ARGUMENT, "engine and out_threads are required");

    if (const int32_t refused = require_owner(engine, "zelph_threads"); refused != ZELPH_OK) return refused;

    return guarded([&]
                   {
        *out_threads = static_cast<int32_t>(engine->interactive.graph()->threads());
        return succeed(); });
}

int32_t zelph_query(zelph_engine*    engine,
                    const zelph_node pattern,
                    zelph_node*      pairs,
                    size_t*          pair_count,
                    size_t*          row_sizes,
                    size_t*          row_count)
{
    if (!engine || !pair_count || !row_count) return fail(ZELPH_INVALID_ARGUMENT, "engine, pair_count and row_count are required");
    if (!pattern)
    {
        *pair_count = 0;
        *row_count  = 0;
        return fail(ZELPH_INVALID_ARGUMENT, "pattern is not a node");
    }

    if (const int32_t refused = require_owner(engine, "zelph_query"); refused != ZELPH_OK) return refused;

    return guarded([&]
                   {
        auto* graph = engine->interactive.graph();

        std::vector<std::shared_ptr<zelph::network::Variables>> results;
        graph->set_query_collector(&results);
        graph->apply_rule(0, pattern);
        graph->set_query_collector(nullptr);

        std::vector<zelph_node> flat;
        std::vector<size_t>     sizes;
        sizes.reserve(results.size());
        for (const auto& row : results)
        {
            sizes.push_back(row->size());
            for (const auto& [variable, bound] : *row)
            {
                flat.push_back(variable);
                flat.push_back(bound);
            }
        }

        // Both buffers have to fit before either is written, so a caller that
        // sized only one of them gets a clean refusal rather than half an
        // answer.
        const size_t pair_capacity = *pair_count;
        const size_t row_capacity  = *row_count;
        *pair_count                = flat.size() / 2;
        *row_count                 = sizes.size();

        if (*pair_count > pair_capacity || *row_count > row_capacity
            || (!pairs && *pair_count > 0) || (!row_sizes && *row_count > 0))
            return fail(ZELPH_BUFFER_TOO_SMALL,
                        "need " + std::to_string(*pair_count) + " pairs in "
                            + std::to_string(*row_count) + " rows");

        std::copy(flat.begin(), flat.end(), pairs);
        std::copy(sizes.begin(), sizes.end(), row_sizes);
        return succeed(); });
}

int32_t zelph_cluster(zelph_engine* engine, const char* name)
{
    if (!engine) return fail(ZELPH_INVALID_ARGUMENT, "engine is required");
    if (name && zelph::network::Zelph::is_scratch_cluster_name(name))
        return fail(ZELPH_INVALID_ARGUMENT, zelph::network::Zelph::scratch_cluster_name_refusal(name));

    if (const int32_t refused = require_owner(engine, "zelph_cluster"); refused != ZELPH_OK) return refused;

    return guarded([&]
                   {
        auto* graph = engine->interactive.graph();
        if (!name || std::string(name) == "default")
            graph->deactivate_cluster();
        else
            graph->set_active_cluster(name);
        return succeed(); });
}

int32_t zelph_cluster_active(zelph_engine* engine, char** out_name)
{
    if (!engine || !out_name) return fail(ZELPH_INVALID_ARGUMENT, "engine and out_name are required");
    *out_name = nullptr;

    if (const int32_t refused = require_owner(engine, "zelph_cluster_active"); refused != ZELPH_OK) return refused;

    return guarded([&]
                   {
        const std::string name = engine->interactive.graph()->active_cluster_name();
        if (name.empty() || name == "default")
            return succeed(); // the default is "no cluster", not a name

        char* copy = static_cast<char*>(std::malloc(name.size() + 1));
        if (!copy) return fail(ZELPH_RUNTIME_ERROR, "out of memory");
        std::memcpy(copy, name.c_str(), name.size() + 1);
        *out_name = copy;
        return succeed(); });
}

int32_t zelph_cluster_drop(zelph_engine* engine, const char* name, int64_t* out_removed)
{
    if (!engine || !name) return fail(ZELPH_INVALID_ARGUMENT, "engine and name are required");

    if (const int32_t refused = require_owner(engine, "zelph_cluster_drop"); refused != ZELPH_OK) return refused;

    return guarded([&]
                   {
        const size_t removed = engine->interactive.graph()->drop_cluster(name);
        if (out_removed) *out_removed = static_cast<int64_t>(removed);
        return succeed(); });
}

int32_t zelph_cluster_count(zelph_engine* engine, const char* name, int64_t* out_count)
{
    if (!engine || !name || !out_count) return fail(ZELPH_INVALID_ARGUMENT, "engine, name and out_count are required");

    if (const int32_t refused = require_owner(engine, "zelph_cluster_count"); refused != ZELPH_OK) return refused;

    return guarded([&]
                   {
        *out_count = -1;
        for (const auto& [cluster, count] : engine->interactive.graph()->list_clusters())
        {
            if (cluster == name)
            {
                *out_count = static_cast<int64_t>(count);
                break;
            }
        }
        return succeed(); });
}
