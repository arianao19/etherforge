#!/bin/sh
# Multi-node soak: three semfsd nodes in a chain through two fault proxies,
# random small and large writes, concurrent conflict versions, kill -9
# restarts, then SHA-256 of every file equal on all nodes and against the
# model. Usage: sh semfs/soak.sh [SECONDS] [SEED]
set -eu
here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
duration=${1:-7200}
seed=${2:-1}
make -C "$here" semfsd test_daemon >/dev/null
exec python3 - "$here" "$duration" "$seed" <<'PY'
import collections
import hashlib
import os
import random
import shutil
import signal
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time
import zlib

here = sys.argv[1]
duration = max(1, int(sys.argv[2]))
seed = int(sys.argv[3])
rng = random.Random(seed)
semfsd_bin = os.path.join(here, "semfsd")
proxy_bin = os.path.join(here, "test_daemon")

P9_NOTAG = 0xFFFF
P9_NOFID = 0xFFFFFFFF
P9_TVERSION, P9_RVERSION = 100, 101
P9_TATTACH, P9_RATTACH = 104, 105
P9_RERROR = 107
P9_TWALK, P9_RWALK = 110, 111
P9_TOPEN, P9_ROPEN = 112, 113
P9_TCREATE, P9_RCREATE = 114, 115
P9_TREAD, P9_RREAD = 116, 117
P9_TWRITE, P9_RWRITE = 118, 119
P9_TCLUNK, P9_RCLUNK = 120, 121
P9_OTRUNC = 0x10
MSIZE = 65536


class P9Error(Exception):
    pass


def le16(b, p=0):
    return struct.unpack_from("<H", b, p)[0]


def le32(b, p=0):
    return struct.unpack_from("<I", b, p)[0]


def le64(b, p=0):
    return struct.unpack_from("<Q", b, p)[0]


def p9str(text):
    raw = text.encode() if isinstance(text, str) else text
    return struct.pack("<H", len(raw)) + raw


class P9:
    def __init__(self, path, timeout=30):
        self.sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        self.sock.settimeout(timeout)
        self.sock.connect(path)
        self.tag = 1
        self.fid_next = 2
        self.version()
        self.attach(1)

    def close(self):
        try:
            self.sock.close()
        except OSError:
            pass

    def recv_exact(self, n):
        data = bytearray()
        while len(data) < n:
            part = self.sock.recv(n - len(data))
            if not part:
                raise P9Error("connection closed")
            data.extend(part)
        return bytes(data)

    def rpc(self, mtype, body= b"", expect=None):
        tag = self.tag
        self.tag = self.tag + 1 if self.tag < 65534 else 1
        msg = struct.pack("<IBH", 7 + len(body), mtype, tag) + body
        self.sock.sendall(msg)
        head = self.recv_exact(4)
        length = le32(head, 0)
        if length < 7 or length > 4 * 1024 * 1024:
            raise P9Error("bad frame length")
        rest = self.recv_exact(length - 4)
        rtype = rest[0]
        rtag = le16(rest, 1)
        rbody = rest[3:]
        if rtag != tag:
            raise P9Error("tag mismatch")
        if rtype == P9_RERROR:
            if len(rbody) < 2:
                raise P9Error("Rerror")
            n = le16(rbody, 0)
            raise P9Error(rbody[2:2 + n].decode(errors="replace"))
        if expect is not None and rtype != expect:
            raise P9Error("unexpected reply type %d" % rtype)
        return rbody

    def version(self):
        body = struct.pack("<I", MSIZE) + p9str("9P2000")
        rep = self.rpc(P9_TVERSION, body, P9_RVERSION)
        self.msize = min(le32(rep, 0), MSIZE)
        self.chunk = self.msize - 32

    def attach(self, fid):
        body = struct.pack("<II", fid, P9_NOFID) + p9str("soak") + p9str("")
        self.rpc(P9_TATTACH, body, P9_RATTACH)

    def newfid(self):
        fid = self.fid_next
        self.fid_next = self.fid_next + 1 if self.fid_next < 0x7FFFFFFF else 2
        return fid

    def walk(self, parent, newfid, names):
        body = struct.pack("<IIH", parent, newfid, len(names))
        for name in names:
            body += p9str(name)
        rep = self.rpc(P9_TWALK, body, P9_RWALK)
        if len(rep) < 2:
            raise P9Error("short Rwalk")
        return le16(rep, 0)

    def lookup(self, name):
        fid = self.newfid()
        try:
            count = self.walk(1, fid, [name])
            if count != 1:
                raise P9Error("short walk")
            return fid
        except P9Error:
            self.clunk(fid)
            raise

    def clunk(self, fid):
        try:
            self.rpc(P9_TCLUNK, struct.pack("<I", fid), P9_RCLUNK)
        except (P9Error, OSError):
            pass

    def open(self, fid, mode):
        self.rpc(P9_TOPEN, struct.pack("<IB", fid, mode), P9_ROPEN)

    def write_fid(self, fid, data):
        offset = 0
        while offset < len(data):
            part = data[offset:offset + self.chunk]
            body = struct.pack("<IQI", fid, offset, len(part)) + part
            rep = self.rpc(P9_TWRITE, body, P9_RWRITE)
            if len(rep) < 4 or le32(rep, 0) != len(part):
                raise P9Error("short write reply")
            offset += len(part)

    def create(self, name, data):
        fid = self.newfid()
        try:
            self.walk(1, fid, [])
            body = (struct.pack("<I", fid) + p9str(name) +
                    struct.pack("<IB", 0o644, 1))
            self.rpc(P9_TCREATE, body, P9_RCREATE)
            self.write_fid(fid, data)
            self.rpc(P9_TCLUNK, struct.pack("<I", fid), P9_RCLUNK)
        except BaseException:
            self.clunk(fid)
            raise

    def stage_overwrite(self, name, data):
        fid = self.lookup(name)
        try:
            self.open(fid, 1 | P9_OTRUNC)
            self.write_fid(fid, data)
            return fid
        except BaseException:
            self.clunk(fid)
            raise

    def read_file(self, name):
        try:
            fid = self.lookup(name)
        except P9Error as exc:
            if "exist" in str(exc):
                return None
            raise
        try:
            self.open(fid, 0)
            out = bytearray()
            offset = 0
            while True:
                body = struct.pack("<IQI", fid, offset, 60000)
                rep = self.rpc(P9_TREAD, body, P9_RREAD)
                if len(rep) < 4:
                    raise P9Error("short Rread")
                count = le32(rep, 0)
                if len(rep) < 4 + count:
                    raise P9Error("truncated Rread")
                if not count:
                    break
                out.extend(rep[4:4 + count])
                offset += count
            return bytes(out)
        finally:
            self.clunk(fid)

    def list_root(self):
        fid = self.newfid()
        try:
            self.walk(1, fid, [])
            self.open(fid, 0)
            names = []
            offset = 0
            while True:
                body = struct.pack("<IQI", fid, offset, 65000)
                rep = self.rpc(P9_TREAD, body, P9_RREAD)
                if len(rep) < 4:
                    raise P9Error("short Rread")
                count = le32(rep, 0)
                data = rep[4:4 + count]
                if len(data) != count:
                    raise P9Error("truncated Rread")
                if not count:
                    break
                pos = 0
                while pos < len(data):
                    if pos + 43 > len(data):
                        raise P9Error("short dirent")
                    total = 2 + le16(data, pos)
                    if total < 43 or pos + total > len(data):
                        raise P9Error("bad dirent length")
                    nlen = le16(data, pos + 41)
                    if pos + 43 + nlen > pos + total:
                        raise P9Error("bad dirent name")
                    names.append(data[pos + 43:pos + 43 + nlen].decode())
                    pos += total
                offset += count
            return names
        finally:
            self.clunk(fid)


def pick_ports(count):
    ports = []
    tries = 0
    while len(ports) < count:
        tries += 1
        if tries > 100000:
            raise RuntimeError("no free ports")
        port = rng.randint(2000, 9999)
        if port in ports:
            continue
        ok = True
        u = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        try:
            u.bind(("0.0.0.0", port))
        except OSError:
            ok = False
        finally:
            u.close()
        if not ok:
            continue
        t = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        try:
            t.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
            t.bind(("127.0.0.1", port))
        except OSError:
            ok = False
        finally:
            t.close()
        if ok:
            ports.append(port)
    return ports


def seed_wal(path, seq, origin, lamport, keypath, data):
    key = b"p" + keypath.encode()
    hdr = bytearray(48)
    hdr[0:4] = b"SFW1"
    hdr[4] = 2
    hdr[5] = 1
    struct.pack_into(">H", hdr, 6, 0)
    struct.pack_into(">Q", hdr, 8, seq)
    struct.pack_into(">I", hdr, 16, len(key))
    struct.pack_into(">I", hdr, 20, len(data))
    struct.pack_into(">I", hdr, 28, origin)
    struct.pack_into(">Q", hdr, 32, 1)
    struct.pack_into(">Q", hdr, 40, lamport)
    crc = zlib.crc32(bytes(hdr[:24]))
    crc = zlib.crc32(bytes(hdr[28:]), crc)
    crc = zlib.crc32(key, crc)
    crc = zlib.crc32(data, crc)
    struct.pack_into(">I", hdr, 24, crc & 0xFFFFFFFF)
    with open(path, "wb") as f:
        f.write(bytes(hdr) + key + data)


class Node:
    def __init__(self, idx, wal, sock, port, session, peers, key):
        self.idx = idx
        self.wal = wal
        self.sock = sock
        self.port = port
        self.session = session
        self.peers = peers
        self.key = key
        self.proc = None
        self.log = wal + ".log"
        self.client = None

    def args(self):
        out = [semfsd_bin, "--wal", self.wal, "--socket", self.sock,
               "--sync-port", str(self.port), "--sync-session",
               str(self.session)]
        for host_port, peer_session in self.peers:
            out += ["--sync-peer", "127.0.0.1:%d" % host_port,
                    "--sync-peer-session", str(peer_session)]
        if self.key:
            out += ["--sync-key", self.key]
        return out

    def start(self):
        if os.path.exists(self.sock):
            try:
                os.unlink(self.sock)
            except OSError:
                pass
        log = open(self.log, "ab")
        self.proc = subprocess.Popen(self.args(), cwd=here, stdout=log,
                                     stderr=log)
        deadline = time.monotonic() + 30
        while time.monotonic() < deadline:
            if self.proc.poll() is not None:
                raise RuntimeError("semfsd node %d exited early" % self.idx)
            if os.path.exists(self.sock):
                try:
                    self.client = P9(self.sock, timeout=10)
                    return
                except (OSError, P9Error):
                    pass
            time.sleep(0.05)
        raise RuntimeError("semfsd node %d socket timeout" % self.idx)

    def kill9(self):
        if self.client:
            self.client.close()
            self.client = None
        if self.proc:
            self.proc.send_signal(signal.SIGKILL)
            self.proc.wait()
            self.proc = None

    def stop(self):
        if self.client:
            self.client.close()
            self.client = None
        if self.proc and self.proc.poll() is None:
            self.proc.terminate()
            try:
                self.proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                self.proc.kill()
                self.proc.wait()
        self.proc = None


class Proxy:
    def __init__(self, face_a, face_b, port_a, port_b, log):
        self.args = [proxy_bin, "--proxy", str(face_a), str(face_b),
                     str(port_a), str(port_b), "1", "1", "1", "1"]
        self.log = log
        self.proc = None
        self.env = os.environ.copy()
        self.env["SEMFS_PROXY_SECONDS"] = str(duration + 7200)
        # 15% of the default fault rates: multi-fragment records still make
        # progress while drops, duplicates, corruptions and delays continue.
        self.env["SEMFS_PROXY_FAULT_PERCENT"] = "15"

    def start(self):
        log = open(self.log, "ab")
        self.proc = subprocess.Popen(self.args, cwd=here, stdout=log,
                                     stderr=log, env=self.env)
        time.sleep(0.1)
        if self.proc.poll() is not None:
            raise RuntimeError("fault proxy exited early")

    def stop(self):
        if self.proc and self.proc.poll() is None:
            self.proc.terminate()
            try:
                self.proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                self.proc.kill()
                self.proc.wait()
        self.proc = None


def sha_entry(data):
    return (len(data), hashlib.sha256(data).hexdigest())


def main():
    tmp = tempfile.mkdtemp(prefix="semfs-soak-")
    nodes = []
    proxies = []
    ok = False
    start_time = time.monotonic()
    try:
        ports = pick_ports(7)
        port_a, port_b, port_c, face_a1, face_b1, face_a2, face_b2 = ports
        wals = [os.path.join(tmp, "n%d.wal" % i) for i in range(3)]
        socks = [os.path.join(tmp, "n%d.sock" % i) for i in range(3)]
        key_path = os.path.join(tmp, "sync.key")
        with open(key_path, "wb") as key_file:
            key_file.write(bytes(rng.randrange(256) for _ in range(32)))
        os.chmod(key_path, 0o600)
        model_unique = {}
        model_conflicts = {}
        for i in range(3):
            seed_data = ("seed%d" % i).encode()
            seed_wal(wals[i], 1, 100 + i, 1, "/seed%d" % i, seed_data)
            model_unique["seed%d" % i] = sha_entry(seed_data)
        conflict_duration = max(20.0, min(300.0, duration / 10.0))
        planned_conflicts = max(2, min(64, int(duration // conflict_duration) + 2))
        conflict_bases = []
        for i in range(planned_conflicts):
            base = "c%04d" % i
            base_seed = ("seed-%s-%d" % (base, rng.randrange(1 << 30))).encode()
            conflict_bases.append((base, base_seed))
            model_unique[base] = sha_entry(base_seed)
        nodes = [
            Node(0, wals[0], socks[0], port_a, 601,
                 [(face_b1, 602)], key_path),
            Node(1, wals[1], socks[1], port_b, 602,
                 [(face_a1, 601), (face_b2, 603)], key_path),
            Node(2, wals[2], socks[2], port_c, 603,
                 [(face_a2, 602)], key_path),
        ]
        proxies = [
            Proxy(face_a1, face_b1, port_a, port_b,
                  os.path.join(tmp, "p1.log")),
            Proxy(face_a2, face_b2, port_b, port_c,
                  os.path.join(tmp, "p2.log")),
        ]
        for p in proxies:
            p.start()
        for n in nodes:
            n.start()
        print("soak: 3 nodes, 2 fault proxies, duration %ds seed %d dir %s" %
              (duration, seed, tmp), flush=True)

        def restart_all():
            nonlocal restarts
            for n in nodes:
                n.kill9()
            time.sleep(0.5)
            for n in nodes:
                n.start()
            restarts += 3

        def wait_file(name, data, timeout=30):
            for attempt in range(4):
                deadline = time.monotonic() + timeout
                while time.monotonic() < deadline:
                    good = True
                    for n in nodes:
                        try:
                            if n.client.read_file(name) != data:
                                good = False
                                break
                        except (OSError, P9Error):
                            good = False
                            break
                    if good:
                        return
                    time.sleep(0.2)
                if attempt == 3:
                    break
                print("soak: waiting for %s stalled, restarting all nodes" %
                      name, flush=True)
                restart_all()
            raise RuntimeError("initial sync timeout for %s" % name)

        for i in range(3):
            wait_file("seed%d" % i, ("seed%d" % i).encode())
        for i, (base, base_seed) in enumerate(conflict_bases):
            nodes[i % 3].client.create(base, base_seed)
        for base, base_seed in conflict_bases:
            wait_file(base, base_seed)

        writes = 0
        conflicts = 0
        restarts = 0
        bytes_written = 0
        unique_next = 0
        conflict_next = 0
        restart_cycle = list(range(3))
        rng.shuffle(restart_cycle)
        restart_interval = max(60.0, duration / 6.0)
        next_restart = time.monotonic() + rng.uniform(20, min(120.0, restart_interval))
        next_conflict = time.monotonic() + rng.uniform(15, 35)
        last_log = time.monotonic()

        def make_conflict():
            nonlocal conflict_next, bytes_written
            if conflict_next >= len(conflict_bases):
                return
            base, _ = conflict_bases[conflict_next]
            conflict_next += 1
            model_unique.pop(base, None)
            parts = []
            for i in range(3):
                size = rng.randint(40, 600)
                data = bytes(rng.randrange(256) for _ in range(size))
                parts.append(data)
                bytes_written += size
            barrier = threading.Barrier(3)
            errors = []

            def worker(idx):
                try:
                    c = P9(nodes[idx].sock)
                    try:
                        fid = c.stage_overwrite(base, parts[idx])
                        barrier.wait(timeout=60)
                        c.rpc(P9_TCLUNK, struct.pack("<I", fid), P9_RCLUNK)
                    finally:
                        c.close()
                except BaseException as exc:
                    errors.append(exc)

            threads = [threading.Thread(target=worker, args=(i,))
                       for i in range(3)]
            for t in threads:
                t.start()
            for t in threads:
                t.join()
            if errors:
                raise RuntimeError("conflict write failed: %r" % errors[0])
            model_conflicts[base] = collections.Counter(
                sha_entry(p) for p in parts)

        def restart_one():
            nonlocal restarts
            idx = restart_cycle.pop(0)
            if not restart_cycle:
                restart_cycle.extend(range(3))
                rng.shuffle(restart_cycle)
            old = nodes[idx]
            old.kill9()
            old.start()
            restarts += 1

        while time.monotonic() - start_time < duration:
            now = time.monotonic()
            if now >= next_conflict:
                if conflict_next < len(conflict_bases):
                    make_conflict()
                    conflicts += 1
                next_conflict = time.monotonic() + conflict_duration
            if now >= next_restart:
                if now - start_time < duration * 0.8:
                    restart_one()
                next_restart = time.monotonic() + rng.uniform(
                    restart_interval * 0.8, restart_interval * 1.2)
            node = rng.choice(nodes)
            name = "u%06d" % unique_next
            unique_next += 1
            pick = rng.random()
            if pick < 0.50:
                size = rng.randint(1, 256)
            elif pick < 0.85:
                size = rng.randint(257, 8192)
            else:
                size = rng.randint(65536, 120000)
            data = bytes(rng.randrange(256) for _ in range(size))
            node.client.create(name, data)
            model_unique[name] = sha_entry(data)
            writes += 1
            bytes_written += size
            if time.monotonic() - last_log > 30:
                elapsed = time.monotonic() - start_time
                print("soak: %.0fs/%ds writes %d conflicts %d restarts %d "
                      "bytes %d" %
                      (elapsed, duration, writes, conflicts, restarts,
                       bytes_written), flush=True)
                last_log = time.monotonic()
            if duration >= 1800:
                time.sleep(rng.uniform(1.4, 2.4))
            else:
                time.sleep(rng.uniform(0.05, 0.15))

        print("soak: writes done (%d writes, %d conflicts, %d restarts), "
              "waiting for convergence" % (writes, conflicts, restarts),
              flush=True)
        expected_files = len(model_unique) + sum(
            sum(c.values()) for c in model_conflicts.values())

        def node_map(n):
            names = n.client.list_root()
            result = {}
            for name in names:
                data = n.client.read_file(name)
                if data is None:
                    continue
                result[name] = sha_entry(data)
            return result

        def verify_maps(maps):
            first = maps[0]
            for other in maps[1:]:
                if other != first:
                    return "nodes differ in file set or hashes"
            if len(first) != expected_files:
                return "file count %d, expected %d" % (len(first),
                                                       expected_files)
            accounted = set()
            for name, want in model_unique.items():
                if first.get(name) != want:
                    return "file %s does not match model" % name
                accounted.add(name)
                prefix = name + ".sync-conflict-"
                if any(k.startswith(prefix) for k in first):
                    return "unexpected conflict copy for %s" % name
            for base, counter in model_conflicts.items():
                matched = []
                for name, val in first.items():
                    if name == base or name.startswith(base + ".sync-conflict-"):
                        matched.append(val)
                        accounted.add(name)
                if collections.Counter(matched) != counter:
                    return "conflict set for %s differs from model" % base
            if accounted != set(first):
                return "unexpected files: %s" % sorted(set(first) - accounted)[:5]
            return None

        def converge(timeout):
            deadline = time.monotonic() + timeout
            reason = "not checked"
            last_sig = None
            last_change = time.monotonic()
            while time.monotonic() < deadline:
                try:
                    names_sets = [set(n.client.list_root()) for n in nodes]
                    sig = tuple(len(s) for s in names_sets)
                    if sig != last_sig:
                        last_sig = sig
                        last_change = time.monotonic()
                    if all(s == names_sets[0] for s in names_sets[1:]) and \
                            len(names_sets[0]) == expected_files:
                        maps = []
                        for n in nodes:
                            m = {}
                            for name in sorted(names_sets[0]):
                                data = n.client.read_file(name)
                                if data is not None:
                                    m[name] = sha_entry(data)
                            maps.append(m)
                        reason = verify_maps(maps)
                        if reason is None:
                            return
                except (OSError, P9Error, socket.timeout) as exc:
                    reason = "client error: %r" % exc
                if time.monotonic() - last_change > 120:
                    print("soak: convergence stalled (%s), restarting all nodes"
                          % reason, flush=True)
                    restart_all()
                    last_sig = None
                    last_change = time.monotonic()
                time.sleep(2)
            raise RuntimeError("convergence failed: %s" % reason)

        converge(max(120, min(900, duration)))
        print("soak: PASS duration=%ds seed=%d writes=%d conflicts=%d "
              "restarts=%d bytes=%d files=%d" %
              (duration, seed, writes, conflicts, restarts,
               bytes_written, expected_files), flush=True)
        ok = True
    except BaseException as exc:
        print("soak: FAIL %s" % exc, flush=True)
        for n in nodes:
            if os.path.exists(n.log):
                try:
                    with open(n.log, "rb") as f:
                        tail = f.read()[-2000:]
                    if tail:
                        sys.stderr.write("--- %s ---\n%s\n" %
                                         (n.log, tail.decode(errors="replace")))
                except OSError:
                    pass
        raise
    finally:
        for p in proxies:
            p.stop()
        for n in nodes:
            n.stop()
        if ok:
            shutil.rmtree(tmp, ignore_errors=True)
        else:
            print("soak: kept %s" % tmp, flush=True)


main()
PY
