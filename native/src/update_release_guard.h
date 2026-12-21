#pragma once

// Update-release binding + request-target construction (AUDIT5 P1 x2).
//
// Header-only pure logic, unit-tested headless on Linux:
// tests/test_audit5_small_fixes.cpp.
//
// Binding: the signed manifest used to be checked only as "newer than the
// running build", and the installer asset was picked as the largest
// DeskTidy_Setup_*.exe in the release. A compromised/mistaken release
// could therefore replay an intermediate version (still newer than the
// user, already fixed upstream) while the prompt showed the latest tag.
// The helpers here pin everything to the one release the user confirmed:
// tag -> exact asset name, signed version == tag, signed asset == the
// downloaded file.
//
// Request target: WinHttpCrackUrl puts "?query#fragment" in
// URL_COMPONENTS::lpszExtraInfo, not in lpszUrlPath. The download code
// only read the path, so the signed query on GitHub's 302 target
// (release-assets.githubusercontent.com/...?sp=...&sig=...) was dropped
// and the follow-up request would 403. JoinRequestTarget reassembles
// path + query and drops the fragment (fragments are never sent).

#include <string>

namespace updguard {

// "v5.1.0" / "V5.1.0" -> "5.1.0"; anything else unchanged. Only a single
// leading v/V directly before a digit counts as a tag prefix.
inline std::wstring NormalizeTagVersion(const std::wstring& tag) {
  if (tag.size() >= 2 && (tag[0] == L'v' || tag[0] == L'V') &&
      tag[1] >= L'0' && tag[1] <= L'9') {
    return tag.substr(1);
  }
  return tag;
}

inline std::string NormalizeTagVersion(const std::string& tag) {
  if (tag.size() >= 2 && (tag[0] == 'v' || tag[0] == 'V') &&
      tag[1] >= '0' && tag[1] <= '9') {
    return tag.substr(1);
  }
  return tag;
}

// True when two tag/version spellings denote the same release version.
// Exact after v-prefix normalisation: "5.1.0" != "5.1.0.0" and a
// prerelease suffix must match too, because the asset name and the
// signed manifest are generated from the same version string.
inline bool SameReleaseVersion(const std::wstring& a, const std::wstring& b) {
  const std::wstring na = NormalizeTagVersion(a);
  const std::wstring nb = NormalizeTagVersion(b);
  return !na.empty() && na == nb;
}

inline bool SameReleaseVersion(const std::string& a, const std::string& b) {
  const std::string na = NormalizeTagVersion(a);
  const std::string nb = NormalizeTagVersion(b);
  return !na.empty() && na == nb;
}

// The only installer asset name accepted for a release tag:
// DeskTidy_Setup_<version>.exe (release.py / update_signing.py shape).
inline std::string InstallerAssetNameForTag(const std::string& tag) {
  const std::string ver = NormalizeTagVersion(tag);
  if (ver.empty()) {
    return {};
  }
  return "DeskTidy_Setup_" + ver + ".exe";
}

inline std::wstring InstallerAssetNameForTag(const std::wstring& tag) {
  const std::wstring ver = NormalizeTagVersion(tag);
  if (ver.empty()) {
    return {};
  }
  return L"DeskTidy_Setup_" + ver + L".exe";
}

// Signed-manifest binding decision. All fields must be present and agree
// with the confirmed release; "asset if present" is no longer enough.
inline bool SignedManifestBindsToRelease(const std::string& signed_version,
                                         const std::string& signed_asset,
                                         const std::string& latest_tag,
                                         const std::string& downloaded_asset) {
  if (signed_version.empty() || signed_asset.empty() ||
      downloaded_asset.empty()) {
    return false;
  }
  return SameReleaseVersion(signed_version, latest_tag) &&
         signed_asset == downloaded_asset &&
         signed_asset == InstallerAssetNameForTag(latest_tag);
}

// WinHttpOpenRequest object name from cracked URL parts: path ("/" when
// empty) + query, fragment stripped. `extra` is lpszExtraInfo verbatim
// ("?sp=...&sig=..." or "#frag" or "?a=1#frag").
inline std::wstring JoinRequestTarget(const std::wstring& url_path,
                                      const std::wstring& extra_info) {
  std::wstring target = url_path.empty() ? std::wstring(L"/") : url_path;
  const size_t frag = extra_info.find(L'#');
  const std::wstring query =
      frag == std::wstring::npos ? extra_info : extra_info.substr(0, frag);
  if (!query.empty() && query[0] == L'?') {
    target += query;
  }
  return target;
}

}  // namespace updguard
