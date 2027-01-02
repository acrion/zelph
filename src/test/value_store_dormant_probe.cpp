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

// A value store that has taken no value has allocated nothing, and neither a
// lookup, a count, a removal, nor the emptying that occurs before a load
// causes it to allocate: a session without a literal incurs no cost for the
// store. The content index and the two lookup tables are the parts that
// would: each allocates upon its construction, thus the store builds them
// with its first value. The reserve that a load makes for the values of its
// file is counted here as well: none for a file without values, and for the
// others one that spares the content index its growths.
//
// With the argument `slots`, the program counts what the store allocates for
// values whose sequence numbers do not follow one another: the records stand
// at the slots of the values, which are dense over the values the store holds
// (ValueSlots), so the numbers between two values and the numbers below the
// literal counter of a file cost no record. The resident size of a process
// shows that for millions of values; the count of the allocations shows it
// for two.
//
// With the argument `late`, the program follows the bytes that the store
// holds while it takes the values of a file in the order of the chunks, which
// is by datatype and not by sequence number, and while it puts them in their
// place at the end of the load: a load is to hold what it holds at its end,
// and no second copy of its records on the way there.
//
// What a process allocates is counted by its allocation functions, which is
// why this is a standalone program and not part of the test suite: it
// replaces the global ones and holds nothing but the store.

#include "network/value_store.hpp"

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>
#include <string>

namespace
{
    std::size_t allocations = 0;

    // The bytes that were asked for and not given back, and the most that
    // they have been. Each block carries its size ahead of the bytes it
    // hands out, in a header that keeps them aligned.
    std::size_t           held    = 0;
    std::size_t           highest = 0;
    constexpr std::size_t header  = alignof(std::max_align_t) > sizeof(std::size_t) ? alignof(std::max_align_t) : sizeof(std::size_t);
}

void* operator new(const std::size_t size)
{
    ++allocations;
    void* const memory = std::malloc(size + header);
    if (memory == nullptr) throw std::bad_alloc();
    *static_cast<std::size_t*>(memory) = size;
    held += size;
    if (held > highest) highest = held;
    return static_cast<char*>(memory) + header;
}

void operator delete(void* const memory) noexcept
{
    if (memory == nullptr) return;
    void* const block = static_cast<char*>(memory) - header;
    held -= *static_cast<std::size_t*>(block);
    std::free(block);
}

void operator delete(void* const memory, std::size_t) noexcept
{
    operator delete(memory);
}

int main(const int argc, const char* const* const argv)
{
    using zelph::network::ValueStore;

    constexpr const char* xsd_string = "http://www.w3.org/2001/XMLSchema#string";

#if defined(_ITERATOR_DEBUG_LEVEL) && _ITERATOR_DEBUG_LEVEL != 0
    // The checked containers in this standard library allocate a proxy
    // upon construction, so an empty store allocates there regardless of
    // what it does itself, and the count provides no information about it.
    std::printf("not counted: the containers of this build allocate when they are constructed\n");
    return 0;
#endif

    int        failures = 0;
    const auto expect   = [&failures](const bool holds, const char* const what)
    {
        if (holds) return;
        std::printf("FAILED: %s\n", what);
        ++failures;
    };

    if (argc > 1 && std::strcmp(argv[1], "slots") == 0)
    {
        // A slice of a large network keeps a few value nodes under their
        // ids, and a network that removed value nodes before it was saved
        // keeps the others. What two values cost a load does not grow with
        // the distance of their numbers: with a record for each sequence
        // number, it grew by a segment of records for every 256 numbers
        // between them.
        const auto load = [xsd_string](const std::uint64_t first, const std::uint64_t second)
        {
            ValueStore store;
            store.set_counter(second + 1);
            const std::uint32_t datatype = store.datatype_index(xsd_string);
            const std::size_t   before   = allocations;
            store.load(ValueStore::id_class | first, datatype, 0, "first");
            store.load(ValueStore::id_class | second, datatype, 0, "second");
            return allocations - before;
        };
        const std::uint64_t far      = std::uint64_t{1} << 40;
        const std::size_t   adjacent = load(1, 2);
        const std::size_t   apart    = load(1, 1 + far);
        std::printf("allocations of a load of two values: %zu with adjacent numbers, %zu with numbers 2^40 apart\n", adjacent, apart);
        expect(apart <= adjacent, "two values with numbers far apart cost no more allocations than two with adjacent numbers");

        // The two pairs above stand behind a missing number, the number 0,
        // so both are found through the bitmap of the slots. A pair from 0
        // onward has no gap and keeps no bitmap, and the first gap brings
        // the bitmap with it, at the same cost whatever its length.
        const std::size_t without_gap = load(0, 1);
        const std::size_t short_gap   = load(0, 2);
        const std::size_t long_gap    = load(0, far);
        std::printf("the same from the number 0: %zu without a gap, %zu with a gap of one number, %zu with one of 2^40 numbers\n", without_gap, short_gap, long_gap);
        expect(without_gap < adjacent, "values without a gap keep no bitmap");
        expect(long_gap == short_gap, "a gap costs the same allocations whatever its length");

        // The literal counter of a file is a number to the store: a value
        // that is created behind a load takes the counter as its sequence
        // number and the record behind the loaded ones, wherever the counter
        // lies. With a record for each sequence number, the creation filled
        // the records up to the counter.
        const auto create = [xsd_string, &expect](const std::uint64_t counter)
        {
            ValueStore store;
            store.set_counter(counter);
            store.load(ValueStore::id_class, store.datatype_index(xsd_string), 0, "loaded");
            const std::size_t before = allocations;
            expect(store.add("created", xsd_string, "") == (ValueStore::id_class | counter), "a value created behind a load takes the literal counter as its sequence number");
            return allocations - before;
        };
        const std::size_t behind_one = create(2);
        const std::size_t behind_all = create(std::uint64_t{1} << 41);
        std::printf("allocations of a value created behind a load: %zu at a counter of 2, %zu at a counter of 2^41\n", behind_one, behind_all);
        expect(behind_all <= behind_one, "a value created at a literal counter of 2^41 costs no more allocations than one created at a counter of 2");

        if (failures == 0) std::printf("the value store allocates for the values it holds and not for the numbers between them\n");
        return failures == 0 ? 0 : 1;
    }

    if (argc > 1 && std::strcmp(argv[1], "late") == 0)
    {
        // The values of `numbers` sequence numbers, without every
        // `missing`-th of them, in the order of a file: the even numbers of
        // one datatype, then the odd ones of another, which come below the
        // even ones. What the store holds at most while it takes them, at
        // most while it ends the load, and afterwards, in bytes.
        struct Held
        {
            std::size_t loading  = 0;
            std::size_t ordering = 0;
            std::size_t loaded   = 0;
        };
        const auto load = [](const std::uint64_t numbers, const std::uint64_t missing)
        {
            const auto left_out = [missing](const std::uint64_t number)
            { return missing != 0 && number % missing == missing - 1; };
            std::uint64_t values = 0;
            for (std::uint64_t number = 0; number < numbers; ++number)
                if (!left_out(number)) ++values;

            const std::size_t at_start = held;
            Held              result;
            {
                ValueStore store;
                store.set_counter(numbers);
                const std::uint32_t datatypes[2] = {store.datatype_index("http://example.org/a"), store.datatype_index("http://example.org/b")};
                store.reserve(values);
                highest = held;
                for (std::uint64_t parity = 0; parity < 2; ++parity)
                    for (std::uint64_t number = parity; number < numbers; number += 2)
                        if (!left_out(number)) store.load(ValueStore::id_class | number, datatypes[parity], 0, std::to_string(number));
                result.loading = highest - at_start;
                highest        = held;
                store.order();
                result.ordering = highest - at_start;
                result.loaded   = held - at_start;
            }
            return result;
        };
        const auto within_a_tenth = [](const std::size_t bytes, const std::size_t of)
        { return bytes <= of + of / 10; };

        // A file that lacks every third number: the values of the second
        // datatype are late ones, a third of all values, and the end of the
        // load puts them between the others. With the records of the late
        // values copied into an array that is extended for them at once,
        // the store holds a third of its records twice at that point, and
        // with the segments of the array kept until the walk writes into
        // them again, a part of them.
        const Held late = load(60000, 3);
        std::printf("bytes of a load with late values: %zu at most while it takes them, %zu at most while it ends, %zu afterwards\n", late.loading, late.ordering, late.loaded);
        expect(within_a_tenth(late.loading, late.loaded), "a load with late values holds no more than a tenth above what it holds afterwards while it takes its values");
        expect(within_a_tenth(late.ordering, late.loaded), "a load with late values holds no more than a tenth above what it holds afterwards while it puts them in place");

        // A file with every number: the store knows the slot of each number
        // ahead of the first value, writes each record where it stays, and
        // holds at no point more than at the end, beside the copy of a text
        // that lies across two blocks of the arena, which the content index
        // hashes as one piece.
        const Held whole = load(60000, 0);
        std::printf("bytes of a load of every number: %zu at most while it takes them, %zu at most while it ends, %zu afterwards\n", whole.loading, whole.ordering, whole.loaded);
        expect(whole.loading <= whole.loaded + 1024 && whole.ordering == whole.loaded, "a load of a value for every number holds at no point more than afterwards");

        // A file that lacks one number in a hundred: each number has the
        // slot that equals it until the end of the load, which closes the
        // slots of the missing ones.
        const Held few = load(60000, 100);
        std::printf("bytes of a load that lacks one number in a hundred: %zu at most while it takes them, %zu at most while it ends, %zu afterwards\n", few.loading, few.ordering, few.loaded);
        expect(within_a_tenth(few.loading, few.loaded) && within_a_tenth(few.ordering, few.loaded),
               "a load that lacks a few numbers holds no more than a tenth above what it holds afterwards");

        if (failures == 0) std::printf("a load holds no second copy of its records\n");
        return failures == 0 ? 0 : 1;
    }

    const std::size_t at_start = allocations;
    {
        ValueStore store;
        expect(allocations == at_start, "a store that took no value has allocated nothing");

        ValueStore::Parts parts;
        expect(store.find("x", xsd_string, "") == 0, "a store without a value finds none");
        expect(store.size() == 0, "a store without a value counts none");
        expect(!store.holds(ValueStore::id_class) && !store.parts(ValueStore::id_class, parts), "a store without a value holds none");
        store.erase(ValueStore::id_class);
        store.clear();
        expect(allocations == at_start, "a lookup, a count, a removal and the emptying leave such a store without an allocation");

        // The count is one that sees an allocation: the first value builds
        // the index, a record, and a block of the arena.
        store.add("x", xsd_string, "");
        expect(allocations > at_start, "the first value makes the store allocate");

        store.clear();
        const std::size_t emptied = allocations;
        store.clear();
        expect(store.find("x", xsd_string, "") == 0 && store.size() == 0, "an emptied store holds no value");
        expect(allocations == emptied, "an emptied store allocates nothing until its next value");
    }

    // A load sizes the content index for the values of the chunks it reads,
    // as the chunk directory records them, before it enters the first of
    // them (reserve). A file without value nodes gives the number 0, and the
    // store of such a load stays as it is: the reserve builds no table, and
    // neither does a question for the counter.
    {
        ValueStore        store;
        const std::size_t before = allocations;
        store.reserve(0);
        (void)store.counter();
        (void)store.next_id();
        expect(allocations == before, "the reserve of a load without values leaves the store without an allocation");
    }

    // With the reserve, the index takes the values of a load without a
    // growth of its bucket array, each of which hashes every value entered
    // so far once more: the same values cost fewer allocations with the
    // reserve than without it.
    {
        const auto load = [xsd_string](const bool reserved)
        {
            constexpr std::uint64_t values = 4096;
            ValueStore              store;
            store.set_counter(values);
            const std::uint32_t datatype = store.datatype_index(xsd_string);
            const std::size_t   before   = allocations;
            if (reserved) store.reserve(values);
            for (std::uint64_t i = 0; i < values; ++i)
                store.load(ValueStore::id_class | i, datatype, 0, std::to_string(i));
            return allocations - before;
        };
        const std::size_t with_reserve    = load(true);
        const std::size_t without_reserve = load(false);
        std::printf("allocations of a load of 4096 values: %zu with the reserve, %zu without\n", with_reserve, without_reserve);
        expect(with_reserve < without_reserve, "the reserve spares the index its growths while a load fills it");
    }

    if (failures == 0) std::printf("the value store allocates nothing before its first value\n");
    return failures == 0 ? 0 : 1;
}
