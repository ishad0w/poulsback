# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT

"""A disposable QEMU guest reached over SSH, for the package path tests.

The guest boots from a new qcow2 overlay on a prepared disk that has a root SSH
login for the key next to it. Outbound network is the user's distro mirrors.
"""

import shlex
import socket
import subprocess
import time


# The emulated processor: an Atom's for i686, and for x86_64, which QEMU has no Atom for, one with the
# instructions that the packages ask for.
MACHINES = {
    "i686": ("qemu-system-i386", "n270", "n270,ss=off"),
    "x86_64": ("qemu-system-x86_64", "qemu64,+ssse3,+movbe", "qemu64,+ssse3,+movbe"),
}


def machine(arch, kvm):
    """The QEMU program of ARCH with its accelerator and processor."""
    program, emulated, virtual = MACHINES[arch]
    return [program, "-accel", "kvm" if kvm else "tcg", "-cpu", virtual if kvm else emulated]


class Guest:
    def __init__(self, workdir, base, key, *, arch="i686", kvm=False, memory=2048, scratch_gib=0):
        self.workdir = workdir
        self.key = key
        self.overlay = workdir / "guest.qcow2"
        self.serial = workdir / "serial.log"
        backing = subprocess.check_output(["qemu-img", "info", "--output=json", base], text=True)
        form = "qcow2" if '"format": "qcow2"' in backing else "raw"
        subprocess.run(
            ["qemu-img", "create", "-q", "-f", "qcow2", "-F", form, "-b", base, self.overlay],
            check=True,
        )
        with socket.socket() as reservation:
            reservation.bind(("127.0.0.1", 0))
            self.port = reservation.getsockname()[1]
        self.command = [
            *machine(arch, kvm),
            "-m",
            str(memory),
            "-smp",
            "2",
            "-display",
            "none",
            "-monitor",
            "none",
            "-serial",
            f"file:{self.serial}",
            "-drive",
            f"file={self.overlay},format=qcow2,if=ide",
            "-netdev",
            f"user,id=net,hostfwd=tcp:127.0.0.1:{self.port}-:22",
            "-device",
            "e1000,netdev=net",
        ]
        if scratch_gib:
            # An empty second disk (the guest's /dev/sdb) for work that outgrows the image.
            scratch = workdir / "scratch.qcow2"
            subprocess.run(
                ["qemu-img", "create", "-q", "-f", "qcow2", scratch, f"{scratch_gib}G"], check=True
            )
            self.command += ["-drive", f"file={scratch},format=qcow2,if=ide"]
        self.ssh = [
            "ssh",
            "-i",
            str(key),
            "-q",
            "-o",
            "BatchMode=yes",
            "-o",
            "IdentitiesOnly=yes",
            "-o",
            "ConnectTimeout=3",
            "-o",
            "StrictHostKeyChecking=accept-new",
            "-o",
            f"UserKnownHostsFile={workdir / 'known_hosts'}",
            "-p",
            str(self.port),
            "root@127.0.0.1",
        ]
        self.vm = None
        self.boot_id = None

    def __enter__(self):
        self.vm = subprocess.Popen(self.command)
        return self

    def __exit__(self, *_):
        self.vm.terminate()
        self.vm.wait()

    def run(self, script, *, data=None, timeout=600, check=True):
        """Run a shell script as root; return stdout. Raise with the output on failure."""
        result = subprocess.run(
            [*self.ssh, script], input=data, capture_output=True, timeout=timeout
        )
        output = result.stdout.decode(errors="replace")
        if check and result.returncode:
            raise RuntimeError(
                f"guest command failed ({result.returncode}): {script}\n"
                + output
                + result.stderr.decode(errors="replace")
            )
        return output.strip()

    def wait_boot(self, expected=None, timeout=300):
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline and self.vm.poll() is None:
            try:
                rows = self.run(
                    "uname -r; cat /proc/sys/kernel/random/boot_id", timeout=8
                ).splitlines()
            except (RuntimeError, subprocess.TimeoutExpired):
                time.sleep(2)
                continue
            if len(rows) == 2 and rows[1] != self.boot_id:
                if expected and rows[0] != expected:
                    raise ValueError(f"Expected kernel {expected}, booted {rows[0]}")
                self.boot_id = rows[1]
                print(f"PASS boot {rows[0]}", flush=True)
                return rows[0]
            time.sleep(2)
        raise RuntimeError(f"Guest did not boot {expected or 'a new kernel'}; see {self.serial}")

    def reboot(self, expected=None, entry=None):
        """Reboot; with an entry, boot it once (grub-reboot exists only in test guests)."""
        if entry:
            self.run(f"grub-reboot {shlex.quote(entry)} && sync")
        self.run("(sleep 1; reboot) >/dev/null 2>&1 &", check=False)
        return self.wait_boot(expected)

    def put_tree(self, source, destination):
        with subprocess.Popen(
            ["tar", "-C", str(source), "-cf", "-", "."], stdout=subprocess.PIPE
        ) as tar:
            subprocess.run(
                [
                    *self.ssh,
                    # Root-owned and world-readable, as a package feed is (apt reads as _apt).
                    f"rm -rf {destination} && mkdir -p {destination} && "
                    f"tar --no-same-owner -xf - -C {destination} && chmod -R a+rX {destination}",
                ],
                stdin=tar.stdout,
                check=True,
                timeout=600,
            )
            tar.stdout.close()
            if tar.wait():
                raise RuntimeError(f"Could not copy {source} into the guest")
