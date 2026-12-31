#pragma once

#include "common.h"

namespace wgc_itm {

// Runs all deterministic offline checks (hardware D3D11 + offscreen textures + hidden synthetic HWNDs).
// Returns 0 on pass, 1 on failure, 3 on missing required environment.
int RunSelfTest(bool injectDeliberateFailure);

} // namespace wgc_itm
