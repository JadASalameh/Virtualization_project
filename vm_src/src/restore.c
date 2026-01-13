#define _GNU_SOURCE
#include "../../vm_manager/manager.h"
#include "../../memory_manager/memory.h"

#include <fcntl.h>
#include <linux/kvm.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include <err.h>

/* must match save.c */
#define VMIMG_MAGIC   0x564D494D47504131ULL /* "VMIMGPA1" */
#define VMIMG_VERSION 1
#define SYS_SAVE 500

/* MSRs needed for SYSCALL (boot.asm) */
#define MSR_IA32_STAR   0xC0000081
#define MSR_IA32_LSTAR  0xC0000082
#define MSR_IA32_FMASK  0xC0000084

#define BOOT_STAR_VALUE 0x0018000800000000ULL

/* FD table tag written by SAVE */
#define FD_TABLE_TAG 0x31444646 /* "FFD1" */

struct vm_image_header {
    uint64_t magic;
    uint32_t version;
    uint32_t reserved;
    uint64_t mem_size;
};

/* must match SAVE-side struct */
#define MAX_FD_PATH 256
struct fd_state {
    int guest_fd;
    int flags;
    int mode;
    off_t offset;
    char path[MAX_FD_PATH];
    int in_use;
};

/* globals from manager.c */
extern int vcpufd;
extern struct kvm_run *run;

/* ------------------------------------------------------------ */

static void read_full(int fd, void *buf, size_t size)
{
    uint8_t *p = buf;
    while (size) {
        ssize_t r = read(fd, p, size);
        if (r <= 0)
            err(1, "read");
        p += r;
        size -= r;
    }
}

/* ------------------------------------------------------------ */
/* Restore file descriptors */

static void restore_fd_table(int img_fd)
{
    uint32_t tag;
    ssize_t r = read(img_fd, &tag, sizeof(tag));
    if (r == 0)
        return; /* no fd table */
    if (r != sizeof(tag))
        errx(1, "corrupted fd table");

    if (tag != FD_TABLE_TAG)
        errx(1, "invalid fd table tag");

    uint32_t count;
    read_full(img_fd, &count, sizeof(count));

    for (uint32_t i = 0; i < count; i++) {
        struct fd_state s;
        read_full(img_fd, &s, sizeof(s));

        if (!s.in_use)
            continue;

        int new_fd = open(s.path, s.flags, s.mode);
        if (new_fd < 0)
            err(1, "open(%s)", s.path);

        if (lseek(new_fd, s.offset, SEEK_SET) < 0)
            err(1, "lseek");

        if (new_fd != s.guest_fd) {
            if (dup2(new_fd, s.guest_fd) < 0)
                err(1, "dup2");
            close(new_fd);
        }
    }
}

/* ------------------------------------------------------------ */
/* Restore syscall MSRs (boot.asm relies on these) */

static void restore_syscall_msrs(uint64_t handler_addr)
{
    struct {
        uint32_t nmsrs;
        uint32_t pad;
        struct kvm_msr_entry entries[3];
    } msrs;

    memset(&msrs, 0, sizeof(msrs));
    msrs.nmsrs = 3;

    msrs.entries[0].index = MSR_IA32_LSTAR;
    msrs.entries[0].data  = handler_addr;

    msrs.entries[1].index = MSR_IA32_STAR;
    msrs.entries[1].data  = BOOT_STAR_VALUE;

    msrs.entries[2].index = MSR_IA32_FMASK;
    msrs.entries[2].data  = 0;

    int ret = ioctl(vcpufd, KVM_SET_MSRS, &msrs);
    if (ret != 3)
        err(1, "KVM_SET_MSRS");
}

/* ------------------------------------------------------------ */

int main(void)
{
    printf("RESTORE OPERATION\n");

    int fd = open("vm.img", O_RDONLY);
    if (fd < 0)
        err(1, "open vm.img");

    struct vm_image_header hdr;
    read_full(fd, &hdr, sizeof(hdr));

    if (hdr.magic != VMIMG_MAGIC || hdr.version != VMIMG_VERSION)
        errx(1, "invalid vm image");

    struct kvm_regs regs;
    struct kvm_sregs sregs;
    read_full(fd, &regs, sizeof(regs));
    read_full(fd, &sregs, sizeof(sregs));

    /* Create blank VM */
    create_vm();
    create_bootstrap();
    add_memory(hdr.mem_size, 0);

    /* Restore memory */
    uint8_t *mem = get_memory();
    read_full(fd, mem, hdr.mem_size);

    /* Restore file descriptors */
    restore_fd_table(fd);
    close(fd);

    /* Identify syscall handler address (HLT) */
    uint64_t handler_addr = regs.rip;
    if (handler_addr > 0 && mem[handler_addr] != 0xF4 && mem[handler_addr - 1] == 0xF4)
        handler_addr--;

    /* Make SAVE return 0 */
    if (regs.rax == SYS_SAVE) {
        if (mem[regs.rip] == 0xF4)
            regs.rip++;
        regs.rax = 0;
    }

    /* Restore CPU state */
    if (ioctl(vcpufd, KVM_SET_SREGS, &sregs) < 0)
        err(1, "KVM_SET_SREGS");

    restore_syscall_msrs(handler_addr);

    if (ioctl(vcpufd, KVM_SET_REGS, &regs) < 0)
        err(1, "KVM_SET_REGS");

    /* Run VM */
    while (1) {
        if (ioctl(vcpufd, KVM_RUN, NULL) < 0)
            err(1, "KVM_RUN");

        if (vmexit_handler(run->exit_reason) == 0)
            break;
    }

    return 0;
}
