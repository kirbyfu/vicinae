#include <catch2/catch_test_macros.hpp>
#include "builtins/file/file-category-filter.hpp"

TEST_CASE("folders-only toggles from All and back without marking persistent", "[file-category-filter]") {
  FileCategoryFilterState state;

  CHECK(state.current() == FileCategoryFilterState::ALL_INDEX);
  CHECK_FALSE(state.isFoldersOnly());
  CHECK_FALSE(state.isTemporaryToggle());
  CHECK(state.nextToggleTarget() == FileCategoryFilterState::DIRECTORIES_INDEX);

  CHECK(state.toggleFoldersOnly() == FileCategoryFilterState::DIRECTORIES_INDEX);
  CHECK(state.current() == FileCategoryFilterState::DIRECTORIES_INDEX);
  CHECK(state.isFoldersOnly());
  CHECK(state.isTemporaryToggle());
  CHECK(state.nextToggleTarget() == FileCategoryFilterState::ALL_INDEX);

  CHECK(state.toggleFoldersOnly() == FileCategoryFilterState::ALL_INDEX);
  CHECK(state.current() == FileCategoryFilterState::ALL_INDEX);
  CHECK_FALSE(state.isFoldersOnly());
  CHECK_FALSE(state.isTemporaryToggle());
  CHECK(state.nextToggleTarget() == FileCategoryFilterState::DIRECTORIES_INDEX);
}

TEST_CASE("folders-only toggles from a non-All category and restores it", "[file-category-filter]") {
  constexpr int IMAGES_INDEX = 3;
  FileCategoryFilterState state;
  state.restore(IMAGES_INDEX);

  CHECK(state.current() == IMAGES_INDEX);
  CHECK_FALSE(state.isTemporaryToggle());
  CHECK(state.nextToggleTarget() == FileCategoryFilterState::DIRECTORIES_INDEX);

  CHECK(state.toggleFoldersOnly() == FileCategoryFilterState::DIRECTORIES_INDEX);
  CHECK(state.isFoldersOnly());
  CHECK(state.isTemporaryToggle());
  CHECK(state.nextToggleTarget() == IMAGES_INDEX);

  CHECK(state.toggleFoldersOnly() == IMAGES_INDEX);
  CHECK(state.current() == IMAGES_INDEX);
  CHECK_FALSE(state.isTemporaryToggle());
  CHECK(state.nextToggleTarget() == FileCategoryFilterState::DIRECTORIES_INDEX);
}

TEST_CASE("folders-only toggles to All when started on persisted Directories", "[file-category-filter]") {
  FileCategoryFilterState state;
  state.restore(FileCategoryFilterState::DIRECTORIES_INDEX);

  CHECK(state.isFoldersOnly());
  CHECK_FALSE(state.isTemporaryToggle());
  CHECK(state.nextToggleTarget() == FileCategoryFilterState::ALL_INDEX);

  CHECK(state.toggleFoldersOnly() == FileCategoryFilterState::ALL_INDEX);
  CHECK(state.current() == FileCategoryFilterState::ALL_INDEX);
  CHECK_FALSE(state.isTemporaryToggle());

  CHECK(state.toggleFoldersOnly() == FileCategoryFilterState::DIRECTORIES_INDEX);
  CHECK(state.isFoldersOnly());
  CHECK(state.isTemporaryToggle());
  CHECK(state.nextToggleTarget() == FileCategoryFilterState::ALL_INDEX);
}

TEST_CASE("dropdown selection clears temporary toggle state", "[file-category-filter]") {
  constexpr int IMAGES_INDEX = 3;
  constexpr int VIDEOS_INDEX = 4;
  FileCategoryFilterState state;
  state.restore(IMAGES_INDEX);

  state.toggleFoldersOnly();
  REQUIRE(state.isFoldersOnly());
  REQUIRE(state.isTemporaryToggle());
  REQUIRE(state.nextToggleTarget() == IMAGES_INDEX);

  SECTION("choosing Directories in the dropdown commits it as non-temporary") {
    CHECK_FALSE(state.apply(FileCategoryFilterState::DIRECTORIES_INDEX, /*persist=*/true));
    CHECK(state.isFoldersOnly());
    CHECK_FALSE(state.isTemporaryToggle());
    CHECK(state.nextToggleTarget() == FileCategoryFilterState::ALL_INDEX);
  }

  SECTION("choosing another category in the dropdown switches and clears temporary state") {
    CHECK(state.apply(VIDEOS_INDEX, /*persist=*/true));
    CHECK(state.current() == VIDEOS_INDEX);
    CHECK_FALSE(state.isTemporaryToggle());
    CHECK(state.nextToggleTarget() == FileCategoryFilterState::DIRECTORIES_INDEX);
  }
}
