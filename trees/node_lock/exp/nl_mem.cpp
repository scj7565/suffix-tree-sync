// node_lock 메모리 비용 측정 (트레이드오프: 노드마다 락을 넣은 대가)
// 같은 응답 n개를 원본 트리와 node_lock 트리(락 4종)에 넣고 노드 크기·트리 전체 메모리를 비교한다.
//
// 빌드 (저장소 루트에서)
//   Windows: g++ -O2 -std=c++20 -I. trees/node_lock/exp/nl_mem.cpp third_party/arctic/suffix_tree.cc trees/node_lock/st_node_lock_mutex.cc trees/node_lock/st_node_lock_tas.cc trees/node_lock/st_node_lock_ttas.cc trees/node_lock/st_node_lock_backoff.cc -o bin/nl_mem.exe
//   Linux  : 같은 명령에 -pthread 추가, 출력 bin/nl_mem
// 실행
//   bin\nl_mem data\tokens_code.bin 10000          (뒤 숫자 = 넣을 응답 수, 기본 10000)
#include <cstdio>
#include <cstring>
#include <fstream>
#include <span>
#include <vector>

#include "../../../common/tree_iface.h"

#define NL_NS node_lock_mutex
#define NL_LOCK MutexLock
#include "../st_node_lock.h"
#undef NL_NS
#undef NL_LOCK
#define NL_NS node_lock_tas
#define NL_LOCK TasLock
#include "../st_node_lock.h"
#undef NL_NS
#undef NL_LOCK

static std::vector<std::vector<int32_t>> load_resp(const char* path) {
    std::ifstream f(path, std::ios::binary);
    if (!f) { std::fprintf(stderr, "cannot open %s\n", path); std::exit(1); }
    char magic[4]; f.read(magic, 4);
    if (std::memcmp(magic, "KTOK", 4)) { std::fprintf(stderr, "bad magic\n"); std::exit(1); }
    int32_t n; f.read((char*)&n, 4);
    std::vector<std::vector<int32_t>> v(n);
    for (auto& r : v) {
        int32_t pl, rl; f.read((char*)&pl, 4); f.read((char*)&rl, 4);
        std::vector<int32_t> p(pl); r.resize(rl);
        f.read((char*)p.data(), 4 * pl); f.read((char*)r.data(), 4 * rl);
    }
    return v;
}

template <class T>
static size_t build(T& t, const std::vector<std::vector<int32_t>>& d, int n) {
    for (int k = 0; k < n; k++) t.extend(k, std::span<const int32_t>(d[k]));
    return t.estimate_memory();
}

int main(int argc, char** argv) {
    if (argc < 2) { std::fprintf(stderr, "usage: nl_mem tokens.bin [n_cached]\n"); return 1; }
    int n = argc > 2 ? std::atoi(argv[2]) : 10000;
    auto d = load_resp(argv[1]);
    if (n > (int)d.size()) n = (int)d.size();
    const int DEPTH = 24;   // tree_bench 기본값과 같게

    SuffixTree t0(DEPTH);
    size_t m0 = build(t0, d, n);
    node_lock_mutex::SuffixTree t1(DEPTH);
    size_t m1 = build(t1, d, n);
    node_lock_tas::SuffixTree t2(DEPTH);
    size_t m2 = build(t2, d, n);

    std::printf("n_cached=%d\n", n);
    std::printf("%-28s %10s %14s %10s\n", "tree", "sizeof(Node)", "tree bytes", "vs orig");
    std::printf("%-28s %10zu %14zu %9s\n", "original (serial)", sizeof(::Node), m0, "-");
    std::printf("%-28s %10zu %14zu %+8.1f%%\n", "node_lock / _pn (Mutex)", sizeof(node_lock_mutex::Node), m1,
                100.0 * ((double)m1 / m0 - 1));
    std::printf("%-28s %10zu %14zu %+8.1f%%\n", "tas / ttas / backoff (1B)", sizeof(node_lock_tas::Node), m2,
                100.0 * ((double)m2 / m0 - 1));
    return 0;
}
