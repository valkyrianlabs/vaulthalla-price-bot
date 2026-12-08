// Copyright (c) 2026 Valkyrian Labs LLC
#pragma once

#include <string_view>

namespace vh::pricebot {

// The project version (meson.build).
[[nodiscard]] std::string_view version();

// The git commit the build was configured with (meson option `commit`, which the deploy workflow sets), or empty when
// the build was not told.
[[nodiscard]] std::string_view commit();

}  // namespace vh::pricebot
