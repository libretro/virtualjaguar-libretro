# record_null_same_hash: the null backend must see the same frames and audio whether the emulation runs inline or on its own thread.
# Inputs: APP (the virtualjaguar binary), ROM, FRAMES, WORK_DIR.
file(REMOVE_RECURSE "${WORK_DIR}")
file(MAKE_DIRECTORY "${WORK_DIR}")

function(run_one mode out_var)
    execute_process(
        COMMAND ${APP} --headless --frames ${FRAMES} --emu-thread ${mode} --record-backend null --record "${WORK_DIR}/x.null" "${ROM}"
        RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE err)
    if(NOT rc EQUAL 0)
        message(FATAL_ERROR "FAIL --emu-thread ${mode} exited ${rc}\n${out}\n${err}")
    endif()
    # A run that fell back to inline, or tripped the owner-thread check, would make "the same" prove nothing.
    if(err MATCHES "owner violation")
        message(FATAL_ERROR "FAIL --emu-thread ${mode}: owner violation\n${err}")
    endif()
    if(mode STREQUAL "on" AND NOT out MATCHES "headless: OK \\([0-9]+ load\\(s\\), emulation thread\\)")
        message(FATAL_ERROR "FAIL --emu-thread on did not run on the emulation thread\n${out}")
    endif()
    string(REGEX MATCH "record: [^\n]*" line "${out}")
    if(NOT line)
        message(FATAL_ERROR "FAIL --emu-thread ${mode} printed no record: line\n${out}")
    endif()
    set(${out_var} "${line}" PARENT_SCOPE)
endfunction()

run_one(off inline_line)
run_one(on threaded_line)
message(STATUS "inline:   ${inline_line}")
message(STATUS "threaded: ${threaded_line}")
if(NOT inline_line STREQUAL threaded_line)
    message(FATAL_ERROR "FAIL the record: lines differ\n  inline:   ${inline_line}\n  threaded: ${threaded_line}")
endif()
message(STATUS "OK the record: lines are identical")
