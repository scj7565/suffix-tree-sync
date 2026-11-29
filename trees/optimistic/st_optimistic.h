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
//
// [optimistic] 바뀐 점 (결정 기록: docs/optimistic_decisions.md)
//   - 잠그지 않고 읽는 칸(count, token, length, ref_seq, ref_idx, parent, 형제 줄 포인터)은 atomic
//   - children / _seqs 는 잠그지 않고 find 할 수 있는 LFMap, 공책은 SeqArray
//   - 노드마다 Mutex 하나

#pragma once

#include <atomic>
#include <cassert>
#include <cstdint>
#include <deque>
#include <memory>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "../../common/locks.h"
#include "../../third_party/arctic/int32_map.h"
#include "../../third_party/arctic/suffix_tree.h"   // ::Draft (측정 틀과 같은 타입)
#include "lf_map.h"
#include "retire.h"
#include "seq_array.h"

namespace optimistic {
using ::Draft;

struct Group;

// [optimistic] atomic 포인터를 보통 포인터처럼 쓰게 하는 포장 (도우미 함수 코드를 그대로 쓰려고).
template <class T>
struct APtr {
    std::atomic<T*> p{nullptr};
    APtr() = default;
    APtr(T* x) : p(x) {}
    APtr(const APtr&) = delete;
    APtr& operator=(T* x) {
        p.store(x);
        return *this;
    }
    APtr& operator=(const APtr& o) {
        p.store(o.p.load());
        return *this;
    }
    operator T*() const { return p.load(); }
    T* operator->() const { return p.load(); }
    T* get() const { return p.load(); }
};

struct Node {
    // Number of suffixes from the root that end at or pass through this node.
    std::atomic<int64_t> count{0};

    // Token referenced by this node. Node can refer to a sequence of tokens,
    // this is just the ID of the first token.
    std::atomic<int> token{0};

    // Number of tokens in this node.
    std::atomic<int> length{0};

    // Reference sequence ID and starting index for the tokens in this node.
    // Implements the path compression optimization to achieve O(N) memory.
    std::atomic<int> ref_seq{0};
    std::atomic<int> ref_idx{-1};

    // This map tracks all the suffixes that end at this node. Maps seq_id to
    // the end index of that suffix (may be truncated due to tree depth). Used
    // to find a new ref_seq and ref_idx if the reference sequence is deleted.
    // [optimistic] 이 노드의 락을 쥔 채로만 읽고 쓴다 (잠그지 않고 읽는 곳 없음).
    Int32Map<int> endpoints;

    // Pointer to parent node.
    APtr<Node> parent;

    // Children nodes, the key should always be the first token of the child.
    // [optimistic] 소유하지 않는다. 지우기는 _delete_subtree / 버릴 목록.
    LFMap<Node*> children;

    // All the children of each node are kept in order of decreasing count in
    // a doubly linked list for efficient speculation. head_child points to the
    // first child (highest count) and tail_child points to the last child.
    APtr<Node> head_child;
    APtr<Node> tail_child;

    // Pointers to the next and previous siblings in the doubly linked list.
    APtr<Node> next_sibling;
    APtr<Node> prev_sibling;

    // To enable efficient reordering of the siblings list when counts change,
    // nodes with the same count are grouped together. Each node holds a shared
    // pointer to its group, and the groups also form a doubly linked list.
    std::shared_ptr<Group> group = nullptr;

    // [optimistic] 노드 락. 잡는 순서는 위 → 아래.
    Mutex mtx;

    Node() = default;

    Node(int64_t count, int token, int length, int ref_seq, int ref_idx)
        : count(count),
          token(token),
          length(length),
          ref_seq(ref_seq),
          ref_idx(ref_idx) {}

    Node(const Node&) = delete;
    Node& operator=(const Node&) = delete;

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

// [optimistic] 초안 읽기에서 잠그지 않고 읽은 값 하나의 기록 (끝에 잠그고 그대로인지 확인).
struct ReadRec {
    enum : uint8_t { COUNT = 1, LENGTH = 2, HEAD = 4, NEXT = 8 };
    Node* node;
    int depth;  // 루트에서 몇 번째 노드인지 (루트 = 0). 잠그는 순서에 씀
    uint8_t what;
    int64_t count = 0;
    int length = 0;
    Node* head = nullptr;
    Node* next = nullptr;
};

// [optimistic] 잠그지 않고 문맥을 찾은 결과.
struct Match {
    Node* parent = nullptr;  // node 의 부모 (node 가 루트면 nullptr)
    Node* node = nullptr;    // 멈춘 노드 (찾았으면 도착 노드, 못 찾았으면 멈춘 자리)
    int idx = 0;             // node 안에서 몇 글자 맞췄는지
    int depth = 0;           // node 의 깊이 (루트 = 0)
    bool found = false;
};

class SuffixTree {
public:

    SuffixTree(int max_depth);
    ~SuffixTree();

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

    // [optimistic] 버릴 목록을 비운다. 동시에 도는 연산이 없을 때(end_step)만 부른다.
    void reclaim() { retire_list().reclaim(); }

private:

    // Maximum depth of the suffix tree.
    int _max_depth;

    // The root node of the suffix tree.
    std::unique_ptr<Node> _root;

    // Mapping from seq id to its sequence of tokens.
    // [optimistic] 잠그지 않고 find 하는 책장 + 끝에만 붙이는 공책. 공책은 이 맵이 소유 (지울 때 버릴 목록으로).
    LFMap<SeqArray*> _seqs;

    // For each sequence, a sliding window of active nodes. Maintains at most
    // _max_depth active nodes for each sequence. Queue is shifted when a new
    // token is added to the sequence. Each active node is in the queue for at
    // most _max_depth iterations before being removed.
    // [optimistic] 잠그지 않고 find 하는 LFMap 에 deque "포인터"를 넣는다.
    // 맵이 이사(rehash)해도 deque 자체는 움직이지 않아, 잡아 둔 참조(원본 304)가 깨지지 않는다.
    LFMap<std::deque<Node*>*> _active_nodes;

    // [optimistic] && 밖: _seqs·_active_nodes 에 넣기·지우기(원본 296–301, 589–590)는 이 락을 쥐고만.
    // 찾기(find)는 잠그지 않는다.
    Mutex _maps_mtx;

    // [optimistic] 한 스레드에서만 쓰는 곳(check 등)에서 공책을 꺼낸다. 없으면 빈 공책.
    const SeqArray& _seq(int seq_id) const {
        static const SeqArray empty;
        const SeqArray* s = _seqs.find(seq_id);
        return s ? *s : empty;
    }

    // [optimistic] 루트부터 seq[start .. start+len-1] 을 따라가 노드 끝에 딱 도착하면 그 노드, 아니면 nullptr.
    Node* _find_from_root(const SeqArray& seq, int start, int len);

    // [optimistic] 문맥 찾기: 잠그지 않고 찾기 / 잠그고 검증까지.
    Match _match_unlocked(std::span<const int32_t> context);
    Match _match_context(std::span<const int32_t> context);

    Draft _speculate_path(const Match& m, int max_spec_tokens,
                          float min_token_prob, std::vector<ReadRec>& rec);

    Draft _speculate_tree(const Match& m, int max_spec_tokens,
                          float min_token_prob, std::vector<ReadRec>& rec);

    // [optimistic] 초안 읽기 검증: 기록한 노드를 (깊이, 주소) 순서로 모두 잠그고 그대로인지 확인.
    bool _validate_draft(std::span<const int32_t> context, const Match& m,
                         const std::vector<ReadRec>& rec);

    // [optimistic] node 와 그 아래를 모두 delete (한 스레드에서만).
    static void _delete_subtree(Node* node);

    // [optimistic] node 와 그 아래를 모두 버릴 목록으로 (remove 의 가지 지우기, 원본 536).
    static void _retire_subtree(Node* node);

    std::string _check_node_integrity(Node* node);
};

}  // namespace optimistic
