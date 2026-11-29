// node_lock: 노드 락 = MutexLock 버전 (namespace node_lock_mutex). 코드는 st_node_lock.inc 하나를 공유.
#define NL_NS node_lock_mutex
#define NL_LOCK MutexLock
#include "st_node_lock.h"
#include "st_node_lock.inc"
