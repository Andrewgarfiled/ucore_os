#include <unistd.h>
#include <proc.h>
#include <syscall.h>
#include <trap.h>
#include <stdio.h>
#include <pmm.h>
#include <assert.h>
#include <error.h>


// 必须写在 syscalls[] 表之前，因为表要引用这些函数指针
static int sys_exit(uint64_t arg[]);
static int sys_fork(uint64_t arg[]);
static int sys_wait(uint64_t arg[]);
static int sys_exec(uint64_t arg[]);
static int sys_yield(uint64_t arg[]);
static int sys_kill(uint64_t arg[]);
static int sys_getpid(uint64_t arg[]);
static int sys_putc(uint64_t arg[]);
static int sys_pgdir(uint64_t arg[]);

static int (*syscalls[])(uint64_t arg[]) = {
    [SYS_exit]              sys_exit,
    [SYS_fork]              sys_fork,
    [SYS_wait]              sys_wait,
    [SYS_exec]              sys_exec,
    [SYS_yield]             sys_yield,
    [SYS_kill]              sys_kill,
    [SYS_getpid]            sys_getpid,
    [SYS_putc]              sys_putc,
    [SYS_pgdir]             sys_pgdir,
};

#define NUM_SYSCALLS        ((sizeof(syscalls)) / (sizeof(syscalls[0])))

//lab5 function1 2410959
void syscall(void)
{
    // trap() 在陷入时已经把本次的 trapframe 挂到 current->tf 上了
    struct trapframe *tf = current->tf;

    // a0 里放的是系统调用号，正好是 syscalls[] 的下标
    uint64_t num = tf->gpr.a0;
    int ret;

    if (num > 0 && num < NUM_SYSCALLS && syscalls[num] != NULL)
    {
        // a1..a5 在 pushregs 中连续排列，&tf->gpr.a1 可直接当参数数组用
        ret = syscalls[num]((uint64_t *)&tf->gpr.a1);
    }
    else
    {
        cprintf("unknown syscall %d\n", (int)num);
        ret = -E_INVAL;
    }

    // 返回值写回 a0，用户态的 "sd a0, ret" 从这里取值
    tf->gpr.a0 = ret;
}

// sys_exit - 进程退出，arg[0] 为退出码
static int
sys_exit(uint64_t arg[])
{
    return do_exit((int)arg[0]);
}

// sys_fork - 复制当前进程，返回子进程 pid
// do_fork 需要 (clone_flags, stack, tf)：
//   - 子进程的栈顶沿用父进程陷入时的用户栈指针
//   - tf 就是当前陷入保存的 trapframe，子进程会从它恢复上下文
static int
sys_fork(uint64_t arg[])
{
    struct trapframe *tf = current->tf;
    uintptr_t stack = tf->gpr.sp;
    return do_fork(0, stack, tf);
}

// sys_wait - 等待子进程，arg[0] 为 pid（0 表示任意子进程），arg[1] 为退出码存放地址
static int
sys_wait(uint64_t arg[])
{
    int pid = (int)arg[0];
    int *code_store = (int *)arg[1];
    return do_wait(pid, code_store);
}

// sys_exec - 程序替换，分发到 do_execve
// lab5 阶段用户态无 sys_exec 封装，内核用 kernel_execve 直接启动用户程序
static int
sys_exec(uint64_t arg[])
{
    return do_execve((const char *)arg[0], (size_t)arg[1],
                     (unsigned char *)arg[2], (size_t)arg[3]);
}

// sys_yield - 主动让出 CPU
static int
sys_yield(uint64_t arg[])
{
    return do_yield();
}

// sys_kill - 终止指定进程，arg[0] 为目标 pid
static int
sys_kill(uint64_t arg[])
{
    return do_kill((int)arg[0]);
}

// ------------------------- 不需要 do_* 层的系统调用 -------------------------

// sys_getpid - 返回当前进程的 pid，直接读 proc_struct 字段即可
static int
sys_getpid(uint64_t arg[])
{
    return current->pid;
}

// sys_putc - 向控制台输出一个字符，arg[0] 即用户传入的字符
static int
sys_putc(uint64_t arg[])
{
    cputchar(arg[0]);
    return 0;
}

// sys_pgdir - 打印当前进程的页目录，供 user/pgdir.c 使用
static int
sys_pgdir(uint64_t arg[])
{
    print_pgdir();
    return 0;
}
