# Copyright (C) 2026 Sacrappy
# Additional terms under GNU GPL v3 section 7(b): see ADDITIONAL-TERMS.md
"""RX_VK_PER_QUEUE_FENCES=0 (an old test switch: a fence waits for every queue's work) is ignored when the order thread is on.

Why: the order thread's present holds a frame's stopped work until the CPU's signal (RX_VK_ORDER_SIGNAL_MS, 2 s at most); a
fence that waits for every queue's work waits for that held work too, so a read of a GPU result and the present wait for each
other until the 2 s pass. A player had the line left in hookshot_env.txt from an old test and v0.4.4, where the order thread is
on by default on his machine, froze 2 s at a time (30 Nov 2026).

By the text of gpu/vk/vk_replay.cpp: per_queue_fences_off() asks order_thread_on() before it answers "off", answers false there,
logs one line that names both switches, and still answers true with the order thread off (the test switch keeps working for a
developer who sets RX_VK_ORDER_THREAD=0). Every user of the switch goes through that one function.

python -I -B tests/test_per_queue_fences_order_thread.py
"""
import re
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]


def function(text, head):
    i = text.index(head)
    j = text.index("{", i)
    depth = 0
    for k in range(j, len(text)):
        depth += {"{": 1, "}": -1}.get(text[k], 0)
        if depth == 0:
            return text[i:k + 1]
    raise SystemExit("FAIL: unbalanced " + head)


def need(c, msg):
    if not c:
        raise SystemExit("FAIL: " + msg)


def main():
    src = (ROOT / "gpu/vk/vk_replay.cpp").read_text(encoding="utf-8")
    f = function(src, "bool per_queue_fences_off() {")
    env = f.index('getenv("RX_VK_PER_QUEUE_FENCES")')
    unset = f.index("if (!e || atoi(e) != 0) return false;")
    order = f.index("if (order_thread_on()) {")
    last = f.rindex("return true;")
    need(env < unset < order < last, "the switch's own test, then the order thread's, then 'off': the order changed")
    block = function(f[order:], "if (order_thread_on()) {")
    need("logf(" in block and "RX_VK_PER_QUEUE_FENCES=0 is ignored" in block and "RX_VK_ORDER_THREAD" in block,
         "ignoring the switch must be said in the log, with both switches' names")
    need(block.rstrip().endswith("return false;\n        }") or re.search(r"return false;\s*}\s*$", block),
         "with the order thread on the switch must answer false")
    # (the developer's way to have both: RX_VK_PER_QUEUE_FENCES_FORCE=1, off unless set, said in the log, inside the order thread's case only)
    forced = function(block, "if (force && atoi(force) != 0) {")
    need('getenv("RX_VK_PER_QUEUE_FENCES_FORCE")' in block and block.index('getenv("RX_VK_PER_QUEUE_FENCES_FORCE")') < block.index("if (force && atoi(force) != 0) {"),
         "RX_VK_PER_QUEUE_FENCES_FORCE is not read before it is tested")
    need("logf(" in forced and "RX_VK_PER_QUEUE_FENCES_FORCE=1" in forced and "return true;" in forced,
         "the forced case must say so in the log and answer 'off'")
    need(block.index("if (force && atoi(force) != 0) {") < block.index("RX_VK_PER_QUEUE_FENCES=0 is ignored"),
         "the forced case comes before the ignored one")
    need(len(re.findall(r'getenv\("RX_VK_PER_QUEUE_FENCES_FORCE"\)', src)) == 1, "RX_VK_PER_QUEUE_FENCES_FORCE is read in one place only")
    need("static const bool v" in f, "the answer is decided once (the log line too)")
    # (declared before its first use: both functions sit in the same unnamed namespace)
    need(src.rindex("bool order_thread_on();", 0, src.index("bool per_queue_fences_off() {")) > 0, "order_thread_on is not declared before")
    # (nobody reads the variable beside this function)
    reads = [m.start() for m in re.finditer(r'getenv\("RX_VK_PER_QUEUE_FENCES"\)', src)]
    lo, hi = src.index("bool per_queue_fences_off() {"), src.index("bool per_queue_fences_off() {") + len(f)
    need(all(lo <= r < hi for r in reads), "RX_VK_PER_QUEUE_FENCES is read outside per_queue_fences_off()")
    for other in ("vk_memory.cpp", "vk_rbring.cpp", "vk_main.cpp"):
        p = ROOT / "gpu/vk" / other
        need(not p.exists() or "RX_VK_PER_QUEUE_FENCES" not in p.read_text(encoding="utf-8"), other + " reads the switch by itself")
    need(len(re.findall(r"per_queue_fences_off\(\)", src)) >= 8, "the fence paths no longer ask per_queue_fences_off()")
    print("per-queue fences vs order thread: ok")


if __name__ == "__main__":
    main()
