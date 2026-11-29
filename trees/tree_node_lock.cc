// --mode=node_lock* : 노드마다 락 (Fine-grained). 구현은 trees/node_lock/
//   node_lock          NC 규칙 + Mutex   (기본: active node 와 그 자식 두 칸, 2a 만 부모까지)
//   node_lock_pn       PN 규칙 + Mutex   (active node 의 부모와 active node 두 칸, README 설명 그대로)
//   node_lock_tas      NC 규칙 + TAS 스핀락
//   node_lock_ttas     NC 규칙 + TTAS 스핀락
//   node_lock_backoff  NC 규칙 + TTAS + 지수 백오프
// 추가 출력 (CSV): extra0 = 락 잡은 횟수, extra1 = 경합 횟수, extra2 = 2a 때문에 부모까지 다시 잡은 횟수
//                  retry  = 부모 재확인 실패 횟수
// 추측(speculate)은 락을 잡지 않는다 → read_with_update=false (phase/stale 에서만 병렬)
#include "../common/locks.h"
#include "../common/tree_iface.h"

#define NL_NS node_lock_mutex
#define NL_LOCK MutexLock
#include "node_lock/st_node_lock.h"
#undef NL_NS
#undef NL_LOCK

#define NL_NS node_lock_tas
#define NL_LOCK TasLock
#include "node_lock/st_node_lock.h"
#undef NL_NS
#undef NL_LOCK

#define NL_NS node_lock_ttas
#define NL_LOCK TtasLock
#include "node_lock/st_node_lock.h"
#undef NL_NS
#undef NL_LOCK

#define NL_NS node_lock_backoff
#define NL_LOCK BackoffLock
#include "node_lock/st_node_lock.h"
#undef NL_NS
#undef NL_LOCK

template <class Tree, bool PN>
class NodeLockTree : public ConcurrentTree {
    Tree t;
public:
    explicit NodeLockTree(int depth) : t(depth) {
        t.policy = PN ? Tree::Policy::PN : Tree::Policy::NC;
    }
    // {par_update, par_remove, par_read, read_with_update}
    TreeCaps caps() const override { return {true, false, true, false}; }
    void prepare_seq(int id, int max_len) override { t.prepare_seq(id, max_len); }
    void extend(int id, std::span<const int32_t> tok) override { t.extend(id, tok); }
    void remove(int id) override { t.remove(id); }   // 한 스레드에서만 불림 (par_remove=false)
    Draft speculate(std::span<const int32_t> ctx, const SpecParams& p) override {
        return t.speculate(ctx, p.max_spec_tokens, p.max_spec_factor, p.max_spec_offset,
                           p.min_token_prob, p.use_tree_spec);
    }
    void end_step() override { t.free_retired(); }  // 2a 에서 빠진 노드 실제 해제
    std::string check() override { return t.check_integrity(); }
    uint64_t digest() override { return t.content_digest(); }
};

using NodeLockMutexNC = NodeLockTree<node_lock_mutex::SuffixTree, false>;
using NodeLockMutexPN = NodeLockTree<node_lock_mutex::SuffixTree, true>;
using NodeLockTasNC = NodeLockTree<node_lock_tas::SuffixTree, false>;
using NodeLockTtasNC = NodeLockTree<node_lock_ttas::SuffixTree, false>;
using NodeLockBackoffNC = NodeLockTree<node_lock_backoff::SuffixTree, false>;

REGISTER_TREE("node_lock", "per-node lock: node+child (parent only for merge), Mutex", NodeLockMutexNC);
REGISTER_TREE("node_lock_pn", "per-node lock: parent+node always, Mutex", NodeLockMutexPN);
REGISTER_TREE("node_lock_tas", "per-node lock: node+child, TAS spinlock", NodeLockTasNC);
REGISTER_TREE("node_lock_ttas", "per-node lock: node+child, TTAS spinlock", NodeLockTtasNC);
REGISTER_TREE("node_lock_backoff", "per-node lock: node+child, TTAS + exp. backoff", NodeLockBackoffNC);
