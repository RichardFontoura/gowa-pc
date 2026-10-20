/*
 * Based on ps3recomp project templates and bootstrap code.
 * Original portions: Copyright (c) 2026 Ned Heller / sp00nznet, MIT.
 * Modified for GoWA-PC; see THIRD_PARTY_NOTICES.md and LICENSES/ps3recomp-MIT.txt.
 */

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

/* The Win32 names -- Sleep, GetTickCount64, CreateThread, InterlockedIncrement,
 * VirtualAlloc, the scalar typedefs -- from one place. On Windows this is a
 * passthrough to <windows.h>; off Windows the toolkit's shim supplies the same
 * names over pthreads and mmap, so the call sites below are written once. */
#include "win32_compat.h"
#include "ps3_ab.h"

#include <chrono>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <thread>
#ifndef _WIN32
#include <sys/mman.h>
#endif
#ifdef PS3RECOMP_RSX_VULKAN
#include "pc/input.h"
#include "pc/overlay.h"
#endif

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
void     ppu_mem_fast_init(void);
void     ppu_mem_fast_set_enabled(int on);
void     spu_rc_set_enabled(int on);
void     spu_pic_rejoin_set_enabled(int on);
void     spu_pm_stub_set_enabled(int on);
void     rsx_draw_engine_set_vertex_cache_enabled(int on);
void     rsx_draw_engine_set_vertex_threads_enabled(int on);
void     cellGame_init_from_paramsfo(const char* sfo_path);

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
int      cellGcm_take_flip_pending(void);
void     cellGcm_rsx_process_fifo(void);      /* drain get -> put */
unsigned cellGcm_flip_request_count(void);
}

static const ps3_ab_switch k_ab_switches[] = {
    { "regcache", spu_rc_set_enabled },
    { "inline-mem", ppu_mem_fast_set_enabled },
    { "vertex-cache", rsx_draw_engine_set_vertex_cache_enabled },
    { "vertex-threads", rsx_draw_engine_set_vertex_threads_enabled },
    { "pic-rejoin", spu_pic_rejoin_set_enabled },
    { "pm-stub", spu_pm_stub_set_enabled },
};

#if defined(_WIN32)
extern "C" int  rsx_d3d12_backend_init(uint32_t w, uint32_t h, const char* title);
extern "C" void rsx_d3d12_backend_present(void);
extern "C" int  rsx_d3d12_backend_pump_messages(void);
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
#elif defined(PS3RECOMP_RSX_VULKAN)
extern "C" int  rsx_vulkan_backend_init(uint32_t w, uint32_t h, const char* title);
extern "C" void rsx_vulkan_backend_present(void);
extern "C" int  rsx_vulkan_backend_pump_messages(void);
extern "C" void rsx_vulkan_backend_save_shader_cache(void);
#  define rsx_backend_init    rsx_vulkan_backend_init
#  define rsx_backend_present rsx_vulkan_backend_present
#  define rsx_backend_pump    rsx_vulkan_backend_pump_messages
#  define RSX_BACKEND_NAME    "Vulkan"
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
/// Synthesized vblank period in microseconds (1/59.94 Hz).
#define VBLANK_PERIOD_US 16683ull
/// Minimum interval between the frame clock's "slow" work (window event pump,
/// input and overlay ticks, idle presents) when the fast FIFO poll is enabled.
#define FRAME_CLOCK_SLOW_US 4000ull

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
/// Number of guest frames presented so far. Read by toolkit tests and
/// diagnostics to tell whether a boot reached its first rendered frames.
extern "C" unsigned ppu_boot_frames_presented(void)
{
    return (unsigned)g_frames_presented;
}

/// Presents the frame the guest just flipped, records the flip for the
/// overlay's FPS statistics (Vulkan build) and bumps g_frames_presented.
/// Frame clock thread only.
static void present_guest_frame(void)
{
    rsx_backend_present();
#ifdef PS3RECOMP_RSX_VULKAN
    gowa_overlay_note_flip();
#endif
    /* This thread increments and guest threads read, so interlocked rather
     * than a volatile ++, which on arm64 is neither atomic nor a fence. */
    InterlockedIncrement(&g_frames_presented);
}

#ifdef PS3RECOMP_RSX_VULKAN
/// Translates the port's shader environment variables into the ones the
/// ps3recomp Vulkan backend reads. Must run before rsx_backend_init().
/// - `GOWA_SHADER_CACHE=0` disables the on-disk pipeline cache (`RSX_VK_SHADER_CACHE=0`).
/// - Otherwise, unless `RSX_VK_SHADER_CACHE_DIR` is already set, the cache goes to
///   `$XDG_CACHE_HOME/gowa-pc` or `$HOME/.cache/gowa-pc`.
/// - `GOWA_ASYNC_SHADERS` and `GOWA_SHADER_WARMUP` are copied verbatim to
///   `RSX_VK_ASYNC_SHADERS` and `RSX_VK_SHADER_WARMUP` when non-empty.
static void configure_shader_cache(void)
{
    const char* cache = getenv("GOWA_SHADER_CACHE");
    if (cache && cache[0] == '0') {
        setenv("RSX_VK_SHADER_CACHE", "0", 1);
    } else if (!getenv("RSX_VK_SHADER_CACHE_DIR")) {
        char dir[1024] = "";
        const char* xdg = getenv("XDG_CACHE_HOME");
        const char* home = getenv("HOME");
        if (xdg && *xdg) snprintf(dir, sizeof dir, "%s/gowa-pc", xdg);
        else if (home && *home) snprintf(dir, sizeof dir, "%s/.cache/gowa-pc", home);
        if (dir[0]) setenv("RSX_VK_SHADER_CACHE_DIR", dir, 1);
    }
    const char* async = getenv("GOWA_ASYNC_SHADERS");
    if (async && *async) setenv("RSX_VK_ASYNC_SHADERS", async, 1);
    const char* warmup = getenv("GOWA_SHADER_WARMUP");
    if (warmup && *warmup) setenv("RSX_VK_SHADER_WARMUP", warmup, 1);
}
#endif

/// Frame clock loop sleep in microseconds, from `GOWA_RSX_POLL_US` (default 250).
/// A short poll lets the GCM FIFO be drained and flips presented soon after
/// the guest submits them; 0 selects a 4 ms Sleep with all work done on
/// every iteration.
static unsigned frame_clock_poll_us(void)
{
    const char* e = getenv("GOWA_RSX_POLL_US");
    return e && *e ? (unsigned)strtoul(e, NULL, 10) : 250u;
}

/// Monotonic time in microseconds (std::chrono::steady_clock).
static unsigned long long frame_clock_now_us(void)
{
    return (unsigned long long)std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}

/// Host thread that stands in for the RSX display hardware. It opens the
/// window (title from `PS3_TITLE`), starts the PC input adapter and overlay
/// in the Vulkan build if the window opened, then loops forever:
/// - fires one vblank + flip tick per elapsed VBLANK_PERIOD_US, catching up
///   at most 240 ticks before resynchronizing to the current time;
/// - presents pending guest flips and drains the GCM FIFO every iteration;
/// - at most every FRAME_CLOCK_SLOW_US, pumps window events, ticks input and
///   the overlay, and re-presents the last image while the guest has not
///   flipped yet so the window is not blank during boot.
/// When the backend reports a quit request (window closed), the Vulkan build
/// stops input and saves the shader cache, then the process exits with 0.
static DWORD WINAPI frame_clock(LPVOID)
{
    const char* title = getenv("PS3_TITLE");
    if (!title || !*title) title = "God of War: Ascension";
#ifdef PS3RECOMP_RSX_VULKAN
    configure_shader_cache();
#endif

    int rsx_ok = (rsx_backend_init(WINDOW_WIDTH, WINDOW_HEIGHT, title) == 0);
    fprintf(stderr, "[rsx] %s backend init %s\n", RSX_BACKEND_NAME,
            rsx_ok ? "OK -- window open" : "FAILED");
#ifdef PS3RECOMP_RSX_VULKAN
    if (rsx_ok) {
        gowa_input_start();
        gowa_overlay_start();
    }
#endif

    unsigned  last_flip = 0;
    ULONGLONG next_tick_us = GetTickCount64() * 1000ull;
    const unsigned poll_us = frame_clock_poll_us();
    unsigned long long slow_due_us = 0;

    for (;;) {
        if (poll_us) std::this_thread::sleep_for(std::chrono::microseconds(poll_us));
        else Sleep(4);
        ULONGLONG now_us = GetTickCount64() * 1000ull;

        int fired = 0;
        while ((long long)(now_us - next_tick_us) >= 0 && fired < 240) {
            cellGcmTickVBlank();
            cellGcmTickFlip();
            if (rsx_ok && cellGcm_take_flip_pending()) {
                present_guest_frame();
                last_flip = cellGcm_flip_request_count();
            }
            if (rsx_ok) cellGcm_rsx_process_fifo();
            next_tick_us += VBLANK_PERIOD_US;
            fired++;
        }
        if (fired >= 240) next_tick_us = now_us;

        if (rsx_ok) {
            if (cellGcm_take_flip_pending()) {
                present_guest_frame();
                last_flip = cellGcm_flip_request_count();
            }
            cellGcm_rsx_process_fifo();
            const unsigned long long t_us = frame_clock_now_us();
            if (poll_us && t_us < slow_due_us) continue;
            slow_due_us = t_us + FRAME_CLOCK_SLOW_US;

            if (rsx_backend_pump() != 0) {
#ifdef PS3RECOMP_RSX_VULKAN
                gowa_input_stop();
                rsx_vulkan_backend_save_shader_cache();
#endif
                // The guest has no host-window lifecycle. End the process instead
                // of leaving all guest workers running without a window.
                exit(0);
            }
#ifdef PS3RECOMP_RSX_VULKAN
            gowa_input_tick();
            gowa_overlay_tick();
#endif
            unsigned fc = cellGcm_flip_request_count();
            if (fc != last_flip) {
                (void)cellGcm_take_flip_pending();
                present_guest_frame();
                last_flip = fc;
            } else if (fc == 0) {
                rsx_backend_present();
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

/// Sets ppu_vfs_root, the host directory that holds PS3_GAME, from
/// `$PS3_VFS_ROOT` or by stripping three path components from @p eboot
/// (falling back to "."). Backslashes are normalized to '/'.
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
/// Vectored exception handler that commits the faulting 64 KB page of the
/// guest arena and resumes; any other fault is passed on.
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

/// Allocates the flat guest address space and publishes it as vm_base.
/// Windows: reserves VM_SIZE, commits on demand through vm_commit_veh and sets
/// ppu_vm_size to 0 (whole 32-bit space backed, no bounds check).
/// POSIX: maps 0xE0000000 bytes with MAP_NORESERVE, so pages cost memory only
/// when touched, and sets ppu_vm_size to that size so accesses past it are
/// bounds-checked by the runtime. Returns false if the allocation fails.
static bool alloc_guest_vm(void)
{
#ifdef _WIN32
    AddVectoredExceptionHandler(1, vm_commit_veh);
    vm_base = (uint8_t*)VirtualAlloc(NULL, VM_SIZE, MEM_RESERVE, PAGE_READWRITE);
    ppu_vm_size = 0;
#else
    void* arena = mmap(nullptr, 0xE0000000u, PROT_READ | PROT_WRITE,
                       MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (arena == MAP_FAILED) return false;
    vm_base = (uint8_t*)arena;
    ppu_vm_size = 0xE0000000u;
#endif
    return vm_base != nullptr;
}

/* ---------------------------------------------------------------------------
 * Main
 * -----------------------------------------------------------------------*/
/// g_ps3_guest_caller implementation: runs the guest function described by
/// the OPD (function descriptor) at @p opd with up to eight arguments,
/// discarding the return value.
static void harness_guest_caller(uint32_t opd, uint64_t a0, uint64_t a1,
                                 uint64_t a2, uint64_t a3, uint64_t a4,
                                 uint64_t a5, uint64_t a6, uint64_t a7)
{
    ppu_guest_call(opd, a0, a1, a2, a3, a4, a5, a6, a7);
}

/// Boots the title: argv[1] is the decrypted PPU ELF (EBOOT). Sets stdout to
/// line buffering and stderr to unbuffered so logs survive a kill, allocates
/// guest memory, loads the ELF, initializes cellGame from PARAM.SFO, registers
/// the lifted code and HLE modules, installs the PC input adapter (Vulkan
/// build; `PS3RECOMP_VK_KEEP_ESCAPE` defaults to 1 so Escape reaches the game
/// instead of closing the window), starts the frame clock thread and runs the
/// guest entry point on this thread. Returns 2 on bad usage, 1 on boot
/// failure, otherwise the guest's exit status.
int main(int argc, char** argv)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    setvbuf(stderr, NULL, _IONBF, 0);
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
#endif

    printf("=== ps3recomp game runner ===\n");

    if (!alloc_guest_vm()) {
        fprintf(stderr, "ERROR: could not allocate the guest address space\n");
        return 1;
    }
    ppu_mem_fast_init();
    ps3_ab_start(k_ab_switches, sizeof k_ab_switches / sizeof k_ab_switches[0], cellGcm_flip_request_count);

    uint32_t entry = ppu_load_elf(argv[1]);
    if (!entry) {
        fprintf(stderr, "ERROR: could not load %s\n", argv[1]);
        return 1;
    }

    derive_vfs_root(argv[1]);
    printf("[boot] VFS root: %s\n", ppu_vfs_root);

    char sfo_path[1100];
    snprintf(sfo_path, sizeof sfo_path, "%s/PS3_GAME/PARAM.SFO", ppu_vfs_root);
    cellGame_init_from_paramsfo(sfo_path);

    ppu_recomp_register();   /* lifted function table -> address map */
    ps3_load_prx_modules();  /* this game's lifted system PRX, if it has any */
    ppu_hle_init();          /* firmware import NID -> HLE handlers */
    ppu_sysprx_register();   /* boot-critical CRT */
    ppu_fs_register();       /* cellFs over the game directory */
    lv2_init_syscalls();     /* the lv2 syscall table */

    /* Install the guest-callback hook, then start the frame clock. It no-ops
     * until the title registers its vblank and flip handlers during init. */
    g_ps3_guest_caller = harness_guest_caller;
#ifdef PS3RECOMP_RSX_VULKAN
    setenv("PS3RECOMP_VK_KEEP_ESCAPE", "1", 0);
    gowa_input_register();
#endif
    CreateThread(NULL, 4u * 1024 * 1024, frame_clock, NULL, 0, NULL);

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
