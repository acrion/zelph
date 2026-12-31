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

#include "io/bin_inspect.hpp"

#include "io/chunk_directory.hpp"
#include "zelph.capnp.h"

#include <capnp/message.h>
#include <capnp/serialize-packed.h>
#include <kj/io.h>

#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <ios>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace zelph::io
{
    namespace
    {
        class CountingInputStream : public kj::InputStream
        {
        public:
            explicit CountingInputStream(kj::InputStream& inner)
                : _inner(inner)
            {
            }

            size_t tryRead(void* buffer, size_t minBytes, size_t maxBytes) override
            {
                auto n = _inner.tryRead(buffer, minBytes, maxBytes);
                _count += n;
                return n;
            }

            void skip(size_t bytes) override
            {
                _inner.skip(bytes);
                _count += bytes;
            }

            uint64_t bytes_read() const
            {
                return _count;
            }

        private:
            kj::InputStream& _inner;
            uint64_t         _count{0};
        };
    }

    // Cap'n Proto and kj report through kj::Exception, whose what() carries a
    // C++ source location and a hex stack trace. Neither means anything to
    // someone who typed a file name, and the two failures they cover here --
    // the file is not a zelph .bin at all, or it stops in the middle -- are
    // exactly what such a person needs told.
    [[noreturn]] void rethrow_bin_error(const std::string&   command,
                                        const std::string&   filename,
                                        const kj::Exception& e)
    {
        const std::string detail(e.getDescription().cStr());
        throw std::runtime_error(
            "Command " + command + ": '" + filename
            + "' is not a readable zelph .bin file (truncated, or not a .bin at all): "
            + detail);
    }

    ::capnp::ReaderOptions make_bin_reader_options()
    {
        ::capnp::ReaderOptions options;
        options.traversalLimitInWords = 1ULL << 32;
        options.nestingLimit          = 128;
        return options;
    }

    BinHeaderStats read_bin_header_stats(const std::string& command, const std::string& filename)
    {
        FILE* file = fopen(filename.c_str(), "rb");
        if (!file)
        {
            throw std::runtime_error("Command " + command + ": Failed to open file '" + filename + "'");
        }

        try
        {
            BinHeaderStats stats;
            stats.file_size_bytes = std::filesystem::file_size(filename);

            kj::FdInputStream           raw_input(fileno(file));
            CountingBufferedInputStream counting_input(raw_input);

            auto           options = make_bin_reader_options();
            DeclaredChunks declared_counts;

            {
                ::capnp::PackedMessageReader main_message(counting_input, options);
                auto                         impl = main_message.getRoot<zelph::network::ZelphImpl>();

                stats.left_chunk_count   = impl.getLeftChunkCount();
                stats.right_chunk_count  = impl.getRightChunkCount();
                stats.name_of_node_count = impl.getNameOfNodeChunkCount();
                stats.node_of_name_count = impl.getNodeOfNameChunkCount();
                stats.annotation_count   = impl.getAnnotationChunkCount();
                stats.value_count        = impl.getValueChunkCount();
                stats.has_directory      = impl.getChunkDirectory();
                declared_counts          = declared_chunks(impl);
            }
            // Measured after the reader is gone; see read_bin_index_data.
            stats.header_length_bytes = counting_input.bytes_read();

            // The counts are whatever the header says. They are believed
            // everywhere downstream, so rule out the ones the file cannot
            // possibly back -- a corrupted header that still parses declares
            // chunk counts in the billions.
            const uint64_t declared = static_cast<uint64_t>(stats.left_chunk_count)
                                    + stats.right_chunk_count
                                    + stats.name_of_node_count
                                    + stats.node_of_name_count
                                    + stats.annotation_count
                                    + stats.value_count;
            if (stats.header_length_bytes + declared * kMinimumChunkBytes > stats.file_size_bytes)
            {
                // No fclose here: the catch(...) below owns the handle.
                throw std::runtime_error(
                    "Command .stat-file: '" + filename + "' declares " + std::to_string(declared)
                    + " chunks, which do not fit in " + std::to_string(stats.file_size_bytes)
                    + " bytes -- the header is corrupted or the file is truncated");
            }

            // The directory is checked against the file's size, which reads no
            // chunk either: a file truncated after its header is reported here
            // as one whose directory does not match, unless it ends so near the
            // header that the prior check has already refused it.
            if (stats.has_directory)
            {
                try
                {
                    const ChunkDirectory directory = read_chunk_directory(counting_input, stats.header_length_bytes, stats.file_size_bytes, declared_counts);
                    stats.directory_deviations     = directory_deviations(directory, declared_counts, stats.file_size_bytes);
                }
                catch (const DirectoryUnreadable& e)
                {
                    stats.directory_deviations.emplace_back(e.what());
                }
            }

            fclose(file);
            return stats;
        }
        catch (const kj::Exception& e)
        {
            fclose(file);
            rethrow_bin_error(command, filename, e);
        }
        catch (...)
        {
            fclose(file);
            throw;
        }
    }

    BinIndexData read_bin_index_data(const std::string& command, const std::string& filename)
    {
        FILE* file = fopen(filename.c_str(), "rb");
        if (!file)
        {
            throw std::runtime_error("Command " + command + ": Failed to open file '" + filename + "'");
        }

        try
        {
            BinIndexData data;
            data.filename              = filename;
            data.stats.file_size_bytes = std::filesystem::file_size(filename);

            kj::FdInputStream           raw_input(fileno(file));
            CountingBufferedInputStream counting_input(raw_input);
            auto                        options = make_bin_reader_options();

            // A PackedMessageReader reads its segments lazily. Here we only touch the
            // root struct (chunkIndex / which / lang), which lives in segment 0, so
            // any further segments stay unread until the reader is destroyed. The
            // destructor then skips the remaining segments to position the stream at
            // the start of the next message. We must therefore measure the consumed
            // byte count *after* the reader has been destroyed; measuring it while
            // the reader is still alive yields a length that only covers segment 0,
            // which produces a gap before the next chunk for large multi-segment
            // chunks (those exceeding the 512 MiB first segment of saveToFile's
            // MallocMessageBuilder(1u << 26)).
            uint64_t       header_offset = counting_input.bytes_read();
            DeclaredChunks declared;
            {
                ::capnp::PackedMessageReader main_message(counting_input, options);
                auto                         impl = main_message.getRoot<zelph::network::ZelphImpl>();
                data.stats.left_chunk_count       = impl.getLeftChunkCount();
                data.stats.right_chunk_count      = impl.getRightChunkCount();
                data.stats.name_of_node_count     = impl.getNameOfNodeChunkCount();
                data.stats.node_of_name_count     = impl.getNodeOfNameChunkCount();
                data.stats.annotation_count       = impl.getAnnotationChunkCount();
                data.stats.value_count            = impl.getValueChunkCount();
                data.stats.has_directory          = impl.getChunkDirectory();
                declared                          = declared_chunks(impl);
            }
            data.header_length_bytes = counting_input.bytes_read() - header_offset;

            // The range the index refers to as the header runs up to the
            // first chunk, thereby encompassing the chunk directory: a load
            // via a manifest fetches the header using that range and finds
            // the directory within it. A directory that does not match the
            // file is reported before the walk, which would otherwise only
            // fail later and with less precision if the file were truncated.
            std::optional<ChunkDirectory> directory;
            if (data.stats.has_directory)
            {
                try
                {
                    directory = read_chunk_directory(counting_input, data.header_length_bytes, data.stats.file_size_bytes, declared);
                }
                catch (const DirectoryUnreadable& e)
                {
                    throw std::runtime_error("Command " + command + ": the chunk directory of '" + filename + "' cannot be read: " + e.what());
                }
                if (const auto deviations = directory_deviations(*directory, declared, data.stats.file_size_bytes); !deviations.empty())
                {
                    throw std::runtime_error("Command " + command + ": the chunk directory of '" + filename
                                             + "' does not match the file: " + describe_deviations(deviations));
                }
                data.header_length_bytes = directory->chunks_begin();
            }

            auto read_adj_chunks = [&](uint32_t                  count,
                                       std::vector<BinChunkRef>& target)
            {
                target.reserve(count);
                for (uint32_t i = 0; i < count; ++i)
                {
                    uint64_t    before = counting_input.bytes_read();
                    BinChunkRef ref;
                    ref.offset = before;
                    {
                        ::capnp::PackedMessageReader chunk_message(counting_input, options);
                        auto                         chunk = chunk_message.getRoot<zelph::network::AdjChunk>();
                        ref.chunk_index                    = chunk.getChunkIndex();
                        ref.which                          = chunk.getWhich().cStr();
                        ref.entries                        = chunk.getPairs().size();
                    }
                    // Measured after chunk_message is destroyed: the destructor has now
                    // skipped all remaining segments of this message.
                    ref.length = counting_input.bytes_read() - before;
                    target.push_back(std::move(ref));
                }
            };

            read_adj_chunks(data.stats.left_chunk_count, data.left_chunks);
            read_adj_chunks(data.stats.right_chunk_count, data.right_chunks);

            data.name_of_node_chunks.reserve(data.stats.name_of_node_count);
            for (uint32_t i = 0; i < data.stats.name_of_node_count; ++i)
            {
                uint64_t    before = counting_input.bytes_read();
                BinChunkRef ref;
                ref.offset = before;
                {
                    ::capnp::PackedMessageReader chunk_message(counting_input, options);
                    auto                         chunk = chunk_message.getRoot<zelph::network::NameChunk>();
                    ref.chunk_index                    = chunk.getChunkIndex();
                    ref.lang                           = chunk.getLang().cStr();
                    ref.entries                        = chunk.getPairs().size();
                }
                ref.length = counting_input.bytes_read() - before;
                data.name_of_node_chunks.push_back(std::move(ref));
            }

            data.node_of_name_chunks.reserve(data.stats.node_of_name_count);
            for (uint32_t i = 0; i < data.stats.node_of_name_count; ++i)
            {
                uint64_t    before = counting_input.bytes_read();
                BinChunkRef ref;
                ref.offset = before;
                {
                    ::capnp::PackedMessageReader chunk_message(counting_input, options);
                    auto                         chunk = chunk_message.getRoot<zelph::network::NodeNameChunk>();
                    ref.chunk_index                    = chunk.getChunkIndex();
                    ref.lang                           = chunk.getLang().cStr();
                    ref.entries                        = chunk.getPairs().size();
                }
                ref.length = counting_input.bytes_read() - before;
                data.node_of_name_chunks.push_back(std::move(ref));
            }

            data.annotation_chunks.reserve(data.stats.annotation_count);
            for (uint32_t i = 0; i < data.stats.annotation_count; ++i)
            {
                uint64_t    before = counting_input.bytes_read();
                BinChunkRef ref;
                ref.offset = before;
                {
                    ::capnp::PackedMessageReader chunk_message(counting_input, options);
                    const auto                   chunk = chunk_message.getRoot<zelph::network::AnnotationChunk>();
                    ref.chunk_index                    = chunk.getChunkIndex();
                    ref.entries                        = chunk.getEntries().size();
                }
                ref.length = counting_input.bytes_read() - before;
                data.annotation_chunks.push_back(std::move(ref));
            }

            data.value_chunks.reserve(data.stats.value_count);
            for (uint32_t i = 0; i < data.stats.value_count; ++i)
            {
                uint64_t    before = counting_input.bytes_read();
                BinChunkRef ref;
                ref.offset = before;
                {
                    ::capnp::PackedMessageReader chunk_message(counting_input, options);
                    const auto                   chunk = chunk_message.getRoot<zelph::network::ValueChunk>();
                    ref.chunk_index                    = chunk.getChunkIndex();
                    ref.datatype                       = chunk.getDatatype().cStr();
                    ref.entries                        = chunk.getNodes().size();
                }
                ref.length = counting_input.bytes_read() - before;
                data.value_chunks.push_back(std::move(ref));
            }

            // Each chunk where the directory places it, as long as it says,
            // and with as many entries: a load relies on the directory for
            // its reserves, and this walk is what can tell.
            if (directory)
            {
                std::vector<std::string> deviations;
                const auto               compare = [&](const zelph::network::FileSection section, const std::vector<BinChunkRef>& walked)
                {
                    const auto* listed = directory->find(section);
                    for (std::size_t i = 0; listed != nullptr && i < walked.size() && i < listed->size(); ++i)
                    {
                        const DirectoryChunk& said  = (*listed)[i];
                        const BinChunkRef&    found = walked[i];
                        const std::string     name  = chunk_name(static_cast<std::uint16_t>(section), i);
                        if (said.offset != found.offset)
                        {
                            deviations.push_back("the directory places " + name + " at byte " + std::to_string(said.offset) + ", the file has it at byte "
                                                 + std::to_string(found.offset));
                        }
                        if (said.length != found.length)
                        {
                            deviations.push_back("the directory gives " + name + " " + std::to_string(said.length) + " bytes, it has "
                                                 + std::to_string(found.length));
                        }
                        if (said.entries != found.entries)
                        {
                            deviations.push_back("the directory gives " + name + " " + std::to_string(said.entries) + " entries, it holds "
                                                 + std::to_string(found.entries));
                        }
                    }
                };
                compare(zelph::network::FileSection::LEFT, data.left_chunks);
                compare(zelph::network::FileSection::RIGHT, data.right_chunks);
                compare(zelph::network::FileSection::NAME_OF_NODE, data.name_of_node_chunks);
                compare(zelph::network::FileSection::NODE_OF_NAME, data.node_of_name_chunks);
                compare(zelph::network::FileSection::ANNOTATIONS, data.annotation_chunks);
                compare(zelph::network::FileSection::VALUES, data.value_chunks);
                if (!deviations.empty())
                {
                    throw std::runtime_error("Command " + command + ": the chunk directory of '" + filename
                                             + "' does not match its chunks: " + describe_deviations(deviations));
                }
            }

            fclose(file);
            return data;
        }
        catch (const kj::Exception& e)
        {
            fclose(file);
            rethrow_bin_error(command, filename, e);
        }
        catch (...)
        {
            fclose(file);
            throw;
        }
    }

    void write_bin_index_json(const BinIndexData& data, const std::string& output_filename)
    {
        std::ofstream out(output_filename);
        if (!out.is_open())
        {
            throw std::runtime_error("Command .index-file: Failed to open output file '" + output_filename + "'");
        }

        auto escape_json_string = [](const std::string& value)
        {
            std::ostringstream escaped;
            for (unsigned char ch : value)
            {
                switch (ch)
                {
                case '\"':
                    escaped << "\\\"";
                    break;
                case '\\':
                    escaped << "\\\\";
                    break;
                case '\b':
                    escaped << "\\b";
                    break;
                case '\f':
                    escaped << "\\f";
                    break;
                case '\n':
                    escaped << "\\n";
                    break;
                case '\r':
                    escaped << "\\r";
                    break;
                case '\t':
                    escaped << "\\t";
                    break;
                default:
                    if (ch < 0x20)
                    {
                        escaped << "\\u"
                                << std::hex
                                << std::setw(4)
                                << std::setfill('0')
                                << static_cast<int>(ch)
                                << std::dec
                                << std::setfill(' ');
                    }
                    else
                    {
                        escaped << static_cast<char>(ch);
                    }
                    break;
                }
            }
            return escaped.str();
        };

        auto write_chunk_array = [&](const char* key, const std::vector<BinChunkRef>& refs)
        {
            out << "  \"" << key << "\": [\n";
            for (size_t i = 0; i < refs.size(); ++i)
            {
                const auto& ref = refs[i];
                out << "    {\"chunkIndex\":" << ref.chunk_index
                    << ",\"offset\":" << ref.offset
                    << ",\"length\":" << ref.length;
                if (!ref.which.empty())
                {
                    out << ",\"which\":\"" << escape_json_string(ref.which) << "\"";
                }
                if (!ref.lang.empty())
                {
                    out << ",\"lang\":\"" << escape_json_string(ref.lang) << "\"";
                }
                if (!ref.datatype.empty())
                {
                    out << ",\"datatype\":\"" << escape_json_string(ref.datatype) << "\"";
                }
                out << "}";
                if (i + 1 < refs.size())
                {
                    out << ",";
                }
                out << "\n";
            }
            out << "  ]";
        };

        out << "{\n";
        out << "  \"file\":\"" << escape_json_string(data.filename) << "\",\n";
        out << "  \"header\":{\"offset\":0,\"length\":" << data.header_length_bytes << "},\n";
        write_chunk_array("left", data.left_chunks);
        out << ",\n";
        write_chunk_array("right", data.right_chunks);
        out << ",\n";
        write_chunk_array("nameOfNode", data.name_of_node_chunks);
        out << ",\n";
        write_chunk_array("nodeOfName", data.node_of_name_chunks);
        // Only a file that includes the section lists it, so the index of
        // every file other than that one reads as it did before the
        // section was introduced.
        if (!data.annotation_chunks.empty())
        {
            out << ",\n";
            write_chunk_array("annotations", data.annotation_chunks);
        }
        if (!data.value_chunks.empty())
        {
            out << ",\n";
            write_chunk_array("values", data.value_chunks);
        }
        out << "\n}\n";
    }
}
