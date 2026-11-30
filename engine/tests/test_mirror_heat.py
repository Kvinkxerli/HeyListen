# Copyright (C) 2026 Sacrappy
# Additional terms under GNU GPL v3 section 7(b): see ADDITIONAL-TERMS.md
"""The mirrors by heat (Longshot #1141, mage_92, ported on fix/small-vram): the pieces are in vk_memory.cpp, in the places
the port reads them, and the on/off switch and its rows are documented.
"""
import pathlib
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent
mem = (ROOT / "gpu" / "vk" / "vk_memory.cpp").read_text(encoding="utf-8")
doc = (ROOT / "docs" / "development.md").read_text(encoding="utf-8")

need = [
    "uint64_t heat = 0;",
    "static uint64_t heat_of(uint64_t size)",
    "__atomic_fetch_add(&p->heat, Pool::heat_of(size), __ATOMIC_RELAXED);",
    "uint64_t mirror_hot_bytes()",
    "uint64_t mirror_small_cap()",
    "bool mirror_heat_on()",
    "void mirrors_by_heat()",
    "if (rec_epoch() % 64 == 0 && !mirror_wanted.empty()) mirrors_by_heat();",
    "std::stable_sort(mirror_wanted.begin(), mirror_wanted.end()",
    "if (rec_epoch() < p->retry_epoch) {",
    "const bool small_full = mirror_heat_on()",
    "const bool again = mirror_heat_on() && p->refusals < 8;",
    'logf("vk: mirrors by heat: pool %#llx',
]
problems = [f"vk_memory.cpp lacks: {s}" for s in need if s not in mem]
for word in ("RX_VK_MIRROR_HEAT", "RX_VK_MIRROR_SMALL_PCT", "RX_VK_MIRROR_HOT_MB", "RX_VK_MIRROR_HEAT_CAP_KB"):
    if word not in doc:
        problems.append(f"docs/development.md does not name {word}")
if problems:
    print("FAIL:", "; ".join(problems))
    sys.exit(1)
print("PASS: the mirrors by heat are in vk_memory.cpp at their places, and the switches are documented")
