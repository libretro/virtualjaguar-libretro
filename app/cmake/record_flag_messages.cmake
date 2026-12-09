# record_flag_messages: each bad --record* combination exits 2 with its one-line message.  Inputs: APP, ROM.
function(expect_rejected message)
    execute_process(COMMAND ${APP} ${ARGN} RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE err)
    if(NOT rc EQUAL 2)
        message(FATAL_ERROR "FAIL ${ARGN}: exit ${rc}, expected 2\n${out}${err}")
    endif()
    string(FIND "${err}" "${message}" at)
    if(at LESS 0)
        message(FATAL_ERROR "FAIL ${ARGN}: stderr lacks '${message}'\n${err}")
    endif()
endfunction()

expect_rejected("--record-source shader needs a window" --headless --record-source shader --record-backend null --record x.null "${ROM}")
# --record FILE against the preset's container (ffmpeg backend; the null backend writes nothing and takes any name).
expect_rejected("--record: clip.mkv ends in .mkv but the preset writes .mp4" --headless --record clip.mkv "${ROM}")
expect_rejected("--record: clip.MOV ends in .MOV but the preset writes .mkv" --headless --record clip.MOV
    --record-preset "Lossless (FFV1 + FLAC, MKV)" "${ROM}")
# A folder where a file is wanted (a non-image preset): said so, exit 2.  An image-sequence preset takes a folder (below).
expect_rejected("--record: out/ names a folder; give a file name" --headless --record out/ "${ROM}")
# (the trailing backslash is covered in record_presets_unit: cmake would read it as an escaped separator here)
# No extension: the preset's is appended.  An image-sequence preset takes FILE as the folder name.  Both reach the run (exit 1 for
# no frame, never 2).
foreach(case "clip" "clip.MP4")
    execute_process(COMMAND ${APP} --headless --frames 0 --record "${case}" "${ROM}" RESULT_VARIABLE rc2 ERROR_VARIABLE err2)
    if(rc2 EQUAL 2)
        message(FATAL_ERROR "FAIL --record ${case} was rejected\n${err2}")
    endif()
endforeach()
execute_process(COMMAND ${APP} --headless --frames 0 --record seqfolder --record-preset "Image sequence (PNG + FLAC)" "${ROM}"
    RESULT_VARIABLE rc3 ERROR_VARIABLE err3)
if(rc3 EQUAL 2)
    message(FATAL_ERROR "FAIL an image-sequence preset rejected a folder name\n${err3}")
endif()
# The default backend is ffmpeg: --record is accepted at parse time (never exit 2).  A run with no frames only starts and
# closes the session; headless then fails it for having shown no frame (exit 1), and if no ffmpeg is installed the
# one-line "record: FAIL ffmpeg ..." comes first.  Any other "record: FAIL" would be a recording that broke.
execute_process(COMMAND ${APP} --headless --frames 0 --record x.mp4 "${ROM}" RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE err)
if(rc EQUAL 2)
    message(FATAL_ERROR "FAIL --record x.mp4 was rejected at parse time (exit 2)\n${out}${err}")
endif()
string(FIND "${err}" "not available in this build" at)
if(NOT at LESS 0)
    message(FATAL_ERROR "FAIL the ffmpeg backend is still reported as not available\n${err}")
endif()
string(FIND "${err}" "record: FAIL" at)
if(NOT at LESS 0)
    string(FIND "${err}" "record: FAIL ffmpeg" at2)
    if(at2 LESS 0)
        message(FATAL_ERROR "FAIL --frames 0 --record x.mp4 failed to record\n${err}")
    endif()
endif()
expect_rejected("unknown --record-preset 'No Such Preset'" --headless --record-backend null --record x.null --record-preset "No Such Preset" "${ROM}")
expect_rejected("--record-backend wants ffmpeg or null" --headless --record-backend zip "${ROM}")
expect_rejected("--record-source wants game or shader" --headless --record-source screen "${ROM}")
message(STATUS "OK every bad --record flag was rejected with its message")
