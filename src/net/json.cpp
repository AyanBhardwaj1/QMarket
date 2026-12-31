#include "qm/net/json.hpp"

#include <charconv>
#include <cmath>
#include <cstring>
#include <limits>

namespace qm::net {

namespace {

const Json kNull;

const char* type_name(Json::Type t) noexcept {
  switch (t) {
    case Json::Type::Null: return "null";
    case Json::Type::Bool: return "boolean";
    case Json::Type::Number: return "number";
    case Json::Type::String: return "string";
    case Json::Type::Array: return "array";
    case Json::Type::Object: return "object";
  }
  return "?";
}

[[noreturn]] void type_error(const char* want, Json::Type got) {
  throw JsonTypeError(std::string("expected ") + want + ", got " + type_name(got));
}

[[noreturn]] void key_error(std::string_view key, const char* want, Json::Type got) {
  throw JsonTypeError("field '" + std::string(key) + "': expected " + want + ", got " + type_name(got));
}

void append_utf8(std::string& out, std::uint32_t cp) {
  if (cp < 0x80) {
    out.push_back(static_cast<char>(cp));
  } else if (cp < 0x800) {
    out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
    out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
  } else if (cp < 0x10000) {
    out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
    out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
    out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
  } else {
    out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
    out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
    out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
    out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
  }
}

class Parser {
 public:
  Parser(std::string_view s, const JsonParseOptions& opt) : s_(s), opt_(opt) {}

  Json run() {
    if (s_.size() > opt_.max_length) fail("document too large");
    skip_ws();
    Json v = value(0);
    skip_ws();
    if (i_ != s_.size()) fail("trailing characters");
    return v;
  }

 private:
  [[noreturn]] void fail(const char* msg) const { throw JsonError(msg, i_); }

  void skip_ws() noexcept {
    while (i_ < s_.size()) {
      const char c = s_[i_];
      if (c == ' ' || c == '\t' || c == '\n' || c == '\r') ++i_;
      else break;
    }
  }

  bool consume(char c) noexcept {
    if (i_ < s_.size() && s_[i_] == c) {
      ++i_;
      return true;
    }
    return false;
  }

  void expect_word(std::string_view w) {
    if (s_.substr(i_, w.size()) != w) fail("invalid literal");
    i_ += w.size();
  }

  Json value(std::size_t depth) {
    if (depth > opt_.max_depth) fail("nesting too deep");
    if (i_ >= s_.size()) fail("unexpected end of input");
    switch (s_[i_]) {
      case '{': return object(depth);
      case '[': return array(depth);
      case '"': return Json(string());
      case 't': expect_word("true"); return Json(true);
      case 'f': expect_word("false"); return Json(false);
      case 'n': expect_word("null"); return Json();
      default: return Json(number());
    }
  }

  Json object(std::size_t depth) {
    ++i_;  // '{'
    Json::Object members;
    skip_ws();
    if (consume('}')) return Json(std::move(members));
    for (;;) {
      skip_ws();
      if (i_ >= s_.size() || s_[i_] != '"') fail("expected object key");
      std::string key = string();
      skip_ws();
      if (!consume(':')) fail("expected ':'");
      skip_ws();
      Json v = value(depth + 1);
      bool replaced = false;
      for (auto& m : members) {
        if (m.first == key) {
          m.second = std::move(v);
          replaced = true;
          break;
        }
      }
      if (!replaced) members.emplace_back(std::move(key), std::move(v));
      skip_ws();
      if (consume(',')) continue;
      if (consume('}')) break;
      fail("expected ',' or '}'");
    }
    return Json(std::move(members));
  }

  Json array(std::size_t depth) {
    ++i_;  // '['
    Json::Array items;
    skip_ws();
    if (consume(']')) return Json(std::move(items));
    for (;;) {
      skip_ws();
      items.push_back(value(depth + 1));
      skip_ws();
      if (consume(',')) continue;
      if (consume(']')) break;
      fail("expected ',' or ']'");
    }
    return Json(std::move(items));
  }

  std::uint32_t hex4() {
    if (i_ + 4 > s_.size()) fail("truncated \\u escape");
    std::uint32_t v = 0;
    for (int k = 0; k < 4; ++k) {
      const char c = s_[i_++];
      v <<= 4;
      if (c >= '0' && c <= '9') v |= static_cast<std::uint32_t>(c - '0');
      else if (c >= 'a' && c <= 'f') v |= static_cast<std::uint32_t>(c - 'a' + 10);
      else if (c >= 'A' && c <= 'F') v |= static_cast<std::uint32_t>(c - 'A' + 10);
      else fail("invalid hex digit in \\u escape");
    }
    return v;
  }

  // Validates one raw UTF-8 sequence starting at i_ and copies it.
  void utf8_sequence(std::string& out) {
    const auto b0 = static_cast<unsigned char>(s_[i_]);
    std::size_t len;
    std::uint32_t cp;
    if (b0 < 0xC2) fail("invalid UTF-8 lead byte");  // continuation or overlong 2-byte
    if (b0 < 0xE0) { len = 2; cp = b0 & 0x1F; }
    else if (b0 < 0xF0) { len = 3; cp = b0 & 0x0F; }
    else if (b0 < 0xF5) { len = 4; cp = b0 & 0x07; }
    else fail("invalid UTF-8 lead byte");
    if (i_ + len > s_.size()) fail("truncated UTF-8 sequence");
    for (std::size_t k = 1; k < len; ++k) {
      const auto b = static_cast<unsigned char>(s_[i_ + k]);
      if ((b & 0xC0) != 0x80) fail("invalid UTF-8 continuation byte");
      cp = (cp << 6) | (b & 0x3F);
    }
    if ((len == 3 && cp < 0x800) || (len == 4 && cp < 0x10000)) fail("overlong UTF-8 sequence");
    if (cp >= 0xD800 && cp <= 0xDFFF) fail("UTF-8 encoded surrogate");
    if (cp > 0x10FFFF) fail("code point out of range");
    out.append(s_.data() + i_, len);
    i_ += len;
  }

  std::string string() {
    ++i_;  // opening quote
    std::string out;
    for (;;) {
      if (i_ >= s_.size()) fail("unterminated string");
      const auto c = static_cast<unsigned char>(s_[i_]);
      if (c == '"') {
        ++i_;
        return out;
      }
      if (c < 0x20) fail("control character in string");
      if (c == '\\') {
        ++i_;
        if (i_ >= s_.size()) fail("unterminated escape");
        const char e = s_[i_++];
        switch (e) {
          case '"': out.push_back('"'); break;
          case '\\': out.push_back('\\'); break;
          case '/': out.push_back('/'); break;
          case 'b': out.push_back('\b'); break;
          case 'f': out.push_back('\f'); break;
          case 'n': out.push_back('\n'); break;
          case 'r': out.push_back('\r'); break;
          case 't': out.push_back('\t'); break;
          case 'u': {
            std::uint32_t cp = hex4();
            if (cp >= 0xDC00 && cp <= 0xDFFF) fail("unpaired low surrogate");
            if (cp >= 0xD800 && cp <= 0xDBFF) {
              if (i_ + 2 > s_.size() || s_[i_] != '\\' || s_[i_ + 1] != 'u') fail("unpaired high surrogate");
              i_ += 2;
              const std::uint32_t lo = hex4();
              if (lo < 0xDC00 || lo > 0xDFFF) fail("invalid low surrogate");
              cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
            }
            append_utf8(out, cp);
            break;
          }
          default: fail("invalid escape");
        }
        continue;
      }
      if (c < 0x80) {
        out.push_back(static_cast<char>(c));
        ++i_;
      } else {
        utf8_sequence(out);
      }
    }
  }

  double number() {
    const std::size_t start = i_;
    consume('-');
    if (i_ >= s_.size()) fail("invalid number");
    if (s_[i_] == '0') {
      ++i_;
    } else if (s_[i_] >= '1' && s_[i_] <= '9') {
      while (i_ < s_.size() && s_[i_] >= '0' && s_[i_] <= '9') ++i_;
    } else {
      fail("invalid value");
    }
    if (consume('.')) {
      if (i_ >= s_.size() || s_[i_] < '0' || s_[i_] > '9') fail("digit expected after '.'");
      while (i_ < s_.size() && s_[i_] >= '0' && s_[i_] <= '9') ++i_;
    }
    if (i_ < s_.size() && (s_[i_] == 'e' || s_[i_] == 'E')) {
      ++i_;
      if (!consume('+')) consume('-');
      if (i_ >= s_.size() || s_[i_] < '0' || s_[i_] > '9') fail("digit expected in exponent");
      while (i_ < s_.size() && s_[i_] >= '0' && s_[i_] <= '9') ++i_;
    }
    double v = 0.0;
    const auto r = std::from_chars(s_.data() + start, s_.data() + i_, v);
    if (r.ec == std::errc::result_out_of_range) {
      // Overflow -> +-inf is not representable in JSON output; underflow -> 0.
      const bool neg = s_[start] == '-';
      const std::string_view digits = s_.substr(start, i_ - start);
      const bool tiny = digits.find("e-") != std::string_view::npos || digits.find("E-") != std::string_view::npos;
      if (tiny) return neg ? -0.0 : 0.0;
      fail("number out of range");
    }
    if (r.ec != std::errc() || r.ptr != s_.data() + i_) fail("invalid number");
    return v;
  }

  std::string_view s_;
  const JsonParseOptions& opt_;
  std::size_t i_ = 0;
};

void newline(std::string& out, int indent, int level) {
  if (indent < 0) return;
  out.push_back('\n');
  out.append(static_cast<std::size_t>(indent) * static_cast<std::size_t>(level), ' ');
}

}  // namespace

void json_escape(std::string& out, std::string_view s) {
  static constexpr char kHex[] = "0123456789abcdef";
  out.push_back('"');
  for (const char ch : s) {
    const auto c = static_cast<unsigned char>(ch);
    switch (c) {
      case '"': out += "\\\""; break;
      case '\\': out += "\\\\"; break;
      case '\b': out += "\\b"; break;
      case '\f': out += "\\f"; break;
      case '\n': out += "\\n"; break;
      case '\r': out += "\\r"; break;
      case '\t': out += "\\t"; break;
      default:
        if (c < 0x20) {
          out += "\\u00";
          out.push_back(kHex[c >> 4]);
          out.push_back(kHex[c & 0xF]);
        } else {
          out.push_back(ch);
        }
    }
  }
  out.push_back('"');
}

void json_number(std::string& out, double x) {
  if (!std::isfinite(x)) {
    out += "null";
    return;
  }
  char buf[32];
  constexpr double kExact = 9007199254740992.0;  // 2^53
  if (x == std::trunc(x) && std::fabs(x) < kExact) {
    if (x == 0.0) {
      out.push_back('0');  // also normalises -0
      return;
    }
    const auto r = std::to_chars(buf, buf + sizeof buf, static_cast<long long>(x));
    out.append(buf, r.ptr);
    return;
  }
  const auto r = std::to_chars(buf, buf + sizeof buf, x);
  out.append(buf, r.ptr);
}

Json Json::object(std::initializer_list<Member> members) {
  Json j(Object{});
  for (const auto& m : members) j[m.first] = m.second;
  return j;
}

bool Json::as_bool() const {
  if (!is_bool()) type_error("boolean", type());
  return std::get<bool>(v_);
}

double Json::as_number() const {
  if (!is_number()) type_error("number", type());
  return std::get<double>(v_);
}

std::int64_t Json::as_int() const {
  const double x = as_number();
  constexpr double kExact = 9007199254740992.0;
  if (x != std::trunc(x) || std::fabs(x) > kExact) throw JsonTypeError("expected an integer");
  return static_cast<std::int64_t>(x);
}

const std::string& Json::as_string() const {
  if (!is_string()) type_error("string", type());
  return std::get<std::string>(v_);
}

const Json::Array& Json::as_array() const {
  if (!is_array()) type_error("array", type());
  return std::get<Array>(v_);
}

Json::Array& Json::as_array() {
  if (!is_array()) type_error("array", type());
  return std::get<Array>(v_);
}

const Json::Object& Json::as_object() const {
  if (!is_object()) type_error("object", type());
  return std::get<Object>(v_);
}

Json::Object& Json::as_object() {
  if (!is_object()) type_error("object", type());
  return std::get<Object>(v_);
}

const Json* Json::find(std::string_view key) const noexcept {
  if (!is_object()) return nullptr;
  for (const auto& m : std::get<Object>(v_))
    if (m.first == key) return &m.second;
  return nullptr;
}

Json* Json::find(std::string_view key) noexcept {
  if (!is_object()) return nullptr;
  for (auto& m : std::get<Object>(v_))
    if (m.first == key) return &m.second;
  return nullptr;
}

const Json& Json::operator[](std::string_view key) const noexcept {
  const Json* j = find(key);
  return j ? *j : kNull;
}

Json& Json::operator[](std::string_view key) {
  if (is_null()) v_ = Object{};
  if (!is_object()) type_error("object", type());
  auto& obj = std::get<Object>(v_);
  for (auto& m : obj)
    if (m.first == key) return m.second;
  obj.emplace_back(std::string(key), Json());
  return obj.back().second;
}

const Json& Json::at(std::size_t i) const {
  const auto& a = as_array();
  if (i >= a.size()) throw std::out_of_range("JSON array index out of range");
  return a[i];
}

Json& Json::at(std::size_t i) {
  auto& a = as_array();
  if (i >= a.size()) throw std::out_of_range("JSON array index out of range");
  return a[i];
}

void Json::push_back(Json v) {
  if (is_null()) v_ = Array{};
  as_array().push_back(std::move(v));
}

bool Json::erase(std::string_view key) {
  if (!is_object()) return false;
  auto& obj = std::get<Object>(v_);
  for (auto it = obj.begin(); it != obj.end(); ++it) {
    if (it->first == key) {
      obj.erase(it);
      return true;
    }
  }
  return false;
}

std::size_t Json::size() const noexcept {
  if (is_array()) return std::get<Array>(v_).size();
  if (is_object()) return std::get<Object>(v_).size();
  return 0;
}

double Json::number_or(std::string_view key, double def) const {
  const Json* j = find(key);
  if (!j || j->is_null()) return def;
  if (!j->is_number()) key_error(key, "number", j->type());
  return j->as_number();
}

std::int64_t Json::int_or(std::string_view key, std::int64_t def) const {
  const Json* j = find(key);
  if (!j || j->is_null()) return def;
  if (!j->is_number()) key_error(key, "integer", j->type());
  try {
    return j->as_int();
  } catch (const JsonTypeError&) {
    throw JsonTypeError("field '" + std::string(key) + "': expected an integer");
  }
}

bool Json::bool_or(std::string_view key, bool def) const {
  const Json* j = find(key);
  if (!j || j->is_null()) return def;
  if (!j->is_bool()) key_error(key, "boolean", j->type());
  return j->as_bool();
}

std::string Json::string_or(std::string_view key, std::string_view def) const {
  const Json* j = find(key);
  if (!j || j->is_null()) return std::string(def);
  if (!j->is_string()) key_error(key, "string", j->type());
  return j->as_string();
}

double Json::number(std::string_view key) const {
  const Json* j = find(key);
  if (!j || j->is_null()) throw JsonTypeError("missing required field '" + std::string(key) + "'");
  if (!j->is_number()) key_error(key, "number", j->type());
  return j->as_number();
}

const std::string& Json::string(std::string_view key) const {
  const Json* j = find(key);
  if (!j || j->is_null()) throw JsonTypeError("missing required field '" + std::string(key) + "'");
  if (!j->is_string()) key_error(key, "string", j->type());
  return j->as_string();
}

std::vector<double> Json::numbers(std::string_view key) const {
  std::vector<double> out;
  const Json* j = find(key);
  if (!j || j->is_null()) return out;
  if (!j->is_array()) key_error(key, "array of numbers", j->type());
  out.reserve(j->size());
  for (const auto& e : j->as_array()) {
    if (!e.is_number()) key_error(key, "array of numbers", e.type());
    out.push_back(e.as_number());
  }
  return out;
}

std::vector<std::string> Json::strings(std::string_view key) const {
  std::vector<std::string> out;
  const Json* j = find(key);
  if (!j || j->is_null()) return out;
  if (!j->is_array()) key_error(key, "array of strings", j->type());
  out.reserve(j->size());
  for (const auto& e : j->as_array()) {
    if (!e.is_string()) key_error(key, "array of strings", e.type());
    out.push_back(e.as_string());
  }
  return out;
}

void Json::dump_to(std::string& out, int indent, int level) const {
  switch (type()) {
    case Type::Null: out += "null"; break;
    case Type::Bool: out += std::get<bool>(v_) ? "true" : "false"; break;
    case Type::Number: json_number(out, std::get<double>(v_)); break;
    case Type::String: json_escape(out, std::get<std::string>(v_)); break;
    case Type::Array: {
      const auto& a = std::get<Array>(v_);
      out.push_back('[');
      for (std::size_t k = 0; k < a.size(); ++k) {
        if (k) out.push_back(',');
        newline(out, indent, level + 1);
        a[k].dump_to(out, indent, level + 1);
      }
      if (!a.empty()) newline(out, indent, level);
      out.push_back(']');
      break;
    }
    case Type::Object: {
      const auto& o = std::get<Object>(v_);
      out.push_back('{');
      for (std::size_t k = 0; k < o.size(); ++k) {
        if (k) out.push_back(',');
        newline(out, indent, level + 1);
        json_escape(out, o[k].first);
        out.push_back(':');
        if (indent >= 0) out.push_back(' ');
        o[k].second.dump_to(out, indent, level + 1);
      }
      if (!o.empty()) newline(out, indent, level);
      out.push_back('}');
      break;
    }
  }
}

std::string Json::dump(int indent) const {
  std::string out;
  dump_to(out, indent, 0);
  return out;
}

Json Json::parse(std::string_view text, const JsonParseOptions& opt) { return Parser(text, opt).run(); }

bool Json::operator==(const Json& o) const {
  if (type() != o.type()) return false;
  switch (type()) {
    case Type::Null: return true;
    case Type::Bool: return std::get<bool>(v_) == std::get<bool>(o.v_);
    case Type::Number: return std::get<double>(v_) == std::get<double>(o.v_);
    case Type::String: return std::get<std::string>(v_) == std::get<std::string>(o.v_);
    case Type::Array: return std::get<Array>(v_) == std::get<Array>(o.v_);
    case Type::Object: {
      // Order-insensitive comparison; keys are unique.
      const auto& a = std::get<Object>(v_);
      const auto& b = std::get<Object>(o.v_);
      if (a.size() != b.size()) return false;
      for (const auto& m : a) {
        const Json* other = o.find(m.first);
        if (!other || !(*other == m.second)) return false;
      }
      return true;
    }
  }
  return false;
}

}  // namespace qm::net
