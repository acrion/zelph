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

/*
 * The C ABI of zelph.
 *
 * It exists so that a program in another language can drive the graph and its
 * compiled networks without going through the Janet host. The surface is the
 * one the Janet bindings expose for the same purposes, in the same order of
 * arguments, so a caller can be ported between the two without re-reading the
 * semantics.
 *
 * Conventions, uniform across every function here:
 *
 *   - Every function returns an int32_t status, one of the zelph_status
 *     values. Results are written through out-parameters. No exception ever
 *     crosses this boundary; a failure sets the thread's last error, which
 *     zelph_last_error() returns.
 *   - A node is a uint64_t, stable across calls and through a save/load
 *     cycle. A named node takes the subsequent value from the engine's node
 *     counter, and a file stores it alongside its names, so a graph loaded
 *     from that file resolves the name back to the same number, whereas an
 *     engine constructing the same graph independently might assign it a
 *     different one. A fact, a list, or a set constant IS the hash of its
 *     components, so it yields the same number across every engine when
 *     based on identical nodes, and the number assigned to a blank node is
 *     derived from a hash of its document and either its label or its
 *     ordinal. A value node, the node representing a literal, takes the next
 *     number from a counter unique to it, so just like a named node it might
 *     receive a different number in an engine that builds the same graph
 *     independently, and a program requests it by its content
 *     (zelph_literal). 0 is not a node.
 *   - Strings are UTF-8. Strings passed IN are borrowed for the duration of
 *     the call. Strings handed OUT are owned by the caller and released with
 *     zelph_string_free(); the sole exception is zelph_last_error(), which
 *     borrows out of thread-local storage. A string ends at its first zero
 *     byte, except for the lexical form of a literal, which is passed in
 *     both directions with its length and may hold one.
 *   - Arrays handed OUT are written into a caller-supplied buffer. The
 *     accompanying count is in/out: on entry the buffer's capacity in
 *     elements, on return the number of elements the call produced. When the
 *     capacity is too small, nothing is written, the count is set to what
 *     would be needed and the call returns ZELPH_BUFFER_TOO_SMALL - so
 *     passing a null buffer with capacity 0 is the way to ask for the size.
 *
 * Threading. One engine per process: the Janet host associates with a
 * solitary script engine, and attempting to instantiate a second one while
 * the first remains active is rejected. The graph is tied to the thread
 * responsible for engine creation. Any invocation that modifies it, runs the
 * engine, or changes its state is blocked on any thread other than the main
 * thread, triggering ZELPH_RUNTIME_ERROR, and zelph_last_error() says "main
 * thread only": zelph_fact, zelph_refute, zelph_mention, zelph_list, zelph_set,
 * zelph_collection, zelph_negate, zelph_variable, zelph_clear_variables, zelph_rule,
 * zelph_run, zelph_run_once, zelph_run_delta, zelph_set_parallel,
 * zelph_set_threads, zelph_threads,
 * zelph_query, the four zelph_cluster calls, zelph_load, zelph_save,
 * zelph_nn_compile, and zelph_nn_connect_layers -- exactly as their
 * equivalent Janet functions are refused on a Janet thread. On a different
 * thread, zelph_resolve conducts solely a name lookup, and any name without
 * an associated node is rejected in that setting, with the message
 * "zelph_resolve: '<name>' has no node, and creating one is main thread
 * only". Reading the graph
 * (zelph_fact_parts, zelph_list_elements, zelph_name, zelph_iri_of,
 * zelph_literal_parts, zelph_sources, zelph_targets, zelph_exists,
 * zelph_node_kind) is permitted.
 * On a different thread, zelph_blank and zelph_blank_at perform only a lookup
 * of a blank node, zelph_iri only a lookup of the node of an IRI, and
 * zelph_literal only a lookup of the node of a literal, just as
 * zelph_resolve does for a name. A compiled net can be evaluated
 * concurrently from any number of threads, even while another thread trains
 * the same net -- this assurance is provided by NeuralNet itself -- and
 * zelph_nn_write_back is also permitted on any thread: it solely updates the
 * weights of the net's synapses, under the lock of the graph's weight store.
 * zelph_save reads the weights under the same lock, yet zelph_load replaces
 * the graph without taking it, thus a write-back must not run while the
 * engine's thread performs the load.
 * zelph_engine_destroy is not subject to refusal; invoke it on the thread
 * that originated the engine.
 */

#ifndef ZELPH_C_H
#define ZELPH_C_H

#include <zelph_export.h>

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C"
{
#endif

    /* Status codes. Every function in this header returns one of these. */
    enum zelph_status
    {
        ZELPH_OK = 0,

        /* A null pointer, a zero node, an out-of-range handle, an empty
           layer list - anything the caller can see from its own side. */
        ZELPH_INVALID_ARGUMENT = 1,

        /* The output buffer is smaller than the result; the count
           out-parameter holds the number of elements required. */
        ZELPH_BUFFER_TOO_SMALL = 2,

        /* The call reached the engine and the engine refused it. The reason
           is in zelph_last_error(). */
        ZELPH_RUNTIME_ERROR = 3
    };

    /* How a hidden layer's pre-activation becomes its activation.
     *
     * A property of the compiled VIEW: a net trained with one must be
     * evaluated with the same one, or its output changes. RELU is what every
     * net compiled before this option existed used, and is the value to pass
     * unless there is a reason not to. */
    enum zelph_activation
    {
        ZELPH_ACTIVATION_RELU = 0,

        /* max(0.01 x, x). The gradient is never exactly zero - which matters
           because with a plain ReLU a hidden layer whose every unit is
           negative for every input has an output of exactly 0 AND a gradient
           of exactly 0. That state is absorbing: no further training can
           leave it, and a small online-trained net can walk into it. */
        ZELPH_ACTIVATION_LEAKY_RELU = 1
    };

    /* Mirrors zelph::io::OutputChannel.

       The channel is how an EMBEDDED caller stays quiet, and an embedder
       almost certainly wants to be. zelph's primary front end is a REPL, so it
       narrates: a line per derived fact on OUT, the progress of a reasoning
       run on DIAGNOSTIC ("Starting reasoning with 24 worker threads.", a
       summary, a per-iteration note), decoration on PROMPT. Inside another
       program that is noise at best - and for a host with its own protocol on
       stdout, a protocol error.

         OUT         derived facts, query answers: the REPL's results, plus
                     the occasional line ABOUT them -- a run that filtered
                     deductions says so here rather than on DIAGNOSTIC,
                     because a reader who keeps only OUT must not keep an
                     incomplete derivation without the sentence saying it is
                     incomplete
         ERROR       something went wrong; keep this one
         DIAGNOSTIC  progress and summaries: the REPL's narration
         PROMPT      the REPL's own decoration

       A caller that wants none of the narration ignores everything except
       ERROR. Passing a null callback to zelph_engine_create is NOT that - it
       means "write to the process's standard streams", which is the REPL's
       behaviour and the loudest option. */
    enum zelph_channel
    {
        ZELPH_CHANNEL_OUT        = 0,
        ZELPH_CHANNEL_ERROR      = 1,
        ZELPH_CHANNEL_DIAGNOSTIC = 2,
        ZELPH_CHANNEL_PROMPT     = 3
    };

    typedef struct zelph_engine zelph_engine;

    typedef uint64_t zelph_node;

    /* Handle of a compiled network, as returned by zelph_nn_compile. */
    typedef int32_t zelph_net;

    /* Receives everything the engine prints. `newline` is 1 when the engine
       ended the line, 0 when it did not (prompts, partial writes). The text
       is borrowed for the duration of the call. */
    typedef void (*zelph_output_fn)(void* user_data, int32_t channel, const char* text, int32_t newline);

    /* The message of the last failed call ON THIS THREAD, or "" if the last
       call succeeded. Borrowed: valid until the next zelph_* call on this
       thread. */
    ZELPH_EXPORT const char* zelph_last_error(void);

    /* Release a string handed out by this API (zelph_name, zelph_iri_of,
       zelph_literal_parts). Passing null is allowed and does nothing. */
    ZELPH_EXPORT void zelph_string_free(char* text);

    /* Create the engine. `output` may be null, in which case output goes to
       the process's standard streams, as it does for the zelph binary.
       Refuses with ZELPH_RUNTIME_ERROR while another engine exists. */
    ZELPH_EXPORT int32_t zelph_engine_create(zelph_output_fn output, void* user_data, zelph_engine** out_engine);

    /* Destroy the engine. Passing null is allowed and does nothing. Every
       compiled-net handle of this engine dies with it. */
    ZELPH_EXPORT void zelph_engine_destroy(zelph_engine* engine);

    /* ---------------------------------------------------------------- graph */

    /* Resolve a name to its corresponding node, creating the node if it is
       absent. `lang` can be null to indicate the engine's current language.
       In the language `zelph`, the prefix `zelph:` belongs to the engine: a
       name beneath it that the engine does not know is found where a loaded
       network holds it, and is refused otherwise. */
    ZELPH_EXPORT int32_t zelph_resolve(zelph_engine* engine, const char* name, const char* lang, zelph_node* out_node);

    /* The kind of a node, as zelph_node_kind answers it. The kind is derived
       solely from the id: NAMED refers to a node that takes its id from the
       node counter (a named node, a core node, and every other such node),
       FACT denotes a node whose id is the hash of its parts (a statement, a
       set constant), SET_PATTERN, RECIPE and TEMPLATE are the kinds of rule
       text, and LITERAL is a value node, the node of an RDF literal. */
    enum zelph_kind
    {
        ZELPH_KIND_NAMED       = 0,
        ZELPH_KIND_BLANK       = 1,
        ZELPH_KIND_FACT        = 2,
        ZELPH_KIND_VARIABLE    = 3,
        ZELPH_KIND_SET_PATTERN = 4,
        ZELPH_KIND_RECIPE      = 5,
        ZELPH_KIND_TEMPLATE    = 6,
        ZELPH_KIND_LITERAL     = 7
    };

    /* The blank node that the document of this identity names by `label`,
       creating the node if the graph does not already contain it. The
       identifier of the node is determined solely by the two strings and by
       nothing else, ensuring that the same pair always produces the same
       node across every engine, and two documents never share a blank node.
       The label is taken as given and is not required to conform to the form
       a script writes. On a thread distinct from the engine's, the node is
       only looked up, and one the graph does not contain is refused, just as
       zelph_resolve refuses a name in that context. */
    ZELPH_EXPORT int32_t zelph_blank(zelph_engine* engine, const char* identity, const char* label, zelph_node* out_node);

    /* The blank node that this identity's document writes without a label,
       identified by its anonymous node number `ordinal`, counted starting
       from 0. Created and looked up as zelph_blank does. No label gives the
       same node. */
    ZELPH_EXPORT int32_t zelph_blank_at(zelph_engine* engine, const char* identity, uint64_t ordinal, zelph_node* out_node);

    /* The node associated with an IRI, creating it if the graph does not hold
       it: the node to which the namespace table maps the IRI. When a row is
       applicable (a module such as `rdf` registers the rows via
       zelph/namespace), that is the node named by the row within its language,
       as `http://www.wikidata.org/entity/Q42` is the node named `Q42` in
       `wikidata`; otherwise, it is the node named by the full IRI in the
       language `<iri>`. On the engine's thread, the first call with an IRI
       outside `https://zelph.org/ns#` imports the module `rdf` from the
       standard library, which is how a program has the module imported, and
       a program that uses IRIs makes the standard library reachable: as the
       directory `stdlib` beside its executable, or through ZELPH_STDLIB. An
       IRI never is a core node, and an IRI from the
       namespace `https://zelph.org/ns#`, which belongs to the engine, is
       either a name within the engine's vocabulary or is refused. `iri`
       denotes the absolute IRI without angle brackets, and a text that is
       none is refused.
       On a thread distinct from the engine's, the node is only looked up, and
       an IRI without a node is refused there, just as zelph_resolve refuses a
       name; such a call never imports the module and reads the table as it
       stands. */
    ZELPH_EXPORT int32_t zelph_iri(zelph_engine* engine, const char* iri, zelph_node* out_node);

    /* The canonical IRI of `node`, or null in *out_iri when the node has none:
       its name in the language `<iri>`, or the namespace of a row followed by
       the rest of the name in the row's language. zelph_iri gives the node
       again for it. When multiple IRIs name the node, the one that comes first
       in the order of its bytes. It reads the graph, thus it is permitted on
       every thread. On the engine's thread, a call for a named node that is
       not a core node imports the module `rdf` if nothing has imported it
       yet, and a call for any other node imports nothing: a program has the
       module imported with zelph_iri. Free the result using
       zelph_string_free. */
    ZELPH_EXPORT int32_t zelph_iri_of(zelph_engine* engine, zelph_node node, char** out_iri);

    /* The kind of `node`, one of the zelph_kind values. Reads the identifier
       and nothing from the graph, so it is permitted on every thread, and the
       node need not exist. */
    ZELPH_EXPORT int32_t zelph_node_kind(zelph_engine* engine, zelph_node node, int32_t* out_kind);

    /* The value node of an RDF literal, created if the graph does not already
       hold it: the node defined by a lexical form, a datatype, and, for a
       language-tagged string, a tag. The same three always give the same node
       within a network. The lexical form consists of `lexical_length` bytes of
       UTF-8 at `lexical`, compared byte for byte and never converted to a
       canonical form: it does not end at a zero byte, and `lexical` may be
       null when the length is 0. `datatype` is the absolute IRI of the
       datatype, without angle brackets, such as
       `http://www.w3.org/2001/XMLSchema#date`; a plain string uses
       `http://www.w3.org/2001/XMLSchema#string`. `lang` is the language tag
       and is given exactly for the datatype
       `http://www.w3.org/1999/02/22-rdf-syntax-ns#langString`, and is null or
       empty for all others; it is kept in lowercase. No node is created for
       the datatype: its node is the node associated with its IRI, which
       zelph_iri or a statement brings. The namespace table is consulted for
       the datatype exactly as zelph_iri consults it for an IRI, so the
       behaviour of zelph_iri regarding the module `rdf` and the standard
       library holds here as well. Rejected are a lexical form that is not
       valid UTF-8, a datatype that is not an absolute IRI or to whose IRI
       zelph_iri would give no node (an IRI under `https://zelph.org/ns#` that
       names nothing of the engine's vocabulary), a tag that is malformed, a
       tag given with a different datatype than the one specified above, and
       that datatype lacking a tag. Rejected as well are a lexical form of more
       than 256 MiB, which no chunk of the value section of a file holds, and
       the creation of a node in a graph that does not know every literal of
       the file it was loaded from: after a load that left chunks of the value
       section out, after a load that was refused once it had discarded the
       graph before it, and while the graph holds a value node without its
       text. A literal whose node such a graph holds with its text is found
       there all the same. A value node carries no name and is refused as the
       predicate of a statement. On a thread distinct from the engine's, the
       node is only looked up, and a literal lacking a node is rejected there,
       just as zelph_resolve refuses a name; in a graph that creates no value
       node, that rejection is the one of the engine's thread. */
    ZELPH_EXPORT int32_t zelph_literal(zelph_engine* engine,
                                       const char*   lexical,
                                       size_t        lexical_length,
                                       const char*   datatype,
                                       const char*   lang,
                                       zelph_node*   out_node);

    /* The literal a value node represents: its lexical form along with its
       length in bytes, the IRI of its datatype, and its language tag, which is
       null in *out_lang for a literal lacking one. The lexical form may hold
       zero bytes, hence its length determines where it ends; a single
       additional zero byte comes after it, so a form that holds none is a C
       string as well. For a node that is not a value node, all three results
       are null and the length is 0, which constitutes a valid answer and not
       an error; a value node that a load left without its text answers the
       same. It reads the graph, thus it is permitted on every thread. Free
       each of the three results using zelph_string_free. */
    ZELPH_EXPORT int32_t zelph_literal_parts(zelph_engine* engine,
                                             zelph_node    node,
                                             char**        out_lexical,
                                             size_t*       out_lexical_length,
                                             char**        out_datatype,
                                             char**        out_lang);

    /* Create the fact (subject predicate object...) and return its node. At
       least one object is required. The call functions as an assertion, as
       zelph/fact is in a Janet block: a statement that a rule only wrote
       down as its pattern, such as the ground condition of a loaded rule,
       transforms into data, and likewise any such pattern nested in it,
       unless situated as an argument of a predicate declared opaque
       (P ~ opaque), in which case it stays a mention (zelph_mention).
       The marking (F ~ refuted) of a ground fact F is refused with
       ZELPH_RUNTIME_ERROR: such a refutation is written with zelph_refute.
       A rule condition that is such a marking is written with zelph_mention,
       which records it without claiming it.
       A => fact whose consequence writes a fact with a predicate that no
       condition binds, which zelph_rule refuses, is not rejected here,
       because a generator’s inner rule maintains this form until the
       generator holds it: the next zelph_run, zelph_run_once,
       zelph_run_delta, or zelph_save checks it first, and if it remains a
       rule in force, removes it and fails with ZELPH_RUNTIME_ERROR without
       running or writing the file, the message beginning with
       "zelph_fact: ". The run or save that follows then executes. Once
       this call claims it into force, a rule written down by
       zelph_mention is checked in the same manner, and if rejected,
       only the claim is undone: the rule stays a mention. */
    ZELPH_EXPORT int32_t zelph_fact(zelph_engine*     engine,
                                    zelph_node        subject,
                                    zelph_node        predicate,
                                    const zelph_node* objects,
                                    size_t            object_count,
                                    zelph_node*       out_fact);

    /* The claim that the fact (subject predicate object...) does NOT hold,
       expressed as `¬(F)` on a standalone line, or using `zelph/refute` in
       Janet: the fact is stored as known to be wrong, it yields no response to
       any query, and attempting to assert it afterwards is refused. A fact
       that the graph claims is refused with ZELPH_RUNTIME_ERROR ("this fact is
       known to be true"); a statement that a rule merely recorded as its
       pattern may be refuted and stays a pattern; a fact generated by the
       call is written as a mention, as zelph_mention writes one, ensuring it
       does not answer any query after the marking is removed. Attempting to
       refute a fact already refuted has no further effect. The marking
       (F ~ refuted) is not subject to refutation and is refused with
       ZELPH_RUNTIME_ERROR. Returns the fact’s node. */
    ZELPH_EXPORT int32_t zelph_refute(zelph_engine*     engine,
                                      zelph_node        subject,
                                      zelph_node        predicate,
                                      const zelph_node* objects,
                                      size_t            object_count,
                                      zelph_node*       out_fact);

    /* Write the fact (subject predicate object...) without claiming it, and
       return its node: a mention, as zelph/mention writes in Janet. A newly
       introduced fact is marked as written down, not asserted, meaning no query
       or rule condition takes it as data until a claim of the identical
       statement (zelph_fact, a firing, a typed statement) makes it data; a fact
       that was present earlier keeps its status. A rule written in this way,
       a (condition => consequence) fact, constitutes a mention too: it is not
       in force until a claim of the identical rule (zelph_fact, a typed rule)
       puts it in force. A minimum of one object is required. */
    ZELPH_EXPORT int32_t zelph_mention(zelph_engine*     engine,
                                       zelph_node        subject,
                                       zelph_node        predicate,
                                       const zelph_node* objects,
                                       size_t            object_count,
                                       zelph_node*       out_fact);

    /* The parts of a fact node: its subject, its predicate and its objects –
       the inverse of zelph_fact. A statement is a node, so a caller that
       stored one, or received one from a query, can read it back rather than
       having to remember what it built.

       out_subject and out_predicate can be null when only the objects are
       desired. No output is generated unless the object buffer is
       sufficiently large, as throughout this ABI. A node that is not a fact
       answers ZELPH_INVALID_ARGUMENT. */
    ZELPH_EXPORT int32_t zelph_fact_parts(zelph_engine* engine,
                                          zelph_node    fact,
                                          zelph_node*   out_subject,
                                          zelph_node*   out_predicate,
                                          zelph_node*   out_objects,
                                          size_t*       count);

    /* Build a cons list from nodes. The first element becomes the outermost
       cons cell. An empty list is the nil node, as it is in Janet. */
    ZELPH_EXPORT int32_t zelph_list(zelph_engine* engine, const zelph_node* elements, size_t count, zelph_node* out_node);

    /* The elements of a cons list, in order - the inverse of zelph_list. The
       nil node is a list of no elements. A node that is neither nil nor a cons
       cell is not a list and answers ZELPH_INVALID_ARGUMENT, as does a chain
       that ends in something other than nil: half a structure is not an
       answer. */
    ZELPH_EXPORT int32_t zelph_list_elements(zelph_engine* engine, zelph_node list, zelph_node* out_nodes, size_t* count);

    /* The name of a node, or null in *out_name when it has none. `lang` may
       be null for the current language; the lookup falls back to another
       language, as zelph/name does. Free the result with zelph_string_free. */
    ZELPH_EXPORT int32_t zelph_name(zelph_engine* engine, zelph_node node, const char* lang, char** out_name);

    /* Every subject connected to `target` through `predicate`, i.e. the
       subjects of the facts (X predicate target). Directional: a fact
       (target predicate X) does not contribute. */
    ZELPH_EXPORT int32_t zelph_sources(zelph_engine* engine,
                                       zelph_node    predicate,
                                       zelph_node    target,
                                       zelph_node*   out_nodes,
                                       size_t*       count);

    /* Load a previously saved network (.bin) or bring in a data dump,
       exactly as the .load command does -- complete with format detection
       and the accompanying validations. A stored network supersedes the
       graph: the variables zelph_variable remembered by name are erased
       along with it, and the handle of every network compiled prior becomes
       invalid afterwards. The networks remain intact until the engine is
       destroyed, ensuring that a thread still evaluating one finishes safely;
       a session that again and again loads and compiles retains every network
       it has ever compiled. A dump is incorporated into the graph, or read
       from its .bin cache if the graph is vacant, thereby substituting the
       graph in the identical manner. A node the caller retained through the
       load names whatever carries the same identifier afterwards, or
       nothing. */
    ZELPH_EXPORT int32_t zelph_load(zelph_engine* engine, const char* path);

    /* Save the graph, exactly as the .save command does. The path must end
       in .bin. A => fact written by zelph_fact undergoes verification first,
       as before a run (see zelph_fact). The value nodes (zelph_literal) are
       saved with their lexical forms, datatypes and tags, and a load of the
       file gives each the id it had. A graph that holds a value node without
       its text, or a statement that names one, is not saved: the call fails
       before it touches a file at `path`. */
    ZELPH_EXPORT int32_t zelph_save(zelph_engine* engine, const char* path);

    /* ------------------------------------------------------------ reasoning */
    /*
     * The graph is not only a store: rules over it are the reason zelph
     * exists, and this is the surface a program needs to use them. All
     * components here, aside from zelph_exists and zelph_targets, which serve
     * solely to read, are restricted to the main thread and are rejected when
     * invoked from any other thread (refer to Threading above).
     */

    /* A variable, for use inside a rule or a query pattern.
     *
     * Variables are remembered by name for as long as the engine lives, so
     * asking twice for "A" yields the same node - which is what makes a
     * pattern built in one call queryable in another. zelph_clear_variables
     * forgets them, so a later pattern can reuse the names for fresh ones. */
    ZELPH_EXPORT int32_t zelph_variable(zelph_engine* engine, const char* name, zelph_node* out_node);
    ZELPH_EXPORT int32_t zelph_clear_variables(zelph_engine* engine);

    /* A SET CONSTANT: identified by its members, so the same elements always
       yield the same node and membership cannot be extended. This is what a
       conjunction of conditions is built from. */
    ZELPH_EXPORT int32_t zelph_set(zelph_engine* engine, const zelph_node* elements, size_t count, zelph_node* out_node);

    /* A COLLECTION: a container with its own identity, so two calls with the
       same elements yield two different nodes. */
    ZELPH_EXPORT int32_t zelph_collection(zelph_engine* engine, const zelph_node* elements, size_t count, zelph_node* out_node);

    /* The negated condition over a fact pattern, specifically negation as
       failure: the fact ((pattern) ~ negation), returned in out_node, which
       a rule takes as its condition instead of the pattern. Evaluated
       against the SATURATED positive fact base, never against in-flight
       state - that is zelph's stratification rule and it is what makes "no
       defender remains" expressible. */
    ZELPH_EXPORT int32_t zelph_negate(zelph_engine* engine, zelph_node pattern, zelph_node* out_node);

    /* Was this fact CLAIMED -- asserted or derived? Creates nothing.

       The question the engine's own rules answer, so the answer is theirs: a
       fact carrying further objects satisfies this one (asking about "a p b"
       says yes while the graph holds "a p b c", because that is what a rule
       with exactly that condition fires on), and a fact the graph holds
       without anyone claiming it -- a rule's own pattern, a refutation, both
       of which arrive with a loaded network -- says no. So does the engine's
       own bookkeeping, which remains invisible to any rule condition: the
       mark of a rule's pattern and the record of a contradiction. A
       statement within the arguments is interpreted identically, at every
       level: the node of "a p c" as the subject says yes when the graph
       holds "(a p b c) bad k", and a claimed wider fact says yes even in
       cases where the narrower statement exists solely as a rule’s pattern.
       The Janet binding zelph/exists answers the same, in the same words. */
    ZELPH_EXPORT int32_t zelph_exists(zelph_engine*     engine,
                                      zelph_node        subject,
                                      zelph_node        predicate,
                                      const zelph_node* objects,
                                      size_t            object_count,
                                      int32_t*          out_exists);

    /* Every object connected from `subject` through `predicate`, i.e. the
       objects of the facts (subject predicate X). The mirror of
       zelph_sources. */
    ZELPH_EXPORT int32_t zelph_targets(zelph_engine* engine,
                                       zelph_node    subject,
                                       zelph_node    predicate,
                                       zelph_node*   out_nodes,
                                       size_t*       count);

    /* An inference rule: when every condition holds, deduce every
       consequence. Returns the condition set. The consequences correspond to
       the objects of one => fact, as `(A) => (B) (C)` is written, meaning
       the rule fires once per binding and a fresh variable shared by two
       consequences constitutes a single node. A condition or consequence
       that is not a node leaves nothing written. A ground condition that is
       to stay a pattern – above all, the marking (F ~ refuted) of a
       refutation the rule reads, which zelph_fact rejects – is built with
       zelph_mention, and the rule fires once zelph_refute claims the
       refutation. A consequence that writes a fact whose predicate is a
       variable that no condition binds is refused with ZELPH_RUNTIME_ERROR
       before any writing takes place, just as every rule builder refuses it:
       a firing would lack a predicate to write. */
    ZELPH_EXPORT int32_t zelph_rule(zelph_engine*     engine,
                                    const zelph_node* conditions,
                                    size_t            condition_count,
                                    const zelph_node* consequences,
                                    size_t            consequence_count,
                                    zelph_node*       out_condition_set);

    /* Forward chaining. Facts and rules only take effect once the engine has
       run.
     *   run       - to a fixed point
     *   run_once  - a single pass
     *   run_delta - seeded by what was created since the previous run, meaning
     *               that for rules able to be seeded, the cost follows the
     *               addition instead of the graph. This distinction determines
     *               whether reasoning can occur within a loop. A rule that
     *               cannot be seeded still undergoes evaluation on the facts
     *               satisfying its conditions, and likewise, in the scenarios
     *               outlined by `.help .run-delta`, a newly introduced rule, a
     *               rule featuring a path condition, and a rule with a negated
     *               condition also take a pass over the matching facts. */
    ZELPH_EXPORT int32_t zelph_run(zelph_engine* engine);
    ZELPH_EXPORT int32_t zelph_run_once(zelph_engine* engine);
    ZELPH_EXPORT int32_t zelph_run_delta(zelph_engine* engine);

    /* Whether the unification engine may spread a relation's candidates over
       worker threads. On by default, and the REPL has toggled it with
       `.parallel` since long before this header existed - a C caller could
       not reach it at all.

       It is a throughput/latency trade, not a correctness one: the derived
       facts are the same either way. A relation containing fewer than 4096
       facts is scanned on the calling thread in any case, so a caller
       reasoning about many small fact bases in a loop - which is what
       `run_delta` and clusters are for - starts no worker thread and has no
       reason to switch it off.

       `enabled` is 0 or 1; `out_previous` may be null. */
    ZELPH_EXPORT int32_t zelph_set_parallel(zelph_engine* engine, int32_t enabled, int32_t* out_previous);

    /* The number of threads that the engine's parallel work may use: the
       scan of a relation that is spread over worker threads, the build of
       the index behind a path condition, and the reading half of a bulk
       removal. The REPL sets this value using `.threads`.

       `threads` is a value ranging from 1 to 1024, or 0 to denote the count
       of the process: the figure named by the environment variable
       ZELPH_THREADS, otherwise the CPUs on which the process is permitted to
       execute (its affinity mask), limited by the CPUs granted by its cgroup
       quota, and no less than 1. `out_previous` can be null and receives
       what the engine was previously supplied with, 0 when it relied on the
       count of the process, so that a caller may restore it.

       zelph_set_parallel grants the permission to work in parallel at all:
       as long as it is disabled, a single thread handles all tasks,
       regardless of the count. Worker threads start with the initial segment
       of work spread over them, and a relation containing fewer than 4096
       facts is scanned on the calling thread, irrespective of the count.

       zelph_threads reports the count in use: the one given, or the count
       of the process. */
    ZELPH_EXPORT int32_t zelph_set_threads(zelph_engine* engine, int32_t threads, int32_t* out_previous);
    ZELPH_EXPORT int32_t zelph_threads(zelph_engine* engine, int32_t* out_threads);

    /* Answer a query pattern - a fact containing variables.
     *
     * The bindings come back FLAT: `pairs` holds `2 * n` node ids per row,
     * alternating variable and bound value, and `row_sizes[i]` says how many
     * PAIRS row i contributed. Both counts are in/out as everywhere else, so
     * a call with capacity 0 asks for the sizes.
     *
     * The variable is reported as the NODE the caller created, not as a name,
     * so no string crosses the boundary and no lookup is needed to read the
     * answer. */
    ZELPH_EXPORT int32_t zelph_query(zelph_engine* engine,
                                     zelph_node    pattern,
                                     zelph_node*   pairs,
                                     size_t*       pair_count,
                                     size_t*       row_sizes,
                                     size_t*       row_count);

    /* Activate a named cluster, or deactivate tracking with a null name.
     *
     * When a cluster is active, any nodes CREATED are logged within it,
     * which is why removing the cluster is a rollback -- and this
     * transforms a graph that otherwise only grows into a workspace.
     *
     * A name beginning with "__" is refused with ZELPH_INVALID_ARGUMENT
     * because the engine's internal scratch clusters are named in this
     * manner. */
    ZELPH_EXPORT int32_t zelph_cluster(zelph_engine* engine, const char* name);

    /* The active cluster's name, or null in *out_name for the default. Free
       with zelph_string_free. */
    ZELPH_EXPORT int32_t zelph_cluster_active(zelph_engine* engine, char** out_name);

    /* Remove every node the cluster recorded, with its edges and names, and
       report how many went. Nodes that already existed when the cluster was
       activated were never recorded, so a drop cannot reach them. */
    ZELPH_EXPORT int32_t zelph_cluster_drop(zelph_engine* engine, const char* name, int64_t* out_removed);

    /* How many nodes a cluster holds, or -1 when there is no such cluster. */
    ZELPH_EXPORT int32_t zelph_cluster_count(zelph_engine* engine, const char* name, int64_t* out_count);

    /* -------------------------------------------------------------- networks */

    /* Compile a feed-forward view of the sub-graph spanned by the given
       layer nodes, input first, output last. At least two layers.
       `activation` is one of the zelph_activation values and applies to the
       hidden layers; the output layer is always linear. */
    ZELPH_EXPORT int32_t zelph_nn_compile(zelph_engine*     engine,
                                          const zelph_node* layers,
                                          size_t            layer_count,
                                          int32_t           activation,
                                          zelph_net*        out_handle);

    /* Fully connect two layers with raw synapses, weights drawn uniformly
       from [-scale, scale]. Existing synapses keep their weights, so the
       call is idempotent and trained weights survive re-wiring.
       `out_created` may be null. */
    ZELPH_EXPORT int32_t zelph_nn_connect_layers(zelph_engine* engine,
                                                 zelph_node    from_layer,
                                                 zelph_node    to_layer,
                                                 double        scale,
                                                 uint64_t      seed,
                                                 int64_t*      out_created);

    /* Forward pass with node-addressed multi-hot input, i.e. the input is
       the list of neurons that are active. `activations` may be null, which
       means every listed input is 1.0. Results are sorted by descending
       score, ties by ascending node. `top_k` < 0 returns the whole output
       layer. `out_scores` may be null if only the nodes are wanted.

       Safe to call concurrently with itself and with training. */
    ZELPH_EXPORT int32_t zelph_nn_eval_nodes(zelph_engine*     engine,
                                             zelph_net         handle,
                                             const zelph_node* input_nodes,
                                             const double*     input_activations,
                                             size_t            input_count,
                                             int32_t           top_k,
                                             zelph_node*       out_nodes,
                                             double*           out_scores,
                                             size_t*           count);

    /* The neurons in a single layer of a compiled network, arranged by
       slot: the node at position i is the neuron referred to by the
       slot-addressed calls listed below for slot i. Layer 0 serves as the
       input layer. Adheres to the in/out count convention: query with
       capacity 0 to determine the size. The Janet binding of the same thing
       is zelph/nn-nodes. */
    ZELPH_EXPORT int32_t zelph_nn_layer_nodes(zelph_engine* engine,
                                              zelph_net     handle,
                                              size_t        layer,
                                              zelph_node*   out_nodes,
                                              size_t*       count);

    /* The identical two invocations with the active input neurons
       identified by their SLOT in the input layer rather than by their node.

       A node must be retrieved from a hash map on each invocation and a slot
       does not, and in a compact network, that lookup constitutes the most
       significant operation during an evaluation: 0.17 of 0.43 microseconds
       for 34 active inputs of 780. A caller that evaluates the same layer
       millions of times resolves its features to slots once, at the time of
       network compilation, and passes slots thereafter. zelph_nn_layer_nodes
       reports a layer's neurons in slot order, which is the structure such a
       caller constructs its table from.

       Everything else conforms to the node-addressed pair: a null activation
       array implies every listed neuron is 1.0, the sequence of the input is
       irrelevant, and a repeated slot retains its final activation. A slot
       beyond the input layer is an error instead of a read past the
       weights. */
    ZELPH_EXPORT int32_t zelph_nn_eval_slots(zelph_engine* engine,
                                             zelph_net     handle,
                                             const size_t* input_slots,
                                             const double* input_activations,
                                             size_t        input_count,
                                             int32_t       top_k,
                                             zelph_node*   out_nodes,
                                             double*       out_scores,
                                             size_t*       count);

    ZELPH_EXPORT int32_t zelph_nn_train_slots(zelph_engine*     engine,
                                              zelph_net         handle,
                                              const size_t*     input_slots,
                                              const double*     input_activations,
                                              size_t            input_count,
                                              const zelph_node* target_nodes,
                                              const double*     target_activations,
                                              size_t            target_count,
                                              double            learning_rate,
                                              double*           out_loss);

    /* One SGD step on a single node-addressed sample. Returns the loss
       BEFORE the update in `out_loss`, which may be null. */
    ZELPH_EXPORT int32_t zelph_nn_train_nodes(zelph_engine*     engine,
                                              zelph_net         handle,
                                              const zelph_node* input_nodes,
                                              const double*     input_activations,
                                              size_t            input_count,
                                              const zelph_node* target_nodes,
                                              const double*     target_activations,
                                              size_t            target_count,
                                              double            learning_rate,
                                              double*           out_loss);

    /* --- The first layer, kept between calls ---

       An accumulator is the input layer's pre-activation vector, retained by
       the caller and shifted by the difference between one active input set
       and the next rather than being reconstructed from all of them. Where
       consecutive queries share most of their active inputs - a search over
       states that change by a few features per move, a fixed context scored
       against many candidates - that transforms the cost of the first layer
       from O(active) into O(changed), and what remains is the layers behind
       it.

       The buffer is zelph_nn_accumulator_size doubles and belongs to the
       caller, so it incurs no allocation, no handle and no lock to copy: a
       search retains one per ply and duplicates the parent's on the way down.

       Two points to note. An accumulator holds value only in relation to the
       weights it was constructed from, thus a training iteration nullifies
       each of them. And zelph_nn_accumulator_update is NOT bit-identical to
       zelph_nn_accumulator_set over the same active set: adding and
       subtracting rows diverge in rounding behaviour from summing them once,
       and this discrepancy grows across a sequence of updates. Set afresh
       when that matters; with weights and activations that combine exactly,
       the two match to the bit. */
    ZELPH_EXPORT int32_t zelph_nn_accumulator_size(zelph_engine* engine, zelph_net handle, size_t* out_size);

    /* The initial layer from scratch. A set followed by an eval is
       zelph_nn_eval_slots to the bit. */
    ZELPH_EXPORT int32_t zelph_nn_accumulator_set(zelph_engine* engine,
                                                  zelph_net     handle,
                                                  const size_t* slots,
                                                  const double* activations,
                                                  size_t        count,
                                                  double*       accumulator,
                                                  size_t        accumulator_size);

    /* The same vector shifted instead of being reconstructed: the removed
       rows are subtracted before the added ones are added. Either list may be
       empty. */
    ZELPH_EXPORT int32_t zelph_nn_accumulator_update(zelph_engine* engine,
                                                     zelph_net     handle,
                                                     const size_t* added,
                                                     const double* added_activations,
                                                     size_t        added_count,
                                                     const size_t* removed,
                                                     const double* removed_activations,
                                                     size_t        removed_count,
                                                     double*       accumulator,
                                                     size_t        accumulator_size);

    /* The layers behind the first, from an accumulator. Sorted and limited by
       top_k exactly as zelph_nn_eval_nodes is. */
    ZELPH_EXPORT int32_t zelph_nn_accumulator_eval(zelph_engine* engine,
                                                   zelph_net     handle,
                                                   const double* accumulator,
                                                   size_t        accumulator_size,
                                                   int32_t       top_k,
                                                   zelph_node*   out_nodes,
                                                   double*       out_scores,
                                                   size_t*       count);

    /* Write the compiled net's weights back into the graph's edge-weight
       store, which is what zelph_save then persists. */
    ZELPH_EXPORT int32_t zelph_nn_write_back(zelph_engine* engine, zelph_net handle);

    /* The shape of a snapshot: one element count per weight matrix, in the
       order zelph_nn_snapshot writes them. Their sum is the length
       zelph_nn_snapshot needs. */
    ZELPH_EXPORT int32_t zelph_nn_snapshot_shape(zelph_engine* engine, zelph_net handle, size_t* out_sizes, size_t* count);

    /* Copy the weights out, matrices concatenated in layer order. One matrix
       is row-major by post-synaptic unit: the weight from input i to unit j
       of the layer behind it is at j * n_pre + i, where n_pre is the number
       of neurons in the layer in front. */
    ZELPH_EXPORT int32_t zelph_nn_snapshot(zelph_engine* engine, zelph_net handle, double* out_weights, size_t* count);

    /* Put a snapshot back. `sizes` describes how `weights` splits into
       matrices and must match the compiled net's shape. */
    ZELPH_EXPORT int32_t zelph_nn_restore(zelph_engine* engine,
                                          zelph_net     handle,
                                          const double* weights,
                                          size_t        weight_count,
                                          const size_t* sizes,
                                          size_t        size_count);

#ifdef __cplusplus
}
#endif

#endif /* ZELPH_C_H */
