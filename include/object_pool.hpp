#pragma once

#include <cstddef>
#include <memory>

namespace lob {

// Fixed-capacity pool with an intrusive LIFO free list threaded through T::next.
// The only allocation is in the constructor. Single-threaded.
template <class T>
class ObjectPool {
public:
    explicit ObjectPool(std::size_t capacity)
        : slots_(std::make_unique<T[]>(capacity)), capacity_(capacity) {
        // Value-initialisation above has already pre-faulted every page.
        for (std::size_t i = capacity; i-- > 0;) {
            slots_[i].next = free_;
            free_ = &slots_[i];
        }
    }

    ObjectPool(const ObjectPool&) = delete;
    ObjectPool& operator=(const ObjectPool&) = delete;

    // Returns nullptr when exhausted. The object is reset to T{}.
    [[nodiscard]] T* acquire() noexcept {
        T* obj = free_;
        if (obj == nullptr) return nullptr;
        free_ = obj->next;
        *obj = T{};
        ++in_use_;
        return obj;
    }

    // obj must come from this pool and must not be released twice.
    void release(T* obj) noexcept {
        obj->next = free_;
        free_ = obj;
        --in_use_;
    }

    [[nodiscard]] std::size_t in_use() const noexcept { return in_use_; }
    [[nodiscard]] std::size_t capacity() const noexcept { return capacity_; }

private:
    std::unique_ptr<T[]> slots_;
    T* free_{nullptr};
    std::size_t capacity_;
    std::size_t in_use_{0};
};

}  // namespace lob
