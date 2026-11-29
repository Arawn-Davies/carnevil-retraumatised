"""The DCS2 SDRC ASIC and the board's bank/RAM mapping (runtime/hw/dcs.c), driven through
tests/harness/dcs_driver.c.

Every expected value here is a plain Python restatement of the SDRC rule read from the adapted
MAME source (src/mame/shared/dcs.cpp) -- the register bit layout, sdrc_remap_memory /
sdrc_update_bank_pointers, and the DCS2 2115 map -- computed in the test, never by calling the C.
The board is the set_dram_in_mb(2) configuration: a 2 MB sound DRAM separate from the bootrom.
"""
import hashlib
import os
import shutil
import subprocess
import tempfile
import unittest

from tests import charness

REPO = charness.REPO
HW = os.path.join(REPO, "runtime", "hw")
INCLUDE = os.path.join(REPO, "runtime", "include")
DCS_C = os.path.join(HW, "dcs.c")
CORE_C = os.path.join(HW, "adsp2115.c")
DRIVER = os.path.join(REPO, "tests", "harness", "dcs_driver.c")
CACHE = os.path.join(tempfile.gettempdir(), "carnevil-sdrc-driver")

# constants mirrored from dcs.c / the driver
DRAM_WORDS = 0x100000      # DCS_DRAM_WORDS: 2 MB of 16-bit words
BOOTROM_WORDS = 0x8000     # the driver's bootrom image (8 pages of 4096)


# --- the build (dcs.c + the core + the driver; a sanitized and an unsanitized variant) -------
def build_dcs_driver(sanitize):
    cc = charness._cc()
    flags = list(charness.CFLAGS + charness.RUNTIME_WARNINGS)
    if sanitize:
        flags += list(charness.SANITIZE)
    h = hashlib.sha256()
    st = os.stat(os.path.realpath(cc))
    h.update(f"{os.path.realpath(cc)}\0{st.st_size}\0{st.st_mtime_ns}\0".encode())
    h.update(("\0".join(flags) + ("\0san" if sanitize else "")).encode())
    for path in (DCS_C, CORE_C, DRIVER,
                 os.path.join(HW, "hw.h"), os.path.join(HW, "adsp2115.h"),
                 os.path.join(HW, "adsp2115_ops.h"),
                 os.path.join(INCLUDE, "machine.h"), os.path.join(INCLUDE, "recomp.h")):
        with open(path, "rb") as f:
            h.update(path.encode() + b"\0" + hashlib.sha256(f.read()).digest())
    out = os.path.join(CACHE, h.hexdigest()[:32])
    exe = os.path.join(out, "dcs_driver")
    if os.path.exists(exe):
        return exe
    os.makedirs(CACHE, exist_ok=True)
    tmp = tempfile.mkdtemp(dir=CACHE, prefix="build-")
    try:
        charness._cc_run([cc, *flags, "-I", HW, "-I", INCLUDE, "-I", os.path.dirname(DRIVER),
                          DCS_C, CORE_C, DRIVER, "-o", os.path.join(tmp, "dcs_driver")])
        try:
            os.rename(tmp, out)
        except OSError:
            if not os.path.exists(exe):
                raise
    finally:
        if os.path.isdir(tmp):
            shutil.rmtree(tmp)
    return exe


class Out:
    """The driver's stdout, grouped by line prefix and consumed in order."""
    def __init__(self, lines):
        self.by = {}
        for ln in lines:
            parts = ln.split()
            if parts:
                self.by.setdefault(parts[0], []).append(parts)
        self.i = {}

    def next(self, prefix):
        k = self.i.get(prefix, 0)
        self.i[prefix] = k + 1
        return self.by[prefix][k]


def drive(commands, sanitize=False):
    exe = build_dcs_driver(sanitize)
    res = subprocess.run([exe], input="\n".join(commands) + "\n", capture_output=True,
                         text=True, timeout=120)
    if res.returncode != 0:
        raise AssertionError(f"driver exited {res.returncode}: {res.stderr}")
    return Out(res.stdout.splitlines())


# --- the SDRC register bit layout, restated from dcs.cpp (reg 0480-0482) ---------------------
def reg0(rom_st=0, rom_sz=0, rom_ms=0, rom_pg=0, sm_en=0, sm_bk=0, smode=0):
    return ((rom_st & 3) | ((rom_sz & 1) << 4) | ((rom_ms & 1) << 5) | ((rom_pg & 7) << 7)
            | ((sm_en & 1) << 11) | ((sm_bk & 1) << 12) | ((smode & 7) << 13))


def rom_base(rom_st):     # ROM_ST: 0=0000, 1=3000, 2=3400 (3=none, not mapped)
    return {0: 0x0000, 1: 0x3000, 2: 0x3400}[rom_st]


def rom_size(rom_st, rom_sz):
    return 4096 if (rom_sz == 0 and rom_st != 0) else 1024


def rom_page_base(rom_pg):     # dcs.cpp RAM-based: stride the bootrom in 4096-word pages
    return (rom_pg * 4096) % BOOTROM_WORDS


def dram_base(dm_st):          # DM_ST: 1=0000, 2=3000, 3=3400 (0=none)
    return {1: 0x0000, 2: 0x3000, 3: 0x3400}[dm_st]


def dram_page_base(dm_pg):     # stride the 2 MB DRAM in 1024-word pages, wrapping modulo its size
    return (dm_pg * 1024) % DRAM_WORDS


class SdrcRomMapTest(unittest.TestCase):
    def test_sdrc_rom_map(self):
        """Writing SDRC reg 0 with a ROM page/start/size maps the bootrom page at the restated
        data-space range; a DM read there returns the bootrom word (dcs.cpp sdrc_remap_memory /
        sdrc_update_bank_pointers, RAM-based ROM page)."""
        rom_st, rom_sz, rom_pg = 1, 1, 2       # base 0x3000, 1k window, page 2
        base, pbase = rom_base(rom_st), rom_page_base(rom_pg)
        words = {pbase + 0: 0x1234, pbase + 1: 0x5678, pbase + 0x3ff: 0x9abc}
        cmds = ["reset"]
        cmds += [f"bootrom {i:x} {v:x}" for i, v in words.items()]
        cmds.append(f"sdrcw 0 {reg0(rom_st=rom_st, rom_sz=rom_sz, rom_ms=1, rom_pg=rom_pg, sm_en=1):x}")
        for off in (0, 1, 0x3ff):
            cmds.append(f"rdm {base + off:x}")
        o = drive(cmds)
        self.assertEqual(int(o.next("dm")[2], 16), 0x1234)
        self.assertEqual(int(o.next("dm")[2], 16), 0x5678)
        self.assertEqual(int(o.next("dm")[2], 16), 0x9abc)


class SdrcDramPageTest(unittest.TestCase):
    def test_sdrc_dram_page(self):
        """Setting the DRAM page (reg 2) and the DM start (reg 1) maps 1 KB of DRAM at the
        restated base; writes land at the right 2 MB offset and read back (dcs.cpp DRAM page)."""
        dm_st, dm_pg = 2, 5                    # base 0x3000, page 5
        base, pbase = dram_base(dm_st), dram_page_base(dm_pg)
        cmds = ["reset",
                f"sdrcw 0 {reg0(sm_en=1):x}",  # SRAM enabled so the bank pointers move
                f"sdrcw 2 {dm_pg:x}",          # DM_PG
                f"sdrcw 1 {dm_st:x}"]          # DM_ST
        payload = {0: 0xdead, 1: 0xbeef, 0x3ff: 0xf00d}
        for off, v in payload.items():
            cmds.append(f"wdm {base + off:x} {v:x}")
        for off in payload:                    # the word landed at the 2 MB offset
            cmds.append(f"getdram {pbase + off:x}")
        for off in payload:                    # and reads back through the map
            cmds.append(f"rdm {base + off:x}")
        o = drive(cmds)
        for off, v in payload.items():
            self.assertEqual(int(o.next("dram")[2], 16), v,
                             f"DRAM offset {pbase + off:#x} should hold {v:#x}")
        for off, v in payload.items():
            self.assertEqual(int(o.next("dm")[2], 16), v)


class SdrcBankPointersTest(unittest.TestCase):
    def test_sdrc_bank_pointers(self):
        """A bank-pointer change (reg 0 bits 0x0380 = ROM_PG) repoints the ROM-page bank; a DM
        read there follows the new bootrom page (dcs.cpp sdrc_update_bank_pointers, reached by the
        0x0380 arm of sdrc_w without a remap)."""
        rom_st, rom_sz = 1, 1
        base = rom_base(rom_st)
        p2, p3 = rom_page_base(2), rom_page_base(3)
        self.assertNotEqual(p2, p3)
        r2 = reg0(rom_st=rom_st, rom_sz=rom_sz, rom_ms=1, rom_pg=2, sm_en=1)
        r3 = reg0(rom_st=rom_st, rom_sz=rom_sz, rom_ms=1, rom_pg=3, sm_en=1)
        self.assertEqual((r2 ^ r3) & 0x1833, 0, "a ROM_PG change must not touch the remap bits")
        self.assertTrue((r2 ^ r3) & 0x0380, "a ROM_PG change is in the bank-pointer bits")
        o = drive(["reset",
                   f"bootrom {p2:x} aaaa", f"bootrom {p3:x} 5555",
                   f"sdrcw 0 {r2:x}", f"rdm {base:x}",
                   f"sdrcw 0 {r3:x}", f"rdm {base:x}"])
        self.assertEqual(int(o.next("dm")[2], 16), 0xaaaa)   # page 2
        self.assertEqual(int(o.next("dm")[2], 16), 0x5555)   # repointed to page 3


class DramSizeTest(unittest.TestCase):
    def test_dram_size(self):
        """The DRAM is exactly 2 MB; a page whose base runs past it wraps modulo the 2 MB (as
        dcs.cpp's %m_sounddata_words), and a data read of an address the SDRC map does not model
        stops, named (the runtime-never-guesses rule)."""
        # exactly 2 MB
        o = drive(["dramwords"])
        self.assertEqual(int(o.next("dramwords")[1], 16), DRAM_WORDS)

        # a page base beyond 2 MB wraps: page 0x400 -> 0x400*1024 == 0x100000 == DRAM_WORDS -> 0
        dm_pg = 0x400
        self.assertEqual(dm_pg * 1024, DRAM_WORDS, "this page's raw base is exactly 2 MB")
        self.assertEqual(dram_page_base(dm_pg), 0, "so it wraps to offset 0")
        o = drive(["reset",
                   f"sdrcw 0 {reg0(sm_en=1):x}",
                   f"sdrcw 2 {dm_pg:x}",
                   "sdrcw 1 1",            # DM_ST=1 -> base 0x0000
                   "wdm 0 cafe",
                   "getdram 0",
                   "getfault"])
        self.assertEqual(int(o.next("dram")[2], 16), 0xcafe)
        self.assertEqual(o.next("fault")[1], "0", "a wrapped (in-range) access must not fault")

        # an unmapped data address stops, named
        o = drive(["reset", "rdm 3000", "getfault"])
        fault = o.next("fault")
        self.assertEqual(fault[1], "1", "a read with no bank mapped must fault")
        self.assertIn("unmodelled", " ".join(fault[2:]))


if __name__ == "__main__":
    unittest.main()
