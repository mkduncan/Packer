#!/usr/bin/env python3
"""Verify A3-05 & D-08: POSIX password prompt restores termios ECHO and re-raises SIGINT."""

import argparse
import os
import pty
import select
import signal
import subprocess
import termios
import time


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--packer", required=True)
    ap.add_argument("--archive", required=True)
    args = ap.parse_args()

    master_fd, slave_fd = pty.openpty()
    try:
        attrs = termios.tcgetattr(slave_fd)
        attrs[3] |= termios.ECHO
        termios.tcsetattr(slave_fd, termios.TCSANOW, attrs)

        proc = subprocess.Popen(
            [args.packer, "verify", args.archive],
            stdin=slave_fd,
            stdout=slave_fd,
            stderr=slave_fd,
            start_new_session=True,
            close_fds=True,
        )

        deadline = time.monotonic() + 10.0
        echo_disabled = False
        while time.monotonic() < deadline:
            rlist, _, _ = select.select([master_fd], [], [], 0.02)
            if rlist:
                try:
                    os.read(master_fd, 4096)
                except OSError:
                    break
            if proc.poll() is not None:
                raise AssertionError(f"packer exited prematurely ({proc.returncode}) before disabling ECHO")
            if (termios.tcgetattr(slave_fd)[3] & termios.ECHO) == 0:
                echo_disabled = True
                break

        if not echo_disabled:
            proc.kill()
            proc.wait()
            raise AssertionError("timed out waiting for password prompt to disable termios ECHO")

        # Give read() a moment to enter blocking read_line(), then deliver SIGINT.
        time.sleep(0.05)
        os.kill(proc.pid, signal.SIGINT)
        _, status = os.waitpid(proc.pid, 0)

        # Drain any trailing output written before re-raise.
        while True:
            rlist, _, _ = select.select([master_fd], [], [], 0.05)
            if not rlist:
                break
            try:
                if not os.read(master_fd, 4096):
                    break
            except OSError:
                break

        restored_echo = (termios.tcgetattr(slave_fd)[3] & termios.ECHO) != 0
        if not restored_echo:
            raise AssertionError("termios ECHO flag was NOT restored after SIGINT (A3-05 regression)")
        if not (os.WIFSIGNALED(status) and os.WTERMSIG(status) == signal.SIGINT):
            exit_code = os.WEXITSTATUS(status) if os.WIFEXITED(status) else -1
            raise AssertionError(
                f"expected process termination by SIGINT (D-08), got raw wait status {status} (exit={exit_code})"
            )
        print("password_pty_sigint: ECHO restored and SIGINT termination observed (PASS)")
        return 0
    finally:
        for fd in (master_fd, slave_fd):
            try:
                os.close(fd)
            except OSError:
                pass


if __name__ == "__main__":
    raise SystemExit(main())
