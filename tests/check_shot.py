"""Läser bilden från "WLC Player --shot" och kontrollerar att varje steg i trappan har ett eget värde tre fjärdedelar ner, under inforutan."""
import sys
data = open(sys.argv[1], "rb").read()
steps = int(sys.argv[2])
magic, size, top, rest = data.split(b"\n", 3)
w, h = map(int, size.split())
if int(top) != 65535:
    sys.exit("Ytan har bara 8 bitar")
row = rest[(h * 3 // 4) * w * 6:]
values = [int.from_bytes(row[(x := (2 * i + 1) * w // (2 * steps)) * 6:x * 6 + 2], "big") for i in range(steps)]
print(values)
if any(b <= a for a, b in zip(values, values[1:])):
    sys.exit("Steg saknas")
