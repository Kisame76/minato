// Minato's stand-in for Linux's arm64 vDSO (ADR-0021), libminato-vdso.so with Linux's soname linux-vdso.so.1: the four
// functions Linux's vDSO exports (version LINUX_2.6.39, vdso.map), each a plain system call, which the runtime serves.
// The runtime loads it with the program, lists it as "[vdso]" and points AT_SYSINFO_EHDR at it, so that code which
// looks for the vDSO finds one as on Android. Its loaded image is the whole file (vdso.lds, tools/vdso-image.py):
// bionic's start finds the functions through its section headers and calls them for clock_gettime, clock_getres and
// gettimeofday, as on Android.

    .text

// The restorer of a signal handler, as the vDSO's: a signal frame whose caller's fp and lr lie in the frame record x29
// points at, and a nop before the entry, because some unwinders look up pc - 1 (as sigreturn.S in libc.so).
    .p2align 2
    .cfi_startproc
    .cfi_signal_frame
    .cfi_def_cfa x29, 0
    .cfi_offset x29, 0
    .cfi_offset x30, 8
    nop
    .globl __kernel_rt_sigreturn
    .type __kernel_rt_sigreturn, %function
__kernel_rt_sigreturn:
    mov     x8, #139        // __NR_rt_sigreturn
    svc     #0
    .cfi_endproc
    .size __kernel_rt_sigreturn, . - __kernel_rt_sigreturn

// int __kernel_gettimeofday(struct timeval *, struct timezone *): 0 or -errno, as the vDSO's.
    .p2align 2
    .globl __kernel_gettimeofday
    .type __kernel_gettimeofday, %function
__kernel_gettimeofday:
    .cfi_startproc
    mov     x8, #169        // __NR_gettimeofday
    svc     #0
    ret
    .cfi_endproc
    .size __kernel_gettimeofday, . - __kernel_gettimeofday

// int __kernel_clock_gettime(clockid_t, struct timespec *): 0 or -errno, as the vDSO's.
    .p2align 2
    .globl __kernel_clock_gettime
    .type __kernel_clock_gettime, %function
__kernel_clock_gettime:
    .cfi_startproc
    mov     x8, #113        // __NR_clock_gettime
    svc     #0
    ret
    .cfi_endproc
    .size __kernel_clock_gettime, . - __kernel_clock_gettime

// int __kernel_clock_getres(clockid_t, struct timespec *): 0 or -errno, as the vDSO's.
    .p2align 2
    .globl __kernel_clock_getres
    .type __kernel_clock_getres, %function
__kernel_clock_getres:
    .cfi_startproc
    mov     x8, #114        // __NR_clock_getres
    svc     #0
    ret
    .cfi_endproc
    .size __kernel_clock_getres, . - __kernel_clock_getres

    .section .note.GNU-stack, "", %progbits
