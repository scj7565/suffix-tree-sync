// [optimistic] 버릴 목록: 다른 스레드가 아직 읽고 있을 수 있는 메모리를 바로 지우지 않고 모아 둔다.
// 동시에 도는 연산이 없을 때(end_step) reclaim() 으로 한꺼번에 지운다.
#pragma once

#include <mutex>
#include <utility>
#include <vector>

#include "../../common/locks.h"

namespace optimistic {

class RetireList {
public:
    // p 를 버릴 목록에 넣는다. 여러 스레드가 동시에 불러도 된다 (목록 전용 Mutex).
    template <class T>
    void add(T* p) {
        if (!p) return;
        std::lock_guard<Mutex> g(mu_);
        items_.push_back({p, [](void* q) { delete static_cast<T*>(q); }});
    }

    // 모아 둔 것을 모두 지운다. 동시에 도는 연산이 없을 때만 부른다.
    void reclaim() {
        std::vector<Item> items;
        {
            std::lock_guard<Mutex> g(mu_);
            items.swap(items_);
        }
        for (auto& it : items) it.del(it.p);
    }

    ~RetireList() { reclaim(); }

private:
    struct Item {
        void* p;
        void (*del)(void*);
    };
    Mutex mu_;
    std::vector<Item> items_;
};

// 프로세스 전체에서 하나 (표지판 배열·공책 배열·노드가 모두 여기로 간다).
inline RetireList& retire_list() {
    static RetireList r;
    return r;
}

}  // namespace optimistic
