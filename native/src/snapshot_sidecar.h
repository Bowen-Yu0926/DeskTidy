#pragma once

// 快照 sidecar（pins / floats / icons）恢复前结构校验（审计 P2-2）。
//
// 纯逻辑、header-only（仿 paths_util.h 的 JsonTextLooksComplete），
// Linux 可直接编译跑测试。恢复路径在覆盖任何现行文件之前先用这里
// 校验三份 sidecar：JSON 语法严格解析（不接受截断/尾部垃圾/裸控制
// 字符/非法转义/NaN/Infinity）、字段类型与数值范围逐项核对。任何
// 一份损坏都中止整个恢复，现行 layout/pins/floats 不被触碰。
//
// 容忍度口径（与写入方对齐，不误伤存量快照）：
// - 未知字段允许（前向兼容），但必须是合法 JSON 值；
// - pins 为空对象、floats/icons 为空数组是合法的（当时确实没有）；
// - floats 条目只有 path 必填，page/rx/ry/ox/oy/page_local 可缺省
//   （与 SaveFloatPlacements 的可选写出口径一致），出现则查类型/范围；
// - rx/ry 写入方已 Clamp01，校验放宽到 [-1, 2] 只挡明显损坏值，
//   不因历史浮点误差误拒。

#include <cmath>
#include <cstddef>
#include <string>
#include <utility>
#include <vector>

namespace snapshot_sidecar {

struct JsonValue {
  enum class Type { Null, Bool, Number, String, Array, Object };
  Type type = Type::Null;
  bool boolean = false;
  double number = 0.0;
  std::string str;  // 已解码的 UTF-8（\uXXXX 含代理对）
  std::vector<JsonValue> items;
  std::vector<std::pair<std::string, JsonValue>> members;

  const JsonValue* Find(const char* key) const {
    if (type != Type::Object) {
      return nullptr;
    }
    for (const auto& kv : members) {
      if (kv.first == key) {
        return &kv.second;
      }
    }
    return nullptr;
  }
};

namespace detail {

class Parser {
 public:
  explicit Parser(const std::string& text) : s_(text) {}

  bool Parse(JsonValue* out) {
    SkipBomAndWs();
    if (!ParseValue(out, 0)) {
      return false;
    }
    SkipWs();
    return pos_ == s_.size();  // 根值之后只允许空白
  }

 private:
  static constexpr size_t kMaxDepth = 64;
  static constexpr size_t kMaxNodes = 400000;

  void SkipBomAndWs() {
    if (s_.size() >= 3 &&
        static_cast<unsigned char>(s_[0]) == 0xEF &&
        static_cast<unsigned char>(s_[1]) == 0xBB &&
        static_cast<unsigned char>(s_[2]) == 0xBF) {
      pos_ = 3;
    }
    SkipWs();
  }
  void SkipWs() {
    while (pos_ < s_.size() &&
           (s_[pos_] == ' ' || s_[pos_] == '\t' || s_[pos_] == '\r' ||
            s_[pos_] == '\n')) {
      ++pos_;
    }
  }
  bool Consume(char c) {
    if (pos_ < s_.size() && s_[pos_] == c) {
      ++pos_;
      return true;
    }
    return false;
  }
  bool ConsumeLiteral(const char* lit) {
    const size_t n = std::char_traits<char>::length(lit);
    if (s_.compare(pos_, n, lit) == 0) {
      pos_ += n;
      return true;
    }
    return false;
  }

  bool ParseValue(JsonValue* out, size_t depth) {
    if (depth > kMaxDepth || ++nodes_ > kMaxNodes || pos_ >= s_.size()) {
      return false;
    }
    SkipWs();
    if (pos_ >= s_.size()) {
      return false;
    }
    switch (s_[pos_]) {
      case '{':
        return ParseObject(out, depth);
      case '[':
        return ParseArray(out, depth);
      case '"':
        out->type = JsonValue::Type::String;
        return ParseString(&out->str);
      case 't':
        if (!ConsumeLiteral("true")) return false;
        out->type = JsonValue::Type::Bool;
        out->boolean = true;
        return true;
      case 'f':
        if (!ConsumeLiteral("false")) return false;
        out->type = JsonValue::Type::Bool;
        out->boolean = false;
        return true;
      case 'n':
        if (!ConsumeLiteral("null")) return false;
        out->type = JsonValue::Type::Null;
        return true;
      default:
        return ParseNumber(out);
    }
  }

  bool ParseObject(JsonValue* out, size_t depth) {
    out->type = JsonValue::Type::Object;
    ++pos_;  // {
    SkipWs();
    if (Consume('}')) {
      return true;
    }
    while (true) {
      SkipWs();
      std::string key;
      if (pos_ >= s_.size() || s_[pos_] != '"' || !ParseString(&key)) {
        return false;
      }
      SkipWs();
      if (!Consume(':')) {
        return false;
      }
      JsonValue val;
      if (!ParseValue(&val, depth + 1)) {
        return false;
      }
      out->members.emplace_back(std::move(key), std::move(val));
      SkipWs();
      if (Consume('}')) {
        return true;
      }
      if (!Consume(',')) {
        return false;
      }
    }
  }

  bool ParseArray(JsonValue* out, size_t depth) {
    out->type = JsonValue::Type::Array;
    ++pos_;  // [
    SkipWs();
    if (Consume(']')) {
      return true;
    }
    while (true) {
      JsonValue val;
      if (!ParseValue(&val, depth + 1)) {
        return false;
      }
      out->items.push_back(std::move(val));
      SkipWs();
      if (Consume(']')) {
        return true;
      }
      if (!Consume(',')) {
        return false;
      }
    }
  }

  static void AppendUtf8(std::string* out, unsigned cp) {
    if (cp < 0x80) {
      out->push_back(static_cast<char>(cp));
    } else if (cp < 0x800) {
      out->push_back(static_cast<char>(0xC0 | (cp >> 6)));
      out->push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp < 0x10000) {
      out->push_back(static_cast<char>(0xE0 | (cp >> 12)));
      out->push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
      out->push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else {
      out->push_back(static_cast<char>(0xF0 | (cp >> 18)));
      out->push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
      out->push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
      out->push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    }
  }

  bool ParseHex4(unsigned* cp) {
    if (pos_ + 4 > s_.size()) {
      return false;
    }
    unsigned v = 0;
    for (int k = 0; k < 4; ++k) {
      const char h = s_[pos_ + k];
      v <<= 4;
      if (h >= '0' && h <= '9') {
        v |= static_cast<unsigned>(h - '0');
      } else if (h >= 'a' && h <= 'f') {
        v |= static_cast<unsigned>(h - 'a' + 10);
      } else if (h >= 'A' && h <= 'F') {
        v |= static_cast<unsigned>(h - 'A' + 10);
      } else {
        return false;
      }
    }
    pos_ += 4;
    *cp = v;
    return true;
  }

  bool ParseString(std::string* out) {
    // 调用方已确认 s_[pos_] == '"'
    ++pos_;
    out->clear();
    while (pos_ < s_.size()) {
      const unsigned char c = static_cast<unsigned char>(s_[pos_]);
      if (c == '"') {
        ++pos_;
        return true;
      }
      if (c < 0x20) {
        return false;  // 裸控制字符（含 NUL）
      }
      if (c != '\\') {
        out->push_back(s_[pos_++]);
        continue;
      }
      ++pos_;
      if (pos_ >= s_.size()) {
        return false;
      }
      const char esc = s_[pos_++];
      switch (esc) {
        case '"': out->push_back('"'); break;
        case '\\': out->push_back('\\'); break;
        case '/': out->push_back('/'); break;
        case 'b': out->push_back('\b'); break;
        case 'f': out->push_back('\f'); break;
        case 'n': out->push_back('\n'); break;
        case 'r': out->push_back('\r'); break;
        case 't': out->push_back('\t'); break;
        case 'u': {
          unsigned cp = 0;
          if (!ParseHex4(&cp)) {
            return false;
          }
          if (cp >= 0xD800 && cp <= 0xDBFF) {
            // 高代理必须跟低代理，否则是损坏的转义。
            if (pos_ + 2 > s_.size() || s_[pos_] != '\\' ||
                s_[pos_ + 1] != 'u') {
              return false;
            }
            pos_ += 2;
            unsigned low = 0;
            if (!ParseHex4(&low) || low < 0xDC00 || low > 0xDFFF) {
              return false;
            }
            cp = 0x10000 + ((cp - 0xD800) << 10) + (low - 0xDC00);
          } else if (cp >= 0xDC00 && cp <= 0xDFFF) {
            return false;  // 孤立低代理
          }
          AppendUtf8(out, cp);
          break;
        }
        default:
          return false;
      }
    }
    return false;  // 未终止字符串（截断）
  }

  bool ParseNumber(JsonValue* out) {
    const size_t start = pos_;
    Consume('-');
    if (pos_ >= s_.size()) {
      return false;
    }
    if (s_[pos_] == '0') {
      ++pos_;
    } else if (s_[pos_] >= '1' && s_[pos_] <= '9') {
      while (pos_ < s_.size() && s_[pos_] >= '0' && s_[pos_] <= '9') {
        ++pos_;
      }
    } else {
      return false;  // NaN / Infinity / 裸标识符都落这里
    }
    if (pos_ < s_.size() && s_[pos_] == '.') {
      ++pos_;
      if (pos_ >= s_.size() || s_[pos_] < '0' || s_[pos_] > '9') {
        return false;
      }
      while (pos_ < s_.size() && s_[pos_] >= '0' && s_[pos_] <= '9') {
        ++pos_;
      }
    }
    if (pos_ < s_.size() && (s_[pos_] == 'e' || s_[pos_] == 'E')) {
      ++pos_;
      if (pos_ < s_.size() && (s_[pos_] == '+' || s_[pos_] == '-')) {
        ++pos_;
      }
      if (pos_ >= s_.size() || s_[pos_] < '0' || s_[pos_] > '9') {
        return false;
      }
      while (pos_ < s_.size() && s_[pos_] >= '0' && s_[pos_] <= '9') {
        ++pos_;
      }
    }
    try {
      out->number = std::stod(s_.substr(start, pos_ - start));
    } catch (...) {
      return false;  // 溢出（如 1e999）
    }
    if (!std::isfinite(out->number)) {
      return false;
    }
    out->type = JsonValue::Type::Number;
    return true;
  }

  const std::string& s_;
  size_t pos_ = 0;
  size_t nodes_ = 0;
};

inline bool IsIntegerIn(const JsonValue& v, double lo, double hi) {
  return v.type == JsonValue::Type::Number &&
         std::floor(v.number) == v.number && v.number >= lo &&
         v.number <= hi;
}

inline bool IsNumberIn(const JsonValue& v, double lo, double hi) {
  return v.type == JsonValue::Type::Number && v.number >= lo &&
         v.number <= hi;
}

// 路径/名称长度上限：Windows 长路径 32767，留余量挡损坏的巨型字符串。
constexpr size_t kMaxPathLen = 32767;
constexpr size_t kMaxEntries = 100000;

}  // namespace detail

inline bool ParseJsonStrict(const std::string& text, JsonValue* out) {
  if (!out) {
    return false;
  }
  *out = JsonValue{};
  return detail::Parser(text).Parse(out);
}

// {"pins": {"<path>": "<fence_id>", ...}}
// out_pairs 非空时回填已解码的 (path, fence_id)，供恢复直接使用，
// 避免校验通过后再用宽松解析器读一遍读出不同结果。
inline bool ValidatePinsSidecar(
    const std::string& text,
    std::vector<std::pair<std::string, std::string>>* out_pairs = nullptr) {
  JsonValue root;
  if (!ParseJsonStrict(text, &root) ||
      root.type != JsonValue::Type::Object) {
    return false;
  }
  const JsonValue* pins = root.Find("pins");
  if (!pins || pins->type != JsonValue::Type::Object ||
      pins->members.size() > detail::kMaxEntries) {
    return false;
  }
  std::vector<std::pair<std::string, std::string>> pairs;
  pairs.reserve(pins->members.size());
  for (const auto& kv : pins->members) {
    if (kv.first.empty() || kv.first.size() > detail::kMaxPathLen ||
        kv.second.type != JsonValue::Type::String ||
        kv.second.str.empty() || kv.second.str.size() > 256) {
      return false;
    }
    pairs.emplace_back(kv.first, kv.second.str);
  }
  if (out_pairs) {
    *out_pairs = std::move(pairs);
  }
  return true;
}

// {"items": [{"path":..., "page":0, "rx":0.5, "ry":0.5,
//             "ox":0, "oy":0, "page_local":true}, ...]}
inline bool ValidateFloatsSidecar(const std::string& text) {
  JsonValue root;
  if (!ParseJsonStrict(text, &root) ||
      root.type != JsonValue::Type::Object) {
    return false;
  }
  const JsonValue* items = root.Find("items");
  if (!items || items->type != JsonValue::Type::Array ||
      items->items.size() > detail::kMaxEntries) {
    return false;
  }
  for (const JsonValue& item : items->items) {
    if (item.type != JsonValue::Type::Object) {
      return false;
    }
    const JsonValue* path = item.Find("path");
    if (!path || path->type != JsonValue::Type::String ||
        path->str.empty() || path->str.size() > detail::kMaxPathLen) {
      return false;
    }
    if (const JsonValue* v = item.Find("page")) {
      if (!detail::IsIntegerIn(*v, 0, 255)) {
        return false;
      }
    }
    for (const char* key : {"rx", "ry"}) {
      if (const JsonValue* v = item.Find(key)) {
        if (!detail::IsNumberIn(*v, -1.0, 2.0)) {
          return false;
        }
      }
    }
    for (const char* key : {"ox", "oy"}) {
      if (const JsonValue* v = item.Find(key)) {
        if (!detail::IsIntegerIn(*v, -100000, 100000)) {
          return false;
        }
      }
    }
    if (const JsonValue* v = item.Find("page_local")) {
      if (v->type != JsonValue::Type::Bool) {
        return false;
      }
    }
  }
  return true;
}

// {"icons": [{"name":..., "x":0, "y":0}, ...]}
inline bool ValidateIconsSidecar(const std::string& text) {
  JsonValue root;
  if (!ParseJsonStrict(text, &root) ||
      root.type != JsonValue::Type::Object) {
    return false;
  }
  const JsonValue* icons = root.Find("icons");
  if (!icons || icons->type != JsonValue::Type::Array ||
      icons->items.size() > detail::kMaxEntries) {
    return false;
  }
  for (const JsonValue& icon : icons->items) {
    if (icon.type != JsonValue::Type::Object) {
      return false;
    }
    const JsonValue* name = icon.Find("name");
    const JsonValue* x = icon.Find("x");
    const JsonValue* y = icon.Find("y");
    if (!name || name->type != JsonValue::Type::String ||
        name->str.empty() || name->str.size() > detail::kMaxPathLen || !x ||
        !detail::IsIntegerIn(*x, -100000, 100000) || !y ||
        !detail::IsIntegerIn(*y, -100000, 100000)) {
      return false;
    }
  }
  return true;
}

}  // namespace snapshot_sidecar
