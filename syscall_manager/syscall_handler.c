#define _GNU_SOURCE
#include "syscall_handler.h"
#include <fcntl.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <linux/kvm.h>
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <stdio.h>

#include <sys/types.h>
#include <errno.h>

#define MAX_FD_STATE 64
#define MAX_FD_PATH 256

#define VMIMG_MAGIC 0x564D494D47504131ULL /* "VMIMGPA1" */
#define VMIMG_VERSION 1
#define VM_MEMORY_SIZE 0xF000
#define SYS_SAVE 500

struct fd_state
{
    int guest_fd; /* the fd number returned to the guest (host fd too) */
    int flags;
    int mode;
    off_t offset;
    char path[MAX_FD_PATH];
    int in_use;
};

static struct fd_state g_fd_state[MAX_FD_STATE];

static struct fd_state *fdstate_find(int guest_fd)
{
    for (int i = 0; i < MAX_FD_STATE; i++)
    {
        if (g_fd_state[i].in_use && g_fd_state[i].guest_fd == guest_fd)
            return &g_fd_state[i];
    }
    return NULL;
}

static struct fd_state *fdstate_alloc(void)
{
    for (int i = 0; i < MAX_FD_STATE; i++)
    {
        if (!g_fd_state[i].in_use)
        {
            memset(&g_fd_state[i], 0, sizeof(g_fd_state[i]));
            g_fd_state[i].in_use = 1;
            return &g_fd_state[i];
        }
    }
    return NULL;
}

/* Write the fd table at end of vm.img (simple tagged block) */
static int dump_fd_table(int fd)
{
    /* tag + count + entries */
    const uint32_t tag = 0x31444646; /* "FFD1" little-endian-ish marker */
    uint32_t count = 0;

    for (int i = 0; i < MAX_FD_STATE; i++)
        if (g_fd_state[i].in_use)
            count++;

    if (write(fd, &tag, sizeof(tag)) != (ssize_t)sizeof(tag))
        return -1;
    if (write(fd, &count, sizeof(count)) != (ssize_t)sizeof(count))
        return -1;

    for (int i = 0; i < MAX_FD_STATE; i++)
    {
        if (!g_fd_state[i].in_use)
            continue;
        if (write(fd, &g_fd_state[i], sizeof(g_fd_state[i])) != (ssize_t)sizeof(g_fd_state[i]))
            return -1;
    }
    return 0;
}

struct vm_image_header
{
    uint64_t magic;
    uint32_t version;
    uint32_t reserved;
    uint64_t mem_size;
};

int syscall_handler(uint8_t *memory, int vcpufd)
{
    struct kvm_regs regs;
    int ret = -1;

    /* Read the vCPU registers */
    ioctl(vcpufd, KVM_GET_REGS, &regs);

    /* SAVE hypercall */
    if (regs.rax == SYS_SAVE)
    {
        printf("SAVE OPERATION\n");
        dump_vm_image("vm.img", get_memory(), VM_MEMORY_SIZE, vcpufd);
        exit(0); /* Exit VMM, do NOT return to guest */
    }

    /* Read the system call arguments */
    __u64 arg1 = regs.rdi;
    __u64 arg2 = regs.rsi;
    __u64 arg3 = regs.rdx;
    __u64 arg4 = regs.r10;
    __u64 arg5 = regs.r8;
    __u64 arg6 = regs.r9;

    /** Get the guest physical memory for translation.
     * NB: for simplicity, we implemented an identity guest page table,
     * it means that a X guest virtual page is mapped on the X guest physical page.
     */

    uint8_t *mem = get_memory();

    /* The system call number is stored in the RAX register*/
    switch (regs.rax)
    {
    case 1: /* write */
        /**
         * The 2nd argument is a pointer to a string.
         * This pointer corresponds to a guest virtual address (GVA).
         * From the VMM, we have to translate the GVA to host virtual address (HVA).
         * For a given GVA X, the corresponding HVA is MEM+GVA
         * (MEM is the address of the mmap performed by the VMM to allocate guest physical memory).
         */
        char *buff = &mem[arg2];
        regs.rax = write(arg1, buff, arg3);
        printf("VM_APP - WRITE %lld %llx %lld - return %lld\n", arg1, arg2, arg3, regs.rax);
        break;
    case 2:
    { /* open */
        char *path = &mem[arg1];
        regs.rax = open(path, arg2, arg3);
        printf("VM_APP - OPEN %s %lld %lld - return %lld\n", path, arg2, arg3, regs.rax);

        if (regs.rax >= 0)
        {
            struct fd_state *s = fdstate_find((int)regs.rax);
            if (!s)
                s = fdstate_alloc();

            if (s)
            {
                s->guest_fd = (int)regs.rax;
                s->flags = (int)arg2;
                s->mode = (int)arg3;
                s->offset = lseek((int)regs.rax, 0, SEEK_CUR);
                strncpy(s->path, path, MAX_FD_PATH - 1);
                s->path[MAX_FD_PATH - 1] = '\0';
            }
        }
        break;
    }
    case 3:
    { /* close */
        regs.rax = close(arg1);
        printf("VM_APP - CLOSE %lld - return %lld\n", arg1, regs.rax);

        if (regs.rax == 0)
        {
            struct fd_state *s = fdstate_find((int)arg1);
            if (s)
                s->in_use = 0;
        }
        break;
    }

    case 60: /* exit */
        printf("VM_APP - EXIT %lld\n", arg1);
        exit(arg1);
        break;

    case 158: /* arch_prctl - USELESS HERE */
        break;
    case 218: /* set_tid_address - USELESS HERE */
        break;
    case 231: /* exit_group - USELESS HERE */
        break;
    default:
        printf("VM_APP - undefind syscall %lld\n", regs.rax);
        break;
    }

    /* Update the vCPU register for the system calls return values */
    ioctl(vcpufd, KVM_SET_REGS, &regs);
    return 1;
}

static int dump_vcpu(int vcpufd, int fd)
{
    struct kvm_regs regs;
    struct kvm_sregs sregs;

    if (ioctl(vcpufd, KVM_GET_REGS, &regs) < 0)
    {
        perror("KVM_GET_REGS");
        return -1;
    }

    if (ioctl(vcpufd, KVM_GET_SREGS, &sregs) < 0)
    {
        perror("KVM_GET_SREGS");
        return -1;
    }

    if (write(fd, &regs, sizeof(regs)) != (ssize_t)sizeof(regs))
        return -1;

    if (write(fd, &sregs, sizeof(sregs)) != (ssize_t)sizeof(sregs))
        return -1;

    return 0;
}

static int dump_memory(uint8_t *mem, size_t mem_size, int fd)
{
    size_t written = 0;

    while (written < mem_size)
    {
        ssize_t ret = write(fd, mem + written, mem_size - written);
        if (ret <= 0)
            return -1;
        written += (size_t)ret;
    }

    return 0;
}

int dump_vm_image(const char *path, uint8_t *mem, size_t mem_size, int vcpufd)
{
    int fd = open(path, O_CREAT | O_TRUNC | O_WRONLY, 0644);
    if (fd < 0)
    {
        perror("open vm image");
        return -1;
    }

    struct vm_image_header hdr = {
        .magic = VMIMG_MAGIC,
        .version = VMIMG_VERSION,
        .reserved = 0,
        .mem_size = mem_size,
    };

    if (write(fd, &hdr, sizeof(hdr)) != (ssize_t)sizeof(hdr))
    {
        close(fd);
        return -1;
    }

    if (dump_vcpu(vcpufd, fd) < 0)
    {
        close(fd);
        return -1;
    }

    if (dump_memory(mem, mem_size, fd) < 0)
    {
        close(fd);
        return -1;
    }

    if (dump_fd_table(fd) < 0) {
        close(fd);
        return -1;
    }

    close(fd);
    return 0;
}
