# Copyright (C) 2026 Sacrappy

"""Intel's Windows driver faulting inside vkGetPipelineCacheData does not end the game (CRASH1, issue 55).

25 of the reports of v0.4.2 to v0.4.4 are one crash: igvk64.dll reads through a null object (+0x170, +0x258, +0x2f8) inside the
fetch of the pipeline cache's data that gpu/vk/vk_draw.cpp makes as the precompile ends, on the precompile's thread, on UHD 610,
620, 730, 750 and Iris Xe; the player's next start does the same. The fetch is made under a Windows exception guard on Intel's
Windows driver (RX_VK_PCACHE_GUARD=1: any GPU, 0: off). The check reads the source for: every fetch of the data in
gpu/vk/vk_draw.cpp going through pcache_get_data (nothing else calls vkGetPipelineCacheData on the cache), the guard's __try
in a function of its own with no C++ object in it, on by default for vendor 0x8086 on Windows only, a fault marking the cache
unusable for the builds of the session (they get no cache) and for the fetches of this driver's later starts (a note beside the
cache file with the driver's version), and a save asked after a fault returning at once.
"""
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]


def main():
    src = (ROOT / "gpu/vk/vk_draw.cpp").read_text(encoding="utf-8")
    fails = []

    def check(cond, msg):
        if not cond:
            fails.append(msg)

    calls = [m.start() for m in re.finditer(r"vkGetPipelineCacheData\(", src)]
    wrapper = src.index("VkResult pcache_get_data(size_t* n, void* data) {")
    wrapper_end = src.index("\n}\n", wrapper)
    guarded = src.index("__declspec(noinline) VkResult guarded_cache_data(")
    guarded_end = src.index("\n}\n", guarded)
    for at in calls:
        line_start = src.rfind("\n", 0, at) + 1
        line = src[line_start:src.index("\n", at)].lstrip()
        if line.startswith("//"):
            continue
        check(guarded < at < guarded_end or wrapper < at < wrapper_end,
              "vkGetPipelineCacheData called outside pcache_get_data: " + line[:90])
    check(src.count("pcache_get_data(") >= 6, "the fetches of the cache's data (init, the mapped save, the save's fetch, both play-file saves) use it")

    body = src[guarded:guarded_end]
    check("__try {" in body and "__except (1) {" in body and "GetExceptionCode()" in body,
          "guarded_cache_data: the call in a __try that catches every exception and says its code")
    check("std::" not in body and "logf(" not in body, "guarded_cache_data: no C++ object or logging inside the __try function")
    on = src[src.index("bool pcache_guard_on() {"):]
    on = on[:on.index("\n}\n")]
    check('getenv("RX_VK_PCACHE_GUARD")' in on and "dev.props.vendorID == 0x8086" in on, "on by default for Intel, RX_VK_PCACHE_GUARD overrides")
    check(on.index("#ifdef _WIN32") < on.index("0x8086") < on.index("#else"), "on by default for Windows only")
    check("return false;" in on[on.index("#else"):], "off by default elsewhere")

    wrap = src[wrapper:wrapper_end]
    check("pcache_poisoned.store(true" in wrap and "pcache_fetch_faulted.store(true" in wrap, "a fault marks the cache unusable and the fetches stopped")
    check("pcache_fault_note_path()" in wrap and "dev.props.driverVersion" in wrap, "a fault writes the note with the driver's version")
    check(wrap.index("pcache_fetch_faulted.load") < wrap.index("guarded_cache_data("), "no fetch after a fault")
    init = src[src.index("void pcache_init() {"):]
    init = init[:init.index("pcache_loaded = ")]
    check("fopen(pcache_fault_note_path()" in init and "== (unsigned)dev.props.driverVersion" in init and "pcache_fetch_faulted = true" in init,
          "pcache_init: a note of the same driver's version stops the fetches of this start")
    check("pcache_poisoned" not in init, "a note of an earlier start does not take the cache from the builds (the fault was in the fetch)")
    usable = src[src.index("VkPipelineCache pcache_usable() {"):]
    usable = usable[:usable.index("\n")]
    check("pcache_poisoned.load" in usable and "VK_NULL_HANDLE" in usable, "pcache_usable: none after a fault of this session")
    check(src.count("if (cache) cache = pcache_usable();") == 2, "both guarded builds with the cache hold take it from pcache_usable")
    save = src[src.index("void pipeline_cache_save(bool force) {"):]
    save = save[:save.index("pcache_released.load()")]
    check("pcache_fetch_faulted.load" in save, "pipeline_cache_save returns after a fault")
    for f in fails:
        print("FAIL:", f)
    if not fails:
        print("pcache fault guard: ok")
    return 1 if fails else 0


if __name__ == "__main__":
    sys.exit(main())
