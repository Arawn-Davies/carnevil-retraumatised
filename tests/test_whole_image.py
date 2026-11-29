"""The real GAME.EXE through recomp.recompile and `make linkcheck` (game data and `cc`).

The generated C goes to a temporary folder, never to the repository. Recompiling takes about
2 s and `make linkcheck` about 5 s on the Mac (10 cores), so neither test is gated behind
CARNEVIL_SLOW.
"""
import filecmp
import os
import re
import shutil
import subprocess
import tempfile
import unittest

from carnevil_tools import exe, functions, recomp
from tests import charness
from tests.gamedata import requires_file, work_path
from tests.test_recomp import _make, linkcheck

COMMITTED = os.path.join(charness.REPO, "config", "game.functions.toml")
FUNCTIONS_MD = os.path.join(charness.REPO, "docs", "analysis", "functions.md")


def documented_unresolved_jr():
    """The count in the heading "Unresolved indirect jumps (N)" of docs/analysis/functions.md:
    the `jr`s neither the analysis nor the manual file resolves, left to rt_jump."""
    with open(FUNCTIONS_MD, encoding="utf-8") as f:
        found = re.findall(r"^## Unresolved indirect jumps \((\d+)\)$", f.read(), re.M)
    if len(found) != 1:
        raise AssertionError("functions.md has no single 'Unresolved indirect jumps (N)' heading")
    return int(found[0])


@requires_file("part0_files", "GAME.EXE")
class WholeImageTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.image = exe.load_exe(work_path("part0_files", "GAME.EXE"))
        cls.analysis = functions.read_toml(COMMITTED)
        cls.tmp = tempfile.mkdtemp()
        cls.gen = os.path.join(cls.tmp, "generated")
        cls.manifest = recomp.recompile(cls.image, cls.analysis, cls.gen)

    @classmethod
    def tearDownClass(cls):
        shutil.rmtree(cls.tmp)

    def test_whole_image_recompiles(self):
        m = self.manifest
        self.assertEqual(m.exe_sha256, exe.GAME_EXE_SHA256)
        self.assertEqual(m.functions, len(self.analysis.functions))
        self.assertEqual(m.files, -(-m.functions // recomp.FUNCTIONS_PER_FILE))
        self.assertEqual(m.stubs, sum(f.sources == {"stub"} for f in self.analysis.functions))
        self.assertEqual(m.interpreted, len(self.analysis.interpreted))
        self.assertEqual(m.jump_tables, len(self.analysis.jump_tables))
        self.assertEqual(m.unresolved_jr, documented_unresolved_jr())
        self.assertEqual(sorted(os.listdir(self.gen)),
                         sorted(["funcs.h", "func_table.c", "manifest.toml"]
                                + ["funcs_%03d.c" % k for k in range(m.files)]))

    def test_no_interpreted_functions(self):
        """With the task switch's three transfers as host-switch points, nothing is left to
        the interpreter: the yield 0x80151AC0, the exit 0x80151B50 and the scheduler
        0x80151BC0 are recompiled functions in the lookup, and rt_switch_kind knows the three
        points."""
        self.assertEqual(self.manifest.interpreted, 0)
        self.assertEqual(self.analysis.interpreted, [])
        with open(os.path.join(self.gen, "func_table.c"), encoding="utf-8") as f:
            table = f.read()
        lookup = dict(re.findall(r"\{0x([0-9A-F]{8})u, (fn_[0-9A-F]{8})\}", table))
        for addr in ("80151AC0", "80151B50", "80151BC0"):
            self.assertEqual(lookup.get(addr), "fn_" + addr)
        self.assertEqual(re.findall(r"\{0x([0-9A-F]{8})u, (RT_SWITCH_[A-Z]+)\}", table),
                         [("80151B48", "RT_SWITCH_YIELD"), ("80151B78", "RT_SWITCH_EXIT"),
                          ("80151E88", "RT_SWITCH_RESUME")])
        bodies = ""
        for name in sorted(os.listdir(self.gen)):
            if name.startswith("funcs_"):
                with open(os.path.join(self.gen, name), encoding="utf-8") as f:
                    bodies += f.read()
        self.assertNotIn("interp_run(", bodies)

    def test_recompile_is_deterministic(self):
        again = os.path.join(self.tmp, "again")
        recomp.recompile(self.image, self.analysis, again)
        names = sorted(os.listdir(self.gen))
        self.assertEqual(sorted(os.listdir(again)), names)
        match, mismatch, errors = filecmp.cmpfiles(self.gen, again, names, shallow=False)
        self.assertEqual((mismatch, errors), ([], []))
        shutil.rmtree(again)

    def test_whole_image_compiles_and_links(self):
        make = _make()
        build = os.path.join(self.tmp, "build")
        res = linkcheck(make, self.gen, build)
        self.assertEqual(res.returncode, 0, res.stdout[-4000:] + res.stderr[-4000:])
        stub = os.path.join(build, "game_stub")
        self.assertTrue(os.path.isfile(stub))
        self.assertNotIn("ndefined", res.stdout + res.stderr)
        # every symbol the program still imports comes from the C library
        nm = subprocess.run(["nm", "-u", stub], capture_output=True, text=True)
        self.assertEqual(nm.returncode, 0, nm.stderr)
        ours = [s for s in nm.stdout.split()
                if re.match(r"_?(fn_|rt_|bus_|interp_|recomp_)", s)]
        self.assertEqual(ours, [])


RUNTIME = os.path.join(charness.REPO, "runtime")
# The layer of each folder under runtime/ (machine.h's top comment): runtime/include holds
# core's interface, so it is core's.
LAYER = {"core": "core", "include": "core", "hw": "hw", "loader": "loader"}
# What each layer must not include.
FORBIDDEN = {"core": {"hw", "loader"}, "hw": {"loader"}, "loader": set()}
# The helpers runtime/include/le.h holds, which no other file defines again (M2 review M5).
LE_HELPERS = ("get32", "put32", "word_at", "hex")


def runtime_sources():
    """(path relative to runtime/, text) of every .c and .h file under runtime/."""
    for folder, _dirs, names in sorted(os.walk(RUNTIME)):
        for name in sorted(names):
            if name.endswith((".c", ".h")):
                path = os.path.join(folder, name)
                with open(path, encoding="utf-8") as f:
                    yield os.path.relpath(path, RUNTIME), f.read()


def function_bodies(text):
    """(name, body) of each function definition in the runtime's style: a header line ending
    in ")", then "{" and "}" alone at the start of their lines."""
    for m in re.finditer(r"^[A-Za-z_][^\n;]*?\b(\w+)\([^;{]*\)\n\{\n(.*?)^\}", text, re.M | re.S):
        yield m.group(1), m.group(2)


def layering_violations():
    """Each break of the layering rule (machine.h's top comment) and each private copy of a
    shared helper or stop wrapper, as one line."""
    found = []
    for rel, text in runtime_sources():
        layer = LAYER.get(rel.split(os.sep)[0])
        here = os.path.dirname(os.path.join(RUNTIME, rel))
        for inc in re.findall(r'^#include "([^"]+)"', text, re.M):
            path = os.path.join(here, inc)
            if not os.path.exists(path):
                path = os.path.join(RUNTIME, "include", inc)
            target = LAYER.get(os.path.relpath(os.path.normpath(path), RUNTIME).split(os.sep)[0])
            if layer in FORBIDDEN and target in FORBIDDEN[layer]:
                found.append(f"{rel}: a {layer} file includes {inc} ({target})")
        if rel != os.path.join("include", "le.h"):
            for name, _body in function_bodies(text):
                if name in LE_HELPERS:
                    found.append(f"{rel}: defines its own {name} (runtime/include/le.h has it)")
        if rel != os.path.join("core", "exc.c"):
            for name, body in function_bodies(text):
                if "va_start" in body and re.search(r"\brt_stop\(", body):
                    found.append(f"{rel}: {name} formats its own message for rt_stop (a private "
                                 "stop wrapper: rt_stopv in recomp.h does that)")
    return found


class LayeringTest(unittest.TestCase):
    def test_layering(self):
        """runtime/core (with runtime/include) includes nothing from runtime/hw or
        runtime/loader, runtime/hw nothing from runtime/loader; the little-endian and hex
        helpers are defined only in le.h, and no file but exc.c formats a stop message itself
        for rt_stop (M2 review M5 and M6)."""
        self.assertTrue(list(runtime_sources()), "the scan found no source files under runtime/")
        found = layering_violations()
        self.assertEqual(found, [], "\n" + "\n".join(found))


MANIFEST = os.path.join(charness.REPO, "docs", "analysis", "adapted-files.md")
THIRD_PARTY = os.path.join(charness.REPO, "docs", "third-party.md")
LICENSE_LINE = "// license:BSD-3-Clause"
HOLDER_LINE = "// copyright-holders:Aaron Giles"


def adapted_files():
    """The files the manifest lists: one backticked repo-relative path per line that starts
    with '- `' (the manifest's prose never starts a line that way)."""
    with open(MANIFEST, encoding="utf-8") as f:
        return re.findall(r"^- `([^`]+)`", f.read(), re.M)


def header_attributed(top):
    """True when `top` (the first lines of a file) carries MAME's BSD-3 licence line, the
    copyright-holders line and an 'adapted ... from <upstream>' line. The one predicate used by
    the file check below and proven on its own by test_header_predicate."""
    return (LICENSE_LINE in top and HOLDER_LINE in top
            and any(re.match(r"//\s*adapted .* from \S+", ln) for ln in top))


class AdaptedFilesTest(unittest.TestCase):
    def test_adapted_files_attributed(self):
        """The licence note and the adapted-files manifest exist and state the BSD-3 rule, and
        every C file the manifest lists begins with MAME's licence and copyright-holders lines
        and an 'adapted ... from <upstream>' line (M5 task 0)."""
        for path in (THIRD_PARTY, MANIFEST):
            self.assertTrue(os.path.isfile(path), f"{path} is missing")
        with open(THIRD_PARTY, encoding="utf-8") as f:
            note = f.read()
        with open(MANIFEST, encoding="utf-8") as f:
            manifest = f.read()
        for text, name in ((note, "third-party.md"), (manifest, "adapted-files.md")):
            self.assertIn("BSD-3-Clause", text, f"{name} does not record the BSD-3 licence")
            self.assertIn("Aaron Giles", text, f"{name} does not name the copyright holder")
        self.assertIn("adapted for carnevil-recomp from", manifest)
        bad = []
        for rel in adapted_files():
            with open(os.path.join(charness.REPO, rel), encoding="utf-8") as f:
                top = f.read(600).splitlines()[:8]
            if not header_attributed(top):
                bad.append(rel)
        self.assertEqual(bad, [], "adapted files missing the MAME header or adapted-from line")

    def test_header_predicate(self):
        """The header predicate proven directly against a synthetic good and bad header, so the
        check above is not vacuously true now that real adapted files exist (carried M5 task-0
        review minor)."""
        good = [LICENSE_LINE, HOLDER_LINE,
                "// adapted for carnevil-recomp from src/devices/cpu/adsp2100/adsp2100.cpp",
                "#include <stdint.h>"]
        self.assertTrue(header_attributed(good))
        self.assertFalse(header_attributed(good[:2] + ["#include <stdint.h>"]),
                         "a header with no 'adapted ... from <path>' line must fail")
        self.assertFalse(header_attributed([good[0], good[2]]),
                         "a header missing the copyright-holders line must fail")
        self.assertFalse(header_attributed(good[1:]),
                         "a header missing the licence line must fail")
        self.assertFalse(header_attributed([good[0], good[1], "// adapted from"]),
                         "an 'adapted' line with no source path must fail")


if __name__ == "__main__":
    unittest.main()
