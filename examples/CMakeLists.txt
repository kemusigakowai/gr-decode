cmake_minimum_required(VERSION 3.20)
project(gr_decode_examples LANGUAGES CXX)

find_package(gr_decode CONFIG REQUIRED)

# Pure header-only usage (gr::header_only)
foreach(example analysis custom_pipeline stream)
  add_executable(${example} ${example}.cpp)
  target_link_libraries(${example} PRIVATE gr::header_only)
endforeach()

# Compiled static library usage (gr::core, prevents ODR duplication across TUs)
add_executable(analysis_core analysis.cpp)
target_link_libraries(analysis_core PRIVATE gr::core)
