#pragma once

#include "WasmHost.hpp"

#include <basalt/wire/plugins/PluginManifest.hpp>
#include <basalt/wire/wasm/Guest.hpp>

namespace basalt::proxy::plugins {

constexpr std::chrono::milliseconds kWasmCallBudget{50};
constexpr std::chrono::milliseconds kWasmInitBudget{2000};
constexpr std::size_t kWasmMaxText = 4096;
constexpr std::int32_t kWasmMaxKeys = 1000;
constexpr int kWasmStrikeLimit = 5;
constexpr std::size_t kLuaMemoryBytes = 32U * 1024U * 1024U;

struct WasmHandler {
    std::int32_t priority = 2;
    std::int32_t token = 0;
};

struct WasmPlugin {
    std::string id;
    std::string name;
    std::string version;
    WasmHost* host = nullptr;
    wire::common::toml::TomlTable config;
    std::unique_ptr<wire::plugins::PluginText> text;
    wire::plugins::PluginCapabilities capabilities;
    std::vector<std::string> authors;
    std::vector<wire::plugins::PluginDependency> dependencies;

    [[nodiscard]] bool capable(std::string_view capability) const { return capabilities.has(capability); }

    [[nodiscard]] bool permitted(std::string_view capability) const {
        return capable(capability) && host->host().granted(id, capability);
    }

    std::optional<wire::wasm::Module> module;
    std::unique_ptr<wire::wasm::Guest> guest;
    std::vector<wire::wasm::HostImport> imports;
    std::array<std::vector<WasmHandler>, kWasmEventCount> handlers;
    std::array<std::vector<WasmHandler>, kWasmEventCount> watchers;
    int strikes = 0;
    bool broken = false;
    bool enabled = false;
    std::map<std::string, std::shared_ptr<void>, std::less<>> areas;
};

/// The host functions of the proxy profile, bound to one plugin.
struct WasmImports {
    [[nodiscard]] static std::vector<wire::wasm::HostImport> table(WasmPlugin& plugin);
};

} // namespace basalt::proxy::plugins
