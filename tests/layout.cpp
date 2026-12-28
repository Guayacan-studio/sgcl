//------------------------------------------------------------------------------
// SGCL: Smart Garbage Collection Library
// Copyright (c) 2022-2025 Sebastian Nibisz
// SPDX-License-Identifier: Apache-2.0
//------------------------------------------------------------------------------
#include "types.h"

#include <array>
#include <cstdint>
#include <functional>
#include <optional>
#include <utility>
#include <variant>

// SPEC §3.4, §4.4: a recorded child offset may hold a cell in one object and foreign data in another.

namespace {
    struct FunctionTag;
    using Captured = Probe<FunctionTag>;
}

TEST(Layout_Tests, FunctionSmallBufferHoldsCellOrForeignData) {
    ASSERT_TRUE(collect_until([] { return Captured::alive() == 0; }));
    {
        sgcl::vector<std::function<std::intptr_t()>> fs;
        {
            tracked_ptr<Captured> x = make_tracked<Captured>(42);
            fs.push_back([x] { return std::intptr_t(x->value); });
        }
        for (std::intptr_t i = 0; i < 2000; ++i) {
            if (i % 100 == 0) {
                tracked_ptr<Captured> y = make_tracked<Captured>(int(i));
                fs.push_back([y] { return std::intptr_t(y->value); });
            } else {
                std::intptr_t a = 0x123456789 + i, b = 0x55555;
                fs.push_back([a, b] { return a + b; });
            }
        }
        for (int i = 0; i < 5; ++i) {
            collector::force_collect(true);
        }
        EXPECT_EQ(Captured::alive(), 21);
        EXPECT_EQ(fs[0](), 42);
        for (std::intptr_t i = 0; i < 2000; ++i) {
            ASSERT_EQ(fs[i + 1](), i % 100 == 0 ? i : 0x123456789 + i + 0x55555) << i;
        }
        // Dropping half the elements runs their destructors on this thread; the replaced storages die on the
        // collector thread.
        fs.resize(1000);
        EXPECT_TRUE(collect_until([] { return Captured::alive() == 11; }));
        EXPECT_EQ(fs[0](), 42);
        EXPECT_EQ(fs[999](), 0x123456789 + 998 + 0x55555);
    }
    EXPECT_TRUE(collect_until([] { return Captured::alive() == 0; }));
}

namespace {
    struct VariantTag;
    using Alternative = Probe<VariantTag>;

    struct VariantHolder {
        std::variant<tracked_ptr<Alternative>, std::pair<std::intptr_t, std::intptr_t>> v;

        explicit VariantHolder(tracked_ptr<Alternative> p)
        : v(std::move(p)) {
        }

        VariantHolder(std::intptr_t a, std::intptr_t b)
        : v(std::pair<std::intptr_t, std::intptr_t>(a, b)) {
        }
    };
}

TEST(Layout_Tests, VariantHoldsCellOrForeignData) {
    ASSERT_TRUE(collect_until([] { return Alternative::alive() == 0; }));
    {
        sgcl::vector<tracked_ptr<VariantHolder>> holders;
        holders.push_back(make_tracked<VariantHolder>(tracked_ptr<Alternative>(make_tracked<Alternative>(-1))));
        for (std::intptr_t i = 0; i < 2000; ++i) {
            if (i % 50 == 0) {
                holders.push_back(make_tracked<VariantHolder>(tracked_ptr<Alternative>(make_tracked<Alternative>(int(i)))));
            } else {
                holders.push_back(make_tracked<VariantHolder>(0x123456789 + i, 0x55555));
            }
        }
        // Switching alternatives after construction.
        holders[2]->v = tracked_ptr<Alternative>(make_tracked<Alternative>(-2));
        holders[1]->v = std::pair<std::intptr_t, std::intptr_t>(7, 8);
        for (int i = 0; i < 5; ++i) {
            collector::force_collect(true);
        }
        EXPECT_EQ(Alternative::alive(), 41);
        EXPECT_EQ(std::get<0>(holders[0]->v)->value, -1);
        EXPECT_EQ(std::get<1>(holders[1]->v), (std::pair<std::intptr_t, std::intptr_t>(7, 8)));
        EXPECT_EQ(std::get<0>(holders[2]->v)->value, -2);
        for (std::intptr_t i = 2; i < 2000; ++i) {
            auto& v = holders[i + 1]->v;
            if (i % 50 == 0) {
                ASSERT_EQ(std::get<0>(v)->value, i) << i;
            } else {
                ASSERT_EQ(std::get<1>(v), (std::pair<std::intptr_t, std::intptr_t>(0x123456789 + i, 0x55555))) << i;
            }
        }
        holders.resize(1000);
        EXPECT_TRUE(collect_until([] { return Alternative::alive() == 21; }));
        EXPECT_EQ(std::get<0>(holders[0]->v)->value, -1);
    }
    EXPECT_TRUE(collect_until([] { return Alternative::alive() == 0; }));
}

// A foreign word that happens to point into a live page is tolerated (conservative retention, never a crash).
TEST(Layout_Tests, ForeignWordPointingIntoAPage) {
    ASSERT_TRUE(collect_until([] { return Alternative::alive() == 0; }));
    {
        tracked_ptr<Alternative> target = make_tracked<Alternative>(5);
        sgcl::vector<tracked_ptr<VariantHolder>> holders;
        for (std::intptr_t i = 0; i < 100; ++i) {
            // Interior and exact addresses of a live object, the address just past it, its page's header word and last
            // byte, and a word no address can have.
            auto object = reinterpret_cast<std::intptr_t>(target.get());
            auto page = object & ~std::intptr_t(config::PageSize - 1);
            const std::intptr_t words[] = {object, object + 4, object + 8, page, page + std::intptr_t(config::PageSize) - 1,
                                           object | std::intptr_t(1) << 50};
            std::intptr_t address = words[i % 6];
            // Both words: which one lies where a tracked_ptr has its cell depends on the platform.
            holders.push_back(make_tracked<VariantHolder>(address, address));
        }
        for (int i = 0; i < 3; ++i) {
            collector::force_collect(true);
        }
        EXPECT_EQ(target->value, 5);
        for (std::intptr_t i = 0; i < 100; ++i) {
            auto [first, second] = std::get<1>(holders[i]->v);
            ASSERT_EQ(first, second);
            ASSERT_NE(first, 0);
        }
        target.reset();
        for (int i = 0; i < 3; ++i) {
            collector::force_collect(true);
        }
    }
    EXPECT_TRUE(collect_until([] { return Alternative::alive() == 0; }));
}

namespace {
    struct RebuiltTag;
    using Rebuilt = Probe<RebuiltTag>;

    // Its first construction builds the member twice in the same place.
    struct TwiceBuilt {
        std::optional<tracked_ptr<Rebuilt>> member;

        explicit TwiceBuilt(const tracked_ptr<Rebuilt>& p) {
            member.emplace();
            member.reset();
            member.emplace(p);
        }
    };

    // Its first construction leaves other data where the member then goes.
    struct Overwritten {
        std::variant<std::pair<std::intptr_t, std::intptr_t>, tracked_ptr<Rebuilt>> member;

        explicit Overwritten(const tracked_ptr<Rebuilt>& p)
        : member(std::pair<std::intptr_t, std::intptr_t>(77, 78)) {
            member = p;
        }
    };
}

// SPEC §4.4: a member is a child whatever its constructor kept in its place before.
TEST(Layout_Tests, MemberBuiltAgainDuringDiscovery) {
    using Access = detail::TrackedPtrAccess;
    ASSERT_TRUE(collect_until([] { return Rebuilt::alive() == 0; }));
    {
        tracked_ptr<TwiceBuilt> twice[2];
        tracked_ptr<Overwritten> over[2];
        for (int i = 0; i < 2; ++i) {
            twice[i] = make_tracked<TwiceBuilt>(tracked_ptr<Rebuilt>(make_tracked<Rebuilt>(i)));
            over[i] = make_tracked<Overwritten>(tracked_ptr<Rebuilt>(make_tracked<Rebuilt>(10 + i)));
        }
        settle();
        EXPECT_EQ(Rebuilt::alive(), 4);
        for (int i = 0; i < 2; ++i) {
            EXPECT_TRUE(Access::child(*twice[i]->member));
            EXPECT_TRUE(Access::child(std::get<1>(over[i]->member)));
            EXPECT_EQ((*twice[i]->member)->value, i);
            EXPECT_EQ(std::get<1>(over[i]->member)->value, 10 + i);
        }
    }
    EXPECT_TRUE(collect_until([] { return Rebuilt::alive() == 0; }));
}

namespace {
    // Collects between two members of the construction that discovers the layout.
    struct CollectsWhileDiscovered {
        tracked_ptr<Rebuilt> first = make_tracked<Rebuilt>(1);
        bool collected = collector::force_collect(true);
        tracked_ptr<Rebuilt> second = make_tracked<Rebuilt>(2);
    };
}

// The collector has already read the layout when it gains a member.
TEST(Layout_Tests, CollectionDuringDiscovery) {
    ASSERT_TRUE(collect_until([] { return Rebuilt::alive() == 0; }));
    {
        tracked_ptr<CollectsWhileDiscovered> p = make_tracked<CollectsWhileDiscovered>();
        settle();
        EXPECT_TRUE(p->collected);
        EXPECT_EQ(Rebuilt::alive(), 2);
        EXPECT_EQ(p->first->value, 1);
        EXPECT_EQ(p->second->value, 2);
    }
    EXPECT_TRUE(collect_until([] { return Rebuilt::alive() == 0; }));
}

namespace {
    struct WrappedTag;

    // Its members share their place with something else, and get their tracked_ptr when it is needed.
    struct WrappedCycle : Probe<WrappedTag> {
        std::optional<tracked_ptr<WrappedCycle>> optional;
        std::variant<long, tracked_ptr<WrappedCycle>> variant;
        std::pair<char, std::optional<tracked_ptr<WrappedCycle>>> pair;
        // An element is larger than the header before the first one.
        sgcl::vector<std::pair<std::array<long, 5>, std::optional<tracked_ptr<WrappedCycle>>>> elements;
    };
}

// SPEC §4.3, §4.4: a cycle through such a member is collected like any other, on every standard library.
TEST(Layout_Tests, CyclesThroughMembersFilledLater) {
    using Access = detail::TrackedPtrAccess;
    for (int which = 0; which < 12; ++which) {
        tracked_ptr<WrappedCycle> p = make_tracked<WrappedCycle>();
        p->elements.resize(100);
        switch (which % 4) {
        case 0: p->optional = p; EXPECT_TRUE(Access::child(*p->optional)); break;
        case 1: p->variant = p; EXPECT_TRUE(Access::child(std::get<1>(p->variant))); break;
        case 2: p->pair.second = p; EXPECT_TRUE(Access::child(*p->pair.second)); break;
        default: p->elements[70].second = p; EXPECT_TRUE(Access::child(*p->elements[70].second));
        }
        settle();
        EXPECT_EQ(WrappedCycle::alive(), 1);
        p.reset();
        EXPECT_TRUE(collect_until([] { return WrappedCycle::alive() == 0; })) << which;
    }
}

// What only such a member refers to stays alive.
TEST(Layout_Tests, MembersFilledLaterAreTraced) {
    {
        tracked_ptr<WrappedCycle> p = make_tracked<WrappedCycle>();
        p->elements.resize(100);
        p->optional = tracked_ptr<WrappedCycle>(make_tracked<WrappedCycle>());
        p->variant = tracked_ptr<WrappedCycle>(make_tracked<WrappedCycle>());
        p->pair.second = tracked_ptr<WrappedCycle>(make_tracked<WrappedCycle>());
        for (int i = 0; i < 100; i += 9) {
            p->elements[i].second = tracked_ptr<WrappedCycle>(make_tracked<WrappedCycle>());
        }
        settle();
        EXPECT_EQ(WrappedCycle::alive(), 4 + 12);
        p->elements[9].second.reset();
        p->variant = 1L;
        settle();
        EXPECT_EQ(WrappedCycle::alive(), 4 + 10);
    }
    EXPECT_TRUE(collect_until([] { return WrappedCycle::alive() == 0; }));
}

// Where the collector would not find it, a tracked_ptr is a root of its own.
TEST(Layout_Tests, ManagedStorageThatIsNotTraced) {
    using Access = detail::TrackedPtrAccess;
    struct Buffer {
        alignas(16) char bytes[32];
    };
    ASSERT_TRUE(collect_until([] { return Rebuilt::alive() == 0; }));
    tracked_ptr<Buffer> buffer = make_tracked<Buffer>();
    auto inside = new(buffer->bytes) tracked_ptr<Rebuilt>(make_tracked<Rebuilt>(3));
    EXPECT_TRUE(Access::external(*inside));
    sgcl::vector<std::optional<tracked_ptr<Rebuilt>>> large;
    large.resize(10000);
    large.back() = tracked_ptr<Rebuilt>(make_tracked<Rebuilt>(4));
    EXPECT_TRUE(Access::external(*large.back()));
    settle();
    EXPECT_EQ(Rebuilt::alive(), 2);
    EXPECT_EQ((*inside)->value, 3);
    EXPECT_EQ((*large.back())->value, 4);
    std::destroy_at(inside);
    large.clear();
    EXPECT_TRUE(collect_until([] { return Rebuilt::alive() == 0; }));
}
