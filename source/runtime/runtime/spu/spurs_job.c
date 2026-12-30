/* spurs_job.c — stage and enter a SPURS jobchain job the way Sony's jm2 does.
 *
 * A job binary is not an SPU ELF and not a policy module: it is a raw image
 * built by the SDK's job_elf-to-bin, linked against Sony's job_start_w_crt.o.
 * That CRT is what every job entry actually runs first — it saves r3/r4, runs
 * the ctors, and calls
 *
 *     void cellSpursJobMain2(CellSpursJobContext2 *jobContext,   // r3
 *                            CellSpursJob256      *job);         // r4
 *
 * (target/spu/include/cell/spurs/job_chain.h). Both are LOCAL STORE pointers,
 * so the manager must have laid the whole working set out in LS before entry.
 * Entering a job without that context is what left LBP's job parked with zero
 * DMA traffic: it reads its ioBuffer pointer out of a zeroed context and stalls.
 *
 * The layout is pinned by _cellSpursCheckJob() in
 * target/common/include/cell/spurs/job_descriptor.h, which sums the exact LS a
 * job consumes. For a jobchain it runs with align = 1024, isScratchStackUnified
 * = 1, maxUsableMemorySize = CELL_SPURS_MAX_SIZE_JOB_MEMORY (234 KB):
 *
 *     align1024(sizeBinary<<4)                                   binary + bss
 *   + align1024(sizeInOrInOut)                                   ioBuffer
 *   + align1024(sizeOut)                                         oBuffer
 *   + align1024((sizeScratch<<4) + (sizeStack ? sizeStack<<4 : 8192))
 *                                                                scratch + stack
 *   + per cache entry: align1024(size)                           cacheBuffer[0..3]
 *
 * We reproduce that arithmetic rather than invent a layout, so a job that
 * range-checks its own buffers sees what it would on hardware.
 *
 * Load address: the job binary is position-independent (job_start_w_crt derives
 * its load delta with a brsl-to-next / subtract-link-time-address idiom), so jm2
 * may place it anywhere. We place it at LS 0 — the lifted C is keyed to
 * link-time addresses, which makes the delta zero and the lifted branch targets
 * exact.
 */

#include "spu_coherency.h"
#include "spu_workload.h"
#include "spu_context.h"
#include "ps3emu/ps3_ftrace.h"   /* PS3_FTRACE: lifted job runs as SPU busy spans */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifdef _WIN32
#include <windows.h>   /* effect-job SPU slots: Interlocked, YieldProcessor, Sleep */
#endif

extern uint8_t* vm_base;
extern int spu_run_with_halt(void (*)(spu_context*), spu_context*);

/* ---- guest reads (big-endian) ------------------------------------------ */
static uint32_t g32(uint32_t ea)
{
    const uint8_t* p = vm_base + ea;
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8)  | (uint32_t)p[3];
}
static uint16_t g16(uint32_t ea)
{
    const uint8_t* p = vm_base + ea;
    return (uint16_t)(((uint32_t)p[0] << 8) | (uint32_t)p[1]);
}
static uint64_t g64(uint32_t ea)
{
    return ((uint64_t)g32(ea) << 32) | (uint64_t)g32(ea + 4);
}

/* ---- local-store writes (big-endian) ----------------------------------- */
static void ls32(uint8_t* ls, uint32_t o, uint32_t v)
{
    ls[o] = (uint8_t)(v >> 24); ls[o+1] = (uint8_t)(v >> 16);
    ls[o+2] = (uint8_t)(v >> 8); ls[o+3] = (uint8_t)v;
}
static void ls16(uint8_t* ls, uint32_t o, uint16_t v)
{
    ls[o] = (uint8_t)(v >> 8); ls[o+1] = (uint8_t)v;
}

/* CellSpursJobHeader, 48 B — job_descriptor.h */
enum {
    JH_EA_BINARY           = 0x00,   /* be u64; low bit = CACHE_INHIBIT flag */
    JH_SIZE_BINARY         = 0x08,   /* be u16; bytes >> 4                   */
    JH_SIZE_DMA_LIST       = 0x0A,   /* be u16; input list size in BYTES     */
    JH_EA_HIGH_INPUT       = 0x0C,
    JH_USE_INOUT_BUFFER    = 0x10,
    JH_SIZE_IN_OR_INOUT    = 0x14,
    JH_SIZE_OUT            = 0x18,
    JH_SIZE_STACK          = 0x1C,   /* be u16; quadwords */
    JH_SIZE_SCRATCH        = 0x1E,   /* be u16; quadwords */
    JH_EA_HIGH_CACHE       = 0x20,
    JH_SIZE_CACHE_DMA_LIST = 0x24,   /* be u32; bytes */
    JH_JOB_TYPE            = 0x2C,
    JH_SIZE                = 0x30,
};

/* CellSpursJobContext2, 48 B — job_context_types.h. SPU pointers are 32-bit LS
 * offsets and the struct lives in local store, so every field is big-endian. */
enum {
    JC_IO_BUFFER          = 0x00,
    JC_CACHE_BUFFER       = 0x04,   /* void *cacheBuffer[4] */
    JC_SIZE_JOB_DESC      = 0x14,   /* sizeJobDescriptor:4 + pad:28 */
    JC_NUM_IO_BUFFER      = 0x18,
    JC_NUM_CACHE_BUFFER   = 0x1A,
    JC_O_BUFFER           = 0x1C,
    JC_S_BUFFER           = 0x20,
    JC_DMA_TAG            = 0x24,
    JC_EA_JOB_DESCRIPTOR  = 0x28,   /* be u64 */
    JC_SIZE               = 0x30,
};

#define ALIGN1024(x)  (((x) + 1023u) & ~1023u)
#define ALIGN16(x)    (((x) + 15u) & ~15u)
#define JOB_DMA_TAG   20u          /* "one of: {20,21}" — job_context_types.h */
#define JOB_STACK_DEFAULT 8192u    /* _cellSpursCheckJob's sizeStack==0 default */

/* Local store of the most recent job, kept alive past the run.
 *
 * A title can poll the SPU that runs a job chain with sys_spu_thread_read_LS,
 * identifying it by the CHAIN HANDLE rather than an lv2 thread id -- Tokyo
 * Jungle reads its bus counts that way, 45k polls of offset 0 in a 45 s run.
 * The job context is a stack local, so by the time the PPU looks there is
 * nothing to read and every poll fails. Retain the store and let the syscall
 * resolve a chain handle to it. */
static uint8_t  s_job_ls[SPU_LS_SIZE];
static int      s_job_ls_valid;
uint32_t        g_spurs_job_ls_handle;   /* set by the chain walker */

static volatile int s_job_ls_wanted;   /* set once a title reads a job's store (Tokyo Jungle) */
const uint8_t* spurs_job_ls_for_handle(uint32_t handle)
{
    s_job_ls_wanted = 1;
    if (!s_job_ls_valid || !handle || handle != g_spurs_job_ls_handle) return 0;
    return s_job_ls;
}

/* Last outbound mailbox posted by a finished job (see below). */
/* THREAD-LOCAL. A job's answer is read back by the completion event that
 * follows it, and jc_execute signals immediately after each job -- but the walk
 * runs on whichever guest thread drives the chain, and more than one can be in
 * flight. As plain globals these were clobbered between a job finishing and its
 * own completion being pushed, so a query could be answered with an unrelated
 * job's mailbox. Per-thread keeps each job paired with its own answer. */
/* __declspec(thread) for MSVC only: MinGW GCC ignores it, which would make
 * these process-wide. spurs_job.c and cellSpurs.c must agree. */
#if defined(_MSC_VER)
#  define SPURS_JOB_TLS __declspec(thread)
#else
#  define SPURS_JOB_TLS __thread
#endif
SPURS_JOB_TLS uint32_t g_spurs_job_mbox, g_spurs_job_mbox_intr;
/* The command this job ran, read from its own command block. Only a query
 * expects an answer back through the completion event. */
SPURS_JOB_TLS uint32_t g_spurs_job_cmd;
SPURS_JOB_TLS int g_spurs_job_mbox_valid;

/* Stall report helper: where a running job is (called from another thread). */
void spu_job_ctx_report(spu_context* c)
{
    fprintf(stderr, "[cellSpurs]   running job: img=%d pc=0x%05X steps=%llu r0=%08X r1=%08X r3=%08X depth=%d\n",
            c->image_id, (unsigned)(c->pc & 0x3FFFFu), (unsigned long long)c->steps,
            c->gpr[0]._u32[0], c->gpr[1]._u32[0], c->gpr[3]._u32[0], c->host_depth);
}

/* JOB_INTERP entry: interpret the job from its crt at LS 0. */
static void job_interp_entry(spu_context* ctx)
{
    extern uint32_t spu_interp_run(spu_context*, uint32_t);
    spu_interp_run(ctx, 0);
}

/* FWATCH (test, 2026-11-12): the hooks that call these were taken out of spu_helpers.h / spu_dma.h / spu_context.h
 * again (hot paths); the instrumented headers are kept as scratch\*.with_fwatch. Was: see spu_helpers.h. Logs the first 80 float multiplies (lifted code, AVX2 path) whose
 * result lies around 1e17..1e19 while the inputs do not, with the host return address (lifted function). */
int g_spu_fwatch = 0;
#if defined(__clang__) || defined(__GNUC__)
__attribute__((noinline))
#endif
void spu_fwatch_log(int kind, u128 a, u128 b, u128 c, u128 r)
{
    static volatile long n;
    for (int i = 0; i < 4; i++) {
        const uint32_t e = (r._u32[i] >> 23) & 0xFF, ea = (a._u32[i] >> 23) & 0xFF, eb = (b._u32[i] >> 23) & 0xFF, ec = (c._u32[i] >> 23) & 0xFF;
        if (e < 127 + 55 || e > 127 + 64) continue;
        if (ea >= 127 + 55 || eb >= 127 + 55 || (kind && ec >= 127 + 55)) continue;   /* only where it is created */
        if (n >= 80) return;
        n++;
        float fa, fb, fc, fr; memcpy(&fa, &a._u32[i], 4); memcpy(&fb, &b._u32[i], 4); memcpy(&fc, &c._u32[i], 4); memcpy(&fr, &r._u32[i], 4);
        fprintf(stderr, "[fwatch] kind %d lane %d: a=%08X (%g) b=%08X (%g) c=%08X (%g) -> %08X (%g) host ret %p%c",
                kind, i, a._u32[i], (double)fa, b._u32[i], (double)fb, c._u32[i], (double)fc, r._u32[i], (double)fr,
                __builtin_return_address(0), 10);
    }
}

/* FWATCH: any float op (10 fa, 11 fs, 12 fm, 13 fma/fms/fnms [a, c shown], 14 csflt, 15 cuflt [b = scale]) whose
 * result has a lane around 1e17..1e19, while battle_job_a runs on this thread. First 60. */
static SPURS_JOB_TLS int t_fw_job;
#if defined(__clang__) || defined(__GNUC__)
__attribute__((noinline))
#endif
void spu_fwatch_any(int kind, u128 a, u128 b, u128 r)
{
    static volatile long n;
    if (!t_fw_job || n >= 60) return;
    for (int i = 0; i < 4; i++) {
        const uint32_t e = (r._u32[i] >> 23) & 0xFF;
        if (e < 182 || e > 191) continue;
        n++;
        fprintf(stderr, "[fwatch] op %d lane %d: a=%08X b=%08X -> %08X | a %08X %08X %08X %08X b %08X %08X %08X %08X host ret %p base %p%c",
                kind, i, a._u32[i], b._u32[i], r._u32[i], a._u32[0], a._u32[1], a._u32[2], a._u32[3],
                b._u32[0], b._u32[1], b._u32[2], b._u32[3], __builtin_return_address(0), (void*)GetModuleHandleA(NULL), 10);
        return;
    }
}

/* FWATCH: where in local store battle_job_a reads the 0xDEADBEEF fill word from, and which staged input entry
 * (guest address) that byte came from. Each LS line once, first 16. */
static SPURS_JOB_TLS uint32_t t_in_ls[40], t_in_ea[40], t_in_sz[40], t_in_n, t_in_job;
void spu_fwatch_lsread(const spu_context* ctx, uint32_t lsa)
{
    static volatile long n; static uint32_t seen[16];
    lsa &= SPU_LS_MASK & ~0xFu;
    const uint8_t* p = &ctx->ls[lsa];
    int hit = -1;
    for (int w = 0; w < 4; w++) if (p[w*4] == 0xDE && p[w*4+1] == 0xAD && p[w*4+2] == 0xBE && p[w*4+3] == 0xEF) { hit = w; break; }
    if (hit < 0 || n >= 16) return;
    for (long k = 0; k < n; k++) if (seen[k] == lsa) return;
    seen[n++] = lsa;
    fprintf(stderr, "[ls-fill] job=0x%08X read LS 0x%05X word %d = DEADBEEF;", t_in_job, lsa, hit);
    int found = 0;
    for (uint32_t k = 0; k < t_in_n; k++)
        if (lsa >= t_in_ls[k] && lsa < t_in_ls[k] + ((t_in_sz[k] + 15u) & ~15u)) { found = 1;
            fprintf(stderr, " staged input entry %u: ea=0x%08X sz=%u, offset 0x%X (ea 0x%08X);", k, t_in_ea[k], t_in_sz[k],
                    lsa - t_in_ls[k] + hit * 4, t_in_ea[k] + lsa - t_in_ls[k] + hit * 4); }
    if (!found) fprintf(stderr, " not in a staged input (%u entries);", t_in_n);
    fprintf(stderr, " LS before:");
    for (int b = -0x50; b < 16; b += 4) { const uint8_t* q = &ctx->ls[(lsa + b) & SPU_LS_MASK]; fprintf(stderr, " %02X%02X%02X%02X", q[0], q[1], q[2], q[3]); }
    fprintf(stderr, "%c", 10);
}

/* FWATCH: frsqest (kind 0) / frest (kind 1) of a zero or tiny number in the PREFERRED lane -- the estimate is
 * then enormous (no Inf on the SPU) and whatever is multiplied by it explodes. First 120, with the host
 * return address (the lifted function; resolve with BoZRecomp.map). */
#if defined(__clang__) || defined(__GNUC__)
__attribute__((noinline))
#endif
void spu_fwatch_est(int kind, u128 a, u128 r)
{
    static volatile long n;
    const uint32_t e = (a._u32[0] >> 23) & 0xFF;
    if (e > 127 - 60 || n >= 120) return;
    n++;
    float fa; memcpy(&fa, &a._u32[0], 4);
    fprintf(stderr, "[fwatch] %s of %08X %08X %08X %08X (%g) -> %08X host ret %p base %p%c", kind ? "frest" : "frsqest",
            a._u32[0], a._u32[1], a._u32[2], a._u32[3], (double)fa, r._u32[0], __builtin_return_address(0), (void*)GetModuleHandleA(NULL), 10);
}

/* The SPU number an effect job is given (see the spuNum note below), -1 = none. */
static SPURS_JOB_TLS int t_job_spu = -1;
static int spu_run_spurs_job_inner(spu_lifted_entry_fn entry, int image_id,
                                   uint32_t job_ea, uint32_t job_desc_size);

/* Effect jobs and the SPUs they run on (2026-11-11, red beams on Namek in ruins).
 * BoZ's effect jobs write their particles into one PPU output buffer PER SPU and
 * the game gives them two (2 SPUs). Every job chain is walked on its own host
 * thread here, so two effect jobs can be in flight at once; with both told "SPU 0"
 * they filled the same buffer together and the particle vertices got mixed up ->
 * long stretched red beams / triangles over half the screen for single game frames
 * (lava vents of the ruined Namek stage). Now each running effect job holds one of
 * two SPU slots, like the console: a job takes a free slot (0 or 1) and gives it
 * back when it returns; with both taken it waits. JOB_SPUNUM=<n> = the old fixed
 * number for every job (JOB_SPUNUM=0 = the first fix, shared buffer). */
static volatile long s_job_spu_busy;   /* bit n = slot n taken */
static int job_spu_count(void)
{
    static int n = -1;
    if (n < 0) { const char* e = getenv("JOB_SPU_SLOTS"); n = e ? atoi(e) : 2; if (n < 1) n = 1; if (n > 6) n = 6; }
    return n;
}
int spu_run_spurs_job(spu_lifted_entry_fn entry, int image_id,
                      uint32_t job_ea, uint32_t job_desc_size)
{
    extern int spurs_job_is_effect(int image_id);
    static int fixed_num = -1; if (fixed_num < 0) fixed_num = getenv("JOB_SPUNUM") ? 1 : 0;
    /* OPT-IN since 2026-11-13 (JOB_SPU_SLOTS=<n>): it did not fix the red beams (the memory-check room did) and
     * the user found the game slower; without it every effect job is "SPU 0" again, as after the 11-11 fix. */
    static int slots_on = -1; if (slots_on < 0) slots_on = getenv("JOB_SPU_SLOTS") ? 1 : 0;
    if (fixed_num || !slots_on || !spurs_job_is_effect(image_id))
        return spu_run_spurs_job_inner(entry, image_id, job_ea, job_desc_size);
    /* JOB_DELAY_US=<n> (test): wait before each effect job of image JOB_DELAY_IMG (default battle_job_a) --
     * does the sparks fault depend on WHEN the job runs? */
    { static int du = -1, di = 0; if (du < 0) { const char* e = getenv("JOB_DELAY_US"); du = e ? atoi(e) : 0;
                                                const char* m = getenv("JOB_DELAY_IMG"); di = m ? atoi(m) : 534126943; }
      if (du > 0 && image_id == di) { LARGE_INTEGER f, t0, t; QueryPerformanceFrequency(&f); QueryPerformanceCounter(&t0);
          do { if (du >= 2000) Sleep(1); else YieldProcessor(); QueryPerformanceCounter(&t); }
          while ((t.QuadPart - t0.QuadPart) * 1000000 / f.QuadPart < du); } }
    const int ns = job_spu_count();
    int slot = -1;
    for (unsigned spin = 0; slot < 0; spin++) {
        for (int k = 0; k < ns && slot < 0; k++) {
            long cur = s_job_spu_busy;
            if (!(cur & (1L << k)) &&
                _InterlockedCompareExchange(&s_job_spu_busy, cur | (1L << k), cur) == cur) slot = k;
        }
        if (slot < 0) { if (spin < 64) YieldProcessor(); else Sleep(0); }
    }
    const int saved = t_job_spu;
    t_job_spu = slot;
    const int rc = spu_run_spurs_job_inner(entry, image_id, job_ea, job_desc_size);
    t_job_spu = saved;
    _InterlockedAnd(&s_job_spu_busy, ~(1L << slot));
    return rc;
}

/* The images whose spuNum word is written (JOB_SPUNUM_IMG, default BoZ's effect jobs). */
int spurs_job_is_effect(int image_id)
{
    static int init; static const char* only = NULL;
    if (!init) { only = getenv("JOB_SPUNUM_IMG");
                 if (!only) only = "534126943,496685520,342525145,401668569";
                 if (!strcmp(only, "all")) only = NULL; init = 1; }
    if (!only) return 1;
    char b[16]; snprintf(b, sizeof b, "%d", image_id);
    for (const char* q = strstr(only, b); q; q = strstr(q + 1, b))
        if ((q == only || q[-1] == ',') && (q[strlen(b)] == 0 || q[strlen(b)] == ',')) return 1;
    return 0;
}

/* Pool of job contexts (JOB_CTX_POOL, see spu_run_spurs_job_inner). Jobs run on several host threads at
 * once (one per chain run + CRI's queues), so a short lock; contexts are 64-byte aligned heap blocks. */
static spu_context* s_ctx_pool[16];
static int          s_ctx_pool_n;
static volatile long s_ctx_pool_lock;
static int ctx_pool_on(void)
{
    static int v = -1;
    if (v < 0) { const char* e = getenv("JOB_CTX_POOL"); v = (e && e[0] == '1'); }   /* opt-in: no measurable gain (RESUME 32) */
    return v;
}
static void ctx_pool_lock(void)   { while (_InterlockedExchange(&s_ctx_pool_lock, 1)) YieldProcessor(); }
static void ctx_pool_unlock(void) { _InterlockedExchange(&s_ctx_pool_lock, 0); }
static spu_context* ctx_get(void)
{
    spu_context* c = NULL;
    ctx_pool_lock();
    if (s_ctx_pool_n) c = s_ctx_pool[--s_ctx_pool_n];
    ctx_pool_unlock();
    return c ? c : (spu_context*)_aligned_malloc(sizeof(spu_context), 64);
}
static void ctx_put(spu_context* c)
{
    ctx_pool_lock();
    if (s_ctx_pool_n < 16) { s_ctx_pool[s_ctx_pool_n++] = c; c = NULL; }
    ctx_pool_unlock();
    if (c) _aligned_free(c);
}

static int spu_run_spurs_job_inner(spu_lifted_entry_fn entry, int image_id,
                                   uint32_t job_ea, uint32_t job_desc_size)
{
    static int s_dump = -1, s_ddump = -1;
    if (s_dump < 0) { s_dump = getenv("SPURS_JOB_DUMP") ? 1 : 0; const char* d = getenv("SPURS_JOB_DESCDUMP"); s_ddump = d ? atoi(d) : 0; if (d && !s_ddump) s_ddump = 1; }
    if (!entry || !job_ea) return -1;
    { static int fw = -1; if (fw < 0) { fw = getenv("FWATCH") ? 1 : 0; g_spu_fwatch = fw; } }

    /* ---- descriptor ---------------------------------------------------- */
    uint32_t ea_bin   = (uint32_t)(g64(job_ea + JH_EA_BINARY) & ~1ull);
    uint32_t size_bin = (uint32_t)g16(job_ea + JH_SIZE_BINARY) << 4;
    uint32_t n_dma    = (uint32_t)g16(job_ea + JH_SIZE_DMA_LIST) / 8u;
    uint32_t use_io   = g32(job_ea + JH_USE_INOUT_BUFFER);
    uint32_t size_io  = g32(job_ea + JH_SIZE_IN_OR_INOUT);
    uint32_t size_out = g32(job_ea + JH_SIZE_OUT);
    uint32_t size_stk = (uint32_t)g16(job_ea + JH_SIZE_STACK) << 4;
    uint32_t size_scr = (uint32_t)g16(job_ea + JH_SIZE_SCRATCH) << 4;
    uint32_t n_cache  = g32(job_ea + JH_SIZE_CACHE_DMA_LIST) / 8u;

    if (n_cache > 4) n_cache = 4;                    /* jm2 caps at 4 */
    /* CELL_SPURS_JOB_TYPE_MEMORY_CHECK (jobType bit 1): the job's crt puts a 16-byte 0xDEADBEEF guard after each
     * buffer and checks it when the job ends. Its start-up code (battle_job_a 0x650-0x870) first takes 16 off
     * sizeInOrInOut, sizeOut, sizeScratch (one quadword) and every cache-list entry size in the descriptor it is
     * handed, then writes the guard at buffer + that size: so jm2 hands it sizes that are 16 LARGER than the title
     * asked for, with the room to match. We passed the title's sizes as they were, so every guard landed on the last
     * 16 bytes of real data: the read-only cache inputs lost their tail (BoZ: the emitter parameter block's last
     * words, so the field sparks of "Namek in ruins" spawned with a depth of 0xDEADBEEF = -6e18 -> the red beams
     * and one-frame red floods, 2026-11-12) and each 4096-byte in/out particle chunk went back to the PPU with its
     * last 16 bytes overwritten. JOB_NO_MEMCHK_PAD=1 = old. */
    static int mc_off = -1; if (mc_off < 0) mc_off = getenv("JOB_NO_MEMCHK_PAD") ? 1 : 0;
    const uint32_t mc_pad = ((vm_base[job_ea + JH_JOB_TYPE] & 2) && !mc_off) ? 16u : 0u;
    const int stk_rest = (size_stk == 0);            /* "the rest of LS" */
    if (!size_stk) size_stk = JOB_STACK_DEFAULT;
    if (!size_bin || size_bin > SPU_LS_SIZE) {
        fprintf(stderr, "[spurs-job] job 0x%08X: bad sizeBinary=%u -- not run\n",
                job_ea, size_bin);
        return -1;
    }

    /* JOB_CTX_POOL=1 (opt-in, default = old): the job is built straight into a pooled context's local store
     * (one 256 KB clear in spu_context_init) instead of calloc + memset of a stack context + a 256 KB copy
     * in + a 256 KB copy out per job (~1 MB of memory traffic per effect job). */
    spu_context* cx = ctx_get();
    if (!cx) return -1;
    spu_context_init(cx, 0);
    const int pooled = ctx_pool_on();
    uint8_t* ls = pooled ? cx->ls : (uint8_t*)calloc(1, SPU_LS_SIZE);
    if (!ls) { ctx_put(cx); return -1; }

    /* ---- binary at LS 0 (PIC, so delta 0 keeps the lifted addresses) ---- */
    memcpy(ls, vm_base + ea_bin, size_bin);
    /* SPURS kernel context: the real jm2 kernel sits at LS 0 with the job above
     * it, and a job asks "which SPU am I on" by reading spuNum at LS 0x1C8
     * (kernel context at 0x100, spuNum at +0xC8; cellSpursGetCurrentSpuId).
     * Loading the job at 0 put the job's OWN CODE there instead: BoZ's effect
     * jobs read 0x04000251 / 0x040001D1, picked an output buffer far past the
     * two the PPU gives them, and DMA'd every particle they emitted to EA 0
     * (rejected) -- so no .pef particle was ever drawn, and the same bogus
     * index tripped the DMA asserts that BOZ_SPU_HALT_RET papers over
     * (2026-11-11). Effect jobs CAN run at the same time here (one host thread per
     * chain): spu_run_spurs_job hands each one its own SPU slot.
     * JOB_SPUNUM=<n> picks another number; JOB_SPUNUM=-1 = the old behaviour.
     * Only for the images in JOB_SPUNUM_IMG (default: BoZ's effect jobs
     * battle_job_a / battle_job_b and the two effect draw jobs; "all" = every
     * job): CRI's audio jobs read the same word and have run fine on what was
     * there, and the first all-jobs run died in a CRI thread while loading. */
    { static int sn = -2;
      if (sn == -2) { const char* e = getenv("JOB_SPUNUM"); sn = e ? atoi(e) : 0; }
      const int hit = spurs_job_is_effect(image_id);
      /* the SPU slot spu_run_spurs_job gave this job (two effect jobs never share one) */
      const int num = t_job_spu >= 0 ? t_job_spu : sn;
      if (num >= 0 && hit && size_bin > 0x1CC) ls32(ls, 0x1C8, (uint32_t)num); }

    /* ---- regions, following _cellSpursCheckJob's own arithmetic --------- */
    uint32_t p         = ALIGN1024(size_bin);
    /* Same rule as the scratch pointer: these are REGION BASES and stay valid
     * when the region is empty. NULL invites the job to dereference 0 -- and
     * since the job binary loads at LS 0, reading through a null base returns
     * the job's OWN INSTRUCTION WORDS. That is exactly what Tokyo Jungle's
     * wedged jobs were doing: each spun DMAing to the word at offset 0x64 of
     * its own image, which is why the addresses were misaligned and looked
     * like floats -- they were opcodes. */
    uint32_t io_ls     = p;                p += ALIGN1024(size_io + (size_io ? mc_pad : 0));
    uint32_t out_ls    = p;                p += ALIGN1024(size_out + (size_out ? mc_pad : 0));
    if (use_io && !out_ls) out_ls = io_ls;    /* in-out: output shares ioBuffer */
    uint32_t ss_size   = ALIGN1024(size_scr + size_stk + (size_scr ? mc_pad : 0));
    /* The scratch pointer is the BASE OF THE SCRATCH+STACK BLOCK, and it is
     * valid even when sizeScratch is 0 -- a zero-length buffer still has an
     * address. Handing the job a NULL here meant it dereferenced 0 and read
     * ITS OWN CODE as data: every wedged job in Tokyo Jungle was loading a
     * word from LS 0x64 and using that SPU instruction word as a DMA address,
     * which is why the addresses looked like misaligned floats. */
    uint32_t s_ls      = p;
    uint32_t stack_top = p + ss_size;
    p += ss_size;

    /* ---- cache-hinted read-only inputs ---------------------------------- */
    uint32_t dma_base   = job_ea + JH_SIZE;          /* input list ... */
    uint32_t cache_base = dma_base + n_dma * 8u;     /* ... then cache list */
    uint32_t cache_ls[4] = { 0, 0, 0, 0 };
    for (uint32_t i = 0; i < n_cache; i++) {
        uint64_t e   = g64(cache_base + i * 8u);
        uint32_t sz  = (uint32_t)(e >> 32);
        uint32_t eal = (uint32_t)e;
        if (!sz || !eal) continue;
        if (p + sz + mc_pad > SPU_LS_SIZE) break;
        cache_ls[i] = p;
        memcpy(ls + p, vm_base + eal, sz);
        /* FWATCH (test): the read-only inputs of battle_job_a: address, size, and where the 0xDEADBEEF fill starts */
        if (g_spu_fwatch && image_id == 534126943) { static int nc = 0;
            if (nc < 12) { nc++;
                uint32_t first = 0xFFFFFFFFu, nfill = 0;
                for (uint32_t o = 0; o + 4 <= sz; o += 4) { const uint8_t* q = vm_base + eal + o;
                    if (q[0] == 0xDE && q[1] == 0xAD && q[2] == 0xBE && q[3] == 0xEF) { nfill++; if (first == 0xFFFFFFFFu) first = o; } }
                fprintf(stderr, "[jobcache] job=0x%08X cache %u: ea=0x%08X sz=%u -> LS 0x%05X; fill words %u, first at +0x%X; head:", job_ea, i, eal, sz, p, nfill, first);
                for (uint32_t b = 0; b < sz && b < 0x40; b += 4) { const uint8_t* w = vm_base + eal + b; fprintf(stderr, " %02X%02X%02X%02X", w[0], w[1], w[2], w[3]); }
                if (first != 0xFFFFFFFFu && first >= 0x60) { fprintf(stderr, " ... before the fill:");
                    for (int b = -0x60; b < 0x10; b += 4) { const uint8_t* w = vm_base + eal + first + b; fprintf(stderr, " %02X%02X%02X%02X", w[0], w[1], w[2], w[3]); } }
                fprintf(stderr, "%c", 10); } }
        p += ALIGN1024(sz + mc_pad);
    }

    /* ---- input DMA list -> ioBuffer, each entry 16-byte aligned ---------- */
    uint32_t io_cur = io_ls, io_used = 0;
    for (uint32_t i = 0; i < n_dma; i++) {
        uint64_t e   = g64(dma_base + i * 8u);
        uint32_t sz  = (uint32_t)((e >> 32) & 0x7FFFu);
        uint32_t eal = (uint32_t)e;
        if (!sz || !eal) continue;
        if (!io_ls || io_cur + sz > SPU_LS_SIZE) break;
        if (i == 0) { t_in_n = 0; t_in_job = job_ea; }
        if (t_in_n < 40) { t_in_ls[t_in_n] = io_cur; t_in_ea[t_in_n] = eal; t_in_sz[t_in_n] = sz; t_in_n++; }
        memcpy(ls + io_cur, vm_base + eal, sz);
        /* JOB_DUMPIN=<image id>: each input DMA entry of that image's runs
         * (first 400): EA, size, leading bytes, and how many HCA frame sync
         * words (0xFFFF) sit at the start of it -- is the decoder fed frames? */
        { static int di = -2; static int dn = 0;
          if (di == -2) { const char* e = getenv("JOB_DUMPIN"); di = e ? atoi(e) : -1; }
          if (di >= 0 && image_id == di && dn < 400) { dn++;
              const uint8_t* q = vm_base + eal;
              fprintf(stderr, "[jobin] run job=0x%08X i=%u ea=0x%08X sz=%u :", job_ea, i, eal, sz);
              for (uint32_t b = 0; b < 24 && b < sz; b++) fprintf(stderr, " %02X", q[b]);
              fprintf(stderr, "\n"); } }
        /* FWATCH (test): an input entry of battle_job_a that already holds the 0xDEADBEEF fill word */
        if (g_spu_fwatch && image_id == 534126943) { static int nd = 0;
            for (uint32_t o = 0; o + 4 <= sz && nd < 10; o += 4) {
                const uint8_t* q = vm_base + eal + o;
                if (q[0] == 0xDE && q[1] == 0xAD && q[2] == 0xBE && q[3] == 0xEF) { nd++;
                    fprintf(stderr, "[jobin-fill] job=0x%08X entry %u ea=0x%08X sz=%u: DEADBEEF at +0x%X (ea 0x%08X), 0x50 bytes before:", job_ea, i, eal, sz, o, eal + o);
                    for (int b = -0x4C; b < 8; b += 4) { const uint8_t* w = q + b; if (eal + o + b >= eal) fprintf(stderr, " %02X%02X%02X%02X", w[0], w[1], w[2], w[3]); }
                    fprintf(stderr, "%c", 10); break; } } }
        io_cur  += (sz + 15u) & ~15u;
        io_used += (sz + 15u) & ~15u;
    }

    /* ---- context + descriptor, parked above the job's memory region ------
     * jm2 keeps these in its own bss (outside job memory); we load the job at
     * LS 0, so the top of LS is the equivalent free space. */
    uint32_t desc_ls = SPU_LS_SIZE - 0x400;     /* descriptors are <= 1024 B */
    uint32_t ctx_ls  = desc_ls - 0x40;          /* CellSpursJobContext2, 48 B */
    uint32_t dsz     = job_desc_size ? job_desc_size : 256u;
    if (dsz > 0x400) dsz = 0x400;
    /* sizeStack == 0 means the stack gets the rest of local store: put the
     * stack top just under the context/info block, so the free space between
     * the last region and the stack is the job's heap (see heap_lo below).
     * JOB_STACK_FIXED=1 = old (8 KB stack right above the scratch area). */
    uint32_t heap_lo = s_ls + ALIGN16(size_scr) + (size_scr ? mc_pad : 0);   /* past the scratch guard */
    static int stk_fixed = -1; if (stk_fixed < 0) stk_fixed = getenv("JOB_STACK_FIXED") ? 1 : 0;   /* per-job env reads cached */
    if (stk_rest && !stk_fixed && p < ctx_ls - 0x200) {
        stack_top = (ctx_ls - 0x110u) & ~15u;
        heap_lo = p;
    }
    if (p > ctx_ls)
        fprintf(stderr, "[spurs-job] job 0x%08X: WARNING regions reach 0x%X, "
                        "past the context at 0x%X\n", job_ea, p, ctx_ls);
    memcpy(ls + desc_ls, vm_base + job_ea, dsz);
    if (mc_pad) {   /* the sizes jm2 hands a memory-check job: the title's + 16 (the crt takes them off again) */
        if (size_io)  ls32(ls, desc_ls + JH_SIZE_IN_OR_INOUT, size_io + 16u);
        if (size_out) ls32(ls, desc_ls + JH_SIZE_OUT, size_out + 16u);
        if (size_scr) ls16(ls, desc_ls + JH_SIZE_SCRATCH, (uint16_t)((size_scr >> 4) + 1u));
        for (uint32_t i = 0; i < n_cache; i++) {
            const uint32_t eo = JH_SIZE + n_dma * 8u + i * 8u;
            if (eo + 8u > dsz) break;
            const uint32_t sz = g32(job_ea + eo);
            if (sz && g32(job_ea + eo + 4u)) ls32(ls, desc_ls + eo, sz + 16u);
        }
    }

    ls32(ls, ctx_ls + JC_IO_BUFFER, io_ls);
    for (int i = 0; i < 4; i++)
        ls32(ls, ctx_ls + JC_CACHE_BUFFER + (uint32_t)i * 4u, cache_ls[i]);
    /* sizeJobDescriptor:4 is the first bitfield of a big-endian u32, so it
     * occupies the TOP 4 bits. 0 means 64 bytes, otherwise n*128. */
    /* JOBCRT Ver14 (BoZ's CRI AsrVoice/AtomDecoder) treats the low 28 bits of
     * this word as the LS address of a job-manager info block; when they are 0
     * its startup check (0x660 in the decoder) returns 0x80410A11 and the job
     * stopd's before main -- every CRI decode failed, the game was silent and
     * any script waiting for a voice to end hung. Point it at a zeroed block
     * below the context. JOB_CTX14=0 = old. */
    { static int c14 = -1; if (c14 < 0) { const char* e = getenv("JOB_CTX14"); c14 = (e && *e == '0') ? 0 : 1; }
      uint32_t info = 0;
      int use = c14;
      /* JOB_CTX14_IMG=<id>,<id>...: only these images. Default = BoZ's two CRI
       * jobs (AsrVoice 342430871, AtomDecoder 438739646): its battle jobs read
       * real job-manager data from the block, a zeroed one sends battle_job_b
       * into a DMA-alignment halt (heqi 0x1698) that can stall the effect chain,
       * so they keep the old aborting behaviour. "all" = every job. */
      { static const char* only_env; static int only_init; if (!only_init) { only_env = getenv("JOB_CTX14_IMG"); only_init = 1; }
        const char* only = only_env;
        if (!only) only = "342430871,438739646";
        if (!strcmp(only, "all")) only = NULL;
        if (use && only && *only) {
            int hit = 0; char b[16];
            snprintf(b, sizeof b, "%d", image_id);
            for (const char* q = strstr(only, b); q; q = strstr(q + 1, b))
                if ((q == only || q[-1] == ',') && (q[strlen(b)] == 0 || q[strlen(b)] == ',')) hit = 1;
            if (!hit) use = 0;
        } }
      if (use) { info = ctx_ls - 0x100; memset(ls + info, 0, 0x100);
          /* JOB_CTX14_W<hex off>=<value|n_dma>: experiment -- put a word into
           * the info block (e.g. JOB_CTX14_W1C=n_dma). */
          static const char* wv[16]; static int wv_init;
          if (!wv_init) { for (uint32_t o = 0; o < 0x40; o += 4) { char nm[24]; snprintf(nm, sizeof nm, "JOB_CTX14_W%X", o); wv[o / 4] = getenv(nm); } wv_init = 1; }
          for (uint32_t off = 0; off < 0x40; off += 4) {
              const char* v = wv[off / 4];
              if (v) ls32(ls, info + off, !strcmp(v, "n_dma") ? n_dma : (uint32_t)strtoul(v, 0, 0));
          } }
      ls32(ls, ctx_ls + JC_SIZE_JOB_DESC,
           ((dsz == 64 ? 0u : (dsz / 128u) & 0xFu) << 28) | (info & 0x3FFFFu)); }
    ls16(ls, ctx_ls + JC_NUM_IO_BUFFER,    (uint16_t)n_dma);
    ls16(ls, ctx_ls + JC_NUM_CACHE_BUFFER, (uint16_t)n_cache);
    ls32(ls, ctx_ls + JC_O_BUFFER, out_ls);
    ls32(ls, ctx_ls + JC_S_BUFFER, s_ls);
    ls32(ls, ctx_ls + JC_DMA_TAG,  JOB_DMA_TAG);
    ls32(ls, ctx_ls + JC_EA_JOB_DESCRIPTOR,     0);
    ls32(ls, ctx_ls + JC_EA_JOB_DESCRIPTOR + 4, job_ea);

    { static int _n = 0;
      if (_n++ < 4)
          fprintf(stderr,
              "[spurs-job] job 0x%08X: bin 0x%08X+%u -> LS 0 | io=0x%05X(%u, %u dma, %u used)"
              " out=0x%05X(%u) scratch=0x%05X(%u) stack_top=0x%05X(%u) cache=%u"
              " ctx=0x%05X desc=0x%05X(%u)\n",
              job_ea, ea_bin, size_bin, io_ls, size_io, n_dma, io_used,
              out_ls, size_out, s_ls, size_scr, stack_top, size_stk, n_cache,
              ctx_ls, desc_ls, dsz); }

    /* SPURS_JOB_DESCDUMP=1: hexdump the guest job descriptor. The SPU derives
     * its DMA and atomic EAs from these words, so when a job spins on a
     * lock-line address that is not backed, this is what to read first. */
    { static int _d = 0;
      if (s_ddump && _d++ < 4) {
          fprintf(stderr, "[spurs-job] desc @0x%08X (%u bytes):", job_ea, dsz);
          for (uint32_t o = 0; o < dsz && o < 128; o += 4) {
              if ((o & 31) == 0) fprintf(stderr, "\n    +%02X:", o);
              fprintf(stderr, " %08X", g32(job_ea + o));
          }
          fprintf(stderr, "\n");
          /* SPURS_JOB_DESCDUMP=2: follow plausible guest EAs in the job user
           * data (past JH_SIZE) and dump what they point at. The job reads its
           * parameters from there, so a wild DMA/atomic address usually
           * originates in one of these blocks. */
          if (s_ddump >= 2) {
              for (uint32_t o = JH_SIZE; o < dsz && o < 128; o += 4) {
                  uint32_t v = g32(job_ea + o);
                  if (v < 0x10000u || v >= 0xD0000000u) continue;
                  fprintf(stderr, "[spurs-job]   user+0x%02X -> 0x%08X:", o, v);
                  for (uint32_t q = 0; q < 8; q++)
                      fprintf(stderr, " %08X", g32(v + q * 4));
                  fprintf(stderr, "\n");
              }
          }
      } }

    /* LBP job protocol probe (SPURS_JOB_DUMP): the game's one shared job binary
     * ("JOBCRT Ver13" crt + main @0x1570) reads a be u64 EA out of the
     * descriptor's USER DATA at +0x30, GETs a 128-byte command block from it,
     * then jump-tables on the command TYPE (word1 of the block, cases 0..5).
     * The header's input-DMA-list/io fields are legitimately zero for it. Dump
     * the user data + that command block so the bail path is attributable. */
    uint32_t dump_cmd = 0;
    if (s_dump) {
        uint64_t ud  = g64(job_ea + JH_SIZE);        /* desc+0x30 */
        uint32_t cmd = (uint32_t)ud;                 /* low word = EA */
        fprintf(stderr, "[spurs-job] job 0x%08X userdata: %016llX %016llX %016llX %016llX\n",
                job_ea, (unsigned long long)ud,
                (unsigned long long)g64(job_ea + JH_SIZE + 8),
                (unsigned long long)g64(job_ea + JH_SIZE + 16),
                (unsigned long long)g64(job_ea + JH_SIZE + 24));
        if (cmd && cmd < 0x50000000u) {
            dump_cmd = cmd;
            fprintf(stderr, "[spurs-job]   cmdblock @0x%08X:", cmd);
            for (int o = 0; o < 64; o += 4) {
                if ((o & 15) == 0) fprintf(stderr, "\n      +%02X:", o);
                fprintf(stderr, " %08X", g32(cmd + o));
            }
            fprintf(stderr, "\n");
            /* cmdblock+0x1C points at a 2048-byte WORK-ITEM table the type-0/1
             * handler GETs (pc=0x1A78) before entering its per-item worker with
             * count = cmdblock+0x24. Dump its head: all-zero means the game
             * never filled the items (upstream/ordering); real entries mean the
             * SPU worker mishandles them. */
            uint32_t tbl = g32(cmd + 0x1C);
            if (tbl && tbl < 0x50000000u) {
                fprintf(stderr, "[spurs-job]   worktable @0x%08X (n=%u):", tbl, g32(cmd + 0x24));
                for (int o = 0; o < 96; o += 4) {
                    if ((o & 15) == 0) fprintf(stderr, "\n      +%02X:", o);
                    fprintf(stderr, " %08X", g32(tbl + o));
                }
                fprintf(stderr, "\n");
            }
        }
        fflush(stderr);
    }

    /* ---- enter the job -------------------------------------------------- */
    cx->image_id = image_id;
    cx->job_mode = 1;
    /* Chain-walker jobs only: CRI's job-queue jobs run on other threads. */
    const int track = (image_id != 342430871 && image_id != 438739646);
    if (track) { extern spu_context* volatile g_spurs_job_cur_ctx; g_spurs_job_cur_ctx = cx; }
    if (!pooled) memcpy(cx->ls, ls, SPU_LS_SIZE);
    /* SPU stack grows down. A function saves its link register in its
     * caller's frame, at 16($sp), so the entry's first store lands 16 bytes
     * above $sp. The cache buffers start right at stack_top: with $sp at
     * stack_top - 16 that save overwrote the first quadword of
     * cacheBuffer[0] (Twisted Metal's Edge jobs read their viewport there and
     * got width = height = 0). Leave the caller's 32-byte frame inside the
     * stack. */
    cx->gpr[1]._u32[0] = (stack_top - 32u) & ~15u;
    /* Word 1 of $sp is the SPU ABI "available stack space": newlib's sbrk
     * hands out heap from the bottom of the stack area (sp - avail) and
     * shrinks it. Left 0, every malloc in a job fails; BoZ's battle_job_a
     * then halves and retries at 0x153D0 forever, the effect chain never
     * sets its event flag and the game freezes in combat. JOB_SP_AVAIL0=1 =
     * old. */
    static int sp0 = -1; if (sp0 < 0) sp0 = getenv("JOB_SP_AVAIL0") ? 1 : 0;
    if (!sp0 && cx->gpr[1]._u32[0] > heap_lo)
        cx->gpr[1]._u32[1] = cx->gpr[1]._u32[0] - heap_lo;
    /* Link register: where the job returns when it is done. The job manager
     * would pass an address inside itself; 0 makes the job re-enter its own
     * entry at LS 0 and run a bogus second lap. */
    cx->gpr[0]._u32[0] = 0x3FF00u;                   /* SPU_JOB_RETURN_LS */
    cx->gpr[3]._u32[0] = ctx_ls;                     /* CellSpursJobContext2* */
    cx->gpr[4]._u32[0] = desc_ls;                    /* CellSpursJob256*      */

    { static int _n = 0;
      if (_n++ < 4)
          fprintf(stderr, "[spurs-job] ENTER r3=%08X r4=%08X r1=%08X entry-fn image=%d\n",
                  cx->gpr[3]._u32[0], cx->gpr[4]._u32[0], cx->gpr[1]._u32[0],
                  image_id); }
    /* NOTE: after its work the job's runtime jumps to LS 0 ("return to the
     * jm2 kernel" -- real layout has the kernel at 0, jobs above; we load the
     * job at 0). That second lap re-enters the job's crt with dead registers
     * and trips its parameter guard, which HALTS -- ending the run. So the
     * HALT-ASSERT heqi 0x1650 seen once per jm2 job is NORMAL COMPLETION
     * noise, not a failure: the job's real work finished before the jump. */
    /* JOB_EXITDBG=<image id>: for that image, the descriptor's first work
     * entry (+0x60 pair) and the u32 at entry+0x10 (BoZ/CRI decoder handle
     * state: 1 requested, 2 done) before and after, plus how the job exited. */
    static int xd = -2; if (xd == -2) { const char* e = getenv("JOB_EXITDBG"); xd = e ? atoi(e) : -1; }
    uint32_t xe0 = 0, xs0 = 0, xn = 0;
    if (xd >= 0 && image_id == xd) {
        xn = g32(job_ea + 0x58); xe0 = g32(job_ea + 0x60);
        xs0 = (xe0 > 0x10000u && xe0 < 0xD0000000u) ? g32(xe0 + 0x10) : 0xDEAD; }
    /* JOB_PROF=1: wall time and run count per job image, printed every 5 s
     * ("[job-prof] img=<id> n=<runs> ms=<total>"). Unlocked counters: rough. */
    static int jp = -1; if (jp < 0) jp = getenv("JOB_PROF") ? 1 : 0;
    struct timespec jt0; if (jp) timespec_get(&jt0, TIME_UTC);
    const uint64_t ft_t0 = PS3_FT_ON() ? ps3_ft_now() : 0;
    /* JOB_INTERP=<image id>: run that image's jobs entirely in the SPU
     * interpreter (image id -1 = never rejoin lifted code) -- a lifted job
     * that computes wrong results against an interpreted run that computes
     * right ones is a lifter bug, and narrows it to that image. Slow. */
    { static int ji = -2; if (ji == -2) { const char* e = getenv("JOB_INTERP"); ji = e ? atoi(e) : -1; }
      { static int cs = -2;
        if (cs == -2) { const char* e = getenv("JOB_COSIM"); cs = e ? atoi(e) : -1;
            extern int g_spu_cosim_image; extern uint32_t g_spu_cosim_lo, g_spu_cosim_hi;
            const char* r = getenv("JOB_COSIM_RANGE");
            if (r) { unsigned lo = 0, hi = 0; if (sscanf(r, "%x-%x", &lo, &hi) == 2) { g_spu_cosim_lo = lo; g_spu_cosim_hi = hi; } }
            g_spu_cosim_image = cs; } }
      { extern int g_spu_cosim_image;
        if (g_spu_cosim_image >= 0 && image_id == g_spu_cosim_image) {   /* interpret + compare with the lifted functions */
          extern void spu_cosim_reset(void);
          spu_cosim_reset();
          spu_run_with_halt(job_interp_entry, cx);
        } else
      if (ji >= 0 && image_id == ji) {
          extern uint32_t spu_interp_run(spu_context*, uint32_t);
          cx->image_id = -1;
          spu_run_with_halt(job_interp_entry, cx);
          cx->image_id = image_id;
      } else
          { t_fw_job = (image_id == 534126943); spu_run_with_halt(entry, cx); t_fw_job = 0; } } }
    /* PS3_FTRACE: who = 200 + this host worker's index, so lifted jobs show as
     * their own rows next to the SPU threads (a = image id). */
    if (ft_t0) { static volatile long s_ft_workers; static __thread int t_ft_w;
                 if (!t_ft_w) t_ft_w = (int)_InterlockedIncrement(&s_ft_workers);
                 ps3_ft_span(PS3_FT_SPU_BUSY, 200u + (uint32_t)t_ft_w, (uint32_t)image_id, 0, ft_t0, ps3_ft_now()); }
    if (jp) {
        static struct { int id; unsigned n; double ms; } tab[32];
        static double last = 0;
        struct timespec jt1; timespec_get(&jt1, TIME_UTC);
        double ms = (jt1.tv_sec - jt0.tv_sec) * 1e3 + (jt1.tv_nsec - jt0.tv_nsec) / 1e6;
        double now = jt1.tv_sec * 1e3 + jt1.tv_nsec / 1e6;
        int k = 0;
        while (k < 32 && tab[k].id && tab[k].id != image_id) k++;
        if (k < 32) { tab[k].id = image_id; tab[k].n++; tab[k].ms += ms; }
        if (last == 0) last = now;
        if (now - last >= 5000.0) {
            last = now;
            for (k = 0; k < 32 && tab[k].id; k++) {
                fprintf(stderr, "[job-prof] img=%d n=%u ms=%.0f\n", tab[k].id, tab[k].n, tab[k].ms);
                tab[k].n = 0; tab[k].ms = 0;
            }
        }
    }
    if (xd >= 0 && image_id == xd) { static int n = 0; if (n++ < 30)
        fprintf(stderr, "[job-exit] img=%d job=0x%08X n=%u e0=0x%08X/%08X state %u->%u status=0x%X stop=0x%X pc=0x%05X\n",
                image_id, job_ea, xn, xe0, g32(job_ea + 0x64), xs0,
                (xe0 > 0x10000u && xe0 < 0xD0000000u) ? g32(xe0 + 0x10) : 0xDEAD,
                cx->status, cx->stop_code, cx->pc);
      /* A halted job: dump what it was given. */
      if (cx->status == SPU_STATUS_STOPPED_BY_HALT) { static int h = 0; if (h++ < 3) {
          fprintf(stderr, "[job-halt] job=0x%08X dsz=%u n_dma=%u io_ls=0x%05X(%u used) out_ls=0x%05X s_ls=0x%05X desc:",
                  job_ea, dsz, n_dma, io_ls, io_used, out_ls, s_ls);
          for (uint32_t o = 0; o < dsz && o < 0x100; o += 4) {
              if ((o & 31) == 0) fprintf(stderr, "\n   +%02X:", o);
              fprintf(stderr, " %08X", g32(job_ea + o));
          }
          fprintf(stderr, "\n   LS 0x20280:");
          for (uint32_t o = 0; o < 0x40; o += 4) {
              const uint8_t* q = cx->ls + 0x20280 + o;
              fprintf(stderr, " %02X%02X%02X%02X", q[0], q[1], q[2], q[3]);
          }
          fprintf(stderr, "\n");
      } } }

    /* Capture the job's outbound mailbox. These are LS POINTERS TO STRINGS for
     * the SPU printf service, NOT query results -- value 0x83C0 from the sound
     * job points at " compressor, 1/n..." inside its own image. An earlier
     * comment here claimed they carried the title's bus counts; they do not,
     * and feeding them into the completion event turned 0x40000000 into a 1 GB
     * allocation request. Kept because the printf service needs them. */
    if (!pooled || s_job_ls_wanted) memcpy(s_job_ls, cx->ls, SPU_LS_SIZE);   /* keep the store readable (only once someone reads it) */
    s_job_ls_valid = 1;

    g_spurs_job_mbox      = spu_channel_has_data(&cx->ch_out_mbox)
                          ? cx->ch_out_mbox.value : 0;
    g_spurs_job_mbox_intr = spu_channel_has_data(&cx->ch_out_intr_mbox)
                          ? cx->ch_out_intr_mbox.value : 0;
    g_spurs_job_mbox_valid = g_spurs_job_mbox || g_spurs_job_mbox_intr;
    { uint32_t _cb = g32(job_ea + 0x4C);
      g_spurs_job_cmd = _cb ? (g32(_cb) >> 16) : 0; }
    { static int s_t = -1; if (s_t < 0) s_t = getenv("SPURS_JOB_MBOX") ? 1 : 0;
      static int n = 0;
      if (s_t && n++ < 16 && g_spurs_job_mbox_valid)
          fprintf(stderr, "[spurs-job] job 0x%08X posted mbox=0x%08X intr=0x%08X\n",
                  job_ea, g_spurs_job_mbox, g_spurs_job_mbox_intr); }

    if (s_dump) {
        fprintf(stderr, "[spurs-job] job 0x%08X exit: status=0x%X stop=0x%X pc=0x%05X\n",
                job_ea, cx->status, cx->stop_code, cx->pc);
        /* Post-run view of the same command block: the game polls result/status
         * fields the job writes back -- a before/after diff shows whether the
         * handler delivered its completion or the PPU waits on stale state. */
        if (dump_cmd) {
            fprintf(stderr, "[spurs-job]   cmdblock @0x%08X AFTER:", dump_cmd);
            for (int o = 0; o < 64; o += 4) {
                if ((o & 15) == 0) fprintf(stderr, "\n      +%02X:", o);
                fprintf(stderr, " %08X", g32(dump_cmd + o));
            }
            fprintf(stderr, "\n");
        }
        fflush(stderr);
    }

    if (track) { extern spu_context* volatile g_spurs_job_cur_ctx; g_spurs_job_cur_ctx = 0; }
    spu_mfc_release(cx);
    spu_coh_unregister(cx);   /* stack local: out of the reserver set */
    if (!pooled) free(ls);
    ctx_put(cx);
    return 0;
}
