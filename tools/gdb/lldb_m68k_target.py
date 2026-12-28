"""tools/gdb/lldb_m68k_target.py -- LLDB register layout for the Virtual
Jaguar GDB stub's 68000 (issue #1326).

LLDB has no m68k support at all: no triple, no ABI, no disassembler. It
rejects the stub's m68k target description (<architecture>m68k</...>) and
then has no registers, which is why a bare `gdb-remote` gives you memory
reads only. This file supplies the register layout by hand, so LLDB can
read and write registers, single-step, set breakpoints and interrupt:

    (lldb) settings set plugin.process.gdb-remote.target-definition-file tools/gdb/lldb_m68k_target.py
    (lldb) settings set stop-disassembly-display never
    (lldb) gdb-remote 127.0.0.1:2345

The layout is the stub's 'g' packet, one 32-bit big-endian register each,
in this order: d0-d7, a0-a7, sr, pc -- the same numbering 'p'/'P' use
(src/debug/gdbstub.h, GDB_68K_REG_*).

LLDB still needs SOME architecture to hold a big-endian 32-bit process, so
this declares powerpc. That is a container, not a claim: anything that
decodes instructions (`disassemble`, the source/disassembly shown at a
stop, `thread step-over` / `step-in` / `finish`) is PowerPC nonsense on
68K code. Use `thread step-inst` (`si`), `breakpoint set -a`,
`register read/write`, `memory read/write` and `process interrupt`, and
use gdb (built with m68k) when you need 68K disassembly.
"""

import lldb


def _reg(name, generic=None, alt=None, fmt=lldb.eFormatHex):
    r = {
        "name": name,
        "set": 0,
        "bitsize": 32,
        "encoding": lldb.eEncodingUint,
        "format": fmt,
    }
    if generic:
        r["generic"] = generic
    if alt:
        r["alt-name"] = alt
    return r


def get_target_definition():
    regs = [_reg("d%d" % i) for i in range(8)]
    for i in range(8):
        if i == 6:
            regs.append(_reg("a6", generic="fp", alt="fp"))
        elif i == 7:
            regs.append(_reg("a7", generic="sp", alt="sp"))
        else:
            regs.append(_reg("a%d" % i))
    regs.append(_reg("sr", generic="flags", alt="ps"))
    regs.append(_reg("pc", generic="pc"))
    for i, r in enumerate(regs):
        r["offset"] = i * 4
    return {
        "sets": ["68000"],
        "registers": regs,
        "host-info": {
            "triple": "powerpc-unknown-unknown",
            "endian": lldb.eByteOrderBig,
            "ptrsize": 4,
        },
        "breakpoint-pc-offset": 0,
    }


def get_dynamic_setting(target, setting_name):
    if setting_name == "gdb-server-target-definition":
        return get_target_definition()
    return None
