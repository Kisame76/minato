// Libraries with Android's packed relocations (APS2), next to the same source linked with plain RELA: one build is
// linked in and two are loaded with dlopen, and each checks its relocations (libpacked-relocs.c). Every line must be
// the same for all three and as on Android.
#include <dlfcn.h>
#include <stdio.h>

void pr_report_aps2(const char *name);

static void report(const char *file, const char *function, const char *name) {
    void *library = dlopen(file, RTLD_NOW);
    if (library == NULL) {
        printf("%s: %s\n", name, dlerror());
        return;
    }
    void (*report_function)(const char *) = (void (*)(const char *))dlsym(library, function);
    if (report_function == NULL) {
        printf("%s: no %s\n", name, function);
        return;
    }
    report_function(name);
}

int main(void) {
    pr_report_aps2("aps2");
    report("libpr-rela.so", "pr_report_rela", "rela");
    report("libpr-relr.so", "pr_report_relr", "aps2+relr");
    return 0;
}
