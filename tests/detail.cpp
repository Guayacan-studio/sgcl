//------------------------------------------------------------------------------
// SGCL: Smart Garbage Collection Library
// Copyright (c) 2022-2025 Sebastian Nibisz
// SPDX-License-Identifier: Apache-2.0
//------------------------------------------------------------------------------
#include "types.h"

#include <algorithm>
#include <random>

// Paths that the other tests reach only when threads happen to meet, each decided here.

using namespace std::chrono_literals;

TEST(Detail_Test, SpinLockWaitsForItsOwner) {
    detail::SpinLock mutex;
    std::atomic<bool> started = false;
    std::atomic<bool> entered = false;
    mutex.lock();
    std::thread waiter([&] {
        started = true;
        mutex.lock();
        entered = true;
        mutex.unlock();
    });
    while (!started) {
        std::this_thread::yield();
    }
    std::this_thread::sleep_for(50ms);
    EXPECT_FALSE(entered);
    mutex.unlock();
    waiter.join();
    EXPECT_TRUE(entered);
}

TEST(Detail_Test, StackCellsOutsideTheKnownStack) {
    alignas(16) char stack[256];
    auto low = (uintptr_t)stack;
    auto bounded = std::make_unique<detail::StackPointerAllocator>(low, low + sizeof(stack));
    EXPECT_NE(bounded->alloc(stack + 64), nullptr);
    EXPECT_EQ(bounded->alloc((void*)(low - 64)), nullptr);
    EXPECT_EQ(bounded->alloc((void*)(low + sizeof(stack))), nullptr);
    // A platform that does not report the stack: every address has a cell.
    auto unknown = std::make_unique<detail::StackPointerAllocator>(0, 0);
    EXPECT_NE(unknown->alloc(stack + 64), nullptr);
}

// Freeing many more pages than were allocated since the last cycle makes the collector come back soon.
TEST(Detail_Test, FreeingManyPagesShortensTheSleep) {
    struct Large {
        char data[4096];
    };
    {
        std::vector<unique_ptr<Large>> many;
        for (int i = 0; i < 4096; ++i) {
            many.push_back(make_tracked<Large>());
        }
        collector::force_collect(true);
        collector::force_collect(true);
    }
    for (int i = 0; i < 4; ++i) {
        collector::force_collect(true);
    }
    EXPECT_LT(collector::get_live_object_count(), size_t(4096));
}

// Every address inside a slot maps to that slot, for every object size a page can hold: the index is a multiplication
// by a rounded reciprocal.
TEST(Detail_Test, SlotIndexForEveryObjectSize) {
    detail::ChildPointers no_children(false, 8);
    constexpr size_t capacity = config::PageSize - sizeof(void*);
    auto data = std::make_unique<char[]>(config::PageSize);
    std::vector<uint64_t> header(3 * config::PageSize / sizeof(uint64_t));
    for (size_t size = 1; size <= capacity; ++size) {
        unsigned count = unsigned(capacity / size);
        detail::Metadata metadata(no_children, nullptr, nullptr, nullptr, size, count, false, sizeof(void*), 0);
        auto page = new(header.data()) detail::Page(nullptr, data.get(), &metadata);
        for (unsigned i = 0; i < count; ++i) {
            auto first = data.get() + i * size;
            ASSERT_EQ(page->pointer_of(i), first);
            ASSERT_EQ(page->index_of(first), i) << size;
            ASSERT_EQ(page->index_of(first + size - 1), i) << size;
        }
        // The header word and the bytes after the last slot are nobody's.
        ASSERT_GE(page->index_of(data.get() - 1), count) << size;
        ASSERT_GE(page->index_of(data.get() + count * size), count) << size;
    }
}

TEST(Detail_Test, MergeSortOrdersByAddress) {
    struct Item {
        Item* next = nullptr;
    };
    std::vector<Item> items(300);
    std::mt19937 random(7);
    for (size_t count = 0; count <= items.size(); count += count < 20 ? 1 : 40) {
        std::vector<Item*> order;
        for (size_t i = 0; i < count; ++i) {
            order.push_back(&items[i]);
        }
        std::shuffle(order.begin(), order.end(), random);
        Item* head = nullptr;
        for (auto item : order) {
            item->next = head;
            head = item;
        }
        size_t index = 0;
        for (auto item = detail::merge_sort<&Item::next>(head); item; item = item->next, ++index) {
            ASSERT_EQ(item, &items[index]);
        }
        ASSERT_EQ(index, count);
    }
}

// Threads that add the first pages of one region at once share its leaf, and none of their bits is lost.
TEST(Detail_Test, PageRegistryAddedTogether) {
    static detail::PageRegistry registry;
    constexpr int Threads = 8;
    constexpr uintptr_t Regions = 300;
    auto address = [](uintptr_t region, int thread) {
        return (void*)((region << (detail::PageRegistry::PageBits + detail::PageRegistry::LeafBits))
                       + (uintptr_t(thread) << detail::PageRegistry::PageBits));
    };
    std::atomic<int> arrived = 0;
    run_together(Threads, [&](int thread) {
        for (uintptr_t region = 0; region < Regions; ++region) {
            ++arrived;
            while (arrived < int(region + 1) * Threads) {
            }
            registry.add(address(region, thread));
        }
    });
    detail::PageRegistry::Cursor cursor;
    for (uintptr_t region = 0; region < Regions; ++region) {
        for (int thread = 0; thread < Threads; ++thread) {
            ASSERT_TRUE(registry.contains(address(region, thread)));
            ASSERT_TRUE(registry.contains(address(region, thread), cursor));
        }
        ASSERT_FALSE(registry.contains(address(region, Threads)));
        ASSERT_FALSE(registry.contains(address(region, Threads), cursor));
        registry.remove(address(region, 0));
        ASSERT_FALSE(registry.contains(address(region, 0)));
    }
    ASSERT_FALSE(registry.contains(address(Regions, 0)));
    ASSERT_FALSE(registry.contains(address(Regions, 0), cursor));
    // Outside the 48 bits it covers.
    ASSERT_FALSE(registry.contains((void*)(uintptr_t(1) << 60)));
    ASSERT_FALSE(registry.contains((void*)(uintptr_t(1) << 60), cursor));
}

// The capacity a vector gets for each size of storage: enough, within its page, and no slot shared.
TEST(Detail_Test, StorageOfEverySizeClass) {
    std::vector<size_t> sizes;
    for (size_t n = 1; n < 300000; n += 1 + n / 40) {
        sizes.push_back(n);
    }
    // Around the largest storage that shares a page and the smallest large allocation.
    for (size_t n = detail::PageDataSize - 100; n <= detail::PageDataSize + 100; ++n) {
        sizes.push_back(n);
    }
    std::vector<std::unique_ptr<sgcl::vector<unsigned char>>> storages;
    for (auto n : sizes) {
        auto& v = *storages.emplace_back(std::make_unique<sgcl::vector<unsigned char>>());
        v.reserve(n);
        ASSERT_GE(v.capacity(), n);
        ASSERT_LE(v.capacity(), std::max<size_t>(8, n * 3 / 2 + 8)) << n;
        v.resize(v.capacity(), (unsigned char)(n % 251));
        ASSERT_EQ(v.capacity(), v.size());
    }
    settle();
    for (size_t i = 0; i < sizes.size(); ++i) {
        auto& v = *storages[i];
        ASSERT_EQ(size_t(std::count(v.begin(), v.end(), (unsigned char)(sizes[i] % 251))), v.size()) << sizes[i];
    }
}
