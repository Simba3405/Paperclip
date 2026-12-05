# Seed an asset into the build tree only when it is missing there.
#
# WHY: the old POST_BUILD step used "cmake -E copy_if_different" on every rebuild
# of the paperclip target. That silently overwrote Public/config.txt in the build
# tree with the source-tree copy, throwing away whatever the user (or a test run)
# had written there: keys, routes, "option max_steps ..." and so on. The app looked
# like it "forgot the API configuration" after every rebuild. Seeding only once,
# when the file does not exist yet, keeps first-run convenience without ever
# clobbering a live config.
if(NOT EXISTS "${DST}")
    if(EXISTS "${SRC}")
        execute_process(COMMAND ${CMAKE_COMMAND} -E copy "${SRC}" "${DST}")
    endif()
endif()
