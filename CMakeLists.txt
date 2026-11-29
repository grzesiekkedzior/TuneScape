cmake_minimum_required(VERSION 3.21)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/VERSION")
file(STRINGS "${CMAKE_CURRENT_SOURCE_DIR}/VERSION" tunescape_version LIMIT_COUNT 1)
project(TuneScape VERSION "${tunescape_version}" LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_AUTORCC ON)

find_package(Qt6 6.4 REQUIRED COMPONENTS Core Gui Widgets Network Multimedia Svg Concurrent)
qt_standard_project_setup()

set(core_dir "${CMAKE_CURRENT_SOURCE_DIR}/TuneScapeCore")
set(source_manifest "${core_dir}/sources.list")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${source_manifest}")
file(STRINGS "${source_manifest}" core_files)
list(TRANSFORM core_files PREPEND "${core_dir}/")
set(CMAKE_AUTOUIC_SEARCH_PATHS "${core_dir}")

function(tunescape_add_executable target)
    qt_add_executable(${target} ${ARGN} ${core_files})
    target_include_directories(${target} PRIVATE "${core_dir}")
    target_compile_definitions(${target} PRIVATE TUNESCAPE_VERSION="${PROJECT_VERSION}")
    target_link_libraries(${target} PRIVATE
        Qt6::Core Qt6::Gui Qt6::Widgets Qt6::Network Qt6::Multimedia Qt6::Svg Qt6::Concurrent)
endfunction()

tunescape_add_executable(TuneScapeCore WIN32 "${core_dir}/src/main.cpp")
if(WIN32)
    configure_file("${core_dir}/windows-version.rc.in" windows-version.rc @ONLY)
    target_sources(TuneScapeCore PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/windows-version.rc")
endif()

include(CTest)
if(BUILD_TESTING)
    find_package(Qt6 6.4 REQUIRED COMPONENTS Test)
    tunescape_add_executable(TuneScapeTests TuneScapeTests/tst_tunescapetests.cpp)
    target_link_libraries(TuneScapeTests PRIVATE Qt6::Test)
    add_test(NAME TuneScapeTests COMMAND TuneScapeTests)
    set_tests_properties(TuneScapeTests PROPERTIES
        ENVIRONMENT "QT_QPA_PLATFORM=offscreen"
        # Includes paged metadata/album-choice requests at 1/s and isolated media tests;
        # Includes cache expiry and 100 metadata changes with two real 30-second server backoffs.
        # HTTP/search timeouts are unchanged; this is the process budget for the complete suite.
        TIMEOUT 600)
    qt_add_executable(TuneScapeAudioDiagnostics TuneScapeTests/audio_diagnostics/main.cpp)
    target_link_libraries(TuneScapeAudioDiagnostics PRIVATE
        Qt6::Core Qt6::Gui Qt6::Network Qt6::Multimedia Qt6::Test)
    if(WIN32)
        target_link_libraries(TuneScapeAudioDiagnostics PRIVATE psapi dbghelp)
    endif()
    add_test(NAME TuneScapeAudioDiagnostics COMMAND TuneScapeAudioDiagnostics)
    set_tests_properties(TuneScapeAudioDiagnostics PROPERTIES
        ENVIRONMENT "QT_QPA_PLATFORM=offscreen"
        TIMEOUT 400)
endif()

set(tunescape_deploy_plugins)
if(WIN32 AND Qt6_VERSION VERSION_GREATER_EQUAL 6.10)
    set(tunescape_deploy_plugins INCLUDE_PLUGINS qwebp)
    # Keep development builds usable without the optional add-on, but do not
    # silently prepare a Windows install tree without its matching codec.
    get_filename_component(tunescape_qt_root "${Qt6_DIR}/../../.." ABSOLUTE)
    install(CODE "
        if(NOT EXISTS \"${tunescape_qt_root}/plugins/imageformats/$<IF:$<CONFIG:Debug>,qwebpd.dll,qwebp.dll>\")
            message(FATAL_ERROR \"Install Qt Image Formats for the selected Windows Qt kit before installing TuneScape.\")
        endif()
    ")
    if(MINGW)
        list(APPEND tunescape_deploy_plugins NO_COMPILER_RUNTIME)
        get_filename_component(tunescape_compiler_bin "${CMAKE_CXX_COMPILER}" DIRECTORY)
        foreach(tunescape_runtime libstdc++-6.dll libgcc_s_seh-1.dll libwinpthread-1.dll)
            install(FILES "${tunescape_compiler_bin}/${tunescape_runtime}" DESTINATION "${CMAKE_INSTALL_BINDIR}")
        endforeach()
    endif()
endif()
install(TARGETS TuneScapeCore RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}")
if(Qt6_VERSION VERSION_GREATER_EQUAL 6.5)
    qt_generate_deploy_app_script(
        TARGET TuneScapeCore
        OUTPUT_SCRIPT deploy_script
        ${tunescape_deploy_plugins}
        NO_UNSUPPORTED_PLATFORM_ERROR)
    install(SCRIPT "${deploy_script}")
endif()
