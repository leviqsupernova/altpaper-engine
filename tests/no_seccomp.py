#!/usr/bin/env python3
"""Runs $ANISPAPER_REAL_BINARY with these arguments in a process that may not
add seccomp filters, so the web child's network cutoff cannot be applied."""

import ctypes
import os
import struct
import sys

PR_SET_NO_NEW_PRIVS, PR_SET_SECCOMP, SECCOMP_MODE_FILTER = 38, 22, 2
NR_SECCOMP = {"x86_64": 317, "aarch64": 277}[os.uname().machine]
ALLOW, ERRNO_EPERM = 0x7FFF0000, 0x00050000 | 1


def statement(code, k, jt=0, jf=0):
    return struct.pack("HBBI", code, jt, jf, k)


# seccomp(2) fails with EPERM; prctl(PR_SET_SECCOMP) too; everything else runs.
program = b"".join((
    statement(0x20, 0),                       # A = nr
    statement(0x15, NR_SECCOMP, 0, 1),        # nr == seccomp ?
    statement(0x06, ERRNO_EPERM),
    statement(0x15, 157, 0, 3),               # nr == prctl (x86_64) ?
    statement(0x20, 16),                      # A = args[0]
    statement(0x15, PR_SET_SECCOMP, 0, 1),
    statement(0x06, ERRNO_EPERM),
    statement(0x06, ALLOW),
))
if os.uname().machine != "x86_64":
    sys.exit("no_seccomp: x86_64 only")
buffer = ctypes.create_string_buffer(program)
fprog = struct.pack("HxxxxxxP", len(program) // 8, ctypes.addressof(buffer))
libc = ctypes.CDLL(None, use_errno=True)
fprog_buffer = ctypes.create_string_buffer(fprog)
if libc.prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0 or \
        libc.prctl(PR_SET_SECCOMP, SECCOMP_MODE_FILTER, fprog_buffer, 0, 0) != 0:
    sys.exit(f"no_seccomp: {os.strerror(ctypes.get_errno())}")
binary = os.environ["ANISPAPER_REAL_BINARY"]
os.execv(binary, [binary, *sys.argv[1:]])
