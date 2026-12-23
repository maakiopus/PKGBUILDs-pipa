#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Host end-to-end test for pipa-camera-upright.

It uses a synthetic PipeWire source and a normal pipewiresrc consumer linked
with pw-link (the same Link objects pipa-orientation watches). The V4L2 half is
skipped unless --v4l2-device points at a real v4l2loopback capture device.

Run from the pipa-orientation directory:
    python3 tests/upright-e2e.py
    python3 tests/upright-e2e.py --v4l2-device /dev/video20
"""

import argparse
import os
import queue
import shutil
import signal
import subprocess
import sys
import tempfile
import threading
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def run(cmd, **kwargs):
    return subprocess.run(cmd, check=True, **kwargs)


def wait_for(predicate, timeout, what):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        value = predicate()
        if value:
            return value
        time.sleep(0.1)
    raise AssertionError(f"timeout waiting for {what}")


class Helper:
    def __init__(self, binary, args):
        self.proc = subprocess.Popen(
            [binary] + args,
            stdin=subprocess.PIPE,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.PIPE,
            text=True,
            bufsize=1,
        )
        self.lines = queue.Queue()
        self.seen = []
        self.reader = threading.Thread(target=self._read, daemon=True)
        self.reader.start()

    def _read(self):
        for line in self.proc.stderr:
            self.seen.append(line)
            self.lines.put(line)

    def send(self, line):
        self.proc.stdin.write(line + "\n")
        self.proc.stdin.flush()

    def wait_line(self, needle, timeout=10):
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            try:
                line = self.lines.get(timeout=max(0.0, deadline - time.monotonic()))
            except queue.Empty:
                break
            if needle in line:
                return line
        raise AssertionError(
            f"helper did not print {needle!r} (rc={self.proc.poll()}); "
            f"output: {''.join(self.seen)}"
        )

    def stop(self):
        if self.proc.poll() is None:
            self.proc.send_signal(signal.SIGTERM)
            try:
                self.proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                self.proc.kill()
                self.proc.wait()

    def kill(self):
        if self.proc.poll() is None:
            self.proc.kill()
            self.proc.wait()


def ports(kind, prefix):
    out = subprocess.run(
        ["pw-link", kind], capture_output=True, text=True, check=False
    ).stdout
    return [
        line.strip() for line in out.splitlines() if line.strip().startswith(prefix)
    ]


def pw_link_text():
    return subprocess.run(
        ["pw-link", "-l"], capture_output=True, text=True, check=False
    ).stdout


def v4l2_reader_present(device, exclude):
    for pid in os.listdir("/proc"):
        if not pid.isdigit() or int(pid) in exclude:
            continue
        fd_dir = os.path.join("/proc", pid, "fd")
        try:
            fds = os.listdir(fd_dir)
        except OSError:
            continue
        for fd in fds:
            try:
                if os.readlink(os.path.join(fd_dir, fd)) == device:
                    return True
            except OSError:
                continue
    return False


def build_helper(tmpdir):
    binary = os.path.join(tmpdir, "pipa-camera-upright")
    flags = subprocess.run(
        ["pkg-config", "--cflags", "--libs", "gstreamer-1.0", "gstreamer-app-1.0"],
        capture_output=True,
        text=True,
        check=True,
    ).stdout.split()
    run(
        [
            "gcc",
            "-O2",
            "-Wall",
            "-Wextra",
            "-Werror",
            "-o",
            binary,
            os.path.join(ROOT, "pipa-camera-upright.c"),
        ]
        + flags
    )
    return binary


def test_pipewire(binary, tag):
    producer = f"pipa-e2e-src-{tag}"
    upright = f"pipa-e2e-upright-{tag}"
    consumer = f"pipa-e2e-consumer-{tag}"
    producer_proc = consumer_proc = None
    helper = None
    try:
        producer_proc = subprocess.Popen(
            [
                "gst-launch-1.0",
                "-q",
                "-e",
                "videotestsrc",
                "is-live=true",
                "!",
                "video/x-raw,width=320,height=240,framerate=30/1",
                "!",
                "videoconvert",
                "!",
                "pipewiresink",
                "mode=provide",
                f"stream-properties=props,media.class=Video/Source,"
                f"node.name={producer},node.description=E2E_Src,media.role=Camera",
            ],
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
        )
        wait_for(lambda: ports("-o", producer), 10, f"{producer} output port")

        helper = Helper(
            binary,
            [
                "--target",
                producer,
                "--node-name",
                upright,
                "--description",
                "E2E_Upright",
                "--direction",
                "1",
                "--start-idle",
            ],
        )
        helper.wait_line("capture idle", 10)
        assert not any("capture started" in line for line in helper.seen), (
            "capture started while idle"
        )
        upright_ports = wait_for(
            lambda: ports("-o", upright), 10, f"{upright} output port"
        )

        outfile = os.path.join(tempfile.gettempdir(), f"{consumer}.raw")
        if os.path.exists(outfile):
            os.unlink(outfile)
        consumer_proc = subprocess.Popen(
            [
                "gst-launch-1.0",
                "-q",
                "pipewiresrc",
                "autoconnect=false",
                f"client-name={consumer}",
                "!",
                "filesink",
                f"location={outfile}",
            ],
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
        )
        consumer_port = wait_for(
            lambda: ports("-i", consumer), 10, f"{consumer} input port"
        )[0]
        run(["pw-link", upright_ports[0], consumer_port])
        links = wait_for(lambda: pw_link_text(), 5, "pw-link output")
        assert upright_ports[0] in links and consumer_port in links

        # The daemon sends this after seeing the Link object for the port pair.
        helper.send("start")
        helper.wait_line("capture started", 10)
        wait_for(
            lambda: os.path.exists(outfile) and os.path.getsize(outfile) > 0,
            10,
            "consumer frames",
        )

        helper.send("6")
        helper.wait_line("direction 6", 5)

        helper.send("stop")
        helper.wait_line("capture stopped", 5)
        size = os.path.getsize(outfile)
        time.sleep(1)
        assert os.path.getsize(outfile) == size, "frames still flowing after stop"

        helper.send("start")
        helper.wait_line("capture started", 5)
        wait_for(lambda: os.path.getsize(outfile) > size, 10, "frames after restart")
        print("PipeWire path: PASS")
    finally:
        if helper is not None:
            helper.stop()
        for proc in (consumer_proc, producer_proc):
            if proc is not None and proc.poll() is None:
                proc.terminate()
                try:
                    proc.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    proc.kill()


def test_v4l2(binary, device, tag):
    if not device:
        print("V4L2 path: SKIP (no --v4l2-device)")
        return
    if not os.path.exists(device) or not os.access(device, os.W_OK):
        print(f"V4L2 path: SKIP ({device} missing or not writable)")
        return
    producer = f"pipa-e2e-src-{tag}"
    upright = f"pipa-e2e-upright-v4l2-{tag}"
    producer_proc = reader_proc = None
    helper = None
    try:
        producer_proc = subprocess.Popen(
            [
                "gst-launch-1.0",
                "-q",
                "-e",
                "videotestsrc",
                "is-live=true",
                "!",
                "video/x-raw,width=320,height=240,framerate=30/1",
                "!",
                "videoconvert",
                "!",
                "pipewiresink",
                "mode=provide",
                f"stream-properties=props,media.class=Video/Source,"
                f"node.name={producer},node.description=E2E_Src,media.role=Camera",
            ],
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
        )
        wait_for(lambda: ports("-o", producer), 10, f"{producer} output port")

        helper = Helper(
            binary,
            [
                "--target",
                producer,
                "--node-name",
                upright,
                "--description",
                "E2E_Upright_V4L2",
                "--direction",
                "1",
                "--start-idle",
                "--v4l2-device",
                device,
            ],
        )
        helper.wait_line("V4L2 output on", 10)
        helper.wait_line("capture idle", 10)
        assert not any("capture started" in line for line in helper.seen), (
            "capture started while idle"
        )

        outfile = os.path.join(tempfile.gettempdir(), f"{upright}.raw")
        if os.path.exists(outfile):
            os.unlink(outfile)
        reader_proc = subprocess.Popen(
            [
                "gst-launch-1.0",
                "-q",
                "v4l2src",
                f"device={device}",
                "!",
                "filesink",
                f"location={outfile}",
            ],
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
        )
        wait_for(
            lambda: v4l2_reader_present(device, {os.getpid(), helper.proc.pid}),
            10,
            f"reader of {device}",
        )
        helper.send("start")
        helper.wait_line("capture started", 10)
        wait_for(
            lambda: os.path.exists(outfile) and os.path.getsize(outfile) > 0,
            10,
            "V4L2 reader frames",
        )
        helper.send("stop")
        helper.wait_line("capture stopped", 5)
        print("V4L2 path: PASS")
    finally:
        if helper is not None:
            helper.stop()
        for proc in (reader_proc, producer_proc):
            if proc is not None and proc.poll() is None:
                proc.terminate()
                try:
                    proc.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    proc.kill()


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--helper", help="prebuilt pipa-camera-upright binary")
    parser.add_argument("--v4l2-device", help="optional v4l2loopback capture device")
    args = parser.parse_args()

    if shutil.which("gst-launch-1.0") is None or shutil.which("pw-link") is None:
        print("SKIP: gst-launch-1.0 and pw-link are required")
        return 0
    if subprocess.run(["pw-cli", "info", "0"], capture_output=True).returncode != 0:
        print("SKIP: PipeWire is not running")
        return 0

    tag = str(os.getpid())
    with tempfile.TemporaryDirectory(prefix="pipa-upright-e2e-") as tmpdir:
        binary = args.helper or build_helper(tmpdir)
        test_pipewire(binary, tag)
        test_v4l2(binary, args.v4l2_device, tag)
    return 0


if __name__ == "__main__":
    sys.exit(main())
