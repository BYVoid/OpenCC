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

#include <algorithm>
#include <map>

#include "DictGroup.hpp"
#include "Lexicon.hpp"
#include "TextDict.hpp"

using namespace opencc;

namespace {

size_t GetKeyMaxLength(const std::list<DictPtr>& dicts) {
  size_t keyMaxLength = 0;
  for (const DictPtr& dict : dicts) {
    keyMaxLength = (std::max)(keyMaxLength, dict->KeyMaxLength());
  }
  return keyMaxLength;
}

} // namespace

DictGroup::DictGroup(const std::list<DictPtr>& _dicts)
    : DictGroup(_dicts, DictGroupMatchPolicy::ShortCircuit) {}

DictGroup::DictGroup(const std::list<DictPtr>& _dicts,
                     DictGroupMatchPolicy _matchPolicy)
    : keyMaxLength(GetKeyMaxLength(_dicts)), dicts(_dicts),
      matchPolicy(_matchPolicy) {}

DictGroup::~DictGroup() {}

size_t DictGroup::KeyMaxLength() const { return keyMaxLength; }

Optional<const DictEntry*> DictGroup::Match(const char* word,
                                            size_t len) const {
  for (const auto& dict : dicts) {
    const Optional<const DictEntry*>& prefix = dict->Match(word, len);
    if (!prefix.IsNull()) {
      return prefix;
    }
  }
  return Optional<const DictEntry*>::Null();
}

Optional<const DictEntry*> DictGroup::MatchPrefix(const char* word,
                                                  size_t len) const {
  for (const auto& dict : dicts) {
    const Optional<const DictEntry*>& prefix = dict->MatchPrefix(word, len);
    if (!prefix.IsNull()) {
      return prefix;
    }
  }
  return Optional<const DictEntry*>::Null();
}

std::vector<const DictEntry*> DictGroup::MatchAllPrefixes(const char* word,
                                                          size_t len) const {
  std::map<size_t, const DictEntry*> matched;
  // Match all prefixes from all dictionaries
  for (const auto& dict : dicts) {
    const std::vector<const DictEntry*>& entries =
        dict->MatchAllPrefixes(word, len);
    for (const auto& entry : entries) {
      size_t entryLen = entry->KeyLength();
      // If the current length has already result, skip
      if (matched.find(entryLen) == matched.end()) {
        matched[entryLen] = entry;
      }
    }
  }
  std::vector<const DictEntry*> matchedEntries;
  for (auto i = matched.rbegin(); i != matched.rend(); i++) {
    matchedEntries.push_back(i->second);
  }
  return matchedEntries;
}

LexiconPtr DictGroup::GetLexicon() const {
  LexiconPtr allLexicon(new Lexicon);
  for (const auto& dict : dicts) {
    const auto& lexicon = dict->GetLexicon();
    for (const std::unique_ptr<DictEntry>& item : *lexicon) {
      allLexicon->Add(DictEntryFactory::New(item.get()));
    }
  }
  allLexicon->Sort();
  // Fixme deduplicate
  return allLexicon;
}

DictGroupPtr DictGroup::NewFromDict(const Dict& dict) {
  TextDictPtr newDict = TextDict::NewFromDict(dict);
  return DictGroupPtr(new DictGroup(std::list<DictPtr>{newDict}));
}

UnionDictGroup::UnionDictGroup(const std::list<DictPtr>& _dicts)
    : DictGroup(_dicts, DictGroupMatchPolicy::Union) {}

Optional<const DictEntry*> UnionDictGroup::MatchPrefix(const char* word,
                                                       size_t len) const {
  Optional<const DictEntry*> best = Optional<const DictEntry*>::Null();
  const std::list<DictPtr>* items = GetDictGroupItems();
  if (items == nullptr) {
    return best;
  }
  for (const DictPtr& dict : *items) {
    const Optional<const DictEntry*>& prefix = dict->MatchPrefix(word, len);
    if (prefix.IsNull()) {
      continue;
    }
    if (best.IsNull() ||
        prefix.Get()->KeyLength() > best.Get()->KeyLength()) {
      best = prefix;
    }
  }
  return best;
}

bool DictGroup::SupportsFastPrefixMatch() const {
  for (const DictPtr& dict : dicts) {
    if (!dict->SupportsFastPrefixMatch()) {
      return false;
    }
  }
  return !dicts.empty();
}

PrefixMatchView DictGroup::MatchPrefixValue(const char* word,
                                            size_t len) const {
  PrefixMatchView best;
  for (const DictPtr& dict : dicts) {
    PrefixMatchView matched = dict->MatchPrefixValue(word, len);
    if (!matched.matched) {
      continue;
    }
    if (matchPolicy == DictGroupMatchPolicy::ShortCircuit) {
      return matched;
    }
    if (!best.matched || matched.keyLength > best.keyLength) {
      best = matched;
    }
  }
  return best;
}
