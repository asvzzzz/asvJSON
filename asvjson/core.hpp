#pragma once
// asvJSON++ v1.26.12 - C++17 JSON library - Core Module
// 
// Configuration:
//   - Default (undefined): insertion-ordered object map (ObjectMapT).
//     Object keys keep their insertion order, so parse -> serialize round-trips
//     (JSON, YAML, INI, ...) preserve the original key order.
//   - Define ASVJSON_USE_ORDERED_MAP before including header instead for:
//     * Sorted key order in serialized output (std::map)
//     * Transparent lookup with std::string_view, const char*, std::string
// 
// Features:
//   - JSON parsing/serialization with comments support
//   - JSON Pointer (RFC 6901)
//   - JSON Patch (RFC 6902) and JSON Merge Patch (RFC 7396)
//   - Base64 binary data encoding
//   - DateTime with milliseconds
//   - Nested key access (e.g., "user.address.city")
// 
// Architecture:
//   - Header-only library, C++17 standard
//   - unique_ptr for internal containers (obj/arr) and factory methods
//   - Factory methods return std::unique_ptr - automatic lifetime management
//
// Include individual format headers for MessagePack, BSON, TOON, TRON, GOON, XML, SVG, YAML, CSV, TOML.
//
// Important: string_view lifetime
//   - getStringView() returns string_view valid only until next parse() or destruction
//   - Do NOT store returned string_view for long-term use
//
// Security features:
//   - OOB protection in string parsing
//   - DateTime digit validation
//   - BSON array index limit (10M)
//   - Duplicate key handling
//   - Move constructor nulling
#ifndef ASVJSON_CORE_H
#define ASVJSON_CORE_H

#if __cplusplus < 201703L
#error "asvJSON++ requires C++17 or later"
#endif

#include <string>
#include <string_view>
#include <vector>
#include <map>
#include <unordered_map>
#include <unordered_set>
#include <memory>
#include <functional>
#include <utility>
#include <cstring>
#include <cstdint>
#include <stdexcept>
#include <cctype>
#include <ctime>
#include <cmath>
#include <limits>
#include <cerrno>
#include <cstdlib>
#include <algorithm>
#include <sstream>
#include <fstream>
#include <cstdio>
#include <atomic>
#include <mutex>
#include <charconv>

#include "detail/common.hpp"
#ifdef _WIN32
namespace asvJSONInternal {
inline bool gmtimeSafe(std::tm* tm, const int64_t* t) { time_t tt = static_cast<time_t>(*t); return gmtime_s(tm, &tt) == 0; }
inline void localtimeSafe(std::tm* tm, const int64_t* t) { time_t tt = static_cast<time_t>(*t); localtime_s(tm, &tt); }
} // namespace asvJSONInternal
#define asvjson_timegm _mkgmtime
#else
namespace asvJSONInternal {
inline bool gmtimeSafe(std::tm* tm, const int64_t* t) { time_t tt = static_cast<time_t>(*t); return gmtime_r(&tt, tm) != nullptr; }
inline void localtimeSafe(std::tm* tm, const int64_t* t) { time_t tt = static_cast<time_t>(*t); localtime_r(&tt, tm); }
} // namespace asvJSONInternal
#define asvjson_timegm timegm
#endif

namespace asvJSONInternal {

// asvJSONError class
// Defined BEFORE the detail headers so those helpers can throw it too (the XML
// escaper rejects the characters XML 1.0 cannot represent).
class asvJSONError : public std::runtime_error {
public:
	explicit asvJSONError(const std::string& msg) : std::runtime_error(msg) {}
	explicit asvJSONError(const char* msg) : std::runtime_error(msg) {}
};

} // namespace asvJSONInternal

#include "detail/utf8.hpp"
#include "detail/escape.hpp"
#include "detail/base64.hpp"
#include "detail/datetime.hpp"

namespace asvJSONInternal {

// Object map type - default keeps key insertion order so parse->serialize round-trips
// preserve the original key order. Define ASVJSON_USE_ORDERED_MAP before including the
// header to use std::map instead (sorted, deterministic output).

// Insertion-ordered associative map for object children (default backing store).
// Keys are indexed by string_view into stable heap nodes; iteration follows insertion
// order. Update-in-place (operator[], insert_or_assign, it->second = ...) never moves
// an entry's position. Erase is O(1) amortized: the order_ entry is hole-punched and
// the key index gets a tombstone, so slot positions stay valid and no per-erase index
// rebuild is needed (a bulk compaction runs only once the holes rival the live count).
// Bulk removal from a public API (applyPatch/removeByPointer) therefore stays linear,
// not O(N^2) hash rebuilds.
template <typename Value>
class ObjectMapT {
public:
	using key_type = std::string;
	using mapped_type = std::unique_ptr<Value>;
	using value_type = std::pair<const std::string, mapped_type>;
	using size_type = std::size_t;

private:
	struct Node {
		value_type kv;
		explicit Node(const std::string& k, mapped_type&& v) : kv(k, std::move(v)) {}
		Node(std::string&& k, mapped_type&& v) : kv(std::move(k), std::move(v)) {}
		Node(const Node&) = delete;
		Node& operator=(const Node&) = delete;
	};

	// Flat open-addressing key index. Only one allocation per inserted key (the
	// order_ Node); the table itself grows geometrically (a handful of reallocs
	// per map). Tombstone deletion + lazy order_ compaction keep erase O(1)
	// amortized: slot `pos` values stay valid because erased order_ entries
	// become holes instead of shifting the vector.
	// Objects with <= kSmallObjectMax entries stay in linear-scan mode (no
	// table allocation), which eliminates table allocs for tiny maps common in
	// YAML/TOML metadata.
	static constexpr std::uint64_t kEmptyHash = 0;
	static constexpr std::uint64_t kTombHash = std::numeric_limits<std::uint64_t>::max();
	static constexpr std::size_t kInitCap = 8; // power of two
	static constexpr std::size_t kSmallObjectMax = 8;
	struct Slot {
		std::uint64_t hash;
		std::uint32_t pos;
		std::uint32_t keyLen;
		const char* keyData; // stable: points into the Node's const std::string
	};

	static std::uint64_t hashOf(std::string_view s) noexcept {
		std::uint64_t h = asvJSONInternal::SafeHash{}(s);
		h ^= h >> 33;
		h *= 0xff51afd7ed558ccdULL;
		h ^= h >> 33;
		h *= 0xc4ceb9fe1a85ec53ULL;
		h ^= h >> 33;
		if (h == kEmptyHash) return h + 1;
		if (h == kTombHash) return h - 1;
		return h;
	}

	std::vector<std::unique_ptr<Node>> order_;
	std::vector<Slot> slots_;
	std::size_t used_ = 0; // non-empty slots (live + tombstones)
	std::size_t live_ = 0; // live entries == order_ entries that are not holes
	std::size_t firstLive_ = 0; // smallest live index in order_ (== order_.size() when empty)

	static std::size_t nextPow2(std::size_t n) noexcept {
		if (n < kInitCap) n = kInitCap;
		n--;
		n |= n >> 1; n |= n >> 2; n |= n >> 4; n |= n >> 8; n |= n >> 16; n |= n >> 32;
		n++;
		return n;
	}

public:
	class iterator {
	public:
		using VecIt = typename std::vector<std::unique_ptr<Node>>::iterator;
		using iterator_category = std::forward_iterator_tag;
		using value_type = typename ObjectMapT::value_type;
		using difference_type = std::ptrdiff_t;
		using pointer = value_type*;
		using reference = value_type&;

		iterator() = default;
		iterator(VecIt it, VecIt endIt) : it_(it), end_(endIt) { skipHoles(); }

		reference operator*() const { return (**it_).kv; }
		pointer operator->() const { return &(**it_).kv; }
		iterator& operator++() { ++it_; skipHoles(); return *this; }
		iterator operator++(int) { iterator t(*this); ++(*this); return t; }
		bool operator==(const iterator& o) const { return it_ == o.it_; }
		bool operator!=(const iterator& o) const { return it_ != o.it_; }

		friend class ObjectMapT;
		friend class const_iterator;
	private:
		// Invariant: unless it_ == end_, the entry is live (never a hole).
		void skipHoles() { while (it_ != end_ && !*it_) ++it_; }
		VecIt it_;
		VecIt end_;
	};

	class const_iterator {
	public:
		using VecIt = typename std::vector<std::unique_ptr<Node>>::const_iterator;
		using iterator_category = std::forward_iterator_tag;
		using value_type = const typename ObjectMapT::value_type;
		using difference_type = std::ptrdiff_t;
		using pointer = const value_type*;
		using reference = const value_type&;

		const_iterator() = default;
		const_iterator(VecIt it, VecIt endIt) : it_(it), end_(endIt) { skipHoles(); }
		const_iterator(const iterator& it) : it_(it.it_), end_(it.end_) {}

		reference operator*() const { return (**it_).kv; }
		pointer operator->() const { return &(**it_).kv; }
		const_iterator& operator++() { ++it_; skipHoles(); return *this; }
		const_iterator operator++(int) { const_iterator t(*this); ++(*this); return t; }
		bool operator==(const const_iterator& o) const { return it_ == o.it_; }
		bool operator!=(const const_iterator& o) const { return it_ != o.it_; }

		friend class ObjectMapT;
	private:
		// Invariant: unless it_ == end_, the entry is live (never a hole).
		void skipHoles() { while (it_ != end_ && !*it_) ++it_; }
		VecIt it_;
		VecIt end_;
	};

	ObjectMapT() = default;
	ObjectMapT(ObjectMapT&&) = default;
	ObjectMapT& operator=(ObjectMapT&&) = default;
	ObjectMapT(const ObjectMapT&) = delete;
	ObjectMapT& operator=(const ObjectMapT&) = delete;

	iterator begin() noexcept { return iterator(order_.begin() + static_cast<std::ptrdiff_t>(firstLive_), order_.end()); }
	iterator end() noexcept { return iterator(order_.end(), order_.end()); }
	const_iterator begin() const noexcept { return const_iterator(order_.begin() + static_cast<std::ptrdiff_t>(firstLive_), order_.end()); }
	const_iterator end() const noexcept { return const_iterator(order_.end(), order_.end()); }

	size_type size() const noexcept { return live_; }
	bool empty() const noexcept { return live_ == 0; }
	void reserve(size_type n) { order_.reserve(n); }
	void clear() { order_.clear(); slots_.clear(); used_ = 0; live_ = 0; firstLive_ = 0; }

	iterator find(const std::string& k) { return findImpl(std::string_view(k)); }
	iterator find(std::string_view k) { return findImpl(k); }
	iterator find(const char* k) { return findImpl(std::string_view(k)); }
	const_iterator find(const std::string& k) const { return findImpl(std::string_view(k)); }
	const_iterator find(std::string_view k) const { return findImpl(k); }
	const_iterator find(const char* k) const { return findImpl(std::string_view(k)); }

	mapped_type& operator[](const std::string& k) { return atImpl(k); }
	mapped_type& operator[](std::string_view k) { return atImpl(k); }
	mapped_type& operator[](const char* k) { return atImpl(std::string_view(k)); }

	void emplace(const std::string& k, mapped_type&& v) { insertNew(k, std::move(v)); }
	void emplace(std::string&& k, mapped_type&& v) { insertNew(std::move(k), std::move(v)); }

	void insert_or_assign(const std::string& k, mapped_type&& v) {
		auto p = findPosOf(k);
		if (p != npos) { order_[p]->kv.second = std::move(v); return; }
		insertNew(k, std::move(v));
	}
	void insert_or_assign(std::string_view k, mapped_type&& v) {
		auto p = findPosOf(k);
		if (p != npos) { order_[p]->kv.second = std::move(v); return; }
		insertNew(std::string(k), std::move(v));
	}
	// Move-in variant: one hash lookup, then either replace in place or insert.
	// Returns true when a new entry was inserted (callers count new members).
	bool insert_or_assign(std::string&& k, mapped_type&& v) {
		auto p = findPosOf(std::string_view(k));
		if (p != npos) { order_[p]->kv.second = std::move(v); return false; }
		insertNew(std::move(k), std::move(v));
		return true;
	}

	size_type count(const std::string& k) const { return findPosOf(k) == npos ? 0 : 1; }
	size_type count(std::string_view k) const { return findPosOf(k) == npos ? 0 : 1; }
	size_type count(const char* k) const { return findPosOf(k) == npos ? 0 : 1; }

	iterator erase(iterator pos) {
		const std::size_t p = static_cast<std::size_t>(pos.it_ - order_.begin());
		// Next live element BEFORE mutating (the ++ walks an existing hole run;
		// each hole run is walked at most once per erased node, so amortized O(1)).
		iterator nxt = pos;
		++nxt;
		const bool hadNext = (nxt.it_ != order_.end());
		const std::size_t nextOld = hadNext ? static_cast<std::size_t>(nxt.it_ - order_.begin()) : npos;
		const bool compact = needCompactAfterErase();
		std::size_t rank = npos; // live entries before p == new index of nextOld after compaction
		if (compact && hadNext) {
			rank = 0;
			for (std::size_t i = 0; i < p; i++) if (order_[i]) rank++;
		}
		eraseAt(p, compact);
		if (!hadNext) return end();
		if (compact) {
			iterator it = begin();
			for (std::size_t i = 0; i < rank; i++) ++it;
			return it;
		}
		return iterator(order_.begin() + static_cast<std::ptrdiff_t>(nextOld), order_.end());
	}
	size_type erase(const std::string& k) {
		auto p = findPosOf(k);
		if (p == npos) return 0;
		eraseAt(p, needCompactAfterErase());
		return 1;
	}

private:
	static constexpr std::size_t npos = std::numeric_limits<std::size_t>::max();

	// Locate key k: returns its position in order_ or npos. Objects below the
	// small-object threshold are scanned linearly (no table); larger ones use
	// the flat open-addressing slots_ table.
	std::size_t findPosOf(std::string_view k) const {
		if (!slots_.empty()) {
			const std::uint64_t h = hashOf(k);
			const std::size_t mask = slots_.size() - 1;
			const std::size_t klen = k.size();
			std::size_t i = static_cast<std::size_t>(h) & mask;
			for (;;) {
				const Slot& e = slots_[i];
				if (e.hash == kEmptyHash) return npos;
				if (e.hash == h && e.keyLen == klen &&
					(klen == 0 || std::memcmp(e.keyData, k.data(), klen) == 0)) return e.pos;
				i = (i + 1) & mask;
			}
		}
		for (std::size_t i = 0; i < order_.size(); i++) {
			if (order_[i] && order_[i]->kv.first == k) return i;
		}
		return npos;
	}

	// First free (empty or tombstone) slot for a new key. Caller has already
	// verified the key is absent. Load is kept below 0.7, so this always finds
	// a slot.
	std::size_t insertSlotFor(std::uint64_t h) const {
		const std::size_t mask = slots_.size() - 1;
		std::size_t i = static_cast<std::size_t>(h) & mask;
		for (;;) {
			const Slot& e = slots_[i];
			if (e.hash != kEmptyHash && e.hash != kTombHash) { i = (i + 1) & mask; continue; }
			return i;
		}
	}

	void growIfNeeded() {
		if (slots_.empty()) {
			if (order_.size() >= kSmallObjectMax) rebuildIndex(); // materialize existing nodes
			return;
		}
		if ((used_ + 1) * 10 > slots_.size() * 7) {
			std::vector<Slot> next(slots_.size() * 2);
			const std::size_t mask2 = next.size() - 1;
			std::size_t n = 0;
			for (const Slot& e : slots_) {
				if (e.hash == kEmptyHash || e.hash == kTombHash) continue;
				std::size_t j = static_cast<std::size_t>(e.hash) & mask2;
				while (next[j].hash != kEmptyHash) j = (j + 1) & mask2;
				next[j] = e;
				n++;
			}
			slots_ = std::move(next);
			used_ = n;
		}
	}

	void rebuildIndex() {
		const std::size_t cap = nextPow2(order_.size() * 2);
		slots_.assign(cap, Slot{kEmptyHash, 0, 0, nullptr});
		std::size_t n = 0;
		for (std::size_t i = 0; i < order_.size(); i++) {
			if (!order_[i]) continue; // hole (erased entry awaiting compaction)
			const std::string& kk = order_[i]->kv.first;
			const std::uint64_t h = hashOf(std::string_view(kk));
			std::size_t j = static_cast<std::size_t>(h) & (cap - 1);
			while (slots_[j].hash != kEmptyHash) j = (j + 1) & (cap - 1);
			slots_[j] = Slot{h, static_cast<std::uint32_t>(i),
				static_cast<std::uint32_t>(kk.size()), kk.data()};
			n++;
		}
		used_ = n;
	}

	iterator findImpl(std::string_view k) {
		auto p = findPosOf(k);
		if (p == npos) return end();
		return iterator(order_.begin() + static_cast<std::ptrdiff_t>(p), order_.end());
	}
	const_iterator findImpl(std::string_view k) const {
		auto p = findPosOf(k);
		if (p == npos) return end();
		return const_iterator(order_.begin() + static_cast<std::ptrdiff_t>(p), order_.end());
	}

	template <typename K>
	void insertNew(K&& k, mapped_type&& v) {
		std::string_view look(std::forward<K>(k));
		if (findPosOf(look) != npos) return; // duplicate key: keep existing (std semantics)
		const std::uint64_t h = hashOf(look);
		if (slots_.empty() && order_.size() >= kSmallObjectMax) rebuildIndex(); // materialize existing
		auto node = std::make_unique<Node>(std::forward<K>(k), std::move(v));
		const std::size_t pos = order_.size();
		order_.push_back(std::move(node));
		if (live_ == 0) firstLive_ = pos;
		live_++;
		if (slots_.empty()) return; // still small-object mode: no table yet
		growIfNeeded(); // may rehash; slot target recomputed below
		const std::size_t slot = insertSlotFor(h);
		const std::string& kk = order_.back()->kv.first;
		const bool wasEmpty = (slots_[slot].hash == kEmptyHash);
		slots_[slot] = Slot{h, static_cast<std::uint32_t>(pos),
			static_cast<std::uint32_t>(kk.size()), kk.data()};
		if (wasEmpty) used_++;
	}

	mapped_type& atImpl(std::string_view k) {
		auto p = findPosOf(k);
		if (p != npos) return order_[p]->kv.second;
		insertNew(std::string(k), nullptr);
		return order_.back()->kv.second;
	}

	// Compaction fires when the holes would rival the live entries, keeping
	// order_.size() <= 2*live_ + O(1); the cost is charged across the erases
	// that created the holes, so erase stays O(1) amortized.
	bool needCompactAfterErase() const noexcept {
		return order_.size() - 1 >= 2 * (live_ - 1) + kSmallObjectMax;
	}

	void compactHoles() {
		std::vector<std::unique_ptr<Node>> live;
		live.reserve(live_);
		for (auto& n : order_) if (n) live.push_back(std::move(n));
		order_ = std::move(live);
		firstLive_ = 0;
		if (!slots_.empty()) rebuildIndex();
	}

	void eraseAt(std::size_t pos, bool compact) {
		// Tombstone the key slot (O(1) probe) and hole-punch order_ instead of
		// shifting the vector: every slot's `pos` stays valid, so no per-erase
		// index rebuild. rebuildIndex() here would make N single erases O(N^2)
		// - an attacker-supplied RFC 6902 patch with N "remove" ops against a
		// wide object is exactly that pattern (applyPatch -> removeByPointer).
		if (!slots_.empty()) {
			const std::string& kk = order_[pos]->kv.first;
			const std::uint64_t h = hashOf(std::string_view(kk));
			const std::size_t mask = slots_.size() - 1;
			std::size_t i = static_cast<std::size_t>(h) & mask;
			for (;;) {
				const Slot& e = slots_[i];
				if (e.hash == kEmptyHash) break; // slot must exist; leave it to compact()
				if (e.hash == h && e.pos == static_cast<std::uint32_t>(pos)) {
					slots_[i] = Slot{kTombHash, 0, 0, nullptr};
					break;
				}
				i = (i + 1) & mask;
			}
		}
		order_[pos].reset();
		live_--;
		if (firstLive_ == pos) {
			while (firstLive_ < order_.size() && !order_[firstLive_]) firstLive_++;
		}
		if (compact) compactHoles();
	}
};

struct JsonProxy; // forward declaration for operator[] chaining

// A comment attached to a node, stored WITHOUT its syntax markers.
// `text` holds the comment body exactly as written between the delimiters:
// for a line comment, everything after the marker up to end-of-line (leading
// whitespace after the marker preserved); for a block comment, everything
// between `/*` and `*/` (internal newlines kept). Each serializer wraps the
// body in its own marker syntax (`//`, `#`, `;`, `/* */`, `<!-- -->`).
// Comments are round-trip metadata: never consulted by value semantics.
struct Comment {
	std::string text;
	bool block = false;  // true for /* ... */ form (safe to append after)
};

struct Comments {
	std::vector<Comment> leading;   // whole-line comments above this node/entry
	std::vector<Comment> trailing;  // same-line comment(s) after the value
	std::vector<Comment> closing;   // comments just before the container closer
	std::vector<Comment> footing;   // trailing comments after the whole document (root only)
};

// True when a comment must be (or already is) emitted in LINE form. A block
// comment whose text contains "*/" would terminate itself early, and one whose
// text contains "/*" opens a nested comment in the RON-family scanners (the
// parser counts nesting and then reports "unterminated block comment") - so
// every encoder with native block syntax (JSON5/RON/ADE) degrades such texts
// to line comment(s); emitting `/*a*/b*/` verbatim produced a document that
// the format's own parser rejected (encoder/decoder self-consistency rule).
inline bool commentLineForm(const Comment& c) noexcept {
	return !c.block || c.text.find("*/") != std::string::npos || c.text.find("/*") != std::string::npos;
}

// True when a trailing comment's final line is a line comment (not ending
// `*/`), meaning any separator/closer on the next line would be swallowed
// and a line break must follow. A block comment degraded to line form by
// commentLineForm counts as a line comment here.
inline bool commentNeedsEol(const Comment& c) noexcept { return commentLineForm(c); }

// Emit a list of comments as own-line entries with the given line-marker
// prefix ('//', '#', ';'). Block comments are split into lines.
inline void emitCommentLines(std::string& out, const std::vector<Comment>& list, const char* lineMarker) {
	for (const auto& c : list) {
		if (c.block) {
			size_t pos = 0;
			bool first = true;
			while (pos <= c.text.size()) {
				size_t nl = c.text.find('\n', pos);
				std::string_view line(c.text.data() + pos, nl == std::string_view::npos ? c.text.size() - pos : nl - pos);
				size_t b = 0, e = line.size();
				while (b < e && (line[b] == ' ' || line[b] == '\t' || line[b] == '\r')) ++b;
				while (e > b && (line[e - 1] == ' ' || line[e - 1] == '\t' || line[e - 1] == '\r')) --e;
				if (e > b) {
					if (!first) out += '\n';
					first = false;
					out += lineMarker;
					// NO cosmetic space after the marker: the YAML collector
					// keeps everything after '#' verbatim, so `# text` would
					// read back as " text" (a spurious leading space grew into
					// the comment text on every round).
					out.append(line.data() + b, e - b);
				}
				if (nl == std::string_view::npos) break;
				pos = nl + 1;
			}
			out += '\n';
		} else {
			// Split LINE-form texts on LF too: the raw API can store multi-line
			// comment text, and "marker + text + LF" emitted the continuation
			// lines BARE - the YAML collector re-read them as content lines and
			// the document died with "Expected ':'" (probe sw144, root footing
			// "multi\n\nblank line"). A lone CR stays content (the YAML model
			// treats CR as data, wave 89), and the empty-fragment form "#\n"
			// reads back as an empty comment - both stable.
			size_t pos = 0;
			for (;;) {
				size_t nl = c.text.find('\n', pos);
				out += lineMarker;
				if (nl == std::string_view::npos) { out += c.text.substr(pos); out += '\n'; break; }
				out.append(c.text, pos, nl - pos);
				out += '\n';
				pos = nl + 1;
			}
		}
	}
}

struct asvJSONValue {
	static constexpr size_t MAX_NESTING_DEPTH = 48;
	static constexpr size_t MAX_STRING_LEN = 10 * 1024 * 1024;
	// The XML-family encoder (detail/escape.hpp, included before this struct)
	// caps element/attribute names with its own constant; keep them in step.
	static_assert(MAX_STRING_LEN == asvJSONInternal::XML_MAX_NAME_LEN,
	              "XML_MAX_NAME_LEN must mirror MAX_STRING_LEN");
	static constexpr size_t MAX_ARRAY_SIZE = 1000000;
	static constexpr size_t MAX_OBJECT_SIZE = 1000000;
	static constexpr size_t MAX_CLONE_NODES = 100000000; // guard against memory exhaustion on huge trees
	static constexpr int MAX_DOUBLE_SIG_DIGITS = 17; // DBL_DECIMAL_DIG

	static bool checkStringLen(size_t len) noexcept { return len <= MAX_STRING_LEN; }

// Significant mantissa digits of a decimal literal: everything after the
// optional sign up to 'e'/'E', ignoring the '.' and leading zeros. The
// inline parser uses this to decide whether a double literal round-trips
// exactly (<= 17 digits, DBL_DECIMAL_DIG) or must be kept as a raw_number
// STRING. Counting the EXPONENT digits was wrong: DBL_MAX's shortest repr
// "1.7976931348623157e+308" has 17 mantissa digits + 3 exponent digits = 20,
// so every exactly-representable 17-digit double degraded to STRING and its
// type never survived a parse round-trip. Leading zeros were wrong the other
// way ("0.000123" counted 6).
static size_t countSigDigits(const char* buf, size_t numLen) noexcept {
	size_t i = 0;
	while (i < numLen && (buf[i] == '-' || buf[i] == '+')) i++;
	size_t n = 0;            // mantissa digits seen so far
	size_t first = 0;        // index (in digit stream) of the first nonzero digit
	size_t last = 0;         // index of the last nonzero digit
	bool any = false;
	for (; i < numLen && buf[i] != 'e' && buf[i] != 'E'; i++) {
		char c = buf[i];
		if (c < '0' || c > '9') continue;   // '.' and anything else are not digits
		if (c != '0') { if (!any) first = n; last = n; any = true; }
		n++;
	}
	return any ? (last - first + 1) : 1;    // "0", "0.0", "0e9" -> one significant digit
}
	static bool checkArraySize(size_t n) noexcept { return n <= MAX_ARRAY_SIZE; }
	static bool checkObjectSize(size_t n) noexcept { return n <= MAX_OBJECT_SIZE; }
	static bool checkNestingDepth(int depth) noexcept { return depth <= static_cast<int>(MAX_NESTING_DEPTH); }

    enum Type { NULL_VAL, STRING, OBJECT, ARRAY, INT, BOOL_VAL, DOUBLE, DATETIME, BINARY, OBJECTID, REGEX, TIMESTAMP, EXTENSION, CUSTOM_TAG };
	Type type = NULL_VAL;

	int8_t ext_type = 0;
	bool flag = false;
	bool is_float32 = false;
	bool raw_number = false;   // true when value is a string holding an exact numeric literal
	bool yaml_set = false;     // YAML !!set marker for OBJECT values (round-trips as {"$set":[...]})

#ifdef ASVJSON_USE_ORDERED_MAP
	using ObjectMap = std::map<std::string, std::unique_ptr<asvJSONValue>, asvJSONInternal::StringViewLess>;
#else
	using ObjectMap = asvJSONInternal::ObjectMapT<asvJSONValue>;
#endif
	std::unique_ptr<ObjectMap> obj;
	std::unique_ptr<std::vector<std::unique_ptr<asvJSONValue>>> arr;

	// Scalar payload. INT -> num, DOUBLE -> dbl, DATETIME/TIMESTAMP -> timestamp.
	// Only one member is active (selected by type); all three are 8 bytes.
	union {
		int64_t num;
		double dbl;
		int64_t timestamp;
	};

	std::string str_data;
	std::vector<uint8_t> bin_data;
	std::unique_ptr<asvJSONValue> custom_value;  // value of a CUSTOM_TAG (name kept in str_data)
	int datetime_ms = 0;
	int tz_offset_min = 0;  // DATETIME display offset in minutes from UTC (0 = Z)
	std::unique_ptr<Comments> comments;           // comment metadata (round-trip only)

	asvJSONValue() : type(NULL_VAL), ext_type(0), flag(false), is_float32(false), raw_number(false), yaml_set(false), obj(), arr(), num(0), datetime_ms(0), tz_offset_min(0) {}
	~asvJSONValue() { destroy(); }

	asvJSONValue(const asvJSONValue&) = delete;
	asvJSONValue& operator=(const asvJSONValue&) = delete;

	static void copyScalar(asvJSONValue& dst, const asvJSONValue& src) noexcept {
		std::memcpy(&dst.num, &src.num, sizeof(dst.num));
	}

	asvJSONValue(asvJSONValue&& other) noexcept : type(NULL_VAL) {
		type = other.type;
		ext_type = other.ext_type;
		flag = other.flag;
		is_float32 = other.is_float32;
		raw_number = other.raw_number;
		yaml_set = other.yaml_set;
		obj = std::move(other.obj);
		arr = std::move(other.arr);
		copyScalar(*this, other);
		str_data = std::move(other.str_data);
		bin_data = std::move(other.bin_data);
		custom_value = std::move(other.custom_value);
		datetime_ms = other.datetime_ms;
		tz_offset_min = other.tz_offset_min;
		comments = std::move(other.comments);
		other.type = NULL_VAL;
		other.datetime_ms = 0;
		other.tz_offset_min = 0;
		other.is_float32 = false;
		other.ext_type = 0;
		other.raw_number = false;
		other.yaml_set = false;
	}

	asvJSONValue& operator=(asvJSONValue&& other) noexcept {
		if (this != &other) {
			destroy();
			type = other.type;
			ext_type = other.ext_type;
			flag = other.flag;
			is_float32 = other.is_float32;
			raw_number = other.raw_number;
			yaml_set = other.yaml_set;
			obj = std::move(other.obj);
			arr = std::move(other.arr);
			copyScalar(*this, other);
			str_data = std::move(other.str_data);
			bin_data = std::move(other.bin_data);
			custom_value = std::move(other.custom_value);
			datetime_ms = other.datetime_ms;
			tz_offset_min = other.tz_offset_min;
			comments = std::move(other.comments);
			other.type = NULL_VAL;
			other.datetime_ms = 0;
			other.tz_offset_min = 0;
			other.is_float32 = false;
			other.ext_type = 0;
			other.raw_number = false;
			other.yaml_set = false;
		}
		return *this;
	}

	void destroy() noexcept {
		str_data.clear();
		bin_data.clear();
		comments.reset();
		if (obj || arr || custom_value) {
			// Iterative teardown: trees built programmatically can nest far
			// deeper than any parser accepts (parsers cap at MAX_NESTING_DEPTH,
			// direct tree building does not), and the recursive destruction of
			// that chain overflows the stack. Move every child into a work
			// stack first so each asvJSONValue dies with EMPTY containers.
			try {
				std::vector<std::unique_ptr<asvJSONValue>> work;
				auto pump = [&](asvJSONValue* node) {
					if (node->obj) {
						for (auto it = node->obj->begin(); it != node->obj->end(); ++it)
							if (it->second) work.push_back(std::move(it->second));
					}
					if (node->arr) {
						for (auto& e : *node->arr)
							if (e) work.push_back(std::move(e));
					}
					if (node->custom_value) work.push_back(std::move(node->custom_value));
				};
				pump(this);
				obj.reset();
				arr.reset();
				custom_value.reset();
				while (!work.empty()) {
					auto v = std::move(work.back());
					work.pop_back();
					if (v->obj || v->arr || v->custom_value) {
						pump(v.get());
						// Drop the (now drained) container OBJECTS here: the
						// map/vector still holds the moved-from null slots, and
						// if they survived, v's own destroy() at the end of the
						// iteration would re-pump those nulls into `work`, and
						// the popped null would be dereferenced.
						v->obj.reset();
						v->arr.reset();
						v->custom_value.reset();
					}
				}
			} catch (...) {
				// The work stack could not allocate (OOM): fall back to the
				// plain recursive teardown, same as before.
				obj.reset();
				arr.reset();
				custom_value.reset();
			}
		}
		type = NULL_VAL;
		datetime_ms = 0;
	}

	[[nodiscard]] static std::unique_ptr<asvJSONValue> makeString(const char* s, size_t len) {
		if (!asvJSONValue::checkStringLen(len)) return nullptr;
		if (len > 0 && !s) return nullptr; // guard against null pointer dereference
		auto v = std::unique_ptr<asvJSONValue>(new(std::nothrow) asvJSONValue());
		if (!v) return nullptr;
		v->type = STRING;
		try { v->str_data.assign(s, len); } catch (...) { return nullptr; }
		return v;
	}

	[[nodiscard]] static std::unique_ptr<asvJSONValue> makeStringView(std::string_view sv) {
		return makeString(sv.data(), sv.size());
	}

	[[nodiscard]] static std::unique_ptr<asvJSONValue> makeString(std::string&& s) {
		if (!asvJSONValue::checkStringLen(s.size())) return nullptr;
		auto v = std::unique_ptr<asvJSONValue>(new(std::nothrow) asvJSONValue());
		if (!v) return nullptr;
		v->type = STRING;
		v->str_data = std::move(s);
		return v;
	}

	[[nodiscard]] static std::unique_ptr<asvJSONValue> makeObject() {
		auto v = std::unique_ptr<asvJSONValue>(new(std::nothrow) asvJSONValue());
		if (!v) return nullptr;
		v->type = OBJECT;
		try { v->obj.reset(new ObjectMap()); } catch (...) { return nullptr; }
		return v;
	}

	[[nodiscard]] static std::unique_ptr<asvJSONValue> makeArray() {
		auto v = std::unique_ptr<asvJSONValue>(new(std::nothrow) asvJSONValue());
		if (!v) return nullptr;
		v->type = ARRAY;
		try { v->arr.reset(new std::vector<std::unique_ptr<asvJSONValue>>()); } catch (...) { return nullptr; }
		return v;
	}

	[[nodiscard]] static std::unique_ptr<asvJSONValue> makeInt(int64_t n) {
		auto v = std::unique_ptr<asvJSONValue>(new(std::nothrow) asvJSONValue());
		if (!v) return nullptr;
		v->type = INT;
		v->num = n;
		v->is_float32 = false;
		v->ext_type = 0;
		return v;
	}

	[[nodiscard]] static std::unique_ptr<asvJSONValue> makeBool(bool b) {
		auto v = std::unique_ptr<asvJSONValue>(new(std::nothrow) asvJSONValue());
		if (!v) return nullptr;
		v->type = BOOL_VAL;
		v->flag = b;
		v->is_float32 = false;
		v->ext_type = 0;
		return v;
	}

	[[nodiscard]] static std::unique_ptr<asvJSONValue> makeDouble(double d) {
		auto v = std::unique_ptr<asvJSONValue>(new(std::nothrow) asvJSONValue());
		if (!v) return nullptr;
		v->type = DOUBLE;
		v->dbl = d;
		v->is_float32 = false;
		return v;
	}

	[[nodiscard]] static std::unique_ptr<asvJSONValue> makeNull() {
		auto v = std::unique_ptr<asvJSONValue>(new(std::nothrow) asvJSONValue());
		if (!v) return nullptr;
		v->type = NULL_VAL;
		return v;
	}

	[[nodiscard]] static std::unique_ptr<asvJSONValue> makeDateTime(time_t ts, int ms = 0, int tzOffsetMin = 0) {
		auto v = std::unique_ptr<asvJSONValue>(new(std::nothrow) asvJSONValue());
		if (!v) return nullptr;
		v->type = DATETIME;
		v->timestamp = ts + (ms / 1000);
		v->datetime_ms = static_cast<int>(ms % 1000);
		if (v->datetime_ms < 0) { v->datetime_ms += 1000; v->timestamp--; }
		v->tz_offset_min = tzOffsetMin;
		return v;
	}

	[[nodiscard]] static std::unique_ptr<asvJSONValue> makeBinary(const uint8_t* data, size_t len) {
		if (!asvJSONValue::checkStringLen(len) || (len > 0 && data == nullptr)) return nullptr;
		auto v = std::unique_ptr<asvJSONValue>(new(std::nothrow) asvJSONValue());
		if (!v) return nullptr;
		v->type = BINARY;
		try { if (len > 0) v->bin_data.assign(data, data + len); } catch (...) { return nullptr; }
		return v;
	}

	[[nodiscard]] static std::unique_ptr<asvJSONValue> makeExtension(int8_t extType, const uint8_t* data, size_t len) {
		if (!asvJSONValue::checkStringLen(len) || (!data && len > 0)) return nullptr;
		auto v = std::unique_ptr<asvJSONValue>(new(std::nothrow) asvJSONValue());
		if (!v) return nullptr;
		v->type = EXTENSION;
		v->ext_type = extType;
		try { if (len > 0) v->bin_data.assign(data, data + len); } catch (...) { return nullptr; }
		return v;
	}

	[[nodiscard]] static std::unique_ptr<asvJSONValue> makeObjectId(std::string_view oid) {
		if (oid.size() != 12) return nullptr;
		auto v = std::unique_ptr<asvJSONValue>(new(std::nothrow) asvJSONValue());
		if (!v) return nullptr;
		v->type = OBJECTID;
		try { v->str_data.assign(oid.data(), oid.size()); } catch (...) { return nullptr; }
		return v;
	}

	[[nodiscard]] static std::unique_ptr<asvJSONValue> makeTimestamp(int64_t ts) {
		auto v = std::unique_ptr<asvJSONValue>(new(std::nothrow) asvJSONValue());
		if (!v) return nullptr;
		v->type = TIMESTAMP;
		v->num = ts;
		return v;
	}

	[[nodiscard]] static std::unique_ptr<asvJSONValue> makeRegex(const char* pattern, const char* options) {
		if (!pattern) return nullptr;
		size_t patLen = strlen(pattern);
		if (patLen == 0) return nullptr;
		size_t optLen = options ? strlen(options) : 0;
		if (!asvJSONValue::checkStringLen(patLen) || !asvJSONValue::checkStringLen(optLen) || patLen + optLen > MAX_STRING_LEN - 2) return nullptr;
		auto v = std::unique_ptr<asvJSONValue>(new(std::nothrow) asvJSONValue());
		if (!v) return nullptr;
		v->type = REGEX;
		try {
			v->str_data.reserve(patLen + optLen + 1);
			v->str_data.append(pattern, patLen);
			v->str_data.push_back('\0');
			if (optLen > 0) v->str_data.append(options, optLen);
		} catch (...) { return nullptr; }
		return v;
	}

	[[nodiscard]] asvJSONValue* get(std::string_view key) const {
		if (type != OBJECT || !obj) return nullptr;
		auto it = mapFind(*obj, key);
		return (it != obj->end()) ? it->second.get() : nullptr;
	}

	[[nodiscard]] asvJSONValue* get(size_t idx) const {
		if (type != ARRAY || !arr || idx >= arr->size()) return nullptr;
		return (*arr)[idx].get();
	}

	const asvJSONValue* getConst(std::string_view key) const {
		if (type != OBJECT || !obj) return nullptr;
		auto it = mapFind(*obj, key);
		return (it != obj->end()) ? it->second.get() : nullptr;
	}

	const asvJSONValue* getConst(size_t idx) const {
		if (type != ARRAY || !arr || idx >= arr->size()) return nullptr;
		return (*arr)[idx].get();
	}

	size_t size() const {
		if (type == ARRAY && arr) return arr->size();
		if (type == OBJECT && obj) return obj->size();
		return 0;
	}

	[[nodiscard]] bool hasKey(std::string_view key) const {
		return type == OBJECT && obj && mapCount(*obj, key) > 0;
	}

	static constexpr std::string_view typeToString(Type t) noexcept {
		switch (t) {
			case NULL_VAL: return "null";
			case STRING: return "string";
			case OBJECT: return "object";
			case ARRAY: return "array";
			case INT: return "int";
			case BOOL_VAL: return "bool";
			case DOUBLE: return "double";
			case DATETIME: return "datetime";
			case BINARY: return "binary";
			case OBJECTID: return "objectid";
			case REGEX: return "regex";
			case TIMESTAMP: return "timestamp";
			case EXTENSION: return "extension";
			case CUSTOM_TAG: return "custom_tag";
			default: return "unknown";
		}
	}

	[[nodiscard]] std::string_view getStringView() const noexcept {
		return type == STRING ? std::string_view(str_data) : std::string_view();
	}

	const char* getString() const noexcept { return type == STRING ? str_data.c_str() : ""; }
	size_t getStringLen() const noexcept { return type == STRING ? str_data.size() : 0; }
	[[nodiscard]] int64_t getInt() const noexcept { return type == INT ? num : 0; }
	[[nodiscard]] double getDouble() const noexcept { return type == DOUBLE ? dbl : 0.0; }
	[[nodiscard]] bool getBool() const noexcept { return type == BOOL_VAL ? flag : false; }
	time_t getDateTime() const noexcept { return type == DATETIME ? timestamp : 0; }
	[[nodiscard]] int getDateTimeMs() const noexcept { return type == DATETIME ? datetime_ms : 0; }

	std::vector<uint8_t> getBinary() const {
		if ((type != BINARY && type != EXTENSION) || bin_data.empty()) return {};
		return bin_data;
	}

	void serialize(std::string& out, bool allowNaNInfinity = false, int depth = 1) const;
	void serializePretty(std::string& out, int indent = 0, bool allowNaNInfinity = false) const;
	void toMessagePack(std::vector<uint8_t>& out, int depth = 0) const;
	void toCBOR(std::vector<uint8_t>& out, int depth = 0) const;
	void toBSON(std::vector<uint8_t>& out, int depth = 0) const;
	void toUBJSON(std::vector<uint8_t>& out) const;
	void toXML(std::string& out) const;
	void toXML(std::string& out, const std::string& name, int indent, int depth = 0) const;
	void toSVG(std::string& out) const;
	void toSVG(std::string& out, const std::string& name, int indent, int depth = 0) const;
	void toYAML(std::string& out, bool pretty = true) const;
	void toYAML(std::string& out, int indent, const std::string& key, bool isArrayItem, bool pretty) const;
	void toYAML(std::string& out, const YamlWriteOptions& opts) const;
	void toCSV(std::string& out) const;
	void toTOML(std::string& out, bool pretty = true) const;
	void toINI(std::string& out, bool pretty = true) const;
	void toRON(std::string& out, bool pretty = true) const;
	void toCpp(std::string& out, const CppWriteOptions& opts = {}) const;
	void toDotenv(std::string& out) const;
	void toBencode(std::string& out) const;
	void toJavaProp(std::string& out) const;
	void toPlist(std::string& out) const;

	[[nodiscard]] JsonProxy operator[](std::string_view key) noexcept;
	[[nodiscard]] JsonProxy operator[](size_t idx) noexcept;

	// Object iteration: for (auto& [key, val] : *value)
	[[nodiscard]] ObjectMap::iterator begin() noexcept { return obj ? obj->begin() : ObjectMap::iterator{}; }
	[[nodiscard]] ObjectMap::iterator end() noexcept { return obj ? obj->end() : ObjectMap::iterator{}; }
	[[nodiscard]] ObjectMap::const_iterator begin() const noexcept { return obj ? obj->begin() : ObjectMap::const_iterator{}; }
	[[nodiscard]] ObjectMap::const_iterator end() const noexcept { return obj ? obj->end() : ObjectMap::const_iterator{}; }

	// Array range adapter: for (auto& val : value.values())
	struct ArrayRange {
		using iterator = std::vector<std::unique_ptr<asvJSONValue>>::iterator;
		iterator b, e;
		[[nodiscard]] iterator begin() noexcept { return b; }
		[[nodiscard]] iterator end() noexcept { return e; }
	};
	[[nodiscard]] ArrayRange values() noexcept {
		if (type != ARRAY || !arr) return {{}, {}};
		return {arr->begin(), arr->end()};
	}

	// Mutation: insert or replace a key in an object
	bool emplace(std::string_view key, std::unique_ptr<asvJSONValue> val) {
		if (!val) return false;
		if (type != OBJECT) {
			type = OBJECT;
			if (!obj) { try { obj.reset(new ObjectMap()); } catch (...) { return false; } }
		}
		auto it = mapFind(*obj, key);
		if (it != obj->end()) { it->second = std::move(val); }
		else { obj->emplace(std::string(key), std::move(val)); }
		return true;
	}

	// Mutation: append a value to an array
	bool push(std::unique_ptr<asvJSONValue> val) {
		if (!val) return false;
		if (type != ARRAY) {
			type = ARRAY;
			if (!arr) { try { arr.reset(new std::vector<std::unique_ptr<asvJSONValue>>()); } catch (...) { return false; } }
		}
		arr->push_back(std::move(val));
		return true;
	}

	// Structural equality
	[[nodiscard]] friend bool operator==(const asvJSONValue& a, const asvJSONValue& b) noexcept;
	[[nodiscard]] friend bool operator!=(const asvJSONValue& a, const asvJSONValue& b) noexcept;
};

// Lightweight proxy for operator[] chaining (j["a"]["b"]["c"])
struct JsonProxy {
	asvJSONValue* ptr;
	explicit JsonProxy(asvJSONValue* p) noexcept : ptr(p) {}
	explicit JsonProxy(std::nullptr_t) noexcept : ptr(nullptr) {}

	[[nodiscard]] explicit operator bool() const noexcept { return ptr != nullptr; }
	[[nodiscard]] operator asvJSONValue*() const noexcept { return ptr; }

	[[nodiscard]] JsonProxy operator[](std::string_view key) const noexcept {
		return ptr ? JsonProxy(ptr->get(key)) : JsonProxy(nullptr);
	}
	[[nodiscard]] JsonProxy operator[](size_t idx) const noexcept {
		return ptr ? JsonProxy(ptr->get(idx)) : JsonProxy(nullptr);
	}

	[[nodiscard]] const char* getString() const noexcept { return ptr ? ptr->getString() : ""; }
	[[nodiscard]] std::string_view getStringView() const noexcept { return ptr ? ptr->getStringView() : std::string_view{}; }
	[[nodiscard]] int64_t getInt() const noexcept { return ptr ? ptr->getInt() : 0; }
	[[nodiscard]] double getDouble() const noexcept { return ptr ? ptr->getDouble() : 0.0; }
	[[nodiscard]] bool getBool() const noexcept { return ptr ? ptr->getBool() : false; }
	[[nodiscard]] bool isNull() const noexcept { return !ptr || ptr->type == asvJSONValue::NULL_VAL; }
	[[nodiscard]] asvJSONValue::Type type() const noexcept { return ptr ? ptr->type : asvJSONValue::NULL_VAL; }
	[[nodiscard]] size_t size() const noexcept { return ptr ? ptr->size() : 0; }
	[[nodiscard]] bool hasKey(std::string_view key) const noexcept { return ptr && ptr->hasKey(key); }

	// Object iteration: for (auto& [key, val] : doc["key"])
	[[nodiscard]] auto begin() noexcept { return ptr ? ptr->begin() : asvJSONValue::ObjectMap::iterator{}; }
	[[nodiscard]] auto end() noexcept { return ptr ? ptr->end() : asvJSONValue::ObjectMap::iterator{}; }
	[[nodiscard]] auto begin() const noexcept { return ptr ? ptr->begin() : asvJSONValue::ObjectMap::const_iterator{}; }
	[[nodiscard]] auto end() const noexcept { return ptr ? ptr->end() : asvJSONValue::ObjectMap::const_iterator{}; }

	// Array iteration: for (auto& val : doc["arr"].values())
	[[nodiscard]] auto values() noexcept { return ptr ? ptr->values() : asvJSONValue::ArrayRange{{}, {}}; }
};

// asvJSONValue operator[] (defined after JsonProxy is complete)
[[nodiscard]] inline JsonProxy asvJSONValue::operator[](std::string_view key) noexcept { return JsonProxy(get(key)); }
[[nodiscard]] inline JsonProxy asvJSONValue::operator[](size_t idx) noexcept { return JsonProxy(get(idx)); }

// JSON formatting helpers

inline int hexDigitValue(char c) {
	if (c >= '0' && c <= '9') return c - '0';
	if (c >= 'a' && c <= 'f') return c - 'a' + 10;
	if (c >= 'A' && c <= 'F') return c - 'A' + 10;
	return -1;
}

inline void appendJsonEscaped(std::string& out, std::string_view s) {
	// Bulk-copy clean runs; escape only the special characters.
	const char* p = s.data();
	const char* const end = p + s.size();
	const char* run = p;
	static constexpr char HEX[] = "0123456789abcdef";
	while (p < end) {
		unsigned char c = static_cast<unsigned char>(*p);
		if (c >= 0x20 && c != '"' && c != '\\') { p++; continue; }
		if (p > run) out.append(run, static_cast<size_t>(p - run));
		switch (c) {
			case '"': out += "\\\""; break;
			case '\\': out += "\\\\"; break;
			case '\b': out += "\\b"; break;
			case '\f': out += "\\f"; break;
			case '\n': out += "\\n"; break;
			case '\r': out += "\\r"; break;
			case '\t': out += "\\t"; break;
			default: {
				char buf[6] = {'\\', 'u', '0', '0', HEX[c >> 4], HEX[c & 0xF]};
				out.append(buf, 6);
				break;
			}
		}
		p++;
		run = p;
	}
	if (run < end) out.append(run, static_cast<size_t>(end - run));
}

void appendJsonToken(std::string& out, const asvJSONValue* v, bool allowNaNInfinity, int depth = 1);
void parseMsgPackToken(const asvJSONValue* v, std::string& out, bool allowNaNInfinity);

inline void asvJSONValue::serialize(std::string& out, bool allowNaNInfinity, int depth) const {
	switch (type) {
		case NULL_VAL:
		case STRING:
		case INT:
		case BOOL_VAL:
		case DOUBLE:
		case DATETIME:
		case BINARY:
		case OBJECTID:
		case REGEX:
		case TIMESTAMP:
		case EXTENSION:
			appendJsonToken(out, this, allowNaNInfinity, depth);
			break;
		case CUSTOM_TAG:
			// A CUSTOM_TAG carries a value of its own, so unlike the scalars above
			// it recurses: a programmatically built chain of custom_value nodes ran
			// through here without limit and overflowed the stack. Every format that
			// embeds serialize()'s text for a CUSTOM_TAG (JSON, JSON5, YAML, TOML,
			// INI, CSV, TOON, ADE, JSON Lines) crashed together with it. The tag is
			// bounded ONE level past the container cap, not at it: a parser puts the
			// value of the deepest legal container at level MAX+1 (the INT leaf of a
			// 48-level array chain sits there - pinned by testSerializeDepthGuard),
			// so a tag at that level must still render. Its payload is written at
			// depth + 1, where the OBJECT/ARRAY/CUSTOM_TAG guards degrade it.
			if (depth > static_cast<int>(MAX_NESTING_DEPTH) + 1) { out += "null"; break; }
			appendJsonToken(out, this, allowNaNInfinity, depth);
			break;
		case OBJECT: {
			// Trees built programmatically can exceed what any parser accepts
			// (MAX_NESTING_DEPTH containers). Recursing into them would overflow
			// the stack: degrade deeper containers to null, the same convention
			// as the TRON/GOON encoders.
			if (depth > static_cast<int>(MAX_NESTING_DEPTH)) { out += "null"; break; }
			if (yaml_set) {
				// YAML set marker form: {"$set":["a","b"]}. Member keys are the
				// array strings; insertion order is the object order.
				out += "{\"$set\":[";
				bool sfirst = true;
				if (obj) for (const auto& [key, val] : *obj) {
					if (!sfirst) out.push_back(',');
					out.push_back('"');
					appendJsonEscaped(out, key);
					out.push_back('"');
					sfirst = false;
				}
				out += "]}";
				break;
			}
			if (obj->size() < SIZE_MAX / 32) out.reserve(out.size() + obj->size() * 32);
			out.push_back('{');
			bool first = true;
			for (const auto& [key, val] : *obj) {
				if (!first) out.push_back(',');
				out.push_back('"');
				appendJsonEscaped(out, key);
				out += "\":";
				val->serialize(out, allowNaNInfinity, depth + 1);
				first = false;
			}
			out.push_back('}');
			break;
		}
		case ARRAY: {
			if (depth > static_cast<int>(MAX_NESTING_DEPTH)) { out += "null"; break; }
			if (arr->size() < SIZE_MAX / 16) out.reserve(out.size() + arr->size() * 16);
			out.push_back('[');
			bool first = true;
			for (const auto& v : *arr) {
				if (!first) out.push_back(',');
				v->serialize(out, allowNaNInfinity, depth + 1);
				first = false;
			}
			out.push_back(']');
			break;
		}
		default: out += "null"; break;
	}
}

// Width-limited view into a shared pool of spaces, used for pretty-print
// indentation. Avoids a per-node std::string allocation (a 16/20-char prefix
// escapes SSO at depth >= 4, and pretty printing hits every nested node).
inline std::string_view indentSpaces(size_t n) {
	static const std::string spaces(256, ' ');
	return std::string_view(spaces).substr(0, std::min(n, spaces.size()));
}

inline void asvJSONValue::serializePretty(std::string& out, int indent, bool allowNaNInfinity) const {
	size_t est = 256;
	if (type == OBJECT && obj && obj->size() < SIZE_MAX / 80) est = obj->size() * 80;
	else if (type == ARRAY && arr && arr->size() < SIZE_MAX / 32) est = arr->size() * 32;
	out.reserve(out.size() + est);
	std::string_view prefix = indentSpaces(static_cast<size_t>(indent) * 4);
	std::string_view indentNext = indentSpaces(static_cast<size_t>(indent + 1) * 4);
	switch (type) {
		case NULL_VAL:
		case STRING:
		case INT:
		case BOOL_VAL:
		case DOUBLE:
		case DATETIME:
		case BINARY:
		case OBJECTID:
		case REGEX:
		case TIMESTAMP:
		case EXTENSION:
		case CUSTOM_TAG:
			appendJsonToken(out, this, allowNaNInfinity, indent + 1);
			break;
		case OBJECT: {
			// Same stack-overflow guard as serialize(): depth == indent + 1.
			if (indent >= static_cast<int>(MAX_NESTING_DEPTH)) { out += "null"; break; }
			if (yaml_set) { serialize(out, allowNaNInfinity); break; }
			out.push_back('{');
			if (!obj->empty()) {
				out.push_back('\n');
				bool first = true;
				for (const auto& [key, val] : *obj) {
					if (!first) { out.push_back(','); out.push_back('\n'); }
					out += indentNext;
					out.push_back('"');
					appendJsonEscaped(out, key);
					out += "\": ";
					val->serializePretty(out, indent + 1, allowNaNInfinity);
					first = false;
				}
				out.push_back('\n');
				out += prefix;
			}
			out.push_back('}');
			break;
		}
		case ARRAY: {
			if (indent >= static_cast<int>(MAX_NESTING_DEPTH)) { out += "null"; break; }
			out.push_back('[');
			if (!arr->empty()) {
				out.push_back('\n');
				bool first = true;
				for (const auto& v : *arr) {
					if (!first) { out.push_back(','); out.push_back('\n'); }
					out += indentNext;
					v->serializePretty(out, indent + 1, allowNaNInfinity);
					first = false;
				}
				out.push_back('\n');
				out += prefix;
			}
			out.push_back(']');
			break;
		}
		default: out += "null"; break;
	}
}

inline std::unique_ptr<asvJSONValue> cloneValue(const asvJSONValue* v, int depth = 0);


enum class FormatType {
  Unknown,
  JSON,
  JSON5,
  JSONLines,
  YAML,
  XML,
  CSV,
  TOML,
  INI,
  SExpr,
  TOON,
  TRON,
  GOON,
  ADE,
  MessagePack,
  CBOR,
  BSON,
  Protobuf,
  ProtobufText,
  RON,
  CPP,
  Dotenv,
  Bencode,
  UBJSON,
  JavaProp,
  Plist,
  SVG,
};

/// Thread safety:
/// - Concurrent READS of the same const asvJSON instance are safe.
/// - A write (parse, from*, set*, to*, serialization mutating state) must not
///   run concurrently with any other operation on the same instance.
/// - Distinct asvJSON instances are safe to use concurrently from separate
///   threads; format-specific shared state uses thread_local storage.

struct JsonSaxHandler; // forward declaration for parseSax()

// forward declarations for diff
inline void diffImpl(const asvJSONValue& a, const asvJSONValue& b, std::string path, asvJSONValue& patch, int depth = 0);

// forward declaration for getDateTimeString() (defined at the bottom of this file)
inline void fmtDateTimeVal(time_t ts, int ms, std::string& out, int tzOffsetMin = 0);

class asvJSON {
public:
	mutable std::string lastError;
	bool allowNaNInfinity = false;
	// When true, parse() validates that the entire input is well-formed UTF-8
	// (using isValidUTF8 from detail/utf8.hpp) before parsing. Invalid byte
	// sequences cause parse() to return false with lastError set. Off by default.
	bool validateUTF8 = false;
public:
	// Optional user hook that transforms custom-tag annotations
	// ({"$customTag":{"name":...,"value":...}}) into other value types at parse
	// time. It is invoked whenever the parser recognizes such an annotation
	// (YAML, GOON, ADE, and plain JSON all funnel through the same JSON object
	// parser). The callback receives the resolved tag name and the tag's value
	// (read-only); return a replacement value to substitute for the default
	// CUSTOM_TAG node, or nullptr to keep the default CUSTOM_TAG.
	using CustomTagTransform = std::function<std::unique_ptr<asvJSONValue>(const std::string& name,
	    const asvJSONValue& value)>;
	CustomTagTransform customTagTransform;
public:
	size_t size() const {
		return root ? root->size() : 0;
	}
	/// Returns true if the document has been modified since the last parse/from*/clear.
	/// @note Direct mutations via raw pointers (getRoot()->obj->emplace(...)) bypass tracking.
	[[nodiscard]] bool isChanged() const { return dirty_; }
private:
	std::unique_ptr<asvJSONValue> root;
	std::string jsonBuf;
	std::string_view json;
	size_t pos = 0;
	int parseDepth = 0;
	// When set, parseStringOrSpecial must NOT infer a DATETIME from an
	// RFC3339-shaped string: the string is a literal payload of an Extended-JSON
	// marker envelope ($regex pattern / $options, or a $customTag "name"). The
	// marker detection at the end of parseObject requires these slots to stay
	// STRING; if the datetime inference re-typed them the envelope was silently
	// left a plain OBJECT and the value's type was lost on round-trip.
	bool suppressDtInfer = false;
	// True while parsing the {"name":...,"value":...} payload object of a
	// $customTag marker, so its "name" slot is treated as a literal string.
	bool inCustomTagPayload = false;
	FormatType formatType = FormatType::Unknown;
	bool dirty_ = false;
	std::vector<std::unique_ptr<asvJSONValue>> pathOwned;

	inline void skip() {
		while (pos < json.size()) {
			char ch = json[pos];
			if (ch == ' ' || ch == '\t' || ch == '\n' || ch == '\r') { pos++; continue; }
			if (ch == '/' && pos + 1 < json.size()) {
				if (json[pos + 1] == '/') {
					pos += 2;
					while (pos < json.size() && json[pos] != '\n' && json[pos] != '\r') pos++;
				} else if (json[pos + 1] == '*') {
					pos += 2;
					while (pos + 1 < json.size() && !(json[pos] == '*' && json[pos + 1] == '/')) pos++;
					if (pos + 1 >= json.size()) throw asvJSONError("Unclosed multiline comment");
					pos += 2;
				} else break;
			} else if (ch == '#') {
				while (pos < json.size() && json[pos] != '\n' && json[pos] != '\r') pos++;
			} else break;
		}
	}

	inline char cur() const { return pos < json.size() ? json[pos] : 0; }
	inline void next() { pos++; }
	inline bool isIdentChar() const {
		char c = cur();
		return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
	}

	// ---- Error position -------------------------------------------------------
	// A parse failure that only says "Trailing chars" is worthless in a 900 KB
	// document: the user has no way to find the offending byte. Every core-JSON
	// parse error is therefore decorated with WHERE it happened - 1-based line,
	// 1-based column counted in UTF-8 CHARACTERS (a byte column points a reader of
	// Cyrillic text at the wrong place), the 0-based byte offset, and the
	// character that was found. Both scans run only on the error path, so a
	// linear pass over the buffer costs nothing on the happy path.

	// The UTF-8 character at `off` rendered for a message: printable ASCII as the
	// single character itself, control characters by name, anything else as its
	// U+XXXX code point. A raw non-ASCII byte is not valid UTF-8 on its own, so
	// splicing one in would corrupt the message.
	std::string charNameAt(size_t off) const {
		unsigned char b = static_cast<unsigned char>(json[off]);
		unsigned cp;
		size_t extra;
		if (b < 0x80) { cp = b; extra = 0; }
		else if ((b & 0xE0) == 0xC0) { cp = b & 0x1Fu; extra = 1; }
		else if ((b & 0xF0) == 0xE0) { cp = b & 0x0Fu; extra = 2; }
		else if ((b & 0xF8) == 0xF0) { cp = b & 0x07u; extra = 3; }
		else return utf8SafeByteName(static_cast<char>(b)); // stray continuation byte
		if (extra > 0 && off + extra >= json.size()) return utf8SafeByteName(static_cast<char>(b));
		for (size_t i = 1; i <= extra; i++) {
			unsigned char cc = static_cast<unsigned char>(json[off + i]);
			if ((cc & 0xC0) != 0x80) return utf8SafeByteName(static_cast<char>(b));
			cp = (cp << 6) | (cc & 0x3Fu);
		}
		if (cp >= 0x20 && cp <= 0x7E) return std::string(1, static_cast<char>(cp));
		if (cp == 0) return "NUL";
		if (cp == '\n') return "newline";
		if (cp == '\r') return "carriage return";
		if (cp == '\t') return "tab";
		char buf[16];
		std::snprintf(buf, sizeof(buf), "U+%04X", cp);
		return std::string(buf);
	}

	// " at line L, column C (byte offset N): found X" for the current `pos`.
	std::string errorPositionSuffix() const {
		size_t off = pos < json.size() ? pos : json.size();
		size_t line = 1, lineStart = 0;
		for (size_t i = 0; i < off; i++)
			if (json[i] == '\n') { line++; lineStart = i + 1; }
		size_t col = 0;
		for (size_t i = lineStart; i < off; i++)
			if ((static_cast<unsigned char>(json[i]) & 0xC0) != 0x80) col++;
		std::string s = " at line " + std::to_string(line) +
		                ", column " + std::to_string(col + 1) +
		                " (byte offset " + std::to_string(off) + ")";
		if (off < json.size()) {
			std::string nm = charNameAt(off);
			s += ": found " + (nm.size() == 1 ? "'" + nm + "'" : nm);
		} else {
			s += ": end of input";
		}
		return s;
	}

	std::string_view parseStringRaw() {
		if (cur() != '"') throw asvJSONError("Expected string");
		size_t start = ++pos;
		while (pos < json.size()) {
			char c = json[pos];
			if (c == '"') break;
			if (c == '\\') {
				if (pos + 1 >= json.size()) throw asvJSONError("Unclosed escape");
				pos += 2;
			} else if (static_cast<unsigned char>(c) < 0x20) {
				throw asvJSONError("Control character in string");
			} else {
				++pos;
			}
		}
		if (pos >= json.size() || json[pos] != '"') throw asvJSONError("Unclosed string");
		size_t len = pos - start;
		if (!asvJSONValue::checkStringLen(len)) throw asvJSONError(std::string("String too long (limit ") + std::to_string(asvJSONValue::MAX_STRING_LEN) + " bytes)");
		next();
		return json.substr(start, len);
	}

	std::string parseStringKey() {
		std::string_view raw = parseStringRaw();
		if (!asvJSONValue::checkStringLen(raw.size())) throw asvJSONError("Object key too long");
		if (raw.find('\\') == std::string_view::npos) {
			// No escape sequences: the raw slice IS the decoded key.
			return std::string(raw);
		}
		try { return unescapeJsonString(raw, true); }
		catch (const std::runtime_error&) { throw asvJSONError("Invalid escape in string"); }
	}

	std::unique_ptr<asvJSONValue> parseValue() {
		skip();
		char c = cur();
		// Never name a byte that does not exist (the wave-87 SAX principle,
		// now applied to the DOM parser too): at EOF the cur() sentinel used
		// to make an empty / whitespace-only / comment-only document fail with
		// "Unexpected byte 0x00". parseDepth says WHICH failure it is - at the
		// root nothing was ever started, inside a container a value was
		// truncated (and the container loops reach parseValue with depth >= 1,
		// so a truncated "[1," never claims to be "empty input").
		if (c == 0 && pos >= json.size()) {
			if (parseDepth == 0) throw asvJSONError("Empty input");
			throw asvJSONError("Unexpected end of input");
		}
		if (c == '{') return parseObject();
		if (c == '[') return parseArray();
		if (c == '"') return parseStringOrSpecial();
		if (c == 't') {
			next();
			if (cur() != 'r') throw asvJSONError("Invalid true");
			next();
			if (cur() != 'u') throw asvJSONError("Invalid true");
			next();
			if (cur() != 'e') throw asvJSONError("Invalid true");
			next();
			if (isIdentChar()) throw asvJSONError("Invalid true literal");
			return asvJSONValue::makeBool(true);
		}
		if (c == 'f') {
			next();
			if (cur() != 'a') throw asvJSONError("Invalid false");
			next();
			if (cur() != 'l') throw asvJSONError("Invalid false");
			next();
			if (cur() != 's') throw asvJSONError("Invalid false");
			next();
			if (cur() != 'e') throw asvJSONError("Invalid false");
			next();
			if (isIdentChar()) throw asvJSONError("Invalid false literal");
			return asvJSONValue::makeBool(false);
		}
		if (c == 'n') {
			next();
			if (cur() != 'u') throw asvJSONError("Invalid null");
			next();
			if (cur() != 'l') throw asvJSONError("Invalid null");
			next();
			if (cur() != 'l') throw asvJSONError("Invalid null");
			next();
			if (isIdentChar()) throw asvJSONError("Invalid null literal");
			return asvJSONValue::makeNull();
		}
		if (allowNaNInfinity && c == 'N') {
			if (json.compare(pos, 3, "NaN") == 0) { pos += 3; if (pos < json.size() && isIdentChar()) throw asvJSONError("Invalid NaN literal"); return asvJSONValue::makeDouble(NAN); }
		} else if (allowNaNInfinity && c == 'I') {
			if (json.compare(pos, 8, "Infinity") == 0) { pos += 8; if (pos < json.size() && isIdentChar()) throw asvJSONError("Invalid Infinity literal"); return asvJSONValue::makeDouble(INFINITY); }
		} else if (allowNaNInfinity && c == '-' && pos + 1 < json.size() && json[pos + 1] == 'I') {
			if (json.compare(pos, 9, "-Infinity") == 0) { pos += 9; if (pos < json.size() && isIdentChar()) throw asvJSONError("Invalid -Infinity literal"); return asvJSONValue::makeDouble(-INFINITY); }
		} else if (allowNaNInfinity && c == '-' && pos + 1 < json.size() && json[pos + 1] == 'N') {
			if (json.compare(pos, 4, "-NaN") == 0) { pos += 4; if (pos < json.size() && isIdentChar()) throw asvJSONError("Invalid -NaN literal"); return asvJSONValue::makeDouble(-NAN); }
		}
		if (c == '-' || (c >= '0' && c <= '9')) return parseNumber();
		// Name the offending character. A byte >= 0x80 is rendered as a hex
		// escape: a single raw byte would be an invalid UTF-8 sequence in the
		// message (the lead byte of a multi-byte character alone), and a NUL
		// would truncate it for a C-string consumer. An ASCII character keeps
		// the plain "Unexpected: '@'" form.
		unsigned char uc = static_cast<unsigned char>(c);
		if (uc >= 0x80 || uc == 0)
			throw asvJSONError("Unexpected byte " + utf8SafeByteName(c));
		throw asvJSONError(std::string("Unexpected: ") + c);
	}

	std::unique_ptr<asvJSONValue> parseStringOrSpecial() {
		std::string_view raw = parseStringRaw();
		if (!suppressDtInfer && raw.size() >= 20 && raw[4] == '-' && raw[7] == '-' && raw[10] == 'T') {
			time_t ts;
			int ms = 0;
			int tz = 0;
			if (tryParseDateTime(raw, ts, &ms, &tz)) {
				return asvJSONValue::makeDateTime(ts, ms, tz);
			}
		}
		if (raw.find('\\') == std::string_view::npos) {
			// No escape sequences: build the value straight from the input
			// slice, skipping the intermediate unescape copy.
			return asvJSONValue::makeString(raw.data(), raw.size());
		}
		try {
			return asvJSONValue::makeString(unescapeJsonString(raw, true));
		}
		catch (const std::runtime_error&) { throw asvJSONError("Invalid escape in string"); }
	}

	std::unique_ptr<asvJSONValue> parseObject() {
		if (!asvJSONValue::checkNestingDepth(++parseDepth)) { --parseDepth; throw asvJSONError("Maximum nesting depth exceeded"); }
		auto obj = asvJSONValue::makeObject();
		if (!obj) { --parseDepth; throw asvJSONError("Failed to allocate object"); }
		// Consume the custom-tag-payload context for THIS object: it tells us whether
		// our own keys are the {"name":...,"value":...} slots of a $customTag envelope.
		bool thisIsCustomTagPayload = inCustomTagPayload;
		inCustomTagPayload = false;
		next();
		size_t objSize = 0;
		try {
			while (true) {
				skip();
				if (cur() == '}') { next(); break; }
				if (!asvJSONValue::checkObjectSize(objSize + 1)) { --parseDepth; throw asvJSONError(std::string("Object too large (limit ") + std::to_string(asvJSONValue::MAX_OBJECT_SIZE) + " members)"); }
				std::string key = parseStringKey();
				skip();
				if (cur() != ':') throw asvJSONError("Expected ':'");
				next();
				// Extended-JSON marker string slots must stay a literal STRING (see the
				// suppressDtInfer field): the $regex pattern / $options, and the "name"
				// of a $customTag payload. Otherwise an RFC3339-shaped pattern/name is
				// re-typed as DATETIME and the envelope is silently left a plain OBJECT,
				// losing the REGEX / CUSTOM_TAG type on round-trip.
				suppressDtInfer = (key == "$regex" || key == "$options") ||
				                  (thisIsCustomTagPayload && key == "name");
				// A $customTag value is the payload object: tell the child parseObject.
				inCustomTagPayload = (key == "$customTag");
				auto val = parseValue();
				suppressDtInfer = false;
				inCustomTagPayload = false;
				if (!val) { --parseDepth; throw asvJSONError("Failed to parse object value"); }
				// One hash lookup: replace in place on duplicate keys (last
				// wins), insert otherwise. insert_or_assign reports whether a
				// new member was added so objSize stays the unique-count -
				// through mapInsertOrAssign, whose result type is uniform for
				// both map backends (std::map returns a pair).
				if (mapInsertOrAssign(*obj->obj, std::move(key), std::move(val))) objSize++;
				skip();
				if (cur() == '}') { next(); break; }
				if (cur() == ',') next();
				else throw asvJSONError("Expected ',' or '}'");
			}
		} catch (...) { --parseDepth; throw; }
		--parseDepth;
		// Special object detection (MongoDB Extended JSON)
		if (obj->obj->size() >= 1) {
			{
				auto oidIt = obj->obj->find("$oid");
				if (oidIt != obj->obj->end() && oidIt->second->type == asvJSONValue::STRING && oidIt->second->str_data.size() == 24 && obj->obj->size() == 1) {
					// Recognize ONLY 24 hex digits: the raw strtol-per-pair silently
					// turned "NNNN..." (or "++++...") into OBJECTID(00...) and
					// REWRITE the text on the next encode (data corruption at
					// recognition, probe sw76 micro). A malformed envelope stays a
					// plain object - byte-exact through serialize/re-parse, the
					// $set/$regex recognition-strictness family.
					bool hexOk = true;
					for (char c : oidIt->second->str_data)
						if (!std::isxdigit(static_cast<unsigned char>(c))) { hexOk = false; break; }
					if (hexOk) {
						uint8_t bytes[12];
						for (int i = 0; i < 12; i++) {
							char buf[3] = {oidIt->second->str_data[i*2], oidIt->second->str_data[i*2+1], 0};
							bytes[i] = static_cast<uint8_t>(std::strtol(buf, nullptr, 16));
						}
						return asvJSONValue::makeObjectId(std::string_view(reinterpret_cast<char*>(bytes), 12));
					}
				}
			}
			{
				auto tsIt = obj->obj->find("$timestamp");
				if (tsIt != obj->obj->end() && tsIt->second->type == asvJSONValue::OBJECT && tsIt->second->obj && obj->obj->size() == 1) {
					auto tIt = tsIt->second->obj->find("t");
					if (tIt != tsIt->second->obj->end() && tIt->second->type == asvJSONValue::INT) {
						return asvJSONValue::makeTimestamp(tIt->second->num);
					}
				}
			}
			{
				auto binIt = obj->obj->find("$binary");
				if (binIt != obj->obj->end() && binIt->second->type == asvJSONValue::OBJECT && binIt->second->obj && obj->obj->size() == 1) {
					auto base64It = binIt->second->obj->find("base64");
					auto subIt = binIt->second->obj->find("subType");
					if (base64It != binIt->second->obj->end() && base64It->second->type == asvJSONValue::STRING) {
						// Strict envelope recognition (probe sw76 micro): an
						// UNDECODABLE base64 used to become an empty BINARY
						// (payload silently lost), a subType of the wrong shape
						// ("123456" -> 0x56 truncation, "zz" -> 0, INT 7 -> BINARY)
						// used to be coerced. Now: only a decodable base64 and an
						// absent-or-well-formed 2-hex-digit subType recognize; a
						// malformed envelope stays a plain object, byte-exact.
						bool b64err = false;
						auto data = decodeBase64Fast(base64It->second->str_data.data(), base64It->second->str_data.size(), &b64err);
						if (!b64err) {
							if (subIt == binIt->second->obj->end()) {
								return asvJSONValue::makeBinary(data.data(), data.size());
							}
							const auto* sv = (subIt->second->type == asvJSONValue::STRING) ? &subIt->second->str_data : nullptr;
							if (sv && sv->size() == 2 &&
								std::isxdigit(static_cast<unsigned char>((*sv)[0])) &&
								std::isxdigit(static_cast<unsigned char>((*sv)[1]))) {
								int subType = static_cast<int>(std::strtol(sv->c_str(), nullptr, 16));
								if (subType == 0) {
									return asvJSONValue::makeBinary(data.data(), data.size());
								} else {
									return asvJSONValue::makeExtension(static_cast<int8_t>(subType), data.data(), data.size());
								}
							}
						}
					}
				}
			}
			{
				auto regexIt = obj->obj->find("$regex");
				bool regexSolo = (obj->obj->size() == 1) ||
					(obj->obj->size() == 2 && obj->obj->find("$options") != obj->obj->end());
				// A NUL inside pattern or options CANNOT become a REGEX:
				// makeRegex's strlen API would silently truncate the value
				// ("a\0b" -> "a"). Skip the recognition instead - the document
				// keeps its plain {"$regex":...,"$options":...} OBJECT, text
				// preserved byte-exact through every re-encode (probe sw75).
				if (regexIt != obj->obj->end() && regexIt->second->type == asvJSONValue::STRING && regexSolo &&
				    regexIt->second->str_data.find('\0') == std::string::npos) {
					std::string pattern = regexIt->second->str_data;
					std::string opts;
					auto optsIt = obj->obj->find("$options");
					if (optsIt != obj->obj->end() && optsIt->second->type == asvJSONValue::STRING) {
						opts = optsIt->second->str_data;
					}
					// An EMPTY pattern is not a REGEX either: makeRegex refuses it
					// (the factory contract), and returning that nullptr used to fail
					// the WHOLE document with the generic "Failed to parse object
					// value" (probe sw141) - a valid JSON document became unparsable.
					// The strict-recognition rule says an unrecognizable envelope
					// stays a plain OBJECT, text byte-exact, so skip the recognition.
					if (opts.find('\0') == std::string::npos && !pattern.empty()) {
						auto re = asvJSONValue::makeRegex(pattern.c_str(), opts.empty() ? nullptr : opts.c_str());
						if (re) return re;
					}
				}
			}
			{
				// Custom tag annotation: {"$customTag":{"name":...,"value":...}}
				auto ctIt = obj->obj->find("$customTag");
				if (ctIt != obj->obj->end() && ctIt->second->type == asvJSONValue::OBJECT &&
				    ctIt->second->obj && obj->obj->size() == 1) {
					auto nIt = ctIt->second->obj->find("name");
					auto vIt = ctIt->second->obj->find("value");
					if (nIt != ctIt->second->obj->end() && nIt->second->type == asvJSONValue::STRING &&
					    vIt != ctIt->second->obj->end()) {
						if (customTagTransform && vIt->second) {
							auto replaced = customTagTransform(nIt->second->str_data, *vIt->second);
							if (replaced) return replaced;
						}
						auto custom = std::make_unique<asvJSONValue>();
						custom->type = asvJSONValue::CUSTOM_TAG;
						custom->str_data = nIt->second->str_data;
						custom->custom_value = std::move(vIt->second);
						return custom;
					}
				}
			}
			{
				// YAML set marker: {"$set":["a","b"]} -> object whose members are
				// the array strings (each mapped to null). Recognized only when the
				// key is the sole member and every array element is a string, so a
				// plain JSON object with a "$set" key holding non-strings (e.g.
				// MongoDB's update operator {"$set":[1,2]}) is left untouched.
				auto stIt = obj->obj->find("$set");
				if (stIt != obj->obj->end() && stIt->second->type == asvJSONValue::ARRAY &&
				    stIt->second->arr && obj->obj->size() == 1) {
					bool allStrings = true;
					for (const auto& m : *stIt->second->arr) {
						if (!m || m->type != asvJSONValue::STRING) { allStrings = false; break; }
					}
					if (allStrings) {
						auto s = asvJSONValue::makeObject();
						if (s) {
							for (const auto& m : *stIt->second->arr) {
								if (m && asvJSONValue::checkObjectSize(s->obj->size() + 1)) {
									auto nullv = asvJSONValue::makeNull();
									if (nullv) s->obj->emplace(m->str_data, std::move(nullv));
								}
							}
							s->yaml_set = true;
							return s;
						}
					}
				}
			}
		}
		return obj;
	}

	std::unique_ptr<asvJSONValue> parseArray() {
		if (!asvJSONValue::checkNestingDepth(++parseDepth)) { --parseDepth; throw asvJSONError("Maximum nesting depth exceeded"); }
		auto arr = asvJSONValue::makeArray();
		if (!arr) { --parseDepth; throw asvJSONError("Failed to allocate array"); }
		arr->arr->reserve(16);
		next();
		while (true) {
			skip();
			if (cur() == ']') { next(); break; }
			if (!asvJSONValue::checkArraySize(arr->arr->size() + 1)) { --parseDepth; throw asvJSONError(std::string("Array too large (limit ") + std::to_string(asvJSONValue::MAX_ARRAY_SIZE) + " elements)"); }
			auto val = parseValue();
			if (!val) { --parseDepth; throw asvJSONError("Failed to parse array element"); }
			arr->arr->push_back(std::move(val));
			skip();
			if (cur() == ']') { next(); break; }
			if (cur() == ',') next();
			else throw asvJSONError("Expected ',' or ']'");
		}
		--parseDepth;
		return arr;
	}

	std::unique_ptr<asvJSONValue> parseNumber() {
		size_t start = pos;
		auto isDigit = [](char c) { return c >= '0' && c <= '9'; };
		if (cur() == '-') next();
		size_t intStart = pos;
		while (isDigit(cur())) next();
		size_t intLen = pos - intStart;
		if (intLen == 0) throw asvJSONError("Invalid number: digit required");
		if (intLen > 1 && json[intStart] == '0') throw asvJSONError("Invalid number: leading zero not allowed");
		bool isDouble = false;
		if (cur() == '.') { isDouble = true; next(); if (!isDigit(cur())) throw asvJSONError("Invalid number: digit required after decimal point"); while (isDigit(cur())) next(); }
		if (cur() == 'e' || cur() == 'E') { isDouble = true; next(); if (cur() == '+' || cur() == '-') next(); if (!isDigit(cur())) throw asvJSONError("Invalid number: digit required after exponent"); while (isDigit(cur())) next(); }
		size_t numLen = pos - start;
		if (numLen == 0) throw asvJSONError("Invalid number");
		const char* buf = json.data() + start;
		if (isDouble) {
			double d;
		#if defined(__cpp_lib_to_chars) && __cpp_lib_to_chars >= 201611L && (!defined(__GLIBCXX__) || (defined(_GLIBCXX_RELEASE) && _GLIBCXX_RELEASE >= 11))
			auto [ptr, ec] = std::from_chars(buf, buf + numLen, d);
			if (ec == std::errc() && ptr == buf + numLen) {
				// Check if precision is lost: count significant digits in the MANTISSA
				size_t sigDigits = asvJSONValue::countSigDigits(buf, numLen);
				// Also check if exponent shifts digits beyond double precision
				if (sigDigits > asvJSONValue::MAX_DOUBLE_SIG_DIGITS) {
					// Precision would be lost - store as raw number string
					auto v = asvJSONValue::makeString(buf, numLen);
					if (!v) throw asvJSONError("Number literal too large");
					v->raw_number = true;
					return v;
				}
				if (!allowNaNInfinity && (std::isnan(d) || std::isinf(d))) throw asvJSONError("Invalid number: NaN or Infinity not allowed");
				return asvJSONValue::makeDouble(d);
			}
			if (ec == std::errc() && ptr != buf + numLen) throw asvJSONError("Invalid number");
			if (ec != std::errc()) {
				// Overflow (e.g. 1e999): from_chars sets d to +/-inf. Honor allowNaNInfinity.
				// Underflow (e.g. 1e-999) leaves d finite/0 -> still rejected, as before.
				if (ec == std::errc::result_out_of_range && allowNaNInfinity && std::isinf(d)) {
					return asvJSONValue::makeDouble(d);
				}
				throw asvJSONError("Invalid number: out of range");
			}
		#else
			std::string numStr(buf, numLen);
			char* endptr;
			errno = 0;
			d = asvStrtod(numStr.c_str(), &endptr);
			if (errno == ERANGE) {
				// Overflow (e.g. 1e999): strtod sets d to +/-HUGE_VAL. Honor allowNaNInfinity.
				// Underflow (e.g. 1e-999) leaves d finite/0 -> still rejected, as before.
				if (allowNaNInfinity && std::isinf(d)) {
					return asvJSONValue::makeDouble(d);
				}
				throw asvJSONError("Invalid number: out of range");
			}
			if (endptr != numStr.c_str() + numLen) throw asvJSONError("Invalid number");
			{
				size_t sigDigits = asvJSONValue::countSigDigits(buf, numLen);
				if (sigDigits > asvJSONValue::MAX_DOUBLE_SIG_DIGITS) {
					auto v = asvJSONValue::makeString(buf, numLen);
					if (!v) throw asvJSONError("Number literal too large");
					v->raw_number = true;
					return v;
				}
			}
		#endif
			if (!allowNaNInfinity && (std::isnan(d) || std::isinf(d))) throw asvJSONError("Invalid number: NaN or Infinity not allowed");
			return asvJSONValue::makeDouble(d);
		} else {
			long long l;
			auto [ptr, ec] = std::from_chars(buf, buf + numLen, l);
			if (ec != std::errc() || ptr != buf + numLen) {
				// Integer too large for int64 - store as raw number string
				auto v = asvJSONValue::makeString(buf, numLen);
				if (!v) throw asvJSONError("Number literal too large");
				v->raw_number = true;
				return v;
			}
			return asvJSONValue::makeInt(l);
		}
	}

public:
	asvJSON() = default;
	~asvJSON() = default;

	asvJSON(const asvJSON& other)
		: lastError(other.lastError),
		  allowNaNInfinity(other.allowNaNInfinity),
		  validateUTF8(other.validateUTF8),
		  customTagTransform(other.customTagTransform),
		  formatType(other.formatType) {
		root = cloneValue(other.root.get());
		// cloneValue() returns null on OOM / node-budget / depth exhaustion
		// (nothrow). Report it instead of leaving a silently EMPTY document
		// with an empty lastError: the copy ctor cannot throw (Code Style),
		// so the failure surfaces as lastError + null root - the same shape a
		// failed parse produces. A null root is unambiguous here: it only
		// happens when the SOURCE had a root that could not be cloned.
		if (!root && other.root)
			lastError = "copy: source tree too deep or too large to clone";
		dirty_ = false;
	}

	asvJSON& operator=(const asvJSON& other) {
		if (this != &other) {
			// Clone FIRST, commit only on success: the old order destroyed
			// the target's content and then wrote a null root with an empty
			// lastError when the source tree was too deep/too large to
			// clone. On failure the target stays completely untouched
			// (content, knobs, dirty_) except for lastError.
			auto cloned = cloneValue(other.root.get());
			if (!cloned && other.root) {
				lastError = "copy: source tree too deep or too large to clone";
				return *this;
			}
			lastError = other.lastError;
			allowNaNInfinity = other.allowNaNInfinity;
			validateUTF8 = other.validateUTF8;
			customTagTransform = other.customTagTransform;
			root = std::move(cloned);
			formatType = other.formatType;
			dirty_ = false;
		}
		return *this;
	}

	asvJSON(asvJSON&& other) noexcept
		: lastError(std::move(other.lastError)),
		  allowNaNInfinity(other.allowNaNInfinity),
		  validateUTF8(other.validateUTF8),
		  customTagTransform(std::move(other.customTagTransform)),
		  root(std::move(other.root)),
		  jsonBuf(std::move(other.jsonBuf)),
		  json(jsonBuf),
		  pos(other.pos),
		  parseDepth(other.parseDepth),
		  formatType(other.formatType),
		  dirty_(other.dirty_) {
		other.pos = 0;
		other.parseDepth = 0;
		other.suppressDtInfer = false;
		other.inCustomTagPayload = false;
		other.formatType = FormatType::Unknown;
		other.json = std::string_view();
		other.dirty_ = false;
		// A moved-from document is a clean, default-constructed husk (the
		// reset block above already says so for pos/parseDepth/formatType):
		// the knobs must not SURVIVE the move while customTagTransform is
		// emptied by it - that half-state made a reused husk behave like a
		// permissive parser with no transform. pathOwned deliberately stays
		// with the source (outstanding terminal-function results point into
		// it and must not dangle).
		other.allowNaNInfinity = false;
		other.validateUTF8 = false;
		other.customTagTransform = nullptr;
		other.lastError.clear();
	}

	asvJSON& operator=(asvJSON&& other) noexcept {
		if (this != &other) {
			root = std::move(other.root);
			jsonBuf = std::move(other.jsonBuf);
			json = jsonBuf;
			pos = other.pos;
			parseDepth = other.parseDepth;
			lastError = std::move(other.lastError);
			allowNaNInfinity = other.allowNaNInfinity;
			validateUTF8 = other.validateUTF8;
			customTagTransform = std::move(other.customTagTransform);
			formatType = other.formatType;
			dirty_ = other.dirty_;
			other.pos = 0;
			other.parseDepth = 0;
			other.suppressDtInfer = false;
			other.inCustomTagPayload = false;
			other.formatType = FormatType::Unknown;
			other.json = std::string_view();
			other.dirty_ = false;
			// Same moved-from contract as the move ctor: clean husk, knobs
			// and lastError reset (pathOwned deliberately stays with source).
			other.allowNaNInfinity = false;
			other.validateUTF8 = false;
			other.customTagTransform = nullptr;
			other.lastError.clear();
		}
		return *this;
	}

	bool parse(std::string_view s) {
		root = nullptr;
		dirty_ = false;
		formatType = FormatType::Unknown;
		lastError.clear();
		// Strip UTF-8 BOM (EF BB BF) if present
		if (s.size() >= 3 && (unsigned char)s[0] == 0xEF && (unsigned char)s[1] == 0xBB && (unsigned char)s[2] == 0xBF) s.remove_prefix(3);
		if (validateUTF8 && !isValidUTF8(reinterpret_cast<const uint8_t*>(s.data()), s.size())) {
			lastError = "Invalid UTF-8 in input";
			return false;
		}
		try {
			// jsonBuf.assign lives inside the try: it allocates, so a bad_alloc
			// here must reach the same false + lastError contract as a parse
			// error rather than escaping the public parse() API.
			jsonBuf.assign(s.data(), s.size());
			json = jsonBuf;
			pos = 0;
			parseDepth = 0;
			suppressDtInfer = false;
			inCustomTagPayload = false;
			root = parseValue();
			skip();
			if (pos != json.size()) { root = nullptr; lastError = "Trailing chars" + errorPositionSuffix(); return false; }
			formatType = FormatType::JSON;
			return root != nullptr;
		} catch (const asvJSONError& e) {
			// Decorate with the position: the throw sites all know WHAT was wrong
			// but not WHERE, and `pos` is exactly the offending byte when they fire.
			// The suffix allocates, so it gets its own fence: a bad_alloc here must
			// not replace the real diagnostic or escape the bool + lastError API.
			std::string msg = e.what();
			try { msg += errorPositionSuffix(); } catch (...) {}
			lastError = msg;
			root = nullptr; dirty_ = false;
			return false;
		} catch (const std::exception& e) {
			// bad_alloc / length_error from jsonBuf.assign or the parser's own
			// string growth must not escape a public bool + lastError API.
			lastError = e.what();
			root = nullptr; dirty_ = false;
			return false;
		}
	}

	std::string toTOON() const;
	bool fromTOON(std::string_view input);
	std::string toTRON() const;
	bool fromTRON(std::string_view input);
	std::string toGOON(const GoonWriteOptions& opts = {}) const;
	bool fromGOON(std::string_view input);
	std::string toSexpr() const;
	bool fromSexpr(std::string_view input);
	std::string toJSON5(bool pretty = false) const;
	bool fromJSON5(std::string_view input);
	std::string toADE(bool strict = false) const;
	bool fromADE(std::string_view input, bool strict = false);
	std::string toRON(bool pretty = true) const;
	bool fromRON(std::string_view input);
	std::string toCpp(const CppWriteOptions& opts = {}) const;
	bool fromCpp(std::string_view input, const CppReadOptions& opts = {});
	std::string toDotenv() const;
	bool fromDotenv(std::string_view input);
	std::string toBencode() const;
	bool fromBencode(std::string_view input);
	std::string toJavaProp() const;
	bool fromJavaProp(std::string_view input);
	std::string toPlist() const;
	bool fromPlist(std::string_view input);

	std::string serialize(bool pretty = false) const {
		std::string out;
		out.reserve(512);
		if (root) {
			if (pretty) root->serializePretty(out, 0, allowNaNInfinity);
			else root->serialize(out, allowNaNInfinity);
		} else out.clear();
		return out;
	}

	// Returns the size in bytes of the serialized JSON document.
	// WARNING: this performs a FULL serialization (and allocates the entire
	// output string) just to count its bytes, then discards it. For very large
	// documents this doubles memory usage and is wasteful. Prefer serializing
	// once with serialize() and using the returned string's size().
	size_t byteSize() const {
		if (!root) return 0;
		std::string out;
		out.reserve(512);
		root->serialize(out, allowNaNInfinity);
		return out.size();
	}

	bool writeToFile(const std::string& filename, bool pretty = false) const {
		lastError.clear();
		// An embedded NUL is not a character a file name can carry: the CRT
		// truncates the path there, so "report.json\0.txt" silently writes to
		// "report.json" while writeToFileAny's extension dispatch reads the
		// bytes BEYOND the NUL - the caller's intended path and the file that
		// actually appears diverge. Reject instead.
		if (filename.find('\0') != std::string::npos) {
			lastError = "Invalid file name: embedded NUL";
			return false;
		}
		try {
			std::ofstream out(filename);
			if (!out.is_open()) { lastError = "Failed to open file: " + filename; return false; }
			out << serialize(pretty);
			if (!out.good()) { lastError = "Failed to write file: " + filename; out.close(); return false; }
			out.close();
			return true;
		} catch (const std::exception& e) {
			lastError = e.what();
			return false;
		}
	}

	bool readFromFile(const std::string& filename) {
		lastError.clear();
		if (filename.find('\0') != std::string::npos) {   // see writeToFile
			lastError = "Invalid file name: embedded NUL";
			return false;
		}
		try {
			// Size cap BEFORE reading: the format decoders reject oversized
			// inputs anyway (MAX_*_INPUT <= 32 MB), so slurping a multi-GB
			// file is the DoS itself.
			constexpr size_t MAX_FILE_INPUT = 64u * 1024u * 1024u;
			std::ifstream in(filename);
			if (!in.is_open()) { lastError = "Failed to open file: " + filename; return false; }
			in.seekg(0, std::ios::end);
			const std::streamoff sz = in.tellg();
			in.seekg(0, std::ios::beg);
			if (sz < 0 || static_cast<size_t>(sz) > MAX_FILE_INPUT) {
				lastError = "File too large: " + filename;
				in.close();
				return false;
			}
			std::string content((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
			in.close();
			return parse(content);
		} catch (const std::exception& e) {
			lastError = e.what();
			return false;
		}
	}

	bool readFromFileAny(const std::string& filename);
	bool writeToFileAny(const std::string& filename, bool pretty = false) const;

	[[nodiscard]] std::string getString(std::string_view key) const {
		if (!root) return "";
		auto* v = getNested(key);
		if (!v) return "";
		if (v->type == asvJSONValue::STRING) return std::string(v->str_data.data(), v->str_data.size());
		if (v->type == asvJSONValue::DATETIME) {
			std::tm tm{};
			time_t shifted = v->timestamp + static_cast<time_t>(v->tz_offset_min) * 60;
			if (!gmtimeSafe(&tm, &shifted)) return "";
			char buf[32];
			std::strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%S", &tm);
			std::string out(buf);
			if (v->tz_offset_min == 0) out += 'Z';
			else {
				int s = v->tz_offset_min < 0 ? -1 : 1;
				int a = s * v->tz_offset_min;
				char obuf[8];
				snprintf(obuf, sizeof(obuf), "%c%02d:%02d", s > 0 ? '+' : '-', a / 60, a % 60);
				out += obuf;
			}
			return out;
		}
		return "";
	}

	[[nodiscard]] std::string_view getStringView(std::string_view key) const noexcept {
		if (!root) return {};
		auto* v = getNested(key);
		if (!v || v->type != asvJSONValue::STRING) return {};
		return std::string_view(v->str_data.data(), v->str_data.size());
	}

	[[nodiscard]] int64_t getInt(std::string_view key) const noexcept {
		if (!root) return 0;
		auto* v = getNested(key);
		return v && v->type == asvJSONValue::INT ? v->num : 0;
	}

	[[nodiscard]] double getDouble(std::string_view key) const noexcept {
		if (!root) return 0.0;
		auto* v = getNested(key);
		if (!v) return 0.0;
		if (v->type == asvJSONValue::DOUBLE) return v->dbl;
		if (v->type == asvJSONValue::INT) return static_cast<double>(v->num);
		return 0.0;
	}

	[[nodiscard]] bool getBool(std::string_view key) const noexcept {
		if (!root) return false;
		auto* v = getNested(key);
		return v && v->type == asvJSONValue::BOOL_VAL ? v->flag : false;
	}

	[[nodiscard]] time_t getDateTime(std::string_view key) const {
		if (!root) return 0;
		auto* v = getNested(key);
		return v && v->type == asvJSONValue::DATETIME ? v->timestamp : 0;
	}

	[[nodiscard]] std::vector<uint8_t> getBinary(std::string_view key) const {
		if (!root) return {};
		auto* v = getNested(key);
		if (!v || !(v->type == asvJSONValue::BINARY || v->type == asvJSONValue::EXTENSION || v->type == asvJSONValue::OBJECTID)) return {};
		if (v->type == asvJSONValue::OBJECTID) {
			if (v->str_data.size() != 12) return {};
			return std::vector<uint8_t>(v->str_data.begin(), v->str_data.end());
		}
		return v->bin_data;
	}

	// Returns false when a limit refused the write: MAX_OBJECT_SIZE on a NEW
	// key (a putInt("k"+N) loop used to grow the root past the documented cap
	// - same class as the setByPointer cap ba1d5a9 and the dotenv cap f0f5c2d),
	// or a null factory result (OOM / oversize value). put* wrappers translate
	// this into nullptr; NOTE the returned pointer is only valid when setValue
	// succeeded, hence the bool.
	template<typename F>
	bool setValue(std::string_view key, F&& factory) {
		// Key length joins the public-writer caps (values are capped by the
		// string factory, object growth since ba1d5a9/f0f5c2d and this wave):
		// a key past MAX_STRING_LEN can never be read back by ANY decoder, so
		// writing it is refused instead of yielding a non-round-trippable
		// document. (The raw-node map emplace stays the uncapped escape hatch.)
		if (!asvJSONValue::checkStringLen(key.size())) return false;
		if (!root || root->type != asvJSONValue::OBJECT) { root = asvJSONValue::makeObject(); }
		if (!root) return false;
		auto v = factory();
		if (!v) return false;
		auto it = mapFind(*root->obj, key);
		if (it != root->obj->end()) { it->second = std::move(v); }
		else {
			if (!asvJSONValue::checkObjectSize(root->obj->size() + 1)) return false;
			root->obj->emplace(std::string(key), std::move(v));
		}
		dirty_ = true;
		return true;
	}

	bool setValue(std::string_view key, std::unique_ptr<asvJSONValue> val) {
		return setValue(key, [v = std::move(val)]() mutable { return std::move(v); });
	}

	void putString(std::string_view key, std::string_view value) {
		setValue(key, [value]{ return asvJSONValue::makeString(value.data(), value.size()); });
	}

	asvJSONValue* putInt(std::string_view key, int64_t n) {
		auto v = asvJSONValue::makeInt(n);
		if (!v) return nullptr;
		auto* ptr = v.get();
		if (!setValue(key, std::move(v))) return nullptr;
		return ptr;
	}

	asvJSONValue* putDouble(std::string_view key, double d) {
		auto v = asvJSONValue::makeDouble(d);
		if (!v) return nullptr;
		auto* ptr = v.get();
		if (!setValue(key, std::move(v))) return nullptr;
		return ptr;
	}

	asvJSONValue* putFloat32(std::string_view key, float f) {
		auto v = asvJSONValue::makeDouble(static_cast<double>(f));
		if (!v) return nullptr;
		v->is_float32 = true;
		auto* ptr = v.get();
		if (!setValue(key, std::move(v))) return nullptr;
		return ptr;
	}

	asvJSONValue* putBool(std::string_view key, bool b) {
		auto v = asvJSONValue::makeBool(b);
		if (!v) return nullptr;
		auto* ptr = v.get();
		if (!setValue(key, std::move(v))) return nullptr;
		return ptr;
	}

	asvJSONValue* putDateTime(std::string_view key, time_t ts, int ms = 0) {
		auto v = asvJSONValue::makeDateTime(ts, ms);
		if (!v) return nullptr;
		auto* ptr = v.get();
		if (!setValue(key, std::move(v))) return nullptr;
		return ptr;
	}

	asvJSONValue* putNull(std::string_view key) {
		auto v = asvJSONValue::makeNull();
		if (!v) return nullptr;
		auto* ptr = v.get();
		if (!setValue(key, std::move(v))) return nullptr;
		return ptr;
	}

	asvJSONValue* putBinary(std::string_view key, const uint8_t* data, size_t len) {
		auto v = asvJSONValue::makeBinary(data, len);
		if (!v) return nullptr;
		auto* ptr = v.get();
		if (!setValue(key, std::move(v))) return nullptr;
		return ptr;
	}

	// Returns true on success, false if memory allocation fails (no partial state).
	bool putBinChunked(std::string_view key, const uint8_t* data, size_t size, size_t chunk_size = 76) {
		if (!asvJSONValue::checkStringLen(key.size())) return false;   // key cap mirrors setValue
		if (!root || root->type != asvJSONValue::OBJECT) { root = asvJSONValue::makeObject(); }
		if (!root) return false;
		auto arr = asvJSONValue::makeArray();
		if (!arr) return false;
		if (chunk_size < 4) chunk_size = 4; // min base64 quantum (4 chars = 3 bytes), prevents zero-advance loop
		size_t bytes_per_chunk = (chunk_size / 4) * 3;
		for (size_t i = 0; i < size; i += bytes_per_chunk) {
			size_t chunk = std::min(bytes_per_chunk, size - i);
			if (!asvJSONValue::checkArraySize(arr->arr->size() + 1)) return false;
			std::string encoded = encodeBase64(data + i, chunk);
			auto v = asvJSONValue::makeString(encoded.c_str(), encoded.length());
			if (!v) return false;
			arr->arr->emplace_back(std::move(v));
		}
		// insert_or_assign, not emplace: ObjectMapT::emplace keeps an existing
		// entry (std::map semantics), so a second putBinChunked("k", ...) used to
		// return true while silently DROPPING the new payload - every other put*()
		// (putString/putInt/putBinary -> setValue) replaces the value in place.
		if (mapFind(*root->obj, key) == root->obj->end() &&
		    !asvJSONValue::checkObjectSize(root->obj->size() + 1)) return false;
		root->obj->insert_or_assign(std::string(key), std::move(arr));
		dirty_ = true;
		return true;
	}

	std::vector<uint8_t> getBinChunked(std::string_view key) const {
		if (!root) return {};
		auto* v = getNested(key);
		if (!v || v->type != asvJSONValue::ARRAY || !v->arr) return {};
		std::vector<uint8_t> result;
		for (const auto& chunk : *v->arr) {
			if (chunk->type == asvJSONValue::BINARY && !chunk->bin_data.empty()) {
				result.insert(result.end(), chunk->bin_data.begin(), chunk->bin_data.end());
			} else if (chunk->type == asvJSONValue::STRING && !chunk->str_data.empty()) {
				bool err = false;
				auto decoded = decodeBase64Fast(chunk->str_data.data(), chunk->str_data.size(), &err);
				if (!err)
					result.insert(result.end(), decoded.begin(), decoded.end());
			}
		}
		return result;
	}

	asvJSONValue* putObjectId(std::string_view key, std::string_view oid) {
		auto v = asvJSONValue::makeObjectId(oid);
		if (!v) return nullptr;
		auto* ptr = v.get();
		if (!setValue(key, std::move(v))) return nullptr;
		return ptr;
	}

	asvJSONValue* putTimestamp(std::string_view key, int64_t ts) {
		auto v = asvJSONValue::makeTimestamp(ts);
		if (!v) return nullptr;
		auto* ptr = v.get();
		if (!setValue(key, std::move(v))) return nullptr;
		return ptr;
	}

	asvJSONValue* putRegex(std::string_view key, const char* pattern, const char* options) {
		auto v = asvJSONValue::makeRegex(pattern, options);
		if (!v) return nullptr;
		auto* ptr = v.get();
		if (!setValue(key, std::move(v))) return nullptr;
		return ptr;
	}

	asvJSONValue* putExtension(std::string_view key, int8_t extType, const uint8_t* data, size_t len) {
		auto v = asvJSONValue::makeExtension(extType, data, len);
		if (!v) return nullptr;
		auto* ptr = v.get();
		if (!setValue(key, std::move(v))) return nullptr;
		return ptr;
	}

	// Special type getters
	[[nodiscard]] std::string_view getObjectId(std::string_view key) const {
		if (!root) return {};
		auto* v = getNested(key);
		return (v && v->type == asvJSONValue::OBJECTID) ? std::string_view(v->str_data) : std::string_view();
	}

	[[nodiscard]] int64_t getTimestamp(std::string_view key) const {
		if (!root) return 0;
		auto* v = getNested(key);
		return (v && v->type == asvJSONValue::TIMESTAMP) ? v->num : 0;
	}

	[[nodiscard]] std::string_view getRegexPattern(std::string_view key) const {
		if (!root) return {};
		auto* v = getNested(key);
		if (!v || v->type != asvJSONValue::REGEX) return {};
		size_t sep = v->str_data.rfind('\0');
		return (sep != std::string_view::npos) ? std::string_view(v->str_data.data(), sep) : std::string_view(v->str_data);
	}

	[[nodiscard]] std::string_view getRegexOptions(std::string_view key) const {
		if (!root) return {};
		auto* v = getNested(key);
		if (!v || v->type != asvJSONValue::REGEX) return {};
		size_t sep = v->str_data.rfind('\0');
		return (sep != std::string_view::npos) ? std::string_view(v->str_data.data() + sep + 1, v->str_data.size() - sep - 1) : std::string_view();
	}

	[[nodiscard]] std::pair<std::string_view, std::string_view> getRegex(std::string_view key) const {
		if (!root) return {};
		auto* v = getNested(key);
		if (!v || v->type != asvJSONValue::REGEX) return {};
		size_t sep = v->str_data.rfind('\0');
		if (sep == std::string_view::npos) return {std::string_view(v->str_data), std::string_view()};
		return {std::string_view(v->str_data.data(), sep), std::string_view(v->str_data.data() + sep + 1, v->str_data.size() - sep - 1)};
	}

	bool getRegex(std::string_view key, std::string& pattern, std::string& options) const {
		if (!root) return false;
		auto* v = getNested(key);
		if (!v || v->type != asvJSONValue::REGEX) return false;
		size_t sep = v->str_data.rfind('\0');
		if (sep == std::string_view::npos) { pattern = v->str_data; options.clear(); }
		else { pattern = v->str_data.substr(0, sep); options = v->str_data.substr(sep + 1); }
		return true;
	}

	// Type checks
	bool isObjectId(std::string_view key) const { if (!root) return false; auto* v = getNested(key); return v && v->type == asvJSONValue::OBJECTID; }
	bool isTimestamp(std::string_view key) const { if (!root) return false; auto* v = getNested(key); return v && v->type == asvJSONValue::TIMESTAMP; }
	bool isRegex(std::string_view key) const { if (!root) return false; auto* v = getNested(key); return v && v->type == asvJSONValue::REGEX; }
	bool isBinary(std::string_view key) const { if (!root) return false; auto* v = getNested(key); return v && (v->type == asvJSONValue::BINARY || v->type == asvJSONValue::EXTENSION); }
	bool isDateTime(std::string_view key) const { if (!root) return false; auto* v = getNested(key); return v && v->type == asvJSONValue::DATETIME; }
	[[nodiscard]] std::string_view getObjectIdView(std::string_view key) const {
		auto* v = getNested(key);
		return (v && v->type == asvJSONValue::OBJECTID) ? std::string_view(v->str_data.data(), v->str_data.size()) : std::string_view();
	}

	[[nodiscard]] std::pair<int8_t, std::vector<uint8_t>> getExtension(std::string_view key) const {
		auto* v = getNested(key);
		if (v && v->type == asvJSONValue::EXTENSION) {
			return std::make_pair(v->ext_type, v->getBinary());
		}
		return std::make_pair<int8_t, std::vector<uint8_t>>(0, std::vector<uint8_t>());
	}

	bool isExtension(std::string_view key) const { if (!root) return false; auto* v = getNested(key); return v && v->type == asvJSONValue::EXTENSION; }

	// Nested special type getters
	std::string_view getNestedObjectId(std::string_view path) const {
		if (!root) return {};
		auto* v = getNested(path);
		return (v && v->type == asvJSONValue::OBJECTID) ? std::string_view(v->str_data) : std::string_view();
	}

	int64_t getNestedTimestamp(std::string_view path) const {
		if (!root) return 0;
		auto* v = getNested(path);
		return (v && v->type == asvJSONValue::TIMESTAMP) ? v->num : 0;
	}

	std::pair<std::string_view, std::string_view> getNestedRegex(std::string_view path) const {
		if (!root) return {};
		auto* v = getNested(path);
		if (!v || v->type != asvJSONValue::REGEX) return {};
		size_t sep = v->str_data.rfind('\0');
		if (sep == std::string_view::npos) return {std::string_view(v->str_data), std::string_view()};
		return {std::string_view(v->str_data.data(), sep), std::string_view(v->str_data.data() + sep + 1, v->str_data.size() - sep - 1)};
	}

	// Core get
	[[nodiscard]] asvJSONValue* getRoot() noexcept { return root.get(); }
	[[nodiscard]] const asvJSONValue* getRoot() const noexcept { return root.get(); }

	[[nodiscard]] JsonProxy operator[](std::string_view key) noexcept {
		return root ? JsonProxy(root->get(key)) : JsonProxy(static_cast<asvJSONValue*>(nullptr));
	}
	[[nodiscard]] JsonProxy operator[](size_t idx) noexcept {
		return root ? JsonProxy(root->get(idx)) : JsonProxy(static_cast<asvJSONValue*>(nullptr));
	}

	[[nodiscard]] asvJSONValue* get(std::string_view key) {
		return root ? root->get(key) : nullptr;
	}

	[[nodiscard]] const asvJSONValue* get(std::string_view key) const {
		return root ? root->get(key) : nullptr;
	}

	// Index access into a root array. Explicit size_t overload so that an
	// integer literal (e.g. get(0)) is not implicitly converted to a null
	// const char* and then to std::string_view (which would strlen(nullptr)).
	// Without this overload get(0) resolved to get(std::string_view) and
	// crashed; with it the integral conversion wins overload resolution.
	[[nodiscard]] asvJSONValue* get(size_t idx) {
		return root ? root->get(idx) : nullptr;
	}

	[[nodiscard]] const asvJSONValue* get(size_t idx) const {
		return root ? root->get(idx) : nullptr;
	}

	// Iterator API: for (auto& [key, val] : doc) { ... }
	[[nodiscard]] auto begin() noexcept {
		return root ? root->begin() : asvJSONValue::ObjectMap::iterator{};
	}
	[[nodiscard]] auto end() noexcept {
		return root ? root->end() : asvJSONValue::ObjectMap::iterator{};
	}
	[[nodiscard]] auto begin() const noexcept {
		return root ? root->begin() : asvJSONValue::ObjectMap::const_iterator{};
	}
	[[nodiscard]] auto end() const noexcept {
		return root ? root->end() : asvJSONValue::ObjectMap::const_iterator{};
	}

	// Array iteration: for (auto& val : doc.values()) { ... }
	[[nodiscard]] auto values() noexcept {
		return root ? root->values() : asvJSONValue::ArrayRange{{}, {}};
	}

	// Diff: returns a JSON array of change objects describing how to transform 'this' into 'other'
	// Each element is an RFC 6902 JSON Patch op with an RFC 6901 JSON Pointer path:
	// {"op":"add|remove|replace","path":"/a/b/c","value":...} or {"op":"remove","path":"/a/b/c"}.
	// The output can be fed back into applyPatch() to reproduce 'other' from 'this'.
	[[nodiscard]] asvJSON diff(const asvJSON& other) const {
		asvJSON result;
		auto patch = asvJSONValue::makeArray();
		if (!patch) return result;
		if (root && other.root) {
			diffImpl(*root, *other.root, "", *patch);
		} else if (!root && other.root) {
			auto cv = cloneValue(other.root.get());
			if (!cv) return result;
			auto op = asvJSONValue::makeObject();
			if (!op) return result;
			op->emplace("op", asvJSONValue::makeStringView("add"));
			op->emplace("path", asvJSONValue::makeStringView(""));
			op->emplace("value", std::move(cv));
			patch->push(std::move(op));
		} else if (root && !other.root) {
			auto op = asvJSONValue::makeObject();
			if (!op) return result;
			op->emplace("op", asvJSONValue::makeStringView("remove"));
			op->emplace("path", asvJSONValue::makeStringView(""));
			patch->push(std::move(op));
		}
		result.root = std::move(patch);
		return result;
	}

	[[nodiscard]] const asvJSONValue* getNested(std::string_view path) const {
		if (!root || path.empty()) return root.get();
		const asvJSONValue* cur = root.get();
		size_t start = 0;
		while (start < path.size()) {
			if (!cur || cur->type != asvJSONValue::OBJECT) return nullptr;
			size_t end = start;
			bool hasEscape = false;
			while (end < path.size() && path[end] != '.') {
				if (path[end] == '\\' && end + 1 < path.size() && (path[end + 1] == '.' || path[end + 1] == '\\')) {
					hasEscape = true;
					end++;
				}
				end++;
			}
			if (start == end) return nullptr;
			std::string_view seg;
			std::string segBuf;
			if (hasEscape) {
				segBuf.reserve(end - start);
				for (size_t i = start; i < end; i++) {
					// Only "\." and "\\" are escapes - the same two pairs the scan
					// above recognises. Unconditionally skipping the byte after any
					// backslash also ate a literal one: the key "a.b\c" (path
					// "a\.b\c") was looked up as "a.bc" and never found.
					if (path[i] == '\\' && i + 1 < end &&
					    (path[i + 1] == '.' || path[i + 1] == '\\')) i++;
					segBuf += path[i];
				}
				seg = segBuf;
			} else {
				seg = path.substr(start, end - start);
			}
			auto it = mapFind(*cur->obj, seg);
			if (it != cur->obj->end()) {
				cur = it->second.get();
			} else if (seg.find('[') != std::string_view::npos) {
				size_t brk = 0;
				while (brk < seg.size() && seg[brk] != '[') brk++;
				const asvJSONValue* node = cur;
				if (brk > 0) {
					auto bit = mapFind(*cur->obj, seg.substr(0, brk));
					if (bit == cur->obj->end()) return nullptr;
					node = bit->second.get();
				}
				size_t k = brk;
				bool ok = true;
				while (node && k < seg.size()) {
					if (seg[k] != '[') { ok = false; break; }
					size_t close = k + 1;
					while (close < seg.size() && seg[close] != ']') close++;
					if (close >= seg.size()) { ok = false; break; }
					std::string_view digits = seg.substr(k + 1, close - k - 1);
					if (digits.empty()) { ok = false; break; }
					size_t idx = 0;
					for (char c : digits) {
						if (c < '0' || c > '9') { ok = false; break; }
						if (idx > (std::numeric_limits<size_t>::max() - static_cast<size_t>(c - '0')) / 10) { ok = false; break; }
						idx = idx * 10 + static_cast<size_t>(c - '0');
					}
					if (!ok) break;
					if (node->type != asvJSONValue::ARRAY || !node->arr || idx >= node->arr->size()) { ok = false; break; }
					node = (*node->arr)[idx].get();
					k = close + 1;
				}
				if (!ok || !node) return nullptr;
				cur = node;
			} else {
				return nullptr;
			}
			start = end;
			if (start < path.size() && path[start] == '.') start++;
		}
		return cur;
	}

	[[nodiscard]] asvJSONValue* getNested(std::string_view path) {
		return const_cast<asvJSONValue*>(static_cast<const asvJSON*>(this)->getNested(path));
	}

	[[nodiscard]] bool hasKey(std::string_view key) const {
		return root && root->hasKey(key);
	}

	// remove, clear, size, getKeys
	void remove(std::string_view key) {
		if (!root || root->type != asvJSONValue::OBJECT || !root->obj) return;
		auto it = mapFind(*root->obj, key);
		if (it != root->obj->end()) { root->obj->erase(it); dirty_ = true; }
	}

	void clear() { root = nullptr; dirty_ = false; }

	std::vector<std::string> getKeys() const {
		std::vector<std::string> keys;
		if (root && root->type == asvJSONValue::OBJECT && root->obj) {
			keys.reserve(root->obj->size());
			for (const auto& [k, _] : *root->obj) keys.push_back(k);
		}
		return keys;
	}

	asvJSONValue* getObject() {
		if (!root || root->type != asvJSONValue::OBJECT) {
			auto o = asvJSONValue::makeObject();
			if (!o) return nullptr;
			root = std::move(o);
		}
		return root.get();
	}
	const asvJSONValue* getObject() const { return root.get(); }

	const asvJSONValue* getConst(std::string_view key) const noexcept {
		return root ? root->getConst(key) : nullptr;
	}

	[[nodiscard]] const asvJSONValue* getConst(size_t idx) const noexcept {
		return root ? root->getConst(idx) : nullptr;
	}

	[[nodiscard]] const asvJSONValue* getArray(std::string_view key) const {
		auto* v = get(key);
		return v && v->type == asvJSONValue::ARRAY ? v : nullptr;
	}

	[[nodiscard]] asvJSONValue* getArray(std::string_view key) {
		return const_cast<asvJSONValue*>(static_cast<const asvJSON*>(this)->getArray(key));
	}

	asvJSONValue* getRootArray() const {
		return (root && root->type == asvJSONValue::ARRAY) ? root.get() : nullptr;
	}

	// Optional getters
	[[nodiscard]] std::string optString(std::string_view key, std::string_view def = "") const {
		if (!root) return std::string(def);
		auto* v = getNested(key);
		if (!v || v->type != asvJSONValue::STRING) return std::string(def);
		return std::string(v->str_data.data(), v->str_data.size());
	}

	[[nodiscard]] int64_t optInt(std::string_view key, int64_t def = 0) const {
		if (!root) return def;
		auto* v = getNested(key);
		return (v && v->type == asvJSONValue::INT) ? v->num : def;
	}

	[[nodiscard]] double optDouble(std::string_view key, double def = 0.0) const {
		if (!root) return def;
		auto* v = getNested(key);
		if (!v) return def;
		if (v->type == asvJSONValue::DOUBLE) return v->dbl;
		if (v->type == asvJSONValue::INT) return static_cast<double>(v->num);
		return def;
	}

	[[nodiscard]] bool optBool(std::string_view key, bool def = false) const {
		if (!root) return def;
		auto* v = getNested(key);
		return (v && v->type == asvJSONValue::BOOL_VAL) ? v->flag : def;
	}

	[[nodiscard]] bool isNull(std::string_view key) const {
		if (!root) return false;
		auto* v = getNested(key);
		return v && v->type == asvJSONValue::NULL_VAL;
	}

	[[nodiscard]] bool isString(std::string_view key) const {
		if (!root) return false;
		auto* v = getNested(key);
		return v && v->type == asvJSONValue::STRING;
	}

	[[nodiscard]] bool isInt(std::string_view key) const {
		if (!root) return false;
		auto* v = getNested(key);
		return v && v->type == asvJSONValue::INT;
	}

	[[nodiscard]] bool isDouble(std::string_view key) const {
		if (!root) return false;
		auto* v = getNested(key);
		return v && v->type == asvJSONValue::DOUBLE;
	}

	[[nodiscard]] bool isNumeric(std::string_view key) const {
		if (!root) return false;
		auto* v = getNested(key);
		return v && (v->type == asvJSONValue::DOUBLE || v->type == asvJSONValue::INT);
	}

	[[nodiscard]] bool isBool(std::string_view key) const {
		if (!root) return false;
		auto* v = getNested(key);
		return v && v->type == asvJSONValue::BOOL_VAL;
	}

	[[nodiscard]] bool isObject(std::string_view key) const {
		if (!root) return false;
		auto* v = getNested(key);
		return v && v->type == asvJSONValue::OBJECT;
	}

	[[nodiscard]] bool isArray(std::string_view key) const {
		if (!root) return false;
		auto* v = getNested(key);
		return v && v->type == asvJSONValue::ARRAY;
	}

	std::string getDateTimeString(std::string_view key) const {
		if (!root) return "";
		auto* v = getNested(key);
		if (!v || v->type != asvJSONValue::DATETIME) return "";
		// Dates gmtimeSafe cannot convert (e.g. before 1970) render "null"
		// (the serializer formatter); keep the historical "" return here.
		std::string out;
		fmtDateTimeVal(v->timestamp, v->datetime_ms, out, v->tz_offset_min);
		return (out == "null") ? std::string() : out;
	}

	int getDateTimeMs(std::string_view key) const {
		if (!root) return 0;
		auto* v = getNested(key);
		return (v && v->type == asvJSONValue::DATETIME) ? v->datetime_ms : 0;
	}

	time_t optDateTime(std::string_view key, time_t def = 0) const {
		if (!root) return def;
		auto* v = getNested(key);
		return (v && v->type == asvJSONValue::DATETIME) ? v->timestamp : def;
	}

	std::tm optDateTimeTM(std::string_view key, std::tm def = {}) const {
		std::tm tm = {};
		if (!root) return def;
		auto* v = getNested(key);
		if (v && v->type == asvJSONValue::DATETIME) {
			time_t t = v->timestamp;
			gmtimeSafe(&tm, &t);
			return tm;
		}
		return def;
	}

	// Array helpers
	// Behavior: if the current root is not already an array, it is NOT
	// replaced by the new value. Instead the existing root (if any) is
	// wrapped as the first element of a new array, then `val` is appended
	// as the last element. E.g. with root {"a":1}, arrayAddValue(2) yields
	// [{"a":1}, 2]. With an empty document (no root) the array contains
	// just `val`. Use setRoot()/clear() if replacement is intended instead.
	asvJSONValue* arrayAddValue(std::unique_ptr<asvJSONValue> val) {
		if (!val) return nullptr;
		if (!root || root->type != asvJSONValue::ARRAY) {
			auto arr = asvJSONValue::makeArray();
			if (!arr) return nullptr;
			if (root) {
				auto wrapper = asvJSONValue::makeArray();
				if (!wrapper) return nullptr;
				wrapper->arr->push_back(std::move(root));
				root = std::move(wrapper);
			} else {
				root = std::move(arr);
			}
		}
		if (!asvJSONValue::checkArraySize(root->arr->size() + 1)) return nullptr;
		root->arr->push_back(std::move(val));
		dirty_ = true;
		return root->arr->back().get();
	}

	// These work on the root array (no key)
	asvJSONValue* arrayAddString(const char* s, size_t len) {
		return arrayAddValue(asvJSONValue::makeString(s, len));
	}
	asvJSONValue* arrayAddInt(int64_t n) {
		return arrayAddValue(asvJSONValue::makeInt(n));
	}
	asvJSONValue* arrayAddDouble(double d) {
		return arrayAddValue(asvJSONValue::makeDouble(d));
	}
	asvJSONValue* arrayAddBool(bool b) {
		return arrayAddValue(asvJSONValue::makeBool(b));
	}
	asvJSONValue* arrayAddNull() {
		return arrayAddValue(asvJSONValue::makeNull());
	}
	asvJSONValue* arrayAddDateTime(time_t ts, int ms = 0) {
		return arrayAddValue(asvJSONValue::makeDateTime(ts, ms));
	}

	// Key-based overloads: find/create array under key, then add
	asvJSONValue* arrayAddValue(std::string_view key, std::unique_ptr<asvJSONValue> val) {
		// A null value (OOM/oversize factory result, or a caller-passed null)
		// must not enter the array: every serializer walks elements without a
		// null guard. Symmetric with the root-level overload above.
		if (!val) return nullptr;
		if (!asvJSONValue::checkStringLen(key.size())) return nullptr;   // key cap mirrors setValue
		// Only an EMPTY document may be turned into an object here. An existing
		// non-object root is NOT replaced - the root-level overload above
		// documents exactly that rule ("the existing root is NOT replaced ...
		// use setRoot()/clear() if replacement is intended"). This branch used
		// to overwrite the root unconditionally, so arrayAddInt("k", 5) on
		// [1,2,3] silently returned {"k":[5]} and the array was gone.
		if (!root) {
			root = asvJSONValue::makeObject();
			if (!root) return nullptr;
		}
		if (root->type != asvJSONValue::OBJECT || !root->obj)
			return nullptr;

		auto it = mapFind(*root->obj, key);
		asvJSONValue* arrPtr;
		if (it != root->obj->end() && it->second->type == asvJSONValue::ARRAY) {
			arrPtr = it->second.get();
		} else {
			// NEW key creates a member: same MAX_OBJECT_SIZE cap as setValue/
			// setByPointer (replacing an existing non-array value does not grow).
			if (it == root->obj->end() && !asvJSONValue::checkObjectSize(root->obj->size() + 1)) return nullptr;
			auto newArr = asvJSONValue::makeArray();
			if (!newArr) return nullptr;
			arrPtr = newArr.get();
			root->obj->insert_or_assign(std::string(key), std::move(newArr));
		}

		if (!asvJSONValue::checkArraySize(arrPtr->arr->size() + 1)) return nullptr;

		arrPtr->arr->push_back(std::move(val));
		dirty_ = true;
		return arrPtr->arr->back().get();
	}

	asvJSONValue* arrayAddString(std::string_view key, const char* s) {
		return arrayAddValue(key, asvJSONValue::makeString(s, strlen(s)));
	}
	asvJSONValue* arrayAddInt(std::string_view key, int64_t n) {
		return arrayAddValue(key, asvJSONValue::makeInt(n));
	}
	asvJSONValue* arrayAddDouble(std::string_view key, double d) {
		return arrayAddValue(key, asvJSONValue::makeDouble(d));
	}
	asvJSONValue* arrayAddBool(std::string_view key, bool b) {
		return arrayAddValue(key, asvJSONValue::makeBool(b));
	}
	asvJSONValue* arrayAddNull(std::string_view key) {
		return arrayAddValue(key, asvJSONValue::makeNull());
	}
	asvJSONValue* arrayAddDateTime(std::string_view key, time_t ts, int ms = 0) {
		return arrayAddValue(key, asvJSONValue::makeDateTime(ts, ms));
	}

	[[nodiscard]] const std::string& getLastError() const noexcept { return lastError; }
	[[nodiscard]] FormatType getFormatType() const noexcept { return formatType; }

	static std::string typeToString(asvJSONValue::Type t) {
		return std::string(asvJSONValue::typeToString(t));
	}

	// Format methods
	std::vector<uint8_t> toMessagePack() const;
	bool fromMessagePack(const void* data, size_t size);
	std::vector<uint8_t> toCBOR() const;
	bool fromCBOR(const void* data, size_t size);
	std::vector<uint8_t> toBSON() const;
	bool fromBSON(const void* data, size_t size);
	std::vector<uint8_t> toUBJSON() const;
	bool fromUBJSON(const void* data, size_t size);
	std::vector<uint8_t> toProtobuf(const std::string& schemaJson = "") const;
	bool fromProtobuf(const void* data, size_t size, const std::string& schemaJson = "");
	std::string toProtobufText() const;
	bool fromProtobufText(const std::string& text);
	std::string toXML() const;
	bool fromXML(std::string_view input);
	std::string toSVG() const;
	bool fromSVG(std::string_view input);
	std::string toYAML(bool pretty = true) const;
	std::string toYAML(const YamlWriteOptions& opts) const;
	bool fromYAML(std::string_view input);
	std::string toCSV() const;
	bool fromCSV(std::string_view input);
	std::string toTOML(bool pretty = true) const;
	bool fromTOML(std::string_view input);
	std::string toJSONLines() const;
	bool fromJSONLines(std::string_view input);
	std::string toINI(bool pretty = true) const;
	bool fromINI(std::string_view input);
	bool fromAny(std::string_view input);
	/// @brief Parse JSON using SAX callbacks (no DOM allocation).
	/// @param input JSON input string.
	/// @param handler SAX event handler.
	/// @return true on success, false on error (check getLastError()).
	bool parseSax(std::string_view input, JsonSaxHandler& handler);
	/// @brief Transfer ownership of the root value to the caller.
	/// @return Unique pointer to the root value (may be null).
	/// @note After calling, the document becomes empty; it can be reused via parse().
	[[nodiscard]] std::unique_ptr<asvJSONValue> releaseRoot() noexcept { dirty_ = false; return std::move(root); }

	// Install a programmatically built tree as the document root. The header
	// comments around arrayAdd* have always said "use setRoot()/clear() if
	// replacement is intended" -- setRoot existed only in the comments
	// (clear() always existed). setRoot marks the document dirty, like every
	// other mutation.
	void setRoot(std::unique_ptr<asvJSONValue> v) { root = std::move(v); dirty_ = true; }

private:
	static bool isArrayIndex(std::string_view s) {
		if (s.empty()) return false;
		if (s.size() > 1 && s[0] == '0') return false;
		for (auto c : s) if (c < '0' || c > '9') return false;
		return true;
	}

	// RFC-aware writer behind applyPatch(). mode 0 = raw setByPointer behavior
	// (out-of-range array index pads the gap with nulls, replace creates a
	// missing member); mode 1 = RFC 6902 "add" semantics: an array index past
	// the end APPENDS (no padding - a 40-byte patch used to mint a
	// MAX_ARRAY_SIZE wall of null nodes); mode 2 = RFC 6902 "replace": the
	// target MUST exist (a missing member/index is an error, not an insert).
	bool setByPointerRFC(std::string_view ptr, std::unique_ptr<asvJSONValue> value, int mode);

public:
	// JSON Pointer
	asvJSONValue* getByPointer(std::string_view ptr);
	const asvJSONValue* getByPointer(std::string_view ptr) const;
	bool setByPointer(std::string_view ptr, std::unique_ptr<asvJSONValue> value);
	bool removeByPointer(std::string_view ptr);

	// JSON Schema validation
	bool validate(const asvJSON& schema) const;
	bool validate(const asvJSON& schema, std::string& error) const;

	// JSONPath (RFC 9535)
	std::vector<const asvJSONValue*> query(std::string_view path);
	const asvJSONValue* queryFirst(std::string_view path);
	static bool isValidPath(std::string_view path);

	// Merge & Patch
	void merge(const asvJSON& other);
	bool applyPatch(const asvJSON& patch);
	asvJSON applyMergePatch(const asvJSON& patch, int depth = 0) const;

	// Static conversion helpers
	static std::vector<uint8_t> messagePackFromString(const std::string& jsonStr);
	static std::string stringFromMessagePack(const uint8_t* data, size_t size);
	static std::vector<uint8_t> bsonFromString(const std::string& jsonStr);
	static std::vector<uint8_t> cborFromString(const std::string& jsonStr);
	static std::vector<uint8_t> protobufFromString(const std::string& jsonStr);
	static std::string stringFromProtobuf(const uint8_t* data, size_t size);
	bool fromMessagePack(const std::string& data);
	bool fromBSON(const std::string& data);
	bool fromCBOR(const std::string& data);
	bool fromUBJSON(const std::string& data);
	bool fromProtobuf(const std::string& data, const std::string& schemaJson = "");
};

// ======================= Type Formatting Helpers =======================

inline void fmtDoubleVal(double d, std::string& out) {
	if (d == 0.0) { out += (std::signbit(d) ? "-0" : "0"); return; }
	char buf[64];
	#if defined(__cpp_lib_to_chars) && __cpp_lib_to_chars >= 201611L && (!defined(__GLIBCXX__) || (defined(_GLIBCXX_RELEASE) && _GLIBCXX_RELEASE >= 11))
		auto [ptr, ec] = std::to_chars(buf, buf + sizeof(buf), d);
		if (ec == std::errc()) { out.append(buf, ptr - buf); return; }
	#endif
	// %.16g drops the last digit of 17-digit doubles (e.g.
	// 0.30000000000000004 becomes "0.3"), breaking round-trips.  Try the
	// terse form first; if strtod does not recover the exact same value,
	// escalate to %.17g (DBL_DECIMAL_DIG), which is always lossless.
	int n = snprintf(buf, sizeof(buf), "%.16g", d);
	if (n > 0) {
		errno = 0;
		char* end = nullptr;
		double back = asvStrtod(buf, &end);
		if (end == buf + n && !(errno == ERANGE && back == 0.0) && back == d) {
			out.append(buf, static_cast<size_t>(n));
			return;
		}
		n = snprintf(buf, sizeof(buf), "%.17g", d);
		if (n > 0) out.append(buf, static_cast<size_t>(n));
	}
}

// fmtDoubleVal renders 1.0 as "1" and -0.0 as "-0" (shortest round-trip
// form); a bare integer literal re-decodes as INT and "-0" loses its sign.
// Text formats that feed their output back through a number parser use this
// wrapper: it appends ".0" whenever the rendered literal has no '.', 'e' or
// 'E' -- the convention TOML/YAML/CSV/TRON/sexpr/TOON/ADE/INI/dotenv/core-JSON
// already follow (an exponent form such as "1e+05" needs no suffix). Finite
// values only: callers guard NaN/Inf first (fmtNaNInfVal).
inline void fmtDoubleValDot0(double d, std::string& out) {
	size_t mark = out.size();
	fmtDoubleVal(d, out);
	if (out.size() > mark && out.find_first_of(".eE", mark) == std::string::npos)
		out += ".0";
}

inline bool fmtNaNInfVal(double d, bool allowNaNInfinity, std::string& out) {
	if (!allowNaNInfinity) return false;
	if (std::isnan(d)) { out += (std::signbit(d) ? "-NaN" : "NaN"); return true; }
	if (d == INFINITY) { out += "Infinity"; return true; }
	if (d == -INFINITY) { out += "-Infinity"; return true; }
	return false;
}

inline void fmtDateTimeVal(time_t ts, int ms, std::string& out, int tzOffsetMin) {
	// Timestamps that gmtimeSafe cannot convert to UTC (e.g. before 1970 or
	// beyond the platform's supported range) render as the literal text "null"
	// (the serializer wraps this in quotes, producing the JSON string "null").
	char buf[32];
	std::tm tm{};
	time_t shifted = ts + static_cast<time_t>(tzOffsetMin) * 60;
	if (!gmtimeSafe(&tm, &shifted)) { out += "null"; return; }
	std::strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%S", &tm);
	out += buf;
	if (ms > 0) {
		char msbuf[16];
		snprintf(msbuf, sizeof(msbuf), ".%03d", ms);
		out += msbuf;
	}
	if (tzOffsetMin == 0) {
		out += 'Z';
	} else {
		int s = tzOffsetMin < 0 ? -1 : 1;
		int a = s * tzOffsetMin;
		char obuf[8];
		snprintf(obuf, sizeof(obuf), "%c%02d:%02d", s > 0 ? '+' : '-', a / 60, a % 60);
		out += obuf;
	}
}

inline void fmtObjectIdHexVal(std::string_view s, std::string& out) {
	static const char hex[] = "0123456789abcdef";
	for (unsigned char c : s) { out += hex[c >> 4]; out += hex[c & 0xF]; }
}

inline void fmtRegexVal(std::string_view s, std::string& out) {
	size_t sep = 	s.rfind('\0');
	out.push_back('"');
	appendJsonEscaped(out, (sep != std::string_view::npos) ? s.substr(0, sep) : s);
	if (sep != std::string_view::npos && sep + 1 < s.size()) {
		out += '|';
		appendJsonEscaped(out, std::string_view(s.data() + sep + 1, s.size() - sep - 1));
	}
	out += '"';
}

inline void fmtExtVal(int8_t type, const uint8_t* data, size_t len, std::string& out) {
	out += "__EXT__";
	char buf[8];
	snprintf(buf, sizeof(buf), "%d", static_cast<int>(type));
	out += buf;
	out += "__";
	out += encodeBase64(data, len);
}

inline void appendJsonToken(std::string& out, const asvJSONValue* v, bool allowNaNInfinity, int depth) {
	switch (v->type) {
		case asvJSONValue::NULL_VAL: out += "null"; break;
		case asvJSONValue::BOOL_VAL: out += (v->flag ? "true" : "false"); break;
		case asvJSONValue::INT: {
			char buf[32];
			auto [ptr, ec] = std::to_chars(buf, buf + sizeof(buf), v->num);
			if (ec == std::errc()) out.append(buf, ptr - buf);
			else out += '0';
			break;
		}
		case asvJSONValue::DOUBLE: {
			if (std::isnan(v->dbl) || std::isinf(v->dbl)) {
				if (allowNaNInfinity) { fmtNaNInfVal(v->dbl, true, out); break; }
				out += "null"; break;
			}
			// fmtDoubleValDot0 keeps an integral double a DOUBLE on re-decode
			// (and "-0.0" its sign): see the helper's comment for the convention.
			fmtDoubleValDot0(v->dbl, out);
			break;
		}
		case asvJSONValue::STRING: {
			if (v->raw_number) { out.append(v->str_data); break; }
			out.push_back('"');
			appendJsonEscaped(out, v->str_data);
			out.push_back('"');
			break;
		}
		case asvJSONValue::DATETIME: {
			out.push_back('"');
			fmtDateTimeVal(v->timestamp, v->datetime_ms, out, v->tz_offset_min);
			out.push_back('"');
			break;
		}
		case asvJSONValue::BINARY: {
			out += "{\"$binary\":{\"base64\":\"";
			out += encodeBase64(v->bin_data.data(), v->bin_data.size());
			out += "\",\"subType\":\"00\"}}";
			break;
		}
		case asvJSONValue::OBJECTID: {
			out += "{\"$oid\":\"";
			fmtObjectIdHexVal(v->str_data, out);
			out += "\"}";
			break;
		}
		case asvJSONValue::REGEX: {
			{
				// str_data is the canonical "pattern\0options". The views have to
				// be taken over the member string: v->str_data.substr(...) returns
				// a temporary std::string that dies at the end of the statement, so
				// both views pointed at freed memory -- and `opts`, which is read
				// only after more calls have reused that slot, was usually garbage
				// by then (options "i"/"im" were emitted as "\u0000"/"\u0000m").
				// substr() on a string_view yields a view, so nothing is copied and
				// nothing dangles; getRegexPattern()/getRegexOptions() use the same
				// std::string_view(data(), n) idiom.
				std::string_view sv(v->str_data);
				size_t sep = sv.rfind('\0');
				std::string_view pattern = (sep != std::string_view::npos) ? sv.substr(0, sep) : sv;
				std::string_view opts = (sep != std::string_view::npos) ? sv.substr(sep + 1) : std::string_view();
				out += "{\"$regex\":\"";
				appendJsonEscaped(out, pattern);
				out += "\"";
				if (!opts.empty()) {
					out += ",\"$options\":\"";
					appendJsonEscaped(out, opts);
					out += "\"";
				}
				out += "}";
			}
			break;
		}
		case asvJSONValue::TIMESTAMP: {
			out += "{\"$timestamp\":{\"t\":";
			char buf[32];
			auto [ptr, ec] = std::to_chars(buf, buf + sizeof(buf), v->num);
			if (ec == std::errc()) out.append(buf, ptr - buf);
			out += "}}";
			break;
		}
		case asvJSONValue::EXTENSION: {
			out += "{\"$binary\":{\"base64\":\"";
			out += encodeBase64(v->bin_data.data(), v->bin_data.size());
			char hex[3];
			snprintf(hex, sizeof(hex), "%02x", static_cast<uint8_t>(v->ext_type));
			out += "\",\"subType\":\"";
			out += hex;
			out += "\"}}";
			break;
		}
		case asvJSONValue::CUSTOM_TAG: {
			// Depth guard for callers that reach appendJsonToken directly (the
			// format encoders that emit JSON tokens themselves). Same rule as the
			// CUSTOM_TAG case in asvJSONValue::serialize: the tag recurses into its
			// payload, so an unbounded chain of them must degrade, not recurse
			// forever; the +1 keeps a tag that is the value of the deepest legal
			// container (level MAX+1) intact.
			if (depth > static_cast<int>(asvJSONValue::MAX_NESTING_DEPTH) + 1) { out += "null"; break; }
			out += "{\"$customTag\":{\"name\":\"";
			appendJsonEscaped(out, v->str_data);
			out += "\",\"value\":";
			if (v->custom_value) v->custom_value->serialize(out, allowNaNInfinity, depth + 1);
			else out += "null";
			out += "}}";
			break;
		}
		default: out += "null"; break;
	}
}


// ======================= Core inline definitions =======================

inline std::unique_ptr<asvJSONValue> cloneValueImpl(const asvJSONValue* v, int depth, size_t& nodes) {
	if (!v) return nullptr;
	// Node budget guards against memory exhaustion when cloning huge (wide)
	// trees that never hit the depth limit.
	if (++nodes > asvJSONValue::MAX_CLONE_NODES) return nullptr;
	if (depth > static_cast<int>(asvJSONValue::MAX_NESTING_DEPTH)) return nullptr;
	switch (v->type) {
		case asvJSONValue::NULL_VAL: return asvJSONValue::makeNull();
		case asvJSONValue::BOOL_VAL: return asvJSONValue::makeBool(v->flag);
		case asvJSONValue::INT: return asvJSONValue::makeInt(v->num);
		case asvJSONValue::DOUBLE: { auto c = asvJSONValue::makeDouble(v->dbl); if (c) c->is_float32 = v->is_float32; return c; }
		case asvJSONValue::STRING: { auto c = asvJSONValue::makeString(v->str_data.data(), v->str_data.size()); if (c) c->raw_number = v->raw_number; return c; }
		case asvJSONValue::DATETIME: return asvJSONValue::makeDateTime(v->timestamp, v->datetime_ms, v->tz_offset_min);
		case asvJSONValue::BINARY: return asvJSONValue::makeBinary(v->bin_data.data(), v->bin_data.size());
		case asvJSONValue::OBJECTID: return asvJSONValue::makeObjectId(v->str_data);
		case asvJSONValue::REGEX: {
			// Byte-exact str_data copy. The old split-at-rfind + makeRegex
			// round trip silently truncated at the FIRST NUL of a multi-NUL
			// str_data (reachable through the raw API), so cloneValue broke
			// the "clone == source" invariant for exactly those trees
			// (probe sw75; recognition paths now refuse NUL-bearing parts,
			// but raw nodes keep arbitrary bytes and must clone losslessly).
			auto c = asvJSONValue::makeRegex("x", nullptr);
			if (c) c->str_data = v->str_data;
			return c;
		}
		case asvJSONValue::TIMESTAMP: return asvJSONValue::makeTimestamp(v->num);
		case asvJSONValue::EXTENSION: return asvJSONValue::makeExtension(v->ext_type, v->bin_data.data(), v->bin_data.size());
		case asvJSONValue::CUSTOM_TAG: {
			auto c = std::make_unique<asvJSONValue>();
			c->type = asvJSONValue::CUSTOM_TAG;
			c->str_data = v->str_data;
			if (v->custom_value) {
				auto cv = cloneValueImpl(v->custom_value.get(), depth + 1, nodes);
				if (!cv) return nullptr;
				c->custom_value = std::move(cv);
			}
			return c;
		}
		case asvJSONValue::ARRAY: {
			auto a = asvJSONValue::makeArray();
			if (!a) return nullptr;
			if (v->arr) {
				a->arr->reserve(v->arr->size());
				for (const auto& elem : *v->arr) {
					auto cloned = cloneValueImpl(elem.get(), depth + 1, nodes);
					if (!cloned) return nullptr;
					a->arr->push_back(std::move(cloned));
				}
			}
			return a;
		}
		case asvJSONValue::OBJECT: {
			auto o = asvJSONValue::makeObject();
			if (!o) return nullptr;
			o->yaml_set = v->yaml_set;
			if (v->obj) {
#ifndef ASVJSON_USE_ORDERED_MAP
				o->obj->reserve(v->obj->size());
#endif
				for (const auto& [k, val] : *v->obj) {
					auto cloned = cloneValueImpl(val.get(), depth + 1, nodes);
					if (!cloned) return nullptr;
					o->obj->emplace(k, std::move(cloned));
				}
			}
			return o;
		}
	}
	return asvJSONValue::makeNull();
}

inline std::unique_ptr<asvJSONValue> cloneValue(const asvJSONValue* v, int depth) {
	size_t nodes = 0;
	return cloneValueImpl(v, depth, nodes);
}

// Structural equality for asvJSONValue

inline bool operator==(const asvJSONValue& a, const asvJSONValue& b) noexcept {
	// Iterative comparison with an explicit pair stack: the recursive form
	// overflowed the stack on deeply nested programmatically built trees
	// (only the parsers cap at MAX_NESTING_DEPTH; raw-API trees are
	// unbounded). An allocation failure returns false (conservative) rather
	// than crashing, matching the noexcept promise.
	using JP = std::pair<const asvJSONValue*, const asvJSONValue*>;
	std::vector<JP> work;
	try {
		work.emplace_back(&a, &b);
		while (!work.empty()) {
			const asvJSONValue& x = *work.back().first;
			const asvJSONValue& y = *work.back().second;
			work.pop_back();
			if (x.type != y.type) return false;
			switch (x.type) {
				case asvJSONValue::NULL_VAL: break;
				case asvJSONValue::BOOL_VAL: if (x.flag != y.flag) return false; break;
				case asvJSONValue::INT: if (x.num != y.num) return false; break;
				case asvJSONValue::DOUBLE: if (x.dbl != y.dbl) return false; break;
				case asvJSONValue::STRING: if (x.str_data != y.str_data || x.raw_number != y.raw_number) return false; break;
				case asvJSONValue::DATETIME: if (x.timestamp != y.timestamp || x.datetime_ms != y.datetime_ms || x.tz_offset_min != y.tz_offset_min) return false; break;
				case asvJSONValue::BINARY: if (x.bin_data != y.bin_data) return false; break;
				case asvJSONValue::OBJECTID: if (x.str_data != y.str_data) return false; break;
				case asvJSONValue::REGEX: if (x.str_data != y.str_data) return false; break;
				case asvJSONValue::TIMESTAMP: if (x.num != y.num) return false; break;
				case asvJSONValue::EXTENSION: if (x.ext_type != y.ext_type || x.bin_data != y.bin_data) return false; break;
				case asvJSONValue::CUSTOM_TAG:
					if (x.str_data != y.str_data) return false;
					if (static_cast<bool>(x.custom_value) != static_cast<bool>(y.custom_value)) return false;
					if (x.custom_value) work.emplace_back(x.custom_value.get(), y.custom_value.get());
					break;
				case asvJSONValue::ARRAY: {
					if (!x.arr || !y.arr) { if (x.arr != y.arr) return false; break; }
					if (x.arr->size() != y.arr->size()) return false;
					for (size_t i = 0; i < x.arr->size(); i++) {
						if (!(*x.arr)[i] || !(*y.arr)[i]) { if ((*x.arr)[i] != (*y.arr)[i]) return false; continue; }
						work.emplace_back((*x.arr)[i].get(), (*y.arr)[i].get());
					}
					break;
				}
				case asvJSONValue::OBJECT: {
					if (x.yaml_set != y.yaml_set) return false;
					if (!x.obj || !y.obj) { if (x.obj != y.obj) return false; break; }
					if (x.obj->size() != y.obj->size()) return false;
					for (const auto& [k, v] : *x.obj) {
						auto it = mapFind(*y.obj, k);
						if (it == y.obj->end()) return false;
						if (!v || !it->second) { if (v != it->second) return false; continue; }
						work.emplace_back(v.get(), it->second.get());
					}
					break;
				}
				default: return false;
			}
		}
	} catch (...) {
		return false; // work-stack allocation failed: conservative inequality
	}
	return true;
}

inline bool operator!=(const asvJSONValue& a, const asvJSONValue& b) noexcept {
	return !(a == b);
}

// JSON Pointer (RFC 6901) escaping for a single reference token: per the spec,
// '~' -> "~0" and '/' -> "~1" (escape order: '~' first, then '/').
inline std::string jsonPointerEscaped(std::string_view seg) {
	std::string out;
	out.reserve(seg.size());
	for (char c : seg) {
		if (c == '~') { out += "~0"; }
		else if (c == '/') { out += "~1"; }
		else out += c;
	}
	return out;
}

// Diff implementation: records operations needed to transform 'a' into 'b'
inline void diffImpl(const asvJSONValue& a, const asvJSONValue& b, std::string path, asvJSONValue& patch, int depth) {
	if (a == b) return;
	// The recursion follows PAIRED containers; programmatically deep trees
	// (raw API, no MAX_NESTING_DEPTH cap) used to overflow the stack here.
	// Past the parsers' limit the subtree could not be cloned into an
	// operation anyway (cloneValue fails past MAX), so stop descending,
	// same silent-degradation style as the `if (!op) return;` guards.
	if (depth > static_cast<int>(asvJSONValue::MAX_NESTING_DEPTH)) return;

	// A yaml_set flag difference between two otherwise member-identical OBJECTs is
	// invisible to the member-wise recursion below (the flag is not a member), so
	// the diff would come back EMPTY while operator== reports the trees unequal -
	// a violation of the "empty diff <=> equal trees" invariant. The flag has no
	// member spelling, so replace the whole subtree: cloneValue keeps the flag and
	// the patch TEXT carries the {"$set":[...]} envelope the parser re-recognizes.
	// This single guard covers the root, an object child and an array element
	// uniformly because every recursion re-enters here.
	if (a.type == asvJSONValue::OBJECT && b.type == asvJSONValue::OBJECT &&
	    a.obj && b.obj && a.yaml_set != b.yaml_set) {
		auto cv = cloneValue(&b);
		if (!cv) return;
		auto op = asvJSONValue::makeObject();
		if (!op) return;
		op->emplace("op", asvJSONValue::makeStringView("replace"));
		op->emplace("path", asvJSONValue::makeString(path.data(), path.size()));
		op->emplace("value", std::move(cv));
		patch.push(std::move(op));
		return;
	}

	// If both are objects, recurse into shared keys
	if (a.type == asvJSONValue::OBJECT && b.type == asvJSONValue::OBJECT && a.obj && b.obj) {
		// Keys in a but not in b  ->  remove
		for (const auto& [k, v] : *a.obj) {
			auto it = mapFind(*b.obj, k);
			if (it == b.obj->end()) {
				std::string removePath = path + "/" + jsonPointerEscaped(k);
				auto op = asvJSONValue::makeObject();
				if (!op) return;
				op->emplace("op", asvJSONValue::makeStringView("remove"));
				op->emplace("path", asvJSONValue::makeString(removePath.data(), removePath.size()));
				patch.push(std::move(op));
			}
		}
		// Keys in b  -  add or replace or recurse
		for (const auto& [k, v] : *b.obj) {
			if (!v) continue;
			auto it = mapFind(*a.obj, k);
			std::string childPath = path + "/" + jsonPointerEscaped(k);
			if (it == a.obj->end() || !it->second) {
				auto cv = cloneValue(v.get());
				if (!cv) return;
				auto op = asvJSONValue::makeObject();
				if (!op) return;
				op->emplace("op", asvJSONValue::makeStringView("add"));
				op->emplace("path", asvJSONValue::makeString(childPath.data(), childPath.size()));
				op->emplace("value", std::move(cv));
				patch.push(std::move(op));
			} else if (it->second->type == asvJSONValue::OBJECT && v->type == asvJSONValue::OBJECT) {
				diffImpl(*it->second, *v, childPath, patch, depth + 1);
			} else if (*it->second != *v) {
				auto cv = cloneValue(v.get());
				if (!cv) return;
				auto op = asvJSONValue::makeObject();
				if (!op) return;
				op->emplace("op", asvJSONValue::makeStringView("replace"));
				op->emplace("path", asvJSONValue::makeString(childPath.data(), childPath.size()));
				op->emplace("value", std::move(cv));
				patch.push(std::move(op));
			}
		}
		return;
	}
	// Both arrays  -  recurse by index
	if (a.type == asvJSONValue::ARRAY && b.type == asvJSONValue::ARRAY && a.arr && b.arr) {
		size_t maxLen = a.arr->size() > b.arr->size() ? a.arr->size() : b.arr->size();
		// RFC 6902 section 4.2: a "remove" op SHIFTS every later element one slot
		// to the left. Dropping a trailing run therefore has to be emitted from
		// the END backwards - ascending indices made the patch unappliable as
		// soon as more than one element was removed ([1,2,3,4] -> [1] used to
		// produce remove /1, /2, /3, and the last one no longer existed after
		// the first two shifts). Removals are collected here and flushed in
		// reverse order after the loop.
		std::vector<std::string> trailingRemoves;
		for (size_t i = 0; i < maxLen; i++) {
			std::string idxPath = path + "/" + std::to_string(i);
			bool aHas = i < a.arr->size();
			bool bHas = i < b.arr->size();
			if (aHas && bHas && (*a.arr)[i] && (*b.arr)[i]) {
				if ((*a.arr)[i]->type == asvJSONValue::OBJECT && (*b.arr)[i]->type == asvJSONValue::OBJECT) {
					diffImpl(*(*a.arr)[i], *(*b.arr)[i], idxPath, patch, depth + 1);
				} else if (*(*a.arr)[i] != *(*b.arr)[i]) {
					auto cv = cloneValue((*b.arr)[i].get());
					if (!cv) return;
					auto op = asvJSONValue::makeObject();
					if (!op) return;
					op->emplace("op", asvJSONValue::makeStringView("replace"));
					op->emplace("path", asvJSONValue::makeString(idxPath.data(), idxPath.size()));
					op->emplace("value", std::move(cv));
					patch.push(std::move(op));
				}
			} else if (!aHas && bHas) {
				auto cv = cloneValue((*b.arr)[i].get());
				if (!cv) return;
				auto op = asvJSONValue::makeObject();
				if (!op) return;
				op->emplace("op", asvJSONValue::makeStringView("add"));
				op->emplace("path", asvJSONValue::makeString(idxPath.data(), idxPath.size()));
				op->emplace("value", std::move(cv));
				patch.push(std::move(op));
			} else if (aHas && !bHas) {
				trailingRemoves.push_back(idxPath);
			}
		}
		for (auto it = trailingRemoves.rbegin(); it != trailingRemoves.rend(); ++it) {
			auto op = asvJSONValue::makeObject();
			if (!op) return;
			op->emplace("op", asvJSONValue::makeStringView("remove"));
			op->emplace("path", asvJSONValue::makeString(it->data(), it->size()));
			patch.push(std::move(op));
		}
		return;
	}
	// Different types or scalars  ->  replace
	{
		auto cv = cloneValue(&b);
		if (!cv) return;
		auto op = asvJSONValue::makeObject();
		if (!op) return;
		op->emplace("op", asvJSONValue::makeStringView("replace"));
		op->emplace("path", asvJSONValue::makeString(path.data(), path.size()));
		op->emplace("value", std::move(cv));
		patch.push(std::move(op));
	}
}

// JSON Pointer, Merge, Patch

// RFC 6901 makes a lone '~' (not followed by '0' or '1') an INVALID token;
// this decoder keeps it literal - a documented lenient superset, so a "~"
// key is addressable as both "/~0" and "/~", and get/remove/set agree
// (probe sw93: 20k random trees x 18 paths matched an RFC 6901 model
// everywhere except this intentional deviation; pinned by
// testPointerLenientTilde).
inline std::string decodeJSONPointerKey(std::string_view seg) {
	std::string out;
	out.reserve(seg.size());
	for (size_t i = 0; i < seg.size(); i++) {
		if (seg[i] == '~' && i + 1 < seg.size()) {
			if (seg[i + 1] == '0') { out += '~'; i++; }
			else if (seg[i + 1] == '1') { out += '/'; i++; }
			else out += '~';
		} else {
			out += seg[i];
		}
	}
	return out;
}


inline asvJSONValue* asvJSON::getByPointer(std::string_view ptr) {
	if (!root) return nullptr;
	if (ptr.empty() || ptr == "/") return root.get();
	if (ptr[0] != '/') return nullptr;
	asvJSONValue* cur = root.get();
	size_t start = 1;
	while (start < ptr.size()) {
		if (!cur) return nullptr;
		size_t slash = ptr.find('/', start);
		std::string_view seg = (slash == std::string_view::npos) ? ptr.substr(start) : ptr.substr(start, slash - start);
		if (cur->type == asvJSONValue::OBJECT && cur->obj) {
			std::string key = decodeJSONPointerKey(seg);
			auto it = mapFind(*cur->obj, key);
			if (it == cur->obj->end()) return nullptr;
			cur = it->second.get();
		} else if (cur->type == asvJSONValue::ARRAY && cur->arr) {
			if (!isArrayIndex(seg)) return nullptr;
			size_t idx = 0;
			auto [p, ec] = std::from_chars(seg.data(), seg.data() + seg.size(), idx);
			if (ec != std::errc() || idx >= cur->arr->size()) return nullptr;
			cur = (*cur->arr)[idx].get();
		} else return nullptr;
		start = (slash == std::string_view::npos) ? ptr.size() : slash + 1;
	}
	// RFC 6901: a trailing '/' is an empty reference token (object member ""
	// in objects, invalid for arrays/scalars).
	if (cur && start >= ptr.size() && !ptr.empty() && ptr.back() == '/') {
		if (cur->type == asvJSONValue::OBJECT && cur->obj) {
			auto it = mapFind(*cur->obj, "");
			cur = (it != cur->obj->end()) ? it->second.get() : nullptr;
		} else {
			cur = nullptr;
		}
	}
	return cur;
}

inline const asvJSONValue* asvJSON::getByPointer(std::string_view ptr) const {
	return const_cast<asvJSON*>(this)->getByPointer(ptr);
}

// Container-chain depth of a value: scalars add 0 levels, OBJECT/ARRAY/CUSTOM_TAG
// add one level plus the deepest child. Recursion is bounded by `limit` frames
// (the helper returns limit+1 as soon as the cap is crossed), so it is safe to
// call even on an unbounded composed tree.
inline int valueContainerDepth(const asvJSONValue* v, int limit) {
	if (!v) return 0;
	if (v->type != asvJSONValue::OBJECT && v->type != asvJSONValue::ARRAY && v->type != asvJSONValue::CUSTOM_TAG) return 0;
	if (limit <= 0) return limit + 1;
	int m = 0;
	if (v->type == asvJSONValue::OBJECT) {
		if (v->obj) for (const auto& kv : *v->obj) {
			int d = valueContainerDepth(kv.second.get(), limit - 1);
			if (d > m) m = d;
			if (m >= limit) return limit + 1;
		}
	} else if (v->type == asvJSONValue::ARRAY) {
		if (v->arr) for (const auto& e : *v->arr) {
			int d = valueContainerDepth(e.get(), limit - 1);
			if (d > m) m = d;
			if (m >= limit) return limit + 1;
		}
	} else {
		m = valueContainerDepth(v->custom_value.get(), limit - 1);
	}
	return m + 1;
}

inline bool asvJSON::setByPointer(std::string_view ptr, std::unique_ptr<asvJSONValue> value) {
	return setByPointerRFC(ptr, std::move(value), 0);
}

inline bool asvJSON::setByPointerRFC(std::string_view ptr, std::unique_ptr<asvJSONValue> value, int mode) {
	if (!value) return false; // a null node would be dereferenced by every later tree walk
	if (ptr.empty() || ptr == "/") { root = std::move(value); dirty_ = true; return true; } // root replacement keeps the documented raw-API behavior: a programmatically deep tree is safe here (iterative destructor, guarded walkers), and applyPatch can never route an over-deep value through this branch because its cloneValue caps at MAX_NESTING_DEPTH (null value -> early false)
	if (ptr[0] != '/') return false;
	if (!root) {
		size_t nextSlash = ptr.find('/', 1);
		std::string_view firstSeg = (nextSlash == std::string_view::npos) ? ptr.substr(1) : ptr.substr(1, nextSlash - 1);
		if (isArrayIndex(firstSeg) || firstSeg == "-") {
			root = asvJSONValue::makeArray();
		} else {
			root = asvJSONValue::makeObject();
		}
		if (!root) return false;
	}
	asvJSONValue* cur = root.get();
	size_t start = 1;
	int levels = 0; // segment count == container depth being entered/created
	while (start < ptr.size()) {
		// Depth guard: every segment enters or CREATES a container level, so
		// a hostile pointer (applyPatch takes paths straight from parsed
		// attacker JSON) could build a millions-deep chain that no parser
		// could ever produce, and the recursive destructor/serializer/clone
		// would overflow the stack. Cap at MAX_NESTING_DEPTH segments - the
		// same 48-container ceiling every parser enforces.
		if (++levels > static_cast<int>(asvJSONValue::MAX_NESTING_DEPTH)) return false;
		size_t slash = ptr.find('/', start);
		std::string_view seg = (slash == std::string_view::npos) ? ptr.substr(start) : ptr.substr(start, slash - start);
		bool isLast = (slash == std::string_view::npos);
		// The value's own container chain extends BELOW the segment level, so
		// the composed tree (segments + chain) must also fit the parser
		// ceiling: a scalar at MAX segments is the pinned-legal shape, an
		// array there would be container no. MAX+1 no parser can produce.
		if (isLast) {
			int cap = static_cast<int>(asvJSONValue::MAX_NESTING_DEPTH) - static_cast<int>(levels);
			if (valueContainerDepth(value.get(), cap) > cap) return false;
		}
		if (cur->type == asvJSONValue::OBJECT && cur->obj) {
			std::string key = decodeJSONPointerKey(seg);
			// public-writer key cap (mirrors setValue): a decoded segment past
			// MAX_STRING_LEN can never be read back by any decoder
			if (!asvJSONValue::checkStringLen(key.size())) return false;
			if (isLast) {
				auto it2 = mapFind(*cur->obj, key);
				if (it2 == cur->obj->end()) {
					// RFC 6902 "replace": the target location MUST exist.
					if (mode == 2) return false;
					if (!asvJSONValue::checkObjectSize(cur->obj->size() + 1)) return false;
				}
				cur->obj->insert_or_assign(std::move(key), std::move(value));
				dirty_ = true;
				return true;
			}
			auto it = mapFind(*cur->obj, key);
			if (it != cur->obj->end()) {
				cur = it->second.get();
			} else if (mode != 0) {
				// RFC 6902: the target location's PARENT must exist. The raw
				// setByPointer creates intermediate containers (its documented
				// convenience), applyPatch must not silently build a chain of
				// containers the patch never named (mode 1/2 land here).
				return false;
			} else {
				size_t nextSlash = ptr.find('/', slash + 1);
				std::string_view nextSeg = (nextSlash == std::string_view::npos)
					? ptr.substr(slash + 1)
					: ptr.substr(slash + 1, nextSlash - slash - 1);
				if (isArrayIndex(nextSeg) || nextSeg == "-") {
					auto nextArr = asvJSONValue::makeArray();
					if (!nextArr) return false;
					if (!asvJSONValue::checkObjectSize(cur->obj->size() + 1)) return false;
					auto* nextPtr = nextArr.get();
					cur->obj->emplace(std::move(key), std::move(nextArr));
					cur = nextPtr;
				} else {
					auto nextObj = asvJSONValue::makeObject();
					if (!nextObj) return false;
					if (!asvJSONValue::checkObjectSize(cur->obj->size() + 1)) return false;
					auto* nextPtr = nextObj.get();
					cur->obj->emplace(std::move(key), std::move(nextObj));
					cur = nextPtr;
				}
			}
		} else if (cur->type == asvJSONValue::ARRAY && cur->arr) {
			if (seg == "-") {
				// "-" names the (nonexistent) element after the last one: legal for
				// "add", invalid for RFC 6902 "replace".
				if (!isLast || mode == 2) return false;
				if (!asvJSONValue::checkArraySize(cur->arr->size() + 1)) return false;
				cur->arr->push_back(std::move(value));
				dirty_ = true;
				return true;
			}
			if (!isArrayIndex(seg)) return false;
			size_t idx = 0;
			auto [p, ec] = std::from_chars(seg.data(), seg.data() + seg.size(), idx);
			if (ec != std::errc()) return false;
			if (isLast) {
				// RFC 6902: "add" at an index past the end APPENDS (4.1), and
				// "replace" requires the target to exist (4.3). Only the raw API
				// pads the gap with nulls (pinned by testSetByPointerArrayExpand) -
				// under applyPatch that padding was the amplification vector: a
				// 40-byte patch grew an array to a MAX_ARRAY_SIZE wall of nulls.
				if (mode == 1 && idx > cur->arr->size()) idx = cur->arr->size();
				if (mode == 2 && idx >= cur->arr->size()) return false;
				if (mode == 1 && idx < cur->arr->size()) {
					// RFC 6902 4.1: "add" at an EXISTING index inserts and shifts
					// the tail right (the raw API replaces in place).
					if (!asvJSONValue::checkArraySize(cur->arr->size() + 1)) return false;
					cur->arr->insert(cur->arr->begin() + static_cast<ptrdiff_t>(idx), std::move(value));
					dirty_ = true;
					return true;
				}
				if (idx >= cur->arr->size()) {
					if (mode != 0 || idx == cur->arr->size()) {
						if (!asvJSONValue::checkArraySize(cur->arr->size() + 1)) return false;
						cur->arr->push_back(std::move(value));
						dirty_ = true;
						return true;
					}
					if (idx >= asvJSONValue::MAX_ARRAY_SIZE) return false;
					// Growing an array via a JSON Pointer leaves a gap that JSON
					// cannot represent; pad the missing slots with real null values
					// so serializers and traversals never encounter empty elements.
					size_t old = cur->arr->size();
					cur->arr->resize(idx + 1);
					for (size_t gi = old; gi < idx; ++gi) {
						auto nv = asvJSONValue::makeNull();
						if (!nv) return false;
						(*cur->arr)[gi] = std::move(nv);
					}
				}
				(*cur->arr)[idx] = std::move(value);
				dirty_ = true;
				return true;
			}
			if (idx >= cur->arr->size()) return false;
			cur = (*cur->arr)[idx].get();
		} else return false;
		start = (slash == std::string_view::npos) ? ptr.size() : slash + 1;
	}
	// The loop ended WITHOUT writing: the pointer's last segment is the EMPTY
	// token (trailing '/'). getByPointer reads "/x/" as member "" of x (RFC
	// 6901); the writers used to disagree - set returned false (a member the
	// reader could see but nobody could create) and remove claimed success
	// without erasing anything. The empty token adds no container level, so
	// the depth accounting stays at `levels`.
	if (cur->type == asvJSONValue::OBJECT && cur->obj) {
		int cap = static_cast<int>(asvJSONValue::MAX_NESTING_DEPTH) - levels;
		if (cap < 0 || valueContainerDepth(value.get(), cap) > cap) return false;
		std::string emptyKey;
		auto it2 = mapFind(*cur->obj, std::string_view(emptyKey));
		if (it2 == cur->obj->end()) {
			if (mode == 2) return false;
			if (!asvJSONValue::checkObjectSize(cur->obj->size() + 1)) return false;
		}
		cur->obj->insert_or_assign(std::move(emptyKey), std::move(value));
		dirty_ = true;
		return true;
	}
	return false;
}

inline bool asvJSON::removeByPointer(std::string_view ptr) {
	if (ptr.empty() || ptr == "/") { clear(); return true; }
	if (ptr[0] != '/') return false;
	if (!root) return false;
	// NOTE: no blanket `ptr == "/-"` rejection here. RFC 6901 makes "-" special
	// only as an ARRAY index; for an OBJECT root, member "-" is an ordinary key
	// that getByPointer reads and setByPointerRFC writes - removeByPointer used
	// to refuse it (a member that could be seen and replaced but never removed;
	// applyPatch "remove"/"move" on "/-" failed). Nested "/a/-" was never
	// blocked, so the guard was also depth-inconsistent. The loop below rejects
	// "-" on arrays via isArrayIndex, which is the correct place.
	asvJSONValue* cur = root.get();
	size_t start = 1;
	while (start < ptr.size()) {
		size_t slash = ptr.find('/', start);
		std::string_view seg = (slash == std::string_view::npos) ? ptr.substr(start) : ptr.substr(start, slash - start);
		bool isLast = (slash == std::string_view::npos);
		if (cur->type == asvJSONValue::OBJECT && cur->obj) {
			std::string key = decodeJSONPointerKey(seg);
			if (isLast) {
				auto it = mapFind(*cur->obj, key);
				if (it == cur->obj->end()) return false;
				cur->obj->erase(it);
				dirty_ = true;
				return true;
			}
			auto it = mapFind(*cur->obj, key);
			if (it == cur->obj->end()) return false;
			cur = it->second.get();
		} else if (cur->type == asvJSONValue::ARRAY && cur->arr) {
			if (!isArrayIndex(seg)) return false;
			size_t idx = 0;
			auto [p, ec] = std::from_chars(seg.data(), seg.data() + seg.size(), idx);
			if (ec != std::errc() || idx >= cur->arr->size()) return false;
			if (isLast) {
				cur->arr->erase(cur->arr->begin() + static_cast<ptrdiff_t>(idx));
				dirty_ = true;
				return true;
			}
			cur = (*cur->arr)[idx].get();
		} else return false;
		start = (slash == std::string_view::npos) ? ptr.size() : slash + 1;
	}
	// Trailing '/' (RFC 6901 empty final token): "/x/" names member "" of x,
	// matching getByPointer. This used to `return true` WITHOUT removing
	// anything, so {"op":"remove","path":"/arr/"} made applyPatch() report
	// success and silently change nothing. Arrays have no empty index: reject.
	if (cur && cur->type == asvJSONValue::OBJECT && cur->obj) {
		auto it = mapFind(*cur->obj, std::string_view());
		if (it != cur->obj->end()) {
			cur->obj->erase(it);
			dirty_ = true;
			return true;
		}
	}
	return false;
}

// Merge & Patch

// RFC 7396 insert semantics: Target[k] = MergePatch(undefined, v). A patch
// OBJECT materializes recursively with EVERY null-valued member removed at
// every level (the old plain clone kept them: {"a":{"b":null}} inserted into
// {} produced {"a":{"b":null}}, not the RFC's {"a":{}}). Non-object values
// (arrays included) are copied verbatim - a null inside an ARRAY is data.
// A yaml_set OBJECT is copied verbatim too: its null members ARE the set
// content (the envelope text is {"$set":["a","b"]}), not deletion commands -
// stripping them destroyed the set (probe sw143: {"set":{"$set":["a","b"]}}
// merged into {"keep":1} gave "set":{} and lost the flag).
// Depth past MAX_NESTING_DEPTH drops the subtree (cloneValue returns null,
// the same silent-degradation style as the OOM skips).
inline std::unique_ptr<asvJSONValue> mergePatchInsert(const asvJSONValue* v, int depth) {
	if (!v) return nullptr;
	if (v->type != asvJSONValue::OBJECT || !v->obj || v->yaml_set ||
	    depth > static_cast<int>(asvJSONValue::MAX_NESTING_DEPTH))
		return cloneValue(v);
	auto o = asvJSONValue::makeObject();
	if (!o) return nullptr;
	for (const auto& [k, x] : *v->obj) {
		if (!x || x->type == asvJSONValue::NULL_VAL) continue;
		if (!asvJSONValue::checkObjectSize(o->obj->size() + 1)) break;
		auto c = mergePatchInsert(x.get(), depth + 1);
		if (c) o->obj->insert_or_assign(k, std::move(c));
	}
	return o;
}

// Returns false when a growth cap refused a NEW member (the caller records
// lastError). Every other write path (parse, applyPatch, setByPointer, the
// decoders) enforces MAX_OBJECT_SIZE; merge was the outlier - a document
// merged key-by-key could grow a target past MAX_OBJECT_SIZE with no error.
// A subtree past MAX_NESTING_DEPTH is still a silent drop (an over-deep
// cloneValue returns null, same style as the OOM `if (c)` skips).
inline bool mergePatchRecursive(asvJSONValue* target, const asvJSONValue* patch, int depth) {
	if (!target || !patch) return true;
	if (depth > static_cast<int>(asvJSONValue::MAX_NESTING_DEPTH)) return true;
	if (patch->type != asvJSONValue::OBJECT || !patch->obj) {
		return true;
	}
	if (target->type != asvJSONValue::OBJECT || !target->obj) {
		return true;
	}
	bool ok = true;
	for (const auto& [k, v] : *patch->obj) {
		if (v->type == asvJSONValue::NULL_VAL) {
			target->obj->erase(k);
			continue;
		}
		auto it = mapFind(*target->obj, k);
		if (it != target->obj->end() && it->second->type == asvJSONValue::OBJECT &&
		    v->type == asvJSONValue::OBJECT && !v->yaml_set) {
			if (!mergePatchRecursive(it->second.get(), v.get(), depth + 1)) ok = false;
		} else {
			if (it == target->obj->end() && !asvJSONValue::checkObjectSize(target->obj->size() + 1)) { ok = false; continue; }
			auto c = mergePatchInsert(v.get(), depth + 1);
			if (c) target->obj->insert_or_assign(k, std::move(c));
		}
	}
	return ok;
}


inline void asvJSON::merge(const asvJSON& other) {
	lastError.clear();
	if (!other.root) return;
	if (!root || root->type != asvJSONValue::OBJECT) {
		// RFC 7396: a non-object target is REPLACED by the merge result - for
		// an OBJECT patch that is MergePatch({}, patch), i.e. with every
		// null-valued member stripped at every level (a raw clone used to keep
		// them, diverging from applyMergePatch on the same input).
		auto c = mergePatchInsert(other.root.get(), 0);
		if (c) { root = std::move(c); dirty_ = true; }
		return;
	}
	const asvJSONValue* patch = other.root.get();
	if (!patch || patch->type != asvJSONValue::OBJECT || !patch->obj) {
		auto c = cloneValue(patch);
		if (c) { root = std::move(c); dirty_ = true; }
		return;
	}
	if (patch->yaml_set) {
		// The patch root is a set: an opaque value, replace wholesale (the
		// member loop below would read its null-valued members as deletes).
		auto c = cloneValue(patch);
		if (c) { root = std::move(c); dirty_ = true; }
		return;
	}
	for (const auto& [k, v] : *patch->obj) {
		if (v->type == asvJSONValue::NULL_VAL) {
			root->obj->erase(k);
			continue;
		}
		auto it = mapFind(*root->obj, k);
		if (it != root->obj->end() && it->second->type == asvJSONValue::OBJECT &&
		    v->type == asvJSONValue::OBJECT && !v->yaml_set) {
			if (!mergePatchRecursive(it->second.get(), v.get(), 0)) lastError = "merge: object too large";
		} else {
			if (it == root->obj->end() && !asvJSONValue::checkObjectSize(root->obj->size() + 1)) {
				lastError = "merge: object too large";
				continue;
			}
			auto c = mergePatchInsert(v.get(), 1);
			if (c) root->obj->insert_or_assign(k, std::move(c));
		}
	}
	dirty_ = true;
}

inline asvJSON asvJSON::applyMergePatch(const asvJSON& patch, int depth) const {
	asvJSON result = *this;
	if (!patch.root) return result;
	if (depth > static_cast<int>(asvJSONValue::MAX_NESTING_DEPTH)) return result;
	const asvJSONValue* p = patch.root.get();
	if (p->type != asvJSONValue::OBJECT || !p->obj) {
		auto c = cloneValue(p);
		if (c) result.root = std::move(c);
		return result;
	}
	if (p->yaml_set) {
		// Root-level set: an opaque patch value, it REPLACES the document
		// (same rule as merge(), see the mergePatchInsert comment).
		auto c = cloneValue(p);
		if (c) result.root = std::move(c);
		return result;
	}
	if (!result.root || result.root->type != asvJSONValue::OBJECT || !result.root->obj) {
		auto o = asvJSONValue::makeObject();
		if (!o) return result;
		result.root = std::move(o);
	}
	for (const auto& [k, v] : *p->obj) {
		if (v->type == asvJSONValue::NULL_VAL) {
			if (result.root->obj) result.root->obj->erase(k);
		} else {
			auto it = mapFind(*result.root->obj, k);
			if (it != result.root->obj->end() && it->second->type == asvJSONValue::OBJECT &&
			    v->type == asvJSONValue::OBJECT && !v->yaml_set) {
				if (!mergePatchRecursive(it->second.get(), v.get(), depth + 1)) result.lastError = "merge: object too large";
			} else {
				if (it == result.root->obj->end() && !asvJSONValue::checkObjectSize(result.root->obj->size() + 1)) {
					result.lastError = "merge: object too large";
					continue;
				}
				auto c = mergePatchInsert(v.get(), depth + 1);
				if (c) result.root->obj->insert_or_assign(k, std::move(c));
			}
		}
	}
	return result;
}

inline bool valuesEqual(const asvJSONValue* a, const asvJSONValue* b, int depth = 0) {
	if (!a && !b) return true;
	if (!a || !b) return false;
	if (depth > static_cast<int>(asvJSONValue::MAX_NESTING_DEPTH)) return false;
	if (a->type != b->type) return false;
	switch (a->type) {
		case asvJSONValue::NULL_VAL: return true;
		case asvJSONValue::BOOL_VAL: return a->flag == b->flag;
		case asvJSONValue::INT: return a->num == b->num;
		case asvJSONValue::DOUBLE: return a->dbl == b->dbl;
		// raw_number is part of the JSON identity here, matching operator==:
		// a STRING holding an out-of-range numeric LITERAL ("18446744073709551615")
		// is a NUMBER in the document, and "test"/"const" must not report it
		// equal to a quoted string of the same text (RFC 6902 compares JSON
		// values; number != string).
		case asvJSONValue::STRING: return a->raw_number == b->raw_number && a->str_data == b->str_data;
		case asvJSONValue::DATETIME: return a->timestamp == b->timestamp && a->datetime_ms == b->datetime_ms && a->tz_offset_min == b->tz_offset_min;
		case asvJSONValue::BINARY: return a->bin_data == b->bin_data;
		case asvJSONValue::OBJECTID: return a->str_data == b->str_data;
		case asvJSONValue::TIMESTAMP: return a->num == b->num;
		case asvJSONValue::REGEX: return a->str_data == b->str_data;
		case asvJSONValue::EXTENSION: return a->ext_type == b->ext_type && a->bin_data == b->bin_data;
		case asvJSONValue::CUSTOM_TAG: {
			if (a->str_data != b->str_data) return false;
			if (static_cast<bool>(a->custom_value) != static_cast<bool>(b->custom_value)) return false;
			if (a->custom_value) return valuesEqual(a->custom_value.get(), b->custom_value.get(), depth + 1);
			return true;
		}
		case asvJSONValue::ARRAY: {
			if (static_cast<bool>(a->arr) != static_cast<bool>(b->arr)) return false;
			if (a->arr && b->arr) {
				if (a->arr->size() != b->arr->size()) return false;
				for (size_t i = 0; i < a->arr->size(); i++)
					if (!valuesEqual((*a->arr)[i].get(), (*b->arr)[i].get(), depth + 1)) return false;
			}
			return true;
		}
		case asvJSONValue::OBJECT: {
			if (static_cast<bool>(a->obj) != static_cast<bool>(b->obj)) return false;
			// A YAML set and a plain object with the same members are NOT equal
			// (same rule as operator== and cloneValue fidelity).
			if (a->yaml_set != b->yaml_set) return false;
			if (a->obj && b->obj) {
				if (a->obj->size() != b->obj->size()) return false;
				for (const auto& [k, v] : *a->obj) {
					auto it = mapFind(*b->obj, k);
					if (it == b->obj->end()) return false;
					if (!valuesEqual(v.get(), it->second.get(), depth + 1)) return false;
				}
			}
			return true;
		}
	}
	return false;
}


inline bool asvJSON::applyPatch(const asvJSON& patch) {
	if (!patch.root) return false;
	const asvJSONValue* p = patch.root.get();
	if (!p || p->type != asvJSONValue::ARRAY || !p->arr) return false;
	for (const auto& elem : *p->arr) {
		if (!elem || elem->type != asvJSONValue::OBJECT || !elem->obj) return false;
		auto opIt = mapFind(*elem->obj, std::string_view("op"));
		auto pathIt = mapFind(*elem->obj, std::string_view("path"));
		if (opIt == elem->obj->end() || pathIt == elem->obj->end()) return false;
		if (opIt->second->type != asvJSONValue::STRING || pathIt->second->type != asvJSONValue::STRING) return false;
		std::string_view op = opIt->second->str_data;
		std::string_view path = pathIt->second->str_data;
		if (op == "add" || op == "replace") {
			auto valIt = mapFind(*elem->obj, std::string_view("value"));
			if (valIt == elem->obj->end()) return false;
			// RFC 6902 semantics, not the raw setByPointer ones: "add" at an
			// array index past the end appends (no null padding), "replace"
			// requires the target to exist.
			if (!setByPointerRFC(path, cloneValue(valIt->second.get()), op == "add" ? 1 : 2)) return false;
		} else if (op == "remove") {
			if (!removeByPointer(path)) return false;
		} else if (op == "move" || op == "copy") {
			auto fromIt = mapFind(*elem->obj, std::string_view("from"));
			if (fromIt == elem->obj->end() || fromIt->second->type != asvJSONValue::STRING) return false;
			auto* fromVal = getByPointer(fromIt->second->str_data);
			if (!fromVal) return false;
			// Placement guard BEFORE any mutation: destination segments plus the
			// source's container chain must fit the parser ceiling. setByPointer
			// rejects an over-deep placement too, but for "move" that rejection
			// runs AFTER removeByPointer has already deleted the source, and a
			// patch of individually-legal moves could wrap the chain into a fresh
			// 48-level path again and again - every op within the segment cap,
			// the composed tree unbounded (silent null-truncation on serialize).
			size_t segs = 0;
			for (size_t s = 1; s < path.size(); ) {
				segs++;
				size_t sl = path.find('/', s);
				if (sl == std::string_view::npos) break;
				s = sl + 1;
			}
			int cap = static_cast<int>(asvJSONValue::MAX_NESTING_DEPTH) - static_cast<int>(segs);
			if (cap < 0 || valueContainerDepth(fromVal, cap) > cap) return false;
			if (op == "move") {
				auto fromClone = cloneValue(fromVal);
				auto restoreClone = cloneValue(fromVal);
				if (!removeByPointer(fromIt->second->str_data)) return false;
				// "move"/"copy" ride RFC 6902 "add" semantics at the destination
				// (append past the end, no null padding). If the destination is
				// rejected (missing parent since wave 65, container cap), put
				// the source back - applyPatch must never leave the document
				// half-written by a failed op. Insertion order of an object
				// member may shift (operator== is order-insensitive); an array
				// index is restored exactly.
				if (!setByPointerRFC(path, std::move(fromClone), 1)) {
					setByPointerRFC(fromIt->second->str_data, std::move(restoreClone), 1);
					return false;
				}
			} else {
				if (!setByPointerRFC(path, cloneValue(fromVal), 1)) return false;
			}
		} else if (op == "test") {
			auto valIt = mapFind(*elem->obj, std::string_view("value"));
			if (valIt == elem->obj->end()) return false;
			auto* target = getByPointer(path);
			if (!target || !valuesEqual(target, valIt->second.get())) return false;
		} else return false;
	}
	return true;
}

// Wrapper definitions for format methods (bodies in their respective headers)
inline std::vector<uint8_t> asvJSON::toMessagePack() const {
	std::vector<uint8_t> out;
	if (root) root->toMessagePack(out);
	return out;
}

inline std::vector<uint8_t> asvJSON::toCBOR() const {
	std::vector<uint8_t> out;
	if (root) root->toCBOR(out, 0);
	return out;
}

inline std::unique_ptr<asvJSONValue> parseMessagePack(const uint8_t* data, size_t& pos, size_t dataLen, size_t depth);
inline std::unique_ptr<asvJSONValue> parseCBOR(const uint8_t* data, size_t& pos, size_t dataLen, size_t depth);


inline bool asvJSON::fromMessagePack(const void* data, size_t size) {
	root = nullptr;
	dirty_ = false;
	formatType = FormatType::Unknown;
	lastError.clear();
	// Input size limit, symmetric with CBOR/BSON/UBJSON (12 MB: just above
	// MAX_STRING_LEN so the string-length guards fire before the cap does).
	constexpr size_t MAX_MSGPACK_INPUT = 12u * 1024u * 1024u;
	if (size > MAX_MSGPACK_INPUT) { lastError = "MessagePack input exceeds 12 MB limit"; return false; }
	if (!data || size < 1) { lastError = "Empty input"; return false; }
	const uint8_t* u = static_cast<const uint8_t*>(data);
	try {
		size_t pos = 0;
		root = parseMessagePack(u, pos, size, 0);
		if (!root || pos != size) { root = nullptr; throw asvJSONError(pos != size ? "Trailing bytes" : "Parse failed"); }
		formatType = FormatType::MessagePack;
		return true;
	} catch (const asvJSONError& e) { lastError = e.what(); root = nullptr; dirty_ = false; return false; }
	  catch (const std::exception& e) { // bad_alloc / length_error etc. must not escape: the custom-tag decode uses std::make_unique, matching the other from* parsers.
	    lastError = e.what(); root = nullptr; dirty_ = false; return false;
	}
}

inline bool asvJSON::fromCBOR(const void* data, size_t size) {
	root = nullptr;
	dirty_ = false;
	formatType = FormatType::Unknown;
	lastError.clear();
	// Input size limit — symmetric with GOON/TOON/JSON5/YAML's MAX_*_INPUT.
	// 10 MB matches the text format cap; CBOR is compact binary so a 10 MB
	// input can expand to ~3x peak RAM (input + intermediate decode + output)
	// but stays within safe bounds for all supported arrays/maps.
	constexpr size_t MAX_CBOR_INPUT = 10u * 1024u * 1024u;
	if (!data || size < 1) { lastError = "CBOR: empty input"; return false; }
	if (size > MAX_CBOR_INPUT) { lastError = "CBOR input exceeds 10 MB limit"; return false; }
	const uint8_t* u = static_cast<const uint8_t*>(data);
	try {
		size_t pos = 0;
		root = parseCBOR(u, pos, size, 0);
		if (!root || pos != size) { root = nullptr; throw asvJSONError(pos != size ? "Trailing bytes" : "Parse failed"); }
		formatType = FormatType::CBOR;
		return true;
	} catch (const asvJSONError& e) { lastError = e.what(); root = nullptr; dirty_ = false; return false; }
	  catch (const std::exception& e) { // bad_alloc / length_error etc. must not escape: the public contract is bool + lastError, like the other from* parsers (see fromCpp).
	    lastError = e.what(); root = nullptr; dirty_ = false; return false;
	}
}

inline std::vector<uint8_t> asvJSON::toBSON() const {
	std::vector<uint8_t> out;
	if (!root) return {};
	auto writeLE32 = [](std::vector<uint8_t>& buf, uint32_t v) {
		buf.push_back(static_cast<uint8_t>(v));
		buf.push_back(static_cast<uint8_t>(v >> 8));
		buf.push_back(static_cast<uint8_t>(v >> 16));
		buf.push_back(static_cast<uint8_t>(v >> 24));
	};
	std::vector<uint8_t> sub;
	sub.reserve(128);
	size_t subSizePos = sub.size();
	writeLE32(sub, 0);
	if (root->type == asvJSONValue::OBJECT && root->obj) {
		for (const auto& [k, v] : *root->obj) {
			// BSON keys are NUL-terminated C strings; a key containing a
			// NUL byte cannot be represented (it would truncate on read).
			if (k.find('\0') != std::string::npos) throw asvJSONError("BSON key contains NUL byte");
			// Keys must also be valid UTF-8 (bsonspec.org). This root loop is a
			// separate copy of the value-level asvJSONValue::toBSON object
			// branch and must apply the same check -- it used to skip it, so a
			// root document's OWN keys were emitted unchecked while a nested
			// object's key threw.
			if (!isValidUTF8(reinterpret_cast<const uint8_t*>(k.data()), k.size())) throw asvJSONError("BSON invalid UTF-8 in key");
			std::vector<uint8_t> elem;
			elem.reserve(64 + k.size());
			size_t elemStart = elem.size();
			v->toBSON(elem, 1); // the root document is BSON nesting level 0
			if (elem.size() > elemStart) {
				elem.insert(elem.begin() + elemStart + 1, k.begin(), k.end());
				elem.insert(elem.begin() + elemStart + 1 + k.size(), 0);
				sub.insert(sub.end(), elem.begin() + elemStart, elem.end());
			}
		}
	} else if (root->type == asvJSONValue::ARRAY && root->arr) {
		for (size_t i = 0; i < root->arr->size(); i++) {
			std::vector<uint8_t> elem;
			elem.reserve(64);
			size_t elemStart = elem.size();
			(*root->arr)[i]->toBSON(elem, 1); // the root document is BSON nesting level 0
			if (elem.size() > elemStart) {
				char idx[16];
				int n = snprintf(idx, sizeof(idx), "%zu", i);
				elem.insert(elem.begin() + elemStart + 1, idx, idx + n);
				elem.insert(elem.begin() + elemStart + 1 + n, 0);
				sub.insert(sub.end(), elem.begin() + elemStart, elem.end());
			}
		}
	} else {
		// BSON has no scalar document: the root must be an OBJECT or an ARRAY
		// (both are written as a document body). This branch used to call
		// `root->toBSON(sub)`, which appends a bare ELEMENT (type byte + value)
		// with no key - so `toBSON()` of a STRING/INT/DOUBLE/BOOL/null root
		// produced a byte string that its OWN decoder rejected ("BSON missing
		// key", "BSON double: unexpected end"). Report it instead of silently
		// emitting a malformed document.
		throw asvJSONError("BSON: root must be an object or an array");
	}
	sub.push_back(0);
	if (sub.size() > static_cast<size_t>(std::numeric_limits<uint32_t>::max())) return {};
	uint32_t totalSize = static_cast<uint32_t>(sub.size());
	sub[subSizePos] = static_cast<uint8_t>(totalSize);
	sub[subSizePos + 1] = static_cast<uint8_t>(totalSize >> 8);
	sub[subSizePos + 2] = static_cast<uint8_t>(totalSize >> 16);
	sub[subSizePos + 3] = static_cast<uint8_t>(totalSize >> 24);
	out = std::move(sub);
	return out;
}

inline std::string asvJSON::toXML() const {
	std::string out;
	out += "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n";
	if (root) {
		if (root->type == asvJSONValue::OBJECT && root->obj) {
			if (root->obj->empty()) {
				// An EMPTY object root used to emit the XML declaration alone,
				// which is not a document (fromXML: "expected '<'"). Wrap it in
				// a <root> element like the ARRAY and scalar roots do, so the
				// output is a valid document: {} -> <root type="object"></root>
				// -> {"root":{}}.
				root->toXML(out);
			} else {
				for (const auto& [k, v] : *(root->obj))
					v->toXML(out, k, 0);
			}
		} else {
			root->toXML(out);
		}
	}
	return out;
}

// Serializes the document as SVG (XML-based).
//
// Root handling:
//   - null / non-OBJECT root: outputs empty <svg xmlns="..."></svg> (data lost).
//   - empty OBJECT {}: outputs empty <svg xmlns="..."></svg> (valid minimal doc).
//   - single key "svg": emits directly - no double-wrap.
//   - single non-"svg" key: wraps in <svg> to guarantee a single XML root.
//   - multi-key root: wraps in <svg> to avoid multiple root elements (invalid XML).
//     A root-level "@name" key is an ordinary child element of that wrapper
//     ({"@x":1,"y":2} -> <svg ...><_x>1</_x><y>2</y></svg>), NOT an attribute of
//     the wrapper: attributes are '@' keys of an object that is itself an element
//     ({"svg":{"@x":1}} -> <svg x="1"/>). The wrapper is synthesized, so it takes
//     no data-driven attributes.
//   - empty-string key (""): renders as <element> (fallback name, not valid SVG).
//   - Element names go through xmlSanitizeElementName, so a key the XML name
//     grammar forbids ("k[0]", "a b", "&a", "@x") cannot produce un-parseable
//     markup (the same rule the XML encoder applies).
//
// Known limitations (see svg.hpp for details): NaN/Inf in text/scalar children are
// skipped; non-scalar child types (OBJECT, ARRAY, DATETIME, BINARY, etc.) are dropped.
inline std::string asvJSON::toSVG() const {
	std::string out;
	out += "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n";
	if (!root || root->type != asvJSONValue::OBJECT || !root->obj) {
		// Non-OBJECT, null: wrap in minimal <svg> so output stays XML-well-formed.
		// Data is silently lost (documented limitation - use an object root).
		// EMPTY content has ONE spelling in this format (the value-level writers
		// self-close): the wrapper must self-close too, or the re-encode of the
		// decoded document differs from it (probe sw95: <svg></svg> -> {} ->
		// <svg/>).
		out += "<svg xmlns=\"http://www.w3.org/2000/svg\"/>\n";
	} else if (root->obj->empty()) {
		// Empty object: valid minimal SVG document.
		out += "<svg xmlns=\"http://www.w3.org/2000/svg\"/>\n";
	} else if (root->obj->size() == 1) {
		auto it = root->obj->begin();
		if (it->first == "svg") {
			// Single "svg" key: emit directly (no double-wrap). The value IS the
			// <svg> element, so it sits at the decoder's element depth 0.
			it->second->toSVG(out, "svg", 0);
		} else {
			// Single non-svg key: wrap in <svg> to guarantee a single root. The
			// wrapper is a container the decoder counts (xmlParseDocument parses
			// <svg> at element depth 0), so the member starts at depth 1 - the
			// encoder must charge that frame or a 48-deep tree encodes and the
			// decoder rejects it (wave 53 / axis 35).
			out += "<svg xmlns=\"http://www.w3.org/2000/svg\">\n";
			it->second->toSVG(out, it->first, 2, 1);
			out += "</svg>\n";
		}
	} else {
		// Multi-key root: wrap in <svg> to guarantee a single XML root element.
		// Same wrapper-frame charge as the single non-svg branch above.
		out += "<svg xmlns=\"http://www.w3.org/2000/svg\">\n";
		for (const auto& [k, v] : *(root->obj))
			v->toSVG(out, k, 2, 1);
		out += "</svg>\n";
	}
	return out;
}

inline std::string asvJSON::toYAML(bool pretty) const {
	std::string out;
	if (root) {
		if (pretty && root->type != asvJSONValue::ARRAY) {
			out += "---\n";
		}
		root->toYAML(out, pretty);
		if (pretty && root->comments) {
			// Root OBJECT/ARRAY trailing comments have no inline slot (the
			// body ends with the last member/item): write them as own-line
			// comments after the body so the text survives the round-trip
			// (same rule as the YamlWriteOptions entry point above).
			bool ownLineTrail =
				(root->type == asvJSONValue::OBJECT && root->obj && !root->obj->empty()) ||
				(root->type == asvJSONValue::ARRAY && root->arr && !root->arr->empty());
			if (ownLineTrail) emitCommentLines(out, root->comments->trailing, "#");
			emitCommentLines(out, root->comments->footing, "#");
		}
	}
	return out;
}

inline std::string asvJSON::toCSV() const {
	std::string out;
	if (root) root->toCSV(out);
	return out;
}

inline std::string asvJSON::toTOML(bool pretty) const {
	std::string out;
	if (root) root->toTOML(out, pretty);
	return out;
}

inline std::string asvJSON::toINI(bool pretty) const {
	std::string out;
	if (root) root->toINI(out, pretty);
	return out;
}

inline std::unique_ptr<asvJSONValue> parseBSON(const uint8_t* data, size_t& pos, size_t dataLen, size_t depth);


inline bool asvJSON::fromBSON(const void* data, size_t size) {
	root = nullptr;
	dirty_ = false;
	formatType = FormatType::Unknown;
	lastError.clear();
	// Input size limit, symmetric with CBOR/UBJSON/Bencode (12 MB: just above
	// MAX_STRING_LEN so the string-length guards fire before the cap does).
	constexpr size_t MAX_BSON_INPUT = 12u * 1024u * 1024u;
	if (size > MAX_BSON_INPUT) { lastError = "BSON input exceeds 12 MB limit"; return false; }
	if (!data || size < 1) { lastError = "Empty input"; return false; }
	// A BSON document is at least 5 bytes (int32 length + terminator).
	if (size < 5) { lastError = "BSON: document too small (need 5 bytes)"; return false; }
	try {
		size_t pos = 0;
		root = parseBSON(static_cast<const uint8_t*>(data), pos, size, 0);
		if (!root || pos != size) { root = nullptr; throw asvJSONError(pos != size ? "Trailing bytes" : "Parse failed"); }
		formatType = FormatType::BSON;
		return true;
	} catch (const asvJSONError& e) { lastError = e.what(); root = nullptr; dirty_ = false; return false; }
	  catch (const std::exception& e) { // bad_alloc / length_error etc. must not escape: the public contract is bool + lastError, like the other from* parsers.
	    lastError = e.what(); root = nullptr; dirty_ = false; return false;
	}
}

// Static conversion helpers
inline std::vector<uint8_t> asvJSON::messagePackFromString(const std::string& jsonStr) {
	asvJSON j;
	if (!j.parse(jsonStr)) return {};
	return j.toMessagePack();
}

inline std::string asvJSON::stringFromMessagePack(const uint8_t* data, size_t size) {
	asvJSON j;
	if (!j.fromMessagePack(data, size)) return {};
	return j.serialize();
}

inline std::vector<uint8_t> asvJSON::bsonFromString(const std::string& jsonStr) {
	asvJSON j;
	if (!j.parse(jsonStr)) return {};
	auto s = j.toBSON();
	return std::vector<uint8_t>(s.begin(), s.end());
}

inline std::vector<uint8_t> asvJSON::cborFromString(const std::string& jsonStr) {
	asvJSON j;
	if (!j.parse(jsonStr)) return {};
	return j.toCBOR();
}

inline bool asvJSON::fromMessagePack(const std::string& data) {
	return fromMessagePack(static_cast<const void*>(data.data()), data.size());
}

inline bool asvJSON::fromBSON(const std::string& data) {
	return fromBSON(static_cast<const void*>(data.data()), data.size());
}

inline bool asvJSON::fromCBOR(const std::string& data) {
	return fromCBOR(static_cast<const void*>(data.data()), data.size());
}

} // namespace asvJSONInternal

using asvJSONInternal::asvJSONValue;
using asvJSONInternal::asvJSON;
using asvJSONInternal::asvJSONError;
using asvJSONInternal::YamlWriteOptions;
using asvJSONInternal::CppWriteOptions;
using asvJSONInternal::CppReadOptions;

#endif // ASVJSON_CORE_H
