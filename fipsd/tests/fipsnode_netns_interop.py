#!/usr/bin/env python3
"""Mixed TUN/embedded interop, opt-in and privileged (nostrc-n64iq.10).

A TUN-mode fipsd (root: a kernel TUN device and the fd00::/8 route) and the
libfipsnode example fipsnode-exchange (no TUN, run as the invoking
unprivileged user) peer over UDP inside a throwaway network namespace, so no
host interface or route is touched:

  kernel TCP client  --fips0--> fipsd ==mesh==> fipsnode-exchange listen
  fipsnode-exchange connect ==mesh==> fipsd --fips0--> kernel TCP server

Each direction carries the example's exchange: both ends send BYTES of the
payload derived from their own npub and verify the other's, so the kernel
side checks which embedded node sent its bytes and the embedded side checks
that the stream's remote npub, as libfipsnode reports it, is the daemon's.
The kernel server also checks that the connection's source address is the
embedded node's fd00::/8 address.

  python3 -I fipsnode_netns_interop.py FIPSD FIPSNODE_EXCHANGE [BYTES]

Run as an unprivileged user with passwordless sudo (it re-runs itself under
`sudo -n`), or under sudo. Exits 77 (ctest: skipped) without root, sudo -n,
`ip` or /dev/net/tun. The daemon's configuration carries no key: its identity
is ephemeral and its npub is read from the fips.pub it writes beside the file
(nostrc-z5fxs). Every wait is on a child's output, a socket or a process exit,
under a deadline; nothing sleeps.
"""
import os
import queue
import shutil
import signal
import socket
import subprocess
import sys
import tempfile
import threading
import time

SKIP = 77
DEADLINE_S = 120
TUN_UDP = "127.0.0.1:2121"


def payload(npub, n):
    """The example's payload: xorshift32 seeded with FNV-1a of the npub, top byte."""
    h = 2166136261
    for c in npub.encode():
        h = ((h ^ c) * 16777619) & 0xFFFFFFFF
    x = h or 1
    out = bytearray(n)
    for i in range(n):
        x ^= (x << 13) & 0xFFFFFFFF
        x ^= x >> 17
        x ^= (x << 5) & 0xFFFFFFFF
        out[i] = x >> 24
    return bytes(out)


class Child:
    """A child process whose standard output is read line by line into a queue
    (and kept for the failure report). `merge` sends its standard error there
    too; otherwise standard error goes to `log`."""

    def __init__(self, name, argv, log, merge=False, **kw):
        self.name, self.lines, self.seen, self.log = name, queue.Queue(), [], log
        self.err = None if merge else open(log, "w")
        self.p = subprocess.Popen(argv, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                                  stderr=subprocess.STDOUT if merge else self.err, text=True,
                                  errors="replace", **kw)
        threading.Thread(target=self._read, daemon=True).start()

    def _read(self):
        for line in self.p.stdout:
            self.lines.put(line.rstrip("\n"))
        self.lines.put(None)

    def expect(self, prefix, timeout=DEADLINE_S, anywhere=False):
        """The fields after `prefix` on the next line that starts with it (or,
        with `anywhere`, the next line that contains it)."""
        end = time.monotonic() + timeout
        while True:
            try:
                line = self.lines.get(timeout=max(0.0, end - time.monotonic()))
            except queue.Empty:
                raise AssertionError(f"{self.name}: no '{prefix}' line within {timeout} s") from None
            if line is None:
                raise AssertionError(f"{self.name}: ended without a '{prefix}' line")
            self.seen.append(line)
            if anywhere and prefix in line:
                return line
            if line == prefix or line.startswith(prefix + " "):
                return line.split()[1:]

    def finish(self, timeout=DEADLINE_S):
        rc = self.p.wait(timeout=timeout)
        if rc != 0:
            raise AssertionError(f"{self.name} exited with {rc}")

    def dump(self):
        while True:  # what the reader has queued since the last expect
            try:
                line = self.lines.get_nowait()
            except queue.Empty:
                break
            if line is not None:
                self.seen.append(line)
        print(f"--- {self.name} output (tail):\n" + "\n".join(self.seen[-40:]), file=sys.stderr)
        if self.err:
            self.err.close()
            with open(self.log, errors="replace") as f:
                print(f"--- {self.name} stderr (tail):\n" + "".join(f.readlines()[-30:]), file=sys.stderr)


def exchange(sock, mine, theirs):
    """Send `mine` and read len(theirs) bytes at the same time; True if they match."""
    sock.settimeout(DEADLINE_S)
    sender_error = []

    def send():
        try:
            sock.sendall(mine)
            sock.shutdown(socket.SHUT_WR)
        except OSError as e:
            sender_error.append(e)

    t = threading.Thread(target=send)
    t.start()
    got = bytearray()
    while True:
        b = sock.recv(65536)
        if not b:
            break
        got += b
    t.join()
    if sender_error:
        raise sender_error[0]
    return bytes(got) == theirs


def inside(fipsd, exchange_exe, nbytes, work, uid, gid):
    """In the namespace, as root: the daemon, the kernel sockets, the embedded runs."""
    conf_dir = os.path.join(work, "tun")
    os.mkdir(conf_dir, 0o700)
    conf = os.path.join(conf_dir, "fips.yaml")
    with open(conf, "w") as f:
        f.write("node:\n  identity: {persistent: false}\n  control: {enabled: false}\n"
                "tun: {enabled: true, name: fips0}\ndns: {enabled: false}\n"
                f"transports:\n  udp: {{bind_addr: '{TUN_UDP}', advertise_on_nostr: false, public: false}}\n")
    children = []
    embedded_env = {"PATH": "/usr/bin:/bin", "LANG": "C"}
    tun_npub = None

    def embedded(name, args):
        c = Child(name, [exchange_exe, "--peer", f"{tun_npub}@{TUN_UDP}", "--bytes", str(nbytes), "--timeout",
                         str(DEADLINE_S)] + args, os.path.join(work, name + ".err"),
                  user=uid, group=gid, extra_groups=[], cwd="/", env=embedded_env)
        children.append(c)
        return c

    try:
        daemon = Child("fipsd", [fipsd, "-c", conf], os.path.join(work, "fipsd.log"), merge=True)
        children.append(daemon)
        daemon.expect("fipsd running", anywhere=True)
        with open(os.path.join(conf_dir, "fips.pub")) as f:
            tun_npub = f.read().strip()
        assert tun_npub.startswith("npub1"), f"fips.pub holds {tun_npub!r}"
        out = subprocess.run(["ip", "-6", "-o", "addr", "show", "dev", "fips0"], check=True,
                             capture_output=True, text=True).stdout.split()
        tun_ip = next(a.split("/")[0] for a in out if a.startswith("fd"))
        print(f"TUN daemon {tun_npub} on fips0 {tun_ip}")
        tun_payload = payload(tun_npub, nbytes)

        # 1. Kernel client -> fips0 -> fipsd -> mesh -> embedded listener.
        emb = embedded("embedded-listener", ["listen", "7200"])
        emb_npub, emb_ip = emb.expect("node")
        emb.expect("ready")  # listening, and its link to the daemon is up
        t0 = time.monotonic()
        with socket.create_connection((emb_ip, 7200), timeout=DEADLINE_S) as s:
            ok = exchange(s, tun_payload, payload(emb_npub, nbytes))
        assert ok, "kernel client: the embedded listener's payload did not verify"
        assert emb.expect("accepted") == [tun_npub], "the embedded accept did not name the TUN daemon"
        assert emb.expect("received") == [tun_npub, str(nbytes)]
        emb.expect("done")
        emb.finish()
        print(f"kernel client -> [{emb_ip}]:7200 via fips0: {nbytes} bytes each way verified "
              f"in {time.monotonic() - t0:.2f} s; accept named {tun_npub}")

        # 2. Embedded connector -> mesh -> fipsd -> fips0 -> kernel server.
        with socket.socket(socket.AF_INET6, socket.SOCK_STREAM) as srv:
            srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
            srv.bind((tun_ip, 7100))
            srv.listen(1)
            srv.settimeout(DEADLINE_S)
            emb = embedded("embedded-connector", ["connect", tun_npub, "7100"])
            emb_npub, emb_ip = emb.expect("node")
            t0 = time.monotonic()
            conn, addr = srv.accept()
            with conn:
                assert addr[0] == emb_ip, f"the kernel server saw {addr[0]}, not the embedded node's {emb_ip}"
                ok = exchange(conn, tun_payload, payload(emb_npub, nbytes))
        assert ok, "kernel server: the embedded connector's payload did not verify"
        assert emb.expect("connected") == [tun_npub]
        assert emb.expect("received") == [tun_npub, str(nbytes)]
        emb.expect("done")
        emb.finish()
        print(f"embedded [{emb_ip}] -> [{tun_ip}]:7100 via fips0: {nbytes} bytes each way verified "
              f"in {time.monotonic() - t0:.2f} s")

        daemon.p.send_signal(signal.SIGTERM)
        daemon.finish(timeout=60)
        print("mixed TUN/embedded interop: ok")
        return 0
    except BaseException:
        for c in children:
            if c.p.poll() is None:
                c.p.kill()
                c.p.wait()
            c.dump()
        raise


def main():
    if len(sys.argv) not in (3, 4, 7):
        print(__doc__, file=sys.stderr)
        return 2
    fipsd, exchange_exe = os.path.realpath(sys.argv[1]), os.path.realpath(sys.argv[2])
    nbytes = int(sys.argv[3]) if len(sys.argv) > 3 else 4 << 20
    if len(sys.argv) == 7:  # re-run inside the namespace
        return inside(fipsd, exchange_exe, nbytes, sys.argv[4], int(sys.argv[5]), int(sys.argv[6]))
    if shutil.which("ip") is None or not os.path.exists("/dev/net/tun"):
        print("skipped: needs iproute2 and /dev/net/tun")
        return SKIP
    if os.geteuid() != 0:
        if shutil.which("sudo") is None or subprocess.run(["sudo", "-n", "true"], stdout=subprocess.DEVNULL,
                                                          stderr=subprocess.DEVNULL).returncode != 0:
            print("skipped: needs root or passwordless sudo")
            return SKIP
        os.execvp("sudo", ["sudo", "-n", sys.executable, "-I", os.path.realpath(__file__), fipsd, exchange_exe,
                           str(nbytes)])
    uid, gid = int(os.environ.get("SUDO_UID", "0")), int(os.environ.get("SUDO_GID", "0"))
    if uid == 0:
        print("run it as an unprivileged user (it uses sudo -n) or under sudo: the embedded node runs as that user",
              file=sys.stderr)
        return 2
    ns = f"fipsnode-interop-{os.getpid()}"
    work = tempfile.mkdtemp(prefix="fipsnode-interop-")
    os.chmod(work, 0o755)  # the unprivileged embedded runs open nothing here, but may need to traverse
    created = False
    try:
        subprocess.run(["ip", "netns", "add", ns], check=True)
        created = True
        subprocess.run(["ip", "-n", ns, "link", "set", "lo", "up"], check=True)
        return subprocess.run(["ip", "netns", "exec", ns, sys.executable, "-I", os.path.realpath(__file__), fipsd,
                               exchange_exe, str(nbytes), work, str(uid), str(gid)]).returncode
    finally:
        if created:
            subprocess.run(["ip", "netns", "del", ns])
        shutil.rmtree(work, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
