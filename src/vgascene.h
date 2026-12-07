/* DOS Scenes VGA runtime extras. Original code licensed under MIT.
   The common lifecycle (dsBegin/dsStep/dsEnd/dsKey) is in dos_scenes.h. */
#ifndef VGASCENE_H
#define VGASCENE_H
#include "dos_scenes.h"
#ifdef __cplusplus
extern "C" {
#endif
/* Load the persistent assets (palette, cycles, music) once, into an upper
   memory block when DOS has one. dsBegin calls it when it was not called. */
int dsLoad(const char *directory);
void dsUnload(void);
/* Set by a resident caller: keep the text screen and font in VRAM that the
   scene never draws to, and leave text mode restoration to the caller. */
extern unsigned dsKeepText;
/* Paragraphs of asset memory in upper memory and in conventional memory. */
extern unsigned dsHighParagraphs,dsLowParagraphs;
/* VRAM layout, in bytes per plane (unchained 320x200: 16000 per page).
   Plane offsets 0..8191 hold the text cells (planes 0/1) and font (plane 2);
   plane 3 offsets 0..8191 keep a copy of the font while the scene runs. */
#define DS_PAGE_SHOWN 8192U
#define DS_PAGE_WORK 24192U
#define DS_PAGE_CLEAN 40192U
#ifdef __cplusplus
}
#endif
#endif
