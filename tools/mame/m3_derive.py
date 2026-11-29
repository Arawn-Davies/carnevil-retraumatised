"""Cuts the files of mame/m3-facts/ from the runs' raw outputs (tools/mame/README.md, "M3
facts"; docs/analysis/frame-capture.md gives every format). Standard library only.

    python3 tools/mame/m3_derive.py cycles DEBUG_LOG RUN [DEBUG_LOG RUN ...] > cycles.txt
    python3 tools/mame/m3_derive.py slots DEBUG_LOG > slot-costs.txt
    python3 tools/mame/m3_derive.py pace DEBUG_LOG CONSOLE_BYTES TASKS_TXT > pace.txt
    python3 tools/mame/m3_derive.py frames STREAM FRAMES_TXT FRAMES_ALL OUT_DIR
    python3 tools/mame/m3_derive.py counts STREAM VOODOO_TAP DMA0 [--m0-end-ns N]
    python3 tools/mame/m3_derive.py summary SLOT_COSTS

DEBUG_LOG is the debugger's log of an m3facts.lua run (plain or .gz), CONSOLE_BYTES its
console-bytes.txt, TASKS_TXT mame/m2-facts/tasks.txt (for the task names), STREAM its
voodoo-stream.bin, FRAMES_TXT and FRAMES_ALL its frames.txt and frames-all/ folder,
VOODOO_TAP mame/voodoo-tap/voodoo-tap.txt (M0), DMA0 mame/m2-facts/dma0.txt.
"""
import collections
import gzip
import os
import re
import shutil
import statistics
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import voodoostream  # noqa: E402

GAME_LO, GAME_HI = 0x800C4000, 0x801A4224
STUB = 0x800C408C
FIELD = re.compile(r"(\w+)=(\S+)")


def ns(cycles):
    """The CPU's total cycles as ns since power-on (150 MHz), as m2-facts does."""
    return cycles * 20 // 3


def lines(path):
    opener = gzip.open if path.endswith(".gz") else open
    with opener(path, "rt", encoding="latin-1") as f:
        for line in f:
            if line.startswith("M3 "):
                yield line.split(None, 2)[1], dict(FIELD.findall(line))


def low(text):
    return int(text[-8:], 16)


# --- cycles.txt -------------------------------------------------------------------------------

def cycles(args):
    print("# run k start_cycles end_cycles cycles insns game_insns looped cycles_per_insn: the "
          "instruction trace stretches of m3facts.lua (M3 CY), cycles = the CPU's total cycles "
          "from the trace's start to its end, insns = the instructions the trace holds "
          "(executed), game_insns those with a pc in GAME.EXE (0x800C4000-0x801A4223), looped "
          "those of them the trace's noloop folded into its loop lines")
    for log, run in zip(args[0::2], args[1::2]):
        start, end = {}, {}
        with (gzip.open(log, "rt", encoding="latin-1") if log.endswith(".gz")
              else open(log, encoding="latin-1")) as fh:
            for line in fh:
                m = re.match(r"M3 CY (START|END|COUNT) k=(\d+)(.*) c=(\d+)", line)
                if not m:
                    continue
                k, c = int(m.group(2)), int(m.group(4))
                if m.group(1) == "START":
                    start[k] = c
                elif m.group(1) == "END":
                    end[k] = c
                else:
                    f = dict(FIELD.findall(m.group(3)))
                    n, g, lp = int(f["insns"]), int(f["game"]), int(f["loops"])
                    d = end[k] - start[k]
                    print(f"{run} {k} {start[k]} {end[k]} {d} {n} {g} {lp} {d / n:.6f}")


# --- slot-costs.txt ---------------------------------------------------------------------------

def slot_calls(log):
    """(call, return or None) for every slot call, paired by (ra, sp) innermost first; each
    call: time ns, slot, a0-a3, ra, sp, cycles at the call, and the exceptions taken
    between the call and its return."""
    stack, exc = [], 0
    for kind, f in lines(log):
        if kind == "SC":
            stack.append({"c": int(f["c"]), "slot": low(f["pc"]) - STUB,
                          "a": [low(f[r]) for r in ("a0", "a1", "a2", "a3")],
                          "ra": low(f["ra"]), "sp": low(f["sp"]), "exc": exc})
        elif kind == "SR":
            ra, sp = low(f["ra"]), low(f["sp"])
            for i in range(len(stack) - 1, -1, -1):
                if stack[i]["ra"] == ra and stack[i]["sp"] == sp:
                    call = stack.pop(i)
                    unmatched = stack[i:]
                    del stack[i:]
                    for u in unmatched:
                        yield u, None
                    yield call, (int(f["c"]), exc - call["exc"], low(f["v0"]))
                    break
        elif kind == "EX":
            exc += 1
    for u in stack:
        yield u, None


def slots(args):
    out = sys.stdout
    out.write("# call time_ns slot a0 a1 a2 a3 ra cycles exceptions v0: every loader slot call "
              "GAME.EXE made in the run, in call order (m3facts.lua's M3 SC lines), the cycles "
              "from the call (the slot's jump) to the loader's jr ra into GAME.EXE that returns "
              "from it (M3 SR, paired by ra and sp), the exceptions taken in between (cycles "
              "include them), v0 at the return; a call with no return in the run has cycles, "
              "exceptions and v0 '-'\n")
    out.write("# irq time_ns cause epc handler to_handler from_handler total: every exception "
              "taken (M3 EX at 0x80000180), cause and epc then; for each game handler the "
              "dispatcher called in it (M3 EJ), its address, the cycles from the exception to "
              "the handler's first instruction (M3 EH) and from the handler's return (the "
              "dispatcher's next instruction, M3 EK) to the eret (M3 ERET); total = exception "
              "to eret. A second handler in the same exception gets its own line with the same "
              "time; an exception with no game handler gets handler '-'\n")
    for call, ret in slot_calls(args[0]):
        a = call["a"]
        head = (f"call {ns(call['c'])} 0x{call['slot']:03X} 0x{a[0]:08X} 0x{a[1]:08X} "
                f"0x{a[2]:08X} 0x{a[3]:08X} 0x{call['ra']:08X}")
        if ret is None:
            out.write(head + " - - -\n")
        else:
            out.write(f"{head} {ret[0] - call['c']} {ret[1]} 0x{ret[2]:08X}\n")
    for line in irq_lines(args[0]):
        out.write("irq " + line + "\n")


def irq_lines(log):
    cur = None
    for kind, f in lines(log):
        c = int(f["c"])
        if kind == "EX":
            cur = {"c": c, "cause": low(f["cause"]), "epc": low(f["epc"]), "h": [],
                   "pending": None}
        elif cur is None:
            continue
        elif kind == "EJ":
            cur["pending"] = {"tgt": low(f["tgt"]), "jalr": c}
        elif kind == "EH" and cur["pending"] and low(f["pc"]) == cur["pending"]["tgt"]:
            cur["pending"]["entry"] = c
        elif kind == "EK" and cur["pending"] and "entry" in cur["pending"]:
            cur["pending"]["ret"] = c
            cur["h"].append(cur["pending"])
            cur["pending"] = None
        elif kind == "ERET":
            head = f"{ns(cur['c'])} 0x{cur['cause']:08X} 0x{cur['epc']:08X}"
            if not cur["h"]:
                yield f"{head} - - - {c - cur['c']}"
            for h in cur["h"]:
                yield (f"{head} 0x{h['tgt']:08X} {h['entry'] - cur['c']} {c - h['ret']} "
                       f"{c - cur['c']}")
            cur = None


# --- pace.txt ---------------------------------------------------------------------------------

def pace(args):
    log, uart_path, tasks_path = args
    names = {}
    with open(tasks_path, encoding="ascii") as f:
        for line in f:
            if not line.startswith("#"):
                p = line.split()
                names[p[3]] = p[-1]
    uart = []
    with open(uart_path, encoding="ascii") as f:
        for line in f:
            if not line.startswith("#"):
                uart.append(int(line.split()[2], 16))
    print("# time_ns kind fields, in time order, from one m3facts.lua run (the stream's): "
          "console FD N TEXT, a console write (slot 0x0C0 to fd 0-2) at the call, TEXT its N "
          "bytes from the UARTOUT tap in order, escaped as mame/m2-facts/console.txt; create "
          "RECORD FUNCTION ID NAME at the creation's return (0x801491F8, 0x80149474) and exit "
          "RECORD FUNCTION - NAME at 0x80151B50, as mame/m2-facts/tasks.txt; retrace CAUSE "
          "EPC, each exception with Cause IP6 (the VBLANK line) at the exception vector; spin "
          "N VCOUNT TARGET at the end of each scheduler VBLANK wait (0x80151C84), as "
          "mame/m2-facts/spin.txt")
    at = 0
    for kind, f in lines(log):
        c = int(f["c"])
        if kind == "SC" and low(f["pc"]) - STUB == 0x0C0 and low(f["a0"]) <= 2:
            n = low(f["a2"])
            text = "".join(chr(b) if 0x20 <= b <= 0x7E and b != 0x5C else f"\\x{b:02X}"
                           for b in uart[at:at + n])
            at += n
            print(f"{ns(c)} console 0x{low(f['a0']):X} 0x{n:X} {text}")
        elif kind == "TC" and low(f["rec"]) != 0:
            fn = f"0x{low(f['func']):08X}"
            print(f"{ns(c)} create 0x{low(f['rec']):08X} {fn} 0x{low(f['id']):08X} "
                  f"{names.get(fn, '?')}")
        elif kind == "TX":
            fn = f"0x{low(f['func']):08X}"
            print(f"{ns(c)} exit 0x{low(f['cur']):08X} {fn} - {names.get(fn, '?')}")
        elif kind == "EX" and low(f["cause"]) & 0x4000:
            print(f"{ns(c)} retrace 0x{low(f['cause']):08X} 0x{low(f['epc']):08X}")
        elif kind == "SPIN":
            print(f"{ns(c)} spin 0x{low(f['n']):X} 0x{int(f['v'], 16):X} "
                  f"0x{int(f['tgt'], 16):X}")
    if at != len(uart):
        print(f"# {len(uart) - at} UART bytes after the last console call", file=sys.stderr)


# --- the stream: registers, mode sets, counts -------------------------------------------------

def key_of(off):
    """A raw card offset's counting key: itself below 0x400000 (the registers), else "lfb"
    (0x400000 to 0x7FFFFF) or "tex"."""
    return off if off < 0x400000 else ("lfb" if off < 0x800000 else "tex")


def card_words(path):
    """(time ps, source, raw offset, value, n) of the writes the stream says reached the card,
    in stream order: each CPU store (n = 1), and the DMA records whose destination is the
    card at the chain's start time, word by word into the registers (n = 1) and as one item
    of n words, value None, into the frame buffer or texture memory; and ("frame", ps,
    number) items, (ps, "frame", number, None, 0), at each frame."""
    for r in voodoostream.records(path):
        if r[0] == "cpu":
            yield r[1], "cpu", r[2] - 0x08000000, r[4], 1
        elif r[0] == "dma":
            for count, _src, dst, _nxt, data in r[4]:
                if not 0x08000000 <= dst < 0x09000000:
                    continue
                off, words = dst - 0x08000000, (count + 3) // 4
                if off >= 0x400000 and key_of(off) == key_of(off + 4 * words - 4):
                    yield r[1], "dma", off, None, words
                    continue
                for k in range(words):
                    yield r[1], "dma", off + 4 * k, int.from_bytes(
                        data[4 * k:4 * k + 4], "little"), 1
        elif r[0] == "frame":
            yield r[1], "frame", r[2], None, 0


MODE_REGS = (0x41, 0x42, 0x43, 0x44, 0x45, 0xC0, 0xC1, 0xC2)  # with TMU0's for 0xC0-0xC2


def mode_sets(path):
    """{frame number: frozenset of the draws' mode tuples since the frame before}: a draw is a
    triangleCMD, ftriangleCMD or fastfillCMD write or an LFB write; its tuple is (kind,
    fbzColorPath, fogMode, alphaMode, fbzMode, lfbMode, textureMode, tLOD, tDetail) as the
    stream's writes have left them (frame-capture.md, "The frames")."""
    reg = dict.fromkeys(MODE_REGS, 0)
    cur, sets = set(), {}
    for _ps, src, off, value, _n in card_words(path):
        if src == "frame":
            sets[off] = frozenset(cur)
            cur = set()
            continue
        if off < 0x400000:
            n, chips = (off >> 2) & 0xFF, (off >> 10) & 0xF
            if n in reg and (n < 0xC0 or chips in (0, 2) or (chips & 2)):
                reg[n] = value
            kind = {0x20: "tri", 0x40: "tri", 0x49: "fill"}.get(n)
        elif off < 0x800000:
            kind = "lfb"
        else:
            kind = None
        if kind:
            cur.add((kind,) + tuple(reg[r] for r in MODE_REGS))
    return sets


def frames(args):
    stream, frames_txt, frames_all, out_dir = args
    sets = mode_sets(stream)
    os.makedirs(out_dir, exist_ok=True)
    prev, chosen = None, []
    with open(frames_txt, encoding="ascii") as f:
        for line in f:
            if line.startswith("#"):
                continue
            num, _t, _w, _h, digest = line.split()
            num = int(num)
            # a frame with no draws changes no mode: the set in use stays the last one drawn
            s = sets.get(num) or prev
            if num % 30 == 0 or (prev is not None and s != prev):
                shutil.copyfile(os.path.join(frames_all, digest + ".rgb"),
                                os.path.join(out_dir, f"{num:05d}.rgb"))
                chosen.append(num)
            prev = s
    print(f"{len(chosen)} frames written")


def stream_counts(stream, end_ps):
    """The stream's writes to the card per key_of: (CPU stores before end_ps, CPU stores in
    all, DMA words in all)."""
    cpu_end, cpu_all, dma_all = (collections.Counter() for _ in range(3))
    for ps, src, off, _value, n in card_words(stream):
        if src == "cpu":
            cpu_all[key_of(off)] += 1
            if ps < end_ps:
                cpu_end[key_of(off)] += 1
        elif src == "dma":
            dma_all[key_of(off)] += n
    return cpu_end, cpu_all, dma_all


def m0_counts(tap):
    """M0's CPU writes per key_of (mame/voodoo-tap/voodoo-tap.txt, inside and outside
    GAME.EXE together)."""
    m0 = collections.Counter()
    with open(tap, encoding="ascii") as f:
        for line in f:
            p = line.split()
            if p[0] == "reg" and p[1].startswith("w|"):
                m0[int(p[1].split("|")[1])] += int(p[2])
            elif p[0] == "bulk" and "|w|" in p[1]:
                m0[p[1].split("|")[0]] += int(p[2])
    return m0


def dma0_counts(dma0):
    """M2's DMA words to the card per key_of (mame/m2-facts/dma0.txt's records)."""
    d0 = collections.Counter()
    with open(dma0, encoding="ascii") as f:
        for line in f:
            p = line.split()
            if len(p) > 2 and p[1] == "rec":
                count, dst = int(p[3], 16), int(p[5], 16)
                if 0x08000000 <= dst < 0x09000000:
                    off, words = dst - 0x08000000, (count + 3) // 4
                    if off >= 0x400000 and key_of(off) == key_of(off + 4 * words - 4):
                        d0[key_of(off)] += words
                    else:
                        for k in range(words):
                            d0[key_of(off + 4 * k)] += 1
    return d0


def counts(args):
    stream, tap, dma0 = args[:3]
    m0_end_ns = int(args[args.index("--m0-end-ns") + 1]) if "--m0-end-ns" in args else 90 * 10**9
    cpu_end, cpu_all, dma_all = stream_counts(stream, m0_end_ns * 1000)
    m0, d0 = m0_counts(tap), dma0_counts(dma0)
    print("# key stream_cpu_to_m0_end m0_cpu stream_cpu stream_dma dma0: per raw offset (hex, "
          "< 0x400000) or lfb/tex, writes to the card; stream_cpu_to_m0_end the stream's CPU "
          "stores before M0's end (90 s after power-on), stream_cpu and stream_dma over the "
          "whole stream (150 s after GAME.EXE's entry, dma0.txt's span)")
    keys = set(cpu_end) | set(m0) | set(cpu_all) | set(dma_all) | set(d0)
    for key in sorted(keys, key=lambda k: (isinstance(k, str), k if isinstance(k, int) else 0,
                                           str(k))):
        k = f"0x{key:06X}" if isinstance(key, int) else key
        print(f"{k} {cpu_end[key]} {m0[key]} {cpu_all[key]} {dma_all[key]} {d0[key]}")


def fit(xs, ys):
    """The least-squares line ys = intercept + slope * xs: (slope, intercept, the residuals'
    RMS, the largest absolute residual), or None if xs has fewer than two distinct values."""
    mx, my = statistics.fmean(xs), statistics.fmean(ys)
    sxx = sum((x - mx) ** 2 for x in xs)
    if len(set(xs)) < 2 or sxx == 0:
        return None
    slope = sum((x - mx) * (y - my) for x, y in zip(xs, ys)) / sxx
    icpt = my - slope * mx
    res = [y - icpt - slope * x for x, y in zip(xs, ys)]
    return slope, icpt, statistics.fmean(r * r for r in res) ** 0.5, max(abs(r) for r in res)


def summary(args):
    by = collections.defaultdict(list)
    ih = collections.defaultdict(lambda: ([], []))
    with open(args[0], encoding="ascii") as f:
        for line in f:
            p = line.split()
            if p[0] == "call" and p[8] != "-" and p[9] == "0":
                # ioctl (slot 0x0C8) per request code (a1); close, read and write (0x018,
                # 0x090, 0x0C0) per file descriptor (a0), whose device sets the cost
                key = p[2]
                if p[2] == "0x0C8":
                    key = f"0x0C8/{int(p[4], 16):04X}"
                elif p[2] in ("0x018", "0x090", "0x0C0"):
                    key = f"{p[2]}/fd{int(p[3], 16)}"
                by[key].append(([int(a, 16) for a in p[3:7]], int(p[8])))
            elif p[0] == "irq" and p[4] != "-":
                ih[p[4]][0].append(int(p[5]))
                ih[p[4]][1].append(int(p[6]))
    print("# slot n median min p5 p95 max: cycles per call without an exception inside, from "
          "slot-costs.txt (slot 0x0C8 per request code a1; 0x018, 0x090 and 0x0C0 per fd a0)")
    for key in sorted(by):
        v = sorted(c for _a, c in by[key])
        q = lambda x: v[min(len(v) - 1, int(x * len(v)))]  # noqa: E731
        print(f"{key} {len(v)} {statistics.median(v)} {v[0]} {q(0.05)} {q(0.95)} {v[-1]}")
    print("# fit slot arg n intercept slope rms max_error sd: for a slot whose cycles vary by "
          "more than 10% of the median, the least-squares line cycles = intercept + slope * "
          "arg against the argument (a0 to a3, below 0x01000000, so not an address) that "
          "leaves the smallest RMS residual, its largest residual, and the cycles' own "
          "standard deviation for comparison; arg '-' if no argument varies")
    for key in sorted(by):
        v = [c for _a, c in by[key]]
        if max(v) - min(v) <= 0.1 * statistics.median(v):
            continue
        best = None
        for i in range(4):
            xs = [a[i] for a, _c in by[key]]
            if max(xs) >= 0x01000000:
                continue
            r = fit(xs, v)
            if r and (best is None or r[2] < best[1][2]):
                best = (i, r)
        sd = statistics.pstdev(v)
        if best:
            i, (slope, icpt, rms, err) = best
            print(f"{key} a{i} {len(v)} {icpt:.1f} {slope:.4f} {rms:.1f} {err:.1f} {sd:.1f}")
        else:
            print(f"{key} - {len(v)} - - - - {sd:.1f}")
    print("# handler n median_to min max median_from min max: cycles from the exception to the "
          "game handler's first instruction, and from its return to the eret")
    for h, (a, b) in sorted(ih.items()):
        print(f"{h} {len(a)} {statistics.median(a)} {min(a)} {max(a)} {statistics.median(b)} "
              f"{min(b)} {max(b)}")


COMMANDS = {"cycles": cycles, "slots": slots, "pace": pace, "frames": frames, "counts": counts,
            "summary": summary}

if __name__ == "__main__":
    COMMANDS[sys.argv[1]](sys.argv[2:])
