#!/usr/bin/env python3
"""Test of portal-server: rooms, pairing and carrying bytes between two players.

A real server process is started on a free port and plain sockets play the
part of the games (the messages are those of common/proto.h).  Checked:
greeting and version refusal, the room list (also per game version), joining,
that what one player sends reaches exactly the partner - both ways, in bulk,
past a partner who stops reading for a while, and for many pairs at once -,
that a player who leaves takes the partner's connection and the room along,
that nobody can hold the server up (strangers, the silent, players who never
read what is sent to them), and the --max and --per-address limits.

usage: server_test.py [SERVER_BINARY]        (make server-test)
"""
import os, random, select, signal, socket, struct, subprocess, sys, time

server_bin = os.path.abspath(sys.argv[1] if len(sys.argv) > 1 else "./portal-server")

LOBBY_VERSION, NAME_CAP, TITLE_CAP = 1, 24, 40
L_HELLO, L_LIST, L_CREATE, L_JOIN = 0x40, 0x41, 0x42, 0x43
L_WELCOME, L_ROOMS, L_CREATED, L_PAIRED, L_ERROR = 0x60, 0x61, 0x62, 0x63, 0x64
LE_VERSION, LE_FULL, LE_NO_ROOM, LE_PROTOCOL = 1, 2, 3, 4

failures = []


def check(what, ok, detail=""):
    print("%-58s %s" % (what, "ok" if ok else "FAILED " + str(detail)))
    if not ok:
        failures.append(what)


def free_port():
    s = socket.socket()
    s.bind(("127.0.0.1", 0))
    port = s.getsockname()[1]
    s.close()
    return port


def start_server(*extra):
    port = free_port()
    proc = subprocess.Popen([server_bin, "--port", str(port), "--quiet"] + list(extra),
                            stdout=subprocess.DEVNULL, stderr=subprocess.STDOUT)
    return proc, port


def connect(port):
    """The server may still be starting: try for a few seconds.  (No connection is
    made just to see whether it is up - that one would count against --max.)"""
    for _ in range(100):
        try:
            return socket.create_connection(("127.0.0.1", port), timeout=5)
        except ConnectionRefusedError:
            time.sleep(0.05)
    raise SystemExit("the server did not start listening")


def cpu_ticks(pid):
    """CPU time the process has used so far, in clock ticks (100 a second)."""
    fields = open("/proc/%d/stat" % pid).read().rsplit(")", 1)[1].split()
    return int(fields[11]) + int(fields[12])


def dropped_while_sending(sock, data, seconds=10):
    """Keeps sending without ever reading; True once the server has closed the connection."""
    sock.setblocking(False)
    end = time.time() + seconds
    while time.time() < end:
        try:
            if select.select([], [sock], [], 0.2)[1]:
                sock.send(data)
        except BlockingIOError:
            pass
        except OSError:
            return True
    return False


def pad(text, cap):
    return text.encode()[:cap - 1].ljust(cap, b"\0")


def unpad(raw):
    return raw.split(b"\0")[0].decode()


class Player:
    def __init__(self, port, name=None, game=5, lobby=LOBBY_VERSION):
        self.s = connect(port)
        self.name = name
        if name is not None:
            self.send(L_HELLO, struct.pack(">BBH", lobby, 0, game) + pad(name, NAME_CAP))

    def send(self, mtype, payload=b""):
        self.s.sendall(struct.pack(">BBH", mtype, 0, len(payload)) + payload)

    def read(self, n, timeout=5):
        """Exactly n bytes; fewer when the server closed the connection or time ran out."""
        got, end = b"", time.time() + timeout
        while len(got) < n and time.time() < end:
            if not select.select([self.s], [], [], max(0, end - time.time()))[0]:
                break
            try:
                part = self.s.recv(n - len(got))
            except OSError:
                break
            if not part:
                break
            got += part
        return got

    def recv(self, timeout=5):
        """One message: (type, payload), or (None, b"") when there is none."""
        hdr = self.read(4, timeout)
        if len(hdr) < 4:
            return None, b""
        mtype, _, length = struct.unpack(">BBH", hdr)
        return mtype, self.read(length, timeout)

    def closed(self, timeout=3):
        """True when the server has closed this connection (and sent nothing more)."""
        if not select.select([self.s], [], [], timeout)[0]:
            return False
        try:
            return self.s.recv(1) == b""
        except OSError:
            return True

    def rooms(self):
        self.send(L_LIST)
        mtype, p = self.recv()
        if mtype != L_ROOMS or len(p) < 4:
            return None, None
        playing, n = struct.unpack(">HB", p[:3])
        out = []
        for i in range(n):
            r = p[4 + i * (2 + NAME_CAP + TITLE_CAP):]
            out.append((struct.unpack(">H", r[:2])[0], unpad(r[2:2 + NAME_CAP]),
                        unpad(r[2 + NAME_CAP:2 + NAME_CAP + TITLE_CAP])))
        return playing, out

    def create(self, title):
        self.send(L_CREATE, pad(title, TITLE_CAP))
        mtype, p = self.recv()
        return struct.unpack(">H", p)[0] if mtype == L_CREATED and len(p) == 2 else None

    def join(self, room):
        self.send(L_JOIN, struct.pack(">H", room))

    def paired(self):
        mtype, p = self.recv()
        if mtype != L_PAIRED or len(p) != 2 + NAME_CAP:
            return None
        return p[0], unpad(p[2:])

    def close(self):
        self.s.close()


def pair(port, a_name, b_name, title="chamber"):
    a, b = Player(port, a_name), Player(port, b_name)
    a.recv(), b.recv()
    b.join(a.create(title))
    return a, b, a.paired(), b.paired()


def exchange(a, b, size, seed):
    """a sends `size` random bytes while b sends as many back; both must arrive unchanged."""
    rnd = random.Random(seed)
    out_a, out_b = rnd.randbytes(size), rnd.randbytes(size)
    todo = {a.s: memoryview(out_a), b.s: memoryview(out_b)}
    got = {a.s: bytearray(), b.s: bytearray()}
    a.s.setblocking(False), b.s.setblocking(False)
    end = time.time() + 20
    while time.time() < end and (len(got[a.s]) < size or len(got[b.s]) < size):
        r, w, _ = select.select([a.s, b.s], [s for s in todo if len(todo[s])], [], 1)
        for s in r:
            part = s.recv(65536)
            if not part:
                end = 0
            got[s] += part
        for s in w:
            todo[s] = todo[s][s.send(todo[s][:65536]):]
    a.s.setblocking(True), b.s.setblocking(True)
    return bytes(got[b.s]) == out_a and bytes(got[a.s]) == out_b


proc, port = start_server("--hello-timeout", "1", "--stall-timeout", "2")
try:
    # ---- greeting -------------------------------------------------------------
    a = Player(port, "ann")
    mtype, p = a.recv()
    check("hello is answered with a welcome", mtype == L_WELCOME and len(p) == 4 and p[0] == LOBBY_VERSION, (mtype, p))
    check("the welcome counts the players online", mtype == L_WELCOME and struct.unpack(">H", p[2:4])[0] == 1, p)

    old = Player(port, "old", lobby=LOBBY_VERSION + 1)
    mtype, p = old.recv()
    check("another lobby version is refused", mtype == L_ERROR and p[:1] == bytes([LE_VERSION]), (mtype, p))
    check("... and that connection is closed", old.closed())

    # ---- rooms ----------------------------------------------------------------
    playing, rooms = a.rooms()
    check("no rooms on a fresh server", playing == 0 and rooms == [], (playing, rooms))

    room = a.create("Hold the Door")
    check("creating a room returns its number", room is not None and room > 0, room)

    b = Player(port, "bob")
    b.recv()
    playing, rooms = b.rooms()
    check("the room is listed with its owner and title", rooms == [(room, "ann", "Hold the Door")], rooms)

    other = Player(port, "newer", game=6)
    other.recv()
    playing, rooms = other.rooms()
    check("players of another game version do not see it", rooms == [], rooms)
    other.join(room)
    mtype, p = other.recv()
    check("... and cannot join it", mtype == L_ERROR and p[:1] == bytes([LE_NO_ROOM]), (mtype, p))
    playing, rooms = other.rooms()
    check("... but stay connected", rooms == [], rooms)

    b.join(9999)
    mtype, p = b.recv()
    check("joining a room that does not exist is an error", mtype == L_ERROR and p[:1] == bytes([LE_NO_ROOM]), (mtype, p))

    # ---- pairing --------------------------------------------------------------
    b.join(room)
    pa, pb = a.paired(), b.paired()
    check("the owner is told its partner, as first player", pa == (0, "bob"), pa)
    check("the joiner is told the owner, as second player", pb == (1, "ann"), pb)
    playing, rooms = other.rooms()
    check("a full room is no longer listed", rooms == [], rooms)
    watcher = Player(port, "watch")
    watcher.recv()
    playing, rooms = watcher.rooms()
    check("the game in progress is counted", playing == 1, playing)

    # ---- carrying bytes -------------------------------------------------------
    a.s.sendall(b"\x01\x00\x00\x02hi")
    check("what the owner sends reaches the joiner", b.read(6) == b"\x01\x00\x00\x02hi")
    b.s.sendall(b"\x05\x00\x00\x00")
    check("what the joiner sends reaches the owner", a.read(4) == b"\x05\x00\x00\x00")
    check("300 KB each way at the same time arrive unchanged", exchange(a, b, 300000, 1))

    blob = random.Random(2).randbytes(32000000)  # more than the sockets on the way can hold
    a.s.setblocking(False)
    sent, got, end = 0, bytearray(), time.time() + 30
    stall = time.time() + 1.0  # the joiner does not read for the first second
    while len(got) < len(blob) and time.time() < end:
        r, w, _ = select.select([b.s] if time.time() > stall else [], [a.s] if sent < len(blob) else [], [], 0.1)
        if w:
            sent += a.s.send(blob[sent:sent + 65536])
        if r:
            got += b.s.recv(65536)
    a.s.setblocking(True)
    check("32 MB past a partner who stops reading for a second", bytes(got) == blob, "%d of %d" % (len(got), len(blob)))

    # ---- leaving --------------------------------------------------------------
    a.s.sendall(b"\x0c\x00\x00\x00")
    a.close()
    check("the last bytes before leaving still arrive", b.read(4) == b"\x0c\x00\x00\x00")
    check("the partner's connection ends with it", b.closed())
    playing, rooms = watcher.rooms()
    check("the finished game is no longer counted", playing == 0, playing)

    c = Player(port, "cat")
    c.recv()
    c.create("Courier")
    c.close()
    time.sleep(0.3)
    playing, rooms = watcher.rooms()
    check("a room disappears when its owner leaves", rooms == [], rooms)

    # ---- many pairs -----------------------------------------------------------
    pairs = [pair(port, "host%d" % i, "guest%d" % i, "room %d" % i) for i in range(20)]
    check("20 pairs find each other", all(x[2] == (0, "guest%d" % i) and x[3] == (1, "host%d" % i)
                                          for i, x in enumerate(pairs)))
    for i, (x, y, _, _) in enumerate(pairs):
        x.s.sendall(b"from host %d" % i)
        y.s.sendall(b"from guest %d" % i)
    check("... and each hears only its own partner",
          all(y.read(len(b"from host %d" % i)) == b"from host %d" % i and
              x.read(len(b"from guest %d" % i)) == b"from guest %d" % i for i, (x, y, _, _) in enumerate(pairs)))
    playing, rooms = watcher.rooms()
    check("20 games in progress are counted", playing == 20, playing)
    for x, y, _, _ in pairs:
        x.close(), y.close()

    owners = [Player(port, "wait%d" % i) for i in range(3)]
    for i, o in enumerate(owners):
        o.recv()
        o.create("room %d" % i)
    playing, rooms = watcher.rooms()
    check("who waits longest is listed first", [r[1] for r in rooms] == ["wait0", "wait1", "wait2"], rooms)
    for o in owners:
        o.close()

    # ---- strangers ------------------------------------------------------------
    web = Player(port)
    web.s.sendall(b"GET / HTTP/1.1\r\nHost: x\r\n\r\n")
    check("something that is not our protocol is dropped", web.closed())
    t0 = time.time()
    silent = Player(port)
    check("a connection that never says hello is dropped", silent.closed(4) and time.time() - t0 < 3.5)
    eager = Player(port, "eager")
    eager.recv()
    eager.create("first")
    eager.s.sendall(b"\x05\x00\x00\x00")
    check("a waiting owner who talks before a partner came is dropped", eager.closed())

    # ---- holding the server up ------------------------------------------------
    greedy = Player(port, "greedy")
    greedy.recv()
    asks = struct.pack(">BBH", L_LIST, 0, 0) * 16384
    check("a player who never reads the answers is dropped", dropped_while_sending(greedy.s, asks))

    talker, deaf, _, _ = pair(port, "talker", "deaf")
    check("a game whose partner stops reading for good is ended", dropped_while_sending(talker.s, b"\0" * 65536))

    time.sleep(0.5)
    before = cpu_ticks(proc.pid)
    time.sleep(1.0)
    busy = cpu_ticks(proc.pid) - before
    check("the server rests when nobody talks", busy < 10, "%d ticks of CPU in a second" % busy)
    playing, rooms = watcher.rooms()
    check("the server still answers after all that", playing == 0 and rooms == [], (playing, rooms))
finally:
    proc.send_signal(signal.SIGTERM)
    try:
        check("the server stops on SIGTERM", proc.wait(timeout=5) == 0)
    except subprocess.TimeoutExpired:
        proc.kill()
        check("the server stops on SIGTERM", False)

# ---- a full server -------------------------------------------------------------
proc, port = start_server("--max", "2")
try:
    one, two = Player(port, "one"), Player(port, "two")
    one.recv(), two.recv()
    three = Player(port, "three")
    mtype, p = three.recv()
    check("a full server says so", mtype == L_ERROR and p[:1] == bytes([LE_FULL]), (mtype, p))
    check("... and closes that connection", three.closed())
    one.close()
    time.sleep(0.3)
    four = Player(port, "four")
    mtype, p = four.recv()
    check("a place that became free can be taken", mtype == L_WELCOME, mtype)
finally:
    proc.kill()
    proc.wait()

# ---- one address ------------------------------------------------------------------
proc, port = start_server("--per-address", "2")
try:
    one, two = Player(port, "one"), Player(port, "two")
    one.recv(), two.recv()
    three = Player(port, "three")
    mtype, p = three.recv()
    check("one address gets only so many connections", mtype == L_ERROR and p[:1] == bytes([LE_FULL]), (mtype, p))
finally:
    proc.kill()
    proc.wait()

print("FAILED: " + "; ".join(failures) if failures else "server: ALL PASSED")
sys.exit(1 if failures else 0)
