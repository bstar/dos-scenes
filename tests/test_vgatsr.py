#!/usr/bin/env python3
"""Load the real VGA resident EXE high, then drive it from another DOS process:
text, font, DAC and cursor come back; assets sit in upper memory."""
from pathlib import Path
import os,subprocess,struct,shutil,sys,re
R=Path(__file__).resolve().parents[1];B=R/'build';D=B/'test-vgatsr';shutil.rmtree(D,ignore_errors=True);D.mkdir()
shutil.copyfile(B/'SCENEVGT.EXE',D/'SCENEVGT.EXE')
shutil.copytree(B/'scenes/vgademo',D/'DEMO',ignore=shutil.ignore_patterns('VOLUME.CFG','VOLUME.BAK','VOLSET.TMP','LAST.VGA'))
env=os.environ.copy();wc=Path(env['WATCOM']) if env.get('WATCOM') else None
if wc is not None:env.update(WATCOM=str(wc),INCLUDE=str(wc/'h'),PATH=str(wc/'binl64')+os.pathsep+env['PATH'])
subprocess.run(['wcl','-q','-bt=dos','-0','-ml','-k4096','-fe=DRIVER.EXE',str(R/'tests/tsr_driver.c')],cwd=D,env=env,check=True)
p=D/'DRIVER.EXE';b=bytearray(p.read_bytes());struct.pack_into('<H',b,12,struct.unpack_from('<H',b,10)[0]);p.write_bytes(b)
hot='--hotkey' in sys.argv
keys='addkey p700 c-a-s p400 - p300 + p800 escape' if hot else 'addkey p600 - p300 + p900 escape'
(D/'test.conf').write_text(f'[sdl]\noutput=surface\n[dosbox]\nmachine=svga_s3\n[dos]\numb=true\nxms=true\nems=false\n[cpu]\ncore=normal\ncputype=386\nfpu=false\ncycles=fixed 12000\n[sblaster]\nsbtype=none\noplmode=opl2\n[autoexec]\nmount c {D}\nc:\nLH SCENEVGT C:\\DEMO /IDLE=0 > LOAD.TXT\nSCENEVGT /STATUS > STATUS.TXT\nMEM /C > MEM.TXT\n{keys}\nDRIVER vga{" hotkey" if hot else ""}\nSCENEVGT /STATUS > AFTER.TXT\nexit\n')
box=os.environ.get('DOSBOX') or shutil.which('dosbox-x')
subprocess.run([box,'-conf',str(D/'test.conf'),'-noconsole'],env=dict(env,SDL_VIDEODRIVER='dummy',SDL_AUDIODRIVER='dummy'),stdout=subprocess.DEVNULL,stderr=subprocess.DEVNULL,timeout=60,check=True)
load=(D/'LOAD.TXT').read_text()
assert (D/'TSRPASS.TXT').exists(),(D/'TSRERR.TXT').read_text() if (D/'TSRERR.TXT').exists() else load
assert 'Resident' in load and re.search(r'assets [\d.]+ KB upper, 0\.0 KB conventional',load),load
print(load.strip());print((D/'TSRPASS.TXT').read_text().strip());print((D/'AFTER.TXT').read_text().strip())
