#include "synthetic.hpp"
#include <algorithm>
#include <array>
#include <cmath>
#include <numeric>
#include <system_error>
#include "file-index/text.hpp"

namespace fidx {

namespace {

constexpr auto WORDS = std::to_array<std::string_view>(
    {"project",    "projects",  "profile",  "program",    "property",  "process",  "provider", "protocol",
     "download",   "downloads", "document", "data",       "default",   "driver",   "device",   "display",
     "dialog",     "debug",     "desktop",  "detail",     "deploy",    "index",    "main",     "config",
     "settings",   "system",    "service",  "server",     "client",    "module",   "package",  "library",
     "common",     "core",      "utils",    "helper",     "test",      "tests",    "spec",     "build",
     "output",     "input",     "image",    "images",     "icon",      "icons",    "button",   "window",
     "windows",    "view",      "model",    "controller", "manager",   "factory",  "handler",  "event",
     "events",     "state",     "store",    "cache",      "temp",      "backup",   "archive",  "update",
     "install",    "setup",     "readme",   "license",    "changelog", "notes",    "report",   "invoice",
     "budget",     "meeting",   "summary",  "draft",      "final",     "copy",     "version",  "release",
     "resource",   "resources", "locale",   "language",   "theme",     "style",    "styles",   "font",
     "fonts",      "audio",     "video",    "music",      "photo",     "photos",   "camera",   "screen",
     "screenshot", "record",    "stream",   "network",    "security",  "policy",   "schema",   "query",
     "table",      "column",    "database", "storage",    "memory",    "thread",   "task",     "queue",
     "worker",     "parser",    "lexer",    "token",      "syntax",    "compiler", "runtime",  "engine",
     "render",     "shader",    "texture",  "mesh",       "material",  "scene",    "camera",   "light",
     "shadow",     "physics",   "player",   "level",      "map",       "world",    "item",     "array",
     "string",     "number",    "object",   "function",   "iterator",  "promise",  "async",    "plugin",
     "extension",  "adapter",   "bridge",   "proxy",      "router",    "route",    "page",     "layout",
     "header",     "footer",    "sidebar",  "menu",       "list",      "grid",     "form",     "field",
     "label",      "text",      "intl",     "unicode",    "format",    "date",     "time",     "calendar",
     "clock",      "timer",     "zone",     "user",       "account",   "login",    "session",  "auth",
     "crypto",     "hash",      "sign",     "cert",       "shell",     "explorer", "search",   "filter",
     "sort",       "tree",      "graph",    "node",       "edge",      "kernel",   "base",     "net",
     "http",       "socket",    "remote",   "local",      "global",    "shared",   "public",   "private",
     "internal",   "legacy",    "modern",   "simple",     "advanced",  "custom",   "native"});

constexpr auto CJK = std::to_array<std::string_view>(
    {"项目", "文档",   "照片",     "报告",   "合同",      "会议",  "记录", "最终",
     "备份", "音乐",   "电影",     "下载",   "資料",      "写真",  "設定", "프로젝트",
     "문서", "проект", "Документ", "Резюме", "Übersicht", "Größe", "Café", "Señal"});

using Area = Synthesizer::Area;

template <typename T, std::size_t N> const T &pick(const std::array<T, N> &from, std::uint64_t random) {
  return from[random % N];
}

} // namespace

std::string_view Synthesizer::word() {
  // Squaring favours the front of the list, so some words are far more common than others.
  const auto u = unit();
  return WORDS[static_cast<std::size_t>(u * std::sqrt(u) * WORDS.size())];
}

std::string Synthesizer::words(unsigned count) {
  const auto style = below(5);
  std::string out;
  for (unsigned i = 0; i < count; ++i) {
    auto next = std::string(word());
    if (style == 1 || (style == 2 && i > 0)) next[0] = static_cast<char>(next[0] - 0x20);
    if (i > 0) out += style == 0 ? "-" : style == 3 ? "_" : style == 4 ? "." : "";
    out += next;
  }
  return out;
}

std::string Synthesizer::hex(unsigned digits) {
  std::string out;
  for (unsigned i = 0; i < digits; ++i) {
    out += "0123456789abcdef"[below(16)];
  }
  return out;
}

std::string Synthesizer::number(std::uint64_t bound, unsigned width) {
  auto out = std::to_string(below(bound));
  if (out.size() < width) out.insert(0, width - out.size(), '0');
  return out;
}

std::string Synthesizer::directoryName(Area area) {
  switch (area) {
  case Area::System:
    if (chance(0.7)) {
      return std::string(chance(0.7) ? "amd64" : "wow64") + "_microsoft-windows-" + words(2) +
             "_31bf3856ad364e35_10.0." + number(30000, 5) + "." + number(9000) + "_none_" + hex(16);
    }
    return words(1 + static_cast<unsigned>(below(2)));
  case Area::Programs:
    return chance(0.1) ? "{" + hex(8) + "-" + hex(4) + "-" + hex(4) + "-" + hex(4) + "-" + hex(12) + "}"
                       : words(1 + static_cast<unsigned>(below(2)));
  case Area::Packages:
    if (chance(0.12)) return "node_modules";
    if (chance(0.4))
      return std::string(pick(std::array{"dist", "lib", "src", "esm", "cjs", "types", "test"}, below(7)));
    return words(1 + static_cast<unsigned>(below(2)));
  case Area::Git:
    return hex(2);
  case Area::Photos:
    return "20" + number(27, 2) + "-" + number(12, 2);
  case Area::Cache:
    return chance(0.5) ? hex(2) : words(1);
  case Area::Documents:
    if (chance(0.2)) return std::string(pick(CJK, below(CJK.size()))) + " " + number(40);
    return words(1) + " " + std::string(word());
  default:
    return words(1 + static_cast<unsigned>(below(2)));
  }
}

std::string Synthesizer::fileName(Area area) {
  const auto n = [&](unsigned most) { return 1 + static_cast<unsigned>(below(most)); };
  switch (area) {
  case Area::System:
    return words(n(3)) + pick(std::array{".dll", ".mui", ".dll.mui", ".exe", ".sys", ".cat", ".manifest",
                                         ".inf", ".ttf", ".mum"},
                              below(10));
  case Area::Programs:
    return words(n(3)) + pick(std::array{".dll", ".exe", ".pak", ".json", ".xml", ".png", ".txt", ".config",
                                         ".resources.dll", ".html", ".ico", ".bin"},
                              below(12));
  case Area::Packages:
    if (chance(0.12))
      return std::string(pick(std::array{"package.json", "README.md", "LICENSE", "index.js"}, below(4)));
    return words(n(2)) +
           pick(std::array{".js", ".d.ts", ".js.map", ".ts", ".mjs", ".cjs", ".json", ".md"}, below(8));
  case Area::Git:
    return hex(38);
  case Area::Source:
    return words(n(3)) + pick(std::array{".cpp", ".hpp", ".h", ".rs", ".py", ".ts", ".tsx", ".qml", ".obj",
                                         ".pdb", ".cs", ".go", ".md", ".cmake"},
                              below(14));
  case Area::Cache:
    if (chance(0.3)) return "f_" + hex(6);
    return chance(0.6) ? hex(chance(0.5) ? 32 : 40) : words(1) + "_" + hex(8) + ".tmp";
  case Area::Photos:
    return "IMG_20" + number(27, 2) + number(12, 2) + number(31, 2) + "_" + number(240000, 6) +
           pick(std::array{".jpg", ".JPG", ".heic", ".CR3", ".jpg.xmp"}, below(5));
  case Area::Documents: {
    std::string name = chance(0.15) ? std::string(pick(CJK, below(CJK.size()))) : words(1);
    for (auto left = below(4); left > 0; --left) {
      name += " " + std::string(word());
    }
    if (chance(0.2)) name += " (" + number(20) + ")";
    return name + pick(std::array{".docx", ".pdf", ".xlsx", ".pptx", ".txt", ".md", ".PDF"}, below(7));
  }
  case Area::Media:
    if (chance(0.04)) return "lord of mysteries - " + number(1432) + ".mkv";
    if (chance(0.01)) return "The Lord of the Rings " + number(2030) + " 1080p.mkv";
    return words(1) + " " + std::string(word()) + " - S" + number(20, 2) + "E" + number(24, 2) +
           pick(std::array{".mkv", ".mp4", ".srt", ".mp3", ".flac"}, below(5));
  }
  return words(2);
}

RecordStream synthesize(const SyntheticOptions &options) {
  struct Entry {
    double order;
    std::uint32_t parent; // index into directories
    std::uint32_t self;   // index into directories, or NONE
    Area area;
    std::uint8_t depth;
  };
  // Shares of files per area, loosely after a developer's Windows machine.
  constexpr std::array<double, Synthesizer::AREAS> FILE_SHARE{0.18, 0.20, 0.24, 0.06, 0.12,
                                                              0.10, 0.04, 0.05, 0.01};
  constexpr std::array<double, Synthesizer::AREAS> DIR_SHARE{0.26, 0.16, 0.32, 0.03, 0.12,
                                                             0.06, 0.01, 0.03, 0.01};

  Synthesizer random(options.seed);
  const auto pickArea = [&](const auto &shares) {
    auto u = random.unit();
    for (std::size_t a = 0; a < shares.size(); ++a) {
      if (u < shares[a]) return static_cast<Area>(a);
      u -= shares[a];
    }
    return Area::Programs;
  };

  const auto directoryCount = std::max<std::size_t>(options.entries / 8, Synthesizer::AREAS * 2);
  const auto fileCount = options.entries - std::min(options.entries, directoryCount);
  std::vector<Entry> entries;
  entries.reserve(options.entries);
  std::array<std::vector<std::uint32_t>, Synthesizer::AREAS> byArea;

  constexpr std::uint32_t ROOT = NONE;
  for (std::uint32_t d = 0; d < directoryCount; ++d) {
    const auto area = d < Synthesizer::AREAS ? static_cast<Area>(d) : pickArea(DIR_SHARE);
    auto &siblings = byArea[static_cast<std::size_t>(area)];
    std::uint32_t parent = ROOT;
    std::uint8_t depth = 1;
    if (!siblings.empty()) {
      // Preferring the shallower of two keeps the depth near what real volumes show (mean around 9).
      const auto a = siblings[random.below(siblings.size())];
      const auto b = siblings[random.below(siblings.size())];
      parent = random.chance(0.35) == (entries[a].depth < entries[b].depth) ? b : a;
      depth = static_cast<std::uint8_t>(std::min(entries[parent].depth + 1, 60));
    }
    entries.push_back({static_cast<double>(d), parent, d, area, depth});
    siblings.push_back(d);
  }
  for (std::size_t f = 0; f < fileCount; ++f) {
    const auto area = pickArea(FILE_SHARE);
    const auto &pool = byArea[static_cast<std::size_t>(area)];
    // The square skews files towards some directories, giving a long-tailed files-per-directory distribution.
    const auto u = random.unit();
    const auto parent = pool[static_cast<std::size_t>(u * u * static_cast<double>(pool.size()))];
    // Mostly created right after their directory; some reuse much older records.
    const auto order = random.chance(0.9) ? parent + random.unit() * 3 : random.unit() * directoryCount;
    entries.push_back({order, parent, NONE, area, 0});
  }

  std::vector<std::uint32_t> sequence(entries.size());
  std::iota(sequence.begin(), sequence.end(), 0U);
  std::ranges::stable_sort(sequence, {}, [&](std::uint32_t i) { return entries[i].order; });

  RecordStream stream;
  stream.frns.resize(entries.size());
  std::vector<std::uint64_t> directoryFrns(directoryCount);
  std::uint64_t record = 64;
  for (std::size_t i = 0; i < sequence.size(); ++i) {
    record += 1 + (random.chance(0.1) ? 1 : 0); // free records
    stream.frns[i] = record | ((1 + random.below(40)) << 48);
    if (const auto self = entries[sequence[i]].self; self != NONE) directoryFrns[self] = stream.frns[i];
  }

  stream.parents.reserve(entries.size());
  stream.mtimes.reserve(entries.size());
  stream.directories.reserve(entries.size());
  stream.nameEnds.reserve(entries.size());
  stream.names.reserve(entries.size() * 26);
  constexpr auto TOP = std::to_array<std::string_view>(
      {"Windows", "Program Files", "web", "repos", "Projects", "AppData", "Pictures", "Documents", "Videos"});
  for (const auto i : sequence) {
    const auto &entry = entries[i];
    std::string name;
    if (entry.parent == ROOT) {
      name = TOP[static_cast<std::size_t>(entry.area)];
    } else if (entry.self != NONE) {
      name = random.directoryName(entry.area);
    } else if (!options.harvestedNames.empty() && random.chance(0.7)) {
      name = options.harvestedNames[random.below(options.harvestedNames.size())];
    } else {
      name = random.fileName(entry.area);
    }
    stream.parents.push_back(entry.parent == ROOT ? 5 : directoryFrns[entry.parent]);
    stream.mtimes.push_back(static_cast<std::uint32_t>(1'500'000'000 + random.below(270'000'000)));
    stream.directories.push_back(entry.self != NONE ? 1 : 0);
    stream.names += utf8ToUtf16(name);
    stream.nameEnds.push_back(static_cast<std::uint32_t>(stream.names.size()));
  }
  return stream;
}

std::vector<std::string> harvestNames(const std::vector<std::filesystem::path> &roots, std::size_t limit) {
  std::vector<std::string> names;
  names.reserve(limit);
  constexpr auto OPTIONS = std::filesystem::directory_options::skip_permission_denied;
  for (const auto &root : roots) {
    const auto share = names.size() + (limit - names.size()) / (roots.size());
    std::error_code error;
    for (auto it = std::filesystem::recursive_directory_iterator(root, OPTIONS, error);
         !error && it != std::filesystem::recursive_directory_iterator() && names.size() < share;
         it.increment(error)) {
      const auto name = it->path().filename().u8string();
      names.emplace_back(name.begin(), name.end());
    }
  }
  return names;
}

void buildIndex(Index &index, const RecordStream &stream) {
  constexpr std::size_t BATCH = 4096;
  std::vector<Change> batch;
  std::vector<std::size_t> nameEnds;
  std::string names;
  batch.reserve(BATCH);
  nameEnds.reserve(BATCH);
  for (std::size_t begin = 0; begin < stream.size(); begin += BATCH) {
    const auto end = std::min(begin + BATCH, stream.size());
    batch.clear();
    names.clear();
    nameEnds.clear();
    for (auto i = begin; i < end; ++i) {
      appendUtf16AsUtf8(names, stream.name(i));
      nameEnds.push_back(names.size());
      batch.push_back({.record = {.frn = stream.frns[i],
                                  .parentFrn = stream.parents[i],
                                  .mtime = stream.mtimes[i],
                                  .isDirectory = stream.directories[i] != 0}});
    }
    std::size_t at = 0;
    for (std::size_t i = 0; i < batch.size(); ++i) {
      batch[i].record.name = std::string_view(names).substr(at, nameEnds[i] - at);
      at = nameEnds[i];
    }
    index.apply(batch);
  }
}

} // namespace fidx
