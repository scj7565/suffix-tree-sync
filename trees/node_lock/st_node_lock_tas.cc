// node_lock: 노드 락 = TasLock 버전 (namespace node_lock_tas). 코드는 st_node_lock.inc 하나를 공유.
#define NL_NS node_lock_tas
#define NL_LOCK TasLock
#include "st_node_lock.h"
#include "st_node_lock.inc"
