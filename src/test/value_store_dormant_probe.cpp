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
// What a process allocates is counted by its allocation functions, which is
// why this is a standalone program and not part of the test suite: it
// replaces the global ones and holds nothing but the store.

#include "network/value_store.hpp"

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <new>
#include <string>

namespace
{
    std::size_t allocations = 0;
}

void* operator new(const std::size_t size)
{
    ++allocations;
    if (void* const memory = std::malloc(size != 0 ? size : 1)) return memory;
    throw std::bad_alloc();
}

void operator delete(void* const memory) noexcept
{
    std::free(memory);
}

void operator delete(void* const memory, std::size_t) noexcept
{
    std::free(memory);
}

int main()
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
