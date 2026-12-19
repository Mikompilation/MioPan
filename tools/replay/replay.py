#!/usr/bin/env python3
"""Record a run of MioPan, play it back, and check that nothing changed.

    replay.py record walk --chapter 0 --script scripts/walk.txt --ticks 900
    replay.py play   walk            one playback, logged
    replay.py check  walk            two playbacks, compared with each other
                                     and with the recording's own log

Everything goes to --out (default: build/replays):
walk.rep is the recording and walk.<run>.tsv the state logs.  Without --script
the recording is whatever you play; use the pad or the keyboard in menus, the
mouse pointer is not recorded.

The game runs with settings and saves of its own, kept in the output folder,
so a run neither reads nor touches yours.  Only where the game files are is
taken over, from your miopan.ini or from --data.
"""

import argparse
import os
import re
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))

# What a run has to agree on to be the same run.  The picture is small and
# unsmoothed because nobody is looking at it.
SETTINGS = """[paths]
data_folder = {data}

[window]
mode = windowed
width = 640
height = 448
vsync = off
pause_in_background = 0

[audio]
volume = 0.000

[smoothing]
mode = field
extra_presents = 0

[title]
backdrop = classic
attract_movie = 0
"""


def data_folder():
    ini = os.path.join(os.environ.get("APPDATA", ""), "Mikompilation", "MioPan",
                       "miopan.ini")
    try:
        with open(ini, encoding="utf-8") as settings:
            found = re.search(r"^data_folder\s*=\s*(.+?)\s*$", settings.read(), re.M)
            return found.group(1) if found else ""
    except OSError:
        return ""


def run(args, label, extra):
    exe = os.path.abspath(args.exe)
    out = os.path.abspath(args.out)
    user = os.path.join(out, "user")
    log = os.path.join(out, f"{args.name}.{label}.tsv")

    # A fresh folder each time: a save or a setting left by the last run would
    # make this one start from somewhere else.
    os.makedirs(user, exist_ok=True)
    card = os.path.join(user, "memcard")
    for folder, _, files in os.walk(card, topdown=False):
        for name in files:
            os.remove(os.path.join(folder, name))
    with open(os.path.join(user, "miopan.ini"), "w", encoding="utf-8") as ini:
        ini.write(SETTINGS.format(data=args.data or data_folder()))
    if os.path.exists(log):
        os.remove(log)

    env = dict(os.environ)
    for name in list(env):
        if name.startswith("MIOPAN_"):
            del env[name]
    env["MIOPAN_USER_DIR"] = user
    env["MIOPAN_STATE_LOG"] = log
    if args.fast:
        env["MIOPAN_REPLAY_FAST"] = "1"
    env.update(extra)

    with open(os.path.join(out, f"{args.name}.{label}.txt"), "w",
              encoding="utf-8") as console:
        try:
            done = subprocess.run([exe], cwd=os.path.dirname(exe), env=env,
                                  stdout=console, stderr=subprocess.STDOUT,
                                  timeout=args.timeout)
        except subprocess.TimeoutExpired:
            print(f"{label}: still running after {args.timeout} s, stopped")
            return None
    if done.returncode != 0:
        print(f"{label}: the game ended with code {done.returncode}")
        return None
    return log


def compare(args, a, b):
    print(f"-- {os.path.basename(a)} / {os.path.basename(b)}", flush=True)
    return subprocess.run([sys.executable, os.path.join(HERE, "compare.py"), a, b]
                          ).returncode == 0


def main():
    parser = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    parser.add_argument("command", choices=("record", "play", "check"))
    parser.add_argument("name")
    parser.add_argument("--exe", default=os.path.join(ROOT, "build", "MioPan",
                                                      "MioPan.exe"))
    parser.add_argument("--out", default=os.path.join(ROOT, "build", "replays"))
    parser.add_argument("--data", default="", help="folder of the game files")
    parser.add_argument("--chapter", type=int, help="start this chapter, from 0")
    parser.add_argument("--script", help="buttons to press; see scripts/")
    parser.add_argument("--ticks", type=int, help="ticks of normal play to record")
    parser.add_argument("--fast", action="store_true", help="do not wait for V-blanks")
    parser.add_argument("--step", type=int, default=1,
                        help="ticks an original frame in playback: 2 is 60 Hz")
    parser.add_argument("--ticks-fall", choices=("evenly", "live", "random"), default="evenly",
                        help="how ticks divide the frames: live as in play, late ones "
                             "included; random makes lateness and rate up")
    parser.add_argument("--timeout", type=int, default=600)
    args = parser.parse_args()

    os.makedirs(args.out, exist_ok=True)
    recording = os.path.join(os.path.abspath(args.out), args.name + ".rep")

    if args.command == "record":
        extra = {"MIOPAN_RECORD": recording}
        if args.chapter is not None:
            extra["MIOPAN_RECORD_CHAPTER"] = str(args.chapter)
        if args.script:
            extra["MIOPAN_RECORD_SCRIPT"] = os.path.abspath(args.script)
        if args.ticks:
            extra["MIOPAN_RECORD_TICKS"] = str(args.ticks)
        return 0 if run(args, "record", extra) else 1

    extra = {"MIOPAN_REPLAY": recording, "MIOPAN_STEP": str(args.step),
             "MIOPAN_REPLAY_TICKS": args.ticks_fall}
    if args.command == "play":
        return 0 if run(args, "play", extra) else 1

    first = run(args, "check1", extra)
    second = first and run(args, "check2", extra)
    if not second:
        return 1
    same = compare(args, first, second)
    original = os.path.join(args.out, args.name + ".record.tsv")
    if os.path.exists(original):
        same = compare(args, original, first) and same
    print("PASS" if same else "FAIL")
    return 0 if same else 1


if __name__ == "__main__":
    sys.exit(main())
