# SPDX-License-Identifier: LGPL-2.1-or-later
"""CI observation of captured FreeCAD child output before log caps/deletion."""

import os
from pathlib import Path
import shlex
import subprocess

from coin_errors import COIN_ERROR_RE


class OutputObserver:
    def __init__(self, marker):
        self.marker = Path(marker)
        self.tail = ""

    def observe(self, chunk, final=False):
        text = chunk.decode("utf-8", errors="replace") if isinstance(chunk, bytes) else chunk or ""
        text = self.tail + text
        self.tail = text[-64:]
        match = COIN_ERROR_RE.search(text)
        # A chunk ending in "Coin error" may continue with "s". Wait for
        # the actual word boundary or EOF before deciding it is an error.
        if match and (final or match.end() < len(text)
                      or match.group(0) not in {"Coin error", "Coin read error"}):
            descriptor = os.open(self.marker, os.O_WRONLY | os.O_CREAT | os.O_APPEND, 0o600)
            try:
                os.write(descriptor, (match.group(0)[:2000] + "\n").encode("utf-8"))
            finally:
                os.close(descriptor)


class ObservedPipe:
    def __init__(self, stream, observer):
        self.stream, self.observer = stream, observer

    def __getattr__(self, name):
        return getattr(self.stream, name)

    def read(self, *args):
        chunk = self.stream.read(*args)
        self.observer.observe(chunk, final=not chunk or not args or args[0] == -1)
        return chunk

    def readline(self, *args):
        chunk = self.stream.readline(*args)
        self.observer.observe(chunk, final=not chunk)
        return chunk

    def read1(self, *args):
        chunk = self.stream.read1(*args)
        self.observer.observe(chunk, final=not chunk)
        return chunk

    def readinto(self, buffer):
        size = self.stream.readinto(buffer)
        self.observer.observe(bytes(buffer[:size]), final=not size)
        return size

    def readinto1(self, buffer):
        size = self.stream.readinto1(buffer)
        self.observer.observe(bytes(buffer[:size]), final=not size)
        return size

    def readlines(self, *args):
        lines = self.stream.readlines(*args)
        for line in lines:
            self.observer.observe(line)
        return lines

    def __iter__(self):
        return self

    def __next__(self):
        line = self.readline()
        if not line:
            raise StopIteration
        return line

    def __enter__(self):
        return self

    def close(self):
        self.observer.observe("", final=True)
        self.stream.close()

    def __exit__(self, *args):
        self.close()


def install(marker):
    """Observe real FreeCAD children; leave arbitrary mock/fixture output alone."""
    original = subprocess.Popen
    if getattr(original, "coin_observed", False):
        return

    class ObservedPopen(original):
        coin_observed = True

        def __init__(self, args, *positional, **kwargs):
            command = args
            if isinstance(args, (str, bytes, os.PathLike)):
                command = [os.fsdecode(args)]
                if kwargs.get("shell"):
                    try:
                        command = shlex.split(os.fsdecode(args))
                    except ValueError:
                        command = []  # Let the shell report its own syntax error.
            native = any(Path(str(arg)).name in {"FreeCAD", "FreeCADCmd"} for arg in command)
            self.coin_stdout = OutputObserver(marker) if native else None
            self.coin_stderr = OutputObserver(marker) if native else None
            super().__init__(args, *positional, **kwargs)
            if native:
                if self.stdout is not None:
                    self.stdout = ObservedPipe(self.stdout, self.coin_stdout)
                if self.stderr is not None:
                    self.stderr = ObservedPipe(self.stderr, self.coin_stderr)

        def communicate(self, *args, **kwargs):
            output, error = super().communicate(*args, **kwargs)
            if self.coin_stdout is not None:
                # communicate may have used our read() fast path already.
                # Check the whole result without joining it to that tail.
                OutputObserver(self.coin_stdout.marker).observe(output, final=True)
                OutputObserver(self.coin_stderr.marker).observe(error, final=True)
            return output, error

    subprocess.Popen = ObservedPopen
