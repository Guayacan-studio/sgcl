//------------------------------------------------------------------------------
// SGCL: Smart Garbage Collection Library
// Copyright (c) 2022-2025 Sebastian Nibisz
// SPDX-License-Identifier: Apache-2.0
//------------------------------------------------------------------------------
// What SGCL's operations cost. `benchmarks --list` names them, and `benchmarks <name> [scale]` runs one, `scale` times
// as large, and prints the nanoseconds of one operation: the best of several samples, since everything else a machine
// does only adds to one. Uses nothing but the public surface (SPEC.md §3), because run.py builds this file against
// older versions too.
#include "sgcl/state_impl.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <memory>
#include <string>
#include <thread>
#include <vector>

using sgcl::collector;
using sgcl::make_tracked;
using sgcl::tracked_ptr;

namespace {
    using Clock = std::chrono::steady_clock;

    struct Leaf {
        long a = 1;
        long b = 2;
    };

    struct Node {
        explicit Node(long v = 0) noexcept
        : value(v) {
        }

        long value;
        tracked_ptr<Node> left;
        tracked_ptr<Node> right;
    };

    // The compiler has to assume that `value` is read.
    template<class T>
    void use(const T& value) {
        asm volatile("" : : "g"(&value) : "memory");
    }

    double seconds_of(const std::function<void()>& f) {
        auto start = Clock::now();
        f();
        return std::chrono::duration<double>(Clock::now() - start).count();
    }

    // The best nanoseconds per operation of a function that does `operations` of them.
    double best(long operations, const std::function<void()>& f, int samples = 7) {
        f();
        double seconds = 1e9;
        for (int i = 0; i < samples; ++i) {
            seconds = std::min(seconds, seconds_of(f));
        }
        return seconds * 1e9 / double(operations);
    }

    tracked_ptr<Node> make_tree(int depth) {
        tracked_ptr<Node> node = make_tracked<Node>(depth);
        if (depth) {
            node->left = make_tree(depth - 1);
            node->right = make_tree(depth - 1);
        }
        return node;
    }

    tracked_ptr<Node> make_list(long n) {
        tracked_ptr<Node> head;
        for (long i = 0; i < n; ++i) {
            tracked_ptr<Node> node = make_tracked<Node>(i);
            node->left = std::move(head);
            head = std::move(node);
        }
        return head;
    }

    // --- allocation, with the collector reclaiming at its own pace

    double allocate(long scale) {
        long n = 1000000 * scale;
        return best(n, [n] {
            for (long i = 0; i < n; ++i) {
                tracked_ptr<Leaf> p = make_tracked<Leaf>();
                use(p);
            }
        });
    }

    double allocate_tree(long scale) {
        long n = 20 * scale;
        return best(n * ((2 << 12) - 1), [n] {
            for (long i = 0; i < n; ++i) {
                use(make_tree(12));
            }
        });
    }

    double allocate_on_threads(long scale) {
        constexpr int Threads = 4;
        long n = 500000 * scale;
        return best(n * Threads, [n] {
            std::vector<std::thread> threads;
            for (int t = 0; t < Threads; ++t) {
                threads.emplace_back([n] {
                    for (long i = 0; i < n; ++i) {
                        tracked_ptr<Leaf> p = make_tracked<Leaf>();
                        use(p);
                    }
                });
            }
            for (auto& thread : threads) {
                thread.join();
            }
        });
    }

    double allocate_large(long scale) {
        long n = 3000 * scale;
        return best(n, [n] {
            for (long i = 0; i < n; ++i) {
                sgcl::vector<int> v;
                v.reserve(50000);
                use(v);
            }
        });
    }

    double start_thread(long scale) {
        long n = 200 * scale;
        return best(n, [n] {
            for (long i = 0; i < n; ++i) {
                std::thread([] {
                    tracked_ptr<Leaf> p = make_tracked<Leaf>();
                    use(p);
                }).join();
            }
        });
    }

    // --- pointers

    double copy_on_stack(long scale) {
        long n = 4000000 * scale;
        tracked_ptr<Leaf> from = make_tracked<Leaf>();
        return best(n, [&] {
            for (long i = 0; i < n; ++i) {
                tracked_ptr<Leaf> to(from);
                use(to);
            }
        });
    }

    double store_in_object(long scale) {
        long n = 4000000 * scale;
        tracked_ptr<Node> owner = make_tracked<Node>();
        tracked_ptr<Node> a = make_tracked<Node>();
        tracked_ptr<Node> b = make_tracked<Node>();
        return best(n, [&] {
            for (long i = 0; i < n; ++i) {
                owner->left = i & 1 ? a : b;
                use(owner->left);
            }
        });
    }

    double follow_list(long scale) {
        long n = 100000 * scale;
        auto head = make_list(n);
        return best(n * 20, [&] {
            for (int round = 0; round < 20; ++round) {
                long sum = 0;
                for (const Node* node = head.get(); node; node = node->left.get()) {
                    sum += node->value;
                }
                use(sum);
            }
        });
    }

    // --- containers

    double push_numbers(long scale) {
        long n = 2000000 * scale;
        return best(n, [n] {
            sgcl::vector<long> v;
            for (long i = 0; i < n; ++i) {
                v.push_back(i);
            }
            use(v);
        });
    }

    double push_pointers(long scale) {
        long n = 1000000 * scale;
        tracked_ptr<Leaf> p = make_tracked<Leaf>();
        return best(n, [&] {
            sgcl::vector<tracked_ptr<Leaf>> v;
            for (long i = 0; i < n; ++i) {
                v.push_back(p);
            }
            use(v);
        });
    }

    double map_insert(long scale) {
        long n = 100000 * scale;
        return best(n, [n] {
            sgcl::unordered_map<long, long> map;
            for (long i = 0; i < n; ++i) {
                map.insert_or_assign(i * 7919, i);
            }
            use(map);
        });
    }

    double map_find(long scale) {
        long n = 100000 * scale;
        sgcl::unordered_map<long, long> map;
        for (long i = 0; i < n; ++i) {
            map.insert_or_assign(i * 7919, i);
        }
        return best(n * 3, [&] {
            long sum = 0;
            for (int round = 0; round < 3; ++round) {
                for (long i = 0; i < n; ++i) {
                    sum += map.find(i * 7919)->second;
                }
            }
            use(sum);
        });
    }

    double map_drain(long scale) {
        long n = 100000 * scale;
        double seconds = 1e9;
        for (int sample = 0; sample < 5; ++sample) {
            sgcl::unordered_map<long, long> map;
            for (long i = 0; i < n; ++i) {
                map.insert_or_assign(i * 7919, i);
            }
            seconds = std::min(seconds, seconds_of([&] {
                while (!map.empty()) {
                    map.erase(map.begin()->first);
                }
            }));
        }
        return seconds * 1e9 / double(n);
    }

    // --- the collector: a forced collection is two full cycles

    double collect_nothing(long scale) {
        long n = 200 * scale;
        return best(n, [n] {
            for (long i = 0; i < n; ++i) {
                collector::force_collect(true);
            }
        });
    }

    double collect_live_objects(long scale) {
        long n = 400000 * scale;
        auto head = make_list(n);
        return best(n, [] { collector::force_collect(true); });
    }

    double collect_live_pointers(long scale) {
        long n = 1000000 * scale;
        tracked_ptr<Leaf> p = make_tracked<Leaf>();
        sgcl::vector<tracked_ptr<Leaf>> v;
        v.resize(n, p);
        return best(n, [] { collector::force_collect(true); });
    }

    // Elements that could hold references by their type, and hold none: a collection costs the same without them.
    double collect_live_strings(long scale) {
        sgcl::vector<std::string> v;
        v.resize(1000000 * scale);
        return best(1, [] { collector::force_collect(true); });
    }

    double collect_garbage(long scale) {
        long n = 400000 * scale;
        double seconds = 1e9;
        for (int sample = 0; sample < 5; ++sample) {
            make_list(n);
            seconds = std::min(seconds, seconds_of([] { collector::force_collect(true); }));
        }
        return seconds * 1e9 / double(n);
    }

    // The time that 999 of 1000 stores stay below while the collector traces a large heap.
    double store_while_collecting(long scale) {
        auto head = make_list(400000 * scale);
        std::atomic<bool> stop = false;
        std::thread driver([&] {
            while (!stop) {
                collector::force_collect(true);
            }
        });
        std::vector<double> times;
        tracked_ptr<Node> owner = make_tracked<Node>();
        for (int i = 0; i < 100000; ++i) {
            times.push_back(seconds_of([&] {
                for (int k = 0; k < 10; ++k) {
                    tracked_ptr<Node> node = make_tracked<Node>(k);
                    owner->left = node;
                }
            }));
        }
        stop = true;
        driver.join();
        auto at = times.begin() + long(times.size()) * 999 / 1000;
        std::nth_element(times.begin(), at, times.end());
        return *at * 1e9;
    }

    struct Benchmark {
        const char* name;
        double (*run)(long scale);
    };

    constexpr Benchmark benchmarks[] = {
        {"allocate", allocate},
        {"allocate_tree", allocate_tree},
        {"allocate_on_threads", allocate_on_threads},
        {"allocate_large", allocate_large},
        {"start_thread", start_thread},
        {"copy_on_stack", copy_on_stack},
        {"store_in_object", store_in_object},
        {"follow_list", follow_list},
        {"push_numbers", push_numbers},
        {"push_pointers", push_pointers},
        {"map_insert", map_insert},
        {"map_find", map_find},
        {"map_drain", map_drain},
        {"collect_nothing", collect_nothing},
        {"collect_live_objects", collect_live_objects},
        {"collect_live_pointers", collect_live_pointers},
        {"collect_live_strings", collect_live_strings},
        {"collect_garbage", collect_garbage},
        {"store_while_collecting", store_while_collecting},
    };
}

int main(int argc, char** argv) {
    if (argc < 2 || !std::strcmp(argv[1], "--list")) {
        for (auto& benchmark : benchmarks) {
            std::puts(benchmark.name);
        }
        return 0;
    }
    for (auto& benchmark : benchmarks) {
        if (!std::strcmp(argv[1], benchmark.name)) {
            std::printf("%.3f\n", benchmark.run(argc > 2 ? std::atol(argv[2]) : 1));
            std::fflush(stdout);
            collector::terminate();
            return 0;
        }
    }
    std::fprintf(stderr, "no benchmark is named %s\n", argv[1]);
    return 2;
}
