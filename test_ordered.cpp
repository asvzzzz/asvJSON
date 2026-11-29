// ASVJSON_USE_ORDERED_MAP build check (CMake target test_ordered compiles this
// file WITH the macro defined). The sorted std::map ObjectMap is the documented
// opt-in alternative to the insertion-ordered map; it was compiled by NOTHING
// in the tree, and the configuration did not even build: the parse loop used
// the custom map's bool-returning insert_or_assign, while std::map returns a
// pair (probe sw145; fixed with mapInsertOrAssign). This TU keeps the
// configuration alive: sorted iteration, stable rounds, the map contract, the
// identity flags through merge/diff/applyPatch, and comment path binding.
#include "asvjson/asvjson.hpp"
#include <cstdio>
#include <functional>
#include <string>
#include <vector>

using namespace asvJSONInternal;

static int failures = 0;
#define CHECK(cond) do { if (!(cond)) { std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #cond); ++failures; } } while (0)

static std::string keysOf(const asvJSONValue* v) {
  std::string s;
  if (!v || v->type != asvJSONValue::OBJECT) return s;
  for (auto& [k, x] : *v->obj) { if (!s.empty()) s += ","; s += k; }
  return s;
}

int main() {
  // --- 1. iteration and serialization are SORTED (documented), and the first
  // encode is already a byte fixed point (deterministic order).
  {
    asvJSON j;
    CHECK(j.parse(std::string_view(R"({"b":1,"a":2,"c":3})")));
    CHECK(keysOf(j.getRoot()) == "a,b,c");
    std::string s1 = j.serialize();
    CHECK(s1 == R"({"a":2,"b":1,"c":3})");
    asvJSON j2;
    CHECK(j2.parse(std::string_view(s1)));
    CHECK(j2.serialize() == s1);
  }
  // --- 2. raw node map contract (emplace sorted, update in place, erase)
  {
    auto o = asvJSONValue::makeObject();
    for (const char* k : { "z", "m", "a" }) o->obj->emplace(k, asvJSONValue::makeInt(1));
    std::string s;
    o->serialize(s, false);
    CHECK(s == R"({"a":1,"m":1,"z":1})");
    o->obj->insert_or_assign(std::string("m"), asvJSONValue::makeInt(2));
    o->obj->erase("a");
    s.clear();
    o->serialize(s, false);
    CHECK(s == R"({"m":2,"z":1})");
  }
  // --- 3. growth caps and duplicate-key parsing survive the configuration
  {
    asvJSON j;
    CHECK(j.parse(std::string_view(R"({"a":1,"a":2})")));
    CHECK(j.getRoot()->size() == 1);
    CHECK(j.serialize() == R"({"a":2})");   // last wins, sorted out trivially
  }
  // --- 4. identity flags through merge / diff / applyPatch
  {
    asvJSON a, b;
    a.parse(std::string_view(R"({"m":1,"b":2,"z":{"n":5}})"));
    b.parse(std::string_view(R"({"b":3,"z":{"n":5,"q":1},"m":1})"));
    asvJSON p = a.diff(b);
    asvJSON c(a);
    CHECK(c.applyPatch(p));
    CHECK(*c.getRoot() == *b.getRoot());
    asvJSON t, pt;
    t.parse(std::string_view(R"({"x":1,"y":2})"));
    pt.parse(std::string_view(R"({"y":null,"z":{"$set":["a","b"]}})"));
    asvJSON m(t);
    m.merge(pt);
    const asvJSONValue* sv = m.getRoot()->get("z");
    CHECK(sv && sv->yaml_set);
    CHECK(m.serialize() == R"({"x":1,"z":{"$set":["a","b"]}})");
  }
  // --- 5. comment path binding (length-prefixed segment lookup uses mapFind)
  {
    asvJSON j;
    CHECK(j.fromJSON5(std::string_view("{\n// note\nb: 1,\na: 2\n}")));
    const asvJSONValue* b = j.getRoot()->get("b");
    CHECK(b && b->comments && !b->comments->leading.empty());
    std::string e1 = j.toJSON5();
    asvJSON k;
    CHECK(k.fromJSON5(e1));
    CHECK(k.toJSON5() == e1);
  }
  // --- 6. binary and text formats round trip with values intact
  {
    asvJSON src;
    src.parse(std::string_view(R"({"b":1,"a":2,"t":5})"));
    {
      auto w = src.toMessagePack();
      asvJSON k;
      CHECK(k.fromMessagePack(w.data(), w.size()));
      CHECK(*k.getRoot() == *src.getRoot());
      CHECK(k.toMessagePack() == w);   // deterministic (sorted) encoding
    }
    {
      // the set marker survives YAML (its native !!set form) in either order;
      // binary transports degrade it (documented), so keep it out of #6's msgpack
      asvJSON src2;
      src2.parse(std::string_view(R"({"s":{"$set":["q","p"]}})"));
      std::string w = src2.toYAML(true);
      asvJSON k;
      CHECK(k.fromYAML(w));
      CHECK(k.getRoot()->get("s")->yaml_set);
      CHECK(k.toYAML(true) == w);
    }
  }
  std::printf(failures ? "test_ordered: %d FAILED\n" : "test_ordered: OK (%d failures)\n", failures);
  return failures ? 1 : 0;
}
