// The guest's PDF documents (android.graphics.pdf): the process's open documents by the runtime's IDs; the host's
// reader (apkrt.h's apkrt_pdf_documents) reads and draws them.
#pragma once

#include <cstdint>

namespace apkrt::pdf_documents {

/// pdf (guest_interface.h): `op` with the address of a struct apkrt_pdf.
long call(std::uint64_t op, std::uint64_t argument);

}  // namespace apkrt::pdf_documents
