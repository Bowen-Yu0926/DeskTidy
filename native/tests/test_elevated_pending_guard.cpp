// AUDIT3 P0-2: elevated pending binding (nonce/request_id/digest,
// freshness, dangerous targets). Header-only pure logic, runs on Linux:
//   g++ -std=c++17 -Wall -Wextra -I native/src
//       native/tests/test_elevated_pending_guard.cpp -o /tmp/t && /tmp/t
#include "elevated_pending_guard.h"

#include <cstdio>
#include <string>

#define CHECK(expr)                                                          \
  do {                                                                       \
    if (!(expr)) {                                                           \
      std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #expr);   \
      return 1;                                                              \
    }                                                                        \
  } while (0)

using namespace elevated_guard;

int main() {
  // SHA-256 known vectors.
  CHECK(Sha256Hex("") ==
        "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
  CHECK(Sha256Hex("abc") ==
        "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
  CHECK(Sha256Hex("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq") ==
        "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1");
  std::printf("OK: sha256 vectors\n");

  const unsigned request = 424242;
  const std::string nonce = "0123456789abcdef0123456789abcdef";
  const std::string target = "C:\\Windows\\System32\\drivers\\etc\\hosts";
  const std::string text = "127.0.0.1 localhost\r\n";
  const std::int64_t written = 1700000000000LL;
  const std::string digest =
      ComputePendingDigest(request, nonce, target, text, written);
  CHECK(IsLowerHex(digest, kDigestHexLen));
  CHECK(IsLowerHex(nonce, kNonceHexLen));
  CHECK(!IsLowerHex(nonce, kDigestHexLen));
  CHECK(!IsLowerHex("0123456789ABCDEF0123456789abcdef", kNonceHexLen));
  CHECK(!IsLowerHex("zz3456789abcdef0123456789abcdef", kNonceHexLen));

  auto validate = [&](unsigned p_req, const std::string& p_nonce,
                      const std::string& p_target, const std::string& p_text,
                      std::int64_t p_written, unsigned e_req,
                      const std::string& e_nonce, const std::string& e_digest,
                      std::int64_t now) {
    return ValidatePendingBinding(p_req, p_nonce, p_target, p_text, p_written,
                                  e_req, e_nonce, e_digest, now);
  };
  const std::int64_t now = written + 5000;

  // Happy path.
  CHECK(validate(request, nonce, target, text, written, request, nonce,
                 digest, now) == PendingReject::None);

  // Race replacement: any pending field swapped after UAC approval must
  // fail against the digest fixed on the runas command line.
  CHECK(validate(request, nonce, target, "6.6.6.6 evil\r\n", written, request,
                 nonce, digest, now) == PendingReject::DigestMismatch);
  CHECK(validate(request, nonce, "C:\\Windows\\System32\\evil.txt", text,
                 written, request, nonce, digest, now) ==
        PendingReject::DigestMismatch);
  CHECK(validate(request + 1, nonce, target, text, written, request, nonce,
                 digest, now) == PendingReject::BadRequestId);
  CHECK(validate(0, nonce, target, text, written, request, nonce, digest,
                 now) == PendingReject::BadRequestId);
  CHECK(validate(request, "fedcba9876543210fedcba9876543210", target, text,
                 written, request, nonce, digest, now) ==
        PendingReject::BadNonce);
  CHECK(validate(request, "short", target, text, written, request, nonce,
                 digest, now) == PendingReject::BadNonce);
  // Attacker re-stamps a fresh timestamp on a swapped/stale payload.
  CHECK(validate(request, nonce, target, text, written + 20000, request,
                 nonce, digest, now) == PendingReject::DigestMismatch);
  // Malformed ticket digest never validates.
  CHECK(validate(request, nonce, target, text, written, request, nonce,
                 "not-hex", now) == PendingReject::BadDigestFormat);
  CHECK(validate(request, nonce, target, text, written, request, nonce,
                 std::string(64, '0'), now) ==
        PendingReject::DigestMismatch);
  std::printf("OK: tamper rejection\n");

  // Field-boundary ambiguity: length prefixes keep these apart.
  CHECK(ComputePendingDigest(request, nonce, "ab", "c", written) !=
        ComputePendingDigest(request, nonce, "a", "bc", written));
  // Nonce actually binds: same content, different nonce, different digest.
  CHECK(ComputePendingDigest(request, nonce, target, text, written) !=
        ComputePendingDigest(request, "fedcba9876543210fedcba9876543210",
                             target, text, written));
  std::printf("OK: digest domain separation\n");

  // Freshness: 120s window, 30s future skew.
  CHECK(validate(request, nonce, target, text, written, request, nonce,
                 digest, written + kPendingMaxAgeMs) == PendingReject::None);
  CHECK(validate(request, nonce, target, text, written, request, nonce,
                 digest, written + kPendingMaxAgeMs + 1) ==
        PendingReject::Stale);
  CHECK(validate(request, nonce, target, text, written, request, nonce,
                 digest, written - kPendingMaxFutureSkewMs) ==
        PendingReject::None);
  CHECK(validate(request, nonce, target, text, written, request, nonce,
                 digest, written - kPendingMaxFutureSkewMs - 1) ==
        PendingReject::FutureTimestamp);
  std::printf("OK: freshness window\n");

  // Dangerous targets.
  CHECK(!IsDangerousTargetUtf8(target));  // hosts, no extension
  CHECK(!IsDangerousTargetUtf8("C:\\protected\\notes.txt"));
  CHECK(!IsDangerousTargetUtf8("C:\\protected\\app.ini"));
  CHECK(!IsDangerousTargetUtf8("C:\\protected\\config.json"));
  CHECK(!IsDangerousTargetUtf8("C:\\protected\\archive.tar.gz"));
  CHECK(!IsDangerousTargetUtf8("C:\\protected\\evil.exe.txt"));
  CHECK(IsDangerousTargetUtf8("C:\\Windows\\System32\\evil.exe"));
  CHECK(IsDangerousTargetUtf8("C:\\Windows\\System32\\evil.EXE"));
  CHECK(IsDangerousTargetUtf8("C:/protected/run.ps1"));
  CHECK(IsDangerousTargetUtf8("C:\\protected\\run.bat"));
  CHECK(IsDangerousTargetUtf8("C:\\protected\\lib.dll"));
  CHECK(IsDangerousTargetUtf8("C:\\protected\\driver.sys"));
  CHECK(IsDangerousTargetUtf8("C:\\protected\\setup.msi"));
  CHECK(IsDangerousTargetUtf8("C:\\protected\\import.reg"));
  CHECK(IsDangerousTargetUtf8("C:\\protected\\link.lnk"));
  CHECK(IsDangerousTargetUtf8("C:\\Windows\\System32\\drivers\\etc\\hosts:ads"));
  CHECK(IsDangerousTargetUtf8("C:\\protected\\evil.exe "));
  CHECK(IsDangerousTargetUtf8("C:\\protected\\notes.txt."));
  CHECK(IsDangerousTargetUtf8(""));
  CHECK(IsDangerousTargetUtf8("C:\\protected\\"));
  CHECK(IsDangerousTargetUtf8(".."));
  std::printf("OK: dangerous targets\n");

  CHECK(ConstantTimeEqual("abc", "abc"));
  CHECK(!ConstantTimeEqual("abc", "abd"));
  CHECK(!ConstantTimeEqual("abc", "abcd"));

  std::printf("all elevated pending guard tests passed!\n");
  return 0;
}
