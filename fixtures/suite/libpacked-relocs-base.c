// libpr-base.so, the library that libpacked-relocs.c's three builds take symbols from: a variable, a function and a
// thread-local variable, so their relocations name symbols of another object.
__thread int pr_base_tls = 9;
int pr_base_value = 42;

int pr_base_get(void) {
    return pr_base_value;
}
