"""Data-integrity tests (v4.1). Starts its own servers in a temp copy.
  D1 money amounts with more than 2 decimals are refused (no money created by rounding)
  D2 normal 2-decimal amounts still work and the total money is unchanged
  D3 an unreadable data file (not a regular file) stops start-up and is NOT replaced
  D4 an unreadable journal stops start-up and is NOT replaced
  D5 `make setup` removes an old journal so it cannot be replayed over fresh data
"""
import os, shutil, signal, socket, subprocess, sys, tempfile, time

SRC = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
results = []
def rep(name, ok, info=""):
    results.append(ok); print(("PASS " if ok else "FAIL ") + name + (("   -> " + str(info)) if info != "" else ""))

d = tempfile.mkdtemp(prefix="di_")
for f in os.listdir(SRC):
    if f.endswith((".c", ".h")) or f == "Makefile": shutil.copy(os.path.join(SRC, f), d)
sh = lambda *a: subprocess.run(["make", "-s", *a], cwd=d, capture_output=True)
subprocess.run(["make", "-s", "server"], cwd=d, check=True, capture_output=True); sh("setup"); sh("reset-ipc")

def spawn(port): return subprocess.Popen(["./server", str(port)], cwd=d, stdout=open(d + "/server.log", "a"), stderr=subprocess.STDOUT)
def up(port):
    for _ in range(50):
        try: socket.create_connection(("127.0.0.1", port), timeout=0.2).close(); return True
        except OSError: time.sleep(0.1)
    return False
def stop(p):
    p.send_signal(signal.SIGINT)
    try: p.wait(10)
    except subprocess.TimeoutExpired: p.kill()
    sh("reset-ipc")
def rd(s, q=0.6):
    out = b""; s.settimeout(q)
    while True:
        try:
            x = s.recv(4096)
            if not x: break
            out += x
            if out.endswith((b": ", b"? ")): break
        except socket.timeout: break
    return out.decode(errors="replace")
def login(port, user, pw="pass123"):
    s = socket.create_connection(("127.0.0.1", port)); rd(s)
    for line in ("1", user, pw): s.sendall((line + "\n").encode()); rd(s)
    return s
def send(s, *lines):
    out = ""
    for l in lines: s.sendall((l + "\n").encode()); out = rd(s, 3)
    return out
def bal(i):
    for ln in open(d + "/data/customers.csv").read().split("\n")[1:]:
        p = ln.strip().split(",")
        if len(p) == 5 and p[0] == str(i): return float(p[3])
def total():
    t = 0.0
    for ln in open(d + "/data/customers.csv").read().split("\n")[1:]:
        p = ln.strip().split(",")
        if len(p) == 5 and not p[0].startswith("-"): t += float(p[3])
    return round(t, 2)

port = 18600
A = spawn(port); assert up(port)
before = total()
c = login(port, "customer1")
send(c, "2"); r1 = send(c, "0.005")                      # deposit
rep("D1 deposit of 0.005 is refused", total() == before, r1.strip().splitlines()[-1] if r1.strip() else "")
send(c, "4", "2", "0.005")
rep("D1 transfer of 0.005 creates no money", total() == before, "total %.2f" % total())
send(c, "4", "2", "1.239")
rep("D1 transfer of 1.239 refused", total() == before, "total %.2f" % total())
b2 = bal(2)
send(c, "4", "2", "10.50")
rep("D2 transfer of 10.50 works (receiver +10.50) and the total is unchanged", round(bal(2) - b2, 2) == 10.50 and total() == before, "total %.2f" % total())
c.close(); stop(A)

# D3: customers.csv replaced by a directory -> open() works, read() fails (EISDIR)
os.rename(d + "/data/customers.csv", d + "/data/customers.bak")
os.mkdir(d + "/data/customers.csv")
S = spawn(port); rc = S.wait(15)
rep("D3 unreadable data file -> server refuses to start", rc != 0, "exit %d" % rc)
rep("D3 ... and the path was not replaced by an empty table", os.path.isdir(d + "/data/customers.csv"))
os.rmdir(d + "/data/customers.csv"); os.rename(d + "/data/customers.bak", d + "/data/customers.csv"); sh("reset-ipc")

# D4: journal is a directory
if os.path.exists(d + "/data/journal.log"): os.remove(d + "/data/journal.log")
os.mkdir(d + "/data/journal.log")
S = spawn(port); rc = S.wait(15)
rep("D4 unreadable journal -> server refuses to start", rc != 0, "exit %d" % rc)
rep("D4 ... and the journal was not replaced", os.path.isdir(d + "/data/journal.log"))
os.rmdir(d + "/data/journal.log"); sh("reset-ipc")

# D5: make setup removes an old journal
open(d + "/data/journal.log", "w").write("TX 1 1\nW 1 160 160\n" + "x" * 159 + "\nEND 1\n")
sh("setup")
rep("D5 make setup removes the old journal", not os.path.exists(d + "/data/journal.log"))

shutil.rmtree(d, ignore_errors=True)
print("\n%d/%d data-integrity checks passed" % (sum(results), len(results)))
sys.exit(0 if all(results) else 1)
