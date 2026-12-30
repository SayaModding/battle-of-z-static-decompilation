/*
 * ps3recomp - RSX guest vertex fetch (see rsx_vertex_fetch.h)
 */
#include "rsx_vertex_fetch.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

float rsx_rd_bef(const u8* p)
{
    u32 w; memcpy(&w, p, 4);
    w = ((w >> 24) & 0xFFu) | ((w >> 8) & 0xFF00u) |
        ((w << 8) & 0xFF0000u) | ((w << 24) & 0xFF000000u);
    float f; memcpy(&f, &w, 4); return f;
}

float rsx_rd_half_be(const u8* p)
{
    u16 h = (u16)((p[0] << 8) | p[1]);
    u32 sgn = (h >> 15) & 1u, exp = (h >> 10) & 0x1Fu, man = h & 0x3FFu, f;
    if (exp == 0)        f = sgn << 31;
    else if (exp == 31)  f = (sgn << 31) | 0x7F800000u | (man << 13);
    else                 f = (sgn << 31) | ((exp - 15u + 127u) << 23) | (man << 13);
    float o; memcpy(&o, &f, 4); return o;
}

void rsx_fetch_attrib(const rsx_state* st, int idx, u32 vi, float out[4])
{
    /* A disabled attribute array feeds the CONSTANT vertex attribute register
     * (NV4097_SET_VERTEX_DATA4F_M), not zero -- same rule as glColor4f with
     * the colour array off. Defaulting these to black multiplied Rubber
     * Ducky's duck texture away in the fragment program. Components the array
     * does not supply (size < 4) keep the register's value too. */
    out[0] = st->vertex_data4f[idx][0];
    out[1] = st->vertex_data4f[idx][1];
    out[2] = st->vertex_data4f[idx][2];
    out[3] = st->vertex_data4f[idx][3];

    const rsx_vertex_attrib* a = &st->vertex_attribs[idx];
    if (!a->enabled || a->stride == 0 || !vm_base) return;
    /* VTX_FMTLOG=1: each distinct (attribute, type, size, stride) once. */
    { static int fl = -1; if (fl < 0) fl = getenv("VTX_FMTLOG") ? 1 : 0;
      if (fl) { static u32 seen[256]; static int ns = 0;
          u32 sig = (u32)idx | (a->type << 4) | (a->size << 8) | (a->stride << 12);
          int f = 0; for (int i = 0; i < ns; i++) if (seen[i] == sig) f = 1;
          if (!f && ns < 256) { seen[ns++] = sig;
              fprintf(stderr, "[VTXFMT] attr=%d type=%u size=%u stride=%u\n", idx, a->type, a->size, a->stride); } } }

    /* Vertex frequency divisor (instancing). freq 0/1 = per-vertex. For
     * freq > 1 the element index is either vertex/freq (DIVIDE: per-instance
     * data advances once per freq verts) or vertex%freq (MODULO: a mesh
     * repeats every freq verts). NV4097_SET_FREQUENCY_DIVIDER_OPERATION's
     * per-attribute bit selects MODULO. DeferredShading's cube rings need
     * this: the shared cube mesh is MODULO, the per-instance transform in
     * attrib9 is DIVIDE -- without it attrib9 advanced every vertex and the
     * instanced cubes drew with garbage transforms (only the baseplate,
     * which isn't instanced, survived). */
    u32 ei = vi;
    if (a->frequency > 1) {
        static int nofreq = -1;                 /* VP_NOFREQ: instancing kill-switch */
        if (nofreq < 0) nofreq = getenv("VP_NOFREQ") ? 1 : 0;
        if (!nofreq)
            ei = (st->frequency_divider_op & (1u << idx))
                     ? (vi % a->frequency)      /* MODULO: repeat mesh */
                     : (vi / a->frequency);     /* DIVIDE: per-instance */
    }

    /* Bit 31 of the vertex-array OFFSET selects the context DMA: 0 = LOCAL
     * (VRAM), 1 = MAIN (IO-mapped system memory). Resolve LOCAL as local --
     * routing it through cellGcmResolveOffset lets the IO table win for any
     * offset whose page the IO region also covers. One title's vertex arrays
     * sit at offsets like 0x4480, shadowed by its 1MB IO window at 0x11100000:
     * the array was uploaded to VRAM 0xC0004480 but resolved to main
     * 0x11104480, which is empty -- so every INDEXED mesh fetched zeros and
     * collapsed to the origin, while non-indexed geometry whose arrays lie
     * outside the shadowed pages drew fine. */
    u32 off = (a->offset & 0x7FFFFFFFu) + ei * a->stride;
    const u8* p = vm_base + ((a->offset & 0x80000000u)
        ? cellGcmResolveLocated(0, off)   /* MAIN:  IO offset table          */
        : cellGcmResolveLocated(1, off)); /* LOCAL: VRAM, never the IO table */

    u32 n = a->size ? a->size : 4; if (n > 4) n = 4;
    switch (a->type) {
    case 2: /* CELL_GCM_VERTEX_F: float32 BE */
        for (u32 k = 0; k < n; k++) out[k] = rsx_rd_bef(p + k * 4);
        break;
    case 3: /* SF: half float BE */
        for (u32 k = 0; k < n; k++) out[k] = rsx_rd_half_be(p + k * 2);
        break;
    case 4: /* UB: u8 normalized [0,1] */
        for (u32 k = 0; k < n; k++) out[k] = p[k] / 255.0f;
        break;
    case 1: /* S1: s16 normalized [-1,1] */
        for (u32 k = 0; k < n; k++) {
            s16 s = (s16)((p[k*2] << 8) | p[k*2+1]);
            out[k] = (float)s / 32767.0f;
        }
        break;
    case 5: /* S32K: s16 integer */
        for (u32 k = 0; k < n; k++)
            out[k] = (float)(s16)((p[k*2] << 8) | p[k*2+1]);
        break;
    case 7: /* UB256: u8 unnormalized */
        for (u32 k = 0; k < n; k++) out[k] = (float)p[k];
        break;
    case 6: { /* CMP: one BE u32 = signed 11:11:10 (x low bits), normalized; w = 1.
               * Was read as a float, which made packed normals/tangents garbage. */
        u32 v = ((u32)p[0] << 24) | ((u32)p[1] << 16) | ((u32)p[2] << 8) | p[3];
        s32 x = (s32)(v << 21) >> 21, y = (s32)(v << 10) >> 21, z = (s32)v >> 22;
        out[0] = (float)x / 1023.0f; out[1] = (float)y / 1023.0f;
        out[2] = (float)z / 511.0f;  out[3] = 1.0f;
        break; }
    default:
        { static int t = -1; if (t < 0) t = getenv("VTX_TYPEDBG") ? 1 : 0;
          if (t) { static u32 seen = 0;
              if (!(seen & (1u << (a->type & 31)))) { seen |= 1u << (a->type & 31);
                  fprintf(stderr, "[VTXTYPE] UNHANDLED type=%u attr=%d size=%u stride=%u\n",
                          a->type, idx, a->size, a->stride); } } }
        for (u32 k = 0; k < n; k++) out[k] = rsx_rd_bef(p + k * 4);
        break;
    }
}

static inline u32 rd_be32(const u8* p)
{
    u32 w; memcpy(&w, p, 4);
    return ((w >> 24) & 0xFFu) | ((w >> 8) & 0xFF00u) | ((w << 8) & 0xFF0000u) | ((w << 24) & 0xFF000000u);
}

int rsx_fetch_attrib_range(const rsx_state* st, int idx, u32 vi0, u32 n,
                           float* dst, u32 dst_stride)
{
    static int off = -1; if (off < 0) off = getenv("VTX_NORANGE") ? 1 : 0;   /* =1: per-vertex path (old) */
    if (off || !n) return 0;
    const rsx_vertex_attrib* a = &st->vertex_attribs[idx];
    const float* def = st->vertex_data4f[idx];
    if (!a->enabled || a->stride == 0 || !vm_base) {
        for (u32 v = 0; v < n; v++, dst += dst_stride) {
            dst[0] = def[0]; dst[1] = def[1]; dst[2] = def[2]; dst[3] = def[3];
        }
        return 1;
    }
    if (a->frequency > 1) return 0;
    const u32 stride = a->stride;
    const u32 o0 = (a->offset & 0x7FFFFFFFu) + vi0 * stride;
    const u32 o1 = o0 + (n - 1) * stride;
    const int local = !(a->offset & 0x80000000u);
    const u32 e0 = cellGcmResolveLocated(local, o0), e1 = cellGcmResolveLocated(local, o1);
    if (e1 - e0 != o1 - o0) return 0;               /* not contiguous on the host */
    const u8* p = vm_base + e0;
    const u32 cnt = a->size ? (a->size > 4 ? 4 : a->size) : 4;
    switch (a->type) {
    case 2:   /* float32 */
        for (u32 v = 0; v < n; v++, p += stride, dst += dst_stride) {
            float t[4] = { def[0], def[1], def[2], def[3] };
            for (u32 k = 0; k < cnt; k++) { u32 w = rd_be32(p + k * 4); memcpy(&t[k], &w, 4); }
            dst[0] = t[0]; dst[1] = t[1]; dst[2] = t[2]; dst[3] = t[3];
        }
        return 1;
    case 3:   /* half */
        for (u32 v = 0; v < n; v++, p += stride, dst += dst_stride) {
            float t[4] = { def[0], def[1], def[2], def[3] };
            for (u32 k = 0; k < cnt; k++) t[k] = rsx_rd_half_be(p + k * 2);
            dst[0] = t[0]; dst[1] = t[1]; dst[2] = t[2]; dst[3] = t[3];
        }
        return 1;
    case 4:   /* u8 normalized */
        for (u32 v = 0; v < n; v++, p += stride, dst += dst_stride) {
            float t[4] = { def[0], def[1], def[2], def[3] };
            for (u32 k = 0; k < cnt; k++) t[k] = p[k] / 255.0f;
            dst[0] = t[0]; dst[1] = t[1]; dst[2] = t[2]; dst[3] = t[3];
        }
        return 1;
    case 7:   /* u8 unnormalized */
        for (u32 v = 0; v < n; v++, p += stride, dst += dst_stride) {
            float t[4] = { def[0], def[1], def[2], def[3] };
            for (u32 k = 0; k < cnt; k++) t[k] = (float)p[k];
            dst[0] = t[0]; dst[1] = t[1]; dst[2] = t[2]; dst[3] = t[3];
        }
        return 1;
    default:
        return 0;
    }
}
