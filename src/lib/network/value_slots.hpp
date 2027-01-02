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

#include <ankerl/unordered_dense.h>

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <new>
#include <optional>
#include <type_traits>
#include <utility>
#include <vector>

namespace zelph::network
{
    // What a load keeps for the late numbers of one of the two arrays over
    // the slots of the value nodes, until the end of the load puts them in
    // their place (ValueSlots, ValueSlots::order): an element of the array
    // for each such number, found by the number.
    //
    // The numbers stand in groups of 64 that follow one another, under
    // the position of the group in the numbering. A group holds its
    // numbers as the bits of a word and their elements in a slab of its
    // own, in the order of the numbers, so an element is found by the
    // probe of its group and the count of the bits below its own, and
    // nothing records where an element stands. A slab grows in steps of
    // an eighth of its size at most, and an element that comes between
    // two others moves those above it within the slab, 63 at most. A
    // late number thus costs its element and a share of what its group
    // takes beside the slab, 24 bytes and a bucket, for as long as the
    // load runs.
    template <typename T>
    class LateNumbers
    {
        static_assert(std::is_nothrow_move_constructible_v<T>, "the elements of a slab move where a slab grows");
        static_assert(alignof(T) <= __STDCPP_DEFAULT_NEW_ALIGNMENT__, "a slab is plain memory");

    public:
        struct Group
        {
            std::uint64_t bits{0};       // the numbers of the group that have an element
            T*            slab{nullptr}; // their elements, in the order of the numbers
        };

        LateNumbers() = default;

        LateNumbers(const LateNumbers&)            = delete;
        LateNumbers& operator=(const LateNumbers&) = delete;

        ~LateNumbers() { clear(); }

        bool empty() const { return _count == 0; }

        // The number of elements.
        std::size_t size() const { return _count; }

        // The element of `sequence`, or null.
        const T* find(const std::uint64_t sequence) const
        {
            if (!_groups) return nullptr;
            const auto found = _groups->find(sequence >> 6);
            return found == _groups->end() ? nullptr : element(found->second, sequence);
        }

        // The same within a load, which asks for the numbers of a chunk
        // one after the other: the group of the number asked for last is
        // tried ahead of the probe.
        T* find(const std::uint64_t sequence)
        {
            const Group* const group = group_of(sequence >> 6);
            return group == nullptr ? nullptr : const_cast<T*>(element(*group, sequence));
        }

        // The element of `sequence`: the one it has, or the one that
        // `make` returns, which is entered for it. The element stays
        // where it is until the next one is entered. An exception leaves
        // the elements as they were.
        template <typename Make>
        T& obtain(const std::uint64_t sequence, Make&& make)
        {
            const std::uint64_t key   = sequence >> 6;
            Group*              group = group_of(key);
            if (group == nullptr)
            {
                if (!_groups) _groups.emplace();
                group     = &_groups->try_emplace(key).first->second;
                _last     = group;
                _last_key = key;
                _last_at  = _groups->size() - 1;
            }

            const std::uint64_t bit = std::uint64_t{1} << (sequence & 63);
            const auto          at  = static_cast<unsigned>(std::popcount(group->bits & (bit - 1)));
            if ((group->bits & bit) != 0) return group->slab[at];

            const auto held = static_cast<unsigned>(std::popcount(group->bits));
            if (held == capacity(held))
            {
                // The slab is full, or the group has none so far.
                T* const larger = static_cast<T*>(::operator new(capacity(held + 1) * sizeof(T)));
                try
                {
                    ::new (static_cast<void*>(larger + at)) T(make());
                }
                catch (...)
                {
                    ::operator delete(larger);
                    throw;
                }
                for (unsigned i = 0; i < at; ++i)
                    relocate(group->slab + i, larger + i);
                for (unsigned i = at; i < held; ++i)
                    relocate(group->slab + i, larger + i + 1);
                ::operator delete(group->slab);
                group->slab = larger;
            }
            else
            {
                T made = make();
                for (unsigned i = held; i > at; --i)
                    relocate(group->slab + i - 1, group->slab + i);
                ::new (static_cast<void*>(group->slab + at)) T(std::move(made));
            }
            group->bits |= bit;
            ++_count;
            return group->slab[at];
        }

        // The groups in the order of their keys, each under its key.
        // Valid until an element is entered.
        std::vector<std::pair<std::uint64_t, Group*>> in_order()
        {
            std::vector<std::pair<std::uint64_t, Group*>> groups;
            if (!_groups) return groups;
            groups.reserve(_groups->size());
            for (auto& [key, group] : *_groups)
                groups.emplace_back(key, &group);
            std::sort(groups.begin(), groups.end(), [](const auto& a, const auto& b)
                      { return a.first < b.first; });
            return groups;
        }

        // Calls `f` with each element, in no order of the numbers.
        template <typename F>
        void for_each(F&& f) const
        {
            if (!_groups) return;
            for (const auto& entry : *_groups)
            {
                const auto held = static_cast<unsigned>(std::popcount(entry.second.bits));
                for (unsigned i = 0; i < held; ++i)
                    f(entry.second.slab[i]);
            }
        }

        // Gives up the elements of a group and the memory of its slab.
        void release(Group& group)
        {
            const auto held = static_cast<unsigned>(std::popcount(group.bits));
            for (unsigned i = 0; i < held; ++i)
                group.slab[i].~T();
            ::operator delete(group.slab);
            group.slab = nullptr;
            group.bits = 0;
            _count -= held;
        }

        // Every element gone, and the memory released.
        void clear()
        {
            if (_groups)
            {
                for (auto& entry : *_groups)
                    release(entry.second);
            }
            _groups.reset();
            _last  = nullptr;
            _count = 0;
        }

    private:
        // The elements that a slab has room for once it holds `held`:
        // every count up to eight, and from there upward the counts an
        // eighth of the next power of two apart, which are the sizes
        // that an allocator keeps for blocks of this size anyway.
        static unsigned capacity(const unsigned held)
        {
            if (held <= 8) return held;
            const auto step = static_cast<unsigned>(std::bit_width(held - 1)) - 3;
            return (((held - 1) >> step) + 1) << step;
        }

        static void relocate(T* const from, T* const to)
        {
            ::new (static_cast<void*>(to)) T(std::move(*from));
            from->~T();
        }

        static const T* element(const Group& group, const std::uint64_t sequence)
        {
            const std::uint64_t bit = std::uint64_t{1} << (sequence & 63);
            return (group.bits & bit) == 0 ? nullptr : group.slab + std::popcount(group.bits & (bit - 1));
        }

        // The group under `key`, or null: the one that was asked for
        // last, the one that was made behind it, or the one the map finds.
        //
        // The map keeps its groups in the order in which they were made,
        // which is the order in which the first chunk with late numbers
        // named them. A later chunk names the numbers of another datatype,
        // and meets most of the groups in that same order, so the group
        // behind the one asked for last is tried ahead of the probe.
        Group* group_of(const std::uint64_t key)
        {
            if (_last != nullptr && _last_key == key) return _last;
            if (!_groups) return nullptr;
            const auto& made = _groups->values();
            if (_last != nullptr && _last_at + 1 < made.size() && made[_last_at + 1].first == key)
            {
                ++_last_at;
            }
            else
            {
                const auto found = _groups->find(key);
                if (found == _groups->end()) return nullptr;
                _last_at = static_cast<std::size_t>(found - _groups->begin());
            }
            // The map hands its groups out for reading, and owns them as
            // what they are.
            _last     = const_cast<Group*>(&made[_last_at].second);
            _last_key = key;
            return _last;
        }

        // The groups under their keys, in segments that keep a group
        // where it is. A map allocates when it is constructed, so it
        // exists from the first late number onward.
        std::optional<ankerl::unordered_dense::segmented_map<std::uint64_t, Group>> _groups;

        // The group that was asked for last, its key, and its place among
        // the groups of the map.
        Group*        _last{nullptr};
        std::uint64_t _last_key{0};
        std::size_t   _last_at{0};

        std::size_t _count{0};
    };

    // The column of an array that is not there, for ValueSlots::order()
    // where one of the two arrays is not kept: it has no slot and no late
    // element.
    struct AbsentColumn
    {
        std::size_t        size() const { return 0; }
        bool               live(std::size_t) const { return false; }
        static bool        gone(const char&) { return true; }
        void               extend(std::size_t) {}
        void               truncate(std::size_t) {}
        void               move(std::size_t, std::size_t) {}
        void               put(std::size_t, const char&) {}
        void               vacate(std::size_t) {}
        LateNumbers<char>& late() { return _late; }

    private:
        LateNumbers<char> _late;
    };

    // Where the value nodes of a network stand in the two arrays that hold
    // them: the records of the value store (ValueStore) and the adjacency of
    // the value nodes (value_node_array). Both arrays are dense over the
    // value nodes that the network holds, and a value node stands in both at
    // the same place, its slot. This class leads from the sequence number of
    // a value node to its slot.
    //
    // The slots follow the order of the sequence numbers: the slot of a
    // number is its rank, the count of the numbers below it that have a
    // slot. Where no number is missing, the rank of a number is the number
    // itself, so the numbers below direct() need one comparison and nothing
    // else: a network whose value nodes have the numbers from 0 onward
    // without a gap keeps two counts here, and its lookup is the index that
    // an array over the sequence numbers would take.
    //
    // From the first missing number upward, the numbers that have a slot are
    // the bits of a bitmap, kept in blocks of 512 numbers. A block holds the
    // slot of its first number and, in nine bits each, the count of its
    // numbers ahead of each of its words, so a rank costs the probe that
    // finds the block and the count of the bits of one word. A block exists
    // only where one of its numbers has a slot, and the blocks are found
    // through a hash map by their position among the sequence numbers, or
    // by their place among the blocks where none is missing between them: a
    // number without a slot costs its bit and its share of the 88 bytes that
    // a block and its key take and of the bucket of the block, 1.5 to 1.7
    // bits together, and a range of numbers without any slot costs nothing,
    // however long it is.
    //
    // A session gives the slots out in the order of the numbers: a new value
    // node takes the number at the literal counter, above every number that
    // has a slot, and the slot behind the last one (take). A load names the
    // numbers in the order of its file, which need not be theirs: a chunk of
    // the value section holds the values of one datatype, and a view may
    // read the values without the adjacency, which names the value nodes in
    // ascending order ahead of them, or one chunk of the adjacency ahead of
    // an earlier one. A slot that followed the order of the file would have
    // to move once the load knows every number, and the content of the two
    // arrays with it. Two things keep a load from that:
    //
    // - A load that is about to read a value for every number below its
    //   literal counter, or for all but a few of them, says so ahead of its
    //   first chunk (assume): each number then has the slot that equals it
    //   from the start, whatever the order of the file, and each array is
    //   one over the numbers for as long as the load runs. Where numbers
    //   stay without a value node, the end of the load closes their slots in
    //   one pass over the two arrays (order).
    // - In every other load, a number that comes below one that has a slot
    //   takes none (take answers `none` for it, a "late" number): what the
    //   load reads for it is kept by its number beside the array it belongs
    //   to (Late), in the order of the numbers, so that nothing has to say
    //   where it stands. The end of the load gives the late numbers their
    //   slots and puts their elements into the arrays, from the highest slot
    //   downward: the elements of the numbers that had a slot move up by the
    //   count of the late numbers below them, once, and those below the
    //   lowest late number stay where they are (order).
    //
    // A load whose numbers ascend, as those of the adjacency of a file do,
    // meets no late number, and the load of a whole file finds the slot of
    // each value through the bitmap that its adjacency left.
    //
    // The class does not synchronize anything. It changes only under the two
    // adjacency locks and the lock of the value store, all three held
    // exclusively, or within a load, which no reader runs beside: a reader
    // that holds one of the three reads it.
    class ValueSlots
    {
    public:
        ValueSlots() = default;

        // The block that took the last number is kept by its address.
        ValueSlots(const ValueSlots&)            = delete;
        ValueSlots& operator=(const ValueSlots&) = delete;
        ValueSlots(ValueSlots&&)                 = default;
        ValueSlots& operator=(ValueSlots&&)      = default;

        // The slot of a number that has none.
        static constexpr std::uint64_t none = ~std::uint64_t{0};

        // What a load keeps for its late numbers beside an array, and the
        // column of an array that is not there (order).
        template <typename T>
        using Late   = LateNumbers<T>;
        using Absent = AbsentColumn;

        // The numbers of a block.
        static constexpr unsigned      block_bits = 9;
        static constexpr std::uint64_t block_size = std::uint64_t{1} << block_bits;

        // The number of slots given out.
        std::uint64_t count() const { return _count; }

        // The numbers below it stand at the slot that equals them: no number
        // is missing below it.
        std::uint64_t direct() const { return _direct; }

        // The blocks of the bitmap.
        std::size_t blocks() const { return _blocks ? _blocks->size() : 0; }

        // The slot of `sequence`, or none.
        std::uint64_t slot_of(const std::uint64_t sequence) const
        {
            if (sequence < _direct) return sequence;
            return _count == _direct ? none : behind_gap(sequence);
        }

        // The slot of `sequence`: the one it has; the next one, for a number
        // above every number that has a slot; and none for a number that
        // comes below one with a slot and has none itself, which stays
        // without one until order() (Late). An exception leaves the slots as
        // they were.
        std::uint64_t take(const std::uint64_t sequence)
        {
            if (sequence < _direct) return sequence;
            if (sequence >= _end) return append(sequence);
            return taken_behind_gap(sequence);
        }

        // Gives every number below `numbers` the slot that equals it, ahead
        // of a load that reads a value node for each of them, or for all but
        // a few: the load then finds every slot by one comparison, in
        // whatever order its file names the numbers, and moves nothing for a
        // number that comes late. The arrays hold an element for the numbers
        // that the load has met and end behind the highest of them, so a
        // number that the load does not meet costs each array an element
        // below that end, for as long as the load runs. The end of the load
        // either confirms the slots, where it has met every number
        // (confirm), or closes those of the numbers it has not met (order).
        // Called where no slot is given out.
        void assume(const std::uint64_t numbers)
        {
            _count = _direct = _end = numbers;
            _assumed                = numbers != 0;
        }

        // Whether the slots are assumed ones, which the end of the load
        // confirms or closes.
        bool assumed() const { return _assumed; }

        // The load has met every number whose slot was assumed.
        void confirm() { _assumed = false; }

        // The numbers that have a slot among the 64 numbers from
        // `64 * index` onward, as bits, and the count of the numbers below
        // them that have a slot, which is the slot of the first of them.
        struct Word
        {
            std::uint64_t bits{0};
            std::uint64_t ahead{0};
        };
        Word word(const std::uint64_t index) const
        {
            const std::uint64_t first = index << 6;
            if (first + 64 <= _direct) return {~std::uint64_t{0}, first};

            // The numbers of the word below direct(), and those of its
            // block: the bits of a block begin at direct().
            Word found;
            if (first < _direct)
            {
                found.bits  = (std::uint64_t{1} << (_direct - first)) - 1;
                found.ahead = first;
            }
            else
            {
                found.ahead = _count;
            }
            if (!_blocks) return found;

            // The first block that is not below the word: the directory
            // holds the blocks in the order of their keys.
            const auto&         directory = _blocks->values();
            const std::uint64_t key       = first >> block_bits;
            std::size_t         at        = 0;
            for (std::size_t last = directory.size(); at != last;)
            {
                const std::size_t middle = at + (last - at) / 2;
                if (directory[middle].first < key)
                    at = middle + 1;
                else
                    last = middle;
            }
            if (at == directory.size()) return found;

            const Block& block = directory[at].second;
            if (directory[at].first != key)
            {
                if (first >= _direct) found.ahead = block.base;
                return found;
            }
            const auto in_block = static_cast<unsigned>(index & 7);
            found.bits |= block.words[in_block];
            if (first >= _direct) found.ahead = block.base + block.ahead_of(in_block);
            return found;
        }

        // Every slot forgotten, and the memory released.
        void clear()
        {
            _blocks.reset();
            _taken    = nullptr;
            _in_a_row = false;
            _reached  = 0;
            _assumed  = false;
            _count    = 0;
            _direct   = 0;
            _end      = 0;
        }

    private:
        // 512 numbers of the bitmap, from the number `512 * key` onward,
        // under the key of the block in the directory.
        struct Block
        {
            std::uint64_t base{0};   // the slot of the first number of the block that has one
            std::uint64_t before{0}; // for each of the words 1 to 7, the numbers with a slot ahead of it, in 9 bits at bit 9 * (word - 1)
            std::uint64_t words[8]{};

            std::uint64_t ahead_of(const unsigned word) const
            {
                return word == 0 ? 0 : (before >> (9 * (word - 1))) & 0x1FF;
            }
        };
        // The blocks, found by their keys and kept in segments that hold
        // them where they are: the directory grows by a segment and by the
        // doubling of its buckets, and copies no block.
        using block_map = ankerl::unordered_dense::segmented_map<std::uint64_t, Block>;

    public:
        // Walks the numbers that have a slot in ascending order, each with
        // its slot, from the first number that is not below `from`. Valid
        // until the slots change.
        class Cursor
        {
        public:
            explicit Cursor(const ValueSlots& slots, const std::uint64_t from = 0)
                : _direct(slots._direct)
                , _limit(slots._count)
                , _blocks(slots._blocks ? &slots._blocks->values() : nullptr)
            {
                if (from < _direct)
                {
                    _slot = from;
                    return;
                }
                _slot = _limit;
                if (_blocks == nullptr) return;

                // The first block that reaches `from`: the directory holds
                // the blocks in the order of their keys.
                const std::uint64_t key   = from >> block_bits;
                std::size_t         first = 0;
                for (std::size_t last = _blocks->size(); first != last;)
                {
                    const std::size_t middle = first + (last - first) / 2;
                    if ((*_blocks)[middle].first < key)
                        first = middle + 1;
                    else
                        last = middle;
                }
                if (first == _blocks->size()) return;
                const Block& block = (*_blocks)[first].second;
                if ((*_blocks)[first].first == key)
                {
                    // Within the block, the numbers below `from` are passed.
                    const auto          word  = static_cast<unsigned>((from >> 6) & 7);
                    const std::uint64_t below = (std::uint64_t{1} << (from & 63)) - 1;
                    enter(first, word);
                    _rest &= ~below;
                    _slot = block.base + block.ahead_of(word) + static_cast<std::uint64_t>(std::popcount(block.words[word] & below));
                }
                else
                {
                    enter(first, 0);
                    _slot = block.base;
                }
                settle();
            }

            bool done() const { return _slot >= _limit; }

            std::uint64_t slot() const { return _slot; }

            std::uint64_t sequence() const
            {
                return _slot < _direct ? _slot : _first | static_cast<std::uint64_t>(std::countr_zero(_rest));
            }

            // On to the next number. Among the numbers that stand at their
            // own slot this is a count, and within a word of the bitmap the
            // next bit: the step into the first block and the one to the
            // next word are kept out of line.
            void next()
            {
                ++_slot;
                if (_slot < _direct) return;
                if (_slot > _direct)
                {
                    _rest &= _rest - 1;
                    if (_rest != 0) return;
                }
                leave_word();
            }

            // A run is a stretch of numbers that follow one another without
            // a gap, so that their slots follow one another as well: the
            // numbers that stand at their own slot are one run, and behind
            // them each stretch of numbers within a word of the bitmap. A
            // loop that passes a run by counting costs what a loop over the
            // sequence numbers costs, and asks the walk once for each run.
            //
            // The numbers of the run that the walk stands at, from its
            // number onward: at least one unless the walk is done.
            std::uint64_t run() const
            {
                return _slot < _direct ? _direct - _slot : static_cast<std::uint64_t>(std::countr_one(_rest >> std::countr_zero(_rest)));
            }

            // The slot behind that run, or `bound` where the run reaches it.
            std::uint64_t run_end(const std::uint64_t bound) const { return (std::min)(_slot + run(), bound); }

            // On to the first number behind that run.
            void skip_run()
            {
                if (_slot < _direct)
                {
                    _slot = _direct;
                }
                else
                {
                    _slot += run();
                    // The lowest of the bits carries through the run, and
                    // past the word where the run ends it.
                    _rest &= _rest + (_rest & (~_rest + 1));
                    if (_rest != 0) return;
                }
                leave_word();
            }

        private:
            // Behind the last number that stands at its own slot, the blocks
            // begin; behind the last number of a word, the next word that
            // holds one.
            ZELPH_NOINLINE void leave_word()
            {
                if (_slot >= _limit) return;
                if (_slot == _direct) enter(0, 0);
                settle();
            }

            // The word `word` of the block at the place `block` of the
            // directory is the one the walk stands in.
            void enter(const std::size_t block, const unsigned word)
            {
                _block = block;
                _word  = word;
                _rest  = (*_blocks)[block].second.words[word];
                _first = ((*_blocks)[block].first << block_bits) | (std::uint64_t{word} << 6);
            }

            // On to the next word that holds a number, where the current one
            // holds none.
            void settle()
            {
                while (_rest == 0 && _slot < _limit)
                {
                    if (_word == 7)
                        enter(_block + 1, 0);
                    else
                        enter(_block, _word + 1);
                }
            }

            std::uint64_t                          _direct;
            std::uint64_t                          _limit;
            const block_map::value_container_type* _blocks;
            std::uint64_t                          _slot{0};
            std::size_t                            _block{0};
            unsigned                               _word{0};
            std::uint64_t                          _rest{0};  // the numbers of the word that the walk has not passed, as bits
            std::uint64_t                          _first{0}; // the first number of the word
        };

        // Leads numbers that have a slot to it, for a reader that asks for
        // them in runs that ascend, as a save asks for the values of a
        // chunk: the block of the number asked for last holds most of the
        // numbers asked for next, and the block of any other lies a few
        // places behind it in the directory.
        //
        // The values of many datatypes that take turns lie far apart in a
        // chunk, a block or several between one and the next, so a rank
        // that is read from the block of each number fetches a block from
        // the memory for each value, which is what such a save spends on
        // the numbers behind a gap. Where the directory holds the blocks in
        // a row, a finger therefore notes the slot of the first number of
        // each block, in an array that stays in the cache: eight bytes for
        // the 512 numbers of a block, held as long as the finger is, which
        // is 1.5 MiB for a hundred million numbers. A block of which every
        // number has a slot is known by the slot of the block behind it,
        // 512 above its own, and a number of such a block stands at the
        // slot of the block and its place in the block, without a look at
        // the block. Valid until the slots change.
        class Finger
        {
        public:
            explicit Finger(const ValueSlots& slots)
                : _slots(slots)
            {
                if (!slots._blocks || !slots._in_a_row) return;
                const auto& directory = slots._blocks->values();
                _starts.reserve(directory.size() + 1);
                for (const auto& entry : directory)
                    _starts.push_back(entry.second.base);
                _starts.push_back(slots._count);
            }

            // The slot of `sequence`, which has one.
            std::uint64_t slot_of(const std::uint64_t sequence)
            {
                if (sequence < _slots._direct) return sequence;
                const std::uint64_t key = sequence >> block_bits;
                if (!_starts.empty())
                {
                    // The number has a slot, so its block stands in the
                    // row.
                    const auto          at    = static_cast<std::size_t>(key - _slots._first_key);
                    const std::uint64_t start = _starts[at];
                    if (_starts[at + 1] - start == block_size) return start + (sequence & (block_size - 1));
                }
                if (_block == nullptr || _key != key)
                {
                    _block = &_slots._blocks->values()[_slots.block_place(key, _reached)].second;
                    _key   = key;
                }
                return slot_in(*_block, sequence);
            }

        private:
            const ValueSlots&          _slots;
            const Block*               _block{nullptr};
            std::uint64_t              _key{0};
            std::size_t                _reached{0};
            std::vector<std::uint64_t> _starts; // the slot of the first number of each block of a row, and behind the last one the count of the slots
        };

        // Ends a load: gives each late number its slot, or closes the
        // assumed slots of the numbers that the load did not meet, and moves
        // the content of the two arrays accordingly. Nothing moves where the
        // load met neither.
        //
        // The arrays are moved through a column each, which stands for an
        // array over the slots and for the late elements beside it:
        //
        //   std::size_t size() const         the slots that have an element
        //   bool live(slot) const            whether the slot has an element
        //                                    that is not gone
        //   static bool gone(const T&)       whether an element is gone
        //   void extend(size)                gives the slots up to `size`
        //                                    an element that is gone
        //   void truncate(size)              ends the array at `size`
        //   void move(from, to)              the slot `to` takes the element
        //                                    of the slot `from`
        //   void put(slot, T&)               the slot takes the element
        //   void vacate(slot)                the element of the slot is gone
        //   Late<T>& late()                  the late elements
        //
        // and may answer for 64 slots at once, and move a stretch of slots
        // down, where it has a faster way than slot by slot:
        //
        //   std::uint64_t live_word(first) const    live() of the 64 slots
        //                                           from `first`, as bits
        //   void move_run(from, to, count)          move() of `count` slots
        //                                           from `from` down to `to`
        //
        // An array ends behind the last of its elements that is not gone,
        // so a slot at its end that has nothing costs it nothing. After an
        // exception the elements may stand at other slots than their
        // numbers, and the arrays are to be emptied.
        template <typename First, typename Second>
        void order(First& first, Second& second)
        {
            if (_assumed)
            {
                _assumed = false;
                close(first, second);
            }
            else if (!first.late().empty() || !second.late().empty())
            {
                merge(first, second);
            }
            _taken = nullptr;
        }

    private:
        // The slot of a number that is not below direct(), through its bit
        // in the bitmap, or none. Out of line, so that a lookup which is not
        // led here stays the comparison it is where it stands.
        //
        // Where the directory holds a block for every stretch of 512 numbers
        // from its first one onward, as it does for a network that lacks
        // single numbers here and there, a block is found by its place in the
        // directory, and the hash map is asked only where blocks are missing
        // in between.
        ZELPH_NOINLINE std::uint64_t behind_gap(const std::uint64_t sequence) const
        {
            if (!_blocks) return none;
            const std::uint64_t key = sequence >> block_bits;
            if (_in_a_row)
            {
                const std::uint64_t at = key - _first_key;
                return at < _blocks->size() ? slot_in(_blocks->values()[static_cast<std::size_t>(at)].second, sequence) : none;
            }
            const auto found = _blocks->find(key);
            return found == _blocks->end() ? none : slot_in(found->second, sequence);
        }

        // The slot that a block gives the number `sequence` of its range, or
        // none where the number has no slot there.
        static std::uint64_t slot_in(const Block& block, const std::uint64_t sequence)
        {
            const auto          word = static_cast<unsigned>((sequence >> 6) & 7);
            const std::uint64_t bit  = std::uint64_t{1} << (sequence & 63);
            if ((block.words[word] & bit) == 0) return none;
            return block.base + block.ahead_of(word) + static_cast<std::uint64_t>(std::popcount(block.words[word] & (bit - 1)));
        }

        // The slot of a number that lies between direct() and the highest
        // number with a slot, or none where it has no slot, which makes it a
        // late number. Out of line as behind_gap is.
        //
        // A load asks for the numbers of its file in runs that ascend, the
        // value nodes of a side of the adjacency and the values of a
        // datatype, so the block of the number asked for last holds most of
        // the numbers asked for next, and the block of any other lies a few
        // places behind it in the directory, which holds the blocks in the
        // order of their keys: the walk goes on from the place it reached,
        // and looks the place up where a run begins anew or leaps.
        ZELPH_NOINLINE std::uint64_t taken_behind_gap(const std::uint64_t sequence)
        {
            const std::uint64_t key = sequence >> block_bits;
            if (_taken != nullptr && _taken_key == key) return slot_in(*_taken, sequence);
            if (!_blocks) return none;

            const auto&       directory = _blocks->values();
            const std::size_t at        = block_place(key, _reached);
            if (at == directory.size()) return none;
            const auto& found = directory[at];
            if (found.first != key) return none;
            // The directory hands its blocks out for reading, and owns them
            // as what they are.
            _taken     = const_cast<Block*>(&found.second);
            _taken_key = key;
            return slot_in(*_taken, sequence);
        }

        // The place in the directory of the first block whose key is not
        // below `key`, or the number of blocks where every key is: the
        // place that the key gives where the blocks stand in a row, and
        // otherwise the one that `reached` names, which the walk before
        // reached, one of the next few, or the one a search finds. `reached`
        // follows. Where the slots have blocks.
        std::size_t block_place(const std::uint64_t key, std::size_t& reached) const
        {
            const auto&       directory = _blocks->values();
            const std::size_t blocks    = directory.size();
            if (_in_a_row) return key < _first_key ? 0 : key - _first_key < blocks ? static_cast<std::size_t>(key - _first_key)
                                                                                   : blocks;

            std::size_t   at   = (std::min)(reached, blocks);
            std::uint64_t here = at != blocks ? directory[at].first : ~std::uint64_t{0};
            if (here < key)
            {
                for (unsigned step = 0; step < 3 && here < key; ++step)
                    here = ++at != blocks ? directory[at].first : ~std::uint64_t{0};
                if (here < key) at = first_block_from(key, at + 1, blocks);
            }
            else if (here > key && at != 0 && directory[at - 1].first >= key)
            {
                at = first_block_from(key, 0, at - 1);
            }
            reached = at;
            return at;
        }

        // The place of the first block whose key is not below `key` among
        // those from `first` up to `last`, or `last`.
        std::size_t first_block_from(const std::uint64_t key, std::size_t first, std::size_t last) const
        {
            const auto& directory = _blocks->values();
            while (first != last)
            {
                const std::size_t middle = first + (last - first) / 2;
                if (directory[middle].first < key)
                    first = middle + 1;
                else
                    last = middle;
            }
            return first;
        }

        // Gives the next slot to a number above every number that has one.
        std::uint64_t append(const std::uint64_t sequence)
        {
            if (sequence == _direct && _count == _direct)
            {
                // No number is missing so far.
                _end = ++_direct;
                return _count++;
            }
            return append_behind_gap(sequence);
        }

        // The block under `key`, which is the one that took the number
        // before or a new one behind every other: the directory holds the
        // blocks in the order of their keys (Cursor), since a block is added
        // for a number above every number that has a slot.
        Block* block_for_append(const std::uint64_t key)
        {
            if (_taken == nullptr || _taken_key != key) enter_block(key);
            return _taken;
        }

        // Makes the block under `key` the one that takes the next number,
        // and adds it to the directory where it is not there.
        ZELPH_NOINLINE void enter_block(const std::uint64_t key)
        {
            if (!_blocks) _blocks.emplace();
            const auto [found, added] = _blocks->try_emplace(key);
            if (added)
            {
                found->second.base = _count;
                if (_blocks->size() == 1)
                {
                    _first_key = key;
                    _in_a_row  = true;
                }
                else if (key != _first_key + (_blocks->size() - 1))
                {
                    _in_a_row = false;
                }
            }
            _taken     = &found->second;
            _taken_key = key;
        }

        // A one in each of the seven counts of a block.
        static constexpr std::uint64_t one_each = 0x0040201008040201ull;

        // The same as append for a number behind a gap, out of line as
        // behind_gap is.
        ZELPH_NOINLINE std::uint64_t append_behind_gap(const std::uint64_t sequence)
        {
            Block* const block = block_for_append(sequence >> block_bits);

            // The words above the one of the number hold none so far, and
            // each of them has one more number ahead of it now.
            const auto word = static_cast<unsigned>((sequence >> 6) & 7);
            block->words[word] |= std::uint64_t{1} << (sequence & 63);
            block->before += (one_each << (9 * word)) & 0x7FFFFFFFFFFFFFFFull;

            _end = sequence + 1;
            return _count++;
        }

        // Gives the next slots to the numbers `64 * index + i` for the bits
        // i of `bits`, all of them above every number that has a slot: what
        // append does for each of them, in one step for the word.
        void append_word(const std::uint64_t index, std::uint64_t bits)
        {
            if (bits == 0) return;
            const std::uint64_t first = index << 6;
            if (_count == _direct && first <= _direct && _direct - first < 64 && ((bits >> (_direct - first)) & 1) != 0)
            {
                // No number is missing so far, and the word goes on where
                // the numbers end: its numbers up to the first one that is
                // missing stand at the slot that equals them.
                const auto          from = static_cast<unsigned>(_direct - first);
                const auto          run  = static_cast<unsigned>(std::countr_one(bits >> from));
                const std::uint64_t row  = (run == 64 ? ~std::uint64_t{0} : (std::uint64_t{1} << run) - 1) << from;
                bits &= ~row;
                _count = _direct = _end = _direct + run;
                if (bits == 0) return;
            }

            Block* const block  = block_for_append(first >> block_bits);
            const auto   word   = static_cast<unsigned>(index & 7);
            const auto   number = static_cast<std::uint64_t>(std::popcount(bits));
            block->words[word] |= bits;
            block->before += number * ((one_each << (9 * word)) & 0x7FFFFFFFFFFFFFFFull);

            _end = first + 64 - static_cast<unsigned>(std::countl_zero(bits));
            _count += number;
        }

        // What order() does for one of the two arrays while it gives the
        // late numbers their slots, from the highest slot downward. The
        // array ends behind its highest element that is not gone: until the
        // walk has met that one, it leaves out what it meets, and from then
        // on it gives every slot its element.
        template <typename Column>
        struct Mover
        {
            explicit Mover(Column& column)
                : _column(column)
                , _held(column.size())
            {
            }

            // The elements of the slots [begin, end), which stood there
            // ahead of the walk, move up by `by` slots.
            void shift(const std::uint64_t begin, const std::uint64_t end, const std::uint64_t by)
            {
                std::uint64_t top = (std::min)(end, _held);
                if (!_reached)
                {
                    while (top > begin && !_column.live(static_cast<std::size_t>(top - 1)))
                        --top;
                    if (top <= begin) return;
                    reach(top + by);
                }
                for (std::uint64_t slot = top; slot > begin; --slot)
                    _column.move(static_cast<std::size_t>(slot - 1), static_cast<std::size_t>(slot - 1 + by));
            }

            // The slot takes the late element of the number with the bit
            // `bit` in the group, or is one without an element, where the
            // group holds none for the number.
            template <typename Group>
            void place(const std::uint64_t slot, Group* const group, const std::uint64_t bit)
            {
                auto* const element = group != nullptr && (group->bits & bit) != 0 ? group->slab + std::popcount(group->bits & (bit - 1)) : nullptr;
                if (!_reached)
                {
                    if (element == nullptr || Column::gone(*element)) return;
                    reach(slot + 1);
                }
                if (element != nullptr)
                    _column.put(static_cast<std::size_t>(slot), *element);
                else
                    _column.vacate(static_cast<std::size_t>(slot));
            }

            // The walk is through: the slots below `rest` stand as they
            // stood, and the array ends behind its last element that is not
            // gone.
            void finish(const std::uint64_t rest)
            {
                std::uint64_t end = _reached ? _end : (std::min)(_held, rest);
                if (!_reached)
                {
                    while (end != 0 && !_column.live(static_cast<std::size_t>(end - 1)))
                        --end;
                }
                _column.truncate(static_cast<std::size_t>(end));
            }

        private:
            // The walk has met the highest element that is not gone, which
            // stands at the slot ahead of `end` from now on.
            void reach(const std::uint64_t end)
            {
                _reached = true;
                _end     = end;
                if (end > _held) _column.extend(static_cast<std::size_t>(end));
            }

            Column&       _column;
            std::uint64_t _held;           // the slots that had an element ahead of the walk
            bool          _reached{false}; // whether the walk has met an element that is not gone
            std::uint64_t _end{0};         // where the array ends, once it has
        };

        // Gives the late numbers of a load their slots (order).
        //
        // The slots are built anew, from the words of the bitmap and those
        // of the late numbers in the order of the numbers. The content of
        // the arrays then moves from the highest slot downward, so that no
        // element is written over before it has moved: ahead of each late
        // number, the elements of the numbers above it that had a slot move
        // up by the count of the late numbers from it downward, as one
        // stretch of slots, and the late number takes the slot below them.
        // The groups of the late elements are given up as the walk passes
        // them, and the array of the records grows by what they release: a
        // segment of it is allocated where the walk first writes into it
        // (ValueStore::Records). The array of the adjacency takes its whole
        // size at once instead, when the walk meets its highest entry and
        // the groups still hold the late entries, so a load holds the
        // memory of each of these twice until the walk has given up its
        // group.
        template <typename First, typename Second>
        void merge(First& first, Second& second)
        {
            auto groups_first  = first.late().in_order();
            auto groups_second = second.late().in_order();

            ValueSlots    fresh;
            std::uint64_t late = 0;
            fresh._count = fresh._direct = fresh._end = _direct;
            {
                const auto* const directory = _blocks ? &_blocks->values() : nullptr;
                std::size_t       block     = 0;
                unsigned          word      = 0;
                const auto        ordered   = [&]() -> std::uint64_t
                {
                    // The next word of the bitmap that holds a number.
                    while (directory != nullptr && block != directory->size() && (*directory)[block].second.words[word] == 0)
                    {
                        if (++word == 8)
                        {
                            word = 0;
                            ++block;
                        }
                    }
                    return directory != nullptr && block != directory->size() ? ((*directory)[block].first << 3) | word : none;
                };
                for (std::size_t a = 0, b = 0;;)
                {
                    const std::uint64_t in_bitmap = ordered();
                    std::uint64_t       index     = in_bitmap;
                    if (a != groups_first.size()) index = (std::min)(index, groups_first[a].first);
                    if (b != groups_second.size()) index = (std::min)(index, groups_second[b].first);
                    if (index == none) break;

                    std::uint64_t bits = 0;
                    if (in_bitmap == index)
                    {
                        bits = (*directory)[block].second.words[word];
                        if (++word == 8)
                        {
                            word = 0;
                            ++block;
                        }
                    }
                    std::uint64_t late_bits = 0;
                    if (a != groups_first.size() && groups_first[a].first == index) late_bits |= groups_first[a++].second->bits;
                    if (b != groups_second.size() && groups_second[b].first == index) late_bits |= groups_second[b++].second->bits;
                    late += static_cast<std::uint64_t>(std::popcount(late_bits));
                    fresh.append_word(index, bits | late_bits);
                }
            }

            // An array without an element and without a late one has
            // nothing to move, as the array of the adjacency in a view of
            // the values alone.
            const bool    moves_first  = first.size() != 0 || !first.late().empty();
            const bool    moves_second = second.size() != 0 || !second.late().empty();
            Mover<First>  mover_first(first);
            Mover<Second> mover_second(second);
            std::uint64_t above = late;   // the late numbers from the current one downward
            std::uint64_t end   = _count; // the slots from here upward have moved
            for (std::size_t a = groups_first.size(), b = groups_second.size(); a != 0 || b != 0;)
            {
                std::uint64_t index = 0;
                if (a != 0) index = groups_first[a - 1].first;
                if (b != 0) index = (std::max)(index, groups_second[b - 1].first);
                auto* const group_first  = a != 0 && groups_first[a - 1].first == index ? groups_first[--a].second : nullptr;
                auto* const group_second = b != 0 && groups_second[b - 1].first == index ? groups_second[--b].second : nullptr;

                const Word held = word(index);
                for (std::uint64_t bits = (group_first != nullptr ? group_first->bits : 0) | (group_second != nullptr ? group_second->bits : 0); bits != 0;)
                {
                    const std::uint64_t bit = std::uint64_t{1} << (63 - std::countl_zero(bits));
                    bits ^= bit;
                    // The numbers below the late one that had a slot, which
                    // is the slot of the first such number above it.
                    const std::uint64_t below = held.ahead + static_cast<std::uint64_t>(std::popcount(held.bits & (bit - 1)));
                    if (below < end)
                    {
                        if (moves_first) mover_first.shift(below, end, above);
                        if (moves_second) mover_second.shift(below, end, above);
                    }
                    --above;
                    if (moves_first) mover_first.place(below + above, group_first, bit);
                    if (moves_second) mover_second.place(below + above, group_second, bit);
                    end = below;
                }
                if (group_first != nullptr) first.late().release(*group_first);
                if (group_second != nullptr) second.late().release(*group_second);
            }
            mover_first.finish(end);
            mover_second.finish(end);

            first.late().clear();
            second.late().clear();
            *this = std::move(fresh);
        }

        // Closes the assumed slots of the numbers that a load did not meet
        // (order): the numbers for which one of the two arrays holds an
        // element that is not gone keep a slot, in the order of the numbers,
        // and their elements move down to it, in one pass from the lowest
        // slot upward. The pass takes the numbers 64 at a time: up to the
        // first number that lost its slot nothing moves, and from there on
        // the elements of a word that an array holds in full move as one
        // stretch.
        template <typename First, typename Second>
        void close(First& first, Second& second)
        {
            const std::uint64_t numbers = (std::max<std::uint64_t>)(first.size(), second.size());
            ValueSlots          fresh;
            std::uint64_t       slot = 0;
            Closed              closed_first;
            Closed              closed_second;
            for (std::uint64_t base = 0; base < numbers; base += 64)
            {
                const std::uint64_t in_first  = live_word(first, static_cast<std::size_t>(base));
                const std::uint64_t in_second = live_word(second, static_cast<std::size_t>(base));
                const std::uint64_t kept      = in_first | in_second;
                fresh.append_word(base >> 6, kept);
                close_word(first, in_first, kept, base, slot, closed_first);
                close_word(second, in_second, kept, base, slot, closed_second);
                slot += static_cast<std::uint64_t>(std::popcount(kept));
            }
            first.truncate(closed_first.ends);
            second.truncate(closed_second.ends);
            *this = std::move(fresh);
        }

        // What close() has done to one of the two arrays so far: where the
        // array ends, behind its last element that is not gone, and the
        // lowest slot that an element has moved away from, if any has.
        struct Closed
        {
            std::size_t ends{0};
            std::size_t left_behind_from{~std::size_t{0}};
        };

        // What close() does for one array and the 64 numbers from `base`
        // onward: `held` are those the array holds an element for that is
        // not gone, `kept` those that keep a slot, the first of which takes
        // the slot `slot`.
        template <typename Column>
        static void close_word(Column& column, const std::uint64_t held, const std::uint64_t kept, const std::uint64_t base, const std::uint64_t slot, Closed& closed)
        {
            if (slot == base && (kept & (kept + 1)) == 0)
            {
                // No number below lost its slot, and none of the word that
                // is followed by one that keeps it: every element stands
                // where it stays.
                if (held != 0) closed.ends = static_cast<std::size_t>(base) + 64 - static_cast<unsigned>(std::countl_zero(held));
                return;
            }

            // The elements move down in stretches of numbers that follow one
            // another, lowest first.
            for (std::uint64_t rest = held; rest != 0;)
            {
                const auto          first = static_cast<unsigned>(std::countr_zero(rest));
                const auto          run   = static_cast<unsigned>(std::countr_one(rest >> first));
                const std::uint64_t to    = slot + static_cast<std::uint64_t>(std::popcount(kept & ((std::uint64_t{1} << first) - 1)));
                if (to != base + first)
                {
                    move_run(column, static_cast<std::size_t>(base + first), static_cast<std::size_t>(to), run);
                    closed.left_behind_from = (std::min)(closed.left_behind_from, static_cast<std::size_t>(base + first));
                }
                closed.ends = static_cast<std::size_t>(to) + run;
                rest        = first + run == 64 ? 0 : rest & (~std::uint64_t{0} << (first + run));
            }
            // A number that keeps its slot without an element in this array
            // takes one that may hold what an element left behind when it
            // moved down, which is no element of the number: from the
            // lowest slot that an element has moved away from upward.
            if (slot + 64 <= closed.left_behind_from) return;
            for (std::uint64_t rest = kept & ~held; rest != 0; rest &= rest - 1)
            {
                const auto        bit = static_cast<unsigned>(std::countr_zero(rest));
                const std::size_t to  = static_cast<std::size_t>(slot) + static_cast<unsigned>(std::popcount(kept & ((std::uint64_t{1} << bit) - 1)));
                if (to != base + bit && column.live(to)) column.vacate(to);
            }
        }

        // The slots among the 64 from `first` onward for which a column
        // holds an element that is not gone, as bits: what the column
        // answers for them at once, or for each of them.
        template <typename Column>
        static std::uint64_t live_word(const Column& column, const std::size_t first)
        {
            if constexpr (requires { column.live_word(first); })
            {
                return column.live_word(first);
            }
            else
            {
                std::uint64_t bits = 0;
                for (unsigned i = 0; i < 64; ++i)
                {
                    if (column.live(first + i)) bits |= std::uint64_t{1} << i;
                }
                return bits;
            }
        }

        // The slots from `to` onward take the elements of the `count` slots
        // from `from` onward, which lie above them, lowest first: what the
        // column does for a stretch, or for each of them.
        template <typename Column>
        static void move_run(Column& column, const std::size_t from, const std::size_t to, const std::size_t count)
        {
            if constexpr (requires { column.move_run(from, to, count); })
            {
                column.move_run(from, to, count);
            }
            else
            {
                for (std::size_t i = 0; i < count; ++i)
                    column.move(from + i, to + i);
            }
        }

        // The slots given out, and the numbers below which none is missing.
        std::uint64_t _count{0};
        std::uint64_t _direct{0};

        // One above the highest number that has a slot: a number from here
        // upward is appended.
        std::uint64_t _end{0};

        // Whether the slots are assumed ones (assume).
        bool _assumed{false};

        // The bitmap of the numbers from direct() upward that have a slot,
        // as its blocks under their keys. A map allocates when it is
        // constructed, so it exists from the first number behind a gap
        // onward.
        std::optional<block_map> _blocks;

        // The block of the number that was given or asked for a slot last
        // (take), and its key: null where no block was asked for so far. The
        // segments of the directory keep a block where it is. Read and
        // written by take alone, which runs under the exclusive locks or
        // within a load, and never by a lookup.
        Block*        _taken{nullptr};
        std::uint64_t _taken_key{0};

        // Whether the directory holds a block for every key from that of
        // its first block onward, so that the block of the key k stands at
        // the place k - _first_key (behind_gap).
        bool          _in_a_row{false};
        std::uint64_t _first_key{0};

        // The place in the directory that the last number led to which a
        // load asked for between direct() and the highest number with a
        // slot (taken_behind_gap): where the walk for the next one begins.
        // Any place does, and one behind the directory as well.
        std::size_t _reached{0};
    };
}
