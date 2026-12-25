# Tests compile core.c + backend_fake.c directly, independent of the backend the
# main lib chose. The X11 lib and the headless fake tests live in the same tree.
function(add_fake_test name)
    add_executable(${name} ${name}.c
        ${CMAKE_SOURCE_DIR}/src/core.c
        ${CMAKE_SOURCE_DIR}/src/gesture.c
        ${CMAKE_SOURCE_DIR}/src/error.c
        ${CMAKE_SOURCE_DIR}/src/log.c
        ${CMAKE_SOURCE_DIR}/src/gamepad.c
        ${CMAKE_SOURCE_DIR}/src/gamepad_stub.c
        ${CMAKE_SOURCE_DIR}/src/backend_fake.c)
    target_include_directories(${name} PRIVATE
        ${CMAKE_SOURCE_DIR}/include ${CMAKE_SOURCE_DIR}/src)
    target_compile_features(${name} PRIVATE c_std_11)
    target_compile_definitions(${name} PRIVATE PLATFORM_STATIC)
    target_link_libraries(${name} PRIVATE platform_sanitize)
    add_test(NAME ${name} COMMAND ${name})
endfunction()

add_fake_test(test_input_logic)
add_fake_test(test_app_run)
add_fake_test(test_gestures)
add_fake_test(test_log)
add_fake_test(test_events)
# EVENT_SELECTION_LOST and clipboard_owns over the fake backend's clipboard
target_sources(test_events PRIVATE ${CMAKE_SOURCE_DIR}/src/clipboard.c ${CMAKE_SOURCE_DIR}/src/png.c ${CMAKE_SOURCE_DIR}/src/draw2d.c)
if(WIN32) # png.c reads and writes through os.c
    target_sources(test_events PRIVATE ${CMAKE_SOURCE_DIR}/src/os.c ${CMAKE_SOURCE_DIR}/src/io.c ${CMAKE_SOURCE_DIR}/src/io_win32.c
        ${CMAKE_SOURCE_DIR}/src/fs_win32.c ${CMAKE_SOURCE_DIR}/src/win32_util.c)
else()
    target_sources(test_events PRIVATE ${CMAKE_SOURCE_DIR}/src/os.c ${CMAKE_SOURCE_DIR}/src/io.c ${CMAKE_SOURCE_DIR}/src/io_posix.c
        ${CMAKE_SOURCE_DIR}/src/fs_posix.c)
endif()
if(NOT WIN32)
    target_link_libraries(test_events PRIVATE m)
endif()
add_fake_test(test_core_edge)
add_fake_test(test_input_source)
# the web backend's key rules (src/web_key_rules.h has nothing of Emscripten in it), run on the host
add_executable(test_web_keys test_web_keys.c)
target_include_directories(test_web_keys PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_compile_features(test_web_keys PRIVATE c_std_11)
add_test(NAME test_web_keys COMMAND test_web_keys)
if(NOT WIN32) # forks a child per function, and uses the POSIX sources
    add_fake_test(test_null_handles)
    target_sources(test_null_handles PRIVATE ${CMAKE_SOURCE_DIR}/src/clipboard.c ${CMAKE_SOURCE_DIR}/src/png.c ${CMAKE_SOURCE_DIR}/src/vulkan.c
        ${CMAKE_SOURCE_DIR}/src/draw2d.c ${CMAKE_SOURCE_DIR}/src/library.c ${CMAKE_SOURCE_DIR}/src/os.c ${CMAKE_SOURCE_DIR}/src/io.c
        ${CMAKE_SOURCE_DIR}/src/io_posix.c ${CMAKE_SOURCE_DIR}/src/fs_posix.c ${CMAKE_SOURCE_DIR}/src/process_posix.c)
    find_package(Threads REQUIRED)
    target_link_libraries(test_null_handles PRIVATE ${CMAKE_DL_LIBS} Threads::Threads)
    target_compile_definitions(test_null_handles PRIVATE ZP_HEADER="${CMAKE_SOURCE_DIR}/include/platform.h")
endif()
add_fake_test(test_time)
if(NOT WIN32) # threads, signals and /proc
    add_fake_test(test_wait_fake)
    find_package(Threads REQUIRED)
    target_link_libraries(test_wait_fake PRIVATE Threads::Threads)
    set_tests_properties(test_wait_fake PROPERTIES TIMEOUT 120)
endif()

# Portable modules with no window backend: compile just their sources (in ARGN).
function(add_unit_test name)
    set(srcs "")
    foreach(s ${ARGN})
        list(APPEND srcs ${CMAKE_SOURCE_DIR}/${s})
    endforeach()
    add_executable(${name} ${name}.c ${srcs})
    target_include_directories(${name} PRIVATE ${CMAKE_SOURCE_DIR}/include)
    target_compile_features(${name} PRIVATE c_std_11)
    target_compile_definitions(${name} PRIVATE PLATFORM_STATIC)
    target_link_libraries(${name} PRIVATE platform_sanitize)
    add_test(NAME ${name} COMMAND ${name})
endfunction()

if(WIN32)
    set(FS_SRC src/os.c src/error.c src/log.c src/io.c src/io_win32.c src/fs_win32.c src/win32_util.c)
    set(PROCESS_SRC src/process_win32.c src/win32_util.c src/error.c src/log.c)
else()
    set(FS_SRC src/os.c src/error.c src/log.c src/io.c src/io_posix.c src/fs_posix.c)
    set(PROCESS_SRC src/process_posix.c src/error.c src/log.c)
endif()
add_unit_test(test_fs ${FS_SRC})
add_unit_test(test_process ${PROCESS_SRC})
add_unit_test(test_process_capture ${PROCESS_SRC})
if(NOT WIN32)
    # includes src/process_posix.c itself, so only its dependencies are compiled in
    add_unit_test(test_process_hostile ${PROCESS_SRC})
    find_package(Threads REQUIRED)
    target_link_libraries(test_process_hostile PRIVATE Threads::Threads)
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        # a pid namespace of its own, to make the system give a process id out again (skips where it cannot)
        add_unit_test(test_process_pidreuse ${PROCESS_SRC})
        target_link_libraries(test_process_pidreuse PRIVATE Threads::Threads)
        set_tests_properties(test_process_pidreuse PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 120)
    endif()
    add_unit_test(test_process_slots src/error.c src/log.c)
    target_include_directories(test_process_slots PRIVATE ${CMAKE_SOURCE_DIR}/src)
    find_package(Threads REQUIRED)
    target_link_libraries(test_process_slots PRIVATE Threads::Threads)
endif()
add_unit_test(test_path ${FS_SRC})
add_unit_test(test_io ${FS_SRC})
target_include_directories(test_io PRIVATE ${CMAKE_SOURCE_DIR}/src)
if(NOT WIN32)
    find_package(Threads REQUIRED)
    target_link_libraries(test_io PRIVATE Threads::Threads)
endif()
add_unit_test(test_fsys ${FS_SRC})
if(UNIX AND NOT APPLE)
    add_unit_test(test_trash ${FS_SRC} src/trash_posix.c)
    target_include_directories(test_trash PRIVATE ${CMAKE_SOURCE_DIR}/src)
    add_test(NAME test_trash_disk COMMAND test_trash disk)
    set_tests_properties(test_trash_disk PROPERTIES SKIP_RETURN_CODE 77)
endif()
add_unit_test(test_xinput_map src/gamepad.c src/gamepad_stub.c)
add_unit_test(test_library src/library.c ${FS_SRC})
add_unit_test(test_preedit src/preedit.c)
add_unit_test(test_crash src/crash.c src/thread.c src/error.c src/log.c)
if(NOT WIN32)
    find_package(Threads REQUIRED)
    target_link_libraries(test_crash PRIVATE Threads::Threads)
endif()
target_link_libraries(test_library PRIVATE ${CMAKE_DL_LIBS})
add_unit_test(test_draw2d src/draw2d.c)
add_unit_test(test_image src/draw2d.c src/image.c src/png.c ${FS_SRC})
add_unit_test(test_image_ops src/draw2d.c src/image_ops.c)


# The regression inputs of the fuzz targets (tests/fuzz): the entry point libFuzzer calls, fed every file of a corpus
# folder by a plain main, so what a fuzzer once broke stays tested with any compiler (tools/fuzz.sh runs the real fuzzers).
# Under ASan the allocation limit is what catches the inputs that asked for gigabytes.
function(add_fuzz_regression name corpus)
    set(srcs "")
    foreach(f ${ARGN})
        list(APPEND srcs ${CMAKE_SOURCE_DIR}/${f})
    endforeach()
    add_executable(${name} fuzz/${name}.c fuzz/standalone_main.c ${srcs})
    target_include_directories(${name} PRIVATE ${CMAKE_SOURCE_DIR}/include ${CMAKE_SOURCE_DIR}/src)
    target_compile_features(${name} PRIVATE c_std_11)
    target_compile_definitions(${name} PRIVATE PLATFORM_STATIC)
    target_link_libraries(${name} PRIVATE platform_sanitize)
    add_test(NAME test_${name} COMMAND ${name} ${CMAKE_CURRENT_SOURCE_DIR}/fuzz/corpus/${corpus})
    set_tests_properties(test_${name} PROPERTIES ENVIRONMENT "ASAN_OPTIONS=max_allocation_size_mb=1024:detect_leaks=1" TIMEOUT 120)
endfunction()

if(UNIX AND NOT APPLE)
    add_fuzz_regression(fuzz_images images src/png.c src/image.c src/draw2d.c src/ui/stb_impl.c ${FS_SRC})
    target_link_libraries(fuzz_images PRIVATE m)
    add_fuzz_regression(fuzz_paths paths ${FS_SRC})
endif()

# The touch path over the fake backend: core.c and the fake backend compiled in, as the fake tests do
if(UNIX AND NOT APPLE)
    add_fuzz_regression(fuzz_touch touch src/core.c src/gesture.c src/error.c src/log.c src/gamepad.c src/gamepad_stub.c
        src/backend_fake.c)
    target_link_libraries(fuzz_touch PRIVATE Threads::Threads)
endif()

if(UNIX AND NOT APPLE)
    add_unit_test(test_gamepad src/gamepad.c ${FS_SRC})
endif()

if(WIN32 AND NOT PLATFORM_USE_FAKE)
    add_executable(test_win32 test_win32.c)
    target_link_libraries(test_win32 PRIVATE platform)
    add_test(NAME test_win32 COMMAND test_win32)
    # What reading the backend for the defects of the X11 rounds turned up; compiled on every Windows build, run by hand on a
    # Windows machine (nobody has run it yet: see the header of the file)
    add_executable(test_win32_review test_win32_review.c)
    target_link_libraries(test_win32_review PRIVATE platform shell32)
    add_test(NAME test_win32_review COMMAND test_win32_review)
    set_tests_properties(test_win32_review PROPERTIES SKIP_RETURN_CODE 77)
    add_executable(test_win32_input test_win32_input.c)
    target_link_libraries(test_win32_input PRIVATE platform)
    add_test(NAME test_win32_input COMMAND test_win32_input)
    set_tests_properties(test_win32_input PROPERTIES SKIP_RETURN_CODE 77)
endif()

if(PLATFORM_BACKEND_X11 OR (WIN32 AND NOT PLATFORM_USE_FAKE))
    add_executable(test_vulkan test_vulkan.c)
    target_link_libraries(test_vulkan PRIVATE platform)
    add_test(NAME test_vulkan COMMAND test_vulkan)
    set_tests_properties(test_vulkan PROPERTIES SKIP_RETURN_CODE 77)
endif()

if(PLATFORM_BACKEND_WAYLAND)
    add_executable(test_gl_wayland test_gl_wayland.c)
    target_link_libraries(test_gl_wayland PRIVATE platform)
    add_test(NAME test_gl_wayland COMMAND test_gl_wayland)
    set_tests_properties(test_gl_wayland PROPERTIES SKIP_RETURN_CODE 77)

    add_executable(test_wayland_window test_wayland_window.c)
    target_link_libraries(test_wayland_window PRIVATE platform)
    add_test(NAME test_wayland_window COMMAND test_wayland_window)
    set_tests_properties(test_wayland_window PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 120)

    # Input against a compositor of its own, which needs no display. The test uses
    # the library's protocol tables, so a shared library is left out.
    pkg_check_modules(WAYLAND_SERVER IMPORTED_TARGET wayland-server)
    if(WAYLAND_SERVER_FOUND AND NOT BUILD_SHARED_LIBS)
        add_executable(test_input_wayland test_input_wayland.c)
        add_dependencies(test_input_wayland wayland_server_headers)
        target_include_directories(test_input_wayland PRIVATE ${WAYLAND_GEN_DIR})
        if(WAYLAND_POINTER_LOCK)
            target_compile_definitions(test_input_wayland PRIVATE ZEN_WL_POINTER_LOCK)
        endif()
        if(WAYLAND_PRIMARY)
            target_compile_definitions(test_input_wayland PRIVATE ZEN_WL_PRIMARY)
        endif()
        target_link_libraries(test_input_wayland PRIVATE platform PkgConfig::WAYLAND_SERVER)
        add_test(NAME test_input_wayland COMMAND test_input_wayland)
        set_tests_properties(test_input_wayland PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 120)
        # the same compositor without the primary selection protocol: the calls say there is none
        add_test(NAME test_primary_wayland_unsupported COMMAND test_input_wayland noprimary)
        set_tests_properties(test_primary_wayland_unsupported PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 120)
        # the CLIPBOARD against a second client that plays another program (tests/wl_peer.h), with hostile owners and readers
        add_executable(test_clipboard_wayland test_clipboard_wayland.c)
        add_dependencies(test_clipboard_wayland wayland_server_headers)
        target_include_directories(test_clipboard_wayland PRIVATE ${WAYLAND_GEN_DIR})
        if(WAYLAND_POINTER_LOCK)
            target_compile_definitions(test_clipboard_wayland PRIVATE ZEN_WL_POINTER_LOCK)
        endif()
        if(WAYLAND_PRIMARY)
            target_compile_definitions(test_clipboard_wayland PRIVATE ZEN_WL_PRIMARY)
        endif()
        target_link_libraries(test_clipboard_wayland PRIVATE platform PkgConfig::WAYLAND_SERVER)
        add_test(NAME test_clipboard_wayland COMMAND test_clipboard_wayland)
        set_tests_properties(test_clipboard_wayland PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 300)
        add_test(NAME test_clipboard_wayland_nodata COMMAND test_clipboard_wayland nodata)
        set_tests_properties(test_clipboard_wayland_nodata PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 120)
        add_executable(test_wayland_shutdown test_wayland_shutdown.c)
        add_dependencies(test_wayland_shutdown wayland_server_headers)
        target_include_directories(test_wayland_shutdown PRIVATE ${WAYLAND_GEN_DIR})
        if(WAYLAND_XDG_DECORATION)
            target_compile_definitions(test_wayland_shutdown PRIVATE ZEN_WL_XDG_DECORATION)
        endif()
        target_link_libraries(test_wayland_shutdown PRIVATE platform PkgConfig::WAYLAND_SERVER)
        add_executable(test_core_edge_wayland test_core_edge_wayland.c)
        add_dependencies(test_core_edge_wayland wayland_server_headers)
        target_include_directories(test_core_edge_wayland PRIVATE ${WAYLAND_GEN_DIR})
        if(WAYLAND_POINTER_LOCK)
            target_compile_definitions(test_core_edge_wayland PRIVATE ZEN_WL_POINTER_LOCK)
        endif()
        target_link_libraries(test_core_edge_wayland PRIVATE platform PkgConfig::WAYLAND_SERVER)
        add_test(NAME test_core_edge_wayland COMMAND test_core_edge_wayland)
        set_tests_properties(test_core_edge_wayland PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 300)
        # A hostile compositor: the same one, driven by a fuzzer's script (a regression test over tests/fuzz/corpus/wayland, or the
        # libFuzzer binary when tools/fuzz.sh configures with -DZP_FUZZ_LIBFUZZER=ON)
        if(ZP_FUZZ_LIBFUZZER)
            add_executable(fuzz_wayland fuzz/fuzz_wayland.c)
            target_link_options(fuzz_wayland PRIVATE -fsanitize=fuzzer)
        else()
            add_executable(fuzz_wayland fuzz/fuzz_wayland.c fuzz/standalone_main.c)
        endif()
        add_dependencies(fuzz_wayland wayland_server_headers)
        target_include_directories(fuzz_wayland PRIVATE ${WAYLAND_GEN_DIR} ${CMAKE_SOURCE_DIR}/include)
        if(WAYLAND_POINTER_LOCK)
            target_compile_definitions(fuzz_wayland PRIVATE ZEN_WL_POINTER_LOCK)
        endif()
        target_link_libraries(fuzz_wayland PRIVATE platform PkgConfig::WAYLAND_SERVER)
        add_test(NAME test_fuzz_wayland COMMAND fuzz_wayland ${CMAKE_CURRENT_SOURCE_DIR}/fuzz/corpus/wayland)
        set_tests_properties(test_fuzz_wayland PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 120)

        # platform_wait_events and platform_wake against the same compositor
        add_executable(test_wait_wayland test_wait_wayland.c)
        add_dependencies(test_wait_wayland wayland_server_headers)
        target_include_directories(test_wait_wayland PRIVATE ${WAYLAND_GEN_DIR})
        if(WAYLAND_POINTER_LOCK)
            target_compile_definitions(test_wait_wayland PRIVATE ZEN_WL_POINTER_LOCK)
        endif()
        target_link_libraries(test_wait_wayland PRIVATE platform PkgConfig::WAYLAND_SERVER)
        add_test(NAME test_wait_wayland COMMAND test_wait_wayland)
        set_tests_properties(test_wait_wayland PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 300)
        add_test(NAME test_wayland_shutdown COMMAND test_wayland_shutdown)
        set_tests_properties(test_wayland_shutdown PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 120)
    endif()
endif()

# The dialog plumbing of the fake backend on macOS is dialog.c's, with stand-in programs on PATH. The native backend has the
# system's own dialogs instead (dialog_cocoa.m), tested by test_dialog_cocoa.
if(APPLE AND PLATFORM_USE_FAKE)
    add_executable(test_dialog test_dialog.c)
    target_link_libraries(test_dialog PRIVATE platform)
    add_test(NAME test_dialog COMMAND test_dialog)
endif()

if(PLATFORM_BACKEND_X11)
    add_executable(test_gl_x11 test_gl_x11.c)
    target_link_libraries(test_gl_x11 PRIVATE platform)
    add_test(NAME test_gl_x11 COMMAND test_gl_x11)
    set_tests_properties(test_gl_x11 PROPERTIES SKIP_RETURN_CODE 77)

    add_executable(test_clipboard_x11 test_clipboard_x11.c)
    target_link_libraries(test_clipboard_x11 PRIVATE platform)
    add_test(NAME test_clipboard_x11 COMMAND test_clipboard_x11)
    set_tests_properties(test_clipboard_x11 PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 60)

    add_executable(test_drop_x11 test_drop_x11.c)
    target_link_libraries(test_drop_x11 PRIVATE platform)
    add_test(NAME test_drop_x11 COMMAND test_drop_x11)
    set_tests_properties(test_drop_x11 PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 60)

    add_executable(test_multiwindow_x11 test_multiwindow_x11.c)
    target_link_libraries(test_multiwindow_x11 PRIVATE platform)
    add_test(NAME test_multiwindow_x11 COMMAND test_multiwindow_x11)
    set_tests_properties(test_multiwindow_x11 PROPERTIES SKIP_RETURN_CODE 77)

    add_executable(test_dialog test_dialog.c)
    target_link_libraries(test_dialog PRIVATE platform)
    add_test(NAME test_dialog COMMAND test_dialog)

    add_executable(test_x11_window test_x11_window.c)
    target_link_libraries(test_x11_window PRIVATE platform)
    add_test(NAME test_x11_window COMMAND test_x11_window)
    set_tests_properties(test_x11_window PROPERTIES SKIP_RETURN_CODE 77)

    add_executable(test_gl_worker_x11 test_gl_worker_x11.c)
    target_link_libraries(test_gl_worker_x11 PRIVATE platform)
    add_test(NAME test_gl_worker_x11 COMMAND test_gl_worker_x11)
    set_tests_properties(test_gl_worker_x11 PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 120)

    add_executable(test_x11_lifecycle test_x11_lifecycle.c)
    target_link_libraries(test_x11_lifecycle PRIVATE platform)
    add_test(NAME test_x11_lifecycle COMMAND test_x11_lifecycle)
    set_tests_properties(test_x11_lifecycle PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 120)

    # The same fuzz corpus for what other X clients send a window (needs the server of the other X tests)
    add_executable(fuzz_x11_events fuzz/fuzz_x11_events.c fuzz/standalone_main.c)
    target_include_directories(fuzz_x11_events PRIVATE ${CMAKE_SOURCE_DIR}/include)
    target_link_libraries(fuzz_x11_events PRIVATE platform)
    add_test(NAME test_fuzz_x11_events COMMAND fuzz_x11_events ${CMAKE_CURRENT_SOURCE_DIR}/fuzz/corpus/x11_events)
    set_tests_properties(test_fuzz_x11_events PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 120)
    add_executable(fuzz_clipboard_x11 fuzz/fuzz_clipboard_x11.c fuzz/standalone_main.c)
    target_include_directories(fuzz_clipboard_x11 PRIVATE ${CMAKE_SOURCE_DIR}/include)
    find_package(Threads REQUIRED)
    target_link_libraries(fuzz_clipboard_x11 PRIVATE platform Threads::Threads)
    add_test(NAME test_fuzz_clipboard_x11 COMMAND fuzz_clipboard_x11 ${CMAKE_CURRENT_SOURCE_DIR}/fuzz/corpus/clipboard_x11)
    set_tests_properties(test_fuzz_clipboard_x11 PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 120)

    add_executable(test_core_edge_x11 test_core_edge_x11.c)
    target_link_libraries(test_core_edge_x11 PRIVATE platform)
    add_test(NAME test_core_edge_x11 COMMAND test_core_edge_x11)
    set_tests_properties(test_core_edge_x11 PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 300)

    add_executable(test_input_x11 test_input_x11.c)
    target_link_libraries(test_input_x11 PRIVATE platform)
    # Real key events through XTest, when the development files are there.
    find_library(XTEST_LIB Xtst)
    find_path(XTEST_INCLUDE X11/extensions/XTest.h)
    if(XTEST_LIB AND XTEST_INCLUDE)
        target_compile_definitions(test_input_x11 PRIVATE HAVE_XTEST=1)
        target_link_libraries(test_input_x11 PRIVATE ${XTEST_LIB})
    endif()
    add_test(NAME test_input_x11 COMMAND test_input_x11)
    if(XTEST_LIB AND XTEST_INCLUDE)
        target_compile_definitions(test_core_edge_x11 PRIVATE HAVE_XTEST=1)
        target_link_libraries(test_core_edge_x11 PRIVATE ${XTEST_LIB})
    endif()
    set_tests_properties(test_input_x11 PROPERTIES SKIP_RETURN_CODE 77)

    # Buttons and drags with the pointer moved by XTest (the server's own pointer).
    add_executable(test_mouse_x11 test_mouse_x11.c)
    target_link_libraries(test_mouse_x11 PRIVATE platform)
    if(XTEST_LIB AND XTEST_INCLUDE)
        target_compile_definitions(test_mouse_x11 PRIVATE HAVE_XTEST=1)
        target_link_libraries(test_mouse_x11 PRIVATE ${XTEST_LIB})
    endif()
    add_test(NAME test_mouse_x11 COMMAND test_mouse_x11)
    set_tests_properties(test_mouse_x11 PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 120)

    # platform_wait_events and platform_wake against the X server; the injection from another process needs XTest.
    add_executable(test_wait_x11 test_wait_x11.c)
    find_package(Threads REQUIRED)
    target_link_libraries(test_wait_x11 PRIVATE platform Threads::Threads)
    if(XTEST_LIB AND XTEST_INCLUDE)
        target_compile_definitions(test_wait_x11 PRIVATE HAVE_XTEST=1)
        target_link_libraries(test_wait_x11 PRIVATE ${XTEST_LIB})
    endif()
    add_test(NAME test_wait_x11 COMMAND test_wait_x11)
    set_tests_properties(test_wait_x11 PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 300)
endif()


# The library's names against Apple's: platform.h and the internal headers included after Cocoa, Carbon, OpenGL, QuartzCore and
# Mach in an Objective-C file, with a thread, a mutex and a condition variable of the library. It needs no window, so it is
# built and run for the fake backend on macOS too (OBJC is enabled in the top CMakeLists.txt).
if(APPLE AND CMAKE_SYSTEM_NAME STREQUAL "Darwin")
    add_executable(test_cocoa_names test_cocoa_names.m)
    set_source_files_properties(test_cocoa_names.m PROPERTIES COMPILE_OPTIONS "-fno-objc-arc")
    target_include_directories(test_cocoa_names PRIVATE ${CMAKE_SOURCE_DIR}/src)
    target_link_libraries(test_cocoa_names PRIVATE platform "-framework Cocoa" "-framework CoreGraphics" "-framework OpenGL" "-framework QuartzCore")
    add_test(NAME test_cocoa_names COMMAND test_cocoa_names)
    set_tests_properties(test_cocoa_names PROPERTIES TIMEOUT 60)
endif()

# The macOS window, events and monitors, on the window server of a graphical session.
if(PLATFORM_BACKEND_COCOA AND NOT PLATFORM_USE_FAKE)
    add_executable(test_cocoa_window test_cocoa_window.c)
    target_link_libraries(test_cocoa_window PRIVATE platform "-framework CoreGraphics" "-framework CoreFoundation")
    add_test(NAME test_cocoa_window COMMAND test_cocoa_window)
    # 77: no graphical session (the CI job sets ZP_REQUIRE_DISPLAY, which turns that into a failure)
    set_tests_properties(test_cocoa_window PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 120)
    if(PLATFORM_SANITIZE)
        # AppKit keeps objects alive for the life of the process, which a leak check at exit takes for leaks; the test
        # looks for the leaks of this library itself (the windows AppKit still holds, the heap that grows)
        set_property(TEST test_cocoa_window APPEND PROPERTY ENVIRONMENT "ASAN_OPTIONS=detect_leaks=0")
    endif()

    # OpenGL, the pixel surface, the keyboard and the mouse, and the toolkit's frames: each on a window of its own.
    # What the tests write for a person to look at (the frames of test_ui_cocoa) goes to test-images/ of the build folder.
    file(MAKE_DIRECTORY ${CMAKE_BINARY_DIR}/test-images)
    set(COCOA_TESTS test_gl_cocoa test_pixels_cocoa test_input_cocoa test_text_cocoa test_clipboard_cocoa test_drop_cocoa test_dialog_cocoa test_window_cocoa test_vulkan_cocoa test_gl_worker_cocoa test_ui_cocoa test_wait_cocoa)
    foreach(t ${COCOA_TESTS})
        add_executable(${t} ${t}.c)
        if(t STREQUAL "test_ui_cocoa")
            target_link_libraries(${t} PRIVATE zen_2d zen_ui platform m "-framework CoreGraphics" "-framework CoreFoundation")
        elseif(t STREQUAL "test_gl_worker_cocoa")
            target_link_libraries(${t} PRIVATE platform) # plain C, no Apple headers in it
        else()
            target_link_libraries(${t} PRIVATE platform "-framework CoreGraphics" "-framework CoreFoundation")
        endif()
        add_test(NAME ${t} COMMAND ${t})
        set_tests_properties(${t} PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 120
                             ENVIRONMENT "ZP_TEST_OUT=${CMAKE_BINARY_DIR}/test-images")
        if(PLATFORM_SANITIZE)
            set_property(TEST ${t} APPEND PROPERTY ENVIRONMENT "ASAN_OPTIONS=detect_leaks=0")
        endif()
    endforeach()
endif()

# Fake test with extra source files (widgets + UI + software renderer).
function(add_fake_ext_test name)
    set(srcs "")
    foreach(s ${ARGN})
        list(APPEND srcs ${CMAKE_SOURCE_DIR}/${s})
    endforeach()
    add_executable(${name} ${name}.c
        ${CMAKE_SOURCE_DIR}/src/core.c
        ${CMAKE_SOURCE_DIR}/src/gesture.c
        ${CMAKE_SOURCE_DIR}/src/backend_fake.c
        ${srcs})
    target_include_directories(${name} PRIVATE
        ${CMAKE_SOURCE_DIR}/include ${CMAKE_SOURCE_DIR}/src)
    target_compile_features(${name} PRIVATE c_std_11)
    target_compile_definitions(${name} PRIVATE PLATFORM_STATIC)
    target_link_libraries(${name} PRIVATE platform_sanitize)
    add_test(NAME ${name} COMMAND ${name})
endfunction()

# zen_ui compiled into a test directly: the toolkit, the software renderer and the fonts, over the fake backend.
set(ZEN_UI_TEST_SRC
    ${FS_SRC}
    src/gamepad.c
    src/gamepad_stub.c
    src/draw2d.c
    src/ui/ui_core.c
    src/ui/ui_widgets.c
    src/ui/ui_layout.c
    src/ui/ui_state.c
    src/ui/ui_theme.c
    src/ui/ui_render_software.c
    src/ui/ui_font.c
    src/ui/stb_impl.c
    src/ui/ui_utf8.c
    src/ui/ui_dialog.c)

# Full widget test in both PIXEL and GL mode
add_fake_ext_test(test_widgets ${ZEN_UI_TEST_SRC})

# zen_ui below the widgets: renderer against a reference, fonts, the draw list's text arena, the state store
add_fake_ext_test(test_ui ${ZEN_UI_TEST_SRC})
target_compile_definitions(test_ui PRIVATE ZEN_TEST_FONT="${CMAKE_SOURCE_DIR}/src/ui/fonts/DejaVuSans.ttf")

# Clipboard API over the fake backend's in-memory store, PNG encoder and decoder.
add_fake_ext_test(test_clipboard
    ${FS_SRC}
    src/gamepad.c
    src/gamepad_stub.c
    src/clipboard.c
    src/png.c
    src/draw2d.c)

# Threads: the fake core only supplies time_sleep and time_seconds to the test.
add_fake_ext_test(test_thread
    ${FS_SRC}
    src/gamepad.c
    src/gamepad_stub.c
    src/crash.c
    src/thread.c)
if(NOT WIN32)
    find_package(Threads REQUIRED)
    target_link_libraries(test_thread PRIVATE Threads::Threads)
endif()

# The test also needs libm for stb_truetype math functions (sqrt, floor, etc.)
if(NOT WIN32)
    target_link_libraries(test_widgets PRIVATE m)
    target_link_libraries(test_ui PRIVATE m)
endif()

# A test that hangs must not hold a runner for the default 25 minutes.
get_property(ZEN_ALL_TESTS DIRECTORY PROPERTY TESTS)
foreach(t ${ZEN_ALL_TESTS})
    get_test_property(${t} TIMEOUT existing)
    if(NOT existing)
        set_tests_properties(${t} PROPERTIES TIMEOUT 120)
    endif()
    # UBSan only prints and carries on by default, and the test then passes with undefined behaviour in it. With the
    # sanitizers on, a report ends the test with a failure. test_crash is left out: its children dereference a null
    # pointer on purpose, to die of SIGSEGV.
    if(PLATFORM_SANITIZE AND NOT t STREQUAL "test_crash")
        set_property(TEST ${t} APPEND PROPERTY ENVIRONMENT "UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1")
    endif()
endforeach()
