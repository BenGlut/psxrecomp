#!/usr/bin/env python3
"""strspn and strcspn of the bundled OpenBIOS give the length of the run at the START of the string (their code is run here, word by word)."""
import pathlib
import random
import struct
import unittest

ROM = (pathlib.Path(__file__).resolve().parents[2] / "bios" / "openbios.bin").read_bytes()
TABLE = 0x22620                                                          # the A0 table in the image
M = 0xFFFFFFFF


def run(entry, *strings):
    mem, reg, base = {}, [0] * 32, 0x1000
    for i, text in enumerate(strings):
        reg[4 + i] = base
        for k, c in enumerate(text + b"\0"):
            mem[base + k] = c
        base += 0x1000
    reg[31], pc, npc = 0xDEAD0000, entry, entry + 4
    for _ in range(100000):
        if pc == reg[31]:
            return reg[2]
        x = struct.unpack_from("<I", ROM, pc & 0x7FFFF)[0]
        op, rs, rt, rd, imm = x >> 26, x >> 21 & 31, x >> 16 & 31, x >> 11 & 31, (x & 0xFFFF ^ 0x8000) - 0x8000
        after = npc + 4
        if op == 0 and x & 63 in (0x21, 0x25):                            # addu, or
            reg[rd] = (reg[rs] + reg[rt] if x & 63 == 0x21 else reg[rs] | reg[rt]) & M
        elif op == 0 and x & 63 == 0x2B:
            reg[rd] = int(reg[rs] < reg[rt])
        elif op == 0 and x & 63 == 8:
            after = reg[rs]
        elif op == 9:
            reg[rt] = (reg[rs] + imm) & M
        elif op == 0x20:
            reg[rt] = (mem[reg[rs] + imm] ^ 0x80) - 0x80 & M
        elif op in (4, 5):
            after = npc + 4 * imm if (reg[rs] == reg[rt]) == (op == 4) else after
        elif x:
            raise AssertionError("instruction %08X at %08X" % (x, pc))
        reg[0], pc, npc = 0, npc, after
    raise AssertionError("did not return")


def entry(n):
    return struct.unpack_from("<I", ROM, TABLE + 4 * n)[0]


class OpenBiosStrings(unittest.TestCase):
    def check(self, text, chars):
        span = next((i for i, c in enumerate(text) if c not in chars), len(text))
        cspan = next((i for i, c in enumerate(text) if c in chars), len(text))
        self.assertEqual((run(entry(0x21), text, chars), run(entry(0x22), text, chars)), (span, cspan), (text, chars))

    def test_first_word(self):
        self.check(b"DATA TO MEMORY CARD", b" \n")                       # the longest word is not the first one
        self.check(b"  A    B", b" ")

    def test_random(self):
        rng = random.Random(1)
        for _ in range(2000):
            self.check(bytes(rng.choice(b"AB \n\xe9") for _ in range(rng.randrange(12))), bytes(rng.choice(b"AB \n\xe9") for _ in range(rng.randrange(4))))

    def test_word_sum(self):
        # a save state carries this sum (boot_state.c, "bios"): with another one the states that players have are refused
        self.assertEqual(sum(struct.unpack("<131072I", ROM)) & M, 0xC4DAF192)


if __name__ == "__main__":
    unittest.main()
