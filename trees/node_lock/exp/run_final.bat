@echo off
chcp 65001 >nul
rem 최종 통합 측정 (node_lock 담당). 4방식이 main 에 합쳐진 뒤 한 PC 에서 돌린다.
rem 먼저: git pull  ->  scripts\build.bat
rem 사용:  trees\node_lock\exp\run_final.bat          (전체, 약 1~2시간)
rem        trees\node_lock\exp\run_final.bat quick    (등록된 모든 방식 검사만, 약 3분)
rem 결과:  results\final_*.csv / final_*.txt
rem 측정 전: 고성능 전원, 충전기 연결, 브라우저·게임 런처 종료, 이 PC 의 CPU 이름·코어 수 기록
cd /d "%~dp0..\..\.."
set H=bin\tree_bench.exe
set R=results
if not exist %R% mkdir %R%

echo === 등록된 방식
%H% --list

rem 0) 정확성: 등록된 모든 방식이 serial 과 같은지. FAIL 0 이 아니면 측정하지 말 것
for %%D in (code chat) do %H% data\tokens_%%D.bin --quick --mode=all --threads=1,4,12 >> %R%\final_check.txt
%H% data\tokens_code.bin --quick --mode=all --evict=2 --threads=4 >> %R%\final_check.txt
findstr /C:"CHECK SUMMARY" /C:"FAIL" %R%\final_check.txt
if /I "%1"=="quick" goto :end

rem 1) 방식 전체 비교: phase 순서 (갱신 전부 -> 추측 전부)
for %%D in (code chat) do %H% data\tokens_%%D.bin --mode=all --sched=phase --threads=1,2,4,6,8,12 --b=256 --n_cached=10000 --repeat=3 --csv=%R%\final_phase.csv >> %R%\final_phase.txt

rem 2) 읽기와 쓰기가 섞일 때 (mixed 를 지원하는 방식만 측정되고 나머지는 skipped)
for %%D in (code chat) do %H% data\tokens_%%D.bin --mode=all --sched=mixed --threads=1,2,4,8,12 --b=256 --n_cached=10000 --repeat=3 --csv=%R%\final_mixed.csv >> %R%\final_mixed.txt

rem 3) 삭제가 섞일 때 (스텝마다 응답 2개 삭제)
for %%D in (code chat) do %H% data\tokens_%%D.bin --mode=all --sched=phase --threads=1,4,8 --b=256 --n_cached=10000 --evict=2 --repeat=3 --csv=%R%\final_evict.csv >> %R%\final_evict.txt

rem 4) 배치 크기 영향
for %%B in (64 256 512) do %H% data\tokens_code.bin --mode=all --sched=phase --threads=1,4,8 --b=%%B --n_cached=10000 --repeat=3 --csv=%R%\final_batch.csv >> %R%\final_batch.txt

:end
echo done
