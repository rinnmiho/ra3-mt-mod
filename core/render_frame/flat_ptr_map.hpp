#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

namespace corona::render {

// Cache-friendly, zero-per-op-allocation open-addressed flat hash map keyed by non-null pointer.
// Uses backward-shift deletion (zero tombstones -> no probe-length degradation under extreme
// Tower-Defense / script spawn-despawn churn) and single-memset clear().
template <typename Value>
class FlatPtrMap {
public:
    struct Slot {
        void* key = nullptr;
        Value val{};
    };

    FlatPtrMap() = default;

    void reserve(size_t expected_items) {
        size_t cap = 64u;
        const size_t min_cap = expected_items * 2u;
        while (cap < min_cap) cap <<= 1u;
        if (cap > slots_.size()) {
            rehash(cap);
        }
    }

    void clear() noexcept {
        if (!slots_.empty()) {
            std::memset(slots_.data(), 0, slots_.size() * sizeof(Slot));
        }
        size_ = 0u;
    }

    size_t size() const noexcept { return size_; }
    size_t capacity() const noexcept { return slots_.size(); }

    Value* find(void* key) noexcept {
        if (!key || size_ == 0u || slots_.empty()) return nullptr;
        const size_t mask = slots_.size() - 1u;
        size_t idx = hash_ptr(key) & mask;
        for (;;) {
            void* k = slots_[idx].key;
            if (k == key) return &slots_[idx].val;
            if (k == nullptr) return nullptr;
            idx = (idx + 1u) & mask;
        }
    }

    void upsert(void* key, const Value& val) {
        if (!key) return;
        if (slots_.empty() || (size_ + 1u) * 10u >= slots_.size() * 7u) {
            rehash(slots_.empty() ? 256u : (slots_.size() << 1u));
        }
        const size_t mask = slots_.size() - 1u;
        size_t idx = hash_ptr(key) & mask;
        for (;;) {
            void* k = slots_[idx].key;
            if (k == nullptr) {
                slots_[idx].key = key;
                slots_[idx].val = val;
                ++size_;
                return;
            }
            if (k == key) {
                slots_[idx].val = val;
                return;
            }
            idx = (idx + 1u) & mask;
        }
    }

    bool erase(void* key) noexcept {
        if (!key || size_ == 0u || slots_.empty()) return false;
        const size_t mask = slots_.size() - 1u;
        size_t idx = hash_ptr(key) & mask;
        for (;;) {
            void* k = slots_[idx].key;
            if (k == nullptr) return false;
            if (k == key) break;
            idx = (idx + 1u) & mask;
        }
        // Backward-shift deletion: zero tombstones, preserves probe invariants permanently!
        size_t hole = idx;
        size_t cur = (hole + 1u) & mask;
        for (;;) {
            void* ck = slots_[cur].key;
            if (ck == nullptr) break;
            const size_t ideal = hash_ptr(ck) & mask;
            const size_t dist_cur = (cur - ideal) & mask;
            const size_t dist_hole = (hole - ideal) & mask;
            if (dist_hole < dist_cur) {
                slots_[hole] = slots_[cur];
                hole = cur;
            }
            cur = (cur + 1u) & mask;
        }
        slots_[hole].key = nullptr;
        --size_;
        return true;
    }

private:
    static inline size_t hash_ptr(void* p) noexcept {
        // SplitMix-inspired pointer mix (handles 16B/32B/64B aligned EA heap pointers cleanly)
        uint32_t x = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(p));
        x ^= x >> 16u;
        x *= 0x7FEB352Du;
        x ^= x >> 15u;
        x *= 0x846CA68Bu;
        x ^= x >> 16u;
        return static_cast<size_t>(x);
    }

    void rehash(size_t new_cap) {
        std::vector<Slot> old = std::move(slots_);
        slots_.assign(new_cap, Slot{});
        const size_t mask = new_cap - 1u;
        for (const auto& s : old) {
            if (!s.key) continue;
            size_t idx = hash_ptr(s.key) & mask;
            while (slots_[idx].key != nullptr) {
                idx = (idx + 1u) & mask;
            }
            slots_[idx] = s;
        }
    }

    std::vector<Slot> slots_;
    size_t size_ = 0u;
};

} // namespace corona::render
