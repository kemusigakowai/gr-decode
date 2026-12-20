#pragma once

// Public entry point for Layers 1-3 and the ROOT-independent BLD1 exporter.
// When linked against `gr::core` (GR_COMPILED_LIB=1), only declarations are included
// to prevent ODR violations. Otherwise, operates in pure header-only mode.
#ifdef GR_COMPILED_LIB
#include "core.hpp"
#else
#ifndef GR_HEADER_ONLY
#define GR_HEADER_ONLY 1
#endif
#include "core.hpp"

#define GR_DETAIL_DEF inline
#include "detail/calib.ipp"
#include "detail/record_reader.ipp"
#include "detail/amaneq.ipp"
#include "detail/event_builder.ipp"
#include "detail/storage.ipp"
#include "detail/bld1_codec.ipp"
#include "detail/pipeline.ipp"
#include "detail/xt_calib.ipp"
#undef GR_DETAIL_DEF
#endif
