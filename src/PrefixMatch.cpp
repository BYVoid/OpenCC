/*
 * Open Chinese Convert
 *
 * Copyright 2010-2026 Carbo Kuo and contributors
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#include "PrefixMatch.hpp"
#include "Dict.hpp"
#include "DictGroup.hpp"
#include "Lexicon.hpp"
#include "MarisaDict.hpp"
#include "UTF8Util.hpp"
#include "Utf8SkipScan.hpp"

#include <algorithm>
#include <cstdint>
#include <limits>
#include <mutex>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

using namespace opencc;

namespace {

size_t Utf8CharLength(const char* str, size_t len) {
  if (len == 0) {
    return 0;
  }
  const size_t charLen = UTF8Util::NextCharLength(str);
  return charLen <= len ? charLen : 0;
}

uint32_t Utf8CharKey(const char* str, size_t charLen) {
  uint32_t key = static_cast<uint32_t>(charLen);
  for (size_t i = 0; i < charLen; i++) {
    key = (key << 8) | static_cast<unsigned char>(str[i]);
  }
  return key;
}

inline uint32_t HashCharKey(uint32_t key) {
  key ^= key >> 16;
  key *= 0x7feb352du;
  key ^= key >> 15;
  return key;
}

} // namespace

class PrefixMatch::Tables {
public:
  class Matcher;
  std::shared_ptr<const Matcher> matcher;
  internal::Utf8SkipTable skip;
};

namespace {

bool SameOwner(const std::weak_ptr<const Dict>& cached,
               const std::weak_ptr<const Dict>& current) {
  return !cached.owner_before(current) && !current.owner_before(cached);
}

bool SameDictList(const std::vector<std::weak_ptr<const Dict>>& cached,
                  const std::vector<std::weak_ptr<const Dict>>& current) {
  if (cached.size() != current.size()) {
    return false;
  }
  for (size_t i = 0; i < current.size(); i++) {
    if (cached[i].expired() || !SameOwner(cached[i], current[i])) {
      return false;
    }
  }
  return true;
}

template <typename Entry>
bool HasExpiredEntry(const Entry& entry) {
  if (entry.value.expired()) {
    return true;
  }
  for (const std::weak_ptr<const Dict>& dict : entry.dicts) {
    if (dict.expired()) {
      return true;
    }
  }
  return false;
}

template <typename Entry>
void PruneExpiredCache(
    std::unordered_map<std::string, std::vector<Entry>>* cache) {
  for (auto it = cache->begin(); it != cache->end();) {
    std::vector<Entry>& entries = it->second;
    for (auto entry = entries.begin(); entry != entries.end();) {
      if (HasExpiredEntry(*entry)) {
        entry = entries.erase(entry);
      } else {
        ++entry;
      }
    }
    if (entries.empty()) {
      it = cache->erase(it);
    } else {
      ++it;
    }
  }
}

struct CacheEntry {
  std::vector<std::weak_ptr<const Dict>> dicts;
  std::weak_ptr<const PrefixMatch::Tables> value;
  // Fast-path Tables carry no matcher; never hand one to the table path
  // (and vice versa), independently of the cache-key encoding.
  bool fastPath = false;
};

void Unreachable() {
#if defined(_MSC_VER)
  __assume(false);
#elif defined(__GNUC__) || defined(__clang__)
  __builtin_unreachable();
#endif
}

// Marks a single key's first character in the skip table: the lead byte
// always, plus the exact first code point for 2- and 3-byte characters so
// scanning can filter at character granularity. Uses the same decoder as the
// scanner (internal::DecodeCodePoint23) so a key's first character always
// maps to the bit the scanner will test. A key whose first character is
// truncated or invalid cannot be represented as a code point; character
// filtering is then disabled for the whole table and lead-byte filtering
// (which stops at the marked lead) remains in effect.
void MarkKeyFirstChar(internal::Utf8SkipTable* table, const char* key,
                      size_t len) {
  if (len == 0) {
    return;
  }
  // key may come straight from a trie enumeration buffer (e.g. marisa's
  // Agent) and is NOT NUL-terminated. NextCharLengthNoException() reads only
  // the lead byte, and DecodeCodePoint23() reads at most charLength bytes,
  // which is checked against len first — no read may pass key + len.
  const unsigned char lead = static_cast<unsigned char>(key[0]);
  table->candidate[lead] = true;
  if (lead < 0x80) {
    return;
  }
  const size_t charLength = UTF8Util::NextCharLengthNoException(key);
  if (charLength == 0) {
    // Invalid lead byte: the scanner stops at charLength == 0 before any
    // candidate check, so the lead-byte mark alone is sufficient and
    // character-level filtering can stay enabled.
    return;
  }
  if (charLength > len) {
    // Truncated first character: the key can still match its raw byte
    // prefix, but the scanner would decode the code point using the text's
    // following bytes and could skip such a position. This cannot be
    // represented at character granularity, so fall back to lead-byte
    // filtering (the marked lead stops the scan).
    table->DisableCharLevel();
    return;
  }
  if (charLength == 2 || charLength == 3) {
    table->MarkCharCandidate(internal::DecodeCodePoint23(key, charLength));
  }
  // 4-byte (and longer legacy) first characters rely on lead-byte filtering.
}

// Recursively marks every key's first character into table: groups recurse
// into children via GetDictGroupItems() (part of the Dict interface, so no
// dynamic_cast needed); MarisaDict is special-cased with a dynamic_cast so
// its keys can be walked directly from the trie without forcing lexicon
// reconstruction; any other leaf dict enumerates through GetLexicon(), whose
// contract (like LeafMatcher::AddDict's) assumes a non-null result. The
// nullptr branch below is an untested defensive guard, kept for symmetry
// with MarisaDict::EnumerateKeys() returning false when its trie is
// unavailable; it cannot currently be exercised through PrefixMatch's public
// API without a Dict subclass that violates the GetLexicon() contract
// elsewhere too (BuildMatcher's LeafMatcher::AddDict dereferences it
// unconditionally, so a real nullptr would already crash matcher
// construction).
void CollectSkipTable(const DictPtr& dict, internal::Utf8SkipTable* table) {
  const std::list<DictPtr>* items = dict->GetDictGroupItems();
  if (items != nullptr) {
    for (const DictPtr& child : *items) {
      CollectSkipTable(child, table);
    }
    return;
  }
  const MarisaDict* marisaDict = dynamic_cast<const MarisaDict*>(dict.get());
  if (marisaDict != nullptr) {
    const bool enumerated =
        marisaDict->EnumerateKeys([table](const char* key, size_t len) {
          MarkKeyFirstChar(table, key, len);
        });
    if (!enumerated) {
      table->MarkAllCandidates();
    }
    return;
  }
  const LexiconPtr lexicon = dict->GetLexicon();
  if (lexicon == nullptr) {
    table->MarkAllCandidates();
    return;
  }
  for (const std::unique_ptr<DictEntry>& entry : *lexicon) {
    const std::string& key = entry->Key();
    MarkKeyFirstChar(table, key.data(), key.length());
  }
}

// Builds the skip table for dict by enumerating every key at character
// granularity; falls back to treating every byte as a candidate when any
// leaf's keys are unavailable.
void BuildSkipTable(const DictPtr& dict, internal::Utf8SkipTable* table) {
  table->EnableCharLevel();
  CollectSkipTable(dict, table);
  table->Finalize();
}

void MarkUtf8CharKey(internal::Utf8SkipTable* table, uint32_t charKey) {
  if ((charKey >> 8) == 1u) {
    table->candidate[charKey & 0xFFu] = true;
    return;
  }
  if ((charKey >> 16) == 2u) {
    const char buf[2] = {
        static_cast<char>((charKey >> 8) & 0xFFu),
        static_cast<char>(charKey & 0xFFu),
    };
    MarkKeyFirstChar(table, buf, 2);
    return;
  }
  if ((charKey >> 24) == 3u) {
    const char buf[3] = {
        static_cast<char>((charKey >> 16) & 0xFFu),
        static_cast<char>((charKey >> 8) & 0xFFu),
        static_cast<char>(charKey & 0xFFu),
    };
    MarkKeyFirstChar(table, buf, 3);
    return;
  }
  // 4-byte UTF-8: top byte is the lead byte (0xF0..0xF7).
  table->candidate[(charKey >> 24) & 0xFFu] = true;
}

} // namespace

class PrefixMatch::Tables::Matcher {
public:
  virtual ~Matcher() {}

  virtual PrefixMatchView MatchPrefixView(const char* word,
                                          size_t len) const = 0;

  virtual void PopulateSkipTable(internal::Utf8SkipTable* table) const = 0;
};

class LeafMatcher : public PrefixMatch::Tables::Matcher {
private:
  static constexpr uint32_t kNoValue = std::numeric_limits<uint32_t>::max();

  struct PendingEntry {
    uint32_t firstChar;
    uint32_t charOff;
    uint32_t charLen;
    uint32_t valOff;
    uint32_t valLen;
    uint32_t order;
  };

  struct Node {
    uint32_t childBase = 0;
    uint32_t valOff = kNoValue;
    uint32_t valLen = 0;
  };

  struct RootSlot {
    uint32_t charKey = 0;
    uint32_t nodeId = 0;
  };

public:
  LeafMatcher() {}

  void AddDict(const DictPtr& dict) {
    // Prefer enumerating MarisaDict directly from its trie + valuesLexicon so
    // building the matcher never forces eager Lexicon reconstruction.
    const MarisaDict* marisaDict = dynamic_cast<const MarisaDict*>(dict.get());
    if (marisaDict != nullptr) {
      const size_t savedEntries = pendingEntries.size();
      const size_t savedChars = pendingChars.size();
      const size_t savedArena = valueArena.size();
      const size_t savedSpecialLeads = specialLeadBytes.size();
      const bool savedDisableCharLevel = skipDisableCharLevel;
      const uint32_t savedOrder = nextOrder;
      const bool enumerated = marisaDict->EnumerateDefaultEntries(
          [this](std::string_view key, std::string_view value) {
            AddEntry(key, value);
          });
      if (enumerated) {
        return;
      }
      pendingEntries.resize(savedEntries);
      pendingChars.resize(savedChars);
      valueArena.resize(savedArena);
      specialLeadBytes.resize(savedSpecialLeads);
      skipDisableCharLevel = savedDisableCharLevel;
      nextOrder = savedOrder;
    }

    const LexiconPtr lexicon = dict->GetLexicon();
    for (const std::unique_ptr<DictEntry>& item : *lexicon) {
      AddEntry(item->KeyView(), item->GetDefaultView());
    }
  }

  void Finalize() {
    if (pendingEntries.empty()) {
      ReleasePending();
      return;
    }

    const auto& chars = pendingChars;
    std::sort(pendingEntries.begin(), pendingEntries.end(),
              [&chars](const PendingEntry& a, const PendingEntry& b) {
                if (a.firstChar != b.firstChar) {
                  return a.firstChar < b.firstChar;
                }
                const uint32_t minLen = (std::min)(a.charLen, b.charLen);
                const uint32_t* pa = chars.data() + a.charOff;
                const uint32_t* pb = chars.data() + b.charOff;
                for (uint32_t i = 1; i < minLen; ++i) {
                  if (pa[i] != pb[i]) {
                    return pa[i] < pb[i];
                  }
                }
                if (a.charLen != b.charLen) {
                  return a.charLen < b.charLen;
                }
                return a.order < b.order;
              });

    // Deduplicate equal keys, keeping the earliest inserted entry (smallest
    // order) so earlier dictionaries win ties in flattened Union groups.
    size_t uniqueCount = 0;
    for (size_t i = 0; i < pendingEntries.size(); ++i) {
      if (uniqueCount > 0) {
        const PendingEntry& prev = pendingEntries[uniqueCount - 1];
        const PendingEntry& cur = pendingEntries[i];
        if (prev.firstChar == cur.firstChar && prev.charLen == cur.charLen &&
            std::equal(chars.data() + prev.charOff + 1,
                       chars.data() + prev.charOff + prev.charLen,
                       chars.data() + cur.charOff + 1)) {
          continue;
        }
      }
      pendingEntries[uniqueCount++] = pendingEntries[i];
    }
    pendingEntries.resize(uniqueCount);

    // Build a BFS-ordered flat trie: every node's children occupy the
    // contiguous range [nodes[u].childBase, nodes[u + 1].childBase) in both
    // `nodes` and `edgeKeys`, sorted ascending by edge charKey.
    struct BfsItem {
      uint32_t nodeId;
      uint32_t begin;
      uint32_t end;
      uint32_t depth;
    };

    nodes.clear();
    edgeKeys.clear();
    nodes.reserve(uniqueCount + 2);
    edgeKeys.reserve(uniqueCount + 1);
    nodes.push_back(Node{0, kNoValue, 0});
    edgeKeys.push_back(0);

    std::vector<BfsItem> queue;
    queue.reserve(uniqueCount + 1);
    queue.push_back(
        BfsItem{0, 0, static_cast<uint32_t>(pendingEntries.size()), 0});

    for (size_t qHead = 0; qHead < queue.size(); ++qHead) {
      const BfsItem cur = queue[qHead];
      nodes[cur.nodeId].childBase = static_cast<uint32_t>(nodes.size());

      uint32_t i = cur.begin;
      if (i < cur.end && pendingEntries[i].charLen == cur.depth) {
        nodes[cur.nodeId].valOff = pendingEntries[i].valOff;
        nodes[cur.nodeId].valLen = pendingEntries[i].valLen;
        ++i;
      }

      while (i < cur.end) {
        const uint32_t c = cur.depth == 0
                               ? pendingEntries[i].firstChar
                               : chars[pendingEntries[i].charOff + cur.depth];
        uint32_t j = i + 1;
        if (cur.depth == 0) {
          while (j < cur.end && pendingEntries[j].firstChar == c) {
            ++j;
          }
        } else {
          while (j < cur.end &&
                 chars[pendingEntries[j].charOff + cur.depth] == c) {
            ++j;
          }
        }
        const uint32_t childId = static_cast<uint32_t>(nodes.size());
        nodes.push_back(Node{0, kNoValue, 0});
        edgeKeys.push_back(c);
        queue.push_back(BfsItem{childId, i, j, cur.depth + 1});
        i = j;
      }
    }

    // Sentinel node so children of node u are always
    // [nodes[u].childBase, nodes[u + 1].childBase).
    nodes.push_back(Node{static_cast<uint32_t>(nodes.size()), kNoValue, 0});

    // Build a compact open-addressing hash table for root's children so the
    // first UTF-8 character lookup is O(1) without modulo division.
    const uint32_t rootBegin = nodes[0].childBase;
    const uint32_t rootEnd = nodes[1].childBase;
    const uint32_t rootCount = rootEnd - rootBegin;
    if (rootCount > 0) {
      size_t tableSize = 2;
      while (tableSize < static_cast<size_t>(rootCount) * 2) {
        tableSize <<= 1;
      }
      rootTable.assign(tableSize, RootSlot{0, 0});
      rootMask = static_cast<uint32_t>(tableSize - 1);
      for (uint32_t childId = rootBegin; childId < rootEnd; ++childId) {
        const uint32_t c = edgeKeys[childId];
        uint32_t slot = HashCharKey(c) & rootMask;
        while (rootTable[slot].nodeId != 0) {
          slot = (slot + 1) & rootMask;
        }
        rootTable[slot] = RootSlot{c, childId};
      }
    }

    ReleasePending();
    nodes.shrink_to_fit();
    edgeKeys.shrink_to_fit();
    valueArena.shrink_to_fit();
    specialLeadBytes.shrink_to_fit();
  }

  void PopulateSkipTable(internal::Utf8SkipTable* table) const override {
    if (nodes.size() >= 2) {
      const uint32_t rootBegin = nodes[0].childBase;
      const uint32_t rootEnd = nodes[1].childBase;
      for (uint32_t childId = rootBegin; childId < rootEnd; ++childId) {
        MarkUtf8CharKey(table, edgeKeys[childId]);
      }
    }
    for (const unsigned char lead : specialLeadBytes) {
      table->candidate[lead] = true;
    }
    if (skipDisableCharLevel) {
      table->DisableCharLevel();
    }
  }

  PrefixMatchView MatchPrefixView(const char* word, size_t len) const override {
    if (len == 0) {
      return PrefixMatchView{};
    }
    const char* pstr = word;
    const char* const end = word + len;
    const size_t firstCharLen = Utf8CharLength(pstr, len);
    if (firstCharLen == 0 || rootTable.empty()) {
      return PrefixMatchView{};
    }
    const uint32_t firstKey = Utf8CharKey(pstr, firstCharLen);
    uint32_t slot = HashCharKey(firstKey) & rootMask;
    uint32_t nodeId = 0;
    for (;;) {
      const RootSlot& entry = rootTable[slot];
      if (entry.nodeId == 0) {
        return PrefixMatchView{};
      }
      if (entry.charKey == firstKey) {
        nodeId = entry.nodeId;
        break;
      }
      slot = (slot + 1) & rootMask;
    }

    pstr += firstCharLen;
    size_t matchedLen = 0;
    uint32_t matchedValOff = kNoValue;
    uint32_t matchedValLen = 0;
    if (nodes[nodeId].valOff != kNoValue) {
      matchedLen = static_cast<size_t>(pstr - word);
      matchedValOff = nodes[nodeId].valOff;
      matchedValLen = nodes[nodeId].valLen;
    }

    while (pstr < end) {
      const uint32_t lo = nodes[nodeId].childBase;
      const uint32_t hi = nodes[nodeId + 1].childBase;
      if (lo == hi) {
        break;
      }
      const size_t remainingLength = static_cast<size_t>(end - pstr);
      const size_t charLength = Utf8CharLength(pstr, remainingLength);
      if (charLength == 0) {
        break;
      }
      const uint32_t charKey = Utf8CharKey(pstr, charLength);
      uint32_t nextNode = 0;
      if (hi - lo <= 8) {
        for (uint32_t i = lo; i < hi; ++i) {
          const uint32_t edge = edgeKeys[i];
          if (edge >= charKey) {
            if (edge == charKey) {
              nextNode = i;
            }
            break;
          }
        }
      } else {
        const uint32_t* beginPtr = edgeKeys.data() + lo;
        const uint32_t* endPtr = edgeKeys.data() + hi;
        const uint32_t* it = std::lower_bound(beginPtr, endPtr, charKey);
        if (it != endPtr && *it == charKey) {
          nextNode = static_cast<uint32_t>(it - edgeKeys.data());
        }
      }
      if (nextNode == 0) {
        break;
      }
      pstr += charLength;
      nodeId = nextNode;
      if (nodes[nodeId].valOff != kNoValue) {
        matchedLen = static_cast<size_t>(pstr - word);
        matchedValOff = nodes[nodeId].valOff;
        matchedValLen = nodes[nodeId].valLen;
      }
    }

    if (matchedValOff == kNoValue) {
      return PrefixMatchView{};
    }
    return PrefixMatchView{
        true, matchedLen, std::string_view(word, matchedLen),
        std::string_view(valueArena.data() + matchedValOff, matchedValLen)};
  }

private:
  void AddEntry(std::string_view key, std::string_view value) {
    if (key.empty()) {
      return;
    }
    const size_t firstCharExpected =
        UTF8Util::NextCharLengthNoException(key.data());
    if (firstCharExpected == 0 || firstCharExpected > key.size() ||
        firstCharExpected > 4) {
      specialLeadBytes.push_back(static_cast<unsigned char>(key[0]));
      if (firstCharExpected > key.size()) {
        skipDisableCharLevel = true;
      }
    }

    const size_t charStart = pendingChars.size();
    const char* pstr = key.data();
    const char* const keyEnd = key.data() + key.size();
    while (pstr < keyEnd) {
      const size_t remainingLength = static_cast<size_t>(keyEnd - pstr);
      const size_t charLength = Utf8CharLength(pstr, remainingLength);
      if (charLength == 0) {
        break;
      }
      pendingChars.push_back(Utf8CharKey(pstr, charLength));
      pstr += charLength;
    }
    const size_t charCount = pendingChars.size() - charStart;
    if (charCount == 0) {
      return;
    }
    if (valueArena.size() > static_cast<size_t>(kNoValue) - value.size() ||
        pendingChars.size() > static_cast<size_t>(kNoValue)) {
      throw std::overflow_error("PrefixMatch table exceeds 32-bit index limit");
    }
    const uint32_t valOff = static_cast<uint32_t>(valueArena.size());
    const uint32_t valLen = static_cast<uint32_t>(value.size());
    valueArena.append(value.data(), value.size());
    pendingEntries.push_back(PendingEntry{
        pendingChars[charStart], static_cast<uint32_t>(charStart),
        static_cast<uint32_t>(charCount), valOff, valLen, nextOrder++});
  }

  void ReleasePending() {
    std::vector<PendingEntry>().swap(pendingEntries);
    std::vector<uint32_t>().swap(pendingChars);
  }

  // Finalized compact trie storage.
  std::vector<Node> nodes;
  std::vector<uint32_t> edgeKeys;
  std::vector<RootSlot> rootTable;
  uint32_t rootMask = 0;
  std::string valueArena;
  std::vector<unsigned char> specialLeadBytes;
  bool skipDisableCharLevel = false;

  // Temporary build buffers, released in Finalize().
  std::vector<PendingEntry> pendingEntries;
  std::vector<uint32_t> pendingChars;
  uint32_t nextOrder = 0;
};

class GroupMatcher : public PrefixMatch::Tables::Matcher {
public:
  explicit GroupMatcher(DictGroupMatchPolicy _matchPolicy)
      : matchPolicy(_matchPolicy) {}

  void AddChild(std::shared_ptr<const Matcher> child) {
    children.push_back(std::move(child));
  }

  void PopulateSkipTable(internal::Utf8SkipTable* table) const override {
    for (const std::shared_ptr<const Matcher>& child : children) {
      child->PopulateSkipTable(table);
    }
  }

  PrefixMatchView MatchPrefixView(const char* word, size_t len) const override {
    switch (matchPolicy) {
    case DictGroupMatchPolicy::ShortCircuit:
      return MatchPrefixShortCircuit(word, len);
    case DictGroupMatchPolicy::Union:
      return MatchPrefixUnion(word, len);
    }
    Unreachable();
    return PrefixMatchView{};
  }

private:
  PrefixMatchView MatchPrefixShortCircuit(const char* word, size_t len) const {
    for (const std::shared_ptr<const Matcher>& child : children) {
      const PrefixMatchView candidate = child->MatchPrefixView(word, len);
      if (candidate.matched) {
        return candidate;
      }
    }
    return PrefixMatchView{};
  }

  PrefixMatchView MatchPrefixUnion(const char* word, size_t len) const {
    PrefixMatchView best;
    for (const std::shared_ptr<const Matcher>& child : children) {
      const PrefixMatchView candidate = child->MatchPrefixView(word, len);
      if (candidate.matched &&
          (!best.matched || candidate.keyLength > best.keyLength)) {
        best = candidate;
      }
    }
    return best;
  }

  std::vector<std::shared_ptr<const Matcher>> children;
  const DictGroupMatchPolicy matchPolicy;
};

// Returns true if dict is a leaf dict, or if the entire subtree rooted at dict
// consists only of union groups and leaf dicts (no short_circuit anywhere).
// Union is associative, so such a tree is semantically equivalent to a single
// flat union of all its leaf dicts: the longest match across all leaves wins,
// which is exactly what a single LeafMatcher trie computes.
bool CanFlattenAsUnion(const DictPtr& dict) {
  const std::list<DictPtr>* items = dict->GetDictGroupItems();
  if (items == nullptr) {
    return true;
  }
  if (dict->GetMatchPolicy() != DictGroupMatchPolicy::Union) {
    return false;
  }
  for (const DictPtr& child : *items) {
    if (!CanFlattenAsUnion(child)) {
      return false;
    }
  }
  return true;
}

void CollectAllLeafDicts(const DictPtr& dict, LeafMatcher* out) {
  const std::list<DictPtr>* items = dict->GetDictGroupItems();
  if (items == nullptr) {
    out->AddDict(dict);
    return;
  }
  for (const DictPtr& child : *items) {
    CollectAllLeafDicts(child, out);
  }
}

namespace {

struct MatcherCacheEntry {
  std::vector<std::weak_ptr<const Dict>> dicts;
  std::weak_ptr<const PrefixMatch::Tables::Matcher> value;
};

void AppendDictCacheKey(const DictPtr& dict, std::string* output) {
  const std::list<DictPtr>* dictGroupItems = dict->GetDictGroupItems();
  if (dictGroupItems != nullptr) {
    output->push_back('[');
    const DictGroupMatchPolicy matchPolicy = dict->GetMatchPolicy();
    switch (matchPolicy) {
    case DictGroupMatchPolicy::ShortCircuit:
      output->append("short_circuit:");
      break;
    case DictGroupMatchPolicy::Union:
      output->append("union:");
      break;
    }
    for (const DictPtr& child : *dictGroupItems) {
      AppendDictCacheKey(child, output);
    }
    output->push_back(']');
    return;
  }

  const uintptr_t dictKey = reinterpret_cast<uintptr_t>(dict.get());
  output->append(reinterpret_cast<const char*>(&dictKey), sizeof(dictKey));
  output->push_back(';');
}

void CollectDictLeafs(const DictPtr& dict,
                      std::vector<std::weak_ptr<const Dict>>* output) {
  const std::list<DictPtr>* dictGroupItems = dict->GetDictGroupItems();
  if (dictGroupItems != nullptr) {
    for (const DictPtr& child : *dictGroupItems) {
      CollectDictLeafs(child, output);
    }
    return;
  }
  output->push_back(dict);
}

std::shared_ptr<const PrefixMatch::Tables::Matcher> GetOrBuildMatcher(
    const DictPtr& dict);

std::shared_ptr<const PrefixMatch::Tables::Matcher> BuildMatcherUncached(
    const DictPtr& dict) {
  const std::list<DictPtr>* dictGroupItems = dict->GetDictGroupItems();
  if (dictGroupItems != nullptr) {
    // If the entire subtree is a pure union of leaf dicts, merge all entries
    // into a single LeafMatcher. One trie traversal finds the longest match
    // across all dicts, which equals union semantics, and eliminates the
    // overhead of GroupMatcher dispatch and multiple traversals.
    if (CanFlattenAsUnion(dict)) {
      std::shared_ptr<LeafMatcher> leaf(new LeafMatcher);
      CollectAllLeafDicts(dict, leaf.get());
      leaf->Finalize();
      return leaf;
    }

    std::shared_ptr<GroupMatcher> group(
        new GroupMatcher(dict->GetMatchPolicy()));
    for (const DictPtr& child : *dictGroupItems) {
      group->AddChild(GetOrBuildMatcher(child));
    }
    return group;
  }

  std::shared_ptr<LeafMatcher> leaf(new LeafMatcher);
  leaf->AddDict(dict);
  leaf->Finalize();
  return leaf;
}

// Builds or reuses a cached Matcher for any subtree (so configs like s2twp
// share the flattened Union(STPhrases, STPhrases_GeneratedFromRegionalPhrases)
// matcher between mmseg segmentation and conversion stage 0 instead of
// building and storing two copies).
std::shared_ptr<const PrefixMatch::Tables::Matcher> GetOrBuildMatcher(
    const DictPtr& dict) {
  static std::mutex matcherCacheMutex;
  static std::unordered_map<std::string, std::vector<MatcherCacheEntry>>
      matcherCache;

  std::string cacheKey;
  AppendDictCacheKey(dict, &cacheKey);
  std::vector<std::weak_ptr<const Dict>> leafDicts;
  CollectDictLeafs(dict, &leafDicts);

  {
    std::lock_guard<std::mutex> lock(matcherCacheMutex);
    PruneExpiredCache(&matcherCache);
    const auto cached = matcherCache.find(cacheKey);
    if (cached != matcherCache.end()) {
      for (const MatcherCacheEntry& entry : cached->second) {
        if (SameDictList(entry.dicts, leafDicts)) {
          if (auto existing = entry.value.lock()) {
            return existing;
          }
        }
      }
    }
  }

  std::shared_ptr<const PrefixMatch::Tables::Matcher> built =
      BuildMatcherUncached(dict);

  std::lock_guard<std::mutex> lock(matcherCacheMutex);
  PruneExpiredCache(&matcherCache);
  std::vector<MatcherCacheEntry>& entries = matcherCache[cacheKey];
  for (auto it = entries.begin(); it != entries.end();) {
    if (HasExpiredEntry(*it)) {
      it = entries.erase(it);
    } else if (SameDictList(it->dicts, leafDicts)) {
      if (auto existing = it->value.lock()) {
        return existing;
      }
      it = entries.erase(it);
    } else {
      ++it;
    }
  }
  MatcherCacheEntry entry;
  entry.dicts = std::move(leafDicts);
  entry.value = built;
  entries.push_back(std::move(entry));
  return built;
}

} // namespace

PrefixMatch::PrefixMatch(const DictPtr& dict) {
  // Try to unwrap single dict group
  DictPtr actualDict = dict;
  while (actualDict) {
    const std::list<DictPtr>* items = actualDict->GetDictGroupItems();
    if (items != nullptr && items->size() == 1) {
      actualDict = items->front();
    } else {
      break;
    }
  }

  const bool fastPath = actualDict && actualDict->SupportsFastPrefixMatch();
  if (fastPath) {
    singleDict = actualDict;
  }
  // On the fast path the Tables only carry the skip table (the dictionary
  // answers prefix queries itself); the cache is shared with the table path,
  // with a distinct key prefix because fast-path Tables hold no matcher.
  const DictPtr& tableDict = fastPath ? actualDict : dict;

  static std::mutex cacheMutex;
  static std::unordered_map<std::string, std::vector<CacheEntry>> cache;

  std::string cacheKey;
  if (fastPath) {
    cacheKey.push_back('F');
  }
  AppendCacheKey(tableDict, &cacheKey);
  std::vector<std::weak_ptr<const Dict>> leafDicts;
  CollectLeafDicts(tableDict, &leafDicts);

  {
    std::lock_guard<std::mutex> lock(cacheMutex);
    PruneExpiredCache(&cache);
    const auto cached = cache.find(cacheKey);
    if (cached != cache.end()) {
      for (const CacheEntry& entry : cached->second) {
        if (entry.fastPath == fastPath &&
            SameDictList(entry.dicts, leafDicts)) {
          tables = entry.value.lock();
          if (tables != nullptr) {
            return;
          }
        }
      }
    }
  }

  std::shared_ptr<Tables> built(new Tables);
  if (!fastPath) {
    built->matcher = GetOrBuildMatcher(tableDict);
    built->skip.EnableCharLevel();
    built->matcher->PopulateSkipTable(&built->skip);
    built->skip.Finalize();
  } else {
    BuildSkipTable(tableDict, &built->skip);
  }

  std::lock_guard<std::mutex> lock(cacheMutex);
  PruneExpiredCache(&cache);
  std::vector<CacheEntry>& entries = cache[cacheKey];
  for (std::vector<CacheEntry>::iterator it = entries.begin();
       it != entries.end();) {
    if (HasExpiredEntry(*it)) {
      it = entries.erase(it);
    } else if (it->fastPath == fastPath && SameDictList(it->dicts, leafDicts)) {
      tables = it->value.lock();
      if (tables != nullptr) {
        return;
      }
      it = entries.erase(it);
    } else {
      ++it;
    }
  }
  tables = built;
  CacheEntry entry;
  entry.dicts = std::move(leafDicts);
  entry.value = tables;
  entry.fastPath = fastPath;
  entries.push_back(std::move(entry));
}

PrefixMatch::~PrefixMatch() {}

PrefixMatch::Match PrefixMatch::MatchPrefix(const char* word,
                                            size_t len) const {
  const PrefixMatchView pv = MatchPrefixView(word, len);
  if (!pv.matched) {
    return Match{false, 0, nullptr, nullptr};
  }
  struct MatchCache {
    std::string key;
    std::string value;
  };
  // key/value pointers are valid until the next MatchPrefix() call on this
  // thread.
  static thread_local MatchCache matchCache;
  matchCache.key.assign(pv.key.data(), pv.key.size());
  matchCache.value.assign(pv.value.data(), pv.value.size());
  return Match{true, pv.keyLength, &matchCache.key, &matchCache.value};
}

size_t PrefixMatch::SkipUnmatchable(const char* word, size_t len) const {
  return internal::SkipNonCandidateBytes(tables->skip, word, len);
}

PrefixMatchView PrefixMatch::MatchPrefixView(const char* word,
                                              size_t len) const {
  if (singleDict != nullptr) {
    return singleDict->MatchPrefixValue(word, len);
  }
  return tables->matcher->MatchPrefixView(word, len);
}

void PrefixMatch::AppendCacheKey(const DictPtr& dict, std::string* output) {
  AppendDictCacheKey(dict, output);
}

void PrefixMatch::CollectLeafDicts(
    const DictPtr& dict, std::vector<std::weak_ptr<const Dict>>* output) {
  CollectDictLeafs(dict, output);
}
