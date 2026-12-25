// The guest's PDF documents (pdf_documents.h, android.graphics.pdf), as the media players' registry
// (media_players.cpp): IDs count up from 1 and are never used again, one mutex for the registry, which no call into
// the host holds, and one of each document's around every call of its host's functions, so that they come one at a
// time and a CLOSE waits for the call still running on another thread. The guest's struct is read once and its
// password copied into host memory before the host sees it. An OPEN's descriptor is the runtime's duplicate of the
// guest's, a regular file whose size at OPEN bounds what the host reads, closed once the host's document has gone.
// The host never writes guest memory: a RENDER copies the clip's rows of the guest's bitmap into the runtime's own
// staging, the host draws the page over them, and the runtime copies them back, in bands of at most
// APKRT_PDF_BAND_BYTES. So a guest thread that unmaps or recycles the bitmap while the host draws costs an -EFAULT at
// the copy, not a fault in host code, which no lock of the guest's Bitmap could rule out; the two copies cost a
// fraction of drawing the page, and the bands bound the runtime's memory whatever size the guest claims.
#include "pdf_documents.h"

#include "APKRuntime/apkrt.h"
#include "APKRuntime/guest_interface.h"
#include "descriptors.h"
#include "syscalls.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <new>
#include <vector>

namespace apkrt::pdf_documents {
namespace {

namespace linux_errno = sys::linux_errno;

static_assert(sizeof(apkrt_pdf) == 144);
static_assert(offsetof(apkrt_pdf, fd) == 8 && offsetof(apkrt_pdf, page) == 12 && offsetof(apkrt_pdf, data) == 16);
static_assert(offsetof(apkrt_pdf, pages) == 32 && offsetof(apkrt_pdf, width) == 40 &&
              offsetof(apkrt_pdf, stride) == 48);
static_assert(offsetof(apkrt_pdf, left) == 56 && offsetof(apkrt_pdf, matrix) == 72);
static_assert(offsetof(apkrt_pdf, page_width) == 120 && offsetof(apkrt_pdf, rotation) == 136);

constexpr std::uint32_t render_flags = APKRT_PDF_RENDER_PRINT;

/// An answer of the host's functions as an errno: 0, or -1 to -4095, anything else -EIO.
long host_answer(int answer) {
    return answer == 0 || (answer < 0 && answer >= -4095) ? answer : -linux_errno::eio;
}

struct Document {
    apkrt_pdf_documents table{};
    std::uint64_t handle = 0;
    std::uint32_t pages = 0;
    std::mutex mutex;  // around each call of the host's functions, and for the fields below
    bool gone = false;
    int fd = -1;       // the runtime's duplicate of the guest's file

    ~Document() {
        if (fd >= 0) ::close(fd);
    }
};

struct Registry {
    std::mutex mutex;
    std::map<std::uint64_t, std::shared_ptr<Document>> documents;
    std::uint32_t opening = 0;  // OPENs in the host, counted against the limit
    std::uint32_t closing = 0;  // CLOSEs whose entry went, until the host's document has gone too
    std::uint64_t next_id = 1;
    apkrt_pdf_documents table{};  // all NULL: none
};

Registry &registry() {
    static auto *one = new Registry;  // as long as the process
    return *one;
}

std::shared_ptr<Document> find(std::uint64_t id) {
    auto &all = registry();
    const std::lock_guard hold(all.mutex);
    const auto found = all.documents.find(id);
    return found == all.documents.end() ? nullptr : found->second;
}

/// Writes `size` bytes of `value` to the guest's struct at `address` + `offset`; false where the guest cannot write.
bool put(std::uint64_t address, std::size_t offset, const void *value, std::size_t size) {
    return sys::memory::copy_checked(address + offset, reinterpret_cast<std::uint64_t>(value), size);
}

/// The document of `id` with its lock held, or the errno: -EBADF for one not there or closed meanwhile.
struct Held {
    std::shared_ptr<Document> document;
    std::unique_lock<std::mutex> lock;
};

long hold(std::uint64_t id, Held &held) {
    held.document = find(id);
    if (held.document == nullptr) return -linux_errno::ebadf;
    held.lock = std::unique_lock(held.document->mutex);
    return held.document->gone ? -linux_errno::ebadf : 0;
}

long close_document(std::uint64_t id) {
    std::shared_ptr<Document> document;
    {
        auto &all = registry();
        const std::lock_guard hold(all.mutex);
        const auto found = all.documents.find(id);
        if (found == all.documents.end()) return -linux_errno::ebadf;
        document = std::move(found->second);
        all.documents.erase(found);
        all.closing++;
    }
    {
        const std::lock_guard hold(document->mutex);  // after the call still running on it
        document->gone = true;
        document->table.close(document->table.context, document->handle);
        ::close(document->fd);
        document->fd = -1;
    }
    auto &all = registry();
    const std::lock_guard hold(all.mutex);
    all.closing--;
    return 0;
}

/// OPEN's descriptor: the runtime's duplicate of the guest's file, and the file's size.
long duplicate_file(std::int32_t fd, int &duplicate, std::int64_t &size) {
    const descriptors::Handle description = descriptors::get(fd);
    if (description == nullptr) return -linux_errno::ebadf;
    if (description->kind() != descriptors::Description::Kind::file) return -linux_errno::espipe;
    struct stat status{};
    if (::fstat(description->host(), &status) != 0) return -linux_errno::ebadf;
    if (!S_ISREG(status.st_mode)) return -linux_errno::espipe;  // a pipe, a socket, a device: no size, no offsets
    duplicate = ::fcntl(description->host(), F_DUPFD_CLOEXEC, 0);
    if (duplicate < 0) return -linux_errno::emfile;
    size = status.st_size;
    return 0;
}

long open(const apkrt_pdf &asked, std::uint64_t address) {
    if (asked.size > APKRT_PDF_MAX_PASSWORD) return -linux_errno::einval;
    std::vector<char> password(asked.size);
    struct Wipe {  // the password leaves no copy in the runtime's memory, whatever the path out
        std::vector<char> &bytes;
        ~Wipe() {
            volatile char *byte = bytes.data();
            for (std::size_t i = 0; i < bytes.size(); i++) byte[i] = 0;
        }
    } wipe{password};
    if (asked.size > 0 &&
        (asked.data == 0 ||
         !sys::memory::copy_checked(reinterpret_cast<std::uint64_t>(password.data()), asked.data, asked.size))) {
        return -linux_errno::efault;
    }
    if (std::memchr(password.data(), 0, password.size()) != nullptr) return -linux_errno::einval;
    // Allocated before the slot is counted: a bad_alloc (call's ENOMEM) never leaves a slot taken.
    auto document = std::make_shared<Document>();
    apkrt_pdf_documents table;
    {
        auto &all = registry();
        const std::lock_guard hold(all.mutex);
        if (all.table.open == nullptr) return -linux_errno::enosys;
        if (all.documents.size() + all.opening + all.closing >= APKRT_PDF_MAX_DOCUMENTS) return -linux_errno::ebusy;
        all.opening++;
        table = all.table;
    }
    const auto opened = [](long answer) {
        auto &all = registry();
        const std::lock_guard hold(all.mutex);
        all.opening--;
        return answer;
    };
    document->table = table;
    std::int64_t size = 0;
    if (const long refused = duplicate_file(asked.fd, document->fd, size); refused != 0) return opened(refused);
    std::uint32_t pages = 0, flags = 0;
    const long answer = host_answer(table.open(table.context, document->fd, size,
                                               asked.size > 0 ? password.data() : nullptr, password.size(),
                                               &document->handle, &pages, &flags));
    if (answer != 0) return opened(answer);
    if (document->handle == 0 || (flags & ~APKRT_PDF_SCALE_FOR_PRINTING) != 0) {
        // A host that broke its contract: nothing reaches the guest.
        if (document->handle != 0) table.close(table.context, document->handle);
        return opened(-linux_errno::eio);
    }
    // At most INT32_MAX pages, so that the guest's int (PdfRenderer's page count) is never negative.
    pages = std::min<std::uint32_t>(pages, INT32_MAX);
    document->pages = pages;
    std::uint64_t id = 0;
    bool kept = true;
    {
        auto &all = registry();
        const std::lock_guard hold(all.mutex);
        all.opening--;
        id = all.next_id++;
        try {
            all.documents.emplace(id, document);
        } catch (const std::bad_alloc &) {
            kept = false;
        }
    }
    if (!kept) {
        table.close(table.context, document->handle);  // the descriptor goes with the document
        return -linux_errno::enomem;
    }
    if (!put(address, offsetof(apkrt_pdf, id), &id, sizeof id) ||
        !put(address, offsetof(apkrt_pdf, pages), &pages, sizeof pages) ||
        !put(address, offsetof(apkrt_pdf, flags), &flags, sizeof flags)) {
        close_document(id);  // the guest never learned the ID
        return -linux_errno::efault;
    }
    return 0;
}

long page(const apkrt_pdf &asked, std::uint64_t address) {
    Held held;
    if (const long refused = hold(asked.id, held); refused != 0) return refused;
    Document &document = *held.document;
    if (asked.page >= document.pages) return -linux_errno::einval;
    apkrt_pdf_page size{};
    const long answer = host_answer(document.table.page(document.table.context, document.handle, asked.page, &size));
    if (answer != 0) return answer;
    if (size.rotation != 0 && size.rotation != 90 && size.rotation != 180 && size.rotation != 270) {
        return -linux_errno::eio;
    }
    // A size that is not finite or below 0 reaches the guest as 0, and one past INT32_MAX as INT32_MAX (what an
    // arm64 conversion of it gives), so that the guest's cast to an int is never undefined.
    const auto bounded = [](double value) {
        return std::isfinite(value) && value > 0 ? std::min(value, static_cast<double>(INT32_MAX)) : 0.0;
    };
    const double width = bounded(size.width);
    const double height = bounded(size.height);
    if (!put(address, offsetof(apkrt_pdf, page_width), &width, sizeof width) ||
        !put(address, offsetof(apkrt_pdf, page_height), &height, sizeof height) ||
        !put(address, offsetof(apkrt_pdf, rotation), &size.rotation, sizeof size.rotation)) {
        return -linux_errno::efault;
    }
    return 0;
}

/// Copies `rows` rows of `row` bytes between the guest's bitmap (from `guest`, `stride` apart) and the staging
/// (packed); `in` from the guest, else to it. One copy when the rows are whole and packed in the guest too.
bool copy_rows(std::uint64_t guest, std::uint64_t stride, unsigned char *staging, std::uint64_t row,
               std::uint64_t rows, bool in) {
    const auto copy = [in](std::uint64_t at, unsigned char *own, std::uint64_t length) {
        const auto host = reinterpret_cast<std::uint64_t>(own);
        return in ? sys::memory::copy_checked(host, at, length) : sys::memory::copy_checked(at, host, length);
    };
    if (row == stride) return copy(guest, staging, rows * row);
    for (std::uint64_t at = 0; at < rows; ++at) {
        if (!copy(guest + at * stride, staging + at * row, row)) return false;
    }
    return true;
}

long render(const apkrt_pdf &asked) {
    if ((asked.flags & ~render_flags) != 0) return -linux_errno::einval;
    if (asked.width == 0 || asked.height == 0) return -linux_errno::einval;
    const std::uint64_t width = asked.width, height = asked.height, stride = asked.stride;
    if (stride < width * 4) return -linux_errno::einval;
    // The last row may end at its pixels; 128 bits, since height * stride alone may pass 64.
    const unsigned __int128 needed = static_cast<unsigned __int128>(height - 1) * stride + width * 4;
    if (asked.size < needed) return -linux_errno::einval;
    const std::int64_t left = asked.left, top = asked.top, right = asked.right, bottom = asked.bottom;
    if (left < 0 || top < 0 || right > static_cast<std::int64_t>(width) || bottom > static_cast<std::int64_t>(height) ||
        left >= right || top >= bottom) {
        return -linux_errno::einval;
    }
    const auto row = static_cast<std::uint64_t>(right - left) * 4;
    if (row > APKRT_PDF_BAND_BYTES) return -linux_errno::einval;
    const double *m = asked.matrix;
    for (int at = 0; at < 6; ++at) {
        if (!std::isfinite(m[at])) return -linux_errno::einval;
    }
    const double determinant = m[0] * m[4] - m[1] * m[3];
    if (!std::isfinite(determinant) || determinant == 0) return -linux_errno::einval;
    if (asked.data == 0 || asked.data + asked.size < asked.data) return -linux_errno::efault;  // no wrap-around

    Held held;
    if (const long refused = hold(asked.id, held); refused != 0) return refused;
    Document &document = *held.document;
    if (asked.page >= document.pages) return -linux_errno::einval;
    const auto rows = static_cast<std::uint64_t>(bottom - top);
    const std::uint64_t band = std::min(rows, APKRT_PDF_BAND_BYTES / row);
    std::vector<unsigned char> staging(band * row);
    const std::uint64_t first = asked.data + static_cast<std::uint64_t>(left) * 4;
    for (std::uint64_t done = 0; done < rows; done += band) {
        const std::uint64_t these = std::min(band, rows - done);
        const std::uint64_t at = first + (static_cast<std::uint64_t>(top) + done) * stride;
        if (!copy_rows(at, stride, staging.data(), row, these, /*in=*/true)) return -linux_errno::efault;
        apkrt_pdf_target target{};
        target.pixels = staging.data();
        target.width = static_cast<std::uint32_t>(right - left);
        target.height = static_cast<std::uint32_t>(these);
        target.stride = static_cast<std::uint32_t>(row);
        target.flags = asked.flags;
        std::memcpy(target.matrix, m, sizeof target.matrix);
        target.matrix[2] -= static_cast<double>(left);  // the band's first pixel is the staging's origin
        target.matrix[5] -= static_cast<double>(top) + static_cast<double>(done);
        const long answer =
            host_answer(document.table.render(document.table.context, document.handle, asked.page, &target));
        if (answer != 0) return answer;
        if (!copy_rows(at, stride, staging.data(), row, these, /*in=*/false)) return -linux_errno::efault;
    }
    return 0;
}

}  // namespace

long call(std::uint64_t op, std::uint64_t argument) try {
    if (op < APKRT_PDF_OPEN || op > APKRT_PDF_CLOSE) return -linux_errno::einval;
    apkrt_pdf asked;
    if (argument == 0 ||
        !sys::memory::copy_checked(reinterpret_cast<std::uint64_t>(&asked), argument, sizeof asked)) {
        return -linux_errno::efault;
    }
    if (asked.reserved != 0 || asked.reserved2 != 0) return -linux_errno::einval;
    switch (op) {
        case APKRT_PDF_OPEN:
            return open(asked, argument);
        case APKRT_PDF_PAGE:
            return page(asked, argument);
        case APKRT_PDF_RENDER:
            return render(asked);
        default:
            return close_document(asked.id);
    }
} catch (const std::bad_alloc &) {
    return -linux_errno::enomem;
}

}  // namespace apkrt::pdf_documents

extern "C" int apkrt_set_pdf_documents(const apkrt_pdf_documents *set) {
    using namespace apkrt::pdf_documents;
    if (set != nullptr &&
        (set->open == nullptr || set->page == nullptr || set->render == nullptr || set->close == nullptr)) {
        return -1;
    }
    auto &all = registry();
    const std::lock_guard hold(all.mutex);
    all.table = set != nullptr ? *set : apkrt_pdf_documents{};
    return 0;
}
