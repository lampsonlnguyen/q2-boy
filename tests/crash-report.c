/* Host test for src/crash.c: a fault writes a readable report, a kill is
 * reported on the next launch, reports are announced once and pruned. */
#include "../src/crash.h"

#include <dirent.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define CHECK(c) do { if (!(c)) { fprintf(stderr, "%s:%d: check failed: %s\n", __FILE__, __LINE__, #c); exit(1); } } while (0)

static const char *const stages[] = {"menu/initialization", "ROM load", "save RAM load",
                                     "first emulated frame", "gameplay", "save/exit", "ALSA output"};
static volatile sig_atomic_t stage;
static char dir[256];

static bool init(void) {
    return crash_init(dir, "v9.9.9+test", &stage, stages, sizeof stages / sizeof stages[0]);
}
/* Runs fn in a child; returns its wait status. */
static int child(int (*fn)(void)) {
    fflush(NULL);
    pid_t pid = fork();
    CHECK(pid >= 0);
    if (!pid) _exit(fn());
    int status = 0;
    CHECK(waitpid(pid, &status, 0) == pid);
    return status;
}
static volatile uintptr_t bad_address = 16;   /* opaque to the optimizer */
static void __attribute__((noinline)) fault(void) { *(volatile int *)bad_address = 7; }
static int crash_run(void) {
    crash_set_context("Game (last loaded): Test Cart.gbc\nCore: Gambatte\n");
    if (init()) return 2;   /* fresh folder: nothing to announce */
    stage = 4;
    crash_frames = 0;
    for (int i = 0; i < 1234; ++i) ++crash_frames;
    crash_note_core_log("[Gambatte] test core line\n");
    fault();
    return 3;
}
static int expect_announced(void) { int r = init() ? 0 : 4; crash_session_end(); return r; }
static int expect_quiet(void) { int r = init() ? 5 : 0; crash_session_end(); return r; }
static int killed_run(void) {
    crash_set_context("Game (last loaded): Killed Cart.gb\n");
    init();
    crash_session_update();
    _exit(0);   /* like SIGKILL: no crash_session_end */
}

static char *find_report(const char *prefix) {
    DIR *d = opendir(dir);
    char sub[300];
    snprintf(sub, sizeof sub, "%s/crashes", dir);
    if (d) closedir(d);
    d = opendir(sub);
    CHECK(d);
    struct dirent *e;
    static char path[600];
    path[0] = 0;
    while ((e = readdir(d)))
        if (!strncmp(e->d_name, prefix, strlen(prefix))) snprintf(path, sizeof path, "%s/%s", sub, e->d_name);
    closedir(d);
    CHECK(path[0]);
    FILE *f = fopen(path, "r");
    CHECK(f);
    static char text[200000];
    size_t n = fread(text, 1, sizeof text - 1, f);
    text[n] = 0;
    fclose(f);
    return text;
}
static unsigned count_reports(void) {
    char sub[300];
    snprintf(sub, sizeof sub, "%s/crashes", dir);
    DIR *d = opendir(sub);
    CHECK(d);
    unsigned n = 0;
    struct dirent *e;
    while ((e = readdir(d))) n += !strncmp(e->d_name, "crash-", 6) || !strncmp(e->d_name, "unclean-", 8);
    closedir(d);
    return n;
}
static bool exists(const char *name) {
    char path[300];
    snprintf(path, sizeof path, "%s/%s", dir, name);
    struct stat st;
    return !stat(path, &st);
}

int main(void) {
    snprintf(dir, sizeof dir, "/tmp/q2-boy-crash-XXXXXX");
    CHECK(mkdtemp(dir));

    int status = child(crash_run);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 128 + 11);
    const char *r = find_report("crash-");
    CHECK(strstr(r, "Version: v9.9.9+test"));
    CHECK(strstr(r, "Signal: 11 SIGSEGV"));
    CHECK(strstr(r, "Fault address: 0x00000010"));
    CHECK(strstr(r, "Stage: gameplay"));
    CHECK(strstr(r, "Frames emulated this game: 1234"));
    CHECK(strstr(r, "Game (last loaded): Test Cart.gbc"));
    CHECK(strstr(r, "Crashed at:  0x"));
    CHECK(strstr(r, "  crash-report") && strstr(r, "+0x"));   /* the faulting code, resolved to its module */
    CHECK(strstr(r, "[Gambatte] test core line"));
    CHECK(strstr(r, "Memory map:"));
    CHECK(!exists("session.lock"));        /* a crash report replaces the unclean note */

    CHECK(child(expect_announced) == 0);   /* next launch: told once */
    CHECK(child(expect_quiet) == 0);       /* and not again */

    status = child(killed_run);
    CHECK(WIFEXITED(status) && exists("session.lock"));
    CHECK(child(expect_announced) == 0);
    r = find_report("unclean-");
    CHECK(strstr(r, "Game (last loaded): Killed Cart.gb"));
    CHECK(strstr(r, "Kernel log"));
    CHECK(!exists("session.lock"));
    CHECK(child(expect_quiet) == 0);

    /* Old reports are pruned to the newest ten. */
    for (int i = 0; i < 15; ++i) {
        char path[400];
        snprintf(path, sizeof path, "%s/crashes/crash-%010d.txt", dir, 1000 + i);
        FILE *f = fopen(path, "w");
        CHECK(f);
        fclose(f);
    }
    child(expect_announced);
    CHECK(count_reports() == 10);

    if (getenv("KEEP")) { puts(dir); return 0; }
    char cmd[300];
    snprintf(cmd, sizeof cmd, "rm -rf '%s'", dir);
    CHECK(!system(cmd));
    puts("PASS: crash report, unclean exit, one-time notice and pruning");
    return 0;
}
