// Instantiate all gr::core symbols into the compiled static library.
#include <gr/core.hpp>

#define GR_DETAIL_DEF
#include <gr/detail/calib.ipp>
#include <gr/detail/record_reader.ipp>
#include <gr/detail/amaneq.ipp>
#include <gr/detail/event_builder.ipp>
#include <gr/detail/storage.ipp>
#include <gr/detail/bld1_codec.ipp>
#include <gr/detail/pipeline.ipp>
#include <gr/detail/xt_calib.ipp>
#undef GR_DETAIL_DEF
