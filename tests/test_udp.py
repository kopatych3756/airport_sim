#!/usr/bin/env python3
"""Exercise the five UDP executables, including datagram loss and reordering."""
import argparse
import os
from pathlib import Path
import re
import select
import signal
import socket
import subprocess
import tempfile
import threading
import time

ROOT = Path(__file__).resolve().parents[1]
CONFIG = ROOT / "configs"
EVENT = re.compile(r"^EVENT (\d+) (\[T=(\d+)\] \[([A-Z-]+) *\] (.*))$", re.M)
ENV = {key: value for key, value in os.environ.items() if key != "AIRPORT_CONTROL_TOKEN"}


def wait_for(probe, description, timeout=9):
    until = time.monotonic() + timeout
    while time.monotonic() < until:
        result = probe()
        if result:
            return result
        time.sleep(0.01)
    raise AssertionError(f"Timeout: {description}")


class Output:
    def __init__(self, path, command, env):
        self.path = path
        with path.open("wb") as stream:
            self.process = subprocess.Popen(command, cwd=ROOT, env=env, stdout=stream, stderr=subprocess.STDOUT)

    def read(self):
        return self.path.read_text(errors="replace")

    def contains(self, fragment):
        return wait_for(lambda: fragment in self.read() and self.read(), fragment)

    def check(self, code=0):
        status = self.process.wait(timeout=15)
        result = self.read()
        assert status == code, (status, code, result[-2500:])
        return result


class Session:
    def __init__(self, config, *options, bind="127.0.0.1", host=None, token=None):
        self.temp = tempfile.TemporaryDirectory()
        self.path = Path(self.temp.name)
        self.host = host or bind
        self.env = ENV | ({"AIRPORT_CONTROL_TOKEN": token} if token else {})
        self.children = []
        self.audit = self.path / "audit.txt"
        self.server = self.launch("server", "--bind", bind, "--port", "0", "-c", CONFIG / config,
                                  "--startup-ms", "30000", "--log", self.audit, *options)
        try:
            self.port = re.search(r"^READY .*? port=(\d+)", self.server.contains("READY "), re.M)[1]
        except BaseException:
            self.__exit__()
            raise

    def __enter__(self):
        return self

    def __exit__(self, *_):
        for child in self.children:
            if child.process.poll() is None:
                child.process.kill()
        for child in self.children:
            child.process.wait(timeout=5)
        self.temp.cleanup()

    def launch(self, role, *args):
        path = self.path / f"{len(self.children):03d}-{role}.txt"
        child = Output(path, [BIN / f"airport_udp_{role}", *args], self.env)
        self.children.append(child)
        return child

    def client(self, role, name, port=None):
        child = self.launch(role, self.host, self.port if port is None else str(port), name)
        return child

    def watch(self, name, port=None):
        child = self.client("watch", name, port)
        child.contains("SNAPSHOT END")
        return child

    def ctl(self, *args, code=0, env=None, port=None):
        result = subprocess.run([BIN / "airport_udp_ctl", self.host, self.port if port is None else str(port), *args],
                                env=self.env if env is None else env, text=True, capture_output=True, timeout=9)
        assert result.returncode == code, (args, result.returncode, result.stdout, result.stderr)
        if not code:
            assert result.stdout.endswith("RESULT OK\nBYE CONTROL_COMPLETE\n"), result.stdout
        return result.stdout

    def actors(self):
        roster = self.ctl("status")
        children = {}
        for role, name in re.findall(r"^(AIRCRAFT|RUNWAY) (\S+) ", roster, re.M):
            children[name] = self.client(role.lower(), name)
        for name, child in children.items():
            output = child.contains("ACK ")
            assert "WELCOME " in output and name in output
        return children

    def finish(self, reason, *children, code=0):
        server = self.server.check(code)
        assert f"SERVER_END reason={reason}" in server
        for child in children:
            assert child.check().endswith(f"BYE {reason}\n")
        return server


def evidence(name, **files):
    if not ARTIFACTS:
        return
    folder = ARTIFACTS / name
    folder.mkdir(parents=True, exist_ok=True)
    for label, content in files.items():
        (folder / f"{label}.txt").write_text(content, encoding="utf-8")


def verify_events(output, config, audit=None):
    rows = EVENT.findall(output)
    seq0 = int(re.search(r"SNAPSHOT BEGIN seq=(\d+)", output)[1])
    assert [int(seq) for seq, *_ in rows] == list(range(seq0 + 1, seq0 + 1 + len(rows)))
    if audit and seq0 == 0:
        assert [line for _, line, *_ in rows] == [line for line in audit.splitlines() if line.startswith("[T=")]
    lengths, closures, active, minimum, started, assigned, required = {}, {}, {}, {}, set(), {}, {}
    for line in (CONFIG / config).read_text().splitlines():
        words = line.split()
        if words and words[0] == "RUNWAY":
            lengths[words[1]] = int(words[2])
        elif words and words[0] == "CLOSE":
            closures.setdefault(words[1], []).append(tuple(map(int, words[2:4])))
    exhausted, diverted = set(), set()
    for _, _, tick, kind, message in rows:
        words = message.split()
        if kind == "REQUEST":
            required[words[0]] = int(re.search(r"required=(\d+)", message)[1])
            if "requests LANDING" in message and "fuel=0 " in message:
                exhausted.add(words[0])
        elif kind == "FUEL":
            fuel = int(words[-1])
            assert fuel >= 0
            if fuel == 0:
                exhausted.add(words[0])
        elif kind == "DIVERT":
            diverted.add(words[0])
        elif kind == "ASSIGN":
            plane, runway = words[2], words[4]
            assert required[plane] <= lengths[runway] and runway not in active
            assigned[plane] = runway
        elif kind == "START":
            plane, runway = words[0], words[4].rstrip(";")
            assert assigned.pop(plane) == runway and runway not in active and plane not in started
            assert int(tick) >= minimum.get(runway, 0)
            assert all(not begin <= int(tick) < end for begin, end in closures.get(runway, ()))
            active[runway] = plane
            started.add(plane)
        elif kind == "FINISH":
            assert active.pop(words[4]) == words[0]
        elif kind == "RELEASE":
            minimum[words[0]] = int(words[-1][2:])
    assert exhausted <= diverted
    return rows


def scenario(config, *markers, reason="ALL_REQUESTS_COMPLETED"):
    with Session(config) as session:
        observer = session.watch("primary")
        actors = session.actors()
        session.ctl("start")
        server = session.finish(reason, observer, *actors.values())
        output, audit = observer.read(), session.audit.read_text()
        assert all(marker in output for marker in markers), output
        rows = verify_events(output, config, audit)
        if config == "test_nominal.conf":
            assert "D001 " not in actors["A001"].read() and "A001 " in actors["A001"].read()
            assert "A001 " in actors["R-SHORT"].read() and "D001 " not in actors["R-SHORT"].read()
            evidence("nominal", server=server, observer=output, audit=audit,
                     aircraft=actors["A001"].read(), runway=actors["R-SHORT"].read())
        return [message for _, message, _, kind, _ in rows if kind not in {"NETWORK", "CONTROL", "SHIFT"}]


class DatagramRelay:
    """One UDP endpoint pair for a client with deterministic network impairments."""
    def __init__(self, host, port):
        self.front = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.front.bind((host, 0))
        self.back = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.back.connect((host, int(port)))
        self.port = self.front.getsockname()[1]
        self.stop = threading.Event()
        self.actions = []
        self.thread = threading.Thread(target=self.forward)
        self.thread.start()

    def __enter__(self):
        return self

    def __exit__(self, *_):
        self.stop.set()
        self.thread.join(timeout=3)
        assert not self.thread.is_alive()
        self.front.close()
        self.back.close()

    def forward(self):
        client, held, bye_seq = None, None, None
        while not self.stop.is_set():
            readable, _, _ = select.select([self.front, self.back], [], [], 0.02)
            for sock in readable:
                if sock is self.front:
                    packet, client = self.front.recvfrom(1500)
                    fields = packet.split()
                    if fields[0] == b"HELLO" and "lost HELLO" not in self.actions:
                        self.actions.append("lost HELLO")
                        continue
                    if fields[0] == b"ACK" and fields[2] == bye_seq and "lost BYE ACK" not in self.actions:
                        self.actions.append("lost BYE ACK")
                        continue
                    self.back.send(packet)
                    if fields[0] == b"HELLO" and "duplicated HELLO" not in self.actions:
                        self.actions.append("duplicated HELLO")
                        self.back.send(packet)
                    continue
                try:
                    packet = self.back.recv(1500)
                except ConnectionRefusedError:
                    continue
                parts = packet.split(b" ", 3)
                if parts[0] == b"DATA":
                    seq, payload = parts[2:]
                    if seq == b"1" and "lost DATA 1" not in self.actions:
                        self.actions.append("lost DATA 1")
                        continue
                    if seq == b"2" and "reordered DATA 2/3" not in self.actions:
                        held = packet
                        continue
                    if payload.startswith(b"BYE "):
                        bye_seq = seq
                        if "lost BYE" not in self.actions:
                            self.actions.append("lost BYE")
                            continue
                    self.front.sendto(packet, client)
                    if held and seq == b"3":
                        self.actions.append("reordered DATA 2/3")
                        self.front.sendto(held, client)
                        self.front.sendto(packet, client)
                        self.actions.append("duplicated DATA 3")
                        held = None
                else:
                    self.front.sendto(packet, client)


def loss_and_duplicates():
    with Session("test_nominal.conf") as session, DatagramRelay(session.host, session.port) as relay:
        watch = session.watch("lossy", relay.port)
        clean = session.watch("clean")
        actors = session.actors()
        with DatagramRelay(session.host, session.port) as control_relay:
            control = session.ctl("off", "WATCH", "absent", port=control_relay.port)
        start = session.ctl("start")
        server = session.finish("ALL_REQUESTS_COMPLETED", watch, clean, *actors.values())
        audit = session.audit.read_text()
        assert audit.count("name=absent enabled=0") == 1
        assert set(relay.actions) == {"lost HELLO", "duplicated HELLO", "lost DATA 1",
                                      "reordered DATA 2/3", "duplicated DATA 3", "lost BYE", "lost BYE ACK"}
        assert re.search(r"resent=[1-9]\d*", server), server
        assert verify_events(watch.read(), "test_nominal.conf", audit) == verify_events(clean.read(), "test_nominal.conf", audit)
        assert watch.read().count("SNAPSHOT BEGIN") == watch.read().count("BYE ") == 1
        evidence("datagram_loss", server=server, observer=watch.read(), reference=clean.read(),
                 relay="\n".join(relay.actions) + "\n", control=control + start)


def reconnect():
    with Session("test_tcp_reconnect.conf", "--delay-ms", "150") as session:
        main_watch, other = session.watch("main"), session.watch("other")
        actors = session.actors()
        session.ctl("start")
        main_watch.contains("D1 started TAKEOFF")
        other.process.send_signal(signal.SIGINT)
        other.check(130)
        wait_for(lambda: "WATCH other connected=1" not in session.ctl("status"), "observer detached")
        resumed = session.watch("other")
        assert "phase=RUNNING" in resumed.read() and "active=D1" in resumed.read()
        actions = []
        for role, name, old in [("WATCH", "other", resumed), ("AIRCRAFT", "D1", actors["D1"]),
                                ("RUNWAY", "R1", actors["R1"])]:
            actions.append(session.ctl("off", role, name))
            assert old.check().endswith("BYE ADMIN_OFFLINE\n")
            assert "ADMIN_OFFLINE" in session.client(role.lower(), name).check(2)
        main_watch.contains("D1 completed TAKEOFF")
        assert "D2 started TAKEOFF" not in main_watch.read()
        replacements = []
        for role, name, marker in [("WATCH", "other", "SNAPSHOT END"), ("AIRCRAFT", "D1", "ALREADY_ACCEPTED"),
                                   ("RUNWAY", "R1", "ACK READY")]:
            actions.append(session.ctl("on", role, name))
            child = session.client(role.lower(), name)
            child.contains(marker)
            replacements.append(child)
        server = session.finish("ALL_REQUESTS_COMPLETED", main_watch, actors["A1"], actors["D2"], *replacements)
        main = main_watch.read()
        assert main.count("D1 started TAKEOFF") == main.count("D2 started TAKEOFF") == 1
        assert main.index("D1 completed TAKEOFF") < main.index("D2 started TAKEOFF")
        evidence("reconnect", server=server, observer=main, initial_watch=other.read(),
                 observer_rejoined=resumed.read(), runway_rejoined=replacements[-1].read(),
                 aircraft_rejoined=replacements[1].read(), control="".join(actions))


def lease_timeout():
    with Session("test_interrupt.conf") as session:
        watch = session.watch("primary")
        runway = session.client("runway", "R1")
        runway.contains("ACK READY")
        runway.process.kill()
        runway.check(-signal.SIGKILL)
        assert "DUPLICATE_CLIENT" in session.client("runway", "R1").check(2)
        watch.contains("runway=R1 ready=0 disconnected")
        replacement = session.client("runway", "R1")
        replacement.contains("ACK READY")
        session.server.process.send_signal(signal.SIGTERM)
        server = session.finish("USER_INTERRUPT", watch, replacement, code=130)
        assert "expired=1" in server


def shutdown():
    for sig in (signal.SIGINT, signal.SIGTERM):
        with Session("test_interrupt.conf") as session:
            watches = [session.watch(name) for name in ("one", "two", "three")]
            actors = session.actors()
            session.ctl("start")
            watches[0].contains("D001 entered waiting queue")
            session.server.process.send_signal(sig)
            server = session.finish("USER_INTERRUPT", *watches, *actors.values(), code=130)
            assert all("unfinished=D001 state=WAITING" in child.read() for child in watches)
            if sig == signal.SIGTERM:
                evidence("shutdown", server=server, aircraft=actors["D001"].read(),
                         runway=actors["R1"].read(), observer=watches[0].read(), observer_two=watches[1].read())


def network_and_validation():
    for bind, host in [("0.0.0.0", "127.0.0.2"), ("::", "::1")]:
        with Session("test_empty.conf", bind=bind, host=host, token="udp-test") as session:
            assert "CONTROL_DENIED" in session.ctl("status", code=2, env=ENV)
            assert "CONTROL_DENIED" in session.ctl("status", code=2, env=ENV | {"AIRPORT_CONTROL_TOKEN": "wrong"})
            assert "UNKNOWN_ACTOR" in session.client("aircraft", "UNKNOWN").check(2)
            with socket.socket(socket.AF_INET6 if ":" in host else socket.AF_INET, socket.SOCK_DGRAM) as sock:
                sock.connect((host, int(session.port)))
                for packet in (b"", b"x" * 1400, b"HELLO U1 invalid WATCH name",
                               b"HELLO U1 " + b"a" * 32 + b" WATCH bad\x00name",
                               b"HELLO U1 " + b"a" * 32 + b" WATCH first\nHELLO U1"):
                    sock.send(packet)
            assert "WATCH first" not in session.ctl("status")
            observer = session.watch("network")
            assert "DUPLICATE_CLIENT" in session.client("watch", "network").check(2)
            session.ctl("start")
            session.finish("ALL_REQUESTS_COMPLETED", observer)


def distinct_network_addresses():
    with Session("test_empty.conf", bind="0.0.0.0", host="127.0.0.2") as session:
        with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as client:
            client.bind(("127.0.0.3", 0))
            client.connect((session.host, int(session.port)))
            client.settimeout(4)
            identity = "0102030405060708090a0b0c0d0e0f10"
            client.send(f"HELLO U1 {identity} WATCH cross-address".encode())
            payload, expected = [], 1
            data, sid, seq, body = client.recv(1200).decode().split(" ", 3)
            assert (data, sid, seq, body) == ("DATA", identity, "1", "WELCOME WATCH cross-address")
            payload.append(body)
            expected += 1
            client.send(f"ACK {identity} 1".encode())
            session.ctl("start")
            while True:
                data, sid, seq, body = client.recv(1200).decode().split(" ", 3)
                assert data == "DATA" and sid == identity
                if int(seq) == expected:
                    payload.append(body)
                    expected += 1
                client.send(f"ACK {identity} {expected - 1}".encode())
                if payload[-1].startswith("BYE "):
                    break
            assert payload[0] == "WELCOME WATCH cross-address"
            assert payload[-1] == "BYE ALL_REQUESTS_COMPLETED"
            session.finish("ALL_REQUESTS_COMPLETED")


def server_disappears():
    with Session("test_empty.conf") as session:
        watch = session.watch("waiting")
        session.server.process.kill()
        session.server.check(-signal.SIGKILL)
        assert "UDP timeout: server stopped responding." in watch.check(3)


def unattended_start():
    with Session("test_empty.conf", "--startup-ms", "500") as session:
        watch = session.watch("automatic")
        assert "phase=REGISTERING" in watch.read()
        session.finish("ALL_REQUESTS_COMPLETED", watch)
        assert "[SHIFT " in watch.read()
    with Session("test_empty.conf") as session:
        watch = session.watch("before-start")
        session.server.process.send_signal(signal.SIGINT)
        session.finish("USER_INTERRUPT", watch, code=130)
        assert "[SHIFT " not in watch.read()


def snapshot_window():
    with tempfile.TemporaryDirectory() as directory:
        config = Path(directory) / "300-aircraft.conf"
        config.write_text("SEED 31\nMAX_TICKS 1\nRUNWAY R1 2500 1\nTYPE A320 1800 2 2\n"
                          "FLOW DEPARTURE 300 0 0 0\n")
        with Session(config) as session:
            watcher = session.watch("window")
            assert len(re.findall(r"^AIRCRAFT ", watcher.read(), re.M)) == 300
            assert len(re.findall(r"^AIRCRAFT ", session.ctl("status"), re.M)) == 300
            session.ctl("start")
            session.finish("SHIFT_ENDED", watcher)
            assert watcher.read().count("SUMMARY unfinished=") == 300


def observer_backpressure():
    with tempfile.TemporaryDirectory() as directory:
        config = Path(directory) / "burst.conf"
        config.write_text("SEED 31\nMAX_TICKS 90\nDELAY_MS 0\nRUNWAY SHORT 1000 2\n"
                          "TYPE HEAVY 3000 4 4\nARRIVAL_FUEL 180 180\n"
                          "ARRIVAL_BURN 1 1\nFLOW ARRIVAL 150 0 0 0\n")
        with Session(config, "--quiet") as session:
            watch = session.watch("fast")
            actors = session.actors()
            with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as stalled:
                stalled.settimeout(4)
                stalled.connect((session.host, int(session.port)))
                identity = "1102030405060708090a0b0c0d0e0f10"
                stalled.send(f"HELLO U1 {identity} WATCH stalled".encode())
                assert stalled.recv(1200).endswith(b"WELCOME WATCH stalled")
                session.ctl("start")
                server = session.finish("SHIFT_ENDED", watch, *actors.values())
            rows = verify_events(watch.read(), config, session.audit.read_text())
            assert len(rows) > 13000 and "waiting=150" in watch.read(), len(rows)
            assert "dropped=1" in server, server
            evidence("backpressure", server=server,
                     result=f"Received {len(rows)} consecutive model events.\n" + "\n".join(watch.read().splitlines()[-8:]) + "\n")


def reproducible():
    first = scenario("default.conf", "aircraft_total=30")
    assert first == scenario("default.conf", "aircraft_total=30")
    if (BIN / "airport_named").is_file():
        model = subprocess.check_output([BIN / "airport_named", "--no-log"], text=True, cwd=ROOT, timeout=10)
        assert first == [line for line in model.splitlines() if line.startswith("[T=")]


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--bin-dir", type=Path, default=ROOT / "build")
    parser.add_argument("--evidence-dir", type=Path)
    args = parser.parse_args()
    BIN = args.bin_dir.resolve()
    ARTIFACTS = args.evidence_dir
    checks = [
        ("nominal traffic, local role views, complete observer and audit", lambda: scenario("test_nominal.conf", "landed=2, took_off=2, diverted=0")),
        ("emergency priority", lambda: scenario("test_emergency.conf", "assigned A001 to R1 (EMERGENCY)")),
        ("incompatible runway, diversion and unfinished requests", lambda: scenario("test_incompatible.conf", "diverted=1, waiting=1", reason="SHIFT_ENDED")),
        ("closure preserves active operation", lambda: scenario("test_closure.conf", "[CLOSE", "[OPEN", "D001 completed TAKEOFF")),
        ("runway safety interval and exclusive operations", lambda: scenario("test_safety.conf", "took_off=3")),
        ("zero fuel", lambda: scenario("test_zero_fuel.conf", "diverted=1", "[DIVERT")),
        ("multiple dynamic observers and OFF/ON of all roles", reconnect),
        ("UDP loss, duplicates, reordering and BYE acknowledgment", loss_and_duplicates),
        ("abrupt runway exit, lease expiry and reconnection", lease_timeout),
        ("SIGINT and SIGTERM with every client attached", shutdown),
        ("IPv4/IPv6 wildcard bind, duplicate identities, token and invalid datagrams", network_and_validation),
        ("distinct IPv4 source and destination addresses", distinct_network_addresses),
        ("abrupt server exit and client timeout", server_disappears),
        ("automatic start and interrupt before start", unattended_start),
        ("300-aircraft snapshot, ordered window and final summary", snapshot_window),
        ("zero-delay burst, complete fast observer and bounded slow observer", observer_backpressure),
        ("seed replay and model equivalence", reproducible),
    ]
    for name, check in checks:
        check()
        print(f"PASS {name}", flush=True)
    print(f"{len(checks)} UDP checks passed")
