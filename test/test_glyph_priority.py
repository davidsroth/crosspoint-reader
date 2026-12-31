"""Verify glyphCandidates() puts book sidecar first, then genre, then author, then default."""

from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]

HARNESS = r"""
#include <cassert>
#include <string>
#include <vector>

#include "util/GlyphLibrary.h"

static std::string g_genres_tsv;

struct FakeStorage {
  bool readFileToString(const char*, const std::string& path, size_t, std::string& out) {
    if (path != "/.crosspoint/glyphs/genres.tsv" || g_genres_tsv.empty()) return false;
    out = g_genres_tsv;
    return true;
  }
} Storage;

int main() {
  g_genres_tsv = "loneessay\tphilosophyandessays\n";

  // Book with both genre and author: book sidecar > genre > author > default.
  {
    const auto got = glyphCandidates("/Books/Lone Essay.epub", "Lone Essay", "Antonio Gramsci");
    const std::vector<std::string> want = {
        "/Books/Lone Essay.glyph.bmp",
        "/.crosspoint/glyphs/genre/philosophyandessays.bmp",
        "/.crosspoint/glyphs/author/antoniogramsci.bmp",
        "/.crosspoint/glyphs/default.bmp",
    };
    assert(got == want);
  }

  // Book with author but no genre: book sidecar > author > default.
  {
    const auto got = glyphCandidates("/Books/Unknown.epub", "Unknown", "Antonio Gramsci");
    const std::vector<std::string> want = {
        "/Books/Unknown.glyph.bmp",
        "/.crosspoint/glyphs/author/antoniogramsci.bmp",
        "/.crosspoint/glyphs/default.bmp",
    };
    assert(got == want);
  }

  // Readeck article with genre and author: sidecar > publication > genre > author > default.
  {
    const auto got = glyphCandidates("/Readeck/Lone Essay.epub", "Lone Essay", "Essayist");
    const std::vector<std::string> want = {
        "/Readeck/Lone Essay.glyph.bmp",
        "/.crosspoint/glyphs/publication/readeck.bmp",
        "/.crosspoint/glyphs/genre/philosophyandessays.bmp",
        "/.crosspoint/glyphs/author/essayist.bmp",
        "/.crosspoint/glyphs/default.bmp",
    };
    assert(got == want);
  }
  return 0;
}
"""

with tempfile.TemporaryDirectory() as tmpdir:
    tmp = Path(tmpdir)
    (tmp / "HalStorage.h").write_text("#pragma once\n")
    (tmp / "LibrarianArt.h").write_text(
        '#pragma once\n#include <string>\nnamespace librarianArt {\n'
        'inline std::string sidecarPath(const std::string& p) {\n'
        '  return p.substr(0, p.find_last_of(\'.\')) + ".glyph.bmp";\n'
        '}\n}\n'
    )
    (tmp / "util").mkdir()
    # Stub out <HalStorage.h> include inside GlyphLibrary.cpp by compiling a combined unit.
    glyph_cpp = (ROOT / "src/util/GlyphLibrary.cpp").read_text()
    harness = HARNESS + "\n// --- GlyphLibrary.cpp ---\n" + glyph_cpp.replace('#include "GlyphLibrary.h"\n', "").replace(
        "#include <HalStorage.h>\n", ""
    ).replace('#include "LibrarianArt.h"\n', "")
    # Put stub headers on include path and define sidecarPath before GlyphLibrary body.
    test_cpp = tmp / "test.cpp"
    test_cpp.write_text(
        '#include "LibrarianArt.h"\n' + harness
    )
    exe = tmp / "test"
    subprocess.run(
        [
            "c++",
            "-std=c++20",
            "-Wall",
            "-Wextra",
            "-Werror",
            f"-I{tmp}",
            f"-I{ROOT / 'src'}",
            str(test_cpp),
            "-o",
            str(exe),
        ],
        check=True,
    )
    subprocess.run([str(exe)], check=True)
print("Glyph priority: book sidecar > genre > author > default")
