@echo off
chcp 65001 >nul
rem 전 방식 통합 측정 (lazy 담당). 먼저 scripts\build.bat
rem   scripts\run_all.bat          전체 측정 (방식 4개 약 40분, 6개 약 60분)
rem   scripts\run_all.bat quick    스크립트가 끝까지 도는지 확인하는 작은 설정 (1분 안팎)
rem 측정 기준: README 5장 기본값 (b=256, n_cached=10000, steps=100, repeat=3, threads 1~12, phase)
rem           삭제 수는 baseline.bat 과 같은 0·1·2 (실제 vLLM 은 스텝마다 1개 안팎으로 추정)
rem           삭제 8 은 "삭제가 많을 때" 부하 시험으로 따로 잰다 (본 측정과 섞지 않음)
rem 결과 (results\, P = all 또는 quick)
rem   P_info.txt              시작·끝 시각, git 커밋, 설정, 등록된 방식
rem   P_check.txt             1) 정확성 검사 (--quick, 측정하는 방식: 기본 / 삭제 2 / 12스레드)
rem   P_scale.csv / .txt      2) 본 측정: 스레드 수별 속도 (phase, 데이터 2개 x 삭제 0·1·2)
rem   P_stress.csv / .txt     3) 부하 시험: 삭제 8 (phase, 스레드 1·4·8·12)
rem   P_mixed.csv / .txt      4) 읽기·쓰기가 섞일 때 (mixed, 삭제 0. read_with_update 가 없는 방식은 측정 틀이 건너뜀)
rem   P_batch.csv / .txt      5) 배치 크기 영향 (code, phase, 삭제 0, b=64·256·512, 스레드 1·4·8. 본 측정과 섞지 않음)
rem 그래프: python scripts\plot.py   (all_*.csv 를 읽어 results\plots\ 에 저장)
rem 방식: 기본은 비교 대상 6개 (node_lock 의 락 종류·규칙 변형은 run_node_lock.bat 에서 따로 비교)
rem       다른 방식을 재려면 먼저  set RUN_MODES=serial,global_lock,lazy  (전부는 set RUN_MODES=all)
rem 같은 P 로 다시 돌리면 이전 결과는 .bak 으로 옮긴다 (CSV 는 이어 쓰기라 섞이지 않게).
setlocal enabledelayedexpansion
cd /d "%~dp0.."
set H=bin\tree_bench.exe
set R=results
if not exist %H% (
  echo [ERROR] %H% 가 없음. 먼저 scripts\build.bat
  exit /b 1
)
if not exist %R% mkdir %R%

rem ---------------------------------------------------------------- 설정
set P=all
set THREADS=1,2,4,6,8,12
set EVICTS=0 1 2
set STRESS_EVICT=8
set STRESS_THREADS=1,4,8,12
set MIXTH=1,2,4,6,12
set B=256
set N=10000
set STEPS=100
set REPEAT=3
set BATCHES=64 256 512
set BATCH_THREADS=1,4,8
if /i "%~1"=="quick" (
  set P=quick
  set THREADS=1,4
  set EVICTS=0 1
  set STRESS_EVICT=4
  set STRESS_THREADS=1,4
  set MIXTH=1,4
  set B=32
  set N=300
  set STEPS=20
  set REPEAT=1
  set BATCHES=16 32
  set BATCH_THREADS=1,4
)
set MODES=serial,global_lock,subtree_lock,node_lock,optimistic,lazy
if defined RUN_MODES set MODES=%RUN_MODES%

rem 이전 결과 보관
for %%f in (%P%_info.txt %P%_check.txt %P%_scale.csv %P%_scale.txt %P%_stress.csv %P%_stress.txt %P%_mixed.csv %P%_mixed.txt %P%_batch.csv %P%_batch.txt) do (
  if exist %R%\%%f move /y %R%\%%f %R%\%%f.bak >nul
)

set INFO=%R%\%P%_info.txt
> %INFO% echo run_all %P%   start %date% %time%
for /f %%v in ('git rev-parse --short HEAD 2^>nul') do >> %INFO% echo git commit %%v
>> %INFO% echo settings: modes=%MODES% threads=%THREADS% evict=%EVICTS% stress_evict=%STRESS_EVICT% stress_threads=%STRESS_THREADS% mixed_threads=%MIXTH% b=%B% n_cached=%N% steps=%STEPS% repeat=%REPEAT%
>> %INFO% echo batch settings: data=code evict=0 batches=%BATCHES% batch_threads=%BATCH_THREADS%
%H% --list >> %INFO%
type %INFO%

rem ---------------------------------------------------------------- 1) 정확성
echo.
echo === 1/5 정확성 검사 (--quick: 기본, 삭제 2, 12스레드)   %time%
set CHECK_FAIL=0
for %%D in (code chat) do for %%X in ("" "--evict=2" "--threads=12") do (
  >> %R%\%P%_check.txt echo ===== %%D %%~X
  %H% data\tokens_%%D.bin --quick --mode=%MODES% %%~X >> %R%\%P%_check.txt 2>&1
  if errorlevel 1 set CHECK_FAIL=1
)
findstr /c:"CHECK SUMMARY" /c:"thr: FAIL" %R%\%P%_check.txt

rem ---------------------------------------------------------------- 2) 본 측정 (phase)
echo.
echo === 2/5 스레드 수별 속도 (phase, 삭제 %EVICTS%)   %time%
for %%D in (code chat) do for %%E in (%EVICTS%) do (
  echo   %%D evict=%%E   !time!
  %H% data\tokens_%%D.bin --mode=%MODES% --sched=phase --threads=%THREADS% --b=%B% --n_cached=%N% --steps=%STEPS% --repeat=%REPEAT% --evict=%%E --csv=%R%\%P%_scale.csv >> %R%\%P%_scale.txt 2>&1
)

rem ---------------------------------------------------------------- 3) 부하 시험 (삭제가 많을 때)
echo.
echo === 3/5 부하 시험 (phase, 삭제 %STRESS_EVICT%)   %time%
for %%D in (code chat) do (
  echo   %%D evict=%STRESS_EVICT%   !time!
  %H% data\tokens_%%D.bin --mode=%MODES% --sched=phase --threads=%STRESS_THREADS% --b=%B% --n_cached=%N% --steps=%STEPS% --repeat=%REPEAT% --evict=%STRESS_EVICT% --csv=%R%\%P%_stress.csv >> %R%\%P%_stress.txt 2>&1
)

rem ---------------------------------------------------------------- 4) mixed
echo.
echo === 4/5 읽기·쓰기 섞기 (mixed)   %time%
for %%D in (code chat) do (
  echo   %%D   !time!
  %H% data\tokens_%%D.bin --mode=%MODES% --sched=mixed --threads=%MIXTH% --b=%B% --n_cached=%N% --steps=%STEPS% --repeat=%REPEAT% --evict=0 --csv=%R%\%P%_mixed.csv >> %R%\%P%_mixed.txt 2>&1
)

rem ---------------------------------------------------------------- 5) 배치 크기 영향
echo.
echo === 5/5 batch size (phase, evict 0, b = %BATCHES%)   %time%
for %%B in (%BATCHES%) do (
  echo   b=%%B   !time!
  %H% data\tokens_code.bin --mode=%MODES% --sched=phase --threads=%BATCH_THREADS% --b=%%B --n_cached=%N% --steps=%STEPS% --repeat=%REPEAT% --evict=0 --csv=%R%\%P%_batch.csv >> %R%\%P%_batch.txt 2>&1
)

>> %INFO% echo end %date% %time%
echo.
echo done   %time%   결과: %R%\%P%_*.csv, %R%\%P%_*.txt   그래프: python scripts\plot.py
if "!CHECK_FAIL!"=="1" (
  echo [WARN] 정확성 검사에 FAIL 이 있음 → %R%\%P%_check.txt 확인. 그 방식의 속도 숫자는 믿을 수 없음
  exit /b 1
)
exit /b 0
