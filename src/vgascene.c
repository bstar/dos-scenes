/* DOS Scenes VGA: cooperative real-mode 256-colour scene runtime with OPL2
   music. The screen is unchained VGA (320x200, four planes), so the clean
   background lives in VRAM instead of conventional memory. Persistent assets
   (palette, colour cycles, music) are loaded once into an upper memory block
   when DOS provides one. No C stdio: files use DOS handles.
   Original code, MIT license. */
#include <dos.h>
#include <i86.h>
#include <bios.h>
#include <conio.h>
#include <string.h>
#include "vgascene.h"

#define PIT_DIV 2131U
#define TRACKS 4
#define MAX_CYCLES 16
#define MUSIC_MAX 60000U
#define FRAME_TICKS 10U  /* about 56 display updates per second */
#define FADE_TICKS 280U  /* half a second from black */
#define HEADER_SIZE 778U

unsigned long dsFrames,dsSceneTicks;
unsigned dsError,dsAdlib,dsFault,dsTwinkles;
unsigned dsKeepText,dsHighParagraphs,dsLowParagraphs;

static char directory_path[112],path[128];
static unsigned loaded;
static const char *asset(const char *name) {
    char *d=path; const char *s=directory_path;
    while(*s) *d++=*s++;
    if(d!=path && d[-1]!='\\' && d[-1]!=':') *d++='\\';
    while(*name) *d++=*name++;
    *d=0; return path;
}

/* ---- DOS files and memory ------------------------------------------- */
static int open_read(const char *name) { int h; return _dos_open(name,0,&h) ? -1 : h; }
static long file_seek(int h,long position,unsigned whence) {
    union REGS r;
    r.h.ah=0x42; r.h.al=(unsigned char)whence; r.x.bx=h;
    r.x.cx=(unsigned)(position>>16); r.x.dx=(unsigned)position;
    intdos(&r,&r);
    return r.x.cflag ? -1L : (long)(((unsigned long)r.x.dx<<16)|r.x.ax);
}
static int read_exact(int h,void far *buffer,unsigned count) {
    unsigned got;
    return !_dos_read(h,buffer,count,&got) && got==count;
}
static int dos_path_call(unsigned ax,const char *name,const char *other) {
    union REGS r; struct SREGS s;
    segread(&s); r.x.ax=ax; s.ds=FP_SEG(name); r.x.dx=FP_OFF(name);
    if(other) { s.es=FP_SEG(other); r.x.di=FP_OFF(other); }
    intdosx(&r,&r,&s);
    return !r.x.cflag;
}
/* Prefer an upper memory block: link UMBs and allocate high-first, then put
   the caller's strategy and link state back. Falls back to low memory. */
static unsigned alloc_paragraphs(unsigned paragraphs) {
    union REGS r; unsigned strategy,link,segment=0;
    r.x.ax=0x5800; intdos(&r,&r); strategy=r.x.ax;
    r.x.ax=0x5802; intdos(&r,&r); link=r.h.al;
    r.x.ax=0x5803; r.x.bx=1; intdos(&r,&r);
    r.x.ax=0x5801; r.x.bx=0x80; intdos(&r,&r);
    r.h.ah=0x48; r.x.bx=paragraphs; intdos(&r,&r);
    if(!r.x.cflag) segment=r.x.ax;
    r.x.ax=0x5801; r.x.bx=strategy; intdos(&r,&r);
    r.x.ax=0x5803; r.x.bx=link; intdos(&r,&r);
    if(segment) {
        if(segment>=0xa000U) dsHighParagraphs+=paragraphs; else dsLowParagraphs+=paragraphs;
    }
    return segment;
}

/* ---- Timer and OPL2 (same scheduling rules as the EGA runtime) -------- */
static volatile unsigned long ticks;
static unsigned long bios_phase;
static int installed,adlib;
static volatile int muted;
static void (__interrupt __far *oldtimer)(void);
static unsigned char far *songs[TRACKS];
static unsigned song_segments[TRACKS],song_sizes[TRACKS],song_count,song_index;
static unsigned char far *song;
static unsigned song_size,song_pos,song_wait,audio_fault;
static unsigned long audio_due;
static unsigned char opl_regs[256],opl_seen[256];
static unsigned char op_offsets[9]={0,1,2,8,9,10,16,17,18};
static unsigned opl_slow,opl_pit_guard=1;
static unsigned master_level=28; /* 0=off, 28=original mix, 32=+6 dB. */
static unsigned volume_dirty;
static unsigned pit_latch(void);
#pragma aux pit_latch = \
    "pushf" \
    "cli" \
    "xor al,al" \
    "out 43h,al" \
    "in al,40h" \
    "mov ah,al" \
    "in al,40h" \
    "xchg al,ah" \
    "popf" \
    value [ax] modify exact [ax];
static unsigned opl_wait(unsigned last,unsigned target) {
    unsigned now,delta,elapsed=0,tries;
    for(tries=0;tries<4096;tries++) {
        now=pit_latch();
        delta=last>=now ? last-now : (unsigned)(last+(installed?PIT_DIV:0U)-now);
        if(delta>=target-elapsed) return elapsed+delta;
        elapsed+=delta; last=now;
    }
    opl_pit_guard=0; return 0;
}
static void opl(unsigned reg,unsigned val) {
    unsigned i,start=0;
    outp(0x388,reg);
    if(opl_pit_guard) start=pit_latch();
    for(i=0;i<(opl_slow?12U:6U);i++) inp(0x388);
    if(opl_pit_guard) opl_wait(start,opl_slow?28U:14U);
    outp(0x389,val);
    if(opl_pit_guard) start=pit_latch();
    for(i=0;i<(opl_slow?72U:36U);i++) inp(0x388);
    if(opl_pit_guard) opl_wait(start,opl_slow?136U:68U);
}
static void silence(void) {
    unsigned i;
    for(i=0;i<9;i++) opl(0xb0+i,0);
    opl(0xbd,0);
    for(i=0;i<9;i++) { opl(0x40+op_offsets[i],63); opl(0x43+op_offsets[i],63); }
}
static unsigned scaled_level(unsigned reg,unsigned val) {
    unsigned c; int output=0,level;
    if(!master_level) return (val&0xc0)|63;
    for(c=0;c<9;c++) {
        if(reg==0x43+op_offsets[c]) { output=1; break; }
        if(reg==0x40+op_offsets[c]) {
            output=((opl_regs[0xbd]&32) && c>=7) || (opl_regs[0xc0+c]&1);
            break;
        }
    }
    if(!output) return val;
    level=(val&63)+(28-(int)master_level)*2;
    if(level<0) level=0; if(level>63) level=63;
    return (val&0xc0)|(unsigned)level;
}
static void refresh_channel(unsigned c) {
    unsigned r=0x40+op_offsets[c];
    if(opl_seen[r]) opl(r,scaled_level(r,opl_regs[r]));
    r+=3; if(opl_seen[r]) opl(r,scaled_level(r,opl_regs[r]));
}
static void music_opl(unsigned reg,unsigned val) {
    unsigned old=opl_regs[reg],c;
    opl_regs[reg]=(unsigned char)val; opl_seen[reg]=1;
    if(reg>=0x40 && reg<=0x55) val=scaled_level(reg,val);
    if(!master_level) {
        if(reg>=0xb0 && reg<=0xb8) val&=~32U;
        if(reg==0xbd) val&=~31U;
    }
    opl(reg,val);
    if(master_level!=28) {
        if(reg>=0xc0 && reg<=0xc8) refresh_channel(reg-0xc0);
        if(reg==0xbd && ((old^opl_regs[reg])&32))
            for(c=6;c<9;c++) refresh_channel(c);
    }
}
static void change_volume(int step) {
    unsigned old=master_level,c; int level=(int)master_level+step;
    if(level<0) level=0; if(level>32) level=32;
    master_level=(unsigned)level;
    if(master_level!=old) volume_dirty=1;
    if(!adlib || muted) return;
    for(c=0;c<9;c++) refresh_channel(c);
    if(!old || !master_level) {
        for(c=0;c<9;c++) if(opl_seen[0xb0+c])
            opl(0xb0+c,master_level ? opl_regs[0xb0+c] : opl_regs[0xb0+c]&~32U);
        if(opl_seen[0xbd]) opl(0xbd,master_level ? opl_regs[0xbd] : opl_regs[0xbd]&~31U);
    }
}
static int detect_opl(void) {
    unsigned a,b,start=0; int i;
    opl(4,0x60); opl(4,0x80); a=inp(0x388);
    opl(2,0xff); opl(4,0x21);
    if(opl_pit_guard) start=pit_latch();
    for(i=0;i<200;i++) inp(0x388);
    if(opl_pit_guard) opl_wait(start,210U);
    b=inp(0x388); opl(4,0x60); opl(4,0x80);
    return (a&0xe0)==0 && (b&0xe0)==0xc0;
}
static void select_song(unsigned index) {
    unsigned i;
    for(i=0;i<256;i++) { opl_regs[i]=0; opl_seen[i]=0; }
    song_index=index; song=songs[index]; song_size=song_sizes[index]; song_pos=0;
    song_wait=song_size ? song[0]|((unsigned)song[1]<<8) : 0;
    audio_due=ticks+song_wait;
}
static unsigned delay_at(unsigned p) { return song[p]|((unsigned)song[p+1]<<8); }
static void audio_poll(void) {
    unsigned count=0; unsigned long now,due;
    if(!adlib || !song_size || audio_fault) return;
    _disable(); now=ticks; _enable();
    while((long)(now-audio_due)>=0 && count++<256) {
        if(song_pos>song_size-4 || (song_pos&3)) { audio_fault=1; silence(); break; }
        if(!muted) music_opl(song[song_pos+2],song[song_pos+3]);
        song_pos+=4;
        if(song_pos>=song_size) {
            due=audio_due; select_song((song_index+1)%song_count); audio_due=due+song_wait;
        } else audio_due+=delay_at(song_pos);
        _disable(); now=ticks; _enable();
    }
    song_wait=(long)(audio_due-now)>0 ? (unsigned)(audio_due-now) : 0;
}
static void __interrupt __far timer(void) {
    /* No OPL I/O, allocation, file access or playback work in IRQ0. */
    ticks++;
    bios_phase+=PIT_DIV;
    if(bios_phase>=65536UL) { bios_phase-=65536UL; _chain_intr(oldtimer); }
    else outp(0x20,0x20);
}
static void start_timer(void) {
    oldtimer=_dos_getvect(8); _disable(); _dos_setvect(8,timer);
    outp(0x43,0x36); outp(0x40,PIT_DIV&255); outp(0x40,PIT_DIV>>8);
    installed=1; _enable();
}
static void stop_timer(void) {
    if(!installed) return;
    _disable(); outp(0x43,0x36); outp(0x40,0); outp(0x40,0);
    _dos_setvect(8,oldtimer); installed=0; _enable();
}

/* ---- Volume setting, shared file format with the EGA runtime ---------- */
static int read_volume(const char *name,unsigned *level) {
    char b[32]; unsigned n=0,v=0,digits=0; int h=open_read(asset(name));
    if(h<0) return 0;
    if(_dos_read(h,b,sizeof(b)-1,&n)) n=0;
    _dos_close(h); b[n]=0;
    if(!n || n>=sizeof(b)-1) return 0;
    for(h=0;b[h]>='0' && b[h]<='9';h++) { v=v*10+(unsigned)(b[h]-'0'); if(++digits>2) return 0; }
    if(!digits || v>32) return 0;
    for(;b[h];h++) if(b[h]!=' ' && b[h]!='\t' && b[h]!='\r' && b[h]!='\n') return 0;
    *level=v; return 1;
}
static void load_volume(void) {
    unsigned level;
    if(volume_dirty) return;
    master_level=28;
    if(read_volume("VOLUME.CFG",&level) || read_volume("VOLUME.BAK",&level)) master_level=level;
}
static int save_volume(void) {
    char cfg[128],bak[128],tmp[128],text[6]; int h,ok,had_old=0; unsigned n=0,wrote;
    if(!volume_dirty) return 1;
    strcpy(cfg,asset("VOLUME.CFG")); strcpy(bak,asset("VOLUME.BAK")); strcpy(tmp,asset("VOLSET.TMP"));
    if(master_level>=10) text[n++]=(char)('0'+master_level/10);
    text[n++]=(char)('0'+master_level%10); text[n++]='\r'; text[n++]='\n';
    if(_dos_creat(tmp,0,&h)) return 0;
    ok=!_dos_write(h,text,n,&wrote) && wrote==n;
    if(_dos_close(h)) ok=0;
    if(!ok) return 0;
    if((h=open_read(cfg))>=0) {
        _dos_close(h);
        dos_path_call(0x4100,bak,0);
        if(!dos_path_call(0x5600,cfg,bak)) return 0;
        had_old=1;
    }
    if(!dos_path_call(0x5600,tmp,cfg)) { if(had_old) dos_path_call(0x5600,bak,cfg); return 0; }
    volume_dirty=0; return 1;
}

/* ---- Scene assets ------------------------------------------------------ */
struct Cycle { unsigned period; unsigned char start,end,flags,unused; };
static unsigned char palette[768];
static struct Cycle cycles[MAX_CYCLES];
static unsigned cycle_count,cycle_step[MAX_CYCLES];
static long background_offset;
static int load_header(void) {
    unsigned char head[HEADER_SIZE]; unsigned i; int h=open_read(asset("SCENE.VGA")),ok;
    if(h<0) return 0;
    ok=read_exact(h,head,HEADER_SIZE) && !memcmp(head,"DSV1",4) &&
       head[4]==64 && head[5]==1 && head[6]==200 && head[7]==0;
    if(ok) {
        _fmemcpy(palette,head+8,768);
        for(i=0;i<768;i++) if(palette[i]>63) ok=0;
        cycle_count=head[776]|((unsigned)head[777]<<8);
        if(cycle_count>MAX_CYCLES) ok=0;
    }
    if(ok && cycle_count) ok=read_exact(h,cycles,cycle_count*sizeof(struct Cycle));
    for(i=0;ok && i<cycle_count;i++)
        if(!cycles[i].period || cycles[i].start>cycles[i].end) ok=0;
    background_offset=HEADER_SIZE+(long)cycle_count*sizeof(struct Cycle);
    _dos_close(h);
    return ok;
}
static int load_song(const char *name) {
    int h=open_read(asset(name)); long size; unsigned segment;
    if(h<0) return 0;
    size=file_seek(h,0,2);
    if(size<4 || size>(long)MUSIC_MAX || (size&3) || file_seek(h,0,0)) { _dos_close(h); return 0; }
    segment=alloc_paragraphs((unsigned)((size+15)>>4));
    if(!segment) { _dos_close(h); return 0; }
    if(!read_exact(h,MK_FP(segment,0),(unsigned)size)) { _dos_close(h); _dos_freemem(segment); return 0; }
    _dos_close(h);
    song_segments[song_count]=segment; songs[song_count]=MK_FP(segment,0);
    song_sizes[song_count++]=(unsigned)size;
    return 1;
}
static int load_playlist(void) {
    char text[512],name[13]; unsigned n=0,i=0,k; int h=open_read(asset("PLAYLIST.CFG"));
    if(h<0) return 1; /* A silent scene is valid. */
    if(_dos_read(h,text,sizeof(text)-1,&n)) n=0;
    _dos_close(h); text[n]=0;
    while(i<n) {
        while(i<n && (text[i]==' ' || text[i]=='\t' || text[i]=='\r' || text[i]=='\n')) i++;
        if(i>=n) break;
        if(text[i]=='#') { while(i<n && text[i]!='\n') i++; continue; }
        k=0;
        while(i<n && text[i]!=' ' && text[i]!='\t' && text[i]!='\r' && text[i]!='\n') {
            char c=text[i++];
            if(!((c>='A'&&c<='Z')||(c>='a'&&c<='z')||(c>='0'&&c<='9')||c=='.'||c=='_') || k>=12) return 0;
            name[k++]=c;
        }
        name[k]=0;
        while(i<n && text[i]!='\n') i++;
        if(song_count>=TRACKS || !load_song(name)) return 0;
    }
    return 1;
}
static void load_shimmer(void);
static void load_clouds(void);
static void load_twinkles(void);
static void load_birds(void);
static void load_swimmers(void);
static void load_anim(void);
static unsigned cloud_count,cloud_segment,star_count,star_segment,bird_count,bird_segment,swim_count,swim_segment,anim_segment;
void dsUnload(void) {
    unsigned i;
    if(cloud_segment) _dos_freemem(cloud_segment);
    if(star_segment) _dos_freemem(star_segment);
    if(bird_segment) _dos_freemem(bird_segment);
    bird_segment=0; bird_count=0;
    if(swim_segment) _dos_freemem(swim_segment);
    swim_segment=0; swim_count=0;
    if(anim_segment) _dos_freemem(anim_segment);
    anim_segment=0;
    cloud_segment=0; cloud_count=0; star_segment=0; star_count=0;
    for(i=0;i<song_count;i++) { _dos_freemem(song_segments[i]); songs[i]=0; }
    song_count=0; song=0; song_size=0; loaded=0;
    dsHighParagraphs=dsLowParagraphs=0;
}
int dsLoad(const char *directory) {
    unsigned i=0;
    if(loaded) dsUnload();
    if(directory) {
        if(strlen(directory)>sizeof(directory_path)-2) return 0;
        while(directory[i]) { directory_path[i]=directory[i]; i++; }
    }
    directory_path[i]=0;
    load_volume();
    if(!load_header() || !load_playlist()) { dsUnload(); return 0; }
    load_shimmer(); load_clouds(); load_twinkles(); load_birds(); load_swimmers(); load_anim();
    loaded=1; return 1;
}

/* ---- Unchained VGA ------------------------------------------------------ */
static int oldmode,video_active;
static unsigned char row[320],io[512];
static unsigned io_len,io_pos; static int io_handle;
static unsigned long begin_tick,last_frame,scene_offset;
static unsigned level;

/* ---- Water shimmer -----------------------------------------------------
   Optional SHIMMER.CFG: y0 y1 glints strength r g b, then the palette
   indices that are water. While the background decodes, flat water runs in
   rows y0..y1 become glint spots (longer toward the viewer). Each glint owns
   a palette index the background never uses and fades a short streak toward
   the r,g,b tint and back. Every glint is a pure function of scene time,
   so tests/vgaref.py reproduces any frame exactly. */
#define MAX_GLINTS 16
#define MAX_SPOTS 768
static unsigned shim_y0,shim_y1,shim_glints,shim_strength,glint_count;
static unsigned char shim_rgb[3],shim_water[32],used_colors[32],glint_slot[MAX_GLINTS],above[320];
static unsigned spot_count,spot_seen,spot_pos[MAX_SPOTS];
static unsigned char spot_color[MAX_SPOTS];
static int glint_spot[MAX_GLINTS];
static unsigned long glint_cycle[MAX_GLINTS];
static void load_shimmer(void) {
    unsigned n=0,i,v[7],count=0,digits=0,value=0; int h=open_read(asset("SHIMMER.CFG"));
    shim_glints=0; _fmemset(shim_water,0,sizeof shim_water);
    if(h<0) return;
    if(_dos_read(h,io,sizeof(io),&n)) n=0;
    _dos_close(h);
    if(!n || n>=sizeof(io)) return;
    for(i=0;i<=n;i++) {
        if(i<n && io[i]>='0' && io[i]<='9') { value=value*10+(io[i]-'0'); if(++digits>3) return; continue; }
        if(i<n && io[i]!=' ' && io[i]!='\t' && io[i]!='\r' && io[i]!='\n') return;
        if(digits) {
            if(count<7) v[count]=value;
            else if(value>255) return;
            else shim_water[value>>3]|=(unsigned char)(1U<<(value&7));
            count++;
        }
        digits=0; value=0;
    }
    if(count<8 || v[0]>v[1] || v[1]>199 || !v[2] || v[2]>MAX_GLINTS || v[3]>64 || v[4]>63 || v[5]>63 || v[6]>63) return;
    shim_y0=v[0]; shim_y1=v[1]; shim_strength=v[3];
    for(i=0;i<3;i++) shim_rgb[i]=(unsigned char)v[4+i];
    shim_glints=v[2];
}
static unsigned glint_length(unsigned y) { return 1U+4U*(y-shim_y0)/(shim_y1-shim_y0+1U); }
#define IS_WATER(c) (shim_water[(c)>>3]&(1U<<((c)&7)))
static int swim_lane(unsigned x,unsigned y,unsigned len);
/* Called for each decoded row: note used colours and record glint spots. */
static void shimmer_row(unsigned y) {
    unsigned x,k,len,c,ok;
    for(x=0;x<320;x++) used_colors[row[x]>>3]|=(unsigned char)(1U<<(row[x]&7));
    if(shim_glints && y>shim_y0 && y<=shim_y1 && !((y-shim_y0)&1)) {
        len=glint_length(y);
        for(x=1U+(y*7U)%10U;x+len<320;x+=10) {
            c=row[x]; if(!IS_WATER(c) || row[x-1]!=c || row[x+len]!=c) continue;
            for(ok=1,k=0;k<len;k++) if(row[x+k]!=c || above[x+k]!=c) { ok=0; break; }
            if(!ok || swim_lane(x,y,len)) continue;
            k=spot_count<MAX_SPOTS ? spot_count++ : spot_seen%MAX_SPOTS;
            spot_pos[k]=y*320U+x; spot_color[k]=(unsigned char)c; spot_seen++;
        }
    }
    _fmemcpy(above,row,320);
}
static void shimmer_reset(void) {
    spot_count=spot_seen=0; glint_count=0;
    _fmemset(used_colors,0,sizeof used_colors); _fmemset(above,0,sizeof above);
}
static int in_cycle(unsigned i);
/* After the background: one unused palette index per glint. */
static void shimmer_slots(void) {
    unsigned i,k;
    for(k=0;k<MAX_GLINTS;k++) { glint_spot[k]=-1; glint_cycle[k]=0xffffffffUL; }
    if(!shim_glints || spot_count<shim_glints) return;
    for(i=1;i<256 && glint_count<shim_glints;i++)   /* 0 is the border */
        if(!(used_colors[i>>3]&(1U<<(i&7))) && !in_cycle(i)) glint_slot[glint_count++]=(unsigned char)i;
}
static unsigned long glint_hash(unsigned long h) {
    h^=h>>16; h*=0x7feb352dUL; h^=h>>15; h*=0x846ca68bUL; h^=h>>16; return h;
}
static void glint_paint(int spot,unsigned color) {
    unsigned pos=spot_pos[spot],y=pos/320U,x=pos%320U,len=glint_length(y),k;
    volatile unsigned char far *v;
    for(k=0;k<len;k++,x++) {
        outpw(0x3c4,(0x100U<<(x&3))|2);
        v=MK_FP(0xa000,DS_PAGE_SHOWN+y*80U+(x>>2)); *v=(unsigned char)color;
    }
}
static void write_dac(unsigned first,unsigned last);
/* Update every glint for scene tick t; returns a mask of slots to rewrite. */
static unsigned shimmer_update(unsigned long t) {
    unsigned k,period,u,e,m,y,i,base,dirty=0; unsigned long tk,c; int spot; unsigned char far *p;
    for(k=0;k<glint_count;k++) {
        period=1008U+(k*373U)%840U; tk=t+(unsigned long)k*1913UL; c=tk/period; u=(unsigned)(tk%period);
        p=palette+glint_slot[k]*3U;
        if(c!=glint_cycle[k]) {
            if(glint_spot[k]>=0) glint_paint(glint_spot[k],spot_color[glint_spot[k]]);
            tk=glint_hash(c*16UL+k); spot=-1;
            if((tk>>8)&3) {
                i=(spot_count-k+glint_count-1U)/glint_count;   /* spots k, k+n, k+2n ... */
                spot=(int)(k+glint_count*(unsigned)((tk>>12)%i));
            }
            glint_cycle[k]=c; glint_spot[k]=spot;
            if(spot>=0) {
                base=spot_color[spot]*3U; p[0]=palette[base]; p[1]=palette[base+1]; p[2]=palette[base+2];
                if(level) write_dac(glint_slot[k],glint_slot[k]);
                glint_paint(spot,glint_slot[k]); dsTwinkles++;
            } else { p[0]=p[1]=p[2]=0; dirty|=1U<<k; }
        }
        spot=glint_spot[k]; if(spot<0) continue;
        e=u<period/2U ? (unsigned)((unsigned long)u*128UL/period) : (unsigned)((unsigned long)(period-u)*128UL/period);
        y=spot_pos[spot]/320U;
        m=(unsigned)((unsigned long)e*shim_strength*(24U+40U*(y-shim_y0)/(shim_y1-shim_y0+1U))/4096UL);
        base=spot_color[spot]*3U;
        for(i=0;i<3;i++) {
            unsigned char v=(unsigned char)((palette[base+i]*(64U-m)+shim_rgb[i]*m)>>6);
            if(p[i]!=v) { p[i]=v; dirty|=1U<<k; }
        }
    }
    return dirty;
}
extern void vram_move(unsigned dst,unsigned src,unsigned count);
#pragma aux vram_move = \
    "push ds" \
    "push es" \
    "mov ax,0a000h" \
    "mov ds,ax" \
    "mov es,ax" \
    "cld" \
    "rep movsb" \
    "pop es" \
    "pop ds" \
    parm [di] [si] [cx] modify [ax di si cx];
static void bios_mode(unsigned m) { union REGS r; r.x.ax=m; int86(0x10,&r,&r); }
static int bios_current_mode(void) { union REGS r; r.h.ah=0x0f; int86(0x10,&r,&r); return r.h.al; }
static void set_start(unsigned offset) {
    outpw(0x3d4,(offset&0xff00U)|0x0c); outpw(0x3d4,((offset&0xffU)<<8)|0x0d);
}
static void plane_copy(unsigned from,unsigned to,unsigned bytes) {
    volatile unsigned char far *v=MK_FP(0xa000,0); unsigned i;
    outpw(0x3ce,(from<<8)|4); outpw(0x3c4,((1U<<to)<<8)|2);
    for(i=0;i<bytes;i++) v[i]=v[i];
}
/* Put the text font back after the BIOS has reloaded its own in mode 3. */
static void restore_font(void) {
    unsigned seq=inp(0x3c4),gc=inp(0x3ce),s2,s4,g4,g5,g6;
    outp(0x3c4,2); s2=inp(0x3c5); outp(0x3c4,4); s4=inp(0x3c5);
    outp(0x3ce,4); g4=inp(0x3cf); outp(0x3ce,5); g5=inp(0x3cf); outp(0x3ce,6); g6=inp(0x3cf);
    outpw(0x3c4,0x0604); outpw(0x3ce,0x0005); outpw(0x3ce,0x0406);
    plane_copy(3,2,8192);
    outpw(0x3c4,(s2<<8)|2); outpw(0x3c4,(s4<<8)|4);
    outpw(0x3ce,(g4<<8)|4); outpw(0x3ce,(g5<<8)|5); outpw(0x3ce,(g6<<8)|6);
    outp(0x3c4,seq); outp(0x3ce,gc);
}
static void wait_retrace(void) {
    unsigned n=65535;
    while((inp(0x3da)&8) && --n) { if(!(n&63)) audio_poll(); }
    n=65535;
    while(!(inp(0x3da)&8) && --n) { if(!(n&63)) audio_poll(); }
}
static int next_byte(void) {
    if(io_pos>=io_len) {
        unsigned n;
        if(_dos_read(io_handle,io,sizeof(io),&n) || !n) return -1;
        io_len=n; io_pos=0;
    }
    return io[io_pos++];
}
static void anim_mark_used(void);
/* PackBits rows, decoded straight into the clean VRAM page. */
static int draw_background(void) {
    unsigned x,y,n,p,i; int c,b; unsigned char far *dst;
    io_handle=open_read(asset("SCENE.VGA")); io_len=io_pos=0; shimmer_reset();
    if(io_handle<0) return 0;
    if(file_seek(io_handle,background_offset,0)!=background_offset) { _dos_close(io_handle); return 0; }
    for(y=0;y<200;y++) {
        for(x=0;x<320;) {
            if((c=next_byte())<0 || c==128) goto fail;
            if(c<128) {
                n=(unsigned)c+1; if(x+n>320) goto fail;
                while(n--) { if((b=next_byte())<0) goto fail; row[x++]=(unsigned char)b; }
            } else {
                n=257U-(unsigned)c; if((b=next_byte())<0 || x+n>320) goto fail;
                while(n--) row[x++]=(unsigned char)b;
            }
        }
        shimmer_row(y);
        dst=MK_FP(0xa000,DS_PAGE_CLEAN+y*80U);
        for(p=0;p<4;p++) {
            outpw(0x3c4,(0x100U<<p)|2);
            for(i=0;i<80;i++) dst[i]=row[i*4+p];
        }
        audio_poll();
    }
    _dos_close(io_handle); anim_mark_used(); shimmer_slots(); return 1;
fail:
    _dos_close(io_handle); return 0;
}
/* Copy a VRAM area through the latches: four planes per byte moved. */
static void vram_copy(unsigned dst,unsigned src,unsigned bytes) {
    unsigned mode;
    outpw(0x3c4,0x0f02); outp(0x3ce,5); mode=inp(0x3cf); outp(0x3cf,(mode&0xfc)|1);
    vram_move(dst,src,bytes);
    outp(0x3ce,5); outp(0x3cf,mode);
}
/* ---- Drifting clouds ---------------------------------------------------
   Optional CLOUDS.VGA: 'DSC1', u16 count, count*(u16 w,u16 h,u16 y,i16 x0,
   u16 ticks_per_pixel), then each sprite's w*h palette bytes (0 is clear).
   A cloud's left edge is a pure function of scene time: one pixel right
   every ticks_per_pixel, wrapping from the right edge back to the left.
   When one moves, the columns it covered and now covers are rebuilt on the
   work page (clean background, then every cloud in file order) and copied
   to the shown page through the latches, so nothing flickers. */
#define MAX_CLOUDS 8
#define CLOUD_HIDDEN 0x7fff
struct Cloud { unsigned w,h,y,speed,offset; int x0,x; };
static struct Cloud clouds[MAX_CLOUDS];
static void load_clouds(void) {
    unsigned char head[6+10*MAX_CLOUDS],*p; unsigned n,i,total=0; struct Cloud *c;
    int h=open_read(asset("CLOUDS.VGA"));
    cloud_count=0; cloud_segment=0;
    if(h<0) return;
    if(!read_exact(h,head,6) || memcmp(head,"DSC1",4)) goto done;
    n=head[4]|((unsigned)head[5]<<8);
    if(!n || n>MAX_CLOUDS || !read_exact(h,head+6,n*10U)) goto done;
    for(i=0;i<n;i++) {
        p=head+6+i*10U; c=clouds+i;
        c->w=p[0]|((unsigned)p[1]<<8); c->h=p[2]|((unsigned)p[3]<<8); c->y=p[4]|((unsigned)p[5]<<8);
        c->x0=(int)(p[6]|((unsigned)p[7]<<8)); c->speed=p[8]|((unsigned)p[9]<<8);
        if(!c->w || c->w>320 || !c->h || c->h>200 || c->y>200U-c->h || !c->speed ||
           c->x0<-(int)c->w || c->x0>319 || (unsigned long)total+(unsigned long)c->w*c->h>60000UL) goto done;
        c->offset=total; total+=c->w*c->h;
    }
    cloud_segment=alloc_paragraphs((total+15U)>>4);
    if(!cloud_segment) goto done;
    if(!read_exact(h,MK_FP(cloud_segment,0),total)) {
        if(cloud_segment>=0xa000U) dsHighParagraphs-=(total+15U)>>4; else dsLowParagraphs-=(total+15U)>>4;
        _dos_freemem(cloud_segment); cloud_segment=0; goto done;
    }
    cloud_count=n;
done:
    _dos_close(h);
}
static int cloud_x(const struct Cloud *c,unsigned long t) {
    unsigned long span=320UL+c->w;
    return (int)(((unsigned long)(c->x0+(int)c->w)+t/c->speed)%span)-(int)c->w;
}
/* Draw a cloud onto the work page, clipped to columns cx0..cx1-1 and rows top..bottom-1. */
static void cloud_draw(const struct Cloud *c,int cx0,int cx1,unsigned top,unsigned bottom) {
    unsigned r,p,y0,y1; int sx,x; unsigned char far *src; unsigned char far *dst; unsigned char v;
    y0=c->y>top ? c->y : top; y1=c->y+c->h<bottom ? c->y+c->h : bottom;
    if(y0>=y1 || c->x>=cx1 || c->x+(int)c->w<=cx0) return;
    for(p=0;p<4;p++) {
        outpw(0x3c4,(0x100U<<p)|2);
        for(r=y0;r<y1;r++) {
            src=MK_FP(cloud_segment,c->offset+(r-c->y)*c->w);
            dst=MK_FP(0xa000,DS_PAGE_WORK+r*80U);
            for(sx=((int)p-c->x)&3;sx<(int)c->w;sx+=4) {
                x=c->x+sx; if(x<cx0) continue; if(x>=cx1) break;
                if((v=src[sx])!=0) dst[(unsigned)x>>2]=v;
            }
        }
    }
}
static void latch_rows(unsigned dst,unsigned src,unsigned top,unsigned bottom,unsigned bx,unsigned bytes) {
    unsigned y,mode;
    outpw(0x3c4,0x0f02); outp(0x3ce,5); mode=inp(0x3cf); outp(0x3cf,(mode&0xfc)|1);
    for(y=top;y<bottom;y++) vram_move(dst+y*80U+bx,src+y*80U+bx,bytes);
    outp(0x3ce,5); outp(0x3cf,mode);
}
static void birds_draw(int cx0,int cx1,unsigned top,unsigned bottom,unsigned front);
static void swim_draw(int cx0,int cx1,unsigned top,unsigned bottom);
static void cloud_rect(int left,int right,unsigned top,unsigned bottom) {
    unsigned bx0,bx1,k;
    if(left<0) left=0; if(right>320) right=320; if(left>=right) return;
    bx0=(unsigned)left>>2; bx1=((unsigned)right+3U)>>2;
    latch_rows(DS_PAGE_WORK,DS_PAGE_CLEAN,top,bottom,bx0,bx1-bx0);
    swim_draw((int)(bx0*4U),(int)(bx1*4U),top,bottom);
    birds_draw((int)(bx0*4U),(int)(bx1*4U),top,bottom,0U);
    for(k=0;k<cloud_count;k++) cloud_draw(clouds+k,(int)(bx0*4U),(int)(bx1*4U),top,bottom);
    birds_draw((int)(bx0*4U),(int)(bx1*4U),top,bottom,2U);
    latch_rows(DS_PAGE_SHOWN,DS_PAGE_WORK,top,bottom,bx0,bx1-bx0);
}
/* ---- Flying birds -----------------------------------------------------
   Optional BIRDS.VGA: 'DSB1', u16 w,h,frames,birds, then per bird u16
   period,phase,ticks_per_pixel,y,flags(1 = fly left, 2 = in front of the
   clouds),bob,bob_ticks,
   flap_ticks,frame0,frame_count; then frames*w*h sprite bytes (0 = clear).
   With u=(t+phase)%period a bird has flown d=u/ticks_per_pixel pixels: its
   left edge is d-w (or 320-d flying left) until it has crossed the screen,
   then it is away until the period repeats. It bobs by a triangle wave of
   +-bob rows and shows frame frame0+(u/flap_ticks)%frame_count. Birds are
   drawn over the stars, behind or (flag 2) in front of the clouds, composed
   the same way. */
#define MAX_BIRDS 16
#define BIRD_FIELDS 10U
static unsigned bird_w,bird_h,bird_sprites;
static int bird_x[MAX_BIRDS],bird_y[MAX_BIRDS]; static unsigned bird_f[MAX_BIRDS];
static unsigned bird_word(unsigned at) {
    unsigned char far *b=MK_FP(bird_segment,at); return b[0]|((unsigned)b[1]<<8);
}
static void load_birds(void) {
    unsigned char head[12]; unsigned w,h,frames,n,i,size,recs; unsigned long cross;
    unsigned period,phase,speed,y,bob,bt,ft,f0,fc;
    int fd=open_read(asset("BIRDS.VGA"));
    bird_count=0; bird_segment=0;
    if(fd<0) return;
    if(!read_exact(fd,head,12) || memcmp(head,"DSB1",4)) goto done;
    w=head[4]|((unsigned)head[5]<<8); h=head[6]|((unsigned)head[7]<<8);
    frames=head[8]|((unsigned)head[9]<<8); n=head[10]|((unsigned)head[11]<<8);
    if(!w || w>64 || !h || h>32 || !frames || frames>32 || !n || n>MAX_BIRDS) goto done;
    recs=n*BIRD_FIELDS*2U; size=recs+frames*w*h;
    bird_segment=alloc_paragraphs((size+15U)>>4);
    if(!bird_segment) goto done;
    if(!read_exact(fd,MK_FP(bird_segment,0),size)) goto bad;
    for(i=0;i<n;i++) {
        period=bird_word(i*20U); phase=bird_word(i*20U+2U); speed=bird_word(i*20U+4U); y=bird_word(i*20U+6U);
        bob=bird_word(i*20U+10U); bt=bird_word(i*20U+12U); ft=bird_word(i*20U+14U);
        f0=bird_word(i*20U+16U); fc=bird_word(i*20U+18U);
        cross=(320UL+w)*speed;
        if(!period || phase>=period || !speed || cross>period || !bt || !ft || !fc ||
           f0>=frames || fc>frames-f0 || y<bob || y+h+bob>200U) goto bad;
    }
    bird_w=w; bird_h=h; bird_sprites=recs; bird_count=n; goto done;
bad:
    if(bird_segment>=0xa000U) dsHighParagraphs-=(size+15U)>>4; else dsLowParagraphs-=(size+15U)>>4;
    _dos_freemem(bird_segment); bird_segment=0;
done:
    _dos_close(fd);
}
/* Where bird i is at scene tick t: 0 when away. */
static int bird_at(unsigned i,unsigned long t,int *x,int *y,unsigned *frame) {
    unsigned at=i*20U,period=bird_word(at),u,d,bt,b,tri,bob;
    u=(unsigned)((t+bird_word(at+2U))%period); d=u/bird_word(at+4U);
    if(d>=320U+bird_w) return 0;
    *x=(bird_word(at+8U)&1U) ? 320-(int)d : (int)d-(int)bird_w;
    bob=bird_word(at+10U); bt=bird_word(at+12U); b=u%bt; tri=2U*b>=bt ? 2U*b-bt : bt-2U*b;
    *y=(int)bird_word(at+6U)+(int)((unsigned long)tri*(2U*bob)/bt)-(int)bob;
    *frame=bird_word(at+16U)+(u/bird_word(at+14U))%bird_word(at+18U);
    return 1;
}
/* Draw sprite rows (w*h bytes at seg:off, 0 = clear) with its left edge at bx, top at by,
   onto the work page, clipped to columns cx0..cx1-1 and rows top..bottom-1. */
static void sprite_blit(unsigned seg,unsigned off,unsigned w,unsigned h,int bx,unsigned by,int cx0,int cx1,unsigned top,unsigned bottom) {
    unsigned p,r,y0=by,y1=by+h; int sx,x; unsigned char far *src,far *dst; unsigned char v;
    if(y0<top) y0=top; if(y1>bottom) y1=bottom;
    if(y0>=y1 || bx>=cx1 || bx+(int)w<=cx0) return;
    for(p=0;p<4;p++) {
        outpw(0x3c4,(0x100U<<p)|2);
        for(r=y0;r<y1;r++) {
            src=MK_FP(seg,off+(r-by)*w);
            dst=MK_FP(0xa000,DS_PAGE_WORK+r*80U);
            for(sx=((int)p-bx)&3;sx<(int)w;sx+=4) {
                x=bx+sx; if(x<cx0) continue; if(x>=cx1) break;
                if((v=src[sx])!=0) dst[(unsigned)x>>2]=v;
            }
        }
    }
}
static void birds_draw(int cx0,int cx1,unsigned top,unsigned bottom,unsigned front) {
    unsigned i;
    for(i=0;i<bird_count;i++) {
        if(bird_x[i]==CLOUD_HIDDEN || (bird_word(i*20U+8U)&2U)!=front) continue;
        sprite_blit(bird_segment,bird_sprites+bird_f[i]*bird_h*bird_w,bird_w,bird_h,bird_x[i],(unsigned)bird_y[i],cx0,cx1,top,bottom);
    }
}
static void birds_update(unsigned long t) {
    unsigned i,f; int x,y,ox,oy,l,r,top,bot;
    for(i=0;i<bird_count;i++) {
        ox=bird_x[i]; oy=bird_y[i];
        if(!bird_at(i,t,&x,&y,&f)) { x=CLOUD_HIDDEN; y=0; f=0; }
        if(x==ox && y==oy && f==bird_f[i]) continue;
        bird_x[i]=x; bird_y[i]=y; bird_f[i]=f;
        if(ox!=CLOUD_HIDDEN && x!=CLOUD_HIDDEN && x-ox<=(int)bird_w && ox-x<=(int)bird_w) {
            l=x<ox?x:ox; r=(x>ox?x:ox)+(int)bird_w; top=y<oy?y:oy; bot=(y>oy?y:oy)+(int)bird_h;
            cloud_rect(l,r,(unsigned)top,(unsigned)bot);
        } else {
            if(ox!=CLOUD_HIDDEN) cloud_rect(ox,ox+(int)bird_w,(unsigned)oy,(unsigned)oy+bird_h);
            if(x!=CLOUD_HIDDEN) cloud_rect(x,x+(int)bird_w,(unsigned)y,(unsigned)y+bird_h);
        }
    }
    audio_poll();
}
/* ---- Swimmers ---------------------------------------------------------
   Optional SWIM.VGA: 'DSW1', u16 w,h,frames,swimmers, then per swimmer u16
   period,phase,x0,y,distance,ticks_per_pixel,flags(1 = swim left),frame0,
   frame_count; then frames*w*h sprite bytes (0 = clear). With
   u=(t+phase)%period it has swum d=u/ticks_per_pixel pixels: while
   d<distance its left edge is x0+d (x0-d swimming left) and it shows frame
   frame0+u*frame_count/(distance*ticks_per_pixel), so the frames play once
   along the way (surfacing, gliding, diving); then it is away until the
   period repeats. Swimmers are the lowest layer, under birds and clouds, and
   water glints keep out of their lanes. */
#define MAX_SWIMMERS 8
#define SWIM_FIELDS 9U
static unsigned swim_w,swim_h,swim_sprites,swim_f[MAX_SWIMMERS];
static int swim_x[MAX_SWIMMERS];
static unsigned swim_word(unsigned at) {
    unsigned char far *b=MK_FP(swim_segment,at); return b[0]|((unsigned)b[1]<<8);
}
static void load_swimmers(void) {
    unsigned char head[12]; unsigned w,h,frames,n,i,at,recs,period,x0,y,dist,tpp,f0,fc; unsigned long size;
    int fd=open_read(asset("SWIM.VGA"));
    swim_count=0; swim_segment=0;
    if(fd<0) return;
    if(!read_exact(fd,head,12) || memcmp(head,"DSW1",4)) goto done;
    w=head[4]|((unsigned)head[5]<<8); h=head[6]|((unsigned)head[7]<<8);
    frames=head[8]|((unsigned)head[9]<<8); n=head[10]|((unsigned)head[11]<<8);
    if(!w || w>64 || !h || h>32 || !frames || frames>64 || !n || n>MAX_SWIMMERS) goto done;
    recs=n*SWIM_FIELDS*2U; size=recs+(unsigned long)frames*w*h;
    if(size>60000UL) goto done;
    swim_segment=alloc_paragraphs((unsigned)((size+15UL)>>4));
    if(!swim_segment) goto done;
    if(!read_exact(fd,MK_FP(swim_segment,0),(unsigned)size)) goto bad;
    for(i=0;i<n;i++) {
        at=i*SWIM_FIELDS*2U;
        period=swim_word(at); x0=swim_word(at+4U); y=swim_word(at+6U); dist=swim_word(at+8U); tpp=swim_word(at+10U);
        f0=swim_word(at+14U); fc=swim_word(at+16U);
        if(!period || swim_word(at+2U)>=period || !dist || !tpp || (unsigned long)dist*tpp>period ||
           !fc || f0>=frames || fc>frames-f0 || y+h>200U || x0+w>320U ||
           ((swim_word(at+12U)&1U) ? x0<dist-1U : x0+dist-1U+w>320U)) goto bad;
    }
    swim_w=w; swim_h=h; swim_sprites=recs; swim_count=n; goto done;
bad:
    if(swim_segment>=0xa000U) dsHighParagraphs-=(unsigned)((size+15UL)>>4); else dsLowParagraphs-=(unsigned)((size+15UL)>>4);
    _dos_freemem(swim_segment); swim_segment=0;
done:
    _dos_close(fd);
}
/* Where swimmer i is at scene tick t: 0 when away. */
static int swim_at(unsigned i,unsigned long t,int *x,unsigned *frame) {
    unsigned at=i*SWIM_FIELDS*2U,u,d,dist=swim_word(at+8U),tpp=swim_word(at+10U);
    u=(unsigned)((t+swim_word(at+2U))%swim_word(at)); d=u/tpp;
    if(d>=dist) return 0;
    *x=(swim_word(at+12U)&1U) ? (int)swim_word(at+4U)-(int)d : (int)(swim_word(at+4U)+d);
    *frame=swim_word(at+14U)+(unsigned)((unsigned long)u*swim_word(at+16U)/((unsigned long)dist*tpp));
    return 1;
}
/* Does a glint spot (row y, columns x..x+len-1) lie in a swimmer's lane? */
static int swim_lane(unsigned x,unsigned y,unsigned len) {
    unsigned i,at,x0,y0,dist,left,right;
    for(i=0;i<swim_count;i++) {
        at=i*SWIM_FIELDS*2U; x0=swim_word(at+4U); y0=swim_word(at+6U); dist=swim_word(at+8U);
        left=(swim_word(at+12U)&1U) ? x0-(dist-1U) : x0; right=left+dist-1U+swim_w;
        left&=~3U; right=(right+3U)&~3U;   /* redraws cover whole 4-pixel columns */
        if(y>=y0 && y<y0+swim_h && x<right && x+len>left) return 1;
    }
    return 0;
}
static void swim_draw(int cx0,int cx1,unsigned top,unsigned bottom) {
    unsigned i;
    for(i=0;i<swim_count;i++) {
        if(swim_x[i]==CLOUD_HIDDEN) continue;
        sprite_blit(swim_segment,swim_sprites+swim_f[i]*swim_h*swim_w,swim_w,swim_h,swim_x[i],swim_word(i*SWIM_FIELDS*2U+6U),cx0,cx1,top,bottom);
    }
}
static void swims_update(unsigned long t) {
    unsigned i,f,y; int x,ox;
    for(i=0;i<swim_count;i++) {
        ox=swim_x[i];
        if(!swim_at(i,t,&x,&f)) { x=CLOUD_HIDDEN; f=0; }
        if(x==ox && f==swim_f[i]) continue;
        swim_x[i]=x; swim_f[i]=f; y=swim_word(i*SWIM_FIELDS*2U+6U);
        if(ox!=CLOUD_HIDDEN && x!=CLOUD_HIDDEN && x-ox<=(int)swim_w && ox-x<=(int)swim_w)
            cloud_rect(x<ox?x:ox,(x>ox?x:ox)+(int)swim_w,y,y+swim_h);
        else {
            if(ox!=CLOUD_HIDDEN) cloud_rect(ox,ox+(int)swim_w,y,y+swim_h);
            if(x!=CLOUD_HIDDEN) cloud_rect(x,x+(int)swim_w,y,y+swim_h);
        }
    }
    audio_poll();
}
/* ---- Twinkling stars -------------------------------------------------
   Optional TWINKLE.VGA: 'DST1', u16 stars, u16 pixels, then per star
   u16 period,phase,soft,dim_start,dim_ticks,first,count; then per pixel
   u16 x, u8 y, u8 half colour, u8 dim colour. With u=(t+phase)%period a star
   is dim for dim_start<=u<dim_start+dim_ticks, half-dim for other u<soft,
   else as painted. A change rewrites its pixels in the clean page and then
   rebuilds that small area (with any cloud in front) on the shown page. */
#define MAX_STARS 128
#define MAX_STAR_PIXELS 1024
static unsigned star_pixels,star_base,star_pixel_total;   /* offsets in star_segment; pixel count */
static void load_twinkles(void) {
    unsigned char head[8]; unsigned n,m,i,size,period,soft,ds,dt,first,count;
    unsigned char far *b; int h=open_read(asset("TWINKLE.VGA"));
    star_count=0; star_segment=0;
    if(h<0) return;
    if(!read_exact(h,head,8) || memcmp(head,"DST1",4)) goto done;
    n=head[4]|((unsigned)head[5]<<8); m=head[6]|((unsigned)head[7]<<8);
    if(!n || n>MAX_STARS || !m || m>MAX_STAR_PIXELS) goto done;
    star_pixels=n*14U; star_base=star_pixels+m*5U; size=star_base+n+m;
    star_segment=alloc_paragraphs((size+15U)>>4);
    if(!star_segment) goto done;
    b=MK_FP(star_segment,0);
    if(!read_exact(h,b,star_base)) goto bad;
    for(i=0;i<n;i++) {
        unsigned char far *p=b+i*14U;
        period=p[0]|((unsigned)p[1]<<8); soft=p[4]|((unsigned)p[5]<<8);
        ds=p[6]|((unsigned)p[7]<<8); dt=p[8]|((unsigned)p[9]<<8);
        first=p[10]|((unsigned)p[11]<<8); count=p[12]|((unsigned)p[13]<<8);
        if(!period || (p[2]|((unsigned)p[3]<<8))>=period || soft>=period || ds>soft || dt>soft-ds ||
           !count || first>m || count>m-first) goto bad;
    }
    for(i=0;i<m;i++) {
        unsigned char far *p=b+star_pixels+i*5U;
        if((p[0]|((unsigned)p[1]<<8))>=320 || p[2]>=200) goto bad;
    }
    star_count=n; star_pixel_total=m; goto done;
bad:
    if(star_segment>=0xa000U) dsHighParagraphs-=(size+15U)>>4; else dsLowParagraphs-=(size+15U)>>4;
    _dos_freemem(star_segment); star_segment=0;
done:
    _dos_close(h);
}
static unsigned star_word(unsigned at) {
    unsigned char far *b=MK_FP(star_segment,at); return b[0]|((unsigned)b[1]<<8);
}
/* After the background is in the clean page: remember each pixel's colour. */
static void stars_reset(void) {
    unsigned i,x,y; unsigned char far *b=MK_FP(star_segment,0),far *p;
    if(!star_count) return;
    for(i=0;i<star_count;i++) b[star_base+i]=0;
    for(i=0;i<star_pixel_total;i++) {
        p=b+star_pixels+i*5U; x=p[0]|((unsigned)p[1]<<8); y=p[2];
        outpw(0x3ce,((x&3U)<<8)|4);
        b[star_base+star_count+i]=*(unsigned char far *)MK_FP(0xa000,DS_PAGE_CLEAN+y*80U+(x>>2));
    }
}
static void cloud_rect(int left,int right,unsigned top,unsigned bottom);
static void stars_update(unsigned long t) {
    unsigned i,k,u,state,first,count,x,y,ds,c; int l,r; unsigned top,bottom;
    unsigned char far *b=MK_FP(star_segment,0),far *p;
    for(i=0;i<star_count;i++) {
        u=(unsigned)((t+star_word(i*14U+2U))%star_word(i*14U));
        ds=star_word(i*14U+6U);
        state=(u>=ds && u-ds<star_word(i*14U+8U)) ? 2U : u<star_word(i*14U+4U) ? 1U : 0U;
        if(state==b[star_base+i]) continue;
        b[star_base+i]=(unsigned char)state;
        first=star_word(i*14U+10U); count=star_word(i*14U+12U);
        l=320; r=0; top=200; bottom=0;
        for(k=first;k<first+count;k++) {
            p=b+star_pixels+k*5U; x=p[0]|((unsigned)p[1]<<8); y=p[2];
            c=state==2U ? p[4] : state==1U ? p[3] : b[star_base+star_count+k];
            outpw(0x3c4,(0x100U<<(x&3))|2);
            *(unsigned char far *)MK_FP(0xa000,DS_PAGE_CLEAN+y*80U+(x>>2))=(unsigned char)c;
            if((int)x<l) l=(int)x; if((int)x>=r) r=(int)x+1; if(y<top) top=y; if(y>=bottom) bottom=y+1;
        }
        cloud_rect(l,r,top,bottom);
        if(state!=0U) dsTwinkles++;
    }
}
/* ---- Animated patch ---------------------------------------------------
   Optional ANIM.VGA: 'DSA1', u16 x,y,w,h,frames,steps, then steps*(u16
   frame,u16 ticks), then frames*w*h opaque pixels. The steps loop: with
   u=t%(sum of ticks) the step whose span holds u picks the frame. A new
   frame is written into the clean page (it is part of the background) and
   that area is rebuilt on the shown page with clouds, birds and swimmers in
   front. Keep the rect off the SHIMMER.CFG rows and off twinkling stars. */
#define MAX_ANIM_STEPS 1024U
static unsigned anim_x,anim_y,anim_w,anim_h,anim_steps,anim_pixels,anim_step,anim_shown,anim_count_bytes;
static unsigned long anim_period,anim_from;   /* loop length; tick where anim_step starts */
static unsigned anim_word(unsigned at) {
    unsigned char far *b=MK_FP(anim_segment,at); return b[0]|((unsigned)b[1]<<8);
}
static void load_anim(void) {
    unsigned char head[16]; unsigned x,y,w,h,frames,steps,i,d; unsigned long size,period=0;
    int fd=open_read(asset("ANIM.VGA"));
    anim_segment=0; anim_steps=0;
    if(fd<0) return;
    if(!read_exact(fd,head,16) || memcmp(head,"DSA1",4)) goto done;
    x=head[4]|((unsigned)head[5]<<8); y=head[6]|((unsigned)head[7]<<8); w=head[8]|((unsigned)head[9]<<8);
    h=head[10]|((unsigned)head[11]<<8); frames=head[12]|((unsigned)head[13]<<8); steps=head[14]|((unsigned)head[15]<<8);
    if(!w || !h || x>=320 || y>=200 || w>320U-x || h>200U-y || !frames || !steps || steps>MAX_ANIM_STEPS) goto done;
    size=4UL*steps+(unsigned long)frames*w*h;
    if(size>60000UL) goto done;
    anim_segment=alloc_paragraphs((unsigned)((size+15UL)>>4));
    if(!anim_segment) goto done;
    if(!read_exact(fd,MK_FP(anim_segment,0),(unsigned)size)) goto bad;
    for(i=0;i<steps;i++) {
        d=anim_word(i*4U+2U);
        if(anim_word(i*4U)>=frames || !d) goto bad;
        period+=d;
    }
    anim_x=x; anim_y=y; anim_w=w; anim_h=h; anim_count_bytes=frames*w*h; anim_pixels=4U*steps; anim_period=period; anim_steps=steps; goto done;
bad:
    if(anim_segment>=0xa000U) dsHighParagraphs-=(unsigned)((size+15UL)>>4); else dsLowParagraphs-=(unsigned)((size+15UL)>>4);
    _dos_freemem(anim_segment); anim_segment=0;
done:
    _dos_close(fd);
}
/* Animation colours are in use too: glints must not borrow them. */
static void anim_mark_used(void) {
    unsigned i,n; unsigned char far *b; unsigned char c;
    if(!anim_steps) return;
    b=MK_FP(anim_segment,anim_pixels); n=anim_count_bytes;
    for(i=0;i<n;i++) { c=b[i]; used_colors[c>>3]|=(unsigned char)(1U<<(c&7)); }
}
static void anim_update(unsigned long t) {
    unsigned long u; unsigned f,p,r,sx; unsigned char far *src,far *dst;
    if(!anim_steps) return;
    u=t%anim_period;
    if(u<anim_from) { anim_step=0; anim_from=0; }
    while(u-anim_from>=anim_word(anim_step*4U+2U)) { anim_from+=anim_word(anim_step*4U+2U); anim_step++; }
    f=anim_word(anim_step*4U);
    if(f==anim_shown) return;
    anim_shown=f;
    for(p=0;p<4;p++) {
        outpw(0x3c4,(0x100U<<p)|2);
        for(r=0;r<anim_h;r++) {
            src=MK_FP(anim_segment,anim_pixels+(f*anim_h+r)*anim_w);
            dst=MK_FP(0xa000,DS_PAGE_CLEAN+(anim_y+r)*80U);
            for(sx=(p-anim_x)&3U;sx<anim_w;sx+=4) dst[(anim_x+sx)>>2]=src[sx];
        }
    }
    cloud_rect((int)anim_x,(int)(anim_x+anim_w),anim_y,anim_y+anim_h);
    audio_poll();
}
static void clouds_update(unsigned long t) {
    unsigned k; int nx,old; struct Cloud *c;
    for(k=0;k<cloud_count;k++) {
        c=clouds+k; nx=cloud_x(c,t); old=c->x;
        if(nx==old) continue;
        c->x=nx;
        if(old==CLOUD_HIDDEN) cloud_rect(nx,nx+(int)c->w,c->y,c->y+c->h);
        else if(nx>old && nx-old<=(int)c->w) cloud_rect(old,nx+(int)c->w,c->y,c->y+c->h);
        else { cloud_rect(old,old+(int)c->w,c->y,c->y+c->h); cloud_rect(nx,nx+(int)c->w,c->y,c->y+c->h); }
        audio_poll();
    }
}
static int in_cycle(unsigned i) {
    unsigned c;
    for(c=0;c<cycle_count;c++) if(i>=cycles[c].start && i<=cycles[c].end) return 1;
    return 0;
}
static unsigned source_of(unsigned i) {
    unsigned c,n,k,off;
    for(c=0;c<cycle_count;c++) {
        if(i<cycles[c].start || i>cycles[c].end) continue;
        n=cycles[c].end-cycles[c].start+1U; k=cycle_step[c]%n; off=i-cycles[c].start;
        /* ScummVM palette.cpp: flag 2 clear rotates "forward" (end to start). */
        return cycles[c].start+((cycles[c].flags&2) ? (off+k)%n : (off+n-k)%n);
    }
    return i;
}
static void write_dac(unsigned first,unsigned last) {
    unsigned i,s;
    outp(0x3c8,first);
    for(i=first;i<=last;i++) {
        s=source_of(i)*3;
        outp(0x3c9,(palette[s]*level)>>6); outp(0x3c9,(palette[s+1]*level)>>6); outp(0x3c9,(palette[s+2]*level)>>6);
    }
}
static void show(unsigned long now) {
    unsigned c,changed=0,fade,glints; unsigned long t=now+scene_offset,since=now-begin_tick,jiffies;
    jiffies=t/28UL*3UL+(t%28UL)*3UL/28UL; /* 1/60 s, the SCUMM timer unit */
    for(c=0;c<cycle_count;c++) {
        unsigned step=(unsigned)((jiffies/cycles[c].period)%(cycles[c].end-cycles[c].start+1U));
        if(step!=cycle_step[c]) { cycle_step[c]=step; changed|=1U<<c; }
    }
    stars_update(t);
    anim_update(t);
    clouds_update(t);
    birds_update(t);
    swims_update(t);
    glints=shimmer_update(t);
    fade=since>=FADE_TICKS ? 64U : (unsigned)(since*64UL/FADE_TICKS);
    if(fade!=level) { level=fade; wait_retrace(); write_dac(0,255); return; }
    if(!changed && !glints) return;
    wait_retrace();
    for(c=0;c<cycle_count;c++) if(changed&(1U<<c)) write_dac(cycles[c].start,cycles[c].end);
    for(c=0;c<glint_count;c++) if(glints&(1U<<c)) write_dac(glint_slot[c],glint_slot[c]);
}
static void leave_video(void) {
    if(!video_active) return;
    if(dsKeepText) { bios_mode(0x83); restore_font(); } else bios_mode(oldmode);
    video_active=0;
}
int dsBegin(const char *directory) {
    unsigned c;
    if(installed || video_active) { dsError=1; return 0; }
    dsError=0; dsFrames=0; dsSceneTicks=0; dsFault=0; dsAdlib=0; dsTwinkles=0;
    ticks=0; bios_phase=0; audio_due=0; audio_fault=0; opl_pit_guard=1;
    if(!loaded && !dsLoad(directory)) { dsError=1; return 0; }
    oldmode=bios_current_mode();
    adlib=detect_opl(); dsAdlib=adlib;
    if(adlib) { silence(); opl(1,0x20); }
    /* Mode 13h without clearing memory, then unchained (four pages). */
    bios_mode(dsKeepText ? 0x93 : 0x13); video_active=1;
    outpw(0x3c4,0x0604); outpw(0x3d4,0x0014); outpw(0x3d4,0xe317);
    if(dsKeepText) plane_copy(2,3,8192);
    level=0; outp(0x3c8,0); for(c=0;c<768;c++) outp(0x3c9,0);
    outpw(0x3c4,0x0f02); _fmemset(MK_FP(0xa000,DS_PAGE_SHOWN),0,48000U);
    set_start(DS_PAGE_SHOWN);
    if(song_count) select_song(0);
    start_timer();
    if(!draw_background()) { dsError=2; dsEnd(); return 0; }
    vram_copy(DS_PAGE_SHOWN,DS_PAGE_CLEAN,16000U);
    for(c=0;c<MAX_CYCLES;c++) cycle_step[c]=0xffffU;
    for(c=0;c<MAX_CLOUDS;c++) clouds[c].x=CLOUD_HIDDEN;
    for(c=0;c<MAX_BIRDS;c++) { bird_x[c]=CLOUD_HIDDEN; bird_y[c]=0; bird_f[c]=0; }
    for(c=0;c<MAX_SWIMMERS;c++) { swim_x[c]=CLOUD_HIDDEN; swim_f[c]=0; }
    stars_reset();
    anim_step=0; anim_from=0; anim_shown=0xffffU;
    _disable(); begin_tick=ticks; _enable();
    last_frame=begin_tick-FRAME_TICKS;
    return 1;
}
void dsStep(void) {
    unsigned long now;
    if(!installed) return;
    audio_poll();
    _disable(); now=ticks; _enable();
    if(now-last_frame<FRAME_TICKS) return;
    last_frame=now;
    show(now);
    dsFrames++; dsSceneTicks=now+scene_offset; dsFault=audio_fault;
}
void dsEnd(void) {
    if(installed) { stop_timer(); if(adlib) silence(); }
    leave_video();
    save_volume();
}
unsigned dsGetVolume(void) { return master_level; }
int dsKey(unsigned key) {
    if(!installed) return 0;
    key&=255;
    if(key=='+' || key=='=' || key=='-' || key=='_') { change_volume((key=='+' || key=='=')?1:-1); return 1; }
    if(key=='m' || key=='M') { muted=!muted; if(adlib) silence(); if(song_count) select_song(song_index); return 1; }
    if((key=='n' || key=='N') && song_count) { if(adlib) silence(); select_song((song_index+1)%song_count); return 1; }
    return 0;
}

#ifndef DOS_SCENES_EMBEDDED
static void say(const char *s) { unsigned n; _dos_write(1,s,strlen(s),&n); }
static void say_number(unsigned long v) {
    char b[11]; int i=10; b[i]=0;
    do { b[--i]=(char)('0'+v%10); v/=10; } while(v);
    say(b+i);
}
static unsigned long number(const char *s) { unsigned long v=0; while(*s>='0' && *s<='9') v=v*10+(unsigned)(*s++-'0'); return v; }
/* Linear 320x200 pixels of the shown page, then the 768-byte DAC. */
static void dump_screen(void) {
    volatile unsigned char far *v; unsigned y,p,i; int h; unsigned wrote;
    if(_dos_creat(asset("LAST.VGA"),0,&h)) return;
    for(y=0;y<200;y++) {
        v=MK_FP(0xa000,DS_PAGE_SHOWN+y*80U);
        for(p=0;p<4;p++) { outpw(0x3ce,(p<<8)|4); for(i=0;i<80;i++) row[i*4+p]=v[i]; }
        _dos_write(h,row,320,&wrote);
    }
    outp(0x3c7,0);
    for(i=0;i<768;i+=256) { for(y=0;y<256;y++) io[y]=(unsigned char)inp(0x3c9); _dos_write(h,io,256,&wrote); }
    _dos_close(h);
}
int main(int argc,char **argv) {
    unsigned long frames=0,limit=0; int i,dump=0; unsigned key; const char *directory=0;
    for(i=1;i<argc;i++) {
        if(!stricmp(argv[i],"/DUMP")) dump=1;
        else if(!stricmp(argv[i],"/SLOWOPL")) opl_slow=1;
        else if(!stricmp(argv[i],"/SILENT")) muted=1;
        else if(!strnicmp(argv[i],"/FRAMES=",8)) limit=number(argv[i]+8);
        else if(!strnicmp(argv[i],"/AT=",4)) scene_offset=number(argv[i]+4)*560UL;
        else if(argv[i][0]!='/' && !directory) directory=argv[i];
        else { say("SCENEVGA [directory] [/SILENT] [/FRAMES=n] [/AT=seconds] [/DUMP]\r\nEsc: exit  M: audio on/off  N: next song  +/-: volume\r\n"); return 0; }
    }
    {
        union REGS r; r.x.ax=0x1a00; int86(0x10,&r,&r);
        if(r.h.al!=0x1a || (r.h.bl!=7 && r.h.bl!=8)) { say("VGA required.\r\n"); return 1; }
    }
    if(!dsLoad(directory)) { say("Missing or invalid scene assets, or not enough memory.\r\n"); return 1; }
    if(!dsBegin(directory)) { dsUnload(); say("Cannot show the scene.\r\n"); return 1; }
    while(!limit || dsFrames<limit) {
        if(_bios_keybrd(_KEYBRD_READY)) {
            key=_bios_keybrd(_KEYBRD_READ);
            if((key&255)==27 || !dsKey(key)) break;
        }
        dsStep();
    }
    frames=dsFrames;
    if(dump) dump_screen();
    dsEnd();
    say("Rendered "); say_number(frames); say(" frames in "); say_number(ticks); say(" timer ticks.\r\n");
    say("Scene ticks: "); say_number(dsSceneTicks); say("\r\n");
    say("AdLib: "); say(adlib?"present":"absent"); say("; OPL bytes: "); say_number(song_count?song_sizes[0]:0); say("\r\n");
    say("Asset memory: "); say_number(dsHighParagraphs); say(" paragraphs upper, "); say_number(dsLowParagraphs); say(" conventional\r\n");
    dsUnload();
    return 0;
}
#endif
