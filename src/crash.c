/* Crash logging, the way q2-n64 and q2-psxemu do it: everything goes to the
 * app's own log, .emuhub/q2-boy/q2-boy.log (the run before is kept as
 * q2-boy-previous.log), and a crash adds its lines there before the process
 * ends with the signal's default action.
 *
 * A crash's lines: the signal at pc and ra, as q2-n64 prints them; the stage,
 * game and core; pc and ra resolved to their library (q2-boy or a core .so)
 * with an offset for tools/symbolize-crash.py; the registers; return-address
 * candidates from the stack; the core's last messages; the code mappings.
 * The handler uses only async-signal-safe calls: write, open, read.
 *
 * A kill can't be caught (the kernel's out-of-memory killer, Q2 Pod's force
 * close). The next launch sees a previous log with neither an exit nor a crash
 * line and says so in the new log, with the kernel's lines about q2-boy. */
#include "crash.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/klog.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>

#define LOG_LINES 16
#define LOG_LINE 160

static char version[48];
static char context[768];
static char core_log[LOG_LINES][LOG_LINE];
static volatile unsigned core_log_next;
static const volatile sig_atomic_t *stage;
static const char *const *stage_names;
static unsigned stage_count;
static time_t session_start;
volatile unsigned long crash_frames;

/* Handler buffers: static, as the handler runs on a small alternate stack. */
static char maps[48 * 1024];
static unsigned maps_len;
static char out[2048];
static unsigned out_len;
static unsigned char alt_stack[32 * 1024];

static void flush_out(void) {
    unsigned done = 0;
    while (done < out_len) {
        ssize_t n = write(STDERR_FILENO, out + done, out_len - done);
        if (n <= 0) { if (n < 0 && errno == EINTR) continue; break; }
        done += (unsigned)n;
    }
    out_len = 0;
}
static void put_mem(const char *s, unsigned n) {
    while (n) {
        if (out_len == sizeof out) flush_out();
        unsigned room = sizeof out - out_len, take = n < room ? n : room;
        memcpy(out + out_len, s, take);
        out_len += take; s += take; n -= take;
    }
}
static void put(const char *s) { put_mem(s, (unsigned)strlen(s)); }
static void put_hex_digits(unsigned long v, int width) {
    char b[2 * sizeof v];
    int n = 0;
    do { b[n++] = "0123456789abcdef"[v & 15]; v >>= 4; } while (v || n < width);
    while (n) put_mem(&b[--n], 1);
}
static void put_hex(unsigned long v, int width) { put("0x"); put_hex_digits(v, width); }
static void put_dec(long long v) {
    char b[24];
    int n = 0;
    unsigned long long u = v < 0 ? -(unsigned long long)v : (unsigned long long)v;
    do { b[n++] = (char)('0' + u % 10); u /= 10; } while (u);
    if (v < 0) put("-");
    while (n) put_mem(&b[--n], 1);
}

static const char *signal_name(int sig) {
    switch (sig) {
    case SIGSEGV: return "SIGSEGV, invalid memory access";
    case SIGBUS: return "SIGBUS, misaligned or unmapped access";
    case SIGILL: return "SIGILL, illegal instruction";
    case SIGFPE: return "SIGFPE, arithmetic fault";
    case SIGABRT: return "SIGABRT, abort";
    default: return "fatal";
    }
}

static void read_maps(void) {
    maps_len = 0;
    int fd = open("/proc/self/maps", O_RDONLY | O_CLOEXEC);
    if (fd < 0) return;
    while (maps_len < sizeof maps - 1) {
        ssize_t n = read(fd, maps + maps_len, sizeof maps - 1 - maps_len);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        maps_len += (unsigned)n;
    }
    close(fd);
    maps[maps_len] = 0;
}
static unsigned long parse_hex(const char **p) {
    unsigned long v = 0;
    for (;; ++*p) {
        char c = **p;
        if (c >= '0' && c <= '9') v = v * 16 + (unsigned)(c - '0');
        else if (c >= 'a' && c <= 'f') v = v * 16 + (unsigned)(c - 'a' + 10);
        else return v;
    }
}
typedef struct {
    unsigned long start, end;
    bool exec, readable;
    const char *line, *path;
    unsigned line_len, path_len;
} Map;
/* One line of /proc/self/maps; returns the next line or NULL at the end. */
static const char *next_map(const char *p, Map *m) {
    if (!p || !*p) return NULL;
    m->line = p;
    m->start = parse_hex(&p);
    if (*p == '-') ++p;
    m->end = parse_hex(&p);
    while (*p == ' ') ++p;
    m->readable = p[0] == 'r';
    m->exec = p[0] && p[1] && p[2] == 'x';
    for (int field = 0; field < 4 && *p && *p != '\n'; ++field) {   /* perms, offset, dev, inode */
        while (*p && *p != ' ' && *p != '\n') ++p;
        while (*p == ' ') ++p;
    }
    m->path = p;
    while (*p && *p != '\n') ++p;
    m->path_len = (unsigned)(p - m->path);
    m->line_len = (unsigned)(p - m->line);
    return *p ? p + 1 : p;
}
static bool find_map(unsigned long addr, Map *found) {
    Map m;
    for (const char *p = maps; (p = next_map(p, &m));)
        if (addr >= m.start && addr < m.end) { *found = m; return true; }
    return false;
}
/* Lowest mapping of the same file: where the loader placed it. */
static unsigned long map_base(const Map *of) {
    unsigned long base = of->start;
    Map m;
    for (const char *p = maps; (p = next_map(p, &m));)
        if (m.path_len == of->path_len && !memcmp(m.path, of->path, m.path_len) && m.start < base)
            base = m.start;
    return base;
}
/* "0x...  gambatte_libretro.so+0x1234" */
static void put_address(unsigned long addr) {
    Map m;
    put_hex(addr, 8);
    if (!maps_len || !find_map(addr, &m)) { put("  (unmapped)"); return; }
    put("  ");
    unsigned i = m.path_len;
    while (i && m.path[i - 1] != '/') --i;
    if (m.path_len > i) put_mem(m.path + i, m.path_len - i);
    else put("[anonymous]");
    if (m.path_len && m.path[0] == '/') { put("+"); put_hex(addr - map_base(&m), 1); }
    if (!m.exec) put(" (not code)");
}

static void registers(void *uc_void, unsigned long *pc, unsigned long *ra, unsigned long *sp) {
    *pc = *ra = *sp = 0;
    if (!uc_void) return;
#if defined(__mips__)
    ucontext_t *uc = uc_void;
    *pc = (unsigned long)uc->uc_mcontext.pc;
    *ra = (unsigned long)uc->uc_mcontext.gregs[31];
    *sp = (unsigned long)uc->uc_mcontext.gregs[29];
#elif defined(__x86_64__)
    ucontext_t *uc = uc_void;
    *pc = (unsigned long)uc->uc_mcontext.gregs[REG_RIP];
    *sp = (unsigned long)uc->uc_mcontext.gregs[REG_RSP];
#endif
}
static void put_registers(void *uc_void) {
#if defined(__mips__)
    static const char *const names[32] = {
        "zero", "at", "v0", "v1", "a0", "a1", "a2", "a3", "t0", "t1", "t2", "t3", "t4", "t5", "t6", "t7",
        "s0", "s1", "s2", "s3", "s4", "s5", "s6", "s7", "t8", "t9", "k0", "k1", "gp", "sp", "fp", "ra"};
    ucontext_t *uc = uc_void;
    if (!uc) return;
    for (int i = 0; i < 32; ++i) {
        if (i % 4 == 0) put("q2-boy:   ");
        char name[6] = "     ";
        memcpy(name, names[i], strlen(names[i]));
        put(name);
        put_hex_digits((unsigned long)uc->uc_mcontext.gregs[i], 8);
        put(i % 4 == 3 ? "\n" : "  ");
    }
#else
    (void)uc_void;
#endif
}

/* MIPS keeps return addresses on the stack without frame pointers, so, as
 * q2-n64 does, the stack's words that point into code stand in for a
 * backtrace. Some are stale; the first few are usually the call chain. */
static void put_stack(unsigned long sp) {
    Map stack_map;
    if (!sp || !maps_len || !find_map(sp, &stack_map) || !stack_map.readable) return;
    unsigned long end = stack_map.end, limit = sp + 16 * 1024;
    if (end > limit) end = limit;
    unsigned found = 0;
    for (unsigned long a = sp & ~(sizeof(unsigned long) - 1); a + sizeof(unsigned long) <= end && found < 24;
         a += sizeof(unsigned long)) {
        unsigned long word = *(const unsigned long *)a;
        Map m;
        if (word < 4096 || !find_map(word, &m) || !m.exec) continue;
        put("q2-boy:   stack sp+");
        put_hex_digits(a - sp, 1);
        put("  ");
        put_address(word);
        put("\n");
        ++found;
    }
}

static void crash_handler(int sig, siginfo_t *info, void *uc) {
    static volatile sig_atomic_t entered;
    if (!entered) {
        entered = 1;
        read_maps();
        unsigned long pc, ra, sp;
        registers(uc, &pc, &ra, &sp);
        /* The line q2-n64 writes, then the details. */
        put("\nq2-boy: signal ");
        put_dec(sig);
        put(" (");
        put(signal_name(sig));
        put(") at pc ");
        put_hex_digits(pc, 8);
        put(" ra ");
        put_hex_digits(ra, 8);
        put(" addr ");
        put_hex(info ? (unsigned long)info->si_addr : 0, 8);
        put("\nq2-boy: crashed in ");
        unsigned s = stage ? (unsigned)*stage : 0;
        put(stage_names && s < stage_count ? stage_names[s] : "unknown stage");
        put(", ");
        put_dec((long long)crash_frames);
        put(" frames into the game, ");
        struct timespec now = {0};
        clock_gettime(CLOCK_REALTIME, &now);
        put_dec(session_start ? (long long)(now.tv_sec - session_start) : -1);
        put(" s after launch, version ");
        put(version);
        put("\n");
        for (const char *line = context; *line;) {   /* context: one "q2-boy:" line each */
            const char *end = strchr(line, '\n');
            unsigned n = end ? (unsigned)(end - line) : (unsigned)strlen(line);
            put("q2-boy:   ");
            put_mem(line, n);
            put("\n");
            line += n + (end ? 1 : 0);
        }
        put("q2-boy:   pc  ");
        put_address(pc);
        put("\nq2-boy:   ra  ");
        put_address(ra);
        put("\n");
        put_registers(uc);
        put_stack(sp);
        unsigned next = core_log_next;
        for (unsigned i = 0; i < LOG_LINES; ++i) {
            const char *line = core_log[(next + i) % LOG_LINES];
            if (!line[0]) continue;
            put("q2-boy:   core said: ");
            put_mem(line, (unsigned)strnlen(line, LOG_LINE));
            put("\n");
        }
        /* The code mappings name each library's load address for the stack lines. */
        Map m;
        for (const char *p = maps; (p = next_map(p, &m));) {
            if (!m.exec) continue;
            put("q2-boy:   map ");
            put_mem(m.line, m.line_len);
            put("\n");
        }
        flush_out();
    }
    /* Then the default action, as q2-n64 and q2-psxemu do: the exit status names the signal. */
    signal(sig, SIG_DFL);
    raise(sig);
}

void crash_set_context(const char *format, ...) {
    va_list args;
    va_start(args, format);
    char text[sizeof context];
    vsnprintf(text, sizeof text, format, args);
    va_end(args);
    memcpy(context, text, sizeof context);   /* whole, never half-formatted */
    crash_frames = 0;
}

void crash_note_core_log(const char *line) {
    unsigned slot = core_log_next % LOG_LINES;
    char *dst = core_log[slot];
    size_t n = strcspn(line, "\n");
    if (!n) return;
    if (n >= LOG_LINE) n = LOG_LINE - 1;
    dst[0] = 0;
    memcpy(dst + 1, line + 1, n - 1);
    dst[n] = 0;
    dst[0] = line[0];
    core_log_next = slot + 1;
}

void crash_init(const char *app_version, const volatile sig_atomic_t *launch_stage,
                const char *const *names, unsigned name_count) {
    snprintf(version, sizeof version, "%s", app_version);
    stage = launch_stage;
    stage_names = names;
    stage_count = name_count;
    session_start = time(NULL);
    stack_t ss = {.ss_sp = alt_stack, .ss_size = sizeof alt_stack};
    sigaltstack(&ss, NULL);
    struct sigaction action = {.sa_sigaction = crash_handler, .sa_flags = SA_SIGINFO | SA_ONSTACK};
    sigemptyset(&action.sa_mask);
    static const int fatal[] = {SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGABRT};
    for (unsigned i = 0; i < sizeof fatal / sizeof fatal[0]; ++i) sigaction(fatal[i], &action, NULL);
}

/* The previous run's log: a clean exit ends with "Exited", a crash has its
 * "q2-boy: signal" line. A start with neither after it was killed. */
bool crash_check_previous(const char *previous_log) {
    FILE *f = fopen(previous_log, "r");
    if (!f) return false;
    char line[512], game[512] = "";
    bool started = false, ended = false;
    while (fgets(line, sizeof line, f)) {
        if (!strncmp(line, "q2-boy v", 8) || !strncmp(line, "q2-boy development", 18)) {
            started = true;
            ended = false;
            game[0] = 0;
        } else if (!strncmp(line, "Exited", 6) || !strncmp(line, "q2-boy: signal", 14)) {
            ended = true;
        } else if (!strncmp(line, "ROM loaded: ", 12)) {
            snprintf(game, sizeof game, "%s", line + 12);
        }
    }
    fclose(f);
    if (!started || ended) return false;
    game[strcspn(game, "\n")] = 0;
    fprintf(stderr, "q2-boy: the previous run (q2-boy-previous.log) ended without exiting or crashing: it was "
                    "killed, usually by the kernel for memory or by Q2 Pod's force close%s%s\n",
            game[0] ? ", playing " : "", game);
    static char klog[64 * 1024];
    int n = klogctl(3 /* SYSLOG_ACTION_READ_ALL */, klog, sizeof klog - 1);
    if (n <= 0) return true;
    klog[n] = 0;
    const char *keep[12];
    unsigned count = 0;
    for (char *l = klog, *end; *l; l = end) {
        end = strchr(l, '\n');
        if (end) *end++ = 0;
        else end = l + strlen(l);
        if (strstr(l, "q2-boy") || strstr(l, "Out of memory") || strstr(l, "Killed process")) {
            if (count == 12) { memmove(keep, keep + 1, sizeof keep - sizeof keep[0]); count = 11; }
            keep[count++] = l;
        }
    }
    for (unsigned i = 0; i < count; ++i) fprintf(stderr, "q2-boy:   kernel: %s\n", keep[i]);
    return true;
}
