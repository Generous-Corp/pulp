# The stamp must follow the checkout at build time and admit nothing it cannot
# prove. Runs PulpSourceStamp.cmake against a small repository made here.
#   cmake -DSTAMP=<script> -DWORK=<empty directory> -P test_source_stamp.cmake
cmake_minimum_required(VERSION 3.24)
find_package(Git REQUIRED)
file(REMOVE_RECURSE "${WORK}")
file(MAKE_DIRECTORY "${WORK}/repo/inner")
# As in a new build tree, nothing has made this directory yet.
set(_out "${WORK}/generated/stamp.inc")

function(git)
    execute_process(COMMAND "${GIT_EXECUTABLE}" -C "${WORK}/repo"
        -c user.name=test -c user.email=test@example.invalid -c commit.gpgsign=false
        -c core.hooksPath=/dev/null ${ARGN}
        OUTPUT_VARIABLE _text OUTPUT_STRIP_TRAILING_WHITESPACE COMMAND_ERROR_IS_FATAL ANY)
    set(git_text "${_text}" PARENT_SCOPE)
endfunction()
function(expect source revision modified what)
    execute_process(COMMAND "${CMAKE_COMMAND}" "-DSOURCE_DIR=${source}" "-DOUTPUT=${_out}"
        ${ARGN} -P "${STAMP}" COMMAND_ERROR_IS_FATAL ANY)
    file(READ "${_out}" _text)
    string(FIND "${_text}" "kSourceRevision[] = \"${revision}\";" _has_revision)
    string(FIND "${_text}" "kSourceModified = ${modified};" _has_modified)
    set(_state clean)
    if(modified)
        set(_state modified)
    endif()
    string(FIND "${_text}" "\"pulp source stamp: revision=${revision} state=${_state};\";" _has_text)
    if(_has_revision EQUAL -1 OR _has_modified EQUAL -1 OR _has_text EQUAL -1)
        message(FATAL_ERROR "${what}: expected '${revision}' ${modified}, got:\n${_text}")
    endif()
endfunction()

git(init -q)
file(WRITE "${WORK}/repo/a.txt" "one")
git(add a.txt)
git(commit -q -m one)
git(rev-parse HEAD)
set(_first "${git_text}")
expect("${WORK}/repo" "${_first}" false "clean commit")

file(TIMESTAMP "${_out}" _before "%s")
execute_process(COMMAND "${CMAKE_COMMAND}" -E sleep 1.1)
expect("${WORK}/repo" "${_first}" false "nothing changed")
file(TIMESTAMP "${_out}" _after "%s")
if(NOT _before STREQUAL _after)
    message(FATAL_ERROR "the stamp was rewritten although nothing changed")
endif()

file(WRITE "${WORK}/repo/a.txt" "two")
expect("${WORK}/repo" "${_first}" true "edited file")
git(commit -q -a -m two)
git(rev-parse HEAD)
expect("${WORK}/repo" "${git_text}" false "next commit")
if(git_text STREQUAL _first)
    message(FATAL_ERROR "the second commit has the first one's revision")
endif()

set(_second "${git_text}")
foreach(_flag assume-unchanged skip-worktree)
    git(update-index --${_flag} a.txt)
    file(WRITE "${WORK}/repo/a.txt" "hidden")
    git(status --porcelain)
    if(NOT git_text STREQUAL "")
        message(FATAL_ERROR "${_flag} did not hide the edit, so this proves nothing")
    endif()
    expect("${WORK}/repo" "${_second}" true "edit hidden by ${_flag}")
    file(WRITE "${WORK}/repo/a.txt" "two")
    expect("${WORK}/repo" "${_second}" false "${_flag} without an edit")
    git(update-index --no-${_flag} a.txt)
endforeach()
git(ls-files -v)
if(NOT git_text STREQUAL "H a.txt")
    message(FATAL_ERROR "the stamp changed the user's index: ${git_text}")
endif()

file(WRITE "${WORK}/repo/new.txt" "new")
expect("${WORK}/repo" "${_second}" true "new file")
file(REMOVE "${WORK}/repo/new.txt")

set(ENV{GIT_DIR} "${WORK}/elsewhere")
expect("${WORK}/repo" "${_second}" false "GIT_DIR set by the caller")
unset(ENV{GIT_DIR})

# The checkout moves to another commit just before the given git call.
if(CMAKE_HOST_UNIX)
    foreach(_call read-tree status)
        git(checkout -q --detach ${_first})
        file(WRITE "${WORK}/git-${_call}" "#!/bin/sh
case \" $* \" in *' ${_call} '*)
    env -u GIT_INDEX_FILE '${GIT_EXECUTABLE}' -C '${WORK}/repo' checkout -q --detach ${_second} || exit 9;;
esac
exec '${GIT_EXECUTABLE}' \"$@\"
")
        file(CHMOD "${WORK}/git-${_call}" PERMISSIONS OWNER_READ OWNER_WRITE OWNER_EXECUTE)
        expect("${WORK}/repo" "${_first}" true "moved before ${_call}"
            "-DGIT_EXECUTABLE=${WORK}/git-${_call}")
        git(rev-parse HEAD)
        if(NOT git_text STREQUAL _second)
            message(FATAL_ERROR "the checkout did not move before ${_call}")
        endif()
    endforeach()
endif()

expect("${WORK}/repo/inner" "" true "directory inside another repository")
expect("${WORK}/missing" "" true "no such directory")
