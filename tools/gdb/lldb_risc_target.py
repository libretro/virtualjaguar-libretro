"""tools/gdb/lldb_risc_target.py -- LLDB register layout for the Virtual
Jaguar GDB stub's GPU or DSP (issue #1326).

The stub debugs one processor per connection: the 68000 unless you have
run `monitor target gpu` (or `dsp`) -- see docs/gdb-stub-guide.md. The
choice survives a detach, so the LLDB sequence is: connect, select,
detach, point LLDB at this file, connect again:

    (lldb) process plugin packet monitor target gpu
    (lldb) process detach
    (lldb) settings set plugin.process.gdb-remote.target-definition-file tools/gdb/lldb_risc_target.py
    (lldb) gdb-remote 127.0.0.1:2345

The layout is the stub's org.atari.jaguar.gpu/dsp description: r0-r31 of
the bank the processor is using now, then pc, then flags (32 bits each,
big-endian; register numbers 0-31, 32, 33, fixed). r31 is marked as the
stack pointer because Jaguar RISC code uses it that way by convention.

As with lldb_m68k_target.py, the declared powerpc triple is only a
big-endian 32-bit container: disassembly and source-level stepping are
meaningless. Use `si`, `breakpoint set -a`, `register read/write` and
`process plugin packet monitor disasm gpu <addr> [n]` for the RISC's own
disassembly.
"""

import lldb


def get_target_definition():
    regs = []
    for i in range(32):
        r = {
            "name": "r%d" % i,
            "set": 0,
            "bitsize": 32,
            "encoding": lldb.eEncodingUint,
            "format": lldb.eFormatHex,
        }
        if i == 31:
            r["generic"] = "sp"
            r["alt-name"] = "sp"
        regs.append(r)
    regs.append({"name": "pc", "set": 0, "bitsize": 32,
                 "encoding": lldb.eEncodingUint, "format": lldb.eFormatHex,
                 "generic": "pc"})
    regs.append({"name": "flags", "set": 0, "bitsize": 32,
                 "encoding": lldb.eEncodingUint, "format": lldb.eFormatHex,
                 "generic": "flags"})
    for i, r in enumerate(regs):
        r["offset"] = i * 4
    return {
        "sets": ["Jaguar RISC"],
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
