# Optional real-data regression test (skipped automatically when GR_REAL_DATA_DIR is unset).
# Expected layout under GR_REAL_DATA_DIR (never committed to git):
#   run008027.dat (optional)
#   profile/      (calibration directory with calib.conf, gr.map, tcal, x1..u2.dat, yaml)

if(NOT DEFINED GR_REAL_DATA_DIR OR "${GR_REAL_DATA_DIR}" STREQUAL "")
  set(GR_REAL_DATA_DIR "$ENV{GR_REAL_DATA_DIR}")
endif()

if(NOT DEFINED GR_REAL_DATA_DIR OR "${GR_REAL_DATA_DIR}" STREQUAL "")
  message(STATUS "SKIPPED: GR_REAL_DATA_DIR is not set")
  return()
endif()

if(NOT EXISTS "${GR_REAL_DATA_DIR}")
  message(FATAL_ERROR "GR_REAL_DATA_DIR does not exist: ${GR_REAL_DATA_DIR}")
endif()

if(NOT DEFINED GR_CLI OR "${GR_CLI}" STREQUAL "" OR NOT EXISTS "${GR_CLI}")
  message(STATUS "SKIPPED: GR_REAL_DATA_DIR (gr-decode CLI not built)")
  message("SKIPPED: GR_REAL_DATA_DIR")
  return()
endif()

set(_dat "${GR_REAL_DATA_DIR}/run008027.dat")
set(_calib "${GR_REAL_DATA_DIR}/profile")
if(NOT EXISTS "${_dat}" OR NOT EXISTS "${_calib}")
  message(FATAL_ERROR "GR_REAL_DATA_DIR must contain run008027.dat and profile/")
endif()

set(_work "${GR_BUILD_DIR}/real_data_work")
file(MAKE_DIRECTORY "${_work}")

execute_process(
  COMMAND "${GR_CLI}" convert "${_dat}" "${_work}/run8027.grd" -f --jobs 4
  RESULT_VARIABLE _rc
)
if(NOT _rc EQUAL 0)
  message(FATAL_ERROR "gr-decode convert .dat -> .grd failed (rc=${_rc})")
endif()

execute_process(
  COMMAND "${GR_CLI}" convert "${_dat}" "${_work}/from_dat.bld" --calib "${_calib}" -f
  RESULT_VARIABLE _rc
)
if(NOT _rc EQUAL 0)
  message(FATAL_ERROR "gr-decode convert .dat -> .bld failed (rc=${_rc})")
endif()

execute_process(
  COMMAND "${GR_CLI}" convert "${_work}/run8027.grd" "${_work}/from_grd.bld" --calib "${_calib}" -f
  RESULT_VARIABLE _rc
)
if(NOT _rc EQUAL 0)
  message(FATAL_ERROR "gr-decode convert .grd -> .bld failed (rc=${_rc})")
endif()

file(SHA256 "${_work}/from_dat.bld" _sha_dat)
file(SHA256 "${_work}/from_grd.bld" _sha_grd)
if(NOT "${_sha_dat}" STREQUAL "${_sha_grd}")
  message(FATAL_ERROR "Real-data BLD route mismatch: ${_sha_dat} vs ${_sha_grd}")
endif()

execute_process(
  COMMAND "${GR_CLI}" --version
  OUTPUT_VARIABLE _ver
  OUTPUT_STRIP_TRAILING_WHITESPACE
)
if(_ver MATCHES "ROOT=ON")
  execute_process(
    COMMAND "${GR_CLI}" convert "${_dat}" "${_work}/from_dat.root" --calib "${_calib}" --full -f
    RESULT_VARIABLE _rc
  )
  if(NOT _rc EQUAL 0)
    message(FATAL_ERROR "gr-decode convert .dat -> .root failed (rc=${_rc})")
  endif()
  execute_process(
    COMMAND "${GR_CLI}" convert "${_work}/run8027.grd" "${_work}/from_grd.root" --calib "${_calib}" --full -f
    RESULT_VARIABLE _rc
  )
  if(NOT _rc EQUAL 0)
    message(FATAL_ERROR "gr-decode convert .grd -> .root failed (rc=${_rc})")
  endif()
  execute_process(
    COMMAND "${GR_CLI}" eval "${_work}/from_dat.root" --calib "${_calib}"
    OUTPUT_VARIABLE _eval_dat
    RESULT_VARIABLE _rc
  )
  if(NOT _rc EQUAL 0)
    message(FATAL_ERROR "gr-decode eval from_dat.root failed (rc=${_rc})")
  endif()
  execute_process(
    COMMAND "${GR_CLI}" eval "${_work}/from_grd.root" --calib "${_calib}"
    OUTPUT_VARIABLE _eval_grd
    RESULT_VARIABLE _rc
  )
  if(NOT _rc EQUAL 0)
    message(FATAL_ERROR "gr-decode eval from_grd.root failed (rc=${_rc})")
  endif()
  # eval prints the input path. Only that path differs by construction.
  string(REPLACE "${_work}/from_grd.root" "${_work}/from_dat.root" _eval_grd "${_eval_grd}")
  if(NOT "${_eval_dat}" STREQUAL "${_eval_grd}")
    message(FATAL_ERROR "Real-data eval mismatch between .dat->.root and .grd->.root")
  endif()
endif()

message(STATUS "test_real_data OK (GR_REAL_DATA_DIR=${GR_REAL_DATA_DIR})")
