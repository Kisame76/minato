package io.github.kisame76.minato.test.elfselfparse;

import android.app.Application;
import android.util.Log;

/**
 * The ELF self-parse test: loads its JNI library, which finds libc, libm, libdl, liblog and itself the way a crash
 * reporter or an in-memory symbol resolver does, and logs, per library, what each step found: the name
 * dl_iterate_phdr, dladdr and /proc/self/maps give, the ELF header from the file and through process_vm_readv, the
 * dynamic section and a known symbol through each hash table. Forms and agreements only, never a path or an address.
 * The stored variant (package ".stored") logs under its own tag.
 */
public class ElfSelfParseApplication extends Application {
    private static native String walk();

    @Override
    public void onCreate() {
        super.onCreate();
        String tag = getPackageName().endsWith(".stored") ? "elf-self-parse-test-stored" : "elf-self-parse-test";
        System.loadLibrary("elf-self-parse-test");
        for (String line : walk().split("\n")) {
            Log.i(tag, line);
        }
        Log.i(tag, "done");
    }
}
