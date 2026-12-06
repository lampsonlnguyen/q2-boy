/* Crash reports: what a user can send back when a game closes Pocket Boy.
 *
 * A fatal signal writes crashes/crash-<unix time>.txt under the data folder:
 * the signal and fault address, the registers, the code address resolved to
 * its library (q2-boy or a core .so) with an offset for tools/symbolize-crash.py,
 * return-address candidates scanned from the stack, the game and core, the
 * last core messages and /proc/self/maps. Everything in the handler is
 * async-signal-safe: raw open/read/write, no stdio, no malloc.
 *
 * A kill cannot be caught (the kernel's out-of-memory killer, Q2 Pod's force
 * close). For those, session.lock stays behind; the next launch turns it into
 * an unclean-<time>.txt report with the kernel log lines that name q2-boy. */
#include "crash.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/klog.h>
#include <sys/stat.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>

#define CRASH_PATH 512
#define CRASH_KEEP 10
#define LOG_LINES 16
#define LOG_LINE 160

static char crash_dir[CRASH_PATH], lock_path[CRASH_PATH], version[48];
static char context[1024];
static char core_log[LOG_LINES][LOG_LINE];
static volatile unsigned core_log_next;
static const volatile sig_atomic_t *stage;
static const char *const *stage_names;
static unsigned stage_count;
static volatile time_t session_start;
volatile unsigned long crash_frames;
static bool active;

/* Handler buffers: static, since the handler may be on a small alternate stack. */
static char maps[48 * 1024];
static unsigned maps_len;
static char out[2048];
static unsigned out_len;
static int out_fd = -1;
static unsigned char alt_stack[64 * 1024];

static void flush_out(void) {
    unsigned done = 0;
    while (done < out_len) {
        ssize_t n = write(out_fd, out + done, out_len - done);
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
static void put_hex(unsigned long v, int width) {
    char b[2 + 2 * sizeof v];
    int n = 0;
    do { b[n++] = "0123456789abcdef"[v & 15]; v >>= 4; } while (v || n < width);
    put("0x");
    while (n) put_mem(&b[--n], 1);
}
static void put_dec(long long v) {
    char b[24];
    int n = 0;
    unsigned long long u = v < 0 ? -(unsigned long long)v : (unsigned long long)v;
    do { b[n++] = (char)('0' + u % 10); u /= 10; } while (u);
    if (v < 0) put("-");
    while (n) put_mem(&b[--n], 1);
}
static int fmt_dec(char *dst, unsigned long long v, int width) {
    char b[24];
    int n = 0, w = 0;
    do { b[n++] = (char)('0' + v % 10); v /= 10; } while (v || n < width);
    while (n) dst[w++] = b[--n];
    dst[w] = 0;
    return w;
}

static const char *signal_name(int sig) {
    switch (sig) {
    case SIGSEGV: return "SIGSEGV (invalid memory access)";
    case SIGBUS: return "SIGBUS (misaligned or unmapped access)";
    case SIGILL: return "SIGILL (illegal instruction)";
    case SIGFPE: return "SIGFPE (arithmetic fault)";
    case SIGABRT: return "SIGABRT (abort)";
    case SIGTRAP: return "SIGTRAP (trap)";
    default: return "fatal signal";
    }
}

/* /proc/self/maps, read raw. */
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
typedef struct { unsigned long start, end; bool exec, readable; const char *path; unsigned path_len; } Map;
/* Walks maps line by line; returns the next line's start or NULL at the end. */
static const char *next_map(const char *p, Map *m) {
    if (!p || !*p) return NULL;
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
    return *p ? p + 1 : p;
}
static bool same_path(const Map *a, const char *path, unsigned len) {
    return a->path_len == len && !memcmp(a->path, path, len);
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
        if (same_path(&m, of->path, of->path_len) && m.start < base) base = m.start;
    return base;
}
static void put_module(const Map *m) {
    unsigned i = m->path_len;
    while (i && m->path[i - 1] != '/') --i;
    if (m->path_len > i) put_mem(m->path + i, m->path_len - i);
    else put("[anonymous]");
}
/* "0x...  gambatte_libretro.so+0x1234" */
static void put_address(unsigned long addr) {
    Map m;
    put_hex(addr, 8);
    if (!maps_len || !find_map(addr, &m)) { put("  (unmapped)"); return; }
    put("  ");
    put_module(&m);
    if (m.path_len && m.path[0] == '/') { put("+"); put_hex(addr - map_base(&m), 1); }
    if (!m.exec) put(" (not code)");
}

static void put_registers(void *uc_void, unsigned long *pc, unsigned long *ra, unsigned long *sp) {
    *pc = *ra = *sp = 0;
    if (!uc_void) return;
#if defined(__mips__)
    static const char *const names[32] = {
        "zero", "at", "v0", "v1", "a0", "a1", "a2", "a3", "t0", "t1", "t2", "t3", "t4", "t5", "t6", "t7",
        "s0", "s1", "s2", "s3", "s4", "s5", "s6", "s7", "t8", "t9", "k0", "k1", "gp", "sp", "fp", "ra"};
    ucontext_t *uc = uc_void;
    *pc = (unsigned long)uc->uc_mcontext.pc;
    *ra = (unsigned long)uc->uc_mcontext.gregs[31];
    *sp = (unsigned long)uc->uc_mcontext.gregs[29];
    put("\nRegisters:\n");
    for (int i = 0; i < 32; ++i) {
        char name[8] = "    ";
        memcpy(name, names[i], strlen(names[i]));
        put(name);
        put(" ");
        put_hex((unsigned long)uc->uc_mcontext.gregs[i], 8);
        put(i % 4 == 3 ? "\n" : "  ");
    }
#elif defined(__x86_64__)
    ucontext_t *uc = uc_void;
    *pc = (unsigned long)uc->uc_mcontext.gregs[REG_RIP];
    *sp = (unsigned long)uc->uc_mcontext.gregs[REG_RSP];
    if (*sp) *ra = *(unsigned long *)*sp;   /* only meaningful at a call boundary */
    put("\nRegisters:\nrip ");
    put_hex(*pc, 16);
    put("  rsp ");
    put_hex(*sp, 16);
    put("  rbp ");
    put_hex((unsigned long)uc->uc_mcontext.gregs[REG_RBP], 16);
    put("\n");
#else
    (void)uc_void;
#endif
}

/* MIPS keeps return addresses on the stack without frame pointers, so a scan
 * for words that point into code is the practical backtrace. Some entries are
 * stale; the first few are usually the call chain. */
static void put_stack_scan(unsigned long sp) {
    Map stack_map;
    if (!sp || !maps_len || !find_map(sp, &stack_map) || !stack_map.readable) return;
    put("\nStack scan (code addresses found above sp, nearest first):\n");
    unsigned long end = stack_map.end, limit = sp + 16 * 1024;
    if (end > limit) end = limit;
    unsigned found = 0;
    for (unsigned long a = sp & ~(sizeof(unsigned long) - 1); a + sizeof(unsigned long) <= end && found < 32;
         a += sizeof(unsigned long)) {
        unsigned long word = *(const unsigned long *)a;
        Map m;
        if (word < 4096 || !find_map(word, &m) || !m.exec) continue;
        put("  sp+");
        put_hex(a - sp, 1);
        put("  ");
        put_address(word);
        put("\n");
        ++found;
    }
    if (!found) put("  (none)\n");
}

static void crash_handler(int sig, siginfo_t *info, void *uc) {
    /* One report: a second fault while writing ends the process. */
    static volatile sig_atomic_t entered;
    if (entered) _exit(128 + sig);
    entered = 1;
    char path[CRASH_PATH + 40];
    struct timespec now = {0};
    clock_gettime(CLOCK_REALTIME, &now);
    unsigned n = (unsigned)strlen(crash_dir);
    memcpy(path, crash_dir, n);
    memcpy(path + n, "/crash-", 7);
    n += 7;
    n += (unsigned)fmt_dec(path + n, (unsigned long long)now.tv_sec, 10);
    memcpy(path + n, ".txt", 5);
    out_fd = crash_dir[0] ? open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644) : -1;
    if (out_fd < 0) out_fd = STDERR_FILENO;
    read_maps();

    put("Pocket Boy crash report\nVersion: ");
    put(version);
    put("\nSignal: ");
    put_dec(sig);
    put(" ");
    put(signal_name(sig));
    if (info) {
        put("\nCode: ");
        put_dec(info->si_code);
        if (sig == SIGSEGV || sig == SIGBUS || sig == SIGILL || sig == SIGFPE) {
            put("\nFault address: ");
            put_hex((unsigned long)info->si_addr, 8);
        }
    }
    unsigned s = stage ? (unsigned)*stage : 0;
    put("\nStage: ");
    put(stage_names && s < stage_count ? stage_names[s] : "unknown");
    put("\nUnix time: ");
    put_dec((long long)now.tv_sec);
    put("\nSeconds since launch: ");
    put_dec(session_start ? (long long)(now.tv_sec - session_start) : -1);
    put("\nFrames emulated this game: ");
    put_dec((long long)crash_frames);
    put("\n");
    put(context);

    unsigned long pc, ra, sp;
    put_registers(uc, &pc, &ra, &sp);
    put("\nCrashed at:  ");
    put_address(pc);
    put("\nReturn (ra): ");
    put_address(ra);
    put("\n");
    put_stack_scan(sp);

    put("\nLast core messages:\n");
    unsigned next = core_log_next;
    for (unsigned i = 0; i < LOG_LINES; ++i) {
        const char *line = core_log[(next + i) % LOG_LINES];
        if (!line[0]) continue;
        put("  ");
        put_mem(line, (unsigned)strnlen(line, LOG_LINE));
        put("\n");
    }
    put("\nMemory map:\n");
    put_mem(maps, maps_len);
    flush_out();
    if (out_fd != STDERR_FILENO) {
        close(out_fd);
        out_fd = STDERR_FILENO;
        /* The log already captures stderr: point it at the report. */
        put("Fatal signal; crash report written to ");
        put(path);
        put("\n");
        flush_out();
    }
    /* A crash report replaces the unclean-exit note. */
    if (lock_path[0]) unlink(lock_path);
    _exit(128 + sig);
}

void crash_set_context(const char *format, ...) {
    va_list args;
    va_start(args, format);
    char text[sizeof context];
    vsnprintf(text, sizeof text, format, args);
    va_end(args);
    /* Copied whole, never half-formatted, in case a signal lands meanwhile. */
    memcpy(context, text, sizeof context);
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

static int report_name(const struct dirent *e) {
    return (!strncmp(e->d_name, "crash-", 6) || !strncmp(e->d_name, "unclean-", 8)) &&
           strstr(e->d_name, ".txt") != NULL;
}
static int by_time(const struct dirent **a, const struct dirent **b) {
    const char *x = strchr((*a)->d_name, '-') + 1, *y = strchr((*b)->d_name, '-') + 1;
    return strcmp(x, y);
}
/* Keep the newest reports so a crashing game cannot fill the card. */
static void prune_reports(void) {
    struct dirent **list = NULL;
    int count = scandir(crash_dir, &list, report_name, by_time);
    for (int i = 0; i < count; ++i) {
        if (i < count - CRASH_KEEP) {
            char path[CRASH_PATH + 300];
            snprintf(path, sizeof path, "%s/%s", crash_dir, list[i]->d_name);
            unlink(path);
        }
        free(list[i]);
    }
    free(list);
}

/* Kernel log lines about this app (an out-of-memory kill names the process). */
static void write_kernel_lines(FILE *f) {
    static char klog[64 * 1024];
    int n = klogctl(3 /* SYSLOG_ACTION_READ_ALL */, klog, sizeof klog - 1);
    if (n <= 0) { fprintf(f, "Kernel log: unavailable (%s)\n", n < 0 ? strerror(errno) : "empty"); return; }
    klog[n] = 0;
    const char *lines[24];
    unsigned count = 0;
    for (char *line = klog, *end; *line; line = end) {
        end = strchr(line, '\n');
        if (end) *end++ = 0; else end = line + strlen(line);
        if (strstr(line, "q2-boy") || strstr(line, "Out of memory") || strstr(line, "oom") ||
            strstr(line, "Killed process") || strstr(line, "segfault")) {
            if (count == 24) { memmove(lines, lines + 1, sizeof lines - sizeof lines[0]); count = 23; }
            lines[count++] = line;
        }
    }
    fprintf(f, "Kernel log (matching lines, newest last):\n");
    if (!count) fprintf(f, "  (none; the log may have wrapped or been cleared by a reboot)\n");
    for (unsigned i = 0; i < count; ++i) fprintf(f, "  %s\n", lines[i]);
}

/* session.lock left by a run that never reached a clean exit or a crash report. */
static bool report_unclean_exit(void) {
    char previous[sizeof context + 256] = "";
    FILE *lock = fopen(lock_path, "r");
    if (!lock) return false;
    size_t n = fread(previous, 1, sizeof previous - 1, lock);
    previous[n] = 0;
    fclose(lock);
    char path[CRASH_PATH + 40];
    snprintf(path, sizeof path, "%s/unclean-%010lld.txt", crash_dir, (long long)time(NULL));
    FILE *f = fopen(path, "w");
    if (!f) return false;
    fprintf(f, "Pocket Boy unclean-exit report\nVersion now: %s\n\n"
               "The previous session ended without exiting or writing a crash report. It was\n"
               "killed: usually by the kernel when memory ran out, by Q2 Pod's force close\n"
               "(Return held) after the app stopped responding, or by power loss.\n\n"
               "Previous session:\n%s\n", version, previous);
    write_kernel_lines(f);
    fclose(f);
    fprintf(stderr, "Previous session ended without a clean exit; report written to %s\n", path);
    return true;
}

static void write_lock(void) {
    if (!lock_path[0]) return;
    FILE *f = fopen(lock_path, "w");
    if (!f) return;
    fprintf(f, "Version: %s\nStarted: %lld\n%s", version, (long long)session_start, context);
    fclose(f);
}

bool crash_init(const char *data_dir, const char *app_version, const volatile sig_atomic_t *launch_stage,
                const char *const *names, unsigned name_count) {
    snprintf(version, sizeof version, "%s", app_version);
    stage = launch_stage;
    stage_names = names;
    stage_count = name_count;
    session_start = time(NULL);
    bool previous_failed = false;
    if (snprintf(crash_dir, sizeof crash_dir, "%s/crashes", data_dir) >= (int)sizeof crash_dir ||
        snprintf(lock_path, sizeof lock_path, "%s/session.lock", data_dir) >= (int)sizeof lock_path ||
        (mkdir(crash_dir, 0755) && errno != EEXIST)) {
        crash_dir[0] = lock_path[0] = 0;
    } else {
        previous_failed = report_unclean_exit();
        prune_reports();
        /* A crash report newer than the last launch also counts. */
        struct dirent **list = NULL;
        int count = scandir(crash_dir, &list, report_name, by_time);
        if (count > 0 && !strncmp(list[count - 1]->d_name, "crash-", 6)) {
            char seen[CRASH_PATH + 20], last[300] = "";
            snprintf(seen, sizeof seen, "%s/.seen", crash_dir);
            FILE *f = fopen(seen, "r");
            if (f) { if (!fgets(last, sizeof last, f)) last[0] = 0; fclose(f); }
            last[strcspn(last, "\n")] = 0;
            if (strcmp(last, list[count - 1]->d_name)) {
                previous_failed = true;
                f = fopen(seen, "w");
                if (f) { fprintf(f, "%s\n", list[count - 1]->d_name); fclose(f); }
            }
        }
        for (int i = 0; i < count; ++i) free(list[i]);
        free(list);
    }
    write_lock();

    stack_t ss = {.ss_sp = alt_stack, .ss_size = sizeof alt_stack};
    sigaltstack(&ss, NULL);
    struct sigaction action = {.sa_sigaction = crash_handler, .sa_flags = SA_SIGINFO | SA_ONSTACK};
    sigemptyset(&action.sa_mask);
    static const int fatal[] = {SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGABRT, SIGTRAP};
    for (unsigned i = 0; i < sizeof fatal / sizeof fatal[0]; ++i) sigaction(fatal[i], &action, NULL);
    active = true;
    return previous_failed;
}

void crash_session_update(void) {
    if (active) write_lock();
}

void crash_session_end(void) {
    if (active && lock_path[0]) unlink(lock_path);
    active = false;
}
