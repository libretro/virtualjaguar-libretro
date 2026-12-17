# record_os_e2e (#1271): the OS encoder through the real app, headless, with no ffmpeg in play.  Inputs: APP, ROM, WORK_DIR, FRAMES, and
# optionally FFPROBE, AVF_TEST (the record_avf or record_mf binary: the OS's own reader as a second reader) and OS_NAME ("macOS", the
# default, or "Windows": the name in the refusal sentence).  On Windows the test is skipped where there is no Media Foundation.
#   1. --record-backend os writes a file: "record: OK", every frame and the audio counted, and the file is there and not empty.
#   2. The emulation is not changed by recording: the HASH line of the run equals the --record-backend null run's.
#   3. A preset the OS encoder cannot write is refused with its own sentence at the start, and leaves no file.
#   4. With ffprobe: the file is H.264 + AAC, 4:2:0, tagged BT.709 limited, with FRAMES pictures.
if(NOT OS_NAME)
    set(OS_NAME "macOS")
endif()
if(OS_NAME STREQUAL "Windows" AND AVF_TEST AND EXISTS "${AVF_TEST}")
    execute_process(COMMAND ${AVF_TEST} available RESULT_VARIABLE have OUTPUT_VARIABLE haveOut)
    if(have EQUAL 77)
        message(STATUS "SKIP this Windows has no Media Foundation: the Windows encoder was not tested")
        return()
    endif()
endif()
file(REMOVE_RECURSE "${WORK_DIR}")
file(MAKE_DIRECTORY "${WORK_DIR}")

execute_process(COMMAND ${APP} --headless --frames ${FRAMES} --record-backend null --record "${WORK_DIR}/x.null" "${ROM}"
    RESULT_VARIABLE rc OUTPUT_VARIABLE nullOut ERROR_VARIABLE nullErr)
if(NOT rc EQUAL 0)
    message(FATAL_ERROR "FAIL the null run exited ${rc}\n${nullOut}\n${nullErr}")
endif()
string(REGEX MATCH "HASH [^\n]*" nullHash "${nullOut}")
string(REGEX MATCH "record: video=([0-9]+) audio=([0-9]+)" nullRec "${nullOut}")
set(nullVideo "${CMAKE_MATCH_1}")
set(nullAudio "${CMAKE_MATCH_2}")

execute_process(COMMAND ${APP} --headless --frames ${FRAMES} --record-backend os --record "${WORK_DIR}/clip" "${ROM}"
    RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE err)
if(NOT rc EQUAL 0)
    message(FATAL_ERROR "FAIL --record-backend os exited ${rc}\n${out}\n${err}")
endif()
if(NOT out MATCHES "record: OK [^\n]*clip\\.mp4 video=${FRAMES} audio=([0-9]+)")
    message(FATAL_ERROR "FAIL no 'record: OK ... clip.mp4 video=${FRAMES}' line\n${out}\n${err}")
endif()
if(NOT CMAKE_MATCH_1 STREQUAL nullAudio)
    message(FATAL_ERROR "FAIL the OS run counted ${CMAKE_MATCH_1} audio frames, the null run ${nullAudio}")
endif()
if(NOT EXISTS "${WORK_DIR}/clip.mp4")
    message(FATAL_ERROR "FAIL clip.mp4 was not written\n${out}")
endif()
file(SIZE "${WORK_DIR}/clip.mp4" size)
if(size LESS 1000)
    message(FATAL_ERROR "FAIL clip.mp4 is ${size} bytes")
endif()
string(REGEX MATCH "HASH [^\n]*" osHash "${out}")
if(NOT osHash STREQUAL nullHash)
    message(FATAL_ERROR "FAIL recording changed the emulation\n  null: ${nullHash}\n  os:   ${osHash}")
endif()
message(STATUS "OK --record-backend os: ${size} bytes, same HASH as the null run")

execute_process(COMMAND ${APP} --headless --frames 10 --record-backend os --record-preset "Lossless (FFV1 + FLAC, MKV)" --record "${WORK_DIR}/nope" "${ROM}"
    RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE err)
set(all "${out}${err}")
if(rc EQUAL 0 OR NOT all MATCHES "record: FAIL [^\n]*${OS_NAME} encoder cannot write MKV")
    message(FATAL_ERROR "FAIL the lossless preset was not refused by the OS encoder (exit ${rc})\n${all}")
endif()
file(GLOB left "${WORK_DIR}/nope*")
if(left)
    message(FATAL_ERROR "FAIL a refused recording left files: ${left}")
endif()
message(STATUS "OK a preset the OS encoder cannot write is refused")

if(FFPROBE AND EXISTS "${FFPROBE}")
    execute_process(COMMAND ${FFPROBE} -v error -show_entries stream=codec_name,pix_fmt,color_range,color_space,color_transfer,color_primaries,nb_frames,sample_rate
        -of compact "${WORK_DIR}/clip.mp4" OUTPUT_VARIABLE probe RESULT_VARIABLE prc)
    if(NOT prc EQUAL 0 OR NOT probe MATCHES "codec_name=h264" OR NOT probe MATCHES "codec_name=aac" OR NOT probe MATCHES "pix_fmt=yuv420p"
       OR NOT probe MATCHES "color_range=tv" OR NOT probe MATCHES "color_space=bt709" OR NOT probe MATCHES "color_transfer=bt709"
       OR NOT probe MATCHES "color_primaries=bt709" OR NOT probe MATCHES "nb_frames=${FRAMES}" OR NOT probe MATCHES "sample_rate=48000")
        message(FATAL_ERROR "FAIL ffprobe does not see H.264 + AAC, yuv420p, BT.709 limited, ${FRAMES} frames, 48000 Hz\n${probe}")
    endif()
    message(STATUS "OK ffprobe agrees")
endif()
# The second reader that is always there: the OS's own (the record_avf / record_mf test binary in its `check` mode).
if(AVF_TEST AND EXISTS "${AVF_TEST}")
    execute_process(COMMAND ${AVF_TEST} check "${WORK_DIR}/clip.mp4" ${FRAMES} OUTPUT_VARIABLE avfOut RESULT_VARIABLE arc)
    if(NOT arc EQUAL 0 OR avfOut MATCHES "FAIL ")
        message(FATAL_ERROR "FAIL the ${OS_NAME} reader does not see H.264 + AAC 48000 Hz and ${FRAMES} pictures\n${avfOut}")
    endif()
    message(STATUS "OK the ${OS_NAME} reader agrees")
endif()
# A headless run records with its own preset (--record-preset, else the default), not the one saved in Settings: a saved Lossless MKV preset
# must not make the default MP4 recording look unwritable (#1271 review).
file(MAKE_DIRECTORY "${WORK_DIR}/data")
file(WRITE "${WORK_DIR}/data/config.ini" "record.preset=Lossless (FFV1 + FLAC, MKV)\nrecord.encoder=libsvtav1\n")
execute_process(COMMAND ${APP} --headless --frames 30 --data-dir "${WORK_DIR}/data" --record-backend os --record "${WORK_DIR}/own" "${ROM}"
    RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE err)
if(NOT rc EQUAL 0 OR NOT out MATCHES "record: OK [^\n]*own\\.mp4")
    message(FATAL_ERROR "FAIL a saved Lossless setting broke the headless default recording (exit ${rc})\n${out}\n${err}")
endif()
message(STATUS "OK a headless run ignores the preset saved in Settings")
file(REMOVE_RECURSE "${WORK_DIR}")
