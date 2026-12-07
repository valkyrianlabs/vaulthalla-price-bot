// Copyright (c) 2026 Valkyrian Labs LLC
//
// vaulthalla-price-bot: the hosted daemon (vaulthalla-server#547). Its commands arrive with P2 and P3; for now it only
// says which version it is.
#include "pricebot/version.hpp"

#include <iostream>

int main() {
    std::cout << "vaulthalla-price-bot " << vh::pricebot::version() << '\n';
    return 0;
}
