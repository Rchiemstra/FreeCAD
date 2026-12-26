#!/usr/bin/env python3
"""Cross-process proof of the save-lock file lifecycle.

``DocumentFileLock`` pairs a process-local ``std::timed_mutex`` with
``Base::FileLock``, which takes a kernel lock on the zero-byte sibling
``<document>.FCStd.FreeCAD-save.lock``. On POSIX the owner removes that file on
release while still holding the lock; Windows keeps it. Only the kernel half
crosses process boundaries, and POSIX record locks are per-process by
definition, so nothing about the cross-process contract is observable from a
single process. This driver therefore runs real child processes
(``save_lock_probe``) and arbitrates them over an explicit line protocol: every
state transition is *acknowledged* before the next step begins. No step is
sequenced by sleeping.

Proved here:

* A holds the lock and B, in a different process, cannot take it;
* A and B never report simultaneous ownership;
* B acquires only after A has acknowledged its release;
* a normal release on POSIX removes the lock pathname;
* a third process C later coordinates through the same pathname;
* a process that dies while holding the lock still releases the kernel lock,
  so nothing blocks the next process even if the abandoned lock leaves the
  pathname behind;
* a process waiting on the old file when the owner removes it ends up holding
  the lock on the file now at the path, not on the removed inode.

Usage: save_lock_anchor_gate.py <save_lock_probe> [work-directory]
"""

import ctypes
import os
import queue
import select
import struct
import subprocess
import sys
import threading

# Only a deadlock guard. Non-blocking acquires answer immediately and the
# probe's blocking wait bounds itself, so a healthy step answers well inside
# this limit; it exists so a defect surfaces as a failure instead of a hung
# gate.
REPLY_TIMEOUT_SECONDS = 60

# Windows keeps the lock file; POSIX unlinks it on release while still locked.
KEEPS_LOCK_FILE = os.name == "nt"

failures = []
checks = 0


def check(condition, description, detail=""):
    global checks
    checks += 1
    if condition:
        print("  ok   - %s" % description)
    else:
        print("  FAIL - %s %s" % (description, detail))
        failures.append(description)


class Probe:
    """One helper process, driven by acknowledged commands."""

    def __init__(self, name, executable, destination):
        self.name = name
        self._process = subprocess.Popen(
            [executable, destination],
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
            bufsize=1,
        )
        self._lines = queue.Queue()
        self._reader = threading.Thread(target=self._pump, daemon=True)
        self._reader.start()

    def _pump(self):
        for line in self._process.stdout:
            self._lines.put(line.rstrip("\r\n"))
        self._lines.put(None)

    def readline(self):
        try:
            line = self._lines.get(timeout=REPLY_TIMEOUT_SECONDS)
        except queue.Empty:
            raise AssertionError("%s: no reply within %ds" % (self.name, REPLY_TIMEOUT_SECONDS))
        if line is None:
            raise AssertionError("%s: process closed its output unexpectedly" % self.name)
        return line

    def send(self, text):
        self._process.stdin.write(text + "\n")
        self._process.stdin.flush()
        print("    %s: %s -> (sent)" % (self.name, text))

    def command(self, text):
        self._process.stdin.write(text + "\n")
        self._process.stdin.flush()
        reply = self.readline()
        print("    %s: %s -> %s" % (self.name, text, reply))
        return reply

    def wait_ready(self):
        line = self.readline()
        if line != "READY":
            raise AssertionError("%s: expected READY, got %r" % (self.name, line))
        print("    %s: READY" % self.name)

    def wait_exit(self, expected=None):
        code = self._process.wait(timeout=REPLY_TIMEOUT_SECONDS)
        if expected is not None and code != expected:
            raise AssertionError("%s: exit %r, expected %r" % (self.name, code, expected))
        return code

    def terminate(self):
        if self._process.poll() is None:
            self._process.kill()
            self._process.wait(timeout=REPLY_TIMEOUT_SECONDS)


def owners(*probes):
    """Ask every live probe whether it owns the lock, right now."""
    return [probe.name for probe in probes if probe.command("HELD") == "HELD yes"]


def anchor_state(lock_path):
    if not os.path.exists(lock_path):
        return "absent"
    return "present size=%d" % os.path.getsize(lock_path)


def wait_for_open(path, trigger):
    """Run trigger, then wait until another process opens path.

    The open is delivered as a Linux inotify event, so ordering is decided by
    the event itself rather than by sleeping or polling. The timeout is only
    the failure bound.
    """
    if not sys.platform.startswith("linux"):
        raise AssertionError("waiting on a lock-file open event requires Linux inotify")

    IN_OPEN = 0x00000020
    IN_NONBLOCK = 0o4000
    IN_CLOEXEC = 0o2000000

    libc = ctypes.CDLL(None, use_errno=True)
    libc.inotify_init1.argtypes = [ctypes.c_int]
    libc.inotify_init1.restype = ctypes.c_int
    libc.inotify_add_watch.argtypes = [ctypes.c_int, ctypes.c_char_p, ctypes.c_uint32]
    libc.inotify_add_watch.restype = ctypes.c_int

    fd = libc.inotify_init1(IN_NONBLOCK | IN_CLOEXEC)
    if fd < 0:
        error = ctypes.get_errno()
        raise OSError(error, os.strerror(error))
    try:
        watch = libc.inotify_add_watch(fd, os.fsencode(path), IN_OPEN)
        if watch < 0:
            error = ctypes.get_errno()
            raise OSError(error, os.strerror(error))

        trigger()

        ready, _, _ = select.select([fd], [], [], REPLY_TIMEOUT_SECONDS)
        if not ready:
            raise AssertionError("no lock-file open event within %ds" % REPLY_TIMEOUT_SECONDS)
        data = os.read(fd, 4096)
        if len(data) < 16:
            raise AssertionError("short inotify event: %r" % (data,))
        mask = struct.unpack_from("iIII", data, 0)[1]
        if not mask & IN_OPEN:
            raise AssertionError("expected IN_OPEN, got mask 0x%x" % mask)
    finally:
        os.close(fd)


def check_release(lock_path, subject):
    if KEEPS_LOCK_FILE:
        check(os.path.exists(lock_path), "%s leaves the lock file retained on Windows" % subject)
    else:
        check(not os.path.exists(lock_path), "%s removes the lock pathname" % subject)


def run(executable, workdir):
    # --- 1. destination and the common lock pathname -------------------------
    os.makedirs(workdir, exist_ok=True)
    destination = os.path.join(workdir, "anchor.FCStd")
    with open(destination, "wb") as handle:
        handle.write(b"canonical document bytes")

    # lockPathFor() appends the suffix to the destination's filename in the
    # destination's own directory, so this is exactly the production pathname.
    lock_path = destination + ".FreeCAD-save.lock"

    print("cross-process save-lock gate")
    print("  probe      : %s" % executable)
    print("  destination: %s" % destination)
    print("  lock path  : %s" % lock_path)
    print("  lock file  : %s (before any lock)" % anchor_state(lock_path))
    print("")

    probes = []
    try:
        # --- 2. A acquires and signals LOCKED ------------------------------
        a = Probe("A", executable, destination)
        probes.append(a)
        a.wait_ready()
        check(a.command("LOCK") == "LOCKED", "A acquires the lock")
        check(os.path.exists(lock_path), "the lock pathname exists once A holds the lock")
        check(os.path.getsize(lock_path) == 0, "the lock file is zero bytes while held",
              "size=%d" % os.path.getsize(lock_path))

        # --- 3/4. B starts and is refused while A holds --------------------
        b = Probe("B", executable, destination)
        probes.append(b)
        b.wait_ready()
        check(b.command("LOCK") == "BLOCKED", "B cannot acquire while A holds the lock")

        # Exclusivity is sampled at every ownership transition rather than
        # asserted once, so a defect that lets both sides in is caught wherever
        # it appears rather than only in the one window we guessed.
        held_by = owners(a, b)
        check(held_by == ["A"], "with A holding, exactly A owns the lock", "owners=%r" % held_by)

        # --- 5/6. A releases and acknowledges ------------------------------
        check(a.command("RELEASE") == "RELEASED", "A releases the lock")
        check_release(lock_path, "A's normal release")
        held_by = owners(a, b)
        check(held_by == [], "after A released, nobody owns the lock", "owners=%r" % held_by)

        # --- 7. B retries and now acquires ---------------------------------
        check(b.command("LOCK") == "LOCKED", "B acquires the lock after A released it")
        check(os.path.exists(lock_path), "the lock pathname exists again once B holds the lock")
        held_by = owners(a, b)
        check(held_by == ["B"], "with B holding, exactly B owns the lock", "owners=%r" % held_by)

        check(a.command("LOCK") == "BLOCKED", "A is now refused while B holds the lock")
        held_by = owners(a, b)
        check(held_by == ["B"], "A's refused retry did not create a second owner",
              "owners=%r" % held_by)

        # --- 8. B releases and exits, then C starts ------------------------
        check(b.command("RELEASE") == "RELEASED", "B releases the lock")
        check_release(lock_path, "B's normal release")
        check(b.command("EXIT") == "BYE", "B exits cleanly")
        b.wait_exit(expected=0)
        check(a.command("EXIT") == "BYE", "A exits cleanly")
        a.wait_exit(expected=0)

        check_release(lock_path, "normal exit of both processes")

        # --- 9. C coordinates through the same pathname --------------------
        c = Probe("C", executable, destination)
        probes.append(c)
        c.wait_ready()
        check(c.command("LOCK") == "LOCKED",
              "C acquires through the same lock pathname")

        # --- crash release --------------------------------------------------
        # C dies while still holding the lock. Nothing unwinds, so only the
        # kernel can release it, and the unlink in unlock() never runs.
        check(c.command("ABANDON") == "ABANDONING", "C abandons the lock without unwinding")
        check(c.wait_exit() == 9, "C died while still holding the lock")

        check(os.path.exists(lock_path), "an abandoned lock leaves its zero-byte pathname behind")
        check(os.path.getsize(lock_path) == 0, "the abandoned lock file is zero bytes",
              "size=%d" % os.path.getsize(lock_path))

        d = Probe("D", executable, destination)
        probes.append(d)
        d.wait_ready()
        check(d.command("LOCK") == "LOCKED",
              "D acquires after C died holding it: process death releases the kernel lock")
        check(d.command("EXIT") == "BYE", "D exits cleanly")
        d.wait_exit(expected=0)
        check_release(lock_path, "D's normal exit")

        # --- the pathname is reusable and not ownership --------------------
        e = Probe("E", executable, destination)
        probes.append(e)
        e.wait_ready()
        check(e.command("LOCK") == "LOCKED",
              "a fresh process can use the same lock pathname after normal exits")
        check(e.command("EXIT") == "BYE", "E exits cleanly")
        e.wait_exit(expected=0)
        check_release(lock_path, "E's normal exit")

        # --- waiting on the removed file lands on the path's current file ---
        f = Probe("F", executable, destination)
        probes.append(f)
        f.wait_ready()
        check(f.command("LOCK") == "LOCKED", "F acquires the lock before the waiter starts")
        check(os.path.exists(lock_path), "the lock pathname exists while F holds it")

        g = Probe("G", executable, destination)
        probes.append(g)
        g.wait_ready()
        if not KEEPS_LOCK_FILE:
            wait_for_open(lock_path, lambda: g.send("LOCKWAIT"))
        else:
            g.send("LOCKWAIT")

        check(f.command("RELEASE") == "RELEASED",
              "F releases the old lock file while G is already waiting on it")
        check_release(lock_path, "F's release of the old lock file")

        reply = g.readline()
        print("    G: LOCKWAIT -> %s" % reply)
        check(reply == "LOCKED",
              "G acquires the lock after F removed the old file")
        check(os.path.exists(lock_path),
              "G holds a lock file that is present at the lock path")
        if os.path.exists(lock_path):
            check(os.path.getsize(lock_path) == 0, "G's lock file is zero bytes",
                  "size=%d" % os.path.getsize(lock_path))

        h = Probe("H", executable, destination)
        probes.append(h)
        h.wait_ready()
        check(h.command("LOCK") == "BLOCKED",
              "H is refused: G holds the file at the path, not the removed inode")
        held_by = owners(f, g, h)
        check(held_by == ["G"], "with G holding, exactly G owns the lock",
              "owners=%r" % held_by)

        check(g.command("RELEASE") == "RELEASED", "G releases the lock")
        check_release(lock_path, "G's normal release")
        for probe in (h, g, f):
            check(probe.command("EXIT") == "BYE", "%s exits cleanly" % probe.name)
            probe.wait_exit(expected=0)

    finally:
        for probe in probes:
            probe.terminate()

    print("")
    print("  final lock file: %s" % anchor_state(lock_path))
    print("  directory      : %s" % sorted(os.listdir(workdir)))


def main():
    if len(sys.argv) < 2:
        print("usage: save_lock_anchor_gate.py <save_lock_probe> [work-directory]")
        return 2

    executable = os.path.abspath(sys.argv[1])
    if not os.path.isfile(executable):
        print("FAIL - probe executable not found: %s" % executable)
        return 2

    workdir = sys.argv[2] if len(sys.argv) > 2 else os.path.join(os.getcwd(), "lock-anchor-gate")

    try:
        run(executable, workdir)
    except AssertionError as error:
        print("  FAIL - %s" % error)
        failures.append(str(error))
    except Exception as error:  # noqa: BLE001 - the verdict line must always print
        print("  FAIL - unexpected driver failure: %r" % (error,))
        failures.append(repr(error))

    print("")
    if failures:
        print("LOCK_ANCHOR_GATE_RESULT: FAILED (%d of %d) %s"
              % (len(failures), checks, "; ".join(failures)))
        return 1
    print("LOCK_ANCHOR_GATE_RESULT: PASSED (%d checks)" % checks)
    return 0


if __name__ == "__main__":
    sys.exit(main())
