#!/usr/bin/env python3
"""End-to-end co-op test: two real portal-c processes play all the chambers.

A portal-server is started on this machine, and a host and a guest on pseudo
terminals: the host opens a room on the server, the guest joins it, and from
then on everything the two tell each other passes through the server.
Their keyboards are replaced by scripts (PORTAL_C_AUTOPILOT,
see client/play.c): they wait for doors, for the partner's rifts or for the
partner itself, like two people talking to each other would.  The first
chamber is restarted once on the way, to check that both sides start again
together.  Passes when both games report every chamber cleared and exit.

Chamber 7 needs a hand on the window: a script that wants its terminal
narrower or wider says so in its log ("squeeze CHAMBER PERCENT"), and this
program then really resizes that game's pseudo terminal (TIOCSWINSZ, which
makes the kernel send it SIGWINCH) - the way a player drags the window edge.
Chamber 8 needs only eyes: each script in turn stands on an eye plate, looks
at its picture and waits until the other one has done the same ("v").
In chamber 9 the host carries a perspective cube across the acid with a look,
and the guest waits until it lies there ("c") before it takes it over.
In chamber 10 the host hangs the cube on the far wall, in the air; the guest
opens a rift on its side and one on a wall, walks through, and holds the door
open from over there until the host has followed.

usage: coop_e2e.py [GAME_BINARY] [SERVER_BINARY]        (make e2e)
"""
import fcntl, os, pty, select, shutil, signal, socket, struct, subprocess, sys, tempfile, termios, time

game = os.path.abspath(sys.argv[1] if len(sys.argv) > 1 else "./portal-c")
server_bin = os.path.abspath(sys.argv[2] if len(sys.argv) > 2 else "./portal-server")

# one script per chamber, in the language of tests/simtest.c plus the waits of client/play.c
P1 = [
    "g 4.5 3.5 R g 4.5 3.5 d 2 g 6.5 4.5 g 8.5 4.5 g 14.7 3.5",
    "d 4 g 6.5 2.5 g 3.4 2.5 t 180 e g 6.5 2.5 g 10.8 4.5 t 0 e w 20 g 10.3 4.5 g 11.5 2.5 d 2 g 12.5 4.5 g 14.5 4.5 g 18.7 3.5",
    "d 1 g 6.5 2.5 t 0 f 12 w 100 g 18.5 2.5 x g 20.7 3.5",
    "g 3.5 2.5 t 90 A g 17.5 2.5 t 90 B d 1 g 19.5 2.5 g 19.5 4.5 g 19.7 6.5",
    "p g 14.5 7.5 t 90 f 14 g 3.5 6.6 t -90 e g 3.5 7.5 t 90 f 14 g 13.1 5.5 t 180 e w 20 g 16.5 5.5 g 18.5 5.5 q x g 20.7 6.5",
    "t 0 A g 4.5 5.5 g 11.5 5.5 t -104.04 B g 4.5 5.5 g 4.5 3.5 p t 0 f 12 w 110 g 20.7 3.5",
    "g 6.5 7.5 g 12.5 7.5 s 100 b n 19.5 4.5 w 40 s 0 b g 6.5 7.5 g 6.5 3.5 g 24.7 3.5",
    "g 6.5 1.5 g 13.5 1.5 t 90 b v w 20 g 6.5 1.5 g 6.5 6.5 g 26.7 6.5",
    "n 14.5 9 a 0 -10.76 e a 0 0 g 7.6 5.5 w 20 e d 1 g 7.5 1.5 g 12.5 1.5 g 16.5 9.0 g 19.0 9.0 g 24.7 5.5",
    "a -14.04 -5.27 e g 7.6 2.5 a 0 1.5 w 10 e d 1 g 3.5 4.3 g 3.5 6.5 g 2.5 7.5 G 0.6 7.5 w 20 g 14.5 1.3",
]
P2 = [
    "d 1 g 6.5 2.5 g 8.5 2.5 g 10.5 3.5 n 8.5 4.5 w 20 g 14.7 3.5",
    "g 7.5 3.5 d 1 g 12.5 2.5 g 14.5 2.5 g 16.5 3.5 n 14.5 4.5 w 20 g 18.7 3.5",
    "g 4.5 4.5 n 18.5 2.5 w 10 d 2 g 6.5 5.5 g 14.5 5.5 g 20.7 3.5",
    "p g 3.5 7.5 t 90 f 30 g 17.5 5.5 n 19.5 4.5 w 20 g 19.7 6.5",
    "g 3.5 2.5 t 90 A g 14.5 2.5 t 90 B d 2 g 19.5 2.5 g 19.5 4.5 g 20.7 6.5",
    "g 17.5 3.5 t 180 A g 15.5 5.5 g 13.5 5.5 t -75.96 B g 16.5 5.5 g 20.7 3.5",
    "b g 6.5 4.5 g 19.5 4.5 s 100 b x s 0 g 24.7 4.5",
    "b g 6.5 7.5 g 20.5 7.5 g 23.5 4.5 g 23.5 1.5 g 22.5 1.5 t 148.57 b x g 23.5 1.5 g 26.7 7.5",
    "g 14.5 9.0 c 13.2 5.5 a -110.5 0 e g 20.0 9.0 g 21.5 7.3 a -90 0 w 10 e x g 24.7 6.5",
    "c 19.4 2.5 w 20 g 7.5 6.5 a -18.6 1.4 A g 2.5 7.5 a 180 0 B G 0.6 7.5 w 20 g 17.5 7.5 x g 15.5 1.3",
]
COLS, ROWS = 200, 50
NARROW_COLS = 170  # a full squeeze must fit inside the playable window range


work = tempfile.mkdtemp(prefix="portal-c-e2e-")


def spawn(name, args, script):
    home = os.path.join(work, name)
    os.makedirs(home)
    log = os.path.join(work, name + ".log")
    pid, fd = pty.fork()
    if pid == 0:
        env = dict(os.environ, HOME=home, TERM="xterm-256color", PORTAL_C_AUTOPILOT="|".join(script),
                   PORTAL_C_AUTOLOG=log, PORTAL_C_LOG=os.path.join(home, "perf.log"),
                   PORTAL_C_JOYSTICK=os.path.join(home, "no-joystick"))
        os.execve(game, [game, "--name", name] + args, env)
    fcntl.ioctl(fd, termios.TIOCSWINSZ, struct.pack("HHHH", ROWS, COLS, 0, 0))
    return {"name": name, "pid": pid, "fd": fd, "log": log, "alive": True, "asked": 0, "widths": [],
            "query_tail": b""}


def hand_on_the_window(p):
    """Resize the terminal of a game whose script asked for it."""
    if not os.path.exists(p["log"]):
        return
    asks = [l.split() for l in open(p["log"]).read().splitlines() if l.startswith("squeeze ")]
    for ask in asks[p["asked"]:]:
        cols = COLS - round((COLS - NARROW_COLS) * int(ask[2]) / 100)
        fcntl.ioctl(p["fd"], termios.TIOCSWINSZ, struct.pack("HHHH", ROWS, cols, 0, 0))
        p["widths"].append(cols)
    p["asked"] = len(asks)


def start_server():
    probe = socket.socket()
    probe.bind(("127.0.0.1", 0))
    port = probe.getsockname()[1]
    probe.close()
    log = open(os.path.join(work, "server.log"), "w")
    proc = subprocess.Popen([server_bin, "--port", str(port)], stdout=log, stderr=subprocess.STDOUT)
    for _ in range(100):
        try:
            socket.create_connection(("127.0.0.1", port), timeout=1).close()
            return proc, "127.0.0.1:%d" % port
        except OSError:
            time.sleep(0.05)
    raise SystemExit("portal-server did not start listening")


server, address = start_server()
procs = [spawn("host", ["--server", address, "--host"], P1)]
procs.append(spawn("guest", ["--server", address, "--join"], P2))  # waits until the host's room is there

deadline = time.time() + 330
while any(p["alive"] for p in procs) and time.time() < deadline:
    live = [p for p in procs if p["alive"]]
    ready, _, _ = select.select([p["fd"] for p in live], [], [], 0.2)
    for p in live:
        hand_on_the_window(p)
        if p["fd"] in ready:
            try:
                data = os.read(p["fd"], 65536)
                if not data:
                    p["alive"] = False
                else:
                    wire = p["query_tail"] + data
                    if b"\x1b[?u" in wire:
                        os.write(p["fd"], b"\x1b[?11u")
                    p["query_tail"] = wire[-3:]
            except OSError:
                p["alive"] = False
        if p["alive"] and os.waitpid(p["pid"], os.WNOHANG)[0]:
            p["alive"] = False

failures = []
for p in procs:
    if p["alive"]:
        failures.append(p["name"] + " did not finish in time")
        os.kill(p["pid"], signal.SIGKILL)
    text = open(p["log"]).read() if os.path.exists(p["log"]) else ""
    lines = text.splitlines()
    cleared = [l.split()[1] for l in lines if l.startswith("clear ")]
    if cleared != [str(i + 1) for i in range(len(P1))]:
        failures.append("%s cleared %s, expected 1..%d" % (p["name"], cleared or "nothing", len(P1)))
    if not any(l.startswith("restart 1 ") for l in lines):
        failures.append(p["name"] + " did not restart chamber 1 with its partner")
    if p["widths"] != [NARROW_COLS, COLS]:
        failures.append("%s's window went through the widths %s, expected %s" % (p["name"], p["widths"], [NARROW_COLS, COLS]))
    print("%-5s %s" % (p["name"], "; ".join(lines) if lines else "(no log)"))
server.send_signal(signal.SIGTERM)
server.wait()
said = open(os.path.join(work, "server.log")).read()
if "host and guest play" not in said:
    failures.append("the server did not put the two in a room: " + (said.strip().splitlines() or ["(no output)"])[-1])
print("server " + "; ".join(l.split("  ", 1)[-1] for l in said.strip().splitlines()[4:]))
shutil.rmtree(work, ignore_errors=True)
print("FAILED: " + "; ".join(failures) if failures else "co-op end to end: ALL PASSED")
sys.exit(1 if failures else 0)
