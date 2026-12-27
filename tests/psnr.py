import sys, math, array
a=open(sys.argv[1],'rb').read(); b=open(sys.argv[2],'rb').read(); W,H=800,480
assert len(a)==len(b)==W*H*4,(len(a),len(b))
worst=(100,None); tot=0
for ty in range(0,H,16):
    for tx in range(0,W,16):
        e=0
        for y in range(ty,ty+16):
            o=(y*W+tx)*4; p=a[o:o+64]; q=b[o:o+64]
            for c in range(3): e+=sum((u-v)**2 for u,v in zip(p[c::4],q[c::4]))
        tot+=e; m=e/768; d=99 if m==0 else 10*math.log10(65025/m)
        worst=min(worst,(d,(tx,ty)))
m=tot/(W*H*3); print('PSNR %.1f dB, worst block %.1f dB at %s'%(99 if m==0 else 10*math.log10(65025/m),*worst))
