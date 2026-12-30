import sys,re,json,bisect,collections
sys.path.insert(0,'E:/OOT/HeyListen-wt/liftopt/tools/bench')
import hot40 as H
mp,exe=sys.argv[1],sys.argv[2]
addrs,names=H.load_map(mp)
nameat={n:addrs[i] for i,n in enumerate(names) if n.startswith('f_') and '.' not in n}
d=json.load(open('hot40d.json'))
top=[r['fn'] for r in d['rows']]
cache={}
def sym(fr):
    r=cache.get(fr)
    if r is None:
        mod,_,off=fr.rpartition('+'); r=mod
        if mod=='HeyListen.exe':
            i=bisect.bisect_right(addrs,int(off,16))-1; r=names[i] if i>=0 else mod
        cache[fr]=r
    return r
want=set(top)
leaf=collections.defaultdict(collections.Counter)
for path in sys.argv[3:]:
    for line in open(path,errors='replace'):
        head,_,stack=line.partition('|')
        if '#' not in stack: continue
        fr=stack.split(';'); 
        tags=[x for x in fr if x.startswith('#')]
        try: jf=int(tags[-1][1:].partition(':')[0],16)
        except: continue
        if jf not in H.CRIT: continue
        f0=fr[0]
        if not f0.startswith('HeyListen.exe+'): continue
        n=sym(f0)
        if n in want: leaf[n][int(f0.rpartition('+')[2],16)]+=1
tot=collections.Counter(); ex=[]
pool=collections.Counter(); regs=collections.Counter(); kinds=collections.Counter(); neark=collections.Counter(); N=0
for fn in top:
    if fn not in leaf: continue
    base=nameat[fn]; j=bisect.bisect_right(addrs,base); end=min(addrs[j],base+3000000)
    ins=H.disasm(exe,base,end)
    ctx=None
    for _,t in ins[:60]:
        m=re.match(r'movq\s+%rcx, (%\w+)',t)
        if m: ctx=m.group(1);break
    ctx=ctx or '%rcx'
    cls=[H.xclass(t,ctx) for _,t in ins]
    starts=[a for a,_ in ins]
    calls=[i for i,t in enumerate(ins) if t[1].startswith('call')]
    for rva,c in leaf[fn].items():
        p=bisect.bisect_right(starts,rva)-2
        if p<0: continue
        N+=c; pool[cls[p]]+=c
        if cls[p]=='ctx_gpr':
            t=ins[p][1]; m=re.search(r'(0x[0-9a-f]+)?\(%\w+\)',t)
            disp=int(m.group(1),16) if m and m.group(1) else 0
            reg='x%d'%(disp//8)
            ld = not re.match(r'mov[a-z]*\s+[^,]+,\s*(0x[0-9a-f]+)?\(',t)
            regs[reg]+=c; kinds['load' if ld else 'store']+=c
            k=bisect.bisect_left(calls,p); dist=min([abs(p-calls[q]) for q in (k-1,k) if 0<=q<len(calls)] or [999])
            neark['<=12 of a call' if dist<=12 else 'farther']+=c
print('samples',N,'ctx_gpr',sum(regs.values()),'%.1f%%'%(100*sum(regs.values())/N))
print(kinds,neark)
print([(k,v,'%.1f%%'%(100*v/N)) for k,v in regs.most_common(10)])
print({k:'%.1f%%'%(100*v/N) for k,v in pool.most_common()})
