"""Compile the actual playback grid renderer on the host with bounded fake DMA."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest


class GridNV16(unittest.TestCase):
    def test_playback_grid(self):
        src = (Path(__file__).resolve().parents[1] / "qemu/nikon-z9-lab.c").read_text()

        def part(begin, end):
            i = src.index(begin)
            return src[i:src.index(end, i)]

        source = (PRE + part("typedef struct Z9PathEdge", "typedef struct Z9Engine1518")
                  + DMA + part("static float graphics_float", "static bool graphics_color_range")
                  + part("static bool graphics_color_ready", "static void graphics_color_begin")
                  + '#include "nikon-graphics-pixels.h"\n'
                  + part("static void graphics_color_begin", "typedef struct Z9ImageSpan")
                  + STUB + part("static unsigned graphics_grid_plane", "static bool graphics_path_edge")
                  + CASES)
        with tempfile.TemporaryDirectory() as tmp:
            exe = Path(tmp) / "grid"
            flags = os.getenv("CFLAGS", "").split()
            subprocess.run([os.getenv("CC", "cc"), "-std=c11", "-Wall", "-Werror", "-Wno-unused-function",
                            *flags, "-I", str(Path(__file__).resolve().parents[1] / "qemu"), "-x", "c", "-", "-o", str(exe), "-lm"],
                           input=source, text=True, check=True)
            subprocess.run([exe], check=True)


PRE = r"""
#include <assert.h>
#include <inttypes.h>
#include <math.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#define MiB (1u<<20)
#define MIN(x,y) ((x)<(y)?(x):(y))
#define MAX(x,y) ((x)>(y)?(x):(y))
#define CLAMP(x,l,h) MIN(h,MAX(l,x))
#define Z9_PATH_MAX_EDGES 1
#define extract32(v,s,n) (((v)>>(s))&((1u<<(n))-1))
#define sextract32(v,s,n) ((int32_t)((v)<<(32-(s)-(n)))>>(32-(n)))
static void cleanup(uint8_t **p) {free(*p);}
#define g_autofree __attribute__((cleanup(cleanup)))
#define g_try_malloc malloc
#define g_try_new(t, n) ((t *)malloc(sizeof(t) * (n)))
#define g_new0(t, n) ((t *)calloc((n) + 1, sizeof(t)))
#define g_free free
#define g_auto(t) __attribute__((cleanup(t##_cleanup))) t
#define G_DEFINE_AUTO_CLEANUP_CLEAR_FUNC(t, f) static inline void t##_cleanup(t *p) { f(p); }
"""

DMA = r"""
typedef struct { Z9Graphics graphics; } NikonZ9State;
#define Y 0x77af8d80u
static unsigned plane = 640*360;
#define UV (Y + plane)
#define OUT 0x722fd000u
static uint8_t y[1920*1080], uv[1920*1080], dest[1280*3480*4];
static unsigned dest_bytes = sizeof(dest);
static int mode, writes, reads;
static bool graphics_dma_address(NikonZ9State *s, uint32_t a, uint64_t n, uint64_t *p)
{
    *p = a;
    if (a == UV) {
        if (mode == 1) return false;
        if (mode == 2) *p = Y;
        if (mode == 3) *p = OUT + 8;
    }
    return ((a==Y || a==UV) && n==plane) || (a==OUT && n==dest_bytes);
}
static void cpu_physical_memory_read(uint64_t a, uint8_t *p, uint64_t n)
{
    reads++;
    assert(a==Y || a==UV || (a>=OUT && a-OUT+n<=sizeof(dest)));
    memcpy(p, a==Y ? y : a==UV ? uv : dest+(a-OUT), n);
}
static void cpu_physical_memory_write(uint64_t a, const uint8_t *p, uint64_t n)
{
    assert(a>=OUT && a-OUT+n<=dest_bytes);
    writes++;
    memcpy(dest+(a-OUT),p,n);
}
"""

STUB = r"""
static bool graphics_render_yuva(NikonZ9State *s, NikonGfxImage *image, bool over,
                                 uint64_t src, uint64_t size, unsigned h,
                                 uint64_t *dst, uint64_t *pixels) {abort();}
"""

CASES = r"""
int main(void)
{
    static NikonZ9State s;
    Z9Graphics *g = &s.graphics;
    uint32_t *r = g->config48;
    assert(!graphics_grid_param(g,0x4b8,UV));
    g->image_pending = g->image_initialized = g->yuv_inverse_valid = true;
    assert(graphics_grid_param(g,0x4b8,UV) && graphics_grid_param(g,0x4b4,0x71));
    assert(!graphics_grid_param(g,0x4b8,UV+1) && !graphics_grid_param(g,0x4b4,0x72));
    assert(graphics_image48(0x4b8,0) && graphics_image48(0x4b4,3));
    /* Reproduce C2.00 command a1af43dc0 through the final draw state. */
    r[0x4b2]=Y; r[0x4b8]=UV; r[0x4b3]=0x01680280; r[0x4b4]=0x71;
    r[0x4c0]=0x101; r[0x4c2]=1; r[0x4c3]=0x330000; r[0x4c4]=0x24c0167;
    r[0x4b7]=1; r[0x4b1]=1; r[0x20]=r[0x22]=OUT;
    r[0x21]=r[0x23]=0x5000003; r[0x2a]=r[0x2b]=UINT32_MAX;
    r[0x900]=0x4e4e0002;
    uint32_t inverse[]={256,0,359,256,0x7a8,0x749,256,454,0};
    memcpy(&r[0x911],inverse,sizeof(inverse));
    r[0x781]=r[0x783]=r[0x785]=65536;
    g->config46[0x60]=0x48; g->config47[0xc0]=0x10004; g->config47[0xc1]=255;
    g->config47[0x72]=538; g->config47[0x73]=360;
    g->config47[0xdf]=1; g->config47[0xe1]=0x04ff0d97;
    g->vectors[0x12c]=0x45598000; g->image_control[0]=1;
    g->image_geometry[0]=0x44068000; g->image_geometry[1]=0x43b40000;
    uint32_t matrix[]={0x3f749400,0,0x42f3ffff,0,0xbf733300,0x45027fff,0,0,0x3f800000};
    memcpy(g->image_matrix,matrix,sizeof(matrix));
    for (mode=3;mode;mode--) assert(!graphics_render_image(&s));
    g->yuv_inverse_valid=false; assert(!graphics_render_image(&s)); g->yuv_inverse_valid=true;
    const unsigned bad[]={0x4c4,0x4b3,0x4b8,0x4b7,0x911,0x900,0x4b4,0x2a,0x200};
    for (unsigned i=0;i<sizeof(bad)/sizeof(*bad);i++) {
        r[bad[i]]^=1;
        assert(!graphics_render_image(&s));
        r[bad[i]]^=1;
    }
    assert(!reads && !writes && !g->image_jobs && g->image_pending);
    memset(y,100,sizeof(y)); memset(uv,128,sizeof(uv));
    for (unsigned row=0; row<360; row++) {
        uv[row*640+51]=240; /* shared V for x=50,51 */
        uv[row*640+588]=240; /* shared U for x=588,589 */
    }
    assert(graphics_render_image(&s));
    /* two source planes; one write per covered row, target not read for SRC */
    assert(writes==342 && reads==2 && !g->image_pending && g->image_jobs==1);
    assert(g->image_pixels==514*342 && g->image_source==Y && g->image_target==OUT);
    uint8_t *row=dest+4*1280*1392;
    assert(row[121*4+3]==0 && row[636*4+3]==0);
    assert(row[122*4]>240 && row[122*4+2]==100 && row[122*4+3]==255);
    assert(row[635*4+2]>240 && row[635*4]==100);
    assert(!memcmp(row+300*4,(uint8_t[]){100,100,100,255},4));
    /* 160x120 JPEG thumbnail, 136x90 child at (12,16). */
    g->image_pending=true;
    plane=160*120;
    r[0x4b3]=0x007800a0;
    r[0x4c3]=0xc0010; r[0x4c4]=0x930069;
    g->image_geometry[0]=0x43080000; g->image_geometry[1]=0x42b40000;
    g->config47[0x72]=136; g->config47[0x73]=90;
    assert(!graphics_render_image(&s)); /* stale 640x360 UV */
    r[0x4b8]=UV;
    assert(graphics_render_image(&s));
    assert(writes==342+85 && reads==4 && g->image_pixels==514*342+130*85 && g->image_jobs==2);
    /* PB55 3x2 index, OK pressed while it loads a card with six clips: the
     * fourth cell is drawn from a 1920x1080 picture. Captured command (last
     * draw of 459 words); refusing it stopped the engine and every later key. */
    g->image_pending=true;
    plane=1920*1080;
    r[0x4b3]=0x04380780; r[0x4c3]=0; r[0x4c4]=0x077f0437; r[0x4b8]=UV;
    assert(r[0x4b8]==0x77cf3180);
    g->config47[0x72]=1920; g->config47[0x73]=1080; g->config47[0xe1]=0x04ff0d37;
    g->vectors[0x12c]=0x45538000; dest_bytes=1280*3384*4;
    g->image_geometry[0]=0x44f00000; g->image_geometry[1]=0x44870000;
    uint32_t cell[]={0x3e511000,0,0x41efffff,0,0xbe509400,0x44d1a000,0,0,0x3f800000};
    memcpy(g->image_matrix,cell,sizeof(cell));
    memset(y,100,sizeof(y)); memset(uv,128,sizeof(uv)); memset(dest,0,sizeof(dest));
    assert(graphics_render_image(&s));
    /* One write for each of the cell's 220 rows, 392 pixels wide. */
    assert(writes==342+85+220 && g->image_pixels==514*342+130*85+392*220);
    assert(reads==6 && g->image_jobs==3 && !g->image_pending);
    row=dest+4*1280*1800;
    assert(row[29*4+3]==0 && row[422*4+3]==0);
    assert(!memcmp(row+30*4,(uint8_t[]){100,100,100,255},4) && row[421*4+3]==255);
    /* The size comes from the command. Not one of a list, but still checked. */
    assert(graphics_grid_plane(0x02d00500)==1280*720 && graphics_grid_plane(0x04380654)==1620*1080);
    assert(!graphics_grid_plane(0x04380781) && !graphics_grid_plane(0) &&
           !graphics_grid_plane(0x0780) && !graphics_grid_plane(0x20002000));
    return 0;
}
"""

if __name__ == "__main__":
    unittest.main()
