//------------------------------------------------------------------------------
// SGCL: Smart Garbage Collection Library
// Copyright (c) 2022-2025 Sebastian Nibisz
// SPDX-License-Identifier: Apache-2.0
//------------------------------------------------------------------------------
#pragma once

#include <cstddef>

namespace sgcl::detail {
    struct Counter {
        Counter(size_t c, size_t s)
        : count(c)
        , size(s) {
        }
        Counter operator+(const Counter& c) const noexcept {
            return {count + c.count, size + c.size};
        }
        Counter operator*(size_t v) const noexcept {
            return {count * v, size * v};
        }
        bool operator>(const Counter& c) const noexcept {
            return count > c.count || size > c.size;
        }
        const size_t count;
        const size_t size;
    };
}
