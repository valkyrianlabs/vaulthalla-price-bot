// Copyright (c) 2026 Valkyrian Labs LLC
#include "pricebot/state.hpp"

#include "pricebot/digest.hpp"
#include "pricebot/files.hpp"

#include <set>
#include <stdexcept>
#include <system_error>

namespace vh::pricebot {

namespace {

// Provider keys are the reference's ("aws-s3", "digitalocean-spaces"): nothing that could leave the directory.
bool valid_provider_key(std::string_view key) {
    if (key.empty() || key.size() > 64) return false;
    for (const char c : key)
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-')) return false;
    return true;
}

const json::Value* member(const json::Value& object, std::string_view key) {
    const auto it = object.find(std::string(key));
    return it == object.end() ? nullptr : &*it;
}

std::optional<std::string> optional_string(const json::Value& object, std::string_view key) {
    const json::Value* value = member(object, key);
    if (value == nullptr) return std::nullopt;
    if (!value->is_string()) throw std::runtime_error(std::string(key) + " is not a string");
    return value->get<std::string>();
}

}  // namespace

std::string state_bytes(const ProviderState& state) {
    json::Value out = json::Value::object();
    out["format"] = FileStateStore::kFormat;
    out["provider"] = state.provider;
    json::Value profiles = json::Value::array();
    for (const RatingProfile& profile : state.profiles) profiles.push_back(to_json(profile));
    out["profiles"] = std::move(profiles);
    if (state.catalog_version) out["catalog_version"] = *state.catalog_version;
    if (state.retrieved_at) out["retrieved_at"] = *state.retrieved_at;
    if (state.snapshot_sha256) out["snapshot_sha256"] = *state.snapshot_sha256;
    if (state.payload) out["payload_base64"] = base64_encode(*state.payload);
    if (state.latest_attempt) out["latest_attempt"] = to_json(*state.latest_attempt);
    return json::artifact_bytes(out);
}

ProviderState state_from_bytes(std::string_view bytes, std::string_view provider) {
    const json::Value doc = json::parse(bytes);
    if (!doc.is_object()) throw std::runtime_error("not a JSON object");
    static const std::set<std::string> kKnown{"format",       "provider",        "profiles",       "catalog_version",
                                              "retrieved_at", "snapshot_sha256", "payload_base64", "latest_attempt"};
    for (auto it = doc.begin(); it != doc.end(); ++it)
        if (!kKnown.contains(it.key())) throw std::runtime_error("unknown key " + it.key());
    if (optional_string(doc, "format") != std::string(FileStateStore::kFormat))
        throw std::runtime_error("format is not " + std::string(FileStateStore::kFormat));
    ProviderState state;
    state.provider = optional_string(doc, "provider").value_or("");
    if (state.provider != provider) throw std::runtime_error("holds provider \"" + state.provider + "\"");

    const json::Value* profiles = member(doc, "profiles");
    if (profiles == nullptr || !profiles->is_array()) throw std::runtime_error("profiles is not an array");
    for (const json::Value& item : *profiles) {
        RatingProfile profile = rating_profile_from_json(item);
        if (profile.provider.id != provider)
            throw std::runtime_error("holds profile " + profile.profile_id + " of another provider");
        state.profiles.push_back(std::move(profile));
    }
    state.catalog_version = optional_string(doc, "catalog_version");
    state.retrieved_at = optional_string(doc, "retrieved_at");
    state.snapshot_sha256 = optional_string(doc, "snapshot_sha256");
    if (const auto encoded = optional_string(doc, "payload_base64")) {
        state.payload = base64_decode(*encoded);
        if (!state.payload) throw std::runtime_error("payload_base64 is not base64");
    }
    if (state.payload.has_value() != state.snapshot_sha256.has_value())
        throw std::runtime_error("payload and snapshot_sha256 must be stored together");
    if (state.payload && sha256_hex(*state.payload) != *state.snapshot_sha256)
        throw std::runtime_error("payload does not match snapshot_sha256");
    if (!state.profiles.empty() && !state.catalog_version) throw std::runtime_error("profiles without catalog_version");
    if (const json::Value* attempt = member(doc, "latest_attempt")) state.latest_attempt = latest_attempt_from_json(*attempt);
    return state;
}

std::filesystem::path FileStateStore::path_for(std::string_view provider) const {
    if (!valid_provider_key(provider)) throw std::invalid_argument("invalid provider key \"" + std::string(provider) + "\"");
    return directory_ / (std::string(provider) + ".json");
}

StateLoad FileStateStore::load(std::string_view provider) const {
    const auto path = path_for(provider);
    std::error_code ec;
    if (!std::filesystem::exists(path, ec)) return {};
    try {
        return {state_from_bytes(files::read(path), provider), {}};
    } catch (const std::exception& error) {
        return {std::nullopt, path.string() + " is unusable and was ignored: " + error.what()};
    }
}

void FileStateStore::save(const ProviderState& state) {
    const auto path = path_for(state.provider);
    std::filesystem::create_directories(directory_);
    files::write_atomic(path, state_bytes(state), 0644);
}

}  // namespace vh::pricebot
