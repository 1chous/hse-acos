import errno
import random
import re
import select
import signal
import socket
import subprocess
import tempfile
import threading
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


class Relay:
    def __init__(self, server_port):
        self.front = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.back = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.front.bind(("127.0.0.1", 0))
        self.back.connect(("127.0.0.1", int(server_port)))
        self.port = self.front.getsockname()[1]
        self.client = None
        self.dropped = set()
        self.error = None
        self.stopped = threading.Event()
        self.thread = threading.Thread(target=self.run, daemon=True)
        self.thread.start()

    def run(self):
        try:
            while not self.stopped.is_set():
                ready, _, _ = select.select([self.front, self.back], [], [], 0.02)
                for sock in ready:
                    try:
                        data, address = sock.recvfrom(1024)
                    except OSError as error:
                        if error.errno in {errno.ECONNREFUSED, errno.EHOSTUNREACH, errno.ENETUNREACH}:
                            continue
                        raise
                    if sock is self.front:
                        self.client = address
                    kind = data.split()[0]
                    if kind in {b"HELLO", b"OK", b"DO", b"ACK", b"STOP", b"BYE"} and kind not in self.dropped:
                        self.dropped.add(kind)
                        continue
                    for _ in range(2):
                        try:
                            if sock is self.front:
                                self.back.send(data)
                            elif self.client:
                                self.front.sendto(data, self.client)
                        except OSError as error:
                            if error.errno not in {errno.ECONNREFUSED, errno.EHOSTUNREACH, errno.ENETUNREACH}:
                                raise
        except Exception as error:
            self.error = error

    def close(self):
        self.stopped.set()
        self.thread.join(timeout=1)
        self.front.close()
        self.back.close()
        assert not self.thread.is_alive(), "UDP-посредник не завершился"


class Session:
    def __init__(self, directory, scenario, text=None):
        self.directory = Path(directory)
        self.processes, self.files, self.relays = [], [], []
        with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as probe:
            probe.bind(("127.0.0.1", 0))
            self.port = str(probe.getsockname()[1])
        self.config = self.directory / "input.in"
        self.config.write_text(text if text is not None else (ROOT / "tests" / scenario).read_text())
        values = list(map(int, self.config.read_text().split()))
        self.lifts, self.passengers = values[1], values[3]
        self.log = self.directory / "events.log"
        self.server = self.launch("elevator-server", "127.0.0.1", self.port, self.config, self.log)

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

    def ready(self):
        wait_for(lambda: "Готово" in self.output(self.server) or self.server.poll() is not None)
        assert self.server.poll() is None, self.output(self.server)

    def actors(self, losses=False):
        for role, count in [("lift", self.lifts), ("passenger", self.passengers)]:
            for number in range(1, count + 1):
                port = self.port
                if losses:
                    relay = Relay(port)
                    self.relays.append(relay)
                    port = relay.port
                self.launch("elevator-client", "127.0.0.1", port, role, number)

    def finish(self, expected=0):
        assert self.server.wait(timeout=20) == expected, self.output(self.server)
        for process in self.processes[1:]:
            assert process.wait(timeout=5) == 0, self.output(process)
        for relay in self.relays:
            assert relay.error is None, relay.error
        if expected == 0:
            validate(self.events(), self.config)
            assert f"Итог: доставлено {self.passengers}/{self.passengers}" in self.events()

    def close(self):
        for process in self.processes:
            if process.poll() is None:
                process.terminate()
        for process in self.processes:
            try:
                process.wait(timeout=3)
            except subprocess.TimeoutExpired:
                process.kill()
                process.wait(timeout=3)
        for relay in self.relays:
            relay.close()
        for file in self.files:
            file.close()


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



def ordinary(session):
    session.actors()
    session.finish()


def losses(session):
    session.actors(losses=True)
    session.finish()
    dropped = set().union(*(relay.dropped for relay in session.relays))
    assert dropped == {b"HELLO", b"OK", b"DO", b"ACK", b"STOP", b"BYE"}, dropped
    for process in session.processes[1:]:
        sequences = re.findall(r"Команда (\d+):", session.output(process))
        assert len(sequences) == len(set(sequences)), session.output(process)


def malformed(session):
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as sock:
        target = ("127.0.0.1", int(session.port))
        for packet in [b"HELLO", b"x" * 600, b"HELLO\x00 L 1 0123456789abcdef",
                       b"HELLO L 999999999999999999999 0123456789abcdef",
                       b"HELLO O 0 0123456789abcdef", b"ACK unknown 1"]:
            sock.sendto(packet, target)
    ordinary(session)


def duplicate_id(session):
    first = session.launch("elevator-client", "127.0.0.1", session.port, "lift", 1)
    wait_for(lambda: "Зарегистрирован" in session.output(first))
    second = session.launch("elevator-client", "127.0.0.1", session.port, "lift", 1)
    assert second.wait(timeout=6) == 1, session.output(second)
    session.processes.remove(second)
    assert "duplicate_id" in session.output(second)
    for number in range(1, session.passengers + 1):
        session.launch("elevator-client", "127.0.0.1", session.port, "passenger", number)
    session.finish()


def interruption(session):
    session.actors()
    wait_for(lambda: "начало движения" in session.events())
    session.server.send_signal(signal.SIGINT)
    session.finish(128 + signal.SIGINT)
    assert "назначенный лифт" in session.events()
    assert all("STOP INTERRUPTED" in session.output(p) for p in session.processes[1:])


def run(name, scenario, callback, text=None):
    with tempfile.TemporaryDirectory(prefix="acos-ihw5-") as directory:
        session = Session(directory, scenario, text)
        try:
            session.ready()
            callback(session)
        finally:
            session.close()
    print(f"PASS {name}", flush=True)


def main():
    cases = [
        ("basic", "basic.in", ordinary),
        ("group", "group.in", ordinary),
        ("empty", "empty.in", ordinary),
        ("losses and duplicates", None, losses,
         "3 1 2 2 42 0\n0 0 450 250 250 250\n1\n1 3\n1 2\n"),
        ("malformed datagrams", "basic.in", malformed),
        ("duplicate id", "group.in", duplicate_id),
        ("SIGINT", "reconnect.in", interruption),
    ]
    for case in cases:
        run(*case)
    rng = random.Random(42)
    for number in range(3):
        lifts, count = rng.randint(1, 3), rng.randint(1, 8)
        text = f"6 {lifts} {rng.randint(1, 3)} {count} {number} 0\n0 3 1 1 1 1\n"
        text += " ".join(str(rng.randint(1, 6)) for _ in range(lifts)) + "\n"
        for _ in range(count):
            start, end = rng.sample(range(1, 7), 2)
            text += f"{start} {end}\n"
        run(f"random {number}", None, ordinary, text)
    with tempfile.TemporaryDirectory() as directory:
        process = subprocess.run([str(BIN / "elevator-server"), "127.0.0.1", "18080",
                                  str(ROOT / "tests/invalid.in"), str(Path(directory) / "log")],
                                 capture_output=True, timeout=3)
        assert process.returncode == 1, process.stdout + process.stderr
    print("PASS invalid input", flush=True)
    print("Все 11 проверок пройдены", flush=True)


if __name__ == "__main__":
    main()
