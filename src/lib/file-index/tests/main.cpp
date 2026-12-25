#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <thread>
#include "file-index/index.hpp"
#include "file-index/text.hpp"
#include "file-index/usn.hpp"
#include "reference.hpp"
#include "synthetic.hpp"

using namespace fidx;

#define CHECK(condition)                                                                                     \
  do {                                                                                                       \
    if (!(condition)) {                                                                                      \
      std::printf("FAILED %s:%d: %s\n", __FILE__, __LINE__, #condition);                                     \
      std::exit(1);                                                                                          \
    }                                                                                                        \
  } while (false)

namespace {

Change upsert(std::uint64_t frn, std::uint64_t parent, std::string_view name, bool directory = false,
              std::uint32_t mtime = 1) {
  return {
      .kind = Change::Kind::Upsert,
      .record = {.frn = frn, .parentFrn = parent, .name = name, .mtime = mtime, .isDirectory = directory}};
}
Change removal(std::uint64_t frn) { return {.kind = Change::Kind::Remove, .record = {.frn = frn}}; }

std::vector<std::string> paths(const QueryResult &result) {
  std::vector<std::string> out;
  for (const auto &hit : result.hits) {
    out.push_back(hit.path);
  }
  return out;
}

using Paths = std::vector<std::string>;

void testText() {
  CHECK(foldText("ÀÉÎ Straße ΣΊΣΥΦΟΣ Проект K") == "àéî straße σίσυφοσ проект k");
  CHECK(foldText("ς") == foldText("Σ"));
  CHECK(foldText("项目 プロジェクト 😀") == "项目 プロジェクト 😀");
  CHECK(foldText("\xff\xc3") == "\xff\xc3");
  std::u16string odd = u"a\xD800z\xDC00";
  odd += u"😀é";
  std::string utf8;
  appendUtf16AsUtf8(utf8, odd);
  CHECK(utf8ToUtf16(utf8) == odd);
  for (char32_t cp = 0x80; cp < 0x20000; ++cp) {
    CHECK(foldCodePoint(foldCodePoint(cp)) == foldCodePoint(cp));
  }
}

void testSemantics() {
  Index index;
  ThreadPool pool(2);
  const std::vector<Change> changes{
      upsert(20, 10, "Lord of Mysteries - 1.mkv"),
      upsert(10, 11, "Videos", true),
      upsert(11, 5, "Users", true),
      upsert(21, 10, "lord of nothing.txt"),
      upsert(22, 10, "Warlord offline.mkv"),
      upsert(23, 10, "МОСКВА Проект.MKV"),
      upsert(30, 5, "proj", true),
      upsert(31, 5, "proj.txt"),
      upsert(32, 5, "project.txt"),
      upsert(33, 5, "my-proj.txt"),
      upsert(34, 5, "MyProj.txt"),
      upsert(35, 5, "myproj.txt"),
      upsert(40, 999, "orphan proj"),
  };
  index.apply(changes);
  CHECK(index.checkInvariants().empty());

  const auto ask = [&](Query query) { return paths(index.search(query, pool)); };
  CHECK((ask({.text = "lord of mkv"}) ==
         Paths{"C:\\Users\\Videos\\Lord of Mysteries - 1.mkv", "C:\\Users\\Videos\\Warlord offline.mkv"}));
  CHECK((ask({.text = "MKV of  lord my"}) == Paths{"C:\\Users\\Videos\\Lord of Mysteries - 1.mkv"}));
  CHECK((ask({.text = "проект москва"}) == Paths{"C:\\Users\\Videos\\МОСКВА Проект.MKV"}));
  CHECK((ask({.text = "proj"}) == Paths{"C:\\proj", "C:\\proj.txt", "C:\\project.txt", "C:\\MyProj.txt",
                                        "C:\\my-proj.txt", "C:\\myproj.txt"}));
  CHECK((ask({.text = "proj", .foldersOnly = true}) == Paths{"C:\\proj"}));
  CHECK(ask({.text = "", .extensions = {"mkv"}}).size() == 3);
  CHECK((ask({.text = "lord", .extensions = {"txt", "pdf"}}) ==
         Paths{"C:\\Users\\Videos\\lord of nothing.txt"}));
  CHECK((ask({.text = "lord", .excludedExtensions = {"mkv"}}) ==
         Paths{"C:\\Users\\Videos\\lord of nothing.txt"}));
  CHECK(ask({.text = "proj", .filesOnly = true, .excludedExtensions = {"txt"}}).empty());
  CHECK(ask({.text = "", .foldersOnly = true}).size() == 3);
  CHECK(!ask({.text = "   "}).empty());
  CHECK(ask({.text = "users"}).size() == 1);
  CHECK(ask({.text = "porject"}).empty());
  CHECK(ask({.text = "videos lord"}).empty());
  CHECK((ask({.text = "lord users", .matchFolders = true}) ==
         Paths{"C:\\Users\\Videos\\lord of nothing.txt", "C:\\Users\\Videos\\Lord of Mysteries - 1.mkv",
               "C:\\Users\\Videos\\Warlord offline.mkv"}));
  CHECK((ask({.text = "vid use", .matchFolders = true}) == Paths{"C:\\Users\\Videos"})); // not what is inside
  CHECK((ask({.text = "use lord", .excludedExtensions = {"mkv"}, .matchFolders = true}) ==
         Paths{"C:\\Users\\Videos\\lord of nothing.txt"}));
  CHECK((ask({.text = "porject", .typoTolerant = true}) == Paths{"C:\\project.txt"}));

  // The folder's own items first, then those below it, then the rest, however well they match.
  index.apply(std::vector{upsert(50, 10, "Sub", true), upsert(51, 50, "lord"), upsert(52, 5, "lord")});
  CHECK((ask({.text = "lord", .limit = 5, .nearFolder = "c:\\users\\VIDEOS"}) ==
         Paths{"C:\\Users\\Videos\\lord of nothing.txt", "C:\\Users\\Videos\\Lord of Mysteries - 1.mkv",
               "C:\\Users\\Videos\\Warlord offline.mkv", "C:\\Users\\Videos\\Sub\\lord", "C:\\lord"}));
  CHECK((ask({.text = "lord", .limit = 2, .nearFolder = "C:\\"}) ==
         Paths{"C:\\lord", "C:\\Users\\Videos\\Sub\\lord"}));
  for (const std::string folder : {"C:\\missing", "D:\\Users\\Videos", "C:Users"}) {
    CHECK((ask({.text = "lord", .nearFolder = folder}) == ask({.text = "lord"})));
  }
  index.apply(std::vector{removal(50), removal(51), removal(52)});

  // A directory move changes descendants' paths; an unknown parent showing up reveals its children.
  const std::vector<Change> moves{upsert(11, 30, "Users", true), upsert(999, 5, "found", true)};
  index.apply(moves);
  CHECK((ask({.text = "москва"}) == Paths{"C:\\proj\\Users\\Videos\\МОСКВА Проект.MKV"}));
  CHECK((ask({.text = "orphan"}) == Paths{"C:\\found\\orphan proj"}));
}

void testExclusions() {
  Index index({}, {.paths = {"C:\\Windows\\WinSxS"}, .folderNames = {"node_modules"}});
  ThreadPool pool(2);
  const std::vector<Change> changes{
      upsert(10, 5, "windows", true), upsert(11, 10, "WINSXS", true), upsert(12, 11, "deep", true),
      upsert(13, 12, "needle.dll"),   upsert(14, 5, "web", true),     upsert(15, 14, "Node_Modules", true),
      upsert(16, 15, "needle.js"),    upsert(17, 5, "repo", true),    upsert(18, 17, "needle.cpp"),
  };
  index.apply(changes);
  index.partitionExcluded();
  CHECK(index.checkInvariants().empty());
  CHECK(index.stats().skippedChunks == 1);
  SearchSession session;
  const auto count = [&](std::string text) {
    const auto fresh = index.search({.text = text}, pool).totalMatches;
    CHECK(index.search({.text = text}, pool, &session).totalMatches == fresh);
    return fresh;
  };
  CHECK(count("needle") == 1);
  CHECK(count("winsxs") == 0);
  index.apply(std::vector{upsert(12, 5, "deep", true)}); // out of an excluded folder
  CHECK(count("needle") == 2);
  CHECK(index.checkInvariants().empty());
  index.apply(std::vector{upsert(17, 15, "repo", true)}); // into one
  CHECK(count("needle") == 1);
  index.apply(std::vector{upsert(15, 14, "modules", true)}); // renaming the excluded folder itself
  CHECK(count("needle") == 3);
  index.setExclusions({.paths = {"C:\\web"}, .folderNames = {}});
  CHECK(count("needle") == 1);
  index.setExclusions({});
  CHECK(count("needle") == 3);
  CHECK(index.checkInvariants().empty());
}

void compare(const QueryResult &got, const QueryResult &want, const char *how, const Query &query) {
  const bool same =
      (query.matchFolders ? got.totalMatches <= want.totalMatches : got.totalMatches == want.totalMatches) &&
      std::ranges::equal(got.hits, want.hits, [](const Hit &a, const Hit &b) {
        return a.path == b.path && a.frn == b.frn && a.tier == b.tier && a.mtime == b.mtime &&
               a.isDirectory == b.isDirectory;
      });
  if (same) return;
  std::printf("MISMATCH (%s) for '%s' foldersOnly=%d typo=%d: %llu matches, expected %llu\n", how,
              query.text.c_str(), query.foldersOnly, query.typoTolerant,
              static_cast<unsigned long long>(got.totalMatches),
              static_cast<unsigned long long>(want.totalMatches));
  for (std::size_t i = 0; i < std::max(got.hits.size(), want.hits.size()); ++i) {
    const auto show = [&](const QueryResult &r) {
      return i < r.hits.size() ? r.hits[i].path + " t" + std::to_string(static_cast<int>(r.hits[i].tier))
                               : "-";
    };
    if (show(got) != show(want)) {
      std::printf("  #%zu got %s, want %s\n", i, show(got).c_str(), show(want).c_str());
      break;
    }
  }
  std::exit(1);
}

/// Random mutations, compaction, rule changes and save/load, with fresh, incremental and typo-tolerant
/// queries checked against the reference after every batch.
void testDifferential(std::uint64_t seed, int rounds) {
  Synthesizer random(seed);
  const std::array<ExclusionRules, 3> ruleSets{
      ExclusionRules{},
      ExclusionRules{.paths = {"C:\\alpha", "C:\\beta\\alpha"}, .folderNames = {"node_modules"}},
      ExclusionRules{.paths = {"C:\\beta"}, .folderNames = {"Gamma", "x"}}};
  auto rules = ruleSets[random.below(3)];
  auto index = std::make_unique<Index>(IndexOptions{}, rules);
  ReferenceIndex reference(rules);
  ThreadPool pool(3);
  SearchSession session;

  constexpr auto DIRS = std::to_array<std::string_view>(
      {"alpha", "Beta", "gamma", "node_modules", "x", "Projekt", "Ünï", "資料", "a", "lord", "proj.d"});
  constexpr auto PARTS =
      std::to_array<std::string_view>({"lord", "Of", "MKV", "project", "Proj", "ab", "a", "ÄÖ", "资料", "K",
                                       "ẞ", "x", "1", "22", "pro", "Down", "loads"});
  constexpr auto SEPARATORS = std::to_array<std::string_view>({" ", "-", "", ".", "_", ""});
  constexpr auto EXTENSIONS = std::to_array<std::string_view>({".mkv", ".TXT", "", ".tar.gz", ".js"});
  const auto part = [&](const auto &list) { return std::string(list[random.below(list.size())]); };
  const auto fileName = [&] {
    auto name = part(PARTS);
    for (auto n = random.below(5); n > 0; --n) {
      name += part(SEPARATORS) + part(PARTS);
    }
    return name + part(EXTENSIONS);
  };
  // A small record space with reuse counters makes collisions, orphans and cycles common.
  const auto recordSpace = 40 + random.below(300);
  const auto frn = [&] { return (16 + random.below(recordSpace)) | ((1 + random.below(2)) << 48); };
  const auto anyFrn = [&]() -> std::uint64_t {
    if (reference.items().empty() || random.chance(0.3)) return frn();
    auto it = reference.items().begin();
    std::advance(
        it, static_cast<std::ptrdiff_t>(random.below(std::min<std::size_t>(reference.items().size(), 40))));
    return it->first;
  };

  for (int round = 0; round < rounds; ++round) {
    std::vector<Change> batch;
    std::deque<std::string> names;
    for (auto n = 1 + random.below(40); n > 0; --n) {
      const auto id = anyFrn();
      if (random.chance(0.25)) {
        batch.push_back(removal(id));
        continue;
      }
      const auto known = reference.items().find(id);
      const bool exists = known != reference.items().end();
      const bool directory = exists && random.chance(0.97) ? known->second.isDirectory : random.chance(0.35);
      const auto parent = random.chance(0.3)             ? 5
                          : exists && random.chance(0.4) ? known->second.parent
                                                         : anyFrn();
      names.push_back(exists && random.chance(0.4) ? known->second.name
                      : directory                  ? part(DIRS)
                                                   : fileName());
      batch.push_back(upsert(id, parent, names.back(), directory,
                             static_cast<std::uint32_t>(random.chance(0.1) ? 0 : random.below(5) + 1)));
    }
    index->apply(batch);
    for (const auto &change : batch) {
      reference.apply(change);
    }

    if (random.chance(0.1)) index->compactStep();
    if (random.chance(0.05)) index->partitionExcluded();
    if (random.chance(0.05)) {
      rules = ruleSets[random.below(3)];
      index->setExclusions(rules);
      reference.setRules(rules);
    }
    if (random.chance(0.05)) {
      const auto file = std::filesystem::current_path() / ("fidx-test-" + std::to_string(seed) + ".fidx");
      const JournalPosition saved{1, 2, round};
      CHECK(index->save(file, saved));
      JournalPosition position;
      auto loaded = Index::load(file, pool, position);
      CHECK(loaded && position.nextUsn == round);
      index = std::move(*loaded);
      session.clear();
      std::filesystem::remove(file);
    }
    if (const auto problem = index->checkInvariants(); !problem.empty()) {
      std::printf("INVARIANT seed %llu round %d: %s\n", static_cast<unsigned long long>(seed), round,
                  problem.c_str());
      std::exit(1);
    }

    // Type a query, with backspaces, and mutations landing between keystrokes on the next round.
    std::string text = part(PARTS);
    for (auto n = random.below(3); n > 0; --n) {
      text += " " + part(PARTS);
    }
    Query query{.text = {},
                .foldersOnly = random.chance(0.2),
                .limit = static_cast<std::uint32_t>(1 + random.below(30))};
    if (random.chance(0.2)) query.extensions = {"mkv", "txt"};
    if (random.chance(0.5)) {
      const auto folder = reference.items().empty() ? std::nullopt : reference.visiblePath(anyFrn());
      query.nearFolder = folder.value_or("C:");
    }
    for (std::size_t end = 1; end <= text.size(); ++end) {
      if ((static_cast<unsigned char>(text[end == text.size() ? end - 1 : end]) & 0xC0) == 0x80 &&
          end != text.size()) {
        continue;
      }
      query.text = text.substr(0, end);
      const auto want = reference.search(query);
      compare(index->search(query, pool), want, "fresh", query);
      compare(index->search(query, pool, &session), want, "incremental", query);
      if (end == text.size()) {
        query.matchFolders = true;
        compare(index->search(query, pool), reference.search(query), "folders", query);
        query.matchFolders = false;
        query.typoTolerant = true;
        if (query.text.size() > 2) std::swap(query.text[1], query.text[2]);
        if (std::ranges::all_of(query.text, [](char c) { return static_cast<unsigned char>(c) < 0x80; })) {
          compare(index->search(query, pool), reference.search(query), "typo", query);
        }
        query.typoTolerant = false;
      }
    }
  }
}

/// Enough records for many chunks, so chunk edges, the dense path, compaction groups and tail growth are
/// covered.
void testLarge() {
  const auto stream = synthesize({.entries = 120'000, .seed = 7, .harvestedNames = {}});
  const ExclusionRules rules{.paths = {"C:\\Windows"}, .folderNames = {"node_modules"}};
  Index index({}, rules);
  ReferenceIndex reference(rules);
  buildIndex(index, stream);
  std::string name;
  for (std::size_t i = 0; i < stream.size(); ++i) {
    name.clear();
    appendUtf16AsUtf8(name, stream.name(i));
    reference.apply(
        upsert(stream.frns[i], stream.parents[i], name, stream.directories[i] != 0, stream.mtimes[i]));
  }
  ThreadPool pool(4);
  SearchSession session;
  const auto verify = [&] {
    CHECK(index.checkInvariants().empty());
    for (const std::string text : {"p", "pr", "pro", "proj", "proj js", "lord", "lord of", "lord of mkv", "e",
                                   "zqxj", "in", "index ts", "проект", "a e i"}) {
      for (const bool folders : {false, true}) {
        const Query query{.text = text, .foldersOnly = folders};
        const auto want = reference.search(query);
        compare(index.search(query, pool), want, "large fresh", query);
        compare(index.search(query, pool, &session), want, "large incremental", query);
        const Query inFolders{.text = text, .foldersOnly = folders, .matchFolders = true};
        compare(index.search(inFolders, pool), reference.search(inFolders), "large folders", inFolders);
      }
    }
    const Query typo{.text = "porject", .typoTolerant = true};
    compare(index.search(typo, pool), reference.search(typo), "large typo", typo);
    const Query extension{.extensions = {"mkv"}};
    compare(index.search(extension, pool), reference.search(extension), "large extension", extension);
  };
  verify();
  index.partitionExcluded();
  verify();

  Synthesizer random(3);
  std::vector<Change> batch;
  std::deque<std::string> names;
  for (std::size_t i = 0; i < stream.size(); ++i) {
    if (stream.directories[i] == 0 && random.chance(0.55)) {
      batch.push_back(removal(stream.frns[i]));
    } else if (random.chance(0.1)) {
      names.push_back("renamed proj " + std::to_string(i));
      batch.push_back(upsert(stream.frns[i], stream.parents[i], names.back(), stream.directories[i] != 0, 9));
    }
  }
  index.apply(batch);
  for (const auto &change : batch) {
    reference.apply(change);
  }
  verify();
  const auto before = index.stats();
  int steps = 0;
  while (index.compactStep()) {
    ++steps;
    CHECK(steps < 1000);
  }
  const auto after = index.stats();
  CHECK(after.liveRecords == before.liveRecords);
  CHECK(after.deadRecords * 4 < after.liveRecords);
  CHECK(after.chunks < before.chunks);
  verify();
}

void testCancellation() {
  Index index;
  buildIndex(index, synthesize({.entries = 50'000, .seed = 2, .harvestedNames = {}}));
  ThreadPool pool(2);
  SearchSession session;
  std::stop_source stop;
  stop.request_stop();
  CHECK(index.search({.text = "p"}, pool, &session, stop.get_token()).cancelled);
  const auto after = index.search({.text = "pr"}, pool, &session);
  CHECK(!after.cancelled && !after.incremental && after.totalMatches > 0);
}

void testSnapshotCorruption() {
  Index index;
  buildIndex(index, synthesize({.entries = 40'000, .seed = 4, .harvestedNames = {}}));
  ThreadPool pool(2);
  const auto file = std::filesystem::current_path() / "fidx-corruption.fidx";
  CHECK(index.save(file, {7, 8, 9}));
  JournalPosition position;
  CHECK(Index::load(file, pool, position));
  CHECK(position.volumeSerial == 7 && position.journalId == 8 && position.nextUsn == 9);
  const auto size = std::filesystem::file_size(file);
  Synthesizer random(5);
  for (int i = 0; i < 40; ++i) {
    const auto at = static_cast<std::streamoff>(i < 10 ? random.below(64) : random.below(size));
    std::fstream io(file, std::ios::in | std::ios::out | std::ios::binary);
    io.seekg(at);
    const auto original = static_cast<char>(io.get());
    io.seekp(at);
    io.put(static_cast<char>(original ^ (1 << random.below(8))));
    io.close();
    CHECK(!Index::load(file, pool, position));
    io.open(file, std::ios::in | std::ios::out | std::ios::binary);
    io.seekp(at);
    io.put(original);
  }
  CHECK(Index::load(file, pool, position));
  std::filesystem::resize_file(file, size - 100);
  CHECK(!Index::load(file, pool, position));
  std::filesystem::remove(file);
}

/// Every batch flips two files together, so a reader that sees one without the other saw half a batch.
void testConcurrency() {
  Index index;
  buildIndex(index, synthesize({.entries = 60'000, .seed = 6, .harvestedNames = {}}));
  index.apply(std::vector{upsert(1ULL << 30, 5, "pairdir", true), upsert((1ULL << 30) + 1, 5, "state0 left"),
                          upsert((1ULL << 30) + 2, 5, "state0 right")});
  std::atomic<bool> stop = false;
  std::vector<std::thread> readers;
  for (int r = 0; r < 3; ++r) {
    readers.emplace_back([&] {
      ThreadPool pool(2);
      SearchSession session;
      while (!stop) {
        for (const auto *text : {"s", "st", "state", "state0"}) {
          const auto result = index.search({.text = text, .limit = 100'000}, pool, &session);
          CHECK(result.hits.size() == result.totalMatches);
          if (std::string_view(text) == "state0") CHECK(result.totalMatches == 0 || result.totalMatches == 2);
        }
      }
    });
  }
  for (int i = 1; i < 400; ++i) {
    const auto state = std::to_string(i % 2);
    const auto left = "state" + state + " left";
    const auto right = "state" + state + " right";
    const auto dir = i % 3 == 0 ? (1ULL << 30) : 5;
    index.apply(std::vector{upsert((1ULL << 30) + 1, dir, left), upsert((1ULL << 30) + 2, dir, right)});
    if (i % 50 == 0) index.compactStep();
  }
  stop = true;
  for (auto &reader : readers) {
    reader.join();
  }
  CHECK(index.checkInvariants().empty());
}

void putRecord(std::string &out, int major, std::uint64_t frn, std::uint64_t parent, std::int64_t usn,
               std::uint32_t reasons, std::uint32_t attributes, std::u16string_view name) {
  const auto put = [&](auto value) { out.append(reinterpret_cast<const char *>(&value), sizeof(value)); };
  const std::size_t fixed = major == 2 ? 60 : 76;
  const auto length = (fixed + name.size() * 2 + 7) / 8 * 8;
  const auto begin = out.size();
  put(static_cast<std::uint32_t>(length));
  put(static_cast<std::uint16_t>(major));
  put(std::uint16_t{0});
  for (const auto id : {frn, parent}) {
    put(id);
    if (major == 3) put(std::uint64_t{0});
  }
  put(usn);
  put(std::int64_t{133'000'000'000'000'000});
  put(reasons);
  put(std::uint32_t{0});
  put(std::uint32_t{0});
  put(attributes);
  put(static_cast<std::uint16_t>(name.size() * 2));
  put(static_cast<std::uint16_t>(fixed));
  for (const auto c : name) {
    put(c);
  }
  out.resize(begin + length);
}

void testUsn() {
  using namespace usn;
  const std::uint64_t dir = 50 | (3ULL << 48);
  const std::uint64_t file = 51 | (9ULL << 48);
  for (const int major : {2, 3}) {
    std::string bytes;
    putRecord(bytes, major, dir, 5, 100, reason::FILE_CREATE, ATTRIBUTE_DIRECTORY, u"Folder");
    putRecord(bytes, major, file, dir, 200, reason::FILE_CREATE, 0, u"new.txt");
    putRecord(bytes, major, file, dir, 300, reason::FILE_CREATE | reason::CLOSE, 0, u"new.txt");
    putRecord(bytes, major, file, dir, 400, reason::RENAME_OLD_NAME, 0, u"new.txt");
    putRecord(bytes, major, file, 5, 500, reason::RENAME_NEW_NAME, 0, u"Größe.txt");
    putRecord(bytes, major, 60, 5, 600, reason::RENAME_OLD_NAME, 0, u"lost.txt");
    putRecord(bytes, major, file, dir, 700, reason::HARD_LINK_CHANGE | reason::CLOSE, 0, u"link.txt");

    JournalTranslator translator;
    const std::span buffer(reinterpret_cast<const std::byte *>(bytes.data()), bytes.size());
    CHECK(forEachRecord(buffer, [&](const UsnRecord &record) { translator.add(record); }));
    Index index;
    index.apply(translator.take());
    CHECK(translator.take().empty());
    ThreadPool pool(1);
    CHECK((paths(index.search({.text = "GRÖSSE"}, pool)).empty()));
    CHECK((paths(index.search({.text = "GRÖ"}, pool)) == Paths{"C:\\Größe.txt"}));
    CHECK(index.search({.text = "GRÖ"}, pool).hits[0].mtime == 1'655'526'400);
    CHECK(index.search({.text = "txt"}, pool).totalMatches == 1);
    CHECK(translator.counters().renames == 1 && translator.counters().unpairedOldNames == 1);
    CHECK(translator.takeHardLinkChanges() == std::vector{file});

    std::string both;
    putRecord(both, major, file, dir, 750, reason::HARD_LINK_CHANGE | reason::RENAME_NEW_NAME, 0,
              u"moved.txt");
    CHECK(forEachRecord(std::as_bytes(std::span(both)), [&](const auto &record) { translator.add(record); }));
    index.apply(translator.take());
    CHECK((paths(index.search({.text = "txt"}, pool)) == Paths{"C:\\Folder\\moved.txt"}));

    std::string deletion;
    putRecord(deletion, major, file, 5, 800, reason::FILE_DELETE | reason::CLOSE, 0, u"Größe.txt");
    CHECK(forEachRecord(std::as_bytes(std::span(deletion)),
                        [&](const auto &record) { translator.add(record); }));
    index.apply(translator.take());
    CHECK(index.search({.text = "txt"}, pool).totalMatches == 0);

    for (std::size_t cut = 1; cut < bytes.size(); ++cut) {
      (void)forEachRecord(buffer.first(cut), [](const auto &) {});
    }
    Synthesizer random(1);
    for (int i = 0; i < 2000; ++i) {
      auto broken = bytes;
      broken[random.below(broken.size())] = static_cast<char>(random.below(256));
      (void)forEachRecord(std::as_bytes(std::span(broken)), [](const UsnRecord &record) {
        std::string name;
        appendUtf16AsUtf8(name, record.name);
      });
    }
  }
  // the unprivileged journal leaves out every name
  std::string nameless;
  putRecord(nameless, 2, file, 5, 900, reason::FILE_CREATE, 0, u"");
  putRecord(nameless, 2, file, 7, 901, reason::RENAME_NEW_NAME, 0, u"");
  putRecord(nameless, 2, file + 1, 7, 902, reason::FILE_CREATE, 0, u"");
  putRecord(nameless, 2, file + 2, 7, 903, reason::FILE_CREATE, 0, u"");
  putRecord(nameless, 2, file + 2, 7, 904, reason::FILE_DELETE | reason::CLOSE, 0, u"");
  JournalTranslator translator;
  CHECK(forEachRecord(std::as_bytes(std::span(nameless)), [&](const auto &r) { translator.add(r); }));
  CHECK(translator.take().size() == 1); // the removal needs no name
  auto unnamed = translator.takeUnnamed();
  CHECK(unnamed.size() == 1); // only the folder the file ended up in
  std::ranges::sort(unnamed[7]);
  const std::vector<std::uint64_t> moved{file, file + 1};
  CHECK(unnamed[7] == moved);
  CHECK(translator.takeUnnamed().empty());

  const JournalState journal{.journalId = 1, .firstUsn = 100, .nextUsn = 1000, .lowestValidUsn = 0};
  CHECK(planCatchUp({0, 1, 100}, journal) == CatchUp::Follow);
  CHECK(planCatchUp({0, 1, 1000}, journal) == CatchUp::Follow);
  CHECK(planCatchUp({0, 2, 500}, journal) == CatchUp::RebuildJournalReplaced);
  CHECK(planCatchUp({0, 1, 99}, journal) == CatchUp::RebuildRecordsLost);
  CHECK(planCatchUp({0, 1, 1001}, journal) == CatchUp::RebuildPositionInvalid);
}

} // namespace

/// Runs everything, or only the named test. `differential` takes an optional seed range so parts can run in
/// parallel.
int main(int argc, char **argv) {
  const std::string only = argc > 1 ? argv[1] : "";
  const int firstSeed = argc > 3 ? std::atoi(argv[2]) : 1;
  const int lastSeed = argc > 3 ? std::atoi(argv[3]) : 60;
  const auto run = [&](std::string_view name, auto &&test) {
    if (!only.empty() && only != name) return;
    test();
    std::printf("ok  %s\n", name.data());
    std::fflush(stdout);
  };
  run("text", testText);
  run("semantics", testSemantics);
  run("exclusions", testExclusions);
  run("usn", testUsn);
  run("cancellation", testCancellation);
  run("snapshot-corruption", testSnapshotCorruption);
  run("large", testLarge);
  run("concurrency", testConcurrency);
  run("differential", [&] {
    for (int seed = firstSeed; seed <= lastSeed; ++seed) {
      testDifferential(static_cast<std::uint64_t>(seed), 60);
    }
  });
  return 0;
}
