"""The DCS sound board's SYNTHESISED responder (the stub in runtime/hw/dcs.c) against
docs/analysis/dcs-handshake.md and the measured exchange, `mame/m2-facts/dcs-trace.txt`.

M5 Task 7 built the REAL DSP+SDRC-driven responder (dcs_host_* in runtime/hw/dcs.c), proven in
tests/test_dcs_board.py through tests/harness/dcs_driver.c. Per the binding Task-7 ruling the
live `carnevil --disk` path still runs this synthesised stub (dcs_ioctl / the COMMANDS table /
the non-draining FIFO) so the 150 s trace is unchanged; Task 9 switches the live path onto the
real board, deletes the stub and re-points DcsReplayTest. These tests therefore still pin the
still-live stub, and stay green, until that switch.

The C runs in tests/harness/hw_driver.c (its top comment lists the commands; `dcsreplay`
replays the trace through the `ioasic:` ioctls at its recorded times). The replay test skips
without the trace; the others use synthetic exchanges.
"""
import unittest

from tests import test_hw
from tests import voodoo_timing as vt
from tests.gamedata import requires_file, work_path
from tests.test_loader import BUF, CALLER_RA, ioctl

SOUNDCTL_W, SOUNDCTL_R, SOUNDOUT, SOUNDSTAT, SOUNDIN, SOUNDIN_W = (
    0x6906, 0x6907, 0x6908, 0x6909, 0x690A, 0x6911)
INTSTAT, INTCTL_W, INTCTL_R = 0x690E, 0x690F, 0x6910
FIFO = 0xB3000000
# hardware-usage.md, "By GAME.EXE's own code": the game's sound FIFO writes in attract mode
FIFO_WRITES = 512
RESET_REPLY_NS = 2027000  # dcs_stub.c, DCS_RESET_REPLY_NS
# The replay's reads where a timing bit is modelled set and recorded clear, and the words taken
# as block data (the 1,230,931 SOUNDOUT writes less 191 command, header and argument words)
EARLY_READS = {"0040": "17978", "0080": "45", "8000": "495782"}
DATA_WORDS = 1230740
# The same for the 600 s capture: 24 more reads with 0x80 recorded clear (the polls right
# after each of the 40 later words that find the board busy) and 11 more with 0x8000 clear
EARLY_READS_600 = {"0040": "17978", "0080": "69", "8000": "495793"}
# The argument words each pinned command was sent with in the trace (dcs-handshake.md, "Which
# replies are rules and which are recorded values"), and its state
PINNED = [(0x55AA, (0xC837,), "entry"), (0x55AA, (0xC837,), "program"),
          (0x55B2, (0xBB44,), "program"), (0x55AE, (0x0100,), "program"),
          (0x55D7, (0x0000, 0xFF00, 0x0000), "program"), (0x00B9, (0xFF7F, 0x8000), "program")]


def read(cmd):
    return [ioctl(4, cmd, BUF), f"dump {BUF:08X} 1"]


def write(cmd, value):
    return [ioctl(4, cmd, value)]


def out_words(*words):
    return [c for w in words for c in write(SOUNDOUT, w)]


def board_reset(at):
    """SOUNDCTL 0 then 1, as the game resets the board (dcs-handshake.md, step 3), from `at` ns,
    then the 0x000A reply read and acknowledged once it is due."""
    return ([f"at {at}"] + write(SOUNDCTL_W, 0) + [f"at {at + 1000000}"] + write(SOUNDCTL_W, 1)
            + [f"at {at + 1000000 + RESET_REPLY_NS}"] + read(SOUNDIN) + write(SOUNDIN_W, 0))


class DcsTest(test_hw.HwTestCase):
    def words(self, out):
        return [d[0] for d in out.dumps()]

    def test_no_reply_without_command(self):
        """At power-on one word of the board's own waits (bit 0x40, measured: the trace's first
        SOUNDSTAT read, 0x00C8); once acknowledged, with no command sent, bit 0x40 stays clear
        and 0x80 set, in SOUNDSTAT and INTSTAT, however long the game polls. The power-on word's
        value was never measured, so reading it stops."""
        polls = [c for t in (1000, 1000000, 30000000, 1000000000)
                 for c in [f"at {t}"] + read(SOUNDSTAT) + read(INTSTAT)]
        out, _ = self.drive(read(SOUNDSTAT) + write(SOUNDIN_W, 0) + polls + ["dcs"])
        stat = self.words(out)
        self.assertEqual(stat[0] & 0xC0, 0xC0)
        for s, i in zip(stat[1::2], stat[2::2]):
            self.assertEqual(s & 0xC0, 0x80, hex(s))
            self.assertEqual(i & 0xC0, 0x80, hex(i))
        self.assertEqual(out.all("dcs")[0][0], "0")
        self.stops([ioctl(4, SOUNDIN, BUF)], "0x690A", "not measured", f"ra 0x{CALLER_RA:08X}")

    def test_unknown_command_stops(self):
        """A word the state machine does not know where a command is expected stops, naming
        the word, the board's state and ra; the same words inside a block are data, taken by
        the block's length, counted, and summed into its reply (followed by 0x000A for a boot
        block: dcs-handshake.md, steps 5 and the replies list)."""
        self.stops(out_words(0x1234), "0x1234", "entry", f"ra 0x{CALLER_RA:08X}")
        self.stops(board_reset(0) + out_words(0x55D4), "0x55D4", "boot",
                   f"ra 0x{CALLER_RA:08X}")
        self.stops(board_reset(0) + out_words(0x002A, 0x9999), "0x9999", "program")
        out, _ = self.drive(board_reset(0) + out_words(0x001A, 0, 1, 1, 0x55D4, 0x1234)
                            + read(SOUNDSTAT) + read(SOUNDIN) + write(SOUNDIN_W, 0)
                            + read(SOUNDIN) + write(SOUNDIN_W, 0) + ["dcs"])
        w = self.words(out)
        self.assertEqual(w[0], 0x000A)
        self.assertEqual(w[1] & 0xC0, 0xC0)
        self.assertEqual(w[2:], [(0x55D4 + 0x1234) & 0xFFFF, 0x000A])
        self.assertEqual(out.all("dcs")[0][:2], ["0", "2"])

    def test_block_rules(self):
        """0x001A takes (end - start + 1) data words with space 1 and twice that with space 0;
        0x55D0 and 0x55D1 take (end - start + 1) words with 32-bit addresses; each is answered
        by the 16-bit sum of its data words. 0x002A gets 0x000C and starts the program state,
        where 0x55D4 gets 0x0223 (recorded constants). A guest-sized length is only a count: a
        block of 2^32 words takes words without a reply; end before start or another space
        stops."""
        prog = (board_reset(0) + out_words(0x001A, 5, 6, 0, 1, 2, 3, 0xFFFF)
                + read(SOUNDIN) + write(SOUNDIN_W, 0) + read(SOUNDIN) + write(SOUNDIN_W, 0)
                + out_words(0x002A) + ["at 10000000"] + read(SOUNDIN) + write(SOUNDIN_W, 0))
        out, _ = self.drive(prog + out_words(0x55D0, 0, 0, 0, 2, 0x8000, 0x8000, 7)
                            + read(SOUNDIN) + write(SOUNDIN_W, 0)
                            + out_words(0x55D1, 1, 0xFFFF, 2, 0, 9, 9)
                            + read(SOUNDIN) + write(SOUNDIN_W, 0)
                            + out_words(0x55D4) + ["at 20000000"] + read(SOUNDIN)
                            + write(SOUNDIN_W, 0) + read(SOUNDSTAT) + ["dcs"])
        w = self.words(out)
        self.assertEqual(w[:-1], [0x000A, 0x0005, 0x000A, 0x000C, 0x0007, 0x0012, 0x0223])
        self.assertEqual(w[-1] & 0x8040, 0x8000)
        self.assertEqual(out.all("dcs")[0][:2], ["0", "9"])
        out, _ = self.drive(prog + out_words(0x55D0, 0, 0, 0xFFFF, 0xFFFF, 1, 2, 3)
                            + read(SOUNDSTAT) + ["dcs"])
        self.assertEqual(self.words(out)[-1] & 0x40, 0)
        self.assertEqual(out.all("dcs")[0][:2], ["0", "7"])
        self.stops(board_reset(0) + out_words(0x001A, 6, 5, 1), "0x001A", "end")
        self.stops(board_reset(0) + out_words(0x001A, 5, 6, 2), "0x001A", "space")
        self.stops(prog + out_words(0x55D1, 0, 9, 0, 8), "0x55D1", "end")

    def test_reply_timing(self):
        """The reset reply appears DCS_RESET_REPLY_NS after the releasing SOUNDCTL write and
        no earlier; a reset drops a waiting word; SOUNDCTL reads back what was written."""
        out, _ = self.drive(read(SOUNDCTL_R) + write(SOUNDCTL_W, 0) + read(SOUNDCTL_R)
                            + read(SOUNDSTAT) + ["at 1000000"] + write(SOUNDCTL_W, 0x10001)
                            + read(SOUNDCTL_R) + [f"at {1000000 + RESET_REPLY_NS - 1}"]
                            + read(SOUNDSTAT) + [f"at {1000000 + RESET_REPLY_NS}"]
                            + read(SOUNDSTAT))
        w = self.words(out)
        self.assertEqual(w[:2], [0x0001, 0x0000])
        self.assertEqual(w[2] & 0xC0, 0x80)
        self.assertEqual(w[3], 0x0001)
        self.assertEqual(w[4] & 0x40, 0)
        self.assertEqual(w[5] & 0xC0, 0xC0)

    def test_fifo_and_ip3(self):
        """The sound FIFO's fill shows in SOUNDSTAT (0x08 empty, 0x10 from half full, 0x20
        full at 512 words) and INTSTAT (0x08 empty); IP3 follows INTCTL bit 0 with an INTSTAT
        bit enabled by the same INTCTL bit: INTCTL 0x4008 raises nothing, 0x4009 raises it
        once, the first FIFO word lowers it. A word to a full FIFO stops."""
        out, _ = self.drive(read(INTSTAT) + write(SOUNDIN_W, 0) + read(INTSTAT)
                            + write(INTCTL_W, 0x4008) + ["dcs"] + write(INTCTL_W, 0x4009)
                            + ["dcs"] + [test_hw.wr(4, FIFO, 0)] + ["dcs"] + read(INTSTAT)
                            + read(SOUNDSTAT) + [test_hw.wr(4, FIFO, 0)] * 255
                            + read(SOUNDSTAT) + [test_hw.wr(4, FIFO, 0)] * 256
                            + read(SOUNDSTAT) + read(INTCTL_R))
        w = self.words(out)
        self.assertEqual(w[:3], [0x20C9, 0x2089, 0x2081])
        self.assertEqual([x & 0x38 for x in w[3:6]], [0x00, 0x10, 0x30])
        self.assertEqual(w[6], 0x4009)
        dcs = out.all("dcs")
        self.assertEqual([d[2:] for d in dcs],
                         [["0", "00000000"], ["1", "00000800"], ["1", "00000000"]])
        self.stops([test_hw.wr(4, FIFO, 0)] * 513, "physical 0x13000000", "full")

    def program(self):
        """Commands bringing the board to its program state with nothing waiting."""
        return (board_reset(0) + out_words(0x002A) + ["at 10000000"] + read(SOUNDIN)
                + write(SOUNDIN_W, 0))

    def test_pinned_arguments(self):
        """The commands whose behaviour the trace shows for one argument pattern only take
        that pattern: with it, as measured (no reply, or for 0x00B9 a word waiting); with any
        other value in any argument, a stop naming the command, the argument, the state and
        ra."""
        for word, args, state in PINNED:
            setup = [] if state == "entry" else self.program()
            with self.subTest(word=hex(word), state=state):
                out, _ = self.drive(setup + out_words(word, *args) + read(SOUNDSTAT) + ["dcs"])
                self.assertEqual(self.words(out)[-1] & 0x40,
                                 0x40 if word in (0x00B9,) or state == "entry" else 0)
                for i in range(len(args)):
                    bad = list(args)
                    bad[i] ^= 0x0001
                    self.stops(setup + out_words(word, *bad[:i + 1]), f"0x{word:04X}",
                               f"0x{bad[i]:04X}", state, f"ra 0x{CALLER_RA:08X}")

    def test_commands_whose_reply_cannot_be_seen(self):
        """The 600 s capture's commands 0x00BB, 0x00B7 and 0x0059, and 0x00B9 sent again, all
        with 0x00B9's arguments (0xFF7F, 0x8000) and always while the word the first 0x00B9
        raised waits unread (dcs-handshake.md, "After 150 s"): taken with every status bit as
        it was, since a reply would change nothing the game reads, and nothing queued; the
        acknowledgement that would show whether they replied stops, naming the command; a
        reset makes the queue known again. Sent with no word waiting, or with other
        arguments, they stop."""
        b9 = out_words(0x00B9, 0xFF7F, 0x8000)
        for word in (0x00BB, 0x00B7, 0x0059, 0x00B9):
            with self.subTest(word=hex(word)):
                out, _ = self.drive(self.program() + b9 + read(SOUNDSTAT) + ["dcs"]
                                    + out_words(word, 0xFF7F, 0x8000) + read(SOUNDSTAT)
                                    + read(INTSTAT) + ["dcs"])
                before, after, intstat = self.words(out)[-3:]
                self.assertEqual(after, before)
                self.assertEqual(before & 0x80C0, 0x80C0)
                self.assertEqual(intstat & 0x40, 0x40)
                self.assertEqual([d[0] for d in out.all("dcs")], ["1", "1"])
                self.stops(self.program() + b9 + out_words(word, 0xFF7F, 0x8000)
                           + write(SOUNDIN_W, 0), "acknowledged", f"0x{word:04X}",
                           f"ra 0x{CALLER_RA:08X}")
                # a reset empties the queue: acknowledgements are known again. After it the
                # read shows the reset's own reply (0x000A), not the word that waited, and
                # once it is acknowledged nothing is queued and bit 0x40 is clear
                out, _ = self.drive(self.program() + b9 + out_words(word, 0xFF7F, 0x8000)
                                    + board_reset(20000000) + ["dcs"] + read(SOUNDSTAT))
                reset_reply, status = self.words(out)[-2:]
                self.assertEqual(reset_reply, 0x000A)
                self.assertEqual(out.all("dcs")[-1][0], "0")
                self.assertEqual(status & 0x40, 0)
                self.stops(self.program() + b9 + out_words(word, 0xFF7F, 0x7FFF), f"0x{word:04X}",
                           "0x7FFF", "program")
        for word in (0x00BB, 0x00B7, 0x0059):
            with self.subTest(word=hex(word), waiting=False):
                self.stops(self.program() + out_words(word, 0xFF7F, 0x8000), f"0x{word:04X}",
                           "no word waiting")

    def test_soundin_read_while_unseen_stops(self):
        """A SOUNDIN read after one of the commands whose reply cannot be seen (0x00B9 sent
        again, 0x00BB, 0x00B7, 0x0059) stops, naming it, even when the word that waits is a
        measured one: which word the board then shows would rest on the replies being read
        in order. Without such a command the waiting word is read (the version, 0x0223)."""
        version = self.program() + out_words(0x55D4) + ["at 20000000"]
        out, _ = self.drive(version + read(SOUNDIN))
        self.assertEqual(self.words(out)[-1], 0x0223)
        for word in (0x00B9, 0x00BB, 0x00B7, 0x0059):
            with self.subTest(word=hex(word)):
                self.stops(version + out_words(word, 0xFF7F, 0x8000) + read(SOUNDIN)[:1],
                           "SOUNDIN", "read", f"0x{word:04X}", f"ra 0x{CALLER_RA:08X}")

    def test_soundctl_measured_values(self):
        """SOUNDCTL takes the values the game wrote in the trace (0x0000, 0x0001, 0x000F);
        another stops naming it."""
        out, _ = self.drive(write(SOUNDCTL_W, 0x000F) + read(SOUNDCTL_R) + write(SOUNDCTL_W, 1)
                            + read(SOUNDCTL_R))
        self.assertEqual(self.words(out), [0x000F, 0x0001])
        self.stops(write(SOUNDCTL_W, 0x0003), "0x0003", "SOUNDCTL", f"ra 0x{CALLER_RA:08X}")

    def test_intctl_enables_limited(self):
        """An INTCTL write (0x690F) with an enable bit outside those the game wrote in the
        trace (0x4000, 0x4008, 0x4009) stops naming the value; the measured values are taken,
        and bit 14, which the dispatcher sets after every exception, is not one the check
        refuses."""
        out, _ = self.drive(write(INTCTL_W, 0x4000) + write(INTCTL_W, 0x0008)
                            + write(INTCTL_W, 0x4009) + read(INTCTL_R))
        self.assertEqual(self.words(out), [0x4009])
        for value in (0x4089, 0x4001 | 0x40, 0x0002):
            with self.subTest(value=hex(value)):
                self.stops(write(INTCTL_W, value), f"0x{value:04X}", "INTCTL",
                           f"ra 0x{CALLER_RA:08X}")


@requires_file("mame", "m2-facts", "dcs-trace.txt")
class DcsReplayTest(test_hw.HwTestCase):
    def test_replays_mame_exchange(self):
        """Every event of the trace at its time (less the entry's, hardware-usage.md's
        convention), with the IP3 handler's 512 sound FIFO writes after its first INTSTAT
        read: every SOUNDCTL, SOUNDIN, INTSTAT and INTCTL result equals the recorded one; in
        every SOUNDSTAT result the state bits (0x38, the FIFO) equal the recorded ones and each
        timing bit (0x40, 0x80, 0x8000) recorded set is modelled set (the model is never slower
        than the board); 0x40 is modelled only while a word is queued; the model raises IP3
        once, at the event just before the recorded interrupt."""
        path = work_path("mame", "m2-facts", "dcs-trace.txt")
        out, _ = self.drive([f"dcsreplay {path} {vt.ENTRY_NS} {FIFO_WRITES}"])
        reads = {r[0]: r[1:] for r in out.all("dcsread")}
        for kind, total in (("6907", 10), ("690A", 112), ("690E", 2), ("6910", 8)):
            with self.subTest(kind=kind):
                self.assertEqual(reads[kind][:2], [str(total), str(total)], reads[kind])
        self.assertEqual(out.all("dcsstate"), [["1679832", "1679832", "0"]])
        for bit, late, early, first in out.all("dcsbit"):
            with self.subTest(bit=bit):
                self.assertEqual(late, "0", f"first at trace line {first}")
                # the reads where the model is earlier than the board (dcs-handshake.md,
                # "Known gaps in the responder"), pinned so a drift in the model shows
                self.assertEqual(early, EARLY_READS[bit])
        self.assertEqual(out.all("dcsorphan"), [["0"]])
        self.assertEqual(out.all("dcsdata"), [[str(DATA_WORDS)]])
        ip3 = out.all("dcsip3")
        self.assertEqual(len(ip3), 1)
        self.assertEqual(out.all("dcsraise"), [[ip3[0][1]]])
        self.assertEqual(len(out.all("dcsfifo")), 1)

    @requires_file("mame", "m2-facts", "dcs-trace-600.txt")
    def test_replays_mame_exchange_600(self):
        """The 600 s capture (dcs-trace-600.txt, the same run options and script with
        CARNEVIL_DCS_SECONDS=600) by the same standard: every result exact, the timing bits
        one-sided, IP3 raised once where MAME took it. Its first 150 s hold the same events as
        dcs-trace.txt; after them the game sends only 0x55AE and the commands 0x00BB, 0x00B7,
        0x0059 and 0x00B9 (40 words) and polls SOUNDSTAT (64 reads, 11 of them with 0x8000
        clear). Early reads and the data-word count pinned for this trace."""
        path = work_path("mame", "m2-facts", "dcs-trace-600.txt")
        out, _ = self.drive([f"dcsreplay {path} {vt.ENTRY_NS} {FIFO_WRITES}"])
        reads = {r[0]: r[1:] for r in out.all("dcsread")}
        for kind, total in (("6907", 10), ("690A", 112), ("690E", 2), ("6910", 8)):
            with self.subTest(kind=kind):
                self.assertEqual(reads[kind][:2], [str(total), str(total)], reads[kind])
        self.assertEqual(out.all("dcsstate"), [["1679896", "1679896", "0"]])
        for bit, late, early, first in out.all("dcsbit"):
            with self.subTest(bit=bit):
                self.assertEqual(late, "0", f"first at trace line {first}")
                self.assertEqual(early, EARLY_READS_600[bit])
        self.assertEqual(out.all("dcsorphan"), [["0"]])
        self.assertEqual(out.all("dcsdata"), [[str(DATA_WORDS)]])
        ip3 = out.all("dcsip3")
        self.assertEqual(len(ip3), 1)
        self.assertEqual(out.all("dcsraise"), [[ip3[0][1]]])


if __name__ == "__main__":
    unittest.main()
