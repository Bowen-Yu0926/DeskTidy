#include "desktop_items.h"

namespace {

std::wstring IdentityPathKey(const std::wstring& path) {
  std::wstring key = path;
  for (auto& ch : key) {
    if (ch == L'/') {
      ch = L'\\';
    } else if (ch >= L'A' && ch <= L'Z') {
      ch = static_cast<wchar_t>(ch - L'A' + L'a');
    }
  }
  return key;
}

}  // namespace

bool DesktopItemIdentityEqual(const DesktopItem& a, const DesktopItem& b) {
  // Icon fingerprint: a known change at the same path (exe/ico replaced,
  // .lnk retargeted) must break identity so SetItems reloads the icon
  // instead of keeping the stale bitmap forever (AUDIT4 A5). Unknown
  // (0) on either side proves nothing and keeps the old behaviour.
  return a.is_link == b.is_link && a.name == b.name &&
         !iconfp::ProvesChange(a.icon_fingerprint, b.icon_fingerprint) &&
         IdentityPathKey(a.path) == IdentityPathKey(b.path);
}

bool DesktopItemListsIdentityEqual(const std::vector<DesktopItem>& a,
                                   const std::vector<DesktopItem>& b) {
  if (a.size() != b.size()) {
    return false;
  }
  for (size_t i = 0; i < a.size(); ++i) {
    if (!DesktopItemIdentityEqual(a[i], b[i])) {
      return false;
    }
  }
  return true;
}
