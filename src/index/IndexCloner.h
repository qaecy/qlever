//  Copyright 2026 The QLever Authors, in particular:
//
//  2026 Qaecy
//
//  UNIVERSITY OF FREIBURG: Chair of Algorithms and Data Structures
//
// You may not use this file except in compliance with the Apache 2.0 License,
// which can be found in the `LICENSE` file at the root of the QLever project.

#ifndef QLEVER_SRC_INDEX_INDEXCLONER_H
#define QLEVER_SRC_INDEX_INDEXCLONER_H

#include <string>
#include <string_view>
#include <vector>

#include "global/IndexTypes.h"
#include "index/DeltaTriples.h"
#include "index/IndexImpl.h"
#include "index/IndexRebuilderTypes.h"
#include "util/CancellationHandle.h"
#include "util/MemorySize/MemorySize.h"

namespace qlever {

// The statistics of a finished clone.
struct CloneResult {
  // The number of words (of the vocabulary and of the local vocab) that
  // contained `sourceId` and were renamed.
  size_t wordsRenamed_;
  // The number of words that were not written because an equal word was
  // already written (collisions after renaming).
  size_t wordsMerged_;
  size_t numTriplesNormal_;
  size_t numTriplesInternal_;
};

// Write a new index at `targetBaseName` that is a copy of `source` (including
// the delta triples in `state`, the words in `localVocab` and the blank nodes
// in `ownedBlocks`) where every occurrence of `sourceId` in a word is replaced
// by `targetId`. The new index has no delta layer, no text index and no
// materialized views. Throws `std::invalid_argument` (before anything is
// written) if the clone is not possible, and deletes everything that was
// written to `targetBaseName` if it fails later.
CloneResult cloneIndexWithRenamedId(
    const IndexImpl& source, const std::string& targetBaseName,
    std::string_view sourceId, std::string_view targetId,
    const LocatedTriplesSharedState& state,
    const std::vector<LocalVocabIndex>& localVocab,
    const indexRebuilder::OwnedBlocks& ownedBlocks,
    ad_utility::MemorySize memoryLimit,
    const ad_utility::SharedCancellationHandle& handle);

}  // namespace qlever

#endif  // QLEVER_SRC_INDEX_INDEXCLONER_H
