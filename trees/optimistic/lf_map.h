// [optimistic] 잠그지 않고 find 할 수 있는 int32 → 포인터 맵 (자식 표지판, _seqs 책장).
// third_party/arctic/int32_map.h 를 바탕으로 고쳤다.
//   - 배열(Table)은 atomic 포인터로 가리킨다. 이사(rehash)하면 새 배열을 다 채운 뒤 바꿔 달고,
//     옛 배열은 버릴 목록으로 보낸다 → 옛 배열을 읽던 스레드도 안전하다.
//   - 칸의 키·값은 atomic. 넣을 때는 값 먼저 쓰고 키를 나중에 쓴다.
//   - 지운 칸(TOMBSTONE)은 다시 쓰지 않는다 (이사할 때 정리) → 한 칸의 키는 EMPTY → key → TOMBSTONE 으로만 바뀐다.
//   - 잠그지 않는 읽기는 find / contains 만. 쓰기(set, erase)는 주인 노드의 락을 쥔 채로만 (또는 한 스레드에서).
//   - 값은 포인터이고 소유하지 않는다 (지우는 것은 부르는 쪽 책임). 값으로 nullptr 은 넣지 않는다.
#pragma once

#include <atomic>
#include <cassert>
#include <climits>
#include <cstdint>
#include <stdexcept>
#include <type_traits>
#include <utility>
#include <vector>

#include "retire.h"

namespace optimistic {

template <class V>
class LFMap {
    static_assert(std::is_pointer_v<V>, "LFMap value must be a pointer");

public:
    LFMap() = default;
    LFMap(const LFMap&) = delete;
    LFMap& operator=(const LFMap&) = delete;
    ~LFMap() { delete tab_.load(); }

    // ---- 잠그지 않고 불러도 되는 것
    // 없으면 nullptr.
    V find(int32_t key) const {
        check_key_(key);
        Table* t = tab_.load();
        if (!t) return nullptr;
        uint32_t idx = mix_hash_(key) & (t->cap - 1);
        uint32_t step = 0;
        for (uint32_t probes = 0; probes < t->cap; ++probes) {
            int32_t k = t->keys[idx].load();
            if (k == key) return t->vals[idx].load();
            if (k == KEY_EMPTY) return nullptr;
            ++step;
            idx = (idx + step) & (t->cap - 1);
        }
        return nullptr;
    }

    bool contains(int32_t key) const { return find(key) != nullptr; }

    // ---- 주인 노드 락을 쥔 채로 (또는 한 스레드에서)
    uint32_t size() const noexcept { return size_.load(); }
    bool empty() const noexcept { return size() == 0; }

    // 있으면 값을 바꾸고, 없으면 넣는다.
    void set(int32_t key, V val) {
        check_key_(key);
        assert(val != nullptr);
        Table* t = tab_.load();
        if (!t) {
            t = new Table(MIN_CAPACITY);
            tab_.store(t);
        }
        uint32_t idx;
        if (probe_(t, key, idx)) {
            t->vals[idx].store(val);
            return;
        }
        uint32_t sz = size_.load();
        if (static_cast<uint64_t>(t->cap) * MAX_LOAD_PCT <
                static_cast<uint64_t>(sz + tombstones_ + 1) * 100) {
            uint32_t new_cap = t->cap;
            if (static_cast<uint64_t>(sz + 1) * 100 >
                    static_cast<uint64_t>(t->cap) * MAX_LOAD_PCT) {
                new_cap = t->cap * 2;
            }
            t = rehash_(new_cap);
            bool found = probe_(t, key, idx);
            assert(!found);
            (void)found;
        }
        assert(t->keys[idx].load() == KEY_EMPTY);
        t->vals[idx].store(val);  // 값 먼저
        t->keys[idx].store(key);  // 키 나중
        size_.store(sz + 1);
    }

    bool erase(int32_t key) {
        check_key_(key);
        Table* t = tab_.load();
        if (!t) return false;
        uint32_t idx;
        if (!probe_(t, key, idx)) return false;
        t->keys[idx].store(KEY_TOMBSTONE);
        uint32_t sz = size_.load() - 1;
        size_.store(sz);
        ++tombstones_;
        if (sz == 0) {
            tab_.store(nullptr);
            tombstones_ = 0;
            retire_list().add(t);
        } else if (static_cast<uint64_t>(sz) * 100 <
                   static_cast<uint64_t>(t->cap) * MIN_LOAD_PCT &&
                   t->cap / 2 >= MIN_CAPACITY) {
            rehash_(t->cap / 2);
        }
        return true;
    }

    // ---- 한 스레드에서만 (check, digest, remove, 메모리 계산)
    std::vector<std::pair<int32_t, V>> items() const {
        std::vector<std::pair<int32_t, V>> out;
        Table* t = tab_.load();
        if (!t) return out;
        for (uint32_t i = 0; i < t->cap; ++i) {
            int32_t k = t->keys[i].load();
            if (is_filled_(k)) out.push_back({k, t->vals[i].load()});
        }
        return out;
    }

    // 아무 항목 하나 (비어 있으면 안 됨).
    std::pair<int32_t, V> any() const {
        Table* t = tab_.load();
        assert(t);
        for (uint32_t i = 0; i < t->cap; ++i) {
            int32_t k = t->keys[i].load();
            if (is_filled_(k)) return {k, t->vals[i].load()};
        }
        assert(false && "any() on empty map");
        return {KEY_EMPTY, nullptr};
    }

    size_t memory_usage() const noexcept {
        Table* t = tab_.load();
        return sizeof(*this) +
               (t ? t->cap * (sizeof(std::atomic<int32_t>) + sizeof(std::atomic<V>)) : 0);
    }

private:
    static constexpr int32_t KEY_EMPTY = INT32_MIN;
    static constexpr int32_t KEY_TOMBSTONE = INT32_MIN + 1;
    static constexpr uint32_t MIN_LOAD_PCT = 25;
    static constexpr uint32_t MAX_LOAD_PCT = 75;
    static constexpr uint32_t MIN_CAPACITY = 2;

    struct Table {
        uint32_t cap;
        std::atomic<int32_t>* keys;
        std::atomic<V>* vals;
        explicit Table(uint32_t c)
            : cap(c), keys(new std::atomic<int32_t>[c]), vals(new std::atomic<V>[c]) {
            for (uint32_t i = 0; i < c; ++i) {
                keys[i].store(KEY_EMPTY);
                vals[i].store(nullptr);
            }
        }
        ~Table() {
            delete[] keys;
            delete[] vals;
        }
        Table(const Table&) = delete;
        Table& operator=(const Table&) = delete;
    };

    std::atomic<Table*> tab_{nullptr};
    std::atomic<uint32_t> size_{0};
    uint32_t tombstones_ = 0;  // 쓰는 쪽만 봄

    static void check_key_(int32_t key) {
        if (key == KEY_EMPTY || key == KEY_TOMBSTONE) {
            throw std::invalid_argument("invalid key");
        }
    }

    static bool is_filled_(int32_t k) noexcept {
        return k != KEY_EMPTY && k != KEY_TOMBSTONE;
    }

    static uint32_t mix_hash_(int32_t key) noexcept {
        uint32_t x = static_cast<uint32_t>(key);
        x ^= x >> 16;
        x *= 0x7feb352dU;
        x ^= x >> 15;
        x *= 0x846ca68bU;
        x ^= x >> 16;
        return x;
    }

    // 찾으면 true + 그 칸. 못 찾으면 false + 처음 만난 EMPTY 칸 (TOMBSTONE 은 건너뜀).
    static bool probe_(Table* t, int32_t key, uint32_t& idx_out) {
        uint32_t idx = mix_hash_(key) & (t->cap - 1);
        uint32_t step = 0;
        for (uint32_t probes = 0; probes < t->cap; ++probes) {
            int32_t k = t->keys[idx].load();
            if (k == key) {
                idx_out = idx;
                return true;
            }
            if (k == KEY_EMPTY) {
                idx_out = idx;
                return false;
            }
            ++step;
            idx = (idx + step) & (t->cap - 1);
        }
        throw std::runtime_error("LFMap is full");
    }

    // 새 배열을 다 채운 뒤 바꿔 달고, 옛 배열은 버릴 목록으로.
    Table* rehash_(uint32_t new_cap) {
        assert((new_cap & (new_cap - 1)) == 0 && new_cap >= MIN_CAPACITY);
        Table* old = tab_.load();
        Table* fresh = new Table(new_cap);
        if (old) {
            for (uint32_t i = 0; i < old->cap; ++i) {
                int32_t k = old->keys[i].load();
                if (!is_filled_(k)) continue;
                uint32_t idx = mix_hash_(k) & (new_cap - 1);
                uint32_t step = 0;
                while (fresh->keys[idx].load() != KEY_EMPTY) {
                    ++step;
                    idx = (idx + step) & (new_cap - 1);
                }
                fresh->vals[idx].store(old->vals[i].load());
                fresh->keys[idx].store(k);
            }
        }
        tab_.store(fresh);
        tombstones_ = 0;
        retire_list().add(old);
        return fresh;
    }
};

}  // namespace optimistic
