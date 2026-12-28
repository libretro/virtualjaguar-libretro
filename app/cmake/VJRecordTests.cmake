# Video recording (#1261).  Every test here carries the label `record`.
#
#   record_mkv_unit    MkvStream bytes: EBML header, track codecs, Cluster timestamps, zeroed X byte, a dead sink
#   record_mkv_ffmpeg  a stream written by MkvStream demuxes in a real ffmpeg to the exact pixels and PCM (skips, 77, without ffmpeg)
#   record_ui_smoke    the recording UI's pure side: indicator text, start / stop state machine, encoder list, preset rules, folder
#   record_recorder_unit  Recorder queues, pause, drops, failure, shutdown against a storing test backend; null backend hashes
#
# The Mac App Store edition has no recording (no src/record/ in the executable; it refuses --record*), so the tests that run
# the virtualjaguar executable with recording flags are not registered there.  The unit tests above and below link the record
# sources into their own executables and stay.

add_executable(vj_record_mkv_test tests/record_mkv_test.cpp src/record/mkv_stream.cpp)
target_include_directories(vj_record_mkv_test PRIVATE src)
vj_emu_thread_warnings(vj_record_mkv_test)
add_test(NAME record_mkv_unit COMMAND vj_record_mkv_test)
set_tests_properties(record_mkv_unit PROPERTIES TIMEOUT 60 LABELS record FAIL_REGULAR_EXPRESSION "FAIL " SKIP_RETURN_CODE 77)

# A cmake -P script cannot choose its exit status, so its "no ffmpeg" path prints SKIP: which SKIP_REGULAR_EXPRESSION maps to skipped.
add_test(NAME record_mkv_ffmpeg
    COMMAND ${CMAKE_COMMAND} -DEMITTER=$<TARGET_FILE:vj_record_mkv_test> -DWORK_DIR=${CMAKE_CURRENT_BINARY_DIR}/record_mkv_ffmpeg
            -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/record_mkv_ffmpeg.cmake)
set_tests_properties(record_mkv_ffmpeg PROPERTIES TIMEOUT 120 LABELS record FAIL_REGULAR_EXPRESSION "FAIL "
    SKIP_RETURN_CODE 77 SKIP_REGULAR_EXPRESSION "SKIP: ")

add_executable(vj_record_recorder_test tests/record_recorder_test.cpp src/record/recorder.cpp src/record/backend_null.cpp)
target_include_directories(vj_record_recorder_test PRIVATE src)
target_link_libraries(vj_record_recorder_test PRIVATE vj_record_overlay Threads::Threads)
vj_emu_thread_warnings(vj_record_recorder_test)
add_test(NAME record_recorder_unit COMMAND vj_record_recorder_test)
set_tests_properties(record_recorder_unit PROPERTIES TIMEOUT 60 LABELS record FAIL_REGULAR_EXPRESSION "FAIL " SKIP_RETURN_CODE 77)

# record_presets_unit  built-in presets, the user preset file, output naming, and the ffmpeg argument list against golden fixtures
set(_rec_fx "${CMAKE_CURRENT_LIST_DIR}/../tests/fixtures")
get_filename_component(_rec_fx "${_rec_fx}" ABSOLUTE)
add_executable(vj_record_presets_test tests/record_presets_test.cpp src/record/record_presets.cpp src/record/ffmpeg_args.cpp
    src/config.cpp src/paths.cpp)
target_include_directories(vj_record_presets_test PRIVATE src)
target_link_libraries(vj_record_presets_test PRIVATE ${VJ_SDL3_TARGET})
target_compile_definitions(vj_record_presets_test PRIVATE VJ_TEST_FIXTURES="${_rec_fx}")
vj_emu_thread_warnings(vj_record_presets_test)
add_test(NAME record_presets_unit COMMAND vj_record_presets_test)
set_tests_properties(record_presets_unit PROPERTIES TIMEOUT 60 LABELS record FAIL_REGULAR_EXPRESSION "FAIL " SKIP_RETURN_CODE 77)

# record_probe_unit  ffmpeg search order, version and encoder parsing, encoder choice, install hints, and the process wrapper
add_executable(vj_record_probe_test tests/record_probe_test.cpp src/record/proc.cpp src/record/ffmpeg_probe.cpp src/record/ffmpeg_args.cpp
    src/record/install_hint.cpp src/record/vaapi_device.cpp)
target_include_directories(vj_record_probe_test PRIVATE src)
target_link_libraries(vj_record_probe_test PRIVATE ${VJ_SDL3_TARGET} Threads::Threads)
target_compile_definitions(vj_record_probe_test PRIVATE VJ_TEST_FIXTURES="${_rec_fx}")
vj_emu_thread_warnings(vj_record_probe_test)
add_test(NAME record_probe_unit COMMAND vj_record_probe_test)
set_tests_properties(record_probe_unit PROPERTIES TIMEOUT 120 LABELS record FAIL_REGULAR_EXPRESSION "FAIL " SKIP_RETURN_CODE 77)

# The tests that build record_flow.cpp need the ffmpeg half of it, which the Mac App Store edition leaves out (VJ_RECORD_FFMPEG 0): they run in the
# other editions.
if(NOT VJ_MAC_APP_STORE)
# record_neutral_unit  the neutral preset layer, the OS capability checks and the backend choice (#1271): pure, every platform
add_executable(vj_record_neutral_test tests/record_neutral_test.cpp src/record/record_flow.cpp src/record/record_presets.cpp
    src/record/ffmpeg_probe.cpp src/record/ffmpeg_args.cpp src/record/proc.cpp src/config.cpp src/paths.cpp)
target_include_directories(vj_record_neutral_test PRIVATE src)
target_link_libraries(vj_record_neutral_test PRIVATE vj_record_neutral ${VJ_SDL3_TARGET} Threads::Threads)
target_compile_definitions(vj_record_neutral_test PRIVATE VJ_TEST_FIXTURES="${_rec_fx}")
vj_emu_thread_warnings(vj_record_neutral_test)
add_test(NAME record_neutral_unit COMMAND vj_record_neutral_test)
set_tests_properties(record_neutral_unit PROPERTIES TIMEOUT 60 LABELS record FAIL_REGULAR_EXPRESSION "FAIL " SKIP_RETURN_CODE 77)
endif()

if(WIN32)
# The Windows backend (#1271), verified with Media Foundation itself (no ffmpeg needed):
#   record_mf   H.264 / HEVC + AAC files: streams, codecs, sizes, the picture's colours and row order, picture counts, durations, the
#               resampled audio; then a stalled encoder, an abort during a write, a hung start, a file in the way.  Skips (77) on a
#               Windows without Media Foundation.
add_executable(vj_record_mf_test tests/record_mf_test.cpp src/record/record_presets.cpp src/config.cpp src/paths.cpp)
target_include_directories(vj_record_mf_test PRIVATE src tests)
target_link_libraries(vj_record_mf_test PRIVATE vj_record_mf ${VJ_SDL3_TARGET} Threads::Threads)
vj_emu_thread_warnings(vj_record_mf_test)
add_test(NAME record_mf COMMAND vj_record_mf_test)
set_tests_properties(record_mf PROPERTIES TIMEOUT 300 LABELS record FAIL_REGULAR_EXPRESSION "FAIL " SKIP_RETURN_CODE 77)
# The Windows encoder through the real app, headless (no ffmpeg anywhere on the path): a file, the same emulation, a refused preset; the
# file read back with Media Foundation.
add_test(NAME record_os_e2e
    COMMAND ${CMAKE_COMMAND} -DAPP=$<TARGET_FILE:virtualjaguar> -DROM=${VJ_ROMS}/yarc.j64 -DFRAMES=300 -DOS_NAME=Windows -DAVF_TEST=$<TARGET_FILE:vj_record_mf_test>
            -DWORK_DIR=${CMAKE_CURRENT_BINARY_DIR}/record_os_e2e -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/record_os_e2e.cmake)
set_tests_properties(record_os_e2e PROPERTIES TIMEOUT 300 LABELS record FAIL_REGULAR_EXPRESSION "FAIL " SKIP_REGULAR_EXPRESSION "SKIP ")
endif()

if(APPLE)
# The macOS backend (#1271), through the real Recorder, verified with AVFoundation itself (no ffmpeg needed; ffprobe cross-checks where it is installed).
#   record_avf       H.264 / HEVC / ProRes files: tracks, codecs, sizes, colour tags, pixel aspect, pictures, durations; the shader source; the
#                    hardware preference; refusal of what it cannot write; a stalled encoder and an abort inside a write
#   record_avf_long  a ten-minute synthetic run: every frame is there and the two streams end together
add_executable(vj_record_avf_test tests/record_avf_test.mm src/record/recorder.cpp src/record/record_presets.cpp src/config.cpp src/paths.cpp)
set_source_files_properties(tests/record_avf_test.mm PROPERTIES COMPILE_OPTIONS "-fobjc-arc;-Wno-deprecated-declarations")
target_include_directories(vj_record_avf_test PRIVATE src tests)
target_link_libraries(vj_record_avf_test PRIVATE vj_record_avf vj_record_overlay ${VJ_SDL3_TARGET} Threads::Threads)
vj_emu_thread_warnings(vj_record_avf_test)
# The OS encoder through the real app, headless (no ffmpeg anywhere on the path): a file, the same emulation, a refused preset, ffprobe if present.
find_program(VJ_FFPROBE ffprobe HINTS /opt/homebrew/bin /usr/local/bin)
add_test(NAME record_os_e2e
    COMMAND ${CMAKE_COMMAND} -DAPP=$<TARGET_FILE:virtualjaguar> -DROM=${VJ_ROMS}/yarc.j64 -DFRAMES=300 "-DFFPROBE=${VJ_FFPROBE}" -DAVF_TEST=$<TARGET_FILE:vj_record_avf_test>
            -DWORK_DIR=${CMAKE_CURRENT_BINARY_DIR}/record_os_e2e -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/record_os_e2e.cmake)
set_tests_properties(record_os_e2e PROPERTIES TIMEOUT 120 LABELS record FAIL_REGULAR_EXPRESSION "FAIL ")
add_test(NAME record_avf COMMAND vj_record_avf_test basic)
add_test(NAME record_avf_long COMMAND vj_record_avf_test long)
set_tests_properties(record_avf PROPERTIES TIMEOUT 300 LABELS record FAIL_REGULAR_EXPRESSION "FAIL ")
set_tests_properties(record_avf_long PROPERTIES TIMEOUT 900 LABELS record FAIL_REGULAR_EXPRESSION "FAIL ")
endif()

if(NOT VJ_MAC_APP_STORE)
# ---------------------------------------------------------------------------------------------------------------------
# Recording end to end, headless, null backend (Task 3).  Needs the ROMs the smoke tests use (VJSmokeTests.cmake).
#
#   record_null_inline                the null backend sees every frame (video=300) with the emulation inline
#   record_null_threaded              ... and with --emu-thread on
#   record_null_same_hash             both print the same record: line (frame, audio and both hashes)
#   record_does_not_change_emulation  smoke_yarc's command and hash, recording on: the emulator computes the same frame
#   record_shader_headless_rejected   --record-source shader needs a window: exit 2
# (CMake regular expressions have no {8} repeat)
set(_rec_line "record: video=300 audio=[0-9]+ vhash=[0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f] ahash=[0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f]")
add_test(NAME record_null_inline
    COMMAND virtualjaguar --headless --frames 300 --record-backend null --record x.null "${VJ_ROMS}/yarc.j64")
add_test(NAME record_null_threaded
    COMMAND virtualjaguar --headless --frames 300 --emu-thread on --record-backend null --record x.null "${VJ_ROMS}/yarc.j64")
set_tests_properties(record_null_inline record_null_threaded PROPERTIES
    TIMEOUT 300 LABELS record PASS_REGULAR_EXPRESSION "${_rec_line}" FAIL_REGULAR_EXPRESSION "FAIL |owner violation")
# The threaded twin must really have run on the emulation thread (the OK line says so only then; it follows the record: line).
set_tests_properties(record_null_threaded PROPERTIES
    PASS_REGULAR_EXPRESSION "${_rec_line}.*headless: OK \\([0-9]+ load\\(s\\), emulation thread\\)")
# Each content gets its own recording and its own record: line.
add_test(NAME record_null_two_contents
    COMMAND virtualjaguar --headless --frames 60 --allow-blank --record-backend null --record x.null "${VJ_ROMS}/yarc.j64" "${VJ_ROMS}/jagniccc.j64")
set_tests_properties(record_null_two_contents PROPERTIES TIMEOUT 300 LABELS record
    PASS_REGULAR_EXPRESSION "record: video=60 [^\n]*\n(.*\n)*record: video=60 " FAIL_REGULAR_EXPRESSION "FAIL |owner violation")

add_test(NAME record_null_same_hash
    COMMAND ${CMAKE_COMMAND} -DAPP=$<TARGET_FILE:virtualjaguar> -DROM=${VJ_ROMS}/yarc.j64 -DFRAMES=300
            -DWORK_DIR=${CMAKE_CURRENT_BINARY_DIR}/record_null_same_hash
            -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/record_null_same_hash.cmake)
set_tests_properties(record_null_same_hash PROPERTIES TIMEOUT 600 LABELS record FAIL_REGULAR_EXPRESSION "FAIL ")

if(VJ_SMOKE_YARC_HASH)
    add_test(NAME record_does_not_change_emulation
        COMMAND virtualjaguar --headless --frames ${VJ_SMOKE_FRAMES} ${_yarc_hash_args}
                --record-backend null --record x.null "${VJ_ROMS}/yarc.j64")
    set_tests_properties(record_does_not_change_emulation PROPERTIES
        TIMEOUT 300 LABELS record PASS_REGULAR_EXPRESSION "record: video=[0-9]+ " FAIL_REGULAR_EXPRESSION "FAIL ")
    # The same with an overlay drawn on every recorded picture (#1272): the emulator still computes the same frame.
    file(MAKE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/record_overlay_data")
    file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/record_overlay_data/recording-overlays.ini"
"overlay.HUD.items=1
overlay.HUD.item.0.text=F\${frame}
overlay.HUD.item.0.background=#FF00FFFF
")
    add_test(NAME record_overlay_does_not_change_emulation
        COMMAND virtualjaguar --headless --frames ${VJ_SMOKE_FRAMES} ${_yarc_hash_args}
                --record-backend null --record x.null --data-dir "${CMAKE_CURRENT_BINARY_DIR}/record_overlay_data" --record-overlay HUD "${VJ_ROMS}/yarc.j64")
    set_tests_properties(record_overlay_does_not_change_emulation PROPERTIES
        TIMEOUT 300 LABELS record PASS_REGULAR_EXPRESSION "record: video=[0-9]+ " FAIL_REGULAR_EXPRESSION "FAIL ")
endif()

# Overlays (#1272), the real app: a set with items changes the hash (the same on every run, with the emulation thread on too), an empty
# set and --record-overlay none change nothing, a name that is not there is refused.
add_test(NAME record_overlay_null
    COMMAND ${CMAKE_COMMAND} -DAPP=$<TARGET_FILE:virtualjaguar> -DROM=${VJ_ROMS}/yarc.j64 -DWORK_DIR=${CMAKE_CURRENT_BINARY_DIR}/record_overlay_null
            -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/record_overlay_null.cmake)
set_tests_properties(record_overlay_null PROPERTIES TIMEOUT 600 LABELS record FAIL_REGULAR_EXPRESSION "FAIL ")

add_test(NAME record_shader_headless_rejected
    COMMAND virtualjaguar --record-source shader --headless --record-backend null --record x.null "${VJ_ROMS}/yarc.j64")
set_tests_properties(record_shader_headless_rejected PROPERTIES
    TIMEOUT 60 LABELS record WILL_FAIL TRUE)
# WILL_FAIL passes on any failure (it also passed before the flag existed); these pin the one-line messages.
add_test(NAME record_flag_messages
    COMMAND ${CMAKE_COMMAND} -DAPP=$<TARGET_FILE:virtualjaguar> -DROM=${VJ_ROMS}/yarc.j64
            -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/record_flag_messages.cmake)
set_tests_properties(record_flag_messages PROPERTIES TIMEOUT 60 LABELS record FAIL_REGULAR_EXPRESSION "FAIL ")
endif()

# ---------------------------------------------------------------------------------------------------------------------
# The ffmpeg backend (Task 6).
#
#   record_backend_fail   the backend against fake encoders: exit 1 with stderr, early exit 0, a stalled one released by
#                         abort(), one that will not finish; stderr text bounded (POSIX only; skips elsewhere)
#   record_ffmpeg_e2e     a lossless recording decodes to exactly the frames and audio the null backend hashed (needs ffmpeg)
#   record_zero_frames    --frames 0 --record leaves no file
add_executable(vj_record_backend_fail_test tests/record_backend_fail_test.cpp src/record/backend_ffmpeg.cpp src/record/recorder.cpp
    src/record/ffmpeg_args.cpp src/record/ffmpeg_probe.cpp src/record/mkv_stream.cpp src/record/proc.cpp)
target_include_directories(vj_record_backend_fail_test PRIVATE src)
target_link_libraries(vj_record_backend_fail_test PRIVATE vj_record_overlay ${VJ_SDL3_TARGET} Threads::Threads)
vj_emu_thread_warnings(vj_record_backend_fail_test)
add_test(NAME record_backend_fail COMMAND vj_record_backend_fail_test)
set_tests_properties(record_backend_fail PROPERTIES TIMEOUT 120 LABELS record FAIL_REGULAR_EXPRESSION "FAIL " SKIP_RETURN_CODE 77)

if(NOT VJ_MAC_APP_STORE)
find_package(Python3 COMPONENTS Interpreter)
if(Python3_FOUND)
    add_test(NAME record_ffmpeg_e2e
        COMMAND ${Python3_EXECUTABLE} -I ${CMAKE_CURRENT_SOURCE_DIR}/tests/record_ffmpeg_e2e.py $<TARGET_FILE:virtualjaguar> ${VJ_ROMS}/yarc.j64)
    set_tests_properties(record_ffmpeg_e2e PROPERTIES TIMEOUT 900 LABELS record FAIL_REGULAR_EXPRESSION "FAIL " SKIP_RETURN_CODE 77)
    # A quit signal during a headless recording: exit status 1 when the recording failed, 0 when it finished (POSIX; fake ffmpeg).
    add_test(NAME record_quit_status
        COMMAND ${Python3_EXECUTABLE} -I ${CMAKE_CURRENT_SOURCE_DIR}/tests/record_quit_status.py $<TARGET_FILE:virtualjaguar> ${VJ_ROMS}/yarc.j64)
    set_tests_properties(record_quit_status PROPERTIES TIMEOUT 400 LABELS record FAIL_REGULAR_EXPRESSION "FAIL " SKIP_RETURN_CODE 77)
endif()

add_test(NAME record_zero_frames
    COMMAND ${CMAKE_COMMAND} -DAPP=$<TARGET_FILE:virtualjaguar> -DROM=${VJ_ROMS}/yarc.j64
            -DWORK_DIR=${CMAKE_CURRENT_BINARY_DIR}/record_zero_frames
            -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/record_zero_frames.cmake)
set_tests_properties(record_zero_frames PROPERTIES TIMEOUT 120 LABELS record FAIL_REGULAR_EXPRESSION "FAIL "
    SKIP_RETURN_CODE 77 SKIP_REGULAR_EXPRESSION "SKIP: ")

add_test(NAME record_ffmpeg_two_contents
    COMMAND ${CMAKE_COMMAND} -DAPP=$<TARGET_FILE:virtualjaguar> -DROM1=${VJ_ROMS}/yarc.j64 -DROM2=${VJ_ROMS}/jagniccc.j64
            -DWORK_DIR=${CMAKE_CURRENT_BINARY_DIR}/record_ffmpeg_two_contents
            -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/record_two_contents.cmake)
set_tests_properties(record_ffmpeg_two_contents PROPERTIES TIMEOUT 120 LABELS record FAIL_REGULAR_EXPRESSION "FAIL "
    SKIP_RETURN_CODE 77 SKIP_REGULAR_EXPRESSION "SKIP: ")
endif()

# ---------------------------------------------------------------------------------------------------------------------
# The shader source's capture (Task 7).
#
#   record_shader_capture  a known picture through the blit + PBO ring into a Recorder: frames, pts, row order, gaps,
#                          the overflow case, GL state left as found (a hidden GL 3.3 context; skips, 77, without one)
add_executable(vj_record_shader_capture_test tests/record_shader_capture_test.cpp src/record/shader_capture.cpp
    src/record/recorder.cpp)
target_include_directories(vj_record_shader_capture_test PRIVATE src)
target_link_libraries(vj_record_shader_capture_test PRIVATE vj_record_overlay ${VJ_SDL3_TARGET} Threads::Threads)
if(WIN32)
    target_sources(vj_record_shader_capture_test PRIVATE src/platform/software_gl_windows.cpp)
endif()
vj_emu_thread_warnings(vj_record_shader_capture_test)
add_test(NAME record_shader_capture COMMAND vj_record_shader_capture_test)
set_tests_properties(record_shader_capture PROPERTIES TIMEOUT 60 LABELS record FAIL_REGULAR_EXPRESSION "FAIL " SKIP_RETURN_CODE 77)

# record_shader_plan  the shader recording's per-present decision (first capture on a static picture, gaps, stale numbers, no texture), no GL
add_executable(vj_record_shader_plan_test tests/record_shader_plan_test.cpp)
target_include_directories(vj_record_shader_plan_test PRIVATE src)
vj_emu_thread_warnings(vj_record_shader_plan_test)
add_test(NAME record_shader_plan COMMAND vj_record_shader_plan_test)
set_tests_properties(record_shader_plan PROPERTIES TIMEOUT 60 LABELS record FAIL_REGULAR_EXPRESSION "FAIL " SKIP_RETURN_CODE 77)

if(NOT VJ_MAC_APP_STORE)
# record_ui_smoke  the parts of the recording UI that need no window (record/record_flow.cpp); the menu items are in platform_unit
add_executable(vj_record_ui_smoke tests/record_ui_smoke.cpp src/record/record_flow.cpp src/record/record_presets.cpp
    src/record/ffmpeg_probe.cpp src/record/ffmpeg_args.cpp src/record/proc.cpp src/record/record_hotkeys.cpp src/platform/commands.cpp src/platform/file_url.cpp src/config.cpp src/paths.cpp)
target_include_directories(vj_record_ui_smoke PRIVATE src)
target_link_libraries(vj_record_ui_smoke PRIVATE vj_record_neutral ${VJ_SDL3_TARGET} Threads::Threads)
vj_emu_thread_warnings(vj_record_ui_smoke)
add_test(NAME record_ui_smoke COMMAND vj_record_ui_smoke)
set_tests_properties(record_ui_smoke PROPERTIES TIMEOUT 60 LABELS record FAIL_REGULAR_EXPRESSION "FAIL ")
endif()

if(NOT VJ_MAC_APP_STORE)
# The windowed start / pause / stop code, driven headless by hand (--record-ui-test): the ffmpeg job thread, the helper-thread
# stop, the cache, the folder and file names.  Everything of the window except ImGui and GL; those need a display (the report lists them).
#   record_ui_selftest_null    the null backend: no ffmpeg needed
#   record_ui_selftest_ffmpeg  a real ffmpeg: two .mp4 files (skips, 77, without ffmpeg)
foreach(_b null ffmpeg)
    add_test(NAME record_ui_selftest_${_b}
        COMMAND ${CMAKE_COMMAND} -DAPP=$<TARGET_FILE:virtualjaguar> -DROM=${VJ_ROMS}/yarc.j64 -DBACKEND=${_b}
                -DWORK_DIR=${CMAKE_CURRENT_BINARY_DIR}/record_ui_selftest_${_b}
                -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/record_ui_selftest.cmake)
    set_tests_properties(record_ui_selftest_${_b} PROPERTIES TIMEOUT 300 LABELS record FAIL_REGULAR_EXPRESSION "FAIL "
        SKIP_RETURN_CODE 77 SKIP_REGULAR_EXPRESSION "SKIP: ")
endforeach()

# A headless --record honours the ffmpeg chosen in Settings (record.ffmpeg in config.ini), through a fake ffmpeg script (POSIX only).
add_test(NAME record_headless_ffmpeg_setting
    COMMAND ${CMAKE_COMMAND} -DAPP=$<TARGET_FILE:virtualjaguar> -DROM=${VJ_ROMS}/yarc.j64
            -DWORK_DIR=${CMAKE_CURRENT_BINARY_DIR}/record_headless_ffmpeg_setting
            -DFIXTURES=${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/record
            -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/record_headless_ffmpeg_setting.cmake)
set_tests_properties(record_headless_ffmpeg_setting PROPERTIES TIMEOUT 120 LABELS record FAIL_REGULAR_EXPRESSION "FAIL "
    SKIP_RETURN_CODE 77 SKIP_REGULAR_EXPRESSION "SKIP: ")
endif()

# ---------------------------------------------------------------------------------------------------------------------
# Live streaming (#1275).  The pure pieces first, each with its own executable; the backend against a fake ffmpeg; then the loopback
# end-to-end tests (skip without ffmpeg or its rtmp protocol).
#
#   record_stream_redact   the stream key in every form (plain, percent-encoded, in URLs, query strings, bearer tokens, argument lists)
#   record_stream_pacer    the real-time slots: 1x with jitter, pause, fast-forward, a stalled emulator, a stalled caller (fake clock)
#   record_stream_unit     argument fixtures per encoder family and protocol, settings, the key file, protocol / muxer parsers, indicator
#   record_stream_session  send queue drop order, reconnect backoff, the sender and the backend against a fake ffmpeg
set(_rec_fx2 "${CMAKE_CURRENT_LIST_DIR}/../tests/fixtures")
get_filename_component(_rec_fx2 "${_rec_fx2}" ABSOLUTE)

add_executable(vj_record_stream_redact_test tests/record_stream_redact_test.cpp src/record/stream_redact.cpp)
target_include_directories(vj_record_stream_redact_test PRIVATE src)
vj_emu_thread_warnings(vj_record_stream_redact_test)
add_test(NAME record_stream_redact COMMAND vj_record_stream_redact_test)
set_tests_properties(record_stream_redact PROPERTIES TIMEOUT 60 LABELS record FAIL_REGULAR_EXPRESSION "FAIL " SKIP_RETURN_CODE 77)

add_executable(vj_record_stream_pacer_test tests/record_stream_pacer_test.cpp src/record/stream_pacer.cpp)
target_include_directories(vj_record_stream_pacer_test PRIVATE src)
vj_emu_thread_warnings(vj_record_stream_pacer_test)
add_test(NAME record_stream_pacer COMMAND vj_record_stream_pacer_test)
set_tests_properties(record_stream_pacer PROPERTIES TIMEOUT 60 LABELS record FAIL_REGULAR_EXPRESSION "FAIL " SKIP_RETURN_CODE 77)

add_executable(vj_record_stream_unit_test tests/record_stream_unit_test.cpp src/record/stream_args.cpp src/record/stream_config.cpp
    src/record/stream_redact.cpp src/record/record_flow.cpp src/record/record_presets.cpp src/record/ffmpeg_probe.cpp src/record/ffmpeg_args.cpp
    src/record/proc.cpp src/record/vaapi_device.cpp src/config.cpp src/paths.cpp)
target_include_directories(vj_record_stream_unit_test PRIVATE src)
target_link_libraries(vj_record_stream_unit_test PRIVATE ${VJ_RECORD_AVF_LIB} ${VJ_SDL3_TARGET} Threads::Threads vj_file_access)
target_compile_definitions(vj_record_stream_unit_test PRIVATE VJ_TEST_FIXTURES="${_rec_fx2}")
vj_emu_thread_warnings(vj_record_stream_unit_test)
add_test(NAME record_stream_unit COMMAND vj_record_stream_unit_test)
set_tests_properties(record_stream_unit PROPERTIES TIMEOUT 60 LABELS record FAIL_REGULAR_EXPRESSION "FAIL " SKIP_RETURN_CODE 77)

add_executable(vj_record_stream_session_test tests/record_stream_session_test.cpp src/record/backend_stream.cpp src/record/stream_session.cpp
    src/record/stream_queue.cpp src/record/stream_pacer.cpp src/record/stream_redact.cpp src/record/stream_args.cpp src/record/stream_config.cpp
    src/record/mkv_stream.cpp src/record/proc.cpp src/record/ffmpeg_probe.cpp src/record/ffmpeg_args.cpp src/record/vaapi_device.cpp src/record/record_presets.cpp src/config.cpp src/paths.cpp)
target_include_directories(vj_record_stream_session_test PRIVATE src)
target_link_libraries(vj_record_stream_session_test PRIVATE ${VJ_SDL3_TARGET} Threads::Threads)
vj_emu_thread_warnings(vj_record_stream_session_test)
add_test(NAME record_stream_session COMMAND vj_record_stream_session_test)
set_tests_properties(record_stream_session PROPERTIES TIMEOUT 120 LABELS record FAIL_REGULAR_EXPRESSION "FAIL " SKIP_RETURN_CODE 77)

# Streaming end to end over loopback (#1275): a second ffmpeg is the ingest.  Skips (77) without ffmpeg or its rtmp protocol.
find_package(Python3 COMPONENTS Interpreter QUIET)
if(Python3_Interpreter_FOUND AND NOT VJ_MAC_APP_STORE AND EXISTS "${VJ_ROMS}/yarc.j64")
    add_test(NAME record_stream_loopback
        COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_LIST_DIR}/../tests/stream_loopback_test.py"
                $<TARGET_FILE:virtualjaguar> "${VJ_ROMS}/yarc.j64")
    set_tests_properties(record_stream_loopback PROPERTIES TIMEOUT 240 LABELS record FAIL_REGULAR_EXPRESSION "FAIL " SKIP_RETURN_CODE 77)
endif()


# Batch export (#1273): the queue, the planning and the ffmpeg job.  None of it touches the Recorder or the emulator.
#
#   record_export_unit  input and progress parsers, job naming, preset choices, the queue (order, cancel, a quit mid-job), the
#                       child's stdout pipe, the ffmpeg job and the --export runner against fake ffmpeg scripts (POSIX shell)
#   record_export_e2e   a real ffmpeg: a lossless master made headless, exported through --export to two presets (skips without ffmpeg)
if(NOT VJ_MAC_APP_STORE)
add_executable(vj_record_export_test tests/record_export_test.cpp src/record/export_queue.cpp src/record/export_plan.cpp
    src/record/export_job_ffmpeg.cpp src/record/export_session.cpp src/record/export_cli.cpp src/record/ffmpeg_inspect.cpp
    src/record/record_flow.cpp src/record/record_presets.cpp src/record/ffmpeg_probe.cpp src/record/ffmpeg_args.cpp src/record/proc.cpp
    src/record/vaapi_device.cpp src/config.cpp src/paths.cpp
    src/record/export_shader_plan.cpp src/record/export_job_shader.cpp src/record/shader_lane.cpp)
target_include_directories(vj_record_export_test PRIVATE src)
target_link_libraries(vj_record_export_test PRIVATE vj_record_neutral ${VJ_SDL3_TARGET} Threads::Threads)
target_compile_definitions(vj_record_export_test PRIVATE VJ_TEST_FIXTURES="${_rec_fx}")
vj_emu_thread_warnings(vj_record_export_test)
add_test(NAME record_export_unit COMMAND vj_record_export_test)
set_tests_properties(record_export_unit PROPERTIES TIMEOUT 180 LABELS record FAIL_REGULAR_EXPRESSION "FAIL ")

# Shaders on existing recordings (#1274), without GL or a real ffmpeg: size and timing arithmetic, the framecrc parser, the decoder and
# encoder arguments, planning, the pump's budget and back-pressure with a fake processor, the job against fake ffmpeg scripts.
add_executable(vj_record_export_shader_test tests/record_export_shader_test.cpp src/record/export_queue.cpp src/record/export_plan.cpp
    src/record/export_job_ffmpeg.cpp src/record/export_session.cpp src/record/export_cli.cpp src/record/ffmpeg_inspect.cpp
    src/record/record_flow.cpp src/record/record_presets.cpp src/record/ffmpeg_probe.cpp src/record/ffmpeg_args.cpp src/record/proc.cpp
    src/record/vaapi_device.cpp src/config.cpp src/paths.cpp
    src/record/export_shader_plan.cpp src/record/export_job_shader.cpp src/record/shader_lane.cpp)
target_include_directories(vj_record_export_shader_test PRIVATE src tests)
target_link_libraries(vj_record_export_shader_test PRIVATE vj_record_neutral ${VJ_SDL3_TARGET} Threads::Threads)
target_compile_definitions(vj_record_export_shader_test PRIVATE VJ_TEST_FIXTURES="${_rec_fx}")
vj_emu_thread_warnings(vj_record_export_shader_test)
add_test(NAME record_export_shader_unit COMMAND vj_record_export_shader_test)
set_tests_properties(record_export_shader_unit PROPERTIES TIMEOUT 180 LABELS record FAIL_REGULAR_EXPRESSION "FAIL ")
endif()

# The GL half of shaders on existing recordings: the real ExportShaderHost on a hidden GL 3.3 context (skips, 77, without one or without the
# librashader runtime).  Mode "gl": pass-through pixel-equal and in order, a frame counter that starts at 1, frames in == out, a missing
# shader's reason, the throughput of a CRT shader at 4x.  Mode "export" is what record_export_shader_e2e.py runs against a real ffmpeg.
if(NOT VJ_MAC_APP_STORE AND VJ_SHADERS_AVAILABLE)
    add_executable(vj_record_export_shader_gl_test tests/record_export_shader_gl_test.cpp
        src/record/export_shader_gl.cpp src/record/shader_lane.cpp src/record/shader_capture.cpp src/record/export_shader_plan.cpp
        src/record/export_cli.cpp src/record/export_plan.cpp src/record/export_queue.cpp src/record/export_session.cpp
        src/record/export_job_ffmpeg.cpp src/record/export_job_shader.cpp src/record/ffmpeg_inspect.cpp src/record/ffmpeg_args.cpp
        src/record/ffmpeg_probe.cpp src/record/record_flow.cpp src/record/record_presets.cpp src/record/proc.cpp src/record/vaapi_device.cpp
        src/record/recorder.cpp src/video.cpp src/gl_context.cpp src/shaders.cpp src/present_util.cpp src/paths.cpp src/config.cpp)
    target_include_directories(vj_record_export_shader_gl_test PRIVATE src tests ${VJ_CORE_INCLUDES})
    target_link_libraries(vj_record_export_shader_gl_test PRIVATE vj_record_overlay vj_record_neutral vj_file_access vj_imgui ${VJ_SDL3_TARGET} Threads::Threads)
    if(WIN32)
        target_sources(vj_record_export_shader_gl_test PRIVATE src/platform/software_gl_windows.cpp)
    endif()
    vj_app_shaders(vj_record_export_shader_gl_test)
    target_compile_definitions(vj_record_export_shader_gl_test PRIVATE VJ_TEST_FIXTURES="${_rec_fx}" VJ_SHADER_DIR="${CMAKE_CURRENT_SOURCE_DIR}/shaders")
    if(VJ_SLANG_SRC)
        target_compile_definitions(vj_record_export_shader_gl_test PRIVATE VJ_SLANG_DIR="${VJ_SLANG_SRC}")
    endif()
    vj_emu_thread_warnings(vj_record_export_shader_gl_test)
    add_test(NAME record_export_shader_gl COMMAND vj_record_export_shader_gl_test gl)
    set_tests_properties(record_export_shader_gl PROPERTIES TIMEOUT 300 LABELS record FAIL_REGULAR_EXPRESSION "FAIL " SKIP_RETURN_CODE 77)
    if(VJ_LIBRASHADER_LIB_FILE)
        set_tests_properties(record_export_shader_gl PROPERTIES ENVIRONMENT "VJ_LIBRASHADER=${VJ_LIBRASHADER_LIB_FILE}")
    endif()
    if(Python3_FOUND)
        add_test(NAME record_export_shader_e2e
            COMMAND ${Python3_EXECUTABLE} -I ${CMAKE_CURRENT_SOURCE_DIR}/tests/record_export_shader_e2e.py $<TARGET_FILE:virtualjaguar>
                    $<TARGET_FILE:vj_record_export_shader_gl_test> ${VJ_ROMS}/yarc.j64 ${CMAKE_CURRENT_SOURCE_DIR}/shaders/vj-scanlines.slangp)
        set_tests_properties(record_export_shader_e2e PROPERTIES TIMEOUT 900 LABELS record FAIL_REGULAR_EXPRESSION "FAIL " SKIP_RETURN_CODE 77)
        if(VJ_LIBRASHADER_LIB_FILE)
            set_tests_properties(record_export_shader_e2e PROPERTIES ENVIRONMENT "VJ_LIBRASHADER=${VJ_LIBRASHADER_LIB_FILE}")
        endif()
    endif()
endif()

if(NOT VJ_MAC_APP_STORE AND Python3_FOUND)
    add_test(NAME record_export_e2e
        COMMAND ${Python3_EXECUTABLE} -I ${CMAKE_CURRENT_SOURCE_DIR}/tests/record_export_e2e.py $<TARGET_FILE:virtualjaguar> ${VJ_ROMS}/yarc.j64)
    set_tests_properties(record_export_e2e PROPERTIES TIMEOUT 600 LABELS record FAIL_REGULAR_EXPRESSION "FAIL " SKIP_RETURN_CODE 77)
endif()

# ---------------------------------------------------------------------------------------------------------------------
# Overlays (#1272).
#
#   record_overlay_unit      substitution, layout, the exact alpha blend, the watched file, the store, images (PNG, animated GIF, SVG),
#                            font checks and text bounds, and the engine's rectangles (no glyph hashes anywhere)
add_executable(vj_record_overlay_test tests/record_overlay_test.cpp src/config.cpp src/paths.cpp)
target_include_directories(vj_record_overlay_test PRIVATE src tests)
target_link_libraries(vj_record_overlay_test PRIVATE vj_record_overlay ${VJ_SDL3_TARGET} Threads::Threads)
vj_emu_thread_warnings(vj_record_overlay_test)
add_test(NAME record_overlay_unit COMMAND vj_record_overlay_test)
set_tests_properties(record_overlay_unit PROPERTIES TIMEOUT 300 LABELS record FAIL_REGULAR_EXPRESSION "FAIL ")

#   record_overlay_pipeline  the Recorder's writer with the real engine: nothing changes with an empty set (the same pictures as no overlay),
#                            items draw only inside their rectangles, the whole-step upscale is replication, a shader picture is not
#                            upscaled, an overlay that throws is dropped, a size change keeps the format.  `--bench` measures the cost.
add_executable(vj_record_overlay_pipeline_test tests/record_overlay_pipeline_test.cpp src/record/recorder.cpp src/record/backend_null.cpp)
target_include_directories(vj_record_overlay_pipeline_test PRIVATE src)
target_link_libraries(vj_record_overlay_pipeline_test PRIVATE vj_record_overlay Threads::Threads)
vj_emu_thread_warnings(vj_record_overlay_pipeline_test)
add_test(NAME record_overlay_pipeline COMMAND vj_record_overlay_pipeline_test)
set_tests_properties(record_overlay_pipeline PROPERTIES TIMEOUT 120 LABELS record FAIL_REGULAR_EXPRESSION "FAIL ")

#   record_overlay_ffmpeg    with a real ffmpeg (skips, 77, without one): the writer's upscale decodes to the same bytes as ffmpeg's own
#                            nearest-neighbour scale, and a text + image overlay lands on the exact pixels (lossless)
add_executable(vj_record_overlay_ffmpeg_test tests/record_overlay_ffmpeg_test.cpp src/record/recorder.cpp src/record/backend_ffmpeg.cpp
    src/record/ffmpeg_args.cpp src/record/ffmpeg_probe.cpp src/record/mkv_stream.cpp src/record/proc.cpp src/record/record_presets.cpp
    src/config.cpp src/paths.cpp)
target_include_directories(vj_record_overlay_ffmpeg_test PRIVATE src)
target_link_libraries(vj_record_overlay_ffmpeg_test PRIVATE vj_record_overlay ${VJ_SDL3_TARGET} Threads::Threads)
vj_emu_thread_warnings(vj_record_overlay_ffmpeg_test)
add_test(NAME record_overlay_ffmpeg COMMAND vj_record_overlay_ffmpeg_test)
set_tests_properties(record_overlay_ffmpeg PROPERTIES TIMEOUT 300 LABELS record FAIL_REGULAR_EXPRESSION "FAIL " SKIP_RETURN_CODE 77)

#   record_overlay_stream    the stream backend gets the composited pictures: a run of the overlay's magenta reaches the (fake) ffmpeg
add_executable(vj_record_overlay_stream_test tests/record_overlay_stream_test.cpp src/record/recorder.cpp src/record/backend_stream.cpp
    src/record/stream_session.cpp src/record/stream_queue.cpp src/record/stream_pacer.cpp src/record/stream_redact.cpp src/record/stream_args.cpp
    src/record/stream_config.cpp src/record/mkv_stream.cpp src/record/proc.cpp src/record/ffmpeg_probe.cpp src/record/ffmpeg_args.cpp
    src/record/vaapi_device.cpp src/record/record_presets.cpp src/config.cpp src/paths.cpp)
target_include_directories(vj_record_overlay_stream_test PRIVATE src)
target_link_libraries(vj_record_overlay_stream_test PRIVATE vj_record_overlay ${VJ_SDL3_TARGET} Threads::Threads)
vj_emu_thread_warnings(vj_record_overlay_stream_test)
add_test(NAME record_overlay_stream COMMAND vj_record_overlay_stream_test)
set_tests_properties(record_overlay_stream PROPERTIES TIMEOUT 120 LABELS record FAIL_REGULAR_EXPRESSION "FAIL ")

#   record_overlay_safety    hostile input and memory bounds: crafted fonts (the review's two crashes), a deterministic mutation loop over the bundled font,
#                            FIFOs and folders as image or font paths, the glyph cache and resize bounds, the asset budget, negative offsets, the stream's byte budgets
add_executable(vj_record_overlay_safety_test tests/record_overlay_safety_test.cpp src/record/stream_pacer.cpp src/record/stream_queue.cpp src/config.cpp src/paths.cpp)
target_include_directories(vj_record_overlay_safety_test PRIVATE src tests)
target_link_libraries(vj_record_overlay_safety_test PRIVATE vj_record_overlay ${VJ_SDL3_TARGET} Threads::Threads)
vj_emu_thread_warnings(vj_record_overlay_safety_test)
add_test(NAME record_overlay_safety COMMAND vj_record_overlay_safety_test)
set_tests_properties(record_overlay_safety PROPERTIES TIMEOUT 600 LABELS record FAIL_REGULAR_EXPRESSION "FAIL ")
