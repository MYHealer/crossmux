#!/usr/bin/env python3
"""Automated MiPlay / AirKan / casting-auto-open switch tests on the desktop simulator.

Runs four isolated scenarios in parallel (each in its own working directory with a
fresh copy of the pre-seeded Chinese SD card `fs_`, and its own simulated external
cast command file `CROSSPOINT_SIM_CAST_FILE`). Physical keys only (WAVESHARE_EPAPER_397
is NO_TOUCH). Verifies ordered subsequence assertions on `[SIM] SCREEN:` frames and
saves PNG screenshots plus a Markdown report for human review.
"""

from __future__ import annotations

import argparse
import os
import re
import shutil
import subprocess
import sys
import time
from concurrent.futures import ThreadPoolExecutor
from dataclasses import dataclass, field
from pathlib import Path


class Timeline:
    def __init__(self) -> None:
        self.items: list[tuple[float, str]] = []

    def add(self, seconds: float, action: str) -> None:
        self.items.append((seconds, action))

    def tap(self, seconds: float, key: str) -> None:
        self.add(seconds, key)

    def hold(self, seconds: float, key: str, ms: int = 1100) -> None:
        self.add(seconds, f"{key}:{ms}")

    def shot(self, seconds: float, path: Path) -> None:
        self.add(seconds, f"SHOT:{path.with_suffix('.bmp')}")

    def script(self) -> str:
        return ";".join(f"{int(round(t * 1000))}:{a}" for t, a in sorted(self.items, key=lambda x: x[0]))


@dataclass
class Check:
    tag: str
    label: str
    required: list[str] = field(default_factory=list)
    forbidden: list[str] = field(default_factory=list)
    no_later: bool = False  # once matched, forbidden strings must never reappear later in log


@dataclass
class Scenario:
    name: str
    timeline: Timeline
    checks: list[Check]
    timeout_s: float
    cast_events: list[tuple[float, str]] = field(default_factory=list)


ANSI_RE = re.compile(r"\x1b\[[0-9;]*[A-Za-z]")
SCREEN_PREFIX = "[SIM] SCREEN:"
BOOK_MARKERS = ["1. 开始使用", "1/1  11%"]


def parse_screens(log_text: str) -> list[str]:
    clean = ANSI_RE.sub("", log_text)
    return [line[line.find(SCREEN_PREFIX) + len(SCREEN_PREFIX):].strip()
            for line in clean.splitlines() if SCREEN_PREFIX in line]


def run_checks(screens: list[str], checks: list[Check]) -> list[str]:
    failures: list[str] = []
    cursor = 0
    for chk in checks:
        found_idx = -1
        for i in range(cursor, len(screens)):
            s = screens[i]
            if all(req in s for req in chk.required) and all(bad not in s for bad in chk.forbidden):
                found_idx = i
                break
        ok = found_idx >= 0
        detail = ""
        if ok and chk.no_later:
            later_bad = [s for s in screens[found_idx + 1:] if any(bad in s for bad in chk.forbidden)]
            if later_bad:
                ok = False
                detail = f" BUT forbidden strings reappeared later ({len(later_bad)} frames), first: {later_bad[0][:200]}"
        if ok:
            print(f"  [PASS] {chk.tag}: {chk.label}", flush=True)
            cursor = found_idx + 1
        else:
            msg = (f"{chk.tag} ({chk.label}) FAILED after screen #{cursor}: required={chk.required} "
                   f"forbidden={chk.forbidden}{detail}")
            print(f"  [FAIL] {msg}", flush=True)
            failures.append(msg)
            tail = screens[max(0, cursor - 2):cursor + 20]
            for k, s in enumerate(tail, start=max(0, cursor - 2)):
                print(f"    #{k}: {s[:320]}", flush=True)
    return failures


def build_scenarios(out_dir: Path) -> list[Scenario]:
    scenarios: list[Scenario] = []

    # ---------------- A: New player UI, buttons, timer & settings popups ----------------
    a = Timeline()
    a.tap(4.5, "RIGHT")
    a.tap(6.5, "RIGHT")
    a.tap(8.5, "DOWN")
    a.tap(10.0, "DOWN")
    a.tap(11.5, "CONFIRM")      # push MiPlay over Apps, auto-starts demo playback
    a.shot(16.5, out_dir / "A01-clean-player.png")
    a.tap(19.5, "CONFIRM")      # pause
    a.shot(22.5, out_dir / "A02-paused.png")
    a.tap(25.5, "CONFIRM")      # resume
    a.shot(28.5, out_dir / "A03-resumed.png")
    a.tap(31.5, "UP")
    a.tap(33.0, "UP")           # volume 60 -> 70
    a.shot(37.0, out_dir / "A04-volume-70.png")
    a.tap(40.0, "RIGHT")        # next track -> Ideal
    a.shot(44.0, out_dir / "A05-next-ideal.png")
    a.tap(47.0, "LEFT")         # prev track -> Sunny Day (responsive prev key)
    a.shot(51.0, out_dir / "A06-prev-sunny.png")
    a.hold(54.0, "CONFIRM")     # long Confirm: timer OptionPopup
    a.shot(58.0, out_dir / "A07-timer-popup.png")
    a.tap(61.0, "DOWN")
    a.tap(63.5, "CONFIRM")      # choose 15 min -> popup closes, value set, still playing
    a.shot(68.0, out_dir / "A08-timer-set-15.png")
    a.hold(71.0, "DOWN")        # long Down: playback settings popup
    a.shot(75.0, out_dir / "A09-settings-popup.png")
    a.tap(78.0, "DOWN")
    a.tap(80.5, "CONFIRM")      # toggle AirKan ON from settings
    a.shot(85.0, out_dir / "A10-airkan-on-status.png")
    a.hold(88.5, "DOWN")
    a.shot(92.5, out_dir / "A11-settings-airkan-on.png")
    a.tap(95.5, "CONFIRM")      # settings highlight defaults to row 0 (MiPlay receiver) -> stop receiver
    a.shot(100.0, out_dir / "A12-receiver-stopped.png")
    a.tap(103.0, "CONFIRM")     # main Play key when receiver stopped -> start again
    a.shot(107.0, out_dir / "A13-receiver-restarted.png")
    a.add(110.0, "QUIT")

    a_checks = [
        Check("A01", "Clean player face without MiPlay/AirKan switch boxes; playing, timer off, vol 60%",
              ["Sunny Day", "播放中", "睡眠定时", "播放设置", "60%"],
              ["MiPlay 开", "AirKan 开", "AirKan 关", "监听中"]),
        Check("A02", "Short Confirm pauses (text state flips)", ["已暂停", "Sunny Day"], ["播放中"]),
        Check("A03", "Short Confirm resumes", ["播放中", "Sunny Day"], ["已暂停"]),
        Check("A04", "Physical Up twice raises volume 60% -> 70%", ["70%"], []),
        Check("A05", "Next button/key skips responsively to Ideal", ["Ideal", "Zhao Lei"], ["Sunny Day"]),
        Check("A06", "Prev button/key switches back to previous track Sunny Day", ["Sunny Day"], ["Ideal"]),
        Check("A07", "Long Confirm opens Sleep Timer preset popup (not blind cycling)",
              ["15 分钟", "45 分钟", "60 分钟"], []),
        Check("A08", "Picking 15 min closes popup, sets timer label, and never paused music",
              ["睡眠定时", "15 分钟", "播放中"], ["45 分钟"]),
        Check("A09", "Long Down opens Playback settings with MiPlay/AirKan inside (not on main face)",
              ["播放设置", "MiPlay 接收器：开启", "AirKan 手机翻页遥控：关闭"], []),
        Check("A10", "Turning AirKan ON from settings closes popup and shows small status text",
              ["AirKan: 监听中", "播放中"], ["AirKan 手机翻页遥控：开启", "MiPlay 开"]),
        Check("A11", "Reopening settings reflects persisted AirKan ON state",
              ["AirKan 手机翻页遥控：开启"], ["AirKan 手机翻页遥控：关闭"]),
        Check("A12", "Stopping MiPlay receiver from settings works; AirKan stays ON independently",
              ["MiPlay：未启动", "监听中"], ["播放中"]),
        Check("A13", "Short Play key restarts MiPlay receiver cleanly", ["播放中"], ["MiPlay：未启动"]),
    ]
    scenarios.append(Scenario("A-player-ui-popups", a, a_checks, 135.0))

    # ---------------- B: Reader-menu in-place music controls (proven path) ----------------
    b = Timeline()
    b.tap(4.5, "RIGHT")
    b.tap(6.5, "RIGHT")
    b.tap(8.5, "DOWN")
    b.tap(10.0, "DOWN")
    b.tap(11.5, "CONFIRM")
    b.tap(15.5, "BACK")         # pop MiPlay -> back to Apps underneath, music continues
    b.tap(19.0, "BACK")         # Apps Content -> Tabs focus
    b.tap(22.5, "BACK")         # Apps goHome() -> Home (InxRecent)
    b.shot(26.5, out_dir / "B01-home-returned.png")
    b.tap(29.0, "DOWN")
    b.tap(32.0, "CONFIRM")
    b.shot(44.0, out_dir / "B02-reader-open.png")
    b.tap(47.0, "CONFIRM")
    b.shot(52.5, out_dir / "B03-reader-menu-top.png")
    b.tap(56.0, "UP")
    b.shot(61.0, out_dir / "B04-menu-music-rows.png")
    b.tap(64.5, "CONFIRM")
    b.shot(68.5, out_dir / "B05-timer-popup.png")
    b.tap(72.0, "DOWN")
    b.tap(74.5, "CONFIRM")
    b.shot(79.0, out_dir / "B06-timer-set-15.png")
    b.tap(82.5, "UP")
    b.tap(86.0, "CONFIRM")
    b.shot(90.0, out_dir / "B07-volume-popup.png")
    b.tap(93.5, "UP")
    b.tap(96.0, "CONFIRM")
    b.shot(100.5, out_dir / "B08-volume-set-40.png")
    b.tap(104.0, "UP")
    b.tap(105.5, "UP")
    b.tap(107.0, "UP")
    b.tap(110.5, "CONFIRM")
    b.shot(115.0, out_dir / "B09-menu-paused.png")
    b.tap(118.5, "CONFIRM")
    b.shot(123.0, out_dir / "B10-menu-resumed.png")
    b.tap(126.5, "BACK")
    b.shot(131.0, out_dir / "B11-back-to-book.png")
    b.add(135.0, "QUIT")

    b_checks = [
        Check("B-Home", "Back pops MiPlay cleanly and returns to Home (music in background)",
              ["CrossMux用户手册", "总时长", "阅读次数"], []),
        Check("B04", "Reader menu shows MiPlay rows while MiPlay running", ["文字设置", "定时", "音量", "播放 / 暂停"], []),
        Check("B05", "Reader menu timer popup opens", ["15 分钟", "45 分钟", "60 分钟"], []),
        Check("B06", "Timer 15 min applied in place", ["15 分钟", "定时"], ["45 分钟"]),
        Check("B07", "Volume popup opens", ["20%", "80%", "100%"], []),
        Check("B08", "Volume 40% applied in place", ["40%", "音量"], ["80%"]),
        Check("B09", "In-place pause in reader menu works", ["播放 / 暂停", "已暂停", "定时"], ["播放中"]),
        Check("B10", "In-place resume in reader menu works", ["播放 / 暂停", "播放中"], ["已暂停"]),
        Check("B11", "Back closes reader menu back to book", BOOK_MARKERS, ["45 分钟"]),
    ]
    scenarios.append(Scenario("B-reader-menu-music", b, b_checks, 160.0))

    # ---------------- C: Pure reading hides music rows ----------------
    c = Timeline()
    c.tap(6.0, "DOWN")
    c.tap(9.0, "CONFIRM")
    c.shot(20.0, out_dir / "C01-reader-no-music.png")
    c.tap(23.0, "CONFIRM")
    c.tap(28.0, "UP")
    c.shot(32.5, out_dir / "C02-menu-no-music-rows.png")
    c.add(36.0, "QUIT")
    c_checks = [
        Check("C02", "Without MiPlay running reader menu has no music rows",
              ["文字设置"], ["播放 / 暂停", "音量"]),
    ]
    scenarios.append(Scenario("C-reader-menu-hidden", c, c_checks, 60.0))

    # ---------------- D: Auto-open on cast, auto-return to original page, Back suppression ----------------
    d = Timeline()
    d.tap(5.0, "DOWN")
    d.tap(8.0, "CONFIRM")       # open manual book from Chinese Home -> original reading page
    d.shot(16.0, out_dir / "D01-reading-before-cast.png")
    d.shot(25.0, out_dir / "D02-auto-opened-by-cast.png")
    d.shot(37.0, out_dir / "D03-auto-returned-after-cast-end.png")
    d.shot(48.0, out_dir / "D04-second-cast-auto-opens.png")
    d.tap(52.0, "BACK")         # user manually leaves player to keep reading while listening
    d.shot(56.0, out_dir / "D05-back-to-book-no-forced-reopen.png")
    d.add(70.0, "QUIT")

    d_checks = [
        Check("D01", "User starts on original book page", BOOK_MARKERS, []),
        Check("D02", "External cast start auto-pushes MiPlay player without navigating apps",
              ["MiPlay 音乐", "Sunny Day", "播放中"], []),
        Check("D03", "Cast exit auto-pops back to exact original book page & progress",
              BOOK_MARKERS, []),
        Check("D04", "Next cast session re-arms auto-open and pushes MiPlay again",
              ["MiPlay 音乐", "播放中"], []),
        Check("D05", "Manual Back returns to book page and never force-reopens during ongoing cast",
              BOOK_MARKERS, ["MiPlay 音乐"], no_later=True),
    ]
    scenarios.append(Scenario("D-cast-auto-lifecycle", d, d_checks, 110.0,
                              cast_events=[(20.0, "start"), (30.0, "stop"), (43.0, "start"), (64.0, "stop")]))
    return scenarios


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--program", required=True)
    ap.add_argument("--out-dir", required=True)
    args = ap.parse_args()

    program = str(Path(args.program).resolve())
    out_dir = Path(args.out_dir).resolve()
    out_dir.mkdir(parents=True, exist_ok=True)
    converter = shutil.which("convert") or (shutil.which("magick") and "magick")

    def env_base() -> dict:
        env = dict(os.environ)
        env["SDL_RENDER_DRIVER"] = "software"
        env["CROSSPOINT_SIM_SCREEN_TEXT"] = "1"
        env["CROSSPOINT_SIM_WAIT_TIMEOUT_MS"] = "30000"
        return env

    # Preflight: seed Chinese Home + User Guide once, clone SD into all scenarios.
    preflight_work = out_dir / "work-preflight"
    preflight_ok = False
    for attempt, script in enumerate(("3500:CONFIRM;7000:QUIT", "5500:CONFIRM;9500:QUIT")):
        if preflight_work.exists():
            shutil.rmtree(preflight_work)
        preflight_work.mkdir(parents=True)
        env = env_base()
        env["CROSSPOINT_SIM_INPUT_SCRIPT"] = script
        res = subprocess.run(["xvfb-run", "-a", program], cwd=str(preflight_work), env=env,
                             capture_output=True, text=True, timeout=45)
        (out_dir / f"preflight-{attempt}.log").write_text(res.stdout + "\n" + res.stderr, encoding="utf-8")
        screens = parse_screens(res.stdout + "\n" + res.stderr)
        if any("总时长" in s and "阅读次数" in s for s in screens):
            preflight_ok = True
            print("Preflight OK: Chinese Home SD image seeded", flush=True)
            break
        print(f"Preflight attempt {attempt} failed to reach Chinese Home, retrying", flush=True)

    if not preflight_ok:
        print("PREFLIGHT FAILED")
        return 1

    def run_scenario(sc: Scenario) -> tuple[Scenario, int, str]:
        print(f"[START] {sc.name}", flush=True)
        workdir = out_dir / f"work-{sc.name}"
        if workdir.exists():
            shutil.rmtree(workdir)
        shutil.copytree(preflight_work / "fs_", workdir / "fs_")

        cast_file = workdir / "cast_cmd.txt"
        env = env_base()
        env["CROSSPOINT_SIM_INPUT_SCRIPT"] = sc.timeline.script()
        env["CROSSPOINT_SIM_CAST_FILE"] = str(cast_file)

        start = time.monotonic()
        proc = subprocess.Popen(["xvfb-run", "-a", program], cwd=str(workdir), env=env,
                                stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        try:
            for when_s, content in sorted(sc.cast_events, key=lambda e: e[0]):
                target = start + when_s
                while True:
                    rem = target - time.monotonic()
                    if rem <= 0:
                        break
                    if proc.poll() is not None:
                        break
                    time.sleep(min(rem, 0.2))
                if proc.poll() is not None:
                    break
                tmp = workdir / f"cast_cmd.tmp.{int(when_s)}"
                tmp.write_text(content, encoding="ascii")
                os.replace(tmp, cast_file)  # atomic publish for simulator poll
            out, err = proc.communicate(timeout=sc.timeout_s)
        except subprocess.TimeoutExpired:
            proc.kill()
            out, err = proc.communicate()
            err += "\n[TEST RUNNER] Scenario timed out and was killed\n"
        rc = proc.returncode if proc.returncode is not None else 1
        combined = out + "\n" + err
        (out_dir / f"{sc.name}.log").write_text(combined, encoding="utf-8")
        print(f"[DONE] {sc.name} exit={rc} ({time.monotonic() - start:.1f}s)", flush=True)
        return sc, rc, combined

    scenarios = build_scenarios(out_dir)
    with ThreadPoolExecutor(max_workers=len(scenarios)) as pool:
        results = list(pool.map(run_scenario, scenarios))

    # Convert all BMP screenshots after parallel runs complete (no glob races).
    for bmp in out_dir.glob("*.bmp"):
        png = bmp.with_suffix(".png")
        cmd = ["magick", str(bmp), str(png)] if converter == "magick" else [str(converter), str(bmp), str(png)]
        subprocess.run(cmd, check=True)
        bmp.unlink(missing_ok=True)

    total_failures = 0
    summary_lines = ["# Simulator Switch Test Report", ""]
    for sc, rc, combined in results:
        screens = parse_screens(combined)
        print(f"\n=== {sc.name} (exit={rc}, {len(screens)} frames) ===", flush=True)
        failures = run_checks(screens, sc.checks)
        total_failures += len(failures) + (1 if rc != 0 else 0)
        status = "PASS" if not failures and rc == 0 else "FAIL"
        summary_lines.append(f"## `{sc.name}`: **{status}** (exit={rc}, frames={len(screens)})")
        summary_lines.append("")
        for chk in sc.checks:
            summary_lines.append(f"- **{chk.tag}**: {chk.label}")
        summary_lines.append("")

    summary = "\n".join(summary_lines)
    (out_dir / "report.md").write_text(summary, encoding="utf-8")
    print("\n" + summary)
    step_summary = os.environ.get("GITHUB_STEP_SUMMARY")
    if step_summary:
        with open(step_summary, "a", encoding="utf-8") as f:
            f.write(summary)

    if total_failures:
        print(f"\nSIM SWITCH TESTS FAILED ({total_failures} failures)")
        return 1
    print("\nALL SIM SWITCH TESTS PASSED")
    return 0


if __name__ == "__main__":
    sys.exit(main())
