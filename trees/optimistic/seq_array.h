// [optimistic] 공책: 응답 하나의 토큰들. 끝에만 붙인다 (std::vector<int32_t> 대신).
//   - 배열 위치는 atomic 포인터. 꽉 차면 새 배열에 옮겨 적은 뒤 바꿔 달고, 옛 배열은 버릴 목록으로.
//   - 칸도 atomic 이라 잠그지 않고 읽어도 된다.
//   - 읽을 때마다 배열 포인터를 새로 읽는다 (옛 배열 포인터를 오래 들고 있으면 새 토큰이 안 보이므로).
//   - 범위 밖을 읽으면 NO_TOKEN 을 돌려준다 (잠그지 않고 읽다 어긋난 값을 볼 수 있어서). 검증에서 걸러진다.
//   - push_back 은 한 응답에 한 스레드만 부른다고 가정한다.
#pragma once

#include <atomic>
#include <climits>
#include <cstdint>

#include "retire.h"

namespace optimistic {

constexpr int32_t NO_TOKEN = INT32_MIN;

class SeqArray {
public:
    SeqArray() = default;
    SeqArray(const SeqArray&) = delete;
    SeqArray& operator=(const SeqArray&) = delete;
    ~SeqArray() { delete buf_.load(); }

    int32_t size() const noexcept { return size_.load(); }

    int32_t at(int64_t i) const noexcept {
        Buf* b = buf_.load();
        if (!b || i < 0 || i >= static_cast<int64_t>(b->cap)) return NO_TOKEN;
        return b->d[i].load();
    }
    int32_t operator[](int64_t i) const noexcept { return at(i); }

    void push_back(int32_t tok) {
        Buf* b = buf_.load();
        int32_t n = size_.load();
        if (!b || n >= static_cast<int32_t>(b->cap)) {
            uint32_t cap = b ? b->cap * 2 : 16;
            Buf* nb = new Buf(cap);
            for (int32_t i = 0; i < n; ++i) nb->d[i].store(b->d[i].load());
            buf_.store(nb);
            retire_list().add(b);
            b = nb;
        }
        b->d[n].store(tok);
        size_.store(n + 1);
    }

    size_t capacity() const noexcept {
        Buf* b = buf_.load();
        return b ? b->cap : 0;
    }

private:
    struct Buf {
        uint32_t cap;
        std::atomic<int32_t>* d;
        explicit Buf(uint32_t c) : cap(c), d(new std::atomic<int32_t>[c]) {
            for (uint32_t i = 0; i < c; ++i) d[i].store(NO_TOKEN);
        }
        ~Buf() { delete[] d; }
        Buf(const Buf&) = delete;
        Buf& operator=(const Buf&) = delete;
    };
    std::atomic<Buf*> buf_{nullptr};
    std::atomic<int32_t> size_{0};
};

}  // namespace optimistic
