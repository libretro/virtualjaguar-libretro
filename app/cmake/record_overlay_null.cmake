# record_overlay_null (#1272): overlays through the real app, headless, null backend.  Inputs: APP, ROM, WORK_DIR.
#
#   no overlay            the baseline record: line (frames, audio, video hash, audio hash)
#   --record-overlay none the same line (the flag overrides nothing it should not)
#   an EMPTY set          the same line (at scale 1 an overlay with nothing to draw changes no pixel)
#   a set with items      the same frames and audio, a DIFFERENT video hash, the same on every run and with the emulation thread on
#   a name that is not there / no --record  a plain message and a failing exit
# The lossless preset has no upscale step, so the pictures stay the game's size and the comparison is pixel for pixel.
file(REMOVE_RECURSE "${WORK_DIR}")
file(MAKE_DIRECTORY "${WORK_DIR}/data")
file(WRITE "${WORK_DIR}/data/recording-overlays.ini"
"overlay.Empty.items=0
overlay.HUD.items=2
overlay.HUD.item.0.kind=text
overlay.HUD.item.0.text=F\${frame} \${time.ms}
overlay.HUD.item.0.anchor=top-left
overlay.HUD.item.0.x=0
overlay.HUD.item.0.y=0
overlay.HUD.item.0.size=8
overlay.HUD.item.0.padding=3
overlay.HUD.item.0.background=#FF00FFFF
overlay.HUD.item.1.kind=stats
overlay.HUD.item.1.stats=fps,dropped
overlay.HUD.item.1.anchor=bottom-right
")

set(PRESET "Lossless (FFV1 + FLAC, MKV)")
function(run_record tag)
    execute_process(COMMAND ${APP} --headless --frames 120 --record-backend null --record x.null --record-preset "${PRESET}"
            --data-dir "${WORK_DIR}/data" ${ARGN} "${ROM}"
        RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE err)
    set(${tag}_rc "${rc}" PARENT_SCOPE)
    set(${tag}_err "${err}" PARENT_SCOPE)
    set(${tag}_out "${out}" PARENT_SCOPE)
    if(out MATCHES "record: video=([0-9]+) audio=([0-9]+) vhash=([0-9a-f]+) ahash=([0-9a-f]+)")
        set(${tag}_video "${CMAKE_MATCH_1}" PARENT_SCOPE)
        set(${tag}_audio "${CMAKE_MATCH_2}" PARENT_SCOPE)
        set(${tag}_vhash "${CMAKE_MATCH_3}" PARENT_SCOPE)
        set(${tag}_ahash "${CMAKE_MATCH_4}" PARENT_SCOPE)
    else()
        set(${tag}_video "" PARENT_SCOPE)
    endif()
endfunction()

function(need_line tag)
    if(NOT ${tag}_rc EQUAL 0 OR "${${tag}_video}" STREQUAL "")
        message(FATAL_ERROR "FAIL ${tag}: exit ${${tag}_rc}, no record: line\n${${tag}_out}\n${${tag}_err}")
    endif()
endfunction()

run_record(base)
need_line(base)
run_record(none --record-overlay none)
need_line(none)
run_record(empty --record-overlay Empty)
need_line(empty)
run_record(hud --record-overlay HUD)
need_line(hud)
run_record(hud2 --record-overlay HUD)
need_line(hud2)
run_record(hudt --emu-thread on --record-overlay HUD)
need_line(hudt)

foreach(t none empty hud)
    if(NOT ${t}_video STREQUAL base_video OR NOT ${t}_audio STREQUAL base_audio OR NOT ${t}_ahash STREQUAL base_ahash)
        message(FATAL_ERROR "FAIL ${t}: frames or audio differ from no overlay (${${t}_video}/${${t}_audio}/${${t}_ahash} vs ${base_video}/${base_audio}/${base_ahash})")
    endif()
endforeach()
if(NOT none_vhash STREQUAL base_vhash)
    message(FATAL_ERROR "FAIL --record-overlay none changed the video hash (${none_vhash} vs ${base_vhash})")
endif()
if(NOT empty_vhash STREQUAL base_vhash)
    message(FATAL_ERROR "FAIL an empty overlay set changed the video hash (${empty_vhash} vs ${base_vhash})")
endif()
if(hud_vhash STREQUAL base_vhash)
    message(FATAL_ERROR "FAIL an overlay with items left the video hash unchanged (${hud_vhash})")
endif()
if(NOT hud2_vhash STREQUAL hud_vhash)
    message(FATAL_ERROR "FAIL the overlay's video hash is not the same on every run (${hud_vhash} then ${hud2_vhash})")
endif()
if(NOT hudt_vhash STREQUAL hud_vhash)
    message(FATAL_ERROR "FAIL the overlay's video hash differs with the emulation thread on (${hudt_vhash} vs ${hud_vhash})")
endif()

# A set that is not there, named on the command line: refused with the name and the file, not recorded without.
run_record(missing --record-overlay "No Such Set")
if(missing_rc EQUAL 0 OR NOT missing_err MATCHES "There is no overlay set named \"No Such Set\"")
    message(FATAL_ERROR "FAIL a missing overlay set: exit ${missing_rc}\n${missing_err}")
endif()
# The flag goes with --record or --stream.
execute_process(COMMAND ${APP} --headless --record-overlay HUD --data-dir "${WORK_DIR}/data" "${ROM}" RESULT_VARIABLE rcx ERROR_VARIABLE errx)
if(NOT rcx EQUAL 2 OR NOT errx MATCHES "--record-overlay goes with --record or --stream")
    message(FATAL_ERROR "FAIL --record-overlay alone: exit ${rcx}\n${errx}")
endif()
# Problems reach the user: a headless run prints one "overlay:" line per problem on stderr and goes on without the item.
file(APPEND "${WORK_DIR}/data/recording-overlays.ini"
"overlay.Bad.items=4
overlay.Bad.item.0.kind=image
overlay.Bad.item.0.image=${WORK_DIR}/no-such-image.png
overlay.Bad.item.1.kind=text
overlay.Bad.item.1.text=Hello
overlay.Bad.item.1.font=${WORK_DIR}/no-such-font.ttf
overlay.Bad.item.2.kind=text
overlay.Bad.item.2.text=\${nosuchvar}
overlay.Bad.item.3.kind=image
overlay.Bad.item.3.image=${WORK_DIR}/data
")
run_record(bad --record-overlay Bad)
if(NOT bad_rc EQUAL 0 OR "${bad_video}" STREQUAL "")
    message(FATAL_ERROR "FAIL a set with bad files should still record: exit ${bad_rc}\n${bad_out}\n${bad_err}")
endif()
foreach(want "overlay: Item 1: The image file cannot be opened" "overlay: Item 2: The font file cannot be opened" "overlay: Item 3: \"$\{nosuchvar}\"" "overlay: Item 4: The image path is not a regular file")
    string(FIND "${bad_err}" "${want}" at)
    if(at LESS 0)
        message(FATAL_ERROR "FAIL stderr lacks '${want}'\n${bad_err}")
    endif()
endforeach()
# A saved setting that names a set that is gone: recorded without it, and said so.
file(MAKE_DIRECTORY "${WORK_DIR}/data2")
file(WRITE "${WORK_DIR}/data2/config.ini" "record.overlay=Gone\n")
execute_process(COMMAND ${APP} --headless --frames 60 --record-backend null --record x.null --record-preset "${PRESET}" --data-dir "${WORK_DIR}/data2" "${ROM}"
    RESULT_VARIABLE gone_rc OUTPUT_VARIABLE gone_out ERROR_VARIABLE gone_err)
if(NOT gone_rc EQUAL 0 OR NOT gone_out MATCHES "record: video=60 " OR NOT gone_err MATCHES "overlay: There is no overlay set named \"Gone\"")
    message(FATAL_ERROR "FAIL a saved set that is gone: exit ${gone_rc}\n${gone_out}\n${gone_err}")
endif()
# (A smooth preset with an overlay is noted by overlaySmoothNote, covered in record_overlay_safety: headless runs take the built-in presets only.)
message(STATUS "record_overlay_null: baseline ${base_vhash}, overlay ${hud_vhash}")
