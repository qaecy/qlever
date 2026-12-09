//  Copyright 2026 The QLever Authors, in particular:
//
//  2026 Qaecy
//
//  UNIVERSITY OF FREIBURG: Chair of Algorithms and Data Structures

#include <absl/cleanup/cleanup.h>
#include <absl/strings/str_replace.h>
#include <gmock/gmock.h>

#include <algorithm>
#include <array>
#include <functional>
#include <iterator>
#include <set>
#include <sstream>
#include <string>
#include <vector>

#include "../util/GTestHelpers.h"
#include "../util/IndexTestHelpers.h"
#include "backports/filesystem.h"
#include "global/Constants.h"
#include "index/IndexCloner.h"
#include "index/IndexRebuilder.h"
#include "index/TripleComponentConversions.h"

namespace {

using StringTriple = std::array<std::string, 4>;
using ad_utility::testing::TestIndexConfig;
using ::testing::ElementsAre;

constexpr std::string_view sourceId = "projC";
constexpr std::string_view targetId = "projA2";

// `<x/projC/2>` collides with the foreign `<x/projA2/2>` after the rename, and
// `<x/zz> <p> <c>` is the triple that the delta layer deletes.
const std::string zzTriple = "<http://x/zz> <http://x/p> <http://x/c> . ";
const std::string commonTriples =
    "<http://x/projC/1> <http://x/p> <http://x/projB/1> . "
    "<http://x/projC/1> <http://x/q> \"label projC\" . "
    "<http://x/other> <http://x/p> <http://x/projC/1> . "
    "<http://x/zz> <http://x/q> <http://x/c> . "
    "<http://x/projC/2> <http://x/p> <http://x/c> . "
    "<http://x/projA2/2> <http://x/p> <http://x/c> . "
    "<http://x/projA2/dup> <http://x/p> <http://x/c> . "
    "<http://x/projC/1> <http://x/p> _:bn . ";
// The first and the third triple have a word without `sourceId`; the second
// becomes a duplicate of the foreign `<x/projA2/dup>` after the rename.
const std::string deltaTriples =
    "<http://x/projC/new> <http://x/p> <http://x/c> . "
    "<http://x/fresh> <http://x/p> <http://x/c> . "
    "<http://x/projC/dup> <http://x/q> <http://x/c> . ";

std::string rename(std::string_view text, std::string_view from,
                   std::string_view to) {
  return absl::StrReplaceAll(text, {{from, to}});
}

std::vector<std::string> vocabWords(const Index& index) {
  std::vector<std::string> result;
  for (const auto& [idx, word] : index.getVocab().scanAll()) {
    result.emplace_back(word);
  }
  return result;
}

// Words of `Id`s that are not in the vocabulary are compared by their bits.
std::string idToString(const Index& index, Id id) {
  std::ostringstream stream;
  id.getDatatype() == Datatype::VocabIndex
      ? stream << index.indexToString(id.getVocabIndex())
      : stream << id;
  return stream.str();
}

std::set<StringTriple> allTriples(Index& index) {
  auto state =
      index.deltaTriplesManager().getCurrentLocatedTriplesSharedState();
  const auto& pso = index.getImpl().PSO();
  Permutation::ScanSpecAndBlocks spec{
      ScanSpecification{std::nullopt, std::nullopt, std::nullopt},
      pso.getAugmentedMetadataForPermutation(*state)};
  std::vector<ColumnIndex> additionalColumns{ADDITIONAL_COLUMN_GRAPH_ID};
  auto handle =
      std::make_shared<ad_utility::SharedCancellationHandle::element_type>();
  auto table = pso.scan(spec, additionalColumns, handle, *state);
  std::set<StringTriple> result;
  for (size_t row = 0; row < table.numRows(); ++row) {
    result.insert(StringTriple{
        idToString(index, table(row, 1)), idToString(index, table(row, 0)),
        idToString(index, table(row, 2)), idToString(index, table(row, 3))});
  }
  return result;
}

// The predicates of every pattern, as strings.
std::multiset<std::vector<std::string>> patternPredicates(const Index& index) {
  std::multiset<std::vector<std::string>> result;
  for (const auto& pattern : index.getPatterns()) {
    std::vector<std::string> predicates;
    for (Id id : pattern) {
      predicates.push_back(idToString(index, id));
    }
    std::sort(predicates.begin(), predicates.end());
    result.insert(std::move(predicates));
  }
  return result;
}

Id idOf(const Index& index, std::string_view iri) {
  return toValueId(
             TripleComponent{ad_utility::triple_component::Iri::fromIriref(
                 std::string{iri})},
             index)
      .value();
}

Id localIdOf(const Index& index, LocalVocab& vocab, std::string_view iri) {
  return Id::makeFromLocalVocabIndex(
      vocab.getIndexAndAddIfNotContained(LocalVocabEntry::fromIriref(
          std::string{iri}, index.getLocalVocabContext())));
}

Index openIndex(const std::string& base, bool usePatterns,
                bool loadAllPermutations) {
  Index index{ad_utility::makeUnlimitedAllocator<Id>()};
  index.usePatterns() = usePatterns;
  index.loadAllPermutations() = loadAllPermutations;
  index.createFromOnDiskIndex(base, false);
  return index;
}

auto makeHandle() {
  return std::make_shared<ad_utility::SharedCancellationHandle::element_type>();
}

// Insert the triples of `deltaTriples` (as local words) and delete `zzTriple`.
void applyDelta(Index& index) {
  auto handle = makeHandle();
  index.deltaTriplesManager().modify<void>([&](DeltaTriples& delta) {
    auto g = idOf(index, DEFAULT_GRAPH_IRI);
    auto p = idOf(index, "<http://x/p>");
    auto q = idOf(index, "<http://x/q>");
    auto c = idOf(index, "<http://x/c>");
    LocalVocab outsideVocab;
    delta.insertTriples(
        handle,
        {IdTriple<0>{std::array{
             localIdOf(index, outsideVocab, "<http://x/projC/new>"), p, c, g}},
         IdTriple<0>{std::array{
             localIdOf(index, outsideVocab, "<http://x/fresh>"), p, c, g}},
         IdTriple<0>{
             std::array{localIdOf(index, outsideVocab, "<http://x/projC/dup>"),
                        q, c, g}}});
    delta.deleteTriples(
        handle,
        {IdTriple<0>{std::array{idOf(index, "<http://x/zz>"), p, c, g}}});
  });
}

size_t numFilesIn(const std::string& folder) {
  return static_cast<size_t>(
      std::distance(ql::filesystem::directory_iterator{folder},
                    ql::filesystem::directory_iterator{}));
}

struct Params {
  std::string data;
  std::string_view from = sourceId;
  std::string_view to = targetId;
  qlever::Filetype type = qlever::Filetype::Turtle;
  std::optional<ad_utility::VocabularyType> vocabularyType = std::nullopt;
  std::vector<std::string> encodedPrefixes = {};
  bool usePatterns = false;
  bool loadAllPermutations = false;
};

TestIndexConfig makeConfig(const std::string& data, const Params& params) {
  TestIndexConfig config{data};
  config.indexType = params.type;
  config.vocabularyType = params.vocabularyType;
  config.usePatterns = params.usePatterns;
  config.loadAllPermutations = params.loadAllPermutations;
  if (!params.encodedPrefixes.empty()) {
    config.encodedPrefixesWithoutAngleBrackets = params.encodedPrefixes;
  }
  return config;
}

// Clone `params.data` (with `delta` applied to the source) and compare with an
// index built from `expectedData`, the data with the renamed words.
void expectCloneEqualsBuild(
    const Params& params, const std::string& expectedData,
    const std::function<void(Index&)>& delta = {},
    const std::function<void(Index&)>& extraChecks = {}) {
  auto index = ad_utility::testing::makeTestIndex(
      "cloneSource", makeConfig(params.data, params));
  if (delta) {
    delta(index);
  }
  auto expected = ad_utility::testing::makeTestIndex(
      "cloneExpected", makeConfig(expectedData, params));

  std::string baseFolder = gtestCurrentTestName();
  ql::filesystem::create_directory(baseFolder);
  absl::Cleanup removeFiles{
      [&baseFolder] { ql::filesystem::remove_all(baseFolder); }};
  std::string target = baseFolder + "/clone";
  auto sourceWords = vocabWords(index);
  auto [state, vocab, blankNodes] =
      index.deltaTriplesManager()
          .getCurrentLocatedTriplesSharedStateWithVocab();
  auto result = qlever::cloneIndexWithRenamedId(
      index.getImpl(), target, params.from, params.to, state, vocab, blankNodes,
      ad_utility::MemorySize::megabytes(100), makeHandle());

  auto clone =
      openIndex(target, params.usePatterns, params.loadAllPermutations);

  // The delta layer puts the language-tag predicate into its local vocab, which
  // the clone keeps like every other local-vocab word.
  auto cloneWords = vocabWords(clone);
  auto expectedWords = vocabWords(expected);
  std::vector<std::string> extraWords;
  std::set_difference(cloneWords.begin(), cloneWords.end(),
                      expectedWords.begin(), expectedWords.end(),
                      std::back_inserter(extraWords));
  if (!extraWords.empty()) {
    EXPECT_TRUE(delta);
    EXPECT_THAT(extraWords, ElementsAre(std::string{LANGUAGE_PREDICATE}));
  }
  std::erase(cloneWords, extraWords.empty() ? std::string{}
                                            : std::string{LANGUAGE_PREDICATE});
  EXPECT_EQ(cloneWords, expectedWords);

  EXPECT_EQ(allTriples(clone), allTriples(expected));
  EXPECT_EQ(clone.numTriples().normal, expected.numTriples().normal);
  EXPECT_EQ(clone.numTriples().internal, expected.numTriples().internal);
  EXPECT_EQ(clone.numDistinctPredicates().normal,
            expected.numDistinctPredicates().normal);
  EXPECT_EQ(clone.numDistinctPredicates().internal,
            expected.numDistinctPredicates().internal);
  EXPECT_EQ(result.numTriplesNormal_, expected.numTriples().normal);
  if (params.loadAllPermutations) {
    EXPECT_EQ(clone.numDistinctSubjects().normal,
              expected.numDistinctSubjects().normal);
    EXPECT_EQ(clone.numDistinctObjects().normal,
              expected.numDistinctObjects().normal);
  }
  if (!delta) {
    EXPECT_EQ(clone.getBlankNodeManager()->minIndex_,
              expected.getBlankNodeManager()->minIndex_);
  }
  if (params.usePatterns) {
    EXPECT_EQ(patternPredicates(clone), patternPredicates(expected));
  }

  // The vocabulary is sorted: every word is found at its own position.
  auto allCloneWords = vocabWords(clone);
  for (size_t i = 0; i < allCloneWords.size(); ++i) {
    VocabIndex found = VocabIndex::make(0);
    EXPECT_TRUE(clone.getVocab().getId(allCloneWords.at(i), &found));
    EXPECT_EQ(found.get(), i);
  }
  // The clone has its own, empty delta layer.
  int64_t numDeltaTriples = -1;
  clone.deltaTriplesManager().modify<void>([&numDeltaTriples](DeltaTriples& d) {
    numDeltaTriples =
        d.numInserted() + d.numDeleted() + d.numInternalInserted();
  });
  EXPECT_EQ(numDeltaTriples, 0);
  EXPECT_FALSE(ql::filesystem::exists(target + ".update-triples"));
  if (delta) {
    int64_t numSourceDelta = 0;
    index.deltaTriplesManager().modify<void>(
        [&numSourceDelta](DeltaTriples& d) {
          numSourceDelta = d.numInserted() + d.numDeleted();
        });
    EXPECT_GT(numSourceDelta, 0);
  }
  EXPECT_EQ(vocabWords(index), sourceWords);
  if (extraChecks) {
    extraChecks(clone);
  }
}

}  // namespace

// _____________________________________________________________________________
TEST(IndexCloner, cloneEqualsIndexBuiltFromRenamedInput) {
  for (const auto& vocabularyType :
       {ad_utility::VocabularyType::OnDiskCompressed,
        ad_utility::VocabularyType::InMemoryUncompressed}) {
    for (auto [usePatterns, loadAllPermutations] :
         {std::pair{false, false}, std::pair{false, true},
          std::pair{true, true}}) {
      for (bool withDelta : {false, true}) {
        SCOPED_TRACE(absl::StrCat(usePatterns, loadAllPermutations, withDelta));
        Params params{zzTriple + commonTriples};
        params.vocabularyType = vocabularyType;
        params.usePatterns = usePatterns;
        params.loadAllPermutations = loadAllPermutations;
        auto expectedData =
            withDelta ? rename(commonTriples + deltaTriples, sourceId, targetId)
                      : rename(zzTriple + commonTriples, sourceId, targetId);
        expectCloneEqualsBuild(
            params, expectedData,
            withDelta ? std::function<void(Index&)>{applyDelta}
                      : std::function<void(Index&)>{},
            [](Index& clone) {
              EXPECT_THAT(
                  vocabWords(clone),
                  ::testing::Not(::testing::Contains("<http://x/projC/1>")));
            });
      }
    }
  }
}

// _____________________________________________________________________________
TEST(IndexCloner, targetIdSortsBeforeBetweenAndAfterTheForeignWords) {
  // Foreign words lie between the old and the new position of the renamed one.
  std::string data =
      "<http://x/aaa/f> <http://x/p> <http://x/c> . "
      "<http://x/ddd/f> <http://x/p> <http://x/c> . "
      "<http://x/kkk/f> <http://x/p> <http://x/c> . "
      "<http://x/mmm/1> <http://x/p> <http://x/mmm/2> . "
      "<http://x/ppp/f> <http://x/p> <http://x/c> . "
      "<http://x/ttt/f> <http://x/p> <http://x/c> . "
      "<http://x/zzz/f> <http://x/p> <http://x/c> .";
  for (std::string_view target : {"000", "eee", "qqq", "zzzz"}) {
    SCOPED_TRACE(target);
    Params params{data, "mmm", target};
    expectCloneEqualsBuild(params, rename(data, "mmm", target));
  }
}

// _____________________________________________________________________________
TEST(IndexCloner, twoRenamedWordsBecomeTheSameWord) {
  // `<x/src/tgt>` and `<x/tgt/src>` both become `<x/tgt/tgt>`.
  std::string data =
      "<http://x/src/tgt> <http://x/p> <http://x/c> . "
      "<http://x/tgt/src> <http://x/q> <http://x/c> . "
      "<http://x/tgt/tgt> <http://x/r> <http://x/c> .";
  Params params{data, "src", "tgt"};
  expectCloneEqualsBuild(params, rename(data, "src", "tgt"));
}

// _____________________________________________________________________________
TEST(IndexCloner, languageTaggedLiteralWithTheId) {
  std::string data =
      "<http://x/s> <http://x/p> \"label projC\"@en . "
      "<http://x/s> <http://x/p> \"label projC\"@de . "
      "<http://x/s> <http://x/p> \"label projC\" . "
      "<http://x/s> <http://x/p> \"label other\"@en .";
  Params params{data};
  params.usePatterns = true;
  params.loadAllPermutations = true;
  expectCloneEqualsBuild(params, rename(data, sourceId, targetId));
}

// _____________________________________________________________________________
TEST(IndexCloner, namedGraphWithTheId) {
  std::string data =
      "<http://x/s> <http://x/p> <http://x/o> <http://x/g/projC> . "
      "<http://x/projC/s> <http://x/p> <http://x/o> <http://x/g/other> . "
      "<http://x/s> <http://x/p> <http://x/o> .";
  Params params{data};
  params.type = qlever::Filetype::NQuad;
  expectCloneEqualsBuild(params, rename(data, sourceId, targetId));
}

// _____________________________________________________________________________
TEST(IndexCloner, sourceIdAbsentGivesTheSameIndex) {
  std::string data =
      "<http://x/s> <http://x/p> <http://x/o> . "
      "<http://x/o> <http://x/q> \"lit\" .";
  Params params{data};
  params.usePatterns = true;
  params.loadAllPermutations = true;
  // The source is its own oracle, since nothing is renamed.
  auto index = ad_utility::testing::makeTestIndex("cloneSource",
                                                  makeConfig(data, params));
  std::string baseFolder = gtestCurrentTestName();
  ql::filesystem::create_directory(baseFolder);
  absl::Cleanup removeFiles{
      [&baseFolder] { ql::filesystem::remove_all(baseFolder); }};
  auto [state, vocab, blankNodes] =
      index.deltaTriplesManager()
          .getCurrentLocatedTriplesSharedStateWithVocab();
  auto result = qlever::cloneIndexWithRenamedId(
      index.getImpl(), baseFolder + "/clone", sourceId, targetId, state, vocab,
      blankNodes, ad_utility::MemorySize::megabytes(100), makeHandle());
  EXPECT_EQ(result.wordsRenamed_, 0u);
  auto clone = openIndex(baseFolder + "/clone", true, true);
  EXPECT_EQ(vocabWords(clone), vocabWords(index));
  EXPECT_EQ(allTriples(clone), allTriples(index));
  EXPECT_EQ(clone.numTriples().normal, index.numTriples().normal);
  EXPECT_EQ(clone.numTriples().internal, index.numTriples().internal);
  EXPECT_EQ(patternPredicates(clone), patternPredicates(index));
}

// _____________________________________________________________________________
TEST(IndexCloner, renamedWordThatBecomesEncodableIsEncoded) {
  // `<x/enc/1src>` cannot be encoded, but `<x/enc/17>` can.
  std::string data =
      "<http://x/enc/1src> <http://x/p> <http://x/c> . "
      "<http://x/enc/22> <http://x/p> <http://x/enc/1src> . "
      "<http://x/src/x> <http://x/p> <http://x/c> .";
  Params params{data, "src", "7"};
  params.encodedPrefixes = {"http://x/enc/"};
  expectCloneEqualsBuild(
      params, rename(data, "src", "7"), {}, [](Index& clone) {
        EXPECT_THAT(vocabWords(clone),
                    ::testing::Not(::testing::Contains("<http://x/enc/17>")));
      });
}

// _____________________________________________________________________________
TEST(IndexCloner, deltaWithBlankNodesAndLocalWordsEqualsRenamedRebuild) {
  for (bool usePatterns : {false, true}) {
    Params params{
        "<http://x/projC/1> <http://x/p> <http://x/projB/1> <http://x/g/projC> "
        ". "
        "<http://x/s> <http://x/p> <http://x/o> . "
        "<http://x/s> <http://x/p> _:b1 ."};
    params.type = qlever::Filetype::NQuad;
    params.usePatterns = usePatterns;
    params.loadAllPermutations = true;
    auto index = ad_utility::testing::makeTestIndex(
        "cloneSource", makeConfig(params.data, params));
    auto handle = makeHandle();
    auto minIndex = index.getBlankNodeManager()->minIndex_;
    index.deltaTriplesManager().modify<void>([&](DeltaTriples& delta) {
      auto g = idOf(index, DEFAULT_GRAPH_IRI);
      auto p = idOf(index, "<http://x/p>");
      auto namedGraph = idOf(index, "<http://x/g/projC>");
      auto blank =
          Id::makeFromBlankNodeIndex(BlankNodeIndex::make(minIndex + 7));
      LocalVocab outsideVocab;
      delta.insertTriples(
          handle, {IdTriple<0>{std::array{
                       blank, p, idOf(index, "<http://x/projC/1>"), g}},
                   IdTriple<0>{std::array{
                       localIdOf(index, outsideVocab, "<http://x/projC/local>"),
                       p, blank, namedGraph}},
                   IdTriple<0>{std::array{
                       localIdOf(index, outsideVocab, "<http://x/free>"), p,
                       blank, g}}});
      delta.deleteTriples(
          handle, {IdTriple<0>{std::array{idOf(index, "<http://x/s>"), p,
                                          idOf(index, "<http://x/o>"), g}}});
    });

    std::string baseFolder = gtestCurrentTestName();
    ql::filesystem::create_directory(baseFolder);
    absl::Cleanup removeFiles{
        [&baseFolder] { ql::filesystem::remove_all(baseFolder); }};
    auto [state, vocab, blankNodes] =
        index.deltaTriplesManager()
            .getCurrentLocatedTriplesSharedStateWithVocab();
    qlever::materializeToIndex(index.getImpl(), baseFolder + "/rebuilt", state,
                               vocab, blankNodes, handle,
                               baseFolder + "/rebuild.log");
    qlever::cloneIndexWithRenamedId(
        index.getImpl(), baseFolder + "/clone", sourceId, targetId, state,
        vocab, blankNodes, ad_utility::MemorySize::megabytes(100), handle);

    auto rebuilt = openIndex(baseFolder + "/rebuilt", usePatterns, true);
    auto clone = openIndex(baseFolder + "/clone", usePatterns, true);

    std::vector<std::string> renamedWords;
    for (const auto& word : vocabWords(rebuilt)) {
      renamedWords.push_back(rename(word, sourceId, targetId));
    }
    std::sort(renamedWords.begin(), renamedWords.end());
    renamedWords.erase(std::unique(renamedWords.begin(), renamedWords.end()),
                       renamedWords.end());
    EXPECT_EQ(vocabWords(clone), renamedWords);

    std::set<StringTriple> renamedTriples;
    for (auto triple : allTriples(rebuilt)) {
      for (auto& component : triple) {
        component = rename(component, sourceId, targetId);
      }
      renamedTriples.insert(triple);
    }
    EXPECT_EQ(allTriples(clone), renamedTriples);
    EXPECT_EQ(clone.numTriples().normal, rebuilt.numTriples().normal);
    // The rebuild keeps the stale has-pattern triples, the clone recomputes
    // them for the delta's subjects too.
    if (!usePatterns) {
      EXPECT_EQ(clone.numTriples().internal, rebuilt.numTriples().internal);
    }
    EXPECT_EQ(clone.numDistinctPredicates().normal,
              rebuilt.numDistinctPredicates().normal);
    if (usePatterns) {
      // The state after the delta, renamed, built from scratch.
      auto fresh = ad_utility::testing::makeTestIndex(
          "cloneFresh",
          makeConfig(
              rename("<http://x/projC/1> <http://x/p> <http://x/projB/1> "
                     "<http://x/g/projC> . "
                     "<http://x/s> <http://x/p> _:b1 . "
                     "_:b2 <http://x/p> <http://x/projC/1> . "
                     "<http://x/projC/local> <http://x/p> _:b2 "
                     "<http://x/g/projC> . "
                     "<http://x/free> <http://x/p> _:b2 .",
                     sourceId, targetId),
              params));
      EXPECT_EQ(patternPredicates(clone), patternPredicates(fresh));
      EXPECT_EQ(clone.numTriples().internal, fresh.numTriples().internal);
    }
    // The delta's blank nodes got a block of their own, like in the rebuild.
    EXPECT_GT(clone.getBlankNodeManager()->minIndex_, minIndex);
    EXPECT_EQ(clone.getBlankNodeManager()->minIndex_,
              rebuilt.getBlankNodeManager()->minIndex_);
  }
}

namespace {

void expectRefused(Index& index, const std::string& baseFolder,
                   std::string_view from, std::string_view to) {
  SCOPED_TRACE(absl::StrCat(from, " -> ", to));
  auto [state, vocab, blankNodes] =
      index.deltaTriplesManager()
          .getCurrentLocatedTriplesSharedStateWithVocab();
  EXPECT_THROW(
      qlever::cloneIndexWithRenamedId(
          index.getImpl(), baseFolder + "/clone", from, to, state, vocab,
          blankNodes, ad_utility::MemorySize::megabytes(100), makeHandle()),
      std::invalid_argument);
  EXPECT_EQ(numFilesIn(baseFolder), 0u);
}

}  // namespace

// _____________________________________________________________________________
TEST(IndexCloner, refusals) {
  std::string baseFolder = gtestCurrentTestName();
  auto index = ad_utility::testing::makeTestIndex(
      "cloneRefusalSource", TestIndexConfig{zzTriple + commonTriples});
  ql::filesystem::create_directory(baseFolder);
  absl::Cleanup removeFiles{
      [&baseFolder] { ql::filesystem::remove_all(baseFolder); }};

  expectRefused(index, baseFolder, "", targetId);
  expectRefused(index, baseFolder, sourceId, "");
  expectRefused(index, baseFolder, sourceId, sourceId);

  // The target is the source.
  auto [state, vocab, blankNodes] =
      index.deltaTriplesManager()
          .getCurrentLocatedTriplesSharedStateWithVocab();
  EXPECT_THROW(qlever::cloneIndexWithRenamedId(
                   index.getImpl(), index.getOnDiskBase(), sourceId, targetId,
                   state, vocab, blankNodes,
                   ad_utility::MemorySize::megabytes(100), makeHandle()),
               std::invalid_argument);

  // A target that already exists is refused and left alone.
  std::string target = baseFolder + "/clone";
  EXPECT_NO_THROW(qlever::cloneIndexWithRenamedId(
      index.getImpl(), target, sourceId, targetId, state, vocab, blankNodes,
      ad_utility::MemorySize::megabytes(100), makeHandle()));
  auto numFiles = numFilesIn(baseFolder);
  EXPECT_GT(numFiles, 0u);
  EXPECT_THROW(
      qlever::cloneIndexWithRenamedId(
          index.getImpl(), target, sourceId, targetId, state, vocab, blankNodes,
          ad_utility::MemorySize::megabytes(100), makeHandle()),
      std::invalid_argument);
  EXPECT_EQ(numFilesIn(baseFolder), numFiles);
}

// _____________________________________________________________________________
TEST(IndexCloner, refusesIdInEveryInternalWord) {
  std::string baseFolder = gtestCurrentTestName();
  auto index = ad_utility::testing::makeTestIndex(
      "cloneInternalSource", TestIndexConfig{zzTriple + commonTriples});
  ql::filesystem::create_directory(baseFolder);
  absl::Cleanup removeFiles{
      [&baseFolder] { ql::filesystem::remove_all(baseFolder); }};
  const std::vector<std::string_view> words{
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
  auto numWordsContaining = [&words](std::string_view part) {
    return std::count_if(words.begin(), words.end(), [part](auto word) {
      return word.find(part) != std::string_view::npos;
    });
  };
  for (std::string_view word : words) {
    // The shortest substring that no other internal word contains.
    std::optional<std::string> probe;
    for (size_t len = 3; len <= word.size() && !probe; ++len) {
      for (size_t start = 0; start + len <= word.size() && !probe; ++start) {
        auto candidate = word.substr(start, len);
        probe = numWordsContaining(candidate) == 1
                    ? std::optional{std::string{candidate}}
                    : std::nullopt;
      }
    }
    // The shared prefix is contained in every other word.
    EXPECT_TRUE(probe.has_value() || word == QLEVER_INTERNAL_PREFIX_URL)
        << word;
    if (probe) {
      EXPECT_EQ(numWordsContaining(*probe), 1);
      expectRefused(index, baseFolder, *probe, targetId);
      expectRefused(index, baseFolder, sourceId, *probe);
    }
  }
}

// _____________________________________________________________________________
TEST(IndexCloner, refusesTextIndex) {
  std::string baseFolder = gtestCurrentTestName();
  TestIndexConfig config{zzTriple + commonTriples};
  config.createTextIndex = true;
  auto index = ad_utility::testing::makeTestIndex("cloneTextSource", config);
  ql::filesystem::create_directory(baseFolder);
  absl::Cleanup removeFiles{
      [&baseFolder] { ql::filesystem::remove_all(baseFolder); }};
  expectRefused(index, baseFolder, sourceId, targetId);
}

// _____________________________________________________________________________
TEST(IndexCloner, refusesHasWordTriples) {
  std::string baseFolder = gtestCurrentTestName();
  TestIndexConfig config{zzTriple + commonTriples};
  config.addHasWordTriples = true;
  auto index = ad_utility::testing::makeTestIndex("cloneHasWordSource", config);
  ql::filesystem::create_directory(baseFolder);
  absl::Cleanup removeFiles{
      [&baseFolder] { ql::filesystem::remove_all(baseFolder); }};
  expectRefused(index, baseFolder, sourceId, targetId);
}

// _____________________________________________________________________________
TEST(IndexCloner, refusesSecondaryVocabulary) {
  std::string baseFolder = gtestCurrentTestName();
  TestIndexConfig config{zzTriple + commonTriples};
  config.secondaryVocabWords = std::vector<std::string>{"<http://x/zzz>"};
  auto index =
      ad_utility::testing::makeTestIndex("cloneSecondarySource", config);
  ql::filesystem::create_directory(baseFolder);
  absl::Cleanup removeFiles{
      [&baseFolder] { ql::filesystem::remove_all(baseFolder); }};
  expectRefused(index, baseFolder, sourceId, targetId);
}

// _____________________________________________________________________________
TEST(IndexCloner, refusesEncodedPrefixContainingTheId) {
  for (std::string prefix : {"http://x/projC/", "http://x/projA2/"}) {
    std::string baseFolder = gtestCurrentTestName();
    TestIndexConfig config{"<http://x/projC/1> <http://x/p> <http://x/c> ."};
    config.encodedPrefixesWithoutAngleBrackets =
        std::vector<std::string>{prefix};
    auto index =
        ad_utility::testing::makeTestIndex("cloneEncodedSource", config);
    ql::filesystem::create_directory(baseFolder);
    absl::Cleanup removeFiles{
        [&baseFolder] { ql::filesystem::remove_all(baseFolder); }};
    expectRefused(index, baseFolder, sourceId, targetId);
  }
}
