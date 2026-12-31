# Literals as Value Nodes

An RDF literal becomes a node of a distinct kind: a **value node**. This page specifies what such a node is, what determines when two literals are the same node, where its text is kept, what actions the engine refuses to perform on it, and what aspects of the literal a reader met the graph preserves. Of this page, the engine implements the value node itself: its id class, its identity, the interning via the content index, the value store comprising its records, its text arena and its two tables, the dense array for the adjacency of a value node, the refusal to assign a name, to merge, or to occupy a predicate position, the display of a value node, the functions for Janet, C, and Rust, and the value section within a `.bin`. What remains unimplemented: the notation of a literal in a script, the conditions `zelph:lang`, `zelph:datatype`, and `zelph:lexical`, all that a module registers per datatype, labels as names, and the readers. Each of these parts signals its current state in place; a sentence regarding the present engine says "today".

## What a Value Node Is

A value node stands for a single literal: a lexical form, a datatype, and, for a language-tagged string, a language tag. It is an atom, akin to a named node, so every statement may hold it as a subject or as an object, and a rule matches it in the same manner as it matches any other atom. It differs from a named node in three ways:

- It carries no name. Its text is not an entry in any naming language, so it can never be found by typing a name, and it can never collide with an entity, a core node, or a word from a script.
- Its identity is its content. The same datatype, lexical form, and tag always point to the same node within a network, regardless of who creates it: a reader, a script, a rule, or a host program.
- Its text is stored once and compactly, in a dedicated store: not as a name, and not as a structure of facts.

The engine has this node, and a script creates one via `zelph/literal`, yet no import writes one and a script lacks a notation for one: today, a value brought by an import, or written by a script as a term, is either a name or a character list, and each carries a defect that the value node removes:

- A value stored as a name collides with any other node sharing that spelling. The qualifier layer in the Wikidata import stores values as names within the language `wikidata`, so the string `"Q5"` of a qualifier is the item `Q5`, and a value spelled `nil`, `in`, or `cons` lands on the core node associated with that spelling.
- A string kept as a character list lacks independent identity. Under `decimal-arithmetic`, the character list of `"123"` is the node of the numeral `&123`, and under `binary-arithmetic`, the character list of `"101"` is `&5`.

Following the mapping, a string and a number are two value nodes. What they stand for within ordinary graph structure, their [expansion](expansion.md), might still coincide; the value nodes themselves never do.

## Identity

Two literals are the same node exactly when they are identical RDF terms according to RDF 1.1, with language tags written in lowercase as RDF 1.1 permits: their datatype IRIs are equal character by character, their lexical forms are equal character by character, and, for language-tagged strings, their tags are equal after being converted to lowercase.

- `"01"^^xsd:integer` and `"1"^^xsd:integer` are two distinct nodes. They share the same expansion, the numeral `&1`, and a rule comparing values compares the expansions ([Numbers](numbers.md)).
- A simple literal is an `xsd:string`, as defined by RDF 1.1: `"abc"` in Turtle and `"abc"^^xsd:string` are a single node.
- A language-tagged string carries the datatype `rdf:langString`. Its tag is converted to lowercased form upon node creation, a practice allowed by RDF 1.1, so `"Berlin"@DE` and `"Berlin"@de` are one node, and `zelph:lang` always answers the lowercase tag. This is the sole normalization applied to a value node.

The lexical form is never brought into a canonical form at the time of node creation. Whether `01` and `1` are the same value is information tied to a datatype, and what a session knows about a datatype depends on what it has registered: selecting a canonical form during creation would cause a node’s identity to rely on the modules a session happened to import. It would also depart from RDF, where those two are different terms that denote a single value.

**Interning.** A value node is located via its content using a content index, just as a named node is located through its name using the name index, and it is created when the index holds no matching entry. Its id is the id class assigned to value nodes combined with a sequence number taken from a counter specific to it ([Storage](storage.md#id-classes)). The id consequently does not include a hash: two different literals can never result in a collision, no hash function is frozen into the files, and there is no scheme to version. What follows from this:

- Within a single network, the same content is always the same node, across all graphs and in every session that loads it.
- The numeric id of a literal differs between two networks constructed independently, just as the id of a named node does. Nothing in zelph relies on equal ids across networks: a `.load` replaces the graph, and a program seeking the node of a literal requests it by content.
- The content index is not saved. It is reconstructed upon loading a network, as the name index is.

The engine performs this interning, and its function that finds or creates a value node can be invoked concurrently from any number of threads, which is what the readers will do. `zelph/literal` and `zelph_literal` create a value node exclusively on the engine’s thread and look one up on every other thread ([Storage](storage.md#programming-interfaces)). What pertains to a file is implemented as well: a `.bin` stores each value node with its id and its literal, a load gives it that id again and builds the content index from the values it reads, and the loaded network numbers its value nodes on from the counter that the header of the file records ([The Value Section](storage.md#the-value-section)). A network that a load left without texts of its file creates no value node, since its index does not know the literals it did not read, and no save writes a value node without its text ([Partial Views](storage.md#partial-views)).

## The Value Store

The texts live in a **value store** beside the graph:

- One record per value node, stored in a dense array indexed by the node’s sequence number: the position of its text encoded in 48 bits and its length in 32, the index of its datatype and the index of its tag each in 24 bits. A record takes 16 bytes. These widths bound the texts of a network to 2^48 bytes, and a network to 2^24 datatypes and an equal number of tags. A lexical form is bounded to 256 MiB, well below the 2^32 bytes that the width of its length would allow: a chunk of the value section of a file holds a lexical form whole and holds 256 MiB of text ([The Value Section](storage.md#the-value-section)), so the node of a longer form could be created and never saved. An import that would surpass any of these limits is refused with a message, where it meets the literal.
- A text arena that holds the lexical form of each value node exactly once, as bytes with an explicit length: the identical lexical form under two distinct datatypes or under two separate tags lies there twice, once per node. A lexical form may therefore contain any Unicode character, including U+0000, and every layer that hands a lexical form along does so with its length: the `.bin` format, the Janet functions, the C functions with a pointer and a length, the Rust functions with a slice.
- A table of datatype IRIs and a table of language tags, enabling a record to name its datatype and its tag via a small index. A datatype is identified by the text of its IRI here and in every registration ([Datatypes](#datatypes)).
- The content index: a set of value-node ids whose hash and equality operations read datatype, tag, and lexical form from the store. It grows without copying its entries and is rebuilt with an exact reserve upon loading a network.

The adjacency of a value node, the facts it participates in, is stored within a second dense array sharing the same index rather than in the node map that holds every other node. Two outcomes arise. A value node costs a fraction of the cost of a named node ([Costs](costs.md)), and literal values never fill the node map, whose bucket array expands by doubling in size in a single step once it is full enough. A node lookup probes the node map first and tests the id class only where the map holds no entry for the id: a lookup of a value node thus passes a probe of the node map that misses before it reaches the array, and a lookup of any other node pays for the test only where the id is no node at all.

The records, the text arena, the two tables, the content index, and the dense array for the adjacency are implemented as described, and a literal beyond one of the limits is refused by the function that would create its node. A value node costs what [Costs](costs.md#value-nodes) measures for it. A value node that is removed leaves its record in place as a dead record, its entry in the array without facts, and the bytes of its text in the arena: the record and the text count towards the limits, and `.new`, which replaces the store and the array, releases all three. A save writes none of the three, and the load of the file releases the text: the loaded store holds the texts that the file holds and no other. The sequence number stays taken, so the loaded network again holds a dead record and an entry without facts at it, once a value node with a higher number is there. No path places a value node in the node map: a load reads the adjacency of a value node into the array, at the sequence number of its id, and refuses an id of the class that does not lie below the literal counter of its file ([Storage](storage.md#the-value-section)).

The store, the index, and the array remain untouched when a graph holds no literal: a session utilizing no RDF feature performs no work for them ([Engine Requirements](engine.md)).

## What the Engine Refuses

A value node remains as defined in the first section, since the engine refuses any action that would alter its nature. Each refusal is a test of the id class on the branch that creates or changes a node:

- **A name.** `.name`, `zelph/name`, and any other naming path refuse attempts to assign a name to a value node, and no label import assigns one to it.
- **A merge.** A value node is never merged with another node, whether due to a name clash or through any other route.
- **The predicate position.** A statement with a value node in its predicate role is refused by the parser, by `zelph/fact`, by `zelph_fact` and by every reader. In RDF, a predicate must be an IRI. When the firing of a rule would write such a statement, because a binding places a value node in the predicate position of a consequence, the firing leaves the statement unwritten, just as it does when a blank node would serve as a predicate ([A Firing That Would Make One a Predicate](blank-nodes.md#a-firing-that-would-make-one-a-predicate)): it is not a contradiction, no trace of the statement stays in the graph, and the run names the pair of the rule and the value node in a `Note:` line at its end, while a quiet run returns the pair under `:unwritten`.
- **A statement about its text.** `zelph:lang`, `zelph:datatype`, and `zelph:lexical` are conditions that the engine answers from the store ([Querying Terms](querying.md#conditions-the-engine-answers)). When written as a statement or as the consequence of a rule, they are refused, ensuring that no stored fact can contradict the store.

A reader never writes a literal as the subject of a triple, since RDF 1.1 provides no such thing there. zelph itself does so: the statement that links a value node to its expansion has the value node as its subject.

The first three refusals are implemented. A name is refused by the engine’s function responsible for assigning a name to a node, which `.name` invokes when provided with the id of a value node, and by the function used during label import. A merge follows from a shared name between two nodes, hence no path leads to such a merge today: the refusal of the name comes first. The predicate position is refused for a typed statement, for a rule or a query that holds such a statement, and by `zelph/fact`, `zelph_fact`, and `Engine::fact`. What a firing does is also implemented, for the predicate of a consequence, of a statement nested in it, and of a rule it derives. The pairs consisting of a rule and a value node receive their own line, which reads as the line for blank nodes does and stands behind it when a run names pairs of both kinds; under `:unwritten`, the pairs of a rule are ordered by the node’s id, with blank nodes listed before value nodes (a single line, wrapped here for reading):

```
zelph> %(def v (zelph/literal "v" "http://www.w3.org/2001/XMLSchema#string"))
<zelph/node "v"^^xsd:string>
zelph> (X p Y) => (X seen Y) (a Y b)
zelph> k p ,v
k p "v"^^xsd:string
(k seen "v"^^xsd:string) ⇐ (k p "v"^^xsd:string)
Note: statements whose predicate would be a value node were not written, for 1
pair of rule and value node: (X p Y) => (X seen Y) (a Y b) with "v"^^xsd:string.
zelph> m p ,v
m p "v"^^xsd:string
(m seen "v"^^xsd:string) ⇐ (m p "v"^^xsd:string)
```

The fourth refusal arrives together with the conditions and has not been implemented yet.

## Datatypes

A datatype is a node: the [IRI node](iris.md) corresponding to the IRI of the datatype. It is a standard node, so a statement can make claims about `xsd:date`, and `V zelph:datatype D` binds `D` to that node. The engine creates no node for the datatype of a value node: a value node keeps the IRI of its datatype as text, and the node of the datatype comes into being just like any other IRI node, when something names it – a statement, a rule, `zelph/iri`, or the condition `zelph:datatype`.

This is implemented, apart from the condition: the creation of a value node does not produce any additional node, and nothing reads the node of a datatype today. A datatype is an IRI that the engine gives a node to, thus the functions creating a value node refuse a datatype exactly when `zelph/iri` refuses its IRI: a text that is not an absolute IRI, and an IRI within the engine’s own namespace `https://zelph.org/ns#` that names nothing of its vocabulary, which is refused everywhere ([The Rows](iris.md#the-rows)). These functions consult the namespace table for the datatype in the same way `zelph/iri` consults it for an IRI, so the first literal in a network imports the module `rdf` exactly as its first IRI does ([What a Network Records](iris.md#what-a-network-records)).

What a session knows beyond that is registered, through the text of the datatype’s IRI: a lexical check, an [expander](expansion.md#expanders) that constructs ordinary graph structure from a value upon request, an order key for SPARQL ([Querying Terms](querying.md#comparing-and-ordering)). A datatype is considered **recognized** once an entry is registered for it. The table lists what the modules of the standard library register; the last column names the page containing the details.

| Datatype | Lexical check | Expansion on request | Page |
|---|---|---|---|
| `xsd:string`, `rdf:langString` | none; the character-list expander checks XML 1.0 characters | character list (`zelph:chars`) | [Expansion](expansion.md#strings) |
| `xsd:normalizedString`, `xsd:token`, `xsd:language`, `xsd:Name`, `xsd:NCName`, `xsd:NMTOKEN` | the type’s lexical space, exactly | character list | [Expansion](expansion.md#strings) |
| `xsd:decimal`, `xsd:integer` and the twelve integer types derived from it | the type’s lexical space and value range | number (`zelph:value`) | [Numbers](numbers.md#the-decimal-family) |
| `xsd:double`, `xsd:float` | the type’s lexical space | exact number or special value (`zelph:value`) | [Numbers](numbers.md#doubles-and-floats) |
| `xsd:dateTime`, `xsd:dateTimeStamp`, `xsd:date`, `xsd:gYearMonth`, `xsd:gYear` | the type’s lexical space | interval (`zelph:interval`) | [Dates](dates.md) |
| `xsd:boolean` | `true`, `false`, `1`, `0` | none | [Querying Terms](querying.md#comparing-and-ordering) |
| `xsd:time`, `xsd:gMonth`, `xsd:gDay`, `xsd:gMonthDay` | none | none: a recurring value has no interval of days | [Dates](dates.md#types-without-an-interval) |
| `xsd:duration`, `xsd:yearMonthDuration`, `xsd:dayTimeDuration` | none | none; left to a later module | – |
| `xsd:hexBinary`, `xsd:base64Binary` | none | none; left to a later module | – |
| `xsd:anyURI` | none | none; such a literal is a value node and never passes the [namespace table](iris.md#the-namespace-table) | – |
| `rdf:XMLLiteral`, `rdf:HTML`, `rdf:JSON` | none | none | [Conformance](conformance.md) |
| `geo:wktLiteral`, MathML and the other datatypes of Wikidata | none | per datatype | [Wikidata](wikidata-mapping.md) |
| any other IRI | none | none | – |

For each row, three rules are in effect:

- **An ill-typed literal is a value node just like any other.** RDF 1.1 mandates that an implementation must accept a literal whose lexical form lies beyond the lexical space of its datatype. A reader never rejects one. It only gets no expansion: an expansion request counts it as ill-typed, per datatype, beside the values it expanded and those without an expander.
- **An unknown datatype is accepted.** Its values are value nodes, written and presented using the full IRI of the datatype.
- **A literal typed `rdf:langString` lacking a tag is not an RDF 1.1 term.** Every reader and the script notation refuse it as a syntax error.

No registration exists for a datatype at this time, so no lexical form is checked and no value is expanded: every literal is a value node, irrespective of its datatype, which is what the first two rules demand. The third rule is implemented for the functions that create a value node. These functions reject a literal typed `rdf:langString` lacking a tag, and likewise the other literal that is not an RDF 1.1 term, one that carries a tag and a different datatype. They also refuse a tag that does not conform to the form Turtle writes, and a lexical form that is not in UTF-8.

## Writing, Display, Storage and Interfaces

The remaining pages hold these; in short:

- **In a script** a literal is written as in Turtle: `"1952-03-11"^^xsd:date`, `"Berlin"@de`, and `"Berlin"^^xsd:string` for a plain string, since a quoted `"Berlin"` on its own remains the name it is today ([Writing and Displaying Terms](notation.md#literals)).
- **On display** a value node always prints in that form, including its escapes, ensuring the printed term reads back as the same node in every session language ([Display](notation.md#display)).
- **In a `.bin`** the value store is a distinct section, and the header saves the counter of sequence numbers ([Storage](storage.md#the-value-section)).
- **From Janet, C and Rust** a value node is created or found using `zelph/literal`, `zelph_literal` and `Engine::literal`, and taken apart using `zelph/literal-parts`, `zelph_literal_parts` and `Engine::literal_parts` ([Programming Interfaces](storage.md#programming-interfaces)).

The display, the functions, and the section of a `.bin` are implemented, so today a value node comes into existence through these functions and through the load of a file that holds it. The notation is not: no script line reads the printed form yet.

## Labels Are the Exception

This section is not yet implemented. One kind of literal does not become a value node by default. A label, a literal that a label predicate such as `rdfs:label` attaches to a resource, becomes a **name** of that resource in the naming language of its tag, just as the JSON import of Wikidata makes names of labels today ([Labels, Names and Languages](names.md)). The node count of an import therefore does not grow with its labels, and scripts that address nodes by their labels continue to function. A rule or a query still reads such a label as a literal: the condition `X rdfs:label L` is answered from the names, and `L` is bound to the value node the label would be ([Querying Terms](querying.md#labels)). A label that cannot become a name stays a value node with a standard statement, just as every description and every alias does.

## Clusters

Every node generated during a cluster’s active phase is recorded by the cluster, and discarding it eradicates those nodes alongside every fact that names them. A value node is found through its content, so a node initially created within a scratch cluster may be reused beyond it later. Whether a node that is rediscovered from outside the cluster that originally recorded it leaves that record remains an [open decision](open-decisions.md#clusters-and-nodes-found-by-content); this applies equally to numerals and lists and is advised in that context. Today, a value node is recorded by the cluster in which it is created, just as every node is, and the drop of that cluster removes it in the same manner as `.cleanup` does ([What the Graph Preserves](#what-the-graph-preserves)): its dead record and its text stay in the store, and its entry stays in the array without facts.

## What the Graph Preserves

For a literal encountered by a reader, the graph retains all information a writer would need to write the identical RDF term again, and loses what belongs to the surrounding syntax.

| Of the literal | Kept | Remark |
|---|---|---|
| Lexical form | every character | no trimming, no Unicode normalization, no canonical form |
| Datatype IRI | in full | whether the source used a prefix is not kept |
| Language tag | in lowercase | the original case is lost; RDF 1.1 compares tags after lowercasing in their value space |
| `"abc"` against `"abc"^^xsd:string` | one node | the same term in RDF 1.1 |
| Escapes of the source | no | `"\u0041"` and `"A"` are a single lexical form |
| Quoting style of the source | no | whether quotes were long or short, single or double |
| A label that became a name | text and tag | which of several label predicates carried it is not kept ([Names](names.md#what-the-graph-preserves)) |

That a value has been read at all is kept by the statements that hold its node. A value node no longer held by any statement is removed by `.cleanup`, just as any other node lacking facts is.

The table concerns the readers, which are not yet implemented. The removal through `.cleanup` is implemented: the node leaves the graph and the content index, while its record stays in the value store as a dead record, its entry stays in the array without facts, and the bytes of its text stay in the arena, until `.new` or a load replaces the store; a file holds no text of a node that is gone. Its sequence number is not reused, in the session and after a save and a load, and the same literal, created anew, is a new node bearing its own text.
