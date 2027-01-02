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
#include "value_slots.hpp"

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
    // What the store keeps for a value node, its record, stands in an array
    // that is dense over the value nodes of the network, at the slot of the
    // node (ValueSlots): a sequence number that no value node of the network
    // has costs no record, whatever the counter is.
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

        // The number of records, those of the value nodes the store holds
        // and the dead ones that stay in place.
        std::size_t records() const { return _records.size(); }

        // The counter of sequence numbers, which is the number the next
        // value node takes. A sequence number is given out only once, so the
        // counter stands behind the last one that a value node of the store
        // took, or where a load set it (set_counter): behind every number
        // that the network of its file had given out, whether or not the
        // file holds the value node of that number. It is a number and
        // nothing else: no record stands for the numbers below it that no
        // value node of the store has.
        std::uint64_t counter() const { return _counter; }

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
            const std::uint64_t sequence = counter();
            if (sequence > id_payload)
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

            // The number at the counter lies above every number that has a
            // slot, so the value takes the slot behind the last one: its
            // record stands directly behind the records the store holds,
            // however far the counter of a file lies above its value nodes.
            const Node          id        = next_id();
            const auto          slot      = static_cast<std::size_t>(_slots.take(sequence));
            const std::uint64_t text_size = _text.size();
            try
            {
                const std::uint64_t position = lexical.empty() ? 0 : _text.append(lexical);
                Record&             record   = record_at_slot(slot);
                record                       = Record::of(position, lexical.size(), datatype_index, tag_index);
                _counter                     = sequence + 1;
                _entered                     = id;
                _entered_slot                = slot;
                _entered_record              = &record;
                _tables->index.insert(id);
            }
            catch (...)
            {
                // The sequence number is consumed once its record is
                // present, and the bytes of the text are released. Until
                // then the number keeps the slot it took, for the value
                // that takes the number next.
                if (_records.size() > slot) _records[slot] = Record::dead();
                _text.truncate(text_size);
                throw;
            }
            return id;
        }

        // Whether the store holds the value node `id`.
        bool holds(const Node id) const
        {
            return live_record(id) != nullptr;
        }

        // The lexical form, the datatype, and the tag of the value node
        // `id`. False, keeping `out` unchanged, for an id for which the
        // store holds no value.
        bool parts(const Node id, Parts& out) const
        {
            const Record* const held = live_record(id);
            if (held == nullptr) return false;
            const Record& record = *held;
            out.lexical.clear();
            _text.read(record.position(), record.length(), out.lexical);
            out.datatype = _datatypes[record.datatype()];
            out.tag      = record.datatype() == _lang_string ? _tags[record.tag()] : std::string();
            return true;
        }

        // Takes the value node `id` from the store, provided it is held
        // there. Its sequence number is not reissued, its record stays at
        // its slot as a dead one, and its text stays in the arena as bytes
        // that no record refers to.
        void erase(const Node id)
        {
            Record* const record = const_cast<Record*>(live_record(id));
            if (record == nullptr) return;

            // The index hashes the node via its record, so the node
            // leaves the index first.
            _tables->index.erase(id);
            *record = Record::dead();
        }

        // All lexical forms' bytes, including those of removed values.
        std::uint64_t text_bytes() const { return _text.size(); }

        // Every value, table, and counter gone, and the memory
        // released.
        void clear()
        {
            _tables.reset();
            _records = Records();
            _late.clear();
            _slots.clear();
            _entered = 0;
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
        //
        // A file names its value nodes in an order that need not be that of
        // their sequence numbers, and a load reads the adjacency of a value
        // node, which the network keeps at the slot of the node, ahead of
        // its value or without it. Whichever comes first takes the slot
        // (take_slot, load). A number that comes below one with a slot has
        // none until the load has read what it reads: its record stands
        // beside the records, under its number, and order() puts it in its
        // place (ValueSlots). A load that reads a value for nearly every
        // number below the counter meets no such number: it gives each
        // number the slot that equals it from the start (reserve).

        // Where the value nodes stand in the records, and in the array of
        // their adjacency, which the network keeps at the same slots.
        const ValueSlots& slots() const { return _slots; }

        // The slot of the value node with the number `sequence`, which
        // takes the next one if it has none and lies above every number
        // that has one, or ValueSlots::none for a late number: for the
        // adjacency of a value node that a load reads.
        std::uint64_t take_slot(const std::uint64_t sequence) { return _slots.take(sequence); }

        // The slot of the value node `id`, or ValueSlots::none for an id
        // whose sequence number has none.
        std::uint64_t slot_of(const Node id) const
        {
            const std::uint64_t sequence = id & id_payload;
            if (sequence < _slots.direct()) return sequence;
            return id == _entered ? _entered_slot : _slots.slot_of(sequence);
        }

        // Whether a load has left slots that order() settles: assumed ones
        // (reserve), or late numbers of the store.
        bool unsettled() const { return _slots.assumed() || !_late.empty(); }

        // Ends a load for the slots (ValueSlots::order): the late numbers
        // get their slots, or the assumed slots of the numbers that the
        // load did not meet are closed, and the records move accordingly,
        // as the elements of `entries` do, the column of the array that the
        // network keeps beside the records. Nothing moves after a load that
        // met no late number and read a value for every number whose slot
        // it assumed. After an exception, the records may not stand at the
        // slots of their nodes any more, and the store is to be emptied.
        template <typename Entries>
        void order(Entries& entries)
        {
            _entered = 0;
            if (_slots.assumed() && size() == _counter)
            {
                _slots.confirm();
                return;
            }
            RecordColumn records{*this};
            _slots.order(records, entries);
        }

        // The same for a store without an array beside it.
        void order()
        {
            ValueSlots::Absent none;
            order(none);
        }

        // Sets the counter of sequence numbers to that of a file. No value
        // node of the file has a sequence number from it upward.
        void set_counter(const std::uint64_t counter) { _counter = counter; }

        // The share of the numbers below the counter that a load may leave
        // without a value while it still gives each number the slot that
        // equals it (reserve): one in this many. Each such number costs the
        // load a record and an entry of the adjacency until its end, 48
        // bytes, so the load holds 1.5 bytes more for each value at most,
        // where the records and the entries of a value take 48.
        static constexpr std::uint64_t unmet_share = 32;

        // Says that a load is about to enter `values` values, as the chunk
        // directory of its file records them for the chunks it reads,
        // behind set_counter and ahead of the first value node of the load.
        //
        // The content index gets room for them, so that the load fills it
        // without a growth of its bucket array, which would hash every
        // value entered so far once more.
        //
        // And where the values are those of nearly every number below the
        // counter, each of these numbers gets the slot that equals it
        // (ValueSlots::assume): the load then writes each record and each
        // entry where it stays, in whatever order the chunks bring the
        // numbers, as an array over the sequence numbers would take them. A
        // network without a gap is loaded whole or as a view like that, and
        // so is one that lacks a few numbers, for which order() closes the
        // slots in one pass at the end of the load. A count that the file
        // does not keep, as a chunk directory may give that no save wrote,
        // leaves slots without a value node, which order() closes as well.
        void reserve(const std::uint64_t values)
        {
            if (values == 0) return;
            if (!_tables) _tables.emplace(this);
            _tables->index.reserve(_tables->index.size() + static_cast<std::size_t>(values));
            if (_slots.count() == 0 && _late.empty() && values <= _counter && _counter - values <= _counter / unmet_share) _slots.assume(_counter);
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
        // a content has a single node. Returns the slot of the node, or
        // ValueSlots::none for a late number.
        std::uint64_t load(const Node id, const std::uint32_t datatype, const std::uint32_t tag, const std::string_view lexical)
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

            if (!_tables) _tables.emplace(this);

            // Where the record stands: at the slot that the adjacency of
            // the node took, where the load read it ahead of the value; at
            // the next slot, for a number above every number that has one;
            // and beside the records, under its number, for a late one.
            const std::uint64_t slot = _slots.take(sequence);
            Record*             record;
            if (slot != ValueSlots::none)
            {
                const auto at = static_cast<std::size_t>(slot);
                if (at < _records.size() && _records[at].live())
                    throw std::invalid_argument("value node " + std::to_string(id) + " stands in the value section twice");
                record = &record_at_slot(at);
            }
            else
            {
                record = &_late.obtain(sequence, []
                                       { return Record::dead(); });
                if (record->live())
                    throw std::invalid_argument("value node " + std::to_string(id) + " stands in the value section twice");
            }

            const std::uint64_t text_size = _text.size();
            Node                other     = 0;
            try
            {
                *record                      = Record::of(lexical.empty() ? 0 : _text.append(lexical), lexical.size(), datatype, tag);
                _entered                     = id;
                _entered_slot                = slot;
                _entered_record              = record;
                const auto [entry, inserted] = _tables->index.insert(id);
                if (!inserted) other = *entry;
            }
            catch (...)
            {
                *record = Record::dead();
                _text.truncate(text_size);
                throw;
            }
            if (other != 0)
            {
                *record = Record::dead();
                _text.truncate(text_size);
                throw std::invalid_argument("value nodes " + std::to_string(other) + " and " + std::to_string(id) + " hold the same literal, and a literal has a single node");
            }
            return slot;
        }

        // The datatype and the tag at an index of their tables.
        const std::string& datatype_at(const std::uint32_t index) const { return _datatypes[index]; }
        const std::string& tag_at(const std::uint32_t index) const { return _tags[index]; }

        // The index of the tag of the value with the number `sequence`,
        // which the store holds, in the table of tags; 0 unless its datatype
        // is lang_string.
        std::uint32_t tag_of(const std::uint64_t sequence) const { return record_of(id_class | static_cast<Node>(sequence)).tag(); }

    private:
        struct Record;

    public:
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
        // A single pass over the records in the order of the sequence
        // numbers, which is that of the slots, and which keeps the open
        // chunk of each datatype: a value goes into the open chunk of its
        // datatype, and opens the next one where it would pass a bound of
        // the chunk.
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
            for (ValueSlots::Cursor value(_slots); !value.done() && value.slot() < _records.size(); value.skip_run())
            {
                for (std::uint64_t slot = value.slot(), sequence = value.sequence(), end = value.run_end(_records.size()); slot < end; ++slot, ++sequence)
                {
                    const Record& record = _records[static_cast<std::size_t>(slot)];
                    if (!record.live()) continue;
                    if (!kept(sequence)) continue;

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
                , _finger(store._slots)
            {
            }

            // A value of a chunk as the walk hands it out: the index of its
            // tag in the table of tags, 0 unless its datatype is
            // lang_string, and the pieces of its lexical form, in order, one
            // unless the text lies across the border of two blocks of the
            // arena. Valid within the call that hands it out.
            class Value
            {
            public:
                Value(const ValueStore& store, const Record& record)
                    : _store(store)
                    , _record(record)
                {
                }

                std::uint32_t tag() const { return _record.tag(); }

                template <typename Piece>
                void lexical_pieces(Piece&& piece) const
                {
                    _store._text.pieces(_record.position(), _record.length(), [&piece](const std::string_view part)
                                        {
                        piece(part);
                        return true; });
                }

            private:
                const ValueStore& _store;
                const Record&     _record;
            };

            // Calls f with the sequence number of each value of the chunk
            // at `index` of the plan, in ascending order, and with the value
            // itself. The chunks are asked for in the order of the plan,
            // each once. The buffer holds the numbers and not the slots, so
            // each number is led to its slot once more, by a finger that
            // the walk keeps for all of its chunks (ValueSlots::Finger):
            // that costs a comparison where no number is missing.
            template <typename F>
            void values(const std::size_t index, F&& f)
            {
                if (index >= _end) gather(index);
                const std::size_t chunk = index - _begin;
                for (std::size_t i = 0; i < _filled[chunk]; ++i)
                {
                    const std::uint64_t sequence = _buffer[_offset[chunk] + i];
                    f(sequence, Value(_store, _store._records[static_cast<std::size_t>(_finger.slot_of(sequence))]));
                }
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

                std::size_t         missing = total;
                const std::uint64_t records = _store._records.size();
                for (ValueSlots::Cursor value(_store._slots, start); missing != 0 && !value.done() && value.slot() < records; value.skip_run())
                {
                    for (std::uint64_t slot = value.slot(), sequence = value.sequence(), end = value.run_end(records); missing != 0 && slot < end; ++slot, ++sequence)
                    {
                        const Record& record = _store._records[static_cast<std::size_t>(slot)];
                        if (!record.live()) continue;
                        std::size_t& at = _open[record.datatype()];
                        // A datatype without a gathered chunk, and a value
                        // of a chunk ahead of the gathered ones.
                        if (at == none || at < _begin || sequence < _chunks[at].first) continue;
                        if (!_kept(sequence)) continue;
                        if (_filled[at - _begin] == _chunks[at].values)
                        {
                            // The next chunk of the datatype takes the
                            // value, unless that one was not gathered.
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
            ValueSlots::Finger                     _finger; // leads the numbers of the buffer to their slots
        };

        // The walk over the values of `plan`, which plan_section laid out
        // with the same `kept`. The store and the plan outlive the walk.
        template <typename Kept>
        SectionWalk<std::decay_t<Kept>> walk_section(const SectionPlan& plan, const std::size_t buffer_values, Kept&& kept) const
        {
            return SectionWalk<std::decay_t<Kept>>(*this, plan, buffer_values, std::forward<Kept>(kept));
        }

        // Calls f with each piece of the lexical form of the value with the
        // number `sequence`, which the store holds, in order: one piece
        // unless the text lies across the border of two blocks of the arena.
        template <typename F>
        void lexical_pieces(const std::uint64_t sequence, F&& f) const
        {
            const Record& record = record_of(id_class | static_cast<Node>(sequence));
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
        // tag using 24 each. A record sits at the slot of its node
        // (ValueSlots). The record of a node that has been deleted, and of
        // a node whose text the store was not given, is dead: it holds a
        // position and a length that no text has.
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

        // The records, one for each slot below size(), in segments of 256
        // that stay where they are: the array grows by a segment and moves
        // no record.
        //
        // The walk that ends a load with late numbers fills the array from
        // its highest slot downward (ValueSlots::order). It extends the
        // array to its new size without a segment for the new slots
        // (extend), a segment is allocated where the walk first writes into
        // it (make), and one that the walk has taken every record from is
        // given up until the walk writes into it (lift): the array grows as
        // the groups of the late records and the segments behind the walk
        // are given up, so the bytes that the store holds from the
        // allocator include no second copy of its records at any time. The
        // walk ends the array where its last record stands (truncate), and
        // from there on every slot below the size has its record again.
        //
        // The resident size of the process may include such a copy during
        // the walk: the allocator returns memory to the system in whole
        // pages, and where the values of many datatypes take turns, the
        // groups of late records that share a page lie far apart in the
        // numbering, so the page goes back only once the walk has given up
        // all of them.
        class Records
        {
        public:
            std::size_t size() const { return _size; }
            bool        empty() const { return _size == 0; }

            Record&       operator[](const std::size_t slot) { return _segments[slot >> segment_bits][slot & segment_mask]; }
            const Record& operator[](const std::size_t slot) const { return _segments[slot >> segment_bits][slot & segment_mask]; }

            // Adds a record behind the last one, which the caller writes.
            void emplace_back()
            {
                if ((_size & segment_mask) == 0) add_segment();
                ++_size;
            }

            // Whether the slot holds a record of a value.
            bool live(const std::size_t slot) const
            {
                if (slot >= _size) return false;
                const auto& segment = _segments[slot >> segment_bits];
                return segment && segment[slot & segment_mask].live();
            }

            // The same for the 64 slots from `first` onward, a multiple of
            // 64, as bits. Where every slot below the size has its record.
            std::uint64_t live_word(const std::size_t first) const
            {
                if (first >= _size) return 0;
                const Record* const records = _segments[first >> segment_bits].get() + (first & segment_mask);
                const std::size_t   here    = (std::min<std::size_t>)(64, _size - first);
                std::uint64_t       bits    = 0;
                for (std::size_t i = 0; i < here; ++i)
                    bits |= std::uint64_t{records[i].live()} << i;
                return bits;
            }

            // The slots from `to` onward take the records of the `count`
            // slots from `from` onward, which lie above them. Where every
            // slot below the size has its record.
            void move_run(std::size_t from, std::size_t to, std::size_t count)
            {
                while (count != 0)
                {
                    const std::size_t here = (std::min)({count, segment_size - (from & segment_mask), segment_size - (to & segment_mask)});
                    std::memmove(&(*this)[to], &(*this)[from], here * sizeof(Record));
                    from += here;
                    to += here;
                    count -= here;
                }
            }

            // The array reaches up to `size`, which is not below its size:
            // the new slots hold dead records, in segments that make()
            // allocates.
            void extend(const std::size_t size)
            {
                for (; _size < size && (_size & segment_mask) != 0; ++_size)
                    (*this)[_size] = Record::dead();
                _segments.resize((size + segment_mask) >> segment_bits);
                _size = size;
            }

            // The record at a slot below the size, whose segment is
            // allocated with dead records where extend() left it out.
            Record& make(const std::size_t slot)
            {
                auto& segment = _segments[slot >> segment_bits];
                if (!segment) allocate(segment);
                return segment[slot & segment_mask];
            }

            // The slot `to` takes the record of the slot `from` below it,
            // within a walk that moves the records from the highest slot
            // downward, each further up than the one before it. With the
            // record of its first slot, the walk has taken every record
            // from a segment, and nothing has been written into it where the
            // record went to another one: the segment is given up, and
            // make() allocates it anew once the walk writes there. Without
            // this the segments that the array had ahead of the walk stay
            // until the walk writes into them, while the ones above them
            // are allocated first, and a load whose records are late ones by
            // half holds a quarter of its records twice in between.
            void lift(const std::size_t from, const std::size_t to)
            {
                const Record record = (*this)[from];
                make(to)            = record;
                if ((from & segment_mask) == 0 && (to >> segment_bits) != (from >> segment_bits)) _segments[from >> segment_bits].reset();
            }

            // The array ends at `size`, which is not above its size, and
            // holds a record for every slot below it.
            void truncate(const std::size_t size)
            {
                _size = size;
                _segments.resize((size + segment_mask) >> segment_bits);
                _segments.shrink_to_fit();
                for (auto& segment : _segments)
                {
                    if (!segment) allocate(segment);
                }
            }

        private:
            static constexpr std::size_t segment_bits = 8;
            static constexpr std::size_t segment_size = std::size_t{1} << segment_bits;
            static constexpr std::size_t segment_mask = segment_size - 1;

            ZELPH_NOINLINE void add_segment()
            {
                _segments.push_back(std::make_unique_for_overwrite<Record[]>(segment_size));
            }

            static void allocate(std::unique_ptr<Record[]>& segment)
            {
                segment = std::make_unique_for_overwrite<Record[]>(segment_size);
                std::fill_n(segment.get(), segment_size, Record::dead());
            }

            std::vector<std::unique_ptr<Record[]>> _segments;
            std::size_t                            _size{0};
        };

        // The records as the end of a load moves them (ValueSlots::order):
        // the array over the slots and the late records beside it.
        struct RecordColumn
        {
            ValueStore& store;

            std::size_t               size() const { return store._records.size(); }
            bool                      live(const std::size_t slot) const { return store._records.live(slot); }
            std::uint64_t             live_word(const std::size_t first) const { return store._records.live_word(first); }
            void                      move_run(const std::size_t from, const std::size_t to, const std::size_t count) { store._records.move_run(from, to, count); }
            static bool               gone(const Record& record) { return !record.live(); }
            void                      extend(const std::size_t size) { store._records.extend(size); }
            void                      truncate(const std::size_t size) { store._records.truncate(size); }
            void                      move(const std::size_t from, const std::size_t to) { store._records.lift(from, to); }
            void                      put(const std::size_t slot, const Record& record) { store._records.make(slot) = record; }
            void                      vacate(const std::size_t slot) { store._records.make(slot) = Record::dead(); }
            ValueSlots::Late<Record>& late() { return store._late; }
        };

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
                const Record& record = store->record_of(id);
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
                const Record& left  = store->record_of(a);
                const Record& right = store->record_of(b);
                if (left.datatype() != right.datatype() || left.tag() != right.tag() || left.length() != right.length()) return false;
                std::string buffer;
                return store->_text.equals(left.position(), left.length(), store->_text.view(right.position(), right.length(), buffer));
            }

            bool operator()(const ContentKey& key, const Node id) const
            {
                const Record& record = store->record_of(id);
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

        // The live record of the value node `id`, or null for an id that
        // the store holds no value for.
        const Record* live_record(const Node id) const
        {
            // A store without a record holds no value, whatever slots the
            // adjacency of a load has taken: the load of a whole file asks
            // for each value node of its adjacency ahead of the first
            // value.
            if (!is_value_id(id) || (_records.empty() && _late.empty())) return nullptr;
            const std::uint64_t sequence = id & id_payload;
            const Record*       record   = nullptr;
            if (sequence >= _slots.direct())
                record = record_behind_gap(id);
            else if (sequence < _records.size())
                record = &_records[static_cast<std::size_t>(sequence)];
            return record != nullptr && record->live() ? record : nullptr;
        }

        // The record of a value node that the store holds.
        const Record& record_of(const Node id) const
        {
            const std::uint64_t sequence = id & id_payload;
            if (sequence < _slots.direct()) return _records[static_cast<std::size_t>(sequence)];
            if (id == _entered) return *_entered_record;
            return *record_behind_gap(id);
        }

        // The record of a value node whose number is not below the numbers
        // that stand at their own slot, or null where the store has none
        // for it: the one entered last, the one at the slot of the number,
        // or the one of a late number. Out of line, as the rank is.
        ZELPH_NOINLINE const Record* record_behind_gap(const Node id) const
        {
            if (id == _entered) return _entered_record;
            const std::uint64_t sequence = id & id_payload;
            const std::uint64_t slot     = _slots.slot_of(sequence);
            if (slot != ValueSlots::none) return slot < _records.size() ? &_records[static_cast<std::size_t>(slot)] : nullptr;
            return _late.find(sequence);
        }

        // The record at `slot`, which the caller writes, behind dead
        // records for the slots between the last record and it: those of
        // value nodes without a text, of which a load read the adjacency
        // alone.
        //
        // A new record is made in the array and written there, and not
        // handed to the array as an argument. An argument passes through
        // memory, written as two words and read as one of 16 bytes, which a
        // processor does not forward from the two stores: the read waits
        // until they have left the pipeline, behind every instruction ahead
        // of them, the cache miss of the content index for the value before
        // among them. The misses of a load of values then no longer overlap,
        // which costs such a load a fifth of its time (measured).
        Record& record_at_slot(const std::size_t slot)
        {
            while (_records.size() < slot)
            {
                _records.emplace_back();
                _records[_records.size() - 1] = Record::dead();
            }
            if (_records.size() == slot) _records.emplace_back();
            return _records[slot];
        }

        Limits _limits;

        // One record for each value node, at its slot. The array ends
        // behind the last slot that was given a record: the slots behind
        // its end are those of value nodes without a text.
        Records    _records;
        ValueSlots _slots;

        // The records of the late numbers of a load, each under its number,
        // until order() puts them in their place (ValueSlots::Late).
        ValueSlots::Late<Record> _late;

        // The value node that was entered last, with its slot, which is
        // ValueSlots::none for a late number, and its record: the content
        // index asks for the record of a value while it takes it, and the
        // network for its slot once the store has it, which both get from
        // here where the number of the node lies behind a gap, without the
        // rank. 0 once order() has run, or the store was emptied.
        Node          _entered{0};
        std::uint64_t _entered_slot{0};
        const Record* _entered_record{nullptr};

        // The counter of sequence numbers (see counter()).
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
