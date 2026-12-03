# SPDX-License-Identifier: MIT
"""ADR-0020's state plane, end to end against the stub core.

Every case here is one that was actually got wrong while building it, which is
why they are cases rather than a smoke test:

  - the map read as "everything unbound" before any game had run, because
    identity had not been saved yet. Only the IDLE path shows it.
  - a refused SETMAP left the table cleared rather than unchanged.
  - labels have to follow a remap, or a remap screen shows the wrong verbs.

Since extended past ADR-0020's four states to whatever else the plane carries -
session persistence (ADR-0024) and achievements (ADR-0026) - because the
harness and the fixture are the same and a second copy of both would drift.

The level half cannot be tested here: a desktop has no volume or brightness of
its own, so `LEVELS count=0` is the whole of it. Levels are exercised on
hardware by `protodrive --state`.

    python3 test/stateplane.py
"""
import socket, subprocess, sys, time, os
ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SOCK = "/tmp/diatom-stateplane.sock"
if os.path.exists(SOCK): os.unlink(SOCK)

# What went to the device, for the quiet check at the end: the stub core's
# tone as the port was handed it, after the resampler and after quiet.
TAP = "/tmp/diatom-stateplane-tap"
for ext in (".in.raw", ".out.raw"):
    if os.path.exists(TAP + ext): os.unlink(TAP + ext)
# Headless and silent, as in proto.py: otherwise a window opens and the stub
# core's tone plays through the speakers. --tap-audio still sees every sample.
ENV = dict(os.environ, SDL_VIDEODRIVER="dummy", SDL_RENDER_DRIVER="software",
           SDL_AUDIODRIVER="dummy", STUBCORE_SAVEDIR_PROBE="1",
           STUBCORE_SRAM="1")
# A --save of its own, so the probe and the battery saves below never
# write into the repo.
import tempfile
SAVE_DEFAULT = tempfile.mkdtemp(prefix="diatom-save-default-")
p = subprocess.Popen([f"{ROOT}/build/desktop/diatom", "--socket", SOCK,
                      "--tap-audio", TAP, "--save", SAVE_DEFAULT], env=ENV,
                     stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
for _ in range(100):
    if os.path.exists(SOCK): break
    time.sleep(0.05)

s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM); s.connect(SOCK)
buf = b""
def lines(timeout=3.0):
    global buf
    s.settimeout(timeout)
    end = time.time() + timeout
    while time.time() < end:
        if b"\n" in buf:
            l, buf = buf.split(b"\n", 1)
            yield l.decode().strip(); end = time.time() + 0.25; continue
        try: d = s.recv(65536)
        except socket.timeout: return
        if not d: return
        buf += d
def send(m):
    s.sendall((m + "\n").encode()); time.sleep(0.35)
def drain(t=1.0): return [l for l in lines(t) if l]

fails = []
def check(name, got, want):
    ok = got == want
    print(("  ok   " if ok else "  FAIL ") + f"{name}\n         got  {got}\n         want {want}")
    if not ok: fails.append(name)

def check_that(name, cond, got):
    """For assertions that are a predicate rather than an exact value - a rect
    is geometry-dependent, so only its prefix is fixed."""
    print(("  ok   " if cond else "  FAIL ") + f"{name}\n         got  {got}")
    if not cond: fails.append(name)

print("READY:", (r := drain(2.0)))
check("proto version", [x for x in r if x.startswith("READY")][0].split("\t")[1], "proto=7")

# Before any RUN: identity must already be identity, not "everything unbound".
send("MAP"); check("map is identity while idle", drain(), ["MAP\tmap=identity"])
send("INPUTS"); check("no labels while idle", drain(), ["INPUTS\tcount=0"])
# plorpos-gkd.47: no game, no discs - and still an answer, not a silence.
send("DISC"); check("no discs while idle", drain(), ["DISC\tindex=0\tcount=0"])
send("SETDISC\tindex=1"); check("a swap while idle is refused, and answered", drain(),
      ["ERROR\tcode=bad_disc\tmsg=1", "DISC\tindex=0\tcount=0"])

send(f"RUN\tcore={ROOT}/build/desktop/stubcore.so")
run = drain(3.0)
print("RUN ->", run)

send("INPUTS"); got = drain()
check("labels, port 0 only, partial array", got,
      ["INPUTS\tcount=3", "INPUT\tid=a\tlabel=Fire", "INPUT\tid=b\tlabel=Jump",
       "INPUT\tid=start\tlabel=Pause"])

send("MAP"); check("map starts identity", drain(), ["MAP\tmap=identity"])

send("SETMAP\tmap=x:b,y:a"); check("setmap echoes", drain(), ["MAP\tmap=x:b,y:a"])

send("INPUTS"); got = drain()
check("labels follow the remap", got,
      ["INPUTS\tcount=5", "INPUT\tid=a\tlabel=Fire", "INPUT\tid=b\tlabel=Jump",
       "INPUT\tid=x\tlabel=Jump", "INPUT\tid=y\tlabel=Fire",
       "INPUT\tid=start\tlabel=Pause"])

send("SETMAP\tmap=menu:b"); got = drain()
check("menu is refused, map unchanged", got,
      ["ERROR\tcode=bad_map\tmsg=menu:b", "MAP\tmap=x:b,y:a"])

# The stick's own bits (ADR-0039) are folded onto the d-pad, never mapped.
send("SETMAP\tmap=sleft:b"); got = drain()
check("a stick direction is refused as a source", got,
      ["ERROR\tcode=bad_map\tmsg=sleft:b", "MAP\tmap=x:b,y:a"])
send("SETMAP\tmap=a:sup"); got = drain()
check("and as a target", got,
      ["ERROR\tcode=bad_map\tmsg=a:sup", "MAP\tmap=x:b,y:a"])
# Nor the Brick Pro's right stick and R3 (ADR-0044): hotkeys only.
send("SETMAP\tmap=rsup:b"); got = drain()
check("a right-stick direction is refused as a source", got,
      ["ERROR\tcode=bad_map\tmsg=rsup:b", "MAP\tmap=x:b,y:a"])
send("SETMAP\tmap=a:r3"); got = drain()
check("and R3 as a target", got,
      ["ERROR\tcode=bad_map\tmsg=a:r3", "MAP\tmap=x:b,y:a"])

send("SETMAP\tmap=a:b,nonsense:x"); got = drain()
check("bad pair refuses whole message", got,
      ["ERROR\tcode=bad_map\tmsg=a:b,nonsense:x", "MAP\tmap=x:b,y:a"])

send("SETMAP\tmap=identity"); check("identity clears", drain(), ["MAP\tmap=identity"])

# ADR-0028: a pulse is part of a binding, so it travels in the same field and
# obeys the same all-or-nothing rule. The rate itself cannot be checked here -
# the desktop port reads the live keyboard, so no script can hold a button - and
# is measured on hardware instead. What IS checkable is the grammar, which is
# where the bugs live.
send("SETMAP\tmap=x:a~3")
check("turbo binding echoes with its period", drain(), ["MAP\tmap=x:a~3"])

send("SETMAP\tmap=x:a~3,y:b")
check("pulsed and plain bindings coexist", drain(), ["MAP\tmap=x:a~3,y:b"])

# A pulse on a binding that is otherwise identity must still be reported, or the
# launcher reads back a map missing the turbo it just set. The emit loop skips
# identity bindings, and had to learn that a period makes one non-identity.
send("SETMAP\tmap=a:a~2")
check("turbo on an identity target is still emitted", drain(), ["MAP\tmap=a:a~2"])

for bad, why in (("x:a~0",    "a zero period is a plain binding in a costume"),
                 ("x:a~31",   "period above the ceiling"),
                 ("x:a~abc",  "non-numeric period"),
                 ("x:a~3x",   "trailing junk after the period"),
                 ("x:a~",     "empty period"),
                 ("x:none~3", "a pulse on an unbound button"),
                 ("x:menu~3", "a pulse cannot smuggle menu past ADR-0019")):
    send("SETMAP\tmap=" + bad); got = drain()
    check("refused, unchanged: " + why, got,
          ["ERROR\tcode=bad_map\tmsg=" + bad, "MAP\tmap=a:a~2"])

send("SETMAP\tmap=identity")
check("identity clears turbo too", drain(), ["MAP\tmap=identity"])

# Display mode. RUNNING already emitted one, so drain before asking.
drain(0.5)
send("DISPLAY"); got = drain()
check_that("display reports mode, filter and rect",
           len(got) == 1 and got[0].startswith("DISPLAY\tmode=stretch\tfilter=nearest\trect="),
           got)

send("SETDISPLAY\tmode=integer"); got = drain()
check_that("setdisplay changes mode, keeps filter",
           len(got) == 1 and got[0].startswith("DISPLAY\tmode=integer\tfilter=nearest\trect="),
           got)

send("SETDISPLAY\tmode=nonsense"); got = drain()
check("unknown mode refused, nothing changes", got,
      ["ERROR\tcode=bad_display\tmsg=nonsense"])
send("DISPLAY"); got = drain()
check_that("still on integer after the refusal",
           len(got) == 1 and got[0].startswith("DISPLAY\tmode=integer"), got)

send("SETDISPLAY\tmode=aspect\tfilter=bogus"); got = drain()
check("bad filter refuses the whole message", got,
      ["ERROR\tcode=bad_display\tmsg=bogus"])
send("DISPLAY"); got = drain()
check_that("mode did not move either",
           len(got) == 1 and got[0].startswith("DISPLAY\tmode=integer"), got)

# filter=linear (ADR-9001), and back, so the rest runs as before.
send("SETDISPLAY\tfilter=linear"); got = drain()
check_that("filter=linear accepted, mode kept",
           len(got) == 1 and got[0].startswith("DISPLAY\tmode=integer\tfilter=linear\t"), got)
send("SETDISPLAY\tfilter=nearest"); drain()

# fill= (TortOS plorpos-6ei.12): aspect | stretch, the DS's one-screen and
# Overlay layouts; anything else refuses the whole message.
send("SETDISPLAY\tmode=aspect\tfill=bogus"); got = drain()
check("bad fill refuses the whole message", got,
      ["ERROR\tcode=bad_display\tmsg=bogus"])
send("SETDISPLAY\tfill=stretch"); got = drain()
check_that("fill accepted, mode kept",
           len(got) == 1 and got[0].startswith("DISPLAY\tmode=integer"), got)
send("SETDISPLAY\tfill=integer"); got = drain()
check_that("fill=integer accepted",
           len(got) == 1 and got[0].startswith("DISPLAY\tmode=integer"), got)
send("SETDISPLAY\tfill=aspect"); drain()

# Shaders, ADR-0041. The desktop port has no GPU path, so it takes None and
# refuses any pass; what is checked here is the host's half - the spec, the
# all-or-nothing, and DISPLAY saying it back. The GKD runs the real chain.
check_that("display says the shader, None to start",
           got[0].endswith("\tshader=none\tfinal=nearest"), got)
send("SETDISPLAY\tmode=aspect\tshader=/s/lcd3x.glsl:nearest:0"); got = drain()
check("a port with no shaders refuses one", got,
      ["ERROR\tcode=bad_shader\tmsg=this port has no shaders"])
send("DISPLAY"); got = drain()
check_that("and the mode beside it did not move",
           len(got) == 1 and got[0].startswith("DISPLAY\tmode=integer")
           and got[0].endswith("\tshader=none\tfinal=nearest"), got)
for spec, why in (("/s/a.glsl:nearest", "a pass without a scale"),
                  ("/s/a.glsl:bilinear:0", "an unknown filter"),
                  ("/s/a.glsl:nearest:5", "a scale past 4"),
                  ("/s/a.glsl:nearest:-1", "a negative scale"),
                  (":nearest:0", "a pass with no path"),
                  (",".join(["/s/a.glsl:nearest:0"] * 4), "four passes")):
    send("SETDISPLAY\tshader=" + spec); got = drain()
    check("refused: " + why, got, ["ERROR\tcode=bad_shader\tmsg=bad spec: " + spec])
send("SETDISPLAY\tfinal=bogus"); got = drain()
check("refused: an unknown final filter", got,
      ["ERROR\tcode=bad_shader\tmsg=final=bogus"])
send("SETDISPLAY\tmode=aspect\tshader=none\tfinal=linear"); got = drain()
check_that("None is taken anywhere, with the mode beside it",
           len(got) == 1 and got[0].startswith("DISPLAY\tmode=aspect")
           and got[0].endswith("\tshader=none\tfinal=linear"), got)
send("SETDISPLAY\tmode=integer\tfinal=nearest"); got = drain()
check_that("final alone keeps the shader",
           len(got) == 1 and got[0].endswith("\tshader=none\tfinal=nearest"), got)

send("LEVELS"); check("desktop has no levels", drain(), ["LEVELS\tcount=0"])
send("SETLEVEL\tkind=brightness\tindex=3\tcount=12")
check("setlevel refused with no control", drain(), ["ERROR\tcode=bad_level\tmsg=brightness"])
# A ceiling (TortOS plorpos-bn9.20) rides along and changes nothing here.
send("SETLEVEL\tkind=volume\tindex=20\tcount=21\tmax=12")
check("setlevel with max refused the same", drain(), ["ERROR\tcode=bad_level\tmsg=volume"])

send("RESET"); check("reset while running", drain(), ["RESETDONE"])

send("STOP"); print("STOP ->", drain(2.0))

# --- ADR-0024: session persistence over the protocol -----------------------
import tempfile, pathlib
tmp = tempfile.mkdtemp(prefix="diatom-persist-")
st, pv = f"{tmp}/game.state", f"{tmp}/game.bmp"

send(f"RUN\tcore={ROOT}/build/desktop/stubcore.so\texit_state={st}\tpreview={pv}")
print("RUN(persist) ->", drain(3.0))
send("STOP"); got = drain(3.0)
check_that("exit emits PREVIEW then EXIT, in that order",
           len(got) >= 2 and got[-2].startswith("PREVIEW\tpath=") and got[-1].startswith("EXIT"),
           got)
check_that("exit state and preview are on disk and non-empty",
           pathlib.Path(st).stat().st_size > 0 and pathlib.Path(pv).stat().st_size > 0,
           [f"{st}: {pathlib.Path(st).stat().st_size}b",
            f"{pv}: {pathlib.Path(pv).stat().st_size}b"])

# resume from what was just written: no ERROR, straight to RUNNING
send(f"RUN\tcore={ROOT}/build/desktop/stubcore.so\tresume={st}\texit_state={st}\tpreview={pv}")
got = drain(3.0)
check_that("resume path accepted, game reaches RUNNING",
           "RUNNING" in got and not any(l.startswith("ERROR") for l in got), got)
# pause writes the preview BEFORE announcing PAUSED - the order is the contract
before = pathlib.Path(pv).stat().st_mtime_ns
send("STOP"); drain(2.0)

# --- RUN save=: a save dir per game (plorpos-aev) ---------------------------
# The stub writes stubcore.probe into whatever GET_SAVE_DIRECTORY says, which
# is the same g_policy.save_dir the .srm path is built from.
per_game = f"{tmp}/Genesis"
os.mkdir(per_game)
for f in (f"{SAVE_DEFAULT}/stubcore.probe",):
    if os.path.exists(f): os.unlink(f)
send(f"RUN\tcore={ROOT}/build/desktop/stubcore.so\tsave={per_game}")
drain(3.0); send("STOP"); drain(2.0)
check_that("RUN save= is the dir the core is given",
           os.path.exists(f"{per_game}/stubcore.probe")
           and not os.path.exists(f"{SAVE_DEFAULT}/stubcore.probe"),
           os.listdir(per_game) + os.listdir(SAVE_DEFAULT))
send(f"RUN\tcore={ROOT}/build/desktop/stubcore.so")
drain(3.0); send("STOP"); drain(2.0)
check_that("the next RUN without save= is back on --save",
           os.path.exists(f"{SAVE_DEFAULT}/stubcore.probe"), os.listdir(SAVE_DEFAULT))
# --- RUN mode=: the first frame in the game's own mode (TortOS 2026-10-25) --
# SETDISPLAY after RUN lands after the warmup's three frames, so a GBA in
# Aspect or a DS layout flashed full-screen first. The mode rides on RUN.
send(f"RUN\tcore={ROOT}/build/desktop/stubcore.so\tmode=integer")
got = drain(3.0); send("STOP"); drain(2.0)
disp = [l for l in got if l.startswith("DISPLAY\t")]
check_that("RUN mode= is the mode of the first DISPLAY",
           disp and disp[0].startswith("DISPLAY\tmode=integer"), got)
send(f"RUN\tcore={ROOT}/build/desktop/stubcore.so\tmode=nonsense")
got = drain(3.0); send("STOP"); drain(2.0)
disp = [l for l in got if l.startswith("DISPLAY\t")]
check_that("an unknown RUN mode= falls back to the start mode",
           disp and disp[0].startswith("DISPLAY\tmode=stretch")
           and not any(l.startswith("ERROR") for l in got), got)
# filter= rides on RUN the same way (ADR-9001).
send(f"RUN\tcore={ROOT}/build/desktop/stubcore.so\tfilter=sharp")
got = drain(3.0); send("STOP"); drain(2.0)
disp = [l for l in got if l.startswith("DISPLAY\t")]
check_that("RUN filter= is the filter of the first DISPLAY",
           disp and disp[0].startswith("DISPLAY\tmode=stretch\tfilter=sharp\t"), got)
send(f"RUN\tcore={ROOT}/build/desktop/stubcore.so")
got = drain(3.0); send("STOP"); drain(2.0)
disp = [l for l in got if l.startswith("DISPLAY\t")]
check_that("the next RUN without filter= is back on the start filter",
           disp and disp[0].startswith("DISPLAY\tmode=stretch\tfilter=nearest\t"), got)
# --- battery saves, game after game in one resident (plorpos-gkd.75) -------
# The stub's SRAM changes at frame 30 of every game. Each game must get its
# .srm, not only the first: the writer thread is started per game, and once
# it was stopped at the end of a game every later one started already told
# to stop, so a save made more than a second before quitting was lost.
for n, name in enumerate(("first", "second", "third"), 1):
    rom = f"{tmp}/{name}.bin"
    open(rom, "wb").write(b"\0" * 16)
    send(f"RUN\tcore={ROOT}/build/desktop/stubcore.so\trom={rom}")
    drain(3.0)                      # frame 30 is at 0.5 s; the writer runs by 1 s
    send("STOP"); drain(2.0)
    check_that(f"the {name} game in this resident wrote its .srm",
               os.path.exists(f"{SAVE_DEFAULT}/{name}.srm"),
               os.listdir(SAVE_DEFAULT))
    if os.path.exists(f"{SAVE_DEFAULT}/{name}.srm"):
        # The counter carries over from earlier games on the stub, so the
        # first game sets the base and each one after is one more.
        b = open(f"{SAVE_DEFAULT}/{name}.srm", "rb").read()
        if n == 1: base = b[0] if b else 0
        check_that(f"and it holds that game's save, not a stale buffer",
                   len(b) == 64 and b[0] == base + n - 1, list(b[:4]))

# A resumed .m3u starts on the disc it was left on: RUN's disc= reaches the
# core before retro_load_game, and only for that game.
rom = f"{tmp}/discs.bin"
open(rom, "wb").write(b"\0" * 16)
send(f"RUN\tcore={ROOT}/build/desktop/stubcore.so\trom={rom}\tdisc=1")
drain(2.0)
send("DISC"); check("RUN with disc=1 starts on the second disc", drain(),
      ["DISC\tindex=1\tcount=2\ttray=closed\tlabel=Stub Disc 2"])
send("STOP"); drain(2.0)
send(f"RUN\tcore={ROOT}/build/desktop/stubcore.so\trom={rom}")
drain(2.0)
send("DISC"); check("and the next RUN without it is back on the first", drain(),
      ["DISC\tindex=0\tcount=2\ttray=closed\tlabel=Stub Disc 1"])
send("STOP"); drain(2.0)

# --- ADR-0026: achievements over the protocol ------------------------------
# The unit test (make check-cheevos) proves the mapping and the evaluation.
# This proves the WIRING: that a set named on RUN is read, that the frame call
# is actually in the loop, and that an unlock reaches the launcher. Every one
# of those is a place where a correct component has been connected to nothing.
setf = f"{tmp}/stub.set"
open(setf, "w").write(
    "# id\tcondition\n"
    # frame 10 exactly: the counter has reached 10 AND the countdown byte is
    # lower than it was on the previous frame. Both halves are needed - the
    # delta is the thing a 10Hz launcher could never have seen.
    "5001\t0xH0002<d0xH0002_0xH0001=10\n"
    "5002\t0xH0003=99\n")           # never true; the control

send(f"RUN\tcore={ROOT}/build/desktop/stubcore.so\tconsole=0\tcheevos={setf}")
got = drain(3.0)
check_that("a set named on RUN unlocks and reports it",
           "CHEEVO\tid=5001\tstate=unlocked" in got, got)
check_that("the control achievement stays quiet",
           not any(l.startswith("CHEEVO\tid=5002") for l in got), got)

send("CHEEVOS"); got = drain(2.0)
summary = next((l for l in got if l.startswith("CHEEVOS\t")), "")
check_that("CHEEVOS reports two watched, one unlocked",
           "count=2" in summary and "unlocked=1" in summary, summary)
check("the unlocked one enumerates as unlocked",
      next((l for l in got if l.startswith("CHEEVO\tid=5001")), ""),
      "CHEEVO\tid=5001\tstate=unlocked")
check("the other is still active",
      next((l for l in got if l.startswith("CHEEVO\tid=5002")), ""),
      "CHEEVO\tid=5002\tstate=active")

# SETCHEEVOS replaces the set mid-game. The launcher needs this because the
# set arrives over the network, and a game must not wait for a download.
open(setf, "w").write("5003\t0xH0000>200\n")
send(f"SETCHEEVOS\tpath={setf}"); got = drain(2.0)
summary = next((l for l in got if l.startswith("CHEEVOS\t")), "")
check_that("SETCHEEVOS replaces the set whole",
           "count=1" in summary and "unlocked=0" in summary, summary)

send("SETCHEEVOS\tpath="); got = drain(2.0)
summary = next((l for l in got if l.startswith("CHEEVOS\t")), "")
check_that("an empty path unloads", "count=0" in summary, summary)

# --- ADR-0027: an overlay composited over a running game -------------------
# The launcher cannot draw while Diatom owns the display, so a notice has to
# be handed over as pixels. This checks the carrying, not the look: that the
# format is read, that a malformed one is refused rather than drawn, and that
# a running game keeps running either way.
import struct
ovl = f"{tmp}/notice.dtov"
W, H = 240, 40
with open(ovl, "wb") as f:
    f.write(b"DTOV" + struct.pack("<HH", W, H))
    f.write(bytes([40, 30, 20, 200]) * (W * H))       # BGRA, mostly opaque

send(f"RUN\tcore={ROOT}/build/desktop/stubcore.so")
drain(2.0)
send(f"OVERLAY\tpath={ovl}\tms=1500"); got = drain(2.0)
check_that("an overlay is accepted while a game runs", "OVERLAID" in got, got)

send(f"OVERLAY\tpath={tmp}/nope.dtov\tms=1500"); got = drain(2.0)
check_that("a missing overlay is refused, not drawn",
           any(l.startswith("ERROR\tcode=bad_overlay") for l in got), got)

open(f"{tmp}/bad.dtov", "wb").write(b"NOPE" + struct.pack("<HH", 8, 8) + b"\0" * 256)
send(f"OVERLAY\tpath={tmp}/bad.dtov\tms=1500"); got = drain(2.0)
check_that("a file that is not an overlay is refused",
           any(l.startswith("ERROR\tcode=bad_overlay") for l in got), got)

# Clearing is ms=0, and must not be an error.
send(f"OVERLAY\tpath={ovl}\tms=0"); got = drain(2.0)
check_that("ms=0 clears rather than failing", "OVERLAID" in got, got)

# PAUSE: the launcher asking for the menu, for the resume-after-shutdown case
# where nobody pressed anything. It must reach the same paused state a MENU
# press does, and RESUME must come back out of it.
# SETIDLE: Diatom reports that nobody is pressing anything, because the
# launcher cannot see input during a game. It reports; it does not act.
send("SETIDLE\tms=300")
got = drain(2.0)          # send() already sleeps; do not drain before checking
check_that("idleness is reported after the timeout", "IDLE" in got, got)
send("SETIDLE\tms=0")
got = drain(1.5)
check_that("ms=0 turns it off", "IDLE" not in got, got)

send("PAUSE"); got = drain(2.0)
check_that("PAUSE opens the menu", any(l == "PAUSED" for l in got), got)
send("RESUME"); drain(1.0)
send("DISPLAY"); got = drain(2.0)
check_that("the game is running again after RESUME",
           any(l.startswith("DISPLAY\t") for l in got), got)

# Mute, ADR-0031. The one state this host obeys rather than owns, so what is
# checked is that it answers honestly and remembers - not that anything went
# quiet, which a desktop has no analog stage to do.
send("MUTE"); got = drain(2.0)
check_that("MUTE answers before anyone has set it",
           any(l == "MUTE\ton=0" for l in got), got)

send("SETMUTE\ton=1"); got = drain(2.0)
check_that("SETMUTE is acknowledged with the new state",
           any(l == "MUTE\ton=1" for l in got), got)

send("MUTE"); got = drain(2.0)
check_that("and it is still held on the next ask",
           any(l == "MUTE\ton=1" for l in got), got)

# The safe direction to be wrong in: anything that is not "1" releases, because
# a device stuck ON can be muted again by flipping the switch, and one stuck
# OFF looks broken.
send("SETMUTE\ton=true"); got = drain(2.0)
check_that("a value that is not 1 releases rather than holds",
           any(l == "MUTE\ton=0" for l in got), got)

# Quiet, ADR-0032. Unlike mute this one IS this host's to do, so the sound
# itself is checked, below, once the process has gone and the tap is flushed.
send("QUIET"); got = drain(1.0)
check_that("QUIET answers before anyone has set it",
           any(l == "QUIET\ton=0" for l in got), got)
send("SETQUIET\ton=1"); got = drain(1.0)
check_that("SETQUIET is acknowledged with the new state",
           any(l == "QUIET\ton=1" for l in got), got)
send("SETQUIET\ton=0"); got = drain(1.0)
check_that("and released", any(l == "QUIET\ton=0" for l in got), got)

# --- disc swapping, plorpos-gkd.47 ------------------------------------------
# The stub offers two discs through the EXT interface. A swap opens the tray
# and selects at once; the tray closes only after frames have run, so a game
# polling the lid sees it open.
send("DISC"); check("two discs, the first in, tray shut", drain(),
      ["DISC\tindex=0\tcount=2\ttray=closed\tlabel=Stub Disc 1"])
send("SETDISC\tindex=1"); check("a swap selects at once with the tray open", drain(),
      ["DISC\tindex=1\tcount=2\ttray=open\tlabel=Stub Disc 2"])
time.sleep(1.6)
send("DISC"); check("and the tray closes by itself after a second of play", drain(),
      ["DISC\tindex=1\tcount=2\ttray=closed\tlabel=Stub Disc 2"])
send("SETDISC\tindex=2"); check("an image the game does not have is refused, and answered",
      drain(), ["ERROR\tcode=bad_disc\tmsg=2",
                "DISC\tindex=1\tcount=2\ttray=closed\tlabel=Stub Disc 2"])

send("STOP"); got = drain(3.0)
check_that("the game still ends normally after all that",
           any(l.startswith("EXIT") for l in got), got)

send("QUIT"); time.sleep(0.4)
s.close(); p.terminate(); p.wait(timeout=5)

# The quiet, as heard. The stub core plays an unbroken 440 Hz tone, so the one
# long run of exact zeros in the tap is the quiet - sessions start with 43 ms
# of primed silence, and nothing else is silent. Around it the tone has to
# FADE: a step from full amplitude to nothing is broadband energy, which is a
# click, and a 440 Hz sine at this level never moves more than about 130
# between two samples at 48 kHz, where a step would move up to 2200.
import array
tone = array.array("h")
with open(TAP + ".out.raw", "rb") as f: tone.frombytes(f.read())
L = tone[0::2]
run, i = (0, 0), 0
while i < len(L):
    if L[i] == 0:
        j = i
        while j < len(L) and L[j] == 0: j += 1
        if j - i > run[1] - run[0]: run = (i, j)
        i = j
    else:
        i += 1
q0, q1 = run
ms = 48                                    # frames per ms at the desktop's rate
check_that("the tone went to exact silence for a while", q1 - q0 >= 200 * ms,
           f"{(q1 - q0) / ms:.0f} ms of zeros")
check_that("and came back afterwards",
           any(L[k] != 0 for k in range(q1, min(len(L), q1 + 100 * ms))),
           f"frames {q1}..{q1 + 100 * ms}")
near = range(max(1, q0 - 50 * ms), min(len(L), q1 + 50 * ms))
step = max(abs(L[k] - L[k - 1]) for k in near)
check_that("no step going quiet or coming back - it fades", step <= 400,
           f"largest sample-to-sample move {step}")
def peak(a, b): return max(abs(v) for v in L[max(0, a):max(0, min(len(L), b))] or [0])
check_that("the last 2 ms before the silence are already faded",
           peak(q0 - 2 * ms, q0) < 0.3 * peak(q0 - 30 * ms, q0 - 20 * ms),
           f"{peak(q0 - 2 * ms, q0)} against {peak(q0 - 30 * ms, q0 - 20 * ms)}")
check_that("and the first 2 ms after it are still fading in",
           peak(q1, q1 + 2 * ms) < 0.3 * peak(q1 + 20 * ms, q1 + 30 * ms),
           f"{peak(q1, q1 + 2 * ms)} against {peak(q1 + 20 * ms, q1 + 30 * ms)}")
print("\n" + ("ALL PASS" if not fails else f"{len(fails)} FAILED: {fails}"))
sys.exit(1 if fails else 0)
