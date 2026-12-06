#ifndef Q2_BOY_CRASH_H
#define Q2_BOY_CRASH_H
#include <signal.h>
#include <stdbool.h>

/* Installs the fatal-signal reporter and the unclean-exit check. Returns true
 * when the previous session crashed or was killed (a report is waiting in
 * <data_dir>/crashes). launch_stage indexes stage_names. */
bool crash_init(const char *data_dir, const char *version, const volatile sig_atomic_t *launch_stage,
                const char *const *stage_names, unsigned stage_count);
/* The game, core and settings a report should name; resets crash_frames. */
void crash_set_context(const char *format, ...) __attribute__((format(printf, 1, 2)));
/* Rewrites session.lock with the current context. */
void crash_session_update(void);
/* Remember a core log line (kept: the last 16). */
void crash_note_core_log(const char *line);
/* Clean exit: no unclean-exit report on the next launch. */
void crash_session_end(void);
extern volatile unsigned long crash_frames;
#endif
