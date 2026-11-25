#!/usr/bin/env python3
"""Проверка сервера и клиентов в разных сетевых пространствах Linux."""
import json
import subprocess
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]


def docker(*args):
    return subprocess.check_output(["docker", *args], text=True)


def main():
    mount = f"type=bind,source={ROOT},target=/source,readonly"
    prepare = "cp -R /source /tmp/work && make -C /tmp/work -B all"
    server = docker("run", "-d", "--network", "bridge", "--mount", mount, "gcc:14",
                    "sh", "-c", prepare + " && exec /tmp/work/build/elevator-server "
                    "0.0.0.0 18080 /tmp/work/tests/reconnect.in /tmp/events.log").strip()
    try:
        deadline = time.monotonic() + 40
        while "Готово:" not in docker("logs", server):
            assert time.monotonic() < deadline, "Сервер не запустился"
            time.sleep(0.1)
        ip = json.loads(docker("inspect", server))[0]["NetworkSettings"]["Networks"]["bridge"]["IPAddress"]
        assert ip
        # Клиенты работают в одном контейнере, сервер — в другом, без общей IPC-памяти.
        script = prepare + " || exit 1; cd /tmp/work; "
        script += f"./build/elevator-observer {ip} 18080 > /tmp/observer.log & observer=$!; "
        script += "pids=''; "
        for role, count in [("lift", 2), ("passenger", 5)]:
            for number in range(1, count + 1):
                script += f"./build/elevator-client {ip} 18080 {role} {number} > /tmp/{role}{number}.log & pids=\"$pids $!\"; "
        script += "status=0; for pid in $pids; do wait \"$pid\" || status=1; done; "
        script += "wait \"$observer\" || status=1; cat /tmp/observer.log; exit \"$status\""
        output = docker("run", "--rm", "--network", "bridge", "--mount", mount,
                        "gcc:14", "sh", "-c", script)
        assert "Итог: доставлено 5/5" in output and "STOP DONE" in output
        assert docker("wait", server).strip() == "0"
        print(f"Сервер: отдельный Linux-контейнер, адрес {ip}:18080")
        print("Клиенты и наблюдатель: другой Linux-контейнер, сеть Docker bridge")
        print(output)
        print("PASS distributed TCP: 5/5, все процессы завершились")
    finally:
        docker("rm", "-f", server)


if __name__ == "__main__":
    main()
