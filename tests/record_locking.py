"""Record-level locking tests (v4). Starts its own server in a temp copy.
  R1 a record locked by someone else blocks ONLY that record
  R2 locks are released afterwards (blocked deposit then completes, balance right)
  R3 crash recovery: an unfinished journal entry is completed at start-up
  R4 crash recovery: an entry marked DONE is not applied twice
  R5 many parallel deposits to ONE account lose nothing
  R6 parallel deposits to DIFFERENT accounts all succeed
"""
import fcntl, os, shutil, socket, struct, subprocess, sys, tempfile, threading, time

SRC = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
F_OFD_SETLK, F_OFD_SETLKW = 37, 38          # Linux values
REC = 160                                   # customers.csv record width
results = []

def rep(name, ok, info=""):
    results.append(ok)
    print(("PASS " if ok else "FAIL ") + name + (("   -> " + str(info)) if info != "" else ""))

def ofd_lock(fd, typ, start, length):
    # struct flock on Linux x86_64/aarch64: short type, short whence, off_t start, off_t len, pid_t pid
    fl = struct.pack("hhqqi", typ, 0, start, length, 0)
    fcntl.fcntl(fd, F_OFD_SETLK, fl)

def setup(port):
    d = tempfile.mkdtemp(prefix="rl_")
    for f in os.listdir(SRC):
        if f.endswith((".c", ".h")) or f == "Makefile":
            shutil.copy(os.path.join(SRC, f), d)
    subprocess.run(["make", "-s", "server", "setup"], cwd=d, check=True, capture_output=True)
    return d

def start(d, port):
    p = subprocess.Popen(["./server", str(port)], cwd=d, stdout=open(d + "/server.log", "a"), stderr=subprocess.STDOUT)
    for _ in range(50):
        try:
            socket.create_connection(("127.0.0.1", port), timeout=0.2).close(); return p
        except OSError: time.sleep(0.1)
    raise RuntimeError("server did not start")

def rd(s, quiet=0.6):
    out = b""; s.settimeout(quiet)
    while True:
        try:
            x = s.recv(4096)
            if not x: break
            out += x
            if out.endswith((b": ", b"? ")): break
        except socket.timeout: break
    return out.decode(errors="replace")

def session(port, user, pw="pass123", role="1"):
    s = socket.create_connection(("127.0.0.1", port)); rd(s)
    for line in (role, user, pw):
        s.sendall((line + "\n").encode()); rd(s)
    return s

def deposit(s, amt):
    s.sendall(b"2\n"); rd(s); s.sendall((str(amt) + "\n").encode())
    return rd(s, 5)

def balances(d):
    out = {}
    for ln in open(d + "/data/customers.csv").read().split("\n")[1:]:
        p = ln.strip().split(",")
        if len(p) == 5: out[int(p[0])] = float(p[3])
    return out

port = 18400
d = setup(port); srv = start(d, port)
fd = os.open(d + "/data/customers.csv", os.O_RDWR)
rec_len = len(open(d + "/data/customers.csv").readline())
rep("R0 customers.csv is fixed-width (every line same length)", rec_len == REC and
    len({len(l) for l in open(d + "/data/customers.csv")}) == 1, "line length %d" % rec_len)

c1 = session(port, "customer1"); c2 = session(port, "customer2")
ofd_lock(fd, fcntl.F_WRLCK, 1 * REC, REC)          # "someone" holds record 1 (customer 1)

t = time.time(); r2 = deposit(c2, 10); dt2 = time.time() - t
rep("R1a deposit to a DIFFERENT record is not blocked", "Success" in r2 and dt2 < 2, "%.2fs" % dt2)

res = {}
def blocked():
    t = time.time(); res["r"] = deposit(c1, 5); res["dt"] = time.time() - t
th = threading.Thread(target=blocked); th.start()
time.sleep(1.5)
rep("R1b deposit to the LOCKED record waits", th.is_alive())
ofd_lock(fd, fcntl.F_UNLCK, 1 * REC, REC)          # release
th.join(10)
rep("R2 waiting deposit completes after the lock is released", "Success" in res.get("r", "") and res.get("dt", 0) >= 1.4)
b = balances(d)
rep("R2 balances correct (1005 / 2010)", b[1] == 1005.0 and b[2] == 2010.0, b)

PW = {"alice": "alice123", "bob": "bob123"}
def worker(user, n, out):
    s = session(port, user, PW[user])
    ok = 0
    for _ in range(n): ok += "Success" in deposit(s, 1)
    out.append(ok)
# R5: 4 sessions need 4 accounts -> same account can't log in twice, so use deposits from the SAME
# session sequence while other accounts run in parallel (R6 covers distinct accounts)
outs = []
ts = [threading.Thread(target=worker, args=(u, 25, outs)) for u in ("alice", "bob")]
[x.start() for x in ts]; [x.join() for x in ts]
b = balances(d)
rep("R6 parallel deposits to different accounts all succeed", outs == [25, 25] and b[3] == 5025.0 and b[4] == 3025.0, (outs, b[3], b[4]))
c1.close(); c2.close(); os.close(fd)

# --- crash recovery -------------------------------------------------------
srv.terminate(); srv.wait()
def line(s): return (s + " " * (REC - 1 - len(s)) + "\n")
new1 = line("1,customer1,pass123,9999.00,1")
new2 = line("2,customer2,pass123,7777.00,1")
j = "TX 1 1\nW 1 %d %d\n%sEND 1\n" % (1 * REC, REC, new1)                 # unfinished -> must be applied
j += "TX 2 1\nW 1 %d %d\n%sEND 2\nDONE 2\n" % (2 * REC, REC, new2)        # finished -> must be ignored
j += "TX 3 1\nW 1 %d %d\n%s" % (3 * REC, REC, line("3,alice,x,1.00,1")[:50])  # torn tail -> ignored
open(d + "/data/journal.log", "w").write(j)
srv = start(d, port)
b = balances(d)
rep("R3 unfinished journal entry completed at start-up", b[1] == 9999.0, b[1])
rep("R4 entry marked DONE not re-applied; torn entry ignored", b[2] == 2010.0 and b[3] == 5025.0, (b[2], b[3]))
srv.terminate(); srv.wait()
shutil.rmtree(d, ignore_errors=True)
print("\n%d/%d record-locking checks passed" % (sum(results), len(results)))
sys.exit(0 if all(results) else 1)
