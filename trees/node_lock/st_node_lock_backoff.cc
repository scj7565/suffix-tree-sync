// node_lock: 노드 락 = BackoffLock 버전 (namespace node_lock_backoff). 코드는 st_node_lock.inc 하나를 공유.
#define NL_NS node_lock_backoff
#define NL_LOCK BackoffLock
#include "st_node_lock.h"
#include "st_node_lock.inc"
