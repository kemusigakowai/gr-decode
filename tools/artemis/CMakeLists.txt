find_path(ARTEMIS_INCLUDE_DIR TMWDCTrackingResult.h HINTS "$ENV{TARTSYS}/include")
if(NOT ARTEMIS_INCLUDE_DIR)
  message(FATAL_ERROR "GR_ENABLE_ARTEMIS=ON requires TARTSYS pointing to an Artemis installation (TMWDCTrackingResult.h not found)")
endif()

set(art_libs "")
foreach(lib artshare artcont catloop catcore)
  find_library(ARTEMIS_${lib} NAMES ${lib} HINTS "$ENV{TARTSYS}/lib")
  if(NOT ARTEMIS_${lib})
    message(FATAL_ERROR "Artemis library '${lib}' not found under TARTSYS=$ENV{TARTSYS}/lib")
  endif()
  list(APPEND art_libs "${ARTEMIS_${lib}}")
endforeach()

add_executable(gr-decode-artemis main.cpp)
target_include_directories(gr-decode-artemis SYSTEM PRIVATE "${ARTEMIS_INCLUDE_DIR}")
target_link_libraries(gr-decode-artemis PRIVATE gr::core ROOT::Tree ROOT::RIO ${art_libs})
gr_apply_strict_flags(gr-decode-artemis)

install(TARGETS gr-decode-artemis RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})

# The file exporter remains usable without the online, ROOT HTTP or Artemis hist libraries.
if(GR_ONLINE_ACTIVE AND TARGET ROOT::RHTTP)
  find_library(ARTEMIS_arthist NAMES arthist HINTS "$ENV{TARTSYS}/lib")
  if(ARTEMIS_arthist AND EXISTS "${ARTEMIS_INCLUDE_DIR}/TTreeProjection.h")
    add_executable(gr-decode-artemis-online online.cpp)
    target_include_directories(gr-decode-artemis-online SYSTEM PRIVATE "${ARTEMIS_INCLUDE_DIR}")
    target_link_libraries(gr-decode-artemis-online PRIVATE gr::online ROOT::Tree ROOT::Hist
                          ROOT::TreePlayer ROOT::RHTTP ${ARTEMIS_arthist} ${art_libs})
    gr_apply_strict_flags(gr-decode-artemis-online)
    install(TARGETS gr-decode-artemis-online RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
    if(TARGET gr-decode AND CMAKE_SYSTEM_NAME STREQUAL "Linux")
      # Launch the optional ROOT/Artemis process only for the E593 dashboard.
      add_dependencies(gr-decode gr-decode-artemis-online)
      file(RELATIVE_PATH data_from_bin "${CMAKE_INSTALL_FULL_BINDIR}" "${CMAKE_INSTALL_FULL_DATADIR}/gr-decode")
      target_compile_definitions(gr-decode PRIVATE GR_ARTEMIS_ONLINE_DATA="${data_from_bin}")
      configure_file(discover.sh discover.sh COPYONLY)
      configure_file("${PROJECT_SOURCE_DIR}/examples/e593-full.artprofile" e593-full.artprofile COPYONLY)
      install(FILES discover.sh DESTINATION "${CMAKE_INSTALL_DATADIR}/gr-decode")
    endif()
  endif()
endif()
install(FILES
        "${PROJECT_SOURCE_DIR}/examples/e593.artprofile"
        "${PROJECT_SOURCE_DIR}/examples/e593-full.artprofile"
        "${PROJECT_SOURCE_DIR}/examples/e616-full.artprofile"
        DESTINATION "${CMAKE_INSTALL_DATADIR}/gr-decode")

if(GR_BUILD_TESTS)
  add_executable(test_artemis "${PROJECT_SOURCE_DIR}/tests/test_artemis.cpp")
  target_include_directories(test_artemis PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
  target_include_directories(test_artemis SYSTEM PRIVATE "${ARTEMIS_INCLUDE_DIR}")
  target_link_libraries(test_artemis PRIVATE gr::core ROOT::Tree ROOT::RIO ${art_libs})
  gr_apply_strict_flags(test_artemis)
  add_test(NAME test_artemis COMMAND test_artemis "${PROJECT_SOURCE_DIR}")
endif()
