//------------------------------------------------------------------------------
// SGCL: Smart Garbage Collection Library
// Copyright (c) 2022-2025 Sebastian Nibisz
// SPDX-License-Identifier: Apache-2.0
//------------------------------------------------------------------------------
#pragma once

#include "../config.h"
#include "types.h"

#include <atomic>
#include <bit>
#include <vector>

namespace sgcl::detail {
    // The child layout of one managed type (SPEC.md §4.4): one bit per pointer-sized word of the object, set when
    // a tracked_ptr was first constructed at that word of any object. Bits are only ever added.
    struct ChildPointers {
        static constexpr size_t WordsPerByte = 8;

        SGCL_API ChildPointers(bool may_contain_tracked, size_t object_size) noexcept;

        // The layout of an external-root cell: one child, at offset 0.
        struct CellTag {};
        SGCL_API explicit ChildPointers(CellTag) noexcept;

        ChildPointers(const ChildPointers&) = delete;
        ChildPointers& operator=(const ChildPointers&) = delete;

        // Records a tracked_ptr cell at `byte_offset`, before anything is stored in it.
        void add(size_t byte_offset) noexcept {
            const size_t word = byte_offset / sizeof(RawPointer);
            const uint8_t bit = uint8_t(1u << (word % WordsPerByte));
            auto& byte = map[word / WordsPerByte];
            if (!(byte.load(std::memory_order_relaxed) & bit)) [[unlikely]] {
                byte.fetch_or(bit, std::memory_order_relaxed);
            }
        }

        // Collector only: the recorded words, read once in each cycle. A bit added later in the cycle is not needed
        // by it: the barrier protects what is stored at the new word (SPEC.md §4.4).
        const std::vector<uint32_t>& words(uint64_t cycle) const {
            if (cycle != _words_cycle) {
                _words.clear();
                for (size_t index = 0; index < size; ++index) {
                    unsigned flags = map[index].load(std::memory_order_relaxed);
                    while (flags) {
                        _words.push_back(uint32_t(index * WordsPerByte + std::countr_zero(flags)));
                        flags &= flags - 1;
                    }
                }
                _words_cycle = cycle;
            }
            return _words;
        }

        // The bytes of the map; 0 for a type that can hold no tracked_ptr.
        const size_t size;
        std::atomic<uint8_t>* const map;

    private:
        mutable std::vector<uint32_t> _words;
        mutable uint64_t _words_cycle = 0;
    };
}
