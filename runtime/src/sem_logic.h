#ifndef W64_SEM_LOGIC_H
#define W64_SEM_LOGIC_H
#include <stdint.h>
/* Windows semaphore contract: maximum > 0 and 0 <= initial <= maximum.
 * ROTTR's job queue constructor (exe 0x14035d7d0) hard-codes
 * CreateSemaphoreW(NULL, 0, -1, NULL) and stores the result unchecked.
 * Windows rejects that call, so the queue handle is NULL, its INFINITE
 * wait fails immediately and the guest rescans the ready flags. Accepting
 * max=-1 here and clamping posts to max made count=-1 forever. */
static inline int w64_sem_args_valid(int32_t initial, int32_t max)
{
    return max > 0 && initial >= 0 && initial <= max;
}
/* ReleaseSemaphore is all-or-nothing: exceeding max leaves count unchanged
 * (ERROR_TOO_MANY_POSTS), it never clamps. Comparison form avoids overflow. */
static inline int w64_sem_post_next(int32_t prev, int32_t max, int32_t add, int32_t *next)
{
    if (!w64_sem_args_valid(prev, max) || add <= 0 || add > max - prev) return 0;
    *next = prev + add;
    return 1;
}
#endif
