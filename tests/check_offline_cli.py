#!/usr/bin/env python3
"""FR-MODE-01/К2. Контрольный backtest с запрещёнными вызовами сетевых сокетов."""

import ctypes
import errno
import gzip
import json
import os
from pathlib import Path
import platform
import shutil
import subprocess
import sys
import tempfile


PR_SET_NO_NEW_PRIVS = 38
PR_SET_SECCOMP = 22
SECCOMP_MODE_FILTER = 2
BPF_LOAD_WORD = 0x20
BPF_EQUAL = 0x15
BPF_BIT_SET = 0x45
BPF_RETURN = 0x06
ALLOW = 0x7FFF0000
DENY = 0x00050000 | errno.EPERM
KILL = 0x80000000

# Linux UAPI: socket…getsockopt, accept4, recvmmsg, sendmmsg и io_uring_setup.
NETWORK_SYSCALLS = {
    "x86_64": (0xC000003E, (*range(41, 56), 288, 299, 307, 425)),
    "aarch64": (0xC00000B7, (*range(198, 213), 242, 243, 269, 425)),
}


class Instruction(ctypes.Structure):
    _fields_ = [("code", ctypes.c_ushort), ("yes", ctypes.c_ubyte), ("no", ctypes.c_ubyte),
                ("value", ctypes.c_uint)]


class Program(ctypes.Structure):
    _fields_ = [("length", ctypes.c_ushort), ("instructions", ctypes.POINTER(Instruction))]


def make_filter(architecture):
    audit_arch, syscalls = NETWORK_SYSCALLS[architecture]
    # seccomp_data.arch находится по смещению 4, seccomp_data.nr по смещению 0.
    instructions = [(BPF_LOAD_WORD, 0, 0, 4), (BPF_EQUAL, 1, 0, audit_arch),
                    (BPF_RETURN, 0, 0, KILL), (BPF_LOAD_WORD, 0, 0, 0)]
    if architecture == "x86_64":
        # x32 использует тот же AUDIT_ARCH, с отдельным битом в номере вызова.
        instructions += [(BPF_BIT_SET, 0, 1, 0x40000000), (BPF_RETURN, 0, 0, DENY)]
    for call in syscalls:
        instructions += [(BPF_EQUAL, 0, 1, call), (BPF_RETURN, 0, 0, DENY)]
    return [*instructions, (BPF_RETURN, 0, 0, ALLOW)]


def deny_network():
    if sys.platform != "linux":
        raise RuntimeError("Проверка офлайн-режима требует Linux")
    program = make_filter(platform.machine())
    instructions = (Instruction * len(program))(*(Instruction(*parts) for parts in program))
    filter_program = Program(len(program), instructions)
    libc = ctypes.CDLL(None, use_errno=True)
    libc.prctl.argtypes = [ctypes.c_int, *([ctypes.c_ulong] * 4)]
    libc.prctl.restype = ctypes.c_int

    for action, value, pointer in ((PR_SET_NO_NEW_PRIVS, 1, 0),
                                   (PR_SET_SECCOMP, SECCOMP_MODE_FILTER,
                                    ctypes.addressof(filter_program))):
        if libc.prctl(action, value, pointer, 0, 0) != 0:
            error = ctypes.get_errno()
            raise OSError(error, f"Не установлен фильтр seccomp: {os.strerror(error)}")


def check_offline(binary, examples, directory):
    probe = """import errno, socket
for family in (socket.AF_INET, socket.AF_INET6, socket.AF_UNIX):
    try:
        socket.socket(family, socket.SOCK_STREAM)
    except OSError as error:
        assert error.errno == errno.EPERM, error
    else:
        raise SystemExit("Запрет сетевых сокетов не действует")
"""
    subprocess.run([sys.executable, "-B", "-c", probe], cwd=directory, preexec_fn=deny_network,
                   check=True, capture_output=True, timeout=10)
    for name in ("control.conf", "control-v1.manifest", "control-v1.sqlite"):
        shutil.copyfile(examples / name, directory / name)
    run = subprocess.run([binary, "--config", "control.conf"], cwd=directory,
                         preexec_fn=deny_network, capture_output=True, check=True, timeout=20,
                         encoding="utf-8")
    with gzip.open(directory / "decisions.jsonl.gz", "rt", encoding="utf-8") as journal:
        header, *events = map(json.loads, journal)
    assert header["settings"]["mode"] == "backtest"
    assert [event["block"]["number"] for event in events] == list(range(100, 110))
    report = json.loads(run.stdout.splitlines()[-1])
    assert report["rebalances"] == 1 and report["liquidations"] == 0


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as path:
        check_offline(Path(sys.argv[1]).resolve(), Path(sys.argv[2]).resolve(), Path(path))
