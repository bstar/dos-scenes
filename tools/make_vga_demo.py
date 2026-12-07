#!/usr/bin/env python3
"""Generate an original, redistributable 256-colour night-harbour scene for the
VGA runtime: a sky gradient, stars, a lighthouse, a campfire and water whose
light is animated purely by palette cycles. Writes SCENE.VGA, music and config."""
from pathlib import Path
import argparse,math,random,shutil,struct
ROOT=Path(__file__).resolve().parents[1]

def packbits_row(row):
    out=bytearray();i=0;n=len(row)
    while i<n:
        j=i
        while j<n and j-i<128 and row[j]==row[i]:j+=1
        if j-i>=3:out+=bytes([257-(j-i),row[i]]);i=j;continue
        j=i
        while j<n and j-i<128 and not (j+2<n and row[j]==row[j+1]==row[j+2]):j+=1
        out+=bytes([j-i-1])+bytes(row[i:j]);i=j
    return out

def write_scene(path,pixels,palette,cycles,w=320,h=200):
    """SCENE.VGA: 'DSV1', u16 w,h, 768 6-bit palette, u16 count,
    count*(u16 period_jiffies,u8 start,u8 end,u8 flags,u8 0), PackBits rows."""
    assert len(pixels)==w*h and len(palette)==768 and all(0<=v<64 for v in palette)
    b=bytearray(b'DSV1')+struct.pack('<HH',w,h)+bytes(palette)+struct.pack('<H',len(cycles))
    for period,a,e,flags in cycles:b+=struct.pack('<H4B',period,a,e,flags,0)
    for y in range(h):b+=packbits_row(pixels[y*w:(y+1)*w])
    path.write_bytes(b);return len(b)

# Bird silhouettes: a gull and a distant bird, each up/mid/down/mid wing beats.
BIRD_W,BIRD_H=9,5
BIRD_ART=[
 ["##.....##","..#...#..","...#.#...","....#....","........."],
 [".........","##.....##","..##.##..","....#....","........."],
 [".........","....#....","..##.##..",".#.....#.","#.......#"],
 [".........","##.....##","..##.##..","....#....","........."],
 [".........",".........","..#...#..","...#.#...","....#...."],
 [".........",".........","..##.##..","....#....","........."],
 [".........",".........","...###...","..#...#..","........."],
 [".........",".........","..##.##..","....#....","........."],
]
def bird_frames(big,small):
    return bytes((big if k<4 else small) if ch=='#' else 0 for k,f in enumerate(BIRD_ART) for row in f for ch in row)
def flight_plan(period,y_flock,y_pair,flock_speed=42,pair_speed=72,spread=5):
    """A V of five gulls crossing right to left in front of the clouds, and half
    a period later a pair of distant birds behind them going left to right: (period,phase,speed,y,flags,bob,
    bob_ticks,flap_ticks,frame0,frames) per bird."""
    birds=[]
    for k,(dx,dy) in enumerate([(0,0),(11,-spread),(11,spread),(22,-2*spread),(22,2*spread)]):
        birds.append((period,(period-dx*flock_speed)%period,flock_speed,y_flock+dy,3,1,1400+k*170,64+k*5,0,4))
    for k,dx in enumerate([0,14]):
        birds.append((period,(period//2-dx*pair_speed)%period,pair_speed,y_pair+k*3,0,1,1900+k*300,52+k*7,4,4))
    return birds
def write_birds(path,big,small,plan):
    b=b'DSB1'+struct.pack('<4H',BIRD_W,BIRD_H,len(BIRD_ART),len(plan))
    for rec in plan:b+=struct.pack('<10H',*rec)
    path.write_bytes(b+bird_frames(big,small));return len(b)
FIN=["#...","##..","##=.","###="]   # a small fin moving right ('=' lit edge)
def fin_frames(dark,lit,wake):
    """8 frames of 10x5 (ripple, rising, two gliding wakes, sinking, ripple), then the same facing left."""
    out=b'';left=b''
    for k,show in enumerate([0,2,3,4,4,3,2,0]):
        g=[[0]*10 for _ in range(5)]
        for r in range(show):
            for i,ch in enumerate(FIN[r]):
                if ch!='.':g[4-show+r][5+i]=lit if ch=='=' else dark
        for x in range(1+(k&1),10,2):g[4][x]=g[4][x] or wake
        out+=bytes(v for row in g for v in row);left+=bytes(v for row in g for v in row[::-1])
    return out+left
def write_swimmers(path,dark,lit,wake,plan):
    """SWIM.VGA: per swimmer (period,phase,x0,y,distance,ticks_per_pixel,flags,frame0,frames)."""
    b=b'DSW1'+struct.pack('<4H',10,5,16,len(plan))
    for rec in plan:b+=struct.pack('<9H',*rec)
    path.write_bytes(b+fin_frames(dark,lit,wake));return len(b)
def write_anim(path,x,y,w,h,frames,steps):
    """ANIM.VGA: 'DSA1', u16 x,y,w,h,frames,steps, steps*(u16 frame,u16 ticks), frames*w*h opaque pixels."""
    assert all(len(f)==w*h for f in frames) and all(0<=f<len(frames) and 0<d<65536 for f,d in steps)
    b=bytearray(b'DSA1')+struct.pack('<6H',x,y,w,h,len(frames),len(steps))
    for f,d in steps:b+=struct.pack('<2H',f,d)
    for f in frames:b+=bytes(f)
    path.write_bytes(b);return len(b)
DEMO_SITTER=[  # an original seated figure by the demo campfire: rest, hand up, wave
 ["....","..#.",".##.",".##.","###.","#..#"],
 ["...#","..##",".##.",".##.","###.","#..#"],
 ["..#.","..##",".##.",".##.","###.","#..#"],
]
def main():
    ap=argparse.ArgumentParser();ap.add_argument('--output',type=Path,default=ROOT/'build/scenes/vgademo');a=ap.parse_args()
    d=a.output;d.mkdir(parents=True,exist_ok=True);rng=random.Random(2026)
    pal=[0]*768
    def setc(i,r,g,b):pal[i*3:i*3+3]=[min(63,max(0,int(v))) for v in (r,g,b)]
    for i in range(64):setc(16+i,2+i*0.15,3+i*0.25,10+i*0.6)          # sky 16..79
    for i in range(32):setc(80+i,1+i*0.1,2+i*0.2,8+i*0.5)             # water 80..111
    for i in range(16):setc(112+i,3+i*0.6,4+i*0.8,6+i*1.2)            # land 112..127
    setc(1,63,63,58);setc(2,40,44,52);setc(3,22,24,30)                  # stars
    for i,(r,g,b) in enumerate([(63,40,8),(63,52,16),(58,26,4),(48,16,2)]):setc(224+i,r,g,b)  # fire
    for i in range(8):setc(232+i,10+i*7,10+i*7,8+i*5)                   # beam sweep 232..239
    for i,(r,g,b) in enumerate([(30,40,58),(12,18,34),(18,26,44),(8,12,26)]):setc(240+i,r,g,b) # glints
    W,H=320,200;p=bytearray(W*H)
    horizon=140
    hill=[int(118+14*math.sin(x/37)+8*math.sin(x/11+1)) for x in range(W)]
    for y in range(H):
        for x in range(W):
            if y<horizon:p[y*W+x]=16+min(63,y*64//horizon) if y<hill[x] else 112+min(15,(y-hill[x])//2+(x*3+y)%3)
            else:p[y*W+x]=80+min(31,(y-horizon)*32//(H-horizon))
    for _ in range(140):
        x,y=rng.randrange(W),rng.randrange(100)
        if y<hill[x]-4:p[y*W+x]=rng.choice([1,2,2,3,3,3])
    for y in range(horizon+2,H,3):                                      # glints, phase by row
        for x in range(rng.randrange(6),W,rng.randrange(9,17)):
            for k in range(rng.randrange(2,6)):
                if x+k<W:p[y*W+x+k]=240+(x//7+y)%4
    for y in range(82,hill[250]):                                       # lighthouse
        for x in range(246,255):p[y*W+x]=113 if x<250 else 118
    for y in range(76,82):
        for x in range(244,257):p[y*W+x]=232+(x-244)*8//13
    for y in range(120,128):                                            # campfire
        for x in range(150,160):
            if abs(x-155)<=(y-119)//2+1:p[y*W+x]=224+(x+y)%4
    for y in range(horizon,horizon+18):                                 # fire reflection
        for x in range(152,159):
            if (x+y)%3==0:p[y*W+x]=224+(y%4)
    cycles=[(8,224,227,0),(12,232,239,0),(20,240,243,0)]
    size=write_scene(d/'SCENE.VGA',p,pal,cycles)
    shutil.copyfile(ROOT/'build/scenes/demo/DEMO.OPL',d/'DEMO.OPL')
    (d/'PLAYLIST.CFG').write_text('DEMO.OPL\r\n');(d/'SCENE.CFG').write_text('NAME Night harbour (VGA demo)\r\n')
    # Drifting clouds: lens-shaped sprites in the lightest sky colours (0 is clear).
    blob=bytearray(b'DSC1')+struct.pack('<H',2);data=bytearray()
    for w,h,y,x0,speed in [(44,9,22,30,280),(30,7,48,170,420)]:
        for r in range(h):
            for c in range(w):
                e=((c-w/2)/(w/2))**2+((r-h/2)/(h/2))**2
                data.append(0 if e>1 else 79-min(9,int(e*8)+(r>h//2)*3))
        blob+=struct.pack('<HHHhH',w,h,y,x0,speed)
    (d/'CLOUDS.VGA').write_bytes(bytes(blob+data))
    # Moving glints on flat water: rows, glint count, strength, tint RGB, water colours.
    # Twinkling stars: the brightest ones fade to half (2) and dim (3) in turn.
    bright=[(x,y) for y in range(100) for x in range(W) if p[y*W+x]==1][:16]
    period=2240;stars=b'';pixels=b''
    for i,(x,y) in enumerate(bright):
        stars+=struct.pack('<7H',period,i*period//len(bright),288,48,192,i,1);pixels+=struct.pack('<HBBB',x,y,2,3)
    (d/'TWINKLE.VGA').write_bytes(b'DST1'+struct.pack('<HH',len(bright),len(bright))+stars+pixels)
    write_birds(d/'BIRDS.VGA',112,24,flight_plan(8960,40,64,flock_speed=20,pair_speed=26))
    write_swimmers(d/'SWIM.VGA',112,116,100,[(4480,0,40,160,60,28,0,0,8),(6720,3000,250,176,80,28,1,8,8)])
    ax,ay=162,121;frames=[]
    for art in DEMO_SITTER:
        f=bytearray(p[(ay+r)*W+ax+c] for r in range(6) for c in range(4))
        for r,row in enumerate(art):
            for c,ch in enumerate(row):
                if ch=='#':f[r*4+c]=3
        frames.append(f)
    write_anim(d/'ANIM.VGA',ax,ay,4,6,frames,[(0,1680),(1,140),(2,140),(1,140),(2,140),(1,140),(0,2240),(1,560)])
    (d/'SHIMMER.CFG').write_text('142 199 12 48 50 56 63\r\n'+' '.join(str(80+i) for i in range(32))+'\r\n')
    print(d,size)
if __name__=='__main__':main()
