cmake_minimum_required(VERSION 3.24)
project(sqlite_headroom VERSION 0.1.0 LANGUAGES C CXX)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
if(MSVC)
  set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
endif()

include(FetchContent)
include(CTest)
find_package(Threads REQUIRED)

set(HEADROOM_SQLITE_ARCHIVE "" CACHE FILEPATH "Local copy of sqlite-amalgamation-3540100.zip for offline builds")
set(sqlite_source "https://www.sqlite.org/2026/sqlite-amalgamation-3540100.zip")
if(HEADROOM_SQLITE_ARCHIVE)
  set(sqlite_source "${HEADROOM_SQLITE_ARCHIVE}")
endif()
FetchContent_Declare(sqlite
  URL "${sqlite_source}"
  URL_HASH SHA3_256=92281c86e2957f9b9305890f9ac04204caa7b677cc868dc326d942689df28e30
)
FetchContent_MakeAvailable(sqlite)

add_library(headroom_sqlite STATIC "${sqlite_SOURCE_DIR}/sqlite3.c")
target_include_directories(headroom_sqlite PUBLIC "${sqlite_SOURCE_DIR}")
target_compile_definitions(headroom_sqlite PRIVATE SQLITE_OMIT_LOAD_EXTENSION SQLITE_MAX_WORKER_THREADS=0)
target_link_libraries(headroom_sqlite PUBLIC Threads::Threads)
if(UNIX)
  target_link_libraries(headroom_sqlite PUBLIC m)
endif()

# The installed executable carries its demo. The same SQL is available to users.
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS examples/seed.sql examples/upgrade.sql)
file(READ "${CMAKE_CURRENT_SOURCE_DIR}/examples/seed.sql" SEED_SQL)
file(READ "${CMAKE_CURRENT_SOURCE_DIR}/examples/upgrade.sql" UPGRADE_SQL)
configure_file(src/demo_sql.hpp.in generated/demo_sql.hpp @ONLY)

add_library(headroom_core STATIC src/profile.cpp src/tracking_vfs.cpp)
target_compile_features(headroom_core PUBLIC cxx_std_17)
target_include_directories(headroom_core PUBLIC src PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/generated")
target_link_libraries(headroom_core PUBLIC headroom_sqlite)

add_executable(sqlite-headroom src/main.cpp)
target_compile_definitions(sqlite-headroom PRIVATE HEADROOM_VERSION="${PROJECT_VERSION}")
target_link_libraries(sqlite-headroom PRIVATE headroom_core)
if(MINGW)
  target_link_options(sqlite-headroom PRIVATE -municode -static)
endif()
install(TARGETS sqlite-headroom RUNTIME DESTINATION bin)

if(BUILD_TESTING)
  add_executable(headroom-tests tests/integration.cpp)
  target_link_libraries(headroom-tests PRIVATE headroom_core)
  add_test(NAME profiler COMMAND headroom-tests)
  add_test(NAME cli COMMAND "${CMAKE_COMMAND}" "-DCLI=$<TARGET_FILE:sqlite-headroom>"
    -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/cli.cmake")
endif()
