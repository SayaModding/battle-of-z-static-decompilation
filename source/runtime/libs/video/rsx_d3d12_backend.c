/*
 * ps3recomp - D3D12 RSX Backend
 *
 * Translates RSX GPU state to D3D12 rendering commands.
 *
 * Phase 1 implementation:
 *   - Win32 window + D3D12 device + swap chain
 *   - Clear render target to RSX clear color
 *   - Present with vsync
 *   - Basic vertex-colored triangle rendering
 *
 * This file is C with COM calls (D3D12 is a COM API).
 * We use the C interface (__uuidof not available in C, so we
 * define GUIDs manually).
 */

#ifdef _WIN32

#include <ctype.h>
#include <time.h>
#include "rsx_d3d12_backend.h"
#include "rsx_primitives.h"
#include "rsx_vertex_fetch.h"
#include "rsx_texture_layout.h"
#include "../../include/ps3emu/ps3_ftrace.h"  /* PS3_FTRACE timeline */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <math.h>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

/* D3D12 headers */
#include <d3d12.h>
#include <d3d12sdklayers.h>   /* ID3D12Debug / ID3D12InfoQueue */
#include <dxgi1_4.h>
#include <dxgi1_6.h>
#include <d3dcompiler.h>

/* We need these GUIDs — define them here to avoid uuid.lib dependency */
#include <initguid.h>

/* Every debug switch in this file is a getenv() of a string literal, many of
 * them on per-draw or per-vertex paths; the CRT walks the environment block
 * each time. The environment is fixed once the backend runs, so memoise by the
 * literal's address. Values are written before keys (release) so a reader on
 * another thread never pairs a key with a missing value. */
static const char* rsx_getenv_cached(const char* k)
{
    enum { N = 512 };
    static const char* volatile keys[N];
    static const char* volatile vals[N];
    static const char missing[1] = {0};
    unsigned h = (unsigned)(((uintptr_t)k >> 2) * 2654435761u) >> 23;   /* 9 bits */
    for (unsigned i = 0; i < N; i++, h = (h + 1) & (N - 1)) {
        const char* kk = keys[h];
        if (kk == k) { const char* v = vals[h]; return v == missing ? NULL : v; }
        if (!kk) {
            const char* v = getenv(k);
            vals[h] = v ? v : missing;
            MemoryBarrier();
            keys[h] = k;
            return v;
        }
    }
    return getenv(k);
}
#define getenv(k) rsx_getenv_cached(k)

/* Link libraries */
#pragma comment(lib, "d3d12.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "d3dcompiler.lib")

/* ---------------------------------------------------------------------------
 * Constants
 * -----------------------------------------------------------------------*/

#define FRAME_COUNT         2   /* double buffering */
#define MAX_VERTICES    393216  /* per-frame vertex buffer (dbgfont submits
                                 * ~7.5k verts/frame; leave generous headroom) */
/* Guest-VP vertex buffer capacity per frame (256 B each, x2 parity). Sized on
 * its own: a BoZ battle frame asks for ~470k and the old shared 393216 cap
 * dropped everything after the scene -- bloom, tone map, composite -- so
 * battle presented black. VP_MAX_VERTS=<n> overrides (read at init).
 * 1572864 (2026-10-29): imported fighters (XV2 Caulifla, ~2.5x a vanilla mesh) x4 on screen plus beam effects
 * overflowed 786432 -> black frames with stray triangles; doubled = 0 black in the same test (768 MB). */
static u32 s_vp_maxv = 1572864;
#define VP_MAXV s_vp_maxv
#define VP_IB_MAX (2u << 20)   /* indices per frame (x2 parity, 16 MB) */
/* Texture units per draw. BoZ's battle shaders sample t0-t7 (diffuse, toon
 * ramps, masks, shadow map); with 4 the upper units read nothing and any FP
 * declaring sampler s4+ failed PSO creation ("sampler range not bound"). */
/* 16 = every RSX texture unit. Was 8: the ruined-Namek stage's ground shader (code hash 5D1EF48A) samples
 * unit 8, its pipeline could not be built ("sampler descriptor range BaseShaderRegister=8 not fully bound
 * in root signature"), and every draw with it was skipped -- the floor of "Namek in ruins" was missing. */
#define D3D_TEX_UNITS 16
#define SAMP_TABLES   128   /* distinct guest sampler combinations (x16 = 2048, the heap max) */
#define MAX_DRAWS         4096  /* per-frame draw records. Was 2048, sized from a
                                 * measured worst case of ~1841 in a plain fight. A
                                 * busy mission (eight fighters) with the pause menu
                                 * open goes past that: every letter of its text is a
                                 * draw of its own, and the records past the limit were
                                 * dropped without a word -- the end of the text missing
                                 * on one frame, other parts on the next (a player's
                                 * video). The per-draw constant buffer is
                                 * VP_CB_STRIDE * MAX_DRAWS * 2 bytes (73 MB at 4096);
                                 * 16384 asked for a 264 MB upload allocation. */
/* Room for one more draw record this frame? A record that doesn't fit is counted and
 * reported once per frame ([BUDGET] in render_frame). DRAW_CAP=<n> lowers the limit (tests:
 * to see what running out looks like). */
static u32 s_draw_cap = MAX_DRAWS, s_drop_recs;
#define DRAW_ROOM() (s_d3d.draw_count < s_draw_cap ? 1 : (s_drop_recs++, 0))
/* Per-draw VP constant-buffer slot: vp_c[512] + posscale + posoffset
 * (514 vec4 = 8224 B) rounded up to D3D12's 256-byte CBV alignment.
 * Constants are snapshotted at RECORD time -- wave's passes each set their
 * own texScale/offset uniforms, so one per-frame snapshot ran every pass
 * with the LAST pass's constants. */
#define VP_CB_STRIDE      8960   /* + the raw-vertex block (rsx_vfmt/rsx_vdef/rsx_vraw) */
/* Raw guest vertex bytes per frame (x2 parity), decoded by the VS (VTX_RAW). */
#define VP_RAW_MAX        (64u << 20)
/* b1 per-draw FP slot: rsx_texscale[4] + rsx_alphatest + fp_k[64]
 * = 69 float4 = 1104 B, rounded to D3D12's 256-byte CBV alignment. */
#define VP_FPCB_STRIDE    1280
#define VERTEX_STRIDE       36  /* bytes per host vertex: pos3 + col4 + uv2 */

typedef struct {
    u32 vb_byte_offset; /* offset into vb_mapped where this draw's verts live */
    u32 vertex_count;
    u32 topology;       /* rsx_topology (NOT a D3D value; see topo_to_d3d) */
    int textured;       /* 1 = sample the bound font/atlas texture (dbgfont) */
    int is_vp;          /* 1 = real VP path: vb_byte_offset indexes vp_vb (float4) */
    /* VP path per-draw shader/texture state, captured at draw_arrays time. */
    u32 fp_addr;        /* SET_SHADER_PROGRAM value (guest FP ucode location)   */
    u32 fp_snap;        /* copy of the FP ucode taken when the draw was issued:
                         * half<<31 | (offset+1) into s_fp_arena; 0 = none (read live) */
    u32 fp_len;         /* its size in bytes */
    int fp_exp32;       /* SET_SHADER_CONTROL & 0x4E at draw time: 32-bit exports
                         * (0x40) + depth export (0xE)                          */
    u32 alpha_ctl;      /* alpha test: enable<<16 | (func&0xFF)<<8 | ref */
    u32 aa_ctl;         /* SET_ANTI_ALIASING_CONTROL (0x1D7C): bit0 AA, bit4 alpha-to-coverage */
    u32 surf_fmt;       /* SET_SURFACE_FORMAT at draw time (bits 12-15 antialias mode) */
    u32 begin_epoch;    /* SET_BEGIN_END generation, for batch concatenation */
    u32 stencil;        /* packed stencil state (rsx_stencil_key), PSO key */
    u32 clr_flags;      /* is_clear: CLEAR_SURFACE mask (0x01 Z, 0x02 S, 0xF0 colour) */
    u32 zeta;           /* guest depth surface offset (SET_SURFACE_ZETA_OFFSET) */
    u32 blend_color;    /* SET_BLEND_COLOR (A8R8G8B8) for CONSTANT_* blend factors */
    float clr_depth;    /* is_clear: depth clear value */
    u32 clr_stencil;    /* is_clear: stencil clear value */
    u32 stencil_ref;    /* STENCIL_FUNC_REF, set per draw (OMSetStencilRef) */
    u32 cull;           /* packed face culling: bit0 enable, bit1 cull FRONT
                         * (else BACK), bit2 front face is CCW. RSX culls back
                         * faces on most solid geometry; rendering everything
                         * double-sided lets a shell's interior faces show
                         * through and shade unlit (black). */
    u32 cmask;          /* D3D write mask from SET_COLOR_MASK at draw time
                         * (wave's sim passes write single lanes of the height
                         * maps; ignoring the mask stomped persistent state) */
    /* Per-unit textures (t0-t3): decompiled FPs sample up to 4 units
     * (demosaic's interpolation passes read 3). Captured at draw time. */
    struct {
        u32 off;        /* resolved vm offset (guest upload source), 0 = none */
        u32 raw;        /* raw RSX offset (offscreen-RT matching) */
        u32 w, h, fmt;  /* dims + RSX base format */
        u32 ctrl1;      /* NV4097 TEXTURE_CONTROL1: component remap crossbar */
        u32 mips;       /* SET_TEXTURE_FORMAT bits 16..31: mipmap level count.
                         * Cube faces sit one whole mip pyramid apart, so this
                         * is what sets the face stride. */
        u32 rcs;        /* TEXRACE: source fingerprint when the draw was recorded */
        u32 addr, filt; /* SET_TEXTURE_ADDRESS / SET_TEXTURE_FILTER: the guest's
                         * sampler state (wrap/clamp/mirror, nearest/linear) */
        int cube;       /* SET_TEXTURE_FORMAT bit 2: a cube texture. Sampled
                         * with a 3-component direction, not a 2D uv -- treating
                         * one as 2D is what makes an environment-mapped chrome
                         * surface come out with black patches and banding. */
        int set;
    } tex[D3D_TEX_UNITS];
    int tex_rt[D3D_TEX_UNITS];      /* pre-pass: OffRT index sampled by unit, -1 = none */
    int tex_zeta[D3D_TEX_UNITS];    /* pre-pass: depth surface sampled, s_zeta slot + 1, 0 = none */
    int tex_slot;       /* legacy single-slot path (atlas); -1 = none */
    int vs_idx;         /* VPVSEntry slot for this draw's vertex program (-1 = primary) */
    int vs_pend;        /* its VS is still compiling in the background: skip the draw */
    int blend;          /* guest blend enable at draw time */
    u32 blend_key;      /* packed guest blend state (factors+equation), PSO key */
    /* Render-to-texture: which colour surface this op targets. 0 = a display
     * buffer (the swap-chain backbuffer); else the resolved vm offset of an
     * offscreen surface (demosaic chains its effect passes through local-
     * memory buffers and composites from them). */
    u32 rt_off;
    /* Which per-draw constant slot this record's constants were written to.
     * vp_record_cb writes them keyed by the RECORD index, so any pass that
     * reorders or compacts s_d3d.draws (DRAW_KEEP_TEX, DRAW_LAST_TEX,
     * DRAW_LIMIT) would otherwise make every surviving draw read some other
     * object's MVP -- silently transforming it somewhere else entirely. */
    u32 cb_slot;
    u32 rt_mrt[3];      /* colour targets B,C,D (MRT1/2/3), 0 = none. Deferred
                         * shading G-buffers write 3-4 targets in one pass. */
    u32 rt_w, rt_h;     /* surface clip dims at record time (offscreen RT size) */
    u32 rt_fmt;         /* RSX surface colour format (SET_SURFACE_FORMAT [4:0]) */
    /* Guest viewport rect at draw time (target pixels). Sub-viewport layouts
     * (wave's debug tiles) position quads with this, not with constants --
     * forcing full-target viewports drew every tile window-sized. */
    u32 vp_x, vp_y, vp_w, vp_h;
    u32 sc_x, sc_y, sc_w, sc_h;   /* guest scissor (window coords); w/h 0 = none */
    /* Ordered clear op (offscreen surfaces only; display clears stay the
     * frame-start backbuffer clear). is_clear records also set is_vp so the
     * legacy replay pass skips them. */
    int   is_clear;
    float cc[4];
    /* Ordered RT->RT copy (an NV3089 blit whose source lives only on the GPU,
     * e.g. BoZ's MSAA resolve). Rects are in RT pixels; is_vp is also set. */
    int   is_copy;
    u32   cp_src_off, cp_dst_off;
    u32   cp_sx, cp_sy, cp_dx, cp_dy, cp_w, cp_h;
    u32   fp_hash;                   /* FP code hash, filled at replay (capture manifest) */
    u32   rp_frame;                  /* frame_count when last replayed (capture manifest) */
    u32   disp_off;                  /* rt_off == 0: WHICH display buffer (raw offset) */
    u32   srv_win;                   /* draw index whose SRV window this draw binds */
    /* Indexed triangle draw (vp_ib path): index_count u32 indices from ib_start
     * (per-parity), relative to base vertex vb_byte_offset/256. The block
     * fields say which guest index range the most recently uploaded vertex
     * block holds and where (slot offset from the base), for merging. */
    int   indexed;
    u32   ib_start, index_count;
    u32   blk_lo, blk_hi, blk_rel;
    u32   vr_ea[2], vr_len[2], vr_cs[2];   /* VTXRACE: index / vertex-stream bytes as recorded */
    /* VTX_RAW: the vertices are the guest's own bytes, packed raw_pitch apart
     * from raw_base (per-parity byte offset), slot raw_first first; the VS
     * decodes them. 0 = the CPU-converted float4 slots. */
    int   raw;
    u32   raw_base, raw_pitch, raw_first;
    int   rp_pso;                    /* 1 = own FP pipeline, 0 = fell back to the generic vpso */
    void* ip_pso;                    /* INTERP_FPS: the pipeline the real frame resolved, reused by replays */
    float bb[6];                     /* ANOMCAP: position bounds of a non-indexed draw (min xyz, max xyz) */
    float v6[18];                    /* ANOMCAP: its first six positions */
    int   ip_drawn;                  /* the real frame actually drew this record (replays draw the same set) */
} D3D12DrawRecord;

/* A small non-indexed draw (<= 6 vertices) is a full-screen pass or a sprite: the final picture, the
 * brightness/bloom chain, a fade, the HUD. Skipping one while its shader compiles in the background
 * (SHADER_ASYNC) left the whole screen black for a moment whenever a character's shaders were new
 * (first battle with them, a transformation), and a skipped brightness pass kept it dark for longer.
 * These wait for their shader instead; mesh draws are still skipped. SHADER_WAIT_PASSES=0 = old. */
static int dr_must_wait(const D3D12DrawRecord* dr)
{
    static int on = -1;
    if (on < 0) { const char* e = getenv("SHADER_WAIT_PASSES"); on = !(e && *e == '0'); }
    return on && !dr->indexed && dr->vertex_count <= 6;
}

/* Offscreen render target (render-to-texture). Persistent across frames --
 * pass N's output is sampled by pass N+1 and possibly by later frames. */
typedef struct {
    ID3D12Resource*       res;
    ID3D12Resource*       up;          /* init-upload staging (kept alive) */
    u32                   off, w, h;   /* raw RSX offset + dims (guest pixels) */
    u32                   pw, ph;      /* the resource's real size (render scale at creation) */
    u32                   dxgi;        /* DXGI_FORMAT of the resource */
    D3D12_RESOURCE_STATES st;          /* tracked resource state */
    int                   used;        /* referenced this frame */
    u32                   gcs;         /* fingerprint of its guest bytes when last drawn into */
    u64                   gcs_frame;   /* frame of that fingerprint (0 = none) */
    u64                   last_used;   /* frame it was last targeted or sampled: eviction order */
    u32                   tex_ea;      /* guest address the game SAMPLES this RT from (a texture unit's
                                        * resolved offset), 0 = not seen: where a write-back must go */
} OffRT;
#define ZETA_MAX     16  /* per-surface depth buffers (zeta_dsv) */
#define RT_SCRATCH0  0x40000020u   /* private key: display buffer 0 used as a smaller scratch surface */
#define MAX_OFF_RTS  160 /* was 48: browsing fighters filled it (see off_rt_get). BoZ: scene, bloom chain, depth passes, per-character
                         * generated costume textures (1024^2 each) */
#define RT_SRV_BASE  5   /* SRV heap slots 5..5+MAX_OFF_RTS-1 hold offscreen-RT SRVs */
/* Per-draw SRV windows: each VP draw gets 4 consecutive descriptors (t0-t3)
 * so multi-unit fragment programs see all their textures (demosaic's
 * interpolation passes sample 3 units). */
#define DRAW_SRV_BASE (RT_SRV_BASE + MAX_OFF_RTS)   /* after the RT SRVs */
/* Per-slot texture SRVs get their own range after the draw windows. They used
 * to sit at 1+slot, on top of the RT SRVs (5..20) and the draw windows (32+):
 * an upload mid-frame overwrote another draw's texture or a sampled RT view. */
/* Two banks of draw windows (BOZ_GPU_OVERLAP): the real frame being drawn and its in-between frames use the
 * bank of their parity while the next real frame fills the other one. */
#define DRAW_SRV_BANK (MAX_DRAWS * D3D_TEX_UNITS)
#define TEX_SRV_BASE  (DRAW_SRV_BASE + 2 * DRAW_SRV_BANK)
static int gpu_overlap(void);
static u32 srv_bank(void);
/* The part of each per-draw constant slot after the constants (viewport epilogue + raw-vertex block), kept in
 * ordinary memory too: in-between frames copy it into their own constant region (BOZ_GPU_OVERLAP), and the
 * slot itself is write-combined memory that must not be read back. */
#define CB_TAIL (VP_CB_STRIDE - RSX_MAX_VERTEX_CONSTANTS * 16)
static u8 s_cbtail[2][MAX_DRAWS][CB_TAIL];
static int s_ip_rr;   /* which of the two in-between constant regions the current in-between frame uses */
#define SRV_HEAP_SIZE (TEX_SRV_BASE + VP_TEX_SLOTS)

/* Per-frame VP texture slot: a guest texture uploaded for this frame's VP
 * draws (re-uploaded every frame -- gcm/cube's plasma animates in guest
 * memory). SRV lives at heap index 1+slot. */
typedef struct {
    ID3D12Resource* res;
    ID3D12Resource* up;
    u32 off, w, h, fmt; /* current contents (resource reused when dims match) */
    u32 csum;           /* sparse checksum of the source bytes last uploaded */
    int cube;           /* resource is a 6-face cube, sampled as TextureCube */
    u32 key;            /* the ORIGINAL bound offset -- the cache lookup key.
                         * off is the RESOLVED source after TEX_OFF_BIAS/TEX_REMAP
                         * shift it, so keying on off never matches the raw offset
                         * a later draw arrives with, and every draw re-uploads. */
    int used;           /* referenced this frame */
    u32 nmips;          /* mip levels in the resource (guest chain, 2D only) */
    u64 up_fence;       /* BOZ_GPU_OVERLAP: a fence value signalled after the last copy out of `up` */
} VPTexSlot;
/* Distinct textures uploadable per frame. Four was enough for a UI/atlas-style
 * frame but not for a scene: this title binds ~20 distinct textures per frame,
 * so every draw past the fourth got slot -1 from vp_upload_tex_slot ("out of
 * slots") and drew UNTEXTURED. That reads as a correctly-lit but solid black
 * object, which is indistinguishable from a missing texture upload. */
#define VP_TEX_SLOTS 512   /* BoZ battle binds far more than 96 distinct textures */

/* Decompiled-VS cache: one entry per distinct vertex-program ucode seen at
 * draw time (hashed). Apps switch VPs between draws (gcm/cube: its MVP cube VP
 * vs dbgfont-gcm's text VP); compiling only the first left later draws
 * transformed by the wrong program (text offscreen). */
typedef struct {
    u32 hash;               /* FNV-1a of the ucode */
    ID3DBlob* vs;
    int uses_c03;
    u32 cuse[16];           /* constant registers the program reads by number (bit per register) */
    int cidx;               /* lowest base of an indexed read (bone palette), -1 = none */
} VPVSEntry;
/* Which constant registers a decompiled vertex program reads. The 512-register block a draw
 * carries is global state: registers its program doesn't read hold whatever another object
 * left there, so they say nothing about this draw (frame interpolation compares them). */
static void vp_const_use(const char* hlsl, u32* cuse, int* cidx)
{
    memset(cuse, 0, 16 * sizeof(u32)); *cidx = -1;
    for (const char* p = strstr(hlsl, "vp_c["); p; p = strstr(p + 5, "vp_c[")) {
        const char* q = p + 5;
        const int indexed = (*q == '(');
        if (indexed) q++;
        if (*q < '0' || *q > '9') continue;
        unsigned v = 0; int nd = 0;
        while (*q >= '0' && *q <= '9' && nd < 6) { v = v * 10 + (unsigned)(*q - '0'); q++; nd++; }
        if (v >= 512) continue;   /* the declaration */
        if (indexed) { if (*cidx < 0 || (int)v < *cidx) *cidx = (int)v; }
        else cuse[v >> 5] |= 1u << (v & 31);
    }
}
#define VP_VS_CACHE 1024 /* BoZ battle: >128 VPs thrashed. wave uses 5+ distinct VPs; at 4 the cache
                         * thrashed every frame and eviction shifted slots
                         * under recorded vs_idx values -- the display mesh
                         * drew with the WRONG vertex program (sub-rect +
                         * edge slivers instead of fullscreen). A fight in
                         * SoulCalibur II HD uses more than 16. */

/* Compiled guest-FP pipeline cache: decompiled VS (by cache slot) + decompiled
 * PS (fragment ucode at fp_addr). */
typedef struct {
    u32 fp_addr;
    int vs_idx;             /* VPVSEntry slot this PSO's VS came from */
    u32 vs_hash;            /* validates the slot hasn't been evicted */
    u32 gen;
    u32 blend;              /* packed guest blend key (enable+factors+eq, PSO key) */
    int nrt;                /* bound colour target count (PSO key)       */
    u32 rtfmt;              /* DXGI format of the colour targets (PSO key) */
    int exp32;              /* 32-bit-exports control bit (PSO key)       */
    u32 ucode_hash;         /* FNV-1a of the FP ucode: apps re-patch inline
                             * constants per frame (wave's stamp position/
                             * amplitude) -- address-only keying served the
                             * stale compile forever. */
    u32 cmask;              /* colour write mask (PSO key) */
    u32 cull;               /* packed face culling (PSO key) */
    u32 stencil;            /* packed stencil state (PSO key) */
    u32 cube_mask;          /* which units are cube textures (PSO key): the HLSL
                             * declares those samplers as TextureCube, so a cube
                             * and a 2D variant of the same program are different
                             * pipelines and must not share a cache entry. */
    ID3D12PipelineState* pso;
} VPFPEntry;
/* Guest-FP PSO cache. 16 entries thrashed badly: this title needs far more
 * distinct (fp, vs, blend, rt, cmask, ucode-hash) combinations than that in a
 * single frame, so the FIFO evicted entries that were needed again immediately
 * and ~17 shaders were recompiled EVERY frame -- about half the frame's CPU
 * time. Entries are small (a PSO pointer plus key fields). */
#define VP_FP_CACHE 4096   /* BoZ battle: 256 thrashed (3.6k recompiles) */

/* ---------------------------------------------------------------------------
 * Internal state
 * -----------------------------------------------------------------------*/

typedef struct {
    /* Window */
    HWND hwnd;
    u32  width;
    u32  height;
    int  window_closed;

    /* D3D12 core */
    ID3D12Device*              device;
    ID3D12CommandQueue*        cmd_queue;
    IDXGISwapChain3*           swap_chain;
    ID3D12DescriptorHeap*      rtv_heap;
    u32                        rtv_descriptor_size;
    ID3D12Resource*            render_targets[FRAME_COUNT];
    ID3D12CommandAllocator*    cmd_allocators[FRAME_COUNT];
    ID3D12GraphicsCommandList* cmd_list;

    /* Synchronization */
    ID3D12Fence* fence;
    HANDLE       fence_event;
    u64          fence_values[FRAME_COUNT];
    u32          frame_index;

    /* Pipeline */
    ID3D12RootSignature*  root_signature;
    ID3D12PipelineState*  pipeline_state;         /* triangle class — default */
    ID3D12PipelineState*  pipeline_state_lines;   /* line class */
    ID3D12PipelineState*  pipeline_state_points;  /* point class */

    /* Depth/stencil */
    ID3D12DescriptorHeap* dsv_heap;
    ID3D12Resource*       depth_buffer;

    /* Dynamic vertex buffer (upload heap) */
    ID3D12Resource*       vertex_buffer;
    D3D12_VERTEX_BUFFER_VIEW vb_view;
    void*                 vb_mapped;      /* persistently mapped */
    u32                   vb_offset;      /* current write position */

    int                   pipeline_ready; /* 1 if root sig + PSO created */

    /* Debug: copy the presented backbuffer to disk as BMP for the first N
     * frames (enabled by env CELLMARK_DUMP). Lets us verify what actually
     * rendered without racing the window/process lifetime. */
    ID3D12Resource*       readback_buf;
    u32                   readback_pitch;
    int                   dump_frames_left;
    int                   dump_skip_left;   /* CELLMARK_DUMP_SKIP: presents to ignore first */

    /* Textured pipeline (dbgfont / 2D atlas quads). The font atlas is an 8-bit
     * coverage texture uploaded as R8_UNORM and sampled in the pixel shader. */
    ID3D12PipelineState*  pipeline_state_tex;   /* triangle + texture + blend */
    ID3D12DescriptorHeap* srv_heap;             /* shader-visible, 1 SRV slot  */
    ID3D12DescriptorHeap* samp_heap;            /* shader-visible sampler tables (VP pass) */
    u32                   samp_inc;
    ID3D12Resource*       tex_resource;         /* current atlas texture       */
    ID3D12Resource*       tex_upload;           /* staging buffer for uploads  */
    u32                   tex_w, tex_h;         /* dims of tex_resource         */
    int                   tex_ready;            /* 1 once an atlas is uploaded  */
    u32                   tex_src_offset;       /* guest RSX offset of atlas    */
    int                   tex_bound;            /* a texture is bound for draws */
    int                   tex_dirty;            /* re-upload needed this frame  */

    /* Real RSX vertex-program path: the captured VP is decompiled to HLSL and
     * used as the vertex shader, fed the raw float4 attrib0 + the vp_c[]
     * constant bank. This produces exact position + texcoord (vs. the frac
     * approximation). Used for the 2D/dbgfont quad draws. */
    ID3D12RootSignature*  vp_root_sig;          /* CBV(b0) + SRV table + sampler */
    ID3D12PipelineState*  pipeline_state_vp;    /* decompiled VS + atlas PS      */
    ID3D12PipelineState*  pipeline_state_vp_color; /* decompiled VS + colour PS (untextured 3D) */
    ID3D12Resource*       vp_vb;                /* raw float4 attrib0, per-frame */
    void*                 vp_vb_mapped;
    u32                   vp_vb_offset;
    ID3D12Resource*       vp_ib;                /* u32 indices, x2 parity        */
    void*                 vp_ib_mapped;
    u32                   vp_ib_offset;         /* in indices                    */
    ID3D12Resource*       vp_raw;               /* raw guest vertex bytes, x2 parity (VTX_RAW) */
    void*                 vp_raw_mapped;
    u32                   vp_raw_off;           /* bytes used this frame         */
    ID3D12Resource*       vp_cb;                /* per-draw VP constant slots    */
    void*                 vp_cb_mapped;
    ID3D12Resource*       vp_fpcb;              /* per-draw FP texscale (b1)     */
    void*                 vp_fpcb_mapped;
    int                   vp_ready;             /* VS+PSO compiled ok            */
    u32                   vp_compiled_bytes;    /* ucode size when last compiled */
    ID3DBlob*             vp_vs_blob;           /* kept for guest-FP PSO builds  */
    u32                   vp_gen;               /* bumped per VP recompile       */
    int                   vp_uses_c03;          /* VS references vp_c[0..3]      */
    VPTexSlot             vp_tex[VP_TEX_SLOTS]; /* per-frame VP texture slots    */
    VPVSEntry             vp_vs[VP_VS_CACHE];   /* per-draw decompiled VS cache  */
    int                   vp_vs_n;
    VPFPEntry             vp_fp[VP_FP_CACHE];   /* guest-FP PSO cache            */
    int                   vp_fp_n;
    u32                   srv_inc;              /* CBV_SRV_UAV descriptor size   */
    /* VP path: latest texture bound per unit (t0-t3). */
    struct { u32 off, raw, w, h, fmt, ctrl1, mips; int cube; int set; } cur_texs[D3D_TEX_UNITS];

    /* Render-to-texture: offscreen RT pool + their RTV heap. */
    OffRT                 off_rt[MAX_OFF_RTS];
    /* DRAW_ARRAYS batch merging (see d3d12_draw_arrays): the vertex index one
     * past the last batch, and whether the current BEGIN/END may still be
     * extended. */
    u32                   merge_first_end;
    int                   merge_prev_draw;
    ID3D12DescriptorHeap* rt_rtv_heap;          /* MAX_OFF_RTS RTVs (CPU only)   */

    /* Frame-parity double buffering for the per-draw upload streams (vp_vb
     * vertices, vp_cb constants, vp_fpcb texscales): records for frame N+1
     * are written while frame N's GPU work may still be reading -- writes go
     * to the other half. Toggled at the end of render_frame. */
    int                   vp_parity;

    /* Per-frame draw recording */
    int                   frame_recording; /* 1 if cmd list is open for recording */
    u32                   draw_count;      /* draws this frame */
    D3D12DrawRecord       draws[MAX_DRAWS];

    /* Pointer to current RSX state (set before draw calls) */
    const rsx_state*      current_rsx_state;

    /* Current frame state */
    float clear_color[4];  /* RGBA float */

    /* Stats */
    u64 frame_count;
    u64 last_fps_time;
    u32 fps;

    int initialized;
} D3D12State;

static D3D12State s_d3d;

/* Quality settings from the F9 menu (rsx_d3d12_display.inc). Texture filtering:
 * 1 = the game's own filters, 2-16 = anisotropic for mipmapped textures. */
static volatile int s_q_aniso = 1;
/* Render resolution scale x100 (100 = the game's own 1280x720), fixed at start. */
static int s_rs100 = 100;
/* Guest pixels -> GPU pixels. Every size and rect edge goes through this one
 * rounding, so at 1.5x neighbouring rects still meet exactly. Sizes stored in
 * OffRT / ZetaSlot / draw records stay in guest pixels. */
static u32 SC(u32 x) { return s_rs100 == 100 ? x : (u32)(((u64)x * (u32)s_rs100 + 50) / 100); }
#define S_PW SC(s_d3d.width)
#define S_PH SC(s_d3d.height)
char g_rsx_title_base[128] = "ps3recomp";
static u32 s_dbg_last_draws = 0;
static u64 s_req_verts = 0, s_req_draws = 0, s_drop_draws = 0;
static u64 s_pend_draws = 0;   /* draws skipped this frame because their shader was still compiling */
/* Meshes whose draw was skipped (shader still compiling), this frame and last. A character is drawn twice
 * from the same mesh: the body and a black outline shell. With only the body skipped, the shell drew alone
 * and the character showed as a black figure over the menu or battle for as long as the compile took.
 * Other draws of a listed mesh are skipped too; last frame's list covers a shell drawn before its body. */
enum { PEND_MESH_N = 64 };
static u32 s_pend_mesh[2][PEND_MESH_N]; static int s_pend_mesh_n[2]; static int s_pend_mesh_cur;
static u32 pend_mesh_key(const D3D12DrawRecord* dr)
{
    if (!dr->indexed || dr->index_count < 96) return 0;   /* not a model mesh */
    u32 k = dr->index_count * 2654435761u ^ dr->vertex_count * 40503u;
    return k ? k : 1u;
}
static int pend_mesh_has(u32 k)
{
    for (int f = 0; f < 2; f++) for (int i = 0; i < s_pend_mesh_n[f]; i++) if (s_pend_mesh[f][i] == k) return 1;
    return 0;
}
static void pend_mesh_add(const D3D12DrawRecord* dr)
{
    u32 k = pend_mesh_key(dr); int c = s_pend_mesh_cur;
    if (!k) return;
    for (int i = 0; i < s_pend_mesh_n[c]; i++) if (s_pend_mesh[c][i] == k) return;   /* this frame's list only */
    if (s_pend_mesh_n[c] < PEND_MESH_N) s_pend_mesh[c][s_pend_mesh_n[c]++] = k;
}
/* Raw bind offset of the duck's texture, identified by CONTENT (duck.tga is
 * overwhelmingly yellow, avg 243,191,23). VRAM offsets move between runs, so a
 * hard-coded offset in a filter silently matches nothing and the run looks like
 * "renders nothing" -- which cost real time. DRAW_KEEP_TEX=duck resolves here. */
/* Copy of the last completed frame, bound wherever a draw samples a
 * DISPLAY-SIZED texture. On RSX this title renders its reflection into a corner
 * of the render surface and then samples that surface as a texture; our backend
 * renders into a D3D backbuffer, so the guest memory behind that sampler is
 * never written and it reads empty -- which is why the water had no reflection.
 * Feeding it the previous frame costs one frame of latency, which for a water
 * reflection is not visible. */
static ID3D12Resource* s_screen_copy = NULL;
/* Sub-viewport render-to-texture. This title renders its reflection/refraction
 * pre-pass into a REGION of the same surface (vp 0,208 512x512 and 0,208
 * 1024x512, cmask=F) and then samples a texture of exactly that size. On
 * hardware the pass lands in the buffer that texture points at; our backend
 * renders into D3D resources, so that guest buffer is never written and every
 * fluid sampler reads zero. Capture each region into a matching resource and
 * bind it for samplers whose guest source is empty and whose size matches.
 *
 * SUBVP_RTT=1 to enable. OFF by default because it cannot be validated on this
 * title yet: the fluid draws that would consume these captures never rasterize
 * (see below), so binding them changes nothing observable. The capture and
 * binding themselves are confirmed working -- SUBVP_DBG shows the 512x512 and
 * 256x256 regions captured and handed to fp 0x5DB81/0x5EA81/0x5EF81/0x5E381. */
#define SUBVP_SLOTS 4
static struct { ID3D12Resource* res; u32 x, y, w, h; } s_subvp[SUBVP_SLOTS];
static int s_subvp_n = 0;

static void subvp_note(u32 x, u32 y, u32 w, u32 h)
{
    if (!w || !h || w > s_d3d.width || h > s_d3d.height) return;
    if (w == s_d3d.width && h == s_d3d.height) return;      /* full-screen pass */
    for (int i = 0; i < s_subvp_n; i++)
        if (s_subvp[i].w == w && s_subvp[i].h == h) { s_subvp[i].x = x; s_subvp[i].y = y; return; }
    if (s_subvp_n >= SUBVP_SLOTS) return;
    s_subvp[s_subvp_n].x = x; s_subvp[s_subvp_n].y = y;
    s_subvp[s_subvp_n].w = w; s_subvp[s_subvp_n].h = h;
    s_subvp[s_subvp_n].res = NULL;
    s_subvp_n++;
}

/* Copy each noted region out of the backbuffer. Called at the same moment as
 * screen_copy_capture -- after the reduced-viewport passes and before the
 * full-screen scene overwrites them. */
static void subvp_capture(u32 fi)
{
    static int en = -1;
    if (en < 0) { const char* e = getenv("SUBVP_RTT"); en = e ? atoi(e) : 0; }
    if (!en || !s_d3d.device || !s_subvp_n) return;
    for (int i = 0; i < s_subvp_n; i++) {
        if (!s_subvp[i].res) {
            D3D12_HEAP_PROPERTIES hp = {0}; hp.Type = D3D12_HEAP_TYPE_DEFAULT;
            D3D12_RESOURCE_DESC td = {0};
            td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
            td.Width = SC(s_subvp[i].w); td.Height = SC(s_subvp[i].h);
            td.DepthOrArraySize = 1; td.MipLevels = 1;
            td.Format = DXGI_FORMAT_R8G8B8A8_UNORM; td.SampleDesc.Count = 1;
            td.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
            if (FAILED(s_d3d.device->lpVtbl->CreateCommittedResource(
                    s_d3d.device, &hp, D3D12_HEAP_FLAG_NONE, &td,
                    D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, NULL,
                    &IID_ID3D12Resource, (void**)&s_subvp[i].res)))
                { s_subvp[i].res = NULL; continue; }
        }
        D3D12_RESOURCE_BARRIER bb[2] = {0};
        bb[0].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        bb[0].Transition.pResource   = s_d3d.render_targets[fi];
        bb[0].Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
        bb[0].Transition.StateAfter  = D3D12_RESOURCE_STATE_COPY_SOURCE;
        bb[0].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        bb[1] = bb[0];
        bb[1].Transition.pResource   = s_subvp[i].res;
        bb[1].Transition.StateBefore = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        bb[1].Transition.StateAfter  = D3D12_RESOURCE_STATE_COPY_DEST;
        s_d3d.cmd_list->lpVtbl->ResourceBarrier(s_d3d.cmd_list, 2, bb);

        D3D12_TEXTURE_COPY_LOCATION dstl = {0}, srcl = {0};
        dstl.pResource = s_subvp[i].res;
        dstl.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; dstl.SubresourceIndex = 0;
        srcl.pResource = s_d3d.render_targets[fi];
        srcl.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; srcl.SubresourceIndex = 0;
        D3D12_BOX box; box.left = SC(s_subvp[i].x); box.top = SC(s_subvp[i].y);
        box.front = 0; box.right = box.left + SC(s_subvp[i].w);
        box.bottom = box.top + SC(s_subvp[i].h); box.back = 1;
        if (box.right > S_PW)  box.right  = S_PW;
        if (box.bottom > S_PH) box.bottom = S_PH;
        s_d3d.cmd_list->lpVtbl->CopyTextureRegion(s_d3d.cmd_list, &dstl, 0, 0, 0, &srcl, &box);

        bb[0].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
        bb[0].Transition.StateAfter  = D3D12_RESOURCE_STATE_RENDER_TARGET;
        bb[1].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
        bb[1].Transition.StateAfter  = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        s_d3d.cmd_list->lpVtbl->ResourceBarrier(s_d3d.cmd_list, 2, bb);
        { static int _n = 0; if (getenv("SUBVP_DBG") && _n++ < 8)
            fprintf(stderr, "[SUBVP] captured %ux%u from (%u,%u)%c",
                    s_subvp[i].w, s_subvp[i].h, s_subvp[i].x, s_subvp[i].y, 10); }
    }
}
static void screen_copy_capture(u32 fi);   /* fwd */
static int  s_sc_dump_pending = 0;
static u32 s_duck_raw = 0;   /* as BOUND (what draw records carry) */
static u32 s_duck_off = 0;   /* as RESOLVED (what the uploader sees)   */
/* PERF=1: where a frame's CPU time actually goes. Guessing at this is how you
 * spend an afternoon optimising the wrong loop. */
static double s_perf_tex = 0.0, s_perf_frame = 0.0, s_perf_vtx = 0.0, s_perf_rf = 0.0;
static double s_perf_gpu = 0.0, s_perf_pre = 0.0, s_perf_srv = 0.0, s_perf_pso = 0.0;
static int s_perf_pso_calls = 0, s_perf_pso_miss = 0, s_perf_pso_hashbytes = 0;
static double s_perf_cc = 0.0, s_perf_cg = 0.0;   /* PSO miss split: shader compile vs pipeline create */
static u64    s_perf_nverts = 0;
static u64    s_perf_texbytes = 0;
static int    s_perf_ntex = 0;
static double perf_now(void)
{
    LARGE_INTEGER f, c;
    QueryPerformanceFrequency(&f); QueryPerformanceCounter(&c);
    return (double)c.QuadPart / (double)f.QuadPart;
}
static int perf_on(void)
{
    static int v = -1;
    if (v < 0) { const char* e = getenv("PERF"); v = e ? atoi(e) : 0; }
    return v;
}
/* DBG_LOCK: running clip-space centroid of the tracked mesh (RSX_DBG_VTX's
 * texture), so the debug camera can follow it. The ducks are driven by the
 * physics sim and drift every frame, so a fixed DBG_CENTER loses them as soon
 * as the magnification is high enough to make one recognisable. */
static float s_lock_x = 0.0f, s_lock_y = 0.0f;
static int   s_lock_valid = 0;
/* Accumulated over one frame, published at the frame boundary. Averaging as the
 * frame is recorded makes the aim wander while it is being used, which at high
 * magnification walks the target off-screen entirely. */
static double s_lock_sx = 0.0, s_lock_sy = 0.0;
static u32    s_lock_n  = 0;

/* ---------------------------------------------------------------------------
 * Win32 window
 * -----------------------------------------------------------------------*/

/* F9 display settings menu and output pass: rsx_d3d12_display.inc */
static int  dm_wndproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
static int  dm_init_d3d(u32 width, u32 height);
static void dm_output_pass(u32 fi);
static void dm_release(void);
static void off_rt_rescale_all(void);   /* render-scale switch: rebuild every offscreen RT now */
/* Set by a title that takes typed text (BoZ's Options nickname): it sees every
 * window message first and returns 1 for the ones it used. */
int (*ps3_text_input_hook)(unsigned msg, uintptr_t wp, intptr_t lp);
static HWND s_hidden_console;
static void console_show_again(void) { if (s_hidden_console) ShowWindow(s_hidden_console, SW_SHOW); }
static LRESULT CALLBACK d3d12_wndproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    if (ps3_text_input_hook && ps3_text_input_hook(msg, (uintptr_t)wp, (intptr_t)lp)) return 0;
    if (dm_wndproc(hwnd, msg, wp, lp)) return msg == WM_SETCURSOR ? TRUE : 0;
    switch (msg) {
    case WM_CLOSE:
        s_d3d.window_closed = 1;
        DestroyWindow(hwnd);
        return 0;
    case WM_DESTROY:
        console_show_again();
        PostQuitMessage(0);
        return 0;
    case WM_KEYDOWN:
        /* Esc used to close the game here. It is the natural "back" key, so players lost their
         * session by pressing it in a match; the window's close button and Alt+F4 still close.
         * PS3_ESC_QUITS=1 brings the old behaviour back (tests). */
        if (wp == VK_ESCAPE) {
            static int q = -1;
            if (q < 0) q = getenv("PS3_ESC_QUITS") ? 1 : 0;
            if (q) { s_d3d.window_closed = 1; DestroyWindow(hwnd); }
        }
        return 0;
    }
    return DefWindowProcA(hwnd, msg, wp, lp);
}

static HWND create_window(u32 width, u32 height, const char* title)
{
    WNDCLASSEXA wc = {0};
    wc.cbSize = sizeof(wc);
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = d3d12_wndproc;
    wc.hInstance = GetModuleHandle(NULL);
    wc.hCursor = LoadCursor(NULL, IDC_ARROW);
    wc.lpszClassName = "ps3recomp_d3d12";
    RegisterClassExA(&wc);

    RECT wr = {0, 0, (LONG)width, (LONG)height};
    AdjustWindowRect(&wr, WS_OVERLAPPEDWINDOW, FALSE);

    /* Keep the display awake (see rsx_null_backend.c). */
    SetThreadExecutionState(ES_CONTINUOUS | ES_DISPLAY_REQUIRED | ES_SYSTEM_REQUIRED);
    /* PS3_WINDOW_OFFSCREEN=1 (automated test runs): a real, visible window --
     * so the swapchain presents and renders at full rate -- parked far off any
     * monitor, never activated and kept out of the taskbar, so a test does not
     * pop up over the user's work or steal focus. */
    const int offscreen = getenv("PS3_WINDOW_OFFSCREEN") != NULL;
    HWND gw = offscreen ? CreateWindowExA(
            WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, "ps3recomp_d3d12",
            title ? title : "ps3recomp (D3D12)",
            WS_POPUP | WS_VISIBLE,
            -32000, -32000, (int)width, (int)height,
            NULL, NULL, GetModuleHandle(NULL), NULL)
        : CreateWindowExA(
        0, "ps3recomp_d3d12",
        title ? title : "ps3recomp (D3D12)",
        WS_OVERLAPPEDWINDOW | WS_VISIBLE,
        CW_USEDEFAULT, CW_USEDEFAULT,
        wr.right - wr.left, wr.bottom - wr.top,
        NULL, NULL, GetModuleHandle(NULL), NULL);
    /* PS3_HIDE_CONSOLE=1 (set by the Play .bat files): the launcher's command window has nothing
     * to show once the game window is up (output goes to play.log / play.err), so hide it; it is
     * shown again when the game exits, in case it was the player's own terminal. */
    if (gw && getenv("PS3_HIDE_CONSOLE")) {
        s_hidden_console = GetConsoleWindow();
        if (s_hidden_console && IsWindowVisible(s_hidden_console)) {
            ShowWindow(s_hidden_console, SW_HIDE);
            atexit(console_show_again);
            if (!offscreen) SetForegroundWindow(gw);
        } else s_hidden_console = NULL;
    }
    return gw;
}

/* ---------------------------------------------------------------------------
 * D3D12 initialization
 * -----------------------------------------------------------------------*/

static int init_d3d12(u32 width, u32 height)
{
    HRESULT hr;

    /* Enable debug layer in debug builds */
    /* Debug layer: on in debug builds, or in any build when D3D12_DBG is set
     * (so a Release run can capture exact PSO/validation errors). */
    if (
#ifdef NDEBUG
        getenv("D3D12_DBG")
#else
        1
#endif
    ) {
        ID3D12Debug* debug_controller = NULL;
        hr = D3D12GetDebugInterface(&IID_ID3D12Debug, (void**)&debug_controller);
        if (SUCCEEDED(hr) && debug_controller) {
            debug_controller->lpVtbl->EnableDebugLayer(debug_controller);
            debug_controller->lpVtbl->Release(debug_controller);
            printf("[D3D12] Debug layer enabled\n");
        } else {
            printf("[D3D12] Debug layer requested but unavailable (0x%08lX) -- "
                   "install 'Graphics Tools' optional feature\n", hr);
        }
    }

    /* Create DXGI factory */
    IDXGIFactory4* factory = NULL;
    hr = CreateDXGIFactory1(&IID_IDXGIFactory4, (void**)&factory);
    if (FAILED(hr)) {
        printf("[D3D12] ERROR: CreateDXGIFactory1 failed (0x%08lX)\n", hr);
        return -1;
    }

    /* Create D3D12 device. On a dual-GPU laptop a NULL adapter usually lands on
     * the integrated GPU; explicitly pick the high-performance (discrete)
     * adapter via IDXGIFactory6. Set CELLMARK_IGPU to force the low-power one
     * (for A/B testing a suspected iGPU-driver stall). */
    {
        IDXGIFactory6* factory6 = NULL;
        if (SUCCEEDED(factory->lpVtbl->QueryInterface(
                factory, &IID_IDXGIFactory6, (void**)&factory6))) {
            DXGI_GPU_PREFERENCE pref = getenv("CELLMARK_IGPU")
                ? DXGI_GPU_PREFERENCE_MINIMUM_POWER
                : DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE;
            IDXGIAdapter1* adapter = NULL;
            for (UINT ai = 0; factory6->lpVtbl->EnumAdapterByGpuPreference(
                     factory6, ai, pref, &IID_IDXGIAdapter1, (void**)&adapter)
                     != DXGI_ERROR_NOT_FOUND; ai++) {
                DXGI_ADAPTER_DESC1 ad;
                adapter->lpVtbl->GetDesc1(adapter, &ad);
                if (!(ad.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) &&
                    SUCCEEDED(D3D12CreateDevice((IUnknown*)adapter,
                        D3D_FEATURE_LEVEL_11_0, &IID_ID3D12Device,
                        (void**)&s_d3d.device))) {
                    printf("[D3D12] adapter: %ls (VRAM %llu MB)\n", ad.Description,
                           (unsigned long long)(ad.DedicatedVideoMemory >> 20));
                    adapter->lpVtbl->Release(adapter);
                    break;
                }
                adapter->lpVtbl->Release(adapter);
                adapter = NULL;
            }
            factory6->lpVtbl->Release(factory6);
        }
    }
    if (!s_d3d.device) {
        hr = D3D12CreateDevice(NULL, D3D_FEATURE_LEVEL_11_0,
                               &IID_ID3D12Device, (void**)&s_d3d.device);
        if (FAILED(hr)) {
            printf("[D3D12] ERROR: D3D12CreateDevice failed (0x%08lX)\n", hr);
            factory->lpVtbl->Release(factory);
            return -1;
        }
        printf("[D3D12] Device created on default adapter (feature level 11.0)\n");
    }

    /* Create command queue */
    D3D12_COMMAND_QUEUE_DESC queue_desc = {0};
    queue_desc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    hr = s_d3d.device->lpVtbl->CreateCommandQueue(
        s_d3d.device, &queue_desc, &IID_ID3D12CommandQueue, (void**)&s_d3d.cmd_queue);
    if (FAILED(hr)) {
        printf("[D3D12] ERROR: CreateCommandQueue failed\n");
        factory->lpVtbl->Release(factory);
        return -1;
    }

    /* Create swap chain */
    DXGI_SWAP_CHAIN_DESC1 sc_desc = {0};
    sc_desc.Width = width;
    sc_desc.Height = height;
    sc_desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sc_desc.SampleDesc.Count = 1;
    sc_desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sc_desc.BufferCount = FRAME_COUNT;
    sc_desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;

    IDXGISwapChain1* swap_chain1 = NULL;
    hr = factory->lpVtbl->CreateSwapChainForHwnd(
        factory, (IUnknown*)s_d3d.cmd_queue,
        s_d3d.hwnd, &sc_desc, NULL, NULL, &swap_chain1);
    if (FAILED(hr)) {
        printf("[D3D12] ERROR: CreateSwapChainForHwnd failed (0x%08lX)\n", hr);
        factory->lpVtbl->Release(factory);
        return -1;
    }

    /* Disable Alt+Enter fullscreen toggle */
    factory->lpVtbl->MakeWindowAssociation(factory, s_d3d.hwnd, DXGI_MWA_NO_ALT_ENTER);
    factory->lpVtbl->Release(factory);

    /* Query SwapChain3 interface */
    hr = swap_chain1->lpVtbl->QueryInterface(
        swap_chain1, &IID_IDXGISwapChain3, (void**)&s_d3d.swap_chain);
    swap_chain1->lpVtbl->Release(swap_chain1);
    if (FAILED(hr)) {
        printf("[D3D12] ERROR: QueryInterface for SwapChain3 failed\n");
        return -1;
    }

    s_d3d.frame_index = s_d3d.swap_chain->lpVtbl->GetCurrentBackBufferIndex(s_d3d.swap_chain);

    /* Create RTV descriptor heap */
    D3D12_DESCRIPTOR_HEAP_DESC rtv_heap_desc = {0};
    rtv_heap_desc.NumDescriptors = FRAME_COUNT;
    rtv_heap_desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    hr = s_d3d.device->lpVtbl->CreateDescriptorHeap(
        s_d3d.device, &rtv_heap_desc, &IID_ID3D12DescriptorHeap, (void**)&s_d3d.rtv_heap);
    if (FAILED(hr)) return -1;

    s_d3d.rtv_descriptor_size = s_d3d.device->lpVtbl->GetDescriptorHandleIncrementSize(
        s_d3d.device, D3D12_DESCRIPTOR_HEAP_TYPE_RTV);

    /* Create RTVs for each frame */
    D3D12_CPU_DESCRIPTOR_HANDLE rtv_handle;
    s_d3d.rtv_heap->lpVtbl->GetCPUDescriptorHandleForHeapStart(s_d3d.rtv_heap, &rtv_handle);

    /* The game draws into its own display-size images; the output pass
     * (rsx_d3d12_display.inc) scales them into the swap chain. */
    if (dm_init_d3d(width, height) != 0) { printf("[D3D12] ERROR: display output setup failed%c", 10); return -1; }
    for (u32 i = 0; i < FRAME_COUNT; i++) {

        s_d3d.device->lpVtbl->CreateRenderTargetView(
            s_d3d.device, s_d3d.render_targets[i], NULL, rtv_handle);
        rtv_handle.ptr += s_d3d.rtv_descriptor_size;
    }

    /* ---------------------------------------------------------------
     * Depth/stencil buffer
     * 24-bit depth + 8-bit stencil (DXGI_FORMAT_D24_UNORM_S8_UINT).
     * One shared depth texture across both frames — RSX games on PS3
     * typically use a single zeta surface.
     * ---------------------------------------------------------------*/
    {
        D3D12_DESCRIPTOR_HEAP_DESC dsv_heap_desc = {0};
        dsv_heap_desc.NumDescriptors = 1 + 2 * ZETA_MAX;   /* shared + per-zeta rw + ro */
        dsv_heap_desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_DSV;
        hr = s_d3d.device->lpVtbl->CreateDescriptorHeap(
            s_d3d.device, &dsv_heap_desc, &IID_ID3D12DescriptorHeap,
            (void**)&s_d3d.dsv_heap);
        if (FAILED(hr)) {
            printf("[D3D12] DSV heap creation failed\n");
            return -1;
        }

        D3D12_HEAP_PROPERTIES heap_props = {0};
        heap_props.Type = D3D12_HEAP_TYPE_DEFAULT;

        D3D12_RESOURCE_DESC depth_desc = {0};
        depth_desc.Dimension          = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        /* Sized to cover the LARGEST render target, not just the window:
         * D3D12 clips rasterization to the smallest bound attachment, and
         * this DSV is shared by every pass -- with a window-sized depth
         * buffer, draws into larger offscreen RTs (wave's 1920x1080 input
         * image) were silently cropped to the window rect. */
        depth_desc.Width              = SC(2048);   /* render scale: as big as the biggest scaled RT */
        depth_desc.Height             = SC(2048);
        depth_desc.DepthOrArraySize   = 1;
        depth_desc.MipLevels          = 1;
        depth_desc.Format             = DXGI_FORMAT_D24_UNORM_S8_UINT;
        depth_desc.SampleDesc.Count   = 1;
        depth_desc.Layout             = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        depth_desc.Flags              = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;

        D3D12_CLEAR_VALUE depth_clear = {0};
        depth_clear.Format                       = DXGI_FORMAT_D24_UNORM_S8_UINT;
        depth_clear.DepthStencil.Depth           = 1.0f;
        depth_clear.DepthStencil.Stencil         = 0;

        hr = s_d3d.device->lpVtbl->CreateCommittedResource(
            s_d3d.device, &heap_props, D3D12_HEAP_FLAG_NONE,
            &depth_desc, D3D12_RESOURCE_STATE_DEPTH_WRITE, &depth_clear,
            &IID_ID3D12Resource, (void**)&s_d3d.depth_buffer);
        if (FAILED(hr)) {
            printf("[D3D12] Depth buffer creation failed (0x%08lX)\n", hr);
            return -1;
        }

        D3D12_DEPTH_STENCIL_VIEW_DESC dsv_desc = {0};
        dsv_desc.Format         = DXGI_FORMAT_D24_UNORM_S8_UINT;
        dsv_desc.ViewDimension  = D3D12_DSV_DIMENSION_TEXTURE2D;

        D3D12_CPU_DESCRIPTOR_HANDLE dsv_handle;
        s_d3d.dsv_heap->lpVtbl->GetCPUDescriptorHandleForHeapStart(s_d3d.dsv_heap, &dsv_handle);
        s_d3d.device->lpVtbl->CreateDepthStencilView(
            s_d3d.device, s_d3d.depth_buffer, &dsv_desc, dsv_handle);

        printf("[D3D12] Depth buffer created (%ux%u D24S8)\n", width, height);
    }

    /* Create command allocators and command list */
    for (u32 i = 0; i < FRAME_COUNT; i++) {
        hr = s_d3d.device->lpVtbl->CreateCommandAllocator(
            s_d3d.device, D3D12_COMMAND_LIST_TYPE_DIRECT,
            &IID_ID3D12CommandAllocator, (void**)&s_d3d.cmd_allocators[i]);
        if (FAILED(hr)) return -1;
    }

    hr = s_d3d.device->lpVtbl->CreateCommandList(
        s_d3d.device, 0, D3D12_COMMAND_LIST_TYPE_DIRECT,
        s_d3d.cmd_allocators[0], NULL,
        &IID_ID3D12GraphicsCommandList, (void**)&s_d3d.cmd_list);
    if (FAILED(hr)) return -1;

    /* Close the command list (it starts in recording state) */
    s_d3d.cmd_list->lpVtbl->Close(s_d3d.cmd_list);

    /* Create fence */
    hr = s_d3d.device->lpVtbl->CreateFence(
        s_d3d.device, 0, D3D12_FENCE_FLAG_NONE,
        &IID_ID3D12Fence, (void**)&s_d3d.fence);
    if (FAILED(hr)) return -1;

    s_d3d.fence_event = CreateEvent(NULL, FALSE, FALSE, NULL);
    memset(s_d3d.fence_values, 0, sizeof(s_d3d.fence_values));

    /* ---------------------------------------------------------------
     * Create root signature with 16 root constants (one mat4 MVP at b0).
     * Visible only to the vertex shader — pixel shader doesn't need it.
     * ---------------------------------------------------------------*/
    {
        /* param 0: mat4 MVP as 16 root constants at b0 (vertex shader).
         * param 1: one SRV (t0) descriptor table for the atlas texture (pixel).
         * static sampler s0: linear clamp. The plain (untextured) PSO simply
         * never references t0/s0, so it ignores them. */
        D3D12_DESCRIPTOR_RANGE srv_range = {0};
        srv_range.RangeType          = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        srv_range.NumDescriptors     = 1;
        srv_range.BaseShaderRegister = 0;   /* t0 */
        srv_range.OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;

        D3D12_ROOT_PARAMETER root_params[2] = {0};
        root_params[0].ParameterType            = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        root_params[0].Constants.ShaderRegister = 0;   /* b0 */
        root_params[0].Constants.RegisterSpace  = 0;
        root_params[0].Constants.Num32BitValues = 16;  /* mat4 */
        root_params[0].ShaderVisibility         = D3D12_SHADER_VISIBILITY_VERTEX;
        root_params[1].ParameterType            = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        root_params[1].DescriptorTable.NumDescriptorRanges = 1;
        root_params[1].DescriptorTable.pDescriptorRanges   = &srv_range;
        root_params[1].ShaderVisibility         = D3D12_SHADER_VISIBILITY_PIXEL;

        D3D12_STATIC_SAMPLER_DESC samp = {0};
        samp.Filter           = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
        samp.AddressU         = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        samp.AddressV         = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        samp.AddressW         = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        samp.ShaderRegister   = 0;   /* s0 */
        samp.MaxLOD           = D3D12_FLOAT32_MAX;
        samp.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;

        D3D12_ROOT_SIGNATURE_DESC rs_desc = {0};
        rs_desc.NumParameters     = 2;
        rs_desc.pParameters       = root_params;
        rs_desc.NumStaticSamplers = 1;
        rs_desc.pStaticSamplers   = &samp;
        rs_desc.Flags         = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT
                              | D3D12_ROOT_SIGNATURE_FLAG_DENY_HULL_SHADER_ROOT_ACCESS
                              | D3D12_ROOT_SIGNATURE_FLAG_DENY_DOMAIN_SHADER_ROOT_ACCESS
                              | D3D12_ROOT_SIGNATURE_FLAG_DENY_GEOMETRY_SHADER_ROOT_ACCESS;

        ID3DBlob* signature_blob = NULL;
        ID3DBlob* error_blob = NULL;
        hr = D3D12SerializeRootSignature(&rs_desc, D3D_ROOT_SIGNATURE_VERSION_1,
                                          &signature_blob, &error_blob);
        if (FAILED(hr)) {
            printf("[D3D12] Root signature serialization failed: %s\n",
                   error_blob ? (const char*)error_blob->lpVtbl->GetBufferPointer(error_blob) : "?");
            if (error_blob) error_blob->lpVtbl->Release(error_blob);
            return -1;
        }

        hr = s_d3d.device->lpVtbl->CreateRootSignature(
            s_d3d.device, 0,
            signature_blob->lpVtbl->GetBufferPointer(signature_blob),
            signature_blob->lpVtbl->GetBufferSize(signature_blob),
            &IID_ID3D12RootSignature, (void**)&s_d3d.root_signature);
        signature_blob->lpVtbl->Release(signature_blob);
        if (FAILED(hr)) {
            printf("[D3D12] Root signature creation failed\n");
            return -1;
        }
    }

    /* ---------------------------------------------------------------
     * Compile shaders and create PSO
     * ---------------------------------------------------------------*/
    {
        /* Basic vertex-colored shader.
         * The MVP matrix arrives via root constants as 4 vec4 columns
         * (PS3/OpenGL column-major convention). We multiply explicitly so
         * we don't depend on HLSL's matrix packing — matches PS3 semantics
         * `gl_Position = MVP * vec4(pos, 1.0)`. */
        static const char vs_hlsl[] =
            "cbuffer cb0 : register(b0) {\n"
            "    float4 mvp_col0;\n"
            "    float4 mvp_col1;\n"
            "    float4 mvp_col2;\n"
            "    float4 mvp_col3;\n"
            "};\n"
            "struct VSInput  { float3 pos : POSITION; float4 col : COLOR; };\n"
            "struct VSOutput { float4 pos : SV_POSITION; float4 col : COLOR; };\n"
            "VSOutput main(VSInput i) {\n"
            "    VSOutput o;\n"
            "    float4 p = float4(i.pos, 1.0);\n"
            "    o.pos = mvp_col0 * p.x + mvp_col1 * p.y + mvp_col2 * p.z + mvp_col3 * p.w;\n"
            "    o.col = i.col;\n"
            "    return o;\n"
            "}\n";
        static const char ps_hlsl[] =
            "struct PSInput { float4 pos : SV_POSITION; float4 col : COLOR; };\n"
            "float4 main(PSInput i) : SV_TARGET { return i.col; }\n";

        ID3DBlob* vs_blob = NULL;
        ID3DBlob* ps_blob = NULL;
        ID3DBlob* err = NULL;

        hr = D3DCompile(vs_hlsl, sizeof(vs_hlsl) - 1, "vs_basic", NULL, NULL,
                        "main", "vs_5_0", 0, 0, &vs_blob, &err);
        if (FAILED(hr)) {
            printf("[D3D12] VS compile failed: %s\n",
                   err ? (const char*)err->lpVtbl->GetBufferPointer(err) : "unknown");
            if (err) err->lpVtbl->Release(err);
        }

        hr = D3DCompile(ps_hlsl, sizeof(ps_hlsl) - 1, "ps_basic", NULL, NULL,
                        "main", "ps_5_0", 0, 0, &ps_blob, &err);
        if (FAILED(hr)) {
            printf("[D3D12] PS compile failed: %s\n",
                   err ? (const char*)err->lpVtbl->GetBufferPointer(err) : "unknown");
            if (err) err->lpVtbl->Release(err);
        }

        if (vs_blob && ps_blob) {
            D3D12_INPUT_ELEMENT_DESC input_layout[] = {
                {"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0,
                 D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
                {"COLOR", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 12,
                 D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
                {"TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 28,
                 D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
            };

            D3D12_GRAPHICS_PIPELINE_STATE_DESC pso_desc = {0};
            pso_desc.pRootSignature = s_d3d.root_signature;
            pso_desc.VS.pShaderBytecode = vs_blob->lpVtbl->GetBufferPointer(vs_blob);
            pso_desc.VS.BytecodeLength = vs_blob->lpVtbl->GetBufferSize(vs_blob);
            pso_desc.PS.pShaderBytecode = ps_blob->lpVtbl->GetBufferPointer(ps_blob);
            pso_desc.PS.BytecodeLength = ps_blob->lpVtbl->GetBufferSize(ps_blob);
            pso_desc.InputLayout.pInputElementDescs = input_layout;
            pso_desc.InputLayout.NumElements = 3;
            pso_desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
            pso_desc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
            pso_desc.BlendState.RenderTarget[0].RenderTargetWriteMask =
                D3D12_COLOR_WRITE_ENABLE_ALL;
            pso_desc.SampleMask = UINT_MAX;
            pso_desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
            pso_desc.NumRenderTargets = 1;
            pso_desc.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
            pso_desc.DSVFormat = DXGI_FORMAT_D24_UNORM_S8_UINT;
            /* Depth test enabled, write enabled, LESS func.
             * Games with depth_test_enable=0 in RSX state can still render —
             * LESS just means new-z must be less than existing — but future
             * work should mirror RSX depth state into a PSO cache. */
            pso_desc.DepthStencilState.DepthEnable    = TRUE;
            pso_desc.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
            pso_desc.DepthStencilState.DepthFunc      = D3D12_COMPARISON_FUNC_LESS_EQUAL;
            pso_desc.DepthStencilState.StencilEnable  = FALSE;
            pso_desc.SampleDesc.Count = 1;

            hr = s_d3d.device->lpVtbl->CreateGraphicsPipelineState(
                s_d3d.device, &pso_desc,
                &IID_ID3D12PipelineState, (void**)&s_d3d.pipeline_state);
            if (SUCCEEDED(hr)) {
                s_d3d.pipeline_ready = 1;
                printf("[D3D12] Pipeline state created (triangle class)\n");
            } else {
                printf("[D3D12] PSO TRIANGLE creation failed (0x%08lX)\n", hr);
            }

            /* Line-class PSO — same shader, LINE topology type. */
            pso_desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE;
            hr = s_d3d.device->lpVtbl->CreateGraphicsPipelineState(
                s_d3d.device, &pso_desc,
                &IID_ID3D12PipelineState, (void**)&s_d3d.pipeline_state_lines);
            if (SUCCEEDED(hr)) printf("[D3D12] Pipeline state created (line class)\n");
            else printf("[D3D12] PSO LINE creation failed (0x%08lX)\n", hr);

            /* Point-class PSO. */
            pso_desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT;
            hr = s_d3d.device->lpVtbl->CreateGraphicsPipelineState(
                s_d3d.device, &pso_desc,
                &IID_ID3D12PipelineState, (void**)&s_d3d.pipeline_state_points);
            if (SUCCEEDED(hr)) printf("[D3D12] Pipeline state created (point class)\n");
            else printf("[D3D12] PSO POINT creation failed (0x%08lX)\n", hr);

            vs_blob->lpVtbl->Release(vs_blob);
            ps_blob->lpVtbl->Release(ps_blob);
        }

        /* -----------------------------------------------------------------
         * Textured triangle PSO (dbgfont / 2D atlas quads). Same MVP VS but
         * carrying UV; the PS samples the single-channel atlas as coverage
         * and modulates the vertex color, with straight alpha blending so
         * glyph edges composite over the framebuffer. Depth off (2D overlay).
         * ----------------------------------------------------------------*/
        {
            static const char vs_tex[] =
                "cbuffer cb0 : register(b0){float4 c0;float4 c1;float4 c2;float4 c3;};\n"
                "struct VSIn { float3 pos:POSITION; float4 col:COLOR; float2 uv:TEXCOORD; };\n"
                "struct VSOut{ float4 pos:SV_POSITION; float4 col:COLOR; float2 uv:TEXCOORD; };\n"
                "VSOut main(VSIn i){ VSOut o; float4 p=float4(i.pos,1.0);\n"
                "  o.pos=c0*p.x+c1*p.y+c2*p.z+c3*p.w; o.col=i.col; o.uv=i.uv; return o; }\n";
            static const char ps_tex[] =
                "Texture2D tex : register(t0);\n"
                "SamplerState smp : register(s0);\n"
                "struct PSIn{ float4 pos:SV_POSITION; float4 col:COLOR; float2 uv:TEXCOORD; };\n"
                "float4 main(PSIn i):SV_TARGET{\n"
                /* dbgfont texcoords are compressed ~10x (U) / ~8x (V) vs. the
                 * atlas; scale to recover glyph cells. Exact per-glyph offset
                 * still being calibrated. */
                "  float2 uv2 = float2(i.uv.x*10.0, i.uv.y*8.0 + 0.59);\n"
                "  float cov = tex.Sample(smp, uv2).r;\n"
                "  return float4(i.col.rgb, i.col.a * cov); }\n";

            ID3DBlob *vtb = NULL, *ptb = NULL, *e2 = NULL;
            hr = D3DCompile(vs_tex, sizeof(vs_tex) - 1, "vs_tex", NULL, NULL, "main", "vs_5_0", 0, 0, &vtb, &e2);
            if (FAILED(hr)) printf("[D3D12] VS(tex) compile failed: %s\n", e2 ? (const char*)e2->lpVtbl->GetBufferPointer(e2) : "?");
            hr = D3DCompile(ps_tex, sizeof(ps_tex) - 1, "ps_tex", NULL, NULL, "main", "ps_5_0", 0, 0, &ptb, &e2);
            if (FAILED(hr)) printf("[D3D12] PS(tex) compile failed: %s\n", e2 ? (const char*)e2->lpVtbl->GetBufferPointer(e2) : "?");

            if (vtb && ptb) {
                D3D12_INPUT_ELEMENT_DESC il[] = {
                    {"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0,  D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
                    {"COLOR",    0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 12, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
                    {"TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 28, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
                };
                D3D12_GRAPHICS_PIPELINE_STATE_DESC pd = {0};
                pd.pRootSignature = s_d3d.root_signature;
                pd.VS.pShaderBytecode = vtb->lpVtbl->GetBufferPointer(vtb);
                pd.VS.BytecodeLength  = vtb->lpVtbl->GetBufferSize(vtb);
                pd.PS.pShaderBytecode = ptb->lpVtbl->GetBufferPointer(ptb);
                pd.PS.BytecodeLength  = ptb->lpVtbl->GetBufferSize(ptb);
                pd.InputLayout.pInputElementDescs = il;
                pd.InputLayout.NumElements = 3;
                pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
                pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
                pd.BlendState.RenderTarget[0].BlendEnable    = TRUE;
                pd.BlendState.RenderTarget[0].SrcBlend       = D3D12_BLEND_SRC_ALPHA;
                pd.BlendState.RenderTarget[0].DestBlend      = D3D12_BLEND_INV_SRC_ALPHA;
                pd.BlendState.RenderTarget[0].BlendOp        = D3D12_BLEND_OP_ADD;
                pd.BlendState.RenderTarget[0].SrcBlendAlpha  = D3D12_BLEND_ONE;
                pd.BlendState.RenderTarget[0].DestBlendAlpha = D3D12_BLEND_INV_SRC_ALPHA;
                pd.BlendState.RenderTarget[0].BlendOpAlpha   = D3D12_BLEND_OP_ADD;
                pd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
                pd.SampleMask = UINT_MAX;
                pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
                pd.NumRenderTargets = 1;
                pd.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
                pd.DSVFormat = DXGI_FORMAT_D24_UNORM_S8_UINT;
                pd.DepthStencilState.DepthEnable = FALSE;
                pd.DepthStencilState.StencilEnable = FALSE;
                pd.SampleDesc.Count = 1;
                hr = s_d3d.device->lpVtbl->CreateGraphicsPipelineState(
                    s_d3d.device, &pd, &IID_ID3D12PipelineState, (void**)&s_d3d.pipeline_state_tex);
                if (SUCCEEDED(hr)) printf("[D3D12] Pipeline state created (textured class)\n");
                else printf("[D3D12] PSO TEX creation failed (0x%08lX)\n", hr);
            }
            if (vtb) vtb->lpVtbl->Release(vtb);
            if (ptb) ptb->lpVtbl->Release(ptb);
        }

        /* SRV descriptor heap (shader-visible). Layout: slot 0 = legacy atlas
         * (dbgfont / textured 2D path), slots 1-4 = per-draw VP textures,
         * 5-20 = offscreen render targets (render-to-texture), rest spare.
         * All slots start as null SRVs so any 4-wide table window (the
         * root signature binds t0-t3) is valid on tier-1 hardware. */
        {
            D3D12_DESCRIPTOR_HEAP_DESC hd = {0};
            hd.Type  = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
            hd.NumDescriptors = SRV_HEAP_SIZE;
            hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
            hr = s_d3d.device->lpVtbl->CreateDescriptorHeap(
                s_d3d.device, &hd, &IID_ID3D12DescriptorHeap, (void**)&s_d3d.srv_heap);
            if (FAILED(hr)) printf("[D3D12] SRV heap creation failed (0x%08lX)\n", hr);
            else {
                s_d3d.srv_inc = s_d3d.device->lpVtbl->GetDescriptorHandleIncrementSize(
                    s_d3d.device, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                D3D12_SHADER_RESOURCE_VIEW_DESC nv = {0};
                nv.Format = DXGI_FORMAT_R8_UNORM;
                nv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
                nv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                nv.Texture2D.MipLevels = 1;
                D3D12_CPU_DESCRIPTOR_HANDLE hh;
                s_d3d.srv_heap->lpVtbl->GetCPUDescriptorHandleForHeapStart(s_d3d.srv_heap, &hh);
                for (int _i = 0; _i < SRV_HEAP_SIZE; _i++) {
                    s_d3d.device->lpVtbl->CreateShaderResourceView(s_d3d.device, NULL, &nv, hh);
                    hh.ptr += s_d3d.srv_inc;
                }
            }
        }

        /* RTV heap for offscreen render targets (CPU-visible only). */
        {
            D3D12_DESCRIPTOR_HEAP_DESC hd = {0};
            hd.Type  = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
            hd.NumDescriptors = MAX_OFF_RTS;
            hr = s_d3d.device->lpVtbl->CreateDescriptorHeap(
                s_d3d.device, &hd, &IID_ID3D12DescriptorHeap, (void**)&s_d3d.rt_rtv_heap);
            if (FAILED(hr)) printf("[D3D12] offscreen RTV heap creation failed (0x%08lX)\n", hr);
        }
    }

    /* ---------------------------------------------------------------
     * Create dynamic vertex buffer (upload heap, 4MB)
     * ---------------------------------------------------------------*/
    {
        D3D12_HEAP_PROPERTIES heap_props = {0};
        heap_props.Type = D3D12_HEAP_TYPE_UPLOAD;

        D3D12_RESOURCE_DESC buf_desc = {0};
        buf_desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        buf_desc.Width = MAX_VERTICES * VERTEX_STRIDE;
        buf_desc.Height = 1;
        buf_desc.DepthOrArraySize = 1;
        buf_desc.MipLevels = 1;
        buf_desc.SampleDesc.Count = 1;
        buf_desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

        hr = s_d3d.device->lpVtbl->CreateCommittedResource(
            s_d3d.device, &heap_props, D3D12_HEAP_FLAG_NONE,
            &buf_desc, D3D12_RESOURCE_STATE_GENERIC_READ, NULL,
            &IID_ID3D12Resource, (void**)&s_d3d.vertex_buffer);
        if (SUCCEEDED(hr)) {
            D3D12_RANGE read_range = {0, 0};
            s_d3d.vertex_buffer->lpVtbl->Map(
                s_d3d.vertex_buffer, 0, &read_range, &s_d3d.vb_mapped);
            s_d3d.vb_view.BufferLocation =
                s_d3d.vertex_buffer->lpVtbl->GetGPUVirtualAddress(s_d3d.vertex_buffer);
            s_d3d.vb_view.StrideInBytes = VERTEX_STRIDE;
            s_d3d.vb_view.SizeInBytes = MAX_VERTICES * VERTEX_STRIDE;
            printf("[D3D12] Vertex buffer created (%u KB)\n",
                   (MAX_VERTICES * VERTEX_STRIDE) / 1024);
        }
    }

    /* ---------------------------------------------------------------
     * Real vertex-program path resources: root signature (CBV b0 for the
     * vp_c[] bank + SRV t0 + static sampler s0), a raw-float4 vertex buffer,
     * and the constant-bank buffer. The PSO itself is built lazily once the
     * game uploads its VP microcode (render_frame).
     * ---------------------------------------------------------------*/
    {
        /* 4-descriptor SRV table (t0-t3) so decompiled fragment programs can
         * sample up to 4 texture units; the hardcoded atlas/colour PSs use only
         * t0 and are unaffected. Matching 4 static samplers s0-s3. */
        D3D12_DESCRIPTOR_RANGE srv_range = {0};
        srv_range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        srv_range.NumDescriptors = D3D_TEX_UNITS;
        srv_range.BaseShaderRegister = 0;
        srv_range.OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;

        D3D12_ROOT_PARAMETER rp[5] = {0};
        rp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;   /* b0 = vp_c bank */
        rp[0].Descriptor.ShaderRegister = 0;
        rp[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;
        rp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        rp[1].DescriptorTable.NumDescriptorRanges = 1;
        rp[1].DescriptorTable.pDescriptorRanges = &srv_range;
        rp[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        rp[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;   /* b1 = FP texscale */
        rp[2].Descriptor.ShaderRegister = 1;
        rp[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        /* s0-s7 from a per-draw sampler table built from the guest's
         * SET_TEXTURE_ADDRESS/FILTER (samp_table_for). One fixed linear+wrap
         * sampler bled BoZ's costume palette lookup (v = 0) into the palette's
         * last row: every gi came out half white. */
        D3D12_DESCRIPTOR_RANGE samp_range = {0};
        samp_range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER;
        samp_range.NumDescriptors = D3D_TEX_UNITS;
        samp_range.BaseShaderRegister = 0;
        samp_range.OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;
        rp[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        rp[3].DescriptorTable.NumDescriptorRanges = 1;
        rp[3].DescriptorTable.pDescriptorRanges = &samp_range;
        rp[3].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        if (!s_d3d.samp_heap) {
            D3D12_DESCRIPTOR_HEAP_DESC sh = {0};
            sh.Type = D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER;
            sh.NumDescriptors = SAMP_TABLES * D3D_TEX_UNITS;
            sh.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
            s_d3d.device->lpVtbl->CreateDescriptorHeap(s_d3d.device, &sh,
                &IID_ID3D12DescriptorHeap, (void**)&s_d3d.samp_heap);
            s_d3d.samp_inc = s_d3d.device->lpVtbl->GetDescriptorHandleIncrementSize(
                s_d3d.device, D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
        }

        D3D12_STATIC_SAMPLER_DESC samp[D3D_TEX_UNITS] = {0};
        for (int _s = 0; _s < D3D_TEX_UNITS; _s++) {
            samp[_s].Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
            samp[_s].AddressU = samp[_s].AddressV = samp[_s].AddressW = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
            samp[_s].ShaderRegister = (UINT)_s;
            samp[_s].MaxLOD = D3D12_FLOAT32_MAX;
            samp[_s].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        }
        /* s0 keeps point/clamp: the dbgfont atlas PS samples glyph cells and
         * linear filtering bleeds neighbouring glyphs. */
        /* BoZ: unit 0 carries the diffuse maps; point+clamp turned every tiled
         * stage texture into its edge texel (flat colour). SAMP0_FONT=1 keeps
         * the old atlas-friendly s0. */
        if (getenv("SAMP0_FONT")) {
            samp[0].Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
            samp[0].AddressU = samp[0].AddressV = samp[0].AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        }

        /* t20: the raw guest vertex bytes (VTX_RAW), a root SRV. vs_5_0 has
         * no register spaces; the VS's own textures are t16-t19 and the
         * pixel table's t0-t7 are not visible to the VS. */
        rp[4].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
        rp[4].Descriptor.ShaderRegister = 20;
        rp[4].Descriptor.RegisterSpace = 0;
        rp[4].ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;
        D3D12_ROOT_SIGNATURE_DESC rd = {0};
        rd.NumParameters = 5; rd.pParameters = rp;
        rd.NumStaticSamplers = 0; rd.pStaticSamplers = NULL; (void)samp;
        rd.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;

        ID3DBlob* sig = NULL; ID3DBlob* err = NULL;
        hr = D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &sig, &err);
        if (SUCCEEDED(hr)) {
            s_d3d.device->lpVtbl->CreateRootSignature(s_d3d.device, 0,
                sig->lpVtbl->GetBufferPointer(sig), sig->lpVtbl->GetBufferSize(sig),
                &IID_ID3D12RootSignature, (void**)&s_d3d.vp_root_sig);
            sig->lpVtbl->Release(sig);
        } else if (err) { printf("[D3D12] VP root sig: %s\n", (const char*)err->lpVtbl->GetBufferPointer(err)); err->lpVtbl->Release(err); }

        /* raw float4 vertex buffer + constant bank (both UPLOAD, persistently mapped) */
        D3D12_HEAP_PROPERTIES hp = {0}; hp.Type = D3D12_HEAP_TYPE_UPLOAD;
        D3D12_RESOURCE_DESC bd = {0};
        bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; bd.Height = 1;
        bd.DepthOrArraySize = 1; bd.MipLevels = 1; bd.SampleDesc.Count = 1;
        bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        D3D12_RANGE nr = {0,0};

        { const char* e = getenv("VP_MAX_VERTS");
          if (e && atoi(e) >= 65536) s_vp_maxv = (u32)atoi(e); }
        bd.Width = (u64)VP_MAXV * 256 * 2;  /* generic VP vertex: 16 float4 slots,
                                          * DOUBLE-buffered by frame parity so a
                                          * new frame's upload never overwrites
                                          * vertices the in-flight GPU frame is
                                          * still reading (was: torn/missing
                                          * triangles mixing stale+new verts) */
        /* Failure here leaves vp_vb_mapped NULL and every VP draw silently
         * declines to upload -- the scene just does not render, with no error
         * anywhere. Report the size too: this buffer is
         * MAX_VERTICES * 256 * 2 bytes and grows fast. */
        fprintf(stderr, "[VPVB] per-frame vertex buffer: %llu MB (%u verts, x2 parity)%c",
                (unsigned long long)(bd.Width >> 20), (unsigned)VP_MAXV, 10);
        if (SUCCEEDED(s_d3d.device->lpVtbl->CreateCommittedResource(s_d3d.device, &hp,
                D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, NULL,
                &IID_ID3D12Resource, (void**)&s_d3d.vp_vb)))
            s_d3d.vp_vb->lpVtbl->Map(s_d3d.vp_vb, 0, &nr, &s_d3d.vp_vb_mapped);
        else
            fprintf(stderr, "[VPVB] ALLOCATION FAILED -- no VP geometry will render%c", 10);
        bd.Width = (u64)VP_IB_MAX * 4u * 2u;
        if (SUCCEEDED(s_d3d.device->lpVtbl->CreateCommittedResource(s_d3d.device, &hp,
                D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, NULL,
                &IID_ID3D12Resource, (void**)&s_d3d.vp_ib)))
            s_d3d.vp_ib->lpVtbl->Map(s_d3d.vp_ib, 0, &nr, &s_d3d.vp_ib_mapped);

        bd.Width = (u64)VP_RAW_MAX * 2u;                 /* raw guest vertex bytes, x2 parity */
        if (SUCCEEDED(s_d3d.device->lpVtbl->CreateCommittedResource(s_d3d.device, &hp,
                D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, NULL,
                &IID_ID3D12Resource, (void**)&s_d3d.vp_raw)))
            s_d3d.vp_raw->lpVtbl->Map(s_d3d.vp_raw, 0, &nr, &s_d3d.vp_raw_mapped);
        bd.Width = (u64)VP_CB_STRIDE * MAX_DRAWS * (gpu_overlap() ? 4 : 2);   /* per-draw constant slots, x2 parity
                                                                  (+ 2 in-between regions, BOZ_GPU_OVERLAP) */
        /* A failure here is silent and catastrophic: vp_record_cb returns early,
         * every draw loses its constants, and the whole scene transforms by
         * zeros -- indistinguishable from a broken vertex program. Say so. */
        fprintf(stderr, "[VPCB] per-draw constant buffer: %llu MB (%d draws)%c",
                (unsigned long long)(bd.Width >> 20), MAX_DRAWS, 10);
        if (SUCCEEDED(s_d3d.device->lpVtbl->CreateCommittedResource(s_d3d.device, &hp,
                D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, NULL,
                &IID_ID3D12Resource, (void**)&s_d3d.vp_cb)))
            s_d3d.vp_cb->lpVtbl->Map(s_d3d.vp_cb, 0, &nr, &s_d3d.vp_cb_mapped);

        bd.Width = (u64)VP_FPCB_STRIDE * MAX_DRAWS * 2;  /* per-draw FP slots (b1), x2 parity */
        if (SUCCEEDED(s_d3d.device->lpVtbl->CreateCommittedResource(s_d3d.device, &hp,
                D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, NULL,
                &IID_ID3D12Resource, (void**)&s_d3d.vp_fpcb)))
            s_d3d.vp_fpcb->lpVtbl->Map(s_d3d.vp_fpcb, 0, &nr, &s_d3d.vp_fpcb_mapped);

        printf("[D3D12] VP path resources: rootsig=%p vb=%p cb=%p\n",
               (void*)s_d3d.vp_root_sig, (void*)s_d3d.vp_vb, (void*)s_d3d.vp_cb);
    }

    printf("[D3D12] Initialization complete (%ux%u, %u buffers, pipeline=%s)\n",
           width, height, FRAME_COUNT,
           s_d3d.pipeline_ready ? "ready" : "NOT ready");
    return 0;
}

/* ---------------------------------------------------------------------------
 * Frame sync helpers
 * -----------------------------------------------------------------------*/

/* BOZ_GPU_OVERLAP=1 (2026-11-13): the CPU records frame N+1 while the GPU still draws frame N. Was: a full wait
 * for the GPU when a frame ends AND when the next one starts, so CPU and GPU never worked at the same time
 * (measured in a heavy fight at 1440p: display thread waiting ~93 ms per second, GPU busy 43 %). What the
 * waits protected now has its own guard: per-draw SRV windows in two banks (srv_bank), in-between frames write
 * their constants into regions of their own (s_ip_rr), texture upload buffers check their fence, textures
 * freed mid-run wait in gpu_release_later, the sampler table reset waits. BOZ_GPU_SERIAL=1 = old. */
static int gpu_overlap(void)
{
    /* 2026-11-14 (RESUME 37): DEFAULT ON again, for the user's play test. The 2026-11-13 version gave the user
     * flashing colours and black screens: the real frame's slot-1 blend was written into the in-between frames'
     * constant region while the previous in-between frame still read it (FLASHMON: ~240 flashes + ~450 black frames
     * per run -> 0 after the fix). This version also keeps the brightness write-back on time unless BOZ_WB_DEFER=1
     * and defers every GPU object freed mid-play (textures, PSOs, the font atlas).
     * OFF: BOZ_GPU_SERIAL=1 or BOZ_GPU_OVERLAP=0 (the old serial renderer). */
    static int v = -1;
    if (v < 0) { const char* e = getenv("BOZ_GPU_OVERLAP");
                 v = (getenv("BOZ_GPU_SERIAL") || (e && *e == '0')) ? 0 : 1; }
    return v;
}
/* BOZ_WB_DEFER (with the overlap; default ON since 2026-11-15, =0 = on time): the RT write-back (the game's
 * brightness measurement) is read one real frame later instead of waiting for the frame's GPU work -- that wait
 * was ~20 % of the renderer thread. Story fight: work per real frame 18.1 -> 5.6 ms, game 17.0 -> 18.4 fps,
 * FLASHMON 0 flashes (RESUME 39). Not the cause of the 2026-11-13 flashes after all (the constant region was). */
static int wb_defer_on(void)
{
    static int v = -1;
    if (v < 0) { const char* e = getenv("BOZ_WB_DEFER"); v = (gpu_overlap() && !(e && *e == '0')) ? 1 : 0; }
    return v;
}
static u32 srv_bank(void) { return gpu_overlap() ? (u32)(s_d3d.vp_parity & 1) * DRAW_SRV_BANK : 0u; }
/* Every Signal gets a value of its own. wait_for_gpu used to bump fence_values[fi] and the end of the frame then
 * signalled that same value again: a frame with a mid-frame wait counted as finished before its later work had
 * run. Harmless while every frame was waited for, not with two frames in flight. */
static u64 s_fence_seq;
static void wait_for_gpu(void)
{
    u32 fi = s_d3d.frame_index;
    s_d3d.fence_values[fi] = ++s_fence_seq;
    s_d3d.cmd_queue->lpVtbl->Signal(s_d3d.cmd_queue, s_d3d.fence, s_d3d.fence_values[fi]);

    if (s_d3d.fence->lpVtbl->GetCompletedValue(s_d3d.fence) < s_d3d.fence_values[fi]) {
        s_d3d.fence->lpVtbl->SetEventOnCompletion(
            s_d3d.fence, s_d3d.fence_values[fi], s_d3d.fence_event);
        /* NEVER wait unbounded here: this runs on the vblank ticker, which also
         * drives the guest's vblank handlers, the FIFO drain, and the fence
         * publication. A device removal (TDR) leaves the D3D12 fence unsignaled
         * forever and an INFINITE wait silently froze the ENTIRE emulation --
         * observed on LBP as a boot that died the moment the 2048x2048
         * offscreen RT was created (last log line), every guest thread parked.
         * Degrade loudly instead: bounded waits + the removal reason, then
         * carry on (subsequent D3D calls fail visibly but the game keeps
         * running headless). */
        const uint64_t ft_t0 = PS3_FT_ON() ? ps3_ft_now() : 0;
        for (int tries = 0; tries < 3; tries++) {
            if (WaitForSingleObject(s_d3d.fence_event, 2000) != WAIT_TIMEOUT) {
                if (ft_t0) ps3_ft_span(PS3_FT_GPU_WAIT, 0, 0, 0, ft_t0, ps3_ft_now());
                return;
            }
            HRESULT rr = s_d3d.device->lpVtbl->GetDeviceRemovedReason(s_d3d.device);
            printf("[D3D12] wait_for_gpu STUCK %ds: want %llu got %llu removed=0x%08lX\n",
                   2 * (tries + 1),
                   (unsigned long long)s_d3d.fence_values[fi],
                   (unsigned long long)s_d3d.fence->lpVtbl->GetCompletedValue(s_d3d.fence),
                   (long)rr);
            fflush(stdout);
            if (rr != 0 /* S_OK: device still alive, keep waiting a bit */)
                break;
        }
    }
}

/* GPU objects freed while a frame may still use them (BOZ_GPU_OVERLAP): released once the fence passed. */
static struct { IUnknown* r; u64 f; } s_grave[512];
static int s_grave_n;
static void gpu_grave_collect(void)
{
    if (!s_grave_n || !s_d3d.fence) return;
    const u64 done = s_d3d.fence->lpVtbl->GetCompletedValue(s_d3d.fence);
    int k = 0;
    for (int i = 0; i < s_grave_n; i++) {
        if (s_grave[i].f <= done) s_grave[i].r->lpVtbl->Release(s_grave[i].r);
        else s_grave[k++] = s_grave[i];
    }
    s_grave_n = k;
}
static void gpu_release_obj(IUnknown* r)
{
    if (!r) return;
    if (!gpu_overlap()) { r->lpVtbl->Release(r); return; }
    if (s_grave_n >= (int)(sizeof s_grave / sizeof s_grave[0])) { wait_for_gpu(); gpu_grave_collect(); }
    s_grave[s_grave_n].r = r; s_grave[s_grave_n].f = s_fence_seq + 1; s_grave_n++;
}
#define gpu_release_later(r) gpu_release_obj((IUnknown*)(r))

static void move_to_next_frame(void)
{
    u64 current_fence = ++s_fence_seq;
    s_d3d.fence_values[s_d3d.frame_index] = current_fence;
    s_d3d.cmd_queue->lpVtbl->Signal(s_d3d.cmd_queue, s_d3d.fence, current_fence);

    s_d3d.frame_index = s_d3d.swap_chain->lpVtbl->GetCurrentBackBufferIndex(s_d3d.swap_chain);

    if (s_d3d.fence->lpVtbl->GetCompletedValue(s_d3d.fence) < s_d3d.fence_values[s_d3d.frame_index]) {
        s_d3d.fence->lpVtbl->SetEventOnCompletion(
            s_d3d.fence, s_d3d.fence_values[s_d3d.frame_index], s_d3d.fence_event);
        const uint64_t ft_t0 = PS3_FT_ON() ? ps3_ft_now() : 0;
        const DWORD wr = WaitForSingleObject(s_d3d.fence_event, 2000);
        if (ft_t0) ps3_ft_span(PS3_FT_GPU_WAIT, 0, 2, 0, ft_t0, ps3_ft_now());   /* in-flight bound */
        if (wr == WAIT_TIMEOUT) {
            HRESULT rr = s_d3d.device->lpVtbl->GetDeviceRemovedReason(s_d3d.device);
            printf("[D3D12] FENCE STUCK 2s: want %llu got %llu removed=0x%08lX\n",
                   (unsigned long long)s_d3d.fence_values[s_d3d.frame_index],
                   (unsigned long long)s_d3d.fence->lpVtbl->GetCompletedValue(s_d3d.fence),
                   (long)rr);
        }
    }

    /* (fence_values[slot] keeps the value signalled when that slot's frame ended: wait_for_gpu and the next
     * move_to_next_frame take new values of their own) */

    /* Wait for the frame just submitted too. The per-draw SRV windows, the
     * texture upload buffers and the sampler/descriptor tables are single-
     * buffered: recording frame N+1 while the GPU still ran frame N rewrote
     * descriptors N was reading -- textures flickered black, mint or vanished
     * and character swaps showed the previous model's textures. GPU time is a
     * few percent of the frame here. GPU_ASYNC=1 = old (two frames in flight). */
    { static int async = -1; if (async < 0) async = getenv("GPU_ASYNC") ? 1 : 0;
      if (!async && !gpu_overlap() && s_d3d.fence->lpVtbl->GetCompletedValue(s_d3d.fence) < current_fence) {
          s_d3d.fence->lpVtbl->SetEventOnCompletion(s_d3d.fence, current_fence, s_d3d.fence_event);
          const uint64_t ft_t0 = PS3_FT_ON() ? ps3_ft_now() : 0;
          const DWORD wr = WaitForSingleObject(s_d3d.fence_event, 2000);
          if (ft_t0) ps3_ft_span(PS3_FT_GPU_WAIT, 0, 1, 0, ft_t0, ps3_ft_now());   /* the frame just submitted */
          if (wr == WAIT_TIMEOUT)
              printf("[D3D12] FENCE STUCK 2s (sync): want %llu got %llu%c",
                     (unsigned long long)current_fence,
                     (unsigned long long)s_d3d.fence->lpVtbl->GetCompletedValue(s_d3d.fence), 10);
      } }
}

/* ---------------------------------------------------------------------------
 * Render a frame (clear + present)
 * -----------------------------------------------------------------------*/

/* Write the mapped readback buffer (R8G8B8A8, row pitch = readback_pitch) out
 * as a 24-bit bottom-up BMP. Debug-only. */
/* Name prefix for the next readback dump: lets the same writer emit the
 * backbuffer and the screen-copy texture under different filenames. */
static const char* s_dump_name = NULL;

int g_dump_next_idx;   /* DRAWLOG: the number the next dump gets */
static int s_rf_path;            /* (defined again below: which path rendered this frame) */
static int s_present_this_frame; /* (defined again below with its initial value) */
static int s_ip_replay;          /* (defined again below: 1 while an in-between frame renders) */
static u32 s_last_frame_draws;   /* draw count of the frame just rendered (DRAWLOG) */
static void dump_backbuffer_bmp(void)
{
    if (!s_d3d.readback_buf) return;
    void* mapped = NULL;
    D3D12_RANGE rr = {0, (SIZE_T)s_d3d.readback_pitch * S_PH};
    if (FAILED(s_d3d.readback_buf->lpVtbl->Map(s_d3d.readback_buf, 0, &rr, &mapped)) || !mapped)
        return;

    static int idx = 0;
    g_dump_next_idx = idx + 1;
    char path[512];
    const char* dir = getenv("CELLMARK_DUMP_DIR");   /* default: current dir */
    snprintf(path, sizeof(path), "%s%s%s_%03d.bmp",
             dir ? dir : "", dir ? "/" : "", s_dump_name ? s_dump_name : "frame", idx++);
    FILE* f = fopen(path, "wb");
    if (f) {
        u32 w = s_d3d.width, h = s_d3d.height;
        { static int div = -1;   /* CELLMARK_DUMP_DIV=2: half-size dumps (long frame-by-frame captures) */
          if (div < 0) { const char* e = getenv("CELLMARK_DUMP_DIV"); div = e ? atoi(e) : 1; if (div < 1) div = 1; }
          if (s_d3d.dump_frames_left > (1 << 29)) { w /= (u32)div; h /= (u32)div; } }   /* only in "dumpon" mode */
        u32 padded = (w * 3 + 3) & ~3u;
        u32 imgsz  = padded * h;
        u32 filesz = 54 + imgsz;
        unsigned char hdr[54] = {0};
        hdr[0] = 'B'; hdr[1] = 'M';
        hdr[2]=filesz&0xFF; hdr[3]=(filesz>>8)&0xFF; hdr[4]=(filesz>>16)&0xFF; hdr[5]=(filesz>>24)&0xFF;
        hdr[10]=54; hdr[14]=40;
        hdr[18]=w&0xFF; hdr[19]=(w>>8)&0xFF; hdr[20]=(w>>16)&0xFF; hdr[21]=(w>>24)&0xFF;
        hdr[22]=h&0xFF; hdr[23]=(h>>8)&0xFF; hdr[24]=(h>>16)&0xFF; hdr[25]=(h>>24)&0xFF;
        hdr[26]=1; hdr[28]=24;
        hdr[34]=imgsz&0xFF; hdr[35]=(imgsz>>8)&0xFF; hdr[36]=(imgsz>>16)&0xFF; hdr[37]=(imgsz>>24)&0xFF;
        fwrite(hdr, 1, 54, f);
        unsigned char* row = (unsigned char*)malloc(padded);
        if (row) {
            memset(row, 0, padded);
            /* Written at the guest size whatever the render scale (point-sampled),
             * so screen classifiers and reference images keep working. */
            const u32 pw = S_PW, ph = S_PH;
            for (int y = (int)h - 1; y >= 0; y--) {   /* BMP is bottom-up */
                const u32 sy = (u32)((u64)(u32)y * ph / h);
                unsigned char* src = (unsigned char*)mapped + sy * s_d3d.readback_pitch;
                for (u32 x = 0; x < w; x++) {
                    const u32 sx = (u32)((u64)x * pw / w);
                    row[x*3+0] = src[sx*4+2]; /* B */
                    row[x*3+1] = src[sx*4+1]; /* G */
                    row[x*3+2] = src[sx*4+0]; /* R */
                }
                fwrite(row, 1, padded, f);
            }
            free(row);
        }
        fclose(f);
        printf("[D3D12] dumped %s (%ux%u) path=%d present=%d replay=%d draws=%u frame=%llu fi=%u\n", path, s_d3d.width, s_d3d.height,
               s_rf_path, s_present_this_frame, s_ip_replay, s_last_frame_draws, (unsigned long long)s_d3d.frame_count, s_d3d.frame_index);
    }
    D3D12_RANGE wr = {0, 0};
    s_d3d.readback_buf->lpVtbl->Unmap(s_d3d.readback_buf, 0, &wr);
}

/* ---------------------------------------------------------------------------
 * RSX frame capture ("rsxcap") -- a purpose-built GPU debugger. RSX_CAP=start
 * [:count[:stride]] snapshots whole frames to <RSX_CAP_DIR>/frame_NN/: a text
 * manifest of every op (in submission order, with full surface/shader/texture
 * state) plus a BMP of the backbuffer and every offscreen colour RT used that
 * frame. One frame, captured atomically -- no cross-frame guessing.
 * -----------------------------------------------------------------------*/

/* Shared 24-bit BMP writer for readbacks. R8G8B8A8_UNORM straight; the half/
 * float RT formats are |v|-tonemapped so signed/HDR data is visible. */
static void cap_write_bmp(const char* path, const void* mapped, u32 w, u32 h,
                          u32 pitch, u32 dxgi)
{
    FILE* f = fopen(path, "wb");
    if (!f) return;
    u32 rowb = (w * 3 + 3) & ~3u, datasz = rowb * h;
    u8 hdr[54] = {0};
    hdr[0] = 'B'; hdr[1] = 'M';
    *(u32*)(hdr+2) = 54 + datasz; *(u32*)(hdr+10) = 54; *(u32*)(hdr+14) = 40;
    *(int*)(hdr+18) = (int)w; *(int*)(hdr+22) = (int)h;
    *(u16*)(hdr+26) = 1; *(u16*)(hdr+28) = 24; *(u32*)(hdr+34) = datasz;
    fwrite(hdr, 1, 54, f);
    u8* line = (u8*)malloc(rowb);
    if (line) for (int y = (int)h - 1; y >= 0; y--) {   /* BMP is bottom-up */
        const u8* srow = (const u8*)mapped + (u64)y * pitch;
        memset(line, 0, rowb);
        for (u32 x = 0; x < w; x++) {
            float rv, gv, bv;
            if (dxgi == DXGI_FORMAT_R16G16B16A16_FLOAT) {
                const u16* hp = (const u16*)(srow + (u64)x * 8);
                float v[3];
                for (int c = 0; c < 3; c++) {
                    u16 hv = hp[c]; u32 s = (hv>>15)&1, e = (hv>>10)&0x1F, m = hv&0x3FF; float fv;
                    if (e == 0) fv = (float)m / 16777216.0f;
                    else { u32 fb = (s<<31)|((e-15+127)<<23)|(m<<13); memcpy(&fv,&fb,4); }
                    v[c] = fv;
                }
                rv = v[0]; gv = v[1]; bv = v[2];
            } else if (dxgi == DXGI_FORMAT_R32G32B32A32_FLOAT) {
                const float* fp = (const float*)(srow + (u64)x * 16);
                rv = fp[0]; gv = fp[1]; bv = fp[2];
            } else {
                const u8* p = srow + (u64)x * 4;
                rv = p[0]/255.0f; gv = p[1]/255.0f; bv = p[2]/255.0f;
                { static int ca = -1; if (ca < 0) ca = getenv("CAP_ALPHA") ? 1 : 0;   /* BoZ: alpha as grey */
                  if (ca) rv = gv = bv = p[3]/255.0f; }
            }
            float ar = rv<0?-rv:rv, ag = gv<0?-gv:gv, ab = bv<0?-bv:bv;
            if (ar>1) ar=1; if (ag>1) ag=1; if (ab>1) ab=1;
            line[x*3+0] = (u8)(ab*255.0f);
            line[x*3+1] = (u8)(ag*255.0f);
            line[x*3+2] = (u8)(ar*255.0f);
        }
        fwrite(line, 1, rowb, f);
    }
    free(line);
    fclose(f);
}

/* Copy one GPU resource into a fresh readback buffer and write it as a BMP.
 * Self-contained: waits, resets the frame command list, copies, executes,
 * waits, maps. `prior` is the resource's current tracked state (restored after
 * the copy so the caller's state tracking stays valid). */
static void cap_readback_write(ID3D12Resource* res, u32 w, u32 h, u32 dxgi,
                               D3D12_RESOURCE_STATES prior, u32 fi, const char* path)
{
    if (!res || !w || !h) return;
    u32 bpp = (dxgi == DXGI_FORMAT_R16G16B16A16_FLOAT) ? 8 :
              (dxgi == DXGI_FORMAT_R32G32B32A32_FLOAT) ? 16 : 4;
    u32 pitch = (w * bpp + 255) & ~255u;

    ID3D12Resource* rb = NULL;
    D3D12_HEAP_PROPERTIES hp = {0}; hp.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC rd = {0};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    rd.Width = (u64)pitch * h; rd.Height = 1; rd.DepthOrArraySize = 1;
    rd.MipLevels = 1; rd.SampleDesc.Count = 1;
    rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    if (FAILED(s_d3d.device->lpVtbl->CreateCommittedResource(
            s_d3d.device, &hp, D3D12_HEAP_FLAG_NONE, &rd,
            D3D12_RESOURCE_STATE_COPY_DEST, NULL,
            &IID_ID3D12Resource, (void**)&rb)) || !rb)
        return;

    wait_for_gpu();
    s_d3d.cmd_allocators[fi]->lpVtbl->Reset(s_d3d.cmd_allocators[fi]);
    s_d3d.cmd_list->lpVtbl->Reset(s_d3d.cmd_list, s_d3d.cmd_allocators[fi], NULL);

    D3D12_RESOURCE_BARRIER b = {0};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = res;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    if (prior != D3D12_RESOURCE_STATE_COPY_SOURCE) {
        b.Transition.StateBefore = prior;
        b.Transition.StateAfter  = D3D12_RESOURCE_STATE_COPY_SOURCE;
        s_d3d.cmd_list->lpVtbl->ResourceBarrier(s_d3d.cmd_list, 1, &b);
    }

    D3D12_TEXTURE_COPY_LOCATION dst = {0}, src = {0};
    dst.pResource = rb; dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    dst.PlacedFootprint.Footprint.Format = (DXGI_FORMAT)dxgi;
    dst.PlacedFootprint.Footprint.Width = w; dst.PlacedFootprint.Footprint.Height = h;
    dst.PlacedFootprint.Footprint.Depth = 1; dst.PlacedFootprint.Footprint.RowPitch = pitch;
    src.pResource = res; src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    src.SubresourceIndex = 0;
    s_d3d.cmd_list->lpVtbl->CopyTextureRegion(s_d3d.cmd_list, &dst, 0, 0, 0, &src, NULL);
        /* TEXUP_DBG=1: texture uploads per second. A cache that misses every
         * draw re-uploads megabytes per frame, which is the kind of GPU work
         * that trips a 2-second TDR while looking like nothing in a draw count. */
        { static int td = -1; if (td < 0) td = getenv("TEXUP_DBG") ? 1 : 0;
          if (td) { static long long n = 0, bytes = 0; static clock_t t0 = 0;
              n++; bytes += (long long)pitch * h;
              const clock_t now = clock();
              if (!t0) t0 = now;
              if (now - t0 >= CLOCKS_PER_SEC) {
                  fprintf(stderr, "[TEXUP] %lld uploads/s, %.1f MB/s\n",
                          n, bytes / 1048576.0);
                  n = 0; bytes = 0; t0 = now; } } }

    if (prior != D3D12_RESOURCE_STATE_COPY_SOURCE) {
        b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
        b.Transition.StateAfter  = prior;
        s_d3d.cmd_list->lpVtbl->ResourceBarrier(s_d3d.cmd_list, 1, &b);
    }

    s_d3d.cmd_list->lpVtbl->Close(s_d3d.cmd_list);
    ID3D12CommandList* cl[] = { (ID3D12CommandList*)s_d3d.cmd_list };
    s_d3d.cmd_queue->lpVtbl->ExecuteCommandLists(s_d3d.cmd_queue, 1, cl);
    wait_for_gpu();

    void* mp = NULL; D3D12_RANGE rr = {0, (SIZE_T)pitch * h};
    if (SUCCEEDED(rb->lpVtbl->Map(rb, 0, &rr, &mp)) && mp) {
        cap_write_bmp(path, mp, w, h, pitch, dxgi);
        D3D12_RANGE wr = {0, 0};
        rb->lpVtbl->Unmap(rb, 0, &wr);
    }
    rb->lpVtbl->Release(rb);
}

static void cap_zeta_all(u32 fi, const char* dir);
static void rsx_capture_frame(u32 fi, u32 ndraws, u32 capidx)
{
    char dir[300]; const char* base = getenv("RSX_CAP_DIR");
    if (!base || !*base) base = "rsxcap";
    CreateDirectoryA(base, NULL);
    snprintf(dir, sizeof dir, "%s/frame_%02u", base, capidx);
    CreateDirectoryA(dir, NULL);
    char path[512];

    /* Manifest: every op in submission order with full state. */
    snprintf(path, sizeof path, "%s/manifest.txt", dir);
    FILE* mf = fopen(path, "w");
    if (mf) {
        fprintf(mf, "frame_count=%llu draws=%u backbuffer=%ux%u\n",
                (unsigned long long)s_d3d.frame_count, ndraws, s_d3d.width, s_d3d.height);
        for (int i = 0; i < MAX_OFF_RTS; i++)
            if (s_d3d.off_rt[i].res && s_d3d.off_rt[i].used)
                fprintf(mf, "offrt[%d] off=0x%08X %ux%u dxgi=%u\n", i, s_d3d.off_rt[i].off,
                        s_d3d.off_rt[i].w, s_d3d.off_rt[i].h, s_d3d.off_rt[i].dxgi);
        fprintf(mf, "--- ops ---\n");
        for (u32 d = 0; d < ndraws && d < MAX_DRAWS; d++) {
            const D3D12DrawRecord* r = &s_d3d.draws[d];
            if (r->is_clear)
                fprintf(mf, "op%03u CLEAR rt=0x%08X mrt=0x%X/0x%X/0x%X cc=(%.3f,%.3f,%.3f,%.3f)\n",
                        d, r->rt_off, r->rt_mrt[0], r->rt_mrt[1], r->rt_mrt[2],
                        r->cc[0], r->cc[1], r->cc[2], r->cc[3]);
            else {
                fprintf(mf, "op%03u DRAW  rt=0x%08X mrt=0x%X/0x%X/0x%X vp=%u,%u,%ux%u fp=0x%08X fph=%08X "
                            "isvp=%d rpago=%d pso=%d vs=%d vsh=%08X raster=%X "
                            "n=%u cmask=%X blend=%d bk=0x%X aa=0x%X sf=0x%X t0=0x%08X t1=0x%08X t2=0x%08X t3=0x%08X\n",
                        d, r->rt_off, r->rt_mrt[0], r->rt_mrt[1], r->rt_mrt[2],
                        r->vp_x, r->vp_y, r->vp_w, r->vp_h,
                        r->fp_addr, r->fp_hash, r->is_vp, (int)((u32)s_d3d.frame_count - r->rp_frame), r->rp_pso,
                        r->vs_idx, (r->vs_idx >= 0 && r->vs_idx < s_d3d.vp_vs_n) ? s_d3d.vp_vs[r->vs_idx].hash : 0u,
                        r->cull, r->vertex_count, r->cmask, r->blend, r->blend_key, r->aa_ctl, r->surf_fmt,
                        r->tex[0].raw, r->tex[1].raw, r->tex[2].raw, r->tex[3].raw);
                for (int u = 0; u < D3D_TEX_UNITS; u++)
                    if (r->tex[u].set)
                        fprintf(mf, "      t%d off=0x%08X fmt=0x%02X (%s%s) %ux%u remap=0x%04X addr=0x%08X filt=0x%08X\n", u,
                                r->tex[u].off, r->tex[u].fmt,
                                (r->tex[u].fmt & 0x20) ? "LN" : "SZ",
                                (r->tex[u].fmt & 0x40) ? ",NR" : "",
                                r->tex[u].w, r->tex[u].h, r->tex[u].ctrl1 & 0xFFFF,
                                r->tex[u].addr, r->tex[u].filt);
            }
        }
        /* Per-draw VP constant banks for the first few offscreen-RT geometry
         * draws: c[0..3] is the projection row-major for most CG VPs; also scan
         * for the largest non-zero slot so a mis-placed MVP is obvious. Records
         * live at slot==draw-index; parity is post-^1 here (capture is after the
         * frame's vp_parity flip), so read the other half. */
        if (s_d3d.vp_cb_mapped) {
            u32 par = (u32)(s_d3d.vp_parity ^ 1);
            fprintf(mf, "--- vp constants (first offscreen geometry draws) ---\n");
            int shown = 0;
            /* CAP_VPC_FPH=<fp code hash>: dump the vertex constants of the first
             * two draws using that fragment program instead of the first draw. */
            static int vfh_on = -1; static u32 vfh = 0;
            if (vfh_on < 0) { const char* e = getenv("CAP_VPC_FPH"); vfh_on = e ? 1 : 0; vfh = e ? (u32)strtoul(e, NULL, 16) : 0; }
            int vfh_shown = 0;
            for (u32 d = 0; d < ndraws && d < MAX_DRAWS && shown < 4; d++) {
                const D3D12DrawRecord* r = &s_d3d.draws[d];
                if (r->is_clear || !r->rt_off) continue;
                if (vfh_on) { if (r->fp_hash != vfh || vfh_shown >= 2) continue; vfh_shown++; shown = 0; }
                const float* c = (const float*)((const char*)s_d3d.vp_cb_mapped
                    + ((u64)par * MAX_DRAWS + d) * VP_CB_STRIDE);
                int last_nz = -1; float maxabs = 0.0f;
                for (int i = 0; i < RSX_MAX_VERTEX_CONSTANTS * 4; i++) {
                    float a = c[i] < 0 ? -c[i] : c[i];
                    if (a > 1e-9f) last_nz = i;
                    if (a > maxabs) maxabs = a;
                }
                fprintf(mf, "op%03u vs=%d lastNZslot=%d maxabs=%.3f\n",
                        d, r->vs_idx, last_nz / 4, maxabs);
                if (shown == 0) {   /* full non-zero slot dump for the 1st draw */
                    for (int s = 0; s <= last_nz / 4; s++) {
                        const float* v = c + s * 4;
                        if ((v[0]||v[1]||v[2]||v[3]))
                            fprintf(mf, "   c[%3d] = %9.4f %9.4f %9.4f %9.4f\n",
                                    s, v[0], v[1], v[2], v[3]);
                    }
                }
                shown++;
            }
        }
        fclose(mf);
    }

    /* Backbuffer (in PRESENT state at capture time) + every used offscreen RT. */
    snprintf(path, sizeof path, "%s/backbuffer.bmp", dir);
    cap_readback_write(s_d3d.render_targets[fi], S_PW, S_PH,
                       DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_STATE_PRESENT, fi, path);
    for (int i = 0; i < MAX_OFF_RTS; i++) {
        OffRT* r = &s_d3d.off_rt[i];
        if (!r->res || !r->used) continue;
        snprintf(path, sizeof path, "%s/rt_%08X.bmp", dir, r->off);
        cap_readback_write(r->res, r->pw, r->ph, r->dxgi, r->st, fi, path);
    }
    cap_zeta_all(fi, dir);
    printf("[RSXCAP] frame %llu -> %s (%u ops)\n",
           (unsigned long long)s_d3d.frame_count, dir, ndraws);
}

/* Decompile the captured RSX vertex program to HLSL and build the VP PSO
 * (decompiled VS + atlas alpha-test PS). One-shot per program. */
static void compile_vp(void)
{
    extern int rsx_vp_decompile(const uint8_t*, u32, char*, u32);
    const rsx_state* st = s_d3d.current_rsx_state;
    if (!st || st->vp_ucode_bytes < 16 || !s_d3d.vp_root_sig) return;

    static char hlsl[64 * 1024];
    int ni = rsx_vp_decompile(st->vp_ucode, st->vp_ucode_bytes, hlsl, sizeof hlsl);
    /* Does this VP read vp_c[0..3]? Gates the garbage-projection fallback:
     * programs keeping their MVP elsewhere (gcm/cube: c[256..259]) must not
     * have c[0..3] stomped nor the viewport z-lane overridden. */
    s_d3d.vp_uses_c03 = (strstr(hlsl, "vp_c[0]") || strstr(hlsl, "vp_c[1]") ||
                         strstr(hlsl, "vp_c[2]") || strstr(hlsl, "vp_c[3]")) ? 1 : 0;
    if (ni <= 0) { printf("[VP] decompile failed (%d)\n", ni); s_d3d.vp_compiled_bytes = st->vp_ucode_bytes; return; }
    if (getenv("VP_DUMP")) {
        FILE* vf = fopen("vp_dump.hlsl", "w");
        if (vf) { fwrite(hlsl, 1, strlen(hlsl), vf); fclose(vf);
                  printf("[VP] dumped vp_dump.hlsl (%d instrs)\n", ni); }
        printf("[VPRAW] first 3 instrs (%u ucode bytes):\n", st->vp_ucode_bytes);
        for (u32 _q = 0; _q < 48 && _q < st->vp_ucode_bytes; _q += 16)
            printf("[VPRAW]  d0=%02X%02X%02X%02X d1=%02X%02X%02X%02X d2=%02X%02X%02X%02X d3=%02X%02X%02X%02X\n",
                st->vp_ucode[_q+0],st->vp_ucode[_q+1],st->vp_ucode[_q+2],st->vp_ucode[_q+3],
                st->vp_ucode[_q+4],st->vp_ucode[_q+5],st->vp_ucode[_q+6],st->vp_ucode[_q+7],
                st->vp_ucode[_q+8],st->vp_ucode[_q+9],st->vp_ucode[_q+10],st->vp_ucode[_q+11],
                st->vp_ucode[_q+12],st->vp_ucode[_q+13],st->vp_ucode[_q+14],st->vp_ucode[_q+15]);
    }

    /* Pixel shader mirrors dbgfont's FP: sample the atlas coverage at TEXCOORD0
     * (VP output o[7]), alpha-test at 0.5, output the vertex color (o[1]). */
    static const char ps[] =
        "Texture2D tex : register(t0); SamplerState smp : register(s0);\n"
        "struct PSIn{ float4 pos:SV_Position; float4 col0:COLOR0; float4 col1:COLOR1; float4 fog:FOG;\n"
        "  float4 t0:TEXCOORD0; float4 t1:TEXCOORD1; float4 t2:TEXCOORD2; float4 t3:TEXCOORD3;\n"
        "  float4 t4:TEXCOORD4; float4 t5:TEXCOORD5; float4 t6:TEXCOORD6; float4 t7:TEXCOORD7; };\n"
        "float4 main(PSIn i):SV_TARGET{ float cov = tex.Sample(smp, i.t0.xy).r;\n"
        "  if (cov <= 0.5) discard; return float4(i.col0.rgb, 1); }\n";

    ID3DBlob *vb=NULL,*pb=NULL,*e=NULL;
    HRESULT hr = D3DCompile(hlsl, strlen(hlsl), "vp", NULL, NULL, "main", "vs_5_0", 0, 0, &vb, &e);
    if (FAILED(hr)) { printf("[VP] VS compile FAIL: %s\n", e?(const char*)e->lpVtbl->GetBufferPointer(e):"?"); if(e)e->lpVtbl->Release(e); s_d3d.vp_compiled_bytes=st->vp_ucode_bytes; return; }
    hr = D3DCompile(ps, sizeof(ps)-1, "vpps", NULL, NULL, "main", "ps_5_0", 0, 0, &pb, &e);
    if (FAILED(hr)) { printf("[VP] PS compile FAIL: %s\n", e?(const char*)e->lpVtbl->GetBufferPointer(e):"?"); if(e)e->lpVtbl->Release(e); if(vb)vb->lpVtbl->Release(vb); s_d3d.vp_compiled_bytes=st->vp_ucode_bytes; return; }

    /* The decompiled VS declares inputs a0:ATTR0 .. a15:ATTR15 and the HLSL
     * compiler keeps whichever the program body reads. D3D12 requires EVERY VS
     * input to have a matching input-layout element (by semantic name+index),
     * so declare all 16 ATTR slots. (The old single "POSITION" element matched
     * NO VS input once the decompiler switched to ATTR semantics -> PSO failed
     * with E_INVALIDARG for every VP, blanking cellmark's text and vkcube.)
     * The VP path uploads only attrib0 to vp_vb (one float4/vertex), so every
     * slot reads that same float4 at offset 0; attributes other than position
     * therefore alias attrib0 for now (colours/uv wrong until the VP path
     * uploads multiple attributes), but geometry is correct and the PSO is
     * valid. */
    D3D12_INPUT_ELEMENT_DESC il[16];
    for (int _e = 0; _e < 16; _e++) {
        il[_e].SemanticName = "ATTR";
        il[_e].SemanticIndex = _e;
        il[_e].Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
        il[_e].InputSlot = 0;
        /* 256-byte generic VP vertex: every ATTRi is a float4 slot at i*16
         * (read_vp_vertex converts each enabled RSX attrib by type; disabled
         * slots hold (0,0,0,1)). Covers tiny3d (a0/a3/a8), SDK gcm samples
         * (a0/a1/a2), dbgfont -- no aliasing. */
        il[_e].AlignedByteOffset = (UINT)(_e * 16);
        il[_e].InputSlotClass = D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA;
        il[_e].InstanceDataStepRate = 0;
    }
    D3D12_GRAPHICS_PIPELINE_STATE_DESC pd = {0};
    pd.pRootSignature = s_d3d.vp_root_sig;
    pd.VS.pShaderBytecode = vb->lpVtbl->GetBufferPointer(vb); pd.VS.BytecodeLength = vb->lpVtbl->GetBufferSize(vb);
    pd.PS.pShaderBytecode = pb->lpVtbl->GetBufferPointer(pb); pd.PS.BytecodeLength = pb->lpVtbl->GetBufferSize(pb);
    pd.InputLayout.pInputElementDescs = il; pd.InputLayout.NumElements = 16;
    pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    pd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    pd.SampleMask = UINT_MAX;
    pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pd.NumRenderTargets = 1; pd.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
    pd.DSVFormat = DXGI_FORMAT_D24_UNORM_S8_UINT;
    /* Depth test ON (LESS_EQUAL, matching the guest's rsxtiny_DepthTestFunc 515 /
     * CELL_GCM_LEQUAL). Without it the cube's faces drew in submission order and
     * back faces overwrote the front -> you saw through the near face to the
     * darker interior. The depth buffer is bound + cleared to 1.0 each frame. */
    pd.DepthStencilState.DepthEnable = TRUE;
    pd.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
    pd.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_LESS_EQUAL;
    pd.DepthStencilState.StencilEnable = FALSE;
    pd.SampleDesc.Count = 1;
    hr = s_d3d.device->lpVtbl->CreateGraphicsPipelineState(s_d3d.device, &pd, &IID_ID3D12PipelineState, (void**)&s_d3d.pipeline_state_vp);

    /* Second PSO: same VS but a COLOUR-only PS (no texture sample, no alpha
     * discard) for untextured 3D geometry (vkcube's cube). The atlas PS above
     * samples a texture and discards where coverage<=0.5, which blanks any draw
     * with no atlas bound. */
    {
        static const char ps_col[] =
            "struct PSIn{ float4 pos:SV_Position; float4 col0:COLOR0; float4 col1:COLOR1; float4 fog:FOG;\n"
            "  float4 t0:TEXCOORD0; float4 t1:TEXCOORD1; float4 t2:TEXCOORD2; float4 t3:TEXCOORD3;\n"
            "  float4 t4:TEXCOORD4; float4 t5:TEXCOORD5; float4 t6:TEXCOORD6; float4 t7:TEXCOORD7; };\n"
            "float4 main(PSIn i):SV_TARGET{ return float4(i.col0.rgb, 1); }\n";
        ID3DBlob *pcb=NULL,*ec=NULL;
        if (SUCCEEDED(D3DCompile(ps_col, sizeof(ps_col)-1, "vppsc", NULL, NULL,
                                 "main", "ps_5_0", 0, 0, &pcb, &ec)) && pcb) {
            pd.PS.pShaderBytecode = pcb->lpVtbl->GetBufferPointer(pcb);
            pd.PS.BytecodeLength  = pcb->lpVtbl->GetBufferSize(pcb);
            HRESULT hr2 = s_d3d.device->lpVtbl->CreateGraphicsPipelineState(
                s_d3d.device, &pd, &IID_ID3D12PipelineState,
                (void**)&s_d3d.pipeline_state_vp_color);
            printf(SUCCEEDED(hr2) ? "[VP] colour pipeline ready\n"
                                  : "[VP] colour PSO FAIL (0x%08lX)\n", hr2);
            pcb->lpVtbl->Release(pcb);
        }
        if (ec) ec->lpVtbl->Release(ec);
    }
    /* Keep the VS bytecode for guest-FP PSO builds (vp_get_fp_pso); bump the
     * generation so cached FP PSOs built against the old VS are rebuilt. */
    if (s_d3d.vp_vs_blob) s_d3d.vp_vs_blob->lpVtbl->Release(s_d3d.vp_vs_blob);
    s_d3d.vp_vs_blob = vb;
    s_d3d.vp_gen++;
    pb->lpVtbl->Release(pb);
    s_d3d.vp_compiled_bytes = st->vp_ucode_bytes;
    if (SUCCEEDED(hr)) { s_d3d.vp_ready = 1; printf("[VP] pipeline ready (%d instrs)\n", ni); }
    else {
        printf("[VP] PSO creation FAIL (0x%08lX)\n", hr);
        /* Drain the debug layer's message queue to get the EXACT validation
         * reason (E_INVALIDARG is otherwise opaque). One-shot. */
        ID3D12InfoQueue* iq = NULL;
        if (SUCCEEDED(s_d3d.device->lpVtbl->QueryInterface(
                s_d3d.device, &IID_ID3D12InfoQueue, (void**)&iq)) && iq) {
            UINT64 n = iq->lpVtbl->GetNumStoredMessages(iq);
            for (UINT64 mi = 0; mi < n; mi++) {
                SIZE_T len = 0;
                iq->lpVtbl->GetMessage(iq, mi, NULL, &len);
                D3D12_MESSAGE* m = (D3D12_MESSAGE*)malloc(len);
                if (m && SUCCEEDED(iq->lpVtbl->GetMessage(iq, mi, m, &len)))
                    printf("[VP][DBG] %s\n", m->pDescription);
                free(m);
            }
            iq->lpVtbl->Release(iq);
        }
    }
}

/* Build (or fetch) a PSO pairing the current decompiled VS with the guest's
 * FRAGMENT program at fp_addr: read the FP ucode from guest memory, decompile
 * to HLSL (rsx_fp_decompiler), compile, and cache. This replaces the two
 * hardcoded pixel shaders for draws whose FP we can translate -- e.g.
 * gcm/cube's plasma FP `c = tex2D(t0, uv).x; out = (c, 0, c, 1)`. */
#include "rsx_fp_decompiler.h"

/* Disk cache for compiled guest shaders. The first time a fragment or vertex
 * program shows up it is decompiled to HLSL and run through D3DCompile, which
 * froze the game for up to half a second (41 of 43 sub-15 fps dips in a play
 * session). The bytecode is stored under SHADER_CACHE_DIR (default
 * "shadercache") keyed by a hash of the exact HLSL, target and flags, so each
 * program compiles once ever. SHADER_CACHE=0 disables it. */
/* Background shader compiles (SHADER_ASYNC, default on; 0 = compile inline).
 * A program not in the disk cache is handed to a worker thread and
 * cached_compile returns E_PENDING; the draw that needed it is skipped
 * (s_shader_pending) and later draws find the .cso the worker wrote. Without
 * this, a new move or effect froze the game for the 0.1-2 s D3DCompile takes.
 * A compile that fails on the worker is retried inline, so its error is seen. */
typedef struct ShaderJob { struct ShaderJob* next; char* hlsl; size_t len; char target[16]; UINT flags;
                           unsigned long long h; char path[400]; } ShaderJob;
enum { SJ_TAB = 4096 };
static struct { unsigned long long h; int state; } s_sj_tab[SJ_TAB];   /* 1 queued, 2 failed */
static CRITICAL_SECTION s_sj_cs; static HANDLE s_sj_sem; static ShaderJob *s_sj_head, *s_sj_tail;
static int s_shader_pending;   /* the last cached_compile returned E_PENDING */
/* Set around the shader lookups of a draw that must not be skipped: cached_compile then compiles
 * inline (a one-time hitch) instead of returning E_PENDING. See dr_must_wait. */
static int s_shader_sync;
static int* sj_state(unsigned long long h)   /* caller holds s_sj_cs */
{
    for (u32 i = 0; i < SJ_TAB; i++) {
        u32 k = (u32)((h >> 7) + i) & (SJ_TAB - 1);
        if (s_sj_tab[k].h == h) return &s_sj_tab[k].state;
        if (!s_sj_tab[k].h) { s_sj_tab[k].h = h; s_sj_tab[k].state = 0; return &s_sj_tab[k].state; }
    }
    return NULL;
}
static DWORD WINAPI shader_worker(LPVOID arg)
{
    (void)arg;
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    for (;;) {
        WaitForSingleObject(s_sj_sem, INFINITE);
        EnterCriticalSection(&s_sj_cs);
        ShaderJob* j = s_sj_head; if (j) { s_sj_head = j->next; if (!s_sj_head) s_sj_tail = NULL; }
        LeaveCriticalSection(&s_sj_cs);
        if (!j) continue;
        ID3DBlob* b = NULL; ID3DBlob* e = NULL;
        HRESULT hr = D3DCompile(j->hlsl, j->len, "guest_async", NULL, NULL, "main", j->target, j->flags, 0, &b, &e);
        int ok = 0;
        if (SUCCEEDED(hr) && b) {
            char tmp[420]; snprintf(tmp, sizeof tmp, "%s.%lu.tmp", j->path, GetCurrentThreadId());
            FILE* f = fopen(tmp, "wb");
            if (f) { fwrite(b->lpVtbl->GetBufferPointer(b), 1, b->lpVtbl->GetBufferSize(b), f); fclose(f);
                     ok = MoveFileExA(tmp, j->path, MOVEFILE_REPLACE_EXISTING) ? 1 : 0; }
        }
        if (b) b->lpVtbl->Release(b);
        if (e) e->lpVtbl->Release(e);
        EnterCriticalSection(&s_sj_cs);
        { int* st = sj_state(j->h); if (st && !ok) *st = 2; }
        LeaveCriticalSection(&s_sj_cs);
        free(j->hlsl); free(j);
    }
    return 0;
}

/* Shader preload (SHADER_PRELOAD=1 = on; OFF by default: measured 2026-11-10 on a second play of mission 05
 * with a filled cache, it changed nothing -- shader compiles inside hitches were already 0 ms, pipeline
 * creation 0.13-0.15 s over a whole run -- and reading ~6800 files took 35 s in the background):
 * at start a background thread reads every compiled shader
 * already in the cache folder into memory, so the first use of each in a session is a memory copy
 * instead of opening a file (thousands of small files: each open costs, more with a virus scanner
 * looking). Shaders new to the cache still compile on first use -- nothing can preload those. */
typedef struct { unsigned long long h; void* p; u32 n; } CsoEnt;
static CsoEnt* s_cso; static u32 s_cso_mask; static volatile LONG s_cso_ready; static char s_cso_dir[260];
static DWORD WINAPI cso_preload_thread(LPVOID arg)
{
    (void)arg;
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    const double t0 = perf_now();
    char pat[300]; snprintf(pat, sizeof pat, "%s/*.cso", s_cso_dir);
    WIN32_FIND_DATAA fd; u32 count = 0;
    HANDLE fh = FindFirstFileA(pat, &fd);
    if (fh == INVALID_HANDLE_VALUE) return 0;
    do count++; while (FindNextFileA(fh, &fd));
    FindClose(fh);
    u32 cap = 1024; while (cap < count * 2u) cap <<= 1;
    CsoEnt* t = (CsoEnt*)calloc(cap, sizeof *t);
    if (!t) return 0;
    u32 loaded = 0; unsigned long long bytes = 0;
    fh = FindFirstFileA(pat, &fd);
    if (fh != INVALID_HANDLE_VALUE) {
        do {
            if (strlen(fd.cFileName) != 20 || fd.nFileSizeHigh || !fd.nFileSizeLow || fd.nFileSizeLow > (16u << 20)) continue;
            char* endp = NULL; const unsigned long long h = _strtoui64(fd.cFileName, &endp, 16);
            if (endp != fd.cFileName + 16 || !h) continue;
            char path[400]; snprintf(path, sizeof path, "%s/%s", s_cso_dir, fd.cFileName);
            FILE* f = fopen(path, "rb"); if (!f) continue;
            void* buf = malloc(fd.nFileSizeLow);
            const size_t got = buf ? fread(buf, 1, fd.nFileSizeLow, f) : 0;
            fclose(f);
            if (got != fd.nFileSizeLow) { free(buf); continue; }
            u32 k = (u32)(h ^ (h >> 29)) & (cap - 1);
            while (t[k].h) k = (k + 1) & (cap - 1);
            t[k].h = h; t[k].p = buf; t[k].n = fd.nFileSizeLow;
            loaded++; bytes += fd.nFileSizeLow;
        } while (FindNextFileA(fh, &fd));
        FindClose(fh);
    }
    s_cso = t; s_cso_mask = cap - 1;
    MemoryBarrier();
    InterlockedExchange(&s_cso_ready, 1);
    printf("[SHADERS] preloaded %u compiled shaders (%.1f MB) in %.0f ms%c", loaded, bytes / 1048576.0, (perf_now() - t0) * 1000.0, 10);
    return 0;
}
static void cso_preload_start(void)
{
    const char* e = getenv("SHADER_PRELOAD"); if (!e || *e == '0') return;
    const char* e0 = getenv("SHADER_CACHE"); if (e0 && *e0 == '0') return;
    const char* d = getenv("SHADER_CACHE_DIR");
    snprintf(s_cso_dir, sizeof s_cso_dir, "%s", (d && *d) ? d : "shadercache");
    HANDLE th = CreateThread(NULL, 0, cso_preload_thread, NULL, 0, NULL);
    if (th) CloseHandle(th);
}
static int cso_lookup(unsigned long long h, ID3DBlob** out)
{
    if (!s_cso_ready) return 0;
    u32 k = (u32)(h ^ (h >> 29)) & s_cso_mask;
    while (s_cso[k].h) {
        if (s_cso[k].h == h) {
            if (FAILED(D3DCreateBlob((SIZE_T)s_cso[k].n, out)) || !*out) return 0;
            memcpy((*out)->lpVtbl->GetBufferPointer(*out), s_cso[k].p, s_cso[k].n);
            return 1;
        }
        k = (k + 1) & s_cso_mask;
    }
    return 0;
}
static HRESULT cached_compile(const char* hlsl, size_t len, const char* name, const char* target,
                              UINT flags, ID3DBlob** out, ID3DBlob** err)
{
    s_shader_pending = 0;
    static int on = -1; static char dir[260];
    if (on < 0) {
        const char* e = getenv("SHADER_CACHE"); on = !(e && *e == '0');
        const char* d = getenv("SHADER_CACHE_DIR");
        snprintf(dir, sizeof dir, "%s", (d && *d) ? d : "shadercache");
        if (on) CreateDirectoryA(dir, NULL);
    }
    unsigned long long h = 1469598103934665603ull;
    for (size_t i = 0; i < len; i++) { h ^= (unsigned char)hlsl[i]; h *= 1099511628211ull; }
    for (const char* t = target; *t; t++) { h ^= (unsigned char)*t; h *= 1099511628211ull; }
    h ^= flags; h *= 1099511628211ull;
    char path[400];
    snprintf(path, sizeof path, "%s/%016llx.cso", dir, h);
    if (on && cso_lookup(h, out)) { if (err) *err = NULL; return S_OK; }
    if (on) {
        FILE* f = fopen(path, "rb");
        if (f) {
            fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
            if (n > 0 && SUCCEEDED(D3DCreateBlob((SIZE_T)n, out)) && *out) {
                size_t got = fread((*out)->lpVtbl->GetBufferPointer(*out), 1, (size_t)n, f);
                fclose(f);
                if (got == (size_t)n) { if (err) *err = NULL; return S_OK; }
                (*out)->lpVtbl->Release(*out); *out = NULL;
            } else fclose(f);
        }
    }
    { static int as = -1;
      if (as < 0) { const char* e = getenv("SHADER_ASYNC"); as = (on && !(e && *e == '0')) ? 1 : 0;
          if (as) { InitializeCriticalSection(&s_sj_cs); s_sj_sem = CreateSemaphoreW(NULL, 0, 1 << 20, NULL);
                    /* SHADER_THREADS=<n>: compile workers. Default: half the CPU threads, 2..6, below
                     * normal priority so a first play's shader compiles don't take time from the game. */
                    SYSTEM_INFO si; GetSystemInfo(&si);
                    int nt = (int)si.dwNumberOfProcessors / 2;
                    { const char* t = getenv("SHADER_THREADS"); if (t && atoi(t) > 0) nt = atoi(t); }
                    if (nt < 2) nt = 2;
                    if (nt > 6 && !getenv("SHADER_THREADS")) nt = 6;
                    for (int i = 0; i < nt; i++) {
                        HANDLE th = CreateThread(NULL, 0, shader_worker, NULL, 0, NULL);
                        if (th) { SetThreadPriority(th, THREAD_PRIORITY_BELOW_NORMAL); CloseHandle(th); }
                    }
                    printf("[D3D12] %d shader compile threads%c", nt, 10); } }
      if (as && !s_shader_sync) {
          EnterCriticalSection(&s_sj_cs);
          int* st = sj_state(h); int state = st ? *st : 2;
          if (state == 0) {
              ShaderJob* j = (ShaderJob*)calloc(1, sizeof *j);
              j->hlsl = (char*)malloc(len); memcpy(j->hlsl, hlsl, len); j->len = len;
              snprintf(j->target, sizeof j->target, "%s", target); j->flags = flags; j->h = h;
              snprintf(j->path, sizeof j->path, "%s", path);
              if (s_sj_tail) s_sj_tail->next = j; else s_sj_head = j;
              s_sj_tail = j; *st = 1;
              ReleaseSemaphore(s_sj_sem, 1, NULL);
          }
          LeaveCriticalSection(&s_sj_cs);
          if (state != 2) { *out = NULL; if (err) *err = NULL; s_shader_pending = 1; return E_PENDING; }
      } }
    const double cc_t0 = perf_on() ? perf_now() : 0.0;
    HRESULT hr = D3DCompile(hlsl, len, name, NULL, NULL, "main", target, flags, 0, out, err);
    if (cc_t0 > 0.0) s_perf_cc += perf_now() - cc_t0;
    /* SHADER_SLOWDUMP=<dir>: write the HLSL of every compile slower than 100 ms
     * (needs PERF=1) as <dir>/<hash>_<ms>.<target>.hlsl, for offline timing. */
    { static const char* sd = (const char*)1;
      if (sd == (const char*)1) sd = getenv("SHADER_SLOWDUMP");
      if (sd && cc_t0 > 0.0) { const double ms = (perf_now() - cc_t0) * 1000.0;
          if (ms > 100.0) { char sp[400]; snprintf(sp, sizeof sp, "%s/%016llx_%d.%s.hlsl", sd, h, (int)ms, target);
              FILE* f = fopen(sp, "wb"); if (f) { fwrite(hlsl, 1, len, f); fclose(f); } } } }
    if (on && SUCCEEDED(hr) && *out) {
        char tmp[420]; snprintf(tmp, sizeof tmp, "%s.%lu.tmp", path, GetCurrentThreadId());
        FILE* f = fopen(tmp, "wb");
        if (f) {
            fwrite((*out)->lpVtbl->GetBufferPointer(*out), 1, (*out)->lpVtbl->GetBufferSize(*out), f);
            fclose(f);
            MoveFileExA(tmp, path, MOVEFILE_REPLACE_EXISTING);
        }
    }
    return hr;
}

/* Hash + compile the CURRENT rsx_state vertex program into the VS cache;
 * returns the cache slot (or -1). Called at draw-record time so each draw
 * carries the VP that was loaded when it was submitted. */
static u32 vp_hash_ucode(const u8* p, u32 n)
{
    u32 h = 2166136261u;
    for (u32 i = 0; i < n; i++) { h ^= p[i]; h *= 16777619u; }
    return h ? h : 1u;
}

static int vp_get_vs(const rsx_state* st)
{
    extern int rsx_vp_decompile(const uint8_t*, u32, char*, u32);
    if (!st || st->vp_ucode_bytes < 16) return -1;
    /* Start at the instruction SET_TRANSFORM_PROGRAM_START selects, not at 0.
     * The microcode store holds every resident program -- this title keeps its
     * scene, fluid, caustics and droplet programs in it at once -- so
     * decompiling from 0 ran the scene's transform for every draw. That is why
     * the fluid's 114300 vertices rasterized nothing: they were being pushed
     * through the wrong program.
     * VP_START_OFF=1 restores the old always-from-zero behaviour. */
    u32 vstart = 0;
    { static int off = -1; if (off < 0) off = getenv("VP_START_OFF") ? 1 : 0;
      if (!off) vstart = st->transform_program_start * 16u; }
    if (vstart >= st->vp_ucode_bytes) vstart = 0;
    const u8* vuc = st->vp_ucode + vstart;
    u32 vlen = st->vp_ucode_bytes - vstart;
    /* Hash the program's own bytes, up to its end bit, not everything behind it in the store (as the Metal
     * backend does). A title that keeps several programs resident and uploads another one behind the program it
     * draws with changed that hash on every upload, so nearly every draw missed the cache and ran D3DCompile. */
    { extern u32 rsx_vp_program_size_instrs(const u8*, u32);
      const u32 instrs = rsx_vp_program_size_instrs(vuc, vlen);
      if (instrs) vlen = instrs * 16u; }
    u32 hash = vp_hash_ucode(vuc, vlen);
    for (int i = 0; i < s_d3d.vp_vs_n; i++)
        if (s_d3d.vp_vs[i].hash == hash) return i;

    static char hlsl[262144];
    int ni = rsx_vp_decompile(vuc, vlen, hlsl, sizeof hlsl);
    if (ni <= 0) return -1;

    /* VTX_RAW: decode the guest's own vertex bytes here instead of on the CPU.
     * The per-draw b0 gains a table: rsx_vfmt[i] = (byte offset in the packed
     * vertex, RSX type, components, enabled), rsx_vdef[i] = the constant
     * attribute value, rsx_vraw = (on, first slot, byte base, pitch). With
     * rsx_vraw.x == 0 the input-layout attributes are used as before. */
    { static const char cbo[] = "    float4 vp_posoffset;\n};\n";
      static const char cbn[] =
        "    float4 vp_posoffset;\n"
        "    uint4 rsx_vfmt[16];\n"
        "    float4 rsx_vdef[16];\n"
        "    uint4 rsx_vraw;\n"
        "};\n"
        "ByteAddressBuffer rsx_raw : register(t20);\n"
        "uint rsx_ld(uint a) { uint b = a & ~3u, sh = (a & 3u) * 8u; uint w0 = rsx_raw.Load(b);\n"
        "  if (sh == 0u) return w0; uint w1 = rsx_raw.Load(b + 4u); return (w0 >> sh) | (w1 << (32u - sh)); }\n"
        "uint rsx_bs32(uint x) { return (x >> 24) | ((x >> 8) & 0xFF00u) | ((x << 8) & 0xFF0000u) | (x << 24); }\n"
        "uint rsx_h16(uint w, uint k) { uint b0 = (w >> (k * 16u)) & 0xFFu, b1 = (w >> (k * 16u + 8u)) & 0xFFu; return (b0 << 8) | b1; }\n"
        "float4 rsx_fetch(uint i, uint vid) {\n"
        "  uint4 f = rsx_vfmt[i]; float4 r = rsx_vdef[i];\n"
        "  if (f.w == 0u) return r;\n"
        "  uint a = min(rsx_vraw.z + (vid - rsx_vraw.y) * rsx_vraw.w + f.x, 134217600u); uint t = f.y, n = f.z;\n"
        "  float c[4] = { r.x, r.y, r.z, r.w };\n"
        "  if (t == 2u) { [loop] for (uint k = 0; k < 4u; k++) if (k < n) c[k] = asfloat(rsx_bs32(rsx_ld(a + k * 4u))); }\n"
        "  else if (t == 3u || t == 1u || t == 5u) { uint w0 = rsx_ld(a), w1 = rsx_ld(a + 4u);\n"
        "    uint h[4] = { rsx_h16(w0, 0u), rsx_h16(w0, 1u), rsx_h16(w1, 0u), rsx_h16(w1, 1u) };\n"
        "    [loop] for (uint k = 0; k < 4u; k++) if (k < n) {\n"
        "      if (t == 3u) c[k] = f16tof32(h[k]);\n"
        "      else { int sv = (int)(h[k] << 16) >> 16; c[k] = (t == 1u) ? (float)sv / 32767.0 : (float)sv; } } }\n"
        "  else if (t == 4u || t == 7u) { uint w = rsx_ld(a);\n"
        "    [loop] for (uint k = 0; k < 4u; k++) if (k < n) { float b = (float)((w >> (k * 8u)) & 0xFFu); c[k] = (t == 4u) ? b / 255.0 : b; } }\n"
        "  else if (t == 6u) { uint v = rsx_bs32(rsx_ld(a)); int x = (int)(v << 21) >> 21, y = (int)(v << 10) >> 21, z = (int)v >> 22;\n"
        "    c[0] = (float)x / 1023.0; c[1] = (float)y / 1023.0; c[2] = (float)z / 511.0; c[3] = 1.0; }\n"
        "  return float4(c[0], c[1], c[2], c[3]);\n"
        "}\n";
      char* at = strstr(hlsl, cbo);
      size_t tail = at ? strlen(at + sizeof(cbo) - 1) + 1 : 0;
      int ok = at && (size_t)(at - hlsl) + sizeof(cbn) - 1 + tail <= sizeof(hlsl) - 512;
      if (ok) {
          memmove(at + sizeof(cbn) - 1, at + sizeof(cbo) - 1, tail);
          memcpy(at, cbn, sizeof(cbn) - 1);
          /* SV_VertexID: reuse the compact form's own when it has one. */
          const char* vid = "input.rsx_vid";
          if (strstr(hlsl, "vertex_id:SV_VertexID")) vid = "input.vertex_id";
          else {
              static const char so[] = "struct VSInput {\n";
              static const char sn[] = "struct VSInput {\n    uint rsx_vid:SV_VertexID;\n";
              char* sa = strstr(hlsl, so);
              if (sa) { size_t t2 = strlen(sa + sizeof(so) - 1) + 1;
                        memmove(sa + sizeof(sn) - 1, sa + sizeof(so) - 1, t2);
                        memcpy(sa, sn, sizeof(sn) - 1); }
          }
          static const char fo[] = "    float4 r[32]; float4 o[16];";
          /* Fetch only the attributes the program reads, in one loop over a
           * bit mask: unrolling all 16 inlined rsx_fetch 16 times and made
           * every VS take ~1 s in D3DCompile (the multi-second stutter when a
           * new move/effect first appears); this is ~6x faster to compile. */
          char* fa = strstr(hlsl, fo);
          u32 used = 0;
          for (const char* q = fa ? fa : hlsl; (q = strstr(q, "v[")) != NULL; q += 2) {
              if (q > hlsl && (isalnum((unsigned char)q[-1]) || q[-1] == '_')) continue;
              if (!isdigit((unsigned char)q[2])) { used = 0xFFFFu; break; }   /* indexed: fetch all */
              int idx = atoi(q + 2); if (idx >= 0 && idx < 16) used |= 1u << idx;
          }
          char fn[260];
          snprintf(fn, sizeof fn, "    if (rsx_vraw.x != 0u) { uint _rm = %uu; [loop] while (_rm != 0u) {"
                   " uint _ra = firstbitlow(_rm); _rm &= _rm - 1u; v[_ra] = rsx_fetch(_ra, %s); } }%c", used, vid, 10);
          if (fa) { size_t t3 = strlen(fa) + 1, fl = strlen(fn);
                    memmove(fa + fl, fa, t3); memcpy(fa, fn, fl); }
      } }
    { const char* vd = getenv("BOZ_VPDUMP_DIR");   /* BoZ: every compiled VP, by hash */
      if (vd && *vd) { char pth[400]; snprintf(pth, sizeof pth, "%s/vp_%08X.hlsl", vd, hash);
        FILE* f = fopen(pth, "w"); if (f) { fprintf(f, "/* %d instrs */%c%s%c", ni, 10, hlsl, 10); fclose(f); } } }
    if (getenv("VP_DUMP")) { static int _d=0; if (_d++ < 4) {
        FILE* f = fopen("vp2_dump.hlsl", _d==1 ? "w" : "a");
        if (f) { fprintf(f, "/* per-draw VS hash pending, %d instrs */%s%s", ni, hlsl, "\n"); fclose(f); } } }
    /* RSX_DBG_VP=<hex tex0 offset>: write the vertex program belonging to the draws
     * that bind that texture. vp2_dump.hlsl holds whichever four programs were
     * compiled first, which need not include the one under investigation -- and
     * reading the wrong program sends you chasing the wrong constants. */
    { static const char* dp = (const char*)1; static u32 wantp = 0; static int done = 0;
      if (dp == (const char*)1) { dp = getenv("RSX_DBG_VP");
                                  wantp = dp ? (u32)strtoul(dp, NULL, 16) : 0; }
      if (wantp && !done && s_d3d.cur_texs[0].raw == wantp) {
          done = 1;
          FILE* f = fopen("duck_vp.hlsl", "w");
          if (f) { fprintf(f, "/* duck VP, %d instrs, tex0=0x%X */%s", ni, wantp, hlsl);
                   fclose(f); }
          fprintf(stderr, "[DUCKVP] wrote duck_vp.hlsl (%d instrs)%c", ni, 10);
      } }
    /* VP_BYPASS=1: replace the guest transform with a direct map of attribute 0
     * into clip space. If geometry appears with this on, everything from the
     * input layout through raster/depth/present is sound and the fault is the
     * transform (constants or the decompiled program); if it stays blank, the
     * fault is upstream of the shader -- the attribute binding itself. Patched
     * in place, space-padded to the original length so offsets stay valid. */
    /* VP_W_ONE=1: keep the guest transform but force the clip-space w to 1.
     * Different from VP_BYPASS, which replaces the whole position: this tests
     * only the hypothesis that w is wrong. This title's VP ends
     *   { float4 _v = (float4)((vp_c[467]).xxxx); o[0].w = _v.w; }
     * with c467 = (-1, 1, 0, 0), so w = -1 and the clipper discards every
     * vertex. Patched in place, space-padded so offsets stay valid. */
    if (getenv("VP_W_ONE")) {
        static const char anchor[] = "o[0].w = _v.w;";
        static const char repl[]   = "o[0].w = 1.0;";
        char* at = hlsl;
        while ((at = strstr(at, anchor)) != NULL) {
            size_t n = sizeof(anchor) - 1, m = sizeof(repl) - 1;
            memcpy(at, repl, m);
            memset(at + m, ' ', n - m);
            at += n;
        }
    }
    if (getenv("VP_BYPASS")) {
        static const char anchor[] =
            "Out.pos = float4(_p.xyz * vp_posscale.xyz + _p.w * vp_posoffset.xyz, _p.w);";
        static const char repl[] = "Out.pos = float4(v[0].xy * 0.5, 0.5, 1.0);";
        char* at = hlsl;
        while ((at = strstr(at, anchor)) != NULL) {
            size_t n = sizeof(anchor) - 1, m = sizeof(repl) - 1;
            memcpy(at, repl, m);
            memset(at + m, ' ', n - m);
            at += n;
        }
    }
    /* Position invariance. BoZ draws each object twice -- a depth prepass that
     * writes a fog colour, then the shaded pass at LEQUAL -- with two different
     * vertex programs. The RSX gives both bit-identical positions; compiled as
     * separate HLSL the optimiser reassociated/fused them differently, the
     * silhouettes moved by a fraction of a pixel and the prepass colour showed
     * as thin light lines along every edge. precise + IEEE strictness keep the
     * guest's operation order. VP_IMPRECISE=1 = old. */
    UINT vflags = 0;
    if (!getenv("VP_IMPRECISE")) {
        static const char fr[] = "    float4 r[32]; float4 o[16];";
        static const char to[] = "    precise float4 r[32]; precise float4 o[16];";
        char* at = strstr(hlsl, fr);
        size_t tail = at ? strlen(at + sizeof(fr) - 1) + 1 : 0;
        if (at && (size_t)(at - hlsl) + sizeof(to) - 1 + tail <= sizeof(hlsl)) {
            memmove(at + sizeof(to) - 1, at + sizeof(fr) - 1, tail);
            memcpy(at, to, sizeof(to) - 1);
        }
        vflags = D3DCOMPILE_IEEE_STRICTNESS;
    }
    ID3DBlob* vb = NULL; ID3DBlob* e = NULL;
    HRESULT hr = cached_compile(hlsl, strlen(hlsl), "guest_vp2", "vs_5_0", vflags, &vb, &e);
    /* The first failing VS and its compiler message, once. */
    if (hr == E_PENDING) return -1;   /* compiling in the background (cached_compile) */
    if (FAILED(hr) || !vb) { static int dumped = 0;
        if (!dumped++) { FILE* f = fopen("vpfail.hlsl", "w");
            if (f) { if (e) fprintf(f, "/* %s */%c", (const char*)e->lpVtbl->GetBufferPointer(e), 10);
                     fputs(hlsl, f); fclose(f); } } }
    if (e) e->lpVtbl->Release(e);
    if (FAILED(hr) || !vb) {
        static int _e=0; if (_e++<4) printf("[VP] per-draw VS compile FAIL (hash=0x%08X)\n", hash);
        return -1;
    }
    int slot;
    if (s_d3d.vp_vs_n < VP_VS_CACHE) slot = s_d3d.vp_vs_n++;
    else {  /* evict slot 0 */
        if (s_d3d.vp_vs[0].vs) s_d3d.vp_vs[0].vs->lpVtbl->Release(s_d3d.vp_vs[0].vs);
        memmove(&s_d3d.vp_vs[0], &s_d3d.vp_vs[1], sizeof(VPVSEntry)*(VP_VS_CACHE-1));
        slot = VP_VS_CACHE - 1;
    }
    s_d3d.vp_vs[slot].hash = hash;
    s_d3d.vp_vs[slot].vs   = vb;
    s_d3d.vp_vs[slot].uses_c03 =
        (strstr(hlsl, "vp_c[0]") || strstr(hlsl, "vp_c[1]") ||
         strstr(hlsl, "vp_c[2]") || strstr(hlsl, "vp_c[3]")) ? 1 : 0;
    vp_const_use(hlsl, s_d3d.vp_vs[slot].cuse, &s_d3d.vp_vs[slot].cidx);
    { static int _n=0; if (_n++<6) printf("[VP] per-draw VS cached (hash=0x%08X, %d instrs, slot %d)\n", hash, ni, slot); }
    /* Build the base VP pipeline here if it does not exist yet. render_frame's
     * trigger reads s_d3d.current_rsx_state, which by frame end no longer has
     * the microcode -- so for a title that only ever compiles per-draw VS the
     * base pipeline was never built, s_d3d.vp_ready stayed 0, and the VP draw
     * pass it gates dropped every recorded is_vp draw. Here we are at RECORD
     * time with a live state that definitely has microcode. */
    if (!s_d3d.vp_ready && st && st->vp_ucode_bytes >= 16) {
        const rsx_state* prev = s_d3d.current_rsx_state;
        s_d3d.current_rsx_state = st;
        compile_vp();
        s_d3d.current_rsx_state = prev;
    }
    return slot;
}

/* --- Guest blend state -> packed PSO key ----------------------------------
 * RSX blend factors/equation carry GL enums; each SFACTOR/DFACTOR/EQUATION
 * word packs (alpha<<16)|colour. The key packs D3D12 enums so the PSO cache
 * distinguishes real blend modes: bit0 enable, [5:1] srcC, [10:6] dstC,
 * [15:11] srcA, [20:16] dstA, [23:21] opC, [26:24] opA. DeferredShading's
 * light accumulation is additive (ONE,ONE) -- the old hardcoded straight-
 * alpha PSO turned each light pass into a screen-blanking flash. */
static u8 gl_blend_factor_d3d(u32 f, int is_alpha)
{
    switch (f & 0xFFFF) {
    case 0x0000: return D3D12_BLEND_ZERO;
    case 0x0001: return D3D12_BLEND_ONE;
    case 0x0300: return is_alpha ? D3D12_BLEND_SRC_ALPHA     : D3D12_BLEND_SRC_COLOR;
    case 0x0301: return is_alpha ? D3D12_BLEND_INV_SRC_ALPHA : D3D12_BLEND_INV_SRC_COLOR;
    case 0x0302: return D3D12_BLEND_SRC_ALPHA;
    case 0x0303: return D3D12_BLEND_INV_SRC_ALPHA;
    case 0x0304: return D3D12_BLEND_DEST_ALPHA;
    case 0x0305: return D3D12_BLEND_INV_DEST_ALPHA;
    case 0x0306: return is_alpha ? D3D12_BLEND_DEST_ALPHA     : D3D12_BLEND_DEST_COLOR;
    case 0x0307: return is_alpha ? D3D12_BLEND_INV_DEST_ALPHA : D3D12_BLEND_INV_DEST_COLOR;
    case 0x0308: return D3D12_BLEND_SRC_ALPHA_SAT;
    case 0x8001: return D3D12_BLEND_BLEND_FACTOR;       /* CONSTANT_COLOR   */
    case 0x8002: return D3D12_BLEND_INV_BLEND_FACTOR;
    case 0x8003: return D3D12_BLEND_BLEND_FACTOR;       /* CONSTANT_ALPHA ~ */
    case 0x8004: return D3D12_BLEND_INV_BLEND_FACTOR;
    default:     return D3D12_BLEND_ONE;
    }
}
static u8 gl_blend_op_d3d(u32 e)
{
    switch (e & 0xFFFF) {
    case 0x8007: return D3D12_BLEND_OP_MIN;
    case 0x8008: return D3D12_BLEND_OP_MAX;
    case 0x800A: return D3D12_BLEND_OP_SUBTRACT;
    case 0x800B: return D3D12_BLEND_OP_REV_SUBTRACT;
    default:     return D3D12_BLEND_OP_ADD;   /* 0x8006 FUNC_ADD / unset */
    }
}
/* Pack the guest's face-culling state for the PSO key.
 * bit0 = cull enabled, bit1 = cull FRONT (else BACK), bit2 = front face is CCW.
 * RSX/GL enums: CULL_FACE FRONT=0x0404 BACK=0x0405 FRONT_AND_BACK=0x0408;
 * FRONT_FACE CW=0x0900 CCW=0x0901. rsx_commands seeds cull_face/front_face with
 * plain 1/0 before any register arrives, so treat those defaults as BACK/CW. */
/* Raster key: cull bits 0-2, then the guest depth state (it lives here so it
 * reaches the pipeline key without widening every signature):
 *   bit 8 depth test, bit 9 depth write, bits 12-14 compare (NV4097 func & 7:
 *   NEVER LESS EQUAL LEQUAL GREATER NOTEQUAL GEQUAL ALWAYS). */
static long g_depthtrace_frame = -1;   /* DEPTHTRACE(_GATE): first traced frame */
static u32 rsx_cull_key(const rsx_state* st)
{
    if (!st) return 0;
    u32 k = 0;
    if (st->cull_face_enable) {
        k = 1u;
        if (st->cull_face == 0x0404u || st->cull_face == 0x0408u) k |= 2u;  /* FRONT */
        if (st->front_face == 0x0901u) k |= 4u;                             /* CCW */
    }
    if (st->depth_test_enable) k |= 1u << 8;
    if (st->depth_mask)        k |= 1u << 9;
    k |= (st->depth_func & 7u) << 12;
    { static int pd = -1; if (pd < 0) pd = getenv("POLYDBG") ? 1 : 0;   /* each distinct polygon offset once */
      if (pd) { static u32 seen[64]; static int ns = 0;
          u32 sb, sf; memcpy(&sb, &st->poly_offset_bias, 4); memcpy(&sf, &st->poly_offset_scale, 4);
          u32 sig = sb ^ (sf * 31u) ^ (u32)st->poly_offset_fill ^ (st->surface_zeta_offset >> 8);
          int f = 0; for (int i = 0; i < ns; i++) if (seen[i] == sig) f = 1;
          if (!f && ns < 64) { seen[ns++] = sig;
              fprintf(stderr, "[POLYDBG] fill=%d scale=%g bias=%g zeta=0x%X fp=0x%X depth_fmt=%u\n",
                      st->poly_offset_fill, st->poly_offset_scale, st->poly_offset_bias,
                      st->surface_zeta_offset, st->shader_program, (st->surface_format >> 5) & 7u); } } }
    /* Polygon offset (shadow-map depth bias): bit 15 enable, bits 16-23 bias
     * (units, int8), bits 24-31 slope factor x8 (int8). POLY_OFFSET_OFF=1 = old. */
    { static int po = -1; if (po < 0) po = getenv("POLY_OFFSET_OFF") ? 0 : 1;
      if (po && st->poly_offset_fill &&
          (st->poly_offset_bias != 0.0f || st->poly_offset_scale != 0.0f)) {
          float b = st->poly_offset_bias, f = st->poly_offset_scale * 8.0f;
          int bi = (int)(b < 0 ? b - 0.5f : b + 0.5f), fi = (int)(f < 0 ? f - 0.5f : f + 0.5f);
          if (bi > 127) bi = 127; if (bi < -128) bi = -128;
          if (fi > 127) fi = 127; if (fi < -128) fi = -128;
          k |= (1u << 15) | ((u32)(bi & 0xFF) << 16) | ((u32)(fi & 0xFF) << 24);
      } }
    /* DEPTHTRACE=<frame>: every draw's depth setup during frames
     * [<frame>, <frame>+1], in order. */
    { static long tf = -2; if (tf == -2) { const char* e = getenv("DEPTHTRACE"); tf = e ? atol(e) : -1; g_depthtrace_frame = tf; }
      /* DEPTHTRACE_GATE=<file>: trace the two frames after <file> appears. */
      { static const char* g = (const char*)1; static u64 lastf = ~0ull;
        if (g == (const char*)1) g = getenv("DEPTHTRACE_GATE");
        if (g && lastf != s_d3d.frame_count) { lastf = s_d3d.frame_count;
            FILE* gf = fopen(g, "rb");
            if (gf) { fclose(gf); remove(g); tf = (long)s_d3d.frame_count + 1;
                      g_depthtrace_frame = tf; } } }
      if (tf >= 0 && (long)s_d3d.frame_count >= tf && (long)s_d3d.frame_count <= tf + 1)
          fprintf(stderr, "[ZT] f=%llu draw zeta=0x%X rt=0x%X test=%d write=%d func=0x%X ctl=0x%X fp=0x%X\n",
                  (unsigned long long)s_d3d.frame_count, st->surface_zeta_offset, st->surface_color_offset[0],
                  st->depth_test_enable, st->depth_mask, st->depth_func, st->shader_control, st->shader_program); }
    /* DEPTHDBG=1: each distinct depth setup, once (zeta, test, write, func,
     * viewport z scale/offset). */
    { static int on = -1; if (on < 0) on = getenv("DEPTHDBG") ? 1 : 0;
      if (on) { static u32 seen[64]; static int ns = 0;
        u32 sig = (st->surface_zeta_offset >> 12) ^ (k << 20) ^ (u32)(st->viewport_scale[2] * 1000.0f)
                  ^ ((u32)(st->viewport_offset[2] * 1000.0f) << 8);
        int f = 0; for (int i = 0; i < ns; i++) if (seen[i] == sig) f = 1;
        if (!f && ns < 64) { seen[ns++] = sig;
          fprintf(stderr, "[DEPTHDBG] zeta=0x%X test=%d write=%d func=0x%X vpz=%g+%g surf=0x%X\n",
                  st->surface_zeta_offset, st->depth_test_enable, st->depth_mask, st->depth_func,
                  st->viewport_scale[2], st->viewport_offset[2], st->surface_format); } } }
    return k;
}

/* Stencil key: bit0 enable, bits1-3 func (NV4097 0x200+n & 7: NEVER..ALWAYS),
 * bits4-6/7-9/10-12 fail/zfail/zpass op code (rsx_stencil_op), bits16-23 read
 * mask, 24-31 write mask. 0 = stencil off. The reference value is dynamic
 * (dr->stencil_ref). BoZ's menus mask scrolling lists with it (the character
 * grid spilled over its info panel). Back-face (two-sided) state is not
 * modelled: the front state serves both faces. STENCIL_OFF=1 = old. */
/* Per-surface depth buffers. The guest has one depth surface per pass
 * (scene, UI masks, effects); one shared D3D12 depth buffer made every
 * pass's depth clear wipe the others -- BoZ clears its mask surfaces to 0,
 * which blacked out the 3D scene once guest Z clears were honoured, and
 * the old "wipe on every target switch" lost scene depth (trees through
 * mountains, units through walls). Keyed by the zeta offset; ZETA_MAX
 * buffers, least recently used one recycled (cleared to 1.0), never freed
 * mid-frame. Offset 0 / ZETA_SHARED=1 = the old shared buffer. */
/* Each buffer is sized to its guest surface and created typeless
 * (R24G8), so it can also be SAMPLED: BoZ reads its depth surfaces back as
 * A8R8G8B8 textures -- the half-res depth for effects (0x3830000 ->
 * 0x3C00000), soft-particle fades, the 3072x1024 shadow map (0xBE0000). Those
 * reads used to see the never-written guest memory (zeros): every ki blast,
 * beam and aura failed its depth test (invisible) and shadows broke.
 * rd = the buffer is in the read state (SRV + read-only DSV). */
typedef struct { u32 off, w, h; ID3D12Resource* res; u64 last; int rd; int rs; } ZetaSlot;   /* rs: render scale it was made at */
static ZetaSlot s_zeta[ZETA_MAX];
static struct { ID3D12Resource* res; u64 frame; } s_zeta_grave[32];
static int zeta_shared(void)
{
    static int shared = -1; if (shared < 0) shared = getenv("ZETA_SHARED") ? 1 : 0;
    return shared;
}
static int zeta_tex_on(void)    /* ZETA_TEX_OFF=1: depth surfaces read guest memory (old) */
{
    static int on = -1; if (on < 0) on = getenv("ZETA_TEX_OFF") ? 0 : 1;
    return on && !zeta_shared();
}
static int zeta_find(u32 off)
{
    if (!off) return -1;
    for (int i = 0; i < ZETA_MAX; i++)
        if (s_zeta[i].res && s_zeta[i].off == off) return i;
    return -1;
}
static void zeta_state(int i, int rd)
{
    if (i < 0 || !s_zeta[i].res || s_zeta[i].rd == rd) return;
    const D3D12_RESOURCE_STATES R = D3D12_RESOURCE_STATE_DEPTH_READ
        | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    D3D12_RESOURCE_BARRIER b = {0};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = s_zeta[i].res;
    b.Transition.StateBefore = rd ? D3D12_RESOURCE_STATE_DEPTH_WRITE : R;
    b.Transition.StateAfter  = rd ? R : D3D12_RESOURCE_STATE_DEPTH_WRITE;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    s_d3d.cmd_list->lpVtbl->ResourceBarrier(s_d3d.cmd_list, 1, &b);
    s_zeta[i].rd = rd;
}
/* DSV for slot i: writable at 1+i, read-only at 1+ZETA_MAX+i. */
static D3D12_CPU_DESCRIPTOR_HANDLE zeta_handle(int i, int ro)
{
    D3D12_CPU_DESCRIPTOR_HANDLE h;
    s_d3d.dsv_heap->lpVtbl->GetCPUDescriptorHandleForHeapStart(s_d3d.dsv_heap, &h);
    if (i < 0) return h;
    UINT inc = s_d3d.device->lpVtbl->GetDescriptorHandleIncrementSize(s_d3d.device,
                                                                     D3D12_DESCRIPTOR_HEAP_TYPE_DSV);
    h.ptr += (SIZE_T)(1 + (ro ? ZETA_MAX : 0) + i) * inc;
    return h;
}
/* Capture: every per-surface depth buffer as zeta_<off>.bmp, grey = depth
 * stretched over the depths present (1.0 = far left white), plus the raw
 * 24-bit values as zeta_<off>.d24 (u32 little-endian per texel, w x h). */
static void cap_zeta_all(u32 fi, const char* dir)
{
    for (int i = 0; i < ZETA_MAX; i++) {
        ZetaSlot* z = &s_zeta[i];
        if (!z->res) continue;
        D3D12_RESOURCE_DESC dd = {0};
        dd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        dd.Width = SC(z->w); dd.Height = SC(z->h); dd.DepthOrArraySize = 1; dd.MipLevels = 1;
        dd.Format = DXGI_FORMAT_R24G8_TYPELESS; dd.SampleDesc.Count = 1;
        dd.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp; UINT nrows = 0; UINT64 rowsz = 0, total = 0;
        s_d3d.device->lpVtbl->GetCopyableFootprints(s_d3d.device, &dd, 0, 1, 0, &fp, &nrows, &rowsz, &total);
        ID3D12Resource* rb = NULL;
        D3D12_HEAP_PROPERTIES hp = {0}; hp.Type = D3D12_HEAP_TYPE_READBACK;
        D3D12_RESOURCE_DESC bd = {0};
        bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; bd.Width = total; bd.Height = 1;
        bd.DepthOrArraySize = 1; bd.MipLevels = 1; bd.SampleDesc.Count = 1;
        bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (FAILED(s_d3d.device->lpVtbl->CreateCommittedResource(s_d3d.device, &hp, D3D12_HEAP_FLAG_NONE,
                &bd, D3D12_RESOURCE_STATE_COPY_DEST, NULL, &IID_ID3D12Resource, (void**)&rb)) || !rb)
            continue;
        wait_for_gpu();
        s_d3d.cmd_allocators[fi]->lpVtbl->Reset(s_d3d.cmd_allocators[fi]);
        s_d3d.cmd_list->lpVtbl->Reset(s_d3d.cmd_list, s_d3d.cmd_allocators[fi], NULL);
        const D3D12_RESOURCE_STATES R = D3D12_RESOURCE_STATE_DEPTH_READ
            | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        D3D12_RESOURCE_STATES prior = z->rd ? R : D3D12_RESOURCE_STATE_DEPTH_WRITE;
        D3D12_RESOURCE_BARRIER b = {0};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION; b.Transition.pResource = z->res;
        b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        b.Transition.StateBefore = prior; b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
        s_d3d.cmd_list->lpVtbl->ResourceBarrier(s_d3d.cmd_list, 1, &b);
        D3D12_TEXTURE_COPY_LOCATION dst = {0}, src = {0};
        dst.pResource = rb; dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT; dst.PlacedFootprint = fp;
        src.pResource = z->res; src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; src.SubresourceIndex = 0;
        s_d3d.cmd_list->lpVtbl->CopyTextureRegion(s_d3d.cmd_list, &dst, 0, 0, 0, &src, NULL);
        b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE; b.Transition.StateAfter = prior;
        s_d3d.cmd_list->lpVtbl->ResourceBarrier(s_d3d.cmd_list, 1, &b);
        s_d3d.cmd_list->lpVtbl->Close(s_d3d.cmd_list);
        ID3D12CommandList* cl[] = { (ID3D12CommandList*)s_d3d.cmd_list };
        s_d3d.cmd_queue->lpVtbl->ExecuteCommandLists(s_d3d.cmd_queue, 1, cl);
        wait_for_gpu();
        void* mp = NULL; D3D12_RANGE rr = {0, (SIZE_T)total};
        if (SUCCEEDED(rb->lpVtbl->Map(rb, 0, &rr, &mp)) && mp) {
            char path[512];
            snprintf(path, sizeof path, "%s/zeta_%08X.d24", dir, z->off);
            FILE* f = fopen(path, "wb");
            if (f) {
                for (u32 y = 0; y < z->h; y++)
                    fwrite((const u8*)mp + fp.Offset + (u64)y * fp.Footprint.RowPitch, 4, z->w, f);
                fclose(f);
            }
            D3D12_RANGE wr = {0, 0}; rb->lpVtbl->Unmap(rb, 0, &wr);
        }
        rb->lpVtbl->Release(rb);
    }
}

/* Slot for zeta offset zoff at w x h (created or resized on demand). *fresh
 * is set when the buffer is new (the caller clears it to 1.0). -1 = use the
 * shared buffer. */
static int zeta_get(u32 zoff, u32 w, u32 h, int* fresh)
{
    *fresh = 0;
    if (zeta_shared() || !zoff) return -1;
    if (w < 16 || h < 16) { w = 1280; h = 720; }
    if (w > 4096) w = 4096;
    if (h > 4096) h = 4096;
    for (int g = 0; g < 32; g++)          /* free buffers retired a few frames ago */
        if (s_zeta_grave[g].res && s_d3d.frame_count > s_zeta_grave[g].frame + 4) {
            s_zeta_grave[g].res->lpVtbl->Release(s_zeta_grave[g].res); s_zeta_grave[g].res = NULL; }
    int slot = zeta_find(zoff);
    if (slot >= 0 && s_zeta[slot].w == w && s_zeta[slot].h == h && s_zeta[slot].rs == s_rs100) {
        s_zeta[slot].last = s_d3d.frame_count; return slot;
    }
    if (slot < 0) {
        int lru = 0;
        for (int i = 0; i < ZETA_MAX; i++) {
            if (!s_zeta[i].res) { lru = i; break; }
            if (s_zeta[i].last < s_zeta[lru].last) lru = i;
        }
        slot = lru;
    }
    if (s_zeta[slot].res) {               /* recycled or resized: retire the old buffer */
        int g = 0; while (g < 31 && s_zeta_grave[g].res) g++;
        if (s_zeta_grave[g].res) s_zeta_grave[g].res->lpVtbl->Release(s_zeta_grave[g].res);
        s_zeta_grave[g].res = s_zeta[slot].res; s_zeta_grave[g].frame = s_d3d.frame_count;
        s_zeta[slot].res = NULL;
    }
    D3D12_HEAP_PROPERTIES hp = {0}; hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC dd = {0};
    dd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    dd.Width = SC(w); dd.Height = SC(h); dd.DepthOrArraySize = 1; dd.MipLevels = 1;
    dd.Format = DXGI_FORMAT_R24G8_TYPELESS; dd.SampleDesc.Count = 1;
    dd.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN; dd.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
    D3D12_CLEAR_VALUE cv = {0}; cv.Format = DXGI_FORMAT_D24_UNORM_S8_UINT;
    cv.DepthStencil.Depth = 1.0f;
    if (FAILED(s_d3d.device->lpVtbl->CreateCommittedResource(s_d3d.device, &hp,
            D3D12_HEAP_FLAG_NONE, &dd, D3D12_RESOURCE_STATE_DEPTH_WRITE, &cv,
            &IID_ID3D12Resource, (void**)&s_zeta[slot].res)))
        return -1;                            /* fall back to the shared one */
    D3D12_DEPTH_STENCIL_VIEW_DESC dv = {0};
    dv.Format = DXGI_FORMAT_D24_UNORM_S8_UINT; dv.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
    s_d3d.device->lpVtbl->CreateDepthStencilView(s_d3d.device, s_zeta[slot].res, &dv,
                                                  zeta_handle(slot, 0));
    dv.Flags = D3D12_DSV_FLAG_READ_ONLY_DEPTH | D3D12_DSV_FLAG_READ_ONLY_STENCIL;
    s_d3d.device->lpVtbl->CreateDepthStencilView(s_d3d.device, s_zeta[slot].res, &dv,
                                                  zeta_handle(slot, 1));
    s_zeta[slot].off = zoff; s_zeta[slot].w = w; s_zeta[slot].h = h; s_zeta[slot].rs = s_rs100;
    s_zeta[slot].last = s_d3d.frame_count; s_zeta[slot].rd = 0;
    printf("[D3D12] depth surface %d: zeta=0x%X %ux%u%c", slot, zoff, w, h, 10);
    *fresh = 1;
    return slot;
}

static u32 rsx_stencil_op(u32 gl)
{
    switch (gl) {
    case 0x0000u: return 1;    /* ZERO */
    case 0x1E01u: return 2;    /* REPLACE */
    case 0x1E02u: return 3;    /* INCR (saturate) */
    case 0x1E03u: return 4;    /* DECR (saturate) */
    case 0x150Au: return 5;    /* INVERT */
    case 0x8507u: return 6;    /* INCR_WRAP */
    case 0x8508u: return 7;    /* DECR_WRAP */
    default:      return 0;    /* KEEP (0x1E00) */
    }
}
static u32 rsx_stencil_key(const rsx_state* st)
{
    static int off = -1; if (off < 0) off = getenv("STENCIL_OFF") ? 1 : 0;
    if (off || !st || !st->stencil_test_enable) return 0;
    return 1u | ((st->stencil_func & 7u) << 1)
         | (rsx_stencil_op(st->stencil_op_fail) << 4)
         | (rsx_stencil_op(st->stencil_op_zfail) << 7)
         | (rsx_stencil_op(st->stencil_op_zpass) << 10)
         | ((st->stencil_mask & 0xFFu) << 16)
         | ((st->stencil_write_mask & 0xFFu) << 24);
}

static u32 rsx_blend_key(const rsx_state* st, int enable)
{
    { static int _bd = -1; if (_bd < 0) _bd = getenv("BLENDDBG") ? 1 : 0;
      if (_bd) { static u32 seen[32]; static int ns=0;
        u32 sk = (enable?0x80000000u:0u) | (st ? (st->blend_sfactor & 0xFFFFu) : 0u);
        int f=0; for (int k2=0;k2<ns;k2++) if (seen[k2]==sk) f=1;
        if (!f && ns<32) { seen[ns++]=sk;
            fprintf(stderr, "[BLEND] enable=%d sfactor=0x%X dfactor=0x%X%c", enable,
                    st?st->blend_sfactor:0, st?st->blend_dfactor:0, 10); } } }
    if (!enable) return 0;
    /* Factors never programmed: keep the legacy straight-alpha behaviour
     * (dbgfont-style text enables blending without setting factors). */
    if (!st || (st->blend_sfactor == 0 && st->blend_dfactor == 0))
        return 1u
             | ((u32)D3D12_BLEND_SRC_ALPHA     << 1)
             | ((u32)D3D12_BLEND_INV_SRC_ALPHA << 6)
             | ((u32)D3D12_BLEND_ONE           << 11)
             | ((u32)D3D12_BLEND_INV_SRC_ALPHA << 16)
             | ((u32)D3D12_BLEND_OP_ADD << 21) | ((u32)D3D12_BLEND_OP_ADD << 24);
    return 1u
         | ((u32)gl_blend_factor_d3d(st->blend_sfactor,       0) << 1)
         | ((u32)gl_blend_factor_d3d(st->blend_dfactor,       0) << 6)
         | ((u32)gl_blend_factor_d3d(st->blend_sfactor >> 16, 1) << 11)
         | ((u32)gl_blend_factor_d3d(st->blend_dfactor >> 16, 1) << 16)
         | ((u32)gl_blend_op_d3d(st->blend_equation)       << 21)
         | ((u32)gl_blend_op_d3d(st->blend_equation >> 16) << 24);
}

/* Bound colour target count for a draw record: 1 (target A) + the contiguous
 * prefix of MRT B/C/D offsets. */
static int dr_num_rts(const D3D12DrawRecord* dr)
{
    int n = 1;
    while (n < 4 && dr->rt_mrt[n - 1]) n++;
    return n;
}

/* Replace every occurrence of `find` with `repl` inside a NUL-terminated buffer,
 * shifting the tail. Used to retarget generated HLSL (2D sampler -> cube). */
/* Wrap every sample call on texture unit `unit` -- rsx_tex[U].Method(...) or
 * rsx_texU.Method(...) -- as fn(<call>). */
static void hlsl_wrap_tex(char* buf, size_t cap, int unit, const char* fn)
{
    char pa[32], pb[32];
    snprintf(pa, sizeof pa, "rsx_tex[%d].", unit);
    snprintf(pb, sizeof pb, "rsx_tex%d.", unit);
    size_t fl = strlen(fn);
    for (int pass = 0; pass < 2; pass++) {
        const char* pat = pass ? pb : pa;
        char* p = buf;
        while ((p = strstr(p, pat)) != NULL) {
            char* q = strchr(p, '(');
            if (!q) break;
            int depth = 0; char* e = q;
            for (; *e; e++) { if (*e == '(') depth++; else if (*e == ')' && --depth == 0) break; }
            if (!*e) break;
            if (strlen(buf) + fl + 3 >= cap) return;
            /* p..e is the call; insert "fn(" before it and ")" after it */
            memmove(e + fl + 3, e + 1, strlen(e + 1) + 1);   /* tail right by fl+2 */
            memmove(p + fl + 1, p, (size_t)(e + 1 - p));     /* call right by fl+1 */
            memcpy(p, fn, fl); p[fl] = '(';
            e[fl + 2] = ')';
            p = e + fl + 3;
        }
    }
}

static void hlsl_replace_all(char* buf, size_t cap, const char* find, const char* repl)
{
    size_t fl = strlen(find), rl = strlen(repl);
    if (!fl) return;
    char* at = buf;
    while ((at = strstr(at, find)) != NULL) {
        size_t used = strlen(buf) + 1;
        if (used + rl - fl > cap) return;
        memmove(at + rl, at + fl, used - (size_t)(at - buf) - fl);
        memcpy(at, repl, rl);
        at += rl;
    }
}

/* Which of a draw's texture units are cube textures, as a 4-bit mask. */
/* Units that sample a depth surface (bits 16+u): their samples are
 * re-encoded to the guest's A8R8G8B8 view of D24S8 in the HLSL. */
static u32 dr_zeta_mask(const D3D12DrawRecord* dr)
{
    u32 m = 0;
    for (int u = 0; u < D3D_TEX_UNITS; u++) if (dr->tex_zeta[u] > 0) m |= 1u << (16 + u);
    return m;
}
static u32 dr_cube_mask(const D3D12DrawRecord* dr)
{
    /* ON by default (RSX_CUBE_TEX=0 to disable). This was off while the cube path
     * cost 2262 PSO misses per 20 frames and 0.38 fps -- both caused by inline
     * fragment-program constants baking into the shader source. With those
     * constants hoisted into b1 the cube path costs 0 PSO misses, and with the
     * per-face stride fixed (each face is a whole mip pyramid, not one mip-0
     * image) all six faces decode as clean environment art. */
    static int en = -1;
    if (en < 0) { const char* e = getenv("RSX_CUBE_TEX"); en = e ? atoi(e) : 1; }
    if (!en) return dr_zeta_mask(dr);
    u32 m = 0;
    for (int u = 0; u < D3D_TEX_UNITS; u++) if (dr->tex[u].set && dr->tex[u].cube) m |= 1u << u;
    return m | dr_zeta_mask(dr);
}

/* Guest sampler state -> D3D12. One table of D3D_TEX_UNITS samplers per
 * distinct combination, cached; there are only a handful per title. */
static D3D12_TEXTURE_ADDRESS_MODE rsx_wrap_to_d3d(u32 w)
{
    switch (w & 0xFu) {
    case 2: return D3D12_TEXTURE_ADDRESS_MODE_MIRROR;           /* MIRROR */
    case 3: case 5: return D3D12_TEXTURE_ADDRESS_MODE_CLAMP;    /* CLAMP_TO_EDGE, CLAMP */
    case 4: return D3D12_TEXTURE_ADDRESS_MODE_BORDER;           /* BORDER */
    case 6: case 7: case 8: return D3D12_TEXTURE_ADDRESS_MODE_MIRROR_ONCE;
    default: return D3D12_TEXTURE_ADDRESS_MODE_WRAP;             /* WRAP, unset */
    }
}

static u32 samp_key(u32 addr, u32 filt)
{
    return (addr & 0x000F0F0Fu) | ((filt >> 4) & 0x00F0F000u);
}

static int samp_table_for(const D3D12DrawRecord* dr)
{
    static u32 keys[SAMP_TABLES][D3D_TEX_UNITS]; static int n = 0;
    /* A new texture filtering setting rebuilds the tables (the GPU has finished
     * the last frame by the time the next one records). */
    { static int last_aniso = 1; const int an = s_q_aniso;
      if (an != last_aniso) { last_aniso = an; n = 0; } }
    /* 128 tables last one frame easily but not a long session (a player used them all up after
     * ~17 minutes, and later combinations then took table 0's filtering and wrapping). render_frame
     * waits for the GPU before it records, so at the first lookup of a frame nothing is still using
     * a table: start over when they are getting full. */
    { static u64 last_frame = ~0ull;
      if (s_d3d.frame_count != last_frame) { last_frame = s_d3d.frame_count; if (n > SAMP_TABLES * 3 / 4) { if (gpu_overlap()) wait_for_gpu(); n = 0; } } }
    u32 k[D3D_TEX_UNITS];
    for (int u = 0; u < D3D_TEX_UNITS; u++)
        k[u] = dr->tex[u].set ? samp_key(dr->tex[u].addr, dr->tex[u].filt) : 0xFFFFFFFFu;
    /* SAMP_POINT_LN=1 (diagnostic): point-sample linear-layout ARGB8 textures
     * (render targets read back), keyed by bit 31. */
    { static int pl = -1; if (pl < 0) pl = getenv("SAMP_POINT_LN") ? 1 : 0;
      if (pl) for (int u = 0; u < D3D_TEX_UNITS; u++)
          if (dr->tex[u].set && (dr->tex[u].fmt & 0x9Fu) == 0x85u && (dr->tex[u].fmt & 0x20u)) k[u] |= 0x80000000u; }
    for (int i = 0; i < n; i++)
        if (!memcmp(keys[i], k, sizeof k)) return i;
    if (n >= SAMP_TABLES || !s_d3d.samp_heap) {
        static int warned; if (!warned++) fprintf(stderr, "[SAMP] all %d sampler tables in use: later combinations share table 0%c", SAMP_TABLES, 10);
        return 0; }
    D3D12_CPU_DESCRIPTOR_HANDLE h;
    s_d3d.samp_heap->lpVtbl->GetCPUDescriptorHandleForHeapStart(s_d3d.samp_heap, &h);
    h.ptr += (SIZE_T)n * D3D_TEX_UNITS * s_d3d.samp_inc;
    static int s_force = -1; if (s_force < 0) s_force = getenv("SAMP_FIXED") ? 1 : 0;
    for (int u = 0; u < D3D_TEX_UNITS; u++, h.ptr += s_d3d.samp_inc) {
        D3D12_SAMPLER_DESC sd = {0};
        sd.MaxLOD = D3D12_FLOAT32_MAX; sd.MaxAnisotropy = 1;
        sd.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
        if (k[u] == 0xFFFFFFFFu || s_force) {   /* unbound unit / old behaviour */
            sd.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
            sd.AddressU = sd.AddressV = sd.AddressW = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
        } else {
            u32 a = dr->tex[u].addr, f = dr->tex[u].filt;
            u32 mn = (f >> 16) & 7u, mg = (f >> 24) & 7u;
            /* min: 1 NEAREST 2 LINEAR 3 N_MIP_N 4 L_MIP_N 5 N_MIP_L 6 L_MIP_L 7 CONV */
            int minl = (mn == 2 || mn == 4 || mn == 6 || mn == 7 || mn == 0);
            int mipl = (mn == 5 || mn == 6);
            int magl = (mg != 1);              /* 2 LINEAR, 4 CONVOLUTION, 0 unset */
            sd.Filter = (D3D12_FILTER)(((minl ? 1 : 0) << 4) | ((magl ? 1 : 0) << 2) | (mipl ? 1 : 0));
            if (k[u] & 0x80000000u) sd.Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
            /* Texture filtering setting: anisotropic for linear-min mipmapped textures
             * (min 4/5/6), which are the ones that blur at grazing angles. */
            else if (s_q_aniso > 1 && minl && (mn == 4 || mn == 5 || mn == 6)) {
                sd.Filter = D3D12_FILTER_ANISOTROPIC;
                sd.MaxAnisotropy = (UINT)s_q_aniso;
            }
            { static float lb = -1000.f; if (lb == -1000.f) { const char* e = getenv("SAMP_LODBIAS"); lb = e ? (float)atof(e) : 0.f; }
              sd.MipLODBias = lb; }   /* SAMP_LODBIAS=<f>: diagnostic */
            sd.AddressU = rsx_wrap_to_d3d(a);
            sd.AddressV = rsx_wrap_to_d3d(a >> 8);
            sd.AddressW = rsx_wrap_to_d3d(a >> 16);
        }
        s_d3d.device->lpVtbl->CreateSampler(s_d3d.device, &sd, h);
    }
    memcpy(keys[n], k, sizeof k);
    return n++;
}

/* ---------------------------------------------------------------------------
 * Pipeline cache on disk (like an emulator's pipeline cache): every pipeline
 * built for a game draw is kept in a D3D12 pipeline library, saved as
 * <shader cache dir>\pipelines.bin, and loaded at the next start, so a
 * pipeline the driver already built is reused instead of rebuilt (a hitch the
 * first time each effect or character appears in a session). The library is
 * tied to the GPU and driver: after a driver update it is simply started over.
 * PSO_CACHE=0 turns it off.
 * -----------------------------------------------------------------------*/
static ID3D12PipelineLibrary* s_plib;
static void* s_plib_blob;            /* the loaded file; must outlive the library */
static char  s_plib_path[300];
static int   s_plib_new;             /* pipelines stored since the last save */
static double s_plib_saved_t;

static void plib_save(void)
{
    if (!s_plib || !s_plib_new) return;
    const SIZE_T n = s_plib->lpVtbl->GetSerializedSize(s_plib);
    void* buf = n ? malloc(n) : NULL;
    if (!buf) return;
    if (SUCCEEDED(s_plib->lpVtbl->Serialize(s_plib, buf, n))) {
        char tmp[320]; snprintf(tmp, sizeof tmp, "%s.tmp", s_plib_path);
        FILE* f = fopen(tmp, "wb");
        if (f) {
            const int ok = fwrite(buf, 1, n, f) == n;
            fclose(f);
            if (ok && MoveFileExA(tmp, s_plib_path, MOVEFILE_REPLACE_EXISTING)) {
                printf("[PSOCACHE] saved %s (%.1f MB, %d new)\n", s_plib_path, n / 1048576.0, s_plib_new);
                s_plib_new = 0;
            } else DeleteFileA(tmp);
        }
    }
    free(buf);
    s_plib_saved_t = perf_now();
}
static void plib_atexit(void) { plib_save(); }

static void plib_init(void)
{
    static int done = 0;
    if (done) return;
    done = 1;
    const char* off = getenv("PSO_CACHE");
    if (off && *off == '0') return;
    const char* e0 = getenv("SHADER_CACHE");
    if (e0 && *e0 == '0') return;
    const char* d = getenv("SHADER_CACHE_DIR");
    const char* dir = (d && *d) ? d : "shadercache";
    CreateDirectoryA(dir, NULL);
    /* pipelines16.bin: the root signature changed with 16 texture units (2026-11-10); pipelines stored
     * under the old one cannot be loaded with the new one, and their names would block storing the
     * new ones. The old pipelines.bin is no longer read. */
    snprintf(s_plib_path, sizeof s_plib_path, "%s/pipelines16.bin", dir);
    ID3D12Device1* d1 = NULL;
    if (FAILED(s_d3d.device->lpVtbl->QueryInterface(s_d3d.device, &IID_ID3D12Device1, (void**)&d1)) || !d1) return;
    SIZE_T len = 0;
    { FILE* f = fopen(s_plib_path, "rb");
      if (f) {
          fseek(f, 0, SEEK_END); long sz = ftell(f); fseek(f, 0, SEEK_SET);
          if (sz > 0 && (s_plib_blob = malloc((size_t)sz)) != NULL) {
              if (fread(s_plib_blob, 1, (size_t)sz, f) == (size_t)sz) len = (SIZE_T)sz;
              else { free(s_plib_blob); s_plib_blob = NULL; }
          }
          fclose(f);
      } }
    HRESULT hr = E_FAIL;
    if (len) hr = d1->lpVtbl->CreatePipelineLibrary(d1, s_plib_blob, len, &IID_ID3D12PipelineLibrary, (void**)&s_plib);
    if (FAILED(hr)) {   /* no file yet, or made by another GPU / driver: start a new one */
        if (len) printf("[PSOCACHE] %s is from another GPU or driver (0x%08lX): starting over\n", s_plib_path, hr);
        if (s_plib_blob) { free(s_plib_blob); s_plib_blob = NULL; }
        hr = d1->lpVtbl->CreatePipelineLibrary(d1, NULL, 0, &IID_ID3D12PipelineLibrary, (void**)&s_plib);
        if (SUCCEEDED(hr)) s_plib_new = 1;   /* write the (empty) file once, so its driver tag is current */
    } else printf("[PSOCACHE] loaded %s (%.1f MB)\n", s_plib_path, len / 1048576.0);
    d1->lpVtbl->Release(d1);
    if (FAILED(hr)) { s_plib = NULL; return; }
    s_plib_saved_t = perf_now();
    atexit(plib_atexit);
}

/* Pipeline name: a hash of everything in the description (shader bytes, input layout,
 * states), so two different pipelines never share a name. */
static void plib_name(const D3D12_GRAPHICS_PIPELINE_STATE_DESC* pd, WCHAR out[40])
{
    u64 h = 1469598103934665603ull;
#define PH(p, n) do { const unsigned char* _b = (const unsigned char*)(p); \
                      for (size_t _i = 0; _i < (size_t)(n); _i++) { h ^= _b[_i]; h *= 1099511628211ull; } } while (0)
    PH(pd->VS.pShaderBytecode, pd->VS.BytecodeLength);
    PH(pd->PS.pShaderBytecode, pd->PS.BytecodeLength);
    PH(&pd->BlendState, sizeof pd->BlendState);
    PH(&pd->SampleMask, sizeof pd->SampleMask);
    PH(&pd->RasterizerState, sizeof pd->RasterizerState);
    PH(&pd->DepthStencilState, sizeof pd->DepthStencilState);
    PH(&pd->IBStripCutValue, sizeof pd->IBStripCutValue);
    PH(&pd->PrimitiveTopologyType, sizeof pd->PrimitiveTopologyType);
    PH(&pd->NumRenderTargets, sizeof pd->NumRenderTargets);
    PH(pd->RTVFormats, sizeof pd->RTVFormats);
    PH(&pd->DSVFormat, sizeof pd->DSVFormat);
    PH(&pd->SampleDesc, sizeof pd->SampleDesc);
    for (UINT i = 0; i < pd->InputLayout.NumElements; i++) {
        const D3D12_INPUT_ELEMENT_DESC* el = &pd->InputLayout.pInputElementDescs[i];
        PH(el->SemanticName, strlen(el->SemanticName));
        PH(&el->SemanticIndex, sizeof *el - offsetof(D3D12_INPUT_ELEMENT_DESC, SemanticIndex));
    }
#undef PH
    swprintf(out, 40, L"p%016llx", (unsigned long long)h);
}

/* CreateGraphicsPipelineState through the pipeline cache. */
static HRESULT plib_create(const D3D12_GRAPHICS_PIPELINE_STATE_DESC* pd, ID3D12PipelineState** out)
{
    plib_init();
    WCHAR name[40];
    if (s_plib) {
        plib_name(pd, name);
        if (SUCCEEDED(s_plib->lpVtbl->LoadGraphicsPipeline(s_plib, name, pd, &IID_ID3D12PipelineState, (void**)out)))
            return S_OK;
    }
    HRESULT hr = s_d3d.device->lpVtbl->CreateGraphicsPipelineState(s_d3d.device, pd, &IID_ID3D12PipelineState, (void**)out);
    if (SUCCEEDED(hr) && s_plib) {
        if (SUCCEEDED(s_plib->lpVtbl->StorePipeline(s_plib, name, *out))) s_plib_new++;
        /* save now and then, so a crash or a killed process doesn't lose a whole session */
        if (s_plib_new >= 25 && perf_now() - s_plib_saved_t > 60.0) plib_save();
    }
    return hr;
}

/* ---------------------------------------------------------------------------
 * FP ucode snapshots. A draw used to keep only the FP's address and the program
 * was read from guest memory when the frame was rendered -- but BoZ writes its
 * fragment programs into a ring it reuses, so by then the address could hold
 * another draw's (the next frame's) program: one frame drawn with the wrong
 * shader (a full-screen effect as a big dark triangle, a prop without its
 * texture). Now the program bytes are copied when the draw is issued, into a
 * per-frame arena with the same two halves as the vertex data.
 * FP_SNAP=0 = old behaviour.
 * -----------------------------------------------------------------------*/
#define FP_ARENA_BYTES (6u << 20)
static u8* s_fp_arena[2];
static u32 s_fp_aoff[2];
static struct { u32 addr, off, len; } s_fp_dedup[2][256];
static const u8* s_fp_cur;          /* set around vp_get_fp_pso for the draw being resolved */
static u32 g_fp_snap_n, g_fp_snap_new, g_fp_snap_full;
static int fp_snap_on(void)
{
    static int on = -1;
    if (on < 0) { const char* e = getenv("FP_SNAP"); on = (e && *e == '0') ? 0 : 1; }
    return on;
}
static void fp_snap_flip(void)
{
    const int h = s_d3d.vp_parity & 1;
    s_fp_aoff[h] = 0;
    memset(s_fp_dedup[h], 0, sizeof s_fp_dedup[h]);
}
static void fp_snap_record(D3D12DrawRecord* dr)
{
    dr->fp_snap = 0; dr->fp_len = 0;
    if (!dr->fp_addr || !fp_snap_on()) return;
    extern uint8_t* vm_base;
    extern u32 cellGcmResolveLocated(int local, u32 offset);
    if (!vm_base) return;
    const u32 off = cellGcmResolveLocated((dr->fp_addr & 0x3u) == 1, dr->fp_addr & ~0x3u);
    if (off == 0xFFFFFFFFu) return;
    const u8* src = vm_base + off;
    u32 n = rsx_fp_program_size(src, 4096);
    if (!n || n > 4096) return;
    const int h = s_d3d.vp_parity & 1;
    if (!s_fp_arena[h] && !(s_fp_arena[h] = (u8*)malloc(FP_ARENA_BYTES + 4096))) return;
    g_fp_snap_n++;
    /* same program as the last one seen at this address in this frame: share the copy */
    const u32 k = ((dr->fp_addr >> 4) ^ (dr->fp_addr >> 12)) & 255u;
    if (s_fp_dedup[h][k].addr == dr->fp_addr && s_fp_dedup[h][k].len == n &&
        !memcmp(s_fp_arena[h] + s_fp_dedup[h][k].off, src, n)) {
        dr->fp_snap = ((u32)h << 31) | (s_fp_dedup[h][k].off + 1u); dr->fp_len = n; return;
    }
    if (s_fp_aoff[h] + n > FP_ARENA_BYTES) { g_fp_snap_full++; return; }   /* read live, as before */
    const u32 at = s_fp_aoff[h];
    memcpy(s_fp_arena[h] + at, src, n);
    memset(s_fp_arena[h] + at + n, 0, 16);   /* a clean end for readers that look a little past it */
    s_fp_aoff[h] = (at + n + 16 + 15) & ~15u;
    s_fp_dedup[h][k].addr = dr->fp_addr; s_fp_dedup[h][k].off = at; s_fp_dedup[h][k].len = n;
    dr->fp_snap = ((u32)h << 31) | (at + 1u); dr->fp_len = n;
    g_fp_snap_new++;
}
static const u8* fp_snap_ptr(const D3D12DrawRecord* dr)
{
    if (!dr->fp_snap) return NULL;
    const u32 h = dr->fp_snap >> 31, at = (dr->fp_snap & 0x7FFFFFFFu) - 1u;
    return s_fp_arena[h] ? s_fp_arena[h] + at : NULL;
}

static u32 s_last_fp_hash;   /* BoZ: hash of the FP the last vp_get_fp_pso call resolved */
static int s_idcolor_on;     /* FP_IDCOLOR_GATE fired */
static int s_last_fp_why;    /* BoZ: why it returned NULL: 1 no VS, 2 bad addr, 3 decompile, 4 compile, 5 PSO */
static ID3D12PipelineState* vp_get_fp_pso(int vs_idx, u32 fp_addr, u32 blend, int nrt,
                                          DXGI_FORMAT rtfmt, int exp32, u32 cmask, u32 cull,
                                          u32 cube_mask, u32 stencil)
{
    if (nrt < 1) nrt = 1; if (nrt > 4) nrt = 4;
    if (rtfmt == 0) rtfmt = DXGI_FORMAT_R8G8B8A8_UNORM;
    s_last_fp_hash = 0; s_last_fp_why = 0;
    /* FP_IDCOLOR_GATE=<file>: switch FP_IDCOLOR on when <file> appears, so a
     * screen-reading driver can navigate with real colours first. The cached
     * pipelines are dropped (leaked: frames in flight may still use them). */
    { static const char* g = (const char*)1;
      if (g == (const char*)1) g = getenv("FP_IDCOLOR_GATE");
      if (g && !s_idcolor_on) { FILE* f = fopen(g, "rb");
          if (f) { fclose(f); remove(g); s_idcolor_on = 1; s_d3d.vp_fp_n = 0;
                   fprintf(stderr, "[FPID] gate: id colours on%c", 10); } } }
    extern uint8_t* vm_base;
    extern u32 cellGcmResolveOffset(u32);
    if (!fp_addr || !vm_base) return NULL;
    { static int _off=-1; if(_off<0)_off=getenv("FP_OFF")?1:0; if(_off) return NULL; }
    /* Resolve the VS: the draw's cached per-VP blob, else the primary. */
    ID3DBlob* vsb = NULL; u32 vs_hash = 0;
    if (vs_idx >= 0 && vs_idx < s_d3d.vp_vs_n) {
        vsb = s_d3d.vp_vs[vs_idx].vs; vs_hash = s_d3d.vp_vs[vs_idx].hash;
    }
    if (!vsb) { vsb = s_d3d.vp_vs_blob; vs_idx = -1; }
    if (!vsb) { s_last_fp_why = 1; return NULL; }

    /* SET_SHADER_PROGRAM low bits = location+1 (same as textures): 1 = LOCAL
     * (VRAM), 2 = MAIN (gcm/cube emits 0x00B90001 for its VRAM-resident FP). */
    extern u32 cellGcmResolveLocated(int local, u32 offset);
    u32 off = cellGcmResolveLocated((fp_addr & 0x3u) == 1, fp_addr & ~0x3u);
    if (off == 0xFFFFFFFFu && !s_fp_cur) { s_last_fp_why = 2; return NULL; }
    /* The program as it was when the draw was issued (fp_snap_record): the guest
     * reuses its FP ring, so by now this address may hold the next frame's program. */
    const u8* const fpu = s_fp_cur ? s_fp_cur : vm_base + off;

    /* Content hash: inline constants are patched in place per frame (wave's
     * stamp), so identity is the BYTES, not the address. */
    /* Hash the CODE, not the constants: with fp_k[] hoisted into the per-draw
     * constant buffer the compiled shader is invariant under constant changes,
     * so hashing them made the pipeline key move every draw. */
    u32 uhash;
    {
        u32 usz = rsx_fp_program_size(fpu, 4096);
        if (usz == 0) usz = 64;
        s_perf_pso_hashbytes += (int)usz;
        if (getenv("FP_CONSTBUF") && getenv("FP_CONSTBUF")[0] == '0') {
            uhash = 2166136261u;
            const u8* up = fpu;
            for (u32 i = 0; i < usz; i++) { uhash ^= up[i]; uhash *= 16777619u; }
        } else {
            uhash = rsx_fp_code_hash(fpu, 4096);
        }
    }
    s_last_fp_hash = uhash;

    s_perf_pso_calls++;
    for (int i = 0; i < s_d3d.vp_fp_n; i++)
        /* BoZ re-uploads its fragment programs to a new ring-buffer address
         * every frame, so keying on the address missed (and recompiled) on
         * every draw: 40 PSO builds/s, ~75% of the frame. The compiled shader
         * depends only on the code bytes, so match on their hash. */
        if (s_d3d.vp_fp[i].ucode_hash != uhash) continue;   /* cheap reject first */
        /* Key on the VS content hash, not its slot: evicting a VS shifts every
         * slot index and went on to invalidate every cached pipeline. */
        else if ((s_d3d.vp_fp[i].vs_idx < 0) == (vs_idx < 0) &&
            s_d3d.vp_fp[i].vs_hash == vs_hash &&
            /* gen tracks only the PRIMARY VS blob; per-draw VSs are keyed by hash. */
            (vs_idx >= 0 || s_d3d.vp_fp[i].gen == s_d3d.vp_gen) &&
            s_d3d.vp_fp[i].blend == blend && s_d3d.vp_fp[i].nrt == nrt &&
            s_d3d.vp_fp[i].rtfmt == (u32)rtfmt && s_d3d.vp_fp[i].exp32 == exp32 &&
            s_d3d.vp_fp[i].ucode_hash == uhash && s_d3d.vp_fp[i].cmask == cmask &&
            s_d3d.vp_fp[i].cull == cull && s_d3d.vp_fp[i].stencil == stencil &&
            s_d3d.vp_fp[i].cube_mask == cube_mask)
            { if (!s_d3d.vp_fp[i].pso) s_last_fp_why = 5; return s_d3d.vp_fp[i].pso; }
    s_perf_pso_miss++;      /* falls through to a full decompile + D3DCompile */
    /* PSOMISSDBG=1: on a miss, name the key field that differs from an existing
     * entry for the same program. "the cache misses" is not actionable; "it
     * misses on ucode_hash" is. */
    /* HASHDBG=1: how many DISTINCT ucode hashes each program produces. Inline
     * constants are patched into the shader bytes, so a program whose constants
     * animate yields a new hash -- and a new pipeline -- every time. */
    { static int hd = -1;
      if (hd < 0) { const char* e = getenv("HASHDBG"); hd = e ? atoi(e) : 0; }
      if (hd) { static u32 fps[32]; static u32 cnt[32]; static int nf = 0;
        int idx = -1;
        for (int i = 0; i < nf; i++) if (fps[i] == fp_addr) idx = i;
        if (idx < 0 && nf < 32) { idx = nf++; fps[idx] = fp_addr; cnt[idx] = 0; }
        if (idx >= 0) { cnt[idx]++;
          if ((cnt[idx] % 200) == 0)
            fprintf(stderr, "[HASHDBG] fp=0x%X has produced %u distinct compiles%c",
                    fp_addr, cnt[idx], 10); } } }
    { static int md = -1;
      if (md < 0) { const char* e = getenv("PSOMISSDBG"); md = e ? atoi(e) : 0; }
      if (md) { static int n = 0, nn = 0; int found = 0;
        for (int i = 0; i < s_d3d.vp_fp_n && n < 400; i++) {
            VPFPEntry* q = &s_d3d.vp_fp[i];
            if (q->ucode_hash != uhash) continue;   /* BoZ: same code, other address */
            n++; found = 1;
            fprintf(stderr, "[PSOMISS] fp=0x%X differs:%s%s%s%s%s%s%s%s%s%s%s%c", fp_addr,
                    q->cmask != cmask          ? " cmask"      : "",
                    q->cull != cull            ? " cull"       : "",
                    q->exp32 != exp32          ? " exp32"      : "",
                    q->vs_idx != vs_idx        ? " vs_idx"     : "",
                    q->vs_hash != vs_hash      ? " vs_hash"    : "",
                    q->gen != s_d3d.vp_gen     ? " gen"        : "",
                    q->blend != blend          ? " blend"      : "",
                    q->nrt != nrt              ? " nrt"        : "",
                    q->rtfmt != (u32)rtfmt     ? " rtfmt"      : "",
                    q->ucode_hash != uhash     ? " ucode_hash" : "",
                    q->cube_mask != cube_mask  ? " cube_mask"  : "", 10);
            break;
        }
        if (!found && nn++ < 400)
            fprintf(stderr, "[PSOMISS] fp=0x%X NEW code hash 0x%08X%c", fp_addr, uhash, 10); } }
    /* CUBEKEYDBG=1: which (program, cube mask) pairs are being compiled. If one
     * program shows several masks, the mask is unstable and is the reason the
     * pipeline cache thrashes with cube support on. */
    { static int ck = -1;
      if (ck < 0) { const char* e = getenv("CUBEKEYDBG"); ck = e ? atoi(e) : 0; }
      if (ck) { static u32 seen[64][2]; static int ns = 0; int known = 0;
        for (int i = 0; i < ns; i++)
            if (seen[i][0] == fp_addr && seen[i][1] == cube_mask) known = 1;
        if (!known && ns < 64) { seen[ns][0] = fp_addr; seen[ns][1] = cube_mask; ns++;
            fprintf(stderr, "[CUBEKEY] fp=0x%X cube_mask=0x%X (distinct pairs=%d)%c",
                    fp_addr, cube_mask, ns, 10); } } }
    static char hlsl[RSX_FP_HLSL_BUFFER_SIZE];
    /* The third parameter is SET_SHADER_CONTROL. exp32 is that register's
     * 32_BITS_EXPORTS bit captured per draw (it is in the PSO key). Letting
     * the decompiler infer it ("wrote r0 => export r0") picked BoZ's r0 temp
     * over its real H0 colour, so every tone-map/post pass output garbage and
     * the 3D image came out black. FP_CTRL_AUTO=1 restores the old guess. */
    static int s_auto = -1; if (s_auto < 0) s_auto = getenv("FP_CTRL_AUTO") ? 1 : 0;
    /* Constants come from the per-draw b1 slot (fp_k[], filled at record time),
     * not HLSL literals. The pipeline is cached by CODE hash, so a literal
     * build froze the first draw's constants into every later draw of that
     * program: BoZ re-patches one blur/tint/fade program per draw, which left
     * blur weights, costume colours and UI fades wrong. FP_LITERAL_K=1 restores
     * the literal build. */
    static int s_lit = -1; if (s_lit < 0) s_lit = getenv("FP_LITERAL_K") ? 1 : 0;
    /* exp32 carries SHADER_CONTROL's 32-bit-exports bit (0x40) AND its depth
     * export bits (0xE). Only 0x40 used to reach the decompiler, so programs
     * that write fragment depth (BoZ clears its scene depth to 0 and rebuilds
     * it with a full-screen depth-export pass) wrote the quad's own depth.
     * DEPTH_EXPORT_OFF=1 = old. */
    static int s_dxo = -1; if (s_dxo < 0) s_dxo = getenv("DEPTH_EXPORT_OFF") ? 1 : 0;
    const u32 fctrl = s_auto ? RSX_FP_CTRL_AUTO : ((u32)exp32 & (s_dxo ? 0x40u : 0x4Eu));
    u32 nk = 0;
    int n = s_lit ? -1 : rsx_fp_decompile_buffered_ex(fpu, 4096, fctrl, 0u,
                                                      hlsl, sizeof(hlsl), &nk);
    if (n > 0 && nk <= 64) {
        /* The decompiler's own cbuffer (fp_constants[nk] + fp_alpha) -> the
         * backend's b1 layout: rsx_texscale[4], rsx_alphatest, fp_k[64]. */
        char* cb = strstr(hlsl, "cbuffer PSConstants : register(b1) {");
        char* ce = cb ? strstr(cb, "};\n") : NULL;
        static const char decl[] =
            "cbuffer PSConstants : register(b1) {\n"
            "    float4 rsx_texscale[4];\n"
            "    float4 rsx_alphatest;\n"
            "    float4 fp_constants[64];\n"
            "    float4 rsx_zremap[2];\n"
            "};\n"
            "static const float4 fp_alpha = (float4)0;\n";
        if (cb && ce) {
            ce += 3;
            size_t dl = sizeof(decl) - 1, tail = strlen(ce) + 1;
            if ((size_t)(cb - hlsl) + dl + tail <= sizeof(hlsl)) {
                memmove(cb + dl, ce, tail);
                memcpy(cb, decl, dl);
            } else n = -1;
        } else if (nk) n = -1;
    } else n = -1;
    if (n <= 0)
        n = rsx_fp_decompile(fpu, 4096, fctrl, hlsl, sizeof(hlsl));
    if (n <= 0) { static int _e=0; if(_e++<16) printf("[FP] decompile fail (fp=0x%08X)\n", fp_addr); s_last_fp_why = 3; return NULL; }
    /* FP_LIST=1: every program the title actually compiles, with its size. A
     * fragment program that hangs the GPU shows up here as an implausible
     * instruction count long before it shows up as a TDR. */
    { static int fl = -1; if (fl < 0) fl = getenv("FP_LIST") ? 1 : 0;
      if (fl) fprintf(stderr, "[FPLIST] fp=0x%08X instrs=%d hlsl=%u bytes%c",
                      fp_addr, n, (unsigned)strlen(hlsl), 10); }
    { const char* fd = getenv("BOZ_FPDUMP_DIR");   /* BoZ: every compiled FP, by code hash */
      if (fd && *fd) { char pth[400];
        snprintf(pth, sizeof pth, "%s/fp_%08X.hlsl", fd, s_last_fp_hash);
        FILE* f = fopen(pth, "w"); if (f) { fprintf(f, "/* fp_addr=0x%08X %d instrs */%c%s%c", fp_addr, n, 10, hlsl, 10); fclose(f); } } }
    if (getenv("FP_DUMP")) { static int _d=0; if (_d++ < 4) {
        FILE* f = fopen("fp_dump.hlsl", _d==1 ? "w" : "a");
        if (f) {
            const u8* uc = fpu;
            fprintf(f, "/* fp_addr=0x%08X vmoff=0x%08X raw:", fp_addr, off);
            for (int _b = 0; _b < 32; _b++) fprintf(f, " %02X", uc[_b]);
            fprintf(f, " */\n%s\n", hlsl); fclose(f);
        } } }

    /* FP_PICK=<hex fp_addr>: write just that program, whatever order it compiles
     * in. fp_dump.hlsl keeps only the first four, same trap as vp2_dump.hlsl. */
    { static const char* fpk = (const char*)1; static u32 wantf = 0; static int done = 0;
      if (fpk == (const char*)1) { fpk = getenv("FP_PICK");
                                   wantf = fpk ? (u32)strtoul(fpk, NULL, 16) : 0; }
      if (wantf && !done && fp_addr == wantf) { done = 1;
          FILE* f = fopen("duck_fp.hlsl", "w");
          if (f) { fprintf(f, "/* fp_addr=0x%08X, %d instrs */%s", fp_addr, n, hlsl);
                   fclose(f); }
          fprintf(stderr, "[DUCKFP] wrote duck_fp.hlsl (fp=0x%08X, %d instrs)%c",
                  fp_addr, n, 10);
      } }

    /* Debug FP_ONE=<hex fp_addr>: force that program's colour output to
     * all-ones (e.g. wave's colour-detect -> full mask -> island borders
     * everywhere -> the water sim must visibly radiate if it works). */
    { const char* f1 = getenv("FP_ONE");
      if (f1 && (u32)strtoul(f1, NULL, 16) == fp_addr) {
          /* Match the assignment, not one exact spelling of it: the final
           * register is r[N] for some programs and h[N] for others, and the old
           * fixed "= r[0];" anchor silently did nothing for every h[] shader --
           * so this switch appeared to have no effect and was useless for
           * identifying which program draws what. Rewrite the expression with a
           * proper length-changing splice. */
          char* rp = strstr(hlsl, "_po.c0 = ");
          if (rp) {
              char* semi = strchr(rp, ';');
              if (semi) {
                  static const char rep[] = "_po.c0 = (1.0).xxxx";
                  size_t oldlen = (size_t)(semi - rp), newlen = sizeof(rep) - 1;
                  size_t tail = strlen(semi) + 1;
                  if ((rp - hlsl) + newlen + tail < sizeof(hlsl)) {
                      memmove(rp + newlen, semi, tail);
                      memcpy(rp, rep, newlen);
                  }
                  (void)oldlen;
              }
          }
      } }
    /* FP_TEX=1: make every program output its unit-0 texture sample verbatim.
     * Separates "the texture is wrong" from "the shading tints it" in one run,
     * without having to identify which program draws which surface first. */
    /* FP_SHOW=<hlsl expr>: replace a program's colour output with an arbitrary
     * expression (e.g. FP_SHOW=h[1]) so an intermediate register can be looked
     * at directly. Restrict with FP_TEX_FP=<hex>. Reading a 69-instruction
     * shader to guess which term carries a bad value is slower and less certain
     * than displaying the terms. */
    /* FP_KILL=<hex fp_addr>: make that program discard every fragment, so what
     * it covers becomes visible. Distinguishes "this surface shades black" from
     * "this surface is correct and something else is missing behind it". */
    { const char* kf = getenv("FP_KILL");
      if (kf && (u32)strtoul(kf, NULL, 16) == fp_addr) {
          char* rp = strstr(hlsl, "PSOut _po;");
          if (rp) {
              const char* ins = "discard; ";
              size_t nl = strlen(ins), tail = strlen(rp) + 1;
              if ((size_t)(rp - hlsl) + nl + tail < sizeof(hlsl)) {
                  memmove(rp + nl, rp, tail);
                  memcpy(rp, ins, nl);
                  fprintf(stderr, "[FPKILL] fp=0x%X discards%c", fp_addr, 10);
              }
          }
      } }
    { const char* sh = getenv("FP_SHOW");
      const char* only = getenv("FP_TEX_FP");
      if (sh && (!only || (u32)strtoul(only, NULL, 16) == fp_addr)) {
          char* rp = strstr(hlsl, "_po.c0 = ");
          if (rp) { char* semi = strchr(rp, ';');
            if (semi) {
                char rep[256];
                snprintf(rep, sizeof rep, "_po.c0 = float4((%s).xyz, 1.0)", sh);
                size_t newlen = strlen(rep), tail = strlen(semi) + 1;
                if ((size_t)(rp - hlsl) + newlen + tail < sizeof(hlsl)) {
                    memmove(rp + newlen, semi, tail);
                    memcpy(rp, rep, newlen);
                    fprintf(stderr, "[FPSHOW] fp=0x%X output replaced with %s%c",
                            fp_addr, sh, 10);
                }
            } }
      } }
    /* Retarget the samplers the guest bound as CUBE textures. The decompiler
     * always emits 2D samplers; a cube is sampled with a 3-component direction
     * and no texel-scale, and the emitted coordinate always ends in the fixed
     * tail ".xy * rsx_texscale[N].xy", so both edits are exact replacements. */
    if (cube_mask) {
        for (int _u = 0; _u < 4; _u++) {
            if (!(cube_mask & (1u << _u))) continue;
            char f1[64], r1[64], f2[64], r2[64];
            snprintf(f1, sizeof f1, "Texture2D    rsx_tex%d", _u);
            snprintf(r1, sizeof r1, "TextureCube  rsx_tex%d", _u);
            hlsl_replace_all(hlsl, sizeof hlsl, f1, r1);
            snprintf(f1, sizeof f1, "Texture2D rsx_tex%d", _u);
            snprintf(r1, sizeof r1, "TextureCube rsx_tex%d", _u);
            hlsl_replace_all(hlsl, sizeof hlsl, f1, r1);
            snprintf(f2, sizeof f2, ".xy * rsx_texscale[%d].xy", _u);
            snprintf(r2, sizeof r2, ".xyz");
            hlsl_replace_all(hlsl, sizeof hlsl, f2, r2);
        }
        { static int _n = 0; if (_n++ < 4)
            fprintf(stderr, "[CUBE] fp=0x%X compiled with cube units mask 0x%X%c",
                    fp_addr, cube_mask, 10); }
    }
    if (cube_mask >> 16) {
        char wfn[16];
        for (int _u = 0; _u < 8; _u++)
            if ((cube_mask >> (16 + _u)) & 1u) {
                snprintf(wfn, sizeof wfn, "rsx_denc%d", _u);
                hlsl_wrap_tex(hlsl, sizeof hlsl, _u, wfn);
            }
        /* The guest reads its depth surface through A8R8G8B8. Z24S8 is the
         * big-endian word depth << 8 | stencil, so memory bytes 0..3 are
         * depth[23:16], depth[15:8], depth[7:0], stencil (stencil not kept: 0).
         * They are laid out as an uploaded ARGB8 texture holds them
         * (decode_texel: guest A,R,G,B -> host R,G,B,A, i.e. lanes = bytes
         * 1,2,3,0), because the remap tables (rsx_texture_component_remap)
         * assume that layout; plain byte order rotated every read by one
         * lane. Confirmed from the EBOOT: FUN_0071f5c4 views a depth target
         * as format 0x85 with remap "BARG" (FUN_00720aac), which hands the
         * shader bytes 0,1,2 = depth high..low in R,G,B. Then its CONTROL1
         * crossbar picks lanes (rsx_zremap, D3D12 mapping encoding:
         * 0-3 = lane, 4 = zero, 5 = one). */
        char helper[2048]; int hn = snprintf(helper, sizeof helper,
            "float rsx_zsel(float4 r, uint c) { return c == 0u ? r.x : c == 1u ? r.y : c == 2u ? r.z : c == 3u ? r.w : (c == 5u ? 1.0 : 0.0); }\n"
            "float4 rsx_denc(float4 s, uint n) { uint u = (uint)round(saturate(%s) * 16777215.0);\n"
            "  float4 r = float4((float)((u >> 8) & 255u), (float)(u & 255u), 0.0, (float)((u >> 16) & 255u)) / 255.0;\n"
            "  uint m = (uint)rsx_zremap[n >> 2][n & 3u];\n"
            "  return float4(rsx_zsel(r, m & 7u), rsx_zsel(r, (m >> 3) & 7u), rsx_zsel(r, (m >> 6) & 7u), rsx_zsel(r, (m >> 9) & 7u)); }\n",
            getenv("ZETA_TEX_CONST") ? "1.0" : "s.x");   /* ZETA_TEX_CONST=1: depth reads say "far" (diagnostic) */
        for (int _u = 0; _u < 8 && hn > 0 && hn < (int)sizeof helper - 96; _u++)
            if ((cube_mask >> (16 + _u)) & 1u)
                hn += snprintf(helper + hn, sizeof helper - hn,
                               "float4 rsx_denc%d(float4 s) { return rsx_denc(s, %du); }\n", _u, _u);
        char* at = strstr(hlsl, "static const float4 fp_alpha = (float4)0;\n");
        if (at) at = strchr(at, 10) + 1;
        size_t hl = strlen(helper), bl = strlen(hlsl);
        if (at && bl + hl + 1 < sizeof hlsl) {
            memmove(at + hl, at, strlen(at) + 1); memcpy(at, helper, hl);
        }
        { static int _n = 0; if (_n++ < 4)
            fprintf(stderr, "[ZETATEX] fp=0x%X compiled with depth-read units mask 0x%X%c",
                    fp_addr, cube_mask >> 16, 10); }
    }
    /* FP_IDCOLOR=1: give every fragment program a distinct flat colour derived
     * from its address. One frame then shows which program paints which surface,
     * instead of one run per candidate to test them by elimination. */
    /* FP_IDCOLOR_SKIP=<hash>,<hash>...: leave those programs (code hash, as
     * [FPID] prints it) uncoloured -- the post-process chain that copies the
     * scene to the screen, so the scene's own colours show through. */
    int idskip = 0;
    { const char* sk = getenv("FP_IDCOLOR_SKIP");
      for (const char* q = sk; q && *q; ) { char* e; u32 v = (u32)strtoul(q, &e, 16);
          if (e == q) break; if (v == uhash) { idskip = 1; break; } q = (*e == ',') ? e + 1 : e; } }
    /* FP_BADCOLOR=1: keep every program's output, but paint a pixel in the
     * program's ID colour (as FP_IDCOLOR, logged as [FPBAD]) where it computed
     * NaN, a negative or a huge value. Speckle/static then names its program. */
    /* FP_BADCOLOR=2: NaN only; =3: negative only. FP_IDCOLOR_SKIP applies. */
    { static int bc = -1; if (bc < 0) { const char* e = getenv("FP_BADCOLOR"); bc = e ? atoi(e) : 0; }
      if (idskip) bc = 0;
      char* rq = bc ? strstr(hlsl, "return (_o == _o) ? _o : (float4)0;") : NULL;
      if (rq) {
          u32 hsh = uhash * 2654435761u;
          hsh ^= hsh >> 13; hsh *= 0x5BD1E995u; hsh ^= hsh >> 15;
          unsigned cr = ((hsh >> 16) & 0x7F) | 0x80, cg = ((hsh >> 8) & 0x7F) | 0x80, cb = (hsh & 0x7F) | 0x80;
          char rep[200];
          const char* cond = bc == 2 ? "any(_o != _o)" : bc == 3 ? "any(_o < -0.0001)"
                           : "any(_o != _o) || any(_o < -0.0001) || any(_o > 60000.0)";
          snprintf(rep, sizeof rep, "if (%s) return float4(%.4f,%.4f,%.4f,1.0); return _o;",
                   cond, cr / 255.0, cg / 255.0, cb / 255.0);
          size_t oldlen = strlen("return (_o == _o) ? _o : (float4)0;"), newlen = strlen(rep);
          size_t tail = strlen(rq + oldlen) + 1;
          if ((size_t)(rq - hlsl) + newlen + tail < sizeof(hlsl)) {
              memmove(rq + newlen, rq + oldlen, tail); memcpy(rq, rep, newlen);
              fprintf(stderr, "[FPBAD] hash=%08X -> rgb(%u,%u,%u)%c", uhash, cr, cg, cb, 10);
          }
      } }
    if (!idskip && (getenv("FP_IDCOLOR") || s_idcolor_on)) {
        /* BoZ: the newer decompiler ends single-target programs with this
         * return; colour by CODE hash, which is stable across frames (BoZ's
         * program addresses move every frame). */
        char* rq = strstr(hlsl, "return (_o == _o) ? _o : (float4)0;");
        if (rq) {
            u32 hsh = uhash * 2654435761u;
            hsh ^= hsh >> 13; hsh *= 0x5BD1E995u; hsh ^= hsh >> 15;
            unsigned cr = ((hsh >> 16) & 0x7F) | 0x80, cg = ((hsh >> 8) & 0x7F) | 0x80,
                     cb = (hsh & 0x7F) | 0x80;
            char rep[96];
            snprintf(rep, sizeof rep, "return float4(%.4f,%.4f,%.4f,1.0);", cr / 255.0, cg / 255.0, cb / 255.0);
            size_t oldlen = strlen("return (_o == _o) ? _o : (float4)0;"), newlen = strlen(rep);
            size_t tail = strlen(rq + oldlen) + 1;
            if ((size_t)(rq - hlsl) + newlen + tail < sizeof(hlsl)) {
                memmove(rq + newlen, rq + oldlen, tail);
                memcpy(rq, rep, newlen);
                fprintf(stderr, "[FPID] hash=%08X -> rgb(%u,%u,%u)%c", uhash, cr, cg, cb, 10);
            }
        }
        char* rp = strstr(hlsl, "_po.c0 = ");
        if (rp) {
            char* semi = strchr(rp, ';');
            if (semi) {
                /* Mix properly: every fp address in a title tends to share low
                 * bits (they all end 0x01/0x81 here), so a single multiply left
                 * one channel constant across all programs and made distinct
                 * shaders look like the same colour. */
                u32 hsh = uhash * 2654435761u;   /* code hash: BoZ moves its programs every frame */
                hsh ^= hsh >> 13; hsh *= 0x5BD1E995u; hsh ^= hsh >> 15;
                fprintf(stderr, "[FPID] mrt hash=%08X -> rgb(%u,%u,%u)%c", uhash, ((hsh >> 16) & 0x7F) | 0x80,
                        ((hsh >> 8) & 0x7F) | 0x80, (hsh & 0x7F) | 0x80, 10);
                /* Force the top bit on in each channel: a hash that happens to
                 * land near black is indistinguishable from "this surface was
                 * never painted", which is the exact question the mode exists
                 * to answer. */
                float cr = (float)(((hsh >> 16) & 0x7F) | 0x80) / 255.0f;
                float cg = (float)(((hsh >>  8) & 0x7F) | 0x80) / 255.0f;
                float cb = (float)(((hsh      ) & 0x7F) | 0x80) / 255.0f;
                char rep[128];
                snprintf(rep, sizeof rep, "_po.c0 = float4(%.3f,%.3f,%.3f,1.0)", cr, cg, cb);
                size_t newlen = strlen(rep), tail = strlen(semi) + 1;
                if ((size_t)(rp - hlsl) + newlen + tail < sizeof(hlsl)) {
                    memmove(rp + newlen, semi, tail);
                    memcpy(rp, rep, newlen);
                    fprintf(stderr, "[FPID] fp=0x%X -> rgb(%.0f,%.0f,%.0f)%c",
                            fp_addr, cr*255, cg*255, cb*255, 10);
                }
            }
        }
    }
    /* FP_TEX=<unit>: output that unit's sample verbatim. FP_TEX_FP=<hex> limits
     * it to one program, so one surface can be inspected without repainting the
     * whole scene. FP_TEX_UV=1 samples with the same texcoord the program uses
     * for that unit rather than tc0. */
    if (getenv("FP_TEX") && (!getenv("FP_TEX_FP") ||
        (u32)strtoul(getenv("FP_TEX_FP"), NULL, 16) == fp_addr)) {
        int _un = atoi(getenv("FP_TEX"));
        if (_un < 0 || _un > 3) _un = 0;
        char* rp = strstr(hlsl, "_po.c0 = ");
        if (rp) {
            char* semi = strchr(rp, ';');
            if (semi) {
                char rep[160];
                /* FP_TEX_UV=1: sample at a fixed centre UV instead of the
                 * interpolated texcoord. If the texture is populated but the
                 * texcoords never arrive, the normal path samples texel (0,0)
                 * -- usually black -- and looks exactly like an empty texture.
                 * This tells the two apart. */
                if (getenv("FP_TEX_UV"))
                    snprintf(rep, sizeof rep,
                             "_po.c0 = rsx_tex%d.Sample(rsx_samp%d, float2(0.5, 0.5))",
                             _un, _un);
                else
                snprintf(rep, sizeof rep,
                         "_po.c0 = rsx_tex%d.Sample(rsx_samp%d, input.tc0.xy * rsx_texscale[%d].xy)",
                         _un, _un, _un);
                size_t newlen = strlen(rep), tail = strlen(semi) + 1;
                fprintf(stderr, "[FP_TEX] program 0x%X rewritten to sample unit %d%c",
                        fp_addr, _un, 10);
                if ((size_t)(rp - hlsl) + newlen + tail < sizeof(hlsl)) {
                    memmove(rp + newlen, semi, tail);
                    memcpy(rp, rep, newlen);
                }
            }
        }
    }
    /* FP_FORCE=1: replace the translated body with solid magenta -- isolates
     * geometry/transform problems from texture/blend problems. */
    if (getenv("FP_FORCE")) {
        char* rp = strstr(hlsl, "return r[0];");
        if (rp) memcpy(rp, "return float4(1,0,1,1)", 23);
    }
    ID3DBlob* pb = NULL; ID3DBlob* e = NULL;
    HRESULT hr = cached_compile(hlsl, strlen(hlsl), "guest_fp", "ps_5_0", 0, &pb, &e);
    if (hr == E_PENDING) { s_last_fp_why = 6; return NULL; }   /* background compile; not negative-cached */
    if (FAILED(hr) || !pb) {
        static int _e2=0; if (_e2++<16)
        {   printf("[FP] PS compile FAIL (fp=0x%08X): %s\n", fp_addr,
                   e ? (const char*)e->lpVtbl->GetBufferPointer(e) : "?");
            char pth[64]; snprintf(pth, sizeof pth, "fpfail_%08X.hlsl", uhash);   /* the source that failed */
            FILE* f = fopen(pth, "w"); if (f) { fputs(hlsl, f); fclose(f); } }
        if (e) e->lpVtbl->Release(e);
        s_last_fp_why = 4;
        return NULL;
    }
    if (e) e->lpVtbl->Release(e);

    D3D12_INPUT_ELEMENT_DESC il[16];
    for (int _i = 0; _i < 16; _i++) {
        il[_i].SemanticName = "ATTR"; il[_i].SemanticIndex = _i;
        il[_i].Format = DXGI_FORMAT_R32G32B32A32_FLOAT; il[_i].InputSlot = 0;
        il[_i].AlignedByteOffset = (UINT)(_i * 16);
        il[_i].InputSlotClass = D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA;
        il[_i].InstanceDataStepRate = 0;
    }
    D3D12_GRAPHICS_PIPELINE_STATE_DESC pd = {0};
    pd.pRootSignature = s_d3d.vp_root_sig;
    pd.VS.pShaderBytecode = vsb->lpVtbl->GetBufferPointer(vsb);
    pd.VS.BytecodeLength  = vsb->lpVtbl->GetBufferSize(vsb);
    pd.PS.pShaderBytecode = pb->lpVtbl->GetBufferPointer(pb);
    pd.PS.BytecodeLength  = pb->lpVtbl->GetBufferSize(pb);
    pd.InputLayout.pInputElementDescs = il; pd.InputLayout.NumElements = 16;
    pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    if (cull & (1u << 15)) {   /* guest polygon offset: same units as D3D12 depth bias */
        pd.RasterizerState.DepthBias = (INT)(signed char)((cull >> 16) & 0xFFu);
        pd.RasterizerState.SlopeScaledDepthBias = (float)(signed char)((cull >> 24) & 0xFFu) / 8.0f;
        pd.RasterizerState.DepthBiasClamp = 0.0f;
    }
    /* Guest face culling. CULL_OFF=1 forces double-sided, the old
     * unconditional behaviour -- geometry that vanishes under culling is a
     * winding/front-face problem, not a missing draw. */
    { static int _co = -1; if (_co < 0) _co = getenv("CULL_OFF") ? 1 : 0;
      pd.RasterizerState.CullMode = (!_co && (cull & 1u))
          ? ((cull & 2u) ? D3D12_CULL_MODE_FRONT : D3D12_CULL_MODE_BACK)
          : D3D12_CULL_MODE_NONE;
      /* CULL_FLIP=1: invert the front-face convention. Our VP path may hand
       * D3D the opposite winding from the guest's, in which case honouring
       * CULL_FACE culls exactly the faces it should keep. */
      static int _cfl = -1; if (_cfl < 0) _cfl = getenv("CULL_FLIP") ? 1 : 0;
      pd.RasterizerState.FrontCounterClockwise =
          (((cull & 4u) ? 1 : 0) ^ _cfl) ? TRUE : FALSE; }
    /* Blend per the guest's packed key (see rsx_blend_key): dbgfont text needs
     * straight alpha; demosaic's effect passes blend OFF; DeferredShading's
     * light accumulation is additive ONE,ONE. */
    pd.BlendState.RenderTarget[0].BlendEnable    = (blend & 1) ? TRUE : FALSE;
    pd.BlendState.RenderTarget[0].SrcBlend       = (blend & 1) ? (D3D12_BLEND)((blend >> 1)  & 0x1F) : D3D12_BLEND_ONE;
    pd.BlendState.RenderTarget[0].DestBlend      = (blend & 1) ? (D3D12_BLEND)((blend >> 6)  & 0x1F) : D3D12_BLEND_ZERO;
    pd.BlendState.RenderTarget[0].BlendOp        = (blend & 1) ? (D3D12_BLEND_OP)((blend >> 21) & 0x7) : D3D12_BLEND_OP_ADD;
    pd.BlendState.RenderTarget[0].SrcBlendAlpha  = (blend & 1) ? (D3D12_BLEND)((blend >> 11) & 0x1F) : D3D12_BLEND_ONE;
    pd.BlendState.RenderTarget[0].DestBlendAlpha = (blend & 1) ? (D3D12_BLEND)((blend >> 16) & 0x1F) : D3D12_BLEND_ZERO;
    pd.BlendState.RenderTarget[0].BlendOpAlpha   = (blend & 1) ? (D3D12_BLEND_OP)((blend >> 24) & 0x7) : D3D12_BLEND_OP_ADD;
    pd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    pd.SampleMask = UINT_MAX;
    pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pd.NumRenderTargets = (UINT)nrt;
    for (int _r = 0; _r < nrt; _r++) {
        pd.RTVFormats[_r] = rtfmt;
        /* Zero-init leaves RenderTargetWriteMask 0 on secondary targets --
         * every MRT-B write would be masked off. Mirror RT0's blend state. */
        pd.BlendState.RenderTarget[_r] = pd.BlendState.RenderTarget[0];
    }
    /* Guest colour write mask (RGBA nibble, already D3D-ordered). cmask is 0xF
     * by default (unset colour_mask register decodes to all-on); a literal 0
     * therefore means the guest EXPLICITLY masked every channel -- a depth-only
     * pass (e.g. DeferredShading's shadow-map generation). Honour it: forcing 0
     * back to 0xF splatters the depth pass's fragment colour onto the target. */
    /* CMASK_FORCE=1: ignore the guest colour mask (write RGBA on every draw).
     * A mis-decoded mask makes geometry rasterize correctly and write nothing,
     * which is indistinguishable from "the draw never happened". */
    { static int _cf = -1; if (_cf < 0) _cf = getenv("CMASK_FORCE") ? 1 : 0;
      if (_cf) cmask = 0xF; }
    for (int _r = 0; _r < nrt; _r++)
        pd.BlendState.RenderTarget[_r].RenderTargetWriteMask = (UINT8)(cmask & 0xF);
    pd.DSVFormat = DXGI_FORMAT_D24_UNORM_S8_UINT;
    /* The guest's depth state (rsx_cull_key bits 8-14). Forcing test+write on
     * for every draw let BoZ's full-screen copy of its UI layer into the scene
     * write depth, and the character drawn after it then failed the test.
     * DEPTH_FORCE=1 restores the old always-on LEQUAL. */
    { static int dfo = -1; if (dfo < 0) dfo = getenv("DEPTH_FORCE") ? 1 : 0;
      if (dfo) {
        pd.DepthStencilState.DepthEnable = TRUE;
        pd.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
        pd.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_LESS_EQUAL;
      } else {
        pd.DepthStencilState.DepthEnable = (cull & (1u << 8)) ? TRUE : FALSE;
        pd.DepthStencilState.DepthWriteMask = (cull & (1u << 9))
            ? D3D12_DEPTH_WRITE_MASK_ALL : D3D12_DEPTH_WRITE_MASK_ZERO;
        pd.DepthStencilState.DepthFunc =
            (D3D12_COMPARISON_FUNC)(((cull >> 12) & 7u) + 1u);   /* NEVER..ALWAYS */
      } }
    pd.DepthStencilState.StencilEnable = (stencil & 1u) ? TRUE : FALSE;
    if (stencil & 1u) {
        static const D3D12_STENCIL_OP ops[8] = {
            D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_ZERO, D3D12_STENCIL_OP_REPLACE,
            D3D12_STENCIL_OP_INCR_SAT, D3D12_STENCIL_OP_DECR_SAT, D3D12_STENCIL_OP_INVERT,
            D3D12_STENCIL_OP_INCR, D3D12_STENCIL_OP_DECR };
        D3D12_DEPTH_STENCILOP_DESC f;
        f.StencilFailOp      = ops[(stencil >> 4) & 7u];
        f.StencilDepthFailOp = ops[(stencil >> 7) & 7u];
        f.StencilPassOp      = ops[(stencil >> 10) & 7u];
        f.StencilFunc        = (D3D12_COMPARISON_FUNC)(((stencil >> 1) & 7u) + 1u);
        pd.DepthStencilState.FrontFace = f;
        pd.DepthStencilState.BackFace  = f;
        pd.DepthStencilState.StencilReadMask  = (UINT8)(stencil >> 16);
        pd.DepthStencilState.StencilWriteMask = (UINT8)(stencil >> 24);
    }
    /* DEPTH_OFF=1: drop the depth test for guest-FP draws, so submission order
     * alone decides what is on top. Paired with DRAW_LAST_TEX this puts one
     * object in front of everything and answers "is it merely occluded?" --
     * which reordering alone cannot, because a relocated draw still fails the
     * depth test against whatever is already in the buffer. Diagnostic. */
    { static int doff = -1;
      if (doff < 0) { const char* e = getenv("DEPTH_OFF"); doff = e ? atoi(e) : 0; }
      if (doff) { pd.DepthStencilState.DepthEnable = FALSE;
                  pd.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO; } }
    pd.SampleDesc.Count = 1;

    ID3D12PipelineState* pso = NULL;
    { const double cg_t0 = perf_on() ? perf_now() : 0.0;
      hr = plib_create(&pd, &pso);   /* through the on-disk pipeline cache */
      if (cg_t0 > 0.0) s_perf_cg += perf_now() - cg_t0; }
    pb->lpVtbl->Release(pb);
    if (FAILED(hr)) {
        static int _e3=0; if (_e3++<16) {
            printf("[FP] PSO FAIL (fp=0x%08X, 0x%08lX) nrt=%d rtfmt=%d blend=0x%X cmask=0x%X\n",
                   fp_addr, hr, nrt, (int)rtfmt, blend, cmask);
            /* With D3D12_DBG=1 the debug layer says exactly which field is invalid. */
            ID3D12InfoQueue* iq = NULL;
            if (SUCCEEDED(s_d3d.device->lpVtbl->QueryInterface(
                    s_d3d.device, &IID_ID3D12InfoQueue, (void**)&iq)) && iq) {
                UINT64 n = iq->lpVtbl->GetNumStoredMessages(iq);
                for (UINT64 mi = n > 3 ? n - 3 : 0; mi < n; mi++) {
                    SIZE_T len = 0; iq->lpVtbl->GetMessage(iq, mi, NULL, &len);
                    D3D12_MESSAGE* m = (D3D12_MESSAGE*)malloc(len);
                    if (m && SUCCEEDED(iq->lpVtbl->GetMessage(iq, mi, m, &len)))
                        printf("[FP]   debug layer: %s\n", m->pDescription);
                    free(m);
                }
                iq->lpVtbl->Release(iq);
            }
        }
        /* Negative-cache the key: falls through to insert a NULL pipeline, so
         * a program that cannot build is not recompiled on every draw (BoZ's
         * battle retried 16 of these each draw -- 0.1 fps). */
        pso = NULL; s_last_fp_why = 5;
    }
    else { static int _ok=0; if (_ok++<32) printf("[FP] guest FP pipeline ready (fp=0x%08X)\n", fp_addr); }

    /* insert (evict oldest when full) */
    if (s_d3d.vp_fp_n >= VP_FP_CACHE) {
        if (s_d3d.vp_fp[0].pso) gpu_release_later(s_d3d.vp_fp[0].pso);   /* BOZ_GPU_OVERLAP: may still be bound in flight */
        memmove(&s_d3d.vp_fp[0], &s_d3d.vp_fp[1], sizeof(VPFPEntry) * (VP_FP_CACHE - 1));
        s_d3d.vp_fp_n = VP_FP_CACHE - 1;
    }
    s_d3d.vp_fp[s_d3d.vp_fp_n].fp_addr = fp_addr;
    s_d3d.vp_fp[s_d3d.vp_fp_n].vs_idx  = vs_idx;
    s_d3d.vp_fp[s_d3d.vp_fp_n].vs_hash = vs_hash;
    s_d3d.vp_fp[s_d3d.vp_fp_n].gen     = s_d3d.vp_gen;
    s_d3d.vp_fp[s_d3d.vp_fp_n].blend   = blend;
    s_d3d.vp_fp[s_d3d.vp_fp_n].nrt     = nrt;
    s_d3d.vp_fp[s_d3d.vp_fp_n].rtfmt   = (u32)rtfmt;
    s_d3d.vp_fp[s_d3d.vp_fp_n].exp32   = exp32;
    s_d3d.vp_fp[s_d3d.vp_fp_n].ucode_hash = uhash;
    s_d3d.vp_fp[s_d3d.vp_fp_n].cmask   = cmask;
    s_d3d.vp_fp[s_d3d.vp_fp_n].cull    = cull;
    s_d3d.vp_fp[s_d3d.vp_fp_n].stencil = stencil;
    s_d3d.vp_fp[s_d3d.vp_fp_n].cube_mask = cube_mask;
    s_d3d.vp_fp[s_d3d.vp_fp_n].pso     = pso;
    s_d3d.vp_fp_n++;
    return pso;
}

/* Upload the guest texture for a VP draw into a per-frame texture slot
 * (re-uploaded every frame: gcm/cube's plasma animates in guest memory).
 * Returns the slot index (SRV at heap 1+slot) or -1. Must run while the
 * command list is open, before the draw passes. */
/* NV4097 TEXTURE_CONTROL1 component remap -> D3D12 Shader4ComponentMapping.
 * The crossbar decode itself is RSX semantics and lives in
 * rsx_texture_layout.c; all that is left here is packing the four selectors
 * into D3D12's word. Its force-zero/force-one encodings are 4 and 5, which is
 * what RSX_REMAP_ZERO/ONE already are, so the selectors pass straight through.
 *
 * out[] arrives in the crossbar's field order A,R,G,B; D3D12 wants
 * destR | destG<<3 | destB<<6 | destA<<9 | valid<<12. */
static u32 rsx_remap_to_d3d(u32 c1, u32 basef)
{
    u8 out[4];
    rsx_texture_component_remap(c1, basef, out);
    /* TEX_REMAP_ID=<n>: override the derived crossbar with a fixed mapping, to
     * test channel order directly. The resource holds the guest's A8R8G8B8
     * bytes straight through, so its components are (R=A, G=R, B=G, A=B) and
     * the shader needs destR=1, destG=2, destB=3, destA=0 to see real RGBA.
     *   1 = identity   2 = rotate (the ARGB fix)   3 = BGRA swap */
    { static int fixed = -1;
      if (fixed < 0) { const char* e = getenv("TEX_REMAP_ID"); fixed = e ? atoi(e) : 0; }
      if (fixed == 1) return 0u | (1u<<3) | (2u<<6) | (3u<<9) | (1u<<12);
      if (fixed == 2) return 1u | (2u<<3) | (3u<<6) | (0u<<9) | (1u<<12);
      if (fixed == 3) return 2u | (1u<<3) | (0u<<6) | (3u<<9) | (1u<<12); }
    /* D3D12 mapping: destR | destG<<3 | destB<<6 | destA<<9 | valid bit */
    { static int _rd = -1; if (_rd < 0) _rd = getenv("REMAPDBG") ? 1 : 0;
      if (_rd) { static u32 seen[32]; static int ns=0;
        u32 k = (basef << 16) | (c1 & 0xFFFFu); int f=0;
        for (int i2=0;i2<ns;i2++) if (seen[i2]==k) f=1;
        if (!f && ns<32) { seen[ns++]=k;
            fprintf(stderr, "[REMAP] basef=0x%02X c1=0x%04X -> destR=%u destG=%u destB=%u destA=%u%c",
                    basef, c1 & 0xFFFFu, out[1], out[2], out[3], out[0], 10); } } }
    return out[1] | (out[2] << 3) | (out[3] << 6) | (out[0] << 9) | (1u << 12);
}

/* Morton/Z-order texel offset for RSX swizzled textures (LN bit clear).
 * Interleaves x (even bit positions) and y (odd) until the smaller dimension's
 * bits run out, then the larger dimension's remaining bits ride above -- the
 * NV40 layout (matches RPCS3 convert_linear_swizzle). POT dims only, which is
 * what the hardware requires for swizzled textures. */

/* Sparse FNV-1a over a texture's source bytes -- enough to notice an animated
 * surface changing, cheap enough to run on every bind. Kept a function rather
 * than a statement-expression macro so the file still compiles under MSVC;
 * ps3recomp builds with clang-cl, but titles like Tokyo Jungle drive the build
 * through the Visual Studio generator. */
static u32 tex_csum(const u8* base, u32 nbytes)
{
    u32 h = 2166136261u;
    u32 step = nbytes > 4096u ? nbytes / 1024u : 4u;
    for (u32 i = 0; i + 3 < nbytes; i += step) {
        u32 w32; memcpy(&w32, base + i, sizeof w32);
        h ^= w32; h *= 16777619u;
    }
    return h;
}

/* Fingerprint of a guest texture's level-0 bytes (TEXRACE diagnostics). */
static u32 tex_src_csum(u32 off, u32 w, u32 h, u32 fmt)
{
    extern uint8_t* vm_base;
    if (!off || !w || !h || !vm_base) return 0;
    rsx_tex_layout tl; rsx_texture_layout(fmt, w, h, &tl);
    u32 nb = tl.face_bytes ? tl.face_bytes : w * h * 4u;
    return tex_csum(vm_base + off, nb) | 1u;
}

static int vp_upload_tex_slot(u32 off, u32 w, u32 h, u32 fmt, int cube, u32 mips)
{
    /* TEX_BUDGET=<n>: cap texture uploads per frame. Off by default -- it was
     * tried against the TDR and does not help, because PERF shows the upload
     * path costing 0.01s for 775 calls. Kept because it is the right lever if a
     * title ever does hit an upload-bound frame. */
    { static int budget = -1;
      if (budget < 0) { const char* e = getenv("TEX_BUDGET"); budget = e ? atoi(e) : 0; }
      if (budget > 0) {
          static u64 last_frame = ~0ull; static int used = 0;
          if (last_frame != (u64)s_d3d.frame_count) { last_frame = (u64)s_d3d.frame_count; used = 0; }
          if (++used > budget) return -1;   /* try again next frame */
      } }
    extern uint8_t* vm_base;

    if (!off || !w || !h || !vm_base || !s_d3d.srv_heap) return -1;
    /* Format classes (base = fmt & 0x9F). The LBP loading screen uses:
     * 0x85 A8R8G8B8 (swizzled UI art), 0x8B G8B8 (the 1024x2048 linear FONT
     * atlas -- without it no text renders at all), 0x86/87/88 DXT1/23/45
     * (512x512 detail/LUT layers bound at t1/t3 on every draw). */
    /* Format class, row sizes and swizzling are RSX semantics: rsx_texture_
     * layout.c owns them so the Metal backend can read a guest texture without
     * re-deriving any of it. Only the DXGI mapping below is ours. */
    rsx_tex_layout tl;
    rsx_texture_layout(fmt, w, h, &tl);
    u32 basef = fmt & 0x9F;              /* still needed for the SRV remap */
    /* TEXFMT_STATS=1: every distinct (format, size, mips) once.
     * TEXFMT_KILL=<hex>[,<hex>..]: leave textures of those base formats
     * unbound -- find which format a visual artefact comes from. */
    { static int stt = -1; if (stt < 0) { const char* e = getenv("TEXFMT_STATS"); stt = e ? atoi(e) : 0; }
      if (stt) { static u32 seen[2048]; static int ns = 0;   /* TEXFMT_STATS=2: per texture address */
          u32 sig = fmt ^ (w << 8) ^ (h << 20) ^ (mips << 28) ^ (cube << 31) ^ (stt > 1 ? off * 2654435761u : 0);
          int f = 0; for (int i = 0; i < ns; i++) if (seen[i] == sig) f = 1;
          if (!f && ns < 2048) { seen[ns++] = sig;
              fprintf(stderr, "[TEXFMT] fmt=0x%02X base=0x%02X %ux%u mips=%u cube=%d off=0x%X\n",
                      fmt, basef, w, h, mips, cube, off); } }
      static u32 kill[16]; static int nk = -1;
      if (nk < 0) { nk = 0; const char* e = getenv("TEXFMT_KILL");
          while (e && *e && nk < 16) { kill[nk++] = (u32)strtoul(e, (char**)&e, 16); if (*e == ',') e++; } }
      /* TEXFMT_KILL_GATE=<file>: the kill only applies once <file> exists */
      static const char* kg = (const char*)1; static int kon = 0; static u64 kf = ~0ull;
      if (kg == (const char*)1) kg = getenv("TEXFMT_KILL_GATE");
      if (nk && kg && !kon && kf != s_d3d.frame_count) { kf = s_d3d.frame_count;
          FILE* gf = fopen(kg, "rb"); if (gf) { fclose(gf); kon = 1; } }
      if (!kg || kon)
          for (int i = 0; i < nk; i++) if (kill[i] == basef) return -1; }
    int argb = (tl.fmt == RSX_TEXFMT_R8G8B8A8);
    int dxt  = tl.compressed;
    /* Compressed rows are counted in blocks, so keep bpp at 1 for the byte
     * arithmetic the diagnostics below do. */
    u32 bpp = tl.compressed ? 1u : tl.bytes_per_texel;
    /* The DECODED image's format, which is not always the guest's: the packed
     * 16-bit colour formats arrive here unpacked to RGBA8, and DEPTH24_D8 as a
     * float. rsx_texture_layout.h says which class each format byte lands in. */
    DXGI_FORMAT dxfmt = (tl.fmt == RSX_TEXFMT_R8G8B8A8) ? DXGI_FORMAT_R8G8B8A8_UNORM
                      : (tl.fmt == RSX_TEXFMT_R8G8)     ? DXGI_FORMAT_R8G8_UNORM
                      : (tl.fmt == RSX_TEXFMT_BC1)      ? DXGI_FORMAT_BC1_UNORM
                      : (tl.fmt == RSX_TEXFMT_BC2)      ? DXGI_FORMAT_BC2_UNORM
                      : (tl.fmt == RSX_TEXFMT_BC3)      ? DXGI_FORMAT_BC3_UNORM
                      : (tl.fmt == RSX_TEXFMT_R16)      ? DXGI_FORMAT_R16_UNORM
                      : (tl.fmt == RSX_TEXFMT_R16G16)   ? DXGI_FORMAT_R16G16_UNORM
                      : (tl.fmt == RSX_TEXFMT_R16G16F)  ? DXGI_FORMAT_R16G16_FLOAT
                      : (tl.fmt == RSX_TEXFMT_R16G16B16A16F) ? DXGI_FORMAT_R16G16B16A16_FLOAT
                      : (tl.fmt == RSX_TEXFMT_R32F)     ? DXGI_FORMAT_R32_FLOAT
                      : (tl.fmt == RSX_TEXFMT_R32G32B32A32F) ? DXGI_FORMAT_R32G32B32A32_FLOAT
                      : DXGI_FORMAT_R8_UNORM;
    /* DXT data is stored as linear 4x4 block rows (compressed formats are
     * never Morton-swizzled on RSX). Row of blocks = (w/4)*blocksize. */
    u32 blkrow  = dxt ? tl.row_bytes : 0;
    u32 blkrows = dxt ? tl.rows      : 0;
    const u32 key_off = off;         /* lookup key: the offset as bound */
    /* Mip chain. Every texture used to be created with one level, so distant
     * stage surfaces (BoZ grass, rock) were minified from level 0 and
     * sparkled like TV static. Upload the guest's own levels (consecutive
     * after level 0, rsx_texture_mip_chain) for 2D swizzled and DXT
     * textures; cube maps and linear textures keep one level.
     * TEX_NOMIPS=1 = old. */
    static rsx_tex_level s_lv[RSX_MAX_TEXTURE_LEVELS];
    static D3D12_PLACED_SUBRESOURCE_FOOTPRINT s_fp[RSX_MAX_TEXTURE_LEVELS];
    u32 nm = 1; u64 up_total = 0;
    { static int nomips = -1; if (nomips < 0) nomips = getenv("TEX_NOMIPS") ? 1 : 0;
      if (!nomips && !cube && mips > 1 && (dxt || tl.swizzled)) {
          nm = rsx_texture_mip_chain(fmt, w, h, mips, 0, s_lv);
          if (nm > 1) {
              D3D12_RESOURCE_DESC md = {0};
              md.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
              md.Width = w; md.Height = h; md.DepthOrArraySize = 1;
              md.MipLevels = (UINT16)nm; md.Format = dxfmt; md.SampleDesc.Count = 1;
              md.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
              s_d3d.device->lpVtbl->GetCopyableFootprints(s_d3d.device, &md, 0, nm, 0,
                                                           s_fp, NULL, NULL, &up_total);
              /* level 0 is decoded by the code below at offset 0 with its own
               * 256-aligned pitch: only go on if D3D agrees on that layout */
              if (s_fp[0].Offset != 0 ||
                  s_fp[0].Footprint.RowPitch != ((tl.dst_row_bytes + 255) & ~255u))
                  nm = 1;
          } else nm = 1;
      }
      /* MIPDBG=1: each distinct (fmt, size, guest mips) once, with the levels
       * actually created and level 0's footprint vs the decoder's pitch. */
      { static int md = -1; if (md < 0) md = getenv("MIPDBG") ? 1 : 0;
        if (md && mips > 1) { static u32 seen[256]; static int ns = 0;
            u32 sig = fmt ^ (w << 8) ^ (h << 20) ^ (mips << 28); int f = 0;
            for (int i = 0; i < ns; i++) if (seen[i] == sig) f = 1;
            if (!f && ns < 256) { seen[ns++] = sig;
                fprintf(stderr, "[MIPDBG] fmt=0x%02X %ux%u mips=%u -> nm=%u dxt=%d swz=%d cube=%d nomips=%d fp0=%llu/%u want %u%c",
                        fmt, w, h, mips, nm, dxt, tl.swizzled, cube, nomips,
                        (unsigned long long)s_fp[0].Offset, s_fp[0].Footprint.RowPitch,
                        (tl.dst_row_bytes + 255) & ~255u, 10); } } } }
    /* Sparse checksum of a texture's source bytes -- enough to notice an
     * animated surface changing, cheap enough to run on every bind. */
    /* (portable helper tex_csum() -- see above; a statement-expression macro
     * here was a GCC/Clang extension MSVC rejects.) */
    #define TEX_CSUM(base, nbytes) tex_csum((base), (nbytes))
    int slot = -1, freeslot = -1;
    for (int i = 0; i < VP_TEX_SLOTS; i++) {
        VPTexSlot* c = &s_d3d.vp_tex[i];
        if (c->res && c->key == key_off && c->w == w && c->h == h && c->fmt == fmt
            && c->cube == cube && c->nmips == nm) {
            if (c->used) return i;                /* already bound this frame */
            { static int nocache = -1;            /* TEX_NOCACHE=1: always re-upload */
              if (nocache < 0) { const char* e = getenv("TEX_NOCACHE");
                                 nocache = e ? atoi(e) : 0; }
              if (nocache) { slot = i; break; } }
            /* Held from an earlier frame: re-upload only if the guest bytes
             * changed. Most of this scene's textures are static, and converting
             * every one of them every frame was ~70% of the frame's CPU time. */
            u32 nb = dxt ? (blkrow * blkrows) : (w * h * bpp);
            u32 cs = TEX_CSUM(vm_base + c->off, nb);
            if (cs == c->csum) { c->used = 1; return i; }
            slot = i; break;                      /* stale: fall through and redo */
        }
        if (!c->used && freeslot < 0) freeslot = i;
    }
    /* TEX_OFF_BIAS=1: sample the image one whole level-0 BELOW the bound offset.
     * Measured on the Rubber Ducky demo: at the bind offset every texture reads
     * as all-zero, while [off - w*h*bpp, off) holds the image (3800-4160 of 4298
     * sampled bytes non-zero, for four different textures at three sizes). So
     * the offset the guest programs points PAST level 0 rather than at it. */
    /* TEX_OFF_BIAS: 1 = one level-0 below the bound offset, 2 = one full MIP
     * CHAIN above it. The measured upload-to-bind deltas on the Rubber Ducky
     * demo are 0x2AAB00 for a 2MB level 0 and 0x555580 for a 4MB one -- both
     * exactly the mipmap pyramid total (L0 * 4/3), which is what the guest
     * reserves per texture. */
    { static int bias = -1;
      if (bias < 0) { const char* e = getenv("TEX_OFF_BIAS"); bias = e ? atoi(e) : 0; }
      if (bias == 1) { u32 sz = w * h * bpp; if (off > sz) off -= sz; }
      else if (bias >= 2) {
          u32 chain = 0;
          for (u32 mw = w, mh = h; mw && mh; mw >>= 1, mh >>= 1) {
              chain += mw * mh * bpp;
              if (mw == 1 && mh == 1) break;
          }
          /* bias 3: only shift when the bound offset really is empty, so a
           * texture that IS bound correctly keeps its own data. Applying the
           * chain unconditionally fixes the mis-bound majority but breaks any
           * correctly-bound minority, which shows up as objects going black. */
          int shift = 1;
          if (bias >= 3) {
              u32 nz = 0, sz = w * h * bpp;
              for (u32 i = 0; i < sz && i < 0x20000u; i += 97) if (vm_base[off + i]) nz++;
              shift = (nz == 0);
          }
          if (shift) off += chain;
      } }
    /* TEX_REMAP=1: if the bound offset holds nothing, look the image up by size
     * in the VRAM upload registry (cellGcmSys). For a title whose upload address
     * and SET_TEXTURE_OFFSET disagree this puts the real bytes under the sampler
     * without guessing a delta. */
    { static int remap = -1;
      if (remap < 0) { const char* e = getenv("TEX_REMAP"); remap = e ? atoi(e) : 0; }
      if (remap) {
        u32 nz = 0, sz = w * h * bpp;
        for (u32 i = 0; i < sz && i < 0x20000u; i += 97) if (vm_base[off + i]) nz++;
        if (!nz) {
            extern u32 rsx_find_vram_upload(u32);
            u32 alt = rsx_find_vram_upload(sz);
            if (alt) {
                static int _n = 0;
                if (_n++ < 8) fprintf(stderr, "[TEXREMAP] 0x%08X (%ux%u, %u bytes) -> 0x%08X%c",
                                      off, w, h, sz, alt, 10);
                off = alt;
            }
        } } }
    /* A stale cache entry (slot >= 0) re-uses its own slot; otherwise take a
     * free one. Without this the stale path fell through to freeslot and either
     * duplicated the texture into a second slot or bailed when none was free. */
    if (slot < 0 && freeslot < 0) return -1;      /* out of slots this frame */
    /* TEX_SRCDBG=<N>: is the guest memory this slot uploads FROM actually
     * populated? An empty source and a broken sampler both render flat. */
    { static int cap = -1, n = 0;
      if (cap < 0) { const char* e = getenv("TEX_SRCDBG"); cap = e ? atoi(e) : 0; }
      if (cap && n < cap) { n++;
        u32 nz = 0, tot = 0;
        for (u32 i = 0; i < w * h * bpp && i < 0x40000u; i += 61) { tot++; if (vm_base[off + i]) nz++; }
        /* Several of this title's textures are bound at EXACTLY the end address
         * of an upload, so also sample the block immediately BELOW the bind
         * offset: if that holds the image, the bind is one whole texture high. */
        u32 nzb = 0, totb = 0;
        { u32 sz = w * h * bpp; u32 base = (off > sz) ? off - sz : 0;
          for (u32 i = 0; i < sz && i < 0x40000u; i += 61) { totb++; if (vm_base[base + i]) nzb++; } }
        long nearest = 0; u32 found = 0;
        if (!nz) {   /* empty: where IS the data? scan out from the bind offset */
            for (long d = 0x1000; d <= 0x1000000 && !found; d += 0x1000) {
                for (int s = 0; s < 2 && !found; s++) {
                    long a = (long)off + (s ? -d : d);
                    if (a < 0x1000) continue;
                    u32 c = 0;
                    for (u32 i = 0; i < 0x1000u; i += 61) if (vm_base[a + i]) c++;
                    if (c > 8) { nearest = (s ? -d : d); found = c; }
                }
            }
        }
        fprintf(stderr, "[TEXSRC] off=0x%08X %ux%u fmt=0x%02X bpp=%u nonzero=%u/%u"
                        "%s%+ld (page nonzero=%u)\n",
                off, w, h, fmt, bpp, nz, tot,
                nz ? "" : "  nearest data at ", nz ? 0L : nearest, found);
        fprintf(stderr, "[TEXSRC]    block BELOW bind (off-%u): nonzero=%u/%u%c",
                w * h * bpp, nzb, totb, 10);
        /* Walk DOWN in 4KB steps to the first populated page whose predecessor
         * is empty: that is where this texture's data actually begins, and the
         * delta from the bound offset is the rule we are missing. */
        { u32 step = 0x1000, prev_pop = 0; long start_delta = 0;
          for (long d = 0; d >= -(long)(w * h * bpp) * 2; d -= step) {
              u32 a = (u32)((long)off + d); u32 pop = 0;
              if (a < 0x1000) break;
              for (u32 i = 0; i < step; i += 53) if (vm_base[a + i]) pop++;
              if (!pop && prev_pop) { start_delta = d + step; break; }
              prev_pop = pop;
          }
          fprintf(stderr, "[TEXSRC]    data starts at off%+ld (level0=%u bytes)%c",
                  start_delta, w * h * bpp, 10); } } }
    if (slot < 0) slot = freeslot;
    VPTexSlot* t = &s_d3d.vp_tex[slot];
    /* The upload buffer's rows hold the DECODED image, so they are sized from
     * dst_row_bytes -- w * bpp is the source row, which is narrower for any
     * format rsx_texture_decode unpacks. */
    u32 pitch = (tl.dst_row_bytes + 255) & ~255u;
    int fresh = 0;

    /* Also recreate when the CUBE-ness changes: a slot holding a 2D texture of
     * the same dimensions would otherwise be reused with 1 array slice while the
     * cube path copies 6 subresources and writes a 6x upload buffer -- which
     * crashes. */
    if (t->res && (t->w != w || t->h != h || t->fmt != fmt || t->cube != cube
                   || t->nmips != nm)) {
        gpu_release_later(t->res); t->res = NULL;   /* a frame in flight may still sample it */
        if (t->up) { gpu_release_later(t->up); t->up = NULL; }
    }
    if (!t->res) {
        D3D12_HEAP_PROPERTIES hp = {0}; hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC td = {0};
        td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        td.Width = w; td.Height = h;
        td.DepthOrArraySize = cube ? 6 : 1;   /* cube = 6 array slices */
        td.MipLevels = (UINT16)nm;
        td.Format = dxfmt; td.SampleDesc.Count = 1;
        td.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        if (FAILED(s_d3d.device->lpVtbl->CreateCommittedResource(
                s_d3d.device, &hp, D3D12_HEAP_FLAG_NONE, &td,
                D3D12_RESOURCE_STATE_COPY_DEST, NULL,
                &IID_ID3D12Resource, (void**)&t->res)))
            return -1;
        D3D12_HEAP_PROPERTIES hu = {0}; hu.Type = D3D12_HEAP_TYPE_UPLOAD;
        D3D12_RESOURCE_DESC bd = {0};
        bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        bd.Width = (u64)pitch * (dxt ? blkrows : h) * (cube ? 6 : 1);
        if (nm > 1 && up_total > bd.Width) bd.Width = up_total;
        bd.Height = 1; bd.DepthOrArraySize = 1;
        bd.MipLevels = 1; bd.SampleDesc.Count = 1; bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (FAILED(s_d3d.device->lpVtbl->CreateCommittedResource(
                s_d3d.device, &hu, D3D12_HEAP_FLAG_NONE, &bd,
                D3D12_RESOURCE_STATE_GENERIC_READ, NULL,
                &IID_ID3D12Resource, (void**)&t->up))) {
            t->res->lpVtbl->Release(t->res); t->res = NULL; return -1;
        }
        fresh = 1;
    }

    /* Fingerprint the source BEFORE decoding it. The game streams a new
     * character's textures into memory while frames are being replayed; taken
     * after the decode, the fingerprint could already describe the finished
     * data while the upload held the half-written state, and the cache never
     * refreshed it (wrong or colourless models until the character was
     * reloaded). Taken before, any later change mismatches next frame.
     * TEX_CSUM_AFTER=1 = old. */
    u32 pre_csum;
    { u32 nb = dxt ? (blkrow * blkrows) : (w * h * bpp);
      pre_csum = TEX_CSUM(vm_base + off, nb); }
    void* mapped = NULL; D3D12_RANGE nr = {0,0};
    /* BOZ_GPU_OVERLAP: the copy out of this buffer for an earlier frame may not have run yet */
    if (gpu_overlap() && s_d3d.fence->lpVtbl->GetCompletedValue(s_d3d.fence) < t->up_fence) wait_for_gpu();
    if (FAILED(t->up->lpVtbl->Map(t->up, 0, &nr, &mapped)) || !mapped) return -1;
    { static int _tp=0; if (getenv("RTT_DUMP") && _tp++ < 6) {
        const u8* sp = vm_base + off;
        fprintf(stderr, "[TEXUP] off=0x%X fmt=0x%X row0:", off, fmt);
        for (int _b=0;_b<8;_b++) fprintf(stderr, " %02X", sp[_b]);
        fprintf(stderr, "  row240:");
        for (int _b=0;_b<8;_b++) fprintf(stderr, " %02X", sp[240*w*bpp+_b]);
        fprintf(stderr, "  mid:");
        for (int _b=0;_b<8;_b++) fprintf(stderr, " %02X", sp[240*w*bpp+320*bpp+_b]);
        fprintf(stderr, "%s", "\n");
    } }
    /* Swizzled (LN bit 0x20 clear): texels live in Morton/Z-order, not rows.
     * Uploading them as linear rows produced the diagonal-stripe garbage on
     * LBP's loading screen (every texture there is 0x85 swizzled). POT dims
     * only -- the hardware requires that for swizzled textures anyway. */
    int swz = tl.swizzled;
    /* Cube textures store their 6 faces consecutively. Convert each into its own
     * slice of the upload buffer; the conversion below is unchanged and simply
     * runs once per face with off/mapped rebased. */
    const u32 _face_rows  = dxt ? blkrows : h;
    /* The face stride is NOT one mip-0 image: RSX stores each cube face as its
     * own complete mip pyramid, so face f starts a whole pyramid (128-byte
     * aligned) in. Assuming mip-0-sized strides made face 1 land inside face 0's
     * mip chain -- which is exactly what the dumps showed, every face after the
     * first a progressively smaller copy of the first. */
    u32 _face_bytes = dxt ? (blkrow * blkrows) : (w * h * bpp);
    if (cube) {
        u32 total = 0;
        for (u32 lw = w, lh = h, l = 0; l < (mips ? mips : 1u); l++) {
            total += dxt ? (((lw + 3) / 4) * (bpp == 8 ? 16u : 8u) * ((lh + 3) / 4))
                         : (lw * lh * bpp);
            if (lw > 1) lw >>= 1;
            if (lh > 1) lh >>= 1;
        }
        _face_bytes = (total + 127u) & ~127u;
    }
    const u32 _nfaces     = cube ? 6u : 1u;
    const u32 _off0 = off; u8* const _map0 = (u8*)mapped;
    for (u32 _f = 0; _f < _nfaces; _f++) {
    off    = _off0 + _f * _face_bytes;
    if (cube && getenv("CUBEDBG")) { u32 _s=0; const u8* _p = vm_base + off;
        for (u32 _i = 0; _i < _face_bytes; _i += 97) _s = _s*131 + _p[_i];
        fprintf(stderr, "[CUBEFACE] f=%u off=0x%X bytes=%u bpp=%u swz=%d csum=%08X%c",
                _f, off, _face_bytes, bpp, swz, _s, 10); }
    mapped = _map0 + (u64)_f * pitch * _face_rows;
    /* Pixel conversion -- deswizzle, channel order, block copy -- is RSX
     * semantics and lives in rsx_texture_layout.c, so a second backend gets
     * it by calling this rather than porting the loops again. */
    rsx_texture_decode(mapped, pitch, vm_base + off, w, h, &tl,
                       rsx_texture_argb_is_rgba());

    /* The diagnostics below only apply to the linear 8-bit case (Bink video
     * planes); they used to sit inside that branch of the conversion. */
    if (!tl.compressed && tl.bytes_per_texel == 1 && !tl.swizzled) {
        /* MOVIE_FIND=1: when a 640x360 movie plane uploads ZERO, scan a wide
         * guest window for the REAL frame (a 640-wide region with content) so
         * we learn where the video decode actually wrote vs where the texture
         * points -- ends the frame-buffer-address guessing. */
        if (getenv("MOVIE_FIND") && w == 640 && h == 360) {
            extern uint8_t* vm_base;
            const u8* here = vm_base + off;
            u32 hz = 0; for (u32 i=0;i<w*h;i+=137) if (here[i]) { hz=1; break; }
            static int _mf = 0;
            if (!hz && _mf++ < 3) {
                fprintf(stderr, "[movie-find] bound plane ea=0x%X is ZERO; full scan...\n", off);
                /* Scan FULL VRAM + main heap in 0x8000 steps for a 640x360
                 * content block -- NO early cap (the previous found<6 stopped in
                 * the low-VRAM display buffers before ever reaching the movie
                 * region ~0x40E80000). Report the near-plane hits explicitly so
                 * ring-desync (frame present at a DIFFERENT slot) is separable
                 * from decode-never-ran (region entirely zero). */
                struct { u32 lo, hi; const char* tag; } rng[] = {
                    {0x40000000u, 0x41000000u, "VRAM"}, {0x00100000u, 0x10000000u, "MAIN"},
                    {0x48000000u, 0x4A000000u, "BINK"} };  /* Bink working set (handle ~0x4849E760, SPU I/O 0x4847/0x4945) */
                u32 plane_lo = (off > 0x400000u) ? off - 0x400000u : 0;
                u32 plane_hi = off + 0x400000u;
                int found = 0, nearc = 0;
                for (int r = 0; r < (int)(sizeof(rng)/sizeof(rng[0])); r++) {
                    u32 best_a = 0, best_nz = 0; u32 best_span = 0;
                    for (u32 a = rng[r].lo; a + w*h < rng[r].hi; a += 0x8000) {
                        const u8* p = vm_base + a;
                        u32 nz = 0; u8 mn2 = 255, mx2 = 0;
                        for (u32 i = 0; i < w*h; i += 257) { u8 v = p[i]; if (v) nz++; if (v<mn2) mn2=v; if (v>mx2) mx2=v; }
                        u32 span = mx2 - mn2;
                        if (nz > best_nz) { best_nz = nz; best_a = a; best_span = span; }
                        if (nz > 400 && span > 60) {  /* looks like image content */
                            int isnear = (a >= plane_lo && a <= plane_hi);
                            if (isnear) nearc++;
                            if (found < 40)
                                fprintf(stderr, "[movie-find]   CONTENT @0x%08X (%s) nz=%u span=%u%s\n",
                                        a, rng[r].tag, nz, span, isnear ? " <== NEAR bound plane" : "");
                            found++;
                        }
                    }
                    /* Always report the densest block in this range even below the
                     * content threshold -- the MM intro fades in from black, so the
                     * real first frames are low-span and would otherwise be invisible. */
                    fprintf(stderr, "[movie-find]   %s best @0x%08X nz=%u span=%u%s\n",
                            rng[r].tag, best_a, best_nz, best_span,
                            (best_a >= plane_lo && best_a <= plane_hi) ? " <== NEAR bound plane" : "");
                    /* Dump the densest block as a 640x360 grayscale BMP so the
                     * "is this the decoded movie frame" question is answered by
                     * eye. One dump per range per process. */
                    if (best_nz > 400 && best_span > 40) {
                        static int _bd[4] = {0,0,0,0};
                        if (r < 4 && !_bd[r]) { _bd[r] = 1;
                            const u8* sp = vm_base + best_a;
                            char pn[128];
                            snprintf(pn, sizeof(pn), "binkscan_%s_%08X.bmp", rng[r].tag, best_a);
                            FILE* f = fopen(pn, "wb");
                            if (f) {
                                u32 rowb = w*3, rowp = (rowb+3)&~3u, fsz = 54 + rowp*h;
                                u8 hd[54] = {'B','M'};
                                hd[2]=(u8)fsz; hd[3]=(u8)(fsz>>8); hd[4]=(u8)(fsz>>16); hd[5]=(u8)(fsz>>24);
                                hd[10]=54; hd[14]=40;
                                hd[18]=(u8)w; hd[19]=(u8)(w>>8); hd[22]=(u8)h; hd[23]=(u8)(h>>8);
                                hd[26]=1; hd[28]=24;
                                fwrite(hd,1,54,f);
                                for (int y=(int)h-1; y>=0; y--) {
                                    const u8* srow = sp + (u64)y*w;
                                    for (u32 x=0;x<w;x++){ u8 px[3]; px[0]=px[1]=px[2]=srow[x]; fwrite(px,1,3,f); }
                                    { u8 z[3]={0,0,0}; fwrite(z,1,rowp-rowb,f); }
                                }
                                fclose(f);
                                fprintf(stderr, "[movie-find]   dumped %s\n", pn);
                            }
                        }
                    }
                }
                fprintf(stderr, "[movie-find]   total=%d near-plane=%d (window 0x%X..0x%X)\n",
                        found, nearc, plane_lo, plane_hi);
                if (!found) fprintf(stderr, "[movie-find]   no 640x360 content block (>thresh) found anywhere\n");
            }
        }
        /* TEX_SAVE=1: also dump wide B8 uploads (Bink video planes are B8 --
         * the Y plane IS the movie frame in grayscale) + a content stat, so
         * "is the decoder producing pixels" is answerable by looking at a BMP. */
        if (getenv("TEX_SAVE") && w >= 256) {
            static int _bs = 0;
            const u8* sp = vm_base + off;
            u32 nz = 0; u8 mn = 255, mx = 0;
            for (u32 i = 0; i < w * h; i += 17) {
                u8 v = sp[i]; if (v) nz++; if (v < mn) mn = v; if (v > mx) mx = v;
            }
            fprintf(stderr, "[TEXB8] off=0x%X %ux%u nz=%u/%u min=%u max=%u\n",
                    off, w, h, nz, (w * h) / 17, mn, mx);
            if (_bs < 8 && mx > mn) { _bs++;
                char pn[128];
                snprintf(pn, sizeof(pn), "texb8_%08X_%ux%u_%d.bmp", off, w, h, _bs);
                FILE* f = fopen(pn, "wb");
                if (f) {
                    u32 rowb = w * 3, rowp = (rowb + 3) & ~3u;
                    u32 fsz = 54 + rowp * h;
                    u8 hd[54] = {'B','M'};
                    hd[2]=(u8)fsz; hd[3]=(u8)(fsz>>8); hd[4]=(u8)(fsz>>16); hd[5]=(u8)(fsz>>24);
                    hd[10]=54; hd[14]=40;
                    hd[18]=(u8)w; hd[19]=(u8)(w>>8); hd[22]=(u8)h; hd[23]=(u8)(h>>8);
                    hd[26]=1; hd[28]=24;
                    fwrite(hd, 1, 54, f);
                    for (int y = (int)h - 1; y >= 0; y--) {
                        const u8* srow = sp + (u64)y * w;
                        for (u32 x = 0; x < w; x++) {
                            u8 px[3]; px[0]=px[1]=px[2]=srow[x];
                            fwrite(px, 1, 3, f);
                        }
                        { u8 z[3] = {0,0,0}; fwrite(z, 1, rowp - rowb, f); }
                    }
                    fclose(f);
                    fprintf(stderr, "[TEX_SAVE] %s\n", pn);
                }
            }
        }
    }
    /* TEX_SAVE=1: dump the first few converted ARGB uploads as BMPs (rgb +
     * alpha channel separately) -- ground-truth for "is the guest texture
     * wrong or is the sampling wrong" questions (wave's hue palette). */
    if (argb && _f + 1 == _nfaces && getenv("TEX_SAVE")) { static int _ts = 0; if (_ts < 8) { _ts++;
        /* For a cube, write every face: the point of the dump is to check the
         * assumed 6-face layout against the game's cubemap art. */
        for (u32 _face = 0; _face < _nfaces; _face++)
        for (int pass = 0; pass < 2; pass++) {
            char pn[128];
            if (_nfaces > 1)
                snprintf(pn, sizeof(pn), "cube_%08X_%ux%u_f%u_%s.bmp", _off0, w, h,
                         _face, pass ? "a" : "rgb");
            else
                snprintf(pn, sizeof(pn), "tex_%08X_%ux%u_%s.bmp", off, w, h,
                     pass ? "a" : "rgb");
            FILE* f = fopen(pn, "wb");
            if (f) {
                u32 rowb = w * 3, rowp = (rowb + 3) & ~3u;
                u32 fsz = 54 + rowp * h;
                u8 hd[54] = {'B','M'};
                hd[2]=(u8)fsz; hd[3]=(u8)(fsz>>8); hd[4]=(u8)(fsz>>16); hd[5]=(u8)(fsz>>24);
                hd[10]=54; hd[14]=40;
                hd[18]=(u8)w; hd[19]=(u8)(w>>8); hd[22]=(u8)h; hd[23]=(u8)(h>>8);
                hd[26]=1; hd[28]=24;
                fwrite(hd, 1, 54, f);
                for (int y = (int)h - 1; y >= 0; y--) {
                    const u8* srow = _map0 + (u64)_face * pitch * _face_rows
                                     + (u64)y * pitch;
                    for (u32 x = 0; x < w; x++) {
                        u8 px[3];
                        if (pass) { px[0]=px[1]=px[2]=srow[x*4+3]; }
                        else { px[0]=srow[x*4+2]; px[1]=srow[x*4+1]; px[2]=srow[x*4+0]; }
                        fwrite(px, 1, 3, f);
                    }
                    { u8 z[3] = {0,0,0}; fwrite(z, 1, rowp - rowb, f); }
                }
                fclose(f);
                fprintf(stderr, "[TEX_SAVE] %s\n", pn);
            }
        }
    } }
    /* TEX_AVGDBG=1: one line per distinct bound texture offset with its average
     * source colour. duck.tga is overwhelmingly yellow (avg ~243,191,23), so this
     * says whether the duck's image is bound at all -- and if it is, the duck is
     * being drawn somewhere and the question is where, not whether. */
    { static int avgd = -1;
      if (avgd < 0) { const char* e = getenv("TEX_AVGDBG"); avgd = e ? atoi(e) : 0; }
      if (avgd && !dxt && bpp == 4) {
        static u32 seen[64]; static int nseen = 0;
        int known = 0;
        for (int i2 = 0; i2 < nseen; i2++) if (seen[i2] == off) { known = 1; break; }
        if (!known && nseen < 64) {
            seen[nseen++] = off;
            /* Report the source as R,G,B,A -- the layout TEX_RGBA uploads (PSGL
             * writes GL_RGBA/UNSIGNED_INT_8_8_8_8, so bytes land R,G,B,A). Alpha
             * matters as much as colour here: a blended surface whose alpha is a
             * flat 255 renders opaque no matter how correct the blend state is. */
            u64 sr = 0, sg = 0, sb = 0, sa = 0; u32 cnt = 0, amin = 255, amax = 0;
            for (u32 i2 = 0; i2 + 3 < w * h * 4u; i2 += 4 * 37) {
                const u8* q = vm_base + off + i2;
                sr += q[0]; sg += q[1]; sb += q[2]; sa += q[3]; cnt++;
                if (q[3] < amin) amin = q[3];
                if (q[3] > amax) amax = q[3];
            }
            if (cnt) fprintf(stderr, "[TEXAVG] raw=0x%08X %4ux%-4u fmt=0x%02X"
                                     " avgRGBA=(%3u,%3u,%3u,%3u) alpha[%u..%u]%c",
                             key_off, w, h, fmt, (u32)(sr/cnt), (u32)(sg/cnt),
                             (u32)(sb/cnt), (u32)(sa/cnt), amin, amax, 10);
        }
      } }
    /* Content-identify the duck's texture so filters can say "duck". */
    if (!dxt && bpp == 4 && w == 512 && h == 512 && s_duck_raw != key_off) {
        u64 ar = 0, ag = 0, ab = 0; u32 n = 0;
        for (u32 i2 = 0; i2 + 3 < w * h * 4u; i2 += 4 * 211) {
            const u8* q = vm_base + off + i2;
            ar += q[0]; ag += q[1]; ab += q[2]; n++;
        }
        if (n && ar/n > 200 && ag/n > 140 && ab/n < 90) {
            s_duck_off = key_off;
            { static u32 last = 0; if (last != key_off) { last = key_off;
                fprintf(stderr, "[DUCKTEX] resolved=0x%08X identified by content%c", key_off, 10); } }
        }
    }
    /* TEX_HILITE=1: paint the duck's texture pure red. duck.tga is overwhelmingly
     * yellow (avg 243,191,23); with the R,G,B,A source order that is bytes
     * s[0] high, s[1] mid, s[2] low. Flooding it with an unmistakable colour
     * answers "where on screen is the duck drawn" directly, which neither the
     * vertex data nor a pixel count can. Diagnostic only. */
    { static int hil = -1;
      if (hil < 0) { const char* e = getenv("TEX_HILITE"); hil = e ? atoi(e) : 0; }
      if (hil && !dxt && bpp == 4 && w == 512 && h == 512) {
        u64 sr = 0, sg = 0, sb = 0; u32 cnt = 0;
        for (u32 i2 = 0; i2 + 3 < w * h * 4u; i2 += 4 * 37) {
            const u8* q = vm_base + off + i2;
            sr += q[0]; sg += q[1]; sb += q[2]; cnt++;
        }
        if (cnt) {
            u32 ar = (u32)(sr/cnt), ag = (u32)(sg/cnt), ab = (u32)(sb/cnt);
            if (ar > 200 && ag > 140 && ab < 90) {
                for (u32 y = 0; y < h; y++) {
                    u8* drow = (u8*)mapped + (u64)y * pitch;
                    for (u32 x = 0; x < w; x++) {
                        drow[x*4+0] = 0xFF; drow[x*4+1] = 0x00;
                        drow[x*4+2] = 0x00; drow[x*4+3] = 0xFF;
                    }
                }
                { static int _n = 0; if (_n++ < 4)
                    fprintf(stderr, "[TEXHILITE] duck texture off=0x%08X avg=(%u,%u,%u) -> red%c",
                            off, ar, ag, ab, 10); }
            }
        }
      } }
    /* TEX_MARKEMPTY=1: paint any texture whose guest source is entirely zero a
     * flat magenta instead of uploading the empty bytes. An unresolved texture
     * and a legitimately black surface are indistinguishable on screen, so this
     * says WHICH geometry is missing its image -- diagnostic only. */
    { static int mark = -1;
      if (mark < 0) { const char* e = getenv("TEX_MARKEMPTY"); mark = e ? atoi(e) : 0; }
      if (mark && !dxt) {
        u32 nz = 0, sz = w * h * bpp;
        for (u32 i2 = 0; i2 < sz && i2 < 0x40000u; i2 += 61) if (vm_base[off + i2]) nz++;
        if (!nz) {
            for (u32 y = 0; y < h; y++) {
                u8* drow = (u8*)mapped + (u64)y * pitch;
                for (u32 x = 0; x < w; x++) {
                    /* Pure RED. Magenta collided with this title's wall tint,
                     * so the marker was indistinguishable from real geometry. */
                    drow[x*4+0] = 0xFF; drow[x*4+1] = 0x00;
                    drow[x*4+2] = 0x00; drow[x*4+3] = 0xFF;
                }
            }
            { static int _n = 0; if (_n++ < 8)
                fprintf(stderr, "[TEXEMPTY] off=0x%08X %ux%u fmt=0x%02X -> magenta%c",
                        off, w, h, fmt, 10); }
        }
      } }
    }   /* end per-face conversion */
    off = _off0; mapped = _map0;
    for (u32 l = 1; l < nm; l++)
        rsx_texture_decode((u8*)mapped + s_fp[l].Offset, s_fp[l].Footprint.RowPitch,
                           vm_base + off + s_lv[l].offset, s_lv[l].w, s_lv[l].h,
                           &s_lv[l].tl, rsx_texture_argb_is_rgba());
    /* MIP_TINT=1 (diagnostic): paint levels 1.. in solid colours (1 red,
     * 2 green, 3 blue, 4 yellow, 5+ magenta) to see which level a surface
     * samples, and whether mips are used at all. */
    { static int mt = -1; if (mt < 0) mt = getenv("MIP_TINT") ? 1 : 0;
      if (mt) for (u32 l = 1; l < nm; l++) {
          static const u16 c565[5] = { 0xF800, 0x07E0, 0x001F, 0xFFE0, 0xF81F };
          static const u8 c8888[5][4] = { {255,0,0,255}, {0,255,0,255}, {0,0,255,255},
                                          {255,255,0,255}, {255,0,255,255} };
          u32 ci = l - 1 < 4 ? l - 1 : 4;
          u8* base = (u8*)mapped + s_fp[l].Offset;
          u32 rows = s_fp[l].Footprint.Height, rp = s_fp[l].Footprint.RowPitch;
          if (dxt) {
              u32 bs = (tl.fmt == RSX_TEXFMT_BC1) ? 8u : 16u;
              u32 bw = (s_lv[l].w + 3) / 4, bh = (s_lv[l].h + 3) / 4;
              u8 blk[16]; memset(blk, 0, sizeof blk);
              u8* cb = blk + (bs == 16 ? 8 : 0);
              if (bs == 16 && tl.fmt == RSX_TEXFMT_BC3) { blk[0] = 255; blk[1] = 255; }
              if (bs == 16 && tl.fmt != RSX_TEXFMT_BC3) memset(blk, 0xFF, 8);
              cb[0] = (u8)c565[ci]; cb[1] = (u8)(c565[ci] >> 8);
              cb[2] = (u8)c565[ci]; cb[3] = (u8)(c565[ci] >> 8);
              for (u32 y = 0; y < bh; y++)
                  for (u32 x = 0; x < bw; x++) memcpy(base + (u64)y * rp + x * bs, blk, bs);
          } else if (tl.dst_bytes_per_texel == 4) {
              for (u32 y = 0; y < rows; y++)
                  for (u32 x = 0; x < s_lv[l].w; x++) memcpy(base + (u64)y * rp + x * 4, c8888[ci], 4);
          }
      } }
    t->up->lpVtbl->Unmap(t->up, 0, NULL);
    t->up_fence = s_fence_seq + 1;   /* the copy below is recorded now; any later Signal comes after it */

    if (!fresh) {   /* reused resource: PSR -> COPY_DEST first */
        D3D12_RESOURCE_BARRIER b = {0};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition.pResource = t->res;
        b.Transition.StateBefore = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        b.Transition.StateAfter  = D3D12_RESOURCE_STATE_COPY_DEST;
        b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        s_d3d.cmd_list->lpVtbl->ResourceBarrier(s_d3d.cmd_list, 1, &b);
    }
    D3D12_TEXTURE_COPY_LOCATION dst = {0}, src = {0};
    dst.pResource = t->res; dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    src.pResource = t->up;  src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    src.PlacedFootprint.Footprint.Format   = dxfmt;
    src.PlacedFootprint.Footprint.Width    = w;
    src.PlacedFootprint.Footprint.Height   = h;
    src.PlacedFootprint.Footprint.Depth    = 1;
    src.PlacedFootprint.Footprint.RowPitch = pitch;
    for (u32 _f = 0; _f < _nfaces; _f++) {
        dst.SubresourceIndex        = _f;      /* cube face = array slice */
        src.PlacedFootprint.Offset  = (u64)_f * pitch * _face_rows;
        s_d3d.cmd_list->lpVtbl->CopyTextureRegion(s_d3d.cmd_list, &dst, 0, 0, 0, &src, NULL);
    }
    for (u32 l = 1; l < nm; l++) {
        dst.SubresourceIndex = l;
        src.PlacedFootprint = s_fp[l];
        s_d3d.cmd_list->lpVtbl->CopyTextureRegion(s_d3d.cmd_list, &dst, 0, 0, 0, &src, NULL);
    }
    {
        D3D12_RESOURCE_BARRIER b = {0};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition.pResource = t->res;
        b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
        b.Transition.StateAfter  = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        s_d3d.cmd_list->lpVtbl->ResourceBarrier(s_d3d.cmd_list, 1, &b);
    }
    /* SRV at heap slot 1+slot */
    D3D12_SHADER_RESOURCE_VIEW_DESC sv = {0};
    sv.Format = dxfmt;
    sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    /* RSX B8 replicates the byte into all four channels (dbgfont's FP reads
     * coverage from .w); DXGI R8 defaults to (r,0,0,1), so swizzle (R,R,R,R)
     * = encoded 0x1000 (component 0 in all lanes + always-set bit). ARGB8
     * keeps the identity mapping. */
    sv.Shader4ComponentMapping = (basef == 0x81) ? 0x1000 : D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    sv.Texture2D.MipLevels = nm;
    D3D12_CPU_DESCRIPTOR_HANDLE sh;
    s_d3d.srv_heap->lpVtbl->GetCPUDescriptorHandleForHeapStart(s_d3d.srv_heap, &sh);
    sh.ptr += (u64)(TEX_SRV_BASE + slot) * s_d3d.srv_inc;
    if (cube) {
        sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBE;
        sv.TextureCube.MipLevels = 1;
        sv.TextureCube.MostDetailedMip = 0;
        sv.TextureCube.ResourceMinLODClamp = 0.0f;
    }
    s_d3d.device->lpVtbl->CreateShaderResourceView(s_d3d.device, t->res, &sv, sh);

    t->off = off; t->key = key_off; t->w = w; t->h = h; t->fmt = fmt;
    t->cube = cube; t->used = 1; t->nmips = nm;
    { static int after = -1; if (after < 0) after = getenv("TEX_CSUM_AFTER") ? 1 : 0;
      u32 nb = dxt ? (blkrow * blkrows) : (w * h * bpp);
      t->csum = after ? TEX_CSUM(vm_base + off, nb) : pre_csum; }
    #undef TEX_CSUM
    return slot;
}

/* ---------------------------------------------------------------------------
 * Render-to-texture: offscreen RT pool.
 *
 * Draws/clears targeting a non-display surface (SET_SURFACE_COLOR_xOFFSET
 * not registered via cellGcmSetDisplayBuffer) render into a pooled RGBA8
 * texture keyed by the surface's resolved vm offset; a later draw binding a
 * texture at that offset samples the RT directly instead of guest memory.
 * RGBA8 for every RT (even half-float guest surfaces) keeps the existing
 * PSO/RTV formats -- values clamp to [0,1], which demosaic's RGB data fits.
 * -----------------------------------------------------------------------*/

/* INTERP_DIAG=<file> (frame-interpolation feasibility): keeps a CPU copy of every draw's VP constants
 * for this frame and the last, matches each draw to the previous frame's same draw (same programs,
 * target, counts, first textures; in order, small lookahead) and writes per frame:
 *   frame draws matched changed_pairs avg_changed_regs max_delta big_jumps loose_matched
 * changed_pairs = matched draws whose constants moved (what interpolation would blend);
 * big_jumps = pairs with a change > 50 units (camera cuts / teleports: don't blend those). */
#define IDIAG_REGS RSX_MAX_VERTEX_CONSTANTS
static float* s_idiag_c[2];          /* [draw][512][4] per parity */
static u64*   s_idiag_key[2];
static u32    s_idiag_n[2];
static int    s_idiag_cur;
static FILE*  s_idiag_f;
static int idiag_on(void)
{
    static int on = -1;
    if (on < 0) {
        const char* e = getenv("INTERP_DIAG");
        on = 0;
        if (e && *e && (s_idiag_f = fopen(e, "w")) != NULL) {
            for (int p = 0; p < 2; p++) {
                s_idiag_c[p] = (float*)malloc((size_t)MAX_DRAWS * IDIAG_REGS * 16);
                s_idiag_key[p] = (u64*)calloc(MAX_DRAWS, sizeof(u64));
            }
            on = s_idiag_c[0] && s_idiag_c[1] && s_idiag_key[0] && s_idiag_key[1];
        }
    }
    return on;
}
static void interp_diag_capture(u32 slot, const void* consts)
{
    if (!idiag_on() || slot >= MAX_DRAWS) return;
    memcpy(s_idiag_c[s_idiag_cur] + (size_t)slot * IDIAG_REGS * 4, consts, IDIAG_REGS * 16);
}
static u64 idiag_key(const D3D12DrawRecord* d)
{
    u64 h = 1469598103934665603ull;
    /* Code hash and target SIZE, not addresses: the title double-buffers its FP ucode and surfaces,
     * so the same object's addresses alternate frame to frame. */
    const u32 f[] = { (u32)d->vs_idx, d->fp_hash, d->rt_off ? 1u : 0u, d->rt_w, d->rt_h, d->vertex_count,
                      d->index_count, (u32)d->indexed, d->tex[0].w, d->tex[0].h, (u32)d->is_clear, (u32)d->is_copy,
                      d->topology };
    for (unsigned i = 0; i < sizeof f / sizeof f[0]; i++) { h ^= f[i]; h *= 1099511628211ull; }
    return h;
}
static void interp_diag_frame(void)
{
    static u32 frame;
    if (!idiag_on()) return;
    int c = s_idiag_cur, p = c ^ 1;
    u32 n = s_d3d.draw_count < MAX_DRAWS ? s_d3d.draw_count : MAX_DRAWS;
    for (u32 i = 0; i < n; i++) s_idiag_key[c][i] = idiag_key(&s_d3d.draws[i]);
    s_idiag_n[c] = n;
    static u64 lkey[2][MAX_DRAWS];   /* loose key: programs + target + topology only */
    static unsigned char used[MAX_DRAWS], lused[MAX_DRAWS];
    for (u32 i = 0; i < n; i++) {
        const D3D12DrawRecord* d = &s_d3d.draws[i];
        lkey[c][i] = ((u64)(u32)d->vs_idx << 48) ^ ((u64)d->fp_hash << 16) ^ ((u64)d->topology << 60);
    }
    memset(used, 0, sizeof used); memset(lused, 0, sizeof lused);
    u32 matched = 0, lmatched = 0, real = 0, changed = 0, regs = 0, big = 0;
    float maxd = 0.0f;
    for (u32 i = 0; i < n; i++) {
        const D3D12DrawRecord* d = &s_d3d.draws[i];
        if (d->is_clear || d->is_copy) continue;
        real++;
        for (u32 j = 0; j < s_idiag_n[p]; j++)
            if (!lused[j] && lkey[p][j] == lkey[c][i]) { lused[j] = 1; lmatched++; break; }
        for (u32 j = 0; j < s_idiag_n[p]; j++) {
            if (used[j] || s_idiag_key[p][j] != s_idiag_key[c][i]) continue;
            used[j] = 1;
            matched++;
            const float* a = s_idiag_c[c] + (size_t)s_d3d.draws[i].cb_slot * IDIAG_REGS * 4;
            const float* b = s_idiag_c[p] + (size_t)j * IDIAG_REGS * 4;   /* prev frame: slot == record index */
            u32 r = 0; float md = 0.0f;
            for (u32 k = 0; k < IDIAG_REGS; k++) {
                const float* x = a + k * 4; const float* y = b + k * 4;
                if (memcmp(x, y, 16) == 0) continue;
                r++;
                for (int q = 0; q < 4; q++) { float dd = fabsf(x[q] - y[q]); if (dd == dd && dd > md) md = dd; }
            }
            if (r) { changed++; regs += r; if (md > maxd) maxd = md; if (md > 50.0f) big++; }
            break;
        }
    }
    fprintf(s_idiag_f, "%u %u %u %u %.1f %.3f %u %u\n", frame, real, matched, changed,
            changed ? (double)regs / changed : 0.0, (double)maxd, big, lmatched);
    if ((frame & 63) == 0) fflush(s_idiag_f);
    frame++;
    s_idiag_cur = p;
}

/* INTERP_FPS=<60|90|120|...>: high-fps display by interpolation. The game still runs at 30; each of its
 * frames is shown k = INTERP_FPS/30 times, with every draw's VP constants (camera, model and bone
 * transforms) blended from the previous game frame's same draw: LERP(prev, cur, m/k), m = 1..k.
 *  - render_frame (the flip) matches this frame's draws to the last frame's (same VS, FP code hash,
 *    target size, counts, first texture size; in order) and draws/presents m = 1;
 *  - while the game's 30 fps lock holds the FIFO on its post-flip semaphore, cellGcmSys calls
 *    rsx_d3d12_interp_tick(), which replays the same draw list for m = 2..k as each slot falls due.
 * m = k is the game's own frame exactly, so the picture is one game frame behind. Unmatched draws
 * (objects appearing / leaving) use their own constants. Off by default. */
static int    s_present_this_frame;        /* defined (= 1) with the present path below */
u32    g_ip_cuts;                          /* INTERP_DBG: frames treated as camera cuts */
double g_ip_replay_ms;                     /* INTERP_DBG: time spent replaying */
double g_ip_write_ms, g_ip_present_ms, g_ip_gpu_ms;   /* INTERP_DBG: replay split (blend, Present, GPU wait) */
double g_ip_setup_ms, g_ip_post_ms;       /* INTERP_DBG: render_frame start->VP pass, VP pass->submit */
static double s_ip_rt0, s_ip_rt1;
u32    g_ip_missed;                        /* INTERP_DBG: slots a new game frame overtook */
double g_ip_late_ms, g_ip_late_max;        /* INTERP_DBG: replay start delay past the slot time */
double g_ip_real_ms;                       /* INTERP_DBG: present-thread time in real (non-replay) frames */
static int    s_ip_k = -1;                 /* frames shown per game frame; < 2 = off */
/* Three constant copies: the frame being shown (cur), the one before (prev) and the one the
 * game is already recording -- BoZ issues the next frame's offscreen passes before the
 * post-flip semaphore, so recording overlaps the replays. */
static float* s_ipc[3];                    /* per-slot VP constant copies [MAX_DRAWS][512][4] */
static int    s_ipw;                       /* capture buffer for the frame being recorded */
static D3D12DrawRecord* s_ip_draws;        /* the shown frame's draw records (recording reuses s_d3d.draws) */
static D3D12DrawRecord* s_ip_live;         /* the next frame's records, parked during a replay */
static u64*   s_ipk[2];                    /* draw keys per record */
static u32*   s_ips[2];                    /* cb_slot per record */
static u32    s_ipn[2];
static int    s_ipkc;                      /* key set of the current frame */
static int*   s_ip_map;                    /* current record -> previous record, -1 = none */
static int    s_ip_ready, s_ip_slot, s_ip_replay, s_ip_parity;
static u32    s_ip_n, s_ip_offs[4];
static const float *s_ip_curp, *s_ip_prevp;
static const u32*   s_ip_prevs;            /* previous frame's cb_slot per record (fixed at frame start) */
static double s_ip_t0, s_ip_T = 1000.0 / 30.0;
static volatile int s_ip_req = -1;        /* F9 (window thread): display fps to switch to */
static void ip_set(int fps)
{
    int k = fps >= 60 ? fps / 30 : 0;
    if (k > 8) k = 8;
    if (k >= 2 && !s_ip_map) {
        for (int p = 0; p < 3; p++)
            s_ipc[p] = (float*)malloc((size_t)MAX_DRAWS * RSX_MAX_VERTEX_CONSTANTS * 16);
        for (int p = 0; p < 2; p++) {
            s_ipk[p] = (u64*)calloc(MAX_DRAWS, sizeof(u64));
            s_ips[p] = (u32*)calloc(MAX_DRAWS, sizeof(u32));
        }
        s_ip_draws = (D3D12DrawRecord*)malloc(sizeof(D3D12DrawRecord) * MAX_DRAWS);
        s_ip_live = (D3D12DrawRecord*)malloc(sizeof(D3D12DrawRecord) * MAX_DRAWS);
        s_ip_map = (int*)calloc(MAX_DRAWS, sizeof(int));
        if (!s_ipc[0] || !s_ipc[1] || !s_ipc[2] || !s_ipk[0] || !s_ipk[1] || !s_ips[0] || !s_ips[1] ||
            !s_ip_draws || !s_ip_live || !s_ip_map) {
            s_ip_map = NULL; k = 0;
        }
    }
    if (k >= 2 && s_ip_k < 2) s_ipn[0] = s_ipn[1] = 0;   /* turned on: no stale "previous frame" */
    s_ip_k = k;
    s_ip_ready = 0;
    printf("[INTERP] display %d fps%s\n", k >= 2 ? k * 30 : 30,
           k >= 2 ? " (game frames blended from the last)" : " (off)");
}
static int ip_on(void)
{
    if (s_ip_k < 0) { const char* e = getenv("INTERP_FPS"); ip_set(e ? atoi(e) : 30); }
    return s_ip_k >= 2;
}
/* Display fps is chosen in the F9 menu (s_ip_req); applied at the next game frame (interp_begin_frame). */
#include "rsx_d3d12_display.inc"
static void interp_capture(u32 slot, const void* consts)
{
    if (!ip_on() || slot >= MAX_DRAWS) return;
    memcpy(s_ipc[s_ipw] + (size_t)slot * RSX_MAX_VERTEX_CONSTANTS * 4, consts, RSX_MAX_VERTEX_CONSTANTS * 16);
}
static u32 ip_fp_hash(u32 fp_addr)
{
    extern uint8_t* vm_base;
    extern u32 cellGcmResolveLocated(int local, u32 offset);
    if (!fp_addr || !vm_base) return 0;
    u32 off = cellGcmResolveLocated((fp_addr & 0x3u) == 1, fp_addr & ~0x3u);
    return off == 0xFFFFFFFFu ? 0 : rsx_fp_code_hash(vm_base + off, 4096);
}
/* Write this frame's constants blended toward the last frame's by alpha into the upload slots the
 * recorded draws read. */
/* A clear only touches the guest's scissor rectangle (the RSX clips CLEAR_SURFACE to it). The
 * shadow map is an atlas of three tiles, cleared and redrawn one tile at a time: clearing the
 * whole surface for each tile wiped the tiles drawn before it (shadows of other characters
 * missing or flickering, at any frame rate). Returns 1 and the rectangle in target pixels when
 * the clear is partial, 0 for a whole-surface clear. CLEAR_NOSCISSOR=1 = old. */
static u8 s_vr_head[MAX_DRAWS][12];   /* VTXRACE: first position of a non-indexed draw as recorded */
static UINT clr_rect(const D3D12DrawRecord* dr, D3D12_RECT* r)
{
    static int off = -1;
    if (off < 0) off = getenv("CLEAR_NOSCISSOR") ? 1 : 0;
    if (off || !dr->sc_w || !dr->sc_h) return 0;
    if (dr->sc_x == 0 && dr->sc_y == 0 && (!dr->rt_w || dr->sc_w >= dr->rt_w) && (!dr->rt_h || dr->sc_h >= dr->rt_h)) return 0;
    u32 x1 = dr->sc_x + dr->sc_w, y1 = dr->sc_y + dr->sc_h;
    if (dr->rt_w && x1 > dr->rt_w) x1 = dr->rt_w;
    if (dr->rt_h && y1 > dr->rt_h) y1 = dr->rt_h;
    if (x1 <= dr->sc_x || y1 <= dr->sc_y) return 0;
    r->left = (LONG)SC(dr->sc_x); r->top = (LONG)SC(dr->sc_y); r->right = (LONG)SC(x1); r->bottom = (LONG)SC(y1);
    { static int n = 0; if (n++ < 12) fprintf(stderr, "[CLEAR] partial clear rt=%X %ux%u flags=%X scissor %u,%u %ux%u%c",
                                              dr->rt_off, dr->rt_w, dr->rt_h, dr->clr_flags, dr->sc_x, dr->sc_y, dr->sc_w, dr->sc_h, 10); }
    return 1;
}
/* Registers of a paired draw that are NOT blended (bit per register), see ip_freeze(). */
static u32 s_ip_frz[MAX_DRAWS][16];
static u32 s_ip_alt[MAX_DRAWS][16];        /* of those: back-and-forth registers (kept whatever the sharing test says) */
static unsigned short s_ip_shc[8192];      /* how many draws share one register change (register, old value, new value) */
/* Live A/B of ONE feature: AB_LIVE=1 AB_WHAT=<name>; in phase A (no "ab_b" file) that feature is off. */
int boz_ab_phase(void);
int boz_ab_off(const char* what)
{
    static const char* w; static int init;
    if (!init) { w = getenv("AB_WHAT"); init = 1; }
    return w && !strcmp(w, what) && boz_ab_phase() == 0;
}
static int s_ip_wr_replay;   /* interp_write is filling an IN-BETWEEN frame's constants (not the real frame's slot 1) */
static void ip_vs_use(const D3D12DrawRecord* d, const u32** cuse, int* cidx);   /* below */
static const u32 s_cuse_all[16];
#define IPW_USED(cuse, r) (((cuse)[(r) >> 5] >> ((r) & 31)) & 1u)
static void interp_write(const D3D12DrawRecord* recs, float alpha)
{
    /* BOZ_GPU_OVERLAP: only an in-between frame writes into its own region (2 + s_ip_rr). The real frame's blend
     * (slot 1, from interp_begin_frame) goes into the real frame's own parity slots, as without overlap: it used
     * to go into the in-between region too, while the previous in-between frame could still be reading it on the
     * GPU -> one-frame flashes and black frames (FLASHMON, RESUME 37). */
    const int own = gpu_overlap() && s_ip_wr_replay;
    for (u32 i = 0; i < s_ip_n; i++) {
        const D3D12DrawRecord* d = &recs[i];
        if (d->is_clear || d->is_copy || d->cb_slot >= MAX_DRAWS) continue;
        const float* c = s_ip_curp + (size_t)d->cb_slot * RSX_MAX_VERTEX_CONSTANTS * 4;
        float* dst = (float*)((char*)s_d3d.vp_cb_mapped
                              + ((u64)(own ? 2 + s_ip_rr : s_ip_parity) * MAX_DRAWS + d->cb_slot) * VP_CB_STRIDE);
        /* BOZ_GPU_OVERLAP: this in-between frame's own region -- the real frame's slot (still being drawn) is left
         * alone; the slot's tail comes from the ordinary-memory copy */
        if (own) memcpy((char*)dst + RSX_MAX_VERTEX_CONSTANTS * 16, s_cbtail[s_ip_parity & 1][d->cb_slot], CB_TAIL);
        int j = s_ip_map[i];
        /* IP_WRITE_USED (2026-11-15, default on; =0 old): only the registers this draw's vertex program reads --
         * by number (cuse) or indexed from cidx upwards (bone palettes) -- are blended and written. The others are
         * never read by the shader; in the real frame's own slot they already hold this frame's values
         * (vp_record_cb), in an in-between region they are not looked at. Was all 2048 floats per draw into
         * write-combined memory, ~9 % of the renderer thread in a story fight (RESUME 39). */
        static int wu = -1; if (wu < 0) { const char* e = getenv("IP_WRITE_USED"); wu = !(e && *e == '0'); }   /* default on since 2026-11-16 (RESUME 41) */
        const u32* cu; int ci; ip_vs_use(d, &cu, &ci);
        /* a program with an indexed read ((base + a0.x) & 511) can reach any register: all of them, as before */
        const int sel = wu && cu != s_cuse_all && ci < 0;
        if (j < 0 || alpha >= 1.0f) {
            if (!sel) { memcpy(dst, c, RSX_MAX_VERTEX_CONSTANTS * 16); continue; }
            for (u32 r = 0; r < RSX_MAX_VERTEX_CONSTANTS; r++)
                if (IPW_USED(cu, r) || (ci >= 0 && (int)r >= ci)) memcpy(dst + r * 4, c + r * 4, 16);
            continue;
        }
        const float* p = s_ip_prevp + (size_t)s_ip_prevs[j] * RSX_MAX_VERTEX_CONSTANTS * 4;
        const u32* fz = s_ip_frz[i];
        for (u32 r = 0; r < RSX_MAX_VERTEX_CONSTANTS; r++) {
            if (sel && !IPW_USED(cu, r) && !(ci >= 0 && (int)r >= ci)) continue;
            for (u32 k = r * 4; k < r * 4 + 4; k++) {
                if ((fz[k >> 7] >> ((k >> 2) & 31)) & 1u) { dst[k] = c[k]; continue; }   /* this register jumped: as this frame has it */
                float v = p[k] + (c[k] - p[k]) * alpha;
                dst[k] = (v == v && v - v == 0.0f) ? v : c[k];   /* NaN/inf: keep this frame's value */
            }
        }
    }
}
/* --- Pairing draws with last frame's (2026-11-09) ---
 * Identical draws (same shaders, sizes, vertex counts: ground pieces, props, HUD quads,
 * particles) used to be paired by ORDER, and a pair was dropped when any single number in its
 * constants changed by more than half its size. Both went wrong all the time: the order shifts
 * when one piece is culled, and a number that merely crosses zero (anything near the middle of
 * the screen) looked like a jump. A piece left unblended next to blended neighbours opens a
 * one-frame seam (lines on the ground), a shadow pass left unblended sits off its caster, and
 * HUD pieces blended with their neighbour jitter. Now identical draws are paired with the
 * NEAREST one (by constants, same textures first), and a jump is judged against the size of
 * the matrix around the changed register. INTERP_OLDPAIR=1 = the old behaviour. */
static float s_ipsig[2][MAX_DRAWS][16];   /* constants folded into 16 sums: who is who among identical draws */
static u32   s_ipmid[2][MAX_DRAWS];       /* texture identity */
static int   s_ip_oldpair = -1;
static unsigned char s_ip_recv[MAX_DRAWS];   /* this draw samples the shadow atlas */
static FILE* s_ip_why;                    /* INTERP_WHY=<file>: why draws were not blended */
static const u32 s_cuse_all[16] = { ~0u, ~0u, ~0u, ~0u, ~0u, ~0u, ~0u, ~0u, ~0u, ~0u, ~0u, ~0u, ~0u, ~0u, ~0u, ~0u };
/* the registers this draw's vertex program reads (vp_const_use) */
static void ip_vs_use(const D3D12DrawRecord* d, const u32** cuse, int* cidx)
{
    if (d->vs_idx >= 0 && d->vs_idx < s_d3d.vp_vs_n) { *cuse = s_d3d.vp_vs[d->vs_idx].cuse; *cidx = s_d3d.vp_vs[d->vs_idx].cidx; }
    else { *cuse = s_cuse_all; *cidx = -1; }
}
#define IP_USED(cuse, r) (((cuse)[(r) >> 5] >> ((r) & 31)) & 1u)
static void ip_sig(const float* c, float* sig, const u32* cuse, int cidx)
{
    for (int k = 0; k < 16; k++) sig[k] = 0.0f;
    /* the first bones of a palette too: skinned pieces of different characters share every
     * numbered register (light / camera) and differ only there */
    for (u32 r = 0; r < RSX_MAX_VERTEX_CONSTANTS; r++) {
        const int pal = cidx >= 0 && (int)r >= cidx && (int)r < cidx + 24;
        if (!pal && !IP_USED(cuse, r)) continue;
        for (u32 q = 0; q < 4; q++) { float v = c[r * 4 + q]; if (v == v && v - v == 0.0f) sig[(r * 4 + q) & 15] += v; }
    }
}
static float ip_jump_old(const float* c, const float* p, u32* ak)
{
    float worst = 0.0f;
    for (u32 k = 0; k < RSX_MAX_VERTEX_CONSTANTS * 4; k++) {
        float dd = fabsf(c[k] - p[k]);
        if (dd == 0.0f) continue;
        float r = dd / (fabsf(c[k]) + fabsf(p[k]) + 1.0f);
        if (r > worst) { worst = r; if (ak) *ak = k; }
    }
    return worst;
}
/* Camera cuts: the old per-number test, on the registers the program reads by number. Crude for
 * one draw (a number crossing zero looks like a jump) but right as a vote over the whole frame;
 * the gentler ip_jump_new misses a camera that turns far away from the origin. */
static float ip_jump_cut(const float* c, const float* p, const u32* cuse)
{
    float worst = 0.0f;
    for (u32 r = 0; r < RSX_MAX_VERTEX_CONSTANTS; r++) {
        if (!cuse[r >> 5]) { r |= 31; continue; }
        if (!IP_USED(cuse, r)) continue;
        for (u32 q = 0; q < 4; q++) {
            float a = c[r * 4 + q], b = p[r * 4 + q], dd = fabsf(a - b);
            if (dd == 0.0f) continue;
            float x = dd / (fabsf(a) + fabsf(b) + 1.0f);
            if (x > worst) worst = x;
        }
    }
    return worst;
}
/* Single registers that jump while the draw as a whole is fine. The game keeps three shadow
 * tiles and hands them to different characters almost every frame (measured: the shadow pass
 * changes in ~23 of 30 frames); nearly every lit draw carries the tile matrices, and blending
 * a tile's old matrix into its new one sweeps another character's shadow across the scene for
 * the in-between frames. Such a register is shown as this frame has it; the rest of the draw
 * is blended as usual.
 * To leave an object's own matrices alone (freezing one row of those shifts the object by up
 * to a frame, which shows as thin lines swimming on the ground -- measured with a first, cruder
 * version), a register is only frozen when
 *   - it changed by more than a fifth of the largest number in the read registers around it, and
 *   - at least four draws of this frame made exactly the same change (same register, same old
 *     and new values): scene-wide state like a shadow tile, not one object's matrix;
 * plus its neighbours within three registers that are shared the same way (the rest of the
 * matrix). Two passes: ip_freeze_cand() per draw, then ip_freeze_final() once all are counted.
 * INTERP_NOFREEZE=1 = off. */
static u32 ip_shc_slot(u32 r, const float* c, const float* p)
{
    u32 h = 2166136261u ^ r, w[8];
    memcpy(w, c, 16); memcpy(w + 4, p, 16);
    for (int q = 0; q < 8; q++) { h ^= w[q]; h *= 16777619u; }
    return (h ^ (h >> 13)) & 8191u;
}
static void ip_freeze_cand(const float* c, const float* p, const float* pp, const u32* cuse, u32* frz, u32* alt, u32* nalt)
{
    static float dreg[RSX_MAX_VERTEX_CONSTANTS], mreg[RSX_MAX_VERTEX_CONSTANTS];
    static int off = -1, noalt = -1, nostep = -1;
    if (off < 0) { off = getenv("INTERP_NOFREEZE") ? 1 : 0; noalt = getenv("INTERP_NOALT") ? 1 : 0; nostep = getenv("INTERP_NOSTEP") ? 1 : 0; }
    memset(frz, 0, 16 * sizeof(u32)); memset(alt, 0, 16 * sizeof(u32));
    if (off) return;
    int any = 0;
    for (u32 r = 0; r < RSX_MAX_VERTEX_CONSTANTS; r++) {
        dreg[r] = 0.0f; mreg[r] = 0.0f;
        if (!IP_USED(cuse, r)) continue;
        float d = 0.0f, m = 0.0f;
        for (u32 q = 0; q < 4; q++) {
            float a = fabsf(c[r * 4 + q]), b = fabsf(p[r * 4 + q]), dd = fabsf(c[r * 4 + q] - p[r * 4 + q]);
            if (dd > d) d = dd;
            if (a > m) m = a;
            if (b > m) m = b;
        }
        dreg[r] = d; mreg[r] = m;
        if (memcmp(c + r * 4, p + r * 4, 16) != 0) {
            any = 1;
            { unsigned short* k = &s_ip_shc[ip_shc_slot(r, c + r * 4, p + r * 4)]; if (*k < 65535) (*k)++; }
            /* Back and forth: differs from last frame but equals the frame before, bit for bit
             * -- a value the game flips every frame (a strobe). Blended it becomes a slow
             * wobble; shown as each frame has it, it is what the console showed. */
            if (pp && !noalt && memcmp(c + r * 4, pp + r * 4, 16) == 0) {
                alt[r >> 5] |= 1u << (r & 31); if (nalt) (*nalt)++;
            }
            /* A step: the register held still last frame (equal to the frame before, bit for bit) and
             * changes now. That is a switch, not a motion -- e.g. the texture offset that picks an eye /
             * mouth picture from the face sheet: blended, the in-between frame lands BETWEEN two pictures
             * of the sheet (Frieza's eye wide open for one frame before a blink in the m_ag2z_09 cutscene,
             * Vegeta's eyes squashed into a smear, 2026-11-12). Shown as this frame has it. Something
             * that starts to move is shown at its new place half a frame early, once. INTERP_NOSTEP=1 = off. */
            else if (pp && !nostep && memcmp(p + r * 4, pp + r * 4, 16) == 0) {
                alt[r >> 5] |= 1u << (r & 31); if (nalt) (*nalt)++;
            }
        }
    }
    if (!any) return;
    for (u32 r = 0; r < RSX_MAX_VERTEX_CONSTANTS; r++) {
        if (!(dreg[r] > 0.0f)) continue;
        float S = 0.0f;
        const u32 lo = r >= 3 ? r - 3 : 0, hi = r + 3 < RSX_MAX_VERTEX_CONSTANTS ? r + 3 : RSX_MAX_VERTEX_CONSTANTS - 1;
        for (u32 q = lo; q <= hi; q++) if (mreg[q] > S) S = mreg[q];
        if (dreg[r] / (S + 0.25f) > 0.2f) frz[r >> 5] |= 1u << (r & 31);
    }
}
static u32 ip_freeze_final(const float* c, const float* p, const u32* cuse, u32* frz, const u32* alt)
{
    u32 keep[16], nf = 0;
    memset(keep, 0, sizeof keep);
    for (u32 r = 0; r < RSX_MAX_VERTEX_CONSTANTS; r++) {
        if (!frz[r >> 5]) { r |= 31; continue; }
        if (!((frz[r >> 5] >> (r & 31)) & 1u)) continue;
        if (s_ip_shc[ip_shc_slot(r, c + r * 4, p + r * 4)] < 4) continue;
        const u32 lo = r >= 3 ? r - 3 : 0, hi = r + 3 < RSX_MAX_VERTEX_CONSTANTS ? r + 3 : RSX_MAX_VERTEX_CONSTANTS - 1;
        for (u32 q = lo; q <= hi; q++) {
            if (q != r && (!IP_USED(cuse, q) || memcmp(c + q * 4, p + q * 4, 16) == 0 ||
                           s_ip_shc[ip_shc_slot(q, c + q * 4, p + q * 4)] < 4)) continue;
            keep[q >> 5] |= 1u << (q & 31);
        }
    }
    for (int w = 0; w < 16; w++) {
        frz[w] = keep[w] | alt[w];
        for (u32 v = frz[w]; v; v &= v - 1) nf++;
    }
    return nf;
}
static int s_ip_jreg;   /* INTERP_WHY: the register behind the last ip_jump_new result */
/* How far a draw's constants moved since its partner's: the largest change of any register its
 * program reads, as a share of the largest number in the read registers around it (the rest of
 * its matrix). Registers the program doesn't read are skipped -- they hold another object's
 * leftovers. A bone palette (indexed reads from cidx up) only counts as a jump when most of
 * its changed registers jump, since its tail too belongs to whatever was drawn before.
 * 0 = nothing changed. */
static float ip_jump_new(const float* c, const float* p, const u32* cuse, int cidx, float lim)
{
    static float dreg[RSX_MAX_VERTEX_CONSTANTS], mreg[RSX_MAX_VERTEX_CONSTANTS];
    int any = 0;
    s_ip_jreg = 0;
    for (u32 r = 0; r < RSX_MAX_VERTEX_CONSTANTS; r++) {
        const int pal = cidx >= 0 && (int)r >= cidx;
        dreg[r] = 0.0f; mreg[r] = 0.0f;
        if (!pal && !IP_USED(cuse, r)) continue;
        float d = 0.0f, m = 0.0f;
        for (u32 q = 0; q < 4; q++) {
            float a = fabsf(c[r * 4 + q]), b = fabsf(p[r * 4 + q]), dd = fabsf(c[r * 4 + q] - p[r * 4 + q]);
            if (dd > d) d = dd;
            if (a > m) m = a;
            if (b > m) m = b;
        }
        dreg[r] = d; mreg[r] = m; if (d > 0.0f) any = 1;
    }
    if (!any) return 0.0f;
    float worst = 0.0f, pworst = 0.0f;
    u32 pchg = 0, pjump = 0; int preg = 0;
    for (u32 r = 0; r < RSX_MAX_VERTEX_CONSTANTS; r++) {
        if (!(dreg[r] > 0.0f)) continue;
        const int pal = cidx >= 0 && (int)r >= cidx && !IP_USED(cuse, r);
        float S = 0.0f;
        const u32 lo = r >= 3 ? r - 3 : 0, hi = r + 3 < RSX_MAX_VERTEX_CONSTANTS ? r + 3 : RSX_MAX_VERTEX_CONSTANTS - 1;
        for (u32 q = lo; q <= hi; q++) if (mreg[q] > S) S = mreg[q];
        float ratio = dreg[r] / (S + 1.0f);
        if (pal) { pchg++; if (ratio > lim) pjump++; if (ratio > pworst) { pworst = ratio; preg = (int)r; } }
        else if (ratio > worst) { worst = ratio; s_ip_jreg = (int)r; }
    }
    if (pchg) {
        if (pjump * 2 > pchg) { if (pworst > worst) { worst = pworst; s_ip_jreg = preg; } }
        else if (worst == 0.0f) worst = 1e-6f;   /* moving, not jumping */
    }
    return worst;
}
/* ANOMCAP=<dir> (tests): when a full-size picture's brightness jumps against the last frame
 * (one-frame dark / black / washed-out frames at 30 fps), write what every draw was given on
 * the frame before, the bad frame and the frame after: vertex constants, the fragment program
 * bytes (its constants are patched into them), shaders, textures, blend state. Diffing the three
 * shows what actually changed. Costs a few ms per frame while on. At most 16 captures. */
typedef struct {
    u32 rt, n, vs_hash, fp_hash, fp_len, blend_key, cmask, zeta;
    u32 tex_off[8], tex_raw[8], tex_wh[8];
    float bb[6], v6[18];
    u32 geo[16];  /* raw, raw_base, raw_pitch, raw_first, ib_start, index_count, blk_lo, blk_hi, blk_rel, vb_byte_offset,
                   * index hash, lowest index, highest index, first 4 KB raw vertex hash, srv_win, cb_slot */
    u8  fmtblk[VP_CB_STRIDE - RSX_MAX_VERTEX_CONSTANTS * 16];   /* the raw-vertex format block after the constants */
    u32 st[16];   /* cull/depth key, stencil, alpha test, viewport x y w h, scissor x y w h, aa, surface fmt, colour mask, blend colour, topology */
    int indexed, blend, drawn, is_clear, is_copy, vs_idx, pal;
    u32 cuse[16];
    float vc[RSX_MAX_VERTEX_CONSTANTS * 4];
    u8 fp[4096];
} ACDraw;
#define AC_MAXD 700
static ACDraw* s_ac[3]; static u32 s_ac_n[3]; static unsigned long long s_ac_frame[3];
static double s_ac_mean[3];
static int s_ac_cur, s_ac_count, s_ac_on = -1;
static const char* s_ac_dir;
/* pictures of every RGBA8 target of the last three frames, half size (from the WBSTAT readback) */
#define AC_MAXRT 14
static struct { u32 off, w, h; u8* px; u32 cap; } s_ac_rt[3][AC_MAXRT];
static int s_ac_nrt[3];
static void ac_keep_rt(u32 off, u32 pw, u32 ph, u32 pitch, const void* mp)
{
    if (s_ac_on != 1) return;
    const int w = (s_ac_cur + 1) % 3;
    if (s_ac_nrt[w] >= AC_MAXRT) return;
    const u32 dw = pw / 2, dh = ph / 2;
    if (!dw || !dh) return;
    int k = s_ac_nrt[w];
    if (s_ac_rt[w][k].cap < dw * dh * 4u) { free(s_ac_rt[w][k].px); s_ac_rt[w][k].px = (u8*)malloc(dw * dh * 4u); s_ac_rt[w][k].cap = s_ac_rt[w][k].px ? dw * dh * 4u : 0; }
    if (!s_ac_rt[w][k].px) return;
    for (u32 y = 0; y < dh; y++) {
        const u32* src = (const u32*)((const u8*)mp + (u64)(y * 2) * pitch);
        u32* dst = (u32*)(s_ac_rt[w][k].px + (u64)y * dw * 4u);
        for (u32 x = 0; x < dw; x++) dst[x] = src[x * 2];
    }
    s_ac_rt[w][k].off = off; s_ac_rt[w][k].w = dw; s_ac_rt[w][k].h = dh;
    s_ac_nrt[w] = k + 1;
}
static void ac_write(const char* tag, int which, int cap)
{
    for (int k = 0; k < s_ac_nrt[which]; k++) {
        char pp[600];
        snprintf(pp, sizeof pp, "%s/cap%02d_%s_rt%08X.bmp", s_ac_dir, cap, tag, s_ac_rt[which][k].off);
        cap_write_bmp(pp, s_ac_rt[which][k].px, s_ac_rt[which][k].w, s_ac_rt[which][k].h, s_ac_rt[which][k].w * 4u, (u32)DXGI_FORMAT_R8G8B8A8_UNORM);
    }
    char path[600];
    snprintf(path, sizeof path, "%s/cap%02d_%s.bin", s_ac_dir, cap, tag);
    FILE* f = fopen(path, "wb");
    if (!f) return;
    u32 hdr[4] = { 0x41434150u, s_ac_n[which], (u32)sizeof(ACDraw), (u32)s_ac_frame[which] };
    fwrite(hdr, 4, 4, f);
    fwrite(s_ac[which], sizeof(ACDraw), s_ac_n[which], f);
    fclose(f);
}
/* A one-frame blip in the draw list: some shader with at least ten draws has exactly the same
 * set of (index count, first texture) on the frame before and the frame after, but not on the
 * frame between -- a static mesh (a stage piece) that was drawn with other values for one frame. */
static int ac_cmp64(const void* x, const void* y)
{
    const unsigned long long a = *(const unsigned long long*)x, b = *(const unsigned long long*)y;
    return a < b ? -1 : a > b;
}
static u32 ac_keys(const ACDraw* d, u32 n, unsigned long long* k)
{
    u32 m = 0;
    for (u32 i = 0; i < n; i++) {
        { static int all = -1; if (all < 0) all = getenv("ANOMCAP_ALL") ? 1 : 0;   /* ANOMCAP_ALL=1: every target (a still picture) */
          if (d[i].is_clear || d[i].is_copy || !d[i].vs_hash || (!all && d[i].rt != 0x1BA0000u)) continue; }
        k[m++] = ((unsigned long long)d[i].vs_hash << 32) | (u32)((d[i].n * 2654435761u) ^ d[i].tex_raw[0]);
    }
    qsort(k, m, 8, ac_cmp64);
    return m;
}
static void ac_range(const unsigned long long* k, u32 n, u32 vs, u32* lo, u32* hi)
{
    u32 a = 0;
    while (a < n && (u32)(k[a] >> 32) != vs) a++;
    u32 b = a;
    while (b < n && (u32)(k[b] >> 32) == vs) b++;
    *lo = a; *hi = b;
}
static u32 ac_list_blip(int b0, int b1, int b2)
{
    static unsigned long long k0[AC_MAXD], k1[AC_MAXD], k2[AC_MAXD];
    const u32 n0 = ac_keys(s_ac[b0], s_ac_n[b0], k0), n1 = ac_keys(s_ac[b1], s_ac_n[b1], k1), n2 = ac_keys(s_ac[b2], s_ac_n[b2], k2);
    for (u32 i = 0; i < n0; ) {
        const u32 vs = (u32)(k0[i] >> 32);
        u32 l0, h0, l1, h1, l2, h2;
        ac_range(k0, n0, vs, &l0, &h0); ac_range(k1, n1, vs, &l1, &h1); ac_range(k2, n2, vs, &l2, &h2);
        if (h0 - l0 >= 10 && h0 - l0 == h2 - l2 && memcmp(k0 + l0, k2 + l2, (h0 - l0) * 8u) == 0 &&
            (h1 - l1 != h0 - l0 || memcmp(k0 + l0, k1 + l1, (h0 - l0) * 8u) != 0)) return vs;
        i = h0;
    }
    return 0;
}
/* End of a real frame (the records and both constant halves are still intact). parity = the
 * half this frame's constants went to. */
static void anomcap_frame(double mean, int parity)
{
    if (s_ac_on < 0) { s_ac_dir = getenv("ANOMCAP"); s_ac_on = (s_ac_dir && *s_ac_dir) ? 1 : 0;
        if (s_ac_on) { for (int q = 0; q < 3; q++) s_ac[q] = (ACDraw*)malloc(sizeof(ACDraw) * AC_MAXD);
                       if (!s_ac[0] || !s_ac[1] || !s_ac[2]) s_ac_on = 0; } }
    if (!s_ac_on || s_ac_count >= 16) return;
    const int w = (s_ac_cur + 1) % 3;
    u32 n = s_last_frame_draws < AC_MAXD ? s_last_frame_draws : AC_MAXD;
    for (u32 i = 0; i < n; i++) {
        const D3D12DrawRecord* d = &s_d3d.draws[i];
        ACDraw* a = &s_ac[w][i];
        memset(a, 0, offsetof(ACDraw, vc));
        a->rt = d->rt_off ? d->rt_off : d->disp_off; a->n = d->indexed ? d->index_count : d->vertex_count;
        a->blend_key = d->blend_key; a->cmask = d->cmask; a->zeta = d->zeta;
        if (!d->indexed) { memcpy(a->bb, d->bb, sizeof a->bb); memcpy(a->v6, d->v6, sizeof a->v6); }
        if (!d->indexed && !d->is_clear && !d->is_copy && d->vertex_count >= 6 && d->blend) {   /* how big are the effect strips? */
            const float ex = d->bb[3] - d->bb[0], ey = d->bb[4] - d->bb[1], ez = d->bb[5] - d->bb[2];
            const float dg = sqrtf(ex * ex + ey * ey + ez * ez);
            if (dg > 25.0f && dg < 1e20f) { static int nb = 0; if (nb++ < 3000)
                fprintf(stderr, "[BIGTRI] frame %llu draw %u rt=%X n=%u size=%.1f min(%.1f %.1f %.1f) max(%.1f %.1f %.1f)%c",
                        (unsigned long long)s_d3d.frame_count, i, a->rt, d->vertex_count, dg,
                        d->bb[0], d->bb[1], d->bb[2], d->bb[3], d->bb[4], d->bb[5], 10); }
        }
        { const u32 stv[16] = { d->cull, d->stencil, d->alpha_ctl, d->vp_x, d->vp_y, d->vp_w, d->vp_h, d->sc_x, d->sc_y, d->sc_w, d->sc_h,
                                d->aa_ctl, d->surf_fmt, d->cmask, d->blend_color, d->topology };
          memcpy(a->st, stv, sizeof stv); }
        a->indexed = d->indexed; a->blend = d->blend; a->drawn = (d->rp_frame == (u32)s_d3d.frame_count);
        a->is_clear = d->is_clear; a->is_copy = d->is_copy; a->vs_idx = d->vs_idx;
        for (int u = 0; u < 8 && u < D3D_TEX_UNITS; u++)
            if (d->tex[u].set) { a->tex_off[u] = d->tex[u].off; a->tex_raw[u] = d->tex[u].raw; a->tex_wh[u] = (d->tex[u].w << 16) | (d->tex[u].h & 0xFFFFu); }
        if (d->is_clear || d->is_copy) { memset(a->vc, 0, sizeof a->vc); continue; }
        { const u32* cu; int ci; ip_vs_use(d, &cu, &ci); memcpy(a->cuse, cu, sizeof a->cuse); a->pal = ci; }
        if (d->vs_idx >= 0 && d->vs_idx < s_d3d.vp_vs_n) a->vs_hash = s_d3d.vp_vs[d->vs_idx].hash;
        if (d->cb_slot < MAX_DRAWS && s_d3d.vp_cb_mapped) {
            const char* cbp = (const char*)s_d3d.vp_cb_mapped + ((u64)parity * MAX_DRAWS + d->cb_slot) * VP_CB_STRIDE;
            memcpy(a->vc, cbp, sizeof a->vc);
            memcpy(a->fmtblk, cbp + sizeof a->vc, sizeof a->fmtblk);
        }
        { u32 g[16] = { (u32)d->raw, d->raw_base, d->raw_pitch, d->raw_first, d->ib_start, d->index_count, d->blk_lo, d->blk_hi,
                        d->blk_rel, d->vb_byte_offset, 0, 0xFFFFFFFFu, 0, 0, d->srv_win, d->cb_slot };
          if (d->indexed && s_d3d.vp_ib_mapped && d->ib_start + d->index_count <= VP_IB_MAX) {
              const u32* ib = (const u32*)s_d3d.vp_ib_mapped + (u64)parity * VP_IB_MAX + d->ib_start;
              u32 h = 2166136261u;
              for (u32 q = 0; q < d->index_count; q++) { const u32 v = ib[q]; h ^= v; h *= 16777619u; if (v < g[11]) g[11] = v; if (v > g[12]) g[12] = v; }
              g[10] = h;
          }
          if (d->raw && s_d3d.vp_raw_mapped && d->raw_base + 4096u <= VP_RAW_MAX) {
              const u8* rb = (const u8*)s_d3d.vp_raw_mapped + (u64)parity * VP_RAW_MAX + d->raw_base;
              u32 h = 2166136261u; for (u32 q = 0; q < 4096u; q += 4) { u32 v; memcpy(&v, rb + q, 4); h ^= v; h *= 16777619u; }
              g[13] = h;
          }
          memcpy(a->geo, g, sizeof g); }
        { const u8* sp = fp_snap_ptr(d);
          if (sp && d->fp_len && d->fp_len <= 4096) { a->fp_len = d->fp_len; memcpy(a->fp, sp, d->fp_len); memset(a->fp + d->fp_len, 0, 4096 - d->fp_len);
                                                       a->fp_hash = rsx_fp_code_hash(sp, 4096); }
          else memset(a->fp, 0, sizeof a->fp); }
    }
    s_ac_n[w] = n; s_ac_frame[w] = s_d3d.frame_count; s_ac_mean[w] = mean; s_ac_cur = w;
    /* a one-frame blip: the middle frame differs from two neighbours that agree with each other */
    { const int b0 = (w + 1) % 3, b1 = (w + 2) % 3;
      const double m0 = s_ac_mean[b0], m1 = s_ac_mean[b1], m2 = mean;
      const int bright = m0 > 25.0 && fabs(m2 - m0) < 0.15 * m0 && (m1 < 0.80 * m0 || m1 > 1.25 * m0);
      /* in a fight only (menus and loading have no scene draws; a capture there stalls loading) */
      int scene = 1;
      { const int fr[3] = { b0, b1, w };
        for (int q = 0; q < 3; q++) { u32 c = 0; for (u32 i = 0; i < s_ac_n[fr[q]]; i++) c += s_ac[fr[q]][i].rt == 0x1BA0000u; if (c < 50) scene = 0; } }
      const u32 blip = scene ? ac_list_blip(b0, b1, w) : 0;
      if (scene && (bright || blip)) {
          extern void cellGcm_fifo_trace_dump(const char* path);
          char fp[600];
          ac_write("0before", b0, s_ac_count); ac_write("1bad", b1, s_ac_count); ac_write("2after", w, s_ac_count);
          snprintf(fp, sizeof fp, "%s/cap%02d_fifo.bin", s_ac_dir, s_ac_count);
          cellGcm_fifo_trace_dump(fp);
          fprintf(stderr, "[ANOMCAP] capture %d: frame %llu brightness %.0f -> %.0f -> %.0f%s draw-list blip vs=%08X%c", s_ac_count,
                  s_ac_frame[b1], m0, m1, m2, bright ? " (brightness)" : "", blip, 10);
          s_ac_count++;
      } }
    s_ac_nrt[(s_ac_cur + 1) % 3] = 0;   /* the slot the next frame's pictures go to */
}
/* Share of a game frame the k slots are spread over. Adaptive: a game frame that arrives while
 * slots are still unshown pulls it in, one that found them all shown lets it relax, so the slots
 * end up as evenly spaced as the present thread's other work allows. */
static double s_ip_span = 0.85;
static int s_ip_strict = 1;       /* INTERP_LOOSE=1: blend every pair (old) */
u32 g_ip_unpaired;                /* draws not blended because their pair looked wrong */
static int s_ip_kuser;            /* the k the player chose; s_ip_k may sit below it while the PC can't keep up */
static int s_ip_dropped_now;      /* this game frame's in-between frames were dropped for speed */
/* Live A/B for tests (2026-11-14): with AB_LIVE=1 a switch can follow phase A (old) / B (new) inside one game
 * session; the test script makes / deletes the file "ab_b" in DM_TEST_DIR. -1 = not in A/B mode. Checked at
 * most every 250 ms; each change prints "[AB] phase X" so the [TIME] lines can be split. */
int boz_ab_phase(void)
{
    static int on = -1, ph = 0; static double t_last; static char path[600];
    if (on < 0) {
        const char* d = getenv("DM_TEST_DIR");
        on = (getenv("AB_LIVE") && d) ? 1 : 0;
        if (on) snprintf(path, sizeof path, "%s/ab_b", d);
    }
    if (!on) return -1;
    const double t = perf_now();
    if (t - t_last >= 0.25) {
        t_last = t;
        const int b = GetFileAttributesA(path) != INVALID_FILE_ATTRIBUTES;
        if (b != ph) { ph = b; fprintf(stderr, "[AB] phase %c at %.1f ms%c", b ? 'B' : 'A', t * 1000.0, 10); }
    }
    return ph;
}
/* render_frame entry: match this frame's draws to the last frame's and blend for slot 1. */
static void interp_begin_frame(void)
{
    if (s_ip_replay) return;
    { extern u32 g_ip_real_frames; g_ip_real_frames++; }   /* INTERP_DBG: game speed */
    { static int i0; if (!i0) { i0 = 1; if (getenv("INTERP_LOOSE")) s_ip_strict = 0; } }
    if (s_ip_req >= 0) { int r = s_ip_req; s_ip_req = -1; ip_on(); ip_set(r); s_ip_kuser = s_ip_k; }
    if (!ip_on()) return;
    const double now = perf_now() * 1000.0;
    /* Even pacing: when in-between frames keep being dropped for speed (the PC can't draw
     * them in time), step the display rate down one notch (e.g. 120 -> 90 -> 60) instead of
     * dropping them at random -- uneven gaps read as stutter. Step back up after ~3 calm
     * seconds. Never below 60, never above what the player chose. */
    /* 2026-11-14 (INTERP_RATE_OLD=1 = old rule): measured at the user's 120 fps setting, the rate sat at 60
     * most of every fight. About one in-between frame a second is dropped anyway (a late game frame), and
     * the old rule needed 30-frame windows with NO drop to step back up -- so after one burst (a particle
     * burst, a slow replay) it never came back. Now a window with a single drop still counts as calm. So
     * that this cannot hunt up and down, a step-down within 20 windows of a step-up doubles the calm time
     * needed (3 -> 6 -> 12 -> 24 -> 32 windows); 60 windows without a step-down set it back to 3. Only while the
     * game runs near full speed (frame time < 38 ms): in heavy fights the extra in-between frames took the
     * display thread from the command walker and the game lost ~1.5 fps for no shown gain (rh_new, RESUME 32),
     * so there the old strict rule stays. AB_LIVE=1: phase A (no "ab_b" file in DM_TEST_DIR) = old rule. */
    { static int frames_w, drops_w, calm, need = 3, since_up = 1000, rate_old0 = -1;
      if (rate_old0 < 0) rate_old0 = getenv("INTERP_RATE_OLD") ? 1 : 0;
      if (s_ip_kuser < 2) s_ip_kuser = s_ip_k;
      frames_w++; if (s_ip_dropped_now) drops_w++;
      s_ip_dropped_now = 0;
      /* F9 "Frame rate mode" = Fixed (default, display.ini fps_mode=fixed): keep the chosen rate while the game
       * runs near full speed -- a late in-between frame is still skipped on its own (the guard in the replay
       * tick), but the rate does not step down. At 120 fps on a 120 Hz screen every slot has to hit its own
       * refresh, so a late game frame drops one now and then and Adaptive ended at 90 (user: "set it to 120 but
       * it would target only 90"). Fixed never steps down, heavy fights included (user: "never switches, always
       * fixed"); there the extra frames take some of the command walker's time (measured RESUME 34). */
      /* "Heavy" is decided per 30-frame window from its AVERAGE frame time, with a gap (heavy above 40 ms,
       * normal again below 37 ms): the per-frame estimate jumps between 32 and 46 ms in a light fight, and a
       * plain s_ip_T < 38 test flipped Fixed on and off every second (f_light: 51 rate switches). */
      static double w_t0; static int heavy;
      if (frames_w == 1) w_t0 = now;
      if (frames_w >= 30 && w_t0 > 0.0) {
          const double avg = (now - w_t0) / 29.0;
          if (avg > 40.0) heavy = 1; else if (avg < 37.0) heavy = 0;
      }
      const int fixed = s_dm.cur.fpsfix && !rate_old0;   /* user 2026-11-14: "never switches, always fixed" -- heavy fights too */
      const int rate_old = rate_old0 || boz_ab_phase() == 0 || heavy;   /* heavy: the old strict step-up */
      if (frames_w >= 30 && fixed) {
          if (s_ip_k < s_ip_kuser) {
              s_ip_k++; calm = 0;
              fprintf(stderr, "[INTERP] display back up to %d fps (fixed)%c", s_ip_k * 30, 10);
          }
          frames_w = drops_w = 0;
      }
      if (frames_w >= 30) {
          since_up++;
          if (since_up >= 60) need = 3;
          if (drops_w >= 3 && s_ip_k > 2) {
              s_ip_k--; calm = 0;
              if (since_up <= 20) { need *= 2; if (need > 32) need = 32; }
              fprintf(stderr, "[INTERP] can't keep up: display %d fps for now%c", s_ip_k * 30, 10);
          } else if (drops_w == 0 || (!rate_old && drops_w == 1)) {
              if (++calm >= (rate_old ? 3 : need) && s_ip_k < s_ip_kuser) {
                  s_ip_k++; calm = 0; since_up = 0;
                  fprintf(stderr, "[INTERP] display back up to %d fps%c", s_ip_k * 30, 10);
              }
          } else calm = 0;
          frames_w = drops_w = 0;
      } }
    if (s_ip_ready) {
        extern u32 g_ip_missed;
        if (s_ip_slot < s_ip_k) { g_ip_missed += (u32)(s_ip_k - s_ip_slot); s_ip_span -= 0.03; }
        else s_ip_span += 0.005;
        if (s_ip_span < 0.70) s_ip_span = 0.70;   /* tighter only made the spacing uneven (2026-10-29: misses are present-thread load) */
        if (s_ip_span > 0.92) s_ip_span = 0.92;
    }
    if (s_ip_t0 > 0.0) {
        double T = now - s_ip_t0;
        if (T > 16.0 && T < 70.0) s_ip_T = s_ip_T * 0.8 + T * 0.2;   /* down to ~14 game frames/s */
    }
    s_ip_t0 = now;
    u32 n = s_d3d.draw_count < MAX_DRAWS ? s_d3d.draw_count : MAX_DRAWS;
    int kc = s_ipkc, kp = kc ^ 1;
    static unsigned char used[MAX_DRAWS];
    memset(used, 0, sizeof used);
    /* two frames back (for ip_freeze's back-and-forth test): last frame's pairing and the
     * constant slots of the frame before it, both about to be overwritten */
    static int map_prev[MAX_DRAWS]; static u32 slots_pp[MAX_DRAWS]; static u32 n_pp;
    memcpy(map_prev, s_ip_map, sizeof map_prev);
    n_pp = s_ipn[kc]; memcpy(slots_pp, s_ips[kc], sizeof slots_pp);
    const float* ppbase = s_ipc[(s_ipw + 1) % 3];
    if (s_ip_oldpair < 0) {
        s_ip_oldpair = getenv("INTERP_OLDPAIR") ? 1 : 0;
        { const char* w = getenv("INTERP_WHY"); if (w && *w) s_ip_why = fopen(w, "w"); }
    }
    s_ip_curp = s_ipc[s_ipw];
    s_ip_prevp = s_ipc[(s_ipw + 2) % 3];
    s_ip_prevs = s_ips[kp];
    /* how often each key occurs, this frame and last: identical draws (ground pieces, HUD
     * quads, particles, aura sprites) can't be told apart by the key */
    static unsigned short dupc[2][4096];
    memset(dupc[kc], 0, sizeof dupc[kc]);
#define IP_DUPI(key) (((key) ^ ((key) >> 29)) & 4095)
    /* FP code hash memo for this frame, keyed by the (deduplicated) snapshot: many draws share one program and
     * each hash walks its whole ucode byte by byte. IP_FPHASH_MEMO=0 = hash every draw. */
    static int s_fpmemo = -1; if (s_fpmemo < 0) { const char* e = getenv("IP_FPHASH_MEMO"); s_fpmemo = !(e && e[0] == '0'); }
    enum { FPM = 4096 };
    static u32 fpm_key[FPM], fpm_val[FPM], fpm_gen[FPM], fpm_g;
    if (++fpm_g == 0) { memset(fpm_gen, 0, sizeof fpm_gen); fpm_g = 1; }
    for (u32 i = 0; i < n; i++) {
        D3D12DrawRecord* d = &s_d3d.draws[i];
        { const u8* sp = fp_snap_ptr(d);
          if (sp && s_fpmemo) {
              u32 h = (d->fp_snap * 2654435761u) >> 20;   /* 12 bits */
              while (fpm_gen[h] == fpm_g && fpm_key[h] != d->fp_snap) h = (h + 1) & (FPM - 1);
              if (fpm_gen[h] == fpm_g) d->fp_hash = fpm_val[h];
              else { d->fp_hash = rsx_fp_code_hash(sp, 4096);
                     if (n < FPM / 2) { fpm_gen[h] = fpm_g; fpm_key[h] = d->fp_snap; fpm_val[h] = d->fp_hash; } }
          } else
          d->fp_hash = sp ? rsx_fp_code_hash(sp, 4096) : ip_fp_hash(d->fp_addr); }
        s_ipk[kc][i] = idiag_key(d);
        { unsigned short* c = &dupc[kc][IP_DUPI(s_ipk[kc][i])]; if (*c < 65535) (*c)++; }
        s_ips[kc][i] = d->cb_slot;
        s_ipmid[kc][i] = d->tex[0].off * 31u + d->tex[1].off * 7u + d->blend_key;
        if (!d->is_clear && !d->is_copy && d->cb_slot < MAX_DRAWS) {
            const u32* cu; int ci; ip_vs_use(d, &cu, &ci);
            ip_sig(s_ip_curp + (size_t)d->cb_slot * RSX_MAX_VERTEX_CONSTANTS * 4, s_ipsig[kc][i], cu, ci);
        }
        else memset(s_ipsig[kc][i], 0, sizeof s_ipsig[kc][i]);
    }
    /* Pairing by a key index (2026-11-14; IP_PAIR_INDEX=0 = the old full scans, IP_PAIR_CHECK=1 = run the old
     * scans too and count any pair that differs). The old loops scanned ALL of last frame's draws for every draw:
     * O(n^2), ~2M compares at 2000 draws, and identical draws (particles, aura sprites, sparks) also summed 16
     * floats per candidate. The index lists last frame's draws of each key in ascending order, so exactly the
     * same candidates are visited in the same order: the pairing is unchanged. */
    static int s_pidx = -1, s_pchk = 0;
    if (s_pidx < 0) { const char* e = getenv("IP_PAIR_INDEX"); s_pidx = !(e && e[0] == '0'); s_pchk = getenv("IP_PAIR_CHECK") ? 1 : 0; }
    const int use_idx = s_pidx && !s_ip_oldpair;
    static int chk_map[MAX_DRAWS]; static unsigned char chk_used[MAX_DRAWS];
    for (int pass = 0; pass < (use_idx && s_pchk ? 2 : 1); pass++) {
      const int idx = use_idx && pass == 0;
      int* map = pass ? chk_map : s_ip_map;
      unsigned char* usd = pass ? chk_used : used;
      if (pass) memset(chk_used, 0, sizeof chk_used);
      enum { IPH = 16384 };                       /* power of two, > 2 * MAX_DRAWS */
      static u64 hk[IPH]; static int hh[IPH], ht[IPH], nx[MAX_DRAWS]; static u32 hgen[IPH], gen;
      if (idx) {
        if (++gen == 0) { memset(hgen, 0, sizeof hgen); gen = 1; }
        for (u32 j = 0; j < s_ipn[kp]; j++) {
            const u64 key = s_ipk[kp][j];
            u32 h = (u32)((key * 0x9E3779B97F4A7C15ull) >> 50);   /* 14 bits */
            while (hgen[h] == gen && hk[h] != key) h = (h + 1) & (IPH - 1);
            nx[j] = -1;
            if (hgen[h] != gen) { hgen[h] = gen; hk[h] = key; hh[h] = ht[h] = (int)j; }
            else { nx[ht[h]] = (int)j; ht[h] = (int)j; }
        }
      }
      for (u32 i = 0; i < n; i++) {
        const D3D12DrawRecord* d = &s_d3d.draws[i];
        map[i] = -1;
        if (d->is_clear || d->is_copy) continue;
        const u64 key = s_ipk[kc][i];
        const int dup = dupc[kc][IP_DUPI(key)] > 1 || dupc[kp][IP_DUPI(key)] > 1;
        int first = -1;
        if (idx) {
            u32 h = (u32)((key * 0x9E3779B97F4A7C15ull) >> 50);
            while (hgen[h] == gen && hk[h] != key) h = (h + 1) & (IPH - 1);
            if (hgen[h] != gen) continue;          /* no draw with this key last frame */
            while (hh[h] >= 0 && usd[hh[h]]) hh[h] = nx[hh[h]];   /* drop taken ones from the front */
            first = hh[h];
            if (first < 0) continue;
        }
        if (s_ip_oldpair || !dup) {
            if (idx) { usd[first] = 1; map[i] = first; continue; }
            for (u32 j = 0; j < s_ipn[kp]; j++)
                if (!usd[j] && s_ipk[kp][j] == key) { usd[j] = 1; map[i] = (int)j; break; }
            continue;
        }
        /* one of several identical draws: take the nearest of last frame's */
        int best = -1; float bs = 0.0f;
        for (int j = idx ? first : 0; idx ? j >= 0 : j < (int)s_ipn[kp]; j = idx ? nx[j] : j + 1) {
            if (usd[j] || s_ipk[kp][j] != key) continue;
            float sc = s_ipmid[kp][j] == s_ipmid[kc][i] ? 0.0f : 1e30f;
            for (int q = 0; q < 16; q++) sc += fabsf(s_ipsig[kp][j][q] - s_ipsig[kc][i][q]);
            if (best < 0 || sc < bs) { best = j; bs = sc; if (sc == 0.0f) break; }
        }
        if (best >= 0) { usd[best] = 1; map[i] = best; }
      }
      if (pass) {
        static u32 c_frames, c_draws, c_diff;
        c_frames++; c_draws += n;
        for (u32 i = 0; i < n; i++) if (chk_map[i] != s_ip_map[i]) c_diff++;
        if (c_frames % 300 == 0)
            fprintf(stderr, "[IPAIR] check: %u frames, %u draws, %u pairs differ from the old scan%c", c_frames, c_draws, c_diff, 10);
      }
    }
    s_ipn[kc] = n;
    s_ip_n = n;
    s_ip_parity = s_d3d.vp_parity;
    /* Camera cut / teleport: when most matched draws jump, blending would show a made-up
     * halfway view -- show this frame as is. A single pair that jumps was most likely two
     * different objects or a teleport: show it as this frame has it. */
    memset(s_ip_shc, 0, sizeof s_ip_shc);
    { u32 moved = 0, jumped = 0;
      /* Shadow receivers: draws that sample a depth surface one of this frame's depth-only
       * passes (the shadow atlas) rendered into. */
      { u32 zo[8]; int nz = 0;
        for (u32 i = 0; i < n; i++) {
            const D3D12DrawRecord* d = &s_d3d.draws[i];
            if (d->is_copy || !(d->rt_off & 0x80000000u)) continue;
            const u32 z2[2] = { d->zeta, d->rt_off & 0x7FFFFFEFu };
            for (int q = 0; q < 2; q++) { int f = 0; for (int w = 0; w < nz; w++) if (zo[w] == z2[q]) f = 1;
                                          if (!f && nz < 8 && z2[q]) zo[nz++] = z2[q]; }
        }
        for (u32 i = 0; i < n; i++) {
            const D3D12DrawRecord* d = &s_d3d.draws[i];
            s_ip_recv[i] = 0;
            if (d->is_clear || d->is_copy || (d->rt_off & 0x80000000u)) continue;
            for (int u = 0; u < D3D_TEX_UNITS; u++) if (d->tex[u].set)
                for (int w = 0; w < nz; w++) if (d->tex[u].raw == zo[w] || d->tex[u].off == zo[w]) s_ip_recv[i] = 1;
        } }
      static u32 rh[RSX_MAX_VERTEX_CONSTANTS], rh_n, rh_v, rh_all[RSX_MAX_VERTEX_CONSTANTS];
      /* INTERP_WHY: per target, over the last second */
      static struct { u32 rt, draws, nokey, dupd, moving, f_old, f_new, skdup; } wt[24];
      static u32 wframes, wlines, wfrz, wfrzd, walt;
      for (u32 i = 0; i < n; i++) {
          int j = s_ip_map[i];
          const D3D12DrawRecord* d = &s_d3d.draws[i];
          const int dup = dupc[kc][IP_DUPI(s_ipk[kc][i])] > 1 || dupc[kp][IP_DUPI(s_ipk[kc][i])] > 1;
          int wi = -1;
          if (s_ip_why && !d->is_clear && !d->is_copy) {
              const u32 rt = d->rt_off ? d->rt_off : d->disp_off;
              for (int q = 0; q < 24; q++) { if (wt[q].rt == rt || !wt[q].draws) { wi = q; wt[q].rt = rt; break; } }
              if (wi >= 0) { wt[wi].draws++; if (dup) wt[wi].dupd++; if (j < 0) wt[wi].nokey++; }
          }
          if (j < 0) continue;
          const float* c = s_ip_curp + (size_t)d->cb_slot * RSX_MAX_VERTEX_CONSTANTS * 4;
          const float* p = s_ip_prevp + (size_t)s_ip_prevs[j] * RSX_MAX_VERTEX_CONSTANTS * 4;
          u32 ak = 0;
          float w_old = (s_ip_oldpair || s_ip_why) ? ip_jump_old(c, p, &ak) : 0.0f;
          const float lim = s_ip_oldpair ? (dup ? 0.25f : 0.5f) : (dup ? 0.25f : 0.6f);
          const u32* cu; int ci; ip_vs_use(d, &cu, &ci);
          if (s_ip_why && s_ip_recv[i]) {   /* which registers of shadow receivers jump */
              rh_n++; rh_v += d->indexed ? d->index_count : d->vertex_count;
              for (u32 r = 0; r < RSX_MAX_VERTEX_CONSTANTS; r++) {
                  if (!IP_USED(cu, r)) continue;
                  float dm = 0.0f, mm = 0.0f;
                  for (u32 q = 0; q < 4; q++) { float a = fabsf(c[r*4+q]), b = fabsf(p[r*4+q]), dd = fabsf(c[r*4+q] - p[r*4+q]);
                                                if (dd > dm) dm = dd; if (a > mm) mm = a; if (b > mm) mm = b; }
                  if (dm > 0.0f) rh_all[r]++;
                  if (dm / (mm + 1.0f) > 0.2f) rh[r]++;
              }
          }
          float w_new = (!s_ip_oldpair || s_ip_why) ? ip_jump_new(c, p, cu, ci, lim) : 0.0f;
          if (wi >= 0) {
              if (w_new > 0.0f || w_old > 0.0f) wt[wi].moving++;
              if (dup && ci >= 0) wt[wi].skdup++;
              if (w_old > (dup ? 0.25f : 0.5f)) wt[wi].f_old++;
              if (w_new > lim) wt[wi].f_new++;
              if (w_new > lim && wlines < 600) { wlines++;
                  fprintf(s_ip_why, "  draw %u rt=%X dup=%d old=%.2f (const %u.%u: %g -> %g) new=%.2f (reg %d: %g %g %g %g -> %g %g %g %g) palette=%d verts=%u%c",
                          i, d->rt_off ? d->rt_off : d->disp_off, dup, w_old, ak / 4, ak & 3, p[ak], c[ak], w_new,
                          s_ip_jreg, p[s_ip_jreg*4], p[s_ip_jreg*4+1], p[s_ip_jreg*4+2], p[s_ip_jreg*4+3],
                          c[s_ip_jreg*4], c[s_ip_jreg*4+1], c[s_ip_jreg*4+2], c[s_ip_jreg*4+3], ci,
                          d->indexed ? d->index_count : d->vertex_count, 10); }
          }
          const float worst = s_ip_oldpair ? w_old : w_new;
          if (worst > 0.0f) moved++;
          if (s_ip_oldpair ? worst > 0.5f : ip_jump_cut(c, p, cu) > 0.5f) jumped++;
          if (s_ip_strict && worst > lim) s_ip_map[i] = -2;
          if (s_ip_map[i] >= 0 && !s_ip_oldpair) { const int j1 = s_ip_map[i];
                                                  const int jj = (j1 >= 0 && (u32)j1 < s_ipn[kp]) ? map_prev[j1] : -1;
                                                  const float* pp = (jj >= 0 && (u32)jj < n_pp && slots_pp[jj] < MAX_DRAWS)
                                                      ? ppbase + (size_t)slots_pp[jj] * RSX_MAX_VERTEX_CONSTANTS * 4 : NULL;
                                                  u32 na = 0;
                                                  ip_freeze_cand(c, p, pp, cu, s_ip_frz[i], s_ip_alt[i], &na); walt += na; }
          else { memset(s_ip_frz[i], 0, sizeof s_ip_frz[i]); memset(s_ip_alt[i], 0, sizeof s_ip_alt[i]); }
          { static int nd = -1; if (nd < 0) nd = getenv("INTERP_NODEPTH") ? 1 : 0;   /* test: depth-only passes (shadow map) not blended */
            if (nd && (d->rt_off & 0x80000000u)) s_ip_map[i] = -2; }
      }
      /* second pass of the register freeze: keep only jumps many draws share */
      for (u32 i = 0; i < n && !s_ip_oldpair; i++) {
          const int j = s_ip_map[i];
          const D3D12DrawRecord* d = &s_d3d.draws[i];
          if (j < 0 || d->cb_slot >= MAX_DRAWS) continue;
          const u32* cu; int ci; ip_vs_use(d, &cu, &ci);
          u32 nf = ip_freeze_final(s_ip_curp + (size_t)d->cb_slot * RSX_MAX_VERTEX_CONSTANTS * 4,
                                   s_ip_prevp + (size_t)s_ip_prevs[j] * RSX_MAX_VERTEX_CONSTANTS * 4, cu, s_ip_frz[i], s_ip_alt[i]);
          wfrz += nf; if (nf) wfrzd++;
      }
      if (s_ip_why && wframes == 29)   /* once a second: every draw of the depth-only passes (shadow map) */
          for (u32 i = 0; i < n; i++) {
              const D3D12DrawRecord* d = &s_d3d.draws[i];
              if (d->is_clear || d->is_copy || !(d->rt_off & 0x80000000u) || d->cb_slot >= MAX_DRAWS) continue;
              const u32* cu; int ci; ip_vs_use(d, &cu, &ci);
              const int j = s_ip_map[i], b = ci >= 0 ? ci * 4 : 0;
              const float* c = s_ip_curp + (size_t)d->cb_slot * RSX_MAX_VERTEX_CONSTANTS * 4;
              const float* p = j >= 0 ? s_ip_prevp + (size_t)s_ip_prevs[j] * RSX_MAX_VERTEX_CONSTANTS * 4 : c;
              fprintf(s_ip_why, " Z vp=%u,%u,%ux%u", d->vp_x, d->vp_y, d->vp_w, d->vp_h);
              fprintf(s_ip_why, " rt=%X i=%u key=%04X verts=%u pal=%d map=%d bone0 now (%.2f %.2f %.2f) partner (%.2f %.2f %.2f)%c",
                      d->rt_off, i, (unsigned)(s_ipk[kc][i] & 0xFFFF), d->indexed ? d->index_count : d->vertex_count, ci, j,
                      c[b + 3], c[b + 7], c[b + 11], p[b + 3], p[b + 7], p[b + 11], 10);
          }
      if (s_ip_why && ++wframes >= 30) {
          fprintf(s_ip_why, "second: registers kept unblended per frame %.1f in %.1f draws, of them back-and-forth %.1f%c", wfrz / 30.0, wfrzd / 30.0, walt / 30.0, 10);
          wfrz = wfrzd = walt = 0;
          if (0) fprintf(s_ip_why, "second:%c", 10);
          fprintf(s_ip_why, " receivers/frame=%.1f verts/frame=%.0f; registers that jumped (reg:jumps/changes):", rh_n / 30.0, rh_v / 30.0);
          for (u32 r = 0; r < RSX_MAX_VERTEX_CONSTANTS; r++) if (rh[r]) fprintf(s_ip_why, " %u:%u/%u", r, rh[r], rh_all[r]);
          fprintf(s_ip_why, "%c", 10);
          memset(rh, 0, sizeof rh); memset(rh_all, 0, sizeof rh_all); rh_n = rh_v = 0;
          for (int q = 0; q < 24 && wt[q].draws; q++)
              fprintf(s_ip_why, " rt=%-8X draws/frame=%-5.1f identical=%-5.1f no-partner=%-5.1f moving=%-5.1f jump(old)=%-5.1f jump(new)=%-5.1f skinned-identical=%-5.1f cuts=%u%c",
                      wt[q].rt, wt[q].draws / 30.0, wt[q].dupd / 30.0, wt[q].nokey / 30.0, wt[q].moving / 30.0,
                      wt[q].f_old / 30.0, wt[q].f_new / 30.0, wt[q].skdup / 30.0, g_ip_cuts, 10);
          fflush(s_ip_why);
          memset(wt, 0, sizeof wt); wframes = 0;
      }
      for (u32 i = 0; i < n; i++) if (s_ip_map[i] == -2) { s_ip_map[i] = -1; g_ip_unpaired++; }
      /* Shadow layout. The shadow map is an atlas: each character is drawn into its own tile
       * (viewport) with its own light matrix, and whatever receives the shadow carries the
       * matching tile matrix. When a character enters or leaves, the others change tiles;
       * blending a receiver's matrix from the old tile to the new one sweeps other characters'
       * shadows across it for the in-between frames. So when the depth-only passes are not the
       * same list of draws and tiles as last frame, show this frame as is (like a camera cut).
       * INTERP_NOSHCUT=1 = off. */
      int shcut = 0;
      { static u64 last_h; static int off = -1;
        if (off < 0) off = getenv("INTERP_SHCUT") ? 0 : 1;   /* off: the layout changes most frames (tiles are time-shared) */
        u64 h = 1469598103934665603ull;
        for (u32 i = 0; i < n; i++) {
            const D3D12DrawRecord* d = &s_d3d.draws[i];
            if (d->is_clear || d->is_copy || !(d->rt_off & 0x80000000u)) continue;
            const u64 f[] = { s_ipk[kc][i], d->rt_off, d->vp_x, d->vp_y, d->vp_w, d->vp_h };
            for (unsigned q = 0; q < 6; q++) { h ^= f[q]; h *= 1099511628211ull; }
        }
        if (h != last_h && !off && !s_ip_oldpair) shcut = 1;
        if (h != last_h && s_ip_why) fprintf(s_ip_why, "shadow layout changed%c", 10);
        last_h = h; }
      if (shcut || (moved >= 8 && jumped * 10 >= moved * 6)) {
          for (u32 i = 0; i < n; i++) s_ip_map[i] = -1;
          g_ip_cuts++;
          static int cn = 0; if (cn++ < 50 && getenv("INTERP_DBG"))
              fprintf(stderr, "[INTERP] camera cut: %u of %u moving draws jumped, not blending%c", jumped, moved, 10);
      } }
#undef IP_DUPI
    s_ip_slot = 1;
    s_ip_ready = 0;
    interp_write(s_d3d.draws, 1.0f / (float)s_ip_k);
}
/* render_frame tail, before the per-frame reset: keep what a replay needs. */
static void interp_end_frame(void)
{
    if (!ip_on() || s_ip_replay) return;
    s_ip_offs[0] = s_d3d.vb_offset; s_ip_offs[1] = s_d3d.vp_vb_offset;
    s_ip_offs[2] = s_d3d.vp_ib_offset; s_ip_offs[3] = s_d3d.vp_raw_off;
    memcpy(s_ip_draws, s_d3d.draws, sizeof(D3D12DrawRecord) * s_ip_n);
    s_ip_ready = s_ip_n > 0;
    s_ipkc ^= 1;               /* this frame's keys become "previous" */
    s_ipw = (s_ipw + 1) % 3;   /* the next frame captures into the third buffer */
}
static void render_frame(void);
/* Milliseconds until the next blended frame is due; < 0 = none pending (INTERP_FPS off, or this
 * game frame's slots are all shown). For cellGcmSys's display-pacing thread. */
double rsx_d3d12_interp_wait_ms(void)
{
    if (s_ip_k < 2 || !s_ip_ready || s_ip_slot >= s_ip_k) return -1.0;
    const double due = s_ip_t0 + s_ip_slot * (s_ip_span * s_ip_T / s_ip_k);
    const double w = due - perf_now() * 1000.0;
    return w > 0.0 ? w : 0.0;
}
/* Draw the next blended frame when its time has come. Called with the FIFO lock held (cellGcmSys's
 * display-pacing thread), so no guest frame is being recorded mid-replay. */
static double s_ip_cost;   /* running average of one replay's cost (ms) */
static double s_ip_cost_t; /* when it was last measured (ms, perf_now) -- the guard's gentle retry */
static int    s_ip_cost_fresh;   /* this replay is a retry: its cost replaces the estimate */
u32 g_ip_dropped;          /* in-between frames dropped so the game keeps its speed */
u32 g_ip_shadow_kept;      /* IP_SHADOW_REUSE: shadow-atlas draws not redrawn in in-between frames */
u32 g_ip_titlewait_skips;  /* ticks that left the slot for later because the title waited for the walker */
u32 g_ip_real_frames;      /* real (game) frames rendered, for INTERP_DBG */
u32 g_ip_kept;             /* replay draws skipped: their target carries content between frames */
void rsx_d3d12_interp_tick(void)
{
    /* INTERP_DBG=1: once a second, why ticks did or didn't replay. */
    static int dbg = -1; static u32 c_call, c_notready, c_done, c_early, c_replay; static double dbg_t;
    extern u32 g_ip_cuts; extern double g_ip_replay_ms;
    if (dbg < 0) dbg = getenv("INTERP_DBG") ? 1 : 0;
    if (dbg) {
        c_call++;
        double t = perf_now();
        if (t - dbg_t >= 1.0) {
            extern double g_ip_write_ms, g_ip_present_ms, g_ip_gpu_ms, g_ip_setup_ms, g_ip_post_ms, g_ip_real_ms;
            extern u32 g_ip_missed;
            fprintf(stderr, "[INTERP] missed slots %u, real frames' render %.0f ms of this second, span %.2f\n",
                    g_ip_missed, g_ip_real_ms, s_ip_span);
            { extern u32 g_ip_real_frames;
              extern u32 g_ip_unpaired;
              fprintf(stderr, "[INTERP] game frames %u/s (30 = full speed), dropped for speed %u (replay ~%.1f ms), "
                              "display %d fps, draws left unblended (wrong pair) %u, replay draws kept from the real frame %u%c",
                      g_ip_real_frames, g_ip_dropped, s_ip_cost, s_ip_k * 30, g_ip_unpaired, g_ip_kept, 10);
              g_ip_real_frames = 0; g_ip_unpaired = 0; g_ip_kept = 0; }
            g_ip_dropped = 0;
            fprintf(stderr, "[INTERP] slots left for later while the game waited for the walker: %u%c", g_ip_titlewait_skips, 10);
            g_ip_titlewait_skips = 0;
            fprintf(stderr, "[INTERP] shadow-atlas draws kept from the real frame: %u%c", g_ip_shadow_kept, 10);
            g_ip_shadow_kept = 0;
            { extern double g_ip_late_ms, g_ip_late_max;
              fprintf(stderr, "[INTERP] slot start delay avg %.2f ms, max %.2f ms\n",
                      c_replay ? g_ip_late_ms / c_replay : 0.0, g_ip_late_max);
              g_ip_late_ms = 0; g_ip_late_max = 0; }
            g_ip_missed = 0; g_ip_real_ms = 0;
            const double r = c_replay ? (double)c_replay : 1.0;
            fprintf(stderr, "[INTERP] ticks %u: not ready %u, all slots shown %u, too early %u, replayed %u "
                            "(T %.1f ms, replay avg %.2f ms = blend %.2f + setup %.2f + draws %.2f + present %.2f"
                            " + gpu wait %.2f + rest, cuts %u)\n",
                    c_call, c_notready, c_done, c_early, c_replay, s_ip_T,
                    g_ip_replay_ms / r, g_ip_write_ms / r, g_ip_setup_ms / r, g_ip_post_ms / r,
                    g_ip_present_ms / r, g_ip_gpu_ms / r, g_ip_cuts);
            c_call = c_notready = c_done = c_early = c_replay = 0; g_ip_cuts = 0; g_ip_replay_ms = 0;
            g_ip_write_ms = g_ip_present_ms = g_ip_gpu_ms = g_ip_setup_ms = g_ip_post_ms = 0; dbg_t = t;
        }
    }
    if (!ip_on() || s_ip_replay || !s_d3d.initialized) return;
    if (!s_ip_ready) { c_notready++; return; }
    if (s_ip_slot >= s_ip_k) { c_done++; return; }
    const double now = perf_now() * 1000.0;
    /* The slot due now. Slots are spread over 85% of a game frame: the next frame's render can
     * come a little early, and a slot it overtakes is lost. */
    /* One slot per tick, in order: ticks come only a few times a game frame, and jumping to the
     * slot due by the clock skipped the in-between ones. */
    int due = 1 + (int)((now - s_ip_t0) / (s_ip_span * s_ip_T / s_ip_k));
    if (due <= s_ip_slot) { c_early++; return; }
    /* The title is waiting for the walker to read its commands (ring wrap): drawing an in-between frame now
     * holds the FIFO lock and this thread, so the game waits longer (Fixed 120 fps in a heavy fight: game
     * 21.9 -> 17.6 fps, ring wait 99 -> 154 ms/s, RESUME 34). Read commands first; the slot is tried again
     * on the next tick. IP_TITLEWAIT_SKIP=1 = on (opt-in: no gain measured, RESUME 35). */
    { static int tws = -1; if (tws < 0) { const char* e = getenv("IP_TITLEWAIT_SKIP"); tws = (e && e[0] == '1'); }   /* opt-in: no gain measured (RESUME 35) */
      extern volatile long g_gcm_title_waits;
      if (tws && g_gcm_title_waits && boz_ab_phase() != 0) { g_ip_titlewait_skips++; return; } }   /* AB_LIVE phase A = old */
    /* The game comes first: a replay holds the FIFO lock and the GPU, so one that can't
     * finish before the next game frame is due would slow the game itself down (heavy
     * render resolutions). Drop this game frame's remaining in-between frames instead. */
    { static int guard = -1; if (guard < 0) guard = getenv("INTERP_NOGUARD") ? 0 : 1;
      /* The next game frame is due one MEASURED game frame after this one. This used to assume at
       * most 33.3 ms: on a PC where the game runs under 30 fps (a tester at 22) every slot past
       * 31 ms was dropped, most of them, and the chosen 60/90/120 fps had no effect. The slots are
       * already spread over the measured frame time (s_ip_T), so let them use all of it.
       * INTERP_SLOW_SPREAD=0 = old. */
      static int spread = -1; if (spread < 0) { const char* e = getenv("INTERP_SLOW_SPREAD"); spread = !(e && *e == '0'); }
      const double frame_ms = spread ? s_ip_T : (s_ip_T < 33.3 ? s_ip_T : 33.3);
      if (guard && s_ip_cost > 0.0 && now + s_ip_cost > s_ip_t0 + frame_ms - 2.0) {
          /* Gentle retry (2026-11-13): the estimate is only measured on replays, so after ONE slow replay
           * (a GPU wait, a compile) no in-between frame was ever shown again for the rest of the fight -- the
           * picture fell back to 30 fps. About once a second, try one again; its own cost then replaces the
           * estimate. A retry that is still too slow costs one late slot a second. INTERP_GUARD_STICKY=1 = old. */
          static int gentle = -1; if (gentle < 0) gentle = getenv("INTERP_GUARD_STICKY") ? 0 : 1;
          if (gentle && now - s_ip_cost_t > 1000.0) { s_ip_cost_t = now; s_ip_cost_fresh = 1; }
          else { s_ip_slot = s_ip_k; c_done++; g_ip_dropped++; s_ip_dropped_now = 1; return; } } }
    c_replay++;
    { extern double g_ip_late_ms, g_ip_late_max;   /* how long after its due time this slot starts */
      const double late = now - (s_ip_t0 + s_ip_slot * (s_ip_span * s_ip_T / s_ip_k));
      g_ip_late_ms += late; if (late > g_ip_late_max) g_ip_late_max = late; }
    int m = s_ip_slot + 1;
    s_ip_slot = m;
    s_ip_rr ^= 1;   /* BOZ_GPU_OVERLAP: alternate in-between constant regions (the one before last has finished) */
    { const double w0 = perf_now();
      s_ip_wr_replay = 1; interp_write(s_ip_draws, (float)m / (float)s_ip_k); s_ip_wr_replay = 0;
      g_ip_write_ms += (perf_now() - w0) * 1000.0; }
    /* Replay: park whatever the next frame has recorded so far, put the shown frame's records
     * back (its vertex data and constants live in its own parity half), draw, then restore. */
    const u32 live_n = s_d3d.draw_count < MAX_DRAWS ? s_d3d.draw_count : MAX_DRAWS;
    const int live_par = s_d3d.vp_parity;
    const u32 live_offs[4] = { s_d3d.vb_offset, s_d3d.vp_vb_offset, s_d3d.vp_ib_offset, s_d3d.vp_raw_off };
    memcpy(s_ip_live, s_d3d.draws, sizeof(D3D12DrawRecord) * live_n);
    memcpy(s_d3d.draws, s_ip_draws, sizeof(D3D12DrawRecord) * s_ip_n);
    s_d3d.draw_count = s_ip_n;
    s_d3d.vp_parity = s_ip_parity;
    s_d3d.vb_offset = s_ip_offs[0]; s_d3d.vp_vb_offset = s_ip_offs[1];
    s_d3d.vp_ib_offset = s_ip_offs[2]; s_d3d.vp_raw_off = s_ip_offs[3];
    s_ip_replay = 1;
    s_present_this_frame = 1;
    const double rt0 = perf_now();
    render_frame();
    { const double dt = (perf_now() - rt0) * 1000.0;
      g_ip_replay_ms += dt;
      /* One slow replay (a compile, a GPU wait: 11-15 ms seen against ~1.3 ms usual) moved the estimate to
       * ~3.6 ms and made the following slots drop. A sample counts at most 2x the estimate + 1 ms, so a real
       * rise still shows within a few replays. INTERP_RATE_OLD=1 = old. */
      { static int rate_old = -1; if (rate_old < 0) rate_old = getenv("INTERP_RATE_OLD") ? 1 : 0;
        double ds = dt;
        if (!rate_old && boz_ab_phase() != 0 && s_ip_cost > 0.0 && !s_ip_cost_fresh && ds > s_ip_cost * 2.0 + 1.0) ds = s_ip_cost * 2.0 + 1.0;
        s_ip_cost = (s_ip_cost > 0.0 && !s_ip_cost_fresh) ? s_ip_cost * 0.8 + ds * 0.2 : dt; }
      s_ip_cost_fresh = 0; s_ip_cost_t = perf_now() * 1000.0; }
    s_ip_replay = 0;
    memcpy(s_d3d.draws, s_ip_live, sizeof(D3D12DrawRecord) * live_n);
    s_d3d.draw_count = live_n;
    s_d3d.vp_parity = live_par;
    s_d3d.vb_offset = live_offs[0]; s_d3d.vp_vb_offset = live_offs[1];
    s_d3d.vp_ib_offset = live_offs[2]; s_d3d.vp_raw_off = live_offs[3];
}

/* Snapshot the VP constant bank + viewport epilogue for one draw into its
 * vp_cb slot. Runs at record time so every draw keeps the constants that
 * were live when the guest issued it. */
static void vp_record_cb(u32 slot, int vs_idx, const D3D12DrawRecord* dr)
{
    const rsx_state* st = s_d3d.current_rsx_state;
    if (!s_d3d.vp_cb_mapped || !st || slot >= MAX_DRAWS) return;
    /* FP texcoord scale (b1): 1/size for UNnormalized textures (fmt bit
     * 0x40 -- wave samples everything in texel space), 1.0 otherwise. */
    if (s_d3d.vp_fpcb_mapped) {
        float* ts = (float*)((char*)s_d3d.vp_fpcb_mapped
            + ((u64)s_d3d.vp_parity * MAX_DRAWS + slot) * VP_FPCB_STRIDE);
        for (int _u = 0; _u < 4; _u++) {
            float sx = 1.0f, sy = 1.0f;
            if (dr && dr->tex[_u].set && (dr->tex[_u].fmt & 0x40) &&
                dr->tex[_u].w && dr->tex[_u].h) {
                sx = 1.0f / (float)dr->tex[_u].w;
                sy = 1.0f / (float)dr->tex[_u].h;
            }
            ts[_u*4+0] = sx; ts[_u*4+1] = sy; ts[_u*4+2] = 0.0f; ts[_u*4+3] = 0.0f;
        }
        /* rsx_alphatest (b1[4]): x=enable, y=ref/255, z=func-0x200. D3D12
         * has no fixed alpha test; guest FPs discard on it dynamically
         * (wave's colour wheel is a disc via alpha test -- without it the
         * palette drew as an opaque square). */
        if (dr && !getenv("NO_ALPHATEST")) {
            { static int _at = 0;
              if (((dr->alpha_ctl >> 16) & 1u) && _at++ < 4)
                  printf("[ALPHATEST] enable func=%u ref=%u\n",
                         (dr->alpha_ctl >> 8) & 0xFFu, dr->alpha_ctl & 0xFFu); }
            ts[16] = (float)((dr->alpha_ctl >> 16) & 1u);
            ts[17] = (float)(dr->alpha_ctl & 0xFFu) / 255.0f;
            ts[18] = (float)((dr->alpha_ctl >> 8) & 0x07u);
            ts[19] = 0.0f;
        } else {
            ts[16] = 0.0f; ts[17] = 0.0f; ts[18] = 7.0f; ts[19] = 0.0f;
        }

        /* rsx_zremap (b1 float 276..283): each unit's CONTROL1 remap as a
         * D3D12 component-mapping word. A unit that samples a depth surface
         * is bound to the depth buffer itself (one channel), so its shader
         * applies this crossbar to the re-encoded bytes. */
        for (int _u = 0; _u < 8; _u++)
            ts[276 + _u] = (dr && dr->tex[_u].set)
                ? (float)rsx_remap_to_d3d(dr->tex[_u].ctrl1, 0x85) : 0.0f;
        /* fp_k[]: the program's inline fragment constants, re-read from the
         * guest ucode every draw. The decompiler emits fp_k[i] lookups instead
         * of baking these in as literals, so the compiled shader no longer
         * changes when the title re-patches them -- which is what forced the
         * pipeline cache to key on a hash of the ucode bytes. */
        if (dr && dr->fp_addr) {
            extern uint8_t* vm_base;
            extern u32 cellGcmResolveLocated(int, u32);
            u32 foff = cellGcmResolveLocated((dr->fp_addr & 0x3u) == 1,
                                             dr->fp_addr & ~0x3u);
            if (vm_base && foff != 0xFFFFFFFFu)
                rsx_fp_extract_consts(vm_base + foff, 4096, &ts[20], 64);   /* fp_k[64] */
            /* FPK_HASH=<code hash hex>: print that program's 40 first constants once. */
            { static int on = -1; static u32 want = 0;
              if (on < 0) { const char* e = getenv("FPK_HASH"); on = e ? 1 : 0; want = e ? (u32)strtoul(e, NULL, 16) : 0; }
              if (on == 1 && vm_base && foff != 0xFFFFFFFFu && rsx_fp_code_hash(vm_base + foff, 4096) == want) {
                  on = 2;
                  for (int k = 0; k < 40; k++)
                      fprintf(stderr, "[FPKH] c%d = (%g, %g, %g, %g)\n", k,
                              ts[20 + k*4], ts[21 + k*4], ts[22 + k*4], ts[23 + k*4]);
              } }
            /* FPK_DBG=1: the fragment constants as the shader will see them.
             * A program whose only output is fp_k[0].xxxx renders black if
             * those constants never arrive, which looks identical from the
             * outside to geometry that never rasterised. */
            { static int fk = -1; if (fk < 0) fk = getenv("FPK_DBG") ? 1 : 0;
              static int n = 0;
              if (fk && n < 12 && dr->fp_addr != 0x00EC2B02u) { n++;
                  fprintf(stderr, "[FPK] tex0=0x%08X fp=0x%08X k0=(%g %g %g %g)"
                                  " k1=(%g %g %g %g)%c",
                          dr->tex[0].raw, dr->fp_addr,
                          ts[20], ts[21], ts[22], ts[23],
                          ts[24], ts[25], ts[26], ts[27], 10);
                  const u32 raw = dr->fp_addr & ~0x3u;
                  const u32 ea_main  = cellGcmResolveLocated(0, raw);
                  const u32 ea_local = cellGcmResolveLocated(1, raw);
                  fprintf(stderr, "[FPK]   ucode main@0x%08X:", ea_main);
                  for (int b = 0; b < 48; b++) fprintf(stderr, "%s%02X", (b%16)?" ":"  |", vm_base[ea_main + b]);
                  fputc(10, stderr); }
              /* distinct fragment programs seen -- if every draw shares one,
               * SET_SHADER_PROGRAM is not being tracked per draw. */
              if (fk) { static u32 seen[16]; static int ns = 0; int f = 0;
                  for (int q = 0; q < ns; q++) if (seen[q] == dr->fp_addr) f = 1;
                  if (!f && ns < 16) { seen[ns++] = dr->fp_addr;
                      fprintf(stderr, "[FPK] distinct fp #%d = 0x%08X%c", ns, dr->fp_addr, 10); } } }
        }
    }
    char* dst = (char*)s_d3d.vp_cb_mapped
        + ((u64)s_d3d.vp_parity * MAX_DRAWS + slot) * VP_CB_STRIDE;
    memcpy(dst, st->vertex_constants, RSX_MAX_VERTEX_CONSTANTS * 16);
    interp_diag_capture(slot, st->vertex_constants);
    interp_capture(slot, st->vertex_constants);
    /* The raw-vertex block after vp_posoffset: off unless the indexed raw
     * path fills it (vp_record_raw); slots are reused frame to frame. */
    u8* tl = s_cbtail[s_d3d.vp_parity & 1][slot];   /* this slot's tail, built here, written to dst at the end */
    memset(tl + 32, 0, 33 * 16);
    if (dr) ((D3D12DrawRecord*)dr)->raw = 0;
    /* VP_MVP=<N>: the constant bank as the shader will see it, for the first N
     * draws. A snapshot taken from a stale rsx_state looks exactly like a broken
     * vertex program from the outside -- both give zero fragments. */
    { static int cap = -1, seen = 0;
      if (cap < 0) { const char* e = getenv("VP_MVP"); cap = e ? atoi(e) : 0; }
      if (cap && seen < cap) { seen++;
        const float* c = (const float*)dst;
        int last_nz = -1;
        for (int i = 0; i < RSX_MAX_VERTEX_CONSTANTS * 4; i++)
            if (c[i] > 1e-9f || c[i] < -1e-9f) last_nz = i / 4;
        fprintf(stderr, "[VPMVP] slot=%u lastNZ=c%d  c260=(%g %g %g %g) c467=(%g %g %g %g)\n",
                slot, last_nz,
                c[260*4+0], c[260*4+1], c[260*4+2], c[260*4+3],
                c[467*4+0], c[467*4+1], c[467*4+2], c[467*4+3]); } }
    /* RSX_DBG_CB=<hex tex0 offset>: the constants as they land in the per-draw
     * constant buffer for that texture's draws -- i.e. exactly what the shader
     * samples, not what the CPU-side rsx_state holds. Those two agreeing is an
     * assumption worth checking directly when a draw transforms to nothing. */
    const float* vpx_dbg = (const float*)tl;
    { static const char* dc = (const char*)1; static u32 wantc = 0; static int n = 0;
      if (dc == (const char*)1) { dc = getenv("RSX_DBG_CB");
                                  wantc = dc ? (u32)strtoul(dc, NULL, 16) : 0; }
      if (wantc && dr && dr->tex[0].raw == wantc && n < 4) { n++;
          const float* c = (const float*)dst;
          fprintf(stderr, "[DUCKCB] slot=%u vs_idx=%d posscale=(%g %g %g) posoffset=(%g %g %g)%c",
                  slot, vs_idx, vpx_dbg[0], vpx_dbg[1], vpx_dbg[2],
                  vpx_dbg[4], vpx_dbg[5], vpx_dbg[6], 10);
          for (int r = 256; r <= 259; r++)
              fprintf(stderr, "[DUCKCB]   c%d=(%g %g %g %g)%c", r,
                      c[r*4+0], c[r*4+1], c[r*4+2], c[r*4+3], 10);
      } }

    /* Viewport epilogue (see the render_frame notes this logic came from):
     * x/y identity, z lane remaps GL clip z when the guest programs one. */
    float* vpx = (float*)tl;
    const float* vs_ = st->viewport_scale;
    const float* vo_ = st->viewport_offset;
    vpx[0] = vpx[1] = vpx[3] = 1.0f;
    vpx[4] = vpx[5] = vpx[7] = 0.0f;
    if (vs_[2] != 0.0f) { vpx[2] = vs_[2]; vpx[6] = vo_[2]; }
    else                { vpx[2] = 1.0f;   vpx[6] = 0.0f;   }
    /* DBG_ZOOM=<k> with DBG_CENTER="cx,cy": a debug camera applied in CLIP space,
     * not a framebuffer crop -- the geometry is re-rasterized at full resolution.
     * The shader epilogue already computes
     *     pos.xyz = _p.xyz * vp_posscale + _p.w * vp_posoffset
     * so recentring NDC point c and magnifying by k is exactly
     *     pos.xy = _p.xy * k + _p.w * (-c * k).
     * Rubber Ducky frames its ducks near the bottom edge of the viewport and its
     * camera only moves from the analog sticks, so without this there is no way
     * to look at the subject of the demo. It changes the view, nothing else:
     * same draws, same transform, same textures. */
    { static int z = -1; static float k = 1.0f, cx = 0.0f, cy = 0.0f;
      if (z < 0) { const char* e = getenv("DBG_ZOOM");
                   k = e ? (float)atof(e) : 1.0f;
                   z = (e && k > 0.0f) ? 1 : 0;
                   const char* ce = getenv("DBG_CENTER");
                   if (ce) { double a = 0, b = 0; sscanf(ce, "%lf,%lf", &a, &b);
                             cx = (float)a; cy = (float)b; } }
      if (z) { float ux = cx, uy = cy;
               static int lock = -1;
               if (lock < 0) { const char* le = getenv("DBG_LOCK"); lock = le ? atoi(le) : 0; }
               if (lock && s_lock_valid) { ux = s_lock_x; uy = s_lock_y; }
               vpx[0] = k; vpx[1] = k; vpx[4] = -ux * k; vpx[5] = -uy * k; } }

    /* Garbage-projection fallback (vkcube; see the original comment). */
    int uses_c03 = (vs_idx >= 0 && vs_idx < s_d3d.vp_vs_n)
                       ? s_d3d.vp_vs[vs_idx].uses_c03 : s_d3d.vp_uses_c03;
    float* c = (float*)dst;
    float c00 = ((const float*)st->vertex_constants)[0];   /* (was read back from the write-combined slot) */
    int garbage = !(c00 > 0.0f && c00 < 8.0f);
    static int nofix = -1, fixp = -1;   /* (were two getenv calls per draw) */
    if (nofix < 0) { nofix = getenv("VP_NOFIXPROJ") ? 1 : 0; fixp = getenv("VP_FIXPROJ") ? 1 : 0; }
    if (nofix) garbage = 0;
    if ((garbage && uses_c03) || fixp) {
        { static int _fb = 0; if (_fb++ < 6)
            printf("[VPFB] fallback proj on draw slot %u (c00=%g vs_idx=%d)\n",
                   slot, c00, vs_idx); }
        for (int _i = 0; _i < 16; _i++) c[_i] = 0.0f;
        c[0]=1.358f; c[5]=2.414f; c[11]=1.0f;
        c[10]=1.0f/99.0f; c[14]=-1.0f/99.0f;
        vpx[2] = 1.0f; vpx[6] = 0.0f;
    }
    memcpy(dst + RSX_MAX_VERTEX_CONSTANTS * 16, tl, CB_TAIL);
}

/* Which offscreen surface (if any) does the current RSX state render to?
 * Returns 0 for a display buffer (backbuffer), else the surface's RAW RSX
 * offset. RTs are keyed by raw offset -- a texture bound at the same raw
 * offset is the same buffer (surface and texture registers share the offset
 * space; location bits differ but one title doesn't alias local vs main at
 * one offset), which sidesteps guessing the surface's context DMA location. */
static u32 s_cur_disp_raw;   /* display buffer the last current_rt_off() == 0 named */
static u32 current_rt_off(u32* out_w, u32* out_h, u32 out_mrt[3])
{
    s_cur_disp_raw = 0;
    extern int cellGcmOffsetIsDisplay(u32 offset);
    const rsx_state* st = s_d3d.current_rsx_state;
    if (out_w) *out_w = 0;
    if (out_h) *out_h = 0;
    if (out_mrt) out_mrt[0] = out_mrt[1] = out_mrt[2] = 0;
    if (!st) return 0;
    /* SET_SURFACE_COLOR_TARGET: 1 = A, 2 = B, 0x13 = MRT1 (A+B),
     * 0x17 = MRT2 (A+B+C), 0x1F = MRT3 (A+B+C+D). */
    int sel = (st->color_target == 2) ? 1 : 0;
    u32 raw = st->surface_color_offset[sel];
    if (out_mrt) {
        if (st->color_target >= 0x13) out_mrt[0] = st->surface_color_offset[1];
        if (st->color_target >= 0x17) out_mrt[1] = st->surface_color_offset[2];
        if (st->color_target >= 0x1F) out_mrt[2] = st->surface_color_offset[3];
    }
    { static int _rs = -1; if (_rs < 0) _rs = getenv("RT_SEQDBG") ? 1 : 0;
      static u32 _last = 0; static int _n2 = 0;
      if (_rs && st->surface_color_offset[0] != _last && _n2 < 400000) {
          _last = st->surface_color_offset[0]; _n2++;
          fprintf(stderr, "[RTSEQ] #%d -> 0x%X%c", _n2, _last, 10); } }
    { static int _ro = -1; if (_ro < 0) _ro = getenv("RT_OFFDBG") ? 1 : 0;
      static u32 _seen[32]; static int _ns = 0;
      if (_ro) { u32 _k = st->surface_color_offset[0] ^ (st->color_target << 24)
                        ^ (st->surface_clip_w << 8) ^ st->surface_format;
        int _f = 0; for (int _i = 0; _i < _ns; _i++) if (_seen[_i] == _k) _f = 1;
        if (!_f && _ns < 32) { _seen[_ns++] = _k;
        fprintf(stderr, "[RTOFF] fmt=0x%X tgt=0x%X off[0]=0x%X off[1]=0x%X zeta=0x%X clip=%ux%u disp=%d -> 0x%X\n",
                st->surface_format, st->color_target, st->surface_color_offset[0], st->surface_color_offset[1],
                st->surface_zeta_offset, st->surface_clip_w, st->surface_clip_h,
                cellGcmOffsetIsDisplay(raw), cellGcmOffsetIsDisplay(raw) ? 0 : raw); } } }
    /* SET_SURFACE_COLOR_TARGET NONE: a depth-only pass (BoZ: shadow map at
     * zeta 0xBE0000, depth prepasses at 0x3830000 / 0x3C00000). The hardware
     * writes no colour; offset 0 here is NOT a display buffer. Give it a
     * private dummy colour target keyed by the zeta offset (bit 31 set so no
     * texture lookup can match it) -- its 640x360 pass used to land on the
     * backbuffer as a black quarter-screen block. RT_NONE_AS_DISPLAY=1 = old. */
    if (st->color_target == 0 && !getenv("RT_NONE_AS_DISPLAY")) {
        u32 w = st->surface_clip_w, h = st->surface_clip_h;
        if (w < 16 || w > 4096 || h < 16 || h > 4096) { w = 0; h = 0; }
        if (out_w) *out_w = w;
        if (out_h) *out_h = h;
        if (out_mrt) out_mrt[0] = out_mrt[1] = out_mrt[2] = 0;
        return 0x80000000u | (st->surface_zeta_offset & 0x7FFFFFFFu) | 0x10u;
    }
    /* A display buffer counts as the backbuffer only at display size. BoZ's
     * battle reuses display-buffer memory as a 640x360 scratch target after the
     * frame's composite; mapping that onto the backbuffer painted a black
     * quarter-screen block over every battle frame. */
    if (cellGcmOffsetIsDisplay(raw)) {
        u32 cw = st->surface_clip_w, ch = st->surface_clip_h;
        if (getenv("RT_DISPLAY_ANYSIZE") || cw < 16 || ch < 16 ||
            (cw == s_d3d.width && ch == s_d3d.height)) {
            s_cur_disp_raw = raw;
            return 0;
        }
    }
    /* The display buffer at offset 0 used as a SMALLER scratch surface (BoZ's hit-blur passes,
     * 320x180, when the player takes a hit). Returned as 0 it meant "the screen": the blur
     * passes were stamped onto the visible frame and the texture read of that surface got
     * stale display memory -- a one-frame darkened screen / big dark or red triangles.
     * It gets a private target instead (RT_SCRATCH0); texture reads at offset 0 of the same
     * size resolve to it (tex_rt_find). RT_SCRATCH0_OFF=1 = old. */
    if (raw == 0 && !getenv("RT_SCRATCH0_OFF")) {
        u32 cw = st->surface_clip_w, ch = st->surface_clip_h;
        if (cw >= 16 && ch >= 16 && cw <= 4096 && ch <= 4096 &&
            !(cw == s_d3d.width && ch == s_d3d.height)) {
            if (out_w) *out_w = cw;
            if (out_h) *out_h = ch;
            return RT_SCRATCH0;
        }
    }
    /* RT_DISPLAY_BY_SIZE=1: also treat a single-target surface whose clip
     * exactly matches the display resolution as the backbuffer.
     *
     * cellGcmSetDisplayBuffer only registers the buffers the FLIP may point at;
     * a guest is free to render into a different surface of the same size and
     * flip to it later (PSGL does). Matching offsets alone then classifies every
     * draw as offscreen, has_display stays 0, and render_frame() -- which is
     * what draws ALL recorded geometry -- is never called. The backbuffer shows
     * only the clear, which looks exactly like "nothing rasterizes". */
    { static int _bs = -1; if (_bs < 0) _bs = getenv("RT_DISPLAY_BY_SIZE") ? 1 : 0;
      if (_bs && st->color_target < 0x13 &&
          st->surface_clip_w == s_d3d.width && st->surface_clip_h == s_d3d.height)
          return 0; }
    /* Surface clip dims when sane; else the window size. Any size works --
     * passes draw normalized full-surface quads -- this only picks resolution. */
    u32 w = st->surface_clip_w, h = st->surface_clip_h;
    if (w < 16 || w > 2048 || h < 16 || h > 2048) { w = 0; h = 0; }
    if (out_w) *out_w = w;
    if (out_h) *out_h = h;
    return raw;
}

/* RSX surface colour format (SET_SURFACE_FORMAT bits [4:0]) -> DXGI. Float
 * targets matter: wave's water height maps store SIGNED values (F_W16..),
 * demosaic's differential planes likewise -- RGBA8 clamps them to zero. */
static DXGI_FORMAT rsx_surface_dxgi(u32 fmt)
{
    switch (fmt & 0x1F) {
    case 0x0B: return DXGI_FORMAT_R16G16B16A16_FLOAT; /* F_W16Z16Y16X16 */
    case 0x0C: return DXGI_FORMAT_R32G32B32A32_FLOAT; /* F_W32Z32Y32X32 */
    case 0x0D: return DXGI_FORMAT_R32_FLOAT;          /* F_X32          */
    default:   return DXGI_FORMAT_R8G8B8A8_UNORM;
    }
}

/* RTDBG=1: remember recent RT offsets, to report a frame where a texture that was a render
 * target until now is sampled from guest memory instead, and RTs recreated at a new size. */
static struct { u32 off; u64 frame; } s_rt_hist[64];
static int rtdbg_on(void) { static int on = -1; if (on < 0) on = getenv("RTDBG") ? 1 : 0; return on; }
static void rt_hist_note(u32 off)
{
    int free_i = -1, old_i = 0;
    for (int i = 0; i < 64; i++) {
        if (s_rt_hist[i].off == off) { s_rt_hist[i].frame = s_d3d.frame_count; return; }
        if (!s_rt_hist[i].off && free_i < 0) free_i = i;
        if (s_rt_hist[i].frame < s_rt_hist[old_i].frame) old_i = i;
    }
    const int k = free_i >= 0 ? free_i : old_i;
    s_rt_hist[k].off = off; s_rt_hist[k].frame = s_d3d.frame_count;
}
static int rt_hist_recent(u32 off)
{
    for (int i = 0; i < 64; i++)
        if (s_rt_hist[i].off == off && s_d3d.frame_count - s_rt_hist[i].frame < 120) return 1;
    return 0;
}
static int off_rt_find(u32 off)
{
    if (!off) return -1;
    for (int i = 0; i < MAX_OFF_RTS; i++)
        if (s_d3d.off_rt[i].res && s_d3d.off_rt[i].off == off) return i;
    return -1;
}
/* A sampled texture -> the offscreen RT that holds it. Offset 0 is the display buffer; as a
 * texture of a smaller size it is the scratch surface current_rt_off() maps to RT_SCRATCH0. */
static int tex_rt_find(u32 raw, u32 w, u32 h)
{
    if (raw) return off_rt_find(raw);
    if (getenv("RT_SCRATCH0_OFF")) return -1;
    const int i = off_rt_find(RT_SCRATCH0);
    return (i >= 0 && s_d3d.off_rt[i].w == w && s_d3d.off_rt[i].h == h) ? i : -1;
}

/* Fingerprint of the guest memory behind an offscreen RT. Our GPU never
 * writes RT contents back to guest memory, so if these bytes change after we
 * last drew into the RT, the GAME wrote them (CPU or DMA): the memory now holds
 * a texture, and the RT resource holding older GPU output must stop shadowing
 * it. BoZ puts each character's costume texture where the previous one's was
 * generated: switching characters quickly showed the previous character's
 * colours (Vegeta in Goku's orange or the Saibaman's green) or a white body.
 * RT_GUEST_CHECK=0 disables. */
static u32 off_rt_guest_csum(const OffRT* r)
{
    extern uint8_t* vm_base;
    extern u32 cellGcmResolveLocated(int local, u32 offset);
    u32 ea = cellGcmResolveLocated(1, r->off);
    if (ea == 0xFFFFFFFFu || !vm_base) return 0;
    return tex_csum(vm_base + ea, r->w * r->h * 4u) | 1u;
}
static void off_rt_note_drawn(int i)
{
    OffRT* r = &s_d3d.off_rt[i];
    if (r->gcs_frame == (u64)s_d3d.frame_count + 1) return;
    r->gcs = off_rt_guest_csum(r);
    r->gcs_frame = (u64)s_d3d.frame_count + 1;
}
/* 1 = the guest overwrote this RT's memory since it was drawn: retire it. */
static int off_rt_guest_changed(int i)
{
    static int on = -1;
    if (on < 0) { const char* e = getenv("RT_GUEST_CHECK"); on = (e && *e == '0') ? 0 : 1; }
    OffRT* r = &s_d3d.off_rt[i];
    if (!on || !r->gcs_frame || r->gcs_frame == (u64)s_d3d.frame_count + 1) return 0;
    u32 cs = off_rt_guest_csum(r);
    if (!cs || cs == r->gcs) return 0;
    { static int n = 0; if (n++ < 16)
        fprintf(stderr, "[RTGUEST] RT 0x%08X %ux%u: guest memory rewritten -- sampling it as a texture%c",
                r->off, r->w, r->h, 10); }
    r->off = 0;          /* lookups miss it from now on; the slot is reused by off_rt_get */
    r->gcs_frame = 0;
    return 1;
}

/* Ensure an RT resource exists for this surface; (re)creates the RTV at
 * rt_rtv_heap[i] and the SRV at srv_heap[RT_SRV_BASE+i]. */
static int off_rt_get(u32 off, u32 w, u32 h, u32 rsx_fmt)
{
    if (!off || !s_d3d.rt_rtv_heap || !s_d3d.srv_heap) return -1;
    if (!w) w = s_d3d.width;
    if (!h) h = s_d3d.height;
    DXGI_FORMAT want_fmt = rsx_surface_dxgi(rsx_fmt);
    /* RT_FORCE_RGBA8=1: allocate every offscreen target as R8G8B8A8 rather than
     * its native format. A title whose final composite reads a half-float
     * surface cannot be shown with a plain CopyTextureRegion, and giving it an
     * 8-bit target costs HDR precision but makes the composite a same-format
     * copy. A stopgap for looking at the frame, not a rendering fix. */
    { static int f8 = -1;
      if (f8 < 0) { const char* e = getenv("RT_FORCE_RGBA8"); f8 = e ? atoi(e) : 0; }
      if (f8) want_fmt = DXGI_FORMAT_R8G8B8A8_UNORM; }
    int slot = off_rt_find(off);
    if (slot >= 0) {
        OffRT* r = &s_d3d.off_rt[slot];
        if (r->w == w && r->h == h && r->dxgi == (u32)want_fmt && r->pw == SC(w) && r->ph == SC(h))
            { r->used = 1; r->last_used = s_d3d.frame_count; return slot; }   /* (a new render scale recreates it) */
        /* The frame in flight still references this resource -- releasing it here
         * is "was deleted prior to closing the command list" (D3D12 message 921),
         * and every draw recorded against it silently lands nowhere while the
         * replacement reads back empty. Let the GPU finish first. Recreations are
         * rare (a surface changing size), so the stall costs nothing. */
        if (rtdbg_on()) { static int n = 0; if (n++ < 500)
            fprintf(stderr, "[RTDBG] frame %llu: RT %X recreated %ux%u fmt %u -> %ux%u fmt %u (contents lost)%c",
                    (unsigned long long)s_d3d.frame_count, off, r->w, r->h, r->dxgi, w, h, (u32)want_fmt, 10); }
        wait_for_gpu();
        r->res->lpVtbl->Release(r->res); r->res = NULL;   /* dims/format changed */
        if (r->up) { r->up->lpVtbl->Release(r->up); r->up = NULL; }
    } else {
        /* The pool: every fighter's generated costume textures take slots and stay. When it was full
         * this evicted the FIRST slot not used this frame, i.e. the oldest, permanent targets (UI
         * layer, scene), and costume textures the game draws only once came back empty: a black
         * character screen, fighters with black faces or no head after browsing many fighters (a
         * player's session reached slot 47, then reused slot 1). Now: slots the game has abandoned
         * first, then the least recently used. RT_POOL_LIMIT=<n> caps the pool (tests). The cap is
         * lower at high render scales: each 1024x1024 costume target grows with the scale. */
        static int pool_env = -1;
        if (pool_env < 0) { const char* e = getenv("RT_POOL_LIMIT"); pool_env = e ? atoi(e) : 0; }
        int pool = pool_env > 0 ? pool_env : (s_rs100 <= 150 ? MAX_OFF_RTS : s_rs100 <= 200 ? 96 : 48);
        if (pool > MAX_OFF_RTS) pool = MAX_OFF_RTS;
        for (int i = 0; i < pool; i++)
            if (!s_d3d.off_rt[i].res) { slot = i; break; }
        if (slot < 0) {   /* evict: abandoned first, then least recently used, never one used this frame */
            u64 best = ~0ull;
            for (int i = 0; i < pool; i++) {
                if (s_d3d.off_rt[i].used) continue;
                const u64 score = s_d3d.off_rt[i].off ? s_d3d.off_rt[i].last_used + 1 : 0;
                { static int oldev = -1; if (oldev < 0) oldev = getenv("RT_EVICT_OLD") ? 1 : 0;   /* tests: first unused slot */
                  if (oldev) { slot = i; break; } }
                if (score < best) { best = score; slot = i; }
            }
            if (slot < 0) return -1;
            { static int ne; if (ne++ < 40)
                fprintf(stderr, "[RTPOOL] full (%d): evicting slot %d, RT 0x%08X %ux%u, last used frame %llu (now %llu), for 0x%08X %ux%u%c",
                        pool, slot, s_d3d.off_rt[slot].off, s_d3d.off_rt[slot].w, s_d3d.off_rt[slot].h,
                        (unsigned long long)s_d3d.off_rt[slot].last_used, (unsigned long long)s_d3d.frame_count, off, w, h, 10); }
            wait_for_gpu();   /* same hazard as above: the frame may still use it */
            s_d3d.off_rt[slot].res->lpVtbl->Release(s_d3d.off_rt[slot].res);
            s_d3d.off_rt[slot].res = NULL;
            if (s_d3d.off_rt[slot].up) {
                s_d3d.off_rt[slot].up->lpVtbl->Release(s_d3d.off_rt[slot].up);
                s_d3d.off_rt[slot].up = NULL;
            }
        }
    }
    OffRT* r = &s_d3d.off_rt[slot];
    D3D12_HEAP_PROPERTIES hp = {0}; hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC td = {0};
    td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    td.Width = SC(w); td.Height = SC(h); td.DepthOrArraySize = 1; td.MipLevels = 1;   /* render scale */
    td.Format = want_fmt; td.SampleDesc.Count = 1;
    td.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    td.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    D3D12_CLEAR_VALUE cv = {0};
    cv.Format = td.Format;
    if (FAILED(s_d3d.device->lpVtbl->CreateCommittedResource(
            s_d3d.device, &hp, D3D12_HEAP_FLAG_NONE, &td,
            D3D12_RESOURCE_STATE_COPY_DEST, &cv,
            &IID_ID3D12Resource, (void**)&r->res)))
        return -1;
    r->off = off; r->w = w; r->h = h; r->dxgi = (u32)want_fmt;
    r->tex_ea = 0; r->last_used = s_d3d.frame_count;
    r->pw = (u32)td.Width; r->ph = td.Height;
    r->st = D3D12_RESOURCE_STATE_COPY_DEST;
    r->used = 1;

    /* Populate the new RT from guest memory: titles CPU-initialise their
     * render-target buffers (wave fills the height fields with texels of
     * (0,0,0, 1.0f) -- the .w is 'inverse of mass'; from an all-zero GPU
     * resource the water simulation can never boot). Guest data is
     * big-endian and tightly packed. */
    {
        extern uint8_t* vm_base;
        extern u32 cellGcmResolveOffset(u32);
        u32 bpp = (want_fmt == DXGI_FORMAT_R16G16B16A16_FLOAT) ? 8u :
                  (want_fmt == DXGI_FORMAT_R32G32B32A32_FLOAT) ? 16u :
                  (want_fmt == DXGI_FORMAT_R32_FLOAT) ? 4u : 4u;
        const u32 pw = SC(w), ph = SC(h);   /* render scale: guest texels repeated (nearest) */
        u32 pitch = (pw * bpp + 255) & ~255u;
        u32 src = cellGcmResolveOffset(off);
        if (vm_base && src != 0xFFFFFFFFu) {
            D3D12_HEAP_PROPERTIES hu = {0}; hu.Type = D3D12_HEAP_TYPE_UPLOAD;
            D3D12_RESOURCE_DESC bd = {0};
            bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            bd.Width = (u64)pitch * ph; bd.Height = 1; bd.DepthOrArraySize = 1;
            bd.MipLevels = 1; bd.SampleDesc.Count = 1;
            bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            if (SUCCEEDED(s_d3d.device->lpVtbl->CreateCommittedResource(
                    s_d3d.device, &hu, D3D12_HEAP_FLAG_NONE, &bd,
                    D3D12_RESOURCE_STATE_GENERIC_READ, NULL,
                    &IID_ID3D12Resource, (void**)&r->up))) {
                void* mp = NULL; D3D12_RANGE nr = {0,0};
                if (SUCCEEDED(r->up->lpVtbl->Map(r->up, 0, &nr, &mp)) && mp) {
                    const u8* sp = vm_base + src;
                    for (u32 y = 0; y < ph; y++) {
                        const u8* srow = sp + (u64)(pw == w ? y : (u32)((u64)y * h / ph)) * w * bpp;
                        u8* drow = (u8*)mp + (u64)y * pitch;
                        for (u32 x = 0; x < pw; x++) {
                            const u8* sx = srow + (u64)(pw == w ? x : (u32)((u64)x * w / pw)) * bpp;
                            u8* dx = drow + (u64)x * bpp;
                            if (want_fmt == DXGI_FORMAT_R8G8B8A8_UNORM) {
                                /* guest A8R8G8B8 (bytes A,R,G,B) -> R,G,B,A */
                                dx[0] = sx[1]; dx[1] = sx[2]; dx[2] = sx[3]; dx[3] = sx[0];
                            } else if (want_fmt == DXGI_FORMAT_R16G16B16A16_FLOAT) {
                                for (u32 c = 0; c < 4; c++) { dx[c*2+0] = sx[c*2+1]; dx[c*2+1] = sx[c*2+0]; }  /* u16 halves, BE */
                            } else {                                 /* u32 floats, BE */
                                for (u32 c = 0; c < bpp / 4; c++) {
                                    dx[c*4+0] = sx[c*4+3]; dx[c*4+1] = sx[c*4+2];
                                    dx[c*4+2] = sx[c*4+1]; dx[c*4+3] = sx[c*4+0];
                                }
                            }
                        }
                    }
                    r->up->lpVtbl->Unmap(r->up, 0, NULL);
                    D3D12_TEXTURE_COPY_LOCATION cdst = {0}, csrc = {0};
                    cdst.pResource = r->res;
                    cdst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                    csrc.pResource = r->up;
                    csrc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
                    csrc.PlacedFootprint.Footprint.Format   = want_fmt;
                    csrc.PlacedFootprint.Footprint.Width    = pw;
                    csrc.PlacedFootprint.Footprint.Height   = ph;
                    csrc.PlacedFootprint.Footprint.Depth    = 1;
                    csrc.PlacedFootprint.Footprint.RowPitch = pitch;
                    s_d3d.cmd_list->lpVtbl->CopyTextureRegion(s_d3d.cmd_list, &cdst, 0, 0, 0, &csrc, NULL);
                }
            }
        }
        {
            D3D12_RESOURCE_BARRIER b = {0};
            b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            b.Transition.pResource   = r->res;
            b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
            b.Transition.StateAfter  = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
            b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            s_d3d.cmd_list->lpVtbl->ResourceBarrier(s_d3d.cmd_list, 1, &b);
            r->st = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        }
    }

    D3D12_CPU_DESCRIPTOR_HANDLE rh;
    s_d3d.rt_rtv_heap->lpVtbl->GetCPUDescriptorHandleForHeapStart(s_d3d.rt_rtv_heap, &rh);
    rh.ptr += (u64)slot * s_d3d.device->lpVtbl->GetDescriptorHandleIncrementSize(
        s_d3d.device, D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    s_d3d.device->lpVtbl->CreateRenderTargetView(s_d3d.device, r->res, NULL, rh);

    D3D12_SHADER_RESOURCE_VIEW_DESC sv = {0};
    sv.Format = td.Format;
    sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    sv.Texture2D.MipLevels = 1;
    D3D12_CPU_DESCRIPTOR_HANDLE sh;
    s_d3d.srv_heap->lpVtbl->GetCPUDescriptorHandleForHeapStart(s_d3d.srv_heap, &sh);
    sh.ptr += (u64)(RT_SRV_BASE + slot) * s_d3d.srv_inc;
    s_d3d.device->lpVtbl->CreateShaderResourceView(s_d3d.device, r->res, &sv, sh);

    static int _log = 0;
    if (_log++ < 64)
        printf("[D3D12] offscreen RT %d: off=0x%X %ux%u (render-to-texture)\n",
               slot, off, w, h);
    return slot;
}

/* Render-scale switch (rsx_d3d12_display.inc dm_rs_switch): rebuild every live offscreen RT at
 * the new size in one go, GPU idle, before the frame records anything.
 * The pictures they hold are carried over, resized (nearest texel). They used to start cleared:
 * Battle of Z draws each fighter's costume and face textures ONCE into render targets when the
 * fighters load and only samples them afterwards, so after switching the render resolution every
 * loaded fighter came out with a black body/face, and parts drawn with an alpha test (Goku's head
 * and hair) vanished (a player's screenshots, 1.5x -> 1x). RS_KEEP_RT=0 = old (cleared). */
static u32 rs_dxgi_bpp(u32 f)
{
    return f == DXGI_FORMAT_R16G16B16A16_FLOAT ? 8u : f == DXGI_FORMAT_R32G32B32A32_FLOAT ? 16u :
           f == DXGI_FORMAT_R32G32_FLOAT ? 8u : 4u;
}
static void rs_run_list(ID3D12GraphicsCommandList* cl)
{
    cl->lpVtbl->Close(cl);
    ID3D12CommandList* l[] = { (ID3D12CommandList*)cl };
    s_d3d.cmd_queue->lpVtbl->ExecuteCommandLists(s_d3d.cmd_queue, 1, l);
    wait_for_gpu();
}
static void off_rt_rescale_all(void)
{
    ID3D12Device* dev = s_d3d.device;
    const u32 rtv_inc = dev->lpVtbl->GetDescriptorHandleIncrementSize(dev, D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    int n = 0, kept = 0;
    static int keep = -1; if (keep < 0) { const char* e = getenv("RS_KEEP_RT"); keep = !(e && *e == '0'); }
    /* step 1: read every RT that changes size back to the CPU (one command list, one wait) */
    ID3D12Resource* rb[MAX_OFF_RTS] = {0}; u32 rbp[MAX_OFF_RTS] = {0}, opw[MAX_OFF_RTS] = {0}, oph[MAX_OFF_RTS] = {0};
    ID3D12CommandAllocator* ca = NULL; ID3D12GraphicsCommandList* cl = NULL;
    if (keep && SUCCEEDED(dev->lpVtbl->CreateCommandAllocator(dev, D3D12_COMMAND_LIST_TYPE_DIRECT, &IID_ID3D12CommandAllocator, (void**)&ca)) &&
        SUCCEEDED(dev->lpVtbl->CreateCommandList(dev, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, ca, NULL, &IID_ID3D12GraphicsCommandList, (void**)&cl))) {
        int any = 0;
        for (int i = 0; i < MAX_OFF_RTS; i++) {
            OffRT* r = &s_d3d.off_rt[i];
            if (!r->res || (r->pw == SC(r->w) && r->ph == SC(r->h))) continue;
            const u32 bpp = rs_dxgi_bpp(r->dxgi), pitch = (r->pw * bpp + 255u) & ~255u;
            D3D12_HEAP_PROPERTIES hp = {0}; hp.Type = D3D12_HEAP_TYPE_READBACK;
            D3D12_RESOURCE_DESC bd = {0};
            bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; bd.Width = (u64)pitch * r->ph; bd.Height = 1;
            bd.DepthOrArraySize = 1; bd.MipLevels = 1; bd.SampleDesc.Count = 1; bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            if (FAILED(dev->lpVtbl->CreateCommittedResource(dev, &hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST,
                    NULL, &IID_ID3D12Resource, (void**)&rb[i]))) { rb[i] = NULL; continue; }
            D3D12_RESOURCE_BARRIER b = {0};
            b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION; b.Transition.pResource = r->res;
            b.Transition.StateBefore = r->st; b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
            b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            if (r->st != D3D12_RESOURCE_STATE_COPY_SOURCE) cl->lpVtbl->ResourceBarrier(cl, 1, &b);
            r->st = D3D12_RESOURCE_STATE_COPY_SOURCE;
            D3D12_TEXTURE_COPY_LOCATION dl = {0}, sl = {0};
            dl.pResource = rb[i]; dl.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            dl.PlacedFootprint.Footprint.Format = (DXGI_FORMAT)r->dxgi; dl.PlacedFootprint.Footprint.Width = r->pw;
            dl.PlacedFootprint.Footprint.Height = r->ph; dl.PlacedFootprint.Footprint.Depth = 1; dl.PlacedFootprint.Footprint.RowPitch = pitch;
            sl.pResource = r->res; sl.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            cl->lpVtbl->CopyTextureRegion(cl, &dl, 0, 0, 0, &sl, NULL);
            rbp[i] = pitch; opw[i] = r->pw; oph[i] = r->ph; any = 1;
        }
        if (any) rs_run_list(cl); else cl->lpVtbl->Close(cl);
    }
    for (int i = 0; i < MAX_OFF_RTS; i++) {
        OffRT* r = &s_d3d.off_rt[i];
        if (!r->res) continue;
        if (r->pw == SC(r->w) && r->ph == SC(r->h)) continue;
        r->res->lpVtbl->Release(r->res); r->res = NULL;
        if (r->up) { r->up->lpVtbl->Release(r->up); r->up = NULL; }
        D3D12_HEAP_PROPERTIES hp = {0}; hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC td = {0};
        td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        td.Width = SC(r->w); td.Height = SC(r->h); td.DepthOrArraySize = 1; td.MipLevels = 1;
        td.Format = (DXGI_FORMAT)r->dxgi; td.SampleDesc.Count = 1;
        td.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN; td.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
        D3D12_CLEAR_VALUE cv = {0}; cv.Format = td.Format;
        if (FAILED(dev->lpVtbl->CreateCommittedResource(dev, &hp, D3D12_HEAP_FLAG_NONE, &td,
                D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, &cv, &IID_ID3D12Resource, (void**)&r->res))) {
            r->res = NULL; r->off = 0; continue;   /* slot freed; off_rt_get makes it again */
        }
        r->pw = (u32)td.Width; r->ph = td.Height;
        r->st = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        r->gcs_frame = 0;
        D3D12_CPU_DESCRIPTOR_HANDLE rh;
        s_d3d.rt_rtv_heap->lpVtbl->GetCPUDescriptorHandleForHeapStart(s_d3d.rt_rtv_heap, &rh);
        rh.ptr += (u64)i * rtv_inc;
        dev->lpVtbl->CreateRenderTargetView(dev, r->res, NULL, rh);
        D3D12_SHADER_RESOURCE_VIEW_DESC sv = {0};
        sv.Format = td.Format; sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING; sv.Texture2D.MipLevels = 1;
        D3D12_CPU_DESCRIPTOR_HANDLE sh;
        s_d3d.srv_heap->lpVtbl->GetCPUDescriptorHandleForHeapStart(s_d3d.srv_heap, &sh);
        sh.ptr += (u64)(RT_SRV_BASE + i) * s_d3d.srv_inc;
        dev->lpVtbl->CreateShaderResourceView(dev, r->res, &sv, sh);
        n++;
        /* step 2: the old picture, resized on the CPU, into the new RT */
        if (rb[i] && cl && SUCCEEDED(ca->lpVtbl->Reset(ca)) && SUCCEEDED(cl->lpVtbl->Reset(cl, ca, NULL))) {
            const u32 bpp = rs_dxgi_bpp(r->dxgi), npw = r->pw, nph = r->ph, np = (npw * bpp + 255u) & ~255u;
            ID3D12Resource* up = NULL;
            D3D12_HEAP_PROPERTIES hu = {0}; hu.Type = D3D12_HEAP_TYPE_UPLOAD;
            D3D12_RESOURCE_DESC bd = {0};
            bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; bd.Width = (u64)np * nph; bd.Height = 1;
            bd.DepthOrArraySize = 1; bd.MipLevels = 1; bd.SampleDesc.Count = 1; bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            void* src = NULL; void* dst = NULL; D3D12_RANGE rr = {0, (SIZE_T)rbp[i] * oph[i]}, nr = {0, 0};
            if (SUCCEEDED(dev->lpVtbl->CreateCommittedResource(dev, &hu, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ,
                    NULL, &IID_ID3D12Resource, (void**)&up)) &&
                SUCCEEDED(rb[i]->lpVtbl->Map(rb[i], 0, &rr, &src)) && src) {
                if (SUCCEEDED(up->lpVtbl->Map(up, 0, &nr, &dst)) && dst) {
                    for (u32 y = 0; y < nph; y++) {
                        const u8* srow = (const u8*)src + (u64)((u64)y * oph[i] / nph) * rbp[i];
                        u8* drow = (u8*)dst + (u64)y * np;
                        for (u32 x = 0; x < npw; x++)
                            memcpy(drow + (u64)x * bpp, srow + (u64)((u64)x * opw[i] / npw) * bpp, bpp);
                    }
                    up->lpVtbl->Unmap(up, 0, NULL);
                    D3D12_RESOURCE_BARRIER b = {0};
                    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION; b.Transition.pResource = r->res;
                    b.Transition.StateBefore = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE; b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
                    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                    cl->lpVtbl->ResourceBarrier(cl, 1, &b);
                    D3D12_TEXTURE_COPY_LOCATION dl = {0}, sl = {0};
                    dl.pResource = r->res; dl.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                    sl.pResource = up; sl.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
                    sl.PlacedFootprint.Footprint.Format = (DXGI_FORMAT)r->dxgi; sl.PlacedFootprint.Footprint.Width = npw;
                    sl.PlacedFootprint.Footprint.Height = nph; sl.PlacedFootprint.Footprint.Depth = 1; sl.PlacedFootprint.Footprint.RowPitch = np;
                    cl->lpVtbl->CopyTextureRegion(cl, &dl, 0, 0, 0, &sl, NULL);
                    b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST; b.Transition.StateAfter = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
                    cl->lpVtbl->ResourceBarrier(cl, 1, &b);
                    rs_run_list(cl);
                    kept++;
                } else cl->lpVtbl->Close(cl);
                D3D12_RANGE wr = {0, 0}; rb[i]->lpVtbl->Unmap(rb[i], 0, &wr);
            } else cl->lpVtbl->Close(cl);
            if (up) up->lpVtbl->Release(up);
        }
    }
    for (int i = 0; i < MAX_OFF_RTS; i++) if (rb[i]) rb[i]->lpVtbl->Release(rb[i]);
    if (cl) cl->lpVtbl->Release(cl);
    if (ca) ca->lpVtbl->Release(ca);
    printf("[DISPLAY] %d offscreen render targets rebuilt at the new render resolution, %d pictures carried over%c", n, kept, 10);
}

static D3D12_CPU_DESCRIPTOR_HANDLE off_rt_rtv(int slot)
{
    D3D12_CPU_DESCRIPTOR_HANDLE rh;
    s_d3d.rt_rtv_heap->lpVtbl->GetCPUDescriptorHandleForHeapStart(s_d3d.rt_rtv_heap, &rh);
    rh.ptr += (u64)slot * s_d3d.device->lpVtbl->GetDescriptorHandleIncrementSize(
        s_d3d.device, D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    return rh;
}

/* Write a texture SRV (or a null SRV when res == NULL) at an absolute SRV
 * heap slot. Used to fill per-draw t0-t3 descriptor windows. */
static void srv_write_ex(u32 heap_slot, ID3D12Resource* res, DXGI_FORMAT fmt,
                         UINT mapping, int cube)
{
    D3D12_SHADER_RESOURCE_VIEW_DESC sv = {0};
    sv.Format = fmt;
    sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    sv.Shader4ComponentMapping = mapping;
    /* Every level the resource has (-1). This view used to expose level 0
     * only, so the mip chains vp_upload_tex_slot uploads were never sampled:
     * distant and grazing-angle ground read full-size texels and shimmered as
     * "static" (user's stage reports; MIP_TINT / LOD bias had no effect).
     * A null descriptor keeps 1. SRV_ONE_MIP=1 = old. */
    static int one = -1; if (one < 0) one = getenv("SRV_ONE_MIP") ? 1 : 0;
    const UINT nmip = (res && !one) ? (UINT)-1 : 1u;
    sv.Texture2D.MipLevels = nmip;
    if (cube) {   /* must match the TextureCube declaration in the HLSL */
        sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBE;
        sv.TextureCube.MipLevels = nmip;
        sv.TextureCube.MostDetailedMip = 0;
        sv.TextureCube.ResourceMinLODClamp = 0.0f;
    }
    D3D12_CPU_DESCRIPTOR_HANDLE h;
    s_d3d.srv_heap->lpVtbl->GetCPUDescriptorHandleForHeapStart(s_d3d.srv_heap, &h);
    h.ptr += (u64)heap_slot * s_d3d.srv_inc;
    s_d3d.device->lpVtbl->CreateShaderResourceView(s_d3d.device, res, &sv, h);
}

static void srv_write(u32 heap_slot, ID3D12Resource* res, DXGI_FORMAT fmt, UINT mapping)
{
    srv_write_ex(heap_slot, res, fmt, mapping, 0);
}

static void off_rt_transition(int slot, D3D12_RESOURCE_STATES to)
{
    OffRT* r = &s_d3d.off_rt[slot];
    if (r->st == to) return;
    D3D12_RESOURCE_BARRIER b = {0};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource   = r->res;
    b.Transition.StateBefore = r->st;
    b.Transition.StateAfter  = to;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    s_d3d.cmd_list->lpVtbl->ResourceBarrier(s_d3d.cmd_list, 1, &b);
    r->st = to;
}

/* Set by the present entry point: 1 = this batch ends with a swapchain
 * Present, 0 = execute the recorded draws only. An OFFSCREEN-only batch (a
 * render-to-texture pass) must still run -- it is what fills the texture a
 * later batch samples -- but presenting it would show a half-built frame. */
static int s_present_this_frame = 1;

/* Resolve a DRAW_*_TEX value: a hex raw offset, or the literal "duck" for the
 * content-identified duck texture. */
static u32 draw_filter_tex(const char* e)
{
    if (!e) return 0;
    if (e[0] == 'd' && e[1] == 'u') return s_duck_raw;
    return (u32)strtoul(e, NULL, 16);
}

/* Copy the current backbuffer into s_screen_copy. Called mid-frame the moment
 * the reduced-viewport passes finish -- this title renders its reflection into
 * the TOP-LEFT REGION of the render target and the main scene then overwrites
 * it, so a snapshot taken at end of frame contains the scene, not the
 * reflection. Also called at end of frame as a fallback for frames with no
 * reduced-viewport pass. */
static void screen_copy_capture(u32 fi)
{
    static int en = -1;
    if (en < 0) { const char* e = getenv("SCREEN_AS_TEX"); en = e ? atoi(e) : 1; }
    if (!en || !s_d3d.device) return;
            if (!s_screen_copy) {
                D3D12_HEAP_PROPERTIES hp = {0}; hp.Type = D3D12_HEAP_TYPE_DEFAULT;
                D3D12_RESOURCE_DESC td = {0};
                td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
                td.Width = S_PW; td.Height = S_PH;
                td.DepthOrArraySize = 1; td.MipLevels = 1;
                td.Format = DXGI_FORMAT_R8G8B8A8_UNORM; td.SampleDesc.Count = 1;
                td.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
                if (FAILED(s_d3d.device->lpVtbl->CreateCommittedResource(
                        s_d3d.device, &hp, D3D12_HEAP_FLAG_NONE, &td,
                        D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, NULL,
                        &IID_ID3D12Resource, (void**)&s_screen_copy)))
                    s_screen_copy = NULL;
            }
            if (s_screen_copy) {
                D3D12_RESOURCE_BARRIER bb[2] = {0};
                bb[0].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                bb[0].Transition.pResource   = s_d3d.render_targets[fi];
                bb[0].Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
                bb[0].Transition.StateAfter  = D3D12_RESOURCE_STATE_COPY_SOURCE;
                bb[0].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                bb[1] = bb[0];
                bb[1].Transition.pResource   = s_screen_copy;
                bb[1].Transition.StateBefore = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
                bb[1].Transition.StateAfter  = D3D12_RESOURCE_STATE_COPY_DEST;
                s_d3d.cmd_list->lpVtbl->ResourceBarrier(s_d3d.cmd_list, 2, bb);

                s_d3d.cmd_list->lpVtbl->CopyResource(s_d3d.cmd_list,
                    s_screen_copy, s_d3d.render_targets[fi]);

                bb[0].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
                bb[0].Transition.StateAfter  = D3D12_RESOURCE_STATE_RENDER_TARGET;
                bb[1].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
                bb[1].Transition.StateAfter  = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
                s_d3d.cmd_list->lpVtbl->ResourceBarrier(s_d3d.cmd_list, 2, bb);

                /* SCREENCOPY_DUMP=1: stage the captured image into the readback
                 * buffer so it can be written out and LOOKED AT. Claiming a
                 * capture happened is not the same as showing what is in it. */
                { static int sd = -1;
                  if (sd < 0) { const char* e = getenv("SCREENCOPY_DUMP"); sd = e ? atoi(e) : 0; }
                  if (sd && s_d3d.readback_buf) {
                      D3D12_RESOURCE_BARRIER t = {0};
                      t.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                      t.Transition.pResource   = s_screen_copy;
                      t.Transition.StateBefore = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
                      t.Transition.StateAfter  = D3D12_RESOURCE_STATE_COPY_SOURCE;
                      t.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                      s_d3d.cmd_list->lpVtbl->ResourceBarrier(s_d3d.cmd_list, 1, &t);

                      D3D12_TEXTURE_COPY_LOCATION cd = {0}, cs = {0};
                      cd.pResource = s_d3d.readback_buf;
                      cd.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
                      cd.PlacedFootprint.Footprint.Format   = DXGI_FORMAT_R8G8B8A8_UNORM;
                      cd.PlacedFootprint.Footprint.Width    = S_PW;
                      cd.PlacedFootprint.Footprint.Height   = S_PH;
                      cd.PlacedFootprint.Footprint.Depth    = 1;
                      cd.PlacedFootprint.Footprint.RowPitch = s_d3d.readback_pitch;
                      cs.pResource = s_screen_copy;
                      cs.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                      s_d3d.cmd_list->lpVtbl->CopyTextureRegion(s_d3d.cmd_list, &cd, 0, 0, 0, &cs, NULL);

                      t.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
                      t.Transition.StateAfter  = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
                      s_d3d.cmd_list->lpVtbl->ResourceBarrier(s_d3d.cmd_list, 1, &t);
                      s_sc_dump_pending = 1;
                  } }
            }

}

/* rsx_topology -> D3D_PRIMITIVE_TOPOLOGY. Spelled out rather than relying on
 * the two enums happening to agree: the draw record carries the neutral value
 * so a second backend can read it, and this is the one place it becomes a D3D
 * one. */
static D3D12_PRIMITIVE_TOPOLOGY topo_to_d3d(u32 t)
{
    switch (t) {
    case RSX_TOPOLOGY_POINTS:         return D3D_PRIMITIVE_TOPOLOGY_POINTLIST;
    case RSX_TOPOLOGY_LINES:          return D3D_PRIMITIVE_TOPOLOGY_LINELIST;
    case RSX_TOPOLOGY_LINE_STRIP:     return D3D_PRIMITIVE_TOPOLOGY_LINESTRIP;
    case RSX_TOPOLOGY_TRIANGLE_STRIP: return D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP;
    case RSX_TOPOLOGY_TRIANGLES:      return D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
    default:                          return D3D_PRIMITIVE_TOPOLOGY_UNDEFINED;
    }
}

/* GCM_GUEST_FB=<off>,<w>,<h>,<pitch> -- present the guest display buffer.
 *
 * A title that composites its final image with the RSX 2D engine assembles it
 * in GUEST memory: nv3089_blit is a CPU copy and never touches D3D12, and the
 * draw pass below only runs when a recorded draw targets the display surface,
 * which for such a title never happens. The frame is finished, in the wrong
 * memory, and the swapchain shows only the clear. Copy it across.
 *
 * Off unless the offset and geometry are given, so nothing else changes. */
/* GPU-side composite of an offscreen RT onto the backbuffer.
 *
 * A title that finishes its frame with the RSX 2D engine blits a rendered
 * surface into the display buffer. That surface lives in guest RAM, which the
 * D3D12 path never writes -- the scene is on the GPU -- so the CPU copy in
 * nv3089_blit faithfully moves zeros. The backend already holds the same
 * surface as a texture, so do the composite here instead. Triggered from
 * cellGcmSys under GCM_COMPOSITE_RT. */
static u32 s_composite_src = 0;
static int s_last_drawn_slot = -1;
static u32 s_last_drawn_off  = 0;

void rsx_d3d12_composite_from_offscreen(u32 raw_off) { s_composite_src = raw_off; }

/* NV3089 blit out of a surface that exists only on the GPU. nv3089_blit copies
 * guest memory, which the D3D12 path never writes, so BoZ's MSAA resolve (six
 * 0.5x blits from the 2560x1440 AA surface 0x1BA0000 into the 1280x720 scene
 * target 0x17F0000) moved zeros and the menu globe / battle scene vanished.
 * Map both rects into RT pixels and record an ordered GPU copy instead. The AA
 * surface is rendered here without MSAA at its clip size, so the 0.5x resolve
 * becomes a 1:1 copy. Returns 1 if recorded. */
int rsx_d3d12_record_rt_blit(u32 src_off, u32 src_pitch, u32 in_w, u32 in_h,
                             u32 dst_base, u32 dst_pitch,
                             u32 out_x, u32 out_y, u32 out_w, u32 out_h)
{
    if (!src_pitch || !dst_pitch || !DRAW_ROOM()) return 0;
    /* Source RT: the one whose start is nearest at or below src_off. */
    int s = -1; u32 best = 0xFFFFFFFFu;
    for (int i = 0; i < MAX_OFF_RTS; i++) {
        const OffRT* r = &s_d3d.off_rt[i];
        if (!r->res || r->off > src_off) continue;
        u32 d = src_off - r->off;
        if (d < best && d < src_pitch * 2048u) { best = d; s = i; }
    }
    int t = off_rt_find(dst_base);
    if (s < 0 || t < 0 || s == t) return 0;
    const OffRT* rs = &s_d3d.off_rt[s];
    const OffRT* rt = &s_d3d.off_rt[t];
    if (rs->dxgi != rt->dxgi) return 0;
    /* Physical surface width from the pitch (4-byte texels); our RT may be
     * smaller (an AA surface drawn at its clip size). */
    u32 sphys = src_pitch / 4u, dphys = dst_pitch / 4u;
    if (!sphys || !dphys) return 0;
    u32 sx = ((best % src_pitch) / 4u) * rs->w / sphys;
    u32 sy = (best / src_pitch) * rs->w / sphys;            /* same scale both axes */
    u32 sw = in_w * rs->w / sphys, sh = in_h * rs->w / sphys;
    u32 dx = out_x * rt->w / dphys, dy = out_y * rt->w / dphys;
    u32 dw = out_w * rt->w / dphys, dh = out_h * rt->w / dphys;
    if (sw != dw || sh != dh) {            /* would need a scaling draw */
        static int n = 0;
        if (n++ < 4) fprintf(stderr, "[RTBLIT] skip scaled %ux%u -> %ux%u (0x%X -> 0x%X)%c",
                             sw, sh, dw, dh, rs->off, rt->off, 10);
        return 0;
    }
    if (sx + sw > rs->w) sw = rs->w > sx ? rs->w - sx : 0;
    if (sy + sh > rs->h) sh = rs->h > sy ? rs->h - sy : 0;
    if (dx + sw > rt->w) sw = rt->w > dx ? rt->w - dx : 0;
    if (dy + sh > rt->h) sh = rt->h > dy ? rt->h - dy : 0;
    if (!sw || !sh || !DRAW_ROOM()) return 0;
    D3D12DrawRecord* dr = &s_d3d.draws[s_d3d.draw_count++];
    memset(dr, 0, sizeof(*dr));
    dr->is_vp = 1; dr->is_copy = 1; dr->tex_slot = -1;
    dr->cp_src_off = rs->off; dr->cp_dst_off = rt->off;
    dr->cp_sx = sx; dr->cp_sy = sy; dr->cp_dx = dx; dr->cp_dy = dy;
    dr->cp_w = sw; dr->cp_h = sh;
    dr->rt_off = rt->off;            /* never mistaken for a display draw */
    for (int u = 0; u < D3D_TEX_UNITS; u++) { dr->tex_rt[u] = -1; dr->tex_zeta[u] = 0; }
    s_d3d.merge_prev_draw = 0;       /* the next indexed batch must not merge into this */
    { static int n = 0;
      if (n++ < 8) fprintf(stderr, "[RTBLIT] 0x%X (%u,%u) -> 0x%X (%u,%u) %ux%u%c",
                           rs->off, sx, sy, rt->off, dx, dy, sw, sh, 10); }
    return 1;
}

static void composite_present(u32 fi)
{
    u32 want = s_composite_src;
    s_composite_src = 0;
    if (!want) return;
    /* want == 2 means "whatever this frame's draws targeted" -- the one thing
     * guaranteed to hold geometry, and immune to the offset collision above. */
    int i;
    if (want == 2u) { i = s_last_drawn_slot; want = s_last_drawn_off; }
    else            { i = off_rt_find(want); }
    if (i < 0 || !s_d3d.off_rt[i].res) return;
    OffRT* r = &s_d3d.off_rt[i];
    /* Same-format copy only; a half-float source would need a converting draw. */
    if (r->dxgi != DXGI_FORMAT_R8G8B8A8_UNORM) {
        static int w1 = 0;
        if (w1++ < 2)
            fprintf(stderr, "[COMPOSITE] RT 0x%08X is dxgi=%u, not R8G8B8A8 -- needs a draw%c",
                    want, r->dxgi, 10);
        return;
    }
    u32 cw = r->pw < S_PW ? r->pw : S_PW;    /* GPU pixels (render scale) */
    u32 ch = r->ph < S_PH ? r->ph : S_PH;
    if (!cw || !ch) return;
    { static int n = 0;
      if (n++ < 3) fprintf(stderr, "[COMPOSITE] RT 0x%08X %ux%u -> backbuffer%c",
                           want, cw, ch, 10); }

    D3D12_RESOURCE_BARRIER b[2] = {0};
    b[0].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b[0].Transition.pResource   = r->res;
    b[0].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b[0].Transition.StateBefore = r->st;
    b[0].Transition.StateAfter  = D3D12_RESOURCE_STATE_COPY_SOURCE;
    b[1] = b[0];
    b[1].Transition.pResource   = s_d3d.render_targets[fi];
    b[1].Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
    b[1].Transition.StateAfter  = D3D12_RESOURCE_STATE_COPY_DEST;
    s_d3d.cmd_list->lpVtbl->ResourceBarrier(s_d3d.cmd_list, 2, b);

    D3D12_TEXTURE_COPY_LOCATION dl = {0}, sl = {0};
    dl.pResource = s_d3d.render_targets[fi];
    dl.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; dl.SubresourceIndex = 0;
    sl.pResource = r->res;
    sl.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; sl.SubresourceIndex = 0;
    D3D12_BOX box = {0};
    box.left = 0; box.top = 0; box.front = 0;
    box.right = cw; box.bottom = ch; box.back = 1;
    s_d3d.cmd_list->lpVtbl->CopyTextureRegion(s_d3d.cmd_list, &dl, 0, 0, 0, &sl, &box);

    b[0].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
    b[0].Transition.StateAfter  = r->st;
    b[1].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
    b[1].Transition.StateAfter  = D3D12_RESOURCE_STATE_RENDER_TARGET;
    s_d3d.cmd_list->lpVtbl->ResourceBarrier(s_d3d.cmd_list, 2, b);
}


static void guest_fb_present(u32 fi)
{
    static int inited = 0;
    static u32 off, gw, gh, gpitch, up_pitch;
    static ID3D12Resource* up = NULL;
    if (!inited) {
        inited = 1;
        const char* e = getenv("GCM_GUEST_FB");
        unsigned a = 0, b = 0, c = 0, d = 0;
        if (!e || sscanf(e, "%i,%u,%u,%u", &a, &b, &c, &d) != 4 || !b || !c) return;
        if (s_rs100 != 100) { printf("[D3D12] GCM_GUEST_FB ignored: render scale is not 1x%c", 10); return; }
        off = a; gw = b; gh = c; gpitch = d;
        up_pitch = (gw * 4u + 255u) & ~255u;      /* D3D12 wants 256-byte rows */
        D3D12_HEAP_PROPERTIES hp = {0}; hp.Type = D3D12_HEAP_TYPE_UPLOAD;
        D3D12_RESOURCE_DESC bd = {0};
        bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        bd.Width  = (u64)up_pitch * gh; bd.Height = 1;
        bd.DepthOrArraySize = 1; bd.MipLevels = 1;
        bd.Format = DXGI_FORMAT_UNKNOWN; bd.SampleDesc.Count = 1;
        bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (FAILED(s_d3d.device->lpVtbl->CreateCommittedResource(
                s_d3d.device, &hp, D3D12_HEAP_FLAG_NONE, &bd,
                D3D12_RESOURCE_STATE_GENERIC_READ, NULL,
                &IID_ID3D12Resource, (void**)&up)))
            up = NULL;
        fprintf(stderr, "[GUESTFB] presenting guest 0x%08X %ux%u pitch %u -> backbuffer%c",
                off, gw, gh, gpitch, 10);
    }
    if (!up) return;
    { extern u8* vm_base;
      if (!vm_base) return;
      /* RSX local memory is mapped at guest 0xC0000000. */
      const u8* srow = vm_base + 0xC0000000u + off;
      void* m = NULL; D3D12_RANGE nr = {0, 0};
      if (FAILED(up->lpVtbl->Map(up, 0, &nr, &m)) || !m) return;
      for (u32 y = 0; y < gh; y++) {
          const u8* s = srow + (size_t)y * gpitch;
          u8* dp = (u8*)m + (size_t)y * up_pitch;
          for (u32 x = 0; x < gw; x++) {   /* guest B,G,R,A -> backbuffer R,G,B,A */
              dp[x*4+0] = s[x*4+2]; dp[x*4+1] = s[x*4+1];
              dp[x*4+2] = s[x*4+0]; dp[x*4+3] = 0xFF;
          }
      }
      D3D12_RANGE wr = {0, (SIZE_T)up_pitch * gh};
      up->lpVtbl->Unmap(up, 0, &wr); }

    D3D12_RESOURCE_BARRIER gb = {0};
    gb.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    gb.Transition.pResource   = s_d3d.render_targets[fi];
    gb.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    gb.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
    gb.Transition.StateAfter  = D3D12_RESOURCE_STATE_COPY_DEST;
    s_d3d.cmd_list->lpVtbl->ResourceBarrier(s_d3d.cmd_list, 1, &gb);

    D3D12_TEXTURE_COPY_LOCATION dl = {0}, sl = {0};
    dl.pResource = s_d3d.render_targets[fi];
    dl.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; dl.SubresourceIndex = 0;
    sl.pResource = up; sl.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    sl.PlacedFootprint.Offset = 0;
    sl.PlacedFootprint.Footprint.Format   = DXGI_FORMAT_R8G8B8A8_UNORM;
    sl.PlacedFootprint.Footprint.Width    = gw;
    sl.PlacedFootprint.Footprint.Height   = gh;
    sl.PlacedFootprint.Footprint.Depth    = 1;
    sl.PlacedFootprint.Footprint.RowPitch = up_pitch;
    s_d3d.cmd_list->lpVtbl->CopyTextureRegion(s_d3d.cmd_list, &dl, 0, 0, 0, &sl, NULL);

    gb.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
    gb.Transition.StateAfter  = D3D12_RESOURCE_STATE_RENDER_TARGET;
    s_d3d.cmd_list->lpVtbl->ResourceBarrier(s_d3d.cmd_list, 1, &gb);
}


static int s_rf_path;   /* MERGE_DBG: 1 flip, 2 clear boundary, 3 ticker present */
/* BOZ_TIMES=1: once a second, one "[TIME]" line saying where the time goes (2026-11-13, for "tailor it to
 * modern GPUs": measure first). Game side: real frames/s, frames that came over 36 ms late (slow motion), the
 * game thread's CPU use and its ring-wrap wait (cellGcmSys.c). Display thread: its CPU use, the work per real
 * and per in-between frame, the full GPU drain at every frame start (wait_for_gpu), Present and the fence wait.
 * GPU: timestamp queries around each frame's command list. Plus the busiest other threads. Off = nothing runs. */
#include <tlhelp32.h>
static int times_on_b(void) { static int v = -1; if (v < 0) v = getenv("BOZ_TIMES") ? 1 : 0; return v; }
static ID3D12QueryHeap* s_tq_heap; static ID3D12Resource* s_tq_rb; static double s_tq_tick_ms; static int s_tq_ok = -1;
static int s_tq_pending[FRAME_COUNT], s_tq_replay[FRAME_COUNT];
static double s_tm_gpu_real, s_tm_gpu_ip; static u32 s_tm_gpu_nreal, s_tm_gpu_nip;
static double s_tm_drain_end, s_tm_drain, s_tm_work_real, s_tm_work_ip, s_tm_present, s_tm_fence, s_tm_real_last;
static u32 s_tm_nreal, s_tm_nip, s_tm_slow; static double s_tm_gap_max;
static void times_gpu_init(void)
{
    s_tq_ok = 0;
    D3D12_QUERY_HEAP_DESC qd = {0}; qd.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP; qd.Count = 2 * FRAME_COUNT;
    if (FAILED(s_d3d.device->lpVtbl->CreateQueryHeap(s_d3d.device, &qd, &IID_ID3D12QueryHeap, (void**)&s_tq_heap)) || !s_tq_heap) return;
    D3D12_HEAP_PROPERTIES hp = {0}; hp.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC rd = {0};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; rd.Width = 16u * FRAME_COUNT; rd.Height = 1; rd.DepthOrArraySize = 1;
    rd.MipLevels = 1; rd.SampleDesc.Count = 1; rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    if (FAILED(s_d3d.device->lpVtbl->CreateCommittedResource(s_d3d.device, &hp, D3D12_HEAP_FLAG_NONE, &rd,
            D3D12_RESOURCE_STATE_COPY_DEST, NULL, &IID_ID3D12Resource, (void**)&s_tq_rb)) || !s_tq_rb) return;
    UINT64 f = 0;
    if (FAILED(s_d3d.cmd_queue->lpVtbl->GetTimestampFrequency(s_d3d.cmd_queue, &f)) || !f) return;
    s_tq_tick_ms = 1000.0 / (double)f;
    s_tq_ok = 1;
}
/* Right after the frame's command list is reset: collect this slot's last result (its GPU work is done, the
 * frame started with a full drain), then stamp the start. */
static void times_gpu_begin(u32 fi)
{
    if (s_tq_ok < 0) times_gpu_init();
    if (!s_tq_ok || fi >= FRAME_COUNT) return;
    if (s_tq_pending[fi]) {
        D3D12_RANGE r = { (SIZE_T)fi * 16u, (SIZE_T)fi * 16u + 16u }; void* m = NULL;
        if (SUCCEEDED(s_tq_rb->lpVtbl->Map(s_tq_rb, 0, &r, &m)) && m) {
            const u64* q = (const u64*)((u8*)m + fi * 16u);
            if (q[1] > q[0]) { const double ms = (double)(q[1] - q[0]) * s_tq_tick_ms;
                               if (s_tq_replay[fi]) { s_tm_gpu_ip += ms; s_tm_gpu_nip++; } else { s_tm_gpu_real += ms; s_tm_gpu_nreal++; } }
            D3D12_RANGE none = {0, 0}; s_tq_rb->lpVtbl->Unmap(s_tq_rb, 0, &none);
        }
        s_tq_pending[fi] = 0;
    }
    s_d3d.cmd_list->lpVtbl->EndQuery(s_d3d.cmd_list, s_tq_heap, D3D12_QUERY_TYPE_TIMESTAMP, fi * 2u);
}
static void times_gpu_end(u32 fi)
{
    if (s_tq_ok != 1 || fi >= FRAME_COUNT) return;
    s_d3d.cmd_list->lpVtbl->EndQuery(s_d3d.cmd_list, s_tq_heap, D3D12_QUERY_TYPE_TIMESTAMP, fi * 2u + 1u);
    s_d3d.cmd_list->lpVtbl->ResolveQueryData(s_d3d.cmd_list, s_tq_heap, D3D12_QUERY_TYPE_TIMESTAMP, fi * 2u, 2, s_tq_rb, (u64)fi * 16u);
    s_tq_pending[fi] = 1; s_tq_replay[fi] = s_ip_replay;
}
/* FLASHMON=1 (test only, 2026-11-14): a 32x18 colour summary of EVERY presented frame (real and in-between),
 * read back WITHOUT waiting for the GPU (a ring of readback buffers, collected once a fence of its own passed),
 * appended to <DM_TEST_DIR>/flashmon.bin: u32 frame, u8 replay, u8 x3, then 18x32 RGB bytes. Frames whose
 * ring slot is still busy are skipped (counted). Finds one-frame flashes / black frames (flashmon.py) without
 * changing the timing it is testing, as a full readback with a wait would. */
#define FM_N 6
static ID3D12Resource* s_fm_rb[FM_N]; static u64 s_fm_seq_of[FM_N]; static u32 s_fm_frame_of[FM_N]; static u8 s_fm_rep_of[FM_N];
static int s_fm_pend[FM_N], s_fm_next; static u32 s_fm_w, s_fm_h, s_fm_pitch; static ID3D12Fence* s_fm_fence; static u64 s_fm_seq;
static FILE* s_fm_out; static u32 s_fm_count, s_fm_skipped;
static int fm_on(void) { static int v = -1; if (v < 0) v = (getenv("FLASHMON") && getenv("DM_TEST_DIR")) ? 1 : 0; return v; }
/* Frame start: mark everything submitted so far, then summarise every ring slot whose frame has finished. */
static void fm_poll(void)
{
    if (!s_fm_fence) {
        if (FAILED(s_d3d.device->lpVtbl->CreateFence(s_d3d.device, 0, D3D12_FENCE_FLAG_NONE, &IID_ID3D12Fence, (void**)&s_fm_fence))) return;
        char path[600]; snprintf(path, sizeof path, "%s/flashmon.bin", getenv("DM_TEST_DIR"));
        s_fm_out = fopen(path, "wb");
    }
    s_d3d.cmd_queue->lpVtbl->Signal(s_d3d.cmd_queue, s_fm_fence, ++s_fm_seq);
    const u64 done = s_fm_fence->lpVtbl->GetCompletedValue(s_fm_fence);
    for (int i = 0; i < FM_N; i++) {
        if (!s_fm_pend[i] || s_fm_seq_of[i] == 0 || s_fm_seq_of[i] > done) continue;
        void* m = NULL; D3D12_RANGE r = { 0, (SIZE_T)s_fm_pitch * s_fm_h };
        if (SUCCEEDED(s_fm_rb[i]->lpVtbl->Map(s_fm_rb[i], 0, &r, &m)) && m) {
            u8 rec[8 + 18 * 32 * 3]; memset(rec, 0, sizeof rec);
            memcpy(rec, &s_fm_frame_of[i], 4); rec[4] = s_fm_rep_of[i];
            for (u32 gy = 0; gy < 18; gy++) for (u32 gx = 0; gx < 32; gx++) {
                u32 acc[3] = {0, 0, 0}, n = 0;
                const u32 x0 = gx * s_fm_w / 32, x1 = (gx + 1) * s_fm_w / 32, y0 = gy * s_fm_h / 18, y1 = (gy + 1) * s_fm_h / 18;
                for (u32 y = y0; y < y1; y += 4) { const u8* row = (const u8*)m + (size_t)y * s_fm_pitch;
                    for (u32 x = x0; x < x1; x += 4) { acc[0] += row[x * 4]; acc[1] += row[x * 4 + 1]; acc[2] += row[x * 4 + 2]; n++; } }
                for (int c = 0; c < 3; c++) rec[8 + (gy * 32 + gx) * 3 + c] = (u8)(n ? acc[c] / n : 0);
            }
            D3D12_RANGE none = {0, 0}; s_fm_rb[i]->lpVtbl->Unmap(s_fm_rb[i], 0, &none);
            if (s_fm_out) fwrite(rec, 1, sizeof rec, s_fm_out);
            s_fm_count++;
            if ((s_fm_count % 600) == 0) { if (s_fm_out) fflush(s_fm_out);
                fprintf(stderr, "[FLASHMON] %u frames summarised, %u skipped (ring busy)%c", s_fm_count, s_fm_skipped, 10); }
        }
        s_fm_pend[i] = 0;
    }
}
/* Frame end (game image in RENDER_TARGET state): copy it into the next free ring slot. */
static void fm_capture(u32 fi, D3D12_RESOURCE_BARRIER* barrier)
{
    if (!s_fm_fence) return;
    if (s_fm_w != S_PW || s_fm_h != S_PH) {   /* (re)size the ring */
        for (int i = 0; i < FM_N; i++) if (s_fm_rb[i]) { if (s_fm_pend[i]) return; s_fm_rb[i]->lpVtbl->Release(s_fm_rb[i]); s_fm_rb[i] = NULL; }
        s_fm_w = S_PW; s_fm_h = S_PH; s_fm_pitch = (S_PW * 4 + 255) & ~255u;
        for (int i = 0; i < FM_N; i++) {
            D3D12_HEAP_PROPERTIES hp = {0}; hp.Type = D3D12_HEAP_TYPE_READBACK;
            D3D12_RESOURCE_DESC rd = {0}; rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; rd.Width = (u64)s_fm_pitch * s_fm_h;
            rd.Height = 1; rd.DepthOrArraySize = 1; rd.MipLevels = 1; rd.SampleDesc.Count = 1; rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            s_d3d.device->lpVtbl->CreateCommittedResource(s_d3d.device, &hp, D3D12_HEAP_FLAG_NONE, &rd,
                D3D12_RESOURCE_STATE_COPY_DEST, NULL, &IID_ID3D12Resource, (void**)&s_fm_rb[i]);
        }
    }
    const int i = s_fm_next;
    if (!s_fm_rb[i] || s_fm_pend[i]) { s_fm_skipped++; return; }
    s_fm_next = (s_fm_next + 1) % FM_N;
    barrier->Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
    barrier->Transition.StateAfter  = D3D12_RESOURCE_STATE_COPY_SOURCE;
    s_d3d.cmd_list->lpVtbl->ResourceBarrier(s_d3d.cmd_list, 1, barrier);
    D3D12_TEXTURE_COPY_LOCATION dst = {0}, src = {0};
    dst.pResource = s_fm_rb[i]; dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    dst.PlacedFootprint.Footprint.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    dst.PlacedFootprint.Footprint.Width = s_fm_w; dst.PlacedFootprint.Footprint.Height = s_fm_h;
    dst.PlacedFootprint.Footprint.Depth = 1; dst.PlacedFootprint.Footprint.RowPitch = s_fm_pitch;
    src.pResource = s_d3d.render_targets[fi]; src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    s_d3d.cmd_list->lpVtbl->CopyTextureRegion(s_d3d.cmd_list, &dst, 0, 0, 0, &src, NULL);
    barrier->Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
    barrier->Transition.StateAfter  = D3D12_RESOURCE_STATE_RENDER_TARGET;
    s_d3d.cmd_list->lpVtbl->ResourceBarrier(s_d3d.cmd_list, 1, barrier);
    s_fm_pend[i] = 1; s_fm_seq_of[i] = s_fm_seq + 1;   /* the next frame-start Signal follows this frame's work */
    s_fm_frame_of[i] = (u32)s_d3d.frame_count; s_fm_rep_of[i] = (u8)s_ip_replay;
}
/* VTX_GPU_MIRROR (2026-11-15, default on; =0 old). Measured in a story fight (World Tournament): one real frame
 * carries ~26 MB of raw guest vertex bytes for ~530,000 vertices plus ~4 MB of indices, all in upload heaps (system
 * memory). The vertex shader reads the raw bytes through a ByteAddressBuffer, and the input assembler ALSO fetched a
 * 256-byte slot per vertex from the (unwritten) converted-vertex buffer, because raw records keep their slot numbers
 * there: per pass, per presented frame, the GPU pulled all of that over PCIe -- an in-between frame cost it as much
 * as a real one (~11 ms at 1280x720).
 * Now: (1) each real frame's raw bytes and indices are copied ONCE into video memory and the frame and its
 * in-between frames read them there; (2) raw draws of up to VM_DUMMY_VERTS vertices bind a small buffer in video
 * memory in place of their unused slots (base vertex 0; SV_VertexID does not include the base). Converted
 * (non-raw) draws keep the upload buffer. It also takes in-flight in-between frames off the upload halves the
 * walker overwrites two frames later. */
#define VM_DUMMY_VERTS 65536u
static ID3D12Resource *s_vm_ib, *s_vm_raw, *s_vm_dummy;
static int s_vm_state = -1;            /* -1 not tried, 0 off / failed, 1 on */
static unsigned char s_vm_ok[2];       /* the frame of this parity is in the mirror */
static int vm_on(void) { static int v = -1; if (v < 0) { const char* e = getenv("VTX_GPU_MIRROR"); v = !(e && *e == '0'); } return v; }   /* default on since 2026-11-16 (RESUME 41) */
static ID3D12Resource* vm_buf(u64 bytes)
{
    D3D12_HEAP_PROPERTIES hp = {0}; hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC bd = {0};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; bd.Width = bytes; bd.Height = 1; bd.DepthOrArraySize = 1;
    bd.MipLevels = 1; bd.SampleDesc.Count = 1; bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ID3D12Resource* r = NULL;
    if (FAILED(s_d3d.device->lpVtbl->CreateCommittedResource(s_d3d.device, &hp, D3D12_HEAP_FLAG_NONE, &bd,
            D3D12_RESOURCE_STATE_COMMON, NULL, &IID_ID3D12Resource, (void**)&r))) return NULL;
    return r;
}
/* Real frame, before its first vertex-program draw: this frame's used ranges -> video memory. Buffers start every
 * command list in COMMON (they decay), are promoted to COPY_DEST by the copy and moved to their read state here. */
static void vm_copy_frame(void)
{
    const u32 par = (u32)s_d3d.vp_parity & 1u;
    s_vm_ok[par] = 0;
    if (s_vm_state < 0) {
        s_vm_state = 0;
        if (vm_on() && s_d3d.vp_vb && s_d3d.vp_ib && s_d3d.vp_raw) {
            s_vm_ib = vm_buf((u64)VP_IB_MAX * 4u * 2u); s_vm_raw = vm_buf((u64)VP_RAW_MAX * 2u);
            s_vm_dummy = vm_buf((u64)VM_DUMMY_VERTS * 256u);
            if (s_vm_ib && s_vm_raw && s_vm_dummy) s_vm_state = 1;
            fprintf(stderr, "[VMIRROR] vertex data mirrored in video memory: %s%c", s_vm_state ? "on" : "allocation failed, off", 10);
        }
    }
    if (s_vm_state != 1) return;
    const u64 ib = (u64)s_d3d.vp_ib_offset * 4u;
    u64 raw = ((u64)s_d3d.vp_raw_off + 64u + 3u) & ~3ull;
    if (raw > VP_RAW_MAX) raw = VP_RAW_MAX;
    { static u32 fr; static u64 sum_ib, sum_raw, v_raw, v_conv, v_big;   /* what a frame carries, every 900 real frames */
      fr++; sum_ib += ib; sum_raw += s_d3d.vp_raw_off;
      for (u32 d = 0; d < s_d3d.draw_count && d < MAX_DRAWS; d++) {
          const D3D12DrawRecord* dr = &s_d3d.draws[d];
          if (!dr->is_vp || dr->is_clear || dr->is_copy) continue;
          if (dr->raw) { v_raw += dr->vertex_count; if (dr->vertex_count > VM_DUMMY_VERTS) v_big += dr->vertex_count; }
          else v_conv += dr->vertex_count;
      }
      if ((fr % 900u) == 0) {
          fprintf(stderr, "[VMIRROR] per real frame: %.0f KB raw vertex bytes (%.0f vertices, %.0f of them in records too big for the dummy), "
                          "%.0f converted vertices (%.0f KB, upload heap), %.0f KB indices%c",
                  sum_raw / 900.0 / 1024.0, v_raw / 900.0, v_big / 900.0, v_conv / 900.0, v_conv * 256.0 / 900.0 / 1024.0, sum_ib / 900.0 / 1024.0, 10);
          sum_ib = sum_raw = v_raw = v_conv = v_big = 0;
      } }
    if (ib > (u64)VP_IB_MAX * 4u) return;
    ID3D12GraphicsCommandList* cl = s_d3d.cmd_list;
    D3D12_RESOURCE_BARRIER b[2]; UINT nb = 0;
    memset(b, 0, sizeof b);
    if (ib) { cl->lpVtbl->CopyBufferRegion(cl, s_vm_ib, (u64)par * VP_IB_MAX * 4u, s_d3d.vp_ib, (u64)par * VP_IB_MAX * 4u, ib);
              b[nb].Transition.pResource = s_vm_ib; b[nb].Transition.StateAfter = D3D12_RESOURCE_STATE_INDEX_BUFFER; nb++; }
    if (s_d3d.vp_raw_off) { cl->lpVtbl->CopyBufferRegion(cl, s_vm_raw, (u64)par * VP_RAW_MAX, s_d3d.vp_raw, (u64)par * VP_RAW_MAX, raw);
              b[nb].Transition.pResource = s_vm_raw; b[nb].Transition.StateAfter = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE; nb++; }
    for (UINT i = 0; i < nb; i++) {
        b[i].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b[i].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        b[i].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
    }
    if (nb) cl->lpVtbl->ResourceBarrier(cl, nb, b);
    s_vm_ok[par] = 1;
}
/* GPU_PASSES=1 (test only): GPU time per render-target pass, real frames and in-between replays apart, printed
 * every 3 s as "[GPUPASS]" lines (pass = render target offset + size; "bb" = the game image). */
#define GP_MAX 96
static ID3D12QueryHeap* s_gp_heap; static ID3D12Resource* s_gp_rb; static int s_gp_ok = -1; static double s_gp_tick;
static u32 s_gp_n[FRAME_COUNT], s_gp_key[FRAME_COUNT][GP_MAX], s_gp_wh[FRAME_COUNT][GP_MAX]; static int s_gp_rep[FRAME_COUNT], s_gp_pend[FRAME_COUNT];
typedef struct { u32 key, wh; double ms_real, ms_rep; } GpAgg;
static GpAgg s_gp_agg[256]; static int s_gp_nagg; static u32 s_gp_nreal, s_gp_nrep; static double s_gp_t;
static int gp_on(void) { static int v = -1; if (v < 0) v = getenv("GPU_PASSES") ? 1 : 0; return v; }
static void gp_mark(u32 fi, u32 key, u32 wh)
{
    if (s_gp_ok != 1 || fi >= FRAME_COUNT || s_gp_n[fi] >= GP_MAX) return;
    const u32 k = s_gp_n[fi]++;
    s_gp_key[fi][k] = key; s_gp_wh[fi][k] = wh;
    s_d3d.cmd_list->lpVtbl->EndQuery(s_d3d.cmd_list, s_gp_heap, D3D12_QUERY_TYPE_TIMESTAMP, fi * (GP_MAX + 1) + k);
}
static void gp_begin(u32 fi)
{
    if (s_gp_ok < 0) {
        s_gp_ok = 0;
        D3D12_QUERY_HEAP_DESC qd = {0}; qd.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP; qd.Count = (GP_MAX + 1) * FRAME_COUNT;
        D3D12_HEAP_PROPERTIES hp = {0}; hp.Type = D3D12_HEAP_TYPE_READBACK;
        D3D12_RESOURCE_DESC rd = {0};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; rd.Width = 8u * (GP_MAX + 1) * FRAME_COUNT; rd.Height = 1; rd.DepthOrArraySize = 1;
        rd.MipLevels = 1; rd.SampleDesc.Count = 1; rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        UINT64 f = 0;
        if (SUCCEEDED(s_d3d.device->lpVtbl->CreateQueryHeap(s_d3d.device, &qd, &IID_ID3D12QueryHeap, (void**)&s_gp_heap)) && s_gp_heap &&
            SUCCEEDED(s_d3d.device->lpVtbl->CreateCommittedResource(s_d3d.device, &hp, D3D12_HEAP_FLAG_NONE, &rd,
                D3D12_RESOURCE_STATE_COPY_DEST, NULL, &IID_ID3D12Resource, (void**)&s_gp_rb)) && s_gp_rb &&
            SUCCEEDED(s_d3d.cmd_queue->lpVtbl->GetTimestampFrequency(s_d3d.cmd_queue, &f)) && f) { s_gp_tick = 1000.0 / (double)f; s_gp_ok = 1; }
    }
    if (s_gp_ok != 1 || fi >= FRAME_COUNT) return;
    if (s_gp_pend[fi] && s_gp_n[fi] >= 2) {   /* this slot's last frame is done (the frame starts with a drain) */
        void* m = NULL; D3D12_RANGE r = { 0, (SIZE_T)8u * (GP_MAX + 1) * FRAME_COUNT };
        if (SUCCEEDED(s_gp_rb->lpVtbl->Map(s_gp_rb, 0, &r, &m)) && m) {
            const u64* q = (const u64*)m + fi * (GP_MAX + 1);
            for (u32 k = 0; k + 1 < s_gp_n[fi]; k++) {
                if (q[k + 1] < q[k]) continue;
                const double ms = (double)(q[k + 1] - q[k]) * s_gp_tick;
                int a = 0; while (a < s_gp_nagg && !(s_gp_agg[a].key == s_gp_key[fi][k] && s_gp_agg[a].wh == s_gp_wh[fi][k])) a++;
                if (a == s_gp_nagg && s_gp_nagg < 256) { s_gp_agg[a].key = s_gp_key[fi][k]; s_gp_agg[a].wh = s_gp_wh[fi][k]; s_gp_nagg++; }
                if (a < 256) { if (s_gp_rep[fi]) s_gp_agg[a].ms_rep += ms; else s_gp_agg[a].ms_real += ms; }
            }
            if (s_gp_rep[fi]) s_gp_nrep++; else s_gp_nreal++;
            D3D12_RANGE none = {0, 0}; s_gp_rb->lpVtbl->Unmap(s_gp_rb, 0, &none);
        }
    }
    s_gp_pend[fi] = 0; s_gp_n[fi] = 0;
    const double t = perf_now();
    if (s_gp_t == 0.0) s_gp_t = t;
    if (t - s_gp_t >= 3.0 && s_gp_nagg) {
        s_gp_t = t;
        for (int pass = 0; pass < 12; pass++) {   /* the 12 costliest passes by replay time */
            int best = -1; double bm = -1.0;
            for (int a = 0; a < s_gp_nagg; a++) {
                const double m = s_gp_agg[a].ms_rep + s_gp_agg[a].ms_real * 1e-6;
                if (s_gp_agg[a].key != 0xFFFFFFFFu && m > bm) { bm = m; best = a; }
            }
            if (best < 0) break;
            fprintf(stderr, "[GPUPASS] %s %08X %4ux%-4u  real %.2f ms/frame  in-between %.2f ms/frame%c",
                    s_gp_agg[best].key == 0xFFFFFFFEu ? "bb " : "rt ", s_gp_agg[best].key, s_gp_agg[best].wh >> 16, s_gp_agg[best].wh & 0xFFFFu,
                    s_gp_nreal ? s_gp_agg[best].ms_real / s_gp_nreal : 0.0, s_gp_nrep ? s_gp_agg[best].ms_rep / s_gp_nrep : 0.0, 10);
            s_gp_agg[best].key = 0xFFFFFFFFu;
        }
        fprintf(stderr, "[GPUPASS] --- %u real frames, %u in-between frames%c", s_gp_nreal, s_gp_nrep, 10);
        s_gp_nagg = 0; s_gp_nreal = s_gp_nrep = 0;
    }
    gp_mark(fi, 0xFFFFFFFDu, 0);   /* frame start (before the first target) */
}
static void gp_end(u32 fi)
{
    if (s_gp_ok != 1 || fi >= FRAME_COUNT || s_gp_n[fi] < 1) return;
    gp_mark(fi, 0xFFFFFFFCu, 0);   /* end */
    s_d3d.cmd_list->lpVtbl->ResolveQueryData(s_d3d.cmd_list, s_gp_heap, D3D12_QUERY_TYPE_TIMESTAMP, fi * (GP_MAX + 1), s_gp_n[fi], s_gp_rb, (u64)fi * (GP_MAX + 1) * 8u);
    s_gp_pend[fi] = 1; s_gp_rep[fi] = s_ip_replay;
}
/* CPU time of every thread of the process since the last call, the busiest others listed. */
typedef struct { DWORD tid; ULONGLONG cpu; } TimesThr;
static void times_threads(double el_ms, char* out, size_t outn, double* game_pct, double* disp_pct, double* proc_pct)
{
    static TimesThr prev[2048]; static int nprev;
    static TimesThr cur[2048]; int ncur = 0;
    struct { DWORD tid; double ms; } top[6];
    memset(top, 0, sizeof top);
    const DWORD me = GetCurrentThreadId(), pid = GetCurrentProcessId();
    extern volatile unsigned long g_times_game_tid;
    const DWORD game = (DWORD)g_times_game_tid;
    double total = 0.0; *game_pct = *disp_pct = -1.0;
    HANDLE sn = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (sn == INVALID_HANDLE_VALUE) { out[0] = 0; *proc_pct = -1.0; return; }
    THREADENTRY32 te; te.dwSize = sizeof te;
    for (BOOL ok = Thread32First(sn, &te); ok && ncur < 2048; ok = Thread32Next(sn, &te)) {
        if (te.th32OwnerProcessID != pid) continue;
        HANDLE h = OpenThread(THREAD_QUERY_LIMITED_INFORMATION, FALSE, te.th32ThreadID);
        if (!h) continue;
        FILETIME a, b, k, u;
        if (GetThreadTimes(h, &a, &b, &k, &u)) {
            const ULONGLONG c = (((ULONGLONG)k.dwHighDateTime << 32) | k.dwLowDateTime) + (((ULONGLONG)u.dwHighDateTime << 32) | u.dwLowDateTime);
            cur[ncur].tid = te.th32ThreadID; cur[ncur].cpu = c;
            ULONGLONG was = c;   /* a new thread counts from now */
            for (int i = 0; i < nprev; i++) if (prev[i].tid == te.th32ThreadID) { was = prev[i].cpu; break; }
            const double ms = (double)(c - was) / 10000.0;
            total += ms;
            if (te.th32ThreadID == game) *game_pct = 100.0 * ms / el_ms;
            else if (te.th32ThreadID == me) *disp_pct = 100.0 * ms / el_ms;
            else for (int t = 0; t < 6; t++) if (ms > top[t].ms) {
                for (int m = 5; m > t; m--) top[m] = top[m - 1];
                top[t].tid = te.th32ThreadID; top[t].ms = ms; break; }
            ncur++;
        }
        CloseHandle(h);
    }
    CloseHandle(sn);
    memcpy(prev, cur, sizeof(TimesThr) * (size_t)ncur); nprev = ncur;
    SYSTEM_INFO si; GetSystemInfo(&si);
    *proc_pct = 100.0 * total / (el_ms * (double)(si.dwNumberOfProcessors ? si.dwNumberOfProcessors : 1));
    size_t o = 0; out[0] = 0;
    for (int t = 0; t < 6 && top[t].tid && o + 48 < outn; t++)
        o += (size_t)snprintf(out + o, outn - o, "%s%lu %.0f%%", t ? ", " : "", (unsigned long)top[t].tid, 100.0 * top[t].ms / el_ms);
}
/* After Present + the fence wait of every presented frame (real and in-between). Times in seconds (perf_now). */
static void times_frame_done(double p0, double p1, double p2)
{
    const double start = s_ip_rt0;
    const double drain_end = s_tm_drain_end > start ? s_tm_drain_end : start;
    s_tm_drain += drain_end - start;
    if (s_ip_replay) { s_tm_work_ip += p0 - drain_end; s_tm_nip++; }
    else {
        s_tm_work_real += p0 - drain_end; s_tm_nreal++;
        if (s_tm_real_last > 0.0) { const double g = (start - s_tm_real_last) * 1000.0;
                                    if (g > 36.0) s_tm_slow++;
                                    if (g > s_tm_gap_max) s_tm_gap_max = g; }
        s_tm_real_last = start;
    }
    s_tm_present += p1 - p0; s_tm_fence += p2 - p1;
    static double t0 = 0.0;
    if (t0 == 0.0) { t0 = p2; return; }
    const double el = (p2 - t0) * 1000.0;
    if (el < 1000.0) return;
    t0 = p2;
    extern volatile double g_times_wrap_ms;
    static double wrap_prev;
    const double wrap = g_times_wrap_ms - wrap_prev; wrap_prev = g_times_wrap_ms;
    char others[256]; double gp, dp, pp;
    times_threads(el, others, sizeof others, &gp, &dp, &pp);
    const double sc = 1000.0 / el;
    fprintf(stderr, "[TIME] game %.1f frames/s, %u late (>36 ms), longest %.0f ms | game thread CPU %.0f%%, ring-wrap wait %.0f ms/s"
                    " | display thread CPU %.0f%%: %.1f real frames x %.1f ms + %.1f in-between x %.1f ms work, GPU drain wait %.0f ms/s,"
                    " Present %.0f ms/s, fence wait %.0f ms/s | GPU %.1f ms per real frame, %.1f ms per in-between, busy %.0f%%"
                    " | process CPU %.0f%% of all cores | other threads (id CPU): %s%c",
            s_tm_nreal * sc, (unsigned)(s_tm_slow * sc + 0.5), s_tm_gap_max, gp, wrap * sc,
            dp, s_tm_nreal * sc, s_tm_nreal ? s_tm_work_real * 1000.0 / s_tm_nreal : 0.0,
            s_tm_nip * sc, s_tm_nip ? s_tm_work_ip * 1000.0 / s_tm_nip : 0.0,
            s_tm_drain * 1000.0 * sc, s_tm_present * 1000.0 * sc, s_tm_fence * 1000.0 * sc,
            s_tm_gpu_nreal ? s_tm_gpu_real / s_tm_gpu_nreal : 0.0, s_tm_gpu_nip ? s_tm_gpu_ip / s_tm_gpu_nip : 0.0,
            100.0 * (s_tm_gpu_real + s_tm_gpu_ip) / el, pp, others, 10);
    s_tm_gpu_real = s_tm_gpu_ip = 0.0; s_tm_gpu_nreal = s_tm_gpu_nip = 0;
    s_tm_drain = s_tm_work_real = s_tm_work_ip = s_tm_present = s_tm_fence = 0.0;
    s_tm_nreal = s_tm_nip = s_tm_slow = 0; s_tm_gap_max = 0.0;
}

static void render_frame(void)
{
    s_ip_rt0 = perf_now();
    interp_begin_frame();
    /* MERGE_DBG=1: a batch holding more than one display draw is two guest
     * frames replayed as one (log which flip let it through). */
    { static int md = -1; if (md < 0) md = getenv("MERGE_DBG") ? 1 : 0;
      if (md) {
          u32 nd = 0;
          for (u32 _i = 0; _i < s_d3d.draw_count && _i < MAX_DRAWS; _i++)
              if (!s_d3d.draws[_i].is_clear && s_d3d.draws[_i].is_vp && s_d3d.draws[_i].rt_off == 0 &&
                  s_d3d.draws[_i].fp_addr) nd++;
          static u32 n_ok = 0, n_merged = 0, n_path[4]; if (nd > 1) n_merged++; else n_ok++;
          n_path[s_rf_path & 3]++;
          if (nd > 1 && n_merged <= 20)
              fprintf(stderr, "[MERGE] frame %llu: %u display draws in one batch (%u records) path=%d%c",
                      (unsigned long long)s_d3d.frame_count, nd, s_d3d.draw_count, s_rf_path, 10);
          if (((n_ok + n_merged) % 600u) == 0)
              fprintf(stderr, "[MERGE] %u merged of %u presents (paths flip=%u clear=%u ticker=%u)%c",
                      n_merged, n_ok + n_merged, n_path[1], n_path[2], n_path[3], 10);
      } }
    double _rf0 = perf_on() ? perf_now() : 0.0;
    const uint64_t ft_rf0 = PS3_FT_ON() ? ps3_ft_now() : 0;
    const u32 ft_nd = s_d3d.draw_count;
    u32 fi = s_d3d.frame_index;

    /* Drain the GPU before touching shared upload resources (vp_vb vertices,
     * vp_cb constants, per-frame texture staging): the previous frame's draws
     * may still be reading them, and overwriting mid-flight tears geometry
     * (gcm/cube: triangles mixing stale and new vertices -> missing/sliver
     * polygons). These workloads are a few draws/frame, so full serialisation
     * costs little. */
    { const double g0 = perf_now();
      if (!gpu_overlap()) wait_for_gpu();   /* BOZ_GPU_OVERLAP: see gpu_overlap() */
      else gpu_grave_collect();
      s_tm_drain_end = perf_now();
      if (s_ip_replay) { extern double g_ip_gpu_ms; g_ip_gpu_ms += (perf_now() - g0) * 1000.0; } }

    /* Compile the real vertex program once its microcode is captured, and keep
     * the constant bank uploaded for the VS. */
    /* The base VP pipeline gates the ENTIRE vertex-program draw pass below
     * (`if (s_d3d.vp_ready ...)`). The old trigger also required the microcode
     * size to differ from the last compile, so a title whose first captured
     * program has the same byte count as vp_compiled_bytes never built the base
     * pipeline -- and then every is_vp draw record was silently dropped: draws
     * recorded, constants uploaded, per-draw VS compiled and cached, and not one
     * of them submitted. While !vp_ready there is nothing to be stale against,
     * so only the "have microcode" test belongs here. */
    if (s_d3d.current_rsx_state && !s_d3d.vp_ready &&
        s_d3d.current_rsx_state->vp_ucode_bytes >= 16)
        compile_vp();
    /* Per-draw VP constants are snapshotted at record time (vp_record_cb). */

    /* Lazily create the readback buffer the first time a dump is requested. */
    if (s_d3d.dump_frames_left > 0 && !s_d3d.readback_buf) {
        s_d3d.readback_pitch = (S_PW * 4 + 255) & ~255u;
        D3D12_HEAP_PROPERTIES hp = {0};
        hp.Type = D3D12_HEAP_TYPE_READBACK;
        D3D12_RESOURCE_DESC rd = {0};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        rd.Width = (u64)s_d3d.readback_pitch * S_PH;
        rd.Height = 1; rd.DepthOrArraySize = 1; rd.MipLevels = 1;
        rd.SampleDesc.Count = 1;
        rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        s_d3d.device->lpVtbl->CreateCommittedResource(
            s_d3d.device, &hp, D3D12_HEAP_FLAG_NONE, &rd,
            D3D12_RESOURCE_STATE_COPY_DEST, NULL,
            &IID_ID3D12Resource, (void**)&s_d3d.readback_buf);
    }

    /* Reset command allocator and list */
    s_d3d.cmd_allocators[fi]->lpVtbl->Reset(s_d3d.cmd_allocators[fi]);
    s_d3d.cmd_list->lpVtbl->Reset(s_d3d.cmd_list, s_d3d.cmd_allocators[fi], NULL);
    if (times_on_b()) times_gpu_begin(fi);   /* BOZ_TIMES */
    if (gp_on()) gp_begin(fi);               /* GPU_PASSES */
    if (fm_on()) fm_poll();                  /* FLASHMON */
    if (!s_ip_replay) dm_rs_switch();   /* F9 render resolution: rebuild at the new size, GPU idle */

    /* Upload the bound font atlas into an R8_UNORM texture and create its SRV.
     * The atlas is a linear 8-bit coverage map, so a straight row copy (no
     * deswizzle) suffices. It is a DYNAMIC glyph cache -- the game rasterizes
     * new glyphs into it over time -- so re-upload whenever it is dirty (set on
     * every bind), not just once. Uploading only on first bind left every glyph
     * added after frame 1 sampling stale texels -> torn text. The backend is
     * synchronous (wait_for_gpu each frame), so recreating the resource per
     * dirty frame is safe. */
    if (s_d3d.tex_bound && (!s_d3d.tex_ready || s_d3d.tex_dirty) && s_d3d.srv_heap && s_d3d.pipeline_state_tex) {
        extern uint8_t* vm_base;
        u32 w = s_d3d.tex_w, h = s_d3d.tex_h;
        u32 pitch = (w + 255) & ~255u;   /* D3D12 requires 256-byte row pitch */

        if (s_d3d.tex_resource) { gpu_release_later(s_d3d.tex_resource); s_d3d.tex_resource = NULL; }   /* (BOZ_GPU_OVERLAP: a frame */
        if (s_d3d.tex_upload)   { gpu_release_later(s_d3d.tex_upload);   s_d3d.tex_upload = NULL; }     /*  in flight may use them) */

        D3D12_HEAP_PROPERTIES hp_def = {0}; hp_def.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC td = {0};
        td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        td.Width = w; td.Height = h; td.DepthOrArraySize = 1; td.MipLevels = 1;
        td.Format = DXGI_FORMAT_R8_UNORM; td.SampleDesc.Count = 1;
        td.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        HRESULT thr = s_d3d.device->lpVtbl->CreateCommittedResource(
            s_d3d.device, &hp_def, D3D12_HEAP_FLAG_NONE, &td,
            D3D12_RESOURCE_STATE_COPY_DEST, NULL,
            &IID_ID3D12Resource, (void**)&s_d3d.tex_resource);

        D3D12_HEAP_PROPERTIES hp_up = {0}; hp_up.Type = D3D12_HEAP_TYPE_UPLOAD;
        D3D12_RESOURCE_DESC ud = {0};
        ud.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        ud.Width = (u64)pitch * h; ud.Height = 1; ud.DepthOrArraySize = 1; ud.MipLevels = 1;
        ud.SampleDesc.Count = 1; ud.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (SUCCEEDED(thr))
            thr = s_d3d.device->lpVtbl->CreateCommittedResource(
                s_d3d.device, &hp_up, D3D12_HEAP_FLAG_NONE, &ud,
                D3D12_RESOURCE_STATE_GENERIC_READ, NULL,
                &IID_ID3D12Resource, (void**)&s_d3d.tex_upload);

        if (SUCCEEDED(thr) && vm_base) {
            void* mapped = NULL;
            D3D12_RANGE nr = {0, 0};
            if (SUCCEEDED(s_d3d.tex_upload->lpVtbl->Map(s_d3d.tex_upload, 0, &nr, &mapped)) && mapped) {
                const u8* srcbase = vm_base + s_d3d.tex_src_offset;
                for (u32 y = 0; y < h; y++)
                    memcpy((u8*)mapped + (u64)y * pitch, srcbase + (u64)y * w, w);
                s_d3d.tex_upload->lpVtbl->Unmap(s_d3d.tex_upload, 0, NULL);

                D3D12_TEXTURE_COPY_LOCATION dst = {0}, src = {0};
                dst.pResource = s_d3d.tex_resource;
                dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                dst.SubresourceIndex = 0;
                src.pResource = s_d3d.tex_upload;
                src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
                src.PlacedFootprint.Offset = 0;
                src.PlacedFootprint.Footprint.Format   = DXGI_FORMAT_R8_UNORM;
                src.PlacedFootprint.Footprint.Width    = w;
                src.PlacedFootprint.Footprint.Height   = h;
                src.PlacedFootprint.Footprint.Depth    = 1;
                src.PlacedFootprint.Footprint.RowPitch = pitch;
                s_d3d.cmd_list->lpVtbl->CopyTextureRegion(s_d3d.cmd_list, &dst, 0, 0, 0, &src, NULL);

                D3D12_RESOURCE_BARRIER tb = {0};
                tb.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                tb.Transition.pResource   = s_d3d.tex_resource;
                tb.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
                tb.Transition.StateAfter  = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
                tb.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                s_d3d.cmd_list->lpVtbl->ResourceBarrier(s_d3d.cmd_list, 1, &tb);

                D3D12_SHADER_RESOURCE_VIEW_DESC sv = {0};
                sv.Format = DXGI_FORMAT_R8_UNORM;
                sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
                sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                sv.Texture2D.MipLevels = 1;
                D3D12_CPU_DESCRIPTOR_HANDLE sh;
                s_d3d.srv_heap->lpVtbl->GetCPUDescriptorHandleForHeapStart(s_d3d.srv_heap, &sh);
                s_d3d.device->lpVtbl->CreateShaderResourceView(s_d3d.device, s_d3d.tex_resource, &sv, sh);

                s_d3d.tex_ready = 1;
                s_d3d.tex_dirty = 0;   /* content now in sync with guest atlas */
                { static int _au = 0; if (_au++ < 3)
                    printf("[D3D12] atlas uploaded (%ux%u R8) -> textured\n", w, h); }
            }
        }
    }

    /* Frames with no ops (init/boot presents) don't count against the cap --
     * PNG-decode-heavy titles burn hundreds of empty presents before the first
     * real draw. */
    if (getenv("RTT_DUMP") && s_d3d.draw_count > 0) { static int _f=0; int _cap = atoi(getenv("RTT_DUMP")); if (_cap < 2) _cap = 14;
      static int _from = -1; if (_from < 0) { const char* e = getenv("RTT_DUMP_FROM"); _from = e ? atoi(e) : 0; }   /* BoZ: skip the first N drawing frames */
      /* BoZ: RTT_DUMP_MINOPS=<n> lists only frames with at least n ops (battle). */
      static int _minops = -1; if (_minops < 0) { const char* e = getenv("RTT_DUMP_MINOPS"); _minops = e ? atoi(e) : 0; }
      if ((int)s_d3d.draw_count >= _minops && _f++ >= _from && _f - _from <= _cap) {
        fprintf(stderr, "[RTT] frame %d: %u ops\n", _f, s_d3d.draw_count);
        for (u32 _d = 0; _d < s_d3d.draw_count && _d < MAX_DRAWS; _d++) {
            D3D12DrawRecord* r = &s_d3d.draws[_d];
            fprintf(stderr, "[RTT]  op%02u %s rt=0x%X mrt=0x%X/0x%X/0x%X t0=0x%X fp=0x%X n=%u cmask=%X vp=%u,%u %ux%u blend=%d\n",
                _d, r->is_clear?"CLR ":(r->is_vp?"draw":"leg "), r->rt_off,
                r->rt_mrt[0], r->rt_mrt[1], r->rt_mrt[2],
                r->tex[0].raw, r->fp_addr, r->vertex_count,
                r->cmask, r->vp_x, r->vp_y, r->vp_w, r->vp_h, r->blend);
        }
    } }

    /* Debug: RTT_PASS=N shows pass N's output directly on screen (drops later
     * ops, retargets pass N to the backbuffer). */
    { const char* rp = getenv("RTT_PASS");
      if (rp) {
        int keep = atoi(rp), seen = 0; u32 cut = s_d3d.draw_count;
        int viewrt = getenv("RTT_VIEWRT") != NULL;
        for (u32 _d = 0; _d < s_d3d.draw_count && _d < MAX_DRAWS; _d++) {
            D3D12DrawRecord* r = &s_d3d.draws[_d];
            if (r->is_clear || !r->is_vp) continue;
            if (seen == keep) {
                /* Alone: retarget op N to the backbuffer. With RTT_VIEWRT:
                 * keep op N intact and pull the display composite forward so
                 * the chosen RT is shown as of this point in the chain. */
                if (!viewrt) { r->rt_off = 0; r->rt_mrt[0] = r->rt_mrt[1] = r->rt_mrt[2] = 0; }
                cut = _d + 1;
                break;
            }
            seen++;
        }
        if (viewrt) {
            for (u32 _j = cut; _j < s_d3d.draw_count && _j < MAX_DRAWS; _j++) {
                D3D12DrawRecord* r = &s_d3d.draws[_j];
                if (r->is_vp && !r->is_clear && r->rt_off == 0) {
                    if (cut < MAX_DRAWS) s_d3d.draws[cut++] = *r;
                    break;
                }
            }
        }
        s_d3d.draw_count = (cut < s_d3d.draw_count) ? cut : s_d3d.draw_count;
      } }

    /* DRAW_LIMIT=<N>: keep only the first N recorded ops this frame. The duck's
     * draws are ops 00..~03 of every frame, so a small limit shows the ducks
     * alone -- separating "the ducks never rasterize" from "later geometry is
     * painted over them". Diagnostic only. */
    { static int lim = -1;
      if (lim < 0) { const char* e = getenv("DRAW_LIMIT"); lim = e ? atoi(e) : 0; }
      if (lim > 0 && s_d3d.draw_count > (u32)lim) s_d3d.draw_count = (u32)lim; }

    /* DRAW_SKIP_TEX=<hex raw offset>: drop every op binding that texture on
     * unit 0. The ducks sit behind the water's slab geometry, so removing the
     * occluder is the way to see whether the duck itself renders. Diagnostic. */
    { static const char* sk = (const char*)1; static u32 want = 0;
      if (sk == (const char*)1) sk = getenv("DRAW_SKIP_TEX");
      want = draw_filter_tex(sk);
      if (want) {
        u32 keep = 0;
        for (u32 _d = 0; _d < s_d3d.draw_count && _d < MAX_DRAWS; _d++) {
            if (!s_d3d.draws[_d].is_clear && s_d3d.draws[_d].tex[0].raw == want) continue;
            if (keep != _d) s_d3d.draws[keep] = s_d3d.draws[_d];
            keep++;
        }
        s_d3d.draw_count = keep;
      } }

    /* DRAW_KEEP_TEX=<hex raw offset>: the inverse -- keep only the ops binding
     * that texture (plus clears). Isolates one object from everything drawn over
     * it, which is what finally shows the duck on its own. Diagnostic. */
    { static const char* kp = (const char*)1; static u32 want = 0;
      if (kp == (const char*)1) kp = getenv("DRAW_KEEP_TEX");
      want = draw_filter_tex(kp);
      /* DRAW_KEEP_NOCLEAR=1: also drop the clears. Keeping them preserves their
       * ORIGINAL position in the batch, so a clear that originally ran after the
       * kept draws still runs after them -- and wipes the very geometry being
       * isolated. That makes an object that renders fine look like it renders
       * nothing. */
      static int noclr = -1;
      if (noclr < 0) { const char* e = getenv("DRAW_KEEP_NOCLEAR"); noclr = e ? atoi(e) : 0; }
      /* DRAW_KEEP_BLEND=0|1: further restrict DRAW_KEEP_TEX to draws with that
       * blend flag. A mesh drawn twice -- once opaque, once blended -- is two
       * different passes (body vs reflection shell) that a texture filter alone
       * cannot separate. */
      static int kblend = -2;
      if (kblend == -2) { const char* e = getenv("DRAW_KEEP_BLEND");
                          kblend = e ? atoi(e) : -1; }
      if (want) {
        /* Emit the CLEARS FIRST, then the kept draws. Preserving the original
         * order means a clear that ran after them still runs after them and
         * wipes the isolated geometry; dropping the clears entirely (noclr)
         * leaves stale DEPTH that rejects most of its fragments. Neither shows
         * the object properly -- clear, then draw, does. */
        static D3D12DrawRecord kept[MAX_DRAWS];
        u32 nk = 0;
        if (!noclr)
            for (u32 _d = 0; _d < s_d3d.draw_count && _d < MAX_DRAWS; _d++)
                if (s_d3d.draws[_d].is_clear && nk < MAX_DRAWS) kept[nk++] = s_d3d.draws[_d];
        for (u32 _d = 0; _d < s_d3d.draw_count && _d < MAX_DRAWS; _d++)
            if (!s_d3d.draws[_d].is_clear && s_d3d.draws[_d].tex[0].raw == want
                && (kblend < 0 || s_d3d.draws[_d].blend == kblend)
                && nk < MAX_DRAWS)
                kept[nk++] = s_d3d.draws[_d];
        for (u32 _k = 0; _k < nk; _k++) s_d3d.draws[_k] = kept[_k];
        s_d3d.draw_count = nk;
      } }

    /* DRAW_LAST_TEX=<hex raw offset>: move the ops binding that texture to the
     * END of the batch so nothing is drawn over them. The duck's draws are ops
     * 00..03 of every frame and the tub wall is drawn afterwards across the same
     * screen area, so anything that defeats the depth sort hides the duck
     * completely. Reordering separates "occluded" from "not rendered". */
    { static const char* lt = (const char*)1; static u32 want = 0;
      if (lt == (const char*)1) lt = getenv("DRAW_LAST_TEX");
      want = draw_filter_tex(lt);
      if (want && s_d3d.draw_count > 1) {
        static D3D12DrawRecord moved[MAX_DRAWS];
        u32 nm = 0, keep = 0;
        for (u32 _d = 0; _d < s_d3d.draw_count && _d < MAX_DRAWS; _d++) {
            if (!s_d3d.draws[_d].is_clear && s_d3d.draws[_d].tex[0].raw == want) {
                if (nm < MAX_DRAWS) moved[nm++] = s_d3d.draws[_d];
                continue;
            }
            if (keep != _d) s_d3d.draws[keep] = s_d3d.draws[_d];
            keep++;
        }
        for (u32 _m = 0; _m < nm && keep < MAX_DRAWS; _m++)
            s_d3d.draws[keep++] = moved[_m];
        s_d3d.draw_count = keep;
      } }

    /* Render-to-texture pre-pass: make sure an offscreen RT resource exists for
     * every non-display surface targeted this frame (so draws binding it as a
     * texture can resolve to it below, whatever the op order). */
    for (int _i = 0; _i < MAX_OFF_RTS; _i++) s_d3d.off_rt[_i].used = 0;
    /* RTs targeted this frame keep GPU authority; one only SAMPLED this frame
     * whose guest bytes changed since it was drawn is retired (see
     * off_rt_guest_changed). Targets first, so a surface both drawn and
     * sampled this frame is never retired. */
    { static u8 tgt[MAX_OFF_RTS];
      memset(tgt, 0, sizeof tgt);
      for (u32 _d = 0; _d < s_d3d.draw_count && _d < MAX_DRAWS; _d++) {
          const D3D12DrawRecord* dr = &s_d3d.draws[_d];
          if (!dr->is_vp) continue;
          int t = dr->rt_off ? off_rt_find(dr->rt_off) : -1; if (t >= 0) tgt[t] = 1;
          for (int _m = 0; _m < 3; _m++) { int m = dr->rt_mrt[_m] ? off_rt_find(dr->rt_mrt[_m]) : -1; if (m >= 0) tgt[m] = 1; }
          if (dr->is_copy) { int c = off_rt_find(dr->cp_dst_off); if (c >= 0) tgt[c] = 1; }
      }
      for (u32 _d = 0; _d < s_d3d.draw_count && _d < MAX_DRAWS; _d++)
          for (int _u = 0; _u < D3D_TEX_UNITS; _u++)
              if (s_d3d.draws[_d].tex[_u].set) {
                  int _r = off_rt_find(s_d3d.draws[_d].tex[_u].raw);
                  if (_r >= 0 && !tgt[_r]) off_rt_guest_changed(_r);
              } }
    /* RTs SAMPLED this frame are live too. Only render targets used to be
     * marked, so a texture the game rendered once and then only samples (BoZ's
     * generated costume textures) was the first thing evicted -- and re-created
     * from empty guest memory: bodies flickered white / black / invisible. */
    for (u32 _d = 0; _d < s_d3d.draw_count && _d < MAX_DRAWS; _d++)
        for (int _u = 0; _u < D3D_TEX_UNITS; _u++)
            if (s_d3d.draws[_d].tex[_u].set) {
                int _r = tex_rt_find(s_d3d.draws[_d].tex[_u].raw, s_d3d.draws[_d].tex[_u].w, s_d3d.draws[_d].tex[_u].h);
                if (_r >= 0) { s_d3d.off_rt[_r].used = 1; s_d3d.off_rt[_r].last_used = s_d3d.frame_count;
                               if (s_d3d.draws[_d].tex[_u].off) s_d3d.off_rt[_r].tex_ea = s_d3d.draws[_d].tex[_u].off; }
            }
    for (u32 _d = 0; _d < s_d3d.draw_count && _d < MAX_DRAWS; _d++) {
        D3D12DrawRecord* dr = &s_d3d.draws[_d];
        if (dr->is_clear && !(dr->clr_flags & 0xF0u)) continue;   /* depth-only: no colour RT */
        if (dr->is_vp && dr->rt_off) {
            int t = off_rt_get(dr->rt_off, dr->rt_w, dr->rt_h, dr->rt_fmt);
            if (t >= 0) off_rt_note_drawn(t); }
        for (int _m = 0; _m < 3; _m++)
            if (dr->is_vp && dr->rt_mrt[_m]) {
                int t = off_rt_get(dr->rt_mrt[_m], dr->rt_w, dr->rt_h, dr->rt_fmt);
                if (t >= 0) off_rt_note_drawn(t); }
    }

    /* Per-frame VP textures + guest-FP pipelines: for each VP draw, upload the
     * texture it had bound at submit time into a slot (SRV heap 1+slot; plasma
     * animates so contents re-upload every frame) and pre-build its FP PSO.
     * A texture whose offset matches an offscreen RT samples the RT directly
     * (tex_slot 1000+idx) -- no guest-memory upload. */
    double _pre0 = perf_on() ? perf_now() : 0.0;
    /* INTERP_FPS replays skip this whole pass: the shown frame's records already carry their SRV
     * windows / RT and depth links, the descriptors and uploaded textures are still as the real frame
     * left them (nothing rewrites them before the next real frame), and its pipelines were resolved.
     * It was ~4 of the ~5 ms a blended frame cost. */
    if (!s_ip_replay) for (int _i = 0; _i < VP_TEX_SLOTS; _i++) s_d3d.vp_tex[_i].used = 0;
    int _prev_srv = -1;   /* last draw that filled an SRV window */
    for (u32 _d = 0; !s_ip_replay && _d < s_d3d.draw_count && _d < MAX_DRAWS; _d++) {
        D3D12DrawRecord* dr = &s_d3d.draws[_d];
        if (!dr->is_vp || dr->is_clear) continue;
        /* Debug: RTT_VIEWRT=<hex raw offset> makes display draws sample that
         * offscreen RT at t0 (the composite blit then shows it fullscreen). */
        { static const char* vr = (const char*)1;     /* hoisted: this runs per DRAW */
          if (vr == (const char*)1) vr = getenv("RTT_VIEWRT");
          if (vr && dr->rt_off == 0) {
              dr->tex[0].raw = (u32)strtoul(vr, NULL, 16);
              dr->tex[0].off = 0;
              dr->tex[0].set = 1;
          } }
        /* SCREENTEX=1: report draws that sample a DISPLAY-SIZED texture. On RSX
         * a title renders a reflection/refraction into a surface and then
         * samples it; our backend renders into a D3D backbuffer, so the guest
         * memory that sampler reads is never written and the texture comes back
         * empty. Finding which geometry does it is the first step to feeding it
         * the rendered image instead. */
        /* EMPTYTEX=1: which geometry binds a texture whose source is all zero.
         * An unresolved texture renders untextured, so this names the surfaces
         * affected instead of leaving it to guesswork. */
        { static int ed = -1;
          if (ed < 0) { const char* e = getenv("EMPTYTEX"); ed = e ? atoi(e) : 0; }
          extern uint8_t* vm_base;
          if (ed && vm_base) for (int _u = 0; _u < D3D_TEX_UNITS; _u++) {
              if (!dr->tex[_u].set || !dr->tex[_u].off) continue;
              u32 nz = 0, sz = dr->tex[_u].w * dr->tex[_u].h * 4u;
              for (u32 i2 = 0; i2 < sz && i2 < 0x20000u; i2 += 997)
                  if (vm_base[dr->tex[_u].off + i2]) { nz = 1; break; }
              if (!nz) {
                  static u32 seen[24]; static int ns = 0; int known = 0;
                  for (int k = 0; k < ns; k++) if (seen[k] == dr->fp_addr) known = 1;
                  if (!known && ns < 24) { seen[ns++] = dr->fp_addr;
                      /* Scan a window around the resolved address: if the pass
                       * that fills this surface ran but landed elsewhere, the
                       * data is nearby; if the whole window is zero it was never
                       * produced. */
                      /* Same offset through BOTH context DMAs: a texture the
                       * guest put in main memory but that we resolve as LOCAL
                       * reads as untouched VRAM, i.e. all zeros. */
                      { extern u32 cellGcmResolveLocated(int, u32);
                        u32 la = cellGcmResolveLocated(1, dr->tex[_u].raw);
                        u32 ma = cellGcmResolveLocated(0, dr->tex[_u].raw);
                        u32 ln = 0, mn = 0;
                        for (u32 i4 = 0; i4 < 0x20000u; i4 += 997) {
                            if (vm_base[la + i4]) ln++;
                            if (vm_base[ma + i4]) mn++;
                        }
                        fprintf(stderr, "[TEXLOC] raw=0x%08X LOCAL@0x%08X nz=%u  MAIN@0x%08X nz=%u%c",
                                dr->tex[_u].raw, la, ln, ma, mn, 10); }
                      { u32 base = dr->tex[_u].off & ~0xFFFFFu;
                        for (u32 w = 0; w < 0x400000u; w += 0x100000u) {
                            u32 nzc = 0;
                            for (u32 i3 = 0; i3 < 0x100000u; i3 += 1021)
                                if (vm_base[base + w + i3]) nzc++;
                            fprintf(stderr, "[EMPTYSCAN] 0x%08X..+1MB nonzero %u/1027%c",
                                    base + w, nzc, 10);
                        } }
                      fprintf(stderr, "[EMPTYTEX] fp=0x%X unit=%d raw=0x%08X res=0x%08X %ux%u"
                                      " fmt=0x%02X verts=%u vp=%u,%u %ux%u%c",
                              dr->fp_addr, _u, dr->tex[_u].raw, dr->tex[_u].off, dr->tex[_u].w,
                              dr->tex[_u].h, dr->tex[_u].fmt, dr->vertex_count,
                              dr->vp_x, dr->vp_y, dr->vp_w, dr->vp_h, 10); }
              }
          } }
        { static int sd = -1;
          if (sd < 0) { const char* e = getenv("SCREENTEX"); sd = e ? atoi(e) : 0; }
          if (sd) for (int _u = 0; _u < D3D_TEX_UNITS; _u++)
              if (dr->tex[_u].set && dr->tex[_u].w == s_d3d.width &&
                  dr->tex[_u].h == s_d3d.height) {
                  static u32 seen[16]; static int ns = 0; int known = 0;
                  for (int k = 0; k < ns; k++) if (seen[k] == dr->fp_addr) known = 1;
                  if (!known && ns < 16) { seen[ns++] = dr->fp_addr;
                      fprintf(stderr, "[SCREENTEX] unit=%d raw=0x%08X %ux%u fmt=0x%02X"
                                      " fp=0x%X verts=%u vp=%u,%u %ux%u%c",
                              _u, dr->tex[_u].raw, dr->tex[_u].w, dr->tex[_u].h,
                              dr->tex[_u].fmt, dr->fp_addr, dr->vertex_count,
                              dr->vp_x, dr->vp_y, dr->vp_w, dr->vp_h, 10); }
              } }
        /* Fill this draw's t0-t3 SRV window (DRAW_SRV_BASE + d*4): each unit
         * resolves to an offscreen RT (sampled directly), an uploaded guest
         * texture, or a null SRV. */
        double _sv0 = perf_on() ? perf_now() : 0.0;
        /* Same bindings as the previous draw (most of a frame): bind its SRV
         * window instead of recreating eight descriptors -- ~20% of a BoZ
         * battle frame. SRV_NODEDUP=1 = old. */
        int _reuse = 0;
        { static int nd = -1; if (nd < 0) nd = getenv("SRV_NODEDUP") ? 1 : 0;
          dr->srv_win = _d;
          if (!nd && _prev_srv >= 0) {
              const D3D12DrawRecord* pv = &s_d3d.draws[_prev_srv];
              if (!memcmp(pv->tex, dr->tex, sizeof dr->tex)) {
                  dr->srv_win = pv->srv_win;
                  memcpy(dr->tex_rt, pv->tex_rt, sizeof dr->tex_rt);
                  /* ...and which units read a depth surface. Not copying this
                   * dropped the depth-decode wrapper from the reused draw's
                   * shader whenever the previous draw happened to bind the
                   * same textures: its shadow test read raw depth and the
                   * surface flashed black/mint as the draw order shifted with
                   * the camera (camera-movement texture flicker). */
                  memcpy(dr->tex_zeta, pv->tex_zeta, sizeof dr->tex_zeta);
                  _reuse = 1;
              }
          }
          _prev_srv = (int)_d; }
        for (int _u = 0; !_reuse && _u < D3D_TEX_UNITS; _u++) {
            u32 wslot = DRAW_SRV_BASE + srv_bank() + _d * D3D_TEX_UNITS + (u32)_u;
            dr->tex_rt[_u] = -1; dr->tex_zeta[_u] = 0;
            { static long _tdu = -2; static int _tdn = 0; static unsigned _tdc = 0;   /* BoZ debug: BOZ_TEXDUMP=<raw> */
              if (_tdu == -2) { const char* e = getenv("BOZ_TEXDUMP"); _tdu = e ? strtol(e, NULL, 0) : -1; }
              static int _tdw = -1, _tdh = -1;   /* BOZ_TEXDUMP_SIZE=<w>x<h>: only that size */
              if (_tdw < 0) { const char* e = getenv("BOZ_TEXDUMP_SIZE"); _tdw = 0; _tdh = 0;
                              if (e) sscanf(e, "%dx%d", &_tdw, &_tdh); }
              if (_tdu >= 0 && dr->tex[_u].set && dr->tex[_u].raw == (u32)_tdu && _tdn < 3 &&
                  (!_tdw || ((int)dr->tex[_u].w == _tdw && (int)dr->tex[_u].h == _tdh)) && (_tdc++ % 300) == 0) {
                  extern uint8_t* vm_base; char pth[160];
                  snprintf(pth, sizeof pth, "tex_%X_%d_%ux%u_f%02X.raw",
                           dr->tex[_u].raw, _tdn++, dr->tex[_u].w, dr->tex[_u].h, dr->tex[_u].fmt);
                  FILE* tf = fopen(pth, "wb");
                  if (tf) { fwrite(vm_base + dr->tex[_u].off, 1, dr->tex[_u].w * dr->tex[_u].h * 4u, tf); fclose(tf); } } }
            { static u32 _seen9[512]; static int _n9s = 0, _k9;   /* BoZ debug: each new texture once */
              static int _tsn = -1; if (_tsn < 0) _tsn = getenv("BOZ_TEXSEEN") ? 1 : 0;
              if (dr->tex[_u].set && _tsn) {
                for (_k9 = 0; _k9 < _n9s && _seen9[_k9] != dr->tex[_u].raw; _k9++) ;
                if (_k9 == _n9s && _n9s < 512) { _seen9[_n9s++] = dr->tex[_u].raw;
                  extern uint8_t* vm_base; u32 nz = 0, tot = 0, o = dr->tex[_u].off,
                      sz = dr->tex[_u].w * dr->tex[_u].h * 4u;
                  if (o) for (u32 i = 0; i < sz; i += 4099) { tot++; if (vm_base[o + i]) nz++; }
                  fprintf(stderr, "[TEXSEEN] d=%d u=%d raw=0x%X off=0x%X fmt=0x%02X %ux%u offrt=%d rt=0x%X fp=0x%X nz=%u/%u%c",
                          _d, _u, dr->tex[_u].raw, o, dr->tex[_u].fmt, dr->tex[_u].w, dr->tex[_u].h,
                          off_rt_find(dr->tex[_u].raw), dr->rt_off, dr->fp_addr, nz, tot, 10); } } }
            { static int _b9 = -1, _n9 = 0; if (_b9 < 0) _b9 = getenv("BOZ_9E") ? 1 : 0;   /* BoZ debug */
              if (_b9 && dr->tex[_u].set && (dr->tex[_u].fmt & 0x9F) == 0x9E && _n9++ < 12)
                  fprintf(stderr, "[BOZ9E] d=%d unit=%d raw=0x%X off=0x%X %ux%u screen=%d subvp=%d rt=%d%c",
                          _d, _u, dr->tex[_u].raw, dr->tex[_u].off, dr->tex[_u].w, dr->tex[_u].h,
                          (s_screen_copy && dr->tex[_u].w == s_d3d.width && dr->tex[_u].h == s_d3d.height),
                          s_subvp_n, off_rt_find(dr->tex[_u].raw), 10); }
            /* Display-sized sampler source -> the rendered frame. */
            /* BoZ: a display-sized source that IS one of our offscreen RTs
             * (its final composite samples RT 0x4321100) must read that RT, not
             * last frame's backbuffer -- the copy left every frame clear-navy. */
            /* Only a texture that IS one of the game's display buffers stands for "the screen".
             * Any 1280x720 texture used to qualify, so full-screen flash / fade / impact
             * overlays were drawn with last frame's picture instead of their own image: a
             * one-frame darkened copy of the previous frame, or effect shapes filled with it.
             * SCREEN_AS_TEX_ANY=1 = old. */
            { static int any = -1; if (any < 0) any = getenv("SCREEN_AS_TEX_ANY") ? 1 : 0;
              extern int cellGcmOffsetIsDisplay(u32 offset);
              if (!any && dr->tex[_u].set && s_screen_copy &&
                  dr->tex[_u].w == s_d3d.width && dr->tex[_u].h == s_d3d.height &&
                  off_rt_find(dr->tex[_u].raw) < 0 && !cellGcmOffsetIsDisplay(dr->tex[_u].raw)) {
                  static u32 n_keep; static double t0; n_keep++;
                  const double t = perf_now();
                  if (t - t0 >= 1.0) { if (t0 > 0.0 && getenv("SCREENTEX_DBG"))
                      fprintf(stderr, "[SCREENTEX] %u display-size textures kept as their own image (not a display buffer)%c", n_keep, 10);
                      n_keep = 0; t0 = t; }
                  goto not_screen; } }
            if (dr->tex[_u].set && s_screen_copy &&
                dr->tex[_u].w == s_d3d.width && dr->tex[_u].h == s_d3d.height &&
                off_rt_find(dr->tex[_u].raw) < 0) {
                static int en = -1;
                if (en < 0) { const char* e = getenv("SCREEN_AS_TEX"); en = e ? atoi(e) : 1; }
                if (en) {
                    { static int _n = 0; if (_n++ < 3)
                        fprintf(stderr, "[SCREENTEX] bound frame copy at unit %d for"
                                        " fp=0x%X (%ux%u)%c", _u, dr->fp_addr,
                                dr->tex[_u].w, dr->tex[_u].h, 10); }
                    srv_write(wslot, s_screen_copy, DXGI_FORMAT_R8G8B8A8_UNORM,
                              D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING);
                    continue;
                }
            }
            not_screen: ;
            /* A sampler whose guest buffer was never written, at the size of a
             * reduced-viewport pass we captured: that pass IS its producer. */
            if (dr->tex[_u].set && dr->tex[_u].off && s_subvp_n) {
                int hit = -1;
                for (int i = 0; i < s_subvp_n; i++)
                    if (s_subvp[i].res && s_subvp[i].w == dr->tex[_u].w &&
                        s_subvp[i].h == dr->tex[_u].h) { hit = i; break; }
                if (hit >= 0) {
                    extern uint8_t* vm_base;
                    u32 nz = 0, sz = dr->tex[_u].w * dr->tex[_u].h * 4u;
                    for (u32 i5 = 0; i5 < sz && i5 < 0x20000u; i5 += 997)
                        if (vm_base[dr->tex[_u].off + i5]) { nz = 1; break; }
                    if (!nz) {
                        { static int _n = 0; if (getenv("SUBVP_DBG") && _n++ < 8)
                            fprintf(stderr, "[SUBVP] unit %d fp=0x%X <- captured %ux%u%c",
                                    _u, dr->fp_addr, dr->tex[_u].w, dr->tex[_u].h, 10); }
                        srv_write(wslot, s_subvp[hit].res, DXGI_FORMAT_R8G8B8A8_UNORM,
                                  D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING);
                        continue;
                    }
                }
            }
            if (dr->tex[_u].set && zeta_tex_on() && (dr->tex[_u].fmt & 0x9Fu) == 0x85u) {
                int zi = zeta_find(dr->tex[_u].raw & ~3u);
                if (zi >= 0) {
                    dr->tex_zeta[_u] = zi + 1;
                    srv_write(wslot, s_zeta[zi].res, DXGI_FORMAT_R24_UNORM_X8_TYPELESS,
                              D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING);
                    { static int _n = 0; static int zd = -1; if (zd < 0) zd = getenv("ZETADBG") ? 1 : 0;
                      static u32 seen[128]; static int ns = 0;
                      u32 sig = dr->fp_addr ^ ((u32)_u << 28) ^ (s_zeta[zi].off >> 4) ^ (dr->tex[_u].ctrl1 << 12);
                      int f = 0; for (int i = 0; i < ns; i++) if (seen[i] == sig) f = 1;
                      if ((zd && !f && ns < 128) || (!zd && _n++ < 6)) { if (ns < 128) seen[ns++] = sig;
                        fprintf(stderr, "[ZETATEX] unit %d fp=0x%X reads depth surface 0x%X (%ux%u) ctrl1=0x%X d3dmap=0x%X tex %ux%u rt=0x%X zeta=0x%X%c",
                                _u, dr->fp_addr, s_zeta[zi].off, s_zeta[zi].w, s_zeta[zi].h,
                                dr->tex[_u].ctrl1, rsx_remap_to_d3d(dr->tex[_u].ctrl1, 0x85),
                                dr->tex[_u].w, dr->tex[_u].h, dr->rt_off, dr->zeta, 10); } }
                    continue;
                }
            }
            if (dr->tex[_u].set) {
                int rt = tex_rt_find(dr->tex[_u].raw, dr->tex[_u].w, dr->tex[_u].h);
                if (rtdbg_on()) {
                    if (rt >= 0) rt_hist_note(dr->tex[_u].raw);
                    else if (rt_hist_recent(dr->tex[_u].raw)) {
                        static int n = 0; if (n++ < 500)
                            fprintf(stderr, "[RTDBG] frame %llu draw %d unit %d: texture %X %ux%u was a render target, now read from guest memory%c",
                                    (unsigned long long)s_d3d.frame_count, (int)_d, _u, dr->tex[_u].raw,
                                    dr->tex[_u].w, dr->tex[_u].h, 10);
                    }
                }
                if (rt >= 0) {
                    dr->tex_rt[_u] = rt;
                    srv_write(wslot, s_d3d.off_rt[rt].res, (DXGI_FORMAT)s_d3d.off_rt[rt].dxgi,
                              D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING);
                    continue;
                }
                u32 _bf = dr->tex[_u].fmt & 0x9F;
                { static int _n9b = 0; if (getenv("BOZ_9E") && _bf == 0x9E && _n9b++ < 6)
                    fprintf(stderr, "[BOZ9E] reached upload filter off=0x%X%c", dr->tex[_u].off, 10); }
                if (dr->tex[_u].off &&
                    (_bf == 0x81 || _bf == 0x85 || _bf == 0x8B || _bf == 0x9E /* BoZ: D8R8G8B8 movie */ ||
                     (_bf >= 0x86 && _bf <= 0x88))) {
                    double _tt = perf_on() ? perf_now() : 0.0;
                    int _cube = dr->tex[_u].cube && (dr_cube_mask(dr) & (1u << _u));
                    /* TEXRACE=1: count textures whose bytes changed between the
                     * draw being recorded and the frame being replayed -- the
                     * game reused the memory before we read it. */
                    if (dr->tex[_u].rcs) {
                        static u32 tr_n = 0, tr_bad = 0; static u64 tr_f = 0;
                        u32 now_cs = tex_src_csum(dr->tex[_u].off, dr->tex[_u].w, dr->tex[_u].h, dr->tex[_u].fmt);
                        tr_n++; if (now_cs != dr->tex[_u].rcs) { tr_bad++;
                            static int tn = 0; if (tn++ < 2000)
                                fprintf(stderr, "[TEXRACE] frame %llu draw %u unit %d: texture %X %ux%u changed after recording%c",
                                        (unsigned long long)s_d3d.frame_count, (unsigned)(dr - s_d3d.draws), _u,
                                        dr->tex[_u].raw, dr->tex[_u].w, dr->tex[_u].h, 10); }
                        if (s_d3d.frame_count >= tr_f + 60) { tr_f = s_d3d.frame_count;
                            fprintf(stderr, "[TEXRACE] frame %llu: %u of %u texture binds changed after recording%c",
                                    (unsigned long long)s_d3d.frame_count, tr_bad, tr_n, 10);
                            tr_n = 0; tr_bad = 0; }
                    }
                    int ts = vp_upload_tex_slot(dr->tex[_u].off, dr->tex[_u].w,
                                                dr->tex[_u].h, dr->tex[_u].fmt,
                                                _cube, dr->tex[_u].mips);
                    if (perf_on()) { s_perf_tex += perf_now() - _tt; s_perf_ntex++;
                        s_perf_texbytes += (u64)dr->tex[_u].w * dr->tex[_u].h * 4u; }
                    { static int _n9c = 0; if (_bf == 0x9E && getenv("BOZ_9E") && _n9c++ < 8) {   /* BoZ debug */
                        extern uint8_t* vm_base; u32 nz = 0, tot = 0, o = dr->tex[_u].off;
                        for (u32 i = 0; i < 2048u * 1024u * 4u; i += 4099) { tot++; if (vm_base[o + i]) nz++; }
                        fprintf(stderr, "[BOZ9E] upload ts=%d rt_off=0x%X %ux%u fp=0x%X verts=%u blend=%d cmask=0x%X nz=%u/%u px0=%02X%02X%02X%02X%c",
                                ts, dr->rt_off, dr->rt_w, dr->rt_h, dr->fp_addr, dr->vertex_count,
                                dr->blend, dr->cmask, nz, tot,
                                vm_base[o + 0x200000], vm_base[o + 0x200001], vm_base[o + 0x200002], vm_base[o + 0x200003], 10); } }
                    /* Both forms of the offset are in hand here; the filters
                     * compare the BOUND one. */
                    if (s_duck_off && dr->tex[_u].off == s_duck_off)
                        s_duck_raw = dr->tex[_u].raw;
                    if (ts >= 0) {
                        DXGI_FORMAT sf =
                            (_bf == 0x85 || _bf == 0x9E) ? DXGI_FORMAT_R8G8B8A8_UNORM :
                            (_bf == 0x8B) ? DXGI_FORMAT_R8G8_UNORM :
                            (_bf == 0x86) ? DXGI_FORMAT_BC1_UNORM :
                            (_bf == 0x87) ? DXGI_FORMAT_BC2_UNORM :
                            (_bf == 0x88) ? DXGI_FORMAT_BC3_UNORM :
                                            DXGI_FORMAT_R8_UNORM;
                        srv_write_ex(wslot, s_d3d.vp_tex[ts].res, sf,
                                  (_bf == 0x81) ? 0x1000
                                                : rsx_remap_to_d3d(dr->tex[_u].ctrl1, _bf == 0x9E ? 0x85 : _bf),
                                  _cube);
                        continue;
                    }
                }
            }
            /* TEX_BINDDBG=<N>: a unit that ends up with a NULL SRV. The draw is
             * still recorded, lit and transformed -- it just samples nothing,
             * which renders as a solid black object. */
            { static int cap = -1, n = 0;
              if (cap < 0) { const char* e = getenv("TEX_BINDDBG"); cap = e ? atoi(e) : 0; }
              if (cap && n < cap && dr->tex[_u].set) { n++;
                fprintf(stderr, "[TEXBIND] frame %llu draw %d rt=%X n=%u null SRV unit=%d raw=0x%X off=0x%X %ux%u fmt=0x%02X%c",
                        (unsigned long long)s_d3d.frame_count, (int)_d, dr->rt_off, dr->indexed ? dr->index_count : dr->vertex_count,
                        _u, dr->tex[_u].raw, dr->tex[_u].off, dr->tex[_u].w,
                        dr->tex[_u].h, dr->tex[_u].fmt, 10); } }
            srv_write(wslot, NULL, DXGI_FORMAT_R8G8B8A8_UNORM,
                      D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING);
        }
        if (perf_on()) s_perf_srv += perf_now() - _sv0;
        double _ps0 = perf_on() ? perf_now() : 0.0;
        /* VTXRACE=1: index / vertex bytes changed between the draw being recorded and the frame
         * being rendered (only matters if something reads them late; logged per draw). */
        if (!s_ip_replay && (dr->vr_len[0] || dr->vr_len[1])) {
            extern uint8_t* vm_base;
            for (int k = 0; k < 2; k++)
                if (dr->vr_len[k] && tex_csum(vm_base + dr->vr_ea[k], dr->vr_len[k]) != dr->vr_cs[k]) {
                    static int n = 0; if (n++ < 4000) {
                        const u8* h0 = s_vr_head[(unsigned)(dr - s_d3d.draws) % MAX_DRAWS]; const u8* h1 = vm_base + dr->vr_ea[k];
                        float f0[3], f1[3];
                        for (int q = 0; q < 3; q++) { u32 a = ((u32)h0[q*4] << 24) | ((u32)h0[q*4+1] << 16) | ((u32)h0[q*4+2] << 8) | h0[q*4+3];
                                                      u32 b = ((u32)h1[q*4] << 24) | ((u32)h1[q*4+1] << 16) | ((u32)h1[q*4+2] << 8) | h1[q*4+3];
                                                      memcpy(&f0[q], &a, 4); memcpy(&f1[q], &b, 4); }
                        fprintf(stderr, "[VTXRACE] frame %llu draw %u: %s bytes changed after recording (%u B, rt=%X, %s n=%u) v0 then (%g %g %g) now (%g %g %g)%c",
                                (unsigned long long)s_d3d.frame_count, (unsigned)(dr - s_d3d.draws),
                                k ? "vertex" : "index", dr->vr_len[k], dr->rt_off, dr->indexed ? "indexed" : "arrays",
                                dr->indexed ? dr->index_count : dr->vertex_count,
                                (double)f0[0], (double)f0[1], (double)f0[2], (double)f1[0], (double)f1[1], (double)f1[2], 10); }
                }
        }
        s_fp_cur = fp_snap_ptr(dr);
        /* FP_SNAP_DBG=1: count draws whose program in guest memory no longer matches the
         * copy taken when the draw was issued (each one would have used the wrong shader). */
        { static int dbg = -1; if (dbg < 0) dbg = getenv("FP_SNAP_DBG") ? 1 : 0;
          if (dbg && s_fp_cur && !s_ip_replay) {
              extern uint8_t* vm_base; extern u32 cellGcmResolveLocated(int local, u32 offset);
              static u32 n_chk, n_bad; static double t0;
              const u32 lo = cellGcmResolveLocated((dr->fp_addr & 0x3u) == 1, dr->fp_addr & ~0x3u);
              n_chk++;
              if (lo == 0xFFFFFFFFu || rsx_fp_code_hash(vm_base + lo, 4096) != rsx_fp_code_hash(s_fp_cur, 4096)) n_bad++;
              const double t = perf_now();
              if (t - t0 >= 1.0) {
                  if (t0 > 0.0) fprintf(stderr, "[FPSNAP] %u draws checked, %u had a different program in memory by render time (%u copies, arena full %u)%c",
                                        n_chk, n_bad, g_fp_snap_new, g_fp_snap_full, 10);
                  n_chk = n_bad = 0; g_fp_snap_new = g_fp_snap_full = 0; t0 = t;
              } } }
        if (dr->fp_addr) vp_get_fp_pso(dr->vs_idx, dr->fp_addr, dr->blend_key,
                                       dr_num_rts(dr),
                                       dr->rt_off ? rsx_surface_dxgi(dr->rt_fmt)
                                                  : DXGI_FORMAT_R8G8B8A8_UNORM,
                                       dr->fp_exp32, dr->cmask, dr->cull, dr_cube_mask(dr),
                                       dr->stencil);
        s_fp_cur = NULL;
        if (perf_on()) s_perf_pso += perf_now() - _ps0;
    }

    /* Transition render target to RENDER_TARGET state */
    D3D12_RESOURCE_BARRIER barrier = {0};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = s_d3d.render_targets[fi];
    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    s_d3d.cmd_list->lpVtbl->ResourceBarrier(s_d3d.cmd_list, 1, &barrier);

    /* Get RTV handle for current frame */
    D3D12_CPU_DESCRIPTOR_HANDLE rtv_handle;
    s_d3d.rtv_heap->lpVtbl->GetCPUDescriptorHandleForHeapStart(s_d3d.rtv_heap, &rtv_handle);
    rtv_handle.ptr += fi * s_d3d.rtv_descriptor_size;

    /* Get DSV handle (single depth buffer shared across frames) */
    D3D12_CPU_DESCRIPTOR_HANDLE dsv_handle;
    s_d3d.dsv_heap->lpVtbl->GetCPUDescriptorHandleForHeapStart(s_d3d.dsv_heap, &dsv_handle);

    if (perf_on()) s_perf_pre += perf_now() - _pre0;
    /* Set render target + depth */
    s_d3d.cmd_list->lpVtbl->OMSetRenderTargets(s_d3d.cmd_list, 1, &rtv_handle, FALSE, &dsv_handle);

    /* Clear color and depth */
    s_d3d.cmd_list->lpVtbl->ClearRenderTargetView(
        s_d3d.cmd_list, rtv_handle, s_d3d.clear_color, 0, NULL);
    s_d3d.cmd_list->lpVtbl->ClearDepthStencilView(
        s_d3d.cmd_list, dsv_handle,
        D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL,
        1.0f, 0, 0, NULL);

    /* Set viewport and scissor */
    D3D12_VIEWPORT viewport = {0, 0, (float)S_PW, (float)S_PH, 0.0f, 1.0f};
    D3D12_RECT scissor = {0, 0, (LONG)S_PW, (LONG)S_PH};
    s_d3d.cmd_list->lpVtbl->RSSetViewports(s_d3d.cmd_list, 1, &viewport);
    s_d3d.cmd_list->lpVtbl->RSSetScissorRects(s_d3d.cmd_list, 1, &scissor);

    /* Bind pipeline state and push MVP if anything to draw */
    if (s_d3d.pipeline_ready && s_d3d.draw_count > 0) {
        s_d3d.cmd_list->lpVtbl->SetGraphicsRootSignature(s_d3d.cmd_list, s_d3d.root_signature);
        s_d3d.cmd_list->lpVtbl->IASetVertexBuffers(s_d3d.cmd_list, 0, 1, &s_d3d.vb_view);

        /* Make the atlas SRV heap current and bind its table (t0) for textured
         * draws. Safe to set even if no draw is textured. */
        if (s_d3d.tex_ready && s_d3d.srv_heap) {
            ID3D12DescriptorHeap* heaps[] = { s_d3d.srv_heap };
            s_d3d.cmd_list->lpVtbl->SetDescriptorHeaps(s_d3d.cmd_list, 1, heaps);
            D3D12_GPU_DESCRIPTOR_HANDLE gh;
            s_d3d.srv_heap->lpVtbl->GetGPUDescriptorHandleForHeapStart(s_d3d.srv_heap, &gh);
            s_d3d.cmd_list->lpVtbl->SetGraphicsRootDescriptorTable(s_d3d.cmd_list, 1, gh);
        }

        /* Push the MVP matrix from RSX vertex constants slots 0..3.
         * If the game hasn't written any constants (e.g. placeholder data
         * already in clip space), fall back to identity. */
        float mvp[16];
        const rsx_state* st = s_d3d.current_rsx_state;
        int have_mvp = 0;
        if (st) {
            for (u32 r = 0; r < 4; r++) {
                for (u32 c = 0; c < 4; c++) {
                    float v = st->vertex_constants[r][c];
                    mvp[r * 4 + c] = v;
                    if (v != 0.0f) have_mvp = 1;
                }
            }
        }
        if (!have_mvp) {
            memset(mvp, 0, sizeof(mvp));
            mvp[0] = mvp[5] = mvp[10] = mvp[15] = 1.0f; /* identity */
        }
        s_d3d.cmd_list->lpVtbl->SetGraphicsRoot32BitConstants(
            s_d3d.cmd_list, 0 /*root param 0*/, 16, mvp, 0);

        /* D3D12_IQ=1: dump exactly what the GPU is about to see -- the MVP root
         * constants and the first uploaded host vertices. The legacy path draws
         * with no validation errors yet produces zero pixels, so the geometry
         * must be degenerate/off-screen post-VS. */
        { static int _vd = -1;
          if (_vd < 0) { const char* e = getenv("D3D12_IQ"); _vd = e ? 1 : 0; }
          static int _n = 0;
          if (_vd && _n < 3) {
            _n++;
            fprintf(stderr, "[D3D12-DBG] have_mvp=%d draw_count=%u vb_offset=%u\n",
                    have_mvp, s_d3d.draw_count, s_d3d.vb_offset);
            fprintf(stderr, "[D3D12-DBG] mvp rows: [%.2f %.2f %.2f %.2f][%.2f %.2f %.2f %.2f]"
                            "[%.2f %.2f %.2f %.2f][%.2f %.2f %.2f %.2f]\n",
                    mvp[0],mvp[1],mvp[2],mvp[3], mvp[4],mvp[5],mvp[6],mvp[7],
                    mvp[8],mvp[9],mvp[10],mvp[11], mvp[12],mvp[13],mvp[14],mvp[15]);
            if (s_d3d.vb_mapped) {
                /* host vertex = 9 floats (pos3 + col4 + uv2), VERTEX_STRIDE=36 */
                const float* bv = (const float*)s_d3d.vb_mapped;
                for (int k = 0; k < 3; k++) {
                    const float* v = bv + k * 9;
                    fprintf(stderr, "[D3D12-DBG]  hostvert[%d] pos=(%.3f,%.3f,%.3f) col=(%.2f,%.2f,%.2f,%.2f)\n",
                            k, v[0], v[1], v[2], v[3], v[4], v[5], v[6]);
                }
            }
            for (u32 d = 0; d < s_d3d.draw_count && d < 3; d++) {
                const D3D12DrawRecord* dr = &s_d3d.draws[d];
                fprintf(stderr, "[D3D12-DBG]  draw[%u] is_vp=%d is_clear=%d topo=%u cnt=%u vbofs=%u startv=%u rt=%u\n",
                        d, dr->is_vp, dr->is_clear, dr->topology, dr->vertex_count,
                        dr->vb_byte_offset, dr->vb_byte_offset / VERTEX_STRIDE, dr->rt_off);
            }
            fflush(stderr);
          } }

        /* Replay each recorded draw with its own primitive topology and
         * the matching PSO class (triangle / line / point). The PSO class
         * must match the topology or D3D12 rejects the draw. */
        u32 last_topo = 0xFFFFFFFFu;
        ID3D12PipelineState* last_pso = NULL;
        u32 draws = s_d3d.draw_count;
        if (draws > MAX_DRAWS) draws = MAX_DRAWS;
        for (u32 d = 0; d < draws; d++) {
            const D3D12DrawRecord* dr = &s_d3d.draws[d];
            if (dr->is_vp) continue; /* drawn by the VP pass below */

            /* Select PSO: textured triangles (dbgfont) use the atlas PSO;
             * otherwise pick by topology class. */
            ID3D12PipelineState* target_pso = s_d3d.pipeline_state; /* default triangle */
            if (dr->textured && s_d3d.tex_ready && s_d3d.pipeline_state_tex) {
                target_pso = s_d3d.pipeline_state_tex;
            } else if (dr->topology == RSX_TOPOLOGY_POINTS) {
                target_pso = s_d3d.pipeline_state_points
                             ? s_d3d.pipeline_state_points : s_d3d.pipeline_state;
            } else if (dr->topology == RSX_TOPOLOGY_LINES ||
                       dr->topology == RSX_TOPOLOGY_LINE_STRIP) {
                target_pso = s_d3d.pipeline_state_lines
                             ? s_d3d.pipeline_state_lines : s_d3d.pipeline_state;
            }
            if (target_pso != last_pso) {
                s_d3d.cmd_list->lpVtbl->SetPipelineState(s_d3d.cmd_list, target_pso);
                last_pso = target_pso;
            }
            if (dr->topology != last_topo) {
                s_d3d.cmd_list->lpVtbl->IASetPrimitiveTopology(s_d3d.cmd_list, topo_to_d3d(dr->topology));
                last_topo = dr->topology;
            }
            u32 start_vert = dr->vb_byte_offset / VERTEX_STRIDE;
            s_d3d.cmd_list->lpVtbl->DrawInstanced(
                s_d3d.cmd_list, dr->vertex_count, 1, start_vert, 0);
        }
    }

    s_ip_rt1 = perf_now();
    if (s_ip_replay) g_ip_setup_ms += (s_ip_rt1 - s_ip_rt0) * 1000.0;
    /* VP pass: real decompiled vertex program + atlas alpha-test PS. Feeds raw
     * float4 attrib0 from vp_vb and the vp_c[] constant bank. */
    if (s_d3d.vp_ready && s_d3d.draw_count > 0) {
        int any = 0;
        for (u32 d = 0; d < s_d3d.draw_count && d < MAX_DRAWS; d++)
            if (s_d3d.draws[d].is_vp) { any = 1; break; }
        /* Textured geometry (dbgfont atlas) uses the sampling PS; untextured 3D
         * (vkcube) uses the colour-only PS. Fall back to whichever exists. */
        ID3D12PipelineState* vpso =
            (s_d3d.tex_ready && s_d3d.pipeline_state_vp) ? s_d3d.pipeline_state_vp
                                                         : s_d3d.pipeline_state_vp_color;
        if (!vpso) vpso = s_d3d.pipeline_state_vp;
        { static int cap = -1, n = 0;
          if (cap < 0) { const char* e = getenv("VP_SUBMIT"); cap = e ? atoi(e) : 0; }
          if (cap && n < cap) { n++;
            u32 nvp = 0, nclr = 0;
            for (u32 d2 = 0; d2 < s_d3d.draw_count && d2 < MAX_DRAWS; d2++) {
                if (s_d3d.draws[d2].is_vp)    nvp++;
                if (s_d3d.draws[d2].is_clear) nclr++;
            }
            fprintf(stderr, "[VPPASS] records=%u is_vp=%u clears=%u any=%d vpso=%p rootsig=%p\n",
                    s_d3d.draw_count, nvp, nclr, any,
                    (void*)vpso, (void*)s_d3d.vp_root_sig); } }
        if (any && vpso) {
            if (!s_ip_replay) vm_copy_frame();   /* VTX_GPU_MIRROR: this frame's vertex data -> video memory */
            const int vm = s_vm_state == 1 && s_vm_ok[s_d3d.vp_parity & 1] && !boz_ab_off("mirror");   /* AB phase A = upload heaps */
            s_d3d.cmd_list->lpVtbl->SetGraphicsRootSignature(s_d3d.cmd_list, s_d3d.vp_root_sig);
            s_d3d.cmd_list->lpVtbl->SetPipelineState(s_d3d.cmd_list, vpso);
            s_d3d.cmd_list->lpVtbl->IASetPrimitiveTopology(s_d3d.cmd_list, D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            s_d3d.cmd_list->lpVtbl->SetGraphicsRootConstantBufferView(s_d3d.cmd_list, 0,
                s_d3d.vp_cb->lpVtbl->GetGPUVirtualAddress(s_d3d.vp_cb));
            if (s_d3d.vp_raw)
                s_d3d.cmd_list->lpVtbl->SetGraphicsRootShaderResourceView(s_d3d.cmd_list, 4,
                    vm ? s_vm_raw->lpVtbl->GetGPUVirtualAddress(s_vm_raw)
                       : s_d3d.vp_raw->lpVtbl->GetGPUVirtualAddress(s_d3d.vp_raw));
            ID3D12DescriptorHeap* heaps[] = { s_d3d.srv_heap, s_d3d.samp_heap };
            s_d3d.cmd_list->lpVtbl->SetDescriptorHeaps(s_d3d.cmd_list, s_d3d.samp_heap ? 2 : 1, heaps);
            D3D12_GPU_DESCRIPTOR_HANDLE gh;
            s_d3d.srv_heap->lpVtbl->GetGPUDescriptorHandleForHeapStart(s_d3d.srv_heap, &gh);
            s_d3d.cmd_list->lpVtbl->SetGraphicsRootDescriptorTable(s_d3d.cmd_list, 1, gh);
            D3D12_GPU_DESCRIPTOR_HANDLE samp_base = {0};
            if (s_d3d.samp_heap)
                s_d3d.samp_heap->lpVtbl->GetGPUDescriptorHandleForHeapStart(s_d3d.samp_heap, &samp_base);
            D3D12_VERTEX_BUFFER_VIEW vbv;
            vbv.BufferLocation = s_d3d.vp_vb->lpVtbl->GetGPUVirtualAddress(s_d3d.vp_vb)
                               + (u64)s_d3d.vp_parity * VP_MAXV * 256;
            vbv.SizeInBytes    = VP_MAXV * 256;
            vbv.StrideInBytes  = 256;   /* 16 float4 attrib slots */
            s_d3d.cmd_list->lpVtbl->IASetVertexBuffers(s_d3d.cmd_list, 0, 1, &vbv);
            /* VTX_GPU_MIRROR: raw draws read nothing from their slots; a small buffer in video memory stands in */
            D3D12_VERTEX_BUFFER_VIEW vbv_dummy = vbv; int vb_dummy_bound = 0;
            if (vm) { vbv_dummy.BufferLocation = s_vm_dummy->lpVtbl->GetGPUVirtualAddress(s_vm_dummy);
                      vbv_dummy.SizeInBytes = VM_DUMMY_VERTS * 256u; }
            if (s_d3d.vp_ib) {
                D3D12_INDEX_BUFFER_VIEW ibv;
                ibv.BufferLocation = (vm ? s_vm_ib->lpVtbl->GetGPUVirtualAddress(s_vm_ib)
                                         : s_d3d.vp_ib->lpVtbl->GetGPUVirtualAddress(s_d3d.vp_ib))
                                   + (u64)s_d3d.vp_parity * VP_IB_MAX * 4u;
                ibv.SizeInBytes = VP_IB_MAX * 4u;
                ibv.Format = DXGI_FORMAT_R32_UINT;
                s_d3d.cmd_list->lpVtbl->IASetIndexBuffer(s_d3d.cmd_list, &ibv);
            }
            D3D12_GPU_DESCRIPTOR_HANDLE gh_base;
            s_d3d.srv_heap->lpVtbl->GetGPUDescriptorHandleForHeapStart(s_d3d.srv_heap, &gh_base);
            int cur_rt = -1;                       /* target A: -1 = backbuffer */
            float vp_last_w = 0, vp_last_h = 0;    /* for DRAWARGS */
            /* DRAW_STATE_SHADOW (2026-11-15, default on; =0 old): the per-draw pipeline, viewport, scissor and the
             * two descriptor tables are only set when they differ from the previous draw's. Every draw set all of
             * them (in-between frames too): ~9 command-list calls per draw, the driver's share of the renderer
             * thread was ~28 % in a story fight (RESUME 39). The render-target switch below resets the viewport
             * shadow (it sets its own). */
            static int st_sh = -1; if (st_sh < 0) { const char* e = getenv("DRAW_STATE_SHADOW"); st_sh = !(e && *e == '0'); }   /* default on since 2026-11-16 (RESUME 41) */
            ID3D12PipelineState* sh_pso = vpso;
            D3D12_VIEWPORT sh_vp; D3D12_RECT sh_sc; int sh_vp_ok = 0;
            u64 sh_t1 = 0, sh_t3 = 0;
            /* Offscreen targets colour-cleared so far in this frame. An in-between (replay)
             * frame skips draws into targets that were NOT cleared first: those carry content
             * from frame to frame (auto-exposure, motion trails, afterimages, accumulation),
             * and drawing them again would apply the effect a second time -- a one-frame
             * brightness blink or a smeared streak. They keep the real frame's result. */
            static unsigned char rt_cleared[MAX_OFF_RTS];
            memset(rt_cleared, 0, sizeof rt_cleared);
            static int keep_persist = -1;
            if (keep_persist < 0) keep_persist = getenv("INTERP_REDRAW_ALL") ? 0 : 1;
            float dvp_x = 0, dvp_y = 0, dvp_w = 0, dvp_h = 0;  /* per-draw, for DRAWARGS */
            int cur_m[3] = {-1, -1, -1};           /* MRT B/C/D: -1 = unbound   */
            double _rec0 = perf_on() ? perf_now() : 0.0;
            int seen_small_vp = 0, captured = 0;
            D3D12_CPU_DESCRIPTOR_HANDLE dsv_cur = dsv_handle;  /* this record's depth surface */
            int zeta_dirty = 0;
            /* IP_SHADOW_REUSE=1 (2026-11-14, test): in-between frames keep the real frame's shadow atlas (depth-only
             * pass into a target at least twice as wide as tall, BoZ: 3072x1024) instead of drawing it again: ~1/3 of
             * an in-between frame's GPU time in a heavy fight (GPU_PASSES). Shadows then move at 30 Hz. AB_LIVE aware. */
            static int sh_reuse = -1; if (sh_reuse < 0) { const char* e = getenv("IP_SHADOW_REUSE"); sh_reuse = (e && e[0] == '1'); }
            const int sh_skip = s_ip_replay && sh_reuse && boz_ab_phase() != 0;
            for (u32 d = 0; d < s_d3d.draw_count && d < MAX_DRAWS; d++) {
                const D3D12DrawRecord* dr = &s_d3d.draws[d];
                if (!dr->is_vp) continue;
                if (sh_skip && (dr->rt_off & 0x80000000u) && dr->rt_w >= 2u * dr->rt_h && dr->rt_h) { g_ip_shadow_kept++; continue; }
                { for (int _u = 0; _u < D3D_TEX_UNITS; _u++)
                      if (dr->tex_zeta[_u] > 0) zeta_state(dr->tex_zeta[_u] - 1, 1);
                  int fr = 0;
                  int zs = zeta_get(dr->zeta, dr->rt_w, dr->rt_h, &fr);
                  D3D12_CPU_DESCRIPTOR_HANDLE zd = dsv_handle;
                  if (zs >= 0) {
                      int writes = dr->is_clear ? (int)(dr->clr_flags & 3u)
                                 : (int)(((dr->cull >> 9) & 1u) ||
                                         ((dr->stencil & 1u) && (dr->stencil >> 24)));
                      if (fr) {
                          zeta_state(zs, 0);
                          s_d3d.cmd_list->lpVtbl->ClearDepthStencilView(s_d3d.cmd_list,
                              zeta_handle(zs, 0), D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL,
                              1.0f, 0, 0, NULL);
                      }
                      int ro = 0;
                      if (s_zeta[zs].rd) { if (writes) zeta_state(zs, 0); else ro = 1; }
                      zd = zeta_handle(zs, ro);
                  }
                  if (zd.ptr != dsv_cur.ptr) { dsv_cur = zd; zeta_dirty = 1; } }
                /* Depth/stencil-only clear: just the depth buffer, in order; no
                 * colour target is bound or created for it. */
                if (dr->is_clear && !(dr->clr_flags & 0xF0u)) {
                    D3D12_CLEAR_FLAGS cf = (D3D12_CLEAR_FLAGS)(
                        ((dr->clr_flags & 1u) ? D3D12_CLEAR_FLAG_DEPTH : 0) |
                        ((dr->clr_flags & 2u) ? D3D12_CLEAR_FLAG_STENCIL : 0));
                    float zd = dr->clr_depth;
                    if (!(zd >= 0.0f && zd <= 1.0f)) zd = 1.0f;
                    { D3D12_RECT cr; const UINT nr = clr_rect(dr, &cr);
                      if (cf) s_d3d.cmd_list->lpVtbl->ClearDepthStencilView(s_d3d.cmd_list, dsv_cur, cf,
                                zd, (UINT8)dr->clr_stencil, nr, nr ? &cr : NULL); }
                    /* A depth clear starts its surface afresh too (the scene and the shadow map are
                     * cleared depth-only: the sky / the dummy colour covers the rest). Without this
                     * an in-between frame cleared the depth and then skipped every draw that
                     * refills it: empty shadows, effects no longer hidden behind the stage. */
                    { int _c = dr->rt_off ? off_rt_find(dr->rt_off) : -1; if (_c >= 0) rt_cleared[_c] = 1; }
                    continue;
                }
                /* The reduced-viewport passes (this title's reflection, drawn
                 * into a region of the same target) finish here -- snapshot
                 * before the full-screen scene overwrites them. */
                if (!dr->is_clear) {
                    if (dr->vp_w && dr->vp_w < s_d3d.width) {
                        seen_small_vp = 1;
                        subvp_note(dr->vp_x, dr->vp_y, dr->vp_w, dr->vp_h);
                    }
                    else if (seen_small_vp && !captured &&
                             dr->vp_w == s_d3d.width && dr->rt_off == 0) {
                        captured = 1;
                        screen_copy_capture(fi);
                        subvp_capture(fi);
                        s_d3d.cmd_list->lpVtbl->OMSetRenderTargets(
                            s_d3d.cmd_list, 1, &rtv_handle, FALSE, &dsv_cur);
                    }
                }
                /* Ordered GPU copy between offscreen RTs (an NV3089 blit of a
                 * GPU-only surface: BoZ's MSAA resolve). Afterwards force the
                 * next draw to rebind its targets. */
                if (dr->is_copy) {
                    int cs = off_rt_find(dr->cp_src_off), ct = off_rt_find(dr->cp_dst_off);
                    if (cs >= 0 && ct >= 0 && cs != ct) {
                        /* a copy refills the target like a clear does: what is drawn on top of it
                         * afterwards (ground overlays, effects on the resolved scene) must be drawn
                         * again in in-between frames too, or it blinks out at high fps */
                        rt_cleared[ct] = 1;
                        off_rt_transition(cs, D3D12_RESOURCE_STATE_COPY_SOURCE);
                        off_rt_transition(ct, D3D12_RESOURCE_STATE_COPY_DEST);
                        D3D12_TEXTURE_COPY_LOCATION cdl = {0}, csl = {0};
                        cdl.pResource = s_d3d.off_rt[ct].res;
                        cdl.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                        csl.pResource = s_d3d.off_rt[cs].res;
                        csl.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                        /* guest rects -> GPU pixels (render scale), kept inside both targets */
                        u32 bl = SC(dr->cp_sx), bt = SC(dr->cp_sy);
                        u32 br = SC(dr->cp_sx + dr->cp_w), bb2 = SC(dr->cp_sy + dr->cp_h);
                        const u32 dxp = SC(dr->cp_dx), dyp = SC(dr->cp_dy);
                        const u32 sW = s_d3d.off_rt[cs].pw, sH = s_d3d.off_rt[cs].ph;   /* real sizes */
                        const u32 dW = s_d3d.off_rt[ct].pw, dH = s_d3d.off_rt[ct].ph;
                        if (br > sW) br = sW;
                        if (bb2 > sH) bb2 = sH;
                        if (dxp + (br - bl) > dW) br = bl + (dW > dxp ? dW - dxp : 0);
                        if (dyp + (bb2 - bt) > dH) bb2 = bt + (dH > dyp ? dH - dyp : 0);
                        D3D12_BOX bx = { bl, bt, 0, br, bb2, 1 };
                        if (br > bl && bb2 > bt)
                            s_d3d.cmd_list->lpVtbl->CopyTextureRegion(s_d3d.cmd_list, &cdl,
                                dxp, dyp, 0, &csl, &bx);
                        cur_rt = -2;   /* not -1 (backbuffer): forces a rebind */
                    }
                    continue;
                }
                /* Render-to-texture: retarget when this op's surfaces differ.
                 * Depth is a single shared buffer, so clear it per switch. */
                int want  = dr->rt_off  ? off_rt_find(dr->rt_off)  : -1;
                /* A surface is fresh this frame once it was cleared (colour or depth), filled by a
                 * copy, or drawn into with blending off (a full overwrite: the depth-resolve and
                 * blur passes start that way). Only a surface whose first draw BLENDS onto what an
                 * earlier frame left there really carries content over, and is kept as it is. */
                if (!dr->is_clear && want >= 0 && !rt_cleared[want] && !dr->blend) rt_cleared[want] = 1;
                if (s_ip_replay && keep_persist && !dr->is_clear && want >= 0 && !rt_cleared[want]) {
                    extern u32 g_ip_kept; g_ip_kept++; continue; }
                /* Remember where geometry actually went: off_rt_find() matches
                 * on offset alone and slots share offsets at different sizes,
                 * so the composite cannot just look the source up by address. */
                if (want >= 0) { s_last_drawn_slot = want; s_last_drawn_off = dr->rt_off; }
                int wantm[3];
                for (int _m = 0; _m < 3; _m++)
                    wantm[_m] = dr->rt_mrt[_m] ? off_rt_find(dr->rt_mrt[_m]) : -1;
                if (want != cur_rt || wantm[0] != cur_m[0] ||
                    wantm[1] != cur_m[1] || wantm[2] != cur_m[2] || zeta_dirty) {
                    zeta_dirty = 0;
                    if (gp_on()) gp_mark(fi, want >= 0 ? dr->rt_off : 0xFFFFFFFEu,
                                         want >= 0 ? (s_d3d.off_rt[want].pw << 16 | (s_d3d.off_rt[want].ph & 0xFFFFu)) : 0u);
                    D3D12_CPU_DESCRIPTOR_HANDLE rh[4];
                    UINT nrt = 1;
                    rh[0] = rtv_handle;
                    D3D12_VIEWPORT vp = {0, 0, (float)S_PW, (float)S_PH, 0.0f, 1.0f};
                    if (want >= 0) {
                        off_rt_transition(want, D3D12_RESOURCE_STATE_RENDER_TARGET);
                        rh[0] = off_rt_rtv(want);
                        vp.Width  = (float)s_d3d.off_rt[want].pw;
                        vp.Height = (float)s_d3d.off_rt[want].ph;
                    }
                    for (int _m = 0; _m < 3 && wantm[_m] >= 0; _m++) {
                        off_rt_transition(wantm[_m], D3D12_RESOURCE_STATE_RENDER_TARGET);
                        rh[nrt++] = off_rt_rtv(wantm[_m]);
                    }
                    D3D12_RECT sc = {0, 0, (LONG)vp.Width, (LONG)vp.Height};
                    vp_last_w = vp.Width; vp_last_h = vp.Height;
                    s_d3d.cmd_list->lpVtbl->OMSetRenderTargets(s_d3d.cmd_list, nrt, rh, FALSE, &dsv_cur);
                    s_d3d.cmd_list->lpVtbl->RSSetViewports(s_d3d.cmd_list, 1, &vp);
                    s_d3d.cmd_list->lpVtbl->RSSetScissorRects(s_d3d.cmd_list, 1, &sc);
                    sh_vp_ok = 0;   /* DRAW_STATE_SHADOW: the next draw sets its own again */
                    { static int rtc = -1; if (rtc < 0) rtc = getenv("DEPTH_RTCLEAR") ? 1 : 0;
                      if (rtc)   /* old: wipe depth on every colour-target switch */
                          s_d3d.cmd_list->lpVtbl->ClearDepthStencilView(s_d3d.cmd_list, dsv_cur,
                              D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL, 1.0f, 0, 0, NULL); }
                    /* RT_CLEARDBG=2: magenta-clear the surface the DRAWS bind,
                     * at the moment they bind it. The guest's own clears may go
                     * to a different surface entirely (they do here: clears to
                     * 0xAB0000, draws to 0x1BE0000), so clearing on the clear
                     * path tests the wrong target. Anything not magenta
                     * afterwards was rasterised. */
                    { static int cd2 = -1;
                      if (cd2 < 0) { const char* e = getenv("RT_CLEARDBG"); cd2 = e ? atoi(e) : 0; }
                      if (cd2 >= 2 && want >= 0) {
                          const float mag[4] = {1.0f, 0.0f, 1.0f, 1.0f};
                          s_d3d.cmd_list->lpVtbl->ClearRenderTargetView(
                              s_d3d.cmd_list, off_rt_rtv(want), mag, 0, NULL);
                      } }
                    /* VP_TESTTRI=1: our own triangle, through the game's exact
                     * pipeline -- same vpso, same root signature, same vertex
                     * buffer, same RTV just bound. Written at vertex 1000 so it
                     * cannot collide with the guest's data. Pair with
                     * VP_BYPASS=1 so the shader is a trivial passthrough.
                     *
                     * If this renders, the GPU does read vp_vb and the fault is
                     * in the guest draws' own state. If it does not, nothing
                     * this backend draws reaches a render target at all. */
                    { static int tt = -1;
                      if (tt < 0) { const char* e = getenv("VP_TESTTRI"); tt = e ? atoi(e) : 0; }
                      if (tt && want >= 0 && s_d3d.vp_vb_mapped) {
                          float* vtx = (float*)((char*)s_d3d.vp_vb_mapped
                              + (u64)s_d3d.vp_parity * VP_MAXV * 256u
                              + (u64)1000 * 256u);
                          static const float tri[3][4] = {
                              {-2.0f, -2.0f, 0.0f, 1.0f},
                              { 2.0f, -2.0f, 0.0f, 1.0f},
                              { 0.0f,  2.0f, 0.0f, 1.0f} };
                          for (int _v = 0; _v < 3; _v++) {
                              float* dstv = vtx + (size_t)_v * (256u / 4u);
                              dstv[0] = tri[_v][0]; dstv[1] = tri[_v][1];
                              dstv[2] = tri[_v][2]; dstv[3] = tri[_v][3];
                          }
                          s_d3d.cmd_list->lpVtbl->DrawInstanced(s_d3d.cmd_list, 3, 1, 1000, 0);
                          { static int _n = 0;
                            if (_n++ < 3) fprintf(stderr, "[TESTTRI] issued on rt=%d off=0x%08X%c",
                                                  want, s_d3d.off_rt[want].off, 10); }
                      } }
                    cur_rt = want;
                    for (int _m = 0; _m < 3; _m++) cur_m[_m] = wantm[_m];
                }
                if (dr->is_clear && (dr->clr_flags & 3u)) {
                    D3D12_CLEAR_FLAGS cf = (D3D12_CLEAR_FLAGS)(
                        ((dr->clr_flags & 1u) ? D3D12_CLEAR_FLAG_DEPTH : 0) |
                        ((dr->clr_flags & 2u) ? D3D12_CLEAR_FLAG_STENCIL : 0));
                    float zd = dr->clr_depth;
                    if (!(zd >= 0.0f && zd <= 1.0f)) zd = 1.0f;
                    { D3D12_RECT cr; const UINT nr = clr_rect(dr, &cr);
                      s_d3d.cmd_list->lpVtbl->ClearDepthStencilView(s_d3d.cmd_list, dsv_cur, cf,
                        zd, (UINT8)dr->clr_stencil, nr, nr ? &cr : NULL); }
                }
                if (dr->is_clear && !(dr->clr_flags & 0xF0u)) continue;
                if (dr->is_clear) {
                    if (cur_rt >= 0) rt_cleared[cur_rt] = 1;
                    for (int _m = 0; _m < 3; _m++) if (cur_m[_m] >= 0) rt_cleared[cur_m[_m]] = 1;
                    D3D12_CPU_DESCRIPTOR_HANDLE rh =
                        (cur_rt >= 0) ? off_rt_rtv(cur_rt) : rtv_handle;
                    /* RT_CLEARDBG=1: clear offscreen targets to magenta rather
                     * than the guest colour. "0.000% nonzero" cannot tell an
                     * untouched surface from one written black, and that
                     * ambiguity invalidates every read of an offscreen target.
                     * If the surface comes back magenta the clears land and the
                     * draws are writing black; if it stays black, nothing
                     * reaches it at all. */
                    { static int cd = -1;
                      if (cd < 0) { const char* e = getenv("RT_CLEARDBG"); cd = e ? atoi(e) : 0; }
                      if (cd && cur_rt >= 0) {
                          const float mag[4] = {1.0f, 0.0f, 1.0f, 1.0f};
                          s_d3d.cmd_list->lpVtbl->ClearRenderTargetView(s_d3d.cmd_list, rh, mag, 0, NULL);
                      } else
                          { D3D12_RECT cr; const UINT nr = clr_rect(dr, &cr);
                            s_d3d.cmd_list->lpVtbl->ClearRenderTargetView(s_d3d.cmd_list, rh, dr->cc, nr, nr ? &cr : NULL); } }
                    for (int _m = 0; _m < 3; _m++)
                        if (cur_m[_m] >= 0) {
                            D3D12_CPU_DESCRIPTOR_HANDLE rhm = off_rt_rtv(cur_m[_m]);
                            D3D12_RECT cr; const UINT nr = clr_rect(dr, &cr);
                            s_d3d.cmd_list->lpVtbl->ClearRenderTargetView(s_d3d.cmd_list, rhm, dr->cc, nr, nr ? &cr : NULL);
                        }
                    continue;
                }
                /* Per-draw pipeline: prefer the guest's own compiled FP; fall
                 * back to the hardcoded atlas/colour PS pair. */
                /* An in-between frame draws exactly what the real frame drew, with the same pipelines:
                 * a draw the real frame left out (its shader was still compiling) used to be looked
                 * up again here and could land with a different pipeline -- a big dark shape that
                 * exists only in the in-between frames. */
                if (s_ip_replay) { if (!dr->ip_drawn) continue; }
                else ((D3D12DrawRecord*)dr)->ip_drawn = 0;
                if (dr->vs_pend) { s_pend_draws++; pend_mesh_add(dr); continue; }   /* its VS is still compiling */
                s_shader_pending = 0;
                const int ip_cached = s_ip_replay;   /* replay: the real frame's pipeline (NULL = its fallback) */
                s_shader_sync = !ip_cached && dr_must_wait(dr);
                s_fp_cur = ip_cached ? NULL : fp_snap_ptr(dr);
                ID3D12PipelineState* dpso =
                    ip_cached ? (ID3D12PipelineState*)dr->ip_pso :
                    dr->fp_addr ? vp_get_fp_pso(dr->vs_idx, dr->fp_addr, dr->blend_key,
                                                dr_num_rts(dr),
                                                dr->rt_off ? rsx_surface_dxgi(dr->rt_fmt)
                                                           : DXGI_FORMAT_R8G8B8A8_UNORM,
                                                dr->fp_exp32, dr->cmask, dr->cull,
                                                dr_cube_mask(dr), dr->stencil) : NULL;
                s_fp_cur = NULL;
                s_shader_sync = 0;
                if (dr->fp_addr && !ip_cached) ((D3D12DrawRecord*)dr)->fp_hash = s_last_fp_hash;
                if (!s_ip_replay) ((D3D12DrawRecord*)dr)->ip_pso = dpso;
                if (dr->fp_addr && !dpso && s_shader_pending) { s_pend_draws++; pend_mesh_add(dr); continue; }   /* FP still compiling: skip, don't fall back */
                if (!s_ip_replay) { u32 mk = pend_mesh_key(dr); if (mk && pend_mesh_has(mk)) { s_pend_draws++; continue; } }   /* its mesh's other pass is compiling (only real waits add a mesh: no self-renewal) */
                /* DRAW_SKIP_FPH=<hash>[,<hash>...] (diagnostic): drop every draw whose
                 * fragment program has one of these code hashes -- what vanishes is
                 * what that program draws. */
                /* DIAG_FILE=<path>: the same list, re-read whenever the file changes
                 * (one line "skip_fph=<hash>[,<hash>...]"; empty = none) -- toggled
                 * mid-run, so before/after frames share the camera. */
                { static u32 sk[16]; static int nsk = -1;
                  static const char* df = (const char*)1; static u64 df_frame = ~0ull; static char df_last[256] = "\x01";
                  if (nsk < 0) { nsk = 0; const char* e = getenv("DRAW_SKIP_FPH");
                      while (e && *e && nsk < 16) { sk[nsk++] = (u32)strtoul(e, (char**)&e, 16); if (*e == ',') e++; } }
                  if (df == (const char*)1) df = getenv("DIAG_FILE");
                  if (df && df_frame != s_d3d.frame_count) { df_frame = s_d3d.frame_count;
                      FILE* f = fopen(df, "rb"); char line[256] = {0};
                      if (f) { fread(line, 1, sizeof line - 1, f); fclose(f); }
                      if (strcmp(line, df_last)) { memcpy(df_last, line, sizeof line); nsk = 0;
                          const char* e = strstr(line, "skip_fph=");
                          if (e) { e += 9; while (*e && *e != 10 && *e != 13 && nsk < 16) {
                              sk[nsk++] = (u32)strtoul(e, (char**)&e, 16); if (*e == ',') e++; else break; } }
                          fprintf(stderr, "[DIAG] frame %llu: %d skip hashes%c",
                                  (unsigned long long)s_d3d.frame_count, nsk, 10); } }
                  int skip = 0;
                  for (int i = 0; i < nsk; i++) if (dr->fp_addr && dr->fp_hash == sk[i]) skip = 1;
                  if (skip) continue; }
                ((D3D12DrawRecord*)dr)->rp_frame = (u32)s_d3d.frame_count;
                if (!s_ip_replay) ((D3D12DrawRecord*)dr)->ip_drawn = 1;
                ((D3D12DrawRecord*)dr)->rp_pso = dpso ? 1 : -s_last_fp_why;
                { ID3D12PipelineState* wp = dpso ? dpso : vpso;
                  if (!st_sh || wp != sh_pso) { s_d3d.cmd_list->lpVtbl->SetPipelineState(s_d3d.cmd_list, wp); sh_pso = wp; } }
                /* CONSTANT_COLOR/ALPHA blends read the guest blend colour. It was
                 * never set, so effects that fade through it (BoZ beams, auras,
                 * the scouter lens) blended with the D3D12 default instead.
                 * BLEND_COLOR_OFF=1 = old. */
                { static int bco = -1; if (bco < 0) bco = getenv("BLEND_COLOR_OFF") ? 1 : 0;
                  static u32 last_bc = 0xFFFFFFFFu; static u64 last_f = ~0ull;
                  if (!bco && (dr->blend_color != last_bc || last_f != s_d3d.frame_count)) {
                      last_bc = dr->blend_color; last_f = s_d3d.frame_count;
                      const float bf[4] = { ((dr->blend_color >> 16) & 0xFF) / 255.0f,
                                            ((dr->blend_color >> 8) & 0xFF) / 255.0f,
                                            (dr->blend_color & 0xFF) / 255.0f,
                                            ((dr->blend_color >> 24) & 0xFF) / 255.0f };
                      s_d3d.cmd_list->lpVtbl->OMSetBlendFactor(s_d3d.cmd_list, bf);
                  } }
                if (dpso && (dr->stencil & 1u))
                    s_d3d.cmd_list->lpVtbl->OMSetStencilRef(s_d3d.cmd_list, dr->stencil_ref & 0xFFu);
                /* Per-draw viewport: the guest rect when sane, else the
                 * full target. Scissor tracks the same rect. */
                {
                    float tw = (cur_rt >= 0) ? (float)s_d3d.off_rt[cur_rt].w : (float)s_d3d.width;
                    float th = (cur_rt >= 0) ? (float)s_d3d.off_rt[cur_rt].h : (float)s_d3d.height;
                    D3D12_VIEWPORT dvp = {0, 0, tw, th, 0.0f, 1.0f};
                    if (dr->vp_w >= 2 && dr->vp_h >= 2 &&
                        (float)(dr->vp_x + dr->vp_w) <= tw + 0.5f &&
                        (float)(dr->vp_y + dr->vp_h) <= th + 0.5f) {
                        dvp.TopLeftX = (float)dr->vp_x;
                        dvp.TopLeftY = (float)dr->vp_y;
                        dvp.Width    = (float)dr->vp_w;
                        dvp.Height   = (float)dr->vp_h;
                    }
                    /* The checks above are in guest pixels; the GPU rect is scaled
                     * (render scale), both edges through SC() so rects still meet. */
                    { const u32 x0 = (u32)dvp.TopLeftX, y0 = (u32)dvp.TopLeftY;
                      const u32 x1 = (u32)(dvp.TopLeftX + dvp.Width), y1 = (u32)(dvp.TopLeftY + dvp.Height);
                      dvp.TopLeftX = (float)SC(x0); dvp.TopLeftY = (float)SC(y0);
                      dvp.Width = (float)(SC(x1) - SC(x0)); dvp.Height = (float)(SC(y1) - SC(y0)); }
                    D3D12_RECT dsc = {(LONG)dvp.TopLeftX, (LONG)dvp.TopLeftY,
                                      (LONG)(dvp.TopLeftX + dvp.Width),
                                      (LONG)(dvp.TopLeftY + dvp.Height)};
                    /* Clip to the guest scissor (UI list boxes rely on it: the
                     * character grid's last row spilled over the info panel).
                     * RSX_NOSCISSOR=1 = old (scissor = viewport). */
                    if (dr->sc_w && dr->sc_h && dr->sc_w < 4096 && !getenv("RSX_NOSCISSOR")) {
                        LONG sl = (LONG)SC(dr->sc_x), st = (LONG)SC(dr->sc_y);
                        LONG sr = (LONG)SC(dr->sc_x + dr->sc_w), sb = (LONG)SC(dr->sc_y + dr->sc_h);
                        if (dsc.left < sl) dsc.left = sl;
                        if (dsc.top < st) dsc.top = st;
                        if (dsc.right > sr) dsc.right = sr;
                        if (dsc.bottom > sb) dsc.bottom = sb;
                        if (dsc.right < dsc.left) dsc.right = dsc.left;
                        if (dsc.bottom < dsc.top) dsc.bottom = dsc.top;
                    }
                    dvp_x = dvp.TopLeftX; dvp_y = dvp.TopLeftY;
                    dvp_w = dvp.Width;    dvp_h = dvp.Height;
                    if (!st_sh || !sh_vp_ok || memcmp(&dvp, &sh_vp, sizeof dvp) || memcmp(&dsc, &sh_sc, sizeof dsc)) {
                        s_d3d.cmd_list->lpVtbl->RSSetViewports(s_d3d.cmd_list, 1, &dvp);
                        s_d3d.cmd_list->lpVtbl->RSSetScissorRects(s_d3d.cmd_list, 1, &dsc);
                        sh_vp = dvp; sh_sc = dsc; sh_vp_ok = 1;
                    }
                }
                /* Per-draw textures: bind this draw's t0-t3 SRV window.
                 * Any sampled offscreen RT transitions to PSR first (never
                 * one of the currently-bound colour targets). */
                for (int _u = 0; _u < D3D_TEX_UNITS; _u++) {
                    int rt = dr->tex_rt[_u];
                    if (rt >= 0 && rt != cur_rt &&
                        rt != cur_m[0] && rt != cur_m[1] && rt != cur_m[2])
                        off_rt_transition(rt, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
                }
                D3D12_GPU_DESCRIPTOR_HANDLE gh = gh_base;
                gh.ptr += (u64)(DRAW_SRV_BASE + srv_bank() + dr->srv_win * D3D_TEX_UNITS) * s_d3d.srv_inc;
                if (!st_sh || gh.ptr != sh_t1) { s_d3d.cmd_list->lpVtbl->SetGraphicsRootDescriptorTable(s_d3d.cmd_list, 1, gh); sh_t1 = gh.ptr; }
                if (s_d3d.samp_heap) {
                    D3D12_GPU_DESCRIPTOR_HANDLE sg = samp_base;
                    sg.ptr += (u64)samp_table_for(dr) * D3D_TEX_UNITS * s_d3d.samp_inc;
                    if (!st_sh || sg.ptr != sh_t3) { s_d3d.cmd_list->lpVtbl->SetGraphicsRootDescriptorTable(s_d3d.cmd_list, 3, sg); sh_t3 = sg.ptr; }
                }
                /* Per-draw constants: this draw's vp_cb + FP texscale slots. */
                s_d3d.cmd_list->lpVtbl->SetGraphicsRootConstantBufferView(s_d3d.cmd_list, 0,
                    s_d3d.vp_cb->lpVtbl->GetGPUVirtualAddress(s_d3d.vp_cb)
                    + ((u64)((gpu_overlap() && s_ip_replay) ? 2 + s_ip_rr : s_d3d.vp_parity) * MAX_DRAWS + dr->cb_slot) * VP_CB_STRIDE);
                if (s_d3d.vp_fpcb)
                    s_d3d.cmd_list->lpVtbl->SetGraphicsRootConstantBufferView(s_d3d.cmd_list, 2,
                        s_d3d.vp_fpcb->lpVtbl->GetGPUVirtualAddress(s_d3d.vp_fpcb)
                        + ((u64)s_d3d.vp_parity * MAX_DRAWS + dr->cb_slot) * VP_FPCB_STRIDE);
                /* DRAWARGS=<N>: the arguments actually handed to the GPU, plus
                 * the target they are aimed at. A zero vertex count, or a start
                 * vertex past the buffer, rasterises nothing while every other
                 * check upstream still says the draw is fine. */
                { static int dcap = -1, dn = 0;
                  if (dcap < 0) { const char* e = getenv("DRAWARGS"); dcap = e ? atoi(e) : 0; }
                  if (dcap && dn < dcap) { dn++;
                      D3D12_CPU_DESCRIPTOR_HANDLE _rh =
                          (cur_rt >= 0) ? off_rt_rtv(cur_rt) : rtv_handle;
                      fprintf(stderr, "[DRAWARGS] verts=%u start=%u rt=%d rec=0x%08X bound=0x%08X"
                              " tex0=0x%08X texrt=%d dvp=%.0f,%.0f %.0fx%.0f%c",
                              dr->vertex_count, dr->vb_byte_offset / 256, cur_rt,
                              dr->rt_off,
                              (cur_rt >= 0) ? s_d3d.off_rt[cur_rt].off : 0u,
                              dr->tex[0].raw, dr->tex_rt[0],
                              (double)dvp_x, (double)dvp_y,
                              (double)dvp_w, (double)dvp_h, 10); } }
                /* RT_REBIND=1: re-issue OMSetRenderTargets immediately before
                 * every draw instead of only when the target changes. A clear
                 * proves the RTV descriptor is good but not that the binding is
                 * still live at draw time -- ClearRenderTargetView writes
                 * through the descriptor and never consults the OM. If anything
                 * between the retarget and here drops the binding, this restores
                 * it. */
                { static int rb = -1;
                  if (rb < 0) { const char* e = getenv("RT_REBIND"); rb = e ? atoi(e) : 0; }
                  if (rb) {
                      D3D12_CPU_DESCRIPTOR_HANDLE brh[4];
                      UINT bn = 1;
                      brh[0] = (cur_rt >= 0) ? off_rt_rtv(cur_rt) : rtv_handle;
                      for (int _m = 0; _m < 3; _m++)
                          if (cur_m[_m] >= 0) brh[bn++] = off_rt_rtv(cur_m[_m]);
                      s_d3d.cmd_list->lpVtbl->OMSetRenderTargets(
                          s_d3d.cmd_list, bn, brh, FALSE, &dsv_cur);
                  } }
                { const int dummy = vm && dr->indexed && dr->raw && dr->vertex_count <= VM_DUMMY_VERTS;
                  if (dummy != vb_dummy_bound) {
                      s_d3d.cmd_list->lpVtbl->IASetVertexBuffers(s_d3d.cmd_list, 0, 1, dummy ? &vbv_dummy : &vbv);
                      vb_dummy_bound = dummy;
                  }
                  if (dr->indexed)
                      s_d3d.cmd_list->lpVtbl->DrawIndexedInstanced(s_d3d.cmd_list,
                          dr->index_count, 1, dr->ib_start, dummy ? 0 : (INT)(dr->vb_byte_offset / 256), 0);
                  else
                      s_d3d.cmd_list->lpVtbl->DrawInstanced(s_d3d.cmd_list,
                          dr->vertex_count, 1, dr->vb_byte_offset / 256, 0); }
                /* VP_SUBMIT=<N>: prove the VP pass actually reaches the GPU.
                 * "records exist" and "draws were submitted" are different
                 * claims, and every blank-output investigation conflates them. */
                { static int cap = -1, n = 0;
                  if (cap < 0) { const char* e = getenv("VP_SUBMIT"); cap = e ? atoi(e) : 0; }
                  if (cap && n < cap) { n++;
                    fprintf(stderr, "[VPSUBMIT] draw[%u] verts=%u pso=%s vp=%ux%u tex0=0x%X(set=%d) tex1=0x%X slot=%d fp=0x%X%c",
                            d, dr->vertex_count, dpso ? "guest-fp" : "fallback",
                            dr->vp_w, dr->vp_h, dr->tex[0].raw, dr->tex[0].set,
                            dr->tex[1].raw, dr->tex_slot, dr->fp_addr, 10);
                    fprintf(stderr, "            vs_idx=%d cb_slot=%u vbofs=%u cull=%u blend=%d%c",
                            dr->vs_idx, dr->cb_slot, dr->vb_byte_offset / 256,
                            dr->cull, dr->blend, 10); } }
            }
            if (perf_on()) s_perf_gpu += perf_now() - _rec0;   /* reuse: record time */
            /* Leave the backbuffer bound for the dump/present epilogue. */
            if (cur_rt >= 0) {
                s_d3d.cmd_list->lpVtbl->OMSetRenderTargets(s_d3d.cmd_list, 1, &rtv_handle, FALSE, &dsv_handle);
                D3D12_VIEWPORT vp = {0, 0, (float)S_PW, (float)S_PH, 0.0f, 1.0f};
                D3D12_RECT sc = {0, 0, (LONG)S_PW, (LONG)S_PH};
                s_d3d.cmd_list->lpVtbl->RSSetViewports(s_d3d.cmd_list, 1, &vp);
                s_d3d.cmd_list->lpVtbl->RSSetScissorRects(s_d3d.cmd_list, 1, &sc);
            }
        }
    }

    if (perf_on()) s_perf_rf += perf_now() - _rf0;
    if (ft_rf0) ps3_ft_span(PS3_FT_GPU_ENCODE, 0, 1, ft_nd, ft_rf0, ps3_ft_now());
    /* MEMPEEK=<hex addr>:<n>: n big-endian floats at a guest address each frame,
     * with a min/max so a buffer of constants is distinguishable from real data. */
    { const char* mp = getenv("MEMPEEK");
      if (mp) { extern uint8_t* vm_base; static int _n = 0;
        u32 addr = 0; int cnt = 8; sscanf(mp, "%x:%d", &addr, &cnt);
        if (vm_base && addr && _n++ < 6) {
            float lo = 1e30f, hi = -1e30f; u32 nz = 0;
            for (int i = 0; i < cnt; i++) {
                const u8* q = vm_base + addr + i * 4;
                u32 bits = ((u32)q[0]<<24)|((u32)q[1]<<16)|((u32)q[2]<<8)|q[3];
                float f; memcpy(&f, &bits, 4);
                if (f == f && f < 1e30f && f > -1e30f) { if (f < lo) lo = f; if (f > hi) hi = f; }
                if (bits) nz++;
            }
            fprintf(stderr, "[MEMPEEK] 0x%08X n=%d nonzero=%u range[%g..%g]%c",
                    addr, cnt, nz, lo, hi, 10);
        } } }
    /* VRAMSCAN=1: which 64 KB blocks of guest memory change between frames.
     * "nothing writes the buffer we read" is only half an answer -- this says
     * where the producer IS writing, so the two can be matched up. */
    { static int vs = -1; if (vs < 0) vs = getenv("VRAMSCAN") ? 1 : 0;
      if (vs) { extern uint8_t* vm_base;
        static u32 prev[512]; static int have = 0; static int reported = 0;
        u32 base = 0xC6000000u; u32 nblk = 512;          /* 32 MB window */
        const char* bs = getenv("VRAMSCAN_BASE");
        if (bs) base = (u32)strtoul(bs, NULL, 0);
        if (vm_base && reported < 6) {
            u32 changed = 0; char list[512]; int ln = 0;
            for (u32 b = 0; b < nblk; b++) {
                const u8* p = vm_base + base + b * 0x10000u;
                u32 h = 2166136261u;
                for (u32 i = 0; i < 0x10000u; i += 61) h = (h ^ p[i]) * 16777619u;
                if (have && h != prev[b]) { changed++;
                    if (ln < 400) ln += snprintf(list + ln, sizeof(list) - ln,
                                                 " +0x%X", b * 0x10000u); }
                prev[b] = h;
            }
            if (have && changed) { reported++;
                fprintf(stderr, "[VRAMSCAN] base=0x%08X %u/512 blocks changed:%s%c",
                        base, changed, list, 10); }
            have = 1;
        } } }
    /* FRAME_BUDGET=1: geometry a frame asked for vs what the batch can hold.
     * Reported from render_frame so it works under RSX_ACCUM_FRAME too -- it
     * used to live in the clear-boundary present path, which accum bypasses, so
     * it silently produced nothing in exactly the configuration being used. */
    /* HITCH_LOG=1 (with PERF=1): for every REAL game frame that came more than 50 ms after the
     * last one, where this frame's time went -- texture uploads, shader compiles, pipeline
     * creation, draws skipped while shaders compiled -- and how much was outside the renderer
     * (guest code / waiting). Plus a once-a-second count of hitches. */
    { static int hl = -1; if (hl < 0) hl = (getenv("HITCH_LOG") && perf_on()) ? 1 : 0;
      if (hl && !s_ip_replay) {
          static double t_prev, s_tex, s_cc, s_cg, s_rf, sec_t; static int s_ntex, s_miss; static u64 s_tb;
          static unsigned n_h, n_f, worst;
          const double now = perf_now();
          if (s_perf_tex < s_tex || s_perf_cc < s_cc || s_perf_rf < s_rf) {   /* PERF reset its sums */
              s_tex = s_cc = s_cg = s_rf = 0.0; s_ntex = 0; s_miss = 0; s_tb = 0; }
          const double dt = t_prev > 0.0 ? (now - t_prev) * 1000.0 : 0.0;
          n_f++;
          if (dt > 50.0) {
              n_h++; if (dt > worst) worst = (unsigned)dt;
              static int lim = 0; if (lim++ < 300)
              fprintf(stderr, "[HITCH] %.0f ms: tex %.1f ms (%d uploads, %.1f MB) | shader compile %.1f ms"
                              " | pso create %.1f ms (%d misses) | render_frame %.1f ms | skipped draws %llu"
                              " | outside renderer %.1f ms%c",
                      dt, (s_perf_tex - s_tex) * 1000.0, s_perf_ntex - s_ntex,
                      (double)(s_perf_texbytes - s_tb) / 1048576.0, (s_perf_cc - s_cc) * 1000.0,
                      (s_perf_cg - s_cg) * 1000.0, s_perf_pso_miss - s_miss, (s_perf_rf - s_rf) * 1000.0,
                      (unsigned long long)s_pend_draws, dt - (s_perf_rf - s_rf) * 1000.0, 10);
          }
          if (now - sec_t >= 1.0) {
              if (sec_t > 0.0) fprintf(stderr, "[HITCH] second: %u game frames, %u over 50 ms, worst %u ms%c",
                                       n_f, n_h, worst, 10);
              sec_t = now; n_f = n_h = worst = 0; }
          t_prev = now;
          s_tex = s_perf_tex; s_cc = s_perf_cc; s_cg = s_perf_cg; s_rf = s_perf_rf;
          s_ntex = s_perf_ntex; s_miss = s_perf_pso_miss; s_tb = s_perf_texbytes;
      } }
    /* FRAME_LOG=<file>: one line per frame -- "frame draws verts truncated shader_wait ms" -- for the whole
     * run, to find frames where part of the scene (the stage) was never submitted or never drawn. */
    { static FILE* fl; static int fl_init; static unsigned fl_n; static double fl_t0;
      if (!fl_init) { fl_init = 1; const char* e = getenv("FRAME_LOG"); if (e) fl = fopen(e, "w"); fl_t0 = perf_now(); }
      if (fl && s_req_draws) {
          fprintf(fl, "%u %llu %llu %llu %llu %.1f\n", fl_n, (unsigned long long)s_req_draws,
                  (unsigned long long)s_req_verts, (unsigned long long)s_drop_draws,
                  (unsigned long long)s_pend_draws, (perf_now() - fl_t0) * 1000.0);
          if ((fl_n & 63) == 0) fflush(fl);
      }
      /* Always (cheap): a frame that left draws out while their shaders compiled -- a stage that
       * "flickers" for a moment shows up here. */
      if (s_pend_draws) { static int n = 0; if (n++ < 400)
          fprintf(stderr, "[SHADERWAIT] frame %u: %llu of %llu draws skipped, shaders still compiling\n",
                  fl_n, (unsigned long long)s_pend_draws, (unsigned long long)s_req_draws); }
      s_pend_draws = 0;
      if (!s_ip_replay) { s_pend_mesh_cur ^= 1; s_pend_mesh_n[s_pend_mesh_cur] = 0; }   /* real frames only */   /* this frame's list becomes last frame's */
      fl_n++; }
    { static int capinit = 0;
      if (!capinit) { capinit = 1; const char* e = getenv("DRAW_CAP");
                      if (e && atoi(e) >= 16 && (u32)atoi(e) < MAX_DRAWS) s_draw_cap = (u32)atoi(e); }
      if (s_drop_recs && !s_ip_replay) { static int n = 0; if (n++ < 30)
          fprintf(stderr, "[BUDGET] frame %llu: %u draws did not fit in the per-frame limit of %u and were not drawn%c",
                  (unsigned long long)s_d3d.frame_count, s_drop_recs, s_draw_cap, 10); }
      s_drop_recs = 0; }
    { static int fb = -1;
      if (fb < 0) { const char* e = getenv("FRAME_BUDGET"); fb = e ? atoi(e) : 0; }
      if (fb && s_req_draws && (fb > 1 || s_drop_draws)) { static int n = 0; if (n++ < 40)
        fprintf(stderr, "[BUDGET] frame: requested %llu verts / %llu draws, "
                        "buffer holds %u verts, %llu draws truncated%c",
                (unsigned long long)s_req_verts, (unsigned long long)s_req_draws,
                VP_MAXV, (unsigned long long)s_drop_draws, 10); }
      s_req_verts = 0; s_req_draws = 0; s_drop_draws = 0; }
    if (perf_on()) {
        static double s_t_prev = 0.0; static int s_n = 0;
        double now = perf_now();
        if (s_t_prev > 0.0) s_perf_frame += now - s_t_prev;
        s_t_prev = now;
        if (++s_n % 20 == 0) {
            double fr = s_perf_frame > 0 ? s_perf_frame : 1;
            fprintf(stderr, "[PERF] %.2f fps | tex %.2fs (%.0f%%, %d calls) | vtx %.2fs"
                            " (%.0f%%, %.0fk verts) | render_frame %.2fs (%.0f%%)"
                            " | prepass %.2fs (%.0f%%) [srv %.2fs %.0f%% | pso %.2fs %.0f%% %d calls %d MISS %dKB hashed] | guest %.2fs (%.0f%%) | miss: compile %.2fs create %.2fs%c",
                    20.0 / fr,
                    s_perf_tex, 100.0 * s_perf_tex / fr, s_perf_ntex,
                    s_perf_vtx, 100.0 * s_perf_vtx / fr,
                    (double)s_perf_nverts / 1000.0,
                    s_perf_rf, 100.0 * s_perf_rf / fr,
                    s_perf_pre, 100.0 * s_perf_pre / fr,
                    s_perf_srv, 100.0 * s_perf_srv / fr,
                    s_perf_pso, 100.0 * s_perf_pso / fr,
                    s_perf_pso_calls, s_perf_pso_miss, s_perf_pso_hashbytes / 1024,
                    fr - s_perf_rf, 100.0 * (fr - s_perf_rf) / fr, s_perf_cc, s_perf_cg, 10);
            s_perf_cc = 0.0; s_perf_cg = 0.0;
            s_perf_frame = 0.0; s_perf_tex = 0.0; s_perf_vtx = 0.0; s_perf_rf = 0.0;
            s_perf_gpu = 0.0; s_perf_pre = 0.0; s_perf_srv = 0.0; s_perf_pso = 0.0;
            s_perf_pso_calls = 0; s_perf_pso_miss = 0; s_perf_pso_hashbytes = 0;
            s_perf_ntex = 0; s_perf_texbytes = 0; s_perf_nverts = 0;
        }
    }
    { static int dt = -1;
      if (dt < 0) { const char* e = getenv("RSX_DBG_TRACK"); dt = e ? atoi(e) : 0; }
      if (dt) { static int fr = 0; fr++;
        if (s_lock_n)
            fprintf(stderr, "[RSX_DBG_TRACK] frame %d: %u duck draws, ndc=(%.3f,%.3f)%c",
                    fr, s_lock_n, (float)(s_lock_sx/s_lock_n), (float)(s_lock_sy/s_lock_n), 10);
        else if (fr % 20 == 0)
            fprintf(stderr, "[RSX_DBG_TRACK] frame %d: NO duck draws%c", fr, 10);
      } }
    if (s_lock_n) {                       /* publish this frame's centroid */
        s_lock_x = (float)(s_lock_sx / s_lock_n);
        s_lock_y = (float)(s_lock_sy / s_lock_n);
        s_lock_valid = 1;
        s_lock_sx = s_lock_sy = 0.0; s_lock_n = 0;
    }
    if (!s_ip_replay) interp_diag_frame();
    interp_end_frame();
    s_dbg_last_draws = s_d3d.draw_count;
    s_d3d.vb_offset  = 0; /* reset for next frame */
    s_d3d.vp_vb_offset = 0;
    s_d3d.vp_ib_offset = 0;
    s_d3d.vp_raw_off = 0;
    s_last_frame_draws = s_d3d.draw_count;   /* DRAWLOG reads the records after this reset */
    s_d3d.draw_count = 0;
    s_d3d.vp_parity ^= 1;  /* next frame's records go to the other half */
    /* ...and so do their FP ucode copies -- but only after a REAL frame. An in-between (replay)
     * frame runs this same epilogue while the game has already recorded the first draws of its
     * next frame (ground, sky); resetting the copy area here let later draws overwrite those
     * copies, and they were drawn with another draw's shader: white ground / sky for a whole
     * game frame at high fps. */
    if (!s_ip_replay) fp_snap_flip();

    /* Debug: RTT_SAVERT=<hex raw offset>[:frame] copies that offscreen RT
     * into a readback buffer this frame and writes rt_save.bmp (half-float
     * RTs are tonemapped |v| -> byte). */
    static ID3D12Resource* s_rtsave_buf = NULL;
    static u32 s_rtsave_state = 0;   /* 1 = copy queued this frame */
    static u32 s_rtsave_w, s_rtsave_h, s_rtsave_pitch, s_rtsave_dxgi;
    { const char* sv = s_rs100 == 100 ? getenv("RTT_SAVERT") : NULL;   /* debug, 1x only */
      static int _done = 0;
      static u32 _skip = 0xFFFFFFFFu;
      if (_skip == 0xFFFFFFFFu) { const char* sk = getenv("RTT_SAVERT_SKIP");
          _skip = sk ? (u32)strtoul(sk, NULL, 0) : 0; }   /* frame 60 is far too
          early for a title that takes a minute to reach its menu */
      /* RTT_SAVERT_AFTER=<seconds> triggers on wall time instead of a frame
       * count. This title runs its menu at a few frames a second, so a frame
       * number is not a usable way to say "once it has settled". */
      static u32 _after = 0xFFFFFFFFu;
      if (_after == 0xFFFFFFFFu) { const char* sa = getenv("RTT_SAVERT_AFTER");
          _after = sa ? (u32)strtoul(sa, NULL, 0) : 0; }
      static clock_t _t0 = 0;
      if (!_t0) _t0 = clock();
      const int _due = _after
          ? ((u32)((clock() - _t0) / CLOCKS_PER_SEC) >= _after)
          : (s_d3d.frame_count > 60 + _skip);
      { static int _p1 = 0;
        if (sv && _due && !_p1) { _p1 = 1;
            printf("[RTT_SAVERT] due: want=0x%lX found_rt=%d frame=%u\n",
                   strtoul(sv, NULL, 16), off_rt_find((u32)strtoul(sv, NULL, 16)),
                   (unsigned)s_d3d.frame_count); fflush(stdout); } }
      if (sv && !_done && _due) {
        int rt = off_rt_find((u32)strtoul(sv, NULL, 16));
        fprintf(stderr, "[RTT_SAVERT] rt=%d res=%p\n", rt, rt >= 0 ? (void*)s_d3d.off_rt[rt].res : NULL);
        if (rt >= 0 && s_d3d.off_rt[rt].res) {
            OffRT* r = &s_d3d.off_rt[rt];
            u32 bpp = (r->dxgi == DXGI_FORMAT_R16G16B16A16_FLOAT) ? 8 :
                      (r->dxgi == DXGI_FORMAT_R32G32B32A32_FLOAT) ? 16 : 4;
            u32 pitch = (r->w * bpp + 255) & ~255u;
            fprintf(stderr, "[RTT_SAVERT] rt=%d w=%u h=%u bpp=%u pitch=%u dxgi=%d bytes=%llu\n",
                    rt, r->w, r->h, bpp, pitch, (int)r->dxgi,
                    (unsigned long long)((u64)pitch * r->h));
            if (!s_rtsave_buf) {
                D3D12_HEAP_PROPERTIES hp = {0}; hp.Type = D3D12_HEAP_TYPE_READBACK;
                D3D12_RESOURCE_DESC rd = {0};
                rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
                rd.Width = (u64)pitch * r->h; rd.Height = 1; rd.DepthOrArraySize = 1;
                rd.MipLevels = 1; rd.SampleDesc.Count = 1;
                rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
                s_d3d.device->lpVtbl->CreateCommittedResource(
                    s_d3d.device, &hp, D3D12_HEAP_FLAG_NONE, &rd,
                    D3D12_RESOURCE_STATE_COPY_DEST, NULL,
                    &IID_ID3D12Resource, (void**)&s_rtsave_buf);
            }
            if (!s_rtsave_buf) fprintf(stderr, "[RTT_SAVERT] readback buffer alloc FAILED\n");
            if (s_rtsave_buf) {
                off_rt_transition(rt, D3D12_RESOURCE_STATE_COPY_SOURCE);
                D3D12_TEXTURE_COPY_LOCATION cdst = {0}, csrc = {0};
                cdst.pResource = s_rtsave_buf;
                cdst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
                cdst.PlacedFootprint.Footprint.Format   = (DXGI_FORMAT)r->dxgi;
                cdst.PlacedFootprint.Footprint.Width    = r->w;
                cdst.PlacedFootprint.Footprint.Height   = r->h;
                cdst.PlacedFootprint.Footprint.Depth    = 1;
                cdst.PlacedFootprint.Footprint.RowPitch = pitch;
                csrc.pResource = r->res;
                csrc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                s_d3d.cmd_list->lpVtbl->CopyTextureRegion(s_d3d.cmd_list, &cdst, 0, 0, 0, &csrc, NULL);
                off_rt_transition(rt, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
                s_rtsave_state = 1;
                s_rtsave_w = r->w; s_rtsave_h = r->h;
                s_rtsave_pitch = pitch; s_rtsave_dxgi = r->dxgi;
                fprintf(stderr, "[RTT_SAVERT] copy queued: rt=%d %ux%u pitch=%u\n",
                        rt, r->w, r->h, pitch);
                _done = 1;
            }
        }
      } }

    /* CELLMARK_DUMP_MINDRAWS=<N>: only consider frames carrying at least N draw
     * records. Most render_frame calls come from the guest flip with a batch the
     * clear boundary already drained, so they present an empty backbuffer -- and
     * sampling those wastes every dump on a black image while the frames that do
     * hold the scene go uncaptured. */
    { static int mind = -1;
      if (mind < 0) { const char* e = getenv("CELLMARK_DUMP_MINDRAWS");
                      mind = e ? atoi(e) : 0; }
      /* draw_count is already reset by here; s_dbg_last_draws holds the
       * count this frame actually rendered. */
      if (mind > 0 && s_dbg_last_draws < (u32)mind) goto skip_dump_consider; }
    if (s_d3d.dump_skip_left > 0 && s_d3d.dump_frames_left > 0) s_d3d.dump_skip_left--;
skip_dump_consider: ;
    guest_fb_present(fi);
    composite_present(fi);
    int dumping = (s_d3d.dump_frames_left > 0 && s_d3d.readback_buf
                   && s_d3d.dump_skip_left == 0);
    /* DUMP_REPLAY_ONLY=1 (tests): while dumping every frame, write only in-between (replay) frames, so
     * the real frames keep their speed and the in-between frames are not dropped for the dumping. */
    { static int ro = -1; if (ro < 0) ro = getenv("DUMP_REPLAY_ONLY") ? 1 : 0;
      if (ro && !s_ip_replay && s_d3d.dump_frames_left > (1 << 29)) dumping = 0; }
    { static int mind2 = -1;
      if (mind2 < 0) { const char* e = getenv("CELLMARK_DUMP_MINDRAWS");
                       mind2 = e ? atoi(e) : 0; }
      if (mind2 > 0 && s_dbg_last_draws < (u32)mind2) dumping = 0; }
    /* CELLMARK_DUMP_EVERY=N: after each dump, skip N-1 frames -- samples the whole
     * run instead of one contiguous window, so a short burst of real content
     * can't fall between the dumped frames. */
    if (dumping) {
        static int s_every = -1;
        if (s_every < 0) { const char* e = getenv("CELLMARK_DUMP_EVERY");
                           s_every = e ? atoi(e) : 0; }
        if (s_every > 1) s_d3d.dump_skip_left = s_every - 1;
    }
    if (dumping) {
        /* RT -> COPY_SOURCE, copy into the readback buffer, then -> PRESENT. */
        barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
        barrier.Transition.StateAfter  = D3D12_RESOURCE_STATE_COPY_SOURCE;
        s_d3d.cmd_list->lpVtbl->ResourceBarrier(s_d3d.cmd_list, 1, &barrier);

        D3D12_TEXTURE_COPY_LOCATION dst = {0}, src = {0};
        dst.pResource = s_d3d.readback_buf;
        dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        dst.PlacedFootprint.Offset = 0;
        dst.PlacedFootprint.Footprint.Format   = DXGI_FORMAT_R8G8B8A8_UNORM;
        dst.PlacedFootprint.Footprint.Width    = S_PW;
        dst.PlacedFootprint.Footprint.Height   = S_PH;
        dst.PlacedFootprint.Footprint.Depth    = 1;
        dst.PlacedFootprint.Footprint.RowPitch = s_d3d.readback_pitch;
        src.pResource = s_d3d.render_targets[fi];
        src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        src.SubresourceIndex = 0;
        s_d3d.cmd_list->lpVtbl->CopyTextureRegion(s_d3d.cmd_list, &dst, 0, 0, 0, &src, NULL);

        barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
        barrier.Transition.StateAfter  = D3D12_RESOURCE_STATE_PRESENT;
        s_d3d.cmd_list->lpVtbl->ResourceBarrier(s_d3d.cmd_list, 1, &barrier);
    } else {
        /* End-of-frame fallback snapshot: used when the frame never contained a
         * reduced-viewport pass to capture mid-frame. */
        screen_copy_capture(fi);
        if (fm_on()) fm_capture(fi, &barrier);   /* FLASHMON (leaves it in RENDER_TARGET) */
        /* Transition render target to PRESENT state */
        barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
        barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
        s_d3d.cmd_list->lpVtbl->ResourceBarrier(s_d3d.cmd_list, 1, &barrier);
    }

    /* BOZ_RT_WRITEBACK=1: copy every small offscreen RT used this frame back
     * into guest memory. Surfaces the guest CPU/SPU reads (BoZ's auto-exposure
     * luminance chain) otherwise exist only on the GPU, and the guest computes
     * from zeros. Limited to <= 640x360 RGBA8 targets to keep the stall small. */
    /* BOZ_GPU_OVERLAP: two sets of readback buffers. A real frame copies its RTs into one set; they are written
     * back to guest memory after the NEXT real frame is submitted, when that copy has long finished -- not
     * after a wait for the whole frame's GPU work (~11 ms per real frame at 1440p in a heavy fight, measured
     * 2026-11-13, during which the display thread read no game commands). The game sees its brightness
     * measurement one real frame (33 ms) later. */
    static ID3D12Resource* s_wbset[2][MAX_OFF_RTS]; static u32 s_wbcapset[2][MAX_OFF_RTS]; static int s_wbcur;
    #define s_wb (s_wbset[s_wbcur])
    #define s_wb_cap (s_wbcapset[s_wbcur])
    static int s_wbp_n, s_wbp_set, s_wbp_slot[MAX_OFF_RTS]; static unsigned char s_wbp_stat[MAX_OFF_RTS];
    static u32 s_wbp_off[MAX_OFF_RTS], s_wbp_pw[MAX_OFF_RTS], s_wbp_ph[MAX_OFF_RTS]; static u64 s_wbp_fence;
    int wb_slot[MAX_OFF_RTS]; int wb_n = 0;
    int wb_deferred = 0;   /* this pass writes back the previous real frame's copies (BOZ_WB_DEFER) */
    static int s_wbstat, s_wblog; static unsigned char wb_statonly[MAX_OFF_RTS];
    double ac_sum = 0.0;
    /* Not with a render scale: the RTs are bigger than the guest buffers they'd be written to. */
    /* BOZ_RT_WRITEBACK=1: every small RT (as before); =<WxH>: only RTs of at most that size
     * (e.g. 320x180); =<hex>,<hex>: only RTs at those raw offsets. */
    static u32 wb_list[16]; static int wb_nl = 0; static u32 wb_maxpix = 640u * 360u;
    { static int wbon = -1;
      /* Default 320x180: BoZ reads its brightness measurement (the 320x180 chain) back on the
       * CPU; without it the first frame after a camera cut came out dark. BOZ_RT_WRITEBACK=0 = off. */
      if (wbon < 0) { const char* e = getenv("BOZ_RT_WRITEBACK"); if (!e) e = "320x180";
          wbon = (*e != '0') ? 1 : 0;   /* works at any render scale: read at GPU size, shrunk on the CPU */
          if (wbon && strchr(e, 'x')) { unsigned a = 0, b = 0; if (sscanf(e, "%ux%u", &a, &b) == 2) wb_maxpix = a * b; }
          else if (wbon && strlen(e) > 2) { const char* q = e;
              while (*q && wb_nl < 16) { wb_list[wb_nl++] = (u32)strtoul(q, (char**)&q, 16); while (*q == ',') q++; } } }
      /* Real game frames only: an in-between (replay) frame has nothing new to give back, and
       * writing guest memory at its odd moments raced the game's own use of these buffers --
       * the exposure blew out to white for a frame at high fps. */
      if (wbon && !s_ip_replay) for (int i = 0; i < MAX_OFF_RTS; i++) {
          OffRT* r = &s_d3d.off_rt[i];
          if (!r->res || !r->used || r->dxgi != DXGI_FORMAT_R8G8B8A8_UNORM) continue;
          /* WBSTAT=1: also read the bigger targets, only to log their brightness (not written back) */
          { static int st = -1; if (st < 0) { st = (getenv("WBSTAT") || getenv("ANOMCAP")) ? 1 : 0; s_wblog = getenv("WBSTAT") ? 1 : 0; } s_wbstat = st; }
          wb_statonly[i] = 0;
          if ((u64)r->w * r->h > wb_maxpix) { if (!s_wbstat || (u64)r->w * r->h > 1280u * 720u) continue; wb_statonly[i] = 1; }
          if (r->pw > 4u * r->w || r->ph > 4u * r->h) continue;
          if (wb_nl) { int ok = 0; for (int k = 0; k < wb_nl; k++) if (wb_list[k] == r->off) ok = 1; if (!ok) continue; }
          /* the RT is at its GPU size (render scale): read all of it, shrink when writing back */
          u32 pitch = (r->pw * 4u + 255u) & ~255u, need = pitch * r->ph;
          if (!s_wb[i] || s_wb_cap[i] < need) {
              if (s_wb[i]) { s_wb[i]->lpVtbl->Release(s_wb[i]); s_wb[i] = NULL; }
              D3D12_HEAP_PROPERTIES hp = {0}; hp.Type = D3D12_HEAP_TYPE_READBACK;
              D3D12_RESOURCE_DESC bd = {0};
              bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; bd.Width = need; bd.Height = 1;
              bd.DepthOrArraySize = 1; bd.MipLevels = 1; bd.SampleDesc.Count = 1;
              bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
              if (FAILED(s_d3d.device->lpVtbl->CreateCommittedResource(s_d3d.device, &hp,
                      D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, NULL,
                      &IID_ID3D12Resource, (void**)&s_wb[i]))) { s_wb[i] = NULL; continue; }
              s_wb_cap[i] = need;
          }
          off_rt_transition(i, D3D12_RESOURCE_STATE_COPY_SOURCE);
          D3D12_TEXTURE_COPY_LOCATION dl = {0}, sl = {0};
          dl.pResource = s_wb[i]; dl.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
          dl.PlacedFootprint.Footprint.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
          dl.PlacedFootprint.Footprint.Width = r->pw; dl.PlacedFootprint.Footprint.Height = r->ph;
          dl.PlacedFootprint.Footprint.Depth = 1; dl.PlacedFootprint.Footprint.RowPitch = pitch;
          sl.pResource = r->res; sl.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
          s_d3d.cmd_list->lpVtbl->CopyTextureRegion(s_d3d.cmd_list, &dl, 0, 0, 0, &sl, NULL);
          wb_slot[wb_n++] = i;
      } }

    /* Close and execute */
    if (s_ip_replay) g_ip_post_ms += (perf_now() - s_ip_rt1) * 1000.0;
    else g_ip_real_ms += (perf_now() - s_ip_rt0) * 1000.0;
    if (gp_on()) gp_end(fi);               /* GPU_PASSES */
    if (times_on_b()) times_gpu_end(fi);   /* BOZ_TIMES */
    s_d3d.cmd_list->lpVtbl->Close(s_d3d.cmd_list);
    ID3D12CommandList* cmd_lists[] = {(ID3D12CommandList*)s_d3d.cmd_list};
    s_d3d.cmd_queue->lpVtbl->ExecuteCommandLists(s_d3d.cmd_queue, 1, cmd_lists);

    const int wb_set_now = s_wbcur;
    u32 wbq_off[MAX_OFF_RTS], wbq_pw[MAX_OFF_RTS], wbq_ph[MAX_OFF_RTS];   /* the queued list's RTs at copy time */
    if (wb_defer_on() && !s_ip_replay) {   /* real frames only: in-between frames copy nothing */
        int nn = wb_n, ns[MAX_OFF_RTS]; unsigned char nst[MAX_OFF_RTS];
        for (int k = 0; k < nn; k++) { ns[k] = wb_slot[k]; nst[k] = wb_statonly[wb_slot[k]]; }
        for (int k = 0; k < s_wbp_n; k++) { wbq_off[k] = s_wbp_off[k]; wbq_pw[k] = s_wbp_pw[k]; wbq_ph[k] = s_wbp_ph[k]; }
        wb_n = s_wbp_n;
        for (int k = 0; k < wb_n; k++) { wb_slot[k] = s_wbp_slot[k]; wb_statonly[s_wbp_slot[k]] = s_wbp_stat[k]; }
        if (wb_n) {   /* that copy is normally finished already; wait for it (not the whole queue) if not */
            if (s_d3d.fence->lpVtbl->GetCompletedValue(s_d3d.fence) < s_wbp_fence) {
                s_d3d.fence->lpVtbl->SetEventOnCompletion(s_d3d.fence, s_wbp_fence, s_d3d.fence_event);
                WaitForSingleObject(s_d3d.fence_event, 2000);
            }
            s_wbcur = s_wbp_set; wb_deferred = 1;
        }
        s_wbp_n = nn; s_wbp_set = wb_set_now; s_wbp_fence = s_fence_seq + 1;   /* the next Signal follows this list */
        for (int k = 0; k < nn; k++) { OffRT* q = &s_d3d.off_rt[ns[k]];
            s_wbp_slot[k] = ns[k]; s_wbp_stat[k] = nst[k]; s_wbp_off[k] = q->off; s_wbp_pw[k] = q->pw; s_wbp_ph[k] = q->ph; }
    }
    if (wb_n) {
        extern uint8_t* vm_base;
        extern u32 cellGcmResolveOffset(u32);
        if (!wb_deferred) wait_for_gpu();
        ac_sum = 0.0;
        for (int k = 0; k < wb_n; k++) {
            int i = wb_slot[k]; OffRT* r = &s_d3d.off_rt[i];
            if (wb_deferred && (r->off != wbq_off[k] || r->pw != wbq_pw[k] || r->ph != wbq_ph[k]))
                continue;   /* the RT was replaced or resized since its copy: that picture is not its any more */
            u32 pitch = (r->pw * 4u + 255u) & ~255u;
            /* Write back to where the game READS the surface (its texture unit's address). A bare RT
             * offset is ambiguous: 0x0B40000 is both a video-memory offset (where BoZ keeps its two
             * 320x180 brightness targets, sampled at 0xC0B40000) and an IO-mapped main-memory offset;
             * cellGcmResolveOffset picked main memory (0x4A840000), so every frame two pictures were
             * written over the game's own data there ("memmgr crash dump", null objects, fighters with
             * black faces / no head) while the copy the game reads was never updated. An RT nobody
             * samples is not written back. BOZ_WB_RESOLVE=1 = old address. */
            static int wb_old = -1; if (wb_old < 0) wb_old = getenv("BOZ_WB_RESOLVE") ? 1 : 0;
            u32 dst = wb_old ? cellGcmResolveOffset(r->off) : (r->tex_ea ? r->tex_ea : 0xFFFFFFFFu);
            if (dst == 0xFFFFFFFFu || !vm_base) {
                if (!wb_statonly[i]) { D3D12_RANGE wr0 = {0, 0}; (void)wr0; }
                continue;
            }
            /* where the guest copy of each RT goes (once per RT / address): the game's memory manager
             * reported an overwritten heap block in the 0x4A8xxxxx range (pixel-like bytes) */
            { static u32 seen_off[64], seen_dst[64]; static int ns;
              int k; for (k = 0; k < ns; k++) if (seen_off[k] == r->off && seen_dst[k] == dst) break;
              if (k == ns && ns < 64) { seen_off[ns] = r->off; seen_dst[ns] = dst; ns++;
                  fprintf(stderr, "[WB] RT 0x%08X %ux%u (%s) written to guest 0x%08X..0x%08X%c", r->off, r->w, r->h,
                          wb_statonly[i] ? "stat only, not written" : "written back", dst, dst + r->w * r->h * 4u, 10); } }
            void* mp = NULL; D3D12_RANGE rr = {0, (SIZE_T)pitch * r->ph};
            if (FAILED(s_wb[i]->lpVtbl->Map(s_wb[i], 0, &rr, &mp)) || !mp) continue;
            if (s_wbstat) {
                u64 sum = 0, blk = 0, np = 0;
                for (u32 y = 0; y < r->ph; y += 4) { const u8* q = (const u8*)mp + (u64)y * pitch;
                    for (u32 x = 0; x < r->pw; x += 4) { u32 v = q[x*4] + q[x*4+1] + q[x*4+2]; sum += v; if (v < 12) blk++; np++; } }
                const double mean = np ? (double)sum / (3.0 * np) : 0.0;
                if (s_wblog) fprintf(stderr, "[WB] frame %llu rt=%X %ux%u mean=%.1f black=%.2f%c", (unsigned long long)s_d3d.frame_count,
                        r->off, r->w, r->h, mean, np ? (double)blk / np : 0.0, 10);
                ac_keep_rt(r->off, r->pw, r->ph, pitch, mp);
                /* ANOMCAP: a full-size picture whose brightness jumps against the last frame */
                { static double lastm[MAX_OFF_RTS]; static u32 lasto[MAX_OFF_RTS];
                  if (r->w == 1280 && r->h == 720) {
                      (void)lastm; (void)lasto; ac_sum += mean;
                  } }
                if (wb_statonly[i]) { D3D12_RANGE wr0 = {0, 0}; s_wb[i]->lpVtbl->Unmap(s_wb[i], 0, &wr0); continue; }
            }
            /* Write-back guard. The walker publishes a frame's "done" labels when it READS the frame's
             * commands; we render it -- and write the RT back -- only when the frame is shown. In
             * between, the game may already have freed the surface and reused its memory for new
             * objects (a scene change: loading the next fighters), and this write-back then went over
             * them: the game's memory manager printed "memmgr crash dump" for a block inside
             * 0x4A840000-0x4A8C8400 (the two 320x180 brightness targets), followed by null objects,
             * fighters with black faces and missing heads (a player's session). The game never writes
             * into a surface it renders to, so if the guest bytes are no longer what we wrote last
             * time, the memory is the game's again: don't write, and forget the RT (made afresh from
             * guest memory if the game renders there again). BOZ_WB_GUARD=0 = old. */
            { static int guard = -1; if (guard < 0) { const char* e = getenv("BOZ_WB_GUARD"); guard = !(e && *e == '0'); }
              static u64 wb_cs[MAX_OFF_RTS]; static u32 wb_off[MAX_OFF_RTS];
              const u32 nb = r->w * r->h * 4u;
              u64 cur = 1469598103934665603ull;
              if (guard) { const u64* g = (const u64*)(vm_base + dst);
                           for (u32 q = 0; q < nb / 8u; q++) { cur ^= g[q]; cur *= 1099511628211ull; } }
              if (guard && wb_off[i] == r->off && wb_cs[i] && cur != wb_cs[i]) {
                  static int nl; if (nl++ < 16)
                      fprintf(stderr, "[WB] RT 0x%08X: guest memory 0x%08X reused by the game -- not written back, RT dropped%c", r->off, dst, 10);
                  D3D12_RANGE wr1 = {0, 0}; s_wb[i]->lpVtbl->Unmap(s_wb[i], 0, &wr1);
                  wb_off[i] = 0; wb_cs[i] = 0;
                  r->off = 0; r->gcs_frame = 0;
                  continue;
              }
              for (u32 y = 0; y < r->h; y++) {          /* RGBA -> guest A,R,G,B, point-sampled to guest size */
                const u8* s = (const u8*)mp + (u64)((u64)y * r->ph / r->h) * pitch;
                u8* d = vm_base + dst + (u64)y * r->w * 4u;
                for (u32 x = 0; x < r->w; x++) {
                    const u8* q = s + (u64)((u64)x * r->pw / r->w) * 4u;
                    d[x*4+0] = q[3]; d[x*4+1] = q[0];
                    d[x*4+2] = q[1]; d[x*4+3] = q[2];
                }
              }
              if (guard) { const u64* g = (const u64*)(vm_base + dst); u64 h = 1469598103934665603ull;
                           for (u32 q = 0; q < nb / 8u; q++) { h ^= g[q]; h *= 1099511628211ull; }
                           wb_cs[i] = h; wb_off[i] = r->off; } }
            D3D12_RANGE wr = {0, 0};
            s_wb[i]->lpVtbl->Unmap(s_wb[i], 0, &wr);
            /* We wrote this memory ourselves: refresh its fingerprint, or the next frame would
             * take it for a texture the game wrote there and retire the RT (black scene). */
            if (r->gcs_frame) r->gcs = off_rt_guest_csum(r);
        }
        if (s_wbstat) anomcap_frame(ac_sum, s_d3d.vp_parity ^ 1);
    else { static int acx = -1; if (acx < 0) acx = getenv("ANOMCAP") ? 1 : 0;   /* without WBSTAT: draw-list blips only, no pictures */
           if (acx) anomcap_frame(-1.0, s_d3d.vp_parity ^ 1); }
    }
    if (wb_defer_on() && !s_ip_replay) s_wbcur = wb_set_now ^ 1;   /* BOZ_GPU_OVERLAP: next real frame, other set */
    else s_wbcur = wb_set_now;
    #undef s_wb
    #undef s_wb_cap

    /* D3D12_IQ=1: drain the debug layer's message queue after submitting the
     * frame. The legacy (is_vp=0) DrawInstanced path silently produced ZERO
     * pixels in flOw's render injection while ClearRenderTargetView worked, and
     * every input (verts, offsets, layout, MVP, PSO, root sig, depth, cull) was
     * verified correct -- so the only remaining explanation is a validation
     * error the debug layer is swallowing. Off unless the env var is set. */
    { static int _iq = -1;
      if (_iq < 0) { const char* e = getenv("D3D12_IQ"); _iq = e ? 1 : 0; }
      if (_iq && s_d3d.device) {
        ID3D12InfoQueue* iq = NULL;
        if (SUCCEEDED(s_d3d.device->lpVtbl->QueryInterface(
                s_d3d.device, &IID_ID3D12InfoQueue, (void**)&iq)) && iq) {
            UINT64 n = iq->lpVtbl->GetNumStoredMessages(iq);
            static int _printed = 0;
            for (UINT64 mi = 0; mi < n && _printed < 400; mi++) {
                SIZE_T len = 0;
                iq->lpVtbl->GetMessage(iq, mi, NULL, &len);
                D3D12_MESSAGE* m = (D3D12_MESSAGE*)malloc(len);
                /* id 820 = clear value differs from the resource's optimized one: harmless, and
                 * it used to use up the whole print budget before any real error. */
                if (m && SUCCEEDED(iq->lpVtbl->GetMessage(iq, mi, m, &len)) && (int)m->ID != 820) {
                    fprintf(stderr, "[D3D12-IQ][sev=%d id=%d] %s\n",
                            (int)m->Severity, (int)m->ID, m->pDescription);
                    _printed++;
                }
                free(m);
            }
            if (n) iq->lpVtbl->ClearStoredMessages(iq);
            iq->lpVtbl->Release(iq);
            fflush(stderr);
        }
      } }

    if (s_sc_dump_pending) {
        s_sc_dump_pending = 0;
        wait_for_gpu();
        s_dump_name = "screencopy";
        dump_backbuffer_bmp();
        s_dump_name = NULL;
    }
    if (dumping) {
        /* DRAWLOG=<file>: every draw of each dumped frame (tagged with the dump's number), to
         * diff a bad frame against its neighbours: target, size, shader, textures, whether it
         * was drawn and with which pipeline (pso 1 = its own, <= 0 = fallback; why code). */
        { static FILE* dl; static int dl_init;
          if (!dl_init) { dl_init = 1; const char* e = getenv("DRAWLOG"); if (e) dl = fopen(e, "w"); }
          if (dl) {
              extern int g_dump_next_idx;
              { extern void cellGcm_diag_take(u32 out[12]); u32 dg[12] = {0};
                if (!s_ip_replay) cellGcm_diag_take(dg);
                /* wraps / longest wrap wait ms / frame-lock give-ups / early recycle returns since the last real
                 * frame; walker position, put and frame-lock state when this frame was shown */
                fprintf(dl, "F %d frame %llu draws %u replay %d wraps %u wrapms %u semagive %u recearly %u get %X put %X semawait %u overrun %u backlog %u throttled %u thrms %u tailskip %u%c",
                        g_dump_next_idx, (unsigned long long)s_d3d.frame_count, s_last_frame_draws, s_ip_replay,
                        dg[0], dg[1], dg[2], dg[3], dg[4], dg[5], dg[6], dg[7] & 0xFFFFu, dg[7] >> 16, dg[8], dg[9], dg[10], 10); }
              for (u32 d = 0; d < s_last_frame_draws && d < MAX_DRAWS; d++) {
                  const D3D12DrawRecord* r = &s_d3d.draws[d];
                  if (r->is_clear) fprintf(dl, "cc=%.2f,%.2f,%.2f,%.2f fl=%X ", (double)r->cc[0], (double)r->cc[1],
                                           (double)r->cc[2], (double)r->cc[3], r->clr_flags);
                  fprintf(dl, "map=%d ", (s_ip_map && d < s_ip_n) ? s_ip_map[d] : -9);
                  fprintf(dl, "%u %s rt=%X %ux%u vp=%u,%u,%u,%u fp=%08X n=%u%s drawn=%d pso=%d bl=%X cm=%X tex=",
                          d, r->is_clear ? "CLR" : r->is_copy ? "CPY" : r->is_vp ? "VP" : "--",
                          r->rt_off, r->rt_w, r->rt_h, r->vp_x, r->vp_y, r->vp_w, r->vp_h, r->fp_hash,
                          r->indexed ? r->index_count : r->vertex_count, r->indexed ? "i" : "",
                          r->rp_frame == (u32)s_d3d.frame_count, r->rp_pso, r->blend_key, r->cmask);
                  /* what the draw was given, as copied when it was recorded: vertex bytes, vertex constants,
                   * indices (FNV hashes; real frames only; the half this frame's records went to) */
                  static int dlh = -1; if (dlh < 0) { const char* e = getenv("DRAWLOG_HASH"); dlh = e ? atoi(e) : 0; }   /* slow: reads upload memory */
                  if (dlh == 2 && !s_ip_replay && !r->is_clear && !r->is_copy && (r->rt_off == 0 || (!r->indexed && r->vertex_count <= 64))) {
                      /* DRAWLOG_HASH=2: light -- display-target draws only, the first bytes only */
                      const int par = s_d3d.vp_parity ^ 1;
                      u32 vh = 0, ch = 0;
                      if (r->raw && s_d3d.vp_raw_mapped && r->raw_base + 256u <= VP_RAW_MAX) {
                          const u8* q = (const u8*)s_d3d.vp_raw_mapped + (u64)par * VP_RAW_MAX + r->raw_base;
                          vh = 2166136261u; for (u32 k = 0; k < 256u; k += 4) { u32 v; memcpy(&v, q + k, 4); vh ^= v; vh *= 16777619u; }
                      } else if (!r->raw && r->is_vp && s_d3d.vp_vb_mapped && (u64)r->vb_byte_offset + 512u <= (u64)VP_MAXV * 256u) {
                          const u8* q = (const u8*)s_d3d.vp_vb_mapped + (u64)par * VP_MAXV * 256u + r->vb_byte_offset;
                          vh = 2166136261u; for (u32 k = 0; k < 512u; k += 4) { u32 v; memcpy(&v, q + k, 4); vh ^= v; vh *= 16777619u; }
                      }
                      if (r->cb_slot < MAX_DRAWS && s_d3d.vp_cb_mapped) {
                          const u8* q = (const u8*)s_d3d.vp_cb_mapped + ((u64)par * MAX_DRAWS + r->cb_slot) * VP_CB_STRIDE;
                          ch = 2166136261u; for (u32 k = 0; k < 512u; k += 4) { u32 v; memcpy(&v, q + k, 4); ch ^= v; ch *= 16777619u; }
                      }
                      u32 tcs = 0;   /* the first 4 KB of texture 0's guest memory now */
                      if (r->tex[0].set && r->tex[0].off) { extern uint8_t* vm_base; u32 nb = r->tex[0].w * r->tex[0].h; if (nb > 4096u) nb = 4096u;
                          if (vm_base && nb) tcs = tex_csum(vm_base + r->tex[0].off, nb); }
                      fprintf(dl, "vh=%08X ch=%08X ih=%08X disp=%X raw=%d trc=%08X ", vh, ch, 0u, r->disp_off, r->raw, tcs);
                  }
                  if (dlh == 1 && !s_ip_replay && !r->is_clear && !r->is_copy) {
                      const int par = s_d3d.vp_parity ^ 1;
                      u32 vh = 0, ch = 0, ih = 0;
                      if (r->raw && s_d3d.vp_raw_mapped && r->raw_base + 4096u <= VP_RAW_MAX) {
                          const u8* q = (const u8*)s_d3d.vp_raw_mapped + (u64)par * VP_RAW_MAX + r->raw_base;
                          vh = 2166136261u; for (u32 k = 0; k < 4096u; k += 4) { u32 v; memcpy(&v, q + k, 4); vh ^= v; vh *= 16777619u; }
                      } else if (!r->raw && r->is_vp && s_d3d.vp_vb_mapped) {
                          const u32 nv = r->vertex_count < 64 ? r->vertex_count : 64;
                          if ((u64)r->vb_byte_offset + (u64)nv * 256u <= (u64)VP_MAXV * 256u) {
                              const u8* q = (const u8*)s_d3d.vp_vb_mapped + (u64)par * VP_MAXV * 256u + r->vb_byte_offset;
                              vh = 2166136261u; for (u32 k = 0; k < nv * 256u; k += 4) { u32 v; memcpy(&v, q + k, 4); vh ^= v; vh *= 16777619u; }
                          }
                      }
                      if (r->cb_slot < MAX_DRAWS && s_d3d.vp_cb_mapped) {
                          const u8* q = (const u8*)s_d3d.vp_cb_mapped + ((u64)par * MAX_DRAWS + r->cb_slot) * VP_CB_STRIDE;
                          ch = 2166136261u; for (u32 k = 0; k < VP_CB_STRIDE; k += 4) { u32 v; memcpy(&v, q + k, 4); ch ^= v; ch *= 16777619u; }
                      }
                      if (r->indexed && s_d3d.vp_ib_mapped && r->ib_start + r->index_count <= VP_IB_MAX) {
                          const u32* q = (const u32*)s_d3d.vp_ib_mapped + (u64)par * VP_IB_MAX + r->ib_start;
                          ih = 2166136261u; for (u32 k = 0; k < r->index_count; k++) { ih ^= q[k]; ih *= 16777619u; }
                      }
                      fprintf(dl, "vh=%08X ch=%08X ih=%08X disp=%X raw=%d ", vh, ch, ih, r->disp_off, r->raw);
                  }
                  for (int u = 0; u < D3D_TEX_UNITS; u++)
                      if (r->tex[u].set) { extern int cellGcmOffsetIsDisplay(u32 offset);
                          fprintf(dl, "%d:%X/%ux%u/%X/rt%d%s ", u, r->tex[u].raw, r->tex[u].w, r->tex[u].h,
                                  r->tex[u].fmt, r->tex_rt[u], cellGcmOffsetIsDisplay(r->tex[u].raw) ? "/DISP" : ""); }
                  fputc(10, dl);
              }
              fflush(dl);
          } }
        wait_for_gpu();            /* ensure the copy finished before mapping */
        dump_backbuffer_bmp();
        s_d3d.dump_frames_left--;
    }

    if (s_rtsave_state) {
        fprintf(stderr, "[RTT_SAVERT] writing rt_save.bmp %ux%u\n", s_rtsave_w, s_rtsave_h);
        if (!dumping) { double _g = perf_on() ? perf_now() : 0.0;
                        wait_for_gpu();
                        if (perf_on()) s_perf_gpu += perf_now() - _g; }
        void* mp = NULL; D3D12_RANGE rr = {0, (SIZE_T)s_rtsave_pitch * s_rtsave_h};
        if (SUCCEEDED(s_rtsave_buf->lpVtbl->Map(s_rtsave_buf, 0, &rr, &mp)) && mp) {
            FILE* f = fopen("rt_save.bmp", "wb");
            if (f) {
                u32 w = s_rtsave_w, h = s_rtsave_h;
                u32 rowb = (w * 3 + 3) & ~3u;
                u32 datasz = rowb * h;
                u8 hdr[54] = {0};
                hdr[0]='B'; hdr[1]='M';
                *(u32*)(hdr+2) = 54 + datasz; *(u32*)(hdr+10) = 54;
                *(u32*)(hdr+14) = 40; *(int*)(hdr+18) = (int)w; *(int*)(hdr+22) = (int)h;
                *(u16*)(hdr+26) = 1; *(u16*)(hdr+28) = 24; *(u32*)(hdr+34) = datasz;
                fwrite(hdr, 1, 54, f);
                u8* line = (u8*)malloc(rowb);
                for (int y = (int)h - 1; y >= 0; y--) {
                    const u8* srow = (const u8*)mp + (u64)y * s_rtsave_pitch;
                    memset(line, 0, rowb);
                    for (u32 x = 0; x < w; x++) {
                        float rv, gv, bv;
                        if (s_rtsave_dxgi == DXGI_FORMAT_R16G16B16A16_FLOAT) {
                            const u16* hp16 = (const u16*)(srow + (u64)x * 8);
                            /* crude half->float: sign|exp|mant */
                            float v[3];
                            for (int c2 = 0; c2 < 3; c2++) {
                                u16 hv = hp16[c2];
                                u32 sign = (hv >> 15) & 1, exp = (hv >> 10) & 0x1F, man = hv & 0x3FF;
                                float fv;
                                if (exp == 0) fv = (float)man / 16777216.0f;
                                else { u32 fb = (sign << 31) | ((exp - 15 + 127) << 23) | (man << 13);
                                       memcpy(&fv, &fb, 4); }
                                v[c2] = fv;
                            }
                            rv = v[0]; gv = v[1]; bv = v[2];
                        } else if (s_rtsave_dxgi == DXGI_FORMAT_R32G32B32A32_FLOAT) {
                            const float* fp32 = (const float*)(srow + (u64)x * 16);
                            rv = fp32[0]; gv = fp32[1]; bv = fp32[2];
                        } else {
                            const u8* p8 = srow + (u64)x * 4;
                            rv = p8[0] / 255.0f; gv = p8[1] / 255.0f; bv = p8[2] / 255.0f;
                        }
                        /* RTT_SAVEA=1: show the alpha lane in RED (gates
                         * like wave's mask.w live there). */
                        if (getenv("RTT_SAVEA")) {
                            float av;
                            if (s_rtsave_dxgi == DXGI_FORMAT_R16G16B16A16_FLOAT) {
                                const u16* hp16 = (const u16*)(srow + (u64)x * 8);
                                u16 hv = hp16[3];
                                u32 sign = (hv >> 15) & 1, exp = (hv >> 10) & 0x1F, man = hv & 0x3FF;
                                if (exp == 0) av = (float)man / 16777216.0f;
                                else { u32 fb = (sign << 31) | ((exp - 15 + 127) << 23) | (man << 13);
                                       memcpy(&av, &fb, 4); }
                            } else if (s_rtsave_dxgi == DXGI_FORMAT_R32G32B32A32_FLOAT) {
                                av = ((const float*)(srow + (u64)x * 16))[3];
                            } else {
                                av = (srow + (u64)x * 4)[3] / 255.0f;
                            }
                            rv = av;
                        }
                        /* |v| tonemap so signed heights are visible */
                        float ar = rv < 0 ? -rv : rv, ag = gv < 0 ? -gv : gv, ab = bv < 0 ? -bv : bv;
                        if (ar > 1) ar = 1; if (ag > 1) ag = 1; if (ab > 1) ab = 1;
                        line[x*3+0] = (u8)(ab * 255.0f);
                        line[x*3+1] = (u8)(ag * 255.0f);
                        line[x*3+2] = (u8)(ar * 255.0f);
                    }
                    fwrite(line, 1, rowb, f);
                }
                free(line);
                fclose(f);
                printf("[D3D12] wrote rt_save.bmp (%ux%u dxgi=%u)\n", w, h, s_rtsave_dxgi);
            }
            s_rtsave_buf->lpVtbl->Unmap(s_rtsave_buf, 0, NULL);
        }
        s_rtsave_state = 0;
    }

    /* rsxcap: snapshot whole frames (backbuffer + every offscreen RT + a draw
     * manifest) at RSX_CAP=start[:count[:stride]] frame_counts. Runs before the
     * present transition would matter -- the backbuffer is in PRESENT here and
     * is restored to PRESENT after each readback. */
    /* BoZ: RSX_CAP_GATE=<file> -- capture the next frame with draws whenever
     * <file> exists, then delete it. Lets an external driver ask for a capture
     * at a moment it chose (e.g. 30 s into a battle) without frame arithmetic.
     * Captures land in RSX_CAP_DIR/frame_NN from NN = 50 upwards. */
    { static const char* gate = (const char*)1; static unsigned ng = 0; static int pend = 0;
      if (gate == (const char*)1) gate = getenv("RSX_CAP_GATE");
      if (gate && !pend) {
          FILE* g = fopen(gate, "rb");
          if (g) { fclose(g); remove(gate); pend = 1;
                   fprintf(stderr, "[CAPGATE] request seen (frame %llu, %u draws)%c",
                           (unsigned long long)s_d3d.frame_count, s_dbg_last_draws, 10); }
      }
      if (pend) {   /* act at once: waiting for draws > 0 latched forever in battle */
          pend = 0;
          /* Default: one CELLMARK backbuffer dump next frame (needs the dump
           * readback armed: CELLMARK_DUMP=1 CELLMARK_DUMP_SKIP=999999999).
           * RSX_CAP_GATE_FULL=1: full rsxcap instead (after the first one in
           * a battle the gate stopped firing -- unresolved). */
          if (getenv("RSX_CAP_GATE_FULL")) rsx_capture_frame(fi, s_dbg_last_draws, 50 + ng++);
          else { s_d3d.dump_skip_left = 0; s_d3d.dump_frames_left++; }
      } }
    /* BoZ: RSX_CAP_FULLGATE=<file> -- when <file> appears, delete it and take
     * RSX_CAP_GATE_N (default 4) CONSECUTIVE full rsxcaps, so a frame that
     * renders wrong can be diffed op-for-op against its neighbours. */
    { static const char* fg = (const char*)1; static int burst = 0, bn = 4; static unsigned fidx = 100;
      if (fg == (const char*)1) { fg = getenv("RSX_CAP_FULLGATE");
                                  const char* e = getenv("RSX_CAP_GATE_N"); if (e) bn = atoi(e); }
      if (fg && !burst) {
          FILE* g = fopen(fg, "rb");
          if (g) { fclose(g); remove(fg); burst = bn;
                   fprintf(stderr, "[CAPGATE] full burst x%d at frame %llu%c", bn,
                           (unsigned long long)s_d3d.frame_count, 10); }
      }
      if (burst > 0) { burst--; rsx_capture_frame(fi, s_dbg_last_draws, fidx++); } }
    { const char* cap = getenv("RSX_CAP");
      if (cap) {
        static int s_cap_parsed = 0;
        static u32 s_cap_start = 0, s_cap_count = 1, s_cap_stride = 1, s_cap_done = 0;
        if (!s_cap_parsed) {
            s_cap_parsed = 1;
            u32 a = 0, b = 1, c = 1;
            int n = sscanf(cap, "%u:%u:%u", &a, &b, &c);
            s_cap_start  = (n >= 1 && a) ? a : 200;
            s_cap_count  = (n >= 2 && b) ? b : 1;
            s_cap_stride = (n >= 3 && c) ? c : 1;
        }
        if (s_cap_done < s_cap_count) {
            u32 target = s_cap_start + s_cap_done * s_cap_stride;
            /* BoZ: RSX_CAP_MINOPS=<n> -- capture only frames with >= n ops, so a
             * heavy 3D frame is caught regardless of how long loading took. */
            static int s_cap_min = -1;
            if (s_cap_min < 0) { const char* e = getenv("RSX_CAP_MINOPS"); s_cap_min = e ? atoi(e) : 1; }
            if (s_d3d.frame_count >= target && (int)s_dbg_last_draws >= s_cap_min) {
                rsx_capture_frame(fi, s_dbg_last_draws, s_cap_done);
                s_cap_done++;
            }
        }
      } }

    /* Present */
    { const double p0 = perf_now();
      if (s_present_this_frame) {
          dm_output_pass(fi);   /* game image -> window size, + the F9 menu */
          s_d3d.swap_chain->lpVtbl->Present(s_d3d.swap_chain, 1, 0); /* vsync */
      }   /* skipped for an offscreen-only batch */
      const double p1 = perf_now();
      move_to_next_frame();
      if (s_ip_replay) { g_ip_present_ms += (p1 - p0) * 1000.0; g_ip_gpu_ms += (perf_now() - p1) * 1000.0; }
      if (times_on_b()) times_frame_done(p0, p1, perf_now());
      /* BOZ_PRESENTLOG=<file> (benchmarks): one 16-byte record per presented frame -- double ms (perf clock, after
       * Present returned), u32 in-between flag, u32 draws -- for average / 1 % low fps and frame-time spread
       * (scratchuditench.py). */
      { static FILE* pl; static int pli; static unsigned pn;
        if (!pli) { pli = 1; const char* e = getenv("BOZ_PRESENTLOG"); if (e && *e) pl = fopen(e, "wb"); }
        if (pl && s_present_this_frame) {
            struct { double t; u32 rep, draws; } r = { p1 * 1000.0, (u32)s_ip_replay, s_ip_replay ? s_ip_n : s_last_frame_draws };
            fwrite(&r, sizeof r, 1, pl);
            if ((++pn & 255u) == 0) fflush(pl);
        } } }

    s_d3d.frame_count++;

    /* RPCS3-style titlebar stats, refreshed once a second: presented FPS,
     * draw count of the last frame, and the backbuffer size. */
    {
        static ULONGLONG s_tt0 = 0;
        static u64 s_tframes = 0;
        s_tframes++;
        ULONGLONG tnow = GetTickCount64();
        if (s_tt0 == 0) s_tt0 = tnow;
        if (tnow - s_tt0 >= 1000 && s_d3d.hwnd) {
            extern char g_rsx_title_base[128];
            char tb[256];
            snprintf(tb, sizeof(tb), "%s | FPS: %.2f (target %d) | F9: settings | draws: %u | %ux%u",
                     g_rsx_title_base,
                     s_tframes * 1000.0 / (double)(tnow - s_tt0),
                     s_ip_k >= 2 ? s_ip_k * 30 : 30,
                     s_dbg_last_draws, S_PW, S_PH);
            SetWindowTextA(s_d3d.hwnd, tb);
            s_tframes = 0;
            s_tt0 = tnow;
        }
    }
}

/* ---------------------------------------------------------------------------
 * RSX backend callbacks
 * -----------------------------------------------------------------------*/

static int d3d12_init(void* ud, u32 width, u32 height)
{
    (void)ud;
    printf("[D3D12] Backend init(%ux%u)\n", width, height);
    return 0;
}

static void d3d12_shutdown(void* ud)
{
    (void)ud;
    printf("[D3D12] Backend shutdown\n");
}

static void d3d12_begin_frame(void* ud)
{
    (void)ud;
}

static void d3d12_end_frame(void* ud)
{
    (void)ud;
}

static u32 s_dbg_clears_since_present = 0;   /* CELLMARK_BLINKDBG */
static u32 s_clear_presents = 0;   /* presents issued at clear (frame boundary) */

/* FRAME_BUDGET=1: how much geometry a guest frame actually asks for, versus
 * what the per-frame vertex buffer can hold. A frame that overflows is silently
 * truncated -- the tail of the scene never renders -- which reads as "the object
 * is missing" rather than "the batch is too small". */

static int blink_dbg(void)
{
    static int v = -1;
    if (v < 0) v = getenv("CELLMARK_BLINKDBG") ? 1 : 0;
    return v;
}

static void d3d12_present(void* ud, u32 buffer_id)
{
    (void)ud;
    (void)buffer_id;

    if (blink_dbg())
        printf("[PRESENT] draws=%u clears_since_last=%u\n",
               s_d3d.draw_count, s_dbg_clears_since_present);
    s_dbg_clears_since_present = 0;

    /* An accumulated batch with draws but NONE targeting a display buffer is
     * offscreen pass work only (demosaic flips once per effect pass): showing
     * it would strobe the bare backbuffer clear. Keep accumulating -- the
     * composite draw that targets the display presents the whole chain, in
     * order, in one command list. Empty batches still present (boot/idle). */
    /* Only the display buffer being FLIPPED is the backbuffer. BoZ composites
     * into buffer X, flips X, and in the same batch renders a 640x360 scratch
     * pass into the other display buffer; merging both into one backbuffer
     * stamped a black quarter-screen block over battle frames. Draws aimed at
     * a non-flipped display buffer go to an offscreen RT of their own.
     * DISP_MERGE=1 = old. */
    { extern u32 cellGcmDisplayBufferOffset(u32 id);
      static int merge = -1; if (merge < 0) merge = getenv("DISP_MERGE") ? 1 : 0;
      u32 flip_off = cellGcmDisplayBufferOffset(buffer_id);
      if (!merge && flip_off != 0xFFFFFFFFu)
          for (u32 _i = 0; _i < s_d3d.draw_count && _i < MAX_DRAWS; _i++) {
              D3D12DrawRecord* r = &s_d3d.draws[_i];
              if (r->rt_off == 0 && r->disp_off && r->disp_off != flip_off && !r->is_copy)
                  r->rt_off = r->disp_off;
          } }
    int flip_has_display = (s_d3d.draw_count == 0);
    for (u32 _i = 0; _i < s_d3d.draw_count && _i < MAX_DRAWS; _i++)
        if (!s_d3d.draws[_i].is_clear &&
            (s_d3d.draws[_i].rt_off == 0 ||
             /* depth-only pass (colour target NONE): it used to land on the
              * backbuffer and so presented its batch; keep that pacing */
             (s_d3d.draws[_i].rt_off & 0x80000010u) == 0x80000010u)) {
            flip_has_display = 1;
            break;
        }

    if (s_d3d.initialized && flip_has_display)
        { s_rf_path = 1; render_frame(); }

    /* FPS tracking */
    ULONGLONG now = GetTickCount64();
    if (now - s_d3d.last_fps_time >= 1000) {
        s_d3d.fps = (u32)s_d3d.frame_count; /* rough estimate */
        s_d3d.last_fps_time = now;
        s_d3d.frame_count = 0;
    }
}

static void d3d12_clear(void* ud, u32 flags, u32 color, float depth, u8 stencil)
{
    (void)ud;
    (void)flags;
    (void)depth;
    (void)stencil;

    /* Convert RSX ARGB u32 to float[4] RGBA */
    float cc[4];
    cc[0] = ((color >> 16) & 0xFF) / 255.0f; /* R */
    cc[1] = ((color >> 8) & 0xFF) / 255.0f;  /* G */
    cc[2] = (color & 0xFF) / 255.0f;          /* B */
    cc[3] = ((color >> 24) & 0xFF) / 255.0f;  /* A */
    /* CLEAR_RGB=r,g,b: override the guest clear colour. Black holes (geometry
     * that never rasterized) and black pixels a shader really wrote look
     * identical against a black clear; this separates them in one run. */
    { static int _cinit = 0; static float _co[3]; static int _con = 0;
      if (!_cinit) { _cinit = 1; const char* e = getenv("CLEAR_RGB");
          if (e && sscanf(e, "%f,%f,%f", &_co[0], &_co[1], &_co[2]) == 3) _con = 1; }
      if (_con) { cc[0] = _co[0]; cc[1] = _co[1]; cc[2] = _co[2]; } }

    u32 rt_w = 0, rt_h = 0, mrt[3] = {0, 0, 0};
    u32 rt = current_rt_off(&rt_w, &rt_h, mrt);

    /* CLEAR_SURFACE mask: 0x01 Z, 0x02 stencil, 0xF0 colour R/G/B/A. A depth/
     * stencil-only clear must not touch colour: BoZ clears Z on its composite
     * target right after tone-mapping the 3D scene into it, and treating that
     * as a colour clear wiped every menu and battle background to black. */
    const int clears_color = (flags & 0xF0u) != 0;
    { long tf = g_depthtrace_frame;
      if (tf >= 0 && (long)s_d3d.frame_count >= tf && (long)s_d3d.frame_count <= tf + 1)
          fprintf(stderr, "[ZT] f=%llu CLEAR mask=0x%X depth=%f zeta=0x%X rt=0x%X\n",
                  (unsigned long long)s_d3d.frame_count, flags, depth,
                  s_d3d.current_rsx_state ? s_d3d.current_rsx_state->surface_zeta_offset : 0, rt); }
    /* Depth/stencil clears of an offscreen target are kept as ordered ops
     * (replayed into the depth buffer, colour untouched). They used to be
     * dropped, and the depth buffer was wiped on every colour-target switch
     * instead -- which threw away the scene's depth whenever BoZ changed
     * targets mid-frame: far trees showed through mountains and units
     * through walls. DEPTH_RTCLEAR=1 = old. */
    static int rtclr = -1; if (rtclr < 0) rtclr = getenv("DEPTH_RTCLEAR") ? 1 : 0;
    if (!clears_color && rt != 0 && (rtclr || !(flags & 3u))) return;

    /* An OFFSCREEN clear is just an ordered op in the current frame's pass
     * chain (demosaic clears each effect pass's surface) -- record it, don't
     * touch the frame boundary. */
    if (rt != 0) {
        if (DRAW_ROOM()) {
            D3D12DrawRecord* dr = &s_d3d.draws[s_d3d.draw_count++];
            memset(dr, 0, sizeof(*dr));
            dr->is_vp = 1; dr->is_clear = 1; dr->tex_slot = -1;
            dr->clr_flags = rtclr ? 0xF0u : flags;
            dr->clr_depth = depth; dr->clr_stencil = stencil;
            dr->zeta = s_d3d.current_rsx_state ? s_d3d.current_rsx_state->surface_zeta_offset : 0;
            dr->blend_color = s_d3d.current_rsx_state ? s_d3d.current_rsx_state->blend_color : 0;
            dr->aa_ctl = s_d3d.current_rsx_state ? s_d3d.current_rsx_state->aa_control : 0;
            dr->surf_fmt = s_d3d.current_rsx_state ? s_d3d.current_rsx_state->surface_format : 0;
            dr->rt_off = rt; memcpy(dr->rt_mrt, mrt, sizeof(mrt));
            dr->rt_w = rt_w; dr->rt_h = rt_h;
            dr->rt_fmt = s_d3d.current_rsx_state ? s_d3d.current_rsx_state->surface_format : 0;
            if (s_d3d.current_rsx_state) {   /* clears are clipped to the scissor (clr_rect) */
                dr->sc_x = s_d3d.current_rsx_state->scissor_x; dr->sc_y = s_d3d.current_rsx_state->scissor_y;
                dr->sc_w = s_d3d.current_rsx_state->scissor_w; dr->sc_h = s_d3d.current_rsx_state->scissor_h;
            }
            memcpy(dr->cc, cc, sizeof(cc));
        }
        return;
    }

    if (clears_color) memcpy(s_d3d.clear_color, cc, sizeof(cc));

    /* A DISPLAY clear marks the start of a new visible frame. If a completed
     * frame is still accumulated (the drain gulped across a frame boundary --
     * guaranteed at the FIFO ring wrap, where rest-of-frame-N + clear-N+1
     * arrive in one batch), PRESENT it now instead of discarding it. Only a
     * batch that actually contains DISPLAY draws is a completed frame: a
     * batch of offscreen pass work (render-to-texture) must keep accumulating
     * until its composite draw arrives, or the screen strobes intermediates. */
    int have_display_draws = 0;
    for (u32 i = 0; i < s_d3d.draw_count && i < MAX_DRAWS; i++)
        if (!s_d3d.draws[i].is_clear && s_d3d.draws[i].rt_off == 0) {
            have_display_draws = 1;
            break;
        }
    if (!have_display_draws)
        return;   /* keep accumulating the in-progress frame */

    /* A title that DOUBLE-BUFFERS the display (DeferredShading clears both
     * 0x0 and 0x440000 per frame, plus a HUD pass) issues several display
     * clears per real frame -- treating each as a boundary presented the
     * 1-2-draw intermediates, strobing black between the full 146-draw
     * frames. Anchor the boundary to the FLIP instead: only present once a
     * cellGcmSetFlip has landed since the last present. Titles that flip once
     * per frame (wave/cellmark/gcmcube) are unaffected -- their single
     * display clear still follows their single flip. Fall back to the old
     * clear-only heuristic for titles that never flip (fc stays 0). */
    static u32 s_frame_draws_max = 0;   /* running max frame size (typical full frame) */
    if (s_d3d.draw_count > s_frame_draws_max) s_frame_draws_max = s_d3d.draw_count;
    {
        extern unsigned cellGcm_flip_request_count(void);
        static unsigned s_last_present_flip = 0;
        unsigned fc = cellGcm_flip_request_count();
        if (fc != 0) {
            if (fc == s_last_present_flip)
                return;   /* no flip since last present -> not a real boundary */
            /* A double-buffered title issues several display clears per flip
             * (DeferredShading: clear back-buffer, HUD pass, ...). They can
             * arrive in either order, so a small batch here may be an
             * intermediate that precedes the full frame's clear. Don't present
             * (or consume the flip) until the batch is a substantial fraction
             * of a full frame -- keep accumulating so the complete frame lands
             * in one present. Gauged against the running MAX frame size (not
             * the last, which a leaked tiny batch would poison), so it
             * self-scales per title with no fixed threshold. */
            if (s_frame_draws_max > 16 && s_d3d.draw_count < s_frame_draws_max / 4)
                return;   /* intermediate: keep accumulating, flip stays pending */
            s_last_present_flip = fc;
        }
    }

    /* RSX_ACCUM_FRAME=1: never present at a clear boundary, so every draw in a
     * guest frame accumulates into one image. A title that clears several times
     * per frame (render-to-texture passes) otherwise gets presented mid-scene,
     * and each captured frame holds only a slice of the geometry -- the floor in
     * one, a wall in the next -- which makes a single model impossible to see. */
    { static int accum = -1;
      if (accum < 0) { const char* e = getenv("RSX_ACCUM_FRAME"); accum = e ? atoi(e) : 0; }
      if (accum) return; }
    if (s_d3d.initialized) {
        if (blink_dbg())
            printf("[CLEAR] presenting %u accumulated draws at frame boundary\n",
                   s_d3d.draw_count);
        s_rf_path = 2; render_frame();
        s_clear_presents++;
    }
    s_dbg_clears_since_present++;
    s_d3d.draw_count   = 0;
    s_d3d.vb_offset    = 0;
    s_d3d.vp_vb_offset = 0;
    s_d3d.vp_ib_offset = 0;
    s_d3d.vp_raw_off = 0;
}

static void d3d12_set_render_target(void* ud, const rsx_state* state)
{
    (void)ud;
    s_d3d.current_rsx_state = state;
    /* Log only the first few; set_render_target is called every frame and
     * floods the log otherwise. */
    static int s_count = 0;
    if (s_count < 5) {
        printf("[D3D12] set_render_target(%ux%u)\n",
               state->surface_clip_w, state->surface_clip_h);
        s_count++;
    }
}

static void d3d12_set_viewport(void* ud, const rsx_state* state)
{
    (void)ud;
    /* TODO: update D3D12 viewport from RSX state */
    (void)state;
}

/* Our host vertex layout for the fallback path: position (xyz) + color (rgba)
 * + texcoord (uv), 36 bytes. (The real VP path feeds raw float4 attrib0.) */
typedef struct { float x, y, z; float r, g, b, a; float u, v; } BasicVertex;


/* Read one RSX vertex (by absolute vertex index) from guest memory into our
 * host layout. Position is attrib 0 (float3+), color is attrib 3 (ubyte4 or
 * float4); missing attribs default to opaque white. RSX stores each 32-bit
 * component big-endian, so every lane is byte-swapped. */
static void read_rsx_vertex(const rsx_state* state, u32 vindex, BasicVertex* out)
{
    extern uint8_t* vm_base;
    extern u32 cellGcmResolveOffset(u32);

    out->x = out->y = out->z = 0.0f;
    out->r = out->g = out->b = out->a = 1.0f;
    out->u = out->v = 0.0f;
    if (!state || !vm_base) return;

    const rsx_vertex_attrib* pos = &state->vertex_attribs[0];
    if (pos->enabled && pos->type == 2 /* float */ && pos->size >= 2) {
        u8* src = vm_base + cellGcmResolveOffset(pos->offset + vindex * pos->stride);
        out->x = rsx_rd_bef(src);
        out->y = rsx_rd_bef(src + 4);
        if (pos->size >= 3) out->z = rsx_rd_bef(src + 8);

        /* dbgfont (and similar 2D overlays) store screen positions biased far
         * outside clip space; their vertex program folds them back to clip
         * space using transform constants we don't execute. When a position is
         * well outside NDC, recover the fractional part as a normalized [0,1]
         * screen coord and map it to NDC (screen Y-down -> clip Y-up). In this
         * layout the attribute is [posX, posY, U, V] (size 4), so the last two
         * components are the atlas texcoords, not depth.
         * TODO: execute the real vertex-program / RSX viewport transform so
         * this is not needed. */
        if (out->x > 2.0f || out->x < -2.0f || out->y > 2.0f || out->y < -2.0f) {
            float sx = out->x - floorf(out->x);
            float sy = out->y - floorf(out->y);
            out->x = sx * 2.0f - 1.0f;
            out->y = 1.0f - sy * 2.0f;
            out->z = 0.0f;
            if (pos->size >= 4) {
                out->u = rsx_rd_bef(src + 8);   /* U */
                out->v = rsx_rd_bef(src + 12);  /* V */
            }
        }
    }

    const rsx_vertex_attrib* col = &state->vertex_attribs[3];
    if (col->enabled && col->size >= 3) {
        u8* src = vm_base + cellGcmResolveOffset(col->offset + vindex * col->stride);
        if (col->type == 4 /* ubyte */) {
            out->r = src[0] / 255.0f;
            out->g = src[1] / 255.0f;
            out->b = src[2] / 255.0f;
            out->a = (col->size >= 4) ? src[3] / 255.0f : 1.0f;
        } else if (col->type == 2 /* float */) {
            u32 fr, fg, fb, fa;
            memcpy(&fr, src,     4); fr = ((fr>>24)&0xFF)|((fr>>8)&0xFF00)|((fr<<8)&0xFF0000)|((fr<<24)&0xFF000000);
            memcpy(&fg, src + 4, 4); fg = ((fg>>24)&0xFF)|((fg>>8)&0xFF00)|((fg<<8)&0xFF0000)|((fg<<24)&0xFF000000);
            memcpy(&fb, src + 8, 4); fb = ((fb>>24)&0xFF)|((fb>>8)&0xFF00)|((fb<<8)&0xFF0000)|((fb<<24)&0xFF000000);
            memcpy(&out->r, &fr, 4); memcpy(&out->g, &fg, 4); memcpy(&out->b, &fb, 4);
            if (col->size >= 4) {
                memcpy(&fa, src + 12, 4); fa = ((fa>>24)&0xFF)|((fa>>8)&0xFF00)|((fa<<8)&0xFF0000)|((fa<<24)&0xFF000000);
                memcpy(&out->a, &fa, 4);
            }
        }
    }
}

/* Upload `count` sequential vertices [first, first+count). Returns the count
 * actually written (clamped to the remaining per-frame buffer). */
static u32 upload_vertices_from_rsx(u32 first, u32 count)
{
    BasicVertex* verts = (BasicVertex*)((u8*)s_d3d.vb_mapped + s_d3d.vb_offset);
    u32 max_verts = (MAX_VERTICES * VERTEX_STRIDE - s_d3d.vb_offset) / sizeof(BasicVertex);
    if (count > max_verts) count = max_verts;
    const rsx_state* state = s_d3d.current_rsx_state;
    for (u32 i = 0; i < count; i++)
        read_rsx_vertex(state, first + i, &verts[i]);
    s_d3d.vb_offset += count * sizeof(BasicVertex);
    return count;
}

/* Upload RSX QUADS (prim 8) as a triangle list: each 4-vertex quad v0..v3
 * (perimeter winding) splits into triangles (v0,v1,v2) and (v0,v2,v3).
 * D3D12 has no quad topology, so this expansion is how quads render at all.
 * Returns the number of triangle-list vertices emitted (6 per quad). */
static u32 upload_quads_from_rsx(u32 first, u32 count)
{
    const rsx_state* state = s_d3d.current_rsx_state;
    u32 quads = count / 4;
    u32 max_verts = (MAX_VERTICES * VERTEX_STRIDE - s_d3d.vb_offset) / sizeof(BasicVertex);
    if (quads * 6 > max_verts) quads = max_verts / 6;
    BasicVertex* verts = (BasicVertex*)((u8*)s_d3d.vb_mapped + s_d3d.vb_offset);
    u32 o = 0;
    for (u32 q = 0; q < quads; q++) {
        BasicVertex c[4];
        for (u32 k = 0; k < 4; k++)
            read_rsx_vertex(state, first + q * 4 + k, &c[k]);
        verts[o++] = c[0]; verts[o++] = c[1]; verts[o++] = c[2];
        verts[o++] = c[0]; verts[o++] = c[2]; verts[o++] = c[3];
    }
    s_d3d.vb_offset += o * sizeof(BasicVertex);
    return o;
}

/* Upload RSX QUADS as raw float4 attrib0 (byte-swapped) into vp_vb, expanded
 * to a triangle list (6 verts/quad). The decompiled vertex shader does the
 * transform. Returns emitted vertex count. */
/* Generic VP vertex: all 16 RSX vertex attributes, each converted to a float4
 * slot -- 256 bytes/vertex, input layout ATTRi @ i*16. Apps place attributes at
 * arbitrary indices (tiny3d: pos=a0 colour=a3 tex=a8; SDK gcm samples: pos=a0
 * colour=a1 tex=a2; dbgfont: a0..a2), so a hardcoded pos+colour pair can't
 * cover them: every enabled attrib is fetched from guest memory and converted
 * by its RSX type; disabled slots read (0,0,0,1). */
typedef struct { float v[4]; } VPSlot;
#define VP_VERT_STRIDE (16 * sizeof(VPSlot))   /* 256 */


void rsx_vtx_pos_dbg(const rsx_state* state, const float* v, u32 n);

/* Fill all 16 attribute slots for one vertex. The per-attribute work lives in
 * rsx_vertex_fetch.c so the Metal and null backends read guest vertices the
 * same way this one does, rather than each porting the logic again. */
/* Only the attributes the bound vertex program reads (SET_VERTEX_ATTRIB_INPUT_
 * MASK, 0x1FF0). Fetching and converting all 16 slots for every vertex was
 * ~45% of a BoZ battle frame; its programs read 3-6. Slots left unwritten hold
 * stale data the shader never looks at. VTX_ALLATTR=1 = old. */
static u32 vp_fetch_mask(const rsx_state* state)
{
    static int all = -1; if (all < 0) all = getenv("VTX_ALLATTR") ? 1 : 0;
    u32 m = state->vertex_attrib_input_mask & 0xFFFFu;
    return (all || !m) ? 0xFFFFu : (m | 1u);
}

static void read_vp_vertex(const rsx_state* state, u32 vi, VPSlot* out16)
{
    const u32 m = vp_fetch_mask(state);
    for (int i = 0; i < 16; i++) {
        if (!(m & (1u << i))) continue;
        rsx_fetch_attrib(state, i, vi, out16[i].v);
        if (i == 0) {
            const rsx_vertex_attrib* a = &state->vertex_attribs[0];
            u32 n = a->size ? a->size : 4; if (n > 4) n = 4;
            rsx_vtx_pos_dbg(state, out16[0].v, n);
        }
    }
}

/* VTX_POS=<N>: print the first fetched position of the first N draws. A guest
 * vertex array that resolves to the wrong memory reads as garbage/denormals, and
 * that is indistinguishable from "the shader is wrong" without seeing the input. */
void rsx_vtx_pos_dbg(const rsx_state* state, const float* v, u32 n)
{
    static int cap = -1, seen = 0;
    if (cap < 0) { const char* e = getenv("VTX_POS"); cap = e ? atoi(e) : 0; }
    if (!cap || seen >= cap) return;
    seen++;
    const rsx_vertex_attrib* a = &state->vertex_attribs[0];
    fprintf(stderr, "[VTXPOS] a0 off=0x%X stride=%u size=%u type=%u -> (%g, %g, %g, %g)\n",
            a->offset, a->stride, a->size, a->type,
            v[0], v[1], v[2], v[3]);   /* all four: masking by `size` hid whether w survived */
}

static void vp_attrs_dbg(const rsx_state* state)
{
    if (!getenv("VP_ATTRS")) return;
    /* VP_ATTRS_FP=<hex shader_program>: dump only the draws that use one
     * fragment program. Without it the first six draws are whatever the frame
     * happens to start with, which is never the mesh being investigated. */
    { static const char* e = (const char*)1; static u32 want = 0;
      if (e == (const char*)1) { e = getenv("VP_ATTRS_FP");
          want = e ? (u32)strtoul(e, NULL, 0) : 0; }
      if (want && (!state || state->shader_program != want)) return; }
    /* Dedupe by the set of enabled attributes rather than printing the first
     * few draws: one fragment program can be used by meshes with different
     * vertex layouts, and a mesh missing an attribute takes the constant
     * register instead -- which is exactly the case worth seeing. */
    { u32 mask = 0;
      for (int i = 0; i < 16; i++) if (state->vertex_attribs[i].enabled) mask |= 1u << i;
      static u32 seen[16]; static int ns = 0;
      for (int i = 0; i < ns; i++) if (seen[i] == mask) return;
      if (ns >= 16) return;
      seen[ns++] = mask; }
    fprintf(stderr, "[VPATTR] --- fp=0x%X ---%c", state->shader_program, 10);
    fprintf(stderr, "[VPATTR] divider_op=0x%08X\n", state->frequency_divider_op);
    for (int i = 0; i < 16; i++) {
        const rsx_vertex_attrib* a = &state->vertex_attribs[i];
        if (a->enabled) fprintf(stderr, "[VPATTR] a%d off=0x%X stride=%u size=%u type=%u freq=%u fmt=0x%08X\n",
                                i, a->offset, a->stride, a->size, a->type, a->frequency, a->format);
    }
    /* VP_ATTRS_DUMP=<attr>:<n>: read n entries of that attribute straight out of
     * guest memory. Answers "did the guest write these values, or did our fetch
     * mangle them" without inferring it from the rendered image. */
    { const char* e = getenv("VP_ATTRS_DUMP"); if (!e) return;
      int ai = 0, cnt = 8; sscanf(e, "%d:%d", &ai, &cnt);
      const rsx_vertex_attrib* a = &state->vertex_attribs[ai];
      if (!a->enabled || !a->stride) return;
      extern uint8_t* vm_base;
      extern u32 cellGcmResolveLocated(int, u32);
      u32 nbad = 0, nzero = 0;
      for (int v = 0; v < cnt; v++) {
          u32 aoff = (a->offset & 0x7FFFFFFFu) + (u32)v * a->stride;
          const u8* q = vm_base + ((a->offset & 0x80000000u)
                        ? cellGcmResolveLocated(0, aoff) : cellGcmResolveLocated(1, aoff));
          /* Also read the same offset through the OTHER context-DMA. An array
           * the guest put in main memory but whose offset we resolve as LOCAL
           * reads as untouched VRAM, i.e. all zeros -- indistinguishable from
           * "the producer never ran". */
          if (v == 0) {
              u32 la = cellGcmResolveLocated(1, aoff), ma = cellGcmResolveLocated(0, aoff);
              const u8* lp = vm_base + la; const u8* mp = vm_base + ma;
              const u8* rp = vm_base + (a->offset & 0x7FFFFFFFu);   /* raw, unresolved */
              fprintf(stderr, "[VPDUMP] a%d off=0x%X  LOCAL@0x%X=(%g,%g,%g)  MAIN@0x%X=(%g,%g,%g)"
                              "  RAW@0x%X=(%g,%g,%g)%c",
                      ai, aoff, la, rsx_rd_bef(lp), rsx_rd_bef(lp+4), rsx_rd_bef(lp+8),
                      ma, rsx_rd_bef(mp), rsx_rd_bef(mp+4), rsx_rd_bef(mp+8),
                      (a->offset & 0x7FFFFFFFu), rsx_rd_bef(rp), rsx_rd_bef(rp+4), rsx_rd_bef(rp+8), 10);
          }
          u32 nc = a->size ? a->size : 3; if (nc > 3) nc = 3;
          float f[3] = {0,0,0};
          for (u32 k = 0; k < nc; k++) f[k] = rsx_rd_bef(q + k * 4);
          if (v < 12)
              fprintf(stderr, "[VPDUMP] a%d[%d] = (%g, %g, %g)%c", ai, v, f[0], f[1], f[2], 10);
          int allz = 1; for (u32 k = 0; k < nc; k++) if (f[k] != 0.f) allz = 0;
          if (allz) nzero++;
          else if (f[2] < -0.9f && f[0] > -0.1f && f[0] < 0.1f) nbad++;
      }
      fprintf(stderr, "[VPDUMP] a%d over %d verts: %u zero, %u near (0,0,-1)%c",
              ai, cnt, nzero, nbad, 10);
      /* How many entries differ from the first? An all-identical position array
       * is a degenerate mesh: it rasterizes nothing, which looks the same as
       * "the draw never happened". */
      { float f0[3]; u32 o0 = (a->offset & 0x7FFFFFFFu);
        const u8* q0 = vm_base + ((a->offset & 0x80000000u)
                       ? cellGcmResolveLocated(0, o0) : cellGcmResolveLocated(1, o0));
        for (int k = 0; k < 3; k++) f0[k] = rsx_rd_bef(q0 + k * 4);
        u32 diff = 0;
        for (int v = 1; v < cnt; v++) {
            u32 ao = o0 + (u32)v * a->stride;
            const u8* q = vm_base + ((a->offset & 0x80000000u)
                          ? cellGcmResolveLocated(0, ao) : cellGcmResolveLocated(1, ao));
            for (int k = 0; k < 3; k++)
                if (rsx_rd_bef(q + k * 4) != f0[k]) { diff++; break; }
        }
        fprintf(stderr, "[VPDUMP] a%d: %u/%d entries differ from entry 0 (%g,%g,%g)%c",
                ai, diff, cnt, f0[0], f0[1], f0[2], 10);
        /* Extent: an isosurface with little fluid is a speck, and a speck that
         * rasterizes nothing is correct, not a bug. */
        { float lo[3] = {1e30f,1e30f,1e30f}, hi[3] = {-1e30f,-1e30f,-1e30f};
          for (int v = 0; v < cnt; v++) {
              u32 ao = o0 + (u32)v * a->stride;
              const u8* q = vm_base + ((a->offset & 0x80000000u)
                            ? cellGcmResolveLocated(0, ao) : cellGcmResolveLocated(1, ao));
              for (int k = 0; k < 3; k++) { float f = rsx_rd_bef(q + k * 4);
                  if (f < lo[k]) lo[k] = f; if (f > hi[k]) hi[k] = f; } }
          u32 nnan = 0, nfin = 0;
          for (int v = 0; v < cnt; v++) {
              u32 ao = o0 + (u32)v * a->stride;
              const u8* q = vm_base + ((a->offset & 0x80000000u)
                            ? cellGcmResolveLocated(0, ao) : cellGcmResolveLocated(1, ao));
              int bad = 0;
              for (int k = 0; k < 3; k++) { float f = rsx_rd_bef(q + k * 4);
                  if (!(f == f) || f > 1e30f || f < -1e30f) bad = 1; }
              if (bad) nnan++; else nfin++;
          }
          fprintf(stderr, "[VPDUMP] a%d extent x[%g..%g] y[%g..%g] z[%g..%g]"
                          "  finite=%u nan/inf=%u%c",
                  ai, lo[0], hi[0], lo[1], hi[1], lo[2], hi[2], nfin, nnan, 10); } } }
}

static u32 upload_quads_vp(const rsx_state* state, u32 first, u32 count)
{
    extern uint8_t* vm_base;
    if (!state || !vm_base || !s_d3d.vp_vb_mapped) return 0;
    if (!state->vertex_attribs[0].enabled) return 0;
    vp_attrs_dbg(state);
    u32 quads = count / 4;
    u32 maxv = (VP_MAXV * VP_VERT_STRIDE - s_d3d.vp_vb_offset) / VP_VERT_STRIDE;
    if (quads * 6 > maxv) quads = maxv / 6;
    VPSlot* out = (VPSlot*)((u8*)s_d3d.vp_vb_mapped
        + (u64)s_d3d.vp_parity * VP_MAXV * VP_VERT_STRIDE + s_d3d.vp_vb_offset);
    u32 o = 0;
    for (u32 q = 0; q < quads; q++) {
        VPSlot c[4][16];
        for (u32 k = 0; k < 4; k++)
            read_vp_vertex(state, first + q*4 + k, c[k]);
        /* quad -> two triangles (perimeter winding) */
        static const int idx[6] = {0,1,2, 0,2,3};
        for (int t = 0; t < 6; t++) { memcpy(&out[o*16], c[idx[t]], sizeof(c[0])); o++; }
        if (getenv("VTX_DUMP")) { static int _n=0; if (_n++ < 4) {
            FILE* f = fopen("vtx_dump.txt", _n==1 ? "w" : "a");
            if (f) { for (u32 k = 0; k < 4; k++)
                fprintf(f, "q%02d v%u a0=(%.3f,%.3f,%.3f,%.3f) a8=(%.3f,%.3f)\n", _n, k,
                    c[k][0].v[0],c[k][0].v[1],c[k][0].v[2],c[k][0].v[3],
                    c[k][8].v[0],c[k][8].v[1]);
              fclose(f); } } }
    }
    s_d3d.vp_vb_offset += o * VP_VERT_STRIDE;
    return o;
}

/* Straight triangle-list upload through the VP path (gcm/cube's cube draws
 * TRIANGLES, prim 5 -- no expansion needed). */
static float s_up_bb[6], s_up_v6[18];   /* ANOMCAP: bounds / first positions of the last non-indexed upload */
static u32 upload_tris_vp(const rsx_state* state, u32 first, u32 count)
{
    extern uint8_t* vm_base;
    s_req_verts += count; s_req_draws++;
    if (!state || !vm_base || !s_d3d.vp_vb_mapped) return 0;
    if (!state->vertex_attribs[0].enabled) return 0;
    vp_attrs_dbg(state);
    u32 maxv = (VP_MAXV * VP_VERT_STRIDE - s_d3d.vp_vb_offset) / VP_VERT_STRIDE;
    if (count > maxv) { s_drop_draws++;
        { static int _n = 0; if (getenv("VBFULL") && _n++ < 12)
            fprintf(stderr, "[VBFULL] fp=0x%X wanted %u verts, room for %u%c",
                    state->shader_program, count, maxv, 10); }
        count = maxv - (maxv % 3); }
    VPSlot* out = (VPSlot*)((u8*)s_d3d.vp_vb_mapped
        + (u64)s_d3d.vp_parity * VP_MAXV * VP_VERT_STRIDE + s_d3d.vp_vb_offset);
    { double _tv = perf_on() ? perf_now() : 0.0;
      for (u32 k = 0; k < count; k++)
          read_vp_vertex(state, first + k, &out[k*16]);
      if (perf_on()) { s_perf_vtx += perf_now() - _tv; s_perf_nverts += count; } }
    /* IDXDBG=<hex shader_program>: vertex range for that program's draws. */
    { static const char* ie = (const char*)1; static u32 iw = 0;
      if (ie == (const char*)1) { ie = getenv("IDXDBG");
          iw = ie ? (u32)strtoul(ie, NULL, 16) : 0; }
      if (iw && state->shader_program == iw) { static int _n = 0; if (_n++ < 12)
          fprintf(stderr, "[IDXDBG] tris first=%u count=%u a0off=0x%X stride=%u%c",
                  first, count, state->vertex_attribs[0].offset,
                  state->vertex_attribs[0].stride, 10); } }
    /* RSX_DBG_VTX=<hex tex0 offset>: dump attribute-0 positions for the draws that
     * bind that texture. The duck's texture resolves and its 9960 draws all
     * target the backbuffer, yet none of its texels reach the screen -- so the
     * question is whether its vertices are where they should be. */
    { static const char* dv = (const char*)1; static u32 want = 0; static int n = 0;
      if (dv == (const char*)1) { dv = getenv("RSX_DBG_VTX");
                                  want = dv ? (u32)strtoul(dv, NULL, 16) : 0; }
      if (want && s_d3d.cur_texs[0].raw == want && n < 6) { n++;
        fprintf(stderr, "[DUCKVTX] first=%u count=%u", first, count);
        for (u32 k = 0; k < count && k < 4; k++)
            fprintf(stderr, "  v%u=(%.2f,%.2f,%.2f)", k,
                    out[k*16].v[0], out[k*16].v[1], out[k*16].v[2]);
        { int lo = -1, hi = -1, nz = 0;
          for (int r = 0; r < RSX_MAX_VERTEX_CONSTANTS; r++) {
              const float* m = state->vertex_constants[r];
              if (m[0] || m[1] || m[2] || m[3]) { if (lo < 0) lo = r; hi = r; nz++; }
          }
          fprintf(stderr, "  | constants: %d non-zero, slots %d..%d", nz, lo, hi); }
        fprintf(stderr, "%c", 10);
      } }
    if (getenv("VTX_DUMP") && state->surface_color_offset[0] == 0xCC0000) {
        static int _n=0; if (_n++ < 1) {
        FILE* f = fopen("vtx_dump.txt", "w");
        if (f) { fprintf(f, "G-buffer draw surf0=0x%X count=%u first=%u\n",
                         state->surface_color_offset[0], count, first);
          for (u32 k = 0; k < count && k < 30; k++)
            fprintf(f, "v%02u a0=(%.3f,%.3f,%.3f) a2=(%.3f,%.3f,%.3f) a9=(%.4f,%.4f,%.4f,%.4f)\n", k,
                out[k*16].v[0],out[k*16].v[1],out[k*16].v[2],
                out[k*16+2].v[0],out[k*16+2].v[1],out[k*16+2].v[2],
                out[k*16+9].v[0],out[k*16+9].v[1],out[k*16+9].v[2],out[k*16+9].v[3]);
          fclose(f); } } }
    { static int ac = -1; if (ac < 0) ac = getenv("ANOMCAP") ? 1 : 0;
      if (ac && count) {
          float mn[3] = { 1e30f, 1e30f, 1e30f }, mx[3] = { -1e30f, -1e30f, -1e30f };
          for (u32 k = 0; k < count; k++) {
              float v4[4] = {0, 0, 0, 0}; rsx_fetch_attrib(state, 0, first + k, v4);
              for (int q = 0; q < 3; q++) { if (v4[q] < mn[q]) mn[q] = v4[q]; if (v4[q] > mx[q]) mx[q] = v4[q]; }
              if (k < 6) memcpy(s_up_v6 + k * 3, v4, 12);
          }
          memcpy(s_up_bb, mn, 12); memcpy(s_up_bb + 3, mx, 12);
      } }
    s_d3d.vp_vb_offset += count * VP_VERT_STRIDE;
    return count;
}

/* Non-indexed TRIANGLE_STRIP (fan=0) / TRIANGLE_FAN (fan=1) through the VP
 * path, expanded to a triangle list. LBP's Bink movie draws its YUV quad as a
 * non-indexed 4-vertex strip (prim 6); without this it fell to the fixed-
 * function fallback with is_vp=0 (no vertex-program transform -> the quad
 * collapsed to a line) and textured=0 (the Y/U/V planes never sampled). */
static u32 upload_strip_vp(const rsx_state* state, u32 first, u32 count, int fan)
{
    extern uint8_t* vm_base;
    if (!state || !vm_base || !s_d3d.vp_vb_mapped) return 0;
    if (!state->vertex_attribs[0].enabled) return 0;
    if (count < 3) return 0;
    u32 tris = count - 2;
    u32 maxv = (VP_MAXV * VP_VERT_STRIDE - s_d3d.vp_vb_offset) / VP_VERT_STRIDE;
    if (tris * 3 > maxv) tris = maxv / 3;
    VPSlot* out = (VPSlot*)((u8*)s_d3d.vp_vb_mapped
        + (u64)s_d3d.vp_parity * VP_MAXV * VP_VERT_STRIDE + s_d3d.vp_vb_offset);
    u32 o = 0;
    for (u32 t = 0; t < tris; t++) {
        u32 i0 = fan ? 0 : t;
        /* strip winding alternates per triangle to keep facing consistent */
        u32 i1 = t + 1, i2 = t + 2;
        if (!fan && (t & 1)) { u32 tmp = i1; i1 = i2; i2 = tmp; }
        read_vp_vertex(state, first + i0, &out[o*16]); o++;
        read_vp_vertex(state, first + i1, &out[o*16]); o++;
        read_vp_vertex(state, first + i2, &out[o*16]); o++;
    }
    s_d3d.vp_vb_offset += o * VP_VERT_STRIDE;
    return o;
}

/* Fetch index k from the guest index array (SET_INDEX_ARRAY_ADDRESS/_DMA:
 * dma [3:0] = location (0 local, 1 main), [7:4] = type (0 u32, 1 u16)).
 * Indices are big-endian in guest memory. */
/* Vertices lo .. lo+n-1 into consecutive 16-slot records: each enabled
 * attribute converted for the whole range at once (rsx_fetch_attrib_range),
 * falling back to per-vertex fetches for that attribute when it cannot be. */
static void read_vp_range(const rsx_state* state, u32 lo, u32 n, VPSlot* wc_out)
{
    /* Converted in a CPU buffer, then copied out in one sequential pass:
     * wc_out is a write-combined upload heap, where attribute-at-a-time
     * strided stores would each cost a partial-line write. */
    static VPSlot* tmp = NULL; static u32 cap = 0;
    if (n > cap) { u32 nc = n + 1024; VPSlot* t = (VPSlot*)realloc(tmp, (size_t)nc * 16 * sizeof(VPSlot));
                   if (!t) { for (u32 v = 0; v < n; v++) read_vp_vertex(state, lo + v, &wc_out[(u64)v * 16]); return; }
                   tmp = t; cap = nc; }
    const u32 m = vp_fetch_mask(state);
    for (int i = 0; i < 16; i++) {
        if (!(m & (1u << i))) continue;
        if (rsx_fetch_attrib_range(state, i, lo, n, tmp[i].v, 16 * 4)) continue;
        for (u32 v = 0; v < n; v++) rsx_fetch_attrib(state, i, lo + v, tmp[(u64)v * 16 + i].v);
    }
    memcpy(wc_out, tmp, (size_t)n * 16 * sizeof(VPSlot));
}

static u32 read_guest_index(const rsx_state* st, u32 k)
{
    extern uint8_t* vm_base;
    extern u32 cellGcmResolveLocated(int local, u32 offset);
    int local = ((st->index_array_dma & 0xF) == 0);
    u32 base = cellGcmResolveLocated(local, st->index_array_offset);
    const u8* p = vm_base + base;
    if (((st->index_array_dma >> 4) & 0xF) == 1) {
        p += (u64)k * 2;
        return ((u32)p[0] << 8) | p[1];
    }
    p += (u64)k * 4;
    return ((u32)p[0] << 24) | ((u32)p[1] << 16) | ((u32)p[2] << 8) | p[3];
}

/* Indexed variants of the VP-path uploads. */
static u32 upload_quads_vp_indexed(const rsx_state* state, u32 first, u32 count)
{
    extern uint8_t* vm_base;
    if (!state || !vm_base || !s_d3d.vp_vb_mapped) return 0;
    if (!state->vertex_attribs[0].enabled) return 0;
    u32 quads = count / 4;
    u32 maxv = (VP_MAXV * VP_VERT_STRIDE - s_d3d.vp_vb_offset) / VP_VERT_STRIDE;
    if (quads * 6 > maxv) quads = maxv / 6;
    VPSlot* out = (VPSlot*)((u8*)s_d3d.vp_vb_mapped
        + (u64)s_d3d.vp_parity * VP_MAXV * VP_VERT_STRIDE + s_d3d.vp_vb_offset);
    u32 o = 0;
    for (u32 q = 0; q < quads; q++) {
        VPSlot c[4][16];
        for (u32 k = 0; k < 4; k++)
            read_vp_vertex(state, read_guest_index(state, first + q*4 + k), c[k]);
        static const int idx[6] = {0,1,2, 0,2,3};
        for (int t = 0; t < 6; t++) { memcpy(&out[o*16], c[idx[t]], sizeof(c[0])); o++; }
        if (getenv("VTX_DUMP")) { static int _n=0; if (_n++ < 6) {
            FILE* f = fopen("vtx_dump.txt", _n==1 ? "w" : "a");
            if (f) {
                const float* vs_ = state->viewport_scale;
                const float* vo_ = state->viewport_offset;
                fprintf(f, "iq%02d vp_scale=(%.1f,%.1f,%.3f) vp_off=(%.1f,%.1f,%.3f)\n", _n,
                        vs_[0], vs_[1], vs_[2], vo_[0], vo_[1], vo_[2]);
                for (int _c = 464; _c <= 467; _c++)
                    fprintf(f, "  c[%d]=(%.3f,%.3f,%.3f,%.3f)\n", _c,
                            state->vertex_constants[_c][0], state->vertex_constants[_c][1],
                            state->vertex_constants[_c][2], state->vertex_constants[_c][3]);
                for (u32 k = 0; k < 4; k++)
                    fprintf(f, "  v%u i%u a0=(%.3f,%.3f,%.3f,%.3f) a8=(%.3f,%.3f)\n", k,
                        read_guest_index(state, first + q*4 + k),
                        c[k][0].v[0],c[k][0].v[1],c[k][0].v[2],c[k][0].v[3],
                        c[k][8].v[0],c[k][8].v[1]);
                fclose(f);
            } } }
    }
    s_d3d.vp_vb_offset += o * VP_VERT_STRIDE;
    return o;
}

static u32 upload_tris_vp_indexed(const rsx_state* state, u32 first, u32 count)
{
    extern uint8_t* vm_base;
    s_req_verts += count; s_req_draws++;
    if (!state || !vm_base || !s_d3d.vp_vb_mapped) return 0;
    if (!state->vertex_attribs[0].enabled) return 0;
    vp_attrs_dbg(state);
    u32 maxv = (VP_MAXV * VP_VERT_STRIDE - s_d3d.vp_vb_offset) / VP_VERT_STRIDE;
    if (count > maxv) { s_drop_draws++;
        { static int _n = 0; if (getenv("VBFULL") && _n++ < 12)
            fprintf(stderr, "[VBFULL] fp=0x%X wanted %u verts, room for %u%c",
                    state->shader_program, count, maxv, 10); }
        count = maxv - (maxv % 3); }
    VPSlot* out = (VPSlot*)((u8*)s_d3d.vp_vb_mapped
        + (u64)s_d3d.vp_parity * VP_MAXV * VP_VERT_STRIDE + s_d3d.vp_vb_offset);
    { double _tv = perf_on() ? perf_now() : 0.0;
      /* Indexed meshes share each vertex between ~6 triangles; fetch a vertex
       * once per draw and copy it for its other indices (direct-mapped cache,
       * invalidated per draw by a generation stamp). VTX_NOCACHE=1 = old. */
      static int nocache = -1; if (nocache < 0) nocache = getenv("VTX_NOCACHE") ? 1 : 0;
      if (nocache) {
          for (u32 k = 0; k < count; k++)
              read_vp_vertex(state, read_guest_index(state, first + k), &out[k*16]);
      } else {
          enum { VC_N = 8192 };
          /* CPU-side copies: `out` is a write-combined upload heap, and reading
           * it back to duplicate a vertex is far slower than refetching. */
          static u32 vc_idx[VC_N], vc_gen[VC_N], gen = 0;
          static VPSlot vc_data[VC_N * 16];
          if (++gen == 0) { memset(vc_gen, 0, sizeof vc_gen); gen = 1; }
          const u32 m = vp_fetch_mask(state);
          for (u32 k = 0; k < count; k++) {
              u32 vi = read_guest_index(state, first + k);
              u32 h = (vi * 2654435761u) >> 19;          /* 13 bits */
              VPSlot* dst = &out[k*16];
              VPSlot* c = &vc_data[h*16];
              if (!(vc_gen[h] == gen && vc_idx[h] == vi)) {
                  read_vp_vertex(state, vi, c);
                  vc_gen[h] = gen; vc_idx[h] = vi;
              }
              for (int i = 0; i < 16; i++)
                  if (m & (1u << i)) dst[i] = c[i];
          }
      }
      if (perf_on()) { s_perf_vtx += perf_now() - _tv; s_perf_nverts += count; } }
    /* IDXDBG=<hex shader_program>: index range for that program's draws. An
     * index past the vertex array reads unmapped guest memory as zero, which
     * shows up as a spike triangle with a zero texcoord, not as a missing draw. */
    { static const char* ie = (const char*)1; static u32 iw = 0;
      if (ie == (const char*)1) { ie = getenv("IDXDBG");
          iw = ie ? (u32)strtoul(ie, NULL, 16) : 0; }
      if (iw && state->shader_program == iw) { static int _n = 0; if (_n++ < 12) {
          u32 lo = 0xFFFFFFFFu, hi = 0;
          for (u32 k = 0; k < count; k++) { u32 ix = read_guest_index(state, first + k);
              if (ix < lo) lo = ix; if (ix > hi) hi = ix; }
          fprintf(stderr, "[IDXDBG] first=%u count=%u idx=[%u..%u] dma=0x%X a0off=0x%X stride=%u%c",
                  first, count, lo, hi, state->index_array_dma,
                  state->vertex_attribs[0].offset, state->vertex_attribs[0].stride, 10); } } }
    /* DBG_LOCK tracking: projected centroid of this mesh, updated every draw. */
    { static const char* dl = (const char*)1; static u32 wantl = 0; static int mvpb = 256;
      if (dl == (const char*)1) { dl = getenv("RSX_DBG_VTX");
                                  wantl = dl ? (u32)strtoul(dl, NULL, 16) : 0;
                                  const char* mb = getenv("MVP_BASE");
                                  if (mb) mvpb = atoi(mb); }
      /* RSX_DBG_TRACK=1 tracks the content-identified duck without needing its
       * offset passed in (VRAM offsets move between runs). Re-read every call:
       * s_duck_raw is filled by the texture upload, which happens AFTER the
       * first draws, so caching it once left the tracker watching offset 0. */
      { static int dtrk = -1;
        if (dtrk < 0) { const char* e = getenv("RSX_DBG_TRACK"); dtrk = e ? atoi(e) : 0; }
        if (dtrk && s_duck_raw) wantl = s_duck_raw; }
      /* RSX_DBG_PICK=<first>: track ONLY the draw with that starting index. The
       * mesh is one big vertex buffer sliced into 256-index chunks, so averaging
       * across all of them converges on the centre of the whole field -- which is
       * where there is nothing in particular. A single slice is a stable target
       * and can be magnified without drifting off it. */
      static int pick = -1;
      if (pick < 0) { const char* e = getenv("RSX_DBG_PICK"); pick = e ? atoi(e) : -2; }
      if (wantl && s_d3d.cur_texs[0].raw == wantl && count
          && (pick == -2 || (int)first == pick)) {
          double sx = 0, sy = 0, sz = 0;
          for (u32 k = 0; k < count; k++) {
              sx += out[k*16].v[0]; sy += out[k*16].v[1]; sz += out[k*16].v[2];
          }
          float v[4] = { (float)(sx/count), (float)(sy/count), (float)(sz/count), 1.0f };
          float clip[4];
          for (int r = 0; r < 4; r++) {
              const float* m = state->vertex_constants[mvpb + r];
              clip[r] = m[0]*v[0] + m[1]*v[1] + m[2]*v[2] + m[3]*v[3];
          }
          if (clip[3] > 1e-6f) {
              float nx = clip[0]/clip[3], ny = clip[1]/clip[3];
              if (nx > -2.0f && nx < 2.0f && ny > -2.0f && ny < 2.0f) {
                  s_lock_sx += nx; s_lock_sy += ny; s_lock_n++;
                  if (!s_lock_valid) {        /* seed so frame 1 is usable */
                      s_lock_x = nx; s_lock_y = ny; s_lock_valid = 1;
                  }
              }
          }
      } }
    /* RSX_DBG_SCALE=<f>: multiply attribute-0 positions for the draws binding
     * RSX_DBG_VTX's texture. The duck's object-space bbox is ~0.2 units and its
     * draws rasterize only a few dozen pixels per frame -- sub-pixel. Growing it
     * about its own origin tests the rest of the chain (index buffer, texture,
     * per-draw transform): if a duck-shaped, duck-coloured object appears, only
     * the scale is wrong. Diagnostic. */
    { static const char* ds = (const char*)1; static float sc = 0.0f;
      if (ds == (const char*)1) { ds = getenv("RSX_DBG_SCALE");
                                  sc = ds ? (float)atof(ds) : 0.0f; }
      static const char* dv2 = (const char*)1; static u32 want2 = 0;
      if (dv2 == (const char*)1) { dv2 = getenv("RSX_DBG_VTX");
                                   want2 = dv2 ? (u32)strtoul(dv2, NULL, 16) : 0; }
      if (sc > 0.0f && want2 && s_d3d.cur_texs[0].raw == want2 && count) {
        /* Magnify about a FIXED point captured from the first tracked draw, not
         * about each chunk's own centre -- recentring per chunk would stack every
         * chunk of the mesh on top of the others. Combined with VP_BYPASS (which
         * maps attribute 0 straight to clip space) this renders the mesh's real
         * geometry and texture at a readable size. */
        /* RSX_DBG_RECENTER=1: recentre EVERY chunk on its own centroid, overlaying
         * them. If each chunk is one instance of the same mesh they align into a
         * single silhouette; if they are arbitrary slices of one big mesh they
         * smear. Either way the answer is visible at a glance. */
        static int recen = -1;
        if (recen < 0) { const char* e = getenv("RSX_DBG_RECENTER"); recen = e ? atoi(e) : 0; }
        static int have_c = 0; static float ox = 0, oy = 0, oz = 0;
        if (!have_c || recen) {
            double sx = 0, sy = 0, sz = 0;
            for (u32 k = 0; k < count; k++) {
                sx += out[k*16].v[0]; sy += out[k*16].v[1]; sz += out[k*16].v[2];
            }
            ox = (float)(sx/count); oy = (float)(sy/count); oz = (float)(sz/count);
            have_c = 1;
        }
        for (u32 k = 0; k < count; k++) {
            /* RSX_DBG_SHIFT="dx,dy": nudge after scaling. VP_BYPASS applies the
             * guest's posoffset, so a recentred mesh does not land at screen
             * centre -- without this the magnified geometry sits clipped against
             * the top edge. */
            static int shf = -1; static float dx = 0.0f, dy = 0.0f;
            if (shf < 0) { const char* e = getenv("RSX_DBG_SHIFT");
                           if (e) { double a=0,b=0; sscanf(e, "%lf,%lf", &a, &b);
                                    dx = (float)a; dy = (float)b; }
                           shf = 1; }
            out[k*16].v[0] = (out[k*16].v[0] - ox) * sc + dx;
            out[k*16].v[1] = (out[k*16].v[1] - oy) * sc + dy;
            /* Leave z alone: under VP_BYPASS the object z maps straight to clip
             * z, so scaling it walks the geometry out of the depth range and
             * everything clips away. */
            (void)oz;
        }
      } }
    /* RSX_DBG_VTX=<hex tex0 offset>: attribute-0 positions for the draws binding
     * that texture (see upload_tris_vp). The duck's meshes are indexed, so this
     * is the copy that actually fires for it. */
    { static const char* dv = (const char*)1; static u32 want = 0; static int n = 0;
      if (dv == (const char*)1) { dv = getenv("RSX_DBG_VTX");
                                  want = dv ? (u32)strtoul(dv, NULL, 16) : 0; }
      if (want && s_d3d.cur_texs[0].raw == want && n < 8) { n++;
        float mnx=1e30f,mny=1e30f,mnz=1e30f,mxx=-1e30f,mxy=-1e30f,mxz=-1e30f;
        for (u32 k = 0; k < count; k++) {
            float x=out[k*16].v[0], y=out[k*16].v[1], z=out[k*16].v[2];
            if (x<mnx)mnx=x; if (y<mny)mny=y; if (z<mnz)mnz=z;
            if (x>mxx)mxx=x; if (y>mxy)mxy=y; if (z>mxz)mxz=z;
        }
        const rsx_vertex_attrib* _a3 = &state->vertex_attribs[3];
        fprintf(stderr, "[DUCKVTX] a3(en=%d type=%u size=%u stride=%u off=0x%08X freq=%u)"
                        " -> col0 v0=(%.3f %.3f %.3f %.3f)%c",
                _a3->enabled, _a3->type, _a3->size, _a3->stride, _a3->offset,
                _a3->frequency,
                out[3].v[0], out[3].v[1], out[3].v[2], out[3].v[3], 10);
        const rsx_vertex_attrib* _a0 = &state->vertex_attribs[0];
        fprintf(stderr, "[DUCKVTX] first=%u count=%u a0(type=%u size=%u stride=%u off=0x%08X)"
                        " obj-bbox x[%.3f,%.3f] y[%.3f,%.3f] z[%.3f,%.3f]%c",
                first, count, _a0->type, _a0->size, _a0->stride, _a0->offset,
                mnx,mxx, mny,mxy, mnz,mxz, 10);
        /* Project the object-space bbox corners through the first four transform
         * constants (the conventional MVP rows) and report NDC. Sub-pixel output
         * with correct vertices means the placement transform is the problem, and
         * the NDC extent says by how much. */
        { float cx=(mnx+mxx)*0.5f, cy=(mny+mxy)*0.5f, cz=(mnz+mxz)*0.5f;
          /* This title's Cg programs keep their MVP at c[256..259], not c[0..3]
           * (see the vp_uses_c03 note); projecting through c0 reported zeros. */
          static int MVP = -1;
          if (MVP < 0) { const char* e = getenv("MVP_BASE"); MVP = e ? atoi(e) : 256; }
          float v[4] = { cx, cy, cz, 1.0f };
          float clip[4];
          for (int r = 0; r < 4; r++) {
              const float* m = state->vertex_constants[MVP + r];
              clip[r] = m[0]*v[0] + m[1]*v[1] + m[2]*v[2] + m[3]*v[3];
          }
          float ex[4];
          { float e[4] = { mxx-cx, mxy-cy, mxz-cz, 0.0f };
            for (int r = 0; r < 4; r++) {
                const float* m = state->vertex_constants[MVP + r];
                ex[r] = m[0]*e[0] + m[1]*e[1] + m[2]*e[2];
            } }
          { int lo = -1, hi = -1, nz = 0;
            for (int r = 0; r < RSX_MAX_VERTEX_CONSTANTS; r++) {
                const float* m = state->vertex_constants[r];
                if (m[0] || m[1] || m[2] || m[3]) { if (lo < 0) lo = r; hi = r; nz++; }
            }
            fprintf(stderr, "[DUCKVTX]   constants: %d non-zero, slots %d..%d;", nz, lo, hi);
            for (int r = (lo < 0 ? 0 : lo); r < (lo < 0 ? 0 : lo) + 4 && r < RSX_MAX_VERTEX_CONSTANTS; r++)
                fprintf(stderr, " c%d=(%.3f %.3f %.3f %.3f)", r,
                        state->vertex_constants[r][0], state->vertex_constants[r][1],
                        state->vertex_constants[r][2], state->vertex_constants[r][3]);
            fprintf(stderr, "%c", 10); }
          fprintf(stderr, "[DUCKVTX]   mvp0=(%.3f %.3f %.3f %.3f) clip=(%.3f %.3f %.3f w=%.3f)",
                  state->vertex_constants[MVP][0], state->vertex_constants[MVP][1],
                  state->vertex_constants[MVP][2], state->vertex_constants[MVP][3],
                  clip[0], clip[1], clip[2], clip[3]);
          if (clip[3] > 1e-6f)
              fprintf(stderr, " ndc=(%.4f %.4f) half-extent-px=(%.2f %.2f)",
                      clip[0]/clip[3], clip[1]/clip[3],
                      ex[0]/clip[3]*640.0f, ex[1]/clip[3]*360.0f);
          fprintf(stderr, "%c", 10); }
      } }
    /* IDX_DBG=<N>: the first indices and the position they resolve to. An index
     * buffer read with the wrong element size or base yields huge indices and
     * degenerate triangles -- an INDEXED mesh vanishes while non-indexed
     * geometry in the same scene renders fine. */
    { static int cap = -1, n = 0;
      if (cap < 0) { const char* e = getenv("IDX_DBG"); cap = e ? atoi(e) : 0; }
      if (cap && n < cap && count >= 3) { n++;
        extern u32 cellGcmResolveOffset(u32);
        const rsx_vertex_attrib* a0 = &state->vertex_attribs[0];
        u32 vbase = cellGcmResolveOffset(a0->offset & 0x7FFFFFFFu);
        u32 nz = 0; for (u32 q = 0; q < 0x1000u; q += 29) if (vm_base[vbase + q]) nz++;
        fprintf(stderr, "[IDX] idxoff=0x%X idx: %u %u %u | a0 off=0x%08X(->0x%08X nz=%u/142)"
                        " stride=%u size=%u type=%u  pos0=(%g %g %g)%c",
                state->index_array_offset,
                read_guest_index(state, first), read_guest_index(state, first+1),
                read_guest_index(state, first+2),
                a0->offset, vbase, nz, a0->stride, a0->size, a0->type,
                out[0].v[0], out[0].v[1], out[0].v[2], 10); } }
    s_d3d.vp_vb_offset += count * VP_VERT_STRIDE;
    return count;
}

/* Indexed TRIANGLE_STRIP / TRIANGLE_FAN, expanded CPU-side into a triangle
 * list (the whole VP path draws lists; CullMode is NONE so strip parity
 * winding doesn't matter). DeferredShading's spline tube meshes -- the
 * octopus tentacles -- are indexed strips. */
static u32 upload_strip_vp_indexed(const rsx_state* state, u32 first, u32 count, int fan)
{
    extern uint8_t* vm_base;
    if (!state || !vm_base || !s_d3d.vp_vb_mapped) return 0;
    if (!state->vertex_attribs[0].enabled) return 0;
    if (count < 3) return 0;
    u32 tris = count - 2;
    u32 maxv = (VP_MAXV * VP_VERT_STRIDE - s_d3d.vp_vb_offset) / VP_VERT_STRIDE;
    if (tris * 3 > maxv) tris = maxv / 3;
    VPSlot* out = (VPSlot*)((u8*)s_d3d.vp_vb_mapped
        + (u64)s_d3d.vp_parity * VP_MAXV * VP_VERT_STRIDE + s_d3d.vp_vb_offset);
    u32 o = 0;
    for (u32 t = 0; t < tris; t++) {
        u32 i0 = fan ? 0 : t;
        read_vp_vertex(state, read_guest_index(state, first + i0),    &out[o*16]); o++;
        read_vp_vertex(state, read_guest_index(state, first + t + 1), &out[o*16]); o++;
        read_vp_vertex(state, read_guest_index(state, first + t + 2), &out[o*16]); o++;
    }
    s_d3d.vp_vb_offset += o * VP_VERT_STRIDE;
    return o;
}

static void d3d12_draw_arrays(void* ud, u32 primitive, u32 first, u32 count)
{
    /* RSX_LIVE_FEED_DBG=1: pair with the [feed] method counts so "the FIFO
     * carries no draw batches" can be checked against "the backend is told
     * to draw" in the same run. */
    { static int dbg = -1; if (dbg < 0) dbg = getenv("RSX_LIVE_FEED_DBG") ? 1 : 0;
      if (dbg) { static long long n = 0;
          if (((++n) % 20000) == 0)
              printf("[backend] arrays callbacks=%lld (prim=%u count=%u)\n", n, primitive, count), fflush(stdout); } }
    (void)ud;
    /* Log the first 20 calls in detail, then every 1000th to show liveness
     * without flooding. */
    static u64 s_total = 0;
    if (s_total < 20 || (s_total % 1000) == 0) {
        printf("[D3D12] draw_arrays #%llu prim=%u first=%u count=%u\n",
               (unsigned long long)s_total, primitive, first, count);
    }
    s_total++;

    if (!s_d3d.pipeline_ready || !s_d3d.vb_mapped) return;
    if (count == 0 || count > MAX_VERTICES) return;

    /* QUADS (prim 8) have no D3D12 topology; expand to a triangle list.
     * dbgfont draws all text as quads. Prefer the real vertex-program path
     * (exact position + texcoord): upload raw float4 attrib0 into vp_vb and
     * mark the draw is_vp; render_frame compiles the VP and draws it. Fall
     * back to the frac-approximation textured path if VP resources are absent. */
    if (primitive == RSX_PRIMITIVE_QUADS) {
        /* Prefer the real vertex-program path whenever VP resources exist --
         * NOT only when a texture is bound. Requiring tex_bound routed vkcube's
         * UNtextured cube to the fixed-function fallback, which never applies the
         * VP's MVP transform, so the cube was drawn in object space and clipped
         * off-screen. Untextured VP draws now render via the colour PSO. */
        if (s_d3d.vp_vb_mapped && s_d3d.vp_root_sig) {
            u32 rec = s_d3d.vp_vb_offset;
            u32 emitted = upload_quads_vp(s_d3d.current_rsx_state, first, count);
            if (emitted && DRAW_ROOM()) {
                D3D12DrawRecord* dr = &s_d3d.draws[s_d3d.draw_count];
                dr->vb_byte_offset = rec;
                dr->vertex_count   = emitted;
                dr->topology       = RSX_TOPOLOGY_TRIANGLES;
                dr->textured       = s_d3d.tex_bound;
                dr->is_vp          = 1;
                dr->is_copy        = 0;   /* slots are reused: a stale copy flag skipped the draw */
                dr->vs_pend        = 0;
                dr->indexed        = 0;
                dr->fp_addr = s_d3d.current_rsx_state ? s_d3d.current_rsx_state->shader_program : 0; fp_snap_record(dr);
                dr->fp_exp32 = s_d3d.current_rsx_state ?
                    (int)(s_d3d.current_rsx_state->shader_control & 0x4Eu) : 0x40;
                dr->cull = rsx_cull_key(s_d3d.current_rsx_state);
                dr->stencil = rsx_stencil_key(s_d3d.current_rsx_state);
                dr->stencil_ref = s_d3d.current_rsx_state ? s_d3d.current_rsx_state->stencil_ref : 0;
                dr->zeta = s_d3d.current_rsx_state ? s_d3d.current_rsx_state->surface_zeta_offset : 0;
                dr->blend_color = s_d3d.current_rsx_state ? s_d3d.current_rsx_state->blend_color : 0;
                dr->aa_ctl = s_d3d.current_rsx_state ? s_d3d.current_rsx_state->aa_control : 0;
                dr->surf_fmt = s_d3d.current_rsx_state ? s_d3d.current_rsx_state->surface_format : 0;
        dr->begin_epoch = s_d3d.current_rsx_state ? s_d3d.current_rsx_state->begin_epoch : 0;
            dr->begin_epoch = s_d3d.current_rsx_state ? s_d3d.current_rsx_state->begin_epoch : 0;
                dr->cmask = 0xF;
                if (s_d3d.current_rsx_state) {
                    u32 _cm = s_d3d.current_rsx_state->color_mask;
                    dr->cmask = ((_cm & 0x00010000) ? 1u : 0u)   /* R */
                              | ((_cm & 0x00000100) ? 2u : 0u)   /* G */
                              | ((_cm & 0x00000001) ? 4u : 0u)   /* B */
                              | ((_cm & 0x01000000) ? 8u : 0u);  /* A */
                }
                dr->alpha_ctl = 0;
                if (s_d3d.current_rsx_state)
                    dr->alpha_ctl = ((s_d3d.current_rsx_state->alpha_test_enable ? 1u : 0u) << 16)
                                  | ((s_d3d.current_rsx_state->alpha_func & 0xFFu) << 8)
                                  | (s_d3d.current_rsx_state->alpha_ref & 0xFFu);
                for (int _u = 0; _u < D3D_TEX_UNITS; _u++) {
                    dr->tex[_u].off = s_d3d.cur_texs[_u].off;
                    dr->tex[_u].raw = s_d3d.cur_texs[_u].raw;
                    dr->tex[_u].w   = s_d3d.cur_texs[_u].w;
                    dr->tex[_u].h   = s_d3d.cur_texs[_u].h;
                    dr->tex[_u].fmt = s_d3d.cur_texs[_u].fmt;
                    dr->tex[_u].ctrl1 = s_d3d.cur_texs[_u].ctrl1;
                    dr->tex[_u].cube  = s_d3d.cur_texs[_u].cube;
                    dr->tex[_u].mips  = s_d3d.cur_texs[_u].mips;
                    { static int tr = -1; if (tr < 0) tr = getenv("TEXRACE") ? 1 : 0;
                      dr->tex[_u].rcs = tr ? tex_src_csum(s_d3d.cur_texs[_u].off, s_d3d.cur_texs[_u].w,
                                                         s_d3d.cur_texs[_u].h, s_d3d.cur_texs[_u].fmt) : 0; }
                    dr->tex[_u].addr  = s_d3d.current_rsx_state ? s_d3d.current_rsx_state->textures[_u].address : 0;
                    dr->tex[_u].filt  = s_d3d.current_rsx_state ? s_d3d.current_rsx_state->textures[_u].filter : 0;
                    dr->tex[_u].set = s_d3d.cur_texs[_u].set;
                    dr->tex_rt[_u]  = -1;
                }
                dr->tex_slot = -1;
                s_shader_pending = 0; s_shader_sync = dr_must_wait(dr);
                dr->vs_idx = vp_get_vs(s_d3d.current_rsx_state); dr->vs_pend = s_shader_pending; s_shader_sync = 0;
                dr->is_clear = 0;
                dr->blend = s_d3d.current_rsx_state ? s_d3d.current_rsx_state->blend_enable : 1;
                dr->blend_key = rsx_blend_key(s_d3d.current_rsx_state, dr->blend);
                if (getenv("BLENDDBG")) { static u32 seen[32]; static int ns=0;
                    u32 k = (dr->blend ? 0x80000000u : 0u) | dr->blend_key;
                    int f=0; for (int i=0;i<ns;i++) if (seen[i]==k) f=1;
                    if (!f && ns<32) { seen[ns++]=k;
                        fprintf(stderr, "[BLEND] enable=%d key=0x%X%c",
                                dr->blend, dr->blend_key, 10); } }
                dr->rt_off = current_rt_off(&dr->rt_w, &dr->rt_h, dr->rt_mrt);
                dr->disp_off = s_cur_disp_raw;
                dr->rt_fmt = s_d3d.current_rsx_state ? s_d3d.current_rsx_state->surface_format : 0;
                if (s_d3d.current_rsx_state) {
                    dr->vp_x = s_d3d.current_rsx_state->viewport_x;
                    dr->vp_y = s_d3d.current_rsx_state->viewport_y;
                    dr->vp_w = s_d3d.current_rsx_state->viewport_w;
                    dr->vp_h = s_d3d.current_rsx_state->viewport_h;
                    dr->sc_x = s_d3d.current_rsx_state->scissor_x;
                    dr->sc_y = s_d3d.current_rsx_state->scissor_y;
                    dr->sc_w = s_d3d.current_rsx_state->scissor_w;
                    dr->sc_h = s_d3d.current_rsx_state->scissor_h;
                } else { dr->vp_x = dr->vp_y = dr->vp_w = dr->vp_h = 0; dr->sc_w = dr->sc_h = 0; }
                dr->cb_slot = s_d3d.draw_count;
                vp_record_cb(s_d3d.draw_count, dr->vs_idx, dr);
                s_d3d.draw_count++;
            }
            return;
        }
        u32 record_offset = s_d3d.vb_offset;
        u32 emitted = upload_quads_from_rsx(first, count);
        if (emitted == 0) return;
        if (DRAW_ROOM()) {
            s_d3d.draws[s_d3d.draw_count].vb_byte_offset = record_offset;
            s_d3d.draws[s_d3d.draw_count].vertex_count   = emitted;
            s_d3d.draws[s_d3d.draw_count].topology       = RSX_TOPOLOGY_TRIANGLES;
            s_d3d.draws[s_d3d.draw_count].textured       = s_d3d.tex_bound;
            s_d3d.draws[s_d3d.draw_count].is_vp          = 0;
            s_d3d.draws[s_d3d.draw_count].is_copy        = 0;
        s_d3d.draws[s_d3d.draw_count].vs_pend        = 0;
            s_d3d.draws[s_d3d.draw_count].vs_pend        = 0;
            s_d3d.draws[s_d3d.draw_count].indexed        = 0;
            s_d3d.draws[s_d3d.draw_count].is_clear       = 0;
            s_d3d.draws[s_d3d.draw_count].rt_off         = 0;
            s_d3d.draw_count++;
        }
        return;
    }

    /* TRIANGLES (prim 5): same VP-path preference as quads -- the guest's
     * vertex program does the MVP transform (gcm/cube draws its cube this way);
     * the fixed-function fallback below applies no transform, so 3D geometry
     * ends up in object space (invisible/garbage). */
    /* Route TRIANGLES/STRIP/FAN through the VP path (sagemono: LBP draws
     * non-indexed strips/fans), but ONLY when the guest ACTUALLY HAS a vertex
     * program (flOw). The VP path transforms via the guest's VP microcode; with
     * no microcode loaded it transforms nothing and the draw silently produces
     * zero pixels (it also uploads to vp_vb, leaving the fixed-function vb empty).
     * Geometry already in clip space with no VP -- flOw's injected scene -- must
     * go down the fixed-function passthrough below instead. */
    { static int _ns = 0; if (getenv("BOZ_9E") && primitive == RSX_PRIMITIVE_TRIANGLE_STRIP && _ns++ < 6)   /* BoZ debug */
        fprintf(stderr, "[BOZSTRIP] vpvb=%d rootsig=%d state=%d ucode=%u tex0 set=%d fmt=0x%02X %ux%u%c",
                s_d3d.vp_vb_mapped ? 1 : 0, s_d3d.vp_root_sig ? 1 : 0, s_d3d.current_rsx_state ? 1 : 0,
                s_d3d.current_rsx_state ? (unsigned)s_d3d.current_rsx_state->vp_ucode_bytes : 0u,
                s_d3d.cur_texs[0].set, s_d3d.cur_texs[0].fmt, s_d3d.cur_texs[0].w, s_d3d.cur_texs[0].h, 10); }
    if ((primitive == RSX_PRIMITIVE_TRIANGLES || primitive == RSX_PRIMITIVE_TRIANGLE_STRIP
         || primitive == RSX_PRIMITIVE_TRIANGLE_FAN) &&
        s_d3d.vp_vb_mapped && s_d3d.vp_root_sig &&
        s_d3d.current_rsx_state && s_d3d.current_rsx_state->vp_ucode_bytes >= 16) {
        u32 rec = s_d3d.vp_vb_offset;
        u32 emitted = (primitive == RSX_PRIMITIVE_TRIANGLES)
            ? upload_tris_vp(s_d3d.current_rsx_state, first, count)
            : upload_strip_vp(s_d3d.current_rsx_state, first, count, primitive == RSX_PRIMITIVE_TRIANGLE_FAN);
        /* RSX splits one primitive stream across several DRAW_ARRAYS entries
         * inside a single BEGIN/END (each carries at most 256 vertices), and the
         * hardware concatenates them before assembling primitives. Recording a
         * draw per batch instead regroups the triangles: this title's tub mesh
         * arrives as 128 then 256,256,..., neither a multiple of 3, so every
         * batch after the first was assembled one vertex out of phase -- which
         * rendered as spike triangles with a zero texcoord along the tub rim.
         * The batches land contiguously in the vertex buffer, so extending the
         * previous record is all that is needed to restore the stream. */
        if (emitted && s_d3d.merge_prev_draw && s_d3d.draw_count > 0 &&
            s_d3d.merge_first_end == first) {
            D3D12DrawRecord* pv = &s_d3d.draws[s_d3d.draw_count - 1];
            u32 fpnow = s_d3d.current_rsx_state
                        ? s_d3d.current_rsx_state->shader_program : 0;
            if (pv->is_vp && pv->topology == RSX_TOPOLOGY_TRIANGLES &&
                pv->fp_addr == fpnow && primitive == RSX_PRIMITIVE_TRIANGLES &&
                pv->begin_epoch == (s_d3d.current_rsx_state
                                    ? s_d3d.current_rsx_state->begin_epoch : 0) &&
                pv->vb_byte_offset + pv->vertex_count * VP_VERT_STRIDE == rec) {
                pv->vertex_count += emitted;
                s_d3d.merge_first_end = first + count;
                return;
            }
        }
        if (emitted && DRAW_ROOM()) {
            D3D12DrawRecord* dr = &s_d3d.draws[s_d3d.draw_count];
            dr->vb_byte_offset = rec;
            dr->vertex_count   = emitted;
            memcpy(dr->bb, s_up_bb, sizeof dr->bb); memcpy(dr->v6, s_up_v6, sizeof dr->v6);
            dr->vr_len[0] = dr->vr_len[1] = 0;
            /* VTXRACE=1, non-indexed draws (effects, trails: vertices the game writes every
             * frame): fingerprint the position stream as it is NOW; render_frame compares. */
            { static int vr = -1; if (vr < 0) vr = getenv("VTXRACE") ? 1 : 0;
              const rsx_vertex_attrib* a0 = &s_d3d.current_rsx_state->vertex_attribs[0];
              if (vr && a0->stride) {
                  extern uint8_t* vm_base; extern u32 cellGcmResolveLocated(int local, u32 offset);
                  const u32 ea = cellGcmResolveLocated(!(a0->offset & 0x80000000u), (a0->offset & 0x7FFFFFFFu) + first * a0->stride);
                  const u32 len = count * a0->stride;
                  if (ea != 0xFFFFFFFFu && len && len < (8u << 20)) {
                      dr->vr_ea[1] = ea; dr->vr_len[1] = len; dr->vr_cs[1] = tex_csum(vm_base + ea, len);
                      memcpy(s_vr_head[s_d3d.draw_count], vm_base + ea, 12);
                  }
              } }
            dr->topology       = RSX_TOPOLOGY_TRIANGLES;
            dr->textured       = s_d3d.tex_bound;
            dr->is_vp          = 1;
            dr->is_copy        = 0;   /* slots are reused: a stale copy flag skipped the draw */
            dr->indexed        = 0;
            dr->fp_addr = s_d3d.current_rsx_state ? s_d3d.current_rsx_state->shader_program : 0; fp_snap_record(dr);
            dr->fp_exp32 = s_d3d.current_rsx_state ?
                (int)(s_d3d.current_rsx_state->shader_control & 0x4Eu) : 0x40;
            dr->cull = rsx_cull_key(s_d3d.current_rsx_state);
            dr->stencil = rsx_stencil_key(s_d3d.current_rsx_state);
            dr->stencil_ref = s_d3d.current_rsx_state ? s_d3d.current_rsx_state->stencil_ref : 0;
            dr->zeta = s_d3d.current_rsx_state ? s_d3d.current_rsx_state->surface_zeta_offset : 0;
            dr->blend_color = s_d3d.current_rsx_state ? s_d3d.current_rsx_state->blend_color : 0;
            dr->aa_ctl = s_d3d.current_rsx_state ? s_d3d.current_rsx_state->aa_control : 0;
            dr->surf_fmt = s_d3d.current_rsx_state ? s_d3d.current_rsx_state->surface_format : 0;
        dr->begin_epoch = s_d3d.current_rsx_state ? s_d3d.current_rsx_state->begin_epoch : 0;
            dr->begin_epoch = s_d3d.current_rsx_state ? s_d3d.current_rsx_state->begin_epoch : 0;
            dr->cmask = 0xF;
            if (s_d3d.current_rsx_state) {
                u32 _cm = s_d3d.current_rsx_state->color_mask;
                dr->cmask = ((_cm & 0x00010000) ? 1u : 0u)   /* R */
                          | ((_cm & 0x00000100) ? 2u : 0u)   /* G */
                          | ((_cm & 0x00000001) ? 4u : 0u)   /* B */
                          | ((_cm & 0x01000000) ? 8u : 0u);  /* A */
            }
            dr->alpha_ctl = 0;
            if (s_d3d.current_rsx_state)
                dr->alpha_ctl = ((s_d3d.current_rsx_state->alpha_test_enable ? 1u : 0u) << 16)
                              | ((s_d3d.current_rsx_state->alpha_func & 0xFFu) << 8)
                              | (s_d3d.current_rsx_state->alpha_ref & 0xFFu);
            for (int _u = 0; _u < D3D_TEX_UNITS; _u++) {
                dr->tex[_u].off = s_d3d.cur_texs[_u].off;
                dr->tex[_u].raw = s_d3d.cur_texs[_u].raw;
                dr->tex[_u].w   = s_d3d.cur_texs[_u].w;
                dr->tex[_u].h   = s_d3d.cur_texs[_u].h;
                dr->tex[_u].fmt = s_d3d.cur_texs[_u].fmt;
                    dr->tex[_u].ctrl1 = s_d3d.cur_texs[_u].ctrl1;
                    dr->tex[_u].cube  = s_d3d.cur_texs[_u].cube;
                    dr->tex[_u].mips  = s_d3d.cur_texs[_u].mips;
                    { static int tr = -1; if (tr < 0) tr = getenv("TEXRACE") ? 1 : 0;
                      dr->tex[_u].rcs = tr ? tex_src_csum(s_d3d.cur_texs[_u].off, s_d3d.cur_texs[_u].w,
                                                         s_d3d.cur_texs[_u].h, s_d3d.cur_texs[_u].fmt) : 0; }
                    dr->tex[_u].addr  = s_d3d.current_rsx_state ? s_d3d.current_rsx_state->textures[_u].address : 0;
                    dr->tex[_u].filt  = s_d3d.current_rsx_state ? s_d3d.current_rsx_state->textures[_u].filter : 0;
                dr->tex[_u].set = s_d3d.cur_texs[_u].set;
                dr->tex_rt[_u]  = -1;
            }
            dr->tex_slot = -1;
            s_shader_pending = 0; s_shader_sync = dr_must_wait(dr);
            dr->vs_idx = vp_get_vs(s_d3d.current_rsx_state); dr->vs_pend = s_shader_pending; s_shader_sync = 0;
            dr->is_clear = 0;
            dr->blend = s_d3d.current_rsx_state ? s_d3d.current_rsx_state->blend_enable : 1;
            dr->blend_key = rsx_blend_key(s_d3d.current_rsx_state, dr->blend);
            dr->rt_off = current_rt_off(&dr->rt_w, &dr->rt_h, dr->rt_mrt);
            dr->disp_off = s_cur_disp_raw;
            dr->rt_fmt = s_d3d.current_rsx_state ? s_d3d.current_rsx_state->surface_format : 0;
            if (s_d3d.current_rsx_state) {
                dr->vp_x = s_d3d.current_rsx_state->viewport_x;
                dr->vp_y = s_d3d.current_rsx_state->viewport_y;
                dr->vp_w = s_d3d.current_rsx_state->viewport_w;
                dr->vp_h = s_d3d.current_rsx_state->viewport_h;
                dr->sc_x = s_d3d.current_rsx_state->scissor_x;
                dr->sc_y = s_d3d.current_rsx_state->scissor_y;
                dr->sc_w = s_d3d.current_rsx_state->scissor_w;
                dr->sc_h = s_d3d.current_rsx_state->scissor_h;
            } else { dr->vp_x = dr->vp_y = dr->vp_w = dr->vp_h = 0; dr->sc_w = dr->sc_h = 0; }
            dr->cb_slot = s_d3d.draw_count;
                vp_record_cb(s_d3d.draw_count, dr->vs_idx, dr);
            s_d3d.draw_count++;
            /* Anchor for merging the next DRAW_ARRAYS batch of this stream. */
            s_d3d.merge_prev_draw  = (primitive == RSX_PRIMITIVE_TRIANGLES);
            s_d3d.merge_first_end  = first + count;
        }
        return;
    }
    s_d3d.merge_prev_draw = 0;   /* any other primitive breaks the stream */

    u32 topo = (u32)rsx_primitive_topology(primitive);
    if (topo == RSX_TOPOLOGY_UNSUPPORTED) {
        /* Other primitives still needing index-buffer conversion
         * (line loops, triangle fans) — skip rather than draw wrong. */
        static int s_skipped_nontri = 0;
        if (s_skipped_nontri < 3) {
            printf("[D3D12] draw_arrays: skipping prim=%u (needs index conversion)\n",
                   primitive);
            s_skipped_nontri++;
        }
        return;
    }

    u32 record_offset = s_d3d.vb_offset;
    u32 actual_count  = upload_vertices_from_rsx(first, count);
    if (actual_count == 0) return;

    if (DRAW_ROOM()) {
        s_d3d.draws[s_d3d.draw_count].vb_byte_offset = record_offset;
        s_d3d.draws[s_d3d.draw_count].vertex_count   = actual_count;
        s_d3d.draws[s_d3d.draw_count].topology       = topo;
        s_d3d.draws[s_d3d.draw_count].textured       = 0;
        s_d3d.draws[s_d3d.draw_count].is_vp          = 0;
        s_d3d.draws[s_d3d.draw_count].is_copy        = 0;
        s_d3d.draws[s_d3d.draw_count].vs_pend        = 0;
        s_d3d.draws[s_d3d.draw_count].indexed        = 0;
        s_d3d.draws[s_d3d.draw_count].is_clear       = 0;
        s_d3d.draws[s_d3d.draw_count].rt_off         = 0;
        s_d3d.draw_count++;
    }
}

/* VTX_RAW (default on; VTX_RAW=0 = the CPU-converted float4 slots): an indexed
 * batch uploads the guest's own vertex bytes -- one memcpy of the index range
 * per interleaved stream -- and the VS decodes them (rsx_fetch). Converting
 * every attribute of every vertex into 256 B of float4s was the FIFO thread's
 * largest cost, and the FIFO thread sets the frame rate: when the guest's
 * command buffer fills, the game waits for it (cellGcm_fifo_recycle). */
extern u32 cellGcmResolveLocated(int local, u32 offset);
typedef struct {
    int ok;
    u32 ngrp, pitch;
    u32 goff[16], gstride[16], gpack[16];   /* guest offset (with location bit), stride, packed offset */
    u32 fmt[16][4];                          /* rsx_vfmt rows */
    float def[16][4];                        /* rsx_vdef rows */
} RawCfg;

static int vtx_raw_on(void)
{
    static int on = -1;
    if (on < 0) { const char* e = getenv("VTX_RAW"); on = e ? atoi(e) : 1; }
    return on && s_d3d.vp_raw_mapped;
}

static void raw_cfg(const rsx_state* st, RawCfg* c)
{
    memset(c, 0, sizeof *c);
    const u32 m = vp_fetch_mask(st);
    u32 order[16], no = 0;
    for (int i = 0; i < 16; i++) {
        const rsx_vertex_attrib* a = &st->vertex_attribs[i];
        memcpy(c->def[i], st->vertex_data4f[i], 16);
        if (!(m & (1u << i)) || !a->enabled || a->stride == 0) continue;
        if (a->frequency > 1) return;                       /* instancing: CPU path */
        u32 n = a->size ? a->size : 4; if (n > 4) n = 4;
        u32 bytes;
        switch (a->type) {
        case 2: bytes = 4 * n; break;
        case 1: case 3: case 5: bytes = 2 * n; break;
        case 4: case 7: bytes = n; break;
        case 6: bytes = 4; break;
        default: return;                                    /* unknown type: CPU path */
        }
        c->fmt[i][1] = a->type; c->fmt[i][2] = n; c->fmt[i][3] = 1;
        c->fmt[i][0] = bytes;                               /* temporarily: byte length */
        order[no++] = (u32)i;
    }
    /* group attributes into interleaved streams: same location and stride,
     * offsets within one stride of the stream's lowest offset */
    for (u32 x = 1; x < no; x++)                            /* sort by offset */
        for (u32 y = x; y > 0 && st->vertex_attribs[order[y]].offset < st->vertex_attribs[order[y-1]].offset; y--) {
            u32 t = order[y]; order[y] = order[y-1]; order[y-1] = t; }
    int grp_of[16];
    for (u32 x = 0; x < no; x++) {
        const rsx_vertex_attrib* a = &st->vertex_attribs[order[x]];
        int g = -1;
        for (u32 k = 0; k < c->ngrp; k++)
            if (c->gstride[k] == a->stride && ((c->goff[k] ^ a->offset) & 0x80000000u) == 0 &&
                a->offset >= c->goff[k] && a->offset - c->goff[k] < a->stride) { g = (int)k; break; }
        if (g < 0) { g = (int)c->ngrp++; c->goff[g] = a->offset; c->gstride[g] = a->stride; }
        const u32 in = a->offset - c->goff[g];
        if (in + c->fmt[order[x]][0] > a->stride) return;   /* attribute runs past its stream */
        grp_of[order[x]] = g;
        c->fmt[order[x]][0] = in;                           /* now: offset inside the stream */
    }
    u32 pk = 0;
    for (u32 k = 0; k < c->ngrp; k++) { c->gpack[k] = pk; pk += c->gstride[k]; }
    if (!c->ngrp || pk > 256) return;
    c->pitch = pk;
    for (u32 x = 0; x < no; x++) c->fmt[order[x]][0] += c->gpack[grp_of[order[x]]];
    c->ok = 1;
}

/* Guest vertices lo .. lo+n-1 of every stream into dst, packed c->pitch apart.
 * 0 when a stream is not contiguous on the host over that range. */
static int raw_copy_range(const RawCfg* c, u32 lo, u32 n, u8* dst)
{
    extern uint8_t* vm_base;
    for (u32 g = 0; g < c->ngrp; g++) {
        const int local = !(c->goff[g] & 0x80000000u);
        const u32 st = c->gstride[g];
        const u32 o0 = (c->goff[g] & 0x7FFFFFFFu) + lo * st;
        const u32 e0 = cellGcmResolveLocated(local, o0);
        const u32 e1 = cellGcmResolveLocated(local, o0 + (n - 1) * st);
        if (e1 - e0 != (n - 1) * st || (u64)e0 + (u64)n * st > 0x100000000ull) return 0;
        const u8* src = vm_base + e0;
        if (c->ngrp == 1) { memcpy(dst, src, (size_t)n * st); return 1; }
        for (u32 v = 0; v < n; v++) memcpy(dst + (size_t)v * c->pitch + c->gpack[g], src + (size_t)v * st, st);
    }
    return 1;
}

static void raw_copy_vertex(const RawCfg* c, u32 vi, u8* dst)
{
    extern uint8_t* vm_base;
    for (u32 g = 0; g < c->ngrp; g++) {
        const int local = !(c->goff[g] & 0x80000000u);
        const u32 e = cellGcmResolveLocated(local, (c->goff[g] & 0x7FFFFFFFu) + vi * c->gstride[g]);
        memcpy(dst + c->gpack[g], vm_base + e, c->gstride[g]);
    }
}

/* The rsx_vfmt / rsx_vdef / rsx_vraw block of a record's b0 slot. */
static void vp_record_raw(u32 slot, const RawCfg* c, u32 base, u32 first)
{
    if (!s_d3d.vp_cb_mapped || slot >= MAX_DRAWS) return;
    u8* dst = (u8*)s_d3d.vp_cb_mapped + ((u64)s_d3d.vp_parity * MAX_DRAWS + slot) * VP_CB_STRIDE
            + RSX_MAX_VERTEX_CONSTANTS * 16 + 32;
    memcpy(dst, c->fmt, 256);
    memcpy(dst + 256, c->def, 256);
    /* SV_VertexID arrives here as the bare index, without the draw's base
     * vertex (measured: subtracting the base drew spikes, the bare index draws
     * the title globe and menus right). VTX_RAW_VID0=0 subtracts it. */
    static int vid0 = -1; if (vid0 < 0) { const char* e = getenv("VTX_RAW_VID0"); vid0 = e ? atoi(e) : 1; }
    const u32 vr[4] = { 1u, vid0 ? 0u : first, (u32)s_d3d.vp_parity * VP_RAW_MAX + base, c->pitch };
    memcpy(dst + 512, vr, 16);
    { u8* tl = s_cbtail[s_d3d.vp_parity & 1][slot] + 32;   /* the slot tail copy (BOZ_GPU_OVERLAP) */
      memcpy(tl, c->fmt, 256); memcpy(tl + 256, c->def, 256); memcpy(tl + 512, vr, 16); }
}

/* Indexed triangles drawn indexed. Expanding every index into its own 256 B
 * vertex was ~55% of a BoZ battle frame (a vertex is shared by ~6 triangles).
 * A batch uploads its guest index range [lo..hi] once and writes u32 indices
 * relative to the record's base vertex P; later batches of the same stream
 * (RSX splits a mesh into <=256-index entries) reuse that block when they fit
 * in it, else upload their own. A batch whose range is far wider than its
 * index count falls back to one uploaded vertex per index. Returns 0 (nothing
 * written) when out of room, so the caller can use the expansion path. */
static int vp_ib_batch(const rsx_state* st, u32 first, u32 count, u32 P,
                       u32* blk_lo, u32* blk_hi, u32* blk_rel, u32* uploaded,
                       const RawCfg* rc, u32 raw_base)
{
    static u32* tmp = NULL; static u32 tmp_cap = 0;
    if (!st || !s_d3d.vp_ib_mapped || !s_d3d.vp_vb_mapped || !count) return 0;
    if (!st->vertex_attribs[0].enabled) return 0;
    if (s_d3d.vp_ib_offset + count > VP_IB_MAX) return 0;
    if (count > tmp_cap) { u32 nc = count + 4096; u32* t = (u32*)realloc(tmp, nc * 4u);
                           if (!t) return 0; tmp = t; tmp_cap = nc; }
    u32 lo = 0xFFFFFFFFu, hi = 0;
    for (u32 k = 0; k < count; k++) {
        u32 v = read_guest_index(st, first + k); tmp[k] = v;
        if (v < lo) lo = v; if (v > hi) hi = v;
    }
    const u32 vroom = VP_MAXV - s_d3d.vp_vb_offset / VP_VERT_STRIDE;
    u32* ib = (u32*)s_d3d.vp_ib_mapped + (u64)s_d3d.vp_parity * VP_IB_MAX + s_d3d.vp_ib_offset;
    VPSlot* vb = (VPSlot*)((u8*)s_d3d.vp_vb_mapped + (u64)s_d3d.vp_parity * VP_MAXV * VP_VERT_STRIDE);
    const u32 Q = s_d3d.vp_vb_offset / VP_VERT_STRIDE;      /* next free slot */
    *uploaded = 0;
    if (*blk_hi >= *blk_lo && lo >= *blk_lo && hi <= *blk_hi) {
        for (u32 k = 0; k < count; k++) ib[k] = *blk_rel + (tmp[k] - *blk_lo);
    } else {
        const u32 range = hi - lo + 1;
        const u32 lim = (count * 4u > 1024u) ? count * 4u : 1024u;
        /* raw: the record's packed vertices, slot Q at raw_base + (Q-P)*pitch */
        u8* rdst = rc ? (u8*)s_d3d.vp_raw_mapped + (u64)s_d3d.vp_parity * VP_RAW_MAX
                        + raw_base + (u64)(Q - P) * rc->pitch : NULL;
        if (range <= lim && range <= vroom) {
            if (rc) {
                if ((u64)raw_base + (u64)(Q - P + range) * rc->pitch + 16 > VP_RAW_MAX) return 0;
                if (!raw_copy_range(rc, lo, range, rdst)) return 0;
            } else
            read_vp_range(st, lo, range, &vb[(u64)Q * 16]);
            for (u32 k = 0; k < count; k++) ib[k] = (Q - P) + (tmp[k] - lo);
            *blk_lo = lo; *blk_hi = hi; *blk_rel = Q - P; *uploaded = range;
        } else if (count <= vroom) {
            if (rc && (u64)raw_base + (u64)(Q - P + count) * rc->pitch + 16 > VP_RAW_MAX) return 0;
            for (u32 k = 0; k < count; k++) {
                if (rc) raw_copy_vertex(rc, tmp[k], rdst + (u64)k * rc->pitch);
                else
                read_vp_vertex(st, tmp[k], &vb[(u64)(Q + k) * 16]);
                ib[k] = (Q - P) + k;
            }
            *uploaded = count;
        } else return 0;
    }
    s_d3d.vp_vb_offset += *uploaded * VP_VERT_STRIDE;
    s_d3d.vp_ib_offset += count;
    if (rc && *uploaded) s_d3d.vp_raw_off = raw_base + (Q - P + *uploaded) * rc->pitch;
    return 1;
}

static void d3d12_draw_indexed(void* ud, u32 primitive, u32 first, u32 count)
{
    /* RSX_LIVE_FEED_DBG=1: pair with the [feed] method counts so "the FIFO
     * carries no draw batches" can be checked against "the backend is told
     * to draw" in the same run. */
    { static int dbg = -1; if (dbg < 0) dbg = getenv("RSX_LIVE_FEED_DBG") ? 1 : 0;
      if (dbg) { static long long n = 0;
          if (((++n) % 20000) == 0)
              printf("[backend] indexed callbacks=%lld (prim=%u count=%u)\n", n, primitive, count), fflush(stdout); } }
    (void)ud;
    static int log_count = 0;
    if (log_count < 8) {
        printf("[D3D12] draw_indexed(prim=%u, first=%u, count=%u)\n",
               primitive, first, count);
        log_count++;
    }
    if (!s_d3d.pipeline_ready) return;
    if (count == 0 || count > MAX_VERTICES) return;
    if (!s_d3d.vp_vb_mapped || !s_d3d.vp_root_sig) return;

    /* Expand through the VP path (indices resolved CPU-side): QUADS -> two
     * triangles per quad, TRIANGLES straight through, STRIP/FAN -> triangle
     * list. Other primitives are skipped rather than drawn wrong. */
    u32 emitted = 0;
    u32 rec = s_d3d.vp_vb_offset;
    /* Indexed path (VTX_NOIB=1 = old expansion). Merge into the previous
     * record when this batch continues its stream. */
    int ib_new = 0; u32 ib_start = 0, ib_lo = 1, ib_hi = 0, ib_rel = 0;
    const RawCfg* ib_raw = NULL; u32 ib_rawbase = 0;
    { static int noib = -1; if (noib < 0) noib = getenv("VTX_NOIB") ? 1 : 0;
      const rsx_state* st = s_d3d.current_rsx_state;
      if (!noib && st && primitive == RSX_PRIMITIVE_TRIANGLES) {
          double _tv = perf_on() ? perf_now() : 0.0;
          static RawCfg rcfg;
          const RawCfg* rc = NULL;
          if (vtx_raw_on()) { raw_cfg(st, &rcfg); if (rcfg.ok) rc = &rcfg; }
          s_req_verts += count; s_req_draws++;
          D3D12DrawRecord* pv = s_d3d.draw_count > 0 ? &s_d3d.draws[s_d3d.draw_count - 1] : NULL;
          if (pv && pv->indexed && s_d3d.merge_prev_draw && s_d3d.merge_first_end == first &&
              pv->fp_addr == st->shader_program && pv->begin_epoch == st->begin_epoch &&
              pv->ib_start + pv->index_count == s_d3d.vp_ib_offset &&
              /* raw and converted records never merge; a raw one only while
               * its packed vertices end exactly where the next ones go */
              pv->raw == (rc != NULL) &&
              (!rc || (pv->raw_pitch == rc->pitch &&
                       pv->raw_base + (s_d3d.vp_vb_offset / VP_VERT_STRIDE - pv->raw_first) * rc->pitch
                           == s_d3d.vp_raw_off))) {
              u32 up = 0;
              if (vp_ib_batch(st, first, count, pv->vb_byte_offset / VP_VERT_STRIDE,
                              &pv->blk_lo, &pv->blk_hi, &pv->blk_rel, &up, rc, pv->raw_base)) {
                  pv->index_count += count; pv->vertex_count += up;
                  s_d3d.merge_first_end = first + count;
                  if (perf_on()) { s_perf_vtx += perf_now() - _tv; s_perf_nverts += up; }
                  return;
              }
          }
          ib_start = s_d3d.vp_ib_offset;
          u32 up = 0;
          ib_rawbase = (s_d3d.vp_raw_off + 15u) & ~15u;
          if (vp_ib_batch(st, first, count, rec / VP_VERT_STRIDE, &ib_lo, &ib_hi, &ib_rel, &up, rc, ib_rawbase)) {
              ib_new = 1; emitted = up ? up : 1; ib_raw = rc;
          } else if (rc && vp_ib_batch(st, first, count, rec / VP_VERT_STRIDE, &ib_lo, &ib_hi, &ib_rel, &up, NULL, 0)) {
              ib_new = 1; emitted = up ? up : 1;            /* raw did not fit: converted */
          }
          if (perf_on()) { s_perf_vtx += perf_now() - _tv; s_perf_nverts += up; }
      } }
    if (ib_new) { /* recorded below */ }
    else if (primitive == RSX_PRIMITIVE_QUADS)        emitted = upload_quads_vp_indexed(s_d3d.current_rsx_state, first, count);
    else if (primitive == RSX_PRIMITIVE_TRIANGLES)    emitted = upload_tris_vp_indexed(s_d3d.current_rsx_state, first, count);
    else if (primitive == RSX_PRIMITIVE_TRIANGLE_STRIP) emitted = upload_strip_vp_indexed(s_d3d.current_rsx_state, first, count, 0);
    else if (primitive == RSX_PRIMITIVE_TRIANGLE_FAN)   emitted = upload_strip_vp_indexed(s_d3d.current_rsx_state, first, count, 1);
    else {
        static int _skip = 0;
        if (_skip++ < 3)
            printf("[D3D12] draw_indexed: skipping prim=%u (not wired)\n", primitive);
        return;
    }
    /* Same BEGIN/END batch concatenation as the non-indexed path: this title's
     * fluid arrives as ~3000 DRAW_INDEX_ARRAY batches of 256, and 256 is not a
     * multiple of 3, so every batch after the first assembled out of phase. */
    if (emitted && !ib_new && s_d3d.merge_prev_draw && s_d3d.draw_count > 0 &&
        s_d3d.merge_first_end == first && primitive == RSX_PRIMITIVE_TRIANGLES &&
        !s_d3d.draws[s_d3d.draw_count - 1].indexed) {
        D3D12DrawRecord* pv = &s_d3d.draws[s_d3d.draw_count - 1];
        u32 fpnow = s_d3d.current_rsx_state
                    ? s_d3d.current_rsx_state->shader_program : 0;
        if (pv->is_vp && pv->topology == RSX_TOPOLOGY_TRIANGLES &&
            pv->fp_addr == fpnow &&
            pv->begin_epoch == (s_d3d.current_rsx_state
                                ? s_d3d.current_rsx_state->begin_epoch : 0) &&
            pv->vb_byte_offset + pv->vertex_count * VP_VERT_STRIDE == rec) {
            pv->vertex_count += emitted;
            s_d3d.merge_first_end = first + count;
            return;
        }
    }
    if (emitted && DRAW_ROOM()) {
        D3D12DrawRecord* dr = &s_d3d.draws[s_d3d.draw_count];
        dr->vb_byte_offset = rec;
        dr->vertex_count   = emitted;
        dr->topology       = RSX_TOPOLOGY_TRIANGLES;
        dr->textured       = s_d3d.tex_bound;
        dr->is_vp          = 1;
        dr->is_copy        = 0;   /* slots are reused: a stale copy flag skipped the draw */
        dr->indexed        = 0;
        dr->fp_addr = s_d3d.current_rsx_state ? s_d3d.current_rsx_state->shader_program : 0; fp_snap_record(dr);
        dr->fp_exp32 = s_d3d.current_rsx_state ?
            (int)(s_d3d.current_rsx_state->shader_control & 0x4Eu) : 0x40;
        dr->cull = rsx_cull_key(s_d3d.current_rsx_state);
        dr->stencil = rsx_stencil_key(s_d3d.current_rsx_state);
        dr->stencil_ref = s_d3d.current_rsx_state ? s_d3d.current_rsx_state->stencil_ref : 0;
        dr->zeta = s_d3d.current_rsx_state ? s_d3d.current_rsx_state->surface_zeta_offset : 0;
        dr->blend_color = s_d3d.current_rsx_state ? s_d3d.current_rsx_state->blend_color : 0;
        dr->aa_ctl = s_d3d.current_rsx_state ? s_d3d.current_rsx_state->aa_control : 0;
        dr->surf_fmt = s_d3d.current_rsx_state ? s_d3d.current_rsx_state->surface_format : 0;
        dr->begin_epoch = s_d3d.current_rsx_state ? s_d3d.current_rsx_state->begin_epoch : 0;
        dr->cmask = 0xF;
        if (s_d3d.current_rsx_state) {
            u32 _cm = s_d3d.current_rsx_state->color_mask;
            dr->cmask = ((_cm & 0x00010000) ? 1u : 0u)   /* R */
                      | ((_cm & 0x00000100) ? 2u : 0u)   /* G */
                      | ((_cm & 0x00000001) ? 4u : 0u)   /* B */
                      | ((_cm & 0x01000000) ? 8u : 0u);  /* A */
        }
        dr->alpha_ctl = 0;
        if (s_d3d.current_rsx_state)
            dr->alpha_ctl = ((s_d3d.current_rsx_state->alpha_test_enable ? 1u : 0u) << 16)
                          | ((s_d3d.current_rsx_state->alpha_func & 0xFFu) << 8)
                          | (s_d3d.current_rsx_state->alpha_ref & 0xFFu);
        for (int _u = 0; _u < D3D_TEX_UNITS; _u++) {
            dr->tex[_u].off = s_d3d.cur_texs[_u].off;
            dr->tex[_u].raw = s_d3d.cur_texs[_u].raw;
            dr->tex[_u].w   = s_d3d.cur_texs[_u].w;
            dr->tex[_u].h   = s_d3d.cur_texs[_u].h;
            dr->tex[_u].fmt = s_d3d.cur_texs[_u].fmt;
                    dr->tex[_u].ctrl1 = s_d3d.cur_texs[_u].ctrl1;
                    dr->tex[_u].cube  = s_d3d.cur_texs[_u].cube;
                    dr->tex[_u].mips  = s_d3d.cur_texs[_u].mips;
                    { static int tr = -1; if (tr < 0) tr = getenv("TEXRACE") ? 1 : 0;
                      dr->tex[_u].rcs = tr ? tex_src_csum(s_d3d.cur_texs[_u].off, s_d3d.cur_texs[_u].w,
                                                         s_d3d.cur_texs[_u].h, s_d3d.cur_texs[_u].fmt) : 0; }
                    dr->tex[_u].addr  = s_d3d.current_rsx_state ? s_d3d.current_rsx_state->textures[_u].address : 0;
                    dr->tex[_u].filt  = s_d3d.current_rsx_state ? s_d3d.current_rsx_state->textures[_u].filter : 0;
            dr->tex[_u].set = s_d3d.cur_texs[_u].set;
            dr->tex_rt[_u]  = -1;
        }
        dr->tex_slot = -1;
        s_shader_pending = 0; s_shader_sync = dr_must_wait(dr);
        dr->vs_idx = vp_get_vs(s_d3d.current_rsx_state); dr->vs_pend = s_shader_pending; s_shader_sync = 0;
        dr->is_clear = 0;
        dr->blend = s_d3d.current_rsx_state ? s_d3d.current_rsx_state->blend_enable : 1;
        dr->blend_key = rsx_blend_key(s_d3d.current_rsx_state, dr->blend);
        dr->rt_off = current_rt_off(&dr->rt_w, &dr->rt_h, dr->rt_mrt);
        dr->disp_off = s_cur_disp_raw;
        dr->rt_fmt = s_d3d.current_rsx_state ? s_d3d.current_rsx_state->surface_format : 0;
        if (s_d3d.current_rsx_state) {
            dr->vp_x = s_d3d.current_rsx_state->viewport_x;
            dr->vp_y = s_d3d.current_rsx_state->viewport_y;
            dr->vp_w = s_d3d.current_rsx_state->viewport_w;
            dr->vp_h = s_d3d.current_rsx_state->viewport_h;
            dr->sc_x = s_d3d.current_rsx_state->scissor_x;
            dr->sc_y = s_d3d.current_rsx_state->scissor_y;
            dr->sc_w = s_d3d.current_rsx_state->scissor_w;
            dr->sc_h = s_d3d.current_rsx_state->scissor_h;
        } else { dr->vp_x = dr->vp_y = dr->vp_w = dr->vp_h = 0; dr->sc_w = dr->sc_h = 0; }
        dr->cb_slot = s_d3d.draw_count;
                vp_record_cb(s_d3d.draw_count, dr->vs_idx, dr);
        dr->vr_len[0] = dr->vr_len[1] = 0;
        /* PARTDBG=1 (test): .pef particle draws (indexed, 24-byte vertices in main memory) -- how many of the
         * vertices they reference have a zero / non-finite / far position (red beams on Namek in ruins). */
        { static int pd = -1; if (pd < 0) pd = getenv("PARTDBG") ? 1 : 0;
          if (pd && ib_new && ib_raw && ib_raw->ngrp && ib_hi >= ib_lo && ib_raw->gstride[0] == 0x18
              && (ib_raw->goff[0] & 0x80000000u) && ib_hi - ib_lo < 65536) {
              extern uint8_t* vm_base;
              const u32 ea = cellGcmResolveLocated(0, (ib_raw->goff[0] & 0x7FFFFFFFu) + ib_lo * 0x18);
              u32 nz = 0, nbad = 0, nfar = 0; float mn[3] = { 1e30f, 1e30f, 1e30f }, mx[3] = { -1e30f, -1e30f, -1e30f };
              const u32 nv = ib_hi - ib_lo + 1;
              for (u32 v = 0; v < nv; v++) {
                  const u8* p = vm_base + ea + v * 0x18; float f[3];
                  for (int q = 0; q < 3; q++) { u32 x = ((u32)p[q*4] << 24) | ((u32)p[q*4+1] << 16) | ((u32)p[q*4+2] << 8) | p[q*4+3]; memcpy(&f[q], &x, 4); }
                  if (f[0] == 0.0f && f[1] == 0.0f && f[2] == 0.0f) { nz++; continue; }
                  if (!(f[0] == f[0]) || !(f[1] == f[1]) || !(f[2] == f[2]) || fabsf(f[0]) > 1e30f || fabsf(f[1]) > 1e30f || fabsf(f[2]) > 1e30f) { nbad++; continue; }
                  if (fabsf(f[0]) > 5000.0f || fabsf(f[1]) > 5000.0f || fabsf(f[2]) > 5000.0f) nfar++;
                  for (int q = 0; q < 3; q++) { if (f[q] < mn[q]) mn[q] = f[q]; if (f[q] > mx[q]) mx[q] = f[q]; }
              }
              static u32 ndump, nodd, ndraw, nwide, nwideodd; static u64 lastf;
              const int odd = nz || nbad || nfar;
              ndraw++; if (odd) nodd++;
              /* stage-wide effects (the field sparks: a 200 x 15 x 200 box) */
              if (nfar || mx[0] - mn[0] > 60.0f) { nwide++; if (nfar) nwideodd++; }
              if (odd && ndump < 12) {   /* raw bytes of the first 8 vertices */
                  ndump++;
                  fprintf(stderr, "[PARTDBG] frame %llu n=%u first=%u verts %u..%u ea=%08X zero=%u bad=%u far=%u tex0=%X bounds (%g %g %g)-(%g %g %g)%c",
                          (unsigned long long)s_d3d.frame_count, count, first, ib_lo, ib_hi, ea, nz, nbad, nfar, s_d3d.cur_texs[0].raw,
                          (double)mn[0], (double)mn[1], (double)mn[2], (double)mx[0], (double)mx[1], (double)mx[2], 10);
                  for (u32 v = 0; v < 8 && v < nv; v++) {
                      const u8* q = vm_base + ea + v * 0x18;
                      fprintf(stderr, "[PARTDBG]   v%u", v);
                      for (int b = 0; b < 24; b++) fprintf(stderr, "%s%02X", (b & 3) ? "" : " ", q[b]);
                      fprintf(stderr, "%c", 10);
                  }
              }
              if (s_d3d.frame_count != lastf && s_d3d.frame_count % 30 == 0) {
                  lastf = s_d3d.frame_count;
                  fprintf(stderr, "[PARTDBG] frame %llu: %u of %u particle batches odd in the last 30 frames; stage-wide %u, far %u%c",
                          (unsigned long long)s_d3d.frame_count, nodd, ndraw, nwide, nwideodd, 10);
                  nodd = ndraw = nwide = nwideodd = 0;
              }
          } }
        { static int vr = -1; if (vr < 0) vr = getenv("VTXRACE") ? 1 : 0;
          const rsx_state* st = s_d3d.current_rsx_state;
          if (vr && ib_new && st) {
              extern uint8_t* vm_base;
              const int il = ((st->index_array_dma & 0xF) == 0);
              const u32 isz = (((st->index_array_dma >> 4) & 0xF) == 1) ? 2u : 4u;
              dr->vr_ea[0] = cellGcmResolveLocated(il, st->index_array_offset + first * isz);
              dr->vr_len[0] = count * isz;
              dr->vr_cs[0] = tex_csum(vm_base + dr->vr_ea[0], dr->vr_len[0]);
              if (ib_raw && ib_raw->ngrp && ib_hi >= ib_lo) {
                  const int vl = !(ib_raw->goff[0] & 0x80000000u);
                  dr->vr_ea[1] = cellGcmResolveLocated(vl, (ib_raw->goff[0] & 0x7FFFFFFFu) + ib_lo * ib_raw->gstride[0]);
                  dr->vr_len[1] = (ib_hi - ib_lo + 1) * ib_raw->gstride[0];
                  if (dr->vr_len[1] > (8u << 20)) dr->vr_len[1] = 0;
                  else dr->vr_cs[1] = tex_csum(vm_base + dr->vr_ea[1], dr->vr_len[1]);
              }
          } }
        if (ib_new) {
            dr->indexed = 1; dr->ib_start = ib_start; dr->index_count = count;
            dr->blk_lo = ib_lo; dr->blk_hi = ib_hi; dr->blk_rel = ib_rel;
            dr->vertex_count = emitted;
            if (ib_raw) {
                dr->raw = 1; dr->raw_base = ib_rawbase; dr->raw_pitch = ib_raw->pitch;
                dr->raw_first = rec / VP_VERT_STRIDE;
                vp_record_raw(dr->cb_slot, ib_raw, ib_rawbase, dr->raw_first);
            }
        }
        s_d3d.draw_count++;
        /* Anchor for merging the next batch of this indexed stream. */
        s_d3d.merge_prev_draw = (primitive == RSX_PRIMITIVE_TRIANGLES);
        s_d3d.merge_first_end = first + count;
    }
}

static void d3d12_bind_texture(void* ud, u32 unit, const rsx_texture_state* tex)
{
    (void)ud;
    extern uint8_t* vm_base;
    extern u32 cellGcmResolveOffset(u32);

    u32 width  = (tex->image_rect >> 16) & 0xFFFF;
    u32 height = tex->image_rect & 0xFFFF;
    u32 format = (tex->format >> 8) & 0xFF;
    u32 offset = tex->offset;
    /* CUBEDBG=1: NV4097_SET_TEXTURE_FORMAT bit 2 is the cubemap flag, and the
     * line above throws it away with the rest of the low byte. Nothing in this
     * backend handles cube textures, so a cubemap bound for an environment
     * reflection is sampled as a plain 2D image -- which is what the chrome
     * faucet's black patches and banded escutcheons look like. */
    { static int cd = -1;
      if (cd < 0) { const char* e = getenv("CUBEDBG"); cd = e ? atoi(e) : 0; }
      if (cd && (tex->format & 4)) {
          static u32 seen[8]; static int ns = 0; int known = 0;
          for (int k = 0; k < ns; k++) if (seen[k] == offset) known = 1;
          if (!known && ns < 8) { seen[ns++] = offset;
              fprintf(stderr, "[CUBE] unit=%u offset=0x%08X %ux%u fmt=0x%02X"
                              " raw_format=0x%08X (cubemap bit SET)%c",
                      unit, offset, width, height, format, tex->format, 10); }
      } }

    { extern int g_boz_trace_left; static int _arm = 0;   /* BoZ debug: trace methods after a 0x9E bind */
      if (getenv("BOZ_9E") && ((tex->format >> 8) & 0x9F) == 0x9E && _arm < 3) { _arm++; g_boz_trace_left = 80; } }
    static int log_count = 0;
    static int log_cap = -1;   /* BoZ local patch: TEXLOG=N raises the cap (default 10) */
    if (log_cap < 0) { const char* e = getenv("TEXLOG"); log_cap = e ? atoi(e) : 10; }
    if (log_count < log_cap) {
        printf("[D3D12] bind_texture(unit=%u, offset=0x%X, fmt=0x%02X, %ux%u)\n",
               unit, offset, format, width, height);
        log_count++;
    }
    /* MOVIE_BIND=1: trace movie-plane binds (640x360 Y / 320x180 U/V) with the
     * resolved EA + a content probe -- used to diagnose the Bink frame-buffer
     * ring mismatch (the draw binds a cleared buffer 0x4D80 before the one the
     * decoder actually fills). */
    if (getenv("MOVIE_BIND") &&
        ((width == 640 && height == 360) || (width == 320 && height == 180))) {
        extern u32 cellGcmResolveLocated(int local, u32 offset);
        static int _mv = 0; if (_mv++ < 24) {
            /* Resolve the SAME raw offset both ways -- as LOCAL (VRAM) and as MAIN
             * (IO-mapped) -- and count nonzero bytes over the whole plane for each.
             * If the plane the game declares (loc bits fmt&3) is zero but the OTHER
             * pool has content, the decoder wrote to a different memory space than
             * our texture resolve picked (the local-vs-main mismatch). */
            u32 loc = tex->format & 3;               /* 1=LOCAL, 2=MAIN */
            u32 ea_loc  = cellGcmResolveLocated(1, offset);
            u32 ea_main = cellGcmResolveLocated(0, offset);
            u32 plane = width * height;
            u32 nz_loc = 0, nz_main = 0;
            if (vm_base) for (u32 i = 0; i < plane; i += 137) {
                if (vm_base[ea_loc  + i]) nz_loc++;
                if (vm_base[ea_main + i]) nz_main++;
            }
            fprintf(stderr, "[mv-bind] unit=%u fmt=0x%02X loc=%u %ux%u off=0x%X | LOCAL ea=0x%08X nz=%u | MAIN ea=0x%08X nz=%u\n",
                    unit, format, loc, width, height, offset,
                    ea_loc, nz_loc, ea_main, nz_main);
        }
    }

    if (!vm_base || width == 0 || height == 0) return;

    /* Record the currently-bound atlas so subsequent quad draws sample it. The
     * actual GPU upload happens in render_frame (we have no open command list
     * here). Only the 8-bit single-channel font atlas (B8, RSX fmt base 0x81 /
     * as-seen 0xA1 with the LN flag) is wired up so far; other formats fall
     * back to untextured. */
    u32 base_fmt = format & 0x9F;   /* strip LN(0x20)/UN(0x40) flags */
    /* VP path: record the latest bound texture (any supported format) so draws
     * can carry it per-draw. Location bits (format[1:0]): 1 = LOCAL, 2 = MAIN. */
    extern u32 cellGcmResolveLocated(int local, u32 offset);
    if (unit < D3D_TEX_UNITS &&
        (base_fmt == 0x81 /* B8 */ || base_fmt == 0x85 /* A8R8G8B8 */ ||
         base_fmt == 0x8B /* G8B8: LBP's font atlas */ ||
         (base_fmt >= 0x86 && base_fmt <= 0x88) /* DXT1/23/45 */ ||
         base_fmt == 0x9A /* W16Z16Y16X16 half-float: RTT intermediates */ ||
         base_fmt == 0x9E /* BoZ: D8R8G8B8, the CRI movie frame */)) {
        /* TEX_RESOLVE_AUTO=1: resolve through the page tables (local-page map
         * then IO table) instead of trusting the format's location bits. A
         * texture the guest built in main memory but tagged local resolves to
         * untouched VRAM and samples as all-zero -- geometry renders, flat. */
        { static int _ra = -1; if (_ra < 0) _ra = getenv("TEX_RESOLVE_AUTO") ? 1 : 0;
          extern u32 cellGcmResolveIO(u32);
          u32 _r = 0;
          if (_ra) _r = cellGcmResolveIO(offset);          /* IO table first */
          if (!_r) _r = cellGcmResolveLocated((tex->format & 3) == 1, offset);
          /* TEX_PROBE=1: the location bits are not always right. This title
           * binds its menu textures with a location that resolves into main
           * memory, where the bytes are all zero, while the same raw offset
           * resolved as LOCAL lands on real data -- so 100k menu draws sample
           * black and the menu never appears. When the chosen resolution is
           * empty over a sample and the other one is not, take the other. */
          { static int _tp = -1;
            if (_tp < 0) _tp = getenv("TEX_PROBE") ? 1 : 0;
            if (_tp && vm_base && _r) {
                u32 alt = cellGcmResolveLocated((tex->format & 3) != 1, offset);
                if (alt && alt != _r && alt < 0xE0000000u && _r < 0xE0000000u) {
                    u32 span = width * height / 2;
                    if (span > 4096) span = 4096;
                    u32 nz_r = 0, nz_a = 0;
                    for (u32 i = 0; i < span; i += 7) {
                        if (vm_base[_r  + i]) nz_r++;
                        if (vm_base[alt + i]) nz_a++;
                    }
                    if (nz_r == 0 && nz_a > 0) {
                        static u32 seen[32]; static int ns = 0; int known = 0;
                        for (int k = 0; k < ns; k++) if (seen[k] == offset) known = 1;
                        if (!known && ns < 32) { seen[ns++] = offset;
                            fprintf(stderr, "[TEX_PROBE] 0x%08X: %s empty, using %s"
                                            " (%u non-zero)%c", offset,
                                    ((tex->format & 3) == 1) ? "local" : "main",
                                    ((tex->format & 3) == 1) ? "main" : "local",
                                    nz_a, 10); }
                        _r = alt;
                    }
                }
            } }
          s_d3d.cur_texs[unit].off = _r; }
        s_d3d.cur_texs[unit].raw = offset;
        s_d3d.cur_texs[unit].w = width; s_d3d.cur_texs[unit].h = height;
        s_d3d.cur_texs[unit].fmt = format;   /* full byte: LN(0x20)/UN(0x40) kept */
        s_d3d.cur_texs[unit].ctrl1 = tex->control1;
        s_d3d.cur_texs[unit].cube  = (tex->format & 4) ? 1 : 0;
        s_d3d.cur_texs[unit].mips  = (tex->format >> 16) & 0xFFFFu;
        if (getenv("TEXFMTDBG")) { static u32 seen[64]; static int ns=0;
            u32 k = (unit<<24) | (((tex->format>>8) & 0xFFu)<<16) | (width & 0xFFFFu);
            int f=0; for (int i=0;i<ns;i++) if (seen[i]==k) f=1;
            if (!f && ns < 64) { seen[ns++]=k;
                fprintf(stderr, "[TEXFMT] unit=%u fmt=0x%02X %ux%u mips=%u cube=%d off=0x%X%c",
                        unit, (tex->format >> 8) & 0xFFu, width, height,
                        (tex->format>>16)&0xFFFFu, (tex->format&4)?1:0, offset, 10); } }
        s_d3d.cur_texs[unit].set = 1;
    }
    if (base_fmt == 0x81 /* B8 */) {
        s_d3d.tex_src_offset = cellGcmResolveLocated((tex->format & 3) == 1, offset);
        if (s_d3d.tex_w != width || s_d3d.tex_h != height) {
            /* dims changed -> resource must be (re)created in render_frame */
            s_d3d.tex_ready = 0;
        }
        s_d3d.tex_w     = width;
        s_d3d.tex_h     = height;
        s_d3d.tex_bound = 1;
        s_d3d.tex_dirty = 1;
    } else {
        s_d3d.tex_bound = 0;
    }
}

static void d3d12_set_vertex_attribs(void* ud, const rsx_state* state)
{
    (void)ud;
    s_d3d.current_rsx_state = state;

    /* Log enabled vertex attributes for debugging. RSX_VTXDBG=<N> raises the
     * cap: the fixed 5 were all consumed by boot-time setup, so the layouts the
     * real draws use were never printed. */
    static int log_count = 0, log_cap = -1;
    if (log_cap < 0) { const char* e = getenv("RSX_VTXDBG"); log_cap = e ? atoi(e) : 5; }
    if (log_count < log_cap) {
        printf("[D3D12] set_vertex_attribs:\n");
        for (int i = 0; i < 16; i++) {
            const rsx_vertex_attrib* a = &state->vertex_attribs[i];
            if (a->enabled) {
                const char* type_name = "?";
                switch (a->type) {
                case 1: type_name = "snorm16"; break;
                case 2: type_name = "float32"; break;
                case 3: type_name = "float16"; break;
                case 4: type_name = "ubyte"; break;
                case 5: type_name = "s16"; break;
                case 7: type_name = "ubyte256"; break;
                }
                printf("  attrib[%d]: %s x%u, stride=%u, offset=0x%X\n",
                       i, type_name, a->size, a->stride, a->offset);
            }
        }
        log_count++;
    }
}

static void d3d12_set_shader(void* ud, const rsx_state* state)
{
    (void)ud;
    s_d3d.current_rsx_state = state;

    static int log_count = 0;
    if (log_count < 5) {
        printf("[D3D12] set_shader: fp_addr=0x%08X, vp_load=%u, output_mask=0x%08X\n",
               state->fragment_program_addr, state->transform_program_load,
               state->vertex_attrib_output_mask);
        log_count++;
    }

    /* TODO: Look up or compile a PSO matching this shader combination.
     * For now we use the basic vertex-colored PSO for everything. */
}

static void d3d12_set_blend(void* ud, const rsx_state* state)
{
    (void)ud;
    /* TODO: modify PSO blend state or use dynamic state.
     * D3D12 requires PSO recreation for blend state changes,
     * so we'd need a PSO cache keyed by blend configuration. */
    static int log_count = 0;
    if (log_count < 5) {
        printf("[D3D12] set_blend(enable=%d, sfactor=0x%X, dfactor=0x%X)\n",
               state->blend_enable, state->blend_sfactor, state->blend_dfactor);
        log_count++;
    }
}

static void d3d12_set_depth_stencil(void* ud, const rsx_state* state)
{
    (void)ud;
    static int log_count = 0;
    if (log_count < 5) {
        printf("[D3D12] set_depth_stencil(depth=%d, stencil=%d, func=0x%X)\n",
               state->depth_test_enable, state->stencil_test_enable,
               state->depth_func);
        log_count++;
    }
}

/* ---------------------------------------------------------------------------
 * Backend registration
 * -----------------------------------------------------------------------*/

static rsx_backend s_d3d12_backend = {0};

/* ---------------------------------------------------------------------------
 * Public API
 * -----------------------------------------------------------------------*/

int rsx_d3d12_backend_init(u32 width, u32 height, const char* title)
{
    memset(&s_d3d, 0, sizeof(s_d3d));
    s_d3d.width = width;
    s_d3d.height = height;
    s_d3d.clear_color[0] = 0.0f;
    s_d3d.clear_color[1] = 0.0f;
    s_d3d.clear_color[2] = 0.1f;
    s_d3d.clear_color[3] = 1.0f;

    /* Debug: dump the first N presented frames to BMP if CELLMARK_DUMP is set
     * (its numeric value when > 1, else 24). */
    {
        const char* dv = getenv("CELLMARK_DUMP");
        int n = dv ? atoi(dv) : 0;
        s_d3d.dump_frames_left = dv ? (n > 1 ? n : 24) : 0;
        /* CELLMARK_DUMP_SKIP=N: ignore the first N presents before dumping.
         * The opening frames are the loading screen; the interesting content
         * only appears once the sim SPUs have advanced the scene. */
        { const char* sv = getenv("CELLMARK_DUMP_SKIP");
          s_d3d.dump_skip_left = sv ? atoi(sv) : 0; }
    }

    /* Create window */
    {
        extern char g_rsx_title_base[128];
        snprintf(g_rsx_title_base, sizeof(g_rsx_title_base), "%s",
                 title ? title : "ps3recomp");
    }
    s_d3d.hwnd = create_window(width, height, title);
    if (!s_d3d.hwnd) {
        printf("[D3D12] ERROR: Window creation failed\n");
        return -1;
    }

    /* Initialize D3D12 */
    if (init_d3d12(width, height) != 0) {
        printf("[D3D12] ERROR: D3D12 initialization failed\n");
        return -1;
    }

    /* Set up backend callbacks */
    s_d3d12_backend.userdata          = &s_d3d;
    s_d3d12_backend.init              = d3d12_init;
    s_d3d12_backend.shutdown          = d3d12_shutdown;
    s_d3d12_backend.begin_frame       = d3d12_begin_frame;
    s_d3d12_backend.end_frame         = d3d12_end_frame;
    s_d3d12_backend.present           = d3d12_present;
    s_d3d12_backend.clear             = d3d12_clear;
    s_d3d12_backend.set_render_target = d3d12_set_render_target;
    s_d3d12_backend.set_viewport      = d3d12_set_viewport;
    s_d3d12_backend.set_blend         = d3d12_set_blend;
    s_d3d12_backend.set_depth_stencil = d3d12_set_depth_stencil;
    s_d3d12_backend.set_shader        = d3d12_set_shader;
    s_d3d12_backend.set_vertex_attribs = d3d12_set_vertex_attribs;
    s_d3d12_backend.draw_arrays       = d3d12_draw_arrays;
    s_d3d12_backend.draw_indexed      = d3d12_draw_indexed;
    s_d3d12_backend.bind_texture      = d3d12_bind_texture;

    rsx_set_backend(&s_d3d12_backend);
    cso_preload_start();

    s_d3d.initialized = 1;
    s_d3d.last_fps_time = GetTickCount64();

    printf("[D3D12] Backend ready: %ux%u\n", width, height);
    return 0;
}

void rsx_d3d12_backend_shutdown(void)
{
    if (!s_d3d.initialized) return;

    wait_for_gpu();

    /* Release D3D12 resources */
    if (s_d3d.vertex_buffer) {
        s_d3d.vertex_buffer->lpVtbl->Unmap(s_d3d.vertex_buffer, 0, NULL);
        s_d3d.vertex_buffer->lpVtbl->Release(s_d3d.vertex_buffer);
    }
    if (s_d3d.pipeline_state)        s_d3d.pipeline_state->lpVtbl->Release(s_d3d.pipeline_state);
    if (s_d3d.pipeline_state_lines)  s_d3d.pipeline_state_lines->lpVtbl->Release(s_d3d.pipeline_state_lines);
    if (s_d3d.pipeline_state_points) s_d3d.pipeline_state_points->lpVtbl->Release(s_d3d.pipeline_state_points);
    if (s_d3d.depth_buffer) s_d3d.depth_buffer->lpVtbl->Release(s_d3d.depth_buffer);
    if (s_d3d.dsv_heap)     s_d3d.dsv_heap->lpVtbl->Release(s_d3d.dsv_heap);
    if (s_d3d.root_signature) s_d3d.root_signature->lpVtbl->Release(s_d3d.root_signature);
    if (s_d3d.fence) s_d3d.fence->lpVtbl->Release(s_d3d.fence);
    if (s_d3d.fence_event) CloseHandle(s_d3d.fence_event);
    if (s_d3d.cmd_list) s_d3d.cmd_list->lpVtbl->Release(s_d3d.cmd_list);
    for (u32 i = 0; i < FRAME_COUNT; i++) {
        if (s_d3d.cmd_allocators[i]) s_d3d.cmd_allocators[i]->lpVtbl->Release(s_d3d.cmd_allocators[i]);
        if (s_d3d.render_targets[i]) s_d3d.render_targets[i]->lpVtbl->Release(s_d3d.render_targets[i]);
    }
    if (s_d3d.rtv_heap) s_d3d.rtv_heap->lpVtbl->Release(s_d3d.rtv_heap);
    dm_release();
    if (s_d3d.swap_chain) s_d3d.swap_chain->lpVtbl->Release(s_d3d.swap_chain);
    if (s_d3d.cmd_queue) s_d3d.cmd_queue->lpVtbl->Release(s_d3d.cmd_queue);
    if (s_d3d.device) s_d3d.device->lpVtbl->Release(s_d3d.device);

    if (s_d3d.hwnd) DestroyWindow(s_d3d.hwnd);

    rsx_set_backend(NULL);
    s_d3d.initialized = 0;

    printf("[D3D12] Backend shut down\n");
}

/* The window was closed and the process is about to end: keep what a normal exit would save. */
void rsx_d3d12_backend_window_closed(void)
{
    plib_save();
    console_show_again();
}

int rsx_d3d12_backend_pump_messages(void)
{
    MSG msg;
    while (PeekMessageA(&msg, NULL, 0, 0, PM_REMOVE)) {
        if (msg.message == WM_QUIT) return -1;
        TranslateMessage(&msg);
        DispatchMessageA(&msg);
    }
    return s_d3d.window_closed ? -1 : 0;
}

void rsx_d3d12_backend_present(void)
{
    if (blink_dbg())
        printf("[PRESENT] draws=%u clears_since_last=%u clear_presents=%u\n",
               s_d3d.draw_count, s_dbg_clears_since_present, s_clear_presents);
    s_dbg_clears_since_present = 0;

    /* Once frame-boundary presents are active (d3d12_clear presents each
     * completed frame as the drain crosses into the next one), the ticker
     * present would only ever show the partially-accumulated NEXT frame --
     * that partial present right after the FIFO ring recycle was the visible
     * blink. Keep the ticker present solely as the boot-time fallback (before
     * the first framed clear arrives). */
    if (s_clear_presents > 0)
        return;

    /* Same display gate as d3d12_present: a batch of offscreen pass work only
     * (render-to-texture) keeps accumulating until its composite arrives.
     * Empty batches present only until the first real frame -- after that an
     * empty present is a flip/drain race and wipes the screen for a frame
     * (wave: black flashes and layout flicker between frames). */
    static int s_seen_content = 0;
    int has_display = (s_d3d.draw_count == 0 && !s_seen_content);
    for (u32 _i = 0; _i < s_d3d.draw_count && _i < MAX_DRAWS; _i++)
        if (!s_d3d.draws[_i].is_clear && s_d3d.draws[_i].rt_off == 0) {
            has_display = 1;
            break;
        }
    /* The guest-framebuffer present needs the pass to run at all. */
    { static int gfb = -1;
      if (gfb < 0) { const char* e = getenv("GCM_GUEST_FB"); gfb = e ? 1 : 0; }
      if (gfb) has_display = 1; }
    if (s_composite_src) has_display = 1;
    if (has_display && s_d3d.draw_count > 0) s_seen_content = 1;

    /* VP_SUBMIT=<N>: has_display gates render_frame() entirely, so a batch whose
     * records all target an OFFSCREEN rt (rt_off != 0) presents without ever
     * running the draw pass -- the backbuffer then shows only the clear, which
     * reads as "nothing rasterizes" from every downstream check. */
    { static int cap = -1, n = 0;
      if (cap < 0) { const char* e = getenv("VP_SUBMIT"); cap = e ? atoi(e) : 0; }
      if (cap && n < cap && s_d3d.draw_count) { n++;
        u32 onscreen = 0, offscreen = 0, clears = 0;
        for (u32 _i = 0; _i < s_d3d.draw_count && _i < MAX_DRAWS; _i++) {
            if (s_d3d.draws[_i].is_clear) { clears++; continue; }
            if (s_d3d.draws[_i].rt_off) offscreen++; else onscreen++;
        }
        { /* Which surfaces the batch's draws actually target -- "offscreen=57"
           * does not say whether they all go to one RT or scatter. */
          u32 offs[8]; u32 cnt[8]; int nd = 0;
          for (u32 _i = 0; _i < s_d3d.draw_count && _i < MAX_DRAWS; _i++) {
              if (s_d3d.draws[_i].is_clear) continue;
              u32 o = s_d3d.draws[_i].rt_off; int f = -1;
              for (int _j = 0; _j < nd; _j++) if (offs[_j] == o) { f = _j; break; }
              if (f < 0) { if (nd < 8) { offs[nd] = o; cnt[nd] = 1; nd++; } }
              else cnt[f]++;
          }
          { u32 vp = 0, novp = 0;
            for (u32 _i = 0; _i < s_d3d.draw_count && _i < MAX_DRAWS; _i++) {
                if (s_d3d.draws[_i].is_clear) continue;
                if (s_d3d.draws[_i].is_vp) vp++; else novp++;
            }
            /* The execution loop skips anything without is_vp, so a batch full
             * of !is_vp records is counted, gated and then never drawn. */
            fprintf(stderr, "[PRESENTGATE] is_vp=%u not_vp=%u%c", vp, novp, 10); }
          fprintf(stderr, "[PRESENTGATE] targets:");
          for (int _j = 0; _j < nd; _j++)
              fprintf(stderr, " 0x%08X x%u", offs[_j], cnt[_j]);
          fprintf(stderr, "%c", 10); }
        fprintf(stderr, "[PRESENTGATE] records=%u onscreen=%u offscreen=%u clears=%u"
                        " has_display=%d seen_content=%d -> render_frame=%s\n",
                s_d3d.draw_count, onscreen, offscreen, clears, has_display,
                s_seen_content, (s_d3d.initialized && has_display) ? "YES" : "SKIPPED"); } }

    /* Execute the batch whenever it has draws. Gating the whole call on
     * has_display meant a render-to-texture pass -- every draw targeting an
     * offscreen surface -- was DISCARDED rather than deferred, so the texture
     * it produces was never written and whatever sampled it later read an
     * empty resource. Only the Present needs onscreen content. */
    if (s_d3d.initialized && (has_display || s_d3d.draw_count > 0)) {
        { extern void rsx_reset_upload_claims(void);
          static int remap = -1;
          if (remap < 0) { const char* e = getenv("TEX_REMAP"); remap = e ? atoi(e) : 0; }
          if (remap) rsx_reset_upload_claims(); }
        s_present_this_frame = has_display;
        /* Tests. STALL_EVERY=<n>:<ms>: hold this (present + FIFO walker) thread for <ms> every <n>th
         * frame -- what a hitch or a slow PC does to the walker. SPLITCAP=<dir>: when a frame has far
         * fewer draw records than the one before, write the FIFO word trace (with its markers) two
         * frames later to <dir>/split_NN.bin and say so ([SPLIT]). */
        { static int se_n = -1, se_ms; static u32 se_k;
          if (se_n < 0) { const char* e = getenv("STALL_EVERY"); se_n = 0;
                          if (e) { se_n = atoi(e); const char* c = strchr(e, ':'); se_ms = c ? atoi(c + 1) : 100; } }
          if (se_n > 0 && ++se_k % (u32)se_n == 0) Sleep((DWORD)se_ms); }
        { extern void cellGcm_ftr_mark(u32 tag, u32 v); cellGcm_ftr_mark(0xFFFFFFF4u, s_d3d.draw_count); }
        { static const char* sd = (const char*)1; static u32 prev, ncap; static int due;
          if (sd == (const char*)1) sd = getenv("SPLITCAP");
          if (sd && *sd) {
              const u32 nd = s_d3d.draw_count;
              if (due && --due == 0 && ncap < 8) {
                  extern void cellGcm_fifo_trace_dump_all(const char* path);
                  char fp[600]; snprintf(fp, sizeof fp, "%s/split_%02u.bin", sd, ncap++);
                  cellGcm_fifo_trace_dump_all(fp);
                  fprintf(stderr, "[SPLIT] trace written: %s%c", fp, 10);
              }
              if (prev > 100 && nd * 10u < prev * 8u && !due) {
                  fprintf(stderr, "[SPLIT] frame %llu: %u draw records after %u%c", (unsigned long long)s_d3d.frame_count, nd, prev, 10);
                  due = 3;
              }
              prev = nd;
          } }
        s_rf_path = 3; render_frame();
        s_present_this_frame = 1;
    }
}
u32 rsx_d3d12_draw_count_now(void) { return s_d3d.draw_count; }

#else /* !_WIN32 */

#include <ps3emu/ps3types.h>   /* u32 (header includes above are inside the _WIN32 guard) */
#include <stdio.h>

/* Stub for non-Windows — D3D12 is Windows-only */
int rsx_d3d12_backend_init(u32 w, u32 h, const char* t)
{
    (void)w; (void)h; (void)t;
    printf("[D3D12] Not available on this platform (use Vulkan backend)\n");
    return -1;
}
void rsx_d3d12_backend_shutdown(void) {}
void rsx_d3d12_backend_window_closed(void) {}
int rsx_d3d12_backend_pump_messages(void) { return 0; }
void rsx_d3d12_backend_present(void) {}
void rsx_d3d12_interp_tick(void) {}
double rsx_d3d12_interp_wait_ms(void) { return -1.0; }
u32 rsx_d3d12_draw_count_now(void) { return 0; }

#endif /* _WIN32 */
