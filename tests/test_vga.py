#!/usr/bin/env python3
"""Real DOS VGA output: pixels and the DAC (palette cycles, water glints, drifting clouds, twinkling stars, birds, swimmers and the animated patch) at several scene times."""
from pathlib import Path
import os,subprocess,shutil,re,argparse
import vgaref
R=Path(__file__).resolve().parents[1];p=argparse.ArgumentParser();p.add_argument('--pack',type=Path,default=R/'build/scenes/vgademo');a=p.parse_args()
box=os.environ.get('DOSBOX') or shutil.which('dosbox-x')
if not box:raise SystemExit('Set DOSBOX to DOSBox-X or put dosbox-x on PATH')
seen=set();glints=0;cloud_frames=set();twinkles=0;stars=vgaref.load_twinkles(a.pack/'TWINKLE.VGA');birds=vgaref.load_birds(a.pack/'BIRDS.VGA');flying=0;swim=vgaref.load_swimmers(a.pack/'SWIM.VGA');swum=0;anim=vgaref.load_anim(a.pack/'ANIM.VGA');poses=set()
assert anim or not (a.pack/'ANIM.VGA').exists(),'ANIM.VGA is present but invalid'
assert birds or not (a.pack/'BIRDS.VGA').exists(),'BIRDS.VGA is present but invalid'
assert swim or not (a.pack/'SWIM.VGA').exists(),'SWIM.VGA is present but invalid'
for seconds,variant in [(0,'normal'),(1,'normal'),(3,'normal'),(7,'normal'),(18,'normal'),(60,'normal'),(3599,'normal'),(0,'no-opl')]:
 d=R/'build'/f'test-vga-{seconds}-{variant}';shutil.rmtree(d,ignore_errors=True);d.mkdir()
 shutil.copytree(a.pack,d/'SCENE',ignore=shutil.ignore_patterns('VOLUME.CFG','VOLUME.BAK','VOLSET.TMP','LAST.VGA'));shutil.copyfile(R/'build/SCENEVGA.EXE',d/'SCENEVGA.EXE')
 (d/'test.conf').write_text(f'[sdl]\noutput=surface\n[dosbox]\nmachine=svga_s3\n[cpu]\ncore=normal\ncputype=386\ncycles=fixed 20000\n[sblaster]\nsbtype=none\noplmode={"none" if variant=="no-opl" else "opl2"}\n[autoexec]\nmount c {d}\nc:\nSCENEVGA C:\\SCENE /AT={seconds} /FRAMES=40 /DUMP > RESULT.TXT\nexit\n')
 subprocess.run([box,'-conf',str(d/'test.conf'),'-noconsole'],env=dict(os.environ,SDL_VIDEODRIVER='dummy',SDL_AUDIODRIVER='dummy'),stdout=subprocess.DEVNULL,stderr=subprocess.DEVNULL,timeout=60,check=True)
 text=(d/'RESULT.TXT').read_text();t=int(re.search(r'Scene ticks: (\d+)',text)[1])
 assert ('AdLib: absent' if variant=='no-opl' else 'AdLib: present') in text,text
 assert t>=seconds*560,text
 dump=(d/'SCENE/LAST.VGA').read_bytes();assert len(dump)==64768
 pix,exp=vgaref.frame(a.pack,t);glints+=sum(x!=y for x,y in zip(pix,vgaref.load(a.pack/'SCENE.VGA')[0]))>0
 cloud_frames.add(bytes(pix[:60*320]));twinkles+=any(vgaref.star_state(*s[:5],t) for s in stars)
 swum+=bool(swim) and any(vgaref.swimmer_at(r,t) for r in swim[3])
 anim and poses.add(vgaref.anim_frame(anim[4],t))
 flying+=bool(birds) and any((p:=vgaref.bird_at(birds[0],b,t)) and -birds[0]<p[0]<320 for b in birds[3])
 bad=sum(x!=y for x,y in zip(dump[:64000],pix));assert bad==0,(seconds,'pixels',bad)
 bad=sum(x!=y for x,y in zip(dump[64000:],exp));assert bad==0,(seconds,'dac',bad)
 seen.add(bytes(dump[64000:]))
 print('PASS vga',seconds,variant,': 64000 pixels and 768 DAC bytes exact at tick',t)
assert len(seen)>2,'palette cycles never changed the DAC'
assert glints,'no water glint was ever painted'
assert len(cloud_frames)>2,'clouds never moved'
assert not stars or twinkles,'no star ever twinkled'
assert not birds or flying,'no bird ever flew'
assert not swim or swum,'no swimmer ever surfaced'
assert not anim or len(poses)>1,'the animated patch never changed'
