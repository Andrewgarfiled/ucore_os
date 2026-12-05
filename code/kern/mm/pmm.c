#include <default_pmm.h>
#include <defs.h>
#include <error.h>
#include <kmalloc.h>
#include <memlayout.h>
#include <mmu.h>
#include <pmm.h>
#include <sbi.h>
#include <dtb.h>
#include <stdio.h>
#include <string.h>
#include <sync.h>
#include <vmm.h>
#include <riscv.h>

// virtual address of physical page array
struct Page *pages;
// amount of physical memory (in pages)
size_t npage = 0;
// The kernel image is mapped at VA=KERNBASE and PA=info.base
uint_t va_pa_offset;
// memory starts at 0x80000000 in RISC-V
const size_t nbase = DRAM_BASE / PGSIZE;

// virtual address of boot-time page directory
pde_t *boot_pgdir_va = NULL;
// physical address of boot-time page directory
uintptr_t boot_pgdir_pa;

// physical memory management
const struct pmm_manager *pmm_manager;

static void check_alloc_page(void);
static void check_pgdir(void);
static void check_boot_pgdir(void);

// init_pmm_manager - initialize a pmm_manager instance
static void init_pmm_manager(void)
{
    pmm_manager = &default_pmm_manager;
    cprintf("memory management: %s\n", pmm_manager->name);
    pmm_manager->init();
}

// init_memmap - call pmm->init_memmap to build Page struct for free memory
static void init_memmap(struct Page *base, size_t n)
{
    pmm_manager->init_memmap(base, n);
}

// alloc_pages - call pmm->alloc_pages to allocate a continuous n*PAGESIZE
// memory
struct Page *alloc_pages(size_t n)
{
    struct Page *page = NULL;
    bool intr_flag;
    local_intr_save(intr_flag);
    {
        page = pmm_manager->alloc_pages(n);
    }
    local_intr_restore(intr_flag);
    return page;
}

// free_pages - call pmm->free_pages to free a continuous n*PAGESIZE memory
void free_pages(struct Page *base, size_t n)
{
    bool intr_flag;
    local_intr_save(intr_flag);
    {
        pmm_manager->free_pages(base, n);
    }
    local_intr_restore(intr_flag);
}

// nr_free_pages - call pmm->nr_free_pages to get the size (nr*PAGESIZE)
// of current free memory
size_t nr_free_pages(void)
{
    size_t ret;
    bool intr_flag;
    local_intr_save(intr_flag);
    {
        ret = pmm_manager->nr_free_pages();
    }
    local_intr_restore(intr_flag);
    return ret;
}

//lab2 请补充你在lab2中的代码
static void
page_init(void) {
    extern char end[];
    uint64_t mem_base = get_memory_base();
    uint64_t mem_size = get_memory_size();
    uint64_t mem_end;
    uintptr_t freemem;
    size_t free_n;

    va_pa_offset = PHYSICAL_MEMORY_OFFSET;

    if (mem_base == 0 || mem_size == 0) {
        panic("page_init: invalid memory range from DTB "
              "(base=0x%016lx, size=0x%016lx)",
              mem_base, mem_size);
    }

    mem_end = mem_base + mem_size;
    npage = PPN(mem_end);
    if (npage <= nbase) {
        panic("page_init: physical memory too small "
              "(npage=%lu, nbase=%lu)",
              (unsigned long)npage, (unsigned long)nbase);
    }

    pages = (struct Page *)ROUNDUP((uintptr_t)end, PGSIZE);

    for (size_t i = 0; i < npage - nbase; i++) {
        pages[i].ref = 0;
        pages[i].flags = 0;
        pages[i].property = 0;
        SetPageReserved(&pages[i]);
    }

    cprintf("Physical memory: base=0x%016lx size=0x%016lx "
            "end=0x%016lx npage=%lu\n",
            mem_base, mem_size, mem_end, (unsigned long)npage);

    freemem = PADDR((uintptr_t)pages) +
              (npage - nbase) * sizeof(struct Page);
    freemem = ROUNDUP(freemem, PGSIZE);

    if (freemem >= mem_end) {
        cprintf("page_init: no complete free pages after kernel and pages[]\n");
        return;
    }

    free_n = (mem_end - freemem) / PGSIZE;
    init_memmap(pa2page(freemem), free_n);
}

static void enable_paging(void)
{
    write_csr(satp, 0x8000000000000000 | (boot_pgdir_pa >> RISCV_PGSHIFT));
}

// boot_map_segment - setup&enable the paging mechanism
// parameters
//  la:   linear address of this memory need to map (after x86 segment map)
//  size: memory size
//  pa:   physical address of this memory
//  perm: permission of this memory
static void boot_map_segment(pde_t *pgdir, uintptr_t la, size_t size,
                             uintptr_t pa, uint32_t perm)
{
    assert(PGOFF(la) == PGOFF(pa));
    size_t n = ROUNDUP(size + PGOFF(la), PGSIZE) / PGSIZE;
    la = ROUNDDOWN(la, PGSIZE);
    pa = ROUNDDOWN(pa, PGSIZE);
    for (; n > 0; n--, la += PGSIZE, pa += PGSIZE)
    {
        pte_t *ptep = get_pte(pgdir, la, 1);
        assert(ptep != NULL);
        *ptep = pte_create(pa >> PGSHIFT, PTE_V | perm);
    }
}

// boot_alloc_page - allocate one page using pmm->alloc_pages(1)
// return value: the kernel virtual address of this allocated page
// note: this function is used to get the memory for PDT(Page Directory
// Table)&PT(Page Table)
static void *boot_alloc_page(void)
{
    struct Page *p = alloc_page();
    if (p == NULL)
    {
        panic("boot_alloc_page failed.\n");
    }
    return page2kva(p);
}

// pmm_init - setup a pmm to manage physical memory, build PDT&PT to setup
// paging mechanism
//         - check the correctness of pmm & paging mechanism, print PDT&PT
void pmm_init(void)
{
    // We need to alloc/free the physical memory (granularity is 4KB or other
    // size).
    // So a framework of physical memory manager (struct pmm_manager)is defined
    // in pmm.h
    // First we should init a physical memory manager(pmm) based on the
    // framework.
    // Then pmm can alloc/free the physical memory.
    // Now the first_fit/best_fit/worst_fit/buddy_system pmm are available.
    init_pmm_manager();

    // detect physical memory space, reserve already used memory,
    // then use pmm->init_memmap to create free page list
    page_init();

    // use pmm->check to verify the correctness of the alloc/free function in a
    // pmm
    check_alloc_page();

    // create boot_pgdir, an initial page directory(Page Directory Table, PDT)
    extern char boot_page_table_sv39[];
    boot_pgdir_va = (pte_t *)boot_page_table_sv39;
    boot_pgdir_pa = PADDR(boot_pgdir_va);

    check_pgdir();

    static_assert(KERNBASE % PTSIZE == 0 && KERNTOP % PTSIZE == 0);

    // now the basic virtual memory map(see memalyout.h) is established.
    // check the correctness of the basic virtual memory map.
    check_boot_pgdir();

    kmalloc_init();
}

// get_pte - get pte and return the kernel virtual address of this pte for la
//        - if the PT contians this pte didn't exist, alloc a page for PT
// parameter:
//  pgdir:  the kernel virtual base address of PDT
//  la:     the linear address need to map
//  create: a logical value to decide if alloc a page for PT
// return vaule: the kernel virtual address of this pte
pte_t *get_pte(pde_t *pgdir, uintptr_t la, bool create)
{
    pde_t *pdep1 = &pgdir[PDX1(la)];
    if (!(*pdep1 & PTE_V))
    {
        struct Page *page;
        if (!create || (page = alloc_page()) == NULL)
        {
            return NULL;
        }
        set_page_ref(page, 1);
        uintptr_t pa = page2pa(page);
        memset(KADDR(pa), 0, PGSIZE);
        *pdep1 = pte_create(page2ppn(page), PTE_U | PTE_V);
    }

    pde_t *pdep0 = &((pde_t *)KADDR(PDE_ADDR(*pdep1)))[PDX0(la)];
    if (!(*pdep0 & PTE_V))
    {
        struct Page *page;
        if (!create || (page = alloc_page()) == NULL)
        {
            return NULL;
        }
        set_page_ref(page, 1);
        uintptr_t pa = page2pa(page);
        memset(KADDR(pa), 0, PGSIZE);
        *pdep0 = pte_create(page2ppn(page), PTE_U | PTE_V);
    }
    return &((pte_t *)KADDR(PDE_ADDR(*pdep0)))[PTX(la)];
}

// get_page - get related Page struct for linear address la using PDT pgdir
struct Page *get_page(pde_t *pgdir, uintptr_t la, pte_t **ptep_store)
{
    pte_t *ptep = get_pte(pgdir, la, 0);
    if (ptep_store != NULL)
    {
        *ptep_store = ptep;
    }
    if (ptep != NULL && *ptep & PTE_V)
    {
        return pte2page(*ptep);
    }
    return NULL;
}

// page_remove_pte - free an Page sturct which is related linear address la
//                - and clean(invalidate) pte which is related linear address la
// note: PT is changed, so the TLB need to be invalidate
static inline void page_remove_pte(pde_t *pgdir, uintptr_t la, pte_t *ptep)
{
    if (*ptep & PTE_V)
    {
        struct Page *page = pte2page(*ptep);
        page_ref_dec(page);
        if (page_ref(page) == 0)
        {
            free_page(page);
        }
        *ptep = 0;
        tlb_invalidate(pgdir, la);
    }
}

void unmap_range(pde_t *pgdir, uintptr_t start, uintptr_t end)
{
    assert(start % PGSIZE == 0 && end % PGSIZE == 0);
    assert(USER_ACCESS(start, end));

    do
    {
        pte_t *ptep = get_pte(pgdir, start, 0);
        if (ptep == NULL)
        {
            start = ROUNDDOWN(start + PTSIZE, PTSIZE);
            continue;
        }
        if (*ptep != 0)
        {
            page_remove_pte(pgdir, start, ptep);
        }
        start += PGSIZE;
    } while (start != 0 && start < end);
}

void exit_range(pde_t *pgdir, uintptr_t start, uintptr_t end)
{
    assert(start % PGSIZE == 0 && end % PGSIZE == 0);
    assert(USER_ACCESS(start, end));

    uintptr_t d1start;
    int free_pt, free_pd0;
    pde_t *pd0, *pt, pde1;

    d1start = ROUNDDOWN(start, PDSIZE);
    do
    {
        pde1 = pgdir[PDX1(d1start)];
        if (pde1 & PTE_V)
        {
            pd0 = page2kva(pde2page(pde1));
            free_pd0 = 1;

            // 注意：这里必须遍历整个 1GB 区间，不能用 end 截断。
            // 进入 exit_range 前 unmap_range 已经把该 mm 的所有页表项清空，
            // 所以任何一个 pde0 只要对应 PT 已空就可以释放。
            // 反之若被 end 截断，同一 1GB 区间里的多个 vma 会在处理第一个
            // vma 时就把 PD 页释放掉并清零 pgdir[PDX1]，后面 vma 的 PT 页
            // 就再也找不到，造成内存泄漏。
            for (int i = 0; i < NPTEENTRY; i++)
            {
                if (pd0[i] & PTE_V)
                {
                    pt = page2kva(pde2page(pd0[i]));
                    free_pt = 1;
                    for (int j = 0; j < NPTEENTRY; j++)
                    {
                        if (pt[j] & PTE_V)
                        {
                            free_pt = 0;
                            break;
                        }
                    }
                    if (free_pt)
                    {
                        free_page(pde2page(pd0[i]));
                        pd0[i] = 0;
                    }
                }
                if (pd0[i] & PTE_V)
                {
                    // 还有仍然有效的页表，PD 本身必须保留
                    free_pd0 = 0;
                }
            }

            if (free_pd0)
            {
                free_page(pde2page(pde1));
                pgdir[PDX1(d1start)] = 0;
            }
        }
        d1start += PDSIZE;
    } while (d1start != 0 && d1start < end);
}


//lab5 function3 2412168
// copy_range - 把 from 页表里 [start, end) 的映射逐页复制到 to 页表
//   share == false : 新分配页并拷内容（普通 fork）
//   share == true  : 只把源页映射到 to（COW / 共享场景，本实验未启用）
int copy_range(pde_t *to, pde_t *from, uintptr_t start, uintptr_t end, bool share)
{
    assert(start % PGSIZE == 0 && end % PGSIZE == 0);
    assert(USER_ACCESS(start, end));

    do
    {
        // 在父进程页表里找 start 对应的页表项
        pte_t *ptep = get_pte(from, start, 0);
        if (ptep == NULL)
        {
            // 这一整张页表都不存在，直接跳到下一张页表的起点
            start = ROUNDDOWN(start + PTSIZE, PTSIZE);
            continue;
        }

        // 该页表项有效，才需要复制
        if (*ptep & PTE_V)
        {
            // 在子进程页表里找到/新建对应的页表项
            pte_t *nptep = get_pte(to, start, 1);
            if (nptep == NULL)
            {
                return -E_NO_MEM;
            }

            // 继承原页面的权限位
            uint32_t perm = (*ptep & PTE_USER);

            if (share)
            {
                // 共享：把同一个物理页映射到子进程页表，引用计数加一
                struct Page *page = pte2page(*ptep);
                if (page_insert(to, page, start, perm) != 0)
                {
                    return -E_NO_MEM;
                }
            }
            else
            {
                // 复制：给子进程新分配一页，把父进程页内容整页拷过来
                struct Page *page = pte2page(*ptep);
                struct Page *npage = alloc_page();
                if (npage == NULL)
                {
                    return -E_NO_MEM;
                }
                memcpy(page2kva(npage), page2kva(page), PGSIZE);
                if (page_insert(to, npage, start, perm) != 0)
                {
                    free_page(npage);
                    return -E_NO_MEM;
                }
            }
        }

        start += PGSIZE;
    } while (start != 0 && start < end);

    return 0;
}


//lab4 请补充你在lab4中的代码
// page_remove - remove the mapping for linear address la (idempotent)
void page_remove(pde_t *pgdir, uintptr_t la)
{
    pte_t *ptep = get_pte(pgdir, la, 0);
    if (ptep != NULL)
    {
        page_remove_pte(pgdir, la, ptep);
    }
}

// page_insert - map page at linear address la with permission perm
int page_insert(pde_t *pgdir, struct Page *page, uintptr_t la, uint32_t perm)
{
    pte_t *ptep = get_pte(pgdir, la, 1);
    if (ptep == NULL)
    {
        return -E_NO_MEM;
    }

    // Re-mapping the same page only updates permissions; the reference count
    // must not grow in this case.
    if (*ptep & PTE_V)
    {
        if (pte2page(*ptep) == page)
        {
            *ptep = pte_create(page2ppn(page), perm);
            tlb_invalidate(pgdir, la);
            return 0;
        }
        page_remove_pte(pgdir, la, ptep);
    }

    page_ref_inc(page);
    *ptep = pte_create(page2ppn(page), perm);
    tlb_invalidate(pgdir, la);
    return 0;
}


// invalidate a TLB entry, but only if the page tables being
// edited are the ones currently in use by the processor.
void tlb_invalidate(pde_t *pgdir, uintptr_t la)
{
    asm volatile("sfence.vma %0" : : "r"(la));
}

// pgdir_alloc_page - call alloc_page & page_insert functions to
//                  - allocate a page size memory & setup an addr map
//                  - pa<->la with linear address la and the PDT pgdir
struct Page *pgdir_alloc_page(pde_t *pgdir, uintptr_t la, uint32_t perm)
{
    struct Page *page = alloc_page();
    if (page != NULL)
    {
        if (page_insert(pgdir, page, la, perm) != 0)
        {
            free_page(page);
            return NULL;
        }
        // swap_map_swappable(check_mm_struct, la, page, 0);
        page->pra_vaddr = la;
        assert(page_ref(page) == 1);
        // cprintf("get No. %d  page: pra_vaddr %x, pra_link.prev %x,
        // pra_link_next %x in pgdir_alloc_page\n", (page-pages),
        // page->pra_vaddr,page->pra_page_link.prev,
        // page->pra_page_link.next);
    }

    return page;
}

static void check_alloc_page(void)
{
    pmm_manager->check();
    cprintf("check_alloc_page() succeeded!\n");
}

static void check_pgdir(void)
{
    // assert(npage <= KMEMSIZE / PGSIZE);
    // The memory starts at 2GB in RISC-V
    // so npage is always larger than KMEMSIZE / PGSIZE
    size_t nr_free_store;

    nr_free_store = nr_free_pages();

    assert(npage <= KERNTOP / PGSIZE);
    assert(boot_pgdir_va != NULL && (uint32_t)PGOFF(boot_pgdir_va) == 0);
    assert(get_page(boot_pgdir_va, 0x0, NULL) == NULL);

    struct Page *p1, *p2;
    p1 = alloc_page();
    assert(page_insert(boot_pgdir_va, p1, 0x0, 0) == 0);

    pte_t *ptep;
    assert((ptep = get_pte(boot_pgdir_va, 0x0, 0)) != NULL);
    assert(pte2page(*ptep) == p1);
    assert(page_ref(p1) == 1);

    ptep = (pte_t *)KADDR(PDE_ADDR(boot_pgdir_va[0]));
    ptep = (pte_t *)KADDR(PDE_ADDR(ptep[0])) + 1;
    assert(get_pte(boot_pgdir_va, PGSIZE, 0) == ptep);

    p2 = alloc_page();
    assert(page_insert(boot_pgdir_va, p2, PGSIZE, PTE_U | PTE_W) == 0);
    assert((ptep = get_pte(boot_pgdir_va, PGSIZE, 0)) != NULL);
    assert(*ptep & PTE_U);
    assert(*ptep & PTE_W);
    assert(boot_pgdir_va[0] & PTE_U);
    assert(page_ref(p2) == 1);

    assert(page_insert(boot_pgdir_va, p1, PGSIZE, 0) == 0);
    assert(page_ref(p1) == 2);
    assert(page_ref(p2) == 0);
    assert((ptep = get_pte(boot_pgdir_va, PGSIZE, 0)) != NULL);
    assert(pte2page(*ptep) == p1);
    assert((*ptep & PTE_U) == 0);

    page_remove(boot_pgdir_va, 0x0);
    assert(page_ref(p1) == 1);
    assert(page_ref(p2) == 0);

    page_remove(boot_pgdir_va, PGSIZE);
    assert(page_ref(p1) == 0);
    assert(page_ref(p2) == 0);

    assert(page_ref(pde2page(boot_pgdir_va[0])) == 1);

    pde_t *pd1 = boot_pgdir_va, *pd0 = page2kva(pde2page(boot_pgdir_va[0]));
    free_page(pde2page(pd0[0]));
    free_page(pde2page(pd1[0]));
    boot_pgdir_va[0] = 0;
    flush_tlb();

    assert(nr_free_store == nr_free_pages());

    cprintf("check_pgdir() succeeded!\n");
}

static void check_boot_pgdir(void)
{
    size_t nr_free_store;
    pte_t *ptep;
    int i;

    nr_free_store = nr_free_pages();

    for (i = ROUNDDOWN(KERNBASE, PGSIZE); i < npage * PGSIZE; i += PGSIZE)
    {
        assert((ptep = get_pte(boot_pgdir_va, (uintptr_t)KADDR(i), 0)) != NULL);
        assert(PTE_ADDR(*ptep) == i);
    }

    assert(boot_pgdir_va[0] == 0);

    struct Page *p;
    p = alloc_page();
    assert(page_insert(boot_pgdir_va, p, 0x100, PTE_W | PTE_R) == 0);
    assert(page_ref(p) == 1);
    assert(page_insert(boot_pgdir_va, p, 0x100 + PGSIZE, PTE_W | PTE_R) == 0);
    assert(page_ref(p) == 2);

    const char *str = "ucore: Hello world!!";
    strcpy((void *)0x100, str);
    assert(strcmp((void *)0x100, (void *)(0x100 + PGSIZE)) == 0);

    *(char *)(page2kva(p) + 0x100) = '\0';
    assert(strlen((const char *)0x100) == 0);

    pde_t *pd1 = boot_pgdir_va, *pd0 = page2kva(pde2page(boot_pgdir_va[0]));
    free_page(p);
    free_page(pde2page(pd0[0]));
    free_page(pde2page(pd1[0]));
    boot_pgdir_va[0] = 0;
    flush_tlb();

    assert(nr_free_store == nr_free_pages());

    cprintf("check_boot_pgdir() succeeded!\n");
}

// perm2str - use string 'u,r,w,-' to present the permission
static const char *perm2str(int perm)
{
    static char str[4];
    str[0] = (perm & PTE_U) ? 'u' : '-';
    str[1] = 'r';
    str[2] = (perm & PTE_W) ? 'w' : '-';
    str[3] = '\0';
    return str;
}

// get_pgtable_items - In [left, right] range of PDT or PT, find a continuous
// linear addr space
//                  - (left_store*X_SIZE~right_store*X_SIZE) for PDT or PT
//                  - X_SIZE=PTSIZE=4M, if PDT; X_SIZE=PGSIZE=4K, if PT
// paramemters:
//  left:        no use ???
//  right:       the high side of table's range
//  start:       the low side of table's range
//  table:       the beginning addr of table
//  left_store:  the pointer of the high side of table's next range
//  right_store: the pointer of the low side of table's next range
//  return value: 0 - not a invalid item range, perm - a valid item range with
//  perm permission
static int get_pgtable_items(size_t left, size_t right, size_t start,
                             uintptr_t *table, size_t *left_store,
                             size_t *right_store)
{
    if (start >= right)
    {
        return 0;
    }
    while (start < right && !(table[start] & PTE_V))
    {
        start++;
    }
    if (start < right)
    {
        if (left_store != NULL)
        {
            *left_store = start;
        }
        int perm = (table[start++] & PTE_USER);
        while (start < right && (table[start] & PTE_USER) == perm)
        {
            start++;
        }
        if (right_store != NULL)
        {
            *right_store = start;
        }
        return perm;
    }
    return 0;
}

// print_pgdir - 打印内核页目录的映射情况（Sv39 三级页表）
// 关键：Sv39 的页表项分两种——
//   * 表项（指向下一级页表）：只置 V（本内核还用 U），R/W/X 全为 0
//   * 叶子项（真正的映射）：R/X 至少一个置位，本级即可映射，不再下钻
// 内核自己的 boot_page_table_sv39 在第 2 级就放了一个 1GB 叶子，
// 直接把它当页表指针解引用会读到物理内存乱数据。
#define PTE_LEAF (PTE_R | PTE_X)

void print_pgdir(void)
{
    cprintf("-------------------- BEGIN --------------------\n");

    pde_t *pgdir = boot_pgdir_va;

    // 第 2 级：PDX1，每项覆盖 PDSIZE (1GB)
    for (size_t i1 = 0; i1 < NPTEENTRY; i1++)
    {
        pde_t pde1 = pgdir[i1];
        if (!(pde1 & PTE_V))
        {
            continue;
        }

        // Sv39 虚拟地址只有 [38:0]，高位是第 38 位的符号扩展
        uintptr_t base1 = (uintptr_t)i1 << PDX1SHIFT;
        if (base1 & (1UL << 38))
        {
            base1 |= ~((1UL << 39) - 1);
        }

        if (pde1 & PTE_LEAF)
        {
            cprintf("  %08lx-%08lx %s  1GB page\n",
                    (unsigned long)base1,
                    (unsigned long)(base1 + PDSIZE),
                    perm2str(pde1 & PTE_USER));
            continue;
        }

        pde_t *pd0 = (pde_t *)KADDR(PDE_ADDR(pde1));

        // 第 1 级：PDX0，每项覆盖 PTSIZE (2MB)
        for (size_t i0 = 0; i0 < NPTEENTRY; i0++)
        {
            pde_t pde0 = pd0[i0];
            if (!(pde0 & PTE_V))
            {
                continue;
            }

            uintptr_t base0 = base1 | ((uintptr_t)i0 << PDX0SHIFT);

            if (pde0 & PTE_LEAF)
            {
                cprintf("  %08lx-%08lx %s  2MB page\n",
                        (unsigned long)base0,
                        (unsigned long)(base0 + PTSIZE),
                        perm2str(pde0 & PTE_USER));
                continue;
            }

            pte_t *pt = (pte_t *)KADDR(PDE_ADDR(pde0));

            // 第 0 级：PTX，每项 4KB，用 get_pgtable_items 合并同权限的连续区间
            size_t k = 0;
            while (k < NPTEENTRY)
            {
                size_t l0 = 0, r0 = 0;
                int perm0 = get_pgtable_items(0, NPTEENTRY, k, (uintptr_t *)pt, &l0, &r0);
                if (perm0 == 0)
                {
                    break;
                }
                cprintf("  %08lx-%08lx %s  4KB page\n",
                        (unsigned long)(base0 + ((uintptr_t)l0 << PTXSHIFT)),
                        (unsigned long)(base0 + ((uintptr_t)r0 << PTXSHIFT)),
                        perm2str(perm0));
                k = r0;
            }
        }
    }

    cprintf("--------------------- END ---------------------\n");
}
