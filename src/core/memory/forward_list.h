// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstddef>
#include <iterator>
#include "common/assert.h"

namespace Core {

template <typename T>
struct ForwardListNode {
    T* next{};
};

template <typename T, auto Link = &T::next>
class ForwardList {
public:
    template <bool IsConst>
    class IteratorImpl {
    public:
        using iterator_category = std::forward_iterator_tag;
        using value_type = std::conditional_t<IsConst, const T, T>;
        using difference_type = std::ptrdiff_t;
        using pointer = value_type*;
        using reference = value_type&;

        IteratorImpl() = default;

        template <bool OtherConst>
            requires(IsConst && !OtherConst)
        IteratorImpl(const IteratorImpl<OtherConst>& other) : entry{other.entry} {}

        reference operator*() const {
            return *entry;
        }

        pointer operator->() const {
            return entry;
        }

        IteratorImpl& operator++() {
            entry = entry->*Link;
            return *this;
        }

        IteratorImpl operator++(int) {
            auto prev = *this;
            ++*this;
            return prev;
        }

        bool operator==(const IteratorImpl&) const = default;

    private:
        explicit IteratorImpl(T* entry_) : entry{entry_} {}

        T* entry{};
        friend class ForwardList;
        template <bool>
        friend class IteratorImpl;
    };

    using iterator = IteratorImpl<false>;
    using const_iterator = IteratorImpl<true>;

    ForwardList() = default;
    ForwardList(const ForwardList&) = delete;
    ForwardList& operator=(const ForwardList&) = delete;

    [[nodiscard]] bool empty() const noexcept {
        return first == nullptr;
    }

    iterator begin() noexcept {
        return iterator{first};
    }

    iterator end() noexcept {
        return {};
    }

    const_iterator begin() const noexcept {
        return const_iterator{first};
    }

    const_iterator end() const noexcept {
        return {};
    }

    const_iterator cbegin() const noexcept {
        return const_iterator{first};
    }

    const_iterator cend() const noexcept {
        return {};
    }

    T& push_back(T& entry) {
        ASSERT(entry.*Link == nullptr);
        entry.*Link = nullptr;
        *last = &entry;
        last = &(entry.*Link);
        return entry;
    }

    T* unlink_after(T* previous) {
        auto* link = previous ? &(previous->*Link) : &first;
        auto* entry = *link;
        if (entry) {
            *link = entry->*Link;
            if (!*link) {
                last = link;
            }
            entry->*Link = nullptr;
        }
        return entry;
    }

    bool remove(T& target) {
        T* prev = nullptr;
        for (T* cur = first; cur != nullptr; cur = cur->*Link) {
            if (cur == &target) {
                unlink_after(prev);
                return true;
            }
            prev = cur;
        }
        return false;
    }

    void clear() noexcept {
        while (first != nullptr) {
            T* next = first->*Link;
            first->*Link = nullptr;
            first = next;
        }
        last = &first;
    }

private:
    T* first{};
    T** last{&first};
};

} // namespace Core
