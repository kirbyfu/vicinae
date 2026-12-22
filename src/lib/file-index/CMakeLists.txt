cmake_minimum_required(VERSION 3.16)
set(PROJECT_NAME vicinae-file-index)
project(${PROJECT_NAME} CXX)

find_package(Threads REQUIRED)

add_library(${PROJECT_NAME} STATIC
	src/index.cpp
	src/query.cpp
	src/snapshot.cpp
	src/text.cpp
	src/thread-pool.cpp
	src/usn.cpp
)
add_library(vicinae::file-index ALIAS ${PROJECT_NAME})

if (WIN32)
	target_sources(${PROJECT_NAME} PRIVATE src/volume.cpp src/volume-indexer.cpp)
	target_compile_definitions(${PROJECT_NAME} PRIVATE NOMINMAX)
endif()

target_include_directories(${PROJECT_NAME} PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(${PROJECT_NAME} PUBLIC Threads::Threads)
target_compile_features(${PROJECT_NAME} PUBLIC cxx_std_23)

# a debug build of the scanner would make every search slow
if (NOT MSVC)
	target_compile_options(${PROJECT_NAME} PRIVATE -O3)
endif()

if (BUILD_TESTS)
	add_executable(${PROJECT_NAME}-tests tests/main.cpp tests/synthetic.cpp)
	target_link_libraries(${PROJECT_NAME}-tests PRIVATE vicinae::file-index)
endif()
