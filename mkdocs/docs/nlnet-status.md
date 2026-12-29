# NLnet Project Status

zelph receives financial support from NLnet via the NGI0 Commons Fund, under project identifier 2026-04-5a4, titled "Auditable Reasoning over Linked Open Data" ([NLnet project page](https://nlnet.nl/project/Zelph/)). This page adheres to the project plan agreed with NLnet: a framework comprising six main tasks with 36 subtasks in total. For every subtask, it specifies whether activity related to it is open, in progress, or done, and provides the corresponding evidence.

A subtask counts as done once its outcome has been made publicly available and can be used by anyone, effectively meaning that a release contains it. Each such release is announced below.

## Updates

Updates are shared here no less than once every two months, and with each release that completes subtasks. Detailed descriptions of every release can be found in the [release notes on GitHub](https://github.com/acrion/zelph/releases).

- **29 September 2026** · The status page has been published. No subtask is complete yet. Work on proof reconstruction since 8 August 2026 is documented under task 2.
- **13 November 2026** · No subtask has reached completion. The rule engine has been prepared for the specification of the RDF term mapping (1a); the commits are listed under task 1.
- **29 December 2026** · No subtask has reached completion. The specification of the RDF term mapping has been written (1a). Blank nodes (1d), IRI nodes, and literals as value nodes (1e) are implemented on the branch `rdf` to the extent that they do not depend on a reader of an RDF syntax; the commits are listed under task 1 and noted at these subtasks.

## Tasks and Subtasks

From the project plan:

> Every task has one published result that a stranger can find, read and use; nothing counts as done until that result exists. The order is free: no task depends on another being finished first, except where the description says so.

### 1. RDF and JSON-LD import

The rule engine and its documentation have been prepared for the specification of 1a: a condition whose terms are all bound is probed instead of searched for, numeric comparisons are conditions the engine answers itself, and a set of conditions nested within another is read as a single flat set, even when a set holds itself. Memory handling and the loading of large networks have also been prepared: both directions of a node are held within a single node map, a load reserves that map from a chunk directory carried by every saved network, the stores that accelerate matching remain armed across loads, imports, and merges, and the worker pool takes its size from the processors available to the process and merges its results in a fixed order. None of this constitutes the specification; the work is documented because the specification relies upon it.

| Date | Commit | Change |
|---|---|---|
| 2026-11-05 | [`762d5c3`](https://github.com/acrion/zelph/commit/762d5c39ee82e893174989b89cc5e6868356c03b) | Probe fully bound conditions and record wider statements per predicate |
| 2026-11-06 | [`a6face7`](https://github.com/acrion/zelph/commit/a6face71a25e24ff6ee35863b14b03cc1eb3c3b5) | Add numeric comparison conditions that the engine answers |
| 2026-11-09 | [`671df0f`](https://github.com/acrion/zelph/commit/671df0f365a81b46272016f8fdc6e2c7571a38fe) | Flatten nested condition sets and seed the rules that hold them |
| 2026-11-09 | [`0089ce8`](https://github.com/acrion/zelph/commit/0089ce8812f060a36ef67c496a69c40e42a7460a) | Treat the membership of a nested set with variables as a pattern |
| 2026-11-09 | [`23a766f`](https://github.com/acrion/zelph/commit/23a766fe3abb9c6bf9a08c6791b1943cb5423f17) | Remove retrospectives from the docs and correct two stale details |
| 2026-11-12 | [`c17686a`](https://github.com/acrion/zelph/commit/c17686a48b2a6e5ebde7f7fc99a4e558abc3bee6) | Conclude each walk over a set of conditions that holds itself |
| 2026-11-13 | [`cb94bd4`](https://github.com/acrion/zelph/commit/cb94bd43590774a9ac47dcd2acc700950f9e2e16) | Compare the containers within a rule’s terms as the reasoner reads them |
| 2026-11-16 | [`1c846b0`](https://github.com/acrion/zelph/commit/1c846b011e9916ecbf29740a56d2720baebf1e5e) | Read containers via a single function within the reasoner and the identity |
| 2026-11-16 | [`11b5bc2`](https://github.com/acrion/zelph/commit/11b5bc279b235d376e5cb5d1145876d29c392632) | Read a set under a variable predicate as the conditions of a rule |
| 2026-11-17 | [`f91692d`](https://github.com/acrion/zelph/commit/f91692d0f2c7c6b4dca8676ded53b8ffe20f9c57) | Hold both directions for every node within a single node map |
| 2026-11-17 | [`a737015`](https://github.com/acrion/zelph/commit/a737015bf990e0433091557cb4c8250cbbfcc4a6) | Reserve the node map at load time and add a load factor for large maps |
| 2026-11-17 | [`a15573c`](https://github.com/acrion/zelph/commit/a15573c323b93ee79664946891c2fdbb24574aad) | Prune no fact that holds an object the pattern fails to name |
| 2026-11-18 | [`6ac4c7a`](https://github.com/acrion/zelph/commit/6ac4c7a8520fd206d05b9b0a0427e5cfabd76fea) | Only reserve the node map from a chunk directory that fits the file |
| 2026-11-18 | [`1ed8345`](https://github.com/acrion/zelph/commit/1ed83451467d179405dbcc48d51a988a355da0a4) | Seek the descriptor through which a manifest load reads a chunk |
| 2026-11-18 | [`19f68bf`](https://github.com/acrion/zelph/commit/19f68bf5d0f0069b6b03cd0fe44173c78d76b8ec) | Set the load factor of the node map via Janet and via the command line |
| 2026-11-19 | [`0209f44`](https://github.com/acrion/zelph/commit/0209f44c7239d12470de237dbb4c8e32aa5ffe3f) | Name the chunk that a load via a manifest failed to read |
| 2026-11-20 | [`aa7c569`](https://github.com/acrion/zelph/commit/aa7c5694ac51a14b536450f433b61fb9378cb7c3) | Make a setting line a default of the process using --default |
| 2026-11-20 | [`4ee736e`](https://github.com/acrion/zelph/commit/4ee736e7a4af196b07079a7f7017c07e72620a9a) | Name the copy that a manifest load read, refuse a save into an unread pipe |
| 2026-11-22 | [`7a6fe51`](https://github.com/acrion/zelph/commit/7a6fe51beaa0090a86a0972c50217eae657dc268) | Keep the fact-path stores armed through loads, imports and merges |
| 2026-11-22 | [`cdddac8`](https://github.com/acrion/zelph/commit/cdddac8b5a31abf8a4c4727b62e9954fe0b4f6fb) | Skip the variable store lookup for closure edges connecting plain atoms |
| 2026-11-22 | [`a19abd7`](https://github.com/acrion/zelph/commit/a19abd7c6f68292e7a7e3bca811a88c1ae4d4d52) | Size the worker pool by the affinity mask, merge its results in order |
| 2026-11-22 | [`0124979`](https://github.com/acrion/zelph/commit/0124979f1c69de94e329cd9394137333dbc2a185) | Print each progress step of a prune once for any thread count |

The specification itself and the commits that have since implemented, tested, or corrected parts of it on the branch `rdf` are listed below; those that build the outcome of a subtask are also noted at the corresponding subtask.

| Date | Commit | Change |
|---|---|---|
| 2026-11-23 | [`b7c3984`](https://github.com/acrion/zelph/commit/b7c3984c4e764eefcd7bbd67b972b19b45baa754) | Specify the RDF term mapping and correct the claims regarding number items |
| 2026-11-24 | [`d5100b9`](https://github.com/acrion/zelph/commit/d5100b951935d6fc549c77570b2576cbeb694de6) | Pin the sequential Jacobian’s invariants and tie the page to the guard |
| 2026-11-24 | [`d41f7a1`](https://github.com/acrion/zelph/commit/d41f7a160f6079f1140d313e5c674854f723cdfc) | Refuse a triple whose predicate is its object on the bulk path as well |
| 2026-11-26 | [`2b16822`](https://github.com/acrion/zelph/commit/2b16822ed184906aad3c64d306e77d8ae90ac4f6) | Add blank nodes as a class of atoms with ids derived from BLAKE2b |
| 2026-11-30 | [`0eb9fa0`](https://github.com/acrion/zelph/commit/0eb9fa0a79612edfeec3df8775f5d77b06835feb) | Make the file IRI test independent of the drive on which the tests run |
| 2026-12-09 | [`33da0bc`](https://github.com/acrion/zelph/commit/33da0bc2ec5ddb43410d3847aae907277147d9e5) | Add IRI nodes with the namespace table, prefixes, and the IRI language |
| 2026-12-09 | [`9a37ec8`](https://github.com/acrion/zelph/commit/9a37ec84194a711eefd0034c963a16886d77a04d) | Automatically import rdf at the first IRI of a network |
| 2026-12-09 | [`4affd3b`](https://github.com/acrion/zelph/commit/4affd3b0a642cfedd35db9d89292ac72eda417b0) | Bound the criterion’s instructions outside the allocator and its calls |
| 2026-12-10 | [`f847847`](https://github.com/acrion/zelph/commit/f847847e37173c63ea1d2890f97ca1764694c4a2) | Add value nodes for RDF literals, found by content in a value store |
| 2026-12-29 | [`69a0252`](https://github.com/acrion/zelph/commit/69a02522bbaec539da0f6dda1f23a56c95270067) | Keep the adjacency of value nodes in a dense array |

- **1a** (in progress): A specification of the mapping between RDF terms and zelph nodes, published as a documentation page: IRIs, blank nodes, plain literals, language-tagged literals and datatype IRIs, with the round-trip properties each one has and the ones it does not. The specification has been written: [`b7c3984`](https://github.com/acrion/zelph/commit/b7c3984c4e764eefcd7bbd67b972b19b45baa754) adds it on the branch `rdf`, as the pages located under [`mkdocs/docs/rdf-spec/`](https://github.com/acrion/zelph/tree/b7c3984c4e764eefcd7bbd67b972b19b45baa754/mkdocs/docs/rdf-spec). It is published as a documentation page alongside the release that contains it, and only at that point does 1a count as done.
- **1b** (open): A streaming N-Triples and N-Quads reader, reading gzip and zstd input directly, with the memory behaviour of the existing Wikidata importer: constant memory over an input of arbitrary size.
- **1c** (open): A Turtle reader: prefixes, base resolution, collections, nested blank node syntax, and the abbreviations Turtle allows for predicates and objects.
- **1d** (in progress): Blank nodes as a first-class anonymous node pool, scoped per document, with deterministic identifiers so that importing the same file twice produces the same graph. Blank nodes are implemented as a distinct class of nodes: [`2b16822`](https://github.com/acrion/zelph/commit/2b16822ed184906aad3c64d306e77d8ae90ac4f6) adds them on the branch `rdf`, with identifiers derived from the document’s identity and the label, the two forms in which a script writes them, and the functions for Janet, C and Rust. What depends on a reader of an RDF syntax, such as the identity of an imported document and the numbering of its anonymous nodes, follows with the readers of 1b, 1c and 1f, and only once a release contains all of it does 1d count as done.
- **1e** (in progress): Literals as terms rather than as names: language tags and datatype IRIs preserved and queryable, and an IRI distinguishable from a string that happens to look like one. IRIs and literals are implemented as nodes on the branch `rdf`: [`33da0bc`](https://github.com/acrion/zelph/commit/33da0bc2ec5ddb43410d3847aae907277147d9e5) adds IRI nodes, whose names live in a naming language of their own, together with the namespace table and prefixes; [`9a37ec8`](https://github.com/acrion/zelph/commit/9a37ec84194a711eefd0034c963a16886d77a04d) imports the module `rdf` before the first IRI of a network; [`f847847`](https://github.com/acrion/zelph/commit/f847847e37173c63ea1d2890f97ca1764694c4a2) adds value nodes for literals, a kind of node whose identity is determined by the datatype, the lexical form, and the language tag; and [`69a0252`](https://github.com/acrion/zelph/commit/69a02522bbaec539da0f6dda1f23a56c95270067) keeps the adjacency of value nodes in a dense array. An IRI and a string spelled like it are therefore different nodes. A literal has neither a notation in a script nor a section in a saved network yet, and the conditions through which a rule or a query reads its language tag and its datatype are specified but not built; these follow, and only once a release contains all of it does 1e count as done.
- **1f** (open): A JSON-LD reader with context resolution, expansion and graph construction. This includes the general JSON reader the engine currently does not have.
- **1g** (open): A conformance report over the W3C RDF test suites, generated by continuous integration and published as a page that states which cases pass, which fail and which are outside the profile.

### 2. Proof export as Linked Data

Since 8 August 2026, the proof reconstruction behind `.explain` has been extended and corrected. None of this currently generates the outcomes specified by the subtasks below, thus they remain open; the effort is documented because the subtasks build on it.

| Date | Commit | Change |
|---|---|---|
| 2026-08-08 | [`56dae24`](https://github.com/acrion/zelph/commit/56dae24f5f1b3fd549d89d508d7f3ba19a54ea69) | Reconstruct a derivation whose premise was walked |
| 2026-08-12 | [`60b436d`](https://github.com/acrion/zelph/commit/60b436d400d2b320d2c19bb4f844218a7462bd87) | Say that a proof cannot cross a neural premise |
| 2026-08-27 | [`cdd868d`](https://github.com/acrion/zelph/commit/cdd868de42db8f966012b8e405772b68c4aa421c) | Record a contradiction in the graph, so it is reported once |
| 2026-08-28 | [`e28b1fd`](https://github.com/acrion/zelph/commit/e28b1fdae821fde6ab333cc32c97f8eada56d621) | Say how many contradictions a run met but did not announce |
| 2026-08-28 | [`31fc99d`](https://github.com/acrion/zelph/commit/31fc99d93449e790859458ccf7264f2926f8b385) | Mark a proof tree that is one of several justifications |
| 2026-08-28 | [`cc89af2`](https://github.com/acrion/zelph/commit/cc89af27f16a2583cce8017ce31c53b06ff91601) | State what the derivation export writes, and withdraw an unmeasured timing |
| 2026-08-31 | [`2123c45`](https://github.com/acrion/zelph/commit/2123c45ce1e9029384952282b58163d9c1d98d90) | Correct counts, refusals and explanations that were not true |
| 2026-08-31 | [`78906d0`](https://github.com/acrion/zelph/commit/78906d06672c520bc4e8caf7f4fe9893699d4784) | updated documentation and help, fixed ambiguous explain output, minor fix in sparql.zph |
| 2026-09-01 | [`0213ad0`](https://github.com/acrion/zelph/commit/0213ad0f4f31dff2ef49faaa7827e4c0974343f2) | Split the engines by subject, and name what a statement lacks |
| 2026-09-01 | [`4b37cc5`](https://github.com/acrion/zelph/commit/4b37cc535726e23d61f20567bd6d2fc7fcabb2af) | moved #include directives to fix windows and macos build; workaround for windows’s io.h clash |
| 2026-09-01 | [`1f38e1e`](https://github.com/acrion/zelph/commit/1f38e1e3a66f932de929f333fac90b37b1444016) | fixed formatting |
| 2026-09-02 | [`e689af6`](https://github.com/acrion/zelph/commit/e689af6ba42d7d585ab24072f5f2c0ac9d1e3e17) | Rework the documentation entry points and structure |
| 2026-09-04 | [`8ea77f7`](https://github.com/acrion/zelph/commit/8ea77f76f0d7eb053b8a32df1f7d697f41628168) | Pin the instruction set floor and the install-time test selection |
| 2026-09-05 | [`ac7f7ca`](https://github.com/acrion/zelph/commit/ac7f7ca98971f195e5103b68d5014b45f90f326d) | Run a command-line script as a session, and report what went wrong |
| 2026-10-10 | [`c9144a3`](https://github.com/acrion/zelph/commit/c9144a32f5642c0c003782b55162948b6a73f9a9) | Prepare 1.0.2: negation levels, recipe ids, sound simplifier, tabled .explain |
| 2026-10-11 | [`7e15931`](https://github.com/acrion/zelph/commit/7e15931e0d9b59a89a32601a6a940a45a07db842) | Prepare 1.1.0: nested claims, writes on the main thread, sound matching |
| 2026-10-12 | [`91fd444`](https://github.com/acrion/zelph/commit/91fd4445fb459c566a1c5cfcca0b27988ce2bfdf) | Write Mermaid pages under UTF-8 paths; compute a test’s platform-specific pin |
| 2026-10-12 | [`5cc755a`](https://github.com/acrion/zelph/commit/5cc755a587da94324f2acb56bf8832defe6d8322) | Make a negated condition into a node and a query into a single condition list |
| 2026-10-12 | [`461e2ab`](https://github.com/acrion/zelph/commit/461e2ab5df59f45365212a7982eeb73fbcf7d765) | Key negation levels by pattern, replace the graph upon loading, keep labels |

- **2a** (open): A serialiser for the proof graph, with stable identity per record, so that the steps of a derivation join into the chain they came from instead of having to be matched by rendered text.
- **2b** (open): The rule that fired and the bindings that matched, recorded in the export. The proposal promises both; neither is emitted today.
- **2c** (open): A JSON-LD serialisation with a published, dereferenceable context, and an identifier scheme that gives every node and every derivation an IRI.
- **2d** (open): Shared references: a node table with back-references, so that a proof reusing an intermediate fact names it once instead of repeating every label it carries in every language.
- **2e** (open): Depth-limited and subtree export, so that a proof over a large graph can be published in the part somebody asked for rather than in full.
- **2f** (open): An independent checker that re-verifies an exported proof without linking any zelph code, so that a conclusion can be confirmed by a party who does not trust the tool that produced it.
- **2g** (open): Proof export and proof reconstruction reachable through the C interface and from the embedded scripting layer, so that other programs can ask for them.
- **2h** (open): A published corpus of proofs as Linked Data, drawn from the Wikidata consistency run, with the documentation a consumer needs to read it.

### 3. Constraint rule library

As of 12 October 2026, a negated condition functions as an independent node, with negation levels operating on patterns instead of predicates. Neither mechanism supports negation across a group of conditions, so 3f remains open; the work is documented because 3f builds on it: a negated group must be deferred on these levels.

| Date | Commit | Change |
|---|---|---|
| 2026-10-12 | [`5cc755a`](https://github.com/acrion/zelph/commit/5cc755a587da94324f2acb56bf8832defe6d8322) | Make a negated condition into a node and a query into a single condition list |
| 2026-10-12 | [`461e2ab`](https://github.com/acrion/zelph/commit/461e2ab5df59f45365212a7982eeb73fbcf7d765) | Key negation levels by pattern, replace the graph upon loading, keep labels |

- **3a** (open): A reusable constraint module in the standard library with neutral vocabulary: symmetry, transitivity, inverse properties, domain and range, sub-property and sub-class, disjointness. Importable, documented, and tested through the module rather than through pasted rules.
- **3b** (open): Functional properties and cardinality. Both need counting over a set of matches, which the rule engine does not currently do, so this includes the engine work that makes such a condition expressible.
- **3c** (open): Constraint generators for the Wikidata types that are registered but unimplemented: symmetric, inverse, subject type and value type. The last two rest on the transitive class closure, which is where a whole-graph reasoner says something a per-statement check cannot.
- **3d** (open): Constraints that emit corrections rather than complaints: where an inverse statement is missing, the same rule that reports the asymmetry derives the statement that would fix it, exported as a list of edits.
- **3e** (open): The library run against a second Linked Open Data dataset imported through task 1, with a published report of what it found and what the run cost.
- **3f** (open): Negation over a group of conditions. Several natural constraint formulations need it, and it is refused today; the work is not the search but the stratification, which has to defer a negated group exactly as it defers a negated pattern, including when the group's own conditions are negated.
- **3g** (open): Qualifier-dependent constraint checking, so that a constraint whose parameters live in the statement layer can be read from the graph instead of from a file beside it.

### 4. Proof explorer

- **4a** (open): A data path for the browser build: the serialised network format and its decompression available in WebAssembly, which they are not today.
- **4b** (open): A browser transport for published slices, fetching byte ranges over HTTP in place of the external process the native build uses, with the same cache semantics.
- **4c** (open): The explorer: a proof tree that expands one branch at a time, search over the nodes a proof mentions, and filtering by rule, by predicate and by the status of a step.
- **4d** (open): Verification in the reader's browser: each step re-checked against the evidence shipped with it, so that the page does not ask to be trusted.
- **4e** (open): Addressable proofs: a link that names a derivation and reopens it, so that a finding can be cited in a bug report or a discussion.
- **4f** (open): A name search index published beside a slice, so that a reader can find the entity they care about without downloading the graph.
- **4g** (open): A deployed instance over the published proof corpus, served as static files, with the build that produces it documented so anybody can host their own.
- **4h** (open): Accessibility work on the explorer against the Web Content Accessibility Guidelines, including keyboard navigation of the proof tree and a non-visual reading of a derivation.

### 5. Documentation and integration tests

- **5a** (open): An end-to-end tutorial that starts from a published Linked Open Data file and ends at an inspected proof, runnable by a reader with no prior knowledge of the engine.
- **5b** (open): Integration tests covering the whole pipeline in continuous integration: import, reason, export, verify.
- **5c** (open): Reference documentation for the three formats this project defines: the RDF mapping, the proof export, and the constraint library's vocabulary.
- **5d** (open): Reproducible artefacts: a manifest beside every published file recording the source it was built from and the digest of each part, so that a third party can rebuild what was published and confirm it matches.

### 6. Security and accessibility review follow-up

- **6a** (open): The findings of the security review addressed, with the changes documented.
- **6b** (open): The findings of the accessibility audit addressed, with the conformance statement updated.

## Funding

> This project was funded through the [NGI0 Commons Fund](https://nlnet.nl/commonsfund/), a fund established by [NLnet](https://nlnet.nl) with financial support from the European Commission's [Next Generation Internet](https://ngi.eu) programme, under the aegis of DG Communications Networks, Content and Technology under grant agreement N<sup>o</sup> 101135429. Additional funding is made available by the Swiss State Secretariat for Education, Research and Innovation (SERI).