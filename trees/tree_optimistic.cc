// --mode=optimistic : 노드마다 Mutex. 잠그지 않고 찾고 → 고칠 노드만 잠그고 → 루트부터 다시 따라가 검증 → 고치기.
// 지운 노드·이사한 배열은 버릴 목록에 모았다가 end_step() 에서 지운다. (결정 기록: docs/optimistic_decisions.md)
#include "../common/locks.h"
#include "../common/tree_iface.h"
#include "optimistic/st_optimistic.h"

class OptimisticTree : public ConcurrentTree {
    optimistic::SuffixTree t;
public:
    explicit OptimisticTree(int depth) : t(depth) {}
    // {par_update, par_remove, par_read, read_with_update}
    // [optimistic] && 밖(append 296–315, remove)까지 구현했으므로 모두 켠다.
    TreeCaps caps() const override { return {true, true, true, true}; }
    void prepare_seq(int /*id*/, int /*max_len*/) override {}   // 필요하면 st_optimistic 에 reserve 함수를 만들어 호출
    void extend(int id, std::span<const int32_t> tok) override { t.extend(id, tok); }
    void remove(int id) override { t.remove(id); }
    Draft speculate(std::span<const int32_t> ctx, const SpecParams& p) override {
        return t.speculate(ctx, p.max_spec_tokens, p.max_spec_factor, p.max_spec_offset,
                           p.min_token_prob, p.use_tree_spec);
    }
    void end_step() override { t.reclaim(); }                   // 버릴 목록 비우기 (동시에 도는 연산이 없을 때)
    std::string check() override { return t.check_integrity(); }
    uint64_t digest() override { return t.content_digest(); }   // --check 가 serial 과 비교
};
REGISTER_TREE("optimistic", "node Mutex + optimistic validation (re-walk from root)", OptimisticTree);
