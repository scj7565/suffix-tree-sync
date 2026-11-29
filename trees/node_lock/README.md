# node_lock (Fine-grained: 노드마다 락)

## 등록된 방식 (`--mode`)
| mode | 락 규칙 | 노드 락 |
|---|---|---|
| `node_lock` | NC: active node + 그 자식. 2a(노드 합치기)만 부모까지 | Mutex (Windows SRWLOCK / Linux std::mutex) |
| `node_lock_pn` | PN: active node 의 부모 + active node (항상) | Mutex |
| `node_lock_tas` | NC | test-and-set 스핀락 |
| `node_lock_ttas` | NC | test-and-test-and-set 스핀락 |
| `node_lock_backoff` | NC | TTAS + 지수 백오프 |

`caps = {par_update=true, par_remove=false, par_read=true, read_with_update=false}`
→ 갱신은 병렬, 삭제는 1스레드, 추측은 갱신과 겹치지 않을 때만 병렬 (`--sched=mixed` 는 skip).

## 파일
| 파일 | 내용 |
|---|---|
| `st_node_lock.h` | Node 에 `NL_LOCK lk`, `std::atomic<Node*> parent` 추가. 락 종류마다 다른 namespace 로 include |
| `st_node_lock.inc` | 트리 코드. 바뀐 곳은 `append` / `_append_one` / `extend` / `prepare_seq` / `free_retired` (파일 안 `[node_lock]` 주석) |
| `st_node_lock_{mutex,tas,ttas,backoff}.cc` | 위 코드를 락 종류별로 컴파일 |
| `nl_locks.h` | 락 4종, `nl_acquire` (try_lock 실패할 때만 대기 시간 측정) |
| `../tree_node_lock.cc` | 측정 틀 연결, 5개 mode 등록 |
| `exp/run_node_lock.bat`, `.sh` | 실험 일괄 실행 |
| `exp/plot_node_lock.py` | 그래프 + 요약표 |

## 어떤 락이 무엇을 지키나
| | PN | NC |
|---|---|---|
| 노드 X 의 count·token·length·ref·endpoints | X 부모의 락 | X 의 락 |
| X 의 형제 링크·Group | X 부모의 락 | X 부모의 락 |
| X 의 children 맵·head/tail_child | X 의 락 | X 의 락 |
| 루트 count·endpoints | 루트 락 | 루트 락 |

- **데드락 없음**: 항상 부모 → 자식 순서로만 잡는다. NC 에서 부모가 필요해지면(2a) 잡은 락을 전부 풀고 처음부터 다시 잡는다 (`extra2`).
- **부모 재확인**: 부모 포인터를 바꾸는 쪽은 항상 옛 부모의 락을 쥐고 있다. 그래서 부모 p 를 잠근 뒤 `N->parent == p` 인지 확인하면 그 뒤로는 바뀌지 않는다. 다르면 다시 잡는다 (`retry`).
- **지연 해제**: 2a 에서 트리에서 빠진 노드는 다른 스레드가 아직 그 포인터로 락을 잡으려 할 수 있다. 그래서 `_retired` 에 모았다가 `end_step` 에서 지운다. 트리를 쓰는 스레드가 하나뿐이면(측정 전 미리 넣기 등) 바로 지운다 (`_callers`).
- **공유 테이블**: `prepare_seq` 에서 `_seqs`, `_active_nodes` 자리를 미리 만들고 vector 를 reserve 해 둔다. 그래서 병렬 구간에서는 rehash 나 재할당이 일어나지 않는다. 용량을 넘으면 abort 해서 바로 알린다.

## 결과 표 / CSV 추가 열
| 열 | 뜻 |
|---|---|
| `lockw%` | 락 대기 시간 비율 (경합 났을 때만 잼) |
| `retry` | 부모 재확인 실패 횟수 |
| `extra0` | 락 잡은 횟수 |
| `extra1` | 그중 바로 못 잡은(경합) 횟수 → 경합률 = extra1/extra0 |
| `extra2` | NC 에서 2a 때문에 부모까지 다시 잡은 횟수 |
| `extra3` | 지연 해제한 노드 수 |

## 실행
```
scripts\build.bat
trees\node_lock\exp\run_node_lock.bat quick     (검사만)
trees\node_lock\exp\run_node_lock.bat           (전체 측정)
python trees\node_lock\exp\plot_node_lock.py    (results\nl_fig_*.png, nl_summary.txt)
```
ThreadSanitizer (WSL): `bash trees/node_lock/exp/run_node_lock.sh tsan`
