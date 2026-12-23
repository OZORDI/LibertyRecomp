# Compatibility shim for projects that still call find_package(PythonInterp).
# CMake 3.27+ (policy CMP0148) removes the legacy module; vcpkg's find_package
# wrapper applies the top-level project's NEW policy even inside old subprojects.
# Map the legacy result variables onto FindPython3.
if(PythonInterp_FIND_VERSION_MAJOR AND NOT PythonInterp_FIND_VERSION_MAJOR EQUAL 3)
  set(PYTHONINTERP_FOUND FALSE)
  return()
endif()
find_package(Python3 QUIET COMPONENTS Interpreter)
if(Python3_Interpreter_FOUND)
  set(PYTHON_EXECUTABLE "${Python3_EXECUTABLE}" CACHE FILEPATH "Python interpreter")
  set(PYTHON_VERSION_STRING "${Python3_VERSION}")
  set(PYTHON_VERSION_MAJOR "${Python3_VERSION_MAJOR}")
  set(PYTHON_VERSION_MINOR "${Python3_VERSION_MINOR}")
  set(PYTHON_VERSION_PATCH "${Python3_VERSION_PATCH}")
endif()
include(FindPackageHandleStandardArgs)
find_package_handle_standard_args(PythonInterp
  REQUIRED_VARS PYTHON_EXECUTABLE
  VERSION_VAR PYTHON_VERSION_STRING)
