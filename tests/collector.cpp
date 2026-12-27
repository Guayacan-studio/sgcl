//------------------------------------------------------------------------------
// SGCL: Smart Garbage Collection Library
// Copyright (c) 2022-2025 Sebastian Nibisz
// SPDX-License-Identifier: Apache-2.0
//------------------------------------------------------------------------------
#include "types.h"

#include <algorithm>
#include <cstring>
#include <fstream>
#include <set>

#if defined(__APPLE__)
#include <mach/mach.h>
#elif defined(__linux__)
#include <unistd.h>
#endif

// SPEC §3.7, §4.10, §5.5.

using namespace std::chrono_literals;

namespace {
    struct CollectTag;
    using Garbage = Probe<CollectTag>;
}

TEST(Collector_Tests, ForceCollectWaitReclaimsEverythingUnreachableAtTheCall) {
    ASSERT_TRUE(collect_until([] { return Garbage::alive() == 0; }));
    for (int round = 0; round < 3; ++round) {
        {
            sgcl::vector<tracked_ptr<Garbage>> items;
            for (int i = 0; i < 1000; ++i) {
                items.push_back(make_tracked<Garbage>(i));
            }
        }
        EXPECT_TRUE(collector::force_collect(true));
        EXPECT_EQ(Garbage::alive(), 0);
    }
    EXPECT_TRUE(collector::force_collect(false));
}

TEST(Collector_Tests, ConcurrentWaitersAllReturn) {
    run_with_timeout([] {
        std::vector<std::thread> threads;
        std::atomic<int> returned = 0;
        for (int t = 0; t < 8; ++t) {
            threads.emplace_back([&] {
                for (int i = 0; i < 5; ++i) {
                    tracked_ptr<Garbage> g = make_tracked<Garbage>(i);
                    if (collector::force_collect(true)) {
                        ++returned;
                    }
                }
            });
        }
        for (auto& t: threads) {
            t.join();
        }
        EXPECT_EQ(returned.load(), 40);
    }, 60s, "concurrent force_collect(true)");
}

TEST(Collector_Tests, ThreadsAllocateConcurrentlyWithCollections) {
    ASSERT_TRUE(collect_until([] { return Garbage::alive() == 0; }));
    run_with_timeout([] {
        std::atomic<bool> stop = false;
        std::thread collector_driver([&] {
            while (!stop.load()) {
                collector::force_collect(true);
            }
        });
        std::vector<std::thread> threads;
        for (int t = 0; t < 4; ++t) {
            threads.emplace_back([t] {
                sgcl::vector<tracked_ptr<Garbage>> kept;
                for (int i = 0; i < 20000; ++i) {
                    tracked_ptr<Garbage> g = make_tracked<Garbage>(i);
                    if (i % 100 == 0) {
                        kept.push_back(g);
                    }
                }
                for (size_t i = 0; i < kept.size(); ++i) {
                    EXPECT_EQ(kept[i]->value, int(i * 100)) << t;
                }
            });
        }
        for (auto& t: threads) {
            t.join();
        }
        stop = true;
        collector_driver.join();
    }, 60s, "allocation during collections");
    EXPECT_TRUE(collect_until([] { return Garbage::alive() == 0; }));
}

TEST(Collector_Tests, LiveObjectCountReflectsTheLastCycle) {
    ASSERT_TRUE(collect_until([] { return Garbage::alive() == 0; }));
    settle();
    auto base = collector::get_live_object_count();
    {
        sgcl::vector<tracked_ptr<Garbage>> items;
        for (int i = 0; i < 500; ++i) {
            items.push_back(make_tracked<Garbage>(i));
        }
        collector::force_collect(true);
        EXPECT_GE(collector::get_live_object_count(), base + 500);
        EXPECT_LE(collector::get_live_object_count(), base + 510);
        auto [guard, objects] = collector::get_live_objects();
        EXPECT_EQ(collector::get_live_object_count(), objects.size());
    }
    settle();
    EXPECT_LE(collector::get_live_object_count(), base + 10);
}

namespace {
    struct ListedTag;
    using Listed = Probe<ListedTag>;
}

TEST(Collector_Tests, GetLiveObjects) {
    tracked_ptr<Listed> a = make_tracked<Listed>(1);
    tracked_ptr<Listed> b = make_tracked<Listed>(2);
    void* dropped;
    {
        tracked_ptr<Listed> c = make_tracked<Listed>(3);
        dropped = c.get();
    }
    settle();
    {
        auto [guard, objects] = collector::get_live_objects();
        EXPECT_TRUE(guard);
        EXPECT_EQ(std::count(objects.begin(), objects.end(), (void*)a.get()), 1);
        EXPECT_EQ(std::count(objects.begin(), objects.end(), (void*)b.get()), 1);
        EXPECT_EQ(std::count(objects.begin(), objects.end(), dropped), 0);
        // Never blocks, even while the collector is paused.
        run_with_timeout([] { collector::get_live_object_count(); }, 10s, "get_live_object_count while paused");
        EXPECT_GE(collector::get_live_object_count(), objects.size());
        // Allocation and stores keep working while paused.
        tracked_ptr<Listed> d = make_tracked<Listed>(4);
        b = d;
    }
    settle();
    EXPECT_EQ(b->value, 4);
}

// A second snapshot waits until the first guard is released (SPEC §3.7).
TEST(Collector_Tests, GetLiveObjectsIsExclusive) {
    tracked_ptr<Listed> held = make_tracked<Listed>(5);
    void* address = held.get();
    run_with_timeout([address] {
        auto first = std::make_unique<std::tuple<collector::pause_guard, std::vector<void*>>>(collector::get_live_objects());
        ASSERT_TRUE(std::get<0>(*first));
        auto& listed = std::get<1>(*first);
        EXPECT_EQ(std::count(listed.begin(), listed.end(), address), 1);
        std::atomic<bool> second_done = false;
        std::atomic<bool> released = false;
        std::atomic<bool> overlapped = false;
        std::thread other([&] {
            auto [guard, objects] = collector::get_live_objects();
            if (!released.load()) {
                overlapped = true;
            }
            EXPECT_TRUE(guard);
            EXPECT_EQ(std::count(objects.begin(), objects.end(), address), 1);
            second_done = true;
        });
        std::this_thread::sleep_for(300ms);
        EXPECT_FALSE(second_done.load());
        released = true;
        first.reset();
        other.join();
        EXPECT_TRUE(second_done.load());
        EXPECT_FALSE(overlapped.load());
    }, 30s, "concurrent get_live_objects");
}

// A waiting force_collect from another thread completes once the snapshot is released.
TEST(Collector_Tests, ForceCollectWaitsForPauseRelease) {
    run_with_timeout([] {
        auto snapshot = std::make_unique<std::tuple<collector::pause_guard, std::vector<void*>>>(collector::get_live_objects());
        std::atomic<bool> done = false;
        std::thread waiter([&] {
            EXPECT_TRUE(collector::force_collect(true));
            done = true;
        });
        std::this_thread::sleep_for(200ms);
        EXPECT_FALSE(done.load());
        snapshot.reset();
        waiter.join();
        EXPECT_TRUE(done.load());
    }, 30s, "force_collect during a snapshot");
}

namespace {
    struct ThreadTag;
    using FromThread = Probe<ThreadTag>;
}

// Objects outlive the thread that allocated them; that thread's pages keep being collected (SPEC §5.5).
TEST(Collector_Tests, ObjectsOutliveTheirThread) {
    ASSERT_TRUE(collect_until([] { return FromThread::alive() == 0; }));
    auto kept = std::make_unique<tracked_ptr<FromThread>>();
    for (int t = 0; t < 8; ++t) {
        std::thread([&kept, t] {
            for (int i = 0; i < 1000; ++i) {
                tracked_ptr<FromThread> g = make_tracked<FromThread>(t * 1000 + i);
                if (t == 3 && i == 500) {
                    *kept = g;
                }
            }
        }).join();
    }
    EXPECT_TRUE(collect_until([] { return FromThread::alive() == 1; }));
    EXPECT_EQ((*kept)->value, 3500);
    kept.reset();
    EXPECT_TRUE(collect_until([] { return FromThread::alive() == 0; }));
    // A detached thread is fine as well.
    std::atomic<bool> finished = false;
    std::thread([&finished] {
        {
            tracked_ptr<FromThread> g = make_tracked<FromThread>(1);
        }
        finished = true;
    }).detach();
    while (!finished.load()) {
        std::this_thread::sleep_for(1ms);
    }
    EXPECT_TRUE(collect_until([] { return FromThread::alive() == 0; }));
}

namespace {
    // Its destructor makes a reference to another object from a raw pointer, once.
    struct Rescuer {
        explicit Rescuer(int i) noexcept
        : id(i) {
        }

        ~Rescuer() {
            ++destroyed;
            if (!saved) {
                saved = std::make_unique<tracked_ptr<Rescuer>>(other);
            }
        }

        int id;
        Rescuer* other = nullptr;
        inline static std::atomic<int> destroyed = 0;
        inline static std::unique_ptr<tracked_ptr<Rescuer>> saved;
    };
}

// SPEC §4.6 step 9: garbage that a destructor of the same sweep refers to again is kept, whole and usable.
TEST(Collector_Tests, SweepKeepsWhatADestructorRefersTo) {
    {
        tracked_ptr<Rescuer> a = make_tracked<Rescuer>(1);
        tracked_ptr<Rescuer> b = make_tracked<Rescuer>(2);
        a->other = b.get();
        b->other = a.get();
    }
    ASSERT_TRUE(collect_until([] { return Rescuer::destroyed.load() == 1; }));
    settle();
    ASSERT_EQ(Rescuer::destroyed.load(), 1);
    auto& saved = *Rescuer::saved;
    EXPECT_TRUE(saved->id == 1 || saved->id == 2);
    saved.reset();
    EXPECT_TRUE(collect_until([] { return Rescuer::destroyed.load() == 2; }));
    Rescuer::saved.reset();
}

// A vector's storage is a root before its element type is known; the collector must leave it alone.
TEST(Collector_Tests, StorageWithoutMetadataIsNotTraced) {
    auto array = detail::ArrayStorage::make(64 * sizeof(long), sizeof(long));
    auto data = (long*)detail::ArrayMaker<long>::data_of(array);
    std::fill_n(data, 64, 1L);
    settle();
    EXPECT_EQ(array->metadata.load(), nullptr);
    EXPECT_EQ(std::count(data, data + 64, 1L), 64);
    array->metadata = &detail::TypeInfo<long>::array_metadata();
    unique_ptr<long> owner{detail::UniquePtr<long>(data)};
}

// Allocating or freeing much large storage between two cycles speeds the collector up; nothing is lost on the way.
TEST(Collector_Tests, BurstOfLargeStorage) {
    settle();
    {
        HeldCollector held;
        std::vector<std::unique_ptr<sgcl::vector<int>>> many;
        for (int i = 0; i < 200; ++i) {
            many.push_back(std::make_unique<sgcl::vector<int>>());
            many.back()->resize(50000);
            many.back()->back() = i;
        }
        held.release();
        settle();
        settle();
        for (int i = 0; i < 200; ++i) {
            ASSERT_EQ(many[i]->back(), i);
        }
    }
    settle();
    settle();
    EXPECT_LT(collector::get_live_object_count(), 1000u);
}

// Records are pushed on one list by every new thread, without a lock; a lost one would leave its roots unscanned.
TEST(Collector_Tests, ThreadRecordsPushedTogether) {
    for (int round = 0; round < 30; ++round) {
        // Nothing takes records off the list meanwhile.
        HeldCollector held;
        auto& list = detail::process_state().threads_data;
        auto before = list.load();
        run_together(8, [](int) {
            for (int i = 0; i < 40; ++i) {
                auto record = std::make_unique<detail::Thread>(0, 0);
                record->retire();
            }
        });
        int pushed = 0;
        for (auto record = list.load(); record != before; record = record->next) {
            ++pushed;
        }
        ASSERT_EQ(pushed, 8 * 40);
        held.release();
        // Each record reserves a shadow stack until the collector drops it.
        settle();
    }
}

// Threads that use SGCL for the first time at the same moment are all registered: what each one roots survives.
TEST(Collector_Tests, ThreadsRegisterTogether) {
    ASSERT_TRUE(collect_until([] { return FromThread::alive() == 0; }));
    for (int round = 0; round < 40; ++round) {
        std::atomic<int> ready = 0;
        std::atomic<bool> checked = false;
        std::atomic<int> intact = 0;
        std::thread driver([&] {
            while (ready != 12) {
                std::this_thread::yield();
            }
            collector::force_collect(true);
            checked = true;
        });
        run_together(12, [&](int i) {
            tracked_ptr<FromThread> own = make_tracked<FromThread>(i);
            ++ready;
            while (!checked) {
                std::this_thread::yield();
            }
            intact += own->value == i;
        });
        driver.join();
        ASSERT_EQ(intact.load(), 12);
    }
    EXPECT_TRUE(collect_until([] { return FromThread::alive() == 0; }));
}

// Two snapshots asked for before the same cycle: each caller gets a full list, one after the other.
TEST(Collector_Tests, SnapshotsRequestedTogether) {
    tracked_ptr<Listed> held_object = make_tracked<Listed>(6);
    void* address = held_object.get();
    run_with_timeout([address] {
        HeldCollector held;
        std::atomic<int> inside = 0;
        std::atomic<int> complete = 0;
        std::atomic<bool> overlapped = false;
        auto snapshot = [&] {
            auto [guard, objects] = collector::get_live_objects();
            overlapped = overlapped || inside.fetch_add(1) != 0;
            std::this_thread::sleep_for(50ms);
            complete += guard && std::count(objects.begin(), objects.end(), address) == 1;
            --inside;
        };
        std::thread first(snapshot);
        std::thread second(snapshot);
        std::this_thread::sleep_for(100ms);
        held.release();
        first.join();
        second.join();
        EXPECT_FALSE(overlapped);
        EXPECT_EQ(complete, 2);
    }, 30s, "two snapshots");
}

namespace {
    struct FifteenPerPage {
        char data[4096];
    };
    static_assert(detail::TypeInfo<FifteenPerPage>::ObjectCount == 15);
}

// A page can be on offer to other threads while the free slots of an earlier refill still are in one thread's pool:
// those are not handed out twice.
TEST(Collector_Tests, SlotsInAPoolBelongToItsThread) {
    using Object = tracked_ptr<FifteenPerPage>;
    sgcl::vector<Object> page;
    for (int i = 0; i < 15; ++i) {
        page.push_back(make_tracked<FifteenPerPage>());
    }
    // More than half free: this thread refills its pool from the page, and uses one slot.
    for (int i = 0; i < 8; ++i) {
        page[i].reset();
    }
    settle();
    page[0] = make_tracked<FifteenPerPage>();
    // Everything in the page dies: free again, but for the slots in the pool.
    page.clear();
    settle();
    sgcl::vector<Object> own;
    sgcl::vector<Object> others;
    std::thread([&] {
        for (int i = 0; i < 30; ++i) {
            others.push_back(make_tracked<FifteenPerPage>());
        }
    }).join();
    for (int i = 0; i < 30; ++i) {
        own.push_back(make_tracked<FifteenPerPage>());
    }
    std::set<void*> addresses;
    for (auto& object : own) {
        addresses.insert(object.get());
    }
    for (auto& object : others) {
        addresses.insert(object.get());
    }
    EXPECT_EQ(addresses.size(), own.size() + others.size());
}

namespace {
    struct ReturnedBytes {
        char data[8000];
    };

    // The physical memory this process takes, or 0 where the test does not know how to ask.
    size_t resident_bytes() {
#if defined(SGCL_TEST_ASAN) || defined(SGCL_TEST_TSAN)
        return 0;  // a sanitizer keeps freed memory
#elif defined(__linux__)
        std::ifstream statm("/proc/self/statm");
        size_t total = 0, resident = 0;
        statm >> total >> resident;
        return resident * size_t(sysconf(_SC_PAGESIZE));
#elif defined(__APPLE__)
        // Without what malloc has given back and the system has not taken yet.
        task_vm_info info;
        mach_msg_type_number_t count = TASK_VM_INFO_COUNT;
        auto rc = task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&info, &count);
        return rc == KERN_SUCCESS ? info.phys_footprint : 0;
#else
        return 0;
#endif
    }
}

// SPEC §4.6 step 10: pages that become free leave the registry and go back to the system.
TEST(Collector_Tests, FreePagesAreReturned) {
    settle();
    const size_t before = resident_bytes();
    std::vector<uintptr_t> pages;
    for (int round = 0; round < 12; ++round) {
        pages.clear();
        sgcl::vector<tracked_ptr<ReturnedBytes>> objects;
        for (int i = 0; i < 8000; ++i) {
            tracked_ptr<ReturnedBytes> object = make_tracked<ReturnedBytes>();
            std::memset(object->data, round + 1, sizeof(object->data));
            pages.push_back((uintptr_t)object.get());
            objects.push_back(object);
        }
        ASSERT_TRUE(detail::process_state().pages.contains((void*)pages.back()));
        objects = {};
        settle();
        settle();
    }
    long registered = std::count_if(pages.begin(), pages.end(), [](uintptr_t p) {
        return detail::process_state().pages.contains((void*)p);
    });
    EXPECT_LT(registered, 100);
    if (before) {
        // One round takes 64 MB, and all of them 768. A cycle waits for the threads that freed the pages of the last.
        EXPECT_TRUE(collect_until([&] { return resident_bytes() < before + (size_t(200) << 20); }, 50))
            << before << " bytes before, " << resident_bytes() << " after";
    }
}
