add_library(bv_testtree STATIC
  TestTree.cpp
)
target_include_directories(bv_testtree PUBLIC ${CMAKE_CURRENT_SOURCE_DIR} ../src)
target_link_libraries(bv_testtree PUBLIC bv_core)

add_executable(bv_tests
  TestHelpers.cpp test_main.cpp test_session.cpp test_resume.cpp test_reparse.cpp
  test_sync.cpp test_ui_logic.cpp test_pathutil.cpp test_index.cpp test_scan.cpp
  test_threadpool.cpp test_hash.cpp test_orchestrator.cpp test_mft.cpp
)
target_link_libraries(bv_tests PRIVATE bv_testtree)

if(BUILD_TESTGEN)
  add_executable(bv_testgen ../tools/testgen.cpp)
  target_link_libraries(bv_testgen PRIVATE bv_testtree shell32)
  add_executable(bv_mftbench ../tools/mftbench.cpp)
  target_link_libraries(bv_mftbench PRIVATE bv_testtree shell32)
  add_executable(bv_mftprobe ../tools/mftprobe.cpp)
  target_link_libraries(bv_mftprobe PRIVATE shell32)
  add_executable(bv_mftdiag ../tools/mftdiag.cpp)
  target_link_libraries(bv_mftdiag PRIVATE bv_testtree shell32)
endif()

add_test(NAME unit COMMAND bv_tests)
add_test(NAME cli COMMAND ${CMAKE_COMMAND} "-DCLI=$<TARGET_FILE:bv_cli>"
         -P "${CMAKE_CURRENT_SOURCE_DIR}/cli_regression.cmake")
