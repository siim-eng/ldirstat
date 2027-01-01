cmake_minimum_required(VERSION 3.20)
project(ldirstat VERSION 0.6.2 LANGUAGES CXX)

include(GNUInstallDirs)
include(CTest)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

set(CMAKE_AUTOMOC ON)
set(CMAKE_AUTORCC ON)

set(LDIRSTAT_INSTALL_COMPONENT App)
if(NOT DEFINED LDIRSTAT_RELEASE_DATE)
    string(TIMESTAMP LDIRSTAT_RELEASE_DATE "%Y-%m-%d" UTC)
endif()

file(MAKE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/packaging")
set(LDIRSTAT_METAINFO_FILE
    "${CMAKE_CURRENT_BINARY_DIR}/packaging/io.github.siim_eng.ldirstat.desktop.metainfo.xml")
configure_file(packaging/linux/ldirstat.metainfo.xml.in
               "${LDIRSTAT_METAINFO_FILE}"
               @ONLY)

find_package(Qt6 REQUIRED COMPONENTS Widgets DBus)
find_package(ZLIB REQUIRED)

# Sanitizer builds, e.g. cmake -B build-tsan -DLDIRSTAT_SANITIZE=thread (also: address,undefined).
set(LDIRSTAT_SANITIZE "" CACHE STRING "Comma-separated -fsanitize= list for all targets")
if(LDIRSTAT_SANITIZE)
    add_compile_options(-fsanitize=${LDIRSTAT_SANITIZE} -fno-omit-frame-pointer)
    add_link_options(-fsanitize=${LDIRSTAT_SANITIZE})
endif()

# Core library (no Qt).
add_library(ldirstat_core STATIC
    src/core/direntrystore.cpp
    src/core/scanner.cpp
    src/core/scanproblems.cpp
    src/core/scanio.cpp
    src/core/treeops.cpp
    src/core/flamegraph.cpp
    src/core/modifiedtimehistogram.cpp
    src/core/packedtreemap.cpp
    src/core/headertreemap.cpp
    src/core/filesystem.cpp
    src/core/dedup/duplicatefinder.cpp
    src/core/dedup/filehash.cpp
    src/core/filelist/fileindex.cpp
    src/core/filelist/filefilter.cpp
    src/core/filelist/filematch.cpp
    src/core/filelist/filequery.cpp
    src/core/filelist/filequeryrunner.cpp
    src/core/filelist/filesort.cpp
    src/core/filelist/filestrip.cpp
    src/core/savedscan/gzip.cpp
    src/core/savedscan/jsonreader.cpp
    src/core/savedscan/jsonwriter.cpp
    src/core/savedscan/savedscan.cpp
    src/core/savedscan/treebuilder.cpp
)
target_include_directories(ldirstat_core PUBLIC src/core)
target_include_directories(ldirstat_core SYSTEM PRIVATE third_party)
target_link_libraries(ldirstat_core PRIVATE pthread ZLIB::ZLIB)

# UI library (Qt).
add_library(ldirstat_ui STATIC
    src/ui/mainwindow.cpp
    src/ui/fileremoval.cpp
    src/ui/mainwindowbuilder.cpp
    src/ui/mountspacebar.cpp
    src/ui/dedup/duplicatesearch.cpp
    src/ui/dedup/duplicatesmodel.cpp
    src/ui/dedup/duplicateswindow.cpp
    src/ui/dedup/sizelimitedit.cpp
    src/ui/dirlistview.cpp
    src/ui/dirlistcolumn.cpp
    src/ui/filecategorystatsdialog.cpp
    src/ui/filelist/filelistdelegate.cpp
    src/ui/filelist/filelistfilters.cpp
    src/ui/filelist/filelisthub.cpp
    src/ui/filelist/filelistmodel.cpp
    src/ui/filelist/filelistselection.cpp
    src/ui/filelist/filelistsnapshot.cpp
    src/ui/filelist/filelistwindow.cpp
    src/ui/filelist/filetypepicker.cpp
    src/ui/filelist/modifiedrangedialog.cpp
    src/ui/filemanager.cpp
    src/ui/graphwidget.cpp
    src/ui/flamegraphwidget.cpp
    src/ui/headertreemapwidget.cpp
    src/ui/jobprogressdialog.cpp
    src/ui/modifiedtimehistogramdialog.cpp
    src/ui/packedtreemapwidget.cpp
    src/ui/rangeslider.cpp
    src/ui/recentdirectories.cpp
    src/ui/scanerrors.cpp
    src/ui/scanfile.cpp
    src/ui/scanprogresswidget.cpp
    src/ui/startuppath.cpp
    src/ui/welcomewidget.cpp
    src/ui/windowsettings.cpp
    src/ui/zfspools.cpp
)
target_include_directories(ldirstat_ui PUBLIC src/ui)
target_compile_definitions(ldirstat_ui PUBLIC LDIRSTAT_APP_VERSION=\"${PROJECT_VERSION}\")
target_link_libraries(ldirstat_ui PUBLIC ldirstat_core Qt6::Widgets PRIVATE Qt6::DBus)

# Main application.
add_executable(LDirStat src/app/main.cpp src/app/resources.qrc)
target_link_libraries(LDirStat PRIVATE ldirstat_ui)

install(TARGETS LDirStat
        RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
        COMPONENT ${LDIRSTAT_INSTALL_COMPONENT})

install(FILES packaging/linux/ldirstat.desktop
        DESTINATION ${CMAKE_INSTALL_DATADIR}/applications
        COMPONENT ${LDIRSTAT_INSTALL_COMPONENT})

install(FILES "${LDIRSTAT_METAINFO_FILE}"
        DESTINATION ${CMAKE_INSTALL_DATADIR}/metainfo
        COMPONENT ${LDIRSTAT_INSTALL_COMPONENT})

install(FILES src/icons/app.svg
        DESTINATION ${CMAKE_INSTALL_DATADIR}/icons/hicolor/scalable/apps
        RENAME ldirstat.svg
        COMPONENT ${LDIRSTAT_INSTALL_COMPONENT})

install(FILES packaging/linux/ldirstat.png
        DESTINATION ${CMAKE_INSTALL_DATADIR}/icons/hicolor/256x256/apps
        COMPONENT ${LDIRSTAT_INSTALL_COMPONENT})

install(FILES LICENSE
        DESTINATION ${CMAKE_INSTALL_DATADIR}/licenses/ldirstat
        COMPONENT ${LDIRSTAT_INSTALL_COMPONENT})

install(FILES third_party/xxhash/LICENSE
        DESTINATION ${CMAKE_INSTALL_DATADIR}/licenses/ldirstat
        RENAME LICENSE.xxhash
        COMPONENT ${LDIRSTAT_INSTALL_COMPONENT})

install(FILES README.md
        DESTINATION ${CMAKE_INSTALL_DOCDIR}
        COMPONENT ${LDIRSTAT_INSTALL_COMPONENT})

# Benchmarks (no Qt).
add_executable(scandirs bench/scandirs.cpp)
target_link_libraries(scandirs PRIVATE ldirstat_core)

add_executable(scanmounts bench/scanmounts.cpp)
target_link_libraries(scanmounts PRIVATE ldirstat_core)

add_executable(gentree bench/gentree.cpp)
target_link_libraries(gentree PRIVATE ldirstat_core)

add_executable(graphbench bench/graphbench.cpp)
target_link_libraries(graphbench PRIVATE ldirstat_core)

add_executable(filelistbench bench/filelistbench.cpp)
target_link_libraries(filelistbench PRIVATE ldirstat_core)

add_executable(savedscanbench bench/savedscanbench.cpp)
target_link_libraries(savedscanbench PRIVATE ldirstat_core)

# Static analysis: cmake -B build -DENABLE_CPPCHECK=ON
option(ENABLE_CPPCHECK "Run cppcheck during build" OFF)
if(ENABLE_CPPCHECK)
    find_program(CPPCHECK_EXE NAMES cppcheck)
    if(CPPCHECK_EXE)
        set(CMAKE_CXX_CPPCHECK
            ${CPPCHECK_EXE}
            --std=c++20
            --enable=warning,style,performance,portability
            --suppressions-list=${CMAKE_SOURCE_DIR}/.cppcheck-suppressions
            --library=qt
            -Dslots=
            -Dsignals=public
            -Demit=
            -DQ_OBJECT=
            --inline-suppr
            --quiet
            --error-exitcode=0
        )
        message(STATUS "cppcheck enabled: ${CPPCHECK_EXE}")
    else()
        message(WARNING "ENABLE_CPPCHECK is ON but cppcheck not found")
    endif()
endif()

if(BUILD_TESTING)
    add_executable(filecategorizer_tests tests/filecategorizer_tests.cpp)
    target_include_directories(filecategorizer_tests PRIVATE third_party)
    target_link_libraries(filecategorizer_tests PRIVATE ldirstat_core)
    add_test(NAME filecategorizer_tests COMMAND filecategorizer_tests)

    add_executable(flamegraph_tests tests/flamegraph_tests.cpp)
    target_include_directories(flamegraph_tests PRIVATE third_party)
    target_link_libraries(flamegraph_tests PRIVATE ldirstat_core)
    add_test(NAME flamegraph_tests COMMAND flamegraph_tests)

    add_executable(packedtreemap_tests tests/packedtreemap_tests.cpp)
    target_include_directories(packedtreemap_tests PRIVATE third_party)
    target_link_libraries(packedtreemap_tests PRIVATE ldirstat_core)
    add_test(NAME packedtreemap_tests COMMAND packedtreemap_tests)

    add_executable(headertreemap_tests tests/headertreemap_tests.cpp)
    target_include_directories(headertreemap_tests PRIVATE third_party)
    target_link_libraries(headertreemap_tests PRIVATE ldirstat_core)
    add_test(NAME headertreemap_tests COMMAND headertreemap_tests)

    add_executable(filesystem_tests tests/filesystem_tests.cpp)
    target_include_directories(filesystem_tests PRIVATE third_party)
    target_link_libraries(filesystem_tests PRIVATE ldirstat_core)
    add_test(NAME filesystem_tests COMMAND filesystem_tests)
    set_tests_properties(filesystem_tests PROPERTIES TIMEOUT 30)

    add_executable(scanner_tests tests/scanner_tests.cpp)
    target_include_directories(scanner_tests PRIVATE third_party)
    target_link_libraries(scanner_tests PRIVATE ldirstat_core)
    add_test(NAME scanner_tests COMMAND scanner_tests)

    # This executable provides deterministic scanio operations in place of the Linux calls.
    add_executable(scanerrors_tests tests/scanerrors_tests.cpp)
    target_include_directories(scanerrors_tests PRIVATE third_party)
    target_link_libraries(scanerrors_tests PRIVATE ldirstat_core)
    add_test(NAME scanerrors_tests COMMAND scanerrors_tests)
    set_tests_properties(scanerrors_tests PROPERTIES TIMEOUT 30)

    add_executable(direntrystore_tests tests/direntrystore_tests.cpp)
    target_include_directories(direntrystore_tests PRIVATE third_party)
    target_link_libraries(direntrystore_tests PRIVATE ldirstat_core)
    add_test(NAME direntrystore_tests COMMAND direntrystore_tests)
    # ~390 MiB of address space: entry page allocation must fail with an invalid cursor, not throw.
    if(NOT LDIRSTAT_SANITIZE)
        add_test(NAME direntrystore_tests_allocation_failure
                 COMMAND sh -c "ulimit -v 400000 && exec \"$<TARGET_FILE:direntrystore_tests>\" -tc=page?allocation?failure*"
        )
        set_tests_properties(direntrystore_tests_allocation_failure PROPERTIES ENVIRONMENT LDIRSTAT_EXPECT_ALLOCATION_FAILURE=1)
    endif()

    add_executable(dirworkqueue_tests tests/dirworkqueue_tests.cpp)
    target_include_directories(dirworkqueue_tests PRIVATE third_party)
    target_link_libraries(dirworkqueue_tests PRIVATE ldirstat_core)
    add_test(NAME dirworkqueue_tests COMMAND dirworkqueue_tests)

    add_executable(modifiedtimehistogram_tests tests/modifiedtimehistogram_tests.cpp)
    target_include_directories(modifiedtimehistogram_tests PRIVATE third_party)
    target_link_libraries(modifiedtimehistogram_tests PRIVATE ldirstat_core)
    add_test(NAME modifiedtimehistogram_tests COMMAND modifiedtimehistogram_tests)

    add_executable(filelist_tests tests/filelist_tests.cpp)
    target_include_directories(filelist_tests PRIVATE third_party)
    target_link_libraries(filelist_tests PRIVATE ldirstat_core)
    add_test(NAME filelist_tests COMMAND filelist_tests)

    add_executable(dedup_tests tests/dedup_tests.cpp)
    target_include_directories(dedup_tests PRIVATE third_party)
    target_link_libraries(dedup_tests PRIVATE ldirstat_core)
    add_test(NAME dedup_tests COMMAND dedup_tests)
    set_tests_properties(dedup_tests PROPERTIES TIMEOUT 60)

    add_executable(savedscan_tests
        tests/savedscan_tests.cpp tests/savedscanload_tests.cpp tests/savedscantesthelpers.h)
    target_include_directories(savedscan_tests PRIVATE third_party)
    target_link_libraries(savedscan_tests PRIVATE ldirstat_core ZLIB::ZLIB)
    add_test(NAME savedscan_tests COMMAND savedscan_tests)
    set_tests_properties(savedscan_tests PROPERTIES TIMEOUT 60)

    add_executable(mountspacebar_tests tests/mountspacebar_tests.cpp)
    target_include_directories(mountspacebar_tests PRIVATE third_party)
    target_link_libraries(mountspacebar_tests PRIVATE ldirstat_ui)
    add_test(NAME mountspacebar_tests COMMAND mountspacebar_tests)
    set_tests_properties(mountspacebar_tests PROPERTIES TIMEOUT 30)

    add_executable(recentdirectories_tests tests/recentdirectories_tests.cpp)
    target_include_directories(recentdirectories_tests PRIVATE third_party)
    target_link_libraries(recentdirectories_tests PRIVATE ldirstat_ui)
    add_test(NAME recentdirectories_tests COMMAND recentdirectories_tests)

    add_executable(windowsettings_tests tests/windowsettings_tests.cpp)
    target_include_directories(windowsettings_tests PRIVATE third_party)
    target_link_libraries(windowsettings_tests PRIVATE ldirstat_ui)
    add_test(NAME windowsettings_tests COMMAND windowsettings_tests)

    add_executable(filelistfilters_tests tests/filelistfilters_tests.cpp)
    target_include_directories(filelistfilters_tests PRIVATE third_party)
    target_link_libraries(filelistfilters_tests PRIVATE ldirstat_ui)
    add_test(NAME filelistfilters_tests COMMAND filelistfilters_tests)

    find_package(Qt6 REQUIRED COMPONENTS Test)
    add_executable(dirlist_tests tests/dirlist_tests.cpp tests/fileurlrecorder.h)
    target_include_directories(dirlist_tests PRIVATE third_party)
    target_link_libraries(dirlist_tests PRIVATE ldirstat_ui Qt6::DBus Qt6::Test)
    add_test(NAME dirlist_tests COMMAND dirlist_tests)
    set_tests_properties(dirlist_tests PROPERTIES TIMEOUT 30)

    add_test(NAME filemanager_dbus_fallback
             COMMAND dbus-run-session "--config-file=${CMAKE_CURRENT_SOURCE_DIR}/tests/dbus-no-services.conf"
                     -- $<TARGET_FILE:dirlist_tests> "-tc=Show in File Manager*")
    set_tests_properties(filemanager_dbus_fallback PROPERTIES ENVIRONMENT LDIRSTAT_TEST_REAL_BUS=1 TIMEOUT 30)

    add_executable(duplicatesui_tests tests/duplicatesui_tests.cpp)
    target_include_directories(duplicatesui_tests PRIVATE third_party)
    target_link_libraries(duplicatesui_tests PRIVATE ldirstat_ui Qt6::Test)
    add_test(NAME duplicatesui_tests COMMAND duplicatesui_tests)
    set_tests_properties(duplicatesui_tests PROPERTIES TIMEOUT 60)

    add_executable(scanerrorui_tests tests/scanerrorui_tests.cpp)
    target_include_directories(scanerrorui_tests PRIVATE third_party)
    target_link_libraries(scanerrorui_tests PRIVATE ldirstat_ui)
    add_test(NAME scanerrorui_tests COMMAND scanerrorui_tests)

    add_executable(savedscanui_tests tests/savedscanui_tests.cpp tests/fileurlrecorder.h)
    target_include_directories(savedscanui_tests PRIVATE third_party)
    target_link_libraries(savedscanui_tests PRIVATE ldirstat_ui Qt6::Test)
    add_test(NAME savedscanui_tests COMMAND savedscanui_tests)
    set_tests_properties(savedscanui_tests PROPERTIES TIMEOUT 30)

    add_executable(filecategorystats_tests tests/filecategorystats_tests.cpp)
    target_include_directories(filecategorystats_tests PRIVATE third_party)
    target_link_libraries(filecategorystats_tests PRIVATE ldirstat_ui)
    add_test(NAME filecategorystats_tests COMMAND filecategorystats_tests)

    add_executable(modifiedtimehistogramdialog_tests tests/modifiedtimehistogramdialog_tests.cpp)
    target_include_directories(modifiedtimehistogramdialog_tests PRIVATE third_party)
    target_link_libraries(modifiedtimehistogramdialog_tests PRIVATE ldirstat_ui)
    add_test(NAME modifiedtimehistogramdialog_tests COMMAND modifiedtimehistogramdialog_tests)
endif()
