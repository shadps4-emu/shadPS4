// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstddef>
#include <iterator>

namespace Core {

// Matches FreeBSD <sys/queue.h> STAILQ (singly-linked tail queue).
template <typename T>
struct StailqEntry {
    T* next{};
};

template <typename T, auto Link = &T::next>
class Stailq {
public:
    class Iterator {
    public:
        using iterator_category = std::forward_iterator_tag;
        using value_type = T;
        using difference_type = std::ptrdiff_t;
        using pointer = T*;
        using reference = T&;

        Iterator() = default;

        reference operator*() const {
            return *entry;
        }

        pointer operator->() const {
            return entry;
        }

        Iterator& operator++() {
            entry = entry->*Link;
            return *this;
        }

        Iterator operator++(int) {
            auto prev = *this;
            ++*this;
            return prev;
        }

        bool operator==(const Iterator&) const = default;

    private:
        explicit Iterator(T* entry_) : entry{entry_} {}

        T* entry{};
        friend class Stailq;
    };

    using iterator = Iterator;

    Stailq() = default;
    Stailq(const Stailq&) = delete;
    Stailq& operator=(const Stailq&) = delete;

    bool empty() const {
        return first == nullptr;
    }

    T* front() const {
        return first;
    }

    iterator begin() const {
        return iterator{first};
    }

    iterator end() const {
        return {};
    }

    T& push_back(T& entry) {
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

private:
    T* first{};
    T** last{&first};
};

// Matches FreeBSD <sys/queue.h> TAILQ (doubly-linked tail queue).
template <typename T>
struct TailqEntry {
    T* tqe_next{};
    T** tqe_prev{};
};

template <typename T, auto Next = &T::tqe_next, auto Prev = &T::tqe_prev>
class Tailq {
public:
    class Iterator {
    public:
        using iterator_category = std::forward_iterator_tag;
        using value_type = T;
        using difference_type = std::ptrdiff_t;
        using pointer = T*;
        using reference = T&;

        Iterator() = default;

        reference operator*() const {
            return *entry;
        }

        pointer operator->() const {
            return entry;
        }

        Iterator& operator++() {
            entry = entry->*Next;
            return *this;
        }

        Iterator operator++(int) {
            auto prev = *this;
            ++*this;
            return prev;
        }

        bool operator==(const Iterator&) const = default;

    private:
        explicit Iterator(T* entry_) : entry{entry_} {}

        T* entry{};
        friend class Tailq;
    };

    using iterator = Iterator;

    Tailq() = default;
    Tailq(const Tailq&) = delete;
    Tailq& operator=(const Tailq&) = delete;

    bool empty() const {
        return first == nullptr;
    }

    T* front() const {
        return first;
    }

    iterator begin() const {
        return iterator{first};
    }

    iterator end() const {
        return {};
    }

    // TAILQ_INSERT_TAIL
    T& push_back(T& entry) {
        entry.*Next = nullptr;
        entry.*Prev = last;
        *last = &entry;
        last = &(entry.*Next);
        return entry;
    }

    // TAILQ_INSERT_BEFORE
    T& insert_before(T& list_elm, T& entry) {
        entry.*Prev = list_elm.*Prev;
        entry.*Next = &list_elm;
        *(list_elm.*Prev) = &entry;
        list_elm.*Prev = &(entry.*Next);
        return entry;
    }

    // TAILQ_REMOVE
    void remove(T& entry) {
        T* next = entry.*Next;
        if (next != nullptr) {
            next->*Prev = entry.*Prev;
        } else {
            last = entry.*Prev;
        }
        *(entry.*Prev) = next;
        entry.*Next = nullptr;
        entry.*Prev = nullptr;
    }

    T* pop_front() {
        T* entry = first;
        if (entry != nullptr) {
            remove(*entry);
        }
        return entry;
    }

private:
    T* first{};
    T** last{&first};
};

// Matches FreeBSD <sys/queue.h> LIST (doubly-linked list).
template <typename T>
struct ListEntry {
    T* le_next{};
    T** le_prev{};
};

template <typename T, auto Next = &T::le_next, auto Prev = &T::le_prev>
class List {
public:
    class Iterator {
    public:
        using iterator_category = std::forward_iterator_tag;
        using value_type = T;
        using difference_type = std::ptrdiff_t;
        using pointer = T*;
        using reference = T&;

        Iterator() = default;

        reference operator*() const {
            return *entry;
        }

        pointer operator->() const {
            return entry;
        }

        Iterator& operator++() {
            entry = entry->*Next;
            return *this;
        }

        Iterator operator++(int) {
            auto prev = *this;
            ++*this;
            return prev;
        }

        bool operator==(const Iterator&) const = default;

    private:
        explicit Iterator(T* entry_) : entry{entry_} {}

        T* entry{};
        friend class List;
    };

    using iterator = Iterator;

    List() = default;
    List(const List&) = delete;
    List& operator=(const List&) = delete;

    bool empty() const {
        return first == nullptr;
    }

    T* front() const {
        return first;
    }

    iterator begin() const {
        return iterator{first};
    }

    iterator end() const {
        return {};
    }

    // LIST_INSERT_HEAD
    T& push_front(T& entry) {
        entry.*Next = first;
        if (first != nullptr) {
            first->*Prev = &(entry.*Next);
        }
        first = &entry;
        entry.*Prev = &first;
        return entry;
    }

    // LIST_REMOVE
    static void remove(T& entry) {
        T* next = entry.*Next;
        if (next != nullptr) {
            next->*Prev = entry.*Prev;
        }
        *(entry.*Prev) = next;
        entry.*Next = nullptr;
        entry.*Prev = nullptr;
    }

private:
    T* first{};
};

} // namespace Core
