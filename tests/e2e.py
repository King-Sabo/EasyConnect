#!/usr/bin/env python3
"""End-to-end tests: the real tools on the two ends of a simulated cable.

usage: e2e.py <dir with easyserver_test, easyclient_test, easytun_test> shell|connect|tunnel|l3
"""
import collections
import fcntl
import hashlib
import os
import pty
import re
import select
import shutil
import signal
import socket
import struct
import subprocess
import sys
import tempfile
import termios
import threading
import time

BIN, WHAT = os.path.abspath(sys.argv[1]), sys.argv[2]
TMP = tempfile.mkdtemp(prefix="ece2e")
SKIP = 77
PROCS = []


class Cable:
    """Two FIFOs that keep their content when a program at either end goes away.

    What the real cable does with data while nobody reads at the other end is not
    documented, so the tests also run with a cable that then loses the data
    (unread = "drop") or does not take any ("block")."""

    FIFO = 32 * 1024
    unread = "keep"

    def __init__(self):
        self.path = [os.path.join(TMP, n) for n in ("target", "workstation")]
        self.fifo = [collections.deque(), collections.deque()]  # [0]: written by target
        self.lock = threading.Lock()
        self.conn = [None, None]
        self.blocked = [False, False]
        self.listen = []
        self.plug()
        threading.Thread(target=self.run, daemon=True).start()

    def plug(self):
        with self.lock:
            for p in self.path:
                ls = socket.socket(socket.AF_UNIX)
                ls.bind(p)
                ls.listen(1)
                self.listen.append(ls)

    def unplug(self):
        with self.lock:
            for x in (*self.listen, *self.conn):
                if x:
                    x.close()
            for p in self.path:
                os.unlink(p)
            self.listen, self.conn = [], [None, None]
            for f in self.fifo:
                f.clear()

    def inject(self, end, data):
        with self.lock:
            self.fifo[end].append(data)

    def run(self):
        while True:
            with self.lock:
                for i, ls in enumerate(self.listen):
                    if self.conn[i] is None and select.select([ls], [], [], 0)[0]:
                        self.conn[i] = ls.accept()[0]
                        self.conn[i].setsockopt(socket.SOL_SOCKET, socket.SO_SNDBUF, 4096)
                        self.conn[i].setblocking(False)
                busy = False
                for i in (0, 1):
                    busy |= self.move(i)
            if not busy:
                time.sleep(0.0005)

    def mark(self, i, blocked):
        """Tells device_fake.cpp that end i takes no data; a socket alone would
        always buffer some."""
        if blocked != self.blocked[i]:
            self.blocked[i] = blocked
            if blocked:
                open(self.path[i] + ".blocked", "w").close()
            else:
                os.unlink(self.path[i] + ".blocked")

    def move(self, i):
        busy, src, f = False, self.conn[i], self.fifo[i]
        self.mark(i, self.unread == "block" and self.conn[1 - i] is None)
        if self.conn[1 - i] is None:
            if self.unread == "drop":
                f.clear()
        try:
            if src:
                room = self.FIFO - sum(map(len, f))
                d = src.recv(room) if room > 0 else src.recv(1, socket.MSG_PEEK)
                if not d:
                    src.close()
                    self.conn[i] = None
                elif room > 0:
                    f.append(d)
                    busy = True
        except BlockingIOError:
            pass
        except OSError:
            self.conn[i] = None
        dst = self.conn[1 - i]
        if dst and f:
            try:
                n = dst.send(f[0])
                d = f.popleft()
                if n < len(d):
                    f.appendleft(d[n:])
                busy = True
            except BlockingIOError:
                pass
            except OSError:
                self.conn[1 - i] = None
        return busy


CABLE = Cable()


def tool(name, *args, prefix=(), **kw):
    end = CABLE.path[0 if name == "easyserver" or "server" in args[:2] else 1]
    log = open(os.path.join(TMP, "log"), "ab")
    PROCS.append(subprocess.Popen([*prefix, f"{BIN}/{name}_test", *args, "--path", end], stderr=log, **kw))
    return PROCS[-1]


def wait_for(cond, what, timeout=15):
    end = time.time() + timeout
    while time.time() < end:
        if cond():
            return
        time.sleep(0.02)
    raise SystemExit(f"timeout: {what}\n--- log ---\n{log_text()}")


def log_text():
    with open(os.path.join(TMP, "log"), errors="replace") as f:
        return f.read()


class Term:
    """EasyClient on a pseudo terminal."""

    def __init__(self, cols, rows, *args):
        self.master, slave = pty.openpty()
        self.slave = slave
        self.size(cols, rows)
        self.before = termios.tcgetattr(slave)
        self.out = b""
        self.proc = tool("easyclient", *args, stdin=slave, stdout=slave)

    def size(self, cols, rows):
        fcntl.ioctl(self.master, termios.TIOCSWINSZ, struct.pack("HHHH", rows, cols, 0, 0))

    def send(self, data):
        os.write(self.master, data)

    def wait(self, timeout=15):
        """Exit code of the client. Keeps reading, as a terminal does: a client
        with output left cannot exit while its terminal is full."""
        end = time.time() + timeout
        while self.proc.poll() is None and time.time() < end:
            if select.select([self.master], [], [], 0.1)[0]:
                self.out += os.read(self.master, 65536)
        if self.proc.poll() is None:
            raise SystemExit(f"client does not exit\n--- log ---\n{log_text()}")
        return self.proc.returncode

    def expect(self, pattern, timeout=15):
        end = time.time() + timeout
        while time.time() < end:
            m = re.search(pattern, self.out)
            if m:
                self.out = self.out[m.end():]
                return m
            if select.select([self.master], [], [], 0.1)[0]:
                self.out += os.read(self.master, 65536)
        raise SystemExit(f"timeout: {pattern!r}\noutput: {self.out!r}\n--- log ---\n{log_text()}")


def alive(proc):
    assert proc.poll() is None, f"server ended with {proc.returncode}\n{log_text()}"


def test_shell():
    srv = tool("easyserver", "--shell", "/bin/sh", env={**os.environ, "PS1": "$ "})
    wait_for(lambda: "waiting for a client" in log_text(), "server up")
    t = Term(100, 40)
    t.expect(rb"^\$ ")
    t.send(b"echo A$((40+2))B; echo $TERM; tty; X=old\r")
    t.expect(rb"A42B\r\n")
    t.expect(rb"xterm-256color\r\n")
    t.expect(rb"/dev/pts/\d+\r\n")
    t.send(b"stty size\r")
    t.expect(rb"40 100\r\n")
    t.size(77, 22)
    time.sleep(0.6)
    t.send(b"stty size\r")
    t.expect(rb"22 77\r\n")
    t.send(b"sleep 100\r")
    time.sleep(0.4)
    t.send(b"\x03")  # Ctrl-C has to reach the remote job, not the client
    t.send(b"echo after-$?\r")
    t.expect(rb"after-130\r\n")
    t.send(b"head -c 3000000 /dev/zero | tr '\\0' x | fold -w 1000 | cat -n | tail -1; echo done-$?\r")
    t.expect(rb"3000\t?.*x{100}")
    t.expect(rb"done-0\r\n")
    t.send(b"echo last-words; exit 7\r")
    t.expect(rb"last-words\r\n")
    assert t.wait() == 0
    assert "remote shell exited (7)" in log_text(), log_text()
    assert termios.tcgetattr(t.slave) == t.before, "terminal not restored"

    # the server goes on, and the next client gets a fresh shell
    def again(what):
        alive(srv)
        t = Term(100, 40)
        t.expect(rb"^\$ ")  # nothing of the previous session in front of the prompt
        t.send(b"echo [$X]\r")
        t.expect(rb"\[\]\r\n")
        t.send(b"X=old\r")
        t.expect(rb"\$ ")
        print("  next client ok after", what)
        return t

    t = again("exit")
    t.send(b"\x1d")
    assert t.wait() == 0

    t = again("Ctrl-]")
    t.send(b"trap '' HUP; echo ready\r")
    t.expect(rb"ready\r\n")
    t.send(b"\x1d")
    assert t.wait() == 0

    t = again("a shell that ignores the hangup")
    t.send(b"(trap '' HUP; sleep 30) & echo bg; exit 0\r")
    t.expect(rb"bg\r\n")
    assert t.wait() == 0

    t = again("a background job that keeps the terminal")
    t.send(b"yes\r")
    t.expect(rb"y\r\ny\r\n")
    t.send(b"\x1d")
    assert t.wait() == 0

    t = again("Ctrl-] while output is running")
    t.send(b"yes\r")
    t.expect(rb"y\r\ny\r\n")
    t.proc.kill()
    t.proc.wait()
    t = again("a killed client, at once")
    t.send(b"yes\r")
    t.expect(rb"y\r\ny\r\n")
    t.proc.kill()
    t.proc.wait()
    time.sleep(4)
    t = again("a killed client, after the write timeout")
    t.proc.kill()
    t.proc.wait()
    CABLE.inject(1, struct.pack("<IBBHIII", 0x55424C43, 2, 0, 2, 9, 16384, 1) + b"x" * 100)
    t = again("a client killed in the middle of a frame")

    CABLE.unplug()
    assert t.wait() == 0
    time.sleep(1.5)
    CABLE.plug()
    wait_for(lambda: "cable is back" in log_text(), "server reopens the cable")
    t = again("unplugging the cable")

    srv.send_signal(signal.SIGTERM)
    assert srv.wait(10) == 0
    assert t.wait() == 0, "client must be told that the server stops"


def test_connect():
    """Getting a connection in the first place, and out of the client again."""
    env = {**os.environ, "PS1": "$ "}

    def quit_with(t, key, limit=3):
        t0 = time.time()
        for part in key:
            t.send(part)
            time.sleep(0.05)
        assert t.wait() == 0
        took = time.time() - t0
        assert took < limit, f"quitting took {took:.1f} s\n{log_text()}"
        assert termios.tcgetattr(t.slave) == t.before, "terminal not restored"

    ctrl_f12 = [b"\x1b[24;5~"]
    win32 = b"\x1b[17;29;0;1;8;1_\x1b[%d;%d;%d;%d;8;1_"
    for CABLE.unread in ("keep", "drop", "block"):
        # nobody there: quitting must work although the cable may be stuck
        for key in ([b"\x1d"], ctrl_f12, [b"\x1b[24", b";5~"], [win32 % (221, 27, 29, 1)], [win32 % (123, 88, 0, 1)]):
            quit_with(Term(100, 40), key)
        # client first, then the server
        t = Term(100, 40, "--verbose")
        t.send(b"echo typed-$((40+2))\r")
        time.sleep(7 if CABLE.unread != "keep" else 3)
        srv = tool("easyserver", "--shell", "/bin/sh", env=env)
        t.expect(rb"typed-42\r\n")
        t.send(b"echo $PPID.$$.\r")
        pid = t.expect(rb"(\d+\.\d+)\.\r\n").group(1)
        time.sleep(2.5)  # copies of the Hello must not replace the session
        t.send(b"echo $PPID.$$.\r")
        assert t.expect(rb"(\d+\.\d+)\.\r\n").group(1) == pid
        started = log_text().count("client connected")
        t.send(b"exit 0\r")
        assert t.wait() == 0
        time.sleep(1.5)
        assert log_text().count("client connected") == started, "a shell for a client that has left"
        # server first
        t = Term(100, 40)
        t.expect(rb"^\$ ")
        t.send(b"\x1b[24;2~\x1b[24~\x1b[93;27;93;1;9;1_echo in\r")  # not the quit keys
        t.expect(rb"in\r\n")
        quit_with(t, ctrl_f12)
        srv.send_signal(signal.SIGTERM)
        assert srv.wait(10) == 0
        print("  ok with a cable that uses:", CABLE.unread)
    CABLE.unread = "keep"
    log = log_text()
    assert "no answer yet, still trying" in log, log
    assert "still trying, fake cable" in log, log
    assert "[usb]" in log, log

    # an older release and the wrong tool at the other end must not go unnoticed
    t = Term(100, 40)
    CABLE.inject(0, struct.pack("<IBBHIII", 0x55424C43, 1, 0, 1, 0, 8, 1) + b"x" * 8)
    wait_for(lambda: "speaks protocol version 1, this one version 2" in log_text(), "version hint")
    CABLE.inject(0, struct.pack("<IBBHIIII", 0x4E555443, 1, 0, 3, 0, 0, 0, 0))
    wait_for(lambda: "the other end runs EasyTun" in log_text(), "tool hint")
    quit_with(t, ctrl_f12)


def serve(handler):
    s = socket.create_server(("127.0.0.1", 0))

    def loop():
        while True:
            c, _ = s.accept()
            threading.Thread(target=handler, args=(c,), daemon=True).start()

    threading.Thread(target=loop, daemon=True).start()
    return s.getsockname()[1]


def echo(c):
    while d := c.recv(65536):
        c.sendall(d)
    c.close()


def free_port():
    with socket.create_server(("127.0.0.1", 0)) as s:
        return s.getsockname()[1]


def test_tunnel():
    target, denied = serve(echo), serve(echo)
    p1, p2 = free_port(), free_port()
    srv = tool("easytun", "server", "--allow", f"127.0.0.1:{target}")
    wait_for(lambda: "ready." in log_text(), "server up")
    cli = tool("easytun", "client", "-L", f"{p1}:127.0.0.1:{target}", "-L", f"{p2}:127.0.0.1:{denied}")
    wait_for(lambda: log_text().count("listening") == 2, "listeners")

    errors = []

    def stream(size):
        data = os.urandom(size)
        c = socket.create_connection(("127.0.0.1", p1))
        c.settimeout(60)
        threading.Thread(target=c.sendall, args=(data,), daemon=True).start()
        got = b""
        while len(got) < size and (d := c.recv(1 << 20)):
            got += d
        if hashlib.sha256(got).digest() != hashlib.sha256(data).digest():
            errors.append(f"stream of {size}: got {len(got)}")
        c.close()

    sizes = [1, 1000, 1024 - 24, 16384, 3_000_000, 10_000_000, 10_000_000]
    th = [threading.Thread(target=stream, args=(n,)) for n in sizes]
    [t.start() for t in th]
    [t.join() for t in th]
    assert not errors, errors

    c = socket.create_connection(("127.0.0.1", p2))
    c.settimeout(10)
    assert c.recv(10) == b"", "port outside the allow list must be refused"
    wait_for(lambda: "refused by server" in log_text() and "reject stream" in log_text(), "refusal logged", 5)

    def check(what):
        alive(srv)
        n = len(errors)
        stream(200_000)
        assert len(errors) == n, (what, errors, log_text()[-2000:])
        print("  connections ok after", what)

    def client():
        n = log_text().count("listening")
        c = tool("easytun", "client", "-L", f"{p1}:127.0.0.1:{target}")
        wait_for(lambda: log_text().count("listening") > n, "listener")
        return c

    # the client is killed with a busy connection: server goes on, target is released
    released = threading.Event()

    def chatty(c):
        try:
            while True:
                c.sendall(b"z" * 65536)
        except OSError:
            released.set()

    noisy = serve(chatty)
    cli.kill()
    cli.wait()
    srv.kill()
    srv.wait()
    srv = tool("easytun", "server", "--allow", f"127.0.0.1:{target}", "--allow", f"127.0.0.1:{noisy}")
    wait_for(lambda: log_text().count("ready.") == 2, "server up")
    for pause in (0, 4):  # before and after the write timeout
        released.clear()
        cli = tool("easytun", "client", "-L", f"{p2}:127.0.0.1:{noisy}")
        wait_for(lambda: socket.socket().connect_ex(("127.0.0.1", p2)) == 0, "listener")
        c = socket.create_connection(("127.0.0.1", p2))
        c.recv(1000)
        cli.kill()
        cli.wait()
        c.close()
        time.sleep(pause)
        cli = client()
        assert released.wait(10), "server keeps the connection of a dead client"
        check(f"a killed client ({pause} s)")
        cli.send_signal(signal.SIGTERM)
        assert cli.wait(10) == 0

    cli = client()
    check("a normal client restart")
    old = socket.create_connection(("127.0.0.1", p1))
    old.sendall(b"hi")
    assert old.recv(10) == b"hi"
    srv.kill()
    srv.wait()
    srv = tool("easytun", "server", "--allow", f"127.0.0.1:{target}")
    old.settimeout(10)
    assert old.recv(10) == b"", "client must drop connections the new server does not know"
    check("a server restart, same client")

    CABLE.unplug()
    cli.wait(10)
    time.sleep(1.2)
    CABLE.plug()
    wait_for(lambda: log_text().count("device open") > log_text().count("cable lost"), "reopen")
    cli = client()
    check("unplugging the cable")

    # stop both under load: must exit promptly and cleanly
    c = socket.create_connection(("127.0.0.1", p1))
    c.settimeout(1)
    stop = threading.Event()

    def blast():
        try:
            while not stop.is_set():
                c.sendall(b"x" * 65536)
        except OSError:
            pass

    def drain():
        try:
            while c.recv(1 << 20):
                pass
        except OSError:
            pass

    threading.Thread(target=blast, daemon=True).start()
    threading.Thread(target=drain, daemon=True).start()
    time.sleep(0.5)
    t0 = time.time()
    cli.send_signal(signal.SIGTERM)
    assert cli.wait(10) == 0, cli.returncode
    srv.send_signal(signal.SIGTERM)
    assert srv.wait(10) == 0, srv.returncode
    stop.set()
    assert time.time() - t0 < 10


def test_l3():
    if os.geteuid() != 0 or not os.path.exists("/dev/net/tun") or not shutil.which("ip"):
        return SKIP
    ns = f"ec{os.getpid()}"
    if subprocess.run(["ip", "netns", "add", ns]).returncode != 0:
        return SKIP

    def inside(*cmd):
        return ("ip", "netns", "exec", ns, *cmd)

    try:
        subprocess.run(inside("ip", "link", "set", "lo", "up"), check=True)
        subprocess.run(inside("ip", "addr", "add", "192.0.2.50/32", "dev", "lo"), check=True)
        srv = tool("easytun", "l3", "server", prefix=inside())
        wait_for(lambda: "] server up" in log_text(), "server up")
        if shutil.which("ping"):  # more than the cable holds, with nobody reading it
            subprocess.run(inside("ping", "-f", "-c", "200", "-s", "1300", "-W", "1", "10.77.0.1"),
                           stdout=subprocess.DEVNULL)
            time.sleep(3)
        alive(srv)
        cli = tool("easytun", "l3", "client", "--route", "192.0.2.50/32")
        wait_for(lambda: log_text().count("] server up") + log_text().count("] client up") == 2, "l3 up")
        if shutil.which("ping"):
            for ip in ("10.77.0.2", "192.0.2.50"):
                subprocess.run(["ping", "-c", "3", "-i", "0.2", "-W", "3", ip], check=True, stdout=subprocess.DEVNULL)
        code = ("import socket,hashlib;s=socket.create_server(('0.0.0.0',5555));c,_=s.accept();h=hashlib.sha256()\n"
                "while d:=c.recv(65536): h.update(d)\n"
                "c.sendall(h.digest())")
        peer = subprocess.Popen(inside(sys.executable, "-c", code))
        time.sleep(0.5)
        data = os.urandom(20_000_000)
        c = socket.create_connection(("192.0.2.50", 5555), timeout=30)
        c.sendall(data)
        c.shutdown(socket.SHUT_WR)
        assert c.recv(64) == hashlib.sha256(data).digest()
        peer.wait(5)
        for p in (cli, srv):
            p.send_signal(signal.SIGTERM)
            assert p.wait(10) == 0
        assert not [n for n in os.listdir("/sys/class/net") if n.startswith("easytun")], "adapter left behind"
    finally:
        subprocess.run(["ip", "netns", "del", ns])


try:
    rc = {"shell": test_shell, "connect": test_connect, "tunnel": test_tunnel, "l3": test_l3}[WHAT]() or 0
    print(f"{WHAT}: {'skipped' if rc == SKIP else 'ok'}")
finally:
    for proc in PROCS:
        proc.kill()
    shutil.rmtree(TMP, ignore_errors=True)
sys.exit(rc)
