-- voodoostream.lua: the Voodoo write stream and the screen's frames for M3
-- (docs/analysis/frame-capture.md defines both outputs; tools/mame/README.md, "M3 facts").
--
-- Loaded by m3facts.lua, which calls VS.arm(t0_ps) at GAME.EXE's entry and VS.finish() at the
-- end. Everything here runs inside MAME's memory taps and its frame notifier: nothing stops
-- the CPU, so the capture does not change the emulation's timing.
--
--   * CPU stores to physical 0x08000000-0x08FFFFFF (a write tap on the CPU's program space):
--     one CPU record each, at the CPU's own time (MAME's local time inside the interpreter's
--     instruction, exact under -nodrc).
--   * The Voodoo's PCI configuration writes (a write tap on the GT64010's configuration space
--     at the card's function, offsets 0x40000-0x400FF): one PCI record each.
--   * GT64010 DMA channel 0 (a write tap on the GT64010's registers, 0x0C000000-0x0C000FFF,
--     of which 0x830 is the channel's next record and 0x840 its control): at each enable
--     (0x840 with bit 0x1000) the chain is walked from the last 0x830 value and written whole,
--     records and data, as one DMA record, read from RAM at that moment.
--   * Every write that reaches the card from the GT64010's side (a write tap on the GT64010's
--     PCI memory space, 0x08000000-0x08FFFFFF): a CPU store arriving there is matched with its
--     CPU record (a store the card held arrives later and gives a LATE record); every other
--     write is the DMA's, compared word for word with the chain's record data (MAME's DMA
--     reads its source as it goes, so the game can change the data after the enable), and
--     the last word of a chain gives its DONE record, after a FIX record with the words as
--     received wherever they differ.
--   * The screen at every frame (MAME's frame notifier, the primary screen's VBLANK start):
--     a FRAME record, and the visible pixels piped to frames_helper.py, which writes
--     frames.txt and the pixel files.
--
-- The PCI memory space is remapped when the card's BAR or command register is written, which
-- drops a tap there; the tap is installed again at the next configuration write or CPU store
-- after such a write, before any write can reach the card (the game writes the BAR only at
-- start-up). Change notifications of the three spaces are counted and reported.
local VS = {}

local machine = manager.machine
local cpu = machine.devices[":maincpu"]
local prog = cpu.spaces["program"]
local gt = machine.devices[":pci:00.0"]
local pcimem = gt.spaces["memory_space"]
local pcicfg = gt.spaces["configuration_space"]
local screen = machine.screens[":screen"]
local pcstate = cpu.state["PC"]

local OUT = os.getenv("CARNEVIL_MAME_OUT") or "."
local HELPER = os.getenv("CARNEVIL_M3_HELPER")      -- frames_helper.py, or nil: no frames
local FRAMES_DIR = os.getenv("CARNEVIL_M3_FRAMES") or (OUT .. "/frames-all")
local CHAIN_MAX = 100000
local CFG_BASE = 0x40000                           -- the Voodoo's function (BAR0 0x08000000)

-- record types (frame-capture.md)
local T_CPU, T_PCI, T_DMA, T_DONE, T_LATE, T_FRAME, T_END, T_FIX = 1, 2, 3, 4, 5, 6, 7, 8

local f                    -- voodoo-stream.bin
local helper               -- the frames helper's stdin
local taps = {}
local notes = {}
local pci_dirty = false
local counts = {errors = 0, gt = 0, cpu = 0, pci = 0, dma = 0, dma_words = 0, done = 0,
                late = 0, frames = 0, mismatch = 0, fix = 0, unmatched_cpu = 0, stray = 0,
                chain_cut = 0,
                notify = {0, 0, 0}, reinstall = 0}
local pending = nil        -- the last CPU store not yet seen at the card: {addr, value, ps}
local chain = nil          -- the chain being delivered
local dma_next = 0         -- 0x830 as last written

local function now_ps()
  local t = machine.time
  return t.seconds * 1000000000000 + t.attoseconds // 1000000
end

local function rec(type_, len, ps, fmt, ...)
  f:write(string.pack("<I4I4I8" .. fmt, type_, len, ps, ...))
end

-- --- the chain at its enable --------------------------------------------------------------

-- The record's data as little-endian words, padded with zero bytes to a whole word. MAME's
-- read_range reads one value per step of addresses and refuses a step past the range, so a
-- record of one word is read with read_u32.
local function read_data(src, count)
  if (src & 3) == 0 and (count & 3) == 0 then
    if count == 4 then return string.pack("<I4", prog:read_u32(src)) end
    return prog:read_range(src, src + count - 1, 32, 4)
  end
  local parts = {}
  for i = 0, count - 1 do parts[#parts + 1] = string.char(prog:read_u8(src + i)) end
  local s = table.concat(parts)
  return s .. string.rep("\0", (4 - #s % 4) % 4)
end

local function start_chain(ps)
  local head, n, seen, recs = dma_next, 0, {}, {}
  local r = head
  while r ~= 0 and n < CHAIN_MAX and not seen[r] and r < 0x00800000 do
    seen[r] = true
    local count, src, dst, nxt = prog:read_u32(r), prog:read_u32(r + 4), prog:read_u32(r + 8),
                                 prog:read_u32(r + 12)
    n = n + 1
    recs[n] = {count = count & 0xFFFF, src = src, dst = dst, next = nxt,
               data = read_data(src, count & 0xFFFF)}
    r = nxt
  end
  local cut = r ~= 0
  if cut then counts.chain_cut = counts.chain_cut + 1 end
  local body, len = {}, 32
  for i = 1, n do
    local e = recs[i]
    body[#body + 1] = string.pack("<I4I4I4I4", e.count, e.src, e.dst, e.next)
    body[#body + 1] = e.data
    len = len + 16 + #e.data
  end
  -- header: type, length, time, head, records, flags (1: the walk was cut), pad
  f:write(string.pack("<I4I4I8I4I4I4I4", T_DMA, len, ps, head, n, cut and 1 or 0, 0))
  f:write(table.concat(body))
  counts.dma = counts.dma + 1
  -- the words that reach the card: records with a destination in the Voodoo's range (the
  -- game's chains end with a record into RAM, which the card never sees)
  local words, card = 0, {}
  for i = 1, n do
    if recs[i].dst >= 0x08000000 and recs[i].dst < 0x09000000 then
      card[#card + 1] = recs[i]
      words = words + (recs[i].count + 3) // 4
    end
  end
  chain = {head = head, recs = card, at = 1, off = 0, words = words, got = 0, bad = 0,
           first = 0, ps = ps, fix = {}}
  if words == 0 then chain = nil end
end

local function dma_word(addr, data, mask, ps)
  if not chain then counts.stray = counts.stray + 1; return end
  local e = chain.recs[chain.at]
  local want_addr = (e.dst + chain.off) & 0xFFFFFFFC
  local want = string.unpack("<I4", e.data, chain.off + 1)
  if chain.got == 0 then chain.first = ps end
  if want_addr ~= (addr & 0xFFFFFFFC) or ((want ~ data) & mask) ~= 0 then
    chain.bad = chain.bad + 1
    chain.fix[#chain.fix + 1] = string.pack("<I4I4I4I4", chain.got, addr, data, mask)
  end
  chain.got = chain.got + 1
  counts.dma_words = counts.dma_words + 1
  chain.off = chain.off + 4
  if chain.off >= e.count then chain.at, chain.off = chain.at + 1, 0 end
  if chain.got == chain.words then
    if chain.bad > 0 then
      -- the words as the card received them where they differ from the chain's data
      rec(T_FIX, 32 + 16 * chain.bad, ps, "I4I4I4I4", chain.head, chain.bad, 0, 0)
      f:write(table.concat(chain.fix))
      counts.fix = counts.fix + 1
    end
    rec(T_DONE, 40, ps, "I4I4I4I4I8", chain.head, chain.got, chain.bad, 0, chain.first)
    counts.done = counts.done + 1
    counts.mismatch = counts.mismatch + chain.bad
    chain = nil
  end
end

-- --- taps --------------------------------------------------------------------------------

local install_pci

local function on_cpu_store(offset, data, mask)
  if pci_dirty then install_pci() end
  local ps = now_ps()
  local pc = pcstate.value & 0xFFFFFFFF
  rec(T_CPU, 32, ps, "I4I4I4I4", offset, mask, data, pc)
  counts.cpu = counts.cpu + 1
  if pending then counts.unmatched_cpu = counts.unmatched_cpu + 1 end
  pending = {offset & 0x00FFFFFF, data, mask, ps}
end

local DEBUG_N = tonumber(os.getenv("CARNEVIL_M3_DEBUG") or "0")
local dbgf = DEBUG_N > 0 and io.open(OUT .. "/stream-debug.txt", "w") or nil
local function on_card_write(offset, data, mask)
  local ps = now_ps()
  local p = pending
  if dbgf and DEBUG_N > 0 then
    DEBUG_N = DEBUG_N - 1
    dbgf:write(string.format("card %08X %08X %08X %d pending %s\n", offset, data, mask, ps,
      p and string.format("%08X %08X %08X %d", p[1], p[2], p[3], p[4]) or "-"))
    dbgf:flush()
  end
  if p and p[1] == (offset & 0x00FFFFFF) and p[2] == data and p[3] == mask then
    if p[4] ~= ps then
      rec(T_LATE, 32, ps, "I4I4I4I4", offset, mask, data, 0)
      counts.late = counts.late + 1
    end
    pending = nil
    return
  end
  dma_word(offset, data, mask, ps)
end

local function on_config(offset, data, mask)
  if pci_dirty then install_pci() end
  if offset >= CFG_BASE and offset < CFG_BASE + 0x100 then
    local reg = offset - CFG_BASE
    rec(T_PCI, 32, now_ps(), "I4I4I4I4", reg, mask, data, 0)
    counts.pci = counts.pci + 1
    -- the command register and the BARs remap the PCI memory space after this callback
    if reg == 0x04 or (reg >= 0x10 and reg < 0x28) then pci_dirty = true end
  end
end

local function on_gt(offset, data, mask)
  if pci_dirty then install_pci() end
  counts.gt = counts.gt + 1
  if offset == 0x0C000830 then
    dma_next = data
  elseif offset == 0x0C000840 and (data & 0x1000) ~= 0 then
    local ok, err = pcall(start_chain, now_ps())
    if not ok then
      counts.errors = counts.errors + 1
      if not counts.first_error then counts.first_error = tostring(err) end
    end
  end
end

-- A remap may or may not discard the old tap (measured: some survive), and removing one it
-- discarded corrupts MAME's heap. So no tap is removed; each installation has a generation,
-- and only the newest one's calls count (it is installed after the remap, so it is live).
-- The old handles are kept, so that collecting them cannot remove them either.
local old_card_taps = {}
local card_gen = 0
install_pci = function()
  pci_dirty = false
  if taps.card then old_card_taps[#old_card_taps + 1] = taps.card end
  card_gen = card_gen + 1
  local mine = card_gen
  taps.card = pcimem:install_write_tap(0x08000000, 0x08FFFFFF, "m3card" .. mine,
    function(offset, data, mask)
      if mine == card_gen then on_card_write(offset, data, mask) end
    end)
  counts.reinstall = counts.reinstall + 1
end

-- --- frames ------------------------------------------------------------------------------

local closed = false
local function on_frame()
  if closed then return end
  local ps = now_ps()
  local px, w, h = screen:pixels()
  local num = screen:frame_number()
  rec(T_FRAME, 32, ps, "I4I4I4I4", num, w, h, 0)
  counts.frames = counts.frames + 1
  if helper then
    helper:write(string.format("F %d %d %d %d %d\n", num, ps, w, h, #px))
    helper:write(px)
  end
end

-- --- arming and the end ------------------------------------------------------------------

function VS.arm(t0_ps)
  f = assert(io.open(OUT .. "/voodoo-stream.bin", "wb"))
  f:setvbuf("full", 1 << 20)
  -- header: magic, version, header length, entry time, two reserved words
  f:write("CVSTREAM" .. string.pack("<I4I4I8I8", 2, 32, t0_ps, 0))
  if HELPER then
    helper = assert(io.popen("python3 " .. HELPER .. " " .. OUT .. " " .. FRAMES_DIR, "w"))
    helper:setvbuf("full", 1 << 20)
  end
  taps.cpu = prog:install_write_tap(0x08000000, 0x08FFFFFF, "m3cpu", on_cpu_store)
  taps.gt = prog:install_write_tap(0x0C000000, 0x0C000FFF, "m3gt", on_gt)
  taps.cfg = pcicfg:install_write_tap(CFG_BASE, CFG_BASE + 0xFF, "m3cfg", on_config)
  install_pci()
end

-- after every tap of the run is installed (installing a tap notifies a change)
function VS.watch()
  for i, sp in ipairs({prog, pcimem, pcicfg}) do
    notes[i] = sp:add_change_notifier(function() counts.notify[i] = counts.notify[i] + 1 end)
  end
  VS_FRAME_SUB = emu.add_machine_frame_notifier(on_frame)
end

function VS.finish()
  local ps = now_ps()
  -- end: chains started and done, a chain still being delivered (1) or not (0)
  rec(T_END, 32, ps, "I4I4I4I4", counts.dma, counts.done, chain and 1 or 0, 0)
  closed = true
  f:close()
  if helper then helper:close() end
  return counts
end

function VS.counts() return counts end

return VS
