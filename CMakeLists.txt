cmake_minimum_required(VERSION 3.20)

# Use embedded debug info (/Z7) in Debug and none in Release to avoid mspdbsrv.exe RPC issues.
if(POLICY CMP0141)
    cmake_policy(SET CMP0141 NEW)
    set(CMAKE_MSVC_DEBUG_INFORMATION_FORMAT "$<IF:$<CONFIG:Debug>,Embedded,>")
endif()

project(SnapPin VERSION 1.0.0 LANGUAGES CXX RC)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Static CRT in Release so SnapPin.exe depends ONLY on Windows system DLLs
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

if(MSVC)
    add_compile_options(
        /std:c++20
        /utf-8
        /W4
        /EHsc
        /permissive-
        /Zc:__cplusplus
        $<$<CONFIG:Release>:/O2>
        $<$<CONFIG:Release>:/GL>
    )
    add_compile_definitions(
        UNICODE
        _UNICODE
        NOMINMAX
        WIN32_LEAN_AND_MEAN
        _WIN32_WINNT=0x0A00
        $<$<CONFIG:Release>:NDEBUG>
    )
    add_link_options(
        $<$<CONFIG:Release>:/LTCG>
        $<$<CONFIG:Release>:/OPT:REF>
        $<$<CONFIG:Release>:/OPT:ICF>
    )
endif()

set(SNAPPIN_SYSTEM_LIBS
    d2d1
    dwrite
    dxgi
    d3d11
    dwmapi
    windowscodecs
    uiautomationcore
    mfplat
    mfreadwrite
    mfuuid
    mf
    evr
    windowsapp
    shcore
    shell32
    ole32
    oleaut32
    uuid
    comctl32
    comdlg32
    uxtheme
    gdi32
    user32
    advapi32
)

function(snappin_add_module TARGET_NAME MODULE_DIR)
    file(GLOB MODULE_SOURCES CONFIGURE_DEPENDS
        "${CMAKE_CURRENT_SOURCE_DIR}/${MODULE_DIR}/*.cpp"
    )
    add_library(${TARGET_NAME} STATIC ${MODULE_SOURCES})
    target_include_directories(${TARGET_NAME} PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include")
    target_link_libraries(${TARGET_NAME} PUBLIC ${SNAPPIN_SYSTEM_LIBS})
endfunction()

snappin_add_module(snappin_common src/common)

snappin_add_module(snappin_capture src/capture)
target_link_libraries(snappin_capture PUBLIC snappin_common)

snappin_add_module(snappin_annotation src/annotation)
target_link_libraries(snappin_annotation PUBLIC snappin_common)

snappin_add_module(snappin_pin src/pin)
target_link_libraries(snappin_pin PUBLIC snappin_common snappin_annotation)

snappin_add_module(snappin_recorder src/recorder)
target_link_libraries(snappin_recorder PUBLIC snappin_common snappin_capture)

snappin_add_module(snappin_scroll src/scroll)
target_link_libraries(snappin_scroll PUBLIC snappin_common snappin_capture)

snappin_add_module(snappin_ocr src/ocr)
target_link_libraries(snappin_ocr PUBLIC snappin_common)

file(GLOB APP_SOURCES CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/src/app/*.cpp"
)

set_source_files_properties(
    "${CMAKE_CURRENT_SOURCE_DIR}/resources/app.rc"
    PROPERTIES OBJECT_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/resources/app.ico;${CMAKE_CURRENT_SOURCE_DIR}/resources/app.manifest"
)

add_executable(SnapPin WIN32
    ${APP_SOURCES}
    "${CMAKE_CURRENT_SOURCE_DIR}/resources/app.rc"
)
target_include_directories(SnapPin PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/include")
target_link_libraries(SnapPin PRIVATE
    snappin_common
    snappin_capture
    snappin_annotation
    snappin_pin
    snappin_recorder
    snappin_scroll
    snappin_ocr
    ${SNAPPIN_SYSTEM_LIBS}
)
if(MSVC)
    # app.rc embeds resources/app.manifest directly as RT_MANIFEST (id 1)
    target_link_options(SnapPin PRIVATE "/MANIFEST:NO")
endif()

# Unit test targets: automatically enabled as each test file is created
function(snappin_add_test_if_exists TEST_NAME TEST_FILE)
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/${TEST_FILE}")
        add_executable(${TEST_NAME} "${CMAKE_CURRENT_SOURCE_DIR}/${TEST_FILE}")
        target_include_directories(${TEST_NAME} PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/include")
        target_link_libraries(${TEST_NAME} PRIVATE ${ARGN} ${SNAPPIN_SYSTEM_LIBS})
        if(MSVC)
            target_link_options(${TEST_NAME} PRIVATE "/SUBSYSTEM:CONSOLE")
        endif()
    endif()
endfunction()

snappin_add_test_if_exists(test_common tests/test_common.cpp snappin_common)
snappin_add_test_if_exists(test_annotation tests/test_annotation.cpp snappin_annotation snappin_common)
snappin_add_test_if_exists(test_recorder tests/test_recorder.cpp snappin_recorder snappin_capture snappin_common)
snappin_add_test_if_exists(test_scroll tests/test_scroll.cpp snappin_scroll snappin_capture snappin_common)
snappin_add_test_if_exists(test_ocr tests/test_ocr.cpp snappin_ocr snappin_common)
