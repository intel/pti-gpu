# Documentation prepared for the open-source release.
#
# A Markdown file can mark text that must not be published:
#
#   <!-- OSS-STRIP-BEGIN -->
#   ...
#   <!-- OSS-STRIP-END -->
#
# The markers are HTML comments, so a Markdown renderer shows neither them nor,
# once stripped, any trace of the block.
#
# unitrace_oss_strip(<input> <output> <strip> [<link prefix>...]) writes <input>
# to <output>. When <strip> is true every marked block is left out, both markers
# included, together with the line break that follows the end marker. Blocks do
# not nest. <input> becomes a configure dependency: editing it regenerates
# <output> on the next build.
#
# The markers are checked on every configure, whether or not <strip> is true, so
# a broken marker is found where it is written and not first in the build that
# strips. It is a fatal error when a marker has no counterpart, and when anything
# that looks like a marker is left outside the marked blocks: "OSS", an optional
# "-", "_" or space, "STRIP", in any letter case. The second check catches a pair
# mistyped the same way at both ends (no spaces, lower case), which would
# otherwise be taken for ordinary text and published. Text that has to mention
# the markers therefore belongs inside a marked block.
#
# Links in the repository are written from its root
# ("](/tools/unitrace/doc/images/x.png)"), which only resolves on GitHub. Each
# <link prefix>, such as "/tools/unitrace/doc/images/", names files that are
# installed beside <output> under the path below tools/unitrace; links to them
# are made relative ("](doc/images/x.png)"), whether or not <strip> is true.
function(unitrace_oss_strip input output strip)
  set(begin_marker "<!-- OSS-STRIP-BEGIN -->")
  set(end_marker "<!-- OSS-STRIP-END -->")
  string(LENGTH "${end_marker}" end_marker_length)

  file(READ "${input}" text)
  set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${input}")

  # The text without its marked blocks, always computed: it is the output when
  # stripping, and what the markers are checked against in any case.
  set(rest "${text}")
  set(stripped "")
  set(blocks 0)
  while(TRUE)
    string(FIND "${rest}" "${begin_marker}" begin_pos)
    if(begin_pos EQUAL -1)
      break()
    endif()
    string(SUBSTRING "${rest}" 0 ${begin_pos} head)
    string(SUBSTRING "${rest}" ${begin_pos} -1 rest)
    string(FIND "${rest}" "${end_marker}" end_pos)
    if(end_pos EQUAL -1)
      message(FATAL_ERROR "${input}: ${begin_marker} without ${end_marker}")
    endif()
    math(EXPR after "${end_pos} + ${end_marker_length}")
    string(SUBSTRING "${rest}" ${after} -1 rest)
    # The end marker's own line break goes with it. Not a "^" regex: CMake
    # matches "^" again after each replacement and would take every line
    # break that follows.
    if(rest MATCHES "^\r\n")
      string(SUBSTRING "${rest}" 2 -1 rest)
    elseif(rest MATCHES "^\n")
      string(SUBSTRING "${rest}" 1 -1 rest)
    endif()
    string(APPEND stripped "${head}")
    math(EXPR blocks "${blocks} + 1")
  endwhile()
  string(APPEND stripped "${rest}")

  string(TOUPPER "${stripped}" stripped_upper)
  if(stripped_upper MATCHES "OSS[-_ ]?STRIP")
    message(FATAL_ERROR
            "${input}: OSS-STRIP marker without its counterpart, or mistyped. "
            "The markers are exactly ${begin_marker} and ${end_marker}.")
  endif()

  if(strip)
    set(text "${stripped}")
    message(STATUS "${output}: generated without its ${blocks} OSS-STRIP block(s)")
  else()
    message(STATUS "${output}: generated complete, ${blocks} OSS-STRIP block(s) kept")
  endif()

  foreach(prefix IN LISTS ARGN)
    string(REGEX REPLACE "^/(tools/unitrace/)?" "" relative "${prefix}")
    string(REPLACE "](${prefix}" "](${relative}" text "${text}")
  endforeach()

  file(WRITE "${output}" "${text}")
endfunction()
