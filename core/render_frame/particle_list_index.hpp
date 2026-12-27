#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <unordered_map>

namespace corona::render {

// Matches EASTL eastl::list<void*> node ABI (12 bytes on x86)
struct EastlListNode {
    EastlListNode* next;
    EastlListNode* prev;
    void* value;
};

// Pure-core exact-parity index for an intrusive doubly-linked list following the
// exact insertion/removal semantics of RA3 1.12 particle manager:
// - Insertion:
//   * key == 0 (primary == 0): append at tail (insert before sentinel).
//   * key > 0: scan for the first node `stop` with node_key < key (or sentinel).
//     Target node to insert immediately before is:
//       stop == sentinel       -> sentinel (tail)
//       stop == sentinel->next -> sentinel->next (head)
//       otherwise              -> stop->prev (exact EA non-first-hit predecessor quirk!)
//   * Uses a zero-heap-allocation 64-entry inline stop-node cache (key -> stop)
//     maintained in O(1) across BOTH insertions and removals, with local
//     neighborhood verification on every hit to guard against in-place key mutation.
// - Removal:
//   * O(1) hash lookup by object pointer with full doubly-linked integrity checks,
//     duplicate-value ambiguity guard, and zero reliance on manager live_count
//     (which wraps around 0 -> 0xFFFFFFFF during batch cleanup).
class ParticleListIndex {
public:
    static constexpr size_t kStopCacheCapacity = 64u;
    static constexpr uint32_t kMaxSafeWalkNodes = 1048576u;

    enum class RemoveLookupResult : uint8_t {
        kHit = 0,
        kNotFound = 1,
        kAmbiguousOrCorrupt = 2,
    };

    struct StopEntry {
        uint64_t key = 0u;
        EastlListNode* stop = nullptr;
    };

    ParticleListIndex() {
        node_map_.reserve(4096u);
    }

    void clear() noexcept {
        node_map_.clear();
        stop_count_ = 0u;
        stop_evict_cursor_ = 0u;
        tracked_count_ = 0u;
        ambiguous_count_ = 0u;
        tracked_head_ = nullptr;
        tracked_tail_ = nullptr;
    }

    void clear_stop_cache() noexcept {
        stop_count_ = 0u;
        stop_evict_cursor_ = 0u;
    }

    size_t size() const noexcept { return tracked_count_; }
    size_t stop_cache_size() const noexcept { return stop_count_; }
    uint64_t stop_cache_hits() const noexcept { return stop_hits_; }
    uint64_t stop_cache_misses() const noexcept { return stop_misses_; }
    uint64_t stop_cache_stale_drops() const noexcept { return stop_stale_drops_; }

    // Exact EA non-first-hit target rule:
    //   stop == sentinel       -> insert before sentinel (tail)
    //   stop == sentinel->next -> insert before sentinel->next (head)
    //   otherwise              -> insert before stop->prev
    static EastlListNode* compute_ea_insert_target(EastlListNode* sentinel,
                                                   EastlListNode* stop) noexcept {
        if (!sentinel || !stop) return sentinel;
        if (stop == sentinel) return sentinel;
        if (stop == sentinel->next) return stop;
        return stop->prev;
    }

    // Fast O(1) check that sentinel head/tail match our last known state (independent of M+0x80!).
    bool ends_match(const EastlListNode* sentinel) const noexcept {
        if (!sentinel) return false;
        if (tracked_count_ == 0u) {
            return sentinel->next == sentinel && sentinel->prev == sentinel;
        }
        return sentinel->next == tracked_head_ && sentinel->prev == tracked_tail_;
    }

    void sync_ends(EastlListNode* sentinel) noexcept {
        if (!sentinel) return;
        tracked_head_ = sentinel->next;
        tracked_tail_ = sentinel->prev;
    }

    // Find exact EA scan stop node `stop` (first node with node_key < key, or sentinel).
    // Returns nullptr only if list memory appears corrupted or exceeds kMaxSafeWalkNodes.
    template <typename KeyFn>
    EastlListNode* find_or_scan_stop(EastlListNode* sentinel, uint64_t key, KeyFn&& get_key) {
        if (!sentinel) return nullptr;
        if (key == 0u) {
            return sentinel;
        }
        for (size_t i = 0u; i < stop_count_; ++i) {
            if (stop_entries_[i].key != key) continue;
            EastlListNode* const cand = stop_entries_[i].stop;
            if (is_stop_locally_consistent(sentinel, cand, key, get_key)) {
                ++stop_hits_;
                return cand;
            }
            // Stale entry (e.g. an object's key changed in-place): evict and fall back to scan.
            drop_stop_entry(i);
            ++stop_stale_drops_;
            break;
        }
        ++stop_misses_;
        return linear_scan_stop(sentinel, key, get_key);
    }

    // Exact naive scan fallback (bounded by kMaxSafeWalkNodes).
    template <typename KeyFn>
    static EastlListNode* linear_scan_stop(EastlListNode* sentinel, uint64_t key, KeyFn&& get_key) {
        if (!sentinel) return nullptr;
        if (key == 0u) return sentinel;
        EastlListNode* cur = sentinel->next;
        uint32_t steps = 0u;
        while (cur != sentinel && steps < kMaxSafeWalkNodes) {
            if (!cur || !cur->next) return nullptr;
            if (get_key(cur->value) < key) break;
            cur = cur->next;
            ++steps;
        }
        if (steps >= kMaxSafeWalkNodes) return nullptr;
        return cur;
    }

    // Record a newly linked node that was inserted immediately before `target = node->next`,
    // with EA scan stop node `stop`.
    void on_inserted(EastlListNode* sentinel, EastlListNode* node, void* val,
                     uint64_t key, EastlListNode* stop) {
        if (!sentinel || !node) return;
        auto [it, inserted] = node_map_.try_emplace(val, node);
        if (!inserted) {
            // Duplicate val on list: mark ambiguous so removal falls back to head-first scan.
            if (it->second != nullptr) {
                it->second = nullptr;
                ++ambiguous_count_;
            }
        }
        ++tracked_count_;
        tracked_head_ = sentinel->next;
        tracked_tail_ = sentinel->prev;

        // Exact stop-node maintenance theorem:
        // The new node sits immediately before `target = node->next`, where `target` is either
        // `stop` or `stop->prev`. For any cached query key Q > key, its stop(Q) must lie at or
        // before `stop`, so `node` precedes stop(Q) iff stop(Q) == target or stop(Q) == stop.
        EastlListNode* const target = node->next;
        for (size_t i = 0u; i < stop_count_; ++i) {
            if (key < stop_entries_[i].key &&
                (stop_entries_[i].stop == target || stop_entries_[i].stop == stop)) {
                stop_entries_[i].stop = node;
            }
        }

        if (key != 0u && stop != nullptr) {
            cache_stop_entry(key, stop);
        }
    }

    // O(1) lookup for removal. Validates doubly-linked list integrity before returning kHit.
    RemoveLookupResult lookup_for_remove(void* val, EastlListNode* sentinel,
                                         EastlListNode*& out_node) const noexcept {
        out_node = nullptr;
        if (!sentinel) return RemoveLookupResult::kAmbiguousOrCorrupt;
        auto it = node_map_.find(val);
        if (it == node_map_.end()) {
            return RemoveLookupResult::kNotFound;
        }
        EastlListNode* const node = it->second;
        if (!node || node == sentinel) {
            return RemoveLookupResult::kAmbiguousOrCorrupt;
        }
        if (node->value != val || !node->prev || !node->next) {
            return RemoveLookupResult::kAmbiguousOrCorrupt;
        }
        if (node->prev->next != node || node->next->prev != node) {
            return RemoveLookupResult::kAmbiguousOrCorrupt;
        }
        out_node = node;
        return RemoveLookupResult::kHit;
    }

    // Update shadow index BEFORE unlinking `node` from the doubly-linked list (while node->next is valid).
    // Caller must call sync_ends(sentinel) right after unlinking `node`.
    template <typename KeyFn>
    void on_removing(void* val, EastlListNode* node, EastlListNode* sentinel, KeyFn&& get_key) {
        if (!node || !sentinel) return;
        node_map_.erase(val);
        if (tracked_count_ > 0u) {
            --tracked_count_;
        }

        // Exact O(1) stop-cache maintenance on removal:
        // If a cached entry pointed to `node`, every node strictly before `node` had key >= Q.
        // Therefore, if `nxt = node->next` is `sentinel` or has key(nxt) < Q, `nxt` is the exact
        // new stop(Q). Otherwise evict that single entry so it repopulates lazily on next insert.
        EastlListNode* const nxt = node->next;
        for (size_t i = 0u; i < stop_count_;) {
            if (stop_entries_[i].stop == node) {
                if (nxt == sentinel || get_key(nxt->value) < stop_entries_[i].key) {
                    stop_entries_[i].stop = nxt;
                    ++i;
                } else {
                    drop_stop_entry(i);
                }
            } else {
                ++i;
            }
        }
    }

    // Self-healing O(N) rebuild from an existing EA doubly-linked list.
    // Completely independent of M+0x80 (immune to batch-cleanup 0 -> 0xFFFFFFFF wrap-around)
    // and bounded by kMaxSafeWalkNodes (immune to integer overflow).
    bool rebuild_from_list(EastlListNode* sentinel) {
        clear();
        if (!sentinel || !sentinel->next || !sentinel->prev) return false;
        if (sentinel->next == sentinel) {
            if (sentinel->prev != sentinel) return false;
            tracked_head_ = sentinel;
            tracked_tail_ = sentinel;
            return true;
        }
        EastlListNode* cur = sentinel->next;
        uint32_t steps = 0u;
        while (cur != sentinel) {
            if (!cur || !cur->next || !cur->prev ||
                cur->next->prev != cur || cur->prev->next != cur ||
                steps >= kMaxSafeWalkNodes) {
                clear();
                return false;
            }
            auto [it, inserted] = node_map_.try_emplace(cur->value, cur);
            if (!inserted) {
                if (it->second != nullptr) {
                    it->second = nullptr;
                    ++ambiguous_count_;
                }
            }
            ++tracked_count_;
            cur = cur->next;
            ++steps;
        }
        tracked_head_ = sentinel->next;
        tracked_tail_ = sentinel->prev;
        return true;
    }

private:
    template <typename KeyFn>
    static bool is_stop_locally_consistent(const EastlListNode* sentinel,
                                           const EastlListNode* cand,
                                           uint64_t key,
                                           KeyFn&& get_key) noexcept {
        if (!cand || !sentinel) return false;
        if (cand == sentinel) {
            if (sentinel->next == sentinel) return true;
            const EastlListNode* const last = sentinel->prev;
            if (!last || last->next != sentinel) return false;
            return !(get_key(last->value) < key);
        }
        if (!cand->prev || !cand->next) return false;
        if (cand->prev->next != cand || cand->next->prev != cand) return false;
        if (!(get_key(cand->value) < key)) return false;
        if (cand != sentinel->next) {
            if (cand->prev == sentinel) return false;
            if (get_key(cand->prev->value) < key) return false;
        }
        return true;
    }

    void drop_stop_entry(size_t idx) noexcept {
        --stop_count_;
        if (idx != stop_count_) {
            stop_entries_[idx] = stop_entries_[stop_count_];
        }
        stop_entries_[stop_count_] = StopEntry{};
    }

    void cache_stop_entry(uint64_t key, EastlListNode* stop) noexcept {
        for (size_t i = 0u; i < stop_count_; ++i) {
            if (stop_entries_[i].key == key) {
                stop_entries_[i].stop = stop;
                return;
            }
        }
        if (stop_count_ < kStopCacheCapacity) {
            stop_entries_[stop_count_++] = StopEntry{key, stop};
        } else {
            const size_t slot = stop_evict_cursor_++ % kStopCacheCapacity;
            stop_entries_[slot] = StopEntry{key, stop};
        }
    }

    std::unordered_map<void*, EastlListNode*> node_map_;
    std::array<StopEntry, kStopCacheCapacity> stop_entries_{};
    size_t stop_count_ = 0u;
    size_t stop_evict_cursor_ = 0u;
    size_t tracked_count_ = 0u;
    size_t ambiguous_count_ = 0u;
    EastlListNode* tracked_head_ = nullptr;
    EastlListNode* tracked_tail_ = nullptr;
    uint64_t stop_hits_ = 0u;
    uint64_t stop_misses_ = 0u;
    uint64_t stop_stale_drops_ = 0u;
};

} // namespace corona::render
