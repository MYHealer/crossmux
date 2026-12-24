#!/usr/bin/env python3
"""Automated MiPlay / AirKan / sleep-timer switch tests on the desktop simulator.

Runs three isolated simulator scenarios (each in a fresh working directory so its
`fs_` SD card and settings start clean). Drives physical keys only (the
WAVESHARE_EPAPER_397 board profile has NO_TOUCH) and verifies the `[SIM] SCREEN:`
lines emitted by the simulator's screen-text hook via ordered subsequence
assertions. Also converts every scheduled screenshot to PNG for human review.

Usage:
  python3 scripts/tests/sim_switch_tests.py --program .pio/build/simulator_mishare/program --out-dir /tmp/sim-switch-tests
"""

from __future__ import annotations

import argparse
import os
import re
import shutil
import subprocess
import sys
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
        # Simulator SHOT writes BMP; convert to .png after each run.
        bmp_path = path.with_suffix(".bmp")
        self.add(seconds, f"SHOT:{bmp_path}")

    def script(self) -> str:
        return ";".join(f"{int(round(t * 1000))}:{a}" for t, a in sorted(self.items, key=lambda x: x[0]))


@dataclass
class Check:
    tag: str
    label: str
    required: list[str] = field(default_factory=list)
    forbidden: list[str] = field(default_factory=list)


ANSI_RE = re.compile(r"\x1b\[[0-9;]*[A-Za-z]")
SCREEN_PREFIX = "[SIM] SCREEN:"


def parse_screens(log_text: str) -> list[str]:
    clean = ANSI_RE.sub("", log_text)
    screens = []
    for line in clean.splitlines():
        idx = line.find(SCREEN_PREFIX)
        if idx >= 0:
            screens.append(line[idx + len(SCREEN_PREFIX):].strip())
    return screens


def run_checks(screens: list[str], checks: list[Check]) -> list[str]:
    """Each check must match some screen at or after the previous match's index.

    If a check would skip past an intermediate expected state, a strict mode is
    not enforced (extra intermediate frames are fine); however every check must
    match in order so a missing toggle transition fails loudly.
    """
    failures: list[str] = []
    cursor = 0
    for chk in checks:
        found_idx = -1
        for i in range(cursor, len(screens)):
            s = screens[i]
            if all(req in s for req in chk.required) and all(bad not in s for bad in chk.forbidden):
                found_idx = i
                break
        if found_idx >= 0:
            print(f"  [PASS] {chk.tag}: {chk.label}")
            cursor = found_idx + 1
        else:
            msg = f"{chk.tag} ({chk.label}) NOT FOUND after screen #{cursor}: required={chk.required} forbidden={chk.forbidden}"
            print(f"  [FAIL] {msg}")
            failures.append(msg)
            tail = screens[max(0, cursor - 2):cursor + 25]
            print("  Last candidate / surrounding screens:")
            for k, s in enumerate(tail, start=max(0, cursor - 2)):
                print(f"    #{k}: {s[:400]}")
            # Advance cursor conservatively only if any partial hint appears, else keep cursor
    return failures


def build_scenarios(out_dir: Path) -> list[tuple[str, Timeline, list[Check], float]]:
    scenarios: list[tuple[str, Timeline, list[Check], float]] = []

    # ---------------- Scenario A: MiPlay player switches ----------------
    a = Timeline()
    # Pre-seeded SD starts directly on Chinese Home (mainTabFocus = Tabs).
    a.tap(4.5, "RIGHT")         # Home tab -> next tab
    a.tap(6.5, "RIGHT")         # -> Apps tab
    a.tap(8.5, "DOWN")          # focus into Apps grid (index 0 Library)
    a.tap(10.0, "DOWN")         # index 1 MiPlay Music
    a.tap(11.5, "CONFIRM")      # open MiPlay (auto-starts receiver on simulator)
    a.shot(17.0, out_dir / "A01-default-playing.png")
    a.tap(20.0, "CONFIRM")      # toggle -> paused
    a.shot(23.0, out_dir / "A02-paused.png")
    a.tap(25.5, "CONFIRM")      # toggle -> playing again
    a.shot(28.5, out_dir / "A03-resumed-playing.png")
    a.hold(31.5, "UP")          # long Up: AirKan ON
    a.shot(35.5, out_dir / "A04-airkan-on.png")
    a.hold(38.0, "CONFIRM")     # long Confirm: timer 15 min
    a.shot(42.0, out_dir / "A05-timer-15.png")
    a.hold(44.5, "CONFIRM")     # long Confirm: timer 30 min
    a.shot(48.5, out_dir / "A06-timer-30.png")
    a.hold(51.0, "DOWN")        # long Down: stop MiPlay receiver
    a.shot(55.5, out_dir / "A07-miplay-stopped.png")
    a.tap(58.5, "CONFIRM")      # short Confirm when stopped: restart MiPlay
    a.shot(63.0, out_dir / "A08-miplay-restarted.png")
    a.tap(66.0, "UP")           # volume +5 -> 65
    a.tap(67.5, "UP")           # volume +5 -> 70
    a.shot(71.5, out_dir / "A09-volume-70.png")
    a.tap(74.5, "RIGHT")        # next track
    a.shot(78.5, out_dir / "A10-next-track.png")
    a.add(82.0, "QUIT")

    a_checks = [
        Check("A01", "Default auto-started receiver: playing, MiPlay on, AirKan off, timer off, vol 60%",
              ["Sunny Day", "MiPlay: 播放中", "MiPlay 开", "AirKan 关", "定时 关", "60%"], ["定时 15min"]),
        Check("A02", "Short Confirm toggles playback to Paused (text + tonearm lift)",
              ["MiPlay: 已暂停", "Sunny Day"], ["MiPlay: 播放中"]),
        Check("A03", "Second short Confirm resumes playback",
              ["MiPlay: 播放中", "MiPlay 开"], ["MiPlay: 已暂停"]),
        Check("A04", "Long Up turns AirKan ON while music keeps playing",
              ["AirKan 开", "MiPlay 开", "MiPlay: 播放中"], ["AirKan 关"]),
        Check("A05", "Long Confirm cycles timer to 15 minutes",
              ["定时 15min"], ["定时 30min"]),
        Check("A06", "Second long Confirm cycles timer to 30 minutes",
              ["定时 30min"], ["定时 15min"]),
        Check("A07", "Long Down stops MiPlay: MiPlay off, timer cleared to Off, AirKan stays ON independently",
              ["MiPlay 关", "定时 关", "AirKan 开"], ["定时 30min", "定时 15min"]),
        Check("A08", "Short Confirm restarts MiPlay; AirKan preference preserved",
              ["MiPlay 开", "MiPlay: 播放中", "AirKan 开"], ["MiPlay 关"]),
        Check("A09", "Two short Up volume presses raise volume 60% -> 70%",
              ["70%"], []),
        Check("A10", "Short Right skips to next track (Ideal by Zhao Lei)",
              ["Ideal", "Zhao Lei"], ["Sunny Day"]),
    ]
    scenarios.append(("A-miplay-switches", a, a_checks, 105.0))

    # ---------------- Scenario B: reader-menu music controls ----------------
    b = Timeline()
    # Pre-seeded SD starts directly on Chinese Home (mainTabFocus = Tabs).
    b.tap(4.5, "RIGHT")
    b.tap(6.5, "RIGHT")
    b.tap(8.5, "DOWN")
    b.tap(10.0, "DOWN")
    b.tap(11.5, "CONFIRM")      # MiPlay running in background
    b.tap(15.5, "BACK")         # #1: MiPlay Back -> Apps (Content focus), music keeps playing
    b.tap(19.0, "BACK")         # #2: Apps Content focus -> Tabs focus (handled by ActivityManager)
    b.tap(22.5, "BACK")         # #3: Apps onBackButton() -> goHome() -> Home (InxRecent, Tabs focus)
    b.shot(26.5, out_dir / "B01-home-returned.png")
    b.tap(29.0, "DOWN")         # Home Tabs focus -> content index 0 (manual), as proven in Scenario C
    b.tap(32.0, "CONFIRM")      # open book into reader
    b.shot(44.0, out_dir / "B02-reader-open.png")
    b.tap(47.0, "CONFIRM")      # open classic reader menu (readerMenuStyle = LIST by default)
    b.shot(52.5, out_dir / "B03-reader-menu-top.png")
    b.tap(56.0, "UP")           # wrap from row 0 to last row = sleep timer row
    b.shot(61.0, out_dir / "B04-menu-music-rows.png")
    b.tap(64.5, "CONFIRM")      # open sleep timer OptionPopup on last row
    b.shot(68.5, out_dir / "B05-timer-popup.png")
    b.tap(72.0, "DOWN")         # highlight 15 min
    b.tap(74.5, "CONFIRM")      # select 15 min -> popup closes, row value updates in place
    b.shot(79.0, out_dir / "B06-timer-set-15.png")
    b.tap(82.5, "UP")           # from last row (timer) one Up -> volume row
    b.tap(86.0, "CONFIRM")      # open volume popup
    b.shot(90.0, out_dir / "B07-volume-popup.png")
    b.tap(93.5, "UP")           # from 60% (index 3) one Up -> 40% (index 2)
    b.tap(96.0, "CONFIRM")      # apply 40% -> popup closes
    b.shot(100.5, out_dir / "B08-volume-set-40.png")
    b.tap(104.0, "UP")          # from volume row (N-2) up 3 -> play/pause row (N-5)
    b.tap(105.5, "UP")
    b.tap(107.0, "UP")
    b.tap(110.5, "CONFIRM")     # toggle pause in place
    b.shot(115.0, out_dir / "B09-menu-paused.png")
    b.tap(118.5, "CONFIRM")     # toggle back to playing
    b.shot(123.0, out_dir / "B10-menu-resumed.png")
    b.tap(126.5, "BACK")        # close reader menu back to book page
    b.shot(131.0, out_dir / "B11-back-to-book.png")
    b.add(135.0, "QUIT")

    b_checks = [
        Check("B-Home", "Three Backs from MiPlay return to Home carousel (music still running in background)",
              ["CrossMux用户手册", "总时长", "阅读次数"], []),
        Check("B04", "Reader menu shows MiPlay rows when MiPlay running in background",
              ["文字设置", "定时", "音量", "播放 / 暂停"], []),
        Check("B05", "Sleep timer OptionPopup opens with 15/45/60 min options",
              ["15 分钟", "45 分钟", "60 分钟"], []),
        Check("B06", "Selecting 15 min closes popup and updates timer row value in place",
              ["15 分钟", "定时"], ["45 分钟"]),
        Check("B07", "Volume popup opens with 0..100% options",
              ["20%", "80%", "100%"], []),
        Check("B08", "Selecting 40% closes volume popup and updates volume row to 40%",
              ["40%", "音量"], ["80%"]),
        Check("B09", "Toggling Play/Pause row pauses music in place without closing menu",
              ["播放 / 暂停", "已暂停", "定时"], ["播放中"]),
        Check("B10", "Toggling Play/Pause row again resumes music in place",
              ["播放 / 暂停", "播放中"], ["已暂停"]),
        Check("B11", "Back closes menu and returns to book page (timer label no longer drawn)",
              [], ["15 分钟", "45 分钟"]),
    ]
    scenarios.append(("B-reader-menu-music", b, b_checks, 165.0))

    # ---------------- Scenario C: pure reading hides music rows ----------------
    c = Timeline()
    # Pre-seeded SD starts directly on Chinese Home (mainTabFocus = Tabs).
    c.tap(6.0, "DOWN")          # focus to content (first recent book)
    c.tap(9.0, "CONFIRM")       # open manual (MiPlay never started)
    c.shot(20.0, out_dir / "C01-reader-no-music.png")
    c.tap(23.0, "CONFIRM")      # open reader menu
    c.tap(28.0, "UP")           # wrap to last row
    c.shot(32.5, out_dir / "C02-menu-no-music-rows.png")
    c.add(36.0, "QUIT")

    c_checks = [
        Check("C02", "Without MiPlay running, reader menu last row is 文字设置 and no music rows appear",
              ["文字设置"], ["播放 / 暂停", "定时 15min", "音量"]),
    ]
    scenarios.append(("C-reader-menu-hidden", c, c_checks, 60.0))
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

    def launch(workdir: Path, script: str, timeout_s: float) -> subprocess.CompletedProcess:
        workdir.mkdir(parents=True, exist_ok=True)
        env = dict(os.environ)
        env["SDL_RENDER_DRIVER"] = "software"
        env["CROSSPOINT_SIM_SCREEN_TEXT"] = "1"
        env["CROSSPOINT_SIM_INPUT_SCRIPT"] = script
        env["CROSSPOINT_SIM_WAIT_TIMEOUT_MS"] = "30000"
        return subprocess.run(["xvfb-run", "-a", program], cwd=str(workdir), env=env,
                              capture_output=True, text=True, timeout=timeout_s + 45)

    # Preflight: pick Simplified Chinese once on a clean boot and install User Guide,
    # then clone that SD image (`fs_`) into each scenario so no scenario races the
    # first-boot language screen timing.
    preflight_work = out_dir / "work-preflight"
    preflight_ok = False
    for attempt, script in enumerate(("3500:CONFIRM;7000:QUIT", "5500:CONFIRM;9500:QUIT")):
        if preflight_work.exists():
            shutil.rmtree(preflight_work)
        preflight = launch(preflight_work, script, 20.0)
        (out_dir / f"preflight-{attempt}.log").write_text(preflight.stdout + "\n" + preflight.stderr, encoding="utf-8")
        preflight_screens = parse_screens(preflight.stdout + "\n" + preflight.stderr)
        if any("总时长" in s and "阅读次数" in s for s in preflight_screens):
            preflight_ok = True
            print("Preflight OK: Chinese Home reached and User Guide installed", flush=True)
            break
        print(f"Preflight attempt {attempt} did not reach Chinese Home; retrying with later CONFIRM", flush=True)

    total_failures = 0
    summary_lines = ["# Simulator Switch Test Report", ""]
    if not preflight_ok:
        print("PREFLIGHT FAILED: could not seed Chinese Home SD image", flush=True)
        return 1

    for name, tl, checks, timeout_s in build_scenarios(out_dir):
        print(f"\n=== Scenario {name} ===", flush=True)
        workdir = out_dir / f"work-{name}"
        if workdir.exists():
            shutil.rmtree(workdir)
        shutil.copytree(preflight_work / "fs_", workdir / "fs_")
        proc = launch(workdir, tl.script(), timeout_s)
        combined = proc.stdout + "\n" + proc.stderr
        log_path = out_dir / f"{name}.log"
        log_path.write_text(combined, encoding="utf-8")
        print(f"process exit code: {proc.returncode}, log saved: {log_path} ({len(combined)} bytes)", flush=True)

        # Convert BMP screenshots to PNG
        for bmp in out_dir.glob("*.bmp"):
            png = bmp.with_suffix(".png")
            if converter == "magick":
                cmd = ["magick", str(bmp), str(png)]
            else:
                cmd = [str(converter), str(bmp), str(png)]
            subprocess.run(cmd, check=True)
            bmp.unlink(missing_ok=True)

        screens = parse_screens(combined)
        print(f"parsed {len(screens)} [SIM] SCREEN frames", flush=True)
        failures = run_checks(screens, checks)
        total_failures += len(failures) + (1 if proc.returncode != 0 else 0)
        status = "PASS" if not failures and proc.returncode == 0 else "FAIL"
        summary_lines.append(f"## Scenario `{name}`: **{status}** (exit={proc.returncode}, frames={len(screens)})")
        summary_lines.append("")
        summary_lines.append("| Check | Result | Expected on one screen | Absent |")
        summary_lines.append("| --- | --- | --- | --- |")
        for chk in checks:
            summary_lines.append(f"| {chk.tag} {chk.label} | see log | {', '.join(chk.required)} | {', '.join(chk.forbidden)} |")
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
