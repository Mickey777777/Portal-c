#!/usr/bin/env python3
"""Exercise real terminal bytes through the input thread and game loop.

Usage: python3 tests/input_e2e.py [GAME_BINARY]
No terminal emulator, joystick, or external Python packages are required.
"""
import fcntl
import os
from pathlib import Path
import pty
import select
import signal
import struct
import subprocess
import sys
import tempfile
import termios
import time

from term_e2e import Model


FWD, BACK, RIGHT, TURN_LEFT, SPRINT = 1, 2, 8, 16, 8192
MOVE = 15
COLS, ROWS = 170, 50
ROOT = Path(__file__).resolve().parents[1]
GAME = Path(sys.argv[1] if len(sys.argv) > 1 else ROOT / "portal-c").resolve()


class Terminal:
    def __init__(self, directory, win32=False, mouse=False, pixels=None, cell=(8, 16), extra=None,
                 size=(COLS, ROWS), kitty_flags=11, args=None):
        self.home = Path(directory)
        self.knows_win32 = win32        # Windows Terminal: mode 9001 turns keys into press/release reports
        self.win32 = False              # ... and that mode is on
        self.kitty_flags = kitty_flags  # None = silent, bit 2 = reports event types
        # mode 1016 (mouse reports in pixels): None = no answer, False = "unknown mode", True = knows it;
        # "liar" switches it on but goes on saying it is off, "mute" switches it on and says nothing more,
        # "iterm2" calls it permanently off whatever its state (iTerm2 looks the mode up as 10016) and switches too
        self.knows_pixels = pixels
        self.pixels = False             # ... and that mode is on
        self.told_off = False           # the game asked for cells again (mode 1016 off)
        self.cell = cell                # the answer to "how big is a cell" (CSI 16 t), None = no answer
        self.answers_attributes = True  # a terminal answers "what are you?" (ESC [ c)
        self.holding = False            # see split(): answers wait behind unfinished input
        self.held = b""
        self.trace = Path(directory) / "input.trace"
        master, slave = pty.openpty()
        self.fd = master
        fcntl.ioctl(slave, termios.TIOCSWINSZ, struct.pack("HHHH", size[1], size[0], 0, 0))
        env = dict(os.environ, HOME=str(directory), TERM="xterm-256color",
                   PORTAL_C_TRACE=str(self.trace), PORTAL_C_QUALITY="1",
                   PORTAL_C_LOG=str(Path(directory) / "perf.log"),
                   PORTAL_C_JOYSTICK=str(Path(directory) / "no-joystick"))
        env.pop("PORTAL_C_AUTOPILOT", None)
        env.update(extra or {})         # e.g. a stand-in for a gamepad: see pad_e2e.py
        if args is None:
            args = ["--play", str(ROOT / "levels/01_first_rift.lvl")]
        self.proc = subprocess.Popen(
            [str(GAME), *args] + ([] if mouse else ["--no-mouse"]) +
            ["--ascii"], stdin=slave, stdout=slave, stderr=slave,
            env=env, cwd=ROOT, start_new_session=True)
        os.close(slave)
        self.rows = []
        self.yaws = []
        self.pixels_asked = False
        self.output = b""
        self.capture = None
        self.screen = None
        self.reader = None
        self.partial = ""

    def send(self, data):
        self.pump(0)
        mark = len(self.rows)
        os.write(self.fd, data)
        return mark

    def pump(self, timeout=0.02):
        if select.select([self.fd], [], [], timeout)[0]:
            try:
                data = os.read(self.fd, 131072)
            except OSError:
                data = b""
            if self.capture is not None:
                self.capture.extend(data)
            if self.screen is not None:
                self.screen.feed(data)
            self.output += data
            if self.knows_win32:
                on, off = self.output.rfind(b"\x1b[?9001h"), self.output.rfind(b"\x1b[?9001l")
                if on != off:
                    self.win32 = on > off
                    self.output = self.output.replace(b"\x1b[?9001h", b"").replace(b"\x1b[?9001l", b"")
            on, off = self.output.rfind(b"\x1b[?1016h"), self.output.rfind(b"\x1b[?1016l")
            if on != off:
                self.pixels = on > off and bool(self.knows_pixels)
                self.pixels_asked = self.pixels_asked or on > off
                self.told_off = self.told_off or off > on
                self.output = self.output.replace(b"\x1b[?1016h", b"").replace(b"\x1b[?1016l", b"")
            # Match across read boundaries; answer only complete queries.
            for query, reply in ((b"\x1b[5n", b"\x1b[0n"),
                                 (b"\x1b[6n", b"\x1b[1;5R"),
                                 (b"\x1b[c", b"\x1b[?1;2c" if self.answers_attributes else b""),
                                 (b"\x1b[?u", b"\x1b[?%du" % self.kitty_flags if self.kitty_flags is not None else b""),
                                 (b"\x1b[?2026$p", b"\x1b[?2026;2$y"),
                                 (b"\x1b[?9001$p", b"\x1b[?9001;%d$y" %
                                  ((1 if self.win32 else 2) if self.knows_win32 else 0)),
                                 (b"\x1b[?1016$p", self.pixel_answer()),
                                 (b"\x1b[16t", b"\x1b[6;%d;%dt" % (self.cell[1], self.cell[0]) if self.cell else b"")):
                while query in self.output:
                    self.output = self.output.replace(query, b"", 1)
                    if self.holding:
                        self.held += reply
                    elif reply:
                        os.write(self.fd, reply)
            self.output = self.output[-128:]
        if self.reader is None and self.trace.exists():
            self.reader = self.trace.open()
        if self.reader is not None:
            self.partial += self.reader.read()
            lines = self.partial.split("\n")
            self.partial = lines.pop()
            for line in lines:
                fields = line.split()
                if fields:
                    self.rows.append((int(fields[0]), int(fields[-1])))
                    self.yaws.append(float(fields[2]))
        if self.proc.poll() is not None:
            raise AssertionError("game exited unexpectedly (%s)" % self.proc.returncode)

    def pixel_answer(self):
        knows = self.knows_pixels
        if knows is None or (knows == "mute" and self.pixels_asked):
            return b""
        if not knows:
            return b"\x1b[?1016;0$y"
        if knows == "iterm2":
            return b"\x1b[?1016;4$y"
        return b"\x1b[?1016;%d$y" % (1 if self.pixels and knows is True else 2)

    def until(self, condition, message, timeout=2.0):
        deadline = time.monotonic() + timeout
        while not condition():
            if time.monotonic() >= deadline:
                raise AssertionError(message + "; recent trace: " + repr(self.rows[-12:]))
            self.pump()

    def ticks(self, count):
        target = len(self.rows) + count
        self.until(lambda: len(self.rows) >= target, "simulation stopped")

    def delay(self, seconds):
        deadline = time.monotonic() + seconds
        while time.monotonic() < deadline:
            self.pump(min(0.02, max(0, deadline - time.monotonic())))

    def saw(self, mark, mask, expected):
        self.until(lambda: any(btn & mask == expected for _, btn in self.rows[mark:]),
                   "input %d did not become %d" % (mask, expected))
        return next(i for i in range(mark, len(self.rows))
                    if self.rows[i][1] & mask == expected)

    def neutral(self):
        self.ticks(14)
        assert all(btn & MOVE == 0 for _, btn in self.rows[-2:]), "movement did not expire"

    def close(self):
        if self.proc.poll() is None:
            self.proc.send_signal(signal.SIGTERM)
            try:
                self.proc.wait(timeout=2)
            except subprocess.TimeoutExpired:
                self.proc.kill()
                self.proc.wait()
        if self.reader is not None:
            self.reader.close()
        os.close(self.fd)


def continuous(t, start, mask, expected, message):
    rows = t.rows[start:]
    assert rows, "no simulation ticks while checking " + message
    missing = [(tick, btn) for tick, btn in rows if btn & mask != expected]
    assert not missing, message + "; missing input at: " + repr(missing[:8])


def brake(t, code=b"b"):
    mark = t.send(code)
    stop = t.saw(mark, MOVE | TURN_LEFT, 0)
    assert stop - mark <= 2, "brake did not stop legacy movement immediately"
    t.ticks(3)
    assert all(btn & (MOVE | TURN_LEFT) == 0 for _, btn in t.rows[-3:]), "brake retained legacy input"


def test_legacy_start(t):
    # A held key must move continuously through the initial OS repeat delay.
    start = t.saw(t.send(b"w"), MOVE, FWD)
    t.delay(0.5)
    continuous(t, start, MOVE, FWD, "movement stopped before the first repeat")
    for _ in range(15):
        t.send(b"w")
        t.delay(1 / 30)
    continuous(t, start, MOVE, FWD, "movement stopped between the press and keyboard repeats")
    last = len(t.rows)
    stop = t.saw(last, MOVE, 0)
    assert stop - last <= 12, "repeat kept walking after release"
    t.neutral()
    print("legacy start: uninterrupted through 500 ms repeat delay and repeated movement")


def test_legacy_diagonal(t):
    # Ordinary terminals repeat only the newest held key. Both axes must stay
    # active throughout its initial delay and the following repeat stream.
    t.saw(t.send(b"w"), MOVE, FWD)
    t.delay(0.1)
    start = t.saw(t.send(b"d"), MOVE, FWD | RIGHT)
    t.delay(0.5)
    continuous(t, start, MOVE, FWD | RIGHT, "diagonal stopped before the newest key repeated")
    for _ in range(36):
        t.send(b"d")
        t.delay(1 / 30)
    continuous(t, start, MOVE, FWD | RIGHT, "newest-key repeats lost the other diagonal axis")
    last = len(t.rows)
    stop = t.saw(last, MOVE, 0)
    assert stop - last <= 12, "diagonal stayed active after repetition stopped"
    t.neutral()
    print("legacy diagonal: W+D stays continuous with only D repeating")

    # Adding a new axis while already walking must wait for its first repeat
    # without allowing the old direction's shorter repeat lease to expire.
    t.saw(t.send(b"w"), MOVE, FWD)
    for _ in range(8):
        t.delay(1 / 30)
        t.send(b"w")
    start = t.saw(t.send(b"d"), MOVE, FWD | RIGHT)
    t.delay(0.5)
    for _ in range(8):
        t.send(b"d")
        t.delay(1 / 30)
    continuous(t, start, MOVE, FWD | RIGHT, "adding an axis interrupted a running diagonal")

    # An older chord member selecting again returns to that single direction.
    start = t.saw(t.send(b"w"), MOVE, FWD)
    t.ticks(5)
    continuous(t, start, MOVE, FWD, "reselecting W did not clear the diagonal")
    brake(t)
    print("legacy direction changes: add an axis while walking, reselect one direction, brake")


def split(t, head, tail, gap):
    """One escape code that the network delivers in two pieces, `gap` seconds
    apart.  A terminal sends such a code in one go and its bytes stay in order,
    so anything it says afterwards - answers included - comes behind the tail."""
    t.holding = True
    t.send(head)
    t.delay(gap)
    t.send(tail)
    t.holding = False
    if t.held:
        os.write(t.fd, t.held)
        t.held = b""


def halted(t, message, settle=0.15, watch=0.25):
    t.delay(settle)
    before = len(t.rows)
    t.delay(watch)
    assert len(t.rows) == before, message


def test_split_codes(t):
    # On a link with jitter and loss the two halves of an escape code can lie
    # far apart.  They are still one code: no Esc key (the pause menu), no key
    # presses made of its pieces ("[" lowers the mouse sensitivity and saves it).
    settings = t.home / ".portal-c" / "mouse"
    for head, tail in ((b"\x1b[<35;4", b"0;12M"), (b"\x1b", b"[<35;41;12M"),
                       (b"\x1b[<35;42;1", b"2M"), (b"\x1b", b"[<35;43;12M"),
                       (b"\x1b[", b"0n"), (b"\x1b", b"[0n")):
        before = len(t.rows)
        split(t, head, tail, 0.2)
        t.ticks(10)
        assert len(t.rows) - before >= 16, "the game stood still while %r + %r arrived" % (head, tail)
    assert not settings.exists(), "pieces of an escape code were taken for key presses"
    print("split escape codes: mouse reports and answers in two pieces 200 ms apart stay one code")

    # The Esc key itself is a lone ESC byte too.  What tells it apart is that
    # nothing belongs to it: the terminal's next answer follows instead.
    t.send(b"\x1b")
    halted(t, "Esc did not open the menu")
    t.send(b"\x1b")
    t.ticks(6)
    t.answers_attributes = False  # a terminal that says nothing: the key still works, later
    t.send(b"\x1b")
    halted(t, "Esc did not open the menu on a silent terminal", settle=0.8)
    t.send(b"\x1b")
    t.delay(0.8)
    t.ticks(6)
    t.answers_attributes = True
    print("Esc key: opens and closes the menu, also on a terminal that answers nothing")


def test_focus(t):
    # Only the window that has the keyboard can send a key.  A "focus gained"
    # report that went missing must not leave the game deaf and frozen.
    t.send(b"\x1b[O")
    halted(t, "losing the focus did not stop the game")
    t.saw(t.send(b"w"), MOVE, FWD)
    brake(t)
    print("focus: a key press ends a lost focus without a focus report")


def run(t):
    test_split_codes(t)
    test_focus(t)
    test_legacy_start(t)
    test_legacy_diagonal(t)

    mark = t.send(b"wds")
    start = t.saw(mark, MOVE, BACK | RIGHT)
    t.ticks(4)
    continuous(t, start, MOVE, BACK | RIGHT, "opposite key must replace only its own axis")
    brake(t, b"B")
    t.saw(t.send(b"w"), MOVE, FWD)
    brake(t, b"\x7f")
    t.saw(t.send(b"wj"), FWD | TURN_LEFT, FWD | TURN_LEFT)
    brake(t)
    print("legacy stop: B and Backspace stop movement; brake clears looking too")

    # The same parser must preserve real press/repeat/release reports.
    t.send(b"\x1b[?11u\x1b[119;2:1u")  # Shift-W, explicit press
    mark = t.saw(len(t.rows), FWD | SPRINT, FWD | SPRINT)
    t.ticks(35)
    assert all(btn & (FWD | SPRINT) == FWD | SPRINT for _, btn in t.rows[mark:]), "explicit press expired"
    mark = t.send(b"\x1b[119;2:2u")
    t.saw(mark, FWD | SPRINT, FWD | SPRINT)
    mark = t.send(b"\x1b[119;2:3u")
    stop = t.saw(mark, FWD | SPRINT, 0)
    assert stop - mark <= 2, "explicit release was delayed"
    print("kitty reports: held movement, repeat, sprint and immediate release")

    # CSI cursor keys may omit the default press type, just like CSI u.
    mark = t.send(b"\x1b[D")
    start = t.saw(mark, TURN_LEFT, TURN_LEFT)
    t.ticks(10)
    assert all(btn & TURN_LEFT for _, btn in t.rows[start:]), "kitty arrow press expired"
    mark = t.send(b"\x1b[1;1:3D")
    stop = t.saw(mark, TURN_LEFT, 0)
    assert stop - mark <= 2, "kitty arrow release was delayed"

    t.saw(t.send(b"\x1b[119;1:1u"), FWD, FWD)
    mark = t.send(b"\x1b[O\x1b[I")
    t.saw(mark, MOVE, 0)
    t.ticks(8)
    assert all(btn & MOVE == 0 for _, btn in t.rows[-8:]), "focus change retained a key"

    t.saw(t.send(b"\x1b[119;1:1u"), FWD, FWD)
    t.send(b"p")
    t.delay(0.1)
    t.send(b"sw")  # menu navigation must never become movement on resume
    t.delay(0.05)
    mark = t.send(b"p")
    t.saw(mark, MOVE, 0)
    t.ticks(4)
    assert all(btn & MOVE == 0 for _, btn in t.rows[-4:]), "pause leaked navigation into movement"

    t.saw(t.send(b"\x1b[119;1:1u"), FWD, FWD)
    t.send(b"h")
    t.delay(0.1)
    mark = t.send(b"w")  # dismiss help
    t.saw(mark, MOVE, 0)
    t.ticks(4)
    assert all(btn & MOVE == 0 for _, btn in t.rows[-4:]), "help dismissal leaked movement"

    t.saw(t.send(b"\x1b[119;1:1u"), FWD, FWD)
    mark = t.send(b"r")
    t.saw(mark, MOVE, 0)
    t.ticks(4)
    assert all(btn & MOVE == 0 for _, btn in t.rows[-4:]), "restart retained a key"
    print("focus, pause, help and restart: no stuck keys or menu input leaks")


# win32-input-mode: Windows Terminal reports every key as a Windows key event,
#   ESC [ virtual key ; scan code ; character ; down ; modifier state ; repeats _
VK_SHIFT, VK_ESC, VK_LEFT, VK_D, VK_W = 0x10, 0x1B, 0x25, 0x44, 0x57
SHIFT_DOWN, EXTENDED = 0x10, 0x100


def key(vk, char=0, down=True, state=0, scan=0):
    if isinstance(char, str):
        char = ord(char)
    return b"\x1b[%d;%d;%d;%d;%d;1_" % (vk, scan, char, 1 if down else 0, state)


def packed(text):
    """Characters that are not key presses, handed over as key events anyway:
    older Windows console hosts pass a terminal's answers and mouse reports on
    like this, ESC without a key and the rest with the key that would type it."""
    keys = {"[": (0xDB, 0x1A, 0), "<": (0xBC, 0x33, SHIFT_DOWN), ";": (0xBA, 0x27, 0), "M": (0x4D, 0x32, SHIFT_DOWN)}
    out = b""
    for ch in text:
        vk, scan, state = keys.get(ch) or ((0, 0, 0) if ch == "\x1b" else (ord(ch.upper()), 0, 0))
        out += key(vk, ch, True, state, scan) + key(vk, ch, False, state, scan)
    return out


def released(t, code, mask, message):
    mark = t.send(code)
    stop = t.saw(mark, mask, 0)
    assert stop - mark <= 2, message


def test_win32(t):
    t.until(lambda: t.win32, "the game did not ask for key press and release reports (mode 9001)")

    # Down means down until the release: no repeats are needed to keep walking,
    # and nothing is left to guess when the key goes up.
    start = t.saw(t.send(key(VK_W, "w")), MOVE, FWD)
    t.delay(2.0)
    continuous(t, start, MOVE, FWD, "a held key stopped although it was not released")
    released(t, key(VK_W, "w", down=False), MOVE, "the release of a held key was delayed")
    t.saw(t.send(key(VK_W, "w")), MOVE, FWD)
    t.delay(0.05)
    released(t, key(VK_W, "w", down=False), MOVE, "a tap kept walking after the key went up")
    print("win32 key reports: a held key walks until its release, a tap stops at once")

    # The keyboard repeats a held key as further presses; they change nothing.
    start = t.saw(t.send(key(VK_W, "w")), MOVE, FWD)
    for _ in range(12):
        t.delay(1 / 30)
        t.send(key(VK_W, "w"))
    continuous(t, start, MOVE, FWD, "keyboard repeats interrupted a held key")
    released(t, key(VK_W, down=False), MOVE, "a release that names no character was not understood")

    t.saw(t.send(key(VK_W, "w")), MOVE, FWD)
    start = t.saw(t.send(key(VK_D, "d")), MOVE, FWD | RIGHT)
    t.delay(1.0)
    continuous(t, start, MOVE, FWD | RIGHT, "two held keys did not stay a diagonal")
    mark = t.send(key(VK_D, "d", down=False))
    assert t.saw(mark, MOVE, FWD) - mark <= 2, "releasing one of two keys did not leave the other"
    released(t, key(VK_W, "w", down=False), MOVE, "the second release was delayed")
    print("win32 key reports: repeats, releases without a character, two keys at once")

    # Shift is a key of its own here: its press must not be anything by itself.
    t.send(key(VK_SHIFT, state=SHIFT_DOWN))
    t.saw(t.send(key(VK_W, "W", state=SHIFT_DOWN)), FWD | SPRINT, FWD | SPRINT)
    released(t, key(VK_W, "W", down=False, state=SHIFT_DOWN), FWD | SPRINT, "sprint release was delayed")
    t.send(key(VK_SHIFT, down=False))
    start = t.saw(t.send(key(VK_LEFT, state=EXTENDED)), TURN_LEFT, TURN_LEFT)
    t.delay(0.5)
    continuous(t, start, TURN_LEFT, TURN_LEFT, "a held arrow key stopped although it was not released")
    released(t, key(VK_LEFT, down=False, state=EXTENDED), TURN_LEFT, "arrow key release was delayed")
    print("win32 key reports: Shift sprints, arrow keys hold and release")

    t.send(key(VK_ESC, 27))
    halted(t, "the Esc key did not open the menu")
    t.send(key(VK_ESC, 27, down=False) + key(VK_ESC, 27))
    t.ticks(6)
    t.send(key(VK_ESC, 27, down=False))

    # An ESC that comes without a key is the start of an escape code, never the
    # Esc key, and what follows it belongs to that code, not to the keyboard.
    settings = t.home / ".portal-c" / "mouse"
    for code in ("\x1b[0n", "\x1b[<35;40;12M", "\x1b[?1;2c"):
        before = len(t.rows)
        t.send(packed(code))
        t.ticks(12)
        assert len(t.rows) - before >= 12
    assert not settings.exists(), "the characters of a packed escape code were taken for key presses"
    start = t.saw(t.send(key(0, "w") + key(0, "w", down=False)), MOVE, FWD)  # text without a key still types
    brake(t, key(0, "b"))
    print("win32 key reports: Esc key, escape codes and text packed as key events")

    # The mode must not outlive the game: the shell would get key reports.
    t.delay(1.2)
    log = (t.home / "perf.log").read_text()
    assert "key-up=win32" in log, "the log does not say that key releases are reported: " + log[-200:]
    t.proc.send_signal(signal.SIGTERM)
    deadline = time.monotonic() + 2
    while t.proc.poll() is None and time.monotonic() < deadline:
        try:
            t.pump()
        except AssertionError:
            break
    try:
        t.pump(0.2)
    except AssertionError:
        pass
    assert not t.win32, "key reports were left on when the game ended"
    print("win32 key reports: logged, and turned off when the game ends")


def glide(t, x0, x1, y, step):
    """The pointer moves from x0 to x1 (in the terminal's units: cells or pixels), a few reports a tick."""
    x = x0
    while x != x1:
        x += step if x1 > x else -step
        t.send(b"\x1b[<35;%d;%dM" % (x, y))  # motion, no button
        t.delay(1 / 200)


def turned(t, before):
    t.ticks(20)  # the view catches up with the pointer
    return t.yaws[-1] - before


def test_pixel_mouse(t):
    # The terminal knows mode 1016 and the size of a cell: the game switches it
    # on and reads reports as pixels - 80 pixels are 10 cells of 8, not 80 cells.
    t.until(lambda: t.pixels, "mode 1016 was not switched on")
    t.delay(0.2)
    t.send(b"\x1b[<35;300;200M")  # where the pointer is
    t.ticks(20)
    yaw = t.yaws[-1]
    glide(t, 300, 380, 200, 2)
    got, want = turned(t, yaw), 10 * 4.5 / COLS  # a window width turns 4.5 rad
    assert abs(got - want) < 0.01, "80 pixels turned the view %.3f rad, 10 cells should be %.3f" % (got, want)
    t.delay(1.2)
    log = (t.home / "perf.log").read_text()
    assert "mouse=pixels" in log, "the performance log should say mouse=pixels: " + log[-200:]
    # The mode must not outlive the game: the shell would get pixels where it expects cells.
    t.proc.send_signal(signal.SIGTERM)
    deadline = time.monotonic() + 2
    while t.proc.poll() is None and time.monotonic() < deadline:
        try:
            t.pump()
        except AssertionError:
            break
    try:
        t.pump(0.2)
    except AssertionError:
        pass
    assert not t.pixels, "mouse reports in pixels were left on when the game ended"
    print("pixel mouse: mode 1016 switched on, 80 pixels turn the view by 10 cells, off again at the end")


def test_cell_mouse(t):
    # A terminal that does not know mode 1016: never asked to switch it on, and
    # reports stay cells.
    t.delay(0.5)
    assert not t.pixels_asked, "mode 1016 was switched on in a terminal that does not know it"
    t.send(b"\x1b[<35;30;12M")
    t.ticks(20)
    yaw = t.yaws[-1]
    glide(t, 30, 40, 12, 1)
    got, want = turned(t, yaw), 10 * 4.5 / COLS
    assert abs(got - want) < 0.01, "10 cells turned the view %.3f rad, should be %.3f" % (got, want)
    print("cell mouse: a terminal without mode 1016 keeps reporting cells")


def cells_turn_the_view(t):
    t.send(b"\x1b[<35;30;12M")
    t.ticks(20)
    yaw = t.yaws[-1]
    glide(t, 30, 40, 12, 1)
    got, want = turned(t, yaw), 10 * 4.5 / COLS
    assert abs(got - want) < 0.01, "10 cells turned the view %.3f rad, should be %.3f" % (got, want)


def test_unconfirmed_pixels(t):
    # The terminal switches to pixels when asked, but does not say that the mode
    # is on (it says "off", or nothing at all).  The game then reads cells - so
    # it has to take the request back, or every report would be far beyond the
    # window: the pointer at the edge for good, the middle near the top left.
    t.until(lambda: t.pixels_asked, "mode 1016 was not asked for")
    t.until(lambda: not t.pixels, "mode 1016 was left on although the terminal never said it is on", timeout=3.0)
    t.delay(0.2)
    cells_turn_the_view(t)
    print("pixel mouse: a mode the terminal does not confirm (%s) is switched off again" % t.knows_pixels)


def test_permanently_off(t):
    # iTerm2: "mode 1016 is permanently off" - and yet it would switch to pixels
    # if asked, without ever admitting it.  Taken at its word: not asked.
    t.delay(0.8)
    assert not t.pixels_asked, "mode 1016 was switched on in a terminal that calls it permanently off"
    cells_turn_the_view(t)
    print("pixel mouse: a terminal that calls mode 1016 permanently off (iTerm2) is not asked for it")


def test_stray_pixels(t):
    # Reports in pixels although nobody asked this terminal for them (the mode
    # was left on by another program): no place in the window, so they are not
    # looked at, and the terminal is told to send cells.
    t.delay(0.5)
    t.send(b"\x1b[<35;30;12M")
    t.ticks(20)
    yaw = t.yaws[-1]
    t.told_off = False
    for x in (600, 610, 620):
        t.send(b"\x1b[<35;%d;300M" % x)
        t.delay(0.05)
    got = turned(t, yaw)
    assert abs(got) < 1e-3, "reports beyond the window turned the view %.3f rad" % got
    t.until(lambda: t.told_off, "the terminal was not told to report cells again", timeout=3.0)
    cells_turn_the_view(t)
    print("pixel mouse: reports beyond the window are dropped and cells asked for again")


def test_no_cell_size(t):
    # The terminal knows the mode but not how big its cells are: pixels could
    # not be turned into cells, so the mode stays off.
    t.delay(0.8)
    assert not t.pixels_asked, "mode 1016 was switched on without knowing the size of a cell"
    print("pixel mouse: stays off while the size of a cell is not known")


def test_resize_gate():
    with tempfile.TemporaryDirectory(prefix="resize-e2e-") as directory:
        t = Terminal(directory, size=(COLS - 1, ROWS))
        try:
            t.capture = bytearray()

            def resize(cols, rows):
                t.capture.clear()
                fcntl.ioctl(t.fd, termios.TIOCSWINSZ, struct.pack("HHHH", rows, cols, 0, 0))

            def notice(cols, rows):
                dimensions = b"%d columns x %d rows" % (cols, rows)
                t.until(lambda: dimensions in t.capture and b"RESIZE TERMINAL" in t.capture,
                        "missing resize notice for %dx%d" % (cols, rows))

            notice(COLS - 1, ROWS)
            assert b"170 columns x 50 rows" in t.capture
            t.send(b"w\r")
            resize(COLS, ROWS - 1)
            notice(COLS, ROWS - 1)
            assert not t.trace.exists(), "level opened below minimum size"
            resize(COLS, ROWS)
            t.ticks(6)
            assert all(btn == 0 for _, btn in t.rows), "blocked startup input reached play"
            t.saw(t.send(b"\x1b[119;1:1u"), MOVE, FWD)
            resize(COLS - 1, ROWS + 1)
            notice(COLS - 1, ROWS + 1)
            t.send(b"w\r\x1b[27u")
            halted(t, "simulation advanced behind the resize notice")
            mark = len(t.rows)
            resize(COLS + 1, ROWS)
            t.ticks(8)
            assert all(btn == 0 for _, btn in t.rows[mark:]), "held or blocked input survived resizing"
            print("resize gate: both dimensions enforced, simulation and input paused, automatic resume")
        finally:
            t.close()


def wait_for_keyboard_warning(t):
    def visible(text):
        return any(text in "".join(cell[0] for cell in row) for row in t.screen.cells)

    t.until(lambda: visible("This terminal has not reported key releases.") and visible("Enter / Space"),
            "missing keyboard warning", timeout=4)
    assert visible("Press B or Backspace")
    assert visible("Windows Terminal 1.25+")
    assert visible("WSL2 profile (e.g. Ubuntu)")
    assert visible("In the game folder, run ./portal-c.")
    assert visible("macOS  /  iTerm2 3.5.6+ or kitty 0.20.0+")
    assert visible("ssh user@host")
    assert visible("On that server, run ./portal-c")
    assert not t.trace.exists(), "game started before the warning was acknowledged"


def test_keyboard_warning():
    # A terminal can implement CSI u while declining the event-types flag.
    # Positive replies and actual releases may also arrive after the timeout.
    for flags, late in ((9, None), (None, b"\x1b[?11u"), (None, b"\x1b[119;1:3u"), (11, None)):
        with tempfile.TemporaryDirectory(prefix="keyboard-e2e-") as directory:
            t = Terminal(directory, kitty_flags=flags)
            try:
                t.screen = Model("all")
                if late:
                    wait_for_keyboard_warning(t)
                    t.send(late)
                elif flags == 9:
                    wait_for_keyboard_warning(t)
                    t.send(b" ")
                t.ticks(4)
                assert all(btn == 0 for _, btn in t.rows), "warning input leaked into play"
            finally:
                t.close()
    print("keyboard warning: partial and silent replies, confirmed support, late reply and real release")


def main():
    test_resize_gate()
    test_keyboard_warning()
    for test, win32 in ((run, False), (test_win32, True)):
        terminal = None
        with tempfile.TemporaryDirectory(prefix="input-e2e-", dir=ROOT) as directory:
            try:
                terminal = Terminal(directory, win32, kitty_flags=None)
                if not win32:
                    terminal.screen = Model("all")
                    wait_for_keyboard_warning(terminal)
                    terminal.send(b"\r")
                    terminal.screen = None
                terminal.until(lambda: len(terminal.rows) >= 3, "game did not start")
                test(terminal)
            finally:
                if terminal is not None:
                    terminal.close()
    for test, pixels, cell in ((test_pixel_mouse, True, (8, 16)), (test_cell_mouse, False, (8, 16)),
                               (test_no_cell_size, True, None), (test_unconfirmed_pixels, "liar", (8, 16)),
                               (test_unconfirmed_pixels, "mute", (8, 16)), (test_permanently_off, "iterm2", (8, 16)),
                               (test_stray_pixels, False, (8, 16))):
        terminal = None
        with tempfile.TemporaryDirectory(prefix="input-e2e-", dir=ROOT) as directory:
            try:
                terminal = Terminal(directory, mouse=True, pixels=pixels, cell=cell)
                terminal.until(lambda: len(terminal.rows) >= 3, "game did not start")
                test(terminal)
            finally:
                if terminal is not None:
                    terminal.close()
    print("terminal input end to end: ALL PASSED")


if __name__ == "__main__":
    main()
