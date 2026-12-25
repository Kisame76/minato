// See linearized.h. A small reader of PDF's syntax (ISO 32000-1, 7.2 and 7.3) for one indirect object: white space
// and comments, numbers, names, strings, arrays, dictionaries and keywords, nested at most kDepth deep, never past
// the bytes it was given.
#include "linearized.h"

#include <unistd.h>

#include <climits>
#include <cstring>

namespace minato::pdf {
namespace {

constexpr int kDepth = 16;
constexpr int64_t kMaxObjectNumber = 24 * 1024 * 1024;

bool space(uint8_t c) {
    return c == 0 || c == '\t' || c == '\n' || c == '\f' || c == '\r' || c == ' ';
}

bool delimiter(uint8_t c) {
    return c == '(' || c == ')' || c == '<' || c == '>' || c == '[' || c == ']' || c == '{' || c == '}' || c == '/' ||
           c == '%';
}

struct Reader {
    const uint8_t *data;
    size_t size, at;

    bool more() const { return at < size; }
    uint8_t peek(size_t ahead = 0) const { return at + ahead < size ? data[at + ahead] : 0; }

    void skip() {
        while (more()) {
            if (space(data[at])) {
                at++;
            } else if (data[at] == '%') {
                while (more() && data[at] != '\n' && data[at] != '\r') {
                    at++;
                }
            } else {
                return;
            }
        }
    }

    // A regular word (a number or a keyword) at `at`: its bytes up to white space or a delimiter.
    size_t word() const {
        size_t end = at;
        while (end < size && !space(data[end]) && !delimiter(data[end])) {
            end++;
        }
        return end - at;
    }
};

// A whole number of the word: optional sign, digits only, within an int (pdfium's GetInteger of an integer number).
bool integer(const uint8_t *text, size_t length, int64_t *value) {
    size_t i = 0;
    bool negative = false;
    if (i < length && (text[i] == '+' || text[i] == '-')) {
        negative = text[i] == '-';
        i++;
    }
    if (i == length) {
        return false;
    }
    int64_t number = 0;
    for (; i < length; i++) {
        if (text[i] < '0' || text[i] > '9') {
            return false;
        }
        number = number * 10 + (text[i] - '0');
        if (number > static_cast<int64_t>(INT_MAX) + 1) {
            return false;
        }
    }
    number = negative ? -number : number;
    if (number > INT_MAX || number < INT_MIN) {
        return false;
    }
    *value = number;
    return true;
}

// The dictionary's entries the rule reads; a value that is not a whole number leaves its entry "not a number".
struct Header {
    bool linearized = false;
    bool has[6] = {};      // L, T, N, E, O, P
    int64_t value[6] = {};
    bool number[6] = {};   // the value is a whole number
    int hints = -1;        // /H's count of entries, -1 without an array
    int64_t hint_start = 0;
};

constexpr const char *kKeys[6] = {"L", "T", "N", "E", "O", "P"};

bool value(Reader &r, int depth, bool *whole, int64_t *number, int *count, int64_t *first);

// One value at r.at (white space skipped before). For an array, count and first take its size and its first entry
// if a whole number.
bool value(Reader &r, int depth, bool *whole, int64_t *number, int *count, int64_t *first) {
    *whole = false;
    if (depth > kDepth) {
        return false;
    }
    r.skip();
    if (!r.more()) {
        return false;
    }
    const uint8_t c = r.data[r.at];
    if (c == '/') {
        r.at++;
        r.at += r.word();
        return true;
    }
    if (c == '(') {
        int open = 0;
        for (; r.more(); r.at++) {
            const uint8_t s = r.data[r.at];
            if (s == '\\') {
                r.at++;
            } else if (s == '(') {
                open++;
            } else if (s == ')' && --open == 0) {
                r.at++;
                return true;
            }
        }
        return false;
    }
    if (c == '<' && r.peek(1) == '<') {
        r.at += 2;
        for (;;) {
            r.skip();
            if (r.peek() == '>' && r.peek(1) == '>') {
                r.at += 2;
                return true;
            }
            if (r.peek() != '/') {
                return false;
            }
            r.at++;
            r.at += r.word();
            bool w;
            int64_t n;
            int k;
            int64_t f;
            if (!value(r, depth + 1, &w, &n, &k, &f)) {
                return false;
            }
        }
    }
    if (c == '<') {
        while (r.more() && r.data[r.at] != '>') {
            r.at++;
        }
        if (!r.more()) {
            return false;
        }
        r.at++;
        return true;
    }
    if (c == '[') {
        r.at++;
        int entries = 0;
        int64_t head = 0;
        for (;;) {
            r.skip();
            if (r.peek() == ']') {
                r.at++;
                if (count != nullptr) {
                    *count = entries;
                    *first = head;
                }
                return true;
            }
            bool w;
            int64_t n;
            int k;
            int64_t f;
            if (!value(r, depth + 1, &w, &n, &k, &f)) {
                return false;
            }
            if (entries == 0 && w) {
                head = n;
            }
            entries++;
        }
    }
    const size_t length = r.word();
    if (length == 0) {
        return false;
    }
    int64_t n;
    if (integer(r.data + r.at, length, &n)) {
        // "a b R": a reference, which the loose reading cannot resolve, so no number.
        Reader ahead = r;
        ahead.at += length;
        ahead.skip();
        int64_t generation;
        const size_t second = ahead.word();
        if (second > 0 && integer(ahead.data + ahead.at, second, &generation)) {
            ahead.at += second;
            ahead.skip();
            if (ahead.word() == 1 && ahead.peek() == 'R') {
                r.at = ahead.at + 1;
                return true;
            }
        }
        r.at += length;
        *whole = true;
        *number = n;
        return true;
    }
    r.at += length;  // a real number or a keyword (true, false, null)
    return true;
}

bool dictionary(Reader &r, Header *header) {
    r.skip();
    if (!(r.peek() == '<' && r.peek(1) == '<')) {
        return false;
    }
    r.at += 2;
    for (;;) {
        r.skip();
        if (r.peek() == '>' && r.peek(1) == '>') {
            r.at += 2;
            return true;
        }
        if (r.peek() != '/') {
            return false;
        }
        r.at++;
        const size_t length = r.word();
        const uint8_t *key = r.data + r.at;
        r.at += length;
        bool whole;
        int64_t number = 0;
        int count = -1;
        int64_t first = 0;
        if (!value(r, 1, &whole, &number, &count, &first)) {
            return false;
        }
        if (length == 10 && memcmp(key, "Linearized", 10) == 0) {
            header->linearized = true;
        } else if (length == 1 && key[0] == 'H') {
            header->hints = count;
            header->hint_start = first;
        } else if (length == 1) {
            for (int i = 0; i < 6; i++) {
                if (key[0] == kKeys[i][0]) {
                    header->has[i] = true;
                    header->number[i] = whole;
                    header->value[i] = number;
                }
            }
        }
    }
}

}  // namespace

bool linearized(const uint8_t *data, size_t size, int64_t file_size) {
    // The header: "%PDF" in the first 1024 bytes.
    size_t header = SIZE_MAX;
    for (size_t i = 0; i + 4 <= size && i < 1024; i++) {
        if (memcmp(data + i, "%PDF", 4) == 0) {
            header = i;
            break;
        }
    }
    if (header == SIZE_MAX || header + 9 > size) {
        return false;
    }
    Reader r {data, size, header + 9};
    // "<number> <generation> obj"
    for (int i = 0; i < 2; i++) {
        r.skip();
        int64_t n;
        const size_t length = r.word();
        if (length == 0 || !integer(r.data + r.at, length, &n) || n < 0) {
            return false;
        }
        r.at += length;
    }
    r.skip();
    if (r.word() != 3 || memcmp(r.data + r.at, "obj", 3) != 0) {
        return false;
    }
    r.at += 3;
    Header h;
    if (!dictionary(r, &h) || !h.linearized) {
        return false;
    }
    enum { L, T, N, E, O, P };
    constexpr int kRequired[] = {L, T, N, E, O};
    for (int i : kRequired) {
        if (!h.has[i] || !h.number[i] || h.value[i] < 1) {
            return false;
        }
    }
    if (h.has[P] && (!h.number[P] || h.value[P] < 0)) {
        return false;
    }
    r.skip();
    if (r.word() != 6 || memcmp(r.data + r.at, "endobj", 6) != 0) {
        return false;
    }
    r.at += 6;
    // Offsets count from the header, as pdfium's parser does for a file with bytes before it.
    const int64_t size_from_header = file_size - static_cast<int64_t>(header);
    const int64_t first_page = h.has[P] ? h.value[P] : 0;
    const int64_t hint_start = (h.hints == 2 || h.hints == 4) && h.hint_start > 0 ? h.hint_start : 0;
    return h.value[L] == size_from_header && first_page < h.value[N] && h.value[T] < size_from_header &&
           h.value[E] < size_from_header && h.value[O] <= kMaxObjectNumber &&
           static_cast<int64_t>(r.at - header) < size_from_header && hint_start < size_from_header;
}

bool linearized(int fd, off_t file_size) {
    uint8_t buffer[kLinearizedWindow];
    size_t got = 0;
    while (got < sizeof buffer) {
        const ssize_t n = pread(fd, buffer + got, sizeof buffer - got, static_cast<off_t>(got));
        if (n <= 0) {
            break;
        }
        got += static_cast<size_t>(n);
    }
    return linearized(buffer, got, file_size);
}

}  // namespace minato::pdf
