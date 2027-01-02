# Storage and Programming Interfaces

This page defines the location of the nodes of the mapping: the id classes they take, what a `.bin` stores of them, what a network records about itself, and the functions via which Janet, the C interface, and the Rust layer create and read them. Of this page, the class of blank nodes, the class of value nodes with its counter, the limit of the node counter at 2^58, the functions for blank nodes, for value nodes, for IRIs and for the kind of a node, the value section of a `.bin`, the literal counter and the record of the namespace rows in its header, and how a partial view handles a blank node and a value node are implemented; all other elements are specified but not yet implemented. A sentence about the present engine says "today".

## Id Classes

A node is a 64-bit id, and its four highest bits select a class. Today all sixteen patterns are taken:

| Bits 63..60 | Class | Holds |
|---|---|---|
| `0000` | counter | named nodes, the ten core nodes, and any other node that gets the subsequent value from the node counter |
| `0001` | set pattern | a set pattern created beyond the scope of a rule |
| `0010` | recipe | the term a firing rule builds for a collection of its text |
| `0011` | template | a collection written within a rule, and the collections constructed by a rule-writing rule |
| `0100` to `0111` | hash | facts and set constants: the identifier is derived from a hash of the parts |
| `1000` to `1111` | variable | variables, enumerated in descending order from the highest identifier |

The counter class is the sole one with room: the counter for the full Wikidata network stands near 2^27 (the network contains 119,231,266 names in `wikidata`, [Binary Data Files](../binaries.md)), and the class holds 2^60 ids. Value nodes and blank nodes take two distinct ranges within it:

| Range | Class | Payload |
|---|---|---|
| `0000 1…` (bits 63..59 equal `00001`) | **literal** | a 59-bit sequence number drawn from an independent counter |
| `0000 01…` (bits 63..58 equal `000001`) | **blank** | 58 bits derived from the document and label ([Blank Nodes](blank-nodes.md#ids)) |
| under 2^58 | counter, as today | the node counter, which is refused at 2^58, also where its next value serves as the payload of a set pattern or a template |

The decision emerges from how the engine already handles the classes:

- **Every existing test reads both as atoms.** No test for a hash, a variable, a recipe, or a template applies to them, so no reader of the graph needs to acquire any knowledge to treat a value node or a blank node as the plain atom it is for matching.
- **They stay on the fast path.** The engine skips its bookkeeping for variables in a statement where the subject, predicate, and objects are all ids of the counter class, which holds true for every data triple in a bulk import. A literal or a blank node within a triple maintains this condition.
- **The counters remain separate.** A sequence number for a value node is taken from the literal counter and never from the node counter. A session that creates no literal therefore numbers its nodes exactly as it does today, which is a [requirement](engine.md#a-session-without-rdf-stays-as-it-is) and not a minor detail: the work of a run depends on the numbering.

IRI nodes need no class. They are named nodes belonging to the counter class ([IRIs](iris.md#an-iri-is-a-named-node)).

## What a `.bin` Stores

A `.bin` file comprises a header, a directory listing its chunks, and six sections of chunks: the two sides of the adjacency, the names in both directions, the annotations, and the value section ([Binary Data Files](../binaries.md)). The mapping contributes the last of these and three records in the header. The value section is implemented, and of the records the literal counter and the namespace rows are.

### The Value Section

The value store ([Literals](literals.md#the-value-store)) is saved as a distinct section, following the annotations, and the chunk directory lists it alongside every other section, specifying offset, length, and entry count per chunk.

| Field of a value chunk | Content |
|---|---|
| chunk index | the position of the chunk within its section |
| datatype | the full IRI of the datatype of every value contained in the chunk |
| tags | the language tags present in the chunk; empty unless the datatype is `rdf:langString` |
| nodes | the ids of the value nodes, ordered in ascending sequence |
| tag index | for each node, the index of its associated tag |
| ends | for each node, the endpoint of its text within the text block |
| text | the lexical forms, encoded as bytes, sequentially concatenated |

- A chunk holds values of a single datatype, up to a maximum of one million such values and up to 256 MiB of text.
- The text is stored as bytes with explicit ends, never as text ended by a zero byte, thus allowing a lexical form to include U+0000.
- The facts involving a value node are stored where all facts are, within the adjacency sections.
- The content index is not stored. A load operation reads the value chunks into the store and builds the index from them, using a reserve taken from the directory’s entry counts.

`.stat-file` and `.index-file` list the section; a manifest for partial and remote loading names its chunks under the key `values`, and `.load-partial` retrieves them using `values=`. A save of selected predicates keeps the value nodes that the statements it keeps hold.

All of this is implemented. Every save writes the section: `.save`, `.save-predicates`, `zelph/save`, `zelph_save`, and `Engine::save`. The file of a network without value nodes holds no chunk of it, and `.stat-file` and `.index-file` name the section only for a file that has one. The index gives each of its chunks with the datatype of its values:

```
zelph> %(def population (zelph/literal "1910683" "http://www.w3.org/2001/XMLSchema#integer"))
<zelph/node "1910683"^^xsd:integer>
zelph> %(def motto (zelph/literal "Tor zur Welt" "http://www.w3.org/1999/02/22-rdf-syntax-ns#langString" "de"))
<zelph/node "Tor zur Welt"@de>
zelph> %(def founded (zelph/literal "0808" "http://www.w3.org/2001/XMLSchema#gYear"))
<zelph/node "0808"^^xsd:gYear>
zelph> hamburg population ,population
zelph> hamburg motto ,motto
zelph> hamburg founded ,founded
zelph> .save hamburg.bin
...
zelph> .stat-file hamburg.bin
Serialized File Statistics:
------------------------
File: hamburg.bin
File Size: 1776 bytes
Left Chunks: 1
Right Chunks: 1
Name-of-Node Chunks: 1
Node-of-Name Chunks: 1
Value Chunks: 3
Total Chunks: 7
Chunk Directory: matches the file
------------------------
(declared by the header; use .index-file to verify the chunks)
zelph> .index-file hamburg.bin hamburg-index.json
Wrote byte-offset index to hamburg-index.json
```

```json
  "values": [
    {"chunkIndex":0,"offset":1507,"length":82,"datatype":"http://www.w3.org/2001/XMLSchema#integer"},
    {"chunkIndex":1,"offset":1589,"length":110,"datatype":"http://www.w3.org/1999/02/22-rdf-syntax-ns#langString"},
    {"chunkIndex":2,"offset":1699,"length":77,"datatype":"http://www.w3.org/2001/XMLSchema#gYear"}
  ]
```

A load of the file gives every value node the id it had, so the statements of the file, which name a value node by its id, hold the literal they held:

```
zelph> .load hamburg.bin
...
zelph-> hamburg P O
Answer: hamburg population "1910683"^^xsd:integer
Answer: hamburg motto "Tor zur Welt"@de
Answer: hamburg founded "0808"^^xsd:gYear
```

What the fields above leave to the writer, the engine settles as follows:

- **The order of the chunks.** The datatypes follow one another in the order in which the network first met them, and the values of a datatype stand in the order of their ids. A chunk ends where the next value would be one more than a million, or would carry the text of the chunk past 256 MiB.
- **The tags** of a chunk stand in the order in which its values first name them, each in the lowercase a value node keeps its tag in. A chunk of a datatype other than `rdf:langString` holds neither tags nor a tag index.
- **The ends** are 32-bit numbers. The lexical form of a node begins where the one of the node before it ends, and that of the first node at byte 0.
- **A lexical form** is held by one chunk whole, so the value store takes none above the 256 MiB of text that a chunk holds: the function that would create the node of a longer one refuses it ([The Value Store](literals.md#the-value-store)), and every value of a network fits a chunk. The refusal comes where an import meets the literal, and not at the save behind the import.
- **The adjacency of the value nodes** stands in the two adjacency sections behind the nodes of the node map, in the order of the sequence numbers. A load reads it into the array of the value nodes, each at its slot ([Slots](literals.md#slots)), and leaves the value nodes out of what it reserves the node map for: as many entries as the value section holds values, counted from the end of each of the two sections, are theirs ([The Chunk Directory](../sharding.md#the-chunk-directory)).
- **A save of selected predicates** writes the value nodes that are the subject or an object of a statement it keeps, each with its text, and no other value node. It records the literal counter of the network it was cut from, and not the number behind its own last value node: the weights of a network travel with a slice whole, each under a key made of the ids of its two nodes, so a value node that the loaded slice created under the number of one that stayed behind would take the weight of that node.
- **A value node without its text** is written by no save, neither the node itself nor a statement that names it. A network holds one after a load that did not read its value ([Partial Views](#partial-views)); the file would hold the id of the node in its adjacency and no value for it, and would load as a whole network in which the literal of that node gets a second node. A network may also hold the statements over such a node without the node: the value nodes stand last in both adjacency sections, so a view that was loaded without the value section, and with the first chunks alone of a file of more than a million nodes, has neither the adjacency nor the text of the value nodes that its statements name. A save is refused before its target is opened, with the number of the value nodes without their texts that it would write, each counted once, and the reason they have no text; a save of selected predicates is refused for the ones it keeps, and writes where it keeps none. A save reads the statements for such nodes only in a network that a load left incomplete, a partial view or what a refused load left. This leaves out the file that holds the statements without the nodes itself, as an engine without the mapping writes it out of such a view ([Older Files](#older-files)): it loads as a whole network, and that network is saved as it was loaded.

**What the sequence numbers cost a load.** The records of the value store and the array of the adjacency are dense over the value nodes that a network holds, and not over the sequence numbers ([Slots](literals.md#slots)). A loaded network therefore takes the memory of its value nodes, whatever their numbers are and wherever the literal counter of its file lies: 48 B for a value node, its record and its entry, and for a sequence number without a value node its share of the bitmap that leads the numbers to their slots, 1.5 to 1.7 bits, or nothing where none of the 512 numbers of a block has a value node. A save of selected predicates, a partial view, and a network that was saved after a prune hold a few value nodes of the network they come from, and take the memory of that few: a slice of 1.2 KB that keeps two value nodes of a network with 2,000,000 of them loads in 15.9 MiB, with the first and the last number as with the first two, as the same two do in a network of their own, and takes no more during the load or once it creates a value node. A network of 1,000,000 value nodes in which every second number is missing takes 0.5 MiB more than the same value nodes without a gap. A partial view holds the 32 B of an entry for each value node whose adjacency it reads and the 16 B of a record for each one whose value it reads, each array up to the last slot it was given something for. The two arrays share their slots, and a view that holds the texts of many value nodes and the adjacency of a few pays for that: the array of the adjacency takes an entry for every slot below the highest one whose adjacency the view read, also for a value node of which it holds the text alone. The view that reads the last chunk of the left sides of a network with 2,000,000 value nodes beside every text takes 172.9 MiB, where the texts alone take 107.0 MiB, and a view of the texts alone takes 170.3 MiB once it creates a value node, whose entry stands behind every slot. What a load holds beyond that until it is through depends on the order in which it meets the value nodes, and so does its time ([Costs](costs.md#value-nodes)).

**What a load refuses.** A load holds a file to its literal counter ([Records in the Header](#records-in-the-header)): an id of the class of value nodes whose sequence number is not below the counter is refused, and so is every id of the class in a file whose header records no counter. The file of a network without value nodes records none and holds no such id; the file that holds one beside it is what an engine without the mapping saves from a network with value nodes ([Older Files](#older-files)), and the refusal says so. The loaded network numbers its value nodes on from the counter, so a value node of the file from the counter upward would share its id with one that is created later. In the adjacency, the test applies to the node of an entry, in the chunks that the load reads: a file in which such an id stands solely among the neighbours of other nodes is loaded, and so is a file whose entries for such ids lie in chunks that a `.load-partial` leaves out. Both show the nodes as `"??"^^??`. The counter itself is taken as the header gives it, since nothing else in a file says what it ought to be: a header with a counter far above the value nodes of its file loads, and the counter costs the network nothing: it is a number, which the first value node created afterwards takes as its sequence number, behind the loaded ones ([Slots](literals.md#slots)).

A chunk of the value section is held to what a save writes before the load follows any number it gives, and before the first of its values is entered: the chunks of the section in the order of their indices, a datatype that is not empty, its nodes of the class of value nodes, below the counter and in ascending order, as many ends as nodes, the ends of its lexical forms ascending and within its text, no text behind the last end, for language-tagged strings as many tag indices as nodes and the index of each tag within its tags, a tag in lowercase and not empty, neither tags nor tag indices in a chunk of another datatype, and the two bounds of a chunk. A chunk that fails one of these leaves none of its values in the value store. A node that an earlier chunk gave a value is refused as well, and so is a literal that another node of the file holds: a literal has a single node. These two are found while the values are entered, and leave the values of the chunk that came before them. The message names the chunk and what it holds.

Beyond that, a load takes the content of a chunk as it stands. A lexical form that is not UTF-8, a datatype that is no absolute IRI, and a tag that is no language tag are loaded, although the functions that create a value node refuse each of them ([Programming Interfaces](#programming-interfaces)): the engine writes no such chunk, so a file that holds one comes from another program.

Each of these refusals comes while the chunks are read, when the network of the session has already been discarded; the message says so and names `.new` as the way to start over. What a refused load leaves is a part of its file, and no value node is created in it until `.new` or a load that goes through, whether or not the header of the file declares a chunk of the value section ([Partial Views](#partial-views)). A chunk directory that records more values for a chunk of the section than a chunk holds, or than its bytes can hold, is refused ahead of that point and leaves the network intact, as it does for a chunk of the adjacency ([Binary Data Files](../binaries.md#selector-reference)); so does every other refusal that comes before the network is discarded, and the session then creates value nodes as before.

### Records in the Header

| Record | Content | Why |
|---|---|---|
| literal counter | the next sequence number | to ensure that a loaded network continues numbering from where it left off |
| substrate | the name of the module supplying the network’s arithmetic | to preserve the meaning of stored expansions ([The Substrate](expansion.md#the-substrate)) |
| namespace rows | the rows of the namespace table via which nodes of this network were mapped | to maintain the same node reference for an IRI ([What a Network Records](iris.md#what-a-network-records)) |

The header is read before a load replaces the graph, which enables `.load` to issue a warning about a conflicting substrate in a timely manner.

The literal counter is implemented. Every save records it, a save of selected predicates included, and a loaded network numbers its value nodes on from it. It is the counter and not the number of values in the file: a value node that was removed leaves its sequence number taken, and no later value node gets it, in the session and after a load ([The Value Store](literals.md#the-value-store)). The statements over a value node go with it when it is removed; what may still name its number is a weight, an annotation, or a program that kept the id. A file whose header records no counter loads as a network whose first value node takes the sequence number 0.

The engine’s own row, the one associated with `https://zelph.org/ns#`, is never included among the recorded namespace rows: each engine holds it built in, and a load passes over a row for that namespace that a file holds ([The Rows](iris.md#the-rows)).

In the session the substrate record is an annotation attached to the core node `nil`, keyed as `zelph:substrate`. An annotation is neither a node nor a fact, so writing the record changes no numbering, `.cleanup` cannot remove it, and no cluster records it; the copy in the header supports loads that do not read annotations.

The marker indicating how labels were allocated is not included in these records: the label import writes it as a named node, just as it does today, and it is saved alongside the names. The name of this marker within the mapping remains an [open decision](open-decisions.md#a-marker-for-the-label-allocation).

### Partial Views

A network may be partially loaded: specific chunks within certain sections. For the mapping this means:

- A view missing the value section, or a part of it, holds value nodes without their texts. They are displayed with a mark that does not read back, `"??"^^??`, and no expander is run for them. The mark is the same for every such node, as `??` is for every node without a name, so two of them cannot be told apart in the output. The load counts the ones whose adjacency it read, and no others: a statement of the view may name further ones, whose adjacency stands in a chunk that the load left out, and they are displayed with the same mark.
- No value node is created in such a view. The content index holds the literals of the chunks that were read and no other, so a literal of a chunk that was left out would get a second node, and the same value would stand in the graph twice. A literal whose chunk is loaded is found; any other is refused, by `zelph/literal`, `zelph_literal`, and `Engine::literal`, with a message that says how many chunks of the section the load read. On a thread other than the engine’s, where `zelph/literal` and `zelph_literal` only look a node up, the refusal is the same one: the view may hold the node without its text, and the engine’s thread creates none either.
- The same holds wherever a network does not know every literal that has a node in the file it was loaded from, and each refusal names its reason. After a load that was refused once it had discarded the network before it, no value node is created until `.new` or a load that goes through. And no value node is created while the network holds a value node without its text, which a whole load leaves as well when its file holds a value node in the adjacency and no value for it: the load says how many such nodes there are, and that the value section of the file holds no value for them.
- A network that holds a value node without its text, or a statement that names one, is not saved ([The Value Section](#the-value-section)). `.save` is blocked in a partial view; the refusal of the save itself meets what reaches a save beside that: a `.save` after a load that was refused on its way, a `.save` after a dump was imported into a view, which ends the partial mode of the session, and a program that loads a view through the library and saves it.
- The conditions that the engine answers from the value store answer nothing for such a node.
- An RDF import into a partial view is refused unless the names it maps into and the whole value section are loaded ([Importing RDF](import.md#how-an-import-proceeds)): without every chunk of the section, the first new literal of the import would be refused. Neither the list conversion nor the request pass runs on a partial view.
- A blank node requires nothing specific there. `zelph/blank` finds the node associated with an entry of which the view holds one side, and leaves the entry unchanged; a statement written over the node then fails, just as it fails for every node within such a view.

The first four points are implemented, apart from the expanders, which do not exist yet; the conditions and the RDF import come with their parts of the mapping. `.load-partial` reads the chunks of the section that `values=` names, all of them where the selector is left out, as for every section, and none with `values=none`. A manifest names the chunks under the key `values`; one that does not name the section leaves it out, and so does a route selector, which names no chunk of it. The line of the load names the chunks of the section that are selected beside those the header declares, as it does for every section, and the load reports the value nodes it left without their texts:

```
zelph> .load-partial hamburg.bin values=1
Auto-run has been disabled due to partial loading.
Partial loading: left chunks=1/1, right chunks=1/1, nameOfNode chunks=1/1,
nodeOfName chunks=1/1, value chunks=1/3, skip_payload=false
...
Value nodes without their texts: 2 (the load read 1 of the 3 chunks of the
value section)
...
zelph-> hamburg P O
Answer: hamburg population "??"^^??
Answer: hamburg motto "Tor zur Welt"@de
Answer: hamburg founded "??"^^??
zelph-> %(zelph/literal "Tor zur Welt" "http://www.w3.org/1999/02/22-rdf-syntax-ns#langString" "de")
<zelph/node "Tor zur Welt"@de>
zelph-> %(zelph/literal "1910683" "http://www.w3.org/2001/XMLSchema#integer")
...
Error in line "%(zelph/literal "1910683" "http://www.w3.org/2001/XMLSchema#integer")":
Refused to create a value node: the network was loaded with 1 of the 3 chunks of
the value section of its file, so the graph does not know every literal that has
a node in that file, and the new node could be a second node for its literal.
Load the file with every chunk of its value section to create value nodes.
```

A view of the right sides alone holds the adjacency of a value node as it holds that of any other node, with its left side absent: such a node does not exist to the view, whose nodes are those with a left side. The reverse view, the value section without the adjacency, holds the texts: a literal is found by its content there, as a name is found in a view of the names alone, and its node is not in the view. A view is no view any more once a load has read the whole file, and neither is the network that `.new` starts: both create value nodes, unless the file itself holds a value node without a value.

### Older Files

The format carries no version, and the mapping preserves this state: a file says what it holds via the fields within its header.

- **A file written before the mapping** holds no value section and none of the three records. It loads as it does today, as a network devoid of literals, without a recorded substrate and without recorded namespace rows. For the value section and the literal counter this is implemented: such a file loads without a value node, and the first one the network creates takes the sequence number 0.
- **A file with a value section opened by an engine lacking the mapping** is read by such an engine only while its chunk directory is at most four times as large as that engine expects for the chunks it counts. Each datatype is a chunk of the value section, which that engine does not count: a file with one chunk in each of its four other sections is read with up to 30 datatypes and is refused as truncated or damaged from 31 on. Where the engine reads the file, it ignores the section and displays the value nodes as unnamed nodes, and a save from it writes a file that holds the value nodes in its adjacency, without their texts and without the literal counter. The present engine refuses that file at the first id of the class of value nodes ([What a load refuses](#the-value-section)). Files that hold value nodes are intended for engines that possess the mapping; [Binary Data Files](../binaries.md) will name the release.
- **No code is kept for superseded layouts.** Every published network is regenerated with the release that brings the mapping, which is also when the names change that the mapping changes: `mul` as a language in its own right, the labels that spell core nodes, the names of statement nodes ([Names](names.md), [Wikidata](wikidata-mapping.md)).

## Programming Interfaces

The functions below are specified; the last column says what is available today. In each of the three layers, a lexical form is provided alongside its length: a Janet string carries it, a C function takes a pointer and a length, a Rust method a slice. Nodes are passed as node handles, never as host language numbers, since the host language’s floating-point numbers cannot hold every identifier.

| Purpose | Janet | C | Rust | Today |
|---|---|---|---|---|
| find or create a value node | `(zelph/literal lexical datatype &opt lang)` | `zelph_literal` | `Engine::literal` | exists |
| the lexical form, datatype, and tag of a value node | `(zelph/literal-parts node)` | `zelph_literal_parts` | `Engine::literal_parts` | exists |
| find or create the node associated with an IRI | `(zelph/iri iri)` | `zelph_iri` | `Engine::iri` | exists |
| the canonical IRI of a node | `(zelph/iri-of node)` | `zelph_iri_of` | `Engine::iri_of` | exists |
| find or create a blank node | `(zelph/blank identity label)`, `(zelph/blank-at identity ordinal)` | `zelph_blank`, `zelph_blank_at` | `Engine::blank`, `Engine::blank_at` | exists |
| an existing blank node by its identifier | `(zelph/blank-id hex)` | – | – | exists |
| the kind of a node | `(zelph/node-kind node)` | `zelph_node_kind` | `Engine::kind` | exists |
| build a list, read its elements | `(zelph/list …)`, `(zelph/car l)`, `(zelph/cdr l)` | `zelph_list`, `zelph_list_elements` | `Engine::list`, `Engine::elements` | exists |
| declare a prefix, register a namespace row | `(zelph/prefix p iri)`, `(zelph/namespace …)` | – | – | exists |
| import an RDF document | `(zelph/import-rdf source options)`, `(zelph/read-turtle text options)` | `zelph_import_rdf` | `Engine::import_rdf` | – |
| import a module from the standard library | `.import` within a script | `zelph_import` | `Engine::import` | Janet and the REPL only |
| register an expander, a name reader, a display | `zelph/register-expander`, `zelph/register-class-expander`, `zelph/register-name-reader`, `zelph/register-datatype-display` | – | – | – |
| expand nodes at once | `(zelph/expand nodes predicate)` | `zelph_expand` | `Engine::expand` | – |
| convert lists | `(zelph/lists)` | `zelph_lists` | `Engine::lists` | – |
| names, languages, and fallback chains | see [Names](names.md#interfaces) | | | |

`zelph/node-kind` answers one of `:named`, `:literal`, `:blank`, `:fact`, `:variable`, or the kinds of rule text that exist today. The function is implemented and answers `:set-pattern`, `:recipe` and `:template` for the three kinds of rule text. The answer is read from the id alone, so the node does not need to be present. `:named` covers every id provided by the node counter: a named node, a core node, and every other such node, including a collection written as data. `:fact` covers every id belonging to the hash class, a statement or a set constant, and a value that is not a node gives `nil`.

**Value nodes.** `zelph/literal` takes the lexical form, the full IRI of the datatype as a string, and the tag of a language-tagged string, whose datatype is `rdf:langString`; a prefix is not expanded there, so `"xsd:date"` is the IRI with the scheme `xsd`. `zelph/literal-parts` returns a struct containing `:lexical`, `:datatype`, which is the IRI as text, and `:lang`, which a literal without a tag does not possess, and `nil` for a node that is not a value node. `zelph_literal` takes the lexical form as a pointer and a length, and the datatype and the tag as C strings, the tag being null for a literal without one; `zelph_literal_parts` hands the three out, the lexical form with its length, and null for a node that is not a value node. `Engine::literal` takes the lexical form and the datatype as string slices and the tag as an option, and `Engine::literal_parts` answers an option of the three. All six are implemented. The three functions that create a value node refuse a lexical form of more than 256 MiB ([The Value Section](#the-value-section)). In a network that does not know every literal of the file it was loaded from, they find the value nodes whose text is loaded and refuse to create one, and the three that read answer for a value node without its text as they answer for a node that is none ([Partial Views](#partial-views)).

**From C and Rust.** A host program can perform every action listed above that does not involve Janet code: create and read terms, import documents and modules, expand, convert lists. It is unable to register an expander, a name reader, or a display, as these are functions of a module; it imports the module that carries out those duties. Today a C or Rust host cannot import a module at all, because the C interface leaves `.import` to scripts ([The C ABI](../capi.md)); `zelph_import` closes this gap, as `zelph_load` wraps `.load`. The one module a host gets today is `rdf`, which the first IRI of a network imports ([What a Network Records](iris.md#what-a-network-records)).

**Threads.** The rule of the C interface remains unchanged: the graph is tied to the thread that created the engine. Every function responsible for creating a node, registering an entry, or performing an import operates exclusively on that thread. The functions that only read (`zelph_literal_parts`, `zelph_node_kind`, `zelph_iri_of`, `zelph_name_in`, `zelph_lookup`) may be called from any thread, as reading functions may be today. On a thread other than the engine’s, `zelph/blank`, `zelph/blank-at`, `zelph_blank`, and `zelph_blank_at` only execute a lookup of a blank node and refuse one that the graph does not contain, exactly as `zelph/resolve` and `zelph_resolve` do for a name, whereas `zelph/blank-id` and `zelph/node-kind` are permissible from any thread; this behaviour is implemented. `zelph/iri` and `zelph_iri` perform the same for an IRI: on a thread other than the engine’s, they find the node corresponding to an IRI that the graph holds and refuse an IRI for which they would need to generate a node; this is also implemented. `zelph/literal` and `zelph_literal` perform the same function for a literal: on a thread other than the engine’s, they find the value node that the graph holds and refuse a literal for which they would need to create one, whereas `zelph/literal-parts` and `zelph_literal_parts` only read and answer on every thread; this is likewise implemented. Inside the engine, the function that either finds or creates a value node may be called from multiple threads simultaneously, just as the function that finds or creates a named node may be, which is what the readers rely on for the values they create from their own threads. The module `rdf`, which comes with the first IRI of a network, is imported exclusively on the engine’s thread: a call from another thread never imports it and maps through the namespace table as it stands. A host that looks up IRIs from other threads therefore lets the engine’s thread import `rdf` first, which a call to `zelph_iri` with an IRI outside `https://zelph.org/ns#` does, while `zelph_iri_of` does so only for a named node that is not a core node; this is implemented as well.

**Text.** Today, multiple layers separating a script from the graph end a text upon encountering the first zero byte: the bridge between Janet and the engine, the C interface, and the names writer. A lexical form including U+0000 would be cut by each of these layers. The mapping transmits length information across every layer for lexical forms; names are not impacted, as a text containing U+0000 never becomes a name ([Names](names.md#labels-that-do-not-become-names)). For the functions that create and read a value node, this is implemented in Janet, C, and Rust, and for the `.bin`, whose value chunks hold the lexical forms as bytes with the end of each beside them; the notation of a script follows later with its part of the mapping.
