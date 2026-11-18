include(FindPackageHandleStandardArgs)
find_library(Xptifw_LIBRARY
    NAMES xptifw
    HINTS
        ENV LD_LIBRARY_PATH
        ENV LIBRARY_PATH
    )
if (Xptifw_LIBRARY)
	get_filename_component(Xptifw_LIBRARY_DIR ${Xptifw_LIBRARY} DIRECTORY)
endif()

find_path(Xptifw_INCLUDE_DIR
    NAMES xpti/xpti_trace_framework.h
    HINTS
        ${Xptifw_LIBRARY_DIR}
        ENV CMPLR_ROOT
        ENV CPATH
    PATH_SUFFIXES
        include
        ../include
    )

# Only the headers are required: the collector resolves the dispatcher at run
# time and does not link against libxptifw. The library is still located when
# present so Xptifw::Xptifw stays usable for anything that does want to link.
find_package_handle_standard_args(Xptifw REQUIRED_VARS Xptifw_INCLUDE_DIR)

if (Xptifw_FOUND)
    mark_as_advanced(Xptifw_LIBRARY)
    mark_as_advanced(Xptifw_LIBRARY_DIR)
    mark_as_advanced(Xptifw_INCLUDE_DIR)
endif()

if (Xptifw_FOUND AND Xptifw_LIBRARY AND NOT TARGET Xptifw::Xptifw)
  add_library(Xptifw::Xptifw SHARED IMPORTED)
  set_target_properties(
    Xptifw::Xptifw
    PROPERTIES IMPORTED_LOCATION "${Xptifw_LIBRARY}"
               INTERFACE_COMPILE_DEFINITIONS
               "XPTI_API_EXPORTS;XPTI_CALLBACK_API_EXPORTS"
               INTERFACE_LINK_DIRECTORIES "${Xptifw_LIBRARY_DIR}"
               INTERFACE_INCLUDE_DIRECTORIES "${Xptifw_INCLUDE_DIR}")
endif()
