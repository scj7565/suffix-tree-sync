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

#include <algorithm>
#include <cassert>
#include <functional>
#include <iostream>
#include <queue>
#include <string>
#include <unordered_map>
#include <vector>
#include "st_optimistic.h"
#include "../../common/tree_iface.h"   // [optimistic] tctr().retries, LockWait (결과 표의 retry·lockw%)

namespace optimistic {

#define CHECK_OR_RETURN(cond) \
    if (!(cond)) return "Integrity check failed at line " + \
                        std::to_string(__LINE__) + ": " + #cond;

// [optimistic] 노드 락 잡기 (기다린 시간은 lockw% 로 나옴) / 풀기
static inline void _lock(Node* n) {
    LockWait w;
    n->mtx.lock();
}
static inline void _unlock(Node* n) {
    n->mtx.unlock();
}

SuffixTree::SuffixTree(int max_depth)
    : _max_depth(max_depth), _root(new Node()) {
}

// [optimistic] children 이 노드를 소유하지 않으므로 직접 지운다.
SuffixTree::~SuffixTree() {
    for (auto [token, child] : _root->children.items()) {
        _delete_subtree(child);
    }
    for (auto [seq_id, seq] : _seqs.items()) {
        delete seq;
    }
    for (auto [seq_id, nodes] : _active_nodes.items()) {
        delete nodes;
    }
    retire_list().reclaim();
}

void SuffixTree::_retire_subtree(Node* node) {
    // 지울 가지는 count 1 → 지우는 응답 하나만 지나감. 다른 스레드는 잠그지 않고 읽기만 할 수 있다.
    std::vector<Node*> stack{node};
    while (!stack.empty()) {
        Node* n = stack.back();
        stack.pop_back();
        for (auto [token, child] : n->children.items()) {
            stack.push_back(child);
        }
        retire_list().add(n);
    }
}

void SuffixTree::_delete_subtree(Node* node) {
    std::vector<Node*> stack{node};
    while (!stack.empty()) {
        Node* n = stack.back();
        stack.pop_back();
        for (auto [token, child] : n->children.items()) {
            stack.push_back(child);
        }
        delete n;
    }
}

// [optimistic] 루트부터 seq[start .. start+len-1] 을 따라가 노드 끝에 딱 도착하면 그 노드.
// 자식이 없거나 노드 중간에서 끝나면 nullptr (다른 append 가 고치는 도중일 때 잠깐 생김).
Node* SuffixTree::_find_from_root(const SeqArray& seq, int start, int len) {
    Node* node = _root.get();
    int pos = 0;
    while (pos < len) {
        int32_t tok = seq.at(static_cast<int64_t>(start) + pos);
        if (tok == NO_TOKEN) {
            return nullptr;
        }
        Node* child = node->children.find(tok);
        if (child == nullptr) {
            return nullptr;  // 자식 없음
        }
        int clen = child->length;
        if (clen <= 0 || pos + clen > len) {
            return nullptr;  // 노드 중간에서 끝남
        }
        pos += clen;
        node = child;
    }
    return node;
}

void _remove_from_siblings(Node* node) {
    // Remove a node from the siblings and groups linked lists.
    assert(node->parent);  // Should only be called on non-root nodes.
    // Take care of the groups linked list.
    Group* group = node->group.get();
    if (group->head == node) {
        if (node->next_sibling && node->next_sibling->count == node->count) {
            // There are other nodes in the same group, update its head and
            // remove the node from the group.
            group->head = node->next_sibling;
            node->group.reset();
        } else {
            // Otherwise, the node is the only member of its group. Remove the
            // group together with the node.
            if (group->prev) {
                group->prev->next = group->next;
            }
            if (group->next) {
                group->next->prev = group->prev;
            }
            group->prev = group->next = nullptr;
        }
    } else {
        // The node is not the head of its group, just remove it.
        node->group.reset();
    }
    // Take care of the siblings linked list.
    if (node->next_sibling) {
        node->next_sibling->prev_sibling = node->prev_sibling;
    } else {
        node->parent->tail_child = node->prev_sibling;
    }
    if (node->prev_sibling) {
        node->prev_sibling->next_sibling = node->next_sibling;
    } else {
        node->parent->head_child = node->next_sibling;
    }
    node->prev_sibling = node->next_sibling = nullptr;
}

void _insert_into_siblings_before(Node* node, Node* other) {
    // Insert a node before another in the siblings and groups linked lists.
    assert(node->parent);  // Should only be called on non-root nodes.
    assert(node->parent == other->parent);  // Should be siblings.
    // Take care of the siblings linked list.
    if (other->prev_sibling) {
        other->prev_sibling->next_sibling = node;
    } else {
        node->parent->head_child = node;
    }
    node->next_sibling = other;
    node->prev_sibling = other->prev_sibling;
    other->prev_sibling = node;
    // Take care of the groups linked list.
    Node* prev_sibling = node->prev_sibling;
    if (prev_sibling && node->count == prev_sibling->count) {
        // If the previous sibling has the same count, just join its group.
        node->group = prev_sibling->group;  // std::shared_ptr assignment
    } else if (node->count == other->count) {
        // Previous sibling has different count, but next sibling has the same
        // count. Join as the head of the next sibling's group.
        node->group = other->group;  // std::shared_ptr assignment
        node->group->head = node;
    } else {
        // Previous and next siblings both have different counts. The node
        // belongs in a group by itself.
        Group* group = node->group.get();
        if (!group) {
            // The node does not come with a group, create a new one.
            group = new Group(node);
            node->group.reset(group);  // std::shared_ptr assignment
        }
        assert(group->head == node && !group->next && !group->prev);
        // Insert the node's group into the linked list.
        if (prev_sibling) {
            group->prev = prev_sibling->group.get();
            group->prev->next = group;
        }
        group->next = other->group.get();
        group->next->prev = group;
    }
}

void _insert_into_siblings_after(Node* node, Node* other) {
    // Insert a node after another in the siblings and groups linked lists.
    assert(node->parent);  // Should only be called on non-root nodes.
    assert(node->parent == other->parent);  // Should be siblings.
    // Take care of the siblings linked list.
    if (other->next_sibling) {
        other->next_sibling->prev_sibling = node;
    } else {
        node->parent->tail_child = node;
    }
    node->prev_sibling = other;
    node->next_sibling = other->next_sibling;
    other->next_sibling = node;
    // Take care of the groups linked list.
    Node* next_sibling = node->next_sibling;
    if (next_sibling && node->count == next_sibling->count) {
        // If the next sibling has the same count, join its group and maybe
        // update the head of the group.
        node->group = next_sibling->group;  // std::shared_ptr assignment
        if (node->group->head == next_sibling) {
            node->group->head = node;
        }
    } else if (node->count == other->count) {
        // Next sibling has different count, but previous sibling has the same
        // count. Join as the tail of the previous sibling's group.
        node->group = other->group;  // std::shared_ptr assignment
    } else {
        // Previous and next siblings both have different counts. The node
        // belongs in a group by itself.
        Group* group = node->group.get();
        if (!group) {
            // The node does not come with a group, create a new one.
            group = new Group(node);
            node->group.reset(group);  // std::shared_ptr assignment
        }
        assert(group->head == node && !group->next && !group->prev);
        // Insert the node's group into the linked list.
        if (next_sibling) {
            group->next = next_sibling->group.get();
            group->next->prev = group;
        }
        group->prev = other->group.get();
        group->prev->next = group;
    }
}

void _replace_in_siblings(Node* old_node, Node* new_node) {
    // Replace a node with another in the siblings and groups linked lists.
    assert(old_node->count == new_node->count);  // Should have the same count.
    assert(old_node->parent);  // Should only be called on non-root nodes.
    // Take care of the siblings linked list.
    if (old_node->next_sibling) {
        old_node->next_sibling->prev_sibling = new_node;
    } else {
        old_node->parent->tail_child = new_node;
    }
    if (old_node->prev_sibling) {
        old_node->prev_sibling->next_sibling = new_node;
    } else {
        old_node->parent->head_child = new_node;
    }
    new_node->prev_sibling = old_node->prev_sibling;
    new_node->next_sibling = old_node->next_sibling;
    old_node->prev_sibling = old_node->next_sibling = nullptr;
    // Take care of the groups linked list.
    Group* group = old_node->group.get();
    if (group->head == old_node) {
        group->head = new_node;
    }
    new_node->group = old_node->group;  // std::shared_ptr assignment
    old_node->group.reset();
}

void _increment_count(Node* node) {
    // Increment the count of a node by 1, and update its position in the
    // sibling and group linked lists if necessary.
    if (!node->parent) {
        // Root node has no siblings, update its count and return.
        node->count += 1;
        return;
    }
    if (!node->prev_sibling || node->prev_sibling->count > node->count + 1) {
        // The node does not need to move, and will not join the previous group
        // after its count is incremented.
        assert(node->group->head == node);
        if (!node->next_sibling || node->next_sibling->count < node->count) {
            // The node should be the only member of its group and will not
            // join the previous group, so just update its count.
            assert(node->group.use_count() == 1);
            node->count += 1;
        } else {
            // The node will split off from its current group to a new group.
            assert(node->next_sibling->count == node->count);
            Group* orig_group = node->group.get();
            orig_group->head = node->next_sibling;
            Group* new_group = new Group(node);
            new_group->next = orig_group;
            if (orig_group->prev) {
                new_group->prev = orig_group->prev;
                new_group->prev->next = new_group;
            }
            orig_group->prev = new_group;
            node->group.reset(new_group);  // std::shared_ptr assignment
            node->count += 1;
        }
    } else {
        // The node needs to be moved.
        assert(node->prev_sibling->count >= node->count);
        Node* other_node = node->prev_sibling->group->head;
        _remove_from_siblings(node);
        node->count += 1;
        _insert_into_siblings_before(node, other_node);
    }
}

void _decrement_count(Node* node) {
    // Decrement the count of a node by 1, and update its position in the
    // sibling and group linked lists if necessary.
    assert(node->count > 0);
    if (!node->parent) {
        // Root node has no siblings, update its count and return.
        node->count -= 1;
        return;
    }
    if (!node->next_sibling || node->next_sibling->count < node->count - 1) {
        // The node does not need to move, and will not join the next group
        // after its count is decremented.
        if (!node->prev_sibling || node->prev_sibling->count > node->count) {
            // The node should be the only member of its group and will not
            // join the next group, so just update its count.
            assert(node->group.use_count() == 1);
            node->count -= 1;
        } else {
            // The node will split off from its current group to a new group.
            assert(node->prev_sibling->count == node->count);
            Group* orig_group = node->group.get();
            Group* new_group = new Group(node);
            new_group->prev = orig_group;
            if (orig_group->next) {
                new_group->next = orig_group->next;
                new_group->next->prev = new_group;
            }
            orig_group->next = new_group;
            node->group.reset(new_group);  // std::shared_ptr assignment
            node->count -= 1;
        }
    } else if (node->next_sibling->count == node->count - 1) {
        // The node does not need to move, and will join the same group as its
        // next sibling.
        assert(node->next_sibling->group->head == node->next_sibling);
        node->next_sibling->group->head = node;
        if (node->group->head == node) {
            // The node is the head of its group, so the group will be removed.
            assert(node->group.use_count() == 1);
            Group* group = node->group.get();
            if (group->prev) {
                group->prev->next = group->next;
            }
            group->next->prev = group->prev;
        }
        node->group = node->next_sibling->group;  // std::shared_ptr assignment
        node->count -= 1;
    } else {
        // The node needs to be moved to the next group.
        assert(node->next_sibling->count == node->count);
        Group* other_group = node->group->next;
        _remove_from_siblings(node);
        node->count -= 1;
        if (!other_group) {
            // No next group, insert at the end of the siblings list.
            _insert_into_siblings_after(node, node->parent->tail_child);
        } else {
            // Insert as the head of the next group.
            _insert_into_siblings_before(node, other_group->head);
        }
    }
}

// [optimistic] append 의 경우 나누기 (원본 330–386 의 판단 부분만, 고치지는 않음).
enum AppendCase { CASE_1A, CASE_1B, CASE_2A, CASE_2B, CASE_3A, CASE_3B };

static AppendCase _classify(Node* node, Node* child, Node* root) {
    if (child == nullptr) {
        return (node->count == 1 && node != root) ? CASE_1A : CASE_1B;
    }
    if (node->count == child->count + 1 && node != root) {
        return child->length == 1 ? CASE_2A : CASE_2B;
    }
    return child->length == 1 ? CASE_3A : CASE_3B;
}

// Append a new element to a new or existing sequence.
void SuffixTree::append(int seq_id, int token) {
    // ---- && 밖 (원본 296–316)
    // 맵 두 개 (원본 296–304): 찾기는 잠그지 않음. 없을 때만 _maps_mtx 를 쥐고 넣는다.
    SeqArray* seq_ptr = _seqs.find(seq_id);             // 공책 먼저 찾고
    std::deque<Node*>* active_ptr = _active_nodes.find(seq_id);  // deque 나중 (넣는 순서의 반대)
    if (seq_ptr == nullptr) {
        // Initialize the sequence if it doesn't exist.
        LockWait w;
        std::lock_guard<Mutex> g(_maps_mtx);
        seq_ptr = _seqs.find(seq_id);
        if (seq_ptr == nullptr) {
            assert(!_active_nodes.contains(seq_id));
            seq_ptr = new SeqArray();
            active_ptr = new std::deque<Node*>();
            _active_nodes.set(seq_id, active_ptr);  // deque 먼저, 공책 나중 (공책이 보이면 deque 도 있음)
            _seqs.set(seq_id, seq_ptr);
        } else {
            active_ptr = _active_nodes.find(seq_id);
        }
    }
    assert(active_ptr != nullptr);

    // Keep references to the seq and active nodes for efficiency.
    // (가정: 한 응답에는 한 번에 한 스레드만 append → 이 deque·공책 끝에 쓰는 쪽은 하나)
    SeqArray& seq = *seq_ptr;
    std::deque<Node*>& active_nodes = *active_ptr;

    // Insert a new active node at the root.
    active_nodes.push_back(_root.get());
    // 루트 끝 표시·count (원본 308–309): 루트의 끝 표시는 루트 락을 쥐고만 쓰므로 루트를 잠근다.
    _lock(_root.get());
    _root->endpoints[seq_id] = static_cast<int32_t>(seq.size());
    _root->count += 1;
    _unlock(_root.get());

    // Ensure the number of active nodes doesn't exceed max_depth.
    if (active_nodes.size() > static_cast<size_t>(_max_depth)) {
        active_nodes.pop_front();
    }
    // 원본 315: 공책 끝에 붙이기. SeqArray 는 잠그지 않고 읽는 쪽이 있어도 되게 만들어 둠 (락 없음).
    seq.push_back(token);
    int32_t seq_len = seq.size();

    // ---- && 트리 고치기 (원본 319–503)
    // 활성 노드마다: 잠그지 않고 판단 → 위 → 아래로 잠그기 → 검증 → 고치기 → 풀기.
    // 검증에 실패하면 다 풀고 루트부터 다시 찾는다.
    const int n_active = static_cast<int>(active_nodes.size());
    for (int i = 0; i < n_active; i++) {
        Node*& active_node = active_nodes[i];
        // deque 뒤에서 j번째 = 이 노드에서 끝나는 접미사(꼬리) 길이 j → seq[tail_start .. seq_len-2]
        const int j = n_active - 1 - i;
        const int tail_start = seq_len - 1 - j;
        Node* node = active_node;
        while (true) {
            // 1) 잠그지 않고 판단
            Node* child = node->children.find(token);
            AppendCase c = _classify(node, child, _root.get());
            Node* parent = (c == CASE_2A) ? node->parent.get() : nullptr;

            // 2) 잠그기 (위 → 아래): 1a·1b = N / 2a = 부모 → N → child / 2b·3a·3b = N → child
            if (parent) _lock(parent);
            _lock(node);
            if (child) _lock(child);

            // 3) 검증: 잠근 채로 다시 판단 (같은 경우·같은 child·(2a) 같은 부모)
            //    + 루트부터 꼬리 j개를 따라가 N 의 끝에 도착하는지
            Node* child2 = node->children.find(token);
            bool ok = child2 == child &&
                      _classify(node, child2, _root.get()) == c &&
                      (c != CASE_2A || (parent != nullptr && node->parent.get() == parent)) &&
                      _find_from_root(seq, tail_start, j) == node;
            if (!ok) {
                if (child) _unlock(child);
                _unlock(node);
                if (parent) _unlock(parent);
                tctr().retries++;
                // 루트부터 다시 찾기 (고치는 도중이라 잠깐 못 찾으면 다시)
                Node* found;
                while ((found = _find_from_root(seq, tail_start, j)) == nullptr) {
                    tctr().retries++;
                }
                node = found;
                active_node = node;
                continue;
            }

            // assert 원본 327–328: 잠근 뒤(검증 자리)로 옮김
            assert(node->endpoints.contains(seq_id));
            assert(node->endpoints[seq_id] == seq.size() - 1);

            // 4) 고치기
            Node* to_retire = nullptr;
            switch (c) {
            case CASE_1A:
                // Case 1a (원본 332–341): extend the leaf.
                assert(node->children.empty());
                assert(node->ref_seq == seq_id);
                node->length += 1;
                node->endpoints[seq_id] += 1;
                break;

            case CASE_1B: {
                // Case 1b (원본 342–374): new child.
                // 순서: 만들기(347–354) → 형제 줄(364–371) → 표지판(357) → 끝 표시 지우기(361)
                Node* new_child = new Node(
                    1, // count
                    token,
                    1, // length
                    seq_id,
                    seq_len - 1);
                new_child->parent = node;
                new_child->endpoints[seq_id] = seq_len;

                // Link the new child node into the siblings list.
                if (node->children.empty()) {
                    // This should be the first child being added.
                    assert(!node->head_child && !node->tail_child);
                    new_child->group.reset(new Group(new_child));
                    node->head_child = node->tail_child = new_child;
                } else {
                    assert(node->tail_child);
                    _insert_into_siblings_after(new_child, node->tail_child);
                }

                // Add new child to active node.
                node->children.set(token, new_child);

                // Move the endpoint for the sequence from the active node to
                // the new child node.
                node->endpoints.erase(seq_id);

                // Update the active node to the new child node.
                active_node = new_child;
                break;
            }

            case CASE_2A: {
                // Case 2a (원본 375–413): fuse the active node with its child.
                assert(node->children.size() == 1);  // Should have only one child.
                assert(node->endpoints.size() == 1);  // The current seq ends here.

                // Update child to take the place of the current node.
                child->count += 1;  // Active node extends into the child node.
                child->token = node->token.load();
                child->length = node->length + 1;
                child->ref_seq = seq_id;
                child->ref_idx = seq_len - child->length;
                child->endpoints[seq_id] = seq_len;
                child->parent = parent;

                // Replace the current node with the child in the sibling list.
                // Must be done before changing any of the node's pointers.
                _replace_in_siblings(node, child);

                // Remove the current node from the suffix tree.
                assert(parent->children.find(node->token) == node);
                parent->children.set(child->token, child);

                // 원본 408: 바로 delete 하지 않고 버릴 목록으로 (풀고 나서 넣음)
                to_retire = node;

                // Replace active node with child node.
                active_node = child;
                break;
            }

            case CASE_2B: {
                // Case 2b (원본 414–437): the active node grows, the child shrinks.
                assert(node->children.size() == 1);  // Should have only one child.
                assert(node->endpoints.size() == 1);  // The current seq ends here.

                // Extend the length of the current node by 1.
                node->length += 1;
                node->endpoints[seq_id] += 1;  // Advance endpoint for the seq.
                node->ref_seq = seq_id;  // Need to update the ref sequence.
                node->ref_idx = seq_len - node->length;

                // Child should shrink by 1 at the beginning.
                child->length -= 1;
                child->ref_idx += 1;

                // The child's first token must be updated to its second token.
                child->token = _seqs.find(child->ref_seq)->at(child->ref_idx);
                if (child->token != token) {
                    // Need to update the key in the parent's children map.
                    node->children.set(child->token, child);
                    node->children.erase(token);
                }

                // Active node stays the same.
                break;
            }

            case CASE_3A:
                // Case 3a (원본 442–454): move into the child.
                // Move the endpoint for the sequence to the child.
                node->endpoints.erase(seq_id);
                child->endpoints[seq_id] = seq_len;

                // Increment the child count and update siblings list.
                _increment_count(child);

                // Replace active node with child node.
                active_node = child;
                break;

            case CASE_3B: {
                // Case 3b (원본 455–501): split the child with a new middle node.
                // 순서: 만들기 → 새 노드 완성(486 미리 계산한 토큰, 490, 493) → 형제 줄(471)
                //       → 표지판(474–475) → child 자르기(478–482) → 487 → 489 → 494 → 497
                // 원본 482 의 토큰을 미리 계산 (child->ref_idx + 1 번째).
                int32_t next_tok = _seqs.find(child->ref_seq)->at(
                    static_cast<int64_t>(child->ref_idx) + 1);

                // Create the new intermediate node.
                Node* new_node = new Node(
                    child->count,
                    token,
                    1,  // length
                    seq_id,
                    seq_len - 1);
                new_node->parent = node;
                new_node->children.set(next_tok, child);          // 원본 486
                new_node->endpoints[seq_id] = seq_len;            // 원본 490
                new_node->head_child = new_node->tail_child = child;  // 원본 493

                // Replace the child with the new node in the siblings list.
                _replace_in_siblings(child, new_node);            // 원본 471

                // Replace child with new node in the children map.
                node->children.set(token, new_node);              // 원본 474–475

                // Child should shrink by 1 at the beginning.
                child->length -= 1;                               // 원본 478–482
                child->ref_idx += 1;
                child->token = next_tok;
                child->parent = new_node;                         // 원본 487

                // Move the endpoint for the sequence to the new node.
                node->endpoints.erase(seq_id);                    // 원본 489

                // Create a new group for the child node.
                child->group.reset(new Group(child));             // 원본 494

                // Increment the new node count and update siblings lists.
                _increment_count(new_node);                       // 원본 497

                // Update active node to the new intermediate node.
                active_node = new_node;
                break;
            }
            }

            // 5) 풀기
            if (child) _unlock(child);
            _unlock(node);
            if (parent) _unlock(parent);
            if (to_retire) retire_list().add(to_retire);
            break;
        }
    }
}

// Extend a new or existing sequence.
void SuffixTree::extend(int seq_id, std::span<const int32_t> tokens) {
    for (int token : tokens) {
        append(seq_id, token);
    }
}

// Remove an existing sequence.
// [optimistic] && 밖 (원본 509–591). 낙관적 방식이 아니라 "경로를 위 → 아래로 잠그며 내려가기".
//   - 접미사 하나(start)를 지울 때마다 루트부터 지나가는 노드를 차례로 잠그고, 그 접미사 처리가 끝날 때까지 쥔다.
//     (지나가는 노드는 모두 count 를 고치고, 마지막에 참조 옮기기로 다시 고치므로 어차피 다 잠가야 함)
//   - 루트를 맨 먼저 잠그므로 remove 의 접미사 처리끼리는 한 번에 하나씩 돈다.
//   - 잠그는 순서는 append·speculate 와 같은 위 → 아래.
//   - 지우는 노드(가지 지우기 536, 병합 558)는 바로 delete 하지 않고 버릴 목록으로.
void SuffixTree::remove(int seq_id) {
    // 원본 515: 공책 찾기 (잠그지 않음. 지우는 응답은 이 스레드만 다룸)
    SeqArray* seq_ptr = _seqs.find(seq_id);
    if (seq_ptr == nullptr) {
        std::deque<Node*>* a = nullptr;
        {
            LockWait w;
            std::lock_guard<Mutex> g(_maps_mtx);
            a = _active_nodes.find(seq_id);
            if (a) _active_nodes.erase(seq_id);
        }
        retire_list().add(a);
        return;
    }
    const SeqArray& seq = *seq_ptr;
    const int seq_size = seq.size();
    std::vector<Node*> path;  // Declare here to avoid repeated allocations.
    std::vector<Node*> held;  // [optimistic] 쥐고 있는 락 (잠근 순서 = 위 → 아래)
    auto lock_hold = [&](Node* n) {
        _lock(n);
        held.push_back(n);
    };
    auto unlock_all = [&]() {
        for (auto it = held.rbegin(); it != held.rend(); ++it) _unlock(*it);
        held.clear();
    };
    // Loop through all suffix starting indices.
    for (int start = 0; start < seq_size; start++) {
        Node *node = _root.get();
        lock_hold(node);
        node->count--;
        int idx = start;
        path.clear();
        // Loop through the nodes for this suffix.
        while (idx < seq_size) {
            int token = seq[idx];
            Node* child = node->children.find(token);  // node 를 쥐고 있으므로 그대로
            if (child == nullptr) {
                break;
            }
            lock_hold(child);
            if (child->count > 1) {
                _decrement_count(child);  // child 와 node 의 형제 줄을 고침 → 둘 다 쥐고 있음
            } else {
                assert(child->count == 1);
                // Remove the child along with its entire subtree.
                _remove_from_siblings(child);
                node->children.erase(token);
                _retire_subtree(child);  // 원본 536: 바로 지우지 않고 버릴 목록으로
                break;
            }
            if (child->endpoints.contains(seq_id)) {
                child->endpoints.erase(seq_id);
            }
            idx += child->length;
            node = child;
            path.push_back(node);
        }
        // The last visited node may be mergeable with its child.
        if (node != _root.get() && node->children.size() == 1) {
            Node* child = node->children.any().second;
            lock_hold(child);
            if (node->count == child->count) {
                // Merge node into child and eliminate node.
                // node 의 부모(할아버지)도 path 를 따라 이미 쥐고 있음.
                child->token = node->token.load();
                child->length += node->length;
                child->ref_idx -= node->length;
                child->parent = node->parent.get();
                _replace_in_siblings(node, child);
                Node* old = node;
                path.back() = node = child;
                node->parent->children.set(node->token, node);
                retire_list().add(old);  // 원본 558 근처: 바로 delete 하지 않고 버릴 목록으로
            } else {
                // 병합하지 않으면 바로 푼다 (아래 잎 찾기에서 다시 잠그므로 두 번 잠그지 않게).
                held.pop_back();
                _unlock(child);
            }
        }
        // ref_seq and ref_idx of all nodes in the path may need to be updated.
        // 1. Go to an arbitrary leaf to get its endpoints.
        // [optimistic] 잎까지 내려가는 노드도 위 → 아래로 잠근다 (잎의 끝 표시를 읽으므로).
        Node* leaf = node;
        int distance = 0;  // Distance from node to leaf.
        while (!leaf->children.empty()) {
            leaf = leaf->children.any().second;
            lock_hold(leaf);
            distance += leaf->length;
        }
        // 2. Pick an arbitrary endpoint for the reference sequence and index.
        if (leaf->endpoints.empty() || leaf->endpoints.contains(seq_id)) {
            // Still need to visit this leaf later when removing this sequence.
            // We can skip updating the refs until the next time it's visited.
            unlock_all();
            continue;
        }
        const auto& ref = *leaf->endpoints.begin();
        // 3. Go back up the path to update all nodes' refs.
        int32_t ref_seq = ref.first;
        int32_t ref_idx = ref.second - distance;
        while (!path.empty()) {
            Node* n = path.back();
            path.pop_back();
            ref_idx -= n->length;
            if (n->ref_seq == seq_id) {
                n->ref_seq = ref_seq;
                n->ref_idx = ref_idx;
            }
        }
        unlock_all();
    }
    // 원본 589–590: 맵 두 개에서 지우기는 _maps_mtx 를 쥐고. 공책·deque 는 버릴 목록으로.
    std::deque<Node*>* a = nullptr;
    {
        LockWait w;
        std::lock_guard<Mutex> g(_maps_mtx);
        _seqs.erase(seq_id);
        a = _active_nodes.find(seq_id);
        if (a) _active_nodes.erase(seq_id);
    }
    retire_list().add(seq_ptr);  // [optimistic] 지운 공책은 버릴 목록으로 (S3)
    retire_list().add(a);
}

Draft SuffixTree::speculate(std::span<const int32_t> context,
                            int max_spec_tokens,
                            float max_spec_factor,
                            float max_spec_offset,
                            float min_token_prob,
                            bool use_tree_spec) {
    Draft best_draft;
    std::vector<ReadRec> rec;  // [optimistic] 초안 읽기에서 읽은 값 기록
    for (int match_len = 1; match_len < context.size(); match_len++) {
        auto sub = context.subspan(context.size() - match_len, match_len);
        int max_tokens = std::min(max_spec_tokens,
                                  static_cast<int>(match_len * max_spec_factor
                                                   + max_spec_offset + 1e-6));
        max_tokens = std::max(max_tokens, 0);
        Draft draft;
        bool not_found = false;
        // [optimistic] 패턴 찾기(잠그고 검증) → 초안 읽기(잠그지 않고 읽으며 기록) → 모두 잠그고 검증.
        // 초안 검증에 실패하면 패턴 찾기부터 다시.
        while (true) {
            Match m = _match_context(sub);
            if (!m.found) {
                not_found = true;
                break;
            }
            rec.clear();
            if (use_tree_spec) {
                draft = _speculate_tree(m, max_tokens, min_token_prob, rec);
            } else {
                draft = _speculate_path(m, max_tokens, min_token_prob, rec);
            }
            if (_validate_draft(sub, m, rec)) {
                break;
            }
            tctr().retries++;
        }
        if (not_found) {
            break;
        }
        if (draft.score >= best_draft.score) {
            best_draft = std::move(draft);
            best_draft.match_len = match_len;
        }
    }
    return best_draft;
}


std::string SuffixTree::check_integrity() {
    // 1. Check structural integrity of all nodes.
    std::queue<Node*> queue;
    queue.push(_root.get());
    while (!queue.empty()) {
        Node* node = queue.front();
        queue.pop();
        std::string ret = _check_node_integrity(node);
        if (!ret.empty()) {
            return ret;
        }
        for (auto [token, child] : node->children.items()) {
            queue.push(child);
        }
    }
    // 2. Check all sequences are represented in the tree.
    std::unordered_map<Node*, int64_t> visit_count;
    for (int seq_id = 0; seq_id < _seqs.size(); seq_id++) {
        const SeqArray& seq = _seq(seq_id);
        // Loop through all suffix starting indices.
        for (int start = 0; start < seq.size(); start++) {
            int idx = start;
            // Traverse the tree along this suffix.
            Node* node = _root.get();
            visit_count[node]++;
            while (idx < seq.size() && idx - start < _max_depth) {
                // There should be a child for the next token.
                CHECK_OR_RETURN(node->children.contains(seq[idx]));
                node = node->children.find(seq[idx]);
                visit_count[node]++;
                // Sequence should not end in the middle of a node.
                CHECK_OR_RETURN(idx + node->length <= seq.size());
                for (int i = 0; i < node->length; ++i) {
                    int ref_seq = node->ref_seq;
                    int ref_idx = node->ref_idx + i;
                    // Reference tokens should match sequence tokens.
                    CHECK_OR_RETURN(seq[idx + i] == _seq(ref_seq)[ref_idx]);
                }
                idx += node->length;
            }
            // The last node on this path should have an endpoint.
            CHECK_OR_RETURN(node->endpoints.contains(seq_id));
        }
    }
    // 3. Check all nodes were visited the correct number of times.
    assert(queue.empty());
    queue.push(_root.get());
    while (!queue.empty()) {
        Node* node = queue.front();
        queue.pop();
        // The visit count should match the node count.
        CHECK_OR_RETURN(node->count == visit_count[node]);
        for (auto [token, child] : node->children.items()) {
            queue.push(child);
        }
    }
    return "";
}

std::string SuffixTree::_check_node_integrity(Node* node) {
    int64_t children_count = 0;
    for (auto [token, child] : node->children.items()) {
        // All children should have the correct parent pointer.
        CHECK_OR_RETURN(child->parent == node);
        children_count++;
    }
    // Node count should be at least the sum of all children counts.
    CHECK_OR_RETURN(children_count <= node->count);
    if (node == _root.get()) {
        // Root node should not contain any tokens, do some basic checks.
        CHECK_OR_RETURN(node->count >= 0);
        CHECK_OR_RETURN(node->parent == nullptr);
        CHECK_OR_RETURN(node->length == 0);
        CHECK_OR_RETURN(node->endpoints.empty());
        CHECK_OR_RETURN(node->ref_idx == -1);
    } else {
        // Node length should be positive.
        CHECK_OR_RETURN(node->length > 0);
        // Node count should be positive.
        CHECK_OR_RETURN(node->count > 0);
        // Each child count should be strictly less than the node count.
        // Otherwise, the node and the child should have been merged into a
        // single node.
        for (auto [token, child] : node->children.items()) {
            CHECK_OR_RETURN(child->count < node->count);
        }
        // Internal nodes must have a valid reference sequence and index.
        CHECK_OR_RETURN(_seqs.contains(node->ref_seq));
        CHECK_OR_RETURN(node->ref_idx >= 0);
        CHECK_OR_RETURN(
            node->ref_idx + node->length <= _seq(node->ref_seq).size());
        // Check the first token of the node is correct.
        CHECK_OR_RETURN(node->token == _seq(node->ref_seq)[node->ref_idx]);
        // Check the node is in its parent's children map.
        CHECK_OR_RETURN(node->parent->children.contains(node->token));
        CHECK_OR_RETURN(node->parent->children.find(node->token) == node);
        // Check all endpoint references are correct.
        for (auto [seq_id, end_idx] : node->endpoints) {
            // Endpoint should refer to a sequence id that exists.
            CHECK_OR_RETURN(_seqs.contains(seq_id));
            // Endpoint index should be within the sequence length.
            CHECK_OR_RETURN(end_idx > 0 && end_idx <= _seq(seq_id).size());
            // Check all tokens from the start of the suffix to the endpoint.
            Node* n = node;
            int idx = end_idx;
            // Walk up the tree and check all tokens agree with the suffix
            // ending at this endpoint.
            do {
                // Check the index in the sequence is not underflowed.
                CHECK_OR_RETURN(n->length <= idx);
                idx -= n->length;
                for (int i = 0; i < n->length; ++i) {
                    int tok = _seq(n->ref_seq)[n->ref_idx + i];
                    // Check each token in this node agrees with the sequence.
                    CHECK_OR_RETURN(_seq(seq_id)[idx + i] == tok);
                }
                n = n->parent;
            } while (n != nullptr);
        }
    }
    // Check siblings list integrity.
    if (!node->head_child && !node->tail_child) {
        CHECK_OR_RETURN(node->children.empty());
    } else {
        // If there is a child then there must be both a head and a tail child.
        CHECK_OR_RETURN(node->head_child && node->tail_child);
        // Check head and tail child pointers are correct.
        CHECK_OR_RETURN(node->head_child->prev_sibling == nullptr);
        CHECK_OR_RETURN(node->tail_child->next_sibling == nullptr);
        // Check all children are in the siblings linked list.
        int count = 0;
        Node* child = node->head_child;
        Node* prev_child = nullptr;
        while (child != nullptr) {
            count++;
            // Check the child is in the children map.
            CHECK_OR_RETURN(node->children.contains(child->token));
            // Check the group pointer is valid.
            CHECK_OR_RETURN(child->group != nullptr);
            if (prev_child) {
                // Check the siblings are ordered in nonincreasing count.
                CHECK_OR_RETURN(child->count <= prev_child->count);
                // Check the sibling pointers are correct.
                CHECK_OR_RETURN(child->prev_sibling == prev_child);
                CHECK_OR_RETURN(prev_child->next_sibling == child);
                // Check the group pointers are correct.
                if (child->count == prev_child->count) {
                    // If the next sibling has the same count, they should be
                    // in the same group.
                    CHECK_OR_RETURN(child->group == prev_child->group);
                } else {
                    // Otherwise, they should be in different groups.
                    CHECK_OR_RETURN(child->group != prev_child->group);
                    // The child should be the head of its group.
                    CHECK_OR_RETURN(child->group->head == child);
                    // Check group pointers are correct.
                    CHECK_OR_RETURN(
                        child->group->prev == prev_child->group.get());
                    CHECK_OR_RETURN(
                        prev_child->group->next == child->group.get());

                }
            } else {
                CHECK_OR_RETURN(child == node->head_child);
            }
            prev_child = child;
            child = child->next_sibling;
        }
        // Check the last child reached is the tail child.
        CHECK_OR_RETURN(prev_child == node->tail_child);
        // Check the number of children matches the size of the children map.
        CHECK_OR_RETURN(count == node->children.size());
    }
    return "";
}

// [optimistic] 패턴 찾기를 잠그지 않고 한 번 (원본 800–823). 813 의 [] → find, 817 은 공책 at().
// 못 찾으면 멈춘 자리(부모, 노드)를 돌려준다.
Match SuffixTree::_match_unlocked(std::span<const int32_t> context) {
    Node* parent = nullptr;
    Node* node = _root.get();
    int depth = 0;
    int idx = 0;
    const SeqArray* ref = nullptr;
    int ref_idx = 0;
    int length = node->length;
    for (int32_t token : context) {
        if (idx >= length) {
            Node* child = node->children.find(token);
            if (child == nullptr) {
                return {parent, node, idx, depth, false};  // 원본 809: 자식 없음
            }
            parent = node;
            node = child;
            depth++;
            // Keep a pointer directly to the reference data for efficiency.
            ref = _seqs.find(node->ref_seq);
            ref_idx = node->ref_idx;
            length = node->length;
            idx = 0;
        }
        // assert 원본 816 은 잠근 뒤(_match_context)로 옮김
        if (ref == nullptr ||
                ref->at(static_cast<int64_t>(ref_idx) + idx) != token) {
            return {parent, node, idx, depth, false};  // 원본 818: 글자 다름
        }
        idx++;
    }
    return {parent, node, idx, depth, true};
}

// [optimistic] 교과서 optimistic 의 contains 와 같은 흐름:
// 잠그지 않고 찾기 → 부모 → 멈춘 노드 잠그기 (루트에서 멈췄으면 루트만)
// → 잠근 채로 루트부터 다시 찾아 같은 자리·같은 결과인지 확인 → 풀기. 다르면 다시.
Match SuffixTree::_match_context(std::span<const int32_t> context) {
    while (true) {
        Match m = _match_unlocked(context);
        if (m.parent) _lock(m.parent);
        _lock(m.node);
        Match m2 = _match_unlocked(context);
        bool ok = m2.found == m.found && m2.node == m.node &&
                  m2.parent == m.parent && m2.idx == m.idx;
        // assert 원본 816: 잠근 뒤로 옮김 (마지막으로 맞춘 글자가 노드 안에 있어야 함)
        assert(!ok || !m.found || (m.idx > 0 && m.idx <= m.node->length));
        _unlock(m.node);
        if (m.parent) _unlock(m.parent);
        if (ok) {
            return m;
        }
        tctr().retries++;
    }
}

// [optimistic] 원본 825–853. 잠그지 않고 읽으며 읽은 값(length, count, head_child)을 rec 에 적는다.
Draft SuffixTree::_speculate_path(const Match& m,
                                  int max_spec_tokens,
                                  float min_token_prob,
                                  std::vector<ReadRec>& rec) {
    Draft ret;
    float prob = 1.0f;
    Node* node = m.node;
    int idx = m.idx;
    int depth = m.depth;
    const SeqArray* ref = _seqs.find(node->ref_seq);
    int ref_idx = node->ref_idx;
    int length = node->length;
    rec.push_back({node, depth, ReadRec::LENGTH, 0, length});
    while (ret.token_ids.size() < max_spec_tokens && prob >= min_token_prob) {
        if (idx < length) {
            int32_t tok = ref ? ref->at(static_cast<int64_t>(ref_idx) + idx) : NO_TOKEN;
            if (tok == NO_TOKEN) {
                break;  // 어긋난 값을 읽음 (잠그지 않고 읽어서 생길 수 있음)
            }
            // Use previous token index as parent; if none, mark as -1.
            ret.parents.push_back(static_cast<int>(ret.token_ids.size()) - 1);
            ret.token_ids.push_back(tok);
            ret.probs.push_back(prob);
            ret.score += prob;
            idx++;
        } else {
            Node* child = node->head_child;
            int64_t node_count = node->count;
            rec.push_back({node, depth, ReadRec::HEAD | ReadRec::COUNT, node_count, 0, child});
            if (child == nullptr) {
                break;
            }
            int64_t count = child->count;
            rec.push_back({child, depth + 1, ReadRec::COUNT, count});
            if (node_count <= 0) {
                break;
            }
            prob *= static_cast<float>(count) / node_count;
            node = child;
            depth++;
            // Keep a pointer directly to the reference data for efficiency.
            ref = _seqs.find(node->ref_seq);
            ref_idx = node->ref_idx;
            length = node->length;
            rec.push_back({node, depth, ReadRec::LENGTH, 0, length});
            idx = 0;
        }
    }
    return ret;
}

struct HeapItem {
    float prob;
    Node* node;
    int idx;
    int parent;   // index in the draft token list; -1 if none.
    int depth;    // [optimistic] node 의 깊이 (잠그는 순서에 씀)

    HeapItem(float p, Node* n, int i, int par, int d)
        : prob(p), node(n), idx(i), parent(par), depth(d) {}
};

struct HeapItemCmp {
    bool operator()(const HeapItem& a, const HeapItem& b) const {
        // In C++ priority_queue by default returns the largest element.
        // Thus, we compare probabilities so that the highest prob is returned.
        return a.prob < b.prob;
    }
};

// Get a draft token tree using a priority queue.
// [optimistic] 원본 874–905. 잠그지 않고 읽으며 읽은 값(length, count, head_child, next_sibling)을 rec 에 적는다.
Draft SuffixTree::_speculate_tree(const Match& m,
                                  int max_spec_tokens,
                                  float min_token_prob,
                                  std::vector<ReadRec>& rec) {
    Draft ret;
    std::priority_queue<HeapItem, std::vector<HeapItem>, HeapItemCmp> queue;
    queue.emplace(1.0f, m.node, m.idx, -1, m.depth);
    while (ret.token_ids.size() < max_spec_tokens && !queue.empty()) {
        HeapItem it = queue.top();
        queue.pop();
        int length = it.node->length;
        rec.push_back({it.node, it.depth, ReadRec::LENGTH, 0, length});
        if (it.idx < length) {
            const SeqArray* ref = _seqs.find(it.node->ref_seq);
            int32_t token = ref ? ref->at(static_cast<int64_t>(it.node->ref_idx) + it.idx)
                                : NO_TOKEN;
            if (token == NO_TOKEN) {
                continue;  // 어긋난 값을 읽음 (잠그지 않고 읽어서 생길 수 있음)
            }
            ret.token_ids.push_back(token);
            ret.parents.push_back(it.parent);
            ret.probs.push_back(it.prob);
            ret.score += it.prob;
            queue.emplace(it.prob, it.node, it.idx + 1,
                          static_cast<int>(ret.token_ids.size()) - 1, it.depth);
        } else {
            Node* child = it.node->head_child;
            int64_t node_count = it.node->count;
            rec.push_back({it.node, it.depth, ReadRec::HEAD | ReadRec::COUNT, node_count, 0, child});
            while (child) {
                int64_t child_count = child->count;
                float prob = node_count > 0
                    ? it.prob * child_count / static_cast<float>(node_count)
                    : 0.0f;
                if (prob < min_token_prob) {
                    rec.push_back({child, it.depth + 1, ReadRec::COUNT, child_count});
                    break;
                }
                queue.emplace(prob, child, 0, it.parent, it.depth + 1);
                Node* next = child->next_sibling;
                rec.push_back({child, it.depth + 1,
                               ReadRec::COUNT | ReadRec::NEXT, child_count, 0, nullptr, next});
                child = next;
            }
        }
    }
    return ret;
}

// [optimistic] 초안 읽기 검증 (S7): 출발 노드의 부모·출발 노드·기록한 노드를
// (깊이 얕은 것 먼저, 같으면 주소 작은 것 먼저) 순서로 모두 잠그고,
// 출발 노드가 아직 같은 자리인지(루트부터 다시 찾기) + 읽은 값이 그대로인지 확인한다.
bool SuffixTree::_validate_draft(std::span<const int32_t> context,
                                 const Match& m,
                                 const std::vector<ReadRec>& rec) {
    std::vector<std::pair<int, Node*>> nodes;  // (깊이, 노드)
    nodes.reserve(rec.size() + 2);
    if (m.parent) nodes.push_back({m.depth - 1, m.parent});
    nodes.push_back({m.depth, m.node});
    for (const ReadRec& r : rec) nodes.push_back({r.depth, r.node});

    // 같은 노드는 한 번만 (기록한 깊이 중 가장 얕은 것으로).
    std::sort(nodes.begin(), nodes.end(),
              [](const std::pair<int, Node*>& a, const std::pair<int, Node*>& b) {
                  if (a.second != b.second) return std::less<Node*>()(a.second, b.second);
                  return a.first < b.first;
              });
    nodes.erase(std::unique(nodes.begin(), nodes.end(),
                            [](const std::pair<int, Node*>& a, const std::pair<int, Node*>& b) {
                                return a.second == b.second;
                            }),
                nodes.end());
    // 잠그는 순서: 깊이 얕은 것 먼저, 같으면 주소 작은 것 먼저.
    std::sort(nodes.begin(), nodes.end(),
              [](const std::pair<int, Node*>& a, const std::pair<int, Node*>& b) {
                  if (a.first != b.first) return a.first < b.first;
                  return std::less<Node*>()(a.second, b.second);
              });
    for (auto& dn : nodes) _lock(dn.second);

    // 검증 1: 출발 노드가 아직 같은 자리에 있는지 (루트부터 다시 찾기).
    Match m2 = _match_unlocked(context);
    bool ok = m2.found && m2.node == m.node && m2.parent == m.parent && m2.idx == m.idx;
    // 검증 2: 읽은 값이 그대로인지 (그대로면 head_child·next_sibling 으로 이어진 길도 그대로).
    for (size_t k = 0; ok && k < rec.size(); k++) {
        const ReadRec& r = rec[k];
        if ((r.what & ReadRec::COUNT) && r.node->count != r.count) ok = false;
        if ((r.what & ReadRec::LENGTH) && r.node->length != r.length) ok = false;
        if ((r.what & ReadRec::HEAD) && r.node->head_child.get() != r.head) ok = false;
        if ((r.what & ReadRec::NEXT) && r.node->next_sibling.get() != r.next) ok = false;
    }

    for (auto it = nodes.rbegin(); it != nodes.rend(); ++it) _unlock(it->second);
    return ok;
}


size_t SuffixTree::estimate_memory() const {
    size_t total = sizeof(*this);
    std::vector<Node*> stack;
    stack.push_back(_root.get());
    while (!stack.empty()) {
        Node* node = stack.back();
        stack.pop_back();
        total += node->memory_usage();
        if (node->head_child) {
            Group* group = node->head_child->group.get();
            while (group) {
                total += sizeof(*group);
                group = group->next;
            }
        }
        for (auto [token, child] : node->children.items()) {
            stack.push_back(child);
        }
    }
    for (auto [seq_id, seq] : _seqs.items()) {
        total += sizeof(*seq) + sizeof(int32_t) * seq->capacity();  // [optimistic] SeqArray
    }
    for (auto [seq_id, nodes] : _active_nodes.items()) {
        total += sizeof(*nodes) + sizeof(Node*) * nodes->size();
    }
    return total;
}

// ---------------------------------------------------------------------------
// [suffix-tree-sync 추가] content_digest: 원본 Arctic 코드에는 없는 함수.
// 노드마다 (루트부터의 토큰열 해시, count) 를 섞은 값을 모두 더한다(덧셈이라 순서 무관).
uint64_t SuffixTree::content_digest() {
    auto mix = [](uint64_t h, uint64_t x) {
        h ^= x + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
        h ^= h >> 31; h *= 0xbf58476d1ce4e5b9ULL; h ^= h >> 29;
        return h;
    };
    uint64_t total = 0;
    std::vector<std::pair<Node*, uint64_t>> stack;
    stack.push_back({_root.get(), 0x1234567ULL});
    while (!stack.empty()) {
        auto [node, ph] = stack.back();
        stack.pop_back();
        if (node != _root.get()) {
            const SeqArray* it = _seqs.find(node->ref_seq);
            if (it == nullptr) return 0xBAD0BAD0BAD0BAD0ULL;   // 참조 시퀀스가 없음 = 구조 오류
            const SeqArray& ref = *it;
            for (int k = 0; k < node->length; k++) {
                int idx = node->ref_idx + k;
                ph = mix(ph, idx >= 0 && idx < (int)ref.size() ? (uint64_t)(uint32_t)ref[idx] : 0xFFFFFFFFULL);
            }
        }
        total += mix(ph, (uint64_t)node->count);
        for (auto [token, child] : node->children.items()) stack.push_back({child, ph});
    }
    return total;
}

}  // namespace optimistic
