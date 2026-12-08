// Copyright (c) 2026 Valkyrian Labs LLC
//
// vaulthalla-price-bot (vaulthalla-server#547). Commands and configuration: pricebot/cli.hpp; the contract with a
// supervising process: docs/runtime-contract.md.
#include "pricebot/cli.hpp"
#include "pricebot/host/curl_transport.hpp"
#include "pricebot/host/sandbox.hpp"
#include "pricebot/stop.hpp"

#include <iostream>
#include <string>
#include <vector>

int main(int argc, char** argv) {
    using namespace vh::pricebot;
    const std::vector<std::string> args(argv + 1, argv + argc);
    const SystemClock clock;
    // Only the daemon turns SIGTERM and SIGINT into a clean stop; every other command keeps the default (exit at once,
    // which the atomic writers make safe).
    static const StopSignal stop;
    if (!args.empty() && args[0] == "run") install_stop_handlers(stop);
    const cli::Services services{
        .transport = [] { return std::make_unique<host::CurlTransport>(&stop); },
        .clock = &clock,
        .scratch_dir = {},
        .stop = &stop,
        .random_unit = {},
        .confine = host::sandbox::apply,
    };
    return cli::run(args, cli::process_environment(), std::cout, std::cerr, services);
}
