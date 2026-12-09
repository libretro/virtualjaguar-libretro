# Video recording (#1261).  Every test here carries the label `record`.
#
#   record_mkv_unit    MkvStream bytes: EBML header, track codecs, Cluster timestamps, zeroed X byte, a dead sink
#   record_mkv_ffmpeg  a stream written by MkvStream demuxes in a real ffmpeg to the exact pixels and PCM (skips, 77, without ffmpeg)
#   record_recorder_unit  Recorder queues, pause, drops, failure, shutdown against a storing test backend; null backend hashes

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
target_link_libraries(vj_record_recorder_test PRIVATE Threads::Threads)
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
add_executable(vj_record_probe_test tests/record_probe_test.cpp src/record/proc.cpp src/record/ffmpeg_probe.cpp src/record/install_hint.cpp)
target_include_directories(vj_record_probe_test PRIVATE src)
target_link_libraries(vj_record_probe_test PRIVATE ${VJ_SDL3_TARGET} Threads::Threads)
target_compile_definitions(vj_record_probe_test PRIVATE VJ_TEST_FIXTURES="${_rec_fx}")
vj_emu_thread_warnings(vj_record_probe_test)
add_test(NAME record_probe_unit COMMAND vj_record_probe_test)
set_tests_properties(record_probe_unit PROPERTIES TIMEOUT 120 LABELS record FAIL_REGULAR_EXPRESSION "FAIL " SKIP_RETURN_CODE 77)
