import sys, os, re, json
sys.path.insert(0, 'E:/OOT/HeyListen-wt/liftopt/engine/nx2')
os.environ.setdefault('OOT_EXEFS', 'E:/OOT/builder-work/exefs')
import kit, capstone
import image as eden_image
from capstone.arm64_const import *
img = eden_image.EdenImage(kit.need_exefs())
md = capstone.Cs(capstone.CS_ARCH_ARM64, capstone.CS_MODE_ARM); md.detail = True
starts = set(int(x, 16) for x in re.findall(r'^void f_([0-9a-f]+)\(Ctx', open('E:/OOT/builder-work/sa/gen/a64_table.c', errors='replace').read(), re.M))
print('functions', len(starts), file=sys.stderr)
def decode(pc):
    w = img.word(pc)
    return next(md.disasm(w.to_bytes(4, 'little'), pc), None)
def count(entry, cap=200000):
    seen = {}; work = [entry]
    while work:
        pc = work.pop()
        while pc not in seen and len(seen) < cap:
            ins = decode(pc)
            if ins is None: break
            seen[pc] = ins
            m = ins.mnemonic
            tgt = None
            for op in ins.operands:
                if op.type == ARM64_OP_IMM and (m=='b' or m.startswith('b.') or m in ('cbz','cbnz','tbz','tbnz')): tgt = op.imm  # last imm wins
            if m == 'ret' or m == 'br': break
            if m == 'b':
                if tgt is not None and tgt in starts and tgt != entry: break
                if tgt is not None: work.append(tgt)
                break
            if m == 'bl' or m == 'blr': pc += 4; continue
            if tgt is not None and m != 'bl': work.append(tgt)
            pc += 4
    return seen
if __name__ == '__main__':
    out = {}
    for a in sys.argv[1:]:
        s = count(int(a, 16))
        bl = {}; blr = 0; ld = st = fp = vec = 0; sti = 0
        for ins in s.values():
            m = ins.mnemonic
            if m == 'bl':
                t = [op.imm for op in ins.operands if op.type == ARM64_OP_IMM][-1]
                bl[t] = bl.get(t, 0) + 1
            elif m == 'blr': blr += 1
            elif m.startswith(('ld', 'prf')): ld += 1
            elif m.startswith('st'):
                st += 1
                if ins.op_str.split('[')[-1].startswith('sp'): sti += 1
            if m.startswith('f') and m not in ('fmov',): fp += 1
            if ins.op_str[:1] in 'vqd' and m not in ('ldr','str','ldp','stp','ldur','stur'): vec += 1
        out[a] = {'n': len(s), 'bl': len(bl), 'bl_sites': sum(bl.values()), 'callees': ['%x' % t for t in sorted(bl)][:12], 'blr': blr, 'ld': ld, 'st': st, 'st_sp': sti, 'fp': fp}
        print(a, out[a]['n'], file=sys.stderr)
    json.dump(out, open(os.environ.get('GOUT', 'gcount.json'), 'w'))
