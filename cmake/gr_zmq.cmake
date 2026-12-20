if(NOT TARGET gr_zmq::zmq)
  find_path(GR_ZMQ_INCLUDE_DIR NAMES zmq.h REQUIRED)
  find_library(GR_ZMQ_LIBRARY NAMES zmq libzmq REQUIRED)
  add_library(gr_zmq::zmq UNKNOWN IMPORTED)
  set_target_properties(gr_zmq::zmq PROPERTIES
    IMPORTED_LOCATION "${GR_ZMQ_LIBRARY}"
    INTERFACE_INCLUDE_DIRECTORIES "${GR_ZMQ_INCLUDE_DIR}")
endif()
