// TOTP (audit #35): RFC 6238 Appendix B vectors for SHA1/SHA256/SHA512 at
// 8 and 6 digits, period/step boundaries, Base32 (RFC 4648) decode edges,
// and otpauth:// parse/build round-trips including a Chinese issuer.
//
// Links the real src/totp.cpp (Windows CNG HMAC), so on Windows this runs
// headless in CI like the other native/tests. On Linux the same sources
// build against small Windows.h/bcrypt.h shims (HMAC via OpenSSL) — the
// logic under test is totp.cpp itself either way; only the HMAC provider
// and UTF-8<->wide conversion differ.
#include "totp.h"

#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

namespace {

int g_fails = 0;
int g_checks = 0;

void Expect(bool ok, const char* msg) {
  ++g_checks;
  if (!ok) {
    std::fprintf(stderr, "FAIL: %s\n", msg);
    ++g_fails;
  }
}

void ExpectCode(const std::string& got, const char* want, const char* msg) {
  ++g_checks;
  if (got != want) {
    std::fprintf(stderr, "FAIL: %s got=%s want=%s\n", msg, got.c_str(), want);
    ++g_fails;
  }
}

// RFC 6238 Appendix B seeds, Base32-encoded:
//   SHA1   "12345678901234567890"            (20 bytes)
//   SHA256 "12345678901234567890123456789012" (32 bytes)
//   SHA512 "1234567890" x6 + "1234"           (64 bytes)
const char* kSeedSha1 = "GEZDGNBVGY3TQOJQGEZDGNBVGY3TQOJQ";
const char* kSeedSha256 =
    "GEZDGNBVGY3TQOJQGEZDGNBVGY3TQOJQGEZDGNBVGY3TQOJQGEZA====";
const char* kSeedSha512 =
    "GEZDGNBVGY3TQOJQGEZDGNBVGY3TQOJQGEZDGNBVGY3TQOJQGEZDGNBVGY3TQOJQ"
    "GEZDGNBVGY3TQOJQGEZDGNBVGY3TQOJQGEZDGNA=";

struct Vector {
  int64_t t;
  const char* sha1_8;
  const char* sha256_8;
  const char* sha512_8;
};

// RFC 6238 Appendix B table (period 30, 8 digits). The 6-digit code is the
// low 6 digits of the same truncated value, so it is checked as a suffix.
const Vector kVectors[] = {
    {59LL, "94287082", "46119246", "90693936"},
    {1111111109LL, "07081804", "68084774", "25091201"},
    {1111111111LL, "14050471", "67062674", "99943326"},
    {1234567890LL, "89005924", "91819424", "93441116"},
    {2000000000LL, "69279037", "90698825", "38618901"},
    {20000000000LL, "65353130", "77737706", "47863826"},
};

totp::Params Params(const wchar_t* alg, int digits, int period) {
  totp::Params p;
  p.algorithm = alg;
  p.digits = digits;
  p.period = period;
  return p;
}

void TestRfcVectors() {
  char msg[96];
  for (const auto& v : kVectors) {
    const struct {
      const wchar_t* alg;
      const char* seed;
      const char* want8;
      const char* name;
    } algs[] = {
        {L"SHA1", kSeedSha1, v.sha1_8, "SHA1"},
        {L"SHA256", kSeedSha256, v.sha256_8, "SHA256"},
        {L"SHA512", kSeedSha512, v.sha512_8, "SHA512"},
    };
    for (const auto& a : algs) {
      std::snprintf(msg, sizeof(msg), "RFC6238 %s t=%lld 8-digit", a.name,
                    static_cast<long long>(v.t));
      ExpectCode(totp::Generate(a.seed, Params(a.alg, 8, 30), v.t), a.want8,
                 msg);
      std::snprintf(msg, sizeof(msg), "RFC6238 %s t=%lld 6-digit", a.name,
                    static_cast<long long>(v.t));
      ExpectCode(totp::Generate(a.seed, Params(a.alg, 6, 30), v.t),
                 std::string(a.want8).substr(2).c_str(), msg);
    }
  }
}

void TestPeriodAndStep() {
  const auto p30 = Params(L"SHA1", 6, 30);
  // Same step: every second inside [60,90) yields the step-2 code.
  const std::string step2 = totp::Generate(kSeedSha1, p30, 60);
  Expect(!step2.empty(), "step code generated");
  Expect(totp::Generate(kSeedSha1, p30, 89) == step2, "same step same code");
  Expect(totp::Generate(kSeedSha1, p30, 90) != step2, "next step new code");
  Expect(totp::Generate(kSeedSha1, p30, 59) != step2, "prev step other code");
  // Period is the step divisor: t=119/period60 is step 1, like t=59/30.
  Expect(totp::Generate(kSeedSha1, Params(L"SHA1", 8, 60), 119) ==
             totp::Generate(kSeedSha1, Params(L"SHA1", 8, 30), 59),
         "period 60 step1 == period 30 step1");
  Expect(totp::Generate(kSeedSha1, Params(L"SHA1", 8, 60), 59) ==
             totp::Generate(kSeedSha1, Params(L"SHA1", 8, 30), 29),
         "period 60 step0 == period 30 step0");
  // Non-positive period falls back to 30 (never divides by zero).
  Expect(totp::Generate(kSeedSha1, Params(L"SHA1", 6, 0), 59) ==
             totp::Generate(kSeedSha1, p30, 59),
         "period 0 falls back to 30");
  Expect(totp::Generate(kSeedSha1, Params(L"SHA1", 6, -5), 59) ==
             totp::Generate(kSeedSha1, p30, 59),
         "negative period falls back to 30");
  // SecondsRemaining boundaries: full period at a step start, 1 at its end.
  Expect(totp::SecondsRemaining(p30, 0) == 30, "remaining at step start");
  Expect(totp::SecondsRemaining(p30, 29) == 1, "remaining at step end");
  Expect(totp::SecondsRemaining(p30, 30) == 30, "remaining wraps");
  Expect(totp::SecondsRemaining(Params(L"SHA1", 6, 60), 59) == 1,
         "remaining period 60");
  Expect(totp::SecondsRemaining(Params(L"SHA1", 6, 0), 29) == 1,
         "remaining period fallback");
}

void TestDigitsAndAlgorithmFallback() {
  // Only 8 is special; anything else is 6 (Params contract).
  ExpectCode(totp::Generate(kSeedSha1, Params(L"SHA1", 7, 30), 59), "287082",
             "digits 7 falls back to 6");
  ExpectCode(totp::Generate(kSeedSha1, Params(L"SHA1", 0, 30), 59), "287082",
             "digits 0 falls back to 6");
  // Algorithm match is case-insensitive; unknown names degrade to SHA1.
  ExpectCode(totp::Generate(kSeedSha256, Params(L"sha256", 8, 30), 59),
             "46119246", "algorithm lowercase sha256");
  ExpectCode(totp::Generate(kSeedSha1, Params(L"MD5", 8, 30), 59), "94287082",
             "unknown algorithm falls back to SHA1");
  ExpectCode(totp::Generate(kSeedSha1, Params(L"", 8, 30), 59), "94287082",
             "empty algorithm falls back to SHA1");
  // Bad secrets generate nothing rather than a wrong code.
  Expect(totp::Generate("", Params(L"SHA1", 6, 30), 59).empty(),
         "empty secret -> empty code");
  Expect(totp::Generate("!!!", Params(L"SHA1", 6, 30), 59).empty(),
         "invalid secret -> empty code");
}

void ExpectDecode(const char* in, const char* want, const char* msg) {
  std::vector<BYTE> out;
  ++g_checks;
  const bool ok = totp::Base32Decode(in, &out);
  const std::string got(out.begin(), out.end());
  if (!ok || got != want) {
    std::fprintf(stderr, "FAIL: %s ok=%d got=%s want=%s\n", msg, ok ? 1 : 0,
                 got.c_str(), want);
    ++g_fails;
  }
}

void ExpectDecodeFail(const char* in, const char* msg) {
  std::vector<BYTE> out;
  Expect(!totp::Base32Decode(in, &out), msg);
}

void TestBase32() {
  // RFC 4648 §10 vectors.
  ExpectDecode("MY======", "f", "base32 f");
  ExpectDecode("MZXQ====", "fo", "base32 fo");
  ExpectDecode("MZXW6===", "foo", "base32 foo");
  ExpectDecode("MZXW6YQ=", "foob", "base32 foob");
  ExpectDecode("MZXW6YTB", "fooba", "base32 fooba");
  ExpectDecode("MZXW6YTBOI======", "foobar", "base32 foobar");
  // Padding is optional, case and grouping whitespace are ignored.
  ExpectDecode("MY", "f", "base32 no padding");
  ExpectDecode("mzxw6ytb", "fooba", "base32 lowercase");
  ExpectDecode("MZXW 6YTB", "fooba", "base32 space grouping");
  ExpectDecode(" MZXW\t6YTB\r\n", "fooba", "base32 ws ignored");
  ExpectDecode("GEZDGNBVGY3TQOJQGEZDGNBVGY3TQOJQ", "12345678901234567890",
               "base32 RFC6238 SHA1 seed");
  // Boundaries / rejection.
  ExpectDecodeFail("", "base32 empty rejected");
  ExpectDecodeFail("====", "base32 padding-only rejected");
  ExpectDecodeFail("A", "base32 single char yields no byte, rejected");
  ExpectDecodeFail("MZXW6YTB!", "base32 punctuation rejected");
  ExpectDecodeFail("MZXW6YTB0", "base32 digit 0 rejected");
  ExpectDecodeFail("MZXW6YTB1", "base32 digit 1 rejected");
  ExpectDecodeFail("MZXW6YTB8", "base32 digit 8 rejected");
  Expect(!totp::Base32Decode("MY======", nullptr), "base32 null out rejected");
  // Two chars carry one byte; trailing partial bits are leniently dropped
  // (non-canonical "MZ" decodes like "MY") — locked as current behaviour.
  ExpectDecode("MZ", "f", "base32 trailing bits lenient");
}

void TestFormatAndVerify() {
  Expect(totp::FormatCode("123456") == L"123 456", "format 6-digit");
  Expect(totp::FormatCode("12345678") == L"1234 5678", "format 8-digit");
  Expect(totp::FormatCode("12345") == L"12345", "format other length raw");
  // Verify has no time injection, so only now-relative behaviour is
  // testable here: the current code verifies, malformed input never does.
  // (The ±1-step window itself is covered indirectly by the step tests.)
  const auto p = Params(L"SHA1", 6, 30);
  const std::string now = totp::GenerateNow(kSeedSha1, p);
  Expect(now.size() == 6, "GenerateNow 6 digits");
  Expect(totp::Verify(kSeedSha1, p, now), "Verify accepts current code");
  Expect(!totp::Verify(kSeedSha1, p, ""), "Verify rejects empty");
  Expect(!totp::Verify(kSeedSha1, p, "12345"), "Verify rejects short code");
  Expect(!totp::Verify(kSeedSha1, p, "abcdef"), "Verify rejects non-digits");
  Expect(!totp::Verify("!!!", p, now), "Verify rejects bad secret");
}

bool EntryEq(const totp::OtpauthEntry& a, const totp::OtpauthEntry& b) {
  return a.title == b.title && a.issuer == b.issuer && a.secret == b.secret &&
         a.params.algorithm == b.params.algorithm &&
         a.params.digits == b.params.digits &&
         a.params.period == b.params.period;
}

void ExpectRoundTrip(const totp::OtpauthEntry& e, const char* msg) {
  const std::string uri = totp::BuildOtpauthUri(e);
  totp::OtpauthEntry back;
  ++g_checks;
  if (!totp::ParseOtpauthUri(uri, &back) || !EntryEq(e, back)) {
    std::fprintf(stderr, "FAIL: %s uri=%s\n", msg, uri.c_str());
    ++g_fails;
  }
}

void TestOtpauthParse() {
  totp::OtpauthEntry e;
  Expect(totp::ParseOtpauthUri(
             "otpauth://totp/GitHub:alice?secret=JBSWY3DPEHPK3PXP"
             "&issuer=GitHub&algorithm=SHA256&digits=8&period=60",
             &e),
         "parse full uri");
  Expect(e.title == L"alice" && e.issuer == L"GitHub", "parse label/issuer");
  Expect(e.secret == "JBSWY3DPEHPK3PXP", "parse secret");
  Expect(e.params.algorithm == L"SHA256" && e.params.digits == 8 &&
             e.params.period == 60,
         "parse params");
  // Query issuer wins over the label prefix; label account is kept.
  Expect(totp::ParseOtpauthUri(
             "otpauth://totp/Old:alice?secret=JBSWY3DPEHPK3PXP&issuer=New",
             &e) &&
             e.issuer == L"New" && e.title == L"alice",
         "query issuer precedence");
  // Defaults when params are absent.
  Expect(totp::ParseOtpauthUri("otpauth://totp/alice?secret=JBSWY3DPEHPK3PXP",
                               &e) &&
             e.params.algorithm == L"SHA1" && e.params.digits == 6 &&
             e.params.period == 30 && e.issuer.empty(),
         "parse defaults");
  // Percent-encoded Chinese issuer + account, '+' as space in label.
  Expect(totp::ParseOtpauthUri(
             "otpauth://totp/%E4%B8%AD%E6%96%87%E6%9C%8D%E5%8A%A1:"
             "%E5%BC%A0+%E4%B8%89?secret=JBSWY3DPEHPK3PXP"
             "&issuer=%E4%B8%AD%E6%96%87%E6%9C%8D%E5%8A%A1",
             &e),
         "parse Chinese uri");
  Expect(e.issuer == L"中文服务", "parse Chinese issuer");
  Expect(e.title == L"张 三", "parse Chinese title with plus-space");
  // Secret normalisation: lowercase / spaces / padding in the query.
  Expect(totp::ParseOtpauthUri(
             "otpauth://totp/a?secret=jbsw%20y3dp%20ehpk3pxp", &e) &&
             e.secret == "JBSWY3DPEHPK3PXP",
         "parse secret normalised");
  // Invalid params degrade to the standard set instead of failing import.
  Expect(totp::ParseOtpauthUri(
             "otpauth://totp/a?secret=JBSWY3DPEHPK3PXP&algorithm=SHA999"
             "&digits=7&period=0",
             &e) &&
             e.params.algorithm == L"SHA1" && e.params.digits == 6 &&
             e.params.period == 30,
         "parse invalid params degrade");
  Expect(totp::ParseOtpauthUri(
             "otpauth://totp/a?secret=JBSWY3DPEHPK3PXP&period=-5", &e) &&
             e.params.period == 30,
         "parse negative period degrades");
  // Title fallbacks: issuer when the label has no account, 未命名 when bare.
  Expect(totp::ParseOtpauthUri(
             "otpauth://totp/?secret=JBSWY3DPEHPK3PXP&issuer=GitHub", &e) &&
             e.title == L"GitHub",
         "title falls back to issuer");
  Expect(totp::ParseOtpauthUri("otpauth://totp/?secret=JBSWY3DPEHPK3PXP",
                               &e) &&
             e.title == L"未命名",
         "title falls back to unnamed");
  // Bare Base32 secret (manual entry path), normalised, title left empty.
  Expect(totp::ParseOtpauthUri("jbsw y3dp ehpk3pxp", &e) &&
             e.secret == "JBSWY3DPEHPK3PXP" && e.title.empty(),
         "parse bare secret");
  // Rejections.
  Expect(!totp::ParseOtpauthUri("otpauth://totp/alice", &e),
         "missing secret rejected");
  Expect(!totp::ParseOtpauthUri("otpauth://totp/alice?secret=!!!", &e),
         "invalid secret rejected");
  Expect(!totp::ParseOtpauthUri(
             "otpauth://hotp/alice?secret=JBSWY3DPEHPK3PXP&counter=1", &e),
         "hotp rejected");
  Expect(!totp::ParseOtpauthUri("https://example.com/?secret=JBSWY3DPEHPK3PXP",
                                &e),
         "foreign scheme rejected");
  Expect(!totp::ParseOtpauthUri("not a secret!!", &e),
         "bare garbage rejected");
  Expect(!totp::ParseOtpauthUri("otpauth://totp/a?secret=JBSWY3DPEHPK3PXP",
                                nullptr),
         "null out rejected");
}

void TestOtpauthBuild() {
  totp::OtpauthEntry e;
  e.title = L"alice";
  e.issuer = L"GitHub";
  e.secret = "JBSWY3DPEHPK3PXP";
  // Standard params are omitted from the exported URI.
  Expect(totp::BuildOtpauthUri(e) ==
             "otpauth://totp/GitHub%3Aalice?secret=JBSWY3DPEHPK3PXP"
             "&issuer=GitHub",
         "build default uri");
  ExpectRoundTrip(e, "round-trip default");

  e.params = Params(L"SHA512", 8, 60);
  const std::string uri = totp::BuildOtpauthUri(e);
  Expect(uri.find("&algorithm=SHA512") != std::string::npos &&
             uri.find("&digits=8") != std::string::npos &&
             uri.find("&period=60") != std::string::npos,
         "build non-default params present");
  ExpectRoundTrip(e, "round-trip SHA512/8/60");

  // Chinese issuer/title are percent-encoded UTF-8, never raw bytes, and
  // survive the round-trip exactly.
  totp::OtpauthEntry zh;
  zh.title = L"张三";
  zh.issuer = L"中文服务";
  zh.secret = "JBSWY3DPEHPK3PXP";
  const std::string zh_uri = totp::BuildOtpauthUri(zh);
  Expect(zh_uri.find("%E4%B8%AD%E6%96%87%E6%9C%8D%E5%8A%A1") !=
             std::string::npos,
         "build Chinese issuer percent-encoded");
  Expect(zh_uri.find("\xE4\xB8\xAD") == std::string::npos,
         "build no raw UTF-8 in uri");
  ExpectRoundTrip(zh, "round-trip Chinese issuer/title");

  // Reserved characters in issuer/title must not break the query/label.
  totp::OtpauthEntry tricky;
  tricky.title = L"a:b&c=d 100%";
  tricky.issuer = L"A&B Co";
  tricky.secret = "JBSWY3DPEHPK3PXP";
  tricky.params = Params(L"SHA256", 8, 45);
  ExpectRoundTrip(tricky, "round-trip reserved chars");

  // No issuer: label is the bare title, no issuer param emitted.
  totp::OtpauthEntry bare;
  bare.title = L"solo";
  bare.secret = "JBSWY3DPEHPK3PXP";
  Expect(totp::BuildOtpauthUri(bare).find("issuer=") == std::string::npos,
         "build without issuer omits param");
  ExpectRoundTrip(bare, "round-trip no issuer");
}

}  // namespace

int main() {
  TestRfcVectors();
  TestPeriodAndStep();
  TestDigitsAndAlgorithmFallback();
  TestBase32();
  TestFormatAndVerify();
  TestOtpauthParse();
  TestOtpauthBuild();
  if (g_fails) {
    std::fprintf(stderr, "%d/%d totp checks FAILED\n", g_fails, g_checks);
    return 1;
  }
  std::printf("all %d totp checks passed\n", g_checks);
  return 0;
}
