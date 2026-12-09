#ifndef QLEVER_SRC_QLEVERCLICONTEXT_H
#define QLEVER_SRC_QLEVERCLICONTEXT_H

#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "engine/ExecuteUpdate.h"
#include "engine/ExportQueryExecutionTrees.h"
#include "engine/MaterializedViews.h"
#include "engine/NamedResultCache.h"
#include "engine/QueryExecutionContext.h"
#include "engine/QueryPlanner.h"
#include "engine/SortPerformanceEstimator.h"
#include "global/Constants.h"
#include "global/Id.h"
#include "global/IdTriple.h"
#include "global/RuntimeParameters.h"
#include "index/DeltaTriples.h"
#include "index/Index.h"
#include "index/IndexCloner.h"
#include "index/IndexImpl.h"
#include "index/IndexRebuilder.h"
#include "index/LocalVocab.h"
#include "index/TextIndexBuilder.h"
#include "libqlever/Qlever.h"
#include "libqlever/QleverTypes.h"
#include "parser/ParsedQuery.h"
#include "parser/SparqlParser.h"
#include "util/AllocatorWithLimit.h"
#include "util/CancellationHandle.h"
#include "util/Exception.h"
#include "util/SourceLocation.h"
#include "util/StringUtils.h"
#include "util/TimeTracer.h"
#include "util/Timer.h"
#include "util/http/MediaTypes.h"
#include "util/json.h"

namespace qlever {

// This is a local replacement for the qlever::Qlever class to bypass the broken
// core file (Qlever.cpp). It replicates the state and initialization logic of
// qlever::Qlever but ensures compatibility with the latest repo APIs.
//
// THREAD-SAFETY (C3): This class is NOT thread-safe. It must only be accessed
// from a single thread at a time. cache_, namedResultCache_, and
// materializedViewsManager_ are marked mutable because they are updated during
// logically-const query operations, but they carry no internal synchronization
// guarantees in the CLI context. query() and update() must not be called
// concurrently. If concurrent access is ever required, an external mutex must
// guard all method calls.
class QleverCliContext {
 public:
  mutable QueryResultCache cache_{};
  ad_utility::AllocatorWithLimit<Id> allocator_;
  SortPerformanceEstimator sortPerformanceEstimator_;
  Index index_;
  mutable NamedResultCache namedResultCache_;
  mutable MaterializedViewsManager materializedViewsManager_;
  bool enablePatternTrick_;

  explicit QleverCliContext(const EngineConfig& config)
      : allocator_{ad_utility::AllocatorWithLimit<Id>{
            ad_utility::makeAllocationMemoryLeftThreadsafeObject(
                config.memoryLimit_.value_or(DEFAULT_MEM_FOR_QUERIES))}},
        index_{allocator_},
        enablePatternTrick_{!config.noPatterns_} {
    // Load the index from disk.
    index_.usePatterns() = enablePatternTrick_;
    index_.loadAllPermutations() = !config.onlyPsoAndPos_;
    index_.createFromOnDiskIndex(config.baseName_, config.persistUpdates_);
    if (config.loadTextIndex_) {
      index_.addTextFromOnDiskIndex();
    }

    materializedViewsManager_.setOnDiskBase(config.baseName_);

    // Estimate the cost of sorting operations (needed for query planning).
    sortPerformanceEstimator_.computeEstimatesExpensively(
        allocator_, index_.numTriples().normalAndInternal_() *
                        PERCENTAGE_OF_TRIPLES_FOR_SORT_ESTIMATE / 100);
  }

  // Local query plan struct that carries the CancellationHandle created during
  // planning so that the same handle is reused during execution (C4 fix).
  struct QueryPlan {
    std::shared_ptr<QueryExecutionTree> qet;
    std::shared_ptr<QueryExecutionContext> qec;
    ParsedQuery parsedQuery;
    std::shared_ptr<ad_utility::CancellationHandle<>> handle;
  };

  QueryPlan parseAndPlanQuery(std::string query) const {
    // Upstream's `QueryExecutionContext` now takes the index and the
    // materialized-views manager as `shared_ptr`s (so it can keep them alive).
    // This context owns both by value and outlives every QEC it creates, so we
    // hand out non-owning aliasing `shared_ptr`s (empty owner => no deleter).
    auto qecPtr = std::make_shared<QueryExecutionContext>(
        std::shared_ptr<const Index>(std::shared_ptr<void>{}, &index_), &cache_,
        allocator_, sortPerformanceEstimator_, &namedResultCache_,
        std::shared_ptr<MaterializedViewsManager>(std::shared_ptr<void>{},
                                                  &materializedViewsManager_));
    auto parsedQuery = SparqlParser::parseQuery(
        &index_.getImpl().encodedIriManager(), std::move(query), {});
    auto handle = std::make_shared<ad_utility::CancellationHandle<>>();
    QueryPlanner qp{qecPtr.get(), handle};
    qp.setEnablePatternTrick(enablePatternTrick_);
    auto qet = qp.createExecutionTree(parsedQuery);
    qet.isRoot() = true;

    auto qetPtr = std::make_shared<QueryExecutionTree>(std::move(qet));
    return {qetPtr, std::move(qecPtr), std::move(parsedQuery),
            std::move(handle)};
  }

  // A consumer of serialized result chunks. See `queryToSink`.
  using ResultSink = std::function<void(const std::string&)>;

  // Run a planned query and hand each serialized chunk to `sink` as it is
  // produced.
  //
  // WHY THIS IS THE PRIMITIVE, AND `query()` BELOW THE CONVENIENCE
  // --------------------------------------------------------------
  // `ExportQueryExecutionTrees::computeResult` returns a LAZY generator that
  // serializes the result in ~1MB chunks. Accumulating those chunks into one
  // `std::string` — which is all `query()` used to do, and all the CLI ever did
  // with the result — throws that away twice over:
  //
  //  - Peak memory grows with the size of the SERIALIZED response, and that
  //    buffer is allocated on the default allocator, NOT the
  //    `AllocatorWithLimit<Id>` that `--allocator-memory-gb` bounds. So a
  //    CONSTRUCT extracting a large subgraph can dwarf its own memory limit
  //    while staying entirely invisible to it. N-Triples text is typically
  //    larger than the `IdTable` it was serialized from, so this is not a
  //    marginal overhead.
  //  - Time-to-first-byte becomes time-to-LAST-byte: nothing can be written to
  //    the client until the final row has been computed.
  //
  // Error behaviour is unchanged, because `computeResult` already wraps its
  // generator in `convertStreamGeneratorForChunkedTransfer`: that eagerly
  // computes the first chunk, so an exception in the first ~1MB of output is
  // thrown from `computeResult` itself, before `sink` is ever called. Failures
  // after that point are appended to the output as a `!!!!>>#` marker rather
  // than raised — which is what already happened, just into a string instead of
  // onto the wire.
  void queryToSink(const QueryPlan& queryPlan, const ResultSink& sink,
                   ad_utility::MediaType mediaType =
                       ad_utility::MediaType::sparqlJson) const {
    ad_utility::Timer timer{ad_utility::Timer::Started};
    // Reuse the same handle that was used during planning.
    auto handle = queryPlan.handle;
    auto responseGenerator = ExportQueryExecutionTrees::computeResult(
        queryPlan.parsedQuery, *queryPlan.qet, mediaType, timer,
        std::move(handle));
    for (const auto& batch : responseGenerator) {
      sink(batch);
    }
  }

  void queryToSink(std::string queryString, const ResultSink& sink,
                   ad_utility::MediaType mediaType =
                       ad_utility::MediaType::sparqlJson) const {
    queryToSink(parseAndPlanQuery(std::move(queryString)), sink, mediaType);
  }

  // Buffering convenience wrapper. Correct for callers that genuinely need the
  // whole result in memory (an UPDATE's metadata, a materialized view, a
  // document count); prefer `queryToSink` for anything user-facing, which is
  // unbounded in size.
  std::string query(const QueryPlan& queryPlan,
                    ad_utility::MediaType mediaType =
                        ad_utility::MediaType::sparqlJson) const {
    std::string result;
    queryToSink(
        queryPlan, [&result](const std::string& batch) { result += batch; },
        mediaType);
    return result;
  }

  std::string query(std::string queryString,
                    ad_utility::MediaType mediaType =
                        ad_utility::MediaType::sparqlJson) const {
    return query(parseAndPlanQuery(std::move(queryString)), mediaType);
  }

  void update(const std::string& updateQuery) {
    auto handle = std::make_shared<ad_utility::CancellationHandle<>>();
    auto qec = createQec();
    auto parsedQueries = SparqlParser::parseUpdate(
        index_.getBlankNodeManager(), &index_.getImpl().encodedIriManager(),
        updateQuery, {});

    QueryPlanner planner{qec.get(), handle};
    planner.setEnablePatternTrick(enablePatternTrick_);

    index_.deltaTriplesManager().modify<UpdateMetadata>(
        std::function<UpdateMetadata(DeltaTriples&)>(
            [&](DeltaTriples& deltaTriples) mutable {
              UpdateMetadata lastMetadata;
              for (auto& parsedQuery : parsedQueries) {
                auto qet = planner.createExecutionTree(parsedQuery);
                lastMetadata = ExecuteUpdate::executeUpdate(
                    index_, parsedQuery, qet, deltaTriples, handle);
              }
              return lastMetadata;
            }));
  }

  const Index::Vocab& getVocab() const { return index_.getVocab(); }

  const EncodedIriManager& encodedIriManager() const {
    return index_.encodedIriManager();
  }

  // Apply an arbitrary run of insert/delete batches to the delta triples under
  // a SINGLE `modify` call, then consolidate, persist and publish exactly once.
  //
  // WHY THIS EXISTS: every `DeltaTriplesManager::modify` call does four things
  // that are O(whole delta) rather than O(batch) — consolidate the located
  // triples, serialize the entire delta to `.update-triples`, recompute the
  // augmented block metadata, and deep-copy the located-triples state for a new
  // snapshot. The `write`/`delete` commands feed the parser one
  // `DEFAULT_PARSER_BUFFER_SIZE` (10 MB) block at a time, so calling
  // `insertTriples`/`deleteTriples` per block paid all four per block. That
  // made a multi-block input O(blocks × delta), and — the actual bug — it made
  // the command NON-ATOMIC: a parse error in block N had already committed
  // blocks 0..N-1 to `.update-triples`, so the caller got a non-zero exit and
  // an error on stderr while part of its input was silently persisted.
  //
  // Callers must use `Consolidate::No` for the individual batches inside `fn`;
  // the one required `consolidateAll()` happens here, before `modify` updates
  // the augmented metadata (which requires consolidated blocks).
  void withDeltaTriples(const std::function<void(DeltaTriples&)>& fn) {
    index_.deltaTriplesManager().modify<void>(
        std::function<void(DeltaTriples&)>([&fn](DeltaTriples& deltaTriples) {
          fn(deltaTriples);
          deltaTriples.consolidateAll();
        }));
  }

  // NOTE: the single-batch `insertTriples(triples, localVocab)` and
  // `deleteTriples(triples, localVocab)` wrappers were REMOVED in favour of
  // `withDeltaTriples` above. Each was one `modify` call, so calling either in
  // a loop — which is what `write`/`delete` did, once per 10 MB parser block —
  // paid four O(delta) costs per block and persisted each block as it went,
  // making a multi-block write non-atomic. Do not reintroduce them: a caller
  // that wants several batches wants one `withDeltaTriples`, and a caller that
  // wants exactly one batch gets the same thing with a single `Consolidate::No`
  // call inside.

  void binaryRebuild(const std::string& indexBaseName,
                     const std::string& outputBaseName = "") {
    const std::string& outBase =
        outputBaseName.empty() ? indexBaseName : outputBaseName;
    auto handle = std::make_shared<ad_utility::CancellationHandle<>>();
    auto logFileName = outBase + ".rebuild-index-log.txt";
    auto [currentSnapshot, localVocabCopy, ownedBlocks] =
        index_.deltaTriplesManager()
            .getCurrentLocatedTriplesSharedStateWithVocab();
    qlever::materializeToIndex(index_.getImpl(), outBase, currentSnapshot,
                               localVocabCopy, ownedBlocks, handle,
                               logFileName);
  }

  qlever::CloneResult cloneIndex(const std::string& targetBaseName,
                                 const std::string& sourceId,
                                 const std::string& targetId) {
    auto handle = std::make_shared<ad_utility::CancellationHandle<>>();
    auto [snapshot, localVocab, ownedBlocks] =
        index_.deltaTriplesManager()
            .getCurrentLocatedTriplesSharedStateWithVocab();
    return qlever::cloneIndexWithRenamedId(
        index_.getImpl(), targetBaseName, sourceId, targetId, snapshot,
        localVocab, ownedBlocks, index_.memoryLimitIndexBuilding(), handle);
  }

  // Return the current delta triple counts (inserted, deleted).
  // Used by executeBinaryRebuild to skip the rebuild when there are no changes.
  DeltaTriplesCount getDeltaCounts() {
    return index_.deltaTriplesManager().modify<DeltaTriplesCount>(
        std::function<DeltaTriplesCount(DeltaTriples&)>(
            [](DeltaTriples& dt) { return dt.getCounts(); }),
        /*writeToDiskAfterRequest=*/false,
        /*updateMetadataAfterRequest=*/false);
  }

  void queryAndPinResultWithName(
      QueryExecutionContext::PinResultWithName options, std::string queryStr) {
    auto queryPlan = parseAndPlanQuery(std::move(queryStr));
    queryPlan.qec->pinResultWithName() = std::move(options);
    [[maybe_unused]] auto result = this->query(queryPlan);
  }

  void queryAndPinResultWithName(std::string name, std::string queryStr) {
    queryAndPinResultWithName(
        QueryExecutionContext::PinResultWithName{std::move(name)},
        std::move(queryStr));
  }

  // Execute a SELECT query and write its result as a materialized view to disk.
  // The view name must consist only of alphanumerics and hyphens.
  void writeMaterializedView(const std::string& name,
                             const std::string& queryString) {
    auto plan = parseAndPlanQuery(queryString);
    // Upstream unified `qlever::QueryPlan` (a tuple) and `PlannedQuery` into a
    // single `qlever::PlannedQuery` class (#3011).
    qlever::PlannedQuery plannedQuery{plan.parsedQuery, *plan.qet, *plan.qec};
    materializedViewsManager_.writeViewToDisk(name, plannedQuery);
  }

  // Load a previously written materialized view from disk into memory so that
  // it can be referenced in queries via the magic predicate or SERVICE syntax.
  void loadMaterializedView(const std::string& name) const {
    // Upstream #2937 gave `loadView` a `QueryExecutionContext*` parameter that
    // is forwarded to `MaterializedView::computeCacheKey` for cache-key based
    // query rewriting. Passing a real QEC (rather than `nullptr`, which skips
    // that analysis) keeps the loaded view eligible for rewriting, matching
    // what the server does.
    auto qec = createQec();
    materializedViewsManager_.loadView(name, qec.get());
  }

  static void validateConfig(const IndexBuilderConfig& config) {
    if (config.kScoringParam_ < 0) {
      throw std::invalid_argument("The value of bm25-k must be >= 0");
    }
    if (config.bScoringParam_ < 0 || config.bScoringParam_ > 1) {
      throw std::invalid_argument(
          "The value of bm25-b must be between and "
          "including 0 and 1");
    }
    if (!(config.wordsAndDocsFileSpecified() ||
          (config.wordsfile_.empty() && config.docsfile_.empty()))) {
      throw std::runtime_error(absl::StrCat(
          "Only specified ",
          config.wordsfile_.empty() ? "docsfile" : "wordsfile",
          ". Both or none of docsfile and wordsfile have to be given to build "
          "text index. If none are given the option to add words from literals "
          "has to be true. For details see --help."));
    }
  }

  std::shared_ptr<QueryExecutionContext> createQec() const {
    // Non-owning aliasing `shared_ptr`s; see `parseAndPlanQuery` for details.
    return std::make_shared<QueryExecutionContext>(
        std::shared_ptr<const Index>(std::shared_ptr<void>{}, &index_), &cache_,
        allocator_, sortPerformanceEstimator_, &namedResultCache_,
        std::shared_ptr<MaterializedViewsManager>(std::shared_ptr<void>{},
                                                  &materializedViewsManager_));
  }

  static void buildIndex(IndexBuilderConfig config) {
    auto indexPtr =
        std::make_unique<Index>(ad_utility::makeUnlimitedAllocator<Id>());
    Index& index = *indexPtr;

    if (config.memoryLimit_.has_value()) {
      index.memoryLimitIndexBuilding() = config.memoryLimit_.value();
    }
    if (config.parserBufferSize_.has_value()) {
      index.parserBufferSize() = config.parserBufferSize_.value();
    }
    index.setOnDiskBase(config.baseName_);
    index.setKeepTempFiles(config.keepTemporaryFiles_);
    index.setSettingsFile(config.settingsFile_);
    index.loadAllPermutations() = !config.onlyPsoAndPos_;
    index.getImpl().setVocabularyTypeForIndexBuilding(config.vocabType_);
    index.getImpl().setPrefixesForEncodedValues(
        config.prefixesForIdEncodedIris_);

    if (config.textIndexName_.empty() && !config.wordsfile_.empty()) {
      config.textIndexName_ =
          ad_utility::getLastPartOfString(config.wordsfile_, '/');
    }

    index.setKbName(config.kbIndexName_);
    index.setTextName(config.textIndexName_);
    index.usePatterns() = !config.noPatterns_;

    if (!config.onlyAddTextIndex_) {
      AD_CONTRACT_CHECK(!config.inputFiles_.empty());
      index.createFromFiles(config.inputFiles_);
    }

    if (config.wordsAndDocsFileSpecified() || config.addWordsFromLiterals_) {
#ifndef QLEVER_REDUCED_FEATURE_SET_FOR_CPP17
      auto textIndexBuilder = TextIndexBuilder(
          ad_utility::makeUnlimitedAllocator<Id>(), index.getOnDiskBase());
      textIndexBuilder.buildTextIndexFile(
          config.wordsAndDocsFileSpecified()
              ? std::make_optional(
                    std::make_pair(config.wordsfile_, config.docsfile_))
              : std::nullopt,
          config.addWordsFromLiterals_, config.textScoringMetric_,
          {config.bScoringParam_, config.kScoringParam_});
      if (!config.docsfile_.empty()) {
        textIndexBuilder.buildDocsDB(config.docsfile_);
      }
#endif
    }
  }
};

}  // namespace qlever

#endif  // QLEVER_SRC_QLEVERCLICONTEXT_H
