#include <catch2/catch_test_macros.hpp>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>
#include <QString>
#include "services/files-service/windows/excluded-paths.hpp"

TEST_CASE("folder exclusion matches self and descendants but not sibling prefixes", "[windows][excluded]") {
  WinExcludedPaths const excluded{std::vector<std::string>{"  D:/foo/  ", "C:\\Program Files\\My App\\\\"}};

  CHECK(excluded.contains("D:\\foo"));
  CHECK(excluded.contains("D:\\foo\\"));
  CHECK(excluded.contains("d:/FOO/"));
  CHECK(excluded.contains("D:\\foo\\bar"));
  CHECK(excluded.contains("D:\\foo\\bar\\baz.txt"));
  CHECK(excluded.contains(std::string{"D:\\foo\\bar\\baz.txt"}));
  CHECK(excluded.contains("D:\\\\foo\\\\bar.txt"));
  CHECK(excluded.contains(std::wstring_view{L"D:\\foo\\bar.txt"}));
  CHECK(excluded.contains(std::filesystem::path{"D:\\foo\\bar.txt"}));
  CHECK(excluded.contains(QStringLiteral("c:\\program files\\my app\\bin\\app.exe")));

  CHECK_FALSE(excluded.contains("D:\\foobar"));
  CHECK_FALSE(excluded.contains("D:\\foobar\\baz.txt"));
  CHECK_FALSE(excluded.contains("D:\\fo"));
  CHECK_FALSE(excluded.contains("D:\\"));
  CHECK_FALSE(excluded.contains("C:\\foo"));
  CHECK_FALSE(excluded.contains("C:\\Program Files\\My App 2\\app.exe"));
}

TEST_CASE("drive exclusion accepts D:\\ and D: forms", "[windows][excluded]") {
  for (const char *input : {"D:\\", "D:/", "D:", "d:", "d:////"}) {
    WinExcludedPaths const excluded{std::vector<std::string>{input}};

    REQUIRE(excluded.size() == 1);
    CHECK(excluded.everythingExclusionTerms() == L"!\"D:\\\"");
    CHECK(excluded.prefixes() == std::vector<std::wstring>{L"D:\\"});

    CHECK(excluded.contains("D:\\"));
    CHECK(excluded.contains("d:/"));
    CHECK(excluded.contains("D:"));
    CHECK(excluded.contains("D:\\file.txt"));
    CHECK(excluded.contains("d:\\sub\\nested\\file.txt"));

    CHECK_FALSE(excluded.contains("E:\\file.txt"));
    CHECK_FALSE(excluded.contains("D:relative.txt"));
    CHECK_FALSE(excluded.contains("C:\\D\\file.txt"));
  }
}

TEST_CASE("UNC roots and folders match case-insensitively with boundary checks", "[windows][excluded]") {
  WinExcludedPaths const excluded{std::vector<std::string>{"//Server/Share/", "\\\\nas\\media\\archive\\"}};

  CHECK(excluded.contains("\\\\server\\share"));
  CHECK(excluded.contains("\\\\SERVER\\SHARE\\"));
  CHECK(excluded.contains("\\\\server\\share\\doc.pdf"));
  CHECK(excluded.contains("//server/share/sub/doc.pdf"));
  CHECK(excluded.contains("\\\\NAS\\MEDIA\\ARCHIVE\\2026\\a.zip"));

  CHECK_FALSE(excluded.contains("\\\\server\\share2\\doc.pdf"));
  CHECK_FALSE(excluded.contains("\\\\server2\\share\\doc.pdf"));
  CHECK_FALSE(excluded.contains("\\\\nas\\media\\archive2\\a.zip"));
  CHECK_FALSE(excluded.contains("\\\\nas\\media\\other.zip"));

  CHECK(excluded.everythingExclusionTerms() == L"!\"\\\\Server\\Share\\\" !\"\\\\nas\\media\\archive\\\"");
  CHECK(excluded.prefixes() ==
        std::vector<std::wstring>{L"\\\\Server\\Share\\", L"\\\\nas\\media\\archive\\"});
}

TEST_CASE("extended-length Windows prefixes are handled", "[windows][excluded]") {
  WinExcludedPaths const excluded{
      std::vector<std::string>{"\\\\?\\D:\\LongPath\\", "\\\\?\\UNC\\srv\\share\\dir"}};

  CHECK(excluded.contains("D:\\LongPath\\file.txt"));
  CHECK(excluded.contains("\\\\?\\D:\\longpath\\file.txt"));
  CHECK(excluded.contains("\\\\srv\\share\\dir\\file.txt"));
  CHECK(excluded.contains("\\\\?\\UNC\\SRV\\SHARE\\DIR\\file.txt"));
  CHECK_FALSE(excluded.contains("\\\\?\\D:\\LongPath2\\file.txt"));
  CHECK(excluded.everythingExclusionTerms() == L"!\"D:\\LongPath\\\" !\"\\\\srv\\share\\dir\\\"");
}

TEST_CASE("non-ASCII paths match case-insensitively", "[windows][excluded]") {
  WinExcludedPaths const excluded{
      std::vector<std::string>{"C:\\Übung\\Café", "D:\\Документы\\Проект", "E:\\Ελλάδα", "F:\\資料\\😀"}};

  CHECK(excluded.contains("c:\\übung\\café\\note.txt"));
  CHECK(excluded.contains("C:\\ÜBUNG\\CAFÉ"));
  CHECK(excluded.contains("D:\\документы\\проект\\файл.docx"));
  CHECK(excluded.contains("e:\\ελλάδα\\αθήνα.jpg"));
  CHECK(excluded.contains("F:\\資料\\😀\\item.txt"));

  CHECK_FALSE(excluded.contains("C:\\übung\\cafés\\note.txt"));
  CHECK_FALSE(excluded.contains("D:\\документы\\проекты\\файл.docx"));
  CHECK_FALSE(excluded.contains("F:\\資料\\😀2\\item.txt"));
}

TEST_CASE("duplicates and nested subfolders are collapsed", "[windows][excluded]") {
  WinExcludedPaths const nested{std::vector<std::string>{"D:\\foo\\bar", "D:\\foo", "d:/foo/", "D:\\foobar"}};

  CHECK(nested.size() == 2);
  CHECK(nested.everythingExclusionTerms() == L"!\"D:\\foo\\\" !\"D:\\foobar\\\"");

  WinExcludedPaths const driveCoversChild{std::vector<std::string>{"D:\\foo\\bar", "d:"}};

  CHECK(driveCoversChild.size() == 1);
  CHECK(driveCoversChild.everythingExclusionTerms() == L"!\"D:\\\"");
}

TEST_CASE("blank and invalid entries are ignored and never exclude everything", "[windows][excluded]") {
  WinExcludedPaths const excluded{std::vector<std::string>{
      "",
      "   ",
      "\t\n",
      "/",
      "\\",
      "///",
      "\\\\",
      ".",
      "..",
      "relative",
      "relative\\dir",
      "\\rooted-no-drive",
      "/rooted-no-drive",
      ":",
      ":\\",
      "1:\\",
      "D:relative",
      "\\\\server-only",
      "\\\\server-only\\",
      "\\\\?\\",
      "\\\\.\\C:",
      "C:\\foo\\..",
      "C:\\foo\\.",
      "C:\\bad\"quote",
      "C:\\bad\nline",
  }};

  CHECK(excluded.empty());
  CHECK(excluded.everythingExclusionTerms().empty());
  CHECK(excluded.prefixes().empty());
  CHECK_FALSE(excluded.contains("C:\\Users\\file.txt"));
  CHECK_FALSE(excluded.contains("D:\\"));
  CHECK_FALSE(excluded.contains("\\\\server\\share\\file.txt"));
  CHECK_FALSE(excluded.contains(""));
}
