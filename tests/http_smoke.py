import http.client
import queue
import socket
import subprocess
import sys
import threading
import time
from pathlib import Path
from tempfile import TemporaryDirectory


ROOT = Path(__file__).resolve().parents[1]


def inspect_frame(response, session):
    assert response.fp.readline() == b"--frame\r\n"
    assert response.fp.readline() == b"Content-Type: image/jpeg\r\n"
    size = int(response.fp.readline().split(b":", 1)[1])
    assert response.fp.readline() == b"\r\n"
    jpeg = response.read(size)
    assert len(jpeg) == size
    assert jpeg[:3] == b"\xff\xd8" + bytes([session]) and jpeg[-2:] == b"\xff\xd9"
    assert response.read(2) == b"\r\n"


def verify(port, events):
    def request(path):
        connection = http.client.HTTPConnection("127.0.0.1", port, timeout=4)
        connection.request("GET", path)
        return connection.getresponse()

    def expect(event):
        assert events.get(timeout=4) == event

    expect("ready")
    with socket.create_connection(("127.0.0.1", port)), request("/") as response:
        assert response.status == 200 and b"/stream.mjpg" in response.read()
        try:
            unexpected = events.get(timeout=0.3)
        except queue.Empty:
            pass
        else:
            raise AssertionError(f"Idle connection opened capture: {unexpected}")

    with request("/snapshot.jpg") as response:
        assert response.status == 503
    expect("start 1")
    expect("stop 1")
    with request("/snapshot.jpg") as response:
        assert response.status == 200 and response.read()[:3] == b"\xff\xd8\x02"
    expect("start 2")
    expect("stop 2")

    with socket.socket() as slow:
        slow.settimeout(4)
        slow.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 4096)
        slow.connect(("127.0.0.1", port))
        slow.sendall(b"GET /stream.mjpg HTTP/1.0\r\n\r\n")
        expect("start 3")
        with request("/stream.mjpg") as fast:
            assert fast.status == 200
            inspect_frame(fast, 3)
            with request("/av.mkv") as missing_audio:
                assert missing_audio.status == 503
            expect("audio failed")
            inspect_frame(fast, 3)
            with request("/av.mkv") as av:
                assert av.status == 200
                expect("audio start")
                header = av.read(512)
                assert header.startswith(b"\x1a\x45\xdf\xa3") and b"A_PCM/INT/LIT" in header
                with request("/snapshot.jpg") as over_limit:
                    assert over_limit.status == 503
            expect("audio stop")
            until = time.monotonic() + 3.5
            frames = 0
            while time.monotonic() < until:
                inspect_frame(fast, 3)
                frames += 1
            assert frames > 10, frames
            while True:
                try:
                    if not slow.recv(8192):
                        raise AssertionError("Slow client closed without clearing its TCP backlog")
                except ConnectionResetError:
                    break
            assert events.empty(), "Viewers should share a single capture session"
        expect("stop 3")

    with request("/snapshot.jpg") as response:
        assert response.status == 200 and response.read()[:3] == b"\xff\xd8\x04"
    expect("start 4")
    expect("stop 4")

    with socket.create_connection(("127.0.0.1", port)) as pending:
        pending.sendall(b"GET /stream.mjpg HTTP/1.0\r\n\r\n")
        expect("start 5")
    expect("stop 5")
    with request("/snapshot.jpg") as response:
        assert response.status == 200 and response.read()[:3] == b"\xff\xd8\x06"
    expect("start 6")
    expect("stop 6")


def main():
    with TemporaryDirectory() as directory:
        binary = Path(directory) / "http_fixture"
        subprocess.run(
            [
                "cc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-pthread", "-Isrc",
                "tests/http_fixture.c", "src/http.c", "src/mkv.c", "-o", binary,
            ],
            cwd=ROOT, check=True,
        )
        with socket.socket() as listener:
            listener.bind(("127.0.0.1", 0))
            port = listener.getsockname()[1]
        fixture = subprocess.Popen([binary, str(port)], stdout=subprocess.PIPE, text=True)
        events = queue.Queue()

        def read_events():
            with fixture.stdout:
                for line in fixture.stdout:
                    events.put(line.strip())

        reader = threading.Thread(target=read_events, daemon=True)
        reader.start()
        try:
            verify(port, events)
        finally:
            fixture.terminate()
            fixture.wait(timeout=5)
            reader.join(timeout=5)
        assert fixture.returncode == 0, fixture.returncode
    print("HTTP demand, shared video, independent audio and slow-client timeout passed.")


if __name__ == "__main__":
    sys.exit(main())
