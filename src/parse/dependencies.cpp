// Copyright (c) 2026 Valkyrian Labs LLC
#include "pricebot/parse/dependencies.hpp"

#define PCRE2_CODE_UNIT_WIDTH 8
#include <gumbo.h>
#include <pcre2.h>

#include <array>
#include <cstdint>
#include <stdexcept>
#include <vector>

namespace vh::pricebot::parse {

RegexEngine regex_engine() {
    RegexEngine out;
    std::array<PCRE2_UCHAR, 64> version{};
    if (pcre2_config(PCRE2_CONFIG_VERSION, version.data()) < 0) throw std::runtime_error("pcre2_config failed");
    out.version = reinterpret_cast<const char*>(version.data());
    std::uint32_t flag = 0;
    if (pcre2_config(PCRE2_CONFIG_JIT, &flag) < 0) throw std::runtime_error("pcre2_config failed");
    out.jit = flag != 0;
    if (pcre2_config(PCRE2_CONFIG_UNICODE, &flag) < 0) throw std::runtime_error("pcre2_config failed");
    out.unicode = flag != 0;
    return out;
}

std::size_t html_element_count(std::string_view html) {
    GumboOutput* output = gumbo_parse_with_options(&kGumboDefaultOptions, html.data(), html.size());
    if (output == nullptr) throw std::runtime_error("gumbo_parse failed");
    std::size_t count = 0;
    std::vector<const GumboNode*> pending{output->root};
    while (!pending.empty()) {
        const GumboNode* node = pending.back();
        pending.pop_back();
        if (node->type != GUMBO_NODE_ELEMENT) continue;
        ++count;
        const GumboVector& children = node->v.element.children;
        for (unsigned int i = 0; i < children.length; ++i) pending.push_back(static_cast<const GumboNode*>(children.data[i]));
    }
    gumbo_destroy_output(&kGumboDefaultOptions, output);
    return count;
}

}  // namespace vh::pricebot::parse
