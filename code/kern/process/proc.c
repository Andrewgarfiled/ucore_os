#include <proc.h>
#include <kmalloc.h>
#include <string.h>
#include <sync.h>
#include <pmm.h>
#include <error.h>
#include <sched.h>
#include <elf.h>
#include <vmm.h>
#include <trap.h>
#include <stdio.h>
#include <stdlib.h>
#include <assert.h>
#include <unistd.h>

/* ------------- process/thread mechanism design&implementation -------------
(an simplified Linux process/thread mechanism )
introduction:
  ucore implements a simple process/thread mechanism. process contains the independent memory sapce, at least one threads
for execution, the kernel data(for management), processor state (for context switch), files(in lab6), etc. ucore needs to
manage all these details efficiently. In ucore, a thread is just a special kind of process(share process's memory).
------------------------------
process state       :     meaning               -- reason
    PROC_UNINIT     :   uninitialized           -- alloc_proc
    PROC_SLEEPING   :   sleeping                -- try_free_pages, do_wait, do_sleep
    PROC_RUNNABLE   :   runnable(maybe running) -- proc_init, wakeup_proc,
    PROC_ZOMBIE     :   almost dead             -- do_exit

-----------------------------
process state changing:

  alloc_proc                                 RUNNING
      +                                   +--<----<--+
      +                                   + proc_run +
      V                                   +-->---->--+
PROC_UNINIT -- proc_init/wakeup_proc --> PROC_RUNNABLE -- try_free_pages/do_wait/do_sleep --> PROC_SLEEPING --
                                           A      +                                                           +
                                           |      +--- do_exit --> PROC_ZOMBIE                                +
                                           +                                                                  +
                                           -----------------------wakeup_proc----------------------------------
-----------------------------
process relations
parent:           proc->parent  (proc is children)
children:         proc->cptr    (proc is parent)
older sibling:    proc->optr    (proc is younger sibling)
younger sibling:  proc->yptr    (proc is older sibling)
-----------------------------
related syscall for process:
SYS_exit        : process exit,                           -->do_exit
SYS_fork        : create child process, dup mm            -->do_fork-->wakeup_proc
SYS_wait        : wait process                            -->do_wait
SYS_exec        : after fork, process execute a program   -->load a program and refresh the mm
SYS_clone       : create child thread                     -->do_fork-->wakeup_proc
SYS_yield       : process flag itself need resecheduling, -- proc->need_sched=1, then scheduler will rescheule this process
SYS_sleep       : process sleep                           -->do_sleep
SYS_kill        : kill process                            -->do_kill-->proc->flags |= PF_EXITING
                                                                 -->wakeup_proc-->do_wait-->do_exit
SYS_getpid      : get the process's pid

*/

// the process set's list
list_entry_t proc_list;

#define HASH_SHIFT 10
#define HASH_LIST_SIZE (1 << HASH_SHIFT)
#define pid_hashfn(x) (hash32(x, HASH_SHIFT))

// has list for process set based on pid
static list_entry_t hash_list[HASH_LIST_SIZE];

// idle proc
struct proc_struct *idleproc = NULL;
// init proc
struct proc_struct *initproc = NULL;
// current proc
struct proc_struct *current = NULL;

static int nr_process = 0;

void kernel_thread_entry(void);
void forkrets(struct trapframe *tf);
void switch_to(struct context *from, struct context *to);

//lab6 function1-1 2411966 update alloc_proc
// alloc_proc - allocate and initialize a proc_struct
static struct proc_struct *
alloc_proc(void)
{
    struct proc_struct *proc = kmalloc(sizeof(struct proc_struct));
    if (proc != NULL)
    {
        proc->state = PROC_UNINIT;
        proc->pid = -1;
        proc->runs = 0;
        proc->kstack = 0;
        proc->need_resched = 0;
        proc->parent = NULL;
        proc->mm = NULL;
        memset(&(proc->context), 0, sizeof(struct context));
        proc->tf = NULL;
        proc->pgdir = boot_pgdir_pa;
        proc->flags = 0;
        memset(proc->name, 0, sizeof(proc->name));
        list_init(&(proc->list_link));
        list_init(&(proc->hash_link));

        // ---- lab5 新增字段：进程退出/等待 与 进程树关系 ----
        proc->exit_code = 0;   // 退出码，由 do_exit 填写，do_wait 取走
        proc->wait_state = 0;  // 等待原因（如 WT_CHILD），0 表示不在等待
        proc->cptr = NULL;     // 第一个子进程
        proc->optr = NULL;     // 上一个兄弟
        proc->yptr = NULL;     // 下一个兄弟

        // ---- lab6 新增字段：运行队列与 Stride 调度参数 ----
        proc->rq = NULL;
        list_init(&(proc->run_link));
        proc->time_slice = 0;
        skew_heap_init(&(proc->lab6_run_pool));
        proc->lab6_stride = 0;
        proc->lab6_priority = 1;
    }
    return proc;
}

//lab5 function2 2411966 update alloc_proc
// 前置声明：init_main 在 user_main 定义之前就要用到它
static int user_main(void *arg);


// set_proc_name - set the name of proc
char *
set_proc_name(struct proc_struct *proc, const char *name)
{
    memset(proc->name, 0, sizeof(proc->name));
    return memcpy(proc->name, name, PROC_NAME_LEN);
}

// get_proc_name - get the name of proc
char *
get_proc_name(struct proc_struct *proc)
{
    static char name[PROC_NAME_LEN + 1];
    memset(name, 0, sizeof(name));
    return memcpy(name, proc->name, PROC_NAME_LEN);
}

// set_links - set the relation links of process
static void
set_links(struct proc_struct *proc)
{
    list_add(&proc_list, &(proc->list_link));
    proc->yptr = NULL;
    if ((proc->optr = proc->parent->cptr) != NULL)
    {
        proc->optr->yptr = proc;
    }
    proc->parent->cptr = proc;
    nr_process++;
}

// remove_links - clean the relation links of process
static void
remove_links(struct proc_struct *proc)
{
    list_del(&(proc->list_link));
    if (proc->optr != NULL)
    {
        proc->optr->yptr = proc->yptr;
    }
    if (proc->yptr != NULL)
    {
        proc->yptr->optr = proc->optr;
    }
    else
    {
        proc->parent->cptr = proc->optr;
    }
    nr_process--;
}

// get_pid - alloc a unique pid for process
static int
get_pid(void)
{
    static_assert(MAX_PID > MAX_PROCESS);
    struct proc_struct *proc;
    list_entry_t *list = &proc_list, *le;
    static int next_safe = MAX_PID, last_pid = MAX_PID;
    if (++last_pid >= MAX_PID)
    {
        last_pid = 1;
        goto inside;
    }
    if (last_pid >= next_safe)
    {
    inside:
        next_safe = MAX_PID;
    repeat:
        le = list;
        while ((le = list_next(le)) != list)
        {
            proc = le2proc(le, list_link);
            if (proc->pid == last_pid)
            {
                if (++last_pid >= next_safe)
                {
                    if (last_pid >= MAX_PID)
                    {
                        last_pid = 1;
                    }
                    next_safe = MAX_PID;
                    goto repeat;
                }
            }
            else if (proc->pid > last_pid && next_safe > proc->pid)
            {
                next_safe = proc->pid;
            }
        }
    }
    return last_pid;
}






// forkret -- the first kernel entry point of a new thread/process
// NOTE: the addr of forkret is setted in copy_thread function
//       after switch_to, the current proc will execute here.
static void
forkret(void)
{
    forkrets(current->tf);
}

// hash_proc - add proc into proc hash_list
static void
hash_proc(struct proc_struct *proc)
{
    list_add(hash_list + pid_hashfn(proc->pid), &(proc->hash_link));
}

// unhash_proc - delete proc from proc hash_list
static void
unhash_proc(struct proc_struct *proc)
{
    list_del(&(proc->hash_link));
}

// find_proc - find proc frome proc hash_list according to pid
struct proc_struct *
find_proc(int pid)
{
    if (0 < pid && pid < MAX_PID)
    {
        list_entry_t *list = hash_list + pid_hashfn(pid), *le = list;
        while ((le = list_next(le)) != list)
        {
            struct proc_struct *proc = le2proc(le, hash_link);
            if (proc->pid == pid)
            {
                return proc;
            }
        }
    }
    return NULL;
}

//lab5 function2 2411966 update kernel_thread

//lab4代码 lab5中【需要修改】
// kernel_thread - create a kernel thread running fn(arg)
int
kernel_thread(int (*fn)(void *), void *arg, uint32_t clone_flags)
{
    struct trapframe tf;
    memset(&tf, 0, sizeof(struct trapframe));

    // kernel_thread_entry uses s0 as the function and s1 as its argument.
    tf.gpr.s0 = (uintptr_t)fn;
    tf.gpr.s1 = (uintptr_t)arg;
    tf.epc = (uintptr_t)kernel_thread_entry;
    tf.status = (read_csr(sstatus) & ~SSTATUS_SIE) |
                SSTATUS_SPP | SSTATUS_SPIE;

    return do_fork(clone_flags, 0, &tf);
}


// setup_kstack - alloc pages with size KSTACKPAGE as process kernel stack
static int
setup_kstack(struct proc_struct *proc)
{
    struct Page *page = alloc_pages(KSTACKPAGE);
    if (page != NULL)
    {
        proc->kstack = (uintptr_t)page2kva(page);
        return 0;
    }
    return -E_NO_MEM;
}

// put_kstack - free the memory space of process kernel stack
static void
put_kstack(struct proc_struct *proc)
{
    free_pages(kva2page((void *)(proc->kstack)), KSTACKPAGE);
}

// setup_pgdir - alloc one page as PDT
static int
setup_pgdir(struct mm_struct *mm)
{
    struct Page *page;
    if ((page = alloc_page()) == NULL)
    {
        return -E_NO_MEM;
    }
    pde_t *pgdir = page2kva(page);
    memcpy(pgdir, boot_pgdir_va, PGSIZE);

    mm->pgdir = pgdir;
    return 0;
}

// put_pgdir - free the memory space of PDT
static void
put_pgdir(struct mm_struct *mm)
{
    free_page(kva2page(mm->pgdir));
}

//lab5 function3 2411966 update copy_mm

// copy_mm - 为新进程准备地址空间
//   current 是内核线程（oldmm == NULL）      → 新进程也没有用户地址空间
//   clone_flags & CLONE_VM（线程）           → 共享父进程的 mm，引用计数 +1
//   普通 fork                               → 新建 mm，逐页复制父进程地址空间
static int
copy_mm(uint32_t clone_flags, struct proc_struct *proc)
{
    struct mm_struct *mm, *oldmm = current->mm;

    // 父进程是内核线程：子进程也不带用户地址空间
    if (oldmm == NULL)
    {
        return 0;
    }

    // 共享地址空间（线程）：不复制，只加引用计数
    if (clone_flags & CLONE_VM)
    {
        mm = oldmm;
        goto good_mm;
    }

    // 普通 fork：新建 mm + 新页目录 + 复制 vma 和页内容
    int ret = -E_NO_MEM;
    if ((mm = mm_create()) == NULL)
    {
        goto bad_mm;
    }
    if (setup_pgdir(mm) != 0)
    {
        goto bad_pgdir_cleanup_mm;
    }

    lock_mm(oldmm);
    {
        ret = dup_mmap(mm, oldmm);
    }
    unlock_mm(oldmm);

    if (ret != 0)
    {
        goto bad_dup_cleanup_mmap;
    }

good_mm:
    mm_count_inc(mm);
    proc->mm = mm;
    proc->pgdir = PADDR(mm->pgdir);
    return 0;

bad_dup_cleanup_mmap:
    exit_mmap(mm);
    put_pgdir(mm);
bad_pgdir_cleanup_mm:
    mm_destroy(mm);
bad_mm:
    return ret;
}

//lab4代码 lab5中【需要修改】
// copy_thread - copy the trapframe and prepare the first switch context
static void
copy_thread(struct proc_struct *proc, uintptr_t esp, struct trapframe *tf)
{
    proc->tf = (struct trapframe *)(proc->kstack + KSTACKSIZE) - 1;
    *(proc->tf) = *tf;
    proc->tf->gpr.a0 = 0;
    proc->tf->gpr.sp = (esp == 0) ? (uintptr_t)proc->tf : esp;
    proc->context.ra = (uintptr_t)forkret;
    proc->context.sp = (uintptr_t)proc->tf;
}



//lab5 function2 2410959


//lab5 function3 2410959
// 前置声明：do_execve 要调用 load_icode
static int load_icode(unsigned char *binary, size_t size);

// do_execve - 把当前进程的映像替换成 binary 指向的新程序
// 顺序很重要：先回收旧地址空间，再装载新程序，避免旧 mm 残留。
int
do_execve(const char *name, size_t len, unsigned char *binary, size_t size)
{
    struct mm_struct *mm = current->mm;

    if (mm != NULL)
    {
        // 先切回内核页目录，再拆掉旧的用户地址空间
        lsatp(boot_pgdir_pa);

        // 引用计数减到 0 时才真正释放（共享 mm 的线程不受影响）
        if (mm_count_dec(mm) == 0)
        {
            exit_mmap(mm);   // 解除所有 vma 的页映射并释放页表
            put_pgdir(mm);   // 释放页目录本身
            mm_destroy(mm);  // 释放 mm 和 vma 结构
        }
        current->mm = NULL;
    }

    int ret;
    if ((ret = load_icode(binary, size)) != 0)
    {
        goto execve_exit;
    }

    // 更新进程名
    memset(current->name, 0, sizeof(current->name));
    if (len > PROC_NAME_LEN)
    {
        len = PROC_NAME_LEN;
    }
    memcpy(current->name, name, len);

    return 0;

execve_exit:
    do_exit(ret);
    panic("do_execve: already exit, ret = %d.\n", ret);
}

//lab5 function4 2410959
// load_icode - 解析 ELF，把程序装进当前进程的新地址空间
// 步骤：新建 mm → 新建页目录 → 装各 LOAD 段 → 建用户栈 → 设 trapframe
static int
load_icode(unsigned char *binary, size_t size)
{
    if (current->mm != NULL)
    {
        panic("load_icode: current->mm must be empty.\n");
    }

    int ret = -E_NO_MEM;
    struct mm_struct *mm;
    struct Page *page;

    // (1) 为当前进程新建一个 mm
    if ((mm = mm_create()) == NULL)
    {
        goto bad_mm;
    }

    // (2) 新建页目录，内容拷贝自 boot_pgdir（保留内核态那段映射）
    if (setup_pgdir(mm) != 0)
    {
        goto bad_pgdir_cleanup_mm;
    }

    // (3) 校验 ELF 头
    struct elfhdr *elf = (struct elfhdr *)binary;
    if (elf->e_magic != ELF_MAGIC)
    {
        ret = -E_INVAL_ELF;
        goto bad_elf_cleanup_pgdir;
    }

    // (4) 逐个装载 LOAD 段
    struct proghdr *ph = (struct proghdr *)(binary + elf->e_phoff);
    for (uint32_t i = 0; i < elf->e_phnum; i++, ph++)
    {
        if (ph->p_type != ELF_PT_LOAD)
        {
            continue;
        }
        if (ph->p_filesz > ph->p_memsz)
        {
            ret = -E_INVAL_ELF;
            goto bad_cleanup_mmap;
        }
        if (ph->p_offset + ph->p_filesz > size)
        {
            // 段越出镜像范围，说明 ELF 不合法
            ret = -E_INVAL_ELF;
            goto bad_cleanup_mmap;
        }
        if (ph->p_memsz == 0)
        {
            continue;
        }

        // ELF 的 p_flags 翻译成 ucore 的 VM_*
        uint32_t vm_flags = 0;
        if (ph->p_flags & ELF_PF_X)
        {
            vm_flags |= VM_EXEC;
        }
        if (ph->p_flags & ELF_PF_W)
        {
            vm_flags |= VM_WRITE;
        }
        if (ph->p_flags & ELF_PF_R)
        {
            vm_flags |= VM_READ;
        }
        // 可写段必须也可读
        if (vm_flags & VM_WRITE)
        {
            vm_flags |= VM_READ;
        }

        // 登记这一段虚拟内存区间
        if ((ret = mm_map(mm, ph->p_va, ph->p_memsz, vm_flags, NULL)) != 0)
        {
            goto bad_cleanup_mmap;
        }

        // VM_* 翻译成页表项权限
        uint32_t perm = PTE_U;
        if (vm_flags & VM_READ)
        {
            perm |= PTE_R;
        }
        if (vm_flags & VM_WRITE)
        {
            perm |= PTE_W;
        }
        if (vm_flags & VM_EXEC)
        {
            perm |= PTE_X;
        }

        // 逐页分配、清零、再把文件内容拷进去
        // 段内文件内容区间：[p_va, p_va + p_filesz)
        // 段内总区间：      [p_va, p_va + p_memsz)，多出来的部分是 BSS，保持为 0
        uintptr_t seg_start = ph->p_va;
        uintptr_t seg_end = seg_start + ph->p_memsz;
        uintptr_t file_end = seg_start + ph->p_filesz;

        for (uintptr_t addr = ROUNDDOWN(seg_start, PGSIZE); addr < seg_end; addr += PGSIZE)
        {
            if ((page = pgdir_alloc_page(mm->pgdir, addr, perm)) == NULL)
            {
                ret = -E_NO_MEM;
                goto bad_cleanup_mmap;
            }

            void *kva = page2kva(page);
            // 先整页清零，保证 BSS 部分（以及页尾空闲部分）是 0
            memset(kva, 0, PGSIZE);

            // 计算本页与文件内容区间的交集
            uintptr_t copy_begin = addr;
            if (copy_begin < seg_start)
            {
                copy_begin = seg_start;
            }
            uintptr_t copy_end = addr + PGSIZE;
            if (copy_end > file_end)
            {
                copy_end = file_end;
            }

            if (copy_begin < copy_end)
            {
                memcpy((char *)kva + (copy_begin - addr),
                       binary + ph->p_offset + (copy_begin - seg_start),
                       copy_end - copy_begin);
            }
        }
    }

    // (5) 建立用户栈：[USTACKTOP - USTACKSIZE, USTACKTOP)
    uintptr_t ustack_bottom = USTACKTOP - USTACKSIZE;
    if ((ret = mm_map(mm, ustack_bottom, USTACKSIZE,
                      VM_READ | VM_WRITE | VM_STACK, NULL)) != 0)
    {
        goto bad_cleanup_mmap;
    }

    for (uintptr_t addr = ustack_bottom; addr < USTACKTOP; addr += PGSIZE)
    {
        if ((page = pgdir_alloc_page(mm->pgdir, addr, PTE_U | PTE_R | PTE_W)) == NULL)
        {
            ret = -E_NO_MEM;
            goto bad_cleanup_mmap;
        }
    }

    // (6) 把新地址空间挂到当前进程上，并切换到新页表
    // mm_create 把引用计数初始化为 0，这里当前进程正式持有它，必须 +1，
    // 否则 do_exit 里 mm_count_dec(mm) 会变成 -1，永远不会释放这段地址空间
    mm_count_inc(mm);
    current->mm = mm;
    current->pgdir = PADDR(mm->pgdir);
    lsatp(PADDR(mm->pgdir));

    // (7) 设置 trapframe：入口、用户栈顶、特权级
    //     这三个值是 sret 能正确落到 U 态且从程序入口开始执行的前提
    struct trapframe *tf = current->tf;
    memset(tf, 0, sizeof(struct trapframe));
    tf->epc = elf->e_entry;                                  // 从 ELF 入口开始执行
    tf->gpr.sp = USTACKTOP;                                  // 用户栈顶
    tf->status = (read_csr(sstatus) & ~SSTATUS_SPP & ~SSTATUS_SIE) | SSTATUS_SPIE;
    //             ↑ 清 SPP → sret 返回 U 态；置 SPIE → 返回用户态后开中断

    ret = 0;
    return ret;

bad_cleanup_mmap:
    exit_mmap(mm);
bad_elf_cleanup_pgdir:
    put_pgdir(mm);
bad_pgdir_cleanup_mm:
    mm_destroy(mm);
bad_mm:
    return ret;
}


//lab4代码 lab5中【需要修改】
// do_fork - create a new process/thread and make it runnable
int
do_fork(uint32_t clone_flags, uintptr_t stack, struct trapframe *tf)
{
    int ret = -E_NO_FREE_PROC;
    struct proc_struct *proc;
    bool intr_flag;

    if (nr_process >= MAX_PROCESS)
    {
        goto fork_out;
    }

    ret = -E_NO_MEM;
    if ((proc = alloc_proc()) == NULL)
    {
        goto fork_out;
    }

    proc->parent = current;

    if (setup_kstack(proc) != 0)
    {
        goto bad_fork_cleanup_proc;
    }
    if (copy_mm(clone_flags, proc) != 0)
    {
        goto bad_fork_cleanup_kstack;
    }

    copy_thread(proc, stack, tf);

    local_intr_save(intr_flag);
    {
        proc->pid = get_pid();
        hash_proc(proc);
        // set_links 负责挂进 proc_list 并维护父子/兄弟关系，内部会 nr_process++
        set_links(proc);
    }
    local_intr_restore(intr_flag);

    wakeup_proc(proc);
    ret = proc->pid;

fork_out:
    return ret;

bad_fork_cleanup_kstack:
    put_kstack(proc);
bad_fork_cleanup_proc:
    kfree(proc);
    goto fork_out;
}

//lab4代码 lab5中【需要修改】
// do_wait - 等待子进程退出并回收它
//   pid == 0 : 等任意一个子进程
//   pid >  0 : 等指定 pid 的子进程
//   code_store: 退出码写回地址，NULL 表示不关心
// 返回值：0 表示成功回收了一个子进程；-E_BAD_PROC 表示没有可等的子进程
int
do_wait(int pid, int *code_store)
{
    struct mm_struct *mm = current->mm;
    if (code_store != NULL)
    {
        // 用户指针不可信，先检查它确实指向本进程可写的合法内存
        if (!user_mem_check(mm, (uintptr_t)code_store, sizeof(int), 1))
        {
            return -E_INVAL;
        }
    }

    struct proc_struct *proc;
    bool intr_flag, haskid;

repeat:
    haskid = 0;

    if (pid != 0)
    {
        // 等指定 pid 的子进程
        proc = find_proc(pid);
        if (proc != NULL && proc->parent == current)
        {
            haskid = 1;
            if (proc->state == PROC_ZOMBIE)
            {
                goto found;
            }
        }
    }
    else
    {
        // 等任意一个子进程
        list_entry_t *le = &proc_list;
        while ((le = list_next(le)) != &proc_list)
        {
            proc = le2proc(le, list_link);
            if (proc->parent == current)
            {
                haskid = 1;
                if (proc->state == PROC_ZOMBIE)
                {
                    goto found;
                }
            }
        }
    }

    if (haskid)
    {
        // 有子进程但都还没退出：睡下，等子进程退出时由 wakeup_proc 唤醒
        current->state = PROC_SLEEPING;
        current->wait_state = WT_CHILD;
        schedule();

        if (current->flags & PF_EXITING)
        {
            // 等待期间自己被 kill 了，直接走退出流程
            do_exit(-E_KILLED);
        }
        goto repeat;
    }

    // 一个子进程都没有
    return -E_BAD_PROC;

found:
    if (proc == idleproc || proc == initproc)
    {
        panic("wait idleproc or initproc.\n");
    }

    // 退出码交给父进程
    if (code_store != NULL)
    {
        *code_store = proc->exit_code;
    }

    // 从哈希表和进程链表里摘掉，父子/兄弟关系一并清理
    local_intr_save(intr_flag);
    {
        unhash_proc(proc);
        remove_links(proc);
    }
    local_intr_restore(intr_flag);

    // 回收内核栈和进程控制块（用户地址空间在 do_exit 里已经释放）
    put_kstack(proc);
    kfree(proc);

    return 0;
}

// do_exit - called by sys_exit
// 分两段处理：
//   1) 自己能处理的部分：释放用户地址空间、置僵尸态、记录退出码
//   2) 交给别人的部分：唤醒父进程、把子进程过继给 initproc、最后让出 CPU
// 内核栈和 proc_struct 不能自己释放（还在用），由父进程的 do_wait 回收。
int do_exit(int error_code)
{
    if (current == idleproc)
    {
        panic("idleproc exit.\n");
    }
    if (current == initproc)
    {
        panic("initproc exit.\n");
    }

    // (1) 回收用户地址空间和页表
    struct mm_struct *mm = current->mm;
    if (mm != NULL)
    {
        // 先切回内核页目录，再拆当前页表
        lsatp(boot_pgdir_pa);
        if (mm_count_dec(mm) == 0)
        {
            exit_mmap(mm);
            put_pgdir(mm);
            mm_destroy(mm);
        }
        current->mm = NULL;
    }

    // (2) 变成僵尸态，记录退出码，等父进程回收
    current->state = PROC_ZOMBIE;
    current->exit_code = error_code;

    bool intr_flag;
    struct proc_struct *proc;
    local_intr_save(intr_flag);
    {
        // (3) 父进程如果正在等我，唤醒它
        proc = current->parent;
        if (proc != NULL && proc->wait_state == WT_CHILD)
        {
            wakeup_proc(proc);
        }

        // (4) 我的子进程不能变成孤儿，全部过继给 initproc
        while (current->cptr != NULL)
        {
            proc = current->cptr;
            current->cptr = proc->optr;   // 从我的子进程链上摘下

            proc->yptr = NULL;
            if ((proc->optr = initproc->cptr) != NULL)
            {
                initproc->cptr->yptr = proc;
            }
            proc->parent = initproc;
            initproc->cptr = proc;

            // 如果它已经是僵尸，得再唤醒 initproc 去收尸
            if (proc->state == PROC_ZOMBIE)
            {
                if (initproc->wait_state == WT_CHILD)
                {
                    wakeup_proc(initproc);
                }
            }
        }
    }
    local_intr_restore(intr_flag);

    // (5) 僵尸态不能再运行，立刻让出 CPU
    schedule();

    panic("do_exit will not return!! %d.\n", error_code);
}

// do_yield - 主动让出 CPU：只是打个"需要重新调度"的标记
int do_yield(void)
{
    current->need_resched = 1;
    return 0;
}

// do_kill - 给目标进程打上退出标记，让它在合适的时机进入 do_exit
int do_kill(int pid)
{
    if (pid <= 0)
    {
        return -E_INVAL;
    }

    struct proc_struct *proc;
    if ((proc = find_proc(pid)) != NULL)
    {
        if (!(proc->flags & PF_EXITING))
        {
            proc->flags |= PF_EXITING;
            // 如果它正处在可被打断的等待中，立刻唤醒它去处理退出
            if (proc->wait_state & WT_INTERRUPTED)
            {
                wakeup_proc(proc);
            }
        }
        return 0;
    }
    return -E_BAD_PROC;
}

// init_main - the second kernel thread used to create user_main kernel threads
// 启动阶段收尾控制点：造出 user_main 内核线程，再一直 do_wait 等用户进程退出。
static int
init_main(void *arg)
{
    // 记录内存基线：所有用户进程退出后，物理页和 kmalloc 占用应回到这个值
    size_t nr_free_pages_store = nr_free_pages();
    size_t kernel_allocated_store = kallocated();
    size_t slob_pages_store = slob_nr_pages();

    // 标准流程：创建一个内核线程，入口是 user_main
    int pid = kernel_thread(user_main, arg, 0);
    if (pid <= 0)
    {
        panic("create user_main failed.\n");
    }

    // 反复等待子进程以及所有后代退出（一次 do_wait 只回收一个僵尸）
    while (do_wait(0, NULL) == 0)
    {
        schedule();
    }

    cprintf("all user-mode processes have quit.\n");
    // 用户进程占用的物理页必须全部归还。
    // SLOB 会把用过的 order-0 页留在自己的 arena 里不还给页分配器
    // （forktest 同时存在 33 个进程，proc_struct/mm_struct/vma 会多占几页），
    // 所以把 arena 的增长量加回来再比较，才是真正的"进程有没有漏页"。
    assert(nr_free_pages() + (slob_nr_pages() - slob_pages_store) == nr_free_pages_store);
    assert(kernel_allocated_store == kallocated());
    cprintf("init check memory pass.\n");

    // 作为启动收尾控制点继续存活：直接 return 会让 kernel_thread_entry 调用
    // do_exit，而 do_exit 明确禁止 initproc 退出，所以这里睡下去不再参与调度。
    while (1)
    {
        current->state = PROC_SLEEPING;
        schedule();
    }
}

#define __KERNEL_EXECVE(name, binary, size) ({           \
    cprintf("kernel_execve: pid = %d, name = \"%s\".\n", \
            current->pid, name);                         \
    kernel_execve(name, binary, (size_t)(size));         \
})

#define KERNEL_EXECVE(x) ({                                    \
    extern unsigned char _binary_obj___user_##x##_out_start[], \
        _binary_obj___user_##x##_out_size[];                   \
    __KERNEL_EXECVE(#x, _binary_obj___user_##x##_out_start,    \
                    _binary_obj___user_##x##_out_size);        \
})

#define __KERNEL_EXECVE2(x, xstart, xsize) ({   \
    extern unsigned char xstart[], xsize[];     \
    __KERNEL_EXECVE(#x, xstart, (size_t)xsize); \
})

#define KERNEL_EXECVE2(x, xstart, xsize) __KERNEL_EXECVE2(x, xstart, xsize)


//lab5 function2 2411966
// kernel_execve - 内核线程调用的 exec，把自己换成用户进程
// 注意：不能只调 do_execve，那样只完成了内存/映像准备，CPU 仍在 S 态；
// 必须再走 trap 返回路径，靠 sret 落到 U 态。
static int
kernel_execve(const char *name, unsigned char *binary, size_t size)
{
    int ret, len = strlen(name);

    ret = do_execve(name, len, binary, size);
    if (ret != 0)
    {
        return ret;
    }

    // do_execve 已经把 current->tf 配成"用户态入口 + 用户栈 + SPP=0"，
    // forkrets 做的事就是 sp = tf; j __trapret;
    // 等价于手工构造 trapframe 后主动跳转，复用通用返回路径。
    forkrets(current->tf);

    return ret;
}

//lab5 function2 2411966
// user_main - 过渡内核线程：选中镜像里的用户程序，把自己 execve 成用户进程
static int
user_main(void *arg)
{
#ifdef TEST
    KERNEL_EXECVE2(TEST, TESTSTART, TESTSIZE);
#else
    KERNEL_EXECVE(exit);
#endif
    // kernel_execve 成功会 sret 到用户态，不会返回；
    // 能走到这里说明装载失败。
    panic("user_main execve failed.\n");
}

// For lab6, set the process's priority (bigger value will get more CPU time)
void
lab6_set_priority(uint32_t priority)
{
    cprintf("set priority to %d\n", priority);
    if (priority == 0)
    {
        current->lab6_priority = 1;
    }
    else
    {
        current->lab6_priority = priority;
    }
}



// proc_init - initialize the process table and create idleproc/initproc
void
proc_init(void)
{
    int i;

    list_init(&proc_list);
    for (i = 0; i < HASH_LIST_SIZE; i++)
    {
        list_init(hash_list + i);
    }
    //【一、拿到idleproc指针，此时是个空的，然后接下来开始往里面填idleproc所需的东西
    if ((idleproc = alloc_proc()) == NULL)
    {
        panic("cannot alloc idleproc");
    }

    idleproc->pid = 0;
    idleproc->state = PROC_RUNNABLE;
    idleproc->kstack = (uintptr_t)bootstack;
    idleproc->need_resched = 1;
    set_proc_name(idleproc, "idle");
    nr_process++;

    current = idleproc;//这句是一个注册，标注了后续正式开始执行进程时的入口
    //结束初始idleproc 】

    //开始造initproc 这里的initproc就是在kernel_thread中创建的进程，
    
    int pid = kernel_thread(init_main, "Hello world!!", 0);
    if (pid <= 0)
    {
        panic("create init_main failed");
    }

    initproc = find_proc(pid);
    set_proc_name(initproc, "init");

    assert(idleproc != NULL && idleproc->pid == 0);
    assert(initproc != NULL && initproc->pid == 1);
}

// cpu_idle - idle loop; give up the CPU whenever rescheduling is requested
void
cpu_idle(void)
{
    while (1)
    {
        if (current->need_resched)   //进入这里的时候，去检查current是不是需要调度的
        {
            schedule();
        }
    }
}

// proc_run - switch the current process and address space
void
proc_run(struct proc_struct *proc)
{
    if (proc != current)
    {
        bool intr_flag;
        struct proc_struct *prev = current;
        struct proc_struct *next = proc;

        local_intr_save(intr_flag);
        {
            current = proc;
            write_csr(satp,
                      0x8000000000000000 |
                      (next->pgdir >> RISCV_PGSHIFT));
            flush_tlb();
            switch_to(&(prev->context), &(next->context));
        }
        local_intr_restore(intr_flag);
    }
}
