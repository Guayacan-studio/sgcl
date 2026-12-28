//------------------------------------------------------------------------------
// SGCL: Smart Garbage Collection Library
// Copyright (c) 2022-2025 Sebastian Nibisz
// SPDX-License-Identifier: Apache-2.0
//------------------------------------------------------------------------------
#include "types.h"

// SPEC §4.10, §5.7, §5.8. Each statement runs in a re-executed child process; the collector thread rules out fork.

using namespace std::chrono_literals;

namespace {
    class FatalDeathTest : public ::testing::Test {
    protected:
        void SetUp() override {
            GTEST_FLAG_SET(death_test_style, "threadsafe");
        }
    };

    struct Victim {
        int value = 1;
    };

    struct LiveObjectsFromHook {
        void sgcl_finalize() noexcept {
            collector::get_live_objects();
        }
    };

    struct TerminateFromHook {
        void sgcl_finalize() noexcept {
            collector::terminate();
        }
    };

    // Waits long enough for the collector thread to abort the process.
    void collect_and_wait() {
        for (int i = 0; i < 4; ++i) {
            collector::force_collect(false);
            std::this_thread::sleep_for(50ms);
        }
        collector::force_collect(true);
        std::this_thread::sleep_for(10s);
    }
}

TEST_F(FatalDeathTest, AdoptingUnmanagedMemory) {
    EXPECT_DEATH({
        static Victim outside;
        tracked_ptr<Victim> adopted(&outside);
    }, "sgcl: fatal: .*does not manage");
}

TEST_F(FatalDeathTest, TerminateWhileHoldingPauseGuard) {
    EXPECT_DEATH({
        auto snapshot = collector::get_live_objects();
        collector::terminate();
    }, "sgcl: fatal: .*pause_guard");
}

namespace {
    // Constructed before the thread's first SGCL use, so destroyed after the thread's record retires.
    struct LateUser {
        ~LateUser() {
            tracked_ptr<Victim> late = make_tracked<Victim>();
        }
    };
}

TEST_F(FatalDeathTest, UseAfterThreadRecordRetired) {
    EXPECT_DEATH({
        std::thread([] {
            thread_local LateUser late_user;
            (void)&late_user;
            tracked_ptr<Victim> first = make_tracked<Victim>();
        }).join();
    }, "sgcl: fatal: .*retired");
}

TEST_F(FatalDeathTest, AdoptingADestroyedObject) {
    EXPECT_DEATH({
        auto owned = make_tracked<Victim>();
        Victim* raw = owned.get();
        owned.reset();
        tracked_ptr<Victim> adopted(raw);
    }, "sgcl: fatal: ");
}

TEST_F(FatalDeathTest, GetLiveObjectsFromAFinalizeHook) {
    EXPECT_DEATH({
        {
            tracked_ptr<LiveObjectsFromHook> p = make_tracked<LiveObjectsFromHook>();
        }
        collect_and_wait();
    }, "sgcl: fatal: .*collector thread");
}

TEST_F(FatalDeathTest, TerminateFromAFinalizeHook) {
    EXPECT_DEATH({
        {
            tracked_ptr<TerminateFromHook> p = make_tracked<TerminateFromHook>();
        }
        collect_and_wait();
    }, "sgcl: fatal: .*collector thread");
}

TEST_F(FatalDeathTest, GetLiveObjectsWhileHoldingAPauseGuard) {
    EXPECT_DEATH({
        auto first = collector::get_live_objects();
        auto second = collector::get_live_objects();
    }, "sgcl: fatal: .*pause_guard");
}

namespace {
    // SPEC §4.10: terminate is idempotent; afterwards force_collect returns false at once and allocation still works.
    [[noreturn]] void use_after_terminate() {
        tracked_ptr<Victim> kept = make_tracked<Victim>();
        collector::terminate();
        collector::terminate();
        bool ok = !collector::force_collect(true) && !collector::force_collect(false);
        auto snapshot = collector::get_live_objects();
        ok = ok && !std::get<0>(snapshot);
        for (int i = 0; i < 1000; ++i) {
            tracked_ptr<Victim> v = make_tracked<Victim>();
            ok = ok && v->value == 1;
        }
        ok = ok && kept->value == 1;
        std::fflush(stdout);
        std::_Exit(ok ? 0 : 3);
    }
}

TEST_F(FatalDeathTest, AfterTerminate) {
    EXPECT_EXIT(use_after_terminate(), ::testing::ExitedWithCode(0), "");
}

TEST_F(FatalDeathTest, WaitingWhileHoldingAPauseGuard) {
    EXPECT_DEATH({
        auto snapshot = collector::get_live_objects();
        collector::force_collect(true);
    }, "sgcl: fatal: .*pause_guard");
}

// The header word of a live page is inside it, but no object is there.
TEST_F(FatalDeathTest, AdoptingAPageHeader) {
    EXPECT_DEATH({
        tracked_ptr<Victim> live = make_tracked<Victim>();
        auto page = (uintptr_t)live.get() & ~(uintptr_t)(config::PageSize - 1);
        tracked_ptr<Victim> adopted((Victim*)page);
    }, "sgcl: fatal: .*does not manage");
}

TEST_F(FatalDeathTest, AdoptingAnAddressAbove48Bits) {
    EXPECT_DEATH({
        tracked_ptr<Victim> adopted((Victim*)(uintptr_t(1) << 50));
    }, "sgcl: fatal: .*does not manage");
}

TEST_F(FatalDeathTest, ManagedMemoryAbove48Bits) {
    EXPECT_DEATH(detail::process_state().pages.add((void*)(uintptr_t(1) << 50)), "sgcl: fatal: .*48-bit");
}

#if defined(SGCL_ARCH_X86_64)
namespace {
    struct CellEncoding : detail::TrackedPtrBase {
        static uintptr_t stack_cell_at(uintptr_t address) {
            return _encode((detail::Pointer*)address, StackFlag);
        }
    };
}

// SPEC §8: the two highest bits of an address carry the storage class.
TEST_F(FatalDeathTest, CellAddressWithATagBit) {
    EXPECT_NE(CellEncoding::stack_cell_at(0x1000), 0u);
    EXPECT_DEATH(CellEncoding::stack_cell_at(uintptr_t(1) << 62), "sgcl: fatal: .*two highest bits");
}
#endif

TEST_F(FatalDeathTest, TooManyManagedTypes) {
    EXPECT_DEATH({
        struct OneMore {
            int value;
        };
        detail::process_state().type_counter = config::MaxTypesNumber;
        make_tracked<OneMore>();
    }, "sgcl: fatal: more managed types");
}

// SPEC §5.7: every allocator SGCL uses, and every container size, ends in the diagnostic and never in an exception.
TEST_F(FatalDeathTest, OutOfMemory) {
    volatile size_t huge = SIZE_MAX / 4;
    [[maybe_unused]] void* volatile kept;  // an allocation nobody uses may be optimized away
    EXPECT_DEATH(kept = detail::checked_malloc(huge), "sgcl: fatal: out of memory");
    EXPECT_DEATH(kept = detail::checked_operator_new(huge), "sgcl: fatal: out of memory");
    EXPECT_DEATH(kept = detail::checked_operator_new(huge, std::align_val_t(config::PageSize)), "sgcl: fatal: out of memory");
    struct Failing {
        Failing() {
            throw std::bad_alloc();
        }
    };
    EXPECT_DEATH(detail::checked_new<Failing>(), "sgcl: fatal: out of memory");
    EXPECT_DEATH(detail::or_fatal([] { throw std::bad_alloc(); }), "sgcl: fatal: out of memory");
    EXPECT_DEATH(sgcl::vector<char>().reserve(huge), "sgcl: fatal: out of memory");
    EXPECT_DEATH(sgcl::vector<long>().reserve(huge), "sgcl: fatal: container size overflow");
}

namespace {
    // SPEC §4.10: every kind of caller that is waiting when the collector stops comes back.
    [[noreturn]] void terminate_with_waiters() {
        std::atomic<int> state = 0;
        HeldCollector held;
        std::thread snapshot([&] {
            ++state;
            state += std::get<0>(collector::get_live_objects()) ? 100 : 0;
        });
        while (state != 1) {
            std::this_thread::yield();
        }
        std::this_thread::sleep_for(200ms);
        // Behind the first snapshot.
        std::thread second([&] {
            state += std::get<0>(collector::get_live_objects()) ? 100 : 0;
        });
        std::thread waiter([&] {
            state += collector::force_collect(true) ? 100 : 0;
        });
        std::this_thread::sleep_for(200ms);
        std::thread stopper([] { collector::terminate(); });
        while (!detail::Collector::terminated()) {
            std::this_thread::yield();
        }
        std::this_thread::sleep_for(50ms);
        // Asked for and refused while the collector is still inside its last cycles.
        bool refused = !collector::force_collect(true);
        held.release();
        snapshot.join();
        second.join();
        waiter.join();
        stopper.join();
        std::_Exit(refused && state == 1 ? 0 : 3);
    }

    // Without a snapshot under way, one asked for during the last cycles is refused at once.
    [[noreturn]] void snapshot_while_terminating() {
        HeldCollector held;
        std::thread stopper([] { collector::terminate(); });
        while (!detail::Collector::terminated()) {
            std::this_thread::yield();
        }
        bool refused = !std::get<0>(collector::get_live_objects());
        held.release();
        stopper.join();
        std::_Exit(refused ? 0 : 3);
    }

    // Each one that is finalized drops the last reference to another, so every cycle has something to reclaim.
    template<int Milliseconds>
    struct Endless {
        void sgcl_finalize() noexcept {
            ++hooks;
            std::this_thread::sleep_for(std::chrono::milliseconds(Milliseconds));
            stock.pop_back();
        }

        inline static std::atomic<int> hooks = 0;
        inline static std::vector<std::unique_ptr<tracked_ptr<Endless>>> stock;
    };

    // The hooks that run from a terminate() on.
    template<int Milliseconds>
    int hooks_during_termination() {
        using Object = Endless<Milliseconds>;
        for (int i = 0; i < 100; ++i) {
            Object::stock.push_back(std::make_unique<tracked_ptr<Object>>(make_tracked<Object>()));
        }
        settle();
        Object::stock.pop_back();
        while (Object::hooks < 1) {
            collector::force_collect(false);
            std::this_thread::sleep_for(1ms);
        }
        int before = Object::hooks;
        collector::terminate();
        int during = Object::hooks - before;
        std::this_thread::sleep_for(50ms);
        return Object::hooks - before == during ? during : -1;
    }
}

TEST_F(FatalDeathTest, TerminateReleasesEveryWaiter) {
    EXPECT_EXIT(terminate_with_waiters(), ::testing::ExitedWithCode(0), "");
    EXPECT_EXIT(snapshot_while_terminating(), ::testing::ExitedWithCode(0), "");
}

// SPEC §4.10: garbage that keeps making garbage gets five cycles, or as many as start within a second.
TEST_F(FatalDeathTest, TerminateIsBoundedWhenHooksKeepAllocating) {
    EXPECT_EXIT({
        int hooks = hooks_during_termination<0>();
        // The cycle under way at the request may count too.
        std::_Exit(hooks == 5 || hooks == 6 ? 0 : 3);
    }, ::testing::ExitedWithCode(0), "");
    EXPECT_EXIT({
        int hooks = hooks_during_termination<600>();
        std::_Exit(hooks >= 1 && hooks <= 3 ? 0 : 3);
    }, ::testing::ExitedWithCode(0), "");
}

// SPEC §3.7: counting live objects never creates the collector.
TEST_F(FatalDeathTest, CountBeforeFirstUse) {
    EXPECT_EXIT({
        bool ok = !detail::Collector::created() && collector::get_live_object_count() == 0
            && !detail::Collector::created();
        std::_Exit(ok ? 0 : 3);
    }, ::testing::ExitedWithCode(0), "");
}

// terminate() racing with the first use: once both returned, no collector runs.
TEST_F(FatalDeathTest, TerminateDuringFirstUse) {
    for (int i = 0; i < 5; ++i) {
        EXPECT_EXIT({
            run_together(2, [](int t) {
                if (t) {
                    collector::terminate();
                } else {
                    tracked_ptr<Victim> v = make_tracked<Victim>();
                }
            });
            std::_Exit(collector::force_collect(true) ? 3 : 0);
        }, ::testing::ExitedWithCode(0), "");
    }
}
