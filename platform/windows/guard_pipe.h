// Minis's file deletion guard: the named pipe transport (guard_pipe.c).
#ifndef PLATFORM_WINDOWS_GUARD_PIPE_H
#define PLATFORM_WINDOWS_GUARD_PIPE_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

uint64_t px_guard_now_ms(void);

// Sends `line` to the pipe and reads one line back into `answer`, polling
// `should_abort` every 250 ms. 0 answered, -2 aborted, -1 not reached, no
// answer within `limit_ms`, or a broken answer.
int px_guard_ask(const char *pipe_name, const char *line, char *answer, size_t cap, unsigned limit_ms,
                 bool (*should_abort)(void));

#endif
