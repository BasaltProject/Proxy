#pragma once

#include <basalt/wire/lua/LuaGuest.hpp>

#include <memory>
#include <span>
#include <string>

namespace basalt::wire::plugins {
class PluginPackage;
}

namespace basalt::proxy::plugins {
struct WasmPlugin;

/// Runs `source` in a sandbox that links the proxy host functions of `plugin`, the same a WASM module links.
[[nodiscard]] wire::wasm::Result<std::unique_ptr<wire::wasm::Guest>>
createLuaHost(WasmPlugin& plugin, std::shared_ptr<wire::plugins::PluginPackage> package, std::string source,
              std::size_t memoryBytes, std::int64_t instructionsPerTurn);
} // namespace basalt::proxy::plugins
