# Copyright (C) 2026 Sacrappy
# Additional terms under GNU GPL v3 section 7(b): see ADDITIONAL-TERMS.md
"""A state list record made before handle tables is prepared from its questions, and the probe that explains it keeps nothing.

2,354 of the shipped list's 2,356 records whose answers did not fit the start's translation were recorded without handle tables (their
translation had one or two single descriptors where this one has an array): their questions are asked again by the translation here, whose
variant is the one a draw makes, so the record is noted under it. The diagnostics' probe (RX_VK_STATE_LIST_DIAG) translates a record again as
the other kind of GPU would; it must destroy what it made and register no program. This checks the source for each of those and for the
reasons the log counts.
python -I -B tests/test_state_list_handle_tables.py
"""
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
draw = (ROOT / "gpu" / "vk" / "vk_draw.cpp").read_text(encoding="utf-8")
shader = (ROOT / "gpu" / "vk" / "vk_shader.cpp").read_text(encoding="utf-8")
failures = []


def need(ok, what):
    if not ok:
        failures.append(what)


# the start notes a record whose answers do not fit under the variant its questions give, only when all its questions were asked again
i = draw.index("else if (p && r.nquestions) {")
j = draw.index("variants_rederived++", i)
need(0 < j - i < 600 and "used == r.nquestions" in draw[i:j], "the re-derived variant needs every question of the record asked again")
need("variant_alias[mix(want[rec_program[variant_of[i]]].key, r.variant)] = p->variant" in draw[j:j + 400], "the record is aliased to the variant its questions give")
need("noted from the questions of a" in draw, "the log counts the records noted this way")

# the probe: the other mode is thread-local, host_info follows it, and a probe's program is destroyed and not kept
need("thread_local bool handle_tables_other_mode" in shader, "the probe's mode is per thread")
need("if (handle_tables_other_mode) h.support_handle_table_arrays" in shader.split("Shader::HostTranslateInfo host_info()")[1][:400], "host_info follows the probe's mode")
k = shader.index("if (handle_tables_other_mode) {   // (a probe")
need(shader.index("return nullptr;", k) < shader.index("programs[p->key]", k), "a probe returns before the program is registered")
need("vkDestroyShaderModule" in shader[k:k + 300], "a probe destroys the modules it made")
# and the stamp does not follow the probe
stamp = shader[shader.index("no_tables = 0x6e687462u") - 200:shader.index("no_tables = 0x6e687462u")]
need("handle_tables_on()" in stamp and "other_mode" not in stamp, "the program cache's stamp follows the device, not the probe")

if failures:
    print("\n".join("FAIL: " + f for f in failures))
    sys.exit(1)
print("ok: records made before handle tables are prepared from their questions; the probe keeps nothing")
