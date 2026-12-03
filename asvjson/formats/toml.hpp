#pragma once
// TOML serialization/parsing for asvJSON++
//
// Known limitations (documented, not bugs):
// - TOML has no null type: a NULL value is silently dropped by tomlVal(), both
//   in objects ({"a": null, "b": 1} -> b = 1) and in arrays ([1, null, 2] ->
//   [1, 2]). An object whose members are all NULL is therefore emitted as an
//   empty table ([a] in pretty mode, a = {} in compact mode), and a NULL
//   scalar ROOT emits an empty document instead of the invalid line `value = `.
// - Multi-line basic/literal strings and dotted keys are decoded but never
//   emitted: toTOML() writes every string as a single-line basic string with
//   escapes, and nests objects as [table] headers in pretty mode or as inline
//   tables in compact mode (toTOML(false)). A TOML -> JSON -> TOML round-trip
//   is one-way with respect to those three forms.
// - BINARY does not round-trip: toTOML() emits it as a base64 string and
//   fromTOML() decodes that back as STRING (it cannot be retagged without an
//   external schema). DATETIME does round-trip, by accident of the pipeline:
//   toTOML() writes the bare RFC 3339 text and the core parser auto-typing
//   retypes the quoted text as a DATETIME -- so an OFFSET date-time
//   (`t = 1979-05-27T07:32:00Z`, ms + tz offset included) comes back DATETIME,
//   while a local date / local date-time / local time (no offset) comes back
//   STRING, because the core only types the fully-offset form. The RFC 3339
//   space-separated spelling (`t = 1979-05-27 07:32:00Z`) is accepted by the
//   TOML grammar but stays a STRING here -- the core's date auto-typing knows
//   only the `T` delimiter. A DATETIME whose
//   instant gmtimeSafe cannot convert renders as the QUOTED string "null" (a
//   bare `null` is not valid TOML), so it re-parses as STRING.
// - REGEX, OBJECTID, TIMESTAMP, EXTENSION and CUSTOM_TAG have no TOML form
//   either: toTOML() writes them as text (the pattern only, the 24-hex, the
//   epoch seconds, the base64 payload, the Extended-JSON text), so fromTOML()
//   reads them back as STRING (an INT for TIMESTAMP). Before, tomlVal() had no
//   case for them at all and the member was dropped SILENTLY, so the key
//   disappeared from the document (a {"r":{"$regex":"abc"}} tree produced an
//   EMPTY TOML document).
// - Mixed-type arrays are accepted, exactly as the specification requires:
//   TOML 1.0 says "Values of different types may be mixed" (homogeneity was a
//   0.4-era rule). It has to be lenient anyway: toTOML() writes whatever JSON
//   array it is given, so a mixed array must survive the round-trip.
// - Multi-line inline tables are accepted, a lenient extension: TOML 1.0
//   allows no newline inside `{...}`, but continuation lines are gathered until
//   the braces balance and a '#' comment on a continuation line is dropped, so
//   `a = { b = 1, # c` + `d = 2 }` parses. The one-line form stays strict: a
//   '#' before the closing brace is a comment that swallows it, which leaves
//   the table unterminated, so `a = {b = 1 # c}` is an error.
// - `\` + newline basic-string continuation is accepted, a TOML 0.5 rule that
//   TOML 1.0 dropped for single-line strings: the backslash, the line break and
//   the next line's indentation are discarded, so `a = "foo \` + `bar"` folds
//   to "foobar". Only an ACTIVE trailing backslash (an odd run, so the last
//   one is not itself escaped) lets a single-line string span lines; a string
//   with no continuation still fails as unterminated.
// - Date/time value validation is deliberately weak: tomlDateTimeEnd() checks
//   the date prefix month (1-12) and day (1-31) ranges and that the time tail is
//   time-SHAPED (`HH:MM:SS` + optional fraction + optional offset), but the time
//   field VALUES go unvalidated -- `2024-01-01T99:99:99Z` decodes to the STRING
//   "2024-01-01T99:99:99Z" rather than being rejected. A malformed date prefix
//   (month/day out of range, e.g. `2024-13-01`) is NOT a date at all and fails
//   the numeric parse ("invalid number"); the same now holds for a tail that is
//   not time-shaped, e.g. `1979-05-27T07:32` (seconds omitted, a TOML 1.1 form)
//   or `1979-05-27ZZZ` -- TOML has no bare strings, so they are errors, not
//   STRING values.
// - Enforced strictly (the TOML 1.0.0 text/ABNF, all pinned by
//   testTomlSpecConformance): a bare key must be non-empty (`= 1` is a named
//   error, not a dropped line); a quoted key takes the exact basic/literal string
//   rules (an unlisted escape and a raw control byte are errors, the same way a
//   VALUE rejects them, so `"a\q" = 1` no longer morphs into the key "aq");
//   control characters other than tab are rejected inside comments; a
//   multi-line string may sit next to at most two of its own delimiter quotes
//   (mlb-quotes / mll-quotes = 1*2), so the spec's INVALID
//   `'''Here are fifteen apostrophes: ''''''''''''''''''` is a named error while
//   `''''That,' she said...''''` (run of one) stays legal; raw control bytes are
//   rejected inside multi-line strings too (the single-line forms always were).
// - Table redefinition is scoped to the resolved tree: a repeated `[a.b]`
//   header is an error, but `[items.s]` after a new `[[items]]` element is
//   accepted, because every reference to an array of tables resolves to its
//   most recently defined element.

#include "../core.hpp"

#include <cerrno>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <functional>
#include <sstream>
#include <unordered_map>
#include <unordered_set>

namespace asvJSONInternal {

inline std::string tomlEscapeStr(std::string_view s) {
  std::string out;
  out += '"';
  for (auto c : s) {
    switch (c) {
      case '"': out += "\\\""; break;
      case '\\': out += "\\\\"; break;
      case '\n': out += "\\n"; break;
      case '\t': out += "\\t"; break;
      case '\r': out += "\\r"; break;
      case '\b': out += "\\b"; break;
      case '\f': out += "\\f"; break;
      case '\x7F': out += "\\u007F"; break;
      default:
        if (static_cast<unsigned char>(c) < 0x20) {
          char buf[8];
          snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned char>(c));
          out += buf;
        } else {
          out += c;
        }
    }
  }
  out += '"';
  return out;
}

// JSON-escape a string for use in intermediate JSON output
inline std::string tomlJsonEscape(std::string_view s) {
  std::string out;
  for (auto c : s) {
    switch (c) {
      case '"': out += "\\\""; break;
      case '\\': out += "\\\\"; break;
      case '\n': out += "\\n"; break;
      case '\t': out += "\\t"; break;
      case '\r': out += "\\r"; break;
      default:
        if (static_cast<unsigned char>(c) < 0x20) {
          char buf[8];
          snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned char>(c));
          out += buf;
        } else {
          out += c;
        }
    }
  }
  return out;
}

// Parse a Unicode escape: \uXXXX (hexDigits=4) or \UXXXXXXXX (hexDigits=8).
// `s` is positioned just after the 'u'/'U'. Throws asvJSONError on malformed
// input (bad/truncated hex digit, out-of-range, or an unpaired surrogate).
inline void consumeUnicodeEscape(std::string_view& s, int hexDigits, std::string& out) {
  auto readHex = [&]() -> int {
    if (s.empty()) throw asvJSONError("truncated unicode escape in string");
    char hc = s[0]; s.remove_prefix(1);
    if (hc >= '0' && hc <= '9') return hc - '0';
    if (hc >= 'a' && hc <= 'f') return hc - 'a' + 10;
    if (hc >= 'A' && hc <= 'F') return hc - 'A' + 10;
    throw asvJSONError("invalid hex digit in unicode escape");
  };
  unsigned long cp = 0;
  for (int i = 0; i < hexDigits; i++)
    cp = cp * 16 + static_cast<unsigned long>(readHex());
  if (hexDigits == 4 && cp >= 0xD800 && cp <= 0xDBFF) {
    // High surrogate: require a following \uDC00-\uDFFF low surrogate
    if (s.size() >= 2 && s[0] == '\\' && s[1] == 'u') {
      std::string_view ls = s; ls.remove_prefix(2);
      unsigned long low = 0; bool lok = true;
      for (int i = 0; i < 4 && lok; i++) {
        if (ls.empty()) { lok = false; break; }
        char hc = ls[0]; ls.remove_prefix(1);
        if (hc >= '0' && hc <= '9') low = low * 16 + (hc - '0');
        else if (hc >= 'a' && hc <= 'f') low = low * 16 + (hc - 'a' + 10);
        else if (hc >= 'A' && hc <= 'F') low = low * 16 + (hc - 'A' + 10);
        else lok = false;
      }
      if (lok && low >= 0xDC00 && low <= 0xDFFF) {
        unsigned long combined = 0x10000 + ((cp - 0xD800) << 10) + (low - 0xDC00);
        appendUtf8Codepoint(out, static_cast<unsigned int>(combined));
        s.remove_prefix(6); // \u + 4 hex digits of the low surrogate
        return;
      }
    }
    throw asvJSONError("unpaired high surrogate in unicode escape");
  }
  if (cp >= 0xD800 && cp <= 0xDFFF)
    throw asvJSONError("unpaired surrogate in unicode escape");
  if (cp > 0x10FFFF)
    throw asvJSONError("unicode escape out of range");
  appendUtf8Codepoint(out, static_cast<unsigned int>(cp));
}

// Quote a TOML key if not a valid bare key
inline std::string tomlQuoteKey(const std::string& key) {
  // Every key lands in the document (bare or quoted key, or a [table] header
  // segment), and fromTOML now rejects a segment past MAX_STRING_LEN, so the
  // encoder must refuse it too - an unencodable key is an error, never
  // non-round-trippable output (the INI encoder convention).
  if (!asvJSONValue::checkStringLen(key.size()))
    throw asvJSONError("TOML: key too long");
  if (key.empty()) return "\"\"";
  bool bare = true;
  for (char c : key) {
    if (!std::isalnum(static_cast<unsigned char>(c)) && c != '_' && c != '-') {
      bare = false;
      break;
    }
  }
  if (bare) return key;
  std::string out = "\"";
  for (char c : key) {
    if (c == '"') out += "\\\"";
    else if (c == '\\') out += "\\\\";
    else if (c == '\n') out += "\\n";
    else if (c == '\t') out += "\\t";
    else if (c == '\r') out += "\\r";
    else if (c == '\b') out += "\\b";
    else if (c == '\f') out += "\\f";
    else if (static_cast<unsigned char>(c) < 0x20 || static_cast<unsigned char>(c) == 0x7F) {
      char buf[8];
      snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned char>(c));
      out += buf;
    } else {
      out += c;
    }
  }
  out += '"';
  return out;
}

inline std::string tomlVal(const asvJSONValue* v, int depth = 1) {
  if (!v) return "";
  using T = asvJSONValue::Type;
  switch (v->type) {
    case T::NULL_VAL: return "";
    case T::BOOL_VAL: return v->flag ? "true" : "false";
    case T::INT: return std::to_string(v->num);
    case T::DOUBLE: {
      if (std::isnan(v->dbl)) return "nan";
      if (std::isinf(v->dbl)) return v->dbl > 0 ? "inf" : "-inf";
      std::string s;
      fmtDoubleVal(v->dbl, s);
      // TOML separates int from float lexically, so an integral double must
      // keep a '.' or an exponent: fmtDoubleVal renders 1.0 as "1", which
      // would re-read as INT and lose the DOUBLE type. Mirrors the .0 suffix
      // the INI/dotenv/ADE encoders append.
      if (s.find_first_of(".eE") == std::string::npos) s += ".0";
      return s;
    }
    case T::STRING: return tomlEscapeStr(v->str_data);
    case T::TIMESTAMP:
      // The epoch seconds survive as the same INT number on a re-parse; the
      // type identity is lost (mirrors CSV/INI/Java Properties/UBJSON).
      return std::to_string(v->num);
    case T::BINARY:
      return "\"" + encodeBase64(v->bin_data.data(), v->bin_data.size()) + "\"";
    case T::EXTENSION: {
      // The payload as a quoted BASE64 string, like the other text formats; on
      // a re-parse it is a plain STRING (TOML has no binary type and no
      // subtype convention). The EXTENSION's ext_type does not survive.
      std::string b = encodeBase64(v->bin_data.data(), v->bin_data.size());
      return tomlEscapeStr(b);
    }
    case T::OBJECTID: {
      // The 12 bytes as a quoted 24-hex string.
      std::string hex;
      fmtObjectIdHexVal(v->str_data, hex);
      return tomlEscapeStr(hex);
    }
    case T::REGEX: {
      // Only the pattern text survives; the options after the NUL are dropped
      // (mirrors the CSV/INI/bencode/plist encoders).
      size_t sep = v->str_data.rfind('\0');
      std::string_view pat = (sep == std::string_view::npos)
                               ? std::string_view(v->str_data)
                               : std::string_view(v->str_data.data(), sep);
      return tomlEscapeStr(pat);
    }
    case T::CUSTOM_TAG: {
      // No native TOML form: keep the tag name AND value as the same
      // Extended-JSON convention text serialize() emits, quoted so it re-parses
      // as a STRING holding that JSON.
      std::string payload;
      v->serialize(payload, false);
      return tomlEscapeStr(payload);
    }
    case T::DATETIME: {
      std::string s;
      fmtDateTimeVal(v->timestamp, v->datetime_ms, s, v->tz_offset_min);
      // A timestamp gmtimeSafe cannot convert renders as "null"; emit it as
      // the QUOTED string "null" so the line stays valid TOML and re-parses as
      // a STRING (the same convention the INI encoder uses; a bare `null` is
      // not valid TOML and would fail the decode).
      if (s == "null") return "\"null\"";
      return s;
    }
    case T::ARRAY: {
      // Inline arrays/tables recurse; a programmatic tree deeper than the
      // parser's limit must throw, not overflow the stack (the TOML decoder
      // rejects the same depth on the way back).
      if (depth > static_cast<int>(asvJSONValue::MAX_NESTING_DEPTH))
        throw asvJSONError("TOML: nesting too deep");
      if (!v->arr) return "[]";
      std::string out = "[";
      bool first = true;
      for (size_t i = 0; i < v->arr->size(); i++) {
        std::string elem = tomlVal((*v->arr)[i].get(), depth + 1);
        if (elem.empty()) continue;
        if (!first) out += ", ";
        first = false;
        out += elem;
      }
      out += "]";
      return out;
    }
    case T::OBJECT: {
      if (depth > static_cast<int>(asvJSONValue::MAX_NESTING_DEPTH))
        throw asvJSONError("TOML: nesting too deep");
      if (!v->obj) return "{}";
      if (v->yaml_set) {
        // A YAML set is a map of null-valued keys PLUS the yaml_set flag, and
        // TOML drops null members entirely - emitted as a [table] its member
        // NAMES vanished ([s] with no keys at all). Emit the library's
        // Extended-JSON envelope as an INLINE table instead: parseTomlValue
        // feeds inline values to the core JSON parser, which recognizes the
        // sole-key/all-string $set shape and restores the flag (the same
        // convention the RON/TRON/sexpr encoders use). The header form is not
        // an option: [table] members are built by tomlNavigate, which has no
        // envelope recognition.
        std::string out = "{ " + tomlEscapeStr("$set") + " = [";
        bool first = true;
        for (const auto& [k, val] : *v->obj) {
          if (!asvJSONValue::checkStringLen(k.size()))
            throw asvJSONError("TOML: key too long");
          if (!first) out += ", ";
          first = false;
          out += tomlEscapeStr(k);
        }
        out += "] }";
        return out;
      }
      if (!v->obj || v->obj->empty()) return "{}";
      std::string out = "{";
      bool first = true;
      for (const auto& [k, val] : *v->obj) {
        std::string vs = tomlVal(val.get(), depth + 1);
        if (vs.empty()) continue;
        if (!first) out += ", ";
        first = false;
        out += tomlQuoteKey(k) + " = " + vs;
      }
      out += "}";
      return out;
    }
    default: return "";
  }
}

// Trim whitespace (spaces, tabs, \r, \n)
inline std::string_view trimSV(std::string_view s) {
  while (!s.empty() && (s[0] == ' ' || s[0] == '\t' || s[0] == '\r' || s[0] == '\n')) s.remove_prefix(1);
  while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r' || s.back() == '\n')) s.remove_suffix(1);
  return s;
}

// True when the byte may stand raw inside a TOML string. Every form forbids the
// C0 controls other than tab and forbids U+007F (ABNF basic-unescaped /
// literal-char / mlb-unescaped / mll-char stop at %x20); a multi-line form also
// takes the line-break bytes, which are its content, not a delimiter.
inline bool tomlRawCharOk(char c, bool multiline) {
  unsigned char u = static_cast<unsigned char>(c);
  if (u == 0x09) return true;
  if (multiline && (u == 0x0A || u == 0x0D)) return true;
  if (u < 0x20 || u == 0x7F) return false;
  return true;
}

// Parse a single TOML key (bare or quoted), advances s past it.
// TOML 1.0.0: quoted-key = basic-string / literal-string, so a quoted key takes
// the SAME escape and control-character rules as a value -- an unlisted escape
// is an error, not a dropped backslash, and a raw control byte never lands in a
// key (the value parser has rejected both since forever; the key parser used to
// accept them, so `"a\q" = 1` silently became the key "aq").
inline std::string parseTomlKey(std::string_view& s) {
  s = trimSV(s);
  if (s.empty()) return "";
  std::string key;
  if (s[0] == '"') {
    s.remove_prefix(1);
    bool escape = false;
    for (;;) {
      if (s.empty()) throw asvJSONError("unterminated quoted key");
      char c = s[0]; s.remove_prefix(1);
      if (escape) { escape = false;
        if (c == 'n') key += '\n';
        else if (c == 't') key += '\t';
        else if (c == 'r') key += '\r';
        else if (c == '"') key += '"';
        else if (c == '\\') key += '\\';
        else if (c == 'b') key += '\b';
        else if (c == 'f') key += '\f';
        else if (c == 'u') { consumeUnicodeEscape(s, 4, key); }
        else if (c == 'U') { consumeUnicodeEscape(s, 8, key); }
        else throw asvJSONError("unknown escape sequence in key");
        continue;
      }
      if (c == '\\') { escape = true; continue; }
      if (c == '"') break;
      if (!tomlRawCharOk(c, false))
        throw asvJSONError("raw control character in quoted key");
      key += c;
    }
  } else if (s[0] == '\'') {
    s.remove_prefix(1);
    for (;;) {
      if (s.empty()) throw asvJSONError("unterminated quoted key");
      char c = s[0]; s.remove_prefix(1);
      if (c == '\'') break;
      if (!tomlRawCharOk(c, false))
        throw asvJSONError("raw control character in literal key");
      key += c;
    }
  } else {
    // Bare key: ASCII alnum, '_', '-' (a leading/trailing high-bit byte is
    // tolerated so non-ASCII UTF-8 keys (e.g. Cyrillic) parse leniently)
    while (!s.empty() &&
           (std::isalnum(static_cast<unsigned char>(s[0])) || s[0] == '_' || s[0] == '-' ||
            (static_cast<unsigned char>(s[0]) & 0x80))) {
      key += s[0]; s.remove_prefix(1);
    }
  }
  return key;
}

// Parse dotted key path into segments
inline std::vector<std::string> parseTomlKeyPath(std::string_view& s) {
  std::vector<std::string> keys;
  while (!s.empty()) {
    s = trimSV(s);
    if (s.empty()) break;
    if (s[0] == '.') throw asvJSONError("empty key segment in dotted key path");
    bool quotedStart = (!s.empty() && (s[0] == '"' || s[0] == '\''));
    std::string key = parseTomlKey(s);
    if (!quotedStart && key.empty())
      throw asvJSONError("invalid key: unexpected character");
    if (quotedStart || !key.empty()) {
      // Bound the segment count before anything else: every segment becomes a
      // tree level (two, passing through an array of tables), and a
      // 20k-segment header also makes the canonical-path bookkeeping in
      // fromTOML quadratic (one measured 20001-segment header parsed for
      // 6.6 s; a 32 MB input could carry millions of segments).
      if (keys.size() >= static_cast<size_t>(asvJSONValue::MAX_NESTING_DEPTH))
        throw asvJSONError("TOML: nesting too deep");
      // Every segment becomes an object key, so each is bounded by
      // MAX_STRING_LEN (the INI key-length precedent): a 30 MB bare key would
      // otherwise build a tree the core parser can never reproduce.
      if (!asvJSONValue::checkStringLen(key.size()))
        throw asvJSONError("TOML: key too long");
      keys.push_back(std::move(key));
    }
    s = trimSV(s);
    if (!s.empty() && s[0] == '.') {
      s.remove_prefix(1);
      s = trimSV(s);
      // A dot must be followed by a non-empty key segment
      if (s.empty() || s[0] == '.' || s[0] == ']' || s[0] == '=' || s[0] == ',')
        throw asvJSONError("empty key segment in dotted key path");
      continue;
    }
    // Key may be followed only by a separating '=', a table/array closer, or
    // a comma/brace in an inline table -- anything else is junk like `ae` or
    // `"a"x` (previously such lines were silently dropped).
    if (!s.empty() && s[0] != '=' && s[0] != ']' && s[0] != ',' && s[0] != '}')
      throw asvJSONError("invalid character after key");
    break;
  }
  // ABNF: key = simple-key / dotted-key and unquoted-key = 1*(...), so a key is
  // never absent. `= 1` used to reach here with an empty key part and the whole
  // line was dropped, turning garbage into an EMPTY document (the spec's own
  // example marks it INVALID; only the quoted form "" is a legal empty key).
  if (keys.empty()) throw asvJSONError("TOML: key expected");
  return keys;
}

// Helper: parse a single JSON value string into an asvJSONValue
inline std::unique_ptr<asvJSONValue> tomlParseJsonValue(const std::string& jsonVal) {
  asvJSON tmp;
  tmp.allowNaNInfinity = true;
  if (!tmp.parse(std::string_view("{\"_\":" + jsonVal + "}"))) {
    throw asvJSONError("invalid TOML value");
  }
  auto v = cloneValue(tmp.getRoot()->get("_"));
  // cloneValue() returns null on OOM / node-budget exhaustion (nothrow). Throw
  // instead of returning it: every caller guards with `if (val)`, so a null
  // would silently drop the key=value pair rather than failing the parse
  // (CBOR/MessagePack/UBJSON diagnose the same condition explicitly).
  if (!v) throw asvJSONError("out of memory");
  return v;
}

// Quote-aware scanner: skip a string literal (single or triple-quoted)
// starting at position `i`. Returns the position after the closing delimiter.
static inline size_t tomlSkipString(std::string_view s, size_t i) {
  if (i >= s.size()) return i;
  char q = s[i];
  bool ml = (i + 2 < s.size() && s[i + 1] == q && s[i + 2] == q);
  i += ml ? 3 : 1;
  bool escaped = false;
  while (i < s.size()) {
    char d = s[i];
    if (escaped) { escaped = false; i++; continue; }
    if (q == '"' && d == '\\') { escaped = true; i++; continue; }
    if (d == q) {
      if (ml) {
        size_t run = 0;
        while (i + run < s.size() && s[i + run] == q) run++;
        if (run >= 3) return i + run;
        i++;
        continue;
      }
      return i + 1;
    }
    i++;
  }
  return i;
}

// Quote-aware scan that reports whether a container opened by `open` is
// already balanced on this string. Used to gather multiline array/table value
// lines until the delimiters close.
template<char OPEN, char CLOSE>
inline bool tomlBalanced(std::string_view s) {
  int depth = 0;
  size_t i = 0;
  while (i < s.size()) {
    char c = s[i];
    if (c == '"' || c == '\'') {
      i = tomlSkipString(s, i);
      continue;
    }
    if (c == '#') {
      while (i < s.size() && s[i] != '\n' && s[i] != '\r') i++;
      continue;
    }
    if (c == OPEN) depth++;
    else if (c == CLOSE) {
      depth--;
      if (depth <= 0) return true;
    }
    i++;
  }
  return false;
}

// Quote-aware scan that reports whether the array opened by the first '['
// is already balanced on this string. Used to gather multiline array value
// lines (`arr = [\n1,\n2]`) until the brackets close.
inline bool tomlArrayBalanced(std::string_view s) { return tomlBalanced<'[', ']'>(s); }

// Quote-aware scan that reports whether the inline table opened by the first '{'
// is already balanced on this string. Used to gather multiline inline table
// value lines (`a = {\n  b = 1,\n}`) until the braces close.
inline bool tomlTableBalanced(std::string_view s) { return tomlBalanced<'{', '}'>(s); }

// Finds the closing `delim` at or after `from` and returns the offset of its
// first character, or npos when the string is still open. Mirrors the
// quote-run rule of parseTomlValue(): a run of 3+ delimiters closes the string
// with its FINAL three, earlier ones in the run stay as content (`""""` is one
// content quote plus the closer). In a multi-line basic string a backslash
// escapes the next character, so `\"""` is the escape `\"` followed by two
// literal quotes and does not close the string. A multi-line literal string has
// no escapes, so the first `'''` run always closes it.
inline size_t tomlFindUnescapedDelim(std::string_view s, size_t from,
                                     std::string_view delim, bool basic) {
  const char q = delim[0];
  const size_t dl = delim.size();
  for (size_t i = from; i < s.size();) {
    if (basic && s[i] == '\\') { i += (i + 1 < s.size()) ? 2 : 1; continue; }
    if (s[i] != q) { i++; continue; }
    size_t run = 1;
    while (i + run < s.size() && s[i + run] == q) run++;
    if (run >= dl) return i + (run - dl);
    i += run;
  }
  return std::string_view::npos;
}

// Single-line basic-string state scanner for the fromTOML gather. Returns true
// once a `"..."` string opened in `s` is closed on this text, and when the
// string is STILL open, sets `*continues` when the text ends in an ACTIVE
// line-continuation backslash (an odd trailing run -- an even run means the
// backslash itself is escaped and the string simply has no closer). The `\` +
// newline fold discards the backslash, the line break and the next line's
// indentation, exactly like parseTomlValue's basic-string branch.
inline bool tomlBasicStrClosed(std::string_view s, bool* continues) {
  if (continues) *continues = false;
  if (s.size() < 2 || s[0] != '"') return false;
  size_t i = 1;
  bool escape = false;
  while (i < s.size()) {
    char c = s[i];
    if (escape) { escape = false; i++; continue; }
    if (c == '\\') {
      size_t skip = i + 1;
      while (skip < s.size() && (s[skip] == ' ' || s[skip] == '\t')) skip++;
      if (skip < s.size() && (s[skip] == '\n' || s[skip] == '\r')) {
        if (s[skip] == '\r' && skip + 1 < s.size() && s[skip + 1] == '\n') skip++;
        skip++;
        while (skip < s.size() && (s[skip] == ' ' || s[skip] == '\t' || s[skip] == '\n' || s[skip] == '\r')) skip++;
        i = skip;
        continue;
      }
      escape = true;
      i++;
      continue;
    }
    if (c == '"') return true;
    i++;
  }
  if (continues) *continues = escape;
  return false;
}

// Strip a comment (# to end of line) from one line, respecting quoted strings.
// A `"""`/`'''` multi-line string is consumed as ONE delimiter and its body is
// skipped in a single step: a '#' inside a multi-line string is content, not a
// start of a comment, so the quote run must not be counted as individual
// single-line toggles. Counting them truncated the text after an even number of
// quotes on the opening line (`key = """a" # kept` lost ` # kept`, and a
// multi-line string nested in a one-line array `[ """a" # b" ]` no longer
// balanced). A body with no closer on this line runs to the end of the line:
// the caller gathers the continuation lines unstripped, so nothing inside a
// multi-line string can be eaten as a comment.
inline std::string_view stripComment(std::string_view line, bool& inBasic, bool& inLiteral) {
  bool escape = false;
  for (size_t i = 0; i < line.size(); i++) {
    char c = line[i];
    if (escape) { escape = false; continue; }
    if (c == '\\' && inBasic) { escape = true; continue; }
    if (!inBasic && !inLiteral && (c == '"' || c == '\'')) {
      if (i + 2 < line.size() && line[i + 1] == c && line[i + 2] == c) {
        size_t after = tomlSkipString(line, i);
        if (after >= line.size()) return line; // unterminated here: rest is content
        i = after - 1;
        continue;
      }
    }
    if (c == '"' && !inLiteral) { inBasic = !inBasic; continue; }
    if (c == '\'' && !inBasic) { inLiteral = !inLiteral; continue; }
    if (!inBasic && !inLiteral && c == '#') {
      // Spec: control characters other than tab (U+0000-U+0008, U+000A-U+001F,
      // U+007F) are not permitted in comments. The comment text is dropped, so
      // an unvalidated one silently swallowed garbage -- `a = 1 # <NUL>` parsed
      // as a clean document. A CR is in the forbidden set on purpose: TOML 1.0
      // knows only LF and CRLF as newlines, so a bare CR (a legacy-Mac break)
      // never appears in a conforming comment either.
      for (size_t j = i + 1; j < line.size(); j++) {
        unsigned char u = static_cast<unsigned char>(line[j]);
        if (u == 0x09 || u == 0x0A) continue; // tab; LF cannot occur inside a line
        if (u < 0x20 || u == 0x7F) throw asvJSONError("TOML: control character in comment");
      }
      return line.substr(0, i);
    }
  }
  return line;
}

// ABNF partial-time = time-hour ":" time-minute ":" time-second [ time-secfrac ].
// The SHAPE is checked, the field VALUES are not (see the header note on the
// deliberately weak date validation). Returns the offset just past the time, or
// 0 when `s` does not continue with a time-shaped token.
inline size_t tomlTimeEnd(std::string_view s, size_t p) {
  if (p + 8 > s.size()) return 0;
  for (size_t i = 0; i < 8; i++) {
    char c = s[p + i];
    if (i == 2 || i == 5) { if (c != ':') return 0; }
    else if (!std::isdigit(static_cast<unsigned char>(c))) return 0;
  }
  p += 8;
  if (p < s.size() && s[p] == '.') {
    size_t d = p + 1;
    while (d < s.size() && std::isdigit(static_cast<unsigned char>(s[d]))) d++;
    if (d == p + 1) return 0; // a lone '.' is not a fractional part
    p = d;
  }
  return p;
}

// ABNF time-offset = "Z" / time-numoffset, time-numoffset = ("+"/"-") HH ":" MM.
// Returns the offset past the offset (unchanged when there is none), 0 on a
// malformed one.
inline size_t tomlOffsetEnd(std::string_view s, size_t p) {
  if (p >= s.size()) return p;
  if (s[p] == 'Z') return p + 1;
  if (s[p] == '+' || s[p] == '-') {
    if (p + 6 > s.size()) return 0;
    for (size_t i = 1; i <= 5; i++) {
      char c = s[p + i];
      if (i == 3) { if (c != ':') return 0; }
      else if (!std::isdigit(static_cast<unsigned char>(c))) return 0;
    }
    return p + 6;
  }
  return p;
}

// Length of the leading date/date-time token in `s` (offset-date-time, local
// date-time, optionally space-separated from the time part), or npos when `s`
// does not start with one. Month/day ranges are validated and the time tail must
// be time-SHAPED (HH:MM:SS with an optional fraction and offset), but the time
// field VALUES go unvalidated. A date prefix with a malformed tail is NOT a
// date token at all, so the value falls through to the number path and fails
// there -- TOML has no bare strings, and the old loose character munch turned
// `1979-05-27T07:32` (seconds omitted) or `1979-05-27ZZZ` into a STRING.
inline size_t tomlDateTimeEnd(std::string_view s) {
  if (s.size() < 10 || !std::isdigit(static_cast<unsigned char>(s[0])) ||
      s[4] != '-' || s[7] != '-')
    return std::string_view::npos;
  int month = (s[5] - '0') * 10 + (s[6] - '0');
  int day = (s[8] - '0') * 10 + (s[9] - '0');
  if (month < 1 || month > 12 || day < 1 || day > 31) return std::string_view::npos;
  size_t end = 10;
  // time-delim = "T" / %x20 (the space form only when a digit follows); a
  // lowercase 't' is not a delimiter in this grammar.
  bool hasDelim = end < s.size() &&
                  (s[end] == 'T' || (s[end] == ' ' && end + 1 < s.size() &&
                                     std::isdigit(static_cast<unsigned char>(s[end + 1]))));
  if (hasDelim) {
    size_t t = tomlTimeEnd(s, end + 1);
    if (t == 0) return std::string_view::npos;
    size_t o = tomlOffsetEnd(s, t);
    if (o == 0) return std::string_view::npos;
    end = o;
  }
  return end;
}

// Parse a complete TOML value into JSON string
constexpr int MAX_TOML_DEPTH = 64;

inline std::string parseTomlValue(std::string_view s, int depth = 0, bool strictTail = false, std::unordered_set<std::string>* inlineTablePaths = nullptr, const std::string& prefix = "") {
  s = trimSV(s);
  if (depth > MAX_TOML_DEPTH) throw asvJSONError("TOML value nesting too deep");
  if (s.empty()) return "null";
  auto stripCommentTail = [&]() {
    // A '#' after a closed value (ml strings, inline tables, arrays) is a
    // comment; everything to end of line is dropped. Only applied to trailing
    // junk, never inside a value or string.
    s = trimSV(s);
    if (!s.empty() && s[0] == '#') {
      size_t e = s.find_first_of("\r\n");
      s = (e == std::string_view::npos) ? std::string_view{} : s.substr(e);
    }
  };
  auto rejectTrailing = [&]() {
    if (strictTail) {
      stripCommentTail();
      if (!trimSV(s).empty())
        throw asvJSONError("trailing content after value");
    }
  };
  auto checkTailLen = [&](size_t n) {
    if (strictTail) {
      std::string_view t = trimSV(s.substr(n));
      if (!t.empty() && t[0] == '#') {
        size_t e = t.find_first_of("\r\n");
        t = (e == std::string_view::npos) ? std::string_view{} : t.substr(e);
      }
      if (!trimSV(t).empty())
        throw asvJSONError("trailing content after value");
    }
  };

  // Inline table
  if (s[0] == '{') {
    s.remove_prefix(1);
    auto obj = asvJSONValue::makeObject();
    if (!obj) throw asvJSONError("TOML: out of memory");
    std::unordered_set<std::string> seenKeys;
    bool closed = false;
    while (!s.empty()) {
      s = trimSV(s);
      if (s.empty()) break;
      if (s[0] == '}') { closed = true; s.remove_prefix(1); break; }
      if (s[0] == ',') {
        // Separator between entries
        s.remove_prefix(1);
        s = trimSV(s);
        if (s.empty() || s[0] == '}')
          throw asvJSONError("trailing comma in inline table");
      }
      auto keys = parseTomlKeyPath(s);
      s = trimSV(s);
      if (!s.empty() && s[0] == '=') { s.remove_prefix(1); s = trimSV(s); }
      int bracketDepth = 0;
      std::string valStr;
      bool commaBreak = false;
      bool inBasic = false, inLiteral = false, escape = false;
      bool inMultiBasic = false, inMultiLiteral = false;
      while (!s.empty()) {
        // A depth-0 '}' right at the current position (also immediately after
        // a closing quote -- the quote toggles below continue past it) is the
        // table closer: leave it for the outer loop, never swallow it into
        // the raw value text that parseTomlValue() will re-parse.
        if (!inBasic && !inLiteral && !escape && !inMultiBasic && !inMultiLiteral && !valStr.empty() && s[0] == '}' && bracketDepth == 0)
          break;
        char c = s[0]; s.remove_prefix(1);
        if (escape) { escape = false; valStr += c; continue; }
        if (c == '\\' && (inBasic || inMultiBasic)) { escape = true; valStr += c; continue; }
        // Triple-quote detection for multiline strings
        if (!inMultiBasic && !inMultiLiteral && c == '"' && !inLiteral) {
          if (s.size() >= 2 && s[0] == '"' && s[1] == '"') {
            inMultiBasic = true; valStr += "\"\"\""; s.remove_prefix(2); continue;
          }
          inBasic = !inBasic; valStr += c; continue;
        }
        if (!inMultiBasic && !inMultiLiteral && c == '\'' && !inBasic) {
          if (s.size() >= 2 && s[0] == '\'' && s[1] == '\'') {
            inMultiLiteral = true; valStr += "'''"; s.remove_prefix(2); continue;
          }
          inLiteral = !inLiteral; valStr += c; continue;
        }
        // Close multiline string delimiters
        if (inMultiBasic && c == '"' && s.size() >= 2 && s[0] == '"' && s[1] == '"') {
          inMultiBasic = false; valStr += "\"\"\""; s.remove_prefix(2); continue;
        }
        if (inMultiLiteral && c == '\'' && s.size() >= 2 && s[0] == '\'' && s[1] == '\'') {
          inMultiLiteral = false; valStr += "'''"; s.remove_prefix(2); continue;
        }
        // Newlines are allowed inside multiline strings
        if (c == '\n' || c == '\r') {
          if (inMultiBasic || inMultiLiteral || bracketDepth > 0) { valStr += c; continue; }
          throw asvJSONError("newline not allowed in inline table");
        }
        if (!inBasic && !inLiteral && !inMultiBasic && !inMultiLiteral) {
          if (c == '{' || c == '[') bracketDepth++;
          if (c == '}' || c == ']') bracketDepth--;
          if (c == ',' && bracketDepth == 0) { commaBreak = true; break; }
        }
        valStr += c;
      }
      if (trimSV(std::string_view(valStr)).empty())
        throw asvJSONError("missing value for key in inline table");
      std::string childPrefix = prefix;
      for (size_t ki = 0; ki < keys.size(); ki++) {
        if (!childPrefix.empty()) childPrefix += '.';
        childPrefix += keys[ki];
      }
      std::string valJson = parseTomlValue(trimSV(std::string_view(valStr)), depth + 1, true, inlineTablePaths, childPrefix);
      if (!keys.empty()) {
        std::string fullKey;
        for (size_t ki = 0; ki < keys.size(); ki++) {
          if (ki > 0) fullKey += '.';
          fullKey += keys[ki];
        }
        if (!seenKeys.insert(fullKey).second)
          throw asvJSONError("duplicate key '" + fullKey + "' in inline table");

        // Build nested object tree to avoid duplicate-key JSON output for dotted keys
        auto val = tomlParseJsonValue(valJson);
        if (val) {
          asvJSONValue* cur = obj.get();
          for (size_t i = 0; i < keys.size() - 1; i++) {
            auto it = cur->obj->find(keys[i]);
            if (it == cur->obj->end()) {
              auto newObj = asvJSONValue::makeObject();
              if (!newObj) throw asvJSONError("TOML: out of memory");
              auto* raw = newObj.get();
              cur->obj->emplace(keys[i], std::move(newObj));
              cur = raw;
            } else {
              if (it->second->type != asvJSONValue::OBJECT)
                throw asvJSONError("key '" + keys[i] + "' is not a table in inline table");
              cur = it->second.get();
            }
          }
          if (cur->obj->find(keys.back()) != cur->obj->end())
            throw asvJSONError("duplicate key '" + keys.back() + "' in inline table");
          cur->obj->emplace(keys.back(), std::move(val));
        }
      }
      s = trimSV(s);
      if (commaBreak) {
        if (s.empty() || s[0] == '}')
          throw asvJSONError("trailing comma in inline table");
      } else if (!s.empty() && s[0] != '}') {
        throw asvJSONError("expected ',' or '}' in inline table");
      }
    }
    if (!closed) throw asvJSONError("unterminated inline table");
    rejectTrailing();
    // Mark all paths created by this inline table as immutable (closed for extension)
    if (inlineTablePaths) {
      std::function<void(const asvJSONValue*, const std::string&)> markPaths;
      markPaths = [&](const asvJSONValue* objVal, const std::string& p) {
        if (!objVal || objVal->type != asvJSONValue::OBJECT || !objVal->obj) return;
        for (auto& kv : *objVal->obj) {
          std::string fullPath = p.empty() ? kv.first : p + "." + kv.first;
          inlineTablePaths->insert(fullPath);
          markPaths(kv.second.get(), fullPath);
        }
      };
      if (!prefix.empty()) inlineTablePaths->insert(prefix);
      markPaths(obj.get(), prefix);
    }
    std::string json;
    obj->serialize(json, false);
    return json;
  }

  // Multi-line basic string """..."""
  if (s.size() >= 3 && s[0] == '"' && s[1] == '"' && s[2] == '"') {
    s.remove_prefix(3);
    std::string val;
    // Trim the single line break immediately after the opening delimiter
    // (LF or CRLF); a second \n keeps as content ("\n\n" -> "\n").
    if (!s.empty() && s[0] == '\r') s.remove_prefix(1);
    if (!s.empty() && s[0] == '\n') s.remove_prefix(1);
    bool escape = false;
    for (;;) {
      if (s.empty()) throw asvJSONError("unterminated string");
      char c = s[0]; s.remove_prefix(1);
      if (escape) { escape = false;
        if (c == 'n') val += '\n'; else if (c == 't') val += '\t';
        else if (c == 'r') val += '\r'; else if (c == '"') val += '"';
        else if (c == '\\') val += '\\'; else if (c == 'b') val += '\b';
        else if (c == 'f') val += '\f';
        else if (c == 'u') { consumeUnicodeEscape(s, 4, val); }
        else if (c == 'U') { consumeUnicodeEscape(s, 8, val); }
        else throw asvJSONError("unknown escape sequence in string");
        continue;
      }
      if (c == '\\') {
        // A backslash escapes the next character, so `\"""` is the escape `\"`
        // (one quote) plus the two literal quotes that follow it -- the generic
        // escape path below already yields `"""` here, and consuming the three
        // quotes as one unit would swallow a real closer when they start a run
        // of four (`x = """\"""""`).
        // Check for line continuation (backslash at end of line)
        size_t skip = 0;
        while (skip < s.size() && (s[skip] == ' ' || s[skip] == '\t')) skip++;
        if (skip < s.size() && (s[skip] == '\n' || s[skip] == '\r')) {
          if (s[skip] == '\r' && skip + 1 < s.size() && s[skip + 1] == '\n') skip++;
          skip++;
          while (skip < s.size() && (s[skip] == ' ' || s[skip] == '\t' || s[skip] == '\n' || s[skip] == '\r')) skip++;
          s.remove_prefix(skip);
          continue;
        }
        escape = true; continue;
      }
      if (c == '"') {
        // A run of 1-2 unescaped quotes is content; a run of 3+ closes the
        // string with its final three quotes, any earlier quotes in the run
        // keep as content (e.g. `"""""` = two content quotes + the closer).
        // ABNF ml-basic-body allows at most TWO quotes next to each other
        // (mlb-quotes = 1*2quotation-mark), so a longer run than
        // 2 content + 3 closer is content the grammar cannot express --
        // `str5 = """Here are three quotation marks: """."""` is the spec's
        // own INVALID example.
        size_t r = 0;
        while (r < s.size() && s[r] == '"') r++;
        size_t total = 1 + r; // including the already-consumed c
        if (total >= 3) {
          if (total > 5) throw asvJSONError("too many adjacent quotes in multi-line string");
          val.append(total - 3, '"');
          s.remove_prefix(r);
          break;
        }
        val.append(total, '"');
        s.remove_prefix(r);
        continue;
      }
      if (!tomlRawCharOk(c, true))
        throw asvJSONError("raw control character in multi-line string");
      val += c;
    }
    rejectTrailing();
    return "\"" + tomlJsonEscape(val) + "\"";
  }

  // Multi-line literal string '''...'''
  if (s.size() >= 3 && s[0] == '\'' && s[1] == '\'' && s[2] == '\'') {
    s.remove_prefix(3);
    // Trim the single line break immediately after the opening delimiter
    // (LF or CRLF); a second \n keeps as content ("\n\n" -> "\n").
    if (!s.empty() && s[0] == '\r') s.remove_prefix(1);
    if (!s.empty() && s[0] == '\n') s.remove_prefix(1);
    std::string val;
    for (;;) {
      if (s.empty()) throw asvJSONError("unterminated string");
      char c = s[0]; s.remove_prefix(1);
      if (c == '\'') {
        // A run of 1-2 unescaped quotes is content; a run of 3+ closes the
        // string with its final three quotes, any earlier quotes in the run
        // keep as content (e.g. `'''''` = two content quotes + the closer).
        // mll-quotes = 1*2apostrophe caps that content part at two, which is
        // why the spec marks the fifteen-trailing-apostrophes form INVALID:
        //   apos15 = '''Here are fifteen apostrophes: ''''''''''''''''''
        size_t r = 0;
        while (r < s.size() && s[r] == '\'') r++;
        size_t total = 1 + r; // including the already-consumed c
        if (total >= 3) {
          if (total > 5) throw asvJSONError("too many adjacent apostrophes in multi-line literal string");
          val.append(total - 3, '\'');
          s.remove_prefix(r);
          break;
        }
        val.append(total, '\'');
        s.remove_prefix(r);
        continue;
      }
      if (!tomlRawCharOk(c, true))
        throw asvJSONError("raw control character in multi-line literal string");
      val += c;
    }
    rejectTrailing();
    return "\"" + tomlJsonEscape(val) + "\"";
  }

  // Inline array
  if (s[0] == '[') {
    s.remove_prefix(1);
    std::string json = "[";
    bool first = true;
    int bracketDepth = 0;
    std::string cur;
    bool inBasic = false, inLiteral = false, escape = false;
    bool inMultiBasic = false, inMultiLiteral = false;
    bool closed = false;
    auto flushVal = [&]() {
      std::string trimmed = std::string(trimSV(std::string_view(cur)));
      if (!trimmed.empty()) {
        if (!first) json += ',';
        first = false;
        json += parseTomlValue(std::string_view(trimmed), depth + 1, true, inlineTablePaths, prefix);
      }
      cur.clear();
    };
    auto skipToEol = [&]() {
      const char* p = s.data();
      const char* e = s.data() + s.size();
      while (p < e && *p != '\n' && *p != '\r') p++;
      s = std::string_view(p, static_cast<size_t>(e - p));
    };
    while (!s.empty()) {
      char c = s[0]; s.remove_prefix(1);
      if (escape) { escape = false; cur += c; continue; }
      if (c == '\\' && (inBasic || inMultiBasic)) { escape = true; cur += c; continue; }
      // Triple-quote detection for multiline strings
      if (!inMultiBasic && !inMultiLiteral && c == '"' && !inLiteral) {
        if (s.size() >= 2 && s[0] == '"' && s[1] == '"') {
          inMultiBasic = true; cur += "\"\"\""; s.remove_prefix(2); continue;
        }
        inBasic = !inBasic; cur += c; continue;
      }
      if (!inMultiBasic && !inMultiLiteral && c == '\'' && !inBasic) {
        if (s.size() >= 2 && s[0] == '\'' && s[1] == '\'') {
          inMultiLiteral = true; cur += "'''"; s.remove_prefix(2); continue;
        }
        inLiteral = !inLiteral; cur += c; continue;
      }
      // Close multiline string delimiters
      if (inMultiBasic && c == '"' && s.size() >= 2 && s[0] == '"' && s[1] == '"') {
        inMultiBasic = false; cur += "\"\"\""; s.remove_prefix(2); continue;
      }
      if (inMultiLiteral && c == '\'' && s.size() >= 2 && s[0] == '\'' && s[1] == '\'') {
        inMultiLiteral = false; cur += "'''"; s.remove_prefix(2); continue;
      }
      if (!inBasic && !inLiteral && !inMultiBasic && !inMultiLiteral) {
        if (c == '#') { skipToEol(); continue; }
        // Newlines separate elements in a multiline array (comma optional)
        if (c == '\n' || c == '\r') { flushVal(); continue; }
        if (c == '[') { bracketDepth++; cur += c; continue; }
        if (c == ']') {
          if (bracketDepth == 0) {
            // A trailing comma is legal in both single-line and multiline arrays (TOML 1.0)
            flushVal();
            closed = true;
            break;
          }
          bracketDepth--; cur += c; continue;
        }
        if (c == ',' && bracketDepth == 0) {
          // Consecutive / leading comma with no element is invalid
          if (trimSV(std::string_view(cur)).empty())
            throw asvJSONError("missing element in inline array");
          flushVal();
          continue;
        }
        if (c == '{' || c == '}') { bracketDepth = (c == '{') ? bracketDepth + 1 : bracketDepth - 1; cur += c; continue; }
      }
      cur += c;
    }
    if (!closed) throw asvJSONError("unterminated array");
    // Only whitespace or a trailing comment may follow the closing bracket
    // (a '#' comment can only reach here via gathered continuation lines)
    for (;;) {
      s = trimSV(s);
      if (s.empty()) break;
      if (s[0] == '#') {
        while (!s.empty() && s[0] != '\n' && s[0] != '\r') s.remove_prefix(1);
        continue;
      }
      throw asvJSONError("trailing content after value");
    }
    json += "]";
    return json;
  }

  // Boolean
  if (s.substr(0, 4) == "true" && (s.size() == 4 || s[4] == ',' || s[4] == ']' || s[4] == '}' || s[4] == '#' || s[4] == ' ' || s[4] == '\t')) {
    checkTailLen(4);
    return "true";
  }
  if (s.substr(0, 5) == "false" && (s.size() == 5 || s[5] == ',' || s[5] == ']' || s[5] == '}' || s[5] == '#' || s[5] == ' ' || s[5] == '\t')) {
    checkTailLen(5);
    return "false";
  }

  // Date/time (optionally space-separated local datetime)
  if (size_t dtEnd = tomlDateTimeEnd(s); dtEnd != std::string_view::npos) {
    checkTailLen(dtEnd);
    return "\"" + std::string(s.substr(0, dtEnd)) + "\"";
  }

  // Local time: HH:MM:SS[.ffffff]
  if (s.size() >= 8 && std::isdigit(static_cast<unsigned char>(s[0])) &&
      std::isdigit(static_cast<unsigned char>(s[1])) && s[2] == ':' &&
      std::isdigit(static_cast<unsigned char>(s[3])) && std::isdigit(static_cast<unsigned char>(s[4])) && s[5] == ':' &&
      std::isdigit(static_cast<unsigned char>(s[6])) && std::isdigit(static_cast<unsigned char>(s[7]))) {
    size_t end = 8;
    while (end < s.size() && s[end] == '.') {
      end++;
      while (end < s.size() && std::isdigit(static_cast<unsigned char>(s[end]))) end++;
    }
    checkTailLen(end);
    return "\"" + std::string(s.substr(0, end)) + "\"";
  }

  // Basic string "..."
  if (s[0] == '"') {
    s.remove_prefix(1);
    std::string val;
    bool escape = false;
    for (;;) {
      if (s.empty()) throw asvJSONError("unterminated string");
      char c = s[0]; s.remove_prefix(1);
      if (escape) { escape = false;
        if (c == 'n') val += '\n'; else if (c == 't') val += '\t';
        else if (c == 'r') val += '\r'; else if (c == '"') val += '"';
        else if (c == '\\') val += '\\'; else if (c == 'b') val += '\b';
        else if (c == 'f') val += '\f';
        else if (c == 'u') { consumeUnicodeEscape(s, 4, val); }
        else if (c == 'U') { consumeUnicodeEscape(s, 8, val); }
        else throw asvJSONError("unknown escape sequence in string");
        continue;
      }
      if (c == '\\') {
        // Line continuation: a backslash directly before a line break discards
        // itself, the break and the next line's indentation (a TOML 0.5 rule
        // kept for single-line strings as a lenient extension -- TOML 1.0 moved
        // it to multi-line strings only). fromTOML gathers the continuation
        // lines before this parser sees the value.
        size_t skip = 0;
        while (skip < s.size() && (s[skip] == ' ' || s[skip] == '\t')) skip++;
        if (skip < s.size() && (s[skip] == '\n' || s[skip] == '\r')) {
          if (s[skip] == '\r' && skip + 1 < s.size() && s[skip + 1] == '\n') skip++;
          skip++;
          while (skip < s.size() && (s[skip] == ' ' || s[skip] == '\t' || s[skip] == '\n' || s[skip] == '\r')) skip++;
          s.remove_prefix(skip);
          continue;
        }
        escape = true; continue;
      }
      if (c == '"') break;
      if ((static_cast<unsigned char>(c) < 0x20 && c != '\t') || static_cast<unsigned char>(c) == 0x7F)
        throw asvJSONError("raw control character in basic string");
      val += c;
    }
    rejectTrailing();
    return "\"" + tomlJsonEscape(val) + "\"";
  }

  // Literal string '...'
  if (s[0] == '\'') {
    s.remove_prefix(1);
    std::string val;
    for (;;) {
      if (s.empty()) throw asvJSONError("unterminated string");
      char c = s[0]; s.remove_prefix(1);
      if (c == '\'') break;
      if ((static_cast<unsigned char>(c) < 0x20 && c != '\t') || static_cast<unsigned char>(c) == 0x7F)
        throw asvJSONError("raw control character in literal string");
      val += c;
    }
    rejectTrailing();
    return "\"" + tomlJsonEscape(val) + "\"";
  }

  // Hex, octal, binary
  if (s.size() >= 2 && s[0] == '0') {
    auto validBaseTail = [&](size_t idx) {
      if (idx < s.size()) {
        char d = s[idx];
        if (d != ' ' && d != '\t' && d != ',' && d != ']' && d != '}' && d != '#' && d != '\r' && d != '\n')
          throw asvJSONError("invalid character after integer");
      }
      checkTailLen(idx);
    };
    if (s[1] == 'x' || s[1] == 'X') {
      uint64_t hv = 0; size_t pos = 0; size_t idx = 2;
      bool prevDigit = false;
      while (idx < s.size() && (std::isxdigit(static_cast<unsigned char>(s[idx])) || s[idx] == '_')) {
        char c = s[idx];
        if (c == '_') {
          // Underscores must be flanked by digits
          if (!prevDigit || idx + 1 >= s.size() || !std::isxdigit(static_cast<unsigned char>(s[idx + 1])))
            throw asvJSONError("invalid underscore in hex integer");
        } else {
          prevDigit = true;
          uint64_t digit = (c <= '9') ? static_cast<uint64_t>(c - '0')
                                      : static_cast<uint64_t>(std::tolower(static_cast<unsigned char>(c)) - 'a' + 10);
          if (hv > (UINT64_MAX - digit) / 16) throw asvJSONError("hex integer out of range");
          hv = hv * 16 + digit; pos++;
        }
        idx++;
      }
      if (pos == 0) throw asvJSONError("invalid hex integer");
      validBaseTail(idx);
      if (hv > static_cast<uint64_t>(INT64_MAX))
        throw asvJSONError("hex integer out of range");
      return std::to_string(static_cast<long long>(hv));
    }
    if (s[1] == 'o' || s[1] == 'O') {
      uint64_t ov = 0; size_t pos = 0; size_t idx = 2;
      bool prevDigit = false;
      while (idx < s.size() && ((s[idx] >= '0' && s[idx] <= '7') || s[idx] == '_')) {
        char c = s[idx];
        if (c == '_') {
          if (!prevDigit || idx + 1 >= s.size() || s[idx + 1] < '0' || s[idx + 1] > '7')
            throw asvJSONError("invalid underscore in octal integer");
        } else {
          prevDigit = true;
          uint64_t digit = static_cast<uint64_t>(c - '0');
          if (ov > (UINT64_MAX - digit) / 8) throw asvJSONError("octal integer out of range");
          ov = ov * 8 + digit; pos++;
        }
        idx++;
      }
      if (pos == 0) throw asvJSONError("invalid octal integer");
      validBaseTail(idx);
      if (ov > static_cast<uint64_t>(INT64_MAX))
        throw asvJSONError("octal integer out of range");
      return std::to_string(static_cast<long long>(ov));
    }
    if (s[1] == 'b' || s[1] == 'B') {
      uint64_t bv = 0; size_t pos = 0; size_t idx = 2;
      bool prevDigit = false;
      while (idx < s.size() && (s[idx] == '0' || s[idx] == '1' || s[idx] == '_')) {
        char c = s[idx];
        if (c == '_') {
          if (!prevDigit || idx + 1 >= s.size() || (s[idx + 1] != '0' && s[idx + 1] != '1'))
            throw asvJSONError("invalid underscore in binary integer");
        } else {
          prevDigit = true;
          uint64_t digit = static_cast<uint64_t>(c - '0');
          if (bv > (UINT64_MAX - digit) / 2) throw asvJSONError("binary integer out of range");
          bv = bv * 2 + digit; pos++;
        }
        idx++;
      }
      if (pos == 0) throw asvJSONError("invalid binary integer");
      validBaseTail(idx);
      if (bv > static_cast<uint64_t>(INT64_MAX))
        throw asvJSONError("binary integer out of range");
      return std::to_string(static_cast<long long>(bv));
    }
  }

  // Number / float / inf / nan
  std::string numStr;
  size_t pos = 0;
  if (pos < s.size() && (s[pos] == '-' || s[pos] == '+')) { numStr += s[pos]; pos++; }
  auto isDelim = [&](size_t next) -> bool {
    return next >= s.size() || s[next] == ' ' || s[next] == '\t' || s[next] == ',' || s[next] == ']' || s[next] == '}' || s[next] == '#' || s[next] == '\r' || s[next] == '\n';
  };
  // inf / nan are case-sensitive lowercase literals per the TOML spec
  if (s.substr(pos, 3) == "inf" && isDelim(pos + 3)) {
    checkTailLen(pos + 3);
    return (numStr == "-") ? "-Infinity" : "Infinity";
  }
  if (s.substr(pos, 3) == "nan" && isDelim(pos + 3)) {
    checkTailLen(pos + 3);
    return (numStr == "-") ? "-NaN" : "NaN";
  }
  if (pos >= s.size()) {
    if (numStr.empty()) return "null";
    throw asvJSONError("invalid number: missing digits after sign");
  }
  bool isFloat = false;
  bool inExp = false;
  std::string raw;
  while (pos < s.size()) {
    char c = s[pos];
    bool isDigitC = (c >= '0' && c <= '9');
    bool isE = (c == 'e' || c == 'E');
    if (isDigitC || c == '.' || c == '_' || isE ||
        ((c == '+' || c == '-') && !raw.empty() && (raw.back() == 'e' || raw.back() == 'E'))) {
      // Underscores are only permitted within the integer/fractional parts,
      // never in the exponent or right after a sign/separator.
      if (c == '_' && (inExp || raw.empty() || raw.back() == 'e' || raw.back() == 'E' ||
                       raw.back() == '+' || raw.back() == '-' || raw.back() == '.'))
        throw asvJSONError("invalid underscore in number");
      if (isE) { isFloat = true; inExp = true; }
      else if (c == '.') isFloat = true;
      raw += c;
      pos++;
    } else {
      break;
    }
  }
  if (raw.empty()) throw asvJSONError("invalid number");
  std::string tok = numStr + raw;
  // Underscores must be flanked by digits
  for (size_t i = 0; i < tok.size(); i++) {
    if (tok[i] == '_' && (i == 0 || i + 1 >= tok.size() ||
                          !std::isdigit(static_cast<unsigned char>(tok[i - 1])) ||
                          !std::isdigit(static_cast<unsigned char>(tok[i + 1]))))
      throw asvJSONError("invalid underscore in number");
  }
  std::string clean;
  clean.reserve(tok.size());
  for (char c : tok) if (c != '_') clean += c;
  size_t b = 0;
  if (!clean.empty() && (clean[0] == '-' || clean[0] == '+')) b = 1;
  std::string body = clean.substr(b);
  if (body.empty()) throw asvJSONError("invalid number");
  bool isFloatNum = isFloat || body.find_first_of(".eE") != std::string::npos;
  if (isFloatNum) {
    size_t p = 0;
    size_t ipStart = p;
    while (p < body.size() && std::isdigit(static_cast<unsigned char>(body[p]))) p++;
    if (p == ipStart) throw asvJSONError("invalid float: missing integer part");
    if (body[ipStart] == '0' && p - ipStart > 1)
      throw asvJSONError("leading zeros are not allowed in numbers");
    if (p < body.size() && body[p] == '.') {
      p++;
      size_t fpStart = p;
      while (p < body.size() && std::isdigit(static_cast<unsigned char>(body[p]))) p++;
      if (p == fpStart) throw asvJSONError("invalid float: missing fractional part");
    }
    if (p < body.size() && (body[p] == 'e' || body[p] == 'E')) {
      p++;
      if (p < body.size() && (body[p] == '+' || body[p] == '-')) p++;
      size_t epStart = p;
      while (p < body.size() && std::isdigit(static_cast<unsigned char>(body[p]))) p++;
      if (p == epStart) throw asvJSONError("invalid float: missing exponent digits");
    }
    if (p != body.size()) throw asvJSONError("invalid float");
  } else {
    size_t p = 0;
    while (p < body.size() && std::isdigit(static_cast<unsigned char>(body[p]))) p++;
    if (p != body.size()) throw asvJSONError("invalid number");
    if (body[0] == '0' && p > 1) throw asvJSONError("leading zeros are not allowed in numbers");
  }
  // Reject numeric overflow (exponent / out-of-range integer)
  errno = 0;
  {
    char* endp = nullptr;
    if (isFloatNum) {
      double dv = asvStrtod(clean.c_str(), &endp);
      if (errno == ERANGE || std::isinf(dv))
        throw asvJSONError("number out of range");
    } else {
      std::strtoll(clean.c_str(), &endp, 10);
      if (errno == ERANGE)
        throw asvJSONError("integer out of range");
    }
  }
  // Check for trailing content after number
  checkTailLen(pos);
  if (!clean.empty() && clean[0] == '+') clean.erase(0, 1);
  return clean;
}

// --- Encoder ---
inline void tomlEmitVal(const asvJSONValue* v, const std::string& prefix, bool needHeader, std::string& out, bool pretty = true, int depth = 1) {
  using T = asvJSONValue::Type;
  if (!v) return;

  auto emitHeader = [&](const std::string& path, bool isArray) {
    out += '[';
    if (isArray) out += '[';
    out += path;
    if (isArray) out += ']';
    out += "]\n";
  };

  if (v->type == T::OBJECT && v->obj) {
    if (depth > static_cast<int>(asvJSONValue::MAX_NESTING_DEPTH))
      throw asvJSONError("TOML: nesting too deep");
    if (v->yaml_set) {
      // A set has no table spelling: as the whole document a header table would
      // empty it (null members are dropped), so wrap it under `value =` the way
      // a scalar/array root is wrapped. Non-root sets never reach here because
      // isSubtable() below routes them through tomlVal's inline envelope form.
      out += "value = " + tomlVal(v, depth) + "\n";
      return;
    }
    if (!pretty) {
      // Compact: inline all nested objects as {key = val} tables
      for (const auto& [k, val] : *v->obj) {
        std::string qk = tomlQuoteKey(k);
        std::string vs = tomlVal(val.get(), depth + 1);
        if (!vs.empty()) out += qk + " = " + vs + "\n";
      }
    } else {
      // Expanded: use [section] headers for nested objects.
      // TOML scopes bare "key = value" lines to the current table (the most
      // recent [header]). A table's own scalar members must therefore be
      // emitted BEFORE any child subtable header: else a sibling emitted after
      // "[child]" would leak into the child table ({"o":{"a":1},"y":1} would
      // move y inside o). Scalar members first, subtable headers after.
      auto isSubtable = [](const asvJSONValue* val) {
        // A yaml_set object is NEVER a [table]: its members are null-valued and
        // a header table drops them (the set's names would disappear). It goes
        // through tomlVal as the inline `$set` envelope instead (see tomlVal).
        if (val->type == T::OBJECT) return !val->yaml_set;
        if (val->type == T::ARRAY && val->arr && !val->arr->empty()) {
          for (const auto& e : *val->arr) {
            if (e->type != T::OBJECT) return false;
            if (e->yaml_set) return false;   // same reason: inline, not [[table]]
          }
          return true;
        }
        return false;
      };
      if (needHeader && !prefix.empty()) {
        emitHeader(prefix, false);
      }
      // First pass: this table's scalar members (including primitive arrays).
      for (const auto& [k, val] : *v->obj) {
        if (isSubtable(val.get())) continue;
        std::string qk = tomlQuoteKey(k);
        std::string vs = tomlVal(val.get(), depth + 1);
        if (!vs.empty()) {
          out += qk + " = " + vs + "\n";
        }
      }
      // Second pass: child subtable headers.
      for (const auto& [k, val] : *v->obj) {
        if (!isSubtable(val.get())) continue;
        std::string qk = tomlQuoteKey(k);
        std::string fullKey = prefix.empty() ? qk : prefix + "." + qk;
        if (val->type == T::OBJECT) {
          tomlEmitVal(val.get(), fullKey, true, out, true, depth + 1);
        } else {
          // Array of tables: one `[[path]]` header per element. Elements may
          // carry subtables with the same name -- TOML resolves every reference
          // to an array of tables to the most recently defined element, so
          // `[[items]] [items.s] [[items]] [items.s]` is legal and each
          // `[items.s]` lands in the element above it. No inline-table
          // fallback is needed for that case.
          for (const auto& elem : *val->arr) {
            emitHeader(fullKey, true);
            tomlEmitVal(elem.get(), fullKey, false, out, true, depth + 1);
          }
        }
      }
    }
  } else if (v->type == T::ARRAY && v->arr) {
    if (depth > static_cast<int>(asvJSONValue::MAX_NESTING_DEPTH))
      throw asvJSONError("TOML: nesting too deep");
    // Only tables carry `[key]` headers, never arrays. This branch is reached
    // (when at all) with `needHeader` already false -- the callers hand in an
    // OBJECT or OBJECT-array elements -- so forward it explicitly as false
    // rather than re-forwarding the parameter.
    for (const auto& elem : *v->arr)
      tomlEmitVal(elem.get(), prefix, false, out, pretty, depth + 1);
  }
}

inline void asvJSONValue::toTOML(std::string& out, bool pretty) const {
  using T = asvJSONValue::Type;
  if (type == T::OBJECT) {
    tomlEmitVal(this, "", false, out, pretty);
  } else if (type == T::ARRAY && arr) {
    // The TOML decoder ALWAYS builds a root OBJECT, so a wrapped array root sits
    // one container deeper than the encoder's default depth 1 (root object =
    // level 1, the array under `value`/`items` = level 2; an array-of-tables
    // element is root object + `item` array + element = level 3). The encoder
    // must charge those wrapper levels or a 48-deep tree encodes and the decoder
    // rejects it (wave 53 / axis 35).
    if (!pretty) {
      out += "value = " + tomlVal(this, 2) + "\n";
    } else {
      bool allObjects = true;
      for (const auto& elem : *arr)
        if (elem->type != T::OBJECT) { allObjects = false; break; }
      if (allObjects && !arr->empty()) {
        for (const auto& elem : *arr) {
          out += "[[item]]\n";
          tomlEmitVal(elem.get(), "item", false, out, true, 3);
        }
      } else {
        out += "items = " + tomlVal(this, 2) + "\n";
      }
    }
  } else {
    std::string valueOut = tomlVal(this);
    // TOML has no null, so a NULL scalar ROOT (tomlVal returns "") would emit
    // the invalid line `value = `. Emit an empty document instead -- the same
    // silent-drop rule that governs NULL inside objects and arrays.
    if (!valueOut.empty()) out += "value = " + valueOut + "\n";
  }
}

// --- Decoder ---
// Helper: navigate/create path in a tree, return the final object at the path
// Container depth of the node a header/dotted path resolves to (root object =
// level 1; passing through an array of tables counts the array AND its last
// element; a scalar counts as one level, and the next segment would fail on it
// anyway). Returns the deepest level reached when the path does not fully
// exist yet, so callers can guard the node they are about to create.
inline int tomlPathDepth(asvJSONValue* root, const std::vector<std::string>& path) {
  asvJSONValue* cur = root;
  int levels = 1;
  for (const auto& seg : path) {
    if (!cur || cur->type != asvJSONValue::OBJECT || !cur->obj) return levels;
    auto it = cur->obj->find(seg);
    if (it == cur->obj->end()) return levels;
    cur = it->second.get();
    if (cur->type == asvJSONValue::ARRAY) {
      levels += 1;
      if (cur->arr && !cur->arr->empty() && cur->arr->back()->type == asvJSONValue::OBJECT) {
        cur = cur->arr->back().get();
        levels += 1;
      }
    } else {
      levels += 1;
    }
  }
  return levels;
}

inline asvJSONValue* tomlNavigate(asvJSONValue* cur, const std::vector<std::string>& path,
                                  bool create = true, int baseLevels = 1) {
  // Guard the chain this navigation CREATES: an uncapped dotted key or header
  // path (`[a.b.c...]`) built a 250-level object chain no parser could produce
  // (serialize null-degrades it, the document stops surviving its own
  // round-trip) and an `[[a]]/[[a.b]]/...` header chain adds TWO levels per
  // segment (array + element), 30 headers reaching depth 61. Same guard class
  // as setByPointer's segment cap (f167068) and applyPatch's chain cap
  // (2e598a1); `baseLevels` lets callers that start below the root pass the
  // real depth of the start node (an element of an array of tables).
  // Every emplace is also bounded by MAX_OBJECT_SIZE (the INI guard analog):
  // one `k = 1` line per key grew the root object to 1.2M entries (> 1M)
  // under the 32 MB input cap.
  int levels = baseLevels;
  for (const auto& seg : path) {
    if (!cur || cur->type != asvJSONValue::OBJECT || !cur->obj) {
      if (!create) return nullptr;
      throw asvJSONError("cannot navigate through non-object node");
    }
    auto it = cur->obj->find(seg);
    if (it == cur->obj->end()) {
      if (!create) return nullptr;
      if (levels + 1 > static_cast<int>(asvJSONValue::MAX_NESTING_DEPTH))
        throw asvJSONError("TOML: nesting too deep");
      if (!asvJSONValue::checkObjectSize(cur->obj->size() + 1))
        throw asvJSONError("TOML: object too large");
      auto newObj = asvJSONValue::makeObject();
      if (!newObj) throw asvJSONError("TOML: out of memory");
      auto* raw = newObj.get();
      cur->obj->emplace(seg, std::move(newObj));
      cur = raw;
      levels += 1;
    } else {
      cur = it->second.get();
      // A header or dotted key may legally pass through an array of tables;
      // it binds to the most recently defined element (TOML: any reference to
      // an array of tables points to its last element).
      if (cur->type == asvJSONValue::ARRAY) {
        levels += 1;
        if (cur->arr && !cur->arr->empty() && cur->arr->back()->type == asvJSONValue::OBJECT) {
          cur = cur->arr->back().get();
          levels += 1;
        }
      } else {
        levels += 1;
      }
      if (levels > static_cast<int>(asvJSONValue::MAX_NESTING_DEPTH))
        throw asvJSONError("TOML: nesting too deep");
    }
  }
  return cur;
}

// Helper: set a value on an object by key (insert or assign)
inline void tomlObjSet(asvJSONValue* obj, const std::string& key, std::unique_ptr<asvJSONValue> val) {
  if (!obj || obj->type != asvJSONValue::OBJECT || !obj->obj)
    throw asvJSONError("duplicate key: " + key);
  auto it = obj->obj->find(key);
  if (it != obj->obj->end()) throw asvJSONError("duplicate key: " + key);
  if (!asvJSONValue::checkObjectSize(obj->obj->size() + 1))
    throw asvJSONError("TOML: object too large");
  obj->obj->emplace(key, std::move(val));
}

// Key identifying where a table header / dotted key actually lands in the tree.
// Identical to the plain dotted path unless the path crosses an array of
// tables: that segment is annotated with the index of its current last element,
// so `[items.s]` after a second `[[items]]` is a DIFFERENT table than the first
// one. TOML resolves every reference to an array of tables to the most recently
// defined element, so re-opening `[items.s]` under a new element is legal and
// only an unresolved repeat is a redefinition. Segments the tree does not have
// (yet) keep their plain name, so a dotted key registers exactly the paths a
// later header would compute.
inline std::string tomlCanonicalPath(const asvJSONValue* root,
                                    const std::vector<std::string>& path) {
  std::string key;
  const asvJSONValue* cur = root;
  for (const std::string& seg : path) {
    if (!key.empty()) key += '.';
    key += seg;
    if (!cur || cur->type != asvJSONValue::OBJECT || !cur->obj) { cur = nullptr; continue; }
    auto it = cur->obj->find(seg);
    if (it == cur->obj->end()) { cur = nullptr; continue; }
    cur = it->second.get();
    if (cur->type == asvJSONValue::ARRAY && cur->arr && !cur->arr->empty()) {
      char idx[24];
      snprintf(idx, sizeof(idx), "[%zu]", cur->arr->size() - 1);
      key += idx;
      cur = cur->arr->back().get();
    }
  }
  return key;
}

inline bool asvJSON::fromTOML(std::string_view input) {
  root = nullptr;
  dirty_ = false;
  formatType = FormatType::Unknown;
  lastError.clear();
  // Input size limit, symmetric with INI/CSV/ADE/Dotenv (32 MB -- well above
  // MAX_STRING_LEN so the string-too-long guards fire first).
  constexpr size_t MAX_TOML_INPUT = 32u * 1024u * 1024u;
  if (input.size() > MAX_TOML_INPUT) { lastError = "TOML input exceeds 32 MB limit"; return false; }
  try {
    if (input.empty()) {
      root = asvJSONValue::makeObject();
      if (!root) throw asvJSONError("TOML: out of memory");
      formatType = FormatType::TOML;   // success must name its format (probe sw96:
      return true;                     // the file API reports getFormatType() after
    }                                  // a successful read - the early returns kept
                                       // it Unknown while the main path set TOML)
    // UTF-8 BOM, like every other from* decoder: without this the BOM became
    // the first key's leading bytes ("\xEF\xBB\xBFkey").
    if (input.size() >= 3 && (unsigned char)input[0] == 0xEF && (unsigned char)input[1] == 0xBB && (unsigned char)input[2] == 0xBF)
      input.remove_prefix(3);
    if (input.empty()) {
      root = asvJSONValue::makeObject();
      if (!root) throw asvJSONError("TOML: out of memory");
      formatType = FormatType::TOML;
      return true;
    }

    root = asvJSONValue::makeObject();
    if (!root) throw asvJSONError("TOML: out of memory");
    std::vector<std::string> tablePath;
    bool isArrayTable = false;
    std::unordered_set<std::string> tableDefs; // header-defined tables (redefinition guard)

    auto lines = splitLines(input);
    // Dotted keys implicitly define every super-table they create; the [table]
    // header form may not later redefine those (unlike plain header paths,
    // whose implicit super-tables stay reopenable).
    auto markDottedSupers = [&](const std::vector<std::string>& pathParts) {
      for (size_t i = 0; i + 1 < pathParts.size(); i++) {
        std::vector<std::string> prefix(pathParts.begin(), pathParts.begin() + i + 1);
        tableDefs.insert(tomlCanonicalPath(root.get(), prefix));
      }
    };
    bool stripInBasic = false, stripInLiteral = false; // persistent state for stripComment
    // Paths that were opened by an array-of-tables header (`[[a.b]]`). The
    // array lives at the parent key 'b'; the FULL dotted path is tracked so
    // two different parents with the same leaf name (`[[a.x]]`, `[[b.x]]`)
    // cannot collide and silently defeat the static-array guard below.
    std::unordered_set<std::string> arrayTablePaths;
    // Paths created by inline tables are immutable -- headers and key=value
    // that would extend them are rejected at parse time.
    std::unordered_set<std::string> inlineTablePaths;
    for (size_t lineNum = 0; lineNum < lines.size(); lineNum++) {
      std::string_view line = trimSV(lines[lineNum]);
      if (line.empty()) continue;

      line = stripComment(line, stripInBasic, stripInLiteral);
      line = trimSV(line);
      if (line.empty()) continue;

      // Table header [table] or [[array]]
      if (line[0] == '[') {
        bool isArr = false;
        size_t start = 1;
        if (line.size() > 2 && line[1] == '[') {
          isArr = true;
          start = 2;
        }
        // Find the ']' that actually closes the header: scan quote-aware so a
        // ']' inside a quoted key is not mistaken for the closer (rfind would
        // also swallow trailing content like `[a.b] z [c]`).
        bool inBasic = false, inLiteral = false, escape = false;
        size_t end = std::string_view::npos;
        for (size_t i = start; i < line.size(); i++) {
          char c = line[i];
          if (escape) { escape = false; continue; }
          if (c == '\\' && inBasic) { escape = true; continue; }
          if (c == '"' && !inLiteral) { inBasic = !inBasic; continue; }
          if (c == '\'' && !inBasic) { inLiteral = !inLiteral; continue; }
          if (!inBasic && !inLiteral && c == ']') { end = i; break; }
        }
        if (end == std::string_view::npos) throw asvJSONError("unclosed table header");
        if (isArr) {
          if (end + 1 >= line.size() || line[end + 1] != ']')
            throw asvJSONError("malformed array table");
        }
        std::string_view headerPath = trimSV(line.substr(start, end - start));
        if (trimSV(headerPath).empty())
          throw asvJSONError("empty table header");
        tablePath = parseTomlKeyPath(headerPath);
        isArrayTable = isArr;

        // Reject headers that extend an inline-table path (inline tables are
        // immutable). inlineTablePaths is keyed by CANONICAL path (the
        // [N]-marked form tomlCanonicalPath builds), so the comparison must use
        // canonical paths too: a plain "items.foo" collides with the foo of a
        // DIFFERENT [[items]] element and would wrongly reject that element's
        // legal [items.foo] header. Same reasoning as defKey below.
        if (!tablePath.empty()) {
          for (size_t i = 1; i <= tablePath.size(); i++) {
            std::vector<std::string> sub(tablePath.begin(), tablePath.begin() + i);
            std::string canon = tomlCanonicalPath(root.get(), sub);
            if (inlineTablePaths.count(canon))
              throw asvJSONError("cannot extend inline table '" + canon + "'");
          }
        }

        // Nothing but whitespace may follow the closing bracket(s)
        size_t afterClose = end + (isArr ? 2 : 1);
        if (!trimSV(line.substr(afterClose)).empty())
          throw asvJSONError("trailing content after table header");

        // Materialize tables eagerly and reject redefinition. A table may be
        // reopened only if it was implicitly created as an intermediate segment
        // of a deeper header (e.g. `[A.x]` then `[A]`), never if it already
        // holds a value/array or was defined by an earlier header/array header.
        if (!tablePath.empty()) {
          std::string fullPath;
          for (size_t i = 0; i < tablePath.size(); i++) {
            if (i > 0) fullPath += '.';
            fullPath += tablePath[i];
          }
          std::string last = tablePath.back();
          std::vector<std::string> parentPath(tablePath.begin(), tablePath.end() - 1);
          asvJSONValue* parent = tomlNavigate(root.get(), parentPath, true);
          if (!parent || parent->type != asvJSONValue::OBJECT || !parent->obj)
            throw asvJSONError("cannot define table on non-object");
          auto it = parent->obj->find(last);
          // Definition key of the table being (re)opened: the canonical path
          // through the resolved tree, so a subtable header under a new array
          // element does not collide with the same header under the previous one.
          std::string defKey = tomlCanonicalPath(root.get(), parentPath);
          if (!defKey.empty()) defKey += '.';
          defKey += last;
          if (isArrayTable) {
            if (it != parent->obj->end() && it->second->type != asvJSONValue::ARRAY)
              throw asvJSONError("cannot redefine key '" + last + "' as array table");
            // Appending to a statically-defined array (created by `arr = [...]`)
            // is a parse error (even if empty), but re-appending through a
            // `[[...]]` header or a sub-array-of-tables header on the last
            // element is allowed.
            if (it != parent->obj->end() && it->second->type == asvJSONValue::ARRAY &&
                !arrayTablePaths.count(fullPath))
              throw asvJSONError("cannot append to statically defined array '" + fullPath + "'");
            asvJSONValue* arrVal;
            if (it == parent->obj->end()) {
              if (!asvJSONValue::checkObjectSize(parent->obj->size() + 1))
                throw asvJSONError("TOML: object too large");
              auto newArr = asvJSONValue::makeArray();
              if (!newArr) throw asvJSONError("TOML: out of memory");
              arrVal = newArr.get();
              parent->obj->emplace(last, std::move(newArr));
            } else {
              arrVal = it->second.get();
            }
            // Each [[header]] appends one element two container levels under
            // the parent (array + element). An uncapped chain of 32 MB of
            // `[[t]]` lines built 1.1M array elements (> MAX_ARRAY_SIZE), and
            // a nested `[[a]]/[[a.b]]/...` chain reached depth 61.
            if (tomlPathDepth(root.get(), parentPath) + 2 >
                static_cast<int>(asvJSONValue::MAX_NESTING_DEPTH))
              throw asvJSONError("TOML: nesting too deep");
            if (!asvJSONValue::checkArraySize(arrVal->arr->size() + 1))
              throw asvJSONError("TOML: array too large");
            auto newElem = asvJSONValue::makeObject();
            if (!newElem) throw asvJSONError("TOML: out of memory");
            arrVal->arr->push_back(std::move(newElem));
            // Each element is its own table, so the key carries the new index
            tableDefs.insert(tomlCanonicalPath(root.get(), tablePath));
            arrayTablePaths.insert(fullPath);
          } else {
            if (tableDefs.count(defKey))
              throw asvJSONError("table '" + fullPath + "' already defined");
            if (it != parent->obj->end() && it->second->type != asvJSONValue::OBJECT)
              throw asvJSONError("cannot redefine key '" + last + "' as table");
            if (it == parent->obj->end()) {
              if (tomlPathDepth(root.get(), parentPath) + 1 >
                  static_cast<int>(asvJSONValue::MAX_NESTING_DEPTH))
                throw asvJSONError("TOML: nesting too deep");
              if (!asvJSONValue::checkObjectSize(parent->obj->size() + 1))
                throw asvJSONError("TOML: object too large");
              auto newObj = asvJSONValue::makeObject();
              if (!newObj) throw asvJSONError("TOML: out of memory");
              parent->obj->emplace(last, std::move(newObj));
            }
            tableDefs.insert(defKey);
          }
        }
        continue;
      }

      // Key = value
      bool inBasic = false, inLiteral = false, escape = false;
      size_t eqPos = std::string_view::npos;
      for (size_t i = 0; i < line.size(); i++) {
        char c = line[i];
        if (escape) { escape = false; continue; }
        if (c == '\\' && inBasic) { escape = true; continue; }
        if (c == '"' && !inLiteral) { inBasic = !inBasic; continue; }
        if (c == '\'' && !inBasic) { inLiteral = !inLiteral; continue; }
        if (!inBasic && !inLiteral && c == '=') { eqPos = i; break; }
      }
      if (eqPos == std::string_view::npos)
        throw asvJSONError("expected '=' in key-value pair");

      std::string_view keyPart = line.substr(0, eqPos);
      std::string_view valPart = line.substr(eqPos + 1);

      auto keys = parseTomlKeyPath(keyPart);

      // Parse value - handle multi-line strings
      std::string valueStr;
      std::string vtmp = std::string(trimSV(valPart));

      if ((vtmp.size() >= 3 && (vtmp.substr(0, 3) == "\"\"\"")) ||
          (vtmp.size() >= 3 && (vtmp.substr(0, 3) == "'''"))) {
        bool isBasic = vtmp.substr(0, 3) == "\"\"\"";
        std::string delim = isBasic ? "\"\"\"" : "'''";
        // A close that lands right at the opening position is the empty-string
        // form (`""""""`); a close preceded by an escape is content, so the scan
        // has to skip escapes to find the real terminator.
        size_t closePos = tomlFindUnescapedDelim(vtmp, 3, delim, isBasic);
        bool hasTrailingContent = false;
        if (closePos != std::string_view::npos && closePos > 2) {
          // Check that everything after the closing delimiter is whitespace/comment
          // (vtmp.substr() would return a temporary std::string, leaving `after`
          // dangling -- the view has to be taken over the member string)
          std::string_view after(vtmp.data() + closePos + 3, vtmp.size() - closePos - 3);
          after = trimSV(after);
          if (!after.empty() && after[0] != '#')
            hasTrailingContent = true;
        }
        if (closePos != std::string_view::npos && closePos > 2 && !hasTrailingContent) {
          // The string closes on this line: hand the whole value to
          // parseTomlValue, which enforces the closing delimiter and any
          // trailing content (previously trailing text was silently dropped).
          valueStr = vtmp;
          // Reset persistent stripComment state -- the multiline string
          // was fully consumed on this line.
          stripInBasic = false;
          stripInLiteral = false;
        } else if (hasTrailingContent) {
          // Appears closed but has trailing content: pass to parseTomlValue
          // which will reject it with a proper error instead of gathering
          // continuation lines and eventually throwing "unclosed multi-line string".
          valueStr = vtmp;
          stripInBasic = false;
          stripInLiteral = false;
        } else {
          std::string accum = vtmp;
          bool found = false;
          for (size_t ml = lineNum + 1; ml < lines.size(); ml++) {
            std::string mlLine = std::string(lines[ml]);
            if (tomlFindUnescapedDelim(mlLine, 0, delim, isBasic) != std::string::npos) {
              // Keep the full line: parseTomlValue enforces the closing
              // delimiter boundary and rejects any trailing content
              // (previously everything after the first `"""` was dropped).
              accum += '\n' + mlLine;
              lineNum = ml;
              found = true;
              // Reset persistent stripComment state -- multiline string closed
              stripInBasic = false;
              stripInLiteral = false;
              break;
            }
            accum += '\n' + mlLine;
            lineNum = ml;
          }
          if (!found) throw asvJSONError("unclosed multi-line string");
          valueStr = accum;
          // Reset persistent stripComment state -- multiline string closed (or will throw)
          stripInBasic = false;
          stripInLiteral = false;
        }
      } else if (vtmp.size() >= 2 && vtmp[0] == '"' &&
                 !(vtmp.size() >= 3 && vtmp.substr(0, 3) == "\"\"\"")) {
        // Single-line basic string: TOML 0.5 let a string span lines via a
        // trailing `\` (the backslash, line break and the next line's
        // indentation are folded away). Gather the continuation lines only when
        // the opening line ends in an ACTIVE backslash (odd trailing run) -- a
        // plain unterminated `a = "abc` has no continuation and still fails
        // immediately instead of eating later lines. parseTomlValue performs
        // the actual fold in its basic-string branch.
        bool cont = false;
        if (!tomlBasicStrClosed(std::string_view(vtmp), &cont) && cont) {
          std::string accum = vtmp;
          for (size_t ml = lineNum + 1; ml < lines.size(); ml++) {
            accum += '\n' + std::string(lines[ml]);
            lineNum = ml;
            if (tomlBasicStrClosed(std::string_view(accum), nullptr)) break;
          }
          // Reset persistent stripComment state -- string closed (or will throw)
          stripInBasic = false;
          stripInLiteral = false;
          valueStr = accum;
        } else {
          valueStr = vtmp;
        }
      } else if (!vtmp.empty() && vtmp[0] == '[' &&
                 !tomlArrayBalanced(std::string_view(vtmp))) {
        // Multiline array: gather continuation lines until the brackets balance
        std::string accum = vtmp;
        bool found = false;
        for (size_t ml = lineNum + 1; ml < lines.size(); ml++) {
          accum += '\n' + std::string(lines[ml]);
          lineNum = ml;
          if (tomlArrayBalanced(std::string_view(accum))) {
            found = true;
            break;
          }
        }
        if (!found) throw asvJSONError("unclosed array");
        stripInBasic = false;
        stripInLiteral = false;
        valueStr = accum;
      } else if (!vtmp.empty() && vtmp[0] == '{' &&
                 !tomlTableBalanced(std::string_view(vtmp))) {
        // Multiline inline table: gather continuation lines until the braces balance
        std::string accum = vtmp;
        bool found = false;
        for (size_t ml = lineNum + 1; ml < lines.size(); ml++) {
          accum += '\n' + std::string(lines[ml]);
          lineNum = ml;
          if (tomlTableBalanced(std::string_view(accum))) {
            found = true;
            break;
          }
        }
        if (!found) throw asvJSONError("unclosed inline table");
        stripInBasic = false;
        stripInLiteral = false;
        valueStr = accum;
      } else {
        valueStr = vtmp;
      }

      // A key must have an explicit value (`key =` is invalid per the spec)
      if (trimSV(std::string_view(valueStr)).empty())
        throw asvJSONError("missing value for key");

      // Canonical prefix: an array-of-tables segment carries its current [N]
      // index, so an inline table registered under one [[items]] element is not
      // confused with the same-named key under another element (the plain path
      // collides across elements).
      std::string prefix = tomlCanonicalPath(root.get(), tablePath);
      for (size_t ki = 0; ki < keys.size(); ki++) {
        if (!prefix.empty()) prefix += '.';
        prefix += keys[ki];
      }
      // Snapshot the set of inline-table paths that exist *before* this line's
      // value is parsed. parseTomlValue() registers every inline table it
      // builds (including the current key via `prefix`), so the regular
      // key=value branch below must only reject extensions of inline tables
      // that already existed -- never the very line that just defined one
      // (otherwise `point = {x = 1, y = 2}` self-rejects with
      // "cannot extend inline table 'point'").
      std::unordered_set<std::string> preInlinePaths = inlineTablePaths;

      std::string jsonVal = parseTomlValue(std::string_view(valueStr), 0, true, &inlineTablePaths, prefix);

      if (isArrayTable) {
        // Inside [[array]]: set on current (last) array element
        if (tablePath.empty()) continue;
        // A line with no key at all (`= 1`) yields an empty `keys`; the
        // `keys.size() == 1` / else split below only covers 1 and >= 2, so
        // `keys.back()` was called on an empty vector (fuzz finding: ASan
        // access-violation copying a garbage std::string). The regular branch
        // already drops such a line via its `fullPath.empty()` check.
        if (keys.empty()) continue;
        std::string arrKey = tablePath.back();
        std::vector<std::string> parentPath(tablePath.begin(), tablePath.end() - 1);
        asvJSONValue* parent = tomlNavigate(root.get(), parentPath, false);
        if (!parent || parent->type != asvJSONValue::OBJECT || !parent->obj) continue;
        auto it = parent->obj->find(arrKey);
        if (it == parent->obj->end() || it->second->arr->empty()) continue;
        asvJSONValue* elem = it->second->arr->back().get();
        // Reject extending an inline table that already existed in THIS
        // element (inline tables are immutable), the same rule the regular
        // branch applies. Without it `[[items]]\nfoo = {x=1}\nfoo.y = 2`
        // silently added to foo. Canonical paths so a same-named inline table
        // under a different [[items]] element is not confused with this one.
        {
          std::vector<std::string> fullPath = tablePath;
          fullPath.insert(fullPath.end(), keys.begin(), keys.end());
          for (size_t i = 1; i <= fullPath.size(); i++) {
            std::vector<std::string> sub(fullPath.begin(), fullPath.begin() + i);
            std::string canon = tomlCanonicalPath(root.get(), sub);
            if (preInlinePaths.count(canon))
              throw asvJSONError("cannot extend inline table '" + canon + "'");
          }
        }
        // Set key=value on the element (handle dotted keys)
        if (keys.size() == 1) {
          auto val = tomlParseJsonValue(jsonVal);
          if (val) {
            // The attached value's own container chain counts toward the
            // depth budget too (applyPatch's value-chain cap, 2e598a1): an
            // individually-legal value placed at a legal parent can still
            // wrap the document past what the parsers accept and the
            // serializers reproduce.
            if (tomlPathDepth(root.get(), tablePath) +
                    valueContainerDepth(val.get(), static_cast<int>(asvJSONValue::MAX_NESTING_DEPTH)) >
                static_cast<int>(asvJSONValue::MAX_NESTING_DEPTH))
              throw asvJSONError("TOML: nesting too deep");
            tomlObjSet(elem, keys[0], std::move(val));
          }
        } else {
          std::string lastKey = keys.back();
          std::vector<std::string> nestedPath(keys.begin(), keys.end() - 1);
          asvJSONValue* target = tomlNavigate(elem, nestedPath, true, tomlPathDepth(root.get(), tablePath));
          if (target) {
            auto val = tomlParseJsonValue(jsonVal);
            if (val) {
              std::vector<std::string> p = tablePath;
              p.insert(p.end(), keys.begin(), keys.end());
              if (tomlPathDepth(root.get(), p) +
                      valueContainerDepth(val.get(), static_cast<int>(asvJSONValue::MAX_NESTING_DEPTH)) >
                  static_cast<int>(asvJSONValue::MAX_NESTING_DEPTH))
                throw asvJSONError("TOML: nesting too deep");
              markDottedSupers(p);
              tomlObjSet(target, lastKey, std::move(val));
            }
          }
        }
       } else {
        // Regular: full path = table path + key path
        std::vector<std::string> fullPath = tablePath;
        fullPath.insert(fullPath.end(), keys.begin(), keys.end());

        if (fullPath.empty()) continue;
        // Reject key=value that extends an inline-table path. Only paths that
        // already existed *before this line* count: parseTomlValue() registers
        // the current key itself (via `prefix`) when it builds an inline table,
        // so checking the live set here would self-reject the very line that
        // defines the inline table (`point = {x = 1, y = 2}` would fail with
        // "cannot extend inline table 'point'").
        for (size_t i = 1; i <= fullPath.size(); i++) {
          std::vector<std::string> sub(fullPath.begin(), fullPath.begin() + i);
          std::string canon = tomlCanonicalPath(root.get(), sub);
          if (preInlinePaths.count(canon))
            throw asvJSONError("cannot extend inline table '" + canon + "'");
        }
        std::string lastKey = fullPath.back();
        fullPath.pop_back();
        asvJSONValue* parent = tomlNavigate(root.get(), fullPath, true);
        if (parent) {
          auto val = tomlParseJsonValue(jsonVal);
          if (val) {
            if (tomlPathDepth(root.get(), fullPath) +
                    valueContainerDepth(val.get(), static_cast<int>(asvJSONValue::MAX_NESTING_DEPTH)) >
                static_cast<int>(asvJSONValue::MAX_NESTING_DEPTH))
              throw asvJSONError("TOML: nesting too deep");
            if (keys.size() > 1) {
              std::vector<std::string> p = fullPath;
              p.push_back(lastKey);
              markDottedSupers(p);
            }
            tomlObjSet(parent, lastKey, std::move(val));
          }
        }
      }
    }

    formatType = FormatType::TOML;
    return true;

  } catch (const asvJSONError& e) {
    lastError = e.what();
    root = nullptr; dirty_ = false;
    return false;
  } catch (const std::exception& e) {
    // bad_alloc / length_error etc. must not escape: the public contract is
    // bool + lastError, like the other from* parsers (see fromMessagePack).
    lastError = e.what();
    root = nullptr; dirty_ = false;
    return false;
  }
}

} // namespace asvJSONInternal
