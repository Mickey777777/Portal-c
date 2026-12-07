#!/usr/bin/env python3
"""A gamepad's reports through the real game.

Usage: python3 tests/pad_e2e.py [GAME_BINARY]
No gamepad is needed: a named pipe stands in for the device (PORTAL_C_JOYSTICK),
and a small program stands in for the Windows XInput helper (PORTAL_C_PAD_BRIDGE).
"""
import os
from pathlib import Path
import select
import stat
import struct
import subprocess
import sys
import tempfile
import time

sys.path.insert(0, str(Path(__file__).resolve().parent))
from term_e2e import Model
from input_e2e import BACK, FWD, GAME, MOVE, RIGHT, ROOT, TURN_LEFT, Terminal, packed  # noqa: E402

LEFT, TURN_RIGHT, JUMP, FIRE_A, FIRE_B, USE, CLEAR, LOOK_UP, LOOK_DOWN = 4, 32, 64, 128, 256, 512, 1024, 2048, 4096
LOOK = TURN_LEFT | TURN_RIGHT | LOOK_UP | LOOK_DOWN
FULL = 32767

# struct js_event (joystick device) and struct input_event (event device)
JS_BUTTON, JS_AXIS, JS_INIT = 1, 2, 0x80
EV_SYN, EV_KEY, EV_ABS = 0, 1, 3
ABS_X, ABS_Y, ABS_RX, ABS_RY, ABS_HAT0X, ABS_HAT0Y = 0, 1, 3, 4, 16, 17
BTN_THUMBR = 0x13e
BTN_A, BTN_B, BTN_X, BTN_Y, BTN_TL, BTN_TR = 0x130, 0x131, 0x133, 0x134, 0x136, 0x137


def js(kind, number, value):
    return struct.pack("IhBB", 0, value, kind, number)


def ev(kind, code, value):
    return struct.pack("llHHi", 0, 0, kind, code, value) + struct.pack("llHHi", 0, 0, EV_SYN, 0, 0)


class Device:
    """A named pipe where the game expects its gamepad."""

    def __init__(self, directory, name):
        self.path = str(Path(directory) / name)
        os.mkfifo(self.path)
        self.plug()

    def plug(self):
        self.fd = os.open(self.path, os.O_RDWR)  # also keeps the game's end open

    def unplug(self):
        os.close(self.fd)

    def report(self, t, data):
        t.pump(0)
        mark = len(t.rows)
        os.write(self.fd, data)
        return mark


def held(t, start, mask, expected, message, ticks=20):
    t.ticks(ticks)
    row = next((row for row in t.rows[start:] if row[1] & mask != expected), None)
    assert row is None, "%s: %r" % (message, row)


def tapped(t, mark, bit, message):
    t.until(lambda: any(btn & bit for _, btn in t.rows[mark:]), message)
    t.ticks(6)
    assert not t.rows[-1][1] & bit, message + ": the button must act once, not for as long as it is held"


def sticks_and_buttons(t, pad, stick, button, hat, hat_one):
    """stick(axis, value), button(code-or-number, down) and hat(axis, value) build the reports of one kind of device."""
    start = t.saw(pad.report(t, stick("LY", -FULL)), MOVE, FWD)
    held(t, start, MOVE, FWD, "left stick up must walk forward for as long as it is held")
    start = t.saw(pad.report(t, stick("LX", FULL)), MOVE, FWD | RIGHT)
    held(t, start, MOVE, FWD | RIGHT, "a diagonal must hold both directions")
    mark = pad.report(t, stick("LY", 0) + stick("LX", 0))
    stop = t.saw(mark, MOVE, 0)
    assert stop - mark <= 3, "letting the stick go must stop at once"
    t.saw(pad.report(t, stick("LX", -FULL)), MOVE, LEFT)
    t.saw(pad.report(t, stick("LX", 0) + stick("LY", FULL)), MOVE, BACK)
    t.saw(pad.report(t, stick("LY", 0)), MOVE, 0)

    start = t.saw(pad.report(t, stick("RX", -FULL)), LOOK, TURN_LEFT)
    held(t, start, LOOK, TURN_LEFT, "right stick to the left must turn for as long as it is held")
    t.saw(pad.report(t, stick("RX", FULL)), LOOK, TURN_RIGHT)
    t.saw(pad.report(t, stick("RX", 0) + stick("RY", -FULL)), LOOK, LOOK_UP)
    t.saw(pad.report(t, stick("RY", FULL)), LOOK, LOOK_DOWN)
    t.saw(pad.report(t, stick("RY", 0)), LOOK, 0)

    t.saw(pad.report(t, hat("X", hat_one)), MOVE, RIGHT)
    t.saw(pad.report(t, hat("X", 0) + hat("Y", -hat_one)), MOVE, FWD)
    t.saw(pad.report(t, hat("Y", 0)), MOVE, 0)

    for name, bit in (("A", JUMP), ("X", FIRE_A), ("B", FIRE_B), ("Y", USE),
                      ("LB", FIRE_A), ("RB", FIRE_B), ("R3", CLEAR)):
        mark = pad.report(t, button(name, 1))
        tapped(t, mark, bit, "button %s" % name)
        pad.report(t, button(name, 0))
        t.ticks(4)


def unplugged(t, pad, forward):
    start = t.saw(pad.report(t, forward), MOVE, FWD)
    held(t, start, MOVE, FWD, "walking before the pad is pulled out")
    t.pump(0)
    mark = len(t.rows)
    pad.unplug()
    t.saw(mark, MOVE, 0)
    t.ticks(10)
    assert all(btn & MOVE == 0 for _, btn in t.rows[-10:]), "a pad that is gone must not keep walking"
    pad.plug()
    deadline = time.monotonic() + 4  # the game looks for a pad every 2 s
    while time.monotonic() < deadline and not any(btn & MOVE == FWD for _, btn in t.rows[-3:]):
        pad.report(t, forward)
        t.delay(0.2)
    t.saw(len(t.rows), MOVE, FWD)


JS_STICK = {"LX": 0, "LY": 1, "RX": 3, "RY": 4}
JS_BUTTONS = {"A": 0, "B": 1, "X": 2, "Y": 3, "LB": 4, "RB": 5, "R3": 10}
EV_STICK = {"LX": ABS_X, "LY": ABS_Y, "RX": ABS_RX, "RY": ABS_RY}
EV_BUTTONS = {"A": BTN_A, "B": BTN_B, "X": BTN_X, "Y": BTN_Y, "LB": BTN_TL, "RB": BTN_TR, "R3": BTN_THUMBR}


def test_joystick_device(t, pad):
    # what the pad was like when it was opened presses nothing
    pad.report(t, js(JS_AXIS | JS_INIT, 1, -FULL) + js(JS_BUTTON | JS_INIT, 0, 1))
    t.ticks(8)
    assert all(btn == 0 for _, btn in t.rows[-6:]), "the state of the pad at the start must not move the player"
    sticks_and_buttons(t, pad,
                       lambda axis, value: js(JS_AXIS, JS_STICK[axis], value),
                       lambda name, down: js(JS_BUTTON, JS_BUTTONS[name], down),
                       lambda axis, value: js(JS_AXIS, 6 if axis == "X" else 7, value), FULL)
    print("joystick device: sticks walk and look, the direction pad walks, buttons act once")
    unplugged(t, pad, js(JS_AXIS, 1, -FULL))
    print("joystick device: pulled out and plugged in again")


def test_event_device(t, pad):
    sticks_and_buttons(t, pad,
                       lambda axis, value: ev(EV_ABS, EV_STICK[axis], value),
                       lambda name, down: ev(EV_KEY, EV_BUTTONS[name], down),
                       lambda axis, value: ev(EV_ABS, ABS_HAT0X if axis == "X" else ABS_HAT0Y, value), 1)
    mark = pad.report(t, ev(EV_KEY, BTN_A, 1) + ev(EV_KEY, BTN_A, 2) + ev(EV_KEY, BTN_A, 2))
    tapped(t, mark, JUMP, "a button that repeats")
    pad.report(t, ev(EV_KEY, BTN_A, 0))
    print("event device: sticks walk and look, the direction pad walks, buttons act once")
    unplugged(t, pad, ev(EV_ABS, ABS_Y, -FULL))
    print("event device: pulled out and plugged in again")


# Record how the helper starts and pass the simulated pad reports to the game.
BRIDGE = """#!/usr/bin/env python3
import os, sys, threading
here = os.path.dirname(os.path.abspath(__file__))
with open(os.path.join(here, "starts"), "a") as f:
    f.write("\\x00".join(sys.argv[1:]) + "\\n")
if os.path.exists(os.path.join(here, "mute")):
    sys.exit(1)
def listen():
    while True:
        heard = os.read(0, 64)
        if not heard:
            break
        with open(os.path.join(here, "heard"), "ab") as f:
            f.write(heard)
    open(os.path.join(here, "ended"), "w").close()
    os._exit(0)
threading.Thread(target=listen, daemon=True).start()
with open(os.path.join(here, "pid.new"), "w") as f:
    f.write(str(os.getpid()))
os.replace(os.path.join(here, "pid.new"), os.path.join(here, "pid"))  # never seen half written
lines = os.open(os.path.join(here, "lines"), os.O_RDONLY)
while True:
    os.write(1, os.read(lines, 4096))
"""


class Bridge:
    def __init__(self, directory, mute=False):
        self.dir = Path(directory) / "bridge"
        self.dir.mkdir()
        self.path = str(self.dir / "portal-pad.exe")
        Path(self.path).write_text(BRIDGE)
        os.chmod(self.path, os.stat(self.path).st_mode | stat.S_IXUSR)
        os.mkfifo(self.dir / "lines")
        self.fd = os.open(self.dir / "lines", os.O_RDWR)
        if mute:
            (self.dir / "mute").touch()

    def starts(self):
        file = self.dir / "starts"
        return [(line.split("\x00") if line else []) for line in file.read_text().splitlines()] if file.exists() else []

    def report(self, t, line):
        t.pump(0)
        mark = len(t.rows)
        os.write(self.fd, line.encode() + b"\r\n")
        return mark

    def pid(self):
        return int((self.dir / "pid").read_text())


def test_windows_bridge(t, bridge):
    t.until(lambda: (bridge.dir / "pid").exists(), "the bridge was not started")
    args = bridge.starts()[0]
    assert args == [], args

    bridge.report(t, "N")
    bridge.report(t, "P 0 0 0 0 0 0 0")
    t.ticks(6)
    assert all(btn == 0 for _, btn in t.rows[-4:]), "a pad at rest must not move the player"
    start = t.saw(bridge.report(t, "P 0 0 0 0 32767 0 0"), MOVE, FWD)
    held(t, start, MOVE, FWD, "left stick up must walk forward for as long as it is held")
    t.saw(bridge.report(t, "P 0 0 0 -32768 32767 0 0"), MOVE, FWD | LEFT)
    mark = bridge.report(t, "P 0 0 0 0 0 0 0")
    assert t.saw(mark, MOVE, 0) - mark <= 3, "letting the stick go must stop at once"
    t.saw(bridge.report(t, "P 0 0 0 0 0 32767 32767"), LOOK, TURN_RIGHT | LOOK_UP)
    t.saw(bridge.report(t, "P 8 0 0 0 0 0 0"), MOVE | LOOK, RIGHT)
    for word, bit in ((0x1000, JUMP), (0x4000, FIRE_A), (0x2000, FIRE_B), (0x8000, USE),
                      (0x0100, FIRE_A), (0x0200, FIRE_B), (0x0080, CLEAR)):
        tapped(t, bridge.report(t, "P %d 0 0 0 0 0 0" % word), bit, "button %#x" % word)
        bridge.report(t, "P 0 0 0 0 0 0 0")
        t.ticks(4)
    print("windows bridge: sticks walk and look, the direction pad walks, buttons act once")

    start = t.saw(bridge.report(t, "P 0 0 0 0 32767 0 0"), MOVE, FWD)
    held(t, start, MOVE, FWD, "walking before the pad is switched off")
    t.saw(bridge.report(t, "N"), MOVE, 0)
    t.saw(bridge.report(t, "P 0 0 0 0 32767 0 0"), MOVE, FWD)
    print("windows bridge: pad switched off and on again")

    t.until(lambda: (bridge.dir / "heard").exists() and len((bridge.dir / "heard").read_bytes()) >= 2,
            "the game must tell the bridge every second that it is still there", timeout=4)
    t.pump(0)
    mark, first = len(t.rows), bridge.pid()
    os.kill(first, 9)
    t.saw(mark, MOVE, 0)
    t.until(lambda: len(bridge.starts()) == 2 and bridge.pid() != first, "a bridge that worked must be started again",
            timeout=8)
    t.delay(0.3)
    t.saw(bridge.report(t, "P 0 0 0 0 -32768 0 0"), MOVE, BACK)
    print("windows bridge: started again after it died; the game says once a second that it is there")


def test_terminal_focus():
    with tempfile.TemporaryDirectory() as first_dir, tempfile.TemporaryDirectory() as second_dir:
        pad1, pad2 = Bridge(first_dir), Bridge(second_dir)
        first = Terminal(first_dir, win32=True, extra={"PORTAL_C_PAD_BRIDGE": pad1.path})
        second = Terminal(second_dir, win32=True, mouse=True, args=[], extra={"PORTAL_C_PAD_BRIDGE": pad2.path})

        def report(buttons=0, ly=0):
            line = "P %d 0 0 0 %d 0 0" % (buttons, ly)
            return pad1.report(first, line), pad2.report(second, line)

        def menu_shows(text):
            return any(text in "".join(cell[0] for cell in row) for row in second.screen.cells)

        try:
            first.capture, second.capture = bytearray(), bytearray()
            second.screen = Model("all")
            first.until(lambda: first.win32 and len(first.rows) >= 3 and pad1.starts(), "first game did not start")
            second.until(lambda: second.win32 and menu_shows("W/S") and pad2.starts(), "second menu did not open")
            second.send(packed("\x1b[O"))
            mark, _ = report(0x1000, FULL)  # A and the left stick, on both bridges
            first.saw(mark, MOVE, FWD)
            second.delay(0.2)
            assert menu_shows("W/S") and not menu_shows("CHAMBERS"), "background menu accepted the pad"
            for t in (first, second):
                assert b"\x1b[?1004h" in t.capture, "game must request terminal focus reports even with --no-mouse"
                t.capture = None

            first.send(b"\x1b[O")
            second.send(packed("\x1b[I"))
            report(0x1000, FULL)
            second.delay(0.15)
            assert menu_shows("W/S"), "refocusing replayed a held pad control"
            report()
            report(0x1000)
            second.until(lambda: menu_shows("A  Play"), "focused pad did not select the campaign")
            report()
            report(0x1000)
            second.until(lambda: len(second.rows) >= 3, "focused pad did not start the chamber")
            _, mark = report(ly=FULL)
            second.saw(mark, MOVE, FWD)
            first.delay(0.1)
            stopped = len(first.rows)
            first.delay(0.15)
            assert len(first.rows) == stopped, "background chamber kept running"

            second.send(packed("\x1b[O"))
            mark = first.send(b"\x1b[I")
            held(first, mark, MOVE, 0, "held stick leaked into the refocused chamber", ticks=6)
            mark, _ = report(ly=-FULL)
            first.saw(mark, MOVE, BACK)
            second.delay(0.1)
            stopped = len(second.rows)
            second.delay(0.15)
            assert len(second.rows) == stopped, "second chamber kept running after focus returned to the first"
        finally:
            first.close()
            second.close()
            os.close(pad1.fd)
            os.close(pad2.fd)
    print("two terminals: only the focused game accepts the shared Xbox pad in menus and chambers")


def test_failed_bridge(t, bridge):
    t.delay(4.5)  # a bridge that worked would be started again after 3 s
    assert len(bridge.starts()) == 1, "a bridge that never said a word must not be started over and over"
    t.saw(t.send(b"w"), MOVE, FWD)
    print("windows bridge: one that does not work is tried once; the keyboard goes on working")


class Monitor:
    """portal-c --pad: says on its output what the pad reports."""

    def __init__(self, directory, extra):
        env = dict(os.environ, HOME=str(directory), PORTAL_C_JOYSTICK=str(Path(directory) / "no-joystick"))
        env.update(extra)
        self.proc = subprocess.Popen([str(GAME), "--pad"], stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                                     stderr=subprocess.DEVNULL, env=env, cwd=ROOT)
        self.text = ""

    def expect(self, *wanted, timeout=4.0):
        deadline = time.monotonic() + timeout
        while not all(w in self.text for w in wanted):
            left = deadline - time.monotonic()
            assert left > 0, "--pad did not print %r; it printed:\n%s" % (wanted, self.text)
            if select.select([self.proc.stdout], [], [], left)[0]:
                data = os.read(self.proc.stdout.fileno(), 4096)
                assert data, "--pad ended; it printed:\n" + self.text
                self.text += data.decode()
        self.text = ""

    def close(self):
        self.proc.terminate()
        self.proc.wait(timeout=2)
        self.proc.stdout.close()


def test_monitor(directory):
    pad = Device(directory, "js-pad")
    bridge = Bridge(directory)
    monitor = Monitor(directory, {"PORTAL_C_JOYSTICK": pad.path, "PORTAL_C_PAD_BRIDGE": bridge.path})
    try:
        monitor.expect("joystick devices (/dev/input/js*)    %s: gamepad" % pad.path, "gamepad: gamepad")
        os.write(pad.fd, js(JS_BUTTON, 0, 1) + js(JS_BUTTON, 0, 0) + js(JS_AXIS, 3, -FULL) + js(JS_BUTTON, 9, 1))
        monitor.expect("button 0x130 (A) down", "=> jump", "button 0x130 (A) up", "<= jump",
                       "axis 0x03 (right stick, sideways) -", "=> turn left",
                       "button 0x13d (left stick pressed) down   - the game has no use for it")
        os.write(bridge.fd, b"N\r\n")
        monitor.expect("no Xbox pad is connected to Windows")
        os.write(bridge.fd, b"P 16384 0 0 0 0 0 0\r\n")
        monitor.expect("Windows XInput (portal-pad.exe)      an Xbox pad", "button 0x133 (X) down", "=> blue rift")
        pad.unplug()
        monitor.expect("gamepad: Xbox pad (Windows)", "<= turn left")
    finally:
        monitor.close()
    print("--pad: says where a pad was found, what it reports and what that does")


def test_campaign_clear(directory):
    levels = Path(directory) / "campaign"
    levels.mkdir()
    for index, name in enumerate(("First chamber", "Second chamber"), 1):
        (levels / ("%02d.lvl" % index)).write_text(
            "name: %s\nhint: Keyboard test hint\npad_hint: Controller test hint\nface: E\nmap:\n######\n#S..E#\n######\n" % name)
    pad = Device(directory, "js-pad")
    t = Terminal(directory, mouse=True, args=["--levels", str(levels)], extra={"PORTAL_C_JOYSTICK": pad.path})

    def expect(text):
        t.until(lambda: any(text in "".join(cell[0] for cell in row) for row in t.screen.cells),
                "screen did not show " + text, timeout=5)

    def press_a():
        pad.report(t, js(JS_BUTTON, 0, 1) + js(JS_BUTTON, 0, 0))

    try:
        t.screen = Model("all")
        expect("W/S")
        pad.report(t, js(JS_BUTTON, 4, 1))
        expect("A  Select")
        t.send(b"\x1b[I\x1b[105;1:3u")  # terminal focus and a keyboard release
        t.delay(0.15)
        expect("A  Select")
        t.send(b"i")  # no menu action; change only the active controls
        expect("W/S")
        pad.report(t, js(JS_BUTTON, 4, 0))
        t.delay(0.15)
        expect("W/S")
        press_a()
        expect("CHAMBERS")
        expect("A  Play")
        expect("Controller test hint")
        t.send(b"\x1b[<35;2;2M")  # mouse motion switches the unchanged selection's hints
        expect("Enter  Play")
        expect("Keyboard test hint")
        press_a()
        for name, action in (("First chamber", "next level"), ("Second chamber", "menu")):
            expect(name)
            expect(" LB  RB ")
            assert not any("Controller test hint" in "".join(cell[0] for cell in row) for row in t.screen.cells), \
                "level hints belong in the chamber list"
            if name == "First chamber":
                pad.report(t, js(JS_BUTTON, 7, 1) + js(JS_BUTTON, 7, 0))
                expect("Start resume")
                t.send(b"i")
                expect("Esc resume")
                pad.report(t, js(JS_BUTTON, 7, 1) + js(JS_BUTTON, 7, 0))
                expect(" LB  RB ")
            pad.report(t, js(JS_AXIS, 1, -FULL))
            expect("CHAMBER CLEAR")
            expect("[A] " + action)
            t.send(b"i")  # an inactive action on the result screen
            expect("[Enter] " + action)
            expect("[V] watch replay")
            pad.report(t, js(JS_BUTTON, 4, 1) + js(JS_BUTTON, 4, 0))
            expect("[A] " + action)
            pad.report(t, js(JS_AXIS, 1, 0))
            press_a()
        expect("CHAMBERS")
    finally:
        t.close()
        pad.unplug()
    print("campaign: pad A advances to the next chamber and returns after the last one")


def main():
    test_terminal_focus()
    with tempfile.TemporaryDirectory(prefix="pad-e2e-", dir=ROOT) as directory:
        test_monitor(directory)
    with tempfile.TemporaryDirectory(prefix="pad-clear-") as directory:
        test_campaign_clear(directory)
    for mute, test in ((False, test_windows_bridge), (True, test_failed_bridge)):
        terminal = None
        with tempfile.TemporaryDirectory(prefix="pad-e2e-", dir=ROOT) as directory:
            try:
                bridge = Bridge(directory, mute)
                terminal = Terminal(directory, extra={"PORTAL_C_PAD_BRIDGE": bridge.path})
                terminal.until(lambda: len(terminal.rows) >= 3, "game did not start")
                test(terminal, bridge)
            finally:
                if terminal is not None:
                    terminal.close()
            if not mute:
                deadline = time.monotonic() + 3
                while not (bridge.dir / "ended").exists() and time.monotonic() < deadline:
                    time.sleep(0.05)
                assert (bridge.dir / "ended").exists(), "the bridge must see its input end when the game is gone"
                print("windows bridge: its input ends with the game")
    for test, name in ((test_joystick_device, "js-pad"), (test_event_device, "event-pad")):
        terminal = None
        with tempfile.TemporaryDirectory(prefix="pad-e2e-", dir=ROOT) as directory:
            try:
                pad = Device(directory, name)
                terminal = Terminal(directory, extra={"PORTAL_C_JOYSTICK": pad.path})
                terminal.until(lambda: len(terminal.rows) >= 3, "game did not start")
                test(terminal, pad)
            finally:
                if terminal is not None:
                    terminal.close()
    print("gamepad end to end: ALL PASSED")


if __name__ == "__main__":
    main()
