#ifndef SPANK_LO2S_DEBUG_H
#define SPANK_LO2S_DEBUG_H

#include <sys/types.h>

#ifdef LO2S_DEBUG
/* Diagnostics written to the lo2s log; compiled in by `make debug` only. */
void spank_lo2s_debug_log_start(pid_t pid, int argc, char **argv);
void spank_lo2s_debug_log_state(pid_t pid, int waited_seconds);
#else
#define spank_lo2s_debug_log_start(pid, argc, argv) ((void)0)
#define spank_lo2s_debug_log_state(pid, waited_seconds) ((void)0)
#endif

#endif /* SPANK_LO2S_DEBUG_H */
