#!/usr/bin/env python3
"""Writes the PDFs of pdf-test (fixtures/apps/pdf-test/assets/), byte for byte the same on every run, by hand: no PDF
library, so that what the files hold is all in this script.

  shapes.pdf  three pages: 200 x 100 pt with four filled rectangles on whole points; 100 x 200 pt with /Rotate 90 and
              one rectangle in a corner, which shows how the page turns; 300 x 300 pt with a line of Helvetica text,
              a link annotation to a URI, a link to page 0 and a square annotation whose appearance fills its
              rectangle (whether a renderer draws annotations by default). /PrintScaling /None.
  plain.pdf   one 200 x 100 pt page with the same rectangles, without viewer preferences.
  locked.pdf  plain.pdf's page under the standard security handler (revision 2, RC4 with a 40-bit key), user
              password "minato", owner password "harbor".
  no-box.pdf  one page with plain.pdf's rectangles and no /MediaBox, on it or its page tree: the size a renderer gives
              a page without one.
  not-a-pdf.pdf  a line of text.
  xref-loop.pdf  plain.pdf with /Prev in its trailer naming its own cross-reference section: a loop.
  pages-loop.pdf  a page tree whose root lists its one page and itself as kids (/Count 2).
  shared-pages.pdf  100,000 pages in about 1 KB: each of five page tree nodes lists the node below ten times, and
              the leaves are one page object (a tree the PDF standard does not allow: a node has one parent).
The app writes a well-formed file of 100,000 pages itself (many-pages.pdf, about 12 MB).

The colors and rectangles are those the app checks (PdfTestApplication.java); change both together.
Usage: tools/make-pdf-fixtures.py [<folder>]   (default: fixtures/apps/pdf-test/assets)
"""
import hashlib
import os
import sys

# The rectangles of the 200 x 100 page, in PDF space (origin bottom left): (x, y, width, height, r, g, b).
RECTANGLES = [
    (0, 0, 100, 50, 1, 0, 0),
    (100, 50, 100, 50, 0, 0, 1),
    (20, 60, 40, 30, 0, 1, 0),
    (140, 10, 40, 20, 1, 1, 0),
]
PADDING = bytes.fromhex("28bf4e5e4e758a4164004e56fffa01082e2e00b6d0683e802f0ca9fe6453697a")
DOCUMENT_ID = bytes.fromhex("6d696e61746f2d7064662d7465737431")  # "minato-pdf-test1"


def rectangles(rects):
    lines = []
    for x, y, width, height, r, g, b in rects:
        lines.append(f"{r} {g} {b} rg {x} {y} {width} {height} re f")
    return ("\n".join(lines) + "\n").encode()


def rc4(key, data):
    state = list(range(256))
    j = 0
    for i in range(256):
        j = (j + state[i] + key[i % len(key)]) % 256
        state[i], state[j] = state[j], state[i]
    out = bytearray()
    i = j = 0
    for byte in data:
        i = (i + 1) % 256
        j = (j + state[i]) % 256
        state[i], state[j] = state[j], state[i]
        out.append(byte ^ state[(state[i] + state[j]) % 256])
    return bytes(out)


def padded(password):
    return (password.encode("latin-1") + PADDING)[:32]


class Writer:
    """Objects numbered from 1, generation 0; `key` set: strings and streams encrypted (revision 2, 40-bit)."""

    def __init__(self):
        self.objects = []
        self.key = None

    def reserve(self):
        self.objects.append(None)
        return len(self.objects)

    def put(self, number, body):
        self.objects[number - 1] = body

    def add(self, body):
        number = self.reserve()
        self.put(number, body)
        return number

    def object_key(self, number):
        return hashlib.md5(self.key + number.to_bytes(3, "little") + b"\0\0").digest()[:10]

    def string(self, number, text):
        data = text if isinstance(text, bytes) else text.encode("latin-1")
        if self.key is not None:
            data = rc4(self.object_key(number), data)
        return b"<" + data.hex().encode() + b">"

    def stream(self, number, dictionary, data):
        if self.key is not None:
            data = rc4(self.object_key(number), data)
        return b"<< " + dictionary + b" /Length " + str(len(data)).encode() + b" >>\nstream\n" + data + b"\nendstream"

    def bytes(self, root, encrypt=None):
        out = bytearray(b"%PDF-1.4\n%\xe2\xe3\xcf\xd3\n")
        offsets = []
        for number, body in enumerate(self.objects, 1):
            offsets.append(len(out))
            out += f"{number} 0 obj\n".encode() + body + b"\nendobj\n"
        xref = len(out)
        out += f"xref\n0 {len(self.objects) + 1}\n0000000000 65535 f \n".encode()
        for offset in offsets:
            out += f"{offset:010d} 00000 n \n".encode()
        trailer = f"<< /Size {len(self.objects) + 1} /Root {root} 0 R".encode()
        if encrypt is not None:
            trailer += f" /Encrypt {encrypt} 0 R".encode()
        trailer += b" /ID [<" + DOCUMENT_ID.hex().encode() + b"> <" + DOCUMENT_ID.hex().encode() + b">] >>"
        out += b"trailer\n" + trailer + f"\nstartxref\n{xref}\n%%EOF\n".encode()
        return bytes(out)


def page(writer, pages, size, content, extra=b""):
    """A page of `size` (width, height) in points, or of no /MediaBox with None."""
    number = writer.reserve()
    stream = writer.reserve()
    writer.put(stream, writer.stream(stream, b"", content))
    box = b"" if size is None else f"/MediaBox [0 0 {size[0]} {size[1]}] ".encode()
    writer.put(number, f"<< /Type /Page /Parent {pages} 0 R ".encode() + box +
               f"/Contents {stream} 0 R ".encode() + extra + b">>")
    return number


def shapes():
    writer = Writer()
    catalog = writer.reserve()
    pages = writer.reserve()
    font = writer.add(b"<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica >>")
    first = page(writer, pages, (200, 100), rectangles(RECTANGLES))
    second = page(writer, pages, (100, 200), rectangles([(0, 0, 30, 20, 1, 0, 1)]), b"/Rotate 90 ")
    third = writer.reserve()
    content = writer.reserve()
    text = b"BT /F1 24 Tf 20 250 Td (Minato PDF) Tj ET\n0 0 0 rg 20 20 60 60 re f\n"
    writer.put(content, writer.stream(content, b"", text))
    appearance = writer.reserve()
    writer.put(appearance, writer.stream(appearance, b"/Type /XObject /Subtype /Form /BBox [0 0 80 80]",
                                         b"1 0 1 rg 0 0 80 80 re f\n"))
    square = writer.add(f"<< /Type /Annot /Subtype /Square /Rect [200 20 280 100] /F 4 /AP << /N {appearance} 0 R >> "
                        f">>".encode())
    uri = writer.reserve()
    writer.put(uri, b"<< /Type /Annot /Subtype /Link /Rect [20 240 160 280] /Border [0 0 0] /A << /S /URI /URI " +
               writer.string(uri, "https://example.org/minato") + b" >> >>")
    goto = writer.add(f"<< /Type /Annot /Subtype /Link /Rect [20 20 80 80] /Border [0 0 0] "
                      f"/Dest [{first} 0 R /XYZ 0 100 0] >>".encode())
    writer.put(third, f"<< /Type /Page /Parent {pages} 0 R /MediaBox [0 0 300 300] /Contents {content} 0 R "
                      f"/Resources << /Font << /F1 {font} 0 R >> >> /Annots [{square} 0 R {uri} 0 R {goto} 0 R] >>"
               .encode())
    writer.put(pages, f"<< /Type /Pages /Kids [{first} 0 R {second} 0 R {third} 0 R] /Count 3 >>".encode())
    writer.put(catalog, f"<< /Type /Catalog /Pages {pages} 0 R /ViewerPreferences << /PrintScaling /None >> >>"
               .encode())
    return writer.bytes(catalog)


def plain(user=None, owner=None, size=(200, 100)):
    writer = Writer()
    encrypt = None
    if user is not None:
        permissions = -4  # every permission (bits 3 to 32 set, 1 and 2 clear)
        owner_key = hashlib.md5(padded(owner)).digest()[:5]
        o_value = rc4(owner_key, padded(user))
        writer.key = hashlib.md5(padded(user) + o_value + permissions.to_bytes(4, "little", signed=True) +
                                 DOCUMENT_ID).digest()[:5]
        u_value = rc4(writer.key, PADDING)
        # The Encrypt dictionary's own strings are never encrypted.
        encrypt = writer.add(b"<< /Filter /Standard /V 1 /R 2 /O <" + o_value.hex().encode() + b"> /U <" +
                             u_value.hex().encode() + b"> /P " + str(permissions).encode() + b" >>")
    catalog = writer.reserve()
    pages = writer.reserve()
    only = page(writer, pages, size, rectangles(RECTANGLES))
    writer.put(pages, f"<< /Type /Pages /Kids [{only} 0 R] /Count 1 >>".encode())
    writer.put(catalog, f"<< /Type /Catalog /Pages {pages} 0 R >>".encode())
    return writer.bytes(catalog, encrypt)


def xref_loop():
    """plain.pdf whose trailer names its own cross-reference section as the previous one (/Prev): a loop."""
    data = plain()
    xref = data.rindex(b"xref\n")
    return data.replace(b" /Root ", f" /Prev {xref} /Root ".encode(), 1)


def pages_loop():
    """A page tree whose root lists itself among its kids, with a /Count that counts it."""
    writer = Writer()
    catalog = writer.reserve()
    pages = writer.reserve()
    only = page(writer, pages, (200, 100), rectangles(RECTANGLES))
    writer.put(pages, f"<< /Type /Pages /Kids [{only} 0 R {pages} 0 R] /Count 2 >>".encode())
    writer.put(catalog, f"<< /Type /Catalog /Pages {pages} 0 R >>".encode())
    return writer.bytes(catalog)


def shared_pages(fan=10, levels=5):
    """fan ** levels (100,000) pages in a small file: every node of the page tree lists one node of the level below
    `fan` times, and the leaves are one page object."""
    writer = Writer()
    catalog = writer.reserve()
    nodes = [writer.reserve() for _ in range(levels)]
    leaf = page(writer, nodes[-1], (200, 100), rectangles(RECTANGLES))
    for level, number in enumerate(nodes):
        below = nodes[level + 1] if level + 1 < levels else leaf
        parent = f"/Parent {nodes[level - 1]} 0 R " if level else ""
        writer.put(number, (f"<< /Type /Pages {parent}/Kids [" + " ".join([f"{below} 0 R"] * fan) +
                            f"] /Count {fan ** (levels - level)} >>").encode())
    writer.put(catalog, f"<< /Type /Catalog /Pages {nodes[0]} 0 R >>".encode())
    return writer.bytes(catalog)


def main():
    folder = sys.argv[1] if len(sys.argv) > 1 else "fixtures/apps/pdf-test/assets"
    os.makedirs(folder, exist_ok=True)
    files = {
        "shapes.pdf": shapes(),
        "plain.pdf": plain(),
        "locked.pdf": plain("minato", "harbor"),
        "no-box.pdf": plain(size=None),
        "not-a-pdf.pdf": b"This is not a PDF.\n",
        "xref-loop.pdf": xref_loop(),
        "pages-loop.pdf": pages_loop(),
        "shared-pages.pdf": shared_pages(),
    }
    for name, data in files.items():
        with open(os.path.join(folder, name), "wb") as out:
            out.write(data)
        print(f"{name}: {len(data)} bytes")


if __name__ == "__main__":
    main()
