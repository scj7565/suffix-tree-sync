"""node_lock 실험 그래프.  python trees/node_lock/exp/plot_node_lock.py [results 폴더]
입력: results/nl_main.csv, nl_locks.csv, nl_oversub.csv (run_node_lock 결과)
출력: results/nl_fig_*.png 와 요약표 results/nl_summary.txt
필요: pip install matplotlib
"""
import csv
import os
import sys
from collections import defaultdict

import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt
from matplotlib import font_manager

# 한글 글꼴: Windows 맑은 고딕 > macOS 애플고딕 > Linux 나눔고딕. 없으면 영어로 그린다.
_have = {f.name for f in font_manager.fontManager.ttflist}
KOR_FONT = next((f for f in ("Malgun Gothic", "AppleGothic", "NanumGothic", "Noto Sans CJK KR", "Noto Sans CJK JP") if f in _have), None)
KO = KOR_FONT is not None
if KO:
    plt.rcParams["font.family"] = KOR_FONT
plt.rcParams["axes.unicode_minus"] = False   # 한글 글꼴에서 마이너스 기호 깨짐 방지

R = sys.argv[1] if len(sys.argv) > 1 else os.path.join(os.path.dirname(__file__), "..", "..", "..", "results")

# 방식마다 색을 고정 (그래프가 달라도 같은 방식 = 같은 색)
COLOR = {
    "serial": "#52514e", "global_lock": "#2a78d6", "node_lock": "#eb6834",
    "node_lock_pn": "#1baf7a", "node_lock_tas": "#e87ba4", "node_lock_ttas": "#6250d6",
    "node_lock_backoff": "#eda100",
}
MARK = {"serial": "s", "global_lock": "D", "node_lock": "o", "node_lock_pn": "^",
        "node_lock_tas": "v", "node_lock_ttas": "P", "node_lock_backoff": "X"}
LABEL = {"serial": "serial (순차 원본)", "global_lock": "global_lock (전체 락 1개)",
         "node_lock": "node_lock (노드+자식, Mutex)", "node_lock_pn": "node_lock_pn (부모+노드, Mutex)",
         "node_lock_tas": "TAS 스핀락", "node_lock_ttas": "TTAS 스핀락", "node_lock_backoff": "TTAS+백오프"} if KO else {
         "serial": "serial", "global_lock": "global_lock", "node_lock": "node_lock (NC, mutex)",
         "node_lock_pn": "node_lock_pn (PN, mutex)", "node_lock_tas": "TAS", "node_lock_ttas": "TTAS",
         "node_lock_backoff": "TTAS+backoff"}
T = (lambda ko, en: ko) if KO else (lambda ko, en: en)

plt.rcParams.update({"font.size": 10, "axes.spines.top": False, "axes.spines.right": False,
                     "axes.grid": True, "grid.color": "#e6e5e0", "grid.linewidth": 0.6,
                     "lines.linewidth": 2, "lines.markersize": 6})


def load(name):
    p = os.path.join(R, name)
    if not os.path.exists(p):
        print("skip (없음):", p)
        return []
    with open(p, encoding="utf-8") as f:
        return [r for r in csv.DictReader(f) if r.get("step_ms") not in (None, "", "nan")]


def series(rows, data, metric, f=float):
    """mode -> sorted [(threads, value)]  (같은 조건이 여러 번 있으면 마지막 값)"""
    s = defaultdict(dict)
    for r in rows:
        if data in r["data"] and r["sched"] == "phase":
            s[r["mode"]][int(r["threads"])] = f(r) if callable(f) and f is not float else float(r[metric])
    return {m: sorted(v.items()) for m, v in s.items()}


def contention(r):
    a, b = float(r["extra0"]), float(r["extra1"])
    return 100.0 * b / a if a else 0.0


def panel(ax, s, title, ylabel, order, ref=None):
    for m in order:
        if m not in s:
            continue
        xs, ys = zip(*s[m])
        ax.plot(xs, ys, color=COLOR[m], marker=MARK[m], label=LABEL[m])
    ticks = sorted({x for m in order if m in s for x, _ in s[m]})
    if ticks:
        ax.set_xticks(ticks)
    if ref is not None:
        ax.axhline(ref, color="#9a9890", linewidth=1, linestyle="--")
    ax.set_title(title, loc="left", fontsize=10)
    ax.set_xlabel(T("스레드 수", "threads"))
    ax.set_ylabel(ylabel)
    ax.set_ylim(bottom=0)


def figure(rows, order, fname, suptitle):
    datas = sorted({r["data"] for r in rows})
    if not datas:
        return
    fig, axes = plt.subplots(len(datas), 3, figsize=(13, 3.6 * len(datas)), squeeze=False)
    for i, d in enumerate(datas):
        tag = d.replace("tokens_", "").replace(".bin", "")
        panel(axes[i][0], series(rows, d, "step_ms"),
              T(f"[{tag}] 스텝 시간 (ms, 낮을수록 좋음)", f"[{tag}] step time (ms, lower is better)"), "ms", order)
        panel(axes[i][1], series(rows, d, "ph_global_ms"),
              T(f"[{tag}] 전역 트리 갱신 단계 (ms)", f"[{tag}] global-tree update phase (ms)"), "ms", order)
        panel(axes[i][2], series(rows, d, None, contention),
              T(f"[{tag}] 락 경합률 (잡은 횟수 중 %)", f"[{tag}] contended locks (% of acquisitions)"), "%",
              [m for m in order if m.startswith("node_lock")])
    h, l = axes[0][0].get_legend_handles_labels()
    fig.legend(h, l, loc="upper center", ncol=len(l), frameon=False, bbox_to_anchor=(0.5, 1.0))
    fig.suptitle(suptitle, y=1.04, fontsize=12)
    fig.tight_layout()
    out = os.path.join(R, fname)
    fig.savefig(out, dpi=150, bbox_inches="tight")
    print("saved", out)


def summary(rows, out):
    """스레드 수별 전역 갱신 단계 속도 향상 (같은 데이터의 serial 1스레드 기준)"""
    base = {}
    for r in rows:
        if r["mode"] == "serial" and r["threads"] == "1":
            base[r["data"]] = float(r["ph_global_ms"])
    lines = ["data mode threads step_ms ph_global_ms glob_speedup_vs_serial1 lockwait% contended% retries 2a_upgrades"]
    for r in rows:
        b = base.get(r["data"])
        sp = f"{b / float(r['ph_global_ms']):.2f}" if b and float(r["ph_global_ms"]) > 0 else "-"
        lines.append(f"{r['data']} {r['mode']} {r['threads']} {float(r['step_ms']):.3f} "
                     f"{float(r['ph_global_ms']):.3f} {sp} {r['lockwait_pct']} {contention(r):.2f} "
                     f"{r['retries']} {r['extra2']}")
    with open(out, "w", encoding="utf-8") as f:
        f.write("\n".join(lines) + "\n")
    print("saved", out)


def tradeoff(rows, out):
    """보고서용 한 줄 요약: 얻은 것(속도) vs 잃은 것(1스레드 오버헤드, 추측 품질)
    속도 향상 % = (기준 시간 / 내 시간 - 1) x 100  → +면 빨라짐, -면 느려짐
    1스레드 비용 % = (내 1스레드 / serial 1스레드 - 1) x 100 → +면 그만큼 느려짐"""
    by = defaultdict(dict)   # (data, mode) -> threads -> row
    for r in rows:
        by[(r["data"], r["mode"])][int(r["threads"])] = r
    lines = []
    for (d, m), t in sorted(by.items()):
        if not m.startswith("node_lock"):
            continue
        s1 = by.get((d, "serial"), {}).get(1)
        if not s1:
            continue
        g0, st0 = float(s1["ph_global_ms"]), float(s1["step_ms"])
        bt = min(t, key=lambda k: float(t[k]["ph_global_ms"]))
        b = t[bt]
        gl = by.get((d, "global_lock"), {}).get(bt)
        one = t.get(1)
        lines.append(
            f"[{d}] {m}: 전역 갱신 속도 {100 * (g0 / float(b['ph_global_ms']) - 1):+.1f}% "
            f"(serial 1스레드 대비, {bt}스레드), 스텝 전체 속도 {100 * (st0 / float(b['step_ms']) - 1):+.1f}%"
            + (f", 같은 스레드 global_lock 대비 갱신 {100 * (float(gl['ph_global_ms']) / float(b['ph_global_ms']) - 1):+.1f}%" if gl else "")
            + (f" | 대가: 1스레드 갱신 시간 {100 * (float(one['ph_global_ms']) / g0 - 1):+.1f}%" if one else "")
            + f", 수락 길이 차이 {float(b['acc_diff_pct']):+.2f}%, vLLM 순서 일치 {b['same_as_vllm_order_pct']}%")
    with open(out, "w", encoding="utf-8") as f:
        f.write("\n".join(lines) + "\n")
    print("saved", out)
    print("\n".join(lines))


main = load("nl_main.csv")
locks = load("nl_locks.csv")
over = load("nl_oversub.csv")
figure(main, ["serial", "global_lock", "node_lock_pn", "node_lock"], "nl_fig_main.png",
       T("node_lock과 기준 방식 비교 (phase 실행 순서)", "node_lock vs baselines (phase schedule)"))
figure(locks, ["node_lock", "node_lock_tas", "node_lock_ttas", "node_lock_backoff"], "nl_fig_locks.png",
       T("락 종류 비교 (같은 노드+자식 규칙)", "Lock type comparison (same NC rule)"))
figure(over, ["node_lock", "node_lock_tas", "node_lock_ttas", "node_lock_backoff"], "nl_fig_oversub.png",
       T("코어 수보다 스레드가 많을 때", "More threads than cores"))
if main:
    summary(main + locks, os.path.join(R, "nl_summary.txt"))
    base = [r for r in main if r["mode"] in ("serial", "global_lock")]
    tradeoff(main + [r for r in locks if r["mode"] != "node_lock"], os.path.join(R, "nl_tradeoff.txt"))
