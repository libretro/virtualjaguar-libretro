# record_zero_frames: a run that never produces a frame leaves no output file (the encoder starts with the first frame).
# Inputs: APP, ROM, WORK_DIR.
find_program(FFMPEG ffmpeg)
if(NOT FFMPEG AND NOT EXISTS /opt/homebrew/bin/ffmpeg AND NOT EXISTS /usr/local/bin/ffmpeg)
    message(STATUS "SKIP: ffmpeg not found")
    return()
endif()
file(REMOVE_RECURSE "${WORK_DIR}")
file(MAKE_DIRECTORY "${WORK_DIR}")
execute_process(COMMAND ${APP} --headless --frames 0 --record "${WORK_DIR}/z.mkv" "${ROM}"
    RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE err)
# Headless fails a run that shows no frame (exit 1); what matters here is that the recording did not.
string(FIND "${err}" "record: FAIL" at)
if(NOT at LESS 0)
    message(FATAL_ERROR "FAIL the recording itself failed\n${out}\n${err}")
endif()
if(rc EQUAL 0 OR rc EQUAL 2)
    message(FATAL_ERROR "FAIL --frames 0 exited ${rc}: expected headless's own 'no video frame' failure (1)\n${out}\n${err}")
endif()
if(EXISTS "${WORK_DIR}/z.mkv")
    message(FATAL_ERROR "FAIL z.mkv exists after a run with no frames")
endif()
file(REMOVE_RECURSE "${WORK_DIR}")
message(STATUS "OK --frames 0 --record left no file")
