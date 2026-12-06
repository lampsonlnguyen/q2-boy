/* Host test for src/crash.c: a fault adds its lines to the log (stderr) and
 * ends with the signal; a previous log cut off without an exit is reported. */
#include "../src/crash.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#define CHECK(c) do { if (!(c)) { fprintf(stderr, "%s:%d: check failed: %s\n", __FILE__, __LINE__, #c); exit(1); } } while (0)

static const char *const stages[] = {"menu/initialization", "ROM load", "save RAM load",
                                     "first emulated frame", "gameplay", "save/exit", "ALSA output"};
static volatile sig_atomic_t stage;
static char dir[64], log_path[128];

static volatile uintptr_t bad_address = 16;   /* opaque to the optimizer */
static void __attribute__((noinline)) fault(void) { *(volatile int *)bad_address = 7; }

static char *slurp(const char *path) {
    static char text[200000];
    FILE *f = fopen(path, "r");
    CHECK(f);
    size_t n = fread(text, 1, sizeof text - 1, f);
    text[n] = 0;
    fclose(f);
    return text;
}
static void write_file(const char *path, const char *text) {
    FILE *f = fopen(path, "w");
    CHECK(f);
    fputs(text, f);
    fclose(f);
}
/* Runs check_previous on a log, its output captured. */
static char *previous_note(const char *previous_log, bool *reported) {
    char prev[160], out[160];
    snprintf(prev, sizeof prev, "%s/q2-boy-previous.log", dir);
    snprintf(out, sizeof out, "%s/note.txt", dir);
    write_file(prev, previous_log);
    fflush(stderr);
    int saved = dup(2);
    CHECK(freopen(out, "w", stderr));
    *reported = crash_check_previous(prev);
    fflush(stderr);
    dup2(saved, 2);
    close(saved);
    return slurp(out);
}

int main(void) {
    snprintf(dir, sizeof dir, "/tmp/q2-boy-crash-XXXXXX");
    CHECK(mkdtemp(dir));
    snprintf(log_path, sizeof log_path, "%s/q2-boy.log", dir);

    fflush(NULL);
    pid_t pid = fork();
    CHECK(pid >= 0);
    if (!pid) {
        if (!freopen(log_path, "w", stderr)) _exit(2);
        setvbuf(stderr, NULL, _IOLBF, 0);   /* as main.c sets the log */
        fputs("q2-boy v9.9.9+test, 2026-12-06 12:00:00, engine=interpreter\n", stderr);
        crash_set_context("Game (last loaded): Test Cart.gbc, 1048576 bytes, core Gambatte\n");
        crash_init("v9.9.9+test", &stage, stages, sizeof stages / sizeof stages[0]);
        stage = 4;
        for (int i = 0; i < 1234; ++i) ++crash_frames;
        crash_note_core_log("[Gambatte] test core line\n");
        fault();
        _exit(3);
    }
    int status = 0;
    CHECK(waitpid(pid, &status, 0) == pid);
    /* The default action follows, as in q2-n64: the status names the signal. */
    CHECK(WIFSIGNALED(status) && WTERMSIG(status) == SIGSEGV);
    char crashed[200000];
    snprintf(crashed, sizeof crashed, "%s", slurp(log_path));
    const char *r = crashed;
    CHECK(!strncmp(r, "q2-boy v9.9.9+test, ", 20));
    CHECK(strstr(r, "\nq2-boy: signal 11 (SIGSEGV, invalid memory access) at pc "));
    CHECK(strstr(r, " addr 0x00000010\n"));
    CHECK(strstr(r, "q2-boy: crashed in gameplay, 1234 frames into the game, "));
    CHECK(strstr(r, "version v9.9.9+test\n"));
    CHECK(strstr(r, "q2-boy:   Game (last loaded): Test Cart.gbc, 1048576 bytes, core Gambatte\n"));
    CHECK(strstr(r, "q2-boy:   pc  0x"));
    CHECK(strstr(r, "  crash-report") && strstr(r, "+0x"));   /* the code, resolved to its module */
    CHECK(strstr(r, "q2-boy:   core said: [Gambatte] test core line\n"));
    CHECK(strstr(r, "q2-boy:   map "));

    /* The crashed log above counts as ended: no kill reported. */
    bool reported = true;
    previous_note(crashed, &reported);
    CHECK(!reported);
    previous_note("q2-boy v1.0.0, x\nROM loaded: A.gb (59.7 fps)\nExited cleanly\n", &reported);
    CHECK(!reported);
    previous_note("q2-boy v1.0.0, x\nExited with status 1\n", &reported);
    CHECK(!reported);
    /* Cut off mid-game: a kill, with the game named. */
    const char *note = previous_note("q2-boy v1.0.0, x\nROM loaded: Killed Cart.gb (59.727 fps)\n", &reported);
    CHECK(reported);
    CHECK(strstr(note, "ended without exiting or crashing"));
    CHECK(strstr(note, "playing Killed Cart.gb (59.727 fps)"));
    /* An older version's log says nothing. */
    previous_note("q2-boy 0.4.4, engine=interpreter\n", &reported);
    CHECK(!reported);

    if (getenv("KEEP")) { puts(log_path); return 0; }
    char cmd[128];
    snprintf(cmd, sizeof cmd, "rm -rf '%s'", dir);
    CHECK(!system(cmd));
    puts("PASS: crash lines in the log, default action, killed-run note");
    return 0;
}
