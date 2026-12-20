#include "LuaHost.hpp"

#include "../WasmPlugin.hpp"
#include "LuaPrelude.hpp"

#include <basalt/wire/plugins/PluginPackage.hpp>

#include <algorithm>

namespace basalt::proxy::plugins {
wire::wasm::Result<std::unique_ptr<wire::wasm::Guest>>
createLuaHost(WasmPlugin& plugin, std::shared_ptr<wire::plugins::PluginPackage> package, std::string source,
              std::size_t memoryBytes, std::int64_t instructionsPerTurn) {
    wire::lua::LuaGuestOptions options;
    options.name = plugin.id;
    options.imports = plugin.imports;
    options.abi = wire::lua::proxyAbi();
    options.modules = {{"basalt", kPreludeText}, {"basalt.admin", kAdminText}};
    options.main = std::move(source);
    options.limits = {.instructionsPerTurn = instructionsPerTurn, .memoryBytes = memoryBytes};
    options.sources = [package](std::string_view name) -> std::optional<std::vector<std::uint8_t>> {
        std::string path{name};
        if (path.empty() || path.front() == '.' || path.find("..") != std::string::npos ||
            path.find_first_of("/\\:") != std::string::npos) {
            return std::nullopt;
        }
        std::ranges::replace(path, '.', '/');
        return package->read(path + ".lua");
    };
    WasmPlugin* target = &plugin;
    options.print = [target](std::string_view line) { target->host->logLine(*target, "", line); };
    return wire::lua::createLuaGuest(std::move(options));
}
} // namespace basalt::proxy::plugins
