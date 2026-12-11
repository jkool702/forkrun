import sys

# W4 CPU-consuming payload (stdin mode): burn ~1200-iter arithmetic per
# record, echo input unchanged. Deterministic output == input.
d = sys.stdin.buffer.read()
for _line in d.splitlines():
    s = 0
    for i in range(300):
        s += i * i
sys.stdout.buffer.write(d)
