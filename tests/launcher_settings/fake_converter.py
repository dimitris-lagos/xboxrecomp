"""Stands in for a converter (recomp_launcher_set_import, launcher.h). The file that is given says what it does."""
import os
import subprocess
import sys
import time

args = dict(zip(sys.argv[1::2], sys.argv[2::2]))
mode = open(args["--file"]).read().strip()


def say(text):
    sys.stdout.buffer.write((text + "\n").encode("utf-8"))
    sys.stdout.flush()


if "--check" in args:
    if mode == "wrong":
        say("error This is not the right file.")
        sys.exit(1)
    if mode == "broken":
        sys.exit("Trouble: a traceback")
    say("found The right file" + (" and a folder" if "--folder" in args else "") + ", \u03b1\u03b2\u03b3.")
    sys.exit(0)
say("progress 0 10 Begin")
if mode == "wait":                              # with a child of its own, as a real one has
    child = subprocess.Popen([sys.executable, "-c", "import time; time.sleep(60)"])
    say("progress 3 10 %d %d" % (os.getpid(), child.pid))
    time.sleep(60)
while mode == "polite" and not os.path.exists(args["--out"] + ".stop"):
    time.sleep(0.05)
if mode == "polite":
    say("progress 4 10 The last one")
    say("stopped")
    sys.exit(1)
if mode == "fail":
    say("progress 4 10 Halfway")
    say("error The drive is full.")
    sys.exit(1)
if mode == "crash":
    say("Trouble: a traceback")
    sys.exit(3)
for i in range(1, 11):
    if mode == "slow":
        time.sleep(1)
    say("progress %d 10 Converting: %d of 10" % (i, i))
for i in range(20000 if mode == "flood" else 1):
    say("a line for the log %d" % i)
os.makedirs(os.path.join(args["--out"], "game"), exist_ok=True)
with open(os.path.join(args["--out"], "game", "main.bin"), "w") as f:
    f.write(" ".join(sys.argv[1:]))
say("note Something was left out.")
say("ready " + args["--out"])
