#ifndef Q2_BOY_CRASH_H
#define Q2_BOY_CRASH_H
#include <signal.h>
#include <stdbool.h>

/* Installs the fatal-signal handler: a crash's lines go to stderr (the app's
 * log), then the signal's default action. launch_stage indexes stage_names. */
void crash_init(const char *version, const volatile sig_atomic_t *launch_stage,
                const char *const *stage_names, unsigned stage_count);
/* Lines naming the game, core and settings, one per line; resets crash_frames. */
void crash_set_context(const char *format, ...) __attribute__((format(printf, 1, 2)));
/* Remember a core log line (kept: the last 16). */
void crash_note_core_log(const char *line);
/* Says in the log when the previous run's log shows it was killed. */
bool crash_check_previous(const char *previous_log);
extern volatile unsigned long crash_frames;
#endif
