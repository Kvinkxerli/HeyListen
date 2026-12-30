#!/bin/bash
# Copyright (C) 2026 Sacrappy
# A/B of one build on a slot lease of this PC, interleaved arms, deaf to the owner's keyboard and pads, each run traced:
#   bash ab3.sh <build in build/s5/bin> <tag> <save> <scene> <rounds> "<env A>" "<env B>" [owner]     (- for an empty env)
# Run i of arm X: build/s5/gl-<tag>-X<i>, 100 s, HOS_PERF_REPORT=1 and a job trace at 95 s (3 s). After each run: the steady fps and
# submit ms (medians over the second half of the log), the "map:" line, the guest-large line and the main thread's waits of the trace.
# The traces stay in <scratch>/jt-gl-<tag>-X<i>.txt for tools/bench/jobtrace.py.
OWNER=${8:-gamecpu3}
cd /e/OOT/HeyListen
S=build/s5; BINN=$1; TAG=$2; SAVE=$3; SCENE=$4; N=$5; EA=$6; EB=$7; BIN=$S/bin/$BINN; P=${GL_SCRATCH:-/e/OOT/scratch-gamecpu}
[ "$EA" = - ] && EA=""; [ "$EB" = - ] && EB=""
export TMP="$(cygpath -w $P/tmp)" TEMP="$(cygpath -w $P/tmp)"
for k in 1 2 3 4 5 6; do T=$(bash $S/machine.sh request mainpc $OWNER slot 40 5 2>/dev/null | tail -1); [[ "$T" =~ ^[0-9]{8}-[0-9]{6}- ]] && break; sleep 20; done
[[ "$T" =~ ^[0-9]{8}-[0-9]{6}- ]] || { echo "no ticket"; exit 1; }
while true; do bash $S/machine.sh wait "$T" 9 --quiet >/dev/null; w=$?; [ $w = 0 ] && break; [ $w = 2 ] && exit 1; done
read -r _m _k SL _st <<< "$(bash $S/machine.sh info "$T" | tr -d '\r')"; G=/e/OOT/slots/$SL
mkdir -p $P/bak-$SL; cp -p $G/HeyListen.exe $G/hookshot_vk.dll $P/bak-$SL/ || { bash $S/machine.sh release "$T"; exit 1; }
cp $BIN/HeyListen.exe $BIN/hookshot_vk.dll $G/
( while true; do sleep 100; bash $S/machine.sh renew "$T" 20 >/dev/null 2>&1; done ) & RN=$!
for i in $(seq 1 $N); do for arm in A B; do
  e=$EA; [ $arm = B ] && e=$EB; n=gl-$TAG-$arm$i; rm -rf "${S:?}/${n:?}"
  JT=$P/jt-$n.txt; rm -f $JT
  HOS_WINDOW_NOACTIVATE=1 HOS_INPUT_EXCLUSIVE=1 HOS_INPUT_SCRIPT_ONLY=1 HL_SKIP_TITLE=1 HOS_INPUT_FROM_PLAY=1 HOS_OOT_CHEATS=1 HOS_OOT_PROTECT_HEARTS=1 \
    HL_EXPECT_EXE=$BIN/HeyListen.exe HL_RUN_SECONDS=${GL_RUN:-100} HL_BENCH_LIMIT_S=$((${GL_RUN:-100}+100)) \
    bash $S/runguard.sh $T -- bash build/s5run.sh --slot $SL --save build/s5/savelib/$SAVE $n $SCENE HOS_PERF_REPORT=1 \
      HOS_JOBTRACE=$(cygpath -m $JT) HOS_JOBTRACE_AT=95 HOS_JOBTRACE_SECS=3 $e > $P/$n.run 2>&1
  python -I - "$S/$n/game_log.txt" "$n [$e]" <<'PY'
import re, statistics, sys
t = open(sys.argv[1], errors="replace").read()
f = [(float(a), int(b)) for a, b in re.findall(r"vk: \d+ presents, ([0-9.]+) fps; a frame: (\d+) draws", t)]
s = [float(x) for x in re.findall(r"replay time \(ms\): submit ([0-9.]+)", t)]
h = f[len(f) // 2:]
print("%s: fps %.1f, draws %d, submit %.2f ms (%d lines)" % (sys.argv[2], statistics.median(x[0] for x in h) if h else 0,
      statistics.median(x[1] for x in h) if h else 0, statistics.median(s[len(s) // 2:]) if len(s) > 3 else 0, len(f)))
for pat in (r"map: [^\n]*", r"mem: HOS_GUEST_LARGE[^\n]*", r"threads: HOS_SPIN_AUTO[^\n]*"):
    m = re.findall(pat, t)
    if m: print("   " + m[0][:200])
print("   crash/violation lines: %d" % len(re.findall(r"access violation|unhandled|fatal|violation", t, re.I)))
PY
  [ -s "$JT" ] && python -I tools/bench/jobtrace.py "$JT" 2>/dev/null | grep -a -i "MainThread" | head -3 | cut -c1-220
done; done
kill $RN 2>/dev/null
for k in $(seq 1 30); do cp -p $P/bak-$SL/HeyListen.exe $P/bak-$SL/hookshot_vk.dll $G/ 2>/dev/null && { echo "slot $SL restored"; break; }; sleep 4; done   # (the game's own exit can take a while)
cmp -s $P/bak-$SL/HeyListen.exe $G/HeyListen.exe || echo "SLOT $SL NOT RESTORED: the exe is not the one from before"
bash $S/machine.sh release "$T"
echo AB-DONE
