"""Fault-injection regression tests (v4.2). Needs gcc + GNU ld (uses --wrap).
Harness (tests/fault_harness.c) calls the storage layer directly and injects a short pwrite()
followed by EIO, or an EIO when a file is read. Idea and first version of the harness: external review.
  F1 first write of a commit fails after a SHORT write -> no DONE, later commits refused, restart completes the transfer
  F2 second write fails -> same
  F3 journal entry naming a non-existent table -> start-up refused, journal kept
  F4 wrong row width / offset past end of file -> start-up refused, journal kept
  F5 older unfinished entry + newer finished entry on the same row -> start-up refused, journal kept
  F6 control: a good unfinished entry is replayed and the journal emptied
  F7 torn completion marker ("DONE 1" cut from "DONE 10") must NOT finish entry 1
  F8 malformed complete marker ("DONE 1x") -> start-up refused, journal kept
  F9 good entry followed by an invalid one -> nothing applied, start-up refused
"""
import os, shutil, subprocess, sys, tempfile
from pathlib import Path

src = Path(__file__).resolve().parent.parent
here = Path(__file__).resolve().parent
results = []
def rep(n, ok, info=""):
    results.append(ok); print(("PASS " if ok else "FAIL ") + n + (("   -> " + str(info)) if info != "" else ""))

build = tempfile.TemporaryDirectory(); exe = Path(build.name) / "harness"
subprocess.run(["gcc", "-I", str(src), str(here / "fault_harness.c"), str(src / "storage.c"), str(src / "utils.c"),
                "-Wl,--wrap=lr_open", "-Wl,--wrap=pwrite", "-pthread", "-lm", "-o", str(exe)], check=True, capture_output=True)

def row(b): return ("1,customer1,pass123,%s.00,1" % b).ljust(159) + "\n"
def entry(i, b): return "TX %d 1\nW 1 160 160\n" % i + row(b) + "END %d\n" % i

def fresh():
    t = tempfile.TemporaryDirectory(); d = Path(t.name)
    shutil.copy(src / "Makefile", d / "Makefile")
    subprocess.run(["make", "-s", "setup"], cwd=d, check=True, capture_output=True)   # pristine sample data, whatever src/data holds now
    subprocess.run([exe], cwd=d, check=True, capture_output=True)          # normalise to fixed width
    return t, d
def bals(d):
    return [(r.split(",") + ["?"] * 4)[3] for r in (d / "data/customers.csv").read_text().splitlines()[1:]]
def start(d): return subprocess.run([exe], cwd=d, capture_output=True).returncode

for name, mode in (("F1 short write on the FIRST row", "1"), ("F2 error on the SECOND row", "2")):
    t, d = fresh(); j = d / "data/journal.log"
    out = subprocess.run([exe, mode], cwd=d, capture_output=True).stdout.decode()
    rep(name + ": commit reports an error", "commit=-1" in out, out.strip())
    rep(name + ": later changes are refused (fail-stop)", "subsequent_deposit=-1" in out)
    rep(name + ": entry NOT marked DONE", b"DONE 1" not in j.read_bytes())
    rc = start(d); b = bals(d)
    rep(name + ": restart completes the transfer, money conserved", rc == 0 and b[0] == "900.00" and b[1] == "2100.00", b[:2])
    t.cleanup()

cases = {
  "F3 invalid table id": lambda: entry(1, 1100).replace("W 1 ", "W 99 "),
  "F4a wrong row width": lambda: "TX 1 1\nW 1 160 159\n" + row(1100)[1:] + "END 1\n",
  "F4b offset past end of file": lambda: entry(1, 1100).replace("160 160", "960 160"),
}
for name, mk in cases.items():
    t, d = fresh(); j = d / "data/journal.log"; j.write_text(mk()); size = j.stat().st_size
    rc = start(d)
    rep(name + ": start-up refused", rc != 0, "rc %d" % rc)
    rep(name + ": journal kept", j.exists() and j.stat().st_size == size)
    t.cleanup()

t, d = fresh(); j = d / "data/journal.log"; c = d / "data/customers.csv"
txt = c.read_text(); c.write_text(txt[:160] + row(1200) + txt[320:])
j.write_text(entry(1, 1100) + entry(2, 1200) + "DONE 2\n"); size = j.stat().st_size
rc = start(d)
rep("F5 stale unfinished entry before a finished one: start-up refused", rc != 0, "rc %d" % rc)
rep("F5 ... journal kept and the newer balance untouched", j.stat().st_size == size and bals(d)[0] == "1200.00", bals(d)[0])
t.cleanup()

t, d = fresh(); j = d / "data/journal.log"; j.write_text(entry(1, 1100))
rc = start(d)
rep("F6 control: good unfinished entry replayed, journal emptied", rc == 0 and bals(d)[0] == "1100.00" and j.stat().st_size == 0, bals(d)[0])
t.cleanup()

def second(i, b=2200): return "TX %d 1\nW 1 320 160\n" % i + ("2,customer2,pass123,%d.00,1" % b).ljust(159) + "\nEND %d\n" % i

t, d = fresh(); j = d / "data/journal.log"; c = d / "data/customers.csv"
c.write_text(c.read_text().replace("2000.00", "2200.00"))
j.write_text(entry(1, 1100) + second(10) + "DONE 1")                      # crash while writing "DONE 10"
rc = start(d)
rep("F7 torn DONE marker: entry 1 is still replayed", rc == 0 and bals(d)[0] == "1100.00", bals(d)[0])
t.cleanup()

t, d = fresh(); j = d / "data/journal.log"
j.write_text(entry(1, 1100) + "DONE 1x\n"); size = j.stat().st_size
rc = start(d)
rep("F8 malformed DONE marker: start-up refused", rc != 0, "rc %d" % rc)
rep("F8 ... journal kept, nothing applied", j.stat().st_size == size and bals(d)[0] == "1000.00", bals(d)[0])
t.cleanup()

t, d = fresh(); j = d / "data/journal.log"
j.write_text(entry(1, 1100) + second(2).replace("320 160", "7 160")); size = j.stat().st_size
rc = start(d)
rep("F9 good entry + invalid entry: start-up refused", rc != 0, "rc %d" % rc)
rep("F9 ... the good entry was NOT applied either, journal kept", j.stat().st_size == size and bals(d)[0] == "1000.00", bals(d)[0])
t.cleanup()

print("\n%d/%d fault-injection checks passed" % (sum(results), len(results)))
sys.exit(0 if all(results) else 1)
