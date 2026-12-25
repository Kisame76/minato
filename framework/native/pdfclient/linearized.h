// Whether a PDF is linearized, by the rule of pdfium's FPDFAvail_IsLinearized, which pdfClient's isPdfLinearized
// answers (CPDF_LinearizedHeader: the first object 9 bytes after the header "%PDF" found in the file's first 1024
// bytes is a dictionary with the key /Linearized and the integers /L, /T, /N, /E and /O of at least 1 and /P, if
// there, of at least 0, followed by "endobj"; /L is the file's size, /P below /N, /T, /E, the end of "endobj" and the
// hint stream's start (/H's first number, with 2 or 4 of them) below the size, /O at most 24 Mi). CoreGraphics does
// not say. Its own reading, of at most kLinearizedWindow bytes of an untrusted file; anything it does not know is
// "not linearized", which pdfium's API names as possible (false negatives).
#ifndef MINATO_PDFCLIENT_LINEARIZED_H
#define MINATO_PDFCLIENT_LINEARIZED_H

#include <sys/types.h>

#include <cstddef>
#include <cstdint>

namespace minato::pdf {

constexpr size_t kLinearizedWindow = 4096;

/// The rule over the file's first bytes (data, size of them) and the file's size.
bool linearized(const uint8_t *data, size_t size, int64_t file_size);

/// The same over the file at fd, read with pread (its offset stays).
bool linearized(int fd, off_t file_size);

}  // namespace minato::pdf

#endif
