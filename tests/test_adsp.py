"""The ADSP-2115 core (runtime/hw/adsp2115.c), driven through tests/harness/adsp_driver.c.

Every expected value here is a plain Python restatement of the ADSP-2115 rule read from the
adapted MAME source (2100ops.hxx / adsp2100.cpp), computed in the test -- never by calling the
C. The focused tests restate one datapath unit each; the decode-table test runs a hand-assembled
program through an independent Python model of the decode and asserts the C matches it; the
determinism test hashes the program's end state across two runs and the UBSan build, and asserts
no float appears in the two integer-only source files.
"""
import hashlib
import os
import re
import shutil
import subprocess
import tempfile
import unittest

from tests import charness

REPO = charness.REPO
HW = os.path.join(REPO, "runtime", "hw")
CORE_C = os.path.join(HW, "adsp2115.c")
OPS_H = os.path.join(HW, "adsp2115_ops.h")
CORE_H = os.path.join(HW, "adsp2115.h")
DRIVER = os.path.join(REPO, "tests", "harness", "adsp_driver.c")
CACHE = os.path.join(tempfile.gettempdir(), "carnevil-adsp-driver")


# --- the register selectors, matching the ADSP_* enum in adsp2115.h -------------------------
R = {}
for _i, _n in enumerate(["AX0", "AX1", "AY0", "AY1", "AR", "AF", "MX0", "MX1", "MY0", "MY1",
                         "MR0", "MR1", "MR2", "MF", "SI", "SE", "SB", "SR0", "SR1"]):
    R[_n] = _i
for _k in range(8):
    R["I%d" % _k] = 19 + _k
    R["L%d" % _k] = 27 + _k
    R["M%d" % _k] = 35 + _k
for _i, _n in enumerate(["PX", "CNTR", "ASTAT", "SSTAT", "MSTAT", "PC",
                         "PCSP", "CNTRSP", "STATSP", "LOOPSP"], start=43):
    R[_n] = _i

ZFLAG, NFLAG, VFLAG, CFLAG = 0x01, 0x02, 0x04, 0x08
SFLAG, MVFLAG, QFLAG, SSFLAG = 0x10, 0x40, 0x20, 0x80
MSTAT_INTEGER = 0x10
INTERNAL_DM_BASE = 0x3800


# --- the build (adsp2115.c + the driver; a sanitized and an unsanitized variant) -------------
def build_adsp_driver(sanitize):
    cc = charness._cc()
    flags = list(charness.CFLAGS + charness.RUNTIME_WARNINGS)
    if sanitize:
        flags += list(charness.SANITIZE)
    h = hashlib.sha256()
    st = os.stat(os.path.realpath(cc))
    h.update(f"{os.path.realpath(cc)}\0{st.st_size}\0{st.st_mtime_ns}\0".encode())
    h.update(("\0".join(flags) + ("\0san" if sanitize else "")).encode())
    for path in (CORE_C, OPS_H, CORE_H, DRIVER):
        with open(path, "rb") as f:
            h.update(path.encode() + b"\0" + hashlib.sha256(f.read()).digest())
    out = os.path.join(CACHE, h.hexdigest()[:32])
    exe = os.path.join(out, "adsp_driver")
    if os.path.exists(exe):
        return exe
    os.makedirs(CACHE, exist_ok=True)
    tmp = tempfile.mkdtemp(dir=CACHE, prefix="build-")
    try:
        charness._cc_run([cc, *flags, "-I", HW, "-I", os.path.dirname(DRIVER),
                          CORE_C, DRIVER, "-o", os.path.join(tmp, "adsp_driver")])
        try:
            os.rename(tmp, out)
        except OSError:
            if not os.path.exists(exe):
                raise
    finally:
        if os.path.isdir(tmp):
            shutil.rmtree(tmp)
    return exe


def drive(commands, sanitize=False):
    """Run the driver on `commands` (strings); return its stdout lines."""
    exe = build_adsp_driver(sanitize)
    res = subprocess.run([exe], input="\n".join(commands) + "\n", capture_output=True,
                         text=True, timeout=120)
    if res.returncode != 0:
        raise AssertionError(f"driver exited {res.returncode}: {res.stderr}")
    return res.stdout.splitlines()


# --- opcode assembly, by the field positions in adsp2100.cpp's decode switch -----------------
def op_alu_ar(aluf, x, y, cond=0xf):   return (0x11 << 17) | (aluf << 13) | (y << 11) | (x << 8) | cond
def op_mac_mr(macf, x, y, cond=0xf):   return (0x10 << 17) | (macf << 13) | (y << 11) | (x << 8) | cond
def op_mac_mr_move(macf, x, y, dst, src): return (0x14 << 17) | (macf << 13) | (y << 11) | (x << 8) | (dst << 4) | src
def op_shift_imm(shf, x, sc):          return (0x0f << 16) | (shf << 11) | (x << 8) | (sc & 0xff)
def op_shift_reg(shf, x, cond=0xf):    return (0x0e << 16) | (shf << 11) | (x << 8) | cond
def op_jump(addr, cond=0xf):           return (0x18 << 16) | ((addr & 0x3fff) << 4) | cond
def op_call(addr, cond=0xf):           return (0x1c << 16) | ((addr & 0x3fff) << 4) | cond
def op_do_until(end, cond):            return (0x14 << 16) | ((end & 0x3fff) << 4) | cond
def op_ret(cond=0xf):                  return (0x0a << 16) | cond
def op_modify(ireg, mreg):             return (0x09 << 16) | ((ireg & 7) << 2) | (mreg & 3)
def op_move0(dst, src):                return (0x0d << 16) | (0x00 << 8) | ((dst & 0xf) << 4) | (src & 0xf)
def op_load_dreg(reg, imm16):          return (0x40 << 16) | ((imm16 & 0xffff) << 4) | (reg & 0xf)
def op_load_reg1(reg, imm14):          return (0x34 << 16) | ((imm14 & 0x3fff) << 4) | (reg & 0xf)
def op_load_reg2(reg, imm14):          return (0x38 << 16) | ((imm14 & 0x3fff) << 4) | (reg & 0xf)
def op_load_reg3(reg, imm14):          return (0x3c << 16) | ((imm14 & 0x3fff) << 4) | (reg & 0xf)
def op_dm_read0(reg, addr):            return (0x80 << 16) | ((addr & 0x3fff) << 4) | (reg & 0xf)
def op_dm_write0(reg, addr):           return (0x90 << 16) | ((addr & 0x3fff) << 4) | (reg & 0xf)
# ALU-to-AR with a DAG2 pgm read into dst, and with a DAG2 pgm write from dst
def op_alu_ar_pmread(aluf, x, y, dst): return (0x52 << 16) | (aluf << 13) | (y << 11) | (x << 8) | (dst << 4)
def op_alu_ar_pmwrite(aluf, x, y, dst): return (0x5a << 16) | (aluf << 13) | (y << 11) | (x << 8) | (dst << 4)
def op_rti(cond=0xf):                  return (0x0a << 16) | (1 << 4) | cond   # conditional return, RTI bit set
def op_tx1():                          return op_load_reg3(0x0b, 0)            # write TX1: a SPORT1 transmit event


# --- integer coercions ----------------------------------------------------------------------
def u16(v): return v & 0xffff
def s16(v):
    v &= 0xffff
    return v - 0x10000 if v & 0x8000 else v
def s8(v):
    v &= 0xff
    return v - 0x100 if v & 0x80 else v
def s32(v):
    v &= 0xffffffff
    return v - 0x100000000 if v & 0x80000000 else v
def s64(v):
    v &= (1 << 64) - 1
    return v - (1 << 64) if v & (1 << 63) else v
def sext(v, bits):
    m = 1 << (bits - 1)
    v &= (m << 1) - 1
    return v - (m << 1) if v & m else v
def asr32(v, n): return (s32(v) >> n) & 0xffffffff
def lsr32(v, n): return (v & 0xffffffff) >> n
def lsl32(v, n): return ((v & 0xffffffff) << n) & 0xffffffff
def clz32(v):
    v &= 0xffffffff
    return 32 if v == 0 else 32 - v.bit_length()
def clo32(v): return clz32((~v) & 0xffffffff)


# ============================================================================================
# the mask table (adsp2100.cpp create_tables), the modulo DAG rule
# ============================================================================================
def mask_table(length):
    i = length & 0x3fff
    bounds = [(0x2000, 0x0000), (0x1000, 0x2000), (0x0800, 0x3000), (0x0400, 0x3800),
              (0x0200, 0x3c00), (0x0100, 0x3e00), (0x0080, 0x3f00), (0x0040, 0x3f80),
              (0x0020, 0x3fc0), (0x0010, 0x3fe0), (0x0008, 0x3ff0), (0x0004, 0x3ff8),
              (0x0002, 0x3ffc), (0x0001, 0x3ffe)]
    for thresh, val in bounds:
        if i > thresh:
            return val
    return 0x3fff


def dag_modify(i, length, m):
    """The post-modify (adsp2100.cpp modify_address): base = i & mask_table(length)."""
    base = i & mask_table(length)
    i = (i + m) & 0x3fff
    if i < base:
        i += length
    elif i >= base + length:
        i -= length
    return i & 0x3fff


# ============================================================================================
# ALU-to-AR restatement (2100ops.hxx alu_op_ar + the CALC_* flag macros)
# ============================================================================================
def calc_add(astat, s, d, r, sub):
    astat &= 0xf0                                   # CLR_FLAGS (non-sticky astat_clear = ~0x0f)
    astat |= (r >> 14) & 0x02                       # N
    astat |= 1 if (r & 0xffff) == 0 else 0          # Z
    astat |= ((s ^ d ^ r ^ (r >> 1)) >> 13) & 0x04  # V
    astat |= ((~r) >> 13) & 0x08 if sub else (r >> 13) & 0x08  # C / borrow
    return astat & 0xff


def alu_ar_addsub(aluf, ax, ay, astat_in):
    """aluf 0x03 = X + Y, 0x07 = X - Y. Returns (AR, ASTAT)."""
    x, y = u16(ax), u16(ay)
    if aluf == 0x03:
        r = x + y
        astat = calc_add(astat_in, x, y, r, sub=False)
    elif aluf == 0x07:
        r = x - y
        astat = calc_add(astat_in, x, y, r, sub=True)
    else:
        raise ValueError(aluf)
    return u16(r), astat


# ============================================================================================
# MAC-to-MR restatement (2100ops.hxx mac_op_mr)
# ============================================================================================
def mac_mr(macf, x16, y16, mr_in, mstat, astat_in):
    """A subset of mac_op_mr: code 0x04 = X*Y (SS, clear), 0x08 = MR + X*Y (SS).
    Returns (mr_out_64, astat_out)."""
    shift = 0 if (mstat & MSTAT_INTEGER) else 1
    xs, ys = s16(x16), s16(y16)
    temp = s32((((xs & 0xffffffff) * (ys & 0xffffffff)) << shift))
    if macf == 0x04:
        res = temp
    elif macf == 0x08:
        res = s64(mr_in) + temp
    else:
        raise ValueError(macf)
    top = (res >> 31) & 0x1ff
    astat = astat_in & ~MVFLAG
    if top != 0x000 and top != 0x1ff:
        astat |= MVFLAG
    return res & ((1 << 64) - 1), astat & 0xff


# ============================================================================================
# shifter restatement (2100ops.hxx shift_op / shift_op_imm)
# ============================================================================================
def shift_sr(shf, si, sc, astat_in):
    """LSHIFT/ASHIFT/NORM of SI by sc; returns the 32-bit SR."""
    x16 = u16(si)
    if shf in (0x00, 0x02):      # LSHIFT HI / LO
        xop = (x16 << 16) if shf == 0x00 else x16
        xop &= 0xffffffff
        if sc > 0:
            res = lsl32(xop, sc) if sc < 32 else 0
        else:
            res = lsr32(xop, -sc) if sc > -32 else 0
    elif shf in (0x04, 0x06):    # ASHIFT HI / LO
        xop = s32((x16 << 16) & 0xffffffff) if shf == 0x04 else s16(x16)
        if sc > 0:
            res = lsl32(xop, sc) if sc < 32 else 0
        else:
            res = asr32(xop, -sc) if sc > -32 else asr32(xop, 31)
    elif shf in (0x08, 0x0a):    # NORM HI / LO
        if shf == 0x08:
            xop = s32((x16 << 16) & 0xffffffff)
            if sc > 0:
                t = lsr32(xop, 1) | ((astat_in & CFLAG) << 28)
                res = asr32(t, sc - 1)
            else:
                res = lsl32(xop, -sc) if sc > -32 else 0
        else:
            xop = x16
            if sc > 0:
                res = lsr32(xop, sc) if sc < 32 else 0
            else:
                res = lsl32(xop, -sc) if sc > -32 else 0
    else:
        raise ValueError(shf)
    return res & 0xffffffff


def shift_exp_hi(si, astat_in):
    """EXP (HI): returns (SE as a 16-bit register value, ASTAT with the SS flag set/cleared)."""
    x = s16(si)
    astat = astat_in
    if x < 0:
        astat |= SSFLAG
        res = clo32(x & 0xffffffff) - 16 - 1
    else:
        astat &= ~SSFLAG
        res = clz32(x & 0xffffffff) - 16 - 1
    se = u16(sext(-res & 0xffff, 16))   # se.s = -res, read back as se.u
    return se, astat & 0xff


# ============================================================================================
# the tests
# ============================================================================================
class AluFlagsTest(unittest.TestCase):
    def one(self, aluf, ax, ay):
        want_ar, want_astat = alu_ar_addsub(aluf, ax, ay, 0)
        out = drive([f"reset",
                     f"set {R['AX0']:x} {ax:x}", f"set {R['AY0']:x} {ay:x}",
                     f"set {R['ASTAT']:x} 0",
                     f"wpm 0 {op_alu_ar(aluf, 0, 0):x}",
                     f"run 1",
                     f"greg {R['AR']:x}", f"greg {R['ASTAT']:x}"])
        regs = {int(k, 16): int(v, 16) for _, k, v in (ln.split() for ln in out if ln.startswith("reg"))}
        self.assertEqual(regs[R['AR']], want_ar, f"AR for {aluf:#x} {ax:#x} {ay:#x}")
        self.assertEqual(regs[R['ASTAT']], want_astat, f"ASTAT for {aluf:#x} {ax:#x} {ay:#x}")

    def test_alu_add_flags(self):
        table = [(0x0000, 0x0000), (0x0001, 0xffff), (0x7fff, 0x0001), (0x8000, 0x8000),
                 (0x1234, 0x4321), (0xffff, 0x0001), (0x4000, 0x4000), (0x00ff, 0xff00)]
        for ax, ay in table:
            self.one(0x03, ax, ay)   # X + Y: AZ/AN/AV/AC
            self.one(0x07, ax, ay)   # X - Y: the borrow convention for AC


class MacFractionalTest(unittest.TestCase):
    def test_mac_fractional(self):
        table = [(0x4000, 0x4000), (0x7fff, 0x7fff), (0x8000, 0x8000),
                 (0xffff, 0x0002), (0x1234, 0x0100), (0x8000, 0x7fff)]
        for mstat, intbit in ((0, False), (MSTAT_INTEGER, True)):
            for mx, my in table:
                want_mr, _ = mac_mr(0x04, mx, my, 0, mstat, 0)
                out = drive(["reset",
                             f"set {R['MX0']:x} {mx:x}", f"set {R['MY0']:x} {my:x}",
                             f"set {R['MSTAT']:x} {mstat:x}",
                             f"wpm 0 {op_mac_mr(0x04, 0, 0):x}",
                             "run 1",
                             f"greg {R['MR0']:x}", f"greg {R['MR1']:x}", f"greg {R['MR2']:x}"])
                regs = {int(k, 16): int(v, 16) for _, k, v in (ln.split() for ln in out if ln.startswith("reg"))}
                got = regs[R['MR0']] | (regs[R['MR1']] << 16) | (regs[R['MR2']] << 32)
                self.assertEqual(got & ((1 << 48) - 1), want_mr & ((1 << 48) - 1),
                                 f"MR for {mx:#x}*{my:#x} int={intbit}")


class ShifterTest(unittest.TestCase):
    def test_shifter(self):
        si = 0x00f0
        for shf in (0x00, 0x02, 0x04, 0x06, 0x08, 0x0a):
            for sc in (-16, -4, -1, 0, 1, 4, 15, 31):
                want = shift_sr(shf, si, sc, 0)
                out = drive(["reset", f"set {R['SI']:x} {si:x}", f"set {R['ASTAT']:x} 0",
                             f"wpm 0 {op_shift_imm(shf, 0, sc):x}", "run 1",
                             f"greg {R['SR0']:x}", f"greg {R['SR1']:x}"])
                regs = {int(k, 16): int(v, 16) for _, k, v in (ln.split() for ln in out if ln.startswith("reg"))}
                got = regs[R['SR0']] | (regs[R['SR1']] << 16)
                self.assertEqual(got, want, f"SR for shf={shf:#x} sc={sc}")

    def test_shifter_exp(self):
        for si in (0x0000, 0x0001, 0x4000, 0x7fff, 0x8000, 0xffff, 0xff00, 0x00ff):
            want_se, want_astat = shift_exp_hi(si, 0)
            out = drive(["reset", f"set {R['SI']:x} {si:x}", f"set {R['ASTAT']:x} 0",
                         f"wpm 0 {op_shift_reg(0x0c, 0):x}", "run 1",
                         f"greg {R['SE']:x}", f"greg {R['ASTAT']:x}"])
            regs = {int(k, 16): int(v, 16) for _, k, v in (ln.split() for ln in out if ln.startswith("reg"))}
            self.assertEqual(regs[R['SE']], want_se, f"SE for EXP {si:#x}")
            self.assertEqual(regs[R['ASTAT']] & SSFLAG, want_astat & SSFLAG, f"SS for EXP {si:#x}")


class DagModuloTest(unittest.TestCase):
    def test_dag_modulo(self):
        for i0, length, m in ((0x10, 4, 1), (0x10, 4, 3), (0x20, 8, 2), (0x3ff, 0x200, 1),
                              (0x100, 0, 1), (0x100, 0, -1 & 0x3fff)):
            cmds = ["reset",
                    f"set {R['I2']:x} {i0:x}", f"set {R['L2']:x} {length:x}", f"set {R['M2']:x} {m:x}"]
            prog = ["wpm 0 {:x}".format(op_modify(2, 2))] + \
                   ["wpm {} {:x}".format(k, op_modify(2, 2)) for k in range(1, 8)]
            cmds += prog
            # step through, reading I2 after each post-modify
            want = i0
            msigned = sext(m, 14)
            for step in range(1, 9):
                cmds2 = cmds + [f"run {step:x}", f"greg {R['I2']:x}"]
                out = drive(cmds2)
                got = [int(v, 16) for _, k, v in (ln.split() for ln in out if ln.startswith("reg"))][-1]
                want = dag_modify(want, length, msigned)
                self.assertEqual(got, want, f"I2 after {step} modifies i0={i0:#x} L={length:#x} M={m:#x}")


class PmDmWidthsTest(unittest.TestCase):
    def test_pm_dm_widths(self):
        out = drive(["reset",
                     "wpm 10 abcdef",            # internal PM (0x10 < 0x400): 24-bit round-trip
                     "rpm 10",
                     "wdm 3810 1234",            # internal DM: 16-bit round-trip
                     "rdm 3810",
                     "buspm 500 123456",         # external PM backing
                     "rpm 500",                  # read of 0x500 (>= 0x400) goes through the bus
                     "wpm 600 654321",           # write of 0x600 goes through the bus (recorded)
                     "rpm 600",
                     "bw"])
        vals = {}
        bw = []
        for ln in out:
            f = ln.split()
            if f[0] == "pm":
                vals[("pm", int(f[1], 16))] = int(f[2], 16)
            elif f[0] == "dm":
                vals[("dm", int(f[1], 16))] = int(f[2], 16)
            elif f[0] == "bw":
                bw.append((int(f[1]), int(f[2], 16), int(f[3], 16)))
        self.assertEqual(vals[("pm", 0x10)], 0xabcdef)      # 24-bit survives
        self.assertEqual(vals[("dm", 0x3810)], 0x1234)      # 16-bit survives
        self.assertEqual(vals[("pm", 0x500)], 0x123456)     # served from the bus backing
        self.assertEqual(vals[("pm", 0x600)], 0x654321)
        self.assertIn((0, 0x600, 0x654321), bw)             # the external PM write reached the bus


# ============================================================================================
# a faithful Python model of the decode, for the decode-table and determinism programs
# ============================================================================================
NAMES0 = ["ax0", "ax1", "mx0", "mx1", "ay0", "ay1", "my0", "my1",
          "si", "se", "ar", "mr0", "mr1", "mr2", "sr0", "sr1"]
ALU_X = ["ax0", "ax1", "ar", "mr0", "mr1", "mr2", "sr0", "sr1"]
ALU_Y = ["ay0", "ay1", "af", "zero"]
MAC_X = ["mx0", "mx1", "ar", "mr0", "mr1", "mr2", "sr0", "sr1"]
MAC_Y = ["my0", "my1", "mf", "zero"]


class Model:
    """An independent restatement of adsp2100.cpp's execute_run for the instruction classes the
    decode-table program uses. The C core must land in the same architectural state."""

    def __init__(self):
        self.r = {n: 0 for n in ("ax0", "ax1", "ay0", "ay1", "ar", "af", "mx0", "mx1",
                                 "my0", "my1", "mf", "si", "se", "sb", "zero")}
        self.mr = 0            # 64-bit MAC accumulator
        self.sr = 0            # 32-bit shifter result
        self.i = [0] * 8
        self.l = [0] * 8
        self.m = [0] * 8
        self.px = 0
        self.pc = 0
        self.loop = 0xffff
        self.loop_condition = 0
        self.cntr = 0
        self.astat = 0
        self.mstat = 0
        self.sstat = 0x55
        self.pc_stack = []
        self.loop_stack = []
        self.cntr_stack = []
        self.pm = {}           # addr -> 24-bit
        self.dm = {}           # addr -> 16-bit

    # register access ----------------------------------------------------------------
    def get16(self, name):
        if name == "zero":
            return 0
        if name == "mr0":
            return self.mr & 0xffff
        if name == "mr1":
            return (self.mr >> 16) & 0xffff
        if name == "mr2":
            return (self.mr >> 32) & 0xffff
        if name == "sr0":
            return self.sr & 0xffff
        if name == "sr1":
            return (self.sr >> 16) & 0xffff
        return self.r[name] & 0xffff

    def set16(self, name, val):
        val &= 0xffff
        if name == "mr0":
            self.mr = (self.mr & ~0xffff) | val
        elif name == "mr1":
            self.mr = (self.mr & ~(0xffff << 16)) | (val << 16)
        elif name == "mr2":
            self.mr = (self.mr & ~(0xffff << 32)) | (val << 32)
        elif name == "sr0":
            self.sr = (self.sr & ~0xffff) | val
        elif name == "sr1":
            self.sr = (self.sr & ~(0xffff << 16)) | (val << 16)
        elif name == "se":
            self.r["se"] = u16(sext(val, 8))
        else:
            self.r[name] = val

    def read0(self, idx):
        return self.get16(NAMES0[idx])

    def write0(self, idx, val):
        self.set16(NAMES0[idx], val)

    # memory -------------------------------------------------------------------------
    def data_read(self, addr):
        return self.dm.get(addr & 0x3fff, 0)

    def data_write(self, addr, val):
        self.dm[addr & 0x3fff] = val & 0xffff

    def program_read(self, addr):
        return self.pm.get(addr & 0x3fff, 0) & 0xffffff

    def program_write(self, addr, val):
        self.pm[addr & 0x3fff] = val & 0xffffff

    # DAG post-modify ----------------------------------------------------------------
    def dag_post(self, ireg, mreg):
        self.i[ireg] = dag_modify(self.i[ireg], self.l[ireg], sext(self.m[mreg], 14))

    def pgm_read_dag2(self, op):
        ireg = 4 + ((op >> 2) & 3)
        mreg = 4 + (op & 3)
        res = self.program_read(self.i[ireg])
        self.px = res & 0xff
        res >>= 8
        self.dag_post(ireg, mreg)
        return res & 0xffff

    def pgm_write_dag2(self, op, val):
        ireg = 4 + ((op >> 2) & 3)
        mreg = 4 + (op & 3)
        self.program_write(self.i[ireg], ((val & 0xffff) << 8) | self.px)
        self.dag_post(ireg, mreg)

    # condition ----------------------------------------------------------------------
    def condition(self, c):
        if c == 14:
            self.cntr = (self.cntr - 1) & 0xffffffff
            if s32(self.cntr) > 0:
                return 1
            self.cntr = self.cntr_stack.pop() if self.cntr_stack else self.cntr
            return 0
        i = self.astat & 0xff
        az, an, av, ac = i & 1, (i >> 1) & 1, (i >> 2) & 1, (i >> 3) & 1
        as_, mv = (i >> 4) & 1, (i >> 6) & 1
        return {0: az, 1: 1 - az, 2: 0 if ((an ^ av) | az) else 1, 3: (an ^ av) | az,
                4: an ^ av, 5: 1 - (an ^ av), 6: av, 7: 1 - av, 8: ac, 9: 1 - ac,
                10: as_, 11: 1 - as_, 12: mv, 13: 1 - mv, 15: 1}[c]

    # the ops ------------------------------------------------------------------------
    def alu_op_ar(self, op):
        aluf = (op >> 13) & 0xf
        x = self.get16(ALU_X[(op >> 8) & 7])
        y = self.get16(ALU_Y[(op >> 11) & 3])
        if aluf == 0x03:
            r = x + y
            self.astat = calc_add(self.astat, x, y, r, False)
        elif aluf == 0x07:
            r = x - y
            self.astat = calc_add(self.astat, x, y, r, True)
        else:
            raise NotImplementedError(f"alu func {aluf:#x}")
        self.r["ar"] = u16(r)

    def mac_op_mr(self, op):
        macf = (op >> 13) & 0xf
        x = self.get16(MAC_X[(op >> 8) & 7])
        y = self.get16(MAC_Y[(op >> 11) & 3])
        self.mr, self.astat = mac_mr(macf, x, y, self.mr, self.mstat, self.astat)

    # the run loop (adsp2100.cpp execute_run) ----------------------------------------
    def run(self, cycles):
        done = 0
        while done < cycles:
            op = self.program_read(self.pc)
            if self.pc != self.loop:
                self.pc = (self.pc + 1) & 0x3fff
            elif self.condition(self.loop_condition):
                self.pc = self.pc_stack[-1] if self.pc_stack else 0
            else:
                self.loop_stack.pop()
                if self.loop_stack:
                    self.loop = self.loop_stack[-1] >> 4
                    self.loop_condition = self.loop_stack[-1] & 15
                else:
                    self.loop, self.loop_condition = 0xffff, 0
                if self.pc_stack:
                    self.pc_stack.pop()
                self.pc = (self.pc + 1) & 0x3fff
            self.step(op)
            done += 1
        return done

    def step(self, op):
        top = (op >> 16) & 0xff
        if top == 0x00:
            return
        if top == 0x09:                                   # modify address register
            t = (op >> 2) & 7
            self.dag_post(t, (t & 4) | (op & 3))
        elif top == 0x0a:                                 # conditional return
            if self.condition(op & 0xf):
                self.pc = self.pc_stack.pop() if self.pc_stack else self.pc
        elif top == 0x0d:                                 # internal data move (group0<-group0)
            cls = (op >> 8) & 0xf
            if cls != 0x00:
                raise NotImplementedError(f"move class {cls:#x}")
            self.write0((op >> 4) & 0xf, self.read0(op & 0xf))
        elif 0x14 <= top <= 0x17:                         # DO UNTIL
            value = op & 0x3ffff
            self.loop_stack.append(value)
            self.loop = value >> 4
            self.loop_condition = value & 15
            self.pc_stack.append(self.pc)
        elif 0x18 <= top <= 0x1b:                         # conditional jump
            if self.condition(op & 0xf):
                self.pc = (op >> 4) & 0x3fff
        elif 0x1c <= top <= 0x1f:                         # conditional call
            if self.condition(op & 0xf):
                self.pc_stack.append(self.pc)
                self.pc = (op >> 4) & 0x3fff
        elif top in (0x20, 0x21):                         # MAC to MR
            if self.condition(op & 0xf):
                self.mac_op_mr(op)
        elif top in (0x22, 0x23):                         # ALU to AR
            if self.condition(op & 0xf):
                self.alu_op_ar(op)
        elif top in (0x28, 0x29):                         # MAC to MR with data move
            temp = self.read0(op & 0xf)
            self.mac_op_mr(op)
            self.write0((op >> 4) & 0xf, temp)
        elif 0x30 <= top <= 0x33:                         # load non-data reg0 immediate
            self.write0(op & 0xf, u16(sext(op >> 4, 14)))
        elif 0x34 <= top <= 0x37:                         # load reg group1 (I/M/L 0-3)
            self.write_reg1(op & 0xf, sext(op >> 4, 14))
        elif 0x38 <= top <= 0x3b:                         # load reg group2 (I/M/L 4-7)
            self.write_reg2(op & 0xf, sext(op >> 4, 14))
        elif 0x3c <= top <= 0x3f:                         # load reg group3
            self.write_reg3(op & 0xf, sext(op >> 4, 14))
        elif 0x40 <= top <= 0x4f:                         # load data reg immediate
            self.write0(op & 0xf, (op >> 4) & 0xffff)
        elif top in (0x52, 0x53):                         # ALU to AR with pgm read DAG2
            self.alu_op_ar(op)
            self.write0((op >> 4) & 0xf, self.pgm_read_dag2(op))
        elif top in (0x5a, 0x5b):                         # ALU to AR with pgm write DAG2
            self.pgm_write_dag2(op, self.read0((op >> 4) & 0xf))
            self.alu_op_ar(op)
        elif 0x80 <= top <= 0x83:                         # read DM (imm) to reg group0
            self.write0(op & 0xf, self.data_read((op >> 4) & 0x3fff))
        elif 0x90 <= top <= 0x93:                         # write DM (imm) from reg group0
            self.data_write((op >> 4) & 0x3fff, self.read0(op & 0xf))
        else:
            raise NotImplementedError(f"opcode top {top:#x}")

    def write_reg1(self, regnum, val):
        idx = regnum & 3
        grp = regnum >> 2
        if grp == 0:
            self.i[idx] = val & 0x3fff
        elif grp == 1:
            self.m[idx] = sext(val, 14) & 0x3fff
        elif grp == 2:
            self.l[idx] = val & 0x3fff

    def write_reg2(self, regnum, val):
        idx = 4 + (regnum & 3)
        grp = regnum >> 2
        if grp == 0:
            self.i[idx] = val & 0x3fff
        elif grp == 1:
            self.m[idx] = sext(val, 14) & 0x3fff
        elif grp == 2:
            self.l[idx] = val & 0x3fff

    def write_reg3(self, regnum, val):
        if regnum == 0x05:                 # CNTR = val (with a counter-stack push)
            self.cntr_stack.append(self.cntr)
            self.cntr = val & 0x3fff
        elif regnum == 0x0d:
            self.cntr = val & 0x3fff


def decode_table_program():
    """A ~20-instruction program covering each decoded class. Returns (prog, setup) where prog
    is a list of (pm_addr, opcode) and setup the register/memory preloads the test applies to
    both the driver and the Model. Addresses are PM words."""
    SUB = 0x30                 # the conditional-call subroutine lives here
    prog = {
        0:  op_load_dreg(R['AX0'] if False else 0x00, 0x0007),   # AX0 = 7   (idx 0 = ax0)
        1:  op_load_dreg(0x04, 0x0005),                          # AY0 = 5
        2:  op_alu_ar(0x03, 0, 0),                               # AR = AX0 + AY0 = 0x0c
        3:  op_move0(0x02, 0x0a),                                # MX0 = AR   (reg-to-reg)
        4:  op_load_dreg(0x06, 0x0003),                          # MY0 = 3
        5:  op_mac_mr_move(0x04, 0, 0, dst=0x01, src=0x0a),      # MR = MX0*MY0 (SS); AX1 = AR
        6:  op_jump(8, cond=0xf),                                # skip the poison at 7
        7:  op_load_dreg(0x00, 0xDEAD),                          # (skipped)
        8:  op_dm_write0(0x0a, 0x3820),                          # DM[0x3820] = AR
        9:  op_dm_read0(0x01, 0x3820),                           # AX1 = DM[0x3820]
        10: op_call(SUB, cond=0xf),                              # call the subroutine
        11: op_load_dreg(0x08, 0x00ff),                          # SI = 0xff (post-return)
        12: op_load_reg3(0x05, 3),                               # CNTR = 3
        13: op_do_until(14, cond=14),                            # DO 14 UNTIL CE
        14: op_mac_mr(0x08, 0, 0),                               # MR = MR + MX0*MY0 (loop body)
        15: op_alu_ar_pmwrite(0x03, 0, 0, dst=0x0a),             # PM[I4]=AR; AR=AX0+AY0
        16: op_alu_ar_pmread(0x03, 0, 0, dst=0x02),              # MX0 = PM[I4]; AR=AX0+AY0
        17: op_jump(17, cond=0xf),                               # trap: freeze PC here
    }
    SUBR = {
        SUB + 0: op_load_dreg(0x05, 0x00AA),                     # AY1 = 0xAA
        SUB + 1: op_ret(cond=0xf),                               # RTS
    }
    prog.update(SUBR)
    return prog


class DecodeTableTest(unittest.TestCase):
    N_CYCLES = 60

    def build_state(self):
        prog = decode_table_program()
        model = Model()
        # DAG2 (I4/L4/M4) for the PM write then read: two separate reads of 0x600
        setup = {R['I4']: 0x600, R['L4']: 0, R['M4']: 0}
        for which, val in setup.items():
            if R['I0'] <= which <= R['I7']:
                model.i[which - R['I0']] = val
            elif R['L0'] <= which <= R['L7']:
                model.l[which - R['L0']] = val
            elif R['M0'] <= which <= R['M7']:
                model.m[which - R['M0']] = sext(val, 14) & 0x3fff
        for addr, opc in prog.items():
            model.pm[addr] = opc & 0xffffff
        model.run(self.N_CYCLES)
        return prog, setup, model

    def driver_cmds(self, prog, setup):
        cmds = ["reset"]
        for which, val in setup.items():
            cmds.append(f"set {which:x} {val:x}")
        for addr, opc in prog.items():
            cmds.append(f"wpm {addr:x} {opc:x}")
        cmds.append(f"run {self.N_CYCLES:x}")
        for w in range(53):
            cmds.append(f"greg {w:x}")
        for addr in (0x3820, 0x3821, 0x3822):
            cmds.append(f"rdm {addr:x}")
        return cmds

    def test_decode_table(self):
        prog, setup, model = self.build_state()
        out = drive(self.driver_cmds(prog, setup))
        regs, dm = {}, {}
        for ln in out:
            f = ln.split()
            if f[0] == "reg":
                regs[int(f[1], 16)] = int(f[2], 16)
            elif f[0] == "dm":
                dm[int(f[1], 16)] = int(f[2], 16)

        # the register file matches the model's for the datapath registers
        want = {
            R['AX0']: model.get16("ax0"), R['AX1']: model.get16("ax1"),
            R['AY0']: model.get16("ay0"), R['AY1']: model.get16("ay1"),
            R['AR']: model.get16("ar"), R['MX0']: model.get16("mx0"),
            R['MY0']: model.get16("my0"), R['SI']: model.get16("si"),
            R['MR0']: model.get16("mr0"), R['MR1']: model.get16("mr1"),
            R['MR2']: model.get16("mr2"),
        }
        for which, wv in want.items():
            self.assertEqual(regs[which], wv, f"register {which} (want {wv:#x} got {regs[which]:#x})")
        # the DM scratch the program wrote
        self.assertEqual(dm[0x3820], model.dm.get(0x3820, 0))
        # the subroutine ran (AY1 set) and the poison at PM 7 was skipped (AX0 stayed 7)
        self.assertEqual(regs[R['AY1']], 0xAA)
        self.assertEqual(regs[R['AX0']], 0x0007)


class DeterminismTest(unittest.TestCase):
    def _state(self, prog, setup, sanitize):
        cmds = ["reset"]
        for which, val in setup.items():
            cmds.append(f"set {which:x} {val:x}")
        for addr, opc in prog.items():
            cmds.append(f"wpm {addr:x} {opc:x}")
        cmds += [f"run {DecodeTableTest.N_CYCLES:x}", "state"]
        out = drive(cmds, sanitize=sanitize)
        blob = next(ln.split(None, 1)[1] for ln in out if ln.startswith("state "))
        return hashlib.sha256(bytes.fromhex(blob)).hexdigest()

    def test_determinism(self):
        prog = decode_table_program()
        setup = {R['I4']: 0x600, R['L4']: 0, R['M4']: 0}
        h1 = self._state(prog, setup, sanitize=False)
        h2 = self._state(prog, setup, sanitize=False)
        h3 = self._state(prog, setup, sanitize=True)   # the UBSan build must agree bit-for-bit
        self.assertEqual(h1, h2, "two runs of the same program disagree")
        self.assertEqual(h1, h3, "the UBSan build's end state disagrees")

    @staticmethod
    def _control_paths_cmds():
        """A program exercising the Task-3 paths together: the timer decrements/fires each cycle,
        the SPORT1 autobuffer transmits and wraps (raising its latch), and an IRQ2 vectors and RTIs.
        PM 0x02 jumps past the IRQ2 ISR (vector 0x04) into the transmit block."""
        prog = {
            0x00: op_load_reg3(0x03, 0x20),   # IMASK: enable IRQ2 (dispatch index 0 -> vector 0x04)
            0x01: op_load_reg3(0x04, 0x04),   # ICNTL: IRQ2 edge
            0x02: op_jump(0x08),              # skip the ISR, enter the transmit block
            0x04: op_load_dreg(0x00, 0xBEEF), # IRQ2 ISR
            0x05: op_rti(),
            0x08: op_tx1(), 0x09: op_tx1(), 0x0a: op_tx1(),
            0x0b: op_tx1(), 0x0c: op_tx1(), 0x0d: op_tx1(),   # six transmits -> a wrap on the 4th
            0x0e: op_jump(0x0e),              # spin / IRQ2 return site
        }
        base = 0x3820
        buf = [0x1111, 0x2222, 0x3333, 0x4444]
        cmds = ["reset",
                f"set {R['I2']:x} {base:x}", f"set {R['L2']:x} 4", f"set {R['M2']:x} 1",
                f"wdm 3fef {0x0002 | (2 << 9) | (2 << 7):x}", "wdm 3fff 800",
                "wdm 3ffb 1", "wdm 3ffc 3", "wdm 3ffd 2"]     # TSCALE=1, TCOUNT=3, TPERIOD=2
        for k, v in enumerate(buf):
            cmds.append(f"wdm {base + k:x} {v:x}")
        for addr, opc in prog.items():
            cmds.append(f"wpm {addr:x} {opc:x}")
        # enable the timer, run the setup+transmits, assert IRQ2, run on, then snapshot the state
        cmds += [f"set {R['MSTAT']:x} 20", "run 20", "irq 2 1", "run 40", "state"]
        return cmds

    def test_control_paths_deterministic(self):
        cmds = self._control_paths_cmds()
        def snap(sanitize):
            out = drive(cmds, sanitize=sanitize)
            blob = next(ln.split(None, 1)[1] for ln in out if ln.startswith("state "))
            return hashlib.sha256(bytes.fromhex(blob)).hexdigest()
        h1, h2, h3 = snap(False), snap(False), snap(True)
        self.assertEqual(h1, h2, "two runs of the control-path program disagree")
        self.assertEqual(h1, h3, "the UBSan build's control-path end state disagrees")

    def test_no_float_in_sources(self):
        for path in (CORE_C, OPS_H):
            with open(path, encoding="utf-8") as f:
                # strip // comments and block comments, then forbid float/double types
                text = f.read()
            text = re.sub(r"//[^\n]*", "", text)
            text = re.sub(r"/\*.*?\*/", "", text, flags=re.S)
            self.assertNotRegex(text, r"\b(float|double)\b",
                                f"{os.path.basename(path)} uses a floating-point type")


# ============================================================================================
# Task 3: interrupts, the internal timer, SPORT1 autobuffer transmit, boot-data load
# Each expected value is a Python restatement of the ADSP-2115 rule read from the adapted MAME
# source (adsp2100.cpp check_irqs/generate_irq, 2101-family vectors; dcs.cpp's control-register
# timer and SPORT1 autobuffer), computed here -- never by calling the C.
# ============================================================================================
def _regs(out):
    return {int(k, 16): int(v, 16) for _, k, v in
            (ln.split() for ln in out if ln.startswith("reg"))}


def _reg_series(out, which):
    """Every greg of register `which`, in output order."""
    return [int(v, 16) for _, k, v in (ln.split() for ln in out if ln.startswith("reg"))
            if int(k, 16) == which]


class IrqDispatchTest(unittest.TestCase):
    # the 2101-family dispatch: the service routine for dispatch index `indx` is at PM 0x04+indx*4.
    # IRQ2 dispatches at indx 0 (vector 0x04); IMASK bit (0x20 >> indx) enables it.

    def _program(self, imask, icntl, isr_rti):
        # setup enables interrupts then spins at PM 2 (the interrupt return site); the ISR at the
        # IRQ2 vector writes AX0 = 0xBEEF and either returns (RTI) or traps.
        return {
            0x00: op_load_reg3(0x03, imask),      # IMASK
            0x01: op_load_reg3(0x04, icntl),      # ICNTL
            0x02: op_jump(0x02),                  # spin / return site
            0x04: op_load_dreg(0x00, 0xBEEF),     # IRQ2 ISR: AX0 = 0xBEEF
            0x05: op_rti() if isr_rti else op_jump(0x05),
        }

    def _cmds(self, imask, icntl, isr_rti, tail):
        cmds = ["reset"]
        for addr, opc in self._program(imask, icntl, isr_rti).items():
            cmds.append(f"wpm {addr:x} {opc:x}")
        cmds += ["run 5", "irq 2 1", "run 20"] + tail
        return cmds

    def test_masked_line_does_not_vector(self):
        # IMASK without bit 5 (IRQ2 masked): asserting the line must not vector
        out = drive(self._cmds(0x01, 0x04, isr_rti=False,
                               tail=[f"greg {R['AX0']:x}", f"greg {R['PC']:x}"]))
        regs = _regs(out)
        self.assertEqual(regs[R['AX0']], 0x0000, "masked IRQ2 ran its ISR")
        self.assertEqual(regs[R['PC']], 0x0002, "masked IRQ2 moved the PC")

    def test_vector_and_status_push(self):
        # edge IRQ2 (ICNTL bit 2), ISR traps: PC at the vector, both stacks pushed
        out = drive(self._cmds(0x20, 0x04, isr_rti=False,
                               tail=[f"greg {R['AX0']:x}", f"greg {R['PC']:x}",
                                     f"greg {R['STATSP']:x}", f"greg {R['PCSP']:x}"]))
        regs = _regs(out)
        self.assertEqual(regs[R['AX0']], 0xBEEF, "IRQ2 did not vector to 0x04")
        self.assertEqual(regs[R['PC']], 0x0005, "PC not in the ISR")
        self.assertEqual(regs[R['STATSP']], 1, "status stack not pushed")
        self.assertEqual(regs[R['PCSP']], 1, "return address not pushed")

    def test_rti_restores(self):
        # edge IRQ2, ISR does RTI: returns to the spin site, both stacks unwound
        out = drive(self._cmds(0x20, 0x04, isr_rti=True,
                               tail=[f"greg {R['AX0']:x}", f"greg {R['PC']:x}",
                                     f"greg {R['STATSP']:x}", f"greg {R['PCSP']:x}"]))
        regs = _regs(out)
        self.assertEqual(regs[R['AX0']], 0xBEEF, "ISR did not run")
        self.assertEqual(regs[R['PC']], 0x0002, "RTI did not return to the spin")
        self.assertEqual(regs[R['STATSP']], 0, "status stack not restored by RTI")
        self.assertEqual(regs[R['PCSP']], 0, "PC stack not restored by RTI")

    def _edge_level_cmds(self, icntl):
        cmds = ["reset"]
        for addr, opc in self._program(0x20, icntl, isr_rti=True).items():
            cmds.append(f"wpm {addr:x} {opc:x}")
        # take the interrupt once, clear AX0, then run again WITHOUT a new edge
        cmds += ["run 5", "irq 2 1", "run 20", f"greg {R['AX0']:x}",
                 f"set {R['AX0']:x} 0", "run 20", f"greg {R['AX0']:x}"]
        return cmds

    def test_icntl_edge_vs_level(self):
        # edge (ICNTL bit 2 set): the latch clears when taken, so a held line does not re-vector
        edge = _reg_series(drive(self._edge_level_cmds(0x04)), R['AX0'])
        self.assertEqual(edge[0], 0xBEEF, "edge IRQ2 did not fire")
        self.assertEqual(edge[1], 0x0000, "edge IRQ2 re-fired with no new edge")
        # level (ICNTL bit 2 clear): the held line keeps re-vectoring
        level = _reg_series(drive(self._edge_level_cmds(0x00)), R['AX0'])
        self.assertEqual(level[0], 0xBEEF, "level IRQ2 did not fire")
        self.assertEqual(level[1], 0xBEEF, "level IRQ2 stopped firing while held")


class InternalTimerTest(unittest.TestCase):
    TSCALE_DM, TCOUNT_DM, TPERIOD_DM = 0x3ffb, 0x3ffc, 0x3ffd

    @staticmethod
    def model(tscale, tcount, tperiod, cycles):
        """The TSCALE prescaler divides the cycle clock by TSCALE+1; every (TSCALE+1) cycles TCOUNT
        decrements, and on underflow it reloads from TPERIOD and fires. Returns (fires, final TCOUNT)."""
        prescale, tc, fires = tscale, tcount, 0
        for _ in range(cycles):
            if prescale != 0:
                prescale -= 1
            else:
                prescale = tscale
                if tc != 0:
                    tc -= 1
                else:
                    tc = tperiod
                    fires += 1
        return fires, tc

    def _run(self, tscale, tcount, tperiod, cycles, enable=True):
        out = drive(["reset",
                     f"wdm {self.TSCALE_DM:x} {tscale:x}",
                     f"wdm {self.TCOUNT_DM:x} {tcount:x}",
                     f"wdm {self.TPERIOD_DM:x} {tperiod:x}",
                     f"set {R['MSTAT']:x} {0x20 if enable else 0:x}",   # MSTAT TIMER enables it
                     f"run {cycles:x}", "tfires", f"rdm {self.TCOUNT_DM:x}"])
        fires = next(int(ln.split()[1], 16) for ln in out if ln.startswith("tfires"))
        tc = next(int(ln.split()[2], 16) for ln in out if ln.startswith("dm"))
        return fires, tc

    def test_fires_once_and_reloads(self):
        for tscale, tcount, tperiod in [(1, 3, 2), (0, 2, 4), (2, 1, 1), (3, 5, 5)]:
            first = (tscale + 1) * (tcount + 1)   # cycles to the first underflow
            fires, tc = self._run(tscale, tcount, tperiod, first)
            mfires, mtc = self.model(tscale, tcount, tperiod, first)
            self.assertEqual(fires, 1, f"not exactly one fire at {first} cycles")
            self.assertEqual((fires, tc), (mfires, mtc), f"timer {(tscale, tcount, tperiod)}")
            self.assertEqual(tc, tperiod, "TCOUNT did not reload from TPERIOD on fire")
            # one cycle short of the first underflow: no fire
            self.assertEqual(self._run(tscale, tcount, tperiod, first - 1)[0], 0)

    def test_long_run_matches_model(self):
        for tscale, tcount, tperiod, cycles in [(1, 3, 2, 40), (0, 2, 4, 37), (2, 1, 3, 55)]:
            self.assertEqual(self._run(tscale, tcount, tperiod, cycles),
                             self.model(tscale, tcount, tperiod, cycles),
                             f"timer {(tscale, tcount, tperiod)} over {cycles} cycles")

    def test_disabled_never_fires(self):
        self.assertEqual(self._run(1, 2, 2, 200, enable=False)[0], 0)


def op_tx0():
    return op_load_reg3(0x09, 0)   # write TX0: a SPORT0 transmit-register write


def _field(out, head):
    """The single value field of the (last) line that starts with `head` (e.g. 'regfires <n>')."""
    vals = [ln.split()[1] for ln in out if ln.startswith(head)]
    return vals[-1]


class SportTxCallbackTest(unittest.TestCase):
    """The new SPORT contract (M5 Task F8): a TX register write no longer transmits one autobuffer
    word in the core; it forwards to the board's sound_tx_callback, which arms the clocked reg-timer
    (the autobuffer logic now lives in the board, dcs.c, exercised by test_dcs_audio/test_dcs_board).
    The core only: forwards TX0/TX1 writes to the callback, owns the stepped reg-timer, exposes the
    DAG circular base (ibase), and pulses an interrupt line."""

    def test_tx_register_write_forwards_to_the_callback(self):
        # TX1 (case 0x0b) forwards with port 1, TX0 (case 0x09) with port 0 -- one callback per write,
        # no per-word autobuffer transmit, no index post-modify, no implicit IRQ.
        prog = {0x00: op_tx1(), 0x01: op_tx0(), 0x02: op_tx1(), 0x03: op_jump(0x03)}
        cmds = ["reset"]
        for addr, opc in prog.items():
            cmds.append(f"wpm {addr:x} {opc:x}")
        cmds += ["run 3", "txwords"]
        out = drive(cmds)
        tx = [(int(f[2]), int(f[3], 16)) for f in (ln.split() for ln in out if ln.startswith("tx "))]
        self.assertEqual(tx, [(1, 0), (0, 0), (1, 0)], "each TX register write forwards once, with its port")

    def test_reg_timer_fires_on_its_period(self):
        # armed with period P, the reg-timer fires once every P+1 executed cycles (reload-on-underflow);
        # P+1 = 100, 1000 cycles of a jump-to-self spin -> exactly 10 fires.
        out = drive(["reset", f"wpm 0 {op_jump(0):x}", "armreg 63", "run 3e8", "regfires"])
        self.assertEqual(int(_field(out, "regfires"), 16), 10, "reg-timer cadence")

    def test_reg_timer_disarm_stops_it(self):
        out = drive(["reset", f"wpm 0 {op_jump(0):x}",
                     "armreg 63", "run 3e8", "regfires",   # 10 fires
                     "armreg 0", "run 3e8", "regfires"])    # disarmed: no more
        fires = [int(f[1], 16) for f in (ln.split() for ln in out if ln.startswith("regfires"))]
        self.assertEqual(fires, [10, 10], "disarming (period 0) stops the reg-timer")

    def test_ibase_is_the_dag_circular_base(self):
        # ibase(ireg) = I[ireg] & the DAG length mask (MAME get_ibase); L=4 -> mask 3.
        out = drive(["reset", f"set {R['I2']:x} 3826", f"set {R['L2']:x} 4", "ibase 2"])
        self.assertEqual(int(_field(out, "ibase"), 16), 0x3824, "I2 (0x3826) & ~3")

    def test_pulse_irq_raises_the_line(self):
        # adsp2115_pulse_irq latches the line; check_irqs services it at the next run's boundary.
        # IRQ1 dispatches at index 3 -> vector 0x04 + 3*4 = 0x10; IMASK bit (0x20 >> 3) = 0x04.
        prog = {0x00: op_load_reg3(0x03, 0x04),    # IMASK: enable IRQ1 / SPORT1 TX
                0x01: op_load_reg3(0x04, 0x02),    # ICNTL: IRQ1 edge (read the latch)
                0x02: op_jump(0x02),               # spin, waiting for the pulse
                0x10: op_load_dreg(0x00, 0xCAFE),  # the IRQ1 ISR
                0x11: op_jump(0x11)}
        cmds = ["reset"]
        for addr, opc in prog.items():
            cmds.append(f"wpm {addr:x} {opc:x}")
        cmds += ["run 3", f"greg {R['AX0']:x}",    # settle on the spin, no IRQ yet
                 "pulseirq 1", "run 2", f"greg {R['AX0']:x}"]
        axs = _reg_series(drive(cmds), R['AX0'])
        self.assertEqual(axs[0], 0x0000, "no IRQ before the pulse")
        self.assertEqual(axs[1], 0xCAFE, "the pulsed IRQ1 was not taken / its ISR did not run")


class BootLoadTest(unittest.TestCase):
    def test_boot_round_trip(self):
        # a boot page: a tiny program at PM 0 plus data words elsewhere, packed MAME's way
        words = {0x000: op_load_dreg(0x00, 0x5A5A),   # AX0 = 0x5A5A
                 0x001: op_jump(0x001),                # trap
                 0x002: 0xFFFFFF, 0x100: 0x012345, 0x3ff: 0x0ABCDE}
        page = bytearray(0x1000)
        for addr, op in words.items():
            page[addr * 4 + 0] = (op >> 16) & 0xff
            page[addr * 4 + 1] = (op >> 8) & 0xff
            page[addr * 4 + 2] = op & 0xff

        cmds = ["reset"]
        for off, b in enumerate(page):
            if b:
                cmds.append(f"bootbyte {off:x} {b:x}")
        cmds.append("bootload")
        for addr in (0x000, 0x001, 0x002, 0x100, 0x3ff, 0x200):
            cmds.append(f"rpm {addr:x}")
        cmds += [f"greg {R['PC']:x}", "run 5", f"greg {R['AX0']:x}"]
        out = drive(cmds)

        pm = {int(f[1], 16): int(f[2], 16) for f in
              (ln.split() for ln in out if ln.startswith("pm"))}
        for addr, op in words.items():
            self.assertEqual(pm[addr], op & 0xffffff, f"PM[{addr:#x}] not booted")
        self.assertEqual(pm[0x200], 0x000000, "an unwritten word did not stay zero")
        regs = _regs(out)
        self.assertEqual(regs[R['PC']], 0x0000, "boot did not set PC to 0")
        self.assertEqual(regs[R['AX0']], 0x5A5A, "the booted program did not execute")


if __name__ == "__main__":
    unittest.main()
