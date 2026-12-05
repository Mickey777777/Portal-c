#!/usr/bin/env python3
"""A gamepad's reports through the real game.

Usage: python3 tests/pad_e2e.py [GAME_BINARY]
No gamepad is needed: a named pipe stands in for the device (PORTAL_C_JOYSTICK).
"""
import os
from pathlib import Path
import struct
import sys
import tempfile
import time

sys.path.insert(0, str(Path(__file__).resolve().parent))
from input_e2e import BACK, FWD, MOVE, RIGHT, ROOT, TURN_LEFT, Terminal  # noqa: E402

LEFT, TURN_RIGHT, JUMP, FIRE_A, FIRE_B, USE, CLEAR, LOOK_UP, LOOK_DOWN = 4, 32, 64, 128, 256, 512, 1024, 2048, 4096
LOOK = TURN_LEFT | TURN_RIGHT | LOOK_UP | LOOK_DOWN
FULL = 32767

# struct js_event (joystick device) and struct input_event (event device)
JS_BUTTON, JS_AXIS, JS_INIT = 1, 2, 0x80
EV_SYN, EV_KEY, EV_ABS = 0, 1, 3
ABS_X, ABS_Y, ABS_RX, ABS_RY, ABS_HAT0X, ABS_HAT0Y = 0, 1, 3, 4, 16, 17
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

    for name, bit in (("A", JUMP), ("X", FIRE_A), ("B", FIRE_B), ("Y", USE), ("LB", CLEAR), ("RB", FIRE_A)):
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
JS_BUTTONS = {"A": 0, "B": 1, "X": 2, "Y": 3, "LB": 4, "RB": 5}
EV_STICK = {"LX": ABS_X, "LY": ABS_Y, "RX": ABS_RX, "RY": ABS_RY}
EV_BUTTONS = {"A": BTN_A, "B": BTN_B, "X": BTN_X, "Y": BTN_Y, "LB": BTN_TL, "RB": BTN_TR}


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


def main():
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
