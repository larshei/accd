#!/usr/bin/env python3
"""
Smoke test of the agent's outputs (bdr.c) on a running, sandboxed accd:
two drivers join; with ACC_HOOK_NUMBERS a driver's line goes out as
`#<race number> <NAME>`, with ACC_HOOK_HIDE_COMMANDS a `!` line goes
back to its sender alone; a commands file made after the start (so the
sandbox must let it be read) says a line to one car and one to all;
the events file has every chat line once. Exits 0 on success.
"""

import os
import re
import signal
import socket
import struct
import subprocess
import tempfile
import time

from smoke_chat_length import collect, frame, join
from fake_client import wstr_a
from smoke_handshake import TCP_PORT, fail, write_cfg

DRIVERS = [
    (("Jean", "", "Dupre"), 90),
    (("Anna", "", "Berg"), 91),
]


def hexs(text):
    return text.encode().hex() if text else "-"


def main():
    script_dir = os.path.dirname(os.path.abspath(__file__))
    accd_bin = os.path.join(os.path.dirname(script_dir), "accd")
    if not os.access(accd_bin, os.X_OK):
        fail(f"accd binary not found at {accd_bin}")

    with tempfile.TemporaryDirectory(prefix="accd-bdr-") as tmp:
        cfg = os.path.join(tmp, "cfg")
        os.mkdir(cfg)
        write_cfg(cfg)
        env = dict(os.environ)
        env.update({
            "ACC_HOOK_COMMANDS": "acc_commands.txt",
            "ACC_HOOK_HIDE_COMMANDS": "1",
            "ACC_HOOK_NUMBERS": "1",
        })
        log = open(os.path.join(tmp, "accd.log"), "w")
        proc = subprocess.Popen(
            [accd_bin, "cfg"],
            cwd=tmp,
            env=env,
            stdout=log,
            stderr=subprocess.STDOUT,
            start_new_session=True,
        )
        socks = []
        bufs = {}
        try:
            deadline = time.monotonic() + 3.0
            while time.monotonic() < deadline:
                try:
                    with socket.create_connection(("127.0.0.1", TCP_PORT), timeout=0.2):
                        break
                except OSError:
                    time.sleep(0.05)
            else:
                fail(f"accd did not listen on {TCP_PORT} within 3s")

            for i, (names, number) in enumerate(DRIVERS):
                sock = socket.create_connection(("127.0.0.1", TCP_PORT), timeout=2)
                socks.append(sock)
                bufs[sock] = b""
                sock.sendall(join(f"S7656119900000000{i}", number, names))
                collect(proc, socks, bufs, 0.3)

            def say(i, text):
                msg = bytes([0x2A]) + wstr_a(text) + struct.pack("<i", 0)
                socks[i].sendall(frame(msg))
                return collect(proc, socks, bufs, 0.4)

            got = say(0, "hello all")
            if {s for s, _, t in got if t == "hello all"} != set(socks):
                fail("driver line not to both")
            # The race number is the server's pick, not the one asked for.
            numbered = {sender for _, sender, _ in got}
            if len(numbered) != 1 or not re.fullmatch(r"#\d+ JEAN DUPRE", next(iter(numbered))):
                fail(f"numbered sender: {numbered}")
            numbered = numbered.pop()

            got = say(0, "!help")
            if {s for s, _, t in got if t == "!help"} != {socks[0]}:
                fail("! command not to its sender alone")

            # Made after the start: the sandbox must let it be read.
            with open(os.path.join(tmp, "acc_commands.txt"), "a") as f:
                f.write("say 1002 0 BDR Bot to two\n")
                f.write("say * 4 - to all\n")
            got = collect(proc, socks, bufs, 1.0)
            to_two = {s for s, snd, t in got if t == "to two" and snd == "BDR Bot"}
            if to_two != {socks[1]}:
                fail(f"say to car 1002: {got}")
            if {s for s, _, t in got if t == "to all"} != set(socks):
                fail("say * not to both")
            if proc.poll() is not None:
                fail(f"accd exited with status {proc.returncode}")

            with open(os.path.join(tmp, "acc_events.log")) as f:
                events = f.read()
            want = [
                " loaded accd numbers hide\n",
                f" chat 0 {hexs(numbered)} {hexs('hello all')}\n",
                f" chat 0 {hexs(numbered)} {hexs('!help')}\n",
                f" chat 0 {hexs('BDR' + chr(0xa0) + 'Bot')} {hexs('to two')}\n",
                f" chat 4 - {hexs('to all')}\n",
            ]
            for line in want:
                if events.count(line) != 1:
                    fail(f"events: {line.strip()!r} {events.count(line)} times:\n{events}")
            print("PASS: agent events, numbers, hidden commands and say lines")
        finally:
            for sock in socks:
                sock.close()
            try:
                os.killpg(proc.pid, signal.SIGTERM)
                proc.wait(timeout=2)
            except (ProcessLookupError, subprocess.TimeoutExpired):
                try:
                    os.killpg(proc.pid, signal.SIGKILL)
                except ProcessLookupError:
                    pass
            log.close()
            with open(os.path.join(tmp, "accd.log")) as f:
                for line in f:
                    if "sandbox" in line or "bdr" in line or "landlock" in line:
                        print("  accd: " + line.rstrip())


if __name__ == "__main__":
    main()
