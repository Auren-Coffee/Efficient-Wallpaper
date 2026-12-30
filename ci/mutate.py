"""Mutation-fuzz the reflow executable. usage: mutate.py BIN SEEDS OUTDIR SECONDS"""
import glob, os, random, subprocess, sys, time

binary, seeds, out, seconds = sys.argv[1], sys.argv[2], sys.argv[3], int(sys.argv[4])
corpus = [open(p, "rb").read() for p in glob.glob(f"{seeds}/*.pdf")]
corpus = [c for c in corpus if c]
TOKENS = [b"-1", b"0", b"999999999", b"1e38", b"[]", b"<<>>", b"null", b"0 0 R"]

def mutate(data):
    d = bytearray(data)
    for _ in range(random.randint(1, 8)):
        i = random.randrange(len(d))
        op = random.randrange(4)
        if op == 0:
            d[i] ^= 1 << random.randrange(8)
        elif op == 1:
            d[i:i] = random.choice(TOKENS)
        elif op == 2:
            del d[i:i + random.randint(1, 40)]
        else:
            d[i:i] = d[i:i + random.randint(1, 200)]
        if not d:
            d = bytearray(data)
    return bytes(d)

end, runs, found = time.time() + seconds, 0, 0
os.makedirs(out, exist_ok=True)
while time.time() < end and found < 50:
    case = f"{out}/current.pdf"
    open(case, "wb").write(mutate(random.choice(corpus)))
    flags = random.choice([[], ["--scan"], ["--no-scan"], ["--hide-figures"], ["--keep-headers"]])
    runs += 1
    try:
        r = subprocess.run([binary, case, f"{out}/current.html", *flags], capture_output=True, timeout=60)
        # 99 = sanitizer report, negative = killed by a signal; 0 and 1 are normal outcomes
        bad, log = r.returncode == 99 or r.returncode < 0, r.stderr
    except subprocess.TimeoutExpired:
        bad, log = True, b"timeout after 60 s"
    if bad:
        found += 1
        os.replace(case, f"{out}/reflow-{found}.pdf")
        open(f"{out}/reflow-{found}.log", "wb").write(f"flags: {flags}\n".encode() + log[-20000:])
for f in ("current.pdf", "current.html"):
    if os.path.exists(f"{out}/{f}"):
        os.remove(f"{out}/{f}")
print(f"{runs} runs, {found} findings")
sys.exit(1 if found else 0)
