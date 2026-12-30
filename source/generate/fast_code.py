"""Matches the generated code to this runtime and speeds it up. generate_game_code.py runs it.

  python fast_code.py <generated code folder>

It only touches what the converter itself writes around the game's code: the ppu_context struct (its layout must be the
one in runtime/ppu/ppu_context.h), the memory access helpers, the float helpers and the function signatures.
Running it twice changes nothing.
"""
import glob, os, re, sys

RECOMP = sys.argv[1] if len(sys.argv) > 1 else sys.exit(__doc__)
HDR = os.path.join(RECOMP, 'ppu_recomp.h')
# not the *_body functions (lifted originals that port code wraps): port code declares them itself, and under the
# Microsoft ABI __restrict on a parameter is part of the mangled name of a function first declared that way.
PLAIN = re.compile(r'^(void func_[0-9A-F]{8}\(ppu_context\* )(ctx\) \{)', re.M)
QUAL = re.compile(r'^(void func_[0-9A-F]{8}(?:_body)?\(ppu_context\* )PPU_CTXQ (ctx\) \{)', re.M)
BODYQ = re.compile(r'^(void func_[0-9A-F]{8}_body\(ppu_context\* )PPU_CTXQ (ctx\) \{)', re.M)   # must stay plain

A_MARK = '/* PPU_FASTGEN (fast_code.py) */'
BLOCK_TOP = A_MARK + '''
#include <stddef.h>
#ifdef PPU_FASTGEN
#  define PPU_CTXQ __restrict
#  define PPU_RESV_VOL volatile
#else
#  define PPU_CTXQ
#  define PPU_RESV_VOL
#endif
#ifdef _MSC_VER
#  define PPU_CTX_ALIGN __declspec(align(64))
#else
#  define PPU_CTX_ALIGN __attribute__((aligned(64)))
#endif
'''
STRUCT_HEAD_OLD = 'typedef struct ppu_context {\n'
STRUCT_HEAD_NEW = '''/* fast_code.py: reserve_addr + reserve_gen of the context (runtime/ppu/ppu_context.h). Assigning an address
 * (the lifted lwarx/ldarx) also notes the generation of that address's reservation slot; ppu_stwcx32/ppu_stdcx64
 * let the store through only while that generation is current (ppu_loader.cpp, "reservation generations"). */
#ifdef __cplusplus
extern "C" { extern volatile uint32_t ppu_resv_gen_tab[]; }
struct ppu_resv_addr {
    PPU_RESV_VOL uint64_t v;      /* reserve_addr */
    PPU_RESV_VOL uint64_t gen;    /* reserve_gen  */
    inline void operator=(uint64_t ea) {
        if (ea) gen = ppu_resv_gen_tab[(((uint32_t)ea >> 4) & 4095u) * 2];
        v = ea;
    }
    inline operator uint64_t() const { return v; }
};
#endif
typedef struct PPU_CTX_ALIGN ppu_context {
'''
STRUCT_TAIL_OLD = '''    uint32_t vscr;      /* Vector status/control reg   */
    uint64_t cia;       /* Current instruction address */
    uint64_t thread_id;     /* PPU thread ID              */
    uint64_t reserve_addr;  /* lwarx/stwcx. reservation address */
    uint64_t reserve_value; /* lwarx/stwcx. reservation value   */
    int      reserve_valid; /* lwarx/stwcx. reservation flag    */
    uint32_t vrsave;        /* VRSAVE (SPR 256): plain state      */
} ppu_context;
'''
STRUCT_TAIL_NEW = '''    uint32_t vscr;      /* Vector status/control reg  */
    uint32_t vrsave;    /* VRSAVE (SPR 256): plain state (in the padding after vscr) */
    uint64_t cia;       /* Current instruction address */
    uint64_t thread_id;     /* PPU thread ID              */
    uint64_t _resv_line_pad;    /* the reservation words start a cache line (offset 1088) */
#ifdef __cplusplus
    ppu_resv_addr reserve_addr; /* lwarx/stwcx. reservation address + slot generation */
#else
    uint64_t reserve_addr;  /* lwarx/stwcx. reservation address */
    uint64_t reserve_gen;   /* generation of its reservation slot */
#endif
    uint64_t reserve_value; /* lwarx/stwcx. reservation value   */
    int      reserve_valid; /* lwarx/stwcx. reservation flag    */
    uint32_t _resv_pad32;
    uint64_t _resv_pad[4];
} ppu_context;
#ifdef __cplusplus
static_assert(offsetof(ppu_context, reserve_addr) == 1088 && sizeof(ppu_context) == 1152, "ppu_context layout");
#endif
'''
BLOCK_VMB = '''#ifdef PPU_FASTGEN   /* fast_code.py: a const view of vm_base (same object, see the top of this file) */
#pragma comment(linker, "/alternatename:vm_base_k=vm_base")
extern uint8_t* const vm_base_k;
#define PPU_VMB vm_base_k
#else
#define PPU_VMB vm_base
#endif
'''
BLOCK_LD = '''#ifdef PPU_FASTGEN   /* fast_code.py: const views, set before the first guest instruction */
#pragma comment(linker, "/alternatename:vm_inline_ok_k=vm_inline_ok")
#pragma comment(linker, "/alternatename:ppu_vm_size_k=ppu_vm_size")
#pragma comment(linker, "/alternatename:ppu_hle_inject_base_k=ppu_hle_inject_base")
extern const int      vm_inline_ok_k;
extern const uint32_t ppu_vm_size_k;
extern const uint32_t ppu_hle_inject_base_k;
#define PPU_INL_OK  vm_inline_ok_k
#define PPU_VM_SIZE ppu_vm_size_k
#define PPU_INJECT  ppu_hle_inject_base_k
#else
#define PPU_INL_OK  vm_inline_ok
#define PPU_VM_SIZE ppu_vm_size
#define PPU_INJECT  ppu_hle_inject_base
#endif
'''
BLOCK_ST = '''#ifdef PPU_FASTGEN   /* fast_code.py: const views */
#pragma comment(linker, "/alternatename:vm_inline_st_ok_k=vm_inline_st_ok")
#pragma comment(linker, "/alternatename:spu_coh_bitmap_pub_k=spu_coh_bitmap_pub")
extern const int            vm_inline_st_ok_k;
extern unsigned char* const spu_coh_bitmap_pub_k;
#define PPU_ST_OK  vm_inline_st_ok_k
#define PPU_COH_BM spu_coh_bitmap_pub_k
#else
#define PPU_ST_OK  vm_inline_st_ok
#define PPU_COH_BM spu_coh_bitmap_pub
#endif
'''


# ---- FP helpers in every lifted file's prelude: one NaN test on the result instead of one per operand.
# a op b (and fma) is a NaN whenever an operand is, so the result test alone decides whether the slow,
# operand-ordered NaN selection is needed; the values returned are the same in every case.
FP_BIN_OLD = """static inline double ppu_fp_bin(double a, double b, double r)
{
    if (a != a) return ppu_fp_quiet(a);
    if (b != b) return ppu_fp_quiet(b);
    if (r != r) return ppu_fp_default_qnan();
    return r;
}
"""
FP_BIN_NEW = """static inline double ppu_fp_bin(double a, double b, double r)
{
#ifdef PPU_FASTGEN   /* fast_code.py: r = a op b is a NaN whenever a or b is, so test the result first */
    if (__builtin_expect(r == r, 1)) return r;
#endif
    if (a != a) return ppu_fp_quiet(a);
    if (b != b) return ppu_fp_quiet(b);
    if (r != r) return ppu_fp_default_qnan();
    return r;
}
"""
FP_FMA_OLD = """{
    if (a != a) return ppu_fp_quiet(a);
    if (b != b) return ppu_fp_quiet(b);
    if (c != c) return ppu_fp_quiet(c);
    double r = fma(a, c, neg_b ? -b : b);
    if (r != r) return ppu_fp_default_qnan();
    return neg_res ? -r : r;
}
"""
FP_FMA_NEW = """{
#ifdef PPU_FASTGEN   /* fast_code.py: the fused result is a NaN whenever an operand is: test it first */
    { const double r0 = fma(a, c, neg_b ? -b : b);
      if (__builtin_expect(r0 == r0, 1)) return neg_res ? -r0 : r0; }
#endif
    if (a != a) return ppu_fp_quiet(a);
    if (b != b) return ppu_fp_quiet(b);
    if (c != c) return ppu_fp_quiet(c);
    double r = fma(a, c, neg_b ? -b : b);
    if (r != r) return ppu_fp_default_qnan();
    return neg_res ? -r : r;
}
"""
FP_PAIRS = ((FP_BIN_OLD, FP_BIN_NEW), (FP_FMA_OLD, FP_FMA_NEW))


def fp_apply(s):
    nl = '\r\n' if '\r\n' in s else '\n'
    n = 0
    for old, new in FP_PAIRS:
        o, w = old.replace('\n', nl), new.replace('\n', nl)
        if w in s: continue
        if s.count(o) == 1: s = s.replace(o, w); n += 1
    return s, n


def fp_revert(s):
    nl = '\r\n' if '\r\n' in s else '\n'
    n = 0
    for old, new in FP_PAIRS:
        o, w = old.replace('\n', nl), new.replace('\n', nl)
        if w in s: s = s.replace(w, o); n += 1
    return s, n


def fp_count(s):
    nl = '\r\n' if '\r\n' in s else '\n'
    return sum(1 for old, new in FP_PAIRS if new.replace('\n', nl) in s)


def rd(p):
    with open(p, 'rb') as f: b = f.read()
    return b.decode('utf-8', 'surrogateescape')


def wr(p, s):
    with open(p, 'wb') as f: f.write(s.encode('utf-8', 'surrogateescape'))


def rep1(s, old, new):
    assert s.count(old) == 1, (s.count(old), old[:60])
    return s.replace(old, new)


def hdr_apply(raw):
    if A_MARK in raw: return raw, False
    crlf = '\r\n' in raw
    s = raw.replace('\r\n', '\n')

    def after(s, anchor, block):
        assert s.count(anchor) == 1, (s.count(anchor), anchor)
        i = s.index(anchor) + len(anchor)
        j = s.index('\n', i) + 1
        return s[:j] + block + s[j:]

    s = after(s, '#include <stdint.h>', BLOCK_TOP)
    s = rep1(s, STRUCT_HEAD_OLD, STRUCT_HEAD_NEW)
    s = rep1(s, STRUCT_TAIL_OLD, STRUCT_TAIL_NEW)
    # the helpers (everything between the vm_base declaration and the end of the inline stores) use the views
    a = s.index('extern uint8_t* vm_base;')
    b = s.index('#define vm_write64(a, v) vm_write64_inl(a, v)')
    mid = s[a:b]
    mid = mid.replace('extern uint8_t* vm_base;', '@@VMBDECL@@')
    mid = re.sub(r'\bvm_base\b', 'PPU_VMB', mid)
    mid = mid.replace('@@VMBDECL@@', 'extern uint8_t* vm_base;')
    mid = mid.replace('__builtin_expect(vm_inline_ok, 1)', '__builtin_expect(PPU_INL_OK, 1)')
    mid = mid.replace('ea != ppu_hle_inject_base + 0x2008u', 'ea != PPU_INJECT + 0x2008u')
    mid = mid.replace('(ppu_vm_size == 0 || (uint64_t)ea + n <= ppu_vm_size)', '(PPU_VM_SIZE == 0 || (uint64_t)ea + n <= PPU_VM_SIZE)')
    mid = mid.replace('!__builtin_expect(vm_inline_st_ok, 1)', '!__builtin_expect(PPU_ST_OK, 1)')
    mid = mid.replace('(spu_coh_bitmap_pub[line >> 3] >> (line & 7)) & 1u', '(PPU_COH_BM[line >> 3] >> (line & 7)) & 1u')
    for must in ('PPU_INL_OK', 'PPU_INJECT', 'PPU_VM_SIZE', 'PPU_ST_OK', 'PPU_COH_BM'):
        assert must in mid, must
    s = s[:a] + mid + s[b:]
    s = after(s, 'extern uint8_t* vm_base;', BLOCK_VMB)
    s = after(s, 'extern uint32_t ppu_hle_inject_base;', BLOCK_LD)
    s = after(s, 'extern unsigned char* spu_coh_bitmap_pub;', BLOCK_ST)
    if crlf: s = s.replace('\n', '\r\n')
    return s, True


def main():
    apply, revert = True, False
    h = rd(HDR)
    if revert:
        bak = HDR + '.pre_fastgen'
        if A_MARK in h and os.path.exists(bak): wr(HDR, rd(bak)); print('header restored from', bak)
    elif apply:
        h2, ch = hdr_apply(h)
        if ch:
            if not os.path.exists(HDR + '.pre_fastgen'): wr(HDR + '.pre_fastgen', h)
            wr(HDR, h2)
        print('header:', 'patched' if ch else 'already patched')
    else:
        print('header:', 'patched' if A_MARK in h else 'NOT patched')
    tot_q = tot_p = tot_fp = 0
    for p in sorted(glob.glob(os.path.join(RECOMP, 'ppu_recomp_*.cpp'))):
        s = rd(p)
        nq, npl = len(QUAL.findall(s)), len(PLAIN.findall(s))
        ch = False
        if apply and npl:
            s = PLAIN.sub(r'\1PPU_CTXQ \2', s); ch = True; nq += npl; npl = 0
        if apply and BODYQ.search(s):
            s, k = BODYQ.subn(r'\1\2', s); ch = True; nq -= k
        if revert and nq:
            s = QUAL.sub(r'\1\2', s); ch = True; npl += nq; nq = 0
        if apply or revert:
            s, k = (fp_apply if apply else fp_revert)(s); ch = ch or k > 0
        tot_fp += fp_count(s)
        if ch: wr(p, s)
        tot_q += nq; tot_p += npl
    print('lifted function definitions: %d with PPU_CTXQ, %d plain' % (tot_q, tot_p))
    print('FP helper edits present: %d (2 per lifted file)' % tot_fp)
    return 0 if (tot_p == 0 or revert) else 1


if __name__ == '__main__':
    sys.exit(main())
