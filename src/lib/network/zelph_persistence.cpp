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

// Everything this file does is behind the guard, includes as well: under
// emscripten there is no Cap'n Proto and no file to read, and the translation
// unit is then empty on purpose.
#ifndef __EMSCRIPTEN__
    #include "io/chunk_directory.hpp"
    #include "io/zelph.capnp.h"
    #include "manifest_loader.hpp"
    #include "network.hpp"
    #include "serialization_layout.hpp"
    #include "zelph_impl.hpp"

    #include <ankerl/unordered_dense.h>
    #include <capnp/message.h>
    #include <capnp/serialize-packed.h>
    #include <kj/io.h>

    #include <algorithm>
    #include <atomic>
    #include <cerrno>
    #include <cstdint>
    #include <cstdio>
    #include <cstring>
    #include <exception>
    #include <filesystem>
    #include <memory>
    #include <mutex>
    #include <optional>
    #include <ostream>
    #include <shared_mutex>
    #include <stdexcept>
    #include <string>
    #include <string_view>
    #include <unordered_map>
    #include <utility>
    #include <vector>

    #if defined(_WIN32)
        #include <io.h>
    #else
        #include <unistd.h>
    #endif
#endif

using namespace zelph::network;

#ifndef __EMSCRIPTEN__
namespace
{
    // Reads the header of a .bin from `input` into `header` and says whether
    // it declares the presence of a chunk directory, which then stands next
    // in `input`. The header is copied so that its reader can be destroyed
    // before the directory is read: its destructor bypasses whatever remains
    // of the header, including any segment that nothing has read yet,
    // ensuring the directory is read starting from the point where the
    // header ends.
    bool read_header(zelph::io::CountingBufferedInputStream& input, const ::capnp::ReaderOptions& options, ::capnp::MallocMessageBuilder& header)
    {
        {
            ::capnp::PackedMessageReader reader(input, options);
            header.setRoot(reader.getRoot<ZelphImpl>());
        }
        return header.getRoot<ZelphImpl>().getChunkDirectory();
    }

    // The chunk directory located immediately after the header that
    // `header` holds, from a stream containing `readable_bytes` bytes
    // of the file.
    zelph::io::ChunkDirectory read_directory(zelph::io::CountingBufferedInputStream& input,
                                             ::capnp::MallocMessageBuilder&          header,
                                             const std::uint64_t                     readable_bytes)
    {
        return zelph::io::read_chunk_directory(input, input.bytes_read(), readable_bytes, zelph::io::declared_chunks(header.getRoot<ZelphImpl>().asReader()));
    }

    // The size of a local file, or none when the file system indicates no
    // size, as with a pipe, which possesses no size until it is read to
    // completion.
    std::optional<std::uint64_t> local_file_size(const std::string& filename)
    {
        std::error_code      error;
        const std::uintmax_t size = std::filesystem::file_size(filename, error);
        if (error) return std::nullopt;
        return size;
    }

    zelph::io::DirectoryRefusal directory_refusal(const std::string& filename, const std::vector<std::string>& deviations)
    {
        return zelph::io::DirectoryRefusal("Refused to load '" + filename + "': its chunk directory does not match the file (truncated or damaged): "
                                           + zelph::io::describe_deviations(deviations));
    }

    // A local file possessing a chunk directory yet lacking a size, such as a
    // pipe: the directory is checked against the file's actual size.
    zelph::io::DirectoryRefusal unknown_size_refusal(const std::string& filename)
    {
        return zelph::io::DirectoryRefusal("Refused to load '" + filename
                                           + "': the size of the file cannot be determined (it is not a regular file), so its chunk directory cannot be checked");
    }

    // The header of a local .bin and its associated chunk directory, which
    // has to match the file. A file whose directory fails to match is
    // rejected before the caller discards the session's graph, saying what
    // contradicts it, and so is a file with a directory whose size cannot be
    // ascertained. The size is requested only after the header declares the
    // presence of a directory: a file lacking one loads from a pipe.
    std::optional<zelph::io::ChunkDirectory> read_checked_header(const std::string&                      filename,
                                                                 zelph::io::CountingBufferedInputStream& input,
                                                                 const ::capnp::ReaderOptions&           options,
                                                                 ::capnp::MallocMessageBuilder&          header)
    {
        if (!read_header(input, options, header)) return std::nullopt;

        const std::optional<std::uint64_t> file_size = local_file_size(filename);
        if (!file_size) throw unknown_size_refusal(filename);

        zelph::io::ChunkDirectory directory;
        try
        {
            directory = read_directory(input, header, *file_size);
        }
        catch (const zelph::io::DirectoryUnreadable& e)
        {
            throw directory_refusal(filename, {e.what()});
        }
        const auto deviations = zelph::io::directory_deviations(directory, zelph::io::declared_chunks(header.getRoot<ZelphImpl>().asReader()), *file_size);
        if (!deviations.empty()) throw directory_refusal(filename, deviations);
        return directory;
    }

    // What an exception says. For an exception originating from kj, this
    // is its description: its what() carries a C++ source location and a
    // stack trace as well, neither of which belongs in a message
    // concerning a file.
    std::string description_of(const std::exception& e)
    {
        if (const auto* const from_kj = dynamic_cast<const kj::Exception*>(&e)) return from_kj->getDescription().cStr();
        return e.what();
    }

    // Whether a load via a manifest reads a chunk from a shard of its own,
    // as occurs for a chunk whose object path is provided by a v2 or v3
    // manifest, rather than from the .bin.
    bool read_from_shard(const detail::ManifestDescription& manifest, const detail::ManifestChunkRef& ref)
    {
        return (manifest.is_v2 || manifest.is_v3) && !ref.object_path.empty();
    }

    // What a manifest asserts that the chunk directory of its .bin does not
    // state: a chunk absent from the directory, a chunk with a different
    // length, or, for a chunk the load reads from the .bin, a different
    // offset. A manifest is made from the index of a single file and
    // applies exclusively to that file. One that lists fewer chunks than
    // the file contains, down to none in the case of a header-only load,
    // conveys nothing that conflicts with the directory.
    std::vector<std::string> manifest_deviations(const detail::ManifestDescription& manifest, const zelph::io::ChunkDirectory& directory)
    {
        std::vector<std::string> deviations;
        const auto               compare = [&](const detail::ManifestSection& section, const FileSection kind)
        {
            const auto        id     = static_cast<std::uint16_t>(kind);
            const auto* const chunks = directory.find(kind);
            const std::size_t listed = chunks == nullptr ? 0 : chunks->size();
            for (const auto& ref : section.chunks)
            {
                const std::string name = zelph::io::chunk_name(id, ref.chunk_index);
                if (ref.chunk_index >= listed)
                {
                    deviations.push_back("the manifest lists " + name + ", which the directory does not");
                    continue;
                }

                const zelph::io::DirectoryChunk& chunk = (*chunks)[ref.chunk_index];
                if (ref.length != chunk.length)
                {
                    deviations.push_back("the manifest gives " + name + " " + std::to_string(ref.length) + " bytes, the directory "
                                         + std::to_string(chunk.length));
                }
                if (read_from_shard(manifest, ref)) continue;
                if (!ref.has_source_offset)
                {
                    deviations.push_back("the manifest gives " + name + " no offset, the directory places it at byte " + std::to_string(chunk.offset));
                }
                else if (ref.source_offset != chunk.offset)
                {
                    deviations.push_back("the manifest places " + name + " at byte " + std::to_string(ref.source_offset) + ", the directory at byte "
                                         + std::to_string(chunk.offset));
                }
            }
        };
        compare(manifest.left, FileSection::LEFT);
        compare(manifest.right, FileSection::RIGHT);
        compare(manifest.name_of_node, FileSection::NAME_OF_NODE);
        compare(manifest.node_of_name, FileSection::NODE_OF_NAME);
        compare(manifest.values, FileSection::VALUES);
        return deviations;
    }

    // A load reads a section in its entirety when its selection is null.
    constexpr const detail::chunk_selector* whole_section = nullptr;

    // The entries of each chunk of an adjacency section that go into the
    // node map, which a load reserves the map for: those the directory
    // records, less the value nodes, which stand last in the section and
    // are as many as the value section has entries
    // (node_map_sizing::without_value_nodes).
    std::vector<std::uint64_t> map_entries(const zelph::io::ChunkDirectory& directory, const FileSection section)
    {
        std::uint64_t values = 0;
        for (const std::uint64_t entries : directory.entries(FileSection::VALUES))
            values += entries;
        return node_map_sizing::without_value_nodes(directory.entries(section), values);
    }

    // The values held by the chunks of the value section that a load reads,
    // as the directory records them: what the load reserves the content
    // index of the value store for.
    std::uint64_t value_entries(const zelph::io::ChunkDirectory& directory, const detail::chunk_selector* const selected)
    {
        std::uint64_t               values  = 0;
        const std::vector<uint64_t> entries = directory.entries(FileSection::VALUES);
        for (std::size_t chunk = 0; chunk < entries.size(); ++chunk)
        {
            if (selected == nullptr || selected->count(static_cast<std::uint32_t>(chunk)) == 1) values += entries[chunk];
        }
        return values;
    }

    // How a load refuses a chunk of the value section whose content it
    // cannot take.
    std::runtime_error value_chunk_refusal(const std::uint32_t index, const std::string& reason)
    {
        return std::runtime_error("The file holds " + zelph::io::chunk_name(static_cast<std::uint16_t>(FileSection::VALUES), index) + " in a form that cannot be loaded: " + reason);
    }
}
#endif

#ifndef __EMSCRIPTEN__
std::string Zelph::Impl::pidx_path(const Node predicate) const
{
    return _pidx_base + ".pidx." + std::to_string(predicate);
}
#endif

#ifndef __EMSCRIPTEN__
bool Zelph::Impl::try_load_pidx(const Node predicate, std::vector<IndexPair>& out) const
{
    if (!pidx_io_allowed(predicate))
        return false;

    const std::string path = pidx_path(predicate);
    FILE*             file = fopen(path.c_str(), "rb");
    if (!file) return false;

    bool ok = false;
    try
    {
        detail::PidxHeader h{};
        if (fread(&h, sizeof(h), 1, file) == 1
            && std::memcmp(h.magic, "ZPIX", 4) == 0
            && h.version == detail::pidx_version
            && h.predicate == predicate
            && h.node_count == _pidx_node_count
            && h.last == _pidx_last
            && h.last_var == _pidx_last_var
            && h.literal_counter == _pidx_literal_counter
            && h.value_node_count == _pidx_value_node_count)
        {
            out.resize(h.pair_count);
            ok = h.pair_count == 0
              || fread(out.data(), sizeof(IndexPair), h.pair_count, file) == h.pair_count;
        }
    }
    catch (...)
    {
        ok = false;
    }
    fclose(file);

    if (ok)
    {
        emit(io::OutputChannel::Diagnostic,
             "Loaded adjacency index from " + path + " (" + std::to_string(out.size()) + " edges).");
    }
    else
    {
        out.clear();
    }
    return ok;
}
#endif

#ifndef __EMSCRIPTEN__
void Zelph::Impl::try_save_pidx(const Node predicate, const std::vector<IndexPair>& pairs) const
{
    if (!pidx_io_allowed(predicate))
        return;

    const std::string path = pidx_path(predicate);
    FILE*             file = fopen(path.c_str(), "wb");
    if (!file)
    {
        emit(io::OutputChannel::Diagnostic, "Could not write adjacency index sidecar: " + path);
        return;
    }

    detail::PidxHeader h{};
    std::memcpy(h.magic, "ZPIX", 4);
    h.version          = detail::pidx_version;
    h.predicate        = predicate;
    h.node_count       = _pidx_node_count;
    h.last             = _pidx_last;
    h.last_var         = _pidx_last_var;
    h.literal_counter  = _pidx_literal_counter;
    h.value_node_count = _pidx_value_node_count;
    h.pair_count       = pairs.size();

    const bool ok = fwrite(&h, sizeof(h), 1, file) == 1
                 && (pairs.empty()
                     || fwrite(pairs.data(), sizeof(IndexPair), pairs.size(), file) == pairs.size());
    fclose(file);

    if (ok)
    {
        emit(io::OutputChannel::Diagnostic,
             "Saved adjacency index to " + path + " (" + std::to_string(pairs.size()) + " edges).");
    }
    else
    {
        emit(io::OutputChannel::Diagnostic, "Failed to write adjacency index sidecar: " + path);
        std::remove(path.c_str());
    }
}
#endif

#ifndef __EMSCRIPTEN__
// `listed_by_manifest` says where `chunkCount` comes from: a load through a
// manifest reads the chunks that the manifest lists, which may be fewer than
// the .bin holds, down to none of a section, and the refusal names the
// manifest then and not the file.
void Zelph::Impl::validate_chunk_selector(const detail::chunk_selector& selection, uint32_t chunkCount, const char* label, const bool listed_by_manifest)
{
    for (uint32_t index : selection)
    {
        if (index >= chunkCount)
        {
            throw std::runtime_error(std::string("Requested ")
                                     + label
                                     + " chunk "
                                     + std::to_string(index)
                                     + (listed_by_manifest ? " but the manifest only lists " : " but the file only has ")
                                     + std::to_string(chunkCount)
                                     + " chunks"
                                     + (listed_by_manifest ? " of that section" : ""));
        }
    }
}
#endif

#ifndef __EMSCRIPTEN__
void Zelph::Impl::clear_loaded_state()
{
    invalidate_predicate_index();
    invalidate_relation_type_set();
    forget_clusters();
    note_load();
    Zelph::advance_content_epoch();

    // The fact-path stores describe the graph that is discarded here, and
    // they stay armed for the one the load reads: its nodes do not undergo
    // a fact() call, so until the file's record of the variable store is
    // entered (loadSmallData), the stores do not speak for them. Taken
    // before the adjacency locks below, as every writer of the stores takes
    // them.
    {
        std::unique_lock lock(_template_vars_mtx);
        _template_vars.clear();
        _rule_text_vars.clear();
        _rule_text_vars_any.store(false, std::memory_order_release);
    }
    {
        std::unique_lock lock(_genuine_mtx);
        _genuine.clear();
    }
    std::uint8_t complete = stores_complete;
    _template_vars_mode.compare_exchange_strong(complete, stores_partial, std::memory_order_acq_rel);
    _loaded_set_patterns.store(false, std::memory_order_release);
    _has_template_collections.store(false, std::memory_order_release);
    _loaded_kinds_unknown = true;
    // What the load leaves is a view until the file has been read in its
    // entirety.
    _loaded_view = true;

    // The rows that the session registered go with the graph they mapped
    // into, just as the registry of imported modules does: the file brings
    // the rows through which its own nodes were mapped (loadSmallData),
    // and a module imported after the load registers its rows once more.
    reset_namespaces();

    std::unique_lock<std::shared_mutex> lock_left(_smtx_left);
    std::unique_lock<std::shared_mutex> lock_right(_smtx_right);
    std::unique_lock<std::shared_mutex> lock_weights(_mtx_weights);
    std::unique_lock<std::shared_mutex> lock_node_name(_mtx_node_of_name);
    std::unique_lock<std::shared_mutex> lock_name_node(_mtx_name_of_node);

    _nodes.clear();
    clear_values();
    _absent_left   = 0;
    _absent_right  = 0;
    _load_buckets  = _nodes.bucket_count();
    _load_reserved = 0;
    _load_growths  = 0;
    _weights.clear();
    _name_of_node.clear();
    _node_of_name.clear();
    _string_pool.clear();
    _label_index.clear();
    _older_rule_literals.clear();
    _older_negations = false;
    _names_loaded_partially.store(false, std::memory_order_relaxed);

    std::unique_lock<std::shared_mutex> lock_set_patterns(_set_patterns_mtx);
    _set_patterns.clear();
    _has_set_patterns.store(false, std::memory_order_release);
    // A file that has been loaded may include a fact involving multiple
    // objects for any predicate (Zelph::may_hold_wider_statements), unless
    // its header carries the record (loadSmallData).
    reset_wider_predicates(true);

    std::unique_lock<std::shared_mutex> lock_opaque(_opaque_mtx);
    _opaque_predicates.clear();
    _has_opaque_predicates.store(false, std::memory_order_release);

    std::unique_lock<std::shared_mutex> lock_annotations(_mtx_annotations);
    _annotations.clear();
    _has_annotations.store(false, std::memory_order_release);
}
#endif

#ifndef __EMSCRIPTEN__
void Zelph::Impl::loadSmallData(const ZelphImpl::Reader& impl)
{
    #ifdef CLEAR_ON_LOAD
    _weights.clear();
    #endif
    for (auto p : impl.getProbabilities())
    {
        _weights[p.getHash()] = static_cast<long double>(p.getProb());
    }
    _last     = impl.getLast();
    _last_var = impl.getLastVar();

    // The literal counter of the file bounds the ids of its value nodes,
    // and the loaded network numbers its own from it. Until the load has
    // read every chunk of the value section, the graph lacks texts of the
    // file, and no value node is created in it. The counter itself is
    // taken as the header gives it: nothing in the file says what it ought
    // to be.
    begin_value_load(impl.getLiteralCounter(), impl.getValueChunkCount());

    // The session that saved the network recorded the predicates for which
    // it might hold a fact involving multiple objects, and the file
    // preserves that record. Absent this knowledge, each load presumed such
    // a fact for every predicate, causing a statement inside a condition to
    // be interpreted via facts that could state it with multiple objects:
    // `.explain` of the documentation's polynomial identity performed
    // tenfold the work of the session that saved the network and ran out of
    // its budget. A file lacking the record, written before its existence,
    // continues to be read in this manner (clear_loaded_state).
    if (impl.hasWiderStatementPredicates())
    {
        std::unordered_set<Node> marked;
        for (const Node predicate : impl.getWiderStatementPredicates())
            marked.insert(predicate);
        reset_wider_predicates(false, marked);
    }

    // The rows of the namespace table via which the nodes of the file were
    // mapped are reinstated in the table, ensuring an IRI names the node it
    // named in the session that saved the file.
    if (impl.hasNamespaceRows())
    {
        std::vector<NamespaceRow> rows;
        for (const auto row : impl.getNamespaceRows())
            rows.push_back({row.getNamespace().cStr(), row.getLanguage().cStr(), row.getNamePrefix().cStr(), row.getPattern().cStr()});
        enter_recorded_namespaces(std::move(rows));
    }

    if (impl.hasPatternKinds())
    {
        const auto kinds = impl.getPatternKinds();
        _has_template_collections.store(kinds.getRuleCollections(), std::memory_order_release);
        _loaded_set_patterns.store(kinds.getSetPatterns(), std::memory_order_release);
        _loaded_kinds_unknown = false;
    }

    // The template-variable store the saving session maintained, complete
    // for every node in the file: once entered, it answers for the loaded
    // nodes just as it does for those that fact() writes henceforth, and
    // the store becomes complete once more. It describes the node ids of
    // the file, regardless of which of its chunks the load reads. Without
    // it, the variable store held none of the loaded rules, and the readers
    // that enumerate it (Zelph::unasserted_snapshot:
    // `.list-predicate-usage` and the closures among them) counted their
    // patterns as data.
    if (impl.hasVariableRecord() && _template_vars_mode.load(std::memory_order_acquire) == stores_partial)
    {
        const auto record = impl.getVariableRecord();
        {
            std::unique_lock lock(_template_vars_mtx);
            _template_vars.reserve(record.getNodes().size());
            for (const auto entry : record.getNodes())
            {
                auto vars = std::make_shared<std::unordered_set<Node>>();
                for (const Node v : entry.getVariables())
                    vars->insert(v);
                _template_vars.insert_or_assign(entry.getNode(), std::shared_ptr<const std::unordered_set<Node>>(std::move(vars)));
            }
            for (const Node nd : record.getRuleText())
                _rule_text_vars.insert(nd);
            _rule_text_vars_any.store(!_rule_text_vars.empty(), std::memory_order_release);
        }
        _template_vars_mode.store(stores_complete, std::memory_order_release);
    }
}
#endif

#ifndef __EMSCRIPTEN__
void Zelph::Impl::loadLeftRightChunks(kj::BufferedInputStream& bufferedInput, const ::capnp::ReaderOptions& options, uint32_t leftChunkCount, uint32_t rightChunkCount, const detail::chunk_selector* leftSelection, const detail::chunk_selector* rightSelection)
{
    #ifdef CLEAR_ON_LOAD
    _nodes.clear();
    _absent_left  = 0;
    _absent_right = 0;
    #endif
    for (uint32_t chunkIdx = 0; chunkIdx < leftChunkCount; ++chunkIdx)
    {
        ::capnp::PackedMessageReader chunkMessage(bufferedInput, options);
        auto                         chunk = chunkMessage.getRoot<AdjChunk>();
        if (chunk.getWhich() != "left" || chunk.getChunkIndex() != chunkIdx)
        {
            throw std::runtime_error("Invalid left chunk order");
        }
        const bool shouldLoad = leftSelection == nullptr || leftSelection->count(chunkIdx) == 1;
        if (shouldLoad)
        {
            for (auto pair : chunk.getPairs())
            {
                adjacency_set adj;
                for (auto n : pair.getAdj())
                {
                    adj.insert(n);
                }
                load_left(pair.getNode(), std::move(adj));
            }
        }
    #ifndef NDEBUG
        io::OutputStream(_output, io::OutputChannel::Diagnostic, true) << "Loaded left chunk " << chunkIdx + 1 << "/" << leftChunkCount << ", current left size=" << _nodes.size() + _value_nodes_live - _absent_left;
    #else
        io::OutputStream(_output, io::OutputChannel::Diagnostic, false) << "." << std::flush;
    #endif
    }
    #ifdef NDEBUG
    io::OutputStream(_output, io::OutputChannel::Diagnostic, false) << std::endl;
    #endif

    for (uint32_t chunkIdx = 0; chunkIdx < rightChunkCount; ++chunkIdx)
    {
        ::capnp::PackedMessageReader chunkMessage(bufferedInput, options);
        auto                         chunk = chunkMessage.getRoot<AdjChunk>();
        if (chunk.getWhich() != "right" || chunk.getChunkIndex() != chunkIdx)
        {
            throw std::runtime_error("Invalid right chunk order");
        }
        const bool shouldLoad = rightSelection == nullptr || rightSelection->count(chunkIdx) == 1;
        if (shouldLoad)
        {
            for (auto pair : chunk.getPairs())
            {
                adjacency_set adj;
                for (auto n : pair.getAdj())
                {
                    adj.insert(n);
                }
                load_right(pair.getNode(), std::move(adj));
            }
        }
    #ifndef NDEBUG
        io::OutputStream(_output, io::OutputChannel::Diagnostic, true) << "Loaded right chunk " << chunkIdx + 1 << "/" << rightChunkCount << ", current right size=" << _nodes.size() + _value_nodes_live - _absent_right;
    #else
        io::OutputStream(_output, io::OutputChannel::Diagnostic, false) << "." << std::flush;
    #endif
    }
    #ifdef NDEBUG
    io::OutputStream(_output, io::OutputChannel::Diagnostic, false) << std::endl;
    #endif
}
#endif

#ifndef __EMSCRIPTEN__
void Zelph::Impl::loadNameOfNodeChunks(kj::BufferedInputStream& bufferedInput, const ::capnp::ReaderOptions& options, uint32_t nameOfNodeChunkCount, const detail::chunk_selector* selection)
{
    #ifdef CLEAR_ON_LOAD
    _name_of_node.clear();
    _string_pool.clear();
    #endif
    for (uint32_t i = 0; i < nameOfNodeChunkCount; ++i)
    {
        ::capnp::PackedMessageReader chunkMessage(bufferedInput, options);
        auto                         chunk      = chunkMessage.getRoot<NameChunk>();
        const bool                   shouldLoad = selection == nullptr || selection->count(i) == 1;
        if (shouldLoad)
        {
            std::string lang = chunk.getLang();
            auto&       map  = _name_of_node[lang];
            for (auto pair : chunk.getPairs())
            {
                try
                {
                    std::string_view sv = _string_pool.intern(pair.getValue());
                    map[pair.getKey()]  = sv;
                }
                catch (...)
                {
                    std::string_view sv = _string_pool.intern("?");
                    map[pair.getKey()]  = sv;
                    io::OutputStream(_output, io::OutputChannel::Error, true) << "Error converting UTF-8 to string for name_of_node key " << pair.getKey();
                }
            }
        }
    #ifndef NDEBUG
        io::OutputStream(_output, io::OutputChannel::Diagnostic, true) << "Loaded name_of_node chunk " << i + 1 << "/" << nameOfNodeChunkCount;
    #else
        io::OutputStream(_output, io::OutputChannel::Diagnostic, false) << "." << std::flush;
    #endif
    }
    #ifdef NDEBUG
    io::OutputStream(_output, io::OutputChannel::Diagnostic, false) << std::endl;
    #endif
}
#endif

#ifndef __EMSCRIPTEN__
void Zelph::Impl::loadNodeOfNameChunks(kj::BufferedInputStream& bufferedInput, const ::capnp::ReaderOptions& options, uint32_t nodeOfNameChunkCount, const detail::chunk_selector* selection)
{
    #ifdef CLEAR_ON_LOAD
    _node_of_name.clear();
    #endif
    for (uint32_t i = 0; i < nodeOfNameChunkCount; ++i)
    {
        ::capnp::PackedMessageReader chunkMessage(bufferedInput, options);
        auto                         chunk      = chunkMessage.getRoot<NodeNameChunk>();
        const bool                   shouldLoad = selection == nullptr || selection->count(i) == 1;
        if (shouldLoad)
        {
            std::string lang = chunk.getLang();
            auto&       map  = _node_of_name[lang];
            for (auto pair : chunk.getPairs())
            {
                try
                {
                    std::string_view sv = _string_pool.intern(pair.getKey());
                    map[sv]             = pair.getValue();
                }
                catch (...)
                {
                    std::string_view sv = _string_pool.intern("?");
                    map[sv]             = pair.getValue();
                    io::OutputStream(_output, io::OutputChannel::Error, true) << "Error converting UTF-8 to string for node_of_name value " << pair.getValue();
                }
            }
        }
    #ifndef NDEBUG
        io::OutputStream(_output, io::OutputChannel::Diagnostic, true) << "Loaded node_of_name chunk " << i + 1 << "/" << nodeOfNameChunkCount;
    #else
        io::OutputStream(_output, io::OutputChannel::Diagnostic, false) << "." << std::flush;
    #endif
    }
    #ifdef NDEBUG
    io::OutputStream(_output, io::OutputChannel::Diagnostic, false) << std::endl;
    #endif
}
#endif

#ifndef __EMSCRIPTEN__
// Read by a whole-file load after the name sections; a partial load halts
// before them. The store is vacant at this point (clear_loaded_state), and the
// file holds each key of a node exactly once, with distinct values.
void Zelph::Impl::loadAnnotationChunks(kj::BufferedInputStream& bufferedInput, const ::capnp::ReaderOptions& options, const uint32_t annotationChunkCount)
{
    std::unique_lock<std::shared_mutex> lock(_mtx_annotations);
    // Raised before the first entry is stored: each reader and each removal
    // returns immediately on a false flag, so a false flag must signify an
    // empty store. A chunk that encounters failure after prior readings
    // retains the previously read entries in the store, just as it
    // preserves earlier sections within the graph, and the flag continues
    // to describe those entries.
    if (annotationChunkCount != 0) _has_annotations.store(true, std::memory_order_release);
    for (uint32_t i = 0; i < annotationChunkCount; ++i)
    {
        ::capnp::PackedMessageReader chunkMessage(bufferedInput, options);
        for (const auto entry : chunkMessage.getRoot<AnnotationChunk>().getEntries())
        {
            const auto key    = entry.getKey();
            auto&      values = _annotations[entry.getNode()][std::string(key.cStr(), key.size())];
            for (const auto value : entry.getValues())
                values.emplace_back(value.cStr(), value.size());
        }
    }
    _has_annotations.store(!_annotations.empty(), std::memory_order_release);
}
#endif

#ifndef __EMSCRIPTEN__
// Reads past the annotation chunks, which a partial load leaves out, to the
// value section behind them: the stream is sequential.
void Zelph::Impl::skipAnnotationChunks(kj::BufferedInputStream& bufferedInput, const ::capnp::ReaderOptions& options, const uint32_t annotationChunkCount)
{
    for (uint32_t i = 0; i < annotationChunkCount; ++i)
    {
        ::capnp::PackedMessageReader chunkMessage(bufferedInput, options);
    }
}
#endif

#ifndef __EMSCRIPTEN__
// Enters the values of one chunk of the value section into the value store,
// each under the id the file holds for it, which keeps the statements over
// it valid: the adjacency sections name the node by that id. The content
// index is not in the file and is built here, value by value.
//
// The chunk is held to what a save writes, since the numbers it gives are
// positions: in the text of the chunk, among its tags, and, through the
// sequence number of a node, in the records of the store. A chunk that says
// otherwise is refused, and it is refused as a whole, before its first value
// is entered: a chunk that fails on its last number leaves the store without
// any of its values, where a value entered ahead of the check would stand
// there with the text that a wrong number gave it. What only the store can
// tell is refused while the values are entered, and leaves those before it:
// a node the store already holds a value for, a literal that another node
// holds, a table or a text that the store has no room for.
void Zelph::Impl::loadValueChunk(const ValueChunk::Reader& chunk)
{
    const uint32_t index   = chunk.getChunkIndex();
    const auto     refusal = [index](const std::string& reason)
    { return value_chunk_refusal(index, reason); };

    const auto             nodes = chunk.getNodes();
    const auto             ends  = chunk.getEnds();
    const auto             text  = chunk.getText();
    const auto             tags  = chunk.getTags();
    const auto             tagOf = chunk.getTagIndex();
    const std::string_view datatype(chunk.getDatatype().cStr(), chunk.getDatatype().size());
    const bool             tagged = datatype == ValueStore::lang_string;

    if (datatype.empty()) throw refusal("it names no datatype");
    if (nodes.size() > serialization::chunk_entries)
        throw refusal("it holds " + std::to_string(nodes.size()) + " values, more than a chunk holds (" + std::to_string(serialization::chunk_entries) + ")");
    if (text.size() > serialization::value_chunk_text_bytes)
        throw refusal("it holds " + std::to_string(text.size()) + " bytes of lexical forms, more than a chunk holds (" + std::to_string(serialization::value_chunk_text_bytes) + ")");
    if (ends.size() != nodes.size())
        throw refusal("it holds " + std::to_string(nodes.size()) + " nodes and the ends of " + std::to_string(ends.size()) + " lexical forms");
    if (tagged && tagOf.size() != nodes.size())
        throw refusal("its values are language-tagged strings, and it names the tags of " + std::to_string(tagOf.size()) + " of its " + std::to_string(nodes.size()) + " nodes");
    if (!tagged && (tags.size() != 0 || tagOf.size() != 0))
        throw refusal("it holds language tags, which only a chunk of the datatype <" + std::string(ValueStore::lang_string) + "> does");

    for (const auto tag : tags)
    {
        const std::string_view written(tag.cStr(), tag.size());
        if (written.empty() || std::any_of(written.begin(), written.end(), [](const char c)
                                           { return c >= 'A' && c <= 'Z'; }))
            throw refusal("the language tag \"" + std::string(written) + "\" is not one a value node keeps, which is in lowercase and not empty");
    }

    std::unique_lock<std::shared_mutex> lock_values(_smtx_values);
    {
        const std::uint64_t counter  = _values.counter();
        std::uint64_t       begin    = 0;
        Node                previous = 0;
        for (::capnp::uint i = 0; i < nodes.size(); ++i)
        {
            const Node id = nodes[i];
            if (!is_literal(id)) throw refusal("it holds node " + std::to_string(id) + ", whose id is not of the class of value nodes");
            if ((id & ValueStore::id_payload) >= counter)
                throw refusal("it holds node " + std::to_string(id) + " with the sequence number " + std::to_string(id & ValueStore::id_payload) + ", but the header gives "
                              + std::to_string(counter) + " as the literal counter, below which every value node of a file lies");
            if (i != 0 && id <= previous) throw refusal("node " + std::to_string(id) + " does not follow node " + std::to_string(previous) + " in ascending order");
            previous = id;

            const std::uint64_t end = ends[i];
            if (end < begin || end > text.size())
                throw refusal("the lexical form of node " + std::to_string(id) + " ends at byte " + std::to_string(end) + " of a text of " + std::to_string(text.size())
                              + " bytes, and the one before it at byte " + std::to_string(begin));
            begin = end;

            if (tagged && tagOf[i] >= tags.size())
                throw refusal("node " + std::to_string(id) + " names tag " + std::to_string(tagOf[i]) + " of the " + std::to_string(tags.size()) + " the chunk holds");
        }
        if (begin != text.size())
            throw refusal("its text has " + std::to_string(text.size()) + " bytes, and its lexical forms end at byte " + std::to_string(begin));
    }

    try
    {
        const std::uint32_t datatype_index = _values.datatype_index(datatype);

        std::vector<std::uint32_t> tag_indices;
        tag_indices.reserve(tags.size());
        for (const auto tag : tags)
            tag_indices.push_back(_values.tag_index(std::string_view(tag.cStr(), tag.size())));

        std::uint64_t begin = 0;
        for (::capnp::uint i = 0; i < nodes.size(); ++i)
        {
            const std::uint64_t end = ends[i];
            load_value(nodes[i], datatype_index, tagged ? tag_indices[tagOf[i]] : 0, std::string_view(reinterpret_cast<const char*>(text.begin()) + begin, static_cast<std::size_t>(end - begin)));
            begin = end;
        }
    }
    catch (const std::logic_error& e)
    {
        // What the store refuses: a second value for a node, a literal that
        // another node holds, a literal beyond one of its bounds.
        throw refusal(e.what());
    }
    value_chunk_read();
}
#endif

#ifndef __EMSCRIPTEN__
// Read by a whole-file load behind the annotations, and by a partial load as
// far as its selection asks for the section. A chunk that is not selected is
// read past, as in every section.
void Zelph::Impl::loadValueChunks(kj::BufferedInputStream& bufferedInput, const ::capnp::ReaderOptions& options, const uint32_t valueChunkCount, const detail::chunk_selector* const selection)
{
    for (uint32_t i = 0; i < valueChunkCount; ++i)
    {
        ::capnp::PackedMessageReader chunkMessage(bufferedInput, options);
        const auto                   chunk = chunkMessage.getRoot<ValueChunk>();
        if (chunk.getChunkIndex() != i)
            throw value_chunk_refusal(i, "it gives " + std::to_string(chunk.getChunkIndex()) + " as its index, and the chunks of a section stand in the order of their indices");
        if (selection == nullptr || selection->count(i) == 1) loadValueChunk(chunk);
    #ifndef NDEBUG
        io::OutputStream(_output, io::OutputChannel::Diagnostic, true) << "Loaded values chunk " << i + 1 << "/" << valueChunkCount;
    #else
        io::OutputStream(_output, io::OutputChannel::Diagnostic, false) << "." << std::flush;
    #endif
    }
    #ifdef NDEBUG
    if (valueChunkCount != 0) io::OutputStream(_output, io::OutputChannel::Diagnostic, false) << std::endl;
    #endif
}
#endif

#ifndef __EMSCRIPTEN__
// What a load says about the value nodes it left without their text: those
// whose adjacency it read and whose value it did not, because it left their
// chunk of the value section out, or because no chunk of the file holds a
// value for them. They print as a form that reads back as nothing, no value
// node is created beside them (Network::ValueGap), and no save writes them.
// A statement of a view may name further value nodes, whose adjacency stands
// in a chunk that the load left out. They print the same and are not
// counted here: a load does not look at the ids among the neighbours, and a
// save that would write one does (refuse_textless_save).
void Zelph::Impl::report_loaded_values() const
{
    const ValueSection section = value_section();
    if (section.textless == 0) return;
    io::OutputStream line(_output, io::OutputChannel::Diagnostic, true);
    line << "Value nodes without their texts: " << section.textless;
    if (section.chunks_read != section.chunks_in_file)
        line << " (the load read " << section.chunks_read << " of the " << section.chunks_in_file << (section.chunks_in_file == 1 ? " chunk" : " chunks") << " of the value section)";
    else
        line << " (the value section of the file holds no value for them)";
}
#endif

#ifndef __EMSCRIPTEN__
void Zelph::Impl::loadLeftRightChunkFromPath(const std::string& source_path, uint64_t source_offset, const detail::chunk_selector* selection, const char* which_name, uint32_t section_count)
{
    FILE* file = detail::open_file_or_throw(source_path);
    try
    {
        detail::seek_offset_or_throw(file, source_offset);

        ::capnp::ReaderOptions options;
        options.traversalLimitInWords = 1ULL << 32;
        options.nestingLimit          = 128;

        kj::FdInputStream              raw_input(fileno(file));
        kj::BufferedInputStreamWrapper buffered_input(raw_input);
        ::capnp::PackedMessageReader   chunk_message(buffered_input, options);
        auto                           chunk = chunk_message.getRoot<AdjChunk>();

        if (chunk.getWhich() != which_name)
        {
            throw std::runtime_error("Expected chunk type " + std::string(which_name)
                                     + " but found " + chunk.getWhich().cStr());
        }

        const uint32_t chunk_index = chunk.getChunkIndex();
        const bool     should_load = (selection == nullptr) || selection->count(chunk_index) == 1;

        if (should_load)
        {
            for (auto pair : chunk.getPairs())
            {
                adjacency_set adj;
                for (auto n : pair.getAdj())
                {
                    adj.insert(n);
                }

                if (std::string_view(which_name) == "left")
                {
                    load_left(pair.getNode(), std::move(adj));
                }
                else
                {
                    load_right(pair.getNode(), std::move(adj));
                }
            }
        }

    #ifndef NDEBUG
        io::OutputStream(_output, io::OutputChannel::Diagnostic, true)
            << "Loaded " << which_name << " chunk " << chunk_index + 1 << "/" << section_count
            << ", current size=" << _nodes.size() + _value_nodes_live - (std::string_view(which_name) == "left" ? _absent_left : _absent_right);
    #else
        io::OutputStream(_output, io::OutputChannel::Diagnostic, false) << "." << std::flush;
    #endif

        fclose(file);
    }
    catch (...)
    {
        fclose(file);
        throw;
    }
}
#endif

#ifndef __EMSCRIPTEN__
void Zelph::Impl::loadNameOfNodeChunkFromPath(const std::string& source_path, uint64_t source_offset, const detail::chunk_selector* selection)
{
    FILE* file = detail::open_file_or_throw(source_path);
    try
    {
        detail::seek_offset_or_throw(file, source_offset);

        ::capnp::ReaderOptions options;
        options.traversalLimitInWords = 1ULL << 32;
        options.nestingLimit          = 128;

        kj::FdInputStream              raw_input(fileno(file));
        kj::BufferedInputStreamWrapper buffered_input(raw_input);
        ::capnp::PackedMessageReader   chunk_message(buffered_input, options);
        auto                           chunk = chunk_message.getRoot<NameChunk>();

        const uint32_t chunk_index = chunk.getChunkIndex();
        const bool     should_load = (selection == nullptr) || selection->count(chunk_index) == 1;

        if (!should_load)
        {
            fclose(file);
            return;
        }

        const std::string lang = chunk.getLang();
        auto&             map  = _name_of_node[lang];
        for (auto pair : chunk.getPairs())
        {
            try
            {
                std::string_view sv = _string_pool.intern(pair.getValue());
                map[pair.getKey()]  = sv;
            }
            catch (...)
            {
                std::string_view sv = _string_pool.intern("?");
                map[pair.getKey()]  = sv;
                io::OutputStream(_output, io::OutputChannel::Error, true)
                    << "Error converting UTF-8 to string for name_of_node key " << pair.getKey();
            }
        }

        fclose(file);
    }
    catch (...)
    {
        fclose(file);
        throw;
    }
}
#endif

#ifndef __EMSCRIPTEN__
void Zelph::Impl::loadNodeOfNameChunkFromPath(const std::string& source_path, uint64_t source_offset, const detail::chunk_selector* selection)
{
    FILE* file = detail::open_file_or_throw(source_path);
    try
    {
        detail::seek_offset_or_throw(file, source_offset);

        ::capnp::ReaderOptions options;
        options.traversalLimitInWords = 1ULL << 32;
        options.nestingLimit          = 128;

        kj::FdInputStream              raw_input(fileno(file));
        kj::BufferedInputStreamWrapper buffered_input(raw_input);
        ::capnp::PackedMessageReader   chunk_message(buffered_input, options);
        auto                           chunk = chunk_message.getRoot<NodeNameChunk>();

        const uint32_t chunk_index = chunk.getChunkIndex();
        const bool     should_load = (selection == nullptr) || selection->count(chunk_index) == 1;
        if (!should_load)
        {
            fclose(file);
            return;
        }

        const std::string lang = chunk.getLang();
        auto&             map  = _node_of_name[lang];
        for (auto pair : chunk.getPairs())
        {
            try
            {
                std::string_view sv = _string_pool.intern(pair.getKey());
                map[sv]             = pair.getValue();
            }
            catch (...)
            {
                std::string_view sv = _string_pool.intern("?");
                map[sv]             = pair.getValue();
                io::OutputStream(_output, io::OutputChannel::Error, true)
                    << "Error converting UTF-8 to string for node_of_name value " << pair.getValue();
            }
        }

        fclose(file);
    }
    catch (...)
    {
        fclose(file);
        throw;
    }
}
#endif

#ifndef __EMSCRIPTEN__
void Zelph::Impl::loadValueChunkFromPath(const std::string& source_path, uint64_t source_offset, const detail::chunk_selector* selection)
{
    FILE* file = detail::open_file_or_throw(source_path);
    try
    {
        detail::seek_offset_or_throw(file, source_offset);

        ::capnp::ReaderOptions options;
        options.traversalLimitInWords = 1ULL << 32;
        options.nestingLimit          = 128;

        kj::FdInputStream              raw_input(fileno(file));
        kj::BufferedInputStreamWrapper buffered_input(raw_input);
        ::capnp::PackedMessageReader   chunk_message(buffered_input, options);
        const auto                     chunk = chunk_message.getRoot<ValueChunk>();

        if (selection == nullptr || selection->count(chunk.getChunkIndex()) == 1) loadValueChunk(chunk);

        fclose(file);
    }
    catch (...)
    {
        fclose(file);
        throw;
    }
}
#endif

#ifndef __EMSCRIPTEN__
void Zelph::Impl::loadFromManifest(const std::string& manifest_path, const Zelph::BinChunkSelection& selection, const std::string& shard_root, const std::string& bin_path_hint, const bool skip_payload)
{
    std::string local_manifest_path = manifest_path;
    if (detail::is_hf_uri(manifest_path))
    {
        local_manifest_path = detail::fetch_chunk_to_cache(manifest_path, 0, 0, "manifest").string();
    }

    const detail::ManifestDescription manifest_description = detail::parse_manifest_file(local_manifest_path);
    const std::string                 header_source        = bin_path_hint.empty() ? manifest_description.source_bin_path : bin_path_hint;

    if (header_source.empty())
    {
        throw std::runtime_error("Manifest names no .bin: pass source-bin=<file> or add source.binPath to the manifest");
    }

    const uint32_t leftChunkCount       = static_cast<uint32_t>(manifest_description.left.chunks.size());
    const uint32_t rightChunkCount      = static_cast<uint32_t>(manifest_description.right.chunks.size());
    const uint32_t nameOfNodeChunkCount = static_cast<uint32_t>(manifest_description.name_of_node.chunks.size());
    const uint32_t nodeOfNameChunkCount = static_cast<uint32_t>(manifest_description.node_of_name.chunks.size());
    const uint32_t valueChunkCount      = static_cast<uint32_t>(manifest_description.values.chunks.size());

    detail::RouteSelectionResolution routed_selection;
    const bool                       route_requested = selection.route_nodes_explicit || selection.route_name_explicit;
    if (route_requested)
    {
        routed_selection = resolve_route_selection(local_manifest_path, manifest_description, selection, shard_root);
    }

    const bool left_explicit         = selection.left_explicit || route_requested;
    const bool right_explicit        = selection.right_explicit || route_requested;
    const bool name_of_node_explicit = selection.name_of_node_explicit || route_requested;
    const bool node_of_name_explicit = selection.node_of_name_explicit || route_requested;
    // A route names the chunks of a node in the sections above, and none of
    // the value section: with a route, the load reads the value chunks that
    // `values=` names, as it reads only the routed chunks of every other
    // section.
    const bool values_explicit = selection.values_explicit || route_requested;

    auto leftSelection       = detail::normalize_chunk_selector(selection.left, leftChunkCount, left_explicit);
    auto rightSelection      = detail::normalize_chunk_selector(selection.right, rightChunkCount, right_explicit);
    auto nameOfNodeSelection = detail::normalize_chunk_selector(selection.nameOfNode, nameOfNodeChunkCount, name_of_node_explicit);
    auto nodeOfNameSelection = detail::normalize_chunk_selector(selection.nodeOfName, nodeOfNameChunkCount, node_of_name_explicit);
    auto valuesSelection     = detail::normalize_chunk_selector(selection.values, valueChunkCount, values_explicit);

    leftSelection.insert(routed_selection.left.begin(), routed_selection.left.end());
    rightSelection.insert(routed_selection.right.begin(), routed_selection.right.end());
    nameOfNodeSelection.insert(routed_selection.name_of_node.begin(), routed_selection.name_of_node.end());
    nodeOfNameSelection.insert(routed_selection.node_of_name.begin(), routed_selection.node_of_name.end());

    const detail::chunk_selector* leftSelectionPtr       = left_explicit ? &leftSelection : nullptr;
    const detail::chunk_selector* rightSelectionPtr      = right_explicit ? &rightSelection : nullptr;
    const detail::chunk_selector* nameOfNodeSelectionPtr = name_of_node_explicit ? &nameOfNodeSelection : nullptr;
    const detail::chunk_selector* nodeOfNameSelectionPtr = node_of_name_explicit ? &nodeOfNameSelection : nullptr;
    const detail::chunk_selector* valuesSelectionPtr     = values_explicit ? &valuesSelection : nullptr;

    const size_t requestedLeftChunks       = left_explicit ? leftSelection.size() : leftChunkCount;
    const size_t requestedRightChunks      = right_explicit ? rightSelection.size() : rightChunkCount;
    const size_t requestedNameOfNodeChunks = name_of_node_explicit ? nameOfNodeSelection.size() : nameOfNodeChunkCount;
    const size_t requestedNodeOfNameChunks = node_of_name_explicit ? nodeOfNameSelection.size() : nodeOfNameChunkCount;
    const size_t requestedValueChunks      = values_explicit ? valuesSelection.size() : valueChunkCount;

    // Each count is that of the chunks the manifest lists of its section.
    constexpr bool listed_by_manifest = true;
    validate_chunk_selector(leftSelection, leftChunkCount, "left", listed_by_manifest);
    validate_chunk_selector(rightSelection, rightChunkCount, "right", listed_by_manifest);
    validate_chunk_selector(nameOfNodeSelection, nameOfNodeChunkCount, "nameOfNode", listed_by_manifest);
    validate_chunk_selector(nodeOfNameSelection, nodeOfNameChunkCount, "nodeOfName", listed_by_manifest);
    validate_chunk_selector(valuesSelection, valueChunkCount, "values", listed_by_manifest);

    bool        header_is_remote   = detail::is_hf_uri(header_source);
    std::string header_source_path = header_source;
    if (header_is_remote)
    {
        // Same rule as for the shards: a local copy of the named .bin
        // beats fetching it. Finding it also turns a non-sharded
        // manifest into plain seeks in that file instead of one
        // ranged request per chunk. Costs nothing and fetches
        // nothing, so it belongs before the graph is discarded.
        if (const auto local_bin = detail::resolve_local_source_bin(local_manifest_path, header_source, shard_root);
            !local_bin.empty())
        {
            header_source_path = local_bin.string();
            header_is_remote   = false;
        }
    }

    // Also before the graph is discarded. A manifest naming a .bin
    // that is not there left a network without even its core nodes,
    // and said only "Failed to open file for reading": every
    // following statement then failed with "requested left node 1
    // does not exist" and nothing pointed at .new.
    if (!header_is_remote && !std::filesystem::exists(header_source_path))
    {
        throw std::runtime_error("Manifest names a source .bin that is not there: " + header_source_path);
    }

    // Before the .bin is opened, too. A chunk that the load reads from the
    // .bin is read at its offset, requiring a file that supports seeking, and
    // a load that falls back reads the .bin a second time from its start. A
    // pipe allows neither: named as the .bin, it had its header read and the
    // graph discarded, and the load subsequently reopened the pipe for the
    // first chunk and awaited a writer that had already completed.
    const auto is_read = [](const detail::chunk_selector* const selected, const detail::ManifestChunkRef& ref)
    { return selected == nullptr || selected->count(ref.chunk_index) == 1; };
    const bool bin_is_regular_file = !header_is_remote && std::filesystem::is_regular_file(header_source_path);
    if (!header_is_remote && !bin_is_regular_file && !skip_payload)
    {
        const auto reads_bin = [&](const detail::ManifestSection& section, const detail::chunk_selector* const selected)
        {
            return std::any_of(section.chunks.begin(), section.chunks.end(), [&](const detail::ManifestChunkRef& ref)
                               { return is_read(selected, ref) && !read_from_shard(manifest_description, ref); });
        };
        if (reads_bin(manifest_description.left, leftSelectionPtr) || reads_bin(manifest_description.right, rightSelectionPtr)
            || reads_bin(manifest_description.name_of_node, nameOfNodeSelectionPtr) || reads_bin(manifest_description.node_of_name, nodeOfNameSelectionPtr)
            || reads_bin(manifest_description.values, valuesSelectionPtr))
        {
            throw std::runtime_error("Refused to load '" + manifest_path + "': it reads chunks at their offsets in '" + header_source_path
                                     + "', which is not a regular file and cannot be sought");
        }
    }

    // The header of the .bin, and the chunk directory located behind it,
    // which the header range of a remote .bin covers. Both are read and
    // verified before the graph is discarded: the directory against the
    // size of the .bin (of the remote object, in the case of a remote
    // one), and the manifest against the directory, chunk by chunk.
    std::uint64_t source_size = 0;
    if (header_is_remote)
    {
        if (manifest_description.source_header_length_bytes == 0)
        {
            throw std::runtime_error("Manifest headerLengthBytes required for remote source-bin loading");
        }
        header_source_path =
            detail::fetch_chunk_to_cache(header_source, 0, manifest_description.source_header_length_bytes, "header", &source_size).string();
    }

    // The .bin as a message regarding its content names it: the file that was
    // read, which for a .bin named by a URI is the local copy if available,
    // and the URI otherwise.
    const std::string bin_name = header_is_remote ? header_source : header_source_path;

    ::capnp::MallocMessageBuilder            header;
    std::optional<zelph::io::ChunkDirectory> directory;
    FILE*                                    file = detail::open_file_or_throw(header_source_path);
    try
    {
        ::capnp::ReaderOptions options;
        options.traversalLimitInWords = 1ULL << 32;
        options.nestingLimit          = 128;

        kj::FdInputStream                      raw_input(fileno(file));
        zelph::io::CountingBufferedInputStream buffered_input(raw_input);
        if (read_header(buffered_input, options, header))
        {
            // The directory is read from the file that holds the header: the
            // header range of a remote .bin, a file within the cache, or a
            // local .bin, whose size is that of the .bin, a size that a pipe
            // does not have.
            const std::optional<std::uint64_t> readable = local_file_size(header_source_path);
            if (!readable) throw unknown_size_refusal(bin_name);
            if (!header_is_remote) source_size = *readable;
            directory = read_directory(buffered_input, header, *readable);
        }
        fclose(file);
    }
    catch (const zelph::io::DirectoryUnreadable& e)
    {
        fclose(file);
        // Only the portion of a remote .bin that the manifest designates
        // as its header is available for reading, and a range that is
        // too short terminates within the directory.
        if (header_is_remote)
        {
            throw std::runtime_error("Refused to load '" + manifest_path + "': its headerLengthBytes ("
                                     + std::to_string(manifest_description.source_header_length_bytes) + ") do not cover the chunk directory of '"
                                     + header_source + "': " + e.what());
        }
        throw directory_refusal(bin_name, {e.what()});
    }
    catch (const kj::Exception& e)
    {
        fclose(file);
        // A .bin that is not a network, or that terminates prematurely within
        // its header: stated as a .load of that file states it, and not
        // through the source location and stack trace that kj puts into
        // what().
        throw std::runtime_error(read_error_text(bin_name, e, false));
    }
    catch (...)
    {
        fclose(file);
        throw;
    }
    const auto impl = header.getRoot<ZelphImpl>().asReader();

    if (directory)
    {
        if (source_size == 0)
        {
            throw zelph::io::DirectoryRefusal("Refused to load '" + header_source
                                              + "': the size of the remote .bin is unknown, so its chunk directory cannot be checked");
        }
        if (const auto deviations = zelph::io::directory_deviations(*directory, zelph::io::declared_chunks(impl), source_size); !deviations.empty())
        {
            throw directory_refusal(bin_name, deviations);
        }
        if (const auto deviations = manifest_deviations(manifest_description, *directory); !deviations.empty())
        {
            throw std::runtime_error("Refused to load '" + manifest_path + "': it does not match the chunk directory of '" + bin_name
                                     + "': " + zelph::io::describe_deviations(deviations));
        }
    }

    clear_loaded_state();
    const ValueOrderGuard order_guard{*this};
    _names_loaded_partially.store(skip_payload
                                      || (nameOfNodeSelectionPtr != nullptr && nameOfNodeSelection.size() != nameOfNodeChunkCount)
                                      || (nodeOfNameSelectionPtr != nullptr && nodeOfNameSelection.size() != nodeOfNameChunkCount),
                                  std::memory_order_relaxed);
    loadSmallData(impl);

    {
        // A network without value nodes has no value section, and the line
        // names the section only for one that has: the chunks the manifest
        // lists of it, and those the header of the .bin declares.
        io::OutputStream line(_output, io::OutputChannel::Diagnostic, true);
        line << "Partial loading from manifest: left chunks=" << requestedLeftChunks << "/"
             << leftChunkCount << ", right chunks=" << requestedRightChunks << "/"
             << rightChunkCount << ", nameOfNode chunks=" << requestedNameOfNodeChunks << "/"
             << nameOfNodeChunkCount << ", nodeOfName chunks=" << requestedNodeOfNameChunks << "/"
             << nodeOfNameChunkCount;
        if (impl.getValueChunkCount() != 0) line << ", value chunks=" << requestedValueChunks << "/" << impl.getValueChunkCount();
        line << ", route_requested=" << (route_requested ? "true" : "false")
             << ", skip_payload=" << (skip_payload ? "true" : "false");
    }

    if (skip_payload)
    {
        io::OutputStream(_output, io::OutputChannel::Diagnostic, true) << "Header-only manifest load complete.";
        return;
    }

    // The nodes that the chunks read hold, as the .bin's directory records
    // them. A load reads the chunks listed in the manifest, to the extent they
    // are selected, and a manifest can list fewer than the .bin contains. A
    // .bin lacking a directory lets the map expand instead.
    if (directory)
    {
        const auto read = [&is_read](const detail::ManifestSection& section, const detail::chunk_selector* const selected)
        {
            detail::chunk_selector chunks;
            for (const auto& ref : section.chunks)
            {
                if (is_read(selected, ref)) chunks.insert(ref.chunk_index);
            }
            return chunks;
        };
        const detail::chunk_selector leftRead   = read(manifest_description.left, leftSelectionPtr);
        const detail::chunk_selector rightRead  = read(manifest_description.right, rightSelectionPtr);
        const detail::chunk_selector valuesRead = read(manifest_description.values, valuesSelectionPtr);
        reserve_for_load(node_map_sizing::load_reserve(map_entries(*directory, FileSection::LEFT), map_entries(*directory, FileSection::RIGHT), &leftRead, &rightRead));
        // The content index of the value store, for the values of the
        // chunks read.
        std::unique_lock<std::shared_mutex> lock_values(_smtx_values);
        _values.reserve(value_entries(*directory, &valuesRead));
    }

    // Where one chunk is read from. A sharded reference is looked up
    // locally FIRST -- next to the manifest, then below shard-root --
    // and only fetched from the remote object when no local copy
    // exists. The published artifact tree contains manifest and
    // shards together, so the previous "no shard-root means remote"
    // rule downloaded files that were already on disk: 232 MB over
    // the network for one chunk of the pruned network, 50x slower
    // than reading it, with nothing in the output saying so.
    auto chunk_source_path = [&](const detail::ManifestChunkRef& ref,
                                 const bool                      is_sharded_ref,
                                 const uint64_t                  source_offset,
                                 const std::string&              cache_label) -> std::string
    {
        if (is_sharded_ref)
        {
            try
            {
                return detail::resolve_manifest_chunk_path(local_manifest_path, ref.object_path, shard_root).string();
            }
            catch (const std::exception&)
            {
                // A path that is not remote cannot be recovered from.
                if (!detail::is_hf_uri(ref.object_path)) throw;
            }

            io::OutputStream(_output, io::OutputChannel::Diagnostic, true)
                << "Shard " << cache_label << " has no local copy; fetching " << ref.object_path;

            return detail::fetch_chunk_to_cache(ref.object_path, 0, ref.length, cache_label).string();
        }

        if (header_is_remote)
        {
            return detail::fetch_chunk_to_cache(header_source, source_offset, ref.length, cache_label).string();
        }

        return header_source_path;
    };

    // What happens to a chunk that could not be read. When the whole .bin can
    // stand in for it, the load indicates this and reads the .bin starting
    // from its beginning: for a shard that is damaged, and for a chunk of a
    // .bin lacking a chunk directory, whose offset nothing has validated. In
    // all other cases the failure ends the load, naming the chunk. A chunk
    // read from the .bin at an offset verified by the chunk directory yields
    // precisely the same bytes as a sequential read would, so falling back
    // there could only mask a flaw in the read operation itself, as it hid for
    // months that every such load on macOS read the whole .bin. And only a
    // local regular file can be read in its entirety: for a remote .bin, only
    // the header range is accessible, and a pipe cannot be read a second time.
    const auto chunk_failed = [&](const FileSection kind, const detail::ManifestChunkRef& ref, const bool is_sharded_ref, const uint64_t source_offset, const std::string& source_file, const std::exception& ex)
    {
        const auto        id     = static_cast<std::uint16_t>(kind);
        const std::string reason = description_of(ex);
        if (!ref.has_source_offset || !bin_is_regular_file || (directory.has_value() && !is_sharded_ref))
        {
            throw std::runtime_error("Failed to read " + zelph::io::chunk_name(id, ref.chunk_index)
                                     + (is_sharded_ref ? " from its shard '" + source_file + "'"
                                                       : " of '" + bin_name + "' at byte " + std::to_string(source_offset))
                                     + ": " + reason);
        }
        io::OutputStream(_output, io::OutputChannel::Diagnostic, true)
            << "Shard chunk " << zelph::io::section_name(id) << "/" << ref.chunk_index << " failed (" << reason
            << "); falling back to sequential bin load";
        loadFromFile(header_source_path, selection, skip_payload);
    };

    if (leftSelectionPtr == nullptr || !leftSelection.empty())
    {
        for (const auto& ref : manifest_description.left.chunks)
        {
            if (leftSelectionPtr != nullptr && leftSelection.count(ref.chunk_index) != 1) continue;

            const bool     is_sharded_ref   = (manifest_description.is_v2 || manifest_description.is_v3) && !ref.object_path.empty();
            const uint64_t source_offset    = is_sharded_ref ? 0 : (ref.has_source_offset ? ref.source_offset : 0);
            const uint64_t read_chunk_start = is_sharded_ref ? 0 : (header_is_remote ? 0 : source_offset);

            const std::string source_file =
                chunk_source_path(ref, is_sharded_ref, source_offset, "left-" + std::to_string(ref.chunk_index));

            try
            {
                loadLeftRightChunkFromPath(source_file, read_chunk_start, leftSelectionPtr, "left", manifest_description.left.chunks.size());
            }
            catch (const std::exception& ex)
            {
                chunk_failed(FileSection::LEFT, ref, is_sharded_ref, source_offset, source_file, ex);
                return;
            }
        }
    }

    if (rightSelectionPtr == nullptr || !rightSelection.empty())
    {
        for (const auto& ref : manifest_description.right.chunks)
        {
            if (rightSelectionPtr != nullptr && rightSelection.count(ref.chunk_index) != 1) continue;

            const bool     is_sharded_ref   = (manifest_description.is_v2 || manifest_description.is_v3) && !ref.object_path.empty();
            const uint64_t source_offset    = is_sharded_ref ? 0 : (ref.has_source_offset ? ref.source_offset : 0);
            const uint64_t read_chunk_start = is_sharded_ref ? 0 : (header_is_remote ? 0 : source_offset);

            const std::string source_file =
                chunk_source_path(ref, is_sharded_ref, source_offset, "right-" + std::to_string(ref.chunk_index));

            try
            {
                loadLeftRightChunkFromPath(source_file,
                                           read_chunk_start,
                                           rightSelectionPtr,
                                           "right",
                                           manifest_description.right.chunks.size());
            }
            catch (const std::exception& ex)
            {
                chunk_failed(FileSection::RIGHT, ref, is_sharded_ref, source_offset, source_file, ex);
                return;
            }
        }
    }

    finish_load();

    if (nameOfNodeSelectionPtr == nullptr || !nameOfNodeSelection.empty())
    {
        for (const auto& ref : manifest_description.name_of_node.chunks)
        {
            if (nameOfNodeSelectionPtr != nullptr && nameOfNodeSelection.count(ref.chunk_index) != 1) continue;

            const bool        is_sharded_ref   = (manifest_description.is_v2 || manifest_description.is_v3) && !ref.object_path.empty();
            const uint64_t    source_offset    = is_sharded_ref ? 0 : (ref.has_source_offset ? ref.source_offset : 0);
            const uint64_t    read_chunk_start = is_sharded_ref ? 0 : (header_is_remote ? 0 : source_offset);
            const std::string source_file =
                chunk_source_path(ref, is_sharded_ref, source_offset, "nameOfNode-" + std::to_string(ref.chunk_index));

            try
            {
                loadNameOfNodeChunkFromPath(source_file, read_chunk_start, nameOfNodeSelectionPtr);
            }
            catch (const std::exception& ex)
            {
                chunk_failed(FileSection::NAME_OF_NODE, ref, is_sharded_ref, source_offset, source_file, ex);
                return;
            }
        }
    }

    if (nodeOfNameSelectionPtr == nullptr || !nodeOfNameSelection.empty())
    {
        for (const auto& ref : manifest_description.node_of_name.chunks)
        {
            if (nodeOfNameSelectionPtr != nullptr && nodeOfNameSelection.count(ref.chunk_index) != 1) continue;

            const bool        is_sharded_ref   = (manifest_description.is_v2 || manifest_description.is_v3) && !ref.object_path.empty();
            const uint64_t    source_offset    = is_sharded_ref ? 0 : (ref.has_source_offset ? ref.source_offset : 0);
            const uint64_t    read_chunk_start = is_sharded_ref ? 0 : (header_is_remote ? 0 : source_offset);
            const std::string source_file =
                chunk_source_path(ref, is_sharded_ref, source_offset, "nodeOfName-" + std::to_string(ref.chunk_index));

            try
            {
                loadNodeOfNameChunkFromPath(source_file, read_chunk_start, nodeOfNameSelectionPtr);
            }
            catch (const std::exception& ex)
            {
                chunk_failed(FileSection::NODE_OF_NAME, ref, is_sharded_ref, source_offset, source_file, ex);
                return;
            }
        }
    }

    // The value section, as far as the manifest lists it and the selection
    // asks for it. Behind the adjacency, as in the file: the load counts the
    // value nodes it leaves without their text.
    if (valuesSelectionPtr == nullptr || !valuesSelection.empty())
    {
        for (const auto& ref : manifest_description.values.chunks)
        {
            if (valuesSelectionPtr != nullptr && valuesSelection.count(ref.chunk_index) != 1) continue;

            const bool        is_sharded_ref   = (manifest_description.is_v2 || manifest_description.is_v3) && !ref.object_path.empty();
            const uint64_t    source_offset    = is_sharded_ref ? 0 : (ref.has_source_offset ? ref.source_offset : 0);
            const uint64_t    read_chunk_start = is_sharded_ref ? 0 : (header_is_remote ? 0 : source_offset);
            const std::string source_file =
                chunk_source_path(ref, is_sharded_ref, source_offset, "values-" + std::to_string(ref.chunk_index));

            try
            {
                loadValueChunkFromPath(source_file, read_chunk_start, valuesSelectionPtr);
            }
            catch (const std::exception& ex)
            {
                chunk_failed(FileSection::VALUES, ref, is_sharded_ref, source_offset, source_file, ex);
                return;
            }
        }
    }
    order_value_nodes();
    report_loaded_values();

    io::OutputStream(_output, io::OutputChannel::Diagnostic, true) << "String pool size after partial load: " << _string_pool.size();

    // The route index is a sidecar written by the emitter, and the
    // loader trusts it: it says which chunks hold a node, and those
    // chunks are what gets read. An index that points somewhere else
    // therefore produced a perfectly ordinary load of the wrong
    // pieces -- the requested node simply was not in the result, with
    // nothing said. Checking afterwards costs one lookup per
    // requested node and turns that into a sentence.
    if (route_requested && !skip_payload)
    {
        const auto has_a_name = [this](const Node nd)
        {
            for (const auto& lang : _name_of_node)
            {
                if (lang.second.find(nd) != lang.second.end()) return true;
            }
            return false;
        };

        for (const Node nd : selection.route_nodes)
        {
            if (!exists(nd))
            {
                io::OutputStream(_output, io::OutputChannel::Error, true)
                    << "route-node=" << nd
                    << ": the chunks the route index named do not contain that node"
                    << " -- the index and the shards disagree";
            }
            else if (!routed_selection.name_of_node.empty() && !has_a_name(nd))
            {
                // The index routed a nameOfNode chunk for this node,
                // so it claims to know where the name is.
                io::OutputStream(_output, io::OutputChannel::Error, true)
                    << "route-node=" << nd
                    << ": the nameOfNode chunk the route index named carries no name for it"
                    << " -- the index and the shards disagree";
            }
        }

        if (selection.route_name_explicit && !selection.route_name.empty())
        {
            const auto lang_it = _node_of_name.find(selection.route_lang);
            if (lang_it == _node_of_name.end()
                || lang_it->second.find(selection.route_name) == lang_it->second.end())
            {
                io::OutputStream(_output, io::OutputChannel::Error, true)
                    << "route-name=" << selection.route_name
                    << ": the chunk the route index named does not contain that name in '"
                    << selection.route_lang << "' -- the index and the shards disagree";
            }
        }
    }
}
#endif

#ifndef __EMSCRIPTEN__
// What a save writes of the value store: the literal counter, and the value
// section for the whole store or for the value nodes that `keep` selects
// (ValueStore::plan_section), with the two bounds of a chunk. The store
// takes no lexical form longer than the text of a chunk, so every value has
// a chunk that holds it.
Zelph::Impl::ValuePlan Zelph::Impl::plan_value_section(const ankerl::unordered_dense::set<Node>* const keep) const
{
    ValuePlan plan;
    // A network that never held a value node leaves the store untouched.
    if (!_values_awake.load(std::memory_order_acquire)) return plan;

    std::shared_lock<std::shared_mutex> lock_values(_smtx_values);
    plan.counter = _values.counter();
    plan.section = _values.plan_section(serialization::chunk_entries, serialization::value_chunk_text_bytes, [keep](const std::uint64_t sequence)
                                        { return keep == nullptr || keep->find(ValueStore::id_class | static_cast<Node>(sequence)) != keep->end(); });
    return plan;
}
#endif

#ifndef __EMSCRIPTEN__
// Refuses a save that would write a value node without its text: one whose
// literal the graph does not hold, as a load leaves it that did not read the
// value of the node (Network::ValueGap). The file would name the node in its
// adjacency and hold no value for it, and it would load as a whole network,
// in which nothing says that a literal of the first file is missing: the
// literal would get a second node there. A filtered save is refused for the
// nodes it keeps, so one that keeps none of them writes.
//
// A save writes the id of a value node as the node of an entry and as a
// neighbour in the entries of the statements over it, and the graph may hold
// the statements without the node: the value nodes stand last in both
// adjacency sections, so of a file with more than a million nodes a view of
// the first chunks holds statements over value nodes and neither their
// adjacency nor their texts. The entries without a text are counted as they
// come and go. The statements are read here, and only in a graph that a load
// left incomplete: one that holds a part of its file (_loaded_view), or an
// entry without its text. A save of any other graph goes on after a look at
// two counts and a flag. A statement of such a graph names no value node
// without its entry, unless a whole load read it that way, from a file that
// an engine without value nodes saved out of a view like the one above: a
// load takes the neighbours of a node as they stand, and so does the save.
void Zelph::Impl::refuse_textless_save(const std::string& filename, const ankerl::unordered_dense::set<Node>* const keep) const
{
    std::shared_lock<std::shared_mutex> lock_left(_smtx_left);
    const std::size_t                   entries = _value_nodes_live - _value_nodes_with_text;
    if (entries == 0 && !_loaded_view) return;

    std::shared_lock<std::shared_mutex> lock_right(_smtx_right);
    std::shared_lock<std::shared_mutex> lock_values(_smtx_values);

    const auto lacks_text = [this](const Node nd)
    { return is_literal(nd) && !_values.holds(nd); };

    std::size_t textless = 0;
    if (keep != nullptr)
    {
        // A filtered save writes no id that `keep` does not hold, neither as
        // a node nor as a neighbour, and a value node is kept for the sake
        // of a statement that names it, whether or not the graph holds the
        // node.
        textless = static_cast<std::size_t>(std::count_if(keep->begin(), keep->end(), lacks_text));
    }
    else
    {
        // The value nodes that have no entry, each of them once however many
        // statements name it. The entry of a statement, whose id is a hash,
        // is the only one that has a value node among its neighbours; both
        // its sides are read, since a view may hold one of them alone.
        ankerl::unordered_dense::set<Node> named;
        for (const auto& [nd, entry] : _nodes)
        {
            if (!is_hash(nd)) continue;
            for (const adjacency_set* const side : {&entry.left, &entry.right})
            {
                for (const Node neighbour : *side)
                {
                    if (lacks_text(neighbour) && value_entry(neighbour) == nullptr) named.insert(neighbour);
                }
            }
        }
        textless = entries + named.size();
    }
    if (textless == 0) return;

    throw std::runtime_error("Refused to save to '" + filename + "': the save would write " + std::to_string(textless)
                             + (textless == 1 ? " value node without its text" : " value nodes without their texts") + ", since " + textless_reason_locked(textless)
                             + ". A file holds the text of each of its value nodes: one that lacked a text would load as a whole network, in which the literal of that "
                               "node could get a second node.");
}
#endif

#ifndef __EMSCRIPTEN__
// Write the network, or the part of it that `keep` selects.
//
// A filtered save produces a smaller network that is complete in
// itself: the caller is responsible for handing in a node set that is
// structurally closed (see Zelph::save_predicate_slice), this function
// only drops everything else -- including the edges POINTING at
// dropped nodes, which is what keeps the result loadable.
void Zelph::Impl::saveToFile(const std::string& filename, const ankerl::unordered_dense::set<Node>* const keep) const
{
    const size_t chunkSize = serialization::chunk_entries;

    // See serialization_layout.hpp for why this is sized from the data
    // rather than fixed.
    const auto firstSegmentWords = [](const size_t entries) -> ::capnp::uint
    { return static_cast<::capnp::uint>(serialization::first_segment_words(entries)); };

    const auto kept = [keep](const Node nd)
    { return keep == nullptr || keep->find(nd) != keep->end(); };

    // A value node without its text refuses the save while a file that is
    // already there still has its content. The chunks of the value section
    // are laid out before the target is opened as well: the header declares
    // their number.
    refuse_textless_save(filename, keep);
    const ValuePlan valuePlan = plan_value_section(keep);

    // Number of entries a section contributes under the filter.
    const auto count_kept = [&kept](const auto& map, const size_t unfiltered, const bool filtering)
    {
        if (!filtering) return unfiltered;
        size_t n = 0;
        for (const auto& entry : map)
        {
            if (kept(entry.first)) ++n;
        }
        return n;
    };

    // Adjacency of one node, without the neighbours that were dropped.
    const auto kept_neighbours = [&kept](const adjacency_set& adj)
    {
        std::vector<Node> sorted;
        sorted.reserve(adj.size());
        for (const Node nd : adj)
        {
            if (kept(nd)) sorted.push_back(nd);
        }
        std::sort(sorted.begin(), sorted.end());
        return sorted;
    };

    // The weights constitute the sole segment of the graph that may undergo
    // writing by a different thread simultaneously: a compiled net's
    // write-back is allowed on any thread. They are accessed for reading
    // while the weight store's lock is held, specifically for the count here
    // and for serialisation below, meaning that a concurrent write-back must
    // wait for this lock. The lock is not held during output emission.
    const size_t weight_count = [this]
    {
        std::shared_lock lock(_mtx_weights);
        return _weights.size();
    }();

    // The entries that hold a side, those of the value nodes among them.
    const size_t leftSize  = _nodes.size() + _value_nodes_live - _absent_left;
    const size_t rightSize = _nodes.size() + _value_nodes_live - _absent_right;

    io::OutputStream(_output, io::OutputChannel::Diagnostic, true) << "Saving: probabilities size=" << weight_count << ", left size=" << leftSize << ", right size=" << rightSize;
    io::OutputStream(_output, io::OutputChannel::Diagnostic, true) << "Saving: name_of_node outer size=" << _name_of_node.size() << ", node_of_name outer size=" << _node_of_name.size();
    io::OutputStream(_output, io::OutputChannel::Diagnostic, true) << "Saving: string pool size=" << _string_pool.size();

    #ifdef _WIN32
        #define fileno _fileno
    #endif
    const auto cannot_seek = [&filename](const int error)
    {
        return std::runtime_error("Refused to save to '" + filename + "': it cannot seek back (" + std::strerror(error)
                                  + "), which a save needs in order to write the chunk directory ahead of the chunks");
    };

    // A named pipe is refused without being opened. Opening it for writing
    // causes a wait until a reader has opened it, so saving into a pipe that
    // no one reads would wait indefinitely, and into one that is read would
    // wait only to be refused below.
    std::error_code no_status;
    if (std::filesystem::is_fifo(filename, no_status)) throw cannot_seek(ESPIPE);

    FILE* file = fopen(filename.c_str(), "wb");
    if (!file)
    {
        throw std::runtime_error("Failed to open file for writing: " + filename);
    }
    auto fileGuard = std::unique_ptr<FILE, decltype(&fclose)>(file, &fclose);

    // The chunk directory is written over its initial zeros once the
    // chunks have been written (below), meaning the target must be capable
    // of seeking back. One that cannot, such as a pipe, is refused before
    // the first byte is written, rather than being given a whole file whose
    // directory remains filled with zeros.
    #if defined(_WIN32)
    const bool seekable = _lseeki64(fileno(file), 0, SEEK_CUR) >= 0;
    #else
    const bool seekable = lseek(fileno(file), 0, SEEK_CUR) >= 0;
    #endif
    if (!seekable) throw cannot_seek(errno);
    kj::FdOutputStream output(fileno(file));

    // Main message (small data)
    std::shared_lock              lock_weights(_mtx_weights);
    ::capnp::MallocMessageBuilder mainMessage(firstSegmentWords(_weights.size()));
    auto                          impl = mainMessage.initRoot<ZelphImpl>();

    // Serialize probabilities
    auto   probs = impl.initProbabilities(_weights.size());
    size_t idx   = 0;
    for (const auto& p : _weights)
    {
        probs[idx].setHash(p.first);
        probs[idx].setProb(static_cast<double>(p.second));
        ++idx;
    }
    lock_weights.unlock();
    impl.setLast(_last);
    impl.setLastVar(_last_var);
    impl.setTemplateIds(_older_rule_literals.empty());
    impl.setNegationConditions(!_older_negations);
    impl.setChunkDirectory(true);
    // The counter, and not the number of values written: the sequence
    // number of a value node that is gone is given to no later node, since
    // a weight, an annotation, or a program that kept the id may still name
    // it. A filtered save keeps the counter of the network for the same
    // reason: it writes every weight, whose key is made of the ids of two
    // nodes, and a value node created in the loaded slice under the number
    // of one that the slice left behind would take the weight of that
    // node.
    impl.setLiteralCounter(valuePlan.counter);
    impl.setValueChunkCount(static_cast<uint32_t>(valuePlan.section.chunks.size()));

    const bool filtering = keep != nullptr;

    // The record of predicates that might hold a fact involving multiple
    // objects (Zelph::may_hold_wider_statements). An unknown record is left
    // out, and the load reads every predicate as marked, just as it would
    // when reading a file from an engine that kept no record. A filtered save
    // keeps the marks of the predicates it keeps: the predicate of each fact
    // it writes is kept.
    {
        std::shared_lock lock_wider(_wider_mtx);
        if (!_wider_predicates_unknown.load(std::memory_order_acquire))
        {
            std::vector<Node> marked;
            for (const Node predicate : _wider_predicates)
                if (kept(predicate)) marked.push_back(predicate);
            std::sort(marked.begin(), marked.end());
            auto record = impl.initWiderStatementPredicates(static_cast<::capnp::uint>(marked.size()));
            for (size_t i = 0; i < marked.size(); ++i)
                record.set(static_cast<::capnp::uint>(i), marked[i]);
        }
    }

    // The rows of the namespace table via which a node of the network was
    // mapped. A filtered save writes them all: which of the nodes it
    // keeps were mapped through which row is not recorded, and a row too
    // many names no node differently.
    {
        std::vector<const NamespaceRow*> recorded;
        const auto                       table = namespaces();
        for (const NamespaceTable::Entry& entry : table->rows())
            if (entry.state->recorded.load(std::memory_order_relaxed)) recorded.push_back(&entry.row);

        if (!recorded.empty())
        {
            auto rows = impl.initNamespaceRows(static_cast<::capnp::uint>(recorded.size()));
            for (size_t i = 0; i < recorded.size(); ++i)
            {
                auto row = rows[static_cast<::capnp::uint>(i)];
                row.setNamespace(recorded[i]->iri_namespace);
                row.setLanguage(recorded[i]->language);
                row.setNamePrefix(recorded[i]->name_prefix);
                row.setPattern(recorded[i]->pattern);
            }
        }
    }

    // Whether the network may hold a rule's own collection or a set pattern
    // constructed outside a rule, which the load would otherwise read from
    // the ids of each node it reads (Zelph::note_loaded_kinds).
    {
        auto kinds = impl.initPatternKinds();
        kinds.setRuleCollections(_has_template_collections.load(std::memory_order_acquire));
        kinds.setSetPatterns(_has_set_patterns.load(std::memory_order_acquire) || _loaded_set_patterns.load(std::memory_order_acquire));
    }

    // The template-variable store, which a load enters so that it answers
    // for the loaded nodes as it does for those fact() wrote. Entries are
    // written solely while the store speaks for each node: in a session
    // that holds nodes not recorded by any store, or whose store is
    // disarmed, the record would claim a completeness the session lacks,
    // and the load then reads those nodes via the walk instead. An entry is
    // written for a node that the file holds, under the filter as well: an
    // entry describes its node alone, and no other.
    //
    // A file in which no node is a variable gets the record regardless of
    // the store's state, devoid of entries: no node within such a file
    // holds a variable, thus an empty store is complete for it. A network
    // of data that the session loaded from a file lacking the record, or
    // that it saves after a removal has disarmed the stores, is thereby
    // loaded with the store complete. A view gets no such record, since
    // its nodes may name nodes that it does not hold (_loaded_view).
    const bool complete        = _template_vars_mode.load(std::memory_order_acquire) == stores_complete;
    const auto writes_variable = [&]
    {
        for (const auto& entry : _nodes)
            if (is_var(entry.first) && kept(entry.first)) return true;
        return false;
    };
    if (complete || (!_loaded_view && !writes_variable()))
    {
        const auto written = [&](const Node nd)
        { return kept(nd) && _nodes.find(nd) != _nodes.end(); };

        std::vector<std::pair<Node, std::vector<Node>>> entries;
        std::vector<Node>                               rule_text;
        if (complete)
        {
            std::shared_lock lock(_template_vars_mtx);
            for (const auto& [nd, vars] : _template_vars)
            {
                if (!written(nd)) continue;
                std::vector<Node> sorted(vars->begin(), vars->end());
                std::sort(sorted.begin(), sorted.end());
                entries.emplace_back(nd, std::move(sorted));
            }
            for (const Node nd : _rule_text_vars)
                if (written(nd)) rule_text.push_back(nd);
        }
        std::sort(entries.begin(), entries.end());
        std::sort(rule_text.begin(), rule_text.end());

        auto record = impl.initVariableRecord();
        auto nodes  = record.initNodes(static_cast<::capnp::uint>(entries.size()));
        for (size_t i = 0; i < entries.size(); ++i)
        {
            nodes[static_cast<::capnp::uint>(i)].setNode(entries[i].first);
            auto vars = nodes[static_cast<::capnp::uint>(i)].initVariables(static_cast<::capnp::uint>(entries[i].second.size()));
            for (size_t j = 0; j < entries[i].second.size(); ++j)
                vars.set(static_cast<::capnp::uint>(j), entries[i].second[j]);
        }
        auto text = record.initRuleText(static_cast<::capnp::uint>(rule_text.size()));
        for (size_t i = 0; i < rule_text.size(); ++i)
            text.set(static_cast<::capnp::uint>(i), rule_text[i]);
    }

    // A label whose name → node entry names a node the filter drops, while
    // the filter keeps other nodes carrying it, is written with the kept
    // carrier that label_precedes ranks first -- the one a prune of the
    // dropped node elects (release_label_locked). Absent this, the file
    // held carriers but no node the label resolves to, and the load elected
    // one: the loaded network was not the one written. Per language: label
    // → that carrier.
    using handed_on_map = ankerl::unordered_dense::map<std::string_view, Node>;
    std::unordered_map<std::string, handed_on_map> handedOn;
    if (filtering)
    {
        std::shared_lock lock_node(_mtx_node_of_name);
        std::shared_lock lock_name(_mtx_name_of_node);

        for (const auto& [lang, fwd] : _name_of_node)
        {
            const auto rev_outer_it = _node_of_name.find(lang);
            if (rev_outer_it == _node_of_name.end()) continue;

            for (const auto& [node, label] : fwd)
            {
                if (!kept(node) || !may_carry_label(node)) continue;
                const auto rev_it = rev_outer_it->second.find(label);
                if (rev_it == rev_outer_it->second.end() || kept(rev_it->second)) continue;

                const auto [it, inserted] = handedOn[lang].try_emplace(label, node);
                if (!inserted && label_precedes_locked(node, it->second)) it->second = node;
            }
        }
    }

    const auto handed_on_in = [&handedOn](const std::string& lang) -> const handed_on_map*
    {
        const auto it = handedOn.find(lang);
        return it == handedOn.end() ? nullptr : &it->second;
    };

    // The node a name → node entry is written with: its own if kept,
    // otherwise the carrier to which its label is handed on, otherwise
    // none (0).
    const auto holder_written = [&kept](const handed_on_map* const handed, const std::string_view label, const Node holder) -> Node
    {
        if (kept(holder)) return holder;
        if (handed == nullptr) return 0;
        const auto it = handed->find(label);
        return it == handed->end() ? 0 : it->second;
    };

    // Per-language entry counts under the filter; needed twice (chunk
    // counts in the header, chunk sizes below), so computed once.
    std::unordered_map<std::string, size_t> nameOfNodeKept;
    std::unordered_map<std::string, size_t> nodeOfNameKept;

    size_t nameOfNodeChunkTotal = 0;
    for (const auto& langMap : _name_of_node)
    {
        size_t mapSize                = count_kept(langMap.second, langMap.second.size(), filtering);
        nameOfNodeKept[langMap.first] = mapSize;
        nameOfNodeChunkTotal += (mapSize + chunkSize - 1) / chunkSize;
    }
    impl.setNameOfNodeChunkCount(static_cast<uint32_t>(nameOfNodeChunkTotal));

    size_t nodeOfNameChunkTotal = 0;
    for (const auto& langMap : _node_of_name)
    {
        // node_of_name is keyed by NAME; the node is the value, so the
        // filter has to look at the other side of the pair.
        size_t mapSize = langMap.second.size();
        if (filtering)
        {
            mapSize                           = 0;
            const handed_on_map* const handed = handed_on_in(langMap.first);
            for (const auto& entry : langMap.second)
            {
                if (holder_written(handed, entry.first, entry.second) != 0) ++mapSize;
            }
        }
        nodeOfNameKept[langMap.first] = mapSize;
        nodeOfNameChunkTotal += (mapSize + chunkSize - 1) / chunkSize;
    }
    impl.setNodeOfNameChunkCount(static_cast<uint32_t>(nodeOfNameChunkTotal));

    // A side that a partial load did not read remains unwritten: its
    // section lacks an entry for the node, just as the file it came from
    // contained none.
    const auto count_kept_side = [&](adjacency_set node_entry::* const side, const size_t unfiltered)
    {
        if (!filtering) return unfiltered;
        size_t n = 0;
        for (const auto& [nd, entry] : _nodes)
        {
            if (kept(nd) && !(entry.*side).is_absent()) ++n;
        }
        for (ValueSlots::Cursor value(_values.slots()); !value.done() && value.slot() < _value_nodes.size(); value.skip_run())
        {
            for (std::uint64_t slot = value.slot(), sequence = value.sequence(), end = value.run_end(_value_nodes.size()); slot < end; ++slot, ++sequence)
            {
                if (!(_value_nodes[static_cast<size_t>(slot)].*side).is_absent() && kept(ValueStore::id_class | static_cast<Node>(sequence))) ++n;
            }
        }
        return n;
    };

    const size_t leftKept  = count_kept_side(&node_entry::left, leftSize);
    const size_t rightKept = count_kept_side(&node_entry::right, rightSize);

    size_t leftChunkCount  = (leftKept + chunkSize - 1) / chunkSize;
    size_t rightChunkCount = (rightKept + chunkSize - 1) / chunkSize;
    impl.setLeftChunkCount(static_cast<uint32_t>(leftChunkCount));
    impl.setRightChunkCount(static_cast<uint32_t>(rightChunkCount));

    // Annotations are associated with their respective nodes, meaning a
    // filtered save outputs only those belonging to the kept nodes. Each key
    // has a single entry, with nodes ordered by ID; read again below, where
    // no modifications could have occurred: every write occurs on the main
    // thread, the very thread responsible for saving.
    std::vector<Node> annotated;
    size_t            annotationEntries = 0;
    {
        std::shared_lock lock_annotations(_mtx_annotations);
        for (const auto& [node, keys] : _annotations)
        {
            if (!kept(node)) continue;
            annotated.push_back(node);
            annotationEntries += keys.size();
        }
    }
    std::sort(annotated.begin(), annotated.end());
    const size_t annotationChunkCount = (annotationEntries + chunkSize - 1) / chunkSize;
    impl.setAnnotationChunkCount(static_cast<uint32_t>(annotationChunkCount));

    // The chunk directory comes after the header, initially filled with
    // zeros: the location of each chunk becomes known once it is written,
    // and at the end the directory goes over the zeros, occupying the same
    // number of bytes. A save that halts mid-process produces a file whose
    // directory does not match it, which a load will reject.
    enum DirectoryPosition : std::size_t
    {
        left_position,
        right_position,
        name_of_node_position,
        node_of_name_position,
        annotation_position,
        value_position
    };
    zelph::io::ChunkDirectoryWriter directory({{FileSection::LEFT, leftChunkCount},
                                               {FileSection::RIGHT, rightChunkCount},
                                               {FileSection::NAME_OF_NODE, nameOfNodeChunkTotal},
                                               {FileSection::NODE_OF_NAME, nodeOfNameChunkTotal},
                                               {FileSection::ANNOTATIONS, annotationChunkCount},
                                               {FileSection::VALUES, valuePlan.section.chunks.size()}});
    zelph::io::CountingOutputStream counted(output);

    ::capnp::writePackedMessage(counted, mainMessage);
    const std::uint64_t directoryOffset = counted.bytes_written();
    directory.write(counted);

    const auto write_chunk = [&](const DirectoryPosition position, const std::uint64_t index, ::capnp::MessageBuilder& chunk, const std::uint64_t entries)
    {
        const std::uint64_t offset = counted.bytes_written();
        ::capnp::writePackedMessage(counted, chunk);
        directory.record(position, index, {offset, counted.bytes_written() - offset, entries});
    };

    // Chunk one side of the adjacency: the entries of the node map in its
    // order, then those of the value nodes in the order of their sequence
    // numbers, which is that of their slots in the array, each as far as it
    // holds the side and the filter keeps it. The
    // value nodes come last in both sections, which is what lets a load
    // leave them out of the reserve of the node map
    // (node_map_sizing::without_value_nodes).
    const auto write_side = [&](const DirectoryPosition position, const char* const which, adjacency_set node_entry::* const side, const size_t sideKept, const size_t sideChunkCount)
    {
        auto               mapIt = _nodes.begin();
        ValueSlots::Cursor value(_values.slots());
        // The run of value nodes that the walk has handed out, from the
        // slot `slot` up to `end`: the number of a value node in it is its
        // slot and `ahead`, the numbers without a slot below it.
        std::uint64_t slot  = 0;
        std::uint64_t end   = 0;
        std::uint64_t ahead = 0;
        // The next entry of the side: the node and its adjacency.
        const auto next = [&]() -> std::pair<Node, const adjacency_set*>
        {
            for (; mapIt != _nodes.end(); ++mapIt)
            {
                if (!kept(mapIt->first) || (mapIt->second.*side).is_absent()) continue;
                const std::pair<Node, const adjacency_set*> entry{mapIt->first, &(mapIt->second.*side)};
                ++mapIt;
                return entry;
            }
            for (;;)
            {
                for (; slot < end; ++slot)
                {
                    const adjacency_set& adjacency = _value_nodes[static_cast<size_t>(slot)].*side;
                    if (adjacency.is_absent()) continue;
                    const Node node = ValueStore::id_class | static_cast<Node>(slot + ahead);
                    if (!kept(node)) continue;
                    ++slot;
                    return {node, &adjacency};
                }
                if (value.done() || value.slot() >= _value_nodes.size()) break;
                slot  = value.slot();
                end   = value.run_end(_value_nodes.size());
                ahead = value.sequence() - slot;
                value.skip_run();
            }
            throw std::logic_error(std::string("Saving: the ") + which + " section holds fewer entries than were counted for it");
        };

        for (size_t chunkIdx = 0; chunkIdx < sideChunkCount; ++chunkIdx)
        {
            const size_t thisChunkSize = std::min(chunkSize, sideKept - chunkIdx * chunkSize);

            ::capnp::MallocMessageBuilder chunkMessage(firstSegmentWords(thisChunkSize));
            auto                          chunk = chunkMessage.initRoot<AdjChunk>();
            chunk.setWhich(which);
            chunk.setChunkIndex(static_cast<uint32_t>(chunkIdx));

            auto pairList = chunk.initPairs(thisChunkSize);
            for (size_t i = 0; i < thisChunkSize; ++i)
            {
                const auto [node, neighbours] = next();
                pairList[i].setNode(node);
                const std::vector<Node> sorted = kept_neighbours(*neighbours);
                auto                    adj    = pairList[i].initAdj(sorted.size());
                for (size_t j = 0; j < sorted.size(); ++j)
                {
                    adj.set(j, sorted[j]);
                }
            }
            write_chunk(position, chunkIdx, chunkMessage, thisChunkSize);
        }
    };
    write_side(left_position, "left", &node_entry::left, leftKept, leftChunkCount);
    write_side(right_position, "right", &node_entry::right, rightKept, rightChunkCount);

    // Chunk _name_of_node
    // Note: string_view::data() is null-terminated here because the pool
    // stores std::string objects and string_view points into them.
    //
    // chunkIndex is assigned section-globally (it keeps counting across
    // language boundaries) so that it is unique within the section and
    // equals the chunk's sequential position in the stream. This keeps
    // the stream-position-based loader (loadNameOfNodeChunks, selects by
    // `i`) and the chunkIndex-based loader (loadNameOfNodeChunkFromPath,
    // selects by getChunkIndex()) in agreement. A per-language restart
    // would make several chunks share chunkIndex 0, 1, ...
    uint32_t nameOfNodeChunkIndex = 0;
    for (const auto& langMap : _name_of_node)
    {
        std::string                                    lang = langMap.first;
        const auto&                                    map  = langMap.second;
        std::vector<std::pair<Node, std::string_view>> sorted;
        sorted.reserve(nameOfNodeKept[lang]);
        for (const auto& entry : map)
        {
            if (kept(entry.first)) sorted.emplace_back(entry.first, entry.second);
        }
        std::sort(sorted.begin(), sorted.end(), [](const auto& a, const auto& b)
                  { return a.first < b.first; });

        auto   it        = sorted.begin();
        size_t numChunks = (sorted.size() + chunkSize - 1) / chunkSize;
        for (size_t chunkIdx = 0; chunkIdx < numChunks; ++chunkIdx)
        {
            const size_t thisSize = std::min(chunkSize, sorted.size() - chunkIdx * chunkSize);

            ::capnp::MallocMessageBuilder chunkMessage(firstSegmentWords(thisSize));
            auto                          chunk = chunkMessage.initRoot<NameChunk>();
            chunk.setLang(lang);
            chunk.setChunkIndex(nameOfNodeChunkIndex);

            auto pairs = chunk.initPairs(thisSize);
            for (size_t i = 0; i < thisSize; ++i, ++it)
            {
                pairs[i].setKey(it->first);
                // Pool-backed string_view: data() is null-terminated
                pairs[i].setValue(it->second.data());
            }
            write_chunk(name_of_node_position, nameOfNodeChunkIndex++, chunkMessage, thisSize);
        }
    }

    // Chunk _node_of_name
    // chunkIndex is assigned section-globally; see _name_of_node above.
    uint32_t nodeOfNameChunkIndex = 0;
    for (const auto& langMap : _node_of_name)
    {
        std::string                                    lang = langMap.first;
        const auto&                                    map  = langMap.second;
        std::vector<std::pair<std::string_view, Node>> sorted;
        sorted.reserve(nodeOfNameKept[lang]);
        const handed_on_map* const handed = handed_on_in(lang);
        for (const auto& entry : map)
        {
            if (const Node holder = holder_written(handed, entry.first, entry.second); holder != 0) sorted.emplace_back(entry.first, holder);
        }
        std::sort(sorted.begin(), sorted.end(), [](const auto& a, const auto& b)
                  { return a.first < b.first; });

        auto   it        = sorted.begin();
        size_t numChunks = (sorted.size() + chunkSize - 1) / chunkSize;
        for (size_t chunkIdx = 0; chunkIdx < numChunks; ++chunkIdx)
        {
            const size_t thisSize = std::min(chunkSize, sorted.size() - chunkIdx * chunkSize);

            ::capnp::MallocMessageBuilder chunkMessage(firstSegmentWords(thisSize));
            auto                          chunk = chunkMessage.initRoot<NodeNameChunk>();
            chunk.setLang(lang);
            chunk.setChunkIndex(nodeOfNameChunkIndex);

            auto pairs = chunk.initPairs(thisSize);
            for (size_t i = 0; i < thisSize; ++i, ++it)
            {
                // Pool-backed string_view: data() is null-terminated
                pairs[i].setKey(it->first.data());
                pairs[i].setValue(it->second);
            }
            write_chunk(node_of_name_position, nodeOfNameChunkIndex++, chunkMessage, thisSize);
        }
    }

    // Chunk the annotations, after every section that an older engine
    // processes: it halts just before them.
    if (annotationChunkCount != 0)
    {
        std::shared_lock lock_annotations(_mtx_annotations);

        std::vector<std::pair<Node, const node_annotations::value_type*>> entries;
        entries.reserve(annotationEntries);
        for (const Node node : annotated)
        {
            for (const auto& entry : _annotations.find(node)->second)
                entries.emplace_back(node, &entry);
        }

        for (size_t chunkIdx = 0; chunkIdx < annotationChunkCount; ++chunkIdx)
        {
            const size_t first    = chunkIdx * chunkSize;
            const size_t thisSize = std::min(chunkSize, entries.size() - first);

            ::capnp::MallocMessageBuilder chunkMessage(firstSegmentWords(thisSize));
            auto                          chunk = chunkMessage.initRoot<AnnotationChunk>();
            chunk.setChunkIndex(static_cast<uint32_t>(chunkIdx));

            auto list = chunk.initEntries(static_cast<::capnp::uint>(thisSize));
            for (size_t i = 0; i < thisSize; ++i)
            {
                const auto& [node, entry] = entries[first + i];
                const auto& [key, values] = *entry;
                auto written              = list[static_cast<::capnp::uint>(i)];
                written.setNode(node);
                written.setKey(::capnp::Text::Reader(key.data(), key.size()));
                auto texts = written.initValues(static_cast<::capnp::uint>(values.size()));
                for (size_t j = 0; j < values.size(); ++j)
                    texts.set(static_cast<::capnp::uint>(j), ::capnp::Text::Reader(values[j].data(), values[j].size()));
            }
            write_chunk(annotation_position, chunkIdx, chunkMessage, thisSize);
        }
    }

    // Chunk the value store, behind every section that an engine without
    // value nodes reads. A chunk holds the values of one datatype in the
    // order of their ids: the ids, the end of each lexical form within the
    // text of the chunk, and the tags that occur in it, which each value
    // names by its position among them. The values of a chunk are read from
    // the records of the store (ValueStore::SectionWalk), through a buffer
    // for the sequence numbers of as many values as a chunk holds, so the
    // section needs the message of one chunk and that buffer, and nothing
    // that grows with the number of values, as every other section does.
    if (!valuePlan.section.chunks.empty())
    {
        std::shared_lock<std::shared_mutex> lock_values(_smtx_values);
        auto                                walk = _values.walk_section(valuePlan.section, serialization::chunk_entries, [keep](const std::uint64_t sequence)
                                                                        { return keep == nullptr || keep->find(ValueStore::id_class | static_cast<Node>(sequence)) != keep->end(); });
        for (size_t chunkIdx = 0; chunkIdx < valuePlan.section.chunks.size(); ++chunkIdx)
        {
            const ValueStore::SectionPlan::Chunk& planned = valuePlan.section.chunks[chunkIdx];
            const size_t                          count   = planned.values;

            ::capnp::MallocMessageBuilder chunkMessage(static_cast<::capnp::uint>(serialization::value_first_segment_words(count, planned.text_bytes)));
            auto                          chunk = chunkMessage.initRoot<ValueChunk>();
            chunk.setChunkIndex(static_cast<uint32_t>(chunkIdx));
            const std::string& datatype = _values.datatype_at(planned.datatype);
            chunk.setDatatype(::capnp::Text::Reader(datatype.data(), datatype.size()));

            const bool tagged = _values.tagged(planned.datatype);
            auto       nodes  = chunk.initNodes(static_cast<::capnp::uint>(count));
            auto       ends   = chunk.initEnds(static_cast<::capnp::uint>(count));
            auto       text   = chunk.initText(static_cast<::capnp::uint>(planned.text_bytes));
            auto       tagOf  = chunk.initTagIndex(static_cast<::capnp::uint>(tagged ? count : 0));

            // The tags of the chunk in the order in which its values first
            // name them, and the position of each among them.
            std::vector<std::uint32_t>                                 chunkTags;
            ankerl::unordered_dense::map<std::uint32_t, std::uint32_t> positionOfTag;

            std::uint64_t written = 0;
            size_t        entered = 0;
            walk.values(chunkIdx, [&](const std::uint64_t sequence, const auto& value)
                        {
                nodes.set(static_cast<::capnp::uint>(entered), ValueStore::id_class | static_cast<Node>(sequence));
                value.lexical_pieces([&](const std::string_view piece)
                                     {
                    std::memcpy(text.begin() + written, piece.data(), piece.size());
                    written += piece.size(); });
                ends.set(static_cast<::capnp::uint>(entered), static_cast<std::uint32_t>(written));
                if (tagged)
                {
                    const std::uint32_t tag      = value.tag();
                    const auto [position, fresh] = positionOfTag.try_emplace(tag, static_cast<std::uint32_t>(chunkTags.size()));
                    if (fresh) chunkTags.push_back(tag);
                    tagOf.set(static_cast<::capnp::uint>(entered), position->second);
                }
                ++entered; });
            if (entered != count || written != planned.text_bytes) throw std::logic_error("Saving: values chunk " + std::to_string(chunkIdx) + " holds other values than were laid out for it");

            auto tags = chunk.initTags(static_cast<::capnp::uint>(chunkTags.size()));
            for (size_t i = 0; i < chunkTags.size(); ++i)
            {
                const std::string& tag = _values.tag_at(chunkTags[i]);
                tags.set(static_cast<::capnp::uint>(i), ::capnp::Text::Reader(tag.data(), tag.size()));
            }
            write_chunk(value_position, chunkIdx, chunkMessage, count);
        }
    }

    // Every chunk now occupies its designated position, and the directory
    // is written over its zeros. The output writes directly to the
    // descriptor without buffering, so the descriptor is where the output
    // stands.
    #if defined(_WIN32)
    const bool positioned = _lseeki64(fileno(file), static_cast<__int64>(directoryOffset), SEEK_SET) >= 0;
    #else
    const bool positioned = lseek(fileno(file), static_cast<off_t>(directoryOffset), SEEK_SET) >= 0;
    #endif
    if (!positioned)
    {
        throw std::runtime_error("Failed to write the chunk directory of " + filename);
    }
    directory.write(output);
}
#endif

#ifndef __EMSCRIPTEN__
// kj reports through kj::Exception, whose what() carries a C++ source
// location and a hex stack trace. Neither belongs in front of someone
// who typed a file name; what does belong there is whether the graph
// they had is still the graph they have.
std::string Zelph::Impl::read_error_text(const std::string& filename, const kj::Exception& e, const bool state_discarded)
{
    const std::string text = "Failed to read '" + filename
                           + "' as a zelph .bin file (truncated, or not a .bin at all): "
                           + std::string(e.getDescription().cStr());
    return state_discarded ? discarded_text(text) : text;
}

// The message accompanying a load that failed after discarding the
// session's graph: it states this, unless it already does.
std::string Zelph::Impl::discarded_text(const std::string& message)
{
    static const std::string note = "The previous network was already discarded -- use .new to start over";
    if (message.find(note) != std::string::npos) return message;

    // A message that ends its own sentence, as one that closes with a
    // description from kj does, gets no second full stop.
    const bool ended = !message.empty() && message.back() == '.';
    return message + (ended ? " " : ". ") + note;
}

// Rethrows the exception that a load raised and that the caller is handling.
// After the load has discarded the session's graph, any subsequent failure
// says so: a chunk read via a manifest, the sequential load of the .bin it
// falls back to, the reserve of the node map. A failure occurring before the
// discard leaves the graph unchanged, and it is rethrown in its original
// state.
void Zelph::Impl::rethrow_load_failure(const bool state_discarded)
{
    if (state_discarded)
    {
        try
        {
            throw;
        }
        catch (const std::exception& e)
        {
            throw std::runtime_error(discarded_text(e.what()));
        }
    }
    throw;
}
#endif

#ifndef __EMSCRIPTEN__
bool Zelph::Impl::loadFromFile(const std::string& filename, bool& negation_conditions)
{
    #ifdef _WIN32
        #define fileno _fileno
    #endif
    FILE* file = fopen(filename.c_str(), "rb");
    if (!file)
    {
        throw std::runtime_error("Failed to open file for reading: " + filename);
    }

    bool state_cleared = false;

    try
    {
        ::capnp::ReaderOptions options;
        options.traversalLimitInWords = 1ULL << 32;
        options.nestingLimit          = 128;

        kj::FdInputStream                      rawInput(fileno(file));
        zelph::io::CountingBufferedInputStream bufferedInput(rawInput);

        ::capnp::MallocMessageBuilder header;
        const auto                    directory = read_checked_header(filename, bufferedInput, options, header);
        const auto                    impl      = header.getRoot<ZelphImpl>().asReader();

        const bool template_ids = impl.getTemplateIds();
        negation_conditions     = impl.getNegationConditions();

        uint32_t leftChunkCount       = impl.getLeftChunkCount();
        uint32_t rightChunkCount      = impl.getRightChunkCount();
        uint32_t nameOfNodeChunkCount = impl.getNameOfNodeChunkCount();
        uint32_t nodeOfNameChunkCount = impl.getNodeOfNameChunkCount();
        uint32_t annotationChunkCount = impl.getAnnotationChunkCount();
        uint32_t valueChunkCount      = impl.getValueChunkCount();

        // Following the header, on which a file that is not a network fails,
        // and its chunk directory, which refuses a file that it does not
        // match: in such a case, the session's graph is not altered. From
        // this point onward, the file takes the place of the graph, meaning
        // the session's nodes, names, and clusters are discarded before the
        // first write, and a failure during the operation results in a part
        // of the file being retained in the graph.
        clear_loaded_state();
        state_cleared = true;
        const ValueOrderGuard order_guard{*this};
        loadSmallData(impl);
        // The node map takes every node stored in the chunks, as recorded by
        // the directory; a file lacking a directory allows it to expand
        // instead.
        if (directory)
        {
            reserve_for_load(node_map_sizing::load_reserve(map_entries(*directory, FileSection::LEFT), map_entries(*directory, FileSection::RIGHT), whole_section, whole_section));
            // The content index of the value store is not in the file: the
            // load builds it from the value chunks, and sizes it once for
            // the values they hold.
            std::unique_lock<std::shared_mutex> lock_values(_smtx_values);
            _values.reserve(value_entries(*directory, whole_section));
        }

        {
            io::OutputStream line(_output, io::OutputChannel::Diagnostic, true);
            line << "Loading: left chunks=" << leftChunkCount << ", right chunks=" << rightChunkCount
                 << ", nameOfNode chunks=" << nameOfNodeChunkCount << ", nodeOfName chunks=" << nodeOfNameChunkCount;
            if (annotationChunkCount != 0) line << ", annotation chunks=" << annotationChunkCount;
            if (valueChunkCount != 0) line << ", value chunks=" << valueChunkCount;
        }

        loadLeftRightChunks(bufferedInput, options, leftChunkCount, rightChunkCount);
        finish_load();
        loadNameOfNodeChunks(bufferedInput, options, nameOfNodeChunkCount);
        loadNodeOfNameChunks(bufferedInput, options, nodeOfNameChunkCount);
        loadAnnotationChunks(bufferedInput, options, annotationChunkCount);
        loadValueChunks(bufferedInput, options, valueChunkCount);
        order_value_nodes();
        report_loaded_values();
        _loaded_view = false;

        io::OutputStream(_output, io::OutputChannel::Diagnostic, true) << "String pool size after load: " << _string_pool.size();

        fclose(file);

        // Enable predicate-index sidecar I/O for this file and take the
        // validation snapshot of the freshly loaded, unmodified graph.
        _pidx_base       = filename;
        _pidx_node_count = _nodes.size() - _absent_left;
        _pidx_last       = _last;
        _pidx_last_var   = _last_var;
        // The value nodes take no id from the node counter and stand
        // outside the node map, so neither number above moves with them:
        // the literal counter and their number do.
        _pidx_literal_counter  = _values.counter();
        _pidx_value_node_count = _value_nodes_live;
        {
            std::unique_lock lock(_pred_idx_mtx);
            _pidx_changed.clear();
        }
        _pidx_io_enabled.store(true, std::memory_order_release);
        return template_ids;
    }
    catch (const kj::Exception& e)
    {
        // After the header, the session's graph is no longer available and the
        // file has been read incompletely: indicate this. The handle gets
        // closed with every throw.
        fclose(file);
        throw std::runtime_error(read_error_text(filename, e, state_cleared));
    }
    catch (...)
    {
        fclose(file);
        throw;
    }
}
#endif

#ifndef __EMSCRIPTEN__
void Zelph::Impl::loadFromFile(const std::string& filename, const Zelph::BinChunkSelection& selection, const bool skip_payload)
{
    #ifdef _WIN32
        #define fileno _fileno
    #endif
    FILE* file = fopen(filename.c_str(), "rb");
    if (!file)
    {
        throw std::runtime_error("Failed to open file for reading: " + filename);
    }

    bool state_cleared = false;

    try
    {
        ::capnp::ReaderOptions options;
        options.traversalLimitInWords = 1ULL << 32;
        options.nestingLimit          = 128;

        kj::FdInputStream                      rawInput(fileno(file));
        zelph::io::CountingBufferedInputStream bufferedInput(rawInput);

        ::capnp::MallocMessageBuilder header;
        const auto                    directory = read_checked_header(filename, bufferedInput, options, header);
        const auto                    impl      = header.getRoot<ZelphImpl>().asReader();

        uint32_t leftChunkCount       = impl.getLeftChunkCount();
        uint32_t rightChunkCount      = impl.getRightChunkCount();
        uint32_t nameOfNodeChunkCount = impl.getNameOfNodeChunkCount();
        uint32_t nodeOfNameChunkCount = impl.getNodeOfNameChunkCount();
        uint32_t annotationChunkCount = impl.getAnnotationChunkCount();
        uint32_t valueChunkCount      = impl.getValueChunkCount();
        auto     leftSelector         = detail::normalize_chunk_selector(selection.left, leftChunkCount, selection.left_explicit);
        auto     rightSelector        = detail::normalize_chunk_selector(selection.right, rightChunkCount, selection.right_explicit);
        auto     nameOfNodeSelector   = detail::normalize_chunk_selector(selection.nameOfNode, nameOfNodeChunkCount, selection.name_of_node_explicit);
        auto     nodeOfNameSelector   = detail::normalize_chunk_selector(selection.nodeOfName, nodeOfNameChunkCount, selection.node_of_name_explicit);
        auto     valuesSelector       = detail::normalize_chunk_selector(selection.values, valueChunkCount, selection.values_explicit);

        const detail::chunk_selector* leftSelectorPtr       = selection.left_explicit ? &leftSelector : nullptr;
        const detail::chunk_selector* rightSelectorPtr      = selection.right_explicit ? &rightSelector : nullptr;
        const detail::chunk_selector* nameOfNodeSelectorPtr = selection.name_of_node_explicit ? &nameOfNodeSelector : nullptr;
        const detail::chunk_selector* nodeOfNameSelectorPtr = selection.node_of_name_explicit ? &nodeOfNameSelector : nullptr;
        const detail::chunk_selector* valuesSelectorPtr     = selection.values_explicit ? &valuesSelector : nullptr;

        const size_t requestedLeftChunks       = selection.left_explicit ? leftSelector.size() : leftChunkCount;
        const size_t requestedRightChunks      = selection.right_explicit ? rightSelector.size() : rightChunkCount;
        const size_t requestedNameOfNodeChunks = selection.name_of_node_explicit ? nameOfNodeSelector.size() : nameOfNodeChunkCount;
        const size_t requestedNodeOfNameChunks = selection.node_of_name_explicit ? nodeOfNameSelector.size() : nodeOfNameChunkCount;
        const size_t requestedValueChunks      = selection.values_explicit ? valuesSelector.size() : valueChunkCount;

        // BEFORE the graph is touched. A selector naming a chunk the
        // file does not have is the most ordinary way to get this
        // command wrong -- a typo -- and it used to arrive after
        // clear_loaded_state(), which leaves a network without even
        // its core nodes: every following statement then failed with
        // "requested left node 1 does not exist" and only .new got
        // the session back.
        validate_chunk_selector(leftSelector, leftChunkCount, "left");
        validate_chunk_selector(rightSelector, rightChunkCount, "right");
        validate_chunk_selector(nameOfNodeSelector, nameOfNodeChunkCount, "nameOfNode");
        validate_chunk_selector(nodeOfNameSelector, nodeOfNameChunkCount, "nodeOfName");
        validate_chunk_selector(valuesSelector, valueChunkCount, "values");

        {
            // A network without value nodes has no value section, and the
            // line names the section only for one that has.
            io::OutputStream line(_output, io::OutputChannel::Diagnostic, true);
            line << "Partial loading: left chunks=" << requestedLeftChunks << "/" << leftChunkCount
                 << ", right chunks=" << requestedRightChunks << "/" << rightChunkCount
                 << ", nameOfNode chunks=" << requestedNameOfNodeChunks << "/"
                 << nameOfNodeChunkCount
                 << ", nodeOfName chunks=" << requestedNodeOfNameChunks << "/"
                 << nodeOfNameChunkCount;
            if (valueChunkCount != 0) line << ", value chunks=" << requestedValueChunks << "/" << valueChunkCount;
            line << ", skip_payload=" << (skip_payload ? "true" : "false");
        }

        clear_loaded_state();
        state_cleared = true;
        const ValueOrderGuard order_guard{*this};
        _names_loaded_partially.store(skip_payload
                                          || (nameOfNodeSelectorPtr != nullptr && nameOfNodeSelector.size() != nameOfNodeChunkCount)
                                          || (nodeOfNameSelectorPtr != nullptr && nodeOfNameSelector.size() != nodeOfNameChunkCount),
                                      std::memory_order_relaxed);
        loadSmallData(impl);

        if (skip_payload)
        {
            io::OutputStream(_output, io::OutputChannel::Diagnostic, true) << "Header-only file load complete.";
            fclose(file);
            return;
        }

        // What each section is asked for. A selector that is present
        // but empty is `=none`: the section is wanted for nothing.
        const bool want_left_right   = leftSelectorPtr == nullptr || !leftSelector.empty()
                                    || rightSelectorPtr == nullptr || !rightSelector.empty();
        const bool want_name_of_node = nameOfNodeSelectorPtr == nullptr || !nameOfNodeSelector.empty();
        const bool want_node_of_name = nodeOfNameSelectorPtr == nullptr || !nodeOfNameSelector.empty();
        const bool want_values       = valueChunkCount != 0 && (valuesSelectorPtr == nullptr || !valuesSelector.empty());

        // THIS STREAM IS SEQUENTIAL. A section that is not read is not
        // consumed either, so everything after it would be parsed from
        // the wrong offset -- and capnp does not necessarily complain:
        // `left=none right=none` made the name section read adjacency
        // chunks, which surfaced as "Error converting UTF-8 to string
        // for name_of_node key 1" for every core node and left the
        // network without names. A section may therefore be skipped
        // only when nothing AFTER it is wanted; the loaders themselves
        // already consume a chunk they do not keep, which is what makes
        // a partial selection inside a section work.
        //
        // The manifest path is unaffected: it seeks to each chunk's
        // offset instead of streaming past the others.
        //
        // The value section stands last, behind the annotations, which a
        // partial load does not read: a load that wants a chunk of it reads
        // past every section before it.
        if (want_left_right || want_name_of_node || want_node_of_name || want_values)
        {
            // The nodes contained within the selected chunks, as recorded by
            // the directory, and nothing for a chunk that is merely read past.
            if (directory)
            {
                reserve_for_load(node_map_sizing::load_reserve(map_entries(*directory, FileSection::LEFT), map_entries(*directory, FileSection::RIGHT), leftSelectorPtr, rightSelectorPtr));
                if (want_values)
                {
                    std::unique_lock<std::shared_mutex> lock_values(_smtx_values);
                    _values.reserve(value_entries(*directory, valuesSelectorPtr));
                }
            }
            loadLeftRightChunks(bufferedInput,
                                options,
                                leftChunkCount,
                                rightChunkCount,
                                leftSelectorPtr,
                                rightSelectorPtr);
            finish_load();
        }
        if (want_name_of_node || want_node_of_name || want_values)
        {
            loadNameOfNodeChunks(bufferedInput, options, nameOfNodeChunkCount, nameOfNodeSelectorPtr);
        }
        if (want_node_of_name || want_values)
        {
            loadNodeOfNameChunks(bufferedInput, options, nodeOfNameChunkCount, nodeOfNameSelectorPtr);
        }
        if (want_values)
        {
            skipAnnotationChunks(bufferedInput, options, annotationChunkCount);
            loadValueChunks(bufferedInput, options, valueChunkCount, valuesSelectorPtr);
        }
        order_value_nodes();
        report_loaded_values();

        io::OutputStream(_output, io::OutputChannel::Diagnostic, true) << "String pool size after partial load: " << _string_pool.size();

        fclose(file);
    }
    catch (const kj::Exception& e)
    {
        fclose(file);
        throw std::runtime_error(read_error_text(filename, e, state_cleared));
    }
    catch (...)
    {
        fclose(file);
        throw;
    }
}
#endif
