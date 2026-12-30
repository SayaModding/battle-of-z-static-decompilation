/*
 * ps3recomp game project -- entry point template.
 *
 * This is the runner. It boots a lifted title through the toolkit's PPU
 * scaffold: allocate the flat guest VM, load the PPU ELF named on the command
 * line, register the lifted function table and the HLE NID handlers, start a
 * frame clock, and dispatch the entry OPD.
 *
 * The scaffold does the work; nothing below reimplements it. ppu_load_elf,
 * ppu_recomp_register, ppu_hle_init, ppu_sysprx_register, ppu_fs_register,
 * lv2_init_syscalls and ppu_run all come from the toolkit, compiled into this
 * project from PS3RECOMP_DIR (see CMakeLists.txt). What is left here is the
 * part a port owns: which backend to present through, how the frame clock is
 * paced, and whatever diagnostics the title turns out to need.
 *
 * runtime/ppu/tests/boot_main.cpp in the toolkit is the same boot in its
 * fully-instrumented form -- crash filter, hang watchdog, guest-PC sampling
 * profiler. Read it when a boot goes wrong; copy from it what the title
 * needs. It is deliberately not what a fresh project starts with.
 *
 * The one part that IS duplicated from it is the frame clock below, because a
 * port is expected to change its pacing and a shared one would be the wrong
 * shape for that. It was copied faithfully, comments and all. If a pacing bug
 * is fixed in one of the two, look at the other.
 *
 * This builds on Windows, macOS and Linux. CI builds and runs it against the
 * boot smoke title on the last two, and compile-checks it against clang-cl on
 * the first (tools/check_ppu_scaffold.py).
 */

/* The lifter's generated header, which declares ppu_context and the function
 * table. It comes first: everything below is written against that struct. */
#include "ppu_recomp.h"
#include "ps3emu/ps3_ftrace.h"   /* PS3_FTRACE timeline: present spans */

/* The Win32 names -- Sleep, GetTickCount64, CreateThread, InterlockedIncrement,
 * VirtualAlloc, the scalar typedefs -- from one place. On Windows this is a
 * passthrough to <windows.h>; off Windows the toolkit's shim supplies the same
 * names over pthreads and mmap, so the call sites below are written once. */
#include "win32_compat.h"

#include <stdint.h>
#include <unordered_map>
#include <vector>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
/* timeBeginPeriod: <windows.h> arrives with WIN32_LEAN_AND_MEAN set, which
 * excludes the multimedia timer API, so it is asked for by name -- and after
 * windows.h, since timeapi.h uses UINT. No shim exists off Windows because
 * there is nothing to shim: the 15.6 ms default timer granularity this works
 * around is a Windows problem. */
#include <timeapi.h>
#endif

/* ---------------------------------------------------------------------------
 * What the scaffold gives this file
 * -----------------------------------------------------------------------*/
extern "C" {
uint32_t ppu_load_elf(const char* path);      /* ELF -> guest RAM, returns entry OPD */
void     ppu_recomp_register(void);           /* generated: lifted table -> address map */
void     ppu_hle_init(void);                  /* firmware import NID -> HLE handler */
void     ppu_sysprx_register(void);           /* boot-critical CRT (sys_initialize_tls, ...) */
void     ppu_fs_register(void);               /* cellFs over the real game directory */
void     lv2_init_syscalls(void);             /* the lv2 syscall table */
int      ppu_run(uint32_t entry_opd, uint32_t stack_top);

/* This project's own: load whatever real system PRX modules the title needs
 * into guest RAM and register their exports. stubs.cpp has the empty version
 * a game with no lifted PRX wants. */
void     ps3_load_prx_modules(void);

extern const char* ppu_vfs_root;              /* host dir the PS3 mount points map into */

/* The status the guest handed to sys_process_exit. A title that exits that way
 * never returns through ppu_run, so this is only read on the path where the
 * entry function unwound instead. */
extern int     g_sys_process_exit_called;
extern int32_t g_sys_process_exit_code;

/* Host-provided symbols the runtime and the HLE libraries link against. */
uint8_t* vm_base = nullptr;
extern uint32_t ppu_vm_size;                  /* ppu_loader.cpp: the OOB guard */

/* Guest-callback dispatch. g_ps3_guest_caller is the hook the HLE runtime
 * calls back into recompiled code through -- cellSysutil events and the GCM
 * vblank/flip handlers. ppu_guest_call does the OPD -> dispatch. */
typedef void (*ps3_guest_caller_fn)(uint32_t, uint64_t, uint64_t, uint64_t, uint64_t,
                                    uint64_t, uint64_t, uint64_t, uint64_t);
extern ps3_guest_caller_fn g_ps3_guest_caller;
uint64_t ppu_guest_call(uint32_t, uint64_t, uint64_t, uint64_t, uint64_t,
                        uint64_t, uint64_t, uint64_t, uint64_t);

/* The GCM half of the frame clock. */
void     cellGcmTickVBlank(void);
void     cellGcmTickFlip(void);
int      cellGcm_flip_ready(void);
int      cellGcm_pace_on(void);                /* GCM_FRAME_PACE (cellGcmSys.c) */
int      boz_ab_off(const char* what);       /* rsx_d3d12_backend.c: live A/B (AB_LIVE, AB_WHAT): feature off in phase A */
int      cellGcm_recover_lost_flip(void);
extern volatile unsigned g_gcm_flip_done_n;
int      cellGcm_take_flip_pending(void);
void     cellGcm_rsx_process_fifo(void);      /* drain get -> put */
unsigned cellGcm_flip_request_count(void);
void     cellGcm_fifo_kick_wait(unsigned ms); /* idle wait, woken early by a kick */
void     cellGcm_interp_poll(void);           /* INTERP_FPS (F9): draw a due in-between frame */
}

/* ---------------------------------------------------------------------------
 * RSX present backend
 * -----------------------------------------------------------------------*/
/* D3D12 on Windows, Metal on Apple, and the null backend's headless software
 * path anywhere else -- the same selection runtime/host/host_posix.c and the
 * toolkit's boot harness make. All three expose the same three entry points,
 * so the frame clock below is backend-agnostic. */
#if defined(_WIN32)
extern "C" int  rsx_d3d12_backend_init(uint32_t w, uint32_t h, const char* title);
extern "C" void rsx_d3d12_backend_present(void);
extern "C" int  rsx_d3d12_backend_pump_messages(void);
extern "C" void rsx_d3d12_backend_window_closed(void);
#  define rsx_backend_init    rsx_d3d12_backend_init
#  define rsx_backend_present rsx_d3d12_backend_present
#  define rsx_backend_pump    rsx_d3d12_backend_pump_messages
#  define RSX_BACKEND_NAME    "D3D12"
#elif defined(__APPLE__)
extern "C" int  rsx_metal_backend_init(uint32_t w, uint32_t h, const char* title);
extern "C" void rsx_metal_backend_present(void);
extern "C" int  rsx_metal_backend_pump_messages(void);
#  define rsx_backend_init    rsx_metal_backend_init
#  define rsx_backend_present rsx_metal_backend_present
#  define rsx_backend_pump    rsx_metal_backend_pump_messages
#  define RSX_BACKEND_NAME    "Metal"
#else
extern "C" int  rsx_null_backend_init(uint32_t w, uint32_t h, const char* title);
extern "C" void rsx_null_backend_present(void);
extern "C" int  rsx_null_backend_pump_messages(void);
#  define rsx_backend_init    rsx_null_backend_init
#  define rsx_backend_present rsx_null_backend_present
#  define rsx_backend_pump    rsx_null_backend_pump_messages
#  define RSX_BACKEND_NAME    "null (headless software)"
#endif

/* ---------------------------------------------------------------------------
 * Configuration
 * -----------------------------------------------------------------------*/
/* The flat VM must span every region the PS3 memory map uses, not just the
 * game image: sys_ppu_thread_create puts thread stacks at 0xD0000000, so a
 * smaller arena makes every spawned thread's stack access out of bounds. */
#define VM_SIZE       0x100010000ull   /* the full 32-bit guest space + a 64K guard */
#define STACK_TOP     0x0FF00000u      /* main-thread stack, below the 0x10000000 segment */
#define WINDOW_WIDTH  1280
#define WINDOW_HEIGHT 720

/* ---------------------------------------------------------------------------
 * Frame clock
 * -----------------------------------------------------------------------*/
/* On real hardware the RSX raises a vblank interrupt about 60 times a second
 * and that is what drives the game's frame loop. With no RSX it is synthesized
 * here: a host thread calls cellGcmTickVBlank/TickFlip, which invoke the
 * handlers the guest registered, and drains the GCM FIFO. Without this the
 * title initialises, registers its handlers and then waits forever.
 *
 * The ticks are driven off real elapsed time rather than off how long present()
 * took. A hidden or occluded window makes present block hard, and pacing the
 * ticks behind it paces the whole game behind it. */
static volatile LONG g_frames_presented = 0;

/* Frames handed to the backend at a guest FLIP boundary -- one per frame the
 * guest actually finished. The presents made before the guest's first flip, so
 * a fresh window is not left blank through a long boot, carry no guest frame
 * and are deliberately not counted. */
extern "C" unsigned ppu_boot_frames_presented(void)
{
    return (unsigned)g_frames_presented;
}

static void present_guest_frame(void)
{
    const uint64_t ft_t0 = PS3_FT_ON() ? ps3_ft_now() : 0;
    rsx_backend_present();
    if (ft_t0) ps3_ft_span(PS3_FT_PRESENT, 0, 0, 0, ft_t0, ps3_ft_now());
    /* This thread increments and guest threads read, so interlocked rather
     * than a volatile ++, which on arm64 is neither atomic nor a fence. */
    InterlockedIncrement(&g_frames_presented);
}

/* BOZ_THREADDUMP=<sec>: every <sec> seconds list each live guest thread with
 * its last syscall/HLE call site (the guest LR the dispatcher stamped). Two
 * dumps with the same PC for a thread = that thread is parked there. */
extern "C" int ppu_prof_snapshot(int idx, unsigned* tid, unsigned* cia, const char** name);

/* BOZ_HOSTPROF=<start s>:<seconds>:<path>: sampling profiler of the host
 * threads. Every ~1 ms each thread of the process is suspended, its RIP read
 * and resumed; at the end <path> gets one line per (thread, address):
 *   T <host tid> <thread description>
 *   <host tid> <rva hex> <samples>
 * tools/hostprof.py resolves the RVAs against build/BoZRecomp.map, which names
 * the lifted guest functions (func_<guest addr>). Answers "what is the main
 * thread doing" where PS3_FTRACE only sees it as running. */
#include <tlhelp32.h>
static DWORD g_main_host_tid;
static DWORD WINAPI host_prof_thread(LPVOID p)
{
    const char* spec = (const char*)p;
    double start = 0, secs = 0; char path[600] = {0};
    if (sscanf(spec, "%lf:%lf:%599[^\n]", &start, &secs, path) != 3) return 0;
    Sleep((DWORD)(start * 1000));
    const DWORD self = GetCurrentThreadId(), pid = GetCurrentProcessId();
    const uintptr_t base = (uintptr_t)GetModuleHandleA(NULL);
    struct Th { DWORD id; HANDLE h; };
    static Th th[512]; int nth = 0;
    std::unordered_map<uint64_t, uint32_t> hist;    /* tid << 32 | rva -> samples */
    /* The main thread's samples per guest frame (flip to flip); at each flip
     * they go to tid 1 ("slow", frame > 60 ms) or tid 2 ("normal") in the
     * output, so the long frames get their own profile. */
    std::vector<uint32_t> cur; unsigned last_fc = cellGcm_flip_request_count();
    ULONGLONG t_flip = GetTickCount64(); unsigned nslow = 0, nnorm = 0;
    ULONGLONG t_end = GetTickCount64() + (ULONGLONG)(secs * 1000), t_scan = 0;
    while (GetTickCount64() < t_end) {
        if (GetTickCount64() - t_scan > 200) {          /* refresh the thread list */
            t_scan = GetTickCount64();
            HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
            THREADENTRY32 te; te.dwSize = sizeof te;
            if (snap != INVALID_HANDLE_VALUE && Thread32First(snap, &te)) do {
                if (te.th32OwnerProcessID != pid || te.th32ThreadID == self) continue;
                int k = 0; while (k < nth && th[k].id != te.th32ThreadID) k++;
                if (k == nth && nth < 512) {
                    HANDLE h = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_LIMITED_INFORMATION,
                                          FALSE, te.th32ThreadID);
                    if (h) { th[nth].id = te.th32ThreadID; th[nth].h = h; nth++; }
                }
            } while (Thread32Next(snap, &te));
            if (snap != INVALID_HANDLE_VALUE) CloseHandle(snap);
        }
        for (int k = 0; k < nth; k++) {
            if (SuspendThread(th[k].h) == (DWORD)-1) continue;
            CONTEXT c; c.ContextFlags = CONTEXT_FULL;
            if (GetThreadContext(th[k].h, &c)) {
                uint64_t rva = c.Rip >= base && c.Rip - base < 0x40000000ull ? c.Rip - base : 0xFFFFFFFFull;
                hist[((uint64_t)th[k].id << 32) | rva]++;
                const int is_main = th[k].id == g_main_host_tid;
                if (is_main) cur.push_back((uint32_t)rva);
                {
                    /* Outside the exe (a system DLL, usually a wait): unwind to
                     * the first frame inside it, so the wait gets a name. Kept
                     * with the high bit set; hostprof.py prints them as "via". */
                    if (rva == 0xFFFFFFFFull) {
                        CONTEXT u = c;
                        for (int fr = 0; fr < 24; fr++) {
                            DWORD64 ib = 0; PRUNTIME_FUNCTION fe = RtlLookupFunctionEntry(u.Rip, &ib, NULL);
                            if (fe) { PVOID hd; DWORD64 est;
                                      RtlVirtualUnwind(UNW_FLAG_NHANDLER, ib, u.Rip, fe, &u, &hd, &est, NULL); }
                            else { u.Rip = *(DWORD64*)u.Rsp; u.Rsp += 8; }
                            if (!u.Rip) break;
                            if (u.Rip >= base && u.Rip - base < 0x40000000ull) {
                                if (is_main) cur.back() = 0x80000000u | (uint32_t)(u.Rip - base);
                                /* and under the thread's own id, as "waits via" */
                                hist[((uint64_t)th[k].id << 32) | (0x80000000u | (uint32_t)(u.Rip - base))]++;
                                break; }
                        }
                    }
                }
            }
            ResumeThread(th[k].h);
        }
        { unsigned fc = cellGcm_flip_request_count();
          if (fc != last_fc) {
              const ULONGLONG now = GetTickCount64();
              const int slow = now - t_flip > 60;
              for (uint32_t r : cur) hist[((uint64_t)(slow ? 1u : 2u) << 32) | r]++;
              if (slow) nslow++; else nnorm++;
              cur.clear(); last_fc = fc; t_flip = now;
          } }
        Sleep(1);
    }
    if (FILE* f = fopen(path, "w")) {
        typedef HRESULT (WINAPI *GTD)(HANDLE, PWSTR*);
        GTD gtd = (GTD)GetProcAddress(GetModuleHandleA("kernel32.dll"), "GetThreadDescription");
        fprintf(f, "T 1 main-thread slow frames (>60 ms): %u\n", nslow);
        fprintf(f, "T 2 main-thread normal frames: %u\n", nnorm);
        for (int k = 0; k < nth; k++) {
            char nm[128] = "?";
            PWSTR w = NULL;
            if (gtd && SUCCEEDED(gtd(th[k].h, &w)) && w) { WideCharToMultiByte(CP_UTF8, 0, w, -1, nm, sizeof nm, NULL, NULL); LocalFree(w); }
            fprintf(f, "T %lu %s\n", (unsigned long)th[k].id,
                    th[k].id == g_main_host_tid ? "MAIN(guest-tid-1)" : (nm[0] ? nm : "?"));
        }
        for (auto& kv : hist)
            fprintf(f, "%lu %llx %u\n", (unsigned long)(kv.first >> 32), (unsigned long long)(kv.first & 0xFFFFFFFFull), kv.second);
        fclose(f);
        fprintf(stderr, "[hostprof] wrote %s (%d threads)\n", path, nth);
    }
    return 0;
}

/* Hang watchdog (on unless BOZ_HANGDUMP=0): once the game has flipped, if no
 * new flip arrives for 4 s, write one report -- every guest thread's last
 * syscall/HLE call site, flip count, frames presented -- then again every
 * 10 s while it stays stuck. Turns "it froze" into "thread X waits in Y". */
extern "C" void spurs_ef_debug_owners(void);
extern "C" void cellGcm_hang_report(void);
static DWORD WINAPI hang_watchdog(LPVOID)
{
    unsigned last = 0; ULONGLONG since = GetTickCount64(), last_dump = 0; int reports = 0;
    for (;;) {
        Sleep(500);
        unsigned fc = cellGcm_flip_request_count();
        ULONGLONG now = GetTickCount64();
        static int recovered = 0;
        if (fc != last) { if (reports) fprintf(stderr, "[HANG] flips resumed (%u)" "\n", fc);
                          last = fc; since = now; reports = 0; recovered = 0; continue; }
        if (fc && now - since >= 1500 && !recovered) {   /* a flip lost with its commands: go on instead of freezing */
            recovered = 1;
            if (cellGcm_recover_lost_flip()) { since = now; continue; }
        }
        if (fc == 0 || now - since < 4000) continue;
        if (reports && now - last_dump < 10000) continue;
        last_dump = now; reports++;
        char ln[8192]; int n = snprintf(ln, sizeof ln, "[HANG] no flip for %llu ms (flips=%u presented=%ld):",
                                         (unsigned long long)(now - since), fc, (long)g_frames_presented);
        for (int i = 0; i < 64 && n < (int)sizeof ln - 80; i++) {
            unsigned tid, cia; const char* name;
            if (ppu_prof_snapshot(i, &tid, &cia, &name))
                n += snprintf(ln + n, sizeof ln - n, " t%u:%s@%08X", tid, name ? name : "?", cia);
        }
        fprintf(stderr, "%s\n", ln);
        spurs_ef_debug_owners();
        if (reports == 2) cellGcm_hang_report();
        /* BOZ_HANG_CHAIN=<addr>,<off>,<off>...: follow u32 pointers from a guest
         * address (addr, then *(cur+off) for each off) and print every step --
         * resolves the virtual call a stuck loop keeps making. */
        /* BOZ_HANG_DUMP=<addr>:<bytes>[;<addr>:<bytes>...]: hex-dump guest memory. */
        if (const char* hd = getenv("BOZ_HANG_DUMP")) {
            extern uint8_t* vm_base;
            for (const char* q = hd; q && *q; ) {
                char* e; uint32_t a = (uint32_t)strtoul(q, &e, 0); uint32_t len = 64;
                if (*e == ':') len = (uint32_t)strtoul(e + 1, &e, 0);
                if (a > 0x10000 && a < 0xF0000000u && len <= 1024)
                    for (uint32_t o = 0; o < len; o += 32) {
                        char ln2[200]; int m2 = snprintf(ln2, sizeof ln2, "[HANG]   %08X:", a + o);
                        for (uint32_t b = 0; b < 32 && o + b < len; b += 4) {
                            const uint8_t* c = vm_base + a + o + b;
                            m2 += snprintf(ln2 + m2, sizeof ln2 - m2, " %02X%02X%02X%02X", c[0], c[1], c[2], c[3]); }
                        fprintf(stderr, "%s\n", ln2);
                    }
                q = (*e == ';') ? e + 1 : NULL;
            }
        }
        if (const char* hc = getenv("BOZ_HANG_CHAIN")) {
            extern uint8_t* vm_base;
            auto rd = [](uint32_t a) -> uint32_t { const uint8_t* q = vm_base + a;
                return (uint32_t)q[0] << 24 | (uint32_t)q[1] << 16 | (uint32_t)q[2] << 8 | q[3]; };
            char* e; uint32_t cur = (uint32_t)strtoul(hc, &e, 0);
            char out[512]; int m = snprintf(out, sizeof out, "[HANG]   chain 0x%08X", cur);
            while (*e == ',' && m < 480) { uint32_t off = (uint32_t)strtoul(e + 1, &e, 0);
                cur = (cur > 0x10000 && cur < 0xF0000000u) ? rd(cur + off) : 0;
                m += snprintf(out + m, sizeof out - m, " -[+0x%X]-> 0x%08X", off, cur); }
            fprintf(stderr, "%s\n", out);
            /* and 128 bytes where the chain ends, as text too (resource names) */
            if (cur > 0x10000 && cur < 0xF0000000u)
                for (uint32_t o = 0; o < 128; o += 32) {
                    char ln2[220]; int m2 = snprintf(ln2, sizeof ln2, "[HANG]   end %08X:", cur + o);
                    for (uint32_t b = 0; b < 32; b += 4) { const uint8_t* c = vm_base + cur + o + b;
                        m2 += snprintf(ln2 + m2, sizeof ln2 - m2, " %02X%02X%02X%02X", c[0], c[1], c[2], c[3]); }
                    m2 += snprintf(ln2 + m2, sizeof ln2 - m2, "  |");
                    for (uint32_t b = 0; b < 32; b++) { uint8_t ch = vm_base[cur + o + b]; ln2[m2++] = (ch >= 32 && ch < 127) ? (char)ch : '.'; }
                    ln2[m2] = 0;
                    fprintf(stderr, "%s|\n", ln2);
                }
        }
        fflush(stderr);
    }
    return 0;
}

static DWORD WINAPI thread_dump(LPVOID p)
{
    const DWORD ms = (DWORD)(uintptr_t)p;
    for (int round = 0;; round++) {
        Sleep(ms);
        char ln[4096]; int n = snprintf(ln, sizeof ln, "[TDUMP %d]", round);
        for (int i = 0; i < 64 && n < (int)sizeof ln - 64; i++) {
            unsigned tid, cia; const char* name;
            if (ppu_prof_snapshot(i, &tid, &cia, &name))
                n += snprintf(ln + n, sizeof ln - n, " t%u:%s@%08X", tid, name ? name : "?", cia);
        }
        fprintf(stderr, "%s\n", ln);
        /* BOZ_UNITSCAN=1: list every live fighter (UnitMsImpl, vtable 0x00D39650
         * with unit data at +0xC18) -- address, data pointer, position. Same
         * scan as tools/boz_units.py does on RPCS3. Reads committed pages only. */
        if (getenv("BOZ_UNITSCAN")) {
            extern uint8_t* vm_base;
            auto rd = [](const uint8_t* q) -> uint32_t {
                return (uint32_t)q[0] << 24 | (uint32_t)q[1] << 16 | (uint32_t)q[2] << 8 | q[3]; };
            auto rdf = [&](const uint8_t* q) -> float { uint32_t u = rd(q); float f; memcpy(&f, &u, 4); return f; };
            int nu = 0;
            for (uint64_t a = 0x10000000; a < 0xD0000000ull; ) {
                MEMORY_BASIC_INFORMATION mi;
                if (!VirtualQuery(vm_base + a, &mi, sizeof mi)) break;
                uint64_t rbase = (uint64_t)((uint8_t*)mi.BaseAddress - vm_base);
                uint64_t rend = rbase + mi.RegionSize;
                if (mi.State == MEM_COMMIT && !(mi.Protect & (PAGE_NOACCESS | PAGE_GUARD))) {
                    for (uint64_t g = (a > rbase ? a : rbase); g + 0xC20 <= rend; g += 4) {
                        const uint8_t* q = vm_base + g;
                        if (q[0] == 0x00 && q[1] == 0xD3 && q[2] == 0x96 && q[3] == 0x50 && rd(q + 0xC18)) {
                            if (nu < 24)
                                fprintf(stderr, "[UNIT %d] impl=0x%08X data=0x%08X pos=(%.1f %.1f %.1f) +c1c=%08X%c",
                                        round, (uint32_t)g, rd(q + 0xC18), rdf(q + 0xA0), rdf(q + 0xA4), rdf(q + 0xA8),
                                        rd(q + 0xC1C), 10);
                            nu++;
                        }
                    }
                }
                a = rend;
            }
            fprintf(stderr, "[UNITS %d] %d live fighters%c", round, nu, 10);
        }
        /* BOZ_SCANVAL=<hex>[,<off>]: every guest address holding that BE u32,
         * and the u32 at (address - off + 0x174) -- e.g. find the CRI voice that
         * owns an output unit (voice+0xF0 = unit) and print its status word. */
        if (const char* sv = getenv("BOZ_SCANVAL")) {
            extern uint8_t* vm_base;
            uint32_t want = (uint32_t)strtoul(sv, 0, 16), back = 0;
            if (const char* c = strchr(sv, ',')) back = (uint32_t)strtoul(c + 1, 0, 16);
            auto rd = [](const uint8_t* q) -> uint32_t {
                return (uint32_t)q[0] << 24 | (uint32_t)q[1] << 16 | (uint32_t)q[2] << 8 | q[3]; };
            int nh = 0;
            for (uint64_t a = 0x10000; a < 0x60000000ull && nh < 16; ) {
                MEMORY_BASIC_INFORMATION mi;
                if (!VirtualQuery(vm_base + a, &mi, sizeof mi)) break;
                uint64_t rbase = (uint64_t)((uint8_t*)mi.BaseAddress - vm_base);
                uint64_t rend = rbase + mi.RegionSize;
                if (mi.State == MEM_COMMIT && !(mi.Protect & (PAGE_NOACCESS | PAGE_GUARD)))
                    for (uint64_t g = (a > rbase ? a : rbase); g + 4 <= rend && nh < 16; g += 4)
                        if (rd(vm_base + g) == want) {
                            uint32_t base = (uint32_t)g - back;
                            fprintf(stderr, "[SCANVAL %d] 0x%08X holds %08X; base 0x%08X +174=%08X +10c=%08X +6c=%08X%c",
                                    round, (uint32_t)g, want, base, rd(vm_base + base + 0x174),
                                    rd(vm_base + base + 0x10C), rd(vm_base + base + 0x6C), 10);
                            nh++;
                        }
                a = rend;
            }
        }
        /* BOZ_PEEK=<a>[:<off>],... -- guest u32 at a, or at (*a)+off. */
        if (const char* pk = getenv("BOZ_PEEK")) {
            extern uint8_t* vm_base;
            auto rd = [](uint32_t a) -> uint32_t {
                const uint8_t* q = vm_base + a;
                return (uint32_t)q[0] << 24 | (uint32_t)q[1] << 16 | (uint32_t)q[2] << 8 | q[3]; };
            char out[1024]; int m = snprintf(out, sizeof out, "[PEEK %d]", round);
            for (const char* s = pk; *s && m < (int)sizeof out - 48; ) {
                char* e; uint32_t a = (uint32_t)strtoul(s, &e, 0);
                if (*e == ':') { uint32_t off = (uint32_t)strtoul(e + 1, &e, 0); uint32_t p = rd(a);
                    m += snprintf(out + m, sizeof out - m, " [%08X]+%X=%08X", a, off, p ? rd(p + off) : 0); }
                else m += snprintf(out + m, sizeof out - m, " %08X=%08X", a, rd(a));
                s = (*e == ',') ? e + 1 : e; if (e == s && *s) break;
            }
            fprintf(stderr, "%s\n", out);
        }
    }
}

static DWORD WINAPI frame_clock(LPVOID)
{
    const char* title = getenv("PS3_TITLE");
    if (!title || !*title) title = "ps3recomp";

    int rsx_ok = (rsx_backend_init(WINDOW_WIDTH, WINDOW_HEIGHT, title) == 0);
    fprintf(stderr, "[rsx] %s backend init %s\n", RSX_BACKEND_NAME,
            rsx_ok ? "OK -- window open" : "FAILED");

    unsigned  last_flip = 0;
    ULONGLONG next_tick = GetTickCount64();
    /* The vblank beat runs on the performance counter at exactly 60 Hz. It
     * used to step 16 ms on GetTickCount64, whose 15.6 ms granularity made the
     * beat 62.5 Hz with uneven gaps -- and BoZ's frame lock counts these
     * beats (2 per frame), so game speed follows the beat. */
    LARGE_INTEGER qfreq, qnext; QueryPerformanceFrequency(&qfreq); QueryPerformanceCounter(&qnext);
    const LONGLONG qstep = qfreq.QuadPart / 60;

    /* BOZ_TICK_SLEEP=<ms>: outer drain/present cadence (old: 4). The game
     * fences render passes on labels the drain writes, so every ms here can
     * stall it. */
    static DWORD tick_sleep = 0;
    if (!tick_sleep) { const char* e = getenv("BOZ_TICK_SLEEP"); tick_sleep = e ? (DWORD)atoi(e) : 1; if (!tick_sleep) tick_sleep = 1; }
    for (;;) {
        /* Was Sleep(tick_sleep). Same ceiling, but INTERP_FPS's pacing thread can wake us the
         * moment an in-between frame is due -- Sleep(1) can last a whole 15.6 ms timer tick,
         * and those frames started ~14 ms late. A dry fence queue kicks it too. */
        cellGcm_fifo_kick_wait(tick_sleep);
        ULONGLONG now = GetTickCount64();

        /* GCM_FLIP_TIMED (2026-11-15, default on; =0 old): a LATE frame's flip completes the moment the walker
         * reaches it, not on the next 60 Hz beat. The game waits for "flip done" before it starts its next frame,
         * and the beat rounded every frame up to a whole number of beats: a frame that needed 36 ms took 50
         * (20 fps), the slow motion in story fights. Now it takes 36 (28 fps). On-time frames are untouched: a
         * flip never completes sooner than 33.3 ms after the last one (the game's own 30 fps lock is two beats),
         * and the 60 Hz beat itself keeps running on its own clock, so anything the game times by vblanks keeps
         * real time. */
        static int flip_timed = -1; static unsigned done_seen, late_n; static LONGLONG q_done; static ULONGLONG late_log;
        if (flip_timed < 0) { const char* e = getenv("GCM_FLIP_TIMED"); flip_timed = (e && *e == '1'); }   /* opt-in until tested */

        int fired = 0;
        LARGE_INTEGER qnow; QueryPerformanceCounter(&qnow);
        while (qnow.QuadPart - qnext.QuadPart >= 0 && fired < 240) {
            cellGcmTickVBlank();
            cellGcmTickFlip();
            if (g_gcm_flip_done_n != done_seen) { done_seen = g_gcm_flip_done_n; q_done = qnext.QuadPart; }   /* on the beat */
            /* Present a pending flip BEFORE draining any further. The flip
             * fires at a get==put frame boundary on the guest thread, so the
             * batch held right now is exactly the completed frame; presenting
             * after the drain races the guest's next-frame writes and shows a
             * mixed one. */
            if (rsx_ok && cellGcm_take_flip_pending()) {
                present_guest_frame();
                last_flip = cellGcm_flip_request_count();
                cellGcm_interp_poll();
            }
            /* Drain the FIFO every tick. This is what writes the RSX sync-fence
             * labels the game's per-frame logic blocks on, so it has to keep
             * advancing at 60 Hz even while present() throttles. */
            if (rsx_ok) { cellGcm_rsx_process_fifo(); cellGcm_interp_poll(); }
            qnext.QuadPart += qstep;     /* 60 Hz */
            fired++;
        }
        if (fired >= 240) qnext = qnow;      /* fell too far behind -- resync */
        (void)next_tick;

        /* Drain at the outer cadence too, not only on the 16 ms tick: titles
         * fence every render pass on a label the drain writes, and one wave of
         * those at 16 ms apiece paces the guest into single-figure frame rates.
         * The real RSX writes them in microseconds. */
        if (rsx_ok) {
            if (cellGcm_take_flip_pending()) {
                present_guest_frame();
                last_flip = cellGcm_flip_request_count();
                cellGcm_interp_poll();
            }
            cellGcm_rsx_process_fifo();
            cellGcm_interp_poll();
            if (flip_timed && q_done && !boz_ab_off("flip") && cellGcm_flip_ready()) {   /* GCM_FLIP_TIMED (AB phase A = old) */
                LARGE_INTEGER q2; QueryPerformanceCounter(&q2);
                const LONGLONG nominal = q_done + 2 * qstep;            /* 33.3 ms after the last completion */
                if (q2.QuadPart - nominal >= 0) {
                    cellGcmTickFlip();
                    if (g_gcm_flip_done_n != done_seen) {
                        done_seen = g_gcm_flip_done_n;
                        /* within 3 ms of the slot: keep the 33.3 ms rhythm exact (no drift); later: start from here */
                        q_done = ((q2.QuadPart - nominal) * 1000 < qfreq.QuadPart * 3) ? nominal : q2.QuadPart;
                        late_n++;
                        if (getenv("BOZ_TIMES") && now - late_log >= 5000) {
                            fprintf(stderr, "[TIME] flips completed off the 60 Hz beat in the last 5 s: %u\n", late_n);
                            late_n = 0; late_log = now;
                        }
                    }
                }
            }

            /* GCM_FRAME_PACE: complete a reached, due flip now even if the game is not polling (gated by time) */
            if (cellGcm_pace_on() && cellGcm_flip_ready()) cellGcmTickFlip();

            if (rsx_backend_pump() != 0) {
                rsx_ok = 0;              /* window closed */
#if defined(_WIN32)
                /* The player closed the window: the game is over. This loop used to carry on without a
                 * window, so the game kept running -- music and all -- as a process nobody could see (it
                 * only ever ended because closing the launcher's console killed it, and that console is
                 * hidden now). PS3_STAY_AFTER_CLOSE=1 = old (tests). */
                if (!getenv("PS3_STAY_AFTER_CLOSE")) {
                    rsx_d3d12_backend_window_closed();
                    printf("[host] window closed: exiting%c", 10);
                    fflush(NULL);
                    TerminateProcess(GetCurrentProcess(), 0);
                }
#endif
                continue;
            }
            cellGcm_interp_poll();
            /* Present on a guest flip. A present on a fixed clock can catch the
             * drain mid-frame and flash a partial one. Before the first flip
             * present freely, so the window is not blank during boot. */
            unsigned fc = cellGcm_flip_request_count();
            static ULONGLONG last_flip_ms = 0, last_fallback_ms = 0;
            if (fc != last_flip) {
                present_guest_frame();
                last_flip = fc;
                last_flip_ms = now;
            } else if (fc == 0) {
                rsx_backend_present();
            } else if (now - last_flip_ms > 1500 && now - last_fallback_ms > 500 &&
                       !getenv("BOZ_NO_FLIP_FALLBACK")) {
                /* The game drew but has not flipped for 1.5 s (a transition
                 * that renders without flipping): show what it drew rather
                 * than freezing the last frame / a black screen. */
                rsx_backend_present();
                last_fallback_ms = now;
            }
        }
    }
    return 0;
}

/* ---------------------------------------------------------------------------
 * VFS root
 * -----------------------------------------------------------------------*/
/* Derive the directory holding PS3_GAME from the EBOOT path
 * <root>/PS3_GAME/USRDIR/EBOOT.elf -> <root>. $PS3_VFS_ROOT overrides. */
static char s_vfs_root[1024];

static void derive_vfs_root(const char* eboot)
{
    const char* env = getenv("PS3_VFS_ROOT");
    if (env && *env) { ppu_vfs_root = env; return; }

    strncpy(s_vfs_root, eboot, sizeof s_vfs_root - 1);
    for (char* p = s_vfs_root; *p; p++) if (*p == '\\') *p = '/';
    /* strip EBOOT.elf, USRDIR and PS3_GAME */
    for (int i = 0; i < 3; i++) { char* s = strrchr(s_vfs_root, '/'); if (s) *s = 0; }
    if (!s_vfs_root[0]) strcpy(s_vfs_root, ".");
    ppu_vfs_root = s_vfs_root;
}

/* ---------------------------------------------------------------------------
 * Guest VM
 * -----------------------------------------------------------------------*/
#ifdef _WIN32
/* Demand-paging for the flat VM: reserve the whole 4 GB guest space, which
 * costs no commit, and commit each 64 KB page on first access. Every 32-bit
 * guest offset is then valid, so a garbage guest pointer reads zero instead of
 * killing the process. Faults outside the arena fall through untouched. */
static LONG WINAPI vm_commit_veh(EXCEPTION_POINTERS* ep)
{
    if (ep->ExceptionRecord->ExceptionCode == EXCEPTION_ACCESS_VIOLATION) {
        ULONG_PTR fault = ep->ExceptionRecord->ExceptionInformation[1];
        uintptr_t base  = (uintptr_t)vm_base;
        if (vm_base && fault >= base && fault < base + VM_SIZE) {
            void* page = (void*)(fault & ~(uintptr_t)0xFFFF);
            if (VirtualAlloc(page, 0x10000, MEM_COMMIT, PAGE_READWRITE))
                return EXCEPTION_CONTINUE_EXECUTION;
        }
    }
    return EXCEPTION_CONTINUE_SEARCH;
}
#endif

static bool alloc_guest_vm(void)
{
#ifdef _WIN32
    AddVectoredExceptionHandler(1, vm_commit_veh);
    vm_base = (uint8_t*)VirtualAlloc(NULL, VM_SIZE, MEM_RESERVE, PAGE_READWRITE);
    ppu_vm_size = 0;              /* the whole space is backed; no OOB guard needed */
#else
    /* No vectored exception handlers off Windows, so the arena is committed up
     * front and lazily backed by the OS: only pages the title touches cost
     * anything. It stops below the 0xE0000000 mark, so ppu_vm_size arms the
     * loader's bounds check for what is left. */
    vm_base = (uint8_t*)calloc(1, 0xE0000000u);
    ppu_vm_size = 0xE0000000u;
#endif
    return vm_base != nullptr;
}

/* ---------------------------------------------------------------------------
 * Main
 * -----------------------------------------------------------------------*/
static void harness_guest_caller(uint32_t opd, uint64_t a0, uint64_t a1,
                                 uint64_t a2, uint64_t a3, uint64_t a4,
                                 uint64_t a5, uint64_t a6, uint64_t a7)
{
    ppu_guest_call(opd, a0, a1, a2, a3, a4, a5, a6, a7);
}

extern "C" { int boz_selftest_resv(void); int boz_selftest_lwm(void); }
int main(int argc, char** argv)
{
    g_main_host_tid = GetCurrentThreadId();
    if (argc < 2) {
        printf("usage: %s <PPU ELF>\n", argv[0]);
        return 2;
    }

#ifdef _WIN32
#pragma comment(lib, "winmm.lib")
    /* 1 ms timer resolution. The default granularity is about 15.6 ms, which
     * inflates every shorter wait the title makes and throttles the whole
     * thing. POSIX timers are already fine-grained. */
    timeBeginPeriod(1);
    setvbuf(stdout, NULL, _IONBF, 0);   /* unbuffered: do not lose prints on a kill */
#endif

    printf("=== ps3recomp game runner ===\n");

    if (!alloc_guest_vm()) {
        fprintf(stderr, "ERROR: could not allocate the guest address space\n");
        return 1;
    }

    /* BOZ_SELFTEST=resv|lwm|all: stress tests of the runtime's locking paths (ppu_loader.cpp boz_selftest_resv,
     * ppu_sysprx.cpp boz_selftest_lwm). No game is started; exit code 0 = passed. */
    if (const char* st = getenv("BOZ_SELFTEST")) {
        int bad = 0;
        const bool all = !strcmp(st, "all") || !strcmp(st, "1");
        if (all || strstr(st, "resv")) bad += boz_selftest_resv();
        if (all || strstr(st, "lwm"))  bad += boz_selftest_lwm();
        printf("[selftest] %s\n", bad ? "FAILED" : "PASSED");
        fflush(NULL);
        return bad ? 3 : 0;
    }

    uint32_t entry = ppu_load_elf(argv[1]);
    if (!entry) {
        fprintf(stderr, "ERROR: could not load %s\n", argv[1]);
        return 1;
    }

    /* BOZ_UNBUF=1: unbuffered stdout, so a killed run keeps its backend log. */
    if (getenv("BOZ_UNBUF")) setvbuf(stdout, NULL, _IONBF, 0);
    /* BoZ samples real 1280x720 textures (its offscreen RT, the decoded movie
     * frames); the backend's "display-sized texture = last backbuffer" guess
     * replaced every one of them with the previous frame. Off unless asked. */
    if (!getenv("SCREEN_AS_TEX")) _putenv("SCREEN_AS_TEX=0");
    /* BoZ's own command-buffer callback wraps its ring. The runtime's forced
     * "title overran" rewind ran under it when a mid-battle CreateChara burst
     * filled the ring, and flips stopped for good (main parked in its
     * cellGcmGetFlipStatus loop). GCM_NO_TITLE_RECYCLE=0 re-enables it. */
    if (!getenv("GCM_NO_TITLE_RECYCLE")) _putenv("GCM_NO_TITLE_RECYCLE=1");
    /* Present at the game's flips, not at "display clear" frame boundaries.
     * BoZ's frames do not begin with a display clear, so the clear-boundary
     * guess drifted under load and ~10% of battle frames replayed two guest
     * frames as one batch (vertex buffer overflow -> textures flashing black,
     * mint or missing whenever the camera moved). RSX_ACCUM_FRAME=0 = old. */
    if (!getenv("RSX_ACCUM_FRAME")) _putenv("RSX_ACCUM_FRAME=1");
    /* BoZ's 30 fps frame lock: after each flip its command stream waits
     * (NV406E SEMAPHORE_ACQUIRE) on a label that its vblank handler releases
     * two vblanks after the flip. With the acquire skipped the game ran as fast
     * as the host allowed, and its logic is per frame: battles ran 30-40% fast.
     * The 50 ms bound covers boot loading, where the vblank handler is not delivered
     * (12 such waits per boot), and any label nothing releases. */
    if (!getenv("GCM_SEMA_ACQUIRE"))    _putenv("GCM_SEMA_ACQUIRE=1");
    if (!getenv("GCM_SEMA_ACQUIRE_MS")) _putenv("GCM_SEMA_ACQUIRE_MS=50");
    if (!getenv("GCM_FLIP_FIRST"))      _putenv("GCM_FLIP_FIRST=1");
    /* Sub-ms sleeps on a high-resolution timer with a 50 us spin tail, not a
     * full spin: BoZ's frame-lock wait is usleep(300) in a loop, which kept the
     * main thread at 100% of a core and starved the opening movie's SPU
     * decoder threads (hyperthread siblings): 24.5 -> 27.9 movie frames/s. */
    if (!getenv("USLEEP_HRT"))          _putenv("USLEEP_HRT=50");
    /* GCM_FRAME_PACE: the game's frame interval in vblanks (its lock handler compares against it, 0xE9E6EC) */
    if (!getenv("GCM_FRAME_PACE_IVL_EA")) _putenv("GCM_FRAME_PACE_IVL_EA=E9E6EC");
    derive_vfs_root(argv[1]);
    printf("[boot] VFS root: %s\n", ppu_vfs_root);
    ppu_recomp_register();   /* lifted function table -> address map */
    ps3_load_prx_modules();  /* this game's lifted system PRX, if it has any */
    ppu_hle_init();          /* firmware import NID -> HLE handlers */
    ppu_sysprx_register();   /* boot-critical CRT */
    ppu_fs_register();       /* cellFs over the game directory */
    lv2_init_syscalls();     /* the lv2 syscall table */

    /* Install the guest-callback hook, then start the frame clock. It no-ops
     * until the title registers its vblank and flip handlers during init. */
    g_ps3_guest_caller = harness_guest_caller;
    CreateThread(NULL, 4u * 1024 * 1024, frame_clock, NULL, 0, NULL);
    { const char* hd = getenv("BOZ_HANGDUMP");
      if (!hd || *hd != '0') CreateThread(NULL, 0, hang_watchdog, NULL, 0, NULL); }
    if (const char* hp = getenv("BOZ_HOSTPROF"))
        CreateThread(NULL, 0, host_prof_thread, (LPVOID)hp, 0, NULL);
    if (const char* td = getenv("BOZ_THREADDUMP"))
        CreateThread(NULL, 0, thread_dump, (LPVOID)(uintptr_t)(atoi(td) * 1000), 0, NULL);

    printf("\n[boot] dispatching entry OPD 0x%08X (stack top 0x%08X)\n\n",
           entry, STACK_TOP);

    int rc = ppu_run(entry, STACK_TOP);
    printf("\n[boot] ppu_run returned %d (entry function unwound)\n", rc);

    /* A title that called sys_process_exit never reaches this line: that path
     * ends in the host exit(). Getting here means the entry function returned
     * instead, so hand back the status the guest published if it published
     * one. Returning a hardcoded 0 would report success for a run that never
     * got anywhere. */
    return g_sys_process_exit_called ? (int)g_sys_process_exit_code : 0;
}
