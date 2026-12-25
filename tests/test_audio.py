"""Send silence over local sockets. Only the opt-in CoreAudio tests open a device."""
from http.client import HTTPConnection, parse_headers
import os
from pathlib import Path
import select
import struct
import socket
import subprocess
import time
import unittest

ROOT = Path(__file__).resolve().parents[1]
RECEIVER = ROOT / "idrex_audio"
CHUNK = bytes(441 * 2 * 2)


@unittest.skipUnless(RECEIVER.is_file(), "native receiver requires macOS")
class ReceiverTests(unittest.TestCase):
    def setUp(self):
        self.server = self.listen()

    def listen(self):
        server = socket.socket()
        self.addCleanup(server.close)
        server.bind(("127.0.0.1", 0))
        server.listen()
        server.settimeout(3)
        return server

    def start_receiver(self, server, *flags, output=False):
        args = [RECEIVER, "--port", str(server.getsockname()[1]), *flags]
        if not output:
            args.append("--no-output")
        proc = subprocess.Popen(
            args, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, text=True)
        self.addCleanup(self.cleanup_process, proc)
        return proc

    def accept(self, server):
        conn, _ = server.accept()
        self.addCleanup(conn.close)
        return conn

    def connect(self, *flags, output=False):
        proc = self.start_receiver(self.server, *flags, output=output)
        return proc, self.accept(self.server)

    @staticmethod
    def cleanup_process(proc):
        if proc.poll() is None:
            proc.kill()
        proc.communicate()

    def test_duration_interrupts_partial_chunk(self):
        proc, conn = self.connect("--duration", "0.20")
        conn.sendall(CHUNK[:7])
        _, out = proc.communicate(timeout=1.5)
        self.assertEqual(proc.returncode, 0, out)
        self.assertIn("chunks=0", out)

    def test_timeout_before_first_chunk_is_an_error(self):
        proc, _ = self.connect("--exit-on-eof", "--connect-timeout", "0.2")
        _, out = proc.communicate(timeout=1.5)
        self.assertNotEqual(proc.returncode, 0)
        self.assertIn("timed out", out)

    def test_eof_and_fixed_buffer(self):
        proc, conn = self.connect("--exit-on-eof", "--buffer-ms", "70")
        conn.sendall(CHUNK + CHUNK[:20])
        conn.close()
        _, out = proc.communicate(timeout=2)
        self.assertEqual(proc.returncode, 0, out)
        self.assertIn("chunks=1", out)
        self.assertIn("buffer=70ms", out)

    def test_no_output_still_suppresses_low_latency_device(self):
        proc, conn = self.connect("--low-latency", "--exit-on-eof")
        conn.sendall(CHUNK)
        conn.close()
        _, out = proc.communicate(timeout=2)
        self.assertEqual(proc.returncode, 0, out)
        self.assertIn("adaptive=1 output=none", out)
        self.assertIn("chunks=1 reconnects=0", out)
        self.assertNotIn("CoreAudio ready", out)

    def test_bursts_increase_adaptive_target(self):
        proc, conn = self.connect("--connect-timeout", "2")
        conn.sendall(CHUNK)
        for _ in range(5):
            time.sleep(0.10)
            conn.sendall(CHUNK * 10)
        conn.close()
        # The launcher can stop the receiver while it waits for a new stream.
        # The summary should describe the last complete packet it received.
        with self.server.accept()[0]:
            proc.terminate()
            _, out = proc.communicate(timeout=2)
        self.assertEqual(proc.returncode, 0, out)
        self.assertIn("chunks=51 reconnects=0 target=160ms", out)

    def test_timeout_also_applies_on_reconnect(self):
        proc, conn = self.connect("--connect-timeout", "0.45")
        conn.sendall(CHUNK)
        conn.close()
        with self.server.accept()[0] as replacement:
            replacement.sendall(CHUNK[:3])
            _, out = proc.communicate(timeout=2)
        self.assertNotEqual(proc.returncode, 0)
        self.assertIn("timed out", out)
        self.assertIn("chunks=1", out)

    def test_reconnect_starts_at_a_fresh_chunk(self):
        proc, first = self.connect("--duration", "1.0", "--connect-timeout", "0.5")
        first.sendall(CHUNK + CHUNK[:-1])
        first.close()
        with self.server.accept()[0] as second:
            second.sendall(CHUNK + CHUNK[:1])
            _, out = proc.communicate(timeout=2)
        self.assertEqual(proc.returncode, 0, out)
        self.assertIn("chunks=2", out)
        self.assertIn("reconnects=1", out)

    def test_shutdown_interrupts_idle_connection(self):
        proc, _ = self.connect()
        time.sleep(0.05)
        proc.terminate()
        proc.communicate(timeout=1)
        self.assertEqual(proc.returncode, 0)

    @unittest.skipUnless(os.environ.get("IDREX_TEST_COREAUDIO") == "1", "requires a Mac output device")
    def test_coreaudio_ready_before_first_packet(self):
        # A partial packet must neither trigger device startup nor count as audio.
        proc, conn = self.connect("--connect-timeout", "0.35", output=True)
        conn.sendall(CHUNK[:7])
        _, out = proc.communicate(timeout=3)
        self.assertNotEqual(proc.returncode, 0)
        self.assertIn("CoreAudio ready", out)
        self.assertIn("timed out waiting for a complete audio packet", out)
        self.assertIn("chunks=0", out)
        self.assertIn("underruns=0 overruns=0", out)

    @unittest.skipUnless(os.environ.get("IDREX_TEST_COREAUDIO") == "1", "requires a Mac output device")
    def test_low_latency_playback_after_reconnect(self):
        proc, conn = self.connect("--low-latency", "--connect-timeout", "3", output=True)
        conn.sendall(CHUNK * 2 + CHUNK[:13])
        conn.close()
        with self.server.accept()[0] as replacement:
            start = time.monotonic()
            for i in range(65):
                replacement.sendall(CHUNK)
                time.sleep(max(0, start + (i + 1) * 0.02 - time.monotonic()))
            proc.terminate()
            _, out = proc.communicate(timeout=3)
        self.assertEqual(proc.returncode, 0, out)
        self.assertIn("(AudioUnit)", out)
        self.assertIn("chunks=67 reconnects=1", out)
        self.assertRegex(out, r"buf=[1-9][0-9]*\.")
        self.assertIn("underruns=0 overruns=0 non_silent=0.0%", out)

    @unittest.skipUnless(os.environ.get("IDREX_TEST_COREAUDIO") == "1", "requires a Mac output device")
    def test_simultaneous_coreaudio_start_and_stop(self):
        # Launch both before accepting either connection so that device startup
        # overlaps. Each listener identifies its receiver regardless of order.
        receivers = [(self.start_receiver(server, "--exit-on-eof", output=True), server, count)
                     for server, count in ((self.server, 70), (self.listen(), 110))]
        streams = [(proc, self.accept(server), count) for proc, server, count in receivers]
        start = time.monotonic()
        for i in range(110):
            for _, conn, count in streams:
                if i < count:
                    conn.sendall(CHUNK)
                    if i + 1 == count:
                        conn.shutdown(socket.SHUT_WR)
            time.sleep(max(0, start + (i + 1) * 0.02 - time.monotonic()))
        for proc, _, count in streams:
            with self.subTest(chunks=count):
                _, out = proc.communicate(timeout=3)
                self.assertEqual(proc.returncode, 0, out)
                self.assertIn("output=coreaudio", out)
                self.assertIn(f"chunks={count} reconnects=0", out)
                self.assertIn("underruns=0 overruns=0 non_silent=0.0%", out)


class ServerTests(unittest.TestCase):
    def test_loopback_http_websocket_and_pcm(self):
        with socket.socket() as a, socket.socket() as b:
            a.bind(("127.0.0.1", 0))
            b.bind(("127.0.0.1", 0))
            pcm, web = a.getsockname(), b.getsockname()
        with subprocess.Popen(
                [ROOT / "build/test_audio_server", str(pcm[1]), str(web[1])],
                stdin=subprocess.PIPE, stdout=subprocess.PIPE) as server:
            try:
                self.assertTrue(select.select([server.stdout], [], [], 3)[0])
                self.assertEqual(server.stdout.readline(), b"ready\n")
                with socket.create_connection(web, timeout=2) as pending:
                    # An incomplete request must not delay other clients.
                    pending.sendall(b"GET / HTTP/1.1\r\n")
                    http = HTTPConnection(*web, timeout=2)
                    try:
                        http.request("GET", "/")
                        resp = http.getresponse()
                        self.assertEqual(resp.status, 200)
                        self.assertEqual(resp.read(), (ROOT / "web/player.html").read_bytes())
                    finally:
                        http.close()

                    with socket.create_connection(pcm, timeout=2) as raw, \
                            socket.create_connection(web, timeout=2) as ws, \
                            raw.makefile("rb") as stream, ws.makefile("rb") as frames:
                        ws.sendall(b"GET /ws HTTP/1.1\r\nHost: localhost\r\nUpgrade: websocket\r\n"
                                   b"Connection: Upgrade\r\nSec-WebSocket-Version: 13\r\n"
                                   b"Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n\r\n")
                        self.assertIn(b" 101 ", frames.readline())
                        headers = parse_headers(frames)
                        self.assertEqual(headers["Sec-WebSocket-Accept"], "s3pPLMBiTxaQ9kYGzzhZRbK+xOo=")
                        sequence = []
                        for _ in range(3):
                            self.assertEqual(stream.read(len(CHUNK)), CHUNK)
                            self.assertEqual(frames.read(4), b"\x82\x7e" + struct.pack(">H", len(CHUNK) + 8))
                            sequence.append(struct.unpack("<II", frames.read(8))[0])
                            self.assertEqual(frames.read(len(CHUNK)), CHUNK)
                        self.assertEqual(sequence, list(range(sequence[0], sequence[0] + 3)))

                        # The browser sends a masked Close on Stop Audio. PCM
                        # already in flight may precede the acknowledgement.
                        ws.sendall(b"\x88\x80" + os.urandom(4))
                        deadline = time.monotonic() + 2
                        header = frames.read(2)
                        while header == b"\x82\x7e" and time.monotonic() < deadline:
                            self.assertEqual(frames.read(2), struct.pack(">H", len(CHUNK) + 8))
                            self.assertEqual(len(frames.read(len(CHUNK) + 8)), len(CHUNK) + 8)
                            header = frames.read(2)
                        self.assertEqual(header, b"\x88\x00")
                        self.assertEqual(frames.read(1), b"")
            finally:
                server.stdin.close()
                try:
                    server.wait(timeout=2)
                except subprocess.TimeoutExpired:
                    server.kill()
                    raise
            self.assertEqual(server.returncode, 0)


if __name__ == "__main__":
    unittest.main(verbosity=2)
