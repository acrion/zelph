# Sharding and Partial Loading

This page documents zelph's infrastructure for loading only parts of a `.bin` file — locally, from individual shard files, or on demand from a remote host such as Hugging Face. It covers the motivation, the on-disk layout, the relevant commands, the manifest format, the production pipeline used for the published datasets, and the internal invariants that keep the different loading paths consistent.

If you only want to load a complete network, see [Precompiled Binaries](binaries.md); that page also lists the available `.bin` files and their sizes. This page assumes the sharded artifacts already exist on Hugging Face under [acrion/zelph](https://huggingface.co/datasets/acrion/zelph).

## Motivation

A complete Wikidata network is large. The current full dump (`wikidata-20260309-all.bin`) is roughly 82 GiB on disk and needs about 224 GiB of RAM to materialise fully. Even the pruned variants require 6.0 GiB (`-small`) and 25.9 GiB (`-medium`). For many uses — inspecting a handful of nodes, resolving a few names, or feeding a bounded slice of the graph into an external tool — loading the entire network is wasteful or simply impossible on the machine at hand.

Partial loading and sharding address this with three goals:

1. **Lower the cost of access.** Load only the chunks you need, cutting both RAM and load time dramatically.
2. **Enable cloud-native, on-demand access.** Host the network as many small objects on Hugging Face and fetch only the requested ranges over the network, without downloading multi-gigabyte files first.
3. **Provide a foundation for external tools.** Programmatic consumers can query specific parts of a hosted zelph graph without embedding zelph's full in-memory representation.

A partial load always produces a **read-only, incomplete graph view**. Node and name lookups, adjacency inspection (`.out`, `.in`, `.node`), and statistics (`.stat`) work normally. Operations that require the full graph — inference (`.run`), pruning, cleanup, renaming, saving, and destructive edits — are blocked while partial mode is active, whether they are invoked as a command or through the Janet API.

`.import` is **not** blocked: the query layers are ordinary scripts, and `.import sparql` on a partial view is exactly what one wants. A script that only defines things (which is what a query layer does) imports silently. One that adds facts to the view says so afterwards:

```
WARNING: 'examples/english' added 239 node(s) to a partial view.
  Inference over them is blocked (.run), and the adjacency-index cache is
  disabled for this session because the graph no longer matches its file.
```

Nothing is undone – the addition is just as legitimate as a typed statement, which is likewise permitted – yet both consequences merit attention, and the second one remains otherwise invisible.

This warning is **not** a failure, and it does not affect the exit status: what
it accompanies is an operation zelph carried out as asked. The warning that
does fail a run is the one in [Scripts and Modules](modules.md#interchangeable-implementations-provides)
— there your request was declined, so the session that follows is not the one
you asked for.

## On-Disk Chunk Structure

A `.bin` file is a sequence of [Cap’n Proto](https://capnproto.org/) messages: a small header message, which is packed, then the chunk directory, which is not, followed by the chunks from four sections, each chunk being a packed message.

| Section      | Contents                                             |
| ------------ | ---------------------------------------------------- |
| `left`       | left-adjacency data (outgoing connections per node)  |
| `right`      | right-adjacency data (incoming connections per node) |
| `nameOfNode` | node ID → human-readable name, grouped by language   |
| `nodeOfName` | human-readable name → node ID, grouped by language   |

Each section is split into chunks of up to 1,000,000 entries.

A network storing [node annotations](janet.md#node-annotations) includes a fifth section following `nodeOfName`, `annotations`, containing one entry for each node and key pair. A file devoid of annotations omits this section entirely, and `.stat-file` and `.index-file` report the section only when it exists. A partial load and a manifest skip reading it, and the shard emitter does not carry it.

A network holding [value nodes](rdf-spec/literals.md), the nodes of RDF literals, includes one more section behind the annotations, `values`: the texts of its value nodes. A chunk of it holds the values of one datatype, up to 1,000,000 of them and up to 256 MiB of lexical forms, with the ids of their nodes, so the chunks follow the datatypes of the network and not a key range. A file without value nodes omits the section, and `.stat-file` and `.index-file` report it only when it exists. A partial load reads it and a manifest lists it as they do the four sections of the table, under the selector and the key `values`, and the shard emitter carries it for an index that lists it ([Storage](rdf-spec/storage.md#the-value-section)).

The two name sections are grouped by language and sorted within it: `nameOfNode` by node ID, `nodeOfName` by the name string. Their chunk boundaries are therefore key ranges, and a chunk can be located by its key.

The `left` and `right` sections are **not** sorted. They are written in the order the nodes stand in the in-memory map, which for an imported network is roughly the order in which they were created; only the adjacency list inside each entry is sorted. `left=0` thus means "the first million nodes that were created", not an ID range, and there is no way to tell from a node ID which adjacency chunk holds it — that is what a [node route index](#route-selectors) is for. The value nodes of a network stand behind all other nodes in both sections, in the order of their ids.

The header message records the number of chunks in each section (it is read by `.stat-file`). For example, the full Wikidata file has 984 left + 984 right + 204 nameOfNode + 204 nodeOfName = 2376 chunks; `wikidata-20260309-all-pruned-small.bin` contains 27 + 27 + 13 + 13 = 80 chunks.

### The Chunk Directory

Behind the header, every file generated by the engine includes a chunk directory: for each chunk within each section, including the annotations and the value section, it records the byte offset within the file, the length in bytes, and the number of entries. The header indicates the presence of this directory. It functions as an independent message, unpacked, so its size is determined exclusively by the number of chunks: a save operation writes it using zeros, then proceeds to write the chunks, and finally overlays the offsets, lengths, and entries on top of the zeros, all in a single pass over the graph. Each section is listed with its own set of chunks, meaning that a section introduced later into the format is accommodated within the directory without altering the existing structure.

A load believes the directory once it matches the file. The chunks must follow the header and the directory without any gap or overlap, concluding precisely where the file ends; each section must contain as many chunks as the header declares, and no chunk in the `left` or `right` section may hold more entries than a chunk can hold or than its bytes allow. An entry as the engine writes it takes at least four bytes, since neither of its two words, the node and the pointer to its adjacency, is zero, and the packed format spends at least two bytes on each non-zero word: a chunk therefore holds at most a quarter of its bytes in entries, which also sets the upper limit on what a file of a given size can make a load reserve. A chunk of the value section is held to the same two bounds for its values, of which each takes at least two bytes: the id of its node is a word that is not zero. The load verifies this before reserving any space, and then reserves the node map just once, for exactly the nodes held by the chunks it reads: all of them for a `.load`, those of the selected chunks for a `.load-partial`, regardless of whether the source is a local `.bin` or a manifest. The value nodes of a file are not among them. Their adjacency goes into an array of its own and never into the node map ([The Value Store](rdf-spec/literals.md#the-value-store)); they stand last in both adjacency sections and are as many as the value section has entries, so that many entries, counted from the end of each of the two sections, are left out of the reserve. The index that finds a literal by its content is reserved in the same step, for the values of the value chunks that the load reads. A file whose directory fails to match it is refused before the session’s network is discarded, and the message says what differs. A file cut short is the typical scenario, and it is detected before any chunk is processed. A file lacking a directory loads via the same reader and reserves nothing: the node map expands incrementally as the load inserts entries.

The directory sets three limits. A save writes it last, placing it in the space reserved behind the header, so `.save` and `.save-predicates` need a target capable of seeking back: a pipe is refused before the first byte is written. A load holds the directory against the file’s size, so a file containing a directory cannot be loaded from a pipe, which has no size, nor from a server that reports no size for it; a file lacking a directory is read from a pipe just as from any other file. Additionally, the directory itself may take up to four times the space that a save writes for the chunk counts in the header, since a later engine might list sections unknown to this one: a file whose directory claims more than that is refused before any data of that size is read.

### Chunk Index Semantics

Within each section, every chunk carries a `chunkIndex` that is **unique across the whole section** and equal to the chunk's sequential position in the file. The counter does **not** restart per language — the name sections continue counting across language boundaries. Thus, in `wikidata-20260309-all-pruned-small.bin`, the `wikidata` name chunks are assigned `nameOfNode` indices 0–7, while the `en` chunks are assigned 8–12.

This invariant matters for selection: it guarantees that the selector `nameOfNode=0` refers to exactly one chunk, regardless of which loading path you use (see [Implementation Invariants](#implementation-invariants)).

Two consequences are worth keeping in mind:

- Because `nameOfNode` is sorted by node ID and `nodeOfName` by name string, the same index in the two sections covers **different** sets. A node that appears in `nameOfNode` chunk 0 is not generally resolvable through `nodeOfName` chunk 0. In a view that loaded only one of the two directions this is visible directly: `.clist` walks `nodeOfName` and will list nodes for which `.node` — which reads `nameOfNode` — reports no name, and the other way round.
- Chunk indices are **file-local**. They are not guaranteed to be stable across regenerated `.bin` files, because chunk boundaries depend on map iteration order at save time.

## Inspecting a File Without Loading It

### `.stat-file`

Reports the chunk counts of a file by reading its header, and verifies whether the chunk directory matches the file:

```
zelph> .stat-file /path/to/file.bin
Serialized File Statistics:
------------------------
File: /path/to/file.bin
File Size: 2367565351 bytes
Left Chunks: 27
Right Chunks: 27
Name-of-Node Chunks: 13
Node-of-Name Chunks: 13
Total Chunks: 80
Chunk Directory: none
------------------------
(declared by the header; use .index-file to verify the chunks)
```

The line `Chunk Directory` says `matches the file`, or `does not match the file`, or `none` for a file lacking a directory, such as this one. Beneath `does not match the file` appears what differs, one line per difference: the first eight, followed by the count of the remaining ones. A file that is cut short does not match, and the subsequent line names the last chunk of the file, specifying the byte position where that chunk ends and the byte position where the file ends, regardless of where the file was cut.

### `.index-file`

Writes a JSON byte-offset index describing the header and every chunk:

```
zelph> .index-file /path/to/file.bin /tmp/index.json
Wrote byte-offset index to /tmp/index.json
```

The output records, for the header and each chunk, its byte offset and length within the `.bin` file:

```json
{
  "file": "/path/to/file.bin",
  "header": {"offset": 0, "length": 31},
  "left":       [{"chunkIndex":0,"offset":31,"length":128388733,"which":"left"}, ...],
  "right":      [...],
  "nameOfNode": [{"chunkIndex":0,"offset":...,"length":...,"lang":"wikidata"}, ...],
  "nodeOfName": [...]
}
```

A file with value nodes lists the chunks of its value section under a further key, `values`, each with the `datatype` of its values in place of a language. The range identified by the index as the header concludes at the onset of the first chunk, thus encompassing the chunk directory in the case of a file that includes one. This index serves as the foundation for building a manifest and emitting shard files. Note that `.index-file` must walk the entire packed stream to determine each chunk’s byte length, thus requiring several minutes on a large file. It holds each chunk against the chunk directory during the process: if a chunk is found at a different location, or has a different length, or a different number of entries than recorded in the directory, that is an error, and no index is written.

## Local Partial Loading

The simplest form loads the entire file in partial (read-only) mode. This and the following examples display just the command; the output generated by a partial load appears under [Example](#example):

```
zelph> .load-partial /path/to/file.bin
```

To load only specific chunks, pass selectors. Each takes a comma-separated list of chunk indices:

```
zelph> .load-partial /path/to/file.bin left=0,1,2 right=5,6,9,10
```

This loads left chunks 0, 1, 2 and right chunks 5, 6, 9, 10. Sections without a selector are loaded in full. To skip a section entirely, use `none` (or `-`):

```
zelph> .load-partial /path/to/file.bin left=0,1 right=none
```

To load only the header (probabilities and counters) without any payload:

```
zelph> .load-partial /path/to/file.bin meta-only
```

### Selector Reference

| Selector             | Effect                                                      |
| -------------------- | ----------------------------------------------------------- |
| `left=0,1,2`         | Load only left-adjacency chunks 0, 1, and 2                 |
| `right=5,6`          | Load only right-adjacency chunks 5 and 6                    |
| `nameOfNode=0,1`     | Load only name-of-node chunks 0 and 1 (alias: `name=`)      |
| `nodeOfName=0,1`     | Load only node-of-name chunks 0 and 1 (alias: `node-name=`) |
| `values=0,1`         | Load only chunks 0 and 1 of the value section               |
| `<section>=none`     | Skip that section entirely (also accepts `-`)               |
| _(selector omitted)_ | Load all chunks of that section                             |
| `meta-only`          | Load only the header; skip all chunk payloads               |

### Value Nodes in a Partial View

The statements over a value node stand in the adjacency sections, and its text stands in the value section. A view that holds the one without the other holds the node without its text: it prints as `"??"^^??`, a form that reads back as nothing, and the load says how many such nodes it left among those whose adjacency it read. No value node is created in a view that lacks a chunk of the section, because the view does not know the literals of that chunk, and a literal among them would get a second node; a literal whose chunk is loaded is found. A load that reads every chunk of the section creates value nodes as a whole network does ([Partial Views](rdf-spec/storage.md#partial-views)). A `.load-partial` of a `.bin` without `values=` reads them all; it reads none with `meta-only`, with a route selector it reads those that `values=` names, and through a manifest it reads those that the manifest lists, which may be fewer than the `.bin` holds.

The sequential loader reads a `.bin` from its start, and the value section stands last: a load that wants a chunk of it reads past every section ahead of it, also past those it was told to skip. A manifest reads the chunk at its offset.

### Example

```
zelph> .load-partial /path/to/wikidata-20260309-all-pruned-small.bin left=0 right=0 nameOfNode=0 nodeOfName=0
Auto-run has been disabled due to partial loading.
Partial loading: left chunks=1/27, right chunks=1/27,
nameOfNode chunks=1/13, nodeOfName chunks=1/13, skip_payload=false
...
String pool size after partial load: 1940990
WARNING: partial/incomplete graph loaded; reasoning, pruning, cleanup,
and destructive edits are blocked.
 Time needed for partial loading: …
zelph-> .stat
Network Statistics:
------------------------
Nodes: 1000000
RAM Usage: 1.2 GiB
Name-of-Node Entries by language:
  wikidata: 1000000
Node-of-Name Entries by language:
  wikidata: 1000000
Languages: 1
...
```

Because `nameOfNode=0` is a single section-global chunk, only one language's first chunk is loaded. To load the first chunk of each language, name both indices explicitly — in `wikidata-20260309-all-pruned-small.bin` the `en` names begin at chunk 8, so `nameOfNode=0,8` gives one chunk of each — or omit the selector to load all name chunks. The boundary is a property of the file, not a constant: use `.stat-file` to see how many name chunks it declares.

## Manifest-Based Loading

A **manifest** is a JSON file describing the chunk layout of a network: where each chunk is, how large it is, and optionally where to fetch it from. This unlocks two capabilities beyond direct `.bin` loading:

1. **Seek-based access** — zelph seeks directly to a chunk's byte offset instead of scanning the file sequentially. This is faster when reading only a few chunks from a large file.
2. **Sharded storage** — each chunk is stored as an individual file (a "shard"), locally or remotely. zelph fetches only the requested shards, caches them, and loads them.

### Minimal Seek-Based Manifest

The chunk arrays from `.index-file` can be restructured into a manifest by wrapping them in a `sections` object and adding a `source` object that points to the original `.bin`:

```json
{
  "source": {
    "binPath": "/path/to/file.bin",
    "headerLengthBytes": 31
  },
  "sections": {
    "left":       {"chunks": [{"chunkIndex": 0, "offset": 31, "length": 128388733}, ...]},
    "right":      {"chunks": [...]},
    "nameOfNode": {"chunks": [...]},
    "nodeOfName": {"chunks": [...]}
  }
}
```

`headerLengthBytes` comes from `header.length` in the index. Each chunk entry needs at minimum `chunkIndex`, `offset`, and `length`.

The manifest of a network with value nodes has a fifth entry under `sections`, `values`, with the chunks that the index lists under that key. The entry is optional: a manifest without it lists no chunk of the value section, and a load through it leaves the value nodes without their texts.

The `.bin` file’s chunk directory comes with its header, and a load checks the manifest against it before any loading. Every chunk referenced in the manifest must be one that the directory contains, with the length specified by the directory; a chunk that the load reads directly from the `.bin` file, as opposed to from a shard, must further have the `offset` specified by the directory. A manifest that does not meet this requirement, such as one made from the index of another file, is rejected with information about the discrepancies, and the session’s network stays as it was. Anything a manifest says beyond this is not compared: the path of a shard is accepted exactly as provided, and a manifest may list fewer chunks than the `.bin` file contains.

### Sharded Manifest (`zelph-hf-layout/v2`)

For sharded layouts, each chunk entry additionally carries an `objectPath` pointing to a separate file (a local path or a remote URL). When `objectPath` is present, zelph reads the chunk from that file instead of seeking into the source `.bin`:

```json
{
  "chunkIndex": 0,
  "length": 2336659915,
  "objectPath": "hf://datasets/acrion/zelph/wikidata-20260309-all/shards/left/chunk-000000.capnp-packed",
  "which": "left"
}
```

### Generating a Sharded Manifest

The helper script `tools/emit_zelph_hf_v2.py` (Python standard library only) consumes a `.bin` plus its `.index-file` JSON and writes a `zelph-hf-layout/v2` manifest together with one shard file per chunk:

```bash
python tools/emit_zelph_hf_v2.py \
  --bin /path/to/file.bin \
  --index /tmp/index.json \
  --output /tmp/file/file.hf-v2.json \
  --artifact-name file \
  --hf-root hf://datasets/<owner>/<dataset>
```

This writes an upload-ready artifact tree under `/tmp/file/`, mirroring the layout the manifest advertises below `<hf-root>/<artifact-name>/`:

```
/tmp/file/
  file.hf-v2.json          # the manifest
  artifact.index.json      # copy of the offset index, under its advertised name
  shards/
    left/chunk-000000.capnp-packed ...
    right/chunk-000000.capnp-packed ...
    nameOfNode/chunk-000000-wikidata.capnp-packed ...
    nodeOfName/chunk-000000-wikidata.capnp-packed ...
    values/chunk-000000.capnp-packed ...        # a network with value nodes
```

Shard filenames follow `chunk-<index>.capnp-packed` for the adjacency sections and the value section, and `chunk-<index>-<lang>.capnp-packed` for the name sections. Because the local tree mirrors the advertised layout, uploading `/tmp/file/` to the repo as `file` publishes exactly the paths referenced by the manifest; the tool prints the matching `hf upload` command. Overriding `--shard-root` breaks this mirror and requires manual path mapping at upload time (the tool warns in that case).

The manifest's `source.binPath` is advertised as `<hf-root>/<bin filename>` by default (override with `--bin-object-path`), so that pure-remote loads can fetch the `.bin` header without passing `source-bin=`. This assumes the source `.bin` is published at the repository root. A local copy of that file next to the tree is used automatically (see [Where a Chunk Is Read From](#where-a-chunk-is-read-from)); `source-bin=` is only needed for a `.bin` kept elsewhere.

### Using a Manifest

Pass the manifest JSON as the first argument to `.load-partial`. All selectors and `meta-only` work exactly as for direct `.bin` loading:

```
zelph> .load-partial /path/to/file.hf-v2.json left=0 right=0
```

Additional options for manifest mode:

| Option              | Effect                                                                        |
| ------------------- | ------------------------------------------------------------------------------ |
| `source-bin=<path>` | Override the `.bin` path in the manifest (used for the header)                |
| `shard-root=<path>` | Directory holding the shards, when they are **not** next to the manifest      |
| `manifest=<path>`   | Explicitly specify a manifest path (alternative to the first arg)             |

### Where a Chunk Is Read From

A chunk entry advertises an `objectPath`, which in the published artifacts is
an `hf://` URL. That URL says where the object lives in the repository — it
does not say that the network has to be used. zelph resolves it in this order
and takes the first hit:

1. the path as written, if it happens to be a local file;
2. relative to the **manifest's own directory** — an artifact tree keeps
   `shards/` next to the manifest, so a downloaded or freshly emitted tree
   resolves without any further option;
3. below `shard-root=`, if given;
4. the remote object, fetched with `curl` and cached.

Only step 4 touches the network, and it announces itself
(`Shard left-0 has no local copy; fetching …`). `shard-root=` is therefore
needed only when the shards were moved away from their manifest: a purely
local artifact never reaches the network, whether or not the selector is
given.

The `.bin` named in `source.binPath` follows the same rule: if a file of that
name exists next to the manifest or one directory above it (the layout of the
published repository, where the `.bin` sits at the root and the artifact tree
below it), the header is read from that file instead of over the network, and
`source-bin=` is not needed. Passing `source-bin=` remains the way to point at
a `.bin` kept somewhere else.

### A Chunk That Cannot Be Read

A chunk is read at its offset, so a manifest that reads chunks from its `.bin` needs a `.bin` that supports seeking: one that is not a regular file, such as a pipe, is refused before any loading.

After the load has begun, the session’s network is discarded, and a chunk whose bytes cannot be read as that chunk – such as a damaged one – ends the load. The message names the chunk and its location – either the `.bin` file and the offset or the shard – and says that the previous network is no longer available; `.new` starts over. A shard that is missing or that cannot be fetched ends the load as well, specifying the path or the transfer that failed.

In two cases the load reads the whole `.bin` from its start instead, and communicates this via the line `falling back to sequential bin load`: when a shard’s bytes cannot be read as its chunk, and for a chunk of a `.bin` that lacks a chunk directory, whose offset nothing has confirmed. Both require a `.bin` that is a regular file on this machine. A remote `.bin`, from which only the header range is fetched, cannot stand in for a chunk, and a chunk located at an offset confirmed by the chunk directory is precisely the same bytes that would be reached by reading the whole file.

## Hosting on Hugging Face

The published sharded datasets live under [acrion/zelph](https://huggingface.co/datasets/acrion/zelph). For each artifact, the repository contains the manifest, the section shards, and the offset index, laid out as:

```
<artifact>/
  <artifact>.hf-v2.json          # the manifest
  artifact.index.json            # the byte-offset index
  shards/
    left/chunk-000000.capnp-packed ...
    right/chunk-000000.capnp-packed ...
    nameOfNode/chunk-000000-wikidata.capnp-packed ...
    nodeOfName/chunk-000000-wikidata.capnp-packed ...
```

### Loading Directly from Hugging Face

Point `.load-partial` at the manifest's `hf://` URL and request the chunks you want:

```
zelph> .load-partial hf://datasets/acrion/zelph/wikidata-20260309-all/wikidata-20260309-all.hf-v2.json left=0
```

zelph resolves the `hf://` paths to their HTTPS download URLs, fetches the manifest, fetches each requested shard, and caches everything locally so repeated loads are fast. For remote loading, the header is fetched from the source `.bin` via `source.headerLengthBytes`, hence that field must be present in the manifest. The range brings the chunk directory along, and it is checked against the size of the remote object before any loading: a `.bin` missing bytes, or a range terminating within the directory, refuses the load while the session’s network is still there.

Remote cache entries are stored under a versioned `v2` directory (by default
`$TMPDIR/zelph-hf-cache/v2`). Manifest entries are revalidated through the
resolved object's ETag/repository revision before reuse. Shard and binary-range
entries are keyed by the same remote identity plus their byte range, so a
regenerated artifact cannot silently reuse ranges from an older dump. Set
`ZELPH_HF_CACHE_DIR` to choose another cache root. If metadata validation is
temporarily unavailable, zelph may reuse the most recently cached manifest for
that exact source URI and emits a warning. Payload objects require a validated
remote identity before reuse; use `shard-root=` for deliberate fully local or
offline loading.

The offline decision logic is covered by `src/test/test_hf_cache.cpp`. The
network regression helper
`dev_scripts/test_hf_cache_revalidation.sh [manifest-uri] [zelph-binary]
[cache-root]` populates a disposable cache, tampers with a cached manifest and
its ETag, and requires the next remote header-only load to refetch the manifest
and finish successfully. It does not modify the Hub or download a shard
payload. The offline diagnostic helper
`dev_scripts/test_hf_transfer_diagnostics.sh [zelph-binary] [cache-root]`
uses a fake curl timeout and requires a URI-specific probe diagnostic.

### Remote transfer limits and diagnostics

Remote metadata probes and payload downloads use bounded `curl` calls. A
probe has a connection deadline and a short total/retry budget. A payload has
the same connection deadline, a no-progress deadline, and a byte-aware overall
budget. The latter starts from a conservative per-host throughput estimate, so
larger requested ranges receive more time without allowing a stuck process to
wait indefinitely.

The program initiated by these calls is `curl`, which zelph requires to be present in the search path. Set `ZELPH_HF_CURL_BIN` to the name or path of an alternative program in order to start that one instead: a curl installed in a different location, or a program that accepts curl’s arguments and writes what curl would produce, just as the fake curl in the diagnostic helper above does. On Windows zelph starts the program directly, bypassing a command interpreter, so in that environment the variable must specify an executable. A batch file is not such a program: Windows executes it via `cmd.exe`, which reads the arguments according to its own rules.

Zelph records the completed call's operation, range, planned and received
bytes, cache state, remote identity, DNS/connect/TLS/first-byte/total timings,
average throughput, and outcome. A normal run prints only failures and slow
successful transfers. Set `ZELPH_HF_TRANSFER_LOG` to a file path to retain one
JSON-lines diagnostic record per call. The cache root retains a compact
per-host throughput estimate from meaningful payloads for future byte-aware
budgets.

The defaults can be tuned for unusual networks:

| Variable | Default | Meaning |
| --- | ---: | --- |
| `ZELPH_HF_CONNECT_TIMEOUT_SECONDS` | `15` | Maximum connection setup time per curl attempt. |
| `ZELPH_HF_PROBE_TIMEOUT_SECONDS` | `45` | Total retry budget for a metadata probe. |
| `ZELPH_HF_STALL_WINDOW_SECONDS` | `90` | Time below the minimum transfer rate before a payload is stalled. |
| `ZELPH_HF_MIN_PROGRESS_BYTES_PER_SECOND` | `1024` | Minimum sustained payload rate used for the stall check. |
| `ZELPH_HF_INITIAL_THROUGHPUT_BYTES_PER_SECOND` | `262144` | Initial per-host estimate before successful history exists. |

The first implementation uses curl's end-of-call metrics and its native
low-speed abort. It can classify a completed slow transfer and a curl-detected
stall, but it does not yet sample live byte progress. A monitored-subprocess
transport layer is the later extension for instantaneous throughput and exact
last-progress timestamps; its measurements will also inform shard sizing and
the planned progressive query/join executor.

If you have already downloaded the artifact (for example via
`huggingface-cli download`), address the **local** manifest instead of the
`hf://` one — the shards next to it are then read from disk and nothing goes
over the network:

```
zelph> .load-partial /local/wikidata-20260309-all-pruned-small/wikidata-20260309-all-pruned-small.hf-v2.json left=0 right=0
```

Only if the shards were separated from their manifest does the location have
to be spelled out:

```
zelph> .load-partial hf://datasets/acrion/zelph/wikidata-20260309-all/wikidata-20260309-all.hf-v2.json shard-root=/local/cache/wikidata-20260309-all-shards left=0 right=0
```

## Route Selectors

When a manifest advertises a **node route index** — a sidecar JSON that maps node IDs and names to the chunks containing them — you can select by node or name instead of by raw chunk index:

| Selector              | Effect                                                                       |
| --------------------- | ---------------------------------------------------------------------------- |
| `route-node=<id,...>` | Resolve node IDs to the left, right, and nameOfNode chunks that contain them |
| `route-name=<name>`   | Resolve a name to the nodeOfName chunk that contains it                      |
| `route-lang=<lang>`   | Language for the route-name lookup (required with `route-name`)              |

Route selectors require manifest mode and a manifest that advertises `nodeRouteIndex` support; they can be combined with explicit chunk selectors, and the two selections are unioned. A route names no chunk of the value section, so a routed load reads the value chunks that `values=` names and no other, and a value node that it routes to is in the view without its text unless the selector names its chunk.

```
zelph> .load-partial manifest.json route-node=1
zelph> .load-partial manifest.json route-name=A route-lang=wikidata
```

A node route and a name route answer different questions, and the difference is
not a limitation but the layout: `nameOfNode` is sorted by node ID, `nodeOfName`
by name string. `route-node` therefore selects adjacency and the node's own
name; `route-name` selects the one chunk in which that name can be found. A
name route alone gives a view in which the name resolves to a node ID while the
node carries no names — enough to route, not enough to display. Ask for both
when you want both.

Chunk selectors are file-local, and so are node IDs: both are assigned when the
`.bin` is written. `route-name` is the only selector that survives a
regenerated network, because names are the one identifier the graph carries
itself.

### The Sidecar Format

The route index is a JSON file listing, per section, which chunk holds which
keys. Nothing generates it yet, so it is written by whoever produces the
artifact:

```json
{
  "routing": {
    "left":       [{"chunkIndex": 0, "nodes": [11, 12]}],
    "right":      [{"chunkIndex": 0, "nodes": [11, 12]}],
    "nameOfNode": [{"chunkIndex": 0, "nodes": [11, 12]}],
    "nodeOfName": [{"chunkIndex": 0, "lang": "zelph", "names": ["alpha", "beta"]},
                   {"chunkIndex": 1, "lang": "de",    "names": ["alpha_de"]}]
  }
}
```

Every field shown is required for the entries of that section; an entry with a
missing `chunkIndex`, `nodes`, `lang` or `names` is an error rather than a
skipped line. Sections may be omitted entirely — a sidecar that only routes
names is valid. Listing only the keys that callers are expected to route by is
also valid, and is what keeps the sidecar small: a route selector that resolves
no chunk at all is reported as an error, so an incomplete index shows up as
such instead of loading a wrong subset.

The manifest points at the file and declares the capability:

```json
{
  "selectorModel": {"supportedOperations": ["header-probe", "selected-chunk-read", "node-route"]},
  "hfObjects": {"nodeRouteIndex": {"path": "hf://datasets/<owner>/<repo>/<artifact>/net.route.json"}}
}
```

`localPath` may be used instead of `path` for a purely local artifact. As for
the shards, an advertised remote path is resolved against the local tree first
(see [Where a Chunk Is Read From](#where-a-chunk-is-read-from)), so a
downloaded artifact routes without touching the network.

## Producing and Publishing Shards

The full pipeline that turns a `.bin` into a published, sharded artifact:

```bash
# 1. Materialise the network and write the canonical .bin.
#    The full dump needs ~224 GiB of RAM for this step.
zelph> .load /path/to/source-or-import
zelph-> .save /path/to/wikidata-20260309-all.bin

# 2. Build the byte-offset index.
zelph> .index-file /path/to/wikidata-20260309-all.bin /tmp/index.json

# 3. Emit the upload-ready artifact tree (manifest, index copy, shards).
python tools/emit_zelph_hf_v2.py \
  --bin /path/to/wikidata-20260309-all.bin \
  --index /tmp/index.json \
  --output /path/to/wikidata-20260309-all/wikidata-20260309-all.hf-v2.json \
  --artifact-name wikidata-20260309-all \
  --hf-root hf://datasets/acrion/zelph

# 4. Upload the artifact tree so that the repo paths match the manifest.
#    The local directory maps to the artifact name in the repo:
hf upload acrion/zelph /path/to/wikidata-20260309-all wikidata-20260309-all --repo-type dataset
```

The repository paths must match the `objectPath` values inside the manifest exactly; uploading the tree under a different repo prefix breaks every advertised URL. The tool prints the correct `hf upload` command after emitting the tree.

Because chunk indices are file-local, the manifest and shards belong together as one immutable artifact: a manifest is only valid for the exact `.bin` it was generated from.

## Implementation Invariants

Two invariants keep the loading paths consistent and the offsets correct. They are documented here so future changes do not silently break them.

### Section-global chunk index

The two partial loaders identify chunks differently: the sequential loader selects by a chunk's position in the stream, while the manifest/shard loader selects by the `chunkIndex` value stored in the chunk. These only agree if `chunkIndex` equals the stream position — that is, if it is unique within the section. The save path therefore assigns `chunkIndex` section-globally, continuing the counter across language boundaries in the name sections. A per-language restart would give several chunks the same index and make `nameOfNode=0` mean different things on the two paths.

### Byte offsets across multi-segment messages

A Cap'n Proto message can span multiple segments; the save path uses a 512 MiB first segment, so any chunk larger than that occupies several segments. The reader behind `.index-file` only touches a chunk's root struct (which lives in segment 0), so the remaining segments stay unread until the message reader is destroyed — the destructor then skips them to position the stream at the next message. Consequently, a chunk's byte length must be measured **after** the reader has been destroyed; measuring it earlier captures only the first segment and leaves a multi-gigabyte gap before the next chunk for large files. Small files happen to stay single-segment, which is why this only surfaces at full scale.

## Limitations

- A partial load is a read-only, incomplete view. Reasoning, pruning, cleanup, and destructive edits are blocked.
- Chunk selectors are file-local and are not guaranteed to be stable across regenerated `.bin` files.
- Remote source-bin loading depends on `source.headerLengthBytes` being present in the manifest, and for a `.bin` file that includes a chunk directory, the range must encompass the directory.
- Selecting a node in one section does not imply it is resolvable through the same index in another section, because the name sections are sorted by different keys.
- A view that lacks a chunk of the value section holds the value nodes of that chunk without their texts and creates no value node.

## Performance

What a manifest buys locally, measured on the published pruned artifact
(`wikidata-20260309-all-pruned-small`, 27 left chunks, 2.2 GiB) by loading its first
left chunk and nothing else, alternating the two commands over two rounds:

| Command                                                                             | Time            |
| ----------------------------------------------------------------------------------- | --------------- |
| `.load-partial …-pruned-small.bin left=0 right=none nameOfNode=none nodeOfName=none` | 2.79 s / 2.78 s |
| `.load-partial …-pruned-small.hf-v2.json left=0 right=none …` (shards on disk)       | 0.54 s / 0.52 s |

Both produce the same 1,000,000-node view. The difference is the packed stream:
the `.bin` path walks it from the beginning, the manifest path seeks — or, with
shards, opens one small file.

Observed timings for selective chunk access on the proof-of-concept artifact at [chbwa/zelph-sharded](https://huggingface.co/datasets/chbwa/zelph-sharded):

| Access method                   | Time   |
| ------------------------------- | ------ |
| Local explicit partial load     | ~0.16s |
| Remote HF explicit partial load | ~7.9s  |
| Remote HF routed partial load   | ~5.5s  |
| Sequential fallback (same data) | ~21s   |

Remote timings depend on network conditions; the local-shard path (`shard-root`) avoids network access entirely.

## Integration with External Tools

The partial-loading and manifest infrastructure is meant not only for the interactive REPL but also as a foundation for programmatic access. [SensibLaw](https://github.com/chboishabba/SensibLaw) (part of the [ITIR-suite](https://github.com/chboishabba/ITIR-suite)) uses zelph as a downstream reasoning engine: it ingests and structures source material with full provenance, then exports bounded graph slices for zelph to reason over. With sharded manifests, such tools can query specific parts of a zelph graph hosted on Hugging Face without loading the entire network locally.

## Acknowledgments

The partial-loading and sharding infrastructure — `.load-partial`, `.stat-file`, `.index-file`, chunk selection, manifest-based loading, route selectors, remote shard support, the standalone HF v2 shard emitter, and the sharded Hugging Face proof-of-concept — was contributed by [chboishabba](https://github.com/chboishabba). Many thanks for this substantial contribution.
