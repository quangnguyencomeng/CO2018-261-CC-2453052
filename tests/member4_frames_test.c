#include "common.h"
#include "mm64.h"
#include "libmem.h"
#include "syscall.h"
#include <assert.h>
#include <stdio.h>

static int steal_mapping, reuse_released;
static struct memphy_struct *ram;
static addr_t stolen;
int _syscall(struct krnl_t *k, uint32_t pid, uint32_t num, struct sc_regs *regs)
{
    (void)k; (void)pid; (void)num; (void)regs;
    assert(0 && "Unexpected syscall in kernel frame test");
    return -1;
}
int __real_pte_set_fpn(struct mm_struct *, addr_t, addr_t, struct pcb_t *);
int __real_MEMPHY_free_frame_zeroed(struct memphy_struct *, addr_t, int);

int __wrap_pte_set_fpn(struct mm_struct *mm, addr_t pgn, addr_t fpn, struct pcb_t *p)
{
    int result = __real_pte_set_fpn(mm, pgn, fpn, p);
    if (steal_mapping) {
        steal_mapping = 0;
        assert(MEMPHY_get_freefp(ram, &stolen) == 0);
    }
    return result;
}

int __wrap_MEMPHY_free_frame_zeroed(struct memphy_struct *mp, addr_t fpn, int pagesz)
{
    int result = __real_MEMPHY_free_frame_zeroed(mp, fpn, pagesz);
    if (reuse_released && mp == ram && result == 0) {
        addr_t new_owner;
        reuse_released = 0;
        assert(MEMPHY_get_freefp(mp, &new_owner) == 0);
        assert(new_owner == fpn);
        assert(MEMPHY_write(mp, fpn * PAGING64_PAGESZ, 99) == 0);
    }
    return result;
}

int main(void)
{
    struct memphy_struct memory = {0};
    struct krnl_t kernel = {0};
    struct pcb_t proc = {0};
    struct mm_struct user = {0}, km = {0};
    assert(init_memphy(&memory, 2 * PAGING64_PAGESZ, 1) == 0);
    ram = &memory;
    proc.mm = &user;
    proc.krnl = &kernel;
    kernel.mram = ram;
    kernel.mm = &km;
    assert(init_mm(&user, &proc) == 0);
    assert(init_mm(&km, &proc) == 0);
    steal_mapping = 1;
    addr_t address;
    assert(__kmalloc(&proc, 0, 0, 16, &address) == 0);
    addr_t mapped = PAGING_FPN(pte_get_entry(&km, address >> PAGING64_ADDR_PT_SHIFT, &proc));
    printf("PASS isolation: kernel frame=%lu, concurrent allocation frame=%lu\n", (unsigned long)mapped, (unsigned long)stolen);
    assert(mapped != stolen);
    reuse_released = 1;
    assert(__free(&proc, 0, 0) == 0);
    BYTE value = 0;
    assert(MEMPHY_read(ram, mapped * PAGING64_PAGESZ, &value) == 0);
    printf("PASS release: new owner wrote 99, read back %d\n", (int)value);
    assert(value == 99);
    return 0;
}

