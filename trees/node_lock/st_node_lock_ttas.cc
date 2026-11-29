// node_lock: 노드 락 = TtasLock 버전 (namespace node_lock_ttas). 코드는 st_node_lock.inc 하나를 공유.
#define NL_NS node_lock_ttas
#define NL_LOCK TtasLock
#include "st_node_lock.h"
#include "st_node_lock.inc"
