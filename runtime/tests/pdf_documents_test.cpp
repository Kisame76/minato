// Checks the guest's PDF documents (android.graphics.pdf): pdf's operations through the syscall dispatcher, as the
// framework's PdfRenderer natives make them, against a fake host reader: the IDs the runtime keeps, the descriptor
// the host reads (the runtime's duplicate, which leaves the guest's offset alone), the checks that keep the host sound
// against hostile values, a render that the host draws into the runtime's staging and that reaches only the clip of
// the guest's bitmap, in bands, an unwritable bitmap that costs an -EFAULT, and a CLOSE that waits for the call still
// in the host. graphics/host's reader on CoreGraphics is checked by pdf_documents_host_test and the fixture pdf-test
// against Android 15.
#include "APKRuntime/apkrt.h"
#include "APKRuntime/guest_interface.h"
#include "descriptors.h"
#include "syscall_frame.h"
#include "syscalls.h"

#include "check.h"

#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>

#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <limits>
#include <map>
#include <mutex>
#include <regex>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#ifndef APKRT_RUNTIME_DIR
#error "APKRT_RUNTIME_DIR names runtime/, for the NR numbers' check"
#endif

namespace {

constexpr std::int64_t eacces = 13, ebadf = 9, ebadmsg = 74, ebusy = 16, efault = 14, eio = 5, einval = 22,
                       enosys = 38, espipe = 29;
constexpr std::uint64_t linux_close = 57;

std::int64_t syscall(std::uint64_t number, std::uint64_t a = 0, std::uint64_t b = 0) {
    apkrt_syscall_frame frame{};
    frame.x[0] = a;
    frame.x[1] = b;
    frame.x[8] = number;
    apkrt_syscall_dispatch(&frame);
    return static_cast<std::int64_t>(frame.x[0]);
}

std::int64_t call(std::uint64_t op, apkrt_pdf &pdf) {
    return syscall(APKRT_NR_PDF, op, reinterpret_cast<std::uint64_t>(&pdf));
}

/// A fake host reader, with a log of the calls, for any thread.
struct Fake {
    struct Document {
        int fd = -1;
        std::int64_t size = 0;
        std::string bytes;     // what the descriptor read at offsets 0 to size
        std::string password;  // "<none>" for NULL
        bool closed = false;
        int calls_running = 0;
    };
    struct Render {
        std::uint32_t width, height, stride, flags;
        double matrix[6];
    };
    std::mutex mutex;
    std::map<std::uint64_t, Document> documents;
    std::vector<Render> renders;
    std::uint64_t next = 900;
    int open_answer = 0, page_answer = 0, overlaps = 0;
    std::uint64_t open_handle = 0;  // not 0: the handle open gives, against the contract
    bool zero_handle = false;       // open gives the handle 0, against the contract
    std::uint32_t pages = 3, flags = APKRT_PDF_SCALE_FOR_PRINTING;
    apkrt_pdf_page size{200, 100, 0};
    bool hold_render = false, render_entered = false;
    std::condition_variable render_changed;

    void reset() {
        const std::lock_guard hold(mutex);
        documents.clear();
        renders.clear();
        open_answer = page_answer = overlaps = 0;
        open_handle = 0;
        zero_handle = false;
        pages = 3, flags = APKRT_PDF_SCALE_FOR_PRINTING;
        size = {200, 100, 0};
        hold_render = render_entered = false;
    }

    Document &newest() {
        const std::lock_guard hold(mutex);
        return documents.rbegin()->second;
    }
};

Fake fake;

/// Counts a call into the fake for the close's overlap check.
struct Running {
    explicit Running(std::uint64_t handle) : handle(handle) {
        const std::lock_guard hold(fake.mutex);
        Fake::Document &document = fake.documents.at(handle);
        if (document.closed) fake.overlaps++;
        document.calls_running++;
    }
    ~Running() {
        const std::lock_guard hold(fake.mutex);
        fake.documents.at(handle).calls_running--;
    }
    std::uint64_t handle;
};

int fake_open(void *, int fd, std::int64_t size, const char *password, std::size_t password_size,
              std::uint64_t *handle, std::uint32_t *pages, std::uint32_t *flags) {
    const std::lock_guard hold(fake.mutex);
    if (fake.open_answer != 0) return fake.open_answer;
    Fake::Document document;
    document.fd = fd;
    document.size = size;
    document.bytes.resize(static_cast<std::size_t>(size));
    CHECK(pread(fd, document.bytes.data(), document.bytes.size(), 0) == size);
    document.password = password == nullptr ? "<none>" : std::string(password, password_size);
    *handle = fake.zero_handle ? 0 : fake.open_handle != 0 ? fake.open_handle : fake.next++;
    *pages = fake.pages;
    *flags = fake.flags;
    fake.documents[*handle] = document;
    return 0;
}

int fake_page(void *, std::uint64_t handle, std::uint32_t page, apkrt_pdf_page *size) {
    Running running(handle);
    const std::lock_guard hold(fake.mutex);
    CHECK(page < fake.pages);
    *size = fake.size;
    return fake.page_answer;
}

/// Draws by adding 1 to every byte it is given, so that the guest's pixels must have been copied in first.
int fake_render(void *, std::uint64_t handle, std::uint32_t, const apkrt_pdf_target *target) {
    Running running(handle);
    {
        std::unique_lock hold(fake.mutex);
        fake.render_entered = true;
        fake.render_changed.notify_all();
        fake.render_changed.wait(hold, [] { return !fake.hold_render; });
        Fake::Render render{target->width, target->height, target->stride, target->flags, {}};
        std::memcpy(render.matrix, target->matrix, sizeof render.matrix);
        fake.renders.push_back(render);
    }
    auto *pixels = static_cast<unsigned char *>(target->pixels);
    for (std::uint32_t y = 0; y < target->height; ++y) {
        for (std::uint32_t x = 0; x < target->width * 4; ++x) {
            pixels[static_cast<std::size_t>(y) * target->stride + x]++;
        }
    }
    return 0;
}

void fake_close(void *, std::uint64_t handle) {
    const std::lock_guard hold(fake.mutex);
    Fake::Document &document = fake.documents.at(handle);
    if (document.calls_running != 0) fake.overlaps++;
    document.closed = true;
}

const apkrt_pdf_documents table{fake_open, fake_page, fake_render, fake_close, nullptr};

void use_fake() {
    fake.reset();
    CHECK(apkrt_set_pdf_documents(&table) == 0);
}

/// A guest descriptor of a file of `bytes`, its offset at `offset`.
int guest_file(const std::string &bytes, off_t offset = 0) {
    char name[] = "/tmp/pdf-documents-test-XXXXXX";
    const int host = mkstemp(name);
    CHECK(host >= 0);
    unlink(name);
    CHECK(write(host, bytes.data(), bytes.size()) == static_cast<ssize_t>(bytes.size()));
    CHECK(lseek(host, offset, SEEK_SET) == offset);
    const long guest = apkrt::descriptors::add(host, /*close_on_exec=*/true);
    CHECK(guest >= 0);
    return static_cast<int>(guest);
}

/// An open document of a new guest file, or of `fd`.
apkrt_pdf opened(int fd = -1) {
    apkrt_pdf pdf{};
    pdf.fd = fd >= 0 ? fd : guest_file("%PDF-1.4 bytes");
    CHECK(call(APKRT_PDF_OPEN, pdf) == 0);
    CHECK(pdf.id != 0);
    return pdf;
}

void close_pdf(apkrt_pdf &pdf) {
    CHECK(call(APKRT_PDF_CLOSE, pdf) == 0);
    CHECK(syscall(linux_close, static_cast<std::uint64_t>(pdf.fd)) == 0);
}

/// A guest bitmap of `width` x `height` RGBA_8888 pixels, rows `stride` bytes apart, every byte 10.
struct Bitmap {
    Bitmap(std::uint32_t width, std::uint32_t height, std::uint32_t stride)
        : width(width), height(height), stride(stride), bytes(static_cast<std::size_t>(height) * stride, 10) {}
    std::uint32_t width, height, stride;
    std::vector<unsigned char> bytes;

    void ask(apkrt_pdf &pdf, int left, int top, int right, int bottom) {
        pdf.data = reinterpret_cast<std::uint64_t>(bytes.data());
        pdf.size = bytes.size();
        pdf.width = width, pdf.height = height, pdf.stride = stride;
        pdf.left = left, pdf.top = top, pdf.right = right, pdf.bottom = bottom;
        const double identity[6] = {1, 0, 0, 0, 1, 0};
        std::memcpy(pdf.matrix, identity, sizeof identity);
    }

    /// Whether every pixel inside the clip got 1 more (11), and every other byte, the stride's padding too, is 10.
    bool drawn_only(int left, int top, int right, int bottom) const {
        for (std::uint32_t y = 0; y < height; ++y) {
            for (std::uint32_t x = 0; x < stride; ++x) {
                const bool inside = static_cast<int>(y) >= top && static_cast<int>(y) < bottom &&
                                    static_cast<int>(x) >= left * 4 && static_cast<int>(x) < right * 4;
                if (bytes[static_cast<std::size_t>(y) * stride + x] != (inside ? 11 : 10)) return false;
            }
        }
        return true;
    }
};

TEST(the_nr_number_is_the_only_one_of_its_value) {
    std::map<long, std::set<std::string>> numbers;
    const std::regex define(R"(#define\s+(APKRT_NR_\w+)\s+(\d+))");
    for (const char *name : {"include/APKRuntime/guest_interface.h", "src/loader_syscalls.h"}) {
        std::ifstream file(std::string(APKRT_RUNTIME_DIR) + "/" + name);
        CHECK(file.good());
        std::stringstream text;
        text << file.rdbuf();
        const std::string all = text.str();
        for (std::sregex_iterator it(all.begin(), all.end(), define), end; it != end; ++it) {
            numbers[std::stol((*it)[2].str())].insert((*it)[1].str());
        }
    }
    CHECK(numbers.count(APKRT_NR_PDF) == 1 && numbers[APKRT_NR_PDF].size() == 1);
}

TEST(without_host_documents_nothing_opens_and_a_partial_table_is_refused) {
    CHECK(apkrt_set_pdf_documents(nullptr) == 0);
    apkrt_pdf pdf{};
    pdf.fd = guest_file("%PDF");
    CHECK(call(APKRT_PDF_OPEN, pdf) == -enosys);
    CHECK(pdf.id == 0);
    for (std::size_t at = 0; at < 4; at++) {
        apkrt_pdf_documents partial = table;
        reinterpret_cast<void **>(&partial)[at] = nullptr;
        CHECK(apkrt_set_pdf_documents(&partial) == -1);
    }
    CHECK(syscall(linux_close, static_cast<std::uint64_t>(pdf.fd)) == 0);
}

TEST(open_gives_the_host_its_own_duplicate_and_leaves_the_guests_offset) {
    use_fake();
    apkrt_pdf pdf{};
    pdf.fd = guest_file("%PDF-1.4 whole file", /*offset=*/5);
    const char password[] = "minato";
    pdf.data = reinterpret_cast<std::uint64_t>(password);
    pdf.size = 6;
    CHECK(call(APKRT_PDF_OPEN, pdf) == 0);
    CHECK(pdf.id != 0 && pdf.pages == 3 && pdf.flags == APKRT_PDF_SCALE_FOR_PRINTING);
    const int guest_host = apkrt::descriptors::get(pdf.fd)->host();
    const Fake::Document document = fake.newest();
    CHECK(document.fd != guest_host && document.size == 19 && document.bytes == "%PDF-1.4 whole file");
    CHECK(document.password == "minato");
    CHECK(lseek(guest_host, 0, SEEK_CUR) == 5);  // the guest's offset, untouched
    CHECK(syscall(linux_close, static_cast<std::uint64_t>(pdf.fd)) == 0);  // the duplicate stays
    CHECK(fcntl(document.fd, F_GETFD) >= 0);
    const std::uint64_t first = pdf.id;
    CHECK(call(APKRT_PDF_CLOSE, pdf) == 0);
    CHECK(fcntl(document.fd, F_GETFD) == -1);  // closed once the host's document has gone
    CHECK(call(APKRT_PDF_CLOSE, pdf) == -ebadf);
    apkrt_pdf second = opened();
    CHECK(second.id > first && fake.newest().password == "<none>");
    close_pdf(second);
}

TEST(open_refuses_what_the_host_must_never_see_and_passes_its_answers_on) {
    use_fake();
    apkrt_pdf pdf{};
    pdf.fd = guest_file("%PDF");
    CHECK(call(0, pdf) == -einval);
    CHECK(call(APKRT_PDF_CLOSE + 1, pdf) == -einval);
    CHECK(syscall(std::uint64_t{APKRT_NR_PDF}, std::uint64_t{APKRT_PDF_OPEN}) == -efault);  // struct at 0
    pdf.reserved = 1;
    CHECK(call(APKRT_PDF_OPEN, pdf) == -einval);
    pdf.reserved = 0, pdf.reserved2 = 1;
    CHECK(call(APKRT_PDF_OPEN, pdf) == -einval);
    pdf.reserved2 = 0;
    std::string password(APKRT_PDF_MAX_PASSWORD + 1, 'p');
    pdf.data = reinterpret_cast<std::uint64_t>(password.data());
    pdf.size = password.size();
    CHECK(call(APKRT_PDF_OPEN, pdf) == -einval);
    const char with_nul[] = "ab\0c";
    pdf.data = reinterpret_cast<std::uint64_t>(with_nul), pdf.size = 4;
    CHECK(call(APKRT_PDF_OPEN, pdf) == -einval);
    void *unreadable = mmap(nullptr, 16384, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0);
    pdf.data = reinterpret_cast<std::uint64_t>(unreadable), pdf.size = 4;
    CHECK(call(APKRT_PDF_OPEN, pdf) == -efault);
    pdf.data = 0, pdf.size = 0;
    const int file = pdf.fd;
    pdf.fd = 31000;
    CHECK(call(APKRT_PDF_OPEN, pdf) == -ebadf);
    int ends[2];
    CHECK(pipe(ends) == 0);
    pdf.fd = static_cast<int>(apkrt::descriptors::add(ends[0], /*close_on_exec=*/true));
    CHECK(call(APKRT_PDF_OPEN, pdf) == -espipe);
    CHECK(syscall(linux_close, static_cast<std::uint64_t>(pdf.fd)) == 0);
    ::close(ends[1]);
    pdf.fd = file;
    CHECK(fake.documents.empty());  // none of these reached the host
    for (const int answer : {-static_cast<int>(eacces), -static_cast<int>(ebadmsg), -static_cast<int>(eio)}) {
        fake.open_answer = answer;
        CHECK(call(APKRT_PDF_OPEN, pdf) == answer && pdf.id == 0);
    }
    fake.open_answer = 1;
    CHECK(call(APKRT_PDF_OPEN, pdf) == -eio);
    fake.open_answer = 0;
    fake.flags = 8;  // a flag the contract does not have: the document goes again
    CHECK(call(APKRT_PDF_OPEN, pdf) == -eio && pdf.id == 0 && fake.newest().closed);
    fake.flags = 0;
    fake.zero_handle = true;  // no handle: nothing to close (the fake's close of 0 would throw)
    CHECK(call(APKRT_PDF_OPEN, pdf) == -eio && pdf.id == 0);
    fake.zero_handle = false;
    fake.pages = 3000000000u;  // more pages than the guest's int holds: INT32_MAX of them
    CHECK(call(APKRT_PDF_OPEN, pdf) == 0 && pdf.pages == INT32_MAX);
    CHECK(call(APKRT_PDF_CLOSE, pdf) == 0);
    CHECK(syscall(linux_close, static_cast<std::uint64_t>(file)) == 0);
    munmap(unreadable, 16384);
}

TEST(pages_are_checked_both_ways) {
    use_fake();
    apkrt_pdf pdf = opened();
    pdf.page = 3;
    CHECK(call(APKRT_PDF_PAGE, pdf) == -einval);
    pdf.page = 2;
    fake.size = {612.5, 792, 90};
    CHECK(call(APKRT_PDF_PAGE, pdf) == 0);
    CHECK(pdf.page_width == 612.5 && pdf.page_height == 792 && pdf.rotation == 90);
    fake.size = {std::numeric_limits<double>::infinity(), -3, 0};
    CHECK(call(APKRT_PDF_PAGE, pdf) == 0);
    CHECK(pdf.page_width == 0 && pdf.page_height == 0);  // never a value whose cast is undefined
    fake.size = {4294967296.0, 1e300, 0};
    CHECK(call(APKRT_PDF_PAGE, pdf) == 0);
    CHECK(pdf.page_width == INT32_MAX && pdf.page_height == INT32_MAX);  // nor one past the guest's int
    fake.size = {1, 1, 45};
    CHECK(call(APKRT_PDF_PAGE, pdf) == -eio);
    fake.size = {1, 1, 0};
    fake.page_answer = -static_cast<int>(ebadmsg);
    CHECK(call(APKRT_PDF_PAGE, pdf) == -ebadmsg);
    fake.page_answer = 0;
    const std::uint64_t id = pdf.id;
    close_pdf(pdf);
    pdf.id = id;
    CHECK(call(APKRT_PDF_PAGE, pdf) == -ebadf);
}

TEST(render_draws_over_the_guests_pixels_inside_the_clip_only) {
    use_fake();
    apkrt_pdf pdf = opened();
    Bitmap bitmap(20, 10, 96);  // 16 bytes of padding per row
    bitmap.ask(pdf, 3, 2, 15, 7);
    pdf.page = 1;
    pdf.flags = APKRT_PDF_RENDER_PRINT;
    pdf.matrix[0] = 2, pdf.matrix[2] = 7, pdf.matrix[4] = 3, pdf.matrix[5] = 11;
    CHECK(call(APKRT_PDF_RENDER, pdf) == 0);
    CHECK(bitmap.drawn_only(3, 2, 15, 7));
    CHECK(fake.renders.size() == 1);
    const Fake::Render &render = fake.renders[0];
    CHECK(render.width == 12 && render.height == 5 && render.stride == 48 && render.flags == APKRT_PDF_RENDER_PRINT);
    CHECK(render.matrix[0] == 2 && render.matrix[4] == 3);
    CHECK(render.matrix[2] == 7 - 3 && render.matrix[5] == 11 - 2);  // the clip's corner is the staging's origin
    close_pdf(pdf);
}

TEST(render_refuses_bitmaps_clips_matrices_and_flags_that_do_not_hold) {
    use_fake();
    apkrt_pdf pdf = opened();
    Bitmap bitmap(8, 4, 32);
    const auto refused = [&](auto change, std::int64_t answer) {
        apkrt_pdf asked = pdf;
        bitmap.ask(asked, 0, 0, 8, 4);
        change(asked);
        return call(APKRT_PDF_RENDER, asked) == answer;
    };
    CHECK(refused([](apkrt_pdf &a) { a.flags = 4; }, -einval));
    CHECK(refused([](apkrt_pdf &a) { a.width = 0; }, -einval));
    CHECK(refused([](apkrt_pdf &a) { a.height = 0; }, -einval));
    CHECK(refused([](apkrt_pdf &a) { a.stride = 31; }, -einval));
    CHECK(refused([](apkrt_pdf &a) { a.size = 3 * 32 + 31; }, -einval));
    CHECK(refused([](apkrt_pdf &a) { a.size = 3 * 32 + 32; }, 0));  // the last row needs only its pixels
    CHECK(refused([](apkrt_pdf &a) { a.height = 0xffffffff, a.stride = 0xffffffff, a.bottom = 4; }, -einval));
    CHECK(refused([](apkrt_pdf &a) { a.left = -1; }, -einval));
    CHECK(refused([](apkrt_pdf &a) { a.right = 9; }, -einval));
    CHECK(refused([](apkrt_pdf &a) { a.bottom = 5; }, -einval));
    CHECK(refused([](apkrt_pdf &a) { a.left = 4, a.right = 4; }, -einval));
    CHECK(refused([](apkrt_pdf &a) { a.top = 3, a.bottom = 2; }, -einval));
    CHECK(refused([](apkrt_pdf &a) { a.matrix[1] = std::nan(""); }, -einval));
    CHECK(refused([](apkrt_pdf &a) { a.matrix[5] = std::numeric_limits<double>::infinity(); }, -einval));
    CHECK(refused([](apkrt_pdf &a) { a.matrix[0] = 0, a.matrix[4] = 5; }, -einval));  // not invertible
    CHECK(refused([](apkrt_pdf &a) { a.matrix[0] = 1e200, a.matrix[4] = 1e200; }, -einval));
    CHECK(refused([](apkrt_pdf &a) { a.page = 3; }, -einval));
    CHECK(refused([](apkrt_pdf &a) { a.data = 0; }, -efault));
    CHECK(refused([](apkrt_pdf &a) { a.data = ~std::uint64_t{0} - 8; }, -efault));  // it would wrap around
    CHECK(refused([](apkrt_pdf &a) { a.id = a.id + 1000; }, -ebadf));
    CHECK(fake.renders.size() == 1);  // only the one that holds reached the host
    close_pdf(pdf);
}

TEST(a_large_clip_is_drawn_in_bands_within_the_limit) {
    use_fake();
    apkrt_pdf pdf = opened();
    const std::uint32_t width = 4096, height = 2100;  // 16 KiB rows: 2048 rows a band, then 52
    Bitmap bitmap(width, height, width * 4);
    bitmap.ask(pdf, 0, 0, static_cast<int>(width), static_cast<int>(height));
    pdf.matrix[5] = 1;
    CHECK(call(APKRT_PDF_RENDER, pdf) == 0);
    CHECK(fake.renders.size() == 2);
    CHECK(fake.renders[0].height == 2048 && fake.renders[1].height == 52);
    CHECK(fake.renders[0].matrix[5] == 1 && fake.renders[1].matrix[5] == 1 - 2048.0);
    CHECK(static_cast<std::uint64_t>(fake.renders[0].height) * fake.renders[0].stride <= APKRT_PDF_BAND_BYTES);
    CHECK(bitmap.drawn_only(0, 0, static_cast<int>(width), static_cast<int>(height)));
    Bitmap wide(static_cast<std::uint32_t>(APKRT_PDF_BAND_BYTES / 4 + 1), 1, 0);
    wide.stride = wide.width * 4;
    wide.ask(pdf, 0, 0, static_cast<int>(wide.width), 1);
    pdf.data = 4096, pdf.size = wide.stride;  // never read: the row alone is past the limit
    CHECK(call(APKRT_PDF_RENDER, pdf) == -einval);
    close_pdf(pdf);
}

TEST(pixels_the_guest_cannot_read_or_write_are_an_efault_not_a_crash) {
    use_fake();
    apkrt_pdf pdf = opened();
    void *page = mmap(nullptr, 16384, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    CHECK(page != MAP_FAILED);
    Bitmap shape(16, 16, 64);
    shape.ask(pdf, 0, 0, 16, 16);
    pdf.data = reinterpret_cast<std::uint64_t>(page);
    CHECK(mprotect(page, 16384, PROT_READ) == 0);  // recycled into a read-only mapping meanwhile
    CHECK(call(APKRT_PDF_RENDER, pdf) == -efault);
    CHECK(fake.renders.size() == 1);  // drawn, but not written back
    CHECK(mprotect(page, 16384, PROT_NONE) == 0);  // unmapped meanwhile
    CHECK(call(APKRT_PDF_RENDER, pdf) == -efault);
    CHECK(fake.renders.size() == 1);  // never drawn: nothing to draw over
    munmap(page, 16384);
    close_pdf(pdf);
}

TEST(a_close_waits_for_the_call_still_in_the_host) {
    use_fake();
    apkrt_pdf pdf = opened();
    Bitmap bitmap(4, 4, 16);
    bitmap.ask(pdf, 0, 0, 4, 4);
    {
        const std::lock_guard hold(fake.mutex);
        fake.hold_render = true;
    }
    std::int64_t rendered = 1;
    std::thread drawing([&] {
        apkrt_pdf asked = pdf;
        rendered = call(APKRT_PDF_RENDER, asked);
    });
    {
        std::unique_lock hold(fake.mutex);
        fake.render_changed.wait(hold, [] { return fake.render_entered; });
    }
    std::int64_t closed = 1;
    std::thread closing([&] {
        apkrt_pdf asked = pdf;
        closed = call(APKRT_PDF_CLOSE, asked);
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    {
        const std::lock_guard hold(fake.mutex);
        CHECK(!fake.documents.rbegin()->second.closed);
        fake.hold_render = false;
        fake.render_changed.notify_all();
    }
    drawing.join();
    closing.join();
    CHECK(rendered == 0 && closed == 0 && fake.overlaps == 0);
    CHECK(syscall(linux_close, static_cast<std::uint64_t>(pdf.fd)) == 0);
}

TEST(the_documents_of_a_process_are_limited) {
    use_fake();
    const int file = guest_file("%PDF");
    std::vector<apkrt_pdf> made;
    for (std::uint32_t at = 0; at < APKRT_PDF_MAX_DOCUMENTS; at++) made.push_back(opened(file));
    apkrt_pdf one_more{};
    one_more.fd = file;
    CHECK(call(APKRT_PDF_OPEN, one_more) == -ebusy);
    CHECK(call(APKRT_PDF_CLOSE, made.back()) == 0);
    made.pop_back();
    CHECK(call(APKRT_PDF_OPEN, one_more) == 0);
    made.push_back(one_more);
    for (auto &pdf : made) CHECK(call(APKRT_PDF_CLOSE, pdf) == 0);
    CHECK(syscall(linux_close, static_cast<std::uint64_t>(file)) == 0);
}

}  // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);  // each test's line before a crash in the next
    return apk::testing::run_all();
}
