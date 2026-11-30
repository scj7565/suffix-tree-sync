"""run_all.bat 결과(CSV)로 그래프와 요약표를 만든다. 담당: lazy

  python scripts/plot.py                              # results/all_{scale,stress,mixed,batch}.csv
  python scripts/plot.py results/quick_scale.csv      # CSV 파일을 직접 지정 (여러 개 가능)
  python scripts/plot.py --out results/plots --at 8   # 출력 폴더, 그래프 3·5 의 스레드 수

필요: pip install pandas matplotlib

출력 (--out 폴더)
  1_step_ms.png      스레드 수 -> 스텝 시간 (행 = 데이터, 열 = 스텝당 삭제 수). 대표 결과
  2_speedup.png      스레드 수 -> serial 1스레드 대비 속도 향상
  3_breakdown.png    --at 스레드에서 단계별 시간 (개인 갱신, 전역 갱신, 삭제, 추측, 마무리) 누적 막대
  4_lockwait.png     스레드 수 -> 락을 기다린 시간의 비율
  5_evict.png        스텝당 삭제 수 -> --at 스레드의 스텝 시간 (부하 시험 단계는 따로 표시)
  6_mixed.png        스레드 수 -> mixed 실행 순서의 스텝 시간 (mixed CSV 가 있을 때)
  7_batch.png        배치 크기 -> 스텝 시간 (열 = 스레드 수, batch CSV 가 있을 때)
  summary.md         방식별 1스레드 시간, 가장 짧은 시간과 그때의 스레드 수, serial 1스레드 대비 속도 향상

파일 이름에 "stress" 가 있는 CSV (run_all.bat 3단계: 스텝당 삭제가 많음)는 부하 시험이다.
그래프 1~4 에서는 빼고, 그래프 5 와 요약표에만 부하 시험이라고 표시해 넣는다.
파일 이름에 "batch" 가 있는 CSV (run_all.bat 5단계: 배치 크기 바꾸기)는 그래프 7 에만 쓴다.

같은 조건(데이터, 방식, 실행 순서, 스레드 수, 설정)이 여러 번 있으면 마지막 줄을 쓴다 (다시 잰 값).
방식마다 모든 그래프에서 색과 모양이 같다 (MODE_STYLE). 목록에 없는 방식은 남는 색을 받는다.
한글 글꼴이 없으면 그래프를 영어로 그린다.
"""
import argparse
import pathlib
import sys

try:
    import matplotlib
    matplotlib.use("Agg")
    import matplotlib.pyplot as plt
    import pandas as pd
    from matplotlib import font_manager
except ImportError:
    sys.exit("pandas and matplotlib are required:  pip install pandas matplotlib")

ROOT = pathlib.Path(__file__).resolve().parent.parent

# ---------------------------------------------------------------- 모양 (node_lock 실험 그래프와 같은 형식)
# 한글 글꼴: Windows 맑은 고딕 > macOS 애플고딕 > Linux 나눔고딕. 없으면 영어로 그린다.
_installed = {f.name for f in font_manager.fontManager.ttflist}
KOREAN_FONT = next((f for f in ("Malgun Gothic", "AppleGothic", "NanumGothic", "Noto Sans CJK KR",
                                "Noto Sans CJK JP") if f in _installed), None)
if KOREAN_FONT:
    plt.rcParams["font.family"] = KOREAN_FONT
plt.rcParams["axes.unicode_minus"] = False   # 한글 글꼴에서 마이너스 기호 깨짐 방지
plt.rcParams.update({"font.size": 10, "axes.spines.top": False, "axes.spines.right": False,
                     "axes.grid": True, "grid.color": "#e6e5e0", "grid.linewidth": 0.6,
                     "axes.axisbelow": True, "lines.linewidth": 2, "lines.markersize": 6})


def korean_or_english(korean, english):
    return korean if KOREAN_FONT else english


# 방식마다 색과 모양을 고정 (그래프가 달라도 같은 방식 = 같은 색). serial·global_lock·node_lock 은 node_lock 그래프와 같다.
MODE_STYLE = {
    "serial": ("#52514e", "s"), "global_lock": ("#2a78d6", "D"), "subtree_lock": ("#b3202a", "^"),
    "node_lock": ("#eb6834", "o"), "optimistic": ("#9a9a00", "v"), "lazy": ("#0f9fb5", "P"),
}
EXTRA_STYLE = [("#1baf7a", "X"), ("#e87ba4", "*")]   # 목록에 없는 방식에 이름순으로 배정
KNOWN_MODES = list(MODE_STYLE)
MODE_LABEL = {
    "serial": "serial (전역 갱신 1스레드)", "global_lock": "global_lock (전체 락 1개)",
    "subtree_lock": "subtree_lock (서브트리별 락)", "node_lock": "node_lock (노드+자식, Mutex)",
    "optimistic": "optimistic (읽은 뒤 잠그고 확인)", "lazy": "lazy (삭제 미루기)",
}
# 단계는 실행 순서가 정해져 있어 파란색 하나를 옅은 색에서 진한 색으로 쓴다
PHASES = ["ph_local_ms", "ph_global_ms", "ph_remove_ms", "ph_spec_ms", "ph_end_ms"]
PHASE_COLORS = ["#84b9f3", "#519ced", "#257de0", "#1b64be", "#0e3d7e"]
TEXT2 = "#52514e"
KEY = ["data", "mode", "sched", "threads", "B", "N_CACHED", "STEPS", "EVICT", "local_par"]
PANEL_WIDTH = 4.3        # 칸 하나의 너비 (인치)
MIN_FIGURE_WIDTH = 8.6   # 칸이 적어도 범례가 잘리지 않는 너비 (인치)

L = {
    "threads": korean_or_english("스레드 수", "threads"),
    "step_ms": korean_or_english("스텝 시간 (ms, 낮을수록 좋음)", "step time (ms, lower is better)"),
    "speedup": korean_or_english("serial 1스레드 대비 배수 (높을수록 좋음)", "x vs serial 1 thread"),
    "times": korean_or_english("×", "x"),
    "lockwait": korean_or_english("락 대기 비율 (%)", "lock wait (%)"),
    "evict": korean_or_english("스텝당 삭제 답변 수", "responses evicted per step"),
    "stress": korean_or_english("부하 시험", "stress"),
    "phases": [korean_or_english("개인 트리 갱신", "local tree update"),
               korean_or_english("전역 트리 갱신", "global tree update"),
               korean_or_english("삭제", "remove"),
               korean_or_english("추측", "speculate"),
               korean_or_english("마무리 (스텝 정리)", "end (step cleanup)")],
    "t1": korean_or_english("스레드 수별 스텝 시간 (phase 실행 순서)", "Step time vs threads (phase)"),
    "t2": korean_or_english("속도 향상 (serial 1스레드 = 1)", "Speedup (serial 1 thread = 1)"),
    "t3": korean_or_english("{t}스레드의 단계별 시간", "Time per phase at {t} threads"),
    "t4": korean_or_english("락 대기 비율", "Lock wait"),
    "t5": korean_or_english("{t}스레드의 삭제 수별 스텝 시간", "Step time vs evictions at {t} threads"),
    "t6": korean_or_english("읽기·쓰기가 섞일 때 (mixed 실행 순서)", "Reads and writes mixed (mixed)"),
    "t7": korean_or_english("배치 크기별 스텝 시간 (phase 실행 순서)", "Step time vs batch size (phase)"),
    "evict_n": korean_or_english("삭제 {e}", "evict {e}"),
    "batch": korean_or_english("배치 크기 (b)", "batch size (b)"),
    "threads_n": korean_or_english("{t}스레드", "{t} threads"),
    "note3": korean_or_english("삭제를 전역 갱신 단계 안에서 처리하는 방식(par_remove=true)은 삭제 시간이 '전역 트리 갱신'에 들어갑니다.",
               "Modes with caps par_remove=true run removals inside the global update phase, "
               "so their removal time is counted in 'global tree update'."),
}


def figure_size(columns, rows, panel_height):
    return max(PANEL_WIDTH * columns, MIN_FIGURE_WIDTH), panel_height * rows + 1.0


def panel_title(ax, name, what):
    ax.set_title(f"[{name}] {what}", loc="left", fontsize=10)


def mode_styles(modes):
    """방식 -> (색, 점 모양, 선 모양). 알려진 방식은 정해진 값, 나머지는 남는 값을 이름순으로 받는다."""
    order = [m for m in KNOWN_MODES if m in modes] + sorted(m for m in modes if m not in KNOWN_MODES)
    free = list(EXTRA_STYLE)
    styles = {}
    for m in order:
        if m in MODE_STYLE:
            styles[m] = (*MODE_STYLE[m], "-")
        elif free:
            styles[m] = (*free.pop(0), "-")
        else:   # 색이 모자라면 새 색을 만들지 않고 회색 점선 (그릴 방식을 줄이는 편이 낫다)
            print(f"[WARN] more than {len(MODE_STYLE) + len(EXTRA_STYLE)} modes: '{m}' is drawn as a gray dashed line")
            styles[m] = ("#9c9c9c", "x", "--")
    return order, styles


def load(paths):
    frames = []
    for p in paths:
        p = pathlib.Path(p)
        if not p.exists():
            continue
        df = pd.read_csv(p)
        df["stress"] = "stress" in p.name
        df["batch"] = "batch" in p.name
        frames.append(df)
    if not frames:
        return None
    df = pd.concat(frames, ignore_index=True)
    df["data"] = df["data"].astype(str).str.replace(r"^tokens_", "", regex=True).str.replace(r"\.bin$", "", regex=True)
    # 다시 잰 조건은 마지막 값을 쓴다. "batch" 를 비교 항목에 넣어, 배치 크기 측정이
    # 설정이 같은 본 측정 줄을 덮어쓰지 않게 한다.
    df = df.drop_duplicates(subset=KEY + ["batch"], keep="last")
    return df


def mode_handles(order, styles):
    return [plt.Line2D([], [], color=styles[m][0], marker=styles[m][1], linestyle=styles[m][2]) for m in order]


def mode_labels(order):
    return [MODE_LABEL.get(m, m) if KOREAN_FONT else m for m in order]


def finish(fig, title, handles, labels, out, note=None):
    """위에서부터 제목, 범례, 그래프 순서로 놓고 저장한다. 여백은 인치 단위로 고정."""
    width, height = fig.get_size_inches()
    item_inches = 0.6 + max(len(label) for label in labels) * 0.1   # 범례 한 칸의 대략적인 너비
    columns = max(1, min(len(labels), int(width // item_inches)))
    legend_rows = -(-len(labels) // columns)
    columns = -(-len(labels) // legend_rows)   # 줄마다 개수가 고르게 되도록 다시 나눔
    top_in = 0.55 + 0.25 * legend_rows   # 제목 + 범례 높이 (인치)
    bottom_in = 0.35 if note else 0.0
    heading = fig.suptitle(title, y=1 - 0.1 / height, fontsize=12, va="top")
    legend = fig.legend(handles, labels, loc="upper center", ncol=columns, frameon=False,
                        bbox_to_anchor=(0.5, 1 - 0.4 / height))
    for artist in (heading, legend):
        artist.set_in_layout(False)   # 위 여백은 아래에서 직접 잡으므로 자동 배치에서 한 번 더 빼지 않게 함
    outside = [heading, legend]   # 저장 범위에 꼭 넣을 것
    if note:
        outside.append(fig.text(0.01, 0.08 / height, note, fontsize=8.5, color=TEXT2, ha="left", va="bottom"))
    fig.tight_layout(rect=(0, bottom_in / height, 1, 1 - top_in / height))
    fig.savefig(out, dpi=150, bbox_inches="tight", bbox_extra_artists=outside)
    plt.close(fig)
    print("saved", out)


def grid_figure(df, value, what, unit, title, order, styles, out, transform=None, hline=None):
    """행 = 데이터, 열 = 삭제 수, 선 = 방식, 가로축 = 스레드 수."""
    datas, evicts = sorted(df["data"].unique()), sorted(df["EVICT"].unique())
    fig, axes = plt.subplots(len(datas), len(evicts), figsize=figure_size(len(evicts), len(datas), 3.6),
                             squeeze=False)
    for r, d in enumerate(datas):
        row_max = 0.0
        for c, e in enumerate(evicts):
            ax = axes[r][c]
            sub = df[(df["data"] == d) & (df["EVICT"] == e)]
            for m in order:
                s = sub[sub["mode"] == m].sort_values("threads")
                if s.empty:
                    continue
                y = transform(s, sub) if transform else s[value]
                if y is None:
                    continue
                col, mk, ls = styles[m]
                ax.plot(s["threads"], y, color=col, marker=mk, linestyle=ls)
                row_max = max(row_max, float(pd.Series(y).max()))
            if hline is not None:
                ax.axhline(hline, color="#9a9890", linewidth=1, linestyle="--")
            ax.set_xticks(sorted(sub["threads"].unique()))
            panel_title(ax, d, f"{L['evict_n'].format(e=e)} · {what}")
            ax.set_xlabel(L["threads"])
            ax.set_ylabel(unit)
        top = max(row_max, hline or 0) * 1.08 or 1.0
        for c in range(len(evicts)):   # 삭제 수끼리 바로 비교되도록 한 행은 같은 눈금
            axes[r][c].set_ylim(0, top)
    finish(fig, title, mode_handles(order, styles), mode_labels(order), out)


def pick_threads(df, want):
    ts = sorted(df["threads"].unique())
    below = [t for t in ts if t <= want]
    return below[-1] if below else ts[-1]


def breakdown_figure(df, at, order, out):
    datas, evicts = sorted(df["data"].unique()), sorted(df["EVICT"].unique())
    t = pick_threads(df, at)
    sub_all = df[df["threads"] == t]
    fig, axes = plt.subplots(len(datas), len(evicts), figsize=figure_size(len(evicts), len(datas), 3.8),
                             squeeze=False)
    for r, d in enumerate(datas):
        row_tops = []
        for c, e in enumerate(evicts):
            ax = axes[r][c]
            ax.grid(axis="x", visible=False)
            sub = sub_all[(sub_all["data"] == d) & (sub_all["EVICT"] == e)].set_index("mode")
            ms = [m for m in order if m in sub.index]
            bottom = [0.0] * len(ms)
            for p, col in zip(PHASES, PHASE_COLORS):
                vals = [float(sub.loc[m, p]) for m in ms]
                ax.bar(range(len(ms)), vals, bottom=bottom, color=col, width=0.7,
                       edgecolor="white", linewidth=1)   # 칸 사이를 흰 선으로 구분
                bottom = [b + v for b, v in zip(bottom, vals)]
            ax.set_xticks(range(len(ms)))
            ax.set_xticklabels(ms, rotation=30, ha="right")
            panel_title(ax, d, f"{L['evict_n'].format(e=e)} · {L['step_ms']}")
            ax.set_ylabel("ms")
            row_tops.append(max(bottom) if bottom else 0.0)
        for c in range(len(evicts)):
            axes[r][c].set_ylim(0, (max(row_tops) or 1.0) * 1.08)
    handles = [plt.Rectangle((0, 0), 1, 1, color=c) for c in PHASE_COLORS]
    finish(fig, L["t3"].format(t=t), handles, L["phases"], out, note=L["note3"])


def evict_figure(df, at, order, styles, out):
    datas = sorted(df["data"].unique())
    t = pick_threads(df[~df["stress"]] if (~df["stress"]).any() else df, at)
    sub_all = df[df["threads"] == t]
    if (df["stress"].any() and not sub_all["stress"].any()):
        print(f"[WARN] stress rows have no {t}-thread result; plot 5 shows the main levels only")
    if sub_all["EVICT"].nunique() < 2:
        print("skip", out, "(only one eviction level)")
        return
    stress_levels = set(sub_all.loc[sub_all["stress"], "EVICT"])
    fig, axes = plt.subplots(1, len(datas), figsize=figure_size(len(datas), 1, 3.8), squeeze=False)
    for c, d in enumerate(datas):
        ax = axes[0][c]
        sub = sub_all[sub_all["data"] == d]
        for m in order:
            s = sub[sub["mode"] == m].sort_values("EVICT")
            if s.empty:
                continue
            col, mk, ls = styles[m]
            ax.plot(s["EVICT"], s["step_ms"], color=col, marker=mk, linestyle=ls)
        ticks = sorted(sub["EVICT"].unique())
        ax.set_xticks(ticks)
        ax.set_xticklabels([f"{e}\n({L['stress']})" if e in stress_levels else str(e) for e in ticks])
        panel_title(ax, d, L["step_ms"])
        ax.set_xlabel(L["evict"])
        ax.set_ylabel("ms")
        ax.set_ylim(bottom=0)
    finish(fig, L["t5"].format(t=t), mode_handles(order, styles), mode_labels(order), out)


def batch_figure(df, order, styles, out):
    """행 = 데이터, 열 = 스레드 수, 선 = 방식, 가로축 = 배치 크기."""
    if df["B"].nunique() < 2:
        print("skip", out, "(only one batch size)")
        return
    datas, threads = sorted(df["data"].unique()), sorted(df["threads"].unique())
    fig, axes = plt.subplots(len(datas), len(threads), figsize=figure_size(len(threads), len(datas), 3.6),
                             squeeze=False)
    for r, d in enumerate(datas):
        for c, t in enumerate(threads):
            ax = axes[r][c]
            sub = df[(df["data"] == d) & (df["threads"] == t)]
            for m in order:
                s = sub[sub["mode"] == m].sort_values("B")
                if s.empty:
                    continue
                col, mk, ls = styles[m]
                ax.plot(s["B"], s["step_ms"], color=col, marker=mk, linestyle=ls)
            ax.set_xticks(sorted(sub["B"].unique()))
            panel_title(ax, d, f"{L['threads_n'].format(t=t)} · {L['step_ms']}")
            ax.set_xlabel(L["batch"])
            ax.set_ylabel("ms")
        top = float(df[df["data"] == d]["step_ms"].max()) * 1.08 or 1.0
        for c in range(len(threads)):   # 스레드 수끼리 바로 비교되도록 한 행은 같은 눈금
            axes[r][c].set_ylim(0, top)
    finish(fig, L["t7"], mode_handles(order, styles), mode_labels(order), out)


def speedup(s, sub):
    base = sub[(sub["mode"] == "serial") & (sub["threads"] == 1)]
    if base.empty:
        return None
    return float(base["step_ms"].iloc[0]) / s["step_ms"]


def summary(df, order, out):
    lines = ["| 데이터 | 삭제 수 | 방식 | 1스레드 ms | 최소 ms (스레드) | serial 1스레드 대비 | 락 대기 % (최소 ms 기록) |",
             "|---|---|---|---|---|---|---|"]
    for d in sorted(df["data"].unique()):
        for e in sorted(df["EVICT"].unique()):
            sub = df[(df["data"] == d) & (df["EVICT"] == e)]
            base = sub[(sub["mode"] == "serial") & (sub["threads"] == 1)]
            b = float(base["step_ms"].iloc[0]) if not base.empty else None
            for m in order:
                s = sub[sub["mode"] == m]
                if s.empty:
                    continue
                one = s[s["threads"] == 1]
                best = s.loc[s["step_ms"].idxmin()]
                one_ms = f"{float(one['step_ms'].iloc[0]):.3f}" if not one.empty else "-"
                x = f"x{b / best['step_ms']:.2f}" if b else "-"
                ev = f"{e} (부하 시험)" if bool(s["stress"].any()) else str(e)
                lines.append(f"| {d} | {ev} | {m} | {one_ms} | {best['step_ms']:.3f} ({int(best['threads'])}) | {x} | "
                             f"{best['lockwait_pct']:.1f} |")
    text = "\n".join(lines) + "\n"
    pathlib.Path(out).write_text(text, encoding="utf-8")
    print(text)
    print("saved", out)


def main():
    ap = argparse.ArgumentParser(description="Plots from run_all.bat results")
    ap.add_argument("csv", nargs="*", help="CSV files (default: results/all_{scale,stress,mixed,batch}.csv)")
    ap.add_argument("--out", default=str(ROOT / "results" / "plots"), help="output folder")
    ap.add_argument("--at", type=int, default=8,
                    help="thread count for the phase and eviction plots (falls back to the largest one below it)")
    a = ap.parse_args()
    paths = a.csv or [ROOT / "results" / "all_scale.csv", ROOT / "results" / "all_stress.csv",
                      ROOT / "results" / "all_mixed.csv", ROOT / "results" / "all_batch.csv"]
    df = load(paths)
    if df is None or df.empty:
        sys.exit(f"no CSV to read: {[str(p) for p in paths]}  (run scripts\\run_all.bat first)")
    out = pathlib.Path(a.out)
    out.mkdir(parents=True, exist_ok=True)
    order, styles = mode_styles(set(df["mode"]))
    batch = df[df["batch"] & (df["sched"] == "phase")]
    df = df[~df["batch"]]                      # 배치 크기 측정은 그래프 7 에만 쓴다

    ph_all = df[df["sched"] == "phase"]
    ph = ph_all[~ph_all["stress"]]             # 본 측정만 (부하 시험은 그래프 1~4 에서 뺀다)
    if ph.empty:
        ph = ph_all                            # 부하 시험 줄만 있으면 그것을 그린다
    if not ph.empty:
        grid_figure(ph, "step_ms", L["step_ms"], "ms", L["t1"], order, styles, out / "1_step_ms.png")
        if (ph["mode"] == "serial").any():
            grid_figure(ph, None, L["speedup"], L["times"], L["t2"], order, styles, out / "2_speedup.png",
                        transform=speedup, hline=1.0)
        else:
            print("skip 2_speedup.png (no serial results)")
        breakdown_figure(ph, a.at, order, out / "3_breakdown.png")
        grid_figure(ph, "lockwait_pct", L["lockwait"], "%", L["t4"], order, styles, out / "4_lockwait.png")
        evict_figure(ph_all, a.at, order, styles, out / "5_evict.png")
        summary(ph_all, order, out / "summary.md")
    mx = df[df["sched"] == "mixed"]
    if not mx.empty:
        grid_figure(mx, "step_ms", L["step_ms"], "ms", L["t6"], order, styles, out / "6_mixed.png")
    if not batch.empty:
        batch_figure(batch, order, styles, out / "7_batch.png")


if __name__ == "__main__":
    main()
