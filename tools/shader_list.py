#!/usr/bin/env python3
"""The list of shaders built ahead (src/gpu/shader_list.inc) from what runs of the port recorded.

    shader_list.py walk OUT_DIR [LEVEL ...]   play the levels by themselves (Linux build, gamescope), a record each
    shader_list.py merge FILE ...             the records (SCPT_SHADER_LIST=file, named <level>.txt) added to the list

A row holds hashes and drawing state, nothing of the game's shaders themselves (src/gpu/shader_list.h).
"""
import concurrent.futures as cf
import os
import pathlib
import random
import re
import shutil
import signal
import subprocess
import sys
import time

REPO = pathlib.Path(__file__).resolve().parent.parent
LIST = REPO / "src/gpu/shader_list.inc"
BUILD = pathlib.Path(os.environ.get("BUILD", REPO / "build/linux-vk"))
LEVELS = """0_0_1_HANDCUFF 1_1_1_EMBASSY 1_1_2_EMBASSY 2_1_1_LAB 2_1_2_LAB 2_2_1_Train 3_1_1_MARKET 3_1_2_MARKET 3_1_3_MARKET
4_1_1_VILLAGE 4_1_2_VILLAGE 4_1_3_VILLAGE 4_2_1_DOCK 4_2_2_DOCK 4_3_1_TV 4_3_2_TV 5_1_1_LAX 5_1_2_LAX""".split()
ROW = re.compile(r"^(PROGRAM|FIXED|COMBINERS|STAGES)\([0-9A-Fa-fx, {}]+\)$")
SEED = os.environ.get("SEED", "")
STOPS, AT_ONCE = int(os.environ.get("STOPS", 45)), int(os.environ.get("AT_ONCE", 5))


def merge(files):
    """rows without their first column, the levels: a record's name tells its level"""
    rows, names = {}, {level.lower(): i for i, level in enumerate(LEVELS)}
    for r in filter(ROW.match, LIST.read_text().splitlines()):
        kind, levels, rest = re.match(r"(\w+)\((0x[0-9A-F]+), (.*)", r).groups()
        rows[kind, rest] = int(levels, 16)
    for f in map(pathlib.Path, files):
        bit = 1 << names[f.stem.lower()]
        for r in filter(ROW.match, f.read_text().splitlines()):  # (a row cut short by a killed run is left out)
            kind, rest = r.split("(", 1)
            rows[kind, rest] = rows.get((kind, rest), 0) | bit
    order = ["PROGRAM", "FIXED", "COMBINERS", "STAGES"]
    with open(LIST, "w") as f:
        f.write("// made by tools/shader_list.py: the shaders of the game's draws, by level, hash and state (shader_list.h)\n")
        f.writelines(f"LEVEL({level})\n" for level in LEVELS)
        # hashes have 16 digits each: the text sorts as the numbers do
        for (kind, rest), levels in sorted(rows.items(), key=lambda r: (order.index(r[0][0]), r[0][1])):
            f.write(f"{kind}(0x{levels:05X}, {rest}\n")
    print(len(rows), "rows:", ", ".join(f"{sum(k == o for k, _ in rows)} {o}" for o in order))


def spread(points, n):
    """n of the points, each the farthest from those before it"""
    picked = [points[0]]
    dist = [1e30] * len(points)
    while len(picked) < min(n, len(points)):
        q = picked[-1]
        dist = [min(d, sum((a - b) ** 2 for a, b in zip(p, q))) for d, p in zip(dist, points)]
        picked.append(points[max(range(len(points)), key=dist.__getitem__)])
    return picked


def walk_level(level, out):
    home = out / level
    shutil.rmtree(home, ignore_errors=True)
    home.mkdir(parents=True)
    shutil.copytree(BUILD / "hdd", home / "hdd")
    shutil.copy(BUILD / "scpt.toml", home)
    (home / "game").symlink_to((BUILD / "game" if (BUILD / "game").exists() else REPO / "assets").resolve())
    (home / "scpt").symlink_to(BUILD / "scpt")  # a level relaunches the port from its home
    con, log, rec = home / "console.txt", home / "run.out", out / f"{level}.txt"
    rec.unlink(missing_ok=True)
    env = {k: v for k, v in os.environ.items() if k not in ("DISPLAY", "WAYLAND_DISPLAY")}
    env |= {"SDL_AUDIODRIVER": "dummy", "SCPT_CONSOLE": str(con), "SCPT_HOME": str(home), "SCPT_SHADER_LIST": str(rec)}
    if os.environ.get("SHOTS"):
        env["SCPT_SHOT_EVERY"] = os.environ["SHOTS"]
    args = ["gamescope", "--backend", "headless", "-W", "1280", "-H", "720", "-w", "1280", "-h", "720", "--", str(BUILD / "scpt")]
    text = lambda: log.read_text(errors="replace")

    def until(what, count, limit):
        end = time.time() + limit
        while time.time() < end and proc.poll() is None:
            if len(re.findall(what, text())) >= count:
                return True
            time.sleep(0.3)
        return False

    def send(s):
        con.write_text(s + "\n")

    with open(log, "w") as f:
        proc = subprocess.Popen(args, env=env, cwd=home, stdout=f, stderr=f, stdin=subprocess.DEVNULL, start_new_session=True)
    try:
        if not until("console: reading", 1, 25):
            return level, "did not start"
        # the level is a process of its own, after the videos before it
        time.sleep(2)
        send(f"open {level}")
        for _ in range(20):
            if until("console: reading", 2, 3):
                break
            send("!press START 200\n!press A 200")
        else:
            return level, "did not open"
        con.unlink(missing_ok=True)
        # past the briefing, until Sam is there
        for _ in range(5):
            time.sleep(6)
            send("!press START 300\n!wait 4000\n!press A 300\n!wait 1200\n!press UP 300\n!wait 600\n!press A 300\n!wait 1200\n"
                 "god\nghost\n!where")
            if until("console: Sam at", 1, 20):
                break
        else:
            return level, "Sam did not come"
        send("!find PathNode 3000\n!find Light 3000\n!find Pawn 300")
        until(r"console: find \S+: \d+ shown", 3, 20)
        points = [tuple(map(float, m)) for m in re.findall(r"console: find [0-9A-F]{8} .* at (-?\d+) (-?\d+) (-?\d+)", text())]
        if not points:
            return level, "no places"
        steps = []
        random.Random(SEED + level).shuffle(points)  # (another SEED: other places, Sam walking)
        for i, (x, y, z) in enumerate(spread(points, STOPS)):
            steps.append(f"!tp {x:.0f} {y:.0f} {z:.0f}")
            for yaw in range(0, 65536, 16384):
                steps.append(f"!rot -1500 {yaw}\n" + ("!stick 0 1 0 0 200" if SEED else "!wait 200"))
            # night vision, thermal vision, a weapon in hand, each for a few stops
            if i % 5 == 4:
                steps.append("!press " + ("WHITE", "WHITE", "BLACK", "BLACK", "Y")[i // 5 % 5] + " 200\n!wait 300")
        send("\n".join(steps) + "\n!find the_end")
        done = until("console: find the_end", 1, 3 * STOPS + 40)
        return level, f"{len(points)} places, {len(set(rec.read_text().splitlines()))} rows" + ("" if done else ", not to the end")
    finally:
        try:
            os.killpg(proc.pid, signal.SIGTERM)
        except ProcessLookupError:
            pass


def main():
    if len(sys.argv) > 2 and sys.argv[1] == "merge":
        merge(sys.argv[2:])
    elif len(sys.argv) > 2 and sys.argv[1] == "walk":
        out = pathlib.Path(sys.argv[2]).resolve()
        out.mkdir(parents=True, exist_ok=True)
        with cf.ThreadPoolExecutor(AT_ONCE) as pool:
            for f in cf.as_completed([pool.submit(walk_level, level, out) for level in sys.argv[3:] or LEVELS]):
                print(*f.result(), flush=True)
    else:
        sys.exit(__doc__)


main()
