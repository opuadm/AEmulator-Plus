import difftest as d, struct, random
def s(v,b): v&=(1<<b)-1; return v-(1<<b) if v>>(b-1) else v
def lanes(x,b): return [(x>>(i*b))&((1<<b)-1) for i in range(64//b)]
def pack(ls,b): 
    r=0
    for i,v in enumerate(ls): r|=(v&((1<<b)-1))<<(i*b)
    return r
def sat(v,lo,hi): return max(lo,min(hi,v))
def run_neon(lines, wr, core):
    tl = d.translate(d.assemble_words(lines))
    body=[]; 
    for t in tl: body += t.split(';')
    def tr(block):
        ls=[l.strip() for l in block.split('\n') if l.strip()]; iw=[l for l in ls if d.is_iw(l)]
        tw=d.translate(d.assemble_words(iw)) if iw else []; r=[]; k=0
        for l in ls:
            if d.is_iw(l): r+=tw[k].split(';'); k+=1
            else: r.append(l)
        return ''.join(f'  {x}\n' for x in r)
    B = d.HEAD + tr(d.PRO_W)+tr(d.PRO_C)+tr(d.PRO_G)+''.join(f'  {l}\n' for l in body)+tr(d.EPI_W)+tr(d.EPI_C)+tr(d.EPI_G)+d.EPI_F+d.TAIL
    data = b''.join(struct.pack('<Q',x) for x in wr)+b''.join(struct.pack('<I',x) for x in core)+b'\0'*20
    out,e = d.run_prog(B,'cortex-a8',data)
    if out is None: raise RuntimeError(e)
    return struct.unpack('<16Q',out[:128]), struct.unpack('<5I',out[128:148])
import sys
rng=random.Random(11)
bad=0
N=int(sys.argv[1]) if len(sys.argv)>1 else 8
def chk(name, ok):
    global bad
    print(f'{name:12s}', 'ok' if ok else 'FAIL', flush=True); bad+= (not ok)
def rw():
    return [rng.getrandbits(64) if rng.random()<.6 else pack([rng.choice([0,1,0x7f,0x80,0xff,0x7fff,0x8000,0xffff,3,-5]) for _ in range(4)],16) for _ in range(16)]

# ---- iWMMXt2: wavg4/wavg4r and wmia*/wmiaw* (definitions: GCC iwmmxt2.md, Intel patent US 7,328,230) ----
ok2={}
for _ in range(N):
    wr=rw(); core=[rng.getrandbits(32) for _ in range(5)]
    if _ % 4 == 0: wr[2]=0xffffffffffffffff; wr[3]=0xffffffffffffffff        # extremes of the 10-bit sums
    if _ % 4 == 1: wr[2]=0x8000000080000000; wr[3]=0x8000000080000000        # (-2^31)^2 / (-2^15)^2 products
    a,b,acc=wr[2],wr[3],wr[1]
    for nm,c in (('wavg4',1),('wavg4r',2)):
        w,_=run_neon([f'{nm} wr1,wr2,wr3'],wr,core)
        A=lanes(a,8); B=lanes(b,8)
        exp=pack([((A[i]+B[i]+A[i+1]+B[i+1]+c)>>2) for i in range(7)]+[0],8)
        ok2[nm]=ok2.get(nm,True) and (w[1]==exp)
    for xy in ('bb','bt','tb','tt'):
        x=1 if xy[0]=='t' else 0; y=1 if xy[1]=='t' else 0
        for neg in ('','n'):
            sg=-1 if neg else 1
            w,_=run_neon([f'wmiaw{xy}{neg} wr1,wr2,wr3'],wr,core)
            expw=(acc+sg*s(lanes(a,32)[x],32)*s(lanes(b,32)[y],32))&(2**64-1)
            ok2[f'wmiaw{xy}{neg}']=ok2.get(f'wmiaw{xy}{neg}',True) and (w[1]==expw)
            w,_=run_neon([f'wmia{xy}{neg} wr1,wr2,wr3'],wr,core)
            ha=[s(v,16) for v in lanes(a,16)]; hb=[s(v,16) for v in lanes(b,16)]
            expn=(acc+sg*(ha[x]*hb[y]+ha[x+2]*hb[y+2]))&(2**64-1)
            ok2[f'wmia{xy}{neg}']=ok2.get(f'wmia{xy}{neg}',True) and (w[1]==expn)
for k,v in ok2.items(): chk(k,v)
print('iwmmxt2 failures:', bad)
