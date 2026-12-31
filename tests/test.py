#!/usr/bin/env python3
"""Runs dczen in tmux and from the command line, in home folders of its own.

usage: test.py PROGRAM [WORD...]     only the tests with one of the words in their names

Best used with "make debug", which adds the address and undefined behaviour sanitizers.
The tests do not wait for periods to end: they write the file of the clock.
"""
import datetime
import fcntl
import json
import os
import pty
import re
import select
import shutil
import struct
import subprocess
import sys
import tempfile
import termios
import time
import traceback
from concurrent.futures import ThreadPoolExecutor

DCZEN = os.path.abspath(sys.argv[1])


class T:
    def __init__(self, name):
        self.name = name
        self.home = tempfile.mkdtemp(prefix="dczen-")
        self.env = {"HOME": self.home, "PATH": self.home + "/bin:/usr/bin:/bin", "TERM": "xterm-256color",
                    "LANG": "C.UTF-8", "TZ": "Europe/Helsinki", "ASAN_OPTIONS": "log_path=" + self.home + "/asan",
                    "UBSAN_OPTIONS": "log_path=" + self.home + "/asan"}
        self.now_path = self.home + "/.local/state/dczen/now"
        self.log_path = self.home + "/.local/share/dczen/log"
        self.config_path = self.home + "/.config/dczen/config"
        self.script("notify-send", 'echo "$@" >> "$HOME/told"')

    def script(self, name, text):
        self.file("bin/" + name, "#!/bin/sh\n" + text + "\n")
        os.chmod(self.home + "/bin/" + name, 0o755)

    def file(self, name, text):
        path = os.path.join(self.home, name)
        os.makedirs(os.path.dirname(path), exist_ok=True)
        with open(path, "w") as f:
            f.write(text)

    def read(self, path):
        try:
            with open(path) as f:
                return f.read()
        except (FileNotFoundError, NotADirectoryError):
            return ""

    def run(self, *args, code=0):
        r = subprocess.run([DCZEN, *args], env=self.env, text=True, capture_output=True, stdin=subprocess.DEVNULL)
        assert r.returncode == code, (args, r)
        return r.stdout + r.stderr

    def now(self):
        return dict(x.split(" = ", 1) for x in self.read(self.now_path).splitlines() if " = " in x)

    def clock(self, phase="work", state="runs", left=600, length=1500, round=0, ago=0, began=None, **more):
        """As dczen would have written it ago seconds before now."""
        t, a = time.time(), time.clock_gettime(time.CLOCK_MONOTONIC)
        v = {"phase": phase, "state": state, "left": left, "length": length, "round": round, "rounds": 4,
             "began": t - ago - (length - left) if began is None else began, "at": t - ago, "awake": max(a - ago, 0),
             "boot": self.read("/proc/sys/kernel/random/boot_id").strip(), **more}
        self.file(".local/state/dczen/new", "".join(f"{k} = {x}\n" for k, x in v.items()))
        os.rename(self.home + "/.local/state/dczen/new", self.now_path)

    def tmux(self, *args):
        while True:
            r = subprocess.run(["tmux", "-L", os.path.basename(self.home), "-f", "/dev/null", *args], env=self.env,
                               text=True, capture_output=True)
            if args[0] != "new-session" or not r.returncode:
                return r.stdout
            if os.environ.get("TELL"):
                print("tmux again:", r.stderr.strip(), flush=True)
            time.sleep(.02)                  # the one before is still ending after kill-server

    def start(self, *args, w=100, h=30):
        self.tmux("new-session", "-d", "-s", "t", "-x", str(w), "-y", str(h),
                  f"{DCZEN} {' '.join(args)}; echo ended $?; sleep 60")
        self.wait(lambda: self.screen().strip(), "nothing on the screen")  # keys before that are lost

    def size(self, w, h):
        self.tmux("resize-window", "-t", "t", "-x", str(w), "-y", str(h))

    def keys(self, *k):
        self.tmux("send-keys", "-t", "t", *k)

    def click(self, x, y, button=0):
        self.tmux("send-keys", "-t", "t", "-l", f"\x1b[<{button};{x + 1};{y + 1}M\x1b[<{button};{x + 1};{y + 1}m")

    def screen(self):
        return self.tmux("capture-pane", "-p", "-t", "t")

    def wait(self, what, problem, seconds=6):
        end = time.time() + seconds
        while not what():
            assert time.time() < end, f"{problem}\n{self.screen()}\n{self.now()}"
            time.sleep(.04)

    def see(self, text):
        self.wait(lambda: text in self.screen(), f"not seen: {text}")

    def gone(self, text):
        self.wait(lambda: text not in self.screen(), f"still seen: {text}")

    def close(self):
        self.tmux("kill-server")
        found = [self.read(self.home + "/" + f) for f in os.listdir(self.home) if f.startswith("asan")]
        shutil.rmtree(self.home, ignore_errors=True)
        assert not found, "\n".join(found)


def log_line(day, seconds=1500, how="full", hour=9):
    return f"{day}T{hour:02d}:00:00+0200 {seconds} {how}\n"


def test_commands(t):
    assert "No clock runs" in t.run("status", code=1)
    assert re.search(r"Work until \d\d:\d\d, 25:00 left", t.run("start"))
    assert "Work until" in t.run("status")
    assert "Work is paused" in t.run("pause") and t.now()["state"] == "paused"
    assert "paused" in t.run("status", code=1)
    assert "Work is paused" in t.run("pause")
    assert "Work until" in t.run("toggle")
    assert "Work until" in t.run("start")
    assert "Break until" in t.run("skip") and t.now()["length"] == "300"
    assert "Work until" in t.run("skip")
    assert "No clock runs" in t.run("stop")
    assert t.read(t.log_path) == ""                 # less than a minute is not worth a line
    t.run("-w", "50", "start")
    assert t.now()["length"] == "3000"
    for bad in (["what"], ["-w", "0"], ["-w", "181"], ["-w", "x"], ["-r", "13"], ["-t", "nothing"], ["--what"],
                ["start", "now"], ["--json"], ["weeks", "0"], ["--colors", "7"]):
        t.run(*bad, code=2)
    assert "Usage" in t.run("--help") and t.run("--version").startswith("dczen ")
    assert "not a terminal" in t.run(code=1)


def test_work_ends(t):
    t.clock(left=.5)
    t.start()
    t.see("Work ended at")
    t.wait(lambda: t.now()["phase"] == "break" and t.now()["state"] == "runs", "no break")
    assert t.now()["round"] == "1"
    line = t.read(t.log_path)
    assert re.fullmatch(r"\d{4}-\d\d-\d\dT\d\d:\d\d:\d\d\+0[23]00 1500 full\n", line), line
    t.wait(lambda: "Break has begun" in t.read(t.home + "/told"), "not told")
    t.see("1 period ")
    t.clock("break", left=.5, length=300, round=1)
    t.see("The break ended at")
    t.see("Work, ready")
    t.wait(lambda: "Ready for work" in t.read(t.home + "/told"), "not told")
    assert t.read(t.log_path) == line


def test_bell(t):
    for sound in ("yes", "no"):
        t.file(".config/dczen/config", f"sound = {sound}\nnotify = no\n")
        t.clock(left=.6)
        t.tmux("kill-server")
        t.start()
        t.tmux("set", "-g", "monitor-bell", "on")
        t.tmux("pipe-pane", "-t", "t", f"cat > {t.home}/out-{sound}")
        t.see("Work ended at")
        time.sleep(.2)
        assert ("\a" in t.read(t.home + "/out-" + sound)) == (sound == "yes")
    assert not t.read(t.home + "/told")


def test_long_break(t):
    t.clock(left=.3, round=3)
    t.start()
    t.see("Long break")
    assert t.now()["length"] == "900" and t.now()["round"] == "4"
    t.keys("n")
    t.wait(lambda: t.now()["phase"] == "work", "no work")
    assert t.now()["round"] == "0"


def test_when_closed(t):
    """The clock goes on, and what ended is found out later."""
    t.clock(left=100, ago=200)                      # 100 seconds into the break
    out = t.run("status", "--json")
    v = json.loads(out)
    assert v["phase"] == "break" and v["state"] == "runs" and 198 <= v["left"] <= 201, v
    assert not t.read(t.log_path)                   # only a look
    t.run("start")
    assert t.read(t.log_path).endswith(" 1500 full\n") and t.now()["phase"] == "break"
    t.run("start")
    assert t.read(t.log_path).count("\n") == 1
    t.clock(left=100, ago=1000)                     # the break has ended too
    assert "No clock runs" in t.run("status", code=1)
    t.start()
    t.see("Work, ready")
    assert t.read(t.log_path).count("\n") == 2 and not t.read(t.home + "/told")
    t.clock(state="ready", round=2, ago=3 * 3600)   # a new day, a new row of rounds
    t.wait(lambda: t.now()["round"] == "0", "still the old rounds")


def test_auto(t):
    t.file(".config/dczen/config", "auto_break = no\nauto_work = yes\n")
    t.clock(left=.3)
    t.start()
    t.see("Break, ready")
    t.clock("break", left=.3, length=300, round=1)
    t.wait(lambda: t.now()["phase"] == "work" and t.now()["state"] == "runs", "no work")
    t.keys("q")
    t.see("ended 0")
    assert "Work until" in t.screen()
    t.clock("break", left=10, length=300, round=1, ago=600)  # nobody was here
    assert "No clock runs" in t.run("status", code=1)


def test_sleep_of_the_machine(t):
    awake = time.clock_gettime(time.CLOCK_MONOTONIC)
    t.clock(left=600, ago=3600, awake=awake - 60)   # awake for one minute of the hour
    left = json.loads(t.run("status", "--json"))["left"]
    assert 538 <= left <= 541, left
    t.clock("break", left=300, length=300, ago=3600, awake=awake - 60)
    t.run("status", code=1)                         # a break is a break
    t.clock(left=600, ago=60, boot="another")
    if "microsoft" in t.read("/proc/sys/kernel/osrelease").lower():
        assert "Work until" in t.run("status")
    else:
        t.run("status", code=1)


def test_keys(t):
    t.start()
    t.see("Space start")
    t.keys("+")
    t.wait(lambda: "work = 26" in t.read(t.config_path), "not kept")
    t.keys("-", "-")
    t.wait(lambda: "work = 24" in t.read(t.config_path), "not kept")
    t.keys("Space")
    t.see("Space pause")
    assert t.now()["length"] == "1440"
    t.keys("+")                                     # only this one
    t.wait(lambda: t.now()["length"] == "1500", "not longer")
    assert "work = 24" in t.read(t.config_path)
    t.keys("Space")
    t.see("Work, paused")
    t.keys("?")
    t.see("quit; the clock goes on")
    t.keys("x")                                     # only closes the help
    t.gone("the clock goes on")
    assert t.now()["state"] == "paused"
    t.keys("c")
    t.wait(lambda: "seconds = no" in t.read(t.config_path), "not kept")
    t.keys("m")
    t.see("No sound at the end")
    t.keys("x")
    t.see("Space start")
    t.keys("Escape", "[", "Z")                      # nothing happens
    t.keys("q")
    t.see("ended 0")


def test_minutes_only(t):
    t.clock(left=601)
    t.start("--ascii", w=40, h=6)
    t.see("10:0")
    t.keys("c")
    t.wait(lambda: re.search(r"^ +1[01]$", t.screen(), re.M), "not only minutes")
    t.clock(left=40)
    t.see("0:3")                                    # the last one has seconds


def test_log_of_stopped(t):
    t.clock(left=900)
    t.run("stop")
    assert t.read(t.log_path).endswith(" 600 part\n"), t.read(t.log_path)
    t.clock(left=900, state="paused", ago=9999)
    t.run("skip")
    assert t.read(t.log_path).count(" 600 part\n") == 2


def test_weeks(t):
    monday = datetime.date.today() - datetime.timedelta(datetime.date.today().weekday())
    day = lambda n: monday + datetime.timedelta(n)
    t.file(".local/share/dczen/log",
           log_line(day(0)) + log_line(day(0), hour=10) + log_line(day(0), 600, "part", 11) +
           log_line(day(-7)) + log_line(day(-21), 5400) + "nonsense\n2026-99-99T1 5 full\n" + "x" * 5000 + "\n")
    rows = t.run("weeks").splitlines()
    assert len(rows) == 5 and rows[1].split()[2] == "1:00" and rows[1].split()[-2:] == ["1:00", "2"], rows
    assert rows[1].startswith("%d-W%02d" % day(0).isocalendar()[:2]) and rows[3].split()[-2:] == ["0:00", "0"], rows
    assert rows[4].split()[-2:] == ["1:30", "1"] and len(t.run("weeks", "2").splitlines()) == 3
    t.start()
    t.keys("w")
    t.see("This week")
    t.see("week %d " % monday.isocalendar()[1])
    t.see("1:00 · 2 periods")
    t.keys("Down")
    t.see("0:25 · 1 period")
    t.keys("End")
    t.see("1:30 · 1 period")
    t.keys("Down", "Up")
    t.see("0:00 · 0 periods")
    t.keys("Home")
    t.see("This week")
    row = next(i for i, r in enumerate(t.screen().split("\n")) if r.rstrip().endswith("1:30    1") and i > 10)
    t.click(20, row)
    t.see("1:30 · 1 period")
    t.click(20, row, 64)
    t.see("0:00 · 0 periods")
    t.keys("Escape")
    t.see("Space start")
    with open(t.log_path, "a") as f:                # another dczen
        f.write(log_line(datetime.date.today(), 3600))
    t.see("Week 2:00")


def test_iso_weeks(t):
    for day, week in (("2020-12-31", "2020-W53"), ("2021-01-03", "2020-W53"), ("2021-01-04", "2021-W01"),
                      ("2024-12-30", "2025-W01"), ("2026-12-31", "2026-W53"), ("2023-01-01", "2022-W52")):
        t.file(".local/share/dczen/log", log_line(day))
        rows = [r for r in t.run("weeks", "5000").splitlines()[1:] if r.endswith(" 1")]
        assert len(rows) == 1 and rows[0].startswith(week), (day, week, rows)


def test_mouse(t):
    t.start()
    t.see("Space start")
    t.click(50, 10)
    t.see("Space pause")
    t.click(50, 27)
    t.see("This week")
    t.tmux("kill-server")
    t.start("--no-mouse")
    t.see("Space pause")
    assert t.tmux("display", "-p", "-t", "t", "#{mouse_any_flag}").strip() == "0"


def test_themes(t):
    t.start()
    t.keys("t")
    t.see("Theme shared (default)")
    t.keys("Down", "Down")
    t.see("Theme midnight")
    t.keys("Escape", "t", "Down", "Down", "Down")
    t.see("Theme nord")
    t.keys("Enter")
    t.see("saved for this program")
    assert "theme = nord" in t.read(t.config_path)
    t.keys("t", "s")
    t.see("saved for all dc programs")
    assert "theme = nord" in t.read(t.home + "/.config/dc/config")
    t.file(".config/dc/config", "theme = ember\n")  # another program
    t.keys("t")
    time.sleep(1.2)
    t.keys("Escape")
    time.sleep(1.2)
    t.keys("t")
    t.see("shared (ember)")


def test_colors_asked(t):
    """Over ssh only the terminal knows whether it has 24 bit colors. In dcos the answer can change."""
    query, das, few, all_ = b"\x1bP$qm\x1b\\", b"\x1b[?62;22c", b"\x1bP1$r0;38;5;16m\x1b\\", b"\x1bP1$r0;38;2;1;2;3m\x1b\\"
    for dcos, answers, args in ((0, [all_ + das], []), (0, [few + das], []), (0, [das], []), (0, [], ["--colors", "256"]),
                                (1, [few, all_], [])):
        t.clock(left=600)
        pid, fd = pty.fork()
        if not pid:
            env = {**t.env, "DCOS": "1", "COLORTERM": "truecolor"} if dcos else t.env
            os.execve(DCZEN, [DCZEN, "--unicode", *args], env)
        fcntl.ioctl(fd, termios.TIOCSWINSZ, struct.pack("HHHH", 30, 100, 0, 0))
        try:
            for a in answers or [None]:
                out, asked, end = b"", 0, time.time() + 1.6
                while time.time() < end:
                    if select.select([fd], [], [], .05)[0]:
                        out += os.read(fd, 65536)
                    if out.count(query) > asked:
                        asked += 1
                        os.write(fd, a or b"")
                assert bool(asked) == (a is not None), (a, out)
                frame = out.split(b"\x1b[2J")[-1].replace(b"\x1b[0;38;2;1;2;3m", b"")
                assert b"[38;" in frame, frame
                assert (b"8;2;" in frame) == (a is not None and all_ in a), (a, frame[-900:])
        finally:
            os.kill(pid, 9)                                      # nobody reads what it would still write
            os.waitpid(pid, 0)
            os.close(fd)


def test_edges_with_256_colors(t):
    """Of the shades between two colors only those that have the same hue."""
    t.clock(left=1484)
    t.start("-t", "ember", "--colors", "256", "--unicode")
    t.see("until")
    digits = "\n".join(t.tmux("capture-pane", "-p", "-e", "-t", "t").split("\n")[4:18])
    used = {int(x) for x in re.findall(r"[34]8;5;(\d+)", digits)}
    assert 215 in used and len(used) > 2 and not [x for x in used if x > 236], used  # no gray but the darkest


def test_theme_of_dcos(t):
    """In dcos the theme is that of dcos, which tells its text and background."""
    nord, dracula = ("d8dee9", "2e3440"), ("f8f8f2", "282a36")
    asks, screen = b"\x1b]11;?\x1b\\", {"colors": nord, "out": b"", "pieces": False}
    t.file(".config/dc/config", "theme = ember\n")
    pid, fd = pty.fork()
    if not pid:
        os.execve(DCZEN, [DCZEN, "--colors", "24bit", "--unicode"], {**t.env, "DCOS": "1"})
    fcntl.ioctl(fd, termios.TIOCSWINSZ, struct.pack("HHHH", 30, 100, 0, 0))

    def live(seconds, until=None):
        end, screen["out"] = time.time() + seconds, b""
        while time.time() < end and not (until and until in screen["out"]):
            if not select.select([fd], [], [], .05)[0]:
                continue
            new = os.read(fd, 65536)
            screen["out"] += new
            if asks in new and screen["colors"]:
                a = "".join(f"\x1b]{n};rgb:" + "/".join(c[i:i + 2] * 2 for i in (0, 2, 4)) + "\x1b\\"
                            for n, c in zip((10, 11), screen["colors"])).encode()
                for part in ([a[i:i + 7] for i in range(0, len(a), 7)] if screen["pieces"] else [a]):
                    os.write(fd, part)
                    time.sleep(.04 if screen["pieces"] else 0)
        assert until is None or until in screen["out"], (until, screen["out"][-3000:])

    bg = lambda c: "48;2;{};{};{}m".format(*bytes.fromhex(c)).encode()
    try:
        live(5, bg(nord[1]))
        screen["colors"], screen["pieces"] = dracula, True   # another theme, only for dcos
        live(5, bg(dracula[1]))
        live(2.5)                                            # the letters of an answer are not keys
        assert not t.read(t.config_path) and not t.now(), (t.read(t.config_path), t.now())
        os.write(fd, b"t")
        live(4, b"of dcos (dracula)")
        os.write(fd, b"\x1b")
        screen["colors"] = None                              # its theme "terminal": the shared one
        live(8, bg("140d0d"))
        t.file(".config/dczen/config", "theme = paper\n")
    finally:
        os.kill(pid, 9)                                      # nobody reads what it would still write
        os.waitpid(pid, 0)
        os.close(fd)
    t.env["DCOS"] = "1"                                      # a terminal that is not dcos after all
    t.start("--colors", "24bit")
    t.see("Space start")
    t.keys("t")
    t.see("Theme paper")


def test_sizes(t):
    t.clock(left=599)
    t.start()
    t.see("until")
    for w, h in ((300, 90), (120, 40), (80, 24), (60, 16), (40, 12), (30, 8), (20, 5), (10, 3), (3, 1), (1, 1), (200, 6), (12, 60)):
        for key in ("w", "?", "?", "t", "Escape", "w"):
            t.keys(key)
            t.size(w, h)
        time.sleep(.15)
        assert "ended" not in t.screen(), t.screen()
    t.size(80, 24)
    t.see("until")


def test_colors_and_ascii(t):
    t.clock(left=599, round=2)
    for args in (["--ascii"], ["--ascii", "--colors", "0"], ["--colors", "0"], ["--colors", "16", "-t", "terminal"],
                 ["--colors", "24bit", "-t", "paper"], ["--colors", "256", "-t", "mono"]):
        t.start(*args)
        t.see("until")
        if "--ascii" in args:
            assert t.screen().isascii(), t.screen()
            t.keys("w")
            t.see("This week")
            assert t.screen().isascii(), t.screen()
        colors = "[38;" in t.tmux("capture-pane", "-pe", "-t", "t")
        assert colors == ("--colors" not in args or args[1][0] == "2"), args
        t.tmux("kill-server")


def test_digits(t):
    quarters = "[\u2596-\u259f]"
    t.clock()
    digits = lambda: "\n".join(t.tmux("capture-pane", "-p", "-e", "-t", "t").split("\n")[4:18])
    t.start("--colors", "24bit", "--unicode")
    t.see("until")
    assert re.search(quarters, digits()), digits()
    assert len(set(re.findall(r"[34]8;2;\d+;\d+;\d+", digits()))) > 20, digits()      # smooth edges
    t.tmux("kill-server")
    t.start("-t", "terminal", "--colors", "24bit", "--unicode")
    t.see("until")
    assert re.search(quarters, digits()), digits()
    assert len(set(re.findall(r"\x1b\[(?:\d+;)*([39]\d)m(?=[\u2580-\u259f])", digits()))) == 1, digits()  # one color
    t.tmux("kill-server")
    t.env["TERM"] = "linux"                           # its font has only halves
    t.tmux("new-session", "-d", "-s", "t", "-x", "100", "-y", "30", f"TERM=linux {DCZEN} --unicode; sleep 60")
    t.see("until")
    assert "\u2580" in digits() and not re.search(quarters, digits()), digits()


def test_broken_files(t):
    for text in ("", "x" * 100000, "phase = work\n", "phase = what\nstate = runs\n", "phase=work\nstate=runs\nleft=nan\nlength=1500\n"
                 "at=1\nawake=1\nbegan=1\n", "phase=work\nstate=runs\nleft=1e300\nlength=-4\nat=inf\nawake=1\nbegan=1\n"):
        t.file(".local/state/dczen/now", text)
        t.run("status", code=1)
        t.run("status", "--json", code=1)
        assert "Work until" in t.run("start")
    t.file(".config/dczen/config", "work = 0\nrounds = many\nsound = perhaps\nbreak = 7\n")
    t.start()
    t.see("In the settings sound is not yes or no")
    t.keys("x", "n")
    t.wait(lambda: t.now()["length"] == "420", "not the good one")


def test_not_saved(t):
    os.makedirs(t.home + "/.local/share")
    t.file(".local/state", "")                      # no folder can be made there
    assert "could not be saved" in t.run("start", code=1)
    t.start()
    t.keys("Space")
    t.see("The clock could not be saved")
    t.see("until")
    t.keys("Space")
    t.see("Work, paused")


def test_many_at_once(t):
    t.clock(left=.1)
    with ThreadPoolExecutor(12) as pool:
        time.sleep(.2)
        list(pool.map(lambda i: t.run("start"), range(24)))
    assert t.read(t.log_path).count("\n") == 1, t.read(t.log_path)


def test_suspend_and_kill(t):
    t.tmux("new-session", "-d", "-s", "t", "-x", "80", "-y", "24", "env PS1='$ ' sh -i")
    t.keys(DCZEN, "Enter")
    t.see("Space start")
    t.keys("C-z")
    t.see("Stopped")
    t.keys("fg", "Enter")
    t.see("Space start")
    t.keys("C-c")
    t.see("$ ")
    t.gone("Space start")


def one(item):
    name, test = item
    begin = time.time()
    t = T(name)
    problem = ""
    try:
        test(t)
    except Exception:
        problem = traceback.format_exc()
    try:
        t.close()
    except AssertionError as e:
        problem += str(e)
    print(f"{'FAIL' if problem else 'ok  '} {name[5:]} ({time.time() - begin:.1f} s)", flush=True)
    return problem


wanted = sys.argv[2:]
tests = [(n, f) for n, f in list(globals().items())
         if n.startswith("test_") and (not wanted or any(w in n for w in wanted))]
with ThreadPoolExecutor(min(6, os.cpu_count() or 2)) as pool:
    problems = [p for p in pool.map(one, tests) if p]
print("\n".join(problems))
print(f"{len(tests) - len(problems)} of {len(tests)} tests passed")
sys.exit(bool(problems))
