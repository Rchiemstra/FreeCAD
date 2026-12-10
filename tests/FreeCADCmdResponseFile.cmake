file(MAKE_DIRECTORY "${WORK_DIR}")
string(REPEAT " " 512 padding)
file(WRITE "${WORK_DIR}/version.rsp" "--version${padding}\n")
set(ENV{FREECAD_USER_HOME} "${WORK_DIR}")
set(ENV{FREECAD_USER_DATA} "${WORK_DIR}")
set(ENV{FREECAD_USER_TEMP} "${WORK_DIR}")
execute_process(
    COMMAND "${FREECAD_CMD}" --response-file version.rsp
    WORKING_DIRECTORY "${WORK_DIR}"
    TIMEOUT 30
    RESULT_VARIABLE status
    OUTPUT_VARIABLE stdout
    ERROR_VARIABLE stderr)
if(NOT "${status}" STREQUAL "0" OR NOT stdout MATCHES "^FreeCAD [^\r\n]+ Revision: ")
    message(FATAL_ERROR "Response file failed: status=${status}\nstdout=${stdout}\nstderr=${stderr}")
endif()
