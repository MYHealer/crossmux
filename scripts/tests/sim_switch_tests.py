#!/usr/bin/env python3
"""Automated MiPlay pure-player UI, reader music controls, AirKan and cast-lifecycle tests.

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
BOOK_MARKERS = ["首次使用建议按以下顺序操作", "1/1"]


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
    # Strings that must NEVER appear on a pure playback screen:
    NO_CLUTTER = ["MiPlay 音乐", "MiPlay:", "播放中", "定时", "睡眠定时"]

    # ---------------- A: Pure player UI, volume, next track & settings popup toggles ----------------
    a = Timeline()
    a.tap(4.5, "RIGHT")          # Home Tabs focus -> next tab
    a.tap(6.5, "RIGHT")          # -> Apps tab
    a.tap(8.5, "DOWN")           # focus Apps grid index 0
    a.tap(10.0, "DOWN")          # index 1 MiPlay
    a.tap(11.5, "CONFIRM")       # push MiPlay over Apps
    a.shot(17.5, out_dir / "A01-clean-player.png")

    a.tap(20.0, "UP")            # volume +5 -> 65%
    a.tap(21.4, "UP")            # volume +5 -> 70%
    a.shot(25.0, out_dir / "A02-volume-70.png")

    a.tap(27.0, "DOWN")          # volume -5 -> 65%
    a.tap(28.4, "DOWN")          # volume -5 -> 60%
    a.tap(30.5, "RIGHT")         # next track -> Ideal
    a.shot(35.0, out_dir / "A03-next-track.png")

    a.hold(38.0, "CONFIRM", 1100)  # long Confirm opens Playback settings popup
    a.shot(42.5, out_dir / "A04-settings-popup.png")

    a.tap(45.0, "DOWN")          # select AirKan row (index 1)
    a.tap(47.5, "CONFIRM")       # toggle AirKan ON, popup closes
    a.shot(52.0, out_dir / "A05-back-to-player.png")

    a.hold(55.0, "CONFIRM", 1100)  # reopen settings to verify AirKan now ON
    a.shot(59.5, out_dir / "A06-settings-airkan-on.png")

    # Move highlight back to row 0 (MiPlay receiver) via UP wrap and toggle receiver OFF
    a.tap(62.0, "UP")            # from row 0 wraps to row 1? Explicitly DOWN/UP: index starts 0; use UP twice from 0 -> 0 in 2-item list
    a.tap(63.2, "UP")            # 0 -> 1 -> 0 guarantees highlight on row 0
    a.tap(65.0, "CONFIRM")       # toggle MiPlay receiver OFF, popup closes
    a.shot(69.0, out_dir / "A07-receiver-stopped.png")

    a.tap(72.0, "CONFIRM")       # short Confirm restarts receiver -> demo track resets to Sunny Day
    a.shot(77.0, out_dir / "A08-restarted.png")

    a.tap(80.0, "BACK")          # pop player back to Apps (music keeps running)
    a.shot(85.0, out_dir / "A09-back-to-apps.png")
    a.add(90.0, "QUIT")

    a_checks = [
        Check("A01", "Pure player shows cover/track/artist/volume with NO big header, NO MiPlay status text, NO timer",
              ["Sunny Day", "Jay Chou - Ye Hui Mei", "60%"], NO_CLUTTER),
        Check("A02", "Physical Up key raises volume to 70% on pure player",
              ["70%", "Sunny Day"], NO_CLUTTER + ["60%"]),
        Check("A03", "Down key restores 60% and Right key skips to next track",
              ["Ideal", "60%"], NO_CLUTTER + ["70%", "Sunny Day"]),
        Check("A04", "Long Confirm opens secondary Playback settings popup with receiver & AirKan rows",
              ["播放设置", "MiPlay 接收器：开启", "AirKan 手机翻页遥控：开启"], ["定时", "睡眠定时"]),
        Check("A05", "Toggling AirKan in settings closes popup and returns to clean player",
              ["Ideal", "60%"], ["播放设置", "MiPlay 接收器："] + NO_CLUTTER),
        Check("A06", "Reopened settings popup shows AirKan now ON",
              ["播放设置", "MiPlay 接收器：开启", "AirKan 手机翻页遥控：开启"], ["定时"]),
        Check("A07", "Stopping MiPlay receiver in settings closes popup back to player",
              ["60%"], ["播放设置", "MiPlay 接收器："]),
        Check("A08", "Short Confirm restarts receiver from player screen",
              ["Sunny Day"], NO_CLUTTER),
        Check("A09", "Back pops player back to Apps list",
              ["MiPlay 音乐"], ["Sunny Day", "60%"]),
    ]
    scenarios.append(Scenario("A-pure-player", a, a_checks, 110.0))

    # ---------------- B: Background music reader menu 4 music rows (no timer row) ----------------
    b = Timeline()
    b.tap(4.5, "RIGHT")
    b.tap(6.5, "RIGHT")
    b.tap(8.5, "DOWN")
    b.tap(10.0, "DOWN")
    b.tap(11.5, "CONFIRM")       # MiPlay running
    b.tap(16.0, "BACK")          # #1: MiPlay -> Apps (Content focus), music continues
    b.tap(19.5, "BACK")          # #2: Apps Content -> Tabs focus
    b.tap(23.0, "BACK")          # #3: Apps Back -> goHome() (Home, Tabs focus)
    b.shot(26.5, out_dir / "B01-home-background-music.png")
    b.tap(29.5, "DOWN")          # focus first recent book (User Guide)
    b.tap(32.5, "CONFIRM")       # open book into reader
    b.shot(39.0, out_dir / "B02-reader-open.png")
    b.tap(42.0, "CONFIRM")       # open classic reader menu
    b.tap(45.0, "UP")            # wrap row 0 -> last row = Volume (timer row removed!)
    b.shot(50.0, out_dir / "B03-menu-music-rows.png")
    b.tap(53.0, "CONFIRM")       # open Volume popup
    b.shot(57.0, out_dir / "B04-volume-popup.png")
    b.tap(60.0, "UP")            # 60% index 3 -> 40% index 2
    b.tap(62.5, "CONFIRM")       # apply 40%
    b.shot(67.0, out_dir / "B05-volume-40.png")
    b.tap(70.0, "UP")            # from Volume row (N-1) 3x Up -> Play/Pause row (N-4)
    b.tap(71.3, "UP")
    b.tap(72.6, "UP")
    b.tap(75.0, "CONFIRM")       # pause in place
    b.shot(80.0, out_dir / "B06-menu-paused.png")
    b.tap(83.0, "CONFIRM")       # resume in place
    b.shot(88.0, out_dir / "B07-menu-resumed.png")
    b.tap(91.0, "BACK")          # close menu -> back to exact book page
    b.shot(96.0, out_dir / "B08-back-to-book.png")
    b.add(101.0, "QUIT")

    b_checks = [
        Check("B-Home", "Three Backs return to Home while music keeps running in background",
              ["CrossMux用户手册", "总时长", "阅读次数"], []),
        Check("B03", "Reader menu shows 4 music rows (Play/Pause, Prev, Next, Volume) and NO timer row",
              ["播放 / 暂停", "上一曲", "下一曲", "音量", "60%"], ["定时", "睡眠定时", "15 分钟"]),
        Check("B04", "Volume OptionPopup opens with 20/80/100% choices",
              ["20%", "80%", "100%"], ["定时"]),
        Check("B05", "Choosing 40% closes popup and updates Volume row value in place",
              ["40%", "音量"], ["80%"] + ["定时"]),
        Check("B06", "Play/Pause row pauses music in place without closing menu",
              ["播放 / 暂停", "已暂停", "音量", "40%"], ["播放中", "定时"]),
        Check("B07", "Play/Pause row resumes music in place",
              ["播放 / 暂停", "播放中", "40%"], ["已暂停", "定时"]),
        Check("B08", "Back closes menu and returns to exact original book page",
              BOOK_MARKERS, ["40%", "定时"]),
    ]
    scenarios.append(Scenario("B-reader-music-no-timer", b, b_checks, 125.0))

    # ---------------- C: Pure reading menu has zero music rows and zero timer ----------------
    c = Timeline()
    c.tap(6.0, "DOWN")           # Home Tabs -> content first book
    c.tap(9.0, "CONFIRM")        # open manual
    c.shot(15.5, out_dir / "C01-book-open.png")
    c.tap(18.5, "CONFIRM")       # open reader menu
    c.shot(24.0, out_dir / "C02-menu-no-music-no-timer.png")
    c.add(29.0, "QUIT")

    c_checks = [
        Check("C01", "Opened User Guide book page without starting MiPlay", BOOK_MARKERS, ["MiPlay"]),
        Check("C02", "Pure reading menu shows Text settings as last row with no music rows and no timer",
              ["文字设置"], ["播放 / 暂停", "MiPlay", "定时", "睡眠定时"]),
    ]
    scenarios.append(Scenario("C-pure-reading", c, c_checks, 50.0))

    # ---------------- D: Cast auto-open -> auto-exit to original page -> manual Back no re-open ----------------
    d = Timeline()
    # Cast 1 on Home
    d.shot(7.0, out_dir / "D01-before-cast.png")
    # External start at 9.0s -> auto-open player ~10s
    d.shot(15.0, out_dir / "D02-auto-opened-by-cast.png")
    # External stop at 17.0s -> auto-exit after 2.5s grace -> Home ~21s
    d.shot(24.5, out_dir / "D03-auto-exit-back-home.png")
    # Open User Guide book
    d.tap(27.5, "DOWN")
    d.tap(30.0, "CONFIRM")
    d.shot(36.0, out_dir / "D04-book-open-before-cast.png")
    # External start at 39.0s -> auto-push player over book
    d.shot(44.5, out_dir / "D05-auto-open-over-book.png")
    # External stop at 47.0s -> auto-pop back to exact book page ~51s
    d.shot(56.0, out_dir / "D06-auto-back-to-book-position.png")
    # External start at 59.0s -> auto-open over book again
    d.shot(64.0, out_dir / "D07-reopened-on-next-cast.png")
    # Manual Back at 67.0s -> returns to book page immediately and suppresses re-open while cast active
    d.tap(67.0, "BACK")
    d.shot(72.0, out_dir / "D08-manual-back-to-book.png")
    d.shot(81.0, out_dir / "D09-no-force-reopen-while-casting.png")
    d.add(86.0, "QUIT")

    d_cast = [
        (9.0, "start"),
        (17.0, "stop"),
        (39.0, "start"),
        (47.0, "stop"),
        (59.0, "start"),
    ]

    d_checks = [
        Check("D01", "Starts on Home before any casting", ["总时长", "阅读次数"], ["Sunny Day"]),
        Check("D02", "Phone casting auto-pushes MiPlay player over Home", ["Sunny Day", "60%"], NO_CLUTTER),
        Check("D03", "Phone ending cast auto-exits player back to Home", ["总时长", "阅读次数"], ["Sunny Day"]),
        Check("D04", "Opened book page before next cast", BOOK_MARKERS, ["Sunny Day"]),
        Check("D05", "Incoming cast pushes player on top of open book", ["Sunny Day"], NO_CLUTTER),
        Check("D06", "Ending cast pops player back to exact original book page", BOOK_MARKERS, ["Sunny Day"]),
        Check("D07", "Next cast session auto-opens player again", ["Sunny Day"], NO_CLUTTER),
        Check("D08", "Manual Back on player returns immediately to original book page", BOOK_MARKERS, ["Sunny Day"]),
        Check("D09", "Player does NOT force-reopen during same cast after manual Back", BOOK_MARKERS, ["Sunny Day"], no_later=True),
    ]
    scenarios.append(Scenario("D-cast-lifecycle", d, d_checks, 105.0, d_cast))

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
