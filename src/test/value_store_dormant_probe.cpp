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
// with its first value.
//
// What a process allocates is counted by its allocation functions, which is
// why this is a standalone program and not part of the test suite: it
// replaces the global ones and holds nothing but the store.

#include "network/value_store.hpp"

#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <new>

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

    if (failures == 0) std::printf("the value store allocates nothing before its first value\n");
    return failures == 0 ? 0 : 1;
}
