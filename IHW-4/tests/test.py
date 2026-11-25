#!/usr/bin/env python3
"""Проверки TCP-взаимодействия и предметных ограничений по журналу событий."""
import random
import re
import signal
import socket
import subprocess
import tempfile
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
BIN = ROOT / "build"


def wait_for(predicate, timeout=8):
    end = time.monotonic() + timeout
    while time.monotonic() < end:
        if predicate():
            return
        time.sleep(0.01)
    raise AssertionError("Истекло время ожидания")


class Session:
    def __init__(self, directory, scenario, text=None):
        self.directory = Path(directory)
        self.processes = []
        self.files = []
        self.sockets = []
        with socket.socket() as probe:
            probe.bind(("127.0.0.1", 0))
            self.port = str(probe.getsockname()[1])
        self.config = self.directory / "input.in"
        self.config.write_text(text if text is not None else (ROOT / "tests" / scenario).read_text())
        values = list(map(int, self.config.read_text().split()))
        self.lifts, self.passengers = values[1], values[3]
        self.log = self.directory / "events.log"
        self.server = self.launch("elevator-server", "127.0.0.1", self.port, self.config, self.log)
        wait_for(lambda: "Готово" in self.output(self.server) or self.server.poll() is not None)
        assert self.server.poll() is None, self.output(self.server)

    def launch(self, name, *args):
        path = self.directory / f"process-{len(self.processes)}.log"
        file = path.open("w")
        self.files.append(file)
        process = subprocess.Popen([str(BIN / name), *map(str, args)], stdout=file, stderr=subprocess.STDOUT)
        process.output_path = path
        self.processes.append(process)
        return process

    def output(self, process):
        return process.output_path.read_text()

    def events(self):
        return self.log.read_text() if self.log.exists() else ""

    def actor(self, role, number):
        return self.launch("elevator-client", "127.0.0.1", self.port, role, number)

    def observer(self):
        return self.launch("elevator-observer", "127.0.0.1", self.port)

    def actors(self):
        return ([self.actor("lift", n + 1) for n in range(self.lifts)],
                [self.actor("passenger", n + 1) for n in range(self.passengers)])

    def raw(self):
        sock = socket.create_connection(("127.0.0.1", int(self.port)), timeout=3)
        sock.settimeout(3)
        self.sockets.append(sock)
        return sock

    def finish(self, count, expected=0):
        assert self.server.wait(timeout=15) == expected, self.output(self.server)
        for p in self.processes:
            if p is not self.server:
                assert p.wait(timeout=4) == getattr(p, "expected_returncode", 0), self.output(p)
        events = self.events()
        assert f"Итог: доставлено {count}/{self.passengers}" in events, events
        if expected == 0:
            validate(events, self.config)
        return events

    def close(self):
        for sock in self.sockets:
            sock.close()
        for p in self.processes:
            if p.poll() is None:
                p.terminate()
        for p in self.processes:
            try:
                p.wait(timeout=3)
            except subprocess.TimeoutExpired:
                p.kill()
                p.wait()
        for f in self.files:
            f.close()


def validate(text, config):
    data = list(map(int, config.read_text().split()))
    floors, lifts, capacity, passengers = data[:4]
    positions = data[12:12 + lifts]
    routes = list(zip(data[12 + lifts::2], data[13 + lifts::2]))
    doors = [False] * lifts
    loads = [set() for _ in range(lifts)]
    assigned, aboard, delivered = {}, {}, set()
    moves, openings, closings, boards, leaves = {}, set(), set(), set(), set()
    for line in text.splitlines():
        m = re.search(r"Вызов пассажира (\d+) назначен лифту (\d+)", line)
        if m:
            p, l = map(int, m.groups())
            assert p not in assigned
            assigned[p] = l
        m = re.search(r"Лифт (\d+): начало движения (\d+) -> (\d+)", line)
        if m:
            l, a, b = map(int, m.groups()); l -= 1
            assert not doors[l] and positions[l] == a and abs(a-b) == 1 and 1 <= b <= floors
            assert l not in moves
            moves[l] = b
        m = re.search(r"Лифт (\d+) прибыл на этаж (\d+)", line)
        if m:
            l, floor = map(int, m.groups()); l -= 1
            assert moves.pop(l) == floor
            positions[l] = floor
        m = re.search(r"Лифт (\d+): (открытие|закрытие) дверей, этаж (\d+)", line)
        if m:
            l, kind, floor = m.groups(); l, floor = int(l)-1, int(floor)
            assert l not in moves and positions[l] == floor
            assert doors[l] == (kind == "закрытие")
            (openings if kind == "открытие" else closings).add(l)
        m = re.search(r"Лифт (\d+): двери (открыты|закрыты), этаж (\d+)", line)
        if m:
            l, kind, floor = m.groups(); l, floor = int(l)-1, int(floor)
            (openings if kind == "открыты" else closings).remove(l)
            assert positions[l] == floor
            doors[l] = kind == "открыты"
        m = re.search(r"Пассажир (\d+): начало (посадки|высадки), лифт (\d+), этаж (\d+)", line)
        if m:
            p, kind, l, floor = m.groups(); p, l, floor = int(p), int(l)-1, int(floor)
            assert doors[l] and positions[l] == floor and assigned[p] == l+1
            assert routes[p-1][0 if kind == "посадки" else 1] == floor
            (boards if kind == "посадки" else leaves).add(p)
        m = re.search(r"Пассажир (\d+): посадка завершена, лифт (\d+), этаж (\d+), занято (\d+)/(\d+)", line)
        if m:
            p, l, floor, load, cap = map(int, m.groups()); l -= 1
            boards.remove(p)
            assert doors[l] and positions[l] == floor == routes[p-1][0]
            assert p not in aboard and p not in delivered and assigned[p] == l+1
            aboard[p] = l; loads[l].add(p)
            assert len(loads[l]) == load <= capacity == cap
        m = re.search(r"Пассажир (\d+): высадка завершена, доставлен на этаж (\d+), лифт (\d+), занято (\d+)/(\d+)", line)
        if m:
            p, floor, l, load, cap = map(int, m.groups()); l -= 1
            leaves.remove(p)
            assert doors[l] and positions[l] == floor == routes[p-1][1]
            assert aboard.pop(p) == l and p not in delivered
            loads[l].remove(p); delivered.add(p)
            assert len(loads[l]) == load <= capacity == cap
    assert delivered == set(range(1, passengers + 1))
    assert not aboard and not any(doors) and not moves and not boards and not leaves


def ordinary(s, count):
    obs = s.observer()
    s.actors()
    s.finish(count)
    assert "Конец снимка" in s.output(obs) and "STOP DONE" in s.output(obs)


def observer_reconnect(s):
    first, second = s.observer(), s.observer()
    s.actors()
    wait_for(lambda: "Конец снимка" in s.output(first) and "Конец снимка" in s.output(second))
    first.terminate(); first.wait(timeout=3)
    first.expected_returncode = 128 + signal.SIGTERM
    third = s.observer()
    s.finish(5)
    assert "Конец снимка" in s.output(third)
    assert "Итог:" in s.output(second) and "Итог:" in s.output(third)


def reconnect(s, role, needle):
    lifts, passengers = s.actors()
    wait_for(lambda: needle in s.events())
    p = lifts[0] if role == "lift" else passengers[0]
    p.kill(); p.wait(timeout=3)
    p.expected_returncode = -signal.SIGKILL
    marker = "L1" if role == "lift" else "P1"
    wait_for(lambda: f"Участник {marker} отключён" in s.events())
    assert s.server.poll() is None
    time.sleep(0.05)
    replacement = s.actor(role, 1)
    s.finish(5)
    assert replacement.returncode == 0
    assert s.events().count(f"Участник {marker} подключён") == 2


def interruption(s, sig):
    obs = s.observer()
    s.actors()
    wait_for(lambda: "начало движения" in s.events())
    s.server.send_signal(sig)
    assert s.server.wait(timeout=5) == 128 + sig
    for p in s.processes[1:]:
        assert p.wait(timeout=4) == 0, s.output(p)
    assert "STOP INTERRUPTED" in s.output(obs)
    assert "назначенный лифт" in s.events()


def protocol(s):
    sock = s.raw()
    sock.sendall(b"HEL")
    time.sleep(0.02)
    sock.sendall(b"LO L 1\n")
    wait_for(lambda: "Участник L1 подключён" in s.events())
    duplicate = s.actor("lift", 1)
    assert duplicate.wait(timeout=4) == 1
    duplicate.expected_returncode = 1
    assert "REJECT" in s.output(duplicate)
    sock.sendall(b"ACK 1\n")
    wait_for(lambda: "Участник L1 отключён" in s.events())
    s.actors()
    s.finish(4)


def duplicate_ack(s):
    sock = s.raw(); sock.sendall(b"HELLO P 1\n")
    s.actor("lift", 1)
    buf = b""
    last = 0
    while b"STOP " not in buf:
        buf += sock.recv(4096)
        while b"\n" in buf:
            line, buf = buf.split(b"\n", 1)
            if line.startswith(b"STOP "):
                s.finish(1); return
            if line.startswith(b"DO "):
                seq = int(line.split()[1])
                assert seq > last
                last = seq
                sock.sendall(f"ACK {seq}\nACK {seq}\n".encode())
    raise AssertionError("Нет STOP")


def malformed(s):
    for message in [b"HELLO L 999999999999999999999\n", b"x"*600, b"HELLO\x00 L 1\n", b"HELLO X 1\n"]:
        sock = s.raw(); sock.sendall(message)
        try:
            assert not sock.recv(100)
        except ConnectionResetError:
            pass
    s.actors(); s.finish(4)


def server_loss(s):
    s.actors()
    wait_for(lambda: "начало движения" in s.events())
    s.server.kill(); s.server.wait(timeout=3)
    for p in s.processes[1:]:
        assert p.wait(timeout=4) == 1


def large_snapshot(s):
    sock = s.raw()
    sock.sendall(b"HELLO O 0\n")
    data = b""
    while "Конец снимка".encode() not in data:
        block = sock.recv(8192)
        assert block, "Снимок оборвался"
        data += block
    assert data.decode().count("Пассажир ") == 512
    s.server.send_signal(signal.SIGINT)
    assert s.server.wait(timeout=5) == 130


def late_observer(s):
    s.actors()
    wait_for(lambda: "Пассажир 1: посадка завершена" in s.events())
    obs = s.observer()
    s.finish(5)
    assert "Конец снимка" in s.output(obs) and "Итог:" in s.output(obs)


def run(name, scenario, callback, text=None):
    with tempfile.TemporaryDirectory(prefix="acos-ihw4-") as directory:
        s = Session(directory, scenario, text)
        try:
            callback(s)
        finally:
            s.close()
    print(f"PASS {name}", flush=True)


def main():
    cases = [
        ("basic", "basic.in", lambda s: ordinary(s, 4)),
        ("group", "group.in", lambda s: ordinary(s, 5)),
        ("empty", "empty.in", lambda s: ordinary(s, 0)),
        ("observers", "reconnect.in", observer_reconnect),
        ("late observer", "reconnect.in", late_observer),
        ("lift reconnect during opening", "reconnect.in", lambda s: reconnect(s, "lift", "Лифт 1: открытие дверей")),
        ("passenger reconnect during leaving", "reconnect.in", lambda s: reconnect(s, "passenger", "Пассажир 1: начало высадки")),
        ("lift reconnect", "reconnect.in", lambda s: reconnect(s, "lift", "Лифт 1: начало движения")),
        ("passenger reconnect", "reconnect.in", lambda s: reconnect(s, "passenger", "Пассажир 1: начало посадки")),
        ("passenger riding reconnect", "reconnect.in", lambda s: reconnect(s, "passenger", "Пассажир 1: посадка завершена")),
        ("SIGINT", "reconnect.in", lambda s: interruption(s, signal.SIGINT)),
        ("SIGTERM", "reconnect.in", lambda s: interruption(s, signal.SIGTERM)),
        ("fragmented registration and duplicate id", "basic.in", protocol),
        ("malformed frames", "basic.in", malformed),
        ("server loss", "reconnect.in", server_loss),
    ]
    for args in cases:
        run(*args)
    run("duplicate acknowledgements", None, duplicate_ack,
        "3 1 2 1 42 0\n0 0 5 5 5 5\n1\n1 3\n")
    rng = random.Random(42)
    for number in range(10):
        lifts, count = rng.randint(1, 3), rng.randint(1, 12)
        text = f"6 {lifts} {rng.randint(1,4)} {count} {number} 0\n0 3 1 1 1 1\n"
        text += " ".join(str(rng.randint(1,6)) for _ in range(lifts)) + "\n"
        for _ in range(count):
            a, b = rng.sample(range(1,7), 2)
            text += f"{a} {b}\n"
        run(f"random {number}", None, lambda s, n=count: ordinary(s, n), text)
    run("maximum snapshot", None, large_snapshot,
        "5 1 2 512 42 0\n0 0 1 1 1 1\n1\n" + "1 5\n" * 512)
    for path in ["invalid.in"]:
        with tempfile.TemporaryDirectory() as directory:
            p = subprocess.run([str(BIN / "elevator-server"), "127.0.0.1", "12000",
                                str(ROOT / "tests" / path), str(Path(directory)/"log")],
                               capture_output=True, timeout=3)
            assert p.returncode == 1
        print(f"PASS {path}", flush=True)
    print("Все 28 проверок пройдены", flush=True)


if __name__ == "__main__":
    main()
