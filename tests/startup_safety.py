"""Start-up safety tests (v4.1). Starts its own servers in a temp copy.
  S1 a second server on the SAME port must not touch the running server's journal
  S2 a second server on ANOTHER port (same data dir) must be refused and not touch the journal
  S3 the first server keeps working after both failed starts
  S4 if journal replay fails, the server refuses to start and the journal is PRESERVED
"""
import os, shutil, signal, socket, subprocess, sys, tempfile, time

SRC = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
results = []

def rep(name, ok, info=""):
    results.append(ok)
    print(("PASS " if ok else "FAIL ") + name + (("   -> " + str(info)) if info != "" else ""))

d = tempfile.mkdtemp(prefix="ss_")
for f in os.listdir(SRC):
    if f.endswith((".c", ".h")) or f == "Makefile":
        shutil.copy(os.path.join(SRC, f), d)
subprocess.run(["make", "-s", "server", "setup"], cwd=d, check=True, capture_output=True)
subprocess.run(["make", "-s", "reset-ipc"], cwd=d, capture_output=True)
J = d + "/data/journal.log"

def spawn(port):
    return subprocess.Popen(["./server", str(port)], cwd=d, stdout=open(d + "/server.log", "a"), stderr=subprocess.STDOUT)

def wait_up(port):
    for _ in range(50):
        try:
            socket.create_connection(("127.0.0.1", port), timeout=0.2).close(); return True
        except OSError: time.sleep(0.1)
    return False

def stop(p):
    p.send_signal(signal.SIGINT)
    try: p.wait(10)
    except subprocess.TimeoutExpired: p.kill()

port = 18500
A = spawn(port)
assert wait_up(port), "first server did not start"
with open(J, "ab") as f: f.write(b"DONE 9999\n")          # harmless marker line in the live journal
marker = open(J, "rb").read()

B = spawn(port); rc = B.wait(15)
rep("S1 second server on the same port fails", rc != 0, "exit %d" % rc)
rep("S1 ... and the live journal is untouched", open(J, "rb").read() == marker, "%d bytes" % len(open(J, "rb").read()))

C = spawn(port + 1); rc = C.wait(15)
rep("S2 second server on another port (same data dir) is refused", rc != 0, "exit %d" % rc)
rep("S2 ... and the live journal is untouched", open(J, "rb").read() == marker, "%d bytes" % len(open(J, "rb").read()))

rep("S3 first server still accepts clients", wait_up(port))
stop(A)
subprocess.run(["make", "-s", "reset-ipc"], cwd=d, capture_output=True)

# S4: an entry whose write cannot be replayed (offset is not a multiple of the row width)
bad = "TX 1 1\nW 1 %d 160\n%sEND 1\n" % (7, "x" * 159 + "\n")
open(J, "w").write(bad)
D = spawn(port); rc = D.wait(15)
rep("S4 failed replay -> server refuses to start", rc != 0, "exit %d" % rc)
rep("S4 ... and the journal is preserved", open(J).read() == bad, "%d bytes" % len(open(J).read()))
subprocess.run(["make", "-s", "reset-ipc"], cwd=d, capture_output=True)
os.remove(J)
E = spawn(port)
rep("S4 after removing the bad journal the server starts", wait_up(port))
stop(E)
subprocess.run(["make", "-s", "reset-ipc"], cwd=d, capture_output=True)

shutil.rmtree(d, ignore_errors=True)
print("\n%d/%d start-up safety checks passed" % (sum(results), len(results)))
sys.exit(0 if all(results) else 1)
