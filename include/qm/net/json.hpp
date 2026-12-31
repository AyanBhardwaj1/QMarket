#pragma once
// JSON value type, RFC 8259 parser and serializer.
//
// * Objects keep insertion order (a vector of members); a repeated key in the
//   input replaces the earlier value.
// * Numbers are IEEE doubles. Serialization prints integral values below 2^53
//   as integers and everything else with the shortest representation that
//   round-trips (std::to_chars). NaN and infinities serialize as null.
// * The parser validates UTF-8, decodes \u escapes including surrogate pairs,
//   rejects control characters in strings, and bounds nesting depth, so it is
//   safe to run on untrusted request bodies.

#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

namespace qm::net {

class JsonError : public std::runtime_error {
 public:
  JsonError(const std::string& what, std::size_t pos)
      : std::runtime_error(what + " at offset " + std::to_string(pos)), pos_(pos) {}
  std::size_t position() const noexcept { return pos_; }

 private:
  std::size_t pos_;
};

/// Thrown by the typed accessors when a value has the wrong type.
class JsonTypeError : public std::runtime_error {
 public:
  using std::runtime_error::runtime_error;
};

struct JsonParseOptions {
  std::size_t max_depth = 256;
  std::size_t max_length = std::size_t{64} << 20;  // bytes
};

class Json {
 public:
  enum class Type : std::uint8_t { Null, Bool, Number, String, Array, Object };
  using Array = std::vector<Json>;
  using Member = std::pair<std::string, Json>;
  using Object = std::vector<Member>;

  Json() noexcept = default;
  Json(std::nullptr_t) noexcept {}
  Json(bool b) noexcept : v_(b) {}
  template <class T, std::enable_if_t<std::is_arithmetic_v<T> && !std::is_same_v<T, bool>, int> = 0>
  Json(T x) noexcept : v_(static_cast<double>(x)) {}
  Json(const char* s) : v_(std::string(s)) {}
  Json(std::string s) noexcept : v_(std::move(s)) {}
  Json(std::string_view s) : v_(std::string(s)) {}
  Json(Array a) noexcept : v_(std::move(a)) {}
  Json(Object o) noexcept : v_(std::move(o)) {}
  template <class T, std::enable_if_t<std::is_arithmetic_v<T> && !std::is_same_v<T, bool>, int> = 0>
  Json(const std::vector<T>& xs) : v_(Array{}) {
    auto& a = std::get<Array>(v_);
    a.reserve(xs.size());
    for (const T& x : xs) a.emplace_back(static_cast<double>(x));
  }
  Json(const std::vector<std::string>& xs) : v_(Array{}) {
    auto& a = std::get<Array>(v_);
    a.reserve(xs.size());
    for (const auto& x : xs) a.emplace_back(x);
  }

  static Json array() { return Json(Array{}); }
  static Json object() { return Json(Object{}); }
  static Json object(std::initializer_list<Member> members);

  Type type() const noexcept { return static_cast<Type>(v_.index()); }
  bool is_null() const noexcept { return type() == Type::Null; }
  bool is_bool() const noexcept { return type() == Type::Bool; }
  bool is_number() const noexcept { return type() == Type::Number; }
  bool is_string() const noexcept { return type() == Type::String; }
  bool is_array() const noexcept { return type() == Type::Array; }
  bool is_object() const noexcept { return type() == Type::Object; }

  bool as_bool() const;
  double as_number() const;
  /// Integral number within [-2^53, 2^53]; throws JsonTypeError otherwise.
  std::int64_t as_int() const;
  const std::string& as_string() const;
  const Array& as_array() const;
  Array& as_array();
  const Object& as_object() const;
  Object& as_object();

  /// Object lookup. nullptr if this is not an object or the key is missing.
  const Json* find(std::string_view key) const noexcept;
  Json* find(std::string_view key) noexcept;
  bool contains(std::string_view key) const noexcept { return find(key) != nullptr; }
  /// Missing keys (or a non-object) read as null.
  const Json& operator[](std::string_view key) const noexcept;
  /// Inserts null if the key is missing; a null value becomes an empty object.
  Json& operator[](std::string_view key);
  Json& operator[](const char* key) { return (*this)[std::string_view(key)]; }
  const Json& operator[](const char* key) const noexcept { return (*this)[std::string_view(key)]; }
  /// Array element; throws std::out_of_range.
  const Json& at(std::size_t i) const;
  Json& at(std::size_t i);
  /// Appends to an array; a null value becomes an empty array.
  void push_back(Json v);
  /// Removes an object member; returns whether it existed.
  bool erase(std::string_view key);
  /// Elements of an array or members of an object; 0 for scalars.
  std::size_t size() const noexcept;

  // Typed member getters: return `def` when the key is missing or null and
  // throw JsonTypeError (naming the key) when it holds the wrong type.
  double number_or(std::string_view key, double def) const;
  std::int64_t int_or(std::string_view key, std::int64_t def) const;
  bool bool_or(std::string_view key, bool def) const;
  std::string string_or(std::string_view key, std::string_view def) const;
  /// Required members: throw JsonTypeError when missing or mistyped.
  double number(std::string_view key) const;
  const std::string& string(std::string_view key) const;
  /// Array of numbers (key missing -> empty vector).
  std::vector<double> numbers(std::string_view key) const;
  std::vector<std::string> strings(std::string_view key) const;

  std::string dump(int indent = -1) const;
  void dump_to(std::string& out, int indent = -1, int level = 0) const;
  static Json parse(std::string_view text, const JsonParseOptions& opt = {});

  bool operator==(const Json& o) const;
  bool operator!=(const Json& o) const { return !(*this == o); }

 private:
  std::variant<std::nullptr_t, bool, double, std::string, Array, Object> v_;
};

/// Appends `s` as a quoted JSON string (escaping as required, output is UTF-8).
void json_escape(std::string& out, std::string_view s);
/// Appends a number in the canonical form used by Json::dump.
void json_number(std::string& out, double x);

}  // namespace qm::net
