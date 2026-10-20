#include "spu_context.h"
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

typedef void (*lifted_fn)(spu_context*);

typedef struct {
    uint32_t kind;
    uint32_t a;
    uint32_t b;
    uint32_t pc;
    uint64_t regs;
} run_event;

typedef struct {
    run_event events[512];
    unsigned count;
    unsigned overflow;
    uint64_t counter;
} run_log;

enum { EV_WRCH = 1, EV_RDCH, EV_RCHCNT, EV_STOP, EV_HALT, EV_IBRANCH, EV_DRAIN, EV_IMG };
enum { END_RETURN = 0, END_STOP = 1, END_HALT = 2, END_TIMEOUT = 3, END_FAULT = 4 };
enum { MAX_PAIRS = 1 << 16, RUN_USEC = 20000 };

SPU_THREAD_LOCAL void (*g_spu_trampoline_fn)(spu_context*) = 0;
int g_spu_ls_watch_n = 0;

static const void* g_pairs[2 * MAX_PAIRS];
static unsigned g_pair_count;
static run_log* g_log;
static sigjmp_buf g_escape;
static spu_context g_init, g_orig, g_twin;
static run_log g_log_orig, g_log_twin;
static uint64_t g_rng;
static uint8_t g_altstack[1 << 16];
static int g_tame;

void spu_ls_watch_slow(uint32_t lsa, int is_write, const uint8_t* p, uint32_t pc, uint32_t lr)
{
    (void)lsa; (void)is_write; (void)p; (void)pc; (void)lr;
}

void spu_rc_add_pairs(const void* const* pairs, unsigned n)
{
    for (unsigned i = 0; i < n && g_pair_count < MAX_PAIRS; i++) {
        g_pairs[2u * g_pair_count] = pairs[2u * i];
        g_pairs[2u * g_pair_count + 1u] = pairs[2u * i + 1u];
        g_pair_count++;
    }
}

void spu_register_function(uint32_t addr, void (*fn)(spu_context*)) { (void)addr; (void)fn; }

void spu_pic_register(const spu_pic_entry* entries, unsigned count, const uint8_t* code, uint32_t code_size, int image_id)
{
    (void)entries; (void)count; (void)code; (void)code_size; (void)image_id;
}

static uint64_t mix64(uint64_t x)
{
    x ^= x >> 33;
    x *= 0xFF51AFD7ED558CCDull;
    x ^= x >> 33;
    x *= 0xC4CEB9FE1A85EC53ull;
    x ^= x >> 33;
    return x;
}

static uint64_t rnd64(void)
{
    g_rng += 0x9E3779B97F4A7C15ull;
    return mix64(g_rng);
}

static uint64_t regs_hash(const spu_context* ctx)
{
    const uint64_t* w = (const uint64_t*)(const void*)ctx->gpr;
    uint64_t h = 0xCBF29CE484222325ull;
    for (unsigned i = 0; i < sizeof ctx->gpr / 8u; i++) h = mix64(h ^ w[i]);
    return h;
}

static void note(spu_context* ctx, uint32_t kind, uint32_t a, uint32_t b)
{
    run_log* log = g_log;
    log->counter++;
    if (log->count >= sizeof log->events / sizeof log->events[0]) {
        log->overflow++;
        return;
    }
    log->events[log->count++] = (run_event){kind, a, b, ctx->pc, regs_hash(ctx)};
}

void spu_wrch(spu_context* ctx, uint32_t channel, u128 value)
{
    note(ctx, EV_WRCH, channel, value._u32[0] ^ value._u32[1] ^ value._u32[2] ^ value._u32[3]);
}

u128 spu_rdch(spu_context* ctx, uint32_t channel)
{
    note(ctx, EV_RDCH, channel, 0);
    u128 r;
    const uint64_t x = mix64(g_log->counter * 0x9E37u + channel);
    r._u32[0] = (uint32_t)x;
    r._u32[1] = (uint32_t)(x >> 32);
    r._u32[2] = (uint32_t)(x >> 7);
    r._u32[3] = (uint32_t)(x >> 19);
    return r;
}

uint32_t spu_rchcnt(spu_context* ctx, uint32_t channel)
{
    note(ctx, EV_RCHCNT, channel, 0);
    return (uint32_t)(mix64(g_log->counter + channel) & 3u);
}

void spu_stop(spu_context* ctx)
{
    note(ctx, EV_STOP, ctx->stop_code, 0);
    siglongjmp(g_escape, END_STOP);
}

void spu_halt(spu_context* ctx)
{
    note(ctx, EV_HALT, 0, 0);
    siglongjmp(g_escape, END_HALT);
}

void spu_indirect_branch(spu_context* ctx)
{
    note(ctx, EV_IBRANCH, ctx->pc & SPU_LS_MASK, 0);
}

void spu_drain_call(spu_context* ctx, uint32_t return_pc)
{
    note(ctx, EV_DRAIN, return_pc, 0);
}

void spu_img_restore(spu_context* ctx, int32_t saved_img)
{
    note(ctx, EV_IMG, (uint32_t)saved_img, 0);
}

lifted_fn spu_ibf_take(spu_context* ctx, uint32_t target)
{
    (void)ctx; (void)target;
    return 0;
}

lifted_fn spu_ibf_take_return(spu_context* ctx, uint32_t target)
{
    (void)ctx; (void)target;
    return 0;
}

lifted_fn spu_ibf_resolve_call(spu_context* ctx)
{
    (void)ctx;
    return 0;
}

static void forget_ibf(spu_context* ctx)
{
    ctx->ibf_ret_n = 0;
    memset(ctx->ibf_ret_depth, 0, sizeof ctx->ibf_ret_depth);
    memset(ctx->ibf_ret_pc, 0, sizeof ctx->ibf_ret_pc);
}

static const void* twin_of(const void* fn)
{
    for (unsigned i = 0; i < g_pair_count; i++)
        if (g_pairs[2u * i] == fn) return g_pairs[2u * i + 1u];
    return fn;
}

static void on_signal(int sig)
{
    siglongjmp(g_escape, sig == SIGALRM ? END_TIMEOUT : END_FAULT);
}

static void arm_timer(long usec)
{
    struct itimerval t;
    memset(&t, 0, sizeof t);
    t.it_value.tv_usec = usec;
    setitimer(ITIMER_REAL, &t, NULL);
}

static long elapsed_usec(const struct timespec* since)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (now.tv_sec - since->tv_sec) * 1000000L + (now.tv_nsec - since->tv_nsec) / 1000L;
}

static int run(spu_context* ctx, run_log* log, lifted_fn fn, const void** tramp, long* usec)
{
    struct timespec start;
    clock_gettime(CLOCK_MONOTONIC, &start);
    memset(log, 0, sizeof *log);
    g_log = log;
    g_spu_trampoline_fn = 0;
    int end = sigsetjmp(g_escape, 1);
    if (end == 0) {
        arm_timer(RUN_USEC);
        fn(ctx);
        end = END_RETURN;
    }
    arm_timer(0);
    *usec = elapsed_usec(&start);
    *tramp = (const void*)g_spu_trampoline_fn;
    return end;
}

static uint32_t tame_word(uint32_t w)
{
    const uint32_t exponent = (w >> 23) & 0xFFu;
    if (exponent <= 0x9Fu) return w;
    return (w & 0x807FFFFFu) | ((0x60u + (uint32_t)(rnd64() % 0x40u)) << 23);
}

static void random_state(uint32_t entry)
{
    memset(&g_init, 0, sizeof g_init);
    for (int r = 0; r < 128; r++) {
        for (int w = 0; w < 4; w++) g_init.gpr[r]._u32[w] = (uint32_t)rnd64();
        if (rnd64() & 1u) g_init.gpr[r]._u32[0] &= 0x3FFF0u;
        if (g_tame)
            for (int w = 0; w < 4; w++) g_init.gpr[r]._u32[w] = tame_word(g_init.gpr[r]._u32[w]);
    }
    g_init.gpr[1]._u32[0] = 0x3F000u + ((uint32_t)rnd64() & 0xFF0u);
    for (uint32_t i = 0; i < SPU_LS_SIZE; i += 4) {
        uint32_t x = (uint32_t)rnd64();
        if (g_tame) x = __builtin_bswap32(tame_word(x));
        memcpy(&g_init.ls_store[i], &x, 4);
    }
    g_init.pc = entry;
}

static int same_events(const run_log* a, const run_log* b)
{
    if (a->count != b->count || a->overflow != b->overflow) return 0;
    for (unsigned i = 0; i < a->count; i++)
        if (memcmp(&a->events[i], &b->events[i], sizeof a->events[i]) != 0) return 0;
    return 1;
}

static int check_function(unsigned index, unsigned trials, unsigned* inconclusive)
{
    const lifted_fn orig = (lifted_fn)g_pairs[2u * index];
    const lifted_fn twin = (lifted_fn)g_pairs[2u * index + 1u];
    for (unsigned t = 0; t < trials; t++) {
        random_state(0);
        memcpy(&g_orig, &g_init, sizeof g_init);
        memcpy(&g_twin, &g_init, sizeof g_init);
        g_orig.ls = g_orig.ls_store;
        g_twin.ls = g_twin.ls_store;
        const void *tramp_orig, *tramp_twin;
        long usec_orig = 0, usec_twin = 0;
        const int end_orig = run(&g_orig, &g_log_orig, orig, &tramp_orig, &usec_orig);
        if (end_orig == END_TIMEOUT || end_orig == END_FAULT) { (*inconclusive)++; continue; }
        const int end_twin = run(&g_twin, &g_log_twin, twin, &tramp_twin, &usec_twin);
        if (end_twin == END_TIMEOUT || end_twin == END_FAULT) {
            if (end_twin == END_FAULT || usec_orig < RUN_USEC / 4) {
                printf("MISMATCH fn#%u trial %u: original ended (%d) but twin %s\n", index, t, end_orig,
                       end_twin == END_TIMEOUT ? "timed out" : "faulted");
                return 1;
            }
            (*inconclusive)++;
            continue;
        }
        g_orig.ls = g_twin.ls = 0;
        forget_ibf(&g_orig);
        forget_ibf(&g_twin);
        const char* what = 0;
        if (end_orig != end_twin) what = "end kind";
        else if (memcmp(g_orig.gpr, g_twin.gpr, sizeof g_orig.gpr) != 0) what = "registers";
        else if (memcmp(g_orig.ls_store, g_twin.ls_store, sizeof g_orig.ls_store) != 0) what = "local store";
        else if (memcmp(&g_orig, &g_twin, sizeof g_orig) != 0) what = "context fields";
        else if (!same_events(&g_log_orig, &g_log_twin)) what = "runtime calls";
        else if (twin_of(tramp_orig) != tramp_twin) what = "trampoline target";
        if (what) {
            printf("MISMATCH fn#%u trial %u: %s (end %d/%d, events %u/%u)", index, t, what, end_orig, end_twin,
                   g_log_orig.count, g_log_twin.count);
            for (int r = 0, shown = 0; r < 128 && shown < 6; r++)
                if (memcmp(&g_orig.gpr[r], &g_twin.gpr[r], sizeof g_orig.gpr[r]) != 0) {
                    printf(" r%d %08X.%08X.%08X.%08X/%08X.%08X.%08X.%08X", r,
                           g_orig.gpr[r]._u32[0], g_orig.gpr[r]._u32[1], g_orig.gpr[r]._u32[2], g_orig.gpr[r]._u32[3],
                           g_twin.gpr[r]._u32[0], g_twin.gpr[r]._u32[1], g_twin.gpr[r]._u32[2], g_twin.gpr[r]._u32[3]);
                    shown++;
                }
            printf("\n");
            return 1;
        }
    }
    return 0;
}

int main(int argc, char** argv)
{
    const unsigned trials = argc > 1 ? (unsigned)strtoul(argv[1], 0, 0) : 8u;
    const uint64_t seed = argc > 2 ? strtoull(argv[2], 0, 0) : 0x5EEDu;
    g_tame = argc > 3 && strcmp(argv[3], "tame") == 0;
    stack_t ss = { .ss_sp = g_altstack, .ss_size = sizeof g_altstack, .ss_flags = 0 };
    sigaltstack(&ss, NULL);
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_signal;
    sa.sa_flags = SA_ONSTACK | SA_NODEFER;
    sigaction(SIGALRM, &sa, NULL);
    sigaction(SIGSEGV, &sa, NULL);
    sigaction(SIGBUS, &sa, NULL);
    unsigned failed = 0, crashed = 0, inconclusive_total = 0;
    for (unsigned i = 0; i < g_pair_count; i++) {
        int fds[2];
        if (pipe(fds) != 0) return 2;
        const pid_t pid = fork();
        if (pid == 0) {
            close(fds[0]);
            g_rng = seed ^ mix64(i + 1u);
            unsigned inconclusive = 0;
            const int bad = check_function(i, trials, &inconclusive);
            fflush(stdout);
            if (write(fds[1], &inconclusive, sizeof inconclusive) != (ssize_t)sizeof inconclusive) _exit(3);
            _exit(bad ? 1 : 0);
        }
        close(fds[1]);
        unsigned inconclusive = 0;
        const ssize_t got = read(fds[0], &inconclusive, sizeof inconclusive);
        close(fds[0]);
        int status = 0;
        waitpid(pid, &status, 0);
        if (!WIFEXITED(status) || got != (ssize_t)sizeof inconclusive) { crashed++; continue; }
        if (WEXITSTATUS(status) == 1) failed++;
        inconclusive_total += inconclusive;
    }
    printf("SUMMARY pairs=%u trials=%u failed=%u crashed=%u inconclusive_runs=%u\n", g_pair_count, trials, failed,
           crashed, inconclusive_total);
    return failed != 0 || crashed != 0;
}
