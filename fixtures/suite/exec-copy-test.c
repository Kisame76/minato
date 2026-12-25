// exec-copy-test: a copy of the program's own code made executable, as Dart's VM makes its FFI callback trampolines
// on Android (runtime/vm/ffi_callback_metadata.cc, every release Flutter app that passes a Dart function to native
// code): an aligned mapping of a read-execute area of two 64 KiB pages and a read-write area after it, read-write at
// first; the stub's bytes copied into it from the start of the page that holds the stub up to the stub's end, so the
// rest of the last page stays zero; that much turned readable and executable with mprotect. A trampoline in the copy
// finds the read-write area from its own address, as Dart's find their metadata, and the program calls two of them.
// Android gives this; Minato maps its own signed pages there when the copy equals them (ADR-0080), and otherwise
// answers EACCES (ADR-0002). A copy changed after copying is new code: Android runs it, Minato refuses it, and it
// must never run the code it was copied from. Either way the program prints the same lines and never crashes.
// Expected output: fixtures/expected/exec-copy-test.out (Android 15's).
#define _GNU_SOURCE
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

// The stub: two trampolines between two labels in the program's text. value_trampoline rounds its own address down
// to the mapping's 256 KiB boundary and loads the word at the start of the read-write area, 128 KiB after it.
__asm__(".text\n"
        ".balign 16\n"
        ".globl exec_copy_stub_start\n"
        "exec_copy_stub_start:\n"
        ".globl exec_copy_answer_trampoline\n"
        "exec_copy_answer_trampoline:\n"
        "  mov w0, #42\n"
        "  ret\n"
        ".globl exec_copy_value_trampoline\n"
        "exec_copy_value_trampoline:\n"
        "  adr x9, exec_copy_value_trampoline\n"
        "  and x9, x9, #0xfffffffffffc0000\n"
        "  add x9, x9, #0x20, lsl #12\n"
        "  ldr w0, [x9]\n"
        "  ret\n"
        ".globl exec_copy_stub_end\n"
        "exec_copy_stub_end:\n");
extern const char exec_copy_stub_start[], exec_copy_stub_end[], exec_copy_answer_trampoline[],
    exec_copy_value_trampoline[];

static const uintptr_t trampoline_page = 64 * 1024, rx_size = 2 * 64 * 1024, rw_size = 64 * 1024;
static const uintptr_t mapping_size = 3 * 64 * 1024, mapping_alignment = 256 * 1024;

/// VirtualMemory::AllocateAligned: a read-write mapping at `mapping_alignment`, trimmed out of a larger one.
static char *allocate_mapping(void) {
    const uintptr_t page = (uintptr_t)sysconf(_SC_PAGESIZE), allocated = mapping_size + mapping_alignment - page;
    char *const raw = mmap(NULL, allocated, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (raw == MAP_FAILED) return NULL;
    const uintptr_t base = (uintptr_t)raw;
    const uintptr_t aligned = (base + mapping_alignment - 1) & ~(mapping_alignment - 1);
    if (aligned > base) munmap(raw, aligned - base);
    if (base + allocated > aligned + mapping_size) {
        munmap((void *)(aligned + mapping_size), base + allocated - aligned - mapping_size);
    }
    return (char *)aligned;
}

static int call(const char *mapping, const char *page_start, const char *trampoline) {
    return ((int (*)(void))(uintptr_t)(mapping + (trampoline - page_start)))();
}

/// Copies the stub as Dart does and makes it executable; `change` alters one instruction of the copy first
/// (`mov w0, #42` becomes `mov w0, #43`). 0, or the errno of the mprotect.
static int copy_stub(char *mapping, const char **page_start, uintptr_t *length, int change) {
    const uintptr_t page = (uintptr_t)sysconf(_SC_PAGESIZE);
    *page_start = (const char *)((uintptr_t)exec_copy_stub_start & ~(page - 1));
    const uintptr_t size = (uintptr_t)(exec_copy_stub_end - *page_start);
    *length = (size + page - 1) & ~(page - 1);
    memcpy(mapping, *page_start, size);
    if (change) {
        uint32_t instruction;
        char *const at = mapping + (exec_copy_answer_trampoline - *page_start);
        memcpy(&instruction, at, sizeof instruction);
        instruction += 1u << 5;  // the immediate of movz w0, #imm16
        memcpy(at, &instruction, sizeof instruction);
    }
    return mprotect(mapping, *length, PROT_READ | PROT_EXEC) == 0 ? 0 : errno;
}

int main(void) {
    printf("stub of %s, a trampoline page of %u KiB\n",
           exec_copy_stub_end - exec_copy_stub_start == 28 ? "28 bytes" : "another size",
           (unsigned)(trampoline_page / 1024));

    char *mapping = allocate_mapping();
    const char *page_start;
    uintptr_t length;
    if (mapping == NULL) {
        printf("no mapping\n");
        return 1;
    }
    *(volatile uint32_t *)(mapping + rx_size) = 1234;
    const int error = copy_stub(mapping, &page_start, &length, 0);
    if (error == 0) {
        __builtin___clear_cache(mapping, mapping + length);
        printf("copied stub, read-execute: its trampolines answer %d and %d, the word in its read-write area\n",
               call(mapping, page_start, exec_copy_answer_trampoline),
               call(mapping, page_start, exec_copy_value_trampoline));
        *(volatile uint32_t *)(mapping + rx_size) = 5678;
        printf("after a write to the read-write area: %d\n", call(mapping, page_start, exec_copy_value_trampoline));
    } else {
        printf("copied stub, read-execute: refused with %s\n", error == EACCES ? "EACCES" : "another errno");
    }
    munmap(mapping, mapping_size);

    mapping = allocate_mapping();
    if (mapping == NULL) {
        printf("no mapping\n");
        return 1;
    }
    const int changed_error = copy_stub(mapping, &page_start, &length, 1);
    int changed_answer = 0;
    if (changed_error == 0) {
        __builtin___clear_cache(mapping, mapping + length);
        changed_answer = call(mapping, page_start, exec_copy_answer_trampoline);
    }
    printf("a changed copy: %s\n", changed_error == EACCES ? "its own answer or EACCES"
                                   : changed_error != 0     ? "another errno"
                                   : changed_answer == 43   ? "its own answer or EACCES"
                                                            : "the code it was copied from");
    munmap(mapping, mapping_size);
    (void)rw_size;
    printf("done\n");
    return 0;
}
