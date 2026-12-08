// Copyright (c) 2026 Valkyrian Labs LLC
//
// vaulthalla-price-bot: the hosted daemon (vaulthalla-server#547). Commands and configuration: pricebot/cli.hpp.
#include "pricebot/cli.hpp"
#include "pricebot/host/curl_transport.hpp"

#include <iostream>
#include <string>
#include <vector>

int main(int argc, char** argv) {
    using namespace vh::pricebot;
    const std::vector<std::string> args(argv + 1, argv + argc);
    const SystemClock clock;
    const cli::Services services{
        .transport = [] { return std::make_unique<host::CurlTransport>(); },
        .clock = &clock,
        .scratch_dir = {},
    };
    return cli::run(args, cli::process_environment(), std::cout, std::cerr, services);
}
