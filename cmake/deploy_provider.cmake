# Copies the freshly built provider into one game that acts as a test host.
# Invoked once per destination from a POST_BUILD step when MFG_DEPLOY_GAMES is
# ON:  -DSRC=<built dll> -DDST=<destination dll path>
#
# A destination whose folder is absent is skipped (a clone without that game
# must still build), and a locked target - the game is running and has the dll
# mapped - is reported as a warning instead of failing the build: a deploy
# helper must never turn a good compile into a red build. The message says what
# to do, because the dll in the game folder is then simply the previous one.

if (NOT SRC OR NOT DST)
    message(WARNING "deploy: SRC/DST not set, nothing copied")
    return()
endif()

get_filename_component(dir "${DST}" DIRECTORY)
if (NOT EXISTS "${dir}")
    message(STATUS "deploy: skipped ${dir} (folder not present)")
    return()
endif()

execute_process(
    COMMAND "${CMAKE_COMMAND}" -E copy_if_different "${SRC}" "${DST}"
    RESULT_VARIABLE rc
    OUTPUT_QUIET
    ERROR_VARIABLE err)

if (rc EQUAL 0)
    message(STATUS "deploy: ${DST}")
else()
    message(WARNING
        "deploy: could not write ${DST}\n"
        "        ${err}\n"
        "        Most likely the game is running (the dll is mapped). Close it "
        "and rebuild, or copy the file by hand.")
endif()
