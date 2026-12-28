#!/usr/bin/env python3
"""The sceNpAuthGetIdTokenV3 stub (server/src/x86stub.h) run in Unicorn on an execute-only code page.

A player on 13.40 with 1.700 (11-06) hit two crashes in the old stub: it read the JWT from the code cave
(SYSTEM_XO_VIOLATION) and wrote it through [rsi+0x10]/[rsi+0x18] onto the caller's stack (canary).
Checks: the JWT goes into the third argument's buffer (rdx), eax 0, stack balanced, nothing read from
code; a non-pointer rdx gets nothing written.

usage: python3 tests/id_token_stub.py   (needs unicorn: pip install unicorn)
"""
import os, subprocess, sys, tempfile
from unicorn import Uc, UC_ARCH_X86, UC_MODE_64, UC_PROT_EXEC
from unicorn.x86_const import UC_X86_REG_RSP, UC_X86_REG_RDX, UC_X86_REG_RSI, UC_X86_REG_RDI, UC_X86_REG_RAX

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
work = tempfile.mkdtemp()
exe = os.path.join(work, "emit")
subprocess.run(["cc", "-O1", "-std=gnu11", "-I", os.path.join(ROOT, "server", "src"), "-o", exe,
                os.path.join(ROOT, "tests", "stub", "emit_id_token.c")], check=True)
r = subprocess.run([exe], capture_output=True, check=True)
code, jwt = r.stdout, r.stderr + b"\0"
CODE, STACK, BUF = 0x400000, 0x7f0000000, 0x200000000


def run(rdx):
    mu = Uc(UC_ARCH_X86, UC_MODE_64)
    mu.mem_map(CODE, 0x10000, UC_PROT_EXEC)  # execute-only, like the game's code pages
    mu.mem_write(CODE, code + b"\xf4")
    mu.mem_map(STACK - 0x10000, 0x20000)
    mu.mem_map(BUF, 0x2000)
    mu.mem_write(BUF, b"\xaa" * 0x2000)
    mu.mem_write(STACK, (CODE + len(code)).to_bytes(8, "little"))
    mu.reg_write(UC_X86_REG_RSP, STACK)
    mu.reg_write(UC_X86_REG_RDX, rdx)
    mu.reg_write(UC_X86_REG_RSI, 0xDEAD0000)
    mu.reg_write(UC_X86_REG_RDI, 7)
    mu.emu_start(CODE, CODE + len(code), count=2000)
    return mu


fails = 0
m = run(BUF)
ok = bytes(m.mem_read(BUF, len(jwt))) == jwt and m.reg_read(UC_X86_REG_RAX) == 0 and m.reg_read(UC_X86_REG_RSP) == STACK + 8
print(("ok   " if ok else "FAIL ") + f"JWT ({len(jwt) - 1} bytes) in the rdx buffer, eax 0, stack balanced, no read from code")
fails += not ok
m = run(0x1000)
ok = bytes(m.mem_read(BUF, 16)) == b"\xaa" * 16 and m.reg_read(UC_X86_REG_RAX) == 0
print(("ok   " if ok else "FAIL ") + "no buffer: nothing written, eax 0")
fails += not ok
sys.exit(1 if fails else 0)
