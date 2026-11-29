# Adapted files

Files in this repository adapted from MAME (BSD-3-Clause, copyright holder Aaron Giles). The rule, stated in [third-party.md](../third-party.md): each listed file begins with `// license:BSD-3-Clause`, `// copyright-holders:Aaron Giles`, and a line of the form `// adapted for carnevil-recomp from <upstream path>`. The test `test_adapted_files_attributed` reads this list and checks each file's header.

A file is listed as a line that starts with a dash, a space and the repo-relative path in backticks. Later tasks append theirs below.

## M5 Task 2 — the ADSP-2115 CPU core

Adapted from MAME's ADSP-21xx device (`src/devices/cpu/adsp2100/`), configured for the ADSP-2115 only:

- `runtime/hw/adsp2115.h` (from `adsp2100.h`)
- `runtime/hw/adsp2115.c` (from `adsp2100.cpp`)
- `runtime/hw/adsp2115_ops.h` (from `2100ops.hxx`)

## M5 Task 5 — the SDRC ASIC and the DCS2 bank/RAM mapping

Adapted (portions) from MAME's DCS board device (`src/mame/shared/dcs.cpp`): the SDRC register bit layout, `sdrc_w` / `sdrc_r`, `sdrc_remap_memory` / `sdrc_update_bank_pointers`, and the DCS2 2115 ROM-page / DRAM-page / SRAM map. The file's host-latch responder (the M3 code above the SDRC section) is the project's own, so the header says "portions adapted".

- `runtime/hw/dcs.c` (from `dcs.cpp`; renamed from `dcs_stub.c`)

## M5 Task 6 — booting the real `sound102.u95` EPROM

Adapted from MAME's `dcs_audio_device::dcs_boot` (the `REV_DCS2` arm) in `src/mame/shared/dcs.cpp`: `dcs_boot` reads the SDRC-selected bootrom page, converts it 16→8 bit and `adsp2115_load_boot_data`s it into internal PM. The EPROM byte→word layout (`dcs_load_bootrom`) follows the carnevil `ROM_REGION16_LE( 0x10000, "dcs" )` + `ROM_LOAD16_BYTE( "sound102.u95", … )` in `src/mame/williams/seattle.cpp`, and the host-command poll offset `0x0af7` is that driver's `set_polling_offset`. Added to `runtime/hw/dcs.c` (already listed above).
