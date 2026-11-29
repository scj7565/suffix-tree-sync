#!/bin/bash
# node_lock 담당 실험 (WSL2 / Linux). run_node_lock.bat 과 같은 내용.
#   bash trees/node_lock/exp/run_node_lock.sh          전체
#   bash trees/node_lock/exp/run_node_lock.sh quick    검사만
#   bash trees/node_lock/exp/run_node_lock.sh tsan     ThreadSanitizer (5방식 x 3회)
set -e
cd "$(dirname "$0")/../../.."
H=bin/tree_bench; R=results
NL=node_lock,node_lock_pn,node_lock_tas,node_lock_ttas,node_lock_backoff
T=1,2,4,6,8,12
mkdir -p $R

if [ "$1" = "tsan" ]; then
  TSAN=1 bash scripts/build.sh
  for i in 1 2 3; do for m in ${NL//,/ }; do
    bin/tree_bench_tsan data/tokens_code.bin --mode=$m --sched=phase --threads=4 --b=32 --n_cached=200 \
      --steps=10 --repeat=1 --ref=0 > $R/nl_tsan_$m.txt 2>&1 || true
    echo "run $i $m : $(grep -c 'WARNING: ThreadSanitizer' $R/nl_tsan_$m.txt) warnings"
  done; done
  exit 0
fi

bash scripts/build.sh > /dev/null
for D in code chat; do $H data/tokens_$D.bin --quick --mode=$NL --threads=1,4,12 >> $R/nl_check.txt; done
$H data/tokens_code.bin --quick --evict=2 --mode=$NL --threads=4 >> $R/nl_check.txt
grep "CHECK SUMMARY" $R/nl_check.txt
[ "$1" = "quick" ] && exit 0

for D in code chat; do
  $H data/tokens_$D.bin --mode=serial,global_lock,node_lock,node_lock_pn --sched=phase --threads=$T \
     --b=256 --n_cached=10000 --repeat=3 --csv=$R/nl_main.csv >> $R/nl_main.txt
  $H data/tokens_$D.bin --mode=node_lock,node_lock_tas,node_lock_ttas,node_lock_backoff --sched=phase --threads=$T \
     --b=256 --n_cached=10000 --repeat=3 --csv=$R/nl_locks.csv >> $R/nl_locks.txt
done
$H data/tokens_code.bin --mode=node_lock,node_lock_tas,node_lock_ttas,node_lock_backoff --sched=phase \
   --threads=$(nproc),16,24,32 --b=256 --n_cached=10000 --repeat=3 --csv=$R/nl_oversub.csv >> $R/nl_oversub.txt
for B in 64 256 512; do for N in 1000 10000; do
  $H data/tokens_code.bin --mode=global_lock,node_lock,node_lock_ttas --sched=phase --threads=1,4,8 \
     --b=$B --n_cached=$N --repeat=3 --csv=$R/nl_size.csv >> $R/nl_size.txt
done; done
$H data/tokens_code.bin --mode=global_lock,node_lock,node_lock_ttas --sched=phase --threads=1,4,8 \
   --b=256 --n_cached=10000 --evict=2 --repeat=3 --csv=$R/nl_evict.csv >> $R/nl_evict.txt
g++ -O2 -std=c++20 -pthread -I. trees/node_lock/exp/nl_mem.cpp third_party/arctic/suffix_tree.cc \
   trees/node_lock/st_node_lock_{mutex,tas,ttas,backoff}.cc -o bin/nl_mem
for D in code chat; do bin/nl_mem data/tokens_$D.bin 10000 >> $R/nl_mem.txt; done
cat $R/nl_mem.txt
echo done
