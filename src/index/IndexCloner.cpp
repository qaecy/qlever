//  Copyright 2026 The QLever Authors, in particular:
//
//  2026 Qaecy
//
//  UNIVERSITY OF FREIBURG: Chair of Algorithms and Data Structures
//
// You may not use this file except in compliance with the Apache 2.0 License,
// which can be found in the `LICENSE` file at the root of the QLever project.

#ifndef QLEVER_REDUCED_FEATURE_SET_FOR_CPP17
#include "index/IndexCloner.h"

#include <absl/strings/match.h>
#include <absl/strings/str_cat.h>
#include <absl/strings/str_replace.h>
#include <absl/time/clock.h>

#include <algorithm>
#include <array>
#include <numeric>
#include <optional>
#include <stdexcept>

#include "backports/filesystem.h"
#include "global/Constants.h"
#include "global/FileSuffixConstants.h"
#include "global/SpecialIds.h"
#include "index/IndexRebuilder.h"
#include "index/IndexRebuilderImpl.h"
#include "index/LocalVocabEntry.h"
#include "util/HashMap.h"

namespace qlever {

// The only code that touches non-public members of `IndexImpl` (a friend).
struct IndexClonerAccess {
  static auto makeVocabWriter(IndexImpl& target, const std::string& filename) {
    return target.vocab_.makeWordWriterPtr(filename);
  }
  static void applyConfiguration(IndexImpl& target,
                                 const nlohmann::json& configuration) {
    target.applyConfiguration(configuration);
  }
  static nlohmann::json configuration(const IndexImpl& index) {
    return index.configurationJson_;
  }
  static bool loadAllPermutations(const IndexImpl& index) {
    return index.loadAllPermutations_;
  }
  static void writeConfiguration(const IndexImpl& index) {
    index.writeConfiguration();
  }
  static FirstPermutationSorterAndInternalTriplesAsPso makeEmptySorters(
      const IndexImpl& index) {
    return index.makeEmptySorters();
  }
  static void createPermutations(
      IndexImpl& target, FirstPermutationSorterAndInternalTriplesAsPso& sorters,
      size_t nextBlankNodeIndex, Id hasPatternId, Id internalGraphId) {
    target.createPermutationsFromSorters(sorters, nextBlankNodeIndex,
                                         hasPatternId, internalGraphId);
  }
};

namespace {

using indexRebuilder::BlankNodeBlocks;
using indexRebuilder::LocalVocabMapping;
using Vocab = Index::Vocab;

struct VocabMapping {
  std::vector<Id> newIds_;
  // Only filled when the old vocab indices are not `0, 1, 2, ...`.
  std::vector<uint64_t> oldIndices_;
  bool dense_ = true;
};

struct PendingWord {
  std::string word_;
  bool isExternal_;
  bool isLocal_;
  // The scan position of a vocabulary word, or the bits of a local vocab `Id`.
  uint64_t key_;
};

struct IdMapping {
  VocabMapping vocab_;
  LocalVocabMapping local_;
  BlankNodeBlocks blankNodeBlocks_;
  uint64_t minBlankNodeIndex_;
};

// _____________________________________________________________________________
[[noreturn]] void refuse(std::string_view reason) {
  throw std::invalid_argument{absl::StrCat("Cannot clone index: ", reason)};
}

// _____________________________________________________________________________
std::string renamed(std::string_view word, std::string_view sourceId,
                    std::string_view targetId) {
  return absl::StrReplaceAll(word, {{sourceId, targetId}});
}

// _____________________________________________________________________________
bool internalWordContains(std::string_view part) {
  const std::array<std::string_view, 12> words{
      QLEVER_INTERNAL_PREFIX_URL,
      QLEVER_NEW_GRAPH_PREFIX,
      LANGUAGE_PREDICATE,
      HAS_WORD_PREDICATE,
      CONTAINS_ENTITY_PREDICATE,
      CONTAINS_WORD_PREDICATE,
      QLEVER_INTERNAL_TEXT_MATCH_PREDICATE,
      HAS_PREDICATE_PREDICATE,
      HAS_PATTERN_PREDICATE,
      DEFAULT_GRAPH_IRI,
      QLEVER_INTERNAL_GRAPH_IRI,
      QLEVER_INTERNAL_BLANK_NODE_IRI_PREFIX};
  return ql::ranges::any_of(words,
                            [&part](std::string_view word) {
                              return absl::StrContains(word, part);
                            }) ||
         ql::ranges::any_of(specialIds(), [&part](const auto& entry) {
           return absl::StrContains(entry.first, part);
         });
}

// _____________________________________________________________________________
bool encodedPrefixesContain(const IndexImpl& source, std::string_view part) {
  nlohmann::json json = source.encodedIriManager();
  auto prefixes = json.at("prefixes-with-leading-angle-brackets")
                      .get<std::vector<std::string>>();
  return ql::ranges::any_of(prefixes, [&part](const std::string& prefix) {
    return absl::StrContains(prefix, part);
  });
}

// _____________________________________________________________________________
bool hasWordTriples(const IndexImpl& source) {
  VocabIndex ignored = VocabIndex::make(0);
  return source.getVocab().getId(HAS_WORD_PREDICATE, &ignored);
}

// _____________________________________________________________________________
void checkCloneIsPossible(const IndexImpl& source,
                          const std::string& targetBaseName,
                          std::string_view sourceId,
                          std::string_view targetId) {
  if (sourceId.empty() || targetId.empty() || sourceId == targetId) {
    refuse("the source and target ids must be non-empty and different");
  }
  namespace fs = ql::filesystem;
  auto canonical = [](const std::string& path) {
    return fs::weakly_canonical(fs::absolute(path));
  };
  if (canonical(targetBaseName) == canonical(source.getOnDiskBase())) {
    refuse("the target is the source index");
  }
  if (fs::exists(targetBaseName + std::string{CONFIGURATION_FILE}) ||
      !IndexImpl::allIndexFiles(targetBaseName).empty()) {
    refuse("an index already exists at the target");
  }
  if (fs::exists(source.getOnDiskBase() +
                 std::string{TEXT_INDEX_FILE_SUFFIX}) ||
      hasWordTriples(source)) {
    refuse("the index has a text index");
  }
  if (encodedPrefixesContain(source, sourceId) ||
      encodedPrefixesContain(source, targetId)) {
    refuse("an encoded IRI prefix contains the source or the target id");
  }
  if (internalWordContains(sourceId) || internalWordContains(targetId)) {
    refuse("the source or the target id occurs in an internal word");
  }
  if (source.secondaryVocab() != nullptr) {
    refuse("the index has a secondary vocabulary");
  }
}

// _____________________________________________________________________________
void recordOldIndex(VocabMapping& mapping, uint64_t oldIndex, size_t position) {
  if (mapping.dense_ && oldIndex != position) {
    mapping.dense_ = false;
    mapping.oldIndices_.resize(position);
    std::iota(mapping.oldIndices_.begin(), mapping.oldIndices_.end(), 0);
  }
  if (!mapping.dense_) {
    mapping.oldIndices_.push_back(oldIndex);
  }
}

// _____________________________________________________________________________
size_t positionOf(const VocabMapping& mapping, uint64_t oldIndex) {
  if (mapping.dense_) {
    return oldIndex;
  }
  auto it = ql::ranges::lower_bound(mapping.oldIndices_, oldIndex);
  AD_CORRECTNESS_CHECK(it != mapping.oldIndices_.end() && *it == oldIndex);
  return static_cast<size_t>(it - mapping.oldIndices_.begin());
}

// _____________________________________________________________________________
void assignId(IdMapping& mapping, const PendingWord& pending, Id id) {
  if (pending.isLocal_) {
    mapping.local_[pending.key_] = id;
  } else {
    mapping.vocab_.newIds_[pending.key_] = id;
  }
}

// _____________________________________________________________________________
// Words that the unchanged encoder can encode get their encoded `Id` at once
// and are not written to the vocabulary.
std::vector<PendingWord> collectPendingWords(
    const IndexImpl& source, std::string_view sourceId,
    std::string_view targetId, const std::vector<LocalVocabIndex>& localVocab,
    IdMapping& idMapping, size_t& numRenamed) {
  const auto& vocab = source.getVocab();
  const auto& encoder = source.encodedIriManager();
  auto& mapping = idMapping.vocab_;
  mapping.newIds_.assign(vocab.size(), Id::makeUndefined());
  std::vector<PendingWord> pending;
  auto add = [&](PendingWord word) {
    if (auto encoded = encoder.encode(word.word_)) {
      assignId(idMapping, word, encoded.value());
    } else {
      pending.push_back(std::move(word));
    }
  };
  size_t position = 0;
  for (const auto& [index, word] : vocab.scanAll()) {
    recordOldIndex(mapping, index, position);
    if (absl::StrContains(word, sourceId)) {
      auto newWord = renamed(word, sourceId, targetId);
      auto isExternal = vocab.shouldBeExternalized(newWord);
      add({std::move(newWord), isExternal, false, position});
      ++numRenamed;
    }
    ++position;
  }
  for (auto* entry : localVocab) {
    auto word = entry->asLiteralOrIri().toStringRepresentation();
    auto newWord = renamed(word, sourceId, targetId);
    numRenamed += newWord != word;
    auto isExternal = vocab.shouldBeExternalized(newWord);
    add({std::move(newWord), isExternal, true,
         Id::makeFromLocalVocabIndex(entry).getBits()});
  }
  return pending;
}

struct VocabWriting {
  decltype(std::declval<const Vocab&>().makeWordWriterPtr(
      std::string{})) writer_;
  std::string lastWord_;
  Id lastId_ = Id::makeUndefined();
  bool hasLast_ = false;
  size_t numMerged_ = 0;
};

// _____________________________________________________________________________
Id writeWord(VocabWriting& state, const std::string& word, bool isExternal) {
  if (state.hasLast_ && state.lastWord_ == word) {
    ++state.numMerged_;
    return state.lastId_;
  }
  auto index = (*state.writer_)(word, isExternal);
  state.lastWord_ = word;
  state.lastId_ = Id::makeFromVocabIndex(VocabIndex::make(index));
  state.hasLast_ = true;
  return state.lastId_;
}

// _____________________________________________________________________________
void emitPending(VocabWriting& state, IdMapping& mapping,
                 const PendingWord& pending) {
  assignId(mapping, pending,
           writeWord(state, pending.word_, pending.isExternal_));
}

// _____________________________________________________________________________
size_t writeNewVocabulary(const IndexImpl& source, IndexImpl& target,
                          const std::string& targetBaseName,
                          const std::vector<PendingWord>& pending,
                          std::string_view sourceId, IdMapping& mapping) {
  const auto& vocab = source.getVocab();
  const auto& comparator = vocab.getCaseComparator();
  VocabWriting state;
  state.writer_ = IndexClonerAccess::makeVocabWriter(
      target, targetBaseName + std::string{VOCAB_SUFFIX});
  auto next = pending.begin();
  auto flushPendingBefore = [&](std::string_view word, bool isExternal) {
    while (next != pending.end() &&
           comparator.isLessInTotalWithExternalFlag(
               next->word_, next->isExternal_, word, isExternal)) {
      emitPending(state, mapping, *next);
      ++next;
    }
  };
  size_t position = 0;
  for (const auto& [index, word] : vocab.scanAll()) {
    if (!absl::StrContains(word, sourceId)) {
      auto isExternal = vocab.shouldBeExternalized(word);
      flushPendingBefore(word, isExternal);
      mapping.vocab_.newIds_[position] =
          writeWord(state, std::string{word}, isExternal);
    }
    ++position;
  }
  std::for_each(next, pending.end(), [&](const PendingWord& word) {
    emitPending(state, mapping, word);
  });
  state.writer_->finish();
  return state.numMerged_;
}

// _____________________________________________________________________________
Id remapId(const IdMapping& mapping, Id id) {
  switch (id.getDatatype()) {
    case Datatype::VocabIndex:
      return mapping.vocab_.newIds_.at(
          positionOf(mapping.vocab_, id.getVocabIndex().get()));
    case Datatype::LocalVocabIndex:
      return mapping.local_.at(id.getBits());
    case Datatype::BlankNodeIndex:
      return indexRebuilder::remapBlankNodeId(id, mapping.blankNodeBlocks_,
                                              mapping.minBlankNodeIndex_);
    case Datatype::SecondaryVocabIndex:
      throw std::invalid_argument{
          "Cannot clone an index that uses a secondary vocabulary"};
    default:
      return id;
  }
}

// _____________________________________________________________________________
Id sourceSpecialId(const IndexImpl& source, std::string_view word) {
  VocabIndex index = VocabIndex::make(0);
  AD_CORRECTNESS_CHECK(source.getVocab().getId(word, &index));
  return Id::makeFromVocabIndex(index);
}

// _____________________________________________________________________________
Id remapSpecialWord(const IndexImpl& source, const IdMapping& mapping,
                    std::string_view word) {
  return remapId(mapping, sourceSpecialId(source, word));
}

// _____________________________________________________________________________
// Remap the block (columns P, S, O, G of a PSO scan) and push it as rows
// `S, P, O, G` to `sorter`, without the rows whose predicate is
// `dropPredicate`.
void pushRemappedBlock(
    const IdMapping& mapping, const IdTable& block,
    std::optional<Id> dropPredicate,
    ad_utility::CompressedExternalIdTableSorterTypeErased& sorter) {
  IdTableStatic<0> output{4, block.getAllocator()};
  output.reserve(block.numRows());
  for (size_t row = 0; row < block.numRows(); ++row) {
    if (!dropPredicate.has_value() || block(row, 0) != dropPredicate.value()) {
      output.push_back(std::array<Id, 4>{
          remapId(mapping, block(row, 1)), remapId(mapping, block(row, 0)),
          remapId(mapping, block(row, 2)), remapId(mapping, block(row, 3))});
    }
  }
  sorter.pushBlock(output);
}

// _____________________________________________________________________________
void pushRemappedPermutation(
    const Permutation& permutation, const LocatedTriplesState& state,
    const IdMapping& mapping, std::optional<Id> dropPredicate,
    const ad_utility::SharedCancellationHandle& handle,
    ad_utility::CompressedExternalIdTableSorterTypeErased& sorter) {
  Permutation::ScanSpecAndBlocks scanSpecAndBlocks{
      ScanSpecification{std::nullopt, std::nullopt, std::nullopt},
      permutation.getAugmentedMetadataForPermutation(state)};
  std::vector<ColumnIndex> additionalColumns{ADDITIONAL_COLUMN_GRAPH_ID};
  auto scan = permutation.lazyScanWithUnlimitedReader(
      scanSpecAndBlocks, additionalColumns, handle, state);
  for (auto&& block : scan.blocks_) {
    handle->throwIfCancelled();
    pushRemappedBlock(mapping, block, dropPredicate, sorter);
  }
}

// _____________________________________________________________________________
void removeIndexFiles(const std::string& targetBaseName) {
  for (const auto& file : IndexImpl::allIndexFiles(targetBaseName)) {
    std::error_code ec;
    ql::filesystem::remove(file, ec);
  }
}

// _____________________________________________________________________________
void copySettingsFile(const IndexImpl& source,
                      const std::string& targetBaseName) {
  namespace fs = ql::filesystem;
  auto settings = source.getOnDiskBase() + std::string{SETTINGS_FILE_SUFFIX};
  if (fs::exists(settings)) {
    fs::copy_file(settings, targetBaseName + std::string{SETTINGS_FILE_SUFFIX},
                  fs::copy_options::overwrite_existing);
  }
}

// _____________________________________________________________________________
nlohmann::json makeTargetConfiguration(const IndexImpl& source,
                                       uint64_t nextBlankNodeIndex) {
  nlohmann::json configuration = IndexClonerAccess::configuration(source);
  configuration[DATE_OF_INDEX_BUILD_KEY] =
      IndexImpl::formatIndexBuildTime(absl::Now());
  configuration["num-blank-nodes-total"] = nextBlankNodeIndex;
  return configuration;
}

// _____________________________________________________________________________
CloneResult writeClone(const IndexImpl& source,
                       const std::string& targetBaseName,
                       std::string_view sourceId, std::string_view targetId,
                       const LocatedTriplesState& state,
                       const std::vector<LocalVocabIndex>& localVocab,
                       const indexRebuilder::OwnedBlocks& ownedBlocks,
                       ad_utility::MemorySize memoryLimit,
                       const ad_utility::SharedCancellationHandle& handle) {
  IdMapping mapping;
  mapping.blankNodeBlocks_ =
      indexRebuilder::flattenBlankNodeBlocks(ownedBlocks);
  mapping.minBlankNodeIndex_ = source.getBlankNodeManager()->minIndex_;
  auto nextBlankNodeIndex =
      mapping.minBlankNodeIndex_ + mapping.blankNodeBlocks_.size() *
                                       ad_utility::BlankNodeManager::blockSize_;

  IndexImpl target{ad_utility::makeUnlimitedAllocator<Id>()};
  IndexClonerAccess::applyConfiguration(
      target, makeTargetConfiguration(source, nextBlankNodeIndex));
  target.setOnDiskBase(targetBaseName);
  target.setKbName(source.getKbName());
  target.blocksizePermutationPerColumn() =
      source.blocksizePermutationPerColumn();
  target.usePatterns() = source.usePatterns();
  target.loadAllPermutations() = IndexClonerAccess::loadAllPermutations(source);
  target.memoryLimitIndexBuilding() = memoryLimit;

  size_t numRenamed = 0;
  auto pending = collectPendingWords(source, sourceId, targetId, localVocab,
                                     mapping, numRenamed);
  const auto& comparator = source.getVocab().getCaseComparator();
  ql::ranges::sort(pending, [&comparator](const auto& a, const auto& b) {
    return comparator.isLessInTotalWithExternalFlag(a.word_, a.isExternal_,
                                                    b.word_, b.isExternal_);
  });
  auto numMerged = writeNewVocabulary(source, target, targetBaseName, pending,
                                      sourceId, mapping);
  copySettingsFile(source, targetBaseName);
  IndexClonerAccess::writeConfiguration(target);

  auto hasPatternId = remapSpecialWord(source, mapping, HAS_PATTERN_PREDICATE);
  auto internalGraphId =
      remapSpecialWord(source, mapping, QLEVER_INTERNAL_GRAPH_IRI);
  auto sourceHasPattern = sourceSpecialId(source, HAS_PATTERN_PREDICATE);

  auto sorters = IndexClonerAccess::makeEmptySorters(target);
  pushRemappedPermutation(source.PSO(), state, mapping, std::nullopt, handle,
                          *sorters.firstPermutationSorter_);
  pushRemappedPermutation(source.PSO().internalPermutation(), state, mapping,
                          sourceHasPattern, handle,
                          *sorters.internalTriplesPso_);
  IndexClonerAccess::createPermutations(target, sorters, nextBlankNodeIndex,
                                        hasPatternId, internalGraphId);
  auto numTriples = static_cast<Index::NumNormalAndInternal>(
      IndexClonerAccess::configuration(target).at("num-triples"));
  return CloneResult{numRenamed, numMerged, numTriples.normal,
                     numTriples.internal};
}

}  // namespace

// _____________________________________________________________________________
CloneResult cloneIndexWithRenamedId(
    const IndexImpl& source, const std::string& targetBaseName,
    std::string_view sourceId, std::string_view targetId,
    const std::shared_ptr<const LocatedTriplesState>& state,
    const std::vector<LocalVocabIndex>& localVocab,
    const indexRebuilder::OwnedBlocks& ownedBlocks,
    ad_utility::MemorySize memoryLimit,
    const ad_utility::SharedCancellationHandle& handle) {
  checkCloneIsPossible(source, targetBaseName, sourceId, targetId);
  try {
    return writeClone(source, targetBaseName, sourceId, targetId, *state,
                      localVocab, ownedBlocks, memoryLimit, handle);
  } catch (...) {
    removeIndexFiles(targetBaseName);
    throw;
  }
}

}  // namespace qlever

#endif  // QLEVER_REDUCED_FEATURE_SET_FOR_CPP17
