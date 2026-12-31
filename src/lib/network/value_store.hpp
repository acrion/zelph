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

#include "network_types.hpp"
#include "serialization_layout.hpp"

#include <ankerl/unordered_dense.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace zelph::network
{
    // The texts of value nodes, the nodes representing RDF literals: for each
    // value node, its lexical form, its datatype, and, for a language-tagged
    // string, its tag, along with the index that finds the node of a literal
    // based on this content. A value node carries no name, and its id holds
    // no hash: the id consists of the class of value nodes together with a
    // sequence number counted by the store, ensuring that two different
    // literals never occupy the same node, and the same literal remains the
    // same node within a network.
    //
    // The store does not synchronize anything on its own. Network holds it
    // behind a lock of its own (Network::_smtx_values): the functions
    // modifying the store execute while holding the lock exclusively, while
    // the others do so while holding it shared.
    //
    // A store that has taken no value has allocated nothing: its index and
    // its two lookup tables are built with the first value (Tables), and
    // clear() releases them again. A session that creates no literal never
    // reaches the store (Network::_values_awake).
    class ValueStore
    {
    public:
        // The class of value nodes within the ids: bits 63..59 equal 00001,
        // and the 59 bits beneath them constitute the sequence number.
        static constexpr Node id_class      = 0x0800000000000000ull;
        static constexpr Node id_class_mask = 0xF800000000000000ull;
        static constexpr Node id_payload    = 0x07FFFFFFFFFFFFFFull;

        // The datatype associated with a language-tagged string. A value
        // carries a tag exactly when this is its datatype, as RDF 1.1
        // specifies for a literal.
        static constexpr std::string_view lang_string = "http://www.w3.org/1999/02/22-rdf-syntax-ns#langString";

        // What the store takes: the bytes comprising a single lexical
        // form, the total bytes of all such forms, the number of
        // datatypes, and the number of tags. The widths of a record bound
        // the last three (see Record). A lexical form is bounded by the
        // text of a chunk of the value section of a file
        // (serialization::value_chunk_text_bytes), below the 2^32 - 1
        // bytes that a record could name: a chunk holds a lexical form
        // whole, so the node of a longer one could be written by no save,
        // and the refusal belongs to the creation of the node, which may
        // stand at the start of a long import, where a save stands at its
        // end. A test gives a store reduced bounds to reach the refusals
        // without filling one.
        struct Limits
        {
            std::uint64_t lexical_bytes{serialization::value_chunk_text_bytes};
            std::uint64_t text_bytes{std::uint64_t{1} << 48};
            std::uint32_t datatypes{std::uint32_t{1} << 24};
            std::uint32_t tags{std::uint32_t{1} << 24};
        };

        struct Parts
        {
            std::string lexical;
            std::string datatype;
            std::string tag; // empty unless the datatype is lang_string
        };

        ValueStore()
            : ValueStore(Limits{})
        {
        }

        explicit ValueStore(const Limits& limits)
            : _limits(limits)
        {
        }

        // The index reads the store via a pointer to it.
        ValueStore(const ValueStore&)            = delete;
        ValueStore& operator=(const ValueStore&) = delete;

        static bool is_value_id(const Node id)
        {
            return (id & id_class_mask) == id_class;
        }

        // The number of value nodes the store holds.
        std::size_t size() const { return _tables ? _tables->index.size() : 0; }

        // The counter of sequence numbers, which is the number the next
        // value node takes. A sequence number is assigned only once and its
        // record remains in place, so the counter is the number of records,
        // live or not, unless a load set it beyond them (set_counter): a
        // load keeps a record only up to the last value it read.
        std::uint64_t counter() const { return (std::max<std::uint64_t>)(_records.size(), _counter); }

        // The identifier assumed by the next value node.
        Node next_id() const { return id_class | static_cast<Node>(counter()); }

        // The node associated with a literal, or 0 if the store holds
        // none. A tag given for a datatype other than lang_string, or no
        // tag supplied for lang_string, yields no result: no value is
        // stored in that way.
        Node find(const std::string_view lexical, const std::string_view datatype, const std::string_view tag) const
        {
            if (!_tables || _tables->index.empty()) return 0;

            const std::uint32_t datatype_index = index_in(_tables->datatype_index, datatype);
            if (datatype_index == no_index) return 0;

            std::uint32_t tag_index = 0;
            if ((datatype_index == _lang_string) != !tag.empty()) return 0;
            if (!tag.empty())
            {
                tag_index = index_in(_tables->tag_index, tag);
                if (tag_index == no_index) return 0;
            }

            const auto it = _tables->index.find(ContentKey{datatype_index, tag_index, lexical});
            return it == _tables->index.end() ? 0 : *it;
        }

        // Enters a literal that find() fails to locate and returns its node,
        // whose identifier is next_id(). Throws std::length_error, leaving
        // the state unaltered, for a literal that exceeds one of the bounds,
        // and throws std::invalid_argument for a tag that is incompatible
        // with the datatype.
        Node add(const std::string_view lexical, const std::string_view datatype, const std::string_view tag)
        {
            const bool tagged = datatype == lang_string;
            if (tagged == tag.empty())
                throw std::invalid_argument(tagged ? "ValueStore::add: a language-tagged string needs its tag"
                                                   : "ValueStore::add: only a language-tagged string carries a tag");

            if (lexical.size() > _limits.lexical_bytes)
                throw std::length_error("a lexical form of " + std::to_string(lexical.size()) + " bytes is longer than the " + std::to_string(_limits.lexical_bytes)
                                        + " bytes that the value store holds for one literal");
            if (lexical.size() > _limits.text_bytes - _text.size())
                throw std::length_error("the value store holds " + std::to_string(_text.size()) + " bytes of lexical forms, and " + std::to_string(lexical.size())
                                        + " more would pass the " + std::to_string(_limits.text_bytes) + " bytes it has room for");
            // The number of records is taken as 64 bits: on a platform
            // where an index has 32 bits, no number of records ever attains
            // the bound, and the comparison would be one against a constant
            // outside the range of its type.
            const std::uint64_t records = counter();
            if (records > id_payload)
                throw std::length_error("the value store has given out every sequence number of a value node");

            const std::uint32_t known_datatype = _tables ? index_in(_tables->datatype_index, datatype) : no_index;
            if (known_datatype == no_index && _datatypes.size() >= _limits.datatypes)
                throw std::length_error("the value store holds " + std::to_string(_datatypes.size()) + " datatypes and has room for no further one: <" + std::string(datatype) + ">");

            const std::uint32_t known_tag = tagged && _tables ? index_in(_tables->tag_index, tag) : no_index;
            if (tagged && known_tag == no_index && _tags.size() >= _limits.tags)
                throw std::length_error("the value store holds " + std::to_string(_tags.size()) + " language tags and has room for no further one: " + std::string(tag));

            // From this point onward, the store undergoes modification.
            // A table entry left behind by an exception names a
            // datatype or a tag that no value carries, which every
            // reader takes as it finds it.
            if (!_tables) _tables.emplace(this);
            const std::uint32_t datatype_index = known_datatype != no_index ? known_datatype : enter(_datatypes, _tables->datatype_index, datatype);
            if (tagged && _lang_string == no_index) _lang_string = datatype_index;
            const std::uint32_t tag_index = !tagged ? 0 : known_tag != no_index ? known_tag
                                                                                : enter(_tags, _tables->tag_index, tag);

            // The sequence numbers between the last value a load read and
            // the counter of its file took no value here: their records are
            // dead, and the new record stands at the counter.
            dead_records_up_to(static_cast<std::size_t>(records));

            const std::uint64_t text_size = _text.size();
            const Node          id        = next_id();
            const std::size_t   sequence  = _records.size();
            try
            {
                const std::uint64_t position = lexical.empty() ? 0 : _text.append(lexical);
                _records.emplace_back(Record::of(position, lexical.size(), datatype_index, tag_index));
                _tables->index.insert(id);
            }
            catch (...)
            {
                // The sequence number is consumed once its record is
                // present, and the bytes of the text are released.
                if (_records.size() > sequence) _records[sequence] = Record::dead();
                _text.truncate(text_size);
                throw;
            }
            return id;
        }

        // Whether the store holds the value node `id`.
        bool holds(const Node id) const
        {
            const std::uint64_t sequence = id & id_payload;
            return is_value_id(id) && sequence < _records.size() && _records[static_cast<std::size_t>(sequence)].live();
        }

        // The lexical form, the datatype, and the tag of the value node
        // `id`. False, keeping `out` unchanged, for an id for which the
        // store holds no value.
        bool parts(const Node id, Parts& out) const
        {
            if (!holds(id)) return false;
            const Record& record = _records[static_cast<std::size_t>(id & id_payload)];
            out.lexical.clear();
            _text.read(record.position(), record.length(), out.lexical);
            out.datatype = _datatypes[record.datatype()];
            out.tag      = record.datatype() == _lang_string ? _tags[record.tag()] : std::string();
            return true;
        }

        // Takes the value node `id` from the store, provided it is held
        // there. Its sequence number is not reissued, and its text stays in
        // the arena as bytes that no record refers to.
        void erase(const Node id)
        {
            if (!holds(id)) return;

            // The index hashes the node via its record, so the node
            // leaves the index first.
            _tables->index.erase(id);
            _records[static_cast<std::size_t>(id & id_payload)] = Record::dead();
        }

        // All lexical forms' bytes, including those of removed values.
        std::uint64_t text_bytes() const { return _text.size(); }

        // Every value, table, and counter gone, and the memory
        // released.
        void clear()
        {
            _tables.reset();
            _records = decltype(_records)();
            _text.clear();
            decltype(_datatypes)().swap(_datatypes);
            decltype(_tags)().swap(_tags);
            _lang_string = no_index;
            _counter     = 0;
        }

        // --- What a load gives the store, and what a save reads of it -------
        //
        // A file holds the values under the ids they had in the session that
        // saved it, in chunks of one datatype each, and the counter of
        // sequence numbers in its header. A load sets the counter
        // (set_counter) and enters the values of each chunk it reads (load)
        // under the datatype and the tags of that chunk (datatype_index,
        // tag_index), into an index that it sized beforehand (reserve). A
        // save lays the section out (plan_section) and reads the tables
        // (datatype_at, tag_at) and the values of each chunk (walk_section,
        // tag_of, lexical_pieces).

        // Sets the counter of sequence numbers to that of a file. No value
        // node of the file has a sequence number from it upward.
        void set_counter(const std::uint64_t counter) { _counter = counter; }

        // Room in the content index for `values` further values, so that a
        // load fills it without a growth of its bucket array, which would
        // hash every value entered so far once more.
        void reserve(const std::uint64_t values)
        {
            if (values == 0) return;
            if (!_tables) _tables.emplace(this);
            _tables->index.reserve(_tables->index.size() + static_cast<std::size_t>(values));
        }

        // The index of a datatype in its table, entered if the table lacks
        // it. Throws std::length_error for one that the table has no room
        // for.
        std::uint32_t datatype_index(const std::string_view datatype)
        {
            if (!_tables) _tables.emplace(this);
            std::uint32_t at = index_in(_tables->datatype_index, datatype);
            if (at == no_index)
            {
                if (_datatypes.size() >= _limits.datatypes)
                    throw std::length_error("the value store holds " + std::to_string(_datatypes.size()) + " datatypes and has room for no further one: <" + std::string(datatype) + ">");
                at = enter(_datatypes, _tables->datatype_index, datatype);
            }
            if (datatype == lang_string) _lang_string = at;
            return at;
        }

        // The same for a language tag.
        std::uint32_t tag_index(const std::string_view tag)
        {
            if (!_tables) _tables.emplace(this);
            const std::uint32_t at = index_in(_tables->tag_index, tag);
            if (at != no_index) return at;
            if (_tags.size() >= _limits.tags)
                throw std::length_error("the value store holds " + std::to_string(_tags.size()) + " language tags and has room for no further one: " + std::string(tag));
            return enter(_tags, _tables->tag_index, tag);
        }

        // Whether the values of the datatype at `datatype` carry a tag.
        bool tagged(const std::uint32_t datatype) const { return datatype == _lang_string; }

        // Enters the value that a file holds for the value node `id`, whose
        // sequence number lies below the counter: its lexical form under
        // the datatype and the tag at the given indices of the tables, the
        // tag index being 0 unless the datatype is lang_string. Throws
        // std::length_error for a lexical form beyond one of the bounds, and
        // std::invalid_argument, leaving the store as it was, for an id that
        // already holds a value and for a content that another node holds:
        // a content has a single node.
        void load(const Node id, const std::uint32_t datatype, const std::uint32_t tag, const std::string_view lexical)
        {
            const std::uint64_t sequence = id & id_payload;
            if (!is_value_id(id) || sequence >= counter())
                throw std::invalid_argument("node " + std::to_string(id) + " is no value node below the literal counter " + std::to_string(counter()));
            if (lexical.size() > _limits.lexical_bytes)
                throw std::length_error("a lexical form of " + std::to_string(lexical.size()) + " bytes is longer than the " + std::to_string(_limits.lexical_bytes)
                                        + " bytes that the value store holds for one literal");
            if (lexical.size() > _limits.text_bytes - _text.size())
                throw std::length_error("the value store holds " + std::to_string(_text.size()) + " bytes of lexical forms, and " + std::to_string(lexical.size())
                                        + " more would pass the " + std::to_string(_limits.text_bytes) + " bytes it has room for");

            const auto at = static_cast<std::size_t>(sequence);
            if (at < _records.size() && _records[at].live())
                throw std::invalid_argument("value node " + std::to_string(id) + " stands in the value section twice");
            if (!_tables) _tables.emplace(this);
            dead_records_up_to(at + 1);

            const std::uint64_t text_size = _text.size();
            _records[at]                  = Record::of(lexical.empty() ? 0 : _text.append(lexical), lexical.size(), datatype, tag);
            Node other                    = 0;
            try
            {
                const auto [entry, inserted] = _tables->index.insert(id);
                if (!inserted) other = *entry;
            }
            catch (...)
            {
                _records[at] = Record::dead();
                _text.truncate(text_size);
                throw;
            }
            if (other != 0)
            {
                _records[at] = Record::dead();
                _text.truncate(text_size);
                throw std::invalid_argument("value nodes " + std::to_string(other) + " and " + std::to_string(id) + " hold the same literal, and a literal has a single node");
            }
        }

        // The datatype and the tag at an index of their tables.
        const std::string& datatype_at(const std::uint32_t index) const { return _datatypes[index]; }
        const std::string& tag_at(const std::uint32_t index) const { return _tags[index]; }

        // The index of the tag of the live record at `sequence` in the table
        // of tags; 0 unless its datatype is lang_string.
        std::uint32_t tag_of(const std::uint64_t sequence) const { return _records[static_cast<std::size_t>(sequence)].tag(); }

        // The value section as a save writes it: its chunks, in the order
        // of the file. A chunk holds values of a single datatype in the
        // ascending order of their sequence numbers; the chunks of a
        // datatype follow one another, and the datatypes stand in the order
        // in which the store met them. The plan names where the values of
        // each chunk begin and how many they are, and holds nothing for a
        // single value: it grows with the chunks and with the datatypes,
        // and not with the values. A save reads the values of the chunks
        // from the records (SectionWalk).
        struct SectionPlan
        {
            struct Chunk
            {
                std::uint32_t datatype{0};   // its index in the table of datatypes
                std::uint64_t first{0};      // the sequence number of its first value
                std::size_t   values{0};     // the number of its values
                std::uint64_t text_bytes{0}; // the bytes of their lexical forms
            };

            std::vector<Chunk> chunks;
        };

        // Lays out the value section for the values that `kept` answers
        // true for, given the sequence number of each, in chunks of at most
        // `max_values` values and `max_text_bytes` bytes of lexical forms.
        // A single pass over the records, which keeps the open chunk of
        // each datatype: a value goes into the open chunk of its datatype,
        // and opens the next one where it would pass a bound of the chunk.
        // `max_text_bytes` is not below the bound of a single lexical form
        // (Limits::lexical_bytes), so every value fits a chunk.
        template <typename Kept>
        SectionPlan plan_section(const std::size_t max_values, const std::uint64_t max_text_bytes, Kept&& kept) const
        {
            SectionPlan plan;

            // open[d] is the chunk that takes the next value of the datatype
            // d, as its position among the chunks.
            constexpr std::size_t    none = ~std::size_t{0};
            std::vector<std::size_t> open(_datatypes.size(), none);
            for (std::size_t sequence = 0; sequence < _records.size(); ++sequence)
            {
                const Record& record = _records[sequence];
                if (!record.live() || !kept(std::uint64_t{sequence})) continue;

                const std::uint64_t length = record.length();
                std::size_t&        at     = open[record.datatype()];
                if (at == none || plan.chunks[at].values == max_values || plan.chunks[at].text_bytes + length > max_text_bytes)
                {
                    at = plan.chunks.size();
                    plan.chunks.push_back({record.datatype(), sequence, 0, 0});
                }
                ++plan.chunks[at].values;
                plan.chunks[at].text_bytes += length;
            }

            // The chunks stand in the order in which their first values
            // came, and in the file those of a datatype stand together.
            std::stable_sort(plan.chunks.begin(), plan.chunks.end(), [](const SectionPlan::Chunk& a, const SectionPlan::Chunk& b)
                             { return a.datatype < b.datatype; });
            return plan;
        }

        // Reads the values of a section that plan_section laid out, for a
        // save: the sequence numbers of the values of each chunk, chunk
        // after chunk in the order of the plan (walk_section).
        //
        // The values of a chunk lie among the records between those of
        // every other datatype, so reading them is a walk over the records
        // from the first value of the chunk to its last. A walk gathers the
        // values of as many chunks that follow one another as a buffer of
        // `buffer_values` sequence numbers holds, each chunk in a part of
        // the buffer of its own. A chunk of a million values fills the
        // buffer of a save by itself, and the chunks of a datatype are then
        // read in one pass over its records; the chunks of datatypes with a
        // few values each share a walk, where a walk for each of them would
        // read every record once for every datatype, which takes 10 s in
        // place of 0.5 s for four million values of a thousand datatypes.
        // The buffer has a fixed size, eight bytes for each of
        // `buffer_values` values, and does not grow with the values of the
        // section, where a list of all of them would take eight bytes for
        // each value for as long as a save writes. The price is that the
        // values of many datatypes that take turns are gathered in as many
        // walks as the buffer is filled, each of them over nearly all the
        // records: a hundred walks for a hundred million values, where the
        // list is made in one pass.
        template <typename Kept>
        class SectionWalk
        {
        public:
            SectionWalk(const ValueStore& store, const SectionPlan& plan, const std::size_t buffer_values, Kept kept)
                : _store(store)
                , _chunks(plan.chunks)
                , _capacity(buffer_values)
                , _kept(std::move(kept))
                , _open(store._datatypes.size(), none)
            {
            }

            // Calls f with the sequence number of each value of the chunk
            // at `index` of the plan, in ascending order. The chunks are
            // asked for in the order of the plan, each once.
            template <typename F>
            void values(const std::size_t index, F&& f)
            {
                if (index >= _end) gather(index);
                const std::size_t slot = index - _begin;
                for (std::size_t i = 0; i < _filled[slot]; ++i)
                    f(_buffer[_offset[slot] + i]);
            }

        private:
            static constexpr std::size_t none = ~std::size_t{0};

            // Gathers the values of the chunks from `from` onward that the
            // buffer holds together, the first of them in any case, in one
            // walk over the records.
            void gather(const std::size_t from)
            {
                _begin = from;
                _end   = from;
                _offset.clear();
                std::size_t   total = 0;
                std::uint64_t start = _chunks[from].first;
                while (_end < _chunks.size() && (_end == from || total + _chunks[_end].values <= _capacity))
                {
                    _offset.push_back(total);
                    total += _chunks[_end].values;
                    start = (std::min)(start, _chunks[_end].first);
                    ++_end;
                }
                _filled.assign(_end - _begin, 0);
                if (_buffer.size() < total) _buffer.resize(total);

                // The chunks of a datatype follow one another in the plan:
                // _open[d] is the gathered one that takes the next value of
                // the datatype d. An entry that an earlier walk left names
                // a chunk ahead of `from`, or none.
                for (std::size_t chunk = _end; chunk-- > _begin;)
                    _open[_chunks[chunk].datatype] = chunk;

                std::size_t missing = total;
                for (std::size_t sequence = static_cast<std::size_t>(start); missing != 0 && sequence < _store._records.size(); ++sequence)
                {
                    const Record& record = _store._records[sequence];
                    if (!record.live()) continue;
                    std::size_t& at = _open[record.datatype()];
                    // A datatype without a gathered chunk, and a value of
                    // a chunk ahead of the gathered ones.
                    if (at == none || at < _begin || sequence < _chunks[at].first) continue;
                    if (!_kept(std::uint64_t{sequence})) continue;
                    if (_filled[at - _begin] == _chunks[at].values)
                    {
                        // The next chunk of the datatype takes the value,
                        // unless that one was not gathered.
                        if (at + 1 == _end || _chunks[at + 1].datatype != record.datatype())
                        {
                            at = none;
                            continue;
                        }
                        ++at;
                    }
                    _buffer[_offset[at - _begin] + _filled[at - _begin]++] = sequence;
                    --missing;
                }
            }

            const ValueStore&                      _store;
            const std::vector<SectionPlan::Chunk>& _chunks;
            std::size_t                            _capacity;
            Kept                                   _kept;
            std::vector<std::size_t>               _open;   // by datatype, see gather
            std::vector<std::uint64_t>             _buffer; // the sequence numbers of the gathered chunks
            std::vector<std::size_t>               _offset; // where each gathered chunk begins in the buffer
            std::vector<std::size_t>               _filled; // how many values each gathered chunk has so far
            std::size_t                            _begin{0};
            std::size_t                            _end{0}; // the gathered chunks: [_begin, _end) of the plan
        };

        // The walk over the values of `plan`, which plan_section laid out
        // with the same `kept`. The store and the plan outlive the walk.
        template <typename Kept>
        SectionWalk<std::decay_t<Kept>> walk_section(const SectionPlan& plan, const std::size_t buffer_values, Kept&& kept) const
        {
            return SectionWalk<std::decay_t<Kept>>(*this, plan, buffer_values, std::forward<Kept>(kept));
        }

        // Calls f with each piece of the lexical form of the live record at
        // `sequence`, in order: one piece unless the text lies across the
        // border of two blocks of the arena.
        template <typename F>
        void lexical_pieces(const std::uint64_t sequence, F&& f) const
        {
            const Record& record = _records[static_cast<std::size_t>(sequence)];
            _text.pieces(record.position(), record.length(), [&f](const std::string_view piece)
                         {
                f(piece);
                return true; });
        }

    private:
        static constexpr std::uint32_t no_index = 0xFFFFFFFFu;

        // What the store keeps for a single value node, in 16 bytes: the
        // position of its text within the arena using 48 bits, the length of
        // the text using 32, the index of its datatype and the index of its
        // tag using 24 each. A record sits at the sequence number
        // corresponding to its node. The record of a node that has been
        // deleted, or of a sequence number that no node took, is dead: it
        // holds a position and a length that no text has.
        struct Record
        {
            std::uint64_t low;  // bits 0..47 the position, bits 48..63 the low half of the length
            std::uint64_t high; // bits 0..15 the high half of the length, bits 16..39 the datatype, bits 40..63 the tag

            static Record of(const std::uint64_t position, const std::uint64_t length, const std::uint32_t datatype, const std::uint32_t tag)
            {
                return {position | ((length & 0xFFFF) << 48), (length >> 16) | (static_cast<std::uint64_t>(datatype) << 16) | (static_cast<std::uint64_t>(tag) << 40)};
            }

            static Record dead()
            {
                return {~std::uint64_t{0}, 0xFFFF};
            }

            std::uint64_t position() const { return low & 0x0000FFFFFFFFFFFFull; }
            std::uint64_t length() const { return (low >> 48) | ((high & 0xFFFF) << 16); }
            std::uint32_t datatype() const { return static_cast<std::uint32_t>((high >> 16) & 0xFFFFFF); }
            std::uint32_t tag() const { return static_cast<std::uint32_t>(high >> 40); }

            // A text located at the final position within the arena has a
            // maximum length of one byte, meaning no value possesses both
            // the position and the length of a dead record.
            bool live() const { return position() != 0x0000FFFFFFFFFFFFull || length() != 0xFFFFFFFFull; }
        };
        static_assert(sizeof(Record) == 16, "a record of the value store takes 16 bytes");

        // The lexical forms, each exactly once, as bytes sequentially in
        // blocks of uniform size: the arena grows by a block and never
        // copies a text it holds. A text may lie across the boundary between
        // two blocks.
        class TextArena
        {
        public:
            std::uint64_t size() const { return _size; }

            // Appends the bytes and returns the position of the first one.
            std::uint64_t append(const std::string_view text)
            {
                const std::uint64_t position = _size;
                std::size_t         done     = 0;
                while (done < text.size())
                {
                    const std::size_t block  = static_cast<std::size_t>((position + done) >> block_bits);
                    const std::size_t offset = static_cast<std::size_t>((position + done) & block_mask);
                    if (block == _blocks.size()) _blocks.emplace_back(new char[block_size]);
                    const std::size_t count = (std::min)(text.size() - done, block_size - offset);
                    std::memcpy(_blocks[block].get() + offset, text.data() + done, count);
                    done += count;
                }
                _size = position + text.size();
                return position;
            }

            // Forgets the bytes from `size` onward, which the last append
            // added.
            void truncate(const std::uint64_t size) { _size = size; }

            // The function f is invoked with each piece of the text,
            // sequentially: a single segment if the text does not span a
            // border. f answers whether the walk continues.
            template <typename F>
            void pieces(std::uint64_t position, std::uint64_t length, F&& f) const
            {
                while (length != 0)
                {
                    const std::size_t offset = static_cast<std::size_t>(position & block_mask);
                    const std::size_t count  = static_cast<std::size_t>((std::min<std::uint64_t>)(length, block_size - offset));
                    if (!f(std::string_view(_blocks[static_cast<std::size_t>(position >> block_bits)].get() + offset, count))) return;
                    position += count;
                    length -= count;
                }
            }

            void read(const std::uint64_t position, const std::uint64_t length, std::string& out) const
            {
                out.reserve(out.size() + static_cast<std::size_t>(length));
                pieces(position, length, [&out](const std::string_view piece)
                       {
                    out.append(piece);
                    return true; });
            }

            bool equals(const std::uint64_t position, const std::uint64_t length, const std::string_view text) const
            {
                if (length != text.size()) return false;
                std::size_t done  = 0;
                bool        equal = true;
                pieces(position, length, [&](const std::string_view piece)
                       {
                    equal = std::memcmp(piece.data(), text.data() + done, piece.size()) == 0;
                    done += piece.size();
                    return equal; });
                return equal;
            }

            // The text as a continuous sequence of bytes: present within its
            // block, or copied into `buffer` when it crosses a border.
            std::string_view view(const std::uint64_t position, const std::uint64_t length, std::string& buffer) const
            {
                const std::size_t offset = static_cast<std::size_t>(position & block_mask);
                if (length <= block_size - offset)
                    return length == 0 ? std::string_view() : std::string_view(_blocks[static_cast<std::size_t>(position >> block_bits)].get() + offset, static_cast<std::size_t>(length));
                buffer.clear();
                read(position, length, buffer);
                return buffer;
            }

            void clear()
            {
                decltype(_blocks)().swap(_blocks);
                _size = 0;
            }

        private:
            static constexpr std::size_t block_bits = 16;
            static constexpr std::size_t block_size = std::size_t{1} << block_bits;
            static constexpr std::size_t block_mask = block_size - 1;

            std::vector<std::unique_ptr<char[]>> _blocks;
            std::uint64_t                        _size{0};
        };

        // The index examines the content of a literal by comparing the
        // datatype and the tag through their positions in the tables, and
        // the lexical form through its bytes. The tag index is 0 unless
        // the datatype is lang_string.
        struct ContentKey
        {
            std::uint32_t    datatype;
            std::uint32_t    tag;
            std::string_view lexical;
        };

        static std::uint64_t content_hash(const std::uint32_t datatype, const std::uint32_t tag, const std::string_view lexical)
        {
            const std::uint64_t types = (static_cast<std::uint64_t>(datatype) << 24) | tag;
            return ankerl::unordered_dense::hash<std::uint64_t>{}(ankerl::unordered_dense::hash<std::string_view>{}(lexical) ^ (types * 0x9E3779B97F4A7C15ull));
        }

        // Hash and equality of the content index: an entry corresponds to
        // the identifier of a value node, hashed and compared based on the
        // content that its record names. A node is retrieved via a
        // ContentKey, so the lookup builds no node and copies no text.
        struct ContentHash
        {
            using is_transparent = void;
            using is_avalanching = void;

            const ValueStore* store;

            std::uint64_t operator()(const Node id) const
            {
                const Record& record = store->_records[static_cast<std::size_t>(id & id_payload)];
                std::string   buffer;
                return content_hash(record.datatype(), record.tag(), store->_text.view(record.position(), record.length(), buffer));
            }

            std::uint64_t operator()(const ContentKey& key) const
            {
                return content_hash(key.datatype, key.tag, key.lexical);
            }
        };

        struct ContentEqual
        {
            using is_transparent = void;

            const ValueStore* store;

            // Two entries are equal when their records name the same
            // content, so that an insertion finds the node that already
            // holds the content of the one it is given: a content possesses
            // a single node (ValueStore::load). The set asks only for an
            // entry whose hash matches that of the given one.
            bool operator()(const Node a, const Node b) const
            {
                if (a == b) return true;
                const Record& left  = store->_records[static_cast<std::size_t>(a & id_payload)];
                const Record& right = store->_records[static_cast<std::size_t>(b & id_payload)];
                if (left.datatype() != right.datatype() || left.tag() != right.tag() || left.length() != right.length()) return false;
                std::string buffer;
                return store->_text.equals(left.position(), left.length(), store->_text.view(right.position(), right.length(), buffer));
            }

            bool operator()(const ContentKey& key, const Node id) const
            {
                const Record& record = store->_records[static_cast<std::size_t>(id & id_payload)];
                return record.datatype() == key.datatype && record.tag() == key.tag && store->_text.equals(record.position(), record.length(), key.lexical);
            }

            bool operator()(const Node id, const ContentKey& key) const { return (*this)(key, id); }
        };

        struct TextHash
        {
            using is_transparent = void;
            using is_avalanching = void;

            std::uint64_t operator()(const std::string_view text) const
            {
                return ankerl::unordered_dense::hash<std::string_view>{}(text);
            }
        };
        using text_index = ankerl::unordered_dense::map<std::string, std::uint32_t, TextHash, std::equal_to<>>;

        // The index associated with a datatype or a tag inside its table,
        // no_index for a text that the table does not hold.
        static std::uint32_t index_in(const text_index& index, const std::string_view text)
        {
            const auto it = index.find(text);
            return it == index.end() ? no_index : it->second;
        }

        // A datatype or a tag entered into its table, and its index within
        // that table.
        static std::uint32_t enter(std::vector<std::string>& table, text_index& index, const std::string_view text)
        {
            const std::uint32_t at = static_cast<std::uint32_t>(table.size());
            table.emplace_back(text);
            try
            {
                index.emplace(std::string(text), at);
            }
            catch (...)
            {
                table.pop_back();
                throw;
            }
            return at;
        }

        // Dead records for the sequence numbers from the last record up to
        // `count`, which then is the number of records at least.
        void dead_records_up_to(const std::size_t count)
        {
            while (_records.size() < count)
                _records.emplace_back(Record::dead());
        }

        Limits _limits;

        // One record for each sequence number, within segments that
        // remain fixed.
        ankerl::unordered_dense::segmented_vector<Record> _records;

        // The counter of sequence numbers of the file that a load read,
        // where it lies beyond the records (see counter()); 0 otherwise.
        std::uint64_t _counter{0};
        TextArena     _text;

        // The datatype IRIs and the language tags, each named by its index
        // in a record. A tag is stored in the lowercase its node was created
        // with.
        std::vector<std::string> _datatypes;
        std::vector<std::string> _tags;
        std::uint32_t            _lang_string{no_index}; // the index of lang_string among the datatypes

        // What finds a value, a datatype, and a tag: the content index,
        // which holds the ids of the value nodes, and the positions of
        // the datatypes and of the tags within their tables. The content
        // index expands in segments and does not copy its entries;
        // doubling the bucket array's size rehashes every entry, which
        // causes each text to be read once.
        //
        // Each of the three allocates upon construction, even with no
        // bucket requested, so they exist from the first value onward
        // and not before.
        struct Tables
        {
            explicit Tables(const ValueStore* const store)
                : index(0, ContentHash{store}, ContentEqual{store})
            {
            }

            text_index                                                              datatype_index;
            text_index                                                              tag_index;
            ankerl::unordered_dense::segmented_set<Node, ContentHash, ContentEqual> index;
        };
        std::optional<Tables> _tables;
    };
}
