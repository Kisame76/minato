// libpdfclient's linearization rule (framework/native/pdfclient/linearized.h) on the host, under ASan and UBSan
// (tools/framework-host-check.sh): files whose first object passes pdfium's CPDF_LinearizedHeader rule, each
// condition of it broken once, and hostile bytes (truncated at every length, deep nesting, unterminated strings).
#include "linearized.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace {

int failures = 0;

void expect(bool got, bool want, const char *what) {
    if (got != want) {
        std::printf("FAIL: %s: %s, expected %s\n", what, got ? "linearized" : "not", want ? "linearized" : "not");
        failures++;
    }
}

// A file whose first object is `dict` and whose size is what its /L says when `fit` (the rest padded with spaces).
std::string file(const std::string &prefix, const std::string &dict, size_t size) {
    std::string text = prefix + "%PDF-1.7\n%\xe2\xe3\xcf\xd3\n1 0 obj\n" + dict + "\nendobj\n";
    if (text.size() < size) {
        text.append(size - text.size(), ' ');
    }
    return text;
}

bool check(const std::string &text, int64_t size) {
    return minato::pdf::linearized(reinterpret_cast<const uint8_t *>(text.data()), text.size(), size);
}

const char *kGood = "<< /Linearized 1 /L 2000 /H [ 600 120 ] /O 4 /E 1500 /N 3 /T 1900 >>";

}  // namespace

int main() {
    expect(check(file("", kGood, 2000), 2000), true, "a linearization dictionary");
    expect(check(file("", "<</Linearized 1.0/L 2000/H[600 120]/O 4/E 1500/N 3/T 1900/P 0>>", 2000), 2000), true,
           "without white space, /P 0");
    expect(check(file("", "<< /Linearized 1 /L 2000 /O 4 /E 1500 /N 1 /T 1900 >>", 2000), 2000), true, "no /H");
    expect(check(file("", "<< /Linearized 1 % a comment\n /L 2000 /O 4 /E 1500 /N 3 /T 1900 /X (a (nested) \\) "
                          "string) /Y <0a0b> /Z [ 1 [ 2 ] << /A /B >> ] /R 5 0 R >>", 2000), 2000), true,
           "comments, strings, arrays, a reference elsewhere");
    // pdfium's offsets count from the header: 7 bytes before it.
    expect(check(file("garbage", kGood, 2007), 2007), true, "bytes before the header");

    expect(check(file("", kGood, 2000), 2001), false, "/L not the file's size");
    expect(check(file("", "<< /L 2000 /H [ 600 120 ] /O 4 /E 1500 /N 3 /T 1900 >>", 2000), 2000), false,
           "no /Linearized");
    for (const char *missing : {"/L 2000", "/O 4", "/E 1500", "/N 3", "/T 1900"}) {
        std::string dict = kGood;
        dict.erase(dict.find(missing), strlen(missing));
        expect(check(file("", dict, 2000), 2000), false, missing);
    }
    expect(check(file("", "<< /Linearized 1 /L 2000 /O 4 /E 1500 /N 3 /T 1900.5 >>", 2000), 2000), false,
           "/T a real");
    expect(check(file("", "<< /Linearized 1 /L 2000 /O 4 /E 1500 /N 3 /T 7 0 R >>", 2000), 2000), false,
           "/T a reference");
    expect(check(file("", "<< /Linearized 1 /L 2000 /O 4 /E 1500 /N 0 /T 1900 >>", 2000), 2000), false, "/N 0");
    expect(check(file("", "<< /Linearized 1 /L 2000 /O 4 /E 1500 /N 3 /T 1900 /P 3 >>", 2000), 2000), false,
           "/P not below /N");
    expect(check(file("", "<< /Linearized 1 /L 2000 /O 4 /E 1500 /N 3 /T 1900 /P -1 >>", 2000), 2000), false,
           "/P below 0");
    expect(check(file("", "<< /Linearized 1 /L 2000 /O 4 /E 2000 /N 3 /T 1900 >>", 2000), 2000), false,
           "/E at the size");
    expect(check(file("", "<< /Linearized 1 /L 2000 /O 4 /E 1500 /N 3 /T 2000 >>", 2000), 2000), false,
           "/T at the size");
    expect(check(file("", "<< /Linearized 1 /L 2000 /O 25165825 /E 1500 /N 3 /T 1900 >>", 2000), 2000), false,
           "/O above 24 Mi");
    expect(check(file("", "<< /Linearized 1 /L 2000 /H [ 2000 1 ] /O 4 /E 1500 /N 3 /T 1900 >>", 2000), 2000),
           false, "the hints at the size");
    expect(check(file("", "<< /Linearized 1 /L 2000 /H [ 2000 1 7 ] /O 4 /E 1500 /N 3 /T 1900 >>", 2000), 2000),
           true, "/H of 3 numbers is no hint range");
    expect(check(file("", "<< /Linearized 1 /L 99999999999 /O 4 /E 1500 /N 3 /T 1900 >>", 2000), 2000), false,
           "/L past an int");
    std::string no_endobj = file("", kGood, 2000);
    no_endobj.replace(no_endobj.find("endobj"), 6, "stream");
    expect(check(no_endobj, 2000), false, "no endobj");
    std::string late = std::string(1100, ' ') + file("", kGood, 2000);
    expect(check(late, static_cast<int64_t>(late.size())), false, "the header after 1024 bytes");

    // Hostile: every prefix of a good file (no read past its end under ASan), deep nesting, open strings and
    // dictionaries, an empty buffer.
    // A prefix holds the answer once it holds the first object's "endobj".
    const std::string good = file("", kGood, 2000);
    const size_t end = good.find("endobj") + 6;
    for (size_t length = 0; length < end + 40; length++) {
        std::vector<uint8_t> copy(good.begin(), good.begin() + static_cast<std::ptrdiff_t>(length));
        expect(minato::pdf::linearized(copy.data(), copy.size(), 2000), length >= end, "a prefix");
    }
    std::string deep = "<< /Linearized 1 /X " + std::string(5000, '[') + " >>";
    expect(check(file("", deep, 6000), 6000), false, "5000 nested arrays");
    expect(check(file("", "<< /Linearized 1 /X (open", 2000), 2000), false, "an open string");
    expect(check(file("", "<< /Linearized 1 /X <0a", 2000), 2000), false, "an open hex string");
    expect(check(file("", "<< /Linearized 1 /X (a\\", 2000), 2000), false, "a backslash at the end");
    expect(minato::pdf::linearized(nullptr, 0, 0), false, "no bytes");

    if (failures == 0) {
        std::printf("pdf_linearized_test: all passed\n");
        return 0;
    }
    return 1;
}
