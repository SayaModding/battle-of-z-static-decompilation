/*
 * ps3recomp - cellSpursJq HLE implementation
 *
 * SPURS Job Queue — manages job submission and tracking.
 * Jobs are accepted and immediately marked as complete (no SPU execution).
 * This satisfies games that check for job completion but don't depend
 * on SPU side effects.
 */

#include "cellSpursJq.h"
#include "../../runtime/ppu/ppu_memory.h"   /* GUEST_PTR, vm_write*: guest EA -> host pointer */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

/* Internal state */

typedef struct {
    int in_use;
    u32 maxJobs;
    u32 jobCount;       /* number of pending (not-yet-completed) jobs */
    u32 nextJobId;
    u32 submitCount;    /* total jobs submitted over lifetime */
    u32 completeCount;  /* total jobs completed over lifetime */
    /*
     * Per-job completion ring: tracks the last CELL_SPURS_JQ_MAX_JOBS
     * job IDs that have completed.  Wait/TryWait check this.
     */
    u32 completedIds[CELL_SPURS_JQ_MAX_JOBS];
    u32 completedHead;  /* next write position in the ring */
} JqState;

static JqState s_queues[CELL_SPURS_JQ_MAX_QUEUES];

/* Check whether a job ID has completed in the given queue */
static int jq_is_completed(const JqState* q, CellSpursJobId id)
{
    /* Job ID 0 is invalid / never assigned */
    if (id == 0) return 0;

    for (int i = 0; i < CELL_SPURS_JQ_MAX_JOBS; i++) {
        if (q->completedIds[i] == id)
            return 1;
    }
    return 0;
}

/* Record a job as completed */
static void jq_mark_completed(JqState* q, CellSpursJobId id)
{
    q->completedIds[q->completedHead] = id;
    q->completedHead = (q->completedHead + 1) % CELL_SPURS_JQ_MAX_JOBS;
    q->completeCount++;
    if (q->jobCount > 0)
        q->jobCount--;
}

static int jq_alloc(void)
{
    for (int i = 0; i < CELL_SPURS_JQ_MAX_QUEUES; i++) {
        if (!s_queues[i].in_use) return i;
    }
    return -1;
}

/* API */

s32 cellSpursJobQueueAttributeInitialize(CellSpursJobQueueAttribute* attr)
{
    attr = GUEST_PTR(attr, CellSpursJobQueueAttribute*);
    if (!attr) return (s32)CELL_SPURS_JQ_ERROR_INVALID_ARGUMENT;

    memset(attr, 0, sizeof(*attr));
    attr->maxJobs = 64;
    attr->maxGrab = 1;
    /* Default priority: normal on all SPUs */
    for (int i = 0; i < 8; i++)
        attr->priorities[i] = CELL_SPURS_JQ_PRIORITY_NORMAL;

    return CELL_OK;
}

s32 cellSpursJobQueueAttributeSetMaxGrab(CellSpursJobQueueAttribute* attr, u32 maxGrab)
{
    attr = GUEST_PTR(attr, CellSpursJobQueueAttribute*);
    if (!attr) return (s32)CELL_SPURS_JQ_ERROR_INVALID_ARGUMENT;
    attr->maxGrab = maxGrab;
    return CELL_OK;
}

s32 cellSpursCreateJobQueue(void* spurs, CellSpursJobQueue* jq,
                            const CellSpursJobQueueAttribute* attr,
                            void* buffer, u32 bufferSize)
{
    attr = GUEST_PTR(attr, const CellSpursJobQueueAttribute*);
    jq = GUEST_PTR(jq, CellSpursJobQueue*);
    (void)spurs; (void)buffer; (void)bufferSize;
    printf("[cellSpursJq] CreateJobQueue()\n");

    if (!jq || !attr) return (s32)CELL_SPURS_JQ_ERROR_INVALID_ARGUMENT;

    int slot = jq_alloc();
    if (slot < 0) return (s32)CELL_SPURS_JQ_ERROR_OUT_OF_MEMORY;

    memset(&s_queues[slot], 0, sizeof(JqState));
    s_queues[slot].in_use = 1;
    s_queues[slot].maxJobs = attr->maxJobs;
    s_queues[slot].jobCount = 0;
    s_queues[slot].nextJobId = 1;
    s_queues[slot].submitCount = 0;
    s_queues[slot].completeCount = 0;
    s_queues[slot].completedHead = 0;

    *jq = (u32)slot;
    return CELL_OK;
}

s32 cellSpursDestroyJobQueue(CellSpursJobQueue* jq)
{
    jq = GUEST_PTR(jq, CellSpursJobQueue*);
    if (!jq) return (s32)CELL_SPURS_JQ_ERROR_INVALID_ARGUMENT;

    u32 slot = *jq;
    if (slot >= CELL_SPURS_JQ_MAX_QUEUES || !s_queues[slot].in_use)
        return (s32)CELL_SPURS_JQ_ERROR_INVALID_ARGUMENT;

    printf("[cellSpursJq] DestroyJobQueue(%u)\n", slot);
    s_queues[slot].in_use = 0;
    return CELL_OK;
}

/* Host-pointer core. cellSpursJobQueuePort2PushSync reads the queue id out of
 * the port into a LOCAL and pushes with its address, so it cannot go through
 * the entry point -- that translates its argument as a guest EA and would
 * resolve a host stack address to a nonsense queue slot. Same shape as
 * cellHttpUtil's escape core. */
static s32 jq_push_host(const u32* jq, const void* job,
                        u32 jobSize, u32 tag, u32* id_ea)
{
    (void)job; (void)jobSize; (void)tag;

    if (!jq) return (s32)CELL_SPURS_JQ_ERROR_INVALID_ARGUMENT;

    u32 slot = *jq;
    if (slot >= CELL_SPURS_JQ_MAX_QUEUES || !s_queues[slot].in_use)
        return (s32)CELL_SPURS_JQ_ERROR_INVALID_ARGUMENT;

    JqState* q = &s_queues[slot];

    if (q->jobCount >= q->maxJobs)
        return (s32)CELL_SPURS_JQ_ERROR_QUEUE_FULL;

    u32 jobId = q->nextJobId++;
    q->jobCount++;
    q->submitCount++;

    if (id_ea) vm_write32((u32)(uintptr_t)id_ea, jobId);

    /*
     * Job is immediately "complete" since we don't execute SPU code,
     * but we now record completion so Wait/TryWait can track it.
     */
    jq_mark_completed(q, jobId);

    return CELL_OK;
}

s32 cellSpursJobQueuePush(CellSpursJobQueue* jq, const void* job,
                          u32 jobSize, u32 tag, CellSpursJobId* id)
{
    return jq_push_host(GUEST_PTR(jq, const u32*), job, jobSize, tag, id);
}

s32 cellSpursJobQueuePushJob(CellSpursJobQueue* jq, const CellSpursJob256* job,
                             u32 tag, CellSpursJobId* id)
{
    return cellSpursJobQueuePush(jq, job, sizeof(CellSpursJob256), tag, id);
}

/* SDK order is (port, jobQueue): CRI Atom calls Port2Create(port, jq). The
 * reversed signature copied the still-empty port over the queue handle. */
s32 cellSpursJobQueuePort2Create(CellSpursJobQueuePort* port, CellSpursJobQueue* jq)
{
    port = GUEST_PTR(port, CellSpursJobQueuePort*);
    jq = GUEST_PTR(jq, CellSpursJobQueue*);
    if (!jq || !port) return (s32)CELL_SPURS_JQ_ERROR_INVALID_ARGUMENT;
    *port = *jq; /* Port is just a reference to the queue */
    return CELL_OK;
}

s32 cellSpursJobQueuePort2Destroy(CellSpursJobQueuePort* port)
{
    (void)port;
    return CELL_OK;
}

s32 cellSpursJobQueuePort2PushSync(CellSpursJobQueuePort* port,
                                   const void* job, u32 jobSize,
                                   u32 tag, CellSpursJobId* id)
{
    port = GUEST_PTR(port, CellSpursJobQueuePort*);
    if (!port) return (s32)CELL_SPURS_JQ_ERROR_INVALID_ARGUMENT;
    CellSpursJobQueue jq = *port;
    return jq_push_host((const u32*)&jq, job, jobSize, tag, id);
}

/* ---------------------------------------------------------------------------
 * Job execution. A pushed descriptor starts with the SDK job header
 * (CellSpursJobHeader: u64 eaBinary, u16 sizeBinary in 16-byte units, ...),
 * the layout runtime/spu/spurs_job.c stages into local store. Run the job's
 * lifted SPU code synchronously on the pushing thread, so a later Sync or Wait
 * sees its output -- CRI Atom decodes all audio in these jobs, and with them
 * faked the sound clock never advanced and Mana froze the movie.
 * SPU_DUMP_MISS=<dir> writes any not-yet-lifted binary out for lifting.
 * -----------------------------------------------------------------------*/
extern uint8_t* vm_base;
extern int spu_workload_dispatch_job(const uint8_t* image, uint32_t image_size,
                                     uint32_t job_ea, uint32_t job_desc_size);

static void jq_run_job(u32 job_ea, u32 job_size)
{
    if (!job_ea) return;
    const uint8_t* h = vm_base + job_ea;
    u32 ea_bin = ((u32)h[4] << 24 | (u32)h[5] << 16 | (u32)h[6] << 8 | h[7]) & ~1u;
    u32 size_bin = ((u32)h[8] << 8 | h[9]) << 4;
    if (!ea_bin || !size_bin) return;
    /* JQ_STATS=1: job-queue pushes per second, by job binary. */
    { static int on = -1; if (on < 0) on = getenv("JQ_STATS") ? 1 : 0;
      if (on) {
          static u32 bins[16]; static unsigned cnt[16]; static unsigned long long t0;
          extern unsigned long long ps3_ms_now(void);
          for (int i = 0; i < 16; i++) {
              if (bins[i] == ea_bin) { cnt[i]++; break; }
              if (!bins[i]) { bins[i] = ea_bin; cnt[i] = 1; break; }
          }
          unsigned long long now = ps3_ms_now();
          if (!t0) t0 = now;
          if (now - t0 >= 5000) {
              for (int i = 0; i < 16 && bins[i]; i++)
                  fprintf(stderr, "[jq-stats] bin=0x%08X %.1f/s\n", bins[i],
                          cnt[i] * 1000.0 / (double)(now - t0));
              memset(cnt, 0, sizeof cnt);
              t0 = now;
          }
      } }
    spu_workload_dispatch_job(vm_base + ea_bin, size_bin, job_ea, job_size);
}

/* The queue is created in the caller's buffer; this runtime keeps its own
 * state and stores the slot in the handle's first word, as CreateJobQueue does. */
s32 _cellSpursCreateJobQueueWithJobDescriptorPool(u32 jqRevision, u32 sdkVersion,
                                                  void* spurs, CellSpursJobQueue* jq,
                                                  const CellSpursJobQueueAttribute* attr,
                                                  void* buffer, void* pool, const char* name)
{
    (void)jqRevision; (void)sdkVersion; (void)pool; (void)name;
    return cellSpursCreateJobQueue(spurs, jq, attr, buffer, 0);
}

s32 _cellSpursJobQueuePort2PushJobBody(CellSpursJobQueuePort* port, const void* job,
                                       u32 jobSize, u32 tag, u32 isSync)
{
    (void)isSync;
    u32 job_ea = (u32)(uintptr_t)job;
    port = GUEST_PTR(port, CellSpursJobQueuePort*);
    if (!port || !job_ea) return (s32)CELL_SPURS_JQ_ERROR_INVALID_ARGUMENT;
    /* JQ_DECDBG=1 (BoZ/CRI): the AtomDecoder's parameter block sits 0x80 bytes
     * before its 0x80-byte descriptor; the job reports consumed input / produced
     * output at +0x60/+0x64. Log them around the run. */
    static int dd = -1; if (dd < 0) dd = getenv("JQ_DECDBG") ? 1 : 0;
    u32 p = job_ea - 0x80u;
    u32 b60 = 0, b64 = 0, b58 = 0;
    if (dd && jobSize != 0x100) { static int m = 0; if (m++ < 12)
        fprintf(stderr, "[jq-push] job=0x%08X size=0x%X tag=%u sync=%u bin=0x%08X\n",
                job_ea, jobSize, tag, isSync, vm_read32(job_ea + 4)); }
    if (dd && jobSize == 0x80) { b58 = vm_read32(p + 0x58); b60 = vm_read32(p + 0x60); b64 = vm_read32(p + 0x64); }
    jq_run_job(job_ea, jobSize);
    if (dd && jobSize == 0x80) { static int n = 0; if (n++ < 40 || (n % 500) == 0)
        fprintf(stderr, "[jq-dec] #%d blk=0x%08X in=%u  +60 %u->%u  +64 %u->%u  bin=0x%08X\n",
                n, p, b58, b60, vm_read32(p + 0x60), b64, vm_read32(p + 0x64),
                vm_read32(job_ea + 4)); }
    CellSpursJobQueue jq = *port;
    return jq_push_host((const u32*)&jq, job, jobSize, tag, NULL);
}

s32 _cellSpursJobQueuePort2CopyPushJobBody(CellSpursJobQueuePort* port, const void* job,
                                           u32 jobSize, u32 alignment, u32 tag, u32 isSync)
{
    (void)alignment;
    /* The copy only matters while a job is queued; this one runs before return. */
    return _cellSpursJobQueuePort2PushJobBody(port, job, jobSize, tag, isSync);
}

s32 cellSpursJobQueuePort2Sync(CellSpursJobQueuePort* port, u32 mask)
{
    (void)port; (void)mask;
    return CELL_OK;   /* every pushed job already ran to completion */
}

s32 cellSpursJobQueueSendSignal(CellSpursJobQueue* jq, CellSpursJobId id)
{
    (void)jq; (void)id;
    /* No-op: jobs are already complete */
    return CELL_OK;
}

s32 cellSpursJobQueueWait(CellSpursJobQueue* jq, CellSpursJobId id)
{
    jq = GUEST_PTR(jq, CellSpursJobQueue*);
    if (!jq) return (s32)CELL_SPURS_JQ_ERROR_INVALID_ARGUMENT;

    u32 slot = *jq;
    if (slot >= CELL_SPURS_JQ_MAX_QUEUES || !s_queues[slot].in_use)
        return (s32)CELL_SPURS_JQ_ERROR_INVALID_ARGUMENT;

    const JqState* q = &s_queues[slot];

    /*
     * If no jobs have ever been submitted, treat as an error —
     * nothing can complete if nothing was pushed.
     */
    if (q->submitCount == 0)
        return (s32)CELL_SPURS_JQ_ERROR_JOB_NOT_FOUND;

    if (!jq_is_completed(q, id))
        return (s32)CELL_SPURS_JQ_ERROR_JOB_NOT_FOUND;

    return CELL_OK;
}

s32 cellSpursJobQueueTryWait(CellSpursJobQueue* jq, CellSpursJobId id)
{
    jq = GUEST_PTR(jq, CellSpursJobQueue*);
    if (!jq) return (s32)CELL_SPURS_JQ_ERROR_INVALID_ARGUMENT;

    u32 slot = *jq;
    if (slot >= CELL_SPURS_JQ_MAX_QUEUES || !s_queues[slot].in_use)
        return (s32)CELL_SPURS_JQ_ERROR_INVALID_ARGUMENT;

    const JqState* q = &s_queues[slot];

    /* No jobs submitted yet — return BUSY */
    if (q->submitCount == 0)
        return (s32)CELL_SPURS_JQ_ERROR_BUSY;

    if (!jq_is_completed(q, id))
        return (s32)CELL_SPURS_JQ_ERROR_BUSY;

    return CELL_OK;
}

s32 cellSpursJobQueueGetCount(CellSpursJobQueue* jq, u32* count)
{
    jq = GUEST_PTR(jq, CellSpursJobQueue*);
    if (!jq || !count) return (s32)CELL_SPURS_JQ_ERROR_INVALID_ARGUMENT;

    u32 slot = *jq;
    if (slot >= CELL_SPURS_JQ_MAX_QUEUES || !s_queues[slot].in_use)
        return (s32)CELL_SPURS_JQ_ERROR_INVALID_ARGUMENT;

    vm_write32((u32)(uintptr_t)count, s_queues[slot].jobCount);
    return CELL_OK;
}

s32 cellSpursJobQueueSemaphoreTryAcquire(CellSpursJobQueue* jq)
{
    (void)jq;
    return CELL_OK;
}
