import sys
def load(fn):
    mem={}; seg=0; ext=0
    for ln in open(fn,errors='replace'):
        ln=ln.strip()
        if not ln.startswith(':'): continue
        b=bytes.fromhex(ln[1:]); n,a,t=b[0],(b[1]<<8)|b[2],b[3]; d=b[4:4+n]
        if t==0:
            base=seg*16+ext*65536
            for i,x in enumerate(d): mem[base+a+i]=x
        elif t==2: seg=(d[0]<<8)|d[1]; ext=0
        elif t==4: ext=(d[0]<<8)|d[1]; seg=0
    return mem
if __name__=='__main__':
    m=load(sys.argv[1]); lo,hi=min(m),max(m)
    img=bytearray(b'\xff'*(hi+1)); 
    for k,v in m.items(): img[k]=v
    open(sys.argv[2],'wb').write(img)
    # ranges
    ks=sorted(m); r=[]; s=ks[0]; p=s
    for k in ks[1:]:
        if k!=p+1: r.append((s,p)); s=k
        p=k
    r.append((s,p)); print(sys.argv[1], ' '.join('%X-%X'%x for x in r[:12]), len(r),'ranges')
