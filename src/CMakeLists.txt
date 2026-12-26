add_library(bv_core STATIC
  Export/CsvExporter.cpp
  Export/ExportUtil.cpp
  Export/JsonExporter.cpp
  Filesystem/AtomicOutput.cpp
  Filesystem/FileIndex.cpp
  Filesystem/FileIndexSerializer.cpp
  Filesystem/MftEnumerator.cpp
  Filesystem/PathUtil.cpp
  Filesystem/ReparsePoint.cpp
  Sync/SyncAction.cpp
  Sync/SyncConfirm.cpp
  Sync/SyncExecutor.cpp
  Sync/SyncFs.cpp
  Sync/SyncPath.cpp
  Sync/SyncPlan.cpp
  Filesystem/Win32Enumerator.cpp
  Comparison/ClassifyUtil.cpp
  Comparison/ConcurrentComparer.cpp
  Comparison/FileComparator.cpp
  Comparison/HashPhase.cpp
  Comparison/SingleVerify.cpp
  Hashing/HashCache.cpp
  Hashing/HashUtil.cpp
  Hashing/PartialRead.cpp
  Hashing/Sha256.cpp
  Profiling/DirTiming.cpp
  Profiling/HashProfile.cpp
  Session/ResumePlan.cpp
  Session/SessionJson.cpp
  Session/SessionLogic.cpp
  Session/SessionStore.cpp
  ScanController.cpp
  ScanOrchestrator.cpp
  Threading/ThreadPool.cpp
  UI/RowSelection.cpp
  UI/SyncBlockNote.cpp
)
target_include_directories(bv_core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(bv_core PUBLIC kernel32 bcrypt)

add_executable(bv_cli main_cli.cpp)
target_link_libraries(bv_cli PRIVATE bv_core shell32)

if(BUILD_GUI)
  enable_language(RC)
  set_source_files_properties(app.rc PROPERTIES OBJECT_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/app.ico")
  find_package(SDL3 REQUIRED)
  find_package(SDL3_ttf REQUIRED)
  add_executable(bv_gui WIN32
    app.rc
    main_gui.cpp
    UI/AppUI.cpp
    UI/Utf.cpp
  )
  target_link_libraries(bv_gui PRIVATE bv_core SDL3::SDL3 SDL3_ttf::SDL3_ttf ole32 uuid shell32 powrprof advapi32)
  if(MINGW)
    target_link_libraries(bv_gui PRIVATE winmm)
  endif()
endif()
