#!/usr/bin/env python3
"""What the game sends must mean the same picture on every terminal.

The game runs on a pseudo terminal that is answered by a small terminal model.
Terminals differ in what "repeat the last character" (REP, CSI n b) repeats:
  all    any character                       (xterm, iTerm2, Termius, Ghostty)
  ascii  single-byte characters only; after a block glyph it does nothing
                                             (macOS Terminal, tmux 3.4)
  none   nothing: the code is ignored
The game may only use the code where it works, so the screen of each of these
terminals has to equal, frame by frame, the screen of one that repeats
everything.

Usage: python3 tests/term_e2e.py [GAME_BINARY]
No terminal emulator or external Python packages are required.
"""
import codecs
import fcntl
import math
import os
from pathlib import Path
import pty
import re
import select
import signal
import struct
import subprocess
import sys
import tempfile
import termios
import time

ROOT = Path(__file__).resolve().parents[1]
GAME = Path(sys.argv[1] if len(sys.argv) > 1 else ROOT / "portal-c").resolve()
COLS, ROWS = 170, 50
FRAME = re.compile(rb"\x1b\[\?2026h.*?\x1b\[\?2026l", re.S)  # what lies between frames is not picture


class Model:
    """Cursor, colours and cells of a terminal; `rep` says what REP repeats."""

    def __init__(self, rep):
        self.rep = rep
        self.cells = [[(" ", None, None, False)] * COLS for _ in range(ROWS)]
        self.x = self.y = 0
        self.fg = self.bg = None
        self.rev = False
        self.last = None
        self.decode = codecs.getincrementaldecoder("utf-8")("replace")
        self.pending = ""
        self.reps_after_glyph = 0

    def put(self, ch):
        self.x = min(self.x, COLS - 1)  # autowrap is off: the last column is overwritten
        self.cells[self.y][self.x] = (ch, self.fg, self.bg, self.rev)
        self.x += 1

    def sgr(self, ps):
        i = 0
        while i < len(ps):
            p = ps[i]
            if p == 0:
                self.fg = self.bg = None
                self.rev = False
            elif p == 7:
                self.rev = True
            elif p == 27:
                self.rev = False
            elif p in (38, 48) and i + 2 < len(ps) and ps[i + 1] == 5:
                if p == 38:
                    self.fg = ps[i + 2]
                else:
                    self.bg = ps[i + 2]
                i += 2
            elif p in (38, 48) and i + 4 < len(ps) and ps[i + 1] == 2:
                rgb = tuple(ps[i + 2:i + 5])
                if p == 38:
                    self.fg = rgb
                else:
                    self.bg = rgb
                i += 4
            i += 1

    def feed(self, data):
        """Take output bytes; return the answers a terminal would send back."""
        text = self.pending + self.decode.decode(data)
        answers = b""
        i, n = 0, len(text)
        while i < n:
            c = text[i]
            if c != "\x1b":
                if c >= " ":
                    self.put(c)
                    self.last = c
                i += 1
                continue
            if i + 1 >= n:
                break  # the rest of the escape code has not arrived yet
            if text[i + 1] != "[":
                i += 2
                continue
            j = i + 2
            while j < n and not "@" <= text[j] <= "~":
                j += 1
            if j >= n:
                break
            body, final = text[i + 2:j], text[j]
            i = j + 1
            if body == "?" and final == "u":
                answers += b"\x1b[?11u"
            if body[:1] in ("?", "<", ">", "="):
                continue  # modes, keyboard protocol: no effect on the cells
            nums = [int(t) if t.isdigit() else 0 for t in body.split(";")] if body else []
            if final == "H":
                self.y = min(ROWS - 1, max(0, (nums[0] if nums else 1) - 1))
                self.x = min(COLS - 1, max(0, (nums[1] if len(nums) > 1 else 1) - 1))
            elif final == "C":
                self.x = min(COLS - 1, self.x + max(1, nums[0] if nums else 1))
            elif final == "m":
                self.sgr(nums or [0])
            elif final == "J":
                self.cells = [[(" ", None, self.bg, False)] * COLS for _ in range(ROWS)]
            elif final == "b":
                glyph = self.last is not None and ord(self.last) > 126
                self.reps_after_glyph += glyph
                if self.last is not None and (self.rep == "all" or (self.rep == "ascii" and not glyph)):
                    for _ in range(max(1, nums[0] if nums else 1)):
                        self.put(self.last)
            elif final == "n" and nums == [6]:
                answers += b"\x1b[%d;%dR" % (self.y + 1, min(self.x, COLS - 1) + 1)
            elif final == "n" and nums == [5]:
                answers += b"\x1b[0n"
        self.pending = text[i:]
        return answers


def play(rep, seconds=2.5):
    """Run the game on a terminal of that kind; return everything it sent."""
    turns = " ".join("t %.1f w 1" % (-25 * math.sin(i / 90 * math.pi * 1.5)) for i in range(90))
    with tempfile.TemporaryDirectory() as home:
        master, slave = pty.openpty()
        fcntl.ioctl(slave, termios.TIOCSWINSZ, struct.pack("HHHH", ROWS, COLS, 0, 0))
        env = dict(os.environ, HOME=home, TERM="xterm-256color", PORTAL_C_QUALITY="1",
                   PORTAL_C_AUTOPILOT="w 20 " + turns + " f 20 w 600",
                   PORTAL_C_LOG=str(Path(home) / "perf.log"),
                   PORTAL_C_JOYSTICK=str(Path(home) / "no-joystick"))
        env.pop("PORTAL_C_NOREP", None)
        proc = subprocess.Popen([str(GAME), "--play", str(ROOT / "levels/01_first_rift.lvl"), "--no-mouse"],
                                stdin=slave, stdout=slave, stderr=slave, env=env, cwd=ROOT,
                                start_new_session=True)
        os.close(slave)
        term, sent, start = Model(rep), bytearray(), time.monotonic()
        try:
            while time.monotonic() - start < seconds:
                if proc.poll() is not None:
                    raise AssertionError("game exited unexpectedly (%s)" % proc.returncode)
                if not select.select([master], [], [], 0.02)[0]:
                    continue
                data = os.read(master, 1 << 16)
                sent += data
                answers = term.feed(data)
                if answers:
                    os.write(master, answers)
        finally:
            try:
                os.killpg(proc.pid, signal.SIGTERM)
            except ProcessLookupError:
                pass
            proc.wait(timeout=5)
            os.close(master)
        return bytes(sent)


def check(rep):
    sent = play(rep)
    frames = FRAME.findall(sent)
    assert len(frames) > 60, "only %d frames on a terminal that repeats %s" % (len(frames), rep)
    shown, meant = Model(rep), Model("all")
    for number, frame in enumerate(frames, 1):
        shown.feed(frame)
        meant.feed(frame)
        wrong = [(y, x) for y in range(ROWS) for x in range(COLS) if shown.cells[y][x] != meant.cells[y][x]]
        if wrong:
            y, x = wrong[0]
            raise AssertionError(
                "terminal that repeats %s: frame %d shows %d wrong cells, first at row %d column %d: %r instead of %r"
                % (rep, number, len(wrong), y + 1, x + 1, shown.cells[y][x][0], meant.cells[y][x][0]))
    glyph_cells = sum(ord(c[0]) > 126 for row in meant.cells for c in row)
    assert glyph_cells > 100, "the picture has no block glyphs to test with"
    return len(frames), shown.reps_after_glyph


def main():
    assert Model("all").feed(b"\x1b[2;1H\xe2\x96\x88\x1b[3b\x1b[6n") == b"\x1b[2;5R"
    assert Model("ascii").feed(b"\x1b[2;1H\xe2\x96\x88\x1b[3b\x1b[6n") == b"\x1b[2;2R"
    assert Model("ascii").feed(b"\x1b[1;1H \x1b[3b\x1b[6n") == b"\x1b[1;5R"
    assert Model("none").feed(b"\x1b[1;1H \x1b[3b\x1b[6n") == b"\x1b[1;2R"

    failures = []
    for rep in ("ascii", "none", "all"):
        try:
            frames, reps = check(rep)
            # where it works it has to be used: it is a large part of what keeps frames small
            if rep == "all":
                assert reps > 100, "block glyph runs are not repeated on a terminal that could (%d)" % reps
            else:
                assert reps == 0, "%d repeats sent after a block glyph" % reps
            print("ok  terminal that repeats %-5s  %d frames, %d repeats after a block glyph" % (rep, frames, reps))
        except AssertionError as err:
            failures.append(str(err))
            print("FAIL", err)
    if failures:
        sys.exit(1)
    print("terminal picture tests passed")


if __name__ == "__main__":
    main()
