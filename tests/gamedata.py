"""Locate the (never committed) game data for tests that need it."""
import os
import tempfile
import unittest
import zipfile

DEFAULT_WORK = "/Volumes/archive/reincarnevilation/work"

# sound102.u95: the DCS2 ADSP-2115 boot EPROM (carnevil "dcs" region, seattle.cpp). The design's
# measured size is 32 KB; MAME records SHA1 db80aa4a...  It is BYO -- never on the share loose,
# it lives inside the carnevil romset zip -- so a board-ROM test skips when it cannot be found.
SOUND_ROM_NAME = "sound102.u95"
SOUND_ROM_BYTES = 0x8000


def work_dir():
    """Return the game-data work directory, or None if it is not present."""
    path = os.environ.get("CARNEVIL_WORK", DEFAULT_WORK)
    return path if os.path.isdir(path) else None


requires_gamedata = unittest.skipUnless(
    work_dir() is not None,
    "game data not found (set CARNEVIL_WORK or mount the share)",
)


def work_path(*relative):
    """Absolute path of a file under the work directory, or None if it is absent."""
    base = work_dir()
    if base is None:
        return None
    path = os.path.join(base, *relative)
    return path if os.path.exists(path) else None


def requires_file(*relative):
    """Skip a test unless the given file under the work directory exists."""
    rel = "/".join(relative)
    return unittest.skipUnless(
        work_path(*relative) is not None,
        "game data file not found: " + rel + " (set CARNEVIL_WORK or mount the share)",
    )


_sound_rom_cache = {}


def sound_rom():
    """Absolute path to sound102.u95 (the 32 KB DCS boot EPROM), or None if it is absent.

    The EPROM is BYO: it is looked for loose under the work directory first, then extracted (to a
    cached temp file) from a carnevil romset zip found there. The returned file is exactly the
    32 KB the design measured; anything of another size is ignored.
    """
    base = work_dir()
    if base is None:
        return None
    for rel in ((SOUND_ROM_NAME,), ("sound", SOUND_ROM_NAME), ("roms", SOUND_ROM_NAME),
                ("carnevil", SOUND_ROM_NAME)):
        p = work_path(*rel)
        if p and os.path.getsize(p) == SOUND_ROM_BYTES:
            return p
    for name in sorted(os.listdir(base)):
        if not (name.lower().endswith(".zip") and "carnevil" in name.lower()):
            continue
        zip_path = os.path.join(base, name)
        try:
            with zipfile.ZipFile(zip_path) as z:
                for member in z.namelist():
                    if os.path.basename(member).lower() != SOUND_ROM_NAME:
                        continue
                    data = z.read(member)
                    if len(data) != SOUND_ROM_BYTES:
                        continue
                    key = (zip_path, member)
                    if key not in _sound_rom_cache:
                        fd, out = tempfile.mkstemp(suffix="-" + SOUND_ROM_NAME)
                        with os.fdopen(fd, "wb") as f:
                            f.write(data)
                        _sound_rom_cache[key] = out
                    return _sound_rom_cache[key]
        except zipfile.BadZipFile:
            continue
    return None


requires_sound_rom = unittest.skipUnless(
    sound_rom() is not None,
    "sound102.u95 not found (BYO: set CARNEVIL_WORK and add the carnevil romset / the EPROM)",
)
