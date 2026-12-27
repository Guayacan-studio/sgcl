//------------------------------------------------------------------------------
// SGCL: Smart Garbage Collection Library
// Copyright (c) 2022-2025 Sebastian Nibisz
// SPDX-License-Identifier: Apache-2.0
//------------------------------------------------------------------------------
#pragma once

#include "array_metadata.h"
#include "page.h"
#include "types.h"

#include <cstddef>
#include <type_traits>

namespace sgcl::detail {
    // The slot bytes of a page whatever the type's alignment.
    inline constexpr size_t PageDataSize = config::PageSize - MaxAlign;

    // Whether objects of T may hold a tracked_ptr: one always makes T non-trivially-default-constructible.
    template<class T>
    struct MayContainTracked {
#ifdef SGCL_ARCH_X86_64
        static constexpr size_t PointerSize = sizeof(RawPointer);
#else
        static constexpr size_t PointerSize = sizeof(RawPointer) * 2;
#endif
        using Type = std::remove_extent_t<T>;
        static constexpr auto value = std::is_same_v<Type, Pointer>
                                      || (!std::is_trivially_default_constructible_v<Type>
                                          && sizeof(Type) >= PointerSize
                                          && alignof(Type) >= alignof(RawPointer));
    };

    // `Function`, or null.
    template<bool Condition, auto Function>
    inline constexpr decltype(Function) FunctionIf = nullptr;
    template<auto Function>
    inline constexpr decltype(Function) FunctionIf<true, Function> = Function;

    template<class T>
    struct PageInfo {
        using Type = std::remove_cv_t<T>;
        static constexpr size_t ObjectSize = sizeof(std::remove_extent_t<Type>);
        // Word 0 of a page holds its header pointer; slots follow at the type's alignment.
        static constexpr size_t DataOffset = std::max(sizeof(uintptr_t), alignof(std::remove_extent_t<Type>));
        static constexpr size_t PageCapacity = config::PageSize - DataOffset;
        static constexpr size_t ObjectCount = std::max(size_t(1), PageCapacity / ObjectSize);
        static constexpr size_t StatesSize = (sizeof(std::atomic<State>) * ObjectCount + sizeof(uintptr_t) - 1) & ~(sizeof(uintptr_t) - 1);
        static constexpr size_t FlagsCount = (ObjectCount + Page::FlagBitCount - 1) / Page::FlagBitCount;
        static constexpr size_t FlagsSize = sizeof(Page::Flags) * FlagsCount;
        static constexpr size_t HeaderSize = sizeof(Page) + StatesSize + FlagsSize;
        static constexpr bool Pooled = ObjectSize <= PageCapacity;
        using Allocator = std::conditional_t<Pooled, ObjectPoolAllocator, ObjectAllocator<Type>>;

        static_assert(std::is_nothrow_destructible_v<std::remove_extent_t<Type>>,
                      "managed types must be nothrow-destructible (SPEC.md §3.4)");
        static_assert(alignof(std::remove_extent_t<Type>) <= MaxAlign,
                      "managed types are at most 16-byte aligned (SPEC.md §8)");

        // SPEC.md §4.7: a class declaring or inheriting `void SGCL_FINALIZE_HOOK() noexcept`.
        static constexpr bool HasFinalizeHook = std::is_class_v<Type> && requires(Type& t) { t.SGCL_FINALIZE_HOOK(); };

        // Leaked, like every per-type singleton: the collector reads them until the process exits, which may be
        // after static destruction. Function-local statics, so a construction during static initialization of
        // another translation unit finds them built.
        inline static Metadata& private_metadata() noexcept {
            // Constants, so an unoptimized build emits no function for them.
            static constexpr void (*destroy)(void*) noexcept = FunctionIf<!std::is_trivially_destructible_v<Type>, &_destroy>;
            static constexpr void (*finalize)(void*) noexcept = FunctionIf<HasFinalizeHook, &_finalize>;
            static auto metadata = checked_new<Metadata>(
                child_pointers(), destroy, finalize, &Allocator::free, ObjectSize,
                (unsigned)ObjectCount, std::is_base_of_v<ArrayBase, std::remove_extent_t<Type>>, DataOffset, HeaderSize);
            return *metadata;
        }

        inline static ArrayMetadata& array_metadata() noexcept {
            static auto metadata = checked_new<ArrayMetadata>(
                child_pointers(), ArrayBase::get_destroy_function<Type>(), ObjectSize,
                std::is_base_of_v<Tracked, std::remove_extent_t<Type>>);
            return *metadata;
        }

        inline static ChildPointers& child_pointers() noexcept {
            static auto cp = _make_child_pointers();
            return *cp;
        }

    private:
        static ChildPointers* _make_child_pointers() noexcept {
            if constexpr (std::is_same_v<Type, Pointer>) {
                return checked_new<ChildPointers>(ChildPointers::CellTag{});
            } else {
                return checked_new<ChildPointers>(!MayContainTracked<Type>::value, ObjectSize);
            }
        }

        static void _finalize(void* p) noexcept {
            if constexpr (HasFinalizeHook) {
                static_assert(noexcept(std::declval<Type&>().SGCL_FINALIZE_HOOK()),
                              "the finalize hook must be noexcept (SPEC.md §4.7)");
                ((Type*)p)->SGCL_FINALIZE_HOOK();
            }
        }

        static void _destroy(void* p) noexcept {
            std::destroy_at((Type*)p);
        }
    };
}
