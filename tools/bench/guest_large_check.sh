#!/bin/bash
# Copyright (C) 2026 Sacrappy
# Additional terms under GNU GPL v3 section 7(b): see ADDITIONAL-TERMS.md
# HOS_GUEST_LARGE (large pages for the guest window): the check to run after the account was given "Lock pages in memory" and the
# user logged off and on again (the right is read from the logon token). Windows, from Git Bash, in the machine repository (build/s5).
#   bash tools/bench/guest_large_check.sh <build in build/s5/bin> [owner]
# 1. whoami /priv must list SeLockMemoryPrivilege (Disabled is fine: the game enables it in its own token).
# 2. one Market run (market-mid, market-spin) with HOS_GUEST_LARGE=1 HOS_MEM_SPLIT=140, long enough to be in play (GL_RUN=190, the
#    first run of a new build is slower: warm-up).
# 3. verdict from its game_log.txt: the line "mem: HOS_GUEST_LARGE: on: ..." (else the line that says why not), the game in play, no
#    commit failure, no access violation.
BUILD=${1:?build name}; OWNER=${2:-gamecpu3}
if ! whoami.exe /priv | tr -d '\r' | grep -q SeLockMemoryPrivilege; then
  echo "NO: whoami /priv does not list SeLockMemoryPrivilege. Grant it (Local Security Policy > Local Policies > User Rights Assignment >"
  echo "    Lock pages in memory > add the account), then log off and on (a restart is the sure way), then run this again."
  exit 2
fi
echo "right listed: $(whoami.exe /priv | tr -d '\r' | grep SeLockMemoryPrivilege)"
D=$(dirname "$0")
GL_RUN=190 bash "$D/guest_large_ab.sh" "$BUILD" chk market-mid market-spin 1 "-" "HOS_GUEST_LARGE=1 HOS_MEM_SPLIT=140" "$OWNER" || true
L=build/s5/gl-chk-B1/game_log.txt
cd /e/OOT/HeyListen
grep -a "HOS_GUEST_LARGE" "$L" | cut -c1-240
if grep -a -q "HOS_GUEST_LARGE: on" "$L" && grep -a -q "play: began" "$L" && ! grep -a -q -i "access violation\|commit of .* failed\|unhandled" "$L"; then
  echo "PASS: large pages on and the game played"
else
  echo "FAIL or not on: read the lines above and build/s5/gl-chk-B1/game_log.txt"; exit 1
fi
