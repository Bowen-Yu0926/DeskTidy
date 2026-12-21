// Long-path \\?\ prefixing (AUDIT4 part2 P1-6), pure logic in paths_util.h.
#include "paths_util.h"

#include <cstdio>
#include <string>

namespace {

int g_fails = 0;

void Expect(bool ok, const char* msg) {
  if (!ok) {
    std::fprintf(stderr, "FAIL: %s\n", msg);
    ++g_fails;
  } else {
    std::printf("OK: %s\n", msg);
  }
}

std::wstring Long(const std::wstring& head, size_t total) {
  std::wstring p = head;
  while (p.size() < total) p += L"\\segment";
  return p;
}

}  // namespace

int main() {
  Expect(LongPathForWin32(L"C:\\data\\note.md") == L"C:\\data\\note.md",
         "short path unchanged");
  Expect(LongPathForWin32(L"") == L"", "empty unchanged");

  const std::wstring drive = Long(L"C:\\Users\\someone\\data", 300);
  Expect(LongPathForWin32(drive) == L"\\\\?\\" + drive,
         "long drive path gets verbatim prefix");

  std::wstring slashes = Long(L"C:/Users/someone/data", 300);
  const std::wstring fixed = LongPathForWin32(slashes);
  Expect(fixed.compare(0, 7, L"\\\\?\\C:\\") == 0 &&
             fixed.find(L'/') == std::wstring::npos,
         "forward slashes normalised under verbatim prefix");

  const std::wstring unc = Long(L"\\\\server\\share\\notes", 300);
  Expect(LongPathForWin32(unc) == L"\\\\?\\UNC\\" + unc.substr(2),
         "long UNC path gets UNC verbatim prefix");

  const std::wstring already = L"\\\\?\\" + drive;
  Expect(LongPathForWin32(already) == already, "already verbatim unchanged");
  const std::wstring device = Long(L"\\\\.\\pipe\\x", 300);
  Expect(LongPathForWin32(device) == device, "device path unchanged");

  const std::wstring relative = Long(L"notes\\deep", 300);
  Expect(LongPathForWin32(relative) == relative,
         "relative path unchanged (cannot verbatim-prefix)");
  const std::wstring drive_rel = Long(L"C:notes\\deep", 300);
  Expect(LongPathForWin32(drive_rel) == drive_rel,
         "drive-relative path unchanged");
  const std::wstring dotdot = Long(L"C:\\data\\..\\notes", 300);
  Expect(LongPathForWin32(dotdot) == dotdot,
         "dotdot component unchanged (verbatim cannot resolve it)");
  const std::wstring dotted_name = Long(L"C:\\data\\my..notes\\v1.2", 300);
  Expect(LongPathForWin32(dotted_name) == L"\\\\?\\" + dotted_name,
         "dots inside a component name still prefix");

  // Boundary: 239 stays, 240 prefixes (headroom for .bak/.tmp suffixes).
  std::wstring at239 = L"C:\\" + std::wstring(236, L'a');
  std::wstring at240 = L"C:\\" + std::wstring(237, L'a');
  Expect(at239.size() == 239 && LongPathForWin32(at239) == at239,
         "239 chars unchanged");
  Expect(at240.size() == 240 &&
             LongPathForWin32(at240) == L"\\\\?\\" + at240,
         "240 chars prefixed");

  if (g_fails) {
    std::fprintf(stderr, "%d failure(s)\n", g_fails);
    return 1;
  }
  std::printf("all passed\n");
  return 0;
}
