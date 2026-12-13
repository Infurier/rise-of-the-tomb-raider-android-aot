#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include "../runtime/src/sem_logic.h"
static int32_t old_clamp(int32_t prev,int32_t max,int32_t add){int32_t n=prev+add; if(max && n>max)n=max; return n;}
int main(void){
    int32_t n=123;
    /* Device hang reproduced: initial 0, max -1, first +1 destroyed it. */
    assert(old_clamp(0,-1,1)==-1);
    assert(old_clamp(-1,-1,1)==-1);
    /* Windows behavior: creation rejected; no object can enter that state. */
    assert(!w64_sem_args_valid(0,-1));
    assert(!w64_sem_args_valid(-1,1));
    assert(!w64_sem_args_valid(2,1));
    assert(!w64_sem_args_valid(0,0));
    assert(w64_sem_args_valid(0,2147483647));
    assert(w64_sem_post_next(0,2147483647,1,&n)&&n==1);
    n=123; assert(!w64_sem_post_next(9,10,2,&n)&&n==123); /* too many: unchanged */
    assert(!w64_sem_post_next(2147483647,2147483647,2147483647,&n)); /* no overflow */
    assert(!w64_sem_post_next(0,10,0,&n));
    assert(!w64_sem_post_next(0,10,-1,&n));
    puts("semaphore logic: PASS");
}
