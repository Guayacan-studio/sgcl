//------------------------------------------------------------------------------
// SGCL: Smart Garbage Collection Library
// Copyright (c) 2022-2025 Sebastian Nibisz
// SPDX-License-Identifier: Apache-2.0
//------------------------------------------------------------------------------
#include "types.h"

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
    EXPECT_EQ(bounded->alloc(stack - 64), nullptr);
    EXPECT_EQ(bounded->alloc(stack + sizeof(stack)), nullptr);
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
