#include <list.h>
#include <sync.h>
#include <proc.h>
#include <sched.h>
#include <assert.h>

void wakeup_proc(struct proc_struct *proc)
{
    assert(proc->state != PROC_ZOMBIE);
    bool intr_flag;
    local_intr_save(intr_flag);
    {
        if (proc->state != PROC_RUNNABLE)
        {
            proc->state = PROC_RUNNABLE;
            proc->wait_state = 0;
        }
        else
        {
            warn("wakeup runnable process.\n");
        }
    }
    local_intr_restore(intr_flag);
}

//lab4 请补充你在lab4中的代码
// schedule - choose the next runnable process with FIFO/round-robin order
void
schedule(void)
{
    
    list_entry_t *le, *last;
    struct proc_struct *next = NULL;

    bool intr_flag;
    local_intr_save(intr_flag);
    {
        current->need_resched = 0;//既然已经进入调度，这里先把它关上

        //遍历链表，（转换指针）如果有next->state == PROC_RUNNABLE就停止
        // idleproc is not linked in proc_list, so start from the list head.
        last = (current == idleproc) ? &proc_list : &(current->list_link);
        le = last;
        do
        {
            if ((le = list_next(le)) != &proc_list)
            {
                next = le2proc(le, list_link);
                if (next->state == PROC_RUNNABLE)
                {
                    break;
                }
            }
        } while (le != last);

        // If no runnable process exists, always fall back to idleproc.
        if (next == NULL || next->state != PROC_RUNNABLE)
        {
            next = idleproc;
        }
        //到这里选定next
        next->runs++;
        if (next != current)
        {
            proc_run(next);
        }
    }
    local_intr_restore(intr_flag);
}

