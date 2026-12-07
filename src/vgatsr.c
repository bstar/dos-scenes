/* DOS Scenes VGA resident launcher. Original code, MIT license.
   Hardware IRQs only record requests; the scene runs at INT 28h on a private
   stack. Music, palette and colour cycles are loaded at install time (music
   into an upper memory block when DOS has one), so activation needs no free
   DOS memory. The text screen and font stay in VRAM the scene never draws to,
   so no text or font buffer is kept resident. No C stdio is linked. */
#include <dos.h>
#include <i86.h>
#include <bios.h>
#include <conio.h>
#include <stdlib.h> /* _psp, _osmajor declarations only */
#include <string.h>
#include "vgascene.h"
#define SIGNATURE_BX 0x5343U /* "SC" */
#define SIGNATURE_CX 0x5647U /* "VG": distinct from the EGA TSR */
#define STATE_BLOCKS 32U     /* INT 10h/1Ch state buffer, 64-byte blocks */
typedef void (__interrupt __far *Handler)(void);
static Handler previous_clock,previous_keyboard,previous_idle,previous_mux;
static volatile unsigned char far *in_dos,*critical_error;
static char scene_directory[128];
struct Resident {
    unsigned enabled,pending,busy,timeout,multiplex,last_error,psp,paragraphs;
    unsigned long idle_ticks,activations,last_frames;
    unsigned high_paragraphs,low_paragraphs,loaded_high;
};
static struct Resident __near resident;
unsigned short __near ds_saved_ss,ds_saved_sp;
unsigned char __near ds_private_stack[4096];
static unsigned char video_state[STATE_BLOCKS*64U];
static unsigned cursor_shape,cursor_position;
extern void __cdecl ds_private_call(void);
extern unsigned _STACKTOP; /* Open Watcom startup: end of the startup stack in DGROUP */
static unsigned get_psp(void) { union REGS r;r.h.ah=0x51;int86(0x21,&r,&r);return r.x.bx; }
static void set_psp(unsigned psp) { union REGS r;r.h.ah=0x50;r.x.bx=psp;int86(0x21,&r,&r); }
static void far *get_dta(void) {
    union REGS r;struct SREGS s;segread(&s);r.h.ah=0x2f;int86x(0x21,&r,&r,&s);return MK_FP(s.es,r.x.bx);
}
static void set_dta(void far *p) {
    union REGS r;struct SREGS s;segread(&s);s.ds=FP_SEG(p);r.h.ah=0x1a;r.x.dx=FP_OFF(p);int86x(0x21,&r,&r,&s);
}
static int video_save(void) {
    union REGS r;struct SREGS s;unsigned seq,map;
    if(*(unsigned char far *)MK_FP(0x40,0x49)!=3 ||
       *(unsigned short far *)MK_FP(0x40,0x4a)!=80 ||
       *(unsigned char far *)MK_FP(0x40,0x84)!=24 ||
       *(unsigned char far *)MK_FP(0x40,0x62)!=0)return 0;
    r.x.ax=0x1a00;int86(0x10,&r,&r);if(r.h.al!=0x1a || (r.h.bl!=7 && r.h.bl!=8))return 0;
    /* The font must be in block 0 (plane 2, 0..8191): that is all we keep. */
    seq=inp(0x3c4);outp(0x3c4,3);map=inp(0x3c5);outp(0x3c4,seq);if(map)return 0;
    r.x.ax=0x1c00;r.x.cx=7;int86(0x10,&r,&r);if(r.h.al!=0x1c || r.x.bx>STATE_BLOCKS)return 0;
    segread(&s);s.es=FP_SEG(video_state);r.x.ax=0x1c01;r.x.cx=7;r.x.bx=FP_OFF(video_state);int86x(0x10,&r,&r,&s);
    if(r.h.al!=0x1c)return 0;
    r.h.ah=3;r.h.bh=0;int86(0x10,&r,&r);cursor_shape=r.x.cx;cursor_position=r.x.dx;return 1;
}
static void video_restore(void) {
    union REGS r;struct SREGS s;
    /* dsEnd already set mode 83h (text kept) and put the saved font back. */
    if(*(unsigned char far *)MK_FP(0x40,0x49)!=3) { r.x.ax=0x83;int86(0x10,&r,&r); }
    segread(&s);s.es=FP_SEG(video_state);r.x.ax=0x1c02;r.x.cx=7;r.x.bx=FP_OFF(video_state);int86x(0x10,&r,&r,&s);
    *(unsigned char far *)MK_FP(0x40,0x87)&=0x7f; /* Clear the "memory kept" mode flag. */
    r.h.ah=1;r.x.cx=cursor_shape;int86(0x10,&r,&r);
    r.h.ah=2;r.h.bh=0;r.x.dx=cursor_position;int86(0x10,&r,&r);
}
static void __interrupt __far ignore_break(void) { }
static void __interrupt __far fail_critical(union INTPACK r) { r.h.al=3; }
void __cdecl ds_resident_run(void) {
    unsigned caller=get_psp(),key;void far *dta=get_dta();
    Handler old_break=_dos_getvect(0x23),old_critical=_dos_getvect(0x24);
    set_psp(resident.psp);set_dta(MK_FP(resident.psp,0x80));resident.last_error=0;
    _dos_setvect(0x23,ignore_break);_dos_setvect(0x24,(Handler)fail_critical);
    if(video_save()) {
        if(dsBegin(scene_directory)) {
            resident.activations++;
            for(;;) {
                if(_bios_keybrd(_KEYBRD_READY)) {
                    key=_bios_keybrd(_KEYBRD_READ);
                    if(!dsKey(key))break;
                }
                dsStep();
            }
            resident.last_frames=dsFrames;dsEnd();
        } else resident.last_error=1;
        video_restore();
    } else resident.last_error=2;
    _dos_setvect(0x23,old_break);_dos_setvect(0x24,old_critical);
    set_dta(dta);set_psp(caller);
}
static void __interrupt __far clock_handler(void) {
    if(!resident.busy && resident.enabled && resident.timeout) {
        resident.idle_ticks++;
        if(resident.idle_ticks>=(unsigned long)resident.timeout*182UL/10UL && !resident.pending)resident.pending=2;
    }
    _chain_intr(previous_clock);
}
static void __interrupt __far keyboard_handler(void) {
    unsigned before=*(unsigned short far *)MK_FP(0x40,0x1c),after,word;
    previous_keyboard();resident.idle_ticks=0;if(resident.pending==2)resident.pending=0;
    after=*(unsigned short far *)MK_FP(0x40,0x1c);
    if(after!=before && !resident.busy && resident.enabled) {
        word=*(unsigned short far *)MK_FP(0x40,before);
        if((word>>8)==0x1f && (*(unsigned char far *)MK_FP(0x40,0x17)&12)==12) {
            *(unsigned short far *)MK_FP(0x40,0x1c)=before;resident.pending=1;
        }
    }
}
static void __interrupt __far idle_handler(void) {
    previous_idle();
    _disable();
    if(resident.enabled && resident.pending && !resident.busy && *in_dos<=1 && !*critical_error) {
        resident.busy=1;resident.pending=0;_enable();ds_private_call();
        _disable();resident.busy=0;resident.idle_ticks=0;
    }
    _enable();
}
static void __interrupt __far mux_handler(union INTPACK r) {
    if(r.h.ah!=resident.multiplex)_chain_intr(previous_mux);
    if(r.h.al==0) {
        r.h.al=255;r.w.bx=SIGNATURE_BX;r.w.cx=SIGNATURE_CX;r.w.dx=1;
        r.w.es=FP_SEG(&resident);r.w.di=FP_OFF(&resident);
    } else if(r.h.al==1) {resident.enabled=1;resident.idle_ticks=0;}
    else if(r.h.al==2) {resident.enabled=0;resident.pending=0;}
    else if(r.h.al==3 && resident.enabled)resident.pending=1;
}

/* ---- Install-time only below this line --------------------------------- */
static void say(const char *s) { unsigned n;_dos_write(1,s,strlen(s),&n); }
static void say_number(unsigned long v) {
    char b[11];int i=10;b[i]=0;
    do { b[--i]=(char)('0'+v%10);v/=10; } while(v);
    say(b+i);
}
static void say_kb(unsigned paragraphs) {
    say_number(paragraphs/64U);say(".");say_number((paragraphs%64U)*10U/64U);say(" KB");
}
static int find_resident(unsigned *free_id,struct Resident far **found) {
    union REGS r;struct SREGS s;unsigned id;
    *free_id=0;*found=0;
    for(id=0xc0;id<=0xff;id++) {
        memset(&r,0,sizeof(r));segread(&s);r.x.ax=id<<8;int86x(0x2f,&r,&r,&s);
        if(r.h.al==0 && !*free_id)*free_id=id;
        if(r.h.al==255 && r.x.bx==SIGNATURE_BX && r.x.cx==SIGNATURE_CX) {
            *found=(struct Resident far *)MK_FP(s.es,r.x.di);return id;
        }
    }
    return 0;
}
/* INT 21h/60h: canonical full path, without pulling in the C library's. */
static int full_path(const char *name) {
    union REGS r;struct SREGS s;unsigned n;
    segread(&s);s.ds=FP_SEG(name);r.x.si=FP_OFF(name);s.es=FP_SEG(scene_directory);r.x.di=FP_OFF(scene_directory);
    r.h.ah=0x60;intdosx(&r,&r,&s);
    if(r.x.cflag)return 0;
    n=strlen(scene_directory);
    if(n>110)return 0;
    if(n>3 && scene_directory[n-1]=='\\')scene_directory[n-1]=0;
    return 1;
}
static void status(struct Resident far *found) {
    say("DOS Scenes VGA TSR: ");say(found->enabled?"on, ":"off, ");
    say_number(found->timeout);say(" seconds idle, ");say_number(found->activations);say(" activations, ");
    say_number(found->last_frames);say(" frames, error ");say_number(found->last_error);say("\r\n");
    say("Resident ");say_kb(found->paragraphs);say(found->loaded_high?" in upper memory":" in conventional memory");
    say("; assets ");say_kb(found->high_paragraphs);say(" upper, ");say_kb(found->low_paragraphs);say(" conventional\r\n");
}
static const char usage[]=
    "SCENEVGT scene-directory [/IDLE=seconds]\r\n"
    "SCENEVGT /ON | /OFF | /SHOW | /STATUS\r\n"
    "Ctrl-Alt-S: show at DOS idle. Other keys wake; +/- M N control audio.\r\n"
    "Load it with LOADHIGH (LH) to keep the program itself out of conventional memory.\r\n";
int main(int argc,char **argv) {
    union REGS r;struct SREGS s;unsigned free_id,id,env,i;struct Resident far *found;
    unsigned long seconds=120;const char *p;
    id=find_resident(&free_id,&found);
    if(argc>1 && argv[1][0]=='/') {
        if(!id) {say("DOS Scenes VGA TSR is not loaded.\r\n");return 1;}
        r.x.ax=id<<8;
        if(!stricmp(argv[1],"/ON"))r.h.al=1;
        else if(!stricmp(argv[1],"/OFF"))r.h.al=2;
        else if(!stricmp(argv[1],"/SHOW"))r.h.al=3;
        else if(stricmp(argv[1],"/STATUS")) {say(usage);return 1;}
        int86(0x2f,&r,&r);status(found);
        return 0;
    }
    if(id) {say("DOS Scenes VGA TSR is already loaded. Use /SHOW, /OFF or /STATUS.\r\n");return 0;}
    if(argc<2 || !free_id) {say(usage);return 1;}
    if(_osmajor<5 || !full_path(argv[1])) {say("DOS 5+ and a valid scene directory are required.\r\n");return 1;}
    for(i=2;i<(unsigned)argc;i++) {
        if(strnicmp(argv[i],"/IDLE=",6)) {say(usage);return 1;}
        for(seconds=0,p=argv[i]+6;*p>='0' && *p<='9' && seconds<=3600;p++)seconds=seconds*10+(unsigned)(*p-'0');
        if(*p || p==argv[i]+6 || seconds>3600) {say("Idle seconds must be 0..3600; 0 means hotkey only.\r\n");return 1;}
    }
    r.x.ax=0x1a00;int86(0x10,&r,&r);
    if(r.h.al!=0x1a || (r.h.bl!=7 && r.h.bl!=8)) {say("VGA required.\r\n");return 1;}
    dsKeepText=1;
    if(!dsLoad(scene_directory)) {say("Missing or invalid scene assets, or not enough memory.\r\n");return 1;}
    resident.psp=_psp;resident.enabled=1;resident.timeout=(unsigned)seconds;resident.multiplex=free_id;
    resident.high_paragraphs=dsHighParagraphs;resident.low_paragraphs=dsLowParagraphs;
    resident.loaded_high=_psp>=0xa000U;
    memset(&r,0,sizeof(r));segread(&s);r.h.ah=0x34;int86x(0x21,&r,&r,&s);
    in_dos=(unsigned char far *)MK_FP(s.es,r.x.bx);
    critical_error=(unsigned char far *)(r.x.bx?MK_FP(s.es,r.x.bx-1):MK_FP(s.es-1,15));
    previous_clock=_dos_getvect(8);previous_keyboard=_dos_getvect(9);
    previous_idle=_dos_getvect(0x28);previous_mux=_dos_getvect(0x2f);
    /* Keep the image only up to the top of the startup stack. The Watcom
       startup grows DGROUP into a large block (as LOADHIGH gives), and the
       near heap past the stack is never used. */
    segread(&s);
    resident.paragraphs=s.ss-_psp+((_STACKTOP+15U)>>4);
    if(resident.paragraphs>*(unsigned short far *)MK_FP(_psp-1,3))resident.paragraphs=*(unsigned short far *)MK_FP(_psp-1,3);
    say("DOS Scenes VGA resident: ");say(scene_directory);say(", Ctrl-Alt-S, idle ");say_number(seconds);say(" seconds.\r\n");
    status(&resident);
    env=*(unsigned short far *)MK_FP(_psp,0x2c);
    if(env) {_dos_freemem(env);*(unsigned short far *)MK_FP(_psp,0x2c)=0;}
    _disable();_dos_setvect(8,clock_handler);_dos_setvect(9,keyboard_handler);
    _dos_setvect(0x28,idle_handler);_dos_setvect(0x2f,(Handler)mux_handler);_enable();
    _dos_keep(0,resident.paragraphs);return 0;
}
