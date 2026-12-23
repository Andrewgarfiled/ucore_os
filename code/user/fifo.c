#include <stdio.h>
#include <ulib.h>

#define CHILDREN 3
#define WORK_TIME_MS 300

static void
busy_work(void)
{
    unsigned int start = gettime_msec();
    while (gettime_msec() - start < WORK_TIME_MS)
    {
        // 保持用户态忙等，让调度器决定是否抢占
    }
}

int
main(void)
{
    int pids[CHILDREN];

    cprintf("fifo test start.\n");
    for (int i = 0; i < CHILDREN; i++)
    {
        pids[i] = fork();
        if (pids[i] == 0)
        {
            cprintf("child %d start.\n", i);
            busy_work();
            cprintf("child %d done.\n", i);
            exit(0);
        }
        assert(pids[i] > 0);
    }

    for (int i = 0; i < CHILDREN; i++)
    {
        assert(wait() == 0);
    }

    cprintf("fifo pass.\n");
    return 0;
}
