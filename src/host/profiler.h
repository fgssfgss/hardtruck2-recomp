/* profiler.h - the built-in sampling profiler (profiler.c): HT2_PROFILE=FILE. */
#ifndef HT2_PROFILER_H
#define HT2_PROFILER_H

/* Starts the profiler's thread if $HT2_PROFILE is set; does nothing otherwise.
 * Call before the game starts, from the directory relative paths mean. */
void ht2_profiler_start(void);

#endif
