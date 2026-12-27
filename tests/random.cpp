//------------------------------------------------------------------------------
// SGCL: Smart Garbage Collection Library
// Copyright (c) 2022-2025 Sebastian Nibisz
// SPDX-License-Identifier: Apache-2.0
//------------------------------------------------------------------------------
#include "types.h"

#include <algorithm>
#include <array>
#include <map>
#include <mutex>
#include <numeric>
#include <optional>
#include <random>
#include <string>

// Random programs, each checked against a model that does not use SGCL. SGCL_TEST_ROUNDS multiplies the work and
// SGCL_TEST_SEED moves it to other programs; a failure prints its seed.

namespace {
    long from_environment(const char* name, long otherwise) {
        const char* text = std::getenv(name);
        return text ? std::atol(text) : otherwise;
    }

    const long rounds = from_environment("SGCL_TEST_ROUNDS", 1);
    const long first_seed = from_environment("SGCL_TEST_SEED", 1);

    using Random = std::mt19937_64;

    size_t below(Random& random, size_t n) {
        return size_t(random() % n);
    }

    // What became of each node, by id; written by the finalizer and the destructor.
    struct Fate {
        std::atomic<int> finalized = 0;
        std::atomic<int> destroyed = 0;
    };

    constexpr size_t Degree = 4;
    constexpr uint64_t Alive = 0x416c697665212121;

    // Reaches others through a member, a member that comes and goes, and a vector. `Extra` puts nodes of several sizes on
    // different pages.
    struct Node {
        Node(Fate& f, size_t i)
        : fate(f)
        , id(i) {
        }

        virtual ~Node() {
            if (canary != Alive || fate.finalized != 1 || first || (late && *late)) {
                ++broken;
            }
            canary = 0;
            ++fate.destroyed;
        }

        void sgcl_finalize() noexcept {
            ++fate.finalized;
            // Whatever a hook can reach is intact, garbage or not.
            for (size_t i = 0; i < 2 + more.size(); ++i) {
                auto& next = link(i);
                if (next && (next->canary != Alive || next->fate.destroyed != 0)) {
                    ++broken;
                }
            }
        }

        tracked_ptr<Node>& link(size_t i) noexcept {
            if (i == 1 && !late) {
                late.emplace();
            }
            return i == 0 ? first : i == 1 ? *late : more[i - 2];
        }

        Fate& fate;
        const size_t id;
        uint64_t canary = Alive;
        tracked_ptr<Node> first;
        std::optional<tracked_ptr<Node>> late;
        sgcl::vector<tracked_ptr<Node>> more;
        inline static std::atomic<int> broken = 0;
    };

    template<size_t Extra>
    struct SizedNode : Node {
        SizedNode(Fate& f, size_t i)
        : Node(f, i) {
            more.resize(Degree - 2);
        }

        char padding[Extra] = {};
    };

    tracked_ptr<Node> make_node(Random& random, Fate& fate, size_t id) {
        switch (below(random, 4)) {
        case 0: return make_tracked<SizedNode<8>>(fate, id);
        case 1: return make_tracked<SizedNode<200>>(fate, id);
        case 2: return make_tracked<SizedNode<3000>>(fate, id);
        default: return make_tracked<SizedNode<40000>>(fate, id);
        }
    }

    // A graph of nodes, and the same graph as plain numbers: which one each root and each link refers to.
    class Graph {
    public:
        static constexpr size_t None = ~size_t(0);
        static constexpr size_t Roots = 12;

        Graph(Random& r, size_t capacity)
        : _random(r)
        , _fates(std::make_unique<Fate[]>(capacity))
        , _capacity(capacity) {
            _managed.resize(Roots / 3);
            for (size_t i = 0; i < Roots / 3; ++i) {
                _external.push_back(std::make_unique<tracked_ptr<Node>>());
            }
            _root_ids.fill(None);
        }

        bool full() const {
            return _links.size() == _capacity;
        }

        // One random change of the graph.
        void step() {
            auto action = below(_random, 10);
            auto r = below(_random, Roots);
            if (action < 4) {
                auto id = _links.size();
                root(r) = make_node(_random, _fates[id], id);
                _links.emplace_back().fill(None);
                _root_ids[r] = id;
            } else if (action < 7) {
                auto [from, from_id] = walk();
                auto [to, to_id] = walk();
                if (from) {
                    auto l = below(_random, Degree);
                    from->link(l) = to;
                    if (l == 1 && !to) {
                        from->late.reset();
                    }
                    _links[from_id][l] = to_id;
                }
            } else if (action == 7) {
                auto [node, id] = walk();
                root(r) = std::move(node);
                _root_ids[r] = id;
            } else if (action == 8) {
                root(r).reset();
                _root_ids[r] = None;
            } else {
                auto other = below(_random, Roots);
                root(r).swap(root(other));
                std::swap(_root_ids[r], _root_ids[other]);
            }
        }

        // Everything the model reaches is there and has the links it should have; returns which nodes those are.
        std::vector<bool> check_reachable() {
            std::vector<bool> seen(_links.size());
            std::vector<tracked_ptr<Node>> pending;
            auto visit = [&](const tracked_ptr<Node>& node, size_t id) {
                ASSERT_EQ(node ? node->id : None, id);
                if (id != None && !seen[id]) {
                    ASSERT_EQ(node->canary, Alive);
                    ASSERT_EQ(_fates[id].destroyed, 0);
                    ASSERT_EQ(_fates[id].finalized, 0);
                    seen[id] = true;
                    pending.push_back(node);
                }
            };
            for (size_t r = 0; r < Roots; ++r) {
                visit(root(r), _root_ids[r]);
            }
            while (!pending.empty() && !::testing::Test::HasFatalFailure()) {
                auto node = pending.back();
                pending.pop_back();
                for (size_t l = 0; l < Degree; ++l) {
                    visit(node->link(l), _links[node->id][l]);
                }
            }
            return seen;
        }

        // After a full collection exactly the unreachable nodes are gone, each finalized and destroyed once.
        void check_collected(const std::vector<bool>& reachable) {
            for (size_t id = 0; id < _links.size(); ++id) {
                ASSERT_EQ(_fates[id].finalized, reachable[id] ? 0 : 1) << "node " << id << " of " << _links.size();
                ASSERT_EQ(_fates[id].destroyed, reachable[id] ? 0 : 1) << "node " << id << " of " << _links.size();
            }
        }

        void drop() {
            for (size_t r = 0; r < Roots; ++r) {
                root(r).reset();
            }
            _root_ids.fill(None);
        }

    private:
        // A third of the roots on the stack (the Graph is a local), a third in the heap, a third in managed storage.
        tracked_ptr<Node>& root(size_t r) {
            return r % 3 == 0 ? _stack[r / 3] : r % 3 == 1 ? *_external[r / 3] : _managed[r / 3];
        }

        // A random node some steps away from a random root, in both worlds.
        std::pair<tracked_ptr<Node>, size_t> walk() {
            auto r = below(_random, Roots);
            std::pair<tracked_ptr<Node>, size_t> at(root(r), _root_ids[r]);
            for (auto steps = below(_random, 6); steps && at.first; --steps) {
                auto l = below(_random, Degree);
                if (_links[at.second][l] == None) {
                    break;
                }
                at.second = _links[at.second][l];
                at.first = tracked_ptr<Node>(at.first->link(l));
            }
            return at;
        }

        Random& _random;
        std::unique_ptr<Fate[]> _fates;
        size_t _capacity;
        tracked_ptr<Node> _stack[Roots / 3];
        std::vector<std::unique_ptr<tracked_ptr<Node>>> _external;
        sgcl::vector<tracked_ptr<Node>> _managed;
        std::array<size_t, Roots> _root_ids;
        std::vector<std::array<size_t, Degree>> _links;
    };
}

// Nothing changes during these collections, so what is alive afterwards has to be exactly what the model reaches.
TEST(Random_Tests, CollectsExactlyTheUnreachable) {
    for (long seed = first_seed; seed < first_seed + 6 * rounds; ++seed) {
        SCOPED_TRACE("SGCL_TEST_SEED=" + std::to_string(seed));
        Random random(seed);
        Graph graph(random, 2000);
        while (!graph.full()) {
            for (auto steps = 1 + below(random, 400); steps && !graph.full(); --steps) {
                graph.step();
            }
            auto reachable = graph.check_reachable();
            ASSERT_TRUE(collector::force_collect(true));
            graph.check_collected(reachable);
            graph.check_reachable();
            ASSERT_FALSE(HasFatalFailure());
        }
        graph.drop();
        ASSERT_TRUE(collector::force_collect(true));
        graph.check_collected(graph.check_reachable());
        ASSERT_EQ(Node::broken, 0);
    }
}

// The same programs on several threads while the collector never rests: every reachable node stays whole.
TEST(Random_Tests, ChangesDuringCollections) {
    std::atomic<bool> stop = false;
    std::thread driver([&] {
        while (!stop) {
            collector::force_collect(true);
        }
    });
    run_together(4, [](int thread) {
        for (long seed = first_seed; seed < first_seed + 2 * rounds; ++seed) {
            SCOPED_TRACE("SGCL_TEST_SEED=" + std::to_string(seed) + ", thread " + std::to_string(thread));
            Random random(seed * 100 + thread);
            Graph graph(random, 4000);
            for (size_t step = 0; !graph.full(); ++step) {
                graph.step();
                if (step % 500 == 0) {
                    graph.check_reachable();
                    ASSERT_FALSE(HasFatalFailure());
                }
            }
            auto reachable = graph.check_reachable();
            // Two waits: the collections of the driver do not stop the other threads' graphs from changing.
            ASSERT_TRUE(collector::force_collect(true));
            graph.check_collected(reachable);
            graph.drop();
            ASSERT_TRUE(collector::force_collect(true));
            graph.check_collected(graph.check_reachable());
        }
    });
    stop = true;
    driver.join();
    EXPECT_EQ(Node::broken, 0);
}

// While the collector traces a large heap, each thread moves the only reference to an object from a member that is not
// traced yet to a stack that already is, and back into another member. Only the write barrier tells the collector.
TEST(Random_Tests, OnlyReferenceMovesDuringTheTrace) {
    struct Holder {
        std::optional<tracked_ptr<Node>> only;
    };
    constexpr int Threads = 3;
    constexpr size_t Holders = 256;
    constexpr size_t InHand = 32;
    sgcl::vector<tracked_ptr<Node>> filler;
    Fate shared;
    for (int i = 0; i < 100000; ++i) {
        filler.push_back(make_tracked<Node>(shared, 0));
    }
    auto fates = std::make_unique<Fate[]>(Threads * Holders);
    auto below_fates = std::make_unique<Fate[]>(Threads * Holders);  // of what each of those objects refers to
    std::atomic<bool> stop = false;
    std::thread driver([&] {
        while (!stop) {
            collector::force_collect(true);
        }
    });
    std::atomic<int> lost = 0;
    run_together(Threads, [&](int thread) {
        Random random(first_seed * 10 + thread);
        sgcl::vector<tracked_ptr<Holder>> holders;
        for (size_t i = 0; i < Holders; ++i) {
            size_t id = thread * Holders + i;
            holders.push_back(make_tracked<Holder>());
            holders[i]->only = make_tracked<Node>(fates[id], id);
            (*holders[i]->only)->first = make_tracked<Node>(below_fates[id], id);
        }
        std::vector<size_t> order(Holders);
        std::iota(order.begin(), order.end(), size_t(0));
        auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(1500 * rounds);
        while (std::chrono::steady_clock::now() < until && !lost) {
            tracked_ptr<Node> hand[InHand];
            std::shuffle(order.begin(), order.end(), random);
            for (size_t i = 0; i < InHand; ++i) {
                hand[i] = std::move(*holders[order[i]]->only);
                holders[order[i]]->only.reset();
            }
            // Longer than the scan of the stacks, shorter than the trace.
            auto pause = std::chrono::steady_clock::now() + std::chrono::microseconds(below(random, 3000));
            while (std::chrono::steady_clock::now() < pause) {
            }
            for (size_t i = 0; i < InHand; ++i) {
                auto& below = hand[i]->first;
                lost += hand[i]->canary != Alive || hand[i]->fate.destroyed != 0 || hand[i]->fate.finalized != 0
                    || !below || below->canary != Alive || below->fate.finalized != 0;
                holders[order[InHand - 1 - i]]->only = std::move(hand[i]);
            }
        }
    });
    stop = true;
    driver.join();
    EXPECT_EQ(lost, 0);
    filler.clear();
    ASSERT_TRUE(collector::force_collect(true));
    for (size_t id = 0; id < Threads * Holders; ++id) {
        ASSERT_EQ(fates[id].destroyed, 1) << id;
        ASSERT_EQ(below_fates[id].destroyed, 1) << id;
    }
    Node::broken = 0;  // the filler shared a fate
}

namespace {
    template<int>
    struct Late {
        long id = 0;
        std::optional<tracked_ptr<Node>> member;
    };

    // The first object of its type to get the member, whose offset the collector may have read as absent just before.
    template<int Type>
    bool keeps_first_late_member(Fate& fate, Random& random) {
        tracked_ptr<Late<Type>> owner = make_tracked<Late<Type>>();
        auto pause = [&](long microseconds) {
            auto until = std::chrono::steady_clock::now() + std::chrono::microseconds(microseconds);
            while (std::chrono::steady_clock::now() < until) {
            }
        };
        pause(long(below(random, 2000)));
        owner->member = make_tracked<Node>(fate, 0);
        pause(long(below(random, 20000)));
        return (*owner->member)->canary == Alive && fate.finalized == 0;
    }

    template<int... Types>
    int count_kept(std::integer_sequence<int, Types...>, Fate* fates, Random& random) {
        return (0 + ... + int(keeps_first_late_member<Types>(fates[Types], random)));
    }
}

// SPEC §4.4: a type's layout grows while the collector runs.
TEST(Random_Tests, FirstLateMemberDuringCollections) {
    constexpr int Types = 100;
    auto fates = std::make_unique<Fate[]>(Types);
    std::atomic<bool> stop = false;
    std::thread driver([&] {
        while (!stop) {
            collector::force_collect(true);
        }
    });
    Random random(first_seed);
    EXPECT_EQ(count_kept(std::make_integer_sequence<int, Types>(), fates.get(), random), Types);
    stop = true;
    driver.join();
    ASSERT_TRUE(collector::force_collect(true));
    for (int type = 0; type < Types; ++type) {
        EXPECT_EQ(fates[type].destroyed, 1) << type;
    }
    EXPECT_EQ(Node::broken, 0);
}

// Threads hand nodes over to each other through shared slots. The only reference is on the move all the time, between
// stacks, the heap and managed memory, which is what a collector that misses a store loses.
TEST(Random_Tests, HandOverBetweenThreads) {
    struct Slot {
        std::mutex lock;
        std::unique_ptr<tracked_ptr<Node>> external = std::make_unique<tracked_ptr<Node>>();
    };
    constexpr size_t Slots = 16;
    const size_t count = 20000 * size_t(rounds);
    constexpr int Threads = 4;
    std::array<Slot, Slots> slots;
    auto fates = std::make_unique<Fate[]>(Threads * count);
    std::atomic<bool> stop = false;
    std::thread driver([&] {
        while (!stop) {
            collector::force_collect(true);
        }
    });
    std::atomic<size_t> received = 0;
    run_together(Threads, [&](int thread) {
        Random random(first_seed * 1000 + thread);
        for (size_t i = 0; i < count; ++i) {
            size_t id = thread * count + i;
            tracked_ptr<Node> node = make_tracked<SizedNode<8>>(fates[id], id);
            // The managed detour: the slot gets a node whose only reference was another node's member.
            tracked_ptr<Node> carrier = make_tracked<SizedNode<8>>(fates[id], id);
            fates[id].finalized = -1;  // two nodes share this fate
            carrier->link(below(random, Degree)) = std::move(node);
            auto& slot = slots[below(random, Slots)];
            tracked_ptr<Node> got;
            {
                std::lock_guard<std::mutex> guard(slot.lock);
                got = std::move(*slot.external);
                *slot.external = std::move(carrier);
            }
            if (got) {
                size_t found = 0;
                for (size_t l = 0; l < Degree; ++l) {
                    if (auto inner = std::move(got->link(l))) {
                        found += inner->canary == Alive && inner->id == got->id;
                    }
                }
                received += found == 1 && got->canary == Alive;
            }
        }
    });
    stop = true;
    driver.join();
    size_t left = 0;
    for (auto& slot : slots) {
        left += bool(*slot.external);
        slot.external.reset();
    }
    EXPECT_EQ(received + left, Threads * count);
    ASSERT_TRUE(collector::force_collect(true));
    for (size_t id = 0; id < Threads * count; ++id) {
        ASSERT_EQ(fates[id].destroyed, 2) << id;
    }
    Node::broken = 0;  // two nodes shared each fate
}

namespace {
    // A value with a managed part, so a container that loses, repeats or tears an element shows it.
    struct Value {
        Value(int v = 0)
        : number(v)
        , boxed(make_tracked<int>(v)) {
        }

        bool operator==(int v) const noexcept {
            return number == v && *boxed == v;
        }

        int number;
        tracked_ptr<int> boxed;
    };

    void expect_same(const sgcl::vector<Value>& actual, const std::vector<int>& expected) {
        ASSERT_EQ(actual.size(), expected.size());
        for (size_t i = 0; i < expected.size(); ++i) {
            ASSERT_TRUE(actual[i] == expected[i]) << i;
        }
    }
}

TEST(Random_Tests, VectorAgainstStdVector) {
    for (long seed = first_seed; seed < first_seed + 20 * rounds; ++seed) {
        SCOPED_TRACE("SGCL_TEST_SEED=" + std::to_string(seed));
        Random random(seed);
        sgcl::vector<Value> actual;
        std::vector<int> expected;
        for (int step = 0; step < 400; ++step) {
            int v = int(random() % 100000);
            size_t at = below(random, expected.size() + 1);
            size_t n = below(random, 12);
            switch (below(random, 12)) {
            case 0:
            case 1:
                actual.push_back(v);
                expected.push_back(v);
                break;
            case 2:
                actual.insert(actual.cbegin() + at, Value(v));
                expected.insert(expected.begin() + at, v);
                break;
            case 3:
                if (at < expected.size()) {
                    // The argument is an element of the vector itself.
                    int same = expected[at];
                    actual.insert(actual.cbegin() + at / 2, actual[at]);
                    expected.insert(expected.begin() + at / 2, same);
                }
                break;
            case 4: {
                std::vector<int> range(n);
                std::generate(range.begin(), range.end(), [&] { return int(random() % 1000); });
                actual.insert(actual.cbegin() + at, range.begin(), range.end());
                expected.insert(expected.begin() + at, range.begin(), range.end());
                break;
            }
            case 5:
                if (at < expected.size()) {
                    actual.erase(actual.cbegin() + at);
                    expected.erase(expected.begin() + at);
                }
                break;
            case 6:
                n = std::min(n, expected.size() - at);
                actual.erase(actual.cbegin() + at, actual.cbegin() + at + n);
                expected.erase(expected.begin() + at, expected.begin() + at + n);
                break;
            case 7:
                actual.resize(at + n, v);
                expected.resize(at + n, v);
                break;
            case 8:
                if (!expected.empty()) {
                    actual.pop_back();
                    expected.pop_back();
                }
                break;
            case 9: {
                sgcl::vector<Value> copy(actual);
                actual.reserve(at + n * 10);
                expect_same(copy, expected);
                actual = std::move(copy);
                break;
            }
            case 10: {
                // Part of the vector into itself.
                std::vector<int> part(expected.begin() + at / 2, expected.begin() + at);
                auto pos = below(random, expected.size() + 1);
                actual.insert(actual.cbegin() + pos, actual.cbegin() + at / 2, actual.cbegin() + at);
                expected.insert(expected.begin() + pos, part.begin(), part.end());
                break;
            }
            default:
                if (step % 5 == 0) {
                    collector::force_collect(step % 2 == 0);
                }
            }
            if (expected.size() > 600) {
                actual.clear();
                expected.clear();
            }
            expect_same(actual, expected);
            ASSERT_FALSE(HasFatalFailure()) << "step " << step;
        }
    }
}

TEST(Random_Tests, MapAgainstStdMap) {
    struct Hash {
        size_t operator()(const Value& v) const noexcept {
            return size_t(v.number / 3);  // some keys share a hash, and more of them a bucket
        }
    };
    struct Equal {
        bool operator()(const Value& a, const Value& b) const noexcept {
            return a.number == b.number;
        }
    };
    for (long seed = first_seed; seed < first_seed + 10 * rounds; ++seed) {
        SCOPED_TRACE("SGCL_TEST_SEED=" + std::to_string(seed));
        Random random(seed);
        sgcl::unordered_map<Value, Value, Hash, Equal> actual;
        std::map<int, int> expected;
        int range = 20 << below(random, 6);
        for (int step = 0; step < 3000; ++step) {
            int k = int(below(random, range));
            int v = int(random() % 100000);
            auto action = below(random, 100);
            if (action < 45) {
                auto [it, inserted] = actual.insert_or_assign(Value(k), Value(v));
                ASSERT_EQ(inserted, expected.insert_or_assign(k, v).second);
                ASSERT_TRUE(it->first == k && it->second == v);
            } else if (action < 80) {
                ASSERT_EQ(actual.erase(Value(k)), expected.erase(k));
            } else if (action < 97) {
                auto found = actual.find(Value(k));
                auto known = expected.find(k);
                ASSERT_EQ(found != actual.end(), known != expected.end());
                ASSERT_TRUE(known == expected.end() || found->second == known->second);
            } else if (action < 99) {
                collector::force_collect(false);
            } else if (step % 7 == 0) {
                actual.clear();
                expected.clear();
            }
            ASSERT_EQ(actual.size(), expected.size());
            if (step % 100 == 0) {
                std::map<int, int> listed;
                size_t visited = 0;
                for (auto& [key, value] : actual) {
                    ASSERT_TRUE(key == key.number && value == value.number);
                    listed[key.number] = value.number;
                    ++visited;
                }
                ASSERT_EQ(visited, expected.size());
                ASSERT_EQ(listed, expected);
            }
        }
    }
}
