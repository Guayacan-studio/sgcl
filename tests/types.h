//------------------------------------------------------------------------------
// SGCL: Smart Garbage Collection Library
// Copyright (c) 2022-2025 Sebastian Nibisz
// SPDX-License-Identifier: Apache-2.0
//------------------------------------------------------------------------------
#pragma once

#include "sgcl/sgcl.h"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <future>
#include <thread>
#include <vector>

using namespace sgcl;

#if defined(__has_feature)
#if __has_feature(address_sanitizer)
#define SGCL_TEST_ASAN 1
#endif
#endif
#if defined(__has_feature)
#if __has_feature(thread_sanitizer)
#define SGCL_TEST_TSAN 1
#endif
#endif
#if defined(__SANITIZE_ADDRESS__)
#define SGCL_TEST_ASAN 1
#endif
#if defined(SGCL_TEST_ASAN)
#include <sanitizer/asan_interface.h>
#endif

// Under ASan's detect_stack_use_after_return locals live on a fake stack, where tracked_ptrs are external roots.
inline bool on_fake_stack() {
#if defined(SGCL_TEST_ASAN)
    return __asan_get_current_fake_stack() != nullptr;
#else
    return false;
#endif
}

struct Bar {
    virtual ~Bar() = default;
    virtual int get_value() const { return 0; };
    virtual void set_value(int) {};
};

struct Baz : Bar {
    int value;

    Baz() {}

    Baz(int val)
    : value(val) {
    }

    ~Baz() {
        value = 0;
    }

    int get_value() const override {
        return value;
    }

    void set_value(int val) override {
        value = val;
    }
};

struct Faz {
    int value;

    virtual ~Faz() {
        value = 0;
    }

    void set_value(int val) {
        value = val;
    }
};

struct Far {
    int value;

    virtual ~Far() {
        value = 0;
    }

    void set_value(int val) {
        value = val;
    }
};

struct Foo : Far, Bar, Faz {
    int value;
    tracked_ptr<Baz> ptr;

    Foo() {
    }

    Foo(int val) {
        Foo::set_value(val);
    }

    ~Foo() {
        value = 0;
        ptr = nullptr;
    }

    int get_value() const override {
        return value;
    }

    void set_value(int val) override {
        value = val;
        ptr = make_tracked<Baz>(val);
        Far::set_value(val + 1);
        Faz::set_value(val + 2);
    }
};

// Counts live instances; destructors of discarded vector storage run on the collector thread.
struct Int {
    Int() noexcept
    : _value(0) {
        ++counter;
    }

    Int(int value) noexcept
    : _value(value) {
        ++counter;
    }

    Int(const Int& other) noexcept
    : _value(other._value) {
        ++counter;
    }

    ~Int() {
        --counter;
    }

    Int& operator=(const Int& other) noexcept {
        _value = other._value;
        return *this;
    }

    operator int() const noexcept {
        return _value;
    }

    bool operator==(int value) const noexcept {
        return _value == value;
    }

    static size_t live() noexcept {
        return counter.load();
    }

    inline static std::atomic<size_t> counter = 0;

private:
    int _value;
};

// A referent with its own live counter per Tag, so tests do not observe each other's garbage.
template<class Tag>
struct Probe {
    explicit Probe(int v = 0) noexcept
    : value(v) {
        ++constructed;
    }

    ~Probe() {
        ++destroyed;
    }

    static long alive() noexcept {
        return constructed.load() - destroyed.load();
    }

    int value;
    inline static std::atomic<long> constructed = 0;
    inline static std::atomic<long> destroyed = 0;
};

struct Boom {};

// Collects until `done()` holds, at most `cycles` forced collections; returns `done()`.
inline bool collect_until(const std::function<bool()>& done, int cycles = 20) {
    for (int i = 0; i < cycles && !done(); ++i) {
        collector::force_collect(true);
    }
    return done();
}

// Two full cycles: everything unreachable before the call and not kept by a finalizer is gone.
inline void settle() {
    collector::force_collect(true);
    collector::force_collect(true);
}

// Keeps the collector thread inside a finalize hook, so what happens meanwhile does not depend on when it runs.
class HeldCollector {
public:
    HeldCollector() {
        {
            tracked_ptr<Hook> hook = make_tracked<Hook>(this);
        }
        while (!_inside) {
            collector::force_collect(false);
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }

    HeldCollector(const HeldCollector&) = delete;
    HeldCollector& operator=(const HeldCollector&) = delete;

    ~HeldCollector() {
        release();
    }

    void release() {
        _released = true;
        while (!_left) {
            std::this_thread::yield();
        }
    }

private:
    struct Hook {
        explicit Hook(HeldCollector* o) noexcept
        : owner(o) {
        }

        void sgcl_finalize() noexcept {
            owner->_inside = true;
            while (!owner->_released) {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            owner->_left = true;
        }

        HeldCollector* owner;
    };

    std::atomic<bool> _inside = false;
    std::atomic<bool> _released = false;
    std::atomic<bool> _left = false;
};

// Runs `f(i)` on `count` threads that start together.
inline void run_together(int count, const std::function<void(int)>& f) {
    std::atomic<int> waiting = count;
    std::vector<std::thread> threads;
    for (int i = 0; i < count; ++i) {
        threads.emplace_back([&, i] {
            --waiting;
            while (waiting) {
                std::this_thread::yield();
            }
            f(i);
        });
    }
    for (auto& thread : threads) {
        thread.join();
    }
}

// Runs `f` on another thread; a timeout fails the test and ends the process instead of hanging it.
inline void run_with_timeout(std::function<void()> f, std::chrono::milliseconds timeout, const char* what) {
    std::promise<void> done;
    auto finished = done.get_future();
    std::thread worker([&] {
        f();
        done.set_value();
    });
    if (finished.wait_for(timeout) != std::future_status::ready) {
        ADD_FAILURE() << what << " did not finish within " << timeout.count() << " ms";
        std::fflush(stdout);
        std::_Exit(1);
    }
    worker.join();
}
