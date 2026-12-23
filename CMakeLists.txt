cmake_minimum_required(VERSION 3.22)
project(replicated_exchange CXX)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()
set(CMAKE_CXX_FLAGS_RELEASE "-O3 -DNDEBUG")
set(CMAKE_CXX_FLAGS_RELWITHDEBINFO "-O2 -g")
set(SANITIZE "" CACHE STRING "address,undefined or thread")
add_compile_options(-Wall -Wextra -Wpedantic -Wshadow -Werror)
if(SANITIZE)
  add_compile_options(-fsanitize=${SANITIZE} -fno-sanitize-recover=all -fno-omit-frame-pointer -g)
  add_link_options(-fsanitize=${SANITIZE})
endif()
include_directories(include)
enable_testing()

function(rex_test name)
  add_executable(${name} tests/${name}.cpp)
  add_test(NAME ${name} COMMAND ${name} ${ARGN})
endfunction()

rex_test(engine_test)
rex_test(engine_fuzz)
rex_test(raft_test)
rex_test(itch_test)
add_executable(itch_replay tools/itch_replay.cpp)
add_executable(itch_commands tools/itch_commands.cpp)
rex_test(state_test)
if(NOT SANITIZE)  # sanitizers replace malloc themselves
  rex_test(alloc_test)
endif()

find_package(Threads REQUIRED)
add_executable(sim sim/main.cpp)
target_link_libraries(sim Threads::Threads)
add_executable(engine_bench bench/engine_bench.cpp)
add_executable(rex_server src/server_main.cpp)
target_link_libraries(rex_server Threads::Threads)
rex_test(spsc_test)
target_link_libraries(spsc_test Threads::Threads)
add_executable(kill_test tests/kill_test.cpp)
target_link_libraries(kill_test Threads::Threads)
add_executable(fsync_bench bench/fsync_bench.cpp)
add_executable(cluster_bench bench/cluster_bench.cpp)
target_link_libraries(cluster_bench Threads::Threads)
add_test(NAME kill_test COMMAND kill_test $<TARGET_FILE:rex_server> --rounds 5)

if(SANITIZE)
  add_test(NAME sim_short COMMAND sim --seeds 300 --threads 4)
  return()  # planted-bug builds add nothing under sanitizers
endif()
add_test(NAME sim_short COMMAND sim --seeds 2000 --threads 4)

# Test-only builds of the simulator, each with one deliberate bug that it must catch.
set(PLANTED_BUGS
  SKIP_FSYNC                 # reports writes durable without syncing them
  ACK_BEFORE_DURABLE         # votes and acknowledges before its own disk write finished
  FIGURE8                    # commits an old-term entry by counting replicas
  FORGET_VOTE                # forgets its vote after a restart
  VOTE_IGNORES_LOG           # votes for candidates with an out-of-date log
  ALWAYS_TRUNCATE            # a late append truncates entries that already match
  COMMIT_PAST_MATCH          # follower commits entries the leader has not confirmed
  SNAPSHOT_DROPS_SUFFIX      # installing a snapshot discards acknowledged later entries
  SNAPSHOT_WITHOUT_SESSIONS  # snapshots omit client sessions
  NO_DEDUP                   # executes retried requests again
  IGNORE_CHECKSUM            # trusts torn log records
  RETRANSMIT_STORM)          # a real bug this simulator found, put back
foreach(bug ${PLANTED_BUGS})
  add_executable(sim_bug_${bug} sim/main.cpp)
  target_compile_definitions(sim_bug_${bug} PRIVATE REX_BUG_${bug})
  target_compile_options(sim_bug_${bug} PRIVATE -Wno-error)
  target_link_libraries(sim_bug_${bug} Threads::Threads)
endforeach()
add_test(NAME planted_bugs COMMAND ${CMAKE_SOURCE_DIR}/tests/planted_bugs.sh ${CMAKE_BINARY_DIR}
         ${CMAKE_BINARY_DIR}/planted_bugs.json)

# The regression test for the retransmission storm must fail when that bug is put back.
add_executable(raft_test_storm tests/raft_test.cpp)
target_compile_definitions(raft_test_storm PRIVATE REX_BUG_RETRANSMIT_STORM)
add_test(NAME raft_test_storm COMMAND raft_test_storm)
set_tests_properties(raft_test_storm PROPERTIES WILL_FAIL TRUE)
