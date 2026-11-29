#pragma once
// TOON (Token-Oriented Object Notation) serialization/parsing for asvJSON++
//
// Compact JSON-like format using 2-space indentation instead of braces:
//   key: value            -- object member (value may be a bare token or JSON)
//   key:                  -- nested OBJECT (Sec. 5.2: a key-value line with nothing
//                            after its colon opens an object, never an array; an
//                            empty ARRAY is the inline spelling key: [])
//   key[N]: v1,v2         -- inline primitive array with length header (Sec. 9.1)
//   key[N]: + "- " items  -- list-form array with length header (Sec. 9.4). At the
//                            item depth ONLY list-item lines live; an object item
//                            carries its first field on the hyphen line (Sec. 10,
//                            "- key: value") and the bare "-" is an empty object.
//                            A leading '-' at object scope is an ordinary key.
//   key[N]{"f1","f2"}:    -- tabular array; subsequent indented lines are rows (DECODE-ONLY:
//                           the encoder never emits this shape; uniform-object arrays render as
//                           list-form instead, so tabular is a one-way parse path)
// Line model (Sec. 5.1, Sec. 12): a lexical pre-pass drops whole-line '#' comment
// lines (a comment never opens, closes or shifts a scope, and its text is never
// interpreted) and trims trailing U+0020 from every line, so "- " arrives as the
// bare empty-object marker. A tab is not indentation. Sec. 7.2/7.3: a key, value
// or root scalar starting with '#' is quoted by the encoder and stays a string on
// re-read, so conforming output has no line whose first non-space character is '#'.
// Strict mode (Sec. 14.1-Sec. 14.3): count and width mismatches, duplicate
// sibling keys, duplicate field names in one field list, header grammar defects
// and indentation violations are named errors ("TOON: ...") and leave no root.
// Strings are quoted only when required; full round-trip via toTOON()/fromTOON().
// Nesting past the core MAX_NESTING_DEPTH (48) is a hard error from toTOON()
// ("TOON: maximum nesting depth exceeded"), never a silent truncation.
//
// Known gaps vs the specification (deliberate narrowings, not oversights):
// - Sec. 9.3 and Sec. 9.5 make tabular / keyed-tabular emission a MUST for
//   uniform object arrays and uniform objects of uniform objects; this encoder
//   always keeps list form, so both tabular forms are parse-only. The keyed
//   header spelling `key[N:]{...}` and nested field groups `f{...}` inside a
//   field list are consequently rejected by the decoder as header syntax errors.
// - Delimiter overrides in the bracket segment (`[N|]`, `[N<HTAB>]`) are not
//   parsed: the comma is the only active delimiter (Sec. 11).
// - There is no repeat or previous-value shorthand in this format: `x*3` and
//   `^` inside a row are ordinary string cells (unlike GOON, which has both).

#include "../core.hpp"

namespace asvJSONInternal {

inline std::string toonJsonEscape(std::string_view s) {
  std::string r;
  r.reserve(s.size() + 4);
  appendJsonEscaped(r, s);
  return r;
}

// Deliberately a first-character test for '"', '{' and '[' (plus a full grammar
// check for numbers and the bare literals): the encoder uses this to decide
// whether a STRING must be quoted, and "{a: 1}" / "[1,2" have to be quoted as
// strings. The decoder cannot rely on it -- it re-checks those three shapes with
// the JSON parser in toonJsonQuoteBare before passing them through.
// Loose "is this token shaped like a JSON number" test: no leading-zero rule.
// This is the ENCODER's test. It has to be looser than the real grammar, because
// a STRING whose text merely looks numeric still has to be quoted -- "007",
// "00.5" and "-01" are not JSON numbers, but emitting them bare would hand the
// JSON parser a leading zero to choke on, so they must be quoted like any other
// number-shaped string. Using the strict grammar here (as this function used to)
// quoted nothing for "007" and the round-trip broke.
//
// Kept separate from toonIsJsonValue on purpose: the two want opposite answers
// for a leading-zero token, so they cannot be one function.
inline bool toonLooksNumeric(std::string_view s) {
  if (s.empty()) return false;
  size_t i = (s.front() == '-') ? 1 : 0;
  if (i >= s.size()) return s.front() == '-';   // bare '-' is number-shaped too
  bool hasDigit = false;
  while (i < s.size() && s[i] >= '0' && s[i] <= '9') { i++; hasDigit = true; }
  if (i < s.size() && s[i] == '.') {
    i++;
    while (i < s.size() && s[i] >= '0' && s[i] <= '9') { i++; hasDigit = true; }
  }
  if (hasDigit && i < s.size() && (s[i] == 'e' || s[i] == 'E')) {
    i++;
    if (i < s.size() && (s[i] == '+' || s[i] == '-')) i++;
    while (i < s.size() && s[i] >= '0' && s[i] <= '9') i++;
  }
  if (!hasDigit) return false;
  // Anything left over (a second '.', letters) means it is not a number at all.
  return i == s.size();
}

inline bool toonIsJsonValue(std::string_view s) {
  if (s.empty()) return false;
  if (s.front() == '"' || s.front() == '{' || s.front() == '[') return true;
  if (s == "true" || s == "false" || s == "null") return true;
  if (s.front() == '-' || (s.front() >= '0' && s.front() <= '9')) {
    // Validate the full JSON number grammar so we never emit/keep text (e.g.
    // bare "-", "1.", "1e", "-.5") that the JSON parser would reject.
    size_t i = (s.front() == '-') ? 1 : 0;
    if (i >= s.size()) return false;               // bare '-'
    if (s[i] < '0' || s[i] > '9') return false;    // must start with a digit
    // JSON's int production is "zero / (digit1-9 *DIGIT)": exactly one '0', or a
    // non-zero lead. The digit run used to be consumed greedily, so "01", "00",
    // "-01" and "00.5" all passed here. On the encode side that was harmless --
    // toonValNeedsQuotes then quotes the STRING "01" and INT/DOUBLE never carry
    // a leading zero -- but the decoder shares this function, and a hand-written
    // "k: 01" would be copied through unquoted, leaving the intermediate JSON with
    // a leading zero that the JSON parser then rejects. Rejecting here keeps the
    // two sides on one grammar.
    if (s[i] == '0' && i + 1 < s.size() && s[i + 1] >= '0' && s[i + 1] <= '9') return false;
    bool hasIntDigit = false;
    while (i < s.size() && s[i] >= '0' && s[i] <= '9') { i++; hasIntDigit = true; }
    if (i < s.size() && s[i] == '.') {
      if (!hasIntDigit) return false;              // '.x', '-.x' are not valid JSON
      i++;
      if (i >= s.size() || s[i] < '0' || s[i] > '9') return false;  // a '.' must be followed by a digit
      while (i < s.size() && s[i] >= '0' && s[i] <= '9') i++;
    }
    if (i < s.size() && (s[i] == 'e' || s[i] == 'E')) {
      i++;
      if (i < s.size() && (s[i] == '+' || s[i] == '-')) i++;
      if (i >= s.size() || s[i] < '0' || s[i] > '9') return false;  // exponent digits required
      while (i < s.size() && s[i] >= '0' && s[i] <= '9') i++;
    }
    return i == s.size();
  }
  return false;
}

inline bool toonValNeedsQuotes(std::string_view s, bool forKey) {
  if (s.empty()) return true;
  if (toonLooksNumeric(s)) return true;           // number-shaped, incl. leading-zero text like "007"
  if (toonIsJsonValue(s)) return true;             // true / false / null / "{...}" / "[...]"
  if (s.front() == '-') return true;               // leading '-' could be misread as a list item / root array
  // Spec Sec. 7.2: a value starting with '#' must be quoted -- at line start a
  // bare '#...' is a comment (Sec. 5.1), so the decoder would drop the line.
  if (s.front() == '#') return true;
  for (char c : s) if (c == ',' || c == '\n' || c == '\r' || c == ':') return true;
  // Control characters (tab included) and DEL must be quoted; a bare tab was
  // written raw and then read as indentation/whitespace on decode.
  for (unsigned char c : s) if (c < 0x20 || c == 0x7F) return true;
  if (s.front() == ' ' || s.back() == ' ') return true;
  if (forKey && s.find('[') != std::string::npos) return true;  // keys like a[3] collide with key[N]: headers
  if (s.find('"') != std::string::npos) return true;  // embedded quotes must not break quote-aware key parsing
  return false;
}

inline std::string toonQuoteVal(std::string_view s, bool forKey = true) {
  if (toonValNeedsQuotes(s, forKey)) return '"' + toonJsonEscape(s) + '"';
  return std::string(s);
}

inline std::string toonLeafVal(const asvJSONValue* v) {
  if (!v) return "null";
  switch (v->type) {
    case asvJSONValue::NULL_VAL: return "null";
    case asvJSONValue::STRING: return toonQuoteVal(v->str_data, false);  // values may hold '[' bare; only keys need the key[N]: collision guard
    case asvJSONValue::INT: return std::to_string(v->num);
    case asvJSONValue::BOOL_VAL: return v->flag ? "true" : "false";
    case asvJSONValue::DOUBLE: {
      double d = v->dbl;
      // NaN/Inf are not JSON numbers, so they render as the bare literal `null`
      // (unquoted). This matches the core JSON serializer. The consequence on a
      // round-trip: the DOUBLE comes back as a NULL_VAL, not as a NaN/Inf DOUBLE.
      // Unavoidable -- JSON has no encoding for either -- and it is the same
      // asymmetry every other text format here has.
      if (std::isnan(d) || std::isinf(d)) return "null";
      std::string r; fmtDoubleVal(d, r);
      // A DOUBLE must round-trip as a float literal even when its value is
      // integral (fmtDoubleVal can emit "100" for 100.0); without this the JSON
      // parser would re-read it as INT and lose the type.
      if (r.find('.') == std::string::npos && r.find('e') == std::string::npos && r.find('E') == std::string::npos)
        r += ".0";
      return r;
    }
    case asvJSONValue::OBJECT:
    case asvJSONValue::ARRAY: {
      // Unreachable: every caller routes a container through the length-bearing
      // ("key[N]:") or list-form branch and excludes it from allPrim, so
      // toonLeafVal is only ever handed primitives. The old inline "{"..."}" /
      // "["..."]" emitters here were dead code that would have produced invalid
      // TOON (unquoted keys) if a future caller reached them -- fail loudly.
      throw asvJSONError("TOON: internal error, container reached the leaf emitter");
    }
    case asvJSONValue::BINARY:
    case asvJSONValue::EXTENSION: {
      std::string r = "{\"$binary\":{\"base64\":\"";
      appendJsonEscaped(r, encodeBase64(v->bin_data.data(), v->bin_data.size()));
      r += "\",\"subType\":\"";
      if (v->type == asvJSONValue::EXTENSION) {
        char hex[3];
        snprintf(hex, sizeof(hex), "%02x", static_cast<uint8_t>(v->ext_type));
        r += hex;
      } else {
        r += "00";
      }
      r += "\"}}";
      return r;
    }
    case asvJSONValue::OBJECTID: {
      std::string r = "{\"$oid\":\"";
      fmtObjectIdHexVal(v->str_data, r);
      r += "\"}";
      return r;
    }
    case asvJSONValue::REGEX: {
      size_t sep = v->str_data.rfind('\0');
      std::string_view pattern = (sep != std::string_view::npos) ? std::string_view(v->str_data.data(), sep) : std::string_view(v->str_data);
      std::string_view opts = (sep != std::string_view::npos) ? std::string_view(v->str_data.data() + sep + 1, v->str_data.size() - sep - 1) : std::string_view();
      std::string r = "{\"$regex\":\"";
      appendJsonEscaped(r, pattern);
      r += "\"";
      if (!opts.empty()) {
        r += ",\"$options\":\"";
        appendJsonEscaped(r, opts);
        r += "\"";
      }
      r += "}";
      return r;
    }
    case asvJSONValue::TIMESTAMP: {
      std::string r = "{\"$timestamp\":{\"t\":";
      char buf[32];
      auto [ptr, ec] = std::to_chars(buf, buf + sizeof(buf), v->num);
      if (ec == std::errc()) r.append(buf, ptr - buf);
      r += "}}";
      return r;
    }
    case asvJSONValue::DATETIME: {
      // QUOTED, so a DATETIME is always a TOON string cell and never collides
      // with a bare literal. Note the fallback: fmtDateTimeVal writes the text
      // "null" for a time_t it cannot convert (out of range for the platform's
      // localtime/gmtime), which lands here as the 4-character STRING "null",
      // not as a null value -- a string cell cannot express null without
      // ambiguity, and a bare `null` would have read back as NULL_VAL, silently
      // changing the type. Matches the core JSON serializer; the DATETIME does
      // not survive such a round-trip as a DATETIME.
      std::string r = "\"";
      // toonJsonEscape is deliberately SKIPPED: fmtDateTimeVal emits only digits,
      // 'T', ':', '.', 'Z', '+'/'-' (or the literal "null"), all safe inside a
      // JSON string. If that output set ever grows, route it through the escape.
      fmtDateTimeVal(v->timestamp, v->datetime_ms, r, v->tz_offset_min);
      r += '"';
      return r;
    }
    case asvJSONValue::CUSTOM_TAG: {
      // The Extended JSON marker the core parser recognizes ($customTag), so
      // the tag name and its payload survive a TOON round-trip like the other
      // special types above. Without it the default branch emitted "null" and
      // silently dropped both.
      std::string r = "{\"$customTag\":{\"name\":\"";
      appendJsonEscaped(r, v->str_data);
      r += "\",\"value\":";
      if (v->custom_value) v->custom_value->serialize(r, true);
      else r += "null";
      r += "}}";
      return r;
    }
    default: return "null";
  }
}

inline void toonNestedArrayItem(const asvJSONValue* v, std::string& out, int indent, int depth);
inline void valToToon(const asvJSONValue* v, std::string& out, int indent, const std::string& key, int depth);

// Spec (toon-format/spec) Sec. 9.2/Sec. 9.4: a nested array rendered as a list item.
//   - empty inner array:  "- [0]:"
//   - primitive inner array: "- [M]: v1,v2,..."  (Sec. 9.2)
//   - non-uniform / array of objects: "- [M]:" header, then nested items at
//     depth +1 relative to the hyphen line (Sec. 9.4). Tabular form is not
//     available in list-item position, so nested objects/arrays use list form.
// The Extended-JSON set marker as one-line TOON inline JSON: a yaml_set object
// has no TOON field form (its members are all null, so writing them yields a
// plain {key: null} map and the flag - which operator== compares - is gone).
// The value position and the "- " list-item position both accept a complete
// `{...}` cell, and fromTOON() funnels cells through the core JSON parser,
// which recognizes the sole-key/all-string $set envelope (the JSON/YAML/RON/
// TRON/sexpr convention).
inline std::string toonSetFlowText(const asvJSONValue* v) {
  std::string flow = "{\"$set\":[";
  bool first = true;
  for (const auto& [k, child] : *(v->obj)) {
    if (!first) flow += ',';
    first = false;
    flow += '"';
    appendJsonEscaped(flow, k);
    flow += '"';
  }
  flow += "]}";
  return flow;
}

inline void toonNestedArrayItem(const asvJSONValue* v, std::string& out, int indent, int depth) {
  // Self-recursion happens only through the ARRAY branch below (never through a
  // valToToon round-trip), so the depth guard must live here -- and it throws
  // rather than silently truncating, matching valToToon.
  // depth+1, matching valToToon: the root container is level 1 here too, and
  // this function always receives an ARRAY, so the container-only condition is
  // already implied. See the long note in valToToon.
  if (!asvJSONValue::checkNestingDepth(depth + 1))
    throw asvJSONError("TOON: maximum nesting depth exceeded");
  if (!v || v->type != asvJSONValue::ARRAY || v->size() == 0) {
    out += std::string(static_cast<size_t>(indent) * 2, ' ') + "- [0]:\n";
    return;
  }
  bool allPrim = true;
  for (size_t i = 0; i < v->size(); i++) {
    auto* e = v->get(i);
    // BINARY/EXTENSION/OBJECTID/REGEX/TIMESTAMP/DATETIME/CUSTOM_TAG count as
    // non-primitives even though toonLeafVal renders them: their JSON-object
    // text carries depth-0 commas (e.g. {"$binary":{...,"subType":".."}}) and
    // the decoder's cell splitter is quote-aware, not brace-aware, so they
    // cannot live in an inline row next to a length header without being cut
    // into extra cells.
    if (e && (e->type == asvJSONValue::OBJECT || e->type == asvJSONValue::ARRAY ||
               e->type == asvJSONValue::BINARY || e->type == asvJSONValue::EXTENSION ||
               e->type == asvJSONValue::OBJECTID || e->type == asvJSONValue::REGEX ||
               e->type == asvJSONValue::TIMESTAMP || e->type == asvJSONValue::DATETIME ||
               e->type == asvJSONValue::CUSTOM_TAG)) { allPrim = false; break; }
  }
  std::string pad(static_cast<size_t>(indent) * 2, ' ');
  std::string head = pad + "- [" + std::to_string(v->size()) + "]:";
  if (allPrim) {
    out += head + " ";
    for (size_t i = 0; i < v->size(); i++) {
      if (i > 0) out += ",";
      out += toonLeafVal(v->get(i));
    }
    out += "\n";
    return;
  }
  out += head + "\n";
  std::string cpad(static_cast<size_t>(indent + 1) * 2, ' ');
  for (size_t i = 0; i < v->size(); i++) {
    auto* e = v->get(i);
    if (!e) continue;
    if (e->type == asvJSONValue::OBJECT) {
      // A yaml_set item has no field form (its members are all null, and the
      // hyphen-carry spelling would decode back as a plain map): write the
      // {"$set":[...]} envelope as an inline JSON cell, which fromTOON() hands
      // to the core parser and the flag comes back.
      if (e->yaml_set && e->obj) { out += cpad + "- " + toonSetFlowText(e) + "\n"; continue; }
      // Sec. 10: a non-empty object item carries its FIRST field on the hyphen
      // line ("- key: value"), remaining fields one level right of the hyphen.
      // Pick the first member with a renderable child (a raw-API null child
      // pointer has no spelling and is skipped, as it was before); an item
      // with no members keeps the bare "-" spelling.
      const std::string* fk = nullptr;
      const asvJSONValue* fv = nullptr;
      if (e->obj)
        for (const auto& [k, sub] : *(e->obj))
          if (sub) { fk = &k; fv = sub.get(); break; }
      std::string carried;
      const size_t fpad = static_cast<size_t>(indent + 2) * 2;
      if (fk) {
        valToToon(fv, carried, indent + 2, *fk, depth + 1);
        // Every valToToon branch writes a full padded line; anything else
        // cannot be carried safely, so fall back to the bare spelling.
        if (carried.size() <= fpad) { fk = nullptr; carried.clear(); }
      }
      if (fk) out += cpad + "- " + carried.substr(fpad);
      else out += cpad + "-\n";
      if (e->obj)
        for (const auto& [k, sub] : *(e->obj)) {
          if (fk && &k == fk) continue;
          valToToon(sub.get(), out, indent + 2, k, depth + 1);
        }
    } else if (e->type == asvJSONValue::ARRAY) {
      toonNestedArrayItem(e, out, indent + 1, depth + 1);
    } else {
      out += cpad + "- " + toonLeafVal(e) + "\n";
    }
  }
}

inline void valToToon(const asvJSONValue* v, std::string& out, int indent, const std::string& key, int depth = 0) {
  if (!v) return;
  // A tree parsed or built past MAX_NESTING_DEPTH must not silently vanish
  // from the output (the old behavior returned and left a truncated document):
  // throw, so toTOON() reports data loss instead of hiding it.
  //
  // The guard counts CONTAINERS, and the root container is level 1.
  //
  // Two corrections over the old `checkNestingDepth(depth)`. depth+1 because the
  // core JSON parser does ++parseDepth before checking in parseObject, so its
  // root object is level 1 and `depth` raw made TOON accept one level more than
  // the core -- toTOON() could emit a document fromTOON() would reject. And the
  // check is now restricted to containers, because valToToon also visits scalar
  // leaves: counting them would put the leaf of a 48-level object tree at level
  // 49 and reject a tree the core parses fine (the core never increments for a
  // scalar, so a scalar's "level" is just its parent's).
  if ((v->type == asvJSONValue::OBJECT || v->type == asvJSONValue::ARRAY) &&
      !asvJSONValue::checkNestingDepth(depth + 1))
    throw asvJSONError("TOON: maximum nesting depth exceeded");
  // An EMPTY key is only the document root when nothing wraps it; an object
  // member whose key is the empty string ("" ) must still be emitted as a
  // quoted key or the round-trip loses it.
  const bool isRoot = key.empty() && depth == 0;
  std::string pad(static_cast<size_t>(indent) * 2, ' ');
  if (v->type == asvJSONValue::OBJECT) {
    if (v->yaml_set && v->obj) {
      // Set marker BEFORE the empty-object spelling: an EMPTY set has no
      // members, and `{}` decodes back as a plain map, silently dropping the
      // yaml_set flag. The envelope cell keeps it (see toonSetFlowText).
      const std::string flow = toonSetFlowText(v);
      if (!isRoot) out += pad + toonQuoteVal(key) + ": " + flow + "\n";
      else out += pad + flow + "\n";
      return;
    }
    // Defense in depth: the factories always allocate obj, but a raw-constructed
    // OBJECT node (type set by hand) would UB-dereference it here. Treat a null
    // obj as empty - the empty-object spelling is always re-parseable.
    if (!v->obj || v->obj->empty()) {
      if (!isRoot) out += pad + toonQuoteVal(key) + ": {}\n";
      else out += pad + "{}\n";
      return;
    }
    if (!isRoot) out += pad + toonQuoteVal(key) + ":\n";
    int childIndent = indent + (isRoot ? 0 : 1);
    for (const auto& [k, child] : *(v->obj))
      valToToon(child.get(), out, childIndent, k, depth + 1);
  } else if (v->type == asvJSONValue::ARRAY) {
    if (v->size() == 0) {
      if (!isRoot) out += pad + toonQuoteVal(key) + ": []\n";
      else out += "[]\n";
      return;
    }
    // Spec Sec. 9.1: length-bearing header "key[N]:" for non-empty arrays. All
    // primitive members render inline on the header line ("key[N]: v1,v2");
    // otherwise the header opens a list whose items nest at indent + 1 (Sec. 9.4).
    // BINARY/EXTENSION/OBJECTID/REGEX/TIMESTAMP/DATETIME are non-primitives here
    // for the same reason as in toonNestedArrayItem: their toonLeafVal text
    // contains depth-0 commas that the decoder's quote-aware cell splitter would
    // cut into extra inline cells.
    bool allPrim = true;
    for (size_t i = 0; i < v->size(); i++) {
      auto* e = v->get(i);
      if (e && (e->type == asvJSONValue::OBJECT || e->type == asvJSONValue::ARRAY ||
                e->type == asvJSONValue::BINARY || e->type == asvJSONValue::EXTENSION ||
                e->type == asvJSONValue::OBJECTID || e->type == asvJSONValue::REGEX ||
                e->type == asvJSONValue::TIMESTAMP || e->type == asvJSONValue::DATETIME ||
                e->type == asvJSONValue::CUSTOM_TAG)) { allPrim = false; break; }
    }
    std::string head = pad + (isRoot ? "" : toonQuoteVal(key)) + "[" + std::to_string(v->size()) + "]:";
    if (allPrim) {
      out += head + " ";
      for (size_t i = 0; i < v->size(); i++) {
        if (i > 0) out += ",";
        out += toonLeafVal(v->get(i));
      }
      out += "\n";
      return;
    }
    out += head + "\n";
    std::string cpad(static_cast<size_t>(indent + 1) * 2, ' ');
    for (size_t i = 0; i < v->size(); i++) {
      auto* child = v->get(i);
      if (!child) continue;
      if (child->type == asvJSONValue::OBJECT) {
        // Same set-envelope rule as in toonNestedArrayItem: a flagged set is
        // one inline JSON cell, never a run of null-valued fields.
        if (child->yaml_set && child->obj) { out += cpad + "- " + toonSetFlowText(child) + "\n"; continue; }
        // Same Sec. 10 first-field-on-hyphen-line carry as in
        // toonNestedArrayItem above.
        const std::string* fk = nullptr;
        const asvJSONValue* fv = nullptr;
        if (child->obj)
          for (const auto& [k, sub] : *(child->obj))
            if (sub) { fk = &k; fv = sub.get(); break; }
        std::string carried;
        const size_t fpad = static_cast<size_t>(indent + 2) * 2;
        if (fk) {
          valToToon(fv, carried, indent + 2, *fk, depth + 1);
          if (carried.size() <= fpad) { fk = nullptr; carried.clear(); }
        }
        if (fk) out += cpad + "- " + carried.substr(fpad);
        else out += cpad + "-\n";
        if (child->obj)
          for (const auto& [k, sub] : *(child->obj)) {
            if (fk && &k == fk) continue;
            valToToon(sub.get(), out, indent + 2, k, depth + 1);
          }
      } else if (child->type == asvJSONValue::ARRAY) {
        toonNestedArrayItem(child, out, indent + 1, depth + 1);
      } else {
        out += cpad + "- " + toonLeafVal(child) + "\n";
      }
    }
  } else {
    if (!isRoot)
      out += pad + toonQuoteVal(key) + ": " + toonLeafVal(v) + "\n";
    else
      out += pad + toonLeafVal(v) + "\n";
  }
}

// Cheap, allocation-free check for a '"'-leading token: the escape-aware closing
// quote must be the last non-whitespace character. This is exactly the JSON
// string rule, so it replaces a full parse on the hot path -- every quoted inline
// value in a document lands here. Anything that fails is a TOON string.
inline bool toonJsonStringIsComplete(std::string_view s) {
  if (s.size() < 2 || s.front() != '"') return false;
  size_t i = 1;
  while (i < s.size()) {
    char c = s[i];
    if (c == '\\') { i += 2; continue; }        // skip the escaped char
    if (c == '"') {                            // closing quote: only blanks may follow
      for (size_t k = i + 1; k < s.size(); k++) {
        char w = s[k];
        if (w != ' ' && w != '\t' && w != '\r' && w != '\n') return false;
      }
      return true;
    }
    i++;
  }
  return false;                                 // unterminated
}

// Spec Sec. 7.1: unescaped-char = %x00-09 / %x0B-21 / ... -- a raw control
// byte (HTAB included) is NOT legal inside a quoted token, so one that reaches
// this decoder verbatim would make the INTERMEDIATE JSON invalid ("Control
// character in string") and the whole document fail. Escape it to \u00XX here,
// where the token is known to be a complete quoted string. A control byte
// directly after a backslash is an invalid ESCAPE per Sec. 7.1 and is left
// alone on purpose, so the core parser reports it instead of silently
// repairing malformed input.
inline std::string toonEscapeQuotedControls(std::string_view s) {
  static const char* hex = "0123456789abcdef";
  std::string r;
  r.reserve(s.size());
  bool esc = false;
  for (char ch : s) {
    unsigned char c = static_cast<unsigned char>(ch);
    if (esc) { r += ch; esc = false; continue; }
    if (c == '\\') { r += ch; esc = true; continue; }
    if (c < 0x20) {
      r += "\\u00";
      r += hex[(c >> 4) & 0xF];
      r += hex[c & 0xF];
      continue;
    }
    r += ch;
  }
  return r;
}

// Sanitizes a complete quoted token (toonJsonStringIsComplete already
// verified): the CONTENT between the quotes is escaped, everything from the
// closing quote on (blanks only) is kept verbatim -- a raw tab there is legal
// JSON whitespace and must not turn into \u0009 outside the string.
inline std::string toonEscapeQuotedToken(std::string_view s) {
  bool esc = false;
  for (size_t i = 1; i < s.size(); i++) {
    char c = s[i];
    if (esc) { esc = false; continue; }
    if (c == '\\') { esc = true; continue; }
    if (c == '"') {
      return '"' + toonEscapeQuotedControls(s.substr(1, i - 1)) + std::string(s.substr(i));
    }
  }
  return std::string(s);   // unreachable when the completeness check ran first
}

// Wraps a bare TOON string value in JSON quotes if not already a valid JSON value.
//
// toonIsJsonValue() only inspects the first character for '"', '{' and '[' (it has
// to: the encoder relies on that to quote a STRING value that happens to look
// like JSON, e.g. "{a: 1}"). So on the decode side that first-character test is
// not enough -- "key: [1,2", "key: {a: 1}" and "key: \"unterminated" all passed
// and were copied verbatim into the intermediate JSON, breaking it. Numbers and
// the bare literals are already fully covered by the grammar in
// toonIsJsonValue, and quoted strings by toonJsonStringIsComplete, so neither
// pays for a parse. The '{'/'[' forms do use the parser: balancing alone is not
// enough ({a: 1} is balanced but not JSON), and they are cold anyway -- the
// encoder emits containers through the header/list forms, never inline, so these
// only appear in hand-written input.
// Spec Sec. 7.4 quoted-token boundary: a token whose first character is '"'
// MUST be a complete quoted token -- the closing '"' is its last character and
// nothing but whitespace may follow; anything else MUST error (Sec. 14.2), and
// that rule OVERRIDES Sec. 4's "otherwise -> string" fallback. So a value
// `a: "oops` (unterminated) or `s: "abc"x` (trailing junk) is a parse error,
// not a string containing a quote. `line` is the 1-based source line for the
// diagnostic (<= 0 where unknown).
inline std::string toonJsonQuoteBare(std::string_view s, int line = -1) {
  auto qErr = [&](const char* why) -> void {
    std::string m("TOON: ");
    m += why;
    if (line > 0) m += " at line " + std::to_string(line);
    throw asvJSONError(m);
  };
  if (toonIsJsonValue(s)) {
    const char f = s.front();
    if (f == '"') {
      if (toonJsonStringIsComplete(s)) return toonEscapeQuotedToken(s);
      // Distinguish the two spec failures: no closing quote at all vs. junk
      // after the closing quote ("abc"x). Both are Sec. 14.2 errors.
      bool sawClose = false;
      for (size_t i = 1; i < s.size() && !sawClose; i++) {
        if (s[i] == '\\') { i++; continue; }
        if (s[i] == '"') sawClose = true;
      }
      qErr(sawClose ? "trailing content after quoted string"
                    : "unterminated quoted string");
    } else if (f == '{' || f == '[') {
      asvJSON probe;
      if (probe.parse(s)) return std::string(s);
    } else {
      return std::string(s);                    // number / true / false / null
    }
  }
  return '"' + toonJsonEscape(s) + '"';
}

// TOON value splitter - splits by comma respecting quoted strings, escapes and
// nested {} / [] groups.
//
// The brace awareness is required, not defensive. Brackets can legitimately hold
// a comma even in input the encoder never produces: a hand-written
// "key[1]: {a: 1, b: 2}" is an array of one object, and with a quote-only splitter
// the inner comma cut it into "{a: 1" / " b: 2}". Neither shard is valid JSON, so
// both became strings and the array silently grew to two elements with mangled
// text. Tracking depth keeps the group in one cell; toonJsonQuoteBare then hands
// the whole thing to the JSON parser, which accepts the quoted-key object and
// rejects the TOON-style unquoted-key one (so "{a: 1}" degrades to a string, as
// it already did, but as ONE cell rather than two).
//
// Depth also matters for the types the encoder DOES put in a cell only when it
// cannot avoid it: toonLeafVal renders BINARY/EXTENSION/OBJECTID/REGEX/TIMESTAMP
// as JSON objects whose text has depth-0 commas. The allPrim checks in valToToon
// and toonNestedArrayItem keep them out of inline rows, so this is not what
// protects them -- the encoder must not emit the form at all, because a brace-
// aware splitter would keep the object intact and the decoder would then have to
// decide whether the cell is a primitive or a container.
inline std::vector<std::string> toonSplitCommas(std::string_view s) {
  std::vector<std::string> result;
  std::string cur;
  bool inQuotes = false;
  bool escape = false;
  bool cellStart = true;  // only spaces/tabs seen in the current cell
  int brace = 0;
  for (size_t i = 0; i < s.size(); i++) {
    char c = s[i];
    if (escape) { cur += c; escape = false; continue; }
    if (c == '\\' && inQuotes) { cur += c; escape = true; continue; }
    if (c == '"') { cur += c; inQuotes = !inQuotes; cellStart = false; continue; }
    if (!inQuotes) {
      // A group opener counts only at the START of a cell (a JSON object or
      // array value) or inside an already-open group. An unquoted scalar may
      // contain '{' / '[' as ordinary text (";{9", "x[y"); treating such an
      // interior byte as depth swallowed every following comma, so an inline
      // array of plain strings decoded as one cell and failed its length check.
      if (c == '{' || c == '[') {
        if (brace > 0 || cellStart) brace++;
      } else if (c == '}' || c == ']') {
        if (brace > 0) brace--;
      }
    }
    if (c == ',' && !inQuotes && brace == 0) {
      result.push_back(std::move(cur));
      cur.clear();
      cellStart = true;
      continue;
    }
    if (c != ' ' && c != '\t') cellStart = false;
    cur += c;
  }
  result.push_back(std::move(cur));
  return result;
}

// Recognizes a nested-array list-item header: "- [M]:" or "- [M]" (M digits,
// no leading zeros; "0" only canonical zero). Distinguishes it from the
// backward-compat JSON literal form "- [1,2]": a literal has a ',' before the
// closing ']' or content after the ']' other than ':'.
inline bool toonParseListArrayHeader(std::string_view val, size_t& len) {
  if (val.size() < 3 || val[0] != '[') return false;
  size_t i = 1;
  if (i >= val.size() || val[i] < '0' || val[i] > '9') return false;
  size_t n = 0;
  bool tooLarge = false;
  if (val[i] == '0') {
    n = 0; i++;
  } else {
    while (i < val.size() && val[i] >= '0' && val[i] <= '9') {
      // Pre-multiply guard keeps n from overflowing; past MAX_ARRAY_SIZE the
      // declared length fails with "array too large", consistent with the cap
      // in toonToJson and the parser's own MAX_ARRAY_SIZE check.
      if (n > asvJSONValue::MAX_ARRAY_SIZE / 10) { tooLarge = true; i++; continue; }
      n = n * 10 + static_cast<size_t>(val[i] - '0');
      if (n > asvJSONValue::MAX_ARRAY_SIZE) tooLarge = true;
      i++;
    }
  }
  // Pure digits before ']' make this a candidate length header; a non-digit
  // inside the brackets ("[2000000000x]") is a JSON literal / string element
  // and must keep the old degrade -- so the too-large throw waits until here.
  if (i >= val.size() || val[i] != ']') return false;
  if (tooLarge)
    throw asvJSONError("TOON: array too large (declared " + std::string(val.substr(1, i - 1)) + ")");
  i++;
  // A trailing ':' is optional here: when the ']' is the final character, i ==
  // val.size() and the guard below is skipped, so "- [3]" (no colon) still parses
  // as an opener and then reports the length mismatch. A bare "- [3]" DOES reach
  // this path as a list item (the content[1] == ' ' guard matches it): with the
  // colon it is a list-form opener carrying declLen, which is the intended
  // reading, not the backward-compat JSON literal "- [1,2]".
  if (i < val.size() && val[i] != ':') return false;
  len = n;
  return true;
}

// Finds the index of the first occurrence of `target` that is not inside a
// double-quoted, escape-aware string within `s`. Returns npos if absent.
inline size_t toonFindFirstUnquoted(std::string_view s, char target) {
  bool inQ = false, esc = false;
  for (size_t i = 0; i < s.size(); i++) {
    char c = s[i];
    if (esc) { esc = false; continue; }
    if (c == '\\' && inQ) { esc = true; continue; }
    if (c == '"') { inQ = !inQ; continue; }
    if (c == target && !inQ) return i;
  }
  return std::string_view::npos;
}
// True when the same escape-aware quote scan ends with the quote left OPEN
// (unterminated). Only then can a ':' that toonFindFirstUnquoted skipped still be
// a real key:value separator: the escaped-quote key token `"a\"` of the line
// `"a\": 1` never closes its quote, while a balanced quoted token with an
// interior ':' (e.g. `"a:b"`) genuinely has no unquoted separator.
inline bool toonQuoteLeftOpen(std::string_view s) {
  bool inQ = false;
  for (size_t i = 0; i < s.size(); i++) {
    if (s[i] == '\\' && inQ) { i++; continue; }
    if (s[i] == '"') inQ = !inQ;
  }
  return inQ;
}
// Known quirk: for an escaped-quote key like "a:b\": 1 the scan never sees a
// closing quote, so toonQuoteLeftOpen returns true and the fallback find(':')
// splits at the FIRST colon (position 2), yielding key="a" and value=b\": 1.
// This is harmless for round-trip (the encoder never emits such keys) but
// hand-written input with an unescaped ':' inside an unterminated quoted token
// will silently truncate the key. Not a crash; documented as expected behaviour.
// Note: this scans only quotes, not brackets -- a ':' inside an unquoted {a: 1}
// value would be seen as unquoted. That is harmless because the FIRST unquoted
// ':' is the separator, so for "key: {a: 1}" it lands right after "key" and the
// value is the rest of the line. (There is no '{' JSON branch; the value is
// routed through toonJsonQuoteBare, which quotes it since it is not valid JSON.)

// Decodes a TOON key token (optionally double-quoted) into the JSON-escaped
// text BETWEEN quotes. A quoted token's inner text is already JSON-escaped
// (the encoder wrote it verbatim via appendJsonEscaped), so it is passed
// through unchanged -- re-escaping would double-escape \n, \" etc. into
// literal backslashes. The one exception is a RAW control byte (Sec. 7.1
// forbids it; the encoder never emits one): it is escaped to \u00XX so the
// intermediate JSON stays valid. Bare tokens are JSON-escaped here.
inline std::string toonDecodeKey(std::string_view key) {
  // A token counts as a quoted key only when its quotes enclose a complete JSON
  // string. A token whose final quote is escaped (e.g. the four characters of
  // `"a\": 1`, where the trailing \ " is an escaped quote, not a closer) would
  // otherwise have both quotes stripped and emit broken intermediate JSON; the
  // escape-aware completeness check catches it and the whole token falls back to
  // the bare-escape path so the value survives as an ordinary (quoted) key.
  if (key.size() >= 2 && key.front() == '"' && key.back() == '"' && toonJsonStringIsComplete(key))
    return toonEscapeQuotedControls(key.substr(1, key.size() - 2));
  return toonJsonEscape(key);
}

// TOON -> JSON text converter
inline std::string toonToJson(std::string_view input) {
  auto lines = splitLines(input);
  if (lines.empty()) return "{}";

  // Spec Sec. 12 preprocessing, applied IN PLACE so every later line index
  // stays valid: strip trailing U+0020 spaces from each line, then blank out
  // full-line comments (Sec. 5.1: a '#' after zero or more SPACES only -- a
  // tab in the indentation makes the line content, not a comment). Blanking
  // (never erasing) turns the line into an ordinary blank line for the
  // empty-line scans below, so a comment-only document decodes as {} and a
  // comment between rows/items is skipped. Inline '#' after a value is data
  // and is untouched (the '#' is not the line's first non-space byte).
  for (auto& ln : lines) {
    while (!ln.empty() && ln.back() == ' ') ln.pop_back();
    size_t p = 0;
    while (p < ln.size() && ln[p] == ' ') p++;
    if (p < ln.size() && ln[p] == '#') ln.clear();
  }

  size_t firstNonEmpty = 0;
  // Whitespace-only lines are "empty" for this scan: a bare scalar followed by a
  // stray " " line used to leave onlyScalarLine false and then fail the scalar
  // line in the main loop as unrecognized.
  while (firstNonEmpty < lines.size() && stripIndent(lines[firstNonEmpty]).empty()) firstNonEmpty++;
  if (firstNonEmpty >= lines.size()) return "{}";

  std::string_view firstContent = stripIndent(lines[firstNonEmpty]);
  bool rootIsArr = (firstContent.size() >= 2 && firstContent[0] == '[') || (firstContent.size() >= 1 && firstContent[0] == '-');

  // Bare root scalar (no ':', no array header, no '- value' list form): the
  // encoder emits such roots as a single token line, so parse it directly
  // instead of treating it as an empty object/array.
  {
    size_t colon = toonFindFirstUnquoted(firstContent, ':');
    bool listForm = (firstContent.size() >= 2 && firstContent[0] == '-' && firstContent[1] == ' ') || firstContent == "-";
    bool onlyScalarLine = true;
    for (size_t sli = firstNonEmpty + 1; sli < lines.size() && onlyScalarLine; sli++)
      if (!stripIndent(lines[sli]).empty()) onlyScalarLine = false;
    // A single-line root that is itself a complete JSON value is taken as-is.
    // This covers the "[]\n" the encoder emits for an empty root array -- the
    // length-bearing header branch below needs rb > lb + 1, i.e. at least one
    // length digit, so a bare "[]" used to fall through to the line loop and throw
    // "unrecognized line 1". It also covers a root "{...}" / "[1,2]" literal.
    if (onlyScalarLine && !listForm && firstContent.size() >= 2 &&
        (firstContent[0] == '{' || firstContent[0] == '[')) {
      asvJSON probe;
      if (probe.parse(firstContent)) return std::string(firstContent);
      // Not JSON, so not a value this format can carry structurally. It may still
      // be a length-bearing header ("[N]:" or "[N]{fields}:"), which must reach
      // the header branch below and report its own errors. Anything else is a
      // bare string -- the same reading the identical text already gets after a
      // "key: " -- so a root "[1,2" and a root "{a: 1" behave alike instead of
      // one becoming a string and the other throwing. (A malformed header such as
      // "[3] 1,2,3" is likewise kept as a string rather than silently wrapped in
      // an array, matching what "key: [3] 1,2,3" already does.)
      bool headerShaped = false;
      if (firstContent[0] == '[') {
        size_t rb = firstContent.find(']');
        if (rb != std::string_view::npos && rb > 1) {
          size_t k = rb + 1;
          while (k < firstContent.size() && (firstContent[k] == ' ' || firstContent[k] == '\t')) k++;
          headerShaped = (k < firstContent.size()) && (firstContent[k] == ':' || firstContent[k] == '{');
        }
      }
      if (!headerShaped) return toonJsonQuoteBare(firstContent, static_cast<int>(firstNonEmpty) + 1);
    }
    // Any other single-token root line is a bare string. Do NOT also require
    // the absence of '[': a root STRING value may hold a '[' bare (the encoder
    // only quotes keys for the key[N]: collision, via forKey=true), e.g.
    // `a[3]`. The ':' test already separates a scalar from a length-bearing
    // header ("key[N]:" / "[N]: ..." all carry a ':'), and a leading-'[' root
    // is consumed by the JSON-probe branch above. Requiring `lb == npos` here
    // made `toTOON()` of a root STRING "a[3]" re-read as "unrecognized line 1".
    if (onlyScalarLine && colon == std::string_view::npos && !listForm)
      return toonJsonQuoteBare(firstContent, static_cast<int>(firstNonEmpty) + 1);
  }

  std::string out;
  std::vector<FormatFrame> stack;
  int rootIndent = countIndent(lines[firstNonEmpty]);

  out = rootIsArr ? '[' : '{';
	stack.push_back({rootIsArr ? 'A' : 'O', true, rootIndent, true, true, 0, 0, {}, -1});

  for (size_t li = firstNonEmpty; li < lines.size(); li++) {
    auto& line = lines[li];
    if (line.empty()) continue;
    int indent = countIndent(line);
    std::string_view content = stripIndent(line);
    if (content.empty()) continue;   // whitespace-only line: nothing to process

    // Validate any open list-form array frame that this line's lower indent will
    // close, mirroring closeFrames' pop condition exactly. Declared length is only
    // ever set on TOON list-form frames (declLen > 0), so ordinary arrays are skipped.
    for (size_t i = stack.size(); i-- > 0; ) {
      if (stack[i].isRoot) break;
      if (indent > stack[i].align) break;   // this frame stays open -- stop here
      if (stack[i].type == 'A' && stack[i].declLen > 0 && stack[i].itemCount != stack[i].declLen)
        throw asvJSONError("TOON: array length mismatch at line " + std::to_string(li + 1));
    }

    closeFrames(stack, out, indent);
    if (stack.empty()) break;
    FormatFrame* curFrame = &stack.back();   // pointer, not reference: safe to reassign after push_back.

    // Spec Sec. 14.3: a child sits exactly two columns right of its opener
    // (root OBJECT members sit at the root indent, root ARRAY items one level
    // below the header). A line deeper than that has no legal position --
    // "a: 1\n  b: 2" (over-indent under a scalar) and "a:\n    b: 1" (a depth
    // jump) are structure errors in strict mode, not leniency. Lines the
    // header block consumes as tabular rows never reach this check, and
    // blank/comment lines were skipped above.
    {
      int expect = (curFrame->isRoot && curFrame->type == 'O') ? curFrame->align
                                                               : curFrame->align + 2;
      if (indent > expect)
        throw asvJSONError("TOON: unexpected indentation at line " + std::to_string(li + 1));
    }

    // Spec Sec. 9.4: at the item depth of a list-form array ONLY list-item
    // lines live -- "a list scope ends ... at the first line at item depth
    // that is not a list-item line", and that line "belongs to no scope and
    // Sec. 8 governs its disposition": standing deeper than the parent
    // scope's content depth, it is an over-indented line (Sec. 14.2). Such a
    // line used to ride on INTO the array frame: "items[2]:\n  - a\n  - b\n
    // x: 1" fed a stray field into the array body and the CORE parser
    // diagnosed the mangled document ("Expected ',' or ']'"), and
    // "items[2]:\n  x: 1\n  y: 2" was counted as zero items and failed only
    // on the declared-length check. A keyless header line is exempted only
    // while the ROOT array frame is still empty (the document's own "[N]:"
    // / "[N]{fields}:" header); a second keyless header after the root form
    // was filled is trailing content (Sec. 14.2) and reports here.
    if (curFrame->type == 'A' &&
        !(content == "-" || (content.size() >= 2 && content[0] == '-' && content[1] == ' ')) &&
        !(curFrame->isRoot && curFrame->first && !content.empty() && content[0] == '['))
      throw asvJSONError("TOON: unexpected indentation at line " + std::to_string(li + 1));

    // Dispatch label for a carried hyphen-line field (Sec. 10, "- key: value"):
    // the list-item branch below pushes the object item frame, rewrites
    // `content`/`indent` to the virtual child position (hyphen + 2) and jumps
    // here, so the line is classified exactly like an ordinary field line of
    // that frame. Placed AFTER the preamble (decl check / closeFrames /
    // indentation) on purpose: the carried line is canonical by construction
    // and must not re-run closeFrames against a frame it just opened.
  classify:

    // array header: [optional key][N][{fields}]:  (spec Sec. 9.1-Sec. 9.4, Sec. 10)
    // The header's first unquoted ':' must occur after the [N]{fields} segment,
    // and an unquoted '[' must appear before any such ':'. This generalizes the
    // old root-only "content[0]=='['" check to also cover named "key[N]:" headers.
    {
      size_t firstColon = toonFindFirstUnquoted(content, ':');
      size_t lb = toonFindFirstUnquoted(content, '[');
      // Skip list items ("- [...]") here -- they hold their own "- [M]:" nested
      // header handling in the list-item branch below. Only an ARRAY frame has
      // list items (Sec. 5.2): at object scope a leading '-' is an ordinary key
      // ("k:\n  - [2]: 1,2" must reach this branch and reject the whitespace
      // before '[', not vanish into the list-item path).
      bool isListItem = !content.empty() && content[0] == '-' && curFrame->type == 'A';
      // Spec Sec. 5.2 class 4: a line with an unquoted ':' whose first unquoted
      // '[' precedes it IS an array-header line and MUST match the Sec. 6
      // grammar -- anything else is a header syntax error (Sec. 14.2). The old
      // code silently degraded every malformed bracket segment into an ordinary
      // key whose name was the whole mangled header: "v[-1]: 1" -> key "v[-1]",
      // "v[abc]: 1" -> key "v[abc]", "foo [2]: x" -> key "foo", "a[1:" -> key
      // "a[1", "a[2]extra:" -> key "a[2]extra". A line with NO unquoted colon is
      // not a header (Sec. 6: "items[2]" alone is a scalar line) and keeps the
      // old unrecognized-line path below.
      if (lb != std::string_view::npos && !isListItem && firstColon != std::string_view::npos && lb < firstColon) {
        auto headerErr = [&](const char* why) -> void {
          throw asvJSONError(std::string("TOON: ") + why + " at line " + std::to_string(li + 1));
        };
        std::string_view keyRaw = content.substr(0, lb);
        // Whitespace between the key and its bracket segment is a header syntax
        // error (Sec. 6): "foo [2]: x" must not decode as the key "foo".
        if (!keyRaw.empty() && (keyRaw.back() == ' ' || keyRaw.back() == '\t'))
          headerErr("whitespace before '[' in array header");
        // Sec. 14.2: a keyless header is legal only as the document's own root
        // header -- "a keyless header without a field list in object-field
        // position (e.g. `[2]: x,y` under an object field, or as a non-first
        // depth-0 line)" MUST error. The old fall-through wrote the mangled
        // token into the object body and let the CORE parser diagnose it
        // ("Expected string"); a root array frame that is still empty is the
        // one position where the header line fills the frame (isRootHeader).
        if (keyRaw.empty() &&
            !(stack.back().isRoot && stack.back().type == 'A' && stack.back().first))
          headerErr("keyless array header outside root position");
        // The ']' scan is quote-aware like the field-list scan below: a quoted
        // ']' inside the bracket segment does not close it.
        size_t rboff = toonFindFirstUnquoted(content.substr(lb + 1), ']');
        if (rboff == std::string_view::npos)
          headerErr("unterminated bracket segment");   // "a[1:"
        size_t rb = lb + 1 + rboff;
        bool okArrLen = false;
        size_t arrLen = 0;
        {
          std::string_view num = content.substr(lb + 1, rb - lb - 1);
          bool digits = !num.empty() && !(num[0] == '0' && num.size() > 1);
          size_t acc = 0;
          bool tooLarge = false;
          for (char c : num) {
            if (c < '0' || c > '9') { digits = false; break; }
            // Past the cap keep SCANNING the rest of the token as digits: a huge
            // digit prefix must still let a later non-digit ("99999999999x")
            // clear `digits`.
            if (acc > asvJSONValue::MAX_ARRAY_SIZE) { tooLarge = true; continue; }
            acc = acc * 10 + static_cast<size_t>(c - '0');
            if (acc > asvJSONValue::MAX_ARRAY_SIZE) tooLarge = true;
          }
          // A pure all-digit header past the cap fails loudly (Sec. 6 lets N be
          // any non-negative integer, but this implementation's array domain is
          // capped at MAX_ARRAY_SIZE).
          if (digits && tooLarge)
            throw asvJSONError("TOON: array too large (declared " + std::string(num) + ")");
          // Sec. 6: length = "0" / (1-9 *DIGIT) -- no sign, no empty, no leading
          // zero. "[-1]", "[]", "[abc]", "[03]" and the unsupported keyed form
          // "[2:]" are header syntax errors (Sec. 14.2), never plain keys.
          if (!digits) headerErr("invalid array length in header");
          arrLen = acc; okArrLen = true;
        }
        if (okArrLen) {
          size_t afterB = rb + 1;
          bool hasFields = afterB < content.size() && content[afterB] == '{';
          // ']' must be followed directly by '{' or ':' (Sec. 6): "a[2]extra:"
          // and "a[2] :" are header syntax errors, not keys.
          if (!hasFields && !(afterB < content.size() && content[afterB] == ':'))
            headerErr("expected '{' or ':' after ']' in array header");
          std::vector<std::string> fields;
          if (hasFields) {
            // Quote-aware: a quoted field name may contain '}' (e.g.
            // t[1]{"a}b"}:), and a plain find('}') ended the field list early,
            // leaving the header unrecognized.
            size_t relBr = toonFindFirstUnquoted(content.substr(afterB), '}');
            if (relBr == std::string_view::npos)
              headerErr("unterminated field list");
            size_t closeBr = afterB + relBr;
            std::string_view fc = content.substr(afterB + 1, closeBr - afterB - 1);
            // Nested field groups (Sec. 9.3) are not implemented by this
            // decoder; an unquoted '{' inside the field list is rejected
            // instead of being silently truncated at the first '}'.
            if (toonFindFirstUnquoted(fc, '{') != std::string_view::npos)
              headerErr("nested field groups are not supported");
            auto fieldParts = toonSplitCommas(fc);
            for (auto& f : fieldParts) {
              size_t fs = 0; while (fs < f.size() && f[fs] == ' ') fs++;
              size_t fe = f.size(); while (fe > fs && f[fe-1] == ' ') fe--;
              // An empty field list ("{}") or empty entry ("{a,}") is a header
              // syntax error (Sec. 6/14.2).
              if (fe == fs) headerErr("empty field list entry");
              // A repeated field name is a header syntax error too (Sec. 14.2).
              // Compare the DECODED names so the bare `a` and the quoted `"a"`
              // count as the same field.
              std::string fname = f.substr(fs, fe - fs);
              std::string fdec = toonDecodeKey(fname);
              for (const auto& pf : fields)
                if (toonDecodeKey(pf) == fdec) headerErr("duplicate field name in header");
              fields.push_back(std::move(fname));
            }
            afterB = closeBr + 1;
            // A fields-bearing header carries no inline content (Sec. 14.2:
            // "items[2]{a,b}: 1,2"); rows follow on their own lines. The ':'
            // itself must come directly after '}' (Sec. 6 ABNF: "}:" with no
            // intervening whitespace) -- "t[1]{a} :" is a header syntax error.
            if (!(afterB < content.size() && content[afterB] == ':'))
              headerErr("expected ':' after field list");
          }
          if (afterB < content.size() && content[afterB] == ':') {
            // If this header is the already-open root array with an empty key,
            // do NOT open another '['/frame -- fill the existing root frame.
            bool isRootHeader = stack.back().isRoot && stack.back().type == 'A' && keyRaw.empty();
            size_t afterColon = afterB + 1;
            while (afterColon < content.size() && (content[afterColon] == ' ' || content[afterColon] == '\t')) afterColon++;
            bool hasInline = false;
            for (size_t p = afterColon; p < content.size(); p++)
              if (content[p] != ' ' && content[p] != '\t') { hasInline = true; break; }

            // Sec. 14.2: a fields-bearing header carries no inline cells --
            // "items[2]{a,b}: 1,2" is an error, not a header whose inline
            // content is silently ignored (rows must follow on their own lines).
            if (hasFields && hasInline)
              headerErr("inline content on a fields-bearing header");

            if (!isRootHeader) {
              addComma(stack, out);
              if (!stack.empty()) stack.back().first = false;
              if (!keyRaw.empty()) {
                // Sec. 14.2: a key may appear only once per object. The header
                // writes into the PARENT frame (the 'A' frame is pushed below),
                // so its keys share the kv branch's duplicate-key guard.
                std::string kd = toonDecodeKey(keyRaw);
                for (const auto& pk : stack.back().keys)
                  if (pk == kd) headerErr("duplicate key");
                stack.back().keys.push_back(kd);
                out += '"' + kd + "\":";
              }
              out += '[';
              if (stack.size() >= asvJSONValue::MAX_NESTING_DEPTH)
                throw asvJSONError("TOON: nesting too deep");
              stack.push_back({'A', true, indent, true, false, 0, 0, {}, -1});
              curFrame = &stack.back();   // reindex after push (vector may reallocate)
            }

            if (hasFields) {
              // tabular - read subsequent indented lines as rows
              size_t rowCount = 0;
              for (size_t rl = li + 1; rl < lines.size(); rl++) {
                auto& rline = lines[rl];
                if (rline.empty()) continue;
                int rindent = countIndent(rline);
                if (rindent <= indent) break;
                std::string_view rcont = stripIndent(rline);
                auto vals = toonSplitCommas(rcont);
                if (vals.size() != fields.size())
                  throw asvJSONError("TOON: row " + std::to_string(rl) + " has " + std::to_string(vals.size()) + " values, expected " + std::to_string(fields.size()));
                if (!stack.empty() && !stack.back().first) out += ',';
                if (!stack.empty()) stack.back().first = false;
                out += '{';
                for (size_t fi = 0; fi < fields.size() && fi < vals.size(); fi++) {
                  if (fi > 0) out += ',';
                  out += '"' + toonDecodeKey(fields[fi]) + "\":" + toonJsonQuoteBare(vals[fi], static_cast<int>(rl) + 1);
                }
                out += '}';
                rowCount++;
                li = rl; // consume this row so the outer loop doesn't re-read it
              }
              if (rowCount != arrLen)
                throw asvJSONError("TOON: tabular array length mismatch (declared " + std::to_string(arrLen) + ", got " + std::to_string(rowCount) + ")");
              if (!isRootHeader) { out += ']'; stack.pop_back(); }
              continue;
            } else if (hasInline) {
              // inline (primitive) array cells
              size_t cellCount = 0;
              auto inlineVals = toonSplitCommas(content.substr(afterColon));
              for (auto& v : inlineVals) {
                size_t vs = 0; while (vs < v.size() && v[vs] == ' ') vs++;
                size_t ve = v.size(); while (ve > vs && v[ve-1] == ' ') ve--;
                if (vs == ve) continue;
                if (!stack.empty() && !stack.back().first) out += ',';
                if (!stack.empty()) stack.back().first = false;
                out += toonJsonQuoteBare(v.substr(vs, ve - vs), static_cast<int>(li) + 1);
                cellCount++;
              }
              if (cellCount != arrLen)
                throw asvJSONError("TOON: array length mismatch (declared " + std::to_string(arrLen) + ", got " + std::to_string(cellCount) + ")");
              if (!isRootHeader) { out += ']'; stack.pop_back(); }
              continue;
            } else if (arrLen == 0) {
              // empty array header (e.g. "key[0]:" / "[0]:")
              if (!isRootHeader) { out += ']'; stack.pop_back(); }
              // root: its '[' is closed by the EOF pass
              continue;
            } else {
              // list form: frame left open; deeper "- value" items fill it. Record the
              // declared length so the item count can be validated when this frame closes.
              stack.back().declLen = arrLen;
              continue;
            }
          }
        }
      }
    }

    // list item: - value
    //
    // Trailing spaces were already stripped by the Sec. 12 preprocessing pass,
    // so the bare marker forms "- " and "-  " both arrive here as the single
    // character "-" and take the bare-dash branch below (one empty-object item
    // each). "-<TAB>" keeps its tab (only U+0020 is stripped): it misses the
    // size-2 guard, misses the bare-dash comparison, and -- at the document
    // root, where it is the only line -- falls through to the root-scalar
    // branch as the string "-<TAB>" (a hyphen is a list item only when followed
    // by SPACES, Sec. 5.2). Nested, it is not a line this format can place and
    // reports "unrecognized line".
    //
    // The encoder never writes any of these: an object item is "-" with no
    // trailing space, and an empty string is '- ""' (quoted).
    //
    // A leading '-' is a list item only inside an ARRAY frame (Sec. 5.2): at
    // object scope the whole line is an ordinary key-value line whose key
    // happens to start with '-' ("k:\n  - a: 1" decodes as the key "- a").
    if (content.size() >= 2 && content[0] == '-' && content[1] == ' ' &&
        curFrame->type == 'A') {
      addComma(stack, out);
      curFrame->first = false;
      if (curFrame->type == 'A') curFrame->itemCount++;   // one element of the enclosing array (scalar or nested)
      std::string_view val = content.substr(2);
      // Sec. 10 / Appendix B.5: "- key: value" carries the object item's first
      // field ON the hyphen line. Open the item's object frame here, rewrite
      // the line to its virtual child position (hyphen + 2) and re-classify it,
      // so the carried field behaves exactly like an ordinary field line --
      // scalars, "[]"/"{}", a nested "key:" scope and a carried "key[N]:" or
      // "key[N]{...}:" header all follow from the normal dispatch. The '['
      // forms stay out of this branch: "- [M]: ..." is the list item's OWN
      // nested array header (Sec. 9.2/9.4), not a carried field.
      {
        size_t cpos = toonFindFirstUnquoted(val, ':');
        if (cpos == std::string_view::npos && toonQuoteLeftOpen(val))
          cpos = val.find(':');
        // Guard: a '{'-leading remainder is an inline JSON object element
        // ("- {\"a\":1}"), accepted before this branch existed via
        // toonJsonQuoteBare -- the colon scan is brace-unaware and would carve
        // a garbage key ("{\"a\"") out of it. The spec's B.5 dispatch has no
        // inline-object case either, so keep the pre-existing element reading.
        if (cpos != std::string_view::npos && val.front() != '[' && val.front() != '{') {
          out += '{';
          if (stack.size() >= asvJSONValue::MAX_NESTING_DEPTH)
            throw asvJSONError("TOON: nesting too deep");
          stack.push_back({'O', true, indent, true, false, 0, 0, {}, -1});
          curFrame = &stack.back();   // reindex after push (vector may reallocate)
          content = val;
          indent += 2;                // carried field stands at hyphen + 2 (Sec. 10 depth model)
          goto classify;
        }
      }
      // nested array header form "- [M]: ..." / "- [M]" (spec Sec. 9.2/Sec. 9.4)
      size_t arrLen = 0;
      if (toonParseListArrayHeader(val, arrLen)) {
        std::string_view rest = val;
        size_t lb = rest.find('[');
        size_t rb = rest.find(']', lb);
        std::string_view after = rest.substr(rb + 1); // starts with ':' or empty
        out += '[';
        if (!after.empty() && after.size() > 1) {
          // inline primitive array: "- [M]: v1,v2,..."
          size_t ac = 1;
          while (ac < after.size() && after[ac] == ' ') ac++;
          std::string_view inlineContent = after.substr(ac);
          auto cells = toonSplitCommas(inlineContent);
          size_t cellCount = 0;
          for (auto& c0 : cells) {
            std::string c(c0);
            size_t cs = 0; while (cs < c.size() && c[cs] == ' ') cs++;
            size_t ce = c.size(); while (ce > cs && c[ce-1] == ' ') ce--;
            if (cs == ce) continue;
            if (cellCount > 0) out += ',';
            out += toonJsonQuoteBare(c.substr(cs, ce - cs), static_cast<int>(li) + 1);
            cellCount++;
          }
          if (cellCount != arrLen)
            throw asvJSONError("TOON: nested array length mismatch (declared " + std::to_string(arrLen) + ", got " + std::to_string(cellCount) + ")");
          out += ']';
        } else if (arrLen == 0) {
          // empty inner array "- [0]:" -> []
          out += ']';
        } else {
          // non-primitive list-form opener: leave frame open. Its deeper "- value"
          // items are validated against this declared length when the frame closes.
          if (stack.size() >= asvJSONValue::MAX_NESTING_DEPTH)
            throw asvJSONError("TOON: nesting too deep");
          stack.push_back({'A', true, indent, true, false, 0, 0, {}, -1});
          curFrame = &stack.back();   // reindex after push (vector may reallocate)
          stack.back().declLen = arrLen;
        }
        continue;
      }
      // Spec Sec. 14.2: a fields-bearing header ("[1]{a}:") is not a nested
      // array form in list-item position -- toonParseListArrayHeader already
      // refused it (the ']' is not followed by ':'), and quoting it as a
      // string would silently swallow the row too. Report it by name.
      if (!val.empty() && val.front() == '[') {
        size_t rb2 = toonFindFirstUnquoted(val.substr(1), ']');
        if (rb2 != std::string_view::npos && rb2 + 2 < val.size() &&
            val[rb2 + 1 + 1] == '{')
          throw asvJSONError("TOON: fields-bearing header in list item at line " + std::to_string(li + 1));
      }
      out += toonJsonQuoteBare(val, static_cast<int>(li) + 1);
      continue;
    }
    // bare "-" means an inline object list item -- but only inside an ARRAY
    // frame (Sec. 5.2/10). At object scope it is not a line this format can
    // place; leaving it to the kv/unrecognized path reports a named error
    // instead of splicing a stray '{' into an object.
    if (content == "-" && curFrame->type == 'A') {
      addComma(stack, out);
      curFrame->first = false;
      if (curFrame->type == 'A') curFrame->itemCount++;   // one object element of the enclosing array
      out += '{';
      if (stack.size() >= asvJSONValue::MAX_NESTING_DEPTH)
        throw asvJSONError("TOON: nesting too deep");
      stack.push_back({'O', true, indent, true, false, 0, 0, {}, -1});
      curFrame = &stack.back();   // reindex after push (vector may reallocate)
      continue;
    }

    // key: value  (first ':' OUTSIDE any quoted key is the separator). A raw find
    // for a BEST-EFFORT colon is allowed ONLY when the escape-aware scan left the
    // quote OPEN (unterminated): that is the escaped-quote key token `"a\"` of the
    // line `"a\": 1`, where the scan never sees a closing quote and the ':' is a
    // real separator. A line like `"a:b"` (balanced quotes around the ':') has no
    // unquoted separator, and splitting at the QUOTED colon made the garbage key
    // `"a` / value `b"` -- it must fall through to the unrecognized-line error.
    size_t colonPos = toonFindFirstUnquoted(content, ':');
    if (colonPos == std::string_view::npos && toonQuoteLeftOpen(content))
      colonPos = content.find(':');
    if (colonPos != std::string_view::npos) {
      std::string_view key = content.substr(0, colonPos);
      while (!key.empty() && key.back() == ' ') key = key.substr(0, key.size() - 1);

      std::string keyStr = toonDecodeKey(key);

      // Sec. 14.2: a key may appear only once per object ("a: 1\na: 2" is an
      // error, not last-wins). Keys set by an array header land in the same
      // frame->keys vector, so both spellings of a member share one guard.
      for (const auto& pk : curFrame->keys)
        if (pk == keyStr)
          throw asvJSONError("TOON: duplicate key at line " + std::to_string(li + 1));
      curFrame->keys.push_back(keyStr);

      std::string_view valPart = content.substr(colonPos + 1);
      while (!valPart.empty() && valPart.front() == ' ') valPart = valPart.substr(1);

      addComma(stack, out);
      curFrame->first = false;

      if (valPart.empty()) {
        out += '"' + keyStr + "\":{";
        if (stack.size() >= asvJSONValue::MAX_NESTING_DEPTH)
          throw asvJSONError("TOON: nesting too deep");
        stack.push_back({'O', true, indent, true, false, 0, 0, {}, -1});
        curFrame = &stack.back();   // reindex after push (vector may reallocate)
      } else if (valPart == "[]") {
        out += '"' + keyStr + "\":[";
        if (stack.size() >= asvJSONValue::MAX_NESTING_DEPTH)
          throw asvJSONError("TOON: nesting too deep");
        stack.push_back({'A', true, indent, true, false, 0, 0, {}, -1});
        curFrame = &stack.back();   // reindex after push (vector may reallocate)
      } else if (valPart == "{}") {
        out += '"' + keyStr + "\":{}";
      } else {
        out += '"' + keyStr + "\":" + toonJsonQuoteBare(valPart, static_cast<int>(li) + 1);
      }
      continue;   // handled as a member -- skip the unrecognized-line guard below
    }

    throw asvJSONError("TOON: unrecognized line " + std::to_string(li + 1));
  }

  // Close all remaining frames (EOF). Any still-open list-form array must have met
  // its declared length by now.
  while (!stack.empty()) {
    if (stack.back().type == 'A' && stack.back().declLen > 0 && stack.back().itemCount != stack.back().declLen)
      throw asvJSONError("TOON: array length mismatch (declared " + std::to_string(stack.back().declLen) + ", got " + std::to_string(stack.back().itemCount) + ")");
    out += (stack.back().type == 'O') ? '}' : ']';
    stack.pop_back();
  }

  while (!out.empty() && (out.back() == ' ' || out.back() == '\n' || out.back() == '\r')) out.pop_back();

  return out;
}

inline std::string asvJSON::toTOON() const {
  if (!root) return "null\n";
  std::string out;
  valToToon(root.get(), out, 0, "");
  return out;
}

inline bool asvJSON::fromTOON(std::string_view input) {
  dirty_ = false;
  formatType = FormatType::Unknown;
  lastError.clear();
  // Reject unbounded input: a multi-GB file would otherwise be copied into
  // json (3x peak RAM). Symmetric with GOON's MAX_GOON_INPUT.
  constexpr size_t MAX_TOON_INPUT = 10u * 1024u * 1024u;
  if (input.size() > MAX_TOON_INPUT) { lastError = "TOON input exceeds 10 MB limit"; root = nullptr; return false; }
  std::string json;
  try {
    // UTF-8 BOM, like every other from* decoder. Without this the BOM became the
    // first key's leading bytes ("\xEF\xBB\xBFkey").
    if (input.size() >= 3 && (unsigned char)input[0] == 0xEF && (unsigned char)input[1] == 0xBB && (unsigned char)input[2] == 0xBF)
      input = input.substr(3);
    json = toonToJson(input);
    // parse() sits INSIDE the try like every other intermediate-JSON decoder
    // (goon/yaml/ron/json5/sexpr): it already catches asvJSONError itself, but
    // std::string growth inside it would otherwise escape the bool contract.
    bool ok = parse(std::string_view(json));
    if (ok) formatType = FormatType::TOON;
    return ok;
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
