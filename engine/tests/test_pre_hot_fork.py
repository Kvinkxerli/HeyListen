"""The hot functions whose hot passes ran inside the emit (nx2/guest_locals.py _pre_hot, A64_HOT_FLAGS / A64_HOT_LOCALS) are known
to the process that writes the files, also when the emit runs in forked processes (nx2/chunks.py).

The lift's own call of hot_text is in the parent (a64_lift Lifter.write); guest_locals' hot_text leaves alone a function in
_pre_hot, which the emit fills. As a set it stayed in the workers: on Linux the parent ran hot_text a second time on every such
function, and the native helper names came out doubled (a64_fpx_nat_nat_add32_add32 and 13 more, which the link did not find).
Windows emits in one process and did not see it. This checks that _pre_hot is a counter the parallel emit sends back, that
nx2/lift.py hands it to chunks.write, and that the parent sees every entry a worker made.

python -I -B tests/test_pre_hot_fork.py
"""
import collections
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "nx2"))
import kit  # noqa: E402,F401  (a64-kit on the path)
import chunks  # noqa: E402
import guest_locals  # noqa: E402


def main():
    problems = []
    if not isinstance(guest_locals._pre_hot, dict):
        problems.append("guest_locals._pre_hot is a %s: the parallel emit sends back only counters (dicts)"
                        % type(guest_locals._pre_hot).__name__)
    lift = (ROOT / "nx2" / "lift.py").read_text(encoding="utf-8")
    call = lift[lift.index("chunks.write("):]
    call = call[:call.index(")\n") + 1]   # (the call, over its continuation lines)
    if "local_regs._pre_hot" not in call:
        problems.append("nx2/lift.py does not hand guest_locals._pre_hot to chunks.write: the workers' entries stay in them")
    if problems:
        raise SystemExit("FAIL:\n  " + "\n  ".join(problems))
    if "fork" not in chunks.multiprocessing.get_all_start_methods():
        print("no fork here: the emit runs in one process (the source checked)")
        return
    funcs = [0x80000000 + 16 * i for i in range(6000)]
    hot = {e for e in funcs if e % 3 == 0}

    def emit(e, texts):
        if e in hot:   # (as guest_locals' localize_regs does for a hot function with flag or register locals)
            guest_locals._pre_hot[e] = 1
        return "void f_%08x(Ctx *c) { }\n" % e, set()

    guest_locals._pre_hot.clear()
    stats = collections.Counter()
    out = list(chunks.parallel_emit(emit, funcs, {}, [stats, guest_locals._pre_hot], 4, run=500))
    if len(out) != len(funcs):
        raise SystemExit("FAIL: the emit gave %d functions of %d" % (len(out), len(funcs)))
    missing = [e for e in hot if e not in guest_locals._pre_hot]
    if missing:
        raise SystemExit("FAIL: %d of %d hot functions the workers marked are not in the parent's _pre_hot (f_%08x ...)"
                         % (len(missing), len(hot), missing[0]))
    print("ok: the %d hot functions 4 processes marked are in the parent's _pre_hot, and lift.py hands it to chunks.write"
          % len(hot))


if __name__ == "__main__":
    main()
