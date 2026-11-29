// Copyright 2025 Snowflake Inc.
// SPDX-License-Identifier: Apache-2.0
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
// http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

// 이 헤더는 NL_NS(namespace 이름), NL_LOCK(노드 락 타입)을 정의한 뒤 include 한다.
// 락 종류마다 다른 namespace 로 여러 번 include 하므로 #pragma once 를 쓰지 않는다.
#ifndef NL_NS
#error "define NL_NS and NL_LOCK before including st_node_lock.h"
#endif

#include <atomic>
#include <cassert>
#include <deque>
#include <memory>
#include <span>
#include <utility>
#include <vector>

#include "../../third_party/arctic/int32_map.h"
#include "../../third_party/arctic/suffix_tree.h"   // ::Draft (측정 틀과 같은 타입)
#include "../../common/tree_iface.h"               // MAX_THREADS, g_tid
#include "nl_locks.h"

namespace NL_NS {
using ::Draft;

struct Group;

struct Node {
    // Number of suffixes from the root that end at or pass through this node.
    int64_t count = 0;

    // Token referenced by this node. Node can refer to a sequence of tokens,
    // this is just the ID of the first token.
    int token = 0;

    // Number of tokens in this node.
    int length = 0;

    // Reference sequence ID and starting index for the tokens in this node.
    // Implements the path compression optimization to achieve O(N) memory.
    int ref_seq = 0;
    int ref_idx = -1;

    // This map tracks all the suffixes that end at this node. Maps seq_id to
    // the end index of that suffix (may be truncated due to tree depth). Used
    // to find a new ref_seq and ref_idx if the reference sequence is deleted.
    Int32Map<int> endpoints;

    // Pointer to parent node.
    // [node_lock] 다른 스레드가 락 없이 읽고(부모 재확인) 바꾸므로 atomic
    std::atomic<Node*> parent{nullptr};

    // [node_lock] 노드 락. 무엇을 지키는지는 st_node_lock.inc 맨 위 주석 참고
    NL_LOCK lk;

    // Children nodes, the key should always be the first token of the child.
    Int32Map<std::unique_ptr<Node>> children;

    // All the children of each node are kept in order of decreasing count in
    // a doubly linked list for efficient speculation. head_child points to the
    // first child (highest count) and tail_child points to the last child.
    Node* head_child = nullptr;
    Node* tail_child = nullptr;

    // Pointers to the next and previous siblings in the doubly linked list.
    Node* next_sibling = nullptr;
    Node* prev_sibling = nullptr;

    // To enable efficient reordering of the siblings list when counts change,
    // nodes with the same count are grouped together. Each node holds a shared
    // pointer to its group, and the groups also form a doubly linked list.
    std::shared_ptr<Group> group = nullptr;

    Node() = default;

    Node(int64_t count, int token, int length, int ref_seq, int ref_idx)
        : count(count),
          token(token),
          length(length),
          ref_seq(ref_seq),
          ref_idx(ref_idx) {}

    // Memory usage of this node.
    size_t memory_usage() const {
        size_t total = sizeof(*this);
        total += children.memory_usage();
        total += endpoints.memory_usage();
        return total;
    }
};

struct Group {
    // Pointer to the head node of this group. All nodes before the head node
    // have a strictly higher count, and all nodes after the head node have a
    // lower or equal count.
    Node* head = nullptr;

    // Pointers to the next and previous groups in the doubly linked list.
    Group* next = nullptr;
    Group* prev = nullptr;

    Group(Node* head) : head(head) {}
};


class SuffixTree {
public:
    // [node_lock] 락 잡는 규칙
    //   PN : active node N 마다 (N의 부모, N) 두 칸. 모든 경우 부모까지 잠금 (README 설명 그대로)
    //   NC : (N, N의 자식) 두 칸. 부모가 필요한 경우(2a: N 을 자식과 합쳐 부모에서 빼기)만 (부모, N, 자식)
    enum class Policy { PN, NC };
    Policy policy = Policy::NC;

    // [node_lock] 측정 전에 seq 자리와 vector 용량을 미리 만든다 (병렬 구간에서 rehash·재할당 방지)
    void prepare_seq(int seq_id, int max_len);
    // [node_lock] 지연 해제한 노드를 실제로 지운다 (end_step 에서, 한 스레드)
    void free_retired();
    ~SuffixTree();

    SuffixTree(int max_depth);

    int num_seqs() const {
        return static_cast<int>(_seqs.size());
    }

    // Append a new element to the sequence with id seq_id.
    void append(int seq_id, int token);

    // Append multiple new elements to the sequence with id seq_id.
    void extend(int seq_id, std::span<const int32_t> tokens);

    // Remove the sequence with id seq_id.
    void remove(int seq_id);

    // Given a context, speculate the next tokens using the suffix tree.
    Draft speculate(std::span<const int32_t> context,
                    int max_spec_tokens,
                    float max_spec_factor,
                    float max_spec_offset,
                    float min_token_prob,
                    bool use_tree_spec);

    // Check the integrity of the suffix tree, return empty string if ok,
    // otherwise return an error message.
    std::string check_integrity();

    // Estimate memory usage of the suffix tree, for debugging only. It
    // walks the entire tree so can be slow.
    size_t estimate_memory() const;

    // [suffix-tree-sync 추가] 트리 "내용"의 요약값 (--check 용, 한 스레드에서만 호출).
    // 루트에서 각 노드까지의 토큰열과 count 만 보고, 형제 순서·ref_seq 같은 표현 차이는 무시한다.
    // → 갱신 순서가 달라도 같은 토큰들을 넣었으면 같은 값이 나와야 한다.
    uint64_t content_digest();

private:

    // Maximum depth of the suffix tree.
    int _max_depth;

    // The root node of the suffix tree.
    std::unique_ptr<Node> _root;

    // Mapping from seq id to its sequence of tokens (vectors of int32_t).
    Int32Map<std::vector<int32_t>> _seqs;

    // For each sequence, a sliding window of active nodes. Maintains at most
    // _max_depth active nodes for each sequence. Queue is shifted when a new
    // token is added to the sequence. Each active node is in the queue for at
    // most _max_depth iterations before being removed.
    Int32Map<std::deque<Node*>> _active_nodes;

    std::pair<Node*, int> _match_context(std::span<const int32_t> context);

    Draft _speculate_path(Node* node, int idx, int max_spec_tokens,
                          float min_token_prob);

    Draft _speculate_tree(Node* node, int idx, int max_spec_tokens,
                          float min_token_prob);

    std::string _check_node_integrity(Node* node);

    // [node_lock]
    void _append_one(Node*& active_node, int seq_id, int token,
                     std::vector<int32_t>& seq, int32_t seq_len);
    // 2a 에서 트리에서 빠진 노드. 다른 스레드가 아직 그 포인터로 락을 잡으려 할 수 있으므로
    // 바로 delete 하지 않고 스텝 끝(end_step)에 지운다. 스레드별 칸이라 락이 필요 없다.
    std::vector<Node*> _retired[MAX_THREADS + 1];
    bool _prepared = false;
    std::atomic<int> _callers{0};
};

}  // namespace NL_NS
