// Copyright (c) 2026 Valkyrian Labs LLC
#include "pricebot/version.hpp"

namespace vh::pricebot {

std::string_view version() { return PRICEBOT_VERSION; }

std::string_view commit() { return PRICEBOT_COMMIT; }

}  // namespace vh::pricebot
