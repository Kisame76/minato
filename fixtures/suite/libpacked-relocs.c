// One source linked three ways (fixtures/CMakeLists.txt): plain RELA, Android's packed relocations (APS2) and APS2
// with the relative relocations in RELR. Each build checks every kind of dynamic relocation it holds and prints the
// same lines, so a relocation that a loader applies wrong or not at all shows as a differing line: relative ones
// to the library's own data and functions, absolute ones and GOT entries against symbols of libc and of
// libpr-base.so (one with an addend), an undefined weak symbol, an ifunc and thread-local variables.
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define CAT2(a, b) a##b
#define CAT(a, b) CAT2(a, b)
#define NAME(name) CAT(name, SUFFIX)

extern char **environ;
extern int pr_base_value;
extern __thread int pr_base_tls;
int pr_base_get(void);
int pr_missing(void) __attribute__((weak));

// The tables are exported, so that the compiler cannot read them at compile time: each entry stays a relocation.
// Relative relocations: a table long enough that the packer groups it, with an addend per entry.
static int values[48];
#define P4(i) &values[i], &values[i + 1], &values[i + 2], &values[i + 3]
int *NAME(pr_pointers)[48] = {P4(0),  P4(4),  P4(8),  P4(12), P4(16), P4(20),
                              P4(24), P4(28), P4(32), P4(36), P4(40), P4(44)};

static int one(void) { return 1; }
static int two(void) { return 2; }
static int three(void) { return 3; }
int (*NAME(pr_functions)[6])(void) = {one, two, three, one, two, three};

// Absolute relocations against other objects' symbols, one with an addend, and against an undefined weak one.
size_t (*NAME(pr_strlen))(const char *) = strlen;
char ***NAME(pr_environ) = &environ;
const char *NAME(pr_past_environ) = (const char *)&environ + 8;
int *NAME(pr_base_value_pointer) = &pr_base_value;
int (*NAME(pr_base_get_pointer))(void) = pr_base_get;
int (*NAME(pr_missing_pointer))(void) = pr_missing;

// An ifunc of the library's own (hidden, so an IRELATIVE relocation); its address comes from its resolver, which
// picks by the CPU's features (both give 7), so that the compiler cannot pick at compile time.
static int ifunc_value(void) { return 7; }
static int ifunc_other(void) { return 7; }
static void *resolve_ifunc(uint64_t hwcap) {
    return (hwcap & 2 /* HWCAP_ASIMD */) != 0 ? (void *)ifunc_value : (void *)ifunc_other;
}
__attribute__((visibility("hidden"))) int pr_ifunc(void) __attribute__((ifunc("resolve_ifunc")));
int (*NAME(pr_ifunc_pointer))(void) = pr_ifunc;

static __thread int counter = 5;

void NAME(pr_report)(const char *name) {
    int matched = 0;
    for (int i = 0; i < 48; ++i) matched += NAME(pr_pointers)[i] == &values[i];
    int sum = 0;
    for (int i = 0; i < 6; ++i) sum += NAME(pr_functions)[i]();
    printf("%s relative: %d/48 %d\n", name, matched, sum);
    // &environ in code comes from a GOT entry, the pointers from absolute relocations.
    printf("%s absolute: %s %s %s\n", name, NAME(pr_strlen)("packed") == 6 ? "strlen" : "wrong",
           NAME(pr_environ) == &environ && *NAME(pr_environ) == environ ? "environ" : "wrong",
           NAME(pr_past_environ) == (const char *)&environ + 8 ? "addend" : "wrong");
    printf("%s base: %d %d %d %s\n", name, *NAME(pr_base_value_pointer), NAME(pr_base_get_pointer)(), pr_base_get(),
           NAME(pr_base_value_pointer) == &pr_base_value ? "same" : "differ");
    printf("%s weak: %s %s\n", name, NAME(pr_missing_pointer) == NULL ? "null" : "set",
           &pr_missing == NULL ? "null" : "set");
    printf("%s ifunc: %d %d\n", name, NAME(pr_ifunc_pointer)(), pr_ifunc());
    ++counter;
    printf("%s tls: %d %d\n", name, counter, pr_base_tls);
}
