#pragma once

// Full umbrella header (Layers 1-4). Optional Layer 4 adapters are included when enabled.
#include "core.hpp"

#ifdef GR_HAS_ROOT_SINK
#include "root_sink.hpp"
#endif

#ifdef GR_HAS_ONLINE
#include "online.hpp"
#endif
