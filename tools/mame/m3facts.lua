-- m3facts.lua: the measurements M3 is tested against (docs/analysis/frame-capture.md).
--
-- Boots to GAME.EXE's entry (0x800C4000; one debugger stop there, the only one), then for
-- $CARNEVIL_M3_SECONDS (150) emulated seconds after it:
--   * with $CARNEVIL_M3_STREAM = 1 (default): voodoostream.lua's capture, the write stream and
--     the frames ($CARNEVIL_M3_HELPER: the path of frames_helper.py, or unset for no pixels);
--     the console's UART bytes (a write tap on UARTOUT, physical 0x16000028) to console-bytes.txt;
--   * with $CARNEVIL_M3_EVENTS = 1 (default): breakpoints whose printf actions log, in
--     execution order, to debug.log (fields: c = the CPU's total cycles; registers
--     sign-extended to 64 bits, keep the low 32):
--       M3 SC pc a0 a1 a2 a3 ra sp c     a loader slot called: pc = 0x800C408C + slot
--       M3 SR pc ra sp v0 v1 c           a loader `jr ra` returning into GAME.EXE
--                                        (0x800C4000-0x801A4223): pc of the jr
--       M3 EX cause epc sr c             the general exception vector 0x80000180
--       M3 EJ pc tgt c                   a dispatcher jalr to a GAME.EXE handler (tgt)
--       M3 EK pc c                       the dispatcher's return site after it
--       M3 EH pc c                       a registered game handler's first instruction
--       M3 ERET pc epc c                 the loader's erets (0x80004D64, 0x80004650, 0x80004804)
--       M3 TC pc rec func id c           a task creation's return (0x801491F8, 0x80149474):
--                                        v0, its words +0x24 and +0x18
--       M3 TX cur func c                 a task exit (0x80151B50)
--       M3 SPIN n v tgt c                the end of the scheduler's VBLANK wait (0x80151C84)
--   * with $CARNEVIL_M3_CYCLES = 1: ten stretches of the CPU's instruction trace, at 10, 25,
--     ... 145 s after the entry, each from one periodic callback to the first one at least
--     $CARNEVIL_M3_STRETCH_MS (20) emulated ms later; "M3 CY START k c" and "M3 CY END k c"
--     in debug.log around each, and "M3 CY COUNT k insns game loops" from Lua after counting
--     the trace's instructions (all, those whose pc is in GAME.EXE, and those of them the
--     trace's noloop folded into "(loops for N instructions)" lines); the trace file (in
--     $CARNEVIL_M3_TRACE_DIR, default $CARNEVIL_MAME_OUT) is then removed.
-- Lua's own lines (M3 ENTRY-T, M3 END, M3 COUNTS, M3 ERRORS) are printf'd too, so they are
-- in order. $CARNEVIL_M3_DEBUG = N logs the first N writes the card's tap sees to
-- stream-debug.txt (a diagnostic; not used for the recorded runs).
--
-- Run with -nodrc -debug -debugger none -debuglog -video none (tools/mame/README.md, "M3
-- facts"); the cycles stretches also run with the DRC.
local SECONDS = tonumber(os.getenv("CARNEVIL_M3_SECONDS") or "150")
local STREAM = (os.getenv("CARNEVIL_M3_STREAM") or "1") == "1"
local EVENTS = (os.getenv("CARNEVIL_M3_EVENTS") or "1") == "1"
local CYCLES = os.getenv("CARNEVIL_M3_CYCLES") == "1"
local STRETCH_S = tonumber(os.getenv("CARNEVIL_M3_STRETCH_MS") or "20") / 1000
local SCRIPTS = os.getenv("CARNEVIL_M3_SCRIPTS") or "."
local OUT = os.getenv("CARNEVIL_MAME_OUT") or "."
local TRACE_DIR = os.getenv("CARNEVIL_M3_TRACE_DIR") or OUT   -- the stretches' trace files
local GAME_ENTRY, STUB = 0x800C4000, 0x800C408C
local IN_GAME = "((%s & 0xffffffff) >= 0x800C4000 && (%s & 0xffffffff) < 0x801A4224)"
local LOADER_CODE = {0x80000000, 0x80013000}   -- the loader's code (loader.dis ends 0x80012B54)
-- the game's registered handlers (gamerun.lua's registrations: cpu-int, gt64010-int,
-- fpu-exc, break hooks, break409 exception handlers)
local HANDLERS = {0x800C6030, 0x8013F678, 0x8014FDF0, 0x800C611C, 0x800C4D34, 0x800C4D10,
                  0x800C4CEC, 0x80150860, 0x8014FEF0, 0x800C4DA0, 0x800C4E68, 0x800C47E0,
                  0x80151A70}
-- the dispatcher's calls of game handlers (loader-services.md "Dispatch", "The interrupt
-- loop", "The loader's default interrupt work"): jalr address and its target register
local DISPATCH = {{0x80005168, "v0"}, {0x80005308, "v0"}, {0x80005328, "v0"},
                  {0x800054FC, "v0"}, {0x80005524, "v1"}}
local ERETS = {0x80004D64, 0x80004650, 0x80004804}
local STRETCHES = {10, 25, 40, 55, 70, 85, 100, 115, 130, 145}

local machine = manager.machine
local dbg = machine.debugger
local cpu = machine.devices[":maincpu"]
local prog = cpu.spaces["program"]
local st = {}
for name, entry in pairs(cpu.state) do st[name] = entry end
local function low(entry) return tonumber(tostring(entry):sub(-8), 16) end

local VS = STREAM and dofile(SCRIPTS .. "/voodoostream.lua") or nil
local started, done = false, false
local t0, clock0 = 0, os.time()
local uart
local stretch, stretch_t, stretch_k = nil, 0, 0

local function log(line)
  dbg:command('printf "' .. line .. ' c=%d",totalcycles')
end

local function bp(addr, cond, fmt, args)
  dbg:command(string.format('bpset %X,%s,{printf "%s c=%%d"%s,totalcycles; go}', addr, cond,
                            fmt, args and ("," .. args) or ""))
end

local function arm_events()
  for slot = 0, 0x238, 8 do
    bp(STUB + slot, "1", "M3 SC pc=%08X a0=%08X a1=%08X a2=%08X a3=%08X ra=%08X sp=%08X",
       "pc,a0,a1,a2,a3,ra,sp")
  end
  local n = 0
  for a = LOADER_CODE[1], LOADER_CODE[2] - 4, 4 do
    if prog:read_u32(a & 0x1FFFFFFF) == 0x03E00008 then
      bp(a, string.format(IN_GAME, "ra", "ra"), "M3 SR pc=%08X ra=%08X sp=%08X v0=%08X v1=%08X",
         "pc,ra,sp,v0,v1")
      n = n + 1
    end
  end
  log(string.format("M3 SR-SITES n=%d", n))
  bp(0x80000180, "1", "M3 EX cause=%08X epc=%08X sr=%08X", "cause,epc,sr")
  for _, d in ipairs(DISPATCH) do
    bp(d[1], string.format(IN_GAME, d[2], d[2]), "M3 EJ pc=%08X tgt=%08X", "pc," .. d[2])
    bp(d[1] + 8, "1", "M3 EK pc=%08X", "pc")
  end
  for _, h in ipairs(HANDLERS) do bp(h, "1", "M3 EH pc=%08X", "pc") end
  for _, e in ipairs(ERETS) do bp(e, "1", "M3 ERET pc=%08X epc=%08X", "pc,epc") end
  for _, a in ipairs({0x801491F8, 0x80149474}) do
    bp(a, "1", "M3 TC pc=%08X rec=%08X func=%08X id=%08X",
       "pc,v0,d@((v0 & ffffffff) + 24),d@((v0 & ffffffff) + 18)")
  end
  bp(0x80151B50, "1", "M3 TX cur=%08X func=%08X", "d@801A3118,d@(d@801A3118 + 24)")
  bp(0x80151C84, "1", "M3 SPIN n=%08X v=%X tgt=%X", "d@801A36CC,d@801A2FE8,d@801A36BC")
end

local function now_ps()
  local t = machine.time
  return t.seconds * 1000000000000 + t.attoseconds // 1000000
end

local function arm_uart()
  uart = assert(io.open(OUT .. "/console-bytes.txt", "w"))
  uart:write("# time_ps pc byte: every write of the IOASIC's UARTOUT (physical 0x16000028) "
             .. "from GAME.EXE's entry, from tools/mame/m3facts.lua\n")
  local pcs = cpu.state["PC"]
  UART_TAP = prog:install_write_tap(0x16000028, 0x1600002B, "m3uart", function(off, data, mask)
    uart:write(string.format("%d %08X %02X\n", now_ps(), pcs.value & 0xFFFFFFFF, data & 0xFF))
  end)
end

-- the instruction trace's stretches
-- the trace's instructions: one line each, except that with noloop a loop's repeats are one
-- "(loops for N instructions)" line, counted as N and placed where the last line's pc is
local function count_trace(path)
  local all, game, loops, in_game = 0, 0, 0, false
  for line in io.lines(path) do
    local pc = line:match("^%s*(%x+):")
    if pc then
      all = all + 1
      local v = tonumber(pc:sub(-8), 16)
      in_game = v >= 0x800C4000 and v < 0x801A4224
      if in_game then game = game + 1 end
    else
      local n = tonumber(line:match("%(loops for (%d+) instructions%)") or "0")
      all, loops = all + n, loops + n
      if in_game then game = game + n end
    end
  end
  return all, game, loops
end

local function cycles_step(t)
  if stretch then
    if t - stretch_t >= STRETCH_S then
      dbg:command("trace off,0")
      log(string.format("M3 CY END k=%d", stretch_k))
      local all, game, loops = count_trace(stretch)
      log(string.format("M3 CY COUNT k=%d insns=%d game=%d loops=%d", stretch_k, all, game,
                        loops))
      os.remove(stretch)
      stretch = nil
    end
  elseif stretch_k < #STRETCHES and t >= STRETCHES[stretch_k + 1] then
    stretch_k = stretch_k + 1
    stretch, stretch_t = string.format("%s/cyc-%d.log", TRACE_DIR, stretch_k), t
    log(string.format("M3 CY START k=%d", stretch_k))
    dbg:command(string.format("trace %s,0,noloop", stretch))
  end
end

local function finish()
  done = true
  if stretch then dbg:command("trace off,0"); os.remove(stretch) end
  log(string.format("M3 END t=%.6f", machine.time:as_double()))
  if VS then
    local c = VS.finish()
    log(string.format("M3 COUNTS gt=%d cpu=%d pci=%d dma=%d dma_words=%d done=%d late=%d frames=%d "
                      .. "mismatch=%d fix=%d unmatched_cpu=%d stray=%d chain_cut=%d "
                      .. "notify=%d/%d/%d reinstall=%d", c.gt, c.cpu, c.pci, c.dma, c.dma_words,
                      c.done, c.late, c.frames, c.mismatch, c.fix, c.unmatched_cpu, c.stray,
                      c.chain_cut, c.notify[1],
                      c.notify[2], c.notify[3], c.reinstall))
    log(string.format("M3 ERRORS n=%d first=%s", c.errors, (c.first_error or "-"):gsub("[^%w%p ]", "?"):gsub('"', "'")))
  end
  if uart then uart:close() end
  print(string.format("M3FACTS done, emulated %.3f s, wall %d s", machine.time:as_double(),
                      os.time() - clock0))
  machine:exit()
end

M3FACTS_SUB = emu.register_periodic(function()
  if done then return end
  local ok, err = pcall(function()
    if dbg.execution_state == "stop" then
      if not started and low(st["PC"]) == GAME_ENTRY then
        started = true
        t0 = machine.time:as_double()
        dbg:command("bpclear")
        if EVENTS then arm_events() end
        if VS then VS.arm(now_ps()); arm_uart(); VS.watch() end
        log(string.format("M3 ENTRY-T t=%.6f", t0))
        print(string.format("M3FACTS armed at GAME.EXE entry, emulated %.6f s", t0))
      end
      dbg.execution_state = "run"
    end
    if not started then return end
    local t = machine.time:as_double() - t0
    if CYCLES then cycles_step(t) end
    if t >= SECONDS then finish() end
  end)
  if not ok then
    print("M3FACTS script error: " .. tostring(err))
    done = true
    machine:exit()
  end
end)
dbg:command(string.format("bpset %X", GAME_ENTRY))
print("M3FACTS waiting for GAME.EXE entry")
