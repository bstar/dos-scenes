"""Reference model for SCENE.VGA packs: decoded pixels and the DAC at a scene time."""
import struct
def load(path):
    b=open(path,'rb').read();assert b[:4]==b'DSV1'
    w,h=struct.unpack_from('<HH',b,4);pal=list(b[8:776]);n=struct.unpack_from('<H',b,776)[0]
    cycles=[struct.unpack_from('<H4B',b,778+6*i)[:4] for i in range(n)];p=778+6*n;pix=bytearray()
    for _ in range(h):
        row=bytearray()
        while len(row)<w:
            c=b[p];p+=1
            if c<128: row+=b[p:p+c+1];p+=c+1
            else: row+=bytes([b[p]])*(257-c);p+=1
        assert len(row)==w;pix+=row
    return pix,pal,cycles
def jiffies(t): return t//28*3+(t%28)*3//28
def dac(pal,cycles,t):
    j=jiffies(t);out=list(pal)
    for period,a,e,flags in cycles:
        n=e-a+1;k=(j//period)%n
        for i in range(n):
            s=a+((i+k)%n if flags&2 else (i-k)%n);out[(a+i)*3:(a+i)*3+3]=pal[s*3:s*3+3]
    return out

# ---- Water shimmer (SHIMMER.CFG), mirroring src/vgascene.c exactly ----------
MAX_GLINTS,MAX_SPOTS=16,768
def load_shimmer(path):
    """(y0,y1,glints,strength,(r,g,b),water set) or None, as the runtime accepts it."""
    try:b=open(path,'rb').read()
    except FileNotFoundError:return None
    if not b or len(b)>=512:return None
    v=[]
    for tok in b.split():
        if not tok.isdigit() or len(tok)>3:return None
        v.append(int(tok))
    if len(v)<8 or any(x>255 for x in v[7:]):return None
    y0,y1,n,s,r,g,bl=v[:7]
    if y0>y1 or y1>199 or not n or n>MAX_GLINTS or s>64 or max(r,g,bl)>63:return None
    return y0,y1,n,s,(r,g,bl),set(v[7:])
def _hash(h):
    M=0xffffffff;h&=M;h^=h>>16;h=(h*0x7feb352d)&M;h^=h>>15;h=(h*0x846ca68b)&M;h^=h>>16;return h
def _shimmer_frame(pack,t):
    from pathlib import Path
    pack=Path(pack);pix,pal,cycles=load(pack/'SCENE.VGA');out=dac(pal,cycles,t);sh=load_shimmer(pack/'SHIMMER.CFG')
    if not sh:return pix,out
    y0,y1,n,s,rgb,water=sh;pix=bytearray(pix);length=lambda y:1+4*(y-y0)//(y1-y0+1)
    spots=[];seen=0;sw=load_swimmers(pack/'SWIM.VGA');swims=[(sw[0],sw[1],r) for r in sw[3]] if sw else []
    for y in range(y0+1,y1+1):
        if (y-y0)&1:continue
        row=pix[y*320:(y+1)*320];above=pix[(y-1)*320:y*320];L=length(y);x=1+(y*7)%10
        while x+L<320:
            c=row[x]
            if c in water and not any(swim_lane(s_,x,y,L) for s_ in swims) and row[x-1]==c and row[x+L]==c and all(row[x+k]==c and above[x+k]==c for k in range(L)):
                if len(spots)<MAX_SPOTS:spots.append((y,x,c))
                else:spots[seen%MAX_SPOTS]=(y,x,c)
                seen+=1
            x+=10
    if len(spots)<n:return pix,out
    an=load_anim(pack/'ANIM.VGA');used=set(pix)|(set(an[5]) if an else set());incyc=lambda i:any(a<=i<=e for _,a,e,_ in cycles)
    slots=[i for i in range(1,256) if i not in used and not incyc(i)][:n];n=len(slots)
    for k in range(n):
        period=1008+(k*373)%840;tk=t+k*1913;c,u=divmod(tk,period);h=_hash(c*16+k)
        if not (h>>8)&3:out[slots[k]*3:slots[k]*3+3]=[0,0,0];continue
        i=(len(spots)-k+n-1)//n;y,x,col=spots[k+n*((h>>12)%i)]
        e=u*128//period if u<period//2 else (period-u)*128//period
        m=e*s*(24+40*(y-y0)//(y1-y0+1))//4096
        out[slots[k]*3:slots[k]*3+3]=[(pal[col*3+j]*(64-m)+rgb[j]*m)>>6 for j in range(3)]
        for j in range(length(y)):pix[y*320+x+j]=slots[k]
    return pix,out

# ---- Drifting clouds (CLOUDS.VGA), mirroring src/vgascene.c ----------------
def load_clouds(path):
    """[(w,h,y,x0,ticks_per_pixel,sprite bytes)] or [] as the runtime accepts it."""
    try:b=open(path,'rb').read()
    except FileNotFoundError:return []
    if len(b)<6 or b[:4]!=b'DSC1':return []
    n=struct.unpack_from('<H',b,4)[0]
    if not n or n>8 or len(b)<6+10*n:return []
    out=[];p=6+10*n
    for i in range(n):
        w,h,y,x0,sp=struct.unpack_from('<HHHhH',b,6+10*i)
        if not w or w>320 or not h or h>200 or y>200-h or not sp or x0<-w or x0>319:return []
        out.append([w,h,y,x0,sp,p]);p+=w*h
    if p>len(b) or p-6-10*n>60000:return []
    return [(w,h,y,x0,sp,b[o:o+w*h]) for w,h,y,x0,sp,o in out]
def cloud_x(w,x0,sp,t):return ((x0+w)+t//sp)%(320+w)-w
# ---- Twinkling stars (TWINKLE.VGA), mirroring src/vgascene.c -------------
def load_twinkles(path):
    """[(state function args, [(x,y,half,dim)])] or [] as the runtime accepts it."""
    try:b=open(path,'rb').read()
    except FileNotFoundError:return []
    if len(b)<8 or b[:4]!=b'DST1':return []
    n,m=struct.unpack_from('<HH',b,4)
    if not n or n>128 or not m or m>1024 or len(b)<8+14*n+5*m:return []
    px=[struct.unpack_from('<HBBB',b,8+14*n+5*i) for i in range(m)]
    stars=[]
    for i in range(n):
        period,phase,soft,ds,dt,first,count=struct.unpack_from('<7H',b,8+14*i)
        if not period or phase>=period or soft>=period or ds>soft or dt>soft-ds or not count or first>m or count>m-first:return []
        stars.append((period,phase,soft,ds,dt,px[first:first+count]))
    if any(x>=320 or y>=200 for x,y,_,_ in px):return []
    return stars
def star_state(period,phase,soft,ds,dt,t):
    u=(t+phase)%period;return 2 if ds<=u<ds+dt else 1 if u<soft else 0
# ---- Swimmers (SWIM.VGA), mirroring src/vgascene.c -------------------------
def load_swimmers(path):
    """(w,h,frames bytes,[records]) or None as the runtime accepts it."""
    try:b=open(path,'rb').read()
    except FileNotFoundError:return None
    if len(b)<12 or b[:4]!=b'DSW1':return None
    w,h,fr,n=struct.unpack_from('<4H',b,4)
    if not 0<w<=64 or not 0<h<=32 or not 0<fr<=64 or not 0<n<=8:return None
    size=18*n+fr*w*h
    if size>60000 or len(b)<12+size:return None
    recs=[struct.unpack_from('<9H',b,12+18*i) for i in range(n)]
    for period,phase,x0,y,dist,tpp,flags,f0,fc in recs:
        if (not period or phase>=period or not dist or not tpp or dist*tpp>period or not fc or f0>=fr or fc>fr-f0
            or y+h>200 or x0+w>320 or (x0<dist-1 if flags&1 else x0+dist-1+w>320)):return None
    return w,h,b[12+18*n:12+size],recs
def swimmer_at(rec,t):
    """(x,frame) of a swimmer at scene tick t, or None while it is away."""
    period,phase,x0,y,dist,tpp,flags,f0,fc=rec
    u=(t+phase)%period;d=u//tpp
    if d>=dist:return None
    return (x0-d if flags&1 else x0+d),f0+u*fc//(dist*tpp)
def swim_lane(sw,x,y,L):
    """Does a glint spot lie in the swimmer's lane (whole 4-pixel columns)?"""
    w,h,(period,phase,x0,y0,dist,tpp,flags,f0,fc)=sw
    left=x0-(dist-1) if flags&1 else x0;right=left+dist-1+w;left&=~3;right=(right+3)&~3
    return y0<=y<y0+h and x<right and x+L>left
# ---- Flying birds (BIRDS.VGA), mirroring src/vgascene.c --------------------
def load_birds(path):
    """(w,h,frames bytes,[bird records]) or None as the runtime accepts it."""
    try:b=open(path,'rb').read()
    except FileNotFoundError:return None
    if len(b)<12 or b[:4]!=b'DSB1':return None
    w,h,fr,n=struct.unpack_from('<4H',b,4)
    if not 0<w<=64 or not 0<h<=32 or not 0<fr<=32 or not 0<n<=16 or len(b)<12+20*n+fr*w*h:return None
    birds=[struct.unpack_from('<10H',b,12+20*i) for i in range(n)]
    for period,phase,speed,y,flags,bob,bt,ft,f0,fc in birds:
        if not period or phase>=period or not speed or (320+w)*speed>period or not bt or not ft or not fc or f0>=fr or fc>fr-f0 or y<bob or y+h+bob>200:return None
    return w,h,b[12+20*n:12+20*n+fr*w*h],birds
def bird_at(w,bird,t):
    """(x,y,frame) of a bird at scene tick t, or None while it is away."""
    period,phase,speed,y,flags,bob,bt,ft,f0,fc=bird
    u=(t+phase)%period;d=u//speed
    if d>=320+w:return None
    b=u%bt;tri=abs(2*b-bt)
    return (320-d if flags&1 else d-w),y+tri*2*bob//bt-bob,f0+(u//ft)%fc
# ---- Animated patch (ANIM.VGA), mirroring src/vgascene.c -------------------
def load_anim(path):
    """(x,y,w,h,[(frame,ticks)],pixels) or None as the runtime accepts it."""
    try:b=open(path,'rb').read()
    except FileNotFoundError:return None
    if len(b)<16 or b[:4]!=b'DSA1':return None
    x,y,w,h,fr,n=struct.unpack_from('<6H',b,4)
    if not w or not h or x>=320 or y>=200 or w>320-x or h>200-y or not fr or not 0<n<=1024:return None
    size=4*n+fr*w*h
    if size>60000 or len(b)<16+size:return None
    steps=[struct.unpack_from('<2H',b,16+4*i) for i in range(n)]
    if any(f>=fr or not d for f,d in steps):return None
    return x,y,w,h,steps,b[16+4*n:16+size]
def anim_frame(steps,t):
    u=t%sum(d for _,d in steps)
    for f,d in steps:
        if u<d:return f
        u-=d
def frame(pack,t):
    """Pixels and DAC of the shown page at scene tick t (after the fade)."""
    from pathlib import Path
    pix,out=_shimmer_frame(pack,t);pix=bytearray(pix)
    an=load_anim(Path(pack)/'ANIM.VGA')
    if an:
        x,y,w,h,steps,px=an;f=anim_frame(steps,t)
        for r in range(h):pix[(y+r)*320+x:(y+r)*320+x+w]=px[(f*h+r)*w:(f*h+r+1)*w]
    for period,phase,soft,ds,dt,px in load_twinkles(Path(pack)/'TWINKLE.VGA'):
        st=star_state(period,phase,soft,ds,dt,t)
        if st:
            for x,y,half,dim in px:pix[y*320+x]=dim if st==2 else half
    birds=load_birds(Path(pack)/'BIRDS.VGA')
    def paint_birds(front):
        if not birds:return
        w,h,spr,recs=birds
        for rec in recs:
            at=bird_at(w,rec,t)
            if not at or bool(rec[4]&2)!=front:continue
            x,y,f=at
            for r in range(h):
                for sx in range(w):
                    v=spr[(f*h+r)*w+sx]
                    if v and 0<=x+sx<320:pix[(y+r)*320+x+sx]=v
    sw=load_swimmers(Path(pack)/'SWIM.VGA')
    if sw:
        w,h,spr,recs=sw
        for rec in recs:
            at=swimmer_at(rec,t)
            if not at:continue
            x,f=at
            for r in range(h):
                for sx in range(w):
                    v=spr[(f*h+r)*w+sx]
                    if v:pix[(rec[3]+r)*320+x+sx]=v
    paint_birds(False)   # far birds behind the clouds
    for w,h,y,x0,sp,spr in load_clouds(Path(pack)/'CLOUDS.VGA'):
        x=cloud_x(w,x0,sp,t)
        for r in range(h):
            for sx in range(w):
                v=spr[r*w+sx]
                if v and 0<=x+sx<320:pix[(y+r)*320+x+sx]=v
    paint_birds(True)    # near birds in front
    return pix,out
