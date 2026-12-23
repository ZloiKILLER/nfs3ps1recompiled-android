import sys,struct,bisect,re
from collections import defaultdict
from capstone import *
d,out=sys.argv[1],sys.argv[2]
LO=0x80010000; e=open(d+'/SLUS_006.20','rb').read()[2048:]; f=open(d+'/FRONT.BIN','rb').read(); FB=0x80010008
CODE_LO=0x80049000; 
Wm=struct.unpack('<%dI'%(len(e)//4),e); Wf=struct.unpack('<%dI'%(len(f)//4),f[:len(f)//4*4])
GTE={0x01:'RTPS',0x06:'NCLIP',0x0c:'OP',0x10:'DPCS',0x11:'INTPL',0x12:'MVMVA',0x13:'NCDS',0x14:'CDP',0x16:'NCDT',0x1b:'NCCS',0x1c:'CC',0x1e:'NCS',0x20:'NCT',0x28:'SQR',0x29:'DCPL',0x2a:'DPCT',0x2d:'AVSZ3',0x2e:'AVSZ4',0x30:'RTPT',0x3d:'GPF',0x3e:'GPL',0x3f:'NCCT'}
R=['zero','at','v0','v1','a0','a1','a2','a3','t0','t1','t2','t3','t4','t5','t6','t7','s0','s1','s2','s3','s4','s5','s6','s7','t8','t9','k0','k1','gp','sp','fp','ra']
md=Cs(CS_ARCH_MIPS,CS_MODE_MIPS32|CS_MODE_LITTLE_ENDIAN)
# extents of code by jr ra
def ext(W,base,lo):
    ra=[base+i*4 for i,x in enumerate(W) if x==0x03e00008 and base+i*4>=lo]; return ra
ram=ext(Wm,LO,CODE_LO); raf=ext(Wf,FB,FB)
class Img: pass
M=Img();M.W=Wm;M.b=LO;M.raw=e;M.n='main'; F=Img();F.W=Wf;F.b=FB;F.raw=f;F.n='front'
sp=lambda x:x>>16==0x27bd and x&0x8000
def last_cluster(ra):
    # drop isolated false hits after a gap > 32K
    r=[ra[0]]
    for a in ra[1:]:
        if a-r[-1]>0x4000: break
        r.append(a)
    return r
ram2=last_cluster(ram); raf2=last_cluster(raf)
M.hi=ram2[-1]+8; F.hi=raf2[-1]+8
# code start: walk back from the first jr ra to first prologue/entry not reached
def cstart(I,first):
    a=first
    while a-4>=I.b and md_ok(I.W[(a-4-I.b)//4]): a-=4
    return a
def md_ok(x):
    if x==0: return True
    op=x>>26
    return op in(0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,18,32,33,34,35,36,37,38,40,41,42,43,46,50,58) and not(op==0 and (x&63) not in(0,2,3,4,6,7,8,9,12,13,16,17,18,19,24,25,26,27,32,33,34,35,36,37,38,39,42,43))
M.lo=cstart(M,ram2[0]); F.lo=cstart(F,raf2[0])
starts={M:set(),F:set()}
for I in(M,F):
    for i in range((I.lo-I.b)//4,(I.hi-I.b)//4):
        x=I.W[i]
        if x>>26==3:
            t=(x&0x3ffffff)<<2|0x80000000
            if M.lo<=t<M.hi: starts[M].add(t)
            elif F.lo<=t<F.hi: starts[F].add(t)
ptrs=defaultdict(list)
for I in(M,F):
    for i,x in enumerate(I.W):
        a=I.b+i*4
        if I.lo<=a<I.hi: continue
        if x&3==0:
            for J in(M,F):
                if J.lo<=x<J.hi and J.W[(x-J.b)//4-2]==0x03e00008: starts[J].add(x); ptrs[x].append(a)
# after jr ra + delay: new function unless branch target inside
for I in(M,F):
    bt=set()
    for i in range((I.lo-I.b)//4,(I.hi-I.b)//4):
        x=I.W[i];op=x>>26
        if op in(1,4,5,6,7): o=(x&0xffff)-(0x10000 if x&0x8000 else 0); bt.add(I.b+i*4+4+o*4)
        if op==2: bt.add((x&0x3ffffff)<<2|0x80000000)
    I.bt=bt
    for i in range((I.lo-I.b)//4,(I.hi-I.b)//4):
        if I.W[i]==0x03e00008:
            a=I.b+i*4+8
            while a<I.hi and I.W[(a-I.b)//4]==0: a+=4
            if a<I.hi and a not in bt and (sp(I.W[(a-I.b)//4]) ): starts[I].add(a)
    starts[I].add(I.lo)
gp=None
for i,x in enumerate(Wm):
    if x>>16==0x3c1c and Wm[i+1]>>16==0x279c: gp=((x&0xffff)<<16)+((Wm[i+1]&0xffff)^0x8000)-0x8000; break
print('gp',hex(gp) if gp else None,'main code',hex(M.lo),hex(M.hi),'front code',hex(F.lo),hex(F.hi),'after main cluster ra',[hex(a) for a in ram if a>M.hi][:5])
def strat(a):
    for I in(F,M):
        if I.b<=a<I.b+len(I.raw) and not I.lo<=a<I.hi:
            b=I.raw[a-I.b:a-I.b+64].split(b'\0')[0]
            if len(b)>=4 and all(32<=c<127 or c in(9,10,13) for c in b): return b.decode().replace('\n','\\n').replace('\r','\\r')
    return None
callers=defaultdict(set); info={}
order={I:sorted(starts[I]) for I in(M,F)}
def fn(a):
    I=M if M.lo<=a<M.hi else F
    s=order[I];return s[bisect.bisect_right(s,a)-1]
for I in(M,F):
    for i in range((I.lo-I.b)//4,(I.hi-I.b)//4):
        x=I.W[i]
        if x>>26==3:
            t=(x&0x3ffffff)<<2|0x80000000
            if M.lo<=t<M.hi or F.lo<=t<F.hi: callers[t].add(fn(I.b+i*4))
for I in(M,F):
    L=[]; S=order[I]
    for k,s in enumerate(S):
        end=S[k+1] if k+1<len(S) else I.hi
        nf={'size':end-s,'calls':set(),'gte':set(),'hw':set(),'str':[],'sys':0,'glob':set(),'ind':0,'bios':None}
        L.append('\n==== F_%08X size=%d callers=%s%s'%(s,end-s,','.join('%08X'%c for c in sorted(callers[s])[:12])+('...' if len(callers[s])>12 else ''),' ptr_in_data=%s'%','.join('%08X'%p for p in ptrs[s][:4]) if s in ptrs else ''))
        hi={}
        for a in range(s,end,4):
            x=I.W[(a-I.b)//4]; op=x>>26; c=''
            if op==0x12:
                rs=x>>21&31
                if rs&16: t='gte %s (%x)'%(GTE.get(x&63,'?%02x'%(x&63)),x&0x1ffffff); nf['gte'].add(GTE.get(x&63,'?'))
                else: t='%s %s, $%d'%({0:'mfc2',2:'cfc2',4:'mtc2',6:'ctc2'}.get(rs,'cop2?'),R[x>>16&31],x>>11&31)
            elif op in(0x32,0x3a): t='%s $%d, %d(%s)'%('lwc2' if op==0x32 else 'swc2',x>>16&31,((x&0xffff)^0x8000)-0x8000,R[x>>21&31])
            else:
                q=next(md.disasm(struct.pack('<I',x),a),None); t=(q.mnemonic+' '+q.op_str).replace('$','') if q else '.word %08x'%x
            rs,rt=x>>21&31,x>>16&31; im=((x&0xffff)^0x8000)-0x8000; ref=None
            if op==0xf: hi[rt]=(x&0xffff)<<16
            elif op in(9,13) and rs in hi: ref=(hi[rs]+(im if op==9 else x&0xffff))&0xffffffff; hi[rt]=ref
            elif op>=0x20 and rs in hi: ref=(hi[rs]+im)&0xffffffff; (hi.pop(rt,None) if op<0x28 else None)
            elif op>=9 and rs==28 and gp: ref=gp+im
            elif op==0: hi.pop(x>>11&31,None)
            elif op in(8,9,10,11,12,13,14): hi.pop(rt,None)
            if ref:
                c='; %08X'%ref; z=strat(ref)
                if z: c+=' "%s"'%z; nf['str'].append(z)
                if 0x1f800000<=ref<0x1f800400: nf['hw'].add('scratch')
                elif 0x1f801000<=ref<0x1f803000: nf['hw'].add('%08X'%ref)
                elif LO<=ref<0x80200000:
                    nf['glob'].add(ref)
                    for J in(M,F):
                        if J.b<=ref<J.b+len(J.raw)-3 and ref&3==0:
                            v=J.W[(ref-J.b)//4]
                            if 0x1f801000<=v<0x1f803000: c+=' -> HW %08X'%v; nf['hw'].add('%08X'%v)
            if op==3: t2=(x&0x3ffffff)<<2|0x80000000; t='jal F_%08X'%t2; nf['calls'].add(t2)
            if op==0 and x&63==9: nf['ind']+=1
            if op==0 and x&63==12: nf['sys']+=1
            if x in(0x240a00a0,0x240a00b0,0x240a00c0): nf['bios']='%X0:%02X'%({0xa0:10,0xb0:11,0xc0:12}[x&0xff],I.W[(a-I.b)//4+2]&0xff)
            L.append('%s%08X %08x  %s  %s'%('>' if a in I.bt else ' ',a,x,t,c))
        info[s]=(I.n,nf)
    open(out+'/'+I.n+'.s','w').write('\n'.join(L))
with open(out+'/funcs.tsv','w') as o:
    o.write('addr\timg\tsize\tncallers\tncalls\tgte\thw\tbios\tsyscalls\tindirect\tdata_ptr\tstrings\n')
    for s,(n,v) in sorted(info.items(),key=lambda q:(q[1][0],q[0])):
        o.write('\t'.join(map(str,['%08X'%s,n,v['size'],len(callers[s]),len(v['calls']),','.join(sorted(v['gte'])),','.join(sorted(v['hw'])),v['bios'] or '',v['sys'],v['ind'],'y' if s in ptrs else '',' | '.join(v['str'])[:200]]))+'\n')
print({I.n:(len(order[I]),sum(1 for s in order[I] if not callers[s] and s not in ptrs)) for I in(M,F)})
