# Third-party code

This repository is MIT (see `LICENSE`). Where code is adapted from another project, that project's licence travels with it. This note records what is adapted and the rule that keeps the attribution honest.

## MAME's ADSP-2100 core and DCS board (milestone M5)

Finding, read on 2026-11-28 from the first lines of each file on MAME's master branch: all five files below begin with the same two lines.

    // license:BSD-3-Clause
    // copyright-holders:Aaron Giles

The five files are `src/devices/cpu/adsp2100/adsp2100.cpp`, `src/devices/cpu/adsp2100/adsp2100.h`, `src/devices/cpu/adsp2100/2100ops.hxx`, `src/mame/shared/dcs.cpp` and `src/mame/shared/dcs.h`. `adsp2100.cpp` and `dcs.cpp` were read first; the other three were read as the gate for adapting any of their code. None is GPL, so the code can be adapted rather than re-derived from behaviour.

The attribution rule: every C file in this repository that is adapted from one of these MAME files keeps MAME's `// license:BSD-3-Clause` and `// copyright-holders:Aaron Giles` lines at the top, followed by a one-line note in the form `// adapted for carnevil-recomp from <upstream path>`. BSD-3 also requires that the licence text and copyright notice stay with redistributed source, so the adapted files are listed in [the adapted-files manifest](analysis/adapted-files.md), which a test reads.

Files written fresh from MAME's behaviour (the Voodoo and GT64010 rules, for instance) are not adapted and carry no such header; see the README.
