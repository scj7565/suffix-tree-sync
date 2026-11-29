@echo off
chcp 65001 >nul
rem node_lock 담당 실험 (Windows cmd). 먼저 scripts\build.bat
rem 사용:  trees\node_lock\exp\run_node_lock.bat          (전체, 약 30~60분)
rem        trees\node_lock\exp\run_node_lock.bat quick    (검사만, 2~3분)
rem 결과:  results\nl_*.csv (그래프용), results\nl_*.txt (읽기용)
rem 그래프: python trees\node_lock\exp\plot_node_lock.py
cd /d "%~dp0..\..\.."
set H=bin\tree_bench.exe
set R=results
set NL=node_lock,node_lock_pn,node_lock_tas,node_lock_ttas,node_lock_backoff
set T=1,2,4,6,8,12
if not exist %R% mkdir %R%

rem 0) 정확성: 모든 node_lock 방식이 serial 과 같은지 (FAIL 0 이어야 측정 의미가 있음)
for %%D in (code chat) do %H% data\tokens_%%D.bin --quick --mode=%NL% --threads=1,4,12 >> %R%\nl_check.txt
%H% data\tokens_code.bin --quick --evict=2 --mode=%NL% --threads=4 >> %R%\nl_check.txt
findstr /C:"CHECK SUMMARY" %R%\nl_check.txt
if /I "%1"=="quick" goto :end

rem 1) 기준 대비 + 락 규칙 비교 (PN: 부모+노드 / NC: 노드+자식), Mutex
for %%D in (code chat) do %H% data\tokens_%%D.bin --mode=serial,global_lock,node_lock,node_lock_pn --sched=phase --threads=%T% --b=256 --n_cached=10000 --repeat=3 --csv=%R%\nl_main.csv >> %R%\nl_main.txt

rem 2) 락 종류 4가지 (같은 NC 규칙)
for %%D in (code chat) do %H% data\tokens_%%D.bin --mode=node_lock,node_lock_tas,node_lock_ttas,node_lock_backoff --sched=phase --threads=%T% --b=256 --n_cached=10000 --repeat=3 --csv=%R%\nl_locks.csv >> %R%\nl_locks.txt

rem 3) 코어 수보다 스레드가 많을 때 (스핀락이 무너지는지). 내 PC 논리 코어 수 = %NUMBER_OF_PROCESSORS%
%H% data\tokens_code.bin --mode=node_lock,node_lock_tas,node_lock_ttas,node_lock_backoff --sched=phase --threads=%NUMBER_OF_PROCESSORS%,16,24,32 --b=256 --n_cached=10000 --repeat=3 --csv=%R%\nl_oversub.csv >> %R%\nl_oversub.txt

rem 4) 배치 크기 / 트리 크기에 따른 변화
for %%B in (64 256 512) do for %%N in (1000 10000) do %H% data\tokens_code.bin --mode=global_lock,node_lock,node_lock_ttas --sched=phase --threads=1,4,8 --b=%%B --n_cached=%%N --repeat=3 --csv=%R%\nl_size.csv >> %R%\nl_size.txt

rem 5) 삭제가 섞일 때 (삭제는 1스레드, 갱신만 병렬)
%H% data\tokens_code.bin --mode=global_lock,node_lock,node_lock_ttas --sched=phase --threads=1,4,8 --b=256 --n_cached=10000 --evict=2 --repeat=3 --csv=%R%\nl_evict.csv >> %R%\nl_evict.txt

rem 6) 메모리 비용 (노드마다 락을 넣은 대가)
if not exist bin\nl_mem.exe g++ -O2 -std=c++20 -I. trees\node_lock\exp\nl_mem.cpp third_party\arctic\suffix_tree.cc trees\node_lock\st_node_lock_mutex.cc trees\node_lock\st_node_lock_tas.cc trees\node_lock\st_node_lock_ttas.cc trees\node_lock\st_node_lock_backoff.cc -o bin\nl_mem.exe
for %%D in (code chat) do bin\nl_mem.exe data\tokens_%%D.bin 10000 >> %R%\nl_mem.txt
type %R%\nl_mem.txt

:end
echo done
