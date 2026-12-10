import json
import subprocess
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]


def docker(*args):
    return subprocess.check_output(["docker", *args], text=True, timeout=90)


def main():
    mount = f"type=bind,source={ROOT},target=/source,readonly"
    prepare = "cp -R /source /tmp/work && make -C /tmp/work -B all"
    server = docker("run", "-d", "--network", "bridge", "--mount", mount, "gcc:14",
                    "sh", "-c", prepare + " && exec /tmp/work/build/elevator-server "
                    "0.0.0.0 18080 /tmp/work/tests/basic.in /tmp/events.log").strip()
    client = None
    try:
        deadline = time.monotonic() + 40
        while "Готово:" not in docker("logs", server):
            assert time.monotonic() < deadline, "Сервер не запустился"
            time.sleep(0.1)
        ip = json.loads(docker("inspect", server))[0]["NetworkSettings"]["Networks"]["bridge"]["IPAddress"]
        assert ip
        script = prepare + " || exit 1; cd /tmp/work; pids=''; "
        for role, count in [("lift", 2), ("passenger", 4)]:
            for number in range(1, count + 1):
                script += f"./build/elevator-client {ip} 18080 {role} {number} & pids=\"$pids $!\"; "
        script += "status=0; for pid in $pids; do wait \"$pid\" || status=1; done; exit \"$status\""
        client = docker("run", "-d", "--network", "bridge", "--mount", mount,
                        "gcc:14", "sh", "-c", script).strip()
        assert docker("wait", client).strip() == "0", docker("logs", client)
        assert docker("wait", server).strip() == "0", docker("logs", server)
        output = docker("logs", server)
        assert "Итог: доставлено 4/4" in output, output
        print(output)
        print("PASS distributed UDP: 4/4, сервер и клиенты в разных Linux-контейнерах")
    finally:
        if client:
            docker("rm", "-f", client)
        docker("rm", "-f", server)


if __name__ == "__main__":
    main()
