# record_headless_ffmpeg_setting: a headless --record uses the ffmpeg named by record.ffmpeg in config.ini (the one Settings >
# Recording saves), like a window does.  A fake ffmpeg (a shell script) stands in: it answers -version and -encoders and, when
# it is asked to encode (pipe:0), leaves a marker file.  Inputs: APP, ROM, WORK_DIR, FIXTURES.  POSIX only.
if(CMAKE_HOST_WIN32)
    message(STATUS "SKIP: the fake ffmpeg is a shell script")
    return()
endif()
file(REMOVE_RECURSE "${WORK_DIR}")
file(MAKE_DIRECTORY "${WORK_DIR}/data" "${WORK_DIR}/bin")
set(FAKE "${WORK_DIR}/bin/my-ffmpeg")
file(WRITE "${FAKE}" "#!/bin/sh
case \"$*\" in
  *pipe:0*) echo \"$*\" > '${WORK_DIR}/ran'; cat >/dev/null; exit 0 ;;   # first: the output path is in the arguments, and a checkout folder may be called anything (\"...-encoders\")
  *-version*) cat '${FIXTURES}/version_n6.txt'; exit 0 ;;
  *-encoders*) cat '${FIXTURES}/encoders_linux.txt'; exit 0 ;;
esac
exit 1
")
file(CHMOD "${FAKE}" PERMISSIONS OWNER_READ OWNER_WRITE OWNER_EXECUTE)
file(WRITE "${WORK_DIR}/data/config.ini" "record.ffmpeg=${FAKE}\n")
execute_process(COMMAND ${APP} --headless --frames 10 --data-dir "${WORK_DIR}/data" --record "${WORK_DIR}/out.mp4" "${ROM}"
    RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE err)
if(NOT EXISTS "${WORK_DIR}/ran")
    message(FATAL_ERROR "FAIL the ffmpeg chosen in record.ffmpeg was not the one that ran (exit ${rc})\n${out}\n${err}")
endif()
file(REMOVE_RECURSE "${WORK_DIR}")
message(STATUS "OK headless --record used record.ffmpeg")
