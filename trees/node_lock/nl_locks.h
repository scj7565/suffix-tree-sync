// node_lock 담당: 노드 락 4종 (락 종류 비교 실험용)
//   MutexLock   : common/locks.h 의 Mutex (Windows SRWLOCK, Linux std::mutex) - OS 가 재워 줌
//   TasLock     : test-and-set. exchange 만 계속 시도 (캐시 라인을 계속 씀)
//   TtasLock    : test-and-test-and-set. 비었는지 읽기(load)로 보다가 비면 exchange
//   BackoffLock : TTAS + 지수 백오프. 실패할수록 쉬는 시간을 2배로 (상한 NL_BACKOFF_MAX)
// 모든 락은 lock / try_lock / unlock 만 쓴다. Linux(g++)에서도 빌드되도록 std::atomic 만 사용.
#pragma once

#include <atomic>
#include <cstdint>
#include <thread>

#include "../../common/locks.h"
#include "../../common/tree_iface.h"

#if defined(__x86_64__) || defined(_M_X64) || defined(__i386__)
#include <immintrin.h>
inline void nl_cpu_relax() { _mm_pause(); }
#elif defined(__aarch64__)
inline void nl_cpu_relax() { asm volatile("yield"); }
#else
inline void nl_cpu_relax() { std::this_thread::yield(); }
#endif

#ifndef NL_BACKOFF_MAX
#define NL_BACKOFF_MAX 1024   // 백오프 상한 (pause 횟수)
#endif

struct MutexLock {
    Mutex m;
    void lock() { m.lock(); }
    bool try_lock() { return m.try_lock(); }
    void unlock() { m.unlock(); }
};

struct TasLock {
    std::atomic<bool> f{false};
    void lock() {
        while (f.exchange(true, std::memory_order_acquire)) {
        }
    }
    bool try_lock() { return !f.exchange(true, std::memory_order_acquire); }
    void unlock() { f.store(false, std::memory_order_release); }
};

struct TtasLock {
    std::atomic<bool> f{false};
    void lock() {
        for (;;) {
            if (!f.exchange(true, std::memory_order_acquire)) return;
            while (f.load(std::memory_order_relaxed)) nl_cpu_relax();
        }
    }
    bool try_lock() {
        return !f.load(std::memory_order_relaxed) && !f.exchange(true, std::memory_order_acquire);
    }
    void unlock() { f.store(false, std::memory_order_release); }
};

struct BackoffLock {
    std::atomic<bool> f{false};
    void lock() {
        int delay = 1;
        for (;;) {
            if (!f.load(std::memory_order_relaxed) && !f.exchange(true, std::memory_order_acquire)) return;
            for (int i = 0; i < delay; i++) nl_cpu_relax();
            if (delay < NL_BACKOFF_MAX) delay *= 2;
        }
    }
    bool try_lock() {
        return !f.load(std::memory_order_relaxed) && !f.exchange(true, std::memory_order_acquire);
    }
    void unlock() { f.store(false, std::memory_order_release); }
};

// 락 잡기 + 기록.
//   한 토큰에 락을 수십 번 잡으므로 매번 시간을 재면 측정이 왜곡된다.
//   → 먼저 try_lock, 실패(=경합)했을 때만 LockWait 로 기다린 시간을 잰다.
//   extra0 = 락 잡은 횟수, extra1 = 그중 경합(바로 못 잡음) 횟수
template <class L>
inline void nl_acquire(L& l) {
    ThreadCounters& c = tctr();
    c.extra[0]++;
    if (l.try_lock()) return;
    c.extra[1]++;
    LockWait w;
    l.lock();
}
